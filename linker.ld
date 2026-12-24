ENTRY(_start)

SECTIONS
{
    . = 0x1000000;
    __kernel_start = .;

    .multiboot2 : {
        __sbb_code_start = .;   /* SBB hashes from here (src/kernel/sbb/sbb.c) */
        *(.multiboot2)
    }

    .text : {
        *(.text .text.*)
        __sbb_code_end = .;     /* to here: code only, nothing written at runtime */
    }

    .rodata : {
        *(.rodata)
    }

    .data : {
        *(.data)
    }

    /* SBB's kernel-code stamp: written into the ELF after linking by
       tools/sbb-stamp.py; kept out of the hashed range above. */
    .sbb_digest : {
        KEEP(*(.sbb_digest))
    }

    .bss : {
        *(.bss)
        *(COMMON)
    }
    __kernel_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note*)
    }
}
