#ifndef PHANTOMDRIVE_H_
#define PHANTOMDRIVE_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define STATE_LOCKED         0
#define STATE_UNLOCKED       1
#define STATE_UNLOCK_PENDING 2
#ifndef LOCKED_SECTORS
#define LOCKED_SECTORS  (16777216UL)  /* 8 GiB in sectors */
#endif

void phantomdrive_init(uint64_t unique_id);
void phantomdrive_snoop_write(uint8_t *buf, uint32_t len, uint32_t lba);
bool phantomdrive_get_unlock_pending(void);
bool phantomdrive_unlock_timeout_reached(void);
void phantomdrive_try_unlock(void);
bool phantomdrive_is_locked(void);
/* Prepare one ring of sector tweaks for the current MSC request. */
void phantomdrive_xts_prepare(uint32_t sd_lba, uint16_t remaining);
/* Begin, AES and finish must operate on one sector in order. */
void phantomdrive_xts_begin(uint8_t *sector, uint16_t slot);
void phantomdrive_xts_aes(uint8_t *sector, bool write);
void phantomdrive_xts_finish(uint8_t *sector);
void phantomdrive_ecdc_disable_data_path(void);

static inline uint32_t compute_physical_lba(uint32_t host_lba)
{
	if (!phantomdrive_is_locked())
		return host_lba + LOCKED_SECTORS;
	return host_lba;
}

#endif /* PHANTOMDRIVE_H_ */
