#include <assert.h>
#include <stdio.h>
#include "../src/adpcm.h"

int main(void)
{
    const uint8_t all = 0x1Eu;
    const uint32_t s1 = REC_FW_SLOT_BASE + REC_FW_SLOT_STRIDE;
    const uint32_t s3 = REC_FW_SLOT_BASE + 3u * REC_FW_SLOT_STRIDE;
    assert(!flash_write_allowed(REC_FW_SLOT_BASE, 1, 1, 4, all));
    assert(!flash_write_allowed(s1, 1, 1, 4, all));
    assert(!flash_write_allowed(s3 + 0x1000u, 1, 1, 4, 0x06u));
    assert(flash_write_allowed(s3 + 0x1000u, 1, 3, 4, all));
    assert(!flash_write_allowed(s3 + 0x1FFF0u, 0x30u, 3, 4, all));
    assert(flash_write_allowed(s3 + 0x1F000u, 0x1000u, 3, 4, all));
    assert(!flash_write_allowed(s3 + 0x1FF00u, 0x200u, 3, 4, all));
    puts("test_storage_guard: ok");
    return 0;
}
