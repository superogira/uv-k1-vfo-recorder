/* Standalone: cc -std=c11 -O2 -Wall -Wextra -Werror -DHOST_TEST -Isrc \
 * tests/test_recorder_dma_capture.c src/recorder_dma_capture.c -o /tmp/test-rec-dma */
#include "recorder_dma_capture.h"

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* Real v7.0.0 bus addresses/encodings, not definitions shared with the DUT. */
enum {
    RCC_CR = 0x40021000, RCC_CFGR = 0x40021008, AHBRSTR = 0x40021028,
    APBRSTR1 = 0x4002102c, APBRSTR2 = 0x40021030,
    IOPENR = 0x40021034, AHBENR = 0x40021038, APBENR1 = 0x4002103c,
    APBENR2 = 0x40021040, GPIOA = 0x50000000,
    DAC_CR = 0x40007400, DAC_DOR = 0x4000742c,
    ADC_SR = 0x40012400, ADC_CR1 = 0x40012404, ADC_CR2 = 0x40012408,
    ADC_SMPR3 = 0x40012414, ADC_SQR1 = 0x40012430, ADC_SQR3 = 0x40012438,
    ADC_DR = 0x40012450,
    TIM_CR1 = 0x40000400, TIM_CR2 = 0x40000404, TIM_SMCR = 0x40000408,
    TIM_DIER = 0x4000040c, TIM_SR = 0x40000410, TIM_EGR = 0x40000414,
    TIM_CCMR1 = 0x40000418, TIM_CCMR2 = 0x4000041c, TIM_CCER = 0x40000420,
    TIM_CNT = 0x40000424, TIM_PSC = 0x40000428, TIM_ARR = 0x4000042c,
    ISR = 0x40020000, IFCR = 0x40020004, CCR = 0x40020008, NDTR = 0x4002000c,
    PAR = 0x40020010, MAR = 0x40020014, CCR2 = 0x4002001c, NDTR2 = 0x40020020,
    PAR2 = 0x40020024, MAR2 = 0x40020028,
    CCR3 = 0x40020030, CCR4 = 0x40020044, CCR5 = 0x40020058, CCR6 = 0x4002006c,
    CCR7 = 0x40020080, MAP = 0x40010008, UART_DR = 0x40013804,
    PERIOD = 6000, HALF = 256, RING = 512
};
#define ISER UINT32_C(0xe000e100)
#define ISPR UINT32_C(0xe000e200)
#define TIM_GATE 2u
#define ADC_SW 0x001e0001u
#define ADC_TIM3_DMA 0x00180101u
#define DMA_TIM3_PCM 0x35a1u
#define ADSTP 0x08000000u
#define HT 0x04u
#define TC 0x02u
#define TE 0x08u
#define OVR 0x20u
#define SRAM_ADDRESS 0x20002000u

struct reg { uint32_t addr, value; };
struct hw {
    struct reg regs[64], initial[64];
    size_t nr;
    volatile uint16_t *ring;
    uint32_t now, count, phase, mapped;
    uint32_t cycle_reads, writes, gate_writes, compare_at_cycle, inject_addr;
    unsigned inject_samples, inject_cycles, enable_attempts;
    bool frozen, stall, jam_dma_off, jam_adc_stop, jam_restore, jam_start;
    bool advancing, raw_invalid, terminal_zero, leave_adc_overrun;
};

static uint32_t *reg(struct hw *h, uint32_t a)
{
    for (size_t i = 0; i < h->nr; ++i)
        if (h->regs[i].addr == a) return &h->regs[i].value;
    assert(!"unexpected register access");
    return NULL;
}
#define R(a) (*reg(h, (a)))

static uint16_t value(uint32_t sequence) { return (uint16_t)((sequence * 17u + 9u) & 4095u); }

static void advance(struct hw *h, uint32_t cycles)
{
    assert(!h->advancing);
    h->advancing = true;
    if (!h->frozen) h->now += cycles;
    if (R(TIM_CR1) & 1u) {
        assert(R(APBENR1) & TIM_GATE);
        assert(R(TIM_ARR) == PERIOD - 1u && R(TIM_PSC) == 0u);
        assert(R(TIM_CR2) == 0x20u && R(TIM_DIER) == 0u);
        assert((R(ADC_SQR3) & 31u) == 4u);
        h->phase += cycles;
        while (h->phase >= PERIOD) {
            h->phase -= PERIOD;
            R(TIM_SR) |= 1u;
            if (R(ADC_CR2) != ADC_TIM3_DMA || !(R(CCR) & 1u) || h->stall)
                continue;
            assert(R(CCR) == DMA_TIM3_PCM && (R(MAP) & 63u) == 0u);
            assert(R(PAR) == ADC_DR && R(MAR) == h->mapped && h->ring);
            assert(R(NDTR) && R(NDTR) <= RING);
            h->ring[RING - R(NDTR)] = h->raw_invalid ? 4096u : value(h->count);
            ++h->count;
            --R(NDTR);
            R(ADC_SR) |= 0x10u; /* STRT can stay latched, EOC cleared by DMA DR read */
            if (R(NDTR) == HALF) R(ISR) |= HT | 1u;
            if (!R(NDTR)) {
                R(NDTR) = RING;
                R(ISR) |= TC | 1u;
            }
        }
        R(TIM_CNT) = h->phase;
    }
    h->advancing = false;
}

static uint32_t rd(void *ctx, uint32_t a)
{
    struct hw *h = ctx;
    if (h->inject_addr == a) {
        h->inject_addr = 0u;
        advance(h, h->inject_cycles);
    }
    if (a == NDTR && h->terminal_zero) {
        h->terminal_zero = false;
        return 0u;
    }
    if (a >= TIM_CR1 && a <= TIM_ARR) assert(R(APBENR1) & TIM_GATE);
    return R(a);
}

static void wr(void *ctx, uint32_t a, uint32_t v)
{
    struct hw *h = ctx;
    ++h->writes;
    switch (a) {
    case APBENR1:
        assert(((R(a) ^ v) & ~TIM_GATE) == 0u);
        if (!(v & TIM_GATE)) assert(!(R(TIM_CR1) & 1u));
        ++h->gate_writes;
        break;
    case IFCR:
        assert(v == HT || v == TC || v == 15u);
        R(ISR) &= ~v;
        if (!(R(ISR) & 14u)) R(ISR) &= ~1u;
        return;
    case MAP:
        assert(!(R(CCR) & 1u));
        assert(((R(a) ^ v) & ~63u) == 0u);
        break;
    case PAR: case NDTR: case MAR:
        assert(!(R(CCR) & 1u));
        if (h->jam_restore && a == PAR && v != ADC_DR) return;
        break;
    case CCR:
        if (v & 1u) {
            assert(v == DMA_TIM3_PCM);
            assert(R(NDTR) == RING && !(R(MAP) & 63u) && R(PAR) == ADC_DR);
            ++h->enable_attempts;
        } else if (h->jam_dma_off) return;
        break;
    case TIM_CR1:
        if (v == 0u && h->leave_adc_overrun) R(ADC_SR) |= OVR;
        if (v == 1u) {
            assert(R(CCR) == DMA_TIM3_PCM && R(ADC_CR2) == ADC_TIM3_DMA);
            assert(R(TIM_CR2) == 0x20u && R(TIM_ARR) == PERIOD - 1u);
            if (h->jam_start) return;
        }
        break;
    case TIM_EGR:
        assert(v == 1u && R(TIM_CR2) == 0u && R(ADC_CR2) != ADC_TIM3_DMA);
        R(TIM_CNT) = h->phase = 0u;
        R(TIM_SR) |= 1u;
        return;
    case TIM_SR: case ADC_SR:
        R(a) &= v; /* W0C */
        return;
    case ADC_CR1:
        assert(v == ADSTP && R(TIM_CR1) == 0u && !(R(ADC_CR2) & 0x100000u));
        if (!h->jam_adc_stop) v = 0u;
        break;
    case ADC_CR2:
        assert(R(TIM_CR1) == 0u);
        if (!v && !h->jam_adc_stop) R(ADC_CR1) = 0u;
        break;
    case TIM_CR2: case TIM_ARR: case TIM_CNT:
        assert(R(TIM_CR1) == 0u);
        break;
    default:
        assert(!"write to unowned register");
    }
    R(a) = v;
}

static uint32_t cycles(void *ctx)
{
    struct hw *h = ctx;
    if (++h->cycle_reads == h->compare_at_cycle)
        advance(h, h->inject_samples * PERIOD);
    return h->now;
}

static uint32_t dma_address(void *ctx, volatile uint16_t *ring)
{
    struct hw *h = ctx;
    h->ring = ring;
    return h->mapped;
}

static void init(struct hw *h, recorder_dma_io_t *io)
{
    static const struct reg defaults[] = {
        {RCC_CR, 0x200000}, {RCC_CFGR, 0}, {AHBRSTR, 0}, {APBRSTR1, 0}, {APBRSTR2, 0},
        {IOPENR, 3}, {AHBENR, 5}, {APBENR1, 0x20080000}, {APBENR2, 0x201},
        {GPIOA, 0x5300}, {DAC_CR, 0x3f}, {DAC_DOR, 2048}, {ISER, 0}, {ISPR, 0},
        {ADC_SR, 0}, {ADC_CR1, 0}, {ADC_CR2, ADC_SW}, {ADC_SMPR3, 0x05005000},
        {ADC_SQR1, 0}, {ADC_SQR3, 4},
        {TIM_CR1, 0}, {TIM_CR2, 0}, {TIM_SMCR, 0}, {TIM_DIER, 0}, {TIM_SR, 0},
        {TIM_CCMR1, 0}, {TIM_CCMR2, 0}, {TIM_CCER, 0}, {TIM_CNT, 123},
        {TIM_PSC, 0}, {TIM_ARR, 65535},
        {ISR, 0x70}, {CCR, 0x20aa}, {NDTR, 123}, {PAR, 0x4000380c},
        {MAR, 0x20000280}, {CCR2, 0x20a1}, {NDTR2, 128}, {PAR2, UART_DR},
        {MAR2, 0x20003f00}, {CCR3, 0}, {CCR4, 0},
        {CCR5, 0}, {CCR6, 0}, {CCR7, 0}, {MAP, 0x051b0706}
    };
    *h = (struct hw){ .nr = sizeof defaults / sizeof *defaults, .mapped = SRAM_ADDRESS };
    memcpy(h->regs, defaults, sizeof defaults);
    memcpy(h->initial, defaults, sizeof defaults);
    *io = (recorder_dma_io_t){ h, rd, wr, cycles, dma_address };
}

static void baseline(struct hw *h, uint32_t a, uint32_t v)
{
    R(a) = v;
    memcpy(h->initial, h->regs, h->nr * sizeof h->regs[0]);
}

static void restored(const struct hw *h)
{
    for (size_t i = 0; i < h->nr; ++i)
        assert(h->regs[i].value == h->initial[i].value);
}

static void expect_pcm(const uint16_t *pcm, uint32_t seq)
{
    for (unsigned i = 0; i < HALF; ++i) assert(pcm[i] == value(seq + i));
}

static void capture_wraps(void)
{
    struct hw m, *h = &m;
    recorder_dma_io_t io;
    recorder_dma_capture_t c = {0}, other = {0};
    uint16_t pcm[HALF];
    init(h, &io);
    h->now = UINT32_MAX - 9000u;
    assert(recorder_dma_capture_stop(&c) == REC_DMA_OK);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_IDLE);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    assert(recorder_dma_capture_start(&other, &io) == REC_DMA_BUSY);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_BUSY);
    assert(recorder_dma_capture_read(&c, (uint16_t *)(void *)c.ring) == REC_DMA_BAD_ARG);
    memset(pcm, 0x63, sizeof pcm);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_WAIT);
    for (unsigned i = 0; i < HALF; ++i) assert(pcm[i] == 0x6363u);
    advance(h, (HALF - 1u) * PERIOD + PERIOD - 1u);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_WAIT);
    advance(h, 1u);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_HALF);
    expect_pcm(pcm, 0u);
    assert(R(ISR) == 0x70u);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_WAIT);
    advance(h, HALF * PERIOD);
    h->terminal_zero = true; /* circular reload boundary */
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_HALF);
    expect_pcm(pcm, HALF);
    advance(h, (HALF + 19u) * PERIOD); /* half is still immutable at read */
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_HALF);
    expect_pcm(pcm, RING);
    advance(h, 7u * PERIOD);
    assert(recorder_dma_capture_stop(&c) == REC_DMA_OK);
    assert(recorder_dma_capture_stop(&c) == REC_DMA_OK);
    restored(h);
    const uint32_t produced = h->count;
    advance(h, RING * PERIOD);
    assert(h->count == produced);
    assert(h->gate_writes == 2u);
    /* Previously-on TIM3 and a software trigger bit initially clear. */
    baseline(h, APBENR1, R(APBENR1) | TIM_GATE);
    baseline(h, ADC_CR2, ADC_SW & ~0x100000u);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    assert(recorder_dma_capture_stop(&c) == REC_DMA_OK);
    restored(h);
    assert(h->gate_writes == 2u);
}

static void refusal(void)
{
    struct hw m, *h = &m;
    recorder_dma_io_t io;
    recorder_dma_capture_t c = {0};
    static const struct reg rejected[] = {
        {CCR, 1}, {ISR, 0x78}, {CCR2, 0x20b1}, {PAR2, 0x40004404}, {MAP, 0x506},
        {NDTR2, 257}, {MAR2, SRAM_ADDRESS + 256u},
        {CCR3, 1}, {CCR7, 0x20b1}, {ADC_CR1, 0x20}, {ADC_CR2, ADC_SW | 0x100},
        {ADC_SR, 0x10}, {ADC_SR, OVR}, {ADC_SMPR3, 0}, {ADC_SQR3, 8},
        {ADC_SQR1, 1u << 20}, {DAC_DOR, 2047}, {GPIOA, 0}, {RCC_CR, 0},
        {RCC_CFGR, 0x4000}, {AHBENR, 0}, {APBENR2, 1}, {IOPENR, 0},
        {APBRSTR1, TIM_GATE}, {AHBRSTR, 1}, {APBRSTR2, 0x200},
        {ISER, 1u << 9}, {ISPR, 1u << 16}
    };
    for (size_t i = 0; i < sizeof rejected / sizeof *rejected; ++i) {
        init(h, &io);
        baseline(h, rejected[i].addr, rejected[i].value);
        assert(recorder_dma_capture_start(&c, &io) == REC_DMA_BUSY);
        assert(h->writes == 0u);
        restored(h);
    }
    init(h, &io);
    baseline(h, TIM_SR, 1u);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_BUSY);
    assert(h->writes == 2u && h->gate_writes == 2u);
    restored(h);
    init(h, &io);
    h->mapped = 0x20003f00u;
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_BAD_ARG);
    assert(h->writes == 0u);
    restored(h);
}

static void losses(void)
{
    struct hw m, *h = &m;
    recorder_dma_io_t io;
    recorder_dma_capture_t c = {0};
    uint16_t pcm[HALF];
    init(h, &io);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    advance(h, RING * PERIOD); /* NDTR aliases initial value */
    assert(R(NDTR) == RING);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_RING);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_RING);
    assert(recorder_dma_capture_stop(&c) == REC_DMA_GAP_RING);
    restored(h);

    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    advance(h, (RING - 1u) * PERIOD);
    h->compare_at_cycle = h->cycle_reads + 3u; /* producer gets opposite half during copy */
    h->inject_samples = 2u;
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_RING);
    restored(h);

    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    advance(h, HALF * PERIOD - 1u);
    h->inject_addr = NDTR;
    h->inject_cycles = 1u; /* flag changes during the initial observation */
    const uint32_t seq = h->count - (HALF - 1u);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_HALF);
    expect_pcm(pcm, seq);
    advance(h, HALF * PERIOD);
    assert(recorder_dma_capture_stop(&c) == REC_DMA_GAP_RING); /* undelivered */
    restored(h);

    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    advance(h, HALF * PERIOD);
    R(ISR) &= ~(HT | 1u); /* phase and flags must agree */
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_RING);
    restored(h);
}

static void clock_faults(void)
{
    struct hw m, *h = &m;
    recorder_dma_io_t io;
    recorder_dma_capture_t c = {0};
    uint16_t pcm[HALF];
    for (unsigned i = 0; i < 5u; ++i) {
        init(h, &io);
        assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
        advance(h, 24u * PERIOD);
        assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_WAIT);
        switch (i) {
        case 0: h->now += 480000u; break; /* SysTick-sized forward jump */
        case 1: h->now -= 480000u; break;
        case 2: h->frozen = true; advance(h, 2u * PERIOD); break;
        case 3: h->stall = true; advance(h, 2u * PERIOD); break;
        default: h->now += 2u * RING * PERIOD; break;
        }
        assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_CLOCK);
        restored(h);
    }
}

static void faults_and_retry(void)
{
    struct hw m, *h = &m;
    recorder_dma_io_t io;
    recorder_dma_capture_t c = {0}, other = {0};
    uint16_t pcm[HALF];
    init(h, &io);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    R(ISR) |= TE | 1u;
    R(CCR) &= ~1u; /* transfer error can auto-disable DMA */
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_DMA);
    restored(h);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    R(ADC_SR) = OVR;
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_ADC);
    restored(h);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    h->leave_adc_overrun = true; /* final ADC fault after stop's last poll */
    assert(recorder_dma_capture_stop(&c) == REC_DMA_GAP_ADC);
    h->leave_adc_overrun = false;
    restored(h);
    h->raw_invalid = true;
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    advance(h, HALF * PERIOD);
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_SAMPLE);
    h->raw_invalid = false;
    restored(h);
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
    R(CCR7) = 1u;
    assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_GAP_STATE);
    assert(R(CCR7) == 1u); /* never stops or modifies a competitor */
    R(CCR7) = 0u;
    restored(h);
    h->jam_start = true;
    assert(recorder_dma_capture_start(&c, &io) == REC_DMA_GAP_STATE);
    h->jam_start = false;
    restored(h);

    for (unsigned i = 0; i < 3u; ++i) {
        assert(recorder_dma_capture_start(&c, &io) == REC_DMA_OK);
        h->jam_dma_off = i == 0u;
        h->jam_adc_stop = i == 1u;
        h->jam_restore = i == 2u;
        assert(recorder_dma_capture_stop(&c) == REC_DMA_CLEANUP_PENDING);
        assert(recorder_dma_capture_read(&c, pcm) == REC_DMA_CLEANUP_PENDING);
        assert(recorder_dma_capture_start(&other, &io) == REC_DMA_BUSY);
        assert(R(TIM_CR1) == 0u && R(ADC_CR2) == 0u);
        assert(R(APBENR1) & TIM_GATE);
        if (h->jam_dma_off) assert(R(CCR) & 1u && R(MAR) == h->mapped);
        const unsigned attempts = h->enable_attempts;
        assert(recorder_dma_capture_stop(&c) == REC_DMA_CLEANUP_PENDING);
        h->jam_dma_off = h->jam_adc_stop = h->jam_restore = false;
        if (i == 1u) R(ADC_CR1) = 0u; /* delayed ADSTP acknowledgement */
        assert(recorder_dma_capture_stop(&c) == REC_DMA_GAP_STATE);
        assert(h->enable_attempts == attempts);
        restored(h);
    }
}

int main(void)
{
    capture_wraps();
    refusal();
    losses();
    clock_faults();
    faults_and_retry();
    puts("recorder DMA capture model passed");
    return 0;
}
