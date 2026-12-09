/* sd.h - Unified CH569 SD card driver (init, single/multi-block, and streaming I/O)
 *
 * Uses polling over R16_EMMC_INT_FG with SysTick timeouts rather than
 * EMMC_IRQHandler so error handling works consistently across init, MSC, and FatFs.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SD_H_
#define SD_H_

#include <stdbool.h>
#include <stdint.h>

typedef enum {
	SD_STREAM_NONE = 0,
	SD_STREAM_BLOCK_GAP,
	SD_STREAM_DONE,
	SD_STREAM_ERROR,
} sd_stream_event_t;

/* Initialize the CH569 eMMC controller and SDHC/SDXC card. */
bool sd_init(void);

/* Total number of 512-byte sectors reported by CSD v2.0. */
uint32_t sd_sector_count(void);

/* Wait for DAT0 to return high (card not busy) within timeout_ms. */
bool sd_wait_ready(uint32_t timeout_ms);

/* Single-sector CMD17/CMD24 transfers (dma_buf must be 16-byte aligned in RAMX). */
bool sd_read_one(uint32_t lba, uint8_t *dma_buf, uint32_t timeout_ms);
bool sd_write_one(uint32_t lba, const uint8_t *dma_buf, uint32_t timeout_ms);

/* Multi-sector ACMD23 + CMD25 + CMD12 write (caller waits on sd_wait_ready). */
bool sd_write_multi(uint32_t lba, const uint8_t *dma_buf, uint16_t num_sectors);

/* Streaming CMD18 read with AUTOGAPSTOP for USB/SD pipelining. */
bool sd_read_stream_start(uint32_t lba, uint8_t *dma_buf, uint16_t num_sectors);
sd_stream_event_t sd_read_stream_poll(void);
void sd_read_stream_ack_gap(uint8_t *next_dma_buf, bool release_gap);
void sd_read_stream_release_gap(void);
void sd_read_stream_ack_done(void);
bool sd_read_stream_stop(bool had_error);

#endif /* SD_H_ */
