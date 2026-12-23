/* Minimal division forwarders for standalone relocatable blobs (uses app_state_t.api). */
#include "state.h"

/* Pointers patched by blob_entry before calling helpers; placed in .data. */
const app_api_t *blob_api;

uint64_t __aeabi_idivmod(int32_t n, int32_t d)    { return blob_api->idivmod(n, d); }
uint64_t __aeabi_idiv(int32_t n, int32_t d)       __attribute__((alias("__aeabi_idivmod")));
uint64_t __aeabi_uidivmod(uint32_t n, uint32_t d) { return blob_api->uidivmod(n, d); }
uint64_t __aeabi_uidiv(uint32_t n, uint32_t d)    __attribute__((alias("__aeabi_uidivmod")));
