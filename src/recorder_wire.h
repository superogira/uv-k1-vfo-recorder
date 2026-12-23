#ifndef RECORDER_WIRE_H
#define RECORDER_WIRE_H

#include <stdbool.h>
#include <stdint.h>

#define REC_WIRE_S4_BASE          0x0a0000u
#define REC_WIRE_S4_END           0x0c0000u /* exclusive */
#define REC_WIRE_MANIFEST_BASE    0x0a1000u
#define REC_WIRE_MANIFEST_END     0x0a2000u /* exclusive, includes descriptors */
#define REC_WIRE_MANIFEST_COMMIT  0x0a1100u
#define REC_WIRE_DESC_BASE        0x0a1200u
#define REC_WIRE_DESC_STRIDE      0x0200u
#define REC_WIRE_MANIFEST_SIZE    64u
#define REC_WIRE_INTENT_SIZE      16u
#define REC_WIRE_METADATA_SIZE    64u
#define REC_WIRE_META_OFFSET      0x0100u
#define REC_WIRE_COMMIT_OFFSET    0x3f00u /* relative to payload extent */
#define REC_WIRE_PAYLOAD_BASE     0x0a2000u
#define REC_WIRE_PAYLOAD_STRIDE   0x4000u
#define REC_WIRE_CLIPS            7u
#define REC_WIRE_PAYLOAD_MAX      16000u
#define REC_WIRE_PAGE             256u
#define REC_WIRE_CHUNK            32u
#define REC_WIRE_COMMIT           0xa5u

typedef enum {
    REC_WIRE_OK = 0, REC_WIRE_MORE = 1,
    REC_WIRE_GUARD = -1, REC_WIRE_UNKNOWN = -2,
    REC_WIRE_MISMATCH = -3, REC_WIRE_BLOCKED = -4
} recorder_wire_result_t;

typedef enum {
    REC_WIRE_MANIFEST, REC_WIRE_SEAL_MANIFEST,
    REC_WIRE_INTENT, REC_WIRE_METADATA, REC_WIRE_SEAL_CLIP, REC_WIRE_PAYLOAD
} recorder_wire_region_t;

/* Zero-initialize once per launch; members are private to the transport. Use
 * a single context, serially, from thread mode with interrupts enabled. */
typedef struct {
    uint32_t (*clock)(void);
    const uint8_t *data;
    uint32_t addr, since;
    uint16_t len, pos, polls;
    int8_t phase;
} recorder_wire_t;

/* Caller validates stock Fusion v7.0.0/API and supplies cycles_48mhz. Probe
 * requires JEDEC 85:20:15 and SR1/SR2/CR all zero. Read is direct SPI only,
 * 1..REC_WIRE_CHUNK bytes wholly within S4 or the FMP3 marker pair, with
 * CS closed upon return. Discard
 * the output on failure. Control can interleave its separate resident reads
 * with successful direct reads for dual-path confirmation. Neither probe nor
 * read conveys slot ownership or permission to write. */
recorder_wire_result_t recorder_wire_probe(recorder_wire_t *w, uint32_t (*clock)(void));
recorder_wire_result_t recorder_wire_read(recorder_wire_t *w, uint32_t addr,
                                          uint8_t *out, unsigned len);

/* Control must confirm ownership, live slot/markers and dual-path checks
 * before writing; it owns clip ordering, record bytes, and one-shot policy.
 * Begin is RAM-only. Clip slots are 0..6; manifest operations take slot 0.
 * Only PAYLOAD takes a nonzero offset (page aligned, within 16000 B); pass one
 * page at a time, short only at end of clip. INTENT, MANIFEST and METADATA
 * take exactly 16, 64 and 64 bytes. Seals take NULL/0 and write fixed A5.
 * Keep data stable in RAM until step terminates. */
recorder_wire_result_t recorder_wire_program_begin(recorder_wire_t *w,
    recorder_wire_region_t region, unsigned slot, unsigned offset,
    const uint8_t *data, unsigned len);

/* Each step does at most one SPI frame or one slice of a PP frame; WIP is
 * polled only on subsequent steps. MORE means exclusive SPI/NOR ownership:
 * CS can be low or WEL/WIP set. Service promptly (PP frame <1 ms, WIP <5 ms).
 * Between steps only run bounded work that cannot touch SPI/NOR, including in
 * IRQs. Do not abandon an operation, call a resident SPI user, or exit while
 * MORE. A transport failure is terminal for this context; no retries. BLOCKED
 * is latched and forbids any further resident flash access or normal overlay
 * return, even if CS is high. Control must handle the stop/recovery path. */
recorder_wire_result_t recorder_wire_program_step(recorder_wire_t *w);

/* Abort without sending any more commands. Closes an open PP frame, which
 * may program a prefix, and latches BLOCKED if WREN may have reached NOR. */
recorder_wire_result_t recorder_wire_abort(recorder_wire_t *w);
bool recorder_wire_cs_held(const recorder_wire_t *w);

#endif
