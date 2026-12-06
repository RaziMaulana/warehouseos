/* WarehouseOS - library string, parsing, dan format (tanpa libc) */
#include "kernel.h"

void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *dp = d; const uint8_t *sp = s;
    while (n--) *dp++ = *sp++;
    return d;
}

void *memmove(void *d, const void *s, size_t n) {
    uint8_t *dp = d; const uint8_t *sp = s;
    if (dp < sp) { while (n--) *dp++ = *sp++; }
    else { dp += n; sp += n; while (n--) *--dp = *--sp; }
    return d;
}

void *memset(void *d, int c, size_t n) {
    uint8_t *dp = d;
    while (n--) *dp++ = (uint8_t)c;
    return d;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}

size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (uint8_t)*a - (uint8_t)*b;
}

/* salin aman: selalu terminasi NUL */
void kstrlcpy(char *dst, const char *src, size_t n) {
    if (!n) return;
    size_t i = 0;
    for (; i + 1 < n && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int str_ieq(const char *a, const char *b) {
    while (*a && *b) { if (lower(*a) != lower(*b)) return 0; a++; b++; }
    return *a == *b;
}

int str_contains_ci(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nl && hay[i] && lower(hay[i]) == lower(needle[i])) i++;
        if (i == nl) return 1;
    }
    return 0;
}

int parse_uint(const char *s, uint32_t *out) {
    if (!s || !*s) return -1;
    uint32_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return -1;
        uint32_t nv = v * 10 + (uint32_t)(*s - '0');
        if (nv < v || v > 429496729u) return -1;      /* overflow */
        v = nv;
    }
    *out = v;
    return 0;
}

int parse_int(const char *s, int32_t *out) {
    if (!s || !*s) return -1;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    uint32_t u;
    if (parse_uint(s, &u) || u > 2000000000u) return -1;
    *out = neg ? -(int32_t)u : (int32_t)u;
    return 0;
}

/* ---- vsnprintf minimal: %s %c %d %u %x %% dengan flag '-' '0' dan lebar ---- */
static int utoa_base(uint32_t v, int base, char *out) {
    char tmp[12]; int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v) { uint32_t d = v % (uint32_t)base; tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v /= (uint32_t)base; }
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    return n;
}

int kvsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    size_t n = 0;
#define PUT(ch) do { if (n + 1 < size) buf[n] = (ch); n++; } while (0)
    for (; *fmt; fmt++) {
        if (*fmt != '%') { PUT(*fmt); continue; }
        fmt++;
        if (!*fmt) break;
        int left = 0, zero = 0, plus = 0, width = 0;
        while (*fmt == '-' || *fmt == '0' || *fmt == '+') { if (*fmt == '-') left = 1; else if (*fmt == '+') plus = 1; else zero = 1; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') { width = width * 10 + (*fmt - '0'); fmt++; }

        char num[16]; const char *s = num; int len = 0, neg = 0, sign = 0;
        switch (*fmt) {
        case 's': s = va_arg(ap, const char *); if (!s) s = "(null)"; len = (int)strlen(s); zero = 0; break;
        case 'c': num[0] = (char)va_arg(ap, int); len = 1; zero = 0; break;
        case 'd': { int32_t v = va_arg(ap, int32_t); uint32_t u = v < 0 ? (uint32_t)0 - (uint32_t)v : (uint32_t)v;
                    neg = v < 0; sign = neg ? '-' : (plus ? '+' : 0); len = utoa_base(u, 10, num); break; }
        case 'u': len = utoa_base(va_arg(ap, uint32_t), 10, num); break;
        case 'x': len = utoa_base(va_arg(ap, uint32_t), 16, num); break;
        case '%': PUT('%'); continue;
        default:  PUT('%'); PUT(*fmt); continue;
        }
        int total = len + (sign ? 1 : 0);
        int pad = width > total ? width - total : 0;
        if (!left && !zero) while (pad--) PUT(' ');
        if (sign) PUT((char)sign);
        if (!left && zero) while (pad--) PUT('0');
        for (int i = 0; i < len; i++) PUT(s[i]);
        if (left) while (pad--) PUT(' ');
    }
    if (size) buf[n < size ? n : size - 1] = 0;
    return (int)n;
#undef PUT
}

int ksnprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int r = kvsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return r;
}
