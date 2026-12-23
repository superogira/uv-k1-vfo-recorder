#ifndef RECORDER_PAGED_STORAGE_H
#define RECORDER_PAGED_STORAGE_H
#include "recorder_paged.h"
typedef union { uint32_t w[64]; uint8_t b[256]; } rec_page_t;
static inline bool rec_page(rec_state_t *s,uint32_t addr,rec_page_t *p)
{
    return recorder_v8_flash_read(&s->flash,addr,p->b,sizeof *p);
}
static inline bool rec_sealed(const rec_page_t *p,unsigned length)
{
    return p->w[length/4u]==~rec_crc(UINT32_MAX,p->b,length) && rec_erased(p->b,length+4u,256);
}
static inline bool rec_commit(rec_state_t *s,uint32_t addr)
{
    rec_page_t p;
    return rec_page(s,addr,&p) && p.b[0]==RB_COMMIT && rec_erased(p.b,1,256);
}
static inline bool rec_manifest(rec_state_t *s)
{
    rec_page_t p;
    uint32_t base=rec_base(s);
    if (!recorder_v8_flash_blank(&s->flash,base,RV8_SECTOR_SIZE) ||
        !rec_page(s,base+RB_MANIFEST_OFFSET,&p)) return false;
    unsigned version=p.w[1];
    if ((version!=RB_VERSION && version!=RB_VERSION4) ||
        p.w[0]!=(version==RB_VERSION?RB_MANIFEST_MAGIC:RB_MANIFEST_MAGIC4) ||
        p.w[2]!=base || p.w[3]!=base+RB_DATA_OFFSET ||
        p.w[4]!=RB_STRIDE || p.w[5]!=RB_CLIPS || !rec_rate_khz(p.w[6]) ||
        p.w[7]!=RB_CODEC || !rec_sealed(&p,RB_MANIFEST_CRC)) return false;
    unsigned rate=rec_rate_khz(p.w[6]);
    if (!rec_commit(s,base+RB_SEAL_OFFSET) ||
        !recorder_v8_flash_blank(&s->flash,base+0x1200,0xe00)) return false;
    s->rate=(uint8_t)rate;
    s->version=(uint8_t)version;
    return true;
}
/* A validated chunk is loaded into the root buffer before any audio starts. */
static inline bool rec_load(rec_state_t *s,unsigned index)
{
    rec_page_t p;
    uint32_t addr=rec_base(s)+RB_DATA_OFFSET+index*RB_STRIDE;
    unsigned length=s->version==RB_VERSION?RB_META_CRC:RB_META_CRC4;
    if (index>=RB_CLIPS || !rec_page(s,addr+RB_META_OFFSET,&p) ||
        p.w[0]!=(s->version==RB_VERSION?RB_META_MAGIC:RB_META_MAGIC4) ||
        p.w[1]!=s->version || p.w[2]!=index+1u ||
        p.w[3]!=RB_SAMPLES || p.w[4]!=(uint32_t)s->rate*1000u || !rec_rate_khz(p.w[4]) ||
        p.w[5]!=RB_PAYLOAD_BYTES || p.w[6]-1u>=RB_FREQ_LIMIT-1u ||
        !rec_sealed(&p,length)) return false;
    unsigned modulation=s->version==RB_VERSION?RB_MOD_FM:p.w[8];
    if (modulation>RB_MOD_AM) return false;
    uint32_t expected=p.w[7],frequency=p.w[6];
    if (!rec_commit(s,addr+RB_COMMIT_OFFSET) ||
        !recorder_v8_flash_read(&s->flash,addr,s->audio,RB_PAYLOAD_BYTES) ||
        ~rec_crc(UINT32_MAX,s->audio,RB_PAYLOAD_BYTES)!=expected) return false;
    s->frequency=frequency;
    s->checksum=expected;
    s->modulation=(uint8_t)modulation;
    return true;
}
#endif
