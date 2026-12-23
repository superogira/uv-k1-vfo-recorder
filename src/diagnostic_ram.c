/* Diagnostic 3: manual, short FM capture and replay, entirely in RAM.
 * Stock Fusion v7.0.0 only. No flash, DMA, timers, IRQ changes or code blobs. */
#include "app_api.h"
#include "adpcm.h"

#define CLIP_BYTES 2048u
#define SAMPLES (CLIP_BYTES * 2u)
#define PERIOD 6000u /* 48 MHz / 8000 Hz */
#define MAX_LATE 3000u
#define MIN_STACK 3456u
#define POLL_MS 40u
#define MAX_POLLS 1500u
#define DACEN (1u << 29)
#define PA4_MASK (3u << 8)
#define IOPENR 0x40021034u
#define AHBENR 0x40021038u
#define APBENR1 0x4002103Cu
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

typedef struct {
    uint32_t clock, pin, dhr;
} dac_snapshot_t;

/* Strict ownership check. A running timer or DMA channel is not ours to stop.
 * Keep the DAC clock on around the resident capture bracket so its snapshot
 * reads the real DAC registers. No read of a clock-gated peripheral. */
static bool dac_claim(dac_snapshot_t *s)
{
    if (!(RD(IOPENR) & 1u) || !(RD(APBENR2) & (1u << 9))) return false;
    if ((RD(ADC_CR2) & 0x000E0903u) != 0x000E0001u) return false;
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
    /* Original DAC was disabled. The inactive DOR latch isn't relied on.
     * Restore the holding register, control, PA4 mode and clock in that order. */
    WR(DAC_CR, 0);
    WR(DAC_DHR, s->dhr);
    WR(GPIO_MODER, (RD(GPIO_MODER) & ~PA4_MASK) | s->pin);
    if (!s->clock) WR(APBENR1, RD(APBENR1) & ~DACEN);
}

static bool wait_slot(const app_api_t *a, uint32_t deadline)
{
    /* Absolute schedule, including the final hold. Independent bound if the
     * resident cycle clock freezes; never burst to catch up a missed sample. */
    for (unsigned tries = 0; tries < 20000u; ++tries) {
        const int32_t late = (int32_t)(a->cycles_48mhz() - deadline);
        if (late >= 0) return (uint32_t)late <= MAX_LATE;
    }
    return false;
}

static bool capture(const app_api_t *a, uint8_t *clip, uint16_t *span)
{
    dac_snapshot_t s;
    if (!dac_claim(&s)) return false;
    a->audio_path(false);
    a->af_capture_open();
    a->set_af(APP_AF_FM);
    a->delay_ms(50);
    adpcm_t codec;
    adpcm_init(&codec, steps, indices);
    uint16_t lo = 4095, hi = 0;
    uint32_t next = a->cycles_48mhz() + PERIOD;
    bool ok = true;
    for (unsigned i = 0; i < SAMPLES; ++i) {
        if (!wait_slot(a, next)) { ok = false; break; }
        const uint16_t v = a->af_capture_sample();
        if (v > 4095u) { ok = false; break; }
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        const uint8_t n = adpcm_encode(&codec, v);
        if (i & 1u) clip[i >> 1] |= (uint8_t)(n << 4);
        else clip[i >> 1] = n;
        next += PERIOD;
        if (app_cycles_reached(a->cycles_48mhz(), next)) { ok = false; break; }
    }
    a->set_af(APP_AF_MUTE);
    a->af_capture_close();
    dac_release(&s);
    if (ok) *span = (uint16_t)(hi - lo);
    return ok;
}

static bool play(const app_api_t *a, const uint8_t *clip)
{
    dac_snapshot_t s;
    if (!dac_claim(&s)) return false;
    a->audio_path(false);
    a->set_af(APP_AF_MUTE);
    WR(GPIO_MODER, RD(GPIO_MODER) | PA4_MASK);
    WR(DAC_DHR, 2048);
    WR(DAC_CR, 1); /* EN1, buffer on, no trigger/DMA. */
    WR(DAC_DHR, 2048);
    a->delay_ms(5);
    a->audio_path(true);
    a->delay_ms(5);
    adpcm_t codec;
    adpcm_init(&codec, steps, indices);
    uint32_t next = a->cycles_48mhz() + PERIOD;
    bool ok = true;
    for (unsigned i = 0; i < SAMPLES; ++i) {
        const uint8_t n = (uint8_t)(clip[i >> 1] >> ((i & 1u) * 4u));
        const uint16_t v = adpcm_decode(&codec, n);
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

static void draw(const app_api_t *a, uint32_t freq, const char *state,
                 bool clip, uint16_t span, bool sql, bool fm)
{
    a->display_clear();
    a->draw_frequency(freq, 0, 0);
    a->print_bold(fm ? "FM  RAM 0.512s" : "FM ONLY", 0, 127, 2);
    a->print_bold(state, 0, 127, 3);
    if (clip) {
        char line[16];
        line[0] = 'P'; line[1] = '-'; line[2] = 'P'; line[3] = ':'; line[4] = ' ';
        *a->append_u32(line + 5, span) = '\0';
        a->print_bold(line, 2, 0, 4);
    } else {
        a->print_bold(sql ? "SQL: OPEN" : "SQL: CLOSED", 0, 127, 4);
    }
    a->print_tiny("F:Record MENU:Play", 2, 41, false, true);
    a->print_tiny("EXIT:Main  RAM only", 2, 49, false, true);
    a->blit_full();
}

/* The large frame must NOT be allocated until app_main checks stack margin. */
__attribute__((noinline))
static void worker(const app_api_t *a, uint32_t freq, bool fm)
{
    uint8_t clip[CLIP_BYTES];
    bool valid = false, sql = false;
    uint16_t span = 0;
    const char *state = fm ? "READY" : "FM REQUIRED";
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) return;
    draw(a, freq, state, valid, span, sql, fm);
    uint32_t start = a->ticks_ms();
    for (unsigned i = 0; i < MAX_POLLS; ++i) {
        if ((uint32_t)(a->ticks_ms() - start) >= 60000u) break;
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) break;
        const bool open = (a->bk_read(0x0c) & 2u) != 0;
        bool dirty = (sql != open);
        sql = open;
        if (fm && key != prev && key == APP_KEY_F) {
            valid = false;
            draw(a, freq, "RECORDING...", false, 0, sql, fm);
            valid = capture(a, clip, &span);
            state = valid ? "REC OK / MENU" : "REC FAILED";
            dirty = true;
        } else if (fm && valid && key != prev && key == APP_KEY_MENU) {
            draw(a, freq, "PLAYING...", valid, span, sql, fm);
            state = play(a, clip) ? "PLAY OK" : "PLAY FAILED";
            dirty = true;
        }
        /* Consume held recording/playing key, not USB/PTT or repeats. */
        prev = key;
        if (dirty) draw(a, freq, state, valid, span, sql, fm);
        a->delay_ms(POLL_MS);
    }
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3 ||
        a->api_size < offsetof(app_api_t, append_u32) + sizeof a->append_u32)
        return;
    if (!a->display_clear || !a->status_clear || !a->print_bold || !a->print_tiny ||
        !a->blit_full || !a->blit_status || !a->draw_frequency || !a->rx_freq || !a->beam_get ||
        !a->get_key || !a->delay_ms || !a->ticks_ms || !a->backlight_on || !a->bk_read ||
        !a->append_u32 || !a->audio_path || !a->set_af || !a->sys_stack_free_now ||
        !a->af_capture_open || !a->af_capture_sample || !a->af_capture_close || !a->cycles_48mhz)
        return;
    a->backlight_on();
    a->status_clear();
    a->print_tiny("VFO REC T3  RAM ONLY", 2, 0, true, true);
    a->blit_status();
    if (a->sys_stack_free_now() < MIN_STACK) {
        a->display_clear();
        a->print_bold("LOW STACK", 0, 127, 3);
        a->blit_full();
        a->delay_ms(1500);
        return;
    }
    app_beam_channel_t ch;
    a->beam_get(&ch);
    worker(a, a->rx_freq(), ch.modulation == 0u);
}
