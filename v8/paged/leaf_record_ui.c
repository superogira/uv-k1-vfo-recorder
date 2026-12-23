#include "recorder_paged.h"

LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    static const uint8_t ranges[]={0x11,0x12,0x13,0x14,0x22,0x23,0x24,0x33,0x34,0x44};
    static const char *states[]={"SELECT FW. SLOT","ERASE RANGE?","PAUSED","ARM / WAIT","FULL","STOP","DONE"};
    static const char *errors[]={"STOP","FM/AM ONLY","ADC CLOCK","ADC MODE","ADC BUSY",
        "DAC BUSY","AF OPEN","ADC SAMPLE","CAP TIME","VFO CHANGED",
        "SLOT CHECK","WRITE CHECK","ERASE CHECK"};
    const app_api_t *a=s->api;
    for (;;) {
        app_beam_channel_t ch;
        ch.modulation=255; a->beam_get(&ch);
        const char *mod=ch.modulation==0?"FM":ch.modulation==1?"AM":ch.modulation==2?"USB":"?";
        a->display_clear(); rec_frequency(s,a->rx_freq(),mod);
        char range[]={'S',(char)('0'+s->first),'-','S',(char)('0'+s->last),0};
        rec_tiny(a,range,0,18); rec_tiny(a,"Record",44,18);
        rec_rate_label(s); rec_progress(s,s->next,RB_CLIPS);
        rec_line(a,s->phase==PH_FAILED?errors[s->error]:states[s->phase],4);
        const char *hint="";
        if (s->phase==PH_FAILED) {
            char value[11]; *a->append_u32(value,s->detail)=0;
            rec_tiny(a,value,0,44);
        } else {
            rec_signal(s);
            if (s->phase==PH_SELECT) hint="UP/DN Slots  F Rate  M OK";
            else if (s->phase==PH_CONFIRM) hint="MENU Erase range  F Cancel";
            else if (s->phase==PH_IDLE) hint="F Arm";
            else if (s->phase==PH_ARMED) hint="F Pause";
        }
        rec_tiny(a,hint,0,50);
        a->blit_page(8);
        uint8_t key=a->get_key();
        if (key==APP_KEY_EXIT) { s->previous=key; return LEAF_HOME; }
        if (s->previous==APP_KEY_INVALID) {
            if (s->phase==PH_SELECT && (key==APP_KEY_UP || key==APP_KEY_DOWN)) {
                if (key==APP_KEY_UP) s->range=s->range==9u?0u:s->range+1u;
                else s->range=s->range?s->range-1u:9u;
                s->first=ranges[s->range]>>4; s->last=ranges[s->range]&15;
                s->slot=s->first;
            } else if (key==APP_KEY_MENU && s->phase==PH_SELECT) s->phase=PH_CONFIRM;
            else if (key==APP_KEY_MENU && s->phase==PH_CONFIRM) {
                s->previous=key;
                s->error=ERR_MODULATION; s->detail=0;
                if (!rec_receive(a,&s->modulation)) return rec_failed(s,LEAF_RECORD_UI);
                s->error=ERR_NONE;
                s->slot=s->first; s->next=0; s->job=JOB_PREPARE;
                a->display_clear(); rec_line(a,"CHECK RANGE",3); a->blit_page(8);
                return LEAF_GUARD;
            } else if (key==APP_KEY_F) {
                if (s->phase==PH_SELECT) {
                    s->rate=s->rate==8u?4u:s->rate+2u;
                    s->record_rate=s->rate;
                } else if (s->phase==PH_CONFIRM) s->phase=PH_SELECT;
                else if (s->phase==PH_IDLE) s->phase=PH_ARMED;
                else if (s->phase==PH_ARMED) s->phase=PH_IDLE;
            }
        }
        s->previous=key;
        if (s->phase==PH_ARMED && (a->bk_read(0x0c)&2u)) return LEAF_CAPTURE;
        a->delay_ms(40);
    }
}
