/* Stock Fusion v7.0.0 / PY32F071 SPI2, as exercised by T5. No peripheral
 * reconfiguration. The only NOR mutations sent are WREN and page program. */
#include "recorder_wire.h"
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
#define PP_SLICE 16u
#define PP_CYCLES 48000u
#define WIP_CYCLES 240000u

_Static_assert(REC_WIRE_S4_BASE == RS_SLOT_BASE && REC_WIRE_S4_END == RS_SLOT_END &&
               REC_WIRE_MANIFEST_BASE == RS_MANIFEST_ADDR &&
               REC_WIRE_MANIFEST_COMMIT == RS_MANIFEST_COMMIT &&
               REC_WIRE_DESC_BASE == RS_DESCRIPTOR_BASE &&
               REC_WIRE_DESC_STRIDE == RS_DESCRIPTOR_STRIDE && RS_INTENT_OFFSET == 0 &&
               REC_WIRE_META_OFFSET == RS_META_OFFSET &&
               REC_WIRE_PAYLOAD_BASE == RS_PAYLOAD_BASE &&
               REC_WIRE_PAYLOAD_STRIDE == RS_EXTENT_SIZE &&
               REC_WIRE_COMMIT_OFFSET == RS_COMMIT_OFFSET &&
               REC_WIRE_CLIPS == RS_EXTENT_COUNT && REC_WIRE_PAYLOAD_MAX == RS_PAYLOAD_MAX &&
               REC_WIRE_PAGE == RS_PAGE_SIZE && REC_WIRE_COMMIT == RS_COMMIT_VALUE &&
               REC_WIRE_MANIFEST_SIZE == RS_MANIFEST_SIZE &&
               REC_WIRE_INTENT_SIZE == RS_INTENT_SIZE &&
               REC_WIRE_METADATA_SIZE == RS_META_SIZE,
               "S4 wire whitelist disagrees with the store format");
_Static_assert(REC_WIRE_DESC_BASE + REC_WIRE_DESC_STRIDE * REC_WIRE_CLIPS ==
               REC_WIRE_MANIFEST_END && REC_WIRE_MANIFEST_END == REC_WIRE_PAYLOAD_BASE &&
               REC_WIRE_PAYLOAD_BASE + REC_WIRE_PAYLOAD_STRIDE * REC_WIRE_CLIPS ==
               RS_TAIL_BASE && REC_WIRE_PAYLOAD_MAX <= REC_WIRE_COMMIT_OFFSET,
               "S4 wire write regions overlap or leave reserved extents");

#ifdef HOST_TEST
uint32_t recorder_wire_host_read32(uint32_t addr);
void recorder_wire_host_write32(uint32_t addr, uint32_t value);
void recorder_wire_host_write8(uint32_t addr, uint8_t value);
uint32_t recorder_wire_host_irq_save(void);
void recorder_wire_host_irq_restore(uint32_t pm);
#define RD recorder_wire_host_read32
#define WR recorder_wire_host_write32
#define W8 recorder_wire_host_write8
#define irq_save recorder_wire_host_irq_save
#define irq_restore recorder_wire_host_irq_restore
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
#ifndef HOST_TEST
    __asm volatile("" : "+r"(b));
#endif
    return b;
}

/* Check stock state at the start of every transaction/slice, including the
 * residual DMA state after a completed resident read. Never clear flags. */
static bool guarded(uint32_t level)
{
    uint32_t b = base(RCC);
    if (!(RD(b+0x34u) & RD(b+0x38u) & 1u) || !(RD(b+0x3cu) & (1u<<14)))
        return false;
    b = base(GPIO);
    if ((RD(b) & 0xffu) != 0x6au || (RD(b+4u) & 15u) ||
        (RD(b+0x20u) & 0xfffu) != 0x998u ||
        (((RD(b+0x10u)^level) | (RD(b+0x14u)^level)) & CS)) return false;
    b = base(SPI);
    if ((RD(b) & 0xffffu) != 0x0347u || (RD(b+4u) & 0xf7u) ||
        (RD(b+0x1cu) & 0x0c00u) || (RD(b+8u) & SR_IDLE) != 2u) return false;
    b = base(DMA);
    const uint32_t c4 = RD(b+0x44u), c5 = RD(b+0x58u);
    return !(((c4 | c5) & 0x402eu) || ((c4 & 1u) && RD(b+0x48u)) ||
             ((c5 & 1u) && RD(b+0x5cu)) || (RD(b) & 0x88000u) ||
             (RD(0xe000e200u) & (1u<<11)));
}

static bool wait_sr(uint32_t mask, uint32_t value)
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
    if (!wait_sr(2u, 2u)) return REC_WIRE_GUARD;
    W8(DR, tx);
    if (!wait_sr(1u, 1u)) return REC_WIRE_GUARD;
    return (uint8_t)RD(DR); /* Stock byte write, word read. */
}

static bool gap(recorder_wire_t *w)
{
    const uint32_t start = w->clock();
    for (unsigned i = 0; i < 64u; ++i) {
        const uint32_t elapsed = w->clock() - start;
        if (elapsed >= PP_CYCLES) return false;
        if (elapsed >= 48u) return true;
    }
    return false;
}

static bool header(uint8_t op, uint32_t addr)
{
    if (xfer(op) < 0) return false;
    if (op == 0x03u || op == 0x02u)
        for (int shift = 16; shift >= 0; shift -= 8)
            if (xfer((uint8_t)(addr >> shift)) < 0) return false;
    return true;
}

/* Called masked. Never report a safe idle bus merely because SPI SR is
 * idle: require the actual chip-select input and output levels too. */
static bool leave(uint32_t pm, bool keep_cs)
{
    const bool idle = wait_sr(SR_IDLE, 2u);
    if (!keep_cs || !idle) WR(GPIO+0x18u, CS);
    const uint32_t level = keep_cs && idle ? 0u : CS;
    const bool ok = idle && !(((RD(GPIO+0x10u)^level) | (RD(GPIO+0x14u)^level)) & CS);
    if (!ok && keep_cs && idle) WR(GPIO+0x18u, CS);
    irq_restore(pm);
    return ok;
}

/* Closed frames only. Status/ID bytes pack into a nonnegative result. */
static int frame(recorder_wire_t *w, uint8_t op, uint32_t addr, uint8_t *out,
                 unsigned n)
{
    if (!gap(w)) return REC_WIRE_GUARD;
    const uint32_t pm = irq_save();
    if (pm || !guarded(CS)) {
        irq_restore(pm);
        return REC_WIRE_BLOCKED; /* ownership/idle could not be established */
    }
    WR(GPIO+0x28u, CS);
    int r = header(op, addr) ? 0 : REC_WIRE_GUARD;
    for (unsigned i = 0; r >= 0 && i < n; ++i) {
        const int v = xfer(0xffu);
        if (v < 0) r = v;
        else if (out) out[i] = (uint8_t)v;
        else r = (r << 8) | v;
    }
    return leave(pm, false) ? r : REC_WIRE_BLOCKED;
}

static int status(recorder_wire_t *w, uint8_t op, unsigned unsafe)
{
    const int r = frame(w, op, 0, 0, 1);
    if (r <= 0) return r;
    return (r & unsafe) ? REC_WIRE_BLOCKED : REC_WIRE_GUARD;
}

enum {
    PRE_SR1 = 1, PRE_SR2, PRE_CR, BLANK, WREN, WEL, PP_START, PP_MORE,
    WIP, POST_SR2, POST_CR, VERIFY
};

static recorder_wire_result_t fail(recorder_wire_t *w, int r)
{
    return (recorder_wire_result_t)(w->phase = (int8_t)r);
}

static recorder_wire_result_t available(recorder_wire_t *w)
{
    if (!w) return REC_WIRE_GUARD;
    return w->phase > 0 ? REC_WIRE_MORE : (recorder_wire_result_t)w->phase;
}

recorder_wire_result_t recorder_wire_probe(recorder_wire_t *w, uint32_t (*clock)(void))
{
    int r = available(w);
    if (r) return r;
    if (!clock) return REC_WIRE_GUARD;
    w->clock = clock;
    r = status(w, 0x05u, 3u);
    if (!r) {
        r = frame(w, 0x9fu, 0, 0, 3);
        if (r >= 0) r = r == 0x852015 ? 0 : REC_WIRE_UNKNOWN;
    }
    if (!r) r = status(w, 0x35u, 0x80u);
    if (!r) r = status(w, 0x15u, 0);
    return fail(w, r);
}

recorder_wire_result_t recorder_wire_read(recorder_wire_t *w, uint32_t addr,
                                          uint8_t *out, unsigned len)
{
    int r = available(w);
    if (r) return r;
    if (!w->clock || !out || !len || len > REC_WIRE_CHUNK ||
        (addr - REC_WIRE_S4_BASE > REC_WIRE_S4_END - REC_WIRE_S4_BASE - len &&
         addr - 0x100000u > 0x2000u - len))
        return REC_WIRE_GUARD;
    r = frame(w, 0x03u, addr, out, len);
    return fail(w, r);
}

bool recorder_wire_cs_held(const recorder_wire_t *w)
{
    return w && w->phase == PP_MORE;
}

recorder_wire_result_t recorder_wire_abort(recorder_wire_t *w)
{
    if (!w) return REC_WIRE_GUARD;
    if (w->phase <= 0) return (recorder_wire_result_t)w->phase;
    if (recorder_wire_cs_held(w)) {
        const uint32_t pm = irq_save();
        (void)leave(pm, false);
    }
    return fail(w, w->phase >= WREN && w->phase <= POST_CR ?
                   REC_WIRE_BLOCKED : REC_WIRE_GUARD);
}

static const uint8_t commit = REC_WIRE_COMMIT;

recorder_wire_result_t recorder_wire_program_begin(recorder_wire_t *w,
    recorder_wire_region_t region, unsigned slot, unsigned offset,
    const uint8_t *data, unsigned len)
{
    const int r = available(w);
    if (r) return r;
    if (!w->clock || slot >= REC_WIRE_CLIPS || (offset && region != REC_WIRE_PAYLOAD))
        return REC_WIRE_GUARD;
    uint32_t addr = REC_WIRE_DESC_BASE + REC_WIRE_DESC_STRIDE * slot;
    unsigned required = len;
    switch (region) {
    case REC_WIRE_MANIFEST:
    case REC_WIRE_SEAL_MANIFEST:
        if (slot) return REC_WIRE_GUARD;
        addr = REC_WIRE_MANIFEST_BASE;
        if (region == REC_WIRE_SEAL_MANIFEST) addr = REC_WIRE_MANIFEST_COMMIT;
        required = REC_WIRE_MANIFEST_SIZE;
        break;
    case REC_WIRE_INTENT:
        required = REC_WIRE_INTENT_SIZE;
        break;
    case REC_WIRE_METADATA:
        addr += REC_WIRE_META_OFFSET;
        required = REC_WIRE_METADATA_SIZE;
        break;
    case REC_WIRE_PAYLOAD:
        if (!len || len > REC_WIRE_PAGE || (offset & (REC_WIRE_PAGE - 1u)) ||
            offset > REC_WIRE_PAYLOAD_MAX - len) return REC_WIRE_GUARD;
        addr = REC_WIRE_PAYLOAD_BASE + REC_WIRE_PAYLOAD_STRIDE * slot + offset;
        break;
    case REC_WIRE_SEAL_CLIP:
        addr = REC_WIRE_PAYLOAD_BASE + REC_WIRE_PAYLOAD_STRIDE * slot + REC_WIRE_COMMIT_OFFSET;
        break;
    default:
        return REC_WIRE_GUARD;
    }
    if (region == REC_WIRE_SEAL_CLIP || region == REC_WIRE_SEAL_MANIFEST) {
        if (data || len) return REC_WIRE_GUARD;
        data = &commit;
        len = 1;
    } else if (!data || len != required) return REC_WIRE_GUARD;
    w->data = data;
    w->addr = addr;
    w->len = (uint16_t)len;
    w->pos = 0;
    w->phase = PRE_SR1;
    return REC_WIRE_MORE;
}

static int check_chunk(recorder_wire_t *w)
{
    uint8_t buf[REC_WIRE_CHUNK];
    const int r = frame(w, 0x03u, w->addr+w->pos, buf, sizeof buf);
    if (r) return r;
    for (unsigned i = 0; i < sizeof buf; ++i) {
        const unsigned pos = w->pos+i;
        const uint8_t expected = w->phase == VERIFY && pos < w->len ? w->data[pos] : 0xffu;
        if (buf[i] != expected) return REC_WIRE_MISMATCH;
    }
    w->pos += sizeof buf;
    return 0;
}

static int pp_slice(recorder_wire_t *w)
{
    const bool first = w->phase == PP_START;
    if (first) {
        if (!gap(w)) return REC_WIRE_BLOCKED;
        w->since = w->clock();
    }
    const uint32_t pm = irq_save();
    bool ok = !pm && guarded(first ? CS : 0);
    if (first && !ok) {
        irq_restore(pm);
        return REC_WIRE_BLOCKED;
    }
    if (first) {
        WR(GPIO+0x28u, CS);
        ok = header(0x02u, w->addr);
    }
    ok = ok && (uint32_t)(w->clock() - w->since) < PP_CYCLES;
    for (unsigned n = 0; ok && n < PP_SLICE && w->pos < w->len; ++n)
        ok = xfer(w->data[w->pos++]) >= 0;
    ok = ok && (uint32_t)(w->clock() - w->since) < PP_CYCLES;
    const bool keep_cs = ok && w->pos < w->len;
    if (!leave(pm, keep_cs) || !ok) return REC_WIRE_BLOCKED;
    if (keep_cs) w->phase = PP_MORE;
    else {
        w->since = w->clock();
        w->polls = w->pos = 0;
        w->phase = WIP;
    }
    return REC_WIRE_MORE;
}

recorder_wire_result_t recorder_wire_program_step(recorder_wire_t *w)
{
    const int state = available(w);
    if (state != REC_WIRE_MORE) return state;
    int r = 0;
    switch (w->phase) {
    case PRE_SR1: r = status(w, 0x05u, 3u); break;
    case PRE_SR2: r = status(w, 0x35u, 0x80u); break;
    case PRE_CR: r = status(w, 0x15u, 0); break;
    case BLANK:
    case VERIFY:
        r = check_chunk(w);
        if (r) break;
        if (w->pos < REC_WIRE_PAGE) return REC_WIRE_MORE;
        if (w->phase == VERIFY) return fail(w, REC_WIRE_OK);
        w->pos = 0;
        break;
    case WREN:
        r = frame(w, 0x06u, 0, 0, 0);
        break;
    case WEL:
        if (frame(w, 0x05u, 0, 0, 1) != 2) r = REC_WIRE_BLOCKED;
        break;
    case PP_START:
    case PP_MORE:
        r = pp_slice(w);
        if (r == REC_WIRE_MORE) return REC_WIRE_MORE;
        break;
    case WIP:
        r = REC_WIRE_BLOCKED;
        if (++w->polls <= 1024u && (uint32_t)(w->clock() - w->since) < WIP_CYCLES) {
            const int sr = frame(w, 0x05u, 0, 0, 1);
            if (sr >= 0 && sr <= 3 && (sr & 1)) return REC_WIRE_MORE;
            if (!sr) r = 0; /* A fast PP need not expose WIP=1. */
        }
        break;
    case POST_SR2: r = status(w, 0x35u, 0x80u); break;
    case POST_CR: r = status(w, 0x15u, 0); break;
    default: return fail(w, REC_WIRE_BLOCKED);
    }
    /* After WREN might have reached the device, no recovery commands and no
     * retry. Until ready was proven, any failed frame leaves ownership unsafe. */
    if (r) return fail(w, w->phase >= WREN && w->phase <= POST_CR ? REC_WIRE_BLOCKED : r);
    ++w->phase;
    return REC_WIRE_MORE;
}
