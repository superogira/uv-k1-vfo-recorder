/* Standalone RAM NOR fixture. From the project root:
 * cc -O2 -std=c11 -Wall -Wextra -Werror -DHOST_TEST -Isrc \
 *    -I<host-sdk> tests/test_recorder_page.c src/recorder_page.c -o test_page
 * Generate <host-sdk>/app_api.h with tests/host_sdk.py (see Makefile). */
#include "recorder_page.h"
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Deliberately independent of the source whitelist and store macros. */
#define S4 0x0a0000u
#define END 0x0c0000u
#define FMP3 0x100000u
#define FMP3_END 0x102000u
#define CS 8u
#define DR 0x4000380cu
#define ASSERT 0x50000028u
#define RELEASE 0x50000018u

static uint8_t flash[END - S4], markers[FMP3_END - FMP3], bytes[260], data[256];
static unsigned n, frames, transfers, pp, wrens, polls, read_count, mask, busy;
static unsigned last_read_len, last_pp_len, pp_cost, read_cost, poll_cost, clock_calls, sr_reads;
static unsigned fault_frame, fault_after, applied, miss_each, misses;
static uint32_t last_read_addr, last_pp_addr, tick, pp_edge, selected_at, selected_time;
static uint32_t last_poll_time, pause_after_pp, override_reg, override_value;
static uint8_t sr1, sr2, cr, post_sr1, post_sr2, post_cr, id[3], next_rx;
static bool selected, rx, wel, refuse_wel, retain_wel, stuck_busy, quick, frozen;
static bool freeze_on_pp, freeze_on_fault, corrupt_tail, backward_clock;

enum fault { NONE, TX_STALL, RX_STALL, SPI_ERROR, NOT_IDLE, CS_ASSERT_IDR,
             CS_ASSERT_ODR, CS_RELEASE_IDR, CS_RELEASE_ODR };
static enum fault fault;
static bool bad_level;

static uint8_t *at(uint32_t addr, unsigned len)
{
    assert(len && len <= 256u);
    if (addr - S4 <= sizeof flash - len) return flash + (addr - S4);
    assert(addr - FMP3 <= sizeof markers - len);
    return markers + (addr - FMP3);
}

static unsigned capacity(uint32_t addr)
{
    if (addr & 255u) return 0;
    if (addr == 0xa1000u) return 64;
    if (addr == 0xa1100u) return 1;
    for (unsigned i = 0; i < 7; ++i) {
        if (addr == 0xa1200u + i * 512u) return 16;
        if (addr == 0xa1300u + i * 512u) return 64;
        const uint32_t off = addr - (0xa2000u + i * 16384u);
        if (off == 0x3f00u) return 1;
        if (off < 15872u) return 256;
        if (off == 15872u) return 128;
    }
    return 0;
}

static bool allowed(uint32_t addr, unsigned len)
{
    const unsigned cap = capacity(addr);
    return cap >= 128u ? len && len <= cap : len && len == cap;
}

static uint32_t address(void)
{
    assert(n >= 4);
    return (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
}

uint32_t recorder_page_host_read32(uint32_t addr)
{
    assert(mask);
    if (addr == override_reg) return override_value;
    switch (addr) {
    case 0x40021034: case 0x40021038: case 0x40020044: case 0x40020058: return 1;
    case 0x4002103c: return 1u << 14;
    case 0x50000000: return 0x6a;
    case 0x50000020: return 0x998;
    case 0x50000010:
        return (fault == CS_ASSERT_IDR && bad_level) ? CS :
               (selected || (fault == CS_RELEASE_IDR && bad_level)) ? 0 : CS;
    case 0x50000014:
        return (fault == CS_ASSERT_ODR && bad_level) ? CS :
               (selected || (fault == CS_RELEASE_ODR && bad_level)) ? 0 : CS;
    case 0x40003800: return 0x347;
    case 0x40003808:
        ++sr_reads;
        if (selected && frames == fault_frame && n >= fault_after) {
            if (freeze_on_fault) frozen = true;
            if (fault == TX_STALL && !rx) return 0;
            if (fault == RX_STALL && rx) return 0x82;
            if (fault == SPI_ERROR) return 0x40;
            if (fault == NOT_IDLE && !rx) return 0x82;
        }
        if (selected && misses) { --misses; return 0x82; }
        return 2u | (rx ? 1u : 0u);
    case DR: assert(selected && rx); rx = false; return next_rx;
    case 0x50000004: case 0x40003804: case 0x4000381c: case 0x40020000:
    case 0x40020048: case 0x4002005c: case 0xe000e200: return 0;
    default: assert(!"unexpected register read"); return 0;
    }
}

void recorder_page_host_write32(uint32_t addr, uint32_t value)
{
    assert(mask && value == CS);
    if (addr == ASSERT) {
        assert(!selected && !rx);
        selected = true;
        n = 0;
        ++frames;
        selected_at = tick;
        bad_level = frames == fault_frame && (fault == CS_ASSERT_IDR || fault == CS_ASSERT_ODR);
        return;
    }
    assert(addr == RELEASE && selected);
    selected = false;
    rx = false;
    selected_time = tick - selected_at;
    bad_level = frames == fault_frame && (fault == CS_RELEASE_IDR || fault == CS_RELEASE_ODR);
    if (!n) return; /* CS or opcode edge failed. */
    switch (bytes[0]) {
    case 0x03:
        assert(!busy && !wel);
        if (n > 4) {
            ++read_count;
            last_read_addr = address();
            last_read_len = n - 4;
        }
        break;
    case 0x05: case 0x35: case 0x15: assert(n <= 2); break;
    case 0x9f: assert(n <= 4); break;
    case 0x06:
        assert(n == 1 && !wel && !busy);
        ++wrens;
        wel = !refuse_wel;
        break;
    case 0x02: {
        assert(wel && !busy && n <= sizeof bytes);
        if (n <= 4) break;
        last_pp_addr = address();
        last_pp_len = n - 4;
        const bool interrupted = frames == fault_frame && fault != NONE;
        assert(allowed(last_pp_addr, last_pp_len) || interrupted);
        if (capacity(last_pp_addr) == 1) assert(bytes[4] == 0xa5);
        assert(last_read_addr == last_pp_addr && last_read_len == 256);
        uint8_t *dst = at(last_pp_addr, 256);
        for (unsigned i = 0; i < 256; ++i) assert(dst[i] == 0xff);
        for (unsigned i = 0; i < last_pp_len && i < applied; ++i) dst[i] &= bytes[i + 4];
        if (corrupt_tail) dst[255] &= 0xfe;
        ++pp;
        wel = retain_wel;
        busy = quick ? 0 : 3;
        pp_edge = tick;
        frozen |= freeze_on_pp;
        break;
    }
    default: assert(!"forbidden NOR command");
    }
}

void recorder_page_host_write8(uint32_t addr, uint8_t value)
{
    assert(addr == DR && mask && selected && !rx && n < sizeof bytes);
    assert(!bad_level);
    ++transfers;
    bytes[n++] = value;
    const unsigned cost = bytes[0] == 0x02 ? pp_cost : bytes[0] == 0x03 ? read_cost :
                          pp && bytes[0] == 0x05 ? poll_cost : 16;
    if (!frozen) tick += cost;
    rx = true;
    misses = miss_each;
    next_rx = 0xff;
    if (n == 1) return;
    switch (bytes[0]) {
    case 0x05:
        assert(n == 2 && value == 0xff);
        next_rx = (busy ? 1u : 0u) | (wel ? 2u : 0u) | (pp ? post_sr1 : sr1);
        if (pp) { ++polls; last_poll_time = tick - pp_edge; }
        if (busy && !stuck_busy) --busy;
        break;
    case 0x35: assert(n == 2 && value == 0xff); next_rx = pp ? post_sr2 : sr2; break;
    case 0x15: assert(n == 2 && value == 0xff); next_rx = pp ? post_cr : cr; break;
    case 0x9f: assert(n <= 4 && value == 0xff); next_rx = id[n - 2]; break;
    case 0x03:
        if (n > 4) { assert(value == 0xff); next_rx = *at(address() + n - 5, 1); }
        break;
    }
}

uint32_t recorder_page_host_irq_save(void)
{
    const unsigned old = mask;
    mask = 1;
    return old;
}

void recorder_page_host_irq_restore(uint32_t pm)
{
    assert(mask && !selected);
    mask = pm;
    if (pp && pause_after_pp) {
        tick += pause_after_pp;
        pause_after_pp = 0;
    }
}

static uint32_t clock_now(void)
{
    ++clock_calls;
    if (!frozen && !mask) tick += backward_clock ? UINT32_MAX : 48u;
    return tick;
}

static recorder_page_t reset(void)
{
    memset(flash, 255, sizeof flash);
    memset(markers, 255, sizeof markers);
    n = frames = transfers = pp = wrens = polls = read_count = mask = busy = 0;
    tick = pp_edge = selected_at = selected_time = last_poll_time = pause_after_pp = 0;
    last_read_len = last_pp_len = last_read_addr = last_pp_addr = 0;
    clock_calls = sr_reads = fault_frame = fault_after = miss_each = misses = 0;
    override_reg = override_value = 0;
    pp_cost = read_cost = poll_cost = 16;
    applied = 256;
    sr1 = sr2 = cr = post_sr1 = post_sr2 = post_cr = 0;
    id[0] = 0x85; id[1] = 0x20; id[2] = 0x15;
    selected = rx = wel = refuse_wel = retain_wel = stuck_busy = quick = frozen = false;
    freeze_on_pp = freeze_on_fault = corrupt_tail = bad_level = backward_clock = false;
    fault = NONE;
    return (recorder_page_t){0};
}

static recorder_page_t ready(void)
{
    recorder_page_t p = reset();
    assert(recorder_page_probe(&p, clock_now) == REC_PAGE_OK);
    assert(frames == 4 && !mask && !selected);
    return p;
}

static void terminal(recorder_page_t *p, recorder_page_result_t result)
{
    const unsigned f = frames, c = clock_calls, s = sr_reads;
    uint8_t out;
    assert(result < 0 && !selected && !mask);
    assert(recorder_page_probe(p, clock_now) == result);
    assert(recorder_page_read(p, S4, &out, 1) == result);
    assert(recorder_page_program(p, 0xa2000, data, 256) == result);
    assert(frames == f && clock_calls == c && sr_reads == s);
}

static void read_ranges(void)
{
    recorder_page_t p = reset();
    uint8_t out[256];
    assert(recorder_page_read(&p, S4, out, sizeof out) == REC_PAGE_GUARD);
    assert(recorder_page_program(&p, 0xa2000, data, sizeof data) == REC_PAGE_GUARD);
    assert(recorder_page_probe(&p, NULL) == REC_PAGE_GUARD && !frames);
    assert(recorder_page_probe(&p, clock_now) == REC_PAGE_OK);
    assert(recorder_page_probe(NULL, clock_now) == REC_PAGE_GUARD);
    assert(recorder_page_read(NULL, S4, out, 1) == REC_PAGE_GUARD);
    assert(recorder_page_program(NULL, 0xa2000, data, 1) == REC_PAGE_GUARD);
    for (uint32_t a = S4; a < END; a += 256) {
        memcpy(at(a, 256), data, 256);
        assert(recorder_page_read(&p, a, out, 256) == REC_PAGE_OK);
        assert(!memcmp(data, out, 256));
    }
    for (uint32_t a = FMP3; a < FMP3_END; a += 256) {
        memcpy(at(a, 256), data, 256);
        assert(recorder_page_read(&p, a, out, 256) == REC_PAGE_OK);
        assert(!memcmp(data, out, 256));
    }
    assert(recorder_page_read(&p, FMP3 + 0xfff, out, 2) == REC_PAGE_OK);
    assert(out[0] == data[255] && out[1] == data[0]);
    assert(recorder_page_read(&p, END - 1, out, 1) == REC_PAGE_OK && out[0] == data[255]);
    assert(recorder_page_read(&p, FMP3_END - 1, out, 1) == REC_PAGE_OK && out[0] == data[255]);
    const unsigned f = frames;
    const uint32_t outside[] = {0, S4 - 1, END - 1, END, FMP3 - 1, FMP3_END - 1,
                               FMP3_END, 0x80000, 0x10a0000, UINT32_MAX};
    for (unsigned i = 0; i < sizeof outside / sizeof outside[0]; ++i)
        assert(recorder_page_read(&p, outside[i], out, 2) == REC_PAGE_GUARD);
    assert(recorder_page_read(&p, S4, out, 0) == REC_PAGE_GUARD);
    assert(recorder_page_read(&p, S4, out, 257) == REC_PAGE_GUARD);
    assert(recorder_page_read(&p, S4, out, UINT32_MAX) == REC_PAGE_GUARD);
    assert(recorder_page_read(&p, S4, NULL, 1) == REC_PAGE_GUARD);
    assert(frames == f && !selected && !mask);
}

static void program_ranges(void)
{
    recorder_page_t p = ready();
    quick = true;
    for (uint32_t addr = S4 - 256; addr <= END; addr += 256) {
        for (unsigned len = 0; len <= 257; ++len) {
            if (!allowed(addr, len)) {
                const unsigned f = frames;
                assert(recorder_page_program(&p, addr, data, len) == REC_PAGE_GUARD);
                assert(frames == f);
                continue;
            }
            /* Independent blank media for each valid vector, not a NOR erase. */
            uint8_t *page = at(addr, 256);
            memset(page, 255, 256);
            const unsigned w = wrens, r = read_count;
            assert(recorder_page_program(&p, addr, data, len) == REC_PAGE_OK);
            assert(wrens == w + 1 && pp == wrens && last_pp_addr == addr && last_pp_len == len);
            assert(read_count == r + 2 && last_read_addr == addr && last_read_len == 256);
            assert(!memcmp(page, data, len));
            for (unsigned i = len; i < 256; ++i) assert(page[i] == 255);
        }
        const unsigned f = frames;
        assert(recorder_page_program(&p, addr + 1, data, 1) == REC_PAGE_GUARD);
        assert(recorder_page_program(&p, addr, NULL, 1) == REC_PAGE_GUARD);
        if (capacity(addr) == 1) {
            for (unsigned v = 0; v < 256; ++v) {
                const uint8_t wrong = (uint8_t)v;
                if (wrong != 0xa5)
                    assert(recorder_page_program(&p, addr, &wrong, 1) == REC_PAGE_GUARD);
            }
        }
        assert(frames == f);
    }
    const unsigned f = frames;
    for (uint32_t addr = FMP3; addr < FMP3_END; addr += 256)
        assert(recorder_page_program(&p, addr, data, 1) == REC_PAGE_GUARD);
    assert(recorder_page_program(&p, 0x81100, data, 256) == REC_PAGE_GUARD);
    assert(recorder_page_program(&p, 0x10a2000, data, 256) == REC_PAGE_GUARD);
    assert(recorder_page_program(&p, UINT32_MAX - 255u, data, 256) == REC_PAGE_GUARD);
    assert(recorder_page_program(&p, 0xa2000, data, UINT32_MAX) == REC_PAGE_GUARD);
    assert(frames == f && !selected && !mask);
}

static void guards_and_status(void)
{
    const uint32_t bad[][2] = {
        {0x40021034, 0}, {0x40021038, 0}, {0x4002103c, 0},
        {0x50000000, 0}, {0x50000004, 1}, {0x50000020, 0},
        {0x50000010, 0}, {0x50000014, 0},
        {0x40003800, 0}, {0x40003804, 1}, {0x4000381c, 0x400},
        {0x40003808, 3}, {0x40003808, 0x82}, {0x40003808, 0x42},
        {0x40020044, 0x4000}, {0x40020058, 2}, {0x40020048, 1}, {0x4002005c, 1},
        {0x40020000, 0x8000}, {0x40020000, 0x80000}, {0xe000e200, 1 << 11},
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        recorder_page_t p = reset();
        override_reg = bad[i][0]; override_value = bad[i][1];
        assert(recorder_page_probe(&p, clock_now) == REC_PAGE_BLOCKED && !frames);
        terminal(&p, REC_PAGE_BLOCKED);
    }
    recorder_page_t p = reset();
    mask = 1;
    assert(recorder_page_probe(&p, clock_now) == REC_PAGE_BLOCKED && !frames && mask == 1);
    mask = 0;
    terminal(&p, REC_PAGE_BLOCKED);
    for (unsigned i = 0; i < 3; ++i) {
        p = reset();
        id[i] ^= 1;
        assert(recorder_page_probe(&p, clock_now) == REC_PAGE_UNKNOWN && !wrens);
        terminal(&p, REC_PAGE_UNKNOWN);
    }
    uint8_t out;
    p = ready();
    id[1] = 0x65;
    assert(recorder_page_read(&p, S4, &out, 1) == REC_PAGE_UNKNOWN && !read_count);
    terminal(&p, REC_PAGE_UNKNOWN);
    p = ready();
    id[2] ^= 1;
    assert(recorder_page_program(&p, 0xa2000, data, 1) == REC_PAGE_UNKNOWN && !wrens);
    terminal(&p, REC_PAGE_UNKNOWN);
    p = ready();
    override_reg = 0x40020048; override_value = 1;
    assert(recorder_page_read(&p, S4, &out, 1) == REC_PAGE_BLOCKED && frames == 4);
    terminal(&p, REC_PAGE_BLOCKED);
    for (unsigned stage = 0; stage < 4; ++stage) {
        for (unsigned reg = 0; reg < 3; ++reg) {
            for (unsigned bit = 1; bit < 256; bit <<= 1) {
                p = stage ? ready() : reset();
                uint8_t *regs[] = {&sr1, &sr2, &cr};
                uint8_t *post[] = {&post_sr1, &post_sr2, &post_cr};
                if (stage == 3 && reg == 0 && bit == 1) continue; /* Legal WIP tested below. */
                *(stage == 3 ? post : regs)[reg] = (uint8_t)bit;
                const recorder_page_result_t expect =
                    (stage == 3 || (reg == 0 && bit <= 2) || (reg == 1 && bit == 128))
                    ? REC_PAGE_BLOCKED : REC_PAGE_GUARD;
                const recorder_page_result_t r = stage == 0 ? recorder_page_probe(&p, clock_now) :
                    stage == 1 ? recorder_page_read(&p, S4, &out, 1) :
                    recorder_page_program(&p, 0xa2000, data, 1);
                assert(r == expect && wrens == (stage == 3));
                terminal(&p, expect);
            }
        }
    }
    p = ready();
    refuse_wel = true;
    assert(recorder_page_program(&p, 0xa2000, data, 1) == REC_PAGE_BLOCKED && wrens == 1 && !pp);
    terminal(&p, REC_PAGE_BLOCKED);
    p = ready();
    retain_wel = true; /* SR1=3 while busy is allowed, SR1=2 after is not. */
    assert(recorder_page_program(&p, 0xa2000, data, 1) == REC_PAGE_BLOCKED && pp == 1 && polls == 4);
    terminal(&p, REC_PAGE_BLOCKED);
}

static void blank_and_verify(void)
{
    recorder_page_t p = ready();
    *at(0xa10ff, 1) = 0xfe;
    assert(recorder_page_program(&p, 0xa1000, data, 64) == REC_PAGE_MISMATCH);
    assert(last_read_len == 256 && !wrens);
    terminal(&p, REC_PAGE_MISMATCH);

    for (unsigned t = 0; t < 3; ++t) {
        p = ready();
        applied = t == 0 ? 0 : t == 1 ? 39 : 256;
        corrupt_tail = t == 2;
        assert(recorder_page_program(&p, 0xa2000, data, 64) == REC_PAGE_MISMATCH);
        assert(pp == 1 && read_count == 2 && last_read_len == 256);
        assert(*at(0xa10ff, 1) == 255 && *at(0xa2100, 1) == 255 && *at(0xa5f00, 1) == 255);
        assert(!memcmp(at(0xa2000, 64), data, t == 2 ? 64 : applied));
        assert(*at(0xa20ff, 1) == (t == 2 ? 254 : 255));
        terminal(&p, REC_PAGE_MISMATCH);
    }
    p = ready();
    assert(recorder_page_program(&p, 0xa2000, data, 32) == REC_PAGE_OK);
    assert(recorder_page_program(&p, 0xa2000, data, 32) == REC_PAGE_MISMATCH && wrens == 1);
    terminal(&p, REC_PAGE_MISMATCH);
}

static void frame_failures(void)
{
    uint8_t out[256];
    for (enum fault f = TX_STALL; f <= CS_RELEASE_ODR; ++f) {
        recorder_page_t p = ready();
        fault = f;
        fault_frame = frames + 5;
        fault_after = f == NOT_IDLE ? 260 : 7;
        const recorder_page_result_t r = recorder_page_read(&p, S4, out, sizeof out);
        assert(r == REC_PAGE_BLOCKED && !wrens && !selected && !mask);
        if (f == CS_ASSERT_IDR || f == CS_ASSERT_ODR) assert(n == 0);
        terminal(&p, r);
    }

    /* RX stall, with the clock frozen after the gap, proves the edge cap. */
    recorder_page_t p = ready();
    fault = RX_STALL; fault_frame = frames + 5; fault_after = 7; freeze_on_fault = true;
    const unsigned sr = sr_reads;
    assert(recorder_page_read(&p, S4, out, sizeof out) == REC_PAGE_BLOCKED);
    assert(n == 7 && sr_reads - sr < 100 && frozen);
    terminal(&p, REC_PAGE_BLOCKED);

    /* Each RX edge individually succeeds, but the independent aggregate
     * poll cap still ends the frame with an outstanding byte. */
    p = ready();
    miss_each = 8; read_cost = 0;
    assert(recorder_page_read(&p, S4, out, sizeof out) == REC_PAGE_BLOCKED);
    assert(n == 65 && selected_time == 0);
    terminal(&p, REC_PAGE_BLOCKED);

    p = ready();
    const unsigned c = clock_calls;
    frozen = true;
    assert(recorder_page_read(&p, S4, out, sizeof out) == REC_PAGE_GUARD);
    assert(frames == 4 && clock_calls - c == 65);
    terminal(&p, REC_PAGE_GUARD);
    p = ready();
    backward_clock = true;
    assert(recorder_page_read(&p, S4, out, sizeof out) == REC_PAGE_GUARD && frames == 4);
    terminal(&p, REC_PAGE_GUARD);

    /* WREN, WEL read, PP, WIP read, post-SR2/CR: never return ownership
     * after a failed frame there, even if the SPI peripheral is idle. */
    for (unsigned stage = 6; stage <= 11; ++stage) {
        p = ready();
        quick = true;
        fault = SPI_ERROR;
        fault_frame = frames + stage;
        fault_after = stage == 8 ? 41 : 1;
        assert(recorder_page_program(&p, 0xa2000, data, 256) == REC_PAGE_BLOCKED);
        assert(wrens == 1 && pp == (stage >= 8));
        if (stage == 8) {
            assert(last_pp_len == 37 && !memcmp(at(0xa2000, 37), data, 37));
            assert(*at(0xa2000 + 37, 1) == 255 && *at(0xa5f00, 1) == 255);
        }
        terminal(&p, REC_PAGE_BLOCKED);
    }
    p = ready();
    quick = true;
    fault = CS_RELEASE_IDR; fault_frame = frames + 8;
    assert(recorder_page_program(&p, 0xa2000, data, 256) == REC_PAGE_BLOCKED && pp == 1 && !polls);
    terminal(&p, REC_PAGE_BLOCKED);
}

static void deadlines(void)
{
    uint8_t out[256];
    recorder_page_t p = ready();
    /* Put both frame and WIP starts on the far side of wrap in different calls. */
    tick = UINT32_MAX - 800;
    assert(recorder_page_read(&p, S4, out, sizeof out) == REC_PAGE_OK && tick < 48000);
    tick = UINT32_MAX - 9390;
    assert(recorder_page_program(&p, 0xa2000, data, 256) == REC_PAGE_OK && pp == 1 && polls == 4);
    assert(pp_edge > tick);
    assert(!selected && !mask);

    p = ready();
    tick = UINT32_MAX - 1000;
    read_cost = 1000;
    assert(recorder_page_read(&p, S4, out, sizeof out) == REC_PAGE_GUARD);
    assert(flash[0] == 255 && n == 52 && selected_time <= 48000 + 8 * read_cost);
    terminal(&p, REC_PAGE_GUARD);
    p = ready();
    pp_cost = 1000;
    assert(recorder_page_program(&p, 0xa2000, data, 256) == REC_PAGE_BLOCKED);
    assert(pp == 1 && last_pp_len == 48 && !polls);
    terminal(&p, REC_PAGE_BLOCKED);

    /* Force real deadline (before fallback), iteration fallback (before
     * deadline), a stopped clock in polling, and expiry within the last
     * poll that actually reports ready. */
    for (unsigned t = 0; t < 5; ++t) {
        p = ready();
        tick = UINT32_MAX - 9000;
        stuck_busy = t < 2;
        if (t == 0) poll_cost = 200;
        if (t == 2) freeze_on_pp = true;
        if (t == 3) { quick = true; pause_after_pp = 239880; }
        if (t == 4) { quick = true; pause_after_pp = 240000; }
        assert(recorder_page_program(&p, 0xa2000, data, 256) == REC_PAGE_BLOCKED);
        assert(wrens == 1 && pp == 1 && read_count == 1);
        if (t == 0) assert(polls < 1024 && last_poll_time < 240000 + 2 * poll_cost &&
                           tick - pp_edge >= 240000);
        if (t == 1) assert(polls == 1024 && tick - pp_edge < 240000);
        if (t == 2 || t == 4) assert(!polls);
        if (t == 3) assert(polls == 1 && last_poll_time >= 240000);
        terminal(&p, REC_PAGE_BLOCKED);
    }
}

int main(void)
{
    for (unsigned i = 0; i < sizeof data; ++i) data[i] = (uint8_t)((i * 13u) & 0xfeu);
    data[0] = 0xa5;
    read_ranges();
    program_ranges();
    guards_and_status();
    blank_and_verify();
    frame_failures();
    deadlines();
    puts("test_recorder_page: exhaustive S4 whitelist, FMP3 read bounds, NOR faults and deadlines OK");
    return 0;
}
