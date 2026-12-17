/* subs_format.h - shared binary contract of gtavi-ps5-native-subs (format version 1).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Self-contained C11 / C++20 header. It defines:
 *   1. subs.bin: the offline-compiled subtitle database read by the PS5 module (little-endian, 4-byte aligned
 *      sections, no SQLite on the console).
 *   2. SubFrameState: the active-subtitle snapshot the wave tracker (src/ps5) publishes and the renderer (src/ui)
 *      consumes. It is position-independent (string-pool offsets, no pointers), fixed-size and seqlock-published.
 *   3. SubsConfig: the parsed form of /data/gtavi-subs/config.ini (schema: docs/RENDER_ARCH.md section 7).
 *
 * Producers: tools/build_ps5_subs.py (subs.bin), src/ps5 wave tracker (SubFrameState), src/ui/subs_config.cpp
 * (SubsConfig). Consumers: src/ps5 loader, src/ui renderer, host tests.
 *
 * Every struct below has a static_assert on its size and on the offsets of its fields. A change to any of them is a
 * format change: bump G6SB_VERSION / SUBS_STATE_VERSION / SUBS_CONFIG_VERSION and update both seats. */
#ifndef GTAVI_SUBS_FORMAT_H
#define GTAVI_SUBS_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define G6_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#define G6_ALIGNOF(type) alignof(type)
extern "C" {
#else
#define G6_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#define G6_ALIGNOF(type) _Alignof(type)
#endif

#define G6_LAYOUT(type, size)                                                                                          \
    G6_STATIC_ASSERT(sizeof(type) == (size), #type " size");                                                           \
    G6_STATIC_ASSERT(G6_ALIGNOF(type) == 4u, #type " alignment")
#define G6_FIELD(type, field, off) G6_STATIC_ASSERT(offsetof(type, field) == (off), #type "." #field " offset")

/* =====================================================================================================================
 * 1. subs.bin
 *
 * File layout (every section offset is from the start of the file, 4-byte aligned, inside [header_size, file_size)):
 *
 *   G6sbHeader          96 bytes
 *   G6sbWaveKey[]       wave_key_count x 16, sorted by (mode, stream_id, stream_index, duration_ms, track_idx)
 *   G6sbTrack[]         track_count    x 24
 *   G6sbCue[]           cue_count      x 20, grouped per track: track t owns [t.cue_start, t.cue_start + t.cue_count),
 *                                     sorted by start_ms inside the group
 *   G6sbPoliceMeta[]    police_count   x 24
 *   string pool         strings_stored_size bytes: NUL-terminated UTF-8. Offset 0 is the empty string (the pool starts
 *                       with a 0 byte); every string offset in the file points at the first byte of a string. Stored raw
 *                       or, with G6SB_F_STRINGS_LZ4, as one LZ4 block that inflates to strings_size bytes.
 *
 * content_crc32 is CRC-32/ISO-HDLC (zlib crc32) over bytes [header_size, file_size).
 * ===================================================================================================================*/

#define G6SB_MAGIC 0x42533647u /* the bytes "G6SB" read as a little-endian u32 */
#define G6SB_VERSION 1u
#define G6SB_TITLE_ID "PPSA38500"
#define G6SB_GAME_VERSION 0x01002001u /* 01.002.001: one byte major, three nibbles minor, three nibbles patch */
#define G6SB_NONE 0xFFFFFFFFu         /* "no index" in any u32 index field */
#define G6SB_STRINGS_MAX (64u * 1024u * 1024u)
#define G6SB_DURATION_TOL_MAX 1000u   /* the largest wave duration tolerance a header may declare (v1 builds use 4) */

/* header flags */
#define G6SB_F_ZH_HANS 0x0001u     /* zh_off strings are Simplified Chinese */
#define G6SB_F_ZH_HANT 0x0002u     /* zh_off strings are Traditional Chinese */
#define G6SB_F_HAS_SOURCE 0x0004u  /* src_off strings (the original-language line) are present */
#define G6SB_F_STRINGS_LZ4 0x0008u /* the string pool is one LZ4 block */
#define G6SB_F_HAS_POLICE 0x0010u  /* the file carries the police channel */
#define G6SB_F_HAS_RADIO 0x0020u
#define G6SB_F_HAS_MUSIC 0x0040u

/* channels (G6sbTrack.channel, SubMediaSlot.channel) */
enum
{
    SUBS_CH_NONE = 0,
    SUBS_CH_RADIO = 1,  /* DJs, talk shows, podcasts, commercials */
    SUBS_CH_MUSIC = 2,  /* song lyrics */
    SUBS_CH_POLICE = 3, /* police scanner dispatch */
    SUBS_CH_COUNT = 4
};

/* wave key modes: how the tracker derived stream_id from the live ADAT directory (WaveAudioTracker reference) */
enum
{
    G6SB_MODE_STEM = 0,   /* ADAT flags 0xFF250001: stream_id = header[9] & 0x1FFFFFFF, stream_index 0 */
    G6SB_MODE_SPEECH = 1, /* ADAT flags 0xFF020001: stream_id = entry[stream_index] & 0x1FFFFFFF */
    G6SB_MODE_COUNT = 2
};

typedef struct G6sbHeader
{
    uint32_t magic;               /* G6SB_MAGIC */
    uint16_t version;             /* G6SB_VERSION */
    uint16_t header_size;         /* sizeof(G6sbHeader) */
    uint32_t flags;               /* G6SB_F_* */
    uint32_t file_size;           /* total bytes */
    uint32_t content_crc32;       /* CRC-32 of [header_size, file_size) */
    uint32_t game_version;        /* G6SB_GAME_VERSION the wave keys were built for */
    char title_id[12];            /* "PPSA38500", NUL-padded */
    uint32_t build_time;          /* seconds since 1970-01-01 UTC, informational */
    uint32_t wave_key_count;      /* G6sbWaveKey entries */
    uint32_t wave_key_off;
    uint32_t track_count;         /* G6sbTrack entries */
    uint32_t track_off;
    uint32_t cue_count;           /* G6sbCue entries */
    uint32_t cue_off;
    uint32_t police_count;        /* G6sbPoliceMeta entries */
    uint32_t police_off;
    uint32_t strings_off;         /* the string pool as stored */
    uint32_t strings_size;        /* inflated size (== strings_stored_size when raw) */
    uint32_t strings_stored_size; /* bytes in the file */
    uint32_t duration_tol_ms;     /* the build's wave duration tolerance (4 in v1) */
    uint32_t reserved[2];         /* 0 */
} G6sbHeader;
G6_LAYOUT(G6sbHeader, 96);
G6_FIELD(G6sbHeader, flags, 8);
G6_FIELD(G6sbHeader, title_id, 24);
G6_FIELD(G6sbHeader, wave_key_count, 40);
G6_FIELD(G6sbHeader, strings_off, 72);
G6_FIELD(G6sbHeader, duration_tol_ms, 84);

/* one playable wave: what the live tracker reads -> the track it is */
typedef struct G6sbWaveKey
{
    uint8_t mode;         /* G6SB_MODE_* */
    uint8_t channel;      /* SUBS_CH_* of the track (lets the tracker skip disabled channels before a track read) */
    int16_t stream_index; /* the speech bank's stream index; -1: any index (police fragments); 0 for stems */
    uint32_t stream_id;   /* & 0x1FFFFFFF */
    uint32_t duration_ms; /* the wave's length; matched within header.duration_tol_ms */
    uint32_t track_idx;   /* into G6sbTrack[] */
} G6sbWaveKey;
G6_LAYOUT(G6sbWaveKey, 16);
G6_FIELD(G6sbWaveKey, stream_index, 2);
G6_FIELD(G6sbWaveKey, stream_id, 4);
G6_FIELD(G6sbWaveKey, duration_ms, 8);
G6_FIELD(G6sbWaveKey, track_idx, 12);

/* track flags */
#define G6SB_TRACK_F_LYRICS 0x01u       /* cues are sung lyrics (music) */
#define G6SB_TRACK_F_INSTRUMENTAL 0x02u /* no cues: the title pill only */
#define G6SB_TRACK_F_TALK 0x04u         /* DJ / talk show / podcast segment */
#define G6SB_TRACK_F_ADVERT 0x08u       /* commercial */
#define G6SB_TRACK_F_FRAGMENT 0x10u     /* a police dispatch fragment (one cue, assembled by the game) */

typedef struct G6sbTrack
{
    uint8_t channel;      /* SUBS_CH_* */
    uint8_t flags;        /* G6SB_TRACK_F_* */
    uint16_t cue_count;   /* cues of this track */
    uint32_t cue_start;   /* first cue in G6sbCue[] */
    uint32_t duration_ms; /* the track's length */
    uint32_t title_off;   /* song title / show or segment title; 0: none */
    uint32_t meta_off;    /* music: artist; radio: station or show; police: 0 */
    uint32_t police_idx;  /* into G6sbPoliceMeta[]; G6SB_NONE: none */
} G6sbTrack;
G6_LAYOUT(G6sbTrack, 24);
G6_FIELD(G6sbTrack, cue_count, 2);
G6_FIELD(G6sbTrack, cue_start, 4);
G6_FIELD(G6sbTrack, title_off, 12);
G6_FIELD(G6sbTrack, police_idx, 20);

/* cue role (low byte of role_flags) */
enum
{
    SUBS_ROLE_NONE = 0,
    SUBS_ROLE_HOST = 1,       /* DJ / show host */
    SUBS_ROLE_GUEST = 2,      /* caller / guest */
    SUBS_ROLE_SINGER = 3,     /* lead vocal */
    SUBS_ROLE_BACKING = 4,    /* backing vocal */
    SUBS_ROLE_ANNOUNCER = 5,  /* commercial voice */
    SUBS_ROLE_DISPATCH = 6,   /* police dispatcher */
    SUBS_ROLE_OFFICER = 7,    /* police unit on the ground */
    SUBS_ROLE_AIR = 8,        /* air unit */
    SUBS_ROLE_COUNT = 9
};
/* cue flags (high byte of role_flags) */
#define SUBS_CUE_F_NONSPEECH 0x0100u /* a sound description, e.g. "[音乐]" */
#define SUBS_CUE_F_CHORUS 0x0200u    /* a repeated chorus line */
#define SUBS_CUE_F_EMPHASIS 0x0400u  /* stressed delivery */
#define SUBS_CUE_F_CONTINUES 0x0800u /* the sentence continues in the next cue */
#define SUBS_CUE_ROLE(role_flags) ((uint32_t)(role_flags)&0xFFu)

typedef struct G6sbCue
{
    uint32_t start_ms;    /* on the track timeline */
    uint32_t end_ms;      /* > start_ms */
    uint32_t src_off;     /* original-language line; 0: none */
    uint32_t zh_off;      /* Chinese line; 0: none */
    uint16_t role_flags;  /* SUBS_ROLE_* | SUBS_CUE_F_* */
    uint16_t reserved;    /* 0 */
} G6sbCue;
G6_LAYOUT(G6sbCue, 20);
G6_FIELD(G6sbCue, src_off, 8);
G6_FIELD(G6sbCue, zh_off, 12);
G6_FIELD(G6sbCue, role_flags, 16);

/* police priority (G6sbPoliceMeta.priority, SubPoliceLine.priority) */
enum
{
    SUBS_PRIO_ROUTINE = 0,  /* patrol traffic, status checks */
    SUBS_PRIO_ELEVATED = 1, /* suspect reported, units responding */
    SUBS_PRIO_URGENT = 2,   /* pursuit, visual on suspect */
    SUBS_PRIO_CRITICAL = 3, /* shots fired, officer down */
    SUBS_PRIO_COUNT = 4
};
/* police category (G6sbPoliceMeta.category) */
enum
{
    SUBS_PCAT_GENERAL = 0,
    SUBS_PCAT_REPORT = 1,     /* crime reported */
    SUBS_PCAT_PURSUIT = 2,    /* vehicle or foot pursuit */
    SUBS_PCAT_SEARCH = 3,     /* visual lost, area search */
    SUBS_PCAT_BACKUP = 4,     /* units / air support requested */
    SUBS_PCAT_STANDDOWN = 5,  /* units released */
    SUBS_PCAT_COUNT = 6
};

/* dispatch metadata a police fragment carries (when the upstream database has it) */
typedef struct G6sbPoliceMeta
{
    uint32_t code_off;     /* dispatch code, e.g. "10-80"; 0: none */
    uint32_t unit_off;     /* unit callsign; 0: none */
    uint32_t vehicle_off;  /* vehicle description; 0: none */
    uint32_t color_off;    /* vehicle colour; 0: none */
    uint32_t location_off; /* district / street; 0: none */
    uint8_t priority;      /* SUBS_PRIO_* */
    uint8_t category;      /* SUBS_PCAT_* */
    uint16_t reserved;     /* 0 */
} G6sbPoliceMeta;
G6_LAYOUT(G6sbPoliceMeta, 24);
G6_FIELD(G6sbPoliceMeta, location_off, 16);
G6_FIELD(G6sbPoliceMeta, priority, 20);

/* ---- validation and lookup (pure functions over a file image in memory) ---- */
enum
{
    G6SB_OK = 0,
    G6SB_ERR_SIZE = 1,     /* shorter than the header or than header.file_size */
    G6SB_ERR_MAGIC = 2,
    G6SB_ERR_VERSION = 3,
    G6SB_ERR_SECTION = 4,  /* a section out of bounds, misaligned or overlapping the header */
    G6SB_ERR_STRINGS = 5,  /* string pool not NUL-framed, or too large */
    G6SB_ERR_TRACK = 6,    /* a track's cue range, string or police index out of bounds */
    G6SB_ERR_CUE = 7,      /* a cue's strings out of bounds or end_ms <= start_ms */
    G6SB_ERR_WAVE = 8,     /* a wave key's track_idx out of bounds or the table unsorted */
    G6SB_ERR_CRC = 9,
    G6SB_ERR_POLICE = 10,
    G6SB_ERR_TARGET = 11   /* title_id not G6SB_TITLE_ID (NUL-padded), game_version 0, or duration_tol_ms too large */
};

static inline int g6sb_section_ok(uint32_t off, uint64_t bytes, uint32_t header_size, uint32_t file_size)
{
    return (off & 3u) == 0u && off >= header_size && (uint64_t)off + bytes <= (uint64_t)file_size;
}

/* title_id is exactly G6SB_TITLE_ID, NUL-terminated and NUL-padded to its 12 bytes */
static inline int g6sb_title_id_ok(const char title_id[12])
{
    static const char want[] = G6SB_TITLE_ID;
    G6_STATIC_ASSERT(sizeof(want) <= 12u, "G6SB_TITLE_ID fits G6sbHeader.title_id");
    for (size_t i = 0; i < 12u; i++)
        if (title_id[i] != (i < sizeof(want) ? want[i] : 0))
            return 0;
    return 1;
}

/* the header and the section bounds (O(1)); a raw image's string pool framing too. A file built for another title, with
 * no game version, or declaring a tolerance beyond G6SB_DURATION_TOL_MAX is G6SB_ERR_TARGET. The loader still compares
 * game_version with the running executable's own version: a different update needs its own build. */
static inline int g6sb_validate_header(const void *image, size_t size)
{
    if (image == NULL || size < sizeof(G6sbHeader))
        return G6SB_ERR_SIZE;
    const G6sbHeader *h = (const G6sbHeader *)image;
    if (h->magic != G6SB_MAGIC)
        return G6SB_ERR_MAGIC;
    if (h->version != G6SB_VERSION || h->header_size != sizeof(G6sbHeader))
        return G6SB_ERR_VERSION;
    if (h->file_size < sizeof(G6sbHeader) || (size_t)h->file_size > size)
        return G6SB_ERR_SIZE;
    if (!g6sb_title_id_ok(h->title_id) || h->game_version == 0u || h->duration_tol_ms > G6SB_DURATION_TOL_MAX)
        return G6SB_ERR_TARGET;
    const uint32_t hs = h->header_size, fs = h->file_size;
    if (!g6sb_section_ok(h->wave_key_off, (uint64_t)h->wave_key_count * sizeof(G6sbWaveKey), hs, fs) ||
        !g6sb_section_ok(h->track_off, (uint64_t)h->track_count * sizeof(G6sbTrack), hs, fs) ||
        !g6sb_section_ok(h->cue_off, (uint64_t)h->cue_count * sizeof(G6sbCue), hs, fs) ||
        !g6sb_section_ok(h->police_off, (uint64_t)h->police_count * sizeof(G6sbPoliceMeta), hs, fs) ||
        !g6sb_section_ok(h->strings_off, h->strings_stored_size, hs, fs))
        return G6SB_ERR_SECTION;
    if (h->strings_size == 0u || h->strings_size > G6SB_STRINGS_MAX)
        return G6SB_ERR_STRINGS;
    if (!(h->flags & G6SB_F_STRINGS_LZ4))
    {
        const char *pool = (const char *)image + h->strings_off;
        if (h->strings_stored_size != h->strings_size || pool[0] != 0 || pool[h->strings_size - 1u] != 0)
            return G6SB_ERR_STRINGS;
    }
    return G6SB_OK;
}

/* every index and string offset of the tables (O(N)); pool: the inflated string pool, pool_size: its bytes */
static inline int g6sb_validate_tables(const void *image, const char *pool, uint32_t pool_size)
{
    const G6sbHeader *h = (const G6sbHeader *)image;
    const uint8_t *b = (const uint8_t *)image;
    const G6sbWaveKey *k = (const G6sbWaveKey *)(b + h->wave_key_off);
    const G6sbTrack *t = (const G6sbTrack *)(b + h->track_off);
    const G6sbCue *c = (const G6sbCue *)(b + h->cue_off);
    const G6sbPoliceMeta *p = (const G6sbPoliceMeta *)(b + h->police_off);
    if (pool == NULL || pool_size == 0u || pool[0] != 0 || pool[pool_size - 1u] != 0)
        return G6SB_ERR_STRINGS;
    for (uint32_t i = 0; i < h->track_count; i++)
    {
        if ((uint64_t)t[i].cue_start + t[i].cue_count > h->cue_count || t[i].title_off >= pool_size ||
            t[i].meta_off >= pool_size || (t[i].police_idx != G6SB_NONE && t[i].police_idx >= h->police_count) ||
            t[i].channel == SUBS_CH_NONE || t[i].channel >= SUBS_CH_COUNT)
            return G6SB_ERR_TRACK;
    }
    for (uint32_t i = 0; i < h->cue_count; i++)
        if (c[i].end_ms <= c[i].start_ms || c[i].src_off >= pool_size || c[i].zh_off >= pool_size)
            return G6SB_ERR_CUE;
    for (uint32_t i = 0; i < h->police_count; i++)
        if (p[i].code_off >= pool_size || p[i].unit_off >= pool_size || p[i].vehicle_off >= pool_size ||
            p[i].color_off >= pool_size || p[i].location_off >= pool_size || p[i].priority >= SUBS_PRIO_COUNT ||
            p[i].category >= SUBS_PCAT_COUNT)
            return G6SB_ERR_POLICE;
    for (uint32_t i = 0; i < h->wave_key_count; i++)
    {
        if (k[i].track_idx >= h->track_count || k[i].mode >= G6SB_MODE_COUNT)
            return G6SB_ERR_WAVE;
        if (i > 0)
        {
            const G6sbWaveKey *a = &k[i - 1], *z = &k[i];
            const int before = a->mode != z->mode                 ? a->mode < z->mode
                               : a->stream_id != z->stream_id     ? a->stream_id < z->stream_id
                               : a->stream_index != z->stream_index ? a->stream_index < z->stream_index
                               : a->duration_ms != z->duration_ms   ? a->duration_ms < z->duration_ms
                                                                    : a->track_idx <= z->track_idx;
            if (!before)
                return G6SB_ERR_WAVE;
        }
    }
    return G6SB_OK;
}

/* CRC-32/ISO-HDLC, 4 bits a step (a 16-entry table: no 1 KiB table in the module) */
static inline uint32_t g6sb_crc32_update(uint32_t crc, const void *data, size_t n)
{
    static const uint32_t T[16] = {0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u,
                                   0x4DB26158u, 0x5005713Cu, 0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
                                   0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu};
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (n--)
    {
        crc ^= *p++;
        crc = (crc >> 4) ^ T[crc & 15u];
        crc = (crc >> 4) ^ T[crc & 15u];
    }
    return ~crc;
}

/* the first key with (mode, stream_id) >= the query */
static inline uint32_t g6sb_wave_lower_bound(const G6sbWaveKey *keys, uint32_t n, uint8_t mode, uint32_t stream_id)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const int less = keys[mid].mode != mode ? keys[mid].mode < mode : keys[mid].stream_id < stream_id;
        if (less)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

/* the tracks a live wave can be: same mode and stream_id, stream_index equal or the key's -1 wildcard, duration within
 * tol_ms. Writes up to max_out track indices (duplicates removed, table order), returns how many. O(log N + k). */
static inline uint32_t g6sb_match_wave(const G6sbWaveKey *keys, uint32_t n, uint8_t mode, uint32_t stream_id,
                                       int32_t stream_index, uint32_t duration_ms, uint32_t tol_ms, uint32_t *out,
                                       uint32_t max_out)
{
    uint32_t count = 0;
    stream_id &= 0x1FFFFFFFu;
    for (uint32_t i = g6sb_wave_lower_bound(keys, n, mode, stream_id);
         i < n && keys[i].mode == mode && keys[i].stream_id == stream_id && count < max_out; i++)
    {
        const G6sbWaveKey *k = &keys[i];
        if (k->stream_index != -1 && (int32_t)k->stream_index != stream_index)
            continue;
        const uint32_t d = k->duration_ms > duration_ms ? k->duration_ms - duration_ms : duration_ms - k->duration_ms;
        if (d > tol_ms)
            continue;
        int dup = 0;
        for (uint32_t j = 0; j < count && !dup; j++)
            dup = out[j] == k->track_idx;
        if (!dup)
            out[count++] = k->track_idx;
    }
    return count;
}

/* g6sb_match_wave_closest's verdict */
enum
{
    G6SB_MATCH_NONE = 0,   /* no track matched */
    G6SB_MATCH_UNIQUE = 1, /* exactly one track matched */
    G6SB_MATCH_NEAR = 2,   /* several tracks matched; the first is strictly the closest in duration */
    G6SB_MATCH_TIED = 3    /* several tracks matched and at least two are equally close: the pick is a guess */
};
#define G6SB_MATCH_RANK_MAX 16u /* distinct candidates g6sb_match_wave_closest ranks */

/* The candidates of g6sb_match_wave (same filter), ranked for a pick: ascending |key duration - duration_ms|, ties in
 * table order, each track once at its closest key. Writes up to max_out track indices to out and, when delta_out is
 * not NULL, their duration differences (ms) to delta_out; returns how many were written. *verdict (may be NULL)
 * receives G6SB_MATCH_*: with NEAR or TIED the producer sets SUBS_MEDIA_F_AMBIGUOUS / SUBS_POLICE_F_AMBIGUOUS on what
 * it shows. The first G6SB_MATCH_RANK_MAX distinct candidates in rank order are exact; O(log N + k * 16). */
static inline uint32_t g6sb_match_wave_closest(const G6sbWaveKey *keys, uint32_t n, uint8_t mode, uint32_t stream_id,
                                               int32_t stream_index, uint32_t duration_ms, uint32_t tol_ms,
                                               uint32_t *out, uint32_t *delta_out, uint32_t max_out, int *verdict)
{
    uint32_t tr[G6SB_MATCH_RANK_MAX], dl[G6SB_MATCH_RANK_MAX], k = 0;
    stream_id &= 0x1FFFFFFFu;
    for (uint32_t i = g6sb_wave_lower_bound(keys, n, mode, stream_id);
         i < n && keys[i].mode == mode && keys[i].stream_id == stream_id; i++)
    {
        const G6sbWaveKey *w = &keys[i];
        if (w->stream_index != -1 && (int32_t)w->stream_index != stream_index)
            continue;
        const uint32_t d = w->duration_ms > duration_ms ? w->duration_ms - duration_ms : duration_ms - w->duration_ms;
        if (d > tol_ms)
            continue;
        uint32_t j = 0;
        while (j < k && tr[j] != w->track_idx)
            j++;
        if (j < k)
        {
            if (d >= dl[j])
                continue; /* the track is already ranked at least as close */
        }
        else if (k < G6SB_MATCH_RANK_MAX)
            j = k++;
        else if (d < dl[k - 1u])
            j = k - 1u; /* replaces the farthest ranked candidate */
        else
            continue;
        /* move entry j up to its place: before every entry farther away (an equal one stays ahead) */
        while (j > 0u && dl[j - 1u] > d)
        {
            tr[j] = tr[j - 1u], dl[j] = dl[j - 1u];
            j--;
        }
        tr[j] = w->track_idx, dl[j] = d;
    }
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

/* the cue of a track active at pos_ms (G6SB_NONE between cues); cues: the track's group */
static inline uint32_t g6sb_cue_at(const G6sbCue *cues, uint32_t count, uint32_t pos_ms)
{
    uint32_t lo = 0, hi = count; /* the last cue with start_ms <= pos_ms */
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (cues[mid].start_ms <= pos_ms)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo > 0u && pos_ms < cues[lo - 1u].end_ms ? lo - 1u : G6SB_NONE;
}

/* =====================================================================================================================
 * 2. SubFrameState - the tracker's snapshot for the renderer
 *
 * Clock: every *_ms field below is the producer's monotonic millisecond clock (u32, wraps after 49.7 days; compare with
 * (int32_t)(a - b)). now_ms is the clock when the snapshot was produced; the renderer evaluates fades at its own frame
 * time on the same clock.
 * Strings: every *_off is an offset into the inflated string pool of the subs.bin whose content_crc32 equals
 * db_generation; 0 is the empty string.
 * Publishing (seqlock): the writer sets seq to an odd value, writes the body, then stores seq + 1 (even) with release
 * order; a reader copies the struct between two acquire loads of seq and retries when they differ or are odd.
 * ===================================================================================================================*/

#define SUBS_STATE_MAGIC 0x53463647u /* "G6FS" */
#define SUBS_STATE_VERSION 1u
#define SUBS_POLICE_LINES_MAX 4u

/* SubFrameState.flags */
#define SUBS_STATE_F_HIDE 0x0001u   /* hide everything now (pause menu, map, loading, cutscene) */
#define SUBS_STATE_F_PAUSED 0x0002u /* audio clock frozen: hold the current picture, no fades advance */

/* SubMediaSlot.flags */
#define SUBS_MEDIA_F_ACTIVE 0x01u    /* the track is playing now */
#define SUBS_MEDIA_F_CUE 0x02u       /* cur holds a cue active at pos_ms */
#define SUBS_MEDIA_F_PREV 0x04u      /* prev holds the cue that was current before cur */
#define SUBS_MEDIA_F_AMBIGUOUS 0x08u /* more than one track matched; the producer picked the first */

/* SubPoliceLine.flags */
#define SUBS_POLICE_F_ACTIVE 0x01u    /* the fragment is playing now */
#define SUBS_POLICE_F_AMBIGUOUS 0x02u /* the wave matched more than one police track (G6SB_MATCH_NEAR / _TIED); the line
                                       * shows the closest candidate */

typedef struct SubCueText
{
    uint32_t cue_idx;    /* absolute G6sbCue index; G6SB_NONE: no cue */
    uint32_t zh_off;     /* Chinese line */
    uint32_t src_off;    /* original-language line */
    uint32_t start_ms;   /* cue window on the track timeline */
    uint32_t end_ms;
    uint16_t role_flags; /* SUBS_ROLE_* | SUBS_CUE_F_* */
    uint16_t reserved;
} SubCueText;
G6_LAYOUT(SubCueText, 24);
G6_FIELD(SubCueText, start_ms, 12);
G6_FIELD(SubCueText, role_flags, 20);

/* the left zone: the radio programme or song the player hears */
typedef struct SubMediaSlot
{
    uint8_t channel;         /* SUBS_CH_NONE / SUBS_CH_RADIO / SUBS_CH_MUSIC */
    uint8_t flags;           /* SUBS_MEDIA_F_* */
    uint8_t track_flags;     /* G6SB_TRACK_F_* of the track */
    uint8_t reserved0;
    uint32_t track_idx;      /* G6SB_NONE: no track */
    uint32_t title_off;      /* song / programme title */
    uint32_t meta_off;       /* artist / station */
    uint32_t duration_ms;    /* track length */
    uint32_t pos_ms;         /* track position at the snapshot's now_ms */
    uint32_t track_since_ms; /* clock when this track was first seen (title pill timing) */
    uint32_t last_seen_ms;   /* clock of the latest observation (fade-out base once the audio stops) */
    uint32_t cue_since_ms;   /* clock when cur became current */
    uint32_t prev_until_ms;  /* clock when prev stopped being current */
    SubCueText cur;
    SubCueText prev;
} SubMediaSlot;
G6_LAYOUT(SubMediaSlot, 88);
G6_FIELD(SubMediaSlot, track_idx, 4);
G6_FIELD(SubMediaSlot, cue_since_ms, 32);
G6_FIELD(SubMediaSlot, cur, 40);
G6_FIELD(SubMediaSlot, prev, 64);

/* one dispatch line of the right zone; PoliceMeta strings resolved by the producer */
typedef struct SubPoliceLine
{
    uint32_t track_idx;
    uint32_t cue_idx;
    uint32_t zh_off;
    uint32_t src_off;
    uint32_t code_off;     /* dispatch code */
    uint32_t unit_off;     /* unit callsign */
    uint32_t location_off;
    uint32_t vehicle_off;
    uint32_t color_off;
    uint32_t since_ms;     /* clock when first seen */
    uint32_t last_seen_ms; /* clock of the latest observation (hold + fade base) */
    uint16_t role_flags;   /* SUBS_ROLE_DISPATCH / _OFFICER / _AIR | SUBS_CUE_F_* */
    uint8_t priority;      /* SUBS_PRIO_* */
    uint8_t flags;         /* SUBS_POLICE_F_* */
} SubPoliceLine;
G6_LAYOUT(SubPoliceLine, 48);
G6_FIELD(SubPoliceLine, since_ms, 36);
G6_FIELD(SubPoliceLine, role_flags, 44);

/* the right zone: the dispatch stack, newest first */
typedef struct SubPoliceSlot
{
    uint8_t count;      /* valid entries of lines[] */
    uint8_t priority;   /* the stack's current priority (header tone) */
    uint8_t category;   /* SUBS_PCAT_* of the newest line with metadata */
    uint8_t reserved0;
    uint32_t label_off; /* header label override (e.g. a district); 0: the renderer's default */
    SubPoliceLine lines[SUBS_POLICE_LINES_MAX];
} SubPoliceSlot;
G6_LAYOUT(SubPoliceSlot, 200);
G6_FIELD(SubPoliceSlot, lines, 8);

typedef struct SubFrameState
{
    uint32_t magic;         /* SUBS_STATE_MAGIC */
    uint16_t version;       /* SUBS_STATE_VERSION */
    uint16_t size;          /* sizeof(SubFrameState) */
    uint32_t seq;           /* seqlock counter: odd while being written */
    uint32_t now_ms;        /* producer clock at the snapshot */
    uint32_t flags;         /* SUBS_STATE_F_* */
    uint32_t db_generation; /* content_crc32 of the subs.bin the offsets refer to */
    SubMediaSlot media;
    SubPoliceSlot police;
} SubFrameState;
G6_LAYOUT(SubFrameState, 312);
G6_FIELD(SubFrameState, now_ms, 12);
G6_FIELD(SubFrameState, media, 24);
G6_FIELD(SubFrameState, police, 112);

static inline void subs_state_init(SubFrameState *s)
{
    uint8_t *p = (uint8_t *)s;
    for (size_t i = 0; i < sizeof(*s); i++)
        p[i] = 0;
    s->magic = SUBS_STATE_MAGIC;
    s->version = (uint16_t)SUBS_STATE_VERSION;
    s->size = (uint16_t)sizeof(*s);
    s->media.track_idx = G6SB_NONE;
    s->media.cur.cue_idx = G6SB_NONE;
    s->media.prev.cue_idx = G6SB_NONE;
}

/* =====================================================================================================================
 * 3. SubsConfig - /data/gtavi-subs/config.ini, parsed (src/ui/subs_config.cpp; key names in docs/RENDER_ARCH.md)
 *
 * Geometry is in reference pixels of a 3840 x 2160 screen; the renderer scales it by target_height / 2160.
 * ===================================================================================================================*/

#define SUBS_CONFIG_VERSION 1u
#define SUBS_PATH_MAX 96u

enum
{
    SUBS_TEXT_BILINGUAL = 0, /* Chinese line, original line under it */
    SUBS_TEXT_ZH_ONLY = 1,
    SUBS_TEXT_SRC_ONLY = 2
};
enum
{
    SUBS_SCRIPT_HANS = 0, /* subs.bin built with G6SB_F_ZH_HANS */
    SUBS_SCRIPT_HANT = 1
};
enum
{
    SUBS_OUT_AUTO = 0, /* follow the display buffers' pixel format */
    SUBS_OUT_SDR = 1,  /* force RGBA8 output (diagnostics) */
    SUBS_OUT_HDR = 2   /* force PQ output (diagnostics) */
};

typedef struct SubsConfig
{
    uint32_t version;            /* SUBS_CONFIG_VERSION */
    /* [channels] */
    uint8_t radio;               /* 0/1 */
    uint8_t music;               /* 0/1 */
    uint8_t police;              /* 0/1 */
    uint8_t text_mode;           /* SUBS_TEXT_* */
    uint8_t script;              /* SUBS_SCRIPT_* */
    uint8_t output;              /* SUBS_OUT_* */
    uint8_t show_title;          /* 0/1: the station / song title pill */
    uint8_t police_lines;        /* 1..SUBS_POLICE_LINES_MAX */
    /* [style] */
    uint16_t font_px;            /* left zone primary line, 24..96 */
    uint16_t secondary_pct;      /* secondary line size, 50..100 % of the primary */
    uint16_t hud_font_px;        /* police primary line, 20..72 */
    uint8_t backdrop_pct;        /* backdrop / plate opacity, 0..100 */
    uint8_t text_pct;            /* text opacity, 10..100 */
    /* [hdr] */
    uint16_t paper_white_nits;   /* 80..1000; 203 = BT.2408 reference white */
    uint16_t reserved_hdr;       /* 0 */
    /* [layout] */
    uint16_t left_x;             /* left zone: margin from the left edge */
    uint16_t left_bottom;        /* left zone: its bottom edge's distance from the screen bottom */
    uint16_t left_w;             /* left zone width */
    uint16_t right_x;            /* right zone: margin from the right edge */
    uint16_t right_top;          /* right zone: its top edge from the screen top */
    uint16_t right_w;            /* right zone width */
    uint16_t native_safe_top;    /* the native subtitle band starts this far above the bottom: never drawn over */
    uint16_t reserved0;
    /* [timing] */
    uint16_t title_hold_ms;      /* title pill shown this long after a track starts */
    uint16_t police_hold_ms;     /* a dispatch line stays this long after its audio ends */
    uint16_t fade_ms;            /* fade in / out */
    uint16_t cue_linger_ms;      /* a lyric / radio line stays this long after its cue ends (gap bridging) */
    /* [memory] */
    uint16_t glyph_cache_kib;    /* glyph atlas, 512..4096 KiB */
    uint16_t reserved1;
    /* [paths] */
    char font_path[SUBS_PATH_MAX];       /* CJK font (TrueType or CFF OpenType) */
    char latin_font_path[SUBS_PATH_MAX]; /* optional Latin font for ASCII / Latin-1; empty: font_path for all */
    char subs_path[SUBS_PATH_MAX];
} SubsConfig;
G6_LAYOUT(SubsConfig, 340);
G6_FIELD(SubsConfig, font_px, 12);
G6_FIELD(SubsConfig, paper_white_nits, 20);
G6_FIELD(SubsConfig, left_x, 24);
G6_FIELD(SubsConfig, title_hold_ms, 40);
G6_FIELD(SubsConfig, glyph_cache_kib, 48);
G6_FIELD(SubsConfig, font_path, 52);
G6_FIELD(SubsConfig, latin_font_path, 148);
G6_FIELD(SubsConfig, subs_path, 244);

#define SUBS_DEFAULT_FONT_PATH "/data/gtavi-subs/font.ttf"
#define SUBS_DEFAULT_SUBS_PATH "/data/gtavi-subs/subs.bin"
#define SUBS_DEFAULT_CONFIG_PATH "/data/gtavi-subs/config.ini"

static inline void subs_config_defaults(SubsConfig *c)
{
    uint8_t *p = (uint8_t *)c;
    for (size_t i = 0; i < sizeof(*c); i++)
        p[i] = 0;
    c->version = SUBS_CONFIG_VERSION;
    c->radio = 1, c->music = 1, c->police = 1;
    c->text_mode = SUBS_TEXT_BILINGUAL, c->script = SUBS_SCRIPT_HANS, c->output = SUBS_OUT_AUTO;
    c->show_title = 1, c->police_lines = 3;
    c->font_px = 38, c->secondary_pct = 74, c->hud_font_px = 34;
    c->backdrop_pct = 60, c->text_pct = 100;
    c->paper_white_nits = 203;
    c->left_x = 96, c->left_bottom = 640, c->left_w = 1400;
    c->right_x = 48, c->right_top = 600, c->right_w = 1000;
    c->native_safe_top = 400;
    c->title_hold_ms = 6000, c->police_hold_ms = 5000, c->fade_ms = 220, c->cue_linger_ms = 600;
    c->glyph_cache_kib = 1536;
    const char *fp = SUBS_DEFAULT_FONT_PATH, *sp = SUBS_DEFAULT_SUBS_PATH;
    for (size_t i = 0; fp[i] && i + 1 < SUBS_PATH_MAX; i++)
        c->font_path[i] = fp[i];
    for (size_t i = 0; sp[i] && i + 1 < SUBS_PATH_MAX; i++)
        c->subs_path[i] = sp[i];
}

#undef G6_FIELD
#undef G6_LAYOUT

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GTAVI_SUBS_FORMAT_H */
