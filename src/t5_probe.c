/* SPI2 probe, pinned Fusion v7.0.0 / PY32F071. Read-only unless the
 * explicitly gated T5_WRITE_ENABLED writer is compiled in. No build permits
 * erase, status write, reset or bus reconfiguration. */
#include "t5_probe.h"
#include "t5_record.h"
#ifdef T5_WRITE_ENABLED
#include "t5_program.h"
#endif

#define SPI 0x40003800u
#define GPIO 0x50000000u
#define RCC 0x40021000u
#define DMA 0x40020000u
#define CS 8u
#define SR (SPI+8u)
#define DR (SPI+12u)
#define SR_IDLE 0x1efbu
#define SR_ERRORS 0x78u
#define FRAME_CYCLES 48000u /* 1 ms at 48 MHz, below one SysTick. */

#ifdef HOST_TEST
uint32_t probe_read32(uint32_t addr);
void probe_write32(uint32_t addr, uint32_t value);
void probe_write8(uint32_t addr, uint8_t value);
uint32_t probe_irq_save(void);
void probe_irq_restore(uint32_t pm);
#define RD(addr) probe_read32(addr)
#define WR(addr,v) probe_write32(addr,v)
#define W8(addr,v) probe_write8(addr,v)
#define irq_save probe_irq_save
#define irq_restore probe_irq_restore
#else
#define RD(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define WR(addr,v) (*(volatile uint32_t *)(uintptr_t)(addr) = (v))
#define W8(addr,v) (*(volatile uint8_t *)(uintptr_t)(addr) = (v))
static uint32_t irq_save(void)
{
    uint32_t pm;
    __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    return pm;
}
static void irq_restore(uint32_t pm)
{
    __asm volatile("msr primask, %0" :: "r"(pm) : "memory");
}
#endif

/* Guard the inherited bus, including the DMA channels which may still have
 * EN set after a completed resident read. Do not clear flags to pass this. */
#ifdef T5_WRITE_ENABLED
/* Keep each MMIO base in a register on Thumb rather than a literal for
 * each individual address. No hardware access is added by this barrier. */
static inline uint32_t register_base(uint32_t base)
{
#ifndef HOST_TEST
    __asm volatile("" : "+r"(base));
#endif
    return base;
}
static bool guard(void)
{
    uint32_t b=register_base(RCC);
    if (!(RD(b+0x34u)&RD(b+0x38u)&1u) ||
        !(RD(b+0x3cu)&(1u<<14))) return true;
    b=register_base(GPIO);
    if ((RD(b)&0xffu)!=0x6au || (RD(b+4u)&15u) ||
        (RD(b+0x20u)&0xfffu)!=0x998u ||
        !(RD(b+0x10u)&RD(b+0x14u)&CS)) return true;
    b=register_base(SPI);
    if ((RD(b)&0xffffu)!=0x0347u || (RD(b+4u)&0xf7u) ||
        (RD(b+0x1cu)&0x0c00u) || (RD(b+8u)&SR_IDLE)!=2u) return true;
    b=register_base(DMA);
    const uint32_t c4=RD(b+0x44u), c5=RD(b+0x58u);
    if (((c4|c5)&0x402eu) || ((c4&1u)&&RD(b+0x48u)) ||
        ((c5&1u)&&RD(b+0x5cu)) || (RD(b)&0x88000u)) return true;
    return (RD(0xe000e200u)&(1u<<11)) != 0;
}
#else
static uint8_t guard(void)
{
    if (!(RD(RCC+0x34u)&1u) || !(RD(RCC+0x38u)&1u) ||
        !(RD(RCC+0x3cu)&(1u<<14))) return 1;
    if ((RD(GPIO)&0xffu)!=0x6au || (RD(GPIO+4u)&15u) ||
        (RD(GPIO+0x20u)&0xfffu)!=0x998u ||
        !(RD(GPIO+0x10u)&CS) || !(RD(GPIO+0x14u)&CS)) return 2;
    if ((RD(SPI)&0xffffu)!=0x0347u || (RD(SPI+4u)&0xf7u) ||
        (RD(SPI+0x1cu)&0x0c00u)) return 3;
    if ((RD(SR)&SR_IDLE)!=2u) return 4;
    const uint32_t c4=RD(DMA+0x44u), c5=RD(DMA+0x58u);
    if (((c4|c5)&0x402eu) || ((c4&1u)&&RD(DMA+0x48u)) ||
        ((c5&1u)&&RD(DMA+0x5cu)) || (RD(DMA)&0x88000u) ||
        (RD(0xe000e200u)&(1u<<11))) return 5;
    return 0;
}
#endif

#ifdef T5_WRITE_ENABLED
/* Stock BR=0 (/2 APB clock), 24 MHz SPI at 48 MHz APB. A byte
 * needs 16 core clock periods. No cycle callback for successful edges;
 * every edge is separately iteration-bounded and the fixed-size frame
 * checks the overall cycle deadline every eight bytes. Even a stopped
 * cycle clock cannot prolong CS-low indefinitely. */
static bool wait_sr(uint32_t mask, uint32_t value)
{
    for (unsigned i=0; i<24u; ++i) {
        const uint32_t sr=RD(SR);
        if (sr&SR_ERRORS) return false;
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
#else
static bool wait_sr(const app_api_t *a, uint32_t start, uint32_t mask, uint32_t value)
{
    for (unsigned tries=0; tries<2048u; ++tries) {
        const uint32_t sr=RD(SR);
        if ((sr&SR_ERRORS) || (uint32_t)(a->cycles_48mhz()-start)>=FRAME_CYCLES)
            return false;
        if ((sr&mask)==value) return true;
    }
    return false;
}

static bool xfer(const app_api_t *a, uint32_t start, uint8_t tx, uint8_t *rx)
{
    if (!wait_sr(a,start,2u,2u)) return false;
    W8(DR,tx);
    if (!wait_sr(a,start,1u,1u)) return false;
    *rx=(uint8_t)RD(DR); /* Stock LL_SPI_ReceiveData8 uses a word read. */
    return true;
}
#endif

#ifdef T5_WRITE_ENABLED
/* Independent wire bounds for PP; no other caller or address can request a
 * mutation. The three ranges deliberately occupy distinct physical pages. */
_Static_assert(T5_BLOCK_SIZE == 256u && T5_PAYLOAD_SIZE == 2048u &&
               T5_PAYLOAD_ADDR == 0x081100u && T5_META_ADDR == 0x081000u &&
               T5_META_SIZE == 64u && T5_COMMIT_ADDR == 0x081900u &&
               T5_COMMIT_VALUE == 0xa5u, "T5 approved wire geometry changed");
static unsigned program_size(uint32_t addr)
{
    if (addr == T5_META_ADDR) return T5_META_SIZE;
    if (addr == T5_COMMIT_ADDR) return 1u;
    if (addr >= T5_PAYLOAD_ADDR && addr < T5_PAYLOAD_ADDR+T5_PAYLOAD_SIZE &&
        !(addr&255u)) return T5_BLOCK_SIZE;
    return 0u;
}
#endif

#ifdef T5_WRITE_ENABLED
/* Fixed read and program frames. Status/JEDEC data are packed big-endian in
 * the nonnegative return. A negative probe_result_t reports a frame failure. */
static int wire(const app_api_t *a, uint8_t op, uint32_t addr,
                const uint8_t *data, unsigned len)
{
    if (op==0x03u) {
        if (!len || len>T5_BLOCK_SIZE ||
            !((addr-T5_SLOT_BASE<=T5_SLOT_SIZE-len) ||
              (addr-T5_MARKER_A<=2u*T5_SECTOR_SIZE-len))) return -PROBE_GUARD;
    } else if (op==0x02u) {
        if (!data || !len || len!=program_size(addr) ||
            (addr==T5_COMMIT_ADDR && *data!=T5_COMMIT_VALUE)) return -PROBE_GUARD;
    } else {
        if (addr || data) return -PROBE_GUARD;
        if (op==0x06u || op==0x04u) {
            if (len) return -PROBE_GUARD;
        } else if (op==0x9fu) {
            if (len!=3u) return -PROBE_GUARD;
        } else if (op==0x05u || op==0x35u || op==0x15u) {
            if (len!=1u) return -PROBE_GUARD;
        } else return -PROBE_GUARD;
    }
    const uint32_t gap=a->cycles_48mhz();
    unsigned spins=0;
    while ((uint32_t)(a->cycles_48mhz()-gap)<48u)
        if (++spins>=2048u) return -PROBE_GUARD;
    const uint32_t pm=irq_save();
    if (pm || guard()) { irq_restore(pm); return -PROBE_GUARD; }
    const uint32_t start=a->cycles_48mhz();
    WR(GPIO+0x28u,CS);
    int result=0;
    bool ok=xfer(op)>=0, match=true;
    if (op==0x03u || op==0x02u)
        for (int shift=16; shift>=0 && ok; shift-=8)
            ok=xfer((uint8_t)(addr>>shift))>=0;
    for (unsigned i=0; i<len && ok; ++i) {
        if (!(i&7u) && (uint32_t)(a->cycles_48mhz()-start)>=FRAME_CYCLES) {
            ok=false;
            break;
        }
        const int rx=xfer(op==0x02u ? data[i] : 0xffu);
        if (rx<0) { ok=false; break; }
        if (op==0x03u) {
            if (rx!=(data ? data[i] : 0xff)) match=false;
        } else if (op!=0x02u) result=(result<<8)|rx;
    }
    if ((uint32_t)(a->cycles_48mhz()-start)>=FRAME_CYCLES) ok=false;
    const bool idle=wait_sr(SR_IDLE,2u);
    WR(GPIO+0x18u,CS);
    irq_restore(pm);
    if (!idle) return -PROBE_BLOCKED;
    if (!ok) return -PROBE_GUARD;
    return match ? result : -PROBE_MISMATCH;
}
#else
/* Commands return data only in stock builds. Read frames may contain 0x03
 * and its 24-bit address or one of the fixed status/identification opcodes.
 * Remaining read MOSI bytes are dummy FF. A fault after asserting CS must not
 * be handed back to the resident SPI user unless the bus has returned to idle. */
static probe_result_t frame(const app_api_t *a, uint8_t opcode, uint32_t addr,
                            uint8_t *out, const uint8_t *expected, unsigned len)
{
    if (opcode!=0x03 && opcode!=0x05 && opcode!=0x9f && opcode!=0x35 && opcode!=0x15)
        return PROBE_GUARD;
    if ((opcode==0x03 && (!len || len>256u || !expected)) ||
        (opcode==0x9f && (len!=3u || !out)) ||
        (opcode!=0x03 && opcode!=0x9f && (len!=1u || !out))) return PROBE_GUARD;
    /* CS-high gap >=1 us, bounded even if the clock fails. */
    const uint32_t gap=a->cycles_48mhz();
    unsigned spins=0;
    while ((uint32_t)(a->cycles_48mhz()-gap)<48u)
        if (++spins>=2048u) return PROBE_GUARD;
    const uint32_t pm=irq_save();
    if (pm || guard()) { irq_restore(pm); return PROBE_GUARD; }
    const uint32_t start=a->cycles_48mhz();
    WR(GPIO+0x28u,CS);
    uint8_t v;
    bool ok=xfer(a,start,opcode,&v), match=true;
    if (opcode==0x03 && ok)
        for (int shift=16; shift>=0 && ok; shift-=8)
            ok=xfer(a,start,(uint8_t)(addr>>shift),&v);
    for (unsigned i=0; i<len && ok; ++i) {
        ok=xfer(a,start,0xffu,&v);
        if (ok) {
            if (out) out[i]=v;
            if (expected && v!=expected[i]) match=false;
        }
    }
    /* Try a bounded final idle check even after a timed-out data exchange.
     * Never leave CS asserted. A non-idle return is a distinct fatal result. */
    const bool idle=wait_sr(a,a->cycles_48mhz(),SR_IDLE,2u);
    WR(GPIO+0x18u,CS);
    irq_restore(pm);
    if (!idle) return PROBE_BLOCKED;
    if (!ok) return PROBE_GUARD;
    return match ? PROBE_OK : PROBE_MISMATCH;
}

#endif

#ifdef T5_WRITE_ENABLED
probe_result_t t5_probe_info(const app_api_t *a, probe_info_t *info)
{
    info->known=false;
    info->guard=guard();
    for (unsigned i=0; i<3u; ++i) info->id[i]=info->sr[i]=0xffu;
    if (info->guard) return PROBE_GUARD;
    int v=wire(a,0x05u,0,0,1);
    if (v<0) return (probe_result_t)-v;
    info->sr[0]=(uint8_t)v;
    if (v&3u) return PROBE_BLOCKED;
    v=wire(a,0x9fu,0,0,3);
    if (v<0) return (probe_result_t)-v;
    info->id[0]=(uint8_t)(v>>16);
    info->id[1]=(uint8_t)(v>>8);
    info->id[2]=(uint8_t)v;
    if (v!=0x852015) return PROBE_UNKNOWN;
    info->known=true;
    v=wire(a,0x35u,0,0,1);
    if (v<0) return (probe_result_t)-v;
    info->sr[1]=(uint8_t)v;
    if (v&0x80u) return PROBE_BLOCKED;
    v=wire(a,0x15u,0,0,1);
    if (v<0) return (probe_result_t)-v;
    info->sr[2]=(uint8_t)v;
    return (info->sr[0] | info->sr[1] | info->sr[2]) ? PROBE_GUARD : PROBE_OK;
}
#else
probe_result_t t5_probe_info(const app_api_t *a, probe_info_t *info)
{
    info->known=false;
    info->guard=guard();
    for (unsigned i=0; i<3u; ++i) info->id[i]=info->sr[i]=0xffu;
    if (info->guard) return PROBE_GUARD;
    probe_result_t r=frame(a,0x05u,0,info->sr,0,1);
    if (r!=PROBE_OK) return r;
    /* Unexpected WIP/WEL: no more resident flash activity on this path. */
    if (info->sr[0]&3u) return PROBE_BLOCKED;
    r=frame(a,0x9fu,0,info->id,0,3);
    if (r!=PROBE_OK) return r;
    info->known=info->id[0]==0x85u && info->id[2]==0x15u &&
                (info->id[1]==0x20u || info->id[1]==0x65u);
    if (!info->known) return PROBE_UNKNOWN;
    r=frame(a,0x35u,0,info->sr+1,0,1);
    if (r==PROBE_OK) r=frame(a,0x15u,0,info->sr+2,0,1);
    return r;
}

#endif

probe_result_t t5_probe_compare(const app_api_t *a, uint32_t addr,
                                const uint8_t *expected, unsigned len)
{
#ifdef T5_WRITE_ENABLED
    if (!expected) return PROBE_GUARD;
    return (probe_result_t)-wire(a,0x03u,addr,expected,len);
#else
    /* Only fixed Slot3 or marker ranges. No arithmetic overflow allowed. */
    if (!len || len>256u || !expected ||
        !((addr>=T5_SLOT_BASE && addr<T5_SLOT_BASE+T5_SLOT_SIZE &&
           len<=T5_SLOT_BASE+T5_SLOT_SIZE-addr) ||
          (addr>=T5_MARKER_A && addr<T5_MARKER_B+T5_SECTOR_SIZE &&
           len<=T5_MARKER_B+T5_SECTOR_SIZE-addr))) return PROBE_GUARD;
    /* Small frames leave ample margin for the cycle-clock callback and keep
     * interrupts masked for less than one scheduler tick. */
    while (len) {
        const unsigned n = len > 32u ? 32u : len;
        const probe_result_t r = frame(a,0x03u,addr,0,expected,n);
        if (r != PROBE_OK) return r;
        addr += n;
        expected += n;
        len -= n;
    }
    return PROBE_OK;
#endif
}

#ifdef T5_WRITE_ENABLED
/* Verified status is required before each WREN. With this specific HB part,
 * WIP/WEL and SUS must all be clear. For the observed radio require the full
 * SR1/SR2/CR values to be zero, rather than merely checking protection bits. */
static int status2(const app_api_t *a)
{
    const int sr=wire(a,0x35u,0,0,1);
    if (sr<0) return sr;
    if (sr&0x80u) return -PROBE_BLOCKED;
    return sr ? -PROBE_GUARD : 0;
}

static int require_idle(const app_api_t *a)
{
    const int sr=wire(a,0x05u,0,0,1);
    if (sr<0) return sr;
    if (sr&3u) return -PROBE_BLOCKED;
    const int r=status2(a);
    if (r) return r;
    return sr ? -PROBE_GUARD : 0;
}

/* A PP can finish before our first RDSR. The HB V1.6 maximum tPP is 2.4
 * ms; 5 ms is a conservative finite polling deadline. Poll with IRQs
 * restored between frames. A stopped cycle clock cannot defeat the cap. */
static int wait_flash(const app_api_t *a)
{
    const uint32_t start=a->cycles_48mhz();
    for (unsigned i=0; i<1024u && (uint32_t)(a->cycles_48mhz()-start)<240000u; ++i) {
        const int sr=wire(a,0x05u,0,0,1);
        if (sr<0 || !(sr&1u)) return sr;
    }
    return -PROBE_BLOCKED;
}

/* Once WREN may have reached the wire, no safe return without WIP=0,
 * WEL=0, no SUS and a peripheral which has returned idle. WRDI is the
 * only possible cleanup mutation and only when verified WIP=0, WEL=1.
 * A partially delivered PP may have programmed a prefix; never retry. */
static int finish_program(const app_api_t *a, int prior)
{
    if (prior==-PROBE_BLOCKED) return prior;
    const int sr=wait_flash(a);
    if (sr<0 || status2(a)) return -PROBE_BLOCKED;
    if (sr&2u) {
        if (wire(a,0x04u,0,0,0) || require_idle(a)) return -PROBE_BLOCKED;
        return -PROBE_GUARD;
    }
    return sr ? -PROBE_GUARD : prior;
}

static probe_result_t program_page(const app_api_t *a, uint32_t addr,
                                   const uint8_t *data, unsigned n)
{
    int r=require_idle(a);
    if (!r) r=wire(a,0x03u,addr,0,T5_BLOCK_SIZE);
    if (r) return (probe_result_t)-r;

    r=wire(a,0x06u,0,0,0);
    if (!r) {
        r=wire(a,0x05u,0,0,1);
        if (r==2) r=wire(a,0x02u,addr,data,n);
        else if (r>=0) r=-PROBE_GUARD;
    }
    r=finish_program(a,r);
    if (!r) r=wire(a,0x03u,addr,data,n);
    if (!r && n<T5_BLOCK_SIZE) r=wire(a,0x03u,addr+n,0,T5_BLOCK_SIZE-n);
    return (probe_result_t)-r;
}

probe_result_t t5_program_check(const app_api_t *a)
{
    int r=wire(a,0x05u,0,0,1);
    if (r<0) return (probe_result_t)-r;
    if (r&3u) return PROBE_BLOCKED;
    const int sr1=r;
    r=wire(a,0x9fu,0,0,3);
    if (r<0) return (probe_result_t)-r;
    if (r!=0x852015) return PROBE_UNKNOWN;
    r=wire(a,0x35u,0,0,1);
    if (r<0) return (probe_result_t)-r;
    if (r&0x80u) return PROBE_BLOCKED;
    const int sr2=r;
    r=wire(a,0x15u,0,0,1);
    if (r<0) return (probe_result_t)-r;
    return (sr1|sr2|r) ? PROBE_GUARD : PROBE_OK;
}

probe_result_t t5_program_clip(const app_api_t *a, const uint8_t *clip,
                               const uint8_t *meta)
{
    if (!a || a->abi_major!=APP_ABI_MAJOR || a->api_level<3u ||
        a->api_size<offsetof(app_api_t,cycles_48mhz)+sizeof a->cycles_48mhz ||
        !a->cycles_48mhz || !clip || !meta) return PROBE_GUARD;
    probe_result_t r=t5_program_check(a);
    if (r!=PROBE_OK) return r;
    for (unsigned i=0; i<T5_PAYLOAD_SIZE && r==PROBE_OK; i+=T5_BLOCK_SIZE)
        r=program_page(a,T5_PAYLOAD_ADDR+i,clip+i,T5_BLOCK_SIZE);
    if (r==PROBE_OK) r=program_page(a,T5_META_ADDR,meta,T5_META_SIZE);
    const uint8_t commit=T5_COMMIT_VALUE;
    if (r==PROBE_OK) r=program_page(a,T5_COMMIT_ADDR,&commit,1);
    return r;
}
#endif
