#ifndef VFOREC_HW_H
#define VFOREC_HW_H

#include "adpcm.h"
#include "app_api.h"

/* Hardware-level services for PY32F071 + PY25Q16 + PA4 ADC audio.
 * All flash mutations enforce flash_write_allowed() before touching SPI2. */

bool     hw_flash_erase_sector(const app_api_t *api, uint32_t addr,
                               uint8_t start_slot, uint8_t end_slot, uint8_t empty_mask);
bool     hw_flash_program(const app_api_t *api, uint32_t addr, const uint8_t *data, uint16_t len,
                          uint8_t start_slot, uint8_t end_slot, uint8_t empty_mask);
void     hw_capture_start(const app_api_t *api, uint16_t *ring, uint16_t samples);
uint16_t hw_capture_pos(uint16_t samples);
void     hw_capture_stop(const app_api_t *api);

#endif
