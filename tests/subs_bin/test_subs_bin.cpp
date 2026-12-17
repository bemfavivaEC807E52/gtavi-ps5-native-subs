/* SPDX-License-Identifier: GPL-3.0-or-later
 * Compiled as both C11 and C++20. The host supplies the LZ4 block decoder.
 */
#include "../../src/common/subs_format.h"
#include <lz4.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(expr)                                                                                        \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);                                       \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static int validate(const unsigned char *data, size_t n, char **pool) {
    const int rc = g6sb_validate_header(data, n);
    if (rc != G6SB_OK)
        return rc;
    const G6sbHeader *h = (const G6sbHeader *)data;
    if (g6sb_crc32_update(0, data + h->header_size, h->file_size - h->header_size) != h->content_crc32)
        return G6SB_ERR_CRC;
    *pool = (char *)malloc(h->strings_size);
    REQUIRE(*pool);
    const char *block = (const char *)data + h->strings_off;
    if (h->flags & G6SB_F_STRINGS_LZ4) {
        int got = LZ4_decompress_safe(block, *pool, (int)h->strings_stored_size, (int)h->strings_size);
        if (got != (int)h->strings_size)
            return G6SB_ERR_STRINGS;
    } else {
        memcpy(*pool, block, h->strings_size);
    }
    return g6sb_validate_tables(data, *pool, h->strings_size);
}

static void lookup(const G6sbHeader *h, const char *pool, uint8_t mode, uint32_t id, int32_t index,
                   uint32_t duration, uint32_t position, uint8_t channel) {
    const unsigned char *b = (const unsigned char *)h;
    const G6sbWaveKey *k = (const G6sbWaveKey *)(b + h->wave_key_off);
    const G6sbTrack *t = (const G6sbTrack *)(b + h->track_off);
    const G6sbCue *c = (const G6sbCue *)(b + h->cue_off);
    const G6sbPoliceMeta *p = (const G6sbPoliceMeta *)(b + h->police_off);
    uint32_t out[16];
    REQUIRE(g6sb_match_wave(k, h->wave_key_count, mode, id, index, duration, h->duration_tol_ms, out, 16) ==
            1);
    const G6sbTrack *track = &t[out[0]];
    REQUIRE(track->channel == channel);
    const G6sbCue *group = c + track->cue_start;
    uint32_t i = g6sb_cue_at(group, track->cue_count, position);
    REQUIRE(i != G6SB_NONE && group[i].zh_off && pool[group[i].zh_off]);
    REQUIRE(g6sb_cue_at(group, track->cue_count, group[i].start_ms) == i);
    REQUIRE(g6sb_cue_at(group, track->cue_count, group[i].end_ms) != i);
    if (channel == SUBS_CH_POLICE) {
        REQUIRE(track->police_idx != G6SB_NONE && track->flags == G6SB_TRACK_F_FRAGMENT);
        const G6sbPoliceMeta *meta = &p[track->police_idx];
        if (id == 0x186ffe9d)
            REQUIRE(strcmp(pool + meta->unit_off, "2-9-5") == 0);
        if (id == 0x106271e7)
            REQUIRE(strcmp(pool + meta->code_off, "10-4") == 0);
        if (id == 0x11904485)
            REQUIRE(pool[meta->location_off] != 0);
    } else {
        REQUIRE(pool[track->meta_off]);
        REQUIRE(track->police_idx == G6SB_NONE);
        if (channel == SUBS_CH_MUSIC) {
            REQUIRE(pool[track->title_off]);
            REQUIRE(strcmp(pool + track->title_off, "I Wanna Be Your Slave") == 0);
        }
    }
    printf("ch=%u id=%08x idx=%u at=%u ms cue=%u..%u title=%s zh=%s\n", channel, id, out[0], position,
           group[i].start_ms, group[i].end_ms, pool + track->title_off, pool + group[i].zh_off);
}

static void test_image(const char *path) {
    FILE *f = fopen(path, "rb");
    REQUIRE(f && !fseek(f, 0, SEEK_END));
    long n = ftell(f);
    REQUIRE(n > (long)sizeof(G6sbHeader) && !fseek(f, 0, SEEK_SET));
    unsigned char *b = (unsigned char *)malloc((size_t)n);
    REQUIRE(b && fread(b, 1, (size_t)n, f) == (size_t)n);
    REQUIRE(!fclose(f));
    char *pool = NULL;
    REQUIRE(validate(b, (size_t)n, &pool) == G6SB_OK);
    G6sbHeader *h = (G6sbHeader *)b;
    REQUIRE(h->file_size == (uint32_t)n && h->duration_tol_ms == 4 && h->game_version == G6SB_GAME_VERSION);
    REQUIRE(!memcmp(h->title_id, G6SB_TITLE_ID, sizeof(G6SB_TITLE_ID)));
    REQUIRE(h->wave_key_count && h->track_count && h->cue_count && h->police_count);
    G6sbWaveKey *k = (G6sbWaveKey *)(b + h->wave_key_off);
    G6sbTrack *t = (G6sbTrack *)(b + h->track_off);
    G6sbCue *c = (G6sbCue *)(b + h->cue_off);
    G6sbPoliceMeta *p = (G6sbPoliceMeta *)(b + h->police_off);
    lookup(h, pool, 0, 0x11fbb6bc, 0, 167833, 69039, SUBS_CH_MUSIC);
    lookup(h, pool, 0, 0x06af8ae7, 0, 797803, 157813, SUBS_CH_RADIO);
    lookup(h, pool, 1, 0x073b58b5, 39, 8042, 368, SUBS_CH_RADIO);
    lookup(h, pool, 1, 0x186ffe9d, 1476, 1800, 258, SUBS_CH_POLICE);
    lookup(h, pool, 1, 0x106271e7, 968, 1045, 447, SUBS_CH_POLICE);
    lookup(h, pool, 1, 0x11904485, 1053, 3780, 273, SUBS_CH_POLICE);
    uint32_t out[4];
    for (int d = -5; d <= 5; ++d) {
        REQUIRE(g6sb_match_wave(k, h->wave_key_count, 1, 0x986ffe9d, 30000, (uint32_t)(1800 + d), 4, out,
                                4) == (unsigned)(abs(d) <= 4));
    }
    REQUIRE(!g6sb_match_wave(k, h->wave_key_count, 1, 0x073b58b5, 38, 8042, 4, out, 4));
    REQUIRE(!g6sb_match_wave(k, h->wave_key_count, 0, 0x11fbb6bc, 0, 167833, 4, out, 0));
    /* Two distinct police assets have identical IDs and durations in this release. */
    REQUIRE(g6sb_match_wave(k, h->wave_key_count, 1, 288323, 0, 1503, 4, out, 4) >= 2);
    REQUIRE(out[0] != out[1]);
    REQUIRE(g6sb_match_wave(k, h->wave_key_count, 1, 288323, 0, 1503, 4, out, 1) == 1);
    const G6sbCue gap[] = {{2, 5, 0, 0, 0, 0}, {7, 8, 0, 0, 0, 0}};
    REQUIRE(g6sb_cue_at(gap, 2, 1) == G6SB_NONE && g6sb_cue_at(gap, 2, 5) == G6SB_NONE);
    REQUIRE(g6sb_cue_at(gap, 2, 7) == 1 && g6sb_cue_at(gap, 2, 8) == G6SB_NONE);
    REQUIRE(g6sb_validate_header(b, (size_t)n - 1) == G6SB_ERR_SIZE);
    h->magic ^= 1;
    REQUIRE(g6sb_validate_header(b, n) == G6SB_ERR_MAGIC);
    h->magic ^= 1;
    h->track_off++;
    REQUIRE(g6sb_validate_header(b, n) == G6SB_ERR_SECTION);
    h->track_off--;
    char *unused = NULL;
    b[h->cue_off] ^= 1;
    REQUIRE(validate(b, n, &unused) == G6SB_ERR_CRC);
    b[h->cue_off] ^= 1;
    uint32_t old = k[0].track_idx;
    k[0].track_idx = h->track_count;
    REQUIRE(g6sb_validate_tables(b, pool, h->strings_size) == G6SB_ERR_WAVE);
    k[0].track_idx = old;
    old = c[0].end_ms;
    c[0].end_ms = c[0].start_ms;
    REQUIRE(g6sb_validate_tables(b, pool, h->strings_size) == G6SB_ERR_CUE);
    c[0].end_ms = old;
    old = t[0].title_off;
    t[0].title_off = h->strings_size;
    REQUIRE(g6sb_validate_tables(b, pool, h->strings_size) == G6SB_ERR_TRACK);
    t[0].title_off = old;
    uint8_t prior = p[0].priority;
    p[0].priority = SUBS_PRIO_COUNT;
    REQUIRE(g6sb_validate_tables(b, pool, h->strings_size) == G6SB_ERR_POLICE);
    p[0].priority = prior;
    pool[0] = 1;
    REQUIRE(g6sb_validate_tables(b, pool, h->strings_size) == G6SB_ERR_STRINGS);
    printf("PASS %s G6SB_OK bytes=%u crc=%08x\n", path, h->file_size, h->content_crc32);
    free(pool);
    free(b);
}

int main(int argc, char **argv) {
    REQUIRE(argc > 1 && g6sb_crc32_update(0, "123456789", 9) == 0xcbf43926u);
    for (int i = 1; i < argc; i++)
        test_image(argv[i]);
    return 0;
}
