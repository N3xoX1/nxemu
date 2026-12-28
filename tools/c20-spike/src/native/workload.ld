/* Guest image of the workload, loaded as one block at this address (kWorkBase in native_bench.cpp) */
SECTIONS {
    . = 0x80004000;
    .image : {
        KEEP(*(.entries))
        . = ALIGN(4096);
        *(.text*)
        . = ALIGN(4096);
        *(.rodata* .data* .bss*)
    }
    /DISCARD/ : { *(.comment*) *(.note*) *(.eh_frame*) *(.ARM*) }
}
