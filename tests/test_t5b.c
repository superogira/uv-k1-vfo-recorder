/* Native T5B tests: link diagnostic_replay.c, t5_record.c and adpcm.c
 * with -DHOST_TEST -Isrc -Ibuild-test5/host-sdk. All flash is a RAM fixture. */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "t5_record.h"
#include "adpcm.h"

void app_main(const app_api_t *api);

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define DACEN (1u << 29)
#define PA4_MASK (3u << 8)
enum { SLOT = 0x80000, END = 0xa0000, META = 0x81000, PAYLOAD = 0x81100,
       COMMIT = 0x81900, MARKERS = 0x100000, PAGE = 256, SAMPLES = 4096,
       BYTES = 2048, FREQ = 14552500, MIN_STACK = 3456, PERIOD = 6000,
       STEP = 500, POLL_LIMIT = 1500 };
static uint8_t slot[END - SLOT], markers[8192];
static uint8_t saved_slot[sizeof slot], saved_markers[sizeof markers];
static uint16_t pcm[SAMPLES];
static const uint16_t steps[] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
    73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
    449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
    2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
    7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
    24623,27086,29794,32767
};
static const int8_t indices[] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};

enum wave { QUIET, LATE_PEAK, NEG_RAIL, POS_RAIL, SILENT };
static uint8_t *at(uint32_t addr)
{
    assert(addr >= SLOT && addr < END);
    return slot + addr - SLOT;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8u * i));
}

static void meta_crc(void) { put32(at(META) + 36, t5_crc32(at(META), 36)); }

static unsigned peak(void)
{
    unsigned p = 0;
    for (unsigned i = 0; i < SAMPLES; ++i) {
        unsigned mag = pcm[i] >= 2048 ? pcm[i] - 2048u : 2048u - pcm[i];
        if (mag > p) p = mag;
    }
    return p;
}

static void record(enum wave wave, uint32_t freq)
{
    memset(slot, 0xff, sizeof slot);
    memset(markers, 0xff, sizeof markers);
    /* Initialization history: firmware slot 2, config bank 3, B erased. */
    memcpy(markers, "FMP3", 4);
    put32(markers + 4, 0);
    put32(markers + 8, 0x1d800);
    put32(markers + 12, 0x89abcdefu);
    markers[16] = 2; markers[17] = 0xfd;
    markers[18] = 3; markers[19] = 0xfc;
    put32(markers + 20, 0xd0115b56u); /* Checked independently below. */
    assert(t5_crc32(markers, 20) == 0xd0115b56u);

    uint8_t *payload = at(PAYLOAD);
    adpcm_t enc, dec;
    adpcm_init(&enc, steps, indices);
    adpcm_init(&dec, steps, indices);
    for (unsigned i = 0; i < SAMPLES; ++i) {
        const int phase = (int)(i % 64u);
        int value = 2048 + (phase < 32 ? phase : 63 - phase) * 16 - 248;
        if (wave == LATE_PEAK && i >= SAMPLES - 128)
            value = phase < 32 ? 3248 : 848;
        uint8_t code = adpcm_encode(&enc, (uint16_t)value);
        if (wave == SILENT) code = 0;
        if (i >= SAMPLES - 64 && wave == NEG_RAIL) code = 15;
        if (i >= SAMPLES - 64 && wave == POS_RAIL) code = 7;
        if (i % 2u == 0) payload[i / 2] = code;
        else payload[i / 2] |= (uint8_t)(code << 4);
        /* Decode in chronological order, independently of the replay unpacker. */
        pcm[i] = adpcm_decode(&dec, code);
    }
    const unsigned p = peak();
    if (wave == QUIET) assert(p > 100 && p <= 511);
    if (wave == LATE_PEAK) assert(p > 1023 && p < 2047);
    if (wave == NEG_RAIL) assert(p == 2048 && pcm[SAMPLES - 1] == 0);
    if (wave == POS_RAIL) assert(p == 2047 && pcm[SAMPLES - 1] == 4095);
    if (wave == SILENT) assert(p == 0);

    uint8_t *meta = at(META);
    memcpy(meta, "VR51", 4);
    put32(meta + 4, 1);
    put32(meta + 8, SAMPLES);
    put32(meta + 12, 8000);
    put32(meta + 16, BYTES);
    put32(meta + 20, freq);
    /* Intentionally optimistic P-P: gain safety must use decoded peak, not P-P. */
    put32(meta + 24, 1);
    put32(meta + 28, 0);
    put32(meta + 32, t5_crc32(payload, BYTES));
    meta_crc();
    *at(COMMIT) = 0xa5;
}

enum reg { IOP, AHB, APB1, APB2, CCR1, CCR3, TIM6, ADC, MODER, CR, DHR, REG_COUNT };
static const uint32_t addresses[] = {
    [IOP] = 0x40021034u, [AHB] = 0x40021038u, [APB1] = 0x4002103cu,
    [APB2] = 0x40021040u, [CCR1] = 0x40020008u, [CCR3] = 0x40020030u,
    [TIM6] = 0x40001000u, [ADC] = 0x40012408u, [MODER] = 0x50000000u,
    [CR] = 0x40007400u, [DHR] = 0x40007408u,
};
enum kind { WRITE, PATH, AF, DELAY, START };
struct event { enum kind kind; uint32_t a, b, cycle; };
struct frame { char state[24], mode[20], gain[20]; bool freq, controls, exit; unsigned poll; };
static struct {
    uint32_t reg[REG_COUNT], initial[REG_COUNT];
    unsigned calls, stack_checks, backlights, status_clears, status_texts, status_blits;
    unsigned reads, storage_reads, loaded_reads, keys, ticks, polls, cycle_reads, frozen_reads;
    unsigned divisions;
    uint32_t stack, ms, tick_step, clock, seen, anchor, expected_freq;
    uint8_t af;
    bool speaker, drawing, block_clock, fault_fired, frozen;
    int fault_poll;
    uint32_t fault_at, jump;
    const uint8_t *keys_script;
    size_t script_size;
    struct frame frames[24];
    unsigned frames_used;
    struct event events[5 * (SAMPLES + 32)];
    unsigned logged, cursor;
} m;

static void note(void) { ++m.calls; }
static void worker_call(void)
{
    note();
    assert(m.stack_checks == 1 && m.stack >= MIN_STACK);
}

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
    for (unsigned i = 0; i < COUNT(addresses); ++i)
        if (addr == addresses[i]) return (enum reg)i;
    fprintf(stderr, "Unexpected MMIO address 0x%08" PRIx32 "\n", addr);
    assert(0);
    return REG_COUNT;
}

static void check_clock(enum reg r)
{
    if (r == CCR1 || r == CCR3) assert(m.reg[AHB] & 1u);
    if (r == TIM6) assert(m.reg[APB1] & 16u);
    if (r == ADC) assert(m.reg[APB2] & (1u << 9));
    if (r == MODER) assert(m.reg[IOP] & 1u);
    if (r == CR || r == DHR) assert(m.reg[APB1] & DACEN);
}

uint32_t host_read_reg(uint32_t addr)
{
    worker_call();
    const enum reg r = lookup(addr);
    check_clock(r);
    ++m.reads;
    return m.reg[r];
}

void host_write_reg(uint32_t addr, uint32_t value)
{
    worker_call();
    const enum reg r = lookup(addr);
    check_clock(r);
    log_event(WRITE, r, value);
    switch (r) {
    case APB1:
        assert(!((m.reg[r] ^ value) & ~DACEN));
        if (m.block_clock) return;
        break;
    case MODER: assert(!((m.reg[r] ^ value) & ~PA4_MASK) && !m.speaker); break;
    case CR: assert(value <= 1 && !m.speaker); break;
    case DHR: assert(value <= 4095); break;
    default: assert(!"Write outside the DAC/PA4 whitelist");
    }
    m.reg[r] = value;
}

static void storage_read(uint32_t addr, void *buffer, uint32_t size)
{
    worker_call();
    assert(!m.loaded_reads && !m.reads && !m.logged);
    assert(size == PAGE && addr % PAGE == 0 && (uintptr_t)buffer % 4 == 0);
    if (addr >= SLOT && addr <= END - PAGE) memcpy(buffer, at(addr), size);
    else {
        assert(addr >= MARKERS && addr <= MARKERS + sizeof markers - PAGE);
        memcpy(buffer, markers + addr - MARKERS, size);
    }
    ++m.storage_reads;
}

static void display_clear(void)
{
    note();
    assert(!m.drawing && m.frames_used < COUNT(m.frames));
    m.drawing = true;
    m.frames[m.frames_used].poll = m.polls;
}

static void bold(const char *s, uint8_t x, uint8_t end, uint8_t line)
{
    note();
    assert(m.drawing && x == 0 && end == 127 && line >= 2 && line <= 4);
    struct frame *f = &m.frames[m.frames_used];
    char *dst = line == 2 ? f->mode : line == 3 ? f->state : f->gain;
    assert(!*dst && strlen(s) < (line == 3 ? sizeof f->state : sizeof f->mode));
    strcpy(dst, s);
}

static void tiny(const char *s, uint8_t x, uint8_t y, bool bar, bool fill)
{
    note();
    assert(x == 2 && fill);
    if (bar) {
        assert(y == 0 && !strcmp(s, "VFO T5B  READ ONLY"));
        assert(m.status_clears == 1 && !m.status_blits);
        ++m.status_texts;
    } else {
        assert(m.drawing);
        struct frame *f = &m.frames[m.frames_used];
        if (y == 41) {
            assert(!f->controls && !strcmp(s, "MENU:Play F:Gain"));
            f->controls = true;
        } else {
            assert(!f->exit && y == 49 && !strcmp(s, "EXIT:Main  NO WRITE"));
            f->exit = true;
        }
    }
}

static void blit_full(void)
{
    note();
    assert(m.drawing && m.frames[m.frames_used].state[0]);
    const char *s = m.frames[m.frames_used].state;
    if (!strcmp(s, "CLIP READY") || !strcmp(s, "NO VALID CLIP")) {
        if (!m.loaded_reads) m.loaded_reads = m.storage_reads;
    }
    m.drawing = false;
    ++m.frames_used;
}
static void backlight(void) { note(); ++m.backlights; }
static void status_clear(void) { note(); ++m.status_clears; }
static void blit_status(void) { note(); ++m.status_blits; }
static uint32_t stack_free(void) { note(); ++m.stack_checks; return m.stack; }

static void draw_freq(uint32_t freq, uint8_t x, uint8_t line)
{
    worker_call();
    assert(m.drawing && freq == m.expected_freq && x == 0 && line == 0);
    assert(!m.frames[m.frames_used].freq);
    m.frames[m.frames_used].freq = true;
}

static uint8_t get_key(void)
{
    worker_call();
    assert(m.keys <= POLL_LIMIT);
    const unsigned i = m.keys++;
    if (!m.keys_script) return APP_KEY_INVALID;
    assert(i < m.script_size);
    return m.keys_script[i];
}

static uint32_t ticks(void)
{
    worker_call();
    assert(++m.ticks <= POLL_LIMIT + 2);
    return m.ms;
}

static void delay(uint32_t ms)
{
    note();
    m.clock += ms * 48000u;
    if (ms == 40) {
        assert(m.polls < POLL_LIMIT && !memcmp(m.reg, m.initial, sizeof m.reg));
        ++m.polls;
        m.ms += m.tick_step;
        m.cycle_reads = 0;
        m.fault_fired = m.frozen = false;
    } else {
        assert(ms == 5 || ms == 1500);
        log_event(DELAY, ms, 0);
        m.ms += ms;
    }
}

static void audio_path(bool on)
{
    worker_call();
    if (on) assert(m.af == APP_AF_MUTE && m.reg[CR] == 1 &&
                   (m.reg[MODER] & PA4_MASK) == PA4_MASK && m.reg[DHR] == 2048);
    m.speaker = on;
    log_event(PATH, on, 0);
}

static void set_af(uint8_t af)
{
    worker_call();
    assert(!m.speaker && af == APP_AF_MUTE);
    m.af = af;
    log_event(AF, af, 0);
}

static uint32_t cycles(void)
{
    worker_call();
    assert(m.speaker && m.reg[CR] == 1 && m.cycle_reads < 80000);
    if (m.cycle_reads++ == 0) {
        m.anchor = m.seen = m.clock;
        log_event(START, 0, 0);
    }
    if (!m.fault_fired && (int)m.polls == m.fault_poll && m.clock - m.anchor >= m.fault_at) {
        m.fault_fired = true;
        m.clock += m.jump;
        m.frozen = !m.jump;
    }
    m.seen = m.clock;
    if (m.frozen) ++m.frozen_reads;
    else m.clock += STEP;
    return m.seen;
}

static uint64_t divide(uint32_t n, uint32_t d)
{
    worker_call();
    assert(d && !memcmp(m.reg, m.initial, sizeof m.reg));
    ++m.divisions;
    return ((uint64_t)(n % d) << 32) | (n / d);
}

#define API_SIZE (offsetof(app_api_t, draw_frequency) + sizeof api.draw_frequency)
static const app_api_t api = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3, .api_size = API_SIZE,
    .display_clear = display_clear, .status_clear = status_clear, .print_bold = bold,
    .print_tiny = tiny, .blit_full = blit_full, .blit_status = blit_status,
    .draw_frequency = draw_freq, .get_key = get_key, .delay_ms = delay, .ticks_ms = ticks,
    .backlight_on = backlight, .sys_storage_read = storage_read, .sys_stack_free_now = stack_free,
    .audio_path = audio_path, .set_af = set_af, .cycles_48mhz = cycles, .uidivmod = divide,
    /* No write, capture, TX, flash, or other service is provided. */
};

static void reset(const uint8_t *keys, size_t n)
{
    memset(&m, 0, sizeof m);
    m.keys_script = keys;
    m.script_size = n;
    m.stack = MIN_STACK;
    m.tick_step = 40;
    m.expected_freq = FREQ;
    m.fault_poll = -1;
    m.speaker = true;
    m.af = APP_AF_FM;
    m.reg[IOP] = 0x21u;
    m.reg[AHB] = 0x80u;
    m.reg[APB1] = 0x04000800u;
    m.reg[APB2] = 0x204u;
    m.reg[ADC] = 0x000e0001u;
    m.reg[MODER] = 0xa5a5a1a5u;
    m.reg[DHR] = 837;
    /* Busy bits when clock-gated must not be read. */
    m.reg[CCR1] = m.reg[CCR3] = m.reg[TIM6] = 1;
    record(QUIET, FREQ);
}

static void run(unsigned polls)
{
    memcpy(m.initial, m.reg, sizeof m.reg);
    memcpy(saved_slot, slot, sizeof slot);
    memcpy(saved_markers, markers, sizeof markers);
    app_main(&api);
    assert(m.backlights == 1 && m.status_clears == 1 && m.status_texts == 1 &&
           m.status_blits == 1 && m.stack_checks == 1);
    if (m.stack >= MIN_STACK)
        assert(m.keys == (m.keys_script ? m.script_size : polls + 1));
    assert(m.polls == polls && !m.drawing);
    assert(m.storage_reads == m.loaded_reads);
    assert(!memcmp(m.reg, m.initial, sizeof m.reg));
    assert(!memcmp(slot, saved_slot, sizeof slot) && !memcmp(markers, saved_markers, sizeof markers));
}

static void frame(unsigned i, unsigned poll, const char *state, unsigned gain)
{
    assert(i < m.frames_used);
    const struct frame *f = &m.frames[i];
    assert(f->poll == poll && !strcmp(f->state, state) && f->exit);
    assert(f->freq == (gain != 0) && f->controls == (gain != 0));
    assert(!strcmp(f->mode, gain ? "FM / 0.512s" : ""));
    assert(!strcmp(f->gain, gain == 1 ? "GAIN UP TO 1X" : gain == 2 ? "GAIN UP TO 2X" :
                            gain == 4 ? "GAIN UP TO 4X" : ""));
}

static void untouched(void)
{
    assert(!m.logged && !m.reads && !m.divisions && m.speaker && m.af == APP_AF_FM);
}

static void test_entry(void)
{
    reset(NULL, 0);
    app_main(NULL);
    assert(!m.calls);
#define REJECT(field, value) do { app_api_t bad = api; bad.field = (value); \
    app_main(&bad); assert(!m.calls); } while (0)
    REJECT(abi_major, APP_ABI_MAJOR + 1);
    REJECT(api_level, 2);
    REJECT(api_size, API_SIZE - 1);
    REJECT(display_clear, NULL); REJECT(status_clear, NULL);
    REJECT(print_bold, NULL); REJECT(print_tiny, NULL);
    REJECT(blit_full, NULL); REJECT(blit_status, NULL);
    REJECT(get_key, NULL); REJECT(delay_ms, NULL); REJECT(ticks_ms, NULL);
    REJECT(backlight_on, NULL); REJECT(sys_storage_read, NULL);
    REJECT(cycles_48mhz, NULL); REJECT(sys_stack_free_now, NULL);
    REJECT(draw_frequency, NULL); REJECT(audio_path, NULL); REJECT(set_af, NULL);
    REJECT(uidivmod, NULL);
#undef REJECT
    untouched();
    assert(!m.storage_reads);

    m.stack = MIN_STACK - 1;
    run(0);
    assert(m.frames_used == 1 && !m.storage_reads && !m.keys && !m.ticks && !m.reads);
    frame(0, 0, "LOW STACK", 0);
    take(DELAY, 1500, 0);
    assert(m.cursor == m.logged && m.speaker && m.af == APP_AF_FM);

    static const uint8_t exit_now[] = {APP_KEY_EXIT};
    reset(exit_now, COUNT(exit_now));
    run(0); /* Exactly MIN_STACK passes; initial EXIT must not even load. */
    assert(!m.frames_used && !m.storage_reads && !m.ticks);
    untouched();
}

static void test_invalid_records(void)
{
    static const uint8_t keys[] = {APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_MENU, APP_KEY_F,
                                   APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_PTT, APP_KEY_EXIT};
    for (unsigned i = 0; i < 10; ++i) {
        reset(keys, COUNT(keys));
        switch (i) {
        case 0: memset(slot, 0xff, sizeof slot); break;
        case 1: *at(COMMIT) = 0xa7; break;
        case 2: *at(COMMIT + 1) = 0; break;
        case 3: *at(META + 36) ^= 1; break;
        case 4: *at(PAYLOAD + BYTES - 1) ^= 1; break;
        case 5: markers[16] = 3; markers[17] = 0xfc;
                put32(markers + 20, t5_crc32(markers, 20)); break;
        case 6: *at(END - 1) = 0; break;
        case 7: put32(at(META) + 28, 1); meta_crc(); break;
        case 8: put32(at(META) + 20, 0); meta_crc(); break;
        case 9: put32(at(META) + 20, 130000000u); meta_crc(); break;
        }
        run(COUNT(keys) - 2);
        assert(m.frames_used == 2 && m.storage_reads);
        frame(0, 0, "CHECKING SLOT 3", 0);
        frame(1, 0, "NO VALID CLIP", 0);
        untouched();
    }
}

/* One constant gain centered on 2048, bounded by the decoded peak of the
 * entire clip. Compute the expected rounding without relying on signed >>. */
static uint16_t expected_sample(unsigned i, unsigned q8)
{
    const int product = ((int)pcm[i] - 2048) * (int)q8;
    const int v = 2048 + (product >= 0 ? product / 256 : -((-product + 255) / 256));
    assert(v >= 0 && v <= 4095);
    return (uint16_t)v;
}

static uint32_t expect_play(unsigned gain, unsigned count, uint32_t first_late, uint32_t end_at)
{
    unsigned q8 = gain * 256u;
    const unsigned p = peak();
    if (p && p * q8 > 2047u * 256u) {
        const unsigned cap = 2047u * 256u / p;
        q8 = cap < 256 ? 256 : cap;
    }
    if (!(m.initial[APB1] & DACEN)) take(WRITE, APB1, m.initial[APB1] | DACEN);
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
        const uint32_t at = take(WRITE, DHR, expected_sample(i, q8));
        assert(at - start == (i + 1) * PERIOD + (i == 0 ? first_late : 0));
    }
    /* Final sample stays on the DAC for a full 125 us on successful plays. */
    assert(take(PATH, false, 0) - start == end_at);
    take(WRITE, DHR, 2048);
    take(WRITE, CR, 0);
    take(WRITE, DHR, m.initial[DHR]);
    take(WRITE, MODER, m.initial[MODER]);
    if (!(m.initial[APB1] & DACEN)) take(WRITE, APB1, m.initial[APB1]);
    return start;
}

static void quiet_end(void)
{
    assert(m.cursor == m.logged && !m.speaker && m.af == APP_AF_MUTE);
}

static void test_repeated_play(void)
{
    static const uint8_t keys[] = {
        APP_KEY_MENU, APP_KEY_MENU, APP_KEY_PTT, APP_KEY_INVALID, APP_KEY_MENU,
        APP_KEY_MENU, APP_KEY_INVALID, APP_KEY_F, APP_KEY_F, APP_KEY_INVALID,
        APP_KEY_MENU, APP_KEY_MENU, APP_KEY_INVALID, APP_KEY_F, APP_KEY_F,
        APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_MENU, APP_KEY_INVALID, APP_KEY_MENU,
        APP_KEY_INVALID, APP_KEY_F, APP_KEY_F, APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_EXIT
    };
    for (unsigned loud = 0; loud <= 1; ++loud) {
        reset(keys, COUNT(keys));
        if (loud) {
            /* A late, large transient must limit even the first quiet samples. */
            record(LATE_PEAK, FREQ);
            m.reg[AHB] |= 1;
            m.reg[APB1] |= DACEN | 16u;
            m.reg[CCR1] = m.reg[CCR3] = m.reg[TIM6] = 0x20u;
        }
        /* First play spans the 32-bit cycle wrap and accepts the lateness boundary. */
        m.clock = UINT32_MAX - 2500u - (3 * 40 + 10) * 48000u;
        m.fault_poll = 3; m.fault_at = PERIOD; m.jump = 3000;
        run(COUNT(keys) - 2);
        assert(m.frames_used == 15 && m.storage_reads == 554);
        frame(0, 0, "CHECKING SLOT 3", 0);
        frame(1, 0, "CLIP READY", 1);
        frame(2, 3, "PLAYING...", 1); frame(3, 3, "PLAY OK", 1);
        frame(4, 6, "CLIP READY", 2);
        frame(5, 9, "PLAYING...", 2); frame(6, 9, "PLAY OK", 2);
        frame(7, 12, "CLIP READY", 4);
        frame(8, 15, "PLAYING...", 4); frame(9, 15, "PLAY OK", 4);
        frame(10, 18, "PLAYING...", 4); frame(11, 18, "PLAY OK", 4);
        frame(12, 20, "CLIP READY", 1);
        frame(13, 23, "PLAYING...", 1); frame(14, 23, "PLAY OK", 1);
        static const unsigned gains[] = {1, 2, 4, 4, 1};
        for (unsigned i = 0; i < COUNT(gains); ++i) {
            const uint32_t start = expect_play(gains[i], SAMPLES, i ? 0 : 3000u, (SAMPLES + 1) * PERIOD);
            if (!i) assert(start == UINT32_MAX - 2500u);
        }
        assert(m.divisions == (loud ? 3u : 0u));
        quiet_end();
    }
}

static void test_max_gain_edges(void)
{
    /* A held F at entry and identical subsequent keys must not advance gain. */
    static const uint8_t keys[] = {APP_KEY_F, APP_KEY_F, APP_KEY_INVALID, APP_KEY_F,
                                   APP_KEY_INVALID, APP_KEY_F, APP_KEY_INVALID,
                                   APP_KEY_MENU, APP_KEY_EXIT};
    for (enum wave w = NEG_RAIL; w <= SILENT; ++w) {
        reset(keys, COUNT(keys));
        m.expected_freq = 129999999u;
        record(w, m.expected_freq);
        run(COUNT(keys) - 2);
        assert(m.frames_used == 6);
        frame(1, 0, "CLIP READY", 1);
        frame(2, 2, "CLIP READY", 2);
        frame(3, 4, "CLIP READY", 4);
        frame(4, 6, "PLAYING...", 4); frame(5, 6, "PLAY OK", 4);
        expect_play(4, SAMPLES, 0, (SAMPLES + 1) * PERIOD);
        assert(m.divisions == (w == POS_RAIL ? 1u : 0u));
        quiet_end();
    }
}

static void test_hardware_refusals(void)
{
    static const uint8_t keys[] = {APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_EXIT};
    for (unsigned i = 0; i < 9; ++i) {
        reset(keys, COUNT(keys));
        switch (i) {
        case 0: m.reg[IOP] &= ~1u; break;
        case 1: m.reg[APB2] &= ~(1u << 9); break;
        case 2: m.reg[ADC] ^= 1; break;
        case 3: m.reg[AHB] |= 1; m.reg[CCR3] = 0; break;
        case 4: m.reg[AHB] |= 1; m.reg[CCR1] = 0; break;
        case 5: m.reg[APB1] |= 16u; break;
        case 6: m.reg[APB1] |= DACEN; m.reg[CR] = 1; break;
        case 7: m.reg[CR] = 1; break;
        case 8: m.block_clock = true; break;
        }
        run(COUNT(keys) - 2);
        assert(m.frames_used == 4 && m.reads && !m.cycle_reads);
        frame(2, 0, "PLAYING...", 1); frame(3, 0, "PLAY FAILED", 1);
        if (i >= 7) take(WRITE, APB1, m.initial[APB1] | DACEN);
        if (i == 7) take(WRITE, APB1, m.initial[APB1]);
        assert(m.cursor == m.logged && m.speaker && m.af == APP_AF_FM);
    }
}

static void test_timing_failure_and_retry(void)
{
    static const uint8_t keys[] = {APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_INVALID,
                                   APP_KEY_MENU, APP_KEY_EXIT};
    static const struct { uint32_t at, jump; unsigned samples; } cases[] = {
        {STEP, 0, 0},                              /* stalled before first sample */
        {2 * PERIOD, 3500, 1},                     /* no burst to catch up */
        {SAMPLES * PERIOD + STEP, 0, SAMPLES},     /* stalled on final hold */
        {(SAMPLES + 1) * PERIOD, 3500, SAMPLES},    /* final deadline too late */
    };
    for (unsigned i = 0; i < COUNT(cases); ++i) {
        reset(keys, COUNT(keys));
        m.fault_poll = 0; m.fault_at = cases[i].at; m.jump = cases[i].jump;
        run(COUNT(keys) - 2);
        assert(m.frames_used == 6);
        frame(2, 0, "PLAYING...", 1); frame(3, 0, "PLAY FAILED", 1);
        frame(4, 2, "PLAYING...", 1); frame(5, 2, "PLAY OK", 1);
        expect_play(1, cases[i].samples, 0, cases[i].at + cases[i].jump);
        expect_play(1, SAMPLES, 0, (SAMPLES + 1) * PERIOD);
        assert(m.frozen_reads == (m.jump ? 0u : 20000u));
        quiet_end();
    }
}

static void test_timeout(void)
{
    for (unsigned frozen = 0; frozen <= 1; ++frozen) {
        reset(NULL, 0);
        m.ms = UINT32_MAX - 100;
        m.tick_step = frozen ? 0 : 1000;
        run(frozen ? POLL_LIMIT : 60);
        assert(m.frames_used == 2 && m.storage_reads);
        frame(1, 0, "CLIP READY", 1);
        untouched();
    }
}

int main(void)
{
    test_entry();
    test_invalid_records();
    test_repeated_play();
    test_max_gain_edges();
    test_hardware_refusals();
    test_timing_failure_and_retry();
    test_timeout();
    puts("test_t5b: ok");
    return 0;
}
