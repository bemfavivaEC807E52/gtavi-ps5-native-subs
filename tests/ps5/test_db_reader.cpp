// test_db_reader.cpp - host test of src/ps5/subs_db_reader and the rage_tracker policy against the real subs.raw.bin and
// the recorded console captures.
//
//   test_db_reader <subs.raw.bin> <font.otf> [matches.log] [captures: ps5_wave_probe-*.txt, ps5_audible_probe-*.txt]
//
// Checks:
//   1. memory: allocator-tracked peak and resident bytes of the reader stay below 7 MiB;
//   2. the open pass equals the reference (g6sb_validate_header, CRC-32, g6sb_validate_tables on the whole image);
//   3. resident media rows and strings equal the image; paged police tracks, cues, metadata and strings equal the image;
//   4. match_media / match_police equal g6sb_match_wave_closest over the channel-filtered key table for every police
//      key, every media key and 300,000 perturbed or random queries;
//   5. the Phase 2 capture's keys give the matches.log candidates, channels and cue text;
//   6. the Phase 2B audible captures replayed through RageTracker give the published per-window display selection and
//      police counts (docs/PS5_OFFSETS.md Phase 2B table);
//   7. TextSource parity: a tracker snapshot laid out and rendered from the reader (resident strings + TextSlab) equals
//      the same snapshot from the contiguous pool, SDR and HDR;
//   8. corrupted images, read failures and allocation failures fail cleanly with nothing left allocated;
//   9. the SubsChannel seqlock never yields a torn snapshot under a concurrent writer.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <malloc.h>
#endif

#include "../../src/ps5/rage_tracker.h"
#include "../../src/ps5/subs_db_reader.h"
#include "../../src/ui/subs_font_stb.h"
#include "../../src/ui/subs_render.h"

using namespace subs;

static int g_fail = 0, g_checks = 0;
#define CHECK(c)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        g_checks++;                                                                                                    \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            g_fail++;                                                                                                  \
            if (g_fail <= 40)                                                                                          \
                printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                  \
        }                                                                                                              \
    } while (0)

using Clock = std::chrono::steady_clock;
static double ms_since(Clock::time_point t)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

// ---------------------------------------------------------------------------------------------------------------------
// I/O and allocation

struct FileIo
{
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
#else
    FILE *f = nullptr;
#endif
    uint64_t size = 0, reads = 0, bytes = 0;
    bool open(const char *path)
    {
#ifdef _WIN32
        h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        LARGE_INTEGER s;
        GetFileSizeEx(h, &s);
        size = (uint64_t)s.QuadPart;
#else
        f = fopen(path, "rb");
        if (!f)
            return false;
        fseeko(f, 0, SEEK_END);
        size = (uint64_t)ftello(f);
#endif
        return true;
    }
    ~FileIo()
    {
#ifdef _WIN32
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
#else
        if (f)
            fclose(f);
#endif
    }
    static int64_t read_at(void *ctx, void *buf, uint32_t n, uint64_t off)
    {
        FileIo *x = (FileIo *)ctx;
        x->reads++;
#ifdef _WIN32
        OVERLAPPED ov = {};
        ov.Offset = (DWORD)off, ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0;
        if (!ReadFile(x->h, buf, n, &got, &ov))
            return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
#else
        if (fseeko(x->f, (off_t)off, SEEK_SET) != 0)
            return -1;
        const size_t got = fread(buf, 1, n, x->f);
#endif
        x->bytes += got;
        return (int64_t)got;
    }
    DbIo io()
    {
        DbIo d;
        d.ctx = this, d.read_at = read_at, d.size = size;
        return d;
    }
};

struct MemIo
{
    const uint8_t *p = nullptr;
    uint64_t size = 0;
    uint64_t fail_at = UINT64_MAX; // a read touching this offset fails
    static int64_t read_at(void *ctx, void *buf, uint32_t n, uint64_t off)
    {
        MemIo *m = (MemIo *)ctx;
        if (off >= m->size)
            return 0;
        if (m->fail_at >= off && m->fail_at < off + n)
            return -1;
        const uint64_t k = std::min<uint64_t>(n, m->size - off);
        memcpy(buf, m->p + off, (size_t)k);
        return (int64_t)k;
    }
    DbIo io()
    {
        DbIo d;
        d.ctx = this, d.read_at = read_at, d.size = size;
        return d;
    }
};

struct CountingAlloc
{
    uint64_t live = 0, peak = 0, calls = 0;
    uint64_t fail_after = UINT64_MAX; // allocation number that fails
    static void *alloc(void *ctx, size_t n)
    {
        CountingAlloc *a = (CountingAlloc *)ctx;
        if (++a->calls > a->fail_after)
            return nullptr;
        void *p = malloc(n);
        if (p)
        {
            a->live += n;
            a->peak = std::max(a->peak, a->live);
        }
        return p;
    }
    static void release(void *ctx, void *p, size_t n)
    {
        CountingAlloc *a = (CountingAlloc *)ctx;
        a->live -= n;
        free(p);
    }
    DbAlloc get()
    {
        DbAlloc d;
        d.ctx = this, d.alloc = alloc, d.release = release;
        return d;
    }
};

static uint64_t private_bytes()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc)))
        return pmc.PrivateUsage;
#endif
    return 0;
}

static std::vector<uint8_t> load_file(const char *path)
{
    std::vector<uint8_t> v;
    FILE *f = fopen(path, "rb");
    if (!f)
        return v;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0)
    {
        v.resize((size_t)n);
        if (fread(v.data(), 1, (size_t)n, f) != (size_t)n)
            v.clear();
    }
    fclose(f);
    return v;
}

static std::vector<std::string> load_lines(const char *path)
{
    std::vector<std::string> out;
    std::vector<uint8_t> d = load_file(path);
    std::string cur;
    for (uint8_t c : d)
    {
        if (c == '\n')
        {
            if (!cur.empty() && cur.back() == '\r')
                cur.pop_back();
            out.push_back(cur), cur.clear();
        }
        else
            cur.push_back((char)c);
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------
// the reference image

struct Image
{
    std::vector<uint8_t> d;
    const G6sbHeader *h = nullptr;
    const G6sbWaveKey *keys = nullptr;
    const G6sbTrack *tracks = nullptr;
    const G6sbCue *cues = nullptr;
    const G6sbPoliceMeta *police = nullptr;
    const char *pool = nullptr;
    std::vector<G6sbWaveKey> media_keys, police_keys;
    void bind()
    {
        h = (const G6sbHeader *)d.data();
        keys = (const G6sbWaveKey *)(d.data() + h->wave_key_off);
        tracks = (const G6sbTrack *)(d.data() + h->track_off);
        cues = (const G6sbCue *)(d.data() + h->cue_off);
        police = (const G6sbPoliceMeta *)(d.data() + h->police_off);
        pool = (const char *)d.data() + h->strings_off;
    }
    const char *str(uint32_t off) const
    {
        return off < h->strings_size ? pool + off : "";
    }
    // the reference validation: header, stored CRC, tables (tests/subs_bin host wrapper order)
    static int validate(const uint8_t *p, size_t n)
    {
        int rc = g6sb_validate_header(p, n);
        if (rc != G6SB_OK)
            return rc;
        const G6sbHeader *hh = (const G6sbHeader *)p;
        if (g6sb_crc32_update(0, p + hh->header_size, hh->file_size - hh->header_size) != hh->content_crc32)
            return G6SB_ERR_CRC;
        return g6sb_validate_tables(p, (const char *)p + hh->strings_off, hh->strings_size);
    }
};

static void fix_crc(std::vector<uint8_t> &img)
{
    G6sbHeader *h = (G6sbHeader *)img.data();
    h->content_crc32 = db_crc32(0, img.data() + h->header_size, h->file_size - h->header_size);
}

// ---------------------------------------------------------------------------------------------------------------------
// match parity

struct Q
{
    uint8_t mode;
    uint32_t id;
    int32_t idx;
    uint32_t dur;
};

static bool same_match(SubsDbReader &db, const Image &im, const Q &q, uint32_t max_out, bool police)
{
    uint32_t a[16], ad[16], b[16], bd[16];
    int va = -1, vb = -2;
    const std::vector<G6sbWaveKey> &tab = police ? im.police_keys : im.media_keys;
    const uint32_t na = police ? db.match_police(q.mode, q.id, q.idx, q.dur, a, ad, max_out, &va)
                               : db.match_media(q.mode, q.id, q.idx, q.dur, a, ad, max_out, &va);
    const uint32_t nb = g6sb_match_wave_closest(tab.data(), (uint32_t)tab.size(), q.mode, q.id, q.idx, q.dur,
                                                im.h->duration_tol_ms, b, bd, max_out, &vb);
    if (na != nb || va != vb)
        return false;
    for (uint32_t i = 0; i < na; i++)
        if (a[i] != b[i] || ad[i] != bd[i])
            return false;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// capture parsing

static bool field(const std::string &line, const char *key, std::string &out)
{
    const std::string k = std::string(key) + "=";
    size_t p = 0;
    while ((p = line.find(k, p)) != std::string::npos)
    {
        if (p == 0 || line[p - 1] == ' ')
        {
            const size_t e = line.find(' ', p + k.size());
            out = line.substr(p + k.size(), e == std::string::npos ? std::string::npos : e - p - k.size());
            return true;
        }
        p += k.size();
    }
    return false;
}
static uint64_t num(const std::string &line, const char *key, uint64_t dflt = 0)
{
    std::string v;
    if (!field(line, key, v))
        return dflt;
    return strtoull(v.c_str(), nullptr, 0);
}
static int64_t snum(const std::string &line, const char *key)
{
    std::string v;
    return field(line, key, v) ? strtoll(v.c_str(), nullptr, 0) : 0;
}

static std::string json_str(const std::string &line, const char *key)
{
    const std::string k = std::string("\"") + key + "\": \"";
    size_t p = line.find(k);
    if (p == std::string::npos)
        return "";
    p += k.size();
    std::string out;
    while (p < line.size() && line[p] != '"')
    {
        if (line[p] == '\\' && p + 1 < line.size())
        {
            const char c = line[p + 1];
            if (c == 'u' && p + 5 < line.size())
            {
                const uint32_t cp = (uint32_t)strtoul(line.substr(p + 2, 4).c_str(), nullptr, 16);
                if (cp < 0x80)
                    out.push_back((char)cp);
                else if (cp < 0x800)
                    out.push_back((char)(0xC0 | (cp >> 6))), out.push_back((char)(0x80 | (cp & 63)));
                else
                    out.push_back((char)(0xE0 | (cp >> 12))), out.push_back((char)(0x80 | ((cp >> 6) & 63))),
                        out.push_back((char)(0x80 | (cp & 63)));
                p += 6;
                continue;
            }
            out.push_back(c == 'n' ? '\n' : c == 't' ? '\t' : c);
            p += 2;
            continue;
        }
        out.push_back(line[p++]);
    }
    return out;
}

struct Window
{
    std::vector<WaveObs> rows;
};

static std::vector<Window> parse_audible(const char *path)
{
    std::vector<Window> ws;
    std::vector<std::string> lines = load_lines(path);
    WaveObs *row = nullptr;
    VoiceObs *voice = nullptr;
    for (const std::string &l : lines)
    {
        if (l.rfind("window=", 0) == 0)
            ws.emplace_back(), row = nullptr, voice = nullptr;
        else if (l.rfind("slot=", 0) == 0 && !ws.empty())
        {
            ws.back().rows.emplace_back();
            row = &ws.back().rows.back();
            memset(row, 0, sizeof(*row));
            row->slot = (uint16_t)num(l, "slot");
            row->mode = (uint8_t)num(l, "mode");
            row->stream_id = (uint32_t)num(l, "id") & 0x1FFFFFFFu;
            row->stream_index = row->mode ? (int32_t)num(l, "index") : 0;
            row->total = (uint32_t)num(l, "total"), row->from = (uint32_t)num(l, "from");
            row->to = (uint32_t)num(l, "to"), row->format = (uint32_t)num(l, "fmt");
            row->duration_ms = (uint32_t)num(l, "dur"), row->pos_ms = (uint32_t)num(l, "pos");
            row->valid = num(l, "valid") != 0, row->same = num(l, "same") != 0, row->timed = num(l, "timed") != 0;
            row->traced = true;
            voice = nullptr;
        }
        else if (l.rfind("voice=", 0) == 0 && row)
        {
            const bool linked = num(l, "linked") != 0;
            row->linked_voices += linked;
            voice = nullptr;
            if (row->nvoices < WaveObs::kVoices)
            {
                voice = &row->voice[row->nvoices++];
                voice->voice = (uint16_t)num(l, "voice"), voice->channel = (uint8_t)num(l, "channel");
                voice->output = (uint16_t)num(l, "output"), voice->state = (uint32_t)num(l, "state");
                voice->count = (uint32_t)num(l, "count"), voice->linked = linked, voice->nsends = 0;
            }
        }
        else if (l.rfind("send=", 0) == 0 && voice && voice->nsends < VoiceObs::kVoiceSends)
        {
            SendObs &s = voice->send[voice->nsends++];
            s.edge = (uint16_t)num(l, "edge"), s.packed = (uint32_t)num(l, "packed");
            s.peak_bits = (uint32_t)num(l, "peak_bits");
            s.bus = (int16_t)snum(l, "bus"), s.mid = (int16_t)snum(l, "mid"), s.end = (int16_t)snum(l, "end");
            s.path = num(l, "path") != 0;
            std::string refs;
            field(l, "refs", refs);
            unsigned a = 0, b = 0, c = 0;
            sscanf(refs.c_str(), "%u/%u/%u", &a, &b, &c);
            s.refs[0] = a, s.refs[1] = b, s.refs[2] = c;
        }
    }
    return ws;
}

// ---------------------------------------------------------------------------------------------------------------------
// rendering parity

struct RenderRig
{
    std::vector<uint8_t> font;
    void *scratch = nullptr;
    StbFontSource src;
    SubsConfig cfg;
    Renderer *r = nullptr;
    void *mem = nullptr;
    bool ok = false;
    bool init(const char *font_path)
    {
        font = load_file(font_path);
        if (font.empty())
            return false;
        scratch = _aligned_malloc(StbFontSource::kScratchBytes, 64);
        src.init(scratch, StbFontSource::kScratchBytes);
        if (src.add_face(font.data(), font.size()) != 0)
            return false;
        subs_config_defaults(&cfg);
        cfg.police_lines = 4;
        const size_t need = Renderer::required_bytes(cfg);
        mem = _aligned_malloc(need, 64);
        r = new Renderer();
        ok = r->init(mem, need, cfg, &src, 3840, 2160);
        return ok;
    }
};

static uint64_t layer_digest(const TileLayer &L)
{
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&](const void *p, size_t n) {
        const uint8_t *b = (const uint8_t *)p;
        for (size_t i = 0; i < n; i++)
            h = (h ^ b[i]) * 1099511628211ull;
    };
    mix(&L.count, sizeof(L.count));
    mix(L.tile_pos, (size_t)L.count * 2u);
    mix(L.col, (size_t)L.count * kTileBytes);
    if (L.hdr && L.alpha)
        mix(L.alpha, (size_t)L.count * kTileTexels);
    return h;
}

static void render_parity(RenderRig &rig, const Image &im, SubsDbReader &db, const SubFrameState &st,
                          const TextSlab &slab, const char *what)
{
    TextSource full;
    full.pool = im.pool, full.size = im.h->strings_size;
    DbText dt;
    dt.db = &db, dt.slab = &slab;
    const TextSource paged = dt.source();
    // layout
    DrawList *dl = new DrawList();
    LayoutResult r1, r2;
    build_layout(st, full, rig.cfg, st.now_ms, 3840, 2160, rig.r->cache(), *dl, r1);
    const uint64_t a0 = dl->hash(0), a1 = dl->hash(1);
    const uint32_t ncmd = dl->count;
    build_layout(st, paged, rig.cfg, st.now_ms, 3840, 2160, rig.r->cache(), *dl, r2);
    CHECK(dl->hash(0) == a0 && dl->hash(1) == a1 && dl->count == ncmd);
    CHECK(r1.left_visible == r2.left_visible && r1.right_visible == r2.right_visible);
    CHECK(r1.left_visible && r1.right_visible); // both zones take part in every parity case
    printf("  %s: %u draw commands, left %d right %d, hashes %s\n", what, ncmd, r1.left_visible, r1.right_visible,
           dl->hash(0) == a0 && dl->hash(1) == a1 ? "equal" : "DIFFER");
    delete dl;
    // rendered layers, SDR and HDR
    const uint32_t cap = 128;
    for (int hdr = 0; hdr < 2; hdr++)
    {
        TileLayer L1{}, R1{}, L2{}, R2{};
        std::vector<void *> mems;
        TileLayer *ls[4] = {&L1, &R1, &L2, &R2};
        for (int i = 0; i < 4; i++)
        {
            void *m = _aligned_malloc(layer_bytes(cap), 64);
            mems.push_back(m);
            layer_init(*ls[i], m, layer_bytes(cap), cap, (uint8_t)(i & 1));
        }
        Renderer::Output o1, o2;
        rig.r->render(st, full, st.now_ms, hdr != 0, L1, R1, o1);
        rig.r->render(st, paged, st.now_ms, hdr != 0, L2, R2, o2);
        CHECK(L1.count == L2.count && R1.count == R2.count);
        CHECK(layer_digest(L1) == layer_digest(L2) && layer_digest(R1) == layer_digest(R2));
        CHECK(L1.count + R1.count > 0);
        printf("    %s layers: left %u right %u tiles, digests %s\n", hdr ? "HDR" : "SDR", L1.count, R1.count,
               layer_digest(L1) == layer_digest(L2) && layer_digest(R1) == layer_digest(R2) ? "equal" : "DIFFER");
        for (void *m : mems)
            _aligned_free(m);
    }
}

// ---------------------------------------------------------------------------------------------------------------------

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3)
    {
        printf("usage: test_db_reader <subs.raw.bin> <font.otf> [matches.log] [captures...]\n");
        return 2;
    }
    const char *db_path = argv[1], *font_path = argv[2];
    const char *matches = argc > 3 ? argv[3] : nullptr;
    std::vector<const char *> phase2, audible; // by file name: ps5_wave_probe-* and ps5_audible_probe-*
    for (int a = 4; a < argc; a++)
        (strstr(argv[a], "ps5_audible_probe") ? audible : phase2).push_back(argv[a]);

    // ---- 0. CRC implementation ----
    {
        std::mt19937 rng(7);
        std::vector<uint8_t> b(4096 + 13);
        for (auto &x : b)
            x = (uint8_t)rng();
        bool ok = true;
        for (size_t off = 0; off < 9; off++)
            for (size_t n : {0u, 1u, 7u, 8u, 9u, 63u, 64u, 1000u, 4096u})
                ok &= db_crc32(0x1234u, b.data() + off, n) == g6sb_crc32_update(0x1234u, b.data() + off, n);
        CHECK(ok);
        printf("crc32: slicing-by-8 equals g6sb_crc32_update: %s\n", ok ? "yes" : "NO");
    }

    // ---- 1. open from the file, memory budget ----
    SubsDbReader db;
    CountingAlloc ca;
    FileIo fio;
    if (!fio.open(db_path))
    {
        printf("cannot open %s\n", db_path);
        return 2;
    }
    {
        const uint64_t pb0 = private_bytes();
        const DbAlloc al = ca.get();
        const auto t0 = Clock::now();
        const int rc = db.open(fio.io(), &al);
        const double t_open = ms_since(t0);
        const uint64_t pb1 = private_bytes();
        CHECK(rc == G6SB_OK);
        const DbStats &s = db.stats();
        printf("open: rc %d in %.0f ms, %llu reads, %.1f MiB read\n", rc, t_open, (unsigned long long)s.open_reads,
               s.open_bytes / 1048576.0);
        printf("  media: %u keys, %u tracks, %u cues, %u strings (%llu bytes); %u key blocks (%u bytes of index)\n",
               s.media_keys, s.media_tracks, s.media_cues, s.media_strings, (unsigned long long)s.media_string_bytes,
               s.key_blocks, s.key_blocks * 4u);
        printf("  memory: resident %llu bytes (%.2f MiB), peak %llu bytes (%.2f MiB); allocator live %llu peak %llu;"
               " process private bytes +%.2f MiB\n",
               (unsigned long long)s.resident_bytes, s.resident_bytes / 1048576.0, (unsigned long long)s.peak_bytes,
               s.peak_bytes / 1048576.0, (unsigned long long)ca.live, (unsigned long long)ca.peak,
               ((double)pb1 - (double)pb0) / 1048576.0);
        CHECK(s.resident_bytes == ca.live && s.peak_bytes == ca.peak);
        CHECK(s.peak_bytes < 7u * 1024u * 1024u && s.resident_bytes < 7u * 1024u * 1024u);
        CHECK(pb1 >= pb0 ? pb1 - pb0 < 7u * 1024u * 1024u : true);
        // fast open gives the same tables
        SubsDbReader fast;
        CountingAlloc cb;
        const DbAlloc al2 = cb.get();
        CHECK(fast.open(fio.io(), &al2, DB_OPEN_SKIP_CRC) == G6SB_OK);
        CHECK(fast.stats().resident_bytes == s.resident_bytes && fast.generation() == db.generation());
        fast.close();
        CHECK(cb.live == 0);
    }
    if (!db.is_open())
        return 1;

    // ---- 2. the reference image ----
    Image im;
    im.d = load_file(db_path);
    CHECK(!im.d.empty());
    im.bind();
    {
        const auto t0 = Clock::now();
        const int rc = Image::validate(im.d.data(), im.d.size());
        printf("reference: validate %d in %.0f ms; content_crc32 %08x, reader generation %08x\n", rc, ms_since(t0),
               im.h->content_crc32, db.generation());
        CHECK(rc == G6SB_OK && db.generation() == im.h->content_crc32);
        CHECK(memcmp(&db.header(), im.h, sizeof(G6sbHeader)) == 0);
    }
    for (uint32_t i = 0; i < im.h->wave_key_count; i++)
    {
        const G6sbWaveKey &k = im.keys[i];
        if (k.channel == SUBS_CH_RADIO || k.channel == SUBS_CH_MUSIC)
            im.media_keys.push_back(k);
        else if (k.channel == SUBS_CH_POLICE)
            im.police_keys.push_back(k);
    }
    printf("key table: %u keys, %zu media, %zu police\n", im.h->wave_key_count, im.media_keys.size(),
           im.police_keys.size());

    // ---- 3. resident rows and strings; paged records ----
    {
        uint32_t nk = 0;
        const G6sbWaveKey *mk = db.media_keys(nk);
        CHECK(nk == im.media_keys.size() && memcmp(mk, im.media_keys.data(), nk * sizeof(G6sbWaveKey)) == 0);
        uint32_t media_tracks = 0, bad_rows = 0, bad_strings = 0, strings = 0, wrong_null = 0;
        for (uint32_t t = 0; t < im.h->track_count; t++)
        {
            const G6sbTrack &tr = im.tracks[t];
            const G6sbTrack *mt = db.media_track(t);
            const bool media = tr.channel == SUBS_CH_RADIO || tr.channel == SUBS_CH_MUSIC;
            if (!media)
            {
                wrong_null += mt != nullptr;
                continue;
            }
            media_tracks++;
            if (!mt || memcmp(mt, &tr, sizeof(tr)) != 0)
            {
                bad_rows++;
                continue;
            }
            uint32_t count = 0;
            const G6sbCue *c = db.media_cues(t, count);
            if (count != tr.cue_count || (count && memcmp(c, im.cues + tr.cue_start, count * sizeof(G6sbCue)) != 0))
                bad_rows++;
            const uint32_t offs[2] = {tr.title_off, tr.meta_off};
            for (uint32_t off : offs)
            {
                const char *s = db.media_string(off);
                strings++;
                bad_strings += !s || strcmp(s, im.str(off)) != 0;
            }
            for (uint32_t k = 0; k < count; k++)
            {
                const uint32_t o2[2] = {c[k].zh_off, c[k].src_off};
                for (uint32_t off : o2)
                {
                    const char *s = db.media_string(off);
                    strings++;
                    bad_strings += !s || strcmp(s, im.str(off)) != 0;
                }
            }
        }
        printf("resident: %u media tracks, %u row mismatches, %u strings checked, %u mismatches, %u non-media hits\n",
               media_tracks, bad_rows, strings, bad_strings, wrong_null);
        CHECK(media_tracks == db.stats().media_tracks && bad_rows == 0 && bad_strings == 0 && wrong_null == 0);

        // paged: every 37th police track
        uint32_t checked = 0, bad = 0, sbad = 0, scount = 0;
        char buf[1024];
        const auto t0 = Clock::now();
        for (uint32_t t = 0; t < im.h->track_count; t += 37)
        {
            const G6sbTrack &tr = im.tracks[t];
            if (tr.channel != SUBS_CH_POLICE)
                continue;
            checked++;
            G6sbTrack got;
            if (!db.track(t, got) || memcmp(&got, &tr, sizeof(tr)) != 0)
            {
                bad++;
                continue;
            }
            if (tr.cue_count)
            {
                const G6sbCue &c0 = im.cues[tr.cue_start];
                G6sbCue c;
                const uint32_t pos = c0.start_ms + (c0.end_ms - c0.start_ms) / 2u;
                const uint32_t want = g6sb_cue_at(im.cues + tr.cue_start, tr.cue_count, pos);
                const uint32_t ci = db.cue_at(got, pos, &c);
                if ((want == G6SB_NONE) != (ci == G6SB_NONE) ||
                    (ci != G6SB_NONE && (ci != tr.cue_start + want || memcmp(&c, &im.cues[ci], sizeof(c)) != 0)))
                    bad++;
                const uint32_t offs[2] = {c0.zh_off, c0.src_off};
                for (uint32_t off : offs)
                {
                    const int32_t n = db.read_string(off, buf, sizeof(buf));
                    scount++;
                    sbad += n < 0 || strcmp(buf, im.str(off)) != 0;
                }
            }
            if (tr.police_idx != G6SB_NONE)
            {
                G6sbPoliceMeta m;
                if (!db.police_meta(tr.police_idx, m) || memcmp(&m, &im.police[tr.police_idx], sizeof(m)) != 0)
                    bad++;
                const G6sbPoliceMeta &pm = im.police[tr.police_idx];
                const uint32_t offs[5] = {pm.code_off, pm.unit_off, pm.vehicle_off, pm.color_off, pm.location_off};
                for (uint32_t off : offs)
                {
                    const int32_t n = db.read_string(off, buf, sizeof(buf));
                    scount++;
                    sbad += n < 0 || strcmp(buf, im.str(off)) != 0;
                }
            }
        }
        const DbStats &s = db.stats();
        printf("paged: %u police tracks, %u record mismatches, %u strings, %u mismatches in %.0f ms; page cache %llu"
               " hits / %llu misses (%.1f MiB read)\n",
               checked, bad, scount, sbad, ms_since(t0), (unsigned long long)s.page_hits,
               (unsigned long long)s.page_misses, s.page_bytes / 1048576.0);
        CHECK(checked > 20000 && bad == 0 && sbad == 0);

        // read_string edge cases: a cut at a character boundary, a non-start offset, the empty string, out of range
        uint32_t cut_ok = 0, cut_n = 0, mid_ok = 0, mid_n = 0;
        for (uint32_t t = 1; t < im.h->track_count && cut_n < 2000; t += 101)
        {
            const G6sbTrack &tr = im.tracks[t];
            if (!tr.cue_count)
                continue;
            const uint32_t off = im.cues[tr.cue_start].zh_off;
            const char *ref = im.str(off);
            const size_t len = strlen(ref);
            if (len < 4)
                continue;
            for (uint32_t cap = 2; cap < 12; cap++)
            {
                const int32_t n = db.read_string(off, buf, cap);
                cut_n++;
                const bool ok = n >= 0 && (uint32_t)n < cap && memcmp(buf, ref, (size_t)n) == 0 && buf[n] == 0 &&
                                ((size_t)n == len || ((uint8_t)ref[n] & 0xC0u) != 0x80u) &&
                                ((size_t)n == len || (uint32_t)n + 4u > cap - 1u);
                cut_ok += ok;
            }
            mid_n++;
            mid_ok += db.read_string(off + 1, buf, sizeof(buf)) == -1;
        }
        CHECK(cut_n > 0 && cut_ok == cut_n && mid_ok == mid_n);
        CHECK(db.read_string(0, buf, sizeof(buf)) == 0 && buf[0] == 0);
        CHECK(db.read_string(im.h->strings_size, buf, sizeof(buf)) == -1);
        printf("read_string: %u/%u cuts at character boundaries, %u/%u inner offsets refused\n", cut_ok, cut_n, mid_ok,
               mid_n);
    }

    // ---- 4. match parity ----
    {
        const auto t0 = Clock::now();
        uint64_t n = 0, bad = 0;
        for (const G6sbWaveKey &k : im.police_keys)
        {
            const Q q{k.mode, k.stream_id, k.stream_index < 0 ? 7 : (int32_t)k.stream_index, k.duration_ms};
            bad += !same_match(db, im, q, 4, true);
            n++;
        }
        const double t_all = ms_since(t0);
        for (const G6sbWaveKey &k : im.media_keys)
        {
            const Q q{k.mode, k.stream_id, k.stream_index, k.duration_ms};
            bad += !same_match(db, im, q, 4, false);
            n++;
        }
        std::mt19937 rng(20261217);
        for (uint32_t i = 0; i < 300000; i++)
        {
            const G6sbWaveKey &k = (i & 3) ? im.police_keys[rng() % im.police_keys.size()]
                                           : im.media_keys[rng() % im.media_keys.size()];
            const int r = (int)(rng() % 8);
            Q q{k.mode, k.stream_id, k.stream_index < 0 ? (int32_t)(rng() % 3000) : (int32_t)k.stream_index,
                (uint32_t)std::max<int64_t>(0, (int64_t)k.duration_ms + (int64_t)(rng() % 13) - 6)};
            if (r == 0)
                q.id = rng() & 0x1FFFFFFFu; // random identity
            if (r == 1)
                q.mode ^= 1u;
            if (r == 2)
                q.idx = (int32_t)(rng() % 4000);
            if (r == 3)
                q.id |= 0xE0000000u; // high bits are masked
            const uint32_t max_out = (rng() % 3 == 0) ? 16u : (rng() % 2 ? 4u : 1u);
            bad += !same_match(db, im, q, max_out, true);
            bad += !same_match(db, im, q, max_out, false);
            n += 2;
        }
        const DbStats &s = db.stats();
        printf("match parity: %llu queries, %llu mismatches (all %zu police keys in %.0f ms); police memo %llu/%llu,"
               " keys scanned %llu\n",
               (unsigned long long)n, (unsigned long long)bad, im.police_keys.size(), t_all,
               (unsigned long long)s.police_memo_hits, (unsigned long long)s.police_queries,
               (unsigned long long)s.police_keys_scanned);
        CHECK(bad == 0);
        // the sparse index across block boundaries: every block whose last key continues in the next block
        uint32_t splits = 0, sbad = 0;
        for (uint32_t b = 0; b + 1 < (im.h->wave_key_count + 255) / 256; b++)
        {
            const G6sbWaveKey &a = im.keys[b * 256 + 255], &z = im.keys[b * 256 + 256];
            if (a.mode != z.mode || a.stream_id != z.stream_id)
                continue;
            splits++;
            for (const G6sbWaveKey *k : {&a, &z})
            {
                const Q q{k->mode, k->stream_id, k->stream_index < 0 ? 1 : (int32_t)k->stream_index, k->duration_ms};
                sbad += !same_match(db, im, q, 16, true) || !same_match(db, im, q, 16, false);
            }
        }
        printf("block splits: %u same-identity boundaries, %u mismatches\n", splits, sbad);
        CHECK(splits > 0 && sbad == 0);
    }

    // ---- 5. the Phase 2 capture and matches.log ----
    for (const char *capture : phase2)
    {
        if (!matches)
            break;
        std::vector<std::string> cl = load_lines(capture), ml = load_lines(matches);
        // distinct sample keys of the capture
        std::map<std::tuple<uint32_t, uint32_t, int32_t, uint32_t>, uint32_t> keys;
        uint32_t samples = 0;
        for (const std::string &l : cl)
            if (l.rfind("sample ", 0) == 0)
            {
                samples++;
                const uint32_t mode = (uint32_t)num(l, "mode"), id = (uint32_t)num(l, "streamId");
                const int32_t qi = (int32_t)num(l, "queryIndex");
                const uint32_t dur = (uint32_t)snum(l, "durationMs");
                keys[{mode, id, qi, dur}]++;
            }
        // its block of matches.log
        std::string base = capture;
        const size_t sl = base.find_last_of("/\\");
        if (sl != std::string::npos)
            base = base.substr(sl + 1);
        bool in = false;
        uint32_t entries = 0, ok = 0, track_same = 0, cand1 = 0;
        for (const std::string &l : ml)
        {
            if (l.rfind("capture=", 0) == 0)
            {
                in = l.find(base) != std::string::npos;
                continue;
            }
            if (!in || l.rfind("id=", 0) != 0)
                continue;
            entries++;
            const Q q{(uint8_t)num(l, "mode"), (uint32_t)num(l, "id"), (int32_t)num(l, "index"),
                      (uint32_t)num(l, "duration")};
            const uint32_t want = (uint32_t)num(l, "candidates");
            uint32_t mt[16], pt[16];
            int vm, vp;
            const uint32_t km = db.match_media(q.mode, q.id, q.idx, q.dur, mt, nullptr, 16, &vm);
            const uint32_t kp = db.match_police(q.mode, q.id, q.idx, q.dur, pt, nullptr, 16, &vp);
            bool good = km + kp == want && keys.count({q.mode, q.id, q.idx, q.dur}) == 1;
            if (good && want == 1)
            {
                cand1++;
                const uint32_t track = km ? mt[0] : pt[0];
                G6sbTrack t;
                good = db.track(track, t);
                const std::string ch = json_str(l, "channel");
                const char *chn = t.channel == SUBS_CH_RADIO ? "RADIO" : t.channel == SUBS_CH_MUSIC ? "MUSIC" : "POLICE";
                good = good && ch == chn;
                track_same += (uint32_t)strtoul(l.substr(l.find("\"track\": ") + 9).c_str(), nullptr, 10) == track;
                const uint32_t pos = (uint32_t)strtoul(l.substr(l.find("\"position\": ") + 12).c_str(), nullptr, 10);
                G6sbCue c;
                const uint32_t ci = db.cue_at(t, pos, &c);
                char buf[1024] = {0};
                if (ci != G6SB_NONE)
                    db.read_string(c.zh_off, buf, sizeof(buf));
                good = good && json_str(l, "zh") == buf;
                printf("  %-6s track %6u pos %6u: %s\n", chn, track, pos, buf);
            }
            ok += good;
        }
        printf("phase 2 capture %s: %u samples, %zu distinct keys; matches.log %u entries, %u agree (%u single"
               " matches, %u with the same track index)\n",
               base.c_str(), samples, keys.size(), entries, ok, cand1, track_same);
        CHECK(entries == keys.size() && entries > 0 && ok == entries);
    }

    // ---- 6. the Phase 2B audible captures through the tracker ----
    RenderRig rig;
    const bool have_font = rig.init(font_path);
    CHECK(have_font);
    struct Want
    {
        const char *stamp;
        uint32_t music, radio, none, police;
    };
    static const Want wants[] = {{"222013", 64, 0, 0, 9},    {"222045", 63, 0, 1, 0},  {"222152", 120, 0, 0, 21},
                                 {"222448", 49, 70, 1, 29}, {"222723", 120, 0, 0, 27}};
    SubFrameState best_st;
    TextSlab best_slab;
    uint32_t best_score = 0;
    subs_state_init(&best_st);
    best_slab.clear();
    for (const char *path : audible)
    {
        std::vector<Window> ws = parse_audible(path);
        const Want *w = nullptr;
        for (const Want &x : wants)
            if (strstr(path, x.stamp))
                w = &x;
        RageTracker tr;
        TrackerConfig tc;
        tr.init(&db, tc);
        uint32_t music = 0, radio = 0, none = 0, multi = 0, tie = 0, police = 0, changed = 0;
        uint32_t t_ms = 1000000;
        for (Window &win : ws)
        {
            PassResult r;
            changed += tr.observe(win.rows.data(), (uint32_t)win.rows.size(), t_ms, nullptr, &r);
            if (r.choice == MC_SELECTED)
                (r.channel == SUBS_CH_MUSIC ? music : radio)++;
            else
                none++, multi += r.choice == MC_MULTIPLE_PATHS, tie += r.choice == MC_TIE;
            police += r.police_timed;
            const SubFrameState &st = tr.state();
            const uint32_t score = (st.media.track_idx != G6SB_NONE ? 2u : 0u) + st.police.count +
                                   ((st.media.flags & SUBS_MEDIA_F_CUE) ? 2u : 0u);
            if (score > best_score && st.police.count >= 2 && (st.media.flags & SUBS_MEDIA_F_CUE))
                best_score = score, best_st = st, best_slab = tr.slab();
            t_ms += 250;
        }
        const char *name = strrchr(path, '\\') ? strrchr(path, '\\') + 1
                           : strrchr(path, '/')  ? strrchr(path, '/') + 1
                                                 : path;
        printf("audible %s: %zu windows, display music %u / radio %u / none %u (multiple paths %u, tie %u), police"
               " timed %u, %u state changes",
               name, ws.size(), music, radio, none, multi, tie, police, changed);
        if (w)
        {
            const bool ok = music == w->music && radio == w->radio && none == w->none && police == w->police;
            printf(" - expected %u / %u / %u, police %u: %s\n", w->music, w->radio, w->none, w->police,
                   ok ? "equal" : "DIFFERENT");
            CHECK(ok);
        }
        else
            printf("\n");
        const SubFrameState &st = tr.state();
        if (st.media.track_idx != G6SB_NONE)
        {
            const G6sbTrack *t = db.media_track(st.media.track_idx);
            printf("  last media: %s track %u \"%s\" / \"%s\", cue %s\n",
                   t && t->channel == SUBS_CH_RADIO ? "radio" : "music", st.media.track_idx,
                   db.media_string(st.media.title_off), db.media_string(st.media.meta_off),
                   (st.media.flags & SUBS_MEDIA_F_CUE) ? db.media_string(st.media.cur.zh_off) : "-");
        }
    }

    // ---- 7. TextSource parity on a replayed snapshot (media cue + police lines) ----
    if (have_font)
    {
        if (best_score)
        {
            for (uint32_t i = 0; i < best_st.police.count; i++)
            {
                const SubPoliceLine &l = best_st.police.lines[i];
                const char *zh = best_slab.find(l.zh_off);
                printf("  police line %u: track %u %s\n", i, l.track_idx, zh ? zh : db.media_string(l.zh_off));
            }
            render_parity(rig, im, db, best_st, best_slab, "replayed snapshot");
        }
        // a synthetic snapshot through the tracker's own builders: a music cue and four police lines with metadata
        RageTracker tr;
        TrackerConfig tc;
        tr.init(&db, tc);
        uint32_t music = G6SB_NONE;
        for (uint32_t t = 0; t < im.h->track_count && music == G6SB_NONE; t++)
            if (im.tracks[t].channel == SUBS_CH_MUSIC && im.tracks[t].cue_count > 4 && im.tracks[t].title_off)
                music = t;
        CHECK(music != G6SB_NONE);
        const G6sbTrack &mt = im.tracks[music];
        const G6sbCue &c2 = im.cues[mt.cue_start + 2];
        tr.set_media(music, c2.start_ms + 10, 4999000); // one second before the snapshot: the fade-ins are complete
        SubFrameState st = tr.state();
        uint32_t nl = 0;
        for (uint32_t t = im.h->track_count - 1; t > 0 && nl < 4; t -= 97)
        {
            const G6sbTrack &pt = im.tracks[t];
            if (pt.channel != SUBS_CH_POLICE || pt.police_idx == G6SB_NONE || !pt.cue_count)
                continue;
            const G6sbPoliceMeta &pm = im.police[pt.police_idx];
            if (!pm.unit_off || !pm.location_off)
                continue;
            SubPoliceLine ln;
            uint8_t cat;
            bool meta;
            CHECK(tr.police_line(t, im.cues[pt.cue_start].start_ms, ln, cat, meta) && meta);
            ln.since_ms = 5000000 - 400 * nl, ln.last_seen_ms = 5000000, ln.flags = SUBS_POLICE_F_ACTIVE;
            st.police.lines[nl++] = ln;
        }
        st.police.count = (uint8_t)nl;
        st.now_ms = 5000000;
        CHECK(nl == 4);
        // the slab from the same rules the tracker uses
        RageTracker t2;
        t2.init(&db, tc);
        TextSlab slab;
        slab.clear();
        char buf[1024];
        for (uint32_t i = 0; i < nl; i++)
        {
            const SubPoliceLine &l = st.police.lines[i];
            for (uint32_t off : {l.zh_off, l.src_off, l.code_off, l.unit_off, l.location_off, l.vehicle_off,
                                 l.color_off})
                if (off && !db.media_string(off))
                {
                    const int32_t n = db.read_string(off, buf, sizeof(buf));
                    CHECK(n >= 0 && slab.add(off, buf, (uint32_t)n));
                }
        }
        printf("  synthetic snapshot: slab %u strings, %u bytes\n", slab.count, slab.used);
        render_parity(rig, im, db, st, slab, "synthetic snapshot");
        // a missing slab: police text reads as empty, the media zone is unaffected
        TextSlab empty;
        empty.clear();
        DbText dt;
        dt.db = &db, dt.slab = &empty;
        DrawList *dl = new DrawList();
        LayoutResult r;
        build_layout(st, dt.source(), rig.cfg, st.now_ms, 3840, 2160, rig.r->cache(), *dl, r);
        CHECK(dl->dropped == 0 && r.left_visible);
        delete dl;
    }

    // ---- 8. failures ----
    {
        std::vector<uint8_t> img = im.d;
        MemIo mio;
        mio.p = img.data(), mio.size = img.size();
        G6sbHeader *h = (G6sbHeader *)img.data();
        const G6sbHeader h0 = *h;
        const auto try_open = [&](uint32_t flags = 0) {
            SubsDbReader r;
            CountingAlloc a;
            const DbAlloc al = a.get();
            const int rc = r.open(mio.io(), &al, flags);
            const bool clean = rc == G6SB_OK || a.live == 0;
            r.close();
            CHECK(clean && a.live == 0);
            return rc;
        };
        int fails = 0;
        const auto expect = [&](const char *what, int got, int want) {
            printf("  %-44s -> %d (expected %d)\n", what, got, want);
            CHECK(got == want);
            fails += got != want;
        };
        expect("unchanged image", try_open(), G6SB_OK);
        h->magic ^= 1u;
        expect("magic", try_open(), G6SB_ERR_MAGIC);
        *h = h0, h->version = 2;
        expect("version", try_open(), G6SB_ERR_VERSION);
        *h = h0, h->title_id[3] = 'X';
        expect("title", try_open(), G6SB_ERR_TARGET);
        *h = h0, h->file_size = (uint32_t)img.size() + 4u;
        expect("file size beyond the file", try_open(), G6SB_ERR_SIZE);
        *h = h0, h->strings_off += 2u;
        expect("misaligned section", try_open(), G6SB_ERR_SECTION);
        *h = h0, h->police_off = h->track_off;
        expect("overlapping sections (reference: accepted)", try_open(), DB_ERR_LAYOUT);
        *h = h0, h->flags |= G6SB_F_STRINGS_LZ4;
        expect("LZ4 pool", try_open(), DB_ERR_FORMAT);
        *h = h0;
        // a pool byte: CRC; with the fast open the image is structurally fine
        const size_t pb = h0.strings_off + h0.strings_size / 2u;
        const uint8_t keep = img[pb];
        img[pb] = keep == 'A' ? 'B' : 'A';
        if (img[pb - 1] == 0 || keep == 0)
            img[pb] = keep; // never a terminator
        else
        {
            expect("pool byte", try_open(), G6SB_ERR_CRC);
            expect("pool byte, fast open", try_open(DB_OPEN_SKIP_CRC), G6SB_OK);
        }
        img[pb] = keep;
        // row faults with a correct CRC: the reader and the reference agree
        const auto row_case = [&](const char *what, size_t off, const void *bytes, size_t n, int want) {
            std::vector<uint8_t> save(img.begin() + off, img.begin() + off + n);
            memcpy(img.data() + off, bytes, n);
            fix_crc(img);
            const int ref = Image::validate(img.data(), img.size());
            const int got = try_open();
            printf("  %-44s -> %d (reference %d, expected %d)\n", what, got, ref, want);
            CHECK(got == want);
            memcpy(img.data() + off, save.data(), n);
            *h = h0;
            return ref;
        };
        {
            G6sbTrack t = im.tracks[1234];
            t.channel = 0;
            CHECK(row_case("track channel 0", h0.track_off + 1234u * 24u, &t, 24, G6SB_ERR_TRACK) == G6SB_ERR_TRACK);
            G6sbCue c = im.cues[777];
            c.end_ms = c.start_ms;
            CHECK(row_case("cue end == start", h0.cue_off + 777u * 20u, &c, 20, G6SB_ERR_CUE) == G6SB_ERR_CUE);
            G6sbPoliceMeta p = im.police[55];
            p.priority = 9;
            CHECK(row_case("police priority 9", h0.police_off + 55u * 24u, &p, 24, G6SB_ERR_POLICE) ==
                  G6SB_ERR_POLICE);
            uint32_t ki = 1000;
            while (im.keys[ki].stream_id == im.keys[ki + 1].stream_id)
                ki++;
            G6sbWaveKey two[2] = {im.keys[ki + 1], im.keys[ki]};
            CHECK(row_case("key order", h0.wave_key_off + ki * 16u, two, 32, G6SB_ERR_WAVE) == G6SB_ERR_WAVE);
            // a media cue pointing inside a string (the reference accepts this; the paged reader requires string starts)
            uint32_t mc = G6SB_NONE;
            for (uint32_t t = 0; t < im.h->track_count && mc == G6SB_NONE; t++)
                if (im.tracks[t].channel == SUBS_CH_MUSIC && im.tracks[t].cue_count)
                    for (uint32_t k = 0; k < im.tracks[t].cue_count && mc == G6SB_NONE; k++)
                    {
                        const G6sbCue &c3 = im.cues[im.tracks[t].cue_start + k];
                        if (c3.zh_off && strlen(im.str(c3.zh_off)) > 3)
                            mc = im.tracks[t].cue_start + k;
                    }
            G6sbCue c4 = im.cues[mc];
            c4.zh_off += 1;
            row_case("media string offset inside a string", h0.cue_off + (size_t)mc * 20u, &c4, 20, G6SB_ERR_STRINGS);
        }
        fix_crc(img);
        // read failures at offsets in every section
        for (uint64_t at : {(uint64_t)0, (uint64_t)h0.wave_key_off + 100000u, (uint64_t)h0.track_off + 5u,
                            (uint64_t)h0.cue_off + 999u, (uint64_t)h0.police_off, (uint64_t)h0.strings_off + 123456u,
                            (uint64_t)h0.file_size - 1u})
        {
            mio.fail_at = at;
            const int rc = try_open();
            CHECK(rc == DB_ERR_IO);
            fails += rc != DB_ERR_IO;
        }
        mio.fail_at = UINT64_MAX;
        // allocation failures at every allocation of the open pass
        {
            SubsDbReader r;
            CountingAlloc a;
            const DbAlloc al = a.get();
            CHECK(r.open(mio.io(), &al) == G6SB_OK);
            const uint64_t total = a.calls;
            r.close();
            uint32_t nomem = 0;
            for (uint64_t k = 0; k < total; k++)
            {
                SubsDbReader r2;
                CountingAlloc a2;
                a2.fail_after = k;
                const DbAlloc al2 = a2.get();
                const int rc = r2.open(mio.io(), &al2);
                nomem += rc == DB_ERR_NOMEM && a2.live == 0;
            }
            printf("  allocation failure at each of %llu allocations: %u clean DB_ERR_NOMEM\n",
                   (unsigned long long)total, nomem);
            CHECK(nomem == total);
        }
        printf("failure cases: %d unexpected\n", fails);
        // a closed reader answers nothing and a second open is refused
        SubsDbReader r;
        uint32_t o[4];
        int v = 99;
        CHECK(r.match_police(0, 1, 0, 1, o, nullptr, 4, &v) == 0 && v == G6SB_MATCH_NONE);
        CHECK(r.open(mio.io()) == G6SB_OK && r.open(mio.io()) == DB_ERR_STATE);
    }

    // ---- 9. the seqlock ----
    {
        SubsChannel ch;
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> torn{0}, reads{0};
        std::thread writer([&] {
            SubFrameState st;
            TextSlab sl;
            subs_state_init(&st);
            sl.clear();
            for (uint32_t i = 1; !stop.load(); i++)
            {
                st.now_ms = i, st.flags = i * 7u, st.media.pos_ms = i * 13u;
                sl.count = 0, sl.used = 0;
                sl.data[0] = (char)i, sl.data[TextSlab::kBytes - 1] = (char)(i * 3u);
                ch.publish(st, sl);
            }
        });
        SubsSnapshot snap;
        const auto t0 = Clock::now();
        while (ms_since(t0) < 300)
        {
            if (!ch.read(snap))
                continue;
            reads++;
            const uint32_t i = snap.st.now_ms;
            if (i && (snap.st.flags != i * 7u || snap.st.media.pos_ms != i * 13u || snap.slab.data[0] != (char)i ||
                      snap.slab.data[TextSlab::kBytes - 1] != (char)(i * 3u)))
                torn++;
        }
        stop = true;
        writer.join();
        printf("seqlock: %llu reads under a concurrent writer, %llu torn\n", (unsigned long long)reads.load(),
               (unsigned long long)torn.load());
        CHECK(torn == 0 && reads > 100);
    }

    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
