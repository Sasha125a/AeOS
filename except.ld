/* userspace.ld — linker script для userspace ELF по адресу 0x400000. */
ENTRY(_start)

SECTIONS
{
    . = 0x400000;

    .text : ALIGN(16) {
        *(.text._start)
        *(.text .text.*)
    }

    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
        *(.rodata.str1.1)
        *(.rodata.str1.8)
    }

    .data : ALIGN(16) {
        *(.data .data.*)
    }

    .bss : ALIGN(16) {
        *(.bss .bss.*)
        *(COMMON)
    }

    /DISCARD/ : {
        *(.note .note.*)
        *(.comment)
        *(.eh_frame .eh_frame.*)
        *(.rela .rela.*)
        *(.gnu.*)
        *(.interp)
        *(.dynamic)
        *(.dynsym)
        *(.dynstr)
    }
}