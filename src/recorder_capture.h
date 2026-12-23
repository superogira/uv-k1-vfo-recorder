#ifndef VFOREC_RECORDER_CAPTURE_H
#define VFOREC_RECORDER_CAPTURE_H

#include "app_api.h"

#define REC_CAPTURE_PERIOD_CYCLES 6000u /* 48 MHz / 8000 Hz */
#define REC_CAPTURE_PAGE_BYTES     256u
#define REC_CAPTURE_CLIP_SAMPLES   32000u
#define REC_CAPTURE_CLIP_BYTES     16000u

/* FIFO, low ADPCM nibble first. Last page carries the exact clip sample
 * count and ADC peak-to-peak span (0 on other pages); an unused high nibble
 * is zero. Offsets are from the payload start, not flash addresses. */
typedef struct {
    _Alignas(4) uint8_t data[REC_CAPTURE_PAGE_BYTES];
    uint16_t clip, offset, bytes, samples, pp; /* clip index zero-based per run */
} recorder_capture_page_t;

typedef struct {
    recorder_capture_page_t pages[2];
    uint32_t total_samples;
    uint16_t clip_count;
    uint8_t tail, ready; /* private FIFO state */
} recorder_capture_t;

enum {
    REC_CAPTURE_RELEASE    = 1u << 0, /* page consumed, may be reused */
    REC_CAPTURE_STOP       = 1u << 1, /* end cleanly after the current sample */
    REC_CAPTURE_STEP_FAULT = 1u << 2, /* abort, including provisional writes */
    REC_CAPTURE_BUS_HELD   = 1u << 3  /* exclusive SPI/NOR operation pending */
};

/* At most one call per sample interval, with the measured spendable slack.
 * May perform several bounded CPU-only wire microsteps within budget. Page
 * is NULL or immutable oldest sealed page; retain until RELEASE. No display,
 * get_key, resident storage API, blocking wait or clip commit here. Return
 * BUS_HELD whenever an exclusive SPI/NOR operation remains (including WEL,
 * WIP, or asserted CS); it remains latched until a later callback clears it.
 * Never RELEASE while a wire operation still references the page. */
typedef uint8_t (*recorder_capture_step_fn)(void *ctx,
                                            const recorder_capture_page_t *page,
                                            uint16_t budget);

/* Called before any resident audio cleanup, with no sample deadline. For a
 * clean stop finish any outstanding operation or on fault abort it. MUST
 * leave CS deasserted even on failure; return STEP_FAULT if storage is not
 * usable (caller must handle BLOCKED separately), RELEASE if the oldest
 * page was fully consumed, otherwise 0. Required with a step callback. */
typedef uint8_t (*recorder_capture_quiesce_fn)(void *ctx, bool aborting);

typedef struct {
    uint16_t clip_limit;  /* pre-authorized destinations, >= 1 */
    uint16_t sql_cycles;  /* qualified bk_read bound; 0 = no active SQL */
    uint16_t step_cycles; /* minimum admission for one bounded microstep */
    recorder_capture_step_fn step;
    void *ctx;
    recorder_capture_quiesce_fn quiesce;
    bool listen; /* PA8 amplifier on during the acquired FM capture and tail */
} recorder_capture_config_t;

typedef enum {
    REC_CAPTURE_OK = 0,
    REC_CAPTURE_BAD_CONFIG,
    REC_CAPTURE_BUSY,
    REC_CAPTURE_ADC_FAULT,
    REC_CAPTURE_TIMING,
    REC_CAPTURE_SQL_BUDGET,
    REC_CAPTURE_BACKLOG,
    REC_CAPTURE_STORAGE_FAULT
} recorder_capture_result_t;

/* Synchronous, exclusive. Caller verifies pinned firmware, FM RX, stack
 * headroom and storage authorization. Start on physical carrier open
 * (bk_read(0x0c) & 2); in-loop SQL nominally every 40 ms with 400 ms tail.
 * Leave sql_cycles zero unless BK call timing qualified; with zero, stop
 * via clip limit or step. Tables (89 steps, 16 indices) remain live throughout.
 * Run resets workspace; drain previous result first. Returns with audio
 * closed and muted. Only OK permits draining/committing provisional output;
 * on fault discard ALL run output. Do not re-enter/mutate cap during run. */
recorder_capture_result_t recorder_capture_run(recorder_capture_t *cap,
                                               const app_api_t *api,
                                               const uint16_t *steps,
                                               const int8_t *indices,
                                               const recorder_capture_config_t *cfg);

/* After OK, consume any remaining pages in FIFO order before committing. */
const recorder_capture_page_t *recorder_capture_peek(const recorder_capture_t *cap);
void recorder_capture_release(recorder_capture_t *cap);

#endif
