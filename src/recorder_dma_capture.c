#include "recorder_dma_capture.h"

#include <stddef.h>
#include <stdbool.h>

/* Host-only register model. For Cortex-M0+ sizing, retain the private model
 * functions in the .o, but keep all public ARM entries unconditional refusals.
 * There is intentionally no direct MMIO adapter. */
#if (defined(HOST_TEST) && !defined(__arm__) && !defined(__thumb__) && !defined(__aarch64__)) || defined(REC_DMA_SIZE_MODEL)
#if defined(REC_DMA_SIZE_MODEL)
#define MODEL __attribute__((used))
#else
#define MODEL
#endif

/* v7.0.0.tar.gz: Drivers/CMSIS/Device/PY32F071/Include/py32f071xB.h
 * (peripheral bases, register structs, DMA/ADC/TIM/RCC masks and IRQn).
 * Drivers/PY32F071_HAL_Driver/Inc/py32f071_ll_{adc,rcc,tim,system}.h:
 * TIM3_TRGO=ADC_CR2_EXTSEL_2, TRGO_UPDATE=TIM_CR2_MMS_1,
 * ADC DMA unlimited=CR2.DMA, ADC clock PCLK/4, ADC1 DMA map=0.
 * Use bit positions, not the inconsistent hex comments in the CMSIS header. */
#define BIT(n)          (1u << (n))
#define RCC_CR          0x40021000u
#define RCC_CFGR        0x40021008u
#define RCC_AHBRSTR     0x40021028u
#define RCC_APBRSTR1    0x4002102cu
#define RCC_APBRSTR2    0x40021030u
#define RCC_IOPENR      0x40021034u
#define RCC_AHBENR      0x40021038u
#define RCC_APBENR1     0x4002103cu
#define RCC_APBENR2     0x40021040u
#define DMA_CLK         BIT(0)
#define TIM3_CLK        BIT(1)
#define DAC_CLK         BIT(29)
#define SYSCFG_CLK      BIT(0)
#define ADC_CLK         BIT(9)
#define ADC_DIV         (3u << 21)
#define ADC_DIV4        BIT(21)
#define BUS_PRESCALERS  ((15u << 8) | (7u << 12))
#define GPIOA_MODER     0x50000000u
#define GPIOA_CLK       BIT(0)
#define PA4_ANALOG      (3u << 8)
#define DAC_CR          0x40007400u
#define DAC_DOR1        0x4000742cu
#define NVIC_ISER       0xe000e100u
#define NVIC_ISPR       0xe000e200u
#define OWNER_IRQS      (BIT(9) | BIT(12) | BIT(16))

#define ADC_SR          0x40012400u
#define ADC_CR1         0x40012404u
#define ADC_CR2         0x40012408u
#define ADC_SMPR3       0x40012414u
#define ADC_SQR1        0x40012430u
#define ADC_SQR3        0x40012438u
#define ADC_DR          0x40012450u
#define ADC_OVER        BIT(5)
#define ADC_ADSTP       BIT(27)
#define ADC_ADON        BIT(0)
#define ADC_DMA         BIT(8)
#define ADC_EXTTRIG     BIT(20)
#define ADC_SW_MODE     ((7u << 17) | ADC_ADON)
#define ADC_TIM3_MODE   (BIT(19) | ADC_ADON | ADC_DMA | ADC_EXTTRIG)

#define TIM_CR1         0x40000400u
#define TIM_CR2         0x40000404u
#define TIM_SMCR        0x40000408u
#define TIM_DIER        0x4000040cu
#define TIM_SR          0x40000410u
#define TIM_EGR         0x40000414u
#define TIM_CCMR1       0x40000418u
#define TIM_CCMR2       0x4000041cu
#define TIM_CCER        0x40000420u
#define TIM_CNT         0x40000424u
#define TIM_PSC         0x40000428u
#define TIM_ARR         0x4000042cu
#define TIM_CEN         BIT(0)
#define TIM_UG          BIT(0)
#define TIM_TRGO_UPDATE BIT(5)

#define DMA_ISR         0x40020000u
#define DMA_IFCR        0x40020004u
#define DMA_CCR         0x40020008u
#define DMA_NDTR        0x4002000cu
#define DMA_PAR         0x40020010u
#define DMA_MAR         0x40020014u
#define DMA_CCR_CH(n)   (DMA_CCR + 0x14u * ((n) - 1u))
#define DMA_EN          BIT(0)
#define DMA_GI          BIT(0)
#define DMA_TC          BIT(1)
#define DMA_HT          BIT(2)
#define DMA_TE          BIT(3)
#define DMA_HALVES      (DMA_HT | DMA_TC)
#define DMA_FLAGS       (DMA_GI | DMA_HALVES | DMA_TE)
#define DMA_CIRC        BIT(5)
#define DMA_MINC        BIT(7)
#define DMA_HIGH        BIT(13)
#define DMA_VERY_HIGH   (3u << 12)
#define DMA_MODE        (DMA_CIRC | DMA_MINC | BIT(8) | BIT(10) | DMA_VERY_HIGH)
#define DMA_UART_MODE   (DMA_CIRC | DMA_MINC | DMA_HIGH | DMA_EN)
#define DMA_MAP         0x40010008u /* SYSCFG_CFGR3 */
#define DMA_MAP_MASK    0x3fu
#define UART1_DR        0x40013804u
#define UART1_RX_MAP    (7u << 8)
#define UART_RX_BYTES   256u /* App/driver/uart.c, UART_DMA_Buffer */
#define SRAM_FIRST      0x20000000u
#define SRAM_END        0x20004000u /* Core/py32f071xb.ld */

#define HALF_CYCLES     (REC_DMA_PERIOD_CYCLES * REC_DMA_HALF_SAMPLES)
#define RING_MASK       (REC_DMA_RING_SAMPLES - 1u)
#define PHASE_WINDOW    ((REC_DMA_RING_SAMPLES + 1u) * REC_DMA_PERIOD_CYCLES)

/* App/driver/uart.c configures circular byte RX on DMA2. Admit just that shape
 * without touching its registers/flags. Refuse DMA3..7, including intermediate
 * brightness DMA7 (App/driver/backlight.c, TIM7 update). Arbitration under
 * UART traffic, bus/ADC clock behavior and ADC startup are not HW-qualified.
 * Core/Src/main.c takes 48 MHz from the bootloader; strict no AHB/APB divide
 * here plus a coherent external time source are model prerequisites. */
enum { LEASE_NONE, LEASE_GATE, LEASE_ACTIVE, LEASE_STOPPING, LEASE_RESTORE };
static recorder_dma_capture_t *owner;

#define RD(a)    c->io->read32(c->io->ctx, (a))
#define WR(a,v)  c->io->write32(c->io->ctx, (a), (v))
#define CYCLES() c->io->cycles_48mhz(c->io->ctx)

static void remember_fault(recorder_dma_capture_t *c, recorder_dma_result_t f)
{
    if (c->fault == REC_DMA_OK)
        c->fault = f;
}

static recorder_dma_result_t pending(recorder_dma_capture_t *c)
{
    remember_fault(c, REC_DMA_GAP_STATE);
    return REC_DMA_CLEANUP_PENDING;
}

static bool is_clear(recorder_dma_capture_t *c, uint32_t a, uint32_t bits)
{
    /* Independent of clock health (a faulty clock can be the reason to stop). */
    for (unsigned i = 0; i < 32u; ++i)
        if (!(RD(a) & bits))
            return true;
    return false;
}

static recorder_dma_result_t assess_flags(uint32_t dma, uint32_t adc,
                                          uint32_t lost)
{
    if (dma & DMA_TE) return REC_DMA_GAP_DMA;
    if (adc & ADC_OVER) return REC_DMA_GAP_ADC;
    if (dma & lost) return REC_DMA_GAP_RING;
    return REC_DMA_OK;
}

static recorder_dma_result_t cleanup(recorder_dma_capture_t *c)
{
    if (c->lease == LEASE_STOPPING) {
        /* No new TRGO; block new ADC triggers; wait for ADSTP (vendor
         * ADC_ConversionStop), power ADC down and stop channel 1. Keep the
         * lease and all pointers pinned if any stop fails to acknowledge. */
        WR(TIM_CR1, 0u);
        const bool timer_stopped = is_clear(c, TIM_CR1, TIM_CEN);
        const uint32_t adc = RD(ADC_CR2);
        /* No unsafe ADC re-enable when retrying a partial shutdown. */
        if (adc & ADC_ADON) {
            WR(ADC_CR2, adc & ~ADC_EXTTRIG);
            WR(ADC_CR1, ADC_ADSTP);
        }
        const bool adc_stopped = is_clear(c, ADC_CR1, ADC_ADSTP);
        WR(ADC_CR2, 0u);
        const bool adc_off = is_clear(c, ADC_CR2, ADC_ADON | ADC_DMA | ADC_EXTTRIG);
        WR(DMA_CCR, 0u);
        const bool dma_off = is_clear(c, DMA_CCR, DMA_EN);
        if (!timer_stopped || !adc_stopped || !adc_off || !dma_off)
            return pending(c);

        /* Close the race between the last poll and disabling the producer.
         * A final completed half or fault invalidates an otherwise clean stop. */
        const uint32_t flags = RD(DMA_ISR);
        remember_fault(c, assess_flags(flags, RD(ADC_SR), DMA_HALVES));
        c->lease = LEASE_RESTORE;
    }
    if (c->lease == LEASE_RESTORE) {
        WR(DMA_IFCR, DMA_FLAGS); /* only CH1, no clearing channels 2..7 */
        WR(DMA_PAR, c->dma_par);
        WR(DMA_MAR, c->dma_mar);
        WR(DMA_NDTR, c->dma_ndtr);
        WR(DMA_CCR, c->dma_ccr); /* saved EN=0 */
        WR(DMA_MAP, (RD(DMA_MAP) & ~DMA_MAP_MASK) | c->dma_map);
        WR(TIM_CR2, 0u);
        /* PSC=0 both before and after. ARR not preloaded, restore CNT last.
         * No second UG on restore, so no extra pulse to other consumers. */
        WR(TIM_ARR, c->tim_arr);
        WR(TIM_CNT, c->tim_cnt);
        WR(TIM_SR, 0u);         /* baseline required SR=0 (W0C) */
        WR(ADC_SR, 0u);         /* baseline required SR=0 (W0C) */
        if (RD(DMA_PAR) != c->dma_par || RD(DMA_MAR) != c->dma_mar ||
            RD(DMA_NDTR) != c->dma_ndtr || RD(DMA_CCR) != c->dma_ccr ||
            (RD(DMA_MAP) & DMA_MAP_MASK) != c->dma_map || (RD(DMA_ISR) & DMA_FLAGS) ||
            RD(TIM_CR1) || RD(TIM_CR2) || RD(TIM_ARR) != c->tim_arr ||
            RD(TIM_CNT) != c->tim_cnt || RD(TIM_SR) || RD(ADC_SR) || RD(ADC_CR1))
            return pending(c);
        WR(ADC_CR2, c->adc_cr2);
        if (RD(ADC_CR2) != c->adc_cr2)
            return pending(c);
        c->lease = LEASE_GATE;
    }
    if (c->lease == LEASE_GATE) {
        const uint32_t rcc = RD(RCC_APBENR1);
        if ((rcc & TIM3_CLK) != c->tim_gate)
            WR(RCC_APBENR1, (rcc & ~TIM3_CLK) | c->tim_gate);
        if ((RD(RCC_APBENR1) & TIM3_CLK) != c->tim_gate)
            return pending(c);
        c->lease = LEASE_NONE;
        owner = NULL;
        c->io = NULL;
    }
    return c->fault;
}

static recorder_dma_result_t finish(recorder_dma_capture_t *c, recorder_dma_result_t why)
{
    remember_fault(c, why);
    c->lease = LEASE_STOPPING;
    return cleanup(c);
}

static bool no_competing_dma(recorder_dma_capture_t *c, uint32_t mar)
{
    const uint32_t uart = RD(DMA_CCR_CH(2));
    if (uart & DMA_EN) {
        const uint32_t uart_mar = RD(DMA_MAR + 0x14u);
        if (uart != DMA_UART_MODE || (RD(DMA_MAP) & (DMA_MAP_MASK << 8)) != UART1_RX_MAP ||
            RD(DMA_PAR + 0x14u) != UART1_DR || RD(DMA_NDTR + 0x14u) > UART_RX_BYTES ||
            uart_mar < SRAM_FIRST || uart_mar > SRAM_END - UART_RX_BYTES ||
            (uart_mar < mar + sizeof c->ring && mar < uart_mar + UART_RX_BYTES))
            return false;
    }
    for (unsigned i = 3; i <= 7u; ++i)
        if (RD(DMA_CCR_CH(i)) & DMA_EN)
            return false;
    return true;
}

static bool ready(recorder_dma_capture_t *c)
{
    if ((RD(RCC_CFGR) & BUS_PRESCALERS) || (RD(RCC_CR) & ADC_DIV) != ADC_DIV4 ||
        !(RD(RCC_IOPENR) & GPIOA_CLK) || !(RD(RCC_AHBENR) & DMA_CLK) ||
        (RD(RCC_APBENR2) & (ADC_CLK | SYSCFG_CLK)) != (ADC_CLK | SYSCFG_CLK) ||
        !(RD(RCC_APBENR1) & DAC_CLK) || (RD(RCC_AHBRSTR) & DMA_CLK) ||
        (RD(RCC_APBRSTR1) & TIM3_CLK) || (RD(RCC_APBRSTR2) & (ADC_CLK | SYSCFG_CLK)) ||
        ((RD(NVIC_ISER) | RD(NVIC_ISPR)) & OWNER_IRQS))
        return false;
    c->adc_cr2 = RD(ADC_CR2);
    c->dma_ccr = RD(DMA_CCR);
    c->dma_map = RD(DMA_MAP) & DMA_MAP_MASK;
    if ((c->adc_cr2 & ~ADC_EXTTRIG) != ADC_SW_MODE || RD(ADC_CR1) || RD(ADC_SR) ||
        (RD(ADC_SQR1) & (15u << 20)) || (RD(ADC_SQR3) & 31u) != 4u ||
        (RD(ADC_SMPR3) & (7u << 12)) != (5u << 12) ||
        (RD(GPIOA_MODER) & PA4_ANALOG) != PA4_ANALOG ||
        RD(DAC_CR) != 0x3fu || RD(DAC_DOR1) != 2048u ||
        (c->dma_ccr & DMA_EN) || (RD(DMA_ISR) & DMA_FLAGS))
        return false;
    return true;
}

static MODEL recorder_dma_result_t model_start(recorder_dma_capture_t *c,
                                                const recorder_dma_io_t *io)
{
    if (!c || !io || !io->read32 || !io->write32 || !io->cycles_48mhz || !io->dma_address)
        return REC_DMA_BAD_ARG;
    if (owner)
        return REC_DMA_BUSY;
    c->io = io;
    if (!ready(c)) {
        c->io = NULL;
        return REC_DMA_BUSY;
    }
    const uint32_t mar = io->dma_address(io->ctx, c->ring);
    if ((mar & 1u) || mar < SRAM_FIRST || mar > SRAM_END - sizeof c->ring) {
        c->io = NULL;
        return REC_DMA_BAD_ARG;
    }
    if (!no_competing_dma(c, mar)) {
        c->io = NULL;
        return REC_DMA_BUSY;
    }
    const uint32_t gate = RD(RCC_APBENR1);
    c->tim_gate = gate & TIM3_CLK;
    c->fault = REC_DMA_OK;
    c->lease = LEASE_GATE; /* only the gate, until all ownership checks pass */
    owner = c;
    if (!c->tim_gate)
        WR(RCC_APBENR1, gate | TIM3_CLK);
    if (!(RD(RCC_APBENR1) & TIM3_CLK) || RD(TIM_CR1) || RD(TIM_CR2) ||
        RD(TIM_SMCR) || RD(TIM_DIER) || RD(TIM_SR) || RD(TIM_CCER) ||
        RD(TIM_CCMR1) || RD(TIM_CCMR2) || RD(TIM_PSC)) {
        return cleanup(c) == REC_DMA_OK ? REC_DMA_BUSY : REC_DMA_CLEANUP_PENDING;
    }
    c->tim_arr = RD(TIM_ARR);
    c->tim_cnt = RD(TIM_CNT);
    c->dma_ndtr = RD(DMA_NDTR);
    c->dma_par = RD(DMA_PAR);
    c->dma_mar = RD(DMA_MAR);
    c->ring_addr = mar;
    c->lease = LEASE_ACTIVE;

    WR(TIM_ARR, REC_DMA_PERIOD_CYCLES - 1u);
    WR(TIM_EGR, TIM_UG); /* before MMS/ADC external trigger are armed */
    WR(TIM_SR, 0u);
    WR(TIM_CR2, TIM_TRGO_UPDATE);
    WR(DMA_MAP, RD(DMA_MAP) & ~DMA_MAP_MASK);
    WR(DMA_PAR, ADC_DR);
    WR(DMA_MAR, mar);
    WR(DMA_NDTR, REC_DMA_RING_SAMPLES);
    WR(DMA_CCR, DMA_MODE | DMA_EN);
    WR(ADC_CR2, ADC_TIM3_MODE);
    if (RD(TIM_ARR) != REC_DMA_PERIOD_CYCLES - 1u || RD(TIM_CNT) ||
        RD(TIM_CR2) != TIM_TRGO_UPDATE || (RD(DMA_MAP) & DMA_MAP_MASK) ||
        RD(DMA_PAR) != ADC_DR || RD(DMA_MAR) != mar || RD(DMA_NDTR) != REC_DMA_RING_SAMPLES ||
        RD(DMA_CCR) != (DMA_MODE | DMA_EN) || RD(ADC_CR2) != ADC_TIM3_MODE)
        return finish(c, REC_DMA_GAP_STATE);
    c->progress = 0u;
    c->expected = DMA_HT;
    c->epoch = c->last_cycles = CYCLES(); /* never rebase to when polled */
    WR(TIM_CR1, TIM_CEN);
    if (RD(TIM_CR1) != TIM_CEN)
        return finish(c, REC_DMA_GAP_STATE);
    return REC_DMA_OK;
}

static recorder_dma_result_t observe(recorder_dma_capture_t *c)
{
    /* ISR brackets CNDTR: never infer new data from flags alone or count
     * alone. At circular reload CNDTR can briefly be zero. A bounded retry
     * handles phase skew at boundaries; it does not wait for new samples. */
    for (unsigned tries = 0; tries < 4u; ++tries) {
        const uint32_t t0 = CYCLES();
        const uint32_t f0 = RD(DMA_ISR) & DMA_FLAGS;
        const uint32_t n = RD(DMA_NDTR);
        const uint32_t f1 = RD(DMA_ISR) & DMA_FLAGS;
        const uint32_t adc = RD(ADC_SR);
        const uint32_t t1 = CYCLES();
        const recorder_dma_result_t fault = assess_flags(f0 | f1, adc, c->expected ^ DMA_HALVES);
        if (fault != REC_DMA_OK) return fault;
        if (RD(TIM_CR1) != TIM_CEN || RD(TIM_CR2) != TIM_TRGO_UPDATE ||
            RD(TIM_ARR) != REC_DMA_PERIOD_CYCLES - 1u || RD(TIM_DIER) ||
            RD(DMA_CCR) != (DMA_MODE | DMA_EN) || (RD(DMA_MAP) & DMA_MAP_MASK) ||
            RD(DMA_MAR) != c->ring_addr || RD(DMA_PAR) != ADC_DR ||
            RD(ADC_CR2) != ADC_TIM3_MODE || (RD(ADC_SQR3) & 31u) != 4u ||
            !no_competing_dma(c, c->ring_addr)) return REC_DMA_GAP_STATE;
        if (t0 - c->last_cycles >= PHASE_WINDOW || t1 - t0 >= REC_DMA_PERIOD_CYCLES ||
            t1 - c->epoch >= PHASE_WINDOW) return REC_DMA_GAP_CLOCK;
        if (n > REC_DMA_RING_SAMPLES) return REC_DMA_GAP_RING;
        if (n == 0u || f0 != f1) continue;
        const uint32_t base = c->expected == DMA_HT ? 0u : REC_DMA_HALF_SAMPLES;
        const uint32_t p = (REC_DMA_RING_SAMPLES - n - base) & RING_MASK;
        const bool whole = (f1 & c->expected) != 0u;
        if (whole != (p >= REC_DMA_HALF_SAMPLES) || p < c->progress) continue;

        /* With one timer pulse per sample, completed count p cannot be early
         * and must be no more than one full sample slot behind the timer.
         * This also rejects the resident 10-ms timestamp race if injected.
         * The clock plus sticky HT/TC detect laps even at an aliased NDTR. */
        const uint32_t elapsed = t1 - c->epoch;
        if (elapsed < p * REC_DMA_PERIOD_CYCLES ||
            elapsed >= (p + 2u) * REC_DMA_PERIOD_CYCLES)
            return REC_DMA_GAP_CLOCK;
        c->last_cycles = t1;
        c->progress = (uint16_t)p;
        return whole ? REC_DMA_HALF : REC_DMA_WAIT;
    }
    return REC_DMA_GAP_RING;
}

static MODEL recorder_dma_result_t model_read(recorder_dma_capture_t *c, uint16_t *pcm)
{
    if (!c || !pcm) return REC_DMA_BAD_ARG;
    if (owner != c) return c->fault ? c->fault : REC_DMA_IDLE;
    if (c->lease != LEASE_ACTIVE) return REC_DMA_CLEANUP_PENDING;
    const uintptr_t out = (uintptr_t)pcm, src = (uintptr_t)c;
    if ((out & 1u) || (out >= src ? out - src < sizeof *c :
                        src - out < REC_DMA_HALF_SAMPLES * sizeof *pcm))
        return REC_DMA_BAD_ARG;
    recorder_dma_result_t r = observe(c);
    if (r == REC_DMA_WAIT) return r;
    if (r != REC_DMA_HALF) return finish(c, r);

    const unsigned offset = c->expected == DMA_HT ? 0u : REC_DMA_HALF_SAMPLES;
    uint16_t bits = 0u;
    for (unsigned i = 0; i < REC_DMA_HALF_SAMPLES; ++i) {
        const uint16_t v = c->ring[offset + i];
        bits |= v;
        pcm[i] = v;
    }
    /* Do not acknowledge before copying/revalidating. Opposite HT/TC latches
     * as soon as the producer returns to this half. Never clear it here. */
    r = observe(c);
    if (r != REC_DMA_HALF) return finish(c, r == REC_DMA_WAIT ? REC_DMA_GAP_RING : r);
    if (bits > 4095u) return finish(c, REC_DMA_GAP_SAMPLE);
    WR(DMA_IFCR, c->expected);
    c->expected ^= DMA_HALVES;
    c->epoch += HALF_CYCLES;
    c->progress -= REC_DMA_HALF_SAMPLES;
    return REC_DMA_HALF;
}

static MODEL recorder_dma_result_t model_stop(recorder_dma_capture_t *c)
{
    if (!c) return REC_DMA_BAD_ARG;
    if (owner != c) return c->fault;
    if (c->lease != LEASE_ACTIVE) return cleanup(c);
    const recorder_dma_result_t r = observe(c);
    return finish(c, r == REC_DMA_WAIT ? REC_DMA_OK : r == REC_DMA_HALF ? REC_DMA_GAP_RING : r);
}
#endif

/* Even HOST_TEST or sizing definitions cannot enable the public path on ARM. */
#if defined(HOST_TEST) && !defined(__arm__) && !defined(__thumb__) && !defined(__aarch64__)
#define START(c, i) model_start(c, i)
#define READ(c, p)  model_read(c, p)
#define STOP(c)     model_stop(c)
#else
#define START(c, i) ((void)(c), (void)(i), REC_DMA_UNSUPPORTED)
#define READ(c, p)  ((void)(c), (void)(p), REC_DMA_UNSUPPORTED)
#define STOP(c)     ((void)(c), REC_DMA_UNSUPPORTED)
#endif

recorder_dma_result_t recorder_dma_capture_start(recorder_dma_capture_t *c,
                                                 const recorder_dma_io_t *io)
{
    return START(c, io);
}

recorder_dma_result_t recorder_dma_capture_read(recorder_dma_capture_t *c,
                                                uint16_t pcm[REC_DMA_HALF_SAMPLES])
{
    return READ(c, pcm);
}

recorder_dma_result_t recorder_dma_capture_stop(recorder_dma_capture_t *c)
{
    return STOP(c);
}
