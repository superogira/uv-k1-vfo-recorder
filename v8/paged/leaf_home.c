#define REC_PREFIX pg_home
#include "leaf_support.h"
#include "recorder_paged.h"

LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    const app_api_t *a=s->api;
    if (!rec_equal(a->sys_edition,"Fusion") || !rec_equal(a->sys_version,"F4HWN v8.0.0") ||
        !a->flash_ctl || !a->rx_freq || !a->beam_get || !a->bk_read ||
        !a->audio_path || !a->set_af || !a->af_capture_open || !a->af_capture_close ||
        !a->cycles_48mhz || !a->draw_frequency || !a->uidivmod ||
        !a->print_tiny || !a->rssi_dbm || !a->fb ||
        !recorder_v8_flash_open(&s->flash,a)) {
        a->display_clear(); rec_line(a,"V8 API/FLASH?",0); a->blit_page(8);
        while (a->get_key()!=APP_KEY_EXIT) a->delay_ms(40);
        return LEAF_EXIT;
    }
    static const char *items[]={"Record","Library","Clear"};
    for (;;) {
        a->display_clear();
        rec_line(a,"Rx Recorder",0);
        for (unsigned x=0;x<128u;++x) a->fb[1][x]|=0x10u;
        for (unsigned i=0;i<3;++i) {
            a->print_bold(i==s->menu?">":" ",0,0,(uint8_t)(2+i));
            a->print_bold(items[i],16,0,(uint8_t)(2+i));
        }
        rec_tiny(a,"UP/DN Select   MENU Open",0,50); a->blit_page(8);
        uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT) return LEAF_EXIT;
        if (s->previous==APP_KEY_INVALID) {
            if (key==APP_KEY_UP) s->menu=s->menu?s->menu-1u:2u;
            else if (key==APP_KEY_DOWN) s->menu=s->menu==2u?0u:s->menu+1u;
            else if (key==APP_KEY_MENU) {
                s->previous=key;
                s->phase=PH_SELECT;
                if (!s->menu) {
                    s->rate=s->record_rate;
                    s->slot=s->first;
                    s->next=0;
                } else if (s->menu==1u) {
                    s->rate=0; s->count=0; s->next=0;
                }
                return LEAF_RECORD_UI+s->menu;
            }
        }
        s->previous=key;
        a->delay_ms(40);
    }
}

#include "../src/recorder_v8_flash.c"
#include "../src/recorder_v8_guard.c"
