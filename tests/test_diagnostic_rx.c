/* Link with src/diagnostic_rx.c using the generated host SDK header. */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "app_api.h"

void app_main(const app_api_t *api);

enum { POLL_MS = 40, TAIL_MS = 400, TIMEOUT_MS = 60000, MAX_POLLS = TIMEOUT_MS / POLL_MS };

/* A row takes effect at the given poll and is held until the next row. The
 * entry-point key sample precedes poll zero and is scripted separately. */
struct sample {
    unsigned poll;
    uint8_t key;
    uint16_t sql_bits;
    int16_t dbm;
};

struct frame {
    char sql[16], speaker[16], rssi[20];
};

enum audio_call { PATH, AF };
struct audio_event {
    enum audio_call call;
    unsigned poll, value;
    uint32_t tick;
};

static struct {
    const struct sample *sample, *end;
    uint32_t now, tick_step;
    uint8_t mode, entry_key;
    unsigned calls, keys, reads, delays, ticks, freq_reads, beam_reads;
    unsigned draws, rssi_reads, formats, status_frames, audio_count;
    struct frame *drawing;
    struct frame frames[MAX_POLLS];
    struct audio_event audio[16];
} mock;

static void note(void) { ++mock.calls; }
static void blit_status(void) { note(); ++mock.status_frames; }
static void blit_full(void)
{
    note();
    if (mock.drawing) {
        assert(mock.drawing->sql[0] && mock.drawing->speaker[0] && mock.drawing->rssi[0]);
        mock.drawing = NULL;
        ++mock.draws;
    }
}

static void copy_line(char *dest, size_t cap, const char *text)
{
    assert(!dest[0] && strlen(text) < cap);
    strcpy(dest, text);
}

static void bold(const char *s, uint8_t x, uint8_t end, uint8_t line)
{
    note();
    assert(line < 7 && x < 128 && strlen(s) * 7u <= (end > x ? end - x + 1u : 128u - x));
    struct frame *f = mock.drawing;
    if (!f) return; /* The two startup banners are not live RX frames. */
    if (line == 2 && x == 2) {
        static const char *const labels[] = {"FM", "AM", "USB"};
        assert(!strcmp(s, mock.mode < 3 ? labels[mock.mode] : "OTHER"));
    } else if (line == 2 && x == 46) {
        assert(!strcmp(s, mock.mode ? "NARROW" : "WIDE"));
    } else if (line == 3) {
        copy_line(f->rssi, sizeof f->rssi, s);
    } else if (line == 4) {
        copy_line(f->sql, sizeof f->sql, s);
    } else if (line == 5) {
        copy_line(f->speaker, sizeof f->speaker, s);
    }
}

static void tiny(const char *s, uint8_t x, uint8_t y, bool bar, bool fill)
{
    note();
    assert(fill && x + strlen(s) * 4u <= 128u && y <= (bar ? 2u : 50u));
    if (!bar) assert(!strcmp(s, mock.mode < 3 ? "F:Audio   EXIT:Main" : "Mode N/A  EXIT:Main"));
}

static uint32_t rx_freq(void) { note(); ++mock.freq_reads; return 14550000u; }
static void beam_get(app_beam_channel_t *ch)
{
    note();
    ++mock.beam_reads;
    /* The channel's stored RX can differ from the effective VFO frequency. */
    *ch = (app_beam_channel_t){.rx_frequency = 14551000u, .modulation = mock.mode,
                              .channel_bandwidth = mock.mode != 0};
}

static void draw_freq(uint32_t freq, uint8_t x, uint8_t line)
{
    note();
    assert(freq == 14550000u && x <= 33 && line <= 5);
    assert(mock.delays < MAX_POLLS && !mock.drawing);
    mock.drawing = &mock.frames[mock.delays];
    assert(!mock.drawing->sql[0]);
}

static uint8_t get_key(void)
{
    note();
    if (mock.keys++ == 0) return mock.entry_key;
    assert(mock.keys == mock.delays + 2);
    while (mock.sample + 1 < mock.end && mock.sample[1].poll <= mock.delays)
        ++mock.sample;
    return mock.sample->key;
}

static uint32_t ticks_ms(void)
{
    note();
    assert(++mock.ticks <= 4 * MAX_POLLS); /* Fail rather than hang on a frozen clock. */
    return mock.now;
}

static void delay_ms(uint32_t ms)
{
    note();
    assert(ms == POLL_MS && mock.delays < MAX_POLLS);
    assert(mock.reads == mock.delays + 1);
    ++mock.delays;
    mock.now += mock.tick_step;
}

static uint16_t bk_read(uint8_t reg)
{
    note();
    assert(reg == 0x0Cu && mock.reads == mock.delays);
    ++mock.reads;
    return mock.sample->sql_bits;
}

static int16_t rssi_dbm(void) { note(); ++mock.rssi_reads; return mock.sample->dbm; }
static char *append_i32(char *dest, int32_t value)
{
    note();
    ++mock.formats;
    assert(value == mock.sample->dbm); /* Includes sign extension from int16_t. */
    return dest + sprintf(dest, "%" PRId32, value);
}

static void record_audio(enum audio_call call, unsigned value)
{
    note();
    assert(mock.audio_count < sizeof mock.audio / sizeof mock.audio[0]);
    mock.audio[mock.audio_count++] = (struct audio_event){call, mock.delays, value, mock.now};
}

static void audio_path(bool on) { record_audio(PATH, on); }
static void set_af(uint8_t af) { record_audio(AF, af); }

#define MIN_API_SIZE (offsetof(app_api_t, draw_frequency) + sizeof valid.draw_frequency)
static const app_api_t valid = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3, .api_size = MIN_API_SIZE,
    .display_clear = note, .status_clear = note, .print_bold = bold, .print_tiny = tiny,
    .blit_full = blit_full, .blit_status = blit_status, .draw_frequency = draw_freq,
    .rx_freq = rx_freq, .beam_get = beam_get, .get_key = get_key, .ticks_ms = ticks_ms,
    .delay_ms = delay_ms, .backlight_on = note, .bk_read = bk_read, .rssi_dbm = rssi_dbm,
    .append_i32 = append_i32, .audio_path = audio_path, .set_af = set_af,
    /* All unneeded callbacks are NULL, including raw writes, TX and storage. */
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
static void reset(const struct sample *script, size_t count, uint8_t mode)
{
    memset(&mock, 0, sizeof mock);
    assert(count && script[0].poll == 0);
    mock.sample = script;
    mock.end = script + count;
    mock.mode = mode;
    mock.entry_key = APP_KEY_INVALID;
    mock.tick_step = POLL_MS;
}

static void run(unsigned polls, bool explicit_exit)
{
    app_main(&valid);
    assert(mock.delays == polls && mock.reads == polls);
    assert(mock.keys == 1 + polls + (explicit_exit ? 1u : 0u));
    assert(mock.status_frames == 1 && mock.freq_reads == 1 && mock.beam_reads == 1);
    assert(!mock.drawing && mock.rssi_reads == mock.draws && mock.formats == mock.draws);
}

static void expect_frame(unsigned poll, bool open, const char *speaker)
{
    const struct frame *f = &mock.frames[poll];
    assert(!strcmp(f->sql, open ? "SQL: OPEN" : "SQL: CLOSED"));
    assert(!strcmp(f->speaker, speaker));
}

static void expect_audio(unsigned i, unsigned poll, enum audio_call call, unsigned value)
{
    assert(i < mock.audio_count);
    const struct audio_event *event = &mock.audio[i];
    assert(event->poll == poll && event->call == call && event->value == value);
}

static void test_invalid_api(void)
{
    app_main(NULL);
    assert(!mock.calls);
#define REJECT(field, value) do {                         \
        app_api_t bad = valid;                            \
        bad.field = (value);                              \
        app_main(&bad);                                   \
        assert(!mock.calls);                              \
    } while (0)
    REJECT(abi_major, APP_ABI_MAJOR + 1u);
    REJECT(api_level, 2);
    REJECT(api_size, MIN_API_SIZE - 1);
    REJECT(display_clear, NULL);
    REJECT(status_clear, NULL);
    REJECT(print_bold, NULL);
    REJECT(print_tiny, NULL);
    REJECT(blit_full, NULL);
    REJECT(blit_status, NULL);
    REJECT(draw_frequency, NULL);
    REJECT(rx_freq, NULL);
    REJECT(beam_get, NULL);
    REJECT(get_key, NULL);
    REJECT(delay_ms, NULL);
    REJECT(ticks_ms, NULL);
    REJECT(backlight_on, NULL);
    REJECT(bk_read, NULL);
    REJECT(rssi_dbm, NULL);
    REJECT(append_i32, NULL);
    REJECT(audio_path, NULL);
    REJECT(set_af, NULL);
#undef REJECT
}

static void test_opt_in_and_rssi(void)
{
    static const struct sample script[] = {
        {0, APP_KEY_F,       0x0001, -92},
        {1, APP_KEY_F,       0x0003, INT16_MIN},
        {2, APP_KEY_INVALID, 0xFFFD, 0},
        {3, APP_KEY_PTT,     0x0002, INT16_MAX},
        {4, APP_KEY_EXIT,    0x0002, 0},
    };
    reset(script, COUNT(script), 0);
    mock.entry_key = APP_KEY_EXIT;
    run(0, false);
    assert(!mock.audio_count && !mock.draws);

    reset(script, COUNT(script), 0);
    mock.entry_key = APP_KEY_F; /* A key held on entry is not an opt-in edge. */
    run(4, true);
    assert(!mock.audio_count);
    expect_frame(0, false, "SPK: OFF");
    expect_frame(1, true,  "SPK: OFF");
    expect_frame(2, false, "SPK: OFF");
    expect_frame(3, true,  "SPK: OFF");
    assert(!strcmp(mock.frames[0].rssi, "RSSI: -92 dBm"));
    assert(!strcmp(mock.frames[1].rssi, "RSSI: -32768 dBm"));
    assert(!strcmp(mock.frames[2].rssi, "RSSI: 0 dBm"));
    assert(!strcmp(mock.frames[3].rssi, "RSSI: 32767 dBm"));
}

static void test_fm_tail_and_disable(void)
{
    static const struct sample script[] = {
        {0,  APP_KEY_INVALID, 0x0001, -100},
        {1,  APP_KEY_F,       0x0001, -100},
        {3,  APP_KEY_INVALID, 0x0002, -83},
        {4,  APP_KEY_INVALID, 0x0001, -100},
        {8,  APP_KEY_INVALID, 0x0003, -80}, /* Reopen during the first tail. */
        {9,  APP_KEY_INVALID, 0x0001, -100},
        {21, APP_KEY_INVALID, 0x0002, -83}, /* Reopen after the speaker closed. */
        {22, APP_KEY_F,       0x0002, -83},
        {24, APP_KEY_EXIT,    0x0002, -83},
    };
    const uint32_t start = UINT32_MAX - 420u; /* Wrap during the second tail. */
    reset(script, COUNT(script), 0);
    mock.now = start;
    run(24, true);

    expect_frame(0, false, "SPK: OFF");
    expect_frame(1, false, "SPK: WAIT");
    expect_frame(3, true,  "SPK: ON");
    expect_frame(4, false, "SPK: TAIL");
    expect_frame(8, true,  "SPK: ON");
    expect_frame(9, false, "SPK: TAIL");
    expect_frame(21, true, "SPK: ON");
    expect_frame(22, true, "SPK: OFF");

    assert(mock.audio_count == 7);
    expect_audio(0, 1, PATH, false);
    expect_audio(1, 1, AF, 1);
    expect_audio(2, 3, PATH, true);
    const struct audio_event *close = &mock.audio[3];
    /* Accept a tail measured from either the last open sample or the first
     * closed one. Both timestamps precede wrap; the speaker closes after it. */
    assert(close->tick - (start + 8u * POLL_MS) >= TAIL_MS);
    assert(close->tick - (start + 9u * POLL_MS) <= TAIL_MS);
    expect_audio(3, close->poll, PATH, false);
    expect_frame(close->poll, false, "SPK: WAIT");
    expect_audio(4, 21, PATH, true);
    expect_audio(5, 22, PATH, false);
    expect_audio(6, 22, AF, APP_AF_MUTE);
}

static void test_modes_and_exit(void)
{
    static const struct sample script[] = {
        {0, APP_KEY_INVALID, 0x0001, -101},
        {1, APP_KEY_F,       0x0002, -79},
        {2, APP_KEY_EXIT,    0x0002, -79},
    };
    for (uint8_t mode = 1; mode <= 3; ++mode) {
        reset(script, COUNT(script), mode);
        run(2, true);
        expect_frame(0, false, "SPK: OFF");
        expect_frame(1, true, mode == 3 ? "SPK: OFF" : "SPK: ON");
        if (mode == 3) {
            assert(!mock.audio_count); /* Unsupported modulation is poll-only. */
        } else {
            assert(mock.audio_count == 5);
            expect_audio(0, 1, PATH, false);
            expect_audio(1, 1, AF, mode == 1 ? 1 : 5);
            expect_audio(2, 1, PATH, true);
            expect_audio(3, 2, PATH, false);
            expect_audio(4, 2, AF, APP_AF_MUTE);
        }
    }

    static const struct sample waiting[] = {
        {0, APP_KEY_F,    0x0001, -101},
        {1, APP_KEY_EXIT, 0x0001, -101},
    };
    reset(waiting, COUNT(waiting), 0);
    run(1, true);
    expect_frame(0, false, "SPK: WAIT");
    assert(mock.audio_count == 4);
    expect_audio(0, 0, PATH, false);
    expect_audio(1, 0, AF, 1);
    expect_audio(2, 1, PATH, false);
    expect_audio(3, 1, AF, APP_AF_MUTE);
}

static void test_timeouts(void)
{
    static const struct sample script[] = {
        {0, APP_KEY_F,       0x0002, -79},
        {1, APP_KEY_INVALID, 0x0001, -101},
    };
    for (unsigned frozen = 0; frozen <= 1; ++frozen) {
        reset(script, COUNT(script), 0);
        mock.now = UINT32_MAX - 100u;
        /* Accelerate the clock to test the elapsed deadline independently of
         * the poll limit. A frozen tick must still hit the poll limit. */
        mock.tick_step = frozen ? 0 : 1000u;
        const unsigned polls = frozen ? MAX_POLLS : TIMEOUT_MS / mock.tick_step;
        run(polls, false);
        expect_frame(0, true, "SPK: ON");
        if (frozen) expect_frame(1, false, "SPK: TAIL");
        /* Advancing time expires the tail before timeout. Frozen time does
         * not, so the only speaker-off after opening is at timeout. */
        assert(mock.audio_count == (frozen ? 5u : 6u));
        expect_audio(0, 0, PATH, false);
        expect_audio(1, 0, AF, 1);
        expect_audio(2, 0, PATH, true);
        if (!frozen) {
            const unsigned close = mock.audio[3].poll;
            assert(close == 1 || close == 2);
            expect_audio(3, close, PATH, false);
        }
        expect_audio(mock.audio_count - 2, polls, PATH, false);
        expect_audio(mock.audio_count - 1, polls, AF, APP_AF_MUTE);
    }
}

int main(void)
{
    test_invalid_api();
    test_opt_in_and_rssi();
    test_fm_tail_and_disable();
    test_modes_and_exit();
    test_timeouts();
    puts("test_diagnostic_rx: API, SQL, opt-in audio, tail, cleanup, clocks and RSSI OK");
    return 0;
}
