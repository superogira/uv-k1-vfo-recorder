/* Native read-only validation tests. Link with src/t5_record.c using the
 * existing build-test4/host-sdk/app_api.h. Flash writes below are fixtures,
 * never actions available through the app API. */
#include "t5_record.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Independent address/format literals keep fixture generation from silently
 * following an unintended change to the implementation's constants. */
enum { A = 0x100000, B = 0x101000, SECTOR = 4096, PAGE = 256,
       SLOT = 0x80000, SLOT_END = 0xa0000, META = 0x81000,
       PAYLOAD = 0x81100, COMMIT = 0x81900, PAYLOAD_LEN = 2048,
       META_LEN = 64 };
static uint8_t slot[SLOT_END - SLOT], markers[2 * SECTOR];
static _Alignas(4) uint8_t scratch[PAGE];
static uint8_t clip[PAYLOAD_LEN], expected[PAYLOAD_LEN], meta[META_LEN];
static unsigned slot_reads[sizeof slot / PAGE], marker_reads[sizeof markers / PAGE];
static unsigned reads, fault_hits;
static struct {
    uint32_t addr;
    unsigned pass; /* zero: every read of this block, otherwise one-based */
    unsigned start, len; /* leave this range untouched */
} fault;

static uint8_t *at(uint32_t addr)
{
    if (addr >= SLOT && addr < SLOT_END) return slot + addr - SLOT;
    assert(addr >= A && addr < B + SECTOR);
    return markers + addr - A;
}

static unsigned read_count(uint32_t addr)
{
    if (addr >= SLOT && addr < SLOT_END) return slot_reads[(addr - SLOT) / PAGE];
    assert(addr >= A && addr < B + SECTOR);
    return marker_reads[(addr - A) / PAGE];
}

static void storage_read(uint32_t addr, void *buffer, uint32_t len)
{
    assert(buffer == scratch && (uintptr_t)buffer % 4u == 0u);
    assert(len == PAGE && addr % PAGE == 0u);
    const uint8_t *src = at(addr);
    unsigned pass;
    if (addr >= SLOT && addr < SLOT_END) pass = ++slot_reads[(addr - SLOT) / PAGE];
    else pass = ++marker_reads[(addr - A) / PAGE];
    ++reads;
    if (addr != fault.addr || (fault.pass && pass != fault.pass)) {
        memcpy(buffer, src, len);
    } else {
        assert(fault.len && fault.start + fault.len <= len);
        ++fault_hits;
        memcpy(buffer, src, fault.start);
        const unsigned end = fault.start + fault.len;
        memcpy((uint8_t *)buffer + end, src + end, len - end);
    }
}

static const app_api_t api = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3,
    .api_size = offsetof(app_api_t, sys_storage_read) + sizeof api.sys_storage_read,
    .sys_storage_read = storage_read,
    /* No firmware write, radio, peripheral, or other service is available. */
};

static void reset_reads(void)
{
    memset(slot_reads, 0, sizeof slot_reads);
    memset(marker_reads, 0, sizeof marker_reads);
    memset(scratch, 0xff, sizeof scratch); /* stale, optimistic buffer contents */
    reads = fault_hits = 0;
    memset(&fault, 0, sizeof fault);
}

static void put32(uint8_t *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(n >> (8u * i));
}

static void marker_crc(uint32_t addr)
{
    put32(at(addr + 20), t5_crc32(at(addr), 20));
}

static void marker(uint32_t addr, uint32_t generation, uint8_t fw, uint8_t bank)
{
    uint8_t *p = at(addr);
    memcpy(p, "FMP3", 4);
    put32(p + 4, generation);
    put32(p + 8, 0x1d800); /* inclusive maximum legal image size */
    put32(p + 12, 0x89abcdefu);
    p[16] = fw; p[17] = (uint8_t)~fw;
    p[18] = bank; p[19] = (uint8_t)~bank;
    marker_crc(addr);
}

static void reset(void)
{
    memset(slot, 0xff, sizeof slot);
    memset(markers, 0xff, sizeof markers);
    reset_reads();
    marker(A, 0, 2, 3); /* Firmware slot and config bank are independent. */
    assert(at(A + 20)[0] == 0x56 && at(A + 23)[0] == 0xd0); /* zlib fixture */
}

static void make_metadata(void)
{
    memset(meta, 0xff, sizeof meta);
    memcpy(meta, "VR51", 4);
    put32(meta + 4, 1);
    put32(meta + 8, 4096);
    put32(meta + 12, 8000);
    put32(meta + 16, 2048);
    put32(meta + 20, 14552500);
    put32(meta + 24, 4095);
    put32(meta + 28, 0);
    for (unsigned i = 0; i < sizeof expected; ++i)
        expected[i] = (uint8_t)(i * 17u + i / 256u);
    /* Independent zlib.crc32 values for these specific payload and metadata. */
    put32(meta + 32, 0x05917b00u);
    put32(meta + 36, 0x399dcbb1u);
    assert(t5_crc32(expected, sizeof expected) == 0x05917b00u);
    assert(t5_crc32(meta, 36) == 0x399dcbb1u);
}

static void record(void)
{
    memcpy(at(META), meta, sizeof meta);
    memcpy(at(PAYLOAD), expected, sizeof expected);
    *at(COMMIT) = 0xa5;
}

static void expect_markers(int fw)
{
    uint8_t live = 0xff;
    assert(t5_check_markers(&api, scratch, &live) == (fw >= 0));
    assert(live == (fw < 0 ? 0xffu : (unsigned)fw));
}

static bool load_result(void)
{
    t5_metadata_t out = {0xaabbccddu, 0xeeffu, 0x11223344u};
    memset(clip, 0x7f, sizeof clip);
    const bool ok = t5_load(&api, scratch, clip, &out);
    if (ok) {
        assert(!memcmp(clip, expected, sizeof clip));
        assert(out.freq_10hz == 14552500u && out.pp == 4095u &&
               out.payload_crc32 == 0x05917b00u);
    } else {
        assert(out.freq_10hz == 0xaabbccddu && out.pp == 0xeeffu &&
               out.payload_crc32 == 0x11223344u);
    }
    return ok;
}

static void test_api_and_crc(void)
{
    assert(t5_crc32(NULL, 0) == 0);
    assert(t5_crc32((const uint8_t *)"123456789", 9) == 0xcbf43926u);
    assert(t5_crc32((const uint8_t *)"\0", 1) == 0xd202ef8du);
    reset();
    uint8_t live = 0xff;
    t5_metadata_t out;
#define INVALID_API(a, buf) do { \
        assert(!t5_check_markers((a), (buf), &live)); \
        assert(!t5_blank((a), (buf))); \
        assert(!t5_load((a), (buf), clip, &out)); \
        assert(!reads && live == 0xffu); \
    } while (0)
    INVALID_API(NULL, scratch);
    INVALID_API(&api, NULL);
    INVALID_API(&api, scratch + 1);
    app_api_t bad = api;
    bad.abi_major = APP_ABI_MAJOR + 1u; INVALID_API(&bad, scratch);
    bad = api; bad.api_level = 1; INVALID_API(&bad, scratch);
    bad = api; --bad.api_size; INVALID_API(&bad, scratch);
    bad = api; bad.sys_storage_read = NULL; INVALID_API(&bad, scratch);
#undef INVALID_API
    assert(!t5_check_markers(&api, scratch, NULL));
    assert(!t5_load(&api, scratch, NULL, &out));
    assert(!t5_load(&api, scratch, clip, NULL));
    assert(!reads);
}

static void test_marker_histories(void)
{
    reset();
    expect_markers(2); /* A generation zero, B entirely FF. */
    for (unsigned addr = A; addr < B + SECTOR; addr += PAGE)
        assert(read_count(addr) >= 1);
    reset(); marker(A, 1, 2, 1); expect_markers(-1);
    reset(); memset(at(A), 0xff, 24); expect_markers(-1); /* both erased */
    marker(B, 0, 1, 0); expect_markers(-1); /* B only, not initialization */

    static const struct { uint32_t ga, gb; int live; } cases[] = {
        {0, 1, 4}, {1, 0, 2}, {11, 12, 4}, {12, 11, 2},
        {UINT32_MAX, 0, 4}, {0, UINT32_MAX, 2},
        {5, 5, -1}, {0, 2, -1}, {9, 3, -1}, {2, 0, -1},
        {UINT32_MAX, 1, -1}, {0, 0x80000000u, -1}, {0x80000000u, 0, -1},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        reset(); marker(A, cases[i].ga, 2, 0);
        marker(B, cases[i].gb, 4, 1);
        expect_markers(cases[i].live);
    }
    /* No S3 in either marker, including the older one. */
    for (unsigned i = 0; i < 2; ++i) {
        reset(); marker(A, 8, i ? 0 : 3, 0);
        marker(B, 9, i ? 3 : 1, 1);
        expect_markers(-1);
        reset(); marker(A, 0, 3, 0); expect_markers(-1);
    }
    /* Independent bank values, all legal firmware slots other than 3. */
    for (unsigned fw = 0; fw < 5; ++fw) {
        if (fw == 3) continue;
        for (unsigned bank = 0; bank < 5; ++bank) {
            reset(); marker(A, 0, fw, bank); expect_markers((int)fw);
        }
    }
    reset(); put32(at(A + 8), 1); marker_crc(A); expect_markers(2);
}

static void test_malformed_markers(void)
{
    for (unsigned addr = A; addr <= B; addr += SECTOR) {
        /* Each individual field must be checked, even if CRC is correct. */
        static const struct { unsigned offset; uint32_t value; } bad_words[] = {
            {0, 0x31504d46u}, {0, 0x32504d46u}, {0, 0xffffffffu}, {0, 0},
            {8, 0}, {8, 0x1d801u}, {8, UINT32_MAX},
        };
        for (unsigned i = 0; i < sizeof bad_words / sizeof bad_words[0]; ++i) {
            reset(); marker(B, 1, 4, 4);
            put32(at(addr + bad_words[i].offset), bad_words[i].value);
            marker_crc(addr); expect_markers(-1);
        }
        reset(); marker(B, 1, 4, 4); *at(addr + 17) ^= 1u;
        marker_crc(addr); expect_markers(-1);
        reset(); marker(B, 1, 4, 4); *at(addr + 19) ^= 1u;
        marker_crc(addr); expect_markers(-1);
        reset(); marker(B, 1, 4, 4); *at(addr + 16) = 5; *at(addr + 17) = 250;
        marker_crc(addr); expect_markers(-1);
        reset(); marker(B, 1, 4, 4); *at(addr + 18) = 5; *at(addr + 19) = 250;
        marker_crc(addr); expect_markers(-1);
        /* CRC binds every byte, including otherwise unconstrained image CRC. */
        for (unsigned off = 0; off < 24; ++off) {
            reset(); marker(B, 1, 4, 4); *at(addr + off) ^= 1u;
            expect_markers(-1);
        }
        /* Dirty sector outside the 24-byte marker, not just its first page. */
        static const unsigned tail[] = {24, 25, 255, 256, 2048, 4095};
        for (unsigned i = 0; i < sizeof tail / sizeof tail[0]; ++i) {
            reset(); marker(B, 1, 4, 4); *at(addr + tail[i]) = 0xfe;
            expect_markers(-1);
        }
    }
    /* Reject an erased-looking B with debris anywhere in its sector. */
    for (unsigned off = 0; off < SECTOR; off += PAGE) {
        reset(); *at(B + off + PAGE - 1) = 0xfe; expect_markers(-1);
    }
}

static void test_blank(void)
{
    reset(); memset(markers, 0xff, sizeof markers); /* blank is slot-only */
    assert(t5_blank(&api, scratch));
    assert(reads == sizeof slot / PAGE);
    for (unsigned addr = SLOT; addr < SLOT_END; addr += PAGE)
        assert(read_count(addr) == 1);
    /* One dirty byte in every possible sector, including the header sector. */
    for (unsigned addr = SLOT; addr < SLOT_END; addr += SECTOR) {
        reset(); *at(addr) = 0xfe; assert(!t5_blank(&api, scratch));
        reset(); *at(addr + SECTOR - 1) = 0; assert(!t5_blank(&api, scratch));
    }
    reset(); record(); assert(!t5_blank(&api, scratch));
}

static void test_record(void)
{
    reset(); record(); assert(load_result());
    for (unsigned addr = SLOT; addr < SLOT_END; addr += PAGE)
        assert(read_count(addr) >= 1); /* Every byte of Slot3 is validated. */
    for (unsigned addr = A; addr < B + SECTOR; addr += PAGE)
        assert(read_count(addr) >= 1);
    reset(); record(); marker(B, 1, 4, 3); assert(load_result());
    reset(); assert(!load_result()); /* No recording. */
    reset(); record(); memset(markers, 0xff, sizeof markers); assert(!load_result());
    reset(); record(); marker(B, 1, 3, 4); assert(!load_result());

    /* Metadata bounds and fixed fields, with recomputed CRC as needed. */
    static const struct { unsigned offset; uint32_t value; } bad_fields[] = {
        {0, 0x56523531u}, {4, 0}, {4, 2}, {8, 4095}, {8, 4097},
        {12, 16000}, {16, 2047}, {16, 2049}, {16, UINT32_MAX},
        {24, 4096}, {24, UINT32_MAX}, {28, 1}, {28, UINT32_MAX},
    };
    for (unsigned i = 0; i < sizeof bad_fields / sizeof bad_fields[0]; ++i) {
        reset(); record(); put32(at(META + bad_fields[i].offset), bad_fields[i].value);
        put32(at(META + 36), t5_crc32(at(META), 36)); assert(!load_result());
    }
    for (unsigned i = 0; i < META_LEN; ++i) {
        reset(); record(); *at(META + i) ^= 1u; assert(!load_result());
    }
    reset(); record(); put32(at(META + 32), 0); /* payload CRC wrong, metadata CRC right */
    put32(at(META + 36), t5_crc32(at(META), 36)); assert(!load_result());
    for (unsigned off = 0; off < PAYLOAD_LEN; off += PAGE) {
        reset(); record(); *at(PAYLOAD + off) ^= 1u; assert(!load_result());
        reset(); record(); *at(PAYLOAD + off + PAGE - 1) ^= 1u; assert(!load_result());
    }
    /* Dynamic fields are decoded little-endian; only P-P has a range limit. */
    reset(); record(); put32(at(META + 20), 0x89abcdefu); put32(at(META + 24), 0);
    put32(at(META + 36), t5_crc32(at(META), 36));
    t5_metadata_t out;
    assert(t5_load(&api, scratch, clip, &out));
    assert(out.freq_10hz == 0x89abcdefu && out.pp == 0 && out.payload_crc32 == 0x05917b00u);
}

static void test_dirty_boundaries(void)
{
    static const unsigned addresses[] = {
        SLOT, SLOT + 63, SLOT + PAGE - 1, SLOT + PAGE, META - 1,
        META + 40, META + 63, META + 64, PAYLOAD - 1,
        COMMIT + 1, COMMIT + PAGE - 1, COMMIT + PAGE, META + SECTOR - 1,
        META + SECTOR, SLOT_END - PAGE, SLOT_END - 1,
    };
    for (unsigned i = 0; i < sizeof addresses / sizeof addresses[0]; ++i) {
        reset(); record(); *at(addresses[i]) = 0xfe;
        assert(!load_result());
    }
    for (unsigned addr = META + SECTOR; addr < SLOT_END; addr += SECTOR) {
        reset(); record(); *at(addr + SECTOR - 1) = 0; assert(!load_result());
    }
}

static void test_power_cuts(void)
{
    reset();
    /* Model every possible byte-prefix cut during initial body programming.
     * Assume stable, valid preexisting firmware markers. No actual writer. */
    for (unsigned i = 0; i < META_LEN; ++i) {
        assert(!load_result()); *at(META + i) &= meta[i];
    }
    for (unsigned i = 0; i < PAYLOAD_LEN; ++i) {
        assert(!load_result()); *at(PAYLOAD + i) &= expected[i];
    }
    assert(!load_result()); /* both CRCs now correct, but commit absent */
    for (unsigned v = 0; v < 256; ++v) {
        if (v == 0xa5u) continue;
        *at(COMMIT) = (uint8_t)v;
        assert(!load_result()); /* all non-exact commits, incl. NOR tears */
    }
    *at(COMMIT) = 0xa5; assert(load_result());

    /* A commit alone must not salvage an incomplete/torn body. */
    reset(); *at(COMMIT) = 0xa5; assert(!load_result());
    memcpy(at(META), meta, META_LEN); assert(!load_result());
    for (unsigned n = PAGE; n < PAYLOAD_LEN; n += PAGE) {
        memcpy(at(PAYLOAD), expected, n); assert(!load_result());
    }
    /* Torn erase of an older clip: exact commit survives, body does not. */
    reset(); record(); memset(at(META), 0xff, PAGE); assert(!load_result());
    reset(); record(); memset(at(PAYLOAD + PAGE), 0xff, PAGE); assert(!load_result());
    reset(); record(); *at(COMMIT) = 0xff; assert(!load_result());

    /* A torn successor FMP3 marker blocks loading the otherwise valid clip. */
    reset(); record(); marker(B, 1, 4, 4);
    uint8_t complete[24]; memcpy(complete, at(B), sizeof complete);
    for (unsigned n = 1; n < sizeof complete; ++n) {
        memset(at(B), 0xff, sizeof complete); memcpy(at(B), complete, n);
        assert(!load_result());
    }
    memcpy(at(B), complete, sizeof complete); assert(load_result());
}

static void omit(uint32_t addr, unsigned pass, unsigned start, unsigned len)
{
    fault.addr = addr; fault.pass = pass; fault.start = start; fault.len = len;
}

static void test_read_failures(void)
{
    /* For FF scans, a missing byte, including the very last one, is failure. */
    static const unsigned blank_pages[] = {SLOT, META, PAYLOAD, COMMIT, SLOT_END - PAGE};
    for (unsigned i = 0; i < sizeof blank_pages / sizeof blank_pages[0]; ++i) {
        reset(); omit(blank_pages[i], 0, 0, PAGE);
        assert(!t5_blank(&api, scratch) && fault_hits == 1);
        reset(); omit(blank_pages[i], 0, PAGE - 1, 1);
        assert(!t5_blank(&api, scratch) && fault_hits == 1);
    }
    static const unsigned marker_pages[] = {A, A + PAGE, A + SECTOR - PAGE,
                                            B, B + PAGE, B + SECTOR - PAGE};
    for (unsigned i = 0; i < sizeof marker_pages / sizeof marker_pages[0]; ++i) {
        reset(); marker(B, 1, 4, 4); omit(marker_pages[i], 0, 0, PAGE);
        expect_markers(-1); assert(fault_hits == 1);
        reset(); omit(marker_pages[i], 0, PAGE - 1, 1);
        expect_markers(-1); assert(fault_hits == 1);
    }
    reset(); omit(B, 0, 0, PAGE); expect_markers(-1); assert(fault_hits == 1);
    reset(); omit(A, 0, 4, 1); expect_markers(-1); /* generation byte is zero */
    assert(fault_hits == 2); /* Complementary prefill detects a gap even here. */
    reset(); omit(A, 2, 0, PAGE); expect_markers(-1); assert(fault_hits == 1);
    reset(); marker(B, 1, 4, 4); omit(B, 2, 20, 1); expect_markers(-1);
    assert(fault_hits == 1);

    static const unsigned erased_pages[] = {SLOT, META - PAGE, COMMIT, COMMIT + PAGE,
                                            META + SECTOR, SLOT_END - PAGE};
    for (unsigned i = 0; i < sizeof erased_pages / sizeof erased_pages[0]; ++i) {
        reset(); record(); omit(erased_pages[i], 0, 0, PAGE);
        assert(!load_result() && fault_hits == 1);
        reset(); record(); omit(erased_pages[i], 0, PAGE - 1, 1);
        assert(!load_result() && fault_hits == 1);
    }
    reset(); record(); omit(META, 0, 28, 1); /* FM mode: a zero byte */
    assert(!load_result() && fault_hits == 2);
    reset(); record(); omit(META, 2, 0, PAGE);
    assert(!load_result() && fault_hits == 1);
    reset(); record(); omit(META, 1, 0, 1);
    assert(!load_result() && fault_hits == 1);
    for (unsigned addr = PAYLOAD; addr < COMMIT; addr += PAGE) {
        reset(); record(); omit(addr, 0, 0, PAGE);
        assert(!load_result() && fault_hits == 2);
        reset(); record(); omit(addr, 0, PAGE - 1, 1);
        assert(!load_result() && fault_hits == 2);
        reset(); record(); omit(addr, 2, 0, 1); /* every second-read omission fails */
        assert(!load_result() && fault_hits == 1);
        reset(); record(); omit(addr, 1, 1, 1); /* first-read wrong nonzero byte */
        assert(!load_result() && fault_hits == 1);
    }
    reset(); record(); omit(PAYLOAD, 0, 0, 1); /* payload[0] is actually zero */
    assert(!load_result() && fault_hits == 2);
}

int main(void)
{
    make_metadata();
    test_api_and_crc();
    test_marker_histories();
    test_malformed_markers();
    test_blank();
    test_record();
    test_dirty_boundaries();
    test_power_cuts();
    test_read_failures();
    puts("test_t5_record: CRC, strict FMP3 histories, whole-slot validation, power cuts and read faults OK");
    return 0;
}
