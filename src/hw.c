#include "hw.h"

#ifndef HOST_TEST

/* Verified PY32F071 peripheral addresses (py32f071xB.h, flashmap_app.c). */
#define REG_RCC_APBENR1    (*(volatile uint32_t *)0x4002103Cu)
#define REG_SYSCFG_CFGR3   (*(volatile uint32_t *)0x40010008u)
#define REG_GPIOA_BSRR     (*(volatile uint32_t *)0x50000018u)
#define REG_GPIOA_BRR      (*(volatile uint32_t *)0x50000028u)

#define REG_SPI2_SR        (*(volatile uint32_t *)0x40003808u)
#define REG_SPI2_DR8       (*(volatile uint8_t  *)0x4000380Cu)
#define FLASH_CS_PIN       0x08u

#define REG_DMA_IFCR       (*(volatile uint32_t *)0x40020004u)
#define REG_DMA1_CCR1      (*(volatile uint32_t *)0x40020008u)
#define REG_DMA1_CNDTR1    (*(volatile uint32_t *)0x4002000Cu)
#define REG_DMA1_CPAR1     (*(volatile uint32_t *)0x40020010u)
#define REG_DMA1_CMAR1     (*(volatile uint32_t *)0x40020014u)

#define REG_ADC_SR         (*(volatile uint32_t *)0x40012400u)
#define REG_ADC_CR2        (*(volatile uint32_t *)0x40012408u)
#define REG_ADC_DR_ADDR    0x40012450u
#define TIM3_REG           ((volatile uint32_t *)0x40000400u)

#define ADC_CR2_TIM3_TRGO  0x00180100u   /* EXTTRIG (bit 20) | EXTSEL_2 TIM3_TRGO (bit 19) | DMA (bit 8) */
#define DMA_CCR1_CAPTURE   0x000025A1u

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

static uint8_t spi_xfer(uint8_t v)
{
    while ((REG_SPI2_SR & 2u) == 0u) {}
    REG_SPI2_DR8 = v;
    while ((REG_SPI2_SR & 1u) == 0u) {}
    return REG_SPI2_DR8;
}

static uint8_t spi_rdsr(void)
{
    const uint32_t pm = irq_save();
    while (REG_SPI2_SR & 0x80u) {}
    REG_GPIOA_BRR = FLASH_CS_PIN;
    spi_xfer(0x05u);
    const uint8_t sr = spi_xfer(0xFFu);
    REG_GPIOA_BSRR = FLASH_CS_PIN;
    irq_restore(pm);
    return sr;
}

static void spi_cmd_addr(uint8_t cmd, uint32_t addr, const uint8_t *buf, uint16_t len)
{
    const uint32_t pm = irq_save();
    while (REG_SPI2_SR & 0x80u) {}
    REG_GPIOA_BRR = FLASH_CS_PIN;
    spi_xfer(0x06u); /* WREN */
    REG_GPIOA_BSRR = FLASH_CS_PIN;
    REG_GPIOA_BRR = FLASH_CS_PIN;
    spi_xfer(cmd);
    spi_xfer((uint8_t)(addr >> 16));
    spi_xfer((uint8_t)(addr >> 8));
    spi_xfer((uint8_t)addr);
    for (uint16_t i = 0; i < len; ++i)
        spi_xfer(buf[i]);
    REG_GPIOA_BSRR = FLASH_CS_PIN;
    irq_restore(pm);
}

static bool spi_write_guarded(uint8_t cmd, uint32_t addr, const uint8_t *buf, uint16_t len, uint32_t limit,
                              uint8_t start_slot, uint8_t end_slot, uint8_t empty_mask)
{
    if (!flash_write_allowed(addr, len, start_slot, end_slot, empty_mask))
        return false;
    spi_cmd_addr(cmd, addr, buf, cmd == 0x20u ? 0u : len);
    while (limit--)
        if ((spi_rdsr() & 1u) == 0u)
            return true;
    return false;
}

bool hw_flash_erase_sector(const app_api_t *api, uint32_t addr,
                           uint8_t start_slot, uint8_t end_slot, uint8_t empty_mask)
{
    (void)api;
    if ((addr & (REC_FLASH_SECTOR - 1u)) != 0u)
        return false;
    return spi_write_guarded(0x20u, addr, NULL, REC_FLASH_SECTOR, 200000u,
                             start_slot, end_slot, empty_mask);
}

bool hw_flash_program(const app_api_t *api, uint32_t addr, const uint8_t *data, uint16_t len,
                      uint8_t start_slot, uint8_t end_slot, uint8_t empty_mask)
{
    (void)api;
    if (!data || !len || len > 256u || ((addr & 0xFFu) + len) > 256u)
        return false;
    return spi_write_guarded(0x02u, addr, data, len, 10000u,
                             start_slot, end_slot, empty_mask);
}

static struct {
    uint32_t r[4]; /* 0:apb1 1:cfgr3 2:tim_cr1 3:adc_cr2 */
    uint8_t  on;
} cap;

static void adc_quiet(void)
{
    for (volatile unsigned i = 0; i < 64u; ++i) {}
    (void)*(volatile uint32_t *)REG_ADC_DR_ADDR;
    REG_ADC_SR = 0;
    REG_DMA_IFCR = 0x0Fu;
}

void hw_capture_start(const app_api_t *api, uint16_t *ring, uint16_t samples)
{
    if (cap.on)
        hw_capture_stop(api);
    api->af_capture_open();
    adc_quiet();
    cap.r[0] = REG_RCC_APBENR1;
    cap.r[1] = REG_SYSCFG_CFGR3;
    cap.r[2] = TIM3_REG[0];
    cap.r[3] = REG_ADC_CR2;
    cap.on = 1;

    REG_RCC_APBENR1 = cap.r[0] | (1u << 1);
    REG_SYSCFG_CFGR3 = cap.r[1] & ~0x3Fu;
    REG_DMA1_CCR1 = 0;
    REG_DMA1_CPAR1 = REG_ADC_DR_ADDR;
    REG_DMA1_CMAR1 = (uint32_t)ring;
    REG_DMA1_CNDTR1 = samples;
    REG_DMA1_CCR1 = DMA_CCR1_CAPTURE;
    REG_ADC_CR2 = (cap.r[3] & ~0x004E0802u) | ADC_CR2_TIM3_TRGO;
    TIM3_REG[0] = 0;
    TIM3_REG[10] = 0;
    TIM3_REG[11] = 5999u;
    TIM3_REG[1] = 0x20u;
    TIM3_REG[5] = 1u;
    TIM3_REG[0] = 1u;
}

uint16_t hw_capture_pos(uint16_t samples)
{
    const uint16_t rem = (uint16_t)REG_DMA1_CNDTR1;
    return rem <= samples ? (uint16_t)(samples - rem) : 0u;
}

void hw_capture_stop(const app_api_t *api)
{
    if (!cap.on)
        return;
    cap.on = 0;
    TIM3_REG[0] = 0;
    adc_quiet();
    REG_DMA1_CCR1 = 0;
    REG_ADC_CR2 = cap.r[3] & ~0x00400000u;
    adc_quiet();
    REG_SYSCFG_CFGR3 = cap.r[1];
    REG_RCC_APBENR1 = cap.r[0];
    TIM3_REG[0] = cap.r[2];
    api->af_capture_close();
}

#endif /* HOST_TEST */
