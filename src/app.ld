/* Native Thumb overlay, F4HWN ABI 1. */
ENTRY(app_main)

MEMORY {
    APP (rwx) : ORIGIN = 0x20000280, LENGTH = 0x1000
}

SECTIONS {
    .app ORIGIN(APP) : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
        . = ALIGN(4);
        *(.data .data.*)
        . = ALIGN(4);
        *(.bss .bss.* COMMON)
        . = ALIGN(4);
    } > APP

    ASSERT((app_main & ~1) == ORIGIN(APP), "app_main must start the overlay")
    ASSERT(SIZEOF(.app) <= LENGTH(APP), "VFO Recorder exceeds the 4 KiB overlay")

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.eh_frame*) *(.comment) *(.note.*) }
}
