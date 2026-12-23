#include <stddef.h>

/* Freestanding builds may emit these for structure copies and initialization. */
__attribute__((used,externally_visible))
void *memcpy(void *destination,const void *source,size_t count)
{
    unsigned char *out=destination;
    const unsigned char *in=source;
    for (size_t i=0;i<count;++i) out[i]=in[i];
    return destination;
}

__attribute__((used,externally_visible))
void *memset(void *destination,int value,size_t count)
{
    unsigned char *out=destination;
    for (size_t i=0;i<count;++i) out[i]=(unsigned char)value;
    return destination;
}
