/* Stock Fusion v7.0.0 read-only fixed-clip Library for VRM1 slots S1–S4.
 * Legacy S3 VR51 playback remains in LOUD. No resident flash/DMA calls,
 * writes to NOR, or calls into the Record app. */
#include "recorder_store.h"
#include "adpcm.h"

#ifndef LIBRARY_FIXED
#error "Build this entry only with LIBRARY_FIXED"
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

static void draw(const app_api_t *a, const char *state, uint32_t label, unsigned gain);

static _Noreturn __attribute__((noinline)) void blocked(const app_api_t *a, const char *why)
{
    /* LCD SPI1 only; no key polling, NOR reset, or return to the loader. */
    draw(a, why, 0, 0);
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

/* Private commands are exclusively READ, RDSR1, RDSR2 and RDID. The only
 * addressed caller authorizes an aligned, complete 256-byte read. */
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
    const unsigned prefix = op == READ ? 3u : 0u;
    const unsigned n = prefix + (op == READ ? T5_BLOCK_SIZE : op == JEDEC ? 3u : 1u);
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
        frame(a, SR2, 0, 0) != 0) blocked(a, "RESET");
}

bool library_read_page(library_reader_t *r, uint32_t addr, uint8_t *out)
{
    if (r->cancelled || r->failed || (addr & (T5_BLOCK_SIZE-1u)) ||
        addr - RS_FIXED_FIRST_SLOT >= RS_FIXED_SLOT_COUNT * RS_FIXED_SLOT_SIZE) return false;
    /* A key poll can neither interrupt a selected frame nor run with IRQs
     * masked. The first poll of a pass follows explicit NOR qualification. */
    if (!(r->pages++ & 7u) && r->api->get_key() == APP_KEY_EXIT) {
        r->cancelled = true;
        return false;
    }
    if (frame(r->api, READ, addr, out) >= 0) return true;
    r->failed = true;
    require_ready(r->api);
    return false;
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

static uint32_t gain_q8(const app_api_t *a, const uint8_t *clip,
                        const uint16_t *steps, unsigned gain)
{
    if (gain == 1u || gain == 8u) return gain << 8;
    adpcm_t codec;
    codec.step_tab = steps;
    codec.pred = codec.step_idx = 0;
    uint32_t peak = 0;
    for (unsigned i = 0; i < T5_SAMPLES; ++i) {
        int32_t s = sample(&codec, clip, i);
        uint32_t mag = (uint32_t)(s < 0 ? -s : s);
        if (mag > peak) peak = mag;
    }
    if (peak * gain <= 2047u) return gain << 8;
    if (peak >= 2048u) return 256u;
    return (uint32_t)a->uidivmod(2047u << 8, peak);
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

#define PERIOD 6000u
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
        if (late >= 0) return (uint32_t)late <= 3000u;
    }
    return false;
}

static bool play(const app_api_t *a, const uint8_t *clip, const uint16_t *steps, uint32_t q8)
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
    adpcm_t codec;
    codec.step_tab = steps;
    codec.pred = codec.step_idx = 0;
    bool ok = true;
    for (unsigned i = 0; i < T5_SAMPLES; ++i) {
        const uint32_t v = amplified(sample(&codec, clip, i), (int32_t)q8);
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

#define FREQ_MASK 0x7ffffffu
_Static_assert(RS_EXTENT_COUNT == 7 && RS_FREQ_LIMIT <= FREQ_MASK &&
               RS_FIXED_SLOT_COUNT <= 4, "directory entry packing");

static uint32_t slot_base(unsigned id)
{
    return RS_FIXED_FIRST_SLOT + (id >> 3) * RS_FIXED_SLOT_SIZE;
}

typedef struct { uint32_t label, crc; } entry_t;
typedef struct {
    entry_t list[RS_FIXED_SLOT_COUNT * RS_EXTENT_COUNT];
    _Alignas(4) uint8_t page[T5_BLOCK_SIZE];
    uint8_t clip[T5_PAYLOAD_SIZE];
    uint16_t steps[89];
} library_t;

static void draw(const app_api_t *a, const char *state, uint32_t label, unsigned gain)
{
    a->display_clear();
    if (label) {
        unsigned id = label >> 27;
        char slot[] = {'S',(char)('1' + (id >> 3)),' ',(char)('1' + (id & 7u)),0};
        char g[] = {(char)('0' + gain),'X',0};
        a->draw_frequency(label & FREQ_MASK, 0, 0);
        a->print_bold(slot, 0, 127, 2);
        a->print_bold(gain == 8u ? "LOUD (8X)" : g, 0, 127, 4);
    }
    a->print_bold(state, 0, 127, 3);
    a->blit_page(8u);
}

static bool load(library_reader_t *r, library_t *lib, unsigned id, t5_metadata_t *meta)
{
    return rs_fixed_load(r, lib->page, slot_base(id), id & 7u, lib->clip, meta);
}

__attribute__((noinline))
static void worker(const app_api_t *a)
{
    library_t lib;
    library_reader_t r = {.api = a};
    require_ready(a);
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) goto done;
    draw(a, "SCAN", 0, 0);
    unsigned count = 0;
    /* Sequence is per slot, so browse descending slots, newest in each. */
    for (unsigned slot = RS_FIXED_SLOT_COUNT; slot; ) {
        const unsigned first = --slot << 3;
        if (rs_fixed_anchors(&r, lib.page, slot_base(first))) {
            for (unsigned i = RS_EXTENT_COUNT; i; ) {
                const unsigned id = first | --i;
                t5_metadata_t meta;
                if (load(&r, &lib, id, &meta)) {
                    lib.list[count].label = meta.freq_10hz | (id << 27);
                    lib.list[count++].crc = meta.payload_crc32;
                }
                if (r.cancelled || r.failed) break;
            }
        }
        if (r.cancelled || r.failed) break;
    }
    if (r.cancelled) goto done;
    if (r.failed) count = 0;
    expand_steps(lib.steps);
    unsigned sel = 0, gain = 1;
    const char *state = count ? "READY" : "NO CLIP";
    while (true) {
        const uint32_t label = count ? lib.list[sel].label : 0;
        if (state) draw(a, state, label, gain);
        state = 0;
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) goto done;
        if (key != prev && count) {
            state = "READY";
            if (key == APP_KEY_F) gain = gain == 8u ? 1u : gain << 1;
            else if (key == APP_KEY_UP && sel) --sel;
            else if (key == APP_KEY_DOWN && sel + 1u < count) ++sel;
            else if (key == APP_KEY_MENU) {
                const unsigned id = label >> 27;
                t5_metadata_t m;
                r.pages = 0;
                require_ready(a);
                const bool valid = rs_fixed_anchors(&r, lib.page, slot_base(id)) &&
                    load(&r, &lib, id, &m) && m.freq_10hz == (label & FREQ_MASK) &&
                    m.payload_crc32 == lib.list[sel].crc;
                if (r.cancelled) goto done;
                state = "FAILED";
                if (valid) {
                    if (a->get_key() == APP_KEY_EXIT) goto done;
                    if (play(a, lib.clip, lib.steps, gain_q8(a, lib.clip, lib.steps, gain)))
                        state = "PLAY OK";
                }
            } else state = 0;
        }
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
        API_FIELD(sys_stack_free_now), API_FIELD(draw_frequency), API_FIELD(audio_path),
        API_FIELD(set_af), API_FIELD(uidivmod)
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
        draw(a, "LOW RAM", 0, 0);
        a->delay_ms(1500u);
        return;
    }
    worker(a);
}
