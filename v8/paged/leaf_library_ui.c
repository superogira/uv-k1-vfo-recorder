#include "recorder_paged.h"

LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    const app_api_t *a=s->api;
    for (;;) {
        if (s->phase==PH_SELECT && !s->rate) {
            s->job=JOB_BROWSE;
            a->display_clear(); rec_line(a,"Library",0); rec_slot_line(s);
            rec_line(a,"READING SLOT",4); a->blit_page(8);
            return LEAF_SCAN;
        }
        a->display_clear();
        if (s->rate && s->count) rec_frequency(s,s->frequency,s->modulation==RB_MOD_AM?"AM":"FM");
        else rec_line(a,"Recorder",0);
        rec_tiny(a,"Library",0,18);
        if (s->rate) rec_rate_label(s);
        rec_progress(s,s->next,s->count);
        const char *text=s->phase==PH_FAILED?"INVALID DATA":s->phase==PH_EMPTY?"NO CLIP":s->phase==PH_DONE?"PLAY OK":s->phase==PH_PLAY_NEXT?"PLAYING":"READY";
        rec_line(a,text,4);
        char gain[]={(char)('0'+s->gain),'x',0}; rec_tiny(a,s->gain==8?"LOUD 8x":gain,88,44);
        rec_tiny(a,s->phase==PH_PLAY_NEXT?"MENU Stop   F Gain":"UP/DN Slot  M Play  F Gain",0,50);
        a->blit_page(8);
        uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT) { s->previous=key; return LEAF_HOME; }
        bool edge=s->previous==APP_KEY_INVALID;
        bool playing=s->phase==PH_PLAY_NEXT;
        if (edge) {
            if (key==APP_KEY_F) s->gain=s->gain==8?1:s->gain<<1;
            else if (key==APP_KEY_MENU) {
                s->previous=key;
                if (playing) { s->phase=PH_SELECT; continue; }
                s->next=s->count=0; s->job=JOB_APPEND;
                a->display_clear(); rec_line(a,"VERIFY RECORDING",3); a->blit_page(8);
                return LEAF_SCAN;
            } else if (!playing && (key==APP_KEY_UP || key==APP_KEY_DOWN)) {
                if (key==APP_KEY_UP) s->slot=s->slot==4?1:s->slot+1;
                else s->slot=s->slot==1?4:s->slot-1;
                s->phase=PH_SELECT; s->count=s->next=s->rate=0;
            }
        }
        s->previous=key;
        if (playing) return LEAF_LOAD;
        a->delay_ms(40);
    }
}
