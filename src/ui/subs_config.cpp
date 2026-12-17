// subs_config.cpp - see subs_config.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_config.h"

#include <string.h>

namespace subs
{

namespace
{

enum class Kind : uint8_t
{
    Bool,
    U8,
    U16,
    Enum,
    Path
};

struct Key
{
    const char *section;
    const char *name;
    Kind kind;
    size_t offset;
    uint32_t lo, hi;      // numeric range (Bool: 0..1; Enum: value count)
    const char *names[4]; // Enum spellings, index = value
};

#define OFF(field) offsetof(SubsConfig, field)
const Key kKeys[] = {
    {"channels", "radio", Kind::Bool, OFF(radio), 0, 1, {}},
    {"channels", "music", Kind::Bool, OFF(music), 0, 1, {}},
    {"channels", "police", Kind::Bool, OFF(police), 0, 1, {}},
    {"text", "mode", Kind::Enum, OFF(text_mode), 0, 3, {"bilingual", "zh", "src"}},
    {"text", "script", Kind::Enum, OFF(script), 0, 2, {"hans", "hant"}},
    {"style", "font_px", Kind::U16, OFF(font_px), 24, 96, {}},
    {"style", "secondary_pct", Kind::U16, OFF(secondary_pct), 50, 100, {}},
    {"style", "hud_font_px", Kind::U16, OFF(hud_font_px), 20, 72, {}},
    {"style", "backdrop_opacity", Kind::U8, OFF(backdrop_pct), 0, 100, {}},
    {"style", "text_opacity", Kind::U8, OFF(text_pct), 10, 100, {}},
    {"style", "show_title", Kind::Bool, OFF(show_title), 0, 1, {}},
    {"hdr", "paper_white_nits", Kind::U16, OFF(paper_white_nits), 80, 1000, {}},
    {"hdr", "output", Kind::Enum, OFF(output), 0, 3, {"auto", "sdr", "hdr"}},
    {"layout", "left_x", Kind::U16, OFF(left_x), 0, 1800, {}},
    {"layout", "left_bottom", Kind::U16, OFF(left_bottom), 0, 2000, {}},
    {"layout", "left_width", Kind::U16, OFF(left_w), 480, 1900, {}},
    {"layout", "right_x", Kind::U16, OFF(right_x), 0, 1800, {}},
    {"layout", "right_top", Kind::U16, OFF(right_top), 0, 1800, {}},
    {"layout", "right_width", Kind::U16, OFF(right_w), 560, 1600, {}},
    {"layout", "native_safe_top", Kind::U16, OFF(native_safe_top), 0, 1080, {}},
    {"police", "lines", Kind::U8, OFF(police_lines), 1, SUBS_POLICE_LINES_MAX, {}},
    {"police", "hold_ms", Kind::U16, OFF(police_hold_ms), 500, 30000, {}},
    {"timing", "title_hold_ms", Kind::U16, OFF(title_hold_ms), 0, 60000, {}},
    {"timing", "fade_ms", Kind::U16, OFF(fade_ms), 0, 2000, {}},
    {"timing", "cue_linger_ms", Kind::U16, OFF(cue_linger_ms), 0, 5000, {}},
    {"memory", "glyph_cache_kib", Kind::U16, OFF(glyph_cache_kib), 512, 4096, {}},
    {"paths", "font", Kind::Path, OFF(font_path), 0, 0, {}},
    {"paths", "latin_font", Kind::Path, OFF(latin_font_path), 0, 0, {}},
    {"paths", "subs", Kind::Path, OFF(subs_path), 0, 0, {}},
};
#undef OFF

const char *const kSections[] = {"channels", "text", "style", "hdr", "layout", "police", "timing", "memory", "paths"};

inline char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}
bool ieq(const char *a, size_t an, const char *b)
{
    const size_t bn = strlen(b);
    if (an != bn)
        return false;
    for (size_t i = 0; i < an; i++)
        if (lower(a[i]) != lower(b[i]))
            return false;
    return true;
}
inline bool blank(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

struct Sink
{
    ConfigIssue *out;
    int max, count;
    void add(uint32_t line, ConfigIssueKind k)
    {
        if (count < max && out)
            out[count] = ConfigIssue{line, k};
        count++;
    }
};

bool parse_uint(const char *v, size_t n, uint32_t &out)
{
    if (n == 0 || n > 9)
        return false;
    uint32_t x = 0;
    for (size_t i = 0; i < n; i++)
    {
        if (v[i] < '0' || v[i] > '9')
            return false;
        x = x * 10u + (uint32_t)(v[i] - '0');
    }
    out = x;
    return true;
}

bool parse_bool(const char *v, size_t n, uint32_t &out)
{
    if (ieq(v, n, "1") || ieq(v, n, "on") || ieq(v, n, "true") || ieq(v, n, "yes"))
        return out = 1, true;
    if (ieq(v, n, "0") || ieq(v, n, "off") || ieq(v, n, "false") || ieq(v, n, "no"))
        return out = 0, true;
    return false;
}

void apply(const Key &k, const char *v, size_t n, SubsConfig &cfg, uint32_t line, Sink &sink)
{
    uint8_t *base = (uint8_t *)&cfg + k.offset;
    if (k.kind == Kind::Path)
    {
        if (n + 1 > SUBS_PATH_MAX)
        {
            sink.add(line, ConfigIssueKind::PathTooLong);
            return;
        }
        memcpy(base, v, n);
        base[n] = 0;
        return;
    }
    uint32_t x = 0;
    bool ok = false;
    if (k.kind == Kind::Bool)
        ok = parse_bool(v, n, x);
    else if (k.kind == Kind::Enum)
    {
        for (uint32_t i = 0; i < k.hi && !ok; i++)
            if (k.names[i] && ieq(v, n, k.names[i]))
                x = i, ok = true;
    }
    else
    {
        ok = parse_uint(v, n, x);
        if (ok && (x < k.lo || x > k.hi))
        {
            x = x < k.lo ? k.lo : k.hi;
            sink.add(line, ConfigIssueKind::Clamped);
        }
    }
    if (!ok)
    {
        sink.add(line, ConfigIssueKind::BadValue);
        return;
    }
    if (k.kind == Kind::U16)
    {
        const uint16_t v16 = (uint16_t)x;
        memcpy(base, &v16, 2);
    }
    else
        *base = (uint8_t)x;
}

} // namespace

int parse_config(const char *text, size_t len, SubsConfig &cfg, ConfigIssue *issues, int max_issues)
{
    subs_config_defaults(&cfg);
    Sink sink{issues, max_issues, 0};
    const char *section = nullptr;
    size_t section_n = 0;
    bool section_known = true;
    uint32_t line = 0;
    size_t i = 0;
    if (len >= 3 && (uint8_t)text[0] == 0xEF && (uint8_t)text[1] == 0xBB && (uint8_t)text[2] == 0xBF)
        i = 3; // UTF-8 byte order mark
    while (i < len)
    {
        line++;
        size_t e = i;
        while (e < len && text[e] != '\n')
            e++;
        size_t a = i, b = e;
        i = e + 1;
        while (a < b && blank(text[a]))
            a++;
        while (b > a && blank(text[b - 1]))
            b--;
        if (a == b || text[a] == ';' || text[a] == '#')
            continue;
        if (text[a] == '[')
        {
            if (text[b - 1] != ']')
            {
                sink.add(line, ConfigIssueKind::Syntax);
                continue;
            }
            a++, b--;
            while (a < b && blank(text[a]))
                a++;
            while (b > a && blank(text[b - 1]))
                b--;
            section = text + a, section_n = b - a;
            section_known = false;
            for (const char *s : kSections)
                section_known |= ieq(section, section_n, s);
            if (!section_known)
                sink.add(line, ConfigIssueKind::UnknownSection);
            continue;
        }
        size_t eq = a;
        while (eq < b && text[eq] != '=')
            eq++;
        if (eq == b || !section)
        {
            sink.add(line, ConfigIssueKind::Syntax);
            continue;
        }
        if (!section_known)
            continue; // already reported
        size_t ke = eq, vs = eq + 1, ve = b;
        while (ke > a && blank(text[ke - 1]))
            ke--;
        while (vs < ve && blank(text[vs]))
            vs++;
        // an inline comment after the value (" ; ..." or " # ..."); not inside paths without a leading blank
        for (size_t c = vs; c < ve; c++)
            if ((text[c] == ';' || text[c] == '#') && c > vs && blank(text[c - 1]))
            {
                ve = c;
                while (ve > vs && blank(text[ve - 1]))
                    ve--;
                break;
            }
        const Key *key = nullptr;
        for (const Key &k : kKeys)
            if (ieq(section, section_n, k.section) && ieq(text + a, ke - a, k.name))
                key = &k;
        if (!key)
        {
            sink.add(line, ConfigIssueKind::UnknownKey);
            continue;
        }
        apply(*key, text + vs, ve - vs, cfg, line, sink);
    }
    return sink.count;
}

size_t format_default_config(char *buf, size_t cap)
{
    SubsConfig d;
    subs_config_defaults(&d);
    size_t n = 0;
    auto put = [&](const char *s) {
        while (*s)
        {
            if (n + 1 < cap)
                buf[n] = *s;
            n++, s++;
        }
    };
    auto num = [&](uint32_t v) {
        char t[12];
        int k = 0;
        do
            t[k++] = (char)('0' + v % 10u), v /= 10u;
        while (v && k < 11);
        while (k)
        {
            const char c[2] = {t[--k], 0};
            put(c);
        }
    };
    put("; gtavi-ps5-native-subs configuration (docs/RENDER_ARCH.md section 7)\n");
    const char *last = "";
    for (const Key &k : kKeys)
    {
        if (strcmp(last, k.section) != 0)
        {
            put(n ? "\n[" : "[");
            put(k.section);
            put("]\n");
            last = k.section;
        }
        put(k.name);
        put(" = ");
        const uint8_t *base = (const uint8_t *)&d + k.offset;
        if (k.kind == Kind::Path)
            put((const char *)base);
        else if (k.kind == Kind::Bool)
            put(*base ? "on" : "off");
        else if (k.kind == Kind::Enum)
            put(k.names[*base]);
        else if (k.kind == Kind::U16)
        {
            uint16_t v;
            memcpy(&v, base, 2);
            num(v);
        }
        else
            num(*base);
        put("\n");
    }
    if (cap)
        buf[n < cap ? n : cap - 1] = 0;
    return n;
}

} // namespace subs
