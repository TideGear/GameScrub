/*
 * bh_sd_write_fix — make GameHub's Steam downloader fast and reliable when the
 * install root is an exFAT/FAT microSD card.
 *
 * The problem
 * -----------
 * GameHub's native Steam client (libsteamkit_core.so, Rust) creates each
 * depot file (open O_CREAT|O_EXCL), sizes it with File::set_len ->
 * ftruncate64(fd, final_size), then writes its 1 MiB chunks in effectively
 * random order from a single writer thread, fsyncs it and closes it.
 * exFAT and FAT have no sparse files: on the Linux 5.15 exFAT driver both an
 * extending truncate and a write past EOF write real zeros up to the new end
 * before returning. Traced on a Retroid Pocket 6 (Android 13, kernel 5.15,
 * exFAT card through the /storage FUSE mount), EVERSPACE 2 (32.7 GB):
 *
 *   writer thread inside write()  80% of the run, inside fsync() 15%
 *   writes that zero-filled gaps  1335 s, 26.7 GB of zeros
 *   longest single write()        262 s (an 8.4 GB gap)
 *
 * So every byte reaches the card about twice, and while a large gap is being
 * filled the downloader makes no byte progress at all. GameHub's Java stall
 * watchdog (5 min without progress) then cancels the download: the "download
 * stops after a few hundred MB" symptom on large games.
 *
 * The fix, inside libsteamkit_core.so only (its own GOT slots)
 * ------------------------------------------------------------
 * 1. Staging (main path). When a new, empty depot file on removable storage
 *    is grown to >= 32 MiB, a sparse staging file of that size is created on
 *    internal storage (/data/data/<pkg>/no_backup/bhsd_staging) and dup3()'d
 *    over the downloader's fd. All of its random writes, reads and fstat()s
 *    then hit internal flash, where they are cheap. When the downloader
 *    fsync()s the file (it does so once, when the file is complete) the
 *    staging file is copied to the card in one sequential pass, the card file
 *    is dup3()'d back over the fd, and the staging file is deleted. Each byte
 *    reaches the card once, in order, at the card's full sequential speed.
 *    A file closed before it is complete (pause, app exit) keeps its staging
 *    file, with a ".path" note naming the card path; when the downloader
 *    reopens that card path to resume, the staging file is attached again.
 *    Path stat()s of such a file report the staged size. Unlinking the card
 *    path drops its staging file. Staging is skipped (falls back to 2.) when
 *    internal storage would keep less than 6 GiB free.
 * 2. Deferred growth (fallback). ftruncate64 growing a removable-storage
 *    file is remembered and applied at close() if the file is still short,
 *    so the up-front zero-fill is skipped.
 * 3. Write tracking. Writes and staging copies to the card are timed so
 *    GameHub's stall watchdog can be held while the card is busy
 *    (BhSdWriteFix.holdStallWatchdog).
 *
 * Internal storage (ext4/f2fs, /storage/emulated) is never touched. Every
 * failure path leaves the file on its normal path with stock behaviour.
 */
#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define TAG "BhSdWriteFix"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

#define TARGET_LIB "/libsteamkit_core.so"
#define TARGET_NAME "libsteamkit_core.so"

#define EXFAT_SUPER_MAGIC 0x2011BAB0
#define MSDOS_SUPER_MAGIC_ 0x4d44

#define STAGE_MIN_BYTES (32LL << 20)
#define STAGE_RESERVE_BYTES (6LL << 30)
#define COPY_CHUNK (4 << 20)

typedef int (*ftruncate64_fn)(int, off64_t);
typedef int (*close_fn)(int);
typedef ssize_t (*write_fn)(int, const void *, size_t);
typedef ssize_t (*writev_fn)(int, const struct iovec *, int);
typedef int (*open_fn)(const char *, int, ...);
typedef int (*openat_fn)(int, const char *, int, ...);
typedef int (*fsync_fn)(int);
typedef int (*unlink_fn)(const char *);
typedef int (*unlinkat_fn)(int, const char *, int);
typedef int (*stat_fn)(const char *, struct stat *);
typedef int (*fstatat_fn)(int, const char *, struct stat *, int);

static ftruncate64_fn real_ftruncate64;
static close_fn real_close;
static write_fn real_write;
static writev_fn real_writev;
static open_fn real_open;
static openat_fn real_openat;
static fsync_fn real_fsync;
static unlink_fn real_unlink;
static unlinkat_fn real_unlinkat;
static stat_fn real_stat;
static stat_fn real_lstat;
static fstatat_fn real_fstatat;

#define MAX_FD 65536

/* ---- removable-storage detection ---------------------------------------- */

static int is_sd_path(const char *p) {
    if (!p) return 0;
    if (strncmp(p, "/mnt/media_rw/", 14) == 0) return 1;
    if (strncmp(p, "/storage/", 9) != 0) return 0;
    if (strncmp(p, "/storage/emulated/", 18) == 0) return 0;
    if (strncmp(p, "/storage/self/", 14) == 0) return 0;
    return 1; /* /storage/<UUID>/...: a portable SD card or USB volume */
}

static int fd_path(int fd, char *out, size_t cap) {
    char link[32];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, out, cap - 1);
    if (n <= 0) return 0;
    out[n] = '\0';
    return 1;
}

static int is_removable_fd(int fd) {
    struct statfs sfs;
    if (fstatfs(fd, &sfs) == 0 &&
        (sfs.f_type == EXFAT_SUPER_MAGIC || sfs.f_type == MSDOS_SUPER_MAGIC_))
        return 1;
    char path[1024];
    return fd_path(fd, path, sizeof(path)) && is_sd_path(path);
}

/* ---- SD write activity, for GameHub's stall watchdog ------------------- */

static uint8_t g_fd_kind[MAX_FD]; /* 0 unknown, 1 SD regular file, 2 other */
static atomic_int g_writes_inflight;
static _Atomic int64_t g_busy_since_ns;   /* when inflight went 0 -> 1 */
static _Atomic int64_t g_last_write_end_ns;

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void reset_fd_kind(int fd) {
    if (fd >= 0 && fd < MAX_FD) __atomic_store_n(&g_fd_kind[fd], 0, __ATOMIC_RELAXED);
}

static int fd_is_sd_file(int fd) {
    if (fd < 0 || fd >= MAX_FD) return 0;
    uint8_t k = __atomic_load_n(&g_fd_kind[fd], __ATOMIC_RELAXED);
    if (k == 0) {
        struct stat st;
        k = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && is_removable_fd(fd)) ? 1 : 2;
        __atomic_store_n(&g_fd_kind[fd], k, __ATOMIC_RELAXED);
    }
    return k == 1;
}

static void sd_write_begin(void) {
    if (atomic_fetch_add(&g_writes_inflight, 1) == 0) atomic_store(&g_busy_since_ns, now_ns());
}

static void sd_write_end(void) {
    atomic_store(&g_last_write_end_ns, now_ns());
    atomic_fetch_sub(&g_writes_inflight, 1);
}

static ssize_t hook_write(int fd, const void *buf, size_t n) {
    if (!fd_is_sd_file(fd)) return real_write(fd, buf, n);
    sd_write_begin();
    ssize_t r = real_write(fd, buf, n);
    int e = errno;
    sd_write_end();
    errno = e;
    return r;
}

static ssize_t hook_writev(int fd, const struct iovec *iov, int cnt) {
    if (!fd_is_sd_file(fd)) return real_writev(fd, iov, cnt);
    sd_write_begin();
    ssize_t r = real_writev(fd, iov, cnt);
    int e = errno;
    sd_write_end();
    errno = e;
    return r;
}

/* ---- staging on internal storage --------------------------------------- */

enum { ST_CANDIDATE = 0, ST_STAGED = 1, ST_READONLY = 2 };

struct stage {
    int mode;
    dev_t dev; /* candidate: the card file; staged/readonly: the staging file */
    ino_t ino;
    int64_t target;
    char sd[1024];
    char part[600];
    char note[600];
};

static struct stage *_Atomic g_st[MAX_FD];
static char g_stage_dir[512];
static int g_stage_enabled;
static _Atomic int64_t g_staged_active_bytes;
static atomic_uint g_staged_files, g_committed_files, g_reattached, g_stage_logs, g_space_logged;
static _Atomic unsigned long long g_committed_bytes;

static void free_stage(int fd) {
    if (fd < 0 || fd >= MAX_FD) return;
    struct stage *s = atomic_exchange(&g_st[fd], NULL);
    if (!s) return;
    if (s->mode == ST_STAGED) atomic_fetch_sub(&g_staged_active_bytes, s->target);
    free(s);
}

static struct stage *get_stage(int fd) {
    if (fd < 0 || fd >= MAX_FD) return NULL;
    return atomic_load(&g_st[fd]);
}

static void staging_names(const char *sd, char *part, size_t pcap, char *note, size_t ncap) {
    uint64_t h = 1469598103934665603ULL; /* FNV-1a 64 */
    for (const unsigned char *c = (const unsigned char *)sd; *c; c++) {
        h ^= *c;
        h *= 1099511628211ULL;
    }
    snprintf(part, pcap, "%s/%016llx.part", g_stage_dir, (unsigned long long)h);
    snprintf(note, ncap, "%s/%016llx.path", g_stage_dir, (unsigned long long)h);
}

/* 1 if the note exists and names exactly this card path. */
static int note_matches(const char *note, const char *sd) {
    int fd = real_open(note, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[1100];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    real_close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return strcmp(buf, sd) == 0;
}

static int write_note(const char *note, const char *sd) {
    char tmp[640];
    snprintf(tmp, sizeof(tmp), "%s.tmp", note);
    int fd = real_open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    size_t len = strlen(sd);
    int ok = real_write(fd, sd, len) == (ssize_t)len;
    real_close(fd);
    if (!ok || rename(tmp, note) != 0) {
        real_unlink(tmp);
        return 0;
    }
    return 1;
}

static void drop_staging_files(const char *part, const char *note) {
    real_unlink(part);
    real_unlink(note);
}

/* Replace `fd` with `newfd` (same file position, same close-on-exec flag),
 * then close newfd. */
static int swap_fd(int fd, int newfd, off64_t pos) {
    int fdflags = fcntl(fd, F_GETFD);
    if (dup3(newfd, fd, (fdflags >= 0 && (fdflags & FD_CLOEXEC)) ? O_CLOEXEC : 0) < 0) return -1;
    real_close(newfd);
    lseek64(fd, pos, SEEK_SET);
    reset_fd_kind(fd);
    return 0;
}

static void after_open(int fd, int flags) {
    if (fd < 0 || fd >= MAX_FD) return;
    free_stage(fd);
    reset_fd_kind(fd);
    if (!g_stage_enabled) return;

    char sd[1024];
    if (!fd_path(fd, sd, sizeof(sd)) || !is_sd_path(sd)) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return;

    struct stage *s = calloc(1, sizeof(*s));
    if (!s) return;
    snprintf(s->sd, sizeof(s->sd), "%s", sd);
    staging_names(sd, s->part, sizeof(s->part), s->note, sizeof(s->note));
    int acc = flags & O_ACCMODE;

    if (note_matches(s->note, sd)) {
        int fresh = (flags & O_TRUNC) || ((flags & O_CREAT) && (flags & O_EXCL)) || st.st_size > 0;
        if (fresh) {
            /* The downloader recreated the file, or the card copy is real:
             * the staged data is stale. */
            drop_staging_files(s->part, s->note);
        } else {
            int sfd = real_open(s->part, (acc == O_RDONLY ? O_RDONLY : O_RDWR) | O_CLOEXEC);
            struct stat sst;
            if (sfd >= 0 && fstat(sfd, &sst) == 0 && swap_fd(fd, sfd, 0) == 0) {
                s->mode = acc == O_RDONLY ? ST_READONLY : ST_STAGED;
                s->dev = sst.st_dev;
                s->ino = sst.st_ino;
                s->target = sst.st_size;
                if (s->mode == ST_STAGED) atomic_fetch_add(&g_staged_active_bytes, s->target);
                atomic_fetch_add(&g_reattached, 1);
                LOGI("staging re-attached (%s) %lld bytes: %s",
                     acc == O_RDONLY ? "read" : "write", (long long)sst.st_size, sd);
                atomic_store(&g_st[fd], s);
                return;
            }
            if (sfd >= 0) real_close(sfd);
        }
    }
    if (acc == O_RDONLY) {
        free(s);
        return;
    }
    s->mode = ST_CANDIDATE;
    s->dev = st.st_dev;
    s->ino = st.st_ino;
    atomic_store(&g_st[fd], s);
}

static int hook_open(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = va_arg(ap, int);
    va_end(ap);
    int fd = real_open(path, flags, mode);
    if (fd >= 0) {
        int e = errno;
        after_open(fd, flags);
        errno = e;
    }
    return fd;
}

static int hook_openat(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = va_arg(ap, int);
    va_end(ap);
    int fd = real_openat(dirfd, path, flags, mode);
    if (fd >= 0) {
        int e = errno;
        after_open(fd, flags);
        errno = e;
    }
    return fd;
}

/* Candidate -> staged. Returns 1 if the fd now points at a staging file of
 * length len. */
static int try_stage(int fd, struct stage *s, int64_t len) {
    struct statvfs vs;
    if (statvfs(g_stage_dir, &vs) != 0) return 0;
    int64_t avail = (int64_t)vs.f_bavail * (int64_t)vs.f_frsize;
    int64_t need = len + STAGE_RESERVE_BYTES + atomic_load(&g_staged_active_bytes);
    if (avail < need) {
        if (atomic_fetch_add(&g_space_logged, 1) < 4)
            LOGW("not staging %lld bytes: internal free %lld < %lld needed", (long long)len,
                 (long long)avail, (long long)need);
        return 0;
    }
    if (!write_note(s->note, s->sd)) return 0;
    int sfd = real_open(s->part, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (sfd < 0) {
        real_unlink(s->note);
        return 0;
    }
    struct stat sst;
    off64_t pos = lseek64(fd, 0, SEEK_CUR);
    if (real_ftruncate64(sfd, len) != 0 || fstat(sfd, &sst) != 0 ||
        swap_fd(fd, sfd, pos < 0 ? 0 : pos) != 0) {
        real_close(sfd);
        drop_staging_files(s->part, s->note);
        return 0;
    }
    s->mode = ST_STAGED;
    s->dev = sst.st_dev;
    s->ino = sst.st_ino;
    s->target = len;
    atomic_fetch_add(&g_staged_active_bytes, len);
    atomic_fetch_add(&g_staged_files, 1);
    if (atomic_fetch_add(&g_stage_logs, 1) < 6)
        LOGI("staging %lld bytes on internal storage: %s", (long long)len, s->sd);
    return 1;
}

/* Copy the staged file to its card path in one sequential pass and point
 * the fd back at the card file. On failure the fd stays on the staging file
 * and -1 is returned with errno set. */
static int commit_stage(int fd, struct stage *s) {
    if (access(s->note, F_OK) != 0) {
        /* The card path was deleted while the file was open: nothing to
         * publish. */
        free_stage(fd);
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    int64_t size = st.st_size;
    off64_t pos = lseek64(fd, 0, SEEK_CUR);
    int64_t t0 = now_ns();

    int dfd = real_open(s->sd, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0660);
    if (dfd < 0) {
        LOGW("commit open failed errno=%d: %s", errno, s->sd);
        return -1;
    }
    char *buf = malloc(COPY_CHUNK);
    if (!buf) {
        real_close(dfd);
        errno = ENOMEM;
        return -1;
    }
    int err = 0;
    int64_t off = 0;
    while (off < size) {
        size_t want = (size - off) < COPY_CHUNK ? (size_t)(size - off) : COPY_CHUNK;
        ssize_t n = pread64(fd, buf, want, off);
        if (n <= 0) {
            err = n < 0 ? errno : EIO;
            break;
        }
        ssize_t done = 0;
        while (done < n) {
            sd_write_begin();
            ssize_t w = real_write(dfd, buf + done, (size_t)(n - done));
            int e = errno;
            sd_write_end();
            if (w < 0 && e == EINTR) continue;
            if (w <= 0) {
                err = w < 0 ? e : EIO;
                break;
            }
            done += w;
        }
        if (err) break;
        off += n;
    }
    free(buf);
    if (!err) {
        sd_write_begin();
        if (real_fsync(dfd) != 0) err = errno;
        sd_write_end();
    }
    if (!err) {
        struct stat dst;
        if (fstat(dfd, &dst) != 0 || dst.st_size != size) err = EIO;
    }
    if (err || swap_fd(fd, dfd, pos < 0 ? 0 : pos) != 0) {
        if (!err) err = errno;
        real_close(dfd);
        LOGW("commit failed errno=%d after %lld/%lld bytes: %s", err, (long long)off,
             (long long)size, s->sd);
        errno = err;
        return -1;
    }
    drop_staging_files(s->part, s->note);
    double secs = (double)(now_ns() - t0) / 1e9;
    atomic_fetch_add(&g_committed_files, 1);
    atomic_fetch_add(&g_committed_bytes, (unsigned long long)size);
    if (size >= (256LL << 20))
        LOGI("copied %lld MB to card in %.1f s (%.1f MB/s): %s", (long long)(size / 1000000),
             secs, secs > 0 ? (double)size / 1e6 / secs : 0.0, s->sd);
    free_stage(fd);
    return 0;
}

static int hook_fsync(int fd) {
    struct stage *s = get_stage(fd);
    if (s && s->mode == ST_STAGED) return commit_stage(fd, s);
    return real_fsync(fd);
}

/* ---- deferred growth (fallback when not staged) ------------------------ */

struct pending {
    _Atomic int64_t target;
    dev_t dev;
    ino_t ino;
};
static struct pending g_pending[MAX_FD];
static atomic_int g_defer_enabled;
static atomic_uint g_deferred, g_finalized, g_logged;
static atomic_ullong g_bytes_avoided;

static int hook_ftruncate64(int fd, off64_t len) {
    struct stage *s = get_stage(fd);
    if (s && s->mode == ST_STAGED) {
        int r = real_ftruncate64(fd, len);
        if (r == 0 && len != s->target) {
            atomic_fetch_add(&g_staged_active_bytes, (int64_t)len - s->target);
            s->target = len;
        }
        return r;
    }

    struct stat st;
    if (fd < 0 || fd >= MAX_FD || len <= 0 || fstat(fd, &st) != 0 ||
        !S_ISREG(st.st_mode)) {
        return real_ftruncate64(fd, len);
    }
    if (s && s->mode == ST_CANDIDATE && st.st_size == 0 && len >= STAGE_MIN_BYTES &&
        st.st_dev == s->dev && st.st_ino == s->ino && try_stage(fd, s, len)) {
        return 0;
    }
    struct pending *p = &g_pending[fd];
    if (len <= st.st_size || !atomic_load(&g_defer_enabled) || !is_removable_fd(fd)) {
        /* An explicit shrink/no-op replaces any earlier deferred growth. */
        atomic_store(&p->target, 0);
        return real_ftruncate64(fd, len);
    }
    p->dev = st.st_dev;
    p->ino = st.st_ino;
    atomic_store_explicit(&p->target, (int64_t)len, memory_order_release);
    atomic_fetch_add(&g_deferred, 1);
    atomic_fetch_add(&g_bytes_avoided, (unsigned long long)(len - st.st_size));
    if (atomic_fetch_add(&g_logged, 1) < 4) {
        LOGI("deferred SD preallocation fd=%d %lld -> %lld bytes", fd,
             (long long)st.st_size, (long long)len);
    }
    return 0;
}

static void finalize_fd(int fd) {
    struct pending *p = &g_pending[fd];
    int64_t target = atomic_exchange_explicit(&p->target, 0, memory_order_acquire);
    if (target <= 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_dev != p->dev || st.st_ino != p->ino) return;
    if (st.st_size < target) {
        int saved = errno;
        if (real_ftruncate64(fd, target) != 0) {
            LOGW("final size fd=%d -> %lld failed errno=%d", fd, (long long)target, errno);
        }
        errno = saved;
        atomic_fetch_add(&g_finalized, 1);
    }
}

static int hook_close(int fd) {
    if (fd < 0 || fd >= MAX_FD) return real_close(fd);
    reset_fd_kind(fd);
    struct stage *s = get_stage(fd);
    if (s) {
        if (s->mode == ST_STAGED) {
            struct stat st;
            /* Closed without fsync. Publish it only if every block was
             * written (no holes); otherwise keep it for a resume. */
            if (fstat(fd, &st) == 0 && st.st_dev == s->dev && st.st_ino == s->ino &&
                st.st_size > 0 && (int64_t)st.st_blocks * 512 >= st.st_size) {
                int e = errno;
                if (commit_stage(fd, s) != 0) LOGW("commit at close failed: %s", s->sd);
                errno = e;
            } else if (atomic_fetch_add(&g_stage_logs, 1) < 12) {
                LOGI("kept partial staging for resume: %s", s->sd);
            }
        }
        free_stage(fd);
    }
    if (atomic_load_explicit(&g_pending[fd].target, memory_order_relaxed) != 0) finalize_fd(fd);
    return real_close(fd);
}

/* ---- path operations on staged files ----------------------------------- */

static void drop_for_path(const char *sd) {
    if (!g_stage_enabled || !is_sd_path(sd)) return;
    char part[600], note[600];
    staging_names(sd, part, sizeof(part), note, sizeof(note));
    if (note_matches(note, sd)) {
        drop_staging_files(part, note);
        LOGI("card file deleted, staging dropped: %s", sd);
    }
}

static int abs_path(int dirfd, const char *p, char *out, size_t cap) {
    if (!p) return 0;
    if (p[0] == '/') {
        snprintf(out, cap, "%s", p);
        return 1;
    }
    char dir[1024];
    if (dirfd == AT_FDCWD) {
        if (!getcwd(dir, sizeof(dir))) return 0;
    } else if (!fd_path(dirfd, dir, sizeof(dir))) {
        return 0;
    }
    snprintf(out, cap, "%s/%s", dir, p);
    return 1;
}

static int hook_unlink(const char *p) {
    int r = real_unlink(p);
    int e = errno;
    char a[1100];
    if (g_stage_enabled && abs_path(AT_FDCWD, p, a, sizeof(a))) drop_for_path(a);
    errno = e;
    return r;
}

static int hook_unlinkat(int dirfd, const char *p, int flags) {
    char a[1100];
    int have = g_stage_enabled && !(flags & AT_REMOVEDIR) && abs_path(dirfd, p, a, sizeof(a));
    int r = real_unlinkat(dirfd, p, flags);
    int e = errno;
    if (have) drop_for_path(a);
    errno = e;
    return r;
}

/* A paused, staged file is 0 bytes on the card: report the staged size so
 * the downloader's install-state scans see the bytes it already has. */
static void fix_stat(const char *a, struct stat *st) {
    if (!g_stage_enabled || !S_ISREG(st->st_mode) || st->st_size != 0 || !is_sd_path(a)) return;
    char part[600], note[600];
    staging_names(a, part, sizeof(part), note, sizeof(note));
    if (!note_matches(note, a)) return;
    struct stat sst;
    if (real_stat(part, &sst) != 0) return;
    st->st_size = sst.st_size;
    st->st_blocks = sst.st_blocks;
}

static int hook_stat(const char *p, struct stat *st) {
    int r = real_stat(p, st);
    if (r == 0) {
        int e = errno;
        char a[1100];
        if (g_stage_enabled && abs_path(AT_FDCWD, p, a, sizeof(a))) fix_stat(a, st);
        errno = e;
    }
    return r;
}

static int hook_lstat(const char *p, struct stat *st) {
    int r = real_lstat(p, st);
    if (r == 0) {
        int e = errno;
        char a[1100];
        if (g_stage_enabled && abs_path(AT_FDCWD, p, a, sizeof(a))) fix_stat(a, st);
        errno = e;
    }
    return r;
}

static int hook_fstatat(int dirfd, const char *p, struct stat *st, int flags) {
    int r = real_fstatat(dirfd, p, st, flags);
    if (r == 0 && p && p[0]) {
        int e = errno;
        char a[1100];
        if (g_stage_enabled && abs_path(dirfd, p, a, sizeof(a))) fix_stat(a, st);
        errno = e;
    }
    return r;
}

/* ---- staging directory setup and cleanup -------------------------------- */

static int setup_stage_dir(void) {
    const char *over = getenv("BHSD_STAGING_DIR"); /* test harness only */
    if (over && over[0]) {
        snprintf(g_stage_dir, sizeof(g_stage_dir), "%s", over);
    } else {
        char pkg[256] = {0};
        int fd = real_open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 0;
        ssize_t n = read(fd, pkg, sizeof(pkg) - 1);
        real_close(fd);
        if (n <= 0) return 0;
        char *colon = strchr(pkg, ':'); /* sub-process names: pkg:service */
        if (colon) *colon = '\0';
        if (!pkg[0] || strchr(pkg, '/')) return 0;
        char base[400];
        snprintf(base, sizeof(base), "/data/data/%s/no_backup", pkg);
        mkdir(base, 0700);
        snprintf(g_stage_dir, sizeof(g_stage_dir), "%s/bhsd_staging", base);
    }
    if (mkdir(g_stage_dir, 0700) != 0 && errno != EEXIST) return 0;
    struct stat st;
    return stat(g_stage_dir, &st) == 0 && S_ISDIR(st.st_mode) && access(g_stage_dir, W_OK) == 0;
}

/* Delete staging files whose card file is gone, already has data, or that
 * lost their note. Staging for a card that is not mounted is kept. */
static void cleanup_stage_dir(void) {
    DIR *d = opendir(g_stage_dir);
    if (!d) return;
    struct dirent *e;
    int kept = 0, dropped = 0;
    while ((e = readdir(d)) != NULL) {
        size_t nl = strlen(e->d_name);
        char full[1100];
        snprintf(full, sizeof(full), "%s/%s", g_stage_dir, e->d_name);
        if (nl > 4 && strcmp(e->d_name + nl - 4, ".tmp") == 0) {
            unlink(full);
            continue;
        }
        if (nl > 5 && strcmp(e->d_name + nl - 5, ".part") == 0) {
            char note[1100];
            snprintf(note, sizeof(note), "%.*s.path", (int)(strlen(full) - 5), full);
            if (access(note, F_OK) != 0) {
                unlink(full);
                dropped++;
            }
            continue;
        }
        if (nl <= 5 || strcmp(e->d_name + nl - 5, ".path") != 0) continue;
        char sd[1100] = {0};
        int fd = open(full, O_RDONLY | O_CLOEXEC);
        ssize_t n = fd >= 0 ? read(fd, sd, sizeof(sd) - 1) : -1;
        if (fd >= 0) close(fd);
        char part[1100];
        snprintf(part, sizeof(part), "%.*s.part", (int)(strlen(full) - 5), full);
        if (n <= 0) {
            unlink(part);
            unlink(full);
            dropped++;
            continue;
        }
        sd[n] = '\0';
        /* volume root: /storage/<UUID> or /mnt/media_rw/<UUID> */
        char vol[300] = {0};
        const char *base = strncmp(sd, "/storage/", 9) == 0 ? sd + 9
                         : strncmp(sd, "/mnt/media_rw/", 14) == 0 ? sd + 14 : NULL;
        const char *slash = base ? strchr(base, '/') : NULL;
        if (slash) snprintf(vol, sizeof(vol), "%.*s", (int)(slash - sd), sd);
        struct stat vst, sst;
        if (!vol[0] || stat(vol, &vst) != 0) {
            kept++;
            continue;
        }
        if (stat(sd, &sst) != 0 || sst.st_size > 0) {
            unlink(part);
            unlink(full);
            dropped++;
        } else {
            kept++;
        }
    }
    closedir(d);
    if (kept || dropped) LOGI("staging dir: %d partial file(s) kept, %d stale dropped", kept, dropped);
}

/* ---- GOT patching of the one target library ---------------------------- */

struct find_ctx {
    ElfW(Addr) base;
    const ElfW(Phdr) *phdr;
    ElfW(Half) phnum;
    int found;
};

static int find_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct find_ctx *c = (struct find_ctx *)data;
    const char *name = info->dlpi_name;
    if (!name) return 0;
    size_t nl = strlen(name), tl = strlen(TARGET_LIB);
    if (nl < tl || strcmp(name + nl - tl, TARGET_LIB) != 0) return 0;
    c->base = info->dlpi_addr;
    c->phdr = info->dlpi_phdr;
    c->phnum = info->dlpi_phnum;
    c->found = 1;
    return 1;
}

static int patch_slot(void **slot, void *hook) {
    if (*slot == hook) return 1; /* already installed */
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t)slot & ~((uintptr_t)pg - 1);
    if (mprotect((void *)start, (size_t)pg, PROT_READ | PROT_WRITE) != 0) {
        LOGW("mprotect RW failed errno=%d", errno);
        return 0;
    }
    __atomic_store_n(slot, hook, __ATOMIC_RELEASE);
    /* The GOT lives in PT_GNU_RELRO here: put it back to read-only. */
    mprotect((void *)start, (size_t)pg, PROT_READ);
    return 1;
}

enum {
    H_FTRUNCATE, H_CLOSE, H_WRITE, H_WRITEV, H_OPEN, H_OPENAT, H_FSYNC,
    H_UNLINK, H_UNLINKAT, H_STAT, H_LSTAT, H_FSTATAT, H_COUNT
};
struct hook_def {
    const char *name;
    void *hook;
    int imported; /* the library imports this symbol */
    int hooked;   /* every slot for it was patched */
};
static struct hook_def g_hooks[H_COUNT];

static void init_hooks(void) {
    /* The hooks call libc through these; set before any slot goes live. */
    real_ftruncate64 = ftruncate64;
    real_close = close;
    real_write = write;
    real_writev = writev;
    real_open = open;
    real_openat = openat;
    real_fsync = fsync;
    real_unlink = unlink;
    real_unlinkat = unlinkat;
    real_stat = stat;
    real_lstat = lstat;
    real_fstatat = fstatat;
#define DEF(i, n, h) g_hooks[i] = (struct hook_def){n, (void *)(h), 0, 1}
    DEF(H_FTRUNCATE, "ftruncate64", hook_ftruncate64);
    DEF(H_CLOSE, "close", hook_close);
    DEF(H_WRITE, "write", hook_write);
    DEF(H_WRITEV, "writev", hook_writev);
    DEF(H_OPEN, "open", hook_open);
    DEF(H_OPENAT, "openat", hook_openat);
    DEF(H_FSYNC, "fsync", hook_fsync);
    DEF(H_UNLINK, "unlink", hook_unlink);
    DEF(H_UNLINKAT, "unlinkat", hook_unlinkat);
    DEF(H_STAT, "stat", hook_stat);
    DEF(H_LSTAT, "lstat", hook_lstat);
    DEF(H_FSTATAT, "fstatat", hook_fstatat);
#undef DEF
}

/* Every listed symbol the library imports was hooked in all its slots. */
static int all_hooked(const int *ids, int n) {
    for (int i = 0; i < n; i++) {
        const struct hook_def *h = &g_hooks[ids[i]];
        if (h->imported && !h->hooked) return 0;
    }
    return 1;
}

static int install_hooks(void) {
    init_hooks();

    struct find_ctx c = {0};
    dl_iterate_phdr(find_cb, &c);
    if (!c.found) {
        LOGW("%s not loaded; nothing hooked", TARGET_NAME);
        return -1;
    }

    const ElfW(Dyn) *dyn = NULL;
    for (int i = 0; i < c.phnum; i++) {
        if (c.phdr[i].p_type == PT_DYNAMIC) {
            dyn = (const ElfW(Dyn) *)(c.base + c.phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return -2;

    const ElfW(Sym) *symtab = NULL;
    const char *strtab = NULL;
    const ElfW(Rela) *jmprel = NULL, *rela = NULL;
    size_t jmprel_sz = 0, rela_sz = 0;
    for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
        /* bionic does not relocate .dynamic: d_ptr values are vaddrs. */
        switch (d->d_tag) {
            case DT_SYMTAB: symtab = (const ElfW(Sym) *)(c.base + d->d_un.d_ptr); break;
            case DT_STRTAB: strtab = (const char *)(c.base + d->d_un.d_ptr); break;
            case DT_JMPREL: jmprel = (const ElfW(Rela) *)(c.base + d->d_un.d_ptr); break;
            case DT_PLTRELSZ: jmprel_sz = d->d_un.d_val; break;
            case DT_RELA: rela = (const ElfW(Rela) *)(c.base + d->d_un.d_ptr); break;
            case DT_RELASZ: rela_sz = d->d_un.d_val; break;
        }
    }
    if (!symtab || !strtab) return -3;

    int hooked = 0;
    const ElfW(Rela) *tables[2] = {jmprel, rela};
    size_t sizes[2] = {jmprel_sz, rela_sz};
    for (int t = 0; t < 2; t++) {
        if (!tables[t]) continue;
        size_t n = sizes[t] / sizeof(ElfW(Rela));
        for (size_t i = 0; i < n; i++) {
            const ElfW(Rela) *r = &tables[t][i];
            uint32_t type = (uint32_t)ELF64_R_TYPE(r->r_info);
            if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT) continue;
            uint32_t si = (uint32_t)ELF64_R_SYM(r->r_info);
            if (si == 0) continue;
            const char *name = strtab + symtab[si].st_name;
            for (int k = 0; k < H_COUNT; k++) {
                struct hook_def *h = &g_hooks[k];
                if (strcmp(name, h->name) != 0) continue;
                int ok = patch_slot((void **)(c.base + r->r_offset), h->hook);
                h->imported = 1;
                h->hooked &= ok;
                hooked += ok;
                break;
            }
        }
    }

    static const int need_defer[] = {H_FTRUNCATE, H_CLOSE};
    if (!g_hooks[H_FTRUNCATE].imported || !g_hooks[H_CLOSE].imported ||
        !all_hooked(need_defer, 2)) {
        LOGW("incomplete hook set (ftruncate64/close); deferral OFF");
        return 0;
    }
    atomic_store(&g_defer_enabled, 1);

    static const int need_stage[] = {H_FTRUNCATE, H_CLOSE, H_FSYNC, H_OPEN, H_OPENAT,
                                     H_UNLINK, H_UNLINKAT};
    if (!g_hooks[H_FSYNC].imported ||
        !(g_hooks[H_OPEN].imported || g_hooks[H_OPENAT].imported) ||
        !all_hooked(need_stage, 7)) {
        LOGW("open/fsync not hooked; internal staging OFF");
    } else if (!setup_stage_dir()) {
        LOGW("no staging directory; internal staging OFF");
    } else {
        cleanup_stage_dir();
        g_stage_enabled = 1;
        LOGI("internal staging ON: %s", g_stage_dir);
    }
    return hooked;
}

static pthread_mutex_t g_install_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_installed = 0;

JNIEXPORT jint JNICALL
Java_com_xj_winemu_storage_BhSdWriteFix_nativeInstall(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    pthread_mutex_lock(&g_install_lock);
    int r = g_installed;
    if (r <= 0) {
        r = install_hooks();
        if (r > 0) g_installed = r;
    }
    pthread_mutex_unlock(&g_install_lock);
    if (r > 0) LOGI("installed: %d GOT slot(s) in %s", r, TARGET_NAME);
    return r;
}

/* {deferred, finalized, bytes_avoided, staged_files, committed_files,
 *  committed_bytes, reattached} */
JNIEXPORT jlongArray JNICALL
Java_com_xj_winemu_storage_BhSdWriteFix_nativeStats(JNIEnv *env, jclass cls) {
    (void)cls;
    jlong v[7] = {(jlong)atomic_load(&g_deferred), (jlong)atomic_load(&g_finalized),
                  (jlong)atomic_load(&g_bytes_avoided), (jlong)atomic_load(&g_staged_files),
                  (jlong)atomic_load(&g_committed_files), (jlong)atomic_load(&g_committed_bytes),
                  (jlong)atomic_load(&g_reattached)};
    jlongArray a = (*env)->NewLongArray(env, 7);
    if (a) (*env)->SetLongArrayRegion(env, a, 0, 7, v);
    return a;
}

/* True while the downloader is writing to the SD card, or did so within
 * recent_ms. A single write stuck longer than max_inflight_ms is treated as
 * not busy, so a genuinely hung card still lets the watchdog fire. */
JNIEXPORT jboolean JNICALL
Java_com_xj_winemu_storage_BhSdWriteFix_nativeWriterBusy(JNIEnv *env, jclass cls,
                                                         jlong recent_ms, jlong max_inflight_ms) {
    (void)env;
    (void)cls;
    int64_t now = now_ns();
    if (atomic_load(&g_writes_inflight) > 0) {
        /* Busy if this stretch of writing started recently, or overlapping
         * writes are still completing. Overlapping writes can keep the
         * in-flight count above zero for hours on a healthy download. */
        int64_t since = atomic_load(&g_busy_since_ns);
        int64_t last_end = atomic_load(&g_last_write_end_ns);
        int64_t max = (int64_t)max_inflight_ms * 1000000LL;
        return ((now - since) < max || (last_end != 0 && (now - last_end) < max)) ? JNI_TRUE
                                                                                : JNI_FALSE;
    }
    int64_t last = atomic_load(&g_last_write_end_ns);
    return (last != 0 && (now - last) < (int64_t)recent_ms * 1000000LL) ? JNI_TRUE : JNI_FALSE;
}
