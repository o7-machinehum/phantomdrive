/* sd.c - Unified CH569 SD card driver
 *
 * Init sequence (SD Physical Layer Spec v6.00 Section 4.2):
 *   CMD0 -> CMD8 -> ACMD41 -> CMD2 -> CMD3 -> CMD9 -> CMD7 ->
 *   ACMD6 (4-bit) -> ACMD51 (SCR) -> CMD6 (High-Speed)
 *
 * Data transfers:
 *   - Single-sector CMD17 / CMD24 (used by FatFs unlock-file I/O)
 *   - Multi-sector ACMD23 + CMD25 + CMD12 write (used by MSC WRITE10)
 *   - Streaming CMD18 + AUTOGAPSTOP + CMD12 read (used by MSC READ10)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sd.h"
#include "CH56x_common.h"
#include "debug.h"
#include <string.h>

#define SD_SECTOR_SIZE              512U
#define SD_SWITCH_STATUS_LEN        64U
#define SD_SCR_LEN                  8U

#define SD_CMD_TIMEOUT_MS           1000U
#define SD_DATA_TIMEOUT_MS          2000U

#define SD_CMD0                     0U
#define SD_CMD2                     2U
#define SD_CMD3                     3U
#define SD_CMD6                     6U
#define SD_CMD7                     7U
#define SD_CMD8                     8U
#define SD_CMD9                     9U
#define SD_CMD12                    12U
#define SD_CMD17                    17U
#define SD_CMD18                    18U
#define SD_CMD23                    23U
#define SD_CMD24                    24U
#define SD_CMD25                    25U
#define SD_CMD41                    41U
#define SD_CMD51                    51U
#define SD_CMD55                    55U

#define SD_RESP_NONE                (0U << 8)
#define SD_RESP_R2                  (1U << 8)
#define SD_RESP_48                  (2U << 8)
#define SD_RESP_R1B                 (3U << 8)

#define SD_CMD_STD(idx)             (RB_EMMC_CKIDX | RB_EMMC_CKCRC | SD_RESP_48 | (idx))
#define SD_CMD_R1B(idx)             (RB_EMMC_CKIDX | RB_EMMC_CKCRC | SD_RESP_R1B | (idx))

#define SD_INIT_CLK_DIV             0x1FU /* 480 MHz / 31 / 64 ~= 242 kHz */
#define SD_DEFAULT_SPEED_CLK_DIV    20U   /* 480 MHz / 20 = 24 MHz */
#define SD_HIGH_SPEED_CLK_DIV       10U   /* 480 MHz / 10 = 48 MHz */

#define SD_CMD6_CHECK_HIGH_SPEED    0x00FFFFF1U
#define SD_CMD6_SET_HIGH_SPEED      0x80FFFFF1U
#define SD_SWITCH_G1_HIGH_SPEED     0x02U
#define SD_SWITCH_G1_RESULT_MASK    0x0FU

#define SD_ERROR_FLAGS (RB_EMMC_IF_FIFO_OV | RB_EMMC_IF_TRANERR | \
                        RB_EMMC_IF_DATTMO | RB_EMMC_IF_REIDX_ER | \
                        RB_EMMC_IF_RECRC_WR | RB_EMMC_IF_RE_TMOUT)

static uint32_t sd_sectors;
static uint16_t sd_rca;

/* CH569 eMMC DMA requires a 16-byte aligned buffer in RAMX. */
static __attribute__((aligned(16))) uint8_t sd_ctrl_buf[SD_SWITCH_STATUS_LEN]
	__attribute__((section(".DMADATA")));

#ifdef DEBUG
sd_write_profile_t sd_write_prof;

static inline uint32_t sd_prof_now(void) { return ~bsp_get_SysTickCNT_LSB(); }

static void sd_prof_add(uint64_t *sum, uint64_t *max, uint32_t start)
{
	uint32_t cycles = sd_prof_now() - start;

	*sum += cycles;
	if (cycles > *max)
		*max = cycles;
}

void sd_write_profile_reset(void)
{
	memset(&sd_write_prof, 0, sizeof(sd_write_prof));
}

#define SD_PROF_START(var)         uint32_t var = sd_prof_now()
#define SD_PROF_RESET(var)         do { var = sd_prof_now(); } while (0)
#define SD_PROF_ADD(field, start)  sd_prof_add(&sd_write_prof.field##_cycles, &sd_write_prof.field##_max_cycles, (start))
#define SD_PROF_INC(field, n)      do { sd_write_prof.field += (n); } while (0)
#else
#define SD_PROF_START(var)         ((void)0)
#define SD_PROF_RESET(var)         ((void)0)
#define SD_PROF_ADD(field, start)  ((void)0)
#define SD_PROF_INC(field, n)      ((void)0)
#endif

static inline bool sd_dat0_high(void)
{
	return (R32_EMMC_STATUS & RB_EMMC_DAT0STA) != 0;
}

static inline bool sd_timed_out(uint64_t start_ticks, uint32_t timeout_ms)
{
	return (bsp_get_tick() - start_ticks) >= (uint64_t)timeout_ms * bsp_get_nbtick_1ms();
}

static void sd_reset_data_logic(void)
{
	uint8_t ctrl = R8_EMMC_CONTROL & ~RB_EMMC_RST_LGC;

	R8_EMMC_CONTROL = ctrl | RB_EMMC_RST_LGC;
	R8_EMMC_CONTROL = ctrl;
	R32_EMMC_TRAN_MODE = 0;
	R16_EMMC_INT_FG = 0xffff;
}

static __attribute__((noinline)) bool sd_wait_flags(uint16_t flags, uint32_t timeout_ms)
{
	uint64_t start = bsp_get_tick();

	while (1) {
		uint16_t fg = R16_EMMC_INT_FG;
		if (fg & SD_ERROR_FLAGS)
			return false;
		if ((fg & flags) == flags) {
			R16_EMMC_INT_FG = flags;
			return true;
		}
		if (sd_timed_out(start, timeout_ms))
			return false;
	}
}

bool sd_wait_ready(uint32_t timeout_ms)
{
	uint64_t start = bsp_get_tick();

	while (!sd_dat0_high()) {
		if (R16_EMMC_INT_FG & SD_ERROR_FLAGS)
			return false;
		if (sd_timed_out(start, timeout_ms))
			return false;
	}
	return true;
}

static __attribute__((noinline)) bool sd_send_cmd(uint32_t arg, uint16_t cmd_set, uint32_t timeout_ms)
{
	R16_EMMC_INT_FG = 0xffff;
	R32_EMMC_ARGUMENT = arg;
	R16_EMMC_CMD_SET = cmd_set;
	return sd_wait_flags(RB_EMMC_IF_CMDDONE, timeout_ms);
}

static bool sd_send_app_cmd(uint16_t rca, uint32_t arg, uint16_t cmd_set, uint32_t timeout_ms)
{
	if (!sd_send_cmd((uint32_t)rca << 16, SD_CMD_STD(SD_CMD55), timeout_ms))
		return false;
	return sd_send_cmd(arg, cmd_set, timeout_ms);
}

/* Arm DMA and execute a single-block read command (CMD17, ACMD51, CMD6). */
static bool sd_exec_read_block(uint32_t arg, uint16_t cmd_set,
                               uint8_t *dma_buf, uint16_t block_len,
                               uint32_t timeout_ms)
{
	R16_EMMC_INT_FG = 0xffff;
	R32_EMMC_TRAN_MODE = 0;
	R32_EMMC_DMA_BEG1 = (uint32_t)dma_buf;
	R32_EMMC_BLOCK_CFG = ((uint32_t)block_len << 16) | 1U;
	__asm__ volatile("fence" ::: "memory");

	R32_EMMC_ARGUMENT = arg;
	R16_EMMC_CMD_SET = cmd_set;

	if (!sd_wait_flags(RB_EMMC_IF_CMDDONE, timeout_ms) ||
	    !sd_wait_flags(RB_EMMC_IF_TRANDONE, timeout_ms)) {
		sd_reset_data_logic();
		return false;
	}

	__asm__ volatile("fence" ::: "memory");
	R16_EMMC_INT_FG = 0xffff;
	return true;
}

static void sd_io_init(void)
{
	R32_PB_PU  |= bSDCMD | (0x1fU << 17);
	R32_PA_PU  |= (7U << 0);
	R32_PB_DIR |= bSDCK;

	R32_PA_DRV |= (7U << 0);
	R32_PB_DRV |= (0x1fU << 17) | bSDCMD | bSDCK;

	R8_EMMC_CONTROL = RB_EMMC_ALL_CLR | RB_EMMC_RST_LGC;
	R8_EMMC_CONTROL = RB_EMMC_DMAEN | bLW_OP_DAT0;
	R16_EMMC_CLK_DIV = RB_EMMC_CLKOE | RB_EMMC_PHASEINV | SD_INIT_CLK_DIV;

	R16_EMMC_INT_FG = 0xffff;
	/* Keep error flags enabled in hardware; PFIC IRQ stays disabled (polled). */
	R16_EMMC_INT_EN = SD_ERROR_FLAGS;
	R8_EMMC_TIMEOUT = 12;
}

static bool sd_read_ocr(void)
{
	for (uint8_t i = 0; i < 100; i++) {
		if (!sd_send_cmd(0, SD_CMD_STD(SD_CMD55), SD_CMD_TIMEOUT_MS)) {
			mDelaymS(20);
			continue;
		}
		mDelayuS(2);

		/* ACMD41: HCS=1 + 3.2-3.4V window; R3 has no CRC/index check. */
		if (sd_send_cmd(0x40FF8000U, SD_RESP_48 | SD_CMD41, SD_CMD_TIMEOUT_MS)) {
			uint32_t ocr = R32_EMMC_RESPONSE3;
			if (ocr & (1U << 31)) {
				/* Only SDHC/SDXC (CCS=1, sector-addressed) cards are supported. */
				return (ocr & (1U << 30)) != 0;
			}
		}
		mDelaymS(20);
	}
	return false;
}

static bool sd_read_csd(void)
{
	if (!sd_send_cmd((uint32_t)sd_rca << 16, SD_RESP_R2 | SD_CMD9, SD_CMD_TIMEOUT_MS))
		return false;

	uint32_t csd1 = R32_EMMC_RESPONSE1;
	uint32_t csd2 = R32_EMMC_RESPONSE2;
	uint32_t csd3 = R32_EMMC_RESPONSE3;

	/* CSD_STRUCTURE [127:126]: 1 = CSD v2.0 (SDHC/SDXC). */
	if ((csd3 >> 30) != 1U)
		return false;

	/* C_SIZE [69:48] is 22 bits; capacity = (C_SIZE + 1) * 1024 sectors. */
	uint32_t c_size = ((csd2 & 0x3fU) << 16) | (csd1 >> 16);
	sd_sectors = (c_size + 1U) << 10;
	return sd_sectors > 0;
}

static bool sd_enable_high_speed(void)
{
	memset(sd_ctrl_buf, 0, sizeof(sd_ctrl_buf));
	if (!sd_exec_read_block(SD_CMD6_CHECK_HIGH_SPEED, SD_CMD_STD(SD_CMD6),
	                        sd_ctrl_buf, SD_SWITCH_STATUS_LEN, SD_CMD_TIMEOUT_MS)) {
		log_printf("SD: CMD6 check failed, keeping default speed\r\n");
		return false;
	}

	if ((sd_ctrl_buf[13] & SD_SWITCH_G1_HIGH_SPEED) == 0) {
		log_printf("SD: high-speed unsupported\r\n");
		return false;
	}

	memset(sd_ctrl_buf, 0, sizeof(sd_ctrl_buf));
	if (!sd_exec_read_block(SD_CMD6_SET_HIGH_SPEED, SD_CMD_STD(SD_CMD6),
	                        sd_ctrl_buf, SD_SWITCH_STATUS_LEN, SD_CMD_TIMEOUT_MS)) {
		log_printf("SD: CMD6 switch failed, keeping default speed\r\n");
		return false;
	}

	if ((sd_ctrl_buf[16] & SD_SWITCH_G1_RESULT_MASK) != 1U) {
		log_printf("SD: high-speed not selected (g1=%u)\r\n",
		           sd_ctrl_buf[16] & SD_SWITCH_G1_RESULT_MASK);
		return false;
	}

	mDelayuS(2);
	log_printf("SD: high-speed mode enabled\r\n");
	return true;
}

bool sd_init(void)
{
	sd_sectors = 0;
	sd_rca = 0;
	sd_io_init();

	/* CMD0 twice for a clean reset. */
	if (!sd_send_cmd(0, SD_RESP_NONE | SD_CMD0, SD_CMD_TIMEOUT_MS))
		return false;
	mDelaymS(30);
	if (!sd_send_cmd(0, SD_RESP_NONE | SD_CMD0, SD_CMD_TIMEOUT_MS))
		return false;
	mDelaymS(30);

	/* CMD8 - voltage check (SD v2.0+). */
	bool cmd8_ok = false;
	for (uint8_t i = 0; i < 3; i++) {
		if (sd_send_cmd(0x01AAU, SD_CMD_STD(SD_CMD8), SD_CMD_TIMEOUT_MS)) {
			cmd8_ok = true;
			break;
		}
		mDelaymS(30);
	}
	if (!cmd8_ok)
		return false;

	if (!sd_read_ocr())
		return false;

	/* CMD2 - read CID. */
	if (!sd_send_cmd(0, SD_RESP_R2 | SD_CMD2, SD_CMD_TIMEOUT_MS))
		return false;

	/* CMD3 - get card RCA. */
	if (!sd_send_cmd(0, SD_CMD_STD(SD_CMD3), SD_CMD_TIMEOUT_MS))
		return false;
	sd_rca = (uint16_t)(R32_EMMC_RESPONSE3 >> 16);

	if (!sd_read_csd())
		return false;

	/* CMD7 - select card. */
	mDelaymS(5);
	if (!sd_send_cmd((uint32_t)sd_rca << 16, SD_CMD_STD(SD_CMD7), SD_CMD_TIMEOUT_MS))
		return false;

	/* ACMD6 - switch to 4-bit bus. */
	if (!sd_send_app_cmd(sd_rca, 0x2U, SD_CMD_STD(SD_CMD6), SD_CMD_TIMEOUT_MS))
		return false;
	R8_EMMC_CONTROL = (R8_EMMC_CONTROL & ~RB_EMMC_LW_MASK) | bLW_OP_DAT4;

	/* ACMD51 - read SCR to verify 4-bit data path. */
	if (!sd_send_cmd((uint32_t)sd_rca << 16, SD_CMD_STD(SD_CMD55), SD_CMD_TIMEOUT_MS))
		return false;
	if (!sd_exec_read_block(0, SD_CMD_STD(SD_CMD51), sd_ctrl_buf, SD_SCR_LEN, SD_CMD_TIMEOUT_MS))
		return false;

	uint16_t clk_div = sd_enable_high_speed() ? SD_HIGH_SPEED_CLK_DIV : SD_DEFAULT_SPEED_CLK_DIV;
	R16_EMMC_CLK_DIV = RB_EMMC_CLKMode | RB_EMMC_PHASEINV | RB_EMMC_CLKOE | clk_div;

	log_printf("SD: init OK\r\n");
	return true;
}

uint32_t sd_sector_count(void)
{
	return sd_sectors;
}

bool sd_read_one(uint32_t lba, uint8_t *dma_buf, uint32_t timeout_ms)
{
	if (lba >= sd_sectors)
		return false;
	if (!sd_wait_ready(timeout_ms))
		return false;
	return sd_exec_read_block(lba, SD_CMD_STD(SD_CMD17), dma_buf, SD_SECTOR_SIZE, timeout_ms);
}

bool sd_write_one(uint32_t lba, const uint8_t *dma_buf, uint32_t timeout_ms)
{
	if (lba >= sd_sectors)
		return false;
	if (!sd_wait_ready(timeout_ms))
		return false;

	R32_EMMC_TRAN_MODE = 0;
	if (!sd_send_cmd(lba, SD_CMD_STD(SD_CMD24), timeout_ms)) {
		sd_reset_data_logic();
		return false;
	}

	__asm__ volatile("fence" ::: "memory");
	R32_EMMC_TRAN_MODE = RB_EMMC_DMA_DIR;
	R32_EMMC_DMA_BEG1 = (uint32_t)dma_buf;
	R32_EMMC_BLOCK_CFG = (SD_SECTOR_SIZE << 16) | 1U;

	if (!sd_wait_flags(RB_EMMC_IF_TRANDONE, timeout_ms) || !sd_wait_ready(timeout_ms)) {
		sd_reset_data_logic();
		return false;
	}

	R32_EMMC_TRAN_MODE = 0;
	R16_EMMC_INT_FG = 0xffff;
	return true;
}

bool sd_write_multi(uint32_t lba, const uint8_t *dma_buf, uint16_t num_sectors)
{
	if (num_sectors == 0)
		return true;

	SD_PROF_INC(calls, 1);
	SD_PROF_INC(req_sectors, num_sectors);

	if (lba >= sd_sectors || num_sectors > sd_sectors - lba) {
		SD_PROF_INC(invalid_addr_errors, 1);
		return false;
	}

	/* Best-effort ACMD23 pre-erase hint for multi-block writes. */
	if (num_sectors > 1) {
		SD_PROF_START(acmd_start);
		bool ok = sd_send_app_cmd(sd_rca, num_sectors, SD_CMD_STD(SD_CMD23), SD_CMD_TIMEOUT_MS);
		SD_PROF_ADD(acmd23, acmd_start);
		if (!ok)
			SD_PROF_INC(acmd23_errors, 1);
	}

	SD_PROF_START(cmd25_start);
	bool cmd25_ok = sd_send_cmd(lba, SD_CMD_STD(SD_CMD25), SD_CMD_TIMEOUT_MS);
	SD_PROF_ADD(cmd25, cmd25_start);
	if (!cmd25_ok) {
		SD_PROF_INC(cmd25_errors, 1);
		sd_reset_data_logic();
		return false;
	}

	__asm__ volatile("fence" ::: "memory");
	R32_EMMC_TRAN_MODE = RB_EMMC_DMA_DIR;
	R32_EMMC_DMA_BEG1 = (uint32_t)dma_buf;
	R32_EMMC_BLOCK_CFG = (SD_SECTOR_SIZE << 16) | num_sectors;

	uint64_t data_deadline = bsp_get_tick();
	SD_PROF_START(data_start);
	SD_PROF_START(wait_start);
	while (1) {
		uint16_t fg = R16_EMMC_INT_FG;
		if ((fg & SD_ERROR_FLAGS) || sd_timed_out(data_deadline, SD_DATA_TIMEOUT_MS)) {
			SD_PROF_ADD(data, data_start);
			SD_PROF_INC(data_errors, 1);
			sd_reset_data_logic();
			return false;
		}
		if (fg & RB_EMMC_IF_BKGAP) {
			SD_PROF_ADD(bkgap_wait, wait_start);
			SD_PROF_INC(bkgaps, 1);
			/* CH569 resumes the next CMD25 block when RESPONSE3 (EMMC_WRITE_CONT) is written. */
			R32_EMMC_RESPONSE3 = 0;
			R16_EMMC_INT_FG = RB_EMMC_IF_BKGAP;
			data_deadline = bsp_get_tick();
			SD_PROF_RESET(wait_start);
		} else if (fg & RB_EMMC_IF_TRANDONE) {
			SD_PROF_ADD(trandone_wait, wait_start);
			break;
		}
	}
	SD_PROF_ADD(data, data_start);

	SD_PROF_START(cmd12_start);
	bool cmd12_ok = sd_send_cmd(0, SD_CMD_R1B(SD_CMD12), SD_CMD_TIMEOUT_MS);
	SD_PROF_ADD(cmd12, cmd12_start);
	SD_PROF_INC(done_sectors, (uint16_t)R32_EMMC_STATUS);
	if (!cmd12_ok) {
		SD_PROF_INC(cmd12_errors, 1);
		sd_reset_data_logic();
		return false;
	}

	R32_EMMC_TRAN_MODE = 0;
	R16_EMMC_INT_FG = 0xffff;
	return true;
}

bool sd_read_stream_start(uint32_t lba, uint8_t *dma_buf, uint16_t num_sectors)
{
	if (num_sectors == 0 || lba >= sd_sectors || num_sectors > sd_sectors - lba)
		return false;
	if (!sd_wait_ready(SD_DATA_TIMEOUT_MS))
		return false;

	R16_EMMC_INT_FG = 0xffff;
	R32_EMMC_DMA_BEG1 = (uint32_t)dma_buf;
	R32_EMMC_TRAN_MODE = RB_EMMC_AUTOGAPSTOP | RB_EMMC_GAP_STOP;
	R32_EMMC_BLOCK_CFG = (SD_SECTOR_SIZE << 16) | num_sectors;
	__asm__ volatile("fence" ::: "memory");

	R32_EMMC_ARGUMENT = lba;
	R16_EMMC_CMD_SET = SD_CMD_STD(SD_CMD18);
	return true;
}

sd_stream_event_t sd_read_stream_poll(void)
{
	uint16_t fg = R16_EMMC_INT_FG;

	if (fg & SD_ERROR_FLAGS)
		return SD_STREAM_ERROR;
	if (fg & RB_EMMC_IF_BKGAP)
		return SD_STREAM_BLOCK_GAP;
	if (fg & RB_EMMC_IF_TRANDONE)
		return SD_STREAM_DONE;
	return SD_STREAM_NONE;
}

void sd_read_stream_release_gap(void)
{
	__asm__ volatile("fence" ::: "memory");
	R32_EMMC_TRAN_MODE = RB_EMMC_AUTOGAPSTOP;
}

void sd_read_stream_ack_gap(uint8_t *next_dma_buf, bool release_gap)
{
	R16_EMMC_INT_FG = RB_EMMC_IF_BKGAP;
	R32_EMMC_DMA_BEG1 = (uint32_t)next_dma_buf;
	if (release_gap)
		sd_read_stream_release_gap();
}

void sd_read_stream_ack_done(void)
{
	R16_EMMC_INT_FG = RB_EMMC_IF_TRANDONE | RB_EMMC_IF_CMDDONE;
}

bool sd_read_stream_stop(bool had_error)
{
	if (had_error)
		sd_reset_data_logic();
	else
		R32_EMMC_TRAN_MODE = 0;

	bool ok = sd_send_cmd(0, SD_CMD_R1B(SD_CMD12), SD_CMD_TIMEOUT_MS);
	if (!ok)
		sd_reset_data_logic();
	else
		R16_EMMC_INT_FG = 0xffff;
	return ok;
}
