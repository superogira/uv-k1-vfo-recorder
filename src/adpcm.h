#ifndef VFOREC_ADPCM_H
#define VFOREC_ADPCM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Audio format: 8 kHz, 4-bit IMA-ADPCM (2 samples/byte = 4,000 B/s). */
#define REC_SAMPLE_RATE     8000u
#define REC_BYTES_PER_SEC   4000u

/* External flash layout: user firmware slots 1..4 only (slot 0 is backup). */
#define REC_FW_SLOT_MIN     1u
#define REC_FW_SLOT_MAX     4u
#define REC_FW_SLOT_BASE    0x00020000u
#define REC_FW_SLOT_STRIDE  0x00020000u   /* 128 KiB per slot */
#define REC_FW_SLOT_HDR     0x00001000u   /* first 4 KiB untouched header sector */
#define REC_FLASH_SECTOR    0x00001000u   /* 4 KiB erase unit */

/* Supported fixed clip lengths (sectors per clip). */
#define REC_CLIP_4S         4u            /* 16 KiB -> 7 clips/slot, 4.09 s max */
#define REC_CLIP_8S         8u            /* 32 KiB -> 3 clips/slot, 8.19 s max */
#define REC_MAX_CLIPS       28u           /* 4 slots * 7 clips/slot */

/* Clip header stored at the start of each clip slot (written LAST on commit). */
#define REC_CLIP_MAGIC      0x50415256u   /* "VRAP" */
#define REC_CLIP_HDR_SIZE   16u

#define REC_FLAG_MOD_MASK   0x03u         /* 0=FM, 1=AM, 2=USB */
#define REC_FLAG_NARROW     0x04u         /* 1=Narrow, 0=Wide */

/* Saved app config (16 B via api->cfg_load / cfg_save). */
#define REC_CFG_MAGIC       0x31524356u   /* "VCR1" */
#define REC_CFG_VERSION     1u
#define REC_CFG_SIZE        16u

typedef struct {
    const int8_t  *idx_tab;
    const uint16_t *step_tab;
    int32_t pred;
    int16_t step_idx;
} adpcm_t;

typedef struct {
    uint32_t magic;
    uint32_t freq_10hz;
    uint16_t seq;
    uint16_t bytes;
    uint8_t  secs_max;
    uint8_t  flags;
    uint16_t reserved;
} rec_clip_hdr_t;

typedef struct {
    uint8_t  start_slot; /* 1..4 */
    uint8_t  end_slot;   /* start_slot..4 */
    uint8_t  clip_secs;  /* 4 or 8 */
    uint8_t  version;
    uint16_t next_seq;
} rec_cfg_t;

_Static_assert(sizeof(rec_clip_hdr_t) == REC_CLIP_HDR_SIZE, "clip header must be 16 bytes");
_Static_assert(REC_CFG_SIZE == 16u, "app config must be 16 bytes");

/* IMA-ADPCM codec (12-bit ADC 0..4095 <-> 4-bit code 0..15). */
void     adpcm_init(adpcm_t *st, const uint16_t *step_tab, const int8_t *idx_tab);
uint8_t  adpcm_encode(adpcm_t *st, uint16_t adc12);
uint16_t adpcm_decode(adpcm_t *st, uint8_t nibble);

/* Clip geometry & duration helpers. */
uint8_t  clip_secs_valid(uint8_t secs);
uint8_t  clip_slots_per_fw(uint8_t secs);
uint32_t clip_slot_addr(uint8_t fw_slot, uint8_t idx_in_slot, uint8_t secs);
uint16_t clip_max_payload(uint8_t secs);
uint16_t clip_bytes_to_tenths(uint16_t bytes);
uint16_t clip_bytes_to_secs(uint16_t bytes);

/* Strict flash write/erase safety guard (pure logic, shared by hw.c and tests). */
bool flash_write_allowed(uint32_t addr, uint32_t len,
                         uint8_t start_slot, uint8_t end_slot,
                         uint8_t empty_mask);

/* Serialization helpers. */
void clip_hdr_pack(const rec_clip_hdr_t *in, uint8_t out[REC_CLIP_HDR_SIZE]);
bool clip_hdr_unpack(const uint8_t in[REC_CLIP_HDR_SIZE], rec_clip_hdr_t *out);

void rec_cfg_defaults(rec_cfg_t *cfg);
void rec_cfg_pack(const rec_cfg_t *in, uint8_t out[REC_CFG_SIZE]);
bool rec_cfg_unpack(const uint8_t in[REC_CFG_SIZE], rec_cfg_t *out);

#endif
