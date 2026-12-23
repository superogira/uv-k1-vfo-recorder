#include "fixture.h"
#define RECORDER_BURST_LIBRARY
#include "../src/recorder_v8_library.c"

static uint32_t mock_gpio,mock_rcc,mock_dac,mock_dhr;
static unsigned emitted,played;
static uint16_t expected_pcm[4096];
static bool check_pcm,browsing,pending;
uint32_t library_host_read32(uint32_t address)
{
    switch (address) {
    case RCC+0x34u: case RCC+0x38u: return 1;
    case RCC+0x40u: return 1u<<9;
    case RCC+0x3cu: return mock_rcc;
    case GPIO: return mock_gpio;
    case DAC_CR: return mock_dac;
    case DAC_DHR: return mock_dhr;
    case 0x40012408u: return 0xe0001;
    case DMA+8u: case DMA+0x30u: return 0;
    default: assert(0); return 0;
    }
}
void library_host_write32(uint32_t address,uint32_t value)
{
    switch (address) {
    case RCC+0x3cu: mock_rcc=value; break;
    case GPIO: mock_gpio=value; break;
    case DAC_CR: mock_dac=value; break;
    case DAC_DHR:
        if (fx_capturing) {
            assert(emitted<4096);
            if (check_pcm) assert(value==expected_pcm[emitted]);
            ++emitted;
        }
        mock_dhr=value;
        break;
    default: assert(0);
    }
}
static void mock_path(bool on)
{
    if (on) { emitted=0; ++played; }
    else if (fx_capturing) assert(emitted==4096);
    fx_capturing=on;
}
static void mock_af(uint8_t mode) { assert(mode==APP_AF_MUTE); }
static uint64_t mock_div(uint32_t n,uint32_t d) { return ((uint64_t)(n%d)<<32)|(n/d); }
static void mock_frequency(uint32_t f,uint8_t x,uint8_t line) { (void)f; (void)x; (void)line; }
static uint8_t quiet_key(void) { return APP_KEY_INVALID; }
static uint8_t library_key(void)
{
    if (!browsing || pending) return APP_KEY_INVALID;
    uint8_t key=fx_key();
    if (key==APP_KEY_MENU) pending=true;
    return key;
}
static void library_print(const char *text,uint8_t x,uint8_t end,uint8_t line)
{
    fx_print(text,x,end,line);
    if (line==3) {
        browsing=strcmp(text,"Rec. Library")!=0;
        if (!strcmp(text,"PLAY OK") || !strcmp(text,"FAILED")) pending=false;
    }
}
static void reset_audio(void)
{
    mock_gpio=0x6a; mock_rcc=mock_dac=0; mock_dhr=837;
    emitted=played=0; browsing=pending=check_pcm=false;
}
int main(void)
{
    app_api_t a=fx_api();
    a.audio_path=mock_path; a.set_af=mock_af; a.uidivmod=mock_div;
    a.print_bold=library_print; a.get_key=quiet_key; a.draw_frequency=mock_frequency;
    library_t l;
    reader_t r;
    for (unsigned slot=0;slot<4;++slot) {
        fx_reset(); reset_audio(); fx_manifest(slot+1,48);
        r.api=&a; r.pages=0; r.cancelled=r.failed=false;
        assert(recorder_v8_flash_open(&r.flash,&a));
        unsigned count=0;
        assert(scan(&r,&l,slot,&count,true) && count==48);
        assert(load_chunk(&r,&l,slot,47));
        expand_steps(l.steps);
        static const int8_t index_table[]={-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};
        adpcm_t decoder;
        adpcm_init(&decoder,l.steps,index_table);
        for (unsigned i=0;i<4096;++i)
            expected_pcm[i]=adpcm_decode(&decoder,(l.clip[i/2]>>((i&1u)*4))&15u);
        check_pcm=true;
        assert(play(&a,l.clip,l.steps,256));
        assert(played==1 && emitted==4096);
        assert(mock_gpio==0x6a && !mock_rcc && !mock_dac && mock_dhr==837);
        assert(!fx_erases && !fx_programs);
    }
    fx_reset(); fx_manifest(4,2); r.api=&a; r.pages=0; r.cancelled=r.failed=false;
    assert(recorder_v8_flash_open(&r.flash,&a));
    fx_nor[0xa0000+RB_DATA_OFFSET+RB_STRIDE]^=1;
    unsigned count=0;
    assert(scan(&r,&l,3,&count,true) && count==1);
    fx_reset(); fx_manifest(4,3);
    memset(fx_nor+0xa0000+RB_DATA_OFFSET+RB_STRIDE,0xff,RB_STRIDE);
    r.pages=0; r.cancelled=r.failed=false;
    assert(!scan(&r,&l,3,&count,true));
    fx_reset(); reset_audio(); fx_manifest(4,2); a.get_key=library_key;
    fx_push(APP_KEY_MENU,false); fx_push(APP_KEY_EXIT,false);
    app_main(&a); assert(played==2 && !fx_erases && !fx_programs);
    fx_neighbors(4,4);
    puts("v8 Library: all slots/full48 CRC scan, exact PCM, corrupt/sparse rejection and entry playback passed");
    return 0;
}
