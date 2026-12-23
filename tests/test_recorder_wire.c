/* Exercise the S4 transport with a NOR model, not physical SPI. */
#include "recorder_wire.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define CS 8u
#define MARK 0x100000u
#define MARK_SIZE 8192u
static uint8_t flash[0x20000], marker[MARK_SIZE], frame[260];
static unsigned n, pp, wrens, reads, mask, busy;
static uint32_t tick, pp_addr;
static unsigned pp_len;
static bool selected, rx, wel, refuse_wel, stuck_busy, corrupt, foreign, guard_bad, frozen, cs_stuck;
static uint8_t next_rx;

static uint8_t *at(uint32_t addr, unsigned len)
{
    if (addr - REC_WIRE_S4_BASE <= sizeof flash - len)
        return flash + (addr - REC_WIRE_S4_BASE);
    assert(addr - MARK <= sizeof marker - len);
    return marker + (addr - MARK);
}

static uint32_t address(void)
{
    assert(n >= 4);
    return (uint32_t)frame[1] << 16 | (uint32_t)frame[2] << 8 | frame[3];
}

static bool whitelisted(uint32_t addr, unsigned len)
{
    if (addr == 0xa1000u) return len == 64;
    if (addr == 0xa1100u) return len == 1 && frame[4] == 0xa5;
    for (unsigned i = 0; i < 7; ++i) {
        if (addr == 0xa1200u + i * 512u) return len == 16;
        if (addr == 0xa1300u + i * 512u) return len == 64;
        uint32_t off = addr - (0xa2000u + i * 16384u);
        if (off == 0x3f00u) return len == 1 && frame[4] == 0xa5;
        if (off < 16000u && !(off & 255u)) return len <= 256 && off + len <= 16000;
    }
    return false;
}

uint32_t recorder_wire_host_read32(uint32_t addr)
{
    switch (addr) {
    case 0x40021034: case 0x40021038: case 0x40020044: case 0x40020058: return 1;
    case 0x4002103c: return 1u << 14;
    case 0x50000000: return 0x6a;
    case 0x50000020: return 0x998;
    case 0x50000010: return selected || cs_stuck ? 0 : CS;
    case 0x50000014: return selected ? 0 : CS;
    case 0x40003800: return guard_bad ? 0 : 0x347;
    case 0x40003808: return 2u | (rx ? 1u : 0u);
    case 0x4000380c: assert(selected && rx && mask); rx = false; return next_rx;
    case 0x50000004: case 0x40003804: case 0x4000381c: case 0x40020000:
    case 0x40020048: case 0x4002005c: case 0xe000e200: return 0;
    default: assert(!"Unexpected register read"); return 0;
    }
}

void recorder_wire_host_write32(uint32_t addr, uint32_t value)
{
    assert(mask && value == CS && !rx);
    if (addr == 0x50000028) { assert(!selected); selected = true; n = 0; return; }
    assert(addr == 0x50000018 && selected && n);
    selected = false;
    switch (frame[0]) {
    case 0x03: assert(n > 4 && n <= 36 && !busy); ++reads; break;
    case 0x05: case 0x35: case 0x15: assert(n == 2); break;
    case 0x9f: assert(n == 4); break;
    case 0x06: assert(n == 1 && !wel && !busy); ++wrens; wel = !refuse_wel; break;
    case 0x02: {
        assert(n > 4 && wel && !busy && whitelisted(address(), n - 4));
        pp_addr = address(); pp_len = n - 4; ++pp;
        uint8_t *dest = at(pp_addr, pp_len);
        for (unsigned i = 0; i < pp_len; ++i) { assert(dest[i] == 255); dest[i] &= frame[i + 4]; }
        if (corrupt) dest[0] ^= 1;
        wel = false; busy = 3;
        break;
    }
    default: assert(!"Forbidden NOR command");
    }
}

void recorder_wire_host_write8(uint32_t addr, uint8_t value)
{
    assert(addr == 0x4000380c && mask && selected && !rx && n < sizeof frame);
    frame[n++] = value; rx = true; next_rx = 255;
    if (n == 1) return;
    switch (frame[0]) {
    case 0x05: next_rx = (uint8_t)(busy ? 1u : wel ? 2u : 0u);
        if (busy && !stuck_busy) --busy;
        break;
    case 0x35: case 0x15: next_rx = 0; break;
    case 0x9f: { static const uint8_t id[] = {0x85, 0x20, 0x15}; next_rx = foreign ? 0 : id[n - 2]; break; }
    case 0x03: if (n > 4) next_rx = *at(address() + n - 5, 1); break;
    }
}

uint32_t recorder_wire_host_irq_save(void) { unsigned old = mask; mask = 1; return old; }
void recorder_wire_host_irq_restore(uint32_t pm) { assert(mask); mask = pm; }

static uint32_t clock_now(void) { if (!frozen) tick += 48; return tick; }

static recorder_wire_t reset(void)
{
    memset(flash, 255, sizeof flash);
    memset(marker, 255, sizeof marker);
    n = pp = wrens = reads = busy = mask = tick = 0;
    selected = rx = wel = refuse_wel = stuck_busy = corrupt = foreign = guard_bad = frozen = cs_stuck = false;
    return (recorder_wire_t){0};
}

static recorder_wire_result_t finish(recorder_wire_t *w)
{
    for (unsigned i = 0; i < 2048; ++i) {
        recorder_wire_result_t r = recorder_wire_program_step(w);
        assert(mask == 0 && selected == recorder_wire_cs_held(w));
        if (r != REC_WIRE_MORE) return r;
    }
    assert(!"Unbounded operation"); return REC_WIRE_BLOCKED;
}

static void program(recorder_wire_t *w, recorder_wire_region_t kind, unsigned slot,
                    unsigned off, const uint8_t *data, unsigned len, uint32_t expected)
{
    assert(recorder_wire_program_begin(w, kind, slot, off, data, len) == REC_WIRE_MORE);
    uint8_t unused;
    assert(recorder_wire_read(w, MARK, &unused, 1) == REC_WIRE_MORE);
    assert(finish(w) == REC_WIRE_OK && pp_addr == expected && pp_len == (len ? len : 1));
    if (len) assert(!memcmp(at(expected, len), data, len));
}

int main(void)
{
    static uint8_t payload[256]; memset(payload, 0x5a, sizeof payload);
    recorder_wire_t w = reset();
    assert(recorder_wire_probe(&w, clock_now) == REC_WIRE_OK);
    tick = UINT32_MAX - 100;
    uint8_t sample[32];
    assert(recorder_wire_read(&w, MARK, sample, 32) == REC_WIRE_OK && sample[0] == 255);
    assert(recorder_wire_read(&w, 0x101fffu, sample, 2) == REC_WIRE_GUARD);
    assert(recorder_wire_read(&w, 0x9ffffu, sample, 32) == REC_WIRE_GUARD);
    for (unsigned i = 0; i < 7; ++i) {
        program(&w, REC_WIRE_INTENT, i, 0, payload, 16, 0xa1200u + 512u * i);
        program(&w, REC_WIRE_PAYLOAD, i, 15872, payload, 128, 0xa2000u + 16384u * i + 15872u);
        program(&w, REC_WIRE_METADATA, i, 0, payload, 64, 0xa1300u + 512u * i);
        program(&w, REC_WIRE_SEAL_CLIP, i, 0, NULL, 0, 0xa5f00u + 16384u * i);
    }
    program(&w, REC_WIRE_MANIFEST, 0, 0, payload, 64, 0xa1000);
    program(&w, REC_WIRE_SEAL_MANIFEST, 0, 0, NULL, 0, 0xa1100);
    assert(pp == 30 && wrens == pp && reads > 0);
    assert(recorder_wire_program_begin(&w, REC_WIRE_PAYLOAD, 7, 0, payload, 256) == REC_WIRE_GUARD);
    assert(recorder_wire_program_begin(&w, REC_WIRE_PAYLOAD, 0, 15872, payload, 129) == REC_WIRE_GUARD);
    assert(recorder_wire_program_begin(&w, REC_WIRE_PAYLOAD, 0, 1, payload, 1) == REC_WIRE_GUARD);
    assert(recorder_wire_program_begin(&w, REC_WIRE_MANIFEST, 1, 0, payload, 64) == REC_WIRE_GUARD);
    assert(recorder_wire_program_begin(&w, REC_WIRE_SEAL_CLIP, 0, 0, payload, 1) == REC_WIRE_GUARD);
    assert(pp == 30 && wrens == 30);

    w = reset(); foreign = true;
    assert(recorder_wire_probe(&w, clock_now) == REC_WIRE_UNKNOWN && !wrens);
    w = reset(); guard_bad = true;
    assert(recorder_wire_probe(&w, clock_now) == REC_WIRE_BLOCKED && !wrens && !selected);
    w = reset(); cs_stuck = true;
    assert(recorder_wire_probe(&w, clock_now) == REC_WIRE_BLOCKED && !wrens && !selected);
    w = reset(); frozen = true;
    assert(recorder_wire_probe(&w, clock_now) == REC_WIRE_GUARD && !wrens && !selected);
    w = reset(); assert(recorder_wire_probe(&w, clock_now) == REC_WIRE_OK);
    assert(recorder_wire_program_begin(&w, REC_WIRE_PAYLOAD, 0, 0, payload, 256) == REC_WIRE_MORE);
    for (unsigned i = 0; !selected; ++i) { assert(i < 20); assert(recorder_wire_program_step(&w) == REC_WIRE_MORE); }
    cs_stuck = true; /* physical pin stays low when output is raised */
    assert(finish(&w) == REC_WIRE_BLOCKED && pp == 1);
    assert(*at(0xa5f00, 1) == 255);
    for (unsigned f = 0; f < 6; ++f) {
        w = reset(); assert(recorder_wire_probe(&w, clock_now) == REC_WIRE_OK);
        *at(0xa20ff, 1) = f == 0 ? 0 : 255;
        refuse_wel = f == 1; stuck_busy = f == 2; corrupt = f == 3;
        assert(recorder_wire_program_begin(&w, REC_WIRE_PAYLOAD, 0, 0, payload, 256) == REC_WIRE_MORE);
        if (f == 4) {
            assert(recorder_wire_abort(&w) == REC_WIRE_GUARD && !wrens && !pp);
        } else if (f == 5) {
            for (unsigned i = 0; !selected; ++i) { assert(i < 20); assert(recorder_wire_program_step(&w) == REC_WIRE_MORE); }
            assert(recorder_wire_abort(&w) == REC_WIRE_BLOCKED && pp == 1 && pp_len == 16);
        } else {
            assert(finish(&w) == ((f == 0 || f == 3) ? REC_WIRE_MISMATCH : REC_WIRE_BLOCKED));
            assert(wrens == (f != 0) && pp == (f >= 2));
        }
        assert(!selected && !mask);
        assert(recorder_wire_program_step(&w) < 0); /* No retry. */
        assert(*at(0xa5f00, 1) == 255 && *at(0xa0000, 1) == 255);
    }
    puts("test_recorder_wire: address whitelist, NOR faults, bounds and abort OK");
    return 0;
}
