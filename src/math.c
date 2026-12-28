/*
 * The C library's maths, worked out on the x87 with a few bits to spare.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "wine.h"

typedef long double real;

static bool finite(double x) { return x - x == 0; }
static real rint_(real x) { __asm__("frndint" : "+t"(x)); return x; }
static real log2_(real x) { real r; __asm__("fyl2x" : "=t"(r) : "0"(x), "u"(1.0L) : "st(1)"); return r; }
static real scale(real x, real e) { __asm__("fscale" : "+t"(x) : "u"(e)); return x; }
static real atan2_(real y, real x) { real r; __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)"); return r; }
static real sqrt_(real x) { __asm__("fsqrt" : "+t"(x)); return x; }
#define LOG2E 1.4426950408889634073599246810018921L
#define LN2   0.6931471805599453094172321214581766L
#define PI    3.1415926535897932384626433832795029L

static real exp2_(real x)               /* 2^x */
{
    if (x > 17000)
        return __builtin_infl();
    if (x < -17000)
        return 0;
    real whole = rint_(x), part = x - whole;
    __asm__("f2xm1" : "+t"(part));
    return scale(part + 1, whole);
}

static real down(real x) { real r = rint_(x); return r > x ? r - 1 : r; }
static double keep_sign(double r, double x) { return r == 0 ? __builtin_copysign(0, x) : r; }

static WIN double w_sqrt(double x) { return sqrt_(x); }
static WIN double w_fabs(double x) { return __builtin_fabs(x); }
static WIN double w_floor(double x) { return finite(x) ? keep_sign(down(x), x) : x; }
static WIN double w_ceil(double x) { return finite(x) ? keep_sign(-down(-(real)x), x) : x; }
static WIN double w_trunc(double x) { return x < 0 ? w_ceil(x) : w_floor(x); }
static WIN double w_round(double x) { return finite(x) ? keep_sign(x < 0 ? -down(0.5L - x) : down(x + 0.5L), x) : x; }
static WIN double w_rint(double x) { return finite(x) ? keep_sign(rint_(x), x) : x; }
static WIN int32_t w_lround(double x) { return w_round(x); }
static WIN int64_t w_llround(double x) { return w_round(x); }

/*
 * x less the nearest multiple of pi/2, whose number (mod 4) goes in *quarter.
 * Multiplying by enough bits of 2/pi keeps the answer exact for any x: the
 * processor's own pi has too few to get even sin(3.141592653589793) right.
 */
static real reduce(double x, int *quarter)
{
    static const uint64_t two_over_pi[20] = {   /* after a word of zeros */
        0x0000000000000000, 0xA2F9836E4E441529, 0xFC2757D1F534DDC0, 0xDB6295993C439041, 0xFE5163ABDEBBC561,
        0xB7246E3A424DD2E0, 0x06492EEA09D1921C, 0xFE1DEB1CB129A73E, 0xE88235F52EBB4484, 0xE99C7026B45F7E41,
        0x3991D639835339F4, 0x9C845F8BBDF9283B, 0x1FF897FFDE05980F, 0xEF2F118B5A0A6D1F, 0x6D367ECF27CB09B7,
        0x4F463F669E5FEA2D, 0x7527BAC7EBE5F17B, 0x3D0739F78A5292EA, 0x6BFB5FB11F8D5D08, 0x56033046FC7B6BAB };
    uint64_t bits, w[3], v[3];
    *quarter = 0;
    if (__builtin_fabs(x) < 0.785)
        return x;
    memcpy(&bits, &x, 8);
    uint64_t m = (bits & 0xFFFFFFFFFFFFF) | 1ull << 52;
    int first = (int)(bits >> 52 & 0x7FF) - 1075 - 2 + 64;     /* bits before this only add whole turns */
    for (int i = 0; i < 3; i++) {
        const uint64_t *t = &two_over_pi[first / 64 + i];
        w[i] = first % 64 ? t[0] << first % 64 | t[1] >> (64 - first % 64) : t[0];
    }
    unsigned __int128 p = (unsigned __int128)m * w[2];
    v[2] = p;
    p = (unsigned __int128)m * w[1] + (uint64_t)(p >> 64);
    v[1] = p;
    v[0] = m * w[0] + (uint64_t)(p >> 64);
    int q = v[0] >> 62;                 /* v is now x / (pi/2) mod 4, with 190 bits after the point */
    v[0] = v[0] << 2 | v[1] >> 62;
    v[1] = v[1] << 2 | v[2] >> 62;
    v[2] <<= 2;
    bool below = v[0] >> 63;
    if (below) {
        q++;
        for (int i = 0; i < 3; i++)
            v[i] = ~v[i];
    }
    real r = ((v[2] * 0x1p-64L + v[1]) * 0x1p-64L + v[0]) * 0x1p-64L * (PI / 2);
    bool minus = x < 0;
    *quarter = (minus ? -q : q) & 3;
    return below != minus ? -r : r;
}
static real sin_(real r) { __asm__("fsin" : "+t"(r)); return r; }
static real cos_(real r) { __asm__("fcos" : "+t"(r)); return r; }
static real turned(double x, int by)    /* sin(x + by * pi/2) */
{
    int q;
    real r = reduce(x, &q);
    q += by;
    r = q & 1 ? cos_(r) : sin_(r);
    return q & 2 ? -r : r;
}
static WIN double w_sin(double x) { return finite(x) ? (double)turned(x, 0) : x - x; }
static WIN double w_cos(double x) { return finite(x) ? (double)turned(x, 1) : x - x; }
static WIN double w_tan(double x) { return finite(x) ? (double)(turned(x, 0) / turned(x, 1)) : x - x; }
static WIN double w_atan(double x) { return atan2_(x, 1); }
static WIN double w_atan2(double y, double x) { return atan2_(y, x); }
static WIN double w_asin(double x) { return atan2_(x, sqrt_((1 - (real)x) * (1 + (real)x))); }
static WIN double w_acos(double x) { return atan2_(sqrt_((1 - (real)x) * (1 + (real)x)), x); }

static WIN double w_exp(double x)
{
    if (x != x)
        return x;
    if (x > 800 || x < -800)
        return x > 0 ? __builtin_inf() : 0;
    real whole = rint_(x * LOG2E);      /* taking ln 2 off in two steps keeps every bit */
    real part = (x - whole * 0.693147180369123816490L) - whole * 1.90821492927058770002e-10L;
    return scale(exp2_(part * LOG2E), whole);
}
static WIN double w_exp2(double x) { return x != x ? x : (double)exp2_(x); }
static real logs(double x, real unit)
{
    if (x == 0)
        return -__builtin_infl();
    if (x < 0 || x != x)
        return __builtin_nanl("");
    return log2_(x) * unit;
}
static WIN double w_log(double x) { return logs(x, LN2); }
static WIN double w_log2(double x) { return logs(x, 1); }
static WIN double w_log10(double x) { return logs(x, 0.3010299956639811952137388947244930L); }
static WIN double w_log1p(double x)
{
    if (__builtin_fabs(x) >= 0.25 || x != x)
        return x < -1 ? __builtin_nan("") : x == -1 ? -__builtin_inf() : x != x ? x : (double)(log2_(1 + (real)x) * LN2);
    real r;
    __asm__("fyl2xp1" : "=t"(r) : "0"((real)x), "u"(LN2) : "st(1)");
    return r;
}
static real em1(real x) { return __builtin_fabsl(x) < 1e-3L ? x + x * x / 2 + x * x * x / 6 + x * x * x * x / 24 + x * x * x * x * x / 120 : exp2_(x * LOG2E) - 1; }
static WIN double w_expm1(double x) { return x != x ? x : keep_sign(em1(x), x); }
static WIN double w_sinh(double x) { real a = em1(__builtin_fabs(x)); return finite(x) ? __builtin_copysign((a + (a > 1e30L ? 0 : a / (a + 1))) / 2, x) : x; }
static WIN double w_cosh(double x) { real a = exp2_(__builtin_fabs(x) * LOG2E); return x != x ? x : (double)((a + 1 / a) / 2); }
static WIN double w_tanh(double x)
{
    real a = em1(2 * (real)__builtin_fabs(x));
    return x != x ? x : __builtin_copysign(__builtin_fabs(x) > 30 ? 1 : (double)(a / (a + 2)), x);
}

static WIN double w_pow(double x, double y)
{
    if (y == 0 || x == 1)
        return 1;
    if (x != x || y != y)
        return x + y;
    bool whole = !finite(y) || __builtin_fabs(y) >= 9007199254740992.0 || down(y) == y;
    bool odd = finite(y) && __builtin_fabs(y) < 9007199254740992.0 && whole && (int64_t)y & 1;
    double a = __builtin_fabs(x), r;
    if (!finite(y))
        return a == 1 ? 1 : (a > 1) == (y > 0) ? __builtin_inf() : 0;
    if (a == 0 || !finite(a))
        r = (a == 0) == (y > 0) ? 0 : __builtin_inf();
    else if (x < 0 && !whole)
        return __builtin_nan("");
    else if (whole && __builtin_fabs(y) <= 64) {
        real v = 1, b = a;
        for (int n = y < 0 ? -y : y; n; n >>= 1, b *= b)
            if (n & 1)
                v *= b;
        r = y < 0 ? 1 / v : v;
    } else {
        r = exp2_(y * log2_(a));
    }
    return (x < 0 || (x == 0 && __builtin_signbit(x))) && odd ? -r : r;
}

static WIN double w_fmod(double x, double y)
{
    if (!finite(x) || y == 0 || y != y)
        return __builtin_nan("");
    if (!finite(y))
        return x;
    real r = x;
    uint16_t status;
    do
        __asm__("fprem; fnstsw %1" : "+t"(r), "=a"(status) : "u"((real)y));
    while (status & 0x400);
    return keep_sign(r, x);
}
static WIN double w_modf(double x, double *whole)
{
    *whole = finite(x) ? w_trunc(x) : x;
    return keep_sign(finite(x) ? x - *whole : 0, x);
}
static WIN double w_frexp(double x, int *e)
{
    *e = 0;
    if (x == 0 || !finite(x))
        return x;
    real m = x, ex;
    __asm__("fxtract" : "=t"(m), "=u"(ex) : "0"(m));
    *e = (int)ex + 1;
    return m / 2;
}
static WIN double w_ldexp(double x, int e) { return finite(x) ? (double)scale(x, e > 5000 ? 5000 : e < -5000 ? -5000 : e) : x; }
static WIN double w_hypot(double x, double y) { return finite(x) || x != x ? finite(y) || y != y ? (double)sqrt_((real)x * x + (real)y * y) : __builtin_inf() : __builtin_inf(); }
static WIN double w_cbrt(double x)
{
    if (x == 0 || !finite(x))
        return x;
    real r = exp2_(log2_(__builtin_fabs(x)) / 3);
    r = r - (r * r * r - __builtin_fabs(x)) / (3 * r * r);
    return x < 0 ? -r : r;
}
static WIN double w_copysign(double x, double y) { return __builtin_copysign(x, y); }
static WIN double w_fmax(double x, double y) { return x != x ? y : y != y ? x : x > y ? x : y; }
static WIN double w_fmin(double x, double y) { return x != x ? y : y != y ? x : x < y ? x : y; }
static WIN int w_isnan(double x) { return x != x; }
static WIN int w_finite(double x) { return finite(x); }
static WIN int w_fpclass(double x) { return x != x ? 2 : !finite(x) ? x < 0 ? 4 : 0x200 : x == 0 ? __builtin_signbit(x) ? 0x20 : 0x40 : x < 0 ? 8 : 0x100; }
static WIN int16_t w_dclass(double x) { return x != x ? 2 : !finite(x) ? 1 : x == 0 ? 0 : __builtin_fabs(x) < 2.2250738585072014e-308 ? -2 : -1; }

#define SINGLE(name) static WIN float w_##name##f(float x) { return w_##name(x); }
SINGLE(sqrt) SINGLE(fabs) SINGLE(floor) SINGLE(ceil) SINGLE(trunc) SINGLE(round) SINGLE(sin) SINGLE(cos) SINGLE(tan) SINGLE(asin)
SINGLE(acos) SINGLE(atan) SINGLE(exp) SINGLE(exp2) SINGLE(log) SINGLE(log2) SINGLE(log10) SINGLE(sinh) SINGLE(cosh) SINGLE(tanh)
static WIN float w_powf(float x, float y) { return w_pow(x, y); }
static WIN float w_atan2f(float x, float y) { return w_atan2(x, y); }
static WIN float w_fmodf(float x, float y) { return w_fmod(x, y); }
static WIN float w_hypotf(float x, float y) { return w_hypot(x, y); }

#define F(name) { #name, w_##name }
#define FF(name) F(name), F(name##f)
const struct function math_functions[] = {
    FF(sqrt), FF(fabs), FF(floor), FF(ceil), FF(trunc), FF(round), F(rint), { "nearbyint", w_rint }, F(lround), F(llround),
    { "lrint", w_lround }, FF(sin), FF(cos), FF(tan), FF(asin), FF(acos), FF(atan), FF(atan2), FF(exp), FF(exp2), FF(log),
    FF(log2), FF(log10), F(log1p), F(expm1), FF(sinh), FF(cosh), FF(tanh), FF(pow), FF(fmod), F(modf), F(frexp), F(ldexp),
    FF(hypot), { "_hypot", w_hypot }, F(cbrt), F(copysign), { "_copysign", w_copysign }, F(fmax), F(fmin),
    { "_isnan", w_isnan }, { "_finite", w_finite }, { "_fpclass", w_fpclass }, { "_dclass", w_dclass },
    { NULL, NULL },
};
