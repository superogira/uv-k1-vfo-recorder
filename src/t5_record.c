/* Read-only checks of the fixed T5 record and Fusion v7.0.0 FMP3 history. */
#include "t5_record.h"
#if defined(LIBRARY_FULL_DRAFT) || defined(LIBRARY_FIXED)
#include "recorder_store.h"
#endif
#ifdef LIBRARY_FIXED
typedef library_reader_t read_source_t;
#define erased library_erased
#define erased_range library_erased_range
#define READ_BLOCK(a, addr, buf) library_read_page(a, addr, buf)
#elif defined(LIBRARY_FULL_DRAFT)
typedef const app_api_t read_source_t;
#else
typedef const app_api_t read_source_t;
#define t5_read_block read_block
#define t5_verify_prefix verify_prefix
#endif
#ifndef LIBRARY_FIXED
#define READ_BLOCK(a, addr, buf) (t5_read_block(a, addr, buf), true)
#endif

#define MARKER_MAGIC 0x33504d46u /* FMP3 */
#define MARKER_SIZE 24u
#define FW_IMAGE_MAX 0x1d800u
#define FW_SLOT_COUNT 5u
#define RECORD_SLOT 3u

static uint32_t le32(const uint8_t *p)
{
#if (defined(LIBRARY_FULL_DRAFT) || defined(LIBRARY_FIXED)) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint32_t v;
    __builtin_memcpy(&v, __builtin_assume_aligned(p, 4), sizeof v);
    return v;
#else
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
#endif
}

uint32_t t5_crc32(const uint8_t *data, size_t len)
{
#if defined(LIBRARY_FULL_DRAFT) || defined(LIBRARY_FIXED)
    return rs_crc32(data, len);
#else
    uint32_t crc = 0xffffffffu;
    while (len--) {
        crc ^= *data++;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
#endif
}

static bool readable(read_source_t *a, const uint8_t *scratch)
{
#ifdef LIBRARY_FIXED
    return a && scratch && ((uintptr_t)scratch & 3u) == 0u;
#else
    return scratch && ((uintptr_t)scratch & 3u) == 0u && a &&
           a->abi_major == APP_ABI_MAJOR && a->api_level >= 2u &&
           a->api_size >= offsetof(app_api_t, sys_storage_read) + sizeof a->sys_storage_read &&
           a->sys_storage_read;
#endif
}

#ifndef LIBRARY_FIXED
static
#endif
bool erased(const uint8_t *p, unsigned n)
{
    while (n--)
        if (*p++ != 0xffu) return false;
    return true;
}

#ifndef LIBRARY_FIXED
#ifndef LIBRARY_FULL_DRAFT
static
#endif
void t5_read_block(const app_api_t *a, uint32_t addr, uint8_t *buf)
{
    /* The void read API cannot report a short copy. For FF tests, unread
     * bytes must remain non-FF, not whatever the previous read left behind. */
    for (unsigned i = 0; i < T5_BLOCK_SIZE; ++i)
        ((volatile uint8_t *)buf)[i] = 0;
    a->sys_storage_read(addr, buf, T5_BLOCK_SIZE);
}
#endif

#ifndef LIBRARY_FIXED
static
#endif
bool erased_range(read_source_t *a, uint8_t *buf, uint32_t start, uint32_t end)
{
    for (; start < end; start += T5_BLOCK_SIZE) {
        if (!READ_BLOCK(a, start, buf) || !erased(buf, T5_BLOCK_SIZE)) return false;
    }
    return true;
}

/* Verify a first read already in buf. Save the arbitrary data prefix and
 * prefill its second read with the complement of those exact bytes. An unread
 * byte in the second read then cannot match. Both reads must agree, including
 * the erased tail (if any). A complete but erroneous repeated response is not
 * detectable by this comparison alone. No extra aligned DMA buffer needed. */
#ifndef LIBRARY_FULL_DRAFT
static
#endif
bool t5_verify_prefix(read_source_t *a, uint32_t addr, uint8_t *buf,
                          uint8_t *out, unsigned n)
{
    if (!erased(buf + n, T5_BLOCK_SIZE - n)) return false;
#ifdef LIBRARY_FIXED
    for (unsigned i = 0; i < n; ++i) out[i] = buf[i];
    if (!library_read_page(a, addr, buf)) return false;
#else
    for (unsigned i = 0; i < n; ++i) {
        out[i] = buf[i];
        ((volatile uint8_t *)buf)[i] = (uint8_t)~out[i];
    }
    for (unsigned i = n; i < T5_BLOCK_SIZE; ++i)
        ((volatile uint8_t *)buf)[i] = 0;
    a->sys_storage_read(addr, buf, T5_BLOCK_SIZE);
#endif
    for (unsigned i = 0; i < n; ++i)
        if (buf[i] != out[i]) return false;
    return erased(buf + n, T5_BLOCK_SIZE - n);
}

typedef enum { BAD_MARKER, ERASED_MARKER, VALID_MARKER } marker_kind_t;

static marker_kind_t read_marker(read_source_t *a, uint32_t addr, uint8_t *buf,
                                 uint32_t *generation, uint8_t *slot)
{
#if defined(LIBRARY_FULL_DRAFT) || defined(LIBRARY_FIXED)
    _Alignas(4)
#endif
    uint8_t raw[MARKER_SIZE];
    if (!READ_BLOCK(a, addr, buf)) return BAD_MARKER;
    const bool empty = erased(buf, T5_BLOCK_SIZE);
    if (!empty) {
        /* FMP3: magic, generation, image size, image CRC32, slot/inverse,
         * config bank/inverse, CRC32 over the preceding 20 bytes. The bank is
         * independent of the firmware slot; either may normally be 0..4. */
        if (!t5_verify_prefix(a, addr, buf, raw, MARKER_SIZE) ||
            le32(raw) != MARKER_MAGIC || le32(raw + 8) == 0u ||
            le32(raw + 8) > FW_IMAGE_MAX || raw[16] >= FW_SLOT_COUNT ||
            raw[16] == RECORD_SLOT || (raw[16] ^ raw[17]) != 0xffu ||
            raw[18] >= FW_SLOT_COUNT || (raw[18] ^ raw[19]) != 0xffu ||
            t5_crc32(raw, 20) != le32(raw + 20))
            return BAD_MARKER;
        *generation = le32(raw + 4);
        *slot = raw[16];
    }
    if (!erased_range(a, buf, addr + T5_BLOCK_SIZE, addr + T5_SECTOR_SIZE))
        return BAD_MARKER;
    return empty ? ERASED_MARKER : VALID_MARKER;
}

#ifdef LIBRARY_FIXED
static
#endif
bool t5_check_markers(read_source_t *a, uint8_t *scratch, uint8_t *live)
{
    uint32_t ga, gb;
    uint8_t sa, sb;
    if (!live || !readable(a, scratch) ||
        read_marker(a, T5_MARKER_A, scratch, &ga, &sa) != VALID_MARKER)
        return false;
    const marker_kind_t b = read_marker(a, T5_MARKER_B, scratch, &gb, &sb);
    if (b == ERASED_MARKER && ga == 0u) {
        *live = sa;
        return true;
    }
    if (b != VALID_MARKER) return false;
    /* Unsigned subtraction admits adjacent generations across 32-bit wrap,
     * but not equal, stale, widely separated, or half-range histories. */
    if (gb - ga == 1u) *live = sb;
    else if (ga - gb == 1u) *live = sa;
    else return false;
    return true;
}

#ifndef LIBRARY_FIXED
bool t5_blank(const app_api_t *a, uint8_t *scratch)
{
    return readable(a, scratch) &&
           erased_range(a, scratch, T5_SLOT_BASE, T5_SLOT_BASE + T5_SLOT_SIZE);
}
#endif

bool t5_load(read_source_t *a, uint8_t *scratch, uint8_t *clip, t5_metadata_t *metadata)
{
#if defined(LIBRARY_FULL_DRAFT) || defined(LIBRARY_FIXED)
    uint8_t live;
    _Alignas(4) uint8_t raw[T5_META_SIZE];
#else
    uint8_t live, raw[T5_META_SIZE];
#endif
    if (!clip || !metadata || !t5_check_markers(a, scratch, &live)) return false;

    /* Commit is its own byte in an otherwise erased page. A torn value or
     * extra programmed byte is invalid even with matching record CRCs. */
    if (!READ_BLOCK(a, T5_COMMIT_ADDR, scratch) || scratch[0] != T5_COMMIT_VALUE || !erased(scratch + 1, T5_BLOCK_SIZE - 1))
        return false;

    if (!READ_BLOCK(a, T5_META_ADDR, scratch) || !t5_verify_prefix(a, T5_META_ADDR, scratch, raw, T5_META_SIZE) ||
        le32(raw + T5_OFF_MAGIC) != T5_MAGIC ||
        le32(raw + T5_OFF_VERSION) != T5_VERSION ||
        le32(raw + T5_OFF_SAMPLES) != T5_SAMPLES ||
        le32(raw + T5_OFF_RATE) != T5_RATE ||
        le32(raw + T5_OFF_LENGTH) != T5_PAYLOAD_SIZE ||
        le32(raw + T5_OFF_PP) > T5_MAX_PP ||
        le32(raw + T5_OFF_MODE) != T5_MODE ||
        !erased(raw + T5_OFF_RESERVED, T5_META_SIZE - T5_OFF_RESERVED) ||
        t5_crc32(raw, T5_OFF_META_CRC) != le32(raw + T5_OFF_META_CRC))
        return false;

    for (unsigned off = 0; off < T5_PAYLOAD_SIZE; off += T5_BLOCK_SIZE) {
        const uint32_t addr = T5_PAYLOAD_ADDR + off;
        if (!READ_BLOCK(a, addr, scratch) ||
            !t5_verify_prefix(a, addr, scratch, clip + off, T5_BLOCK_SIZE)) return false;
    }
    const uint32_t crc = le32(raw + T5_OFF_PAYLOAD_CRC);
    if (t5_crc32(clip, T5_PAYLOAD_SIZE) != crc ||
        !erased_range(a, scratch, T5_SLOT_BASE, T5_META_ADDR) ||
        !erased_range(a, scratch, T5_COMMIT_ADDR + T5_BLOCK_SIZE, T5_SLOT_BASE + T5_SLOT_SIZE))
        return false;

    metadata->freq_10hz = le32(raw + T5_OFF_FREQ);
    metadata->pp = le32(raw + T5_OFF_PP);
    metadata->payload_crc32 = crc;
    return true;
}
