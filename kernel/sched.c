/* WarehouseOS - Thread Control Block, Preemptive Round Robin (10 ms),
 * mutex (dengan deteksi deadlock) dan semaphore.
 *
 * Context switching memakai jalur interrupt: frame register thread disimpan
 * di stack-nya sendiri, lalu ESP thread tujuan dikembalikan ke isr_common. */
#include "kernel.h"

#define QUANTUM_TICKS (QUANTUM_MS * PIT_HZ / 1000)

static thread_t threads[MAX_THREADS];
static thread_t *current, *idle_thread;
static uint32_t next_tid = 1, ctx_switches;
uint32_t g_deadlocks_detected;
static volatile int detect_enabled = 1;
void sched_deadlock_detect(int on) { detect_enabled = on; }

thread_t *thread_current(void) { return current; }

/* ---- log transisi status thread (untuk demo & verifikasi) ---- */
#define TRACE_MAX 2048
static trace_ent_t trace_buf[TRACE_MAX];
static int trace_n, trace_on;

/* ---- riwayat status thread (selalu aktif, bertahan setelah thread di-reap) ---- */
#define TH_HIST_MAX 48
static th_hist_t hist[TH_HIST_MAX];

static th_hist_t *hist_of(const thread_t *t) {
    if (!t->id || t->hist < 0 || t->hist >= TH_HIST_MAX) return 0;
    th_hist_t *h = &hist[t->hist];
    return h->id == t->id ? h : 0;
}

static void hist_alloc(thread_t *t, tstate_t st) {
    int slot = -1;
    for (int i = 0; i < TH_HIST_MAX && slot < 0; i++) if (!hist[i].id) slot = i;
    if (slot < 0)                                        /* penuh: buang catatan thread selesai yang tertua */
        for (int i = 0; i < TH_HIST_MAX; i++)
            if (hist[i].done && (slot < 0 || hist[i].ended < hist[slot].ended)) slot = i;
    if (slot < 0) { t->hist = -1; return; }
    th_hist_t *h = &hist[slot];
    memset(h, 0, sizeof *h);
    h->id = t->id; h->tid = t->tid;
    kstrlcpy(h->name, t->name, sizeof h->name);
    h->created = h->cur_start = g_ticks;
    h->cur_state = (uint8_t)st; h->entries[st] = 1;
    t->hist = slot;
}

static void hist_close(th_hist_t *h, uint32_t now) {      /* tutup status yang sedang berjalan */
    uint32_t dur = now - h->cur_start;
    h->total[h->cur_state] += dur;
    if (h->nseg == TH_SEG_MAX) {                          /* penuh: buang yang tertua, total tetap akurat */
        memmove(&h->seg[0], &h->seg[1], (TH_SEG_MAX - 1) * sizeof(th_seg_t));
        h->nseg--; h->dropped++;
    }
    h->seg[h->nseg].state = h->cur_state; h->seg[h->nseg].start = h->cur_start; h->seg[h->nseg].dur = dur;
    h->nseg++;
}

static void hist_note(thread_t *t, tstate_t to) {
    th_hist_t *h = hist_of(t);
    if (!h || h->done || h->cur_state == to) return;
    uint32_t now = g_ticks;
    if (now == h->cur_start && h->nseg && h->seg[h->nseg - 1].state == to) {
        /* status sementara berdurasi 0 lalu kembali ke status sebelumnya pada tick yang sama
         * (mis. di-preempt lalu langsung dijadwalkan lagi): gabungkan, bukan segmen baru */
        th_seg_t p = h->seg[--h->nseg];
        h->total[to] -= p.dur;
        h->entries[h->cur_state]--;
        h->cur_state = (uint8_t)to; h->cur_start = p.start;
        return;
    }
    hist_close(h, now);
    h->cur_state = (uint8_t)to; h->cur_start = now; h->entries[to]++;
    if (to == T_ZOMBIE) { h->done = 1; h->ended = now; h->cpu_ms = t->run_ticks; h->preempt = t->quantum_expired; }
}

static void tstate(thread_t *t, tstate_t s) {
    if (t->state != s) hist_note(t, s);
    if (trace_on && trace_n < TRACE_MAX && t->state != s) {
        trace_ent_t *e = &trace_buf[trace_n++];
        e->tick = g_ticks; e->tid = t->id; e->from = (uint8_t)t->state; e->to = (uint8_t)s;
    }
    t->state = s;
}
void sched_trace_start(void) { uint32_t f = irq_save(); trace_n = 0; trace_on = 1; irq_restore(f); }
void sched_trace_stop(void)  { uint32_t f = irq_save(); trace_on = 0; irq_restore(f); }
int  sched_trace_count(void) { return trace_n; }
const trace_ent_t *sched_trace_get(int i) { return (i >= 0 && i < trace_n) ? &trace_buf[i] : 0; }

const char *tstate_name(tstate_t s) {
    static const char *n[] = { "-", "NEW", "READY", "RUNNING", "WAITING(sync)", "WAITING(sleep)", "TERMINATED" };
    return n[s];
}

tstate_t thread_state_of(uint32_t id) {
    uint32_t f = irq_save();
    tstate_t r = T_UNUSED;
    for (int i = 0; i < MAX_THREADS; i++) if (threads[i].id == id) r = threads[i].state;
    irq_restore(f);
    return r;
}
uint32_t sched_ctx_switches(void) { return ctx_switches; }

/* ------------------------------------------------------- pembuatan */
void thread_yield(void) { __asm__ volatile("int $0x81" ::: "memory"); }

void thread_exit(void) {
    uint32_t f = irq_save();
    tstate(current, T_ZOMBIE);
    irq_restore(f);
    thread_yield();
    for (;;) __asm__ volatile("hlt");
}

uint32_t thread_create(const char *name, void (*fn)(void *), void *arg) {
    thread_reap();
    uint8_t *stack = kmalloc(STACK_SIZE);
    if (!stack) return 0;

    uint32_t f = irq_save();
    thread_t *t = 0;
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].state == T_UNUSED) { t = &threads[i]; break; }
    if (!t) { irq_restore(f); kfree(stack); return 0; }

    memset(t, 0, sizeof *t);
    t->id = next_tid++;
    t->tid = (uint32_t)(t - threads) + 1;      /* slot kosong terendah: nomor dipakai ulang */
    kstrlcpy(t->name, name, sizeof t->name);
    t->stack = stack;
    hist_alloc(t, T_NEW);

    /* bangun frame awal seolah-olah thread baru saja di-interrupt */
    uint32_t *sp = (uint32_t *)(stack + STACK_SIZE);
    *--sp = (uint32_t)arg;                 /* argumen fn(arg)             */
    *--sp = (uint32_t)thread_exit;         /* alamat kembali bila fn selesai */
    *--sp = 0x202;                         /* EFLAGS: IF=1                */
    *--sp = 0x08;                          /* CS                          */
    *--sp = (uint32_t)fn;                  /* EIP                         */
    *--sp = 0;                             /* err_code                    */
    *--sp = 0;                             /* int_no                      */
    for (int i = 0; i < 8; i++) *--sp = 0; /* register pusha              */
    t->esp = (uint32_t)sp;
    tstate(t, T_NEW);
    uint32_t id = t->id;
    irq_restore(f);
    return id;
}

/* bebaskan stack + slot thread yang sudah selesai */
void thread_reap(void) {
    uint32_t f = irq_save();
    for (int i = 0; i < MAX_THREADS; i++) {
        thread_t *t = &threads[i];
        if (t->state == T_ZOMBIE && t != current) {
            if (t->stack) kfree(t->stack);
            t->stack = 0;
            t->state = T_UNUSED;
        }
    }
    irq_restore(f);
}

uint32_t thread_display_tid(uint32_t id) {
    uint32_t f = irq_save(), r = 0;
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].id == id && threads[i].state != T_UNUSED) r = threads[i].tid;
    irq_restore(f);
    return r;
}

int thread_alive(uint32_t id) {
    uint32_t f = irq_save();
    int alive = 0;
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].id == id && threads[i].state != T_UNUSED && threads[i].state != T_ZOMBIE) alive = 1;
    irq_restore(f);
    return alive;
}

void thread_join(uint32_t id) {
    while (thread_alive(id)) thread_sleep(2);
}

void thread_sleep(uint32_t ms) {
    if (!ms) { thread_yield(); return; }
    uint32_t f = irq_save();
    current->wake_tick = g_ticks + ms;
    tstate(current, T_SLEEPING);
    irq_restore(f);
    thread_yield();
}

/* ------------------------------------------------------- scheduler */
static thread_t *pick_next(void) {
    int start = (int)(current - threads);
    for (int k = 1; k <= MAX_THREADS; k++) {
        thread_t *t = &threads[(start + k) % MAX_THREADS];
        if (t->state == T_READY && !t->is_idle) return t;
    }
    return idle_thread;
}

uint32_t sched_switch(uint32_t esp) {
    thread_t *prev = current;
    prev->esp = esp;
    for (int i = 0; i < MAX_THREADS; i++)                /* admisi: NEW -> READY */
        if (threads[i].state == T_NEW) tstate(&threads[i], T_READY);
    if (prev->state == T_RUNNING) tstate(prev, T_READY);
    thread_t *next = pick_next();
    tstate(next, T_RUNNING);
    next->quantum_left = QUANTUM_TICKS;
    if (next != prev) ctx_switches++;
    current = next;
    return next->esp;
}

/* dipanggil tiap tick PIT (1 ms) */
uint32_t sched_tick(uint32_t esp) {
    if (!current) return esp;
    for (int i = 0; i < MAX_THREADS; i++) {            /* bangunkan thread yang tidur */
        thread_t *t = &threads[i];
        if (t->state == T_SLEEPING && (int32_t)(g_ticks - t->wake_tick) >= 0) tstate(t, T_READY);
    }
    current->run_ticks++;
    if (current->quantum_left) current->quantum_left--;
    if (current->quantum_left == 0 || current->state != T_RUNNING || current->is_idle) {
        if (current->quantum_left == 0 && current->state == T_RUNNING)
            current->quantum_expired++;                /* preempt murni karena quantum */
        return sched_switch(esp);                      /* time quantum habis -> preempt */
    }
    return esp;
}

static void idle_main(void *arg) {
    (void)arg;
    for (;;) {
        thread_reap();
        __asm__ volatile("sti; hlt");
    }
}

/* ============================================== monitor time quantum live */
static volatile int      qmon_on;
static volatile uint32_t qmon_interval = 200;
static uint32_t          qmon_tid;

void quantum_monitor_start(void)          { qmon_on = 1; }
void quantum_monitor_stop(void)           { qmon_on = 0; }
void quantum_monitor_set(uint32_t ms)      { qmon_interval = ms < 20 ? 20 : ms; }
int      quantum_monitor_on(void)         { return qmon_on; }
uint32_t quantum_monitor_interval(void)  { return qmon_interval; }
uint32_t quantum_monitor_tid(void)       { return qmon_tid; }

static void qmon_main(void *arg) {
    (void)arg;
    char buf[130], bar[QUANTUM_TICKS + 4];
    for (;;) {
        while (!qmon_on) thread_sleep(50);
        thread_sleep(qmon_interval);
        if (!qmon_on) continue;
        uint32_t f = irq_save();
        thread_t *t = current;
        uint32_t left = t->quantum_left, run = t->run_ticks, exp = t->quantum_expired;
        char name[16];
        kstrlcpy(name, t->name, sizeof name);
        int idle = t->is_idle;
        irq_restore(f);
        if (idle) {
            ksnprintf(buf, sizeof buf, "[quantum] (idle) CPU tidak dipakai, scheduler menunggu");
        } else {
            uint32_t used = QUANTUM_TICKS - left;
            int i = 0;
            bar[i++] = '[';
            for (uint32_t k = 0; k < QUANTUM_TICKS; k++) bar[i++] = (k < used) ? '#' : '-';
            bar[i++] = ']'; bar[i] = 0;
            ksnprintf(buf, sizeof buf, "[quantum] %-14s RUNNING %s %u/%d ms | preempt-q %u | CPU total %u ms",
                      name, bar, left, QUANTUM_MS, exp, run);
        }
        shell_notify(buf, C_GRAY);
    }
}

void sched_init(void) {
    memset(threads, 0, sizeof threads);
    thread_t *m = &threads[0];                         /* thread 1: kernel/shell (stack boot) */
    m->id = next_tid++;
    m->tid = 1;
    kstrlcpy(m->name, "kernel/shell", sizeof m->name);
    m->state = T_RUNNING;
    m->quantum_left = QUANTUM_TICKS;
    hist_alloc(m, T_RUNNING);
    current = m;

    uint32_t id = thread_create("idle", idle_main, 0);
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].id == id) { idle_thread = &threads[i]; idle_thread->is_idle = 1; }
    if (!idle_thread) kpanic("gagal membuat idle thread");

    uint32_t qm = thread_create("quantum-mon", qmon_main, 0);
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].id == qm) qmon_tid = qm;
}

void thread_dump(void) {
    kprintf("  %-4s %-14s %-15s %-8s Quantum (slice %d ms)\n", "TID", "Nama", "Status", "CPU(ms)", QUANTUM_MS);
    uint32_t f = irq_save();
    thread_t snap[MAX_THREADS];
    memcpy(snap, threads, sizeof snap);
    irq_restore(f);
    for (int i = 0; i < MAX_THREADS; i++) {
        if (snap[i].state == T_UNUSED) continue;
        if (snap[i].state == T_RUNNING && !snap[i].is_idle)
            kprintf("  %-4u %-14s %-15s %-8u %u/%d ms tersisa (preempt-q %u)\n",
                    snap[i].tid, snap[i].name, tstate_name(snap[i].state),
                    snap[i].run_ticks, snap[i].quantum_left, QUANTUM_MS, snap[i].quantum_expired);
        else
            kprintf("  %-4u %-14s %-15s %-8u preempt-q %u kali\n",
                    snap[i].tid, snap[i].name, tstate_name(snap[i].state),
                    snap[i].run_ticks, snap[i].quantum_expired);
    }
}

/* ---------------------------------------------------- API riwayat thread */
int thread_history_count(void) {
    uint32_t f = irq_save();
    int n = 0;
    for (int i = 0; i < TH_HIST_MAX; i++) if (hist[i].id) n++;
    irq_restore(f);
    return n;
}

/* idx 0 = thread tertua (id terkecil) yang masih tercatat */
int thread_history_get(int idx, th_hist_t *out) {
    uint32_t f = irq_save();
    uint32_t last = 0;
    int found = -1;
    for (int k = 0; k <= idx; k++) {
        int best = -1;
        for (int i = 0; i < TH_HIST_MAX; i++)
            if (hist[i].id > last && (best < 0 || hist[i].id < hist[best].id)) best = i;
        if (best < 0) { found = -1; break; }
        last = hist[best].id; found = best;
    }
    if (found < 0) { irq_restore(f); return -1; }
    *out = hist[found];
    uint32_t now = g_ticks;
    if (out->done) {
        out->cur_dur = 0;                                 /* TERMINATED = status akhir */
        out->life = out->ended - out->created;
    } else {
        out->cur_dur = now - out->cur_start;              /* status yang sedang berjalan (sementara) */
        out->total[out->cur_state] += out->cur_dur;
        out->life = now - out->created;
        for (int i = 0; i < MAX_THREADS; i++)
            if (threads[i].id == out->id && threads[i].state != T_UNUSED) {
                out->cpu_ms = threads[i].run_ticks; out->preempt = threads[i].quantum_expired;
            }
    }
    irq_restore(f);
    return 0;
}

int thread_history_recent_ended(th_end_t *out, int max) {
    uint32_t f = irq_save();
    int idx[TH_HIST_MAX], n = 0, m = 0;
    for (int i = 0; i < TH_HIST_MAX; i++) if (hist[i].id && hist[i].done) idx[n++] = i;
    for (int i = 1; i < n; i++) {                         /* urut: terbaru dulu */
        int x = idx[i], j = i - 1;
        while (j >= 0 && (hist[idx[j]].ended < hist[x].ended ||
                          (hist[idx[j]].ended == hist[x].ended && hist[idx[j]].id < hist[x].id))) { idx[j + 1] = idx[j]; j--; }
        idx[j + 1] = x;
    }
    for (int i = 0; i < n && m < max; i++, m++) {
        const th_hist_t *h = &hist[idx[i]];
        out[m].id = h->id; out[m].tid = h->tid; out[m].cpu_ms = h->cpu_ms; out[m].life = h->ended - h->created;
        kstrlcpy(out[m].name, h->name, sizeof out[m].name);
    }
    irq_restore(f);
    return m;
}

int thread_history_clear(void) {
    uint32_t f = irq_save();
    int n = 0;
    for (int i = 0; i < TH_HIST_MAX; i++)
        if (hist[i].id && hist[i].done) { memset(&hist[i], 0, sizeof hist[i]); n++; }
    irq_restore(f);
    return n;
}

/* salin semua thread terpakai dalam satu critical section (untuk panel 'ps') */
int thread_snapshot(thread_t *out, int max) {
    uint32_t f = irq_save();
    int n = 0;
    for (int i = 0; i < MAX_THREADS && n < max; i++)
        if (threads[i].state != T_UNUSED) out[n++] = threads[i];
    irq_restore(f);
    return n;
}

/* ================================================================ Mutex */
void mutex_init(mutex_t *m, const char *name) { memset(m, 0, sizeof *m); m->name = name; }

/* siklus wait-for graph: apakah memberi 'me' menunggu m akan menutup lingkaran? */
static int would_deadlock(mutex_t *m, thread_t *me) {
    thread_t *t = m->owner;
    for (int guard = 0; t && guard < MAX_THREADS; guard++) {
        if (t == me) return 1;
        if (!t->waiting_on) return 0;
        t = t->waiting_on->owner;
    }
    return 0;
}

static int lock_impl(mutex_t *m, int detect) {
    uint32_t f = irq_save();
    thread_t *me = current;
    if (!m->locked) { m->locked = 1; m->owner = me; irq_restore(f); return 0; }
    if (m->owner == me) { irq_restore(f); return -2; }                 /* lock rekursif */
    if (detect && would_deadlock(m, me)) { g_deadlocks_detected++; irq_restore(f); return -1; }
    if (m->nwait >= MAX_WAIT) { irq_restore(f); kpanic("antrian mutex penuh"); }
    m->waitq[m->nwait++] = me;
    me->waiting_on = m;
    me->wait_aborted = 0;
    tstate(me, T_BLOCKED);
    irq_restore(f);
    thread_yield();                       /* kepemilikan diserahkan oleh mutex_unlock */
    if (me->wait_aborted) { me->wait_aborted = 0; return -1; }
    return 0;
}

int mutex_lock(mutex_t *m)     { return lock_impl(m, detect_enabled); }   /* dengan deteksi deadlock  */
int mutex_lock_raw(mutex_t *m) { return lock_impl(m, 0); }   /* tanpa deteksi (demo)     */

/* pemulihan deadlock: batalkan tunggu sebuah thread; mutex_lock_raw-nya mengembalikan -1 */
int thread_abort_wait(uint32_t id) {
    uint32_t f = irq_save();
    int r = -1;
    for (int i = 0; i < MAX_THREADS; i++) {
        thread_t *t = &threads[i];
        if (t->id != id || t->state != T_BLOCKED || !t->waiting_on) continue;
        mutex_t *m = t->waiting_on;
        for (int k = 0; k < m->nwait; k++)
            if (m->waitq[k] == t) {
                for (int j = k + 1; j < m->nwait; j++) m->waitq[j - 1] = m->waitq[j];
                m->nwait--;
                break;
            }
        t->waiting_on = 0;
        t->wait_aborted = 1;
        tstate(t, T_READY);
        r = 0;
    }
    irq_restore(f);
    return r;
}

/* cari thread yang menjadi bagian siklus wait-for. Mengembalikan jumlahnya. */
int deadlock_scan(uint32_t *tids, int max) {
    uint32_t f = irq_save();
    int n = 0;
    for (int i = 0; i < MAX_THREADS; i++) {
        thread_t *t = &threads[i], *u = t;
        if (t->state != T_BLOCKED) continue;
        for (int step = 0; step < MAX_THREADS; step++) {
            if (!u->waiting_on || !u->waiting_on->owner) break;
            u = u->waiting_on->owner;
            if (u == t) { if (n < max) tids[n] = t->id; n++; break; }
        }
    }
    irq_restore(f);
    return n;
}

void mutex_unlock(mutex_t *m) {
    uint32_t f = irq_save();
    if (!m->locked || m->owner != current) { irq_restore(f); return; }
    if (m->nwait) {                       /* serah-terima langsung ke penunggu pertama */
        thread_t *w = m->waitq[0];
        for (int i = 1; i < m->nwait; i++) m->waitq[i - 1] = m->waitq[i];
        m->nwait--;
        m->owner = w;
        w->waiting_on = 0;
        tstate(w, T_READY);
    } else {
        m->locked = 0;
        m->owner = 0;
    }
    irq_restore(f);
}

/* ============================================================ Semaphore */
void sem_init(semaphore_t *s, int count) { memset(s, 0, sizeof *s); s->count = count; }

void sem_wait(semaphore_t *s) {
    uint32_t f = irq_save();
    if (s->count > 0) { s->count--; irq_restore(f); return; }
    if (s->nwait >= MAX_WAIT) { irq_restore(f); kpanic("antrian semaphore penuh"); }
    s->waitq[s->nwait++] = current;
    tstate(current, T_BLOCKED);
    irq_restore(f);
    thread_yield();                       /* token diserahkan langsung oleh sem_post */
}

void sem_post(semaphore_t *s) {           /* aman dari konteks IRQ */
    uint32_t f = irq_save();
    if (s->nwait) {
        thread_t *w = s->waitq[0];
        for (int i = 1; i < s->nwait; i++) s->waitq[i - 1] = s->waitq[i];
        s->nwait--;
        tstate(w, T_READY);
    } else {
        s->count++;
    }
    irq_restore(f);
}
