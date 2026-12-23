/* Private, unpackaged stock Fusion v7.0.0 writer. No continuous acquisition,
 * firmware writes, erase, overwrite, or recovery writes. */
#include "recorder_store.h"
#include "adpcm.h"

#if defined(RECORDER_SHORT_PRIVATE) && defined(__thumb__) && !defined(HOST_TEST)
#define SHORT_TARGET 1
#elif defined(RECORDER_SHORT_PRIVATE) && defined(HOST_TEST) && !defined(__arm__) && !defined(__thumb__) && !defined(__aarch64__)
#define SHORT_TARGET 0
#endif
#ifdef SHORT_TARGET

#define RCC 0x40021000u
#define GPIO 0x50000000u
#define DMA 0x40020000u
#define SPI 0x40003800u
#define ADC 0x40012400u
#define DAC 0x40007400u
#define SR (SPI+8u)
#define CS 8u
#define SPI_IDLE 0x1efbu
#define DACEN (1u<<29)
#define PA4 (3u<<8)
#define TRIGGER (1u<<20)
#define START (1u<<22)
#define EOC 2u
#define OVER (1u<<5)
#define ADC_CLEAR (~(EOC | OVER | (1u<<4)))
#define PERIOD 6000u
#define SAMPLES 4096u
#define BYTES (SAMPLES/2u)
#define MIN_STACK 3456u
#define A 0x100000u
#define B 0x101000u
#define MARKER_END 0x102000u
#define PAGE RS_PAGE_SIZE
#define FRAME_LIMIT 48000u
#define PP_LIMIT 240000u

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "little-endian records");
_Static_assert(PAGE == 256u && BYTES == 8u*PAGE && BYTES <= RS_PAYLOAD_MAX &&
               RS_SLOT_BASE == 0xa0000u && RS_SLOT_END == 0xc0000u && RS_EXTENT_COUNT == 7u &&
               RS_SLOT_BASE+0x1000u == RS_MANIFEST_ADDR && RS_MANIFEST_ADDR+PAGE == RS_MANIFEST_COMMIT &&
               RS_MANIFEST_COMMIT+PAGE == RS_DESCRIPTOR_BASE && RS_META_OFFSET == PAGE &&
               RS_DESCRIPTOR_STRIDE == 2u*PAGE && RS_COMMIT_OFFSET+PAGE == RS_EXTENT_SIZE &&
               !(RS_EXTENT_SIZE & (RS_EXTENT_SIZE-1u)) &&
               RS_DESCRIPTOR_BASE+RS_EXTENT_COUNT*RS_DESCRIPTOR_STRIDE == RS_PAYLOAD_BASE &&
               RS_PAYLOAD_BASE+RS_EXTENT_COUNT*RS_EXTENT_SIZE == RS_TAIL_BASE &&
               RS_TAIL_BASE+0x2000u == RS_SLOT_END, "approved S4 geometry");

#if SHORT_TARGET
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
#else
extern uint32_t short_host_read32(uint32_t addr);
extern void short_host_write32(uint32_t addr, uint32_t value);
extern void short_host_write8(uint32_t addr, uint8_t value);
extern uint32_t short_host_irq_save(void);
extern void short_host_irq_restore(uint32_t pm);
extern void short_host_blocked(void);
#define RD short_host_read32
#define WR short_host_write32
#define W8 short_host_write8
#define irq_save short_host_irq_save
#define irq_restore short_host_irq_restore
#endif

enum { NEW, CONFIRM, PAUSED, ARMED, FULL, FAILED, CHECK, RESET, SPI_ERR, CS_ERR };
static void draw(const app_api_t *a,unsigned state,unsigned slot);

__attribute__((noreturn,noinline))
static void blocked(const app_api_t *a,unsigned why)
{
    /* LCD SPI1 only. Never poll keys or return through the NOR journal. */
    draw(a,why,0);
#if !SHORT_TARGET
    short_host_blocked();
#endif
    for (;;) __asm volatile("" ::: "memory");
}

static inline uint32_t reg_base(uint32_t b)
{
    __asm volatile("" : "+r"(b));
    return b;
}

/* Allow the pin input to settle after changing the output latch. */
static bool cs(uint32_t g, uint32_t want)
{
    for (unsigned i=0; i<24u; ++i)
        if (!(((RD(g+0x10u)^want) | (RD(g+0x14u)^want)) & CS)) return true;
    return false;
}

/* Audit inherited pins, SPI2, DMA 4/5 and pending DMA IRQ. Never clear a
 * flag or reconfigure this bus, including on failure. */
static inline __attribute__((always_inline)) bool guard(void)
{
    uint32_t b = reg_base(RCC);
    if (!(RD(b+0x34u) & RD(b+0x38u) & 1u) || !(RD(b+0x3cu)&(1u<<14))) return false;
    b = reg_base(GPIO);
    if ((RD(b)&0xffu)!=0x6au || (RD(b+4u)&15u) || (RD(b+0x20u)&0xfffu)!=0x998u || !cs(b,CS))
        return false;
    b = reg_base(SPI);
    if ((RD(b)&0xffffu)!=0x0347u || (RD(b+4u)&0xf7u) || (RD(b+0x1cu)&0x0c00u) || (RD(b+8u)&SPI_IDLE)!=2u)
        return false;
    b = reg_base(DMA);
    uint32_t c4 = RD(b+0x44u), c5 = RD(b+0x58u);
    return !(((c4|c5)&0x402eu) || ((c4&1u) && RD(b+0x48u)) || ((c5&1u) && RD(b+0x5cu)) ||
             (RD(b)&0x88000u) || (RD(0xe000e200u)&(1u<<11)));
}

/* As in T5A, bound each edge and the whole frame independently. Do not
 * reject a full page merely because normal wait states accumulate. */
static bool spi_wait(unsigned mask, unsigned value)
{
    for (unsigned i=0; i<24u; ++i) {
        uint32_t sr = RD(SR);
        if (sr&0x78u) break;
        if ((sr&mask)==value) return true;
    }
    return false;
}

static int transfer(unsigned v)
{
    if (!spi_wait(2u,2u)) return -1;
    W8(SPI+12u,v);
    if (!spi_wait(1u,1u)) return -1;
    return (uint8_t)RD(SPI+12u);
}

enum { POLL, PP=2, READ=3, SR1=5, WREN=6, CONFIG=0x15, SR2=0x35, JEDEC=0x9f };

typedef union { uint32_t w[PAGE/4u]; uint8_t b[PAGE]; } page_t;
typedef struct {
    const app_api_t *a;
    uint32_t pp_end, base;
    page_t p, q;
    uint8_t clip[BYTES];
} writer_t;

/* Fixed private opcodes. READ fills a whole page; PP sends only its
 * supplied prefix. Negative means a failed frame with verified physical CS
 * high and SPI idle, not proof that the NOR's status is safe. */
static int frame(writer_t *s, unsigned op, uint32_t addr, uint8_t *data, unsigned n)
{
    uint32_t (*clock)(void) = s->a->cycles_48mhz;
    uint32_t pm=irq_save();
    if (pm || !guard()) { irq_restore(pm); blocked(s->a,SPI_ERR); }
    /* Sample both endpoints while SysTick cannot enter its ISR. A stale
     * negative delta is not elapsed time; allow a fresh sample, not a write. */
    uint32_t start=clock();
    int r=-1;
    unsigned spins=64;
    while ((int32_t)(clock()-start)<48)
        if (!--spins) goto done;
    start=clock();
    if (op==POLL && start-s->pp_end>=PP_LIMIT) goto done;
    uint32_t g=reg_base(GPIO);
    WR(g+0x28u,CS);
    if (!cs(g,0)) {
        WR(g+0x18u,CS);
        irq_restore(pm);
        blocked(s->a,CS_ERR);
    }
    bool ok=transfer(op==POLL ? SR1 : op)>=0;
    if (addr)
        for (int sh=16; sh>=0 && ok; sh-=8) ok=transfer((uint8_t)(addr>>sh))>=0;
    r=0;
    for (unsigned i=0; ok && i<n; ++i) {
        if (!(i&7u) && clock()-start>=FRAME_LIMIT) { ok=false; break; }
        int v=transfer(op==PP ? data[i] : 0xffu);
        if (v<0) ok=false;
        else if (op==READ) data[i]=(uint8_t)v;
        else if (!addr) r=(r<<8)|v;
    }
    bool idle=spi_wait(SPI_IDLE,2u);
    if (op==PP) s->pp_end=clock();
    WR(g+0x18u,CS);
    bool released=cs(g,CS);
    if (!idle || !released) {
        irq_restore(pm);
        blocked(s->a, idle ? CS_ERR : SPI_ERR);
    }
    uint32_t elapsed=clock();
    if (!ok || elapsed-start>=FRAME_LIMIT || (op==POLL && elapsed-s->pp_end>=PP_LIMIT)) r=-1;
 done:
    irq_restore(pm);
    return r;
}

static int status(writer_t *s, unsigned op)
{
    return frame(s,op,0,NULL,1u);
}

static bool idle_status(writer_t *s)
{
    int sr1=status(s,SR1);
    if (sr1<0 || (sr1&3)) blocked(s->a,RESET);
    int sr2=status(s,SR2);
    if (sr2<0 || (sr2&0x80)) blocked(s->a,RESET);
    return !(sr1|sr2);
}

static bool qualify(writer_t *s)
{
    return idle_status(s) && frame(s,JEDEC,0,NULL,3u)==0x852015 && status(s,CONFIG)==0;
}

static bool erased(const uint8_t *p, unsigned used)
{
    for (unsigned i=used; i<PAGE; ++i) if (p[i]!=0xffu) return false;
    return true;
}

/* Whitelist offsets before adding the selected, independently checked base. */
static unsigned program_size(uint32_t off)
{
    if (off&(PAGE-1u)) return 0;
    if (off==0x1000u) return RS_MANIFEST_SIZE;
    if (off==0x1100u) return 1u;
    if (off-0x1200u < 0xe00u) return off&RS_META_OFFSET ? RS_META_SIZE : RS_INTENT_SIZE;
    off-=0x2000u;
    if (off>=RS_EXTENT_COUNT*RS_EXTENT_SIZE) return 0;
    off &= RS_EXTENT_SIZE-1u;
    return off==RS_COMMIT_OFFSET ? 1u : off<BYTES ? PAGE : 0u;
}

static bool read_page(writer_t *s, uint32_t addr, page_t *p)
{
    return !frame(s,READ,addr,p->b,PAGE);
}

static bool program(writer_t *s, uint32_t off, const uint8_t *d, unsigned n)
{
    const uint32_t addr=s->base+off;
    if (s->base-0x40000u>0x60000u || (s->base&0x1ffffu) ||
        !n || n!=program_size(off) || (n==1u && *d!=RS_COMMIT_VALUE) ||
        !idle_status(s) || !read_page(s,addr,&s->q) || !erased(s->q.b,0)) return false;
    /* A partially sent command may already have changed the NOR. Once WREN
     * is attempted, require exact idle, otherwise stop without WRDI/retry. */
    if (frame(s,WREN,0,NULL,0) || status(s,SR1)!=2 || frame(s,PP,addr,(uint8_t *)d,n)) blocked(s->a,RESET);
    for (unsigned i=0; i<1024u; ++i) {
        int v=status(s,POLL);
        if (!v) {
            if (!idle_status(s) || status(s,CONFIG)!=0) blocked(s->a,RESET);
            if (!read_page(s,addr,&s->q) || !erased(s->q.b,n)) return false;
            for (unsigned j=0; j<n; ++j) if (s->q.b[j]!=d[j]) return false;
            return true;
        }
        if (v!=1 && v!=3) break;
    }
    blocked(s->a,RESET);
}

static bool page(writer_t *s, uint32_t addr)
{
    return !(addr&(PAGE-1u)) &&
           (addr-s->base<0x20000u || addr-A<MARKER_END-A) && read_page(s,addr,&s->p);
}

static bool blank_range(writer_t *s, uint32_t addr, uint32_t end)
{
    for (; addr<end; addr+=PAGE) if (!page(s,addr) || !erased(s->p.b,0)) return false;
    return true;
}

static uint32_t crc(uint32_t r, const uint8_t *p, unsigned n)
{
    while (n--) {
        r^=*p++;
        for (unsigned j=0; j<8u; ++j) r=(r>>1)^(0xedb88320u&(0u-(r&1u)));
    }
    return r;
}

static bool sealed(const page_t *p, unsigned n)
{
    return p->w[n/4u]==~crc(UINT32_MAX,p->b,n) && erased(p->b,n+4u);
}

static int marker(writer_t *s, uint32_t addr, uint32_t *gen)
{
    if (!page(s,addr)) return -1;
    const page_t *p=&s->p;
    int slot=p->b[16];
    if (erased(p->b,0)) slot=255;
    else if (p->w[0]!=0x33504d46u || p->w[2]-1u>=0x1d800u || slot>=5 ||
             (slot^p->b[17])!=255 || p->b[18]>=5u || (p->b[18]^p->b[19])!=255 ||
             !sealed(p,20u)) return -1;
    *gen=p->w[1];
    return blank_range(s,addr+PAGE,addr+0x1000u) ? slot : -1;
}

static bool markers(writer_t *s)
{
    uint32_t ga,gb;
    int sa=marker(s,A,&ga), sb=marker(s,B,&gb);
    int slot=(int)((s->base>>17)-1u);
    if (sa<0 || sa==255 || sb<0 || sa==slot || sb==slot) return false;
    if (sb==255) return !ga && !sa;
    return (!sb && gb-ga==1u) || (!sa && ga-gb==1u);
}

static bool preflight(writer_t *s)
{
    return qualify(s) && markers(s);
}

/* The fixed prefix is shared by read and write, including the standard
 * CRC32 of the 40 manifest field bytes. Remaining bytes are FF. */
static const uint32_t manifest[] = {
    RS_MANIFEST_MAGIC, RS_VERSION, RS_EXTENT_COUNT, RS_DESCRIPTOR_BASE,
    RS_DESCRIPTOR_STRIDE, RS_PAYLOAD_BASE, RS_EXTENT_SIZE, RS_PAYLOAD_MAX,
    RS_RATE, RS_CODEC
};
static const uint8_t commit_byte=RS_COMMIT_VALUE;

static bool commit_page(writer_t *s, uint32_t addr, uint8_t val)
{
    return page(s,addr) && s->p.b[0]==val && erased(s->p.b,1u);
}

/* Scan once per confirmation. Payload validation belongs to Library.
 * An interrupted intent is never reclaimed or skipped by this writer. */
static int survey(writer_t *s)
{
    const uint32_t b=s->base;
    page_t *p=&s->p;
    if (!preflight(s) || !blank_range(s,b,b+0x1000u) ||
        !page(s,b+0x1000u)) return -1;
    if (erased(p->b,0))
        return blank_range(s,b+0x1100u,b+0x20000u) ? 0 : -1;
    for (unsigned i=0; i<sizeof manifest/4u; ++i) {
        uint32_t want=manifest[i];
        if (i==3u || i==5u) want+=b-RS_SLOT_BASE;
        if (p->w[i]!=want) return -1;
    }
    if (!sealed(p,RS_MANIFEST_CRC_OFF) || !commit_page(s,b+0x1100u,RS_COMMIT_VALUE)) return -1;
    for (unsigned i=0; i<RS_EXTENT_COUNT; ++i) {
        if (!page(s,b+0x1200u+i*RS_DESCRIPTOR_STRIDE)) return -1;
        if (erased(p->b,0)) return (int)i+1;
        if (p->w[0]!=RS_INTENT_MAGIC || p->w[1]!=RS_VERSION || p->w[2]!=i+1u ||
            !sealed(p,RS_INTENT_CRC_OFF) ||
            !commit_page(s,b+0x2000u+i*RS_EXTENT_SIZE+RS_COMMIT_OFFSET,RS_COMMIT_VALUE)) return -1;
    }
    return RS_EXTENT_COUNT+1;
}

static void seal(page_t *p, unsigned off, unsigned size)
{
    p->w[off/4u]=~crc(UINT32_MAX,p->b,off);
    for (unsigned i=off/4u+1u; i<size/4u; ++i) p->w[i]=UINT32_MAX;
}

static bool reserve(writer_t *s)
{
    for (unsigned i=0; i<sizeof manifest/4u; ++i) s->p.w[i]=manifest[i];
    s->p.w[3]=s->base+0x1200u;
    s->p.w[5]=s->base+0x2000u;
    seal(&s->p,RS_MANIFEST_CRC_OFF,RS_MANIFEST_SIZE);
    return program(s,0x1000u,s->p.b,RS_MANIFEST_SIZE) &&
           program(s,0x1100u,&commit_byte,1u);
}

static inline __attribute__((always_inline)) bool append(writer_t *s, unsigned i, uint32_t freq)
{
    if (i>=RS_EXTENT_COUNT) return false;
    const uint32_t desc=0x1200u+i*RS_DESCRIPTOR_STRIDE;
    const uint32_t base=0x2000u+i*RS_EXTENT_SIZE;
    /* Precheck all destination pages before creating an intent. A stale or
     * inconsistent directory must not burn a fresh intent beside old data. */
    const uint32_t b=s->base;
    if (!blank_range(s,b+desc,b+desc+2u*PAGE) ||
        !blank_range(s,b+base,b+base+RS_EXTENT_SIZE)) return false;
    page_t *p=&s->p;
    p->w[0]=RS_INTENT_MAGIC; p->w[1]=RS_VERSION; p->w[2]=i+1u;
    seal(p,RS_INTENT_CRC_OFF,RS_INTENT_SIZE);
    if (!program(s,desc,p->b,RS_INTENT_SIZE)) return false;
    for (unsigned off=0; off<BYTES; off+=PAGE)
        if (!program(s,base+off,s->clip+off,PAGE)) return false;
    p->w[0]=RS_META_MAGIC; p->w[3]=SAMPLES; p->w[4]=RS_RATE; p->w[5]=BYTES;
    p->w[6]=freq; p->w[7]=0; p->w[8]=RS_MODE; p->w[9]=~crc(UINT32_MAX,s->clip,BYTES);
    seal(p,RS_META_CRC_OFF,RS_META_SIZE);
    return program(s,desc+PAGE,p->b,RS_META_SIZE) && program(s,base+RS_COMMIT_OFFSET,&commit_byte,1u);
}

/* Exact IMA table, expanded before capture; see the fixed Library. */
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
    return !ch.modulation && f<RS_FREQ_LIMIT ? f : 0;
}

static void draw(const app_api_t *a,unsigned state,unsigned slot)
{
    static const char title[][5]={"SEL","M OK","IDLE","ARM","FULL","STOP","SAVE","RST!","SPI!","CS!"};
    char label[]={'S',(char)('0'+slot),0};
    a->display_clear();
    a->print_bold(title[state],0,127,0);
    a->print_bold(label,0,127,2);
    a->blit_page(8);
}

__attribute__((noinline))
static void worker(const app_api_t *a)
{
    writer_t s;
    s.a=a;
    int next=0;
    unsigned state=NEW, slot=4;
    bool seen=false;
    uint8_t prev=a->get_key();
    if (prev==APP_KEY_EXIT) return;
    draw(a,state,slot);
    for (;;) {
        const uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT) return;
        unsigned before=state;
        if (prev==APP_KEY_INVALID) {
            if (state==NEW && (key==APP_KEY_UP || key==APP_KEY_DOWN)) {
                slot=1u+((slot+(key==APP_KEY_UP ? 0u : 2u))&3u);
                draw(a,NEW,slot);
            } else if (key==APP_KEY_MENU && state<=CONFIRM) {
                if (state==NEW) state=CONFIRM;
                else {
                    draw(a,CHECK,slot);
                    s.base=(slot+1u)<<17;
                    if (!fm(a) || (next=survey(&s))<0 || (!next && !reserve(&s))) break;
                    if (!next) next=1;
                    state=next>(int)RS_EXTENT_COUNT ? FULL : PAUSED;
                }
            } else if (key==APP_KEY_F) {
                if (state==CONFIRM) state=NEW;
                else if (state==PAUSED || state==ARMED) state^=1u;
            }
        }
        if (!(a->bk_read(0x0cu)&2u)) seen=false;
        else if (state==ARMED && !seen) {
            seen=true;
            uint32_t f=fm(a);
            if (!f || !capture(a,s.clip)) break;
            draw(a,CHECK,slot);
            if (fm(a)!=f || !preflight(&s) ||
                !append(&s,(unsigned)next-1u,f)) break;
            state=++next>(int)RS_EXTENT_COUNT ? FULL : ARMED;
            before=CHECK;
        }
        if (state!=before) draw(a,state,slot);
        prev=key;
        a->delay_ms(40u);
    }
    draw(a,FAILED,slot);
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
    if (!a || a->abi_major!=APP_ABI_MAJOR || a->api_level<3u ||
        a->api_size<offsetof(app_api_t,blit_page)+sizeof a->blit_page) return;
#define FIELD(f) (offsetof(app_api_t,f)/sizeof(void (*)(void)))
    static const uint8_t required[]={
        FIELD(display_clear),FIELD(print_bold),FIELD(blit_page),FIELD(get_key),
        FIELD(delay_ms),FIELD(sys_stack_free_now),FIELD(cycles_48mhz),FIELD(rx_freq),FIELD(beam_get),
        FIELD(bk_read),FIELD(audio_path),FIELD(set_af),FIELD(af_capture_open),FIELD(af_capture_close)
    };
#undef FIELD
    for (unsigned i=0; i<sizeof required; ++i) {
        void (*fn)(void);
        __builtin_memcpy(&fn,__builtin_assume_aligned((const char *)a+required[i]*sizeof fn,sizeof fn),sizeof fn);
        if (!fn) return;
    }
    if (!equal(a->sys_edition,"Fusion") || !equal(a->sys_version,"F4HWN v7.0.0") ||
        !equal(a->sys_build_commit,"f6f34cbc")) return;
    if (a->sys_stack_free_now()>=MIN_STACK) worker(a);
}
#endif
