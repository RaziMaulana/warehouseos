/* WarehouseOS - titik masuk kernel dan urutan boot */
#include "kernel.h"

static void ok_line(const char *msg) {
    kprintf("[");
    kprintf_c(C_GREEN, " OK ");
    kprintf("] %s\n", msg);
}

static void result_line(int ok, const char *msg) {
    kprintf("[");
    if (ok) kprintf_c(C_GREEN, " OK "); else kprintf_c(C_RED, "FAIL");
    kprintf("] %s\n", msg);
}

void print_logo(void) {
    int narrow = (80 - console_pane_width()) < 60;       /* window ps aktif -> area teks sempit */
    kprintf_c(C_YELLOW, "\n     +--------+\n    /        /|\n   +--------+ |      ");
    kprintf_c(C_CYAN, "W A R E H O U S E   O S\n");
    kprintf_c(C_YELLOW, "   |  WOS   | +      ");
    if (!narrow) kprintf("Mini OS Manajemen Inventaris v%s", WOS_VERSION);
    kprintf("\n");
    kprintf_c(C_YELLOW, "   |  [==]  |/       ");
    if (!narrow) kprintf("Shell internal: WSH (WarehouseOS Shell)");
    kprintf("\n");
    kprintf_c(C_YELLOW, "   +--------+\n");
    if (narrow) {                                          /* keterangan dipindah ke bawah agar tidak terlipat */
        kprintf("   Mini OS Manajemen Inventaris v%s\n", WOS_VERSION);
        kprintf("   Shell internal: WSH (WarehouseOS Shell)\n");
    }
    kprintf("\n");
}

void kmain(uint32_t magic, void *mbi) {
    console_init();
    print_logo();
    kprintf("Booting...\n");

    gdt_init();  ok_line("GDT dimuat (kode/data flat ring 0)");
    idt_init();  ok_line("IDT dimuat (32 exception, 16 IRQ, yield 0x81)");
    pic_init();  ok_line("PIC 8259 diremap ke vektor 32-47");

    pmm_init(magic, mbi);
    {
        char b[96];
        ksnprintf(b, sizeof b, "Physical Memory Manager: %u KB RAM, %u frame bebas", mem_total_kb(), pmm_free_frames());
        ok_line(b);
    }
    heap_init();
    {
        heap_stats_t h; heap_get_stats(&h);
        char b[96];
        ksnprintf(b, sizeof b, "Kernel heap: %u KB", h.heap_size / 1024);
        ok_line(b);
    }

    sched_init();
    ok_line("Scheduler: thread kernel + idle dibuat");
    input_init();
    pit_init(PIT_HZ);
    __asm__ volatile("sti");                              /* mulai multitasking preemptive */
    ok_line("PIT 1000 Hz aktif, interrupt diaktifkan, keyboard siap");

    result_line(mem_selftest(), "Tes alokasi/dealokasi memori (alloc, free, koalesensi, kebocoran)");
    kprintf("[....] Tes scheduler Preemptive Round Robin (300 ms)\n");
    {
        char qb[80];
        ksnprintf(qb, sizeof qb, "Tes scheduler: perpindahan antar-thread & time quantum %d ms", QUANTUM_MS);
        result_line(sched_selftest(), qb);
    }

    int fresh = inv_init();
    {
        fs_info_t fi; fs_info(&fi);
        char b[110];
        ksnprintf(b, sizeof b, "Filesystem WFS1 (%s): %s", fi.persistent ? "disk ATA persisten" : "RAM disk, TIDAK persisten",
                  fresh ? "disk baru diformat" : "data lama dimuat");
        ok_line(b);
        if (!fi.persistent)
            kprintf_c(C_YELLOW, "      Peringatan: tidak ada disk ATA. Jalankan QEMU dengan -drive file=disk.img,format=raw,if=ide\n");
    }
    vfs_init();
    ok_line("VFS: /home siap untuk berkas teks (izin pemilik/lainnya)");
    inv_stats_t st; inv_stats(&st);
    {
        char b[96];
        ksnprintf(b, sizeof b, "Inventaris: %u barang, %u transaksi tersimpan", st.items, st.history_records);
        ok_line(b);
    }

    auditor_start();
    ok_line("Auto-Auditor berjalan sebagai background thread");
    kprintf_c(C_BRIGHT, "\nKetik 'help' untuk daftar perintah.\n");
    kprintf("Anda masuk sebagai 'guest' (hanya baca). Untuk mengubah data: login admin admin123\n\n");

    shell_run();
}
