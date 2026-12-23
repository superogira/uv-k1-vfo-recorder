#ifndef RECORDER_STORE_H
#define RECORDER_STORE_H

#include "app_api.h"

/* S4 only. End addresses are exclusive. No region is authorized for writes
 * by the observations in this API. Slot 3 and the FMP3 sectors are out of scope. */
#define RS_SLOT_BASE          0xA0000u
#define RS_SLOT_END           0xC0000u
#define RS_PAGE_SIZE          0x100u
#define RS_MANIFEST_ADDR      0xA1000u
#define RS_MANIFEST_COMMIT    0xA1100u
#define RS_DESCRIPTOR_BASE    0xA1200u
#define RS_DESCRIPTOR_STRIDE  0x200u
#define RS_INTENT_OFFSET      0u
#define RS_META_OFFSET        0x100u
#define RS_PAYLOAD_BASE       0xA2000u
#define RS_EXTENT_SIZE        0x4000u
#define RS_EXTENT_COUNT       7u
#define RS_COMMIT_OFFSET      0x3F00u /* relative to payload base of each extent */
#define RS_TAIL_BASE          0xBE000u
#define RS_PAYLOAD_MAX        16000u
#define RS_COMMIT_VALUE       0xA5u
#define RS_SCRATCH_SIZE       (2u * RS_PAGE_SIZE)

/* Wire fields are u32 little-endian. CRCs are IEEE reflected CRC-32
 * (initial/final XOR FFFFFFFF). Unspecified bytes must be erased (FF).
 * Manifest and its commit each occupy their own page. Each clip likewise
 * uses separate pages for intent, metadata and commit; no format operation
 * requires programming a page twice. A commit page contains only the exact
 * A5 byte at offset zero. The index is zero-based; sequence is index+1.
 * Payload is raw IMA ADPCM at 8 kHz, predictor/index initially zero, low
 * nibble first. For odd samples the unused final high nibble must be zero. */
#define RS_VERSION            1u
#define RS_CODEC              1u /* IMA ADPCM */
#define RS_MODE               0u /* FM */
#define RS_RATE               8000u
#define RS_FREQ_LIMIT         130000000u /* exclusive, units of 10 Hz */
#define RS_MAX_PP             4095u
#define RS_CRC32_INIT         UINT32_C(0xffffffff)
#define RS_MANIFEST_MAGIC     UINT32_C(0x314d5256) /* VRM1 */
#define RS_MANIFEST_SIZE      64u
#define RS_MANIFEST_CRC_OFF   40u
/* Manifest words before CRC: magic, version, extent count, absolute descriptor
 * base, descriptor stride, absolute payload base, extent size, payload max,
 * sample rate, codec. */
#define RS_INTENT_MAGIC       UINT32_C(0x31495256) /* VRI1 */
#define RS_INTENT_SIZE        16u
#define RS_INTENT_CRC_OFF     12u
/* Intent words before CRC: magic, version, sequence. */
#define RS_META_MAGIC         UINT32_C(0x31435256) /* VRC1 */
#define RS_META_SIZE          64u
#define RS_META_CRC_OFF       40u
/* Metadata words before CRC: magic, version, sequence, samples, sample rate,
 * payload bytes (ceil(samples/2)), frequency in 10 Hz, ADC span (0..4095),
 * mode, payload CRC. Every wire CRC covers all bytes before its field. */

typedef struct {
    uint32_t samples;
    uint32_t payload_bytes;
    uint32_t freq_10hz;
    uint32_t pp;
    uint32_t payload_crc32;
} rs_metadata_t;

typedef struct {
    _Alignas(4) uint8_t page[RS_PAGE_SIZE];
    uint8_t verify[RS_PAGE_SIZE];
} rs_scratch_t;

typedef enum {
    RS_SLOT_UNKNOWN = 0,
    RS_SLOT_ERASED,
    RS_SLOT_OCCUPIED /* recognized committed recorder format */
} rs_slot_state_t;

typedef enum {
    RS_EXTENT_UNKNOWN = 0,
    RS_EXTENT_ERASED,
    RS_EXTENT_OCCUPIED, /* recognized intent, no exact commit; not reusable */
    RS_EXTENT_VALID /* committed metadata and erased gaps; CRC deferred */
} rs_extent_state_t;

typedef struct {
    rs_slot_state_t state;
    rs_extent_state_t extent[RS_EXTENT_COUNT];
    rs_metadata_t clip[RS_EXTENT_COUNT]; /* only when extent == RS_EXTENT_VALID */
    unsigned next_index; /* first unused extent, or RS_EXTENT_COUNT if full/unknown */
} rs_directory_t;

/* Address helpers return zero for invalid extent indices. */
uint32_t rs_descriptor_addr(unsigned index);
uint32_t rs_payload_addr(unsigned index);

uint32_t rs_crc32_update(uint32_t running, const uint8_t *data, size_t len);
uint32_t rs_crc32(const uint8_t *data, size_t len);

/* Pure RAM serialization, not flash operations. Commit is not part of these
 * buffers. On false, pack_intent and pack_metadata leave output untouched. */
void rs_pack_manifest(uint8_t out[RS_MANIFEST_SIZE]);
bool rs_pack_intent(unsigned index, uint8_t out[RS_INTENT_SIZE]);
bool rs_pack_metadata(unsigned index, const rs_metadata_t *m,
                      uint8_t out[RS_META_SIZE]);

#ifdef LIBRARY_FIXED
#include "t5_record.h"
#define RS_FIXED_FIRST_SLOT 0x40000u
#define RS_FIXED_SLOT_SIZE  (RS_SLOT_END - RS_SLOT_BASE)
#define RS_FIXED_SLOT_COUNT 4u
/* Committed-only view for the fixed clip player. The caller selects the
 * base of S1 through S4 and checks its anchors before loading a clip. */
bool rs_fixed_anchors(library_reader_t *reader, uint8_t *page, uint32_t slot);
bool rs_fixed_load(library_reader_t *reader, uint8_t *page, uint32_t slot,
                   unsigned index, uint8_t *clip, t5_metadata_t *out);
#else
/* Readers require distinct, aligned scratch and output, and stable flash
 * contents during and between calls. Only sys_storage_read is used. The void
 * read API cannot report hardware faults; repeated matching but wrong data is
 * not detectable in general. Neither an erased slot nor a next_index is
 * ownership evidence. Firmware marker policy belongs to a separate writer.
 * With valid slot anchors, a damaged extent/history blocks next_index but
 * does not hide independently valid descriptors. List only RS_EXTENT_VALID. */
rs_slot_state_t rs_scan(const app_api_t *api, rs_scratch_t *scratch,
                        rs_directory_t *out);

/* Recheck the slot anchors and the selected descriptor/extent; stream the
 * complete payload CRC before playback. Output changes only on success. */
bool rs_validate_clip(const app_api_t *api, rs_scratch_t *scratch, unsigned index,
                      rs_metadata_t *out);

/* For playback after rs_validate_clip, read the next page with comparison.
 * offset is payload-relative and page-aligned. On success scratch->page has
 * *length useful bytes. Neither output is usable if false is returned. */
bool rs_read_payload_page(const app_api_t *api, rs_scratch_t *scratch,
                          unsigned index, const rs_metadata_t *m,
                          uint32_t offset, uint32_t *length);
#endif

#endif
