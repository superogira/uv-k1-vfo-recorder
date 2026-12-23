#include "recorder_v8_flash.h"
#include "recorder_burst_format.h"

typedef union { uint32_t w[RV8_PAGE_SIZE/4u]; uint8_t b[RV8_PAGE_SIZE]; } page_t;

static uint32_t crc(uint32_t c,const uint8_t *p,unsigned n)
{
    while (n--) {
        c^=*p++;
        for (unsigned i=0;i<8u;++i) c=(c>>1)^(0xedb88320u&(0u-(c&1u)));
    }
    return c;
}

static bool erased(const page_t *p,unsigned start)
{
    for (unsigned i=start;i<RV8_PAGE_SIZE;++i) if (p->b[i]!=0xffu) return false;
    return true;
}

static bool sealed(const page_t *p,unsigned length)
{
    return p->w[length/4u]==~crc(UINT32_MAX,p->b,length) && erased(p,length+4u);
}

bool recorder_v8_flash_blank(recorder_v8_flash_t *f,uint32_t address,uint32_t size)
{
    page_t p;
    if ((address & (RV8_PAGE_SIZE-1u)) || (size & (RV8_PAGE_SIZE-1u))) return false;
    for (uint32_t off=0;off<size;off+=RV8_PAGE_SIZE)
        if (!recorder_v8_flash_read(f,address+off,p.b,sizeof p) || !erased(&p,0)) return false;
    return true;
}

static int marker(recorder_v8_flash_t *f,uint32_t address,uint32_t *generation)
{
    page_t p;
    if (!recorder_v8_flash_read(f,address,p.b,sizeof p)) return -1;
    *generation=0;
    int slot=255;
    if (!erased(&p,0)) {
        slot=p.b[16];
        if (p.w[0]!=0x33504d46u || p.w[2]-1u>=0x1d800u || slot>=5 ||
            (slot^p.b[17])!=255 || p.b[18]>=5 || (p.b[18]^p.b[19])!=255 ||
            p.w[5]!=~crc(UINT32_MAX,p.b,20) || !erased(&p,24)) return -1;
        *generation=p.w[1];
    }
    for (unsigned off=RV8_PAGE_SIZE;off<RV8_SECTOR_SIZE;off+=RV8_PAGE_SIZE)
        if (!recorder_v8_flash_read(f,address+off,p.b,sizeof p) || !erased(&p,0)) return -1;
    return slot;
}

bool recorder_v8_flash_slot_safe(recorder_v8_flash_t *f,unsigned slot)
{
    if (slot-1u>=RV8_SLOT_COUNT) return false;
    uint32_t base=RV8_SLOT_BASE+(slot-1u)*RV8_SLOT_SIZE;
    uint32_t ga=0,gb=0;
    int sa=marker(f,RV8_MARKER_A,&ga),sb=marker(f,RV8_MARKER_B,&gb);
    if (sa<0 || sa==255 || sb<0 || sa==(int)slot || sb==(int)slot) return false;
    if (sb==255 ? (ga || sa) : !((!sb && gb-ga==1u) || (!sa && ga-gb==1u))) return false;
    return recorder_v8_flash_blank(f,base,RV8_SECTOR_SIZE) &&
           recorder_v8_flash_range_safe(f,base+RV8_SECTOR_SIZE,RV8_SLOT_SIZE-RV8_SECTOR_SIZE);
}

static bool committed(recorder_v8_flash_t *f,uint32_t address)
{
    page_t p;
    return recorder_v8_flash_read(f,address,p.b,sizeof p) && p.b[0]==RB_COMMIT && erased(&p,1);
}

/* Destructive Clear requires a recognized layout and a dense valid prefix. */
bool recorder_v8_flash_slot_owned(recorder_v8_flash_t *f,unsigned slot)
{
    if (!recorder_v8_flash_slot_safe(f,slot)) return false;
    uint32_t base=RV8_SLOT_BASE+(slot-1u)*RV8_SLOT_SIZE;
    page_t p;
    if (!recorder_v8_flash_read(f,base+RB_MANIFEST_OFFSET,p.b,sizeof p)) return false;
    uint32_t version=p.w[1],rate=p.w[6];
    if ((version!=RB_VERSION && version!=RB_VERSION4) ||
        p.w[0]!=(version==RB_VERSION?RB_MANIFEST_MAGIC:RB_MANIFEST_MAGIC4) || p.w[2]!=base ||
        p.w[3]!=base+RB_DATA_OFFSET || p.w[4]!=RB_STRIDE || p.w[5]!=RB_CLIPS ||
        (rate!=4000u && rate!=6000u && rate!=8000u) || p.w[7]!=RB_CODEC ||
        !sealed(&p,RB_MANIFEST_CRC) ||
        !committed(f,base+RB_SEAL_OFFSET) ||
        !recorder_v8_flash_blank(f,base+RB_SEAL_OFFSET+RV8_PAGE_SIZE,
                                 RB_DATA_OFFSET-RB_SEAL_OFFSET-RV8_PAGE_SIZE)) return false;
    bool empty=false;
    for (unsigned i=0;i<RB_CLIPS;++i) {
        uint32_t address=base+RB_DATA_OFFSET+i*RB_STRIDE;
        if (!recorder_v8_flash_read(f,address+RB_META_OFFSET,p.b,sizeof p)) return false;
        if (erased(&p,0)) {
            empty=true;
            if (!recorder_v8_flash_blank(f,address,RB_STRIDE)) return false;
            continue;
        }
        unsigned length=version==RB_VERSION?RB_META_CRC:RB_META_CRC4;
        if (empty || p.w[0]!=(version==RB_VERSION?RB_META_MAGIC:RB_META_MAGIC4) ||
            p.w[1]!=version || p.w[2]!=i+1u ||
            p.w[3]!=RB_SAMPLES || p.w[4]!=rate || p.w[5]!=RB_PAYLOAD_BYTES ||
            p.w[6]-1u>=RB_FREQ_LIMIT-1u || !sealed(&p,length) ||
            (version==RB_VERSION4 && p.w[8]>RB_MOD_AM) ||
            !committed(f,address+RB_COMMIT_OFFSET)) return false;
        uint32_t want=p.w[7],c=UINT32_MAX;
        for (unsigned off=0;off<RB_PAYLOAD_BYTES;off+=RV8_PAGE_SIZE) {
            if (!recorder_v8_flash_read(f,address+off,p.b,sizeof p)) return false;
            c=crc(c,p.b,sizeof p);
        }
        if (~c!=want) return false;
    }
    return true;
}
