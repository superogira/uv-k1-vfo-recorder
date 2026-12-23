/* Link with src/diagnostic_ram.c and src/adpcm.c using -DHOST_TEST and the host SDK. */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "app_api.h"
#include "adpcm.h"

void app_main(const app_api_t *api);

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
enum { SAMPLES = 4096, PERIOD = 6000, STEP = 500, MIN_STACK = 3456,
       POLL_MS = 40, POLL_LIMIT = 1500, CYCLES_PER_MS = 48000 };
#define DACEN (1u << 29)
#define PA4_MASK (3u << 8)

enum reg { IOP, AHB, APB1, APB2, CCR1, CCR3, TIM6, ADC, MODER, CR, DHR, REG_COUNT };
static const uint32_t addresses[REG_COUNT] = {
    [IOP] = 0x40021034u, [AHB] = 0x40021038u, [APB1] = 0x4002103cu,
    [APB2] = 0x40021040u, [CCR1] = 0x40020008u, [CCR3] = 0x40020030u,
    [TIM6] = 0x40001000u, [ADC] = 0x40012408u, [MODER] = 0x50000000u,
    [CR] = 0x40007400u, [DHR] = 0x40007408u,
};

enum kind { WRITE, PATH, AF, OPEN, CLOSE, DELAY, START, SAMPLE };
struct event { enum kind kind; uint32_t a, b, cycle; };
struct frame { char mode[16], state[20], line[16]; unsigned poll; };
struct clock_fault { int poll; uint32_t at, jump; }; /* zero jump freezes */

static struct {
    uint32_t reg[REG_COUNT], initial[REG_COUNT], resident_saved[REG_COUNT];
    unsigned reads, calls, stack_checks, beams, freqs, status, polls, keys, ticks, sql_reads;
    uint32_t stack, ms, tick_step, sql_mask;
    uint8_t mode, af;
    const uint8_t *script;
    size_t script_size;
    bool clock_write_blocked, speaker, capturing, drawing;
    uint32_t clock, seen, anchor;
    unsigned cycle_reads, frozen_reads, samples;
    bool fault_fired, frozen;
    struct clock_fault fault;
    int busy_timer_poll, slow_adc_poll, bad_adc_poll;
    struct frame frames[24];
    unsigned frames_used;
    struct event events[3 * SAMPLES + 128];
    unsigned logged, cursor;
} m;

static void note(void) { ++m.calls; }

static void log_event(enum kind kind, uint32_t a, uint32_t b)
{
    assert(m.logged < COUNT(m.events));
    m.events[m.logged++] = (struct event){kind, a, b, m.seen};
}

static uint32_t take(enum kind kind, uint32_t a, uint32_t b)
{
    assert(m.cursor < m.logged);
    const struct event *e = &m.events[m.cursor++];
    if (e->kind != kind || e->a != a || e->b != b) {
        fprintf(stderr, "event %u: got (%d, %" PRIu32 ", %" PRIu32
                        "), expected (%d, %" PRIu32 ", %" PRIu32 ")\n",
                m.cursor - 1, e->kind, e->a, e->b, kind, a, b);
        assert(0);
    }
    return e->cycle;
}

static enum reg lookup(uint32_t addr)
{
    for (unsigned i = 0; i < REG_COUNT; ++i)
        if (addresses[i] == addr) return (enum reg)i;
    fprintf(stderr, "Unexpected MMIO address 0x%08" PRIx32 "\n", addr);
    assert(0);
    return REG_COUNT;
}

static void check_clock(enum reg r)
{
    switch (r) {
    case CCR1: case CCR3: assert(m.reg[AHB] & 1u); break;
    case TIM6: assert(m.reg[APB1] & 16u); break;
    case ADC: assert(m.reg[APB2] & (1u << 9)); break;
    case MODER: assert(m.reg[IOP] & 1u); break;
    case CR: case DHR: assert(m.reg[APB1] & DACEN); break;
    default: break;
    }
}

uint32_t host_read_reg(uint32_t addr)
{
    const enum reg r = lookup(addr);
    check_clock(r);
    ++m.reads;
    return m.reg[r];
}

void host_write_reg(uint32_t addr, uint32_t value)
{
    const enum reg r = lookup(addr);
    check_clock(r);
    assert(!m.capturing);
    log_event(WRITE, r, value);
    switch (r) {
    case APB1:
        assert(!((m.reg[r] ^ value) & ~DACEN));
        if (m.clock_write_blocked) return;
        break;
    case MODER: assert(!((m.reg[r] ^ value) & ~PA4_MASK)); break;
    case CR: assert(value <= 1u); break;
    case DHR: assert(value <= 4095u); break;
    default: assert(!"Write outside the DAC/PA4 whitelist"); break;
    }
    m.reg[r] = value;
}

static void display_clear(void)
{
    note();
    assert(!m.drawing && m.frames_used < COUNT(m.frames));
    m.frames[m.frames_used].poll = m.polls;
    m.drawing = true;
}

static void bold(const char *s, uint8_t x, uint8_t end, uint8_t line)
{
    (void)x;
    (void)end;
    note();
    assert(m.drawing && line >= 2 && line <= 4);
    struct frame *f = &m.frames[m.frames_used];
    char *dst = line == 2 ? f->mode : line == 3 ? f->state : f->line;
    size_t cap = line == 3 ? sizeof f->state : sizeof f->line;
    assert(!*dst && strlen(s) < cap);
    strcpy(dst, s);
}

static void tiny(const char *s, uint8_t x, uint8_t y, bool bar, bool fill)
{
    note();
    assert(fill && x == 2);
    if (bar) assert(y == 0 && !strcmp(s, "VFO REC T3  RAM ONLY"));
}

static void blit_full(void)
{
    note();
    assert(m.drawing && m.frames[m.frames_used].state[0]);
    m.drawing = false;
    ++m.frames_used;
}

static void blit_status(void) { note(); ++m.status; }
static uint32_t stack_free(void) { note(); ++m.stack_checks; return m.stack; }

static void after_guard(void)
{
    note();
    assert(m.stack_checks == 1 && m.stack >= MIN_STACK);
}

static void beam_get(app_beam_channel_t *ch)
{
    after_guard();
    ++m.beams;
    *ch = (app_beam_channel_t){.rx_frequency = 14551000u, .modulation = m.mode};
}

static uint32_t rx_freq(void) { after_guard(); ++m.freqs; return 14550000u; }

static void draw_freq(uint32_t freq, uint8_t x, uint8_t line)
{
    after_guard();
    assert(m.drawing && freq == 14550000u && x == 0 && line == 0);
}

static uint8_t get_key(void)
{
    after_guard();
    assert(m.keys <= POLL_LIMIT);
    unsigned i = m.keys++;
    if (!m.script) return APP_KEY_INVALID;
    assert(i < m.script_size);
    return m.script[i];
}

static uint16_t bk_read(uint8_t reg)
{
    after_guard();
    assert(reg == 0x0cu && m.sql_reads++ == m.polls);
    return m.polls < 32 && (m.sql_mask & (1u << m.polls)) ? 3u : 1u;
}

static uint32_t ticks_ms(void)
{
    after_guard();
    assert(++m.ticks <= POLL_LIMIT + 1u);
    return m.ms;
}

static void delay_ms(uint32_t ms)
{
    note();
    m.clock += ms * CYCLES_PER_MS;
    if (ms == POLL_MS) {
        assert(m.polls < POLL_LIMIT && m.sql_reads == m.polls + 1);
        assert(!m.capturing && !memcmp(m.reg, m.initial, sizeof m.reg));
        ++m.polls;
        /* Another resident user may acquire hardware between F and MENU. */
        if ((int)m.polls == m.busy_timer_poll) {
            assert(m.reg[APB1] & 16u);
            m.initial[TIM6] = m.reg[TIM6] |= 1u;
        }
        m.ms += m.tick_step;
        m.cycle_reads = 0;
        m.fault_fired = m.frozen = false;
    } else {
        log_event(DELAY, ms, 0);
        m.ms += ms;
    }
}

static char *append_u32(char *p, uint32_t v)
{
    note();
    char buf[11];
    int n = snprintf(buf, sizeof buf, "%" PRIu32, v);
    assert(n > 0 && (size_t)n < sizeof buf);
    return (char *)memcpy(p, buf, (size_t)n) + n; /* Resident does not write NUL. */
}

static void audio_path(bool on)
{
    after_guard();
    if (on) assert(!m.capturing && m.af == APP_AF_MUTE && m.reg[CR] == 1 &&
                   (m.reg[MODER] & PA4_MASK) == PA4_MASK && m.reg[DHR] == 2048);
    m.speaker = on;
    log_event(PATH, on, 0);
}

static void set_af(uint8_t af)
{
    after_guard();
    assert(!m.speaker && (af == APP_AF_MUTE || (af == APP_AF_FM && m.capturing)));
    m.af = af;
    log_event(AF, af, 0);
}

static void capture_open(void)
{
    after_guard();
    assert(!m.speaker && !m.capturing && (m.reg[APB1] & DACEN) && m.reg[CR] == 0);
    memcpy(m.resident_saved, m.reg, sizeof m.reg);
    m.reg[MODER] |= PA4_MASK;
    m.reg[CR] = 3; /* Resident biases PA4 at mid-scale with the buffer off. */
    m.reg[DHR] = 2048;
    m.capturing = true;
    m.samples = 0;
    log_event(OPEN, 0, 0);
}

static uint16_t adc_value(unsigned i)
{
    if (i == SAMPLES - 2) return 79;
    if (i == SAMPLES - 1) return 3941; /* Extrema at the end make the span sensitive to truncation. */
    return (uint16_t)(128u + (i * 149u + (i >> 3) * 53u) % 3800u);
}

static uint16_t capture_sample(void)
{
    after_guard();
    assert(m.capturing && !m.speaker && m.af == APP_AF_FM && m.samples < SAMPLES);
    const unsigned i = m.samples++;
    const uint16_t v = (int)m.polls == m.bad_adc_poll && i == 0 ? 4096 : adc_value(i);
    log_event(SAMPLE, i, v);
    if ((int)m.polls == m.slow_adc_poll && i == 0) m.clock += PERIOD;
    return v;
}

static void capture_close(void)
{
    after_guard();
    assert(m.capturing && !m.speaker && m.af == APP_AF_MUTE);
    log_event(CLOSE, 0, 0);
    m.capturing = false;
    memcpy(m.reg, m.resident_saved, sizeof m.reg);
}

static uint32_t cycles(void)
{
    after_guard();
    assert(m.capturing || (m.speaker && m.reg[CR] == 1));
    assert(m.cycle_reads < 80000); /* Also bounds regressions in the spin loop. */
    if (m.cycle_reads++ == 0) {
        m.anchor = m.seen = m.clock;
        log_event(START, 0, 0);
    }
    if (!m.fault_fired && (int)m.polls == m.fault.poll && m.clock - m.anchor >= m.fault.at) {
        m.fault_fired = true;
        m.clock += m.fault.jump;
        m.frozen = !m.fault.jump;
    }
    m.seen = m.clock;
    if (m.frozen) ++m.frozen_reads;
    else m.clock += STEP;
    return m.seen;
}

#define API_SIZE (offsetof(app_api_t, append_u32) + sizeof valid.append_u32)
static const app_api_t valid = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3, .api_size = API_SIZE,
    .display_clear = display_clear, .status_clear = note, .print_bold = bold, .print_tiny = tiny,
    .blit_full = blit_full, .blit_status = blit_status, .draw_frequency = draw_freq,
    .rx_freq = rx_freq, .beam_get = beam_get, .get_key = get_key, .delay_ms = delay_ms,
    .ticks_ms = ticks_ms, .backlight_on = note, .bk_read = bk_read, .append_u32 = append_u32,
    .audio_path = audio_path, .set_af = set_af, .sys_stack_free_now = stack_free,
    .af_capture_open = capture_open, .af_capture_sample = capture_sample,
    .af_capture_close = capture_close, .cycles_48mhz = cycles,
    /* All unrelated APIs (storage, TX, raw writes, IRQs, etc.) are absent. */
};

static void reset(const uint8_t *script, size_t n)
{
    memset(&m, 0, sizeof m);
    m.script = script;
    m.script_size = n;
    m.stack = MIN_STACK;
    m.tick_step = POLL_MS;
    m.fault.poll = m.busy_timer_poll = m.slow_adc_poll = m.bad_adc_poll = -1;
    m.speaker = true;
    m.af = APP_AF_FM;
    m.reg[IOP] = 0x21u;
    m.reg[AHB] = 0x80u;
    m.reg[APB1] = 0x04000800u;
    m.reg[APB2] = 0x204u;
    m.reg[ADC] = 0x000e0001u;
    m.reg[MODER] = 0xa5a5a1a5u;
    m.reg[DHR] = 837;
    /* These values must not be read while their clocks are gated. */
    m.reg[CCR1] = m.reg[CCR3] = m.reg[TIM6] = 1;
}

static void run(unsigned polls)
{
    memcpy(m.initial, m.reg, sizeof m.reg);
    app_main(&valid);
    assert(m.stack_checks == 1 && m.status == 1 && m.beams == 1 && m.freqs == 1);
    assert(m.keys == (m.script ? m.script_size : polls + 1));
    assert(m.polls == polls && m.sql_reads == polls && !m.drawing);
    assert(!m.capturing && !memcmp(m.reg, m.initial, sizeof m.reg));
}

static void frame(unsigned i, unsigned poll, const char *state, const char *line)
{
    assert(i < m.frames_used);
    const struct frame *f = &m.frames[i];
    assert(f->poll == poll && !strcmp(f->state, state));
    assert(!strcmp(f->mode, m.mode ? "FM ONLY" : "FM  RAM 0.512s"));
    assert(!strcmp(f->line, line));
}

static void no_audio_or_mmio(void)
{
    assert(!m.logged && !m.reads && m.speaker && m.af == APP_AF_FM);
}

static void test_entry_and_api(void)
{
    reset(NULL, 0);
    app_main(NULL);
    assert(!m.calls);
#define REJECT(field, value) do { \
        app_api_t bad = valid;  \
        bad.field = (value);    \
        app_main(&bad);         \
        assert(!m.calls);       \
    } while (0)
    REJECT(abi_major, APP_ABI_MAJOR + 1u);
    REJECT(api_level, 2);
    REJECT(api_size, API_SIZE - 1);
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
    REJECT(append_u32, NULL);
    REJECT(audio_path, NULL);
    REJECT(set_af, NULL);
    REJECT(sys_stack_free_now, NULL);
    REJECT(af_capture_open, NULL);
    REJECT(af_capture_sample, NULL);
    REJECT(af_capture_close, NULL);
    REJECT(cycles_48mhz, NULL);
#undef REJECT
    no_audio_or_mmio();

    m.stack = MIN_STACK - 1;
    app_main(&valid);
    assert(m.stack_checks == 1 && m.status == 1 && m.frames_used == 1);
    assert(!strcmp(m.frames[0].state, "LOW STACK"));
    assert(!m.beams && !m.freqs && !m.keys && !m.ticks && !m.reads);
    take(DELAY, 1500, 0);
    assert(m.cursor == m.logged && m.speaker);

    /* Exactly 3456 gets past the guard. An EXIT held at entry skips the UI. */
    static const uint8_t exit_now[] = {APP_KEY_EXIT};
    reset(exit_now, COUNT(exit_now));
    run(0);
    assert(!m.frames_used && !m.ticks);
    no_audio_or_mmio();
}

static void test_idle_and_modes(void)
{
    static const uint8_t held[] = {APP_KEY_F, APP_KEY_F, APP_KEY_F, APP_KEY_INVALID,
                                  APP_KEY_MENU, APP_KEY_MENU, APP_KEY_PTT, APP_KEY_EXIT};
    reset(held, COUNT(held));
    m.sql_mask = (1u << 0) | (1u << 1);
    run(COUNT(held) - 2);
    assert(m.frames_used == 3);
    frame(0, 0, "READY", "SQL: CLOSED");
    frame(1, 0, "READY", "SQL: OPEN");
    frame(2, 2, "READY", "SQL: CLOSED");
    no_audio_or_mmio();

    static const uint8_t keys[] = {APP_KEY_INVALID, APP_KEY_F, APP_KEY_INVALID,
                                  APP_KEY_MENU, APP_KEY_EXIT};
    static const uint8_t modes[] = {1, 2, 255};
    for (size_t i = 0; i < COUNT(modes); ++i) {
        reset(keys, COUNT(keys));
        m.mode = modes[i];
        run(COUNT(keys) - 2);
        assert(m.frames_used == 1);
        frame(0, 0, "FM REQUIRED", "SQL: CLOSED");
        no_audio_or_mmio();
    }

    for (unsigned frozen = 0; frozen <= 1; ++frozen) {
        reset(NULL, 0);
        m.ms = UINT32_MAX - 100;
        m.tick_step = frozen ? 0 : 1000;
        run(frozen ? POLL_LIMIT : 60);
        assert(m.frames_used == 1);
        no_audio_or_mmio();
    }
}

static void expect_claim(void)
{
    if (!(m.initial[APB1] & DACEN)) take(WRITE, APB1, m.initial[APB1] | DACEN);
}

static void expect_release(void)
{
    take(WRITE, CR, 0);
    take(WRITE, DHR, m.initial[DHR]);
    take(WRITE, MODER, m.initial[MODER]);
    if (!(m.initial[APB1] & DACEN)) take(WRITE, APB1, m.initial[APB1]);
}

static uint32_t expect_record(unsigned count, bool bad_sample)
{
    expect_claim();
    take(PATH, false, 0);
    take(OPEN, 0, 0);
    take(AF, APP_AF_FM, 0);
    take(DELAY, 50, 0);
    const uint32_t start = take(START, 0, 0);
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t at = take(SAMPLE, i, bad_sample && i == 0 ? 4096 : adc_value(i));
        assert(at - start == (i + 1) * PERIOD);
    }
    take(AF, APP_AF_MUTE, 0);
    take(CLOSE, 0, 0);
    expect_release();
    return start;
}

/* Reference stream uses one code at a time (no RAM clip or nibble packing).
 * The shared codec is tested separately; this checks the diagnostic's use of it. */
static uint16_t expected_pcm(unsigned i, adpcm_t *encoder, adpcm_t *decoder)
{
    return adpcm_decode(decoder, adpcm_encode(encoder, adc_value(i)));
}

static uint32_t expect_play(unsigned count, uint32_t first_late, uint32_t end_at)
{
    static const uint16_t steps[] = {
        7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
        73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
        449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
        2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
        7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
        24623,27086,29794,32767,
    };
    static const int8_t indices[] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};
    adpcm_t encoder, decoder;
    adpcm_init(&encoder, steps, indices);
    adpcm_init(&decoder, steps, indices);

    expect_claim();
    take(PATH, false, 0);
    take(AF, APP_AF_MUTE, 0);
    take(WRITE, MODER, m.initial[MODER] | PA4_MASK);
    take(WRITE, DHR, 2048);
    take(WRITE, CR, 1);
    take(WRITE, DHR, 2048);
    take(DELAY, 5, 0);
    take(PATH, true, 0);
    take(DELAY, 5, 0);
    const uint32_t start = take(START, 0, 0);
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t at = take(WRITE, DHR, expected_pcm(i, &encoder, &decoder));
        assert(at - start == (i + 1) * PERIOD + (i == 0 ? first_late : 0));
    }
    assert(take(PATH, false, 0) - start == end_at);
    take(WRITE, DHR, 2048);
    expect_release();
    return start;
}

static void expect_quiet_end(void)
{
    assert(m.cursor == m.logged && !m.speaker && m.af == APP_AF_MUTE);
}

static const uint8_t record_play[] = {APP_KEY_INVALID, APP_KEY_F, APP_KEY_INVALID,
                                      APP_KEY_MENU, APP_KEY_EXIT};
static const char span[] = "P-P: 3862";

static void test_manual_capture_and_repeated_play(void)
{
    static const uint8_t keys[] = {APP_KEY_INVALID, APP_KEY_F, APP_KEY_F, APP_KEY_INVALID,
                                  APP_KEY_MENU, APP_KEY_MENU, APP_KEY_INVALID,
                                  APP_KEY_MENU, APP_KEY_EXIT};
    reset(keys, COUNT(keys));
    /* Exercise populated (but idle) DMA/TIM6 registers and an already-on DAC clock. */
    m.reg[AHB] |= 1u;
    m.reg[APB1] |= DACEN | 16u;
    m.reg[CCR1] = m.reg[CCR3] = m.reg[TIM6] = 0x20u;
    /* First replay accepts exactly 3000 cycles of lateness; later slots must not drift. */
    m.fault = (struct clock_fault){3, PERIOD, 3000};
    run(COUNT(keys) - 2);
    assert(m.frames_used == 7);
    frame(0, 0, "READY", "SQL: CLOSED");
    frame(1, 0, "RECORDING...", "SQL: CLOSED");
    frame(2, 0, "REC OK / MENU", span);
    expect_record(SAMPLES, false);
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned poll = 3 + i * 3;
        frame(3 + i * 2, poll, "PLAYING...", span);
        frame(4 + i * 2, poll, "PLAY OK", span);
        /* 4096 sample writes plus two initial biases, one park and one restore. */
        expect_play(SAMPLES, i == 0 ? 3000u : 0u, (SAMPLES + 1) * PERIOD);
    }
    expect_quiet_end();
}

static void test_cycle_wrap(void)
{
    for (unsigned wrap_play = 0; wrap_play <= 1; ++wrap_play) {
        reset(record_play, COUNT(record_play));
        const uint32_t near_wrap = UINT32_MAX - 2500u;
        /* Between the two anchors: 4096 slots, the last capture overrun check,
         * two read increments, two polls, and the two playback settle delays. */
        const uint32_t between = SAMPLES * PERIOD + 2 * STEP + (2 * POLL_MS + 10) * CYCLES_PER_MS;
        m.clock = near_wrap - 50 * CYCLES_PER_MS - (wrap_play ? between : 0);
        run(COUNT(record_play) - 2);
        uint32_t rec = expect_record(SAMPLES, false);
        uint32_t play = expect_play(SAMPLES, 0, (SAMPLES + 1) * PERIOD);
        assert((wrap_play ? play : rec) == near_wrap);
        frame(4, 2, "PLAY OK", span);
        expect_quiet_end();
    }
}

static void test_timing_failures(void)
{
    for (unsigned i = 0; i < 3; ++i) {
        reset(record_play, COUNT(record_play));
        if (i == 0) m.fault = (struct clock_fault){0, STEP, 0};
        if (i == 1) m.fault = (struct clock_fault){0, 2 * PERIOD, 3500};
        if (i == 2) m.slow_adc_poll = 0; /* Conversion overruns the next deadline. */
        run(COUNT(record_play) - 2);
        assert(m.frames_used == 3); /* MENU cannot play a partial clip. */
        frame(2, 0, "REC FAILED", "SQL: CLOSED");
        expect_record(i == 0 ? 0u : 1u, false);
        assert(m.frozen_reads == (i == 0 ? 20000u : 0u));
        expect_quiet_end();
    }

    const uint32_t last = SAMPLES * PERIOD;
    const struct { uint32_t at, jump; unsigned count; } faults[] = {
        {2 * PERIOD, 3500, 1},                     /* Late during replay: no catch-up burst. */
        {last + STEP, 0, SAMPLES},                 /* Clock stalls during the final hold. */
        {last + PERIOD, 3500, SAMPLES},            /* Late even after all 4096 writes. */
    };
    for (size_t i = 0; i < COUNT(faults); ++i) {
        reset(record_play, COUNT(record_play));
        m.fault = (struct clock_fault){2, faults[i].at, faults[i].jump};
        run(COUNT(record_play) - 2);
        assert(m.frames_used == 5);
        frame(4, 2, "PLAY FAILED", span);
        expect_record(SAMPLES, false);
        expect_play(faults[i].count, 0, faults[i].at + faults[i].jump);
        assert(m.frozen_reads == (faults[i].jump ? 0u : 20000u));
        expect_quiet_end();
    }
}

static void test_failed_re_record_discards_clip(void)
{
    static const uint8_t keys[] = {APP_KEY_INVALID, APP_KEY_F, APP_KEY_INVALID, APP_KEY_F,
                                  APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_EXIT};
    reset(keys, COUNT(keys));
    m.bad_adc_poll = 2;
    run(COUNT(keys) - 2);
    assert(m.frames_used == 5);
    frame(2, 0, "REC OK / MENU", span);
    frame(4, 2, "REC FAILED", "SQL: CLOSED");
    expect_record(SAMPLES, false);
    expect_record(1, true);
    expect_quiet_end();
}

static void test_ownership_refusal(void)
{
    const struct { enum reg reg; uint32_t mask; bool set; } cases[] = {
        {IOP, 1u, false}, {APB2, 1u << 9, false},
        {ADC, 1u, false}, {ADC, 1u << 8, true},
        {AHB, 1u, true}, {AHB, 1u, true}, {APB1, 16u, true},
        {CR, 1u, true}, {CR, 2u, true}, {CR, 0u, false},
    };
    for (size_t i = 0; i < COUNT(cases); ++i) {
        reset(record_play, COUNT(record_play));
        const enum reg r = cases[i].reg;
        if (cases[i].set) m.reg[r] |= cases[i].mask;
        else m.reg[r] &= ~cases[i].mask;
        if (r == AHB) m.reg[i == 4 ? CCR3 : CCR1] = 0; /* Either DMA channel blocks. */
        if (i == 8) m.reg[APB1] |= DACEN; /* A nonzero DAC CR is busy, even without EN1. */
        if (i == 9) m.clock_write_blocked = true;
        run(COUNT(record_play) - 2);
        assert(m.frames_used == 3 && m.reads && m.speaker && m.af == APP_AF_FM);
        frame(2, 0, "REC FAILED", "SQL: CLOSED");
        if (i == 7 || i == 9) take(WRITE, APB1, m.initial[APB1] | DACEN);
        if (i == 7) take(WRITE, APB1, m.initial[APB1]);
        assert(m.cursor == m.logged);
    }

    reset(record_play, COUNT(record_play));
    m.reg[APB1] |= 16u;
    m.reg[TIM6] = 0x20u;
    m.busy_timer_poll = 2;
    run(COUNT(record_play) - 2);
    assert(m.frames_used == 5);
    frame(2, 0, "REC OK / MENU", span);
    frame(4, 2, "PLAY FAILED", span);
    expect_record(SAMPLES, false);
    expect_quiet_end(); /* No audio/MMIO writes during a refused replay. */
}

int main(void)
{
    test_entry_and_api();
    test_idle_and_modes();
    test_manual_capture_and_repeated_play();
    test_cycle_wrap();
    test_timing_failures();
    test_failed_re_record_discards_clip();
    test_ownership_refusal();
    puts("test_diagnostic_ram: API, guard, keys, capture, replay, timing, ownership and cleanup OK");
    return 0;
}
