/* Resident launcher for the standalone MVExport payload.
 * Process discovery and handover follow ps5-mvfg/native/auto/ps5fg_auto.c
 * and native/one/locks.inc. Build-specific patches follow mvexport_loader.c.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "../ps5-mvfg/native/one/game_patches.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define LOG_DIR "/data/ps5-framegen-logs"
#define LOG_PATH LOG_DIR "/ps5-mvexport-auto.txt"
#define RUN_LOG LOG_DIR "/ps5-mvexport.txt"
#define RUN_PREV LOG_DIR "/ps5-mvexport-prev.txt"
#define LOADER_LOG LOG_DIR "/ps5-mvexport-loader.txt"
#define LOADER_PREV LOG_DIR "/ps5-mvexport-loader-prev.txt"
#define MARKER_OK LOG_DIR "/ps5-lsfg-ok.txt"
#define AUTO_LOCK "/data/ps5-mvexport-auto.pid"
#define AUTO_STOP "/data/ps5-mvexport-auto-stop"
#define NOAUTO "/data/ps5-mvexport-noauto"
#define GUARD "/data/ps5-mvexport-guard"
#define PAYLOAD "/data/ps5-lsfg/ps5-mvexport.elf"
#define GP_BASE_VA 0x400000u
#define GP_TAA2U_RES_RVA 0x62eadc0u
#define SCALE_1116P_BITS 0x3f044674u
#define VA_SF_GOT 0xa3eb6c0u
#define VA_EBOOT_END 0xe7c8000u
#define HEALTHY_FRAMES 120u

typedef struct {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;

typedef struct {
    char unused[45];
    char message[3075];
} notify_request_t;

int sceKernelGetAppInfo(pid_t pid, app_info_t *info);
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static void notify(const char *message) {
    notify_request_t req = {0};
    snprintf(req.message, sizeof(req.message), "%s", message);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_line(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    klog_printf("ps5-mvexport-auto: %s", line);
    const int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0) {
        const time_t now = time(NULL);
        struct tm local;
        char stamp[32];
        if (localtime_r(&now, &local)) {
            const size_t n = strftime(stamp, sizeof(stamp), "%H:%M:%S ", &local);
            (void)!write(fd, stamp, n);
        }
        (void)!write(fd, line, strlen(line));
        close(fd);
    }
}

static bool raise_rights(void) {
    uint8_t caps[16];
    memset(caps, 0xff, sizeof(caps));
    const pid_t self = getpid();
    if (kernel_get_ucred_authid(self) != AUTHID_DEBUGGER &&
        kernel_set_ucred_authid(self, AUTHID_DEBUGGER) != 0)
        return false;
    return kernel_set_ucred_caps(self, caps) == 0;
}

static void sleep_ms(int ms) {
    struct timespec delay = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR) {}
}

static int64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static bool remove_file(const char *path) {
    if (unlink(path) == 0 || errno == ENOENT)
        return true;
    log_line("cannot remove %s: errno=%d\n", path, errno);
    return false;
}

static bool rotate_log(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) == 0 && st.st_size > 0) {
        if (rename(src, dst) == 0)
            return true;
        log_line("cannot rotate %s -> %s: errno=%d; removing instead\n", src, dst, errno);
    }
    return remove_file(src);
}

static bool touch(const char *path) {
    const int fd = open(path, O_WRONLY | O_CREAT, 0777);
    if (fd < 0) {
        log_line("cannot create %s: errno=%d\n", path, errno);
        return false;
    }
    close(fd);
    return true;
}

static bool title_matches(pid_t pid) {
    app_info_t info = {0};
    if (pid <= 0 || sceKernelGetAppInfo(pid, &info) != 0)
        return false;
    /* The app-info title can occupy different offsets across firmware. */
    for (size_t i = 0; i + sizeof(TITLE_ID) - 1 <= sizeof(info); ++i)
        if (!memcmp((const char *)&info + i, TITLE_ID, sizeof(TITLE_ID) - 1))
            return true;
    return false;
}

static pid_t find_game(void) {
    static uint8_t *buf;
    static size_t capacity;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = capacity;
    if (!buf || sysctl(mib, 4, buf, &len, NULL, 0) != 0) {
        len = 0;
        if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len)
            return -1;
        const size_t wanted = len + len / 4;
        if (wanted > capacity) {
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
    for (size_t off = 0; len - off >= sizeof(struct kinfo_proc);) {
        const struct kinfo_proc *ki = (const struct kinfo_proc *)(buf + off);
        if (ki->ki_structsize < (int)sizeof(*ki) || (size_t)ki->ki_structsize > len - off)
            return -1;
        if (ki->ki_stat != 5 /* SZOMB */ && strstr(ki->ki_comm, "eboot") != NULL && title_matches(ki->ki_pid))
            found = ki->ki_pid;
        off += (size_t)ki->ki_structsize;
    }
    return found;
}

static bool proc_info(pid_t pid, struct kinfo_proc *out) {
    if (pid <= 0)
        return false;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    union {
        struct kinfo_proc info;
        uint8_t buf[8192];
    } entry;
    size_t len = sizeof(entry);
    if (sysctl(mib, 4, entry.buf, &len, NULL, 0) != 0 ||
        len < sizeof(entry.info) || entry.info.ki_pid != pid || entry.info.ki_stat == 5 /* SZOMB */)
        return false;
    if (out)
        *out = entry.info;
    return true;
}

static bool proc_suspended(const struct kinfo_proc *ki) {
    return ki->ki_stat == 4 /* SSTOP */ || (ki->ki_flag & 0xE0000 /* P_STOPPED */) != 0;
}

static long long process_start(pid_t pid) {
    struct kinfo_proc ki;
    if (!proc_info(pid, &ki))
        return -1;
    return (long long)ki.ki_start.tv_sec * 1000000 + ki.ki_start.tv_usec;
}

struct process {
    pid_t pid;
    long long start;
};

static struct process read_owner(int fd) {
    char buf[64] = {0};
    struct process owner = {0, -1};
    if (pread(fd, buf, sizeof(buf) - 1, 0) > 0) {
        long long pid, start;
        const int fields = sscanf(buf, "%lld %lld", &pid, &start);
        if (fields >= 1 && pid > 0 && pid <= INT_MAX) {
            owner.pid = (pid_t)pid;
            owner.start = fields == 2 ? start : process_start(owner.pid);
        }
    }
    return owner;
}

/* Across PS5 Rest Mode, ki_start shifts with boottime; verify liveness by pid + eboot comm
 * (and title_id while not suspended) so Rest Mode resume never re-triggers injection. */
static bool game_alive(pid_t pid) {
    struct kinfo_proc ki;
    if (!proc_info(pid, &ki) || strstr(ki.ki_comm, "eboot") == NULL)
        return false;
    if (!proc_suspended(&ki))
        return title_matches(pid);
    return true;
}

static bool game_suspended(pid_t pid) {
    struct kinfo_proc ki;
    return proc_info(pid, &ki) && proc_suspended(&ki);
}

static bool current_lock_file(int fd) {
    struct stat opened, named;
    return fstat(fd, &opened) == 0 && stat(AUTO_LOCK, &named) == 0 &&
           opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
}

static int take_lock(void) {
    const int old_fd = open(AUTO_LOCK, O_RDWR);
    if (old_fd >= 0) {
        const bool held = flock(old_fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
        const struct process old = read_owner(old_fd);
        if (!held)
            (void)flock(old_fd, LOCK_UN);
        close(old_fd);
        if (held && old.pid != getpid() && proc_info(old.pid, NULL)) {
            log_line("asking previous launcher pid=%d to stop\n", (int)old.pid);
            if (!touch(AUTO_STOP))
                return -1;
            const int64_t deadline = monotonic_ms() + 3000;
            while (proc_info(old.pid, NULL) && monotonic_ms() < deadline)
                sleep_ms(30);
            const bool exited = !proc_info(old.pid, NULL);
            if (!remove_file(AUTO_STOP))
                return -1;
            if (!exited) {
                log_line("previous launcher pid=%d still alive after 3 s; takeover cancelled\n", (int)old.pid);
                return -1;
            }
        }
    }
    if (exists(AUTO_STOP)) {
        log_line("stop marker exists; launcher left disarmed\n");
        notify("MVExport Auto: disarmed (stop marker)");
        return -1;
    }
    const int fd = open(AUTO_LOCK, O_RDWR | O_CREAT, 0777);
    if (fd < 0) {
        log_line("cannot open PID lock: errno=%d\n", errno);
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0 || !current_lock_file(fd)) {
        log_line("PID lock is owned by another launcher\n");
        close(fd);
        return -1;
    }
    const long long start = process_start(getpid());
    char line[64];
    const int n = snprintf(line, sizeof(line), "%d %lld\n", (int)getpid(), start);
    if (start < 0 || ftruncate(fd, 0) != 0 || write(fd, line, (size_t)n) != n) {
        log_line("cannot write PID lock: errno=%d\n", errno);
        (void)remove_file(AUTO_LOCK);
        close(fd);
        return -1;
    }
    return fd;
}

static bool wait_live(struct process game, int ms) {
    if (ms)
        sleep_ms(ms);
    return !exists(AUTO_STOP) && !exists(NOAUTO) && game_alive(game.pid);
}

static bool wait_unsuspended(struct process game) {
    bool was_suspended = false;
    while (wait_live(game, 0) && game_suspended(game.pid)) {
        if (!was_suspended) {
            was_suspended = true;
            log_line("pid=%d suspended (SSTOP); waiting before kernel/loader access\n", (int)game.pid);
        }
        sleep_ms(500);
    }
    if (!wait_live(game, 0))
        return false;
    if (was_suspended) {
        log_line("pid=%d resumed; settling 5 s\n", (int)game.pid);
        for (int i = 0; i < 10; ++i)
            if (!wait_live(game, 500) || game_suspended(game.pid))
                return wait_live(game, 0) ? wait_unsuspended(game) : false;
    }
    return true;
}

static uintptr_t stagger(struct process game, bool *vipatch_seen) {
    *vipatch_seen = false;
    if (!wait_unsuspended(game))
        return 0;
    for (int ms = 0; ms < 1200; ms += 30) {
        if (!wait_live(game, 0) || !wait_unsuspended(game))
            return 0;
        const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(game.pid, 0);
        uint32_t step;
        if (base && mdbg_copyout(game.pid, (intptr_t)(base + (0x0afab4a0u - GP_BASE_VA)), &step, 4) == 0 &&
            step == 0x39aec33eu) {
            *vipatch_seen = true;
            log_line("vi-patch 40 FPS marker seen at +%d ms; settling 400 ms\n", ms);
            return wait_live(game, 400) ? base : 0;
        }
        sleep_ms(30);
    }
    if (!wait_live(game, 0))
        return 0;
    log_line("vi-patch 40 FPS marker absent after 1200 ms; proceeding with exporter patches\n");
    return (uintptr_t)kernel_dynlib_mapbase_addr(game.pid, 0);
}

/* Match the loader's write and read-back paths for these small patch sites. */
static bool write_patch(pid_t pid, uintptr_t addr, const uint8_t *data, size_t len) {
    uint8_t back[18];
    if (kernel_proc_copyin(pid, data, (intptr_t)addr, len) == 0 &&
        mdbg_copyout(pid, (intptr_t)addr, back, len) == 0 && !memcmp(back, data, len))
        return true;
    return mdbg_copyin(pid, data, (intptr_t)addr, len) == 0 &&
           mdbg_copyout(pid, (intptr_t)addr, back, len) == 0 && !memcmp(back, data, len);
}

static bool apply_patches(struct process game, uintptr_t base) {
    const struct gp_patch *gpu = NULL;
    for (size_t i = 0; i < GP_COUNT; ++i)
        if (!strcmp(GP_PATCHES[i].id, "gpumem"))
            gpu = &GP_PATCHES[i];
    enum { GPU_SITES = 10, SITES = GPU_SITES + 1 };
    if (!gpu || gpu->nlines != GPU_SITES) {
        log_line("expected the 10-site gpumem table\n");
        return false;
    }
    static const uint8_t original[] = {
        0xc4, 0xe2, 0x79, 0x18, 0x05, 0x23, 0x0c, 0x99, 0x03,
        0xc5, 0xf8, 0x13, 0x87, 0x90, 0x00, 0x00, 0x00, 0xc3
    };
    static const uint8_t profile[] = {
        0xb8, (uint8_t)SCALE_1116P_BITS, (uint8_t)(SCALE_1116P_BITS >> 8),
        (uint8_t)(SCALE_1116P_BITS >> 16), (uint8_t)(SCALE_1116P_BITS >> 24),
        0x89, 0x87, 0x90, 0x00, 0x00, 0x00, 0x89, 0x87, 0x94, 0x00, 0x00, 0x00, 0xc3
    };
    const struct gp_line scale = {GP_BASE_VA + GP_TAA2U_RES_RVA, sizeof(profile), original, profile};
    const struct gp_line *sites[SITES];
    uint8_t before[SITES][sizeof(profile)];
    bool needs_write[SITES];
    for (size_t i = 0; i < SITES; ++i) {
        const struct gp_line *site = i < GPU_SITES ? &gpu->lines[i] : &scale;
        sites[i] = site;
        const uintptr_t addr = base + site->addr - GP_BASE_VA;
        if (site->len > sizeof(before[i]) ||
            mdbg_copyout(game.pid, (intptr_t)addr, before[i], site->len) != 0) {
            log_line("patch site unreadable: RVA=%#x\n", site->addr - GP_BASE_VA);
            return false;
        }
        needs_write[i] = memcmp(before[i], site->patch, site->len) != 0;
        const bool other_scale = site == &scale && before[i][0] == 0xb8 &&
                                 !memcmp(before[i] + 5, profile + 5, sizeof(profile) - 5);
        if (needs_write[i] && !other_scale && memcmp(before[i], site->orig, site->len) != 0) {
            log_line("patch site bytes do not match PPSA38500 01.002.001: RVA=%#x\n", site->addr - GP_BASE_VA);
            return false;
        }
    }
    if (!wait_live(game, 0))
        return false;
    unsigned gpu_applied = 0;
    for (size_t i = 0; i < SITES; ++i) {
        const struct gp_line *site = sites[i];
        if (!needs_write[i])
            continue;
        if (!write_patch(game.pid, base + site->addr - GP_BASE_VA, site->patch, site->len)) {
            log_line("patch write/read-back failed: RVA=%#x; restoring changed sites\n", site->addr - GP_BASE_VA);
            for (size_t j = i + 1; j > 0 && game_alive(game.pid); --j) {
                const size_t k = j - 1;
                const struct gp_line *undo = sites[k];
                if (needs_write[k] && !write_patch(game.pid, base + undo->addr - GP_BASE_VA, before[k], undo->len))
                    log_line("patch restore failed: RVA=%#x\n", undo->addr - GP_BASE_VA);
            }
            return false;
        }
        gpu_applied += i < GPU_SITES;
    }
    log_line("gpumem -1 GiB: %u applied, %u already present; 1984x1116: %s\n",
             gpu_applied, GPU_SITES - gpu_applied, needs_write[GPU_SITES] ? "applied" : "already present");
    return true;
}

static bool wait_ready(struct process game, uintptr_t base) {
    log_line("waiting up to 180 s for active upscaler and resolved SetFlip GOT\n");
    const int64_t deadline = monotonic_ms() + 180000;
    while (monotonic_ms() < deadline && wait_live(game, 0)) {
        if (game_suspended(game.pid)) {
            if (!wait_unsuspended(game))
                return false;
            continue;
        }
        uint64_t up, flip;
        if (mdbg_copyout(game.pid, (intptr_t)(base + 0xb3d2138u), &up, sizeof(up)) == 0 &&
            (up == base + 0xb3d2db0u || up == base + 0xb3d2b70u) &&
            mdbg_copyout(game.pid, (intptr_t)(base + VA_SF_GOT), &flip, sizeof(flip)) == 0 &&
            flip && (flip < base || flip >= base + VA_EBOOT_END)) {
            log_line("upscaler=%#llx SetFlip=%#llx; settling 8 s\n",
                     (unsigned long long)up, (unsigned long long)flip);
            for (int i = 0; i < 16; ++i)
                if (!wait_live(game, 500))
                    return false;
            return wait_unsuspended(game);
        }
        sleep_ms(500);
    }
    if (monotonic_ms() >= deadline)
        log_line("upscaler/SetFlip readiness timed out\n");
    return false;
}

/* Nonblocking I/O keeps takeover responsive while the local loader is slow. */
static int wait_socket(int fd, struct process game, int64_t deadline) {
    while (wait_live(game, 0)) {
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

static int open_loader_socket(struct process game) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -errno;
    const struct timeval timeout = {10, 0};
    const struct sockaddr_in addr = {
        .sin_len = sizeof(addr), .sin_family = AF_INET,
        .sin_port = htons(9021), .sin_addr = {htonl(INADDR_LOOPBACK)}
    };
    int err = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
        err = errno;
    } else if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0) {
        err = errno;
        if (err == EINPROGRESS || err == EINTR) {
            err = wait_socket(fd, game, monotonic_ms() + 500);
            if (!err) {
                socklen_t len = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
                    err = errno;
            }
        }
    }
    if (err) {
        close(fd);
        return -err;
    }
    return fd;
}

static int send_payload(int source, off_t size, struct process game, off_t *sent) {
    int sock = -ECANCELED;
    for (int attempt = 1; attempt <= 3 && wait_live(game, 0); ++attempt) {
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
    while (*sent < size && !err) {
        if (!wait_live(game, 0)) {
            err = ECANCELED;
            break;
        }
        const off_t left = size - *sent;
        const ssize_t count = read(source, buf, left < (off_t)sizeof(buf) ? (size_t)left : sizeof(buf));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            err = count ? errno : EIO;
            break;
        }
        int64_t deadline = monotonic_ms() + 10000;
        for (ssize_t offset = 0; offset < count && !err;) {
            const ssize_t n = send(sock, buf + offset, (size_t)(count - offset), MSG_NOSIGNAL);
            if (n > 0) {
                *sent += n;
                offset += n;
                deadline = monotonic_ms() + 10000;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                err = wait_socket(sock, game, deadline);
            } else {
                err = n < 0 ? errno : EIO;
            }
        }
    }
    if (!err && !wait_live(game, 0))
        err = ECANCELED;
    if (!err && shutdown(sock, SHUT_WR) != 0)
        err = errno;
    if (err) {
        /* An incomplete ELF transfer is cancelled instead of signaled as EOF. */
        const struct linger abort_transfer = {1, 0};
        (void)setsockopt(sock, SOL_SOCKET, SO_LINGER, &abort_transfer, sizeof(abort_transfer));
    }
    close(sock);
    return err;
}

static unsigned long long healthy_done(const char *line) {
    for (const char *token = line; (token = strstr(token, "done=")); token += 5) {
        if (token != line && !isspace((unsigned char)token[-1]) && token[-1] != '(')
            continue;
        if (!isdigit((unsigned char)token[5]))
            continue;
        char *end;
        errno = 0;
        const unsigned long long n = strtoull(token + 5, &end, 10);
        if (!errno && n >= HEALTHY_FRAMES && (!*end || isspace((unsigned char)*end) || *end == ')'))
            return n;
    }
    return 0;
}

static unsigned long long run_progress(void) {
    FILE *log = fopen(RUN_LOG, "r");
    if (!log)
        return 0;
    char line[2048];
    unsigned long long done = 0;
    while (fgets(line, sizeof(line), log) && !done)
        if (strchr(line, '\n'))
            done = healthy_done(line);
    fclose(log);
    return done;
}

static bool loader_prehook_refused(int *rc_out) {
    if (exists(MARKER_OK))
        return false;
    const int fd = open(LOADER_LOG, O_RDONLY);
    if (fd < 0)
        return false;
    static char buf[16384];
    size_t total = 0;
    while (total + 1 < sizeof(buf)) {
        const ssize_t n = read(fd, buf + total, sizeof(buf) - 1 - total);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    const char *tag = "ps5-mvexport-loader: m3b3c returned ";
    const char *pos = strstr(buf, tag);
    if (!pos)
        return false;
    char *end = NULL;
    const long rc = strtol(pos + strlen(tag), &end, 10);
    if (end == pos + strlen(tag) || rc == 0)
        return false;
    if (strstr(buf, "GOT -> one-shot hook") != NULL)
        return false;
    if (rc_out)
        *rc_out = (int)rc;
    return true;
}

static void monitor(struct process game, bool vipatch_seen) {
    bool healthy = false;
    bool refused = false;
    while (!exists(AUTO_STOP) && game_alive(game.pid)) {
        if (!healthy && !refused && !game_suspended(game.pid)) {
            const unsigned long long done = run_progress();
            if (done && remove_file(GUARD)) {
                healthy = true;
                log_line("pid=%d exporter healthy (done=%llu)\n", (int)game.pid, done);
                notify(vipatch_seen ? "MVExport 40 FPS active" : "MVExport active (30 FPS: VI-Patch not detected)");
            } else {
                int rc = 0;
                if (loader_prehook_refused(&rc)) {
                    /* Confirm the game remains alive for 2 s after clean pre-hook loader refusal. */
                    bool still_alive = true;
                    for (int i = 0; i < 4; ++i) {
                        if (!wait_live(game, 500)) {
                            still_alive = false;
                            break;
                        }
                    }
                    if (still_alive && !exists(MARKER_OK)) {
                        (void)remove_file(GUARD);
                        refused = true;
                        log_line("pid=%d loader refused cleanly before hooking (rc=%d); guard cleared\n",
                                 (int)game.pid, rc);
                        notify("MVExport aborted before hook (check loader log)");
                    }
                }
            }
        }
        for (int i = 0; i < 4 && !exists(AUTO_STOP) && game_alive(game.pid); ++i)
            sleep_ms(500);
    }
    if (!exists(AUTO_STOP)) {
        if (refused)
            log_line("pid=%d exited after pre-hook loader refusal\n", (int)game.pid);
        else
            log_line("pid=%d exited %s exporter health threshold\n", (int)game.pid, healthy ? "after" : "before");
    }
}

static void run_session(struct process game) {
    if (exists(GUARD)) {
        if (remove_file(GUARD)) {
            log_line("pid=%d skipped once (last run exited early)\n", (int)game.pid);
            notify("MVExport skipped once (last run exited early)");
        }
        return;
    }
    const int payload = open(PAYLOAD, O_RDONLY);
    struct stat st;
    if (payload < 0 || fstat(payload, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 1024) {
        if (payload >= 0)
            close(payload);
        log_line("payload missing, unreadable, or too small: %s\n", PAYLOAD);
        notify("MVExport payload missing");
        return;
    }

    log_line("fresh %s launch pid=%d\n", TITLE_ID, (int)game.pid);
    bool vipatch_seen = false;
    const uintptr_t base = stagger(game, &vipatch_seen);
    if (!base || !apply_patches(game, base) || !wait_ready(game, base) || !wait_live(game, 0)) {
        close(payload);
        log_line("pid=%d launch sequence ended before payload transfer\n", (int)game.pid);
        return;
    }
    if (!rotate_log(RUN_LOG, RUN_PREV) || !rotate_log(LOADER_LOG, LOADER_PREV) ||
        !remove_file(MARKER_OK) || !touch(GUARD)) {
        close(payload);
        return;
    }
    off_t sent = 0;
    const int err = send_payload(payload, st.st_size, game, &sent);
    close(payload);
    if (err) {
        log_line("ELF transfer failed at %lld/%lld bytes: errno=%d\n",
                 (long long)sent, (long long)st.st_size, err);
        if (!sent)
            (void)remove_file(GUARD);
        return;
    }
    log_line("sent %lld bytes to local ELF loader for pid=%d\n", (long long)sent, (int)game.pid);
    monitor(game, vipatch_seen);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
#ifdef SYS_thr_set_name
    (void)syscall(SYS_thr_set_name, -1, "ps5-mvexport-auto");
#endif
    (void)mkdir(LOG_DIR, 0777);
    if (!raise_rights()) {
        log_line("could not acquire debugger authid and caps\n");
        return 1;
    }
    const int lock = take_lock();
    if (lock < 0)
        return exists(AUTO_STOP) ? 0 : 1;

    pid_t last_handled_pid;
    do {
        last_handled_pid = find_game();
        if (last_handled_pid < 0)
            sleep_ms(30);
    } while (last_handled_pid < 0 && !exists(AUTO_STOP));
    if (last_handled_pid > 0)
        log_line("pid=%d was already running; skipping until the next fresh launch\n", (int)last_handled_pid);
    if (!exists(AUTO_STOP)) {
        log_line("armed pid=%d for %s\n", (int)getpid(), TITLE_ID);
        notify("MVExport Auto: armed");
    }

    while (!exists(AUTO_STOP)) {
        if (last_handled_pid > 0 && game_alive(last_handled_pid)) {
            sleep_ms(500);
            continue;
        }
        const pid_t pid = find_game();
        if (exists(NOAUTO)) {
            if (pid >= 0)
                last_handled_pid = pid;
            sleep_ms(500);
            continue;
        }
        if (pid == 0) {
            last_handled_pid = 0;
        } else if (pid > 0 && pid != last_handled_pid) {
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
