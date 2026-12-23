#define REC_PREFIX pg_scan
#include "leaf_support.h"
#include "recorder_storage.h"

LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    bool clear=s->job==JOB_CLEAR;
    unsigned ui=clear?LEAF_CLEAR_UI:LEAF_LIBRARY_UI;
    s->count=0; s->next=0;
    if (!rec_manifest(s)) {
        s->rate=0;
        if (!clear && recorder_v8_flash_blank(&s->flash,rec_base(s),RV8_SLOT_SIZE)) {
            s->phase=PH_EMPTY;
            return LEAF_LIBRARY_UI;
        }
        return rec_failed(s,ui);
    }
    bool tail=false;
    uint32_t first_frequency=0;
    for (unsigned i=0;i<RB_CLIPS;++i) {
        if (s->api->get_key()==APP_KEY_EXIT) { s->previous=APP_KEY_EXIT; return LEAF_HOME; }
        if (rec_load(s,i)) {
            if (tail) return rec_failed(s,ui);
            if (!s->count) first_frequency=s->frequency;
            ++s->count;
        } else {
            uint32_t addr=rec_base(s)+RB_DATA_OFFSET+i*RB_STRIDE;
            rec_page_t metadata;
            if (!rec_page(s,addr+RB_META_OFFSET,&metadata)) return rec_failed(s,ui);
            if (metadata.w[0]==RB_META_MAGIC && rec_sealed(&metadata) &&
                metadata.w[4]!=(uint32_t)s->rate*1000u && rec_commit(s,addr+RB_COMMIT_OFFSET))
                return rec_failed(s,ui);
            if (clear) {
                if (!recorder_v8_flash_blank(&s->flash,addr,RB_STRIDE)) return rec_failed(s,ui);
            } else if (tail && rec_commit(s,addr+RB_COMMIT_OFFSET)) return rec_failed(s,ui);
            tail=true;
        }
    }
    if (clear) return LEAF_ERASE;
    s->next=0;
    if (!s->count) { s->phase=PH_EMPTY; return LEAF_LIBRARY_UI; }
    s->frequency=first_frequency;
    if (s->job==JOB_BROWSE) { s->phase=PH_IDLE; return LEAF_LIBRARY_UI; }
    return LEAF_LOAD;
}

#include "../src/recorder_v8_flash.c"
#include "../src/recorder_v8_guard.c"
