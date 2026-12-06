/* WarehouseOS - GDT, IDT, PIC 8259, PIT 8254 dan dispatcher interrupt */
#include "kernel.h"

/* ================================================================ GDT */
struct gdt_entry { uint16_t limit_low, base_low; uint8_t base_mid, access, gran, base_high; } __attribute__((packed));
struct dt_ptr { uint16_t limit; uint32_t base; } __attribute__((packed));

static struct gdt_entry gdt[3];

static void gdt_set(int i, uint32_t base, uint32_t limit, uint8_t access, uint8_t gran) {
    gdt[i].limit_low = limit & 0xFFFF;
    gdt[i].base_low  = base & 0xFFFF;
    gdt[i].base_mid  = (base >> 16) & 0xFF;
    gdt[i].access    = access;
    gdt[i].gran      = (uint8_t)(((limit >> 16) & 0x0F) | (gran & 0xF0));
    gdt[i].base_high = (base >> 24) & 0xFF;
}

void gdt_init(void) {
    gdt_set(0, 0, 0, 0, 0);
    gdt_set(1, 0, 0xFFFFFFFF, 0x9A, 0xCF);   /* kode ring0 flat (0x08) */
    gdt_set(2, 0, 0xFFFFFFFF, 0x92, 0xCF);   /* data ring0 flat (0x10) */
    static struct dt_ptr gp;
    gp.limit = sizeof(gdt) - 1;
    gp.base  = (uint32_t)gdt;
    __asm__ volatile(
        "lgdt %0\n\t"
        "ljmp $0x08, $1f\n"
        "1:\n\t"
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t" "mov %%ax, %%es\n\t" "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t" "mov %%ax, %%ss\n\t"
        :: "m"(gp) : "eax", "memory");
}

/* ================================================================ IDT */
struct idt_entry { uint16_t off_low, sel; uint8_t zero, attr; uint16_t off_high; } __attribute__((packed));
static struct idt_entry idt[256];

extern char isr_stub_base[];
extern void isr_yield_stub(void);

static void idt_set(int i, uint32_t handler) {
    idt[i].off_low  = handler & 0xFFFF;
    idt[i].sel      = 0x08;
    idt[i].zero     = 0;
    idt[i].attr     = 0x8E;                  /* present, ring0, interrupt gate 32-bit */
    idt[i].off_high = (handler >> 16) & 0xFFFF;
}

void idt_init(void) {
    for (int i = 0; i < 48; i++) idt_set(i, (uint32_t)isr_stub_base + 16u * (uint32_t)i);
    idt_set(0x81, (uint32_t)isr_yield_stub);
    static struct dt_ptr ip;
    ip.limit = sizeof(idt) - 1;
    ip.base  = (uint32_t)idt;
    __asm__ volatile("lidt %0" :: "m"(ip));
}

/* ================================================================ PIC */
void pic_init(void) {
    outb(0x20, 0x11); outb(0xA0, 0x11);      /* ICW1 */
    outb(0x21, 0x20); outb(0xA1, 0x28);      /* ICW2: remap ke vektor 32..47 */
    outb(0x21, 0x04); outb(0xA1, 0x02);      /* ICW3 */
    outb(0x21, 0x01); outb(0xA1, 0x01);      /* ICW4 */
    outb(0x21, 0xE8);                        /* aktifkan IRQ0 (PIT), IRQ1 (kbd), IRQ2 (cascade), IRQ4 (COM1) */
    outb(0xA1, 0xFF);
}

/* ================================================================ PIT */
void pit_init(uint32_t hz) {
    uint32_t div = 1193182 / hz;
    outb(0x43, 0x36);                        /* kanal 0, mode 3, lo/hi byte */
    outb(0x40, (uint8_t)(div & 0xFF));
    outb(0x40, (uint8_t)(div >> 8));
}

/* ====================================================== dispatcher */
volatile uint32_t g_ticks;
static void (*irq_handlers[16])(void);

void irq_register(int irq, void (*handler)(void)) {
    if (irq >= 0 && irq < 16) irq_handlers[irq] = handler;
}

static const char *exc_names[32] = {
    "Divide Error", "Debug", "NMI", "Breakpoint", "Overflow", "Bound Range",
    "Invalid Opcode", "Device Not Available", "Double Fault", "Coprocessor Overrun",
    "Invalid TSS", "Segment Not Present", "Stack Fault", "General Protection",
    "Page Fault", "Reserved", "x87 FPU Error", "Alignment Check", "Machine Check",
    "SIMD FP Exception", "Reserved", "Reserved", "Reserved", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved", "Reserved", "Security", "Reserved"
};

void kpanic(const char *msg) {
    __asm__ volatile("cli");
    kprintf_c(C_RED, "\n*** KERNEL PANIC: %s ***\n", msg);
    for (;;) __asm__ volatile("cli; hlt");
}

uint32_t isr_dispatch(regs_t *r) {
    uint32_t n = r->int_no;

    if (n == 0x81)                           /* yield sukarela */
        return sched_switch((uint32_t)r);

    if (n < 32) {
        thread_t *t = thread_current();
        kprintf_c(C_RED, "\n*** EXCEPTION %u: %s ***\n", n, exc_names[n]);
        kprintf_c(C_RED, "EIP=%x ERR=%x EFLAGS=%x thread=%s\n", r->eip, r->err_code, r->eflags,
                  t ? t->name : "?");
        kpanic("exception CPU tidak tertangani");
    }

    if (n < 48) {
        int irq = (int)n - 32;
        if (irq >= 8) outb(0xA0, 0x20);      /* EOI */
        outb(0x20, 0x20);
        if (irq == 0) {
            g_ticks++;
            return sched_tick((uint32_t)r);
        }
        if (irq_handlers[irq]) irq_handlers[irq]();
    }
    return (uint32_t)r;
}

/* reset lewat keyboard controller; cadangan: triple fault */
void cpu_reboot(void) {
    __asm__ volatile("cli");
    for (int i = 0; i < 100000 && (inb(0x64) & 2); i++) ;
    outb(0x64, 0xFE);
    static struct dt_ptr nullidt;
    __asm__ volatile("lidt %0; int3" :: "m"(nullidt));
    for (;;) __asm__ volatile("hlt");
}
