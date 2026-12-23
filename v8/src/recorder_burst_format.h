#ifndef RECORDER_BURST_FORMAT_H
#define RECORDER_BURST_FORMAT_H

#include <stdint.h>

/* Buffered clips are independent ADPCM streams, low nibble first. The
 * untouched firmware header is followed by a recorder manifest sector.
 * Forty-eight ten-page extents use the remaining thirty sectors exactly. */
#define RB_FIRST_SLOT       0x40000u
#define RB_SLOT_SIZE        0x20000u
#define RB_SLOT_COUNT       4u
#define RB_PAGE_SIZE        256u
#define RB_SECTOR_SIZE      4096u
#define RB_MANIFEST_OFFSET  0x1000u
#define RB_SEAL_OFFSET      0x1100u
#define RB_DATA_OFFSET      0x2000u
#define RB_STRIDE           0xa00u
#define RB_CLIPS            48u
#define RB_PAYLOAD_BYTES    2048u
#define RB_META_OFFSET      0x800u
#define RB_COMMIT_OFFSET    0x900u
#define RB_SAMPLES          4096u
#define RB_RATE             4000u
#define RB_VERSION          3u
#define RB_CODEC            1u
#define RB_COMMIT           0xa5u
#define RB_FREQ_LIMIT       130000000u
#define RB_MANIFEST_MAGIC   UINT32_C(0x334d5256) /* VRM3 */
#define RB_META_MAGIC       UINT32_C(0x33435256) /* VRC3 */
#define RB_MANIFEST_CRC     32u
#define RB_META_CRC         32u
#define RB_MANIFEST_SIZE    36u
#define RB_META_SIZE        36u
#define RB_VERSION4         4u
#define RB_MANIFEST_MAGIC4  UINT32_C(0x344d5256) /* VRM4 */
#define RB_META_MAGIC4      UINT32_C(0x34435256) /* VRC4 */
#define RB_META_CRC4        36u
#define RB_META_SIZE4       40u
#define RB_MOD_FM           0u
#define RB_MOD_AM           1u

/* All fields are u32 little-endian. IEEE reflected CRC32 uses initial and
 * final XOR FFFFFFFF. Unspecified control bytes remain FF.
 * Manifest: magic, version, absolute slot base, absolute data base, stride,
 * count, sample rate, codec, CRC of the first 32 bytes.
 * Metadata: magic, version, sequence (one-based), sample count, sample rate,
 * payload bytes, frequency in 10 Hz, payload CRC, CRC of first 32 bytes.
 * Payload is programmed first, metadata second and exact A5 commit last.
 * A seal/commit occupies its own page with an otherwise erased tail.
 * VRM4 uses the same manifest fields with magic/version 4. VRC4 appends
 * modulation (0 FM, 1 AM) at offset 32, then CRC of the first 36 bytes.
 * VRC3 has implicit FM modulation. Page and payload geometry is shared. */
_Static_assert(RB_DATA_OFFSET + RB_CLIPS * RB_STRIDE == RB_SLOT_SIZE,
               "burst extents must fill thirty sectors");
_Static_assert(RB_META_OFFSET == RB_PAYLOAD_BYTES &&
               RB_COMMIT_OFFSET == RB_META_OFFSET + RB_PAGE_SIZE &&
               RB_STRIDE == RB_COMMIT_OFFSET + RB_PAGE_SIZE,
               "burst control pages must not overlap the payload");
_Static_assert(RB_SAMPLES == 2u * RB_PAYLOAD_BYTES,
               "four-bit ADPCM sample geometry");

#endif
