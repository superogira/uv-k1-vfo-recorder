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
    uint8_t first_modulation=RB_MOD_FM;
    for (unsigned i=0;i<RB_CLIPS;++i) {
        if (s->api->get_key()==APP_KEY_EXIT) { s->previous=APP_KEY_EXIT; return LEAF_HOME; }
        if (rec_load(s,i)) {
            if (tail) return rec_failed(s,ui);
            if (!s->count) { first_frequency=s->frequency; first_modulation=s->modulation; }
            ++s->count;
        } else {
            uint32_t addr=rec_base(s)+RB_DATA_OFFSET+i*RB_STRIDE;
            /* A committed chunk must validate even at the end of a slot. */
            if (rec_commit(s,addr+RB_COMMIT_OFFSET)) return rec_failed(s,ui);
            if (clear) {
                if (!recorder_v8_flash_blank(&s->flash,addr,RB_STRIDE)) return rec_failed(s,ui);
            }
            tail=true;
        }
    }
    if (clear) return LEAF_ERASE;
    s->next=0;
    if (!s->count) { s->phase=PH_EMPTY; return LEAF_LIBRARY_UI; }
    s->frequency=first_frequency;
    s->modulation=first_modulation;
    if (s->job==JOB_BROWSE) { s->phase=PH_IDLE; return LEAF_LIBRARY_UI; }
    return LEAF_LOAD;
}

#include "../src/recorder_v8_flash.c"
#include "../src/recorder_v8_guard.c"
