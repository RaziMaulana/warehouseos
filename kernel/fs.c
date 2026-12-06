/* WarehouseOS - driver ATA PIO + filesystem sederhana "WFS1".
 *
 * Layout disk (sektor 512 byte):
 *   0        superblock
 *   1..4     tabel inode (32 inode x 64 byte)
 *   8..      data file (alokasi kontigu, kapasitas ditentukan saat dibuat)
 *
 * Jika tidak ada disk ATA, sistem memakai RAM disk (tidak persisten). */
#include "kernel.h"

#define SECTOR        512
#define FS_MAGIC      0x31534657u            /* "WFS1" */
#define FS_INODES     32
#define FS_INODE_LBA  1
#define FS_DATA_START 8
#define RAMDISK_SECTORS 2048

typedef struct {
    char     name[32];
    uint8_t  type, parent, pad0, pad1;       /* type: 0 kosong, 1 file, 2 direktori */
    uint32_t start, capacity, size;
    uint8_t  reserved[16];
} inode_t;                                   /* 64 byte */

typedef struct {
    uint32_t magic, version, total_sectors, next_free;
    uint8_t  pad[496];
} super_t;                                   /* 512 byte */

_Static_assert(sizeof(inode_t) == 64, "inode harus 64 byte");
_Static_assert(sizeof(super_t) == 512, "superblock harus 512 byte");

static super_t  sb;
static inode_t  inodes[FS_INODES];
static mutex_t  fs_mutex;
static int      fs_ready;
mutex_t *fs_lock_handle(void) { return &fs_mutex; }

/* =================================================== lapisan blok */
static int      use_ata;
static uint32_t disk_sectors;
static uint8_t *ramdisk;

static int ata_wait_bsy(void) {
    for (int i = 0; i < 2000000; i++) if (!(inb(0x1F7) & 0x80)) return 0;
    return -1;
}
static int ata_wait_drq(void) {
    for (int i = 0; i < 2000000; i++) {
        uint8_t s = inb(0x1F7);
        if (s & 0x21) return -1;                       /* ERR / DF */
        if (!(s & 0x80) && (s & 0x08)) return 0;
    }
    return -1;
}
static void ata_delay(void) { for (int i = 0; i < 4; i++) inb(0x3F6); }

static int ata_identify(void) {
    outb(0x3F6, 0x02);                                 /* nIEN: polling saja */
    outb(0x1F6, 0xA0); ata_delay();
    outb(0x1F2, 0); outb(0x1F3, 0); outb(0x1F4, 0); outb(0x1F5, 0);
    outb(0x1F7, 0xEC);
    uint8_t s = inb(0x1F7);
    if (s == 0 || s == 0xFF) return 0;
    if (ata_wait_bsy()) return 0;
    if (inb(0x1F4) || inb(0x1F5)) return 0;            /* bukan ATA (ATAPI dsb) */
    if (ata_wait_drq()) return 0;
    uint16_t id[256];
    insw(0x1F0, id, 256);
    disk_sectors = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    return disk_sectors > 0;
}

static void ata_setup(uint32_t lba, uint8_t cmd) {
    ata_wait_bsy();
    outb(0x1F6, (uint8_t)(0xE0 | ((lba >> 24) & 0x0F)));
    outb(0x1F2, 1);
    outb(0x1F3, (uint8_t)lba); outb(0x1F4, (uint8_t)(lba >> 8)); outb(0x1F5, (uint8_t)(lba >> 16));
    outb(0x1F7, cmd);
    ata_delay();
}

static int blk_read(uint32_t lba, void *buf) {
    if (lba >= disk_sectors) return -1;
    if (!use_ata) { memcpy(buf, ramdisk + lba * SECTOR, SECTOR); return 0; }
    ata_setup(lba, 0x20);
    if (ata_wait_drq()) return -1;
    insw(0x1F0, buf, 256);
    return 0;
}

static int blk_write(uint32_t lba, const void *buf) {
    if (lba >= disk_sectors) return -1;
    if (!use_ata) { memcpy(ramdisk + lba * SECTOR, buf, SECTOR); return 0; }
    ata_setup(lba, 0x30);
    if (ata_wait_drq()) return -1;
    outsw(0x1F0, buf, 256);
    return ata_wait_bsy();
}

static void blk_flush(void) {
    if (!use_ata) return;
    ata_wait_bsy();
    outb(0x1F7, 0xE7);                                 /* FLUSH CACHE */
    ata_wait_bsy();
}

/* ====================================================== util inode */
static void inode_flush(int idx) {
    uint32_t s = (uint32_t)idx * sizeof(inode_t) / SECTOR;
    blk_write(FS_INODE_LBA + s, (uint8_t *)inodes + s * SECTOR);
}
static void super_flush(void) { blk_write(0, &sb); }

static int lookup_nl(const char *path) {
    if (path[0] != '/') return -1;
    int cur = 0;
    const char *p = path + 1;
    while (*p) {
        char comp[32]; int n = 0;
        while (*p && *p != '/') { if (n < 31) comp[n++] = *p; p++; }
        comp[n] = 0;
        if (*p == '/') p++;
        if (!n) continue;
        int found = -1;
        for (int i = 1; i < FS_INODES; i++)
            if (inodes[i].type && inodes[i].parent == cur && !strcmp(inodes[i].name, comp)) { found = i; break; }
        if (found < 0) return -1;
        cur = found;
    }
    return cur;
}

static int create_nl(const char *path, int type, uint32_t capacity, int uid, int mode) {
    if (lookup_nl(path) >= 0) return -1;               /* sudah ada */
    int slash = -1;
    for (int i = 0; path[i]; i++) if (path[i] == '/') slash = i;
    if (slash < 0) return -1;
    char parent_path[64];
    if (slash == 0) kstrlcpy(parent_path, "/", sizeof parent_path);
    else { int n = slash < 63 ? slash : 63; memcpy(parent_path, path, (size_t)n); parent_path[n] = 0; }
    const char *name = path + slash + 1;
    if (!*name || strlen(name) > 31) return -1;
    int parent = lookup_nl(parent_path);
    if (parent < 0 || inodes[parent].type != 2) return -1;

    uint32_t secs = (capacity + SECTOR - 1) / SECTOR;
    if (type == 1 && !secs) secs = 1;

    int idx = -1;
    if (type == 1)                                     /* pakai ulang "lubang" bekas file terhapus */
        for (int i = 1; i < FS_INODES; i++)
            if (!inodes[i].type && inodes[i].capacity && inodes[i].capacity / SECTOR >= secs) { idx = i; break; }
    if (idx < 0)
        for (int i = 1; i < FS_INODES; i++)
            if (!inodes[i].type && !inodes[i].capacity) { idx = i; break; }
    if (idx < 0) return -1;

    inode_t *n = &inodes[idx];
    uint32_t keep_start = n->start, keep_cap = n->capacity;
    memset(n, 0, sizeof *n);
    kstrlcpy(n->name, name, sizeof n->name);
    n->type = (uint8_t)type;
    n->parent = (uint8_t)parent;
    n->reserved[0] = (uint8_t)uid;
    n->reserved[1] = (uint8_t)mode;
    if (type == 1) {
        if (keep_cap) { n->start = keep_start; n->capacity = keep_cap; }
        else {
            if (sb.next_free + secs > sb.total_sectors) { memset(n, 0, sizeof *n); return -1; }
            n->start = sb.next_free;
            n->capacity = secs * SECTOR;
            sb.next_free += secs;
            super_flush();
        }
        uint8_t zero[SECTOR]; memset(zero, 0, sizeof zero);
        for (uint32_t k = 0; k < n->capacity / SECTOR; k++) blk_write(n->start + k, zero);
    }
    inode_flush(idx);
    return idx;
}

static void format_nl(void) {
    memset(&sb, 0, sizeof sb);
    sb.magic = FS_MAGIC; sb.version = 1;
    sb.total_sectors = disk_sectors;
    sb.next_free = FS_DATA_START;
    memset(inodes, 0, sizeof inodes);
    kstrlcpy(inodes[0].name, "/", sizeof inodes[0].name);
    inodes[0].type = 2;
    super_flush();
    for (int i = 0; i < 4; i++) blk_write(FS_INODE_LBA + (uint32_t)i, (uint8_t *)inodes + i * SECTOR);
}

/* ======================================================== API publik */
int fs_mount(void) {
    mutex_init(&fs_mutex, "fs");
    if (ata_identify()) {
        use_ata = 1;
    } else {
        use_ata = 0;
        disk_sectors = RAMDISK_SECTORS;
        ramdisk = kzalloc((size_t)disk_sectors * SECTOR);
        if (!ramdisk) kpanic("RAM disk gagal dialokasikan");
    }
    blk_read(0, &sb);
    int formatted = 0;
    if (sb.magic != FS_MAGIC || sb.total_sectors > disk_sectors || sb.next_free < FS_DATA_START) {
        format_nl();
        formatted = 1;
    } else {
        for (int i = 0; i < 4; i++) blk_read(FS_INODE_LBA + (uint32_t)i, (uint8_t *)inodes + i * SECTOR);
    }
    fs_ready = 1;
    return formatted;                                   /* 1 = baru diformat */
}

int fs_lookup(const char *path) {
    mutex_lock(&fs_mutex);
    int r = lookup_nl(path);
    mutex_unlock(&fs_mutex);
    return r;
}

int fs_mkdir(const char *path) {
    mutex_lock(&fs_mutex);
    int r = create_nl(path, 2, 0, 0, FM_OR | FM_OW | FM_GR | FM_GW);
    mutex_unlock(&fs_mutex);
    return r;
}

int fs_create(const char *path, uint32_t capacity) {
    mutex_lock(&fs_mutex);
    int r = create_nl(path, 1, capacity, 0, 0);
    mutex_unlock(&fs_mutex);
    return r;
}

int fs_create_as(const char *path, uint32_t capacity, int uid, int mode) {
    mutex_lock(&fs_mutex);
    int r = create_nl(path, 1, capacity, uid, mode);
    mutex_unlock(&fs_mutex);
    return r;
}

/* hapus file (sektor dipertahankan sebagai lubang untuk dipakai ulang) atau direktori kosong */
int fs_delete(const char *path) {
    mutex_lock(&fs_mutex);
    int ino = lookup_nl(path), r = -1;
    if (ino > 0) {
        inode_t *n = &inodes[ino];
        if (n->type == 1) {
            n->type = 0; n->size = 0; n->name[0] = 0; n->parent = 0;
            n->reserved[0] = n->reserved[1] = 0;
            inode_flush(ino); r = 0;
        } else if (n->type == 2) {
            int empty = 1;
            for (int i = 1; i < FS_INODES; i++) if (inodes[i].type && inodes[i].parent == ino) empty = 0;
            if (empty) { memset(n, 0, sizeof *n); inode_flush(ino); r = 0; }
        }
    }
    mutex_unlock(&fs_mutex);
    return r;
}

static void stat_nl(int ino, fs_stat_t *st) {
    inode_t *n = &inodes[ino];
    kstrlcpy(st->name, n->name, sizeof st->name);
    st->type = n->type; st->owner = n->reserved[0]; st->mode = n->reserved[1];
    st->size = n->size; st->capacity = n->capacity;
}

int fs_stat(int ino, fs_stat_t *st) {
    mutex_lock(&fs_mutex);
    int r = -1;
    if (ino > 0 && ino < FS_INODES && inodes[ino].type) { stat_nl(ino, st); r = 0; }
    mutex_unlock(&fs_mutex);
    return r;
}

int fs_listdir(const char *path, fs_stat_t *out, int max) {
    mutex_lock(&fs_mutex);
    int dir = lookup_nl(path), n = 0;
    if (dir >= 0 && inodes[dir].type == 2)
        for (int i = 1; i < FS_INODES && n < max; i++)
            if (inodes[i].type && inodes[i].parent == dir) stat_nl(i, &out[n++]);
    mutex_unlock(&fs_mutex);
    return dir >= 0 ? n : -1;
}

/* hak akses: admin selalu boleh; pemilik memakai bit OR/OW, pengguna lain GR/GW */
int fs_access(int ino, int uid, int is_admin, int want) {
    mutex_lock(&fs_mutex);
    int ok = 0;
    if (ino > 0 && ino < FS_INODES && inodes[ino].type) {
        inode_t *n = &inodes[ino];
        if (is_admin) ok = 1;
        else if (n->reserved[0] == uid) ok = (n->reserved[1] & (want == 1 ? FM_OR : FM_OW)) != 0;
        else ok = (n->reserved[1] & (want == 1 ? FM_GR : FM_GW)) != 0;
    }
    mutex_unlock(&fs_mutex);
    return ok;
}

int fs_chmod(int ino, int mode) {
    mutex_lock(&fs_mutex);
    int r = -1;
    if (ino > 0 && ino < FS_INODES && inodes[ino].type) { inodes[ino].reserved[1] = (uint8_t)mode; inode_flush(ino); r = 0; }
    mutex_unlock(&fs_mutex);
    return r;
}

/* siapkan /home dan berkas contoh (dipanggil setelah mount) */
void vfs_init(void) {
    if (fs_lookup("/home") < 0) fs_mkdir("/home");
    if (fs_lookup("/home/readme.txt") < 0) {
        int ino = fs_create_as("/home/readme.txt", 1024, 1, FM_OR | FM_OW | FM_GR);
        const char *t = "Selamat datang di WarehouseOS. Berkas ini dapat dibaca semua pengguna.";
        if (ino > 0) { fs_write(ino, 0, t, (uint32_t)strlen(t)); }
    }
}

uint32_t fs_size(int ino) {
    mutex_lock(&fs_mutex);
    uint32_t s = (ino > 0 && ino < FS_INODES && inodes[ino].type == 1) ? inodes[ino].size : 0;
    mutex_unlock(&fs_mutex);
    return s;
}

int fs_read(int ino, uint32_t off, void *buf, uint32_t len) {
    mutex_lock(&fs_mutex);
    if (ino <= 0 || ino >= FS_INODES || inodes[ino].type != 1) { mutex_unlock(&fs_mutex); return -1; }
    inode_t *n = &inodes[ino];
    if (off >= n->size) { mutex_unlock(&fs_mutex); return 0; }
    if (off + len > n->size) len = n->size - off;
    uint8_t sec[SECTOR], *dst = buf;
    uint32_t done = 0;
    while (done < len) {
        uint32_t pos = off + done, so = pos % SECTOR, chunk = SECTOR - so;
        if (chunk > len - done) chunk = len - done;
        if (blk_read(n->start + pos / SECTOR, sec)) { mutex_unlock(&fs_mutex); return -1; }
        memcpy(dst + done, sec + so, chunk);
        done += chunk;
    }
    mutex_unlock(&fs_mutex);
    return (int)len;
}

int fs_write(int ino, uint32_t off, const void *buf, uint32_t len) {
    mutex_lock(&fs_mutex);
    if (ino <= 0 || ino >= FS_INODES || inodes[ino].type != 1 || off + len > inodes[ino].capacity) {
        mutex_unlock(&fs_mutex); return -1;
    }
    inode_t *n = &inodes[ino];
    uint8_t sec[SECTOR];
    const uint8_t *src = buf;
    uint32_t done = 0;
    while (done < len) {
        uint32_t pos = off + done, so = pos % SECTOR, chunk = SECTOR - so;
        if (chunk > len - done) chunk = len - done;
        uint32_t lba = n->start + pos / SECTOR;
        if (chunk < SECTOR && blk_read(lba, sec)) { mutex_unlock(&fs_mutex); return -1; }
        memcpy(sec + so, src + done, chunk);
        if (blk_write(lba, sec)) { mutex_unlock(&fs_mutex); return -1; }
        done += chunk;
    }
    if (off + len > n->size) { n->size = off + len; inode_flush(ino); }
    mutex_unlock(&fs_mutex);
    return (int)len;
}

int fs_truncate(int ino, uint32_t size) {
    mutex_lock(&fs_mutex);
    int r = -1;
    if (ino > 0 && ino < FS_INODES && inodes[ino].type == 1 && size <= inodes[ino].capacity) {
        inodes[ino].size = size; inode_flush(ino); r = 0;
    }
    mutex_unlock(&fs_mutex);
    return r;
}

void fs_sync(void) {
    mutex_lock(&fs_mutex);
    blk_flush();
    mutex_unlock(&fs_mutex);
}

void fs_info(fs_info_t *i) {
    mutex_lock(&fs_mutex);
    i->persistent = use_ata;
    i->total_sectors = sb.total_sectors;
    i->used_sectors = sb.next_free;
    i->files = i->dirs = 0;
    for (int k = 1; k < FS_INODES; k++) {
        if (inodes[k].type == 1) i->files++;
        else if (inodes[k].type == 2) i->dirs++;
    }
    mutex_unlock(&fs_mutex);
}

/* Verifikasi integritas: super block, batas kapasitas, parent valid, tidak ada overlap */
int fs_check(int verbose) {
    mutex_lock(&fs_mutex);
    int errs = 0;
    super_t chk;
    if (blk_read(0, &chk) || chk.magic != FS_MAGIC || chk.next_free != sb.next_free) {
        errs++; if (verbose) kprintf("  [fs] superblock tidak konsisten\n");
    }
    for (int i = 1; i < FS_INODES; i++) {
        inode_t *a = &inodes[i];
        if (!a->type) continue;
        if (a->parent >= FS_INODES || inodes[a->parent].type != 2 || a->parent == i) {
            errs++; if (verbose) kprintf("  [fs] inode %d: parent tidak valid\n", i);
        }
        if (a->type != 1) continue;
        if (a->size > a->capacity || a->start < FS_DATA_START ||
            a->start + a->capacity / SECTOR > sb.next_free) {
            errs++; if (verbose) kprintf("  [fs] inode %d (%s): ukuran/lokasi di luar batas\n", i, a->name);
        }
        for (int j = i + 1; j < FS_INODES; j++) {
            inode_t *b = &inodes[j];
            if (b->type == 1 && a->start < b->start + b->capacity / SECTOR && b->start < a->start + a->capacity / SECTOR) {
                errs++; if (verbose) kprintf("  [fs] file %s dan %s overlap\n", a->name, b->name);
            }
            if (b->type && b->parent == a->parent && !strcmp(a->name, b->name)) {
                errs++; if (verbose) kprintf("  [fs] nama ganda: %s\n", a->name);
            }
        }
    }
    mutex_unlock(&fs_mutex);
    return errs;
}

static void tree_rec(int dir, int depth) {
    for (int i = 1; i < FS_INODES; i++) {
        if (!inodes[i].type || inodes[i].parent != dir) continue;
        kputs("  ");
        for (int d = 0; d < depth; d++) kputs("  ");
        if (inodes[i].type == 2) { kprintf("%s/\n", inodes[i].name); tree_rec(i, depth + 1); }
        else kprintf("%s  (%u / %u byte)\n", inodes[i].name, inodes[i].size, inodes[i].capacity);
    }
}

void fs_tree(void) {
    mutex_lock(&fs_mutex);
    kprintf("  /\n");
    tree_rec(0, 1);
    mutex_unlock(&fs_mutex);
}
