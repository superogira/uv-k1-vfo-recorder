#ifndef RECORDER_PAGED_H
#define RECORDER_PAGED_H
#include "recorder_v8_flash.h"
#include "recorder_burst_format.h"

/* The root owns this state for every leaf. Leaves have no persistent data. */
typedef struct {
    const app_api_t *api;
    recorder_v8_flash_t flash;
    uint32_t frequency;
    uint32_t checksum;
    uint16_t next;
    uint16_t count;
    uint8_t menu,slot,first,last,range,gain,phase,job,previous,error;
    uint8_t rate,record_rate,version,modulation;
    uint16_t detail;
    _Alignas(4) uint8_t audio[RB_PAYLOAD_BYTES];
} rec_state_t;

enum {
    LEAF_HOME, LEAF_RECORD_UI, LEAF_LIBRARY_UI, LEAF_CLEAR_UI,
    LEAF_GUARD, LEAF_ERASE, LEAF_WRITE, LEAF_CAPTURE,
    LEAF_SCAN, LEAF_LOAD, LEAF_PLAY, LEAF_COUNT, LEAF_EXIT=255
};
enum { PH_SELECT, PH_CONFIRM, PH_IDLE, PH_ARMED, PH_FULL, PH_FAILED,
       PH_DONE, PH_PLAY_NEXT, PH_EMPTY };
enum { JOB_PREPARE, JOB_APPEND, JOB_NEXT_SLOT, JOB_CLEAR, JOB_BROWSE };
enum { ERR_NONE, ERR_MODULATION, ERR_ADC_CLOCK, ERR_ADC_MODE, ERR_ADC_BUSY,
       ERR_DAC, ERR_AF_OPEN, ERR_ADC_SAMPLE, ERR_CAPTURE_TIME, ERR_TUNING,
       ERR_SLOT, ERR_PROGRAM, ERR_ERASE };

#ifndef REC_LEAF_ENTRY
#define REC_LEAF_ENTRY rec_leaf_entry
#endif
#define LEAF_ENTRY __attribute__((section(".text.entry"),used))

static inline unsigned rec_failed(rec_state_t *s,unsigned ui)
{
    s->phase=PH_FAILED;
    return ui;
}
static inline uint32_t rec_base(const rec_state_t *s)
{
    return (s->slot+1u)<<17;
}
static inline bool rec_erased(const uint8_t *p,unsigned start,unsigned end)
{
    for (unsigned i=start;i<end;++i) if (p[i]!=255) return false;
    return true;
}
static inline uint32_t rec_crc(uint32_t c,const uint8_t *p,unsigned n)
{
    while (n--) {
        c^=*p++;
        for (unsigned i=0;i<8;++i) c=(c>>1)^(0xedb88320u&(0u-(c&1u)));
    }
    return c;
}
static inline bool rec_equal(const char *a,const char *b)
{
    if (!a) return false;
    while (*a && *a==*b) { ++a; ++b; }
    return *a==*b;
}
static inline void rec_line(const app_api_t *a,const char *text,unsigned line)
{
    a->print_bold(text,0,127,(uint8_t)line);
}
static inline void rec_replace_status(const app_api_t *a,const char *text)
{
    /* Drawing a space can leave pixels from the previous status behind. */
    volatile uint8_t *row=a->fb[4];
    for (unsigned x=0;x<128u;++x) row[x]=0;
    rec_line(a,text,4);
}

static inline void rec_slot_line(rec_state_t *s)
{
    char slot[]={'S',(char)('0'+s->slot),0};
    rec_line(s->api,slot,2);
}
static inline unsigned rec_rate_khz(uint32_t rate)
{
    return rate==4000u?4u:rate==6000u?6u:rate==8000u?8u:0u;
}
static inline uint32_t rec_period(const rec_state_t *s)
{
    return s->rate==6u?8000u:s->rate==8u?6000u:12000u;
}
static inline void rec_tiny(const app_api_t *a,const char *text,unsigned x,unsigned y)
{
    a->print_tiny(text,(uint8_t)x,(uint8_t)y,false,true);
}
static inline void rec_rate_label(rec_state_t *s)
{
    char rate[]={(char)('0'+s->rate),'k','H','z',0};
    rec_tiny(s->api,rate,104,18);
}
static inline void rec_frequency(rec_state_t *s,uint32_t frequency,const char *modulation)
{
    s->api->draw_frequency(frequency,0,0);
    rec_tiny(s->api,modulation,103,8);
}
static inline void rec_progress(rec_state_t *s,unsigned index,unsigned total)
{
    char text[24];
    text[0]='S'; text[1]=(char)('0'+s->slot); text[2]=' ';
    char *end=s->api->append_u32(text+3,index);
    *end++='/'; end=s->api->append_u32(end,total); *end=0;
    rec_tiny(s->api,text,0,26);
}
static inline void rec_signal(rec_state_t *s)
{
    int value=s->api->rssi_dbm();
    char text[16]; char *end=text;
    if (value<0) { *end++='-'; value=-value; }
    end=s->api->append_u32(end,(uint32_t)value);
    *end++='d'; *end++='B'; *end++='m'; *end=0;
    unsigned width=(unsigned)(end-text)*4u;
    if (width<=32u) rec_tiny(s->api,text,128u-width,0);
    else rec_tiny(s->api,"--dBm",108,0);
}

static inline uint32_t rec_receive(const app_api_t *a,uint8_t *modulation)
{
    app_beam_channel_t ch;
    ch.modulation=255;
    a->beam_get(&ch);
    *modulation=ch.modulation;
    uint32_t f=a->rx_freq();
    return ch.modulation<=RB_MOD_AM && f && f<RB_FREQ_LIMIT?f:0;
}
#endif
