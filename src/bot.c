/* bot.c - USB Mass Storage Bulk-Only Transport (BOT) & SCSI dispatch
 *
 * Host PC <--USB--> BOT (this file) <--SCSI--> msc_read / msc_write
 *
 * [ref/USB_MSC_Bulk_Only_Transport_v1.0.pdf]
 * [ref/SCSI_Block_Commands_SBC3_r25.pdf]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "bot.h"
#include "msc_read.h"
#include "msc_write.h"
#include "phantomdrive.h"
#include "CH56x_usb20_devbulk.h"
#include <string.h>

#define UNLOCK_IDLE_MS              500U
#define REQUEST_SENSE_SIZE          18U
#define INQUIRY_RESPONSE_SIZE       36U

/* Supported SCSI opcodes */
#define SCSI_TEST_UNIT_READY        0x00U
#define SCSI_REQUEST_SENSE          0x03U
#define SCSI_INQUIRY                0x12U
#define SCSI_MODE_SENSE6            0x1AU
#define SCSI_START_STOP_UNIT        0x1BU
#define SCSI_PREVENT_ALLOW_REMOVAL  0x1EU
#define SCSI_READ_FORMAT_CAPACITIES 0x23U
#define SCSI_READ_CAPACITY10        0x25U
#define SCSI_READ10                 0x28U
#define SCSI_WRITE10                0x2AU
#define SCSI_WRITE_AND_VERIFY10     0x2EU
#define SCSI_VERIFY10               0x2FU
#define SCSI_SYNCHRONIZE_CACHE10    0x35U
#define SCSI_MODE_SENSE10           0x5AU

/* CBW layout offsets (USB MSC BOT v1.0 Section 5.1) */
#define CBW_OFF_SIG                 0U
#define CBW_OFF_TAG                 4U
#define CBW_OFF_DATA_LEN            8U
#define CBW_OFF_FLAGS               12U
#define CBW_OFF_CDB                 15U

bot_state_t g_bot = { .pack_size = SECTOR_SIZE };

__attribute__((aligned(16))) uint8_t UDisk_In_Buf[UDISK_BUF_SIZE]
    __attribute__((section(".DMADATA")));
__attribute__((aligned(16))) uint8_t UDisk_Out_Buf[UDISK_BUF_SIZE]
    __attribute__((section(".DMADATA")));

static const uint8_t inquiry_response[INQUIRY_RESPONSE_SIZE] = {
    0x00, 0x80, 0x02, 0x02, 0x1F, 0x00, 0x00, 0x00,
    'R', 'K', 'l', 'a', 'b', 's', ' ', ' ',           /* Vendor (8 B) */
    'P', 'h', 'a', 'n', 't', 'o', 'm', 'd',           /* Product (16 B) */
    'r', 'i', 'v', 'e', ' ', ' ', ' ', ' ',
    '1', '.', '0', ' '                                /* Revision (4 B) */
};

static uint8_t scsi_resp_buf[INQUIRY_RESPONSE_SIZE];
static const uint8_t *response_ptr;
static uint8_t active_opcode;

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

void bot_set_sense(uint8_t key, uint8_t asc, uint8_t status)
{
    g_bot.sense_key  = key;
    g_bot.sense_asc  = asc;
    g_bot.csw_status = status;
}

static void bot_stall_data_endpoints(void)
{
    if (g_bot.transfer_flags & BOT_FLAG_DATA_IN) {
        R8_UEP1_TX_CTRL = (R8_UEP1_TX_CTRL & ~RB_UEP_TRES_MASK) | UEP_T_RES_STALL;
        g_bot.transfer_flags &= ~BOT_FLAG_DATA_IN;
    }
    if (g_bot.transfer_flags & BOT_FLAG_DATA_OUT) {
        R8_UEP1_RX_CTRL = (R8_UEP1_RX_CTRL & ~RB_UEP_RRES_MASK) | UEP_R_RES_STALL;
        g_bot.transfer_flags &= ~BOT_FLAG_DATA_OUT;
    }
}

static void bot_fail_command(uint8_t key, uint8_t asc, uint8_t status)
{
    bot_set_sense(key, asc, status);
    g_bot.residue = g_bot.transfer_bytes_left;
    g_bot.transfer_bytes_left = 0;
    bot_stall_data_endpoints();
}

static bool scsi_expect_no_data(void)
{
    if (g_bot.transfer_flags & (BOT_FLAG_DATA_IN | BOT_FLAG_DATA_OUT)) {
        bot_fail_command(SENSE_KEY_ILLEGAL_REQUEST, SENSE_ASC_INVALID_COMMAND,
                         CSW_STATUS_PHASE_ERROR);
        return false;
    }
    return true;
}

static void scsi_reply_in(const uint8_t *data, uint32_t size)
{
    if (g_bot.transfer_flags & BOT_FLAG_DATA_OUT) {
        bot_fail_command(SENSE_KEY_ILLEGAL_REQUEST, SENSE_ASC_INVALID_COMMAND,
                         CSW_STATUS_PHASE_ERROR);
        return;
    }

    uint32_t send_len = g_bot.transfer_bytes_left;
    if (send_len > size)
        send_len = size;

    g_bot.residue = g_bot.transfer_bytes_left - send_len;
    g_bot.transfer_bytes_left = send_len;
    response_ptr = data;
}

static void scsi_handle_rw10(const uint8_t *cdb, bool is_write)
{
    uint32_t lba = get_be32(cdb + 2);
    uint16_t sectors = get_be16(cdb + 7);
    uint32_t expected_bytes = (uint32_t)sectors * SECTOR_SIZE;
    uint8_t wanted_flag = is_write ? BOT_FLAG_DATA_OUT : BOT_FLAG_DATA_IN;
    uint8_t wrong_flag  = is_write ? BOT_FLAG_DATA_IN  : BOT_FLAG_DATA_OUT;

    if (sectors == 0) {
        if (!scsi_expect_no_data())
            return;
        bot_set_sense(SENSE_KEY_NO_ERROR, SENSE_ASC_NO_ERROR, CSW_STATUS_PASSED);
        return;
    }

    if ((g_bot.transfer_flags & wrong_flag) ||
        !(g_bot.transfer_flags & wanted_flag) ||
        g_bot.transfer_bytes_left != expected_bytes) {
        bot_fail_command(SENSE_KEY_ILLEGAL_REQUEST, SENSE_ASC_INVALID_COMMAND,
                         CSW_STATUS_PHASE_ERROR);
        return;
    }

    uint32_t capacity = g_bot.capacity;
    if (lba >= capacity || (uint32_t)sectors > capacity - lba) {
        bot_fail_command(SENSE_KEY_ILLEGAL_REQUEST, SENSE_ASC_LBA_OUT_OF_RANGE,
                         CSW_STATUS_FAILED);
        return;
    }

    g_bot.current_lba = lba;
    g_bot.transfer_bytes_left = expected_bytes;
    g_bot.residue = 0;
    bot_set_sense(SENSE_KEY_NO_ERROR, SENSE_ASC_NO_ERROR, CSW_STATUS_PASSED);
}

static void scsi_dispatch(const uint8_t *cdb)
{
    active_opcode = cdb[0];

    switch (active_opcode) {
        case SCSI_INQUIRY:
            bot_set_sense(SENSE_KEY_NO_ERROR, SENSE_ASC_NO_ERROR, CSW_STATUS_PASSED);
            scsi_reply_in(inquiry_response, sizeof(inquiry_response));
            break;

        case SCSI_READ_FORMAT_CAPACITIES:
            memset(scsi_resp_buf, 0, 12);
            scsi_resp_buf[3] = 0x08;
            put_be32(scsi_resp_buf + 4, g_bot.capacity);
            scsi_resp_buf[8] = 0x02; /* Formatted media */
            scsi_resp_buf[10] = (SECTOR_SIZE >> 8) & 0xFFU;
            scsi_resp_buf[11] = SECTOR_SIZE & 0xFFU;
            bot_set_sense(SENSE_KEY_NO_ERROR, SENSE_ASC_NO_ERROR, CSW_STATUS_PASSED);
            scsi_reply_in(scsi_resp_buf, 12);
            break;

        case SCSI_READ_CAPACITY10: {
            uint32_t last_lba = g_bot.capacity ? (g_bot.capacity - 1U) : 0U;
            put_be32(scsi_resp_buf + 0, last_lba);
            put_be32(scsi_resp_buf + 4, SECTOR_SIZE);
            bot_set_sense(SENSE_KEY_NO_ERROR, SENSE_ASC_NO_ERROR, CSW_STATUS_PASSED);
            scsi_reply_in(scsi_resp_buf, 8);
            break;
        }

        case SCSI_READ10:
            scsi_handle_rw10(cdb, false);
            break;

        case SCSI_WRITE10:
        case SCSI_WRITE_AND_VERIFY10:
            /* Verification is not implemented; WRITE AND VERIFY behaves like WRITE(10). */
            scsi_handle_rw10(cdb, true);
            break;

        case SCSI_MODE_SENSE6:
            memset(scsi_resp_buf, 0, 12);
            scsi_resp_buf[0] = 0x0B; /* Mode data length */
            scsi_resp_buf[3] = 0x08; /* Block descriptor length */
            put_be32(scsi_resp_buf + 4, g_bot.capacity);
            put_be32(scsi_resp_buf + 8, SECTOR_SIZE);
            bot_set_sense(SENSE_KEY_NO_ERROR, SENSE_ASC_NO_ERROR, CSW_STATUS_PASSED);
            scsi_reply_in(scsi_resp_buf, 12);
            break;

        case SCSI_MODE_SENSE10:
            if (cdb[2] != 0x3FU) {
                bot_fail_command(SENSE_KEY_ILLEGAL_REQUEST, SENSE_ASC_INVALID_COMMAND,
                                 CSW_STATUS_FAILED);
                break;
            }
            memset(scsi_resp_buf, 0, 16);
            scsi_resp_buf[1] = 0x0E; /* Mode data length */
            scsi_resp_buf[7] = 0x08; /* Block descriptor length */
            put_be32(scsi_resp_buf + 8, g_bot.capacity);
            put_be32(scsi_resp_buf + 12, SECTOR_SIZE);
            bot_set_sense(SENSE_KEY_NO_ERROR, SENSE_ASC_NO_ERROR, CSW_STATUS_PASSED);
            scsi_reply_in(scsi_resp_buf, 16);
            break;

        case SCSI_REQUEST_SENSE:
            /* Report saved sense from the previous command without overwriting it. */
            memset(scsi_resp_buf, 0, REQUEST_SENSE_SIZE);
            scsi_resp_buf[0]  = 0x70;
            scsi_resp_buf[2]  = g_bot.sense_key;
            scsi_resp_buf[7]  = 0x0A;
            scsi_resp_buf[12] = g_bot.sense_asc;
            g_bot.csw_status = CSW_STATUS_PASSED;
            scsi_reply_in(scsi_resp_buf, REQUEST_SENSE_SIZE);
            break;

        case SCSI_TEST_UNIT_READY:
        case SCSI_PREVENT_ALLOW_REMOVAL:
        case SCSI_VERIFY10:
        case SCSI_START_STOP_UNIT:
        case SCSI_SYNCHRONIZE_CACHE10:
            if (scsi_expect_no_data())
                bot_set_sense(SENSE_KEY_NO_ERROR, SENSE_ASC_NO_ERROR, CSW_STATUS_PASSED);
            break;

        default:
            /* Stall EP1 IN even on zero-length unknown commands per existing recovery flow. */
            g_bot.transfer_flags |= BOT_FLAG_DATA_IN;
            bot_fail_command(SENSE_KEY_ILLEGAL_REQUEST, SENSE_ASC_INVALID_COMMAND,
                             CSW_STATUS_FAILED);
            break;
    }
}

static void bot_send_response_data(void)
{
    uint32_t len = g_bot.transfer_bytes_left;

    if (len > g_bot.pack_size) {
        len = g_bot.pack_size;
        g_bot.transfer_bytes_left -= len;
    } else {
        g_bot.transfer_bytes_left = 0;
        g_bot.transfer_flags &= ~BOT_FLAG_DATA_IN;
    }

    memcpy(endp1Tbuff, response_ptr, len);
    response_ptr += len;
    R16_UEP1_T_LEN = (uint16_t)len;
    R32_UEP1_TX_DMA = (uint32_t)(uint8_t *)endp1Tbuff;
    R8_UEP1_TX_CTRL = (R8_UEP1_TX_CTRL & ~RB_UEP_TRES_MASK) | UEP_T_RES_ACK;
}

void bot_send_csw(void)
{
    uint8_t csw[CSW_SIZE];

    g_bot.transfer_flags = 0;

    csw[0] = 'U';
    csw[1] = 'S';
    csw[2] = 'B';
    csw[3] = 'S';
    csw[4] = g_bot.cbw_tag[0];
    csw[5] = g_bot.cbw_tag[1];
    csw[6] = g_bot.cbw_tag[2];
    csw[7] = g_bot.cbw_tag[3];
    put_le32(csw + 8, g_bot.residue);
    csw[12] = g_bot.csw_status;

    memcpy(endp1Tbuff, csw, CSW_SIZE);
    R16_UEP1_T_LEN = CSW_SIZE;
    R32_UEP1_TX_DMA = (uint32_t)(uint8_t *)endp1Tbuff;
    R8_UEP1_TX_CTRL = (R8_UEP1_TX_CTRL & ~RB_UEP_TRES_MASK) | UEP_T_RES_ACK;
}

void bot_handle_bulk_in(void)
{
    if (g_bot.transfer_flags & BOT_FLAG_DATA_IN) {
        if (active_opcode == SCSI_READ10)
            g_bot.read_pending = true;
        else
            bot_send_response_data();
    } else if (g_bot.transfer_flags & BOT_FLAG_CSW_PENDING) {
        bot_send_csw();
    }
}

/* Called from USBHS_IRQHandler on EP1 OUT */
void bot_handle_bulk_out(uint8_t *pbuf, uint16_t packlen)
{
    if (g_bot.transfer_flags & BOT_FLAG_DATA_OUT) {
        g_bot.write_pending = true;
        return;
    }

    /* Ignore unexpected OUT packets while a previous command is still active. */
    if (g_bot.transfer_flags || g_bot.read_pending || g_bot.write_pending)
        return;

    if (packlen != CBW_SIZE)
        return;

    if (memcmp(pbuf + CBW_OFF_SIG, "USBC", 4) != 0) {
        g_bot.transfer_flags |= BOT_FLAG_DATA_IN | BOT_FLAG_DATA_OUT;
        bot_fail_command(SENSE_KEY_ILLEGAL_REQUEST, SENSE_ASC_INVALID_COMMAND,
                         CSW_STATUS_PHASE_ERROR);
        return;
    }

    g_bot.cbw_tag[0] = pbuf[CBW_OFF_TAG + 0];
    g_bot.cbw_tag[1] = pbuf[CBW_OFF_TAG + 1];
    g_bot.cbw_tag[2] = pbuf[CBW_OFF_TAG + 2];
    g_bot.cbw_tag[3] = pbuf[CBW_OFF_TAG + 3];

    g_bot.transfer_bytes_left = get_le32(pbuf + CBW_OFF_DATA_LEN);
    g_bot.residue = 0;

    if (g_bot.transfer_bytes_left > 0) {
        if (pbuf[CBW_OFF_FLAGS] & 0x80U)
            g_bot.transfer_flags |= BOT_FLAG_DATA_IN;
        else
            g_bot.transfer_flags |= BOT_FLAG_DATA_OUT;
    }
    g_bot.transfer_flags |= BOT_FLAG_CSW_PENDING;

    scsi_dispatch(pbuf + CBW_OFF_CDB);

    if ((g_bot.transfer_flags & BOT_FLAG_DATA_OUT) == 0) {
        if (g_bot.transfer_flags & BOT_FLAG_DATA_IN) {
            if (active_opcode == SCSI_READ10)
                g_bot.read_pending = true;
            else
                bot_send_response_data();
        } else if ((R8_UEP1_TX_CTRL & RB_UEP_TRES_MASK) != UEP_T_RES_STALL &&
                   (R8_UEP1_RX_CTRL & RB_UEP_RRES_MASK) != UEP_R_RES_STALL) {
            bot_send_csw();
        }
    }
}

bool bot_usb_is_idle(void)
{
    if (g_bot.transfer_flags || g_bot.read_pending || g_bot.write_pending)
        return false;

    if ((R8_UEP1_TX_CTRL & RB_UEP_TRES_MASK) != UEP_T_RES_NAK)
        return false;

    if (R8_USB_INT_FG & (RB_USB_IF_TRANSFER | RB_USB_IF_SETUOACT | RB_USB_IF_BUSRST))
        return false;

    return true;
}

void bot_poll(void)
{
    static uint64_t last_write_ms;
    static uint64_t last_check_ms;

    if (g_bot.read_pending) {
        g_bot.read_pending = false;
        msc_read_sectors();
    }

    if (g_bot.write_pending) {
        g_bot.write_pending = false;
        msc_write_sectors();
        last_write_ms = bsp_get_tick() / bsp_get_nbtick_1ms();

        PFIC_DisableIRQ(USBHS_IRQn);
        if ((R8_UEP1_RX_CTRL & RB_UEP_RRES_MASK) == UEP_R_RES_NAK && !g_bot.write_pending)
            R8_UEP1_RX_CTRL = (R8_UEP1_RX_CTRL & ~RB_UEP_RRES_MASK) | UEP_R_RES_ACK;
        PFIC_EnableIRQ(USBHS_IRQn);
    }

    if (!phantomdrive_get_unlock_pending())
        return;

    uint64_t now = bsp_get_tick() / bsp_get_nbtick_1ms();
    if (!phantomdrive_unlock_timeout_reached()) {
        if (now - last_write_ms < UNLOCK_IDLE_MS)
            return;
        if (now - last_check_ms < UNLOCK_IDLE_MS)
            return;
    }

    last_check_ms = now;
    phantomdrive_try_unlock();
}
