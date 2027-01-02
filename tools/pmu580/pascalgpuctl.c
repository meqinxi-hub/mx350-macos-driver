/*
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * pascalgpuctl.c - minimal replacement for the unstaged pascalctl / pascalgpuctl
 * utility used by tools/pmu580/mx350-prepare-vulkan.
 *
 * Implements the PascalGPUUserClient legacy selectors directly:
 *   0 status, 2 fw-upload, 3 reset, 4 wpr-upload, 5 acr-cfg.
 * Built on the Mac with:
 *   clang -O2 -Wall -Wextra -framework IOKit -framework CoreFoundation \
 *         -o pascalgpuctl pascalgpuctl.c
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <IOKit/IOKitLib.h>

#define DEFAULT_FW_DIR "/usr/local/share/pascalgpu/fw"
#define DEFAULT_WPR    "/usr/local/share/pascalgpu/wpr.bin"
#define FALLBACK_WPR   "/usr/local/share/pascalgpu/fw580/wpr_580_pmu.bin"

static bool parse_u64(const char *s, uint64_t *out) {
    if (!s || !*s || s[0] == '-') return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') return false;
    *out = (uint64_t)v;
    return true;
}

static void usage(const char *p) {
    fprintf(stderr,
        "Usage: %s <status|reset|fw <file>|fw-tutti [dir]|wpr [file]|acr-cfg <0..0x3ff>>\n", p);
}

static uint8_t *read_all(const char *path, size_t *out_len) {
    static const size_t kMaxFwBytes = 16u * 1024u * 1024u;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > kMaxFwBytes) {
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) { close(fd); errno = ENOMEM; return NULL; }
    size_t got = 0;
    while (got < sz) {
        ssize_t n = read(fd, buf + got, sz - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(buf); close(fd); errno = EIO; return NULL; }
        got += (size_t)n;
    }
    close(fd);
    *out_len = sz;
    return buf;
}

static io_connect_t open_gpu(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("PascalGPU"));
    if (!svc) { fprintf(stderr, "pascalgpuctl: PascalGPU service not found\n"); return IO_OBJECT_NULL; }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "pascalgpuctl: IOServiceOpen failed: 0x%x (run with sudo)\n", kr);
        return IO_OBJECT_NULL;
    }
    return conn;
}

static int upload_one(io_connect_t conn, const char *path, bool verbose) {
    size_t len = 0;
    uint8_t *buf = read_all(path, &len);
    if (!buf) {
        if (verbose) fprintf(stderr, "fw %s: %s\n", path, strerror(errno));
        return -1;
    }
    uint64_t out[2] = { 0, 0 };
    uint32_t outCnt = 2;
    kern_return_t kr = IOConnectCallMethod(conn, 2, NULL, 0, buf, len,
                                           out, &outCnt, NULL, NULL);
    if (verbose || kr != KERN_SUCCESS)
        printf("fw %s (%zu B): kr=0x%x slot=%llu bytes=%llu\n", path, len, (unsigned)kr,
               (unsigned long long)out[0], (unsigned long long)out[1]);
    free(buf);
    return kr == KERN_SUCCESS ? 0 : -1;
}

static int walk_fw_dir(io_connect_t conn, const char *dir, int depth, int *ok, int *bad, int *total) {
    if (depth > 8) { fprintf(stderr, "fw-tutti: directory too deep: %s\n", dir); (*bad)++; return -1; }
    DIR *d = opendir(dir);
    if (!d) { fprintf(stderr, "fw-tutti: cannot open %s: %s\n", dir, strerror(errno)); (*bad)++; return -1; }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char path[PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >= (int)sizeof path) {
            fprintf(stderr, "fw-tutti: path too long under %s\n", dir); (*bad)++; continue;
        }
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            walk_fw_dir(conn, path, depth + 1, ok, bad, total);
        } else if (S_ISREG(st.st_mode)) {
            (*total)++;
            if (upload_one(conn, path, false) == 0) (*ok)++;
            else { (*bad)++; printf("fw-tutti: rejected %s\n", path); }
        }
    }
    closedir(d);
    return 0;
}

static int fw_tutti(io_connect_t conn, const char *dir) {
    int ok = 0, bad = 0, total = 0;
    walk_fw_dir(conn, dir, 0, &ok, &bad, &total);
    printf("fw-tutti %s: files=%d accepted=%d failed=%d\n", dir, total, ok, bad);
    return (bad == 0 && ok >= 31) ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 2; }
    io_connect_t conn = open_gpu();
    if (conn == IO_OBJECT_NULL) return 1;
    int rc = 1;

    if (!strcmp(argv[1], "fw") && argc >= 3) {
        rc = upload_one(conn, argv[2], true) == 0 ? 0 : 1;
    } else if (!strcmp(argv[1], "fw-tutti")) {
        rc = fw_tutti(conn, argc >= 3 ? argv[2] : DEFAULT_FW_DIR);
    } else if (!strcmp(argv[1], "wpr")) {
        const char *path = argc >= 3 ? argv[2] : DEFAULT_WPR;
        if (argc < 3 && access(path, R_OK) != 0) path = FALLBACK_WPR;
        size_t len = 0;
        uint8_t *buf = read_all(path, &len);
        if (!buf) {
            fprintf(stderr, "wpr: cannot read %s: %s\n", path, strerror(errno));
            rc = 1;
        } else {
            uint64_t out[1] = { 0 };
            uint32_t outCnt = 1;
            kern_return_t kr = IOConnectCallMethod(conn, 4, NULL, 0, buf, len,
                                                   out, &outCnt, NULL, NULL);
            printf("wpr %s (%zu B): kr=0x%x bytes=%llu\n", path, len, (unsigned)kr,
                   (unsigned long long)out[0]);
            free(buf);
            rc = kr == KERN_SUCCESS ? 0 : 1;
        }
    } else if (!strcmp(argv[1], "acr-cfg") && argc >= 3) {
        uint64_t v = 0;
        if (!parse_u64(argv[2], &v) || (v & ~0x3ffull)) {
            fprintf(stderr, "acr-cfg: invalid flag (0..0x3ff): %s\n", argv[2]);
            rc = 2;
        } else {
            uint64_t in[1] = { v }, out[1] = { 0 };
            uint32_t outCnt = 1;
            kern_return_t kr = IOConnectCallScalarMethod(conn, 5, in, 1, out, &outCnt);
            printf("acr-cfg 0x%llx: kr=0x%x in-use=0x%llx\n",
                   (unsigned long long)v, (unsigned)kr, (unsigned long long)out[0]);
            rc = kr == KERN_SUCCESS ? 0 : 1;
        }
    } else if (!strcmp(argv[1], "status")) {
        uint64_t out[7] = { 0 };
        uint32_t outCnt = 7;
        kern_return_t kr = IOConnectCallScalarMethod(conn, 0, NULL, 0, out, &outCnt);
        printf("status: kr=0x%x", (unsigned)kr);
        for (uint32_t i = 0; i < outCnt && i < 7; i++) printf(" [%u]=0x%llx", i, (unsigned long long)out[i]);
        printf("\n");
        rc = kr == KERN_SUCCESS ? 0 : 1;
    } else if (!strcmp(argv[1], "reset")) {
        uint64_t out[1] = { 0 };
        uint32_t outCnt = 1;
        kern_return_t kr = IOConnectCallScalarMethod(conn, 3, NULL, 0, out, &outCnt);
        printf("reset: kr=0x%x count=%llu\n", (unsigned)kr, (unsigned long long)out[0]);
        rc = kr == KERN_SUCCESS ? 0 : 1;
    } else {
        usage(argv[0]);
        rc = 2;
    }
    IOServiceClose(conn);
    return rc;
}
