/* bot.h - USB Mass Storage Bulk-Only Transport (BOT) & SCSI layer
 *
 * [ref/USB_MSC_Bulk_Only_Transport_v1.0.pdf]
 * [ref/SCSI_Block_Commands_SBC3_r25.pdf]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BOT_H_
#define BOT_H_

#include <stdbool.h>
#include <stdint.h>
#include "CH56x_common.h"

#define SECTOR_SIZE             512U
#define CBW_SIZE                31U
#define CSW_SIZE                13U
/* Two 30 KiB buffers leave room for USB and SD DMA within 64 KiB RAMX. */
#define UDISK_BUF_SIZE          (1024U * 30U)  /* 30 KiB = 60 sectors */
#define UDISK_BUF_SECTORS       (UDISK_BUF_SIZE / SECTOR_SIZE)

/* SCSI Sense Keys / ASC */
#define SENSE_KEY_NO_ERROR          0x00U
#define SENSE_ASC_NO_ERROR          0x00U
#define SENSE_KEY_MEDIUM_ERROR      0x03U
#define SENSE_ASC_WRITE_ERROR       0x0CU
#define SENSE_ASC_READ_ERROR        0x11U
#define SENSE_KEY_ILLEGAL_REQUEST   0x05U
#define SENSE_ASC_INVALID_COMMAND   0x20U
#define SENSE_ASC_LBA_OUT_OF_RANGE  0x21U

/* CSW Status */
#define CSW_STATUS_PASSED           0x00U
#define CSW_STATUS_FAILED           0x01U
#define CSW_STATUS_PHASE_ERROR      0x02U

/* BOT transfer flags (also inspected by CH56x_usb20_devbulk.c) */
#define BOT_FLAG_DATA_IN            0x01U
#define BOT_FLAG_DATA_OUT           0x02U
#define BOT_FLAG_CSW_PENDING        0x04U

/* MSC class requests (used by CH56x_usb20_devbulk.c) */
#define CMD_UDISK_RESET             0xFFU
#define CMD_UDISK_GET_MAX_LUN       0xFEU

typedef struct {
    volatile uint8_t  transfer_flags;
    volatile uint32_t capacity;
    volatile uint8_t  cbw_tag[4];
    volatile uint8_t  sense_key;
    volatile uint8_t  sense_asc;
    volatile uint8_t  csw_status;
    volatile uint32_t transfer_bytes_left;
    volatile uint32_t residue;
    volatile uint32_t current_lba;
    volatile uint16_t pack_size;
    volatile bool     read_pending;      /* ISR -> main loop flag */
    volatile bool     write_pending;     /* ISR -> main loop flag */
} bot_state_t;

extern bot_state_t g_bot;

extern __attribute__((aligned(16))) uint8_t UDisk_In_Buf[UDISK_BUF_SIZE]
    __attribute__((section(".DMADATA")));
extern __attribute__((aligned(16))) uint8_t UDisk_Out_Buf[UDISK_BUF_SIZE]
    __attribute__((section(".DMADATA")));

void bot_set_sense(uint8_t key, uint8_t asc, uint8_t status);
void bot_handle_bulk_in(void);
void bot_handle_bulk_out(uint8_t *pbuf, uint16_t packlen);
void bot_send_csw(void);
bool bot_usb_is_idle(void);
void bot_poll(void);

#endif /* BOT_H_ */
