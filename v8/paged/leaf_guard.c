#define REC_PREFIX pg_guard
#include "leaf_support.h"
#include "recorder_paged.h"

LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    unsigned first=s->job==JOB_PREPARE?s->first:s->slot;
    unsigned last=s->job==JOB_PREPARE?s->last:s->slot;
    unsigned ui=s->job==JOB_CLEAR?LEAF_CLEAR_UI:LEAF_RECORD_UI;
    s->error=ERR_SLOT;
    for (unsigned slot=first;slot<=last;++slot) {
        s->detail=(uint16_t)slot;
        if (!recorder_v8_flash_slot_safe(&s->flash,slot)) return rec_failed(s,ui);
    }
    s->error=ERR_NONE; s->detail=0;
    if (s->job==JOB_CLEAR) return LEAF_SCAN;
    if (s->job==JOB_PREPARE) return LEAF_ERASE;
    return LEAF_WRITE;
}

#include "../src/recorder_v8_flash.c"
#include "../src/recorder_v8_guard.c"
