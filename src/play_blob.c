/* Relocatable audio playback blob (TIM6 + DAC1 on PA4 + DMA1 Ch3).
 * No libgcc/division needed; reuses G->buf for ADPCM reads so only ~265 B lives in .bss. */
#include "state.h"

#ifndef HOST_TEST
#define REG_RCC_AHBENR     (*(volatile uint32_t *)0x40021038u)
#define REG_RCC_APBENR1    (*(volatile uint32_t *)0x4002103Cu)
#define REG_RCC_APBENR2    (*(volatile uint32_t *)0x40021040u)
#define REG_SYSCFG_CFGR3   (*(volatile uint32_t *)0x40010008u)
#define REG_GPIOA_MODER    (*(volatile uint32_t *)0x50000000u)
#define REG_NVIC_ISER0     (*(volatile uint32_t *)0xE000E100u)
#define REG_NVIC_ICER0     (*(volatile uint32_t *)0xE000E180u)
#define REG_DMA_ISR        (*(volatile uint32_t *)0x40020000u)
#define REG_DMA_IFCR       (*(volatile uint32_t *)0x40020004u)
#define REG_DMA1_CCR3      (*(volatile uint32_t *)0x40020030u)
#define REG_DMA1_CNDTR3    (*(volatile uint32_t *)0x40020034u)
#define REG_DMA1_CPAR3     (*(volatile uint32_t *)0x40020038u)
#define REG_DMA1_CMAR3     (*(volatile uint32_t *)0x4002003Cu)
#define REG_DAC_CR         (*(volatile uint32_t *)0x40007400u)
#define REG_DAC_DHR12R1    (*(volatile uint32_t *)0x40007408u)
#define REG_DAC_SR         (*(volatile uint32_t *)0x40007434u)
#define TIM6_REG           ((volatile uint32_t *)0x40001000u)
#endif

#define DMA_CH23_IRQ_BIT   (1u << 10)
#define DMA_CCR3_PLAY      0x000025B1u
#define DAC_CR_PLAY        0x00001005u

#ifdef HOST_TEST
extern void host_play_hw_start(const app_api_t *a);
extern void host_play_hw_stop(const app_api_t *a);
extern int  host_play_poll_halves(void);
static uint16_t play_buf[PLAY_HALF * 2u];
static uint8_t eof_halves;
static void play_hw_stop(const app_api_t *a)  { host_play_hw_stop(a); }
static void play_hw_start(const app_api_t *a) { host_play_hw_start(a); }
#else
static struct {
    uint16_t dac_buf[PLAY_HALF * 2u];
    uint32_t r[7]; /* 0:moder 1:apb1 2:cfgr3 3:tim_cr1 4:dac_cr 5:dac_dhr 6:nvic */
    uint8_t  hw_on, eof_halves;
} P;
#define play_buf P.dac_buf

__attribute__((noinline))
static void play_hw_stop(const app_api_t *a)
{
    if (!P.hw_on)
        return;
    P.hw_on = 0;
    a->audio_path(false);
    TIM6_REG[0] = 0;
    REG_DMA1_CCR3 = 0;
    REG_DMA_IFCR = 0x0F00u;
    REG_DAC_CR = P.r[4];
    REG_DAC_DHR12R1 = P.r[5];
    TIM6_REG[0] = P.r[3];
    REG_SYSCFG_CFGR3 = P.r[2];
    REG_RCC_APBENR1 = P.r[1];
    REG_GPIOA_MODER = P.r[0];
    if (P.r[6] & DMA_CH23_IRQ_BIT)
        REG_NVIC_ISER0 = DMA_CH23_IRQ_BIT;
}

__attribute__((noinline))
static void play_hw_start(const app_api_t *a)
{
    a->set_af(APP_AF_MUTE);
    P.r[0] = REG_GPIOA_MODER;
    P.r[1] = REG_RCC_APBENR1;
    P.r[2] = REG_SYSCFG_CFGR3;
    P.r[3] = TIM6_REG[0];
    P.r[4] = REG_DAC_CR;
    P.r[5] = REG_DAC_DHR12R1;
    P.r[6] = REG_NVIC_ISER0;
    P.hw_on = 1;

    REG_NVIC_ICER0 = DMA_CH23_IRQ_BIT;
    REG_GPIOA_MODER = P.r[0] | (3u << 8);
    REG_RCC_AHBENR |= 1u;
    REG_RCC_APBENR1 = P.r[1] | (1u << 4) | (1u << 29);
    REG_RCC_APBENR2 |= 1u;
    TIM6_REG[0] = 0;
    REG_DMA1_CCR3 = 0;
    REG_DMA_IFCR = 0x0F00u;
    REG_DAC_SR = (1u << 13);
    REG_SYSCFG_CFGR3 = (P.r[2] & ~0x003F0000u) | 0x00010000u;
    REG_DMA1_CPAR3 = (uint32_t)&REG_DAC_DHR12R1;
    REG_DMA1_CMAR3 = (uint32_t)P.dac_buf;
    REG_DMA1_CNDTR3 = PLAY_HALF * 2u;
    REG_DMA1_CCR3 = DMA_CCR3_PLAY;
    REG_DAC_DHR12R1 = 2048u;
    REG_DAC_CR = 0x00001001u; /* EN1 | DMAEN1: wait DAC wakeup before TEN1 */
    for (volatile unsigned i = 0; i < 200u; ++i) {}
    TIM6_REG[10] = 0;
    TIM6_REG[11] = 5999u;
    TIM6_REG[1] = 0x20u;
    TIM6_REG[5] = 1u;
    REG_DAC_CR = DAC_CR_PLAY;
    TIM6_REG[0] = 1u;
}
#endif

static uint32_t clip_base(uint8_t packed_slot, uint8_t secs)
{
    return REC_FW_SLOT_BASE + (uint32_t)(packed_slot >> 4) * REC_FW_SLOT_STRIDE +
           REC_FW_SLOT_HDR + (uint32_t)(packed_slot & 0x0Fu) * (secs == REC_CLIP_8S ? 0x8000u : 0x4000u);
}

__attribute__((noinline))
static void play_fill(app_state_t *g, uint8_t half)
{
    const uint32_t base = clip_base(g->play_clip_idx, g->cfg.clip_secs) + REC_CLIP_HDR_SIZE;
    uint16_t *dst = &play_buf[half * PLAY_HALF];
    for (uint8_t i = 0; i < PLAY_HALF; ++i) {
        if (g->play_byte_pos >= g->play_clip_bytes && !g->play_nib_state) {
            dst[i] = 2048u;
            continue;
        }
        if (!g->play_nib_state) {
            if (g->play_io_pos >= g->play_io_len) {
                const uint16_t rem = (uint16_t)(g->play_clip_bytes - g->play_byte_pos);
                g->play_io_len = rem > 128u ? 128u : rem;
                if (!g->play_io_len) {
                    g->play_byte_pos = g->play_clip_bytes;
                    dst[i] = 2048u;
                    continue;
                }
                g->api->sys_storage_read(base + g->play_byte_pos, g->buf, g->play_io_len);
                g->play_io_pos = 0;
            }
            g->play_cur_byte = g->buf[g->play_io_pos++];
            g->play_byte_pos++;
            g->play_nib_state = 1;
            dst[i] = adpcm_decode(&g->codec, g->play_cur_byte & 0x0Fu);
        } else {
            g->play_nib_state = 0;
            dst[i] = adpcm_decode(&g->codec, g->play_cur_byte >> 4);
        }
    }
}

__attribute__((section(".text.entry"), used))
void blob_entry(app_state_t *g)
{
    const app_api_t *a = g->api;
    const uint8_t act = g->play_pact;
    if (act == PACT_STOP || act == PACT_PAUSE) {
        if (act == PACT_PAUSE)
            g->play_accum_ms = a->ticks_ms() - g->play_start_ms;
        play_hw_stop(a);
        if (act == PACT_STOP) {
            a->set_af(g->rx_af);
            g->play_active = 0;
        }
        g->play_paused = (act == PACT_PAUSE);
        g->dirty = 1;
        return;
    }
    if (act == PACT_PUMP) {
        if (!g->play_active || g->play_paused)
            return;
#ifdef HOST_TEST
        const uint8_t m = (uint8_t)host_play_poll_halves();
#else
        const uint32_t isr = REG_DMA_ISR;
        uint8_t m = 0;
        if (isr & (1u << 10)) { REG_DMA_IFCR = (1u << 10); m |= 1u; }
        if (isr & (1u << 9))  { REG_DMA_IFCR = (1u << 9);  m |= 2u; }
#endif
        if (m) {
            if (m & 1u) play_fill(g, 0);
            if (m & 2u) play_fill(g, 1);
            if (g->play_byte_pos >= g->play_clip_bytes && !g->play_nib_state) {
#ifdef HOST_TEST
                if (++eof_halves >= 2u) {
#else
                if (++P.eof_halves >= 2u) {
#endif
                    play_hw_stop(a);
                    a->set_af(g->rx_af);
                    g->play_active = 0;
                    g->dirty = 1;
                }
            }
        }
        return;
    }

    if (!g->clip_count || g->sel >= g->clip_count)
        return;
    const rec_clip_item_t *c = &g->clips[g->sel];
    const uint8_t packed = (uint8_t)((ENTRY_SLOT(c->freq_slot) << 4) | ENTRY_IDX(c->freq_slot));
    const uint32_t saved_ms = g->play_accum_ms;
    uint16_t start_byte = 0;
    adpcm_init(&g->codec, g->step_tab, g->idx_tab);

    if (act == PACT_RESUME && g->play_clip_idx == packed && g->play_byte_pos > 0u &&
        g->play_byte_pos <= c->bytes) {
        uint32_t base = clip_base(packed, g->cfg.clip_secs) + REC_CLIP_HDR_SIZE;
        uint16_t left = g->play_byte_pos;
        start_byte = left;
        while (left) {
            const uint16_t chunk = left > 128u ? 128u : left;
            a->sys_storage_read(base, g->buf, chunk);
            for (uint16_t k = 0; k < chunk; ++k) {
                (void)adpcm_decode(&g->codec, g->buf[k] & 0x0Fu);
                (void)adpcm_decode(&g->codec, g->buf[k] >> 4);
            }
            base += chunk;
            left = (uint16_t)(left - chunk);
        }
    }

    g->play_clip_idx = packed;
    g->play_clip_bytes = c->bytes;
    g->play_byte_pos = start_byte;
    g->play_io_pos = g->play_io_len = g->play_nib_state = 0;
#ifdef HOST_TEST
    eof_halves = 0;
#else
    P.eof_halves = 0;
#endif
    g->play_accum_ms = act == PACT_RESUME ? saved_ms : 0u;
    g->play_active = 1;
    g->play_paused = 0;
    g->dirty = 1;

    play_hw_start(a);
    play_fill(g, 0);
    play_fill(g, 1);
    a->audio_path(true);
    a->delay_ms(60);
    g->play_start_ms = a->ticks_ms() - g->play_accum_ms;
}
