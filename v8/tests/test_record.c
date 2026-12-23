#include "fixture.h"
#define RECORDER_BURST_PRIVATE
#include "../src/recorder_v8_record.c"

static uint32_t mock_gpio,mock_rcc,mock_dac,mock_dhr,mock_adc_cr,mock_adc_sr;
static unsigned captured,closed;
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
    case ADC+0x50u: ++captured; mock_adc_sr=0; return 2048+(captured&127u);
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
static void mock_open(void) { assert(!fx_capturing); fx_capturing=true; mock_gpio|=PA4; mock_dac=0x3f; }
static void mock_close(void) { assert(fx_capturing); fx_capturing=false; ++closed; }
static void mock_path(bool on) { (void)on; }
static void mock_af(uint8_t value) { (void)value; }
static void mock_beam(app_beam_channel_t *ch) { memset(ch,0,sizeof *ch); }
static uint32_t mock_freq(void) { return 14500000; }
static uint16_t mock_bk(uint8_t reg) { assert(reg==0x0c); return fx_carrier?2:0; }
static void mock_frequency(uint32_t f,uint8_t x,uint8_t line) { assert(f==14500000 && !x && !line); }
static void reset_radio(void)
{
    mock_gpio=0x6a; mock_rcc=mock_dac=mock_adc_sr=0;
    mock_dhr=837; mock_adc_cr=0xe0001; captured=closed=0;
}
static void selection(unsigned index)
{
    fx_push(APP_KEY_INVALID,false);
    for (unsigned i=0;i<(index+1u)%10u;++i) {
        fx_push(APP_KEY_UP,false); fx_push(APP_KEY_INVALID,false);
    }
    fx_push(APP_KEY_MENU,false); fx_push(APP_KEY_INVALID,false);
    fx_push(APP_KEY_MENU,false); fx_push(APP_KEY_INVALID,false);
}
int main(void)
{
    app_api_t a=fx_api();
    a.rx_freq=mock_freq; a.beam_get=mock_beam; a.bk_read=mock_bk;
    a.audio_path=mock_path; a.set_af=mock_af;
    a.af_capture_open=mock_open; a.af_capture_close=mock_close;
    a.draw_frequency=mock_frequency;
    const unsigned starts[]={1,1,1,1,2,2,2,3,3,4};
    const unsigned ends[]={1,2,3,4,2,3,4,3,4,4};
    for (unsigned index=0;index<10;++index) {
        fx_reset(); reset_radio(); selection(index); fx_push(APP_KEY_EXIT,false);
        app_main(&a);
        assert(fx_erases==31u*(ends[index]-starts[index]+1u) && fx_programs==2);
        assert(!captured); fx_neighbors(starts[index],ends[index]);
    }
    /* Normal entry flow fills S1 and S2, using every ADC conversion and Flash callback. */
    fx_reset(); reset_radio(); selection(1);
    fx_push(APP_KEY_F,true);
    for (unsigned i=1;i<96;++i) fx_push(APP_KEY_INVALID,true);
    fx_push(APP_KEY_EXIT,false);
    app_main(&a);
    assert(captured==96u*4096 && closed==96);
    assert(fx_programs==964 && fx_erases==62);
    assert(mock_gpio==0x6a && !mock_rcc && !mock_dac && mock_dhr==837 && mock_adc_cr==0xe0001);
    recorder_v8_flash_t f;
    assert(recorder_v8_flash_open(&f,&a));
    assert(recorder_v8_flash_slot_owned(&f,1) && recorder_v8_flash_slot_owned(&f,2));
    fx_neighbors(1,2);
    fx_reset(); reset_radio(); selection(9);
    fx_push(APP_KEY_F,false);
    for (unsigned i=0;i<5;++i) fx_push(APP_KEY_INVALID,false);
    fx_push(APP_KEY_INVALID,true); fx_push(APP_KEY_INVALID,false);
    fx_push(APP_KEY_F,false); fx_push(APP_KEY_INVALID,true); fx_push(APP_KEY_EXIT,false);
    app_main(&a); assert(captured==4096 && fx_programs==12);
    fx_reset(); reset_radio(); selection(9); fx_push(APP_KEY_EXIT,false);
    fx_flag_address=0xa1000; fx_flags=APP_FLASH_SECTOR_APP;
    app_main(&a); assert(!fx_erases && !fx_programs);
    /* Any forbidden slot anywhere in the range vetoes all erases. */
    fx_reset(); reset_radio(); selection(1); fx_push(APP_KEY_EXIT,false);
    fx_nor[0x60000]=0; app_main(&a); assert(!fx_erases);
    fx_reset(); reset_radio(); selection(9); fx_push(APP_KEY_EXIT,false);
    fx_fail_op=APP_FLASH_PROGRAM;
    if (!setjmp(fx_trap)) { app_main(&a); assert(0); }
    assert(fx_stops==1 && !fx_programs);
    puts("v8 Record: 10 ranges, 96 real-buffer chunks S1-S2 to FULL, squelch/pause and fault-stop passed");
    return 0;
}
