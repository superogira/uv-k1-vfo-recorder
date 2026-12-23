/* Synchronous, program-only S4 transport. Stock Fusion v7.0.0 / PY32F071
 * inherited SPI2, as in t5_probe.c and recorder_wire.c. No target entry. */
#include "recorder_page.h"

#if defined(HOST_TEST) && !defined(__arm__) && !defined(__thumb__) && !defined(__aarch64__)
#define PAGE_MODEL
#define PAGE_API(name) recorder_page_result_t recorder_page_##name
#elif defined(__thumb__) && defined(RECORDER_PAGE_QUALIFY)
#define PAGE_MEASURE
/* Retain only local implementations in the sizing object, with no callers. */
#define PAGE_API(name) __attribute__((used)) static recorder_page_result_t page_measure_##name
#endif

#if defined(PAGE_MODEL) || defined(PAGE_MEASURE)
#include "recorder_store.h"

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
#define WIP_CYCLES 240000u
#define FMP3_BASE 0x100000u
#define FMP3_SIZE 0x2000u

enum { POLL, PP = 0x02, READ = 0x03, SR1 = 0x05, WREN = 0x06,
       CR = 0x15, SR2 = 0x35, JEDEC = 0x9f };

_Static_assert(RS_PAGE_SIZE == 256u && RS_INTENT_OFFSET == 0u &&
               RS_META_OFFSET == RS_PAGE_SIZE && RS_DESCRIPTOR_STRIDE == 2u * RS_PAGE_SIZE &&
               !(RS_EXTENT_SIZE & (RS_EXTENT_SIZE - 1u)) &&
               !(RS_EXTENT_SIZE & (RS_PAGE_SIZE - 1u)) &&
               RS_PAYLOAD_MAX <= RS_COMMIT_OFFSET &&
               RS_COMMIT_OFFSET + RS_PAGE_SIZE == RS_EXTENT_SIZE &&
               RS_SLOT_BASE <= RS_MANIFEST_ADDR &&
               RS_MANIFEST_ADDR + RS_PAGE_SIZE == RS_MANIFEST_COMMIT &&
               RS_MANIFEST_COMMIT + RS_PAGE_SIZE == RS_DESCRIPTOR_BASE &&
               RS_DESCRIPTOR_BASE + RS_EXTENT_COUNT * RS_DESCRIPTOR_STRIDE == RS_PAYLOAD_BASE &&
               RS_PAYLOAD_BASE + RS_EXTENT_COUNT * RS_EXTENT_SIZE == RS_TAIL_BASE &&
               RS_TAIL_BASE <= RS_SLOT_END && !(RS_MANIFEST_ADDR & (RS_PAGE_SIZE - 1u)) &&
               RS_SLOT_END <= 0x1000000u, "S4 page geometry");

#ifdef PAGE_MODEL
uint32_t recorder_page_host_read32(uint32_t addr);
void recorder_page_host_write32(uint32_t addr, uint32_t value);
void recorder_page_host_write8(uint32_t addr, uint8_t value);
uint32_t recorder_page_host_irq_save(void);
void recorder_page_host_irq_restore(uint32_t pm);
#define RD recorder_page_host_read32
#define WR recorder_page_host_write32
#define W8 recorder_page_host_write8
#define irq_save recorder_page_host_irq_save
#define irq_restore recorder_page_host_irq_restore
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

static inline uint32_t base(uint32_t b)
{
#ifdef PAGE_MEASURE
    __asm volatile("" : "+r"(b));
#endif
    return b;
}

static bool cs_level(uint32_t b, uint32_t want)
{
    return !(((RD(b+0x10u) ^ want) | (RD(b+0x14u) ^ want)) & CS);
}

/* No flag clearing or peripheral reconfiguration. DMA channels 4/5 may
 * retain EN with zero count after a completed resident read. */
static bool guarded(void)
{
    uint32_t b = base(RCC);
    if (!(RD(b+0x34u) & RD(b+0x38u) & 1u) || !(RD(b+0x3cu) & (1u<<14)))
        return false;
    b = base(GPIO);
    if ((RD(b) & 0xffu) != 0x6au || (RD(b+4u) & 15u) ||
        (RD(b+0x20u) & 0xfffu) != 0x998u || !cs_level(b, CS)) return false;
    b = base(SPI);
    if ((RD(b) & 0xffffu) != 0x0347u || (RD(b+4u) & 0xf7u) ||
        (RD(b+0x1cu) & 0x0c00u) || (RD(b+8u) & SR_IDLE) != 2u) return false;
    b = base(DMA);
    const uint32_t c4 = RD(b+0x44u), c5 = RD(b+0x58u);
    return !(((c4 | c5) & 0x402eu) || ((c4 & 1u) && RD(b+0x48u)) ||
             ((c5 & 1u) && RD(b+0x5cu)) || (RD(b) & 0x88000u) ||
             (RD(0xe000e200u) & (1u<<11)));
}

/* Bound each edge and the total slow-path polls independently of clock(). */
static bool wait_sr(uint32_t mask, uint32_t value, unsigned *misses)
{
    for (unsigned i = 0; i < 24u; ++i) {
        const uint32_t sr = RD(SR);
        if (sr & SR_ERRORS) break;
        if ((sr & mask) == value) return true;
        if (!*misses) break;
        --*misses;
    }
    return false;
}

static int xfer(uint8_t tx, unsigned *misses)
{
    if (!wait_sr(2u, 2u, misses)) return REC_PAGE_GUARD;
    W8(DR, tx);
    if (!wait_sr(1u, 1u, misses)) return REC_PAGE_GUARD;
    return (uint8_t)RD(DR); /* Stock byte write, word read. */
}

static bool gap(recorder_page_t *p)
{
    const uint32_t start = p->clock();
    for (unsigned i = 0; i < 64u; ++i) {
        const uint32_t elapsed = p->clock() - start;
        if (elapsed >= 48u) return elapsed < UINT32_C(0x80000000);
    }
    return false;
}

/* All opcodes and lengths are private. READ without out compares a whole
 * page (expect[0..n) followed by FF); PP sends exactly n bytes. Status and
 * ID frames pack their result big-endian. POLL is SR1 with the tighter of
 * the frame budget and the remaining PP-to-ready budget. */
static int frame(recorder_page_t *p, uint8_t op, uint32_t addr,
                 uint8_t *out, const uint8_t *expect, unsigned n)
{
    const bool spaced = gap(p);
    const uint32_t pm = irq_save();
    int r = REC_PAGE_BLOCKED;
    if (pm || !guarded()) goto done;
    r = REC_PAGE_GUARD;
    if (!spaced) goto done;

    const uint32_t start = p->clock();
    uint32_t budget = FRAME_CYCLES;
    if (op == POLL) {
        const uint32_t elapsed = start - p->pp_end;
        if (elapsed >= WIP_CYCLES) goto done;
        if (WIP_CYCLES - elapsed < budget) budget = WIP_CYCLES - elapsed;
    }

    const uint32_t gpio = base(GPIO);
    WR(gpio+0x28u, CS);
    unsigned misses = 512u;
    const bool asserted = cs_level(gpio, 0);
    const bool addressed = op == PP || op == READ;
    bool ok = asserted && xfer(op == POLL ? SR1 : op, &misses) >= 0;
    if (addressed)
        for (int shift = 16; shift >= 0 && ok; shift -= 8)
            ok = xfer((uint8_t)(addr >> shift), &misses) >= 0;
    r = 0;
    const unsigned count = op == READ && !out ? RS_PAGE_SIZE : n;
    for (unsigned i = 0; ok && i < count; ++i) {
        if (!(i & 7u) && (uint32_t)(p->clock() - start) >= budget) {
            ok = false;
            break;
        }
        const int v = xfer(op == PP ? expect[i] : 0xffu, &misses);
        if (v < 0) ok = false;
        else if (out) out[i] = (uint8_t)v;
        else if (op == READ) {
            if (v != (i < n ? expect[i] : 0xff)) r = REC_PAGE_MISMATCH;
        } else if (op != PP) r = (r << 8) | v;
    }

    /* Even on a time/byte failure, make one bounded idle check and release.
     * Never clear an SPI error or claim idle if the physical CS is wrong. */
    unsigned cleanup = 24u;
    const bool idle = wait_sr(SR_IDLE, 2u, &cleanup);
    if (op == PP) p->pp_end = p->clock(); /* At the closing edge, before IRQs. */
    WR(gpio+0x18u, CS);
    const bool released = cs_level(gpio, CS);
    const uint32_t end = p->clock();
    if (!asserted || !idle || !released) r = REC_PAGE_BLOCKED;
    else if (!ok || end - start >= budget) r = REC_PAGE_GUARD;
done:
    irq_restore(pm);
    return r;
}

static int status(recorder_page_t *p, uint8_t op, unsigned unsafe)
{
    const int r = frame(p, op, 0, 0, 0, 1);
    return r <= 0 ? r : (r & unsafe) ? REC_PAGE_BLOCKED : REC_PAGE_GUARD;
}

static int sr2_cr(recorder_page_t *p)
{
    const int r = status(p, SR2, 0x80u);
    return r ? r : status(p, CR, 0);
}

static recorder_page_result_t latch(recorder_page_t *p, int r)
{
    return (recorder_page_result_t)(p->fault = (int8_t)r);
}

static int qualify(recorder_page_t *p)
{
    int r = status(p, SR1, 3u);
    if (r) return r;
    r = frame(p, JEDEC, 0, 0, 0, 3);
    if (r < 0) return r;
    return r == 0x852015 ? sr2_cr(p) : REC_PAGE_UNKNOWN;
}

PAGE_API(probe)(recorder_page_t *p, uint32_t (*clock)(void))
{
    if (!p) return REC_PAGE_GUARD;
    if (p->fault) return p->fault;
    if (!clock) return REC_PAGE_GUARD;
    p->clock = clock;
    return latch(p, qualify(p));
}

PAGE_API(read)(recorder_page_t *p, uint32_t addr, uint8_t *out, unsigned len)
{
    if (!p) return REC_PAGE_GUARD;
    if (p->fault) return p->fault;
    if (!p->clock || !out || !len || len > RS_PAGE_SIZE ||
        (addr - RS_SLOT_BASE > RS_SLOT_END - RS_SLOT_BASE - len &&
         addr - FMP3_BASE > FMP3_SIZE - len)) return REC_PAGE_GUARD;
    const int r = qualify(p);
    return latch(p, r ? r : frame(p, READ, addr, out, 0, len));
}

static bool writable(uint32_t addr, const uint8_t *data, unsigned len)
{
    if (!data || !len || len > RS_PAGE_SIZE || (addr & (RS_PAGE_SIZE - 1u))) return false;
    if (addr == RS_MANIFEST_ADDR) return len == RS_MANIFEST_SIZE;
    if (addr - RS_DESCRIPTOR_BASE < RS_EXTENT_COUNT * RS_DESCRIPTOR_STRIDE)
        return len == ((addr - RS_DESCRIPTOR_BASE) & RS_META_OFFSET ? RS_META_SIZE : RS_INTENT_SIZE);
    const uint32_t off = addr - RS_PAYLOAD_BASE;
    if (off < RS_EXTENT_COUNT * RS_EXTENT_SIZE) {
        const uint32_t in = off & (RS_EXTENT_SIZE - 1u);
        if (in != RS_COMMIT_OFFSET) return in <= RS_PAYLOAD_MAX - len;
    } else if (addr != RS_MANIFEST_COMMIT) return false;
    return len == 1u && *data == RS_COMMIT_VALUE;
}

static int write_page(recorder_page_t *p, uint32_t addr, const uint8_t *data, unsigned len)
{
    int r = qualify(p);
    if (!r) r = frame(p, READ, addr, 0, 0, 0);
    if (r) return r;

    /* Once WREN is attempted any failure until exact idle is proven blocks
     * handoff. Raising CS on a short PP may program a prefix. No WRDI/retry. */
    if (frame(p, WREN, 0, 0, 0, 0) || frame(p, SR1, 0, 0, 0, 1) != 2 ||
        frame(p, PP, addr, 0, data, len)) return REC_PAGE_BLOCKED;
    for (unsigned i = 0; i < 1024u; ++i) {
        r = frame(p, POLL, 0, 0, 0, 1);
        if (!r) {
            if (sr2_cr(p)) break;
            return frame(p, READ, addr, 0, data, len);
        }
        if (r != 1 && r != 3) break;
    }
    return REC_PAGE_BLOCKED;
}

PAGE_API(program)(recorder_page_t *p, uint32_t addr, const uint8_t *data, unsigned len)
{
    if (!p) return REC_PAGE_GUARD;
    if (p->fault) return p->fault;
    if (!p->clock || !writable(addr, data, len)) return REC_PAGE_GUARD;
    return latch(p, write_page(p, addr, data, len));
}
#endif

#ifndef PAGE_MODEL
/* Unconditional refusal even in the sizing build. No path from a public
 * entry to the local MMIO implementation. No application entry point. */
recorder_page_result_t recorder_page_probe(recorder_page_t *p, uint32_t (*clock)(void))
{
    (void)p; (void)clock;
    return REC_PAGE_GUARD;
}

recorder_page_result_t recorder_page_read(recorder_page_t *p, uint32_t addr,
                                          uint8_t *out, unsigned len)
{
    (void)p; (void)addr; (void)out; (void)len;
    return REC_PAGE_GUARD;
}

recorder_page_result_t recorder_page_program(recorder_page_t *p, uint32_t addr,
                                             const uint8_t *data, unsigned len)
{
    (void)p; (void)addr; (void)data; (void)len;
    return REC_PAGE_GUARD;
}
#endif
