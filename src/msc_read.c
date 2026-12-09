/* msc_read.c - MSC READ10: streaming circular buffer from SD to USB
 * SPDX-License-Identifier: Apache-2.0
 */
#include "msc_read.h"
#include "bot.h"
#include "phantomdrive.h"
#include "sd.h"
#include "CH56x_usb20_devbulk.h"
#include <stdbool.h>

#define READ_RING_SECTORS (UDISK_BUF_SIZE / SECTOR_SIZE)

/*
  READ10 ring buffer: UDisk_In_Buf, 60 slots x 512 bytes

            USB sends older ready slot
                      |
                      v
  +--------+--------+--------+-------------+-------------+
  | slot 0 | slot 1 | slot 2 | slot 3      | slot 4      |
  | sent   | USB TX | ready  | decrypt now | SD fills    | ...
  +--------+--------+--------+-------------+-------------+
             ^        ^          ^              ^
             |        |          |              |
          usb_slot    |      completed_slot   sd_slot
                      |
               decrypted and waiting
*/

typedef struct {
    uint16_t sd_done;  /* Count of sectors SD DMA has written into RAM */
    uint16_t usb_done; /* Count of sectors queued to USB for TX */
    uint8_t sd_slot;   /* Next ring slot filled by SD DMA: UDisk_In_Buf + sd_slot * 512 */
    uint8_t usb_slot;  /* Next ring slot sent by USB TX: UDisk_In_Buf + usb_slot * 512 */
    bool sd_paused_for_usb_buffer;
    bool usb_first_packet;
} read_pipe_t;

static inline uint8_t next_read_ring_slot(uint8_t slot)
{
    slot++;
    if (slot == READ_RING_SECTORS)
        slot = 0;
    return slot;
}

static inline uint8_t *read_ring_slot(uint8_t slot)
{
    return UDisk_In_Buf + slot * SECTOR_SIZE;
}

static inline bool read_pipe_has_safe_usb_sector(const read_pipe_t *pipe)
{
    return pipe->sd_done > 1 && pipe->usb_done < pipe->sd_done - 1;
}

static inline bool read_pipe_has_space_for_sd(const read_pipe_t *pipe)
{
    return (pipe->sd_done - pipe->usb_done) < (READ_RING_SECTORS - 2);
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

        /* USB sends one sector behind SD so it never sees the sector being filled. */
        if (read_pipe_has_safe_usb_sector(&pipe) &&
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
        if (ev == SD_STREAM_BLOCK_GAP) {
            uint8_t *completed_sector = read_ring_slot(pipe.sd_slot);

            if (decrypt)
                phantomdrive_decrypt_buf(completed_sector, actual_lba + pipe.sd_done, 1);

            pipe.sd_done++;
            pipe.sd_slot = next_read_ring_slot(pipe.sd_slot);

            bool has_space = read_pipe_has_space_for_sd(&pipe);
            pipe.sd_paused_for_usb_buffer = !has_space;
            sd_read_stream_ack_gap(read_ring_slot(pipe.sd_slot), has_space);
        } else if (ev == SD_STREAM_DONE) {
            uint8_t *completed_sector = read_ring_slot(pipe.sd_slot);

            if (decrypt)
                phantomdrive_decrypt_buf(completed_sector, actual_lba + pipe.sd_done, 1);

            sd_read_stream_ack_done();
            pipe.sd_done++;
            break;
        } else if (ev == SD_STREAM_ERROR) {
            had_error = true;
            break;
        }
    }

    /* Drain remaining USB sends after SD read completes */
    while (!had_error && pipe.usb_done < pipe.sd_done)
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

    if (!sd_read_stream_stop(had_error))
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
        bot_set_sense(SENSE_KEY_MEDIUM_ERROR, 0x11, CSW_STATUS_FAILED);
    }

    g_bot.current_lba += preqnum;

    bot_send_csw();
    g_bot.transfer_flags &= ~BOT_FLAG_DATA_IN;
}
