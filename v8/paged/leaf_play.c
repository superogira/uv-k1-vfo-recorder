#include "recorder_paged.h"
#include "adpcm.h"
#define GPIO 0x50000000u
#define RCC 0x40021000u
#define DMA 0x40020000u
#define DACEN (1u<<29)
#define PA4_MASK (3u<<8)
#define DAC_CR 0x40007400u
#define DAC_DHR 0x40007408u
#define FREQ_MASK 0x7ffffffu
#if defined(__thumb__) && !defined(HOST_TEST)
#define RD(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define WR(a,v) (RD(a) = (v))
#else
extern uint32_t library_host_read32(uint32_t addr);
extern void library_host_write32(uint32_t addr, uint32_t value);
#define RD library_host_read32
#define WR library_host_write32
#endif
static inline uint32_t reg_base(uint32_t base) { __asm volatile("" : "+r"(base)); return base; }

static void expand_steps(uint16_t table[89])
{
    static const uint8_t correction[]={0x87,0x66,0x8a,0x3c,0x69,0xdd,0x4a,0xe6,0x69,0xd2,0x23};
    unsigned step=7;
    for (unsigned i=0;i<87u;++i) {
        table[i]=(uint16_t)step;
        step+=((step*6554u)>>16)+((correction[i>>3]>>(i&7u))&1u);
    }
    table[87]=(uint16_t)step;
    table[88]=32767;
}
static int32_t sample(adpcm_t *c,const uint8_t *clip,unsigned i)
{
    unsigned code=(clip[i>>1]>>((i&1u)*4u))&15u;
    int32_t step=c->step_tab[c->step_idx],diff=step>>3;
    if (code&4u) diff+=step;
    if (code&2u) diff+=step>>1;
    if (code&1u) diff+=step>>2;
    int32_t p=c->pred+((code&8u)?-diff:diff);
    if (p>32767) p=32767;
    if (p< -32768) p=-32768;
    c->pred=p;
    int idx=c->step_idx+((code&4u)?(int)((code&3u)*2u+2u):-1);
    c->step_idx=idx<0?0:idx>88?88:idx;
    p=(p+8)>>4;
    return p>2047?2047:p;
}
static uint32_t gain_q8(const app_api_t *a,const uint8_t *clip,const uint16_t *steps,unsigned gain)
{
    if (gain==1u || gain==8u) return gain<<8;
    adpcm_t c;
    c.step_tab=steps;
    c.pred=c.step_idx=0;
    uint32_t peak=0;
    for (unsigned i=0;i<RB_SAMPLES;++i) {
        int32_t s=sample(&c,clip,i);
        uint32_t mag=(uint32_t)(s<0?-s:s);
        if (mag>peak) peak=mag;
    }
    if (peak*gain<=2047u) return gain<<8;
    if (peak>=2048u) return 256u;
    return a->uidivmod(2047u<<8,peak);
}
static uint32_t amplified(int32_t v,int32_t q8)
{
    if (q8==2048) {
        int32_t m=v<0?-v:v;
        int32_t y=m<=192?8*m:m<=320?1536+2*(m-192):1792+((m-320)>>3);
        return (uint32_t)(2048+(v<0?-y:y));
    }
    v=2048+((v*q8)>>8);
    return (uint32_t)(v<0?0:v>4095?4095:v);
}
typedef struct { uint32_t clock,pin,dhr; } dac_snapshot_t;
static bool dac_claim(dac_snapshot_t *s)
{
    uint32_t rcc=reg_base(RCC);
    if (!(RD(rcc+0x34u)&1u) || !(RD(rcc+0x40u)&(1u<<9)) ||
        (RD(0x40012408u)&0x000e0903u)!=0x000e0001u) return false;
    if ((RD(rcc+0x38u)&1u) && ((RD(DMA+8u)|RD(DMA+0x30u))&1u)) return false;
    s->clock=RD(rcc+0x3cu)&DACEN;
    if ((RD(rcc+0x3cu)&16u) && (RD(0x40001000u)&1u)) return false;
    if (!s->clock) WR(rcc+0x3cu,RD(rcc+0x3cu)|DACEN);
    if (!(RD(rcc+0x3cu)&DACEN)) return false;
    if (RD(DAC_CR)!=0u) {
        if (!s->clock) WR(rcc+0x3cu,RD(rcc+0x3cu)&~DACEN);
        return false;
    }
    s->pin=RD(GPIO)&PA4_MASK;
    s->dhr=RD(DAC_DHR)&4095u;
    return true;
}
static bool wait_slot(const app_api_t *a,uint32_t deadline)
{
    for (unsigned tries=0;tries<20000u;++tries) {
        int32_t late=(int32_t)(a->cycles_48mhz()-deadline);
        if (late>=0) return (uint32_t)late<=3000u;
    }
    return false;
}
static bool play(const app_api_t *a,const uint8_t *clip,const uint16_t *steps,uint32_t q8,uint32_t period)
{
    dac_snapshot_t s;
    if (!dac_claim(&s)) return false;
    a->audio_path(false);
    a->set_af(APP_AF_MUTE);
    WR(GPIO,RD(GPIO)|PA4_MASK);
    WR(DAC_DHR,2048);
    WR(DAC_CR,1);
    WR(DAC_DHR,2048);
    a->delay_ms(5);
    a->audio_path(true);
    a->delay_ms(5);
    uint32_t next=a->cycles_48mhz()+period;
    adpcm_t c;
    c.step_tab=steps;
    c.pred=c.step_idx=0;
    bool ok=true;
    for (unsigned i=0;i<RB_SAMPLES;++i) {
        uint32_t v=amplified(sample(&c,clip,i),(int32_t)q8);
        if (!wait_slot(a,next)) { ok=false; break; }
        WR(DAC_DHR,v);
        next+=period;
    }
    if (ok) ok=wait_slot(a,next);
    a->audio_path(false);
    WR(DAC_DHR,2048);
    WR(DAC_CR,0);
    WR(DAC_DHR,s.dhr);
    WR(GPIO,(RD(GPIO)&~PA4_MASK)|s.pin);
    if (!s.clock) WR(RCC+0x3cu,RD(RCC+0x3cu)&~DACEN);
    return ok;
}


LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    uint16_t steps[89];
    expand_steps(steps);
    s->api->display_clear(); rec_frequency(s,s->frequency,s->modulation==RB_MOD_AM?"AM":"FM");
    rec_tiny(s->api,"Library",0,18); rec_rate_label(s);
    rec_progress(s,s->next+1u,s->count); rec_line(s->api,"PLAYING",4);
    char gain[]={(char)('0'+s->gain),'x',0};
    rec_tiny(s->api,s->gain==8u?"LOUD 8x":gain,88,44);
    rec_tiny(s->api,"MENU Stop   F Gain",0,50); s->api->blit_page(8);
    if (!play(s->api,s->audio,steps,gain_q8(s->api,s->audio,steps,s->gain),rec_period(s)))
        return rec_failed(s,LEAF_LIBRARY_UI);
    ++s->next;
    s->phase=s->next<s->count?PH_PLAY_NEXT:PH_DONE;
    return LEAF_LIBRARY_UI;
}
