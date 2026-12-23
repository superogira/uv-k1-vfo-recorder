/* Link the actual transport, preflight entry point and marker/slot reader:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -DHOST_TEST -Isrc \
 *    -Ibuild-test4/host-sdk tests/test_t5_probe.c src/t5_probe.c \
 *    src/diagnostic_preflight.c src/t5_record.c -o /tmp/test_t5_probe
 * The model permits only read commands, word CS writes and byte DR writes.
 * All changes to backing flash are test fixtures, not firmware operations. */
#include "t5_probe.h"
#include "t5_record.h"
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

void app_main(const app_api_t *a);

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
/* Independent hardware addresses and flash geometry. */
enum {
    SLOT = 0x80000, SLOT_END = 0xa0000, A = 0x100000, B = 0x101000,
    SECTOR = 4096, PAGE = 256, CHUNK = 32,
    PAGES = (SLOT_END - SLOT + 2 * SECTOR) / PAGE,
    FRAME_COUNT = PAGES * PAGE / CHUNK,
    SPI_CR1 = 0x40003800, SPI_CR2 = 0x40003804, SPI_SR = 0x40003808,
    SPI_DR = 0x4000380c, SPI_I2S = 0x4000381c,
    GPIO_MODE = 0x50000000, GPIO_TYPE = 0x50000004,
    GPIO_IDR = 0x50000010, GPIO_ODR = 0x50000014,
    GPIO_SET = 0x50000018, GPIO_AF = 0x50000020, GPIO_RESET = 0x50000028,
    RCC_IO = 0x40021034, RCC_AHB = 0x40021038, RCC_APB = 0x4002103c,
    DMA_ISR = 0x40020000, DMA_CCR4 = 0x40020044, DMA_N4 = 0x40020048,
    DMA_CCR5 = 0x40020058, DMA_N5 = 0x4002005c,
    CS = 8, RXNE = 1, TXE = 2, BSY = 0x80, FRAME_CYCLES = 48000
};
#define NVIC_PENDING UINT32_C(0xe000e200)
static const struct { uint32_t addr, value; } stock[] = {
    {RCC_IO, 1}, {RCC_AHB, 1}, {RCC_APB, 1u << 14},
    {GPIO_MODE, 0x6a}, {GPIO_TYPE, 0}, {GPIO_AF, 0x998},
    {GPIO_IDR, CS}, {GPIO_ODR, CS}, {SPI_CR1, 0x347}, {SPI_CR2, 0},
    {SPI_I2S, 0}, {SPI_SR, TXE}, {DMA_CCR4, 1}, {DMA_N4, 0},
    {DMA_CCR5, 1}, {DMA_N5, 0}, {DMA_ISR, 0}, {NVIC_PENDING, 0}
};
static uint8_t slot[SLOT_END - SLOT], markers[2 * SECTOR];
static jmp_buf blocked_return;

struct frame_plan { uint32_t addr; unsigned opcode, len, reads; };
struct read_plan { uint32_t addr; unsigned frames, complement; };
typedef enum {
    NONE, TX_TIMEOUT, TX_FROZEN_RECOVER, RX_STUCK, FINAL_BUSY, SR_ERROR,
    SLOW_CLOCK_RECOVER
} fault_t;
static struct {
    uint32_t reg[COUNT(stock)], cycle, cycle_step, last_high, selected_at;
    uint32_t now, tick_step, last_sr, race_reg, race_value;
    uint8_t id[3], sr[3], response;
    unsigned reads, frame_count, frames, read_count, resident_reads;
    unsigned cs_low, cs_high, dr_writes, dr_reads, reg_reads, cycle_calls;
    unsigned sr_reads, fault_sr_reads, fault_writes, fault_reads;
    unsigned saves, restores, primask, saved_pm, wire_tx, wire_rx;
    unsigned fault_frame, omit_read, omit_from, omit_len, omissions;
    unsigned keys, ticks, delays, exit_key, blocked_calls;
    unsigned backlights, status_clears, status_texts, status_blits, clears, blits;
    bool selected, pending, irq_active, is_app, expect_blocked, fatal_pending;
    bool active_fault, race, wait_forever;
    fault_t fault;
    uint32_t flip_addr;
    unsigned flip_hits;
    char rows[2][5][20], tiny_lines[2][2][32];
    struct frame_plan fp[FRAME_COUNT + 4];
    struct read_plan rp[2 * PAGES + 2];
} m;

static uint8_t *at(uint32_t addr)
{
    if (addr >= SLOT && addr < SLOT_END) return slot + addr - SLOT;
    assert(addr >= A && addr < B + SECTOR);
    return markers + addr - A;
}

static unsigned reg_index(uint32_t addr)
{
    for (unsigned i = 0; i < COUNT(stock); ++i)
        if (stock[i].addr == addr) return i;
    fprintf(stderr, "Unexpected register read: %08x\n", (unsigned)addr);
    assert(0);
    return 0;
}

static void set_reg(uint32_t addr, uint32_t value) { m.reg[reg_index(addr)] = value; }
static void transport_allowed(void)
{
    assert(!m.fatal_pending);
    if (m.is_app) assert(m.blits == 1 && m.clears == 1 && m.status_blits == 1);
}

/* This mock is deliberately strict even on error paths: no unselected DR
 * access, no other register writes, no command/address/payload discretion. */
uint32_t probe_read32(uint32_t addr)
{
    transport_allowed();
    assert(++m.reg_reads < 2000000u);
    if (addr == SPI_DR) {
        assert(m.selected && m.irq_active && m.primask == 1);
        assert(m.pending && (m.last_sr & RXNE));
        assert(m.wire_rx + 1 == m.wire_tx);
        m.pending = false;
        ++m.wire_rx;
        ++m.dr_reads;
        return 0xfeed0000u | m.response;
    }
    if (m.selected) {
        assert(addr == SPI_SR && m.irq_active && m.primask == 1);
        assert(++m.sr_reads <= 4097u);
        uint32_t sr = TXE | (m.pending ? RXNE : 0u);
        if (m.active_fault) {
            switch (m.fault) {
            case TX_TIMEOUT: sr = 0; break;
            case TX_FROZEN_RECOVER:
                if (m.sr_reads <= 2048) sr = 0;
                break;
            case RX_STUCK: sr = TXE | (m.pending ? BSY : 0u); break;
            case FINAL_BUSY:
                if (m.wire_rx == m.fp[m.frames].len +
                                 (m.fp[m.frames].opcode == 3 ? 4u : 1u)) sr = TXE | BSY;
                break;
            case SR_ERROR: sr = 0x40; break;
            case SLOW_CLOCK_RECOVER: break;
            case NONE: assert(0); break;
            }
        }
        return m.last_sr = sr;
    }
    return m.reg[reg_index(addr)];
}

void probe_write8(uint32_t addr, uint8_t value)
{
    transport_allowed();
    assert(addr == SPI_DR && m.selected && m.irq_active && m.primask == 1);
    assert(!m.pending && (m.last_sr & TXE) && m.wire_rx == m.wire_tx);
    const struct frame_plan *p = &m.fp[m.frames];
    unsigned i = m.wire_tx++;
    ++m.dr_writes;
    m.pending = true;
    m.response = 0xab; /* Responses to opcode and address are not data. */
    assert(i < p->len + (p->opcode == 3 ? 4u : 1u));
    if (i == 0) {
        assert(value == 0x03 || value == 0x05 || value == 0x9f || value == 0x35 || value == 0x15);
        assert(value == p->opcode);
    } else if (p->opcode == 3 && i < 4) {
        assert(value == (uint8_t)(p->addr >> (8 * (3 - i))));
    } else {
        assert(value == 0xff); /* Every read byte must use the dummy value FF. */
        switch (p->opcode) {
        case 0x03: {
            uint32_t addr_read = p->addr + i - 4;
            m.response = *at(addr_read);
            if (addr_read == m.flip_addr) { m.response ^= 1; ++m.flip_hits; }
            break;
        }
        case 0x05: m.response = m.sr[0]; break;
        case 0x9f: m.response = m.id[i - 1]; break;
        case 0x35: m.response = m.sr[1]; break;
        case 0x15: m.response = m.sr[2]; break;
        default: assert(0);
        }
    }
}

void probe_write32(uint32_t addr, uint32_t value)
{
    transport_allowed();
    assert(value == CS && m.irq_active && m.primask == 1 && m.saved_pm == 0);
    assert(m.frames < m.frame_count);
    const struct frame_plan *p = &m.fp[m.frames];
    if (addr == GPIO_RESET) {
        assert(!m.selected && !m.pending && m.resident_reads == p->reads);
        assert(m.reg[reg_index(GPIO_IDR)] & CS);
        assert(m.reg[reg_index(GPIO_ODR)] & CS);
        assert((uint32_t)(m.cycle - m.last_high) >= 48u);
        m.selected = true;
        ++m.cs_low;
        m.selected_at = m.cycle;
        m.wire_tx = m.wire_rx = m.sr_reads = m.last_sr = 0;
        m.active_fault = m.fault != NONE && m.frames == m.fault_frame;
    } else {
        assert(addr == GPIO_SET && m.selected);
        if (!m.active_fault) {
            assert(m.wire_tx == p->len + (p->opcode == 3 ? 4u : 1u));
            assert(m.wire_rx == m.wire_tx && !m.pending && m.last_sr == TXE);
            assert((uint32_t)(m.cycle - m.selected_at) < FRAME_CYCLES);
        } else {
            m.fault_sr_reads = m.sr_reads;
            m.fault_writes = m.wire_tx;
            m.fault_reads = m.wire_rx;
            if (m.last_sr != TXE) m.fatal_pending = m.is_app;
        }
        if (p->opcode == 0x05 && (m.sr[0] & 3u) && m.wire_rx == 2)
            m.fatal_pending = m.is_app;
        m.selected = false;
        m.last_high = m.cycle;
        ++m.cs_high;
        ++m.frames;
    }
}

uint32_t probe_irq_save(void)
{
    transport_allowed();
    assert(!m.selected && !m.irq_active && m.primask <= 1);
    ++m.saves;
    m.irq_active = true;
    m.saved_pm = m.primask;
    m.primask = 1;
    if (m.race) { set_reg(m.race_reg, m.race_value); m.race = false; }
    return m.saved_pm;
}

void probe_irq_restore(uint32_t pm)
{
    /* A fatal transaction must still deassert CS and restore the old PRIMASK. */
    assert(!m.selected && m.irq_active && m.primask == 1 && pm == m.saved_pm);
    m.irq_active = false;
    m.primask = pm;
    ++m.restores;
}

void probe_host_blocked(void)
{
    assert(m.is_app && m.expect_blocked && m.fatal_pending);
    assert(!m.selected && !m.irq_active && !m.primask && m.cs_high == m.cs_low);
    assert(m.blits == 1 && m.clears == 1 && m.keys == 1 && !m.ticks && !m.delays);
    assert(++m.blocked_calls == 1);
    longjmp(blocked_return, 1);
}

static uint32_t cycles(void)
{
    transport_allowed();
    assert(++m.cycle_calls < 2000000u);
    uint32_t step = m.cycle_step;
    if (m.selected && m.active_fault) {
        if (m.fault == TX_FROZEN_RECOVER) step = 0;
        if (m.fault == SLOW_CLOCK_RECOVER && m.sr_reads == 1) step = FRAME_CYCLES;
    }
    m.cycle += step;
    return m.cycle;
}

static void resident_allowed(void)
{
    assert(m.is_app && !m.selected && !m.irq_active && !m.primask && !m.fatal_pending);
}

static void storage_read(uint32_t addr, void *buf, uint32_t len)
{
    resident_allowed();
    assert(m.blits == 1 && m.status_blits == 1 && m.resident_reads < m.read_count);
    const struct read_plan *p = &m.rp[m.resident_reads];
    assert(m.frames == p->frames && addr == p->addr && len == PAGE);
    assert(buf && (uintptr_t)buf % 4u == 0);
    /* Fresh zero fill, except the complementary prefix on repeated markers. */
    for (unsigned i = 0; i < PAGE; ++i)
        assert(((uint8_t *)buf)[i] == (i < p->complement ? (uint8_t)~at(addr)[i] : 0));
    ++m.resident_reads;
    if (m.resident_reads == m.omit_read) {
        assert(m.omit_len && m.omit_from + m.omit_len <= PAGE);
        unsigned end = m.omit_from + m.omit_len;
        memcpy(buf, at(addr), m.omit_from);
        memcpy((uint8_t *)buf + end, at(addr) + end, PAGE - end);
        ++m.omissions;
    } else memcpy(buf, at(addr), PAGE);
}

static void backlight(void) { resident_allowed(); assert(++m.backlights == 1); }
static void status_clear(void)
{
    resident_allowed(); assert(m.backlights == 1 && ++m.status_clears == 1);
}
static void status_blit(void)
{
    resident_allowed(); assert(m.status_texts == 1 && ++m.status_blits == 1);
}
static void display_clear(void)
{
    resident_allowed();
    assert(m.status_blits == 1 && m.keys == 1 && m.blits == m.clears && m.clears < 2);
    if (m.clears == 1) assert(m.frames == m.frame_count && m.resident_reads == m.read_count);
    ++m.clears;
}
static void bold(const char *s, uint8_t x, uint8_t end, uint8_t row)
{
    resident_allowed();
    assert(m.clears && m.clears == m.blits + 1 && row < 5 && x == 0);
    assert((end == 0 || end == 127) && strlen(s) * 7u <= 128u);
    char *dest = m.rows[m.clears - 1][row];
    assert(!*dest && strlen(s) < sizeof m.rows[0][0]);
    strcpy(dest, s);
}
static void tiny(const char *s, uint8_t x, uint8_t y, bool bar, bool fill)
{
    resident_allowed();
    assert(fill && x == 2 && x + strlen(s) * 4u <= 128u);
    if (bar) {
        assert(y == 0 && m.status_clears == 1 && !m.status_blits && !m.clears);
        assert(!strcmp(s, "VFO T5 PRE   NO WRITE") && ++m.status_texts == 1);
    } else {
        assert(m.clears && m.clears == m.blits + 1);
        unsigned i;
        if (m.clears == 1) { assert(y == 28 || y == 40); i = y == 40; }
        else { assert(y == 41 || y == 49); i = y == 49; }
        char *dest = m.tiny_lines[m.clears - 1][i];
        assert(!*dest && strlen(s) < sizeof m.tiny_lines[0][0]);
        strcpy(dest, s);
    }
}
static void blit(void)
{
    resident_allowed(); assert(m.clears == m.blits + 1 && m.blits < 2);
    if (!m.blits) {
        assert(!m.reg_reads && !m.resident_reads && !m.cs_low);
        assert(!strcmp(m.rows[0][0], "SPI READ TEST"));
        assert(!strcmp(m.rows[0][1], "NO WRITES"));
        assert(!m.rows[0][2][0] && !m.rows[0][3][0] && !m.rows[0][4][0]);
        assert(!strcmp(m.tiny_lines[0][0], "If stuck >10s: power off"));
        assert(!strcmp(m.tiny_lines[0][1], "Hold EXIT on power-on"));
    } else assert(!strcmp(m.tiny_lines[1][1], "EXIT:Main   NO WRITE"));
    ++m.blits;
}
static uint8_t key(void)
{
    resident_allowed(); assert(m.status_blits == 1 && ++m.keys <= 1501);
    if (m.keys > 1) assert(m.blits == 2);
    if (!m.wait_forever && m.keys == m.exit_key) return APP_KEY_EXIT;
    return APP_KEY_INVALID;
}
static uint32_t ticks(void)
{
    resident_allowed(); assert(m.blits == 2 && ++m.ticks <= 1501);
    return m.now;
}
static void delay(uint32_t ms)
{
    resident_allowed(); assert(m.blits == 2 && ms == 40 && ++m.delays <= 1500);
    m.now += m.tick_step;
}
static void forbidden_save(const uint8_t *p, uint8_t n) { (void)p; (void)n; assert(0); }
static void forbidden_write(uint8_t reg, uint16_t value) { (void)reg; (void)value; assert(0); }
static void forbidden_void(void) { assert(0); }

#define MIN_API_SIZE (offsetof(app_api_t, cycles_48mhz) + sizeof api.cycles_48mhz)
static const app_api_t api = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3, .api_size = MIN_API_SIZE,
    .backlight_on = backlight, .status_clear = status_clear, .blit_status = status_blit,
    .display_clear = display_clear, .print_bold = bold, .print_tiny = tiny, .blit_full = blit,
    .get_key = key, .delay_ms = delay, .ticks_ms = ticks,
    .cycles_48mhz = cycles, .sys_storage_read = storage_read,
    .cfg_save = forbidden_save, .bk_write = forbidden_write, .fm_commit = forbidden_void,
    /* Other unrelated callbacks are absent; invoking one also fails the test. */
};

static void reset(void)
{
    memset(&m, 0, sizeof m);
    memset(slot, 0xff, sizeof slot);
    memset(markers, 0xff, sizeof markers);
    for (unsigned i = 0; i < COUNT(stock); ++i) m.reg[i] = stock[i].value;
    m.id[0] = 0x85; m.id[1] = 0x20; m.id[2] = 0x15;
    m.cycle_step = 24;
    m.exit_key = 2;
    m.tick_step = 40;
}

static void expect_frame(unsigned opcode, uint32_t addr, unsigned len)
{
    assert(m.frame_count < COUNT(m.fp));
    m.fp[m.frame_count++] = (struct frame_plan){addr, opcode, len, m.read_count};
}
static void info_frames(unsigned n)
{
    static const unsigned ops[] = {0x05, 0x9f, 0x35, 0x15};
    assert(n <= COUNT(ops));
    for (unsigned i = 0; i < n; ++i) expect_frame(ops[i], 0, i == 1 ? 3 : 1);
}
static void plan_compare(uint32_t addr, unsigned len, unsigned frames)
{
    for (unsigned i = 0; i < frames; ++i) {
        unsigned n = len > CHUNK ? CHUNK : len;
        assert(n);
        expect_frame(3, addr, n);
        addr += n;
        len -= n;
    }
}
static void expect_read(uint32_t addr, unsigned complement)
{
    assert(m.read_count < COUNT(m.rp));
    m.rp[m.read_count++] = (struct read_plan){addr, m.frame_count, complement};
}
static void read_pages(uint32_t addr, unsigned pages)
{
    for (unsigned i = 0; i < pages; ++i) expect_read(addr + i * PAGE, 0);
}
static void marker_reads(uint32_t addr, bool nonempty, bool whole)
{
    expect_read(addr, 0);
    if (nonempty) expect_read(addr, 24);
    if (whole) read_pages(addr + PAGE, SECTOR / PAGE - 1);
}
static void compare_pages(uint32_t stop, unsigned last_frames)
{
    /* Compare A and B first, then every page in Slot3. Stop exactly at the
     * specified frame on error; no extra resident calls or raw reads allowed. */
    for (unsigned i = 0; i < PAGES; ++i) {
        uint32_t addr = i < 2 * SECTOR / PAGE ? A + i * PAGE : SLOT + i * PAGE - 2 * SECTOR;
        expect_read(addr, 0);
        plan_compare(addr, PAGE, addr == stop ? last_frames : PAGE / CHUNK);
        if (addr == stop) return;
    }
    assert(stop == 0);
}
static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (i * 8));
}
static void marker(uint32_t addr, uint32_t generation, uint8_t fw)
{
    uint8_t *p = at(addr);
    memcpy(p, "FMP3", 4);
    put32(p + 4, generation); put32(p + 8, 0x1d800); put32(p + 12, 0x89abcdef);
    p[16] = fw; p[17] = (uint8_t)~fw; p[18] = 3; p[19] = 0xfc;
    put32(p + 20, t5_crc32(p, 20));
}
static void assert_transport(void)
{
    assert(m.frames == m.frame_count && m.cs_high == m.cs_low && m.cs_low == m.frames);
    assert(!m.selected && !m.irq_active && m.saves == m.restores);
    assert(m.resident_reads == m.read_count);
    if (m.fault == NONE) assert(m.dr_reads == m.dr_writes && !m.pending);
}
static void run_app(void)
{
    m.is_app = true;
    if (setjmp(blocked_return) == 0) {
        app_main(&api);
        assert(!m.expect_blocked);
    } else assert(m.expect_blocked && m.blocked_calls == 1);
    assert_transport();
    assert(!m.primask);
    assert(m.backlights == 1 && m.status_clears == 1 && m.status_blits == 1);
    assert(m.status_texts == 1);
    if (!m.expect_blocked && m.exit_key != 1) assert(m.clears == 2 && m.blits == 2);
}
static void screen(const char *id, const char *sr, const char *row2, const char *row3,
                   const char *row4, const char *protection)
{
    const char *want[] = {id, sr, row2, row3, row4};
    assert(m.blits == 2 && !m.expect_blocked);
    for (unsigned i = 0; i < COUNT(want); ++i) {
        if (strcmp(m.rows[1][i], want[i])) {
            fprintf(stderr, "Row %u: got '%s', expected '%s'\n", i, m.rows[1][i], want[i]);
            assert(0);
        }
    }
    assert(!strcmp(m.tiny_lines[1][0], protection));
    assert(!strcmp(m.tiny_lines[1][1], "EXIT:Main   NO WRITE"));
}

static void test_api(void)
{
    reset();
    m.is_app = true;
    app_main(NULL);
#define REJECT(field, v) do { app_api_t a = api; a.field = (v); app_main(&a); } while (0)
    REJECT(abi_major, 0); REJECT(abi_major, APP_ABI_MAJOR + 1); REJECT(api_level, 2);
    REJECT(api_size, MIN_API_SIZE - 1); REJECT(display_clear, NULL); REJECT(status_clear, NULL);
    REJECT(print_bold, NULL); REJECT(print_tiny, NULL); REJECT(blit_full, NULL);
    REJECT(blit_status, NULL); REJECT(get_key, NULL); REJECT(delay_ms, NULL);
    REJECT(ticks_ms, NULL); REJECT(backlight_on, NULL); REJECT(sys_storage_read, NULL);
    REJECT(cycles_48mhz, NULL);
#undef REJECT
    assert(!m.backlights && !m.keys && !m.reg_reads && !m.cycle_calls);
    assert_transport();
    reset(); m.exit_key = 1; run_app();
    assert(m.keys == 1 && !m.ticks && !m.blits && !m.reg_reads && !m.cycle_calls);
}

static void test_info_and_guards(void)
{
    probe_info_t info;
    for (unsigned i = 0; i < 2; ++i) {
        reset(); m.id[1] = i ? 0x65 : 0x20;
        m.sr[0] = 0x9c; m.sr[1] = 0x32; m.sr[2] = 0x04;
        m.cycle = m.last_high = UINT32_MAX - 32; /* unsigned CS gap and frame wrap */
        info_frames(4);
        assert(t5_probe_info(&api, &info) == PROBE_OK && info.known && !info.guard);
        assert(!memcmp(info.id, m.id, 3) && !memcmp(info.sr, m.sr, 3));
        assert(m.saves == 4 && m.dr_writes == 10);
        assert_transport();
    }
    /* Independently corrupt each JEDEC component (including capacity). */
    for (unsigned i = 0; i < 3; ++i) {
        reset(); m.id[i] ^= 1; info_frames(2);
        assert(t5_probe_info(&api, &info) == PROBE_UNKNOWN && !info.known && !info.guard);
        assert(!memcmp(info.id, m.id, 3) && info.sr[0] == 0 && info.sr[1] == 0xff && info.sr[2] == 0xff);
        assert_transport();
    }
    /* Each guard predicate, not merely one representative per error code. */
    static const struct { uint32_t reg, val; uint8_t code; } bad[] = {
        {RCC_IO, 0, 1}, {RCC_AHB, 0, 1}, {RCC_APB, 0, 1},
        {GPIO_MODE, 0x69, 2}, {GPIO_TYPE, 1, 2}, {GPIO_AF, 0x999, 2},
        {GPIO_IDR, 0, 2}, {GPIO_ODR, 0, 2},
        {SPI_CR1, 0x346, 3}, {SPI_CR2, 1, 3}, {SPI_CR2, 0x80, 3}, {SPI_I2S, 0x400, 3},
        {SPI_SR, 0, 4}, {SPI_SR, TXE | RXNE, 4}, {SPI_SR, TXE | BSY, 4},
        {SPI_SR, TXE | 0x08, 4}, {SPI_SR, TXE | 0x10, 4}, {SPI_SR, TXE | 0x20, 4},
        {SPI_SR, TXE | 0x40, 4}, {SPI_SR, TXE | 0x200, 4}, {SPI_SR, TXE | 0x800, 4},
        {DMA_CCR4, 0x4000, 5}, {DMA_CCR5, 0x20, 5}, {DMA_CCR4, 2, 5},
        {DMA_CCR5, 4, 5}, {DMA_CCR4, 8, 5}, {DMA_N4, 1, 5}, {DMA_N5, 1, 5},
        {DMA_ISR, 0x8000, 5}, {DMA_ISR, 0x80000, 5}, {NVIC_PENDING, 1u << 11, 5}
    };
    for (unsigned i = 0; i < COUNT(bad); ++i) {
        reset(); set_reg(bad[i].reg, bad[i].val);
        memset(&info, 0, sizeof info);
        assert(t5_probe_info(&api, &info) == PROBE_GUARD && info.guard == bad[i].code && !info.known);
        for (unsigned j = 0; j < 3; ++j) assert(info.id[j] == 0xff && info.sr[j] == 0xff);
        assert(!m.saves && !m.cycle_calls && !m.dr_writes);
        assert_transport();
        /* The public compare also rechecks the guard before asserting CS. */
        assert(t5_probe_compare(&api, SLOT, slot, 1) == PROBE_GUARD);
        assert(m.saves == 1 && !m.primask);
        assert_transport();
    }
    reset(); set_reg(DMA_CCR4, 0); set_reg(DMA_N4, 100); set_reg(DMA_CCR5, 0); set_reg(DMA_N5, 7);
    info_frames(4); /* Disabled channels' stale transfer counts are harmless. */
    assert(t5_probe_info(&api, &info) == PROBE_OK); assert_transport();
    reset(); m.race = true; m.race_reg = SPI_SR; m.race_value = TXE | BSY;
    assert(t5_probe_info(&api, &info) == PROBE_GUARD && !info.guard);
    assert(m.saves == 1 && !m.primask); assert_transport();
    reset(); m.primask = 1;
    assert(t5_probe_info(&api, &info) == PROBE_GUARD && !info.guard);
    assert(m.saves == 1 && m.primask == 1); assert_transport();
    reset(); m.cycle_step = 0;
    assert(t5_probe_info(&api, &info) == PROBE_GUARD && !info.guard);
    assert(m.cycle_calls == 2049 && !m.saves); assert_transport();
}

static void test_compare_and_timeouts(void)
{
    reset();
    uint8_t expected[PAGE], original[PAGE];
    for (unsigned i = 0; i < PAGE; ++i) slot[i] = expected[i] = (uint8_t)(i * 37u + 13u);
    memcpy(original, expected, PAGE);
    plan_compare(SLOT, PAGE, 8);
    assert(t5_probe_compare(&api, SLOT, expected, PAGE) == PROBE_OK);
    assert(!memcmp(original, expected, PAGE) && m.dr_writes == 8 * (4 + CHUNK));
    assert_transport();
    /* Nonmultiple lengths, exact range endpoints, and A/B boundary crossing. */
    reset(); memset(expected, 0xff, sizeof expected);
    plan_compare(SLOT_END - 33, 33, 2); plan_compare(B - 5, 35, 2);
    plan_compare(B + SECTOR - 1, 1, 1); plan_compare(SLOT, 1, 1);
    assert(t5_probe_compare(&api, SLOT_END - 33, expected, 33) == PROBE_OK);
    assert(t5_probe_compare(&api, B - 5, expected, 35) == PROBE_OK);
    assert(t5_probe_compare(&api, B + SECTOR - 1, expected, 1) == PROBE_OK);
    assert(t5_probe_compare(&api, SLOT, expected, 1) == PROBE_OK); assert_transport();
    reset();
    static const struct { uint32_t addr; unsigned len; } invalid[] = {
        {SLOT - 1, 1}, {SLOT_END, 1}, {SLOT_END - 1, 2}, {A - 1, 2},
        {B + SECTOR, 1}, {B + SECTOR - 1, 2}, {0, 1}, {UINT32_MAX, 2},
        {SLOT, 0}, {SLOT, 257}, {SLOT, UINT32_MAX}
    };
    for (unsigned i = 0; i < COUNT(invalid); ++i)
        assert(t5_probe_compare(&api, invalid[i].addr, expected, invalid[i].len) == PROBE_GUARD);
    assert(t5_probe_compare(&api, SLOT, NULL, 1) == PROBE_GUARD);
    assert(!m.reg_reads && !m.saves && !m.cycle_calls); assert_transport();
    /* A mismatch in any frame (even its final byte) completes that frame,
     * releases CS/restores PRIMASK and stops before the next frame. */
    for (unsigned i = 0; i < PAGE; i += 31) {
        reset(); expected[i] = 0;
        plan_compare(SLOT, PAGE, i / CHUNK + 1);
        assert(t5_probe_compare(&api, SLOT, expected, PAGE) == PROBE_MISMATCH);
        assert(expected[i] == 0 && m.dr_writes == (i / CHUNK + 1) * (4 + CHUNK));
        expected[i] = 0xff; assert_transport();
    }
    static const struct { fault_t fault; probe_result_t result; unsigned tx, rx; } faults[] = {
        {TX_TIMEOUT, PROBE_BLOCKED, 0, 0}, {TX_FROZEN_RECOVER, PROBE_GUARD, 0, 0},
        {RX_STUCK, PROBE_BLOCKED, 1, 0}, {FINAL_BUSY, PROBE_BLOCKED, 36, 36},
        {SR_ERROR, PROBE_BLOCKED, 0, 0}, {SLOW_CLOCK_RECOVER, PROBE_GUARD, 0, 0}
    };
    for (unsigned i = 0; i < COUNT(faults); ++i) {
        reset(); m.fault = faults[i].fault;
        plan_compare(SLOT, PAGE, 1);
        assert(t5_probe_compare(&api, SLOT, expected, PAGE) == faults[i].result);
        assert(m.fault_writes == faults[i].tx && m.fault_reads == faults[i].rx);
        assert(m.saves == 1 && !m.primask && m.fault_sr_reads <= 4097);
        if (m.fault == TX_FROZEN_RECOVER) assert(m.fault_sr_reads == 2049);
        if (m.fault == TX_TIMEOUT) assert(m.fault_sr_reads == 4000);
        if (m.fault == SR_ERROR || m.fault == SLOW_CLOCK_RECOVER) assert(m.fault_sr_reads == 2);
        assert_transport();
    }
}

static void valid_a_plan(unsigned blank_pages)
{
    info_frames(4); marker_reads(A, true, true); marker_reads(B, false, true);
    read_pages(SLOT, blank_pages);
}
static void test_full_preflight(void)
{
    const unsigned slot_pages = (SLOT_END - SLOT) / PAGE;
    reset(); marker(A, 0, 2); valid_a_plan(slot_pages); compare_pages(0, 0);
    run_app();
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: SLOT 2", "S3: BLANK", "READ: MATCH", "PROTECTION: CLEAR");
    assert(m.frames == FRAME_COUNT + 4 && m.resident_reads == 2 * PAGES + 1);
    assert(m.dr_writes == FRAME_COUNT * (CHUNK + 4) + 10 && m.keys == 2 && m.ticks == 2);

    reset(); m.id[1] = 0x65; m.sr[0] = 0x1c; m.sr[1] = 0x80; m.sr[2] = 4;
    marker(A, UINT32_MAX, 2); marker(B, 0, 4);
    /* Nonuniform array contents exercise actual address/data comparison, not
     * just the very common erased FF response. Blank check stops immediately. */
    for (unsigned i = 0; i < sizeof slot; ++i) slot[i] = (uint8_t)(i ^ (i >> 8) ^ (i >> 16));
    info_frames(4); marker_reads(A, true, true); marker_reads(B, true, true);
    read_pages(SLOT, 1); compare_pages(0, 0); run_app();
    screen("ID: 85 65 15", "SR: 1C 80 04", "MARK: SLOT 4", "S3: NONBLANK", "READ: MATCH", "PROTECTION: CHECK");
    assert(m.frames == FRAME_COUNT + 4);

    /* OTP lock bits alone are not main-array protection; slot 0 renders M. */
    reset(); m.sr[1] = 0x38; m.sr[2] = 0x80; marker(A, 0, 0);
    valid_a_plan(slot_pages); compare_pages(0, 0); run_app();
    screen("ID: 85 20 15", "SR: 00 38 80", "MARK: SLOT M", "S3: BLANK", "READ: MATCH", "PROTECTION: CLEAR");

    /* A valid CRC is not enough if either FMP3 marker names candidate Slot3.
     * The comparisons still cover the full ranges and do not authorize writes. */
    reset(); marker(A, 0, 3); info_frames(4); marker_reads(A, true, false);
    read_pages(SLOT, slot_pages); compare_pages(0, 0); run_app();
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: BLOCKED", "S3: BLANK", "READ: MATCH", "PROTECTION: CLEAR");
    reset(); marker(A, 0, 2); marker(B, 1, 3); info_frames(4);
    marker_reads(A, true, true); marker_reads(B, true, false);
    read_pages(SLOT, slot_pages); compare_pages(0, 0); run_app();
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: BLOCKED", "S3: BLANK", "READ: MATCH", "PROTECTION: CLEAR");

    /* Independent protection bits (not merely an OR of several set bits). */
    static const uint8_t protect[][3] = {{0x80,0,0}, {0x04,0,0}, {0,1,0}, {0,2,0},
        {0,4,0}, {0,0x40,0}, {0,0x80,0}, {0,0,4}};
    for (unsigned i = 0; i < COUNT(protect); ++i) {
        reset(); memcpy(m.sr, protect[i], 3); marker(A, 0, 2); valid_a_plan(slot_pages);
        compare_pages(0, 0); run_app();
        char line[20]; snprintf(line, sizeof line, "SR: %02X %02X %02X", m.sr[0], m.sr[1], m.sr[2]);
        screen("ID: 85 20 15", line, "MARK: SLOT 2", "S3: BLANK", "READ: MATCH", "PROTECTION: CHECK");
    }
}

static void test_app_faults(void)
{
    const unsigned slot_pages = (SLOT_END - SLOT) / PAGE;
    reset(); m.id[0] = 0xef; info_frames(2); run_app();
    screen("ID: EF 20 15", "SR: 00 FF FF", "UNKNOWN FLASH", "", "NOT CHECKED", "");
    assert(!m.resident_reads);
    reset(); set_reg(GPIO_AF, 0); run_app();
    screen("ID: FF FF FF", "SR: FF FF FF", "SPI GUARD", "GUARD: 02", "NOT CHECKED", "");
    assert(!m.dr_writes && !m.resident_reads);
    reset(); m.cycle_step = 0; run_app();
    screen("ID: FF FF FF", "SR: FF FF FF", "SPI GUARD", "GUARD: 00", "NOT CHECKED", "");
    assert(!m.dr_writes && !m.resident_reads);
    reset(); m.fault = TX_FROZEN_RECOVER; info_frames(1); run_app();
    screen("ID: FF FF FF", "SR: FF FF FF", "SPI GUARD", "GUARD: 00", "NOT CHECKED", "");
    assert(!m.dr_writes && !m.resident_reads);

    for (unsigned status = 1; status <= 3; ++status) {
        reset(); m.sr[0] = (uint8_t)status; m.expect_blocked = true; info_frames(1);
        run_app(); assert(!m.resident_reads && m.dr_writes == 2);
    }
    reset(); m.fault = RX_STUCK; m.expect_blocked = true; info_frames(1); run_app();
    assert(!m.resident_reads && m.fault_writes == 1 && !m.fault_reads);

    reset(); marker(A, 0, 2); valid_a_plan(slot_pages); compare_pages(A, 1);
    m.fault = FINAL_BUSY; m.fault_frame = 4; m.expect_blocked = true; run_app();
    assert(m.fault_writes == 36 && m.fault_reads == 36);
    reset(); marker(A, 0, 2); valid_a_plan(slot_pages); compare_pages(A, 1);
    m.fault = TX_FROZEN_RECOVER; m.fault_frame = 4; run_app();
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: SLOT 2", "S3: BLANK", "READ: FAIL", "PROTECTION: CLEAR");

    /* Zero copies and partial copies of erased pages must not inherit bytes
     * from a preceding resident read and falsely pass the SPI comparison. */
    reset(); marker(A, 0, 2); valid_a_plan(slot_pages);
    m.omit_read = m.read_count + 1; m.omit_len = PAGE; compare_pages(A, 1); run_app();
    assert(m.omissions == 1);
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: SLOT 2", "S3: BLANK", "READ: FAIL", "PROTECTION: CLEAR");
    reset(); marker(A, 0, 2); valid_a_plan(slot_pages);
    m.omit_read = m.read_count + 2 * SECTOR / PAGE; m.omit_from = PAGE - 1; m.omit_len = 1;
    compare_pages(B + SECTOR - PAGE, 8); run_app(); assert(m.omissions == 1);
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: SLOT 2", "S3: BLANK", "READ: FAIL", "PROTECTION: CLEAR");
    reset(); marker(A, 0, 2); valid_a_plan(slot_pages);
    m.omit_read = m.read_count + PAGES; m.omit_from = PAGE - 1; m.omit_len = 1;
    compare_pages(SLOT_END - PAGE, 8); run_app(); assert(m.omissions == 1);
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: SLOT 2", "S3: BLANK", "READ: FAIL", "PROTECTION: CLEAR");
    /* A discrepancy on the raw path is equally fatal to the comparison,
     * even with a completely successful resident read. */
    reset(); marker(A, 0, 2); valid_a_plan(slot_pages);
    m.flip_addr = SLOT + 2 * CHUNK + 31; compare_pages(SLOT, 3); run_app();
    assert(m.flip_hits == 1);
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: SLOT 2", "S3: BLANK", "READ: FAIL", "PROTECTION: CLEAR");

    /* A failed validation read is not a proof of blankness/valid markers;
     * later fully copied comparisons are still run, not used to override it. */
    reset(); marker(A, 0, 2); info_frames(4); marker_reads(A, true, true);
    marker_reads(B, false, true); m.omit_read = m.read_count + 1; m.omit_len = PAGE;
    read_pages(SLOT, 1); compare_pages(0, 0); run_app(); assert(m.omissions == 1);
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: SLOT 2", "S3: NONBLANK", "READ: MATCH", "PROTECTION: CLEAR");
    reset(); marker(A, 0, 2); info_frames(4); marker_reads(A, true, false);
    m.omit_read = 2; m.omit_len = PAGE; read_pages(SLOT, slot_pages);
    compare_pages(0, 0); run_app(); assert(m.omissions == 1);
    screen("ID: 85 20 15", "SR: 00 00 00", "MARK: BLOCKED", "S3: BLANK", "READ: MATCH", "PROTECTION: CLEAR");
}

static void test_result_wait(void)
{
    /* Separate the 48MHz transport-clock failures from the UI's millisecond
     * deadline. A frozen millisecond clock must not trap the user forever. */
    for (unsigned i = 0; i < 3; ++i) {
        reset(); set_reg(RCC_IO, 0); m.wait_forever = true;
        m.now = i ? UINT32_MAX - 30 : 17; m.tick_step = i == 2 ? 0 : 1000;
        run_app();
        assert(m.delays == (i == 2 ? 1500u : 60u));
        assert(m.keys == m.delays + 1 && m.ticks == m.delays + (i == 2 ? 1u : 2u));
        assert(!m.resident_reads && !m.dr_writes);
    }
}

int main(void)
{
    test_api();
    test_info_and_guards();
    test_compare_and_timeouts();
    test_full_preflight();
    test_app_faults();
    test_result_wait();
    puts("test_t5_probe: strict read-only transport, guards, timeouts, fatal paths, whole-range comparisons and preflight screens OK");
    return 0;
}
