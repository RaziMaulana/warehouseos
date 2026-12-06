/* WarehouseOS - shell CLI dan seluruh perintah */
#include "kernel.h"

#define LINE_MAX_  200
#define MAX_ARGS   8
#define FS_LIST_MAX 32

static char line[LINE_MAX_];
static int  line_len;
static volatile int at_prompt;

static void build_prompt(char *buf, size_t n) { ksnprintf(buf, n, "%s@wsh> ", auth_name()); }

/* Buffer kerja perintah. Dahulu static & dipakai bersama; kini tiap job latar
 * belakang punya salinan sendiri agar perintah yang berjalan bersamaan tidak
 * saling menimpa data. Shell (foreground) memakai fg_ctx. */
typedef struct {
    item_t    snap[MAX_ITEMS];
    tx_t      hist[50];
    fs_stat_t ls[FS_LIST_MAX];
} ctx_t;

typedef struct {
    volatile int used;                 /* slot terpakai                        */
    uint32_t     tid, num;             /* thread pelaksana, nomor job [n]      */
    char         cmd[LINE_MAX_];       /* salinan perintah (di-tokenize in-place) */
    char         label[LINE_MAX_];     /* salinan utuh untuk ditampilkan       */
    ctx_t        ctx;
} job_t;

static ctx_t fg_ctx;
static job_t jobs[MAX_JOBS];
static uint32_t job_seq;

static ctx_t *cur_ctx(void) {
    uint32_t f = irq_save();
    uint32_t id = thread_current()->id;
    ctx_t *r = &fg_ctx;
    for (int i = 0; i < MAX_JOBS; i++)
        if (jobs[i].used && jobs[i].tid == id) { r = &jobs[i].ctx; break; }
    irq_restore(f);
    return r;
}

/* ----------------------------------------- notifikasi dari thread lain */
/* kedua helper dipanggil dengan interrupt mati dan hanya saat at_prompt */
static void prompt_erase(void) {                      /* hapus baris yang sedang diketik */
    char blank[LINE_MAX_ + 10];
    char pr[40]; build_prompt(pr, sizeof pr);
    int n = (int)strlen(pr) + line_len;
    if (n > LINE_MAX_) n = LINE_MAX_;
    memset(blank, ' ', (size_t)n);
    blank[n] = 0;
    kputs("\r"); kputs(blank); kputs("\r");
}
static void prompt_redraw(void) {
    char pr[40]; build_prompt(pr, sizeof pr);
    kprintf_c(C_GREEN, "%s", pr);
    line[line_len] = 0;
    kputs(line);
}

void shell_notify(const char *msg, uint8_t color) {
    uint32_t f = irq_save();
    if (at_prompt) prompt_erase();
    kprintf_c(color, "%s\n", msg);
    if (at_prompt) prompt_redraw();
    irq_restore(f);
}

/* ------------------------------------------------------------ helper */
static void usage(const char *s) { kprintf_c(C_YELLOW, "Penggunaan: %s\n", s); }
static void fail(int code)       { kprintf_c(C_RED, "Gagal: %s\n", inv_strerror(code)); }

static const char *status_of(const item_t *it, uint8_t *color) {
    if (it->qty == 0) { *color = C_RED; return "HABIS"; }
    if (it->qty <= it->min_stock) { *color = C_YELLOW; return "RENDAH"; }
    *color = C_GREEN; return "OK";
}

static void print_uptime(void) {
    uint32_t ms = g_ticks;
    kprintf("%u.%03u detik", ms / 1000, ms % 1000);
}

static void cmd_quantum(int argc, char *argv[]) {
    if (argc >= 2) {
        if      (!strcmp(argv[1], "on"))  { quantum_monitor_start(); kprintf("Monitor quantum AKTIF (interval %u ms, TID %u)\n", quantum_monitor_interval(), thread_display_tid(quantum_monitor_tid())); }
        else if (!strcmp(argv[1], "off")) { quantum_monitor_stop();  kprintf("Monitor quantum NONAKTIF\n"); }
        else {
            uint32_t ms;
            if (parse_uint(argv[1], &ms) == 0) {
                quantum_monitor_set(ms);
                quantum_monitor_start();
                kprintf("Monitor quantum AKTIF, interval %u ms (TID %u)\n", quantum_monitor_interval(), thread_display_tid(quantum_monitor_tid()));
            } else usage("quantum [on|off|<interval_ms>]");
        }
    }
    kprintf("  status : %s, interval %u ms, TID %u (thread latar, mencetak via shell_notify)\n",
            quantum_monitor_on() ? "AKTIF" : "NONAKTIF", quantum_monitor_interval(), thread_display_tid(quantum_monitor_tid()));
}

static int get_id(const char *s, uint32_t *id) {
    if (parse_uint(s, id) || !*id) { kprintf_c(C_RED, "ID barang harus berupa angka > 0\n"); return -1; }
    return 0;
}


/* ------------------------------------- ps: window monitor thread (panel) */
/* Window kecil di sisi kanan layar OS (seperti Task Manager) yang diperbarui
 * terus oleh thread "ps-pane" selagi shell tetap dipakai di sebelah kirinya.
 *   ps [on|<ms>]  buka window / ubah kecepatan refresh   ps off  tutup
 *   ps sort <cpu|tid|name|state>                          ps once  cetak sekali
 *   ps history ...  riwayat status & lama tiap thread (termasuk yang sudah selesai) */
#define PANE_W 30                       /* lebar window (termasuk garis pemisah) */
enum { PS_SORT_CPU, PS_SORT_TID, PS_SORT_NAME, PS_SORT_STATE, PS_SORT_N };

typedef struct { thread_t t; uint32_t pm; } ps_row_t;     /* pm = CPU permil (1/10 %) */
typedef struct { uint32_t id, run; } ps_prev_t;

static thread_t  ps_snap[MAX_THREADS];
static ps_row_t  ps_rows[MAX_THREADS];
static ps_prev_t ps_prev[MAX_THREADS];
static volatile int      ps_on, ps_sort = PS_SORT_CPU;
static volatile uint32_t ps_refresh = 500, ps_tid;

static int ps_rank(tstate_t s) {                          /* urutan status: aktif dulu */
    switch (s) {
    case T_RUNNING: return 0; case T_READY: return 1; case T_NEW: return 2;
    case T_BLOCKED: return 3; case T_SLEEPING: return 4; default: return 5;
    }
}

/* true bila a harus berada SEBELUM b */
static int ps_before(const ps_row_t *a, const ps_row_t *b, int sort) {
    switch (sort) {
    case PS_SORT_TID:   return a->t.tid < b->t.tid;
    case PS_SORT_NAME:  { int c = strcmp(a->t.name, b->t.name); return c ? c < 0 : a->t.tid < b->t.tid; }
    case PS_SORT_STATE: { int ra = ps_rank(a->t.state), rb = ps_rank(b->t.state);
                          return ra != rb ? ra < rb : a->t.tid < b->t.tid; }
    default:            return a->pm != b->pm ? a->pm > b->pm : a->t.tid < b->t.tid;
    }
}

static void ps_bar(char *out, uint32_t pm, int width) {   /* ####------ */
    int fill = (int)((pm * (uint32_t)width + 500) / 1000);
    if (fill > width) fill = width;
    for (int k = 0; k < width; k++) out[k] = k < fill ? '#' : '-';
    out[width] = 0;
}

static uint8_t ps_color(const thread_t *t) {
    if (t->is_idle) return C_GRAY;
    switch (t->state) {
    case T_RUNNING:  return C_GREEN;
    case T_READY:    return C_BRIGHT;
    case T_NEW:      return C_CYAN;
    case T_BLOCKED:  return C_YELLOW;
    case T_SLEEPING: return C_NORMAL;
    default:         return C_RED;
    }
}

static const char *ps_short(tstate_t s) {
    static const char *n[] = { "---", "NEW", "RDY", "RUN", "BLK", "SLP", "END" };
    return n[s];
}
static const char *ps_sortname(int s) {
    static const char *n[] = { "cpu", "tid", "name", "state" };
    return n[s];
}

static void ps_pane_main(void *arg) {
    (void)arg;
    int nprev = thread_snapshot(ps_snap, MAX_THREADS);           /* baseline CPU */
    for (int i = 0; i < nprev; i++) { ps_prev[i].id = ps_snap[i].id; ps_prev[i].run = ps_snap[i].run_ticks; }
    uint32_t t_prev = g_ticks, ctx_prev = sched_ctx_switches();
    int first = 1;

    while (ps_on) {
        uint32_t need = first ? 150 : ps_refresh;
        while (ps_on && g_ticks - t_prev < need) thread_sleep(20);   /* tidur pendek: cepat tanggap saat 'ps off' */
        if (!ps_on) break;

        uint32_t now = g_ticks, dt = now - t_prev;
        if (!dt) dt = 1;
        int n = thread_snapshot(ps_snap, MAX_THREADS);
        uint32_t idle_pm = 0;
        int cnt[7] = { 0 };
        for (int i = 0; i < n; i++) {                            /* CPU = selisih tick / selisih waktu */
            uint32_t before = 0;
            for (int j = 0; j < nprev; j++) if (ps_prev[j].id == ps_snap[i].id) { before = ps_prev[j].run; break; }
            uint32_t pm = (ps_snap[i].run_ticks - before) * 1000 / dt;
            if (pm > 1000) pm = 1000;
            ps_rows[i].t = ps_snap[i]; ps_rows[i].pm = pm;
            if (ps_snap[i].is_idle) idle_pm = pm;
            cnt[ps_snap[i].state]++;
        }
        uint32_t busy = 1000 - idle_pm;
        nprev = n;
        for (int i = 0; i < n; i++) { ps_prev[i].id = ps_snap[i].id; ps_prev[i].run = ps_snap[i].run_ticks; }
        for (int i = 1; i < n; i++) {                            /* insertion sort */
            ps_row_t x = ps_rows[i]; int j = i - 1;
            while (j >= 0 && ps_before(&x, &ps_rows[j], ps_sort)) { ps_rows[j + 1] = ps_rows[j]; j--; }
            ps_rows[j + 1] = x;
        }

        char b[PANE_W + 8], bar[16];
        uint32_t cs = sched_ctx_switches();
        ksnprintf(b, sizeof b, "| TASK MANAGER  up %us", now / 1000);
        console_pane_put(0, C_CYAN, b);
        ps_bar(bar, busy, 10);
        ksnprintf(b, sizeof b, "| CPU [%s] %3u%%", bar, busy / 10);
        console_pane_put(1, busy > 800 ? C_RED : busy > 500 ? C_YELLOW : C_GREEN, b);
        heap_stats_t h; heap_get_stats(&h);
        uint32_t hpm = h.heap_size ? (h.used_bytes / 64) * 1000 / (h.heap_size / 64) : 0;
        ps_bar(bar, hpm, 10);
        ksnprintf(b, sizeof b, "| MEM [%s] %3u%%", bar, hpm / 10);
        console_pane_put(2, C_CYAN, b);
        ksnprintf(b, sizeof b, "| thread:%d run:%d rdy:%d", n, cnt[T_RUNNING], cnt[T_READY]);
        console_pane_put(3, C_NORMAL, b);
        ksnprintf(b, sizeof b, "| blk:%d slp:%d ctx:+%u/s", cnt[T_BLOCKED], cnt[T_SLEEPING], (cs - ctx_prev) * 1000 / dt);
        console_pane_put(4, C_NORMAL, b);
        console_pane_put(5, C_BRIGHT, "| TID Nama         St  CPU%/ms");

        int rows = 18;                                           /* baris 6..23 */
        th_end_t ended[16];                                      /* thread yang sudah TERMINATED & di-reap */
        int ne = 0;
        if (n + 2 <= rows) {
            int got = thread_history_recent_ended(ended, 16);
            for (int e = 0; e < got; e++) {
                int live = 0;                                    /* yang masih zombie sudah tampil di atas */
                for (int i = 0; i < n; i++) if (ps_snap[i].id == ended[e].id) live = 1;
                if (!live) ended[ne++] = ended[e];
            }
        }
        for (int r = 0; r < rows; r++) {
            if (r >= n && ne) {                                  /* bagian riwayat: thread yang sudah selesai */
                int k = r - n - 1;
                if (k < 0) { console_pane_put(6 + r, C_GRAY, "| -- selesai (riwayat) --"); continue; }
                if (k < ne) {
                    char nm[13], cpu[8];
                    kstrlcpy(nm, ended[k].name, sizeof nm);
                    ksnprintf(cpu, sizeof cpu, "%ums", ended[k].cpu_ms);
                    ksnprintf(b, sizeof b, "| %3u %-12s %s %5s", ended[k].tid, nm, ps_short(T_ZOMBIE), cpu);
                    console_pane_put(6 + r, C_GRAY, b);
                    continue;
                }
            }
            if (r >= n) { console_pane_put(6 + r, C_NORMAL, "|"); continue; }
            if (r == rows - 1 && n > rows) {
                ksnprintf(b, sizeof b, "| ... +%d thread lain", n - (rows - 1));
                console_pane_put(6 + r, C_GRAY, b);
                continue;
            }
            const thread_t *t = &ps_rows[r].t;
            char nm[13], cpu[8];
            kstrlcpy(nm, t->name, sizeof nm);
            ksnprintf(cpu, sizeof cpu, "%u.%u", ps_rows[r].pm / 10, ps_rows[r].pm % 10);
            ksnprintf(b, sizeof b, "| %3u %-12s %s %5s", t->tid, nm, ps_short(t->state), cpu);
            console_pane_put(6 + r, ps_color(t), b);
        }
        ksnprintf(b, sizeof b, "| 'ps off' tutup  urut:%s", ps_sortname(ps_sort));
        console_pane_put(24, C_GRAY, b);

        t_prev = now; ctx_prev = cs; first = 0;
    }
}

static void ps_stop(void) {
    ps_on = 0;
    if (ps_tid) { thread_join(ps_tid); ps_tid = 0; }
    console_pane_disable();
}

static int ps_start(void) {
    if (ps_on && ps_tid && thread_alive(ps_tid)) return 0;
    ps_on = 1;
    console_pane_enable(PANE_W);
    ps_tid = thread_create("ps-pane", ps_pane_main, 0);
    if (!ps_tid) { ps_on = 0; console_pane_disable(); return -1; }
    return 0;
}

/* ---------------------------------------- ps history: riwayat status thread */
/* Semua thread (juga yang sudah TERMINATED & di-reap) dicatat kernel tiap pindah status,
 * lengkap dengan LAMA di tiap status (ms). Satuan waktu: ms.
 *   ps history              ringkasan semua thread (total ms per status)
 *   ps history <tid|nama>   rincian urut waktu: status apa saja & berapa lama
 *   ps history full         rincian seluruh thread          ps history clear  hapus yang sudah selesai */
static th_hist_t hs_buf;

static uint8_t hs_color(int st) {
    switch (st) {
    case T_RUNNING: return C_GREEN;  case T_READY: return C_BRIGHT;  case T_NEW: return C_CYAN;
    case T_BLOCKED: return C_YELLOW; case T_SLEEPING: return C_NORMAL; default: return C_RED;
    }
}

static const char *hs_status(const th_hist_t *h) { return h->done ? "TERMINATED" : tstate_name((tstate_t)h->cur_state); }

static void hs_summary(const th_hist_t *h) {
    char nm[14];
    kstrlcpy(nm, h->name, sizeof nm);
    kprintf_c(hs_color(h->cur_state), "  %-3u %-13s %-14s %6ums %6ums\n", h->tid, nm, hs_status(h), h->life, h->cpu_ms);
    kprintf_c(C_GRAY, "      NEW %u | RDY %u | RUN %u | BLK %u | SLP %u\n",
              h->total[T_NEW], h->total[T_READY], h->total[T_RUNNING], h->total[T_BLOCKED], h->total[T_SLEEPING]);
}

static void hs_line(uint32_t no, const th_hist_t *h, uint32_t start, int st, uint32_t dur, const char *note) {
    char at[14], len[40];
    ksnprintf(at, sizeof at, "+%ums", start - h->created);
    if (note && !*note) ksnprintf(len, sizeof len, "%u ms", dur);
    else if (note)      ksnprintf(len, sizeof len, "%u ms %s", dur, note);
    else                ksnprintf(len, sizeof len, "-");
    kprintf_c(hs_color(st), "  %-4u %-9s %-15s %s\n", no, at, tstate_name((tstate_t)st), len);
}

static void hs_detail(const th_hist_t *h) {
    kprintf_c(C_BRIGHT, "Thread TID %u \"%s\"  [%s]\n", h->tid, h->name, hs_status(h));
    kprintf("  dibuat t=%ums | umur %ums | CPU %ums | di-preempt %u kali\n", h->created, h->life, h->cpu_ms, h->preempt);
    kprintf_c(C_GRAY, "  %-4s %-9s %-15s %s\n", "#", "mulai", "status", "lama");
    if (h->dropped) kprintf_c(C_YELLOW, "  ... %u status paling awal tidak dirinci (total per status tetap lengkap)\n", h->dropped);
    uint32_t no = h->dropped;
    for (uint32_t i = 0; i < h->nseg; i++) { no++; hs_line(no, h, h->seg[i].start, h->seg[i].state, h->seg[i].dur, ""); }
    no++;
    if (h->done) hs_line(no, h, h->cur_start, h->cur_state, 0, 0);
    else         hs_line(no, h, h->cur_start, h->cur_state, h->cur_dur, "(sedang berjalan)");
    kprintf_c(C_GRAY, "  Total per status:");
    for (int st = T_NEW; st <= T_SLEEPING; st++)
        if (h->entries[st]) kprintf_c(C_GRAY, " %s %ums (%ux);", tstate_name((tstate_t)st), h->total[st], h->entries[st]);
    kprintf("\n");
}

static void ps_history(int argc, char **argv) {
    const char *a = argc >= 3 ? argv[2] : 0;
    if (argc > 3) { usage("ps history [tid|nama|full|clear]"); return; }
    if (a && !strcmp(a, "clear")) {
        kprintf("%d catatan thread yang sudah selesai dihapus (thread yang masih hidup tetap dicatat)\n", thread_history_clear());
        return;
    }
    int total = thread_history_count();
    if (!total) { kprintf("Belum ada riwayat thread\n"); return; }
    int full = a && (!strcmp(a, "full") || !strcmp(a, "all"));
    uint32_t q = 0;
    int by_tid = a && !full && !parse_uint(a, &q);
    int shown = 0, alive = 0, ended = 0;
    if (!a) {
        kprintf_c(C_BRIGHT, "Riwayat thread (urut waktu dibuat; satuan ms)\n");
        kprintf_c(C_BRIGHT, "  %-3s %-13s %-14s %8s %8s\n", "TID", "Nama", "Status", "Umur", "CPU");
        kprintf_c(C_GRAY, "      lama di status: NEW=baru RDY=ready RUN=running BLK=waiting(sync) SLP=waiting(sleep)\n");
    }
    for (int i = 0; i < total; i++) {
        if (thread_history_get(i, &hs_buf)) continue;
        if (hs_buf.done) ended++; else alive++;
        if (a && !full && (by_tid ? hs_buf.tid != q : !str_contains_ci(hs_buf.name, a))) continue;
        if (a) { if (shown) kprintf("\n"); hs_detail(&hs_buf); } else hs_summary(&hs_buf);
        shown++;
    }
    if (a && !full && !shown) { kprintf_c(C_YELLOW, "Tidak ada riwayat thread yang cocok dengan '%s'\n", a); return; }
    kprintf_c(C_GRAY, "  %u thread tercatat (%d hidup, %d selesai). ", (uint32_t)(alive + ended), alive, ended);
    if (!a) kprintf_c(C_GRAY, "Rincian: ps history <tid|nama> | full | clear\n");
    else    kprintf("\n");
}

static void cmd_ps(int argc, char **argv) {
    uint32_t ms;
    if (argc >= 2 && !strcmp(argv[1], "history")) { ps_history(argc, argv); return; }
    if (argc >= 2 && !strcmp(argv[1], "once")) {
        thread_dump();
        th_end_t e[5];
        int ne = thread_history_recent_ended(e, 5);
        if (ne) {
            kprintf_c(C_GRAY, "  Thread yang sudah selesai (terbaru):\n");
            for (int i = 0; i < ne; i++)
                kprintf_c(C_GRAY, "  %-4u %-14s TERMINATED     umur %ums, CPU %ums\n", e[i].tid, e[i].name, e[i].life, e[i].cpu_ms);
            kprintf_c(C_GRAY, "  Riwayat lengkap tiap status & lamanya: ps history\n");
        }
        return;
    }
    if (argc >= 2 && !strcmp(argv[1], "off")) {
        if (!ps_on) { kprintf("Window ps sudah tertutup\n"); return; }
        ps_stop(); kprintf("Window ps ditutup\n"); return;
    }
    if (argc >= 2 && !strcmp(argv[1], "sort")) {
        int k = -1;
        for (int i = 0; i < PS_SORT_N; i++) if (argc == 3 && !strcmp(argv[2], ps_sortname(i))) k = i;
        if (k < 0) { usage("ps sort <cpu|tid|name|state>"); return; }
        ps_sort = k; kprintf("Urutan ps: %s\n", ps_sortname(k)); return;
    }
    if (argc >= 2 && strcmp(argv[1], "on")) {
        if (parse_uint(argv[1], &ms) || ms < 100 || ms > 5000) { usage("ps [on|off|once|history|sort <k>|<refresh_ms 100-5000>]"); return; }
        ps_refresh = ms;
    }
    if (ps_start()) { kprintf_c(C_RED, "Gagal membuka window ps: thread atau memori habis\n"); return; }
    kprintf("Window ps aktif di sisi kanan layar (refresh %u ms). Tutup: ps off\n", ps_refresh);
}

/* ------------------------------------------------------------ help */
static void cmd_help(void) {
    kprintf_c(C_CYAN, "Daftar perintah WarehouseOS\n");
    kprintf("  help\n");
    kprintf("  clear\n");
    kprintf("  about\n");
    kprintf("  item add <nama> <kategori> <stok> [min]\n");
    kprintf("  item list\n");
    kprintf("  item find <kata>\n");
    kprintf("  item edit <id> <name|category|min> <nilai>\n");
    kprintf("  item delete <id>\n");
    kprintf("  stock view [id]\n");
    kprintf("  stock in <id> <jumlah> [catatan]\n");
    kprintf("  stock out <id> <jumlah> [catatan]\n");
    kprintf("  stock adjust <id> <stok_baru> [catatan]\n");
    kprintf("  stock low [ambang]\n");
    kprintf("  history [n]\n");
    kprintf("  stress_stock [thread] [op]\n");
    kprintf("  ps [on|off|once|sort <k>|<ms>]\n");
    kprintf("  ps history [tid|nama|full|clear]\n");
    kprintf("  demo_thread_wos \n");
    kprintf("  demo_deadlock_wos\n");
    kprintf("  memtest\n");
    kprintf("  file list|create|read|write|append|delete|chmod ...\n");
    kprintf("  login <user> <sandi>\n");
    kprintf("  logout\n");
    kprintf("  whoami\n");
    kprintf("  demo_access\n");
    kprintf("  reboot\n");
}

/* ------------------------------------------------------------ about */
static void cmd_about(void) {
    heap_stats_t h; fs_info_t fi;
    heap_get_stats(&h); fs_info(&fi);
    kprintf_c(C_CYAN, "WarehouseOS v%s", WOS_VERSION);
    kprintf(" - Mini OS manajemen inventaris berbasis CLI\n");
    kprintf("  Arsitektur  : x86 32-bit protected mode, bootloader GRUB (Multiboot)\n");
    kprintf("  Shell       : WSH (WarehouseOS Shell), pengguna aktif: %s (%s)\n", auth_name(), auth_role_name(auth_role()));
    kprintf("  Uptime      : "); print_uptime(); kprintf("\n");
    kprintf_c(C_BRIGHT, "Memori\n");
    kprintf("  RAM terdeteksi : %u KB\n", mem_total_kb());
    kprintf("  Frame fisik    : %u total, %u bebas (4 KB/frame)\n", pmm_total_frames(), pmm_free_frames());
    kprintf("  Heap kernel    : %u KB total, %u byte terpakai, %u byte bebas, puncak %u byte\n",
            h.heap_size / 1024, h.used_bytes, h.free_bytes, h.peak_used);
    kprintf("  Alokasi        : %u alloc, %u free, %u blok aktif, %u blok bebas\n",
            h.alloc_count, h.free_count, h.live_blocks, h.free_blocks);
    kprintf_c(C_BRIGHT, "Scheduler\n");
    kprintf("  Kebijakan      : Preemptive Round Robin, time quantum %d ms (PIT %d Hz)\n", QUANTUM_MS, PIT_HZ);
    kprintf("  Context switch : %u kali, deadlock terdeteksi: %u\n", sched_ctx_switches(), g_deadlocks_detected);
    thread_dump();
    kprintf_c(C_BRIGHT, "Penyimpanan\n");
    kprintf("  Disk           : %s, %u sektor (%u KB), terpakai %u sektor\n",
            fi.persistent ? "ATA persisten" : "RAM disk (TIDAK persisten)",
            fi.total_sectors, fi.total_sectors / 2, fi.used_sectors);
    kprintf("  Isi            : %u file, %u direktori\n", fi.files, fi.dirs);
}

/* ------------------------------------------------------------ item */
static void print_item_header(void) {
    kprintf_c(C_BRIGHT, " %-4s %-24s %-15s %8s %6s\n", "ID", "Nama", "Kategori", "Stok", "Min");
}
static void print_item_row(const item_t *it) {
    kprintf(" %-4u %-24s %-15s %8d %6d\n", it->id, it->name, it->category, it->qty, it->min_stock);
}

static void cmd_item(int argc, char **argv) {
    ctx_t *cx = cur_ctx();
    if (argc < 2) { usage("item <add|list|find|edit|delete> ..."); return; }
    const char *sub = argv[1];

    if (!strcmp(sub, "add")) {
        int32_t qty, min = 5;
        if (!auth_require(A_ITEM_WRITE)) return;
        if (argc < 5 || argc > 6) { usage("item add <nama> <kategori> <stok> [min]"); return; }
        if (parse_int(argv[4], &qty) || qty < 0) { kprintf_c(C_RED, "Stok harus bilangan >= 0\n"); return; }
        if (argc == 6 && (parse_int(argv[5], &min) || min < 0)) { kprintf_c(C_RED, "Min harus bilangan >= 0\n"); return; }
        uint32_t id = 0;
        int r = inv_add(argv[2], argv[3], qty, min, &id);
        if (r) fail(r);
        else kprintf_c(C_GREEN, "Barang ditambahkan: ID %u, %s (%s), stok %d, minimum %d\n", id, argv[2], argv[3], qty, min);
    } else if (!strcmp(sub, "list")) {
        int n = inv_snapshot(cx->snap, MAX_ITEMS);
        if (!n) { kprintf("Belum ada barang. Tambahkan dengan: item add\n"); return; }
        print_item_header();
        for (int i = 0; i < n; i++) print_item_row(&cx->snap[i]);
        kprintf("Total: %d jenis barang\n", n);
    } else if (!strcmp(sub, "find")) {
        if (argc != 3) { usage("item find <kata>"); return; }
        int n = inv_snapshot(cx->snap, MAX_ITEMS), found = 0;
        uint32_t want = 0; int by_id = !parse_uint(argv[2], &want);
        for (int i = 0; i < n; i++) {
            if ((by_id && cx->snap[i].id == want) || str_contains_ci(cx->snap[i].name, argv[2]) ||
                str_contains_ci(cx->snap[i].category, argv[2])) {
                if (!found) print_item_header();
                print_item_row(&cx->snap[i]); found++;
            }
        }
        if (!found) kprintf("Tidak ada barang yang cocok dengan \"%s\"\n", argv[2]);
        else kprintf("%d barang ditemukan\n", found);
    } else if (!strcmp(sub, "edit")) {
        uint32_t id;
        if (!auth_require(A_ITEM_WRITE)) return;
        if (argc != 5) { usage("item edit <id> <name|category|min> <nilai>"); return; }
        if (get_id(argv[2], &id)) return;
        int r = inv_edit(id, argv[3], argv[4]);
        if (r) fail(r); else kprintf_c(C_GREEN, "Barang #%u diperbarui (%s = %s)\n", id, argv[3], argv[4]);
    } else if (!strcmp(sub, "delete")) {
        uint32_t id;
        if (!auth_require(A_ITEM_DELETE)) return;
        if (argc != 3) { usage("item delete <id>"); return; }
        if (get_id(argv[2], &id)) return;
        int r = inv_delete(id);
        if (r) fail(r); else kprintf_c(C_GREEN, "Barang #%u dihapus\n", id);
    } else usage("item <add|list|find|edit|delete> ...");
}

/* ------------------------------------------------------------ stock */
static void show_tx_row(const tx_t *t) {
    kprintf(" %-5u %5u.%03us %-7s #%-3u %-20s %+d -> %d  %s\n", t->txid, t->time_ms / 1000, t->time_ms % 1000,
            tx_type_name(t->type), t->item_id, t->name, t->delta, t->qty_after, t->note);
}

static void cmd_stock(int argc, char **argv) {
    ctx_t *cx = cur_ctx();
    if (argc < 2) { usage("stock <view|in|out|adjust|low> ..."); return; }
    const char *sub = argv[1];

    if (!strcmp(sub, "view")) {
        if (argc == 3) {
            uint32_t id; item_t it;
            if (get_id(argv[2], &id)) return;
            int r = inv_get(id, &it);
            if (r) { fail(r); return; }
            uint8_t col; const char *st = status_of(&it, &col);
            kprintf("Barang #%u: %s (%s)\n  Stok: %d   Minimum: %d   Status: ", it.id, it.name, it.category, it.qty, it.min_stock);
            kprintf_c(col, "%s\n", st);
            int n = inv_history(cx->hist, 5, id);
            if (n) { kprintf("  Transaksi terakhir:\n"); for (int i = 0; i < n; i++) show_tx_row(&cx->hist[i]); }
            return;
        }
        int n = inv_snapshot(cx->snap, MAX_ITEMS);
        if (!n) { kprintf("Belum ada barang.\n"); return; }
        kprintf_c(C_BRIGHT, " %-4s %-24s %8s %6s  %s\n", "ID", "Nama", "Stok", "Min", "Status");
        uint32_t total = 0;
        for (int i = 0; i < n; i++) {
            uint8_t col; const char *st = status_of(&cx->snap[i], &col);
            kprintf(" %-4u %-24s %8d %6d  ", cx->snap[i].id, cx->snap[i].name, cx->snap[i].qty, cx->snap[i].min_stock);
            kprintf_c(col, "%s\n", st);
            total += (uint32_t)cx->snap[i].qty;
        }
        kprintf("Total %d jenis barang, %u unit\n", n, total);
    } else if (!strcmp(sub, "in") || !strcmp(sub, "out") || !strcmp(sub, "adjust")) {
        int mode = !strcmp(sub, "in") ? STOCK_IN : !strcmp(sub, "out") ? STOCK_OUT : STOCK_ADJUST;
        uint32_t id; int32_t amt, nq = 0;
        if (!auth_require(mode == STOCK_ADJUST ? A_STOCK_ADJUST : A_STOCK_MOVE)) return;
        if (argc < 4 || argc > 5) {
            usage(mode == STOCK_IN ? "stock in <id> <jumlah> [catatan]" :
                  mode == STOCK_OUT ? "stock out <id> <jumlah> [catatan]" : "stock adjust <id> <stok_baru> [catatan]");
            return;
        }
        if (get_id(argv[2], &id)) return;
        if (parse_int(argv[3], &amt) || amt < 0) { kprintf_c(C_RED, "Jumlah harus bilangan >= 0\n"); return; }
        int r = inv_stock(id, mode, amt, argc == 5 ? argv[4] : "", &nq);
        if (r) { fail(r); return; }
        item_t it; inv_get(id, &it);
        kprintf_c(C_GREEN, "%s berhasil: %s sekarang %d unit\n",
                  mode == STOCK_IN ? "Barang masuk" : mode == STOCK_OUT ? "Barang keluar" : "Penyesuaian", it.name, nq);
        if (nq <= it.min_stock)
            kprintf_c(C_YELLOW, "  (!) stok mencapai/di bawah batas minimum %d - Auto-Auditor akan memberi peringatan\n", it.min_stock);
    } else if (!strcmp(sub, "low")) {
        int32_t thr = -1;
        if (argc == 3 && (parse_int(argv[2], &thr) || thr < 0)) { usage("stock low [ambang]"); return; }
        int n = inv_snapshot(cx->snap, MAX_ITEMS), found = 0;
        for (int i = 0; i < n; i++) {
            int limit = thr >= 0 ? thr : cx->snap[i].min_stock;
            if (cx->snap[i].qty <= limit) {
                if (!found) kprintf_c(C_BRIGHT, " %-4s %-24s %8s %6s\n", "ID", "Nama", "Stok", "Min");
                kprintf_c(cx->snap[i].qty == 0 ? C_RED : C_YELLOW, " %-4u %-24s %8d %6d\n",
                          cx->snap[i].id, cx->snap[i].name, cx->snap[i].qty, cx->snap[i].min_stock);
                found++;
            }
        }
        if (!found) kprintf_c(C_GREEN, "Semua stok di atas batas minimum.\n");
        else kprintf("%d barang perlu restok%s\n", found, thr >= 0 ? " (ambang manual)" : "");
    } else usage("stock <view|in|out|adjust|low> ...");
}

/* ---------------------------------------------------------- history */
static void cmd_history(int argc, char **argv) {
    ctx_t *cx = cur_ctx();
    uint32_t n = 10;
    if (argc > 2 || (argc == 2 && (parse_uint(argv[1], &n) || !n))) { usage("history [n]"); return; }
    if (n > 50) n = 50;
    int got = inv_history(cx->hist, (int)n, 0);
    if (!got) { kprintf("Riwayat transaksi kosong.\n"); return; }
    kprintf_c(C_BRIGHT, " %-5s %-9s %-7s %-4s %-20s %s\n", "TX", "Waktu", "Tipe", "ID", "Barang", "Perubahan");
    for (int i = 0; i < got; i++) show_tx_row(&cx->hist[i]);
    inv_stats_t s; inv_stats(&s);
    kprintf("Menampilkan %d dari %u transaksi tersimpan\n", got, s.history_records);
}

/* ------------------------------------------------------- file (VFS) */
static int fname_ok(const char *n) {
    size_t l = strlen(n);
    if (!l || l > 24) return 0;
    for (; *n; n++)
        if (!((*n >= 'a' && *n <= 'z') || (*n >= 'A' && *n <= 'Z') || (*n >= '0' && *n <= '9') || *n == '.' || *n == '_' || *n == '-')) return 0;
    return 1;
}

static void mode_str(int m, char *out) {
    out[0] = (m & FM_OR) ? 'r' : '-'; out[1] = (m & FM_OW) ? 'w' : '-';
    out[2] = (m & FM_GR) ? 'r' : '-'; out[3] = (m & FM_GW) ? 'w' : '-'; out[4] = 0;
}

static int file_denied(const char *what, const char *name) {
    kprintf_c(C_RED, "AKSES DITOLAK: %s '%s' (izin berkas: pemilik/lainnya). Anda: %s sebagai %s\n",
              what, name, auth_name(), auth_role_name(auth_role()));
    return 0;
}

static void cmd_file(int argc, char **argv) {
    ctx_t *cx = cur_ctx();
    if (argc < 2) { usage("file <list|create|read|write|append|delete|chmod> ..."); return; }
    const char *sub = argv[1];
    char path[64];

    if (!strcmp(sub, "list")) {
        int n = fs_listdir("/home", cx->ls, FS_LIST_MAX);
        kprintf_c(C_BRIGHT, " %-26s %8s  %-6s %s\n", "Nama", "Ukuran", "Pemilik", "Izin(pemilik+lain)");
        for (int i = 0; i < n; i++) {
            char m[5]; mode_str(cx->ls[i].mode, m);
            kprintf(" %-26s %8u  %-7s %s\n", cx->ls[i].name, cx->ls[i].size, auth_name_of_uid(cx->ls[i].owner), m);
        }
        kprintf("%d berkas di /home\n", n < 0 ? 0 : n);
        return;
    }
    if (argc < 3 || !fname_ok(argv[2])) { usage("file <create|read|write|append|delete|chmod> <nama> ... (nama: huruf/angka/._-, maks 24)"); return; }
    ksnprintf(path, sizeof path, "/home/%s", argv[2]);
    int ino = fs_lookup(path);

    if (!strcmp(sub, "create")) {
        if (!auth_require(A_FILE_CREATE)) return;
        if (ino >= 0) { kprintf_c(C_RED, "Gagal: berkas sudah ada\n"); return; }
        if (fs_create_as(path, 1024, auth_uid(), FM_OR | FM_OW | FM_GR) < 0) { kprintf_c(C_RED, "Gagal: tidak bisa membuat berkas (disk/inode penuh)\n"); return; }
        kprintf_c(C_GREEN, "Berkas %s dibuat (milik %s, kapasitas 1024 byte, orang lain boleh baca)\n", argv[2], auth_name());
    } else if (!strcmp(sub, "read")) {
        if (ino < 0) { kprintf_c(C_RED, "Gagal: berkas tidak ditemukan\n"); return; }
        if (!fs_access(ino, auth_uid(), auth_is_admin(), 1)) { file_denied("membaca", argv[2]); return; }
        char buf[1025]; int n = fs_read(ino, 0, buf, 1024);
        if (n < 0) n = 0;
        buf[n] = 0;
        kprintf("%s\n", n ? buf : "(berkas kosong)");
    } else if (!strcmp(sub, "write") || !strcmp(sub, "append")) {
        int app = !strcmp(sub, "append");
        if (argc != 4) { usage(app ? "file append <nama> \"teks\"" : "file write <nama> \"teks\""); return; }
        if (!auth_require(A_FILE_CREATE)) return;
        if (ino < 0) { kprintf_c(C_RED, "Gagal: berkas tidak ditemukan (buat dulu: file create)\n"); return; }
        if (!fs_access(ino, auth_uid(), auth_is_admin(), 2)) { file_denied("menulis", argv[2]); return; }
        uint32_t len = (uint32_t)strlen(argv[3]), off = app ? fs_size(ino) : 0;
        if (off + len > 1024) { kprintf_c(C_RED, "Gagal: melebihi kapasitas berkas (1024 byte)\n"); return; }
        if (fs_write(ino, off, argv[3], len) < 0) { kprintf_c(C_RED, "Gagal: kesalahan I/O\n"); return; }
        fs_truncate(ino, off + len);
        kprintf_c(C_GREEN, "%s %u byte -> %s (ukuran sekarang %u byte)\n", app ? "Ditambahkan" : "Ditulis", len, argv[2], off + len);
    } else if (!strcmp(sub, "delete")) {
        if (!auth_require(A_FILE_CREATE)) return;
        if (ino < 0) { kprintf_c(C_RED, "Gagal: berkas tidak ditemukan\n"); return; }
        if (!fs_access(ino, auth_uid(), auth_is_admin(), 2)) { file_denied("menghapus", argv[2]); return; }
        fs_delete(path);
        kprintf_c(C_GREEN, "Berkas %s dihapus\n", argv[2]);
    } else if (!strcmp(sub, "chmod")) {
        if (argc != 4) { usage("file chmod <nama> <private|public-read|public-rw>"); return; }
        if (!auth_require(A_FILE_CREATE)) return;
        if (ino < 0) { kprintf_c(C_RED, "Gagal: berkas tidak ditemukan\n"); return; }
        fs_stat_t st; fs_stat(ino, &st);
        if (!auth_is_admin() && st.owner != auth_uid()) { file_denied("mengubah izin", argv[2]); return; }
        int m = !strcmp(argv[3], "private") ? (FM_OR | FM_OW) :
                !strcmp(argv[3], "public-read") ? (FM_OR | FM_OW | FM_GR) :
                !strcmp(argv[3], "public-rw") ? (FM_OR | FM_OW | FM_GR | FM_GW) : -1;
        if (m < 0) { usage("file chmod <nama> <private|public-read|public-rw>"); return; }
        fs_chmod(ino, m);
        kprintf_c(C_GREEN, "Izin %s diubah menjadi %s\n", argv[2], argv[3]);
    } else usage("file <list|create|read|write|append|delete|chmod> ...");
}

static void cmd_login(int argc, char **argv) {
    if (argc != 3) { usage("login <user> <sandi>   (akun: admin/admin123, staff/staff123, guest/guest)"); return; }
    if (auth_login(argv[1], argv[2])) { kprintf_c(C_RED, "Login gagal: user atau sandi salah\n"); return; }
    kprintf_c(C_GREEN, "Login berhasil: %s (peran %s)\n", auth_name(), auth_role_name(auth_role()));
}

static void cmd_whoami(void) {
    uint32_t a, d; auth_stats(&a, &d);
    kprintf("Pengguna: %s   UID: %d   Peran: %s   Pemeriksaan hak akses: %u diizinkan, %u ditolak\n",
            auth_name(), auth_uid(), auth_role_name(auth_role()), a, d);
}

/* ------------------------------------------- job latar belakang (&) */
static void execute(char *cmdline);

/* lepaskan slot job yang thread-nya sudah selesai */
static void jobs_reclaim(void) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (jobs[i].used && !thread_alive(jobs[i].tid)) jobs[i].used = 0;
}

static int jobs_active(void) {
    int n = 0;
    jobs_reclaim();
    for (int i = 0; i < MAX_JOBS; i++) if (jobs[i].used) n++;
    return n;
}

/* tunggu semua job selesai. Setelahnya stack job dibebaskan (thread_reap) agar
 * perintah uji yang mengukur heap tidak terganggu sisa thread yang selesai. */
static void wait_jobs(int announce) {
    int n = jobs_active();
    if (!n) return;
    if (announce) kprintf_c(C_GRAY, "Menunggu %d job latar belakang selesai...\n", n);
    while (jobs_active()) thread_sleep(5);
    thread_reap();
}

/* cetak output job (hasil tangkapan console) sebagai satu blok utuh.
 * Bila pengguna sedang di prompt, baris yang diketik dihapus lalu digambar ulang. */
static void emit_block(const char *head, const uint16_t *buf, uint32_t n, int trunc) {
    uint32_t f = irq_save();
    int pr = at_prompt;
    if (pr) prompt_erase();
    kprintf_c(C_CYAN, "%s\n", head);
    for (uint32_t a = 0; a < n; ) {                    /* potong per run warna sama */
        char run[120]; uint32_t rn = 0, b = a;
        uint8_t col = (uint8_t)(buf[a] >> 8);
        while (b < n && (uint8_t)(buf[b] >> 8) == col && rn < sizeof run - 1) run[rn++] = (char)buf[b++];
        run[rn] = 0;
        kprintf_c(col, "%s", run);
        a = b;
    }
    if (n && (char)buf[n - 1] != '\n') kputs("\n");
    if (trunc) kprintf_c(C_YELLOW, "  ... (output dipotong: terlalu panjang untuk job latar belakang)\n");
    if (pr) prompt_redraw();
    irq_restore(f);
}

static void job_main(void *arg) {
    job_t *j = arg;
    int cap = console_capture_begin() == 0;            /* gagal -> output langsung ke layar */
    execute(j->cmd);
    fs_sync();
    char head[LINE_MAX_ + 24];
    ksnprintf(head, sizeof head, "[%u] selesai: %s", j->num, j->label);
    uint32_t n = 0; int trunc = 0;
    uint16_t *buf = cap ? console_capture_take(&n, &trunc) : 0;
    if (buf) emit_block(head, buf, n, trunc);
    else     shell_notify(head, C_CYAN);
    kfree(buf);
}

static void spawn_job(const char *cmd) {
    jobs_reclaim();
    uint32_t f = irq_save();                           /* slot + tid harus terpasang sebelum thread jalan */
    job_t *j = 0;
    for (int i = 0; i < MAX_JOBS; i++) if (!jobs[i].used) { j = &jobs[i]; break; }
    if (!j) {
        irq_restore(f);
        kprintf_c(C_RED, "Gagal: sudah ada %d job latar belakang (maks). Tunggu salah satu selesai.\n", MAX_JOBS);
        return;
    }
    kstrlcpy(j->cmd, cmd, sizeof j->cmd);
    kstrlcpy(j->label, cmd, sizeof j->label);
    j->num = ++job_seq;
    char name[16]; ksnprintf(name, sizeof name, "job-%u", j->num);
    uint32_t tid = thread_create(name, job_main, j);
    if (!tid) {
        irq_restore(f);
        kprintf_c(C_RED, "Gagal membuat job: thread atau memori habis\n");
        return;
    }
    j->tid = tid; j->used = 1;
    irq_restore(f);
    kprintf_c(C_GRAY, "[%u] dimulai di latar belakang (TID %u): %s\n", j->num, thread_display_tid(tid), j->label);
}

/* ------------------------------------------------------ dispatcher */
static int tokenize(char *s, char **argv, int max) {
    int argc = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s || argc >= max) break;
        if (*s == '"') { s++; argv[argc++] = s; while (*s && *s != '"') s++; }
        else           { argv[argc++] = s; while (*s && *s != ' ') s++; }
        if (*s) *s++ = 0;
    }
    return argc;
}

static void execute(char *cmdline) {
    char *argv[MAX_ARGS];
    int argc = tokenize(cmdline, argv, MAX_ARGS);
    if (!argc) return;
    const char *c = argv[0];

    uint32_t wall0 = g_ticks, cpu0, q0;
    { uint32_t f = irq_save();
      cpu0 = thread_current()->run_ticks;
      q0   = thread_current()->quantum_expired;
      irq_restore(f); }

    if      (!strcmp(c, "help"))          cmd_help();
    else if (!strcmp(c, "clear"))         { console_clear(); print_logo(); }
    else if (!strcmp(c, "about"))         cmd_about();
    else if (!strcmp(c, "item"))          cmd_item(argc, argv);
    else if (!strcmp(c, "stock"))         cmd_stock(argc, argv);
    else if (!strcmp(c, "history"))       cmd_history(argc, argv);
    else if (!strcmp(c, "stress_stock"))  { if (auth_require(A_STRESS)) cmd_stress_stock(argc, argv); }
    else if (!strcmp(c, "ps"))            cmd_ps(argc, argv);
    else if (!strcmp(c, "quantum"))      cmd_quantum(argc, argv);
    else if (!strcmp(c, "demo_thread_wos"))   { if (auth_require(A_STRESS)) cmd_demo_thread_wos(); }
    else if (!strcmp(c, "demo_deadlock_wos")) { if (auth_require(A_STRESS)) cmd_demo_deadlock_wos(); }
    else if (!strcmp(c, "memtest"))       cmd_memtest();
    else if (!strcmp(c, "file"))          cmd_file(argc, argv);
    else if (!strcmp(c, "login"))         cmd_login(argc, argv);
    else if (!strcmp(c, "logout"))        { auth_logout(); kprintf("Logout. Sekarang: guest (hanya baca)\n"); }
    else if (!strcmp(c, "reboot"))        { kprintf("Menyimpan data dan memulai ulang...\n"); fs_sync(); thread_sleep(300); cpu_reboot(); }
    else if (!strcmp(c, "whoami"))        cmd_whoami();
    else if (!strcmp(c, "demo_access"))   cmd_demo_access();
    else kprintf_c(C_RED, "Perintah tidak dikenal: %s (ketik 'help')\n", c);

    if (strcmp(c, "clear") && strcmp(c, "reboot")) {
        uint32_t wall = g_ticks - wall0, cpu, q;
        { uint32_t f = irq_save();
          cpu = thread_current()->run_ticks - cpu0;
          q   = thread_current()->quantum_expired - q0;
          irq_restore(f); }
        kprintf_c(C_GRAY, "  [quantum] CPU %u ms (~%u slice @%d ms) | wall %u ms | preempt-quantum %u kali\n",
                  cpu, cpu / QUANTUM_MS, QUANTUM_MS, wall, q);
    }
}

/* ------------------------------------------- beberapa perintah per baris */
#define MAX_SEGS 8
#define F_FG     1      /* hanya di foreground (mengubah state shell/sistem)          */
#define F_QUIET  2      /* tunggu semua job selesai dulu (mengukur/mengubah state global) */

typedef struct { char *cmd; int bg; } seg_t;

/* Pecah baris pada ';' dan '&' di luar tanda kutip (aturan kutip sama dengan
 * tokenize()). Mengembalikan jumlah segmen, atau -1 bila sintaks salah;
 * dalam kasus -1 tidak ada perintah yang dijalankan. */
static int split_line(char *s, seg_t *seg, int max) {
    int n = 0, in_q = 0, tok = 1;
    char *start = s;
    for (char *p = s;; p++) {
        char c = *p, term = 0;
        if (c && in_q)            { if (c == '"') { in_q = 0; tok = 1; } continue; }
        if (c == '"' && tok)      { in_q = 1; tok = 0; continue; }
        if (c == ' ')             { tok = 1; continue; }
        if (c == ';' || c == '&') term = c;
        else if (c)               { tok = 0; continue; }

        if (term == '&' && p[1] == '&') { kprintf_c(C_RED, "Sintaks: '&&' tidak didukung. Pakai ';' (berurutan) atau '&' (bersamaan)\n"); return -1; }
        *p = 0;
        while (*start == ' ') start++;
        char *e = start + strlen(start);
        while (e > start && e[-1] == ' ') *--e = 0;
        if (*start) {
            if (n >= max) { kprintf_c(C_RED, "Terlalu banyak perintah dalam satu baris (maks %d)\n", max); return -1; }
            seg[n].cmd = start; seg[n].bg = (term == '&'); n++;
        } else if (term == '&') {
            kprintf_c(C_RED, "Sintaks: tidak ada perintah sebelum '&'\n");
            return -1;
        }
        if (!c) break;
        start = p + 1; tok = 1;
    }
    return n;
}

static int cmd_flags(const char *cmd, char *word, size_t wn) {
    static const struct { const char *name; int flags; } t[] = {
        { "clear", F_FG },
        { "login", F_FG | F_QUIET }, { "logout", F_FG | F_QUIET }, { "reboot", F_FG | F_QUIET },
        { "demo_thread_wos", F_FG | F_QUIET }, { "demo_deadlock_wos", F_FG | F_QUIET },
        { "memtest", F_FG | F_QUIET }, { "stress_stock", F_FG | F_QUIET }, { "demo_access", F_FG | F_QUIET },
    };
    size_t n = 0;
    while (*cmd == ' ') cmd++;
    while (*cmd && *cmd != ' ' && n < wn - 1) word[n++] = *cmd++;
    word[n] = 0;
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        if (!strcmp(word, t[i].name)) return t[i].flags;
    return 0;
}

static void run_line(char *s) {
    seg_t seg[MAX_SEGS];
    int n = split_line(s, seg, MAX_SEGS);
    for (int i = 0; i < n; i++) {
        char word[20];
        int fl = cmd_flags(seg[i].cmd, word, sizeof word);
        if (seg[i].bg) {
            if (fl & F_FG) {
                kprintf_c(C_RED, "'%s' tidak dapat dijalankan di latar belakang (&). Jalankan di depan atau pisahkan dengan ';'\n", word);
                continue;
            }
            spawn_job(seg[i].cmd);
        } else {
            if (fl & F_QUIET) wait_jobs(1);            /* perintah uji/ubah-identitas: tunggu job lain dulu */
            execute(seg[i].cmd);
        }
    }
}

void shell_run(void) {
    for (;;) {
        uint32_t f = irq_save();
        line_len = 0; line[0] = 0;
        { char pr[40]; build_prompt(pr, sizeof pr); kprintf_c(C_GREEN, "%s", pr); }
        at_prompt = 1;
        irq_restore(f);

        for (;;) {
            int c = kb_getchar();
            if (c == '\n') {
                f = irq_save(); at_prompt = 0; kputs("\n"); irq_restore(f);
                break;
            }
            f = irq_save();
            if (c == '\b') { if (line_len > 0) { line_len--; kputs("\b"); } }
            else if (c >= 32 && c < 127 && line_len < LINE_MAX_ - 1) {
                line[line_len++] = (char)c;
                char s[2] = { (char)c, 0 };
                kputs(s);
            }
            irq_restore(f);
        }
        line[line_len] = 0;
        run_line(line);
        fs_sync();
    }
}
