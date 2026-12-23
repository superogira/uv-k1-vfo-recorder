#define REC_PREFIX pg_load
#include "leaf_support.h"
#include "recorder_storage.h"

LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    if (s->next>=s->count || !rec_load(s,s->next)) return rec_failed(s,LEAF_LIBRARY_UI);
    return LEAF_PLAY;
}

#include "../src/recorder_v8_flash.c"
#include "../src/recorder_v8_guard.c"
