/* gtavi_threadblob.c - compact freestanding transient in-game loader stub (< 960 bytes).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdint.h>

#include "gtavi_handoff.h"

typedef volatile struct gtavi_handoff vh_t;

static inline __attribute__((always_inline)) vh_t *hp(void)
{
    uint64_t p;
    __asm__ volatile("movabsq $0x5a5a3647485a5a5a, %0" : "=r"(p));
    return (vh_t *)(uintptr_t)p;
}

typedef uint64_t (*fn6_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef int (*create_t)(uint64_t *, void *, void *, void *, const char *);
typedef int (*usleep_t)(unsigned);
typedef int (*open_t)(const char *, int);
typedef int64_t (*read_t)(int, void *, uint64_t);
typedef int (*close_t)(int);
typedef int32_t (*alloc_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
typedef int32_t (*map_t)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
typedef int64_t (*entry_t)(void *);

static __attribute__((noinline)) uint64_t dm_map(vh_t *h, uint64_t bytes, uint32_t align, uint32_t type_prot,
                                                 volatile int64_t *rc_out)
{
    int64_t phys = 0;
    const int64_t end = (int64_t)h->dms;
    int32_t r = ((alloc_t)(uintptr_t)h->fn_alloc_direct)(0, end, bytes, align, (int32_t)(type_prot >> 16), &phys);
    void *v = 0;
    if (r == 0)
        r = ((map_t)(uintptr_t)h->fn_map_direct)(&v, bytes, (int32_t)(type_prot & 0xFFFFu), 0, phys, align);
    *rc_out = (r == 0 && !v) ? -1 : r;
    return (r == 0) ? (uint64_t)(uintptr_t)v : 0;
}

static __attribute__((noinline)) void gtavi_first_flip(vh_t *h)
{
    h->region_base = dm_map(h, h->image_size, 0x20000u, 0x33u, &h->region_rc);
    h->heap_base = dm_map(h, h->heap_bytes, 0x4000u, 0x3u, &h->heap_rc);
    for (uint32_t i = 0; i < GTAVI_GPU_TRIES && !h->gpu_base; i++)
    {
        const uint64_t bytes = h->gpu_try[i];
        if (!bytes)
            break;
        for (uint32_t t = 0; t < 2 && !h->gpu_base; t++)
        {
            const uint32_t type = (uint32_t)(t ? h->gpu_type_alt : h->gpu_type);
            const uint64_t v = dm_map(h, bytes, 0x10000u, (type << 16) | 0x33u, &h->gpu_rc);
            if (v)
            {
                h->gpu_base = v;
                h->gpu_bytes = bytes;
                h->gpu_type_used = type;
            }
        }
    }
    uint64_t tid = 0;
    h->create_rc = ((create_t)(uintptr_t)h->fn_create)(
        &tid, 0, (void *)(uintptr_t)(h->stub + GTAVI_STUB_THREAD_OFF), (void *)(uintptr_t)h, 0);
    h->tid = tid;
    h->created = (h->create_rc == 0);
    h->alloc_done = 1;
}

__attribute__((section(".text.sf"), used)) uint64_t gtavi_sf(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                                            uint64_t e, uint64_t f)
{
    vh_t *h = hp();
    if (__atomic_fetch_add(&h->calls, 1, __ATOMIC_SEQ_CST) == 0)
        gtavi_first_flip(h);
    return ((fn6_t)(uintptr_t)h->orig_setflip)(a, b, c, d, e, f);
}

__attribute__((section(".text.thread"), used)) void *gtavi_thread(void *arg)
{
    vh_t *h = (vh_t *)arg;
    const usleep_t nap = (usleep_t)(uintptr_t)h->fn_usleep;
    if (!h->region_base)
    {
        h->image_loaded = 4;
        goto park;
    }
    while (h->run && !h->image_ready)
        nap(2000);
    if (!h->image_ready)
        goto park;
    {
        const int fd = ((open_t)(uintptr_t)h->fn_open)((const char *)h->image_path, 0);
        if (fd < 0)
        {
            h->image_loaded = 3;
            goto park;
        }
        uint8_t *const dst = (uint8_t *)(uintptr_t)h->region_base;
        const uint64_t want = h->image_size;
        uint64_t off = 0;
        while (off < want)
        {
            const int64_t n = ((read_t)(uintptr_t)h->fn_read)(fd, dst + off, want - off);
            if (n <= 0)
                break;
            off += (uint64_t)n;
        }
        ((close_t)(uintptr_t)h->fn_close)(fd);
        h->image_checksum = off;
        h->image_loaded = (off == want) ? 1 : 2;
    }
    if (h->image_loaded != 1)
        goto park;
    while (h->run && !h->blob_ready)
        nap(2000);
    if (h->blob_ready && h->run)
    {
        h->call_result = ((entry_t)(uintptr_t)(h->region_base + h->entry_offset))((void *)(uintptr_t)h);
        h->called = 1;
    }
park:
    while (h->run)
    {
        h->heartbeat++;
        nap(16000);
    }
    h->exited = 1;
    return 0;
}
