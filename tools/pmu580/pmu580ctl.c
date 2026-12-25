/*
 * SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver)
 *
 * pmu580ctl.c - Admin CLI for PascalGPU V6.6b PMU 580 LS RTOS (selectors 2, 4, 18).
 *
 * Usage:
 *   sudo pmu580ctl status            # Refresh & print VIN/NAFLL telemetry
 *   sudo pmu580ctl fw-upload <file>  # Upload a whitelisted firmware file (selector 2)
 *   sudo pmu580ctl wpr-upload <file> # Upload a verified WPR blob (selector 4)
 *   sudo pmu580ctl boot              # Boot PMU 580 LS RTOS (T3)
 *   sudo pmu580ctl init-wpr          # Send ACR INIT_WPR_REGION RPC (T4a)
 *   sudo pmu580ctl nafll-init        # Upload VOLT/CLK board objects & verify LUT (T6)
 *   sudo pmu580ctl lock <gpc2_khz>   # VF_CHANGE_INJECT (600000..2936250 kHz) (T7/T8)
 *   sudo pmu580ctl restore-preos     # Fail-closed restore VBIOS PRE_OS
 */
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    fprintf(stderr, "Usage: %s <status|fw-upload <file>|wpr-upload <file>|boot|init-wpr|nafll-init|volt [uV]|mclk [mhz]|restore-preos|lock <gpc2_khz>>\n", p);
}

static uint8_t *read_all(const char *path, size_t *out_len) {
    static const size_t kMaxFwBytes = 16u * 1024u * 1024u;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) { perror(path); return NULL; }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > kMaxFwBytes) {
        fprintf(stderr, "pmu580ctl: invalid firmware file %s (regular file 1..%zu B required)\n", path, kMaxFwBytes);
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) { close(fd); return NULL; }
    size_t got = 0;
    while (got < sz) {
        ssize_t n = read(fd, buf + got, sz - got);
        if (n <= 0) { free(buf); close(fd); return NULL; }
        got += (size_t)n;
    }
    close(fd);
    *out_len = sz;
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 2; }

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PascalGPU"));
    if (!svc) { fprintf(stderr, "pmu580ctl: PascalGPU service not found\n"); return 1; }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "pmu580ctl: IOServiceOpen failed: 0x%x (run with sudo)\n", kr); return 1; }

    if (!strcmp(argv[1], "fw-upload") && argc >= 3) {
        size_t len = 0;
        uint8_t *buf = read_all(argv[2], &len);
        if (!buf) { IOServiceClose(conn); return 1; }
        uint64_t out[2] = { 0, 0 }; uint32_t outCnt = 2;
        kr = IOConnectCallMethod(conn, 2, NULL, 0, buf, len, out, &outCnt, NULL, NULL);
        free(buf); IOServiceClose(conn);
        printf("fw-upload %s (%zu B): kr=0x%x slot=%llu bytes=%llu\n",
               argv[2], len, (unsigned)kr, (unsigned long long)out[0], (unsigned long long)out[1]);
        return kr == KERN_SUCCESS ? 0 : 1;
    }

    if (!strcmp(argv[1], "wpr-upload") && argc >= 3) {
        size_t len = 0;
        uint8_t *buf = read_all(argv[2], &len);
        if (!buf) { IOServiceClose(conn); return 1; }
        uint64_t out[1] = { 0 }; uint32_t outCnt = 1;
        kr = IOConnectCallMethod(conn, 4, NULL, 0, buf, len, out, &outCnt, NULL, NULL);
        free(buf); IOServiceClose(conn);
        printf("wpr-upload %s (%zu B): kr=0x%x bytes=%llu\n",
               argv[2], len, (unsigned)kr, (unsigned long long)out[0]);
        return kr == KERN_SUCCESS ? 0 : 1;
    }

    uint64_t op = 0, arg = 0;
    if (!strcmp(argv[1], "status")) op = 0;
    else if (!strcmp(argv[1], "boot")) op = 1;
    else if (!strcmp(argv[1], "init-wpr")) op = 2;
    else if (!strcmp(argv[1], "restore-preos")) op = 3;
    else if (!strcmp(argv[1], "lock") && argc >= 3) { op = 4; if (!parse_u64(argv[2], &arg)) { IOServiceClose(conn); fprintf(stderr, "invalid gpc2_khz: %s\n", argv[2]); return 2; } }
    else if (!strcmp(argv[1], "nafll-init")) op = 5;
    else if (!strcmp(argv[1], "volt")) { op = 6; if (argc >= 3 && !parse_u64(argv[2], &arg)) { IOServiceClose(conn); fprintf(stderr, "invalid uV: %s\n", argv[2]); return 2; } }
    else if (!strcmp(argv[1], "mclk")) { op = 7; if (argc >= 3 && !parse_u64(argv[2], &arg)) { IOServiceClose(conn); fprintf(stderr, "invalid mhz: %s\n", argv[2]); return 2; } }
    else { IOServiceClose(conn); usage(argv[0]); return 2; }

    uint64_t in[2] = { op, arg };
    uint64_t out[4] = { 0, 0, 0, 0 };
    uint32_t outCnt = 4;
    kr = IOConnectCallScalarMethod(conn, 18, in, 2, out, &outCnt);
    IOServiceClose(conn);
    printf("op=%llu arg=%llu kr=0x%x out=[0x%llx, 0x%llx, 0x%llx, 0x%llx]\n",
           (unsigned long long)op, (unsigned long long)arg, (unsigned)kr,
           (unsigned long long)out[0], (unsigned long long)out[1],
           (unsigned long long)out[2], (unsigned long long)out[3]);
    return kr == KERN_SUCCESS ? 0 : 1;
}
