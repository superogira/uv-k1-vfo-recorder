/* Standalone read-only player, for stock Fusion v7.0.0.
 * Default build: S3 LOUD reader (t5_record.c + adpcm.c).
 * LIBRARY_FULL_DRAFT: adds S4 browsing and bounded, checked chunk playback
 * (also link recorder_store.c). Do not package the draft unless it fits the
 * stock linker and its playback limitations are accepted. Neither build has
 * a NOR program/erase path or requires the Record app to be running.
 */
#include "t5_record.h"
#include "adpcm.h"
#ifdef LIBRARY_FULL_DRAFT
#include "recorder_store.h"
#endif

#define PERIOD 6000u
#define MAX_LATE 3000u
#ifdef LIBRARY_FULL_DRAFT
#define MIN_STACK 3904u
#else
#define MIN_STACK 3456u
#endif
#define DACEN (1u << 29)
#define PA4_MASK (3u << 8)
#define IOPENR 0x40021034u
#define AHBENR 0x40021038u
#define APBENR1 0x4002103cu
#define APBENR2 0x40021040u
#define DMA_CCR1 0x40020008u
#define DMA_CCR3 0x40020030u
#define TIM6_CR1 0x40001000u
#define ADC_CR2 0x40012408u
#define GPIO_MODER 0x50000000u
#define DAC_CR 0x40007400u
#define DAC_DHR 0x40007408u

#ifdef HOST_TEST
uint32_t host_read_reg(uint32_t addr);
void host_write_reg(uint32_t addr, uint32_t value);
#define RD(addr) host_read_reg(addr)
#define WR(addr, value) host_write_reg(addr, value)
#else
#define RD(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define WR(addr, value) (*(volatile uint32_t *)(uintptr_t)(addr) = (value))
#endif

#if !defined(LIBRARY_FULL_DRAFT) || defined(HOST_TEST)
static const uint16_t steps[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
    73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
    449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
    2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
    7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
    24623,27086,29794,32767
};
static const int8_t indices[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};
#endif
#ifdef LIBRARY_FULL_DRAFT
/* Exact IMA table: starting at 7, the next step through index 87 is
 * step + floor(step/10) + a one-bit correction. Index 88 is capped. */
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
#endif

typedef struct { uint32_t clock, pin, dhr; } dac_snapshot_t;

/* Unchanged ownership guard/restoration from the radio-tested T5B. */
static bool dac_claim(dac_snapshot_t *s)
{
    if (!(RD(IOPENR) & 1u) || !(RD(APBENR2) & (1u << 9))) return false;
    if ((RD(ADC_CR2) & 0x000e0903u) != 0x000e0001u) return false;
    if ((RD(AHBENR) & 1u) && ((RD(DMA_CCR1) | RD(DMA_CCR3)) & 1u)) return false;
    s->clock = RD(APBENR1) & DACEN;
    if ((RD(APBENR1) & 16u) && (RD(TIM6_CR1) & 1u)) return false;
    if (!s->clock) WR(APBENR1, RD(APBENR1) | DACEN);
    if (!(RD(APBENR1) & DACEN)) return false;
    if (RD(DAC_CR) != 0u) {
        if (!s->clock) WR(APBENR1, RD(APBENR1) & ~DACEN);
        return false;
    }
    s->pin = RD(GPIO_MODER) & PA4_MASK;
    s->dhr = RD(DAC_DHR) & 4095u;
    return true;
}

static void dac_release(const dac_snapshot_t *s)
{
    WR(DAC_CR, 0);
    WR(DAC_DHR, s->dhr);
    WR(GPIO_MODER, (RD(GPIO_MODER) & ~PA4_MASK) | s->pin);
    if (!s->clock) WR(APBENR1, RD(APBENR1) & ~DACEN);
}

static bool wait_slot(const app_api_t *a, uint32_t deadline)
{
    for (unsigned tries = 0; tries < 20000u; ++tries) {
        const int32_t late = (int32_t)(a->cycles_48mhz() - deadline);
        if (late >= 0) return (uint32_t)late <= MAX_LATE;
    }
    return false;
}

static int32_t sample(adpcm_t *codec, const uint8_t *clip, unsigned i)
{
#ifdef LIBRARY_FULL_DRAFT
    /* Exactly the ADPCM decoder's signed output. The predictor is clipped
     * before its rounded 12-bit conversion (only upper rail can overflow). */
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
#else
    return (int32_t)adpcm_decode(codec, (uint8_t)(clip[i >> 1] >> ((i & 1u) * 4u))) - 2048;
#endif
}

/* Same decoded-peak limiter as T5B for 1/2/4x: no dependence on ADC P-P. */
static uint32_t peak_chunk(adpcm_t *codec, const uint8_t *clip, unsigned n,
                           uint32_t peak)
{
    for (unsigned i = 0; i < n; ++i) {
        const int32_t v = sample(codec, clip, i);
        const uint32_t mag = (uint32_t)(v < 0 ? -v : v);
        if (mag > peak) peak = mag;
    }
    return peak;
}

static uint32_t gain_q8(const app_api_t *a, uint32_t peak, unsigned gain)
{
    const uint32_t want = (uint32_t)gain << 8;
    /* 8x is the LOUD curve, not the uniform gain limiter. */
#ifdef LIBRARY_FULL_DRAFT
    if (gain == 8u || gain == 1u || peak * gain <= 2047u) return want;
#else
    if (gain == 8u || gain == 1u || peak * want <= (2047u << 8)) return want;
#endif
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
    /* Cortex-M GCC uses an arithmetic shift for this signed product. */
    v = 2048 + ((v * q8) >> 8);
    return (uint32_t)(v < 0 ? 0 : v > 4095 ? 4095 : v);
}

/* A complete, explicit audio segment; never perform reads, key scans or UI
 * calls inside this paced loop. Keep ADPCM state across segments. A deadline
 * error aborts playback, never skips a sample or silently resets the clock.
 * At the clean end we mute and restore exactly as T5B before other work. */
static bool play_chunk(const app_api_t *a, adpcm_t *codec, const uint8_t *clip,
                       unsigned n, uint32_t q8)
{
    dac_snapshot_t s;
    if (!dac_claim(&s)) return false;
    a->audio_path(false);
    a->set_af(APP_AF_MUTE);
    WR(GPIO_MODER, RD(GPIO_MODER) | PA4_MASK);
    WR(DAC_DHR, 2048);
    WR(DAC_CR, 1);
    WR(DAC_DHR, 2048);
    a->delay_ms(5);
    a->audio_path(true);
    a->delay_ms(5);
    uint32_t next = a->cycles_48mhz() + PERIOD;
    bool ok = true;
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t v = amplified(sample(codec, clip, i), (int32_t)q8);
        if (!wait_slot(a, next)) { ok = false; break; }
        WR(DAC_DHR, v);
        next += PERIOD;
    }
    if (ok) ok = wait_slot(a, next);
    a->audio_path(false);
    WR(DAC_DHR, 2048);
    dac_release(&s);
    return ok;
}

#ifdef LIBRARY_FULL_DRAFT
/* Reuse the full S3 buffer: up to 512 ms paced continuously, with explicit
 * muted gaps for key polling and checked S4 reads. Neither blocking service
 * has a 125 us timing guarantee. Do not call either with the DAC claimed. */
#define CHUNK_BYTES T5_PAYLOAD_SIZE
#define CHUNK_SAMPLES (2u * CHUNK_BYTES)
#endif

static void draw(const app_api_t *a, const char *state, uint32_t freq,
                 unsigned id, unsigned gain)
{
    a->display_clear();
    if (freq) {
#ifdef LIBRARY_FULL_DRAFT
        char label[] = {'S','4',' ',(char)('1' + id),0};
#else
        char label[6];
        label[0] = 'S';
        label[1] = '4';
        label[2] = ' ';
        label[3] = '#';
        label[4] = (char)('1' + id);
        label[5] = 0;
#endif
        a->draw_frequency(freq, 0, 0);
        a->print_bold(id == 7u ? "S3 OLD FM" : label, 0, 127, 2);
#ifdef LIBRARY_FULL_DRAFT
        char g[] = {'U','p',' ','t','o',' ',(char)('0' + gain),'X',0};
        a->print_bold(gain == 8u ? "LOUD (8X)" : g, 0, 127, 4);
        a->print_tiny("MENU:Play/Pause F:Gain", 0, 41, false, true);
#else
        const char *g = gain == 1u ? "GAIN UP TO 1X" : gain == 2u ? "GAIN UP TO 2X" :
                        gain == 4u ? "GAIN UP TO 4X" : "LOUD (8X)";
        a->print_bold(g, 0, 127, 4);
        a->print_tiny(id == 7u ? "MENU:Play F:Gain" : "MENU:Play/Pause F:Gain", 0, 41, false, true);
#endif
    }
    a->print_bold(state, 0, 127, 3);
#ifdef LIBRARY_FULL_DRAFT
    a->print_tiny("UP/DN:Clip EXIT", 2, 49, false, true);
#else
    a->print_tiny("EXIT:Main  NO WRITE", 2, 49, false, true);
#endif
    a->blit_full();
}

#ifdef LIBRARY_FULL_DRAFT
#define S3_ID RS_EXTENT_COUNT
#define CLIP_COUNT (RS_EXTENT_COUNT + 1u)
#define CHUNK_COUNT ((RS_PAYLOAD_MAX + CHUNK_BYTES - 1u) / CHUNK_BYTES)
_Static_assert(RS_FREQ_LIMIT <= (1u << 27) && S3_ID < 8u, "packed directory entry");
_Static_assert(CHUNK_BYTES % RS_PAGE_SIZE == 0, "chunk reads start on page boundaries");
#else
#define S3_ID 7u
#define CLIP_COUNT 1u
#endif

#ifndef LIBRARY_FULL_DRAFT
typedef struct { uint32_t freq; } entry_t;
#endif

typedef struct {
#ifdef LIBRARY_FULL_DRAFT
    uint32_t list[CLIP_COUNT]; /* freq in low 27 bits, id in high bits */
    rs_metadata_t meta;
    uint32_t chunk_crc[CHUNK_COUNT];
    uint16_t step_table[89];
    rs_scratch_t scratch;
    uint8_t clip[T5_PAYLOAD_SIZE];
#else
    uint8_t clip[T5_PAYLOAD_SIZE];
    _Alignas(4) uint8_t scratch[T5_BLOCK_SIZE];
    entry_t list[CLIP_COUNT];
#endif
} library_t;

#ifdef LIBRARY_FULL_DRAFT
/* Always run with the DAC restored. Both callers derive bytes from the same
 * validated metadata that determines the page lengths (full pages except the
 * final one). The offset is a chunk boundary and bytes is at most CHUNK_BYTES. */
static bool load_chunk(const app_api_t *a, library_t *lib, unsigned id,
                       unsigned off, unsigned bytes)
{
    for (unsigned len = 0; len < bytes; len += RS_PAGE_SIZE) {
        uint32_t n;
        if (!rs_read_payload_page(a, &lib->scratch, id, &lib->meta, off + len, &n))
            return false;
        for (unsigned i = 0; i < n; ++i) lib->clip[len + i] = lib->scratch.page[i];
    }
    return true;
}

/* Validate again before playback, then build a RAM checksum catalogue from a
 * second complete checked pass. Its cumulative CRC must agree with the wire
 * metadata before using any chunk. Rechecking each chunk from its saved
 * incoming CRC state is equivalent to a fresh chunk CRC comparison: it
 * detects changed/corrupt reads before samples reach the DAC (subject to CRC collision/stable-flash
 * assumptions of the store API). Also precompute the whole decoded peak. */
static bool prepare_s4(const app_api_t *a, library_t *lib, unsigned id,
                       uint32_t freq, adpcm_t *codec, uint32_t *peak)
{
    if (!rs_validate_clip(a, &lib->scratch, id, &lib->meta) ||
        lib->meta.freq_10hz != freq) return false;
    uint32_t crc = RS_CRC32_INIT;
    *peak = 0;
    for (unsigned off = 0; off < lib->meta.payload_bytes; off += CHUNK_BYTES) {
        unsigned bytes = lib->meta.payload_bytes - off;
        if (bytes > CHUNK_BYTES) bytes = CHUNK_BYTES;
        if (!load_chunk(a, lib, id, off, bytes)) return false;
        crc = rs_crc32_update(crc, lib->clip, bytes);
        lib->chunk_crc[off / CHUNK_BYTES] = crc;
        unsigned n = lib->meta.samples - 2u * off;
        if (n > CHUNK_SAMPLES) n = CHUNK_SAMPLES;
        *peak = peak_chunk(codec, lib->clip, n, *peak);
    }
    return ~crc == lib->meta.payload_crc32;
}
#endif

static bool load_s3(const app_api_t *a, library_t *lib, t5_metadata_t *meta)
{
#ifdef LIBRARY_FULL_DRAFT
    uint8_t *scratch = lib->scratch.page;
#else
    uint8_t *scratch = lib->scratch;
#endif
    return t5_load(a, scratch, lib->clip, meta) &&
           meta->freq_10hz && meta->freq_10hz < 130000000u;
}

enum playback_state { READY, PLAYING, PAUSED, DONE, FAILED };

/* Large buffer only after the entry stack check. No persistent settings. */
__attribute__((noinline))
static void worker(const app_api_t *a)
{
    library_t lib;
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) return;
#ifdef LIBRARY_FULL_DRAFT
    draw(a, "CHECKING", 0, 0, 0);
#else
    draw(a, "CHECKING SLOT 3", 0, S3_ID, 1);
#endif
    unsigned count = 0;
#ifdef LIBRARY_FULL_DRAFT
    /* rs_validate_clip rechecks slot anchors, extent, commit, reserved space
     * and full payload CRC independently of other extents. Newest first. */
    for (unsigned i = RS_EXTENT_COUNT; i-- != 0;) {
        if (rs_validate_clip(a, &lib.scratch, i, &lib.meta))
            lib.list[count++] = lib.meta.freq_10hz | (i << 27);
    }
#endif
    t5_metadata_t old;
    if (load_s3(a, &lib, &old)) {
#ifdef LIBRARY_FULL_DRAFT
        lib.list[count++] = old.freq_10hz | (S3_ID << 27);
#else
        lib.list[count++].freq = old.freq_10hz;
#endif
    }
#ifndef LIBRARY_FULL_DRAFT
    uint8_t gain = 1;
    const uint32_t freq = count ? lib.list[0].freq : 0;
    draw(a, count ? "CLIP READY" : "NO VALID CLIP", freq, S3_ID, gain);
    for (;;) {
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) return;
        if (count && key != prev) {
            if (key == APP_KEY_F) {
                gain = gain == 8u ? 1u : (uint8_t)(gain << 1);
                draw(a, "CLIP READY", freq, S3_ID, gain);
            } else if (key == APP_KEY_MENU) {
                adpcm_t codec;
                adpcm_init(&codec, steps, indices);
                const uint32_t peak = (gain == 2u || gain == 4u) ?
                                      peak_chunk(&codec, lib.clip, T5_SAMPLES, 0) : 0;
                adpcm_init(&codec, steps, indices);
                draw(a, "PLAYING...", freq, S3_ID, gain);
                const bool ok = play_chunk(a, &codec, lib.clip, T5_SAMPLES, gain_q8(a, peak, gain));
                draw(a, ok ? "PLAY OK" : "PLAY FAILED", freq, S3_ID, gain);
            }
        }
        prev = key;
        a->delay_ms(40u);
    }
#else
    expand_steps(lib.step_table);
    unsigned selected = 0, gain = 1, pos = 0, total = 0;
    uint32_t peak = 0;
    adpcm_t codec;
    enum playback_state state = READY;
    static const char messages[][9] = {
        "READY", "PLAYING", "PAUSED", "PLAY OK", "FAILED"
    };
    bool redraw = true;
    for (;;) {
        const uint32_t entry = count ? lib.list[selected] : 0;
        const unsigned id = entry >> 27;
        const uint32_t freq = entry & 0x7ffffffu;
        if (redraw) draw(a, count ? messages[state] : "NO CLIP", freq, id, gain);
        redraw = false;
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) return;
        if (key != prev && count) {
            redraw = true;
            if (key == APP_KEY_F) {
                gain = gain == 8u ? 1u : gain << 1;
            } else if (key == APP_KEY_UP && selected) {
                --selected;
                state = READY;
            } else if (key == APP_KEY_DOWN && selected + 1u < count) {
                ++selected;
                state = READY;
            } else if (key == APP_KEY_MENU) {
                if (state == PLAYING) state = PAUSED;
                else if (state == PAUSED) state = PLAYING;
                else {
                    bool ok;
                    pos = 0;
                    adpcm_init(&codec, lib.step_table, 0);
                    if (id == S3_ID) {
                        ok = load_s3(a, &lib, &old) && old.freq_10hz == freq;
                        total = T5_SAMPLES;
                        if (ok) peak = peak_chunk(&codec, lib.clip, total, 0);
                    } else {
                        ok = prepare_s4(a, &lib, id, freq, &codec, &peak);
                        if (ok) total = lib.meta.samples;
                    }
                    codec.pred = codec.step_idx = 0;
                    state = ok ? PLAYING : FAILED;
                }
            } else redraw = false;
        }
        prev = key;
        if (redraw) continue;
        if (state == PLAYING) {
            unsigned n = total - pos;
            if (n > CHUNK_SAMPLES) n = CHUNK_SAMPLES;
            const unsigned bytes = (n + 1u) / 2u;
            unsigned idx = pos / CHUNK_SAMPLES;
            if ((id != S3_ID &&
                 (!load_chunk(a, &lib, id, pos >> 1, bytes) ||
                  rs_crc32_update(idx ? lib.chunk_crc[idx - 1] : RS_CRC32_INIT,
                                  lib.clip, bytes) != lib.chunk_crc[idx])) ||
                !play_chunk(a, &codec, lib.clip, n, gain_q8(a, peak, gain))) state = FAILED;
            else {
                pos += n;
                if (pos == total) state = DONE;
            }
            redraw = state != PLAYING;
        } else a->delay_ms(40);
    }
#endif
}

#ifdef LIBRARY_FULL_DRAFT
__attribute__((noinline))
#endif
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
        a->api_size < offsetof(app_api_t, draw_frequency) + sizeof a->draw_frequency)
        return;
#ifdef LIBRARY_FULL_DRAFT
    /* All these ABI entries are equally sized, aligned function pointers on
     * stock ARM and the supported native host. A byte of word-offset per
     * required service is smaller than 16 separately emitted null tests. */
#define API_FIELD(f) (offsetof(app_api_t, f) / sizeof(void (*)(void)))
    static const uint8_t required[] = {
        API_FIELD(display_clear), API_FIELD(print_bold),
        API_FIELD(print_tiny), API_FIELD(blit_full),
        API_FIELD(get_key), API_FIELD(delay_ms), API_FIELD(backlight_on),
        API_FIELD(sys_storage_read), API_FIELD(cycles_48mhz), API_FIELD(sys_stack_free_now),
        API_FIELD(draw_frequency), API_FIELD(audio_path), API_FIELD(set_af), API_FIELD(uidivmod)
    };
#undef API_FIELD
    for (unsigned i = 0; i < sizeof required; ++i) {
        void (*fn)(void);
        __builtin_memcpy(&fn, __builtin_assume_aligned((const char *)a +
                         required[i] * sizeof fn, sizeof fn), sizeof fn);
        if (!fn) return;
    }
#else
    if (!a->display_clear || !a->status_clear || !a->print_bold || !a->print_tiny ||
        !a->blit_full || !a->blit_status || !a->get_key || !a->delay_ms ||
        !a->backlight_on || !a->sys_storage_read || !a->cycles_48mhz || !a->sys_stack_free_now ||
        !a->draw_frequency || !a->audio_path || !a->set_af || !a->uidivmod)
        return;
#endif
    if (!equal(a->sys_edition, "Fusion") || !equal(a->sys_version, "F4HWN v7.0.0")) return;
    a->backlight_on();
#ifndef LIBRARY_FULL_DRAFT
    a->status_clear();
    a->print_tiny("S3 LOUD  READ ONLY", 2, 0, true, true);
    a->blit_status();
#endif
    if (a->sys_stack_free_now() < MIN_STACK) {
#ifdef LIBRARY_FULL_DRAFT
        draw(a, "LOW STACK", 0, 0, 0);
#else
        draw(a, "LOW STACK", 0, S3_ID, 1);
#endif
        a->delay_ms(1500u);
        return;
    }
    worker(a);
}
