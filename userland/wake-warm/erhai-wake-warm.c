// SPDX-License-Identifier: BSD-2-Clause-Patent
// Root LaunchDaemon for ErhaiUsbDiskProxy (v11):
//   1. Persists WakeHotRanges across reboots with an OS-build + volume-UUID header
//      (/var/db/erhai-wake-hot.bin, mode 0600) so OS updates never replay stale LBAs.
//      Sorts, deduplicates, and expands clusters to 512 KiB alignment (512 MiB cap on
//      >=10 GiB RAM, 56 MiB std) into 2048 MiB full-associative PinPool.
//   2. Maps critical wake files and the 11 hottest read-only dyld shared cache shards
//      (.25/.54/.79.dylddata, .26/.55/.80.dyldreadonly, .32/.34/.42/.44/.46) via
//      F_LOG2PHYS_EXT (+ dynamic Apple_APFS partition Base) into WakePinWarm (1600 MiB
//      cap on >=10 GiB RAM) so even cold boot #1 after an OS update hits PinPool —
//      bypassing shared_region_pager UBC misses and APFS RdMeta stalls with 0 dirty COW.
//      Excludes write-churning keychain-2.db from full l2p pinning to prevent pre-sleep
//      write-invalidation starvation.
//   3. Warms critical wake files (including APFS ..namedfork/rsrc forks and System.keychain),
//      all *.dylddata / *.dyldreadonly shards, and live resident pages across all dyld shared
//      cache shards (discovered via mincore(), no hardcoded shard numbers) using sequential
//      pread() followed by read-only mmap(PROT_READ, MAP_PRIVATE) page-touch + munmap() —
//      deliberately WITHOUT mlock() because on macOS 27.3.1 / XNU 12377:
//        - mlock() on MAP_PRIVATE triggers VMRL_EX_RESOLVE_COW_AND_OBJ + VM_PROT_WRITE
//          faulting, cloning ~1.37 GiB into private dirty shadow RAM with 0 B shared UBC;
//        - mlock() on MAP_SHARED triggers CODESIGNING Invalid Page kills on shared cache.
//      Pure pread() alone leaves sequential pages in Pages speculative/inactive where
//      vm_pageout evicts them in minutes. Read-only MAP_PRIVATE touch (no mlock) promotes
//      shared clean UBC pages to Pages active with 0 B dirty footprint and 0 B wired overhead.
// Exits 0 quietly when ErhaiUsbDiskProxy is not present.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#include <uuid/uuid.h>

static const char *kStatePath = "/var/db/erhai-wake-hot.bin";
static const char *kStateTmp  = "/var/db/erhai-wake-hot.bin.tmp";
static const uint32_t kStateMagic = 0x57485245u; /* "ERHW" */
static const uint32_t kStateVersion = 2u;
static const size_t kMaxRanges = 16384u;
static const size_t kMaxPayloadBytes = kMaxRanges * 16u;
enum {
    kMaxWatches = 64,
};
static const size_t kCritWarmMaxFile = 32u * 1024u * 1024u;
static const size_t kDyldShardL2pMaxFile = 256u * 1024u * 1024u;
static const size_t kCritWarmCapBytes = 256u * 1024u * 1024u;
static const size_t kDyldDataWarmLgBytes = 896u * 1024u * 1024u;   /* covers .dylddata (575M) + .dyldreadonly (180M) */
static const size_t kDyldDataWarmStdBytes = 256u * 1024u * 1024u;
static const size_t kDyldActiveWarmLgBytes = 1024u * 1024u * 1024u; /* mincore()-resident pages across dyld shards */
static const size_t kDyldActiveWarmStdBytes = 256u * 1024u * 1024u;
static const size_t kDyldChunkMapBytes = 64u * 1024u * 1024u;
static const size_t kReadBufBytes = 1024u * 1024u;
static const size_t kYieldStrideBytes = 16u * 1024u * 1024u;
static const uint64_t kLargeRamThresholdBytes = 10ull * 1024ull * 1024ull * 1024ull;
static const uint64_t kWarmAlignSectors = 1024u; /* 512 KiB cluster align (absorbs adjacent edge misses) */
static const uint64_t kWarmExpandLgBytes = 512ull * 1024ull * 1024ull;
static const uint64_t kWarmExpandStdBytes = 56ull * 1024ull * 1024ull;
static const uint64_t kWarmMergeMaxSectors = 256u * 8u; /* 1 MiB max merged run */
static const size_t kL2pMaxRanges = 8192u;
static const size_t kL2pLgMaxBytes = 1600u * 1024u * 1024u;
static const size_t kL2pStdMaxBytes = 16u * 1024u * 1024u;
static const size_t kL2pSubmitChunk = 1024u;
static const size_t kL2pSliceBytes = 256u * 1024u;
static const uint64_t kSectorBytes = 512u;
static const uint64_t kCachePageBytes = 4096u;

#ifndef UF_COMPRESSED
#define UF_COMPRESSED 0x00000020u
#endif

struct hot_file_header {
    uint32_t magic;
    uint32_t version;
    char os_build[32];
    uint8_t vol_uuid[16];
    uint32_t range_count;
    uint32_t reserved;
};

struct hot_range {
    uint64_t block;
    uint32_t count;
    uint32_t pad;
};

struct watch_entry {
    char path[512];
    int fd;
};

static const struct {
    const char *path;
    int watch_vnode;
} kCriticalFiles[] = {
    { "/private/etc/pam.d/screensaver", 1 },
    { "/private/etc/pam.d/other", 1 },
    { "/private/var/db/SystemKey", 1 },
    { "/Library/Keychains/System.keychain", 1 },
    { "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow", 0 },
    { "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/launchservicesd/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/audioaccessoryd/..namedfork/rsrc", 0 },
    { "/usr/libexec/appleaccountd/..namedfork/rsrc", 0 },
    { "/usr/sbin/systemstats/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/ControlCenter.app/Contents/MacOS/ControlCenter", 0 },
    { "/System/Library/CoreServices/ControlCenter.app/Contents/MacOS/ControlCenter/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/WallpaperAgent.app/Contents/MacOS/WallpaperAgent", 0 },
    { "/System/Library/CoreServices/WallpaperAgent.app/Contents/MacOS/WallpaperAgent/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/MenuBarAgent.app/Contents/MacOS/MenuBarAgent/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/WindowManager.app/Contents/MacOS/WindowManager/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer", 0 },
    { "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/AquaAppearanceHelper.app/Contents/MacOS/AquaAppearanceHelper", 0 },
    { "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/AquaAppearanceHelper.app/Contents/MacOS/AquaAppearanceHelper/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/LoginUIKit.framework/Versions/A/Resources/Assets.car", 0 },
    { "/System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/NotificationCenter.app/Contents/MacOS/NotificationCenter/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/Spotlight.app/Contents/MacOS/Spotlight/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/BackgroundTaskManagement.framework/Versions/A/Resources/backgroundtaskmanagementd/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/CoreAnalytics.framework/Support/analyticsd/..namedfork/rsrc", 0 },
    { "/System/Library/Frameworks/Contacts.framework/Support/contactsd/..namedfork/rsrc", 0 },
    { "/System/Library/Frameworks/ManagedAppDistribution.framework/Support/managedappdistributiond/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstored/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstoreagent/..namedfork/rsrc", 0 },
    { "/System/Library/Image Capture/Support/icdd/..namedfork/rsrc", 0 },
    { "/usr/libexec/apfsd/..namedfork/rsrc", 0 },
    { "/usr/libexec/nesessionmanager/..namedfork/rsrc", 0 },
    { "/usr/libexec/airportd/..namedfork/rsrc", 0 },
    { "/usr/libexec/configd/..namedfork/rsrc", 0 },
    { "/usr/libexec/remindd/..namedfork/rsrc", 0 },
    { "/usr/libexec/searchpartyuseragent/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/SystemAppearance.bundle/Contents/Resources/Aqua.car", 0 },
    { "/System/Library/CoreServices/SystemAppearance.bundle/Contents/Resources/DarkAqua.car", 0 },
    { "/System/Library/CoreServices/SystemAppearance.bundle/Contents/Resources/Assets.car", 0 },
    { "/System/Library/CoreServices/SystemAppearance.bundle/Contents/Resources/DarkGraphite.car", 0 },
    { "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/CursorAsset", 0 },
    { "/System/Library/Extensions/TurnipMetal.bundle/Contents/MacOS/TurnipMetal", 0 },
    { "/usr/sbin/securityd", 0 },
    { "/usr/libexec/securityd_system", 0 },
    { "/usr/lib/dyld", 0 },
    { "/usr/lib/dyld/..namedfork/rsrc", 0 },
};

static const struct {
    const char *pattern;
    int watch_vnode;
    int pin_l2p;
} kCriticalGlobs[] = {
    { "/Users/*/Library/Keychains/login.keychain-db", 1, 1 },
    /* keychain-2.db (~16 MiB) churns writes heavily; UBC-warm only (hot.bin captures active pages). */
    { "/Users/*/Library/Keychains/*/keychain-2.db", 1, 0 },
    { "/private/var/folders/zz/*/C/WindowServer/com.apple.WindowServer/com.apple.metal/*/functions.data", 0, 1 },
    { "/private/var/folders/zz/*/C/WindowServer/com.apple.WindowServer/com.apple.metal/*/libraries.data", 0, 1 },
    { "/private/var/folders/*/*/C/com.apple.loginwindow/com.apple.metal/*/libraries.data", 0, 1 },
    { "/private/var/folders/*/*/C/com.apple.loginwindow/com.apple.metal/*/functions.data", 0, 1 },
};

/* Read-only dyld shared cache shards most heavily hit by shared_region_pager on W1 (~1.38 GiB total). */
static const char *const kHotDyldL2pShards[] = {
    "dyld_shared_cache_arm64e.25.dylddata",
    "dyld_shared_cache_arm64e.32",
    "dyld_shared_cache_arm64e.54.dylddata",
    "dyld_shared_cache_arm64e.26.dyldreadonly",
    "dyld_shared_cache_arm64e.34",
    "dyld_shared_cache_arm64e.42",
    "dyld_shared_cache_arm64e.44",
    "dyld_shared_cache_arm64e.46",
    "dyld_shared_cache_arm64e.79.dylddata",
    "dyld_shared_cache_arm64e.55.dyldreadonly",
    "dyld_shared_cache_arm64e.80.dyldreadonly",
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_rewarm = 0;
static struct watch_entry g_watches[kMaxWatches];
static size_t g_watch_count = 0;
static size_t g_dylddata_cap = kDyldDataWarmStdBytes;
static size_t g_dyld_active_cap = kDyldActiveWarmStdBytes;
static uint64_t g_warm_expand_cap = kWarmExpandStdBytes;
static size_t g_l2p_max_bytes = kL2pStdMaxBytes;
static int g_is_large_ram = 0;
static int g_l2p_dyld_pinned = 0;
static volatile uint8_t g_touch_sink = 0;

static void on_stop_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_rewarm_signal(int sig) {
    (void)sig;
    g_rewarm = 1;
}

static void get_os_build(char out[32]) {
    memset(out, 0, 32);
    size_t len = 31;
    if (sysctlbyname("kern.osversion", out, &len, NULL, 0) != 0) {
        out[0] = '\0';
    }
    out[31] = '\0';
}

static void get_root_vol_uuid(uint8_t out[16]) {
    memset(out, 0, 16);
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.volattr = ATTR_VOL_INFO | ATTR_VOL_UUID;
    struct {
        uint32_t length;
        uuid_t uuid;
    } __attribute__((packed)) buf;
    memset(&buf, 0, sizeof(buf));
    if (getattrlist("/", &al, &buf, sizeof(buf), 0) == 0 && buf.length >= sizeof(buf)) {
        memcpy(out, buf.uuid, 16);
    }
}

static void detect_ram_budget(void) {
    uint64_t memsize = 0;
    size_t len = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &len, NULL, 0) == 0 && memsize >= kLargeRamThresholdBytes) {
        g_is_large_ram = 1;
        g_dylddata_cap = kDyldDataWarmLgBytes;
        g_dyld_active_cap = kDyldActiveWarmLgBytes;
        g_warm_expand_cap = kWarmExpandLgBytes;
        g_l2p_max_bytes = kL2pLgMaxBytes;
    } else {
        g_is_large_ram = 0;
        g_dylddata_cap = kDyldDataWarmStdBytes;
        g_dyld_active_cap = kDyldActiveWarmStdBytes;
        g_warm_expand_cap = kWarmExpandStdBytes;
        g_l2p_max_bytes = kL2pStdMaxBytes;
    }
}

// Read-only MAP_PRIVATE touch WITHOUT mlock(): promotes shared clean UBC pages out of
// Pages speculative/inactive into Pages active with 0 B dirty and 0 B wired overhead.
static size_t touch_active_fd(int fd, uint64_t max_bytes, int only_resident, int yield_chunks) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return 0;
    }
    long pg_l = sysconf(_SC_PAGESIZE);
    size_t pg = (pg_l > 0) ? (size_t)pg_l : 16384u;
    uint64_t target = (uint64_t)st.st_size;
    if (target > max_bytes) target = max_bytes;
    uint64_t off = 0;
    size_t touched = 0;
    uint64_t since_yield = 0;
    uint8_t sink = 0;
    char *vec = NULL;
    size_t vec_cap = 0;
    while (off < target && !g_stop) {
        uint64_t rem = target - off;
        size_t chunk = (rem > kDyldChunkMapBytes) ? kDyldChunkMapBytes : (size_t)rem;
        void *addr = mmap(NULL, chunk, PROT_READ, MAP_PRIVATE, fd, (off_t)off);
        if (addr == MAP_FAILED) {
            off += chunk;
            continue;
        }
        const volatile uint8_t *p = (const volatile uint8_t *)addr;
        size_t npages = (chunk + pg - 1u) / pg;
        if (only_resident) {
            if (npages > vec_cap) {
                char *nv = (char *)realloc(vec, npages);
                if (nv) { vec = nv; vec_cap = npages; }
            }
            if (vec && mincore(addr, chunk, vec) == 0) {
                for (size_t i = 0; i < npages && !g_stop; ++i) {
                    if ((vec[i] & MINCORE_INCORE) != 0) {
                        size_t byte_off = i * pg;
                        if (byte_off < chunk) {
                            sink ^= p[byte_off];
                            touched += pg;
                            since_yield += pg;
                        }
                    }
                }
            }
        } else {
            for (size_t byte_off = 0; byte_off < chunk && !g_stop; byte_off += pg) {
                sink ^= p[byte_off];
                touched += pg;
                since_yield += pg;
                if (yield_chunks && since_yield >= kYieldStrideBytes) {
                    since_yield = 0;
                    usleep(5000);
                }
            }
        }
        (void)munmap(addr, chunk);
        off += chunk;
    }
    free(vec);
    g_touch_sink ^= sink;
    return touched;
}

static size_t pread_warm_fd(int fd, uint64_t max_bytes, uint8_t *buf, size_t buf_cap, int yield_chunks) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return 0;
    }
    uint64_t target = (uint64_t)st.st_size;
    if (target > max_bytes) target = max_bytes;
    uint64_t off = 0;
    uint64_t since_yield = 0;
    while (off < target && !g_stop) {
        uint64_t rem = target - off;
        size_t want = (rem > buf_cap) ? buf_cap : (size_t)rem;
        ssize_t n = pread(fd, buf, want, (off_t)off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += (uint64_t)n;
        since_yield += (uint64_t)n;
        if (yield_chunks && since_yield >= kYieldStrideBytes) {
            since_yield = 0;
            usleep(5000);
        }
    }
    return (size_t)off;
}

static void close_watch_fd(struct watch_entry *w) {
    if (w->fd >= 0) {
        close(w->fd);
        w->fd = -1;
    }
}

static size_t warm_path_and_watch(const char *path, int watch_vnode, int kq,
                                  uint8_t *buf, size_t buf_cap, size_t remaining,
                                  int *ok_out) {
    *ok_out = 0;
    if (remaining == 0) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    size_t max_b = (remaining < kCritWarmMaxFile) ? remaining : kCritWarmMaxFile;
    size_t got = pread_warm_fd(fd, (uint64_t)max_b, buf, buf_cap, 0);
    if (got > 0) {
        (void)touch_active_fd(fd, (uint64_t)got, 0, 0);
        *ok_out = 1;
    }
    if (watch_vnode && kq >= 0 && g_watch_count < kMaxWatches) {
        size_t idx = g_watch_count++;
        memset(&g_watches[idx], 0, sizeof(g_watches[idx]));
        (void)snprintf(g_watches[idx].path, sizeof(g_watches[idx].path), "%s", path);
        g_watches[idx].fd = fd;
        struct kevent ev;
        EV_SET(&ev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
               NOTE_DELETE | NOTE_RENAME | NOTE_WRITE | NOTE_EXTEND, 0, (void *)(uintptr_t)idx);
        (void)kevent(kq, &ev, 1, NULL, 0, NULL);
    } else {
        close(fd);
    }
    return got;
}

static void reload_watched_entry(size_t idx, int kq, uint8_t *buf, size_t buf_cap) {
    if (idx >= g_watch_count) return;
    struct watch_entry *w = &g_watches[idx];
    close_watch_fd(w);
    int fd = open(w->path, O_RDONLY);
    if (fd < 0) return;
    w->fd = fd;
    if (kq >= 0) {
        struct kevent ev;
        EV_SET(&ev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
               NOTE_DELETE | NOTE_RENAME | NOTE_WRITE | NOTE_EXTEND, 0, (void *)(uintptr_t)idx);
        (void)kevent(kq, &ev, 1, NULL, 0, NULL);
    }
    size_t got = pread_warm_fd(fd, (uint64_t)kCritWarmMaxFile, buf, buf_cap, 0);
    if (got > 0) (void)touch_active_fd(fd, (uint64_t)got, 0, 0);
    fprintf(stderr, "erhai-wake-warm: re-warmed+activated %s (%zu KiB)\n",
            w->path, got / 1024u);
    fflush(stderr);
}

static void warm_critical_files(int kq, int register_watches, uint8_t *buf, size_t buf_cap) {
    size_t total_ok = 0;
    size_t total_seen = 0;
    size_t total_bytes = 0;
    for (size_t i = 0; i < sizeof(kCriticalFiles) / sizeof(kCriticalFiles[0]); ++i) {
        int ok = 0;
        size_t rem = (total_bytes < kCritWarmCapBytes) ? (kCritWarmCapBytes - total_bytes) : 0;
        size_t got = warm_path_and_watch(kCriticalFiles[i].path,
                                         register_watches ? kCriticalFiles[i].watch_vnode : 0,
                                         kq, buf, buf_cap, rem, &ok);
        ++total_seen;
        if (ok) ++total_ok;
        total_bytes += got;
    }
    for (size_t gi = 0; gi < sizeof(kCriticalGlobs) / sizeof(kCriticalGlobs[0]); ++gi) {
        glob_t g;
        memset(&g, 0, sizeof(g));
        if (glob(kCriticalGlobs[gi].pattern, 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc; ++i) {
                int ok = 0;
                size_t rem = (total_bytes < kCritWarmCapBytes) ? (kCritWarmCapBytes - total_bytes) : 0;
                size_t got = warm_path_and_watch(g.gl_pathv[i],
                                                 register_watches ? kCriticalGlobs[gi].watch_vnode : 0,
                                                 kq, buf, buf_cap, rem, &ok);
                ++total_seen;
                if (ok) ++total_ok;
                total_bytes += got;
            }
            globfree(&g);
        }
    }
    fprintf(stderr, "erhai-wake-warm: active-warmed %zu/%zu critical file(s) (%zu KiB, 0 B dirty, no mlock)\n",
            total_ok, total_seen, total_bytes / 1024u);
    fflush(stderr);
}

static void warm_dylddata_ubc(uint8_t *buf, size_t buf_cap) {
    static const char *const kGlobs[] = {
        "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e*.dylddata",
        "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e*.dyldreadonly",
        "/System/Library/dyld/dyld_shared_cache_arm64e*.dylddata",
        "/System/Library/dyld/dyld_shared_cache_arm64e*.dyldreadonly",
    };
    size_t total_bytes = 0;
    size_t shards = 0;
    if (!g_l2p_dyld_pinned) {
        for (size_t gi = 0; gi < sizeof(kGlobs) / sizeof(kGlobs[0]); ++gi) {
            glob_t g;
            memset(&g, 0, sizeof(g));
            if (glob(kGlobs[gi], 0, NULL, &g) == 0) {
                for (size_t i = 0; i < g.gl_pathc && total_bytes < g_dylddata_cap && !g_stop; ++i) {
                    int fd = open(g.gl_pathv[i], O_RDONLY);
                    if (fd < 0) continue;
                    size_t got = pread_warm_fd(fd, (uint64_t)(g_dylddata_cap - total_bytes),
                                               buf, buf_cap, 1);
                    if (got > 0) {
                        (void)touch_active_fd(fd, (uint64_t)got, 0, 1);
                        total_bytes += got;
                        ++shards;
                    }
                    close(fd);
                }
                globfree(&g);
            }
            if (gi == 1 && shards > 0) break; /* Preboot Cryptex path satisfied both data + ro */
        }
        if (shards > 0) {
            fprintf(stderr, "erhai-wake-warm: dylddata+ro active-warmed %zu KiB across %zu shard(s) (0 B dirty)\n",
                    total_bytes / 1024u, shards);
            fflush(stderr);
        }
    }

    static const char *const kAllGlobs[] = {
        "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e*",
        "/System/Library/dyld/dyld_shared_cache_arm64e*",
    };
    size_t active_bytes = 0;
    size_t active_shards = 0;
    for (size_t gi = 0; gi < sizeof(kAllGlobs) / sizeof(kAllGlobs[0]); ++gi) {
        glob_t g;
        memset(&g, 0, sizeof(g));
        if (glob(kAllGlobs[gi], 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc && active_bytes < g_dyld_active_cap && !g_stop; ++i) {
                const char *p = g.gl_pathv[i];
                size_t plen = strlen(p);
                if ((plen > 9 && strcmp(p + plen - 9, ".dylddata") == 0) ||
                    (plen > 13 && strcmp(p + plen - 13, ".dyldreadonly") == 0) ||
                    (plen > 4 && strcmp(p + plen - 4, ".map") == 0) ||
                    (plen > 6 && strcmp(p + plen - 6, ".atlas") == 0)) {
                    continue;
                }
                int fd = open(p, O_RDONLY);
                if (fd < 0) continue;
                size_t got = touch_active_fd(fd, (uint64_t)(g_dyld_active_cap - active_bytes), 1, 0);
                close(fd);
                if (got > 0) {
                    active_bytes += got;
                    ++active_shards;
                }
            }
            globfree(&g);
            if (active_shards > 0) break;
        }
    }
    if (active_shards > 0) {
        fprintf(stderr, "erhai-wake-warm: dyld-shards mincore-activated %zu KiB across %zu shard(s) (0 B dirty, no mlock)\n",
                active_bytes / 1024u, active_shards);
        fflush(stderr);
    }
}

static void release_watches(void) {
    for (size_t i = 0; i < g_watch_count; ++i) {
        close_watch_fd(&g_watches[i]);
    }
    g_watch_count = 0;
}

static io_service_t find_proxy(int wait_sec) {
    for (int i = 0; i <= wait_sec; ++i) {
        CFMutableDictionaryRef match = IOServiceMatching("ErhaiUsbDiskProxy");
        if (!match) return MACH_PORT_NULL;
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
        if (svc != MACH_PORT_NULL) return svc;
        if (i < wait_sec) sleep(1);
    }
    return MACH_PORT_NULL;
}

static uint64_t find_apfs_base_bytes(io_service_t proxy) {
    io_iterator_t it = MACH_PORT_NULL;
    if (IORegistryEntryCreateIterator(proxy, kIOServicePlane, kIORegistryIterateRecursively, &it) != KERN_SUCCESS) {
        return 0;
    }
    uint64_t best_base = 0;
    uint64_t best_size = 0;
    io_registry_entry_t entry = MACH_PORT_NULL;
    while ((entry = IOIteratorNext(it)) != MACH_PORT_NULL) {
        if (IOObjectConformsTo(entry, "IOMedia")) {
            CFTypeRef wholeProp = IORegistryEntryCreateCFProperty(entry, CFSTR("Whole"), kCFAllocatorDefault, 0);
            int is_whole = (wholeProp && CFGetTypeID(wholeProp) == CFBooleanGetTypeID() &&
                            CFBooleanGetValue((CFBooleanRef)wholeProp));
            if (wholeProp) CFRelease(wholeProp);
            CFTypeRef content = IORegistryEntryCreateCFProperty(entry, CFSTR("Content"), kCFAllocatorDefault, 0);
            int is_apfs = (!is_whole && content && CFGetTypeID(content) == CFStringGetTypeID() &&
                           (CFStringCompare((CFStringRef)content, CFSTR("7C3457EF-0000-11AA-AA11-00306543ECAC"),
                                            kCFCompareCaseInsensitive) == kCFCompareEqualTo ||
                            CFStringCompare((CFStringRef)content, CFSTR("Apple_APFS"),
                                            kCFCompareCaseInsensitive) == kCFCompareEqualTo));
            if (is_apfs) {
                CFTypeRef baseProp = IORegistryEntryCreateCFProperty(entry, CFSTR("Base"), kCFAllocatorDefault, 0);
                CFTypeRef sizeProp = IORegistryEntryCreateCFProperty(entry, CFSTR("Size"), kCFAllocatorDefault, 0);
                int64_t b = 0, s = 0;
                if (baseProp && CFGetTypeID(baseProp) == CFNumberGetTypeID() &&
                    CFNumberGetValue((CFNumberRef)baseProp, kCFNumberSInt64Type, &b) && b > 0) {
                    if (sizeProp && CFGetTypeID(sizeProp) == CFNumberGetTypeID()) {
                        (void)CFNumberGetValue((CFNumberRef)sizeProp, kCFNumberSInt64Type, &s);
                    }
                    if (best_size == 0 || (uint64_t)(s > 0 ? s : 1) > best_size) {
                        best_base = (uint64_t)b;
                        best_size = (uint64_t)(s > 0 ? s : 1);
                    }
                }
                if (baseProp) CFRelease(baseProp);
                if (sizeProp) CFRelease(sizeProp);
            }
            if (content) CFRelease(content);
        }
        IOObjectRelease(entry);
    }
    IOObjectRelease(it);
    return best_base;
}

static int submit_warm_ranges(io_service_t svc, const struct hot_range *ranges, size_t n) {
    if (n == 0) return 0;
    size_t sent = 0;
    while (sent < n) {
        size_t batch = n - sent;
        if (batch > kL2pSubmitChunk) batch = kL2pSubmitChunk;
        CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)(ranges + sent),
                                      (CFIndex)(batch * sizeof(*ranges)));
        if (!data) return -1;
        const void *keys[1] = { CFSTR("WakePinWarm") };
        const void *vals[1] = { data };
        CFDictionaryRef dict = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
        CFRelease(data);
        if (!dict) return -1;
        kern_return_t kr = IORegistryEntrySetCFProperties(svc, dict);
        CFRelease(dict);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "erhai-wake-warm: setProperties failed at %zu/%zu: 0x%x\n",
                    sent, n, kr);
            return -1;
        }
        sent += batch;
    }
    return 1;
}

static void collect_l2p_for_path(const char *path, uint64_t apfs_base,
                                 uint64_t max_file_bytes,
                                 struct hot_range *out, size_t *out_n,
                                 size_t *out_bytes, int *logged) {
#ifdef F_LOG2PHYS_EXT
    if (*out_n >= kL2pMaxRanges || *out_bytes >= g_l2p_max_bytes) return;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return;
    }
    int is_rsrc = (strstr(path, "/..namedfork/rsrc") != NULL);
    if ((st.st_flags & UF_COMPRESSED) != 0 && !is_rsrc) {
        close(fd);
        return;
    }
    uint64_t fsize = (uint64_t)st.st_size;
    if (fsize > max_file_bytes) fsize = max_file_bytes;
    uint64_t off = 0;
    while (off < fsize && *out_n < kL2pMaxRanges && *out_bytes < g_l2p_max_bytes) {
        uint64_t rem = fsize - off;
        if (rem > kL2pSliceBytes) rem = kL2pSliceBytes;
        struct log2phys l2p;
        memset(&l2p, 0, sizeof(l2p));
        l2p.l2p_flags = 0;
        l2p.l2p_devoffset = (off_t)off;
        l2p.l2p_contigbytes = (off_t)rem;
        if (fcntl(fd, F_LOG2PHYS_EXT, &l2p) != 0 || l2p.l2p_devoffset < 0 || l2p.l2p_contigbytes <= 0) {
            break;
        }
        uint64_t phys_off = (uint64_t)l2p.l2p_devoffset;
        uint64_t len = (uint64_t)l2p.l2p_contigbytes;
        if (len > kL2pSliceBytes) len = kL2pSliceBytes;
        if (len > fsize - off) len = fsize - off;
        uint64_t abs_byte = apfs_base + phys_off;
        if (abs_byte >= apfs_base && (abs_byte % kCachePageBytes) == 0 && len >= kCachePageBytes) {
            uint64_t aligned_len = (len / kCachePageBytes) * kCachePageBytes;
            if (*out_bytes + aligned_len > g_l2p_max_bytes) {
                aligned_len = ((g_l2p_max_bytes - *out_bytes) / kCachePageBytes) * kCachePageBytes;
            }
            if (aligned_len >= kCachePageBytes) {
                out[*out_n].block = abs_byte / kSectorBytes;
                out[*out_n].count = (uint32_t)(aligned_len / kSectorBytes);
                out[*out_n].pad = 0;
                if (*logged < 6) {
                    fprintf(stderr, "erhai-wake-warm: l2p sample %s devOff=%llu -> lba=%llu+%u\n",
                            path, (unsigned long long)phys_off,
                            (unsigned long long)out[*out_n].block, out[*out_n].count);
                    ++(*logged);
                }
                ++(*out_n);
                *out_bytes += (size_t)aligned_len;
            }
        }
        off += len;
        if ((off % kCachePageBytes) != 0) off = ((off / kCachePageBytes) + 1u) * kCachePageBytes;
    }
    close(fd);
#else
    (void)path; (void)apfs_base; (void)max_file_bytes; (void)out; (void)out_n; (void)out_bytes; (void)logged;
#endif
}

static void warm_critical_l2p(io_service_t svc) {
    uint64_t apfs_base = find_apfs_base_bytes(svc);
    if (apfs_base == 0) {
        fprintf(stderr, "erhai-wake-warm: Apple_APFS Base unavailable; skipping F_LOG2PHYS_EXT warm\n");
        fflush(stderr);
        return;
    }
    struct hot_range *ranges = (struct hot_range *)calloc(kL2pMaxRanges, sizeof(*ranges));
    if (!ranges) return;
    size_t n = 0, bytes = 0;
    int logged = 0;
    for (size_t gi = 0; gi < sizeof(kCriticalGlobs) / sizeof(kCriticalGlobs[0]); ++gi) {
        if (!kCriticalGlobs[gi].pin_l2p) continue;
        glob_t g;
        memset(&g, 0, sizeof(g));
        if (glob(kCriticalGlobs[gi].pattern, 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc; ++i) {
                collect_l2p_for_path(g.gl_pathv[i], apfs_base, kCritWarmMaxFile, ranges, &n, &bytes, &logged);
            }
            globfree(&g);
        }
    }
    for (size_t i = 0; i < sizeof(kCriticalFiles) / sizeof(kCriticalFiles[0]); ++i) {
        collect_l2p_for_path(kCriticalFiles[i].path, apfs_base, kCritWarmMaxFile, ranges, &n, &bytes, &logged);
    }
    size_t dyld_n = 0, dyld_bytes = 0;
    if (g_is_large_ram) {
        static const char *const kDyldDirs[] = {
            "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld",
            "/System/Library/dyld",
        };
        for (size_t di = 0; di < sizeof(kDyldDirs) / sizeof(kDyldDirs[0]); ++di) {
            size_t before_n = n, before_b = bytes;
            for (size_t si = 0; si < sizeof(kHotDyldL2pShards) / sizeof(kHotDyldL2pShards[0]); ++si) {
                char pbuf[512];
                (void)snprintf(pbuf, sizeof(pbuf), "%s/%s", kDyldDirs[di], kHotDyldL2pShards[si]);
                collect_l2p_for_path(pbuf, apfs_base, kDyldShardL2pMaxFile, ranges, &n, &bytes, &logged);
            }
            if (n > before_n) {
                dyld_n = n - before_n;
                dyld_bytes = bytes - before_b;
                break;
            }
        }
    }
    if (n > 0 && submit_warm_ranges(svc, ranges, n) > 0) {
        if (dyld_bytes > 0) g_l2p_dyld_pinned = 1;
        fprintf(stderr, "erhai-wake-warm: l2p-warmed %zu range(s) (%zu KiB; dyld=%zu range(s) / %zu KiB, apfsBase=%llu)\n",
                n, bytes / 1024u, dyld_n, dyld_bytes / 1024u, (unsigned long long)apfs_base);
    } else {
        fprintf(stderr, "erhai-wake-warm: l2p-warmed 0 ranges (apfsBase=%llu)\n",
                (unsigned long long)apfs_base);
    }
    fflush(stderr);
    free(ranges);
}

static uint64_t read_hot_gen(io_service_t svc) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("ProxyStats"), kCFAllocatorDefault, 0);
    if (!prop) return 0;
    uint64_t gen = 0;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)prop, CFSTR("hotGen"));
        if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
            int64_t tmp = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &tmp) && tmp > 0) gen = (uint64_t)tmp;
        }
    }
    CFRelease(prop);
    return gen;
}

static int read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int write_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t wrote = 0;
    while (wrote < len) {
        ssize_t n = write(fd, p + wrote, len - wrote);
        if (n <= 0) return -1;
        wrote += (size_t)n;
    }
    return 0;
}

static uint64_t find_whole_disk_blocks(io_service_t proxy) {
    io_iterator_t it = MACH_PORT_NULL;
    if (IORegistryEntryCreateIterator(proxy, kIOServicePlane, kIORegistryIterateRecursively, &it) != KERN_SUCCESS) {
        return 0;
    }
    uint64_t total_blocks = 0;
    io_registry_entry_t entry = MACH_PORT_NULL;
    while ((entry = IOIteratorNext(it)) != MACH_PORT_NULL) {
        if (IOObjectConformsTo(entry, "IOMedia")) {
            CFTypeRef wholeProp = IORegistryEntryCreateCFProperty(entry, CFSTR("Whole"), kCFAllocatorDefault, 0);
            int is_whole = (wholeProp && CFGetTypeID(wholeProp) == CFBooleanGetTypeID() &&
                            CFBooleanGetValue((CFBooleanRef)wholeProp));
            if (wholeProp) CFRelease(wholeProp);
            if (is_whole) {
                CFTypeRef sizeProp = IORegistryEntryCreateCFProperty(entry, CFSTR("Size"), kCFAllocatorDefault, 0);
                int64_t s = 0;
                if (sizeProp && CFGetTypeID(sizeProp) == CFNumberGetTypeID() &&
                    CFNumberGetValue((CFNumberRef)sizeProp, kCFNumberSInt64Type, &s) && s > 0) {
                    total_blocks = (uint64_t)s / kSectorBytes;
                }
                if (sizeProp) CFRelease(sizeProp);
                if (total_blocks > 0) {
                    IOObjectRelease(entry);
                    break;
                }
            }
        }
        IOObjectRelease(entry);
    }
    IOObjectRelease(it);
    return total_blocks;
}

static int cmp_hot_range(const void *a, const void *b) {
    const struct hot_range *ra = (const struct hot_range *)a;
    const struct hot_range *rb = (const struct hot_range *)b;
    if (ra->block < rb->block) return -1;
    if (ra->block > rb->block) return 1;
    if (ra->count < rb->count) return -1;
    if (ra->count > rb->count) return 1;
    return 0;
}

static size_t align_and_merge_warm_ranges(struct hot_range *buf, size_t n,
                                            uint64_t total_blocks, uint64_t max_expand_bytes,
                                            uint64_t *est_bytes_out) {
    if (est_bytes_out) *est_bytes_out = 0;
    if (n == 0) return 0;
    qsort(buf, n, sizeof(*buf), cmp_hot_range);
    uint64_t est_bytes = 0;
    size_t out = 0;
    for (size_t i = 0; i < n; ++i) {
        if (buf[i].count == 0) continue;
        uint64_t raw_blk = buf[i].block;
        uint64_t raw_end = raw_blk + buf[i].count;
        if (raw_end < raw_blk) continue;
        if (total_blocks > 0 && raw_end > total_blocks) raw_end = total_blocks & ~7ull;
        if (raw_end <= raw_blk) continue;

        uint64_t use_blk = raw_blk;
        uint64_t use_end = raw_end;
        uint64_t lo = raw_blk & ~(kWarmAlignSectors - 1u);
        uint64_t hi = (raw_end + kWarmAlignSectors - 1u) & ~(kWarmAlignSectors - 1u);
        if (hi < raw_end) hi = raw_end;
        if (total_blocks > 0 && hi > total_blocks) hi = total_blocks & ~7ull;
        if (hi > lo && (hi - lo) <= UINT32_MAX) {
            uint64_t prev_end = (out > 0) ? (buf[out - 1u].block + buf[out - 1u].count) : 0ull;
            uint64_t extra_lo = (out > 0 && lo < prev_end) ? prev_end : lo;
            uint64_t extra_sec = (hi > extra_lo) ? (hi - extra_lo) : 0ull;
            if (est_bytes + extra_sec * kSectorBytes <= max_expand_bytes) {
                use_blk = lo;
                use_end = hi;
                est_bytes += extra_sec * kSectorBytes;
            } else {
                uint64_t raw_lo = (out > 0 && raw_blk < prev_end) ? prev_end : raw_blk;
                uint64_t raw_extra = (raw_end > raw_lo) ? (raw_end - raw_lo) : 0ull;
                est_bytes += raw_extra * kSectorBytes;
            }
        }
        if (out > 0) {
            uint64_t prev_blk = buf[out - 1u].block;
            uint64_t prev_end = prev_blk + buf[out - 1u].count;
            uint64_t merged_end = (use_end > prev_end) ? use_end : prev_end;
            if (use_blk <= prev_end && (merged_end - prev_blk) <= kWarmMergeMaxSectors) {
                buf[out - 1u].count = (uint32_t)(merged_end - prev_blk);
                continue;
            }
            if (use_blk < prev_end) {
                use_blk = prev_end;
                if (use_end <= use_blk) continue;
            }
        }
        buf[out].block = use_blk;
        buf[out].count = (uint32_t)(use_end - use_blk);
        buf[out].pad = 0;
        ++out;
    }
    if (est_bytes_out) *est_bytes_out = est_bytes;
    return out;
}

static int warm_from_file(io_service_t svc, const char *path,
                          const char os_build[32], const uint8_t vol_uuid[16]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(struct hot_file_header)) {
        close(fd);
        fprintf(stderr, "erhai-wake-warm: discarding legacy/invalid hot file (%lld B)\n",
                (long long)st.st_size);
        fflush(stderr);
        return 0;
    }
    struct hot_file_header hdr;
    if (read_exact(fd, &hdr, sizeof(hdr)) != 0 ||
        hdr.magic != kStateMagic || hdr.version != kStateVersion ||
        hdr.range_count == 0 || hdr.range_count > kMaxRanges) {
        close(fd);
        fprintf(stderr, "erhai-wake-warm: discarding unrecognized hot file header\n");
        fflush(stderr);
        return 0;
    }
    size_t payload_len = (size_t)hdr.range_count * sizeof(struct hot_range);
    if ((size_t)st.st_size != sizeof(hdr) + payload_len) {
        close(fd);
        return -1;
    }
    if (memcmp(hdr.os_build, os_build, 32) != 0 || memcmp(hdr.vol_uuid, vol_uuid, 16) != 0) {
        close(fd);
        fprintf(stderr, "erhai-wake-warm: OS build or volume UUID changed (file=%.31s cur=%.31s); discarding stale LBAs\n",
                hdr.os_build, os_build);
        fflush(stderr);
        return 0;
    }
    struct hot_range *buf = (struct hot_range *)malloc(payload_len);
    if (!buf) { close(fd); return -1; }
    if (read_exact(fd, buf, payload_len) != 0) {
        free(buf);
        close(fd);
        return -1;
    }
    close(fd);
    uint64_t total_blocks = find_whole_disk_blocks(svc);
    uint64_t est_bytes = 0;
    size_t send_n = (total_blocks > 0) ? align_and_merge_warm_ranges(buf, hdr.range_count, total_blocks,
                                                                     g_warm_expand_cap, &est_bytes)
                                       : (size_t)hdr.range_count;
    int rc = submit_warm_ranges(svc, buf, send_n);
    free(buf);
    if (rc > 0) {
        fprintf(stderr, "erhai-wake-warm: warmed %u -> %zu aligned range(s) (%llu/%llu KiB, build=%.31s)\n",
                hdr.range_count, send_n,
                (unsigned long long)(est_bytes / 1024u),
                (unsigned long long)(g_warm_expand_cap / 1024u),
                os_build);
        fflush(stderr);
    }
    return rc;
}

static int save_to_file(io_service_t svc, const char *path, const char *tmp_path,
                        const char os_build[32], const uint8_t vol_uuid[16]) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("WakeHotRanges"), kCFAllocatorDefault, 0);
    if (!prop) return 0;
    int rc = 0;
    if (CFGetTypeID(prop) == CFDataGetTypeID()) {
        CFDataRef data = (CFDataRef)prop;
        CFIndex len = CFDataGetLength(data);
        if (len > 0 && (size_t)len <= kMaxPayloadBytes && (len % 16) == 0) {
            int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd >= 0) {
                struct hot_file_header hdr;
                memset(&hdr, 0, sizeof(hdr));
                hdr.magic = kStateMagic;
                hdr.version = kStateVersion;
                memcpy(hdr.os_build, os_build, 32);
                memcpy(hdr.vol_uuid, vol_uuid, 16);
                hdr.range_count = (uint32_t)(len / 16);
                const uint8_t *ptr = CFDataGetBytePtr(data);
                if (write_exact(fd, &hdr, sizeof(hdr)) == 0 &&
                    write_exact(fd, ptr, (size_t)len) == 0 &&
                    fsync(fd) == 0) {
                    close(fd);
                    if (rename(tmp_path, path) == 0) {
                        fprintf(stderr, "erhai-wake-warm: saved %u ranges (%ld B, build=%.31s)\n",
                                hdr.range_count, (long)len, os_build);
                        fflush(stderr);
                        rc = 1;
                    } else {
                        unlink(tmp_path);
                    }
                } else {
                    close(fd);
                    unlink(tmp_path);
                }
            }
        }
    }
    CFRelease(prop);
    return rc;
}

int main(int argc, char **argv) {
    int do_warm_only = (argc == 2 && strcmp(argv[1], "--warm") == 0);
    int do_save_only = (argc == 2 && strcmp(argv[1], "--save") == 0);
    char os_build[32];
    uint8_t vol_uuid[16];
    get_os_build(os_build);
    get_root_vol_uuid(vol_uuid);

    detect_ram_budget();
    io_service_t svc = find_proxy(do_save_only ? 5 : 30);
    if (svc == MACH_PORT_NULL) {
        return 0;
    }
    if (do_save_only) {
        int rc = save_to_file(svc, kStatePath, kStateTmp, os_build, vol_uuid);
        IOObjectRelease(svc);
        return rc >= 0 ? 0 : 1;
    }
    (void)warm_from_file(svc, kStatePath, os_build, vol_uuid);
    warm_critical_l2p(svc);
    if (do_warm_only) {
        IOObjectRelease(svc);
        return 0;
    }

    uint8_t *rbuf = (uint8_t *)malloc(kReadBufBytes);
    if (!rbuf) {
        IOObjectRelease(svc);
        return 1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_rewarm_signal;
    (void)sigaction(SIGUSR1, &sa, NULL);

    int kq = kqueue();
    warm_critical_files(kq, 1, rbuf, kReadBufBytes);
    warm_dylddata_ubc(rbuf, kReadBufBytes);

    uint64_t last_gen = read_hot_gen(svc);
    int ticks = 0;
    while (!g_stop) {
        struct kevent ev;
        struct timespec ts = { 20, 0 };
        int nev = (kq >= 0) ? kevent(kq, NULL, 0, &ev, 1, &ts) : (sleep(20), 0);
        if (nev > 0 && ev.filter == EVFILT_VNODE) {
            size_t idx = (size_t)(uintptr_t)ev.udata;
            reload_watched_entry(idx, kq, rbuf, kReadBufBytes);
            continue;
        }
        if (g_rewarm) {
            g_rewarm = 0;
            warm_critical_files(kq, 0, rbuf, kReadBufBytes);
            warm_dylddata_ubc(rbuf, kReadBufBytes);
        }
        ++ticks;
        if (ticks == 3) {
            warm_critical_files(kq, 0, rbuf, kReadBufBytes);
            warm_dylddata_ubc(rbuf, kReadBufBytes);
        }
        uint64_t gen = read_hot_gen(svc);
        if (gen > last_gen) {
            if (save_to_file(svc, kStatePath, kStateTmp, os_build, vol_uuid) > 0) last_gen = gen;
        }
    }
    if (read_hot_gen(svc) > last_gen) {
        (void)save_to_file(svc, kStatePath, kStateTmp, os_build, vol_uuid);
    }
    release_watches();
    free(rbuf);
    if (kq >= 0) close(kq);
    IOObjectRelease(svc);
    return 0;
}
