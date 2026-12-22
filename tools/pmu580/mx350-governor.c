/*
 * mx350-governor.c - Safe NAFLL-only dynamic GPC2CLK auto-governor for PascalGPU V6.11.
 *
 * NEVER touches MCLK (zero FB_PAUSE, zero BAR1 conflict, zero screen corruption).
 * Polls PG106AccelStats (flips, ram_wait_us, ram_copy_us) and PascalGPU PS-temp-c
 * every 500 ms via direct IOKit reads (<0.1% CPU) and scales GPC2CLK smoothly via
 * 580 PMU NAFLL (selector 18, op 4):
 *   Tier 0 (Idle / Cool / Temp >= 78 C): GPC2CLK  810 MHz
 *   Tier 1 (Desktop / Light-Medium):     GPC2CLK 1190 MHz
 *   Tier 2 (Heavy load, Temp < 74 C):    GPC2CLK 1442.8 MHz
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static bool cf_num_u64(CFTypeRef ref, uint64_t *out) {
    if (!ref || CFGetTypeID(ref) != CFNumberGetTypeID()) return false;
    int64_t v = 0;
    if (!CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &v)) return false;
    *out = (uint64_t)v;
    return true;
}

static bool read_accel_stats(io_service_t accel, uint64_t *flips, uint64_t *wait_us) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(accel, CFSTR("PG106AccelStats"), kCFAllocatorDefault, 0);
    if (!prop) return false;
    bool ok = false;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFDictionaryRef dict = (CFDictionaryRef)prop;
        uint64_t fl = 0, rw = 0, rc = 0;
        if (cf_num_u64(CFDictionaryGetValue(dict, CFSTR("flips")), &fl)) {
            cf_num_u64(CFDictionaryGetValue(dict, CFSTR("ram_wait_us")), &rw);
            cf_num_u64(CFDictionaryGetValue(dict, CFSTR("ram_copy_us")), &rc);
            *flips = fl;
            *wait_us = rw + rc;
            ok = true;
        }
    }
    CFRelease(prop);
    return ok;
}

static uint32_t read_temp_c(io_service_t gpu) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(gpu, CFSTR("PS-temp-c"), kCFAllocatorDefault, 0);
    uint64_t t = 50;
    if (prop) { cf_num_u64(prop, &t); CFRelease(prop); }
    return (uint32_t)t;
}

static bool call_op(io_connect_t conn, uint64_t op, uint64_t arg, uint64_t out[4]) {
    uint64_t in[2] = { op, arg };
    uint32_t cnt = 4;
    return IOConnectCallScalarMethod(conn, 18, in, 2, out, &cnt) == KERN_SUCCESS;
}

int main(int argc, char **argv) {
    bool verbose = (argc > 1 && !strcmp(argv[1], "-v"));
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    io_service_t gpu = IO_OBJECT_NULL, accel = IO_OBJECT_NULL;
    for (int i = 0; i < 60 && !g_stop; i++) {
        if (!gpu)   gpu   = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PascalGPU"));
        if (!accel) accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PG106Accel"));
        if (gpu && accel) break;
        usleep(500000);
    }
    if (!gpu) { fprintf(stderr, "mx350-governor: PascalGPU not found\n"); return 1; }

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), 0, &conn);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "mx350-governor: IOServiceOpen failed: 0x%x (need root)\n", kr);
        IOObjectRelease(gpu);
        if (accel) IOObjectRelease(accel);
        return 1;
    }

    // Kill switch: touch /var/db/mx350-governor-off
    if (access("/var/db/mx350-governor-off", F_OK) == 0) return 0;

    const uint32_t kGpc2Tier[3] = { 810000, 1190000, 1594687 };
    int curTier = -1;
    uint64_t out[4] = {0};

    uint64_t prevFlips = 0, prevWait = 0;
    bool havePrev = accel && read_accel_stats(accel, &prevFlips, &prevWait);
    int highTicks = 0, idleTicks = 0;

    while (!g_stop) {
        usleep(500000);
        if (g_stop) break;

        uint64_t flips = prevFlips, waitUs = prevWait;
        bool ok = accel && read_accel_stats(accel, &flips, &waitUs);
        uint32_t tempC = read_temp_c(gpu);

        double fps = 0.0, busyPct = 0.0;
        if (ok && havePrev && flips >= prevFlips && waitUs >= prevWait) {
            fps = (double)(flips - prevFlips) * 2.0;
            busyPct = (double)(waitUs - prevWait) / 5000.0;
        }
        prevFlips = flips; prevWait = waitUs; havePrev = ok;

        int wantTier = curTier < 0 ? 1 : curTier;
        if (tempC >= 78) {
            wantTier = 0; highTicks = 0;
        } else if (busyPct >= 25.0 || fps >= 35.0) {
            highTicks++; idleTicks = 0;
            if (highTicks >= 1 && tempC < 74) wantTier = 2;
        } else if (busyPct >= 5.0 || fps >= 6.0) {
            highTicks = 0; idleTicks = 0;
            wantTier = 1;
        } else {
            highTicks = 0;
            if (++idleTicks >= 8) { wantTier = 0; idleTicks = 0; }
        }

        if (wantTier != curTier) {
            if (call_op(conn, 4, kGpc2Tier[wantTier], out)) {
                if (verbose) {
                    printf("mx350-governor: GPC2 Tier %d->%d (%u kHz, fps=%.1f, busy=%.1f%%, T=%uC)\n",
                           curTier, wantTier, kGpc2Tier[wantTier], fps, busyPct, tempC);
                    fflush(stdout);
                }
                curTier = wantTier;
            }
        }
    }

    IOServiceClose(conn);
    IOObjectRelease(gpu);
    if (accel) IOObjectRelease(accel);
    return 0;
}
