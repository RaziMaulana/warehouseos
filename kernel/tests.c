/* WarehouseOS - pengujian: scheduler, sinkronisasi/deadlock, stress test stok */
#include "kernel.h"

static void verdict(int ok, const char *what) {
    kprintf("  [");
    if (ok) kprintf_c(C_GREEN, " OK "); else kprintf_c(C_RED, "FAIL");
    kprintf("] %s\n", what);
}

/* ====================================================== scheduler test */
#define NW 3
static volatile int sw_stop;
static volatile uint32_t sw_count[NW], sw_ticks[NW];

static void spin_worker(void *arg) {
    uint32_t idx = (uint32_t)arg;
    while (!sw_stop) sw_count[idx]++;
    sw_ticks[idx] = thread_current()->run_ticks;
}

int sched_selftest(void) {
    static const char *names[NW] = { "worker-A", "worker-B", "worker-C" };
    uint32_t ids[NW];
    sw_stop = 0;
    for (int i = 0; i < NW; i++) { sw_count[i] = sw_ticks[i] = 0; }

    uint32_t sw0 = sched_ctx_switches(), t0 = g_ticks;
    for (int i = 0; i < NW; i++) ids[i] = thread_create(names[i], spin_worker, (void *)(uint32_t)i);
    thread_sleep(300);
    sw_stop = 1;
    for (int i = 0; i < NW; i++) thread_join(ids[i]);
    uint32_t switches = sched_ctx_switches() - sw0, elapsed = g_ticks - t0;

    int ok = 1;
    for (int i = 0; i < NW; i++) if (!sw_count[i] || sw_ticks[i] < 20) ok = 0;
    uint32_t avg10 = switches ? elapsed * 10 / switches : 0;      /* rata-rata ms x10 */
    kprintf("      ");
    for (int i = 0; i < NW; i++) kprintf("%s: %u ms CPU   ", names[i], sw_ticks[i]);
    kprintf("\n      %u context switch dalam %u ms (rata-rata %u.%u ms/slice, target %d ms)\n",
            switches, elapsed, avg10 / 10, avg10 % 10, QUANTUM_MS);
    if (switches < elapsed / QUANTUM_MS / 2 || avg10 > QUANTUM_MS * 10) ok = 0;   /* rata-rata slice tidak boleh melebihi quantum */
    return ok;
}

/* ===== helper demo thread (dipakai demo_thread_wos): SEMUA transisi ditampilkan, tanpa ringkasan ===== */
static int print_lifecycle(const char *title, uint32_t dtid, uint32_t id) {
    uint32_t seen = 0, total = 0, preempt = 0, t0 = 0;
    int cnt = sched_trace_count();
    kprintf_c(C_BRIGHT, "  Thread %s, TID %u\n", title, dtid);
    for (int i = 0; i < cnt; i++) {
        const trace_ent_t *e = sched_trace_get(i);
        if (e->tid != id) continue;
        if (!total) t0 = e->tick;
        total++;
        seen |= 1u << e->to;
        if (e->from == T_RUNNING && e->to == T_READY) preempt++;
        kprintf("    #%-3u +%3ums  %-15s -> %s\n", total, e->tick - t0, tstate_name((tstate_t)e->from), tstate_name((tstate_t)e->to));
    }
    kprintf("    total %u transisi (semua ditampilkan), %u kali di-preempt scheduler\n", total, preempt);
    int ok = (seen & (1u << T_NEW)) && (seen & (1u << T_READY)) && (seen & (1u << T_RUNNING)) &&
             ((seen & (1u << T_BLOCKED)) || (seen & (1u << T_SLEEPING))) && (seen & (1u << T_ZOMBIE));
    verdict(ok, "melewati New -> Ready -> Running -> Waiting -> Terminated");
    return ok;
}

/* giliran CPU Round Robin direkonstruksi dari log transisi; SEMUA giliran dicetak.
 * runs[k]/pre[k] diisi: jumlah giliran & jumlah preempt thread k sejak t_go. */
#define RR_MAX 1024
static uint8_t  rr_w[RR_MAX];
static uint32_t rr_t[RR_MAX], rr_len[RR_MAX];

static int rr_report(const uint32_t *id, const char *const *nm, int n, uint32_t t_go, uint32_t *runs, uint32_t *pre) {
    int ns = 0, cnt = sched_trace_count(), truncated = 0;
    uint32_t start[8] = { 0 };
    for (int k = 0; k < n; k++) runs[k] = pre[k] = 0;
    for (int i = 0; i < cnt; i++) {
        const trace_ent_t *e = sched_trace_get(i);
        for (int k = 0; k < n; k++) {
            if (e->tid != id[k]) continue;
            if (e->to == T_RUNNING) { start[k] = e->tick; if (e->tick >= t_go) runs[k]++; }
            if (e->from == T_RUNNING && e->tick >= t_go) {
                if (e->to == T_READY) pre[k]++;
                if (ns < RR_MAX) { rr_w[ns] = (uint8_t)k; rr_t[ns] = start[k]; rr_len[ns] = e->tick - start[k]; ns++; }
                else truncated = 1;
            }
        }
    }
    kprintf_c(C_BRIGHT, "  Giliran CPU Round Robin (urut waktu, semua %d giliran sejak gerbang dibuka):\n", ns);
    for (int i = 0; i < ns; i++)
        kprintf("    #%-3d +%3ums  %-12s memakai CPU %u ms\n", i + 1, rr_t[i] - t_go, nm[rr_w[i]], rr_len[i]);
    if (truncated) kprintf_c(C_YELLOW, "    (peringatan: buffer giliran penuh, sebagian giliran tidak tercatat)\n");
    return ns;
}

static int join_timeout(uint32_t id, uint32_t ms) {           /* 1 = selesai, 0 = macet */
    for (uint32_t t = 0; t < ms; t += 2) { if (!thread_alive(id)) return 1; thread_sleep(2); }
    return !thread_alive(id);
}

/* ======= demo thread #2: thread menjalankan FUNGSI WAREHOUSE OS ASLI (inv_add/stock/edit/history) ======= */
#define WT_N     4
#define WT_ITEMS 3
#define WT_BURST 12      /* operasi beruntun tanpa tidur: pekerjaan CPU-bound agar quantum habis & di-preempt */
typedef struct {
    uint32_t ok, rejected, errors;
    int32_t  in_sum[WT_ITEMS], out_sum[WT_ITEMS];
    uint32_t extra_id;                                   /* id barang yang dibuat inv_add oleh thread ini */
} wt_t;
static semaphore_t wt_gate;
static wt_t        wt_res[WT_N];
static uint32_t    wt_item[WT_ITEMS];

static void wt_count(wt_t *w, int rc) { if (rc == INV_OK) w->ok++; else if (rc == INV_E_INSUFFICIENT) w->rejected++; else w->errors++; }

/* wh-receiver: barang MASUK (inv_stock IN), bergantian dengan tidur singkat (I/O-bound) */
static void wt_receiver(void *arg) {
    wt_t *w = arg;
    sem_wait(&wt_gate);                                  /* WAITING(sync) sampai gerbang dibuka */
    for (int i = 0; i < WT_BURST; i++) {                 /* fase CPU-bound: stock in beruntun */
        int k = i % 2;
        int rc = inv_stock(wt_item[k], STOCK_IN, 3, "terima-b", 0);
        wt_count(w, rc); if (rc == INV_OK) w->in_sum[k] += 3;
    }
    for (int i = 0; i < 6; i++) {                        /* fase I/O-bound: stock in diselingi tidur */
        int k = i % 2; int32_t amt = 5 + k;
        int rc = inv_stock(wt_item[k], STOCK_IN, amt, "terima", 0);
        wt_count(w, rc); if (rc == INV_OK) w->in_sum[k] += amt;
        thread_sleep(8);                                 /* WAITING(sleep) */
    }
}

/* wh-shipper: barang KELUAR (inv_stock OUT) */
static void wt_shipper(void *arg) {
    wt_t *w = arg;
    sem_wait(&wt_gate);
    for (int i = 0; i < WT_BURST; i++) {                 /* fase CPU-bound: stock out beruntun */
        int k = i % 2;
        int rc = inv_stock(wt_item[k], STOCK_OUT, 2, "kirim-b", 0);
        wt_count(w, rc); if (rc == INV_OK) w->out_sum[k] += 2;
    }
    for (int i = 0; i < 6; i++) {
        int k = i % 2; int32_t amt = 2 + k;
        int rc = inv_stock(wt_item[k], STOCK_OUT, amt, "kirim", 0);
        wt_count(w, rc); if (rc == INV_OK) w->out_sum[k] += amt;
        thread_sleep(8);
    }
}

/* wh-editor: item add + item edit + stock adjust pada barang ketiga */
static void wt_editor(void *arg) {
    wt_t *w = arg;
    sem_wait(&wt_gate);
    uint32_t nid = 0;
    int rc = inv_add("DT-BARU", "demo", 7, 2, &nid);   wt_count(w, rc); if (rc == INV_OK) w->extra_id = nid;
    thread_sleep(10);
    wt_count(w, inv_edit(wt_item[2], "category", "gudang-b"));
    thread_sleep(10);
    wt_count(w, inv_edit(wt_item[2], "min", "8"));
    thread_sleep(10);
    rc = inv_stock(wt_item[2], STOCK_ADJUST, 60, "opname", 0); wt_count(w, rc);
    if (rc == INV_OK) { w->in_sum[2] += 60 - 50; }       /* delta ADJUST dari stok awal 50 */
}

/* wh-reporter: hanya membaca (inv_snapshot, inv_stats, inv_history) */
static void wt_reporter(void *arg) {
    wt_t *w = arg;
    sem_wait(&wt_gate);
    static item_t snap[MAX_ITEMS];                       /* satu pelapor saja -> aman dipakai statis */
    static tx_t   hist[8];
    for (int i = 0; i < 6 + WT_BURST / 2; i++) {         /* separuh pertama beruntun (CPU-bound), sisanya diselingi tidur */
        inv_stats_t st;
        int n = inv_snapshot(snap, MAX_ITEMS);
        inv_stats(&st);
        int h = inv_history(hist, 8, 0);
        if (n > 0 && h >= 0) w->ok++; else w->errors++;
        if (i >= WT_BURST / 2) thread_sleep(20);
    }
}

void cmd_demo_thread_wos(void) {
    static const char *nm[WT_N] = { "wh-receiver", "wh-shipper", "wh-editor", "wh-reporter" };
    static void (*const fn[WT_N])(void *) = { wt_receiver, wt_shipper, wt_editor, wt_reporter };
    kprintf_c(C_CYAN, "=== Demo Thread memakai Fungsi WarehouseOS Asli (item add, stock in/out, edit, adjust, history) ===\n");

    int aud_on = auditor_enabled();
    auditor_set_enabled(0);                              /* hindari peringatan auditor di tengah log */
    thread_sleep(60);

    /* ---- persiapan (thread shell): inv_add asli ---- */
    static const char *iname[WT_ITEMS] = { "DT-KABEL", "DT-MOUSE", "DT-LAKBAN" };
    kprintf_c(C_BRIGHT, "  Persiapan: item add (inv_add) 3 barang uji, stok awal 50, minimum 5\n");
    for (int i = 0; i < WT_ITEMS; i++) {
        int r = inv_add(iname[i], "uji", 50, 5, &wt_item[i]);
        if (r) {
            kprintf_c(C_RED, "  Gagal item add %s: %s. Hapus barang DT-* lebih dulu.\n", iname[i], inv_strerror(r));
            for (int j = 0; j < i; j++) inv_delete(wt_item[j]);
            auditor_set_enabled(aud_on); return;
        }
        kprintf("    item add %-10s -> ID %u\n", iname[i], wt_item[i]);
    }

    thread_reap();
    heap_stats_t h0; heap_get_stats(&h0);
    inv_stats_t s0; inv_stats(&s0);
    sem_init(&wt_gate, 0);
    memset(wt_res, 0, sizeof wt_res);

    uint32_t id[WT_N], dtid[WT_N];
    sched_trace_start();
    for (int k = 0; k < WT_N; k++) { id[k] = thread_create(nm[k], fn[k], &wt_res[k]); dtid[k] = thread_display_tid(id[k]); }
    for (int k = 0; k < WT_N; k++) if (!id[k]) {
        sched_trace_stop(); kprintf_c(C_RED, "Gagal membuat thread (memori/slot habis)\n");
        auditor_set_enabled(aud_on); return;
    }
    kprintf("  4 thread dibuat. Segera: %s = %s, %s = %s, %s = %s, %s = %s\n",
            nm[0], tstate_name(thread_state_of(id[0])), nm[1], tstate_name(thread_state_of(id[1])),
            nm[2], tstate_name(thread_state_of(id[2])), nm[3], tstate_name(thread_state_of(id[3])));
    thread_sleep(60);
    kprintf("  Setelah 60 ms (menunggu gerbang): %s = %s, %s = %s, %s = %s, %s = %s\n",
            nm[0], tstate_name(thread_state_of(id[0])), nm[1], tstate_name(thread_state_of(id[1])),
            nm[2], tstate_name(thread_state_of(id[2])), nm[3], tstate_name(thread_state_of(id[3])));
    uint32_t t_go = g_ticks;
    for (int k = 0; k < WT_N; k++) sem_post(&wt_gate);   /* buka gerbang: keempat thread READY bersamaan */
    int stuck = 0;
    for (int k = 0; k < WT_N; k++) if (!join_timeout(id[k], 10000)) stuck = 1;
    uint32_t t_end = g_ticks;
    sched_trace_stop();
    int overflow = sched_trace_count() >= 2048;
    if (stuck) kprintf_c(C_RED, "  Ada thread yang tidak selesai dalam 10 detik!\n");

    /* ---- semua transisi semua thread ---- */
    int all_ok = 1;
    for (int k = 0; k < WT_N; k++) all_ok &= print_lifecycle(nm[k], dtid[k], id[k]);

    /* ---- giliran CPU ---- */
    uint32_t runs[WT_N], pre[WT_N];
    rr_report(id, nm, WT_N, t_go, runs, pre);
    kprintf("    seluruh thread selesai dalam %u ms (quantum %d ms)\n", t_end - t_go, QUANTUM_MS);

    /* ---- hasil kerja nyata ---- */
    kprintf_c(C_BRIGHT, "  Hasil operasi inventaris yang dijalankan thread:\n");
    uint32_t total_ok = 0, total_err = 0;
    for (int k = 0; k < WT_N; k++) {
        kprintf("    %-12s sukses %2u  ditolak %u  error %u   giliran CPU %u   di-preempt %u\n",
                nm[k], wt_res[k].ok, wt_res[k].rejected, wt_res[k].errors, runs[k], pre[k]);
        total_ok += wt_res[k].ok; total_err += wt_res[k].errors;
    }
    int32_t in_sum[WT_ITEMS] = {0}, out_sum[WT_ITEMS] = {0};
    for (int k = 0; k < WT_N; k++) for (int i = 0; i < WT_ITEMS; i++) { in_sum[i] += wt_res[k].in_sum[i]; out_sum[i] += wt_res[k].out_sum[i]; }
    int consistent = 1;
    for (int i = 0; i < WT_ITEMS; i++) {
        item_t it;
        if (inv_get(wt_item[i], &it)) { consistent = 0; continue; }
        int32_t expect = 50 + in_sum[i] - out_sum[i];
        kprintf("    %-10s (ID %u) stok akhir %d, harapan %d (50 + masuk %d - keluar %d)  kategori=%s min=%d\n",
                iname[i], wt_item[i], it.qty, expect, in_sum[i], out_sum[i], it.category, it.min_stock);
        if (it.qty != expect) consistent = 0;
    }
    item_t extra;
    int has_extra = wt_res[2].extra_id && inv_get(wt_res[2].extra_id, &extra) == INV_OK && extra.qty == 7;
    kprintf("    item add dari wh-editor: DT-BARU ID %u %s\n", wt_res[2].extra_id, has_extra ? "tercatat" : "TIDAK ditemukan");
    inv_stats_t s1; inv_stats(&s1);
    kprintf("    riwayat: %u transaksi baru tercatat (sukses thread = %u)\n", s1.next_tx_id - s0.next_tx_id, total_ok);

    verdict(!stuck && all_ok, "semua thread melewati New -> Ready -> Running -> Waiting -> Terminated");
    verdict(consistent && has_extra && total_err == 0, "stok akhir = stok awal + masuk - keluar (fungsi inventaris asli konsisten)");
    verdict(s1.next_tx_id - s0.next_tx_id == total_ok - wt_res[3].ok, "riwayat: tiap operasi tulis sukses tercatat tepat satu kali");
    verdict(inv_verify_disk() == 0, "data RAM identik dengan data di filesystem");
    verdict(!overflow, "log transisi lengkap (tidak ada yang terpotong)");

    /* ---- bersihkan ---- */
    for (int i = 0; i < WT_ITEMS; i++) inv_delete(wt_item[i]);
    if (wt_res[2].extra_id) inv_delete(wt_res[2].extra_id);
    auditor_set_enabled(aud_on);
    thread_sleep(20); thread_reap();
    heap_stats_t h1; heap_get_stats(&h1);
    verdict(h1.used_bytes == h0.used_bytes && h1.live_blocks == h0.live_blocks, "tidak ada kebocoran memori heap");
    kprintf_c(C_CYAN, "=== Demo selesai ===\n");
}

/* ======= demo deadlock #2: deadlock NYATA antara fungsi inventaris asli dan mutex filesystem asli ======= *
 * Urutan lock resmi WarehouseOS: inv_mutex -> fs_mutex (inv_stock memegang inventaris lalu menulis ke fs).
 * Thread "dw-fsmaint" melanggar urutan itu (memegang fs_mutex lalu memanggil inv_get) sehingga terjadi
 * circular wait sungguhan pada mutex milik kernel, bukan mutex tiruan. */
static volatile int dw_done[2], dw_victim;
static volatile int dw_rc[2];
static uint32_t     dw_item;

static void dw_writer(void *arg) {                       /* inv_stock IN: memegang inv_mutex lalu butuh fs_mutex */
    (void)arg;
    dw_rc[0] = inv_stock(dw_item, STOCK_IN, 10, "dw-writer", 0);
    dw_done[0] = 1;
}

static void dw_fsmaint_bad(void *arg) {                  /* BUG: fs_mutex dulu, lalu inv_get (butuh inv_mutex) */
    (void)arg;
    item_t it;
    mutex_lock(fs_lock_handle());
    thread_sleep(40);
    int rc = inv_get(dw_item, &it);
    if (rc == INV_E_DEADLOCK) {                          /* korban recovery: lepas fs_mutex lalu ulangi tanpa memegang lock lain */
        dw_victim = 1;
        mutex_unlock(fs_lock_handle());
        rc = inv_get(dw_item, &it);
    } else {
        mutex_unlock(fs_lock_handle());
    }
    dw_rc[1] = rc;
    dw_done[1] = 1;
}

static void dw_fsmaint_ok(void *arg) {                   /* BENAR: ikuti urutan inv_mutex -> fs_mutex */
    (void)arg;
    item_t it;
    mutex_lock(inv_lock_handle());
    mutex_lock(fs_lock_handle());
    thread_sleep(40);
    mutex_unlock(fs_lock_handle());
    mutex_unlock(inv_lock_handle());
    dw_rc[1] = inv_get(dw_item, &it);
    dw_done[1] = 1;
}

static void dw_show_waitfor(const uint32_t *ids, int n) {
    thread_t snap[MAX_THREADS];
    int ns = thread_snapshot(snap, MAX_THREADS);
    for (int i = 0; i < ns; i++) {
        int mine = 0;
        for (int k = 0; k < n; k++) if (snap[i].id == ids[k]) mine = 1;
        if (!mine) continue;
        if (snap[i].state == T_BLOCKED && snap[i].waiting_on && snap[i].waiting_on->owner)
            kprintf("      TID %u (%s) %s, menunggu mutex '%s' yang dipegang TID %u (%s)\n",
                    snap[i].tid, snap[i].name, tstate_name(snap[i].state), snap[i].waiting_on->name,
                    snap[i].waiting_on->owner->tid, snap[i].waiting_on->owner->name);
        else
            kprintf("      TID %u (%s) %s\n", snap[i].tid, snap[i].name, tstate_name(snap[i].state));
    }
}

void cmd_demo_deadlock_wos(void) {
    kprintf_c(C_CYAN, "=== Demo Deadlock memakai Fungsi WarehouseOS Asli (inv_stock/inv_get + mutex inventaris & filesystem) ===\n");
    int aud_on = auditor_enabled();
    auditor_set_enabled(0);
    thread_sleep(60);

    kprintf_c(C_BRIGHT, "[1] Persiapan: item add (inv_add) barang uji, stok awal 100\n");
    int r = inv_add("DW-BARANG", "uji", 100, 5, &dw_item);
    if (r) { kprintf_c(C_RED, "  Gagal item add: %s. Hapus barang DW-BARANG lebih dulu.\n", inv_strerror(r)); auditor_set_enabled(aud_on); return; }
    kprintf("    item add DW-BARANG -> ID %u, stok 100\n", dw_item);
    kprintf("    urutan lock resmi: mutex '%s' lalu mutex '%s'\n", inv_lock_handle()->name, fs_lock_handle()->name);

    uint32_t cyc[4];
    uint32_t id[2], dtid[2];
    static const char *nm[2] = { "dw-writer", "dw-fsmaint" };

    /* ---------------- tahap 2-3: deadlock nyata + recovery ---------------- */
    kprintf_c(C_BRIGHT, "[2] Deadlock NYATA: dw-writer = stock in (inv -> fs), dw-fsmaint = fs lalu inv_get (fs -> inv)\n");
    dw_done[0] = dw_done[1] = 0; dw_victim = 0; dw_rc[0] = dw_rc[1] = -99;
    sched_deadlock_detect(0);                            /* matikan deteksi otomatis agar deadlock benar-benar terjadi */
    sched_trace_start();
    id[1] = thread_create(nm[1], dw_fsmaint_bad, 0); dtid[1] = thread_display_tid(id[1]);
    thread_sleep(10);                                    /* fsmaint sudah memegang fs_mutex */
    id[0] = thread_create(nm[0], dw_writer, 0);          dtid[0] = thread_display_tid(id[0]);
    if (!id[0] || !id[1]) { sched_deadlock_detect(1); sched_trace_stop(); kprintf_c(C_RED, "Gagal membuat thread\n"); auditor_set_enabled(aud_on); return; }
    thread_sleep(150);
    tstate_t s0 = thread_state_of(id[0]), s1 = thread_state_of(id[1]);
    int ncyc = deadlock_scan(cyc, 4);
    kprintf("    setelah 160 ms: %s = %s, %s = %s\n", nm[0], tstate_name(s0), nm[1], tstate_name(s1));
    kprintf("    wait-for graph (dibaca dari state kernel):\n");
    dw_show_waitfor(id, 2);
    verdict(s0 == T_BLOCKED && s1 == T_BLOCKED && ncyc == 2, "kedua thread terblokir permanen di dalam fungsi inventaris/filesystem asli (circular wait)");

    kprintf_c(C_YELLOW, "    Recovery: batalkan tunggu %s (korban, operasi baca) -> inv_get mengembalikan '%s'\n", nm[1], inv_strerror(INV_E_DEADLOCK));
    thread_abort_wait(id[1]);
    int j0 = join_timeout(id[0], 3000), j1 = join_timeout(id[1], 3000);
    sched_trace_stop();
    sched_deadlock_detect(1);
    verdict(j0 && j1 && dw_victim && dw_rc[0] == INV_OK && dw_rc[1] == INV_OK,
            "recovery: stock in selesai, korban melepas fs lalu mengulang inv_get dengan sukses");

    kprintf_c(C_BRIGHT, "    Semua transisi status thread pada tahap [2] (deadlock + recovery):\n");
    int lc = 1;
    for (int k = 0; k < 2; k++) lc &= print_lifecycle(nm[k], dtid[k], id[k]);
    int overflow = sched_trace_count() >= 2048;

    item_t it; int rg = inv_get(dw_item, &it);
    kprintf("    stok setelah recovery: %d (harapan 110)\n", rg == INV_OK ? it.qty : -1);
    verdict(rg == INV_OK && it.qty == 110, "data inventaris konsisten setelah recovery (100 + 10)");

    /* ---------------- tahap 4: pencegahan dengan urutan lock ---------------- */
    kprintf_c(C_BRIGHT, "[3] Pencegahan: dw-fsmaint mengikuti urutan lock resmi (inv -> fs), dw-writer tetap inv_stock asli\n");
    dw_done[0] = dw_done[1] = 0; dw_victim = 0; dw_rc[0] = dw_rc[1] = -99;
    uint32_t dl0 = g_deadlocks_detected;
    sched_trace_start();
    id[1] = thread_create(nm[1], dw_fsmaint_ok, 0); dtid[1] = thread_display_tid(id[1]);
    thread_sleep(10);
    id[0] = thread_create(nm[0], dw_writer, 0);     dtid[0] = thread_display_tid(id[0]);
    thread_sleep(25);
    int ncyc2 = deadlock_scan(cyc, 4);
    kprintf("    saat fsmaint memegang kedua lock (25 ms kemudian):\n");
    dw_show_waitfor(id, 2);
    j0 = join_timeout(id[0], 3000); j1 = join_timeout(id[1], 3000);
    sched_trace_stop();
    verdict(ncyc2 == 0 && j0 && j1 && dw_done[0] && dw_done[1] && dw_rc[0] == INV_OK && dw_rc[1] == INV_OK && g_deadlocks_detected == dl0,
            "kedua thread selesai tanpa deadlock berkat urutan lock yang sama");
    kprintf_c(C_BRIGHT, "    Semua transisi status thread pada tahap [3] (pencegahan):\n");
    for (int k = 0; k < 2; k++) lc &= print_lifecycle(nm[k], dtid[k], id[k]);
    overflow |= sched_trace_count() >= 2048;

    /* ---------------- verifikasi akhir memakai fungsi asli ---------------- */
    kprintf_c(C_BRIGHT, "[4] Verifikasi akhir (fungsi asli: inv_get, inv_history, inv_verify_disk, fs_check)\n");
    rg = inv_get(dw_item, &it);
    kprintf("    stok akhir: %d (harapan 120)\n", rg == INV_OK ? it.qty : -1);
    verdict(rg == INV_OK && it.qty == 120, "stok akhir = 100 + 10 + 10");
    tx_t hist[8]; int nh = inv_history(hist, 8, dw_item);
    kprintf("    riwayat barang ini (history):\n");
    for (int i = 0; i < nh; i++) kprintf("      tx %u  %-6s %+d -> stok %d  (%s)\n", hist[i].txid, tx_type_name(hist[i].type), hist[i].delta, hist[i].qty_after, hist[i].note);
    verdict(nh == 3, "riwayat mencatat ADD + 2 x IN tepat satu kali");
    verdict(inv_verify_disk() == 0, "data RAM identik dengan data di filesystem");
    verdict(fs_check(0) == 0, "integritas filesystem");
    verdict(lc && !overflow, "seluruh thread melewati siklus hidup lengkap, log transisi tidak terpotong");

    inv_delete(dw_item);
    auditor_set_enabled(aud_on);
    thread_sleep(20); thread_reap();
    kprintf_c(C_CYAN, "=== Demo selesai ===\n");
}

/* ===================================================== demo alokator memori */
static void mem_line(const char *label) {
    heap_stats_t h; heap_get_stats(&h);
    kprintf("    %-28s terpakai %8u B   tersedia %8u B   blok aktif %u\n", label, h.used_bytes, h.free_bytes, h.live_blocks);
}

void cmd_memtest(void) {
    kprintf_c(C_CYAN, "=== Demo Alokator Memori Dinamis ===\n");
    heap_stats_t h0, h1, h2;
    heap_get_stats(&h0);
    mem_line("awal");
    void *a = kmalloc(64 * 1024), *b = kmalloc(256 * 1024), *c = kmalloc(1024 * 1024);
    mem_line("setelah alokasi 64K+256K+1M");
    heap_get_stats(&h1);
    verdict(a && b && c && h1.used_bytes > h0.used_bytes && h1.free_bytes < h0.free_bytes, "memori terpakai naik, tersedia turun");
    kfree(a); kfree(b); kfree(c);
    mem_line("setelah dibebaskan");
    heap_get_stats(&h2);
    verdict(h2.used_bytes == h0.used_bytes && h2.free_bytes == h0.free_bytes, "memori berhasil dilepas dan kapasitas kembali penuh");

    kprintf_c(C_BRIGHT, "  Uji Out of Memory:\n");
    void *huge = kmalloc(0x7FFFFFF0u);
    verdict(huge == 0, "permintaan raksasa ditolak (NULL), kernel tidak crash");
    void *head = 0; uint32_t n = 0;
    for (;;) {                                          /* habiskan heap dengan blok 1 MB */
        void **p = kmalloc(1024 * 1024);
        if (!p) break;
        *p = head; head = p; n++;
    }
    mem_line("heap dihabiskan (OOM)");
    kprintf("    %u blok 1 MB berhasil dialokasikan sebelum kehabisan memori\n", n);
    verdict(n > 0, "kondisi Out of Memory tercapai dan ditangani dengan aman (NULL)");
    while (head) { void *nx = *(void **)head; kfree(head); head = nx; }
    heap_stats_t h3; heap_get_stats(&h3);
    mem_line("setelah semua dibebaskan");
    verdict(h3.used_bytes == h0.used_bytes && h3.free_blocks == h0.free_blocks, "pulih penuh setelah OOM (tanpa kebocoran/fragmentasi)");

    uint32_t bad0 = heap_bad_frees();
    kfree((void *)0x1234);
    void *x = kmalloc(32); kfree(x); kfree(x);
    verdict(heap_bad_frees() == bad0 + 2, "free tidak valid & double free ditolak tanpa merusak heap");
    kprintf_c(C_CYAN, "=== Demo selesai ===\n");
}

/* ======================================================== demo hak akses */
static int acc_pass, acc_total;

static void acc_case(const char *user, const char *action, int expect_allow, int got_allow) {
    int ok = expect_allow == got_allow;
    acc_total++; acc_pass += ok;
    kprintf("  %-6s %-36s diharapkan %-6s hasil ", user, action, expect_allow ? "BOLEH" : "TOLAK");
    kprintf_c(got_allow ? C_GREEN : C_YELLOW, "%-6s", got_allow ? "BOLEH" : "DITOLAK");
    kprintf(" ");
    if (ok) kprintf_c(C_GREEN, "[ OK ]\n"); else kprintf_c(C_RED, "[FAIL]\n");
}

void cmd_demo_access(void) {
    kprintf_c(C_CYAN, "=== Demo Proteksi & Hak Akses (RBAC + izin berkas) ===\n");
    int admin = auth_uid_of("admin"), staff = auth_uid_of("staff"), guest = auth_uid_of("guest");
    fs_delete("/home/demo_pub.txt"); fs_delete("/home/demo_priv.txt");
    int pub  = fs_create_as("/home/demo_pub.txt", 512, admin, FM_OR | FM_OW | FM_GR);          /* milik admin, publik-baca */
    int priv = fs_create_as("/home/demo_priv.txt", 512, staff, FM_OR | FM_OW);                  /* milik staff, privat */
    if (pub < 0 || priv < 0) { kprintf_c(C_RED, "  gagal menyiapkan berkas uji\n"); return; }

    kprintf_c(C_BRIGHT, "  Hak akses operasi inventaris (kebijakan peran):\n");
    acc_case("guest", "item list / stock view (baca)", 1, auth_role_allows(auth_role_of_uid(guest), A_READ_INV));
    acc_case("guest", "item add", 0, auth_role_allows(auth_role_of_uid(guest), A_ITEM_WRITE));
    acc_case("guest", "stock out", 0, auth_role_allows(auth_role_of_uid(guest), A_STOCK_MOVE));
    acc_case("staff", "item add", 1, auth_role_allows(auth_role_of_uid(staff), A_ITEM_WRITE));
    acc_case("staff", "stock in / stock out", 1, auth_role_allows(auth_role_of_uid(staff), A_STOCK_MOVE));
    acc_case("staff", "item delete", 0, auth_role_allows(auth_role_of_uid(staff), A_ITEM_DELETE));
    acc_case("staff", "stock adjust", 0, auth_role_allows(auth_role_of_uid(staff), A_STOCK_ADJUST));
    acc_case("admin", "item delete", 1, auth_role_allows(auth_role_of_uid(admin), A_ITEM_DELETE));
    acc_case("admin", "stress_stock", 1, auth_role_allows(auth_role_of_uid(admin), A_STRESS));

    kprintf_c(C_BRIGHT, "  Izin berkas (pemilik / lainnya / admin):\n");
    #define ACC(u) (u), auth_role_of_uid(u) == ROLE_ADMIN
    acc_case("guest", "baca demo_pub.txt (publik-baca)", 1, fs_access(pub, ACC(guest), 1));
    acc_case("guest", "tulis demo_pub.txt", 0, fs_access(pub, ACC(guest), 2));
    acc_case("guest", "baca demo_priv.txt (privat staff)", 0, fs_access(priv, ACC(guest), 1));
    acc_case("staff", "tulis demo_priv.txt (miliknya)", 1, fs_access(priv, ACC(staff), 2));
    acc_case("staff", "tulis demo_pub.txt (milik admin)", 0, fs_access(pub, ACC(staff), 2));
    acc_case("admin", "tulis demo_priv.txt (override admin)", 1, fs_access(priv, ACC(admin), 2));
    #undef ACC

    fs_delete("/home/demo_pub.txt"); fs_delete("/home/demo_priv.txt");
    verdict(acc_pass == acc_total, "semua akses sah berhasil, semua akses terlarang ditolak");
    kprintf("  %d/%d kasus sesuai harapan\n", acc_pass, acc_total);
    acc_pass = acc_total = 0;
    kprintf_c(C_CYAN, "=== Demo selesai ===\n");
}

/* ============================================================ stress */
#define SITEMS 3

typedef struct {
    uint32_t seed, ops;
    uint32_t ids[SITEMS];
    int32_t  in_sum[SITEMS], out_sum[SITEMS];
    uint32_t ok, rejected, errors;
} sw_t;

static uint32_t rnd(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }

static void stress_worker(void *arg) {
    sw_t *w = arg;
    for (uint32_t op = 0; op < w->ops; op++) {
        uint32_t r = rnd(&w->seed), k = r % SITEMS;
        int32_t amt = (int32_t)(1 + (r >> 4) % 9);
        if (r & 0x400) {
            if (inv_stock(w->ids[k], STOCK_IN, amt, "stress", 0) == INV_OK) { w->in_sum[k] += amt; w->ok++; }
            else w->errors++;
        } else {
            int rc = inv_stock(w->ids[k], STOCK_OUT, amt, "stress", 0);
            if (rc == INV_OK) { w->out_sum[k] += amt; w->ok++; }
            else if (rc == INV_E_INSUFFICIENT) w->rejected++;
            else w->errors++;
        }
        if ((r & 0x3F) == 0) thread_yield();
    }
}

void cmd_stress_stock(int argc, char **argv) {
    uint32_t nthreads = 4, ops = 150;
    if (argc >= 2 && (parse_uint(argv[1], &nthreads) || nthreads < 2 || nthreads > 8)) { kprintf_c(C_YELLOW, "Penggunaan: stress_stock [thread 2-8] [op 10-2000]\n"); return; }
    if (argc >= 3 && (parse_uint(argv[2], &ops) || ops < 10 || ops > 2000)) { kprintf_c(C_YELLOW, "Penggunaan: stress_stock [thread 2-8] [op 10-2000]\n"); return; }

    kprintf_c(C_CYAN, "=== Stress Test Stok: %u thread x %u transaksi ===\n", nthreads, ops);

    /* siapkan barang uji */
    uint32_t ids[SITEMS];
    static const char *names[SITEMS] = { "STRESS-A", "STRESS-B", "STRESS-C" };
    for (int i = 0; i < SITEMS; i++) {
        item_t tmp; (void)tmp;
        int r = inv_add(names[i], "uji", 100, 10, &ids[i]);
        if (r) { kprintf_c(C_RED, "Gagal menyiapkan barang uji (%s). Hapus barang STRESS-* lebih dulu.\n", inv_strerror(r)); return; }
    }

    thread_reap();
    heap_stats_t h0; heap_get_stats(&h0);
    inv_stats_t s0; inv_stats(&s0);
    uint32_t scans0 = auditor_scans(), dl0 = g_deadlocks_detected, aud_interval0 = auditor_interval();
    int aud_on0 = auditor_enabled();
    auditor_set_enabled(1); auditor_set_interval(50);       /* auditor ikut 'menyerang' saat stress */

    sw_t *w = kzalloc(sizeof(sw_t) * nthreads);
    uint32_t tid[8];
    if (!w) { kprintf_c(C_RED, "Memori tidak cukup\n"); return; }
    uint32_t t0 = g_ticks;
    for (uint32_t i = 0; i < nthreads; i++) {
        w[i].seed = 12345u + i * 7919u; w[i].ops = ops;
        for (int k = 0; k < SITEMS; k++) w[i].ids[k] = ids[k];
        tid[i] = thread_create("stress-worker", stress_worker, &w[i]);
    }
    for (uint32_t i = 0; i < nthreads; i++) thread_join(tid[i]);
    uint32_t elapsed = g_ticks - t0;
    if (!elapsed) elapsed = 1;

    thread_sleep(150);                                      /* beri kesempatan auditor memindai lagi */

    /* ---- agregasi ---- */
    uint32_t total_ok = 0, rejected = 0, errors = 0;
    int32_t in_sum[SITEMS] = {0}, out_sum[SITEMS] = {0};
    for (uint32_t i = 0; i < nthreads; i++) {
        total_ok += w[i].ok; rejected += w[i].rejected; errors += w[i].errors;
        for (int k = 0; k < SITEMS; k++) { in_sum[k] += w[i].in_sum[k]; out_sum[k] += w[i].out_sum[k]; }
    }
    kfree(w);

    kprintf("  Transaksi sukses %u (%u/detik), ditolak (stok kurang) %u, error %u, waktu %u ms\n",
            total_ok, total_ok * 1000 / elapsed, rejected, errors, elapsed);

    /* ---- verifikasi ---- */
    int consistent = 1, nonneg = 1;
    for (int k = 0; k < SITEMS; k++) {
        item_t it;
        if (inv_get(ids[k], &it)) { consistent = 0; continue; }
        int32_t expect = 100 + in_sum[k] - out_sum[k];
        kprintf("  %s: stok akhir %d, harapan %d (100 + masuk %d - keluar %d)\n", names[k], it.qty, expect, in_sum[k], out_sum[k]);
        if (it.qty != expect) consistent = 0;
        if (it.qty < 0) nonneg = 0;
    }
    verdict(consistent && errors == 0, "konsistensi data: stok akhir = stok awal + masuk - keluar");
    verdict(nonneg, "tidak ada stok negatif");

    int32_t before_qty = 0, after_qty = 0; item_t it;
    inv_get(ids[0], &it); before_qty = it.qty;
    int rc = inv_stock(ids[0], STOCK_OUT, 900000000, "uji", 0);
    inv_get(ids[0], &it); after_qty = it.qty;
    verdict(rc == INV_E_INSUFFICIENT && before_qty == after_qty, "transaksi keluar berlebih ditolak (stok tak berubah)");

    inv_stats_t s1; inv_stats(&s1);
    verdict(s1.next_tx_id - s0.next_tx_id == total_ok, "riwayat: jumlah transaksi tercatat = jumlah transaksi sukses");
    verdict(inv_verify_disk() == 0, "data RAM identik dengan data di filesystem");
    verdict(fs_check(1) == 0, "integritas filesystem");
    verdict(auditor_scans() > scans0 && thread_alive(auditor_tid()), "Auto-Auditor tetap hidup dan memindai selama stress");
    verdict(g_deadlocks_detected == dl0, "tidak terjadi deadlock antar-thread");

    /* ---- bersihkan barang uji lalu cek kebocoran memori ---- */
    for (int k = 0; k < SITEMS; k++) inv_delete(ids[k]);
    auditor_set_interval(aud_interval0); auditor_set_enabled(aud_on0);
    thread_sleep(20);
    thread_reap();
    heap_stats_t h1; heap_get_stats(&h1);
    verdict(h1.used_bytes == h0.used_bytes && h1.live_blocks == h0.live_blocks, "tidak ada kebocoran memori heap");

    kprintf_c(C_CYAN, "=== Stress test selesai ===\n");
}
