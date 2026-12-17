// subs_math.h - the maths the renderer needs, without libm (the PS5 module links no libm; menu_draw.h follows the same
// rule). sqrt / floor / ceil / fabs map to single instructions through compiler builtins; exp2 / log2 / pow / cos / acos
// / fmod are small double-precision implementations, accurate to < 1e-12 relative over the ranges used here (PQ
// curve, stb_truetype's cubic solver).
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <string.h>

namespace subs::m
{

inline double sqrt(double v)
{
    return __builtin_sqrt(v);
}
inline float sqrtf(float v)
{
    return __builtin_sqrtf(v);
}
inline double floor(double v)
{
    return __builtin_floor(v);
}
inline double ceil(double v)
{
    return __builtin_ceil(v);
}
inline double fabs(double v)
{
    return __builtin_fabs(v);
}
inline float clamp01(float v)
{
    return v < 0.f ? 0.f : v > 1.f ? 1.f : v;
}
inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}
inline float minf(float a, float b)
{
    return a < b ? a : b;
}
inline float maxf(float a, float b)
{
    return a > b ? a : b;
}
inline int mini(int a, int b)
{
    return a < b ? a : b;
}
inline int maxi(int a, int b)
{
    return a > b ? a : b;
}
inline int iround(float v)
{
    return (int)floor((double)v + 0.5);
}

// 2^x: x = n + f, f in [-0.5, 0.5], e^(f ln2) by its Taylor series (16 terms: < 1e-16 relative)
inline double exp2(double x)
{
    if (x < -1022.0)
        return 0.0;
    if (x > 1023.0)
        x = 1023.0;
    const double n = floor(x + 0.5);
    const double f = (x - n) * 0.69314718055994530942;
    double term = 1.0, sum = 1.0;
    for (int k = 1; k < 17; k++)
    {
        term *= f / (double)k;
        sum += term;
    }
    const uint64_t bits = (uint64_t)((int64_t)n + 1023) << 52;
    double scale;
    memcpy(&scale, &bits, 8);
    return sum * scale;
}

// log2(x), x > 0: x = m 2^e with m in [sqrt(1/2), sqrt(2)), ln m = 2 atanh((m - 1) / (m + 1)) by its series
inline double log2(double x)
{
    if (!(x > 0.0))
        return -1.0e300;
    uint64_t bits;
    memcpy(&bits, &x, 8);
    int e = (int)((bits >> 52) & 0x7FF);
    if (e == 0) // subnormal: renormalise
    {
        x *= 4503599627370496.0; // 2^52
        memcpy(&bits, &x, 8);
        e = (int)((bits >> 52) & 0x7FF) - 52;
    }
    e -= 1023;
    bits = (bits & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull;
    double mant;
    memcpy(&mant, &bits, 8);
    if (mant > 1.41421356237309504880)
        mant *= 0.5, e++;
    const double t = (mant - 1.0) / (mant + 1.0), t2 = t * t;
    double term = t, sum = 0.0;
    for (int k = 1; k < 40; k += 2)
    {
        sum += term / (double)k;
        term *= t2;
    }
    return (double)e + 2.0 * sum * 1.44269504088896340736;
}

inline double pow(double x, double y)
{
    if (y == 0.0)
        return 1.0;
    if (x == 0.0)
        return 0.0;
    if (x < 0.0) // integer powers of negative numbers only (stb_truetype's cubic solver uses cube roots via pow)
    {
        const double r = exp2(y * log2(-x));
        const double yi = floor(y);
        return yi == y ? (((int64_t)yi & 1) ? -r : r) : 0.0;
    }
    return exp2(y * log2(x));
}

inline double fmod(double x, double y)
{
    if (y == 0.0)
        return 0.0;
    const double q = x / y;
    const double t = q < 0.0 ? ceil(q) : floor(q);
    return x - t * y;
}

// cos by range reduction to [-pi/4, pi/4] and Taylor series
inline double cos(double x)
{
    const double PI = 3.14159265358979323846, HALF_PI = PI / 2.0;
    x = fabs(x);
    const double q = floor(x / HALF_PI + 0.5);
    const double r = x - q * HALF_PI;
    const double r2 = r * r;
    double c = 1.0, s = r, tc = 1.0, ts = r;
    for (int k = 1; k < 12; k++)
    {
        tc *= -r2 / (double)((2 * k - 1) * (2 * k));
        ts *= -r2 / (double)((2 * k) * (2 * k + 1));
        c += tc;
        s += ts;
    }
    switch ((int64_t)q & 3)
    {
    case 0:
        return c;
    case 1:
        return -s;
    case 2:
        return -c;
    default:
        return s;
    }
}

// acos by Newton iteration on cos(t) = x from a linear start (x in [-1, 1])
inline double acos(double x)
{
    if (x >= 1.0)
        return 0.0;
    if (x <= -1.0)
        return 3.14159265358979323846;
    double t = 1.57079632679489661923 - x * (1.0 + x * x * 0.1667); // asin series start
    for (int i = 0; i < 40; i++)
    {
        // sin(t) from cos(t - pi/2)
        const double f = cos(t) - x, d = -cos(t - 1.57079632679489661923);
        if (d == 0.0)
            break;
        const double nt = t - f / d;
        if (fabs(nt - t) < 1e-15)
        {
            t = nt;
            break;
        }
        t = nt < 0.0 ? 0.0 : nt > 3.14159265358979323846 ? 3.14159265358979323846 : nt;
    }
    return t;
}

// e^x for x <= 0 (soft shadows)
inline float expneg(float x)
{
    return (float)exp2((double)x * 1.44269504088896340736);
}

} // namespace subs::m
