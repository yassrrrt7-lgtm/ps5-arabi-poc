OUTPUT_FORMAT("elf64-x86-64")
ENTRY(_afr_entries)

SECTIONS {
    . = 0x0;
    .text.entries : { KEEP(*(.text.entries)) }

    . = 0x100;
    .afr_state : { KEEP(*(.afr_state)) }

    . = ALIGN(0x100);
    .text : { *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .bss : { *(.bss .bss.* COMMON) }

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
        *(.note*)
        *(.got)
        *(.got.plt)
        *(.got.*)
        *(.plt)
        *(.plt.*)
        *(.rela*)
        *(.rel.*)
        *(.dynamic)
        *(.dynsym)
        *(.dynstr)
        *(.gnu.hash)
        *(.hash)
    }
}
