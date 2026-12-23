/* T5B: validate and replay one stored FM clip. No SPI or flash write path. */
#include "t5_record.h"
#include "adpcm.h"

#define PERIOD 6000u
#define MAX_LATE 3000u
#define MIN_STACK 3456u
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

static const uint16_t steps[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
    73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
    449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
    2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
    7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
    24623,27086,29794,32767
};
static const int8_t indices[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};

typedef struct { uint32_t clock, pin, dhr; } dac_snapshot_t;

/* Same hardware ownership guard as the radio-tested T3. */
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
    return (int32_t)adpcm_decode(codec, (uint8_t)(clip[i >> 1] >> ((i & 1u) * 4u))) - 2048;
}

/* Limit the whole clip uniformly, before claiming the DAC. No per-sample
 * gain switching, and no changes to the stored payload or neutral level. */
static uint32_t gain_q8(const app_api_t *a, const uint8_t *clip, uint8_t gain)
{
    if (gain == 1u) return 256u;
    adpcm_t codec;
    adpcm_init(&codec, steps, indices);
    uint32_t peak = 0;
    for (unsigned i = 0; i < T5_SAMPLES; ++i) {
        const int32_t v = sample(&codec, clip, i);
        const uint32_t mag = (uint32_t)(v < 0 ? -v : v);
        if (mag > peak) peak = mag;
    }
    const uint32_t want = (uint32_t)gain << 8;
    if (!peak || peak * want <= (2047u << 8)) return want;
    if (peak >= 2048u) return 256u;
    return (uint32_t)a->uidivmod(2047u << 8, peak);
}

static bool play(const app_api_t *a, const uint8_t *clip, uint8_t gain)
{
    const int32_t q8 = (int32_t)gain_q8(a, clip, gain);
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
    adpcm_t codec;
    adpcm_init(&codec, steps, indices);
    uint32_t next = a->cycles_48mhz() + PERIOD;
    bool ok = true;
    for (unsigned i = 0; i < T5_SAMPLES; ++i) {
        /* Cortex-M GCC uses an arithmetic shift for this signed product. */
        int32_t v = 2048 + ((sample(&codec, clip, i) * q8) >> 8);
        if (v < 0) v = 0;
        if (v > 4095) v = 4095;
        if (!wait_slot(a, next)) { ok = false; break; }
        WR(DAC_DHR, (uint32_t)v);
        next += PERIOD;
    }
    if (ok) ok = wait_slot(a, next);
    a->audio_path(false);
    WR(DAC_DHR, 2048);
    dac_release(&s);
    return ok;
}

static void draw(const app_api_t *a, const char *state, const t5_metadata_t *meta, uint8_t gain)
{
    a->display_clear();
    if (meta) {
        a->draw_frequency(meta->freq_10hz, 0, 0);
        a->print_bold("FM / 0.512s", 0, 127, 2);
        a->print_bold(gain == 1u ? "GAIN UP TO 1X" : gain == 2u ? "GAIN UP TO 2X" : "GAIN UP TO 4X", 0, 127, 4);
        a->print_tiny("MENU:Play F:Gain", 2, 41, false, true);
    }
    a->print_bold(state, 0, 127, 3);
    a->print_tiny("EXIT:Main  NO WRITE", 2, 49, false, true);
    a->blit_full();
}

/* Allocate the clip only after the small entry frame has checked headroom. */
__attribute__((noinline))
static void worker(const app_api_t *a)
{
    uint8_t clip[T5_PAYLOAD_SIZE];
    _Alignas(4) uint8_t scratch[T5_BLOCK_SIZE];
    t5_metadata_t meta;
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) return;
    draw(a, "CHECKING SLOT 3", NULL, 1);
    const bool valid = t5_load(a, scratch, clip, &meta) &&
                       meta.freq_10hz != 0 && meta.freq_10hz < 130000000u;
    const t5_metadata_t *shown = valid ? &meta : NULL;
    uint8_t gain = 1;
    draw(a, valid ? "CLIP READY" : "NO VALID CLIP", shown, gain);
    const uint32_t start = a->ticks_ms();
    for (unsigned i = 0; i < 1500u; ++i) {
        if ((uint32_t)(a->ticks_ms() - start) >= 60000u) break;
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) break;
        if (valid && key != prev) {
            if (key == APP_KEY_F) {
                gain = gain == 4u ? 1u : (uint8_t)(gain << 1);
                draw(a, "CLIP READY", shown, gain);
            } else if (key == APP_KEY_MENU) {
                draw(a, "PLAYING...", shown, gain);
                draw(a, play(a, clip, gain) ? "PLAY OK" : "PLAY FAILED", shown, gain);
            }
        }
        prev = key;
        a->delay_ms(40);
    }
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3 ||
        a->api_size < offsetof(app_api_t, draw_frequency) + sizeof a->draw_frequency)
        return;
    if (!a->display_clear || !a->status_clear || !a->print_bold || !a->print_tiny ||
        !a->blit_full || !a->blit_status || !a->get_key || !a->delay_ms || !a->ticks_ms ||
        !a->backlight_on || !a->sys_storage_read || !a->cycles_48mhz || !a->sys_stack_free_now ||
        !a->draw_frequency || !a->audio_path || !a->set_af || !a->uidivmod)
        return;
    a->backlight_on();
    a->status_clear();
    a->print_tiny("VFO T5B  READ ONLY", 2, 0, true, true);
    a->blit_status();
    if (a->sys_stack_free_now() < MIN_STACK) {
        draw(a, "LOW STACK", NULL, 1);
        a->delay_ms(1500);
        return;
    }
    worker(a);
}
