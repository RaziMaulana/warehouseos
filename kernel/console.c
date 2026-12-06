/* WarehouseOS - konsol VGA teks 80x25, mirror serial COM1, input keyboard PS/2 */
#include "kernel.h"

#define VGA ((volatile uint16_t *)0xB8000)
#define COM1 0x3F8

static int cx, cy;
static int pane_w;                  /* lebar panel samping (0 = tidak ada) */
#define LW() (80 - pane_w)          /* lebar area teks shell               */
static uint8_t cur_color = C_NORMAL;
static int serial_ok;

/* ------------------------------------------------------------ serial */
static void serial_init(void)
{
    outb(COM1 + 7, 0xAE);
    if (inb(COM1 + 7) != 0xAE)
        return; /* tidak ada UART */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x80);
    outb(COM1 + 0, 0x03);
    outb(COM1 + 1, 0x00); /* 38400 baud */
    outb(COM1 + 3, 0x03); /* 8N1 */
    outb(COM1 + 2, 0xC7);
    outb(COM1 + 4, 0x0B);
    outb(COM1 + 1, 0x01); /* IRQ RX */
    serial_ok = 1;
}

static void serial_putc(char c)
{
    if (!serial_ok)
        return;
    for (int t = 0; t < 100000 && !(inb(COM1 + 5) & 0x20); t++)
        ;
    outb(COM1, (uint8_t)c);
}

/* --------------------------------------------------------------- VGA */
static void vga_cursor(void)
{
    uint16_t pos = (uint16_t)(cy * 80 + cx);
    outb(0x3D4, 14);
    outb(0x3D5, (uint8_t)(pos >> 8));
    outb(0x3D4, 15);
    outb(0x3D5, (uint8_t)(pos & 0xFF));
}

/* ---- scrollback: baris yang tergulung keluar disimpan di ring buffer ---- */
#define HIST_LINES 500
static uint16_t hist[HIST_LINES][80];
static int hist_next, hist_count;   /* indeks tulis berikutnya, jumlah baris tersimpan */
static uint16_t live_copy[25 * 80]; /* salinan layar aktif saat sedang menggulung */
static int view_off;                /* 0 = tampilan langsung; >0 = baris ke belakang */

static uint16_t *hist_line(int i)
{ /* i = 0 tertua */
    return hist[(hist_next - hist_count + i + HIST_LINES * 2) % HIST_LINES];
}

static void view_render(void)
{
    for (int r = 0; r < 25; r++)
    {
        int idx = hist_count - view_off + r;
        const uint16_t *src = idx < hist_count ? hist_line(idx) : &live_copy[(idx - hist_count) * 80];
        for (int c = 0; c < LW(); c++)
            VGA[r * 80 + c] = src[c];
    }
}

static void snap_live(void)
{ /* kembali ke tampilan langsung */
    if (!view_off)
        return;
    for (int r = 0; r < 25; r++)
        for (int c = 0; c < LW(); c++)
            VGA[r * 80 + c] = live_copy[r * 80 + c];
    view_off = 0;
    vga_cursor();
}

void console_scroll(int delta)
{ /* delta > 0: ke atas (lebih lama) */
    uint32_t f = irq_save();
    if (!view_off && delta > 0)
        for (int i = 0; i < 25 * 80; i++)
            live_copy[i] = VGA[i];
    int nv = view_off + delta;
    if (nv < 0)
        nv = 0;
    if (nv > hist_count)
        nv = hist_count;
    if (nv != view_off)
    {
        if (nv == 0)
            snap_live();
        else
        {
            view_off = nv;
            view_render();
            outb(0x3D4, 14);
            outb(0x3D5, 0x07);
            outb(0x3D4, 15);
            outb(0x3D5, 0xD0); /* sembunyikan kursor */
        }
    }
    irq_restore(f);
}

static void vga_scroll(void)
{
    int lw = LW();
    for (int c = 0; c < 80; c++)
        hist[hist_next][c] = c < lw ? VGA[c] : (uint16_t)(' ' | (C_NORMAL << 8)); /* simpan baris teratas */
    hist_next = (hist_next + 1) % HIST_LINES;
    if (hist_count < HIST_LINES)
        hist_count++;
    for (int r = 0; r < 24; r++) /* gulung hanya area teks; panel samping tidak ikut */
        for (int c = 0; c < lw; c++)
            VGA[r * 80 + c] = VGA[(r + 1) * 80 + c];
    for (int c = 0; c < lw; c++)
        VGA[24 * 80 + c] = (uint16_t)(' ' | (C_NORMAL << 8));
    cy = 24;
}

static void vga_putc(char c)
{
    snap_live(); /* output baru -> kembali ke tampilan langsung */
    if (c == '\n')
    {
        cx = 0;
        cy++;
    }
    else if (c == '\r')
    {
        cx = 0;
    }
    else if (c == '\b')
    {
        if (cx > 0)
        {
            cx--;
            VGA[cy * 80 + cx] = (uint16_t)(' ' | (cur_color << 8));
        }
    }
    else if (c == '\t')
    {
        cx = (cx + 8) & ~7;
    }
    else
    {
        VGA[cy * 80 + cx] = (uint16_t)((uint8_t)c | (cur_color << 8));
        cx++;
    }
    if (cx >= LW())
    {
        cx = 0;
        cy++;
    }
    if (cy >= 25)
        vga_scroll();
    vga_cursor();
}

/* ---- penangkapan output per thread (job latar belakang shell) ----
 * Dipanggil hanya dengan interrupt mati (dari kputs/kprintf_c). */
#define CAP_MAX 10240 /* entri (karakter+warna) per job */
static struct
{
    uint32_t tid;
    uint16_t *buf;
    uint32_t len;
    int truncated;
} caps[MAX_JOBS];

static int cap_append(char c)
{ /* 1 = ditangkap, tidak ditampilkan */
    thread_t *t = thread_current();
    if (!t)
        return 0; /* sebelum scheduler siap */
    for (int i = 0; i < MAX_JOBS; i++)
        if (caps[i].buf && caps[i].tid == t->id)
        {
            if (caps[i].len < CAP_MAX)
                caps[i].buf[caps[i].len++] = (uint16_t)((cur_color << 8) | (uint8_t)c);
            else
                caps[i].truncated = 1;
            return 1;
        }
    return 0;
}

int console_capture_begin(void)
{
    uint16_t *b = kmalloc(CAP_MAX * sizeof(uint16_t));
    if (!b)
        return -1;
    uint32_t f = irq_save();
    uint32_t id = thread_current()->id;
    for (int i = 0; i < MAX_JOBS; i++)
        if (!caps[i].buf)
        {
            caps[i].tid = id;
            caps[i].len = 0;
            caps[i].truncated = 0;
            caps[i].buf = b;
            irq_restore(f);
            return 0;
        }
    irq_restore(f);
    kfree(b);
    return -1;
}

uint16_t *console_capture_take(uint32_t *len, int *truncated)
{
    uint32_t f = irq_save();
    uint32_t id = thread_current()->id;
    for (int i = 0; i < MAX_JOBS; i++)
        if (caps[i].buf && caps[i].tid == id)
        {
            uint16_t *b = caps[i].buf;
            *len = caps[i].len;
            *truncated = caps[i].truncated;
            caps[i].buf = 0;
            caps[i].tid = 0;
            caps[i].len = 0;
            irq_restore(f);
            return b;
        }
    irq_restore(f);
    *len = 0;
    *truncated = 0;
    return 0;
}

static void putc_both(char c)
{
    if (cap_append(c))
        return;
    vga_putc(c);
    if (c == '\n')
    {
        serial_putc('\r');
        serial_putc('\n');
    }
    else if (c == '\b')
    {
        serial_putc('\b');
        serial_putc(' ');
        serial_putc('\b');
    }
    else
        serial_putc(c);
}

void console_init(void)
{
    serial_init();
    console_clear();
}

void console_clear(void)
{
    uint32_t f = irq_save();
    view_off = 0;
    hist_count = 0;
    hist_next = 0;
    for (int r = 0; r < 25; r++)
        for (int c = 0; c < LW(); c++)
            VGA[r * 80 + c] = (uint16_t)(' ' | (C_NORMAL << 8));
    cx = cy = 0;
    vga_cursor();
    if (serial_ok)
    {
        const char *s = "\x1b[2J\x1b[H";
        while (*s)
            serial_putc(*s++);
    }
    irq_restore(f);
}

void kputs(const char *s)
{
    uint32_t f = irq_save();
    while (*s)
        putc_both(*s++);
    irq_restore(f);
}

int kprintf(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    kputs(buf);
    return n;
}

int kprintf_c(uint8_t color, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    uint32_t f = irq_save();
    cur_color = color;
    for (const char *s = buf; *s; s++)
        putc_both(*s);
    cur_color = C_NORMAL;
    irq_restore(f);
    return n;
}


/* ------------------------------------------------ panel samping (window ps) */
static char pane_shadow[25][81];    /* isi baris terakhir yang digambar */
static uint8_t pane_shadow_col[25];

static void pane_forget(void)
{
    for (int r = 0; r < 25; r++)
    {
        pane_shadow[r][0] = 0;
        pane_shadow_col[r] = 0xFF; /* paksa gambar ulang */
    }
}

int console_pane_width(void) { return pane_w; }

void console_pane_enable(int width)
{
    if (width <= 0 || width >= 60)
        return;
    uint32_t f = irq_save();
    snap_live();
    pane_w = width;
    pane_forget();
    for (int r = 0; r < 25; r++) /* bersihkan area panel */
        for (int c = LW(); c < 80; c++)
            VGA[r * 80 + c] = (uint16_t)(' ' | (C_NORMAL << 8));
    if (cx >= LW()) /* kursor ada di area panel: turun satu baris */
    {
        cx = 0;
        cy++;
        if (cy >= 25)
            vga_scroll();
    }
    vga_cursor();
    irq_restore(f);
}

void console_pane_disable(void)
{
    uint32_t f = irq_save();
    snap_live();
    for (int r = 0; r < 25; r++)
        for (int c = LW(); c < 80; c++)
            VGA[r * 80 + c] = (uint16_t)(' ' | (C_NORMAL << 8));
    pane_w = 0;
    vga_cursor();
    irq_restore(f);
}

void console_pane_put(int row, uint8_t color, const char *text)
{
    if (!pane_w || row < 0 || row > 24)
        return;
    uint32_t f = irq_save();
    if (!pane_w)
    {
        irq_restore(f);
        return;
    }
    int w = pane_w, n = 0;
    char line[81];
    while (text[n] && n < w)
    {
        line[n] = text[n];
        n++;
    }
    line[n] = 0;
    if (pane_shadow_col[row] == color && !strcmp(pane_shadow[row], line))
    {
        irq_restore(f); /* tidak berubah: lewati */
        return;
    }
    int base = row * 80 + (80 - w);
    for (int c = 0; c < w; c++)
        VGA[base + c] = (uint16_t)((uint8_t)(c < n ? line[c] : ' ') | (color << 8));
    kstrlcpy(pane_shadow[row], line, sizeof pane_shadow[row]);
    pane_shadow_col[row] = color;
    irq_restore(f);
}

/* ---------------------------------------------------------- keyboard */
/* scancode set 1 -> ASCII (indeks 0..57) */
static const char kb_norm[] = "\0\0331234567890-=\b\tqwertyuiop[]\n\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
static const char kb_shift[] = "\0\033!@#$%^&*()_+\b\tQWERTYUIOP{}\n\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";
_Static_assert(sizeof(kb_norm) - 1 == 58, "tabel keyboard normal harus 58 entri");
_Static_assert(sizeof(kb_shift) - 1 == 58, "tabel keyboard shift harus 58 entri");

static char kbuf[256];
static volatile uint32_t khead, ktail;
static semaphore_t ksem;
static int shift_on, caps_on, ext_pending;

static void kb_push(char c)
{
    uint32_t next = (khead + 1) & 255;
    if (next == ktail)
        return; /* buffer penuh: buang */
    kbuf[khead] = c;
    khead = next;
    sem_post(&ksem); /* aman dari konteks IRQ */
}

int kb_getchar(void)
{
    sem_wait(&ksem);
    char c = kbuf[ktail];
    ktail = (ktail + 1) & 255;
    return (uint8_t)c;
}

static void kb_irq(void)
{
    uint8_t sc = inb(0x60);
    if (sc == 0xE0)
    {
        ext_pending = 1;
        return;
    }
    if (ext_pending)
    { /* tombol extended: navigasi scrollback */
        ext_pending = 0;
        if (sc & 0x80)
            return;
        if (sc == 0x49)
            console_scroll(12); /* PageUp   */
        else if (sc == 0x51)
            console_scroll(-12); /* PageDown */
        else if (sc == 0x48)
            console_scroll(1); /* Panah atas  */
        else if (sc == 0x50)
            console_scroll(-1); /* Panah bawah */
        else if (sc == 0x47)
            console_scroll(100000); /* Home: paling atas */
        else if (sc == 0x4F)
            console_scroll(-100000); /* End: kembali ke bawah */
        return;
    }
    if (sc & 0x80)
    {
        uint8_t k = sc & 0x7F;
        if (k == 0x2A || k == 0x36)
            shift_on = 0;
        return;
    }
    if (sc == 0x2A || sc == 0x36)
    {
        shift_on = 1;
        return;
    }
    if (sc == 0x3A)
    {
        caps_on ^= 1;
        return;
    }
    if (sc >= 58)
        return;
    char c = shift_on ? kb_shift[sc] : kb_norm[sc];
    if (caps_on && c >= 'a' && c <= 'z')
        c = (char)(c - 32);
    if (c)
        kb_push(c);
}

static void serial_irq(void)
{
    static uint8_t prev, esc_skip, esc_csi; /* prev: karakter terakhir (gabung \r\n);
                                             esc_skip/esc_csi: saring escape sequence */
    while (inb(COM1 + 5) & 1)
    {
        char c = (char)inb(COM1);
        if (esc_skip)
        { /* sedang menyaring escape sequence */
            if (!esc_csi)
            {
                esc_skip = 0;
            } /* ESC + 1 karakter (mis. ESC O P) -> selesai */
            else if ((c >= '0' && c <= '9') || c == ';' || c == '?')
            {
                prev = (uint8_t)c;
                continue; /* parameter CSI: \e[200~, \e[1;5A, dst. */
            }
            else
            {
                esc_skip = 0;
                esc_csi = 0;
            } /* byte akhir (huruf/~) -> sequence selesai */
            prev = (uint8_t)c;
            continue;
        }
        if (c == 27)
        {
            esc_skip = 1;
            esc_csi = 0;
            prev = 27;
            continue;
        } /* ESC: mulai skip */
        if (c == '\r')
            c = '\n';
        if (c == 0x7F)
            c = '\b';
        if (c == '\n' && prev == '\n')
        {
            prev = (uint8_t)c;
            continue;
        } /* buang \n ganda dari \r\n (Windows) */
        prev = (uint8_t)c;
        if (c == '\n' || c == '\b' || c == '\t' || (c >= 32 && c < 127))
            kb_push(c);
    }
}

void input_init(void)
{
    sem_init(&ksem, 0);
    irq_register(1, kb_irq);
    if (serial_ok)
        irq_register(4, serial_irq);
}
