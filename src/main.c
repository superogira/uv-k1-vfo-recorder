/* VFO Recorder - core overlay (<= 4 KiB): VFO/squelch monitor, SPI2 flash +
 * safety guard, TIM3+ADC1+DMA1 capture, IMA-ADPCM codec, clip directory, and
 * relocatable asset-blob runner for UI/settings (BLOB_UI) and playback (BLOB_PLAY). */
#include "state.h"

static const app_api_t *A;

uint64_t __aeabi_idivmod(int32_t n, int32_t d)    { return A->idivmod(n, d); }
uint64_t __aeabi_idiv(int32_t n, int32_t d)       __attribute__((alias("__aeabi_idivmod")));
uint64_t __aeabi_uidivmod(uint32_t n, uint32_t d) { return A->uidivmod(n, d); }
uint64_t __aeabi_uidiv(uint32_t n, uint32_t d)    __attribute__((alias("__aeabi_uidivmod")));

typedef void (*ui_fn_t)(app_state_t *, uint8_t, uint8_t);
typedef void (*play_fn_t)(app_state_t *);

typedef struct {
    app_state_t st;
    blob_desc_t blob_tab[BLOB_COUNT];
    uint32_t    arena[ARENA_BYTES / 4u];
} work_t;

static uint32_t h_clip_addr(const app_state_t *g, uint8_t gidx)
{
    const uint8_t per = clip_slots_per_fw(g->cfg.clip_secs);
    const uint64_t q = A->uidivmod(gidx, per);
    return clip_slot_addr((uint8_t)(g->cfg.start_slot + (uint8_t)q), (uint8_t)(q >> 32), g->cfg.clip_secs);
}

static uint8_t clip_sectors(const app_state_t *g)
{
    return g->cfg.clip_secs == REC_CLIP_8S ? 8u : 4u;
}

__attribute__((noinline))
static void *load_blob(app_state_t *g, uint8_t id)
{
    const blob_desc_t d = g->blobs[id];
    uint8_t *dst = (uint8_t *)g->arena;
    A->asset_read(d.off, dst, d.packed_sz);
    const uint16_t nrel = *(const uint16_t *)(dst + d.packed_sz - 4u);
    const uint16_t bss_sz = *(const uint16_t *)(dst + d.packed_sz - 2u);
    const uint16_t code_bytes = (uint16_t)(d.packed_sz - 4u - 2u * nrel);
    const uint16_t *rel = (const uint16_t *)(dst + code_bytes);
    for (uint16_t i = 0; i < bss_sz; ++i)
        dst[d.mem_sz - bss_sz + i] = 0;
    const uint32_t base = (uint32_t)dst;
    for (uint16_t i = 0; i < nrel; ++i)
        *(uint32_t *)(dst + rel[i]) += base;
#ifndef HOST_TEST
    __asm volatile("dsb\n\tisb" ::: "memory");
#endif
    return dst;
}

static void call_ui(app_state_t *g, uint8_t act, uint8_t key)
{
    if (act == ACT_DRAW)
        g->dirty = 0;
    ui_fn_t fn = (ui_fn_t)((uintptr_t)load_blob(g, BLOB_UI) | 1u);
    fn(g, act, key);
}

static void call_play(app_state_t *g, uint8_t act)
{
    g->play_pact = act;
    play_fn_t fn = (play_fn_t)((uintptr_t)load_blob(g, BLOB_PLAY) | 1u);
    fn(g);
}

static bool range_is_ff(app_state_t *g, uint32_t base, uint32_t len)
{
    for (uint32_t off = 0; off < len; off += sizeof g->buf) {
        A->sys_storage_read(base + off, g->buf, sizeof g->buf);
        for (unsigned i = 0; i < sizeof g->buf; ++i)
            if (g->buf[i] != 0xFFu)
                return false;
    }
    return true;
}

__attribute__((noinline))
static void scan_storage(app_state_t *g)
{
    uint8_t mask = 0;
    for (uint8_t s = REC_FW_SLOT_MIN; s <= REC_FW_SLOT_MAX; ++s)
        if (range_is_ff(g, REC_FW_SLOT_BASE + (uint32_t)s * REC_FW_SLOT_STRIDE, REC_FW_SLOT_HDR))
            mask |= (uint8_t)(1u << s);
    g->empty_mask = mask;
}

__attribute__((noinline))
static void scan_clips(app_state_t *g)
{
    const uint8_t per = clip_slots_per_fw(g->cfg.clip_secs);
    uint8_t raw[REC_CLIP_HDR_SIZE];
    rec_clip_hdr_t h;
    uint16_t max_seq = g->next_seq ? (uint16_t)(g->next_seq - 1u) : 0u;

    g->clip_count = 0;
    g->total_tenths = 0;
    for (uint8_t s = g->cfg.start_slot; s <= g->cfg.end_slot; ++s) {
        if (!(g->empty_mask & (1u << s)))
            continue;
        for (uint8_t i = 0; i < per; ++i) {
            A->sys_storage_read(clip_slot_addr(s, i, g->cfg.clip_secs), raw, sizeof raw);
            if (!clip_hdr_unpack(raw, &h) || h.secs_max != g->cfg.clip_secs)
                continue;
            if (g->clip_count < REC_MAX_CLIPS) {
                rec_clip_item_t *e = &g->clips[g->clip_count++];
                e->freq_slot = ENTRY_PACK(h.freq_10hz, s, i);
                e->seq = h.seq;
                e->bytes = h.bytes;
                g->total_tenths = (uint16_t)(g->total_tenths + (uint16_t)A->uidivmod((uint32_t)h.bytes + 200u, 400u));
                if (h.seq > max_seq)
                    max_seq = h.seq;
            }
        }
    }
    g->next_seq = (uint16_t)(max_seq + 1u);
    if (!g->next_seq)
        g->next_seq = 1u;

    for (uint8_t i = 1; i < g->clip_count; ++i) {
        const rec_clip_item_t key = g->clips[i];
        uint8_t j = i;
        while (j && g->clips[j - 1u].seq < key.seq) {
            g->clips[j] = g->clips[j - 1u];
            --j;
        }
        g->clips[j] = key;
    }
    if (!g->clip_count)
        g->sel = g->top = 0;
    else if (g->sel >= g->clip_count)
        g->sel = g->top = (uint8_t)(g->clip_count - 1u);
}

static uint8_t active_empty(const app_state_t *g)
{
    const uint8_t m = (uint8_t)(0x1Eu & ((1u << (g->cfg.end_slot + 1u)) - (1u << g->cfg.start_slot)));
    return (g->empty_mask & m) != 0u;
}

static int find_free_clip(const app_state_t *g, uint8_t *out)
{
    const uint8_t per = clip_slots_per_fw(g->cfg.clip_secs);
    uint8_t gidx = 0;
    for (uint8_t s = g->cfg.start_slot; s <= g->cfg.end_slot; ++s) {
        if (!(g->empty_mask & (1u << s))) {
            gidx = (uint8_t)(gidx + per);
            continue;
        }
        for (uint8_t i = 0; i < per; ++i, ++gidx) {
            bool used = false;
            for (uint8_t k = 0; k < g->clip_count; ++k)
                if (ENTRY_SLOT(g->clips[k].freq_slot) == s &&
                    ENTRY_IDX(g->clips[k].freq_slot) == i) { used = true; break; }
            if (!used) { *out = gidx; return 1; }
        }
    }
    return 0;
}

static bool clip_is_erased(app_state_t *g, uint8_t gidx)
{
    return range_is_ff(g, h_clip_addr(g, gidx), (uint32_t)clip_sectors(g) * REC_FLASH_SECTOR);
}

static bool erase_clip(app_state_t *g, uint32_t base)
{
    const uint8_t secs = clip_sectors(g);
    for (uint8_t k = 0; k < secs; ++k)
        if (!hw_flash_erase_sector(A, base + (uint32_t)k * REC_FLASH_SECTOR,
                                   g->cfg.start_slot, g->cfg.end_slot, g->empty_mask))
            return false;
    return true;
}

static void save_cfg(app_state_t *g)
{
    uint8_t raw[REC_CFG_SIZE];
    g->cfg.next_seq = g->next_seq;
    rec_cfg_pack(&g->cfg, raw);
    A->cfg_save(raw, REC_CFG_SIZE);
}

static bool flush_page(app_state_t *g, uint32_t base, uint16_t max_b)
{
    if (g->nibble_pending && (uint16_t)(g->rec_bytes + g->page_used) < max_b)
        g->buf[g->page_used++] = g->nibble_val;
    g->nibble_pending = 0;
    if (!g->page_used)
        return true;
    if (!hw_flash_program(A, base + REC_CLIP_HDR_SIZE + g->rec_bytes, g->buf, g->page_used,
                          g->cfg.start_slot, g->cfg.end_slot, g->empty_mask))
        return false;
    g->rec_bytes = (uint16_t)(g->rec_bytes + g->page_used);
    g->page_used = 0;
    return true;
}

__attribute__((noinline))
static void rec_finish(app_state_t *g)
{
    if (!g->rec_active)
        return;
    const uint32_t base = h_clip_addr(g, g->rec_slot_idx);
    (void)flush_page(g, base, clip_max_payload(g->cfg.clip_secs));
    hw_capture_stop(A);
    g->rec_active = 0;

    if (g->rec_bytes >= 200u) {
        rec_clip_hdr_t h = {
            REC_CLIP_MAGIC, g->vfo_freq, g->next_seq++, g->rec_bytes,
            g->cfg.clip_secs, g->vfo_flags, 0xFFFFu
        };
        clip_hdr_pack(&h, g->buf);
        hw_flash_program(A, base, g->buf, REC_CLIP_HDR_SIZE,
                         g->cfg.start_slot, g->cfg.end_slot, g->empty_mask);
        save_cfg(g);
    }
    scan_clips(g);
    g->dirty = 1;
}

__attribute__((noinline))
static bool rec_start(app_state_t *g)
{
    if (g->rec_active || !active_empty(g))
        return false;
    uint8_t gidx = 0;
    if (!find_free_clip(g, &gidx))
        return false;
    if (g->clean_slot_idx != gidx && !clip_is_erased(g, gidx) && !erase_clip(g, h_clip_addr(g, gidx)))
        return false;
    g->erase_job_idx = g->clean_slot_idx = 0xFFu;
    adpcm_init(&g->codec, g->step_tab, g->idx_tab);
    g->rec_slot_idx = gidx;
    g->rec_bytes = g->page_used = g->cap_read = g->nibble_pending = 0;
    g->rec_start_ms = A->ticks_ms();
    g->rec_active = 1;
    g->dirty = 1;
    hw_capture_start(A, g->adc_ring, CAP_RING_LEN);
    return true;
}

__attribute__((noinline))
static void rec_pump(app_state_t *g)
{
    if (!g->rec_active)
        return;
    uint16_t pos = hw_capture_pos(CAP_RING_LEN);
    if (pos >= CAP_RING_LEN)
        pos = 0;
    const uint32_t base = h_clip_addr(g, g->rec_slot_idx);
    const uint16_t max_b = clip_max_payload(g->cfg.clip_secs);

    while (g->cap_read != pos && g->rec_active) {
        const uint8_t nib = adpcm_encode(&g->codec, g->adc_ring[g->cap_read]);
        g->cap_read = (uint16_t)((g->cap_read + 1u) & (CAP_RING_LEN - 1u));
        if (!g->nibble_pending) {
            g->nibble_val = nib;
            g->nibble_pending = 1;
        } else {
            g->buf[g->page_used++] = (uint8_t)((nib << 4) | g->nibble_val);
            g->nibble_pending = 0;
        }
        if (g->page_used == sizeof g->buf ||
            (uint16_t)(g->rec_bytes + g->page_used + g->nibble_pending) >= max_b) {
            if (!flush_page(g, base, max_b)) {
                rec_finish(g);
                return;
            }
            if (g->rec_bytes >= max_b) {
                const bool chain = g->armed && g->last_sql && !g->play_active;
                uint8_t nxt = 0;
                rec_finish(g);
                if (chain && find_free_clip(g, &nxt))
                    rec_start(g);
                return;
            }
        }
    }
}

__attribute__((noinline))
static void bg_preerase(app_state_t *g)
{
    if (!g->armed || g->rec_active || g->play_active || g->screen || g->last_sql || !active_empty(g))
        return;
    if (g->erase_job_idx == 0xFFu) {
        uint8_t gidx = 0;
        if (!find_free_clip(g, &gidx) || g->clean_slot_idx == gidx)
            return;
        if (clip_is_erased(g, gidx)) { g->clean_slot_idx = gidx; return; }
        g->erase_job_idx = gidx;
        g->erase_job_sec = 0;
    }
    const uint32_t base = h_clip_addr(g, g->erase_job_idx);
    if (!hw_flash_erase_sector(A, base + (uint32_t)g->erase_job_sec * REC_FLASH_SECTOR,
                               g->cfg.start_slot, g->cfg.end_slot, g->empty_mask)) {
        g->erase_job_idx = 0xFFu;
        return;
    }
    if (++g->erase_job_sec >= clip_sectors(g)) {
        g->clean_slot_idx = g->erase_job_idx;
        g->erase_job_idx = 0xFFu;
    }
}

__attribute__((noinline))
static void process_ui_signals(app_state_t *g)
{
    if (g->play_pact == 0xFEu) {
        g->play_pact = 0xFFu;
        const uint32_t base = clip_slot_addr((uint8_t)(g->rec_slot_idx >> 4),
                                             (uint8_t)(g->rec_slot_idx & 0x0Fu), g->cfg.clip_secs);
        erase_clip(g, base);
        scan_clips(g);
    } else if (g->rec_slot_idx == 0xFDu) {
        g->rec_slot_idx = 0xFFu;
        save_cfg(g);
        scan_clips(g);
    } else if (g->rec_slot_idx == 0xFCu) {
        g->rec_slot_idx = 0xFFu;
        rec_finish(g);
    }

    if (g->play_pact < 0xFEu) {
        const uint8_t act = g->play_pact;
        g->play_pact = 0xFFu;
        if (act == PACT_START && g->rec_active)
            rec_finish(g);
        call_play(g, act);
    }
}

static const uint16_t req_api_ptrs[] = {
    offsetof(app_api_t, sys_storage_read), offsetof(app_api_t, asset_read),
    offsetof(app_api_t, beam_get),         offsetof(app_api_t, af_capture_open),
    offsetof(app_api_t, af_capture_close), offsetof(app_api_t, blit_status),
    offsetof(app_api_t, print_inverse),    offsetof(app_api_t, draw_rect),
    offsetof(app_api_t, append_u32),       offsetof(app_api_t, uidivmod),
    offsetof(app_api_t, idivmod),
};

__attribute__((section(".text.entry"), used))
void app_main(const app_api_t *api)
{
    if (!api || api->abi_major != APP_ABI_MAJOR || api->api_level < 3 ||
        api->api_size < offsetof(app_api_t, vfo_stage) + sizeof api->vfo_stage)
        return;
    for (unsigned i = 0; i < sizeof req_api_ptrs / sizeof req_api_ptrs[0]; ++i)
        if (!*(void *const *)((const uint8_t *)api + req_api_ptrs[i]))
            return;

    A = api;
    work_t work;
    for (unsigned i = 0; i < sizeof work / 4u; ++i)
        ((volatile uint32_t *)&work)[i] = 0;

    if (api->sys_stack_free_now && api->sys_stack_free_now() < 600u)
        return;

    app_state_t *const g = &work.st;
    g->api = api;
    g->blobs = work.blob_tab;
    g->arena = work.arena;
    g->armed = 1;
    g->clean_slot_idx = g->erase_job_idx = g->rec_slot_idx = g->play_pact = 0xFFu;
    g->dirty = 1;

    api->asset_read(T_BLOB_TABLE, g->blobs, BLOB_COUNT * sizeof(blob_desc_t));
    api->asset_read(T_STEP, g->step_tab, sizeof g->step_tab);
    api->asset_read(T_IDX, g->idx_tab, sizeof g->idx_tab);

    uint8_t cfg_raw[REC_CFG_SIZE];
    api->cfg_load(cfg_raw, REC_CFG_SIZE);
    if (!rec_cfg_unpack(cfg_raw, &g->cfg))
        rec_cfg_defaults(&g->cfg);
    g->next_seq = g->cfg.next_seq;

    app_beam_channel_t ch;
    api->beam_get(&ch);
    g->vfo_freq = api->rx_freq();
    uint8_t mod = ch.modulation <= 2u ? ch.modulation : 0u;
    if (!mod && (api->bk_read(REG_BK_31) & 1u))
        mod = ((api->bk_read(REG_BK_47) >> 8) & 0x0Fu) == AF_USB ? 2u : 1u;
    g->rx_af = mod == 2u ? AF_USB : (mod == 1u ? APP_AF_AM : APP_AF_FM);
    g->vfo_flags = (uint8_t)(mod | (ch.channel_bandwidth ? REC_FLAG_NARROW : 0u));

    scan_storage(g);
    scan_clips(g);
    g->last_sql = (api->bk_read(REG_BK_0C) & 2u) != 0u;

    uint8_t prev = api->get_key();
    api->backlight_on();
    call_ui(g, ACT_DRAW, 0);

    for (;;) {
        const uint8_t sql = (api->bk_read(REG_BK_0C) & 2u) != 0u;
        const uint32_t now = api->ticks_ms();

        if (sql != g->last_sql) {
            g->last_sql = sql;
            g->dirty = 1;
            if (!g->play_active && !g->rec_active)
                api->audio_path(sql != 0u);
            if (sql && g->armed && !g->play_active && !g->rec_active && !g->screen && active_empty(g))
                rec_start(g);
            else if (!sql && g->rec_active)
                g->tail_until_ms = now + TAIL_HANG_MS;
        }

        if (g->rec_active) {
            rec_pump(g);
            if (g->rec_active && !g->last_sql && (int32_t)(now - g->tail_until_ms) >= 0)
                rec_finish(g);
        } else if (g->play_active) {
            if (sql && g->armed) {
                call_play(g, PACT_STOP);
                api->audio_path(true);
            } else {
                call_play(g, PACT_PUMP);
            }
        } else {
            bg_preerase(g);
        }

        const uint8_t key = api->get_key();
        const bool pressed = key != prev && key != APP_KEY_INVALID;
        prev = key;

        if (pressed && key != APP_KEY_SAVER && key != APP_KEY_WAKE) {
            api->backlight_on();
            if (!g->screen && key == APP_KEY_EXIT)
                break;
            call_ui(g, ACT_KEY, key);
            process_ui_signals(g);
        }

        if (g->dirty)
            call_ui(g, ACT_DRAW, 0);

        if (!g->rec_active) {
            api->battery_sample();
            api->delay_ms(LOOP_MS);
        } else {
            for (volatile unsigned d = 0; d < 400u; ++d) {}
        }
        api->backlight_update();
    }

    if (g->play_active)
        call_play(g, PACT_STOP);
    if (g->rec_active)
        rec_finish(g);
    api->audio_path(false);
}
