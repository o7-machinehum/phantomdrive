/* msc_write.c - MSC WRITE10 over USB2
 * SPDX-License-Identifier: Apache-2.0
 */
#include "msc_write.h"
#include "bot.h"
#include "phantomdrive.h"
#include "sd.h"
#include "CH56x_usb20_devbulk.h"
#include <stdbool.h>
#include <string.h>

#define WRITE_DAT0_TIMEOUT_MS 2000U

static void receive_sector_usb2(uint8_t *buf)
{
    R32_UEP1_RX_DMA = (uint32_t)buf;
    __asm__ volatile("fence" ::: "memory");
    R8_UEP1_RX_CTRL = (R8_UEP1_RX_CTRL & ~RB_UEP_RRES_MASK) | UEP_R_RES_ACK;
}

static bool wait_for_sector_usb2(void)
{
    while (!(R8_USB_INT_FG & RB_USB_IF_TRANSFER)) {
        if (R8_USB_INT_FG & RB_USB_IF_BUSRST)
            return false;
        if (R8_USB_INT_FG & RB_USB_IF_SETUOACT)
            R8_USB_INT_FG = RB_USB_IF_SETUOACT;
    }

    /* INT_BUSY keeps the endpoint busy until the transfer flag is cleared. */
    R8_UEP1_RX_CTRL = (R8_UEP1_RX_CTRL & ~RB_UEP_RRES_MASK) | UEP_R_RES_NAK;
    R8_USB_INT_FG = RB_USB_IF_TRANSFER;
    __asm__ volatile("fence" ::: "memory");
    return R16_USB_RX_LEN == SECTOR_SIZE;
}

static void write_stream_usb2(uint16_t total_sectors, uint32_t lba)
{
    bool encrypt = !phantomdrive_is_locked();
    uint32_t physical_lba = compute_physical_lba(lba);
    uint16_t sent = 0;
    uint16_t received = 0;
    uint8_t *pending = NULL;
    uint16_t slot = 0;
    bool ok = true;

    uint8_t uep0rxsave = R8_UEP0_RX_CTRL;
    uint8_t uep0txsave = R8_UEP0_TX_CTRL;
    PFIC_DisableIRQ(USBHS_IRQn);
    R8_UEP0_TX_CTRL = UEP_T_RES_NAK;
    R8_UEP0_RX_CTRL = UEP_R_RES_NAK;
    R8_UEP1_RX_CTRL |= RB_UEP_R_AUTOTOG;
    R8_USB_INT_FG = RB_USB_IF_TRANSFER;

    /* The interrupt handler has already received the first sector. */
    memcpy(UDisk_Out_Buf, endp1Rbuff, SECTOR_SIZE);
    while (sent < total_sectors) {
        uint8_t *sector = UDisk_Out_Buf + slot * SECTOR_SIZE;
        uint16_t next = (slot + 1 == UDISK_BUF_SECTORS) ? 0 : slot + 1;

        uint16_t index = received;
        bool have_input = index < total_sectors;
        if (have_input) {
            if (received && !wait_for_sector_usb2()) {
                ok = false;
                break;
            }
            received++;
            if (received < total_sectors)
                receive_sector_usb2(UDisk_Out_Buf + next * SECTOR_SIZE);
        }

        /* During the previous SD transfer, finish the pending sector
         * and prepare the newly received one. USB fills the next slot. */
        uint8_t *ready = sector;
        if (encrypt) {
            ready = pending;
            if (pending)
                phantomdrive_xts_finish(pending);
            if (have_input && slot)
                phantomdrive_xts_begin(sector, slot);
        } else {
            phantomdrive_snoop_write(sector, SECTOR_SIZE, lba + sent);
        }

        if (sent && !sd_write_stream_wait_gap()) {
            ok = false;
            break;
        }

        /* AES and SD share the DMA path, so run AES at the block gap.
         * A final iteration without input drains the last sector. */
        if (encrypt && have_input) {
            if (slot == 0) {
                phantomdrive_xts_prepare(physical_lba + index, total_sectors - index);
                phantomdrive_xts_begin(sector, slot);
            }
            phantomdrive_xts_aes(sector, true);
            pending = sector;
        }

        if (ready) {
            if (sent == 0)
                ok = sd_write_stream_start(physical_lba, ready, total_sectors);
            else
                sd_write_stream_next(ready);
            if (!ok)
                break;
            sent++;
        }
        slot = next;
    }

    if (sent) {
        if (ok)
            ok = sd_write_stream_finish();
        if (!sd_stream_stop(!ok) || !sd_wait_ready(WRITE_DAT0_TIMEOUT_MS))
            ok = false;
    }
    if (!ok) {
        bot_set_sense(SENSE_KEY_MEDIUM_ERROR, SENSE_ASC_WRITE_ERROR, CSW_STATUS_FAILED);
        /* The last block handed to SD has not been confirmed. */
        uint16_t confirmed = sent ? sent - 1 : 0;
        g_bot.residue = (uint32_t)(total_sectors - confirmed) * SECTOR_SIZE;
        if (received < total_sectors) {
            R8_UEP1_RX_CTRL = (R8_UEP1_RX_CTRL & ~RB_UEP_RRES_MASK) | UEP_R_RES_STALL;
            R8_USB_INT_FG = RB_USB_IF_TRANSFER;
        }
    }

    R32_UEP1_RX_DMA = (uint32_t)(uint8_t *)endp1Rbuff;
    R8_UEP1_RX_CTRL &= ~RB_UEP_R_AUTOTOG;
    R8_UEP0_TX_CTRL = uep0txsave;
    R8_UEP0_RX_CTRL = uep0rxsave;
    PFIC_EnableIRQ(USBHS_IRQn);
}

void msc_write_sectors(void)
{
    uint16_t total_sectors = g_bot.transfer_bytes_left / SECTOR_SIZE;
    uint32_t lba = g_bot.current_lba;

    g_bot.transfer_bytes_left = 0;

    write_stream_usb2(total_sectors, lba);

    bot_send_csw();
}
