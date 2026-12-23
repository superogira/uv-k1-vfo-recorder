#ifndef VFOREC_STATE_H
#define VFOREC_STATE_H

#include "adpcm.h"
#include "assets.h"
#include "hw.h"

#define REG_BK_0C        0x0Cu   /* bit 1: hardware squelch open */
#define REG_BK_31        0x31u   /* bit 0: AM/USB demod flag */
#define REG_BK_47        0x47u   /* bits [11:8]: AF output select (5 = USB) */
#define AF_USB           5u
#define LOOP_MS          20u
#define TAIL_HANG_MS     400u
#define PLAY_HALF        64u     /* 2 * 64 = 128 samples (16 ms DAC ring) */
#define CAP_RING_LEN     64u     /* 64 samples (8 ms ADC ring; 4x a flash page write) */
#define VIS_ROWS         3u
#define ARENA_BYTES      1984u   /* 1984 B stack arena; largest blob is 1948 B */

/* Pack 27-bit freq_10hz (< 134 MHz*10) + 2-bit fw_slot + 3-bit slot_idx into 32 bits. */
#define ENTRY_FREQ(v)    ((v) & 0x07FFFFFFu)
#define ENTRY_SLOT(v)    ((uint8_t)(((v) >> 27) & 3u))
#define ENTRY_IDX(v)     ((uint8_t)((v) >> 29))
#define ENTRY_PACK(f,s,i) (((f) & 0x07FFFFFFu) | (((uint32_t)(s) & 3u) << 27) | (((uint32_t)(i) & 7u) << 29))

typedef struct {
    uint32_t freq_slot;         /* ENTRY_PACK(freq_10hz, fw_slot, slot_idx) */
    uint16_t seq;
    uint16_t bytes;
} rec_clip_item_t;

_Static_assert(sizeof(rec_clip_item_t) == 8u, "clip item must be 8 bytes");

enum { SCR_MAIN = 0, SCR_DEL, SCR_SET };
enum { SET_START = 0, SET_END, SET_LEN };
enum { BLOB_UI = 0, BLOB_PLAY = 1, BLOB_COUNT = 2 };
enum { ACT_DRAW = 0, ACT_KEY = 1 };
enum { PACT_START = 0, PACT_RESUME = 1, PACT_PUMP = 2, PACT_PAUSE = 3, PACT_STOP = 4 };

typedef struct {
    uint16_t off;
    uint16_t packed_sz;
    uint16_t mem_sz;
} blob_desc_t;
_Static_assert(sizeof(blob_desc_t) == 6u, "blob_desc_t must be 6 bytes");

typedef struct {
    const app_api_t *api;
    blob_desc_t *blobs;
    uint32_t *arena;
    rec_cfg_t cfg;
    uint8_t  empty_mask, rx_af, vfo_flags, armed, screen, set_item, set_edit, set_msg;
    uint8_t  rec_active, rec_slot_idx, clean_slot_idx, erase_job_idx, erase_job_sec;
    uint8_t  play_active, play_paused, sel, top, clip_count, last_sql, dirty;
    uint8_t  nibble_pending, nibble_val, play_clip_idx, play_nib_state, play_cur_byte, play_pact;
    uint16_t page_used, rec_bytes, cap_read, play_byte_pos, play_io_pos, play_io_len, play_clip_bytes;
    uint16_t total_tenths, next_seq;
    uint32_t vfo_freq, rec_start_ms, tail_until_ms, play_start_ms, play_accum_ms;
    adpcm_t codec;
    uint16_t step_tab[89];
    int8_t   idx_tab[16];
    rec_clip_item_t clips[REC_MAX_CLIPS];
    uint16_t adc_ring[CAP_RING_LEN];
    uint8_t  buf[256];
} app_state_t;

#endif
