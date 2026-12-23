/* T5A: one explicitly confirmed FM clip in erased firmware Slot 3. */
#include "adpcm.h"
#include "t5_program.h"
#include "t5_record.h"

#define PERIOD 6000u
#define MIN_STACK 3456u
#define DACEN (1u << 29)
#define PA4_MASK (3u << 8)
#define APBENR1 0x4002103cu
#define DAC_CR 0x40007400u
#define DAC_DHR 0x40007408u
#define GPIO_MODER 0x50000000u

#ifdef HOST_TEST
uint32_t host_read_reg(uint32_t addr);
void host_write_reg(uint32_t addr, uint32_t value);
#define RD(addr) host_read_reg(addr)
#define WR(addr, value) host_write_reg(addr, value)
#else
#define RD(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define WR(addr, value) (*(volatile uint32_t *)(uintptr_t)(addr) = (value))
#endif

static const uint16_t steps[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
    73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
    449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
    2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
    7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
    24623,27086,29794,32767
};
static const int8_t indices[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};

static bool wait_slot(const app_api_t *a, uint32_t deadline)
{
    for (unsigned tries = 0; tries < 20000u; ++tries) {
        const int32_t late = (int32_t)(a->cycles_48mhz() - deadline);
        if (late >= 0) return (uint32_t)late <= 3000u;
    }
    return false;
}

/* Same DAC/ADC ownership and pacing as the radio-tested T3 capture. */
static bool capture(const app_api_t *a, uint8_t *clip, uint16_t *span)
{
    if (!(RD(0x40021034u) & 1u) || !(RD(0x40021040u) & (1u << 9))) return false;
    if ((RD(0x40012408u) & 0x000e0903u) != 0x000e0001u) return false;
    if ((RD(0x40021038u) & 1u) && ((RD(0x40020008u) | RD(0x40020030u)) & 1u)) return false;
    const uint32_t rcc = RD(APBENR1);
    if ((rcc & 16u) && (RD(0x40001000u) & 1u)) return false;
    if (!(rcc & DACEN)) WR(APBENR1, rcc | DACEN);
    if (!(RD(APBENR1) & DACEN)) return false;
    if (RD(DAC_CR)) {
        if (!(rcc & DACEN)) WR(APBENR1, RD(APBENR1) & ~DACEN);
        return false;
    }
    const uint32_t pin = RD(GPIO_MODER) & PA4_MASK, dhr = RD(DAC_DHR) & 4095u;
    a->audio_path(false);
    a->af_capture_open();
    a->set_af(APP_AF_FM);
    a->delay_ms(50);
    adpcm_t codec;
    adpcm_init(&codec, steps, indices);
    uint16_t lo = 4095, hi = 0;
    uint32_t next = a->cycles_48mhz() + PERIOD;
    unsigned i = 0;
    for (; i < T5_SAMPLES && wait_slot(a, next); ++i) {
        const uint16_t v = a->af_capture_sample();
        if (v > 4095u) break;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        const uint8_t n = adpcm_encode(&codec, v);
        if (i & 1u) clip[i >> 1] |= (uint8_t)(n << 4);
        else clip[i >> 1] = n;
        next += PERIOD;
        if (app_cycles_reached(a->cycles_48mhz(), next)) break;
    }
    a->set_af(APP_AF_MUTE);
    a->af_capture_close();
    WR(DAC_CR, 0);
    WR(DAC_DHR, dhr);
    WR(GPIO_MODER, (RD(GPIO_MODER) & ~PA4_MASK) | pin);
    if (!(rcc & DACEN)) WR(APBENR1, RD(APBENR1) & ~DACEN);
    *span = (uint16_t)(hi - lo);
    return i == T5_SAMPLES;
}

static void draw(const app_api_t *a, const char *state)
{
    a->display_clear();
    a->print_bold(state, 0, 127, 1);
    a->print_tiny("EXIT:Main / No erase", 2, 49, false, true);
    a->blit_full();
}

static void checking(const app_api_t *a)
{
    a->display_clear();
    a->print_bold("CHECKING SLOT 3", 0, 127, 0);
    a->print_tiny("Do not switch off", 2, 15, false, true);
    a->print_tiny("If stuck >10s: power off", 2, 31, false, true);
    a->print_tiny("Hold EXIT on power-on", 2, 44, false, true);
    a->blit_full();
}

__attribute__((noreturn))
static void blocked(void)
{
    for (;;) {
#ifdef HOST_TEST
        extern void probe_host_blocked(void);
        probe_host_blocked();
#else
        __asm volatile("nop" ::: "memory");
#endif
    }
}

/* The resident callback cannot signal a short read. Zero-prefill every
 * block, compare against the polled bus, and require the whole slot erased. */
static probe_result_t compare_range(const app_api_t *a, uint8_t *buf,
                                    uint32_t addr, uint32_t end, bool blank)
{
    for (; addr < end; addr += T5_BLOCK_SIZE) {
        for (unsigned i = 0; i < T5_BLOCK_SIZE; ++i)
            ((volatile uint8_t *)buf)[i] = 0;
        a->sys_storage_read(addr, buf, T5_BLOCK_SIZE);
        if (blank)
            for (unsigned i = 0; i < T5_BLOCK_SIZE; ++i)
                if (buf[i] != 0xffu) return PROBE_MISMATCH;
        const probe_result_t r = t5_probe_compare(a, addr, buf, T5_BLOCK_SIZE);
        if (r != PROBE_OK) return r;
    }
    return PROBE_OK;
}

static const char *save(const app_api_t *a, const uint8_t *clip, uint32_t freq, uint16_t span)
{
    uint32_t words[T5_BLOCK_SIZE / sizeof(uint32_t)];
    uint8_t *scratch = (uint8_t *)words;
    uint8_t live;
    checking(a);
    probe_result_t r = t5_program_check(a);
    if (r == PROBE_BLOCKED) blocked();
    if (r != PROBE_OK) return "SLOT 3 BLOCKED";
    if (!t5_check_markers(a, scratch, &live) || live != 0) return "SLOT 3 BLOCKED";
    r = compare_range(a, scratch, T5_MARKER_A, T5_MARKER_B + T5_SECTOR_SIZE, false);
    if (r == PROBE_OK)
        r = compare_range(a, scratch, T5_SLOT_BASE, T5_SLOT_BASE + T5_SLOT_SIZE, true);
    if (r == PROBE_BLOCKED) blocked();
    if (r != PROBE_OK) return "SLOT 3 BLOCKED";
    /* Reuse the scratch block for metadata once all reads are complete. */
    _Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "VR51 is little-endian");
    for (unsigned i = T5_OFF_RESERVED / 4u; i < T5_META_SIZE / 4u; ++i)
        ((volatile uint32_t *)words)[i] = UINT32_MAX;
    words[T5_OFF_MAGIC / 4u] = T5_MAGIC;
    words[T5_OFF_VERSION / 4u] = T5_VERSION;
    words[T5_OFF_SAMPLES / 4u] = T5_SAMPLES;
    words[T5_OFF_RATE / 4u] = T5_RATE;
    words[T5_OFF_LENGTH / 4u] = T5_PAYLOAD_SIZE;
    words[T5_OFF_FREQ / 4u] = freq;
    words[T5_OFF_PP / 4u] = span;
    words[T5_OFF_MODE / 4u] = T5_MODE;
    words[T5_OFF_PAYLOAD_CRC / 4u] = t5_crc32(clip, T5_PAYLOAD_SIZE);
    words[T5_OFF_META_CRC / 4u] = t5_crc32(scratch, T5_OFF_META_CRC);
    r = t5_program_clip(a, clip, scratch);
    if (r == PROBE_BLOCKED) blocked();
    return r == PROBE_OK ? "SAVE OK" : "SAVE FAILED";
}

__attribute__((noinline))
static void worker(const app_api_t *a, uint32_t freq)
{
    uint8_t clip[T5_PAYLOAD_SIZE];
    uint16_t span = 0;
    bool ready = false, released = false, attempted = false;
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) return;
    draw(a, "F: RECORD FM");
    const uint32_t start = a->ticks_ms();
    for (unsigned i = 0; i < 1500u; ++i) {
        if ((uint32_t)(a->ticks_ms() - start) >= 60000u) break;
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) break;
        if (!attempted && !ready && key == APP_KEY_F && key != prev) {
            draw(a, "RECORDING...");
            ready = capture(a, clip, &span);
            released = false;
            draw(a, ready ? "MENU: SAVE TO S3" : "REC FAILED");
        } else if (!attempted && ready && released && key == APP_KEY_MENU) {
            attempted = true;
            draw(a, save(a, clip, freq, span));
        } else if (ready) {
            released = key == APP_KEY_INVALID;
        }
        prev = key;
        a->delay_ms(40);
    }
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3 ||
        a->api_size < offsetof(app_api_t, cycles_48mhz) + sizeof a->cycles_48mhz)
        return;
    if (!a->display_clear || !a->status_clear || !a->print_bold || !a->print_tiny ||
        !a->blit_full || !a->blit_status || !a->get_key || !a->delay_ms ||
        !a->ticks_ms || !a->backlight_on || !a->sys_storage_read || !a->cycles_48mhz ||
        !a->sys_stack_free_now || !a->rx_freq || !a->beam_get || !a->audio_path || !a->set_af ||
        !a->af_capture_open || !a->af_capture_sample || !a->af_capture_close)
        return;
    a->backlight_on();
    a->status_clear();
    a->print_tiny("VFO T5A  SLOT 3", 2, 0, true, true);
    a->blit_status();
    if (a->sys_stack_free_now() < MIN_STACK) { draw(a, "LOW STACK"); a->delay_ms(1500); return; }
    app_beam_channel_t ch;
    a->beam_get(&ch);
    const uint32_t freq = a->rx_freq();
    if (ch.modulation || !freq || freq >= 130000000u) {
        draw(a, "FM REQUIRED"); a->delay_ms(1500); return;
    }
    worker(a, freq);
}
