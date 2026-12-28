/*
 * Text, memory and paths.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "wine.h"

void *memcpy(void *d, const void *s, size_t n)
{
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}

void *memmove(void *d, const void *s, size_t n)
{
    if ((uintptr_t)d - (uintptr_t)s >= n)
        return memcpy(d, s, n);
    char *to = d;
    const char *from = s;
    while (n--)
        to[n] = from[n];
    return d;
}

void *memset(void *d, int c, size_t n)
{
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    for (; n; n--, x++, y++)
        if (*x != *y)
            return *x - *y;
    return 0;
}

size_t str_len(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
size_t wstr_len(const wchar *s) { size_t n = 0; while (s[n]) n++; return n; }
int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

int str_cmp(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return (uint8_t)*a - (uint8_t)*b;
}

int str_icmp(const char *a, const char *b)
{
    while (*a && lower(*a) == lower(*b))
        a++, b++;
    return lower((uint8_t)*a) - lower((uint8_t)*b);
}

size_t to_utf8(char *out, size_t max, const wchar *s, size_t n)
{
    size_t used = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
        else if (c >= 0xD800 && c < 0xE000)
            c = 0xFFFD;                 /* half a character */
        int extra = c < 0x80 ? 0 : c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
        if (used + extra + 1 <= max) {
            static const uint8_t lead[4] = { 0, 0xC0, 0xE0, 0xF0 };
            out[used] = lead[extra] | c >> (6 * extra);
            for (int k = 1; k <= extra; k++)
                out[used + k] = 0x80 | (c >> (6 * (extra - k)) & 0x3F);
        } else {
            max = 0;                    /* only count from here on */
        }
        used += extra + 1;
    }
    return used;
}

size_t to_wide(wchar *out, size_t max, const char *s, size_t n)
{
    size_t used = 0;
    for (size_t i = 0; i < n;) {
        uint8_t b = s[i++];
        int extra = b < 0x80 ? 0 : b >= 0xC2 && b < 0xE0 ? 1 : b >= 0xE0 && b < 0xF0 ? 2 : b >= 0xF0 && b < 0xF5 ? 3 : -1;
        uint32_t c = extra <= 0 ? b : b & (0x3F >> extra);
        int k = 0;
        while (k < extra && i + k < n && ((uint8_t)s[i + k] & 0xC0) == 0x80)
            c = c << 6 | (s[i + k++] & 0x3F);
        static const uint32_t least[4] = { 0, 0x80, 0x800, 0x10000 };
        if (extra < 0 || k < extra || c < least[extra] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000))
            c = 0xFFFD;
        i += k;
        int units = c >= 0x10000 ? 2 : 1;
        if (used + units <= max) {
            if (units == 2) {
                out[used] = 0xD800 + ((c - 0x10000) >> 10);
                out[used + 1] = 0xDC00 + ((c - 0x10000) & 0x3FF);
            } else {
                out[used] = c;
            }
        } else {
            max = 0;
        }
        used += units;
    }
    return used;
}

char *utf8_of(const wchar *s)
{
    if (!s)
        return NULL;
    size_t n = wstr_len(s), size = to_utf8(NULL, 0, s, n);
    char *out = mem_alloc(size + 1);
    if (!out)
        die("out of memory");
    to_utf8(out, size, s, n);
    out[size] = '\0';
    return out;
}

wchar *wide_of(const char *s)
{
    if (!s)
        return NULL;
    size_t n = str_len(s), size = to_wide(NULL, 0, s, n);
    wchar *out = mem_alloc((size + 1) * 2);
    if (!out)
        die("out of memory");
    to_wide(out, size, s, n);
    out[size] = 0;
    return out;
}

/* ---- memory --------------------------------------------------------------
 * Blocks come in fixed sizes (four steps per power of two), and a freed one
 * waits in a list for the next request of its size.
 */

#define MAGIC 0xA11C0DE5u
#define FREED 0xF4EEF4EEu
struct block { size_t asked; uint32_t kind, magic; };
static struct block *freed[256];
static uint8_t *pool;
static size_t pool_left;

static size_t size_of(int kind)
{
    return kind < 4 ? (size_t)(kind + 1) * 16 : (size_t)(4 + kind % 4 + 1) << (kind / 4 + 3);
}

static int kind_for(size_t n)
{
    int kind = 0;
    while (size_of(kind) < n)
        kind++;
    return kind;
}

void *mem_alloc(size_t n)
{
    if (n > 1u << 30)
        return NULL;
    int kind = kind_for(n);
    struct block *b = freed[kind];
    if (b) {
        freed[kind] = *(struct block **)(b + 1);
    } else {
        size_t need = sizeof(*b) + size_of(kind);
        if (need > pool_left) {
            size_t more = need > 256 * 1024 ? need + 16 : 256 * 1024;
            uint8_t *p = sys_sbrk(more);
            if (!p)
                return NULL;
            if (!pool || p != pool + pool_left) {
                size_t skip = -(uintptr_t)p & 15;
                pool = p + skip;
                pool_left = more - skip;
            } else {
                pool_left += more;
            }
        }
        b = (struct block *)pool;
        pool += need;
        pool_left -= need;
    }
    b->asked = n;
    b->kind = kind;
    b->magic = MAGIC;
    return b + 1;
}

static struct block *block_of(void *p)
{
    struct block *b = (struct block *)p - 1;
    if ((uintptr_t)p & 15 || b->magic != MAGIC)
        die(b->magic == FREED ? "the program freed the same memory twice" : "the program damaged its memory");
    return b;
}

void *mem_zalloc(size_t n)
{
    void *p = mem_alloc(n);
    return p ? memset(p, 0, n) : NULL;
}

void mem_free(void *p)
{
    if (!p)
        return;
    struct block *b = block_of(p);
    b->magic = FREED;
    *(struct block **)p = freed[b->kind];
    freed[b->kind] = b;
}

size_t mem_size(void *p) { return block_of(p)->asked; }

void *mem_realloc(void *p, size_t n)
{
    if (!p)
        return mem_alloc(n);
    struct block *b = block_of(p);
    if (n <= size_of(b->kind)) {
        b->asked = n;
        return p;
    }
    void *q = mem_alloc(n);
    if (q) {
        memcpy(q, p, b->asked);
        mem_free(p);
    }
    return q;
}

#define MAX_REGIONS 1024
static struct { uintptr_t base; size_t size; bool used; } regions[MAX_REGIONS];
static int region_count;

void *pages_alloc(size_t n)
{
    if (!n || n > 0x50000000)
        return NULL;
    n = (n + 0xFFFF) & ~0xFFFFul;
    for (int i = 0; i < region_count; i++) {
        if (!regions[i].used && regions[i].size >= n && regions[i].size / 2 <= n) {
            regions[i].used = true;
            return memset((void *)regions[i].base, 0, regions[i].size);
        }
    }
    if (region_count == MAX_REGIONS)
        return NULL;
    uintptr_t now = (uintptr_t)sys_sbrk(0);
    size_t skip = -now & 0xFFFF;
    if (!sys_sbrk(skip + n))
        return NULL;
    regions[region_count].base = now + skip;
    regions[region_count].size = n;
    regions[region_count++].used = true;
    return memset((void *)(now + skip), 0, n);
}

bool pages_find(void *p, uintptr_t *base, size_t *size)
{
    for (int i = 0; i < region_count; i++) {
        if (regions[i].used && (uintptr_t)p - regions[i].base < regions[i].size) {
            *base = regions[i].base;
            *size = regions[i].size;
            return true;
        }
    }
    return false;
}

bool pages_free(void *p)
{
    for (int i = 0; i < region_count; i++) {
        if (regions[i].used && regions[i].base == (uintptr_t)p) {
            regions[i].used = false;
            return true;
        }
    }
    return false;
}

/* ---- paths --------------------------------------------------------------- */

bool path_in(char out[PATH_MAX], const char *win)
{
    size_t n = 0;
    if (!memcmp(win, "\\\\?\\", 4) || !memcmp(win, "\\\\.\\", 4))
        win += 4;
    if (lower(win[0]) >= 'a' && lower(win[0]) <= 'z' && win[1] == ':') {
        win += 2;
        if (*win != '\\' && *win != '/')
            out[n++] = '/';
    }
    for (; *win; win++) {
        char c = *win == '\\' ? '/' : *win;
        if (n && c == '/' && out[n - 1] == '/')
            continue;
        if (n + 1 >= PATH_MAX)
            return false;
        out[n++] = c;
    }
    while (n > 1 && out[n - 1] == '/')
        n--;
    out[n] = '\0';

    struct sys_stat st;
    if (!n || sys_stat(out, &st) == 0)
        return true;
    /* Not there. Look for the same name in other letters, one folder at a time. */
    for (size_t from = out[0] == '/', to; from < n; from = to + 1) {
        for (to = from; out[to] && out[to] != '/'; to++)
            ;
        char rest = out[to], folder[PATH_MAX];
        out[to] = '\0';
        if (sys_stat(out, &st) < 0) {
            memcpy(folder, out, from);
            folder[from] = '\0';
            if (!from)
                memcpy(folder, ".", 2);
            else if (from > 1)
                folder[from - 1] = '\0';
            struct sys_dirent d;
            for (uint32_t i = 0; sys_readdir(folder, i, &d) == 1; i++) {
                if (str_icmp(d.name, out + from) == 0) {
                    memcpy(out + from, d.name, to - from);
                    break;
                }
            }
        }
        out[to] = rest;
        if (!rest)
            break;
    }
    return true;
}

bool path_absolute(char out[PATH_MAX], const char *path)
{
    char all[2 * PATH_MAX];
    size_t n = 0;
    if (path[0] != '/') {
        int r = sys_getcwd(all, PATH_MAX);
        n = r > 0 ? str_len(all) : 0;
        all[n++] = '/';
    }
    if (str_len(path) >= PATH_MAX)
        return false;
    memcpy(all + n, path, str_len(path) + 1);
    n = 0;
    for (const char *s = all; *s;) {    /* leave out ".", ".." and doubled slashes */
        while (*s == '/')
            s++;
        size_t len = 0;
        while (s[len] && s[len] != '/')
            len++;
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            while (n && out[--n] != '/')
                ;
        } else if (len && !(len == 1 && s[0] == '.')) {
            if (n + len + 2 > PATH_MAX)
                return false;
            out[n++] = '/';
            memcpy(out + n, s, len);
            n += len;
        }
        s += len;
    }
    if (!n)
        out[n++] = '/';
    out[n] = '\0';
    return true;
}

void path_out(char *out, size_t max, const char *path)
{
    char full[PATH_MAX];
    if (!path_absolute(full, path))
        full[0] = '\0';
    size_t n = 0;
    for (const char *s = "C:"; *s && n + 1 < max; s++)
        out[n++] = *s;
    for (const char *s = full; *s && n + 1 < max; s++)
        out[n++] = *s == '/' ? '\\' : *s;
    if (max)
        out[n] = '\0';
}

bool wildcard(const char *p, const char *s)
{
    const char *star = NULL, *back = NULL;
    if (!str_cmp(p, "*.*"))
        return true;
    while (*s) {
        if (*p == '*') {
            star = p++;
            back = s;
        } else if (*p == '?' || (*p && lower(*p) == lower(*s))) {
            p++, s++;
        } else if (star) {
            p = star + 1;
            s = ++back;
        } else {
            return false;
        }
    }
    while (*p == '*')
        p++;
    return !*p;
}

int copy_file(const char *from, const char *to)
{
    static char buf[16384];
    int in = sys_open(from, O_RDONLY);
    if (in < 0)
        return in;
    int out = sys_open(to, O_WRONLY | O_CREAT | O_TRUNC), r = out;
    while (out >= 0 && (r = sys_read(in, buf, sizeof(buf))) > 0) {
        int w = sys_write(out, buf, r);
        if (w != r) {
            r = w < 0 ? w : -ENOSPC;
            break;
        }
    }
    sys_close(in);
    if (out >= 0)
        sys_close(out);
    return r;
}

_Noreturn void die(const char *f, ...)
{
    char line[512];
    size_t n = 0;
    va_list ap;
    va_start(ap, f);
    crt_flush_all();
    for (const char *s = "wine: "; *s; s++)
        line[n++] = *s;
    for (; *f && n < sizeof(line) - 24; f++) {
        if (*f != '%') {
            line[n++] = *f;
        } else if (*++f == 's') {
            for (const char *s = va_arg(ap, const char *); *s && n < sizeof(line) - 24; s++)
                line[n++] = *s;
        } else {
            unsigned base = *f == 'x' ? 16 : 10, v = va_arg(ap, unsigned), k = 0;
            char digits[12];
            do
                digits[k++] = "0123456789abcdef"[v % base];
            while (v /= base);
            while (k)
                line[n++] = digits[--k];
        }
    }
    line[n++] = '\n';
    sys_write(2, line, n);
    sys_exit(1);
}
