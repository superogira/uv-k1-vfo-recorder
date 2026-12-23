#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../src/adpcm.h"

#define ENTRY_FREQ(v) ((v) & 0x07FFFFFFu)
#define ENTRY_SLOT(v) ((uint8_t)(((v) >> 27) & 3u))
#define ENTRY_PACK(f,s,i) (((f) & 0x07FFFFFFu) | (((uint32_t)(s) & 3u) << 27) | ((uint32_t)(i) << 29))

int main(void)
{
    rec_cfg_t cfg;
    rec_cfg_defaults(&cfg);
    uint8_t empty_mask = (uint8_t)((1u << 3) | (1u << 4));
    uint8_t armed = 1;
    uint8_t rec_active = 1;
    uint8_t last_sql = 1;
    assert(armed && rec_active && last_sql);
    assert(cfg.start_slot == 3 && cfg.end_slot == 4);
    assert((empty_mask & (1u << cfg.start_slot)) != 0);
    assert(clip_slot_addr(3, 0, 4) == REC_FW_SLOT_BASE + 3u * REC_FW_SLOT_STRIDE + REC_FW_SLOT_HDR);
    const uint32_t packed = ENTRY_PACK(14550000u, 3u, 0u);
    assert(ENTRY_FREQ(packed) == 14550000u);
    assert(ENTRY_SLOT(packed) == 3u);
    rec_active = 0;
    uint8_t play_active = 1, play_paused = 1;
    assert(!rec_active && play_active && play_paused);
    puts("test_ui: ok");
    return 0;
}
