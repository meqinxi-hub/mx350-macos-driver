/*
 * pmu580ctl.c - Admin CLI for PascalGPU V6.6b PMU 580 LS RTOS (selectors 2, 4, 18).
 *
 * Usage:
 *   sudo pmu580ctl status            # Refresh & print VIN/NAFLL telemetry
 *   sudo pmu580ctl fw-upload <file>  # Upload a whitelisted firmware file (selector 2)
 *   sudo pmu580ctl wpr-upload <file> # Upload a verified WPR blob (selector 4)
 *   sudo pmu580ctl boot              # Boot PMU 580 LS RTOS (T3)
 *   sudo pmu580ctl init-wpr          # Send ACR INIT_WPR_REGION RPC (T4a)
 *   sudo pmu580ctl nafll-init        # Upload VOLT/CLK board objects & verify LUT (T6)
 *   sudo pmu580ctl lock <gpc2_khz>   # VF_CHANGE_INJECT (600000..1468125 kHz) (T7/T8)
 *   sudo pmu580ctl restore-preos     # Fail-closed restore VBIOS PRE_OS
 */
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *p) {
    fprintf(stderr, "Usage: %s <status|fw-upload <file>|wpr-upload <file>|boot|init-wpr|nafll-init|volt [uV]|mclk [mhz]|restore-preos|lock <gpc2_khz>>\n", p);
}

static uint8_t *read_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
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
    else if (!strcmp(argv[1], "lock") && argc >= 3) { op = 4; arg = strtoull(argv[2], NULL, 0); }
    else if (!strcmp(argv[1], "nafll-init")) op = 5;
    else if (!strcmp(argv[1], "volt")) { op = 6; arg = (argc >= 3) ? strtoull(argv[2], NULL, 0) : 0; }
    else if (!strcmp(argv[1], "mclk")) { op = 7; arg = (argc >= 3) ? strtoull(argv[2], NULL, 0) : 0; }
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
