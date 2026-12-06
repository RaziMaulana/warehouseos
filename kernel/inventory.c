/* WarehouseOS - Inventory Management System + Auto-Auditor (background thread).
 *
 * Penyimpanan:
 *   /inv/items.dat    slot item 64 byte (MAX_ITEMS slot, flag 'used')
 *   /inv/history.dat  log transaksi 64 byte, append-only
 *   /inv/meta.dat     counter ID item & ID transaksi
 *
 * Seluruh akses data dilindungi inv_mutex. Penulisan bersifat write-through
 * (RAM -> filesystem) sehingga data tetap ada setelah restart. */
#include "kernel.h"

_Static_assert(sizeof(item_t) == 64, "item_t harus 64 byte");
_Static_assert(sizeof(tx_t) == 64, "tx_t harus 64 byte");

#define META_MAGIC 0x4D455441u

typedef struct { uint32_t magic, next_item_id, next_tx_id, reserved; } meta_t;

static item_t items[MAX_ITEMS];
static uint8_t alerted[MAX_ITEMS];
static meta_t meta;
static int ino_items, ino_hist, ino_meta;
static uint32_t tx_counts[TX_TYPES];
static mutex_t inv_mutex;
mutex_t *inv_lock_handle(void) { return &inv_mutex; }

/* ambil inv_mutex; bila deteksi/pembatalan deadlock membuat lock gagal, operasi dibatalkan
 * (tanpa menyentuh data) alih-alih berjalan tanpa lock. */
#define INV_LOCK_OR(ret) do { if (mutex_lock(&inv_mutex) != 0) return (ret); } while (0)

const char *inv_strerror(int c) {
    switch (c) {
    case INV_OK: return "ok";
    case INV_E_NOTFOUND: return "barang tidak ditemukan";
    case INV_E_FULL: return "penyimpanan barang penuh";
    case INV_E_INVALID: return "parameter tidak valid";
    case INV_E_INSUFFICIENT: return "stok tidak cukup (stok negatif dicegah)";
    case INV_E_DUP: return "nama barang sudah ada";
    case INV_E_IO: return "kesalahan I/O filesystem";
    case INV_E_DEADLOCK: return "deadlock: menunggu lock dibatalkan";
    }
    return "kesalahan tidak dikenal";
}

const char *tx_type_name(uint32_t t) {
    static const char *n[TX_TYPES] = { "ADD", "IN", "OUT", "ADJUST", "EDIT", "DELETE" };
    return t < TX_TYPES ? n[t] : "?";
}

/* ------------------------------------------------------ util internal */
static int find_slot(uint32_t id) {
    for (int i = 0; i < MAX_ITEMS; i++) if (items[i].used && items[i].id == id) return i;
    return -1;
}

static int slot_write(int i) {
    return fs_write(ino_items, (uint32_t)i * sizeof(item_t), &items[i], sizeof(item_t)) < 0 ? INV_E_IO : INV_OK;
}

static void meta_write(void) { fs_write(ino_meta, 0, &meta, sizeof meta); }

static void hist_recount(void) {
    memset(tx_counts, 0, sizeof tx_counts);
    uint32_t size = fs_size(ino_hist);
    tx_t chunk[64];
    for (uint32_t off = 0; off < size; off += sizeof chunk) {
        uint32_t len = size - off < sizeof chunk ? size - off : (uint32_t)sizeof chunk;
        if (fs_read(ino_hist, off, chunk, len) < 0) break;
        for (uint32_t k = 0; k < len / sizeof(tx_t); k++)
            if (chunk[k].type < TX_TYPES) tx_counts[chunk[k].type]++;
    }
}

static void hist_compact(void) {                       /* buang separuh riwayat tertua */
    uint32_t keep = (HIST_MAX / 2) * (uint32_t)sizeof(tx_t);
    uint32_t size = fs_size(ino_hist);
    if (size <= keep) return;
    uint8_t *buf = kmalloc(keep);
    if (!buf) return;
    if (fs_read(ino_hist, size - keep, buf, keep) == (int)keep) {
        fs_write(ino_hist, 0, buf, keep);
        fs_truncate(ino_hist, keep);
    }
    kfree(buf);
    hist_recount();
}

static void tx_log(uint32_t type, const item_t *it, int32_t delta, const char *note) {
    tx_t t;
    memset(&t, 0, sizeof t);
    t.txid = meta.next_tx_id++;
    t.type = type;
    t.item_id = it->id;
    t.delta = delta;
    t.qty_after = it->qty;
    t.time_ms = g_ticks;
    kstrlcpy(t.name, it->name, sizeof t.name);
    if (note) kstrlcpy(t.note, note, sizeof t.note);
    if (fs_size(ino_hist) / sizeof(tx_t) >= HIST_MAX) hist_compact();
    fs_write(ino_hist, fs_size(ino_hist), &t, sizeof t);
    meta_write();
    tx_counts[type]++;
}

/* ------------------------------------------------------------ init */
int inv_init(void) {
    mutex_init(&inv_mutex, "inventory");
    int fresh = fs_mount();

    if (fs_lookup("/inv") < 0) fs_mkdir("/inv");
    if ((ino_items = fs_lookup("/inv/items.dat")) < 0)
        ino_items = fs_create("/inv/items.dat", MAX_ITEMS * sizeof(item_t));
    if ((ino_hist = fs_lookup("/inv/history.dat")) < 0)
        ino_hist = fs_create("/inv/history.dat", HIST_MAX * sizeof(tx_t));
    if ((ino_meta = fs_lookup("/inv/meta.dat")) < 0)
        ino_meta = fs_create("/inv/meta.dat", 512);
    if (ino_items < 0 || ino_hist < 0 || ino_meta < 0) kpanic("gagal menyiapkan file inventaris");

    memset(items, 0, sizeof items);
    if (fs_read(ino_meta, 0, &meta, sizeof meta) != (int)sizeof meta || meta.magic != META_MAGIC) {
        meta.magic = META_MAGIC; meta.next_item_id = 1; meta.next_tx_id = 1; meta.reserved = 0;
        meta_write();
    }
    fs_read(ino_items, 0, items, sizeof items);
    hist_recount();
    return fresh;
}

/* ----------------------------------------------------------- CRUD */
int inv_add(const char *name, const char *cat, int32_t qty, int32_t min, uint32_t *id_out) {
    if (!name || !*name || strlen(name) >= NAME_LEN || !cat || !*cat || strlen(cat) >= CAT_LEN ||
        qty < 0 || min < 0 || qty > 1000000000 || min > 1000000000) return INV_E_INVALID;
    INV_LOCK_OR(INV_E_DEADLOCK);
    int r = INV_OK, slot = -1;
    for (int i = 0; i < MAX_ITEMS; i++) {
        if (items[i].used && str_ieq(items[i].name, name)) { r = INV_E_DUP; break; }
        if (!items[i].used && slot < 0) slot = i;
    }
    if (r == INV_OK && slot < 0) r = INV_E_FULL;
    if (r == INV_OK) {
        item_t *it = &items[slot];
        memset(it, 0, sizeof *it);
        it->used = 1;
        it->id = meta.next_item_id++;
        kstrlcpy(it->name, name, NAME_LEN);
        kstrlcpy(it->category, cat, CAT_LEN);
        it->qty = qty; it->min_stock = min; it->updated_ms = g_ticks;
        alerted[slot] = 0;
        r = slot_write(slot);
        if (r == INV_OK) { tx_log(TX_ADD, it, qty, "item baru"); if (id_out) *id_out = it->id; }
    }
    mutex_unlock(&inv_mutex);
    return r;
}

int inv_edit(uint32_t id, const char *field, const char *value) {
    if (!field || !value || !*value) return INV_E_INVALID;
    INV_LOCK_OR(INV_E_DEADLOCK);
    int slot = find_slot(id), r = INV_OK;
    if (slot < 0) r = INV_E_NOTFOUND;
    else {
        item_t *it = &items[slot];
        if (str_ieq(field, "name")) {
            if (strlen(value) >= NAME_LEN) r = INV_E_INVALID;
            for (int i = 0; r == INV_OK && i < MAX_ITEMS; i++)
                if (i != slot && items[i].used && str_ieq(items[i].name, value)) r = INV_E_DUP;
            if (r == INV_OK) kstrlcpy(it->name, value, NAME_LEN);
        } else if (str_ieq(field, "category")) {
            if (strlen(value) >= CAT_LEN) r = INV_E_INVALID; else kstrlcpy(it->category, value, CAT_LEN);
        } else if (str_ieq(field, "min")) {
            int32_t v;
            if (parse_int(value, &v) || v < 0) r = INV_E_INVALID; else { it->min_stock = v; alerted[slot] = 0; }
        } else r = INV_E_INVALID;
        if (r == INV_OK) {
            it->updated_ms = g_ticks;
            r = slot_write(slot);
            if (r == INV_OK) tx_log(TX_EDIT, it, 0, field);
        }
    }
    mutex_unlock(&inv_mutex);
    return r;
}

int inv_delete(uint32_t id) {
    INV_LOCK_OR(INV_E_DEADLOCK);
    int slot = find_slot(id), r = INV_OK;
    if (slot < 0) r = INV_E_NOTFOUND;
    else {
        item_t old = items[slot];
        memset(&items[slot], 0, sizeof(item_t));
        alerted[slot] = 0;
        r = slot_write(slot);
        if (r == INV_OK) { int32_t gone = old.qty; old.qty = 0; tx_log(TX_DELETE, &old, -gone, "dihapus"); }
    }
    mutex_unlock(&inv_mutex);
    return r;
}

/* IN / OUT / ADJUST. Untuk ADJUST, 'amount' adalah stok baru (absolut). */
int inv_stock(uint32_t id, int mode, int32_t amount, const char *note, int32_t *qty_out) {
    if (amount < 0 || amount > 1000000000) return INV_E_INVALID;
    if (mode != STOCK_ADJUST && amount == 0) return INV_E_INVALID;
    INV_LOCK_OR(INV_E_DEADLOCK);
    int slot = find_slot(id), r = INV_OK;
    if (slot < 0) r = INV_E_NOTFOUND;
    else {
        item_t *it = &items[slot];
        int32_t delta = 0, nq = it->qty;
        if (mode == STOCK_IN) {
            if (it->qty > 1000000000 - amount) r = INV_E_INVALID; else { delta = amount; nq = it->qty + amount; }
        } else if (mode == STOCK_OUT) {
            if (it->qty < amount) r = INV_E_INSUFFICIENT; else { delta = -amount; nq = it->qty - amount; }
        } else if (mode == STOCK_ADJUST) {
            delta = amount - it->qty; nq = amount;
        } else r = INV_E_INVALID;
        if (r == INV_OK) {
            int32_t old = it->qty;
            it->qty = nq; it->updated_ms = g_ticks;
            r = slot_write(slot);
            if (r != INV_OK) it->qty = old;                       /* rollback bila gagal tulis */
            else {
                tx_log(mode == STOCK_IN ? TX_IN : mode == STOCK_OUT ? TX_OUT : TX_ADJUST, it, delta, note);
                if (qty_out) *qty_out = nq;
            }
        }
    }
    mutex_unlock(&inv_mutex);
    return r;
}

int inv_get(uint32_t id, item_t *out) {
    INV_LOCK_OR(INV_E_DEADLOCK);
    int slot = find_slot(id);
    if (slot >= 0) *out = items[slot];
    mutex_unlock(&inv_mutex);
    return slot >= 0 ? INV_OK : INV_E_NOTFOUND;
}

int inv_snapshot(item_t *out, int max) {
    int n = 0;
    INV_LOCK_OR(0);
    for (int i = 0; i < MAX_ITEMS && n < max; i++) if (items[i].used) out[n++] = items[i];
    mutex_unlock(&inv_mutex);
    return n;
}

/* ambil 'max' transaksi terakhir (urut kronologis); item_filter 0 = semua */
int inv_history(tx_t *out, int max, uint32_t item_filter) {
    INV_LOCK_OR(0);
    uint32_t total = fs_size(ino_hist) / sizeof(tx_t);
    int n = 0;
    tx_t chunk[32];
    /* telusuri dari akhir ke awal agar cukup membaca sebagian riwayat */
    int32_t pos = (int32_t)total;
    while (pos > 0 && n < max) {
        int32_t cnt = pos < 32 ? pos : 32;
        pos -= cnt;
        if (fs_read(ino_hist, (uint32_t)pos * sizeof(tx_t), chunk, (uint32_t)cnt * sizeof(tx_t)) < 0) break;
        for (int k = cnt - 1; k >= 0 && n < max; k--)
            if (!item_filter || chunk[k].item_id == item_filter) out[n++] = chunk[k];
    }
    mutex_unlock(&inv_mutex);
    for (int i = 0; i < n / 2; i++) { tx_t t = out[i]; out[i] = out[n - 1 - i]; out[n - 1 - i] = t; }
    return n;
}

void inv_stats(inv_stats_t *s) {
    memset(s, 0, sizeof *s);
    if (mutex_lock(&inv_mutex) != 0) return;
    for (int i = 0; i < MAX_ITEMS; i++) {
        if (!items[i].used) continue;
        s->items++; s->total_qty += (uint32_t)items[i].qty;
        if (items[i].qty <= items[i].min_stock) s->low_items++;
    }
    for (int t = 0; t < TX_TYPES; t++) s->tx_counts[t] = tx_counts[t];
    s->history_records = fs_size(ino_hist) / sizeof(tx_t);
    s->next_tx_id = meta.next_tx_id;
    mutex_unlock(&inv_mutex);
}

/* bandingkan salinan RAM dengan isi file di disk. 0 = konsisten */
int inv_verify_disk(void) {
    item_t *disk = kzalloc(sizeof items);
    if (!disk) return -1;
    if (mutex_lock(&inv_mutex) != 0) { kfree(disk); return -1; }
    fs_read(ino_items, 0, disk, sizeof items);
    int diff = memcmp(disk, items, sizeof items) ? 1 : 0;
    mutex_unlock(&inv_mutex);
    kfree(disk);
    return diff;
}

/* ======================================================== Auto-Auditor */
static volatile uint32_t aud_interval = 5000;
static volatile int      aud_enabled = 1;
static volatile uint32_t aud_scans, aud_alerts, aud_tid;

void     auditor_set_interval(uint32_t ms) { aud_interval = ms < 50 ? 50 : ms; }
void     auditor_set_enabled(int on)       { aud_enabled = on; }
uint32_t auditor_interval(void)            { return aud_interval; }
int      auditor_enabled(void)             { return aud_enabled; }
uint32_t auditor_scans(void)               { return aud_scans; }
uint32_t auditor_alerts(void)              { return aud_alerts; }
uint32_t auditor_tid(void)                 { return aud_tid; }

/* Satu kali pemindaian. Lock dipegang sangat singkat (hanya menyalin item
 * yang baru memasuki kondisi rendah); pencetakan dilakukan di luar lock agar
 * transaksi tidak terhambat. */
static void audit_scan(void) {
    item_t low[8];
    int nlow = 0, more = 0;
    if (mutex_lock(&inv_mutex) != 0) return;
    for (int i = 0; i < MAX_ITEMS; i++) {
        if (!items[i].used) { alerted[i] = 0; continue; }
        if (items[i].qty <= items[i].min_stock) {
            if (!alerted[i]) {
                alerted[i] = 1;
                if (nlow < 8) low[nlow++] = items[i]; else more++;
            }
        } else alerted[i] = 0;
    }
    mutex_unlock(&inv_mutex);
    aud_scans++;

    char msg[160];
    for (int k = 0; k < nlow; k++) {
        ksnprintf(msg, sizeof msg, "[AUDITOR] PERINGATAN stok rendah: #%u %s (%s) stok=%d, minimum=%d",
                  low[k].id, low[k].name, low[k].category, low[k].qty, low[k].min_stock);
        aud_alerts++;
        shell_notify(msg, C_YELLOW);
    }
    if (more) {
        ksnprintf(msg, sizeof msg, "[AUDITOR] ...dan %d barang lain berstatus stok rendah (lihat: stock low)", more);
        aud_alerts += (uint32_t)more;
        shell_notify(msg, C_YELLOW);
    }
}

static void auditor_main(void *arg) {
    (void)arg;
    uint32_t last = g_ticks;
    audit_scan();                                      /* pemeriksaan awal saat boot */
    for (;;) {
        thread_sleep(50);
        if (!aud_enabled) { last = g_ticks; continue; }
        if (g_ticks - last >= aud_interval) { last = g_ticks; audit_scan(); }
    }
}

void auditor_start(void) {
    aud_tid = thread_create("auto-auditor", auditor_main, 0);
}
