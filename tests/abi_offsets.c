/* Export ARM ABI offsets for the binary-level mock; never linked into the app. */
#include "app_api.h"

#define OFF(field) ((uint16_t)offsetof(app_api_t, field))
__attribute__((section(".abi_offsets"), used))
const uint16_t abi_offsets[] = {
    sizeof(app_api_t),
#if defined(STAGE_SHORT_RECORD) || defined(STAGE_SHORT_RECORD_BETA1)
    OFF(display_clear), OFF(print_bold),
/* The archived beta.1 binary used the original callback slot. */
#ifdef STAGE_SHORT_RECORD_BETA1
    OFF(blit_full),
#else
    OFF(blit_page),
#endif
    OFF(draw_frequency), OFF(get_key), OFF(delay_ms),
    OFF(sys_stack_free_now), OFF(cycles_48mhz), OFF(rx_freq), OFF(beam_get), OFF(bk_read),
    OFF(audio_path), OFF(set_af), OFF(af_capture_open), OFF(af_capture_close),
    OFF(sys_edition), OFF(sys_version), OFF(sys_build_commit),
    sizeof(app_beam_channel_t), (uint16_t)offsetof(app_beam_channel_t, modulation),
#elif STAGE == 4 || STAGE == 5 || defined(STAGE_T5A) || defined(STAGE_T5B)
    OFF(display_clear), OFF(status_clear), OFF(print_bold), OFF(print_tiny),
    OFF(blit_full), OFF(blit_status), OFF(get_key), OFF(delay_ms),
    OFF(ticks_ms), OFF(backlight_on), OFF(sys_storage_read),
#ifdef STAGE_T4A
    OFF(sys_stack_free_now),
#endif
#if STAGE == 5 || defined(STAGE_T5A) || defined(STAGE_T5B)
    OFF(cycles_48mhz),
#endif
#ifdef STAGE_T5A
    OFF(sys_stack_free_now), OFF(rx_freq), OFF(beam_get), OFF(audio_path), OFF(set_af),
    OFF(af_capture_open), OFF(af_capture_sample), OFF(af_capture_close),
    sizeof(app_beam_channel_t), (uint16_t)offsetof(app_beam_channel_t, modulation),
#endif
#ifdef STAGE_T5B
    OFF(sys_stack_free_now), OFF(draw_frequency), OFF(audio_path), OFF(set_af), OFF(uidivmod),
#ifdef STAGE_LOUD
    OFF(sys_edition), OFF(sys_version),
#ifdef STAGE_SHORT_LIBRARY
    OFF(blit_page),
#endif
#endif
#endif
#else
    OFF(display_clear), OFF(status_clear), OFF(print_bold), OFF(print_tiny),
    OFF(blit_full), OFF(blit_status), OFF(draw_frequency), OFF(rx_freq),
    OFF(beam_get), OFF(get_key), OFF(delay_ms), OFF(ticks_ms), OFF(backlight_on),
#if STAGE == 2
    OFF(bk_read), OFF(rssi_dbm), OFF(append_i32), OFF(audio_path), OFF(set_af),
#elif STAGE == 3
    OFF(bk_read), OFF(append_u32), OFF(audio_path), OFF(set_af), OFF(sys_stack_free_now),
    OFF(af_capture_open), OFF(af_capture_sample), OFF(af_capture_close), OFF(cycles_48mhz),
#endif
    sizeof(app_beam_channel_t),
    (uint16_t)offsetof(app_beam_channel_t, modulation),
    (uint16_t)offsetof(app_beam_channel_t, channel_bandwidth),
#endif
};
