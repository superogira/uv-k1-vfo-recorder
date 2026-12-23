#include "adpcm.h"

static int16_t clamp_pred(int32_t v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

void adpcm_init(adpcm_t *st, const uint16_t *step_tab, const int8_t *idx_tab)
{
    st->step_tab = step_tab;
    st->idx_tab = idx_tab;
    st->pred = 0;
    st->step_idx = 0;
}

uint8_t adpcm_encode(adpcm_t *st, uint16_t adc12)
{
    const int32_t sample = ((int32_t)(adc12 & 0x0FFFu) - 2048) * 16;
    int32_t diff = sample - st->pred;
    uint8_t code = 0;
    if (diff < 0) {
        code = 8;
        diff = -diff;
    }

    int32_t step = st->step_tab[st->step_idx];
    int32_t vpdiff = step >> 3;
    for (uint8_t bit = 4; bit; bit >>= 1, step >>= 1) {
        if (diff >= step) {
            code |= bit;
            diff -= step;
            vpdiff += step;
        }
    }

    int16_t idx = (int16_t)(st->step_idx + st->idx_tab[code]);
    st->pred = clamp_pred(code & 8 ? st->pred - vpdiff : st->pred + vpdiff);
    st->step_idx = idx < 0 ? 0 : idx > 88 ? 88 : idx;
    return code;
}

uint16_t adpcm_decode(adpcm_t *st, uint8_t code)
{
    code &= 0x0Fu;
    const int32_t step = st->step_tab[st->step_idx];
    int32_t vpdiff = step >> 3;
    if (code & 4) vpdiff += step;
    if (code & 2) vpdiff += step >> 1;
    if (code & 1) vpdiff += step >> 2;

    int16_t idx = (int16_t)(st->step_idx + st->idx_tab[code]);
    st->pred = clamp_pred(code & 8 ? st->pred - vpdiff : st->pred + vpdiff);
    st->step_idx = idx < 0 ? 0 : idx > 88 ? 88 : idx;

    int32_t out = ((st->pred + 8) >> 4) + 2048;
    return (uint16_t)(out < 0 ? 0 : out > 4095 ? 4095 : out);
}

uint8_t clip_secs_valid(uint8_t s) { return s == REC_CLIP_4S || s == REC_CLIP_8S; }
uint8_t clip_slots_per_fw(uint8_t s) { return s == REC_CLIP_8S ? 3u : 7u; }

uint32_t clip_slot_addr(uint8_t fw_slot, uint8_t idx_in_slot, uint8_t secs)
{
    return REC_FW_SLOT_BASE + (uint32_t)fw_slot * REC_FW_SLOT_STRIDE + REC_FW_SLOT_HDR +
           (uint32_t)idx_in_slot * (secs == REC_CLIP_8S ? 0x8000u : 0x4000u);
}

uint16_t clip_max_payload(uint8_t secs)
{
    return (uint16_t)((secs == REC_CLIP_8S ? 0x8000u : 0x4000u) - REC_CLIP_HDR_SIZE);
}

uint16_t clip_bytes_to_tenths(uint16_t b) { return (uint16_t)(((uint32_t)b + 200u) / 400u); }
uint16_t clip_bytes_to_secs(uint16_t b)   { return (uint16_t)(((uint32_t)b + 2000u) / REC_BYTES_PER_SEC); }

bool flash_write_allowed(uint32_t addr, uint32_t len,
                         uint8_t start_slot, uint8_t end_slot, uint8_t empty_mask)
{
    if (!len || start_slot < REC_FW_SLOT_MIN || end_slot > REC_FW_SLOT_MAX || start_slot > end_slot)
        return false;
    if (addr < REC_FW_SLOT_BASE || addr > 0x000C0000u || len > 0x000C0000u - addr)
        return false;
    const uint32_t end = addr + len - 1u;
    const uint32_t rel0 = addr - REC_FW_SLOT_BASE;
    const uint32_t rel1 = end  - REC_FW_SLOT_BASE;
    const uint8_t s0 = (uint8_t)(rel0 >> 17);
    const uint8_t s1 = (uint8_t)(rel1 >> 17);
    if (s0 != s1 || s0 < start_slot || s0 > end_slot || !(empty_mask & (1u << s0)))
        return false;
    return (rel0 & (REC_FW_SLOT_STRIDE - 1u)) >= REC_FW_SLOT_HDR &&
           (rel1 & (REC_FW_SLOT_STRIDE - 1u)) >= REC_FW_SLOT_HDR;
}

void clip_hdr_pack(const rec_clip_hdr_t *in, uint8_t out[REC_CLIP_HDR_SIZE])
{
    /* Little-endian Cortex-M0+ & x86_64 safe via uint32_t word writes. */
    uint32_t *w = (uint32_t *)(void *)out;
    uint16_t *h = (uint16_t *)(void *)(out + 8);
    w[0] = in->magic;
    w[1] = in->freq_10hz;
    h[0] = in->seq;
    h[1] = in->bytes;
    out[12] = in->secs_max;
    out[13] = in->flags;
    h[3] = in->reserved;
}

bool clip_hdr_unpack(const uint8_t in[REC_CLIP_HDR_SIZE], rec_clip_hdr_t *out)
{
    const uint32_t *w = (const uint32_t *)(const void *)in;
    const uint16_t *h = (const uint16_t *)(const void *)(in + 8);
    out->magic     = w[0];
    out->freq_10hz = w[1];
    out->seq       = h[0];
    out->bytes     = h[1];
    out->secs_max  = in[12];
    out->flags     = in[13];
    out->reserved  = h[3];
    return out->magic == REC_CLIP_MAGIC && clip_secs_valid(out->secs_max) &&
           out->bytes >= 1u && out->bytes <= clip_max_payload(out->secs_max);
}

void rec_cfg_defaults(rec_cfg_t *cfg)
{
    cfg->start_slot = 3u;
    cfg->end_slot   = 4u;
    cfg->clip_secs  = REC_CLIP_4S;
    cfg->version    = REC_CFG_VERSION;
    cfg->next_seq   = 1u;
}

void rec_cfg_pack(const rec_cfg_t *in, uint8_t out[REC_CFG_SIZE])
{
    uint32_t *w = (uint32_t *)(void *)out;
    w[0] = REC_CFG_MAGIC;
    w[1] = (uint32_t)in->start_slot | ((uint32_t)in->end_slot << 8) |
           ((uint32_t)in->clip_secs << 16) | ((uint32_t)REC_CFG_VERSION << 24);
    w[2] = in->next_seq;
    w[3] = ~w[1];
}

bool rec_cfg_unpack(const uint8_t in[REC_CFG_SIZE], rec_cfg_t *out)
{
    const uint32_t *w = (const uint32_t *)(const void *)in;
    if (w[0] != REC_CFG_MAGIC || w[3] != ~w[1])
        return false;
    const uint8_t s0 = (uint8_t)w[1], s1 = (uint8_t)(w[1] >> 8), secs = (uint8_t)(w[1] >> 16);
    if (s0 < REC_FW_SLOT_MIN || s1 > REC_FW_SLOT_MAX || s0 > s1 ||
        !clip_secs_valid(secs) || (uint8_t)(w[1] >> 24) != REC_CFG_VERSION)
        return false;
    out->start_slot = s0;
    out->end_slot   = s1;
    out->clip_secs  = secs;
    out->version    = REC_CFG_VERSION;
    out->next_seq   = (uint16_t)w[2] ? (uint16_t)w[2] : 1u;
    return true;
}
