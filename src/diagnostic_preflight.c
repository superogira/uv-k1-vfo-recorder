/* T5 preflight: verify the physical NOR and Slot 3 without programming it.
 * The stock overlay has no supported flash-write callback. This build cannot
 * program or erase anything, even when every check succeeds. */
#include "t5_probe.h"
#include "t5_record.h"

static char *hex_byte(char *p, uint8_t b)
{
    static const char digits[] = "0123456789ABCDEF";
    *p++ = digits[b >> 4];
    *p++ = digits[b & 15u];
    return p;
}

static void hex_line(const app_api_t *a, const char *prefix, const uint8_t *v,
                     uint8_t count, uint8_t row)
{
    char line[18], *p = line;
    while (*prefix) *p++ = *prefix++;
    for (uint8_t i = 0; i < count; ++i) {
        *p++ = ' ';
        p = hex_byte(p, v[i]);
    }
    *p = 0;
    a->print_bold(line, 0, 0, row);
}

/* If bus idle/flash readiness cannot be established, do not call resident
 * routines that may access flash (including the loader's exit journal).
 * The recovery instruction was displayed BEFORE touching SPI. */
static void blocked(void)
{
    for (;;) {
#ifndef HOST_TEST
        __asm volatile("nop" ::: "memory");
#else
        extern void probe_host_blocked(void);
        probe_host_blocked();
#endif
    }
}

static probe_result_t compare_range(const app_api_t *a, uint8_t *buf,
                                    uint32_t start, uint32_t end)
{
    for (; start < end; start += T5_BLOCK_SIZE) {
        for (unsigned i = 0; i < T5_BLOCK_SIZE; ++i)
            ((volatile uint8_t *)buf)[i] = 0;
        a->sys_storage_read(start, buf, T5_BLOCK_SIZE);
        probe_result_t r = t5_probe_compare(a, start, buf, T5_BLOCK_SIZE);
        if (r != PROBE_OK) return r;
    }
    return PROBE_OK;
}

static void scan(const app_api_t *a)
{
    uint32_t aligned[T5_BLOCK_SIZE / 4u];
    uint8_t *buf = (uint8_t *)aligned;
    probe_info_t info;
    a->display_clear();
    a->print_bold("SPI READ TEST", 0, 127, 0);
    a->print_bold("NO WRITES", 0, 127, 1);
    a->print_tiny("If stuck >10s: power off", 2, 28, false, true);
    a->print_tiny("Hold EXIT on power-on", 2, 40, false, true);
    a->blit_full();

    probe_result_t r = t5_probe_info(a, &info);
    if (r == PROBE_BLOCKED) blocked();
    bool marker_ok = false, blank = false;
    uint8_t live = 0xffu;
    probe_result_t compare = PROBE_UNKNOWN;
    if (r == PROBE_OK) {
        marker_ok = t5_check_markers(a, buf, &live);
        blank = t5_blank(a, buf);
        /* Compare two independent read paths across both marker sectors and
         * the whole candidate slot. Never infer ownership from the results. */
        compare = compare_range(a, buf, T5_MARKER_A, T5_MARKER_B + T5_SECTOR_SIZE);
        if (compare == PROBE_OK)
            compare = compare_range(a, buf, T5_SLOT_BASE, T5_SLOT_BASE + T5_SLOT_SIZE);
        if (compare == PROBE_BLOCKED) blocked();
    }
    a->display_clear();
    hex_line(a, "ID:", info.id, 3, 0);
    hex_line(a, "SR:", info.sr, 3, 1);
    if (r != PROBE_OK) {
        a->print_bold(r == PROBE_UNKNOWN ? "UNKNOWN FLASH" : "SPI GUARD", 0, 127, 2);
        if (r == PROBE_GUARD) hex_line(a, "GUARD:", &info.guard, 1, 3);
        a->print_bold("NOT CHECKED", 0, 127, 4);
    } else {
        const char *mark = "MARK: BLOCKED";
        if (marker_ok) {
            if (live == 0) mark = "MARK: SLOT M";
            else if (live == 1) mark = "MARK: SLOT 1";
            else if (live == 2) mark = "MARK: SLOT 2";
            else if (live == 4) mark = "MARK: SLOT 4";
        }
        a->print_bold(mark, 0, 127, 2);
        a->print_bold(blank ? "S3: BLANK" : "S3: NONBLANK", 0, 127, 3);
        a->print_bold(compare == PROBE_OK ? "READ: MATCH" : "READ: FAIL", 0, 127, 4);
        /* SR1 BP/SRP and SR2 CMP/SUS/QE/SRP/EP_FAIL + CR WPS. OTP locks
         * alone do not protect main-array pages; never change any bits. */
        const bool protect = info.sr[0] || (info.sr[1] & 0xc7u) || (info.sr[2] & 4u);
        a->print_tiny(protect ? "PROTECTION: CHECK" : "PROTECTION: CLEAR", 2, 41, false, true);
    }
    a->print_tiny("EXIT:Main   NO WRITE", 2, 49, false, true);
    a->blit_full();
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3 ||
        a->api_size < offsetof(app_api_t, cycles_48mhz) + sizeof a->cycles_48mhz)
        return;
    if (!a->display_clear || !a->status_clear || !a->print_bold || !a->print_tiny ||
        !a->blit_full || !a->blit_status || !a->get_key || !a->delay_ms ||
        !a->ticks_ms || !a->backlight_on || !a->sys_storage_read || !a->cycles_48mhz)
        return;
    a->backlight_on();
    a->status_clear();
    a->print_tiny("VFO T5 PRE   NO WRITE", 2, 0, true, true);
    a->blit_status();
    if (a->get_key() == APP_KEY_EXIT) return;
    scan(a);
    const uint32_t start = a->ticks_ms();
    for (unsigned i = 0; i < 1500u; ++i) {
        if ((uint32_t)(a->ticks_ms() - start) >= 60000u || a->get_key() == APP_KEY_EXIT) break;
        a->delay_ms(40);
    }
}
