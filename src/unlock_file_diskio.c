/* unlock_file_diskio.c - FatFs diskio bridge to the unified SD driver
 * SPDX-License-Identifier: Apache-2.0
 */
#include "ff.h"
#include "diskio.h"
#include "bot_state.h"
#include "phantomdrive.h"
#include "sd.h"
#include "unlock_file_diskio.h"
#include <string.h>

#define FILE_IO_TIMEOUT_MS 1000U
#define FORMAT_TIMEOUT_MS  120000U

/* CH569 SD DMA requires a 16-byte aligned buffer in RAMX. */
static BYTE sector_buffer[SECTOR_SIZE] __attribute__((aligned(16)))
    __attribute__((section(".DMADATA")));
static bool initialized;
static bool formatting;
static uint64_t io_started_ticks;

void unlock_file_diskio_set_formatting(bool enabled)
{
    formatting = enabled;
}

void unlock_file_diskio_reset_timeout(void)
{
    io_started_ticks = bsp_get_tick();
}

static bool operation_timed_out(void)
{
    uint32_t limit_ms = formatting ? FORMAT_TIMEOUT_MS : FILE_IO_TIMEOUT_MS;
    return (bsp_get_tick() - io_started_ticks) >= (uint64_t)limit_ms * bsp_get_nbtick_1ms();
}

DSTATUS disk_status(BYTE pdrv)
{
    if (pdrv != 0 || !initialized || !phantomdrive_is_locked() ||
        sd_sector_count() < LOCKED_SECTORS)
        return STA_NOINIT;
    return 0;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    if (pdrv != 0)
        return STA_NOINIT;

    io_started_ticks = bsp_get_tick();
    initialized = true;
    return disk_status(pdrv);
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv != 0 || buff == NULL || count == 0 ||
        sector >= LOCKED_SECTORS || count > LOCKED_SECTORS - sector)
        return RES_PARERR;
    if (disk_status(pdrv) & STA_NOINIT)
        return RES_NOTRDY;

    for (UINT i = 0; i < count; i++) {
        if (operation_timed_out() ||
            !sd_read_one((uint32_t)(sector + i), sector_buffer, FILE_IO_TIMEOUT_MS)) {
            initialized = false;
            return RES_ERROR;
        }
        memcpy(buff + i * SECTOR_SIZE, sector_buffer, SECTOR_SIZE);
    }
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv != 0 || buff == NULL || count == 0 ||
        sector >= LOCKED_SECTORS || count > LOCKED_SECTORS - sector)
        return RES_PARERR;
    if (disk_status(pdrv) & STA_NOINIT)
        return RES_NOTRDY;

    for (UINT i = 0; i < count; i++) {
        memcpy(sector_buffer, buff + i * SECTOR_SIZE, SECTOR_SIZE);
        if (operation_timed_out() ||
            !sd_write_one((uint32_t)(sector + i), sector_buffer, FILE_IO_TIMEOUT_MS)) {
            initialized = false;
            return RES_ERROR;
        }
    }
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    if (pdrv != 0)
        return RES_PARERR;
    if (disk_status(pdrv) & STA_NOINIT)
        return RES_NOTRDY;

    if (cmd == CTRL_SYNC) {
        if (operation_timed_out() || !sd_wait_ready(FILE_IO_TIMEOUT_MS)) {
            initialized = false;
            return RES_ERROR;
        }
        return RES_OK;
    }
    if (buff == NULL)
        return RES_PARERR;

    switch (cmd) {
        case GET_SECTOR_COUNT:
            *(LBA_t *)buff = LOCKED_SECTORS;
            return RES_OK;
        case GET_SECTOR_SIZE:
            *(WORD *)buff = SECTOR_SIZE;
            return RES_OK;
        case GET_BLOCK_SIZE:
            *(DWORD *)buff = 1;
            return RES_OK;
        default:
            return RES_PARERR;
    }
}
