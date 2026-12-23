/* Native, time-stepped writer fixture. No hardware accesses. Compile with
 * tests/host_sdk.py's host header and src/adpcm.c. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#define HOST_TEST
#define RECORDER_LONG_PRIVATE
#include "../src/recorder_long.c"

#define FLASH_SIZE 0x102000u
#define BASE 0xa0000u
#define FREQ 14550000u
#define VIRTUAL_RING 0x20002800u

static uint8_t flash[FLASH_SIZE];
static uint32_t rcc[32], gpio[32], dma[40], spi[8], adc[32], dac[12], tim[16];
static uint32_t map, irq, irq_pending, pm, systick_load, systick_ctrl;
static uint64_t now, first_tick, next_tick, busy_until, cs_high, cs_low;
static unsigned generated, programs, payload_writes, reads, op, tx, address, value, received;
static unsigned stop_pages, key_index, ui_state, fault, cs_delay;
static bool selected, wel, opened, running_audio, halted;
static volatile uint16_t *ring;
static jmp_buf bail;

enum { NONE, RING_GAP, ADC_GAP, DMA_GAP, CLOCK_STALL, BAD_STATE, STOP_FAIL, BAD_VERIFY, EXIT_STOP };

static unsigned pcm(unsigned i) { return (i*37u+(i>>3)*53u+1000u)&4095u; }

static void advance(uint64_t delta)
{
    now+=delta;
    if (!(tim[0]&1u)) return;
    while (next_tick<=now) {
        assert(adc[2]==ADC_MODE);
        if (fault!=CLOCK_STALL || !payload_writes) {
            assert(ring && dma[2]==DMA_MODE && dma[3]>0 && dma[3]<=RING);
            ring[RING-dma[3]]=(uint16_t)pcm(generated++);
            if (--dma[3]==HALF) dma[0]|=5u;
            if (!dma[3]) { dma[0]|=3u; dma[3]=RING; }
        }
        next_tick+=PERIOD;
    }
    tim[9]=(uint32_t)((now-(next_tick-PERIOD))%PERIOD);
}

static uint32_t clock_mock(void)
{
    assert(pm==1u); /* every writer clock observation is masked */
    advance(192u);
    return (uint32_t)now;
}

uint32_t long_host_irq_save(void) { uint32_t p=pm; pm=1u; return p; }
void long_host_irq_restore(uint32_t p) { assert(pm==1u); pm=p; }
void long_host_blocked(void) { halted=true; longjmp(bail,1); }
uint32_t long_host_dma_address(volatile uint16_t *p) { ring=p; return VIRTUAL_RING; }

static bool locate(uint32_t a,uint32_t base,size_t size) { return a>=base && a-base<size; }
uint32_t long_host_read32(uint32_t a)
{
    if (a==MAP) return map;
    if (a==IRQ) return irq;
    if (a==IRQ+0x100u) return irq_pending;
    if (a==0xe000ed04u) return 0;
    if (a==0xe000e010u) return systick_ctrl;
    if (a==0xe000e014u) return systick_load;
    if (a==GPIO+0x10u && cs_delay) { if (!--cs_delay) gpio[4]=gpio[5]; }
    if (a==SPI+12u) { unsigned x=received; received=0x100u; return x; }
    if (a==SPI+8u) return 3u-(received==0x100u); /* TXE, RXNE when byte present */
#define REG(base, arr) if (locate(a,base,sizeof arr)) return arr[(a-base)/4u]
    REG(RCC,rcc); REG(GPIO,gpio); REG(DMA,dma); REG(SPI,spi); REG(ADC,adc); REG(DAC,dac); REG(TIM,tim);
#undef REG
    assert(!"unexpected MMIO read"); return 0;
}

static void close_frame(void)
{
    assert(selected && pm && tx && now-cs_low<FRAME_LIMIT);
    if (op==WREN) { assert(tx==1 && !wel && now>=busy_until); wel=true; }
    if (op==PP) {
        assert(wel && now>=busy_until && address>=BASE+RL_MANIFEST_OFFSET && address<BASE+RL_SLOT_SIZE);
        assert(!(address&(PAGE-1u)) && tx-4u==program_size(address-BASE));
        wel=false; busy_until=now+144000u; ++programs;
        if (address>=BASE+RL_PAYLOAD_OFFSET) {
            assert(address==BASE+RL_PAYLOAD_OFFSET+payload_writes*PAGE);
            ++payload_writes;
            if (fault==RING_GAP) dma[0]|=7u;
            if (fault==ADC_GAP) adc[0]|=OVER;
            if (fault==DMA_GAP) dma[0]|=9u;
            if (fault==BAD_STATE) dma[5]^=2u;
            if (fault==BAD_VERIFY) flash[address]^=1u;
        }
    }
    selected=false; cs_high=now;
}

void long_host_write32(uint32_t a,uint32_t v)
{
    if (a==GPIO+0x28u || a==GPIO+0x18u) {
        assert(v==CS && pm==1u);
        if (a==GPIO+0x28u) {
            assert(!selected && now-cs_high>=48u);
            selected=true; tx=op=address=0; cs_low=now; gpio[5]&=~CS;
        } else { close_frame(); gpio[5]|=CS; }
        cs_delay=3; return; /* exercise bounded CS input settling */
    }
    if (a==DMA+4u) {
        assert(v==DMA_FLAGS || v==2u || v==4u);
        dma[0]&=~v; if (!(dma[0]&14u)) dma[0]=0; else dma[0]|=1u;
        return;
    }
    if (a==TIM+0x14u) { assert(v==1u && !tim[0] && !tim[1]); tim[9]=0; return; }
    if (a==TIM) {
        if (v==1u) { first_tick=next_tick=now+PERIOD; }
        else if (fault==STOP_FAIL) return;
    }
    if (a==ADC+4u && v==ADSTP) { adc[1]=0; return; }
    if (a==MAP) { map=v; return; }
    assert(!locate(a,SPI,sizeof spi));
#define WRREG(base, arr) if (locate(a,base,sizeof arr)) { arr[(a-base)/4u]=v; return; }
    WRREG(RCC,rcc); WRREG(GPIO,gpio); WRREG(DMA,dma); WRREG(ADC,adc); WRREG(DAC,dac); WRREG(TIM,tim);
#undef WRREG
    assert(!"unexpected MMIO write");
}

void long_host_write8(uint32_t a,uint8_t v)
{
    assert(a==SPI+12u && selected && pm && !cs_delay && !(gpio[4]&CS));
    advance(32u); value=0xffu;
    if (!tx) { op=v; assert(v==WREN || v==PP || v==READ || v==SR1 || v==SR2 || v==CONFIG || v==JEDEC); }
    else if (op==JEDEC) { static const uint8_t id[]={0x85,0x20,0x15}; assert(tx<=3); value=id[tx-1]; }
    else if (op==SR1) { value=(now<busy_until ? 1u : 0u)|(wel ? 2u : 0u); }
    else if (op==SR2 || op==CONFIG) value=0;
    else if (op==PP || op==READ) {
        if (tx<=3u) address=(address<<8)|v;
        else {
            assert(address+tx-4u<FLASH_SIZE && tx-4u<PAGE);
            uint8_t *b=&flash[address+tx-4u];
            if (op==READ) { assert(!wel && now>=busy_until); value=*b; if (tx==4u) ++reads; }
            else { assert(wel && *b==0xffu); *b&=v; }
        }
    }
    ++tx; received=value;
}

static void delay(uint32_t ms) { advance((uint64_t)ms*48000u); }
static void display(void) {}
static void print(const char *s,uint8_t start,uint8_t end,uint8_t line)
{
    (void)start; (void)end;
    if (line) return;
    if (!strcmp(s,"SEL")) ui_state=NEW;
    else if (!strcmp(s,"M OK")) ui_state=CONFIRM;
    else if (!strcmp(s,"REC")) ui_state=RECORDING;
    else if (!strcmp(s,"FULL")) ui_state=FULL;
    else if (!strcmp(s,"DONE")) ui_state=SAVED;
    else if (!strcmp(s,"FAIL")) ui_state=FAILED;
}
static void blit(uint8_t p) { assert(p==8); }
static uint8_t key(void)
{
    static const uint8_t keys[]={APP_KEY_INVALID,APP_KEY_MENU,APP_KEY_INVALID,APP_KEY_MENU};
    if (key_index<sizeof keys) return keys[key_index++];
    if (ui_state==RECORDING) {
        advance(480000u); /* modeled CPU/key/codec service allowance, 10 ms */
        if (stop_pages && generated>=stop_pages*HALF) return fault==EXIT_STOP ? APP_KEY_EXIT : APP_KEY_F;
        return APP_KEY_INVALID;
    }
    return APP_KEY_EXIT;
}
static void beam(app_beam_channel_t *c) { c->modulation=0; }
static uint32_t freq(void) { return FREQ; }
static uint32_t stack(void) { return 8192u; }
static void path(bool on) { running_audio=on; }
static void af(uint8_t mode) { assert(mode==APP_AF_FM || mode==APP_AF_MUTE); }
static void open_audio(void)
{
    assert(!opened); opened=true;
    gpio[0]|=PA4; adc[14]=4u; adc[5]|=5u<<12; dac[0]=0x3fu; dac[2]=dac[11]=2048u;
}
static void close_audio(void)
{
    assert(opened && !running_audio && !tim[0] && !dma[2]); opened=false;
    gpio[0]&=~PA4; adc[14]=8u; adc[5]=5u<<24; dac[0]=dac[2]=dac[11]=0u;
}
static const app_api_t api={
    .abi_major=APP_ABI_MAJOR,.api_level=3u,.api_size=sizeof(app_api_t),
    .sys_edition="Fusion",.sys_version="F4HWN v7.0.0",.sys_build_commit="f6f34cbc",
    .get_key=key,.delay_ms=delay,.display_clear=display,.print_bold=print,.blit_page=blit,
    .sys_stack_free_now=stack,.cycles_48mhz=clock_mock,.beam_get=beam,.rx_freq=freq,
    .audio_path=path,.set_af=af,.af_capture_open=open_audio,.af_capture_close=close_audio,
};

static void marker_init(unsigned addr,unsigned gen,unsigned slot,unsigned previous)
{
    page_t p; memset(&p,255,sizeof p);
    p.w[0]=0x33504d46u; p.w[1]=gen; p.w[2]=0x1d800u; p.w[3]=0x12345678u;
    p.b[16]=slot; p.b[17]=slot^255u; p.b[18]=previous; p.b[19]=previous^255u;
    p.w[5]=~crc(UINT32_MAX,p.b,20u); memcpy(flash+addr,p.b,PAGE);
}

static void reset(unsigned f,unsigned stop)
{
    memset(flash,255,sizeof flash); memset(rcc,0,sizeof rcc); memset(gpio,0,sizeof gpio);
    memset(dma,0,sizeof dma); memset(spi,0,sizeof spi); memset(adc,0,sizeof adc);
    memset(dac,0,sizeof dac); memset(tim,0,sizeof tim);
    marker_init(A,0,0,0);
    rcc[0]=0x03200400u; rcc[1]=0x8000u; rcc[2]=0x12u; rcc[3]=2u;
    rcc[13]=1u; rcc[14]=1u; rcc[15]=1u<<14; rcc[16]=0x201u;
    gpio[0]=0x6au; gpio[4]=gpio[5]=CS; gpio[8]=0x998u; spi[0]=0x347u;
    adc[2]=0xe0001u; adc[5]=5u<<24; adc[14]=8u;
    dma[3]=99u; dma[4]=0xabcdefu; dma[5]=0x123456u; map=0x11u;
    tim[9]=18u; tim[11]=65000u;
    systick_ctrl=7u; systick_load=479999u; irq=irq_pending=pm=0;
    now=UINT32_MAX-480000000u; /* wrap inside the full capture */ cs_high=now-48u; busy_until=0;
    generated=programs=payload_writes=reads=key_index=cs_delay=0;
    selected=wel=opened=running_audio=halted=false; received=0x100u;
    ring=NULL; fault=f; stop_pages=stop; ui_state=NEW;
}

static void run(void) { if (!setjmp(bail)) app_main(&api); }

static void erased_at(unsigned a,unsigned n) { for (unsigned i=0; i<n; ++i) assert(flash[a+i]==255u); }
static uint32_t word(unsigned a) { uint32_t r; memcpy(&r,flash+a,4); return r; }

static void verify(unsigned pages)
{
    assert(ui_state==(pages==480 ? FULL : SAVED) && !halted && !opened && !running_audio && !selected && !wel && !pm);
    assert(programs==pages+4u && payload_writes==pages);
    assert(generated>=pages*HALF && generated<(pages+1u)*HALF);
    assert(next_tick-first_tick==(uint64_t)generated*PERIOD);
    assert(tim[0]==0 && tim[1]==0 && tim[9]==18u && tim[11]==65000u && !tim[4]);
    assert(!dma[0] && !dma[2] && dma[3]==99u && dma[4]==0xabcdefu && dma[5]==0x123456u && map==0x11u);
    assert(rcc[15]==(1u<<14) && gpio[0]==0x6au && adc[2]==0xe0001u && adc[14]==8u && adc[5]==5u<<24);
    erased_at(BASE,RL_MANIFEST_OFFSET);
    unsigned a=BASE+RL_MANIFEST_OFFSET;
    assert(word(a)==RL_MANIFEST_MAGIC && word(a+4)==2u && word(a+8)==BASE && word(a+12)==BASE+RL_PAYLOAD_OFFSET);
    assert(word(a+16)==RL_PAYLOAD_MAX && word(a+20)==4000u && word(a+24)==1u);
    assert(word(a+28)==~crc(UINT32_MAX,flash+a,28)); erased_at(a+32,PAGE-32);
    assert(flash[BASE+RL_SEAL_OFFSET]==RL_SEAL && flash[BASE+RL_COMMIT_OFFSET]==RL_SEAL);
    erased_at(BASE+RL_SEAL_OFFSET+1,PAGE-1); erased_at(BASE+RL_COMMIT_OFFSET+1,PAGE-1);
    a=BASE+RL_METADATA_OFFSET;
    assert(word(a)==RL_METADATA_MAGIC && word(a+4)==2u && word(a+8)==BASE && word(a+12)==pages*HALF);
    assert(word(a+16)==pages*PAGE && word(a+20)==4000u && word(a+24)==FREQ);
    assert(word(a+28)==~crc(UINT32_MAX,flash+BASE+RL_PAYLOAD_OFFSET,pages*PAGE));
    assert(word(a+32)==~crc(UINT32_MAX,flash+a,32)); erased_at(a+36,PAGE-36);
    erased_at(BASE+RL_COMMIT_OFFSET+PAGE,RL_PAYLOAD_OFFSET-RL_COMMIT_OFFSET-PAGE);
    erased_at(BASE+RL_PAYLOAD_OFFSET+pages*PAGE,RL_PAYLOAD_MAX-pages*PAGE);
    /* Independent reference starts one IMA state for the entire contiguous
     * virtual sequence, including every page boundary. */
    uint16_t steps[89]; expand_steps(steps); adpcm_t codec; adpcm_init(&codec,steps,indices);
    for (unsigned i=0; i<pages*PAGE; ++i) {
        uint8_t lo=adpcm_encode(&codec,(uint16_t)pcm(2u*i));
        assert(flash[BASE+RL_PAYLOAD_OFFSET+i]==(lo|adpcm_encode(&codec,(uint16_t)pcm(2u*i+1u))<<4));
    }
}

int main(void)
{
    reset(NONE,0); run(); verify(480); printf("full slot: %u payload pages, %u generated samples\n",payload_writes,generated);
    reset(NONE,2); run(); verify(2);
    reset(EXIT_STOP,3); run(); verify(3);
    for (unsigned f=RING_GAP; f<=BAD_VERIFY; ++f) {
        reset(f,2); run(); erased_at(BASE+RL_COMMIT_OFFSET,PAGE); assert(ui_state!=SAVED && ui_state!=FULL);
        if (f==STOP_FAIL) assert(halted); else assert(!opened && !selected);
    }
    reset(NONE,0); flash[BASE+0x100]=0; run(); assert(!programs && !opened && ui_state==FAILED);
    reset(NONE,0); marker_init(A,8,0,4); marker_init(B,7,4,0); run(); assert(!programs && !opened && ui_state==FAILED);
    reset(NONE,0); flash[B+PAGE]=0; run(); assert(!programs && !opened && ui_state==FAILED);
    reset(NONE,0); rcc[2]=0; run(); erased_at(BASE+RL_COMMIT_OFFSET,PAGE); assert(!programs && ui_state==FAILED && !opened);
    puts("long recorder virtual full/stop/gaps/guard tests passed");
    return 0;
}
