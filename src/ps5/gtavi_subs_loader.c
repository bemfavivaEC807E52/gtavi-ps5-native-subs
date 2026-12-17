/* gtavi_subs_loader.c - gtavi-subs.elf: loads the gtavi-subs module into a running GTA VI (PPSA38500 01.002.001).
 *
 * Protocol: gtavi_handoff.h (steps 1-4; the module performs step 5). Flow:
 *   1. Find the game (one eboot process whose app info carries PPSA38500), wait for a fresh launch to resolve its
 *      sceAgcDcbSetFlip GOT slot (value nonzero and outside the eboot).
 *   2. Verify, read-only through mdbg_copyout: eboot base 0x400000, both build signatures, the wave-pool / mask /
 *      cursor / bank cross-references and the mixer anchors (the probe's resolve() and mixer_layout()), and that the
 *      SetFlip PLT stub jumps through the GOT slot. Any mismatch stops the loader before a single byte is written.
 *   3. Refuse when the mailbox shows a live module, or when the handoff range is not zero (a leftover handoff of our
 *      own with run == 0 excepted). Parse the embedded module and resolve every import before touching the game.
 *   4. Place the stub (gtavi_threadblob.c) in the .text padding with cave_layout.h rules, write the handoff and the
 *      stub, point the GOT at the stub. The stub's first hook call allocates the module region, the CPU heap and the
 *      GPU block on the game's flip thread and starts the stub thread.
 *   5. Relocate the module for its region, hand it over through /data/gtavi-subs/module.img (the stub thread reads it
 *      inside the game; checksum compared), make the region executable, let the stub call module_start.
 *   6. Teardown on every path: GOT back to orig_setflip while it still points at the stub, run = 0, wait until no
 *      stub code can be executing, restore the stub bytes to the padding and zero the handoff range.
 * Nothing else in the game is written: no code patches, no other .bss, no other GOT slot. The module installs its own
 * chained SetFlip hook afterwards (docs/RENDER_ARCH.md C1-C7).
 *
 * Flow and ELF handling follow ps5-mvfg native/m3b3/m3b3c.c and ps5-pc-mvfg ps5-mvexport/mvexport_loader.c; the
 * verification follows this project's probe/ps5_wave_probe.c and probe/audible.inc (all GPL-3.0).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "cave_layout.h"
#include "gtavi_handoff.h"

#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define DATA_DIR "/data/gtavi-subs"
#define LOG_PATH DATA_DIR "/gtavi-subs-loader.log"
#define LOG_PREV DATA_DIR "/gtavi-subs-loader-prev.log"
#define IMAGE_PATH DATA_DIR "/module.img"
#define AUTO_MARK DATA_DIR "/.auto"

/* exit codes */
#define RC_OK 0
#define RC_REFUSED 1 /* stopped before writing anything */
#define RC_FAILED 2  /* stopped after the install; teardown ran */
#define RC_STUB_LEFT 3 /* stopped after the install; the stub could still be executing and was left in place */

int sceKernelGetAppInfo(pid_t pid, void *info);
int64_t sceKernelGetDirectMemorySize(void);

extern const unsigned char _binary_gtavi_threadblob_bin_start[];
extern const unsigned char _binary_gtavi_threadblob_bin_end[];
extern const unsigned char _binary_gtavi_subs_module_bin_start[];
extern const unsigned char _binary_gtavi_subs_module_bin_end[];

/* ================================================================================================================== */
/* logging and time                                                                                                    */

static int g_log_fd = -1;

static void lg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void lg(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("gtavi-subs-loader: %s", line);
    if (g_log_fd >= 0)
        (void)!write(g_log_fd, line, strlen(line));
}

static void log_open(void)
{
    (void)mkdir(DATA_DIR, 0777);
    struct stat st;
    if (stat(LOG_PATH, &st) == 0 && st.st_size > 0 && rename(LOG_PATH, LOG_PREV) != 0)
        (void)unlink(LOG_PATH);
    g_log_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0777);
}

static void sleep_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
    {
    }
}

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* ================================================================================================================== */
/* process access                                                                                                      */

static void raise_rights(void)
{
    uint8_t caps[16];
    memset(caps, 0xff, sizeof(caps));
    const pid_t self = getpid();
    if (kernel_get_ucred_authid(self) != AUTHID_DEBUGGER)
        (void)kernel_set_ucred_authid(self, AUTHID_DEBUGGER);
    (void)kernel_set_ucred_caps(self, caps);
}

static int title_matches(pid_t pid)
{
    unsigned char info[256];
    memset(info, 0, sizeof(info));
    if (pid <= 0 || sceKernelGetAppInfo(pid, info) != 0)
        return 0;
    for (size_t i = 0; i + sizeof(GTAVI_TITLE_ID) - 1 <= sizeof(info); i++)
        if (!memcmp(info + i, GTAVI_TITLE_ID, sizeof(GTAVI_TITLE_ID) - 1))
            return 1;
    return 0;
}

/* the game's pid; 0: not running; -1: query failed or more than one candidate */
static pid_t find_game(void)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len)
        return -1;
    len += len / 4;
    uint8_t *buf = malloc(len);
    if (!buf)
        return -1;
    pid_t found = 0;
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0)
        found = -1;
    for (size_t off = 0; found >= 0 && off + sizeof(struct kinfo_proc) <= len;)
    {
        const struct kinfo_proc *k = (const struct kinfo_proc *)(buf + off);
        if (k->ki_structsize < (int)sizeof(*k) || (size_t)k->ki_structsize > len - off)
        {
            found = -1;
            break;
        }
        if (k->ki_stat != 5 /* SZOMB */ && strstr(k->ki_comm, "eboot") && title_matches(k->ki_pid))
            found = found ? -1 : k->ki_pid;
        off += (size_t)k->ki_structsize;
    }
    free(buf);
    return found;
}

/* 1: stopped, 0: running, -1: gone */
static int proc_state(pid_t pid)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    static unsigned char buf[8192];
    size_t len = sizeof(buf);
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len < sizeof(struct kinfo_proc))
        return -1;
    const struct kinfo_proc *k = (const struct kinfo_proc *)buf;
    if (k->ki_pid != pid || k->ki_stat == 5)
        return -1;
    return k->ki_stat == 4 /* SSTOP */ ? 1 : 0;
}

static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n)
{
    memset(dst, 0, n);
    return mdbg_copyout(pid, (intptr_t)addr, dst, n);
}

/* write with read-back; every write is logged by the caller with what */
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n, const char *what)
{
    uint8_t *back = malloc(n);
    if (!back)
        return -1;
    int ok = kernel_proc_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
             memcmp(back, src, n) == 0;
    if (!ok)
        ok = mdbg_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && memcmp(back, src, n) == 0;
    free(back);
    if (what)
        lg("  write %s: %zu bytes at %#llx %s\n", what, n, (unsigned long long)addr, ok ? "ok" : "FAILED");
    return ok ? 0 : -1;
}

static int stop_game(pid_t pid)
{
    if (kill(pid, SIGSTOP) != 0)
        return 0;
    for (int i = 0; i < 200 && proc_state(pid) == 0; i++)
        sleep_ms(2);
    return 1;
}

static void cont_game(pid_t pid)
{
    for (int i = 0; i < 20; i++)
    {
        kill(pid, SIGCONT);
        sleep_ms(4);
        if (proc_state(pid) != 1)
            break;
    }
}

/* GOT expect -> value while the game is stopped; 0 on success, 1 when the slot no longer holds expect, -1 on error */
static int swap_got(pid_t pid, uintptr_t got, uint64_t expect, uint64_t value, const char *what)
{
    const int stopped = stop_game(pid);
    uint64_t cur = 0;
    int r;
    if (rd(pid, got, &cur, 8) != 0)
        r = -1;
    else if (cur != expect)
        r = 1;
    else
        r = wr(pid, got, &value, 8, what);
    if (stopped)
        cont_game(pid);
    if (r == 1)
        lg("  GOT %#llx holds %#llx, not %#llx: left unchanged (%s)\n", (unsigned long long)got,
           (unsigned long long)cur, (unsigned long long)expect, what);
    return r;
}

static uintptr_t lib_sym(pid_t pid, const char *sym)
{
    static const char *const libs[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]); i++)
    {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0)
        {
            const intptr_t a = kernel_dynlib_dlsym(pid, h, sym);
            if (a)
                return (uintptr_t)a;
        }
    }
    return 0;
}

static uint32_t u32le(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* ================================================================================================================== */
/* verification (read-only)                                                                                            */

static int verify_identity(pid_t pid, uintptr_t base)
{
    static const uint8_t sig1[] = {0x48, 0x89, 0xdf, 0x4c, 0x89, 0xe6, 0x41, 0x88, 0x84, 0x24,
                                   0x2c, 0x04, 0,    0,    0xe8, 0x24, 8,    0,    0};
    static const uint8_t sig2[] = {0x83, 0xbb, 0x88, 0x0c, 0, 0, 0, 0xc6, 5, 0xcd, 0x17, 0xf6, 7, 1};
    uint8_t a[sizeof(sig1)], b[sizeof(sig2)];
    if (base != GTAVI_EBOOT_BASE)
    {
        lg("REFUSED: eboot base %#llx, expected %#x\n", (unsigned long long)base, GTAVI_EBOOT_BASE);
        return 0;
    }
    if (rd(pid, base + GTAVI_RVA_SIG1, a, sizeof(a)) || rd(pid, base + GTAVI_RVA_SIG2, b, sizeof(b)) ||
        memcmp(a, sig1, sizeof(a)) || memcmp(b, sig2, sizeof(b)))
    {
        lg("REFUSED: build signatures at %#x / %#x do not match 01.002.001\n", GTAVI_RVA_SIG1, GTAVI_RVA_SIG2);
        return 0;
    }
    lg("build 01.002.001: signatures %#x, %#x match 2/2\n", GTAVI_RVA_SIG1, GTAVI_RVA_SIG2);
    return 1;
}

/* the probe's resolve(): both instruction sites decode to the same wave pool, mask, bank pool and stride, and the
 * slot lookup reads the signed bank word at +0x68 */
static int verify_waves(pid_t pid, uintptr_t base)
{
    enum
    {
        N = 1280,
        CURSOR_GAP = 0x23a8,
        PAIR_OFFSET = 0x68,
        FIRST = 0x0a400000,
        END = 0x0f60e048
    };
    static const struct
    {
        uint32_t load, lea, mul, index;
        uint8_t lea_reg, mul_rex, mul_reg, add_reg, index_op[4];
    } site[] = {{0x60329b, 0x191613, 0x93f15, 0x6035c0, 0x0d, 0x4d, 0xc8, 0x0d, {0x4c, 0x8d, 0xb4, 0x08}},
                {0x6d825d, 0x6d828e, 0x6046f8, 0x6047a1, 0x15, 0x4c, 0xc7, 0x05, {0x4a, 0x8d, 0x84, 0x02}}};
    uint32_t wave = 0, mask = 0, bank = 0, stride = 0;
    for (unsigned i = 0; i < sizeof(site) / sizeof(site[0]); i++)
    {
        uint8_t w[7], m[7], b[14], c[8];
        if (rd(pid, base + site[i].load, w, 7) || rd(pid, base + site[i].lea, m, 7) ||
            rd(pid, base + site[i].mul, b, 14) || rd(pid, base + site[i].index, c, 8))
            return 0;
        if (memcmp(w, "\x48\x8b\x05", 3) || m[0] != 0x48 || m[1] != 0x8d || m[2] != site[i].lea_reg ||
            b[0] != site[i].mul_rex || b[1] != 0x69 || b[2] != site[i].mul_reg || b[7] != 0x4c || b[8] != 3 ||
            b[9] != site[i].add_reg || memcmp(c, site[i].index_op, 4) || u32le(c + 4) != CURSOR_GAP)
        {
            lg("REFUSED: wave cross-reference %u instruction bytes differ\n", i);
            return 0;
        }
        const uint32_t wv = site[i].load + 7 + u32le(w + 3), mk = site[i].lea + 7 + u32le(m + 3);
        const uint32_t bk = site[i].mul + 14 + u32le(b + 10), st = u32le(b + 3);
        if (wv < FIRST || wv > END - 16 || mk < FIRST || mk > END - 0x8000 || wv - mk != CURSOR_GAP + N * 16 + 0x28 ||
            bk < FIRST || bk > END - 8 || st != 0x870 ||
            (i && (wv != wave || mk != mask || bk != bank || st != stride)))
        {
            lg("REFUSED: wave cross-reference %u decodes wave=%#x mask=%#x bank=%#x stride=%#x\n", i, wv, mk, bk, st);
            return 0;
        }
        wave = wv, mask = mk, bank = bk, stride = st;
    }
    uint8_t lookup[23], pair[16];
    if (rd(pid, base + 0xaf3737, lookup, sizeof(lookup)) || rd(pid, base + 0xaf3787, pair, sizeof(pair)) ||
        memcmp(lookup, "\x48\x8b\x1d", 3) || memcmp(lookup + 16, "\x0f\xaf\x05", 3) ||
        0xaf373eu + u32le(lookup + 3) != wave || 0xaf374eu + u32le(lookup + 19) != wave + 12 ||
        memcmp(pair, "\x48\x0f\xbf\x53", 4) || pair[4] != PAIR_OFFSET ||
        memcmp(pair + 5, "\x48\x83\xfa\xff\x74\x07\x66\x83\x7b", 9) || pair[14] != PAIR_OFFSET + 2 || pair[15] != 0xff)
    {
        lg("REFUSED: wave slot lookup at 0xaf3737 / 0xaf3787 differs\n");
        return 0;
    }
    if (wave != GTAVI_RVA_WAVE_POOL || mask != GTAVI_RVA_ACTIVE_MASK || mask + CURSOR_GAP != GTAVI_RVA_CURSORS ||
        bank != GTAVI_RVA_BANK_POOL)
    {
        lg("REFUSED: decoded layout wave=%#x mask=%#x bank=%#x differs from the contract\n", wave, mask, bank);
        return 0;
    }
    lg("wave layout: pool %#x mask %#x cursors %#x banks %#x stride %#x (2 sites + slot lookup)\n", wave, mask,
       mask + CURSOR_GAP, bank, stride);
    /* data state: informational (the audio system may not be initialised at an early injection; the module checks) */
    struct
    {
        uint64_t objects;
        uint32_t capacity, stride;
    } pool;
    uint64_t banks = 0;
    if (rd(pid, base + wave, &pool, sizeof(pool)) == 0 && rd(pid, base + bank, &banks, 8) == 0)
        lg("wave pool data: objects %#llx capacity %u stride %#x, bank pool %#llx\n",
           (unsigned long long)pool.objects, pool.capacity, pool.stride, (unsigned long long)banks);
    return 1;
}

/* the probe's mixer_layout(): manager and route-table references, voice backlink, bus lifecycle, stride, fan-out */
static int verify_mixer(pid_t pid, uintptr_t base)
{
    static const struct
    {
        uint32_t site;
        uint8_t prefix[3];
    } anchors[] = {{0xaf1e6e, {0x48, 0x8b, 0x05}},
                   {0x838434a, {0x48, 0x8b, 0x15}},
                   {0xaf1eb4, {0x4c, 0x8d, 0x0d}},
                   {0x838437a, {0x48, 0x8d, 0x05}}};
    uint32_t r[4];
    for (unsigned i = 0; i < 4; i++)
    {
        uint8_t op[7];
        if (rd(pid, base + anchors[i].site, op, sizeof(op)) || memcmp(op, anchors[i].prefix, 3))
        {
            lg("REFUSED: mixer anchor %#x differs\n", anchors[i].site);
            return 0;
        }
        r[i] = anchors[i].site + 7 + u32le(op + 3);
    }
    if (r[0] != r[1] || r[2] != r[3] || r[0] != GTAVI_RVA_MIXER || r[2] + 0x10000u != GTAVI_RVA_ROUTES)
    {
        lg("REFUSED: mixer anchors decode manager %#x/%#x routes %#x/%#x\n", r[0], r[1], r[2], r[3]);
        return 0;
    }
    static const struct
    {
        uint32_t rva;
        uint8_t bytes[7];
    } checks[] = {
        {0xadc27c, {0x0f, 0xbf, 0x8f, 0xf8, 0x05, 0, 0}},  {0x83829b3, {0x0f, 0xbf, 0x8f, 0xf8, 0x05, 0, 0}},
        {0x1856ba1, {0x49, 0x69, 0xcd, 0x20, 0x08, 0, 0}}, {0x1856bac, {0xff, 0x84, 0x08, 0xe0, 0x07, 0, 0}},
        {0x7b8381, {0x48, 0x69, 0xc0, 0x20, 0x08, 0, 0}},  {0x7b838c, {0xff, 0x8c, 0x01, 0xe0, 0x07, 0, 0}},
        {0xada014, {0x45, 0x8b, 0x90, 0xcc, 0x07, 0, 0}},  {0x8384333, {0x41, 0x8b, 0x80, 0x34, 0x02, 0, 0}}};
    for (unsigned i = 0; i < sizeof(checks) / sizeof(checks[0]); i++)
    {
        uint8_t op[7];
        if (rd(pid, base + checks[i].rva, op, sizeof(op)) || memcmp(op, checks[i].bytes, sizeof(op)))
        {
            lg("REFUSED: mixer check %#x differs\n", checks[i].rva);
            return 0;
        }
    }
    lg("mixer layout: manager %#x routes %#x (12 signatures)\n", r[0], r[2] + 0x10000u);
    return 1;
}

/* the SetFlip PLT stub is `jmp *disp32(%rip)` into the GOT slot of the contract */
static int verify_setflip(pid_t pid, uintptr_t base)
{
    uint8_t stub[6];
    int32_t disp = 0;
    if (rd(pid, base + GTAVI_RVA_SETFLIP_STUB, stub, 6) || stub[0] != 0xff || stub[1] != 0x25)
    {
        lg("REFUSED: SetFlip stub at %#x is not a GOT jump\n", GTAVI_RVA_SETFLIP_STUB);
        return 0;
    }
    memcpy(&disp, stub + 2, 4);
    const uint64_t got = (uint64_t)base + GTAVI_RVA_SETFLIP_STUB + 6 + (int64_t)disp;
    if (got != (uint64_t)base + GTAVI_RVA_SETFLIP_GOT)
    {
        lg("REFUSED: SetFlip stub jumps through %#llx, not the GOT slot %#llx\n", (unsigned long long)got,
           (unsigned long long)(base + GTAVI_RVA_SETFLIP_GOT));
        return 0;
    }
    return 1;
}

/* ================================================================================================================== */
/* the embedded module                                                                                                 */

typedef struct
{
    unsigned char e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} g6_ehdr;
typedef struct
{
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} g6_phdr;
typedef struct
{
    int64_t d_tag;
    uint64_t d_val;
} g6_dyn;
typedef struct
{
    uint32_t st_name;
    unsigned char st_info, st_other;
    uint16_t st_shndx;
    uint64_t st_value, st_size;
} g6_sym;
typedef struct
{
    uint64_t r_offset, r_info;
    int64_t r_addend;
} g6_rela;

#define G6_PT_LOAD 1
#define G6_PT_DYNAMIC 2
#define G6_DT_NULL 0
#define G6_DT_NEEDED 1
#define G6_DT_PLTRELSZ 2
#define G6_DT_STRTAB 5
#define G6_DT_SYMTAB 6
#define G6_DT_RELA 7
#define G6_DT_RELASZ 8
#define G6_DT_STRSZ 10
#define G6_DT_SYMENT 11
#define G6_DT_JMPREL 23
#define G6_DT_INIT_ARRAY 25
#define G6_DT_INIT_ARRAYSZ 27
#define G6_R_64 1
#define G6_R_GLOB_DAT 6
#define G6_R_JUMP_SLOT 7
#define G6_R_RELATIVE 8
#define MAX_NEEDED 16
#define MAX_RELA_TABLES 2

struct module_image
{
    const uint8_t *elf;
    size_t len;
    const g6_phdr *ph;
    int phnum;
    uint64_t min_vaddr, total, entry_off;
    uint64_t strtab_off, strsz, symtab_off, syment;
    uint64_t rela_off[MAX_RELA_TABLES], rela_n[MAX_RELA_TABLES];
    int nrela_tables;
    uint64_t init_array, init_arraysz;
    uint32_t needed[MAX_NEEDED];
    int nneeded;
    uint64_t *import; /* resolved value per relocation (0 for RELATIVE), table after table */
    uint64_t nrel;
    uint32_t n_relative, n_imports;
};

static uint64_t align_up(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

static uint64_t v2off(const struct module_image *im, uint64_t vaddr, uint64_t bytes)
{
    for (int i = 0; i < im->phnum; i++)
    {
        const g6_phdr *p = &im->ph[i];
        if (p->p_type == G6_PT_LOAD && vaddr >= p->p_vaddr && vaddr - p->p_vaddr <= p->p_filesz &&
            bytes <= p->p_filesz - (vaddr - p->p_vaddr))
            return p->p_offset + (vaddr - p->p_vaddr);
    }
    return UINT64_MAX;
}

static int decode_id(const char *s)
{
    static const char *alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    int v = 0;
    for (; *s; s++)
    {
        const char *p = strchr(alpha, *s);
        if (!p || v > (1 << 20))
            return -1;
        v = v * 64 + (int)(p - alpha);
    }
    return v;
}

static const char *str_at(const struct module_image *im, uint64_t off)
{
    if (off >= im->strsz)
        return "";
    const char *s = (const char *)im->elf + im->strtab_off + off;
    return memchr(s, 0, im->strsz - off) ? s : "";
}

static int image_parse(struct module_image *im)
{
    const g6_ehdr *eh = (const g6_ehdr *)im->elf;
    if (im->len < sizeof(*eh) || memcmp(eh->e_ident, "\x7f" "ELF", 4) || eh->e_ident[4] != 2 || eh->e_machine != 62 ||
        eh->e_phentsize != sizeof(g6_phdr) || eh->e_phoff > im->len ||
        (uint64_t)eh->e_phnum * sizeof(g6_phdr) > im->len - eh->e_phoff)
    {
        lg("REFUSED: the embedded module is not a well-formed x86-64 ELF (%zu bytes)\n", im->len);
        return 0;
    }
    im->ph = (const g6_phdr *)(im->elf + eh->e_phoff);
    im->phnum = eh->e_phnum;
    const g6_phdr *dyn = NULL;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < im->phnum; i++)
    {
        const g6_phdr *p = &im->ph[i];
        if (p->p_type == G6_PT_DYNAMIC)
            dyn = p;
        if (p->p_type != G6_PT_LOAD)
            continue;
        if (p->p_offset > im->len || p->p_filesz > im->len - p->p_offset || p->p_filesz > p->p_memsz)
        {
            lg("REFUSED: module segment %d outside the file\n", i);
            return 0;
        }
        lo = p->p_vaddr < lo ? p->p_vaddr : lo;
        hi = p->p_vaddr + p->p_memsz > hi ? p->p_vaddr + p->p_memsz : hi;
        lg("  module PT_LOAD off %#llx vaddr %#llx filesz %#llx memsz %#llx flags %#x\n",
           (unsigned long long)p->p_offset, (unsigned long long)p->p_vaddr, (unsigned long long)p->p_filesz,
           (unsigned long long)p->p_memsz, p->p_flags);
    }
    if (!dyn || lo == UINT64_MAX || hi <= lo || dyn->p_offset > im->len || dyn->p_filesz > im->len - dyn->p_offset ||
        eh->e_entry < lo || eh->e_entry >= hi)
    {
        lg("REFUSED: module has no usable PT_DYNAMIC / PT_LOAD / entry\n");
        return 0;
    }
    im->min_vaddr = lo;
    im->total = align_up(hi - lo, 0x4000);
    im->entry_off = eh->e_entry - lo;
    uint64_t strtab = 0, symtab = 0, rela = 0, relasz = 0, jmprel = 0, pltrelsz = 0;
    im->syment = sizeof(g6_sym);
    const g6_dyn *d = (const g6_dyn *)(im->elf + dyn->p_offset);
    const size_t nd = dyn->p_filesz / sizeof(g6_dyn);
    for (size_t i = 0; i < nd && d[i].d_tag != G6_DT_NULL; i++)
    {
        switch (d[i].d_tag)
        {
        case G6_DT_NEEDED:
            if (im->nneeded < MAX_NEEDED)
                im->needed[im->nneeded++] = (uint32_t)d[i].d_val;
            break;
        case G6_DT_STRTAB: strtab = d[i].d_val; break;
        case G6_DT_STRSZ: im->strsz = d[i].d_val; break;
        case G6_DT_SYMTAB: symtab = d[i].d_val; break;
        case G6_DT_SYMENT: im->syment = d[i].d_val; break;
        case G6_DT_RELA: rela = d[i].d_val; break;
        case G6_DT_RELASZ: relasz = d[i].d_val; break;
        case G6_DT_JMPREL: jmprel = d[i].d_val; break;
        case G6_DT_PLTRELSZ: pltrelsz = d[i].d_val; break;
        case G6_DT_INIT_ARRAY: im->init_array = d[i].d_val; break;
        case G6_DT_INIT_ARRAYSZ: im->init_arraysz = d[i].d_val; break;
        default: break;
        }
    }
    im->strtab_off = strtab ? v2off(im, strtab, im->strsz) : UINT64_MAX;
    im->symtab_off = symtab ? v2off(im, symtab, 0) : UINT64_MAX;
    if (im->strtab_off == UINT64_MAX || im->symtab_off == UINT64_MAX || im->syment < sizeof(g6_sym) || !rela)
    {
        lg("REFUSED: module dynamic table lacks strtab / symtab / rela\n");
        return 0;
    }
    im->rela_off[0] = v2off(im, rela, relasz);
    im->rela_n[0] = relasz / sizeof(g6_rela);
    im->nrela_tables = 1;
    if (jmprel && pltrelsz && !(jmprel >= rela && jmprel + pltrelsz <= rela + relasz))
    {
        im->rela_off[1] = v2off(im, jmprel, pltrelsz);
        im->rela_n[1] = pltrelsz / sizeof(g6_rela);
        im->nrela_tables = 2;
    }
    for (int t = 0; t < im->nrela_tables; t++)
        if (im->rela_off[t] == UINT64_MAX)
        {
            lg("REFUSED: module relocation table %d outside the file\n", t);
            return 0;
        }
    if (im->init_arraysz % 8 || (im->init_array && (im->init_array < lo || im->init_array + im->init_arraysz > hi)))
    {
        lg("REFUSED: module init_array outside the image\n");
        return 0;
    }
    lg("module: %zu bytes, image %#llx bytes, entry +%#llx, %d needed, %llu + %llu relocations, %llu init entries\n",
       im->len, (unsigned long long)im->total, (unsigned long long)im->entry_off, im->nneeded,
       (unsigned long long)im->rela_n[0], (unsigned long long)(im->nrela_tables > 1 ? im->rela_n[1] : 0),
       (unsigned long long)(im->init_arraysz / 8));
    return 1;
}

static const g6_rela *rela_at(const struct module_image *im, int t, uint64_t i)
{
    return (const g6_rela *)(im->elf + im->rela_off[t] + i * sizeof(g6_rela));
}

/* every import's address in the game process, before anything is written */
static int image_resolve(pid_t pid, struct module_image *im)
{
    im->nrel = im->rela_n[0] + (im->nrela_tables > 1 ? im->rela_n[1] : 0);
    im->import = calloc(im->nrel ? im->nrel : 1, sizeof(uint64_t));
    if (!im->import)
        return 0;
    uint32_t failed = 0;
    uint64_t k = 0;
    for (int t = 0; t < im->nrela_tables; t++)
        for (uint64_t i = 0; i < im->rela_n[t]; i++, k++)
        {
            g6_rela r;
            memcpy(&r, rela_at(im, t, i), sizeof(r));
            const uint32_t type = (uint32_t)(r.r_info & 0xffffffffu), symidx = (uint32_t)(r.r_info >> 32);
            if (r.r_offset < im->min_vaddr || r.r_offset - im->min_vaddr > im->total - 8)
            {
                lg("  relocation at %#llx outside the image\n", (unsigned long long)r.r_offset);
                failed++;
                continue;
            }
            if (type == G6_R_RELATIVE)
            {
                im->n_relative++;
                continue;
            }
            if (type != G6_R_GLOB_DAT && type != G6_R_JUMP_SLOT && type != G6_R_64)
            {
                lg("  relocation type %u at %#llx not supported\n", type, (unsigned long long)r.r_offset);
                failed++;
                continue;
            }
            const uint64_t so = im->symtab_off + (uint64_t)symidx * im->syment;
            if (so > im->len || im->len - so < sizeof(g6_sym))
            {
                failed++;
                continue;
            }
            g6_sym sym;
            memcpy(&sym, im->elf + so, sizeof(sym));
            const char *mangled = str_at(im, sym.st_name); /* NID#LIBID#MODULEID */
            const char *h1 = strchr(mangled, '#'), *h2 = h1 ? strchr(h1 + 1, '#') : NULL;
            const int mod = h2 ? decode_id(h2 + 1) : -1;
            if (!h1 || !h2 || mod < 1 || mod > im->nneeded)
            {
                lg("  import sym[%u] '%s' has no module\n", symidx, mangled);
                failed++;
                continue;
            }
            char soname[64], nid[32];
            snprintf(soname, sizeof(soname), "%s", str_at(im, im->needed[mod - 1]));
            const size_t sl = strlen(soname);
            if (sl >= 4 && sl + 1 < sizeof(soname) && !strcmp(soname + sl - 4, ".prx"))
                strcpy(soname + sl - 4, ".sprx");
            size_t nl = (size_t)(h1 - mangled);
            nl = nl < sizeof(nid) ? nl : sizeof(nid) - 1;
            memcpy(nid, mangled, nl);
            nid[nl] = 0;
            uint32_t h = 0;
            intptr_t addr = 0;
            if (kernel_dynlib_handle(pid, soname, &h) == 0 && h)
                addr = kernel_dynlib_resolve(pid, h, nid);
            if (!addr && (sym.st_info >> 4) == 2 /* STB_WEAK */)
            {
                lg("  weak import %s (%s) absent: 0\n", nid, soname);
                continue; /* import[k] stays 0 */
            }
            if (!addr)
            {
                lg("  import %s (%s) NOT RESOLVED\n", nid, soname);
                failed++;
                continue;
            }
            im->import[k] = (uint64_t)addr + (uint64_t)r.r_addend;
            im->n_imports++;
        }
    lg("module imports: %u resolved, %u RELATIVE, %u failed\n", im->n_imports, im->n_relative, failed);
    return failed == 0;
}

/* the relocated image for region base ldbase (calloc'ed; bss zero) */
static uint8_t *image_build(const struct module_image *im, uint64_t ldbase)
{
    uint8_t *img = calloc(1, im->total);
    if (!img)
        return NULL;
    for (int i = 0; i < im->phnum; i++)
    {
        const g6_phdr *p = &im->ph[i];
        if (p->p_type == G6_PT_LOAD && p->p_filesz)
            memcpy(img + (p->p_vaddr - im->min_vaddr), im->elf + p->p_offset, p->p_filesz);
    }
    uint64_t k = 0;
    for (int t = 0; t < im->nrela_tables; t++)
        for (uint64_t i = 0; i < im->rela_n[t]; i++, k++)
        {
            g6_rela r;
            memcpy(&r, rela_at(im, t, i), sizeof(r));
            const uint32_t type = (uint32_t)(r.r_info & 0xffffffffu);
            const uint64_t at = r.r_offset - im->min_vaddr;
            const uint64_t value = type == G6_R_RELATIVE ? ldbase + (uint64_t)r.r_addend - im->min_vaddr : im->import[k];
            memcpy(img + at, &value, 8);
        }
    return img;
}

static uint64_t fnv1a(const uint8_t *p, uint64_t n)
{
    uint64_t s = 1469598103934665603ULL;
    for (uint64_t i = 0; i < n; i++)
    {
        s ^= (uint64_t)p[i];
        s *= 1099511628211ULL;
    }
    return s;
}

/* ================================================================================================================== */
/* stub placement                                                                                                      */

/* the stub's place in the .text padding: cave_layout.h rules with the QoL payload ranges and ps5-mvfg's usual places
 * (docs/RENDER_ARCH.md section 6.1, K1) taken in addition; the bytes it covers are all padding */
static uint32_t place_stub(pid_t pid, uintptr_t base, uint32_t len, uint8_t *pad_out)
{
    static uint8_t area[CL_HI - CL_LO];
    if (rd(pid, base + CL_LO, area, sizeof(area)) != 0)
    {
        lg("REFUSED: .text padding %#x..%#x unreadable\n", CL_LO, CL_HI);
        return 0;
    }
    const uint8_t pad = cl_pad_byte(area);
    struct cl_range extra[CL_MAX_EXTRA];
    const char *who[CL_NKNOWN];
    int n = cl_known_present(area, pad, extra, (int)CL_NKNOWN, who);
    for (int k = 0; k < n; k++)
        lg("  padding: present %s %#x+%u\n", who[k], extra[k].va, extra[k].len);
    static const struct { uint32_t va, len; const char *who; } known_other[] = {
        {0x08F6A980u, 500u,  "qol mandy"},
        {0x08F6AE70u, 0xFBu, "qol easy-gun"},
        {0x08F6BC70u, 346u,  "qol gfx-unlock"},
        {0x08F6A000u, 3877u, "ps5-mvfg reghook"},
        {0x08F6AF80u, 0x40u, "ps5-mvfg world-wait"},
        {0x08F6B000u, 2068u, "ps5-mvfg/mvexport threadblob"},
    };
    for (size_t k = 0; k < sizeof(known_other) / sizeof(known_other[0]); k++)
    {
        int present = 0;
        const uint32_t off = known_other[k].va - CL_LO;
        for (uint32_t i = 0; i < known_other[k].len && off + i < sizeof(area); i++)
            if (area[off + i] != pad)
            {
                present = 1;
                break;
            }
        if (present && n < CL_MAX_EXTRA)
        {
            extra[n].va = known_other[k].va;
            extra[n].len = known_other[k].len;
            n++;
            lg("  padding: present %s %#x+%u\n", known_other[k].who, known_other[k].va, known_other[k].len);
        }
    }
    struct cl_piece piece = {"gtavi-stub", 0u, len, 0u};
    if (cl_place(area, pad, extra, n, &piece, 1) >= 0 || !piece.va)
    {
        lg("REFUSED: no free %u-byte place in the .text padding (pad=%#x)\n", len, pad);
        for (uint32_t i = 0; i < sizeof(area); )
        {
            while (i < sizeof(area) && area[i] == pad) i++;
            uint32_t s = i;
            while (i < sizeof(area) && area[i] != pad) i++;
            if (i > s)
                lg("  non-pad run: %#x..%#x (%u bytes)\n", CL_LO + s, CL_LO + i, i - s);
        }
        return 0;
    }
    for (uint32_t i = 0; i < len; i++)
        if (area[piece.va - CL_LO + i] != pad)
        {
            lg("REFUSED: chosen place %#x is not all padding\n", piece.va);
            return 0;
        }
    *pad_out = pad;
    lg("stub place: %#x..%#x (%u bytes, padding byte %#x)\n", piece.va, piece.va + len, len, pad);
    return piece.va;
}

/* ================================================================================================================== */
/* main                                                                                                                */

struct g6_session
{
    pid_t pid;
    uintptr_t base, got, hbase, stub;
    uint64_t orig;
    uint32_t stub_len;
    uint8_t pad;
    uint8_t *blob; /* the stub bytes as written */
    int written;    /* the handoff and the stub are in the game */
    int hooked;     /* the GOT was pointed at the stub */
    int image_file; /* IMAGE_PATH was written */
};

#define HOFF(f) offsetof(struct gtavi_handoff, f)

static int hset(const struct g6_session *s, size_t off, uint64_t v, const char *what)
{
    return wr(s->pid, s->hbase + off, &v, 8, what);
}

static int hget(const struct g6_session *s, struct gtavi_handoff *h)
{
    return rd(s->pid, s->hbase, h, sizeof(*h));
}

static void log_allocations(const struct gtavi_handoff *h)
{
    lg("allocations (game flip thread, %llu hook calls):\n", (unsigned long long)h->calls);
    lg("  module region %#llx (%#llx bytes) rc %#llx\n", (unsigned long long)h->region_base,
       (unsigned long long)h->image_size, (unsigned long long)h->region_rc);
    lg("  CPU heap      %#llx (%#llx bytes) rc %#llx\n", (unsigned long long)h->heap_base,
       (unsigned long long)h->heap_bytes, (unsigned long long)h->heap_rc);
    lg("  GPU block     %#llx (%llu bytes of tries %llu/%llu/%llu, type %llu) rc %#llx\n",
       (unsigned long long)h->gpu_base, (unsigned long long)h->gpu_bytes, (unsigned long long)h->gpu_try[0],
       (unsigned long long)h->gpu_try[1], (unsigned long long)h->gpu_try[2], (unsigned long long)h->gpu_type_used,
       (unsigned long long)h->gpu_rc);
    lg("  largest free direct memory before %llu MiB, after %llu MiB (query rc %#llx)\n",
       (unsigned long long)(h->avail_before >> 20), (unsigned long long)(h->avail_after >> 20),
       (unsigned long long)h->avail_rc);
    lg("  stub thread: created %llu rc %#llx tid %#llx\n", (unsigned long long)h->created,
       (unsigned long long)h->create_rc, (unsigned long long)h->tid);
}

/* teardown (steps a-d of the contract); returns 1 when the stub was restored, 0 when it was left in place */
static int teardown(struct g6_session *s, const char *why)
{
    lg("teardown (%s)\n", why);
    if (s->image_file)
    {
        (void)unlink(IMAGE_PATH);
        s->image_file = 0;
    }
    if (!s->written)
        return 1;
    /* a: the GOT back to the chain's next, only while it still holds the stub. g: 0 restored (or never hooked),
     * 1 another hook was chained on top of the stub (it forwards to the stub: the stub must stay), -1 access error */
    int g = 0;
    if (s->hooked)
    {
        g = swap_got(s->pid, s->got, s->stub, s->orig, "GOT -> orig_setflip");
        if (g == 1)
        {
            uint64_t cur = 0;
            if (rd(s->pid, s->got, &cur, 8) == 0 && cur == s->orig)
                g = 0; /* already the chain's next */
            else
                lg("  WARNING: another hook replaced the stub in the GOT; the stub stays in its chain\n");
        }
        else if (g < 0)
            lg("  WARNING: the GOT could not be read or written; the stub stays in place\n");
    }
    const int64_t t_restore = now_ms() - (s->hooked ? 0 : 500);
    /* b: the stub thread may stop waiting */
    (void)hset(s, HOFF(run), 0, "handoff.run = 0");
    /* c: no stub path may still execute. The GOT no longer leads to the hook and 500 ms passed (a call that entered
     * before the restore has returned); the hook's first-call work is finished (calls == 0, or alloc_done, its last
     * store); the stub thread was never created or has left its loop. A thread still inside module_start keeps the
     * stub: its return address lies in the stub. */
    struct gtavi_handoff h;
    memset(&h, 0, sizeof(h));
    int safe = 0;
    for (int64_t t = now_ms(); g == 0 && now_ms() - t < 5000;)
    {
        if (proc_state(s->pid) < 0)
        {
            lg("  game exited: nothing left to clean\n");
            return 1;
        }
        if (hget(s, &h) == 0 && now_ms() - t_restore >= 500)
        {
            uint64_t cur = 0;
            if (rd(s->pid, s->got, &cur, 8) != 0 || cur == s->stub)
                break;
            if ((h.calls == 0 || h.alloc_done) && (!h.created || h.exited))
            {
                safe = 1;
                break;
            }
        }
        sleep_ms(50);
    }
    if (!safe)
    {
        lg("  stub left in place at %#llx: a stub path may still be executing (calls %llu alloc_done %llu created %llu "
           "exited %llu blob_ready %llu called %llu)\n",
           (unsigned long long)s->stub, (unsigned long long)h.calls, (unsigned long long)h.alloc_done,
           (unsigned long long)h.created, (unsigned long long)h.exited, (unsigned long long)h.blob_ready,
           (unsigned long long)h.called);
        return 0;
    }
    sleep_ms(200); /* the epilogue after the final store of the hook or the thread */
    /* d: the stub bytes back to padding, the handoff range to zero */
    uint8_t *cur = malloc(s->stub_len), *padding = malloc(s->stub_len);
    if (!cur || !padding)
    {
        free(cur);
        free(padding);
        return 0;
    }
    memset(padding, s->pad, s->stub_len);
    int restored = 0;
    if (rd(s->pid, s->stub, cur, s->stub_len) == 0 && !memcmp(cur, s->blob, s->stub_len))
        restored = wr(s->pid, s->stub, padding, s->stub_len, "stub -> padding") == 0;
    else
        lg("  stub bytes changed since they were written: left as they are\n");
    free(cur);
    free(padding);
    static const uint8_t zero[GTAVI_SLOT_END_RVA - GTAVI_HANDOFF_RVA];
    uint8_t back[sizeof(zero)];
    const int zeroed = wr(s->pid, s->hbase, zero, sizeof(zero), "handoff range -> 0") == 0 &&
                       rd(s->pid, s->hbase, back, sizeof(back)) == 0 && !memcmp(back, zero, sizeof(zero));
    lg("  stub restored %d, handoff zeroed %d\n", restored, zeroed);
    return restored;
}

static int wait_field(const struct g6_session *s, size_t off, uint64_t want_nonzero_ms, struct gtavi_handoff *h)
{
    const int64_t t0 = now_ms();
    while (now_ms() - t0 < (int64_t)want_nonzero_ms)
    {
        if (proc_state(s->pid) < 0)
            return -1;
        if (hget(s, h) == 0)
        {
            uint64_t v;
            memcpy(&v, (const uint8_t *)h + off, 8);
            if (v)
                return 1;
        }
        sleep_ms(50);
    }
    return 0;
}

static int finish(int rc, struct g6_session *s, int hooked)
{
    lg("gtavi-subs-loader: done rc=%d hooked=%d pid=%d\n", rc, hooked, s ? (int)s->pid : 0);
    if (g_log_fd >= 0)
        close(g_log_fd);
    return rc;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    log_open();
    raise_rights();
    lg("gtavi-subs-loader: start (handoff %#x, %zu bytes; mailbox %#x)\n", GTAVI_HANDOFF_RVA,
       sizeof(struct gtavi_handoff), GTAVI_MAILBOX_RVA);

    struct g6_session s;
    memset(&s, 0, sizeof(s));
    struct module_image im;
    memset(&im, 0, sizeof(im));
    im.elf = _binary_gtavi_subs_module_bin_start;
    im.len = (size_t)(_binary_gtavi_subs_module_bin_end - _binary_gtavi_subs_module_bin_start);
    const uint8_t *blob0 = _binary_gtavi_threadblob_bin_start;
    s.stub_len = (uint32_t)(_binary_gtavi_threadblob_bin_end - _binary_gtavi_threadblob_bin_start);

    /* the stub's placeholder: exactly one */
    uint32_t ph_off = 0, nph = 0;
    for (uint32_t i = 0; i + 8 <= s.stub_len; i++)
    {
        uint64_t v;
        memcpy(&v, blob0 + i, 8);
        if (v == GTAVI_HANDOFF_PLACEHOLDER)
            ph_off = i, nph++;
    }
    if (nph != 1 || s.stub_len <= GTAVI_STUB_THREAD_OFF)
    {
        lg("REFUSED: the embedded stub has %u placeholders and %u bytes\n", nph, s.stub_len);
        return finish(RC_REFUSED, NULL, 0);
    }
    if (!image_parse(&im))
        return finish(RC_REFUSED, NULL, 0);

    /* 1: the game, and a resolved SetFlip GOT */
    pid_t pid = find_game();
    if (pid <= 0)
    {
        lg("waiting up to 120 s for %s to start...\n", GTAVI_TITLE_ID);
        for (int64_t t = now_ms(); pid <= 0 && now_ms() - t < 120000;)
        {
            sleep_ms(100);
            pid = find_game();
        }
        if (pid <= 0)
        {
            lg("REFUSED: %s is not running (find_game %d)\n", GTAVI_TITLE_ID, (int)pid);
            return finish(RC_REFUSED, NULL, 0);
        }
    }
    s.pid = pid;
    uint32_t eh = 0;
    if (kernel_dynlib_handle(pid, "eboot.bin", &eh) != 0)
        eh = 0;
    s.base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, eh);
    s.got = s.base + GTAVI_RVA_SETFLIP_GOT;
    s.hbase = s.base + GTAVI_HANDOFF_RVA;
    lg("game pid %d base %#llx\n", (int)pid, (unsigned long long)s.base);

    uint64_t verified = 0;
    if (!verify_identity(pid, s.base))
        return finish(RC_REFUSED, &s, 0);
    verified |= GTAVI_V_IDENTITY | GTAVI_V_BUILD;
    if (!verify_setflip(pid, s.base))
        return finish(RC_REFUSED, &s, 0);
    verified |= GTAVI_V_SETFLIP;
    {
        uint64_t cur = 0;
        const int64_t t0 = now_ms();
        int waited = 0;
        for (;;)
        {
            if (proc_state(pid) < 0)
            {
                lg("REFUSED: the game exited\n");
                return finish(RC_REFUSED, &s, 0);
            }
            if (rd(pid, s.got, &cur, 8) == 0 && cur && (cur < s.base || cur >= s.base + GTAVI_EBOOT_END_RVA))
                break;
            if (now_ms() - t0 > 180000)
            {
                lg("REFUSED: the SetFlip GOT stayed unresolved for 180 s (%#llx)\n", (unsigned long long)cur);
                return finish(RC_REFUSED, &s, 0);
            }
            if (!waited++)
                lg("waiting for the first flip (SetFlip GOT %#llx)...\n", (unsigned long long)cur);
            sleep_ms(30);
        }
        if (waited)
            sleep_ms(500); /* the first flip's call completes */
        s.orig = cur;
        lg("SetFlip GOT %#llx -> %#llx (the chain's next)\n", (unsigned long long)s.got, (unsigned long long)cur);
    }
    if (!verify_waves(pid, s.base))
        return finish(RC_REFUSED, &s, 0);
    verified |= GTAVI_V_WAVES;
    if (!verify_mixer(pid, s.base))
        return finish(RC_REFUSED, &s, 0);
    verified |= GTAVI_V_MIXER;

    /* 3: not twice; a clean handoff range */
    {
        struct gtavi_mailbox mb;
        if (rd(pid, s.base + GTAVI_MAILBOX_RVA, &mb, sizeof(mb)) == 0 && mb.magic == GTAVI_MB_MAGIC)
        {
            const uint32_t hb = mb.heartbeat_ms;
            for (int64_t t = now_ms(); now_ms() - t < 1500;)
            {
                sleep_ms(100);
                if (rd(pid, s.base + GTAVI_MAILBOX_RVA, &mb, sizeof(mb)) == 0 && mb.magic == GTAVI_MB_MAGIC &&
                    mb.heartbeat_ms != hb)
                {
                    lg("already running: the mailbox heartbeat advances (flags %#x, module %#llx); nothing written\n",
                       mb.flags, (unsigned long long)mb.module_base);
                    return finish(RC_OK, &s, 0);
                }
            }
            lg("mailbox holds a stale gtavi-subs record (heartbeat %u); the module will reclaim it\n", hb);
        }
        static uint8_t slot[GTAVI_SLOT_END_RVA - GTAVI_HANDOFF_RVA];
        if (rd(pid, s.hbase, slot, sizeof(slot)) != 0)
        {
            lg("REFUSED: handoff range unreadable\n");
            return finish(RC_REFUSED, &s, 0);
        }
        int nonzero = 0;
        for (size_t i = 0; i < sizeof(slot); i++)
            nonzero += slot[i] != 0;
        if (nonzero)
        {
            struct gtavi_handoff old;
            memcpy(&old, slot, sizeof(old));
            if (old.magic != GTAVI_HANDOFF_MAGIC || old.run != 0)
            {
                lg("REFUSED: handoff range %#x..%#x holds %d nonzero bytes (magic %#llx run %llu)\n",
                   GTAVI_HANDOFF_RVA, GTAVI_SLOT_END_RVA, nonzero, (unsigned long long)old.magic,
                   (unsigned long long)old.run);
                return finish(RC_REFUSED, &s, 0);
            }
            /* a leftover is reused only when nothing can still use it: the previous stub is gone from the padding
             * (all one padding byte), its thread was never created or has left, and its hook finished */
            int old_stub_gone = old.stub >= s.base + CL_LO && old.stub + s.stub_len <= s.base + CL_HI;
            if (old_stub_gone)
            {
                uint8_t *was = malloc(s.stub_len);
                old_stub_gone = was && rd(pid, old.stub, was, s.stub_len) == 0 && (was[0] == 0 || was[0] == 0xcc);
                for (uint32_t i = 1; old_stub_gone && i < s.stub_len; i++)
                    old_stub_gone = was[i] == was[0];
                free(was);
            }
            if (!old_stub_gone || s.orig == old.stub || (old.created && !old.exited) ||
                (old.calls && !old.alloc_done))
            {
                lg("REFUSED: a previous gtavi-subs stub may still be in use (stub %#llx present %d, created %llu "
                   "exited %llu calls %llu)\n",
                   (unsigned long long)old.stub, !old_stub_gone, (unsigned long long)old.created,
                   (unsigned long long)old.exited, (unsigned long long)old.calls);
                return finish(RC_REFUSED, &s, 0);
            }
            lg("handoff range holds a finished gtavi-subs handoff (stub %#llx, restored): overwritten\n",
               (unsigned long long)old.stub);
        }
    }
    if (!image_resolve(pid, &im))
    {
        lg("REFUSED: module imports unresolved; nothing written\n");
        return finish(RC_REFUSED, &s, 0);
    }

    /* 4: place, write, hook */
    const uint32_t va = place_stub(pid, s.base, s.stub_len, &s.pad);
    if (!va)
        return finish(RC_REFUSED, &s, 0);
    s.stub = s.base + va;
    s.blob = malloc(s.stub_len);
    if (!s.blob)
        return finish(RC_REFUSED, &s, 0);
    memcpy(s.blob, blob0, s.stub_len);
    {
        const uint64_t hb = s.hbase;
        memcpy(s.blob + ph_off, &hb, 8);
    }
    struct gtavi_handoff h;
    memset(&h, 0, sizeof(h));
    h.magic = GTAVI_HANDOFF_MAGIC;
    h.version = GTAVI_HANDOFF_VERSION;
    h.size = sizeof(h);
    h.base = s.base;
    h.got = s.got;
    h.orig_setflip = s.orig;
    h.stub = s.stub;
    h.verified = verified;
    if (exists(AUTO_MARK))
    {
        h.flags |= GTAVI_H_AUTO;
        (void)unlink(AUTO_MARK);
    }
    h.dms = (uint64_t)sceKernelGetDirectMemorySize();
    h.fn_create = lib_sym(pid, "scePthreadCreate");
    h.fn_usleep = lib_sym(pid, "sceKernelUsleep");
    h.fn_open = lib_sym(pid, "open");
    h.fn_read = lib_sym(pid, "read");
    h.fn_close = lib_sym(pid, "close");
    h.fn_alloc_direct = lib_sym(pid, "sceKernelAllocateDirectMemory");
    h.fn_map_direct = lib_sym(pid, "sceKernelMapDirectMemory");
    h.fn_avail_direct = lib_sym(pid, "sceKernelAvailableDirectMemorySize");
    lg("game functions: create %#llx usleep %#llx open %#llx read %#llx close %#llx alloc %#llx map %#llx avail %#llx\n",
       (unsigned long long)h.fn_create, (unsigned long long)h.fn_usleep, (unsigned long long)h.fn_open,
       (unsigned long long)h.fn_read, (unsigned long long)h.fn_close, (unsigned long long)h.fn_alloc_direct,
       (unsigned long long)h.fn_map_direct, (unsigned long long)h.fn_avail_direct);
    if (!h.fn_create || !h.fn_usleep || !h.fn_open || !h.fn_read || !h.fn_close || !h.fn_alloc_direct ||
        !h.fn_map_direct)
    {
        lg("REFUSED: required game functions unresolved; nothing written\n");
        return finish(RC_REFUSED, &s, 0);
    }
    h.image_size = im.total;
    h.entry_offset = im.entry_off;
    snprintf(h.image_path, sizeof(h.image_path), "%s", IMAGE_PATH);
    h.heap_bytes = GTAVI_HEAP_BYTES;
    h.gpu_try[0] = GTAVI_GPU_BYTES(GTAVI_GPU_TILES_0);
    h.gpu_try[1] = GTAVI_GPU_BYTES(GTAVI_GPU_TILES_1);
    h.gpu_try[2] = GTAVI_GPU_BYTES(GTAVI_GPU_TILES_2);
    h.gpu_type = GTAVI_GPU_TYPE;
    h.gpu_type_alt = GTAVI_GPU_TYPE_ALT;
    h.run = 1;
    h.rva_wave_pool = GTAVI_RVA_WAVE_POOL;
    h.rva_active_mask = GTAVI_RVA_ACTIVE_MASK;
    h.rva_cursors = GTAVI_RVA_CURSORS;
    h.rva_bank_pool = GTAVI_RVA_BANK_POOL;
    h.rva_mixer = GTAVI_RVA_MIXER;
    h.rva_routes = GTAVI_RVA_ROUTES;
    h.rva_swapchain = GTAVI_RVA_SWAPCHAIN;
    h.rva_display_cfg = GTAVI_RVA_DISPLAY_CFG;
    h.rva_flip_index = GTAVI_RVA_FLIP_INDEX;
    lg("requests: region %#llx, heap %#llx, GPU %llu / %llu / %llu bytes (types %llu, %llu), dms %#llx, flags %#llx\n",
       (unsigned long long)h.image_size, (unsigned long long)h.heap_bytes, (unsigned long long)h.gpu_try[0],
       (unsigned long long)h.gpu_try[1], (unsigned long long)h.gpu_try[2], (unsigned long long)h.gpu_type,
       (unsigned long long)h.gpu_type_alt, (unsigned long long)h.dms, (unsigned long long)h.flags);

    if (wr(pid, s.hbase, &h, sizeof(h), "handoff") != 0)
    {
        static const uint8_t zero[sizeof(struct gtavi_handoff)];
        (void)wr(pid, s.hbase, zero, sizeof(zero), "handoff -> 0");
        return finish(RC_REFUSED, &s, 0);
    }
    if (wr(pid, s.stub, s.blob, s.stub_len, "stub") != 0)
    {
        uint8_t *padding = calloc(1, s.stub_len);
        if (padding)
        {
            memset(padding, s.pad, s.stub_len);
            (void)wr(pid, s.stub, padding, s.stub_len, "stub -> padding");
            free(padding);
        }
        static const uint8_t zero[sizeof(struct gtavi_handoff)];
        (void)wr(pid, s.hbase, zero, sizeof(zero), "handoff -> 0");
        return finish(RC_REFUSED, &s, 0);
    }
    s.written = 1; /* teardown restores the stub and the handoff from here on */
    const int sw = swap_got(pid, s.got, s.orig, s.stub, "GOT -> stub hook");
    s.hooked = sw != 1; /* after a failed write the slot's state is unknown: teardown checks it */
    if (sw != 0)
    {
        const int r = teardown(&s, sw == 1 ? "the GOT changed before the swap" : "the GOT write failed");
        return finish(r ? RC_FAILED : RC_STUB_LEFT, &s, 0);
    }

    /* the hook's allocations */
    if (wait_field(&s, HOFF(alloc_done), 120000, &h) != 1)
    {
        const int r = teardown(&s, "the stub hook did not run within 120 s");
        return finish(r ? RC_FAILED : RC_STUB_LEFT, &s, 1);
    }
    sleep_ms(100);
    (void)hget(&s, &h);
    log_allocations(&h);
    if (!h.region_base || !h.created)
    {
        const int r = teardown(&s, !h.region_base ? "no module region" : "the stub thread was not created");
        return finish(r ? RC_FAILED : RC_STUB_LEFT, &s, 1);
    }

    /* 5: the module image through the file */
    {
        uint8_t *img = image_build(&im, h.region_base);
        if (!img)
        {
            const int r = teardown(&s, "no memory for the local image");
            return finish(r ? RC_FAILED : RC_STUB_LEFT, &s, 1);
        }
        const uint64_t sum = fnv1a(img, im.total);
        const int fd = open(IMAGE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0777);
        uint64_t off = 0;
        if (fd >= 0)
        {
            s.image_file = 1;
            while (off < im.total)
            {
                const ssize_t n = write(fd, img + off, (size_t)(im.total - off));
                if (n <= 0)
                    break;
                off += (uint64_t)n;
            }
            close(fd);
        }
        free(img);
        if (off != im.total)
        {
            const int r = teardown(&s, "the image file could not be written");
            return finish(r ? RC_FAILED : RC_STUB_LEFT, &s, 1);
        }
        lg("image %s: %llu bytes for region %#llx, FNV-1a %#llx\n", IMAGE_PATH, (unsigned long long)im.total,
           (unsigned long long)h.region_base, (unsigned long long)sum);
        (void)hset(&s, HOFF(image_ready), 1, "handoff.image_ready");
        if (wait_field(&s, HOFF(image_loaded), 30000, &h) != 1 || h.image_loaded != 1 || h.image_checksum != im.total)
        {
            lg("image load: status %llu bytes %llu (1 = read, 2 = short, 3 = open failed, 4 = no region)\n",
               (unsigned long long)h.image_loaded, (unsigned long long)h.image_checksum);
            const int r = teardown(&s, "the stub thread did not load the image");
            return finish(r ? RC_FAILED : RC_STUB_LEFT, &s, 1);
        }
        uint8_t *verify_buf = malloc(im.total);
        int match = 0;
        if (verify_buf && rd(pid, (uintptr_t)h.region_base, verify_buf, im.total) == 0)
            match = (fnv1a(verify_buf, im.total) == sum);
        free(verify_buf);
        if (!match)
        {
            const int r = teardown(&s, "loaded module checksum mismatch in game memory");
            return finish(r ? RC_FAILED : RC_STUB_LEFT, &s, 1);
        }
        lg("image loaded in the game, read-back FNV-1a verified\n");
        (void)unlink(IMAGE_PATH);
        s.image_file = 0;
    }
    {
        const int mp = kernel_mprotect(pid, (intptr_t)h.region_base, im.total, PROT_READ | PROT_WRITE | PROT_EXEC);
        lg("region %#llx..%#llx RWX -> %d\n", (unsigned long long)h.region_base,
           (unsigned long long)(h.region_base + im.total), mp);
        if (mp != 0)
        {
            const int r = teardown(&s, "the region could not be made executable");
            return finish(r ? RC_FAILED : RC_STUB_LEFT, &s, 1);
        }
    }
    if (im.init_array && im.init_arraysz)
    {
        (void)hset(&s, HOFF(init_array_addr), h.region_base + (im.init_array - im.min_vaddr), "handoff.init_array");
        (void)hset(&s, HOFF(init_array_count), im.init_arraysz / 8, "handoff.init_array_count");
    }
    (void)hset(&s, HOFF(blob_ready), 1, "handoff.blob_ready");
    const int called = wait_field(&s, HOFF(called), 60000, &h);
    lg("module_start: called %llu result %lld\n", (unsigned long long)h.called, (long long)h.call_result);
    const int ok = called == 1 && h.call_result == 0;
    const int r = teardown(&s, ok ? "module started" : "module_start failed or did not return");
    if (!r)
        return finish(RC_STUB_LEFT, &s, 1);
    return finish(ok ? RC_OK : RC_FAILED, &s, 1);
}
