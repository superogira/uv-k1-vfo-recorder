#include "app_api.h"
#define OFF(f) ((uint16_t)offsetof(app_api_t,f))
__attribute__((section(".abi_offsets"),used))
const uint16_t offsets[]={sizeof(app_api_t),
    OFF(display_clear),OFF(print_bold),OFF(blit_page),OFF(get_key),OFF(delay_ms),
    OFF(sys_stack_free_now),OFF(cycles_48mhz),OFF(draw_frequency),OFF(rx_freq),
    OFF(beam_get),OFF(bk_read),OFF(audio_path),OFF(set_af),OFF(af_capture_open),OFF(af_capture_close),
    OFF(backlight_on),OFF(uidivmod),OFF(flash_ctl),OFF(leaf_load),OFF(append_u32),
    OFF(print_tiny),OFF(rssi_dbm),
    OFF(sys_edition),OFF(sys_version),OFF(sys_build_commit)};
