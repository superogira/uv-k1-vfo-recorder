APP_VMA = 0x20000280;
WINDOW_SIZE = 0x580;
WINDOW_VMA = APP_VMA + 0x1000 - WINDOW_SIZE;
ENTRY(app_main)
SECTIONS {
 .app APP_VMA : { KEEP(*root.o(.text.entry)) *root.o(.text* .rodata* .data*) }
 .app_bss (NOLOAD) : { . = ALIGN(4); *root.o(.bss* COMMON) . = ALIGN(4); __root_end = .; }
 ASSERT(__root_end <= WINDOW_VMA, "root/state overlaps leaf window")
 OVERLAY WINDOW_VMA : NOCROSSREFS AT (APP_VMA + 0x1000) {
 .leaf0 { KEEP(*leaf_home.o(.text.entry)) *leaf_home.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf1 { KEEP(*leaf_record_ui.o(.text.entry)) *leaf_record_ui.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf2 { KEEP(*leaf_library_ui.o(.text.entry)) *leaf_library_ui.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf3 { KEEP(*leaf_clear_ui.o(.text.entry)) *leaf_clear_ui.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf4 { KEEP(*leaf_guard.o(.text.entry)) *leaf_guard.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf5 { KEEP(*leaf_erase.o(.text.entry)) *leaf_erase.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf6 { KEEP(*leaf_write.o(.text.entry)) *leaf_write.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf7 { KEEP(*leaf_capture.o(.text.entry)) *leaf_capture.o(.text* .rodata* .data* .bss* COMMON) *codec.o(.text* .rodata*) }
 .leaf8 { KEEP(*leaf_scan.o(.text.entry)) *leaf_scan.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf9 { KEEP(*leaf_load.o(.text.entry)) *leaf_load.o(.text* .rodata* .data* .bss* COMMON) }
 .leaf10 { KEEP(*leaf_play.o(.text.entry)) *leaf_play.o(.text* .rodata* .data* .bss* COMMON) }
 }
 ASSERT(SIZEOF(.leaf0) <= WINDOW_SIZE, "leaf0 exceeds window")
 ASSERT(SIZEOF(.leaf1) <= WINDOW_SIZE, "leaf1 exceeds window")
 ASSERT(SIZEOF(.leaf2) <= WINDOW_SIZE, "leaf2 exceeds window")
 ASSERT(SIZEOF(.leaf3) <= WINDOW_SIZE, "leaf3 exceeds window")
 ASSERT(SIZEOF(.leaf4) <= WINDOW_SIZE, "leaf4 exceeds window")
 ASSERT(SIZEOF(.leaf5) <= WINDOW_SIZE, "leaf5 exceeds window")
 ASSERT(SIZEOF(.leaf6) <= WINDOW_SIZE, "leaf6 exceeds window")
 ASSERT(SIZEOF(.leaf7) <= WINDOW_SIZE, "leaf7 exceeds window")
 ASSERT(SIZEOF(.leaf8) <= WINDOW_SIZE, "leaf8 exceeds window")
 ASSERT(SIZEOF(.leaf9) <= WINDOW_SIZE, "leaf9 exceeds window")
 ASSERT(SIZEOF(.leaf10) <= WINDOW_SIZE, "leaf10 exceeds window")
 /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.eh_frame*) *(.comment) *(.note.*) }
}
