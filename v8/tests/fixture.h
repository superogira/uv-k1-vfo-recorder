#ifndef V8_TEST_FIXTURE_H
#define V8_TEST_FIXTURE_H
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include "recorder_v8_flash.h"
#include "recorder_burst_format.h"

static unsigned char fx_nor[0x200000],fx_before[0x200000];
static unsigned fx_programs,fx_erases,fx_reads,fx_calls,fx_stops;
static uint32_t fx_erase_addresses[128],fx_flag_address;
static int32_t fx_flags;
static unsigned fx_fail_op,fx_bad_readback;
static bool fx_capturing;
static jmp_buf fx_trap;
static const char *fx_last_text;
static unsigned fx_key_count,fx_key_index;
static struct { uint8_t key; bool carrier; } fx_keys[256];
static bool fx_carrier;
static uint32_t fx_tick;

static uint32_t fx_crc(uint32_t c,const uint8_t *p,unsigned n)
{
    while (n--) {
        c^=*p++;
        for (unsigned i=0;i<8;++i) c=(c>>1)^(0xedb88320u&(0u-(c&1u)));
    }
    return c;
}
static void fx_word(uint32_t address,uint32_t value) { memcpy(fx_nor+address,&value,4); }
static void fx_seal(uint32_t address,unsigned length)
{
    fx_word(address+length,~fx_crc(UINT32_MAX,fx_nor+address,length));
}
static void fx_marker(uint32_t address,uint32_t generation,unsigned slot)
{
    memset(fx_nor+address,0xff,0x1000);
    fx_word(address,0x33504d46); fx_word(address+4,generation);
    fx_word(address+8,0x1d800); fx_word(address+12,0x12345678);
    fx_nor[address+16]=slot; fx_nor[address+17]=slot^255;
    fx_nor[address+18]=0; fx_nor[address+19]=255;
    fx_seal(address,20);
}
static void fx_reset(void)
{
    memset(fx_nor,0xff,sizeof fx_nor);
    fx_marker(RV8_MARKER_A,0,0);
    memset(fx_nor,0x37,0x20000);
    memset(fx_nor+0xc0000,0x65,0x40000);
    memset(fx_nor+0x102000,0x83,sizeof fx_nor-0x102000);
    memcpy(fx_before,fx_nor,sizeof fx_nor);
    fx_programs=fx_erases=fx_reads=fx_calls=fx_stops=0;
    fx_flags=0; fx_flag_address=UINT32_MAX; fx_fail_op=255; fx_bad_readback=0;
    fx_key_count=fx_key_index=0; fx_capturing=fx_carrier=false; fx_tick=0;
    fx_last_text=0;
}
static bool fx_writable(uint32_t address,unsigned size)
{
    unsigned off=(address-RV8_SLOT_BASE)&(RV8_SLOT_SIZE-1u);
    return address>=RV8_SLOT_BASE && address<0xc0000u && size &&
        off>=RV8_SECTOR_SIZE && size<=RV8_SLOT_SIZE-off;
}
static int32_t fx_flash(uint8_t op,uint32_t address,void *buffer,uint16_t size)
{
    ++fx_calls;
    assert(!fx_capturing);
    if (op==fx_fail_op) return APP_FLASH_ERROR;
    if (op==APP_FLASH_INFO) {
        app_flash_info_t info={0x200000,0,0x17000,4096,256};
        assert(address==0 && size==sizeof info && buffer);
        memcpy(buffer,&info,sizeof info); return 0;
    }
    if (op==APP_FLASH_SECTOR_FLAGS) {
        assert(!(address&4095u) && !buffer && !size);
        return address==fx_flag_address?fx_flags:0;
    }
    if (op==APP_FLASH_READ) {
        assert(size && size<=256 && address+size<=sizeof fx_nor && buffer);
        memcpy(buffer,fx_nor+address,size); ++fx_reads;
        if (fx_bad_readback && (fx_programs || fx_erases) && address>=0x40000 && address<0xc0000)
            ((uint8_t *)buffer)[0]^=1;
        return 0;
    }
    assert(fx_writable(address,op==APP_FLASH_ERASE?4096:size));
    if (op==APP_FLASH_ERASE) {
        assert(!(address&4095u) && !buffer && !size);
        assert(fx_erases<128);
        fx_erase_addresses[fx_erases++]=address;
        memset(fx_nor+address,0xff,4096); return 0;
    }
    assert(op==APP_FLASH_PROGRAM && size && size<=256 && !(address&255u));
    assert(buffer);
    for (unsigned i=0;i<size;++i) {
        assert(fx_nor[address+i]==0xff);
        fx_nor[address+i]&=((uint8_t *)buffer)[i];
    }
    ++fx_programs;
    return 0;
}
void recorder_v8_host_stopped(void) { ++fx_stops; longjmp(fx_trap,1); }
static void fx_display(void) {}
static void fx_print(const char *text,uint8_t x,uint8_t end,uint8_t line)
{
    (void)x; (void)end; (void)line; fx_last_text=text;
}
static void fx_blit(uint8_t count) { assert(count==8); }
static void fx_push(uint8_t key,bool carrier)
{
    assert(fx_key_count<256);
    fx_keys[fx_key_count].key=key; fx_keys[fx_key_count++].carrier=carrier;
}
static uint8_t fx_key(void)
{
    assert(!fx_capturing && !fx_stops);
    if (fx_key_index==fx_key_count) return APP_KEY_EXIT;
    fx_carrier=fx_keys[fx_key_index].carrier;
    return fx_keys[fx_key_index++].key;
}
static void fx_delay(uint32_t ms) { fx_tick+=ms*48000u; }
static uint32_t fx_clock(void) { uint32_t t=fx_tick; fx_tick+=500; return t; }
static uint32_t fx_stack(void) { return 4000; }
static void fx_backlight(void) {}
static void fx_neighbors(unsigned first,unsigned last)
{
    assert(!memcmp(fx_nor,fx_before,0x40000));
    assert(!memcmp(fx_nor+0xc0000,fx_before+0xc0000,sizeof fx_nor-0xc0000));
    for (unsigned slot=1;slot<=4;++slot) {
        uint32_t b=(slot+1u)<<17;
        assert(!memcmp(fx_nor+b,fx_before+b,4096));
        if (slot<first || slot>last) assert(!memcmp(fx_nor+b,fx_before+b,0x20000));
    }
}
static app_api_t fx_api(void)
{
    app_api_t a={0};
    a.abi_major=1; a.api_level=5; a.api_size=sizeof a;
    a.sys_edition="Fusion"; a.sys_version="F4HWN v8.0.0";
    a.flash_ctl=fx_flash; a.display_clear=fx_display; a.print_bold=fx_print;
    a.blit_page=fx_blit; a.get_key=fx_key; a.delay_ms=fx_delay;
    a.cycles_48mhz=fx_clock; a.sys_stack_free_now=fx_stack; a.backlight_on=fx_backlight;
    return a;
}
static void fx_manifest(unsigned slot,unsigned count)
{
    uint32_t b=(slot+1u)<<17;
    uint32_t words[]={RB_MANIFEST_MAGIC,RB_VERSION,b,b+RB_DATA_OFFSET,RB_STRIDE,RB_CLIPS,RB_RATE,RB_CODEC};
    memcpy(fx_nor+b+RB_MANIFEST_OFFSET,words,sizeof words);
    fx_seal(b+RB_MANIFEST_OFFSET,32); fx_nor[b+RB_SEAL_OFFSET]=RB_COMMIT;
    for (unsigned i=0;i<count;++i) {
        uint32_t e=b+RB_DATA_OFFSET+i*RB_STRIDE;
        memset(fx_nor+e,(unsigned char)(0x21+i),RB_PAYLOAD_BYTES);
        uint32_t meta[]={RB_META_MAGIC,RB_VERSION,i+1,RB_SAMPLES,RB_RATE,RB_PAYLOAD_BYTES,14500000,
            ~fx_crc(UINT32_MAX,fx_nor+e,RB_PAYLOAD_BYTES)};
        memcpy(fx_nor+e+RB_META_OFFSET,meta,sizeof meta);
        fx_seal(e+RB_META_OFFSET,32); fx_nor[e+RB_COMMIT_OFFSET]=RB_COMMIT;
    }
}
#endif
