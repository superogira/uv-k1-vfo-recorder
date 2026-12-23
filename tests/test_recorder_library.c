/* Native playback test; flash and peripheral state exist only in RAM. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "recorder_store.h"
#include "recorder_library.c"

static uint8_t flash[0x102000], saved[sizeof flash];
static uint32_t regs[11], original[11], tick, last_sample;
static const uint32_t addresses[] = {IOPENR, AHBENR, APBENR1, APBENR2, DMA_CCR1, DMA_CCR3, TIM6_CR1, ADC_CR2, GPIO_MODER, DAC_CR, DAC_DHR};
static uint16_t played[32000], expected[32000];
static unsigned heard, wanted, reads, starts, stops, polls, stack, gains[4], failures, frames, valid_seen, pause_seen, divs;
static unsigned freq_count, freq_seen[64], key_index, key_count, fault_after;
static const uint8_t *keys;
static bool speaker, playing, frozen;
#ifdef LIBRARY_FULL_DRAFT
static uint32_t read_fault_addr, segment_start[8], segment_last[8];
static unsigned read_fault_pass, read_fault_seen, payload_visits, read_fault_kind;
#endif
static unsigned restored(void) { return !memcmp(regs, original, sizeof regs); }
static unsigned which(uint32_t a) { for(unsigned i=0;i<11;i++) if(addresses[i]==a) return i; assert(0); return 0; }
uint32_t host_read_reg(uint32_t a) { return regs[which(a)]; }
void host_write_reg(uint32_t a,uint32_t v) {
    unsigned i=which(a); assert(i==2||i==8||i==9||i==10);
    if(i==2) assert(!((regs[i]^v)&~DACEN));
    if(i==8) assert(!speaker&&!((regs[i]^v)&~PA4_MASK));
    if(i==9) { assert(!speaker&&v<=1); if(v) {
#ifdef LIBRARY_FULL_DRAFT
        assert(starts < 8);
        segment_start[starts] = heard;
#endif
        ++starts;
    } else ++stops; }
    if(i==10) { assert(v<=4095); if(speaker&&playing) { assert(heard<32000); if(last_sample) assert((uint32_t)(tick-last_sample)>=5500u&&(uint32_t)(tick-last_sample)<=6500u); last_sample=tick;
#ifdef LIBRARY_FULL_DRAFT
        assert(starts <= 8);
        if (heard == segment_start[starts - 1]) segment_last[starts - 1] = tick;
#endif
        played[heard++]=(uint16_t)v; } }
    regs[i]=v;
}
static void read_flash(uint32_t a, void *p, uint32_t n) {
    assert(restored() && !playing);
    assert(n == 256 && !(a % 256) && a <= sizeof flash - n && !((uintptr_t)p & 3));
    ++reads;
#ifdef LIBRARY_FULL_DRAFT
    /* Deliberate blocking resident costs for the simulated schedule; not
     * hardware measurements. Type 1: two agreeing wrong pages. Type 2:
     * leave one byte untouched on the specified visit (short DMA copy). */
    tick += 7000;
    if (read_fault_kind && a == read_fault_addr) {
        ++payload_visits;
        if (payload_visits == read_fault_pass ||
            (read_fault_kind == 1 && payload_visits == read_fault_pass + 1)) {
            ++read_fault_seen;
            if (read_fault_kind == 2) {
                memcpy((uint8_t *)p + 1, flash + a + 1, n - 1);
            } else {
                memcpy(p, flash + a, n);
                ((uint8_t *)p)[0] ^= 1;
            }
            return;
        }
    }
#endif
    memcpy(p, flash + a, n);
}
static void nothing(void) {}
static void bold(const char *s,uint8_t a,uint8_t b,uint8_t y) { (void)a;(void)b;(void)y; if(!strcmp(s,"CLIP READY")||!strcmp(s,"READY")) ++valid_seen; if(!strcmp(s,"PLAY FAILED")||!strcmp(s,"FAILED")) ++failures; if(!strcmp(s,"PAUSED")) ++pause_seen; if(!strcmp(s,"GAIN UP TO 1X")||!strcmp(s,"Up to 1X")) ++gains[0]; if(!strcmp(s,"GAIN UP TO 2X")||!strcmp(s,"Up to 2X")) ++gains[1]; if(!strcmp(s,"GAIN UP TO 4X")||!strcmp(s,"Up to 4X")) ++gains[2]; if(!strcmp(s,"LOUD (8X)")) ++gains[3]; }
static void tiny(const char *s,uint8_t a,uint8_t b,bool c,bool d){(void)s;(void)a;(void)b;(void)c;(void)d;}
static void drawfreq(uint32_t f,uint8_t a,uint8_t b) {(void)a;(void)b;assert(freq_count<64);freq_seen[freq_count++]=f;}
static void frame(void) {++frames;}
static uint8_t key(void) { assert(restored()&&!playing);
#ifdef LIBRARY_FULL_DRAFT
    tick += 9000;
#endif
    ++polls; if(key_index>=key_count) return APP_KEY_EXIT; return keys[key_index++]; }
static void delay(uint32_t ms) {tick+=ms*48000u; if(ms==5&&speaker) playing=true;}
static void path(bool on) { speaker=on; if(!on){ playing=false; last_sample=0; } }
static void af(uint8_t v) {assert(v==APP_AF_MUTE);}
static uint32_t cycles(void) { if(fault_after&&heard>=fault_after) frozen=true; if(!frozen) tick+=500; return tick; }
static uint32_t stackfree(void) {return stack;}
static uint64_t division(uint32_t a,uint32_t b){++divs; return a/b;}
static const app_api_t api={.abi_major=APP_ABI_MAJOR,.api_level=3,.api_size=sizeof(app_api_t),.sys_edition="Fusion",.sys_version="F4HWN v7.0.0",.sys_storage_read=read_flash,.sys_stack_free_now=stackfree,.display_clear=nothing,.status_clear=nothing,.print_bold=bold,.print_tiny=tiny,.draw_frequency=drawfreq,.blit_full=frame,.blit_status=nothing,.get_key=key,.delay_ms=delay,.backlight_on=nothing,.audio_path=path,.set_af=af,.cycles_48mhz=cycles,.uidivmod=division};
static void put32(uint8_t *p,uint32_t v){ for(unsigned i=0;i<4;++i) p[i]=(uint8_t)(v>>(8*i)); }
static uint8_t *make_s3(void){
    uint8_t *mark=flash+T5_MARKER_A; memcpy(mark,"FMP3",4); put32(mark+4,0);put32(mark+8,0x10000);put32(mark+12,0);mark[16]=0;mark[17]=255;mark[18]=0;mark[19]=255;put32(mark+20,t5_crc32(mark,20));
    uint8_t *m=flash+T5_META_ADDR,*p=flash+T5_PAYLOAD_ADDR;
    for(unsigned i=0;i<T5_PAYLOAD_SIZE;i++)p[i]=(uint8_t)((i*61u)^(i>>2));
    put32(m,T5_MAGIC);put32(m+4,T5_VERSION);put32(m+8,T5_SAMPLES);put32(m+12,T5_RATE);put32(m+16,T5_PAYLOAD_SIZE);put32(m+20,14552500);put32(m+24,1);put32(m+28,T5_MODE);put32(m+32,t5_crc32(p,T5_PAYLOAD_SIZE));put32(m+36,t5_crc32(m,36));flash[T5_COMMIT_ADDR]=T5_COMMIT_VALUE;
    return p;
}
static void reference(const uint8_t *p,unsigned n,unsigned gain){
    adpcm_t c; adpcm_init(&c,steps,indices); unsigned peak=0;
    for(unsigned i=0;i<n;i++){ expected[i]=adpcm_decode(&c,(uint8_t)(p[i/2]>>((i%2)*4))); int v=(int)expected[i]-2048; unsigned m=(unsigned)(v<0?-v:v);if(m>peak)peak=m; }
    unsigned q=gain*256; if(gain!=8&&peak*q>2047*256u){ q=peak>=2048?256:2047*256u/peak; }
    for(unsigned i=0;i<n;i++){int v=(int)expected[i]-2048; int m=v<0?-v:v; int y; if(gain==8){ y=m<=192?8*m:m<=320?1536+2*(m-192):1792+(m-320)/8; y=v<0?-y:y; }else y=(v*(int)q)>>8; expected[i]=(uint16_t)(2048+y);}
    wanted=n;
}
static void reset(const uint8_t *script,unsigned n){
    memset(regs,0,sizeof regs);regs[0]=1;regs[3]=512;regs[7]=0x000e0001;regs[8]=0xa5a5a1a5;regs[10]=837;memcpy(original,regs,sizeof regs);tick=last_sample=0;heard=wanted=reads=starts=stops=polls=failures=frames=valid_seen=pause_seen=divs=freq_count=key_index=fault_after=0;memset(gains,0,sizeof gains);stack=MIN_STACK;keys=script;key_count=n;speaker=playing=frozen=false;memset(flash,255,sizeof flash);
#ifdef LIBRARY_FULL_DRAFT
    read_fault_addr = read_fault_kind = read_fault_pass = read_fault_seen = payload_visits = 0;
    memset(segment_start, 0, sizeof segment_start);
    memset(segment_last, 0, sizeof segment_last);
#endif
}
static void run(void){memcpy(saved,flash,sizeof flash);app_main(&api);assert(!memcmp(flash,saved,sizeof flash));assert(restored());assert(!playing&&!speaker);}
static void verify_audio(unsigned chunks){assert(heard==wanted&&starts==chunks&&stops==chunks);assert(!memcmp(played,expected,wanted*sizeof *played));assert(!failures);}
#ifdef LIBRARY_FULL_DRAFT
static uint8_t *make_s4(unsigned id, unsigned n)
{
    rs_pack_manifest(flash + RS_MANIFEST_ADDR);
    flash[RS_MANIFEST_COMMIT] = RS_COMMIT_VALUE;
    const unsigned bytes = (n + 1u) / 2u;
    uint8_t *p = flash + rs_payload_addr(id);
    for (unsigned i = 0; i < bytes; ++i) p[i] = (uint8_t)(i * 13u + i / 256u);
    if (n & 1u) p[bytes - 1u] &= 15;
    const rs_metadata_t m = {n, bytes, 43000000u + id, 1, rs_crc32(p, bytes)};
    unsigned desc = rs_descriptor_addr(id);
    assert(rs_pack_intent(id, flash + desc));
    assert(rs_pack_metadata(id, &m, flash + desc + RS_META_OFFSET));
    flash[rs_payload_addr(id) + RS_COMMIT_OFFSET] = RS_COMMIT_VALUE;
    return p;
}
#endif
int main(void){
    /* Exercise exact curve at every input, including both breakpoints/rails. */
    for(int v=-2048;v<2048;v++){int m=v<0?-v:v;int y=m<=192?8*m:m<=320?1536+2*(m-192):1792+(m-320)/8;assert(amplified(v,2048)==(unsigned)(2048+(v<0?-y:y)));}
    const uint8_t loud[]={19,15,19,15,19,15,19,10,19,19,13};
    reset(loud,sizeof loud); reference(make_s3(),4096,8);run();verify_audio(1);assert(gains[0]&&gains[1]&&gains[2]&&gains[3]);
    const uint8_t normal[]={19,10,19,13};
    reset(normal,sizeof normal);reference(make_s3(),4096,1);run();verify_audio(1);
    const uint8_t two[]={19,15,19,10,19,13};
    const uint8_t four[]={19,15,19,15,19,10,19,13};
    for(unsigned gain=2;gain<=4;gain*=2){
        reset(gain==2?two:four,gain==2?sizeof two:sizeof four);uint8_t *p=make_s3();
        adpcm_t enc;adpcm_init(&enc,steps,indices);
        for(unsigned i=0;i<4096;i++){
            unsigned phase=i%64; uint16_t v=(uint16_t)(2048+((int)(phase<32?phase:63-phase)*16-248)*(i>4000?3:1));
            unsigned x=adpcm_encode(&enc,v);if(i%2)p[i/2]|=(uint8_t)(x<<4);else p[i/2]=(uint8_t)x;
        }
        uint8_t *m=flash+T5_META_ADDR;put32(m+32,t5_crc32(p,T5_PAYLOAD_SIZE));put32(m+36,t5_crc32(m,36));reference(p,4096,gain);run();verify_audio(1);
        if(gain==4)assert(divs);
    }
    reset(normal,sizeof normal);make_s3();flash[T5_PAYLOAD_ADDR+100]^=1;run();assert(!heard&&!starts&&!valid_seen);
    reset(normal,sizeof normal);make_s3();stack=MIN_STACK-1;run();assert(!reads&&!starts);
    reset(normal,sizeof normal);make_s3();fault_after=11;run();assert(heard==11&&starts==1&&stops==1&&failures==1);
#ifdef LIBRARY_FULL_DRAFT
    uint16_t expanded[89];
    expand_steps(expanded);
    assert(!memcmp(expanded, steps, sizeof steps));

    /* Browse newest first, skip a damaged extent, pause/resume at boundaries,
     * then browse the older S4 clip and the separate S3 record. */
    const uint8_t full[]={19,10,19,10,19,10,19,19,12,19,12,19,13};
    reset(full,sizeof full);make_s3();
    make_s4(1, 3); make_s4(5, 3)[0] ^= 1;
    reference(make_s4(6, 8197), 8197, 1);
    run();verify_audio(3);assert(pause_seen);
    assert(segment_start[1] == CHUNK_SAMPLES && segment_start[2] == 2 * CHUNK_SAMPLES);
    assert(segment_last[2] - segment_last[1] > CHUNK_SAMPLES * PERIOD + 10u * 48000u);
    assert(freq_seen[0]==43000006);bool older=false,old=false;
    for(unsigned i=0;i<freq_count;i++){
        assert(freq_seen[i]!=43000005);older|=freq_seen[i]==43000001;old|=freq_seen[i]==14552500;
    }
    assert(older&&old);

    const uint8_t max_clip[] = {19, 10, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 13};
    reset(max_clip, sizeof max_clip);
    reference(make_s4(6, 2 * RS_PAYLOAD_MAX), 2 * RS_PAYLOAD_MAX, 1);
    tick = UINT32_MAX - 6000000u; /* deadlines cross a wrap during the run */
    run();verify_audio(CHUNK_COUNT);
    for (unsigned i = 0; i < CHUNK_COUNT; ++i) assert(segment_start[i] == i * CHUNK_SAMPLES);

    /* A fault in the catalogue pass must stop before any DAC output, even
     * when two bad reads agree. Same fault in chunk 2's playback read must
     * deliver only chunk 1. A single short DMA read also fails closed. */
    const uint8_t fault_script[] = {19, 10, 19, 19, 19, 19, 13};
    for (unsigned pass = 5; pass <= 8; pass += (pass == 5 ? 2 : 1)) {
        reset(fault_script, sizeof fault_script); make_s4(6, CHUNK_SAMPLES + 3);
        read_fault_addr = rs_payload_addr(6) + CHUNK_BYTES;
        /* The reserved-tail check also reads the partial final page twice in
         * each full validation. Target the following payload passes. */
        read_fault_pass = pass + 4;
        read_fault_kind = pass == 8 ? 2 : 1;
        run();
        assert(read_fault_seen == (read_fault_kind == 1 ? 2u : 1u));
        assert(heard == (pass == 5 ? 0u : CHUNK_SAMPLES));
        assert(starts == stops && failures == 1);
    }

    /* Busy ADC/DMA/TIM and DAC ownership all refuse a valid S4 clip. */
    const unsigned busy[][2] = {{7, 0}, {4, 1}, {5, 1}, {6, 1}, {9, 1}};
    for (unsigned i = 0; i < sizeof busy / sizeof busy[0]; ++i) {
        reset(fault_script, sizeof fault_script); make_s4(6, 3);
        if (i == 1 || i == 2) regs[1] |= 1;
        if (i == 3) regs[2] |= 16;
        if (i == 4) regs[2] |= DACEN;
        regs[busy[i][0]] = busy[i][1];
        memcpy(original, regs, sizeof regs);
        run(); assert(!heard && !starts && failures == 1);
    }
#endif
    puts("Library native tests passed");
}
