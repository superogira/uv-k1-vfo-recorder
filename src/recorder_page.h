#ifndef RECORDER_PAGE_H
#define RECORDER_PAGE_H

#include <stdint.h>

/* Functional only in the native HOST_TEST model. ARM public entry points
 * always refuse; RECORDER_PAGE_QUALIFY retains local code for sizing, not
 * a callable target implementation. */
typedef enum {
    REC_PAGE_OK = 0,
    REC_PAGE_GUARD = -1,
    REC_PAGE_UNKNOWN = -2,
    REC_PAGE_MISMATCH = -3,
    REC_PAGE_BLOCKED = -4
} recorder_page_result_t;

/* Zero-init once per launch. Members are private. Use one context serially
 * from thread mode with IRQs enabled; nothing else (including IRQs and DMA)
 * may use SPI2/NOR during a call. ADC DMA on unrelated channels is outside
 * this transport. Between calls, any other SPI2/NOR user must leave the
 * stock bus and NOR idle. Keep buffers in stable RAM, not owned by DMA.
 *
 * A failed transport operation is terminal (invalid API arguments do not
 * latch). BLOCKED means ownership is unsafe: no more direct or resident
 * flash activity or normal overlay return. Do not reset the context to retry.
 * Each locally opened frame is closed before return, including on failure;
 * BLOCKED may mean that the attempted CS release could not be verified. */
typedef struct {
    uint32_t (*clock)(void);
    uint32_t pp_end;
    int8_t fault;
} recorder_page_t;

/* Caller verifies stock Fusion v7.0.0 / API and supplies cycles_48mhz.
 * Requires JEDEC 85:20:15 and exact zero SR1/SR2/CR. Probe is not evidence
 * of S4 ownership or proof of the live firmware/marker policy. */
recorder_page_result_t recorder_page_probe(recorder_page_t *p, uint32_t (*clock)(void));

/* After probe: read 1..256 bytes wholly within S4 (including reserved
 * pages for blank/format checks) or wholly within the read-only FMP3 pair
 * [0x100000, 0x102000) for preflight. Every valid read/program request
 * rechecks exact JEDEC and idle status. Discard out on any failure. */
recorder_page_result_t recorder_page_read(recorder_page_t *p, uint32_t addr,
                                          uint8_t *out, unsigned len);

/* After probe: one page at its absolute S4 format address. Manifest/intent/
 * metadata require 64/16/64 bytes, seals require exactly one A5 byte, and
 * payload takes 1..256 bytes up to the extent's 16000-byte payload limit.
 * The caller owns reservation, live policy checks, serialization, ordering
 * and one-shot use (only the last payload page of a clip may be short).
 * Success requires whole-page blank before PP and exact data plus an erased
 * tail after PP. Failure can leave programmed bytes; no recovery commands. */
recorder_page_result_t recorder_page_program(recorder_page_t *p, uint32_t addr,
                                             const uint8_t *data, unsigned len);

#endif
