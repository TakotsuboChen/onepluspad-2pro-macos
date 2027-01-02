// SPDX-License-Identifier: BSD-2-Clause-Patent
// Root LaunchDaemon for ErhaiUsbDiskProxy (v8):
//   1. Persists WakeHotRanges across reboots with an OS-build + volume-UUID header
//      (/var/db/erhai-wake-hot.bin, mode 0600) so OS updates never replay stale LBAs.
//   2. Maps uncompressed critical wake files via F_LOG2PHYS_EXT (+ dynamic Apple_APFS
//      partition Base) into WakePinWarm so even cold boot #1 after an update hits PinPool.
//   3. Pins critical wake files and active dyld_shared_cache 16 KiB pages directly inside
//      XNU's own UBC using mmap(PROT_READ, MAP_SHARED) + mlock() + mincore() (MAP_SHARED
//      avoids XNU vm_map_wire_impl()'s private COW shadow copy on MAP_PRIVATE, so zero
//      double-buffering, SIP stays on), watching mutable files with kqueue EVFILT_VNODE.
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
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#include <uuid/uuid.h>

static const char *kStatePath = "/var/db/erhai-wake-hot.bin";
static const char *kStateTmp  = "/var/db/erhai-wake-hot.bin.tmp";
static const uint32_t kStateMagic = 0x57485245u; /* "ERHW" */
static const uint32_t kStateVersion = 2u;
static const size_t kMaxRanges = 4096u;
static const size_t kMaxPayloadBytes = kMaxRanges * 16u;
enum {
    kMaxPins = 64,
    kMaxDyldMaps = 128,
};
static const size_t kCritPinMaxFile = 32u * 1024u * 1024u;
static const size_t kCritPinCapBytes = 128u * 1024u * 1024u;
static const size_t kDyldPinCapStdBytes = 256u * 1024u * 1024u;
static const size_t kDyldPinCapLgBytes = 1280u * 1024u * 1024u;
static const size_t kDyldPhase2ReserveBytes = 128u * 1024u * 1024u;
static const size_t kDyldDataPrefaultMaxBytes = 768u * 1024u * 1024u;
static const size_t kDyldPass1ShardCap = 4u * 1024u * 1024u;
static const size_t kDyldPrefaultChunkBytes = 16u * 1024u * 1024u;
static const size_t kDyldWindowBytes = 64u * 1024u * 1024u;
static const uint64_t kLargeRamThresholdBytes = 10ull * 1024ull * 1024ull * 1024ull;
static const uint64_t kWarmAlignSectors = 512u; /* 256 KiB cluster align (idempotent) */
static const uint64_t kWarmExpandMaxBytes = 64ull * 1024ull * 1024ull;
static const size_t kL2pMaxRanges = 512u;
static const size_t kL2pMaxBytes = 32u * 1024u * 1024u;
static const size_t kL2pSliceBytes = 256u * 1024u;
static const uint64_t kSectorBytes = 512u;
static const uint64_t kCachePageBytes = 4096u;

#ifndef UF_COMPRESSED
#define UF_COMPRESSED 0x00000020u
#endif
#ifndef MINCORE_INCORE
#define MINCORE_INCORE 0x1
#endif
#ifndef MINCORE_REFERENCED_OTHER
#define MINCORE_REFERENCED_OTHER 0x8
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

struct pin_entry {
    char path[512];
    int fd;
    void *addr;
    size_t map_len;
    int watch_vnode;
};

struct dyld_map {
    int fd;
    void *addr;
    size_t map_len;
    uint8_t *locked_bits;
    size_t total_pages;
    int is_dylddata;
};

static const struct {
    const char *path;
    int watch_vnode;
} kCriticalFiles[] = {
    { "/private/etc/pam.d/screensaver", 1 },
    { "/private/etc/pam.d/other", 1 },
    { "/private/var/db/SystemKey", 1 },
    { "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow", 0 },
    { "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/ControlCenter.app/Contents/MacOS/ControlCenter", 0 },
    { "/System/Library/CoreServices/ControlCenter.app/Contents/MacOS/ControlCenter/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/WallpaperAgent.app/Contents/MacOS/WallpaperAgent", 0 },
    { "/System/Library/CoreServices/WallpaperAgent.app/Contents/MacOS/WallpaperAgent/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/NotificationCenter.app/Contents/MacOS/NotificationCenter/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/WindowManager.app/Contents/MacOS/WindowManager/..namedfork/rsrc", 0 },
    { "/System/Library/CoreServices/Spotlight.app/Contents/MacOS/Spotlight/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer", 0 },
    { "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/AquaAppearanceHelper.app/Contents/MacOS/AquaAppearanceHelper", 0 },
    { "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/AquaAppearanceHelper.app/Contents/MacOS/AquaAppearanceHelper/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/BackgroundTaskManagement.framework/Versions/A/Resources/backgroundtaskmanagementd/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/CoreAnalytics.framework/Support/analyticsd/..namedfork/rsrc", 0 },
    { "/System/Library/Frameworks/Contacts.framework/Support/contactsd/..namedfork/rsrc", 0 },
    { "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstored/..namedfork/rsrc", 0 },
    { "/System/Library/Image Capture/Support/icdd/..namedfork/rsrc", 0 },
    { "/usr/libexec/apfsd/..namedfork/rsrc", 0 },
    { "/usr/libexec/nesessionmanager/..namedfork/rsrc", 0 },
    { "/usr/libexec/remindd/..namedfork/rsrc", 0 },
    { "/usr/sbin/securityd", 0 },
    { "/usr/libexec/securityd_system", 0 },
    { "/usr/lib/dyld", 0 },
    { "/usr/lib/dyld/..namedfork/rsrc", 0 },
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_resample = 0;
static size_t g_page_size = 16384u;
static size_t g_dyld_cap_bytes = kDyldPinCapStdBytes;
static int g_large_ram = 0;
static struct pin_entry g_pins[kMaxPins];
static size_t g_pin_count = 0;
static size_t g_pin_bytes = 0;
static struct dyld_map g_dyld_maps[kMaxDyldMaps];
static size_t g_dyld_map_count = 0;
static size_t g_dyld_bytes = 0;
static int g_dylddata_prefaulted = 0;

static void on_stop_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_resample_signal(int sig) {
    (void)sig;
    g_resample = 1;
}

static size_t round_up_page(size_t n) {
    return (n + g_page_size - 1u) & ~(g_page_size - 1u);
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
        g_large_ram = 1;
        g_dyld_cap_bytes = kDyldPinCapLgBytes;
    } else {
        g_large_ram = 0;
        g_dyld_cap_bytes = kDyldPinCapStdBytes;
    }
}

static void raise_memlock_limit(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_MEMLOCK, &rl) != 0) return;
    const rlim_t want = (rlim_t)(kCritPinCapBytes + g_dyld_cap_bytes + 32u * 1024u * 1024u);
    if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < want) {
        rl.rlim_cur = (rl.rlim_max == RLIM_INFINITY || rl.rlim_max >= want) ? want : rl.rlim_max;
        (void)setrlimit(RLIMIT_MEMLOCK, &rl);
    }
}

static void unpin_entry(struct pin_entry *e) {
    if (e->addr && e->map_len > 0) {
        (void)munlock(e->addr, e->map_len);
        (void)munmap(e->addr, e->map_len);
        if (g_pin_bytes >= e->map_len) g_pin_bytes -= e->map_len;
        else g_pin_bytes = 0;
    }
    e->addr = NULL;
    e->map_len = 0;
    if (e->fd >= 0) {
        close(e->fd);
        e->fd = -1;
    }
}

static int pin_entry_open_and_lock(struct pin_entry *e, int kq, uintptr_t idx) {
    unpin_entry(e);
    int fd = open(e->path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return 0;
    }
    e->fd = fd;
    if (e->watch_vnode && kq >= 0) {
        struct kevent ev;
        EV_SET(&ev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
               NOTE_DELETE | NOTE_RENAME | NOTE_WRITE | NOTE_EXTEND, 0, (void *)idx);
        (void)kevent(kq, &ev, 1, NULL, 0, NULL);
    }
    if ((size_t)st.st_size > kCritPinMaxFile) return 0;
    size_t map_len = round_up_page((size_t)st.st_size);
    if (g_pin_bytes + map_len > kCritPinCapBytes) return 0;
    void *addr = mmap(NULL, map_len, PROT_READ, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) return 0;
    if (mlock(addr, map_len) != 0) {
        fprintf(stderr, "erhai-wake-warm: mlock(%s, %zu) failed: %s\n",
                e->path, map_len, strerror(errno));
        (void)munmap(addr, map_len);
        return 0;
    }
    e->addr = addr;
    e->map_len = map_len;
    g_pin_bytes += map_len;
    return 1;
}

static void add_critical_pin(const char *path, int watch_vnode, int kq) {
    if (g_pin_count >= kMaxPins) return;
    struct pin_entry *e = &g_pins[g_pin_count];
    memset(e, 0, sizeof(*e));
    e->fd = -1;
    e->watch_vnode = watch_vnode;
    (void)snprintf(e->path, sizeof(e->path), "%s", path);
    int locked = pin_entry_open_and_lock(e, kq, g_pin_count);
    if (locked || e->fd >= 0) {
        ++g_pin_count;
    }
}

static void pin_critical_files(int kq) {
    for (size_t i = 0; i < sizeof(kCriticalFiles) / sizeof(kCriticalFiles[0]); ++i) {
        add_critical_pin(kCriticalFiles[i].path, kCriticalFiles[i].watch_vnode, kq);
    }
    glob_t g;
    memset(&g, 0, sizeof(g));
    if (glob("/Users/*/Library/Keychains/login.keychain-db", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; ++i) {
            add_critical_pin(g.gl_pathv[i], 1, kq);
        }
        globfree(&g);
    }
    size_t locked = 0;
    for (size_t i = 0; i < g_pin_count; ++i) {
        if (g_pins[i].addr) ++locked;
    }
    fprintf(stderr, "erhai-wake-warm: mlocked %zu/%zu critical file(s) (%zu KiB in shared UBC)\n",
            locked, g_pin_count, g_pin_bytes / 1024u);
    fflush(stderr);
}

static int is_dyld_data_file(const char *path) {
    size_t n = strlen(path);
    if (n > 4 && strcmp(path + n - 4, ".map") == 0) return 0;
    if (n > 6 && strcmp(path + n - 6, ".atlas") == 0) return 0;
    return 1;
}

static int is_dylddata_shard(const char *path) {
    size_t n = strlen(path);
    return (n > 9 && strcmp(path + n - 9, ".dylddata") == 0);
}

static void open_dyld_maps(void) {
    if (g_dyld_map_count > 0) return;
    static const char *const kGlobs[] = {
        "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e*",
        "/System/Library/dyld/dyld_shared_cache_arm64e*",
    };
    for (size_t gi = 0; gi < sizeof(kGlobs) / sizeof(kGlobs[0]); ++gi) {
        glob_t g;
        memset(&g, 0, sizeof(g));
        if (glob(kGlobs[gi], 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc && g_dyld_map_count < kMaxDyldMaps; ++i) {
                if (!is_dyld_data_file(g.gl_pathv[i])) continue;
                int fd = open(g.gl_pathv[i], O_RDONLY);
                if (fd < 0) continue;
                struct stat st;
                if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
                    close(fd);
                    continue;
                }
                size_t len = (size_t)st.st_size;
                void *addr = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
                close(fd);
                if (addr == MAP_FAILED) continue;
                size_t total_pages = (len + g_page_size - 1u) / g_page_size;
                uint8_t *bits = (uint8_t *)calloc((total_pages + 7u) / 8u, 1);
                if (!bits) {
                    (void)munmap(addr, len);
                    continue;
                }
                g_dyld_maps[g_dyld_map_count].fd = -1;
                g_dyld_maps[g_dyld_map_count].addr = addr;
                g_dyld_maps[g_dyld_map_count].map_len = len;
                g_dyld_maps[g_dyld_map_count].locked_bits = bits;
                g_dyld_maps[g_dyld_map_count].total_pages = total_pages;
                g_dyld_maps[g_dyld_map_count].is_dylddata = is_dylddata_shard(g.gl_pathv[i]);
                ++g_dyld_map_count;
            }
            globfree(&g);
            if (g_dyld_map_count > 0) break;
        }
    }
}

static size_t prefault_and_lock_dylddata(size_t cap) {
    if (!g_large_ram || g_dylddata_prefaulted) return 0;
    g_dylddata_prefaulted = 1;
    size_t added = 0;
    size_t shards = 0;
    volatile uint8_t sink = 0;
    int stop = 0;
    for (size_t mi = 0; mi < g_dyld_map_count && !stop; ++mi) {
        if (!g_dyld_maps[mi].is_dylddata) continue;
        ++shards;
        uint8_t *base = (uint8_t *)g_dyld_maps[mi].addr;
        uint8_t *bits = g_dyld_maps[mi].locked_bits;
        size_t total = g_dyld_maps[mi].map_len;
        for (size_t off = 0; off < total && !stop; off += kDyldPrefaultChunkBytes) {
            size_t chunk = total - off;
            if (chunk > kDyldPrefaultChunkBytes) chunk = kDyldPrefaultChunkBytes;
            if (added + chunk > kDyldDataPrefaultMaxBytes) {
                chunk = ((kDyldDataPrefaultMaxBytes - added) / g_page_size) * g_page_size;
                stop = 1;
            }
            if (g_dyld_bytes + chunk > cap) {
                chunk = ((cap - g_dyld_bytes) / g_page_size) * g_page_size;
                stop = 1;
            }
            if (chunk == 0) break;
            for (size_t p = 0; p < chunk; p += g_page_size) {
                sink ^= base[off + p];
            }
            if (mlock(base + off, chunk) == 0) {
                size_t pg_start = off / g_page_size;
                size_t pg_cnt = (chunk + g_page_size - 1u) / g_page_size;
                for (size_t k = 0; k < pg_cnt; ++k) {
                    size_t pk = pg_start + k;
                    if (pk < g_dyld_maps[mi].total_pages) {
                        bits[pk >> 3] |= (uint8_t)(1u << (pk & 7u));
                    }
                }
                g_dyld_bytes += chunk;
                added += chunk;
            } else if (errno == ENOMEM || errno == EAGAIN || errno == EPERM) {
                fprintf(stderr, "erhai-wake-warm: dylddata mlock stopped at %zu MiB: %s\n",
                        g_dyld_bytes / (1024u * 1024u), strerror(errno));
                stop = 1;
            } else {
                fprintf(stderr, "erhai-wake-warm: dylddata mlock chunk failed at off=%zu: %s\n",
                        off, strerror(errno));
            }
            usleep(5000);
        }
    }
    (void)sink;
    if (shards > 0) {
        fprintf(stderr, "erhai-wake-warm: dylddata prefault-mlock +%zu KiB across %zu shard(s)\n",
                added / 1024u, shards);
        fflush(stderr);
    }
    return added;
}

static size_t lock_dyld_pass(char *vec, size_t max_vec, int mask, size_t per_shard_cap,
                             size_t total_cap, int *out_stop) {
    size_t added = 0;
    for (size_t mi = 0; mi < g_dyld_map_count && !(*out_stop); ++mi) {
        uint8_t *base = (uint8_t *)g_dyld_maps[mi].addr;
        uint8_t *bits = g_dyld_maps[mi].locked_bits;
        size_t total = g_dyld_maps[mi].map_len;
        size_t shard_added = 0;
        for (size_t off = 0; off < total && !(*out_stop) && shard_added < per_shard_cap; off += kDyldWindowBytes) {
            size_t win = total - off;
            if (win > kDyldWindowBytes) win = kDyldWindowBytes;
            size_t npages = (win + g_page_size - 1u) / g_page_size;
            if (npages > max_vec) npages = max_vec;
            size_t base_pg = off / g_page_size;
            if (mincore(base + off, win, vec) != 0) continue;
            size_t i = 0;
            while (i < npages && !(*out_stop) && shard_added < per_shard_cap) {
                size_t pg_i = base_pg + i;
                int active = ((vec[i] & mask) != 0) &&
                             ((bits[pg_i >> 3] & (1u << (pg_i & 7u))) == 0);
                if (!active) {
                    ++i;
                    continue;
                }
                size_t j = i + 1u;
                while (j < npages) {
                    size_t pg_j = base_pg + j;
                    int next_active = ((vec[j] & mask) != 0) &&
                                      ((bits[pg_j >> 3] & (1u << (pg_j & 7u))) == 0);
                    if (!next_active) break;
                    ++j;
                }
                size_t run_off = off + i * g_page_size;
                size_t run_len = (j - i) * g_page_size;
                if (run_off + run_len > total) {
                    run_len = total - run_off;
                }
                if (shard_added + run_len > per_shard_cap) {
                    run_len = ((per_shard_cap - shard_added) / g_page_size) * g_page_size;
                }
                if (g_dyld_bytes + run_len > total_cap) {
                    run_len = ((total_cap - g_dyld_bytes) / g_page_size) * g_page_size;
                    *out_stop = 1;
                }
                if (run_len > 0) {
                    if (mlock(base + run_off, run_len) == 0) {
                        size_t locked_pgs = (run_len + g_page_size - 1u) / g_page_size;
                        for (size_t k = 0; k < locked_pgs; ++k) {
                            size_t pk = pg_i + k;
                            if (pk < g_dyld_maps[mi].total_pages) {
                                bits[pk >> 3] |= (uint8_t)(1u << (pk & 7u));
                            }
                        }
                        g_dyld_bytes += run_len;
                        added += run_len;
                        shard_added += run_len;
                    } else if (errno == ENOMEM || errno == EAGAIN || errno == EPERM) {
                        fprintf(stderr, "erhai-wake-warm: dyld mlock stopped at %zu MiB: %s\n",
                                g_dyld_bytes / (1024u * 1024u), strerror(errno));
                        *out_stop = 1;
                    }
                }
                i = j;
            }
        }
    }
    return added;
}

static void lock_active_dyld_pages(size_t cap) {
    open_dyld_maps();
    if (g_dyld_map_count == 0 || g_dyld_bytes >= cap) return;
    (void)prefault_and_lock_dylddata(cap);
    if (g_dyld_bytes >= cap) return;
    size_t max_vec = kDyldWindowBytes / g_page_size;
    char *vec = (char *)malloc(max_vec);
    if (!vec) return;
    size_t added = 0;
    int stop = 0;
    added += lock_dyld_pass(vec, max_vec, MINCORE_REFERENCED_OTHER, kDyldPass1ShardCap, cap, &stop);
    if (!stop) added += lock_dyld_pass(vec, max_vec, MINCORE_REFERENCED_OTHER, cap, cap, &stop);
    if (!stop) added += lock_dyld_pass(vec, max_vec, MINCORE_INCORE, cap, cap, &stop);
    free(vec);
    fprintf(stderr, "erhai-wake-warm: dyld mincore-mlock +%zu KiB (total %zu/%zu MiB across %zu map(s))\n",
            added / 1024u, g_dyld_bytes / (1024u * 1024u), cap / (1024u * 1024u), g_dyld_map_count);
    fflush(stderr);
}

static void release_all_pins(void) {
    for (size_t i = 0; i < g_pin_count; ++i) {
        unpin_entry(&g_pins[i]);
    }
    g_pin_count = 0;
    for (size_t i = 0; i < g_dyld_map_count; ++i) {
        if (g_dyld_maps[i].addr && g_dyld_maps[i].map_len > 0) {
            (void)munlock(g_dyld_maps[i].addr, g_dyld_maps[i].map_len);
            (void)munmap(g_dyld_maps[i].addr, g_dyld_maps[i].map_len);
        }
        if (g_dyld_maps[i].locked_bits) {
            free(g_dyld_maps[i].locked_bits);
            g_dyld_maps[i].locked_bits = NULL;
        }
        if (g_dyld_maps[i].fd >= 0) close(g_dyld_maps[i].fd);
    }
    g_dyld_map_count = 0;
    g_dyld_bytes = 0;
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
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)ranges, (CFIndex)(n * sizeof(*ranges)));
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
        fprintf(stderr, "erhai-wake-warm: setProperties failed: 0x%x\n", kr);
        return -1;
    }
    return 1;
}

static void collect_l2p_for_path(const char *path, uint64_t apfs_base,
                                 struct hot_range *out, size_t *out_n,
                                 size_t *out_bytes, int *logged) {
#ifdef F_LOG2PHYS_EXT
    if (*out_n >= kL2pMaxRanges || *out_bytes >= kL2pMaxBytes) return;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (st.st_flags & UF_COMPRESSED) != 0) {
        close(fd);
        return;
    }
    uint64_t fsize = (uint64_t)st.st_size;
    if (fsize > kCritPinMaxFile) fsize = kCritPinMaxFile;
    uint64_t off = 0;
    while (off < fsize && *out_n < kL2pMaxRanges && *out_bytes < kL2pMaxBytes) {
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
            if (*out_bytes + aligned_len > kL2pMaxBytes) {
                aligned_len = ((kL2pMaxBytes - *out_bytes) / kCachePageBytes) * kCachePageBytes;
            }
            if (aligned_len >= kCachePageBytes) {
                out[*out_n].block = abs_byte / kSectorBytes;
                out[*out_n].count = (uint32_t)(aligned_len / kSectorBytes);
                out[*out_n].pad = 0;
                if (*logged < 3) {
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
    (void)path; (void)apfs_base; (void)out; (void)out_n; (void)out_bytes; (void)logged;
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
    for (size_t i = 0; i < sizeof(kCriticalFiles) / sizeof(kCriticalFiles[0]); ++i) {
        collect_l2p_for_path(kCriticalFiles[i].path, apfs_base, ranges, &n, &bytes, &logged);
    }
    glob_t g;
    memset(&g, 0, sizeof(g));
    if (glob("/Users/*/Library/Keychains/login.keychain-db", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; ++i) {
            collect_l2p_for_path(g.gl_pathv[i], apfs_base, ranges, &n, &bytes, &logged);
        }
        globfree(&g);
    }
    if (n > 0 && submit_warm_ranges(svc, ranges, n) > 0) {
        fprintf(stderr, "erhai-wake-warm: l2p-warmed %zu range(s) (%zu KiB, apfsBase=%llu)\n",
                n, bytes / 1024u, (unsigned long long)apfs_base);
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

static size_t align_and_merge_warm_ranges(struct hot_range *buf, size_t n, uint64_t total_blocks) {
    if (n == 0) return 0;
    uint64_t est_bytes = 0;
    for (size_t i = 0; i < n; ++i) {
        if (buf[i].count == 0) continue;
        uint64_t lo = buf[i].block & ~(kWarmAlignSectors - 1u);
        uint64_t end = buf[i].block + buf[i].count;
        if (end < buf[i].block) continue;
        uint64_t hi = (end + kWarmAlignSectors - 1u) & ~(kWarmAlignSectors - 1u);
        if (hi < end) hi = end;
        if (total_blocks > 0 && hi > total_blocks) hi = total_blocks & ~7ull;
        if (hi <= lo) continue;
        uint64_t span = hi - lo;
        if (span > UINT32_MAX) continue;
        if (est_bytes + span * kSectorBytes > kWarmExpandMaxBytes) break;
        est_bytes += span * kSectorBytes;
        buf[i].block = lo;
        buf[i].count = (uint32_t)span;
        buf[i].pad = 0;
    }
    qsort(buf, n, sizeof(*buf), cmp_hot_range);
    size_t out = 0;
    for (size_t i = 0; i < n; ++i) {
        if (buf[i].count == 0) continue;
        if (out > 0) {
            uint64_t prev_end = buf[out - 1u].block + buf[out - 1u].count;
            uint64_t cur_end = buf[i].block + buf[i].count;
            if (buf[i].block <= prev_end && cur_end >= buf[i].block &&
                (cur_end > prev_end ? (cur_end - buf[out - 1u].block) : buf[out - 1u].count) <= 256u * 8u) {
                if (cur_end > prev_end) {
                    buf[out - 1u].count = (uint32_t)(cur_end - buf[out - 1u].block);
                }
                continue;
            }
        }
        buf[out++] = buf[i];
    }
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
    size_t send_n = (total_blocks > 0) ? align_and_merge_warm_ranges(buf, hdr.range_count, total_blocks)
                                       : (size_t)hdr.range_count;
    int rc = submit_warm_ranges(svc, buf, send_n);
    free(buf);
    if (rc > 0) {
        fprintf(stderr, "erhai-wake-warm: warmed %u -> %zu aligned range(s) (%zu B, build=%.31s)\n",
                hdr.range_count, send_n, payload_len, os_build);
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
    long ps = sysconf(_SC_PAGESIZE);
    if (ps >= 4096 && (ps & (ps - 1)) == 0) g_page_size = (size_t)ps;
    char os_build[32];
    uint8_t vol_uuid[16];
    get_os_build(os_build);
    get_root_vol_uuid(vol_uuid);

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

    detect_ram_budget();
    raise_memlock_limit();
    const size_t boot_dyld_cap = (g_dyld_cap_bytes > kDyldPhase2ReserveBytes)
                                     ? (g_dyld_cap_bytes - kDyldPhase2ReserveBytes)
                                     : g_dyld_cap_bytes;
    int kq = kqueue();
    pin_critical_files(kq);
    lock_active_dyld_pages(boot_dyld_cap);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_resample_signal;
    (void)sigaction(SIGUSR1, &sa, NULL);

    uint64_t last_gen = read_hot_gen(svc);
    int ticks = 0;
    while (!g_stop) {
        struct kevent ev;
        struct timespec ts = { 20, 0 };
        int nev = (kq >= 0) ? kevent(kq, NULL, 0, &ev, 1, &ts) : (sleep(20), 0);
        if (nev > 0 && ev.filter == EVFILT_VNODE) {
            size_t idx = (size_t)(uintptr_t)ev.udata;
            if (idx < g_pin_count && g_pins[idx].watch_vnode) {
                (void)pin_entry_open_and_lock(&g_pins[idx], kq, idx);
                fprintf(stderr, "erhai-wake-warm: reloaded modified pinned file %s\n", g_pins[idx].path);
                fflush(stderr);
            }
            continue;
        }
        if (g_resample) {
            g_resample = 0;
            lock_active_dyld_pages(g_dyld_cap_bytes);
        }
        ++ticks;
        /* Sample newly touched dyld pages once more ~60 s after launch using phase-2 reserve. */
        if (ticks == 3 && g_dyld_bytes < g_dyld_cap_bytes) {
            lock_active_dyld_pages(g_dyld_cap_bytes);
        }
        uint64_t gen = read_hot_gen(svc);
        if (gen > last_gen) {
            if (save_to_file(svc, kStatePath, kStateTmp, os_build, vol_uuid) > 0) last_gen = gen;
        }
    }
    if (read_hot_gen(svc) > last_gen) {
        (void)save_to_file(svc, kStatePath, kStateTmp, os_build, vol_uuid);
    }
    release_all_pins();
    if (kq >= 0) close(kq);
    IOObjectRelease(svc);
    return 0;
}
