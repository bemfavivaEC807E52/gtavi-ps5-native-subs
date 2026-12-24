/* gtavi_subs_auto.c - gtavi-subs-auto.elf: starts gtavi-subs at every fresh launch of GTA VI (PPSA38500).
 *
 * A resident launcher. It never writes game memory: it reads the SetFlip GOT slot (to know the game reached its first
 * flip) and the gtavi-subs mailbox (to know the module runs), and it sends /data/gtavi-subs/gtavi-subs.elf to the local
 * ELF loader on 127.0.0.1:9021, which runs gtavi_subs_loader.c. Each game process is served at most once; a process
 * that is already running when the launcher starts is skipped until the next launch.
 *
 * Files (all under /data/gtavi-subs):
 *   auto.pid        the lock: "pid start-time" of the running launcher (a newer launcher takes over from an older one)
 *   auto-stop       present: the launcher exits (a takeover creates and removes it)
 *   noauto          present: launches are observed but not served
 *   guard           created before a send, removed once the module runs or the loader refused cleanly; a game exit
 *                   with the guard still present skips the next launch once (no repeated failures at every start)
 *   .auto           created before a send; the loader consumes it and sets GTAVI_H_AUTO
 *   gtavi-subs-auto.log
 *
 * The lock, takeover, process-identity and transfer logic follow ps5-pc-mvfg ps5-mvexport/ps5-mvexport-auto.c
 * (GPL-3.0).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <sys/types.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/user.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "gtavi_handoff.h"

#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define DATA_DIR "/data/gtavi-subs"
#define LOG_PATH DATA_DIR "/gtavi-subs-auto.log"
#define LOG_PREV DATA_DIR "/gtavi-subs-auto-prev.log"
#define LOADER_LOG DATA_DIR "/gtavi-subs-loader.log"
#define AUTO_LOCK DATA_DIR "/auto.pid"
#define AUTO_STOP DATA_DIR "/auto-stop"
#define NOAUTO DATA_DIR "/noauto"
#define GUARD DATA_DIR "/guard"
#define AUTO_MARK DATA_DIR "/.auto"
#define PAYLOAD DATA_DIR "/gtavi-subs.elf"
#define LOADER_PORT 9021
#define LOG_ROTATE_BYTES (256 * 1024)

typedef struct
{
    char unused[45];
    char message[3075];
} notify_request_t;

int sceKernelGetAppInfo(pid_t pid, void *info);
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

struct process
{
    pid_t pid;
    long long start;
};

static void notify(const char *message)
{
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", message);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_line(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    klog_printf("gtavi-subs-auto: %s", line);
    const int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd < 0)
        return;
    const time_t now = time(NULL);
    struct tm local;
    char stamp[32];
    if (localtime_r(&now, &local))
    {
        const size_t n = strftime(stamp, sizeof(stamp), "%H:%M:%S ", &local);
        (void)!write(fd, stamp, n);
    }
    (void)!write(fd, line, strlen(line));
    close(fd);
}

static bool raise_rights(void)
{
    uint8_t caps[16];
    memset(caps, 0xff, sizeof(caps));
    const pid_t self = getpid();
    if (kernel_get_ucred_authid(self) != AUTHID_DEBUGGER && kernel_set_ucred_authid(self, AUTHID_DEBUGGER) != 0)
        return false;
    return kernel_set_ucred_caps(self, caps) == 0;
}

static void sleep_ms(int ms)
{
    struct timespec delay = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR)
    {
    }
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static bool remove_file(const char *path)
{
    if (unlink(path) == 0 || errno == ENOENT)
        return true;
    log_line("cannot remove %s: errno=%d\n", path, errno);
    return false;
}

static bool touch(const char *path)
{
    const int fd = open(path, O_WRONLY | O_CREAT, 0777);
    if (fd < 0)
    {
        log_line("cannot create %s: errno=%d\n", path, errno);
        return false;
    }
    close(fd);
    return true;
}

static bool title_matches(pid_t pid)
{
    unsigned char info[256];
    memset(info, 0, sizeof(info));
    if (pid <= 0 || sceKernelGetAppInfo(pid, info) != 0)
        return false;
    /* the title's offset in the app info differs across firmware versions */
    for (size_t i = 0; i + sizeof(GTAVI_TITLE_ID) - 1 <= sizeof(info); i++)
        if (!memcmp(info + i, GTAVI_TITLE_ID, sizeof(GTAVI_TITLE_ID) - 1))
            return true;
    return false;
}

/* the game's pid; 0: not running; -1: query failed or more than one candidate */
static pid_t find_game(void)
{
    static uint8_t *buf;
    static size_t capacity;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = capacity;
    if (!buf || sysctl(mib, 4, buf, &len, NULL, 0) != 0)
    {
        len = 0;
        if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len)
            return -1;
        const size_t wanted = len + len / 4;
        if (wanted > capacity)
        {
            uint8_t *larger = realloc(buf, wanted);
            if (!larger)
                return -1;
            buf = larger;
            capacity = wanted;
        }
        len = capacity;
        if (sysctl(mib, 4, buf, &len, NULL, 0) != 0)
            return -1;
    }
    pid_t found = 0;
    for (size_t off = 0; len - off >= sizeof(struct kinfo_proc);)
    {
        const struct kinfo_proc *ki = (const struct kinfo_proc *)(buf + off);
        if (ki->ki_structsize < (int)sizeof(*ki) || (size_t)ki->ki_structsize > len - off)
            return -1;
        if (ki->ki_stat != 5 /* SZOMB */ && strstr(ki->ki_comm, "eboot") && title_matches(ki->ki_pid))
            found = found ? -1 : ki->ki_pid;
        if (found < 0)
            return -1;
        off += (size_t)ki->ki_structsize;
    }
    return found;
}

static bool proc_info(pid_t pid, struct kinfo_proc *out)
{
    if (pid <= 0)
        return false;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    union
    {
        struct kinfo_proc info;
        uint8_t buf[8192];
    } entry;
    size_t len = sizeof(entry);
    if (sysctl(mib, 4, entry.buf, &len, NULL, 0) != 0 || len < sizeof(entry.info) ||
        entry.info.ki_pid != pid || entry.info.ki_stat == 5 /* SZOMB */)
        return false;
    if (out)
        *out = entry.info;
    return true;
}

static bool proc_suspended(const struct kinfo_proc *ki)
{
    return ki->ki_stat == 4 /* SSTOP */ || (ki->ki_flag & 0xE0000 /* P_STOPPED */) != 0;
}

static long long process_start(pid_t pid)
{
    struct kinfo_proc ki;
    if (!proc_info(pid, &ki))
        return -1;
    return (long long)ki.ki_start.tv_sec * 1000000 + ki.ki_start.tv_usec;
}

static struct process read_owner(int fd)
{
    char buf[64];
    memset(buf, 0, sizeof(buf));
    struct process owner = {0, -1};
    if (pread(fd, buf, sizeof(buf) - 1, 0) > 0)
    {
        long long pid, start;
        const int fields = sscanf(buf, "%lld %lld", &pid, &start);
        if (fields >= 1 && pid > 0 && pid <= INT_MAX)
        {
            owner.pid = (pid_t)pid;
            owner.start = fields == 2 ? start : process_start(owner.pid);
        }
    }
    return owner;
}

/* Across PS5 Rest Mode, ki_start shifts with boottime; verify process identity by pid + eboot comm
 * (and title_id when not suspended) instead of ki_start equality. */
static bool game_alive(pid_t pid)
{
    struct kinfo_proc ki;
    if (!proc_info(pid, &ki) || !strstr(ki.ki_comm, "eboot"))
        return false;
    if (!proc_suspended(&ki))
        return title_matches(pid);
    return true;
}

static bool game_suspended(pid_t pid)
{
    struct kinfo_proc ki;
    return proc_info(pid, &ki) && proc_suspended(&ki);
}

static bool current_lock_file(int fd)
{
    struct stat opened, named;
    return fstat(fd, &opened) == 0 && stat(AUTO_LOCK, &named) == 0 && opened.st_dev == named.st_dev &&
           opened.st_ino == named.st_ino;
}

static int take_lock(void)
{
    const int old_fd = open(AUTO_LOCK, O_RDWR);
    if (old_fd >= 0)
    {
        const bool held = flock(old_fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
        const struct process old = read_owner(old_fd);
        if (!held)
            (void)flock(old_fd, LOCK_UN);
        close(old_fd);
        if (held && old.pid != getpid() && proc_info(old.pid, NULL))
        {
            log_line("asking previous launcher pid=%d to stop\n", (int)old.pid);
            if (!touch(AUTO_STOP))
                return -1;
            const int64_t deadline = monotonic_ms() + 3000;
            while (proc_info(old.pid, NULL) && monotonic_ms() < deadline)
                sleep_ms(30);
            const bool exited = !proc_info(old.pid, NULL);
            if (!remove_file(AUTO_STOP))
                return -1;
            if (!exited)
            {
                log_line("previous launcher pid=%d still alive after 3 s; takeover cancelled\n", (int)old.pid);
                return -1;
            }
        }
    }
    if (exists(AUTO_STOP))
    {
        log_line("stop marker exists; launcher left disarmed\n");
        notify("gtavi-subs auto: disarmed (stop marker)");
        return -1;
    }
    const int fd = open(AUTO_LOCK, O_RDWR | O_CREAT, 0777);
    if (fd < 0)
    {
        log_line("cannot open PID lock: errno=%d\n", errno);
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0 || !current_lock_file(fd))
    {
        log_line("PID lock is owned by another launcher\n");
        close(fd);
        return -1;
    }
    const long long start = process_start(getpid());
    char line[64];
    const int n = snprintf(line, sizeof(line), "%d %lld\n", (int)getpid(), start);
    if (start < 0 || ftruncate(fd, 0) != 0 || write(fd, line, (size_t)n) != n)
    {
        log_line("cannot write PID lock: errno=%d\n", errno);
        (void)remove_file(AUTO_LOCK);
        close(fd);
        return -1;
    }
    return fd;
}

static bool wait_live(struct process game, int ms)
{
    if (ms)
        sleep_ms(ms);
    return !exists(AUTO_STOP) && !exists(NOAUTO) && game_alive(game.pid);
}

static bool wait_unsuspended(struct process game)
{
    bool was_suspended = false;
    while (wait_live(game, 0) && game_suspended(game.pid))
    {
        if (!was_suspended)
        {
            was_suspended = true;
            log_line("pid=%d suspended (SSTOP); waiting before kernel/loader access\n", (int)game.pid);
        }
        sleep_ms(500);
    }
    if (!wait_live(game, 0))
        return false;
    if (was_suspended)
    {
        log_line("pid=%d resumed; settling 5 s\n", (int)game.pid);
        for (int i = 0; i < 10; i++)
            if (!wait_live(game, 500) || game_suspended(game.pid))
                return wait_live(game, 0) ? wait_unsuspended(game) : false;
    }
    return true;
}

static uintptr_t game_base(pid_t pid)
{
    uint32_t h = 0;
    if (kernel_dynlib_handle(pid, "eboot.bin", &h) != 0)
        h = 0;
    return (uintptr_t)kernel_dynlib_mapbase_addr(pid, h);
}

/* the game reached its first flip: the SetFlip GOT slot holds an address outside the eboot (read only) */
static bool wait_first_flip(struct process game, uintptr_t base)
{
    const int64_t deadline = monotonic_ms() + 180000;
    while (monotonic_ms() < deadline && wait_live(game, 0))
    {
        if (game_suspended(game.pid))
        {
            if (!wait_unsuspended(game))
                return false;
            continue;
        }
        uint64_t flip = 0;
        if (mdbg_copyout(game.pid, (intptr_t)(base + GTAVI_RVA_SETFLIP_GOT), &flip, sizeof(flip)) == 0 && flip &&
            (flip < base || flip >= base + GTAVI_EBOOT_END_RVA))
        {
            log_line("SetFlip GOT resolved (%#llx); settling 5 s\n", (unsigned long long)flip);
            for (int i = 0; i < 10; i++)
                if (!wait_live(game, 500))
                    return false;
            return wait_unsuspended(game);
        }
        sleep_ms(250);
    }
    if (monotonic_ms() >= deadline)
        log_line("first flip not reached within 180 s\n");
    return false;
}

/* the module's mailbox: 1 live (OWNER_LIVE and the heartbeat advances), 0 not yet, -1 unreadable */
static int module_live(struct process game, uintptr_t base, struct gtavi_mailbox *out)
{
    if (game_suspended(game.pid))
        return -1;
    struct gtavi_mailbox a, b;
    if (mdbg_copyout(game.pid, (intptr_t)(base + GTAVI_MAILBOX_RVA), &a, sizeof(a)) != 0)
        return -1;
    if (a.magic != GTAVI_MB_MAGIC || !(a.flags & GTAVI_MB_F_OWNER_LIVE))
        return 0;
    for (int i = 0; i < 15; i++)
    {
        sleep_ms(100);
        if (game_suspended(game.pid))
            return 1;
        if (mdbg_copyout(game.pid, (intptr_t)(base + GTAVI_MAILBOX_RVA), &b, sizeof(b)) != 0)
            return -1;
        if (b.magic == GTAVI_MB_MAGIC && b.heartbeat_ms != a.heartbeat_ms)
        {
            if (out)
                *out = b;
            return 1;
        }
    }
    return 0;
}

/* nonblocking I/O keeps a takeover responsive while the local ELF loader is slow */
static int wait_socket(int fd, struct process game, int64_t deadline)
{
    while (wait_live(game, 0))
    {
        const int64_t left = deadline - monotonic_ms();
        if (left <= 0)
            return ETIMEDOUT;
        struct pollfd ready = {fd, POLLOUT, 0};
        const int rc = poll(&ready, 1, left < 100 ? (int)left : 100);
        if (rc > 0)
            return 0;
        if (rc < 0 && errno != EINTR)
            return errno;
    }
    return ECANCELED;
}

static int open_loader_socket(struct process game)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -errno;
    const struct timeval timeout = {10, 0};
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_len = sizeof(addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(LOADER_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int err = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0 || fcntl(fd, F_SETFL, O_NONBLOCK) != 0)
    {
        err = errno;
    }
    else if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        err = errno;
        if (err == EINPROGRESS || err == EINTR)
        {
            err = wait_socket(fd, game, monotonic_ms() + 500);
            if (!err)
            {
                socklen_t len = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
                    err = errno;
            }
        }
    }
    if (err)
    {
        close(fd);
        return -err;
    }
    return fd;
}

static int send_payload(int source, off_t size, struct process game, off_t *sent)
{
    int sock = -ECANCELED;
    for (int attempt = 1; attempt <= 3 && wait_live(game, 0); attempt++)
    {
        sock = open_loader_socket(game);
        if (sock >= 0)
            break;
        log_line("ELF loader connect attempt %d/3 failed: errno=%d\n", attempt, -sock);
        if (attempt < 3)
            sleep_ms(500);
    }
    if (sock < 0)
        return -sock;
    static uint8_t buf[64 * 1024];
    int err = 0;
    while (*sent < size && !err)
    {
        if (!wait_live(game, 0))
        {
            err = ECANCELED;
            break;
        }
        const off_t left = size - *sent;
        const ssize_t count = read(source, buf, left < (off_t)sizeof(buf) ? (size_t)left : sizeof(buf));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
        {
            err = count ? errno : EIO;
            break;
        }
        int64_t deadline = monotonic_ms() + 10000;
        for (ssize_t offset = 0; offset < count && !err;)
        {
            const ssize_t n = send(sock, buf + offset, (size_t)(count - offset), MSG_NOSIGNAL);
            if (n > 0)
            {
                *sent += n;
                offset += n;
                deadline = monotonic_ms() + 10000;
            }
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                err = wait_socket(sock, game, deadline);
            else
                err = n < 0 ? errno : EIO;
        }
    }
    if (!err && shutdown(sock, SHUT_WR) != 0)
        err = errno;
    if (err)
    {
        /* an incomplete transfer is aborted (RST) rather than ended with EOF, so the ELF loader never runs it */
        const struct linger abort_transfer = {1, 0};
        (void)setsockopt(sock, SOL_SOCKET, SO_LINGER, &abort_transfer, sizeof(abort_transfer));
    }
    close(sock);
    return err;
}

/* the loader's final line in its log: "gtavi-subs-loader: done rc=R hooked=H pid=P"; false while absent */
static bool loader_result(pid_t pid, int *rc, int *hooked)
{
    const int fd = open(LOADER_LOG, O_RDONLY);
    if (fd < 0)
        return false;
    static char buf[32768];
    const off_t end = lseek(fd, 0, SEEK_END);
    const off_t from = end > (off_t)sizeof(buf) - 1 ? end - (off_t)sizeof(buf) + 1 : 0;
    const ssize_t n = pread(fd, buf, sizeof(buf) - 1, from);
    close(fd);
    if (n <= 0)
        return false;
    buf[n] = 0;
    const char *tag = "gtavi-subs-loader: done ", *last = NULL;
    for (const char *p = buf; (p = strstr(p, tag)); p++)
        last = p;
    int r = 0, h = 0, p = 0;
    if (!last || sscanf(last + strlen(tag), "rc=%d hooked=%d pid=%d", &r, &h, &p) != 3 || p != (int)pid)
        return false;
    *rc = r;
    *hooked = h;
    return true;
}

/* returns true only when loader finished cleanly with rc=2 and a retry is allowed */
static bool monitor(struct process game, uintptr_t base, int attempt, int max_attempts)
{
    bool live = false, finished = false;
    const int64_t t0 = monotonic_ms();
    while (!exists(AUTO_STOP) && game_alive(game.pid))
    {
        if (!live && !game_suspended(game.pid))
        {
            struct gtavi_mailbox mb;
            if (module_live(game, base, &mb) == 1)
            {
                live = true;
                (void)remove_file(GUARD);
                log_line("pid=%d gtavi-subs running (module %#llx, flags %#x, state %u)\n", (int)game.pid,
                         (unsigned long long)mb.module_base, mb.flags, mb.state);
                notify("gtavi-subs: subtitles active");
            }
        }
        int rc = 0, hooked = 0;
        if (!live && !finished && !game_suspended(game.pid) && loader_result(game.pid, &rc, &hooked))
        {
            finished = true;
            log_line("pid=%d loader finished rc=%d hooked=%d (attempt %d/%d)\n", (int)game.pid, rc, hooked, attempt,
                     max_attempts);
            if (!hooked)
            {
                /* refused before writing to the game, or already running: nothing to guard against */
                (void)remove_file(GUARD);
                if (rc)
                    notify("gtavi-subs: not started (see gtavi-subs-loader.log)");
            }
            else if (rc == 2)
            {
                /* RC_FAILED: loader cleanly restored the stub and handoff (unlike rc=3 RC_STUB_LEFT). */
                (void)remove_file(GUARD);
                if (attempt < max_attempts)
                {
                    log_line("pid=%d cold-boot rc=2 on attempt %d/%d; retrying in 6 s\n", (int)game.pid, attempt,
                             max_attempts);
                    return true;
                }
                notify("gtavi-subs: start failed (see gtavi-subs-loader.log)");
            }
            else if (rc)
                notify("gtavi-subs: start failed (see gtavi-subs-loader.log)");
        }
        if (!live && !finished && !game_suspended(game.pid) && monotonic_ms() - t0 > 600000)
        {
            finished = true;
            log_line("pid=%d no loader result after 10 min\n", (int)game.pid);
        }
        for (int i = 0; i < 4 && !exists(AUTO_STOP) && game_alive(game.pid); i++)
            sleep_ms(500);
    }
    if (!exists(AUTO_STOP))
        log_line("pid=%d exited %s\n", (int)game.pid,
                 live ? "after gtavi-subs ran" : exists(GUARD) ? "before gtavi-subs ran (next launch skipped once)"
                                                               : "without gtavi-subs");
    return false;
}

static void run_session(struct process game)
{
    if (exists(GUARD))
    {
        if (remove_file(GUARD))
        {
            log_line("pid=%d skipped once (the last run ended before gtavi-subs started)\n", (int)game.pid);
            notify("gtavi-subs: skipped once (last run ended early)");
        }
        return;
    }
    log_line("fresh %s launch pid=%d\n", GTAVI_TITLE_ID, (int)game.pid);
    uintptr_t base = 0;
    for (int i = 0; i < 200 && !base && wait_live(game, 0); i++)
    {
        base = game_base(game.pid);
        if (!base)
            sleep_ms(50);
    }
    if (base != GTAVI_EBOOT_BASE || !wait_first_flip(game, base) || !wait_live(game, 0))
    {
        log_line("pid=%d launch sequence ended before the transfer (base %#llx)\n", (int)game.pid,
                 (unsigned long long)base);
        return;
    }
    const int max_attempts = 2;
    for (int attempt = 1; attempt <= max_attempts && wait_live(game, 0); attempt++)
    {
        if (attempt > 1)
        {
            for (int i = 0; i < 12; i++)
                if (!wait_live(game, 500))
                    return;
        }
        if (!wait_unsuspended(game))
            return;
        if (module_live(game, base, NULL) == 1)
        {
            log_line("pid=%d gtavi-subs already running; nothing sent\n", (int)game.pid);
            return;
        }
        const int payload = open(PAYLOAD, O_RDONLY);
        struct stat st;
        if (payload < 0 || fstat(payload, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 1024)
        {
            if (payload >= 0)
                close(payload);
            log_line("payload missing, unreadable or too small: %s\n", PAYLOAD);
            notify("gtavi-subs: payload missing");
            return;
        }
        if (attempt > 1)
            (void)remove_file(LOADER_LOG);
        if (!touch(GUARD) || !touch(AUTO_MARK))
        {
            (void)remove_file(GUARD);
            close(payload);
            return;
        }
        off_t sent = 0;
        const int err = send_payload(payload, st.st_size, game, &sent);
        close(payload);
        if (err)
        {
            log_line("ELF transfer failed at %lld/%lld bytes: errno=%d\n", (long long)sent, (long long)st.st_size, err);
            (void)remove_file(AUTO_MARK);
            (void)remove_file(GUARD); /* the loader never ran */
            return;
        }
        log_line("sent %lld bytes to the local ELF loader for pid=%d (attempt %d/%d)\n", (long long)sent, (int)game.pid,
                 attempt, max_attempts);
        if (!monitor(game, base, attempt, max_attempts))
            return;
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    (void)mkdir(DATA_DIR, 0777);
    {
        struct stat st;
        if (stat(LOG_PATH, &st) == 0 && st.st_size > LOG_ROTATE_BYTES && rename(LOG_PATH, LOG_PREV) != 0)
            (void)unlink(LOG_PATH);
    }
    if (!raise_rights())
    {
        log_line("could not acquire the debugger authid and capabilities\n");
        return 1;
    }
    const int lock = take_lock();
    if (lock < 0)
        return exists(AUTO_STOP) ? 0 : 1;

    pid_t last_handled_pid;
    do
    {
        last_handled_pid = find_game();
        if (last_handled_pid < 0)
            sleep_ms(30);
    } while (last_handled_pid < 0 && !exists(AUTO_STOP));
    if (last_handled_pid > 0)
        log_line("pid=%d was already running; skipped until the next fresh launch\n", (int)last_handled_pid);
    if (!exists(AUTO_STOP))
    {
        log_line("armed pid=%d for %s\n", (int)getpid(), GTAVI_TITLE_ID);
        notify("gtavi-subs auto: armed");
    }

    while (!exists(AUTO_STOP))
    {
        if (last_handled_pid > 0 && game_alive(last_handled_pid))
        {
            sleep_ms(500);
            continue;
        }
        const pid_t pid = find_game();
        if (exists(NOAUTO))
        {
            if (pid >= 0)
                last_handled_pid = pid;
            sleep_ms(500);
            continue;
        }
        if (pid == 0)
            last_handled_pid = 0;
        else if (pid > 0 && pid != last_handled_pid)
        {
            last_handled_pid = pid;
            const struct process game = {pid, process_start(pid)};
            if (game_alive(game.pid))
                run_session(game);
            if (!game_alive(game.pid))
                last_handled_pid = 0;
        }
        sleep_ms(pid > 0 && pid == last_handled_pid ? 500 : 30);
    }

    if (current_lock_file(lock) && read_owner(lock).pid == getpid())
        (void)remove_file(AUTO_LOCK);
    close(lock);
    log_line("launcher stopped\n");
    return 0;
}
