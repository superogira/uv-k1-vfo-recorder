/* Link with src/diagnostic_slots.c using the generated host SDK header.
 * For T4A also link src/t5_record.c and define STAGE_T4A. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app_api.h"
#ifdef STAGE_T4A
#include "t5_record.h"
#define STATUS_TEXT "VFO REC T4A  READ ONLY"
#else
#define STATUS_TEXT "VFO REC T4  READ ONLY"
#endif

void app_main(const app_api_t *api);

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
enum { FIRST_ADDRESS = 0x40000, SLOTS = 4, SLOT_BYTES = 128 * 1024,
       SECTOR_BYTES = 4096, BLOCK_BYTES = 256, BLOCKS_PER_SLOT = SLOT_BYTES / BLOCK_BYTES,
       SURVEY_BYTES = 512 * 1024, BLOCKS_PER_SURVEY = SURVEY_BYTES / BLOCK_BYTES,
       POLL_MS = 40, TIMEOUT_MS = 60000, POLL_LIMIT = TIMEOUT_MS / POLL_MS };

static uint8_t flash[SURVEY_BYTES];
struct fault { unsigned offset, copied; };
#ifdef STAGE_T4A
/* Independent literals from the T5 format, rather than sharing the reader's
 * address constants. All programming of flash/markers is fixture setup. */
enum { RECORD_BASE = 0x80000, RECORD_END = 0xa0000, META = 0x81000,
       PAYLOAD = 0x81100, COMMIT = 0x81900, PAYLOAD_LEN = 2048,
       MARKER_A = 0x100000, MARKER_B = 0x101000, MARKER_END = 0x102000,
       MIN_STACK = 3456, MAX_FREQ = 130000000 };
static uint8_t markers[MARKER_END - MARKER_A];
struct validation_fault {
    uint32_t address;
    unsigned pass; /* zero: every validation read; otherwise one-based */
    unsigned start, len; /* range left untouched within the page */
};
#endif
struct survey {
    unsigned reads, blits, hints, keys_at_start, polls_at_start;
    bool scanning_title, final_title;
    char rows[SLOTS][19];
#ifdef STAGE_T4A
    unsigned stack_checks, expected_stack_checks, validation_reads, validation_fault_hits;
    bool expected_validation;
    unsigned record_reads[BLOCKS_PER_SLOT], marker_reads[sizeof markers / BLOCK_BYTES];
    void *validation_scratch;
#endif
};
static struct {
    unsigned calls, backlights, status_clears, status_texts, status_blits;
    unsigned reads, bytes, scans, expected_scans, keys, polls, ticks, fault_hits;
    uint32_t now, tick_step;
    const uint8_t *script;
    size_t script_size;
    const struct fault *faults;
    size_t fault_count;
    void (*on_key)(unsigned index);
    struct survey *drawing;
    struct survey surveys[3];
#ifdef STAGE_T4A
    uint32_t stack;
    struct validation_fault validation_fault;
    unsigned expected_validation_fault_hits;
#endif
} m;

static uint8_t *slot_data(unsigned slot)
{
    assert(slot >= 1 && slot <= SLOTS);
    return flash + (slot - 1) * SLOT_BYTES;
}

#ifdef STAGE_T4A
static uint8_t *at(uint32_t address)
{
    if (address >= RECORD_BASE && address < RECORD_END)
        return flash + address - FIRST_ADDRESS;
    assert(address >= MARKER_A && address < MARKER_END);
    return markers + address - MARKER_A;
}

static bool validating(const struct survey *s)
{
    /* Validation is allowed only after surveying all of S3, before its row
     * and progress blit, and never in the other slots or key polling. */
    return s && s->reads == 3 * BLOCKS_PER_SLOT && s->blits == 3 && !s->rows[2][0];
}

static uint32_t stack_free_now(void)
{
    ++m.calls;
    struct survey *s = m.drawing;
    assert(validating(s) && ++s->stack_checks == s->expected_stack_checks);
    assert(!s->validation_reads);
    return m.stack;
}

static void validation_read(struct survey *s, uint32_t address, void *buffer)
{
    assert(s->expected_validation && s->stack_checks == 1 && m.stack >= MIN_STACK);
    assert(address % BLOCK_BYTES == 0);
    unsigned pass;
    if (address >= RECORD_BASE && address < RECORD_END)
        pass = ++s->record_reads[(address - RECORD_BASE) / BLOCK_BYTES];
    else {
        assert(address >= MARKER_A && address < MARKER_END);
        pass = ++s->marker_reads[(address - MARKER_A) / BLOCK_BYTES];
    }
    assert(pass <= 2);
    if (!s->validation_reads) s->validation_scratch = buffer;
    assert(s->validation_scratch == buffer); /* One aligned 256-byte read scratch. */
    assert(++s->validation_reads <= BLOCKS_PER_SLOT + sizeof markers / BLOCK_BYTES + 11);

    const uint8_t *src = at(address);
    const struct validation_fault *f = &m.validation_fault;
    if (address == f->address && (!f->pass || pass == f->pass)) {
        assert(f->len && f->start + f->len <= BLOCK_BYTES);
        ++s->validation_fault_hits;
        memcpy(buffer, src, f->start);
        const unsigned end = f->start + f->len;
        memcpy((uint8_t *)buffer + end, src + end, BLOCK_BYTES - end);
    } else {
        memcpy(buffer, src, BLOCK_BYTES);
    }
}
#endif

static void storage_read(uint32_t address, void *buffer, uint32_t size)
{
    ++m.calls;
    struct survey *s = m.drawing;
    assert(s && s->scanning_title && s->reads < BLOCKS_PER_SURVEY);
    assert(size == BLOCK_BYTES && buffer && (uintptr_t)buffer % 4u == 0u);
#ifdef STAGE_T4A
    if (validating(s)) {
        validation_read(s, address, buffer);
        return;
    }
#endif
    assert(s->blits == 1 + s->reads / BLOCKS_PER_SLOT);
    const unsigned offset = s->reads * BLOCK_BYTES;
    /* No gaps, extra reads, repeated blocks or access outside slots 1..4
     * in the baseline full survey, even when T4A also validates S3. */
    assert(address == FIRST_ADDRESS + offset);
    unsigned copied = size;
    for (size_t i = 0; i < m.fault_count; ++i) {
        if (offset == m.faults[i].offset) {
            copied = m.faults[i].copied;
            assert(copied < size);
            ++m.fault_hits;
        }
    }
    /* The API returns void. Leave any unread tail (or whole block) untouched. */
    if (copied) memcpy(buffer, flash + offset, copied);
    ++s->reads;
    ++m.reads;
    m.bytes += size;
}

static void backlight_on(void) { ++m.calls; assert(++m.backlights == 1); }
static void status_clear(void) { ++m.calls; assert(++m.status_clears == 1); }
static void blit_status(void)
{
    ++m.calls;
    assert(m.status_clears == 1 && m.status_texts == 1 && !m.drawing);
    assert(++m.status_blits == 1);
}

static void display_clear(void)
{
    ++m.calls;
    assert(!m.drawing && m.status_blits == 1 && m.keys);
    assert(m.scans < m.expected_scans && m.scans < COUNT(m.surveys));
    assert(m.reads == m.scans * BLOCKS_PER_SURVEY);
    m.drawing = &m.surveys[m.scans];
    m.drawing->keys_at_start = m.keys;
    m.drawing->polls_at_start = m.polls;
}

static void bold(const char *text, uint8_t x, uint8_t end, uint8_t line)
{
    ++m.calls;
    /* Seven 128-pixel framebuffer pages, small bold font is 7 px/char. */
    assert(line < 7 && x < 128 && end < 128);
    assert(strlen(text) * 7u <= (end > x ? end - x + 1u : 128u - x));
    struct survey *s = m.drawing;
    assert(s);
    if (line == 0) {
        if (!s->reads) {
            assert(!s->scanning_title && !s->blits && !strcmp(text, "SCANNING 1-4"));
            s->scanning_title = true;
        } else {
            assert(s->reads == BLOCKS_PER_SURVEY && s->blits == 5 && !s->final_title);
            assert(!strcmp(text, "NON-FF SECTORS    "));
            s->final_title = true;
        }
    } else {
        assert(line <= SLOTS && s->reads == line * BLOCKS_PER_SLOT && s->blits == line);
        char *row = s->rows[line - 1];
        assert(!*row && strlen(text) < sizeof s->rows[0]);
        strcpy(row, text);
    }
}

static void tiny(const char *text, uint8_t x, uint8_t y, bool bar, bool fill)
{
    ++m.calls;
    assert(fill && x + strlen(text) * 4u <= 128u && y <= (bar ? 2u : 50u));
    if (bar) {
        assert(!m.drawing && m.status_clears == 1 && !m.status_blits && y == 0);
        assert(!strcmp(text, STATUS_TEXT) && ++m.status_texts == 1);
    } else {
        struct survey *s = m.drawing;
        assert(s && s->final_title && s->blits == 5);
        if (s->hints == 0) assert(y == 41 && !strcmp(text, "MENU:Rescan EXIT:Main"));
        else assert(s->hints == 1 && y == 49 && !strcmp(text, "BLANK is not reserved"));
        ++s->hints;
    }
}

static void blit_full(void)
{
    ++m.calls;
    struct survey *s = m.drawing;
    assert(s && s->scanning_title && s->blits <= 5);
    if (s->blits <= SLOTS) {
        assert(s->reads == s->blits * BLOCKS_PER_SLOT);
        if (s->blits) assert(s->rows[s->blits - 1][0]);
        ++s->blits;
    } else {
        assert(s->reads == BLOCKS_PER_SURVEY && s->final_title && s->hints == 2);
        ++s->blits;
        ++m.scans;
        m.drawing = NULL;
    }
}

static uint8_t get_key(void)
{
    ++m.calls;
    /* The whole survey, including progress drawing, must not service keys. */
    assert(!m.drawing && m.status_blits == 1 && m.keys <= POLL_LIMIT);
    unsigned index = m.keys++;
    if (index) assert(index == m.polls + 1);
    if (!m.script) return APP_KEY_INVALID;
    assert(index < m.script_size);
    if (m.on_key) m.on_key(index);
    return m.script[index];
}

static uint32_t ticks_ms(void)
{
    ++m.calls;
    assert(!m.drawing && m.scans && ++m.ticks <= POLL_LIMIT + 1u);
    return m.now;
}

static void delay_ms(uint32_t ms)
{
    ++m.calls;
    assert(!m.drawing && ms == POLL_MS && m.polls < POLL_LIMIT && m.keys == m.polls + 2);
    ++m.polls;
    m.now += m.tick_step;
}

#define MIN_API_SIZE (offsetof(app_api_t, sys_storage_read) + sizeof valid.sys_storage_read)
static const app_api_t valid = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3, .api_size = MIN_API_SIZE,
    .display_clear = display_clear, .status_clear = status_clear,
    .print_bold = bold, .print_tiny = tiny, .blit_full = blit_full, .blit_status = blit_status,
    .get_key = get_key, .delay_ms = delay_ms, .ticks_ms = ticks_ms,
    .backlight_on = backlight_on, .sys_storage_read = storage_read,
    /* Only the read-only survey's required callbacks are available. */
};

/* Also exercise a larger API with forbidden services present: NULL alone would
 * miss a regression that calls an unrelated service only when available. */
#define TRAP(ret, name, args, ignore) \
    static ret name args { ignore; fprintf(stderr, "Forbidden callback: %s\n", #name); abort(); }
TRAP(void, forbid_void, (void), (void)0)
TRAP(void, forbid_bool, (bool on), (void)on)
TRAP(void, forbid_u8, (uint8_t v), (void)v)
TRAP(void, forbid_u16, (uint16_t v), (void)v)
TRAP(void, forbid_tone, (uint16_t hz, uint16_t ms), (void)hz; (void)ms)
TRAP(uint8_t, forbid_u8_result, (void), (void)0)
TRAP(uint16_t, forbid_word, (void), (void)0)
TRAP(uint32_t, forbid_u32_result, (void), (void)0)
TRAP(int16_t, forbid_rssi, (void), (void)0)
TRAP(uint16_t, forbid_bk_read, (uint8_t reg), (void)reg)
TRAP(void, forbid_bk_write, (uint8_t reg, uint16_t v), (void)reg; (void)v)
TRAP(void, forbid_cfg_load, (uint8_t *p, uint8_t n), (void)p; (void)n)
TRAP(void, forbid_cfg_save, (const uint8_t *p, uint8_t n), (void)p; (void)n)
TRAP(void, forbid_beam_get, (app_beam_channel_t *p), (void)p)
TRAP(uint16_t, forbid_beam_save, (const app_beam_channel_t *p), (void)p)
TRAP(bool, forbid_vfo_stage, (const app_beam_channel_t *p), (void)p)
TRAP(uint16_t, forbid_serial_read, (uint8_t port, void *p, uint16_t n), (void)port; (void)p; (void)n)
TRAP(bool, forbid_serial_write, (uint8_t port, const void *p, uint16_t n), (void)port; (void)p; (void)n)
TRAP(uint8_t, forbid_serial_ctl, (uint8_t port, uint32_t baud), (void)port; (void)baud)
TRAP(bool, forbid_handoff, (const char *name, const void *p, uint8_t n), (void)name; (void)p; (void)n)
TRAP(int, forbid_mr, (uint8_t op, uint16_t index, void *p), (void)op; (void)index; (void)p)
#undef TRAP

#ifdef STAGE_T4A
/* Trap even host-instrumented MMIO. Raw MMIO would also fail on the host. */
uint32_t host_read_reg(uint32_t addr)
{
    fprintf(stderr, "Forbidden MMIO read: 0x%08lx\n", (unsigned long)addr);
    abort();
}

void host_write_reg(uint32_t addr, uint32_t value)
{
    (void)value;
    fprintf(stderr, "Forbidden MMIO write: 0x%08lx\n", (unsigned long)addr);
    abort();
}
#endif

static app_api_t full_api(void)
{
    app_api_t a = valid;
    a.api_level = APP_API_LEVEL;
    a.api_size = sizeof a;
    a.bk_read = forbid_bk_read; a.bk_write = forbid_bk_write; a.rssi_dbm = forbid_rssi;
    a.audio_path = a.set_agc = a.led = forbid_bool; a.set_af = forbid_u8;
    a.play_tone = a.play_tone_raw = forbid_tone;
    a.prepare_tone = a.tones_off_rx = a.fm_exit = a.fm_commit = forbid_void;
    a.rx_freq = a.tx_freq = a.cycles_48mhz = a.sys_stack_free_min = forbid_u32_result;
#ifdef STAGE_T4A
    a.sys_stack_free_now = stack_free_now;
#else
    a.sys_stack_free_now = forbid_u32_result;
#endif
    a.cfg_load = forbid_cfg_load; a.cfg_save = forbid_cfg_save;
    a.tx_state = forbid_u8_result; a.tx_tone = forbid_u16;
    a.tx_set_params = a.tx_prepare = a.tx_end = forbid_void;
    a.tx_mute = a.tx_carrier = forbid_bool;
    a.af_capture_open = a.af_capture_close = forbid_void; a.af_capture_sample = forbid_word;
    a.beam_prepare = a.beam_leave = forbid_void; a.beam_get = forbid_beam_get;
    a.beam_save = forbid_beam_save; a.vfo_stage = forbid_vfo_stage;
    a.serial_read = forbid_serial_read; a.serial_write = forbid_serial_write; a.serial_ctl = forbid_serial_ctl;
    a.handoff = forbid_handoff; a.mr = forbid_mr;
    a.backlight_update = a.battery_sample = a.viewer_update = forbid_void;
    /* Any remaining unrelated callbacks stay NULL; a call is also a failure. */
    return a;
}

static const uint8_t exit_after_scan[] = {APP_KEY_INVALID, APP_KEY_EXIT};

static void reset(const uint8_t *script, size_t n, unsigned scans)
{
    memset(&m, 0, sizeof m);
    memset(flash, 0xff, sizeof flash);
#ifdef STAGE_T4A
    memset(markers, 0xff, sizeof markers);
    m.stack = MIN_STACK;
#endif
    m.script = script;
    m.script_size = n;
    m.expected_scans = scans;
    m.tick_step = POLL_MS;
}

static void run(const app_api_t *a, unsigned polls, unsigned keys, unsigned ticks)
{
    app_main(a);
    assert(m.backlights == 1 && m.status_clears == 1 && m.status_texts == 1 && m.status_blits == 1);
    assert(m.scans == m.expected_scans && !m.drawing);
    assert(m.reads == m.scans * BLOCKS_PER_SURVEY && m.bytes == m.scans * SURVEY_BYTES);
    assert(m.fault_hits == m.scans * m.fault_count);
#ifdef STAGE_T4A
    unsigned validation_fault_hits = 0;
    for (unsigned i = 0; i < m.scans; ++i) {
        const struct survey *s = &m.surveys[i];
        assert(s->stack_checks == s->expected_stack_checks);
        assert((s->validation_reads != 0) == s->expected_validation);
        validation_fault_hits += s->validation_fault_hits;
    }
    assert(validation_fault_hits == m.expected_validation_fault_hits);
#endif
    assert(m.polls == polls && m.keys == keys && m.ticks == ticks);
}

static void expect_rows(unsigned scan, const char *s1, const char *s2, const char *s3, const char *s4)
{
    assert(scan < m.scans);
    const struct survey *s = &m.surveys[scan];
    const char *expected[] = {s1, s2, s3, s4};
    assert(s->blits == 6);
    for (unsigned i = 0; i < COUNT(expected); ++i) {
        if (strcmp(s->rows[i], expected[i])) {
            fprintf(stderr, "Survey %u slot %u: got '%s', expected '%s'\n", scan, i + 1, s->rows[i], expected[i]);
            assert(0);
        }
    }
}

static void single_survey(void)
{
    app_api_t a = full_api();
    run(&a, 0, 2, 2);
}

static void header(unsigned slot, uint16_t version, uint8_t flags, uint32_t size)
{
    /* A plausible little-endian FMB1 header, not a verified firmware image. */
    uint8_t *p = slot_data(slot);
    memcpy(p, "FMB1", 4);
    p[4] = (uint8_t)version; p[5] = (uint8_t)(version >> 8);
    p[6] = flags;
    for (unsigned i = 0; i < 4; ++i) p[8 + i] = (uint8_t)(size >> (8 * i));
}

static void test_entry_and_api(void)
{
    reset(NULL, 0, 0);
    app_main(NULL);
    assert(!m.calls);
#define REJECT(field, value) do { \
        app_api_t bad = valid;   \
        bad.field = (value);     \
        app_main(&bad);          \
        assert(!m.calls);        \
    } while (0)
    REJECT(abi_major, 0);
    REJECT(abi_major, APP_ABI_MAJOR + 1u);
    REJECT(api_level, 0);
    REJECT(api_level, 2);
    REJECT(api_size, 0);
    REJECT(api_size, MIN_API_SIZE - 1);
    REJECT(display_clear, NULL);
    REJECT(status_clear, NULL);
    REJECT(print_bold, NULL);
    REJECT(print_tiny, NULL);
    REJECT(blit_full, NULL);
    REJECT(blit_status, NULL);
    REJECT(get_key, NULL);
    REJECT(delay_ms, NULL);
    REJECT(ticks_ms, NULL);
    REJECT(backlight_on, NULL);
    REJECT(sys_storage_read, NULL);
#undef REJECT

    static const uint8_t exit_held[] = {APP_KEY_EXIT};
    reset(exit_held, COUNT(exit_held), 0);
    run(&valid, 0, 1, 0); /* EXIT already held: no flash survey. */

    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    run(&valid, 0, 2, 2); /* Exact minimum API size, no unrelated services. */
    expect_rows(0, "S1 BLANK   00/32", "S2 BLANK   00/32", "S3 BLANK   00/32", "S4 BLANK   00/32");
}

static void test_classifications(void)
{
    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    slot_data(2)[SLOT_BYTES - 1] = 0xfe; /* Last byte of an otherwise erased slot. */
    header(3, 1, 1, 0x1d800);           /* Header only, no actual firmware payload. */
    slot_data(4)[0] = 'X';
    for (unsigned i = 0; i < 32; ++i) slot_data(4)[(i + 1) * SECTOR_BYTES - 1] = 0;
    single_survey();
    expect_rows(0, "S1 BLANK   00/32", "S2 DIRTY   01/32", "S3 FW-HDR  01/32", "S4 INVALID 32/32");
}

static void test_sector_counts(void)
{
    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    memset(slot_data(1), 0, SLOT_BYTES); /* Zero is not erased, including zero magic. */
    uint8_t *p = slot_data(2);
    p[SECTOR_BYTES - 1] = p[SECTOR_BYTES] = p[SECTOR_BYTES + 1] = p[2 * SECTOR_BYTES - 1] = 0;
    header(3, 1, 1, 1);
    for (unsigned i = 1; i <= 9; ++i) slot_data(3)[2 * i * SECTOR_BYTES + 127] = 0x7f;
    memset(slot_data(4), 0, 4);
    slot_data(4)[SLOT_BYTES - 1] = 0;
    single_survey();
    expect_rows(0, "S1 DIRTY   32/32", "S2 DIRTY   02/32", "S3 FW-HDR  10/32", "S4 DIRTY   02/32");
}

static void test_header_validation(void)
{
    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    header(1, 1, 3, 1);       /* Minimum size, other flag bits may also be set. */
    header(2, 1, 0x81, 0x1d800);
    header(3, 1, 1, 0);
    header(4, 1, 1, 0x1d801);
    single_survey();
    expect_rows(0, "S1 FW-HDR  01/32", "S2 FW-HDR  01/32", "S3 INVALID 01/32", "S4 INVALID 01/32");

    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    header(1, 0, 1, 1);
    header(2, 0x0101, 1, 1); /* The high version byte matters too. */
    header(3, 1, 2, 1);      /* Nonzero flags without the required bit. */
    header(4, 1, 1, 1);
    memcpy(slot_data(4), "1BMF", 4); /* Wrong byte order of the magic. */
    single_survey();
    expect_rows(0, "S1 INVALID 01/32", "S2 INVALID 01/32", "S3 INVALID 01/32", "S4 INVALID 01/32");
}

static void test_incomplete_reads(void)
{
    static const struct fault faults[] = {
        {SLOT_BYTES - BLOCK_BYTES, BLOCK_BYTES - 1}, /* Just the last byte is missing. */
        {SLOT_BYTES + BLOCK_BYTES, 0},              /* Prior block was all FF. */
        {SLOT_BYTES + 2 * BLOCK_BYTES, 0},          /* Same sector, still count it once. */
        {2 * SLOT_BYTES, 0},                        /* Missing header block. */
        {3 * SLOT_BYTES, 4},                        /* FF magic only. */
        {3 * SLOT_BYTES + SECTOR_BYTES, 1},
    };
    reset(exit_after_scan, COUNT(exit_after_scan), 1); /* Entire backing flash is erased. */
    m.faults = faults;
    m.fault_count = COUNT(faults);
#ifdef STAGE_T4A
    /* The incomplete S3 header read yields DIRTY 01/32, so the optional
     * validator must try it, then reject the absent marker history. */
    m.surveys[0].expected_stack_checks = 1;
    m.surveys[0].expected_validation = true;
#endif
    single_survey();
    expect_rows(0, "S1 DIRTY   01/32", "S2 DIRTY   01/32", "S3 DIRTY   01/32", "S4 DIRTY   02/32");
}

#ifdef STAGE_T4A
static void put32(uint8_t *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(n >> (8u * i));
}

static void marker(uint32_t address, uint32_t generation, uint8_t fw, uint8_t bank)
{
    uint8_t *p = at(address);
    memcpy(p, "FMP3", 4);
    put32(p + 4, generation);
    put32(p + 8, 0x1d800u);
    put32(p + 12, 0x89abcdefu);
    p[16] = fw; p[17] = (uint8_t)~fw;
    p[18] = bank; p[19] = (uint8_t)~bank;
    put32(p + 20, t5_crc32(p, 20));
}

static void meta_crc(void)
{
    put32(at(META + 36), t5_crc32(at(META), 36));
}

static void recording(uint32_t freq)
{
    marker(MARKER_A, 0, 2, 3); /* Initial history, independent FW slot/bank. */
    assert(!memcmp(at(MARKER_A + 20), "\x56\x5b\x11\xd0", 4));
    uint8_t *payload = at(PAYLOAD), *meta = at(META);
    for (unsigned i = 0; i < PAYLOAD_LEN; ++i)
        payload[i] = (uint8_t)(i * 17u + i / 256u);
    memcpy(meta, "VR51", 4);
    put32(meta + 4, 1);
    put32(meta + 8, 4096);
    put32(meta + 12, 8000);
    put32(meta + 16, PAYLOAD_LEN);
    put32(meta + 20, freq);
    put32(meta + 24, 4095);
    put32(meta + 28, 0);
    /* Independent zlib fixture CRCs, as in test_t5_record.c. */
    put32(meta + 32, 0x05917b00u);
    assert(t5_crc32(payload, PAYLOAD_LEN) == 0x05917b00u);
    meta_crc();
    if (freq == 14552500u) assert(!memcmp(meta + 36, "\xb1\xcb\x9d\x39", 4));
    *at(COMMIT) = 0xa5;
}

static void expect_validation(unsigned scan, bool attempt)
{
    assert(scan < m.expected_scans);
    m.surveys[scan].expected_stack_checks = 1;
    m.surveys[scan].expected_validation = attempt;
}

static void expect_s3(unsigned scan, const char *row)
{
    expect_rows(scan, "S1 BLANK   00/32", "S2 BLANK   00/32", row, "S4 BLANK   00/32");
}

/* The unchanged successful t5_load reads every page of S3 and both marker
 * sectors, with double reads of the arbitrary prefixes. Survey reads are
 * accounted for separately; neither metadata-only nor CRC-only is enough. */
static void expect_full_validation(unsigned scan, bool second_marker)
{
    const struct survey *s = &m.surveys[scan];
    assert(s->validation_reads == (second_marker ? 555u : 554u));
    for (unsigned i = 0; i < COUNT(s->record_reads); ++i) {
        const unsigned address = RECORD_BASE + i * BLOCK_BYTES;
        assert(s->record_reads[i] == (address >= META && address < COMMIT ? 2u : 1u));
    }
    for (unsigned i = 0; i < COUNT(s->marker_reads); ++i) {
        const unsigned address = MARKER_A + i * BLOCK_BYTES;
        assert(s->marker_reads[i] == (address == MARKER_A ||
               (second_marker && address == MARKER_B) ? 2u : 1u));
    }
}

static void test_recording_and_frequency(void)
{
    static const struct { uint32_t freq; bool valid; } cases[] = {
        {14552500u, true}, {1u, true}, {MAX_FREQ - 1u, true},
        {0u, false}, {MAX_FREQ, false}, {UINT32_MAX, false},
    };
    for (unsigned i = 0; i < COUNT(cases); ++i) {
        reset(exit_after_scan, COUNT(exit_after_scan), 1);
        recording(cases[i].freq);
        const bool successor = i % 2u != 0;
        if (successor) marker(MARKER_B, 1, 4, 3);
        expect_validation(0, true);
        single_survey();
        expect_s3(0, cases[i].valid ? "S3 REC     01/32" : "S3 DIRTY   01/32");
        expect_full_validation(0, successor); /* Frequency policy follows t5_load. */
    }
}

static void test_recording_fallbacks(void)
{
    for (unsigned i = 0; i < 12; ++i) {
        reset(exit_after_scan, COUNT(exit_after_scan), 1);
        recording(14552500u);
        switch (i) {
        case 0: *at(COMMIT) = 0xff; break; /* absent commit */
        case 1: *at(COMMIT) = 0xa7; break; /* torn commit */
        case 2: memset(at(PAYLOAD + BLOCK_BYTES), 0xff, BLOCK_BYTES); break;
        case 3: *at(META + 36) ^= 1u; break; /* bad metadata CRC */
        case 4: put32(at(META + 28), 1); meta_crc(); break; /* wrong mode, valid CRC */
        case 5: *at(PAYLOAD + PAYLOAD_LEN - 1) ^= 1u; break;
        case 6: memset(markers, 0xff, sizeof markers); break;
        case 7: marker(MARKER_B, 1, 3, 4); break; /* S3 claimed as firmware */
        case 8: marker(MARKER_B, 2, 4, 3); break; /* nonadjacent generation */
        case 9: *at(MARKER_A + 20) ^= 1u; break;
        case 10: *at(COMMIT + 1) = 0; break;
        case 11: *at(META + SECTOR_BYTES - 1) = 0; break; /* same dirty sector */
        }
        expect_validation(0, true);
        single_survey();
        expect_s3(0, "S3 DIRTY   01/32");
    }
}

static void test_recording_gate(void)
{
    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    recording(14552500u);
    /* Extra programmed data elsewhere in S3 makes it ineligible, even
     * with an otherwise valid clip and enough stack. */
    *at(RECORD_END - 1) = 0;
    single_survey();
    expect_s3(0, "S3 DIRTY   02/32");

    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    recording(14552500u);
    /* Other slots are never validated, even with the identical clip bytes. */
    memcpy(slot_data(1), slot_data(3), SLOT_BYTES);
    memcpy(slot_data(2), slot_data(3), SLOT_BYTES);
    memcpy(slot_data(4), slot_data(3), SLOT_BYTES);
    memset(slot_data(3), 0xff, SLOT_BYTES);
    single_survey();
    expect_rows(0, "S1 DIRTY   01/32", "S2 DIRTY   01/32", "S3 BLANK   00/32", "S4 DIRTY   01/32");

    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    recording(14552500u);
    /* The survey sees an extra non-FF sector after an incomplete read.
     * Even if t5_load could recover on a retry, it must not be tried here. */
    static const struct fault fault = {RECORD_END - FIRST_ADDRESS - BLOCK_BYTES, BLOCK_BYTES - 1};
    m.faults = &fault;
    m.fault_count = 1;
    single_survey();
    expect_s3(0, "S3 DIRTY   02/32");
}

static void test_optional_stack(void)
{
    for (unsigned i = 0; i < 5; ++i) {
        reset(exit_after_scan, COUNT(exit_after_scan), 1);
        recording(14552500u);
        app_api_t a = full_api();
        switch (i) {
        case 0: m.stack = MIN_STACK - 1; expect_validation(0, false); break;
        case 1: m.stack = 0; expect_validation(0, false); break;
        case 2: a.sys_stack_free_now = NULL; break; /* callback absent */
        case 3: a.api_size = offsetof(app_api_t, sys_stack_free_now) + sizeof a.sys_stack_free_now - 1;
                break; /* non-NULL but outside advertised ABI size */
        case 4: a.api_size = MIN_API_SIZE; break; /* original minimum ABI */
        }
        run(&a, 0, 2, 2);
        expect_s3(0, "S3 DIRTY   01/32");
    }
    reset(exit_after_scan, COUNT(exit_after_scan), 1);
    recording(14552500u);
    app_api_t a = full_api();
    a.api_size = offsetof(app_api_t, sys_stack_free_now) + sizeof a.sys_stack_free_now;
    expect_validation(0, true); /* Exact optional field size and exactly 3456 bytes. */
    run(&a, 0, 2, 2);
    expect_s3(0, "S3 REC     01/32");
    expect_full_validation(0, false);
}

static void test_validation_read_faults(void)
{
    static const struct { struct validation_fault fault; unsigned hits; } cases[] = {
        {{MARKER_A, 1, 0, BLOCK_BYTES}, 1},
        {{MARKER_A, 2, 4, 1}, 1}, /* omitted generation byte (00) */
        {{MARKER_B, 1, BLOCK_BYTES - 1, 1}, 1}, /* erased marker B tail */
        {{META, 2, 28, 1}, 1}, /* omitted mode byte (00) */
        {{PAYLOAD, 0, 0, BLOCK_BYTES}, 2},
        {{PAYLOAD, 2, 0, 1}, 1}, /* omitted first payload byte (00) */
        {{PAYLOAD + BLOCK_BYTES, 1, BLOCK_BYTES - 1, 1}, 1},
        {{COMMIT, 1, BLOCK_BYTES - 1, 1}, 1},
        {{COMMIT + BLOCK_BYTES, 1, 0, BLOCK_BYTES}, 1},
        {{RECORD_END - BLOCK_BYTES, 1, BLOCK_BYTES - 1, 1}, 1},
    };
    for (unsigned i = 0; i < COUNT(cases); ++i) {
        reset(exit_after_scan, COUNT(exit_after_scan), 1);
        recording(14552500u);
        m.validation_fault = cases[i].fault;
        m.expected_validation_fault_hits = cases[i].hits;
        expect_validation(0, true);
        single_survey();
        expect_s3(0, "S3 DIRTY   01/32");
    }
}

static void change_recording_between_scans(unsigned index)
{
    if (index == 1) *at(COMMIT) = 0xa7;
    if (index == 3) *at(COMMIT) = 0xa5;
}

static void test_recording_rescan(void)
{
    static const uint8_t keys[] = {APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_EXIT};
    reset(keys, COUNT(keys), 3);
    recording(14552500u);
    m.on_key = change_recording_between_scans;
    for (unsigned i = 0; i < 3; ++i) expect_validation(i, true);
    app_api_t a = full_api();
    run(&a, COUNT(keys) - 2, COUNT(keys), COUNT(keys));
    expect_s3(0, "S3 REC     01/32");
    expect_s3(1, "S3 DIRTY   01/32");
    expect_s3(2, "S3 REC     01/32");
    expect_full_validation(0, false);
    expect_full_validation(2, false);
}
#endif

static void change_flash_between_scans(unsigned index)
{
    if (index == 4) slot_data(1)[SLOT_BYTES - 1] = 0;
    if (index == 7) {
        slot_data(1)[SLOT_BYTES - 1] = 0xff;
        header(3, 1, 1, 1);
    }
}

static void test_menu_edges_and_exit(void)
{
    static const uint8_t keys[] = {APP_KEY_MENU, APP_KEY_MENU, APP_KEY_MENU, APP_KEY_INVALID,
                                   APP_KEY_MENU, APP_KEY_MENU, APP_KEY_F, APP_KEY_MENU,
                                   APP_KEY_MENU, APP_KEY_PTT, APP_KEY_EXIT};
    reset(keys, COUNT(keys), 3); /* MENU held on entry must not cause a second scan. */
    m.on_key = change_flash_between_scans;
    app_api_t a = full_api();
    run(&a, COUNT(keys) - 2, COUNT(keys), COUNT(keys));
    assert(m.surveys[0].keys_at_start == 1 && m.surveys[0].polls_at_start == 0);
    assert(m.surveys[1].keys_at_start == 5 && m.surveys[1].polls_at_start == 3);
    assert(m.surveys[2].keys_at_start == 8 && m.surveys[2].polls_at_start == 6);
    expect_rows(0, "S1 BLANK   00/32", "S2 BLANK   00/32", "S3 BLANK   00/32", "S4 BLANK   00/32");
    expect_rows(1, "S1 DIRTY   01/32", "S2 BLANK   00/32", "S3 BLANK   00/32", "S4 BLANK   00/32");
    expect_rows(2, "S1 BLANK   00/32", "S2 BLANK   00/32", "S3 FW-HDR  01/32", "S4 BLANK   00/32");
}

static void test_timeout(void)
{
    const struct { uint32_t start, step; unsigned polls; } cases[] = {
        {1234, 1000, 60},                 /* Clock reaches the deadline before the poll cap. */
        {UINT32_MAX - 100u, 1000, 60},    /* Same elapsed interval across wrap. */
        {UINT32_MAX - 100u, 0, POLL_LIMIT}, /* Frozen clock must still terminate. */
    };
    for (size_t i = 0; i < COUNT(cases); ++i) {
        reset(NULL, 0, 1);
        m.now = cases[i].start;
        m.tick_step = cases[i].step;
        unsigned polls = cases[i].polls;
        app_api_t a = full_api();
        run(&a, polls, polls + 1, polls + (polls == POLL_LIMIT ? 1u : 2u));
        assert(m.now == cases[i].start + polls * cases[i].step);
        expect_rows(0, "S1 BLANK   00/32", "S2 BLANK   00/32", "S3 BLANK   00/32", "S4 BLANK   00/32");
    }
}

int main(void)
{
    test_entry_and_api();
    test_classifications();
    test_sector_counts();
    test_header_validation();
    test_incomplete_reads();
    test_menu_edges_and_exit();
    test_timeout();
#ifdef STAGE_T4A
    test_recording_and_frequency();
    test_recording_fallbacks();
    test_recording_gate();
    test_optional_stack();
    test_validation_read_faults();
    test_recording_rescan();
    puts("test_diagnostic_slots: T4A recording validation, fallbacks, read faults, optional stack and rescans OK");
#endif
    puts("test_diagnostic_slots: API, full surveys, classifications, read faults, UI, keys and timeout OK");
    return 0;
}
