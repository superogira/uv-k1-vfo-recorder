#include "fixture.h"
#include "../paged/recorder_paged.h"
#include "../paged/root.c"

#define RCC 0x40021000u
#define GPIO 0x50000000u
#define DMA 0x40020000u
#define ADC 0x40012400u
#define DAC 0x40007400u
#define DACEN (1u<<29)
#define PA4 (3u<<8)
#define START (1u<<22)
#define EOC 2u
#define ADC_CLEAR (~(2u|32u|16u))
static unsigned change_radio_during_capture;
static uint32_t mock_gpio,mock_rcc,mock_dac,mock_dhr,mock_adc_cr,mock_adc_sr;
static unsigned captured,closed,expected_period=12000;
static uint32_t last_adc,last_dac,mock_rx_frequency=14500000;
static uint8_t mock_modulation,expected_af=APP_AF_FM;
static bool saw_recording,saw_saving,saw_fm,saw_am,saw_rssi;
static unsigned rate_labels;
static uint8_t mock_fb[7][128];
static char last_progress[32];
static void mock_display(void)
{
    assert(!fx_capturing);
    memset(mock_fb,0,sizeof mock_fb);
}
static void mock_tiny(const char *text,uint8_t x,uint8_t y,bool status,bool fill)
{
    assert(!fx_capturing && !status && fill && x<128 && y+6<=56);
    assert(!strstr(text,"EXIT"));
    if (y==26) { assert(strlen(text)<sizeof last_progress); strcpy(last_progress,text); }
    if (!strcmp(text,"FM")) { assert(x==103 && y==8); saw_fm=true; }
    if (!strcmp(text,"AM")) { assert(x==103 && y==8); saw_am=true; }
    if (!strcmp(text,"-93dBm")) { assert(x==104 && y==0); saw_rssi=true; }
    if (!strcmp(text,"4kHz")) rate_labels|=1;
    if (!strcmp(text,"6kHz")) rate_labels|=2;
    if (!strcmp(text,"8kHz")) rate_labels|=4;
}
static int16_t mock_rssi(void) { assert(!fx_capturing); return -93; }
static void mock_print(const char *text,uint8_t x,uint8_t end,uint8_t line)
{
    assert(!fx_capturing && !strstr(text,"EXIT"));
    assert(line<7);
    if (line>=2 && line<=4 && x==16)
        for (unsigned i=0;i<128;++i) assert(mock_fb[1][i]&0x10u);
    if (!strcmp(text,"RECORDING") || !strcmp(text,"SAVING"))
        for (unsigned i=0;i<128;++i) assert(mock_fb[4][i]==0);
    /* Model the set-only behavior that made space-overwriting ineffective. */
    for (unsigned i=0;text[i] && x+i<128;++i)
        if (text[i]!=' ') mock_fb[line][x+i]|=0x15;
    if (!strcmp(text,"RECORDING")) saw_recording=true;
    if (!strcmp(text,"SAVING")) saw_saving=true;
    fx_print(text,x,end,line);
}

uint32_t burst_host_read32(uint32_t address)
{
    switch (address) {
    case RCC+0x34u: case RCC+0x38u: return 1;
    case RCC+0x40u: return 1u<<9;
    case RCC+0x3cu: return mock_rcc;
    case GPIO: return mock_gpio;
    case DAC: return mock_dac;
    case DAC+8u: return mock_dhr;
    case ADC+8u: return mock_adc_cr;
    case ADC: return mock_adc_sr;
    case ADC+0x38u: return 4;
    case ADC+0x50u:
        if (last_adc) assert(fx_tick-last_adc==expected_period);
        last_adc=fx_tick;
        ++captured; mock_adc_sr=0;
        if (captured==32) {
            if (change_radio_during_capture==1) mock_rx_frequency+=1000;
            if (change_radio_during_capture==2) mock_modulation^=1;
        }
        return 2048+(captured&127u);
    case ADC+4u: case ADC+0x30u: case DMA+8u: case DMA+0x30u: return 0;
    default: assert(0); return 0;
    }
}
void burst_host_write32(uint32_t address,uint32_t value)
{
    switch (address) {
    case RCC+0x3cu: mock_rcc=value; break;
    case GPIO: mock_gpio=value; break;
    case DAC: mock_dac=value; break;
    case DAC+8u: mock_dhr=value; break;
    case ADC: assert(value==ADC_CLEAR); mock_adc_sr=0; break;
    case ADC+8u:
        mock_adc_cr=value&~START;
        if (value&START) mock_adc_sr=EOC;
        break;
    default: assert(0);
    }
}
static void mock_open(void) { assert(!fx_capturing); last_adc=0; fx_capturing=true; mock_gpio|=PA4; mock_dac=0x3f; }
static void mock_close(void) { assert(fx_capturing); fx_capturing=false; ++closed; }
static void mock_path(bool on) { (void)on; }
static void mock_af(uint8_t value) { assert(!fx_capturing || value==APP_AF_MUTE || value==expected_af); }
static void mock_beam(app_beam_channel_t *ch) { memset(ch,0,sizeof *ch); ch->modulation=mock_modulation; }
static uint32_t mock_freq(void) { return mock_rx_frequency; }
static uint16_t mock_bk(uint8_t reg) { assert(reg==0x0c); return fx_carrier?2:0; }
static void mock_frequency(uint32_t f,uint8_t x,uint8_t line) { assert(f==mock_rx_frequency && !x && !line); }
static void reset_radio(void)
{
    mock_gpio=0x6a; mock_rcc=mock_dac=mock_adc_sr=0;
    mock_dhr=837; mock_adc_cr=0xe0001; captured=closed=0;
    mock_rx_frequency=14500000; mock_modulation=RB_MOD_FM; expected_af=APP_AF_FM;
    change_radio_during_capture=false;
}

static unsigned active_leaf,loaded_leaf,loads,played,emitted,available=2048,fail_leaf=255;
static uint32_t pcm_hash,expected_hash;
static uint8_t no_keys(void) { return APP_KEY_INVALID; }
static uint8_t paged_key(void)
{
    if (active_leaf==LEAF_SCAN) return APP_KEY_INVALID;
    return fx_key();
}
static uint32_t paged_stack(void) { return available; }
static bool paged_load(uint8_t id)
{
    assert(!fx_capturing && id<LEAF_COUNT);
    ++loads;
    if (id==fail_leaf) return false;
    loaded_leaf=id;
    return true;
}
static void paged_path(bool on)
{
    if (active_leaf==LEAF_PLAY) {
        if (on) { emitted=0; last_dac=0; ++played; pcm_hash=2166136261u; }
        else if (fx_capturing) {
            assert(emitted==4096);
            if (expected_hash) assert(pcm_hash==expected_hash);
        }
        fx_capturing=on;
    }
}
static uint64_t paged_div(uint32_t n,uint32_t d) { return ((uint64_t)(n%d)<<32)|(n/d); }
uint32_t library_host_read32(uint32_t address) { return burst_host_read32(address); }
void library_host_write32(uint32_t address,uint32_t value)
{
    if (address==DAC+8u && fx_capturing) {
        if (last_dac) assert(fx_tick-last_dac==expected_period);
        last_dac=fx_tick;
        ++emitted; pcm_hash=(pcm_hash^value)*16777619u;
    }
    burst_host_write32(address,value);
}
unsigned entry_leaf_home(rec_state_t *s);
unsigned entry_leaf_record_ui(rec_state_t *s);
unsigned entry_leaf_library_ui(rec_state_t *s);
unsigned entry_leaf_clear_ui(rec_state_t *s);
unsigned entry_leaf_guard(rec_state_t *s);
unsigned entry_leaf_erase(rec_state_t *s);
unsigned entry_leaf_write(rec_state_t *s);
unsigned entry_leaf_capture(rec_state_t *s);
unsigned entry_leaf_scan(rec_state_t *s);
unsigned entry_leaf_load(rec_state_t *s);
unsigned entry_leaf_play(rec_state_t *s);
unsigned recorder_host_leaf(unsigned id,rec_state_t *s)
{
    static unsigned (*const entries[])(rec_state_t *)={entry_leaf_home,entry_leaf_record_ui,entry_leaf_library_ui,entry_leaf_clear_ui,entry_leaf_guard,entry_leaf_erase,entry_leaf_write,entry_leaf_capture,entry_leaf_scan,entry_leaf_load,entry_leaf_play};
    assert(loaded_leaf==id && !fx_capturing);
    active_leaf=id;
    if (id==LEAF_SCAN && s->job==JOB_CLEAR && played && fx_programs) {
        uint32_t manifest_rate,chunk_rate,manifest_magic,meta_magic,metadata_version,metadata_modulation;
        uint32_t base=rec_base(s);
        memcpy(&manifest_rate,fx_nor+base+RB_MANIFEST_OFFSET+24,4);
        memcpy(&chunk_rate,fx_nor+base+RB_DATA_OFFSET+RB_META_OFFSET+16,4);
        memcpy(&manifest_magic,fx_nor+base+RB_MANIFEST_OFFSET,4);
        memcpy(&meta_magic,fx_nor+base+RB_DATA_OFFSET+RB_META_OFFSET,4);
        memcpy(&metadata_version,fx_nor+base+RB_DATA_OFFSET+RB_META_OFFSET+4,4);
        memcpy(&metadata_modulation,fx_nor+base+RB_DATA_OFFSET+RB_META_OFFSET+32,4);
        assert(manifest_rate==(uint32_t)s->record_rate*1000 && chunk_rate==manifest_rate);
        assert(manifest_magic==RB_MANIFEST_MAGIC4 && meta_magic==RB_META_MAGIC4);
        assert(metadata_version==RB_VERSION4 && metadata_modulation==mock_modulation);
        assert(s->version==RB_VERSION4);
    }
    unsigned result=entries[id](s);
    assert(!fx_capturing);
    return result;
}
static void setup(app_api_t *a)
{
    fx_reset(); reset_radio(); memset(&state,0,sizeof state);
    *a=fx_api();
    a->rx_freq=mock_freq; a->beam_get=mock_beam; a->bk_read=mock_bk;
    a->audio_path=paged_path; a->set_af=mock_af;
    a->af_capture_open=mock_open; a->af_capture_close=mock_close;
    a->draw_frequency=mock_frequency; a->leaf_load=paged_load;
    a->fb=mock_fb; a->display_clear=mock_display;
    a->print_tiny=mock_tiny; a->rssi_dbm=mock_rssi; a->print_bold=mock_print;
    a->get_key=paged_key; a->sys_stack_free_now=paged_stack; a->uidivmod=paged_div;
    /* Root error messages use this number formatter. */
    extern char *format_u32(char *,uint32_t);
    a->append_u32=format_u32;
    loads=played=emitted=0; active_leaf=loaded_leaf=255; available=2048; fail_leaf=255;
    expected_hash=0;
    state.rate=state.record_rate=4; expected_period=12000;
    last_adc=last_dac=0; rate_labels=0;
    saw_recording=saw_saving=saw_fm=saw_am=saw_rssi=false;
    memset(mock_fb,0,sizeof mock_fb); last_progress[0]=0;
}
char *format_u32(char *out,uint32_t number)
{
    int n=sprintf(out,"%u",number);
    return out+n;
}
static void key(uint8_t k) { fx_push(k,false); }
static unsigned invoke(unsigned id)
{
    assert(paged_load(id));
    return recorder_host_leaf(id,&state);
}
static void fx_manifest4(unsigned slot,unsigned count,uint8_t modulation)
{
    fx_manifest(slot,count);
    uint32_t base=(slot+1u)<<17;
    fx_word(base+RB_MANIFEST_OFFSET,RB_MANIFEST_MAGIC4);
    fx_word(base+RB_MANIFEST_OFFSET+4,RB_VERSION4);
    fx_seal(base+RB_MANIFEST_OFFSET,RB_MANIFEST_CRC);
    for (unsigned i=0;i<count;++i) {
        uint32_t meta=base+RB_DATA_OFFSET+i*RB_STRIDE+RB_META_OFFSET;
        fx_word(meta,RB_META_MAGIC4); fx_word(meta+4,RB_VERSION4);
        fx_word(meta+32,modulation); fx_seal(meta,RB_META_CRC4);
    }
}
int main(void)
{
    app_api_t a;
    setup(&a); available=1000; key(APP_KEY_EXIT); app_main(&a);
    assert(!loads && !fx_programs && !fx_erases);
    setup(&a); fail_leaf=LEAF_HOME; key(APP_KEY_INVALID); key(APP_KEY_EXIT); app_main(&a);
    assert(loads==1 && !fx_programs && !fx_erases);
    for (unsigned rate=4;rate<=8;rate+=2) for (unsigned modulation=RB_MOD_FM;modulation<=RB_MOD_AM;++modulation) {
    setup(&a); expected_period=rate==4?12000:rate==6?8000:6000;
    mock_modulation=(uint8_t)modulation;
    mock_rx_frequency=modulation==RB_MOD_AM?11900000:14500000;
    key(APP_KEY_INVALID); /* inherited */
    key(APP_KEY_MENU); /* home -> record */
    key(APP_KEY_INVALID);
    for (unsigned choice=4;choice<rate;choice+=2) {
        key(APP_KEY_F); key(APP_KEY_F); key(APP_KEY_INVALID); /* held F cycles once */
    }
    key(APP_KEY_INVALID); key(APP_KEY_MENU); key(APP_KEY_INVALID); key(APP_KEY_MENU);
    key(APP_KEY_INVALID); fx_push(APP_KEY_F,true); /* one chunk */
    key(APP_KEY_EXIT); key(APP_KEY_EXIT); key(APP_KEY_EXIT); /* held across menu transition */
    key(APP_KEY_INVALID); key(APP_KEY_DOWN); key(APP_KEY_INVALID); key(APP_KEY_MENU);
    key(APP_KEY_INVALID); key(APP_KEY_MENU); /* library scan/play */
    key(APP_KEY_EXIT); key(APP_KEY_EXIT); /* library -> home, held */
    key(APP_KEY_INVALID); key(APP_KEY_DOWN); key(APP_KEY_INVALID); key(APP_KEY_MENU);
    key(APP_KEY_INVALID); key(APP_KEY_STAR); key(APP_KEY_INVALID); key(APP_KEY_MENU);
    key(APP_KEY_EXIT); key(APP_KEY_EXIT); /* clear -> home, held */
    key(APP_KEY_INVALID); key(APP_KEY_EXIT); /* leave app */
    app_main(&a);
    assert(captured==4096 && closed==1 && played==1 && emitted==4096);
    assert(fx_programs==12 && fx_erases==62 && fx_key_index==fx_key_count);
    fx_neighbors(4,4);
    assert(state.record_rate==rate && state.rate==rate);
    assert(saw_recording && saw_saving && saw_rssi);
    assert(modulation==RB_MOD_AM?saw_am:saw_fm);
    assert(rate_labels & (1u<<((rate-4)/2)));
    }
    /* Counts are populated before Play and refreshed after a slot change. */
    setup(&a); state.api=&a; state.slot=4; state.rate=0; state.previous=APP_KEY_INVALID;
    fx_manifest(4,12); fx_manifest(1,3);
    assert(recorder_v8_flash_open(&state.flash,&a));
    assert(invoke(LEAF_LIBRARY_UI)==LEAF_SCAN && state.job==JOB_BROWSE);
    assert(invoke(LEAF_SCAN)==LEAF_LIBRARY_UI && state.count==12 && state.next==0);
    assert(!played && !fx_erases && !fx_programs);
    key(APP_KEY_UP);
    assert(invoke(LEAF_LIBRARY_UI)==LEAF_SCAN && state.slot==1);
    assert(!strcmp(last_progress,"S4 0/12"));
    assert(invoke(LEAF_SCAN)==LEAF_LIBRARY_UI && state.count==3 && state.next==0);
    key(APP_KEY_INVALID); key(APP_KEY_EXIT);
    assert(invoke(LEAF_LIBRARY_UI)==LEAF_HOME && !strcmp(last_progress,"S1 0/3"));
    assert(!played && !fx_erases && !fx_programs);
    /* A genuinely blank slot is distinguished from invalid recorder contents. */
    setup(&a); state.api=&a; state.slot=4; state.rate=0; state.previous=APP_KEY_INVALID;
    assert(recorder_v8_flash_open(&state.flash,&a));
    assert(invoke(LEAF_LIBRARY_UI)==LEAF_SCAN);
    assert(invoke(LEAF_SCAN)==LEAF_LIBRARY_UI && state.phase==PH_EMPTY && !state.count);
    /* Pixel replacement clears all 128 status columns and preserves other rows. */
    setup(&a); state.api=&a; state.slot=4; state.phase=PH_ARMED;
    memset(mock_fb[0],0x33,128); memset(mock_fb[4],0xff,128); memset(mock_fb[5],0x55,128);
    assert(invoke(LEAF_CAPTURE)==LEAF_GUARD);
    for (unsigned i=0;i<128;++i) {
        assert(mock_fb[4][i]==(i<9?0x15:0));
        assert(mock_fb[0][i]==0x33 && mock_fb[5][i]==0x55);
    }
    /* Test buffering through all storage/codec leaves and full two-slot rollover. */
    setup(&a); state.api=&a; state.slot=state.first=1; state.last=2; state.gain=1;
    assert(recorder_v8_flash_open(&state.flash,&a));
    state.job=JOB_PREPARE;
    unsigned id=invoke(LEAF_GUARD); assert(id==LEAF_ERASE);
    id=invoke(id); assert(id==LEAF_WRITE); id=invoke(id); assert(id==LEAF_RECORD_UI);
    for (unsigned i=0;i<96;++i) {
        state.phase=PH_ARMED;
        id=invoke(LEAF_CAPTURE); assert(id==LEAF_GUARD);
        uint8_t saved[2048]; memcpy(saved,state.audio,sizeof saved);
        id=invoke(id); assert(id==LEAF_WRITE && !memcmp(saved,state.audio,sizeof saved));
        id=invoke(id);
        if (i==47) { assert(id==LEAF_GUARD); id=invoke(id); assert(id==LEAF_WRITE); id=invoke(id); }
        assert(id==LEAF_RECORD_UI);
    }
    assert(state.phase==PH_FULL && state.slot==2 && fx_programs==964 && captured==96u*4096);
    assert(recorder_v8_flash_slot_owned(&state.flash,1) && recorder_v8_flash_slot_owned(&state.flash,2));
    fx_neighbors(1,2);
    /* Existing 4k VRM3 still reads, and rate selection survives browsing a 6k slot. */
    setup(&a); state.api=&a; state.slot=4; state.job=JOB_APPEND; state.record_rate=8;
    fx_manifest(4,1); a.get_key=no_keys;
    assert(recorder_v8_flash_open(&state.flash,&a));
    assert(invoke(LEAF_SCAN)==LEAF_LOAD && state.rate==4 && state.record_rate==8 && state.version==RB_VERSION);
    assert(invoke(LEAF_LOAD)==LEAF_PLAY && state.version==RB_VERSION && state.modulation==RB_MOD_FM);
    state.gain=1;
    assert(invoke(LEAF_PLAY)==LEAF_LIBRARY_UI && played==1);
    state.job=JOB_CLEAR;
    assert(invoke(LEAF_GUARD)==LEAF_SCAN && invoke(LEAF_SCAN)==LEAF_ERASE);
    assert(invoke(LEAF_ERASE)==LEAF_CLEAR_UI && fx_erases==31);
    fx_neighbors(4,4);
    /* Browsing shows the first saved mode; playback follows each chunk. */
    setup(&a); state.api=&a; state.slot=4; state.job=JOB_BROWSE; state.gain=1;
    fx_manifest4(4,2,RB_MOD_AM);
    uint32_t second_meta=0xa0000+RB_DATA_OFFSET+RB_STRIDE+RB_META_OFFSET;
    fx_word(second_meta+32,RB_MOD_FM); fx_seal(second_meta,RB_META_CRC4);
    assert(recorder_v8_flash_open(&state.flash,&a));
    assert(recorder_v8_flash_slot_owned(&state.flash,4));
    assert(invoke(LEAF_SCAN)==LEAF_LIBRARY_UI && state.version==RB_VERSION4);
    assert(state.modulation==RB_MOD_AM && state.count==2 && !played);
    key(APP_KEY_EXIT);
    assert(invoke(LEAF_LIBRARY_UI)==LEAF_HOME && saw_am && !saw_fm);
    assert(invoke(LEAF_LOAD)==LEAF_PLAY && state.modulation==RB_MOD_AM);
    assert(invoke(LEAF_PLAY)==LEAF_LIBRARY_UI);
    assert(invoke(LEAF_LOAD)==LEAF_PLAY && state.modulation==RB_MOD_FM);
    assert(invoke(LEAF_PLAY)==LEAF_LIBRARY_UI && played==2 && saw_fm);
    state.job=JOB_CLEAR;
    assert(invoke(LEAF_GUARD)==LEAF_SCAN && invoke(LEAF_SCAN)==LEAF_ERASE);
    assert(invoke(LEAF_ERASE)==LEAF_CLEAR_UI && fx_erases==31);
    fx_neighbors(4,4);
    /* Committed V4 mode, version, CRC and erased-tail errors refuse all use. */
    for (unsigned trial=0;trial<7;++trial) {
        setup(&a); state.api=&a; state.slot=4; state.job=JOB_BROWSE;
        fx_manifest4(4,1,RB_MOD_AM); a.get_key=no_keys;
        uint32_t meta=0xa0000+RB_DATA_OFFSET+RB_META_OFFSET;
        switch (trial) {
        case 0: fx_word(meta+32,2); fx_seal(meta,RB_META_CRC4); break;
        case 1: fx_nor[meta+RB_META_CRC4]^=1; break;
        case 2: fx_nor[meta+RB_META_SIZE4]=0; break;
        case 3: /* Valid legacy chunk in a V4 manifest. */
            fx_word(meta,RB_META_MAGIC); fx_word(meta+4,RB_VERSION);
            memset(fx_nor+meta+32,0xff,224); fx_seal(meta,RB_META_CRC); break;
        case 4: /* V4 chunk in a valid legacy manifest. */
            fx_word(0xa1000,RB_MANIFEST_MAGIC); fx_word(0xa1004,RB_VERSION);
            fx_seal(0xa1000,RB_MANIFEST_CRC); break;
        case 5: fx_nor[0xa2000]^=1; break;
        case 6: fx_word(meta+16,6000); fx_seal(meta,RB_META_CRC4); break;
        }
        assert(recorder_v8_flash_open(&state.flash,&a));
        assert(!recorder_v8_flash_slot_owned(&state.flash,4));
        assert(invoke(LEAF_SCAN)==LEAF_LIBRARY_UI && state.phase==PH_FAILED);
        state.job=JOB_CLEAR;
        assert(invoke(LEAF_SCAN)==LEAF_CLEAR_UI && state.phase==PH_FAILED);
        assert(!fx_erases && !fx_programs && !played);
    }
    /* Valid CRC cannot authorize mixed or unsupported rate values. */
    for (unsigned trial=0;trial<3;++trial) {
        setup(&a); state.api=&a; state.slot=4; state.job=JOB_APPEND;
        fx_manifest(4,1); a.get_key=no_keys;
        if (trial==0) { fx_word(0xa1018,5000); fx_seal(0xa1000,32); }
        else { fx_word(0xa2810,trial==1?6000:5000); fx_seal(0xa2800,32); }
        assert(recorder_v8_flash_open(&state.flash,&a));
        assert(invoke(LEAF_SCAN)==LEAF_LIBRARY_UI && state.phase==PH_FAILED && !fx_programs);
        state.job=JOB_CLEAR;
        assert(invoke(LEAF_SCAN)==LEAF_CLEAR_UI && !fx_erases);
    }
    const unsigned bad_offsets[]={0x1000,0x1020,0x1100,0x1101,0x1200,0x2000,0x2800,0x2820,0x2900,0x2901,0x5000};
    for (unsigned i=0;i<sizeof bad_offsets/sizeof *bad_offsets;++i) {
        setup(&a); state.api=&a; state.slot=4; state.job=JOB_CLEAR; fx_manifest(4,1);
        assert(recorder_v8_flash_open(&state.flash,&a));
        fx_nor[0xa0000+bad_offsets[i]]^=1; a.get_key=no_keys;
        assert(invoke(LEAF_SCAN)==LEAF_CLEAR_UI && state.phase==PH_FAILED && !fx_erases);
    }
    setup(&a); state.api=&a; state.slot=state.first=state.last=4; state.job=JOB_PREPARE;
    assert(recorder_v8_flash_open(&state.flash,&a));
    fx_flag_address=0xa1000; fx_flags=APP_FLASH_SECTOR_APP;
    assert(invoke(LEAF_GUARD)==LEAF_RECORD_UI && state.phase==PH_FAILED && !fx_erases);
    setup(&a); state.api=&a; state.slot=state.first=state.last=4; state.job=JOB_PREPARE;
    assert(recorder_v8_flash_open(&state.flash,&a));
    fx_marker(RV8_MARKER_A,0,4);
    assert(invoke(LEAF_GUARD)==LEAF_RECORD_UI && !fx_erases);
    setup(&a); state.api=&a; state.slot=4; state.phase=PH_SELECT; state.previous=APP_KEY_INVALID;
    key(APP_KEY_STAR); key(APP_KEY_EXIT); key(APP_KEY_EXIT);
    key(APP_KEY_INVALID); key(APP_KEY_EXIT);
    assert(invoke(LEAF_CLEAR_UI)==LEAF_HOME && !fx_erases);
    setup(&a); state.api=&a; state.slot=state.first=state.last=4; state.job=JOB_PREPARE;
    assert(recorder_v8_flash_open(&state.flash,&a)); fx_fail_op=APP_FLASH_ERASE;
    if (!setjmp(fx_trap)) { invoke(LEAF_ERASE); assert(0); }
    assert(fx_stops==1);
    /* An inherited idle OVR is cleared only after taking ADC ownership. */
    setup(&a); state.api=&a; state.slot=4; state.phase=PH_ARMED;
    mock_adc_sr=32u;
    assert(invoke(LEAF_CAPTURE)==LEAF_GUARD && state.error==ERR_NONE);
    assert(captured==RB_SAMPLES && closed==1 && !mock_adc_sr && !fx_programs);
    /* Unsupported modulation is refused before preparing or capturing a slot. */
    setup(&a); state.api=&a; state.slot=4; state.phase=PH_CONFIRM; mock_modulation=2;
    state.previous=APP_KEY_INVALID; key(APP_KEY_MENU);
    assert(invoke(LEAF_RECORD_UI)==LEAF_RECORD_UI && state.error==ERR_MODULATION);
    assert(!captured && !closed && !fx_programs && !fx_erases);
    setup(&a); state.api=&a; state.slot=4; state.phase=PH_ARMED; mock_modulation=2;
    assert(invoke(LEAF_CAPTURE)==LEAF_RECORD_UI && state.error==ERR_MODULATION);
    assert(!captured && !closed && !fx_programs && !fx_erases);
    /* Frequency-only and modulation-only changes must each abort storage. */
    for (unsigned trial=1;trial<=2;++trial) {
        setup(&a); state.api=&a; state.slot=4; state.phase=PH_ARMED;
        change_radio_during_capture=trial;
        assert(invoke(LEAF_CAPTURE)==LEAF_RECORD_UI && state.error==ERR_TUNING);
        assert(captured==RB_SAMPLES && closed==1 && !fx_programs && !fx_erases);
        setup(&a); state.api=&a; state.slot=4; state.job=JOB_APPEND;
        state.frequency=mock_rx_frequency; state.modulation=RB_MOD_FM;
        if (trial==1) mock_rx_frequency++;
        else mock_modulation=RB_MOD_AM;
        assert(recorder_v8_flash_open(&state.flash,&a));
        assert(invoke(LEAF_WRITE)==LEAF_RECORD_UI && state.error==ERR_TUNING);
        assert(!fx_programs && !fx_erases);
    }
    /* A changed conversion mode remains rejected before any audio or writes. */
    setup(&a); state.api=&a; state.slot=4; state.phase=PH_ARMED;
    mock_adc_cr|=0x100u;
    assert(invoke(LEAF_CAPTURE)==LEAF_RECORD_UI && state.error==ERR_ADC_MODE);
    assert(state.phase==PH_FAILED && !captured && !closed && !fx_programs);
    key(APP_KEY_EXIT);
    assert(invoke(LEAF_RECORD_UI)==LEAF_HOME);
    setup(&a); state.api=&a; state.slot=4; state.phase=PH_ARMED;
    mock_dac=1;
    assert(invoke(LEAF_CAPTURE)==LEAF_RECORD_UI && state.error==ERR_DAC);
    assert(!captured && !closed && !mock_rcc && mock_dac==1);
    puts("paged native: FM/AM 4/6/8kHz capture/play/clear, V3 compatibility, V4 mode/version/CRC checks, VFO changes, Library modes/counts, full96 rollover and safety checks passed");
    return 0;
}
