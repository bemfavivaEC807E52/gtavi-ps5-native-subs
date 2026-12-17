// gtavi_heap.h - the in-game module's allocator: first fit over the 16 MiB the stub allocated (gtavi_handoff.h
// heap_base), an address-ordered free list with coalescing, 64-byte granules, a spin lock. Every allocation of the
// module (its own, the SubsDbReader's, the renderer's, the C library's through the malloc family the module defines)
// comes from here and never from the game's allocator. The flip hook does not allocate.
//
// Header-only so tests/ps5/test_module_heap.cpp exercises the same code on the host.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#include <atomic>

namespace gtavi
{
namespace heap
{
constexpr size_t kGran = 64u;
constexpr uint64_t kUsed = 0x4445535536474844ull, kAligned = 0x4E47494C36474844ull;
struct Free
{
    size_t size;
    Free *next;
};
struct Head // the 64 bytes in front of every payload
{
    size_t size;    // the whole block (kUsed), or 0 (kAligned)
    uint64_t magic; // kUsed / kAligned
    uint8_t *orig;  // kAligned: the payload of the block that holds this one
    uint64_t pad[5];
};
static_assert(sizeof(Head) == kGran, "heap header");

inline uint8_t *g_base = nullptr;
inline size_t g_size = 0, g_used = 0, g_peak = 0;
inline uint32_t g_failures = 0;
inline Free *g_free = nullptr;
inline std::atomic_flag g_lock = ATOMIC_FLAG_INIT;

struct Lock
{
    Lock()
    {
        while (g_lock.test_and_set(std::memory_order_acquire))
            __builtin_ia32_pause();
    }
    ~Lock()
    {
        g_lock.clear(std::memory_order_release);
    }
};

inline void init(void *base, size_t bytes)
{
    uint8_t *b = (uint8_t *)(((uintptr_t)base + kGran - 1u) & ~(uintptr_t)(kGran - 1u));
    bytes -= (size_t)(b - (uint8_t *)base);
    bytes &= ~(size_t)(kGran - 1u);
    g_base = b, g_size = bytes, g_used = g_peak = 0;
    g_free = (Free *)b;
    g_free->size = bytes, g_free->next = nullptr;
}

inline void *alloc(size_t n)
{
    if (!g_base || n > g_size)
        return nullptr;
    const size_t need = (n + sizeof(Head) + kGran - 1u) & ~(kGran - 1u);
    Lock l;
    Free **pp = &g_free;
    for (Free *f = g_free; f; pp = &f->next, f = f->next)
    {
        if (f->size < need)
            continue;
        if (f->size - need >= 2u * kGran)
        {
            Free *rest = (Free *)((uint8_t *)f + need);
            rest->size = f->size - need, rest->next = f->next;
            *pp = rest;
        }
        else
            *pp = f->next;
        const size_t got = f->size >= need + 2u * kGran ? need : f->size;
        Head *h = (Head *)f;
        h->size = got, h->magic = kUsed, h->orig = nullptr;
        g_used += got;
        g_peak = g_used > g_peak ? g_used : g_peak;
        return (uint8_t *)h + sizeof(Head);
    }
    g_failures++;
    return nullptr;
}

inline void release(void *p)
{
    if (!p || !g_base || (uint8_t *)p < g_base + sizeof(Head) || (uint8_t *)p >= g_base + g_size)
        return;
    Head *h = (Head *)((uint8_t *)p - sizeof(Head));
    if (h->magic == kAligned)
    {
        uint8_t *orig = h->orig;
        h->magic = 0;
        release(orig);
        return;
    }
    if (h->magic != kUsed)
        return; // not ours: never touch it
    const size_t size = h->size;
    h->magic = 0;
    Lock l;
    g_used -= size;
    Free *f = (Free *)h;
    f->size = size;
    Free *prev = nullptr, *cur = g_free;
    while (cur && cur < f)
        prev = cur, cur = cur->next;
    f->next = cur;
    if (prev)
        prev->next = f;
    else
        g_free = f;
    if (cur && (uint8_t *)f + f->size == (uint8_t *)cur)
        f->size += cur->size, f->next = cur->next;
    if (prev && (uint8_t *)prev + prev->size == (uint8_t *)f)
        prev->size += f->size, prev->next = f->next;
}

inline size_t usable(void *p)
{
    if (!p)
        return 0;
    Head *h = (Head *)((uint8_t *)p - sizeof(Head));
    if (h->magic == kAligned)
    {
        Head *o = (Head *)(h->orig - sizeof(Head));
        return o->size - sizeof(Head) - (size_t)((uint8_t *)p - h->orig);
    }
    return h->magic == kUsed ? h->size - sizeof(Head) : 0;
}

inline void *aligned(size_t align, size_t n)
{
    if (align <= kGran)
        return alloc(n);
    if (align & (align - 1u))
        return nullptr;
    uint8_t *raw = (uint8_t *)alloc(n + align);
    if (!raw)
        return nullptr;
    uint8_t *p = (uint8_t *)(((uintptr_t)raw + align - 1u) & ~(uintptr_t)(align - 1u));
    if (p != raw) // p - raw >= 64: room for the forwarding header
    {
        Head *h = (Head *)(p - sizeof(Head));
        h->size = 0, h->magic = kAligned, h->orig = raw;
    }
    return p;
}

inline void *db_alloc(void *, size_t n)
{
    return alloc(n);
}
inline void db_release(void *, void *p, size_t)
{
    release(p);
}
} // namespace heap

} // namespace gtavi
