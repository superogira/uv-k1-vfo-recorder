#ifndef T5_RECORD_H
#define T5_RECORD_H

/* T5 on-flash format and read-only validation. No write authorization is
 * implied by a valid marker history, blank slot, or successfully loaded clip. */
#include "app_api.h"

#define T5_SLOT_BASE       0x080000u
#define T5_SLOT_SIZE       0x020000u
#define T5_SECTOR_SIZE     4096u
#define T5_BLOCK_SIZE      256u
#define T5_MARKER_A        0x100000u
#define T5_MARKER_B        0x101000u
#define T5_META_ADDR       0x081000u
#define T5_META_SIZE       64u
#define T5_PAYLOAD_ADDR    0x081100u
#define T5_PAYLOAD_SIZE    2048u
#define T5_COMMIT_ADDR     0x081900u
#define T5_COMMIT_VALUE    0xa5u

/* Metadata: ten little-endian u32 fields, then 24 erased bytes. */
#define T5_MAGIC           0x31355256u /* ASCII VR51 */
#define T5_VERSION         1u
#define T5_SAMPLES         4096u
#define T5_RATE            8000u
#define T5_MODE            0u           /* FM */
#define T5_MAX_PP          4095u
#define T5_OFF_MAGIC       0u
#define T5_OFF_VERSION     4u
#define T5_OFF_SAMPLES     8u
#define T5_OFF_RATE        12u
#define T5_OFF_LENGTH      16u
#define T5_OFF_FREQ        20u
#define T5_OFF_PP          24u
#define T5_OFF_MODE        28u
#define T5_OFF_PAYLOAD_CRC 32u
#define T5_OFF_META_CRC    36u          /* CRC covers bytes 0..35 */
#define T5_OFF_RESERVED    40u          /* bytes 40..63 must be FF */

typedef struct {
    uint32_t freq_10hz;
    uint32_t pp;
    uint32_t payload_crc32;
} t5_metadata_t; /* Decoded variable metadata, not an on-flash struct. */

/* IEEE reflected CRC-32, compatible with zlib.crc32. */
uint32_t t5_crc32(const uint8_t *data, size_t len);

#ifdef LIBRARY_FIXED
/* Only the fixed Library supplies this bounded, cancel-aware transport. */
typedef struct {
    const app_api_t *api;
    bool cancelled, failed;
    uint8_t pages;
} library_reader_t;
bool library_read_page(library_reader_t *reader, uint32_t addr, uint8_t *out);
bool library_erased(const uint8_t *p, unsigned n);
bool library_erased_range(library_reader_t *reader, uint8_t *scratch,
                          uint32_t start, uint32_t end);
bool t5_load(library_reader_t *reader, uint8_t *scratch, uint8_t *clip,
             t5_metadata_t *metadata);
#else
/* All three readers require a 256-byte, at least 4-byte-aligned scratch
 * buffer, distinct from their outputs. Only sys_storage_read is used. They
 * assume stable flash contents and cannot detect all faults of its void API.
 * On success, live receives the newest marker's firmware slot (not bank).
 * On failure, live is unchanged. */
bool t5_check_markers(const app_api_t *api, uint8_t *scratch, uint8_t *live);
bool t5_blank(const app_api_t *api, uint8_t *scratch);

/* clip must have room for T5_PAYLOAD_SIZE bytes (no alignment required).
 * Only a true result makes clip usable. Metadata is assigned on success only;
 * on failure discard clip, which may have been partially overwritten. */
bool t5_load(const app_api_t *api, uint8_t *scratch, uint8_t *clip,
             t5_metadata_t *metadata);
#endif

#endif
