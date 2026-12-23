/* Read-only 4 kHz buffered Library for VRM3 S1-S4 slots. */
#include "recorder_burst_format.h"
#include "app_api.h"
#include "adpcm.h"

#ifndef RECORDER_BURST_LIBRARY
#error "Build this entry only with RECORDER_BURST_LIBRARY"
#endif

#define MIN_STACK 3456u
#define SPI 0x40003800u
#define GPIO 0x50000000u
#define RCC 0x40021000u
#define DMA 0x40020000u
#define CS 8u
#define SR (SPI+8u)
#define DR (SPI+12u)
#define SR_IDLE 0x1efbu
#define SR_ERRORS 0x78u
#define FRAME_CYCLES 48000u
#define READ 3u
#define SR1 5u
#define SR2 0x35u
#define JEDEC 0x9fu
#define PERIOD 12000u
#define DACEN (1u<<29)
#define PA4_MASK (3u<<8)
#define DAC_CR 0x40007400u
#define DAC_DHR 0x40007408u
#define FREQ_MASK 0x7ffffffu

#ifdef HOST_TEST
uint32_t library_host_read32(uint32_t addr);
void library_host_write32(uint32_t addr, uint32_t value);
void library_host_write8(uint32_t addr, uint8_t value);
uint32_t library_host_irq_save(void);
void library_host_irq_restore(uint32_t pm);
_Noreturn void library_host_blocked(void);
#define RD library_host_read32
#define WR library_host_write32
#define W8 library_host_write8
#define irq_save library_host_irq_save
#define irq_restore library_host_irq_restore
#else
#define RD(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define WR(a,v) (RD(a) = (v))
#define W8(a,v) (*(volatile uint8_t *)(uintptr_t)(a) = (v))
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
#endif

typedef struct {
    const app_api_t *api;
    unsigned pages;
    bool cancelled, failed;
} reader_t;

typedef struct {
    _Alignas(4) uint8_t page[RB_PAGE_SIZE];
    uint8_t clip[RB_PAYLOAD_BYTES];
    uint16_t steps[89];
    uint32_t hashes[RB_CLIPS];
    uint8_t count[RB_SLOT_COUNT];
} library_t;

static void draw(const app_api_t *a, const char *state, unsigned slot,
                 unsigned count, unsigned gain)
{
    (void)count;
    a->display_clear();
    char label[] = {'S',(char)('1'+slot),0};
    char g[] = {(char)('0'+gain),'X',0};
    a->print_bold(label,0,127,2);
    a->print_bold(gain==8u ? "LOUD (8X)" : g,0,127,4);
    a->print_bold(state,0,127,3);
    a->blit_page(8u);
}

__attribute__((noreturn,noinline))
static void blocked(const app_api_t *a, const char *why)
{
    draw(a,why,0,0,0);
#ifdef HOST_TEST
    library_host_blocked();
#else
    (void)irq_save();
    for (;;) __asm volatile("wfi");
#endif
}

static inline uint32_t reg_base(uint32_t base)
{
#ifndef HOST_TEST
    __asm volatile("" : "+r"(base));
#endif
    return base;
}

static bool cs_level(uint32_t want)
{
    uint32_t b=reg_base(GPIO);
    return !(((RD(b+0x10u)^want)|(RD(b+0x14u)^want))&CS);
}
static bool wait_cs(uint32_t want)
{
    for (unsigned i=0;i<24u;++i) if (cs_level(want)) return true;
    return false;
}
static bool guarded(void)
{
    uint32_t b=reg_base(RCC);
    if (!(RD(b+0x34u)&RD(b+0x38u)&1u) || !(RD(b+0x3cu)&(1u<<14))) return false;
    b=reg_base(GPIO);
    if ((RD(b)&0xffu)!=0x6au || (RD(b+4u)&15u) ||
        (RD(b+0x20u)&0xfffu)!=0x998u || !cs_level(CS)) return false;
    b=reg_base(SPI);
    if ((RD(b)&0xffffu)!=0x0347u || (RD(b+4u)&0xf7u) ||
        (RD(b+0x1cu)&0x0c00u) || (RD(b+8u)&SR_IDLE)!=2u) return false;
    b=reg_base(DMA);
    uint32_t c4=RD(b+0x44u),c5=RD(b+0x58u);
    return !(((c4|c5)&0x402eu) || ((c4&1u)&&RD(b+0x48u)) ||
             ((c5&1u)&&RD(b+0x5cu)) || (RD(b)&0x88000u) ||
             (RD(0xe000e200u)&(1u<<11)));
}
static bool wait_sr(unsigned mask,unsigned value)
{
    for (unsigned i=0;i<24u;++i) {
        uint32_t sr=RD(SR);
        if (sr&SR_ERRORS) break;
        if ((sr&mask)==value) return true;
    }
    return false;
}
static int xfer(uint8_t tx)
{
    if (!wait_sr(2u,2u)) return -1;
    W8(DR,tx);
    if (!wait_sr(1u,1u)) return -1;
    return (uint8_t)RD(DR);
}

static int frame(const app_api_t *a,unsigned op,uint32_t addr,uint8_t *out)
{
    uint32_t (*clock)(void)=a->cycles_48mhz;
    uint32_t pm=irq_save();
    if (pm || !guarded()) { irq_restore(pm); blocked(a,"SPI!"); }
    uint32_t start=clock();
    unsigned spins=64u;
    while ((int32_t)(clock()-start)<48) if (!--spins) { irq_restore(pm); return -1; }
    start=clock();
    WR(GPIO+0x28u,CS);
    bool selected=wait_cs(0);
    bool ok=selected && xfer((uint8_t)op)>=0;
    unsigned prefix=op==READ ? 3u : 0u;
    unsigned n=prefix+(op==READ ? RB_PAGE_SIZE : op==JEDEC ? 3u : 1u);
    int value=0;
    for (unsigned i=0;i<n && ok;++i) {
        if (!(i&7u) && (uint32_t)(clock()-start)>=FRAME_CYCLES) { ok=false; break; }
        int v=xfer(i<prefix ? (uint8_t)(addr>>(16u-8u*i)) : 0xffu);
        if (v<0) ok=false;
        else if (i>=prefix) { if (out) *out++=(uint8_t)v; else value=(value<<8)|v; }
    }
    bool idle=selected && wait_sr(SR_IDLE,2u);
    WR(GPIO+0x18u,CS);
    bool released=wait_cs(CS);
    if (!selected || !released || !idle) {
        irq_restore(pm);
        blocked(a,!selected || !released ? "CS!" : "SPI!");
    }
    uint32_t elapsed=clock()-start;
    irq_restore(pm);
    return ok && elapsed<FRAME_CYCLES ? value : -1;
}
static void require_ready(const app_api_t *a)
{
    if (frame(a,SR1,0,0)!=0 || frame(a,JEDEC,0,0)!=0x852015 || frame(a,SR2,0,0)!=0)
        blocked(a,"RESET");
}

static bool read_page(reader_t *r,uint32_t addr,uint8_t *out)
{
    if ((addr&(RB_PAGE_SIZE-1u)) || addr<RB_FIRST_SLOT ||
        addr>=RB_FIRST_SLOT+RB_SLOT_COUNT*RB_SLOT_SIZE || r->cancelled || r->failed) return false;
    if (!(r->pages++&7u) && r->api->get_key()==APP_KEY_EXIT) {
        r->cancelled=true;
        return false;
    }
    if (frame(r->api,READ,addr,out)>=0) return true;
    r->failed=true;
    require_ready(r->api);
    return false;
}
static bool erased(const uint8_t *p,unsigned n)
{
    while (n--) if (*p++!=0xffu) return false;
    return true;
}
static bool blank(reader_t *r,library_t *l,uint32_t start,uint32_t end)
{
    for (uint32_t a=start;a<end;a+=RB_PAGE_SIZE)
        if (!read_page(r,a,l->page) || !erased(l->page,RB_PAGE_SIZE)) return false;
    return true;
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static uint32_t crc(uint32_t c,const uint8_t *p,unsigned n)
{
    while (n--) {
        c^=*p++;
        for (unsigned i=0;i<8u;++i) c=(c>>1)^(0xedb88320u&(0u-(c&1u)));
    }
    return c;
}
static bool manifest_ok(const uint8_t *p,uint32_t base)
{
    return get32(p)==RB_MANIFEST_MAGIC && get32(p+4)==RB_VERSION &&
        get32(p+8)==base && get32(p+12)==base+RB_DATA_OFFSET &&
        get32(p+16)==RB_STRIDE && get32(p+20)==RB_CLIPS &&
        get32(p+24)==RB_RATE && get32(p+28)==RB_CODEC &&
        get32(p+RB_MANIFEST_CRC)==~crc(UINT32_MAX,p,RB_MANIFEST_CRC) &&
        erased(p+RB_MANIFEST_SIZE,RB_PAGE_SIZE-RB_MANIFEST_SIZE);
}
static bool metadata_ok(const uint8_t *p,unsigned i,uint32_t *payload_crc)
{
    if (get32(p)!=RB_META_MAGIC || get32(p+4)!=RB_VERSION || get32(p+8)!=i+1u ||
        get32(p+12)!=RB_SAMPLES || get32(p+16)!=RB_RATE ||
        get32(p+20)!=RB_PAYLOAD_BYTES || !get32(p+24) || get32(p+24)>=RB_FREQ_LIMIT ||
        get32(p+RB_META_CRC)!=~crc(UINT32_MAX,p,RB_META_CRC) ||
        !erased(p+RB_META_SIZE,RB_PAGE_SIZE-RB_META_SIZE)) return false;
    *payload_crc=get32(p+28);
    return true;
}
static bool commit_ok(const uint8_t *p)
{
    return p[0]==RB_COMMIT && erased(p+1,RB_PAGE_SIZE-1u);
}

/* Validate all fixed control pages. A bad or interrupted final extent ends the
 * playable dense prefix, while any later exact commit makes the slot invalid. */
static bool scan(reader_t *r,library_t *l,unsigned slot,unsigned *count,bool save_hashes)
{
    uint32_t base=RB_FIRST_SLOT+slot*RB_SLOT_SIZE;
    *count=0;
    if (!blank(r,l,base,base+RB_MANIFEST_OFFSET) ||
        !read_page(r,base+RB_MANIFEST_OFFSET,l->page)) return false;
    bool has_manifest=!erased(l->page,RB_PAGE_SIZE);
    if (has_manifest && !manifest_ok(l->page,base)) return false;
    if (!read_page(r,base+RB_SEAL_OFFSET,l->page)) return false;
    if (has_manifest ? !commit_ok(l->page) : !erased(l->page,RB_PAGE_SIZE)) return false;
    if (!blank(r,l,base+RB_SEAL_OFFSET+RB_PAGE_SIZE,base+RB_DATA_OFFSET)) return false;
    bool tail=!has_manifest;
    for (unsigned i=0;i<RB_CLIPS;++i) {
        uint32_t extent=base+RB_DATA_OFFSET+i*RB_STRIDE;
        uint32_t mcrc=0;
        if (!read_page(r,extent+RB_META_OFFSET,l->page)) return false;
        bool meta=metadata_ok(l->page,i,&mcrc);
        if (!read_page(r,extent+RB_COMMIT_OFFSET,l->page)) return false;
        bool committed=commit_ok(l->page);
        if (meta && committed) {
            if (tail) return false;
            uint32_t c=UINT32_MAX;
            for (unsigned off=0;off<RB_PAYLOAD_BYTES;off+=RB_PAGE_SIZE) {
                if (!read_page(r,extent+off,l->page)) return false;
                c=crc(c,l->page,RB_PAGE_SIZE);
            }
            c=~c;
            if (c!=mcrc) { tail=true; continue; }
            if (save_hashes) l->hashes[i]=c;
            ++*count;
        } else {
            tail=true;
        }
    }
    return !r->failed && !r->cancelled;
}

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
static bool play(const app_api_t *a,const uint8_t *clip,const uint16_t *steps,uint32_t q8)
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
    uint32_t next=a->cycles_48mhz()+PERIOD;
    adpcm_t c;
    c.step_tab=steps;
    c.pred=c.step_idx=0;
    bool ok=true;
    for (unsigned i=0;i<RB_SAMPLES;++i) {
        uint32_t v=amplified(sample(&c,clip,i),(int32_t)q8);
        if (!wait_slot(a,next)) { ok=false; break; }
        WR(DAC_DHR,v);
        next+=PERIOD;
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

static bool load_chunk(reader_t *r,library_t *l,unsigned slot,unsigned i)
{
    uint32_t base=RB_FIRST_SLOT+slot*RB_SLOT_SIZE;
    uint32_t addr=base+RB_DATA_OFFSET+i*RB_STRIDE,mcrc;
    if (!read_page(r,addr+RB_META_OFFSET,l->page) || !metadata_ok(l->page,i,&mcrc) ||
        !read_page(r,addr+RB_COMMIT_OFFSET,l->page) || !commit_ok(l->page)) return false;
    uint32_t c=UINT32_MAX;
    for (unsigned off=0;off<RB_PAYLOAD_BYTES;off+=RB_PAGE_SIZE) {
        if (!read_page(r,addr+off,l->page)) return false;
        for (unsigned j=0;j<RB_PAGE_SIZE;++j) l->clip[off+j]=l->page[j];
        c=crc(c,l->page,RB_PAGE_SIZE);
    }
    return (c=~c)==mcrc && c==l->hashes[i];
}

__attribute__((noinline))
static void worker(const app_api_t *a)
{
    library_t l;
    reader_t r;
    r.api=a;
    r.pages=0;
    r.cancelled=r.failed=false;
    expand_steps(l.steps);
    require_ready(a);
    uint8_t prev=a->get_key();
    if (prev==APP_KEY_EXIT) goto done;
    draw(a,"Rec. Library",3,0,1);
    for (unsigned i=0;i<RB_SLOT_COUNT;++i) l.count[i]=0;
    for (unsigned i=0;i<RB_SLOT_COUNT;++i) {
        unsigned count=0;
        if (scan(&r,&l,i,&count,false)) l.count[i]=(uint8_t)count;
        if (r.cancelled) goto done;
        if (r.failed) goto done;
    }
    unsigned slot=3,gain=1;
    const char *state="U/D SEL M PLAY";
    while (true) {
        draw(a,state,slot,l.count[slot],gain);
        state="READY";
        uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT) goto done;
        if (key!=prev) {
            if (key==APP_KEY_UP && slot) --slot;
            else if (key==APP_KEY_DOWN && slot+1u<RB_SLOT_COUNT) ++slot;
            else if (key==APP_KEY_F) gain=gain==8u?1u:gain<<1;
            else if (key==APP_KEY_MENU && l.count[slot]) {
                unsigned count=0;
                r.pages=0;
                if (!scan(&r,&l,slot,&count,true) || count!=l.count[slot]) {
                    if (r.cancelled) goto done;
                    state="FAILED";
                } else {
                    bool ok=true,stopped=false;
                    uint8_t last=APP_KEY_MENU;
                    for (unsigned i=0;i<count;++i) {
                        if (!load_chunk(&r,&l,slot,i)) { ok=false; break; }
                        if (!play(a,l.clip,l.steps,gain_q8(a,l.clip,l.steps,gain))) { ok=false; break; }
                        if (i+1u<count) {
                            uint8_t next=a->get_key();
                            if (next==APP_KEY_EXIT) goto done;
                            if (next==APP_KEY_MENU && last!=APP_KEY_MENU) { stopped=true; break; }
                            if (next==APP_KEY_F && last!=APP_KEY_F) gain=gain==8u?1u:gain<<1;
                            last=next;
                        }
                    }
                    state=stopped?"READY":ok?"PLAY OK":"FAILED";
                }
            }
        }
        prev=key;
        a->delay_ms(40u);
    }
done:
    require_ready(a);
}

static bool equal(const char *a,const char *b)
{
    if (!a) return false;
    while (*a==*b) { if (!*b) return true; ++a; ++b; }
    return false;
}

__attribute__((section(".text.entry"),used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major!=APP_ABI_MAJOR || a->api_level<3 ||
        a->api_size<offsetof(app_api_t,blit_page)+sizeof a->blit_page) return;
#define API_FIELD(f) (offsetof(app_api_t,f)/sizeof(void (*)(void)))
    static const uint8_t required[]={API_FIELD(display_clear),API_FIELD(print_bold),
        API_FIELD(blit_page),API_FIELD(get_key),API_FIELD(delay_ms),API_FIELD(backlight_on),
        API_FIELD(cycles_48mhz),API_FIELD(sys_stack_free_now),API_FIELD(draw_frequency),
        API_FIELD(audio_path),API_FIELD(set_af),API_FIELD(uidivmod)};
#undef API_FIELD
    for (unsigned i=0;i<sizeof required;++i) {
        void (*fn)(void);
        __builtin_memcpy(&fn,__builtin_assume_aligned((const char *)a+
            required[i]*sizeof fn,sizeof fn),sizeof fn);
        if (!fn) return;
    }
    if (!equal(a->sys_edition,"Fusion") || !equal(a->sys_version,"F4HWN v7.0.0")) return;
    a->backlight_on();
    if (a->sys_stack_free_now()<MIN_STACK) {
        draw(a,"LOW RAM",3,0,1);
        a->delay_ms(1500u);
        return;
    }
    worker(a);
}
