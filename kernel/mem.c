/* WarehouseOS - Physical Memory Manager (bitmap) + Kernel Heap Allocator */
#include "kernel.h"

/* ---------------------------------------------------- struktur Multiboot */
typedef struct {
    uint32_t flags, mem_lower, mem_upper, boot_device, cmdline;
    uint32_t mods_count, mods_addr, syms[4], mmap_length, mmap_addr;
} __attribute__((packed)) mb_info_t;

typedef struct {
    uint32_t size;
    uint32_t addr_lo, addr_hi, len_lo, len_hi;
    uint32_t type;
} __attribute__((packed)) mb_mmap_t;

extern char kernel_start[], kernel_end[];

/* ============================================================== PMM */
#define FRAME_SIZE 4096u
#define MAX_FRAMES 65536u                      /* dukung hingga 256 MiB */

static uint32_t bitmap[MAX_FRAMES / 32];       /* 1 = terpakai */
static uint32_t usable_frames, free_frames, mem_kb;

static int  frame_used(uint32_t f) { return bitmap[f / 32] & (1u << (f % 32)); }
static void frame_set(uint32_t f)  { bitmap[f / 32] |= (1u << (f % 32)); }
static void frame_clr(uint32_t f)  { bitmap[f / 32] &= ~(1u << (f % 32)); }

static void free_range(uint32_t start, uint32_t end_) {     /* [start, end_) bytes */
    for (uint32_t a = (start + FRAME_SIZE - 1) & ~(FRAME_SIZE - 1); a + FRAME_SIZE <= end_; a += FRAME_SIZE) {
        uint32_t f = a / FRAME_SIZE;
        if (f >= MAX_FRAMES) break;
        if (frame_used(f)) { frame_clr(f); usable_frames++; free_frames++; }
    }
}

static void reserve_range(uint32_t start, uint32_t end_) {
    for (uint32_t a = start & ~(FRAME_SIZE - 1); a < end_; a += FRAME_SIZE) {
        uint32_t f = a / FRAME_SIZE;
        if (f >= MAX_FRAMES) break;
        if (!frame_used(f)) { frame_set(f); free_frames--; }
    }
}

void pmm_init(uint32_t magic, void *mbi_ptr) {
    memset(bitmap, 0xFF, sizeof bitmap);
    usable_frames = free_frames = 0;
    mb_info_t *mbi = mbi_ptr;

    if (magic != 0x2BADB002 || !mbi) kpanic("bukan boot Multiboot");

    if (mbi->flags & (1u << 6)) {                          /* memory map */
        uint32_t p = mbi->mmap_addr, end_ = p + mbi->mmap_length;
        while (p < end_) {
            mb_mmap_t *e = (mb_mmap_t *)p;
            if (e->type == 1 && e->addr_hi == 0) {
                uint32_t s = e->addr_lo;
                uint32_t l = e->len_hi ? 0xFFFFFFFFu - s : e->len_lo;
                uint32_t e_ = (s + l < s) ? 0xFFFFFFFFu : s + l;
                free_range(s, e_);
                if (e_ / 1024 > mem_kb) mem_kb = e_ / 1024;
            }
            p += e->size + 4;
        }
    } else if (mbi->flags & 1u) {                          /* fallback mem_upper */
        free_range(0x100000, 0x100000 + mbi->mem_upper * 1024);
        mem_kb = 1024 + mbi->mem_upper;
    }

    reserve_range(0, 0x100000);                            /* 1 MiB pertama   */
    reserve_range((uint32_t)kernel_start, (uint32_t)kernel_end);
}

static uint32_t pmm_alloc_contiguous(uint32_t n) {
    uint32_t run = 0, start = 0;
    for (uint32_t f = 0; f < MAX_FRAMES; f++) {
        if (frame_used(f)) { run = 0; continue; }
        if (run == 0) start = f;
        if (++run == n) {
            for (uint32_t k = start; k < start + n; k++) frame_set(k);
            free_frames -= n;
            return start * FRAME_SIZE;
        }
    }
    return 0;
}

uint32_t pmm_total_frames(void) { return usable_frames; }
uint32_t pmm_free_frames(void)  { return free_frames; }
uint32_t mem_total_kb(void)     { return mem_kb; }

/* ============================================================== Heap */
typedef struct blk {
    uint32_t magic, size, free, pad;
    struct blk *next, *prev;
} blk_t;                                               /* 24 byte -> payload rata 8 */

#define BLK_MAGIC 0xA110CA7Eu

static blk_t *heap_head;
static uint32_t heap_total, st_used, st_peak, st_alloc, st_free;
static uint32_t heap_lo, heap_hi, st_bad_free;
uint32_t heap_bad_frees(void) { return st_bad_free; }

void heap_init(void) {
    uint32_t frames = 2048;                            /* target 8 MiB */
    if (frames > free_frames / 2) frames = free_frames / 2;
    uint32_t base = 0;
    while (frames >= 16 && !(base = pmm_alloc_contiguous(frames))) frames /= 2;
    if (!base) kpanic("heap gagal dialokasikan");
    heap_total = frames * FRAME_SIZE;
    heap_lo = base; heap_hi = base + heap_total;
    heap_head = (blk_t *)base;
    heap_head->magic = BLK_MAGIC;
    heap_head->size = heap_total - sizeof(blk_t);
    heap_head->free = 1;
    heap_head->next = heap_head->prev = 0;
}

void *kmalloc(size_t n) {
    if (!n) return 0;
    n = (n + 7) & ~(size_t)7;
    uint32_t f = irq_save();
    for (blk_t *b = heap_head; b; b = b->next) {
        if (!b->free || b->size < n) continue;
        if (b->size >= n + sizeof(blk_t) + 16) {       /* split */
            blk_t *nb = (blk_t *)((uint8_t *)(b + 1) + n);
            nb->magic = BLK_MAGIC;
            nb->size = b->size - (uint32_t)n - sizeof(blk_t);
            nb->free = 1;
            nb->next = b->next; nb->prev = b;
            if (b->next) b->next->prev = nb;
            b->next = nb;
            b->size = (uint32_t)n;
        }
        b->free = 0;
        st_used += b->size; st_alloc++;
        if (st_used > st_peak) st_peak = st_used;
        irq_restore(f);
        return b + 1;
    }
    irq_restore(f);
    return 0;
}

void *kzalloc(size_t n) {
    void *p = kmalloc(n);
    if (p) memset(p, 0, n);
    return p;
}

void kfree(void *p) {
    if (!p) return;
    uint32_t f = irq_save();
    blk_t *b = (blk_t *)p - 1;
    if ((uint32_t)b < heap_lo || (uint32_t)b >= heap_hi || b->magic != BLK_MAGIC) {
        st_bad_free++; irq_restore(f);                 /* tolak dengan aman, jangan crash */
        kprintf_c(C_YELLOW, "[heap] kfree ditolak: pointer tidak valid\n");
        return;
    }
    if (b->free) {
        st_bad_free++; irq_restore(f);
        kprintf_c(C_YELLOW, "[heap] kfree ditolak: double free\n");
        return;
    }
    b->free = 1;
    st_used -= b->size; st_free++;
    if (b->next && b->next->free) {                    /* gabung dengan blok berikut */
        b->size += sizeof(blk_t) + b->next->size;
        b->next = b->next->next;
        if (b->next) b->next->prev = b;
    }
    if (b->prev && b->prev->free) {                    /* gabung dengan blok sebelum */
        b->prev->size += sizeof(blk_t) + b->size;
        b->prev->next = b->next;
        if (b->next) b->next->prev = b->prev;
    }
    irq_restore(f);
}

void heap_get_stats(heap_stats_t *s) {
    uint32_t f = irq_save();
    s->heap_size = heap_total;
    s->used_bytes = st_used;
    s->peak_used = st_peak;
    s->alloc_count = st_alloc;
    s->free_count = st_free;
    s->live_blocks = st_alloc - st_free;
    s->free_blocks = 0;
    uint32_t freeb = 0;
    for (blk_t *b = heap_head; b; b = b->next)
        if (b->free) { s->free_blocks++; freeb += b->size; }
    s->free_bytes = freeb;
    irq_restore(f);
}

/* ======================================================== self-test */
int mem_selftest(void) {
    static const uint32_t sizes[12] = { 16, 100, 1000, 4096, 33, 8000, 64, 512, 2048, 7, 300, 65536 };
    void *p[12];
    heap_stats_t a, b;
    int ok = 1;

    heap_get_stats(&a);
    for (int i = 0; i < 12; i++) {                      /* alokasi + isi pola */
        p[i] = kmalloc(sizes[i]);
        if (!p[i]) { ok = 0; continue; }
        memset(p[i], 0xA0 + i, sizes[i]);
    }
    for (int i = 0; i < 12; i++) {                      /* verifikasi isi tidak saling menimpa */
        if (!p[i]) continue;
        uint8_t *q = p[i];
        for (uint32_t k = 0; k < sizes[i]; k++) if (q[k] != (uint8_t)(0xA0 + i)) { ok = 0; break; }
    }
    for (int i = 1; i < 12; i += 2) kfree(p[i]);        /* bebaskan selang-seling */
    void *re = kmalloc(100);                            /* pakai ulang lubang */
    if (!re) ok = 0;
    kfree(re);
    for (int i = 0; i < 12; i += 2) kfree(p[i]);        /* bebaskan sisanya -> harus menyatu */

    void *big = kmalloc(1024 * 1024);                   /* blok besar setelah koalesensi */
    if (!big) ok = 0;
    kfree(big);

    heap_get_stats(&b);
    if (b.used_bytes != a.used_bytes) ok = 0;           /* tidak ada kebocoran */
    if (b.free_blocks != a.free_blocks) ok = 0;         /* blok bebas menyatu kembali */
    if (b.live_blocks != a.live_blocks) ok = 0;
    return ok;
}
