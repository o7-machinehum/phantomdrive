#include "phantomdrive.h"
#include "phantomdrive_crypto.h"
#include "bot.h"
#include "CH56x_ecdc.h"

static uint32_t xts_data_key[8];
static uint32_t xts_tweak_key[8];

typedef struct {
	uint32_t w[4];
} xts_block_t;

static xts_block_t xts_tweaks[UDISK_BUF_SECTORS];

static void xts_normalize_tweak(xts_block_t *tweak)
{
	uint8_t *byte = (uint8_t *)tweak;

	for (size_t i = 0; i < sizeof(*tweak) / 2; i++) {
		uint8_t tmp = byte[i];
		byte[i] = byte[sizeof(*tweak) - 1 - i];
		byte[sizeof(*tweak) - 1 - i] = tmp;
	}
}

void phantomdrive_crypto_unlock(const uint8_t *password, size_t pw_len,
                                uint8_t salt[KDF_SALT_SIZE])
{
	derive_key(password, pw_len, salt, (uint8_t *)xts_data_key);
	salt[0]++;
	derive_key(password, pw_len, salt, (uint8_t *)xts_tweak_key);
}

static void xts_mul_alpha(xts_block_t *tweak)
{
	uint32_t carry = tweak->w[3] >> 31;

	tweak->w[3] = (tweak->w[3] << 1) | (tweak->w[2] >> 31);
	tweak->w[2] = (tweak->w[2] << 1) | (tweak->w[1] >> 31);
	tweak->w[1] = (tweak->w[1] << 1) | (tweak->w[0] >> 31);
	tweak->w[0] <<= 1;
	if (carry)
		tweak->w[0] ^= 0x87;
}

/* Only one sector at a time is between the two XTS XOR passes. Keep
 * its expanded tweaks in CPU RAM so the second pass is just an XOR. */
static uint32_t xts_mask[SECTOR_SIZE / sizeof(uint32_t)];

void phantomdrive_xts_begin(uint8_t *restrict sector, uint16_t slot)
{
	xts_block_t tweak = xts_tweaks[slot];
	uint32_t *word = (uint32_t *)sector;
	uint32_t *mask = xts_mask;

	for (size_t block = 0; block < SECTOR_SIZE / 16; block++) {
		for (size_t i = 0; i < 4; i++) {
			mask[i] = tweak.w[i];
			word[i] ^= tweak.w[i];
		}
		word += 4;
		mask += 4;
		xts_mul_alpha(&tweak);
	}
}

void phantomdrive_xts_finish(uint8_t *restrict sector)
{
	uint32_t *word = (uint32_t *)sector;

	for (size_t i = 0; i < SECTOR_SIZE / sizeof(*word); i += 4) {
		word[i]     ^= xts_mask[i];
		word[i + 1] ^= xts_mask[i + 1];
		word[i + 2] ^= xts_mask[i + 2];
		word[i + 3] ^= xts_mask[i + 3];
	}
}

static void xts_make_tweaks(uint32_t sd_lba, uint16_t num_sectors)
{
	xts_block_t tweak_input = {0};

	ECDC_Init(MODE_AES_ECB, ECDCCLK_240MHZ, KEYLENGTH_256BIT,
	          (puint32_t)xts_tweak_key, 0);
	ECDC_Excute(SINGLEREGISTER_ENCRY, MODE_BIG_ENDIAN);

	for (uint16_t i = 0; i < num_sectors; i++) {
		tweak_input.w[1] = sd_lba + i;
		ECDC_SingleRegister((puint32_t)tweak_input.w,
		                    (puint32_t)xts_tweaks[i].w);
		/* ECDC returns the AES result in reverse byte order; normalize it
		 * before XTS multiplication so the disk format matches OpenSSL. */
		xts_normalize_tweak(&xts_tweaks[i]);
	}
}

void phantomdrive_xts_prepare(uint32_t sd_lba, uint16_t remaining)
{
	uint16_t count = remaining < UDISK_BUF_SECTORS ? remaining : UDISK_BUF_SECTORS;
	xts_make_tweaks(sd_lba, count);

	ECDC_Init(MODE_AES_ECB, ECDCCLK_240MHZ, KEYLENGTH_256BIT,
	          (puint32_t)xts_data_key, 0);
}

void phantomdrive_xts_aes(uint8_t *sector, bool write)
{
	/* The CH569 shares the ECDC data path with SD. Only run self-DMA
	 * at a block boundary and disconnect it before resuming SD. */
	ECDC_Excute(write ? SELFDMA_ENCRY : SELFDMA_DECRY, MODE_LITTLE_ENDIAN);
	ECDC_SelfDMA((uint32_t)sector, SECTOR_SIZE / 16);
	phantomdrive_ecdc_disable_data_path();
}
