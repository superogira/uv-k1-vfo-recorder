#include "recorder_paged.h"
#include "adpcm.h"
#ifndef HOST_TEST
#define BURST_TARGET 1
#else
#define BURST_TARGET 0
#endif
#define RCC 0x40021000u
#define GPIO 0x50000000u
#define DMA 0x40020000u
#define ADC 0x40012400u
#define DAC 0x40007400u
#define DACEN (1u<<29)
#define PA4 (3u<<8)
#define TRIGGER (1u<<20)
#define START (1u<<22)
#define EOC 2u
#define OVER (1u<<5)
#define ADC_CLEAR (~(EOC | OVER | (1u<<4)))
#if BURST_TARGET
#define RD(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define WR(a,v) (RD(a) = (v))
#define W8(a,v) (*(volatile uint8_t *)(uintptr_t)(a) = (v))
static inline uint32_t irq_save(void) { uint32_t pm; __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory"); return pm; }
static inline void irq_restore(uint32_t pm) { __asm volatile("msr primask, %0" :: "r"(pm) : "memory"); }
#else
extern uint32_t burst_host_read32(uint32_t addr);
extern void burst_host_write32(uint32_t addr, uint32_t value);
extern void burst_host_write8(uint32_t addr, uint8_t value);
extern uint32_t burst_host_irq_save(void);
extern void burst_host_irq_restore(uint32_t pm);
extern void burst_host_blocked(void);
#define RD burst_host_read32
#define WR burst_host_write32
#define W8 burst_host_write8
#define irq_save burst_host_irq_save
#define irq_restore burst_host_irq_restore
#endif
static inline uint32_t reg_base(uint32_t b) { __asm volatile("" : "+r"(b)); return b; }


static void expand_steps(uint16_t steps[89])
{
    static const uint8_t correction[]={0x87,0x66,0x8a,0x3c,0x69,0xdd,0x4a,0xe6,0x69,0xd2,0x23};
    unsigned v=7;
    for (unsigned i=0; i<87; ++i) {
        steps[i]=(uint16_t)v;
        v+=((v*6554u)>>16)+((correction[i>>3]>>(i&7u))&1u);
    }
    steps[87]=(uint16_t)v;
    steps[88]=32767;
}
static const int8_t indices[16]={-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};

static bool wait_slot(const app_api_t *a,uint32_t at)
{
    for (unsigned i=0; i<20000u; ++i) {
        int32_t late=(int32_t)(a->cycles_48mhz()-at);
        if (late>=0) return late<=3000;
    }
    return false;
}

static int sample(const app_api_t *a, uint32_t adc, uint32_t cr2, uint32_t next)
{
    WR(adc,ADC_CLEAR);
    if (RD(adc)&(EOC|OVER)) return -1;
    WR(adc+8u,cr2|START|TRIGGER);
    for (unsigned i=0; i<512u; ++i) {
        uint32_t sr=RD(adc);
        if (sr&OVER) break;
        if (sr&EOC) {
            uint32_t v=RD(adc+0x50u);
            return v<=4095u ? (int)v : -1;
        }
        if (!(i&15u) && app_cycles_reached(a->cycles_48mhz(),next)) break;
    }
    return -1;
}

static unsigned capture(const app_api_t *a,uint8_t *clip,uint16_t *detail,uint32_t period)
{
    uint32_t r=reg_base(RCC), g=reg_base(GPIO), adc=reg_base(ADC), dac=reg_base(DAC);
    *detail=0;
    if (!(RD(r+0x34u)&1u) || !(RD(r+0x40u)&(1u<<9))) return ERR_ADC_CLOCK;
    uint32_t cr2=RD(adc+8u), rcc=RD(r+0x3cu);
    if ((cr2&0x006e8907u)!=0x000e0001u) { *detail=(uint16_t)cr2; return ERR_ADC_MODE; }
    if (RD(adc+4u) || (RD(adc+0x30u)&0x00f00000u) ||
        ((RD(r+0x38u)&1u) && ((RD(DMA+8u)|RD(DMA+0x30u))&1u)) ||
        ((rcc&16u) && (RD(0x40001000u)&1u))) return ERR_ADC_BUSY;
    if (!(rcc&DACEN)) WR(r+0x3cu,rcc|DACEN);
    if (!(RD(r+0x3cu)&DACEN)) return ERR_DAC;
    unsigned result=ERR_DAC;
    if (!RD(dac)) {
        uint32_t pin=RD(g)&PA4, dhr=RD(dac+8u)&4095u;
        a->audio_path(false);
        a->af_capture_open();
        result=ERR_AF_OPEN;
        if ((RD(g)&PA4)==PA4 && RD(dac)==0x3fu && (RD(adc+0x38u)&31u)==4u) {
            /* A previous owner may leave EOC/OVR set. With ADC ownership
             * established, sample() clears and checks them before every start. */
            /* Fusion configures UV-K1 AM demodulation separately and uses
             * the FM AF output selector for both FM and AM VFOs. */
            a->set_af(APP_AF_FM);
            a->delay_ms(50u);
            a->audio_path(true);
            uint16_t steps[89];
            expand_steps(steps);
            adpcm_t codec;
            adpcm_init(&codec,steps,indices);
            uint32_t next=a->cycles_48mhz()+period;
            unsigned i=0;
            result=ERR_CAPTURE_TIME;
            for (; i<RB_SAMPLES && wait_slot(a,next); ++i) {
                next+=period;
                int v=sample(a,adc,cr2,next);
                if (v<0) { result=ERR_ADC_SAMPLE; break; }
                unsigned n=adpcm_encode(&codec,(uint16_t)v);
                if (i&1u) clip[i>>1]|=(uint8_t)(n<<4);
                else clip[i>>1]=(uint8_t)n;
                if (app_cycles_reached(a->cycles_48mhz(),next)) break;
            }
            *detail=(uint16_t)i;
            if (i==RB_SAMPLES) result=ERR_NONE;
            else WR(adc+8u,cr2&~(TRIGGER|1u)); /* stop a failed owned conversion */
            WR(adc,ADC_CLEAR);
            WR(adc+8u,cr2);
        }
        a->audio_path(false);
        a->set_af(APP_AF_MUTE);
        a->af_capture_close();
        WR(dac,0);
        WR(dac+8u,dhr);
        WR(g,(RD(g)&~PA4)|pin);
    }
    if (!(rcc&DACEN)) WR(r+0x3cu,RD(r+0x3cu)&~DACEN);
    return result;
}


LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    s->error=ERR_MODULATION; s->detail=0;
    s->frequency=rec_receive(s->api,&s->modulation);
    if (!s->frequency) return rec_failed(s,LEAF_RECORD_UI);
    rec_replace_status(s->api,"RECORDING");
    s->api->blit_page(8);
    s->error=(uint8_t)capture(s->api,s->audio,&s->detail,rec_period(s));
    if (s->error) return rec_failed(s,LEAF_RECORD_UI);
    uint8_t modulation;
    if (rec_receive(s->api,&modulation)!=s->frequency || modulation!=s->modulation) {
        s->error=ERR_TUNING;
        return rec_failed(s,LEAF_RECORD_UI);
    }
    s->job=JOB_APPEND;
    return LEAF_GUARD;
}
