#include "recorder_v8_flash.h"

#define MIN_STACK 1600u

enum { SEL, CONFIRM, CLEARING, DONE, FAILED };
static void draw(const app_api_t *a,unsigned state,unsigned slot)
{
    static const char *title[]={"SELECT","CLEAR SLOT?","CLEARING","CLEARED","BLOCKED"};
    char label[]={'S',(char)('0'+slot),0};
    a->display_clear();
    a->print_bold("Rec. Clear v8",0,127,0);
    a->print_bold(label,0,127,2);
    a->print_bold(title[state],0,127,3);
    a->print_bold(state==CONFIRM?"MENU ERASE":"U/D SLOT * CLEAR",0,127,5);
    a->print_bold("EXIT CANCEL/BACK",0,127,6);
    a->blit_page(8);
}

static bool erase_slot(recorder_v8_flash_t *f,unsigned slot)
{
    if (!recorder_v8_flash_slot_owned(f,slot)) return false;
    uint32_t base=RV8_SLOT_BASE+(slot-1u)*RV8_SLOT_SIZE;
    /* Keep the manifest until the thirty data sectors have been verified. */
    for (unsigned i=0;i<31u;++i) {
        unsigned sector=i==30u?1u:i+2u;
        uint32_t addr=base+sector*RV8_SECTOR_SIZE;
        if (!recorder_v8_flash_erase_sector(f,addr)) return false;
        if (!recorder_v8_flash_blank(f,addr,RV8_SECTOR_SIZE))
            recorder_v8_flash_stop(f->api);
    }
    return true;
}

static bool equal(const char *a,const char *b)
{
    if (!a) return false;
    while (*a==*b) { if (!*b) return true; ++a; ++b; }
    return false;
}

__attribute__((section(".text.entry"),used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major!=APP_ABI_MAJOR || a->api_level<APP_API_FLASH ||
        a->api_size<offsetof(app_api_t,flash_ctl)+sizeof a->flash_ctl || !a->flash_ctl ||
        !a->display_clear || !a->print_bold || !a->blit_page || !a->get_key ||
        !a->delay_ms || !a->sys_stack_free_now ||
        !equal(a->sys_edition,"Fusion") || !equal(a->sys_version,"F4HWN v8.0.0") ||
        a->sys_stack_free_now()<MIN_STACK) return;
    recorder_v8_flash_t f;
    if (!recorder_v8_flash_open(&f,a)) return;
    unsigned slot=4,state=SEL;
    uint8_t prev=a->get_key();
    if (prev==APP_KEY_EXIT) return;
    draw(a,state,slot);
    for (;;) {
        uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT) {
            if (state!=CONFIRM) return;
            state=SEL;
            draw(a,state,slot);
        } else if (prev==APP_KEY_INVALID) {
            if (state==SEL && key==APP_KEY_UP) slot=slot==4u?1u:slot+1u;
            else if (state==SEL && key==APP_KEY_DOWN) slot=slot==1u?4u:slot-1u;
            else if (state==SEL && key==APP_KEY_STAR) state=CONFIRM;
            else if (state==CONFIRM && key==APP_KEY_MENU) {
                draw(a,CLEARING,slot);
                state=erase_slot(&f,slot)?DONE:FAILED;
            }
            draw(a,state,slot);
            if (state==DONE || state==FAILED) {
                a->delay_ms(1500u);
                return;
            }
        }
        prev=key;
        a->delay_ms(40u);
    }
}
