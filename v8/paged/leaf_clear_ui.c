#include "recorder_paged.h"

LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    const app_api_t *a=s->api;
    for (;;) {
        a->display_clear(); rec_line(a,"Clear recording",0);
        rec_slot_line(s);
        const char *text=s->phase==PH_CONFIRM?"ERASE SLOT?":s->phase==PH_DONE?"CLEARED":s->phase==PH_FAILED?"BLOCKED":"SELECT FW. SLOT";
        rec_line(a,text,4);
        rec_tiny(a,s->phase==PH_CONFIRM?"MENU Confirm erase":"UP/DN Slot   * Clear",0,50);
        a->blit_page(8);
        uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT && s->previous!=APP_KEY_EXIT) {
            s->previous=key;
            if (s->phase!=PH_CONFIRM) return LEAF_HOME;
            s->phase=PH_SELECT;
        } else if (s->previous==APP_KEY_INVALID) {
            if (s->phase!=PH_CONFIRM && key==APP_KEY_UP) { s->slot=s->slot==4?1:s->slot+1; s->phase=PH_SELECT; }
            else if (s->phase!=PH_CONFIRM && key==APP_KEY_DOWN) { s->slot=s->slot==1?4:s->slot-1; s->phase=PH_SELECT; }
            else if (key==APP_KEY_STAR) s->phase=PH_CONFIRM;
            else if (s->phase==PH_CONFIRM && key==APP_KEY_MENU) {
                s->previous=key; s->job=JOB_CLEAR;
                a->display_clear(); rec_line(a,"VERIFY SLOT",0); a->blit_page(8);
                return LEAF_GUARD;
            }
        }
        s->previous=key;
        a->delay_ms(40);
    }
}
