/* Link a data-only asset at address 0 for ARM (test ground truth). */
SECTIONS
{
    .data 0x00000000 : { *(.data) *(.data.*) *(.rodata) *(.rodata.*) *(.bss) *(COMMON) }
    /DISCARD/ : { *(.ARM.attributes) *(.comment) *(.note*) }
}
