#ifndef T5_PROGRAM_H
#define T5_PROGRAM_H

#ifdef T5_WRITE_ENABLED
#include "t5_probe.h"

/* Direct read-only capability check: only the observed HB chip and all-zero
 * SR1/SR2/CR pass. No mutation; WIP/WEL/SUS return PROBE_BLOCKED. */
probe_result_t t5_program_check(const app_api_t *a);

/* Caller must immediately precede this call with independent resident/direct
 * marker and whole-Slot3 validation, including the runtime slot/ownership
 * checks. clip and meta must contain a stable, complete T5 payload and valid
 * metadata (T5_PAYLOAD_SIZE and T5_META_SIZE bytes). Never retry a failure.
 * PROBE_BLOCKED forbids further resident calls or normal overlay return. */
probe_result_t t5_program_clip(const app_api_t *a, const uint8_t *clip,
                               const uint8_t *meta);
#endif

#endif
