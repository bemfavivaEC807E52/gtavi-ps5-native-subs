// subs_text.cpp - see subs_text.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_text.h"

#include "subs_math.h"

namespace subs
{

uint32_t utf8_next(const char *&s)
{
    const uint8_t c = (uint8_t)*s;
    if (c == 0)
        return 0;
    s++;
    if (c < 0x80)
        return c;
    int more;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0)
        more = 1, cp = c & 0x1Fu;
    else if ((c & 0xF0) == 0xE0)
        more = 2, cp = c & 0x0Fu;
    else if ((c & 0xF8) == 0xF0)
        more = 3, cp = c & 0x07u;
    else
        return 0xFFFDu;
    const int need = more;
    while (more > 0 && ((uint8_t)*s & 0xC0) == 0x80)
        cp = (cp << 6) | ((uint8_t)*s++ & 0x3Fu), more--;
    if (more > 0)
        return 0xFFFDu;
    static const uint32_t kMin[4] = {0, 0x80, 0x800, 0x10000};
    if (cp < kMin[need] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return 0xFFFDu;
    return cp;
}

bool is_cjk(uint32_t c)
{
    return (c >= 0x1100 && c <= 0x11FF) || (c >= 0x2E80 && c <= 0x2FDF) || (c >= 0x2FF0 && c <= 0x303F) ||
           (c >= 0x3040 && c <= 0x31FF) || (c >= 0x3200 && c <= 0x9FFF) || (c >= 0xA960 && c <= 0xA97F) ||
           (c >= 0xAC00 && c <= 0xD7AF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) ||
           (c >= 0xFF00 && c <= 0xFF60) || (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x20000 && c <= 0x3FFFF);
}

bool is_space(uint32_t c)
{
    return c == 0x20 || c == 0x09 || (c >= 0x2002 && c <= 0x200B);
}

bool no_break_before(uint32_t c)
{
    switch (c)
    {
    case ',': case '.': case '!': case '?': case ';': case ':': case ')': case ']': case '}': case '%':
    case 0x2019: case 0x201D: case 0x2014: case 0x2025: case 0x2026: case 0x00B7: case 0x30FB: case 0x30FC:
    case 0x3001: case 0x3002: case 0x3009: case 0x300B: case 0x300D: case 0x300F: case 0x3011: case 0x3015:
    case 0x3017: case 0x3019: case 0xFF01: case 0xFF09: case 0xFF0C: case 0xFF0E: case 0xFF1A: case 0xFF1B:
    case 0xFF1F: case 0xFF3D: case 0xFF5D: case 0xFF5E: case 0x3005: case 0x309D: case 0x309E:
        return true;
    default:
        // small kana
        return c == 0x3041 || c == 0x3043 || c == 0x3045 || c == 0x3047 || c == 0x3049 || c == 0x3063 ||
               c == 0x3083 || c == 0x3085 || c == 0x3087 || c == 0x30A1 || c == 0x30A3 || c == 0x30A5 ||
               c == 0x30A7 || c == 0x30A9 || c == 0x30C3 || c == 0x30E3 || c == 0x30E5 || c == 0x30E7;
    }
}

bool no_break_after(uint32_t c)
{
    switch (c)
    {
    case '(': case '[': case '{': case 0x2018: case 0x201C: case 0x3008: case 0x300A: case 0x300C: case 0x300E:
    case 0x3010: case 0x3014: case 0x3016: case 0x3018: case 0xFF08: case 0xFF3B: case 0xFF5B:
        return true;
    default:
        return false;
    }
}

bool prefers_latin_face(uint32_t c)
{
    return c < 0x0250 || (c >= 0x1E00 && c <= 0x1EFF) || (c >= 0x2070 && c <= 0x209F) || c == 0x20AC;
}

int pick_face(const GlyphSource &src, uint32_t cp, int force_face)
{
    const int n = src.face_count();
    if (force_face >= 0 && force_face < n && src.has_glyph(force_face, cp))
        return force_face;
    if (n > 1 && prefers_latin_face(cp) && src.has_glyph(1, cp))
        return 1;
    if (n > 0 && src.has_glyph(0, cp))
        return 0;
    if (n > 1 && src.has_glyph(1, cp))
        return 1;
    return -1;
}

bool is_ignorable(uint32_t c)
{
    return c < 0x20 || (c >= 0x7F && c <= 0x9F) || (c >= 0x200B && c <= 0x200F) || c == 0x2028 || c == 0x2029 ||
           (c >= 0x2060 && c <= 0x2064) || (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF;
}

bool text_renderable(const GlyphSource &src, const char *utf8)
{
    if (!utf8)
        return true;
    const char *s = utf8;
    while (*s)
    {
        const uint32_t cp = utf8_next(s);
        if (!is_ignorable(cp) && pick_face(src, cp, -1) < 0)
            return false;
    }
    return true;
}

namespace
{
struct Run
{
    static constexpr int N = TextBlock::kMaxGlyphs;
    uint32_t cp[N];
    float x[N], adv[N], right[N];
    uint8_t face[N], brk[N], forced[N], space[N];
    int n = 0;

    float width(int s, int e) const // [s, e), trailing spaces trimmed
    {
        while (e > s && space[e - 1])
            e--;
        return e > s ? right[e - 1] - x[s] : 0.f;
    }
};

struct Lines
{
    int start[64], end[64];
    int count;
};

void greedy(const Run &r, float W, Lines &out)
{
    out.count = 0;
    int s = 0;
    while (s < r.n && r.space[s])
        s++;
    while (s < r.n && out.count < 64)
    {
        int end = r.n, last_ok = -1;
        for (int e = s + 1; e <= r.n; e++)
        {
            if (r.width(s, e) > W && e > s + 1)
            {
                end = last_ok > s ? last_ok : e - 1;
                break;
            }
            if (e == r.n)
            {
                end = e;
                break;
            }
            if (r.forced[e])
            {
                end = e;
                break;
            }
            if (r.brk[e])
                last_ok = e;
        }
        out.start[out.count] = s, out.end[out.count] = end, out.count++;
        s = end;
        while (s < r.n && r.space[s])
            s++;
    }
}
} // namespace

bool layout_text(GlyphCache &cache, const char *utf8, const TextOptions &opt, TextBlock &out)
{
    out.nglyphs = out.nlines = 0;
    out.width = 0.f;
    out.truncated = false;
    out.px = opt.px;
    GlyphSource &src = *cache.source();
    const int lm_face = opt.force_face >= 0 && opt.force_face < src.face_count() ? opt.force_face : 0;
    src.line_metrics(lm_face, opt.px, out.ascent, out.descent);
    out.line_height = (float)opt.px * (1.f + opt.line_gap);
    if (!utf8 || !*utf8 || opt.px <= 0 || opt.max_lines <= 0)
        return false;

    Run r; // ~5.3 KiB of stack (the render thread has 256 KiB)
    r.n = 0;
    bool newline = false, cut = false;
    const char *s = utf8;
    float pen = 0.f;
    while (*s)
    {
        const uint32_t cp = utf8_next(s);
        if (cp == '\n' || cp == 0x2028)
        {
            newline = true;
            continue;
        }
        if (cp < 0x20 || cp == 0xFEFF || cp == 0x200D)
            continue;
        if (r.n >= Run::N - 2) // room for the ellipsis
        {
            cut = true;
            break;
        }
        const int face = pick_face(src, cp, opt.force_face);
        GlyphMetrics gm;
        if (face < 0 || !src.metrics(face, cp, opt.px, gm))
            continue; // not in any face: dropped
        const int i = r.n++;
        r.cp[i] = cp, r.face[i] = (uint8_t)face, r.space[i] = is_space(cp) ? 1 : 0;
        r.forced[i] = newline ? 1 : 0;
        newline = false;
        if (i > 0 && r.face[i - 1] == face && !is_cjk(cp) && !is_cjk(r.cp[i - 1]))
        {
            const float k = src.kern(face, r.cp[i - 1], cp, opt.px);
            r.adv[i - 1] += k, pen += k;
        }
        r.x[i] = pen;
        r.adv[i] = gm.advance + opt.letter_spacing;
        r.right[i] = pen + gm.advance;
        pen += r.adv[i];
        bool b = false;
        if (i > 0)
        {
            const uint32_t p = r.cp[i - 1];
            if (is_space(cp) || no_break_before(cp) || no_break_after(p))
                b = false;
            else if (is_space(p) || is_cjk(p) || is_cjk(cp))
                b = true;
            else
                b = (p == '-' || p == '/' || p == 0x2010 || p == 0x2013);
        }
        r.brk[i] = b ? 1 : 0;
    }
    if (r.n == 0)
        return false;

    const float W = opt.max_width > 1.f ? opt.max_width : 1.f;
    Lines L;
    greedy(r, W, L);
    float used_w = W;
    if (opt.balance && L.count >= 2 && L.count <= opt.max_lines)
    {
        const int want = L.count;
        float lo = r.width(0, r.n) / (float)want * 0.8f, hi = W;
        Lines T;
        for (int it = 0; it < 16 && hi - lo > 0.5f; it++)
        {
            const float mid = (lo + hi) * 0.5f;
            greedy(r, mid, T);
            if (T.count <= want)
                hi = mid;
            else
                lo = mid;
        }
        greedy(r, hi, T);
        if (T.count == want)
            L = T, used_w = hi;
    }
    (void)used_w;

    const int keep = L.count < opt.max_lines ? L.count : opt.max_lines;
    const bool trunc = cut || L.count > opt.max_lines;
    int o = 0;
    for (int li = 0; li < keep; li++)
    {
        int st = L.start[li], en = L.end[li];
        const bool last = li == keep - 1;
        float ell_w = 0.f;
        int ell_face = -1;
        if (last && trunc)
        {
            ell_face = pick_face(src, 0x2026, -1);
            GlyphMetrics em;
            if (ell_face >= 0 && src.metrics(ell_face, 0x2026, opt.px, em))
                ell_w = em.advance;
            else
                ell_face = -1;
            en = r.n; // the rest of the text, cut to fit with the ellipsis
            while (en > st + 1 && r.width(st, en) + ell_w > W)
                en--;
            while (en > st && r.space[en - 1])
                en--;
        }
        while (en > st && r.space[en - 1])
            en--;
        LaidLine &line = out.lines[out.nlines++];
        line.first = (uint16_t)o;
        const float x0 = st < r.n ? r.x[st] : 0.f;
        for (int i = st; i < en && o < TextBlock::kMaxGlyphs; i++, o++)
            out.glyphs[o] = LaidGlyph{r.cp[i], r.x[i] - x0, r.adv[i], r.face[i], r.space[i]};
        float w = r.width(st, en);
        if (ell_face >= 0 && o < TextBlock::kMaxGlyphs)
        {
            out.glyphs[o++] = LaidGlyph{0x2026, w, ell_w, (uint8_t)ell_face, 0};
            w += ell_w;
            out.truncated = true;
        }
        line.count = (uint16_t)(o - line.first);
        line.width = w;
        if (w > out.width)
            out.width = w;
    }
    out.nglyphs = o;
    return out.nlines > 0;
}

} // namespace subs
