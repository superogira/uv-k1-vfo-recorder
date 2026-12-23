/* Exercise the actual diagnostic entry point, not a duplicate state machine. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "app_api.h"

void app_main(const app_api_t *api);

static unsigned calls, frames, status_frames, polls, delays, stages, ready;
static unsigned freq_reads, channel_reads, freq_draws, key_draws;
static uint32_t now, freq;
static uint8_t mode, narrow;
static bool frozen;
static const uint8_t *keys;
static size_t nkeys;
static char expected_key[8];
static bool saw_key;

static void note(void) { ++calls; }
static void full(void) { ++frames; note(); }
static void status(void) { ++status_frames; note(); }
static void bold(const char *s, uint8_t x, uint8_t end, uint8_t line)
{
    const size_t pixels = strlen(s) * 7u;
    assert(line < 7 && x < 128 && pixels <= (end > x ? end - x + 1u : 128u - x));
    if (s[0] >= '1' && s[0] <= '3' && s[1] == ' ') {
        assert((unsigned)(s[0] - '0') == stages + 1u);
        ++stages;
    }
    if (!strcmp(s, "VFO / UI OK")) ++ready;
    if (!strncmp(s, "KEY:", 4)) {
        ++key_draws;
        if (!strcmp(s, expected_key)) saw_key = true;
    }
    if (line == 3 && x == 2) {
        const char *expected = mode == 0 ? "FM" : mode == 1 ? "AM" : mode == 2 ? "USB" : "OTHER";
        assert(!strcmp(s, expected));
    }
    if (line == 3 && x == 46) assert(!strcmp(s, narrow ? "NARROW" : "WIDE"));
    note();
}
static void tiny(const char *s, uint8_t x, uint8_t y, bool bar, bool fill)
{
    assert(fill && x + strlen(s) * 4u <= 128u && y <= (bar ? 2u : 50u));
    note();
}
static uint32_t rx(void) { assert(stages == 1); ++freq_reads; note(); return freq; }
static void beam(app_beam_channel_t *ch)
{
    assert(stages == 2);
    memset(ch, 0, sizeof *ch);
    ch->modulation = mode; ch->channel_bandwidth = narrow;
    ch->rx_frequency = freq + 1000; /* Reverse may differ from effective RX. */
    ++channel_reads; note();
}
static void draw_freq(uint32_t f, uint8_t x, uint8_t line)
{
    assert(f == freq && x <= 33 && line <= 5 && stages == 3);
    ++freq_draws; note();
}
static uint8_t key(void)
{
    assert(stages == 3 && ready);
    note();
    unsigned i = polls++;
    return i < nkeys ? keys[i] : APP_KEY_INVALID;
}
static uint32_t ticks(void) { note(); return now; }
static void delay(uint32_t ms) { assert(ms == 40); ++delays; note(); if (!frozen) now += ms; }

static const app_api_t valid = {
    .abi_major = APP_ABI_MAJOR, .api_level = 4, .api_size = sizeof(app_api_t),
    .display_clear = note, .status_clear = note, .print_bold = bold,
    .print_tiny = tiny, .blit_full = full, .blit_status = status,
    .draw_frequency = draw_freq, .rx_freq = rx, .beam_get = beam,
    .get_key = key, .delay_ms = delay, .ticks_ms = ticks, .backlight_on = note,
    /* Every unneeded service is NULL, including all writes, TX and audio. */
};
static void reset(void)
{
    calls = frames = status_frames = polls = delays = stages = ready = 0;
    freq_reads = channel_reads = freq_draws = key_draws = 0;
    now = 0; freq = 14550000; mode = narrow = 0; frozen = false;
    keys = NULL; nkeys = 0; saw_key = false; strcpy(expected_key, "KEY: --");
}
static void completed(void)
{
    assert(stages == 3 && status_frames == 1 && freq_reads == 1 && channel_reads == 1);
    assert(frames == 3 + ready && freq_draws == ready && key_draws == ready && saw_key);
}

int main(void)
{
    reset(); app_main(NULL); assert(!calls);
    app_api_t bad = valid; bad.abi_major = 2; app_main(&bad); assert(!calls);
    bad = valid; bad.api_level = 2; app_main(&bad); assert(!calls);
    bad = valid; bad.api_size = offsetof(app_api_t, draw_frequency); app_main(&bad); assert(!calls);
    bad = valid; bad.beam_get = NULL; app_main(&bad); assert(!calls);
    bad = valid; bad.blit_status = NULL; app_main(&bad); assert(!calls);

    static const uint8_t script[] = {APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_MENU,
        APP_KEY_INVALID, APP_KEY_PTT, APP_KEY_UP, APP_KEY_DOWN, APP_KEY_SIDE1,
        APP_KEY_SAVER, APP_KEY_WAKE, APP_KEY_EXIT};
    keys = script; nkeys = sizeof script; strcpy(expected_key, "KEY: 18");
    app_main(&valid); completed();
    assert(polls == nkeys && delays == nkeys - 1 && ready == 5);

    static const uint8_t exit_now[] = {APP_KEY_EXIT};
    for (uint8_t m = 1; m <= 4; ++m) {
        reset(); mode = m; narrow = 1; freq = 43350000; keys = exit_now; nkeys = 1;
        app_main(&valid); completed(); assert(polls == 1 && !delays);
    }
    reset(); now = UINT32_MAX - 100u; app_main(&valid); completed();
    assert(polls == 1500 && delays == 1500);
    reset(); frozen = true; app_main(&valid); completed(); assert(polls == 1500);
    puts("test_diagnostic: actual entry, API validation, stages, VFO, keys, EXIT, timeout/wrap OK");
    return 0;
}
