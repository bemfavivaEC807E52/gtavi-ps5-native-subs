/* gtavi_handoff.h - the contract between the loader payload (gtavi_subs_loader.c), the transient in-game loader stub
 * (gtavi_threadblob.c) and the in-game module (gtavi_subs_mod.cpp).
 *
 * Game addresses (eboot.bin RVAs, PPSA38500 01.002.001):
 *   GTAVI_MAILBOX_RVA   0x0E7C5B00..0x0E7C5BFF  256-byte status mailbox. Written only by the module (claimed when all zero,
 *                                               or holding our magic with a stale heartbeat); read by the loaders.
 *   GTAVI_HANDOFF_RVA   0x0E7C5C00..            struct gtavi_handoff (transient). Written by the loader after a verify-zero
 *                                               check, read by the stub and the module, zeroed by the loader after use.
 *   GTAVI_SLOT_END_RVA  0x0E7C5FF0              end of the verified-zero .bss gap used above (PS5_OFFSETS.md Phase 2C).
 * ps5-mvexport's alloc_shared (0x0E7C7000) and ps5-mvfg's reg_shared (0x0E7C6000) are not touched.
 *
 * Sequence:
 *   1. The loader verifies the game (title, base, build signatures, code anchors), finds a free .text padding place for
 *      the stub with cave_layout.h rules (verified zero), writes the handoff and the stub, and points the SetFlip GOT at
 *      the stub's one-shot hook (offset 0), which stores nothing but forwards every call to orig_setflip.
 *   2. On the game's flip thread the hook allocates the module region, the CPU heap and the GPU block (direct memory;
 *      the GPU block tries gpu_try[] in order, memory type gpu_type then gpu_type_alt), then creates the stub thread.
 *   3. The stub thread reads the relocated module image from image_path into the module region, reports its FNV-1a,
 *      waits for blob_ready (the loader made the region executable), runs init_array and calls
 *      module_start(handoff). module_start copies what it needs and returns 0 at once; its own threads do the rest.
 *   4. The loader restores the GOT to orig_setflip (only while it still points at the stub), stops the stub thread
 *      (run = 0), waits until neither stub path can be executing, then zeroes the stub bytes and this struct.
 *   5. The module installs its chained SetFlip hook (docs/RENDER_ARCH.md C1-C7) once the GOT holds a value outside the
 *      eboot, i.e. after step 4 restored it.
 *
 * Layout rule: append only. Every field is 8 bytes; the struct must end before GTAVI_SLOT_END_RVA.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef GTAVI_HANDOFF_H
#define GTAVI_HANDOFF_H

#include <stdint.h>

#define GTAVI_TITLE_ID "PPSA38500"
#define GTAVI_EBOOT_BASE 0x400000u
#define GTAVI_EBOOT_END_RVA 0x0E7C8000u

#define GTAVI_MAILBOX_RVA 0x0E7C5B00u
#define GTAVI_MAILBOX_BYTES 0x100u
#define GTAVI_HANDOFF_RVA 0x0E7C5C00u
#define GTAVI_SLOT_END_RVA 0x0E7C5FF0u

#define GTAVI_HANDOFF_MAGIC UINT64_C(0x3146464F48364736)  /* "6G6HOFF1" */
#define GTAVI_HANDOFF_VERSION 1u
#define GTAVI_HANDOFF_PLACEHOLDER UINT64_C(0x5a5a3647485a5a5a) /* patched into the stub: the handoff address */
#define GTAVI_STUB_THREAD_OFF 0x90u /* the stub thread entry, from the stub start */

/* verified RVAs and layout (gtavi_handoff.rva_*) */
#define GTAVI_RVA_SETFLIP_STUB 0x08F69210u
#define GTAVI_RVA_SETFLIP_GOT 0x0A3EB6C0u
#define GTAVI_RVA_SIG1 0x03F72D29u
#define GTAVI_RVA_SIG2 0x03F73F11u
#define GTAVI_RVA_WAVE_POOL 0x0DD33F80u
#define GTAVI_RVA_ACTIVE_MASK 0x0DD2CBB0u
#define GTAVI_RVA_CURSORS 0x0DD2EF58u
#define GTAVI_RVA_BANK_POOL 0x0DD79E00u
#define GTAVI_RVA_MIXER 0x0E7BB860u
#define GTAVI_RVA_ROUTES 0x0DD0A530u
#define GTAVI_RVA_SWAPCHAIN 0x0E3BEE20u
#define GTAVI_RVA_DISPLAY_CFG 0x0E7BBA80u
#define GTAVI_RVA_FLIP_INDEX 0x0E7BB968u

/* gtavi_handoff.verified: what the loader checked in executable bytes the module cannot read (eboot .text is
 * execute-only to the game process) */
#define GTAVI_V_IDENTITY 0x01u /* title PPSA38500, eboot base 0x400000 */
#define GTAVI_V_BUILD 0x02u    /* both build signatures at GTAVI_RVA_SIG1 / SIG2 */
#define GTAVI_V_WAVES 0x04u    /* the wave-pool / mask / cursor / bank cross-references (probe resolve()) */
#define GTAVI_V_MIXER 0x08u    /* the mixer anchors and checks (probe mixer_layout()) */
#define GTAVI_V_SETFLIP 0x10u  /* the SetFlip stub's jmp resolves to the GOT slot */

/* gtavi_handoff.flags */
#define GTAVI_H_AUTO 0x01u /* started by gtavi-subs-auto at a fresh launch */

#define GTAVI_GPU_TRIES 3
/* The GPU block: a control area (shader code, fences, labels, blend job tables), then two tile-layer sets of n tiles each
 * (left + right zone; 64 KiB colour + 16 KiB alpha a tile, plus each layer's position table and alignment slack). The
 * loader asks for n = 110, 72, 48 in that order (docs/RENDER_ARCH.md section 11); the module splits what it receives. */
#define GTAVI_GPU_CTRL_BYTES 0x40000u
#define GTAVI_GPU_SET_BYTES(n) ((uint64_t)(n) * 0x14000u + 0x1000u)
#define GTAVI_GPU_BYTES(n) ((GTAVI_GPU_CTRL_BYTES + 2u * GTAVI_GPU_SET_BYTES(n) + 0xFFFFu) & ~(uint64_t)0xFFFFu)
#define GTAVI_GPU_TILES_0 110u
#define GTAVI_GPU_TILES_1 72u
#define GTAVI_GPU_TILES_2 48u
#define GTAVI_HEAP_BYTES (16u * 1024u * 1024u) /* the module's CPU heap */
#define GTAVI_GPU_TYPE 0u      /* ps5vk's device-memory type in this game (ps5vk_private.h:111-115) */
#define GTAVI_GPU_TYPE_ALT 12u /* tried when type 0 is refused (ps5-mvexport's marker page type) */

struct gtavi_handoff
{
    uint64_t magic;   /* GTAVI_HANDOFF_MAGIC */
    uint64_t version; /* GTAVI_HANDOFF_VERSION */
    uint64_t size;    /* sizeof(struct gtavi_handoff) */
    uint64_t base;    /* eboot base */
    uint64_t got;     /* base + GTAVI_RVA_SETFLIP_GOT */
    uint64_t orig_setflip; /* the GOT value the stub's hook forwards to (the chain's next) */
    uint64_t stub;    /* the stub's address (the one-shot hook) */
    uint64_t verified; /* GTAVI_V_* */
    uint64_t flags;    /* GTAVI_H_* */
    uint64_t dms;      /* sceKernelGetDirectMemorySize as the loader measured it */
    /* game-process functions the stub calls (resolved by the loader) */
    uint64_t fn_create;       /* scePthreadCreate */
    uint64_t fn_usleep;       /* sceKernelUsleep */
    uint64_t fn_open, fn_read, fn_close;
    uint64_t fn_alloc_direct; /* sceKernelAllocateDirectMemory */
    uint64_t fn_map_direct;   /* sceKernelMapDirectMemory */
    uint64_t fn_avail_direct; /* sceKernelAvailableDirectMemorySize */
    /* the module image */
    uint64_t image_size;      /* bytes (the whole region, 16 KiB multiple) */
    uint64_t entry_offset;    /* module_start - region start */
    uint64_t init_array_addr; /* absolute, set once the region address is known; 0: none */
    uint64_t init_array_count;
    char image_path[64];
    /* allocation requests (loader) and results (stub hook, game flip thread) */
    uint64_t heap_bytes;              /* CPU heap for the module */
    uint64_t gpu_try[GTAVI_GPU_TRIES]; /* GPU block sizes to try, largest first; 0 ends the list */
    uint64_t gpu_type, gpu_type_alt;  /* direct memory types for the GPU block (alt: tried when the first fails) */
    uint64_t region_base;             /* module region (CPU, mapped RW then made RWX by the loader) */
    int64_t region_rc;
    uint64_t heap_base;
    int64_t heap_rc;
    uint64_t gpu_base;
    uint64_t gpu_bytes; /* the size obtained (one of gpu_try) */
    uint64_t gpu_type_used;
    int64_t gpu_rc;     /* the last sceKernelAllocateDirectMemory / Map result of the GPU block */
    uint64_t avail_before, avail_after; /* largest free direct-memory run before / after the allocations (0: unknown) */
    int64_t avail_rc;
    /* coordination */
    uint64_t run;     /* 1 while the stub thread may keep waiting; the loader clears it */
    uint64_t calls;   /* stub hook invocations */
    uint64_t created; /* the stub thread was created */
    int64_t create_rc;
    uint64_t tid;
    uint64_t alloc_done;  /* the hook finished its allocations */
    uint64_t image_ready; /* loader: the image file is complete */
    uint64_t image_loaded; /* stub: 1 read, 2 short read, 3 open failed */
    uint64_t image_checksum; /* stub: FNV-1a 64 of the bytes read */
    uint64_t blob_ready; /* loader: the region is executable, call module_start */
    uint64_t called;     /* stub: module_start returned */
    int64_t call_result;
    uint64_t heartbeat;  /* stub thread: incremented while it waits */
    uint64_t exited;     /* stub thread: left its loop (no stub code runs on it any more) */
    /* the verified game layout (RVAs) */
    uint64_t rva_wave_pool, rva_active_mask, rva_cursors, rva_bank_pool, rva_mixer, rva_routes;
    uint64_t rva_swapchain, rva_display_cfg, rva_flip_index;
};

#define GTAVI_HANDOFF_END (GTAVI_HANDOFF_RVA + sizeof(struct gtavi_handoff))
#ifdef __cplusplus
static_assert(GTAVI_HANDOFF_RVA + sizeof(gtavi_handoff) <= GTAVI_SLOT_END_RVA, "handoff fits the verified-zero gap");
#else
_Static_assert(GTAVI_HANDOFF_RVA + sizeof(struct gtavi_handoff) <= GTAVI_SLOT_END_RVA,
               "handoff fits the verified-zero gap");
#endif

/* ---- the status mailbox (resident while the module runs) ---- */
#define GTAVI_MB_MAGIC 0x424D3647u /* "G6MB" */
#define GTAVI_MB_VERSION 1u
#define GTAVI_MB_F_OWNER_LIVE 0x01u /* the module runs and refreshes heartbeat_ms */
#define GTAVI_MB_F_HOOKED 0x02u     /* its SetFlip hook is in the chain */
#define GTAVI_MB_F_BLENDING 0x04u   /* the hook records the blend */
#define GTAVI_MB_F_STOPPED 0x08u    /* stopped on request or after a failure; flips pass through */

struct gtavi_mailbox
{
    uint32_t magic;   /* GTAVI_MB_MAGIC, written last when claimed */
    uint16_t version; /* GTAVI_MB_VERSION */
    uint16_t size;    /* sizeof(struct gtavi_mailbox) */
    uint32_t seq;     /* odd while the module updates the body */
    uint32_t heartbeat_ms;
    uint32_t flags;   /* GTAVI_MB_F_* */
    uint32_t state;   /* the module's last state code (gtavi_subs_mod.cpp) */
    uint64_t module_base;
    uint64_t hook;    /* our hook entry */
    uint64_t next;    /* the chain's next */
    uint64_t flips;   /* hook calls */
    uint64_t blends;  /* blends recorded */
    uint64_t gpu_base, gpu_bytes;
    uint32_t db_generation;
    uint32_t hdr;
    uint8_t reserved[GTAVI_MAILBOX_BYTES - 88];
};
#ifdef __cplusplus
static_assert(sizeof(gtavi_mailbox) == GTAVI_MAILBOX_BYTES, "mailbox size");
#else
_Static_assert(sizeof(struct gtavi_mailbox) == GTAVI_MAILBOX_BYTES, "mailbox size");
#endif

#endif /* GTAVI_HANDOFF_H */
