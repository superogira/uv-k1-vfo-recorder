/* Buffered 4 kHz FM recorder: acquisition pauses while each chunk is saved. */
#include "recorder_burst_format.h"
#include "app_api.h"
#include "adpcm.h"

#if defined(RECORDER_BURST_PRIVATE) && defined(__thumb__) && !defined(HOST_TEST)
#define BURST_TARGET 1
#elif defined(RECORDER_BURST_PRIVATE) && defined(HOST_TEST) && !defined(__arm__) && !defined(__thumb__) && !defined(__aarch64__)
#define BURST_TARGET 0
#endif
#ifdef BURST_TARGET

#include "recorder_v8_flash.h"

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

#define PERIOD 12000u
#define SAMPLES RB_SAMPLES
#define BYTES (SAMPLES/2u)
#define MIN_STACK 3456u
#define A RV8_MARKER_A
#define B RV8_MARKER_B
#define MARKER_END RV8_MARKER_END
#define PAGE RV8_PAGE_SIZE

enum { NEW, CONFIRM, PAUSED, ARMED, FULL, FAILED, CHECK, RESET, SPI_ERR, CS_ERR };
static void draw(const app_api_t *a,unsigned state,unsigned first,unsigned last);

typedef union { uint32_t w[PAGE/4u]; uint8_t b[PAGE]; } page_t;
typedef struct {
    const app_api_t *a;
    uint32_t base;
    recorder_v8_flash_t f;
    page_t p, q;
    uint8_t clip[BYTES];
} writer_t;

static bool erased(const uint8_t *p, unsigned used)
{
    for (unsigned i=used; i<PAGE; ++i) if (p[i]!=0xffu) return false;
    return true;
}

static bool read_page(writer_t *s, uint32_t addr, page_t *p)
{
    return recorder_v8_flash_read(&s->f,addr,p->b,PAGE);
}

static bool page(writer_t *s, uint32_t addr)
{
    return !(addr&(PAGE-1u)) &&
           ((addr-s->base<0x20000u || addr-A<MARKER_END-A) && read_page(s,addr,&s->p));
}

static bool blank_range(writer_t *s, uint32_t addr, uint32_t end)
{
    for (; addr<end; addr+=PAGE) if (!page(s,addr) || !erased(s->p.b,0)) return false;
    return true;
}

static unsigned program_size(uint32_t off)
{
    if (off & (PAGE-1u)) return 0;
    if (off==RB_MANIFEST_OFFSET) return RB_MANIFEST_SIZE;
    if (off==RB_SEAL_OFFSET) return 1u;
    off-=RB_DATA_OFFSET;
    if (off>=RB_CLIPS*RB_STRIDE) return 0;
    while (off>=RB_STRIDE) off-=RB_STRIDE;
    return off==RB_META_OFFSET?RB_META_SIZE:off==RB_COMMIT_OFFSET?1u:PAGE;
}

static bool program(writer_t *s, uint32_t off, const uint8_t *d, unsigned n)
{
    const uint32_t addr=s->base+off;
    if (s->base-RV8_SLOT_BASE>=RV8_SLOT_COUNT*RV8_SLOT_SIZE ||
        (s->base&0x1ffffu) || !d || !n || n!=program_size(off) ||
        (n==1u && *d!=RB_COMMIT) ||
        !recorder_v8_flash_range_safe(&s->f,addr&~0xfffu,RV8_SECTOR_SIZE) ||
        !read_page(s,addr&~0xffu,&s->q) || !erased(s->q.b,addr&0xffu)) return false;
    if (!recorder_v8_flash_program(&s->f,addr,d,n)) return false;
    if (!read_page(s,addr&~0xffu,&s->q) || !erased(s->q.b,(addr&0xffu)+n)) recorder_v8_flash_stop(s->a);
    for (unsigned j=0; j<n; ++j) if (s->q.b[(addr&0xffu)+j]!=d[j]) recorder_v8_flash_stop(s->a);
    return true;
}

static bool preflight(writer_t *s)
{
    return recorder_v8_flash_open(&s->f,s->a) &&
           recorder_v8_flash_slot_safe(&s->f,(s->base>>17)-1u);
}

static bool erase_sector(writer_t *s, unsigned sector)
{
    if (sector<1u || sector>=RV8_SLOT_SIZE/RV8_SECTOR_SIZE) return false;
    uint32_t addr=s->base+sector*RV8_SECTOR_SIZE;
    if (!recorder_v8_flash_erase_sector(&s->f,addr)) return false;
    if (!blank_range(s,addr,addr+RV8_SECTOR_SIZE)) recorder_v8_flash_stop(s->a);
    return true;
}

/* The manifest identifies this slot and the fixed buffered chunk layout. */
static uint32_t crc(uint32_t r, const uint8_t *p, unsigned n)
{
    while (n--) {
        r^=*p++;
        for (unsigned j=0; j<8u; ++j) r=(r>>1)^(0xedb88320u&(0u-(r&1u)));
    }
    return r;
}
static void manifest(page_t *p,uint32_t base)
{
    p->w[0]=RB_MANIFEST_MAGIC; p->w[1]=RB_VERSION;
    p->w[2]=base; p->w[3]=base+RB_DATA_OFFSET;
    p->w[4]=RB_STRIDE; p->w[5]=RB_CLIPS; p->w[6]=RB_RATE; p->w[7]=RB_CODEC;
}
static const uint8_t commit_byte=RB_COMMIT;
static void seal(page_t *p, unsigned off, unsigned size)
{
    p->w[off/4u]=~crc(UINT32_MAX,p->b,off);
    for (unsigned i=off/4u+1u; i<size/4u; ++i) p->w[i]=UINT32_MAX;
}

static bool reserve(writer_t *s)
{
    manifest(&s->p,s->base);
    seal(&s->p,RB_MANIFEST_CRC,RB_MANIFEST_SIZE);
    return program(s,RB_MANIFEST_OFFSET,s->p.b,RB_MANIFEST_SIZE) &&
           program(s,RB_SEAL_OFFSET,&commit_byte,1u);
}

static inline __attribute__((always_inline)) bool append(writer_t *s,unsigned i,uint32_t freq)
{
    if (i>=RB_CLIPS) return false;
    uint32_t off=RB_DATA_OFFSET+i*RB_STRIDE;
    if (!blank_range(s,s->base+off,s->base+off+RB_STRIDE)) return false;
    for (unsigned n=0; n<BYTES; n+=PAGE)
        if (!program(s,off+n,s->clip+n,PAGE)) return false;
    page_t *p=&s->p;
    p->w[0]=RB_META_MAGIC; p->w[1]=RB_VERSION; p->w[2]=i+1u;
    p->w[3]=SAMPLES; p->w[4]=RB_RATE; p->w[5]=BYTES; p->w[6]=freq;
    p->w[7]=~crc(UINT32_MAX,s->clip,BYTES);
    seal(p,RB_META_CRC,RB_META_SIZE);
    return program(s,off+RB_META_OFFSET,p->b,RB_META_SIZE) &&
           program(s,off+RB_COMMIT_OFFSET,&commit_byte,1u);
}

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

static bool capture(const app_api_t *a,uint8_t *clip)
{
    uint32_t r=reg_base(RCC), g=reg_base(GPIO), adc=reg_base(ADC), dac=reg_base(DAC);
    if (!(RD(r+0x34u)&1u) || !(RD(r+0x40u)&(1u<<9))) return false;
    uint32_t cr2=RD(adc+8u), rcc=RD(r+0x3cu);
    if ((cr2&0x006e8907u)!=0x000e0001u || RD(adc+4u) ||
        (RD(adc+0x30u)&0x00f00000u) || (RD(adc)&OVER) ||
        ((RD(r+0x38u)&1u) && ((RD(DMA+8u)|RD(DMA+0x30u))&1u)) ||
        ((rcc&16u) && (RD(0x40001000u)&1u))) return false;
    if (!(rcc&DACEN)) WR(r+0x3cu,rcc|DACEN);
    if (!(RD(r+0x3cu)&DACEN)) return false;
    bool ok=false;
    if (!RD(dac)) {
        uint32_t pin=RD(g)&PA4, dhr=RD(dac+8u)&4095u;
        a->audio_path(false);
        a->af_capture_open();
        if ((RD(g)&PA4)==PA4 && RD(dac)==0x3fu && (RD(adc+0x38u)&31u)==4u) {
            a->set_af(APP_AF_FM);
            a->delay_ms(50u);
            a->audio_path(true);
            uint16_t steps[89];
            expand_steps(steps);
            adpcm_t codec;
            adpcm_init(&codec,steps,indices);
            uint32_t next=a->cycles_48mhz()+PERIOD;
            unsigned i=0;
            for (; i<SAMPLES && wait_slot(a,next); ++i) {
                next+=PERIOD;
                int v=sample(a,adc,cr2,next);
                if (v<0) break;
                unsigned n=adpcm_encode(&codec,(uint16_t)v);
                if (i&1u) clip[i>>1]|=(uint8_t)(n<<4);
                else clip[i>>1]=(uint8_t)n;
                if (app_cycles_reached(a->cycles_48mhz(),next)) break;
            }
            if (i==SAMPLES) ok=true;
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
    return ok;
}

static uint32_t fm(const app_api_t *a)
{
    app_beam_channel_t ch;
    ch.modulation=255u;
    a->beam_get(&ch);
    const uint32_t f=a->rx_freq();
    return !ch.modulation && f<RB_FREQ_LIMIT ? f : 0;
}

static void draw(const app_api_t *a,unsigned state,unsigned first,unsigned last)
{
    static const char title[][8]={"Record","M OK","IDLE","ARM","FULL","STOP","SAVE","RST!","SPI!","CS!"};
    char label[]={'S',(char)('0'+first),'-','S',(char)('0'+last),0};
    a->display_clear();
    if (state<=FULL) a->draw_frequency(a->rx_freq(),0,0);
    a->print_bold(title[state],0,127,3);
    a->print_bold(label,0,127,2);
    a->print_bold("U/D SEL M OK F ARM",0,127,5);
    a->print_bold("EXIT RETURN",0,127,6);
    a->blit_page(8);
}

__attribute__((noinline))
static void worker(const app_api_t *a)
{
    static const uint8_t ranges[]={0x11,0x12,0x13,0x14,0x22,0x23,0x24,0x33,0x34,0x44};
    writer_t s;
    s.a=a;
    int next=0;
    unsigned range=9, first=4, slot=4, end=4, state=NEW;
    uint8_t prev=a->get_key();
    if (prev==APP_KEY_EXIT) return;
    draw(a,state,first,end);
    for (;;) {
        const uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT) return;
        unsigned before=state;
        if (prev==APP_KEY_INVALID) {
            if (state==NEW && (key==APP_KEY_UP || key==APP_KEY_DOWN)) {
                if (key==APP_KEY_UP) range=range==9u ? 0u : range+1u;
                else range=range ? range-1u : 9u;
                first=ranges[range]>>4;
                slot=first;
                end=ranges[range]&15u;
                draw(a,NEW,first,end);
            } else if (key==APP_KEY_MENU && state<=CONFIRM) {
                if (state==NEW) state=CONFIRM;
                else {
                    bool failed=!fm(a);
                    draw(a,CHECK,first,end);
                    for (unsigned target=slot; target<=end && !failed; ++target) {
                        s.base=(target+1u)<<17;
                        failed=!preflight(&s);
                    }
                    for (unsigned target=slot; target<=end && !failed; ++target) {
                        s.base=(target+1u)<<17;
                        failed=!preflight(&s);
                        for (unsigned sector=2; sector<32u && !failed; ++sector)
                            failed=!erase_sector(&s,sector);
                        if (!failed) failed=!erase_sector(&s,1u);
                    }
                    s.base=(slot+1u)<<17;
                    next=1;
                    if (failed || !preflight(&s) || !reserve(&s)) break;
                    state=PAUSED;
                }
            } else if (key==APP_KEY_F) {
                if (state==CONFIRM) state=NEW;
                else if (state==PAUSED || state==ARMED) state^=1u;
            }
        }
        /* Recheck carrier for every buffered chunk. A completed capture may
         * be saved after SQL closes, but cannot authorize another capture. */
        if (state==ARMED && (a->bk_read(0x0cu)&2u)) {
            uint32_t f=fm(a);
            if (!f || !capture(a,s.clip)) break;
            draw(a,CHECK,slot,end);
            if (fm(a)!=f || !preflight(&s) ||
                !append(&s,(unsigned)next-1u,f)) break;
            if (++next>(int)RB_CLIPS) {
                if (slot<end) {
                    s.base=(++slot+1u)<<17;
                    next=1;
                    if (!preflight(&s) || !reserve(&s)) break;
                    state=ARMED;
                } else state=FULL;
            } else state=ARMED;
            before=CHECK;
        }
        if (state!=before) draw(a,state,first,end);
        prev=key;
        a->delay_ms(40u);
    }
    draw(a,FAILED,first,end);
    while (a->get_key()!=APP_KEY_EXIT) a->delay_ms(40u);
}

static bool equal(const char *a,const char *b)
{
    if (!a) return false;
    while (*a && *a==*b) { ++a; ++b; }
    return *a==*b;
}

__attribute__((section(".text.entry"),used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major!=APP_ABI_MAJOR || a->api_level<5u ||
        a->api_size<offsetof(app_api_t,flash_ctl)+sizeof a->flash_ctl) return;
#define FIELD(f) (offsetof(app_api_t,f)/sizeof(void (*)(void)))
    static const uint8_t required[]={
        FIELD(display_clear),FIELD(print_bold),FIELD(blit_page),FIELD(get_key),FIELD(flash_ctl),
        FIELD(draw_frequency),FIELD(delay_ms),FIELD(sys_stack_free_now),FIELD(cycles_48mhz),FIELD(rx_freq),FIELD(beam_get),
        FIELD(bk_read),FIELD(audio_path),FIELD(set_af),FIELD(af_capture_open),FIELD(af_capture_close)
    };
#undef FIELD
    for (unsigned i=0; i<sizeof required; ++i) {
        void (*fn)(void);
        __builtin_memcpy(&fn,__builtin_assume_aligned((const char *)a+required[i]*sizeof fn,sizeof fn),sizeof fn);
        if (!fn) return;
    }
    if (!equal(a->sys_edition,"Fusion") || !equal(a->sys_version,"F4HWN v8.0.0")) return;
    if (a->sys_stack_free_now()>=MIN_STACK) worker(a);
}
#endif
