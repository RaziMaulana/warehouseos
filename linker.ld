/* WarehouseOS - linker script (i386, dimuat di 1 MiB) */
ENTRY(_start)

SECTIONS
{
    . = 1M;
    kernel_start = .;

    .multiboot ALIGN(4) : { *(.multiboot) }
    .text      ALIGN(4K) : { *(.text .text.*) }
    .rodata    ALIGN(4K) : { *(.rodata .rodata.*) }
    .data      ALIGN(4K) : { *(.data .data.*) }
    .bss       ALIGN(4K) : { *(COMMON) *(.bss .bss.*) }

    kernel_end = ALIGN(4K);
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
