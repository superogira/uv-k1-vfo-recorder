/* VFO Recorder diagnostic 1: entry, read-only VFO metadata, keypad and exit.
 * Intentionally standalone. No recorder, flash, asset loader or audio driver. */
#include "app_api.h"

#define TEST_TIMEOUT_MS 60000u
#define POLL_MS 40u

static void stage(const app_api_t *a, const char *text)
{
    a->display_clear();
    a->print_bold(text, 0, 127, 2);
    a->print_tiny("VFO Rec T1", 2, 32, false, true);
    a->print_tiny("EXIT: main", 2, 48, false, true);
    a->blit_full();
}

/* The labels show the actual channel metadata, not a changed radio setting. */
static const char *mode_label(uint8_t modulation)
{
    switch (modulation) {
    case 0: return "FM";
    case 1: return "AM";
    case 2: return "USB";
    default: return "OTHER";
    }
}

static void key_label(char out[8], uint8_t key)
{
    out[0] = 'K'; out[1] = 'E'; out[2] = 'Y'; out[3] = ':';
    out[4] = ' ';
    if (key == APP_KEY_INVALID) {
        out[5] = '-'; out[6] = '-';
    } else {
        unsigned tens = 0;
        while (key >= 10u) { key -= 10u; ++tens; }
        out[5] = (char)('0' + tens);
        out[6] = (char)('0' + key);
    }
    out[7] = '\0';
}

static void draw_ready(const app_api_t *a, uint32_t freq,
                       const app_beam_channel_t *ch, uint8_t key)
{
    char text[8];
    key_label(text, key);
    a->display_clear();
    a->print_bold("VFO / UI OK", 0, 127, 0);
    a->draw_frequency(freq, 0, 1);
    a->print_bold(mode_label(ch->modulation), 2, 0, 3);
    a->print_bold(ch->channel_bandwidth ? "NARROW" : "WIDE", 46, 0, 3);
    a->print_bold(text, 0, 127, 4);
    a->print_tiny("READ ONLY / 60s exit", 2, 41, false, true);
    a->print_bold("EXIT: MAIN", 0, 127, 6);
    a->blit_full();
}

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *a)
{
    if (!a || a->abi_major != APP_ABI_MAJOR || a->api_level < 3 ||
        a->api_size < offsetof(app_api_t, draw_frequency) + sizeof a->draw_frequency)
        return;
    if (!a->display_clear || !a->status_clear || !a->print_bold || !a->print_tiny ||
        !a->blit_full || !a->blit_status || !a->draw_frequency || !a->rx_freq || !a->beam_get ||
        !a->get_key || !a->delay_ms || !a->ticks_ms || !a->backlight_on)
        return;

    a->backlight_on();
    a->status_clear();
    a->print_tiny("VFO REC T1  NO RECORD", 2, 0, true, true);
    a->blit_status();
    stage(a, "1 ENTRY OK");

    const uint32_t freq = a->rx_freq();
    stage(a, "2 RX FREQ OK");
    app_beam_channel_t ch;
    a->beam_get(&ch);
    stage(a, "3 VFO DATA OK");
    draw_ready(a, freq, &ch, APP_KEY_INVALID);

    const uint32_t start = a->ticks_ms();
    uint8_t prev = APP_KEY_INVALID;
    /* Also cap iterations in case the resident tick does not advance. */
    for (unsigned poll = 0; poll < TEST_TIMEOUT_MS / POLL_MS; ++poll) {
        if ((uint32_t)(a->ticks_ms() - start) >= TEST_TIMEOUT_MS)
            break;
        const uint8_t key = a->get_key();
        if (key == APP_KEY_EXIT)
            break;
        if (key != prev && key <= APP_KEY_SIDE1 && key != APP_KEY_PTT) {
            a->backlight_on();
            draw_ready(a, freq, &ch, key);
        }
        prev = key;
        a->delay_ms(POLL_MS);
    }
}
