#define REC_PREFIX pg_write
#include "leaf_support.h"
#include "recorder_paged.h"
typedef union { uint32_t w[64]; uint8_t b[256]; } write_page_t;

static bool program(rec_state_t *s,uint32_t off,const uint8_t *data,unsigned n)
{
    write_page_t p;
    s->detail=(uint16_t)off;
    uint32_t addr=rec_base(s)+off;
    if (!recorder_v8_flash_read(&s->flash,addr,p.b,sizeof p) || !rec_erased(p.b,0,sizeof p)) return false;
    if (!recorder_v8_flash_program(&s->flash,addr,data,n)) return false;
    if (!recorder_v8_flash_read(&s->flash,addr,p.b,sizeof p) || !rec_erased(p.b,n,sizeof p))
        recorder_v8_flash_stop(s->api);
    for (unsigned i=0;i<n;++i) if (p.b[i]!=data[i]) recorder_v8_flash_stop(s->api);
    return true;
}
static bool seal(rec_state_t *s,uint32_t off,write_page_t *p,unsigned length)
{
    p->w[length/4u]=~rec_crc(UINT32_MAX,p->b,length);
    static const uint8_t commit=RB_COMMIT;
    return program(s,off,p->b,length+4u) && program(s,off+256,&commit,1);
}
LEAF_ENTRY unsigned REC_LEAF_ENTRY(rec_state_t *s)
{
    write_page_t p;
    const app_api_t *a=s->api;
    rec_replace_status(a,"SAVING"); a->blit_page(8);
    s->error=ERR_PROGRAM; s->detail=s->next;
    if (s->job==JOB_APPEND) {
        uint8_t modulation;
        if (s->next>=RB_CLIPS) return rec_failed(s,LEAF_RECORD_UI);
        if (rec_receive(a,&modulation)!=s->frequency || modulation!=s->modulation) {
            s->error=ERR_TUNING;
            return rec_failed(s,LEAF_RECORD_UI);
        }
        uint32_t off=RB_DATA_OFFSET+s->next*RB_STRIDE;
        if (!recorder_v8_flash_blank(&s->flash,rec_base(s)+off,RB_STRIDE)) return rec_failed(s,LEAF_RECORD_UI);
        for (unsigned n=0;n<RB_PAYLOAD_BYTES;n+=256)
            if (!program(s,off+n,s->audio+n,256)) return rec_failed(s,LEAF_RECORD_UI);
        p.w[0]=RB_META_MAGIC4; p.w[1]=RB_VERSION4; p.w[2]=s->next+1u;
        p.w[3]=RB_SAMPLES; p.w[4]=(uint32_t)s->rate*1000u; p.w[5]=RB_PAYLOAD_BYTES;
        p.w[6]=s->frequency; p.w[7]=~rec_crc(UINT32_MAX,s->audio,RB_PAYLOAD_BYTES);
        p.w[8]=s->modulation;
        if (!seal(s,off+RB_META_OFFSET,&p,RB_META_CRC4)) return rec_failed(s,LEAF_RECORD_UI);
        if (++s->next<RB_CLIPS) return LEAF_RECORD_UI;
        if (s->slot==s->last) { s->phase=PH_FULL; return LEAF_RECORD_UI; }
        ++s->slot; s->next=0; s->job=JOB_NEXT_SLOT;
        return LEAF_GUARD;
    }
    p.w[0]=RB_MANIFEST_MAGIC4; p.w[1]=RB_VERSION4; p.w[2]=rec_base(s);
    p.w[3]=rec_base(s)+RB_DATA_OFFSET; p.w[4]=RB_STRIDE; p.w[5]=RB_CLIPS;
    p.w[6]=(uint32_t)s->rate*1000u; p.w[7]=RB_CODEC;
    if (!seal(s,RB_MANIFEST_OFFSET,&p,RB_MANIFEST_CRC)) return rec_failed(s,LEAF_RECORD_UI);
    s->phase=s->job==JOB_PREPARE?PH_IDLE:PH_ARMED;
    return LEAF_RECORD_UI;
}

#include "../src/recorder_v8_flash.c"
#include "../src/recorder_v8_guard.c"
