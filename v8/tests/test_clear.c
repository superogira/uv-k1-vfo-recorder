#include "fixture.h"
#include "../src/recorder_v8_clear.c"

static void confirm_keys(void)
{
    fx_push(APP_KEY_INVALID,false); fx_push(APP_KEY_STAR,false);
    fx_push(APP_KEY_STAR,false); fx_push(APP_KEY_INVALID,false);
    fx_push(APP_KEY_MENU,false);
}

int main(void)
{
    app_api_t a=fx_api();
    recorder_v8_flash_t f;
    for (unsigned slot=1;slot<=4;++slot) {
        fx_reset(); fx_manifest(slot,slot==4?48:3);
        memcpy(fx_before,fx_nor,sizeof fx_nor);
        assert(recorder_v8_flash_open(&f,&a));
        assert(recorder_v8_flash_slot_owned(&f,slot));
        assert(erase_slot(&f,slot)); assert(fx_erases==31 && !fx_programs);
        uint32_t b=(slot+1u)<<17;
        for (unsigned i=0;i<31;++i) assert(fx_erase_addresses[i]==b+(i==30?1u:i+2u)*4096);
        assert(recorder_v8_flash_blank(&f,b+4096,0x1f000));
        fx_neighbors(slot,slot);
    }
    const unsigned corrupt[]={0x1000,0x1020,0x1100,0x1101,0x1200,0x2000,
        0x2800,0x2820,0x2900,0x2901,0x5000};
    for (unsigned i=0;i<sizeof corrupt/sizeof *corrupt;++i) {
        fx_reset(); fx_manifest(4,1); fx_nor[0xa0000+corrupt[i]]^=1;
        assert(recorder_v8_flash_open(&f,&a));
        assert(!erase_slot(&f,4)); assert(!fx_erases);
    }
    fx_reset(); fx_manifest(4,1); fx_marker(RV8_MARKER_A,0,4);
    assert(recorder_v8_flash_open(&f,&a)); assert(!erase_slot(&f,4)); assert(!fx_erases);
    fx_reset(); fx_manifest(4,1);
    fx_push(APP_KEY_INVALID,false); fx_push(APP_KEY_MENU,false); fx_push(APP_KEY_EXIT,false);
    app_main(&a); assert(!fx_erases);
    fx_reset(); fx_manifest(4,1);
    fx_push(APP_KEY_INVALID,false); fx_push(APP_KEY_STAR,false); fx_push(APP_KEY_EXIT,false);
    fx_push(APP_KEY_EXIT,false); app_main(&a); assert(!fx_erases);
    fx_reset(); fx_manifest(4,1); confirm_keys(); app_main(&a);
    assert(fx_erases==31); fx_neighbors(4,4);
    fx_reset(); fx_manifest(4,1); confirm_keys(); fx_fail_op=APP_FLASH_ERASE;
    if (!setjmp(fx_trap)) { app_main(&a); assert(0); }
    assert(fx_stops==1 && !fx_erases);
    fx_reset(); fx_manifest(4,1); confirm_keys(); fx_bad_readback=1;
    if (!setjmp(fx_trap)) { app_main(&a); assert(0); }
    assert(fx_stops==1 && fx_erases==1);
    puts("v8 Clear: all slots, full48, ownership/CRC/markers, confirmation and fault-stop passed");
    return 0;
}
