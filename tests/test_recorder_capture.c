#include "recorder_capture.h"
#include "adpcm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* CPU-only model. The clock advances on reads so wait_slot is exercised,
 * including modular wrap; the ADC model requires EOC and generates a new
 * result only on a software start. No DMA writes are allowed. */
#define IOPENR  0x40021034u
#define AHBENR  0x40021038u
#define RCC1    0x4002103cu
#define RCC2    0x40021040u
#define CCR1    0x40020008u
#define CCR3    0x40020030u
#define TIM6    0x40001000u
#define SR      0x40012400u
#define CR1     0x40012404u
#define CR2     0x40012408u
#define SQR1    0x40012430u
#define SQR3    0x40012438u
#define DR      0x40012450u
#define MODER   0x50000000u
#define DAC     0x40007400u
#define DHR     0x40007408u
#define DACEN   (1u << 29)
#define START   (1u << 22)

static uint32_t now, last_sample, count, fault_sample, sql_close;
static uint32_t rcc, adc, sqr3, moder, dac, dhr, sr, dr, dma;
static unsigned opens, closes, muted, polls, steps_called, pages, ends, speaker_starts;
static unsigned deadline_fault, no_release, clock_frozen, overrun, held, hold_until;
static unsigned stop_at, abort_seen, quiesced, sql_cost, sql_calls_while_held;
static unsigned freeze_at_step, bad_step_flags, bad_quiesce_flags;
static uint16_t next_offset, expected_clip;
static bool audio_open, speaker;
static uint8_t expected_nibble;
static adpcm_t codec;
static const uint16_t steps[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,
    66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,
    371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,
    1708,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,
    5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,
    18500,20350,22385,24623,27086,29794,32767
};
static const int8_t indices[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};

static uint16_t wave(uint32_t sample) { return (uint16_t)(2000u + (sample & 63u)); }

uint32_t host_read_reg(uint32_t addr)
{
    switch (addr) {
    case IOPENR: case AHBENR: return 1u;
    case RCC2: return 1u << 9;
    case RCC1: return rcc;
    case CCR1: return dma;
    case CCR3: case CR1: case SQR1: case TIM6: return 0u;
    case SR: return sr;
    case CR2: return adc;
    case SQR3: return sqr3;
    case MODER: return moder;
    case DAC: return dac;
    case DHR: return dhr;
    case DR: sr &= ~2u; return dr;
    default: assert(!"unexpected register read"); return 0u;
    }
}

void host_write_reg(uint32_t addr, uint32_t value)
{
    switch (addr) {
    case RCC1: rcc = value; break;
    case MODER: moder = value; break;
    case DAC: dac = value; break;
    case DHR: dhr = value; break;
    case SR: sr &= value; break;
    case CR2:
        adc = value & ~START;
        if (value & START) {
            assert(audio_open && dac == 0x3fu && sqr3 == 4u);
            if (count) assert(now - last_sample >= 5900u && now - last_sample <= 6100u);
            last_sample = now;
            ++count;
            if (count != fault_sample) {
                dr = wave(count - 1u);
                sr = overrun && count == 12u ? 32u : 2u;
            }
            now += 300u;
        }
        break;
    default: assert(!"unexpected write (DMA/timers forbidden)");
    }
}

static uint32_t cycles(void)
{
    if (!clock_frozen) now += 32u;
    return now;
}
static void open_audio(void)
{
    assert(!audio_open && (rcc & DACEN));
    ++opens;
    audio_open = true; dac = 0x3fu; sqr3 = 4u; dhr = 2048u; moder |= 0x300u;
}
static void close_audio(void)
{
    assert(audio_open && !held && !speaker);
    ++closes;
    audio_open = false; dac = 0u; sqr3 = 8u;
}
static void af(uint8_t mode)
{
    assert(!held && !speaker);
    if (mode == APP_AF_MUTE) ++muted;
    else assert(mode == APP_AF_FM);
}
static void path(bool on)
{
    assert(!held);
    if (on) { assert(audio_open && !speaker); ++speaker_starts; }
    speaker = on;
}
static void delay(uint32_t ms) { assert(ms == 50u); now += ms * 48000u; }
static uint16_t sql(uint8_t reg)
{
    assert(reg == 0x0cu);
    if (held) ++sql_calls_while_held;
    ++polls; now += sql_cost;
    return count < sql_close ? 2u : 0u;
}

static void consume(const recorder_capture_page_t *page)
{
    assert(page && page->clip == expected_clip && page->offset == next_offset);
    assert(page->bytes && page->bytes <= 256u);
    if (page->samples) {
        assert(page->bytes == (page->samples + 1u) / 2u - next_offset);
        assert(page->pp == (page->samples >= 64u ? 63u : page->samples - 1u));
    } else assert(page->bytes == 256u);
    for (unsigned j = 0; j < page->bytes; ++j) {
        const uint32_t index = ((uint32_t)expected_clip * 32000u) + ((uint32_t)next_offset + j) * 2u;
        expected_nibble = adpcm_encode(&codec, wave(index));
        if (!page->samples || ((uint32_t)next_offset + j) * 2u + 1u < page->samples)
            expected_nibble |= (uint8_t)(adpcm_encode(&codec, wave(index + 1u)) << 4);
        assert(page->data[j] == expected_nibble);
    }
    ++pages;
    next_offset += page->bytes;
    if (page->samples) {
        ++ends;
        ++expected_clip;
        next_offset = 0u;
        adpcm_init(&codec, steps, indices);
    }
}

static uint8_t step(void *ctx, const recorder_capture_page_t *page, uint16_t budget)
{
    (void)ctx;
    assert(audio_open && budget >= 100u && budget < 6000u);
    ++steps_called;
    if (freeze_at_step && count == freeze_at_step) {
        clock_frozen = 1u;
        return REC_CAPTURE_STOP;
    }
    if (bad_step_flags) return (uint8_t)bad_step_flags;
    if (deadline_fault && count == deadline_fault) now += budget + 1u;
    else now += 100u;
    if (hold_until) held = count < hold_until;
    if (held) return REC_CAPTURE_BUS_HELD;
    if (page && !no_release) {
        consume(page);
        return REC_CAPTURE_RELEASE | (stop_at && count >= stop_at ? REC_CAPTURE_STOP : 0u);
    }
    return stop_at && count >= stop_at ? REC_CAPTURE_STOP : 0u;
}
static uint8_t quiesce(void *ctx, bool aborting)
{
    (void)ctx;
    assert(audio_open);
    ++quiesced;
    abort_seen = aborting;
    held = false;
    return (uint8_t)bad_quiesce_flags;
}

static const app_api_t api = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3u, .api_size = sizeof(app_api_t),
    .af_capture_open = open_audio, .af_capture_close = close_audio,
    .audio_path = path, .set_af = af, .delay_ms = delay, .cycles_48mhz = cycles,
    .bk_read = sql
};
static recorder_capture_config_t cfg = {2u, 0u, 100u, step, NULL, quiesce, false};
static recorder_capture_t cap;

static void reset(void)
{
    now = UINT32_MAX - 3000000u;
    rcc = 0u; adc = 0x000e0001u; sqr3 = 8u; moder = 0x100u; dac = 0u; dhr = 42u;
    sr = dr = dma = 0u; count = fault_sample = 0u;
    sql_close = UINT32_MAX; sql_cost = 3200u;
    opens = closes = muted = polls = steps_called = pages = ends = speaker_starts = 0u;
    deadline_fault = no_release = clock_frozen = overrun = held = hold_until = 0u;
    stop_at = abort_seen = quiesced = sql_calls_while_held = 0u;
    freeze_at_step = bad_step_flags = bad_quiesce_flags = 0u;
    next_offset = expected_clip = 0u;
    audio_open = speaker = false;
    cfg.clip_limit = 2u; cfg.sql_cycles = 0u; cfg.listen = false;
    adpcm_init(&codec, steps, indices);
}
static recorder_capture_result_t run(void)
{
    const recorder_capture_result_t r = recorder_capture_run(&cap, &api, steps, indices, &cfg);
    assert(!audio_open && !speaker && opens == closes && dac == 0u && dhr == 42u && rcc == 0u && moder == 0x100u);
    if (r == REC_CAPTURE_OK) {
        const recorder_capture_page_t *page;
        while ((page = recorder_capture_peek(&cap))) {
            consume(page);
            recorder_capture_release(&cap);
        }
    } else assert(!recorder_capture_peek(&cap));
    return r;
}

int main(void)
{
    reset();
    assert(run() == REC_CAPTURE_OK && count == 64000u && ends == 2u && pages == 126u);
    assert(cap.total_samples == 64000u && cap.clip_count == 2u && opens == 1u && quiesced == 1u);
    reset(); stop_at = 513u;
    assert(run() == REC_CAPTURE_OK && count == 513u && ends == 1u && pages == 2u);
    reset(); stop_at = 512u;
    assert(run() == REC_CAPTURE_OK && count == 512u && ends == 1u && pages == 1u);
    reset(); no_release = 1u;
    assert(run() == REC_CAPTURE_BACKLOG && count == 1024u && abort_seen);
    reset(); fault_sample = 50u;
    assert(run() == REC_CAPTURE_ADC_FAULT && abort_seen);
    reset(); overrun = 1u;
    assert(run() == REC_CAPTURE_ADC_FAULT && abort_seen);
    reset(); deadline_fault = 100u;
    assert(run() == REC_CAPTURE_TIMING && abort_seen);
    reset(); clock_frozen = 1u;
    assert(run() == REC_CAPTURE_TIMING && count == 0u && abort_seen);
    reset(); freeze_at_step = 512u;
    assert(run() == REC_CAPTURE_TIMING && count == 512u && abort_seen);
    reset(); bad_step_flags = REC_CAPTURE_RELEASE | REC_CAPTURE_BUS_HELD;
    assert(run() == REC_CAPTURE_STORAGE_FAULT && abort_seen);
    reset(); bad_step_flags = 0x80u;
    assert(run() == REC_CAPTURE_STORAGE_FAULT && abort_seen);
    reset(); stop_at = 1u; bad_quiesce_flags = REC_CAPTURE_BUS_HELD;
    assert(run() == REC_CAPTURE_STORAGE_FAULT);
    reset(); fault_sample = 1u; bad_quiesce_flags = REC_CAPTURE_RELEASE;
    assert(run() == REC_CAPTURE_STORAGE_FAULT && abort_seen);
    reset(); dma = 1u;
    assert(run() == REC_CAPTURE_BUSY && opens == 0u);
    reset(); cfg.sql_cycles = 3800u; cfg.listen = true; sql_close = 320u;
    assert(run() == REC_CAPTURE_OK && count == 3520u && ends == 1u && polls == 12u && speaker_starts == 1u);
    reset(); cfg.listen = true; fault_sample = 50u;
    assert(run() == REC_CAPTURE_ADC_FAULT && abort_seen && speaker_starts == 1u);
    reset(); cfg.listen = true; cfg.sql_cycles = 3800u; sql_close = 0u;
    assert(run() == REC_CAPTURE_OK && !count && !opens && !speaker_starts);
    reset(); cfg.sql_cycles = 3800u; hold_until = 340u; sql_close = 320u;
    assert(run() == REC_CAPTURE_OK && count > 3520u && !sql_calls_while_held && ends == 1u);
    reset(); cfg.sql_cycles = 3800u; hold_until = 1000u;
    assert(run() == REC_CAPTURE_SQL_BUDGET && abort_seen && !sql_calls_while_held);
    reset(); cfg.sql_cycles = 3000u;
    assert(run() == REC_CAPTURE_SQL_BUDGET && abort_seen);
    puts("recorder capture scheduler tests passed");
    return 0;
}
