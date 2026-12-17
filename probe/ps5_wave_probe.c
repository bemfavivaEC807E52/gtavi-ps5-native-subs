/* SPDX-License-Identifier: GPL-3.0-or-later
 * Read-only RAGE wave metadata survey for PPSA38500 01.002.001.
 * Cursor and ADAT predicates follow Zichun18-fk/gta-native-subs.
 * Image identity checks use bemfavivaEC807E52/gtavi-ps5-qol-payloads (see LICENSE.qol).
 */
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#define TITLE "PPSA38500"
#define N 1280u
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

#define FIRST 0x0a400000u
#define END 0x0f60e048u

int sceKernelGetAppInfo(pid_t, void *);
static pid_t pid;
static uintptr_t base;
static unsigned reads, faults;

typedef struct {
    uintptr_t objects;
    uint32_t capacity, stride;
} Pool;
typedef struct {
    uint32_t total, current, unknown, format;
} Cursor;
_Static_assert(sizeof(Pool) == 16 && sizeof(Cursor) == 16, "PS5 ABI");

static uint64_t now_us(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        return 0;
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static bool game(pid_t p) {
    unsigned char info[256] = {0};
    if (p <= 0 || sceKernelGetAppInfo(p, info))
        return false;
    for (size_t i = 0; i + sizeof(TITLE) - 1 <= sizeof(info); ++i)
        if (!memcmp(info + i, TITLE, sizeof(TITLE) - 1))
            return true;
    return false;
}

static pid_t find_game(void) {
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t n = 0;
    if (sysctl(mib, 4, NULL, &n, NULL, 0) || !n)
        return -1;
    n += n / 4;
    uint8_t *list = malloc(n);
    if (!list)
        return -1;
    pid_t found = 0;
    if (sysctl(mib, 4, list, &n, NULL, 0))
        found = -1;
    for (size_t i = 0; found >= 0 && i < n;) {
        const struct kinfo_proc *k = (const void *)(list + i);
        if (n - i < sizeof(*k) || k->ki_structsize < (int)sizeof(*k) || (size_t)k->ki_structsize > n - i) {
            found = -1;
            break;
        }
        if (k->ki_stat != 5 && strstr(k->ki_comm, "eboot") && game(k->ki_pid))
            found = found ? -1 : k->ki_pid;
        i += k->ki_structsize;
    }
    free(list);
    return found;
}

static bool read_at(uintptr_t va, void *dst, size_t n) {
    if (va < base || va > UINT64_C(0x7fffffffffff) - n)
        return false;
    ++reads;
    if (!mdbg_copyout(pid, (intptr_t)va, dst, n))
        return true;
    if (++faults <= 4)
        printf("read-error va=%#" PRIxPTR " len=%zu errno=%d\n", va, n, errno);
    return false;
}

static bool identity(void) {
    pid = find_game();
    if (pid <= 0) {
        printf("title=" TITLE " matches=%d\n", pid);
        return false;
    }
    uint32_t h = 0;
    if (kernel_dynlib_handle(pid, "eboot.bin", &h))
        h = 0;
    base = kernel_dynlib_mapbase_addr(pid, h);
    printf("title=" TITLE " pid=%d base=%#" PRIxPTR "\n", pid, base);
    if (base != 0x400000)
        return false;
    static const uint8_t sig1[] = {0x48, 0x89, 0xdf, 0x4c, 0x89, 0xe6, 0x41, 0x88, 0x84, 0x24,
                                   0x2c, 0x04, 0,    0,    0xe8, 0x24, 8,    0,    0};
    static const uint8_t sig2[] = {0x83, 0xbb, 0x88, 0x0c, 0, 0, 0, 0xc6, 5, 0xcd, 0x17, 0xf6, 7, 1};
    uint8_t a[sizeof(sig1)], b[sizeof(sig2)];
    if (!read_at(base + 0x03f72d29, a, sizeof(a)) || !read_at(base + 0x03f73f11, b, sizeof(b)) ||
        memcmp(a, sig1, sizeof(a)) || memcmp(b, sig2, sizeof(b)))
        return false;
    puts("build=01.002.001 signatures=03f72d29,03f73f11 match=2/2");
    return true;
}

static bool pointer(uintptr_t p) { return p >= base && p < UINT64_C(0x800000000000) && !(p & 7); }

static unsigned sps(Cursor c) { return (c.format & 0xffff) * ((c.format >> 16) & 3); }

static bool valid(Cursor c) {
    unsigned channels = (c.format >> 16) & 3;
    return (c.format & 0x80000u) && (c.format & 0xffff) >= 8000 && channels && channels <= 2 && c.total &&
           c.total != UINT32_MAX && c.current != UINT32_MAX && c.current <= (uint64_t)c.total + sps(c);
}

typedef struct {
    uint16_t bank, index;
} Pair;

/* The probe limits reads to the first 512 banks. */
enum {
    BANK_LIMIT = 512,
    PAIR_OFFSET = 0x68,
    WAVE_STRIDE = 0x2f0,
    CURSOR_GAP = 0x23a8,
    WINDOW_US = 250000
};
#ifndef WAVE_PROBE_WINDOWS
#define WAVE_PROBE_WINDOWS 8
#endif
_Static_assert(WAVE_PROBE_WINDOWS > 0 && WAVE_PROBE_WINDOWS <= 120, "1 through 120 intervals");
#define SPEECH 0xff020001u
#define STEM 0xff250001u
#define ADAT 0x54414441u
#define ID_MASK 0x1fffffffu

typedef struct {
    uint32_t mask, cursor, wave, bank, stride;
    Pool pool;
    uintptr_t banks;
} Layout;

static uint32_t u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* Decode two independent references per global from this build. Each is a
 * seven-byte RIP-relative instruction. The bank references immediately follow
 * imul reg, reg, imm32. Compare both the source register and the scale. */
static bool resolve(Layout *l) {
    static const struct {
        uint32_t load, lea, mul, index;
        uint8_t lea_reg, mul_rex, mul_reg, add_reg, index_op[4];
    } site[] = {{0x60329b, 0x191613, 0x93f15, 0x6035c0, 0x0d, 0x4d, 0xc8, 0x0d, {0x4c, 0x8d, 0xb4, 0x08}},
                {0x6d825d, 0x6d828e, 0x6046f8, 0x6047a1, 0x15, 0x4c, 0xc7, 0x05, {0x4a, 0x8d, 0x84, 0x02}}};
    for (unsigned i = 0; i < COUNT(site); i++) {
        uint8_t w[7], m[7], b[14], c[8];
        if (!read_at(base + site[i].load, w, 7) || !read_at(base + site[i].lea, m, 7) ||
            !read_at(base + site[i].mul, b, 14) || !read_at(base + site[i].index, c, 8))
            return false;
        if (memcmp(w, "\x48\x8b\x05", 3) || m[0] != 0x48 || m[1] != 0x8d || m[2] != site[i].lea_reg ||
            b[0] != site[i].mul_rex || b[1] != 0x69 || b[2] != site[i].mul_reg || b[7] != 0x4c || b[8] != 3 ||
            b[9] != site[i].add_reg || memcmp(c, site[i].index_op, 4) || u32(c + 4) != CURSOR_GAP)
            return false;
        uint32_t wave = site[i].load + 7 + u32(w + 3), mask = site[i].lea + 7 + u32(m + 3);
        uint32_t bank = site[i].mul + 14 + u32(b + 10), stride = u32(b + 3);
        printf("xref[%u] wave=%#x mask=%#x cursor_disp=%#x bank=%#x stride=%#x\n", i, wave, mask, u32(c + 4),
               bank, stride);
        if (wave < FIRST || wave > END - sizeof(Pool) || mask < FIRST || mask > END - 0x8000 ||
            wave - mask != CURSOR_GAP + N * sizeof(Cursor) + 0x28 || bank < FIRST || bank > END - 8 ||
            stride != 0x870)
            return false;
        if (i && (l->wave != wave || l->mask != mask || l->bank != bank || l->stride != stride))
            return false;
        l->wave = wave;
        l->mask = mask;
        l->cursor = mask + u32(c + 4);
        l->bank = bank;
        l->stride = stride;
    }
    /* Slot lookup at 0xaf3737 loads the pool base and multiplies by its
     * stride. Test the signed 16-bit bank load and both -1 sentinels. */
    uint8_t lookup[23], pair[16];
    if (!read_at(base + 0xaf3737, lookup, sizeof(lookup)) || !read_at(base + 0xaf3787, pair, sizeof(pair)) ||
        memcmp(lookup, "\x48\x8b\x1d", 3) || memcmp(lookup + 16, "\x0f\xaf\x05", 3) ||
        0xaf373e + u32(lookup + 3) != l->wave || 0xaf374e + u32(lookup + 19) != l->wave + 12 ||
        memcmp(pair, "\x48\x0f\xbf\x53", 4) || pair[4] != PAIR_OFFSET ||
        memcmp(pair + 5, "\x48\x83\xfa\xff\x74\x07\x66\x83\x7b", 9) || pair[14] != PAIR_OFFSET + 2 ||
        pair[15] != 0xff)
        return false;
    printf("wave_fields bankSlot=+%#x streamIndex=+%#x sentinel=0xffff\n", pair[4], pair[14]);
    return true;
}

/* Search the referenced data region and check the candidate pool against
 * both code references. A valid cursor can remain after its slot is freed. */
static bool survey(Layout *l) {
    static uint8_t region[0x8000];
    if (!read_at(base + l->mask, region, sizeof(region)) || !read_at(base + l->bank, &l->banks, 8) ||
        !pointer(l->banks))
        return false;
    unsigned candidates = 0, dense = 0;
    for (unsigned j = 0; j + sizeof(Pool) <= sizeof(region); j += 8) {
        Pool p;
        memcpy(&p, region + j, sizeof(p));
        if (p.capacity == N && p.stride == WAVE_STRIDE && pointer(p.objects)) {
            ++candidates;
            if (l->mask + j == l->wave)
                l->pool = p;
        }
    }
    for (unsigned j = 0; j < N; j++) {
        Cursor x;
        memcpy(&x, region + CURSOR_GAP + sizeof(x) * j, sizeof(x));
        dense += valid(x);
    }
    printf("survey rva=%#x bytes=%zu pools=%u valid_cursors=%u\n", l->mask, sizeof(region), candidates,
           dense);
    if (!l->pool.objects)
        return false;
    printf("WavePool rva=%#x va=%#" PRIxPTR " objects=%#" PRIxPTR " capacity=%u stride=%#x pair=%#x\n",
           l->wave, base + l->wave, l->pool.objects, l->pool.capacity, l->pool.stride, PAIR_OFFSET);
    printf("ActiveMask rva=%#x va=%#" PRIxPTR " bytes=%u Cursors rva=%#x va=%#" PRIxPTR " stride=16\n",
           l->mask, base + l->mask, N / 8, l->cursor, base + l->cursor);
    printf("BankPool rva=%#x va=%#" PRIxPTR " banks=%#" PRIxPTR " stride=%#x resource=+8 directory=+0x30\n",
           l->bank, base + l->bank, l->banks, l->stride);
    return true;
}

typedef struct {
    uint8_t mask[N / 8];
    uint8_t gap[CURSOR_GAP - N / 8];
    Cursor cursor[N];
    uint8_t tail[0x28];
    Pool pool;
} Region;
_Static_assert(offsetof(Region, cursor) == CURSOR_GAP && offsetof(Region, pool) == 0x73d0,
               "audio data layout");
typedef struct {
    uintptr_t resource, directory;
    uint32_t h[16];
    bool tried, ok;
} Bank;

static bool load_bank(const Layout *l, unsigned i, Bank *bank);
typedef struct {
    Region r;
    Pair pair[N];
    Bank banks[BANK_LIMIT];
    uint64_t us;
} Frame;

static bool active(const Frame *f, unsigned i) { return (f->r.mask[i / 8] >> (i % 8)) & 1; }
static bool assigned(Pair p) { return p.bank < BANK_LIMIT && p.index != UINT16_MAX; }
static bool snapshot(const Layout *l, Frame *f) {
    uintptr_t b;
    if (!game(pid) || !read_at(base + l->bank, &b, 8) || b != l->banks)
        return false;
    uint64_t t = now_us();
    if (!t || !read_at(base + l->mask, &f->r, sizeof(f->r)) || memcmp(&f->r.pool, &l->pool, sizeof(Pool)))
        return false;
    uint64_t end = now_us();
    if (end < t)
        return false;
    f->us = (t + end) / 2;
    /* Read wave entries in bounded batches. Only retain the two identifiers. */
    enum { BATCH = 128 };
    static uint8_t rows[BATCH * WAVE_STRIDE];
    _Static_assert(N % BATCH == 0, "complete batches");
    for (unsigned i = 0; i < N; i += BATCH) {
        if (!read_at(l->pool.objects + i * WAVE_STRIDE, rows, sizeof(rows)))
            return false;
        for (unsigned j = 0; j < BATCH; j++)
            memcpy(f->pair + i + j, rows + j * WAVE_STRIDE + PAIR_OFFSET, sizeof(Pair));
    }
    memset(f->banks, 0, sizeof(f->banks));
    for (unsigned i = 0; i < N; i++) {
        Pair p = f->pair[i];
        if (active(f, i) && assigned(p))
            load_bank(l, p.bank, &f->banks[p.bank]);
    }
    return true;
}

static bool load_bank(const Layout *l, unsigned i, Bank *bank) {
    if (bank->tried)
        return bank->ok;
    bank->tried = true;
    if (!read_at(l->banks + i * l->stride + 8, &bank->resource, 8) || !pointer(bank->resource) ||
        !read_at(bank->resource + 0x30, &bank->directory, 8) || !pointer(bank->directory) ||
        !read_at(bank->directory, bank->h, 16) || bank->h[0] != ADAT)
        return false;
    if (bank->h[1] == STEM && (bank->h[3] == 64 || bank->h[3] == 72) &&
        !read_at(bank->directory + 16, bank->h + 4, 48))
        return false;
    bank->ok = true;
    return true;
}

static bool key(const Bank *bank, Pair p, unsigned *mode, uint32_t *entry) {
    const uint32_t *h = bank->h;
    if (p.index >= h[2])
        return false;
    if (h[1] == SPEECH) {
        *mode = 1;
        if (!read_at(bank->directory + 16 + 4u * p.index, entry, 4))
            return false;
    } else if (h[1] == STEM && (h[3] == 64 || h[3] == 72) && h[11] >> 24 == 0x48 && h[13] >> 24 == 0x55) {
        *mode = 0;
        *entry = h[9];
    } else
        return false;
    return (*entry & ID_MASK) != 0;
}

static uint64_t ms(uint32_t samples, unsigned speed) {
    return ((uint64_t)samples * 1000 + speed / 2) / speed;
}

static bool same_slot(const Layout *l, unsigned i, Pair p, const Bank *bank) {
    Pair q;
    uintptr_t res, dir;
    uint32_t h[4];
    uint8_t m;
    return read_at(l->pool.objects + i * WAVE_STRIDE + PAIR_OFFSET, &q, sizeof(q)) && q.bank == p.bank &&
           q.index == p.index && read_at(l->banks + p.bank * l->stride + 8, &res, 8) &&
           res == bank->resource && read_at(res + 0x30, &dir, 8) && dir == bank->directory &&
           read_at(dir, h, sizeof(h)) && !memcmp(h, bank->h, sizeof(h)) &&
           read_at(base + l->mask + i / 8, &m, 1) && (m & (1u << (i % 8)));
}

#ifdef G6_AUDIBLE
#include "audible.inc"
#else
static bool report(const Layout *l, const Frame *a, const Frame *b, unsigned window) {
    static unsigned stationary[2];
    if (b->us <= a->us)
        return false;
    uint64_t dt = b->us - a->us;
    unsigned set = 0, used = 0, matched = 0, playing = 0, adv = 0, normal = 0, stale = 0, unpaired = 0,
             adjacent = 0;
    unsigned stem = 0, speech = 0, other = 0, unsupported = 0, changed = 0;
    unsigned keys[2] = {0}, ready[2] = {0}, timed[2] = {0};
    unsigned examples = 0, shown[2] = {0};
    bool printed[BANK_LIMIT] = {false};
    printf("window=%u dt_us=%" PRIu64 "\n", window, dt);
    for (unsigned i = 0; i < N; i++) {
        Pair p = b->pair[i];
        if (!active(b, i)) {
            if (assigned(p))
                ++unpaired;
            if (valid(b->r.cursor[i]))
                ++stale;
            continue;
        }
        ++set;
        if (i + 1 < N && assigned(b->pair[i + 1]))
            ++adjacent;
        if (!assigned(p))
            continue;
        ++used;
        const Bank *bank = b->banks + p.bank, *prev = a->banks + p.bank;
        if (!bank->ok)
            continue;
        ++matched;
        Cursor x = a->r.cursor[i], y = b->r.cursor[i];
        bool same = active(a, i) && a->pair[i].bank == p.bank && a->pair[i].index == p.index &&
                    x.total == y.total && x.format == y.format && prev->ok &&
                    prev->resource == bank->resource && prev->directory == bank->directory &&
                    !memcmp(prev->h, bank->h, sizeof(bank->h));
        bool live = valid(y);
        bool forward = same && live && valid(x) && y.current > x.current;
        unsigned speed = sps(y);
        uint64_t expected = ((uint64_t)speed * dt + 500000) / 1000000;
        unsigned delta = forward ? y.current - x.current : 0;
        bool on_rate = forward && dt >= 240000 && dt <= 300000 && 10ull * delta >= 9 * expected &&
                       10ull * delta <= 11 * expected;
        playing += live;
        adv += forward;
        normal += on_rate;
        const uint32_t *h = bank->h;
        if (!printed[p.bank] && (window == 1 || !prev->ok || prev->directory != bank->directory))
            printf("ADAT bank=%u resource=%#" PRIxPTR " directory=%#" PRIxPTR " h=%08x/%08x/%u/%#x\n", p.bank,
                   bank->resource, bank->directory, h[0], h[1], h[2], h[3]);
        printed[p.bank] = true;
        if (h[1] == SPEECH)
            ++speech;
        else if (h[1] == STEM)
            ++stem;
        else {
            ++other;
            if (window == 1 && on_rate && examples < 3 && same_slot(l, i, p, bank)) {
                ++examples;
                printf("clock slot=%u bank=%u index=%u total=%u current=%u->%u unknown=%#x format=%#x sps=%u "
                       "delta=%u expected=%" PRIu64 "\n",
                       i, p.bank, p.index, y.total, x.current, y.current, y.unknown, y.format, speed, delta,
                       expected);
            }
            continue;
        }
        uint32_t entry = 0;
        unsigned mode;
        if (!key(bank, p, &mode, &entry)) {
            ++unsupported;
            continue;
        }
        if (!same_slot(l, i, p, bank)) {
            ++changed;
            continue;
        }
        ++keys[mode];
        ready[mode] += live;
        timed[mode] += on_rate;
        /* Separate a loaded key from a valid cursor and measured playback. */
        if (!forward && (stationary[mode] >= 3 || (window != 1 && same && stationary[mode] != 0)))
            continue;
        if (!forward)
            ++stationary[mode];
        if (forward && shown[mode]++ >= 6)
            continue;
        bool known = speed && y.total && y.total != UINT32_MAX;
        int64_t duration = known ? (int64_t)ms(y.total, speed) : -1;
        int64_t position = known && y.current != UINT32_MAX
                               ? (int64_t)ms(y.current > y.total ? y.total : y.current, speed)
                               : -1;
        printf(
            "sample slot=%u mode=%u bankSlot=%u streamIndex=%u queryIndex=%u streamId=%#x durationMs=%" PRId64
            " positionMs=%" PRId64 " valid=%u same=%u on_rate=%u\n",
            i, mode, p.bank, p.index, mode ? p.index : 0, entry & ID_MASK, duration, position, live, same,
            on_rate);
        printf("raw mask=%02x bit=%u pair_va=%#" PRIxPTR " cursor_va=%#" PRIxPTR
               " total=%u current=%u->%u unknown=%#x format=%#x sps=%u delta=%u expected=%" PRIu64 "\n",
               b->r.mask[i / 8], i % 8, l->pool.objects + i * WAVE_STRIDE + PAIR_OFFSET,
               base + l->cursor + 16 * i, y.total, x.current, y.current, y.unknown, y.format, speed, delta,
               expected);
        printf("chain bank_va=%#" PRIxPTR " resource=%#" PRIxPTR " directory=%#" PRIxPTR
               " h=%08x/%08x/%u/%#x entry=%08x",
               l->banks + p.bank * l->stride, bank->resource, bank->directory, h[0], h[1], h[2], h[3], entry);
        if (!mode)
            printf(" h11=%08x h13=%08x", h[11], h[13]);
        putchar('\n');
    }
    printf("slots mask=%u in_range=%u next_in_range=%u adat=%u valid=%u forward=%u on_rate=%u "
           "inactive_valid=%u inactive_in_range=%u\n",
           set, used, adjacent, matched, playing, adv, normal, stale, unpaired);
    printf("flags stem=%u speech=%u other=%u unsupported=%u changed=%u keys/valid/on_rate stem=%u/%u/%u "
           "speech=%u/%u/%u\n",
           stem, speech, other, unsupported, changed, keys[0], ready[0], timed[0], keys[1], ready[1],
           timed[1]);
    return true;
}

#endif

static bool probe(void) {
    Layout l = {0};
    static Frame frames[2];
    if (!identity()) {
        puts("stop: target or build mismatch");
        return false;
    }
    if (!resolve(&l) || !survey(&l)) {
        puts("stop: layout mismatch");
        return false;
    }
    if (!snapshot(&l, frames))
        return false;
    for (unsigned i = 1; i <= WAVE_PROBE_WINDOWS; i++) {
        Frame *a = &frames[(i - 1) % 2], *b = &frames[i % 2];
        uint64_t t = now_us();
        if (!t)
            return false;
        if (a->us + WINDOW_US > t && usleep((unsigned)(a->us + WINDOW_US - t)))
            return false;
        if (!snapshot(&l, b) || !report(&l, a, b, i)) {
            puts("stop: snapshot failed or target changed");
            return false;
        }
    }
    return game(pid) && !faults;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("g6wave: start");
    uint64_t start = now_us();
    bool ok = probe();
    printf("g6wave: done ok=%d reads=%u faults=%u elapsed_us=%" PRIu64 "\n", ok, reads, faults,
           now_us() - start);
    return !ok;
}
