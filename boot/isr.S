# WarehouseOS - stub ISR/IRQ + jalur umum interrupt.
#
# Context switch dilakukan lewat jalur ini: isr_dispatch() menerima pointer
# ke frame register di stack thread saat ini dan mengembalikan ESP milik
# thread yang akan dijalankan berikutnya.

.section .text

# ---- 48 stub (vektor 0..47), tiap stub diratakan 16 byte ----
.align 16
.global isr_stub_base
isr_stub_base:
.set i, 0
.rept 48
    .align 16
    .if (i==8)||(i==10)||(i==11)||(i==12)||(i==13)||(i==14)||(i==17)||(i==30)
        pushl $i                 # CPU sudah mendorong error code
    .else
        pushl $0                 # error code palsu
        pushl $i
    .endif
    jmp isr_common
    .set i, i+1
.endr

# ---- vektor 0x81: yield sukarela (int $0x81) ----
.align 16
.global isr_yield_stub
isr_yield_stub:
    pushl $0
    pushl $0x81
    jmp isr_common

isr_common:
    pusha
    cld
    pushl %esp                   # arg: regs_t*
    call isr_dispatch
    addl $4, %esp
    movl %eax, %esp              # pindah ke stack thread tujuan
    popa
    addl $8, %esp                # buang int_no + err_code
    iret
