/*
 * bh_sd_write_fix — stop GameHub's Steam downloader from zero-filling every
 * game file up front when the install root is an exFAT/FAT microSD card.
 *
 * The problem
 * -----------
 * GameHub's native Steam client (libsteamkit_core.so, Rust) creates each
 * depot file and immediately sizes it to its final length with
 * File::set_len -> ftruncate64(fd, final_size), then fills it in chunk by
 * chunk. On ext4/f2fs (internal storage) that extension is sparse and free.
 * exFAT and FAT have no sparse files: on the Linux 5.15 exFAT driver an
 * extending truncate runs exfat_cont_expand(), which writes real zeros for
 * the whole new range before returning. Measured on a Retroid Pocket 6
 * (Android 13, kernel 5.15, exFAT card through the /storage FUSE mount):
 *
 *   truncate -s 256M on the SD card    4 s, 256 MB of zeros written
 *   truncate -s 256M on internal       0 s, 0 bytes allocated
 *
 * A 100 GB game is mostly 1-2 GB pack files, so the card first writes every
 * file's full length in zeros and then writes the real data on top: double
 * the I/O. Worse, while a multi-GB file is being zero-filled the downloader's
 * writer thread is blocked, its byte budget fills, and the network side stops
 * reading. Observed live: Wi-Fi at 13-26 MB/s in bursts, then minutes of
 * zero RX with ~550 MB of dirty page cache draining to the card at ~12 MB/s,
 * and the game folder at 18.4 GB on disk while the app reported 2.4 GB
 * downloaded. Idle CDN connections then time out or trip the downloader's
 * own "insufficient network progress" watchdog, which is the "download stops
 * after a few hundred MB" symptom.
 *
 * The fix
 * -------
 * Inside libsteamkit_core.so only (its own PLT/GOT slots; nothing else in the
 * process is touched), ftruncate64 and close are redirected here:
 *
 *  - ftruncate64(fd, len) that would GROW a regular file on removable storage
 *    (/storage/<UUID>/..., /mnt/media_rw/..., or an exFAT/FAT superblock) is
 *    deferred: the target length is remembered and 0 is returned. Chunks
 *    are then written straight into the file, so each byte reaches the card
 *    once. A write past EOF still zero-fills only the gap up to that write,
 *    which is small because chunks of a file land roughly in order.
 *  - close(fd) on a file with a deferred length applies it if the file is
 *    still shorter, so the final size is always exactly what the downloader
 *    asked for (normally the chunks have already reached it and nothing is
 *    written).
 *  - Shrinks, no-op truncates, non-regular files and every other filesystem
 *    (internal ext4/f2fs, /storage/emulated) go straight to libc unchanged.
 *
 * The library does not mmap its depot files (its only mmap calls are in the
 * Rust std backtrace symbolizer), so a file being shorter than its eventual
 * size while it is open cannot fault.
 *
 * Installed from Java (BhSdWriteFix.install) right after GameHub loads
 * libsteamkit_core.so and before the Steam bridge is created, i.e. before any
 * download can start. Every failure path leaves the stock behaviour in place.
 */
#include <android/log.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <jni.h>
#include <link.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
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

typedef int (*ftruncate64_fn)(int, off64_t);
typedef int (*close_fn)(int);
typedef ssize_t (*write_fn)(int, const void *, size_t);
typedef ssize_t (*writev_fn)(int, const struct iovec *, int);

static ftruncate64_fn real_ftruncate64;
static close_fn real_close;
static write_fn real_write;
static writev_fn real_writev;

/* Deferred lengths, indexed by fd. target == 0 means none. dev/ino guard
 * against an fd that was closed outside the hooked library and reused. */
#define MAX_FD 65536
struct pending {
    _Atomic int64_t target;
    dev_t dev;
    ino_t ino;
};
static struct pending g_pending[MAX_FD];

/* Set only once BOTH slots are patched: deferring growth without the close
 * hook would leave files short. */
static atomic_int g_defer_enabled;
static int g_hooked_ftruncate, g_hooked_close;

static atomic_uint g_deferred, g_finalized, g_logged;
static atomic_ullong g_bytes_avoided;

static int is_removable_fd(int fd) {
    struct statfs sfs;
    if (fstatfs(fd, &sfs) == 0 &&
        (sfs.f_type == EXFAT_SUPER_MAGIC || sfs.f_type == MSDOS_SUPER_MAGIC_))
        return 1;

    char link[32], path[512];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, path, sizeof(path) - 1);
    if (n <= 0) return 0;
    path[n] = '\0';
    if (strncmp(path, "/mnt/media_rw/", 14) == 0) return 1;
    if (strncmp(path, "/storage/", 9) != 0) return 0;
    if (strncmp(path, "/storage/emulated/", 18) == 0) return 0;
    if (strncmp(path, "/storage/self/", 14) == 0) return 0;
    return 1; /* /storage/<UUID>/...: a portable SD card or USB volume */
}

/* ---- SD write activity, for GameHub's stall watchdog -------------------
 * Deferring set_len removes the up-front zero-fill, but the downloader also
 * writes some chunks out of order, and on exFAT a write far past a file's
 * current end still zero-fills the gap inside that write() call. On a 14 GB
 * pack file that is many minutes of a single blocked write with no byte
 * progress, and GameHub's Java watchdog (5 min without progress) then cancels
 * the download. We record when SD writes are in flight so the watchdog can be
 * told the download is busy, not stuck (BhSdWriteFix.holdStallWatchdog). */
static uint8_t g_fd_kind[MAX_FD]; /* 0 unknown, 1 SD regular file, 2 other */
static atomic_int g_writes_inflight;
static _Atomic int64_t g_busy_since_ns;   /* when inflight went 0 -> 1 */
static _Atomic int64_t g_last_write_end_ns;

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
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

static int hook_ftruncate64(int fd, off64_t len) {
    struct stat st;
    if (fd < 0 || fd >= MAX_FD || len <= 0 || fstat(fd, &st) != 0 ||
        !S_ISREG(st.st_mode)) {
        return real_ftruncate64(fd, len);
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
    if (atomic_fetch_add(&g_logged, 1) < 8) {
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
    if (fd >= 0 && fd < MAX_FD) __atomic_store_n(&g_fd_kind[fd], 0, __ATOMIC_RELAXED);
    if (fd >= 0 && fd < MAX_FD &&
        atomic_load_explicit(&g_pending[fd].target, memory_order_relaxed) != 0) {
        finalize_fd(fd);
    }
    return real_close(fd);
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

static int patch_slot(void **slot, void *hook, void **orig_out) {
    void *cur = *slot;
    if (cur == hook) return 1; /* already installed */
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t)slot & ~((uintptr_t)pg - 1);
    if (mprotect((void *)start, (size_t)pg, PROT_READ | PROT_WRITE) != 0) {
        LOGW("mprotect RW failed errno=%d", errno);
        return 0;
    }
    if (*orig_out == NULL) *orig_out = cur;
    __atomic_store_n(slot, hook, __ATOMIC_RELEASE);
    /* The GOT lives in PT_GNU_RELRO here: put it back to read-only. */
    mprotect((void *)start, (size_t)pg, PROT_READ);
    return 1;
}

static int install_hooks(void) {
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
            void **slot = (void **)(c.base + r->r_offset);
            if (strcmp(name, "ftruncate64") == 0) {
                int ok = patch_slot(slot, (void *)hook_ftruncate64, (void **)&real_ftruncate64);
                g_hooked_ftruncate |= ok;
                hooked += ok;
            } else if (strcmp(name, "close") == 0) {
                int ok = patch_slot(slot, (void *)hook_close, (void **)&real_close);
                g_hooked_close |= ok;
                hooked += ok;
            } else if (strcmp(name, "write") == 0) {
                hooked += patch_slot(slot, (void *)hook_write, (void **)&real_write);
            } else if (strcmp(name, "writev") == 0) {
                hooked += patch_slot(slot, (void *)hook_writev, (void **)&real_writev);
            }
        }
    }
    /* A hook whose slot was never found still needs a real target, since
     * the other hook may call it. Deferral stays off unless both are in. */
    if (!real_ftruncate64) real_ftruncate64 = ftruncate64;
    if (!real_close) real_close = close;
    if (!real_write) real_write = write;
    if (!real_writev) real_writev = writev;
    if (g_hooked_ftruncate && g_hooked_close) {
        atomic_store(&g_defer_enabled, 1);
    } else {
        LOGW("incomplete hook set (ftruncate64=%d close=%d); deferral OFF",
             g_hooked_ftruncate, g_hooked_close);
        return 0;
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

JNIEXPORT jlongArray JNICALL
Java_com_xj_winemu_storage_BhSdWriteFix_nativeStats(JNIEnv *env, jclass cls) {
    (void)cls;
    jlong v[3] = {(jlong)atomic_load(&g_deferred), (jlong)atomic_load(&g_finalized),
                  (jlong)atomic_load(&g_bytes_avoided)};
    jlongArray a = (*env)->NewLongArray(env, 3);
    if (a) (*env)->SetLongArrayRegion(env, a, 0, 3, v);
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
