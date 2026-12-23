#include "fixture.h"

int main(void)
{
    fx_reset();
    app_api_t a=fx_api();
    recorder_v8_flash_t f;
    assert(recorder_v8_flash_open(&f,&a));
    uint8_t data[256]={0};
    const uint32_t refused[]={0,0x10000,0x17000,0x20000,0x40000,0x60000,
        0x80000,0xa0000,0xc0000,0xfffff,0x100000,0x102000,0x18a000,0x1ca000,0x1de000};
    for (unsigned i=0;i<sizeof refused/sizeof *refused;++i) {
        assert(!recorder_v8_flash_program(&f,refused[i],data,256));
        assert(!recorder_v8_flash_erase_sector(&f,refused[i]));
    }
    assert(!fx_programs && !fx_erases);
    assert(!recorder_v8_flash_program(&f,0x41001,data,256));
    assert(!recorder_v8_flash_program(&f,0x41000,data,0));
    assert(!recorder_v8_flash_program(&f,0x41000,data,257));
    assert(!recorder_v8_flash_program(&f,0x5ff00,data,512));
    for (unsigned slot=1;slot<=4;++slot) {
        assert(recorder_v8_flash_slot_safe(&f,slot));
        uint32_t b=(slot+1u)<<17;
        assert(recorder_v8_flash_program(&f,b+0x2000,data,256));
        assert(recorder_v8_flash_erase_sector(&f,b+0x2000));
    }
    assert(!recorder_v8_flash_slot_safe(&f,0));
    assert(!recorder_v8_flash_slot_safe(&f,5));
    for (unsigned flags=1;flags<=16;++flags) {
        fx_flag_address=0x41000; fx_flags=(int32_t)flags;
        assert(!recorder_v8_flash_slot_safe(&f,1));
        assert(!recorder_v8_flash_program(&f,0x41000,data,256));
        assert(!recorder_v8_flash_erase_sector(&f,0x41000));
    }
    fx_flags=-1; assert(!recorder_v8_flash_slot_safe(&f,1));
    fx_flags=0; fx_nor[0x40000]=0;
    assert(!recorder_v8_flash_slot_safe(&f,1)); fx_nor[0x40000]=255;
    fx_marker(RV8_MARKER_A,0,1);
    assert(!recorder_v8_flash_slot_safe(&f,1));
    fx_marker(RV8_MARKER_A,2,0); fx_marker(RV8_MARKER_B,1,1);
    assert(!recorder_v8_flash_slot_safe(&f,1));
    fx_marker(RV8_MARKER_A,2,0); fx_marker(RV8_MARKER_B,1,0);
    assert(recorder_v8_flash_slot_safe(&f,1));
    fx_nor[RV8_MARKER_A+20]^=1; assert(!recorder_v8_flash_slot_safe(&f,1));
    fx_reset(); a=fx_api(); assert(recorder_v8_flash_open(&f,&a));
    a.api_level=4; assert(!recorder_v8_flash_open(&f,&a));
    a=fx_api(); a.api_size=offsetof(app_api_t,flash_ctl);
    assert(!recorder_v8_flash_open(&f,&a));
    a=fx_api(); a.flash_ctl=0; assert(!recorder_v8_flash_open(&f,&a));
    a=fx_api(); assert(recorder_v8_flash_open(&f,&a));
    fx_fail_op=APP_FLASH_PROGRAM;
    if (!setjmp(fx_trap)) { recorder_v8_flash_program(&f,0x41000,data,256); assert(0); }
    assert(fx_stops==1 && !fx_programs);
    fx_reset(); a=fx_api(); assert(recorder_v8_flash_open(&f,&a)); fx_fail_op=APP_FLASH_ERASE;
    if (!setjmp(fx_trap)) { recorder_v8_flash_erase_sector(&f,0x41000); assert(0); }
    assert(fx_stops==1 && !fx_erases);
    puts("v8 flash adapter: real C guards, bounds, flags, markers and mutation fail-stop passed");
    return 0;
}
