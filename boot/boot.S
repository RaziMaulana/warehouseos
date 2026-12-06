# WarehouseOS - entry point Multiboot (GRUB)
.set MB_MAGIC,    0x1BADB002
.set MB_FLAGS,    0x00000003            # align modul + minta info memori
.set MB_CHECKSUM, -(MB_MAGIC + MB_FLAGS)

.section .multiboot, "a"
.align 4
.long MB_MAGIC
.long MB_FLAGS
.long MB_CHECKSUM

.section .bss
.align 16
.global boot_stack_bottom
boot_stack_bottom:
.skip 32768
.global boot_stack_top
boot_stack_top:

.section .text
.global _start
.type _start, @function
_start:
    cli
    movl $boot_stack_top, %esp
    xorl %ebp, %ebp
    pushl %ebx                 # arg2: pointer multiboot_info
    pushl %eax                 # arg1: magic
    call kmain
1:  cli
    hlt
    jmp 1b
