// test_module_heap.cpp - host test of the in-game module's allocator (src/ps5/gtavi_heap.h).
//
//   1. 400,000 random malloc / aligned / realloc-style / free operations over a 16 MiB arena: every block inside the
//      arena, aligned as asked, disjoint from every other live block, its contents intact until freed;
//   2. freeing everything coalesces back to one free block of the whole arena, g_used returns to 0;
//   3. exhaustion returns nullptr and counts a failure; foreign and double frees are ignored;
//   4. four threads allocating and freeing concurrently keep the same invariants.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <random>
#include <thread>
#include <vector>

#include <malloc.h>

#include "../../src/ps5/gtavi_heap.h"

using namespace gtavi;

static int g_fail = 0, g_checks = 0;
#define CHECK(c)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        g_checks++;                                                                                                    \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            g_fail++;                                                                                                  \
            if (g_fail <= 20)                                                                                          \
                printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                  \
        }                                                                                                              \
    } while (0)

struct Live
{
    uint8_t *p;
    size_t n;
    uint8_t tag;
};

static bool intact(const Live &l)
{
    for (size_t i = 0; i < l.n; i += 97)
        if (l.p[i] != (uint8_t)(l.tag + i))
            return false;
    return l.n == 0 || l.p[l.n - 1] == (uint8_t)(l.tag + l.n - 1);
}
static void fill(const Live &l)
{
    for (size_t i = 0; i < l.n; i += 97)
        l.p[i] = (uint8_t)(l.tag + i);
    if (l.n)
        l.p[l.n - 1] = (uint8_t)(l.tag + l.n - 1);
}

static size_t free_blocks(size_t &largest, size_t &total)
{
    size_t n = 0;
    largest = total = 0;
    for (heap::Free *f = heap::g_free; f; f = f->next, n++)
        largest = std::max(largest, f->size), total += f->size;
    return n;
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const size_t arena_bytes = 16u * 1024u * 1024u;
    uint8_t *arena = (uint8_t *)_aligned_malloc(arena_bytes + 64, 0x4000);
    heap::init(arena + 13, arena_bytes); // an unaligned base is rounded up
    const size_t size0 = heap::g_size;
    CHECK(((uintptr_t)heap::g_base & 63u) == 0 && size0 <= arena_bytes && size0 + 128u >= arena_bytes);

    // ---- 1. random single-thread operations ----
    std::mt19937 rng(1234);
    std::vector<Live> live;
    uint64_t ops = 0, overlap = 0, corrupt = 0, misaligned = 0, outside = 0, nulls = 0;
    for (int i = 0; i < 400000; i++)
    {
        const uint32_t r = rng() % 100;
        if (r < 52 || live.empty())
        {
            const uint32_t kind = rng() % 10;
            size_t n = kind < 6 ? rng() % 512 : kind < 9 ? rng() % 65536 : 65536 + rng() % (1024 * 1024);
            const size_t align = (rng() % 4 == 0) ? (size_t)1 << (6 + rng() % 9) : 0; // 64 B .. 16 KiB
            uint8_t *p = (uint8_t *)(align ? heap::aligned(align, n) : heap::alloc(n));
            if (!p)
            {
                nulls++;
                continue;
            }
            misaligned += align ? ((uintptr_t)p & (align - 1)) != 0 : ((uintptr_t)p & 63u) != 0;
            outside += p < heap::g_base || p + n > heap::g_base + heap::g_size;
            CHECK(heap::usable(p) >= n);
            Live l{p, n, (uint8_t)rng()};
            fill(l);
            live.push_back(l);
        }
        else
        {
            const size_t k = rng() % live.size();
            corrupt += !intact(live[k]);
            heap::release(live[k].p);
            live[k] = live.back();
            live.pop_back();
        }
        ops++;
        if (i % 20000 == 0)
        {
            std::vector<Live> s = live;
            std::sort(s.begin(), s.end(), [](const Live &a, const Live &b) { return a.p < b.p; });
            for (size_t j = 1; j < s.size(); j++)
                overlap += s[j - 1].p + s[j - 1].n > s[j].p;
        }
    }
    for (const Live &l : live)
        corrupt += !intact(l);
    printf("random: %llu operations, %zu live, %llu refused (arena full), peak %zu bytes; overlap %llu, corrupt %llu,"
           " misaligned %llu, outside %llu\n",
           (unsigned long long)ops, live.size(), (unsigned long long)nulls, heap::g_peak, (unsigned long long)overlap,
           (unsigned long long)corrupt, (unsigned long long)misaligned, (unsigned long long)outside);
    CHECK(overlap == 0 && corrupt == 0 && misaligned == 0 && outside == 0);

    // ---- 2. everything back ----
    for (const Live &l : live)
        heap::release(l.p);
    live.clear();
    size_t largest, total;
    const size_t nfree = free_blocks(largest, total);
    printf("after freeing all: %zu free block(s), largest %zu of %zu, used %zu\n", nfree, largest, size0,
           heap::g_used);
    CHECK(nfree == 1 && largest == size0 && total == size0 && heap::g_used == 0);

    // ---- 3. exhaustion, foreign and double frees ----
    void *big = heap::alloc(size0 - 64);
    CHECK(big != nullptr);
    const uint32_t f0 = heap::g_failures;
    CHECK(heap::alloc(1) == nullptr && heap::g_failures == f0 + 1);
    heap::release(big);
    heap::release(big); // the second release finds no header and is ignored
    int stack_var = 0;
    heap::release(&stack_var); // not in the arena
    CHECK(free_blocks(largest, total) == 1 && largest == size0 && heap::g_used == 0);
    void *a = heap::aligned(0x4000, 1000);
    CHECK(a && ((uintptr_t)a & 0x3FFF) == 0 && heap::usable(a) >= 1000);
    heap::release(a);
    CHECK(heap::g_used == 0);

    // ---- 4. threads ----
    {
        std::vector<std::thread> ts;
        std::vector<uint64_t> bad(4, 0);
        for (int t = 0; t < 4; t++)
            ts.emplace_back([t, &bad] {
                std::mt19937 r(77 + t);
                std::vector<Live> mine;
                for (int i = 0; i < 100000; i++)
                {
                    if (r() % 2 || mine.empty())
                    {
                        const size_t n = r() % 4096;
                        uint8_t *p = (uint8_t *)(r() % 5 ? heap::alloc(n) : heap::aligned(256, n));
                        if (!p)
                            continue;
                        Live l{p, n, (uint8_t)(t * 50 + i)};
                        fill(l);
                        mine.push_back(l);
                    }
                    else
                    {
                        const size_t k = r() % mine.size();
                        bad[t] += !intact(mine[k]);
                        heap::release(mine[k].p);
                        mine[k] = mine.back();
                        mine.pop_back();
                    }
                }
                for (const Live &l : mine)
                {
                    bad[t] += !intact(l);
                    heap::release(l.p);
                }
            });
        for (auto &t : ts)
            t.join();
        const uint64_t b = bad[0] + bad[1] + bad[2] + bad[3];
        const size_t nf = free_blocks(largest, total);
        printf("threads: 4 x 100000 operations, %llu corrupt; afterwards %zu free block(s), used %zu\n",
               (unsigned long long)b, nf, heap::g_used);
        CHECK(b == 0 && nf == 1 && largest == size0 && heap::g_used == 0);
    }

    _aligned_free(arena);
    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
