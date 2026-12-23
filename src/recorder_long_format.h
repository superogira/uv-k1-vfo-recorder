#ifndef RECORDER_LONG_FORMAT_H
#define RECORDER_LONG_FORMAT_H

#include <stdint.h>

/* Slot-relative offsets. The firmware header sector at offset zero is never
 * programmed or erased by the recorder. Each marker owns a separate page. */
#define RL_FIRST_SLOT       0x040000u
#define RL_SLOT_SIZE        0x020000u
#define RL_SLOT_COUNT       4u
#define RL_SECTOR_SIZE      4096u
#define RL_PAGE_SIZE        256u
#define RL_MANIFEST_OFFSET  0x1000u
#define RL_SEAL_OFFSET      0x1100u
#define RL_METADATA_OFFSET  0x1200u
#define RL_COMMIT_OFFSET    0x1300u
#define RL_PAYLOAD_OFFSET   0x2000u
#define RL_PAYLOAD_MAX      (RL_SLOT_SIZE - RL_PAYLOAD_OFFSET)
#define RL_MAX_SAMPLES      (2u * RL_PAYLOAD_MAX)
#define RL_RATE             4000u
#define RL_VERSION          2u
#define RL_CODEC            1u /* IMA ADPCM, low nibble first */
#define RL_SEAL             0xa5u
#define RL_FREQ_LIMIT       130000000u /* exclusive, in 10 Hz units */

/* Little-endian words, followed by erased padding to the end of the page.
 * CRC fields use reflected IEEE CRC32 with initial/final XOR FFFFFFFF.
 * Manifest: magic, version, slot base, payload address, capacity, rate,
 * codec, CRC. Metadata: magic, version, slot base, samples, byte count,
 * rate, frequency, payload CRC, metadata CRC. A partial final byte has a
 * zero high nibble. The payload predictor and index start at zero. */
#define RL_MANIFEST_MAGIC   UINT32_C(0x324d5256) /* VRM2 */
#define RL_METADATA_MAGIC   UINT32_C(0x32435256) /* VRC2 */
#define RL_MANIFEST_CRC     28u
#define RL_METADATA_CRC     32u
#define RL_MANIFEST_SIZE    (RL_MANIFEST_CRC + 4u)
#define RL_METADATA_SIZE    (RL_METADATA_CRC + 4u)

_Static_assert(RL_MANIFEST_OFFSET == RL_SECTOR_SIZE &&
               RL_SEAL_OFFSET == RL_MANIFEST_OFFSET + RL_PAGE_SIZE &&
               RL_METADATA_OFFSET == RL_SEAL_OFFSET + RL_PAGE_SIZE &&
               RL_COMMIT_OFFSET == RL_METADATA_OFFSET + RL_PAGE_SIZE &&
               RL_COMMIT_OFFSET + RL_PAGE_SIZE <= RL_PAYLOAD_OFFSET,
               "long recording control pages must stay separate");
_Static_assert(RL_PAYLOAD_OFFSET == 2u * RL_SECTOR_SIZE &&
               RL_PAYLOAD_MAX == 30u * RL_SECTOR_SIZE &&
               RL_PAYLOAD_MAX % RL_PAGE_SIZE == 0u,
               "long recording payload must fill exactly thirty sectors");

#endif
