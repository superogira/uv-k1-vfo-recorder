/* Stock Fusion v7.0.0 long recording Library. Private SPI2 operations. */
#include "recorder_long_format.h"
#ifdef RECORDER_BURST_CLEAR
#include "recorder_burst_format.h"
#endif
#include "app_api.h"
#include "adpcm.h"


#if !defined(RECORDER_LONG_LIBRARY_PRIVATE) && !defined(HOST_TEST)
#error "Build only the private long Library target"
#endif

#define MIN_STACK 3456u
#define SPI 0x40003800u
#define GPIO 0x50000000u
#define RCC 0x40021000u
#define DMA 0x40020000u
#define CS 8u
#define SR (SPI+8u)
#define DR (SPI+12u)
#define SR_IDLE 0x1efbu
#define SR_ERRORS 0x78u
#define FRAME_CYCLES 48000u
#define READ 0x03u
#define SR1 0x05u
#define SR2 0x35u
#define JEDEC 0x9fu
#define CONFIG 0x15u
#define WREN 6u
#define ERASE 0x20u

#ifdef HOST_TEST
uint32_t library_host_read32(uint32_t addr);
void library_host_write32(uint32_t addr, uint32_t value);
void library_host_write8(uint32_t addr, uint8_t value);
uint32_t library_host_irq_save(void);
void library_host_irq_restore(uint32_t pm);
_Noreturn void library_host_blocked(void);
#define RD library_host_read32
#define WR library_host_write32
#define W8 library_host_write8
#define irq_save library_host_irq_save
#define irq_restore library_host_irq_restore
#else
#define RD(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define WR(a,v) (RD(a) = (v))
#define W8(a,v) (*(volatile uint8_t *)(uintptr_t)(a) = (v))
static inline uint32_t irq_save(void)
{
    uint32_t pm;
    __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    return pm;
}
static inline void irq_restore(uint32_t pm)
{
    __asm volatile("msr primask, %0" :: "r"(pm) : "memory");
}
#endif

static void draw(const app_api_t *a, const char *state, uint32_t freq, unsigned slot, unsigned gain);

static _Noreturn __attribute__((noinline)) void blocked(const app_api_t *a, const char *why)
{
    /* LCD SPI1 only; no key polling, NOR reset, or return to the loader. */
    draw(a, why, 0, 0, 0);
#ifdef HOST_TEST
    library_host_blocked();
#else
    (void)irq_save();
    for (;;) __asm volatile("wfi");
#endif
}

static inline uint32_t reg_base(uint32_t base)
{
#ifndef HOST_TEST
    __asm volatile("" : "+r"(base));
#endif
    return base;
}

static bool cs_level(uint32_t want)
{
    const uint32_t b = reg_base(GPIO);
    return !(((RD(b+0x10u) ^ want) | (RD(b+0x14u) ^ want)) & CS);
}

/* The pad can lag the output latch after an edge. Confirm both readbacks. */
static bool wait_cs(uint32_t want)
{
    for (unsigned i = 0; i < 24u; ++i) {
        if (cs_level(want)) return true;
    }
    return false;
}

/* Same inherited SPI2, GPIO, DMA and pending checks as T5/page, with no
 * clearing of flags or reconfiguration. Run under the saved interrupt mask. */
static bool guarded(void)
{
    uint32_t b = reg_base(RCC);
    if (!(RD(b+0x34u) & RD(b+0x38u) & 1u) || !(RD(b+0x3cu) & (1u<<14))) return false;
    b = reg_base(GPIO);
    if ((RD(b) & 0xffu) != 0x6au || (RD(b+4u) & 15u) ||
        (RD(b+0x20u) & 0xfffu) != 0x998u || !cs_level(CS)) return false;
    b = reg_base(SPI);
    if ((RD(b) & 0xffffu) != 0x0347u || (RD(b+4u) & 0xf7u) ||
        (RD(b+0x1cu) & 0x0c00u) || (RD(b+8u) & SR_IDLE) != 2u) return false;
    b = reg_base(DMA);
    const uint32_t c4 = RD(b+0x44u), c5 = RD(b+0x58u);
    return !(((c4 | c5) & 0x402eu) || ((c4 & 1u) && RD(b+0x48u)) ||
             ((c5 & 1u) && RD(b+0x5cu)) || (RD(b) & 0x88000u) ||
             (RD(0xe000e200u) & (1u<<11)));
}

/* Each edge is bounded independently of the whole-frame time limit. */
static bool wait_sr(unsigned mask, unsigned value)
{
    for (unsigned i = 0; i < 24u; ++i) {
        const uint32_t sr = RD(SR);
        if (sr & SR_ERRORS) break;
        if ((sr & mask) == value) return true;
    }
    return false;
}

static int xfer(uint8_t tx)
{
    if (!wait_sr(2u, 2u)) return -1;
    W8(DR, tx);
    if (!wait_sr(1u, 1u)) return -1;
    return (uint8_t)RD(DR);
}

/* Callers authorize complete aligned reads or one whitelisted sector erase. */
static int frame(const app_api_t *a, unsigned op, uint32_t addr, uint8_t *out)
{
    uint32_t (*clock)(void) = a->cycles_48mhz;
    const uint32_t pm = irq_save();
    if (pm || !guarded()) {
        irq_restore(pm);
        blocked(a, "SPI!");
    }
    /* Keep both gap samples outside the SysTick ISR; a backward sample
     * does not establish that CS has been high for at least 1 us. */
    uint32_t start = clock();
    unsigned spins = 64u;
    while ((int32_t)(clock() - start) < 48) {
        if (!--spins) {
            irq_restore(pm);
            return -1;
        }
    }
    start = clock();
    WR(GPIO+0x28u, CS);
    const bool selected = wait_cs(0);
    bool ok = selected && xfer((uint8_t)op) >= 0;
    const unsigned prefix = addr ? 3u : 0u;
    const unsigned n = prefix + (op == READ ? RL_PAGE_SIZE : op == JEDEC ? 3u :
                                     op == WREN || op == ERASE ? 0u : 1u);
    int value = 0;
    for (unsigned i = 0; i < n && ok; ++i) {
        if (!(i & 7u) && (uint32_t)(clock() - start) >= FRAME_CYCLES) {
            ok = false;
            break;
        }
        const int v = xfer(i < prefix ? (uint8_t)(addr >> (16u - 8u*i)) : 0xffu);
        if (v < 0) ok = false;
        else if (i >= prefix) {
            if (out) *out++ = (uint8_t)v;
            else value = (value << 8) | v;
        }
    }
    const bool idle = selected && wait_sr(SR_IDLE, 2u);
    /* Always try to raise CS, even if assertion was never confirmed. */
    WR(GPIO+0x18u, CS);
    const bool released = wait_cs(CS);
    if (!selected || !released || !idle) {
        irq_restore(pm);
        blocked(a, !selected || !released ? "CS!" : "SPI!");
    }
    const uint32_t elapsed = clock() - start;
    irq_restore(pm);
    return ok && elapsed < FRAME_CYCLES ? value : -1;
}

static void require_ready(const app_api_t *a)
{
    if (frame(a, SR1, 0, 0) != 0 || frame(a, JEDEC, 0, 0) != 0x852015 ||
        frame(a, SR2, 0, 0) != 0 || frame(a, CONFIG, 0, 0) != 0) blocked(a, "RESET");
}

/* Exact IMA step table, as in the long-clip Library draft. */
static void expand_steps(uint16_t table[89])
{
    static const uint8_t correction[] = {
        0x87, 0x66, 0x8a, 0x3c, 0x69, 0xdd, 0x4a, 0xe6, 0x69, 0xd2, 0x23
    };
    unsigned step = 7;
    for (unsigned i = 0; i < 87; ++i) {
        table[i] = (uint16_t)step;
        step += ((step * 6554u) >> 16) + ((correction[i >> 3] >> (i & 7u)) & 1u);
    }
    table[87] = (uint16_t)step;
    table[88] = 32767;
}

static int32_t sample(adpcm_t *codec, const uint8_t *clip, unsigned i)
{
    const unsigned code = (clip[i >> 1] >> ((i & 1u) * 4u)) & 15u;
    const int32_t step = codec->step_tab[codec->step_idx];
    int32_t diff = step >> 3;
    if (code & 4) diff += step;
    if (code & 2) diff += step >> 1;
    if (code & 1) diff += step >> 2;
    int32_t p = codec->pred + ((code & 8) ? -diff : diff);
    if (p > 32767) p = 32767;
    if (p < -32768) p = -32768;
    codec->pred = p;
    int idx = codec->step_idx + ((code & 4u) ? (int)((code & 3u) * 2u + 2u) : -1);
    codec->step_idx = idx < 0 ? 0 : idx > 88 ? 88 : idx;
    p = (p + 8) >> 4;
    return p > 2047 ? 2047 : p;
}

static uint32_t amplified(int32_t v, int32_t q8)
{
    if (q8 == 2048) {
        const int32_t m = v < 0 ? -v : v;
        const int32_t y = m <= 192 ? 8 * m :
                          m <= 320 ? 1536 + 2 * (m - 192) :
                                     1792 + ((m - 320) >> 3);
        return (uint32_t)(2048 + (v < 0 ? -y : y));
    }
    v = 2048 + ((v * q8) >> 8);
    return (uint32_t)(v < 0 ? 0 : v > 4095 ? 4095 : v);
}

#define PERIOD (48000000u / RL_RATE)
#define DACEN (1u << 29)
#define PA4_MASK (3u << 8)
#define DAC_CR 0x40007400u
#define DAC_DHR 0x40007408u

typedef struct { uint32_t clock, pin, dhr; } dac_snapshot_t;

/* The radio-tested T5B/LOUD DAC ownership guard and restoration. */
static bool dac_claim(dac_snapshot_t *s)
{
    const uint32_t rcc = reg_base(RCC);
    if (!(RD(rcc+0x34u) & 1u) || !(RD(rcc+0x40u) & (1u << 9))) return false;
    if ((RD(0x40012408u) & 0x000e0903u) != 0x000e0001u) return false;
    if ((RD(rcc+0x38u) & 1u) && ((RD(DMA+8u) | RD(DMA+0x30u)) & 1u)) return false;
    s->clock = RD(rcc+0x3cu) & DACEN;
    if ((RD(rcc+0x3cu) & 16u) && (RD(0x40001000u) & 1u)) return false;
    if (!s->clock) WR(rcc+0x3cu, RD(rcc+0x3cu) | DACEN);
    if (!(RD(rcc+0x3cu) & DACEN)) return false;
    if (RD(DAC_CR) != 0u) {
        if (!s->clock) WR(rcc+0x3cu, RD(rcc+0x3cu) & ~DACEN);
        return false;
    }
    s->pin = RD(GPIO) & PA4_MASK;
    s->dhr = RD(DAC_DHR) & 4095u;
    return true;
}

static bool wait_slot(const app_api_t *a, uint32_t deadline)
{
    for (unsigned tries = 0; tries < 20000u; ++tries) {
        const int32_t late = (int32_t)(a->cycles_48mhz() - deadline);
        if (late >= 0) return (uint32_t)late <= PERIOD / 2u;
    }
    return false;
}


#define SEGMENT (4u * RL_PAGE_SIZE)
#define MARKER_A 0x100000u
#define MARKER_B 0x101000u
#define SEGMENTS (RL_PAYLOAD_MAX / SEGMENT)

#ifdef LONG_LIBRARY_CLEAR_ONLY
#define ENABLE_PLAY 0
#else
#define ENABLE_PLAY 1
#endif
#ifdef LONG_LIBRARY_PLAY_ONLY
#define ENABLE_CLEAR 0
#else
#define ENABLE_CLEAR 1
#endif

typedef union { uint32_t w[RL_PAGE_SIZE / 4u]; uint8_t b[RL_PAGE_SIZE]; } page_t;
typedef struct { uint32_t samples, freq, crc; } clip_t;
typedef struct {
    const app_api_t *a;
    unsigned pages;
    bool cancelled, failed, mutating;
    page_t page;
} reader_t;

static uint32_t crc32(uint32_t crc, const uint8_t *p, unsigned n)
{
    while (n--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8u; ++i)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc;
}

static bool erased(const uint8_t *p, unsigned start)
{
    for (; start < RL_PAGE_SIZE; ++start)
        if (p[start] != 0xffu) return false;
    return true;
}

static bool sealed(const page_t *p, unsigned n)
{
    return p->w[n / 4u] == ~crc32(UINT32_MAX, p->b, n) && erased(p->b, n + 4u);
}

static uint32_t slot_base(unsigned slot)
{
    return (slot + 1u) << 17;
}

static bool page(reader_t *r, uint32_t addr, uint8_t *out)
{
    if (r->cancelled || r->failed || (addr & (RL_PAGE_SIZE - 1u)) ||
        (addr - RL_FIRST_SLOT >= RL_SLOT_COUNT * RL_SLOT_SIZE &&
         addr - MARKER_A >= 2u * RL_SECTOR_SIZE)) return false;
    if (!r->mutating && !(r->pages++ & 7u) && r->a->get_key() == APP_KEY_EXIT) {
        r->cancelled = true;
        return false;
    }
    if (frame(r->a, READ, addr, out) == 0) return true;
    r->failed = true;
    require_ready(r->a);
    return false;
}

static bool blank(reader_t *r, uint32_t start, uint32_t end)
{
    for (; start < end; start += RL_PAGE_SIZE)
        if (!page(r, start, r->page.b) || !erased(r->page.b, 0)) return false;
    return true;
}

static bool commit(reader_t *r, uint32_t addr)
{
    return page(r, addr, r->page.b) && r->page.b[0] == RL_SEAL && erased(r->page.b, 1);
}

/* Require an exact sealed recorder manifest, blank native firmware header,
 * and blank format-specific reserve. This is directory recognition only. Reclaim additionally validates the
 * entire recording area before destructive operations. */
static unsigned ownership(reader_t *r, uint32_t base)
{
    if (!page(r, base + RL_MANIFEST_OFFSET, r->page.b)) return 0;
    const page_t *p = &r->page;
    unsigned version = 0;
#ifdef RECORDER_BURST_CLEAR
    if (ENABLE_CLEAR && p->w[0] == RB_MANIFEST_MAGIC && p->w[1] == RB_VERSION &&
        p->w[2] == base && p->w[3] == base + RB_DATA_OFFSET &&
        p->w[4] == RB_STRIDE && p->w[5] == RB_CLIPS && p->w[6] == RB_RATE &&
        p->w[7] == RB_CODEC && sealed(p, RB_MANIFEST_CRC)) version = 3;
    if (ENABLE_CLEAR && p->w[0] == 0x314d5256u && p->w[1] == 1u &&
        p->w[2] == 7u && p->w[3] == base + 0x1200u && p->w[4] == 0x200u &&
        p->w[5] == base + 0x2000u && p->w[6] == 0x4000u && p->w[7] == 16000u &&
        p->w[8] == 8000u && p->w[9] == 1u && sealed(p, 40u)) version = 1;
#else
    if (p->w[0] == RL_MANIFEST_MAGIC && p->w[1] == RL_VERSION &&
        p->w[2] == base && p->w[3] == base + RL_PAYLOAD_OFFSET &&
        p->w[4] == RL_PAYLOAD_MAX && p->w[5] == RL_RATE &&
        p->w[6] == RL_CODEC && sealed(p, RL_MANIFEST_CRC)) version = 2;
    if (ENABLE_CLEAR && p->w[0] == 0x314d5256u && p->w[1] == 1u &&
        p->w[2] == 7u && p->w[3] == base + 0x1200u && p->w[4] == 0x200u &&
        p->w[5] == base + 0x2000u && p->w[6] == 0x4000u && p->w[7] == 16000u &&
        p->w[8] == 8000u && p->w[9] == 1u && sealed(p, 40u)) version = 1;
#endif
    if (!version || !commit(r, base + RL_SEAL_OFFSET) ||
        !blank(r, base, base + RL_MANIFEST_OFFSET)) return 0;
#ifdef RECORDER_BURST_CLEAR
    if (version == 1 ? !blank(r, base + 0x1e000u, base + RL_SLOT_SIZE) :
        !blank(r, base + RB_SEAL_OFFSET + RL_PAGE_SIZE, base + RB_DATA_OFFSET)) return 0;
#else
    if (version == 2 ? !blank(r, base + 0x1400u, base + RL_PAYLOAD_OFFSET) :
        !blank(r, base + 0x1e000u, base + RL_SLOT_SIZE)) return 0;
#endif
    return version;
}

/* beta.3 committed extents must be dense and every other page erased.
 * Refuse torn legacy clips and unexpected bytes rather than interpreting
 * a recognizable manifest as permission to erase arbitrary content. */
static bool legacy_owned(reader_t *r, uint32_t base)
{
    bool empty_seen = false;
    const page_t *p = &r->page;
    for (unsigned i = 0; i < 7u; ++i) {
        uint32_t desc = base + 0x1200u + i * 0x200u;
        uint32_t data = base + 0x2000u + i * 0x4000u;
        if (!page(r, desc, r->page.b)) return false;
        if (erased(p->b, 0)) {
            empty_seen = true;
            if (!blank(r, desc + RL_PAGE_SIZE, desc + 0x200u) ||
                !blank(r, data, data + 0x4000u)) return false;
            continue;
        }
        if (empty_seen || p->w[0] != 0x31495256u || p->w[1] != 1u ||
            p->w[2] != i + 1u || !sealed(p, 12u) ||
            !page(r, desc + RL_PAGE_SIZE, r->page.b) ||
            p->w[0] != 0x31435256u || p->w[1] != 1u || p->w[2] != i + 1u ||
            p->w[3] != 4096u || p->w[4] != 8000u || p->w[5] != 2048u ||
            p->w[6] - 1u >= RL_FREQ_LIMIT - 1u || p->w[7] > 4095u || p->w[8] ||
            !sealed(p, 40u)) return false;
        uint32_t want = p->w[9], crc = UINT32_MAX;
        for (unsigned off = 0; off < 2048u; off += RL_PAGE_SIZE) {
            if (!page(r, data + off, r->page.b)) return false;
            crc = crc32(crc, p->b, RL_PAGE_SIZE);
        }
        if (~crc != want || !blank(r, data + 2048u, data + 0x3f00u) ||
            !commit(r, data + 0x3f00u)) return false;
    }
    return true;
}

#ifdef RECORDER_BURST_CLEAR
/* VRM3 recordings occupy a dense prefix of complete, independently sealed
 * extents. Refuse gaps, torn controls, corrupt payloads, and dirty tail data. */
static bool burst_owned(reader_t *r, uint32_t base)
{
    bool empty_seen = false;
    const page_t *p = &r->page;
    for (unsigned i = 0; i < RB_CLIPS; ++i) {
        const uint32_t extent = base + RB_DATA_OFFSET + i * RB_STRIDE;
        if (!page(r, extent + RB_META_OFFSET, r->page.b)) return false;
        if (erased(p->b, 0)) {
            empty_seen = true;
            if (!blank(r, extent, extent + RB_STRIDE)) return false;
            continue;
        }
        if (empty_seen || p->w[0] != RB_META_MAGIC || p->w[1] != RB_VERSION ||
            p->w[2] != i + 1u || p->w[3] != RB_SAMPLES || p->w[4] != RB_RATE ||
            p->w[5] != RB_PAYLOAD_BYTES || p->w[6] - 1u >= RB_FREQ_LIMIT - 1u ||
            !sealed(p, RB_META_CRC)) return false;
        const uint32_t want = p->w[7];
        if (!commit(r, extent + RB_COMMIT_OFFSET)) return false;
        uint32_t crc = UINT32_MAX;
        for (unsigned off = 0; off < RB_PAYLOAD_BYTES; off += RL_PAGE_SIZE) {
            if (!page(r, extent + off, r->page.b)) return false;
            crc = crc32(crc, p->b, RL_PAGE_SIZE);
        }
        if (~crc != want) return false;
    }
    return true;
}
#endif

static bool metadata(reader_t *r, uint32_t base, clip_t *m)
{
    const page_t *p = &r->page;
    if (!page(r, base + RL_METADATA_OFFSET, r->page.b) ||
        p->w[0] != RL_METADATA_MAGIC || p->w[1] != RL_VERSION || p->w[2] != base ||
        p->w[3] - 1u >= RL_MAX_SAMPLES || p->w[4] != (p->w[3] + 1u) / 2u ||
        p->w[5] != RL_RATE || p->w[6] - 1u >= RL_FREQ_LIMIT - 1u ||
        !sealed(p, RL_METADATA_CRC)) return false;
    m->samples = p->w[3];
    m->freq = p->w[6];
    m->crc = p->w[7];
    return commit(r, base + RL_COMMIT_OFFSET);
}

/* For destruction, validate committed data through its exact end and prove
 * every unused byte is erased. An empty sealed reservation is also owned.
 * An interrupted or malformed recording requires separate recovery. */
#ifndef RECORDER_BURST_CLEAR
static bool long_owned(reader_t *r, uint32_t base)
{
    clip_t m;
    if (!metadata(r, base, &m))
        return blank(r, base + RL_METADATA_OFFSET, base + RL_SLOT_SIZE);
    unsigned bytes = (m.samples + 1u) / 2u;
    uint32_t crc = UINT32_MAX;
    for (unsigned off = 0; off < bytes; off += RL_PAGE_SIZE) {
        if (!page(r, base + RL_PAYLOAD_OFFSET + off, r->page.b)) return false;
        unsigned n = bytes - off;
        if (n > RL_PAGE_SIZE) n = RL_PAGE_SIZE;
        if (!erased(r->page.b, n) ||
            (off + n == bytes && (m.samples & 1u) && (r->page.b[n - 1u] & 0xf0u)))
            return false;
        crc = crc32(crc, r->page.b, n);
    }
    return ~crc == m.crc && blank(r, base + RL_PAYLOAD_OFFSET +
        ((bytes + RL_PAGE_SIZE - 1u) & ~(RL_PAGE_SIZE - 1u)), base + RL_SLOT_SIZE);
}
#endif

static bool matches(const clip_t *a, const clip_t *b)
{
    return a->samples == b->samples && a->freq == b->freq && a->crc == b->crc;
}

/* A segment is read completely into RAM, with exact final page padding.
 * No SPI traffic runs while the segment is audible. */
static bool segment(reader_t *r, uint32_t addr, uint8_t *buf, unsigned n, bool odd)
{
    for (unsigned i = 0; i < n; i += RL_PAGE_SIZE)
        if (!page(r, addr + i, buf + i)) return false;
    if (odd && (buf[n - 1u] & 0xf0u)) return false;
    for (unsigned i = n; i & (RL_PAGE_SIZE - 1u); ++i)
        if (buf[i] != 0xffu) return false;
    return true;
}

static bool output(const app_api_t *a, const uint8_t *buf, unsigned n,
                   adpcm_t *codec, uint32_t q8)
{
    dac_snapshot_t s;
    if (!dac_claim(&s)) return false;
    a->audio_path(false);
    a->set_af(APP_AF_MUTE);
    WR(GPIO, RD(GPIO) | PA4_MASK);
    WR(DAC_DHR, 2048);
    WR(DAC_CR, 1);
    WR(DAC_DHR, 2048);
    a->delay_ms(5);
    a->audio_path(true);
    a->delay_ms(5);
    uint32_t next = a->cycles_48mhz() + PERIOD;
    bool ok = true;
    for (unsigned i = 0; i < n; ++i) {
        uint32_t v = amplified(sample(codec, buf, i), (int32_t)q8);
        if (!wait_slot(a, next)) { ok = false; break; }
        WR(DAC_DHR, v);
        next += PERIOD;
    }
    if (ok) ok = wait_slot(a, next);
    a->audio_path(false);
    WR(DAC_DHR, 2048);
    WR(DAC_CR, 0);
    WR(DAC_DHR, s.dhr);
    WR(GPIO, (RD(GPIO) & ~PA4_MASK) | s.pin);
    if (!s.clock) WR(RCC+0x3cu, RD(RCC+0x3cu) & ~DACEN);
    return ok;
}

static __attribute__((noinline)) bool play(reader_t *r, uint32_t base,
                                           const clip_t *selected, unsigned gain)
{
    uint8_t buf[SEGMENT];
    uint32_t checks[SEGMENTS];
    uint16_t steps[89];
    clip_t m;
    if (ownership(r, base) != 2 || !metadata(r, base, &m) || !matches(&m, selected))
        return false;
    expand_steps(steps);
    adpcm_t codec;
    codec.step_tab = steps;
    codec.pred = codec.step_idx = 0;
    uint32_t whole = UINT32_MAX, peak = 0;
    unsigned total = (m.samples + 1u) / 2u;
    for (unsigned off = 0; off < total; off += SEGMENT) {
        unsigned n = total - off;
        if (n > SEGMENT) n = SEGMENT;
        bool odd = off + n == total && (m.samples & 1u);
        if (!segment(r, base + RL_PAYLOAD_OFFSET + off, buf, n, odd)) return false;
        whole = crc32(whole, buf, n);
        checks[off / SEGMENT] = whole;
        if (gain != 1u && gain != 8u) {
            for (unsigned i = 0; i < 2u * n - odd; ++i) {
                int32_t v = sample(&codec, buf, i);
                uint32_t mag = (uint32_t)(v < 0 ? -v : v);
                if (mag > peak) peak = mag;
            }
        }
    }
    if (~whole != m.crc || !metadata(r, base, &m) || !matches(&m, selected)) return false;
    unsigned q8 = gain << 8;
    if (gain != 8u && peak * gain > 2047u)
        q8 = peak >= 2048u ? 256u : (unsigned)r->a->uidivmod(2047u << 8, peak);
    codec.pred = codec.step_idx = 0;
    whole = UINT32_MAX;
    for (unsigned off = 0; off < total; off += SEGMENT) {
        unsigned n = total - off;
        if (n > SEGMENT) n = SEGMENT;
        bool odd = off + n == total && (m.samples & 1u);
        require_ready(r->a);
        if (r->a->get_key() == APP_KEY_EXIT) { r->cancelled = true; return false; }
        if (!segment(r, base + RL_PAYLOAD_OFFSET + off, buf, n, odd)) return false;
        whole = crc32(whole, buf, n);
        if (checks[off / SEGMENT] != whole) return false;
        require_ready(r->a);
        if (!output(r->a, buf, 2u * n - odd, &codec, q8)) return false;
    }
    return true;
}

/* Both FMP3 sectors are independently parsed, including inverse bytes,
 * CRC and fully erased reserve. A historical reference is a veto even if
 * its generation is older. Native SLOT M also requires operator confirmation. */
static int marker(reader_t *r, uint32_t addr, uint32_t *gen)
{
    if (!page(r, addr, r->page.b)) return -1;
    page_t *p = &r->page;
    int slot = p->b[16];
    if (erased(p->b, 0)) slot = 255;
    else if (p->w[0] != 0x33504d46u || p->w[2] - 1u >= 0x1d800u ||
             slot >= 5 || (slot ^ p->b[17]) != 255 || p->b[18] >= 5u ||
             (p->b[18] ^ p->b[19]) != 255 || !sealed(p, 20u)) return -1;
    *gen = p->w[1];
    return blank(r, addr + RL_PAGE_SIZE, addr + RL_SECTOR_SIZE) ? slot : -1;
}

static bool markers(reader_t *r, unsigned slot)
{
    uint32_t ga, gb;
    int sa = marker(r, MARKER_A, &ga), sb = marker(r, MARKER_B, &gb);
    if (sa < 0 || sa == 255 || sb < 0 || sa == (int)slot || sb == (int)slot) return false;
    if (sb == 255) return ga == 0u && sa == 0;
    return (!sb && gb - ga == 1u) || (!sa && ga - gb == 1u);
}

static bool erase_sector(reader_t *r, unsigned slot, unsigned sector)
{
    if (slot - 1u >= RL_SLOT_COUNT || sector - 1u >= 31u) return false;
    const app_api_t *a = r->a;
    const uint32_t addr = slot_base(slot) + sector * RL_SECTOR_SIZE;
    require_ready(a);
    if (frame(a, WREN, 0, 0) != 0 || frame(a, SR1, 0, 0) != 2 ||
        frame(a, ERASE, addr, 0) != 0) blocked(a, "RESET");
    const uint32_t start = a->cycles_48mhz();
    /* Conservative 2 s ceiling. Both the iteration and elapsed bounds apply. */
    for (unsigned i = 0; i < 200000u; ++i) {
        int sr = frame(a, SR1, 0, 0);
        if (sr == 0) {
            require_ready(a);
            return blank(r, addr, addr + RL_SECTOR_SIZE);
        }
        if ((sr != 1 && sr != 3) || a->cycles_48mhz() - start >= 96000000u) break;
    }
    blocked(a, "RESET");
}

static bool reclaim(reader_t *r, unsigned slot, unsigned version)
{
    require_ready(r->a);
#ifdef RECORDER_BURST_CLEAR
    if (!markers(r, slot) || ownership(r, slot_base(slot)) != version ||
        !(version == 1u ? legacy_owned(r, slot_base(slot)) :
          version == 3u && burst_owned(r, slot_base(slot))) ||
        !markers(r, slot) || r->a->get_key() == APP_KEY_EXIT) return false;
#else
    if (!markers(r, slot) || ownership(r, slot_base(slot)) != version ||
        !(version == 1u ? legacy_owned(r, slot_base(slot)) :
                            long_owned(r, slot_base(slot))) ||
        !markers(r, slot) || r->a->get_key() == APP_KEY_EXIT) return false;
#endif
    /* No cancellation/retry after WREN. Keep the ownership marker until
     * all thirty data sectors are erased and verified. */
    r->mutating = true;
    for (unsigned sector = 2; sector <= 31u; ++sector)
        if (!erase_sector(r, slot, sector)) blocked(r->a, "ERASE FAIL");
    if (!erase_sector(r, slot, 1)) blocked(r->a, "ERASE FAIL");
    r->mutating = false;
    return true;
}

static void draw(const app_api_t *a, const char *state, uint32_t freq, unsigned slot, unsigned gain)
{
    a->display_clear();
    if (slot) {
        char label[] = {'S', (char)('0' + slot), 0};
        char g[] = {(char)('0' + gain), 'X', 0};
        if (freq) a->draw_frequency(freq, 0, 0);
        a->print_bold(label, 0, 127, 2);
        if (gain) a->print_bold(gain == 8u ? "LOUD (8X)" : g, 0, 127, 4);
    }
    a->print_bold(state, 0, 127, 3);
    a->blit_page(8u);
}

typedef struct { clip_t clip; uint8_t slot, version; } entry_t;

__attribute__((noinline)) static void worker(const app_api_t *a)
{
    reader_t r;
    r.a = a;
    r.pages = 0;
    r.cancelled = r.failed = r.mutating = false;
    entry_t list[RL_SLOT_COUNT];
    require_ready(a);
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) goto done;
    draw(a, ENABLE_CLEAR ? "Rec. Clear" : "SCAN", 0, 0, 0);
    unsigned count = 0;
    for (unsigned slot = RL_SLOT_COUNT; slot; --slot) {
        uint32_t base = slot_base(slot);
        unsigned version = ownership(&r, base);
        if (!version) continue;
        entry_t *e = &list[count];
        e->slot = (uint8_t)slot;
        e->version = (uint8_t)version;
        e->clip.freq = 0;
#ifndef RECORDER_BURST_CLEAR
        if (version == 2u && !metadata(&r, base, &e->clip)) e->clip.freq = 0;
#endif
        if (ENABLE_CLEAR || e->clip.freq) ++count;
    }
    if (r.cancelled) goto done;
    if (r.failed) count = 0;
    unsigned sel = 0, gain = 1;
    const char *state = "U/D SEL * CLR";
    bool confirm = false;
    while (true) {
        entry_t *e = &list[sel];
        if (state && count && state[0] == 'R' && !e->clip.freq) {
#ifdef RECORDER_BURST_CLEAR
            state = e->version == 1u ? "VRM1" : "VRM3";
#else
            state = e->version == 1u ? "VRM1" : "INCOMPLETE";
#endif
        }
        if (state) draw(a, count ? state : "NO CLIP", count ? e->clip.freq : 0,
                        count ? e->slot : 0, count && e->clip.freq && ENABLE_PLAY ? gain : 0);
        state = 0;
        uint8_t key = a->get_key();
        if (key != prev && count) {
            state = "READY";
            if (confirm) {
                confirm = false;
                if (key == APP_KEY_EXIT) { /* cancel back to browse */ }
                else if (key == APP_KEY_MENU && prev == APP_KEY_INVALID) {
                    draw(a, "CLEARING", 0, e->slot, 0);
                    r.pages = 0;
                    bool ok = reclaim(&r, e->slot, e->version);
                    if (r.cancelled) goto done;
                    state = ok ? "CLEARED" : "BLOCKED";
                    /* Single explicit reclaim attempt per launch. */
                    draw(a, state, 0, e->slot, 0);
                    a->delay_ms(1500u);
                    goto done;
                } else if (key == APP_KEY_INVALID) {
                    confirm = true;
                    state = 0;
                }
            } else if (key == APP_KEY_EXIT) goto done;
            else if (key == APP_KEY_UP && sel) --sel;
            else if (key == APP_KEY_DOWN && sel + 1u < count) ++sel;
            else if (ENABLE_PLAY && key == APP_KEY_F) gain = gain == 8u ? 1u : gain << 1;
            else if (ENABLE_PLAY && key == APP_KEY_MENU && e->clip.freq) {
                draw(a, "VERIFY/PLAY", e->clip.freq, e->slot, gain);
                r.pages = 0;
                require_ready(a);
                bool ok = play(&r, slot_base(e->slot), &e->clip, gain);
                if (r.cancelled) goto done;
                state = ok ? "PLAY OK" : "FAILED";
            } else if (ENABLE_CLEAR && key == APP_KEY_STAR) {
                confirm = true;
                state = "SLOT M? CLEAR";
            } else state = 0;
        } else if (!count && key == APP_KEY_EXIT) goto done;
        prev = key;
        if (!state) a->delay_ms(40u);
    }
done:
    require_ready(a);
}

__attribute__((noinline))
static bool equal(const char *a, const char *b)
{
    if (!a) return false;
    while (*a == *b) {
        if (!*b) return true;
        ++a;
        ++b;
    }
    return false;
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3 ||
        a->api_size < offsetof(app_api_t, blit_page) + sizeof a->blit_page) return;
#define API_FIELD(f) (offsetof(app_api_t, f) / sizeof(void (*)(void)))
    static const uint8_t required[] = {
        API_FIELD(display_clear), API_FIELD(print_bold), API_FIELD(blit_page),
        API_FIELD(get_key), API_FIELD(delay_ms), API_FIELD(backlight_on), API_FIELD(cycles_48mhz),
        API_FIELD(sys_stack_free_now), API_FIELD(draw_frequency),
#ifndef LONG_LIBRARY_CLEAR_ONLY
        API_FIELD(audio_path), API_FIELD(set_af), API_FIELD(uidivmod)
#endif
    };
#undef API_FIELD
    for (unsigned i = 0; i < sizeof required; ++i) {
        void (*fn)(void);
        __builtin_memcpy(&fn, __builtin_assume_aligned((const char *)a + required[i] * sizeof fn,
                                                      sizeof fn), sizeof fn);
        if (!fn) return;
    }
    if (!equal(a->sys_edition, "Fusion") || !equal(a->sys_version, "F4HWN v7.0.0")) return;
    a->backlight_on();
    if (a->sys_stack_free_now() < MIN_STACK) {
        draw(a, "LOW RAM", 0, 0, 0);
        a->delay_ms(1500u);
        return;
    }
    worker(a);
}
