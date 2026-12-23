/* Private long RX recorder candidate for stock Fusion v7.0.0.
 * The stock link gate must pass before this can be packaged. */
#include "recorder_long_format.h"
#include "adpcm.h"
#include "app_api.h"
#include <stddef.h>

#if defined(RECORDER_LONG_PRIVATE) && defined(__thumb__) && !defined(HOST_TEST)
#define LONG_TARGET 1
#elif defined(RECORDER_LONG_PRIVATE) && defined(HOST_TEST) && !defined(__arm__) && !defined(__thumb__) && !defined(__aarch64__)
#define LONG_TARGET 0
#endif
#ifdef LONG_TARGET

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
#define OVER (1u<<5)
#define PERIOD 12000u
#define HALF (2u * PAGE)
#define RING (2u * HALF)
#define MIN_STACK 4096u
#define A 0x100000u
#define B 0x101000u
#define MARKER_END 0x102000u
#define PAGE RL_PAGE_SIZE
#define FRAME_LIMIT 48000u
#define PP_LIMIT 240000u

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "little-endian records");
_Static_assert(PAGE == 256u && RL_PAYLOAD_MAX == 480u*PAGE &&
               PERIOD*RL_RATE == 48000000u, "long DMA geometry");

#if LONG_TARGET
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
extern uint32_t long_host_read32(uint32_t addr);
extern void long_host_write32(uint32_t addr, uint32_t value);
extern void long_host_write8(uint32_t addr, uint8_t value);
extern uint32_t long_host_irq_save(void);
extern void long_host_irq_restore(uint32_t pm);
extern void long_host_blocked(void);
#define RD long_host_read32
#define WR long_host_write32
#define W8 long_host_write8
#define irq_save long_host_irq_save
#define irq_restore long_host_irq_restore
#endif

enum { NEW, CONFIRM, RECORDING, FULL, SAVED, FAILED, CHECK, RESET, SPI_ERR, CS_ERR, DMA_ERR };
static void draw(const app_api_t *a,unsigned state,unsigned slot);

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
    uint32_t gate, adc_cr2, dma_ccr, dma_ndtr, dma_par, dma_mar, dma_map;
    uint32_t tim_arr, tim_cnt, epoch, progress, expected, ring_addr;
    uint32_t pin, dac_gate, dac_cr, dac_dhr, sqr3, smpr3;
    bool audio, leased;
    volatile uint16_t ring[RING];
} capture_t;
typedef struct {
    const app_api_t *a;
    uint32_t pp_end, base;
    bool exit_after;
    page_t p, q;
    capture_t cap;
} writer_t;

static bool capture_stop(writer_t *s, bool clean);
__attribute__((noreturn,noinline))
static void halt(writer_t *s,unsigned why)
{
    /* The DMA destination lives on this stack. Never unwind an uncertain
     * lease or return through the firmware journal with an unsafe NOR. */
    draw(s->a,why,0);
#if !LONG_TARGET
    long_host_blocked();
#endif
    for (;;) __asm volatile("" ::: "memory");
}

__attribute__((noreturn,noinline))
static void blocked(writer_t *s,unsigned why)
{
    (void)capture_stop(s,false);
    halt(s,why);
}

/* Fixed private opcodes. READ fills a whole page; PP sends only its
 * supplied prefix. Negative means a failed frame with verified physical CS
 * high and SPI idle, not proof that the NOR's status is safe. */
static int frame(writer_t *s, unsigned op, uint32_t addr, uint8_t *data, unsigned n)
{
    uint32_t (*clock)(void) = s->a->cycles_48mhz;
    uint32_t pm=irq_save();
    if (pm || !guard()) { irq_restore(pm); blocked(s,SPI_ERR); }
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
        blocked(s,CS_ERR);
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
        blocked(s, idle ? CS_ERR : SPI_ERR);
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
    if (sr1<0 || (sr1&3)) blocked(s,RESET);
    int sr2=status(s,SR2);
    if (sr2<0 || (sr2&0x80)) blocked(s,RESET);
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
    if (off==RL_MANIFEST_OFFSET) return RL_MANIFEST_SIZE;
    if (off==RL_METADATA_OFFSET) return RL_METADATA_SIZE;
    if (off==RL_SEAL_OFFSET || off==RL_COMMIT_OFFSET) return 1u;
    return off-RL_PAYLOAD_OFFSET<RL_PAYLOAD_MAX ? PAGE : 0u;
}

static bool read_page(writer_t *s, uint32_t addr, page_t *p)
{
    return !frame(s,READ,addr,p->b,PAGE);
}

static bool program(writer_t *s, uint32_t off, const uint8_t *d, unsigned n)
{
    const uint32_t addr=s->base+off;
    if (s->base-RL_FIRST_SLOT >= RL_SLOT_COUNT*RL_SLOT_SIZE || (s->base&(RL_SLOT_SIZE-1u)) ||
        !n || n!=program_size(off) || (n==1u && *d!=RL_SEAL) ||
        !idle_status(s) || !read_page(s,addr,&s->q) || !erased(s->q.b,0)) return false;
    /* A partially sent command may already have changed the NOR. Once WREN
     * is attempted, require exact idle, otherwise stop without WRDI/retry. */
    if (frame(s,WREN,0,NULL,0) || status(s,SR1)!=2 || frame(s,PP,addr,(uint8_t *)d,n)) blocked(s,RESET);
    for (unsigned i=0; i<1024u; ++i) {
        int v=status(s,POLL);
        if (!v) {
            if (!idle_status(s) || status(s,CONFIG)!=0) blocked(s,RESET);
            if (!read_page(s,addr,&s->q) || !erased(s->q.b,n)) return false;
            for (unsigned j=0; j<n; ++j) if (s->q.b[j]!=d[j]) return false;
            return true;
        }
        if (v!=1 && v!=3) break;
    }
    blocked(s,RESET);
}

static bool page(writer_t *s, uint32_t addr)
{
    return !(addr&(PAGE-1u)) &&
           (addr-s->base<RL_SLOT_SIZE || addr-A<MARKER_END-A) && read_page(s,addr,&s->p);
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

/* DMA channel 1 and TIM3 lease. Only the verified ADC/DMA path is changed.
 * PA4 receives AC-coupled stock FM audio. No analog attenuation measurement
 * at/above 2 kHz Nyquist is available for the 4 kHz capture path. */
#define TIM 0x40000400u
#define MAP 0x40010008u
#define IRQ 0xe000e100u
#define OWNER_IRQS ((1u<<9)|(1u<<12)|(1u<<16))
#define DMA_MODE 0x35a1u
#define ADC_MODE 0x00180101u
#define DMA_HALVES 6u
#define DMA_FLAGS 15u
#define ADSTP (1u<<27)
#define WINDOW ((RING+1u)*PERIOD)

static bool clear(uint32_t addr,uint32_t mask)
{
    for (unsigned i=0; i<32u; ++i) if (!(RD(addr)&mask)) return true;
    return false;
}

static bool clock_ready(void)
{
    uint32_t r=reg_base(RCC);
    /* Pinned bootloader supplies the clock, resident sets SystemCoreClock to
     * 48MHz. Verify the PLL is locked at nominal 24MHz x2 and both buses
     * undivided. HSE_VALUE is 24MHz in Core/Src/system_py32f071.c. */
    uint32_t pll=RD(r+0xcu)&15u, cr=RD(r);
    return (RD(r+8u)&0x7f3fu)==0x12u && (cr&0x03603800u)==0x03200000u &&
           ((pll==2u && (cr&0x400u) && (RD(r+4u)&0xe000u)==0x8000u) ||
            (pll==3u && (cr&0x20000u))) && RD(0xe000e014u)==479999u &&
           (RD(r+0x34u)&1u) && (RD(r+0x38u)&1u) &&
           (RD(r+0x40u)&0x201u)==0x201u &&
           !(RD(r+0x28u)&1u) && !(RD(r+0x2cu)&2u) && !(RD(r+0x30u)&0x201u) &&
           !((RD(IRQ)|RD(IRQ+0x100u))&OWNER_IRQS);
}

static bool dma_free(uint32_t mar)
{
    uint32_t d=reg_base(DMA);
    uint32_t uart=RD(d+0x1cu);
    if (uart&1u) {
        uint32_t u=RD(d+0x28u);
        if (uart!=0x20a1u || (RD(MAP)&0x3f00u)!=0x700u ||
            RD(d+0x24u)!=0x40013804u || RD(d+0x20u)>256u ||
            u<0x20000000u || u>0x20003f00u ||
            (u<mar+2u*RING && mar<u+256u)) return false;
    }
    for (unsigned off=0x30u; off<=0x80u; off+=0x14u)
        if (RD(d+off)&1u) return false;
    return true;
}

static bool audio_stop(writer_t *s)
{
    capture_t *c=&s->cap;
    if (!c->audio) return true;
    const app_api_t *a=s->a;
    a->audio_path(false);
    a->set_af(APP_AF_MUTE);
    a->af_capture_close();
    uint32_t r=reg_base(RCC), g=reg_base(GPIO), adc=reg_base(ADC);
    /* beta.3 explicitly restores DAC and pin even after the SDK close. */
    if (!(RD(r+0x3cu)&DACEN)) WR(r+0x3cu,RD(r+0x3cu)|DACEN);
    if (!(RD(r+0x3cu)&DACEN)) return false;
    WR(DAC,c->dac_cr);
    WR(DAC+8u,c->dac_dhr);
    WR(g,(RD(g)&~PA4)|c->pin);
    bool ok=RD(DAC)==c->dac_cr && (RD(DAC+8u)&4095u)==c->dac_dhr &&
            (RD(g)&PA4)==c->pin && RD(adc+0x38u)==c->sqr3 && RD(adc+0x14u)==c->smpr3;
    WR(r+0x3cu,(RD(r+0x3cu)&~DACEN)|c->dac_gate);
    if (!ok || (RD(r+0x3cu)&DACEN)!=c->dac_gate) return false;
    c->audio=false;
    return true;
}

static bool capture_stop(writer_t *s,bool clean)
{
    capture_t *c=&s->cap;
    if (c->leased) {
        uint32_t t=reg_base(TIM), d=reg_base(DMA), adc=reg_base(ADC), r=reg_base(RCC);
        WR(t,0u);
        bool timer=clear(t,1u);
        if (RD(adc+8u)&1u) {
            WR(adc+8u,RD(adc+8u)&~TRIGGER);
            WR(adc+4u,ADSTP);
        }
        bool stopped=clear(adc+4u,ADSTP);
        WR(adc+8u,0u);
        bool off=clear(adc+8u,TRIGGER|0x101u);
        WR(d+8u,0u);
        bool dma=clear(d+8u,1u);
        if (!timer || !stopped || !off || !dma) return false;
        if ((RD(d)&(DMA_HALVES|8u)) || (RD(adc)&OVER)) clean=false;
        WR(d+4u,DMA_FLAGS);
        WR(d+0x10u,c->dma_par); WR(d+0x14u,c->dma_mar);
        WR(d+0x0cu,c->dma_ndtr); WR(d+8u,c->dma_ccr);
        WR(MAP,(RD(MAP)&~63u)|c->dma_map);
        WR(t+4u,0u); WR(t+0x2cu,c->tim_arr); WR(t+0x24u,c->tim_cnt);
        WR(t+0x10u,0u); WR(adc,0u);
        if (RD(d+0x10u)!=c->dma_par || RD(d+0x14u)!=c->dma_mar ||
            RD(d+0x0cu)!=c->dma_ndtr || RD(d+8u)!=c->dma_ccr ||
            (RD(MAP)&63u)!=c->dma_map || (RD(d)&DMA_FLAGS) ||
            RD(t) || RD(t+4u) || RD(t+0x2cu)!=c->tim_arr ||
            RD(t+0x24u)!=c->tim_cnt || RD(t+0x10u) || RD(adc) || RD(adc+4u)) return false;
        WR(adc+8u,c->adc_cr2);
        if (RD(adc+8u)!=c->adc_cr2) return false;
        WR(r+0x3cu,(RD(r+0x3cu)&~2u)|c->gate);
        if ((RD(r+0x3cu)&2u)!=c->gate) return false;
        c->leased=false;
    }
    return audio_stop(s) && clean;
}

static bool capture_state(const capture_t *c,unsigned active)
{
    uint32_t t=reg_base(TIM), d=reg_base(DMA), adc=reg_base(ADC);
    return clock_ready() && (RD(RCC+0x3cu)&(DACEN|2u))==(DACEN|2u) &&
           RD(t)==active && RD(t+4u)==0x20u && RD(t+0x2cu)==PERIOD-1u &&
           !RD(t+0xcu) && !RD(t+0x28u) && !RD(t+8u) &&
           RD(d+8u)==DMA_MODE && !(RD(MAP)&63u) && RD(d+0x14u)==c->ring_addr &&
           RD(d+0x10u)==adc+0x50u && dma_free(c->ring_addr) && RD(adc+8u)==ADC_MODE &&
           !RD(adc+4u) && (RD(adc+0x38u)&31u)==4u && !(RD(adc+0x30u)&0xf00000u) &&
           (RD(adc+0x14u)&(7u<<12))==(5u<<12) && (RD(GPIO)&PA4)==PA4 &&
           RD(DAC)==0x3fu && RD(DAC+0x2cu)==2048u;
}

static bool capture_prepare(writer_t *s)
{
    capture_t *c=&s->cap;
    uint32_t r=reg_base(RCC), g=reg_base(GPIO), adc=reg_base(ADC), d=reg_base(DMA), t=reg_base(TIM);
#if LONG_TARGET
    uint32_t mar=(uint32_t)(uintptr_t)c->ring;
#else
    extern uint32_t long_host_dma_address(volatile uint16_t *);
    uint32_t mar=long_host_dma_address(c->ring);
#endif
    if ((mar&1u) || mar<0x20000000u || mar>0x20004000u-sizeof c->ring ||
        !clock_ready() || (RD(0xe000e010u)&7u)!=7u || !dma_free(mar) || (RD(d)&DMA_FLAGS) || (RD(d+8u)&1u) ||
        (RD(adc+8u)&~TRIGGER)!=0xe0001u || RD(adc+4u) || RD(adc) ||
        (RD(adc+0x30u)&0xf00000u) || ((RD(r+0x3cu)&16u) && (RD(0x40001000u)&1u))) return false;
    c->dac_gate=RD(r+0x3cu)&DACEN;
    WR(r+0x3cu,RD(r+0x3cu)|DACEN);
    if (!(RD(r+0x3cu)&DACEN)) return false;
    c->dac_cr=RD(DAC);
    if (c->dac_cr) {
        WR(r+0x3cu,(RD(r+0x3cu)&~DACEN)|c->dac_gate);
        return false;
    }
    c->dac_dhr=RD(DAC+8u)&4095u; c->pin=RD(g)&PA4;
    c->sqr3=RD(adc+0x38u); c->smpr3=RD(adc+0x14u);
    const app_api_t *a=s->a;
    c->audio=true;
    a->audio_path(false); a->af_capture_open(); a->set_af(APP_AF_FM);
    a->delay_ms(50u); a->audio_path(true);
    if (!clock_ready() || !dma_free(mar) || (RD(d)&DMA_FLAGS) || (RD(d+8u)&1u) ||
        (RD(g)&PA4)!=PA4 || RD(DAC)!=0x3fu || RD(DAC+0x2cu)!=2048u ||
        (RD(adc+0x38u)&31u)!=4u || (RD(adc+0x14u)&(7u<<12))!=(5u<<12) ||
        (RD(adc+8u)&~TRIGGER)!=0xe0001u || RD(adc+4u) || RD(adc) ||
        (RD(adc+0x30u)&0xf00000u)) return false;
    c->gate=RD(r+0x3cu)&2u;
    WR(r+0x3cu,RD(r+0x3cu)|2u);
    if (!(RD(r+0x3cu)&2u) || RD(t) || RD(t+4u) || RD(t+8u) || RD(t+0xcu) ||
        RD(t+0x10u) || RD(t+0x18u) || RD(t+0x1cu) || RD(t+0x20u) || RD(t+0x28u)) {
        WR(r+0x3cu,(RD(r+0x3cu)&~2u)|c->gate);
        if ((RD(r+0x3cu)&2u)!=c->gate) blocked(s,DMA_ERR);
        return false;
    }
    c->tim_arr=RD(t+0x2cu); c->tim_cnt=RD(t+0x24u);
    c->adc_cr2=RD(adc+8u); c->dma_ccr=RD(d+8u); c->dma_ndtr=RD(d+0xcu);
    c->dma_par=RD(d+0x10u); c->dma_mar=RD(d+0x14u); c->dma_map=RD(MAP)&63u;
    c->ring_addr=mar; c->leased=true;
    WR(t+0x2cu,PERIOD-1u); WR(t+0x14u,1u); WR(t+0x10u,0u); WR(t+4u,0x20u);
    WR(MAP,RD(MAP)&~63u); WR(d+0x10u,adc+0x50u); WR(d+0x14u,mar);
    WR(d+0xcu,RING); WR(d+8u,DMA_MODE); WR(adc+8u,ADC_MODE);
    return capture_state(c,0u) && !RD(t+0x24u) && !RD(t+0x10u) &&
           RD(d+0xcu)==RING && !(RD(d)&DMA_FLAGS) && !RD(adc);

}

/* Reserve only after owning a quiescent, verified capture path. Start the
 * timer after the manifest and seal have both been programmed and verified. */
static bool capture_begin(writer_t *s)
{
    capture_t *c=&s->cap;
    uint32_t t=reg_base(TIM);
    if (!capture_state(c,0u) || (RD(DMA)&DMA_FLAGS) || RD(DMA+0xcu)!=RING ||
        RD(t+0x24u) || RD(t+0x10u) || RD(ADC)) return false;
    c->expected=4u; c->progress=0u;
    for (unsigned i=0; i<4u; ++i) {
        uint32_t pm=irq_save();
        uint32_t pending=RD(0xe000ed04u)&(1u<<26);
        c->epoch=s->a->cycles_48mhz();
        if (!pm && pending==(RD(0xe000ed04u)&(1u<<26))) {
            WR(t,1u); irq_restore(pm);
            return RD(t)==1u;
        }
        irq_restore(pm);
    }
    return false;
}

/* A coherent count/flag/clock snapshot. Sticky opposite boundary means the
 * consumer lost ownership even if CNDTR has wrapped back to the same value. */
static int observe(writer_t *s)
{
    capture_t *c=&s->cap;
    uint32_t d=reg_base(DMA), adc=reg_base(ADC);
    for (unsigned tries=0; tries<4u; ++tries) {
        uint32_t pm=irq_save();
        uint32_t pending=RD(0xe000ed04u)&(1u<<26), t0=s->a->cycles_48mhz();
        uint32_t f0=RD(d)&DMA_FLAGS,n=RD(d+0xcu),f1=RD(d)&DMA_FLAGS,as=RD(adc);
        uint32_t t1=s->a->cycles_48mhz();
        bool coherent=pending==(RD(0xe000ed04u)&(1u<<26));
        irq_restore(pm);
        /* A SysTick reload in the snapshot can straddle the resident clock
         * read. Retry without rebasing the sample epoch. */
        if (!coherent) continue;
        if (pm || ((f0|f1)&(8u|(c->expected^DMA_HALVES))) || (as&OVER) ||
            t1-t0>=PERIOD || t1-c->epoch>=WINDOW || n>RING ||
            !capture_state(c,1u)) return -1;
        if (!n || f0!=f1) continue;
        unsigned p=(RING-n-(c->expected==4u ? 0u : HALF))&(RING-1u);
        bool whole=(f1&c->expected)!=0;
        if (whole!=(p>=HALF) || p<c->progress) continue;
        uint32_t elapsed=t1-c->epoch;
        if (elapsed<p*PERIOD || elapsed>=(p+2u)*PERIOD) return -1;
        c->progress=p;
        return whole;
    }
    return -1;
}

static bool reserve(writer_t *s)
{
    page_t *p=&s->p;
    p->w[0]=RL_MANIFEST_MAGIC; p->w[1]=RL_VERSION; p->w[2]=s->base;
    p->w[3]=s->base+RL_PAYLOAD_OFFSET; p->w[4]=RL_PAYLOAD_MAX;
    p->w[5]=RL_RATE; p->w[6]=RL_CODEC; p->w[7]=~crc(UINT32_MAX,p->b,RL_MANIFEST_CRC);
    static const uint8_t seal=RL_SEAL;
    return program(s,RL_MANIFEST_OFFSET,p->b,RL_MANIFEST_SIZE) && program(s,RL_SEAL_OFFSET,&seal,1u);
}

static bool finish_record(writer_t *s,uint32_t freq,uint32_t bytes,uint32_t sum)
{
    page_t *p=&s->p;
    if (!bytes || bytes>RL_PAYLOAD_MAX || !preflight(s)) return false;
    p->w[0]=RL_METADATA_MAGIC; p->w[1]=RL_VERSION; p->w[2]=s->base;
    p->w[3]=2u*bytes; p->w[4]=bytes; p->w[5]=RL_RATE; p->w[6]=freq;
    p->w[7]=~sum; p->w[8]=~crc(UINT32_MAX,p->b,RL_METADATA_CRC);
    static const uint8_t seal=RL_SEAL;
    return program(s,RL_METADATA_OFFSET,p->b,RL_METADATA_SIZE) && program(s,RL_COMMIT_OFFSET,&seal,1u);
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

static uint32_t fm(const app_api_t *a)
{
    app_beam_channel_t ch;
    ch.modulation=255u;
    a->beam_get(&ch);
    const uint32_t f=a->rx_freq();
    return !ch.modulation && f<RL_FREQ_LIMIT ? f : 0;
}

/* Encode directly from the protected completed half. Revalidate before
 * acknowledging its flag; if the producer caught us, never commit. */
static bool record(writer_t *s,uint32_t freq,unsigned slot)
{
    const app_api_t *a=s->a;
    capture_t *c=&s->cap;
    uint16_t steps[89];
    expand_steps(steps);
    adpcm_t codec;
    adpcm_init(&codec,steps,indices);
    draw(a,RECORDING,slot);
    if (!capture_prepare(s) || fm(a)!=freq || !preflight(s) ||
        !reserve(s) || !capture_begin(s)) goto fail;
    uint32_t sum=UINT32_MAX;
    bool released=false;
    for (uint32_t off=0; off<RL_PAYLOAD_MAX; off+=PAGE) {
        int ready=0;
        for (unsigned spins=0; !ready && spins<1000000u; ++spins) ready=observe(s);
        if (ready!=1) goto fail;
        unsigned start=c->expected==4u ? 0u : HALF;
        for (unsigned i=0; i<PAGE; ++i) {
            uint16_t x=c->ring[start+2u*i], y=c->ring[start+2u*i+1u];
            if ((x|y)>4095u) goto fail;
            unsigned lo=adpcm_encode(&codec,x);
            s->p.b[i]=(uint8_t)(lo|(adpcm_encode(&codec,y)<<4));
        }
        if (observe(s)!=1) goto fail;
        WR(DMA+4u,c->expected);
        c->expected^=DMA_HALVES; c->epoch+=HALF*PERIOD; c->progress-=HALF;
        sum=crc(sum,s->p.b,PAGE);
        uint8_t key=a->get_key();
        if (key==APP_KEY_INVALID) released=true;
        if (key==APP_KEY_PTT) goto fail;
        bool stop=(released && key==APP_KEY_F) || key==APP_KEY_EXIT || off+PAGE==RL_PAYLOAD_MAX;
        if (fm(a)!=freq) goto fail;
        if (stop) {
            s->exit_after=key==APP_KEY_EXIT;
            if (observe(s)!=0) goto fail;
            bool clean=capture_stop(s,true);
            if (c->audio || c->leased) halt(s,DMA_ERR);
            if (!clean) return false;
        }
        if (!program(s,RL_PAYLOAD_OFFSET+off,s->p.b,PAGE)) goto fail;
        if (stop) {
            if (!finish_record(s,freq,off+PAGE,sum)) return false;
            draw(a,off+PAGE==RL_PAYLOAD_MAX ? FULL : SAVED,slot);
            return true;
        }
        /* No flag is acknowledged during SPI. The next observe checks that
         * the whole synchronous write completed before ring ownership laps. */
    }
fail:
    (void)capture_stop(s,false);
    if (c->audio || c->leased) halt(s,DMA_ERR);
    return false;
}

static void draw(const app_api_t *a,unsigned state,unsigned slot)
{
    static const char title[][5]={"SEL","M OK","REC","FULL","DONE","FAIL","SCAN","RST!","SPI!","CS!","DMA!"};
    char label[]={'S',(char)('0'+slot),0};
    a->display_clear(); a->print_bold(title[state],0,127,0);
    a->print_bold(label,0,127,2);
    if (state==CONFIRM) a->print_bold("SLOT M?",0,127,4);
    if (state==RECORDING) {
        a->print_bold("F/EXIT STOP",0,127,4);
        a->print_bold("128ms PAGE",0,127,6);
    }
    a->blit_page(8);
}

__attribute__((noinline))
static void worker(const app_api_t *a)
{
    writer_t s;
    s.a=a; s.cap.audio=false; s.cap.leased=false; s.exit_after=false;
    unsigned slot=4u, state=NEW;
    uint8_t prev=a->get_key();
    draw(a,state,slot);
    for (;;) {
        uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT) return;
        if (prev==APP_KEY_INVALID) {
            if (state==NEW && (key==APP_KEY_UP || key==APP_KEY_DOWN)) {
                slot=1u+((slot+(key==APP_KEY_UP ? 0u : 2u))&3u);
                draw(a,state,slot);
            } else if (key==APP_KEY_MENU) {
                if (state==NEW) { state=CONFIRM; draw(a,state,slot); }
                else {
                    draw(a,CHECK,slot);
                    s.base=(slot+1u)<<17;
                    uint32_t f=fm(a);
                    bool ok=f && preflight(&s) && blank_range(&s,s.base,s.base+RL_SLOT_SIZE) &&
                            fm(a)==f && record(&s,f,slot);
                    if (!ok) draw(a,FAILED,slot);
                    if (ok && s.exit_after) return;
                    while (a->get_key()!=APP_KEY_EXIT) a->delay_ms(40u);
                    return;
                }
            } else if (key==APP_KEY_F && state==CONFIRM) { state=NEW; draw(a,state,slot); }
        }
        prev=key; a->delay_ms(40u);
    }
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
        FIELD(audio_path),FIELD(set_af),FIELD(af_capture_open),FIELD(af_capture_close)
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
