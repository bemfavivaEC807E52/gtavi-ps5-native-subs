// png_write.h - a small PNG writer for the host preview (RGB8, adaptive row filters, zlib with fixed-Huffman LZ77).
// Host-only test code.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace pngw
{

inline uint32_t crc32(const uint8_t *p, size_t n, uint32_t c = 0)
{
    static uint32_t table[256];
    static bool init = false;
    if (!init)
    {
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t v = i;
            for (int k = 0; k < 8; k++)
                v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            table[i] = v;
        }
        init = true;
    }
    c = ~c;
    while (n--)
        c = table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}

struct BitWriter
{
    std::vector<uint8_t> &out;
    uint32_t acc = 0;
    int nbits = 0;
    void put(uint32_t v, int n) // LSB first
    {
        acc |= v << nbits;
        nbits += n;
        while (nbits >= 8)
        {
            out.push_back((uint8_t)acc);
            acc >>= 8;
            nbits -= 8;
        }
    }
    void put_rev(uint32_t code, int n) // a Huffman code, MSB first
    {
        uint32_t r = 0;
        for (int i = 0; i < n; i++)
            r |= ((code >> i) & 1u) << (n - 1 - i);
        put(r, n);
    }
    void flush()
    {
        if (nbits > 0)
            out.push_back((uint8_t)acc);
        acc = 0, nbits = 0;
    }
};

inline void put_lit(BitWriter &bw, uint32_t v)
{
    if (v < 144)
        bw.put_rev(0x30 + v, 8);
    else if (v < 256)
        bw.put_rev(0x190 + (v - 144), 9);
    else if (v < 280)
        bw.put_rev(v - 256, 7);
    else
        bw.put_rev(0xC0 + (v - 280), 8);
}

inline void deflate_fixed(const uint8_t *d, size_t n, std::vector<uint8_t> &out)
{
    static const uint16_t lbase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                       31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dbase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                       193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    BitWriter bw{out};
    bw.put(1, 1); // final block
    bw.put(1, 2); // fixed Huffman
    const int HB = 16;
    std::vector<int32_t> head(1 << HB, -1), prev(32768, -1);
    auto hash = [&](size_t i) { return ((uint32_t)d[i] * 2654435761u ^ (uint32_t)d[i + 1] * 40503u ^ d[i + 2]) & ((1u << HB) - 1); };
    size_t i = 0;
    while (i < n)
    {
        int best_len = 0, best_dist = 0;
        if (i + 3 <= n)
        {
            const uint32_t h = hash(i);
            int32_t c = head[h];
            int chain = 24;
            while (c >= 0 && (int64_t)i - c <= 32768 && chain--)
            {
                const size_t maxl = n - i < 258 ? n - i : 258;
                size_t l = 0;
                while (l < maxl && d[c + l] == d[i + l])
                    l++;
                if ((int)l > best_len)
                {
                    best_len = (int)l, best_dist = (int)(i - c);
                    if (l == maxl)
                        break;
                }
                c = prev[c & 32767];
            }
            prev[i & 32767] = head[h];
            head[h] = (int32_t)i;
        }
        if (best_len >= 3)
        {
            int li = 0;
            while (li < 28 && lbase[li + 1] <= best_len)
                li++;
            put_lit(bw, 257 + li);
            if (lext[li])
                bw.put(best_len - lbase[li], lext[li]);
            int di = 0;
            while (di < 29 && dbase[di + 1] <= best_dist)
                di++;
            bw.put_rev(di, 5);
            if (dext[di])
                bw.put(best_dist - dbase[di], dext[di]);
            for (int k = 1; k < best_len; k++) // index the skipped positions
            {
                const size_t j = i + k;
                if (j + 3 <= n)
                {
                    const uint32_t h = hash(j);
                    prev[j & 32767] = head[h];
                    head[h] = (int32_t)j;
                }
            }
            i += best_len;
        }
        else
            put_lit(bw, d[i++]);
    }
    put_lit(bw, 256);
    bw.flush();
}

inline bool write_png(const char *path, const uint8_t *rgb, uint32_t w, uint32_t h)
{
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    std::vector<uint8_t> cand[4];
    for (auto &c : cand)
        c.resize((size_t)w * 3);
    for (uint32_t y = 0; y < h; y++)
    {
        const uint8_t *row = rgb + (size_t)y * w * 3, *up = y ? row - (size_t)w * 3 : nullptr;
        long best_sum = -1;
        int best = 0;
        for (int f = 0; f < 4; f++)
        {
            long sum = 0;
            for (size_t x = 0; x < (size_t)w * 3; x++)
            {
                const int a = x >= 3 ? row[x - 3] : 0, b = up ? up[x] : 0, c = (x >= 3 && up) ? up[x - 3] : 0;
                int pred = 0;
                if (f == 1)
                    pred = a;
                else if (f == 2)
                    pred = b;
                else if (f == 3)
                {
                    const int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
                    pred = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                }
                const uint8_t v = (uint8_t)(row[x] - pred);
                cand[f][x] = v;
                sum += v < 128 ? v : 256 - v;
            }
            if (best_sum < 0 || sum < best_sum)
                best_sum = sum, best = f == 3 ? 4 : f;
        }
        raw.push_back((uint8_t)best);
        const int ci = best == 4 ? 3 : best;
        raw.insert(raw.end(), cand[ci].begin(), cand[ci].end());
    }
    std::vector<uint8_t> z = {0x78, 0x9C};
    deflate_fixed(raw.data(), raw.size(), z);
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw)
        a = (a + v) % 65521u, b = (b + a) % 65521u;
    const uint32_t adler = (b << 16) | a;
    for (int k = 3; k >= 0; k--)
        z.push_back((uint8_t)(adler >> (k * 8)));

    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    auto be = [&](uint32_t v) {
        const uint8_t t[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
        fwrite(t, 1, 4, f);
    };
    auto chunk = [&](const char *type, const uint8_t *data, uint32_t len) {
        be(len);
        fwrite(type, 1, 4, f);
        if (len)
            fwrite(data, 1, len, f);
        uint32_t c = crc32((const uint8_t *)type, 4);
        c = crc32(data, len, c);
        be(c);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h,
                        8, 2, 0, 0, 0};
    chunk("IHDR", ihdr, 13);
    chunk("IDAT", z.data(), (uint32_t)z.size());
    chunk("IEND", nullptr, 0);
    fclose(f);
    return true;
}

} // namespace pngw
