/* WarehouseOS - header bersama seluruh komponen kernel */
#ifndef KERNEL_H
#define KERNEL_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#define WOS_VERSION   "1.0.0"
#define PIT_HZ        1000          /* 1 tick = 1 ms                        */
#define QUANTUM_MS    20            /* time quantum scheduler (ms)          */
#define MAX_THREADS   32
#define STACK_SIZE    16384
#define MAX_WAIT      16            /* antrian tunggu mutex / semaphore     */
#define MAX_JOBS      4             /* job latar belakang shell (perintah '&') */

/* ------------------------------------------------------------ port I/O */
static inline void outb(uint16_t p, uint8_t v) { __asm__ volatile("outb %0,%1" :: "a"(v), "Nd"(p)); }
static inline uint8_t inb(uint16_t p) { uint8_t v; __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }
static inline void insw(uint16_t port, void *addr, uint32_t cnt) {
    __asm__ volatile("rep insw" : "+D"(addr), "+c"(cnt) : "d"(port) : "memory");
}
static inline void outsw(uint16_t port, const void *addr, uint32_t cnt) {
    __asm__ volatile("rep outsw" : "+S"(addr), "+c"(cnt) : "d"(port) : "memory");
}

/* simpan & matikan interrupt / pulihkan (dipakai sebagai critical section) */
static inline uint32_t irq_save(void) {
    uint32_t f;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(f) :: "memory");
    return f;
}
static inline void irq_restore(uint32_t f) {
    if (f & 0x200) __asm__ volatile("sti" ::: "memory");
}

/* ------------------------------------------------------------- warna VGA */
enum { C_NORMAL = 0x07, C_BRIGHT = 0x0F, C_GREEN = 0x0A, C_RED = 0x0C,
       C_YELLOW = 0x0E, C_CYAN = 0x0B, C_GRAY = 0x08 };

/* ----------------------------------------------------------- lib.c */
void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
void  *memset(void *d, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
void   kstrlcpy(char *dst, const char *src, size_t n);
int    str_ieq(const char *a, const char *b);
int    str_contains_ci(const char *hay, const char *needle);
int    parse_uint(const char *s, uint32_t *out);     /* 0 = sukses */
int    parse_int(const char *s, int32_t *out);       /* 0 = sukses */
int    kvsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int    ksnprintf(char *buf, size_t size, const char *fmt, ...);

/* ------------------------------------------------------- console.c */
void console_init(void);
void console_clear(void);
void console_scroll(int delta);          /* scrollback: >0 ke atas, <0 ke bawah */
void print_logo(void);                   /* logo ASCII (main.c) */
void cpu_reboot(void);
void kputs(const char *s);
int  kprintf(const char *fmt, ...);
int  kprintf_c(uint8_t color, const char *fmt, ...);
void input_init(void);
int  kb_getchar(void);                 /* blocking (semaphore)           */

/* panel samping (window 'ps'): menyisakan 'width' kolom di sisi kanan layar VGA.
 * Konsol teks/shell memakai kolom 0..(79-width) saja; panel digambar per baris
 * oleh thread lain tanpa mengganggu output shell. Hanya VGA (bukan serial).  */
#define PANE_ROWS 25
void console_pane_enable(int width);                               /* 0 < width < 60 */
void console_pane_disable(void);
void console_pane_put(int row, uint8_t color, const char *text);   /* row 0..24      */
int  console_pane_width(void);

/* penangkapan output per-thread (dipakai job latar belakang shell):
 * selama aktif, semua kputs/kprintf dari thread pemanggil disimpan sebagai
 * entri 16-bit (byte rendah = karakter, byte tinggi = warna VGA).         */
int       console_capture_begin(void);                          /* 0 = sukses */
uint16_t *console_capture_take(uint32_t *len, int *truncated);  /* lepas buffer; kfree() oleh pemanggil */

/* --------------------------------------------------------- cpu.c */
typedef struct {
    uint32_t edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax;
    uint32_t int_no, err_code;
    uint32_t eip, cs, eflags;
} regs_t;

extern volatile uint32_t g_ticks;      /* ms sejak boot                  */
void gdt_init(void);
void idt_init(void);
void pic_init(void);
void pit_init(uint32_t hz);
void irq_register(int irq, void (*handler)(void));
void kpanic(const char *msg);

/* --------------------------------------------------------- mem.c */
typedef struct {
    uint32_t heap_size, used_bytes, free_bytes, peak_used;
    uint32_t alloc_count, free_count, live_blocks, free_blocks;
} heap_stats_t;

void     pmm_init(uint32_t magic, void *mbi);
void     heap_init(void);
void    *kmalloc(size_t n);
void    *kzalloc(size_t n);
void     kfree(void *p);
void     heap_get_stats(heap_stats_t *s);
uint32_t pmm_total_frames(void);
uint32_t pmm_free_frames(void);
uint32_t mem_total_kb(void);
int      mem_selftest(void);           /* 1 = lulus                      */
uint32_t heap_bad_frees(void);         /* free tidak valid yang ditolak   */

/* ------------------------------------------------------- sched.c */
typedef enum { T_UNUSED = 0, T_NEW, T_READY, T_RUNNING, T_BLOCKED, T_SLEEPING, T_ZOMBIE } tstate_t;
struct mutex;
typedef struct thread {
    uint32_t id;               /* pengenal internal UNIK (join/alive/trace); tidak ditampilkan */
    uint32_t tid;              /* TID tampilan = nomor slot (1..MAX_THREADS), dipakai ulang */
    char     name[16];
    tstate_t state;
    uint32_t esp;
    uint8_t *stack;
    uint32_t wake_tick;
    uint32_t quantum_left;
    uint32_t run_ticks;               /* total tick CPU                  */
    uint32_t quantum_expired;         /* berapa kali di-preempt karena quantum habis */
    int      is_idle;
    struct mutex *waiting_on;         /* untuk deteksi deadlock          */
    int      wait_aborted;            /* menunggu dibatalkan (recovery)  */
    int      hist;                    /* indeks catatan riwayat status (sched.c) */
} thread_t;

typedef struct mutex {
    volatile int locked;
    thread_t *owner;
    thread_t *waitq[MAX_WAIT];
    int nwait;
    const char *name;
} mutex_t;

typedef struct {
    volatile int count;
    thread_t *waitq[MAX_WAIT];
    int nwait;
} semaphore_t;

void     sched_init(void);
uint32_t sched_switch(uint32_t esp);          /* dipanggil dari ISR      */
uint32_t sched_tick(uint32_t esp);
uint32_t thread_create(const char *name, void (*fn)(void *), void *arg);
void     thread_exit(void);
void     thread_yield(void);
void     thread_sleep(uint32_t ms);
void     thread_reap(void);
int      thread_alive(uint32_t id);
uint32_t thread_display_tid(uint32_t id);   /* TID tampilan dari id internal (0 bila sudah tidak ada) */
void     thread_join(uint32_t id);
thread_t *thread_current(void);
void     thread_dump(void);
int      thread_snapshot(thread_t *out, int max);     /* salin thread terpakai (atomik) */
uint32_t sched_ctx_switches(void);

/* riwayat status thread: selalu aktif dan TETAP tersimpan setelah thread selesai/di-reap,
 * sehingga thread yang cepat TERMINATED tetap bisa dilihat (perintah 'ps history'). */
#define TH_SEG_MAX 64                        /* status terakhir yang dirinci per thread */
typedef struct { uint8_t state; uint32_t start, dur; } th_seg_t;   /* start: tick absolut (ms); dur: lama di status itu (ms) */
typedef struct {
    uint32_t id, tid; char name[16];
    uint32_t created, ended, life;           /* tick dibuat, tick selesai (0 bila hidup), umur (ms) */
    int      done;                           /* 1 = sudah TERMINATED */
    uint32_t cpu_ms, preempt;                /* total CPU & jumlah di-preempt karena quantum */
    uint32_t total[7], entries[7];           /* total ms & jumlah masuk per status (indeks = tstate_t) */
    uint32_t nseg, dropped;                  /* status tersimpan di seg[] & yang terpotong (tertua) */
    th_seg_t seg[TH_SEG_MAX];                /* status yang sudah selesai dijalani, urut waktu */
    uint8_t  cur_state; uint32_t cur_start, cur_dur;   /* status terakhir/sekarang (cur_dur 0 bila TERMINATED) */
} th_hist_t;
typedef struct { uint32_t id, tid, cpu_ms, life; char name[16]; } th_end_t;
int  thread_history_count(void);
int  thread_history_get(int idx, th_hist_t *out);   /* idx 0 = thread tertua yang masih tercatat; 0 = sukses */
int  thread_history_recent_ended(th_end_t *out, int max);   /* thread selesai, terbaru dulu */
int  thread_history_clear(void);                    /* hapus catatan thread yang sudah selesai; mengembalikan jumlahnya */

void mutex_init(mutex_t *m, const char *name);
int  mutex_lock(mutex_t *m);                  /* 0 ok, -1 deadlock       */
void mutex_unlock(mutex_t *m);
void sem_init(semaphore_t *s, int count);
void sem_wait(semaphore_t *s);
void sem_post(semaphore_t *s);
extern uint32_t g_deadlocks_detected;
void sched_deadlock_detect(int on);           /* 0 = mutex_lock tanpa deteksi (hanya untuk demo deadlock nyata) */

typedef struct { uint32_t tick, tid; uint8_t from, to; } trace_ent_t;
const char *tstate_name(tstate_t s);
tstate_t thread_state_of(uint32_t id);              /* T_UNUSED bila sudah di-reap */
int  mutex_lock_raw(mutex_t *m);                    /* tanpa deteksi: bisa deadlock sungguhan */
int  thread_abort_wait(uint32_t id);                /* pemulihan: batalkan tunggu thread */
int  deadlock_scan(uint32_t *tids, int max);        /* anggota siklus wait-for */
void sched_trace_start(void);
void sched_trace_stop(void);
int  sched_trace_count(void);
const trace_ent_t *sched_trace_get(int i);

/* monitor time quantum live (thread latar, mencetak via shell_notify) */
void     quantum_monitor_start(void);
void     quantum_monitor_stop(void);
void     quantum_monitor_set(uint32_t ms);
int      quantum_monitor_on(void);
uint32_t quantum_monitor_interval(void);
uint32_t quantum_monitor_tid(void);

/* ---------------------------------------------------------- fs.c */
typedef struct {
    int      persistent;               /* 1 = disk ATA, 0 = RAM disk     */
    uint32_t total_sectors, used_sectors, files, dirs;
} fs_info_t;

int      fs_mount(void);
int      fs_lookup(const char *path);
int      fs_mkdir(const char *path);
int      fs_create(const char *path, uint32_t capacity);
int      fs_read(int ino, uint32_t off, void *buf, uint32_t len);
int      fs_write(int ino, uint32_t off, const void *buf, uint32_t len);
int      fs_truncate(int ino, uint32_t size);
uint32_t fs_size(int ino);
void     fs_sync(void);
mutex_t *fs_lock_handle(void);          /* mutex filesystem asli (untuk demo deadlock) */
int      fs_check(int verbose);        /* jumlah error                   */
void     fs_info(fs_info_t *i);
void     fs_tree(void);

typedef struct { char name[32]; uint8_t type, owner, mode; uint32_t size, capacity; } fs_stat_t;
#define FM_OR 8   /* pemilik baca  */
#define FM_OW 4   /* pemilik tulis */
#define FM_GR 2   /* lainnya baca  */
#define FM_GW 1   /* lainnya tulis */
int      fs_create_as(const char *path, uint32_t capacity, int uid, int mode);
int      fs_delete(const char *path);
int      fs_stat(int ino, fs_stat_t *st);
int      fs_listdir(const char *path, fs_stat_t *out, int max);
int      fs_access(int ino, int uid, int is_admin, int want);   /* want: 1 baca, 2 tulis */
int      fs_chmod(int ino, int mode);
void     vfs_init(void);

/* ---------------------------------------------------- inventory.c */
#define MAX_ITEMS  128
#define NAME_LEN   24
#define CAT_LEN    16
#define HIST_MAX   4096

enum { INV_OK = 0, INV_E_NOTFOUND = -1, INV_E_FULL = -2, INV_E_INVALID = -3,
       INV_E_INSUFFICIENT = -4, INV_E_DUP = -5, INV_E_IO = -6, INV_E_DEADLOCK = -7 };
enum { TX_ADD = 0, TX_IN, TX_OUT, TX_ADJUST, TX_EDIT, TX_DELETE, TX_TYPES };
enum { STOCK_IN = 1, STOCK_OUT, STOCK_ADJUST };

typedef struct {
    uint32_t used, id;
    char     name[NAME_LEN];
    char     category[CAT_LEN];
    int32_t  qty, min_stock;
    uint32_t updated_ms, reserved;
} item_t;                              /* 64 byte */

typedef struct {
    uint32_t txid, type, item_id;
    int32_t  delta, qty_after;
    uint32_t time_ms;
    char     name[NAME_LEN];
    char     note[16];
} tx_t;                                /* 64 byte */

typedef struct {
    uint32_t items, total_qty, low_items;
    uint32_t tx_counts[TX_TYPES];
    uint32_t history_records, next_tx_id;
} inv_stats_t;

int  inv_init(void);
int  inv_add(const char *name, const char *cat, int32_t qty, int32_t min, uint32_t *id_out);
int  inv_edit(uint32_t id, const char *field, const char *value);
int  inv_delete(uint32_t id);
int  inv_stock(uint32_t id, int mode, int32_t amount, const char *note, int32_t *qty_out);
int  inv_get(uint32_t id, item_t *out);
int  inv_snapshot(item_t *out, int max);          /* salin item terpakai  */
int  inv_history(tx_t *out, int max, uint32_t item_filter);
void inv_stats(inv_stats_t *s);
int  inv_verify_disk(void);                        /* 0 = konsisten        */
const char *inv_strerror(int code);
mutex_t *inv_lock_handle(void);                    /* mutex inventaris asli (untuk demo deadlock) */
const char *tx_type_name(uint32_t t);

/* auditor */
void     auditor_start(void);
void     auditor_set_interval(uint32_t ms);
void     auditor_set_enabled(int on);
uint32_t auditor_interval(void);
int      auditor_enabled(void);
uint32_t auditor_scans(void);
uint32_t auditor_alerts(void);
uint32_t auditor_tid(void);

/* ------------------------------------------------------- auth.c */
enum { ROLE_GUEST = 0, ROLE_STAFF = 1, ROLE_ADMIN = 2 };
enum { A_READ_INV, A_ITEM_WRITE, A_STOCK_MOVE, A_ITEM_DELETE, A_STOCK_ADJUST,
       A_AUDIT_CONFIG, A_STRESS, A_FILE_CREATE, A_COUNT };
int         auth_login(const char *user, const char *pass);
void        auth_logout(void);
int         auth_uid(void);
const char *auth_name(void);
int         auth_role(void);
int         auth_is_admin(void);
const char *auth_role_name(int role);
int         auth_uid_of(const char *name);       /* 0 bila tidak ada */
int         auth_role_of_uid(int uid);
const char *auth_name_of_uid(int uid);
int         auth_role_allows(int role, int action);
const char *auth_action_name(int action);
int         auth_require(int action);            /* cek pengguna aktif, cetak penolakan */
void        auth_stats(uint32_t *allowed, uint32_t *denied);

/* ----------------------------------------------------- shell.c */
void shell_run(void);
void shell_notify(const char *msg, uint8_t color);   /* aman dipanggil thread lain */

/* ---------------------------------------------------- tests.c */
int  sched_selftest(void);
void cmd_stress_stock(int argc, char **argv);
void cmd_demo_thread_wos(void);        /* demo thread memakai fungsi inventaris asli */
void cmd_demo_deadlock_wos(void);      /* demo deadlock memakai fungsi inventaris & fs asli */
void cmd_memtest(void);
void cmd_demo_access(void);

#endif
