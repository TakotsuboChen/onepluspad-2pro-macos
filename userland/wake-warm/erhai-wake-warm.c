// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal root LaunchDaemon that persists ErhaiUsbDiskProxy's WakeHotRanges
// across reboots and replays them via WakePinWarm on boot so even W1 hits
// PinPool. Exits 0 quietly when ErhaiUsbDiskProxy is not present.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *kStatePath = "/var/db/erhai-wake-hot.bin";
static const char *kStateTmp  = "/var/db/erhai-wake-hot.bin.tmp";
static const size_t kMaxBytes = 4096u * 16u;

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

static int warm_from_file(io_service_t svc, const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || (size_t)st.st_size > kMaxBytes || (st.st_size % 16) != 0) {
        close(fd);
        return -1;
    }
    size_t len = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(len);
    if (!buf) { close(fd); return -1; }
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n <= 0) { free(buf); close(fd); return -1; }
        got += (size_t)n;
    }
    close(fd);

    CFDataRef data = CFDataCreate(kCFAllocatorDefault, buf, (CFIndex)len);
    free(buf);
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
    fprintf(stderr, "erhai-wake-warm: warmed %zu ranges (%zu B)\n", len / 16u, len);
    fflush(stderr);
    return 1;
}

static int save_to_file(io_service_t svc, const char *path, const char *tmp_path) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("WakeHotRanges"), kCFAllocatorDefault, 0);
    if (!prop) return 0;
    int rc = 0;
    if (CFGetTypeID(prop) == CFDataGetTypeID()) {
        CFDataRef data = (CFDataRef)prop;
        CFIndex len = CFDataGetLength(data);
        if (len > 0 && (size_t)len <= kMaxBytes && (len % 16) == 0) {
            int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                const uint8_t *ptr = CFDataGetBytePtr(data);
                size_t wrote = 0;
                while (wrote < (size_t)len) {
                    ssize_t n = write(fd, ptr + wrote, (size_t)len - wrote);
                    if (n <= 0) break;
                    wrote += (size_t)n;
                }
                if (wrote == (size_t)len && fsync(fd) == 0) {
                    close(fd);
                    if (rename(tmp_path, path) == 0) {
                        fprintf(stderr, "erhai-wake-warm: saved %ld ranges (%ld B)\n", (long)(len / 16), (long)len);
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
    io_service_t svc = find_proxy(do_save_only ? 5 : 30);
    if (svc == MACH_PORT_NULL) {
        return 0;
    }
    if (do_save_only) {
        int rc = save_to_file(svc, kStatePath, kStateTmp);
        IOObjectRelease(svc);
        return rc >= 0 ? 0 : 1;
    }
    (void)warm_from_file(svc, kStatePath);
    if (do_warm_only) {
        IOObjectRelease(svc);
        return 0;
    }
    uint64_t last_gen = read_hot_gen(svc);
    for (;;) {
        sleep(20);
        uint64_t gen = read_hot_gen(svc);
        if (gen > last_gen) {
            if (save_to_file(svc, kStatePath, kStateTmp) > 0) last_gen = gen;
        }
    }
}
