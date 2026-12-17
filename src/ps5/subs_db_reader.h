// subs_db_reader.h - low-memory reader of the uncompressed subs.raw.bin (G6SB v1) for the in-game module.
//
// Open (one sequential pass, read buffer kChunkBytes):
//   header checks equal to g6sb_validate_header, the v1 section order (keys, tracks, cues, police, strings), every row
//   check of g6sb_validate_tables, the raw pool framing and the CRC-32 of [header_size, file_size). The pass keeps:
//     - the radio and music keys, tracks and cue groups (rows unchanged, original indices kept),
//     - every string those rows reference, packed into 64 KiB arena blocks, with a sorted original-offset map,
//     - the largest (mode << 29 | stream_id) of every 256-key block of the complete key table (sparse index).
//   Everything else (police keys, tracks, cues, metadata and strings) stays in the file and is read on demand through a
//   64-page LRU cache of 4 KiB file pages. At the measured zh-Hans image the resident total is about 6.2 MiB.
// Lookups return exactly what g6sb_match_wave_closest returns over the key table filtered to the channel: media from the
// resident keys, police by walking the sparse index across block boundaries.
//
// Threading: after open(), the media_* functions and match_media are read-only and may run on any thread (the renderer
// resolves strings through DbText while the tracker reads police records). Every other lookup uses the page cache and
// belongs to one thread (the tracker). open() / close() exclude every other call.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../common/subs_format.h"
#include "../ui/subs_layout.h"

namespace subs
{

// results beyond G6SB_ERR_*
enum : int
{
    DB_ERR_IO = 32,     // a read failed or returned fewer bytes than the file size promises
    DB_ERR_NOMEM = 33,  // the allocator refused a block
    DB_ERR_LAYOUT = 34, // the sections are not in the v1 order keys, tracks, cues, police, strings (or overlap)
    DB_ERR_LIMIT = 35,  // a referenced media string is longer than kMaxString bytes, or the arena limit is reached
    DB_ERR_STATE = 36,  // open() on an open reader
    DB_ERR_FORMAT = 37  // G6SB_F_STRINGS_LZ4: the paged reader needs the raw pool (subs.raw.bin)
};

// random-access file: read_at returns the bytes read (fewer only at end of file) or a negative value
struct DbIo
{
    void *ctx = nullptr;
    int64_t (*read_at)(void *ctx, void *buf, uint32_t n, uint64_t off) = nullptr;
    uint64_t size = 0; // the file's size in bytes
};

// optional allocator (default: malloc / free); release receives the size passed to alloc
struct DbAlloc
{
    void *ctx = nullptr;
    void *(*alloc)(void *ctx, size_t bytes) = nullptr;
    void (*release)(void *ctx, void *p, size_t bytes) = nullptr;
};

enum : uint32_t
{
    DB_OPEN_SKIP_CRC = 1u // fast open: every structural check, no CRC comparison (the pass still reads every byte)
};

struct DbStats
{
    // open
    uint64_t open_bytes = 0; // bytes read by the open pass
    uint32_t open_reads = 0; // read_at calls of the open pass
    uint32_t key_blocks = 0;
    uint32_t media_keys = 0, media_tracks = 0, media_cues = 0, media_strings = 0;
    uint64_t media_string_bytes = 0; // packed bytes, terminators included
    uint64_t resident_bytes = 0;     // everything the reader holds after open
    uint64_t peak_bytes = 0;         // the most the reader held at once (during open)
    // demand paging
    uint64_t page_hits = 0, page_misses = 0, page_bytes = 0;
    uint64_t police_queries = 0, police_memo_hits = 0, police_keys_scanned = 0;
};

class SubsDbReader
{
  public:
    static constexpr uint32_t kChunkBytes = 256u * 1024u; // open pass read size
    static constexpr uint32_t kPageBytes = 4096u;
    static constexpr uint32_t kPages = 64u; // 256 KiB page cache
    static constexpr uint32_t kKeysPerBlock = 256u;
    static constexpr uint32_t kArenaBlockBytes = 64u * 1024u;
    static constexpr uint32_t kArenaBlocksMax = 256u; // 16 MiB of packed media strings
    static constexpr uint32_t kMaxString = 16384u;    // longest media string kept, terminator included
    static constexpr uint32_t kMemoEntries = 64u;     // police lookups remembered by wave identity
    static constexpr uint32_t kMemoResults = 4u;

    SubsDbReader() = default;
    ~SubsDbReader();
    SubsDbReader(const SubsDbReader &) = delete;
    SubsDbReader &operator=(const SubsDbReader &) = delete;

    // G6SB_OK, a G6SB_ERR_* of the file, or a DB_ERR_*. On failure the reader is closed and holds nothing.
    // The io and alloc structs are copied; io.ctx must stay valid until close().
    int open(const DbIo &io, const DbAlloc *alloc = nullptr, uint32_t flags = 0);
    void close();
    bool is_open() const
    {
        return open_;
    }
    const G6sbHeader &header() const
    {
        return hdr_;
    }
    uint32_t generation() const // SubFrameState.db_generation
    {
        return hdr_.content_crc32;
    }
    const DbStats &stats() const
    {
        return st_;
    }

    // ---- radio and music: resident, read-only ----
    // g6sb_match_wave_closest over the radio and music keys (tol: max(header.duration_tol_ms, min_tol_ms))
    uint32_t match_media(uint8_t mode, uint32_t stream_id, int32_t stream_index, uint32_t duration_ms, uint32_t *out,
                         uint32_t *delta_out, uint32_t max_out, int *verdict, uint32_t min_tol_ms = 0u) const;
    const G6sbTrack *media_track(uint32_t track_idx) const; // nullptr: not a radio or music track
    // the track's cue group; the absolute index of element k is media_track(t)->cue_start + k
    const G6sbCue *media_cues(uint32_t track_idx, uint32_t &count) const;
    // the string at a pool offset referenced by a media row ("" for 0); nullptr: not resident
    const char *media_string(uint32_t off) const;
    const G6sbWaveKey *media_keys(uint32_t &count) const
    {
        count = nmkeys_;
        return mkeys_;
    }

    // ---- police and any other record: through the page cache, one thread ----
    // g6sb_match_wave_closest over the police keys, walking the sparse index; results are remembered per wave identity
    uint32_t match_police(uint8_t mode, uint32_t stream_id, int32_t stream_index, uint32_t duration_ms, uint32_t *out,
                          uint32_t *delta_out, uint32_t max_out, int *verdict);
    bool track(uint32_t track_idx, G6sbTrack &out);
    bool cue(uint32_t cue_idx, G6sbCue &out);
    // the absolute index of the track's cue active at pos_ms (g6sb_cue_at), G6SB_NONE between cues; out may be nullptr
    uint32_t cue_at(const G6sbTrack &t, uint32_t pos_ms, G6sbCue *out);
    bool police_meta(uint32_t idx, G6sbPoliceMeta &out);
    // The string at pool offset off copied into buf (cap >= 1 bytes, always NUL-terminated); a string longer than
    // cap - 1 bytes is cut at a UTF-8 character boundary. Returns the length, or -1 when off is outside the pool, is not
    // the first byte of a string, or a read fails.
    int32_t read_string(uint32_t off, char *buf, uint32_t cap);
    // the key table entry i (diagnostics, tests)
    bool key(uint32_t i, G6sbWaveKey &out);

  private:
    struct Page
    {
        uint64_t no;
        uint32_t stamp;
        uint32_t len;
    };
    struct MediaTrack // a resident radio or music track
    {
        uint32_t idx;   // original track index
        uint32_t local; // its first cue in mcues_
        G6sbTrack t;
    };
    struct Memo
    {
        uint32_t stream_id, duration_ms;
        int32_t stream_index;
        uint8_t mode, used, count, verdict;
        uint32_t stamp;
        uint32_t track[kMemoResults], delta[kMemoResults];
    };

    void *mem_alloc(size_t n);
    void mem_free(void *p, size_t n);
    bool read_bytes(uint64_t off, void *dst, uint32_t n); // through the page cache
    const uint8_t *page(uint64_t no, uint32_t &len);
    int media_index(uint32_t track_idx) const; // index into mtracks_ or -1
    uint32_t police_scan(uint8_t mode, uint32_t stream_id, int32_t stream_index, uint32_t duration_ms, uint32_t *out,
                         uint32_t *delta_out, uint32_t max_out, int *verdict);
    bool row_ok(const G6sbTrack &t) const;
    int open_pass(uint32_t flags);

    friend struct OpenScratch;

    DbIo io_ = {};
    DbAlloc al_ = {};
    G6sbHeader hdr_ = {};
    bool open_ = false;
    DbStats st_ = {};
    uint64_t live_bytes_ = 0;

    // sparse index
    uint32_t *block_max_ = nullptr;
    uint32_t nblocks_ = 0;
    // media rows
    G6sbWaveKey *mkeys_ = nullptr;
    uint32_t nmkeys_ = 0, cap_mkeys_ = 0;
    MediaTrack *mtracks_ = nullptr; // ascending original index
    uint32_t nmtracks_ = 0, cap_mtracks_ = 0;
    G6sbCue *mcues_ = nullptr;
    uint32_t nmcues_ = 0;
    // media strings
    uint32_t *str_off_ = nullptr; // original offsets, ascending
    uint32_t *str_pos_ = nullptr; // (block << 16) | offset in block
    uint32_t nstr_ = 0, cap_str_ = 0;
    uint8_t *arena_[kArenaBlocksMax] = {};
    uint32_t narena_ = 0;
    // page cache
    uint8_t *page_mem_ = nullptr;
    Page pages_[kPages] = {};
    uint32_t stamp_ = 0;
    Memo memo_[kMemoEntries] = {};
    uint32_t memo_stamp_ = 0;
};

// Strings of one published snapshot that are not resident (police text and metadata): the producer copies them next to
// the SubFrameState and the renderer reads them from its own copy. Position-independent and fixed-size (copy as bytes).
struct TextSlab
{
    static constexpr uint32_t kEntries = 40u; // 4 lines x 7 strings, the header label, spare
    static constexpr uint32_t kBytes = 12288u;
    uint32_t count;
    uint32_t used;
    uint32_t off[kEntries];
    uint16_t pos[kEntries];
    char data[kBytes];

    void clear()
    {
        count = 0, used = 0;
    }
    // false when full; an offset already present is not added again
    bool add(uint32_t string_off, const char *s, uint32_t len);
    const char *find(uint32_t string_off) const;
};

// The renderer's TextSource: resident media strings first, then the snapshot's slab. Offsets found in neither read as
// the empty string. db and slab must stay valid while the TextSource is in use.
struct DbText
{
    const SubsDbReader *db = nullptr;
    const TextSlab *slab = nullptr;
    TextSource source() const;
};

// CRC-32/ISO-HDLC, equal to g6sb_crc32_update: 8 bytes a step with an 8 KiB table generated at compile time
uint32_t db_crc32(uint32_t crc, const void *data, size_t n);

} // namespace subs
