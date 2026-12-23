/* Host-only controller test with the same RAM NOR model as the wire tests.
 * Capture page delivery is simulated here and tested separately in capture tests. */
#define main wire_transport_test_main
#include "test_recorder_wire.c"
#undef main
#include "recorder_capture.h"
#include "recorder_store.h"
#include <setjmp.h>
extern void app_main(const app_api_t *);
static jmp_buf stopped;
static unsigned keys, scenario, runs, draws, nresident, at_trigger;
static int outcome;
static void safe(void) { assert(!selected && !wel && !busy); }
static void clear_display(void) { safe(); ++draws; }
static void print_bold(const char *s, uint8_t a, uint8_t b, uint8_t c) { (void)s; (void)a; (void)b; (void)c; safe(); }
static void print_tiny(const char *s, uint8_t a, uint8_t b, bool c, bool d) { (void)s; (void)a; (void)b; (void)c; (void)d; safe(); }
static uint8_t get_key(void) { static const uint8_t seq[] = { APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_INVALID, APP_KEY_MENU, APP_KEY_INVALID, APP_KEY_F, APP_KEY_INVALID, APP_KEY_F, APP_KEY_EXIT }; safe(); return seq[keys < sizeof seq ? keys++ : sizeof seq - 1]; }
static void delay(uint32_t t) { (void)t; safe(); }
static void read_resident(uint32_t addr, void *buf, uint32_t len)
{
    safe();
    ++nresident;
    if (nresident == 1 && (scenario == 5u || scenario == 6u)) {
        /* A short resident read: test ordinary mismatch separately from a
         * mismatch that also leaves the SPI state unsafe for loader exit. */
        memcpy(buf, at(addr, len), len - 1u);
        guard_bad = scenario == 6u;
    } else memcpy(buf, at(addr, len), len);
}
static uint32_t stack_free(void) { return 4096u; }
static uint32_t frequency(void) { safe(); return 14550000u; }
static uint16_t sql(uint8_t reg) { safe(); assert(reg == 0x0c); at_trigger = nresident; return runs ? 0u : 2u; }
static void beam(app_beam_channel_t *ch) { safe(); ch->modulation = scenario == 2u; }
static void af(uint8_t m) { (void)m; }
static void audio(bool on) { (void)on; }
void recorder_record_host_blocked(void) { outcome = 1; longjmp(stopped, 1); }
const recorder_capture_page_t *recorder_capture_peek(const recorder_capture_t *c) { return c->ready ? &c->pages[c->tail] : NULL; }
void recorder_capture_release(recorder_capture_t *c) { assert(c->ready); c->tail ^= 1; --c->ready; }
recorder_capture_result_t recorder_capture_run(recorder_capture_t *c, const app_api_t *a, const uint16_t *steps, const int8_t *indices, const recorder_capture_config_t *cfg) {
    (void)a; (void)steps; (void)indices;
    assert(cfg->clip_limit >= 1 && cfg->listen);
    assert(at_trigger && nresident == at_trigger); /* no full survey at carrier onset */
    ++runs;
    c->tail = 0; c->ready = 0; c->clip_count = 0; c->total_samples = 0;
    unsigned clips = cfg->clip_limit >= 2 ? 2 : 1;
    for (unsigned clip = 0; clip < clips; ++clip) {
        unsigned pages = clip == 0 && clips > 1 ? 63 : 2;
        for (unsigned j = 0; j < pages; ++j) {
            recorder_capture_page_t *p = &c->pages[c->tail];
            memset(p, 0, sizeof *p); memset(p->data, 0x44, sizeof p->data);
            p->clip = (uint16_t)clip; p->offset = (uint16_t)(256*j); p->bytes = 256;
            if (j == pages-1) {
                p->bytes = pages == 63 ? 128 : 17; p->samples = (uint16_t)((p->offset+p->bytes)*2u); p->pp = 123u;
                ++c->clip_count; c->total_samples += p->samples;
            }
            c->ready = 1;
            if (scenario == 3 && j == 0) { assert(cfg->step(cfg->ctx, p, 5000) & REC_CAPTURE_BUS_HELD); assert(cfg->quiesce(cfg->ctx, true) & REC_CAPTURE_STEP_FAULT); c->ready=0; return REC_CAPTURE_TIMING; }
            if (clip == clips-1 && j == pages-1) break; /* force post-close drain */
            for (unsigned i = 0; i < 400; ++i) {
                uint8_t flags = cfg->step(cfg->ctx, p, 5000);
                assert(!(flags & REC_CAPTURE_STEP_FAULT));
                if (flags & REC_CAPTURE_RELEASE) { recorder_capture_release(c); break; }
                tick += 6000;
            }
            assert(!c->ready && !wel && !busy && !selected);
            assert(*at(0xa5f00,1) == 0xff); /* no commit during capture */
        }
    }
    assert(cfg->quiesce(cfg->ctx, false) == 0);
    return REC_CAPTURE_OK;
}
static void put32(uint8_t *p, uint32_t v) { for(unsigned i=0;i<4;i++) {p[i]=v;v>>=8;} }
static void mark(unsigned m, unsigned gen, uint8_t slot) { uint8_t *p=marker+4096*m; memcpy(p,"FMP3",4); put32(p+4,gen); put32(p+8,0x1d800); put32(p+12,0xabcdefab); p[16]=slot;p[17]=(uint8_t)~slot;p[18]=3;p[19]=(uint8_t)~3;put32(p+20,rs_crc32(p,20)); }
static app_api_t api(void) { return (app_api_t){ .abi_major=APP_ABI_MAJOR, .api_level=APP_API_LEVEL,.api_size=sizeof(app_api_t),.sys_edition="Fusion",.sys_version="F4HWN v7.0.0",.sys_build_commit="f6f34cbc",.sys_stack_free_now=stack_free,.display_clear=clear_display,.print_bold=print_bold,.print_tiny=print_tiny,.blit_full=clear_display,.get_key=get_key,.delay_ms=delay,.backlight_on=clear_display,.sys_storage_read=read_resident,.rx_freq=frequency,.beam_get=beam,.bk_read=sql,.cycles_48mhz=clock_now,.audio_path=audio,.set_af=af,.af_capture_open=clear_display,.af_capture_close=clear_display }; }
int main(void)
{
    app_api_t a = api();
    rs_scratch_t s;
    rs_directory_t d;
    for (scenario = 0; scenario < 7; ++scenario) {
        (void)reset();
        keys = runs = draws = nresident = at_trigger = 0;
        outcome = 0;
        mark(0, 0, scenario == 1 ? 4 : 0);
        if (scenario == 1) mark(1, 1, 0);
        if (scenario == 4) foreign = true;
        if (!setjmp(stopped)) app_main(&a);
        assert(outcome == (scenario == 6));
        if (scenario == 0) {
            assert(runs == 1 && rs_scan(&a, &s, &d) == RS_SLOT_OCCUPIED);
            assert(d.next_index == 2);
            assert(d.extent[0] == RS_EXTENT_VALID && d.extent[1] == RS_EXTENT_VALID);
            assert(rs_validate_clip(&a, &s, 0, &d.clip[0]) &&
                   d.clip[0].samples == 32000 && d.clip[0].pp == 123);
            assert(rs_validate_clip(&a, &s, 1, &d.clip[1]) && d.clip[1].samples == 546);
        } else if (scenario == 3) {
            assert(runs == 1 && pp == 2 && *at(0xa5f00, 1) == 255);
        } else {
            assert(!pp && !runs);
            if (scenario >= 5) assert(nresident == 1);
        }
    }
    puts("record control model scenarios OK");
    return 0;
}
