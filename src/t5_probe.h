#ifndef T5_PROBE_H
#define T5_PROBE_H

#include "app_api.h"

/* Read-only transport. No command accepts an arbitrary opcode or write data. */
typedef enum {
    PROBE_OK, PROBE_GUARD, PROBE_MISMATCH, PROBE_UNKNOWN, PROBE_BLOCKED
} probe_result_t;

typedef struct {
    uint8_t id[3];
    uint8_t sr[3];
    bool known;
    uint8_t guard; /* 0 if stock bus configuration passed; otherwise failing check. */
} probe_info_t;

probe_result_t t5_probe_info(const app_api_t *a, probe_info_t *info);
probe_result_t t5_probe_compare(const app_api_t *a, uint32_t addr,
                                const uint8_t *expected, unsigned len);

#endif
