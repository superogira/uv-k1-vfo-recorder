/* Native mock only. Fixture writes are to process memory, never flash. */
#include "recorder_store.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

/* Independent wire/layout literals. The mock rejects every out-of-S4 read. */
enum {
    SLOT = 0xa0000, END = 0xc0000, PAGE = 256,
    MANIFEST = 0xa1000, MANIFEST_COMMIT = 0xa1100,
    DESC = 0xa1200, DESC_STRIDE = 0x200, META_OFF = 0x100,
    DATA = 0xa2000, EXTENT = 0x4000, COUNT = 7, CLIP_COMMIT = 0x3f00,
    MAX_DATA = 16000, TAIL = 0xbe000
};
static uint8_t flash[END - SLOT];
static unsigned reads[(END - SLOT) / PAGE];
static unsigned hits;
static rs_scratch_t scratch;
static rs_directory_t directory;
static struct {
    uint32_t addr;
    unsigned pass; /* zero: all visits; otherwise one-based */
    unsigned skip, length;
    bool flip;
} fault;

static uint8_t *at(uint32_t address)
{
    assert(address >= SLOT && address < END);
    return flash + (address - SLOT);
}

static uint32_t descriptor(unsigned index)
{
    return DESC + index * DESC_STRIDE;
}

static uint32_t payload(unsigned index)
{
    return DATA + index * EXTENT;
}

static uint32_t commit(unsigned index)
{
    return payload(index) + CLIP_COMMIT;
}

static void read_mock(uint32_t address, void *buffer, uint32_t size)
{
    assert(address % PAGE == 0 && size == PAGE);
    const uint8_t *src = at(address);
    assert(buffer == scratch.page && (uintptr_t)buffer % 4 == 0);
    unsigned pass = ++reads[(address - SLOT) / PAGE];
    if (address != fault.addr || (fault.pass && pass != fault.pass)) {
        memcpy(buffer, src, size);
        return;
    }
    assert(fault.length && fault.skip + fault.length <= size);
    ++hits;
    if (fault.flip) {
        memcpy(buffer, src, size);
        ((uint8_t *)buffer)[fault.skip] ^= 0x01;
    } else {
        const unsigned end = fault.skip + fault.length;
        memcpy(buffer, src, fault.skip);
        memcpy((uint8_t *)buffer + end, src + end, size - end);
    }
}

static const app_api_t api = {
    .abi_major = APP_ABI_MAJOR, .api_level = 2,
    .api_size = offsetof(app_api_t, sys_storage_read) + sizeof api.sys_storage_read,
    .sys_storage_read = read_mock
};

static void reset_reads(void)
{
    memset(reads, 0, sizeof reads);
    memset(&fault, 0, sizeof fault);
    memset(&scratch, 0xff, sizeof scratch);
    hits = 0;
}

static void reset(void)
{
    memset(flash, 0xff, sizeof flash);
    memset(&directory, 0x5a, sizeof directory);
    reset_reads();
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8u * i));
}

static void fields(uint8_t *p, const char *magic, const uint32_t *values, unsigned n)
{
    memcpy(p, magic, 4);
    for (unsigned i = 0; i < n; ++i) put32(p + 4 + 4 * i, values[i]);
}

static void make_manifest(void)
{
    static const uint32_t manifest[] = {
        1, 7, 0xa1200, 0x200, 0xa2000, 0x4000, 16000, 8000, 1, 0x562df7f7u
    };
    fields(at(MANIFEST), "VRM1", manifest, sizeof manifest / sizeof manifest[0]);
    *at(MANIFEST_COMMIT) = 0xa5;
}

static void make_intent(unsigned index)
{
    uint8_t *p = at(descriptor(index));
    const uint32_t intent[] = {1, index + 1};
    fields(p, "VRI1", intent, 2);
    put32(p + 12, rs_crc32(p, 12));
}

static void make_record(unsigned index, uint32_t samples)
{
    const uint32_t n = (samples + 1) / 2;
    uint8_t *data = at(payload(index));
    uint8_t *meta = at(descriptor(index) + META_OFF);
    make_intent(index);
    for (unsigned i = 0; i < n; ++i) data[i] = (uint8_t)(i * 17 + i / 256);
    if (samples & 1u) data[n - 1] &= 0x0f;
    const uint32_t meta_fields[] = {
        1, index + 1, samples, 8000, n, 14552500, 4095, 0, rs_crc32(data, n)
    };
    fields(meta, "VRC1", meta_fields, 9);
    put32(meta + 40, rs_crc32(meta, 40));
    *at(commit(index)) = 0xa5;
}

static void scan_expect(rs_slot_state_t state, unsigned next)
{
    assert(rs_scan(&api, &scratch, &directory) == state);
    assert(directory.state == state && directory.next_index == next);
}

static rs_metadata_t metadata(unsigned index)
{
    rs_metadata_t m;
    assert(rs_validate_clip(&api, &scratch, index, &m));
    return m;
}

static void reject_clip(unsigned index)
{
    rs_metadata_t out = {1, 2, 3, 4, 5};
    assert(!rs_validate_clip(&api, &scratch, index, &out));
    assert(out.samples == 1 && out.payload_bytes == 2 && out.freq_10hz == 3 &&
           out.pp == 4 && out.payload_crc32 == 5);
}

static void test_format_and_args(void)
{
    assert(rs_crc32(NULL, 0) == 0);
    const uint8_t *vector = (const uint8_t *)"123456789";
    assert(rs_crc32(vector, 9) == 0xcbf43926u);
    uint32_t crc = rs_crc32_update(RS_CRC32_INIT, vector, 4);
    assert(~rs_crc32_update(crc, vector + 4, 5) == 0xcbf43926u);
    assert(sizeof scratch == 512);
    for (unsigned i = 0; i < COUNT; ++i) {
        assert(rs_descriptor_addr(i) == descriptor(i));
        assert(rs_payload_addr(i) == payload(i));
    }
    assert(!rs_descriptor_addr(COUNT) && !rs_payload_addr(UINT_MAX));

    reset();
    make_manifest();
    make_record(0, 257);
    assert(rs_crc32(at(payload(0)), 129) == 0xacd2ed09u);
    assert(rs_crc32(at(descriptor(0)), 12) == 0xa7b2c266u);
    assert(rs_crc32(at(descriptor(0) + META_OFF), 40) == 0x3659a06eu);
    uint8_t raw[64];
    rs_pack_manifest(raw);
    assert(!memcmp(raw, at(MANIFEST), 64));
    assert(rs_pack_intent(0, raw));
    assert(!memcmp(raw, at(descriptor(0)), 16));
    assert(!rs_pack_intent(COUNT, raw));
    assert(!memcmp(raw, at(descriptor(0)), 16));
    rs_metadata_t m = metadata(0);
    assert(m.samples == 257 && m.payload_bytes == 129 &&
           m.freq_10hz == 14552500 && m.pp == 4095 && m.payload_crc32 == 0xacd2ed09u);
    assert(rs_pack_metadata(0, &m, raw));
    assert(!memcmp(raw, at(descriptor(0) + META_OFF), 64));
    m.samples = UINT32_MAX;
    assert(!rs_pack_metadata(0, &m, raw));
    assert(!memcmp(raw, at(descriptor(0) + META_OFF), 64));

    app_api_t invalid = api;
    invalid.api_size--;
    assert(rs_scan(&invalid, &scratch, &directory) == RS_SLOT_UNKNOWN);
    invalid = api;
    invalid.abi_major++;
    assert(rs_scan(&invalid, &scratch, &directory) == RS_SLOT_UNKNOWN);
    invalid = api;
    invalid.api_level = 1;
    assert(rs_scan(&invalid, &scratch, &directory) == RS_SLOT_UNKNOWN);
    invalid = api;
    invalid.sys_storage_read = NULL;
    assert(rs_scan(&invalid, &scratch, &directory) == RS_SLOT_UNKNOWN);
    assert(rs_scan(NULL, &scratch, &directory) == RS_SLOT_UNKNOWN);
    assert(rs_scan(&api, NULL, &directory) == RS_SLOT_UNKNOWN);
    assert(rs_scan(&api, &scratch, NULL) == RS_SLOT_UNKNOWN);
    assert(directory.next_index == COUNT);
    reject_clip(UINT_MAX);
}

static void test_anchors(void)
{
    reset();
    scan_expect(RS_SLOT_ERASED, 0);
    for (unsigned i = 0; i < COUNT; ++i) assert(directory.extent[i] == RS_EXTENT_ERASED);
    for (unsigned i = 0; i < sizeof reads / sizeof reads[0]; ++i) assert(reads[i] == 2);
    reject_clip(0);

    static const uint32_t dirty_blank[] = {
        SLOT, MANIFEST - 1, MANIFEST, MANIFEST_COMMIT + 255,
        DESC + 255, DATA, TAIL - 1, TAIL, END - 1
    };
    for (unsigned i = 0; i < sizeof dirty_blank / sizeof dirty_blank[0]; ++i) {
        reset();
        *at(dirty_blank[i]) = 0;
        scan_expect(RS_SLOT_UNKNOWN, COUNT);
    }

    reset();
    make_manifest();
    scan_expect(RS_SLOT_OCCUPIED, 0);
    static const uint32_t dirty_common[] = {
        MANIFEST - 1, MANIFEST + 44, MANIFEST + 255,
        MANIFEST_COMMIT + 1, TAIL, END - 1
    };
    for (unsigned i = 0; i < sizeof dirty_common / sizeof dirty_common[0]; ++i) {
        reset();
        make_manifest();
        make_record(0, 2);
        *at(dirty_common[i]) = 0;
        scan_expect(RS_SLOT_UNKNOWN, COUNT);
        reject_clip(0);
    }
    reset();
    make_manifest();
    *at(MANIFEST_COMMIT) = 0xff;
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    *at(MANIFEST_COMMIT) = 0xa4;
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    *at(MANIFEST_COMMIT) = 0xa5;
    *at(MANIFEST + 40) ^= 1;
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    put32(at(MANIFEST + 20), DATA + EXTENT);
    put32(at(MANIFEST + 40), rs_crc32(at(MANIFEST), 40));
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
}

static void test_append_and_interruption(void)
{
    reset();
    make_manifest();
    make_record(0, 1536);
    make_intent(1);
    *at(payload(1) + 1337) = 0x55;
    *at(descriptor(1) + META_OFF + 7) = 0x55; /* torn metadata */
    make_record(2, 1);
    scan_expect(RS_SLOT_OCCUPIED, 3);
    assert(directory.extent[0] == RS_EXTENT_VALID);
    assert(directory.extent[1] == RS_EXTENT_OCCUPIED);
    assert(directory.extent[2] == RS_EXTENT_VALID && directory.clip[2].samples == 1);
    reject_clip(1);
    assert(metadata(2).samples == 1);

    make_record(4, 20); /* nonempty extent after a free one */
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    *at(commit(4)) = 0xff;
    scan_expect(RS_SLOT_UNKNOWN, COUNT); /* still non-erased */
    for (unsigned i = 3; i < COUNT; ++i) make_record(i, 20);
    scan_expect(RS_SLOT_OCCUPIED, COUNT);
    for (unsigned i = 0; i < COUNT; ++i)
        if (i != 1) assert(directory.extent[i] == RS_EXTENT_VALID);
    *at(payload(1) + MAX_DATA) = 0;
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    assert(directory.extent[1] == RS_EXTENT_UNKNOWN);
    *at(payload(1) + MAX_DATA) = 0xff;
    *at(commit(1)) = 0xe5;
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    assert(directory.extent[1] == RS_EXTENT_UNKNOWN);

    reset();
    make_manifest();
    *at(payload(3) + EXTENT - 2) = 0x00; /* unclaimed programming */
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    assert(directory.extent[3] == RS_EXTENT_UNKNOWN);
}

static void test_record_gaps_and_metadata(void)
{
    static const uint32_t gaps[] = {
        DESC + 16, DESC + 255, DESC + META_OFF + 44, DESC + META_OFF + 255,
        DATA + 129, DATA + PAGE, DATA + CLIP_COMMIT - 1,
        DATA + CLIP_COMMIT + 1, DATA + EXTENT - 1
    };
    for (unsigned i = 0; i < sizeof gaps / sizeof gaps[0]; ++i) {
        reset();
        make_manifest();
        make_record(0, 257);
        *at(gaps[i]) = 0;
        scan_expect(RS_SLOT_UNKNOWN, COUNT);
        assert(directory.extent[0] == RS_EXTENT_UNKNOWN);
        reject_clip(0);
    }
    static const struct { unsigned off; uint32_t bad; } bad_metadata[] = {
        {0, 0}, {4, 2}, {8, 2}, {12, 0}, {12, 32001}, {12, UINT32_MAX},
        {16, 7999}, {20, 0}, {20, 130}, {20, 16001}, {24, 0},
        {24, 130000000}, {28, 4096}, {32, 1}
    };
    for (unsigned i = 0; i < sizeof bad_metadata / sizeof bad_metadata[0]; ++i) {
        reset();
        make_manifest();
        make_record(0, 257);
        uint8_t *p = at(DESC + META_OFF);
        put32(p + bad_metadata[i].off, bad_metadata[i].bad);
        put32(p + 40, rs_crc32(p, 40));
        scan_expect(RS_SLOT_UNKNOWN, COUNT);
        reject_clip(0);
    }
    reset();
    make_manifest();
    make_record(0, 257);
    *at(DESC + META_OFF + 40) ^= 1;
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    reject_clip(0);
    make_record(0, 257);
    *at(DESC + 12) ^= 1;
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    reject_clip(0);
    make_record(0, 257);
    put32(at(DESC + 8), 2);
    put32(at(DESC + 12), rs_crc32(at(DESC), 12));
    scan_expect(RS_SLOT_UNKNOWN, COUNT);
    reject_clip(0);
}

static void test_streaming_and_faults(void)
{
    reset();
    make_manifest();
    make_record(0, 32000);
    scan_expect(RS_SLOT_OCCUPIED, 1);
    for (uint32_t addr = DATA; addr < DATA + MAX_DATA - PAGE; addr += PAGE)
        assert(!reads[(addr - SLOT) / PAGE]); /* no bulk payload reads for list */
    rs_metadata_t m = metadata(0);
    assert(m.payload_bytes == MAX_DATA && m.samples == 32000);
    uint32_t len;
    for (uint32_t off = 0; off < m.payload_bytes; off += PAGE) {
        assert(rs_read_payload_page(&api, &scratch, 0, &m, off, &len));
        assert(len == (off + PAGE <= m.payload_bytes ? PAGE : 128u));
        assert(!memcmp(scratch.page, at(DATA + off), len));
    }
    len = 0xdeadbeefu;
    assert(!rs_read_payload_page(&api, &scratch, 0, &m, MAX_DATA, &len));
    assert(!rs_read_payload_page(&api, &scratch, 0, &m, 1, &len));
    assert(!rs_read_payload_page(&api, &scratch, 0, &m, UINT32_MAX, &len));
    assert(!rs_read_payload_page(&api, &scratch, 7, &m, 0, &len));
    assert(len == 0xdeadbeefu);
    *at(DATA + 500) ^= 1;
    scan_expect(RS_SLOT_OCCUPIED, 1); /* metadata is still listable */
    reject_clip(0);
    *at(DATA + 500) ^= 1;

    /* Short/no-copy reads of key pages, for one or both visits. */
    static const uint32_t key_pages[] = {SLOT, MANIFEST, MANIFEST_COMMIT,
                                        DESC, DESC + META_OFF, DATA + CLIP_COMMIT, TAIL};
    for (unsigned i = 0; i < sizeof key_pages / sizeof key_pages[0]; ++i) {
        for (unsigned pass = 0; pass <= 2; ++pass) {
            reset_reads();
            fault.addr = key_pages[i];
            fault.pass = pass;
            fault.length = PAGE;
            scan_expect(RS_SLOT_UNKNOWN, COUNT);
            assert(hits);
        }
    }
    for (unsigned pass = 0; pass <= 2; ++pass) {
        reset_reads();
        fault.addr = DATA + 256;
        fault.pass = pass;
        fault.skip = 71; /* nonzero fixture data in full playback page */
        fault.length = 1;
        reject_clip(0);
        assert(hits);
    }
    reset_reads();
    fault.addr = DATA;
    fault.pass = 2;
    fault.length = 1;
    fault.flip = true;
    assert(!rs_read_payload_page(&api, &scratch, 0, &m, 0, &len));
    assert(hits == 1);

    reset();
    make_manifest();
    make_record(0, 1);
    *at(DATA) = 0xf0; /* unconsumed high nibble, even with a matching CRC */
    uint8_t *p = at(DESC + META_OFF);
    put32(p + 36, rs_crc32(at(DATA), 1));
    put32(p + 40, rs_crc32(p, 40));
    reject_clip(0);
}

int main(void)
{
    test_format_and_args();
    test_anchors();
    test_append_and_interruption();
    test_record_gaps_and_metadata();
    test_streaming_and_faults();
    puts("test_recorder_store: ok");
    return 0;
}
