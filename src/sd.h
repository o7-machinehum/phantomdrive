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

#ifdef DEBUG
typedef struct {
	uint64_t acmd23_cycles;
	uint64_t acmd23_max_cycles;
	uint64_t cmd25_cycles;
	uint64_t cmd25_max_cycles;
	uint64_t data_cycles;
	uint64_t data_max_cycles;
	uint64_t bkgap_wait_cycles;
	uint64_t bkgap_wait_max_cycles;
	uint64_t trandone_wait_cycles;
	uint64_t trandone_wait_max_cycles;
	uint64_t cmd12_cycles;
	uint64_t cmd12_max_cycles;
	uint32_t calls;
	uint32_t req_sectors;
	uint32_t done_sectors;
	uint32_t bkgaps;
	uint32_t invalid_addr_errors;
	uint32_t acmd23_errors;
	uint32_t cmd25_errors;
	uint32_t data_errors;
	uint32_t cmd12_errors;
} sd_write_profile_t;

extern sd_write_profile_t sd_write_prof;
void sd_write_profile_reset(void);
#endif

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
