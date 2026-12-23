/* Diagnostic 2: live carrier squelch, corrected RSSI and opt-in RX audio.
 * No recording, storage services, asset loader or direct peripheral access. */
#include "app_api.h"

#define TEST_TIMEOUT_MS 60000u
#define POLL_MS 40u
#define DISPLAY_MS 200u
#define TAIL_MS 400u
#define BK_SQL_REG 0x0Cu
#define BK_SQL_OPEN 0x0002u
#define AF_USB 5u /* BK4819_AF_BASEBAND2 in the pinned v7.0.0 driver. */

static const char *mode_label(uint8_t mode)
{
    switch (mode) {
    case 0: return "FM";
    case 1: return "AM";
    case 2: return "USB";
    default: return "OTHER";
    }
}

static void draw(const app_api_t *a, uint32_t freq, const app_beam_channel_t *ch,
                 bool sql, bool enabled, bool speaker)
{
    char line[20];
    char *p = line;
    *p++ = 'R'; *p++ = 'S'; *p++ = 'S'; *p++ = 'I'; *p++ = ':'; *p++ = ' ';
    p = a->append_i32(p, a->rssi_dbm());
    *p++ = ' '; *p++ = 'd'; *p++ = 'B'; *p++ = 'm'; *p = '\0';

    a->display_clear();
    a->draw_frequency(freq, 0, 0);
    a->print_bold(mode_label(ch->modulation), 2, 0, 2);
    a->print_bold(ch->channel_bandwidth ? "NARROW" : "WIDE", 46, 0, 2);
    a->print_bold(line, 0, 127, 3);
    a->print_bold(sql ? "SQL: OPEN" : "SQL: CLOSED", 0, 127, 4);
    a->print_bold(speaker ? (sql ? "SPK: ON" : "SPK: TAIL") :
                  (enabled ? "SPK: WAIT" : "SPK: OFF"), 0, 127, 5);
    a->print_tiny(ch->modulation <= 2u ? "F:Audio   EXIT:Main" : "Mode N/A  EXIT:Main", 2, 49, false, true);
    a->blit_full();
}

static void audio_off(const app_api_t *a)
{
    a->audio_path(false);
    a->set_af(APP_AF_MUTE);
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3 ||
        a->api_size < offsetof(app_api_t, draw_frequency) + sizeof a->draw_frequency)
        return;
    if (!a->display_clear || !a->status_clear || !a->print_bold || !a->print_tiny ||
        !a->blit_full || !a->blit_status || !a->draw_frequency || !a->rx_freq || !a->beam_get ||
        !a->get_key || !a->delay_ms || !a->ticks_ms || !a->backlight_on ||
        !a->bk_read || !a->rssi_dbm || !a->append_i32 || !a->audio_path || !a->set_af)
        return;

    a->backlight_on();
    a->status_clear();
    a->print_tiny("VFO REC T2  NO RECORD", 2, 0, true, true);
    a->blit_status();
    a->display_clear();
    a->print_bold("1 ENTRY OK", 0, 127, 2);
    a->blit_full();

    const uint32_t freq = a->rx_freq();
    app_beam_channel_t ch;
    a->beam_get(&ch);
    const bool supported = ch.modulation <= 2u;
    /* The loader has already configured AM/USB demodulation but muted REG_47.
     * Both FM and AM need AF=1 in Fusion v7.0.0; USB needs AF=5. */
    const uint8_t af = ch.modulation == 2u ? AF_USB : APP_AF_FM;
    a->print_bold("2 VFO DATA OK", 0, 127, 3);
    a->blit_full();

    bool sql = false, enabled = false, speaker = false;
    uint32_t closed_at = 0;
    const uint32_t start = a->ticks_ms();
    uint32_t last_draw = start - DISPLAY_MS;
    uint8_t prev = a->get_key();
    if (prev == APP_KEY_EXIT) return;

    /* Cap both elapsed time and number of iterations. No speaker control until
     * explicit F press; unsupported modulation stays poll-only. */
    for (unsigned poll = 0; poll < TEST_TIMEOUT_MS / POLL_MS; ++poll) {
        const uint32_t now = a->ticks_ms();
        if ((uint32_t)(now - start) >= TEST_TIMEOUT_MS) break;
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT) break;
        bool dirty = false;
        const bool open = (a->bk_read(BK_SQL_REG) & BK_SQL_OPEN) != 0;
        if (open != sql) {
            sql = open;
            if (!sql) closed_at = now;
            dirty = true;
        }
        if (supported && key == APP_KEY_F && key != prev) {
            enabled = !enabled;
            if (enabled) {
                a->audio_path(false);
                a->set_af(af);
            } else {
                audio_off(a);
                speaker = false;
            }
            dirty = true;
        }
        prev = key;

        /* 400 ms tail is retained only if the speaker was already on.
         * The SQL label always displays the raw hardware carrier state. */
        const bool want = enabled && (sql || (speaker && (uint32_t)(now - closed_at) < TAIL_MS));
        if (want != speaker) {
            a->audio_path(want);
            speaker = want;
            dirty = true;
        }
        if (dirty || (uint32_t)(now - last_draw) >= DISPLAY_MS) {
            draw(a, freq, &ch, sql, enabled, speaker);
            last_draw = now;
        }
        a->delay_ms(POLL_MS);
    }
    if (enabled) audio_off(a);
    /* Loader restores the normal RX configuration after return. */
}
