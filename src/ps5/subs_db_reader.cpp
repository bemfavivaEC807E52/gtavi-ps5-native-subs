// subs_db_reader.cpp - see subs_db_reader.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs_db_reader.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm> // std::min only (inline); sorting is heap_sort below

namespace subs
{
namespace
{

// Heapsort: O(n log n), no recursion, and no out-of-line libc++ instantiation (the PS5 module links no libc++).
template <typename T, typename Less> void heap_sort(T *a, uint32_t n, Less less)
{
    const auto sift = [&](uint32_t i, uint32_t end) {
        for (;;)
        {
            uint32_t c = 2u * i + 1u;
            if (c >= end)
                return;
            if (c + 1u < end && less(a[c], a[c + 1u]))
                c++;
            if (!less(a[i], a[c]))
                return;
            const T t = a[i];
            a[i] = a[c], a[c] = t;
            i = c;
        }
    };
    for (uint32_t i = n / 2u; i-- > 0u;)
        sift(i, n);
    for (uint32_t end = n; end > 1u;)
    {
        end--;
        const T t = a[0];
        a[0] = a[end], a[end] = t;
        sift(0, end);
    }
}

struct CrcTable
{
    uint32_t t[8][256];
    constexpr CrcTable() : t()
    {
        for (uint32_t i = 0; i < 256u; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256u; i++)
            for (int s = 1; s < 8; s++)
                t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFFu];
    }
};
constexpr CrcTable kCrc{};

constexpr uint32_t kIdMask = 0x1FFFFFFFu;

inline uint32_t composite(uint8_t mode, uint32_t stream_id)
{
    return ((uint32_t)mode << 29) | (stream_id & kIdMask);
}

// g6sb_validate_tables' key order
inline bool key_before(const G6sbWaveKey &a, const G6sbWaveKey &z)
{
    return a.mode != z.mode                   ? a.mode < z.mode
           : a.stream_id != z.stream_id       ? a.stream_id < z.stream_id
           : a.stream_index != z.stream_index ? a.stream_index < z.stream_index
           : a.duration_ms != z.duration_ms   ? a.duration_ms < z.duration_ms
                                              : a.track_idx <= z.track_idx;
}

inline bool media_channel(uint8_t ch)
{
    return ch == SUBS_CH_RADIO || ch == SUBS_CH_MUSIC;
}

// the candidate ranking of g6sb_match_wave_closest, fed one key at a time (same statements, same order)
struct Ranker
{
    uint32_t tr[G6SB_MATCH_RANK_MAX], dl[G6SB_MATCH_RANK_MAX], k = 0;

    void push(const G6sbWaveKey *w, int32_t stream_index, uint32_t duration_ms, uint32_t tol_ms)
    {
        if (w->stream_index != -1 && (int32_t)w->stream_index != stream_index)
            return;
        const uint32_t d = w->duration_ms > duration_ms ? w->duration_ms - duration_ms : duration_ms - w->duration_ms;
        if (d > tol_ms)
            return;
        uint32_t j = 0;
        while (j < k && tr[j] != w->track_idx)
            j++;
        if (j < k)
        {
            if (d >= dl[j])
                return;
        }
        else if (k < G6SB_MATCH_RANK_MAX)
            j = k++;
        else if (d < dl[k - 1u])
            j = k - 1u;
        else
            return;
        while (j > 0u && dl[j - 1u] > d)
        {
            tr[j] = tr[j - 1u], dl[j] = dl[j - 1u];
            j--;
        }
        tr[j] = w->track_idx, dl[j] = d;
    }
    uint32_t finish(uint32_t *out, uint32_t *delta_out, uint32_t max_out, int *verdict) const
    {
        if (verdict)
            *verdict = k == 0u ? G6SB_MATCH_NONE : k == 1u ? G6SB_MATCH_UNIQUE : dl[1] == dl[0] ? G6SB_MATCH_TIED
                                                                                              : G6SB_MATCH_NEAR;
        const uint32_t m = k < max_out ? k : max_out;
        for (uint32_t i = 0; i < m; i++)
        {
            if (out)
                out[i] = tr[i];
            if (delta_out)
                delta_out[i] = dl[i];
        }
        return m;
    }
};

void *default_alloc(void *, size_t n)
{
    return malloc(n);
}
void default_release(void *, void *p, size_t)
{
    free(p);
}

struct Interval // a run of resident cues: original [start, end) at local base
{
    uint32_t start, end, base;
};

} // namespace

uint32_t db_crc32(uint32_t crc, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (n && ((uintptr_t)p & 7u))
    {
        crc = (crc >> 8) ^ kCrc.t[0][(crc ^ *p++) & 0xFFu];
        n--;
    }
    while (n >= 8u)
    {
        uint32_t lo, hi;
        memcpy(&lo, p, 4);
        memcpy(&hi, p + 4, 4);
        lo ^= crc;
        crc = kCrc.t[7][lo & 0xFFu] ^ kCrc.t[6][(lo >> 8) & 0xFFu] ^ kCrc.t[5][(lo >> 16) & 0xFFu] ^
              kCrc.t[4][lo >> 24] ^ kCrc.t[3][hi & 0xFFu] ^ kCrc.t[2][(hi >> 8) & 0xFFu] ^
              kCrc.t[1][(hi >> 16) & 0xFFu] ^ kCrc.t[0][hi >> 24];
        p += 8;
        n -= 8u;
    }
    while (n--)
        crc = (crc >> 8) ^ kCrc.t[0][(crc ^ *p++) & 0xFFu];
    return ~crc;
}

// ---------------------------------------------------------------------------------------------------------------------
// memory

void *SubsDbReader::mem_alloc(size_t n)
{
    void *p = n ? al_.alloc(al_.ctx, n) : nullptr;
    if (p)
    {
        live_bytes_ += n;
        if (live_bytes_ > st_.peak_bytes)
            st_.peak_bytes = live_bytes_;
    }
    return p;
}

void SubsDbReader::mem_free(void *p, size_t n)
{
    if (!p)
        return;
    al_.release(al_.ctx, p, n);
    live_bytes_ -= n;
}

SubsDbReader::~SubsDbReader()
{
    close();
}

void SubsDbReader::close()
{
    if (al_.release)
    {
        mem_free(block_max_, (size_t)nblocks_ * 4u);
        mem_free(mkeys_, (size_t)cap_mkeys_ * sizeof(G6sbWaveKey));
        mem_free(mtracks_, (size_t)cap_mtracks_ * sizeof(MediaTrack));
        mem_free(mcues_, (size_t)nmcues_ * sizeof(G6sbCue));
        mem_free(str_off_, (size_t)cap_str_ * 4u);
        mem_free(str_pos_, (size_t)cap_str_ * 4u);
        for (uint32_t i = 0; i < narena_; i++)
            mem_free(arena_[i], kArenaBlockBytes);
        mem_free(page_mem_, (size_t)kPages * kPageBytes);
    }
    block_max_ = nullptr, nblocks_ = 0;
    mkeys_ = nullptr, nmkeys_ = 0, cap_mkeys_ = 0;
    mtracks_ = nullptr, nmtracks_ = 0, cap_mtracks_ = 0;
    mcues_ = nullptr, nmcues_ = 0;
    str_off_ = nullptr, str_pos_ = nullptr, nstr_ = 0, cap_str_ = 0;
    for (uint32_t i = 0; i < kArenaBlocksMax; i++)
        arena_[i] = nullptr;
    narena_ = 0;
    page_mem_ = nullptr;
    memset(pages_, 0, sizeof(pages_));
    memset(memo_, 0, sizeof(memo_));
    stamp_ = 0, memo_stamp_ = 0;
    open_ = false;
}

// ---------------------------------------------------------------------------------------------------------------------
// open

int SubsDbReader::open(const DbIo &io, const DbAlloc *alloc, uint32_t flags)
{
    if (open_)
        return DB_ERR_STATE;
    close();
    io_ = io;
    if (alloc && alloc->alloc && alloc->release)
        al_ = *alloc;
    else
        al_.ctx = nullptr, al_.alloc = default_alloc, al_.release = default_release;
    st_ = DbStats();
    live_bytes_ = 0;
    memset(&hdr_, 0, sizeof(hdr_));
    const int rc = open_pass(flags);
    if (rc != G6SB_OK)
    {
        const uint64_t peak = st_.peak_bytes;
        close();
        st_.peak_bytes = peak;
        return rc;
    }
    st_.resident_bytes = live_bytes_;
    open_ = true;
    return G6SB_OK;
}

// scratch blocks of the open pass, freed on every exit
struct OpenScratch
{
    SubsDbReader *r;
    uint8_t *buf = nullptr;
    Interval *iv = nullptr;
    size_t iv_bytes = 0;
    uint32_t *order = nullptr;
    size_t order_bytes = 0;
    ~OpenScratch()
    {
        r->mem_free(buf, SubsDbReader::kChunkBytes);
        r->mem_free(iv, iv_bytes);
        r->mem_free(order, order_bytes);
    }
};

int SubsDbReader::open_pass(uint32_t flags)
{
    if (!io_.read_at)
        return DB_ERR_IO;
    if (io_.size < sizeof(G6sbHeader))
        return G6SB_ERR_SIZE;
    {
        uint8_t hb[sizeof(G6sbHeader)];
        st_.open_reads++;
        if (io_.read_at(io_.ctx, hb, sizeof(hb), 0) != (int64_t)sizeof(hb))
            return DB_ERR_IO;
        st_.open_bytes += sizeof(hb);
        memcpy(&hdr_, hb, sizeof(hb));
    }
    const G6sbHeader &h = hdr_;
    // g6sb_validate_header, in its order; the raw pool's framing is checked when the pool streams by
    if (h.magic != G6SB_MAGIC)
        return G6SB_ERR_MAGIC;
    if (h.version != G6SB_VERSION || h.header_size != sizeof(G6sbHeader))
        return G6SB_ERR_VERSION;
    if (h.file_size < sizeof(G6sbHeader) || (uint64_t)h.file_size > io_.size)
        return G6SB_ERR_SIZE;
    if (!g6sb_title_id_ok(h.title_id) || h.game_version == 0u || h.duration_tol_ms > G6SB_DURATION_TOL_MAX)
        return G6SB_ERR_TARGET;
    const uint32_t hs = h.header_size, fs = h.file_size;
    const uint64_t key_bytes = (uint64_t)h.wave_key_count * sizeof(G6sbWaveKey),
                   track_bytes = (uint64_t)h.track_count * sizeof(G6sbTrack),
                   cue_bytes = (uint64_t)h.cue_count * sizeof(G6sbCue),
                   police_bytes = (uint64_t)h.police_count * sizeof(G6sbPoliceMeta);
    if (!g6sb_section_ok(h.wave_key_off, key_bytes, hs, fs) || !g6sb_section_ok(h.track_off, track_bytes, hs, fs) ||
        !g6sb_section_ok(h.cue_off, cue_bytes, hs, fs) || !g6sb_section_ok(h.police_off, police_bytes, hs, fs) ||
        !g6sb_section_ok(h.strings_off, h.strings_stored_size, hs, fs))
        return G6SB_ERR_SECTION;
    if (h.strings_size == 0u || h.strings_size > G6SB_STRINGS_MAX)
        return G6SB_ERR_STRINGS;
    if (h.flags & G6SB_F_STRINGS_LZ4)
        return DB_ERR_FORMAT;
    if (h.strings_stored_size != h.strings_size)
        return G6SB_ERR_STRINGS;
    // the v1 order, which lets one forward pass collect everything
    if (h.wave_key_off + key_bytes > h.track_off || h.track_off + track_bytes > h.cue_off ||
        h.cue_off + cue_bytes > h.police_off || h.police_off + police_bytes > h.strings_off)
        return DB_ERR_LAYOUT;
    const uint32_t S = h.strings_size;
    const bool check_crc = !(flags & DB_OPEN_SKIP_CRC);

    OpenScratch sc{this};
    sc.buf = (uint8_t *)mem_alloc(kChunkBytes);
    if (!sc.buf)
        return DB_ERR_NOMEM;
    nblocks_ = (h.wave_key_count + kKeysPerBlock - 1u) / kKeysPerBlock;
    if (nblocks_)
    {
        block_max_ = (uint32_t *)mem_alloc((size_t)nblocks_ * 4u);
        if (!block_max_)
            return nblocks_ = 0, DB_ERR_NOMEM;
    }
    st_.key_blocks = nblocks_;

    uint64_t pos = hs;
    uint32_t crc = 0;
    int err = G6SB_OK; // the first table error; the pass still completes the CRC (the stored-CRC check comes first)
    const auto fill = [&](uint32_t n) -> const uint8_t * {
        st_.open_reads++;
        if (io_.read_at(io_.ctx, sc.buf, n, pos) != (int64_t)n)
            return nullptr;
        st_.open_bytes += n;
        if (check_crc)
            crc = db_crc32(crc, sc.buf, n);
        pos += n;
        return sc.buf;
    };
    const auto skip_to = [&](uint64_t off) -> bool {
        while (pos < off)
        {
            const uint64_t left = off - pos;
            if (!fill(left < kChunkBytes ? (uint32_t)left : kChunkBytes))
                return false;
        }
        return true;
    };
    const auto fail = [&](int e) {
        if (err == G6SB_OK)
            err = e;
    };
    // a table error with no CRC to finish ends the pass at once
    const auto stop_early = [&]() { return err != G6SB_OK && !check_crc; };
    const auto grow = [&](void *&p, uint32_t &cap, uint32_t need, size_t elem) -> bool {
        if (need <= cap)
            return true;
        uint32_t nc = cap ? cap * 2u : 256u;
        while (nc < need)
            nc *= 2u;
        void *q = mem_alloc((size_t)nc * elem);
        if (!q)
            return false;
        if (p)
            memcpy(q, p, (size_t)cap * elem);
        mem_free(p, (size_t)cap * elem);
        p = q, cap = nc;
        return true;
    };

    // ---- wave keys: order, bounds, the sparse index, the media rows ----
    if (!skip_to(h.wave_key_off))
        return DB_ERR_IO;
    {
        const uint32_t per = kChunkBytes / sizeof(G6sbWaveKey);
        G6sbWaveKey prev = {};
        for (uint32_t i = 0; i < h.wave_key_count;)
        {
            const uint32_t n = std::min(per, h.wave_key_count - i);
            const uint8_t *p = fill(n * (uint32_t)sizeof(G6sbWaveKey));
            if (!p)
                return DB_ERR_IO;
            for (uint32_t j = 0; j < n && err == G6SB_OK; j++)
            {
                G6sbWaveKey k;
                memcpy(&k, p + (size_t)j * sizeof(k), sizeof(k));
                const uint32_t idx = i + j;
                // stream_id above 29 bits never matches (queries are masked) and would break the sparse index order
                if (k.track_idx >= h.track_count || k.mode >= G6SB_MODE_COUNT || k.stream_id > kIdMask ||
                    (idx > 0u && !key_before(prev, k)))
                {
                    fail(G6SB_ERR_WAVE);
                    break;
                }
                prev = k;
                if ((idx % kKeysPerBlock) == kKeysPerBlock - 1u || idx + 1u == h.wave_key_count)
                    block_max_[idx / kKeysPerBlock] = composite(k.mode, k.stream_id);
                if (media_channel(k.channel))
                {
                    void *v = mkeys_;
                    if (!grow(v, cap_mkeys_, nmkeys_ + 1u, sizeof(G6sbWaveKey)))
                        return DB_ERR_NOMEM;
                    mkeys_ = (G6sbWaveKey *)v;
                    mkeys_[nmkeys_++] = k;
                }
            }
            if (stop_early())
                return err;
            i += n;
        }
    }

    // ---- tracks ----
    if (!skip_to(h.track_off))
        return DB_ERR_IO;
    {
        const uint32_t per = kChunkBytes / sizeof(G6sbTrack);
        for (uint32_t i = 0; i < h.track_count;)
        {
            const uint32_t n = std::min(per, h.track_count - i);
            const uint8_t *p = fill(n * (uint32_t)sizeof(G6sbTrack));
            if (!p)
                return DB_ERR_IO;
            for (uint32_t j = 0; j < n && err == G6SB_OK; j++)
            {
                G6sbTrack t;
                memcpy(&t, p + (size_t)j * sizeof(t), sizeof(t));
                if (!row_ok(t))
                {
                    fail(G6SB_ERR_TRACK);
                    break;
                }
                if (media_channel(t.channel))
                {
                    void *v = mtracks_;
                    if (!grow(v, cap_mtracks_, nmtracks_ + 1u, sizeof(MediaTrack)))
                        return DB_ERR_NOMEM;
                    mtracks_ = (MediaTrack *)v;
                    MediaTrack *mt = mtracks_;
                    mt[nmtracks_].idx = i + j;
                    mt[nmtracks_].local = 0;
                    mt[nmtracks_].t = t;
                    nmtracks_++;
                }
            }
            if (stop_early())
                return err;
            i += n;
        }
    }
    MediaTrack *mt = mtracks_;
    // every media key names a media track of its own channel (the format's "channel: SUBS_CH_* of the track")
    if (err == G6SB_OK)
        for (uint32_t i = 0; i < nmkeys_; i++)
        {
            const int m = media_index(mkeys_[i].track_idx);
            if (m < 0 || mt[m].t.channel != mkeys_[i].channel)
            {
                fail(G6SB_ERR_WAVE);
                break;
            }
        }
    if (stop_early())
        return err;
    // the resident cue runs: media tracks by first cue, overlapping groups merged
    uint32_t niv = 0;
    if (err == G6SB_OK && nmtracks_)
    {
        sc.order_bytes = (size_t)nmtracks_ * 4u;
        sc.iv_bytes = (size_t)nmtracks_ * sizeof(Interval);
        sc.order = (uint32_t *)mem_alloc(sc.order_bytes);
        sc.iv = (Interval *)mem_alloc(sc.iv_bytes);
        if (!sc.order || !sc.iv)
            return DB_ERR_NOMEM;
        for (uint32_t i = 0; i < nmtracks_; i++)
            sc.order[i] = i;
        heap_sort(sc.order, nmtracks_,
                  [mt](uint32_t a, uint32_t b) { return mt[a].t.cue_start < mt[b].t.cue_start; });
        uint64_t total = 0;
        for (uint32_t r = 0; r < nmtracks_; r++)
        {
            MediaTrack &m = mt[sc.order[r]];
            if (!m.t.cue_count)
                continue;
            const uint32_t s = m.t.cue_start, e = s + m.t.cue_count;
            if (niv && s < sc.iv[niv - 1u].end)
            {
                if (e > sc.iv[niv - 1u].end)
                    total += e - sc.iv[niv - 1u].end, sc.iv[niv - 1u].end = e;
            }
            else
            {
                sc.iv[niv].start = s, sc.iv[niv].end = e, sc.iv[niv].base = (uint32_t)total;
                niv++;
                total += e - s;
            }
            m.local = sc.iv[niv - 1u].base + (s - sc.iv[niv - 1u].start);
        }
        mem_free(sc.order, sc.order_bytes);
        sc.order = nullptr;
        nmcues_ = (uint32_t)total;
        if (nmcues_)
        {
            mcues_ = (G6sbCue *)mem_alloc((size_t)nmcues_ * sizeof(G6sbCue));
            if (!mcues_)
                return nmcues_ = 0, DB_ERR_NOMEM;
        }
    }

    // ---- cues ----
    if (!skip_to(h.cue_off))
        return DB_ERR_IO;
    {
        const uint32_t per = kChunkBytes / sizeof(G6sbCue);
        uint32_t ci = 0;
        for (uint32_t i = 0; i < h.cue_count;)
        {
            const uint32_t n = std::min(per, h.cue_count - i);
            const uint8_t *p = fill(n * (uint32_t)sizeof(G6sbCue));
            if (!p)
                return DB_ERR_IO;
            for (uint32_t j = 0; j < n && err == G6SB_OK; j++)
            {
                G6sbCue c;
                memcpy(&c, p + (size_t)j * sizeof(c), sizeof(c));
                if (c.end_ms <= c.start_ms || c.src_off >= S || c.zh_off >= S)
                {
                    fail(G6SB_ERR_CUE);
                    break;
                }
                const uint32_t idx = i + j;
                while (ci < niv && idx >= sc.iv[ci].end)
                    ci++;
                if (ci < niv && idx >= sc.iv[ci].start)
                    mcues_[sc.iv[ci].base + (idx - sc.iv[ci].start)] = c;
            }
            if (stop_early())
                return err;
            i += n;
        }
    }
    mem_free(sc.iv, sc.iv_bytes);
    sc.iv = nullptr;

    // ---- the media strings to keep: sorted, distinct, non-zero ----
    if (err == G6SB_OK)
    {
        const uint64_t refs = 2ull * nmtracks_ + 2ull * nmcues_;
        if (refs > 0xFFFFFFFFull / 2u)
            return DB_ERR_LIMIT;
        uint32_t *tmp = refs ? (uint32_t *)mem_alloc((size_t)refs * 4u) : nullptr;
        if (refs && !tmp)
            return DB_ERR_NOMEM;
        uint32_t n = 0;
        for (uint32_t i = 0; i < nmtracks_; i++)
        {
            if (mt[i].t.title_off)
                tmp[n++] = mt[i].t.title_off;
            if (mt[i].t.meta_off)
                tmp[n++] = mt[i].t.meta_off;
        }
        for (uint32_t i = 0; i < nmcues_; i++)
        {
            if (mcues_[i].src_off)
                tmp[n++] = mcues_[i].src_off;
            if (mcues_[i].zh_off)
                tmp[n++] = mcues_[i].zh_off;
        }
        heap_sort(tmp, n, [](uint32_t a, uint32_t b) { return a < b; });
        uint32_t u = 0;
        for (uint32_t i = 0; i < n; i++)
            if (u == 0u || tmp[i] != tmp[u - 1u])
                tmp[u++] = tmp[i];
        n = u;
        nstr_ = cap_str_ = n;
        if (n)
        {
            str_off_ = (uint32_t *)mem_alloc((size_t)n * 4u);
            if (!str_off_)
            {
                mem_free(tmp, (size_t)refs * 4u);
                return nstr_ = cap_str_ = 0, DB_ERR_NOMEM;
            }
            memcpy(str_off_, tmp, (size_t)n * 4u);
        }
        mem_free(tmp, (size_t)refs * 4u);
        if (n)
        {
            str_pos_ = (uint32_t *)mem_alloc((size_t)n * 4u);
            if (!str_pos_)
                return DB_ERR_NOMEM;
        }
    }

    // ---- police metadata ----
    if (!skip_to(h.police_off))
        return DB_ERR_IO;
    {
        const uint32_t per = kChunkBytes / sizeof(G6sbPoliceMeta);
        for (uint32_t i = 0; i < h.police_count;)
        {
            const uint32_t n = std::min(per, h.police_count - i);
            const uint8_t *p = fill(n * (uint32_t)sizeof(G6sbPoliceMeta));
            if (!p)
                return DB_ERR_IO;
            for (uint32_t j = 0; j < n && err == G6SB_OK; j++)
            {
                G6sbPoliceMeta m;
                memcpy(&m, p + (size_t)j * sizeof(m), sizeof(m));
                if (m.code_off >= S || m.unit_off >= S || m.vehicle_off >= S || m.color_off >= S ||
                    m.location_off >= S || m.priority >= SUBS_PRIO_COUNT || m.category >= SUBS_PCAT_COUNT)
                {
                    fail(G6SB_ERR_POLICE);
                    break;
                }
            }
            if (stop_early())
                return err;
            i += n;
        }
    }

    // ---- the string pool: framing, the kept strings ----
    if (!skip_to(h.strings_off))
        return DB_ERR_IO;
    {
        uint32_t next = 0;        // next kept string (index into str_off_)
        bool open_str = false;    // a kept string continues into the next chunk
        uint32_t cur_len = 0;     // its bytes so far
        uint32_t blk_used = 0;    // bytes used in the current (last) arena block
        uint8_t prev_byte = 0;    // the pool byte before the chunk
        uint64_t packed = 0;
        // append to the open string; a string stays contiguous: when the block cannot take the next bytes, the string
        // so far moves to a fresh block (the first call also allocates the first block)
        const auto put = [&](const uint8_t *src, uint32_t n) -> int {
            if (cur_len + n > kMaxString)
                return DB_ERR_LIMIT;
            if (narena_ == 0u || blk_used + n > kArenaBlockBytes)
            {
                if (narena_ == kArenaBlocksMax)
                    return DB_ERR_LIMIT;
                uint8_t *b = (uint8_t *)mem_alloc(kArenaBlockBytes);
                if (!b)
                    return DB_ERR_NOMEM;
                if (narena_ && cur_len)
                    memcpy(b, arena_[narena_ - 1u] + (blk_used - cur_len), cur_len);
                arena_[narena_++] = b;
                blk_used = cur_len;
                str_pos_[next] = (narena_ - 1u) << 16;
            }
            memcpy(arena_[narena_ - 1u] + blk_used, src, n);
            blk_used += n, cur_len += n;
            return G6SB_OK;
        };
        for (uint32_t c0 = 0; c0 < S;)
        {
            const uint32_t n = std::min(kChunkBytes, S - c0);
            const uint8_t *p = fill(n);
            if (!p)
                return DB_ERR_IO;
            if (c0 == 0u && p[0] != 0u)
                fail(G6SB_ERR_STRINGS);
            if (c0 + n == S && p[n - 1u] != 0u)
                fail(G6SB_ERR_STRINGS);
            uint32_t at = 0; // chunk position the kept strings have reached
            while (err == G6SB_OK)
            {
                if (!open_str)
                {
                    if (next >= nstr_ || str_off_[next] >= c0 + n)
                        break;
                    const uint32_t o = str_off_[next];
                    const uint8_t before = o == c0 ? prev_byte : p[o - c0 - 1u];
                    if (o < c0 + at || before != 0u) // inside the previous kept string, or not a string start
                    {
                        fail(G6SB_ERR_STRINGS);
                        break;
                    }
                    at = o - c0;
                    open_str = true, cur_len = 0;
                    // where the string starts; put() replaces it when the string moves to a new block
                    str_pos_[next] = narena_ && blk_used < kArenaBlockBytes ? ((narena_ - 1u) << 16) | blk_used : 0u;
                }
                const uint8_t *z = (const uint8_t *)memchr(p + at, 0, n - at);
                const uint32_t take = z ? (uint32_t)(z - (p + at)) + 1u : n - at;
                const int r = put(p + at, take);
                if (r != G6SB_OK)
                    return r;
                at += take;
                if (!z)
                    break; // continues in the next chunk
                packed += cur_len;
                open_str = false;
                next++;
            }
            prev_byte = p[n - 1u];
            if (stop_early())
                return err;
            c0 += n;
        }
        if (err == G6SB_OK && (open_str || next != nstr_))
            fail(G6SB_ERR_STRINGS);
        st_.media_string_bytes = packed;
    }
    if (!skip_to(fs))
        return DB_ERR_IO;
    if (check_crc && crc != h.content_crc32)
        return G6SB_ERR_CRC;
    if (err != G6SB_OK)
        return err;

    // the page cache replaces the read buffer
    mem_free(sc.buf, kChunkBytes);
    sc.buf = nullptr;
    page_mem_ = (uint8_t *)mem_alloc((size_t)kPages * kPageBytes);
    if (!page_mem_)
        return DB_ERR_NOMEM;
    st_.media_keys = nmkeys_, st_.media_tracks = nmtracks_, st_.media_cues = nmcues_, st_.media_strings = nstr_;
    return G6SB_OK;
}

// ---------------------------------------------------------------------------------------------------------------------
// resident lookups

bool SubsDbReader::row_ok(const G6sbTrack &t) const
{
    const uint32_t S = hdr_.strings_size;
    return (uint64_t)t.cue_start + t.cue_count <= hdr_.cue_count && t.title_off < S && t.meta_off < S &&
           (t.police_idx == G6SB_NONE || t.police_idx < hdr_.police_count) && t.channel != SUBS_CH_NONE &&
           t.channel < SUBS_CH_COUNT;
}

int SubsDbReader::media_index(uint32_t track_idx) const
{
    const MediaTrack *mt = mtracks_;
    uint32_t lo = 0, hi = nmtracks_;
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (mt[mid].idx < track_idx)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo < nmtracks_ && mt[lo].idx == track_idx ? (int)lo : -1;
}

uint32_t SubsDbReader::match_media(uint8_t mode, uint32_t stream_id, int32_t stream_index, uint32_t duration_ms,
                                   uint32_t *out, uint32_t *delta_out, uint32_t max_out, int *verdict,
                                   uint32_t min_tol_ms) const
{
    if (!open_)
    {
        if (verdict)
            *verdict = G6SB_MATCH_NONE;
        return 0;
    }
    const uint32_t tol = min_tol_ms > hdr_.duration_tol_ms ? min_tol_ms : hdr_.duration_tol_ms;
    return g6sb_match_wave_closest(mkeys_, nmkeys_, mode, stream_id, stream_index, duration_ms, tol, out, delta_out,
                                   max_out, verdict);
}

const G6sbTrack *SubsDbReader::media_track(uint32_t track_idx) const
{
    const int m = open_ ? media_index(track_idx) : -1;
    return m < 0 ? nullptr : &mtracks_[m].t;
}

const G6sbCue *SubsDbReader::media_cues(uint32_t track_idx, uint32_t &count) const
{
    count = 0;
    const int m = open_ ? media_index(track_idx) : -1;
    if (m < 0)
        return nullptr;
    const MediaTrack &t = mtracks_[m];
    if (!t.t.cue_count)
        return nullptr;
    count = t.t.cue_count;
    return mcues_ + t.local;
}

const char *SubsDbReader::media_string(uint32_t off) const
{
    if (off == 0u)
        return "";
    uint32_t lo = 0, hi = nstr_;
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (str_off_[mid] < off)
            lo = mid + 1u;
        else
            hi = mid;
    }
    if (lo >= nstr_ || str_off_[lo] != off)
        return nullptr;
    const uint32_t pos = str_pos_[lo];
    return (const char *)arena_[pos >> 16] + (pos & 0xFFFFu);
}

// ---------------------------------------------------------------------------------------------------------------------
// paged lookups

const uint8_t *SubsDbReader::page(uint64_t no, uint32_t &len)
{
    len = 0;
    if (!page_mem_)
        return nullptr;
    const uint64_t at = no * kPageBytes;
    if (at >= hdr_.file_size)
        return nullptr;
    uint32_t victim = 0;
    for (uint32_t i = 0; i < kPages; i++)
    {
        if (pages_[i].len && pages_[i].no == no)
        {
            pages_[i].stamp = ++stamp_;
            st_.page_hits++;
            len = pages_[i].len;
            return page_mem_ + (size_t)i * kPageBytes;
        }
        if (!pages_[i].len)
            victim = i;
        else if (pages_[victim].len && pages_[i].stamp < pages_[victim].stamp)
            victim = i;
    }
    const uint64_t left = hdr_.file_size - at;
    const uint32_t n = left < kPageBytes ? (uint32_t)left : kPageBytes;
    uint8_t *dst = page_mem_ + (size_t)victim * kPageBytes;
    st_.page_misses++;
    pages_[victim].len = 0;
    if (io_.read_at(io_.ctx, dst, n, at) != (int64_t)n)
        return nullptr;
    st_.page_bytes += n;
    pages_[victim].no = no, pages_[victim].len = n, pages_[victim].stamp = ++stamp_;
    len = n;
    return dst;
}

bool SubsDbReader::read_bytes(uint64_t off, void *dst, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    if (off + n > hdr_.file_size)
        return false;
    while (n)
    {
        uint32_t len;
        const uint8_t *pg = page(off / kPageBytes, len);
        const uint32_t in = (uint32_t)(off % kPageBytes);
        if (!pg || in >= len)
            return false;
        const uint32_t k = std::min(n, len - in);
        memcpy(d, pg + in, k);
        d += k, off += k, n -= k;
    }
    return true;
}

bool SubsDbReader::key(uint32_t i, G6sbWaveKey &out)
{
    return open_ && i < hdr_.wave_key_count &&
           read_bytes(hdr_.wave_key_off + (uint64_t)i * sizeof(G6sbWaveKey), &out, sizeof(out));
}

uint32_t SubsDbReader::police_scan(uint8_t mode, uint32_t stream_id, int32_t stream_index, uint32_t duration_ms,
                                   uint32_t *out, uint32_t *delta_out, uint32_t max_out, int *verdict)
{
    Ranker rk;
    const uint32_t q = composite(mode, stream_id);
    uint32_t lo = 0, hi = nblocks_; // the first block whose largest key is not below the query
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (block_max_[mid] < q)
            lo = mid + 1u;
        else
            hi = mid;
    }
    G6sbWaveKey kb[kKeysPerBlock];
    for (uint32_t b = lo; b < nblocks_ && mode < G6SB_MODE_COUNT; b++)
    {
        const uint32_t first = b * kKeysPerBlock;
        const uint32_t n = std::min(kKeysPerBlock, hdr_.wave_key_count - first);
        if (!read_bytes(hdr_.wave_key_off + (uint64_t)first * sizeof(G6sbWaveKey), kb, n * (uint32_t)sizeof(G6sbWaveKey)))
            break;
        uint32_t j = 0;
        if (b == lo) // the first key of the query in this block
        {
            uint32_t l = 0, r = n;
            while (l < r)
            {
                const uint32_t mid = l + (r - l) / 2u;
                if (composite(kb[mid].mode, kb[mid].stream_id) < q)
                    l = mid + 1u;
                else
                    r = mid;
            }
            j = l;
        }
        bool done = false;
        for (; j < n; j++)
        {
            if (composite(kb[j].mode, kb[j].stream_id) != q)
            {
                done = true;
                break;
            }
            st_.police_keys_scanned++;
            if (kb[j].channel == SUBS_CH_POLICE)
                rk.push(&kb[j], stream_index, duration_ms, hdr_.duration_tol_ms);
        }
        if (done || block_max_[b] != q)
            break;
    }
    return rk.finish(out, delta_out, max_out, verdict);
}

uint32_t SubsDbReader::match_police(uint8_t mode, uint32_t stream_id, int32_t stream_index, uint32_t duration_ms,
                                    uint32_t *out, uint32_t *delta_out, uint32_t max_out, int *verdict)
{
    if (!open_)
    {
        if (verdict)
            *verdict = G6SB_MATCH_NONE;
        return 0;
    }
    stream_id &= kIdMask;
    st_.police_queries++;
    if (max_out > kMemoResults)
        return police_scan(mode, stream_id, stream_index, duration_ms, out, delta_out, max_out, verdict);
    for (uint32_t i = 0; i < kMemoEntries; i++)
    {
        Memo &m = memo_[i];
        if (m.used && m.mode == mode && m.stream_id == stream_id && m.stream_index == stream_index &&
            m.duration_ms == duration_ms)
        {
            m.stamp = ++memo_stamp_;
            st_.police_memo_hits++;
            if (verdict)
                *verdict = m.verdict;
            const uint32_t k = std::min<uint32_t>(m.count, max_out);
            for (uint32_t j = 0; j < k; j++)
            {
                if (out)
                    out[j] = m.track[j];
                if (delta_out)
                    delta_out[j] = m.delta[j];
            }
            return k;
        }
    }
    uint32_t tr[kMemoResults], dl[kMemoResults];
    int v = G6SB_MATCH_NONE;
    const uint32_t k = police_scan(mode, stream_id, stream_index, duration_ms, tr, dl, kMemoResults, &v);
    uint32_t victim = 0;
    for (uint32_t i = 1; i < kMemoEntries && memo_[victim].used; i++)
        if (!memo_[i].used || memo_[i].stamp < memo_[victim].stamp)
            victim = i;
    Memo &m = memo_[victim];
    m.used = 1, m.mode = mode, m.stream_id = stream_id, m.stream_index = stream_index, m.duration_ms = duration_ms;
    m.count = (uint8_t)k, m.verdict = (uint8_t)v, m.stamp = ++memo_stamp_;
    for (uint32_t j = 0; j < k; j++)
        m.track[j] = tr[j], m.delta[j] = dl[j];
    if (verdict)
        *verdict = v;
    const uint32_t r = std::min(k, max_out);
    for (uint32_t j = 0; j < r; j++)
    {
        if (out)
            out[j] = tr[j];
        if (delta_out)
            delta_out[j] = dl[j];
    }
    return r;
}

bool SubsDbReader::track(uint32_t track_idx, G6sbTrack &out)
{
    if (!open_ || track_idx >= hdr_.track_count)
        return false;
    if (const G6sbTrack *t = media_track(track_idx))
        return out = *t, true;
    return read_bytes(hdr_.track_off + (uint64_t)track_idx * sizeof(G6sbTrack), &out, sizeof(out)) && row_ok(out);
}

bool SubsDbReader::cue(uint32_t cue_idx, G6sbCue &out)
{
    if (!open_ || cue_idx >= hdr_.cue_count ||
        !read_bytes(hdr_.cue_off + (uint64_t)cue_idx * sizeof(G6sbCue), &out, sizeof(out)))
        return false;
    return out.end_ms > out.start_ms && out.src_off < hdr_.strings_size && out.zh_off < hdr_.strings_size;
}

uint32_t SubsDbReader::cue_at(const G6sbTrack &t, uint32_t pos_ms, G6sbCue *out)
{
    if (!open_ || !t.cue_count || (uint64_t)t.cue_start + t.cue_count > hdr_.cue_count)
        return G6SB_NONE;
    uint32_t lo = 0, hi = t.cue_count; // the last cue with start_ms <= pos_ms (g6sb_cue_at)
    G6sbCue c;
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (!cue(t.cue_start + mid, c))
            return G6SB_NONE;
        if (c.start_ms <= pos_ms)
            lo = mid + 1u;
        else
            hi = mid;
    }
    if (lo == 0u || !cue(t.cue_start + lo - 1u, c) || pos_ms >= c.end_ms)
        return G6SB_NONE;
    if (out)
        *out = c;
    return t.cue_start + lo - 1u;
}

bool SubsDbReader::police_meta(uint32_t idx, G6sbPoliceMeta &m)
{
    if (!open_ || idx >= hdr_.police_count ||
        !read_bytes(hdr_.police_off + (uint64_t)idx * sizeof(G6sbPoliceMeta), &m, sizeof(m)))
        return false;
    const uint32_t S = hdr_.strings_size;
    return m.code_off < S && m.unit_off < S && m.vehicle_off < S && m.color_off < S && m.location_off < S &&
           m.priority < SUBS_PRIO_COUNT && m.category < SUBS_PCAT_COUNT;
}

int32_t SubsDbReader::read_string(uint32_t off, char *buf, uint32_t cap)
{
    if (!open_ || !buf || cap == 0u || off >= hdr_.strings_size)
        return -1;
    buf[0] = 0;
    const uint64_t base = hdr_.strings_off;
    if (off > 0u)
    {
        uint8_t before;
        if (!read_bytes(base + off - 1u, &before, 1) || before != 0u)
            return -1;
    }
    uint32_t len = 0;
    const uint32_t room = hdr_.strings_size - off; // the pool ends with a NUL: a string never runs past it
    while (true)
    {
        uint64_t at = base + off + len;
        uint32_t plen;
        const uint8_t *pg = page(at / kPageBytes, plen);
        const uint32_t in = (uint32_t)(at % kPageBytes);
        if (!pg || in >= plen)
            return buf[len] = 0, -1;
        uint32_t avail = std::min(plen - in, room - len);
        const uint8_t *z = (const uint8_t *)memchr(pg + in, 0, avail);
        const uint32_t seg = z ? (uint32_t)(z - (pg + in)) : avail;
        if (len + seg >= cap) // cut at cap - 1 bytes, at a UTF-8 character boundary
        {
            uint32_t keep = cap - 1u - len;
            memcpy(buf + len, pg + in, keep);
            len += keep;
            uint8_t nextb = pg[in + keep];
            while (len > 0u && (nextb & 0xC0u) == 0x80u)
                nextb = (uint8_t)buf[--len];
            buf[len] = 0;
            return (int32_t)len;
        }
        memcpy(buf + len, pg + in, seg);
        len += seg;
        if (z)
            break;
        if (len >= room)
            return buf[len] = 0, -1;
    }
    buf[len] = 0;
    return (int32_t)len;
}

// ---------------------------------------------------------------------------------------------------------------------
// text

bool TextSlab::add(uint32_t string_off, const char *s, uint32_t len)
{
    if (find(string_off))
        return true;
    if (count >= kEntries || used + len + 1u > kBytes)
        return false;
    off[count] = string_off;
    pos[count] = (uint16_t)used;
    memcpy(data + used, s, len);
    data[used + len] = 0;
    used += len + 1u;
    count++;
    return true;
}

const char *TextSlab::find(uint32_t string_off) const
{
    for (uint32_t i = 0; i < count && i < kEntries; i++)
        if (off[i] == string_off)
            return data + pos[i];
    return nullptr;
}

TextSource DbText::source() const
{
    TextSource t;
    t.ctx = (void *)this;
    t.fetch = [](void *ctx, uint32_t off) -> const char * {
        const DbText *x = (const DbText *)ctx;
        if (off == 0u)
            return "";
        if (x->db)
            if (const char *s = x->db->media_string(off))
                return s;
        return x->slab ? x->slab->find(off) : nullptr;
    };
    return t;
}

} // namespace subs
