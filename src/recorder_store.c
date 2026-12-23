#include "recorder_store.h"
#ifdef LIBRARY_FULL_DRAFT
#include "t5_record.h"
_Static_assert(RS_PAGE_SIZE == T5_BLOCK_SIZE, "shared checked-read block size");
#endif

_Static_assert(RS_SLOT_BASE + 0x1000u == RS_MANIFEST_ADDR, "header sector");
_Static_assert(RS_MANIFEST_ADDR + RS_PAGE_SIZE == RS_MANIFEST_COMMIT, "manifest commit");
_Static_assert(RS_MANIFEST_COMMIT + RS_PAGE_SIZE == RS_DESCRIPTOR_BASE, "descriptor base");
_Static_assert(RS_DESCRIPTOR_BASE + RS_EXTENT_COUNT * RS_DESCRIPTOR_STRIDE ==
               RS_PAYLOAD_BASE, "descriptor region");
_Static_assert(RS_PAYLOAD_BASE + RS_EXTENT_COUNT * RS_EXTENT_SIZE == RS_TAIL_BASE,
               "extent region");
_Static_assert(RS_TAIL_BASE + 0x2000u == RS_SLOT_END, "tail region");
_Static_assert(RS_PAYLOAD_MAX <= RS_COMMIT_OFFSET &&
               RS_COMMIT_OFFSET + RS_PAGE_SIZE == RS_EXTENT_SIZE, "clip commit page");
_Static_assert(sizeof(rs_scratch_t) == RS_SCRATCH_SIZE, "scratch size");

static const uint32_t manifest_fields[] = {
    RS_MANIFEST_MAGIC, RS_VERSION, RS_EXTENT_COUNT, RS_DESCRIPTOR_BASE,
    RS_DESCRIPTOR_STRIDE, RS_PAYLOAD_BASE, RS_EXTENT_SIZE, RS_PAYLOAD_MAX,
    RS_RATE, RS_CODEC
};
_Static_assert(sizeof manifest_fields == RS_MANIFEST_CRC_OFF, "manifest fields");

uint32_t rs_descriptor_addr(unsigned index)
{
    return index < RS_EXTENT_COUNT ? RS_DESCRIPTOR_BASE + index * RS_DESCRIPTOR_STRIDE : 0u;
}

uint32_t rs_payload_addr(unsigned index)
{
    return index < RS_EXTENT_COUNT ? RS_PAYLOAD_BASE + index * RS_EXTENT_SIZE : 0u;
}

static uint32_t get32(const uint8_t *p)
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

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4u; ++i) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

uint32_t rs_crc32_update(uint32_t running, const uint8_t *data, size_t len)
{
    while (len--) {
        running ^= *data++;
        for (unsigned i = 0; i < 8u; ++i)
            running = (running >> 1) ^ (0xedb88320u & (0u - (running & 1u)));
    }
    return running;
}

uint32_t rs_crc32(const uint8_t *data, size_t len)
{
    return ~rs_crc32_update(RS_CRC32_INIT, data, len);
}

static void seal(uint8_t *p, unsigned crc_off, unsigned size)
{
    put32(p + crc_off, rs_crc32(p, crc_off));
    for (unsigned i = crc_off + 4u; i < size; ++i)
        p[i] = 0xffu;
}

void rs_pack_manifest(uint8_t out[RS_MANIFEST_SIZE])
{
    for (unsigned off = 0; off < RS_MANIFEST_CRC_OFF; off += 4u)
        put32(out + off, manifest_fields[off / 4u]);
    seal(out, RS_MANIFEST_CRC_OFF, RS_MANIFEST_SIZE);
}

bool rs_pack_intent(unsigned index, uint8_t out[RS_INTENT_SIZE])
{
    if (index >= RS_EXTENT_COUNT || !out) return false;
    put32(out, RS_INTENT_MAGIC);
    put32(out + 4u, RS_VERSION);
    put32(out + 8u, index + 1u);
    seal(out, RS_INTENT_CRC_OFF, RS_INTENT_SIZE);
    return true;
}

static bool plausible(const rs_metadata_t *m)
{
    return m && m->samples - 1u < 2u * RS_PAYLOAD_MAX &&
           m->payload_bytes == (m->samples + 1u) / 2u &&
           m->freq_10hz - 1u < RS_FREQ_LIMIT - 1u && m->pp <= RS_MAX_PP;
}

bool rs_pack_metadata(unsigned index, const rs_metadata_t *m,
                      uint8_t out[RS_META_SIZE])
{
    if (index >= RS_EXTENT_COUNT || !out || !plausible(m)) return false;
    put32(out, RS_META_MAGIC);
    put32(out + 4u, RS_VERSION);
    put32(out + 8u, index + 1u);
    put32(out + 12u, m->samples);
    put32(out + 16u, RS_RATE);
    put32(out + 20u, m->payload_bytes);
    put32(out + 24u, m->freq_10hz);
    put32(out + 28u, m->pp);
    put32(out + 32u, RS_MODE);
    put32(out + 36u, m->payload_crc32);
    seal(out, RS_META_CRC_OFF, RS_META_SIZE);
    return true;
}

#ifndef LIBRARY_FIXED
static bool readable(const app_api_t *a, const rs_scratch_t *s)
{
    return s && ((uintptr_t)s & 3u) == 0u && a &&
           a->abi_major == APP_ABI_MAJOR && a->api_level >= 2u &&
           a->api_size >= offsetof(app_api_t, sys_storage_read) + sizeof a->sys_storage_read &&
           a->sys_storage_read;
}

static bool erased(const uint8_t *p, unsigned size)
{
    while (size--)
        if (*p++ != 0xffu) return false;
    return true;
}

/* The resident read returns void. Use the same aligned DMA destination for
 * both reads; every byte left untouched by the second read differs from the
 * first. A short first read can pass only where its prefill matched the
 * returned data. This checks agreement, not the physical flash or bus. */
#ifdef LIBRARY_FULL_DRAFT
/* Reuse the T5 checked read with a full-page prefix: identical prefill,
 * complement and two-read comparison, including every reserved byte. */
void t5_read_block(const app_api_t *a, uint32_t addr, uint8_t *buf);
bool t5_verify_prefix(const app_api_t *a, uint32_t addr, uint8_t *buf,
                      uint8_t *out, unsigned n);
#endif
static bool read_page(const app_api_t *a, rs_scratch_t *s, uint32_t addr)
{
#ifdef LIBRARY_FULL_DRAFT
    t5_read_block(a, addr, s->page);
    return t5_verify_prefix(a, addr, s->page, s->verify, RS_PAGE_SIZE);
#else
    volatile uint8_t *const dst = s->page;
    for (unsigned i = 0; i < RS_PAGE_SIZE; ++i)
        dst[i] = 0;
    a->sys_storage_read(addr, s->page, RS_PAGE_SIZE);
    for (unsigned i = 0; i < RS_PAGE_SIZE; ++i) {
        const uint8_t byte = dst[i];
        s->verify[i] = byte;
        dst[i] = (uint8_t)~byte;
    }
    a->sys_storage_read(addr, s->page, RS_PAGE_SIZE);
    for (unsigned i = 0; i < RS_PAGE_SIZE; ++i)
        if (dst[i] != s->verify[i]) return false;
    return true;
#endif
}

/* Check gaps with aligned reads, including the suffix of a partially used
 * page when start is not aligned. End is always page-aligned. */
static bool erased_range(const app_api_t *a, rs_scratch_t *s,
                         uint32_t start, uint32_t end)
{
    if (start == end) return true;
    const uint32_t page = start & ~(RS_PAGE_SIZE - 1u);
    unsigned skip = (unsigned)(start - page);
    for (uint32_t addr = page; addr < end; addr += RS_PAGE_SIZE) {
        if (!read_page(a, s, addr) || !erased(s->page + skip, RS_PAGE_SIZE - skip))
            return false;
        skip = 0;
    }
    return true;
}

#else
#define erased library_erased
#endif

static bool sealed(const uint8_t *p, unsigned crc_off, unsigned size)
{
#if defined(LIBRARY_FULL_DRAFT) || defined(LIBRARY_FIXED)
    /* All readers pass a page-aligned buffer. The two descriptor tails
     * are also required erased, independently in the classifier. */
    size = RS_PAGE_SIZE;
#endif
    return get32(p + crc_off) == rs_crc32(p, crc_off) &&
           erased(p + crc_off + 4u, size - crc_off - 4u);
}

#ifndef LIBRARY_FIXED
static bool manifest_valid(const uint8_t *p)
{
    for (unsigned word = 0; word < RS_MANIFEST_CRC_OFF / 4u; ++word)
        if (get32(p + 4u * word) != manifest_fields[word]) return false;
    return sealed(p, RS_MANIFEST_CRC_OFF, RS_PAGE_SIZE);
}
#endif

static bool intent_valid(const uint8_t *p, unsigned index)
{
    return get32(p) == RS_INTENT_MAGIC && get32(p + 4u) == RS_VERSION &&
           get32(p + 8u) == index + 1u && sealed(p, RS_INTENT_CRC_OFF, RS_INTENT_SIZE);
}

#ifndef LIBRARY_FIXED
static bool get_metadata(const uint8_t *p, unsigned index, rs_metadata_t *m)
{
    if (get32(p) != RS_META_MAGIC || get32(p + 4u) != RS_VERSION ||
        get32(p + 8u) != index + 1u || get32(p + 16u) != RS_RATE ||
        get32(p + 32u) != RS_MODE || !sealed(p, RS_META_CRC_OFF, RS_META_SIZE))
        return false;
    m->samples = get32(p + 12u);
    m->payload_bytes = get32(p + 20u);
    m->freq_10hz = get32(p + 24u);
    m->pp = get32(p + 28u);
    m->payload_crc32 = get32(p + 36u);
    return plausible(m);
}
#endif

#ifdef LIBRARY_FIXED
static bool fixed_commit(library_reader_t *r, uint8_t *page, uint32_t address)
{
    return library_read_page(r, address, page) && page[0] == RS_COMMIT_VALUE &&
           erased(page + 1, RS_PAGE_SIZE - 1);
}

bool rs_fixed_anchors(library_reader_t *r, uint8_t *page, uint32_t slot)
{
    const uint32_t manifest = slot + (RS_MANIFEST_ADDR - RS_SLOT_BASE);
    if (!library_read_page(r, manifest, page)) return false;
    for (unsigned word = 0; word < RS_MANIFEST_CRC_OFF / 4u; ++word) {
        uint32_t expect = manifest_fields[word];
        if (word == 3u || word == 5u) expect += slot - RS_SLOT_BASE;
        if (get32(page + 4u * word) != expect) return false;
    }
    return sealed(page, RS_MANIFEST_CRC_OFF, RS_PAGE_SIZE) &&
           fixed_commit(r, page, slot + (RS_MANIFEST_COMMIT - RS_SLOT_BASE)) &&
           library_erased_range(r, page, slot, manifest) &&
           library_erased_range(r, page, slot + (RS_TAIL_BASE - RS_SLOT_BASE),
                                slot + (RS_SLOT_END - RS_SLOT_BASE));
}

bool rs_fixed_load(library_reader_t *r, uint8_t *page, uint32_t slot,
                   unsigned index, uint8_t *clip, t5_metadata_t *out)
{
    _Static_assert(RS_PAGE_SIZE == T5_BLOCK_SIZE && T5_PAYLOAD_SIZE % RS_PAGE_SIZE == 0 &&
                   RS_RATE == T5_RATE && RS_MODE == T5_MODE, "fixed clip geometry");
    if (index >= RS_EXTENT_COUNT) return false;
    const uint32_t desc = slot + (RS_DESCRIPTOR_BASE - RS_SLOT_BASE) + index * RS_DESCRIPTOR_STRIDE;
    const uint32_t base = slot + (RS_PAYLOAD_BASE - RS_SLOT_BASE) + index * RS_EXTENT_SIZE;
    const uint32_t commit = base + RS_COMMIT_OFFSET;
    if (!library_read_page(r, desc, page) || !intent_valid(page, index) ||
        !library_read_page(r, desc + RS_META_OFFSET, page) ||
        get32(page) != RS_META_MAGIC || get32(page + 4) != RS_VERSION ||
        get32(page + 8) != index + 1u || get32(page + 12) != T5_SAMPLES ||
        get32(page + 16) != RS_RATE || get32(page + 20) != T5_PAYLOAD_SIZE ||
        get32(page + 24) - 1u >= RS_FREQ_LIMIT - 1u || get32(page + 28) > RS_MAX_PP ||
        get32(page + 32) != RS_MODE || !sealed(page, RS_META_CRC_OFF, RS_META_SIZE)) return false;
    const t5_metadata_t m = {get32(page + 24), get32(page + 28), get32(page + 36)};
    if (!fixed_commit(r, page, commit) ||
        !library_erased_range(r, page, base + T5_PAYLOAD_SIZE, commit)) return false;
    for (unsigned i = 0; i < T5_PAYLOAD_SIZE; i += RS_PAGE_SIZE)
        if (!library_read_page(r, base + i, clip + i)) return false;
    if (rs_crc32(clip, T5_PAYLOAD_SIZE) != m.payload_crc32) return false;
    *out = m;
    return true;
}
#else
static bool read_commit(const app_api_t *a, rs_scratch_t *s, uint32_t addr, uint8_t want)
{
    return read_page(a, s, addr) && s->page[0] == want &&
           erased(s->page + 1u, RS_PAGE_SIZE - 1u);
}

/* Read both common guards even when the manifest is erased. The caller must
 * inspect the rest of the slot before interpreting an erased manifest as an
 * erased slot. No marker or other slot participates in this read-only view. */
/* A committed-only reader need not classify erased/interrupted extents. The
 * exact same checks on a valid manifest/extent apply to both callers. */
static rs_slot_state_t anchors(const app_api_t *a, rs_scratch_t *s, bool committed)
{
    if (!read_page(a, s, RS_MANIFEST_ADDR)) return RS_SLOT_UNKNOWN;
    const bool blank = !committed && erased(s->page, RS_PAGE_SIZE);
    if (!blank && !manifest_valid(s->page)) return RS_SLOT_UNKNOWN;
    if (!read_commit(a, s, RS_MANIFEST_COMMIT, blank ? 0xffu : RS_COMMIT_VALUE) ||
        !erased_range(a, s, RS_SLOT_BASE, RS_MANIFEST_ADDR) ||
        !erased_range(a, s, RS_TAIL_BASE, RS_SLOT_END))
        return RS_SLOT_UNKNOWN;
    return blank ? RS_SLOT_ERASED : RS_SLOT_OCCUPIED;
}

static rs_extent_state_t extent(const app_api_t *a, rs_scratch_t *s,
                                unsigned index, rs_metadata_t *m, bool committed)
{
    const uint32_t desc = rs_descriptor_addr(index);
    const uint32_t data = rs_payload_addr(index);
    const uint32_t commit = data + RS_COMMIT_OFFSET;
    if (!read_page(a, s, desc) ||
        (!committed && !erased(s->page + RS_INTENT_SIZE, RS_PAGE_SIZE - RS_INTENT_SIZE)))
        return RS_EXTENT_UNKNOWN;
    const bool blank = !committed && erased(s->page, RS_INTENT_SIZE);
    if (!blank && !intent_valid(s->page, index)) return RS_EXTENT_UNKNOWN;

    if (!read_page(a, s, desc + RS_META_OFFSET) ||
        (!committed && !erased(s->page + RS_META_CRC_OFF + 4u, RS_PAGE_SIZE - RS_META_CRC_OFF - 4u)))
        return RS_EXTENT_UNKNOWN;
    if (blank && !erased(s->page, RS_META_SIZE)) return RS_EXTENT_UNKNOWN;
    const bool has_meta = !blank && get_metadata(s->page, index, m);
    if (committed && !has_meta) return RS_EXTENT_UNKNOWN;

    if (committed) {
        if (!read_commit(a, s, commit, RS_COMMIT_VALUE) ||
            !erased_range(a, s, data + m->payload_bytes, commit)) return RS_EXTENT_UNKNOWN;
        return RS_EXTENT_VALID;
    }
    if (!read_page(a, s, commit) || !erased(s->page + 1u, RS_PAGE_SIZE - 1u))
        return RS_EXTENT_UNKNOWN;
    const uint8_t byte = s->page[0];
    if (blank) {
        if (byte != 0xffu || !erased_range(a, s, data, commit))
            return RS_EXTENT_UNKNOWN;
        return RS_EXTENT_ERASED;
    }
    if (byte != 0xffu && (byte != RS_COMMIT_VALUE || !has_meta))
        return RS_EXTENT_UNKNOWN;
    /* An interrupted append may have arbitrary data within its own intent's
     * payload and metadata fields. It still cannot own any reserved byte. */
    const uint32_t used = has_meta ? m->payload_bytes : RS_PAYLOAD_MAX;
    if (!erased_range(a, s, data + used, commit)) return RS_EXTENT_UNKNOWN;
    return byte == RS_COMMIT_VALUE ? RS_EXTENT_VALID : RS_EXTENT_OCCUPIED;
}

rs_slot_state_t rs_scan(const app_api_t *a, rs_scratch_t *s, rs_directory_t *out)
{
    if (!out) return RS_SLOT_UNKNOWN;
    out->state = RS_SLOT_UNKNOWN;
    out->next_index = RS_EXTENT_COUNT;
    for (unsigned i = 0; i < RS_EXTENT_COUNT; ++i)
        out->extent[i] = RS_EXTENT_UNKNOWN;
    if (!readable(a, s)) return out->state;

    const rs_slot_state_t state = anchors(a, s, false);
    if (state == RS_SLOT_ERASED) {
        if (!erased_range(a, s, RS_DESCRIPTOR_BASE, RS_TAIL_BASE))
            return out->state;
        for (unsigned i = 0; i < RS_EXTENT_COUNT; ++i)
            out->extent[i] = RS_EXTENT_ERASED;
        out->next_index = 0;
    } else if (state == RS_SLOT_OCCUPIED) {
        unsigned next = RS_EXTENT_COUNT;
        bool bad = false;
        for (unsigned i = 0; i < RS_EXTENT_COUNT; ++i) {
            const rs_extent_state_t kind = extent(a, s, i, &out->clip[i], false);
            out->extent[i] = kind;
            if (kind == RS_EXTENT_ERASED) {
                if (next == RS_EXTENT_COUNT) next = i;
            } else if (kind == RS_EXTENT_UNKNOWN || next != RS_EXTENT_COUNT) {
                bad = true;
            }
        }
        if (bad) return out->state;
        out->next_index = next;
    }
    out->state = state;
    return state;
}

static bool payload_page(const app_api_t *a, rs_scratch_t *s, uint32_t base,
                         const rs_metadata_t *m, uint32_t off, uint32_t *length)
{
    if (off >= m->payload_bytes || (off & (RS_PAGE_SIZE - 1u))) return false;
    uint32_t n = m->payload_bytes - off;
    if (n > RS_PAGE_SIZE) n = RS_PAGE_SIZE;
    if (!read_page(a, s, base + off) || !erased(s->page + n, RS_PAGE_SIZE - n))
        return false;
    if (off + n == m->payload_bytes && (m->samples & 1u) && (s->page[n - 1u] & 0xf0u))
        return false;
    *length = n;
    return true;
}

bool rs_validate_clip(const app_api_t *a, rs_scratch_t *s, unsigned index,
                      rs_metadata_t *out)
{
    const uint32_t base = rs_payload_addr(index);
    rs_metadata_t m;
#ifdef LIBRARY_FULL_DRAFT
    const bool committed = true;
#else
    const bool committed = false;
#endif
    if (!base || !out || !readable(a, s) || anchors(a, s, committed) != RS_SLOT_OCCUPIED ||
        extent(a, s, index, &m, committed) != RS_EXTENT_VALID)
        return false;

    uint32_t crc = RS_CRC32_INIT;
    for (uint32_t off = 0; off < m.payload_bytes; off += RS_PAGE_SIZE) {
        uint32_t length;
        if (!payload_page(a, s, base, &m, off, &length)) return false;
        crc = rs_crc32_update(crc, s->page, length);
    }
    if (~crc != m.payload_crc32) return false;
    *out = m;
    return true;
}

bool rs_read_payload_page(const app_api_t *a, rs_scratch_t *s,
                          unsigned index, const rs_metadata_t *m,
                          uint32_t offset, uint32_t *length)
{
    const uint32_t base = rs_payload_addr(index);
    return base && length && plausible(m) && readable(a, s) &&
           payload_page(a, s, base, m, offset, length);
}
#endif
