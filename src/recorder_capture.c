#include "recorder_capture.h"
#include "adpcm.h"

/* T3 ownership and settling, T2 carrier register/poll/tail. Unlike the
 * withdrawn main.c/hw.c, there is no ADC ring, timer, DMA or blocking writer. */
#define PERIOD       REC_CAPTURE_PERIOD_CYCLES
#define MAX_LATE     3000u  /* T3: reject a half-slot slip, never catch up */
#define GUARD         256u  /* margin for dispatch/finish, not a WCET claim */
#define SQL_POLL      320u  /* samples: 40 ms */
#define SQL_DEFER      64u  /* bounded retry window: 8 ms (PP + WIP) */
#define SQL_TAIL     3200u  /* samples: 400 ms */
#define SQL_REG      0x0cu
#define SQL_OPEN       2u

#define IOPENR      0x40021034u
#define AHBENR      0x40021038u
#define APBENR1     0x4002103cu
#define APBENR2     0x40021040u
#define DMA_CCR1    0x40020008u /* ownership checks only */
#define DMA_CCR3    0x40020030u
#define TIM6_CR1    0x40001000u
#define ADC_SR      0x40012400u
#define ADC_CR1     0x40012404u
#define ADC_CR2     0x40012408u
#define ADC_SQR1    0x40012430u
#define ADC_SQR3    0x40012438u
#define ADC_DR      0x40012450u
#define GPIO_MODER  0x50000000u
#define DAC_CR      0x40007400u
#define DAC_DHR     0x40007408u

#define DACEN       (1u << 29)
#define PA4_MODE    (3u << 8)
#define ADC_START   (1u << 22)
#define ADC_TRIGGER (1u << 20)
#define ADC_EOC     (1u << 1)
#define ADC_OVER    (1u << 5)
#define ADC_FLAGS   (ADC_EOC | ADC_OVER | (1u << 4))

#ifdef HOST_TEST
uint32_t host_read_reg(uint32_t addr);
void host_write_reg(uint32_t addr, uint32_t value);
#define RD(a) host_read_reg(a)
#define WR(a, v) host_write_reg((a), (v))
#else
#define RD(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define WR(a, v) (*(volatile uint32_t *)(uintptr_t)(a) = (v))
#endif

typedef struct { uint32_t rcc, adc, pin, dhr; } owner_t;

static bool claim(owner_t *s)
{
    if (!(RD(IOPENR) & 1u) || !(RD(APBENR2) & (1u << 9)))
        return false;
    s->adc = RD(ADC_CR2);
    /* Guard conversion mode, DMA, alignment, calibration and pending starts.
     * EXTTRIG may already be set by a completed resident software start. */
    if ((s->adc & 0x006e8907u) != 0x000e0001u || RD(ADC_CR1) ||
        (RD(ADC_SQR1) & 0x00f00000u) || (RD(ADC_SR) & ADC_OVER))
        return false;
    if ((RD(AHBENR) & 1u) && ((RD(DMA_CCR1) | RD(DMA_CCR3)) & 1u))
        return false;
    s->rcc = RD(APBENR1);
    if ((s->rcc & (1u << 4)) && (RD(TIM6_CR1) & 1u))
        return false;
    if (!(s->rcc & DACEN))
        WR(APBENR1, s->rcc | DACEN);
    if (!(RD(APBENR1) & DACEN))
        return false;
    if (RD(DAC_CR)) {
        if (!(s->rcc & DACEN))
            WR(APBENR1, RD(APBENR1) & ~DACEN);
        return false;
    }
    s->pin = RD(GPIO_MODER) & PA4_MODE;
    s->dhr = RD(DAC_DHR) & 4095u;
    return true;
}

static void close_audio(const app_api_t *a, const owner_t *s)
{
    /* PA8 gates the amplifier downstream of the PA4 capture tap. */
    a->audio_path(false);
    a->set_af(APP_AF_MUTE);
    a->af_capture_close();
    /* Resident close restores ADC rank/sample time, DAC and PA4. Restore
     * the outer DAC clock guard as well (T3). */
    WR(DAC_CR, 0u);
    WR(DAC_DHR, s->dhr);
    WR(GPIO_MODER, (RD(GPIO_MODER) & ~PA4_MODE) | s->pin);
    if (!(s->rcc & DACEN))
        WR(APBENR1, RD(APBENR1) & ~DACEN);
}

static bool wait_slot(const app_api_t *a, uint32_t at)
{
    for (unsigned i = 0; i < 20000u; ++i) {
        const uint32_t now = a->cycles_48mhz();
        if (app_cycles_reached(now, at))
            return now - at <= MAX_LATE;
    }
    return false; /* independent bound if the resident clock freezes */
}

static bool sample(const app_api_t *a, uint32_t cr2, uint32_t next, uint16_t *value)
{
    /* The pinned resident sample masks DR even after an EOC timeout. Use
     * its software-trigger transaction, but require fresh EOC and no overrun. */
    WR(ADC_SR, ~ADC_FLAGS);
    WR(ADC_CR2, cr2 | ADC_START | ADC_TRIGGER);
    for (unsigned i = 0; i < 512u; ++i) {
        const uint32_t sr = RD(ADC_SR);
        if (sr & ADC_OVER)
            break;
        if (sr & ADC_EOC) {
            const uint16_t v = (uint16_t)RD(ADC_DR);
            if (v <= 4095u) {
                *value = v;
                return true;
            }
            break;
        }
        if (!(i & 15u) && app_cycles_reached(a->cycles_48mhz(), next))
            break;
    }
    WR(ADC_CR2, cr2 & ~(ADC_TRIGGER | 1u)); /* stop our own conversion */
    WR(ADC_SR, ~ADC_FLAGS);
    WR(ADC_CR2, cr2);
    return false;
}

const recorder_capture_page_t *recorder_capture_peek(const recorder_capture_t *c)
{
    return c->ready ? &c->pages[c->tail] : NULL;
}

void recorder_capture_release(recorder_capture_t *c)
{
    if (c->ready) {
        c->tail ^= 1u;
        --c->ready;
    }
}

static uint32_t slack(const app_api_t *a, uint32_t deadline, uint32_t *now)
{
    *now = a->cycles_48mhz();
    const int32_t delta = (int32_t)(deadline - *now);
    return delta > (int32_t)GUARD && delta <= (int32_t)PERIOD ?
           (uint32_t)delta - GUARD : 0u;
}

recorder_capture_result_t recorder_capture_run(recorder_capture_t *c,
                                               const app_api_t *a,
                                               const uint16_t *steps,
                                               const int8_t *indices,
                                               const recorder_capture_config_t *cfg)
{
    if (!c || !a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3u ||
        a->api_size < offsetof(app_api_t, cycles_48mhz) + sizeof a->cycles_48mhz ||
        !a->audio_path || !a->af_capture_open || !a->af_capture_close ||
        !a->set_af || !a->delay_ms || !a->cycles_48mhz ||
        !steps || !indices || !cfg || !cfg->clip_limit ||
        (cfg->step && (!cfg->step_cycles || !cfg->quiesce)) ||
        (cfg->sql_cycles && !a->bk_read) ||
        cfg->sql_cycles >= PERIOD - GUARD || cfg->step_cycles >= PERIOD - GUARD)
        return REC_CAPTURE_BAD_CONFIG;

    c->total_samples = c->clip_count = c->ready = c->tail = 0u;
    if (cfg->sql_cycles && !(a->bk_read(SQL_REG) & SQL_OPEN))
        return REC_CAPTURE_OK;
    owner_t s;
    if (!claim(&s))
        return REC_CAPTURE_BUSY;

    a->audio_path(false);
    a->af_capture_open();
    recorder_capture_result_t result = REC_CAPTURE_ADC_FAULT;
    if ((RD(GPIO_MODER) & PA4_MODE) != PA4_MODE || RD(DAC_CR) != 0x3fu ||
        (RD(ADC_SQR3) & 31u) != 4u)
        goto done;
    a->set_af(APP_AF_FM);
    a->delay_ms(50u);
    if (cfg->listen) a->audio_path(true);

    adpcm_t codec;
    adpcm_init(&codec, steps, indices);
    recorder_capture_page_t *p = NULL;
    uint16_t count = 0u, offset = 0u, lo = 4095u, hi = 0u;
    uint32_t next = a->cycles_48mhz() + PERIOD, poll = SQL_POLL, tail_end = 0u;
    bool held = false;

    for (;;) {
        bool stop = false;
        uint16_t v;
        uint32_t now;
        result = REC_CAPTURE_TIMING;

        if (!wait_slot(a, next))
            break;
        next += PERIOD; /* never rebase, including at the 4-second boundary */
        if (!p) {
            if (c->ready == 2u) {
                result = REC_CAPTURE_BACKLOG;
                break;
            }
            p = &c->pages[(c->tail + c->ready) & 1u];
            p->clip = c->clip_count;
            p->offset = offset;
            p->bytes = p->samples = p->pp = 0u;
        }
        if (!sample(a, s.adc, next, &v)) {
            result = REC_CAPTURE_ADC_FAULT;
            break;
        }
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        const uint8_t nibble = adpcm_encode(&codec, v);
        if (++count & 1u)
            p->data[p->bytes] = nibble;
        else
            p->data[p->bytes++] |= (uint8_t)(nibble << 4);
        ++c->total_samples;

        if (cfg->sql_cycles && c->total_samples >= poll) {
            /* Pinned BK4819_ReadRegister has 59 one-us waits (2832 cycles
             * minimum) plus GPIO/call/IRQ overhead. Never assume it fits or
             * share the interval while storage owns SPI/NOR. */
            if (!held && slack(a, next, &now) >= cfg->sql_cycles) {
                const bool open = (a->bk_read(SQL_REG) & SQL_OPEN) != 0u;
                const uint32_t after = a->cycles_48mhz();
                if (after == now || after - now > cfg->sql_cycles || app_cycles_reached(after, next)) {
                    result = REC_CAPTURE_SQL_BUDGET;
                    break;
                }
                if (open) tail_end = 0u;
                else if (!tail_end) tail_end = c->total_samples + SQL_TAIL;
                poll += SQL_POLL;
            } else if (c->total_samples - poll >= SQL_DEFER) {
                result = REC_CAPTURE_SQL_BUDGET;
                break;
            }
        }

        if (cfg->step) {
            const uint32_t budget = slack(a, next, &now);
            const recorder_capture_page_t *page = recorder_capture_peek(c);
            if (budget >= cfg->step_cycles) {
                const uint8_t flags = cfg->step(cfg->ctx, page, (uint16_t)budget);
                held = (flags & REC_CAPTURE_BUS_HELD) != 0u;
                const uint32_t after = a->cycles_48mhz();
                if (after == now || after - now > budget || app_cycles_reached(after, next))
                    break;
                if ((flags & ~(REC_CAPTURE_RELEASE | REC_CAPTURE_STOP | REC_CAPTURE_BUS_HELD)) ||
                    ((flags & REC_CAPTURE_RELEASE) && (!page || held))) {
                    result = REC_CAPTURE_STORAGE_FAULT;
                    break;
                }
                if (flags & REC_CAPTURE_RELEASE)
                    recorder_capture_release(c);
                stop = (flags & REC_CAPTURE_STOP) != 0u;
            }
        }

        stop |= tail_end && c->total_samples >= tail_end;
        const bool last = stop || count == REC_CAPTURE_CLIP_SAMPLES;
        if (last || p->bytes == REC_CAPTURE_PAGE_BYTES) {
            if (last) {
                /* A half byte already contains the low nibble with high zero. */
                p->bytes += count & 1u;
                p->samples = count;
                p->pp = (uint16_t)(hi - lo);
                ++c->clip_count;
            }
            ++c->ready;
            offset += p->bytes;
            p = NULL;
            if (last) {
                if (c->clip_count == cfg->clip_limit)
                    stop = true;
                if (!stop) {
                    count = offset = hi = 0u;
                    lo = 4095u;
                    adpcm_init(&codec, steps, indices);
                }
            }
        }
        if (app_cycles_reached(a->cycles_48mhz(), next))
            break;
        if (stop) {
            result = REC_CAPTURE_OK;
            break;
        }
    }

    /* Even on overrun the callback's reported state is captured first, and
     * quiescing precedes the first resident call outside the sample loop. */
    if (cfg->step) {
        const uint8_t flags = cfg->quiesce(cfg->ctx, result != REC_CAPTURE_OK);
        if ((flags & ~REC_CAPTURE_RELEASE) ||
            ((flags & REC_CAPTURE_RELEASE) && (result != REC_CAPTURE_OK || !c->ready)))
            result = REC_CAPTURE_STORAGE_FAULT;
        else if (flags & REC_CAPTURE_RELEASE)
            recorder_capture_release(c);
    }
    WR(ADC_CR2, s.adc);
    WR(ADC_SR, ~ADC_FLAGS);
done:
    close_audio(a, &s);
    if (result != REC_CAPTURE_OK)
        c->ready = c->clip_count = c->total_samples = 0u;
    return result;
}
