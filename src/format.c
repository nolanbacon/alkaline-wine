/*
 * printf and scanf, the way Microsoft's C library does them.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "wine.h"

static void put(struct sink *s, const char *text, size_t n)
{
    s->put(s, text, n);
    s->count += n;
}

static void pad(struct sink *s, char c, int n)
{
    char run[32];
    memset(run, c, sizeof(run));
    for (; n > 0; n -= sizeof(run))
        put(s, run, n < (int)sizeof(run) ? (size_t)n : sizeof(run));
}

/* ---- floating point: every digit is worked out exactly -------------------- */

#define BILLION 1000000000u
#define MAX_DIGITS 1500

/* The decimal digits of |v|, starting with a 0. *point: how many are before the decimal point. */
static int digits_of(double v, char *out, int *point)
{
    union { double d; uint64_t u; } x = { v };
    uint64_t m = x.u & 0xFFFFFFFFFFFFFull;
    int e = x.u >> 52 & 0x7FF;
    if (e)
        m |= 1ull << 52;
    else
        e = 1;
    e -= 1075;                          /* v = m * 2^e */

    uint32_t whole[36] = { 0 }, part[36] = { 0 };       /* before the point; after it, part[0] lowest */
    if (e >= 0) {
        whole[e / 32] = m << e % 32;
        whole[e / 32 + 1] = (m << e % 32) >> 32;
        if (e % 32)
            whole[e / 32 + 2] = m >> (64 - e % 32);
    } else {
        int down = -e;                  /* up to 1074 */
        if (down < 64) {
            whole[0] = m >> down;
            whole[1] = m >> down >> 32;
        }
        /* part is a fraction of 36 * 32 = 1152 bits */
        for (int bit = 0; bit < 53 && bit < down; bit++)
            if (m >> bit & 1)
                part[(1152 - down + bit) / 32] |= 1u << (1152 - down + bit) % 32;
    }

    uint32_t groups[40];                /* of nine digits, lowest first */
    int n = 0, count = 0;
    for (;;) {
        uint64_t left = 0;
        bool any = false;
        for (int i = 35; i >= 0; i--) {
            left = left << 32 | whole[i];
            whole[i] = left / BILLION;
            left %= BILLION;
            any |= whole[i] != 0;
        }
        groups[count++] = left;
        if (!any)
            break;
    }
    out[n++] = 0;
    while (count--) {
        for (uint32_t unit = BILLION / 10; unit; unit /= 10)
            out[n++] = groups[count] / unit % 10;
    }
    *point = n;
    for (;;) {
        uint64_t carry = 0;
        bool any = false;
        for (int i = 0; i < 36; i++)
            any |= part[i] != 0;
        if (!any || n + 9 > MAX_DIGITS)
            break;
        for (int i = 0; i < 36; i++) {
            carry += (uint64_t)part[i] * BILLION;
            part[i] = carry;
            carry >>= 32;
        }
        for (uint32_t unit = BILLION / 10; unit; unit /= 10)
            out[n++] = carry / unit % 10;
    }
    return n;
}

/* Keep the first `keep` digits, rounding (a tie goes to the even neighbour). */
static void round_digits(char *d, int n, int keep)
{
    if (keep >= n || keep < 1)
        return;
    bool up = d[keep] > 5;
    if (d[keep] == 5) {
        for (int i = keep + 1; i < n && !up; i++)
            up = d[i] != 0;
        up |= d[keep - 1] & 1;
    }
    memset(d + keep, 0, n - keep);
    for (int i = keep - 1; up && i >= 0; i--) {
        up = d[i] == 9;
        d[i] = up ? 0 : d[i] + 1;
    }
}

/* Writes |v|; out must hold prec + 400 characters. */
static int float_text(char *out, double v, char conv, int prec, bool alt, int exp_digits)
{
    static char d[MAX_DIGITS + 16];
    int point, n = digits_of(v, d, &point), len = 0;
    char kind = conv | 32;
    int first = 0;
    while (first < n && !d[first])
        first++;
    bool zero = first == n;
    bool strip = false;
    if (kind == 'g') {
        prec = prec ? prec : 1;
        if (!zero) {
            round_digits(d, n, first + prec);
            if (first && d[first - 1])
                first--;                /* 9.99 became 10.0 */
        }
        int x = zero ? 0 : point - 1 - first;
        strip = !alt;
        if (x < -4 || x >= prec) {
            kind = 'e';
            prec--;
        } else {
            kind = 'f';
            prec -= 1 + x;
        }
    } else if (kind == 'e') {
        if (!zero) {
            round_digits(d, n, first + prec + 1);
            if (first && d[first - 1])
                first--;
        }
    } else {
        round_digits(d, n, point + prec);
    }
#define DIGIT(i) ((i) >= 0 && (i) < n ? '0' + d[i] : '0')
    int start, x = 0;
    if (kind == 'e') {
        start = zero ? point : first;
        x = zero ? 0 : point - 1 - first;
        out[len++] = DIGIT(start);
        start++;
    } else {
        int i = 0;
        while (i < point - 1 && !d[i])
            i++;
        for (; i < point; i++)
            out[len++] = DIGIT(i);
        start = point;
    }
    if (prec > 0 || alt)
        out[len++] = '.';
    for (int i = 0; i < prec; i++)
        out[len++] = DIGIT(start + i);
    if (strip && prec > 0) {
        while (out[len - 1] == '0')
            len--;
        if (out[len - 1] == '.')
            len--;
    }
    if (kind == 'e') {
        out[len++] = conv >= 'a' ? 'e' : 'E';
        out[len++] = x < 0 ? '-' : '+';
        x = x < 0 ? -x : x;
        if (exp_digits > 2 || x > 99)
            out[len++] = '0' + x / 100;
        out[len++] = '0' + x / 10 % 10;
        out[len++] = '0' + x % 10;
    }
    return len;
}

static int hex_float(char *out, double v, bool upper, int prec)
{
    union { double d; uint64_t u; } x = { v };
    uint64_t m = x.u & 0xFFFFFFFFFFFFFull;
    int e = x.u >> 52 & 0x7FF, len = 0;
    const char *hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    m |= e ? 1ull << 52 : 0;
    e = e ? e - 1023 : m ? -1022 : 0;
    if (prec >= 0 && prec < 13) {
        uint64_t unit = 1ull << (52 - 4 * prec), low = m & (unit - 1);
        m -= low;
        if (low > unit / 2 || (low == unit / 2 && m & unit))
            m += unit;
    }
    prec = prec < 0 ? 13 : prec;
    out[len++] = '0';
    out[len++] = upper ? 'X' : 'x';
    out[len++] = hex[m >> 52];
    if (prec)
        out[len++] = '.';
    for (int i = 0; i < prec; i++)
        out[len++] = i < 13 ? hex[m >> (48 - 4 * i) & 15] : '0';
    out[len++] = upper ? 'P' : 'p';
    out[len++] = e < 0 ? '-' : '+';
    e = e < 0 ? -e : e;
    char d[5];
    int k = 0;
    do
        d[k++] = '0' + e % 10;
    while (e /= 10);
    while (k)
        out[len++] = d[--k];
    return len;
}

/* ---- printf -------------------------------------------------------------- */

int format(struct sink *s, int flags, const char *f, win_va args)
{
    win_va ap;
    __builtin_ms_va_copy(ap, args);
    s->count = 0;
    while (*f) {
        const char *run = f;
        while (*f && *f != '%')
            f++;
        if (f > run)
            put(s, run, f - run);
        if (!*f)
            break;
        f++;

        bool left = false, plus = false, space = false, alt = false, zero = false;
        for (;; f++) {
            if (*f == '-') left = true;
            else if (*f == '+') plus = true;
            else if (*f == ' ') space = true;
            else if (*f == '#') alt = true;
            else if (*f == '0') zero = true;
            else break;
        }
        int64_t width = 0, prec = -1;
        if (*f == '*') {
            width = __builtin_va_arg(ap, int);
            if (width < 0) {
                left = true;
                width = -width;
            }
            f++;
        } else {
            for (; *f >= '0' && *f <= '9'; f++)
                width = width < 100000 ? width * 10 + *f - '0' : width;
        }
        if (*f == '.') {
            prec = 0;
            if (*++f == '*') {
                prec = __builtin_va_arg(ap, int);
                f++;
            } else {
                for (; *f >= '0' && *f <= '9'; f++)
                    prec = prec < 100000 ? prec * 10 + *f - '0' : prec;
            }
        }
        int bytes = 4;
        bool wide = false, narrow = false;
        for (;; f++) {                  /* long is 4 bytes on Windows */
            if (*f == 'h') { bytes = bytes == 2 ? 1 : 2; narrow = true; }
            else if (*f == 'l') { if (f[1] == 'l') { bytes = 8; f++; } wide = true; }
            else if (*f == 'w') wide = true;
            else if (*f == 'I' && f[1] == '6' && f[2] == '4') { bytes = 8; f += 2; }
            else if (*f == 'I' && f[1] == '3' && f[2] == '2') f += 2;
            else if (*f == 'I' || *f == 'z' || *f == 't' || *f == 'j') bytes = 8;
            else if (*f != 'L') break;
        }

        char small[80], *body = small, prefix[4], *made = NULL;
        int len = 0, plen = 0, zeros = 0;
        char c = *f;
        if (!c)
            break;
        f++;
        switch (c) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
            uint64_t v = __builtin_va_arg(ap, uint64_t);
            if (c == 'p') {
                bytes = 8;
                prec = 16;
            }
            int unused = 64 - 8 * bytes;
            if (c == 'd' || c == 'i') {
                int64_t n = (int64_t)(v << unused) >> unused;
                if (n < 0 || plus || space)
                    prefix[plen++] = n < 0 ? '-' : plus ? '+' : ' ';
                v = n < 0 ? -(uint64_t)n : (uint64_t)n;
            } else {
                v = v << unused >> unused;
            }
            unsigned base = c == 'x' || c == 'X' || c == 'p' ? 16 : c == 'o' ? 8 : 10;
            const char *set = c == 'x' ? "0123456789abcdef" : "0123456789ABCDEF";
            if (alt && base == 16 && v && c != 'p') {
                prefix[plen++] = '0';
                prefix[plen++] = c;
            }
            int at = sizeof(small);
            for (; v; v /= base)
                small[--at] = set[v % base];
            body = small + at;
            len = sizeof(small) - at;
            if (prec < 0)
                zeros = zero && !left ? (int)width - plen - len : 0;
            if (alt && base == 8 && zeros <= 0 && prec <= len)
                prec = len + 1;
            if (zeros < (prec < 0 ? 1 : prec) - len)
                zeros = (prec < 0 ? 1 : prec) - len;
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            union { double d; uint64_t u; } v;
            v.d = __builtin_va_arg(ap, double);
            if (v.u >> 63 || plus || space)
                prefix[plen++] = v.u >> 63 ? '-' : plus ? '+' : ' ';
            if ((v.u >> 52 & 0x7FF) == 0x7FF) {
                bool upper = c < 'a';
                body = v.u << 12 ? upper ? "NAN" : "nan" : upper ? "INF" : "inf";
                len = 3;
                break;
            }
            v.u &= ~(1ull << 63);
            body = made = mem_alloc((prec > 0 ? prec : 6) + 400);
            if (!made)
                die("out of memory");
            len = (c | 32) == 'a' ? hex_float(made, v.d, c == 'A', prec)
                                  : float_text(made, v.d, c, prec < 0 ? 6 : prec, alt, flags & FMT_SHORT_EXP ? 2 : 3);
            zeros = zero && !left ? (int)width - plen - len : 0;
            break;
        }
        case 'c': case 'C': {
            unsigned v = __builtin_va_arg(ap, unsigned);
            bool w = narrow ? false : wide || (c == 'c') == !!(flags & FMT_WIDE);
            small[0] = v;
            len = w ? (int)to_utf8(small, sizeof(small), &(wchar){ v }, 1) : 1;
            break;
        }
        case 's': case 'S': {
            void *p = __builtin_va_arg(ap, void *);
            bool w = narrow ? false : wide || (c == 's') == !!(flags & FMT_WIDE);
            if (!p) {
                body = "(null)";
                len = prec >= 0 && prec < 6 ? prec : 6;
            } else if (w) {
                size_t n = 0;
                while ((prec < 0 || (int64_t)n < prec) && ((wchar *)p)[n])
                    n++;
                len = to_utf8(NULL, 0, p, n);
                body = made = mem_alloc(len + 1);
                if (!made)
                    die("out of memory");
                to_utf8(made, len, p, n);
            } else {
                body = p;
                while ((prec < 0 || len < prec) && body[len])
                    len++;
            }
            break;
        }
        case 'n':                       /* switched off on Windows too */
            (void)__builtin_va_arg(ap, void *);
            continue;
        default:                        /* % itself, or nothing we know */
            small[0] = c;
            len = 1;
            break;
        }
        zeros = zeros < 0 ? 0 : zeros;
        int fill = (int)width - plen - zeros - len;
        if (!left)
            pad(s, ' ', fill);
        put(s, prefix, plen);
        pad(s, '0', zeros);
        put(s, body, len);
        if (left)
            pad(s, ' ', fill);
        mem_free(made);
    }
    __builtin_ms_va_end(ap);
    return s->count;
}

/* ---- reading numbers ----------------------------------------------------- */

static long double power10(int e)
{
    long double r = 1, b = 10;
    for (int n = e < 0 ? -e : e; n; n >>= 1, b *= b)
        if (n & 1)
            r *= b;
    return r;
}

#define BIG 80                          /* 32-bit words: room for 10^400 and more */

static void big_times(uint32_t *b, uint32_t by)
{
    uint64_t carry = 0;
    for (int i = 0; i < BIG; i++) {
        carry += (uint64_t)b[i] * by;
        b[i] = carry;
        carry >>= 32;
    }
}

/* Is m * 10^e more (1), less (-1) or the same as h? */
static int compare_exactly(uint64_t m, int e, long double h)
{
    uint32_t a[BIG] = { m, m >> 32 }, b[BIG];
    union { long double v; struct { uint64_t m; uint16_t e; } p; } u = { .v = h };
    memset(b, 0, sizeof(b));
    b[0] = u.p.m;
    b[1] = u.p.m >> 32;
    int two = (u.p.e & 0x7FFF) - 16383 - 63;
    for (int i = e < 0 ? -e : e; i; i--)
        big_times(e < 0 ? b : a, 10);
    for (int i = two < 0 ? -two : two; i > 0; i -= 31)
        big_times(two < 0 ? a : b, i < 31 ? 1u << i : 1u << 31);
    for (int i = BIG - 1; i >= 0; i--)
        if (a[i] != b[i])
            return a[i] > b[i] ? 1 : -1;
    return 0;
}

/* The nearest double to m * 10^e, given r, which is nearly that. */
static double nearest(uint64_t m, int e, bool more, long double r)
{
    union { double d; uint64_t u; } v = { .d = r }, w;
    if (r == v.d || v.d - v.d != 0)
        return v.d;
    w.u = r > v.d ? v.u + 1 : v.u - 1;
    if (w.d - w.d != 0)
        return v.d;
    long double half = ((long double)v.d + w.d) / 2, off = r > half ? r - half : half - r;
    if (off > r * 0x1p-58L)
        return v.d;                     /* not close enough to the middle to matter */
    int c = compare_exactly(m, e, half);
    bool up = c > 0 || (c == 0 && (more || (v.u & 1) == (v.d < w.d)));
    return up == (v.d < w.d) ? w.d : v.d;
}

double parse_double(const char *s, char **end)
{
    const char *p = s;
    while (*p == ' ' || (*p >= '\t' && *p <= '\r'))
        p++;
    bool minus = *p == '-';
    if (*p == '-' || *p == '+')
        p++;
    double v = 0;
    if (lower(p[0]) == 'i' && lower(p[1]) == 'n' && lower(p[2]) == 'f') {
        p += 3;
        v = __builtin_inf();
        if (!memcmp(p, "inity", 5))
            p += 5;
    } else if (lower(p[0]) == 'n' && lower(p[1]) == 'a' && lower(p[2]) == 'n') {
        p += 3;
        v = __builtin_nan("");
    } else {
        bool hex = p[0] == '0' && lower(p[1]) == 'x', any = false, point = false;
        bool more = false;              /* digits beyond the ones in m */
        uint64_t m = 0;
        int e = 0;
        if (hex)
            p += 2;
        for (;; p++) {
            int c = lower(*p), d = c >= '0' && c <= '9' ? c - '0' : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (c == '.' && !point) {
                point = true;
                continue;
            }
            if (d < 0)
                break;
            any = true;
            if (m < (hex ? 1ull << 59 : 1000000000000000000ull)) {
                m = m * (hex ? 16 : 10) + d;
                e -= point ? hex ? 4 : 1 : 0;
            } else {
                more |= d != 0;
                e += point ? 0 : hex ? 4 : 1;
            }
        }
        if (!any) {
            if (end)
                *end = (char *)(hex ? p - 1 : s);
            return 0;
        }
        if (lower(*p) == (hex ? 'p' : 'e')) {
            const char *q = p + 1;
            bool down = *q == '-';
            if (*q == '-' || *q == '+')
                q++;
            if (*q >= '0' && *q <= '9') {
                int x = 0;
                for (; *q >= '0' && *q <= '9'; q++)
                    x = x < 100000 ? x * 10 + *q - '0' : x;
                e += down ? -x : x;
                p = q;
            }
        }
        long double r = m;
        if (m && hex) {
            for (; e > 0 && r < 1e4000L; e--)
                r *= 2;
            for (; e < 0 && r > 1e-4000L; e++)
                r /= 2;
        } else if (m) {
            e = e > 5000 ? 5000 : e < -5000 ? -5000 : e;
            r = e < 0 ? r / power10(e) : r * power10(e);
        }
        v = m && !hex && e > -400 && e < 330 ? nearest(m, e, more, r) : (double)r;
    }
    if (end)
        *end = (char *)p;
    return minus ? -v : v;
}

static int next(struct source *s)
{
    int c = s->get(s);
    if (c >= 0)
        s->count++;
    return c;
}

static void back(struct source *s, int c)
{
    if (c >= 0) {
        s->unget(s, c);
        s->count--;
    }
}

static bool is_space(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

int scan(struct source *s, bool wide_format, const char *f, win_va args)
{
    win_va ap;
    __builtin_ms_va_copy(ap, args);
    int done = 0, c = 0;
    s->count = 0;
    for (; *f; f++) {
        if (is_space(*f)) {
            while (is_space(c = next(s)))
                ;
            back(s, c);
            continue;
        }
        if (*f != '%' || f[1] == '%') {
            f += *f == '%';
            c = next(s);
            if (c != (uint8_t)*f) {
                back(s, c);
                break;
            }
            continue;
        }
        f++;
        bool skip = *f == '*', wide = wide_format, any = false;
        f += skip;
        int width = 0, bytes = 4;
        for (; *f >= '0' && *f <= '9'; f++)
            width = width < 100000 ? width * 10 + *f - '0' : width;
        for (;; f++) {
            if (*f == 'h') { bytes = bytes == 2 ? 1 : 2; wide = false; }
            else if (*f == 'l') { if (f[1] == 'l') f++; else wide = true; bytes = bytes == 5 || f[-1] == 'l' ? 8 : 5; }
            else if (*f == 'I' && f[1] == '6') { bytes = 8; f += 2; }
            else if (*f == 'z' || *f == 'j' || *f == 't' || *f == 'I') bytes = 8;
            else if (*f == 'L') bytes = 8;
            else break;
        }
        char kind = *f;
        if (!kind)
            break;
        if (kind == 'n') {
            if (!skip)
                *__builtin_va_arg(ap, int *) = s->count;
            continue;
        }
        if (kind != 'c' && kind != '[') {
            while (is_space(c = next(s)))
                ;
            back(s, c);
        }
        if (kind == 's' || kind == 'c' || kind == '[') {
            bool set[256];
            memset(set, kind != '[', sizeof(set));
            if (kind == 's')
                for (int i = 0; i < 256; i++)
                    set[i] = !is_space(i);
            if (kind == '[') {
                bool not = *++f == '^';
                f += not;
                const char *from = f;
                for (; *f && (*f != ']' || f == from); f++) {
                    if (f[1] == '-' && f[2] && f[2] != ']') {
                        for (int i = (uint8_t)*f; i <= (uint8_t)f[2]; i++)
                            set[i] = true;
                        f += 2;
                    } else {
                        set[(uint8_t)*f] = true;
                    }
                }
                for (int i = 0; not && i < 256; i++)
                    set[i] = !set[i];
                if (!*f)
                    break;
            }
            if (!width)
                width = kind == 'c' ? 1 : INT32_MAX;
            void *to = skip ? NULL : __builtin_va_arg(ap, void *);
            int n = 0;
            while (n < width && (c = next(s)) >= 0) {
                if (!set[c]) {
                    back(s, c);
                    break;
                }
                if (to && wide)
                    ((wchar *)to)[n] = c;
                else if (to)
                    ((char *)to)[n] = c;
                n++;
            }
            if (!n || (kind == 'c' && n < width))
                break;
            if (to && kind != 'c') {
                if (wide)
                    ((wchar *)to)[n] = 0;
                else
                    ((char *)to)[n] = 0;
            }
            done += !skip;
            continue;
        }

        char text[128];
        int n = 0, max = width && width < 127 ? width : 127;
        if (kind == 'e' || kind == 'f' || kind == 'g' || kind == 'E' || kind == 'G' || kind == 'a') {
            bool exp = false, point = false, digit = false;
            while (n < max && (c = next(s)) >= 0) {
                bool sign = (c == '-' || c == '+') && (n == 0 || lower(text[n - 1]) == 'e');
                bool letter = !exp && digit && lower(c) == 'e';
                bool dot = !exp && !point && c == '.';
                if (!sign && !letter && !dot && !(c >= '0' && c <= '9')) {
                    back(s, c);
                    break;
                }
                exp |= letter;
                point |= dot;
                digit |= c >= '0' && c <= '9';
                text[n++] = c;
            }
            text[n] = '\0';
            if (!digit)
                break;
            double v = parse_double(text, NULL);
            if (!skip) {
                if (bytes == 4)
                    *__builtin_va_arg(ap, float *) = v;
                else
                    *__builtin_va_arg(ap, double *) = v;
                done++;
            }
            continue;
        }

        unsigned base = kind == 'x' || kind == 'X' || kind == 'p' ? 16 : kind == 'o' ? 8 : kind == 'i' ? 0 : 10;
        if (kind != 'd' && kind != 'i' && kind != 'u' && base == 10)
            break;
        uint64_t v = 0;
        bool minus = false;
        c = next(s);
        if (c == '-' || c == '+') {
            minus = c == '-';
            n++;
            c = next(s);
        }
        if (c == '0' && base != 10 && base != 8 && n < max) {
            any = true;
            n++;
            c = next(s);
            if (lower(c) == 'x' && n < max) {
                base = 16;
                n++;
                c = next(s);
            } else if (!base) {
                base = 8;
            }
        }
        base = base ? base : 10;
        for (; c >= 0; c = next(s), n++) {
            int d = c >= '0' && c <= '9' ? c - '0' : lower(c) >= 'a' && lower(c) <= 'f' ? lower(c) - 'a' + 10 : 99;
            if ((unsigned)d >= base || n >= max)
                break;
            v = v * base + d;
            any = true;
        }
        back(s, c);
        if (!any)
            break;
        v = minus ? -v : v;
        if (!skip) {
            void *to = __builtin_va_arg(ap, void *);
            if (kind == 'p' || bytes == 8)
                *(uint64_t *)to = v;
            else
                memcpy(to, &v, bytes == 5 ? 4 : bytes);
            done++;
        }
    }
    __builtin_ms_va_end(ap);
    return done || c >= 0 ? done : -1;
}
