/* Relocatable Thumb-1 code blob linked at sentinel base 0x10000000. */
ENTRY(blob_entry)

SECTIONS {
    . = 0x10000000;
    .blob : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
        . = ALIGN(4);
        *(.data .data.*)
        . = ALIGN(4);
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(4);
        __bss_end = .;
    }

    ASSERT((blob_entry & ~1) == 0x10000000, "blob_entry must be at offset 0")
    ASSERT(SIZEOF(.blob) <= 0x7C0, "blob exceeds 1984 B stack arena budget")

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.eh_frame*) *(.comment) *(.note.*) }
}
