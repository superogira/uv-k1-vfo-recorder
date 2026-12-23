/* Record controller, stock Fusion v7.0.0. NO writable radio build.
 * The complete state machine below can be exercised with HOST_TEST and
 * RECORDER_RECORD_HOST_MODEL. ARM entry cannot reach it, even if both
 * flags are supplied: NOR pause/IRQ coexistence, SPI/ADC/BK WCET and stack
 * margin are not qualified. No app installation/release is authorized. */
#include "recorder_store.h"
#include "recorder_wire.h"
#include "recorder_capture.h"

#if defined(HOST_TEST) && defined(RECORDER_RECORD_HOST_MODEL) && \
    !defined(__arm__) && !defined(__thumb__)
#define RECORD_HOST_MODEL 1
#else
#define RECORD_HOST_MODEL 0
#endif

#define MARKER_A 0x100000u
#define MARKER_B 0x101000u
#define SECTOR   0x1000u
#define MIN_STACK 3456u
#define DRAIN_STEPS 4096u
/* SIMULATED admission bounds only; these are NOT measured target WCET.
 * Charge one bound for EACH actual micro-operation (including CRC slices,
 * page setup and transition bookkeeping), not once per callback. */
#define MODEL_OP_CYCLES 1200u
#define MODEL_SQL_CYCLES 4000u
#define CRC_SLICE 8u

_Static_assert(REC_CAPTURE_PAGE_BYTES == RS_PAGE_SIZE &&
               REC_CAPTURE_CLIP_BYTES == RS_PAYLOAD_MAX &&
               REC_CAPTURE_CLIP_SAMPLES == 2u * RS_PAYLOAD_MAX,
               "capture/store geometry");

static void draw(const app_api_t *a, const char *title, const char *hint)
{
    a->display_clear();
    a->print_bold(title, 0, 127, 1);
    a->print_tiny(hint, 2, 41, false, true);
    a->print_tiny("EXIT: Main", 2, 49, false, true);
    a->blit_full();
}

static void checking(const app_api_t *a, const char *title)
{
    /* Display recovery instructions BEFORE any exclusive wire operation.
     * On BLOCKED there must be no renderer, key scan, storage API or normal
     * overlay return (the loader itself may write the journal). */
    a->display_clear();
    a->print_bold(title, 0, 127, 0);
    a->print_tiny("Do not switch off", 2, 15, false, true);
    a->print_tiny("If stuck >10s: power off", 2, 31, false, true);
    a->print_tiny("Hold EXIT on power-on", 2, 44, false, true);
    a->blit_full();
}

__attribute__((noreturn))
static void blocked_stop(void)
{
#if RECORD_HOST_MODEL
    extern void recorder_record_host_blocked(void) __attribute__((weak));
    if (recorder_record_host_blocked) recorder_record_host_blocked();
#endif
    for (;;) __asm volatile("" ::: "memory");
}

static bool equal(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool erased(const uint8_t *p, unsigned n)
{
    while (n--) if (*p++ != 0xffu) return false;
    return true;
}

typedef enum { PAGE_IDLE, PAGE_INTENT, PAGE_START, PAGE_PAYLOAD, PAGE_CRC } page_state_t;

typedef struct {
    const app_api_t *api;
    recorder_wire_t wire;
    rs_scratch_t scratch;
    recorder_capture_t capture;
    rs_metadata_t pending[RS_EXTENT_COUNT];
    uint8_t intents[RS_EXTENT_COUNT][RS_INTENT_SIZE];
    uint8_t packed[RS_META_SIZE];
    const recorder_capture_page_t *page;
    unsigned first, completed, offset, crc_pos;
    uint32_t freq, crc;
    page_state_t state;
    bool active, failed, blocked;
} record_t;

static bool fail(record_t *r)
{
    const recorder_wire_result_t status = recorder_wire_abort(&r->wire);
    r->blocked |= status == REC_WIRE_BLOCKED || recorder_wire_cs_held(&r->wire);
    r->active = false;
    r->failed = true;
    return false;
}

static bool wire_ok(record_t *r, recorder_wire_result_t status)
{
    if (status == REC_WIRE_OK) return true;
    r->blocked |= status == REC_WIRE_BLOCKED;
    return fail(r);
}

/* Read the same page by independent paths. Fill the resident DMA buffer with
 * the complement of the direct bytes: short/no-copy resident reads cannot
 * appear equal. Repeated matching wrong data is inherently undetectable. */
static bool compared_page(record_t *r, uint32_t addr)
{
    rs_scratch_t *s = &r->scratch;
    if (r->active || r->failed) return fail(r);
    for (unsigned i = 0; i < RS_PAGE_SIZE; i += REC_WIRE_CHUNK)
        if (!wire_ok(r, recorder_wire_read(&r->wire, addr+i, s->verify+i,
                                           REC_WIRE_CHUNK))) return false;
    for (unsigned i = 0; i < RS_PAGE_SIZE; ++i)
        ((volatile uint8_t *)s->page)[i] = (uint8_t)~s->verify[i];
    r->api->sys_storage_read(addr, s->page, RS_PAGE_SIZE);
    for (unsigned i = 0; i < RS_PAGE_SIZE; ++i)
        if (s->page[i] != s->verify[i]) {
            /* A resident read failure may have left the physical bus busy.
             * Do not classify the byte mismatch as a safe idle refusal. */
            if (recorder_wire_probe(&r->wire, r->api->cycles_48mhz) != REC_WIRE_OK)
                r->blocked = true;
            return fail(r);
        }
    return true;
}

/* A marker sector consists of precisely one FMP3 record or all FF. Firmware
 * slot and config bank are independent; S4 as a firmware slot is a veto in
 * EITHER valid marker, including the older generation. */
static bool marker(record_t *r, uint32_t addr, uint32_t *generation, uint8_t *slot)
{
    if (!compared_page(r, addr)) return false;
    const uint8_t *p = r->scratch.page;
    if (erased(p, RS_PAGE_SIZE)) {
        *slot = 0xffu;
        *generation = 0u;
    } else {
        const uint32_t size = get32(p+8);
        if (get32(p) != UINT32_C(0x33504d46) || !size || size > 0x1d800u ||
            p[16] >= 4u || (p[16] ^ p[17]) != 0xffu || p[18] >= 5u ||
            (p[18] ^ p[19]) != 0xffu || get32(p+20) != rs_crc32(p,20u) ||
            !erased(p+24, RS_PAGE_SIZE-24u)) return fail(r);
        *slot = p[16];
        *generation = get32(p+4);
    }
    for (uint32_t off = RS_PAGE_SIZE; off < SECTOR; off += RS_PAGE_SIZE)
        if (!compared_page(r, addr+off) || !erased(p, RS_PAGE_SIZE)) return fail(r);
    return true;
}

static bool markers_m(record_t *r)
{
    uint32_t ga, gb;
    uint8_t sa, sb;
    if (!marker(r, MARKER_A, &ga, &sa) || !marker(r, MARKER_B, &gb, &sb) ||
        sa == 0xffu) return fail(r);
    if (sb == 0xffu) return (ga == 0u && sa == 0u) || fail(r);
    if (gb - ga == 1u) return sb == 0u || fail(r);
    if (ga - gb == 1u) return sa == 0u || fail(r);
    return fail(r);
}

static bool fm(record_t *r)
{
    app_beam_channel_t ch;
    ch.modulation = 0xffu;
    r->api->beam_get(&ch);
    r->freq = r->api->rx_freq();
    return ch.modulation == RS_MODE && r->freq && r->freq < RS_FREQ_LIMIT;
}

/* Fresh exact NOR/status, BOTH FMP3 marker sectors, every S4 byte, directory.
 * An erased observation is not permission. A recognized recorder manifest
 * is not a firmware reservation either: MENU confirms that independently.
 * No read outside S4/marker pair; S3 is never accessed by this controller. */
static bool preflight(record_t *r, rs_slot_state_t *kind, unsigned *next)
{
    rs_directory_t d;
    if (r->failed || !fm(r) ||
        !wire_ok(r, recorder_wire_probe(&r->wire, r->api->cycles_48mhz)) ||
        !markers_m(r)) return fail(r);
    *kind = rs_scan(r->api, &r->scratch, &d);
    if (*kind == RS_SLOT_UNKNOWN) return fail(r);
    *next = d.next_index;
    /* Valid metadata alone is not a proof of readable committed payload. */
    for (unsigned i = 0; i < RS_EXTENT_COUNT; ++i)
        if (d.extent[i] == RS_EXTENT_VALID) {
            rs_metadata_t m;
            if (!rs_validate_clip(r->api, &r->scratch, i, &m)) return fail(r);
        }
    /* Bind the directory's claimed ownership and unused suffix to the
     * actual dual-path bytes too, not only to a separate resident scan.
     * All readers still require stable flash during the preflight. */
    rs_pack_manifest(r->packed);
    for (uint32_t addr = RS_SLOT_BASE; addr < RS_SLOT_END; addr += RS_PAGE_SIZE) {
        if (!compared_page(r, addr)) return false;
        const uint8_t *p = r->scratch.page;
        if (*kind == RS_SLOT_ERASED || addr < RS_MANIFEST_ADDR || addr >= RS_TAIL_BASE ||
            (addr >= RS_DESCRIPTOR_BASE + *next * RS_DESCRIPTOR_STRIDE && addr < RS_PAYLOAD_BASE) ||
            (addr >= RS_PAYLOAD_BASE + *next * RS_EXTENT_SIZE && addr < RS_TAIL_BASE)) {
            if (!erased(p, RS_PAGE_SIZE)) return fail(r);
        } else if (addr == RS_MANIFEST_ADDR) {
            for (unsigned i = 0; i < RS_MANIFEST_SIZE; ++i)
                if (p[i] != r->packed[i]) return fail(r);
            if (!erased(p + RS_MANIFEST_SIZE, RS_PAGE_SIZE - RS_MANIFEST_SIZE)) return fail(r);
        } else if (addr == RS_MANIFEST_COMMIT) {
            if (p[0] != RS_COMMIT_VALUE || !erased(p+1, RS_PAGE_SIZE-1u)) return fail(r);
        }
    }
    return wire_ok(r, recorder_wire_probe(&r->wire, r->api->cycles_48mhz));
}

static bool begin(record_t *r, recorder_wire_region_t region, unsigned index,
                  unsigned offset, const uint8_t *data, unsigned len)
{
    if (r->failed || r->active || recorder_wire_program_begin(&r->wire, region,
              index, offset, data, len) != REC_WIRE_MORE) return fail(r);
    r->active = true;
    return true;
}

/* Advance exactly one physical wire step. A fault latches permanently. */
static bool advance_wire(record_t *r)
{
    if (!r->active) return fail(r);
    const recorder_wire_result_t status = recorder_wire_program_step(&r->wire);
    if (status == REC_WIRE_MORE) return true;
    r->active = false;
    return wire_ok(r, status);
}

static bool program(record_t *r, recorder_wire_region_t region, unsigned index,
                    const uint8_t *data, unsigned len)
{
    if (!begin(r, region, index, 0u, data, len)) return false;
    for (unsigned i = 0; i < DRAIN_STEPS; ++i) {
        if (!advance_wire(r)) return false;
        if (!r->active) return true;
    }
    return fail(r);
}

static bool reserve(record_t *r)
{
    rs_pack_manifest(r->packed);
    return program(r, REC_WIRE_MANIFEST, 0u, r->packed, RS_MANIFEST_SIZE) &&
           program(r, REC_WIRE_SEAL_MANIFEST, 0u, NULL, 0u);
}

/* Capture output is provisional until the entire run succeeds, including
 * residual pages and acquisition cleanup. No metadata/commit while sampling.
 * Each extent gets exactly one intent, then sequential payload pages; the
 * seven metadata summaries live in RAM until after a successful run. */
static bool valid_page(const record_t *r, const recorder_capture_page_t *p)
{
    if (!p || r->first + r->completed >= RS_EXTENT_COUNT ||
        p->clip != r->completed || p->offset != r->offset ||
        !p->bytes || p->bytes > RS_PAGE_SIZE || p->offset % RS_PAGE_SIZE ||
        p->offset + p->bytes > RS_PAYLOAD_MAX) return false;
    if (!p->samples)
        return p->bytes == RS_PAGE_SIZE && p->pp == 0u &&
               p->offset + p->bytes < RS_PAYLOAD_MAX;
    return p->samples <= REC_CAPTURE_CLIP_SAMPLES && p->pp <= RS_MAX_PP &&
           p->offset + p->bytes == (p->samples + 1u) / 2u &&
           (!(p->samples & 1u) || !(p->data[p->bytes-1u] & 0xf0u));
}

static bool start_page(record_t *r, const recorder_capture_page_t *p)
{
    if (!valid_page(r, p) || r->active || r->state != PAGE_IDLE) return fail(r);
    r->page = p;
    if (!r->offset) {
        const unsigned i = r->first + r->completed;
        r->crc = RS_CRC32_INIT;
        r->state = PAGE_INTENT;
        return begin(r, REC_WIRE_INTENT, i, 0u, r->intents[r->completed],
                     RS_INTENT_SIZE);
    }
    r->state = PAGE_START;
    return true;
}

/* Exactly one charged RAM action, wire step or small CRC slice. Page data
 * remains immutable in the capture FIFO until PAGE_IDLE is reached. */
static bool progress(record_t *r, const recorder_capture_page_t *p)
{
    if (r->failed) return false;
    if (r->state == PAGE_IDLE) return start_page(r, p);
    if (p != r->page) return fail(r);
    switch (r->state) {
    case PAGE_INTENT:
        if (!advance_wire(r)) return false;
        if (!r->active) r->state = PAGE_START;
        return true;
    case PAGE_START:
        r->state = PAGE_PAYLOAD;
        return begin(r, REC_WIRE_PAYLOAD, r->first+r->completed,
                     p->offset, p->data, p->bytes);
    case PAGE_PAYLOAD:
        if (!advance_wire(r)) return false;
        if (!r->active) { r->state = PAGE_CRC; r->crc_pos = 0u; }
        return true;
    case PAGE_CRC: {
        unsigned n = p->bytes - r->crc_pos;
        if (n > CRC_SLICE) n = CRC_SLICE;
        r->crc = rs_crc32_update(r->crc, p->data + r->crc_pos, n);
        r->crc_pos += n;
        if (r->crc_pos != p->bytes) return true;
        r->offset += p->bytes;
        if (p->samples) {
            rs_metadata_t *m = &r->pending[r->completed++];
            m->samples = p->samples;
            m->payload_bytes = r->offset;
            m->freq_10hz = r->freq;
            m->pp = p->pp;
            m->payload_crc32 = ~r->crc;
            r->offset = 0u;
        }
        r->page = NULL;
        r->state = PAGE_IDLE;
        return true;
    }
    default: return fail(r);
    }
}

static uint8_t step(void *ctx, const recorder_capture_page_t *p, uint16_t budget)
{
    record_t *r = ctx;
    if (r->failed || (!p && r->state != PAGE_IDLE)) goto fault;
    if (!p) return 0u;
    const uint32_t start = r->api->cycles_48mhz();
    unsigned charged = 0u;
    /* Each admitted action is separately timed and charged; the modeled
     * charge also independently bounds iteration if the clock freezes.
     * MORE remains exclusive across sample intervals (including CS low).
     * That pause is deliberately permitted only in the host model. */
    while (charged + MODEL_OP_CYCLES <= budget) {
        const uint32_t before = r->api->cycles_48mhz();
        if (before - start > (unsigned)budget - MODEL_OP_CYCLES) break;
        if (!progress(r, p)) goto fault;
        const uint32_t after = r->api->cycles_48mhz();
        charged += MODEL_OP_CYCLES;
        if (after - before > MODEL_OP_CYCLES || after - start > budget) goto fault;
        if (r->state == PAGE_IDLE) return REC_CAPTURE_RELEASE;
    }
    if (!charged && r->active) goto fault;
    return r->active ? REC_CAPTURE_BUS_HELD : 0u;
fault:
    fail(r);
    return REC_CAPTURE_STEP_FAULT;
}

static bool drain_page(record_t *r, const recorder_capture_page_t *p)
{
    for (unsigned i = 0; i < DRAIN_STEPS; ++i) {
        if (!progress(r, p)) return false;
        if (r->state == PAGE_IDLE) return true;
    }
    return fail(r);
}

static uint8_t quiesce(void *ctx, bool aborting)
{
    record_t *r = ctx;
    /* On every fault, abort before resident audio close/mute. Abort sends no
     * new PP; if WREN might have occurred the wire latches BLOCKED. Capture
     * restores its ADC/DAC and audio hardware even on BLOCKED (the audited
     * mute/close services don't use NOR). Control then forbids loader return. */
    if (aborting || r->failed) {
        fail(r);
        return REC_CAPTURE_STEP_FAULT;
    }
    if (r->state == PAGE_IDLE) return r->active ? (fail(r), REC_CAPTURE_STEP_FAULT) : 0u;
    return drain_page(r, r->page) ? REC_CAPTURE_RELEASE : REC_CAPTURE_STEP_FAULT;
}

static bool record_run(record_t *r, unsigned first)
{
    static const uint16_t steps[89] = {
        7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
        73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
        449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
        2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
        7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
        24623,27086,29794,32767
    };
    static const int8_t indices[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};
    if (r->failed || r->active || first >= RS_EXTENT_COUNT) return fail(r);
    r->first = first;
    r->completed = r->offset = 0u;
    r->state = PAGE_IDLE;
    r->page = NULL;
    for (unsigned i = first; i < RS_EXTENT_COUNT; ++i)
        if (!rs_pack_intent(i, r->intents[i-first])) return fail(r);
    const recorder_capture_config_t cfg = {
        .clip_limit = (uint16_t)(RS_EXTENT_COUNT - first),
        .sql_cycles = MODEL_SQL_CYCLES,
        .step_cycles = MODEL_OP_CYCLES,
        .step = step, .ctx = r, .quiesce = quiesce, .listen = true
    };
    const recorder_capture_result_t result = recorder_capture_run(&r->capture,
        r->api, steps, indices, &cfg);
    if (result != REC_CAPTURE_OK || r->failed || r->active) return fail(r);
    const recorder_capture_page_t *p;
    while ((p = recorder_capture_peek(&r->capture))) {
        if (!drain_page(r, p)) return false;
        recorder_capture_release(&r->capture);
    }
    if (r->offset || r->state != PAGE_IDLE ||
        r->completed != r->capture.clip_count) return fail(r);
    uint32_t samples = 0u;
    for (unsigned i = 0; i < r->completed; ++i) samples += r->pending[i].samples;
    if (samples != r->capture.total_samples) return fail(r);
    /* Only now may metadata and commit be programmed. The transport checks
     * all-FF whole pages and exact readback, with no retry on any failure.
     * If a later commit fails, already valid prefix clips stay committed. */
    for (unsigned i = 0; i < r->completed; ++i) {
        const unsigned slot = first+i;
        if (!rs_pack_metadata(slot, &r->pending[i], r->packed) ||
            !program(r, REC_WIRE_METADATA, slot, r->packed, RS_META_SIZE) ||
            !program(r, REC_WIRE_SEAL_CLIP, slot, NULL, 0u)) return fail(r);
    }
    return true;
}

/* Retain for object/stack size inspection on ARM, but only host app_main can
 * call it. Recording is modal: keys/rendering are handled between runs,
 * never while sampling or while transport MORE. EXIT returns to the main
 * screen via the loader's EXIT_TO_MAIN setting. No timeout. */
__attribute__((noinline, used))
static void model_main(const app_api_t *a)
{
    record_t r = { .api = a };
    bool confirm = false, reserved = false, armed = false;
    rs_slot_state_t kind;
    unsigned next = RS_EXTENT_COUNT;
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) return;
    if (!fm(&r)) {
        r.failed = true;
        draw(a, "FM REQUIRED", "No recording");
    } else draw(a, "PAUSED", "MENU: check S4");
    for (;;) {
        if (r.blocked) blocked_stop();
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) return;
        if (!r.failed && key != prev && key == APP_KEY_MENU && !reserved) {
            checking(a, "CHECKING S4");
            if (!preflight(&r, &kind, &next)) goto failed;
            if (!confirm) {
                confirm = true;
                a->display_clear();
                a->print_bold("RESERVE S4?", 0, 127, 0);
                a->print_tiny("Native live slot M?", 2, 16, false, true);
                a->print_tiny("Never flash/erase S4", 2, 25, false, true);
                a->print_tiny("MENU: confirm reserve", 2, 41, false, true);
                a->print_tiny("EXIT: Main (cancel)", 2, 49, false, true);
                a->blit_full();
            } else {
                /* MENU after key release is fresh operator confirmation of
                 * native live M and exclusive reservation (not an API fact).
                 * Fresh full preflight above precedes the first mutation. */
                if (kind == RS_SLOT_ERASED && !reserve(&r)) goto failed;
                reserved = true;
                confirm = armed = false;
                draw(a, next == RS_EXTENT_COUNT ? "S4 FULL" : "PAUSED",
                     next == RS_EXTENT_COUNT ? "No erase" : "F: arm / pause");
            }
        } else if (!r.failed && key != prev && key == APP_KEY_F) {
            confirm = false;
            if (reserved && next < RS_EXTENT_COUNT) {
                if (!armed) {
                    unsigned fresh;
                    checking(a, "CHECKING S4");
                    if (!preflight(&r, &kind, &fresh) || kind != RS_SLOT_OCCUPIED ||
                        fresh != next || fresh >= RS_EXTENT_COUNT) goto failed;
                }
                armed = !armed;
                draw(a, armed ? "ARMED" : "PAUSED", "F: arm / pause");
            } else draw(a, "PAUSED", reserved ? "S4 full" : "MENU: check S4");
        }
        if (armed && (a->bk_read(0x0cu) & 2u)) {
            /* Full dual-path preflight has already run immediately before
             * arming. No slot changes are allowed while this modal app runs.
             * Each program operation still checks status and its whole page.
             * Leave the Armed screen up: a full redraw at carrier onset
             * delays acquisition, just like a slot survey would. */
            if (!record_run(&r, next)) goto failed;
            next += r.completed;
            armed = false; /* fresh check required before another run */
            draw(a, next == RS_EXTENT_COUNT ? "S4 FULL" : "PAUSED",
                 next == RS_EXTENT_COUNT ? "No erase" : "F: arm / recheck");
        }
        prev = key;
        a->delay_ms(40u);
        continue;
failed:
        fail(&r);
        if (r.blocked) blocked_stop();
        confirm = armed = false;
        draw(a, "REC BLOCKED", "No retry; EXIT");
        prev = key;
    }
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3u ||
        a->api_size < offsetof(app_api_t, cycles_48mhz) + sizeof a->cycles_48mhz ||
        !a->display_clear || !a->print_bold || !a->print_tiny || !a->blit_full ||
        !a->get_key || !a->delay_ms || !a->backlight_on) return;
    a->backlight_on();
    if (a->status_clear && a->blit_status) {
        a->status_clear();
        a->print_tiny("VFO Record  S4", 2, 0, true, true);
        a->blit_status();
    }
    if (RECORD_HOST_MODEL && a->sys_stack_free_now && a->sys_stack_free_now() >= MIN_STACK &&
        equal(a->sys_edition, "Fusion") && equal(a->sys_version, "F4HWN v7.0.0") &&
        equal(a->sys_build_commit, "f6f34cbc") && a->sys_storage_read &&
        a->rx_freq && a->beam_get && a->bk_read && a->cycles_48mhz &&
        a->audio_path && a->set_af && a->af_capture_open && a->af_capture_close) {
        model_main(a);
        return;
    }
    draw(a, "PAUSED / NO WRITE", "Qualification required");
    /* Even F and MENU cannot authorize a real-radio write. */
    while (a->get_key() != APP_KEY_EXIT) a->delay_ms(40u);
}
