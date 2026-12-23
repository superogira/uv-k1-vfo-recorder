#define REC_PREFIX pg_erase
#include "leaf_support.h"
#include "recorder_paged.h"

LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    bool clear=s->job==JOB_CLEAR;
    unsigned first=clear?s->slot:s->first,last=clear?s->slot:s->last;
    const app_api_t *a=s->api;
    s->error=ERR_ERASE; s->detail=0;
    a->display_clear(); rec_line(a,clear?"Clear recording":"Prepare recording",0);
    rec_line(a,"CLEARING",4); rec_tiny(a,"Please wait",0,50); a->blit_page(8);
    for (unsigned slot=first;slot<=last;++slot) {
        char label[]={'S',(char)('0'+slot),0}; rec_line(a,label,2); a->blit_page(8);
        uint32_t base=(slot+1u)<<17;
        for (unsigned i=0;i<31u;++i) {
            unsigned sector=i==30u?1u:i+2u;
            uint32_t addr=base+sector*RV8_SECTOR_SIZE;
            if (!recorder_v8_flash_erase_sector(&s->flash,addr))
                return rec_failed(s,clear?LEAF_CLEAR_UI:LEAF_RECORD_UI);
            if (!recorder_v8_flash_blank(&s->flash,addr,RV8_SECTOR_SIZE))
                recorder_v8_flash_stop(a);
        }
    }
    if (clear) { s->phase=PH_DONE; return LEAF_CLEAR_UI; }
    s->slot=s->first;
    s->next=0;
    return LEAF_WRITE;
}

#include "../src/recorder_v8_flash.c"
#include "../src/recorder_v8_guard.c"
