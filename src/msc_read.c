/* msc_read.c - MSC READ10: streaming circular buffer from SD to USB
 * SPDX-License-Identifier: Apache-2.0
 */
#include "msc_read.h"
#include "bot.h"
#include "phantomdrive.h"
#include "sd.h"
#include "CH56x_usb20_devbulk.h"
#include <stdbool.h>

/* The DMA ring has three cursors. SD owns the next free slot, the
 * unlocked path keeps at most one completed sector pending for AES,
 * and USB may still be transmitting the last queued packet.
 *
 *     USB in flight | ready for USB | pending AES | SD filling
 *                   ^               ^             ^
 *                usb_done         ready        sd_done
 */
typedef struct {
    uint16_t sd_done;  /* Number of completed SD reads */
    uint16_t ready;    /* Decrypted sectors available to USB */
    uint16_t usb_done; /* Count of sectors queued to USB for TX */
    uint8_t sd_slot;   /* Next ring slot filled by SD DMA: UDisk_In_Buf + sd_slot * 512 */
    uint8_t usb_slot;  /* Next ring slot sent by USB TX: UDisk_In_Buf + usb_slot * 512 */
    bool sd_paused_for_usb_buffer;
    bool usb_first_packet;
} read_pipe_t;

static inline uint8_t next_read_ring_slot(uint8_t slot)
{
    slot++;
    if (slot == UDISK_BUF_SECTORS)
        slot = 0;
    return slot;
}

static inline uint8_t *read_ring_slot(uint8_t slot)
{
    return UDisk_In_Buf + slot * SECTOR_SIZE;
}

static inline bool read_pipe_has_space_for_sd(const read_pipe_t *pipe)
{
    return (unsigned)(pipe->sd_done - pipe->usb_done) < (UDISK_BUF_SECTORS - 2);
}

static void queue_usb_read_sector(uint8_t send_slot)
{
    uint8_t *sector = read_ring_slot(send_slot);

    R32_UEP1_TX_DMA = (uint32_t)(uint8_t *)sector;
    R16_UEP1_T_LEN = SECTOR_SIZE;
    __asm__ volatile("fence" ::: "memory");
    R8_UEP1_TX_CTRL = (R8_UEP1_TX_CTRL & ~RB_UEP_TRES_MASK) | UEP_T_RES_ACK;
}

static bool read_stream_usb2(uint32_t actual_lba, uint16_t preqnum)
{
    if (preqnum == 0)
        return true;

    bool decrypt = !phantomdrive_is_locked();
    bool had_error = false;
    read_pipe_t pipe = {
        .sd_done = 0,
        .usb_done = 0,
        .sd_slot = 0,
        .usb_slot = 0,
        .sd_paused_for_usb_buffer = false,
        .usb_first_packet = true,
    };

    uint8_t uep0rxsave = R8_UEP0_RX_CTRL;
    uint8_t uep0txsave = R8_UEP0_TX_CTRL;
    PFIC_DisableIRQ(USBHS_IRQn);
    R8_UEP0_TX_CTRL = UEP_T_RES_NAK;
    R8_UEP0_RX_CTRL = UEP_R_RES_NAK;
    R8_UEP1_TX_CTRL |= RB_UEP_T_AUTOTOG;

    if (!sd_read_stream_start(actual_lba, UDisk_In_Buf, preqnum)) {
        had_error = true;
        goto cleanup;
    }

    /* Interleaved SD DMA read + USB2 TX polling loop */
    while (1)
    {
        bool usb_tx_done = R8_USB_INT_FG & RB_USB_IF_TRANSFER;

        if (usb_tx_done)
            R8_UEP1_TX_CTRL = (R8_UEP1_TX_CTRL & ~RB_UEP_TRES_MASK) | UEP_T_RES_NAK;

        /* Only completed and decrypted sectors can reach USB. */
        if (pipe.usb_done < pipe.ready &&
            (usb_tx_done || pipe.usb_first_packet)) {
            uint8_t send_slot = pipe.usb_slot;

            R8_USB_INT_FG = RB_USB_IF_TRANSFER;
            pipe.usb_first_packet = false;

            queue_usb_read_sector(send_slot);

            pipe.usb_done++;
            pipe.usb_slot = next_read_ring_slot(pipe.usb_slot);
            if (pipe.sd_paused_for_usb_buffer) {
                pipe.sd_paused_for_usb_buffer = false;
                sd_read_stream_release_gap();
            }
        }

        if (R8_USB_INT_FG & RB_USB_IF_SETUOACT)
            R8_USB_INT_FG = RB_USB_IF_SETUOACT;

        sd_stream_event_t ev = sd_read_stream_poll();
        if (ev == SD_STREAM_ERROR) {
            had_error = true;
            break;
        }
        if (ev == SD_STREAM_NONE)
            continue;

        uint8_t slot = pipe.sd_slot;
        bool last = ev == SD_STREAM_DONE || slot == UDISK_BUF_SECTORS - 1;

        /* Only AES uses the same DMA path as the card. At this gap,
         * run AES on the sector prepared during the last SD read. */
        if (decrypt) {
            if (slot == 0)
                phantomdrive_xts_prepare(actual_lba + pipe.sd_done, preqnum - pipe.sd_done);
            else
                phantomdrive_xts_aes(read_ring_slot(slot - 1), false);
            if (last) {
                phantomdrive_xts_xor(read_ring_slot(slot), slot);
                phantomdrive_xts_aes(read_ring_slot(slot), false);
            }
        }

        pipe.sd_done++;
        pipe.sd_slot = next_read_ring_slot(slot);
        if (ev == SD_STREAM_BLOCK_GAP) {
            bool has_space = read_pipe_has_space_for_sd(&pipe);
            pipe.sd_paused_for_usb_buffer = !has_space;
            sd_read_stream_ack_gap(read_ring_slot(pipe.sd_slot), has_space);
        } else {
            sd_read_stream_ack_done();
        }

        /* While SD fills the next slot, finish the preceding sector and
         * prepare this one. Drain the final slot before reusing tweaks. */
        if (decrypt) {
            if (slot != 0)
                phantomdrive_xts_xor(read_ring_slot(slot - 1), slot - 1);
            phantomdrive_xts_xor(read_ring_slot(slot), slot);
        }
        pipe.ready = pipe.sd_done - (decrypt && !last);
        if (ev == SD_STREAM_DONE)
            break;
    }

    /* Drain remaining USB sends after SD read completes */
    while (!had_error && pipe.usb_done < pipe.ready)
    {
        bool usb_tx_done = R8_USB_INT_FG & RB_USB_IF_TRANSFER;

        if (usb_tx_done)
            R8_UEP1_TX_CTRL = (R8_UEP1_TX_CTRL & ~RB_UEP_TRES_MASK) | UEP_T_RES_NAK;

        if (usb_tx_done || pipe.usb_first_packet) {
            uint8_t send_slot = pipe.usb_slot;

            R8_USB_INT_FG = RB_USB_IF_TRANSFER;
            pipe.usb_first_packet = false;

            queue_usb_read_sector(send_slot);

            pipe.usb_done++;
            pipe.usb_slot = next_read_ring_slot(pipe.usb_slot);
        }

        if (R8_USB_INT_FG & RB_USB_IF_SETUOACT)
            R8_USB_INT_FG = RB_USB_IF_SETUOACT;
    }

    if (pipe.usb_done > 0) {
        while (!(R8_USB_INT_FG & RB_USB_IF_TRANSFER));
        R8_USB_INT_FG = RB_USB_IF_TRANSFER;
        R8_UEP1_TX_CTRL = (R8_UEP1_TX_CTRL & ~RB_UEP_TRES_MASK) | UEP_T_RES_NAK;
    }

    if (!sd_stream_stop(had_error))
        had_error = true;

cleanup:
    R8_UEP1_TX_CTRL &= ~RB_UEP_T_AUTOTOG;
    PFIC_EnableIRQ(USBHS_IRQn);
    R8_UEP0_TX_CTRL = uep0txsave;
    R8_UEP0_RX_CTRL = uep0rxsave;
    return !had_error;
}

void msc_read_sectors(void)
{
    uint16_t preqnum = g_bot.transfer_bytes_left / SECTOR_SIZE;
    g_bot.transfer_bytes_left = 0;

    uint32_t actual_lba = compute_physical_lba(g_bot.current_lba);

    if (!read_stream_usb2(actual_lba, preqnum)) {
        bot_set_sense(SENSE_KEY_MEDIUM_ERROR, SENSE_ASC_READ_ERROR, CSW_STATUS_FAILED);
    }

    g_bot.current_lba += preqnum;

    bot_send_csw();
}
