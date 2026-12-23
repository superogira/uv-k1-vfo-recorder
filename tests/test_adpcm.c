#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../src/adpcm.h"

static const uint16_t STEP[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
    73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
    449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
    2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
    7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
    24623,27086,29794,32767
};
static const int8_t IDX[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};

int main(void)
{
    adpcm_t enc, dec;
    adpcm_init(&enc, STEP, IDX);
    adpcm_init(&dec, STEP, IDX);
    unsigned long err = 0;
    uint8_t packed[8000];
    for (unsigned i = 0; i < 16000; ++i) {
        const double x = 2048.0 + 1200.0 * sin((double)i * 2.0 * 3.141592653589793 * 700.0 / 8000.0);
        const uint16_t sample = (uint16_t)(x < 0 ? 0 : x > 4095 ? 4095 : x);
        const uint8_t nib = adpcm_encode(&enc, sample);
        if ((i & 1u) == 0u) packed[i >> 1] = nib;
        else packed[i >> 1] |= (uint8_t)(nib << 4);
        const uint16_t got = adpcm_decode(&dec, nib);
        err += (unsigned long)(got > sample ? got - sample : sample - got);
        assert(got <= 4095u);
    }
    assert(err / 16000u < 250u);
    assert(clip_secs_valid(4) && clip_secs_valid(8) && !clip_secs_valid(5));
    assert(clip_slots_per_fw(4) == 7 && clip_slots_per_fw(8) == 3);
    assert(clip_max_payload(4) == 16368u && clip_max_payload(8) == 32752u);
    assert(clip_bytes_to_tenths(4000) == 10u);
    assert(clip_bytes_to_secs(8000) == 2u);
    rec_cfg_t cfg, round;
    uint8_t raw[REC_CFG_SIZE];
    rec_cfg_defaults(&cfg);
    rec_cfg_pack(&cfg, raw);
    assert(rec_cfg_unpack(raw, &round));
    assert(round.start_slot == 3 && round.end_slot == 4 && round.clip_secs == 4);
    rec_clip_hdr_t h = {REC_CLIP_MAGIC, 14550000u, 12u, 4000u, 4u, REC_FLAG_NARROW, 0xFFFFu};
    rec_clip_hdr_t hout;
    clip_hdr_pack(&h, raw);
    assert(clip_hdr_unpack(raw, &hout));
    assert(hout.freq_10hz == h.freq_10hz && hout.bytes == h.bytes);
    puts("test_adpcm: ok");
    return 0;
}
