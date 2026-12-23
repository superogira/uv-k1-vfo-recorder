#ifndef RECORDER_V8_FLASH_H
#define RECORDER_V8_FLASH_H

#include <stdbool.h>
#include <stdint.h>
#include "app_api.h"

#define RV8_SLOT_BASE 0x040000u
#define RV8_SLOT_SIZE 0x020000u
#define RV8_SLOT_COUNT 4u
#define RV8_SECTOR_SIZE 0x1000u
#define RV8_PAGE_SIZE 0x100u
#define RV8_MARKER_A 0x100000u
#define RV8_MARKER_B 0x101000u
#define RV8_MARKER_END 0x102000u

typedef struct {
    const app_api_t *api;
    app_flash_info_t info;
} recorder_v8_flash_t;

bool recorder_v8_flash_open(recorder_v8_flash_t *f, const app_api_t *api);
bool recorder_v8_flash_read(recorder_v8_flash_t *f, uint32_t address,
                            void *buffer, unsigned size);
bool recorder_v8_flash_program(recorder_v8_flash_t *f, uint32_t address,
                               const void *buffer, unsigned size);
bool recorder_v8_flash_erase_sector(recorder_v8_flash_t *f, uint32_t address);
bool recorder_v8_flash_sector_safe(recorder_v8_flash_t *f, uint32_t address);
bool recorder_v8_flash_range_safe(recorder_v8_flash_t *f, uint32_t address,
                                  uint32_t size);

bool recorder_v8_flash_slot_safe(recorder_v8_flash_t *f, unsigned slot);
bool recorder_v8_flash_slot_owned(recorder_v8_flash_t *f, unsigned slot);
bool recorder_v8_flash_blank(recorder_v8_flash_t *f, uint32_t address, uint32_t size);
_Noreturn void recorder_v8_flash_stop(const app_api_t *api);

#endif
