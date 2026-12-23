#ifndef RECORDER_LEAF_SUPPORT_H
#define RECORDER_LEAF_SUPPORT_H
#define REC_JOIN_INNER(a,b) a##b
#define REC_JOIN(a,b) REC_JOIN_INNER(a,b)
#define recorder_v8_flash_open REC_JOIN(REC_PREFIX,_open)
#define recorder_v8_flash_read REC_JOIN(REC_PREFIX,_read)
#define recorder_v8_flash_program REC_JOIN(REC_PREFIX,_program)
#define recorder_v8_flash_erase_sector REC_JOIN(REC_PREFIX,_erase)
#define recorder_v8_flash_sector_safe REC_JOIN(REC_PREFIX,_sector_safe)
#define recorder_v8_flash_range_safe REC_JOIN(REC_PREFIX,_range_safe)
#define recorder_v8_flash_slot_safe REC_JOIN(REC_PREFIX,_slot_safe)
#define recorder_v8_flash_slot_owned REC_JOIN(REC_PREFIX,_slot_owned)
#define recorder_v8_flash_blank REC_JOIN(REC_PREFIX,_blank)
#define recorder_v8_flash_stop REC_JOIN(REC_PREFIX,_stop)
#endif
