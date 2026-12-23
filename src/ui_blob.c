/* Relocatable UI + key-handling blob (target <= 1,850 B code, no libgcc deps). */
#include "state.h"

static app_state_t *G;
static const app_api_t *A;

static char *put_s(char *o, uint16_t id)
{
    A->asset_read(id, o, TEXT_MAX);
    while (*o)
        ++o;
    return o;
}

static char *put_u(char *o, uint32_t v, uint32_t pad)
{
    char tmp[8];
    char *e = A->append_u32(tmp, v);
    for (uint32_t n = (uint32_t)(e - tmp); n < pad; ++n)
        *o++ = '0';
    for (const char *p = tmp; p < e; ++p)
        *o++ = *p;
    return o;
}

static char *put_time(char *o, uint32_t secs)
{
    const uint64_t q = A->uidivmod(secs, 60u);
    o = put_u(o, (uint32_t)q, 2u);
    *o++ = ':';
    return put_u(o, (uint32_t)(q >> 32), 2u);
}

static char *put_freq(char *o, uint32_t f)
{
    const uint64_t fq = A->uidivmod(f, 1000u);
    o = put_u(o, (uint32_t)fq, 0);
    *o++ = '.';
    return put_u(o, (uint32_t)(fq >> 32), 3u);
}

static char *put_clip_row(char *o, uint8_t num, uint16_t bytes, uint32_t freq)
{
    const uint32_t secs = (uint32_t)A->uidivmod((uint32_t)bytes + 2000u, REC_BYTES_PER_SEC);
    *o++ = '#';
    o = put_u(o, num, 0);
    *o++ = ' ';
    o = put_time(o, secs);
    *o++ = ' ';
    return put_freq(o, freq);
}

__attribute__((noinline))
static void pr_tiny(uint16_t id, uint8_t x, uint8_t y)
{
    char line[36];
    A->asset_read(id, line, TEXT_MAX);
    A->print_tiny(line, x, y, false, true);
}

static void do_draw(void)
{
    char line[36];
    char *p = line;
    uint16_t f1 = T_HINT1, f2 = T_HINT2;

    {
        uint32_t secs = 0;
        uint16_t tag = G->armed ? (G->last_sql ? T_RX : T_ARM) : T_OFF;
        if (G->rec_active) {
            tag = T_REC;
            secs = (uint32_t)A->uidivmod(A->ticks_ms() - G->rec_start_ms, 1000u);
        } else if (G->play_active) {
            tag = G->play_paused ? T_PAUS : T_PLAY;
            secs = (uint32_t)A->uidivmod(G->play_paused ? G->play_accum_ms : (A->ticks_ms() - G->play_start_ms), 1000u);
        }
        A->status_clear();
        p = put_s(line, tag);
        if (G->rec_active || G->play_active) p = put_time(p, secs);
        const uint8_t len = (uint8_t)(p - line);
        A->print_tiny(line, len < 30u ? (uint8_t)(124u - len * 4u) : 48u, 0, true, true);
        A->blit_status();
    }
    A->display_clear();

    if (G->screen == SCR_DEL) {
        A->asset_read(T_DELQ, line, TEXT_MAX);
        A->print_bold(line, 0, 127, 1);
        if (G->sel < G->clip_count) {
            const rec_clip_item_t *c = &G->clips[G->sel];
            *p++ = '>';
            p = put_clip_row(p, (uint8_t)(G->clip_count - G->sel), c->bytes, ENTRY_FREQ(c->freq_slot));
            *p = '\0';
            A->print_bold(line, 0, 127, 3);
        }
        f1 = T_DELYN;
        f2 = T_BACK;
    } else if (G->screen == SCR_SET) {
        A->asset_read(T_SET, line, TEXT_MAX);
        A->print_bold(line, 0, 127, 0);
        for (uint8_t i = 0; i < 3u; ++i) {
            line[0] = G->set_item != i ? ' ' : (G->set_edit ? '*' : '>');
            line[1] = ' ';
            p = put_s(line + 2, (uint16_t)(T_SLBL + i * T_SLBL_STRIDE));
            p = put_u(p, i == SET_LEN ? G->cfg.clip_secs : (i ? G->cfg.end_slot : G->cfg.start_slot), 0);
            if (i == SET_LEN) *p++ = 's';
            *p = '\0';
            A->print_bold(line, 0, 0, (uint8_t)(i + 1));
        }
        p = put_s(line, G->set_msg ? T_RESIZE : T_EMFW);
        if (!G->set_msg) {
            for (uint8_t s = REC_FW_SLOT_MIN; s <= REC_FW_SLOT_MAX; ++s)
                if (G->empty_mask & (1u << s)) *p++ = (char)('0' + s);
            if (!(G->empty_mask & 0x1Eu)) p = put_s(p, T_NONE_S);
        }
        *p = '\0';
        A->print_tiny(line, 4, 38, false, true);
        f1 = G->set_edit ? T_SE_E : T_SE_S;
        f2 = T_BACK;
    } else {
        const uint8_t m = (uint8_t)(0x1Eu & ((1u << (G->cfg.end_slot + 1u)) - (1u << G->cfg.start_slot)));
        const uint8_t has_empty = (G->empty_mask & m) != 0u;

        p = put_freq(line, G->vfo_freq);
        *p++ = ' ';
        p = put_s(p, (uint16_t)(T_MOD + (G->vfo_flags & REC_FLAG_MOD_MASK) * T_MOD_STRIDE));
        *p++ = ' ';
        *p++ = (G->vfo_flags & REC_FLAG_NARROW) ? 'N' : 'W';
        *p = '\0';
        A->print_bold(line, 0, 127, 0);

        p = put_s(line, has_empty ? T_CLIPS : T_EMPTY);
        if (has_empty) {
            p = put_u(p, G->clip_count, 0);
            *p++ = ' ';
            p = put_time(p, (uint32_t)A->uidivmod((uint32_t)G->total_tenths + 5u, 10u));
            *p++ = ' ';
        }
        *p++ = 'S';
        p = put_u(p, G->cfg.start_slot, 0);
        if (G->cfg.end_slot != G->cfg.start_slot) { *p++ = '-'; p = put_u(p, G->cfg.end_slot, 0); }
        if (has_empty) { *p++ = ' '; p = put_u(p, G->cfg.clip_secs, 0); *p++ = 's'; }
        *p = '\0';
        A->print_tiny(line, 2, 17, false, true);
        A->draw_rect(A->fb, 0, 24, 127, 24, true);

        if (!G->clip_count) {
            pr_tiny(T_NONE, 12, 34);
        } else {
            for (uint8_t r = 0; r < VIS_ROWS; ++r) {
                const uint8_t i = (uint8_t)(G->top + r);
                if (i >= G->clip_count) break;
                const rec_clip_item_t *c = &G->clips[i];
                line[0] = i == G->sel ? '>' : ' ';
                p = put_clip_row(line + 1, (uint8_t)(G->clip_count - i), c->bytes, ENTRY_FREQ(c->freq_slot));
                if (G->play_active && i == G->sel) *p++ = G->play_paused ? '=' : '>';
                *p = '\0';
                const uint8_t y = (uint8_t)(26u + r * 6u);
                if (i == G->sel) A->print_inverse(line, 0, y, false, true, 127);
                else             A->print_tiny(line, 2, y, false, true);
            }
        }
    }
    pr_tiny(f1, 2, 48);
    pr_tiny(f2, 2, 56);
    A->blit_full();
}

__attribute__((noinline))
static void handle_settings(uint8_t key)
{
    const int8_t dir = A->nav_dir(key);
    if (dir) {
        if (!G->set_edit) {
            G->set_item = (uint8_t)(A->uidivmod((uint32_t)(G->set_item + (dir > 0 ? 1u : 2u)), 3u) >> 32);
        } else if (G->set_item != SET_LEN) {
            uint8_t *v = G->set_item ? &G->cfg.end_slot : &G->cfg.start_slot;
            *v = (uint8_t)((*v - 1u + (dir > 0 ? 1u : 3u)) & 3u) + 1u;
            if (G->cfg.end_slot < G->cfg.start_slot)
                G->cfg.end_slot = G->cfg.start_slot = *v;
        } else if (G->clip_count || G->rec_active) {
            G->set_msg = 1;
        } else {
            G->set_msg = 0;
            G->cfg.clip_secs = G->cfg.clip_secs == REC_CLIP_4S ? REC_CLIP_8S : REC_CLIP_4S;
        }
    } else if (key == APP_KEY_MENU) {
        G->set_edit ^= 1u;
        G->set_msg = 0;
        if (!G->set_edit) G->rec_slot_idx = 0xFDu;
    } else if (key == APP_KEY_EXIT) {
        G->set_edit = G->set_msg = 0;
        G->screen = SCR_MAIN;
    }
}

__attribute__((section(".text.entry"), used))
void blob_entry(app_state_t *state, uint8_t act, uint8_t key)
{
    G = state;
    A = state->api;
    if (act == ACT_DRAW) {
        do_draw();
        return;
    }

    if (G->screen == SCR_DEL) {
        if (key == APP_KEY_MENU && G->sel < G->clip_count) {
            const rec_clip_item_t c = G->clips[G->sel];
            G->clean_slot_idx = G->erase_job_idx = 0xFFu;
            G->rec_slot_idx = (uint8_t)((ENTRY_SLOT(c.freq_slot) << 4) | ENTRY_IDX(c.freq_slot));
            G->play_pact = 0xFEu;
            G->screen = SCR_MAIN;
        } else if (key == APP_KEY_STAR || key == APP_KEY_EXIT) {
            G->screen = SCR_MAIN;
        }
    } else if (G->screen == SCR_SET) {
        handle_settings(key);
    } else {
        const int8_t dir = A->nav_dir(key);
        if (dir && G->clip_count) {
            G->sel = (uint8_t)(A->uidivmod((uint32_t)(G->sel + (dir < 0 ? G->clip_count - 1u : 1u)), G->clip_count) >> 32);
            if (G->sel < G->top) G->top = G->sel;
            else if (G->sel >= (uint8_t)(G->top + VIS_ROWS)) G->top = (uint8_t)(G->sel - VIS_ROWS + 1u);
        } else if (key == APP_KEY_F) {
            G->armed ^= 1u;
            if (!G->armed && G->rec_active) G->rec_slot_idx = 0xFCu;
        } else if (key == APP_KEY_MENU && (G->play_active || G->clip_count)) {
            G->play_pact = G->play_active ? (G->play_paused ? PACT_RESUME : PACT_PAUSE) : PACT_START;
        } else if (key == APP_KEY_0 || (key == APP_KEY_MENU && !G->clip_count) ||
                   (key == APP_KEY_STAR && G->clip_count)) {
            if (G->play_active) G->play_pact = PACT_STOP;
            if (G->rec_active)  G->rec_slot_idx = 0xFCu;
            G->screen = key == APP_KEY_STAR ? SCR_DEL : SCR_SET;
            G->set_item = SET_START;
            G->set_edit = G->set_msg = 0;
        }
    }
    G->dirty = 1;
}
