#include "recorder_paged.h"

#ifndef REC_LEAF_VMA
#define REC_LEAF_VMA 0x20000d00u
#endif
#define REC_MIN_STACK 1280u

static rec_state_t state;

static void message(const app_api_t *a,const char *text,unsigned free_bytes)
{
    a->display_clear();
    rec_line(a,"Rx Recorder",0);
    rec_line(a,text,2);
    char value[11];
    char *end=a->append_u32(value,free_bytes);
    *end=0;
    rec_line(a,"Free stack bytes",3);
    rec_line(a,value,4);
    rec_line(a,"Need 1280 bytes",6);
    a->blit_page(8);
    while (a->get_key()!=APP_KEY_EXIT) a->delay_ms(40);
}

__attribute__((section(".text.entry"),used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major!=1 || a->api_level<5 || a->api_size<sizeof *a ||
        !a->leaf_load || !a->display_clear || !a->print_bold || !a->blit_page ||
        !a->get_key || !a->delay_ms || !a->sys_stack_free_now || !a->append_u32) return;
    unsigned available=a->sys_stack_free_now();
    if (available<REC_MIN_STACK) { message(a,"LOW RAM",available); return; }
    state.api=a;
    state.slot=4;
    state.gain=1;
    state.rate=state.record_rate=4;
    state.range=9;
    state.first=state.last=4;
    state.phase=PH_SELECT;
    state.previous=a->get_key();
    if (state.previous==APP_KEY_EXIT) return;
    unsigned leaf=LEAF_HOME;
    while (leaf!=LEAF_EXIT) {
        if (leaf>=LEAF_COUNT || !a->leaf_load((uint8_t)leaf)) {
            message(a,"LEAF LOAD FAILED",a->sys_stack_free_now());
            return;
        }
        unsigned previous_leaf=leaf;
#ifdef HOST_TEST
        extern unsigned recorder_host_leaf(unsigned,rec_state_t *);
        leaf=recorder_host_leaf(leaf,&state);
#else
        unsigned (*entry)(rec_state_t *)=(void *)(uintptr_t)(REC_LEAF_VMA|1u);
        leaf=entry(&state);
#endif
        if (leaf==LEAF_HOME && previous_leaf!=LEAF_HOME) {
            while (a->get_key()!=APP_KEY_INVALID) a->delay_ms(40);
            state.previous=APP_KEY_INVALID;
        }
    }
}
