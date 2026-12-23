/* Native integration: real T5A entry, capture, SPI writer and t5_load.
 * The flash below exists only in RAM. Independent wire/geometry checks are
 * intentionally not derived from the implementation's program constants. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include "t5_record.h"
#include "adpcm.h"

void app_main(const app_api_t *api);

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define DACEN (1u << 29)
#define PA4_MASK (3u << 8)
#define NVIC_PENDING UINT32_C(0xe000e200)
enum {
    SLOT = 0x80000, END = 0xa0000, A = 0x100000, B = 0x101000,
    SECTOR = 4096, PAGE = 256, META = 0x81000, PAYLOAD = 0x81100,
    COMMIT = 0x81900, BYTES = 2048, SAMPLES = 4096, FREQ = 14552500,
    PERIOD = 6000, PROGRAMS = 10,
    SPI_CR1 = 0x40003800, SPI_CR2 = 0x40003804, SPI_SR = 0x40003808,
    SPI_DR = 0x4000380c, SPI_I2S = 0x4000381c,
    GPIO_MODE = 0x50000000, GPIO_TYPE = 0x50000004, GPIO_IDR = 0x50000010,
    GPIO_ODR = 0x50000014, GPIO_SET = 0x50000018, GPIO_AF = 0x50000020,
    GPIO_RESET = 0x50000028, RCC_IO = 0x40021034, RCC_AHB = 0x40021038,
    RCC_APB = 0x4002103c, RCC_APB2 = 0x40021040, DMA_ISR = 0x40020000,
    DMA_CCR1 = 0x40020008, DMA_CCR3 = 0x40020030,
    DMA_CCR4 = 0x40020044, DMA_N4 = 0x40020048,
    DMA_CCR5 = 0x40020058, DMA_N5 = 0x4002005c,
    TIM6 = 0x40001000, ADC_CR2 = 0x40012408, DAC_CR = 0x40007400,
    DAC_DHR = 0x40007408, CS = 8, RXNE = 1, TXE = 2, BSY = 0x80,
    READ = 0x03, RDSR1 = 0x05, WREN = 0x06, WRDI = 0x04, PP = 0x02,
    RDID = 0x9f, RDSR2 = 0x35, RDCR = 0x15
};
static const struct { uint32_t addr, value; } stock[] = {
    {RCC_IO, 1}, {RCC_AHB, 1}, {RCC_APB, 1u << 14}, {RCC_APB2, 1u << 9},
    {GPIO_MODE, 0x6a}, {GPIO_TYPE, 0}, {GPIO_AF, 0x998},
    {GPIO_IDR, CS}, {GPIO_ODR, CS}, {SPI_CR1, 0x347}, {SPI_CR2, 0},
    {SPI_I2S, 0}, {SPI_SR, TXE}, {DMA_CCR1, 0}, {DMA_CCR3, 0},
    {DMA_CCR4, 1}, {DMA_N4, 0}, {DMA_CCR5, 1}, {DMA_N5, 0},
    {DMA_ISR, 0}, {NVIC_PENDING, 0}, {TIM6, 0}, {ADC_CR2, 0x000e0001},
    {DAC_CR, 0}, {DAC_DHR, 837}
};
static uint8_t slot[END - SLOT], markers[2 * SECTOR];
static uint8_t original_slot[sizeof slot], original_markers[sizeof markers];
/* Before the first WREN, every byte must have been physically read through
 * SPI and through the resident API. No cached/preflight-only authorization. */
static uint8_t raw_seen[sizeof slot + sizeof markers];
static uint8_t resident_seen[sizeof raw_seen];
static uint8_t expected_clip[BYTES], expected_meta[64];
static const uint16_t steps[] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
    73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
    449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
    2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
    7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
    24623,27086,29794,32767
};
static const int8_t indices[] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};
/* The jump target separates a fatal 'do not return to resident' path from a
 * simulated loss of power during an internal program operation. */
static jmp_buf stop;
enum outcome { RETURNED, BLOCKED, CUT };
enum fault { NONE, NO_WEL, WIP_STUCK, WEL_STUCK, PROGRAM_BAD, RAW_BAD,
             WIRE_STUCK, WIRE_LATE };
static struct {
    uint32_t reg[COUNT(stock)], initial[COUNT(stock)], capture_saved[COUNT(stock)];
    uint32_t clock, now, seen, selected_at, last_high, capture_anchor, stack, freq;
    uint32_t address, last_sr, omit_address, raw_bad_address;
    unsigned calls, reg_reads, cycle_calls, stack_checks, saves, restores, primask, old_pm;
    unsigned cs_low, cs_high, wire_tx, wire_rx, dr_writes, dr_reads;
    unsigned opcode, prog, wrens, wrdis, max_prog, max_wren, wip_polls, busy_left;
    unsigned fault_prog, cut_prog, cut_len, omissions, omit_hit, omit_n, omit_from, omit_len;
    unsigned reads, keys, polls, opens, closes, samples, capture_clocks, mode;
    unsigned id_reads, sr1_reads, sr2_reads, cr_reads, backlights, status_blits;
    unsigned screen_count, confirm_at, raw_marker_bytes;
    uint8_t id[3], protection[3], response, tx[PAGE], verified[PAGE], blank[PAGE], af;
    bool selected, irq, pending, wel, wel_seen, busy, ready_seen, expect_fatal;
    bool drawing, speaker, capturing, bad_sample, slow_sample, freeze_capture;
    bool loading, fault_hit, cut_seen, fatal_seen, settled, halt_on_wire, wrdi_pending;
    bool unsafe, fast_program, late_id, late_protect, late_read, sr2_idle;
    enum fault fault;
    const uint8_t *script;
    size_t script_len;
    char screens[32][160], status[32];
} m;

static unsigned lookup(uint32_t addr)
{
    for (unsigned i = 0; i < COUNT(stock); ++i)
        if (stock[i].addr == addr) return i;
    fprintf(stderr, "Unexpected MMIO 0x%08lx\n", (unsigned long)addr);
    assert(0);
    return 0;
}
static uint32_t reg(uint32_t addr) { return m.reg[lookup(addr)]; }
static void set_reg(uint32_t addr, uint32_t value) { m.reg[lookup(addr)] = value; }
static uint8_t *at(uint32_t addr)
{
    if (addr >= SLOT && addr < END) return slot + (addr - SLOT);
    assert(addr >= A && addr < B + SECTOR);
    return markers + (addr - A);
}
static size_t coverage(uint32_t addr)
{
    if (addr >= SLOT && addr < END) return addr - SLOT;
    assert(addr >= A && addr < B + SECTOR);
    return sizeof slot + addr - A;
}
static bool range_ok(uint32_t addr, unsigned len)
{
    return (addr >= SLOT && addr < END && len <= END - addr) ||
           (addr >= A && addr < B + SECTOR && len <= B + SECTOR - addr);
}
static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}
static void marker(uint32_t addr, uint32_t gen, uint8_t fw)
{
    uint8_t *p = at(addr);
    memcpy(p, "FMP3", 4);
    put32(p + 4, gen); put32(p + 8, 0x1d800); put32(p + 12, 0x89abcdef);
    p[16] = fw; p[17] = (uint8_t)~fw; p[18] = 3; p[19] = 0xfc;
    put32(p + 20, t5_crc32(p, 20));
}
static uint16_t adc_value(unsigned i)
{
    if (i == SAMPLES - 2) return 79;
    if (i == SAMPLES - 1) return 3941;
    return (uint16_t)(128u + (i * 149u + (i >> 3) * 53u) % 3800u);
}
static void make_expected(void)
{
    adpcm_t enc;
    adpcm_init(&enc, steps, indices);
    for (unsigned i = 0; i < SAMPLES; ++i) {
        uint8_t code = adpcm_encode(&enc, adc_value(i));
        if (i & 1) expected_clip[i / 2] |= (uint8_t)(code << 4);
        else expected_clip[i / 2] = code;
    }
    memset(expected_meta, 0xff, sizeof expected_meta);
    memcpy(expected_meta, "VR51", 4);
    put32(expected_meta + 4, 1); put32(expected_meta + 8, SAMPLES);
    put32(expected_meta + 12, 8000); put32(expected_meta + 16, BYTES);
    put32(expected_meta + 20, FREQ); put32(expected_meta + 24, 3941 - 79);
    put32(expected_meta + 28, 0);
    put32(expected_meta + 32, t5_crc32(expected_clip, sizeof expected_clip));
    put32(expected_meta + 36, t5_crc32(expected_meta, 36));
}
static uint32_t program_addr(unsigned i)
{
    assert(i < PROGRAMS);
    return i < 8 ? PAYLOAD + PAGE * i : i == 8 ? META : COMMIT;
}
static unsigned program_len(unsigned i)
{
    assert(i < PROGRAMS);
    return i < 8 ? PAGE : i == 8 ? 64 : 1;
}
static const uint8_t *program_data(unsigned i)
{
    static const uint8_t commit = 0xa5;
    return i < 8 ? expected_clip + PAGE * i : i == 8 ? expected_meta : &commit;
}
static bool screen(const char *s)
{
    for (unsigned i = 0; i < m.screen_count; ++i)
        if (strstr(m.screens[i], s)) return true;
    return false;
}
static void check_confirmed(void)
{
    assert(m.confirm_at && m.keys == m.confirm_at);
    assert(m.samples == SAMPLES && m.opens == 1 && m.closes == 1);
    assert(!m.capturing && !m.speaker && m.af == APP_AF_MUTE);
    assert(screen("CHECKING SLOT 3\n") && screen("If stuck >10s: power off\n"));
    assert(screen("Hold EXIT on power-on\n"));
}
static void check_preflight(void)
{
    assert(m.id_reads >= 2 && m.sr1_reads >= 2 && m.sr2_reads >= 2 && m.cr_reads >= 2);
    for (unsigned i = 0; i < sizeof raw_seen; ++i)
        assert(raw_seen[i] && resident_seen[i]);
}
static void check_verification(void)
{
    if (m.prog)
        for (unsigned i = 0; i < PAGE; ++i) assert(m.verified[i]);
}
static void worker(void)
{
    assert(m.stack_checks == 1 && m.stack >= 3456u && !m.fatal_seen && !m.cut_seen);
}
static void resident(void)
{
    ++m.calls;
    assert(!m.selected && !m.irq && !m.primask && !m.busy && !m.wel);
    assert(!m.fatal_seen && !m.cut_seen && !m.unsafe);
}
static bool current_fault(enum fault f)
{
    return m.fault == f && m.prog == m.fault_prog;
}
static uint8_t status_byte(void)
{
    uint8_t sr = m.protection[0] | (m.wel ? 2u : 0u) | (m.busy ? 1u : 0u);
    if (m.busy) {
        ++m.wip_polls;
        assert(m.wip_polls <= 1024u + 3u * PROGRAMS);
        if (m.fault != WIP_STUCK || m.prog != m.fault_prog + 1) {
            if (--m.busy_left == 0) {
                m.busy = false;
                m.wel = m.fault == WEL_STUCK && m.prog == m.fault_prog + 1;
                if (m.wel) m.fault_hit = true;
            }
        } else m.fault_hit = true;
    } else if (m.wel) m.wel_seen = true;
    else if (!(sr & 3u)) { m.ready_seen = true; m.wrdi_pending = false; }
    return sr;
}

/* Strict wire model. Only byte DR writes, word DR reads, and word CS writes;
 * no erase, WRSR, bus reconfiguration or other undocumented opcodes. WRDI
 * is allowed only for cleanup after an explicitly injected fault. */
uint32_t probe_read32(uint32_t addr)
{
    worker();
    check_confirmed();
    assert(!m.unsafe && !m.capturing && ++m.reg_reads < 3000000u);
    if (addr == SPI_DR) {
        assert(m.selected && m.irq && m.primask == 1 && m.pending);
        assert(m.last_sr & RXNE);
        assert(m.wire_tx == m.wire_rx + 1);
        m.pending = false; ++m.wire_rx; ++m.dr_reads;
        return 0xfeed0000u | m.response;
    }
    if (m.selected) {
        assert(addr == SPI_SR && m.irq && m.primask == 1);
        if (m.halt_on_wire) return m.last_sr = BSY;
        return m.last_sr = TXE | (m.pending ? RXNE : 0);
    }
    return reg(addr);
}
void probe_write8(uint32_t addr, uint8_t value)
{
    worker();
    assert(addr == SPI_DR && m.selected && m.irq && m.primask == 1);
    assert(!m.pending && (m.last_sr & TXE) && m.wire_tx == m.wire_rx);
    const unsigned i = m.wire_tx++;
    ++m.dr_writes;
    m.pending = true; m.response = 0xab;
    if (i == 0) {
        m.opcode = value;
        assert(!m.busy || value == RDSR1);
        switch (value) {
        case RDSR1: case RDID: case RDSR2: case RDCR: case READ: break;
        case WREN:
            assert(m.wrens < m.max_wren && m.wrens == m.prog);
            assert(!m.wel && m.ready_seen && m.sr2_idle);
            if (!m.wrens) check_preflight();
            check_verification();
            for (unsigned j = 0; j < PAGE; ++j) assert(m.blank[j]);
            break;
        case WRDI:
            assert(m.fault_hit && !m.busy && m.wel && m.sr2_idle && m.wrens && !m.wrdis++);
            break;
        case PP:
            assert((m.prog < m.max_prog || current_fault(WIRE_STUCK)) && m.wrens == m.prog + 1);
            assert(m.wel && m.wel_seen && !m.busy);
            if (current_fault(WIRE_STUCK)) m.halt_on_wire = m.fault_hit = true;
            break;
        default: fprintf(stderr, "Forbidden SPI opcode %02x\n", value); assert(0);
        }
    } else if ((m.opcode == READ || m.opcode == PP) && i < 4) {
        m.address = (m.address << 8) | value;
        if (i == 3 && m.opcode == PP) assert(m.address == program_addr(m.prog));
    } else if (m.opcode == PP) {
        assert(i - 4 < program_len(m.prog));
        assert(value == program_data(m.prog)[i - 4]);
        m.tx[i - 4] = value;
        if (current_fault(WIRE_LATE) && i == 4 + 15) {
            m.clock += 48000u; m.fault_hit = true;
        }
    } else {
        assert(value == 0xff);
        switch (m.opcode) {
        case READ: {
            assert(i >= 4 && i - 4 < PAGE && range_ok(m.address, i - 3));
            const uint32_t a = m.address + i - 4;
            m.response = *at(a);
            if (!raw_seen[coverage(a)] && a >= A) ++m.raw_marker_bytes;
            if (a < END) assert(m.raw_marker_bytes == sizeof markers);
            raw_seen[coverage(a)] = 1;
            if (m.prog && a >= program_addr(m.prog - 1) &&
                a - program_addr(m.prog - 1) < PAGE) {
                assert(m.ready_seen && m.sr2_idle && !m.wel && !m.busy);
                m.verified[a - program_addr(m.prog - 1)] = 1;
            }
            if (m.id_reads >= 2 && m.prog < PROGRAMS && a >= program_addr(m.prog) &&
                a - program_addr(m.prog) < PAGE) {
                assert(m.ready_seen && m.sr2_idle && !m.wel && !m.busy);
                assert(m.response == 0xff);
                m.blank[a - program_addr(m.prog)] = 1;
            }
            if ((a == m.raw_bad_address && m.prog == m.fault_prog && m.fault == RAW_BAD) ||
                (m.late_read && m.id_reads >= 2 && a == PAYLOAD + PAGE - 1)) {
                m.response ^= 1; m.fault_hit = true;
            }
            break;
        }
        case RDSR1: assert(i == 1); m.response = status_byte(); break;
        case RDID:
            assert(i <= 3); m.response = m.id[i - 1];
            if (m.late_id && m.id_reads && i == 2) { m.response = 0x65; m.fault_hit = true; }
            break;
        case RDSR2:
            assert(i == 1); m.response = m.protection[1];
            if (m.late_protect && m.id_reads >= 2) { m.response = 4; m.fault_hit = true; }
            m.sr2_idle = m.response == 0 && !m.busy;
            break;
        case RDCR: assert(i == 1); m.response = m.protection[2]; break;
        default: assert(0);
        }
    }
}
void probe_write32(uint32_t addr, uint32_t value)
{
    worker();
    assert(value == CS && m.irq && m.primask == 1 && m.old_pm == 0);
    if (addr == GPIO_RESET) {
        assert(!m.selected && !m.pending && (reg(GPIO_IDR) & CS) && (reg(GPIO_ODR) & CS));
        assert(m.clock - m.last_high >= 48u);
        m.selected_at = m.clock;
        m.selected = true; ++m.cs_low;
        m.wire_tx = m.wire_rx = m.address = m.last_sr = m.opcode = 0;
        return;
    }
    assert(addr == GPIO_SET && m.selected);
    m.selected = false; ++m.cs_high;
    m.last_high = m.clock;
    if (m.halt_on_wire) {
        assert(m.opcode == PP && m.wire_tx == 1);
        return;
    }
    assert(!m.pending && m.wire_tx == m.wire_rx && m.last_sr == TXE);
    const bool partial = m.opcode == PP && current_fault(WIRE_LATE) && m.fault_hit;
    if (!partial) assert(m.clock - m.selected_at < 48000u);
    switch (m.opcode) {
    case RDSR1:
        assert(m.wire_tx == 2); ++m.sr1_reads;
        if (!m.wrens && (m.response & 3u)) m.unsafe = true;
        break;
    case RDID: assert(m.wire_tx == 4); ++m.id_reads; break;
    case RDSR2:
        assert(m.wire_tx == 2); ++m.sr2_reads;
        if (m.response & 0x80u) m.unsafe = true;
        break;
    case RDCR: assert(m.wire_tx == 2); ++m.cr_reads; break;
    case READ: assert(m.wire_tx > 4); break;
    case WREN:
        assert(m.wire_tx == 1);
        ++m.wrens; m.wel_seen = m.ready_seen = m.sr2_idle = false;
        memset(m.blank, 0, sizeof m.blank);
        if (current_fault(NO_WEL)) m.fault_hit = true;
        else m.wel = true;
        break;
    case WRDI:
        assert(m.wire_tx == 1 && !m.busy);
        m.wel = m.wel_seen = m.ready_seen = false;
        m.wrdi_pending = true;
        break;
    case PP: {
        const unsigned n = program_len(m.prog);
        assert(m.address % PAGE == 0);
        assert(m.wire_tx == (partial ? 16u : n) + 4);
        const bool cut = m.cut_prog == m.prog + 1;
        unsigned write_n = partial ? 16u : cut && m.cut_len < n ? m.cut_len : n;
        for (unsigned i = 0; i < n; ++i) assert(*at(m.address + i) == 0xff);
        for (unsigned i = 0; i < write_n; ++i) *at(m.address + i) &= m.tx[i];
        if (cut && write_n < n) *at(m.address + write_n) &= (uint8_t)(m.tx[write_n] | 0x40u);
        if (current_fault(PROGRAM_BAD)) {
            /* A silently ignored program bit: still legal NOR 1->0 only. */
            for (unsigned i = 0; i < n; ++i) {
                if (m.tx[i] != 0xff) { *at(m.address + i) |= (uint8_t)(~m.tx[i] & (uint8_t)(0u - (unsigned)~m.tx[i])); break; }
            }
            m.fault_hit = true;
        }
        ++m.prog;
        memset(m.verified, 0, sizeof m.verified);
        m.busy = !m.fast_program; m.busy_left = 3; m.wel = false;
        m.ready_seen = m.wel_seen = m.sr2_idle = false;
        if (cut) { m.cut_seen = true; longjmp(stop, CUT); }
        break;
    }
    default: assert(0);
    }
}
uint32_t probe_irq_save(void)
{
    worker();
    assert(!m.selected && !m.irq && m.primask <= 1);
    ++m.saves; m.irq = true;
    m.old_pm = m.primask; m.primask = 1;
    return m.old_pm;
}
void probe_irq_restore(uint32_t pm)
{
    assert(!m.selected && m.irq && m.primask == 1 && pm == m.old_pm);
    m.irq = false; m.primask = pm; ++m.restores;
}
void probe_host_blocked(void)
{
    assert(m.expect_fatal && !m.selected && !m.irq && !m.primask);
    assert(!m.fatal_seen);
    m.fatal_seen = true;
    longjmp(stop, BLOCKED);
}

/* T3's DAC capture bracket is modeled, not emulated via the flash bus. */
uint32_t host_read_reg(uint32_t addr)
{
    worker(); assert(!m.selected && !m.irq);
    if (addr == DAC_CR || addr == DAC_DHR) assert(reg(RCC_APB) & DACEN);
    return reg(addr);
}
void host_write_reg(uint32_t addr, uint32_t value)
{
    worker(); assert(!m.selected && !m.irq && !m.capturing);
    switch (addr) {
    case RCC_APB: assert(!((reg(addr) ^ value) & ~DACEN)); break;
    case GPIO_MODE: assert(!((reg(addr) ^ value) & ~PA4_MASK)); break;
    case DAC_CR: assert(value == 0 && (reg(RCC_APB) & DACEN)); break;
    case DAC_DHR: assert(value <= 4095 && (reg(RCC_APB) & DACEN)); break;
    default: assert(!"Capture register write outside whitelist");
    }
    set_reg(addr, value);
}
static void audio_path(bool on) { resident(); worker(); assert(!on); m.speaker = on; }
static void set_af(uint8_t af)
{
    resident(); worker();
    assert(!m.speaker && (af == APP_AF_MUTE || (af == APP_AF_FM && m.capturing)));
    m.af = af;
}
static void capture_open(void)
{
    resident(); worker();
    assert(!m.speaker && !m.capturing && (reg(RCC_APB) & DACEN) && reg(DAC_CR) == 0);
    assert(++m.opens == 1);
    memcpy(m.capture_saved, m.reg, sizeof m.reg);
    set_reg(GPIO_MODE, reg(GPIO_MODE) | PA4_MASK);
    set_reg(DAC_CR, 3); set_reg(DAC_DHR, 2048);
    m.capturing = true;
}
static uint16_t capture_sample(void)
{
    resident(); worker();
    assert(m.capturing && m.settled && !m.speaker && m.af == APP_AF_FM && m.samples < SAMPLES);
    const unsigned i = m.samples++;
    const uint32_t elapsed = m.seen - m.capture_anchor;
    assert(elapsed >= (i + 1) * PERIOD && elapsed <= (i + 1) * PERIOD + 3000u);
    if (m.slow_sample && i == 0) m.clock += PERIOD;
    if (m.bad_sample && i == 0) return 4096;
    return adc_value(i);
}
static void capture_close(void)
{
    resident(); worker();
    assert(m.capturing && !m.speaker && m.af == APP_AF_MUTE && ++m.closes == 1);
    m.capturing = false;
    memcpy(m.reg, m.capture_saved, sizeof m.reg);
}
static uint32_t cycles(void)
{
    worker(); assert(++m.cycle_calls < 3000000u);
    m.seen = m.clock;
    if (m.capturing) {
        if (!m.capture_clocks++) m.capture_anchor = m.seen;
        assert(m.capture_clocks < 100000u);
        if (!m.freeze_capture) m.clock += 500;
    } else m.clock += 24;
    return m.seen;
}
static void storage_read(uint32_t addr, void *buf, uint32_t len)
{
    resident();
    if (!m.loading) { worker(); check_confirmed(); }
    assert(!m.capturing && len == PAGE && addr % PAGE == 0 && range_ok(addr, len));
    assert((uintptr_t)buf % 4 == 0);
    ++m.reads;
    if (!m.loading) memset(resident_seen + coverage(addr), 1, PAGE);
    if (addr == m.omit_address && ++m.omit_hit == m.omit_n) {
        unsigned end = m.omit_from + m.omit_len;
        assert(end <= PAGE);
        memcpy(buf, at(addr), m.omit_from);
        memcpy((uint8_t *)buf + end, at(addr) + end, PAGE - end);
        ++m.omissions;
    } else memcpy(buf, at(addr), len);
}

static void append_text(const char *s)
{
    char *p = m.screens[m.screen_count];
    assert(m.drawing && m.screen_count < COUNT(m.screens));
    assert(strlen(p) + strlen(s) + 2 < sizeof m.screens[0]);
    strcat(p, s); strcat(p, "\n");
}
static void display_clear(void)
{
    resident(); assert(!m.drawing && m.screen_count < COUNT(m.screens)); m.drawing = true;
}
static void bold(const char *s, uint8_t x, uint8_t end, uint8_t row)
{
    resident(); assert(x <= 127 && end <= 127 && row < 5 && strlen(s) * 7u <= 128u);
    append_text(s);
}
static void tiny(const char *s, uint8_t x, uint8_t y, bool bar, bool fill)
{
    resident(); assert(x + strlen(s) * 4u <= 128 && y < 56 && fill);
    if (bar) { assert(!m.status[0] && strlen(s) < sizeof m.status); strcpy(m.status, s); }
    else append_text(s);
}
static void blit(void)
{
    resident(); assert(m.drawing); m.drawing = false; ++m.screen_count;
}
static void status_clear(void) { resident(); }
static void blit_status(void) { resident(); ++m.status_blits; }
static void backlight(void) { resident(); ++m.backlights; }
static uint32_t stack_free(void) { resident(); ++m.stack_checks; return m.stack; }
static void beam_get(app_beam_channel_t *ch)
{
    resident(); worker(); *ch = (app_beam_channel_t){.rx_frequency = FREQ + 1, .modulation = m.mode};
}
static uint32_t rx_freq(void) { resident(); worker(); return m.freq; }
static uint8_t key(void)
{
    resident(); worker(); assert(m.keys < 1510);
    unsigned i = m.keys++;
    return i < m.script_len ? m.script[i] : APP_KEY_EXIT;
}
static uint32_t ticks(void) { resident(); worker(); return m.now; }
static void delay(uint32_t ms)
{
    resident(); m.clock += ms * 48000u; m.now += ms;
    if (m.capturing) { assert(ms == 50); m.settled = true; }
    if (ms == 40) { assert(++m.polls <= 1500 && !m.capturing); }
}
static void forbidden_save(const uint8_t *p, uint8_t n) { (void)p; (void)n; assert(0); }
static void forbidden_write(uint8_t r, uint16_t v) { (void)r; (void)v; assert(0); }
static void forbidden(void) { assert(0); }
#define API_SIZE (offsetof(app_api_t, cycles_48mhz) + sizeof api.cycles_48mhz)
static const app_api_t api = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3, .api_size = API_SIZE,
    .display_clear = display_clear, .status_clear = status_clear, .print_bold = bold,
    .print_tiny = tiny, .blit_full = blit, .blit_status = blit_status,
    .backlight_on = backlight, .sys_stack_free_now = stack_free,
    .beam_get = beam_get, .rx_freq = rx_freq, .get_key = key, .delay_ms = delay,
    .ticks_ms = ticks, .audio_path = audio_path, .set_af = set_af,
    .af_capture_open = capture_open, .af_capture_sample = capture_sample,
    .af_capture_close = capture_close, .cycles_48mhz = cycles, .sys_storage_read = storage_read,
    .cfg_save = forbidden_save, .bk_write = forbidden_write, .fm_commit = forbidden,
    /* No TX, configuration, replay, or other unrelated services. */
};

#define N APP_KEY_INVALID
#define F APP_KEY_F
#define M APP_KEY_MENU
#define X APP_KEY_EXIT
/* Repeated MENU/F and a later fresh confirmation must never retry the save. */
static const uint8_t save_keys[] = {N, F, F, M, M, N, M, M, N, F, N, M, X};
static void reset(const uint8_t *keys, size_t len, unsigned confirm_at)
{
    memset(&m, 0, sizeof m);
    memset(slot, 0xff, sizeof slot);
    memset(markers, 0xff, sizeof markers);
    memset(raw_seen, 0, sizeof raw_seen);
    memset(resident_seen, 0, sizeof resident_seen);
    marker(A, 0, 0);
    for (unsigned i = 0; i < COUNT(stock); ++i) m.reg[i] = stock[i].value;
    m.stack = 3456; m.freq = FREQ;
    m.id[0] = 0x85; m.id[1] = 0x20; m.id[2] = 0x15;
    m.speaker = true; m.af = APP_AF_FM;
    m.clock = UINT32_MAX - 480000u; /* Wrap during capture setup. */
    m.last_high = m.clock - 48u;
    m.script = keys; m.script_len = len; m.confirm_at = confirm_at;
}
static void save_setup(unsigned programs, unsigned wrens)
{
    reset(save_keys, COUNT(save_keys), 7);
    m.max_prog = programs; m.max_wren = wrens;
}
static void untouched(void)
{
    assert(!memcmp(slot, original_slot, sizeof slot));
    assert(!memcmp(markers, original_markers, sizeof markers));
}
static void run(enum outcome want)
{
    memcpy(original_slot, slot, sizeof slot);
    memcpy(original_markers, markers, sizeof markers);
    memcpy(m.initial, m.reg, sizeof m.reg);
    m.expect_fatal = want == BLOCKED;
    const int outcome = setjmp(stop);
    if (!outcome) app_main(&api);
    assert(outcome == (int)want);
    assert(m.prog == m.max_prog && m.wrens == m.max_wren);
    assert(m.status_blits == 1 && m.backlights == 1 && !strcmp(m.status, "VFO T5A  SLOT 3"));
    assert(!m.capturing && m.opens == m.closes && !m.drawing);
    assert(!memcmp(m.reg, m.initial, sizeof m.reg));
    assert(!memcmp(markers, original_markers, sizeof markers));
    assert(m.cs_low == m.cs_high && !m.selected);
    if (want != CUT) {
        assert(m.saves == m.restores && !m.irq && !m.primask);
        assert(m.fatal_seen == (want == BLOCKED));
        if (want == RETURNED) {
            assert(!m.pending && !m.busy && !m.wel && !m.wrdi_pending && !m.unsafe);
            assert(m.dr_reads == m.dr_writes);
        }
    }
    /* Everything outside the precise programmed ranges is immutable even
     * after a partial attempt, a verify failure or a simulated power loss. */
    for (unsigned i = 0; i < sizeof slot; ++i) {
        const uint32_t addr = SLOT + i;
        bool allowed = false;
        for (unsigned j = 0; j < m.prog; ++j)
            if (addr >= program_addr(j) && addr - program_addr(j) < program_len(j)) allowed = true;
        if (!allowed) assert(slot[i] == original_slot[i]);
        else assert((slot[i] & original_slot[i]) == slot[i]);
    }
    if (!m.prog) untouched();
}
/* Boot with only the backing NOR bytes surviving. Nothing from the writer's
 * scratch, clip, API/IRQ/capture bookkeeping or verify buffers is reused. */
static void fresh_load(bool valid)
{
    memset(&m, 0, sizeof m);
    m.loading = true;
    _Alignas(4) uint8_t scratch[PAGE];
    uint8_t clip[BYTES];
    memset(scratch, 0x69, sizeof scratch); memset(clip, 0xcb, sizeof clip);
    t5_metadata_t meta = {0xdeadbeefu, 0x12345678u, 0x98765432u};
    assert(t5_load(&api, scratch, clip, &meta) == valid);
    if (valid) {
        assert(!memcmp(clip, expected_clip, sizeof clip));
        assert(meta.freq_10hz == FREQ && meta.pp == 3941 - 79);
        assert(meta.payload_crc32 == t5_crc32(clip, sizeof clip));
        assert(!memcmp(at(META), expected_meta, sizeof expected_meta));
        assert(*at(COMMIT) == 0xa5);
    } else assert(meta.freq_10hz == 0xdeadbeefu && meta.pp == 0x12345678u &&
                  meta.payload_crc32 == 0x98765432u);
    assert(!m.cs_low && !m.wrens && !m.opens);
}
static void success(void)
{
    save_setup(PROGRAMS, PROGRAMS);
    run(RETURNED);
    assert(screen("F: RECORD FM\n") && screen("RECORDING...\n") &&
           screen("MENU: SAVE TO S3\n") && screen("SAVE OK\n"));
    assert(!screen("SAVE FAILED\n") && !screen("SLOT 3 BLOCKED\n"));
    assert(m.samples == SAMPLES && m.opens == 1 && m.closes == 1 && !m.wrdis);
    assert(m.wip_polls >= 3 * PROGRAMS && m.ready_seen);
    check_verification();
    assert(m.keys == COUNT(save_keys));
    fresh_load(true);

    /* The latest firmware slot M can be in either marker sector, including
     * adjacent generations across uint32 wrap; config bank is independent. */
    for (unsigned i = 0; i < 2; ++i) {
        save_setup(PROGRAMS, PROGRAMS);
        m.fast_program = i == 1; /* WIP need not be observed on a fast PP. */
        marker(A, i ? 0 : UINT32_MAX, i ? 0 : 2);
        marker(B, i ? UINT32_MAX : 0, i ? 4 : 0);
        run(RETURNED); assert(screen("SAVE OK\n"));
        fresh_load(true);
    }
}
static void api_guards(void)
{
    save_setup(0,0);
    app_main(NULL);
#define BAD(field, value) do { app_api_t a = api; a.field = (value); app_main(&a); } while (0)
    BAD(abi_major, 0); BAD(abi_major, APP_ABI_MAJOR + 1); BAD(api_level, 2);
    BAD(api_size, API_SIZE - 1); BAD(display_clear, NULL); BAD(status_clear, NULL);
    BAD(print_bold, NULL); BAD(print_tiny, NULL); BAD(blit_full, NULL); BAD(blit_status, NULL);
    BAD(get_key, NULL); BAD(delay_ms, NULL); BAD(ticks_ms, NULL); BAD(backlight_on, NULL);
    BAD(sys_storage_read, NULL); BAD(cycles_48mhz, NULL); BAD(sys_stack_free_now, NULL);
    BAD(rx_freq, NULL); BAD(beam_get, NULL); BAD(audio_path, NULL); BAD(set_af, NULL);
    BAD(af_capture_open, NULL); BAD(af_capture_sample, NULL); BAD(af_capture_close, NULL);
#undef BAD
    assert(!m.calls && !m.reg_reads && !m.keys && !m.cycle_calls);
    save_setup(0,0); m.stack = 3455; run(RETURNED);
    assert(screen("LOW STACK\n") && !m.keys && !m.reads && !m.cs_low && !m.opens);
    for (unsigned i = 0; i < 3; ++i) {
        save_setup(0,0);
        if (!i) m.mode = 1;
        else m.freq = i == 1 ? 0 : 130000000u;
        run(RETURNED);
        assert(screen("FM REQUIRED\n") && !m.keys && !m.reads && !m.cs_low && !m.opens);
    }
}
static void cancel_and_capture(void)
{
    static const uint8_t canceled[][8] = {
        {X}, {F,F,F,X}, {N,M,M,N,X}, {N,F,M,M,X},
        {N,F,N,F,M,X}, {N,F,N,APP_KEY_PTT,M,X},
        {N,F,N,APP_KEY_SAVER,M,X}, {N,F,N,X}
    };
    for (unsigned i = 0; i < COUNT(canceled); ++i) {
        reset(canceled[i], COUNT(canceled[i]), 0);
        run(RETURNED);
        assert(!m.cs_low && !m.reads && !screen("CHECKING SLOT 3\n"));
        if (i < 3) assert(!m.opens);
        else assert(m.opens == 1 && m.samples == SAMPLES && screen("MENU: SAVE TO S3\n"));
    }
    /* Other key disarms; a new release and MENU can still consent. */
    static const uint8_t rearm[] = {N,F,N,APP_KEY_PTT,M,N,M,X};
    reset(rearm, COUNT(rearm), 7); m.max_prog = m.max_wren = PROGRAMS;
    run(RETURNED); assert(screen("SAVE OK\n")); fresh_load(true);

    static const uint8_t try_capture[] = {N,F,N,M,X};
    for (unsigned i = 0; i < 6; ++i) {
        reset(try_capture, COUNT(try_capture), 0);
        switch (i) {
        case 0: m.bad_sample = true; break;
        case 1: m.slow_sample = true; break;
        case 2: m.freeze_capture = true; break;
        case 3: set_reg(ADC_CR2, 0); break;
        case 4: set_reg(DMA_CCR1, 1); break;
        case 5: set_reg(RCC_APB, reg(RCC_APB) | DACEN); set_reg(DAC_CR, 1); break;
        }
        run(RETURNED);
        assert(screen("REC FAILED\n") && !screen("MENU: SAVE TO S3\n"));
        assert(!m.cs_low && !m.reads);
        assert(m.opens == (i < 3 ? 1u : 0u));
        assert(m.samples == (i < 2 ? 1u : 0u));
    }
}
static void rejected(void)
{
    run(RETURNED);
    assert(screen("SLOT 3 BLOCKED\n") && !screen("SAVE OK\n"));
    assert(!m.wrens && !m.prog && m.opens == 1);
}
static void authorization(void)
{
    /* Every part of the flash ID and every status/config register is strict:
     * HB only, exact zero, not even harmless OTP or drive-strength bits. */
    for (unsigned i = 0; i < 4; ++i) {
        save_setup(0,0);
        if (i == 3) m.id[1] = 0x65; else m.id[i] ^= 1;
        rejected(); assert(!m.reads);
    }
    static const uint8_t protect[][3] = {
        {0x04,0,0}, {0x80,0,0}, {0,0x01,0}, {0,0x02,0}, {0,0x38,0},
        {0,0x40,0}, {0,0,0x04}, {0,0,0x80}
    };
    for (unsigned i = 0; i < COUNT(protect); ++i) {
        save_setup(0,0); memcpy(m.protection, protect[i], 3);
        rejected(); assert(!m.reads);
    }
    for (unsigned i = 0; i < 3; ++i) {
        save_setup(0,0);
        if (i < 2) m.protection[0] = (uint8_t)(1u << i);
        else m.protection[1] = 0x80;
        run(BLOCKED); assert(!m.reads && !m.wrens);
    }
    static const struct { uint32_t reg, val; } bad[] = {
        {GPIO_AF,0}, {SPI_CR1,0x346}, {SPI_CR2,1}, {SPI_SR,TXE | BSY},
        {DMA_N4,1}, {NVIC_PENDING,1u << 11}
    };
    for (unsigned i = 0; i < COUNT(bad); ++i) {
        save_setup(0,0); set_reg(bad[i].reg, bad[i].val);
        rejected(); assert(!m.reads && !m.cs_low);
    }
    /* Header, gaps, payload/metadata/commit, and the very last slot byte. */
    static const uint32_t dirty[] = {SLOT, META - 1, META + 64, PAYLOAD,
                                     COMMIT, COMMIT + 1, END - 1};
    for (unsigned i = 0; i < COUNT(dirty); ++i) {
        save_setup(0,0); *at(dirty[i]) = 0xfe; rejected();
    }
    for (unsigned i = 0; i < 9; ++i) {
        save_setup(0,0);
        switch (i) {
        case 0: memset(markers, 0xff, sizeof markers); break;
        case 1: marker(A, 0, 3); break;
        case 2: marker(A, 0, 2); break;
        case 3: marker(A, 5, 0); break;
        case 4: marker(B, 1, 3); break;
        case 5: marker(B, 2, 0); break;
        case 6: marker(B, 1, 2); break;
        case 7: *at(A + SECTOR - 1) = 0xfe; break;
        case 8: *at(B + SECTOR - 1) = 0xfe; break;
        }
        rejected();
    }
    /* No copy/partial copy in marker re-read or comparison, and incomplete
     * erased-page reads at both ends of the candidate slot. */
    static const struct { uint32_t addr; unsigned n, off, len; } omissions[] = {
        {A,1,0,PAGE}, {A,2,16,1}, {A,3,0,PAGE}, {B+SECTOR-PAGE,2,PAGE-1,1},
        {SLOT,1,0,PAGE}, {END-PAGE,1,PAGE-1,1}
    };
    for (unsigned i = 0; i < COUNT(omissions); ++i) {
        save_setup(0,0);
        m.omit_address = omissions[i].addr; m.omit_n = omissions[i].n;
        m.omit_from = omissions[i].off; m.omit_len = omissions[i].len;
        rejected(); assert(m.omissions == 1);
    }
    for (unsigned i = 0; i < 2; ++i) {
        save_setup(0,0); m.fault = RAW_BAD;
        m.raw_bad_address = i ? END-1 : A+20;
        rejected(); assert(m.fault_hit);
    }
}
static void writer_failures(void)
{
    save_setup(0,1); m.fault = NO_WEL;
    run(RETURNED); assert(m.fault_hit && screen("SAVE FAILED\n")); fresh_load(false);
    save_setup(1,1); m.fault = WIP_STUCK;
    run(BLOCKED); assert(m.fault_hit && m.wip_polls >= 3); fresh_load(false);
    save_setup(1,1); m.fault = WEL_STUCK;
    run(RETURNED); assert(m.fault_hit && m.wrdis == 1 && screen("SAVE FAILED\n")); fresh_load(false);
    save_setup(0,1); m.fault = WIRE_STUCK;
    run(BLOCKED); assert(m.fault_hit && m.halt_on_wire); fresh_load(false);
    save_setup(1,1); m.fault = WIRE_LATE;
    run(RETURNED); assert(m.fault_hit && screen("SAVE FAILED\n"));
    assert(!memcmp(at(PAYLOAD), expected_clip, 16) && *at(PAYLOAD+16) == 0xff);
    fresh_load(false);
    /* A program can report ready despite a damaged page. Must verify every
     * page, including metadata, before the commit is attempted. */
    for (unsigned i = 0; i < PROGRAMS; ++i) {
        save_setup(i+1,i+1); m.fault = PROGRAM_BAD; m.fault_prog = i;
        run(RETURNED); assert(m.fault_hit && screen("SAVE FAILED\n")); fresh_load(false);
    }
    /* A bad verify read may report failure even when the programmed bytes
     * are correct. Before commit this still leaves an invalid clip; after
     * commit the next boot can legitimately load the intact record. */
    for (unsigned i = 0; i < PROGRAMS; ++i) {
        save_setup(i+1,i+1); m.fault = RAW_BAD; m.fault_prog = i+1;
        m.raw_bad_address = program_addr(i) + program_len(i)-1;
        run(RETURNED); assert(m.fault_hit && screen("SAVE FAILED\n"));
        fresh_load(i == PROGRAMS-1);
    }
    /* Verify the otherwise-erased tails of metadata and commit, too. */
    for (unsigned i = 8; i < PROGRAMS; ++i) {
        save_setup(i+1,i+1); m.fault = RAW_BAD; m.fault_prog = i+1;
        m.raw_bad_address = program_addr(i) + PAGE-1;
        run(RETURNED); assert(m.fault_hit && screen("SAVE FAILED\n"));
        fresh_load(i == PROGRAMS-1);
    }
    /* Faults only on the writer's second inspection and per-page blank check
     * prove that the fresh preflight result is not used as sole authority. */
    for (unsigned i = 0; i < 3; ++i) {
        save_setup(0,0);
        m.late_id = i == 0; m.late_protect = i == 1; m.late_read = i == 2;
        run(RETURNED); assert(m.fault_hit && screen("SAVE FAILED\n"));
        fresh_load(false);
    }
}
static void power_cuts(void)
{
    /* At each PP boundary, and during each page, reset the entire model
     * except flash. Even a fully programmed metadata page is not a commit. */
    for (unsigned i = 0; i < PROGRAMS; ++i) {
        for (unsigned full = 0; full < 2; ++full) {
            save_setup(i+1,i+1);
            m.cut_prog = i+1;
            m.cut_len = full ? program_len(i) : program_len(i)/2;
            run(CUT); assert(m.cut_seen && !screen("SAVE OK\n"));
            fresh_load(i == PROGRAMS-1 && full);
        }
    }
    /* Never overwrite a prior successful clip after a real fresh launch. */
    save_setup(PROGRAMS, PROGRAMS); run(RETURNED);
    static uint8_t saved[sizeof slot]; memcpy(saved, slot, sizeof saved);
    save_setup(0,0); memcpy(slot, saved, sizeof slot);
    rejected(); fresh_load(true);
}
int main(void)
{
    make_expected();
    api_guards(); cancel_and_capture(); authorization(); success();
    writer_failures(); power_cuts();
    puts("test_t5a: RAM NOR, capture, one-shot confirmation, guards, failures and power cuts OK");
    return 0;
}
