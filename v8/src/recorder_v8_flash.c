#include "recorder_v8_flash.h"

static bool data_range(uint32_t address, unsigned size)
{
    if (!size || address < RV8_SLOT_BASE ||
        address >= RV8_SLOT_BASE + RV8_SLOT_COUNT * RV8_SLOT_SIZE) return false;
    uint32_t offset = (address - RV8_SLOT_BASE) & (RV8_SLOT_SIZE - 1u);
    return offset >= RV8_SECTOR_SIZE && size <= RV8_SLOT_SIZE - offset;
}

static bool readable(uint32_t address, unsigned size)
{
    if (!size) return false;
    if (address >= RV8_SLOT_BASE && address < RV8_SLOT_BASE + RV8_SLOT_COUNT * RV8_SLOT_SIZE)
        return size <= RV8_SLOT_BASE + RV8_SLOT_COUNT * RV8_SLOT_SIZE - address;
    return address >= RV8_MARKER_A && address < RV8_MARKER_END &&
           size <= RV8_MARKER_END - address;
}

void recorder_v8_flash_stop(const app_api_t *a)
{
    a->display_clear();
    a->print_bold("FLASH! REBOOT",0,127,0);
    a->blit_page(8);
#ifdef HOST_TEST
    extern void recorder_v8_host_stopped(void);
    recorder_v8_host_stopped();
#endif
    for (;;) __asm volatile("" ::: "memory");
}

bool recorder_v8_flash_open(recorder_v8_flash_t *f, const app_api_t *api)
{
    if (!f) return false;
    f->api = 0;
    if (!api || api->abi_major != APP_ABI_MAJOR || api->api_level < APP_API_FLASH ||
        api->api_size < offsetof(app_api_t, flash_ctl) + sizeof api->flash_ctl ||
        !api->flash_ctl) return false;
    app_flash_info_t info;
    volatile uint8_t *bytes=(volatile uint8_t *)&info;
    for (unsigned i=0;i<sizeof info;++i) bytes[i]=0;
    if (api->flash_ctl(APP_FLASH_INFO, 0, &info, sizeof info) != APP_FLASH_OK ||
        info.size != 0x200000u || info.sector_size != RV8_SECTOR_SIZE ||
        info.chunk_max != RV8_PAGE_SIZE) return false;
    f->info = info;
    f->api = api;
    return true;
}

bool recorder_v8_flash_read(recorder_v8_flash_t *f, uint32_t address,
                            void *buffer, unsigned size)
{
    if (!f || !f->api || !buffer || !readable(address,size)) return false;
    while (size) {
        unsigned n = size > RV8_PAGE_SIZE ? RV8_PAGE_SIZE : size;
        if (f->api->flash_ctl(APP_FLASH_READ,address,buffer,(uint16_t)n) != APP_FLASH_OK)
            return false;
        address += n;
        buffer = (uint8_t *)buffer + n;
        size -= n;
    }
    return true;
}

bool recorder_v8_flash_sector_safe(recorder_v8_flash_t *f, uint32_t address)
{
    if (!f || !f->api || (address & (RV8_SECTOR_SIZE-1u)) ||
        !data_range(address,RV8_SECTOR_SIZE)) return false;
    int32_t flags = f->api->flash_ctl(APP_FLASH_SECTOR_FLAGS,address,0,0);
    return flags == 0;
}

bool recorder_v8_flash_range_safe(recorder_v8_flash_t *f, uint32_t address,
                                  uint32_t size)
{
    if ((address & (RV8_SECTOR_SIZE-1u)) || (size & (RV8_SECTOR_SIZE-1u)) ||
        !data_range(address,size)) return false;
    for (uint32_t p=address; p<address+size; p+=RV8_SECTOR_SIZE)
        if (!recorder_v8_flash_sector_safe(f,p)) return false;
    return true;
}

bool recorder_v8_flash_program(recorder_v8_flash_t *f, uint32_t address,
                               const void *buffer, unsigned size)
{
    if (!buffer || size>RV8_PAGE_SIZE || (address & (RV8_PAGE_SIZE-1u)) ||
        !data_range(address,size) ||
        !recorder_v8_flash_sector_safe(f,address & ~(RV8_SECTOR_SIZE-1u))) return false;
    if (f->api->flash_ctl(APP_FLASH_PROGRAM,address,(void *)buffer,(uint16_t)size) != APP_FLASH_OK)
        recorder_v8_flash_stop(f->api);
    return true;
}

bool recorder_v8_flash_erase_sector(recorder_v8_flash_t *f, uint32_t address)
{
    if (!recorder_v8_flash_sector_safe(f,address)) return false;
    if (f->api->flash_ctl(APP_FLASH_ERASE,address,0,0) != APP_FLASH_OK)
        recorder_v8_flash_stop(f->api);
    return true;
}
