/* Diagnostic 4: read-only full survey of firmware slots 1..4.
 * A blank observation is NOT ownership or permission to erase/program a slot. */
#include "app_api.h"
#ifdef STAGE_T4A
#include "t5_record.h"
#define STATUS_TEXT "VFO REC T4A  READ ONLY"
#else
#define STATUS_TEXT "VFO REC T4  READ ONLY"
#endif

#define FIRST_SLOT 1u
#define LAST_SLOT 4u
#define SLOT_BASE 0x020000u
#define SLOT_SIZE 0x020000u
#define SECTOR_SIZE 4096u
#define BLOCK_SIZE 256u
#define FW_MAGIC 0x31424d46u /* FMB1 */
#define MAX_IMAGE 0x1d800u
#define POLL_MS 40u
#define TIMEOUT_MS 60000u

enum { BLANK, DIRTY, FW_HEADER, INVALID, REC };
typedef struct {
    uint8_t state;
    uint8_t used_sectors;
} survey_t;

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint8_t header_kind(const uint8_t *p)
{
    const uint32_t magic = le32(p), size = le32(p + 8);
    const uint16_t version = (uint16_t)(p[4] | ((uint16_t)p[5] << 8));
    if (magic == FW_MAGIC && version == 1u && (p[6] & 1u) && size && size <= MAX_IMAGE)
        return FW_HEADER;
    return magic == 0xffffffffu || magic == 0u ? DIRTY : INVALID;
}

#ifdef STAGE_T4A
/* Keep the large throwaway clip off the normal survey path. Check headroom
 * before entering this frame, just as the T5B player does. */
__attribute__((noinline))
static bool valid_recording(const app_api_t *a, uint8_t *scratch)
{
    uint8_t clip[T5_PAYLOAD_SIZE];
    t5_metadata_t meta;
    return t5_load(a, scratch, clip, &meta) &&
           meta.freq_10hz != 0u && meta.freq_10hz < 130000000u;
}
#endif

static void scan_slot(const app_api_t *a, uint8_t slot, survey_t *out)
{
    uint32_t aligned[BLOCK_SIZE / sizeof(uint32_t)];
    uint8_t *const buf = (uint8_t *)aligned;
    const uint32_t base = SLOT_BASE + (uint32_t)slot * SLOT_SIZE;
    uint8_t kind = DIRTY, count = 0;
    bool used = false;
    for (uint32_t off = 0; off < SLOT_SIZE; off += BLOCK_SIZE) {
        /* The API returns no read status. A short/no-copy read must not leave
         * an optimistic all-FF buffer. This cannot detect every bus fault. */
        for (unsigned i = 0; i < sizeof aligned / sizeof aligned[0]; ++i)
            ((volatile uint32_t *)aligned)[i] = 0;
        a->sys_storage_read(base + off, buf, BLOCK_SIZE);
        if (!off) kind = header_kind(buf);
        for (unsigned i = 0; i < sizeof aligned / sizeof aligned[0]; ++i)
            if (aligned[i] != 0xffffffffu) { used = true; break; }
        if (((off + BLOCK_SIZE) & (SECTOR_SIZE - 1u)) == 0u) {
            if (used) ++count;
            used = false;
        }
    }
#ifdef STAGE_T4A
    if (slot == 3u && kind == DIRTY && count == 1u &&
        a->api_size >= offsetof(app_api_t, sys_stack_free_now) + sizeof a->sys_stack_free_now &&
        a->sys_stack_free_now && a->sys_stack_free_now() >= 3456u &&
        valid_recording(a, buf))
        kind = REC;
#endif
    out->used_sectors = count;
    out->state = count ? kind : BLANK;
}

static void draw_row(const app_api_t *a, uint8_t slot, const survey_t *s)
{
    char line[19];
    const char *p;
    switch (s->state) {
    case BLANK: p = "BLANK"; break;
    case DIRTY: p = "DIRTY"; break;
    case FW_HEADER: p = "FW-HDR"; break;
#ifdef STAGE_T4A
    case REC: p = "REC"; break;
#endif
    default: p = "INVALID"; break;
    }
    line[0] = 'S'; line[1] = (char)('0' + slot); line[2] = ' ';
    unsigned n = 3;
    while (*p) line[n++] = *p++;
    while (n < 11u) line[n++] = ' ';
    uint8_t tens = 0, units = s->used_sectors;
    while (units >= 10u) { units -= 10u; ++tens; }
    line[n++] = (char)('0' + tens); line[n++] = (char)('0' + units);
    line[n++] = '/'; line[n++] = '3'; line[n++] = '2'; line[n] = '\0';
    a->print_bold(line, 0, 0, slot);
}

static void scan(const app_api_t *a)
{
    /* Keep the survey uninterrupted by key handling or viewer input.
     * Disconnect USB during the test; the result is only a snapshot. */
    a->display_clear();
    a->print_bold("SCANNING 1-4", 0, 127, 0);
    a->blit_full();
    for (uint8_t slot = FIRST_SLOT; slot <= LAST_SLOT; ++slot) {
        survey_t s;
        scan_slot(a, slot, &s);
        draw_row(a, slot, &s);
        a->blit_full();
    }
    /* Overwrite the old title with spaces too (same fixed font/page). */
    a->print_bold("NON-FF SECTORS    ", 0, 0, 0);
    a->print_tiny("MENU:Rescan EXIT:Main", 2, 41, false, true);
    a->print_tiny("BLANK is not reserved", 2, 49, false, true);
    a->blit_full();
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3 ||
        a->api_size < offsetof(app_api_t, sys_storage_read) + sizeof a->sys_storage_read)
        return;
    if (!a->display_clear || !a->status_clear || !a->print_bold || !a->print_tiny ||
        !a->blit_full || !a->blit_status || !a->get_key || !a->delay_ms || !a->ticks_ms ||
        !a->backlight_on || !a->sys_storage_read)
        return;
    a->backlight_on();
    a->status_clear();
    a->print_tiny(STATUS_TEXT, 2, 0, true, true);
    a->blit_status();
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) return;
    scan(a);
    const uint32_t start = a->ticks_ms();
    for (unsigned i = 0; i < TIMEOUT_MS / POLL_MS; ++i) {
        if ((uint32_t)(a->ticks_ms() - start) >= TIMEOUT_MS) break;
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) break;
        if (key == APP_KEY_MENU && key != prev) scan(a);
        prev = key;
        a->delay_ms(POLL_MS);
    }
}
