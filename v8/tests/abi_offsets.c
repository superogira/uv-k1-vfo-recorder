#include "app_api.h"
#define FIELD(name) ((uint16_t)offsetof(app_api_t,name))
__attribute__((section(".abi_offsets"),used))
const uint16_t v8_offsets[]={
    sizeof(app_api_t),FIELD(display_clear),FIELD(print_bold),FIELD(blit_page),
    FIELD(get_key),FIELD(delay_ms),FIELD(sys_stack_free_now),FIELD(cycles_48mhz),
    FIELD(draw_frequency),FIELD(rx_freq),FIELD(beam_get),FIELD(bk_read),
    FIELD(audio_path),FIELD(set_af),FIELD(af_capture_open),FIELD(af_capture_close),
    FIELD(backlight_on),FIELD(uidivmod),FIELD(flash_ctl),
    FIELD(sys_edition),FIELD(sys_version),FIELD(sys_build_commit)
};
