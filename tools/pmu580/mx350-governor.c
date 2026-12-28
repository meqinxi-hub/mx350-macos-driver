/*
 * SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver)
 *
 * mx350-governor.c - Safe NAFLL-only dynamic GPC2CLK auto-governor for PascalGPU V6.11f+.
 *
 * NEVER touches MCLK (zero FB_PAUSE, zero BAR1 conflict, zero screen corruption).
 * Polls PG106AccelStats (flips, ram_wait_us, ram_copy_us) and PascalGPU PS-temp-c
 * every 1000 ms via direct IOKit reads (<0.1% CPU), computes true rates over the
 * actual elapsed interval between PG106AccelStats refreshes (2000 ms kernel cadence,
 * avoiding 4x inflation/ping-pong), and scales GPC2CLK smoothly via 580 PMU NAFLL:
 *   Tier 0 (Idle / Cool / Temp >= 82 C):       GPC2CLK  810.0 MHz ( 405 MHz GPCCLK, 800 mV)
 *   Tier 1 (Desktop / Light / 78-81 C):        GPC2CLK 1594.7 MHz ( 797 MHz GPCCLK, 800 mV)
 *   Tier 2 (Active 3D / Medium / 75-77 C):     GPC2CLK 2200.0 MHz (1100 MHz GPCCLK, 900 mV)
 *   Tier 3 (Heavy Load / 72-74 C):             GPC2CLK 2600.0 MHz (1300 MHz GPCCLK, 975 mV)
 *   Tier 4 (Peak Boost / Temp < 72 C):         GPC2CLK 2936.0 MHz (1468 MHz GPCCLK, 1025 mV)
 *
 * Kill switch: touch /var/db/mx350-governor-off
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <sys/sysctl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static bool kill_switch_active(void) {
    return access("/var/db/mx350-governor-off", F_OK) == 0;
}

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

static uint64_t uptime_sec(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000ull;
}

static bool cf_num_u64(CFTypeRef ref, uint64_t *out) {
    if (!ref || CFGetTypeID(ref) != CFNumberGetTypeID()) return false;
    int64_t v = 0;
    if (!CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &v)) return false;
    *out = (uint64_t)v;
    return true;
}

static bool prop_is_yes(io_service_t svc, CFStringRef key) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!prop) return false;
    bool yes = (CFGetTypeID(prop) == CFStringGetTypeID()) &&
               (CFStringCompare((CFStringRef)prop, CFSTR("Yes"), 0) == kCFCompareEqualTo);
    CFRelease(prop);
    return yes;
}

static bool read_accel_stats(io_service_t accel, uint64_t *flips, uint64_t *wait_us,
                             uint64_t *h0, uint64_t *h1) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(accel, CFSTR("PG106AccelStats"), kCFAllocatorDefault, 0);
    if (!prop) return false;
    bool ok = false;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFDictionaryRef dict = (CFDictionaryRef)prop;
        uint64_t fl = 0, rw = 0, rc = 0, fh0 = 0, fh1 = 0;
        if (cf_num_u64(CFDictionaryGetValue(dict, CFSTR("flips")), &fl)) {
            cf_num_u64(CFDictionaryGetValue(dict, CFSTR("ram_wait_us")), &rw);
            cf_num_u64(CFDictionaryGetValue(dict, CFSTR("ram_copy_us")), &rc);
            cf_num_u64(CFDictionaryGetValue(dict, CFSTR("frames_h0")), &fh0);
            cf_num_u64(CFDictionaryGetValue(dict, CFSTR("frames_h1")), &fh1);
            *flips = fl;
            *wait_us = rw + rc;
            *h0 = fh0;
            *h1 = fh1;
            ok = true;
        }
    }
    CFRelease(prop);
    return ok;
}

static uint32_t read_temp_c(io_service_t gpu) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(gpu, CFSTR("PS-temp-c"), kCFAllocatorDefault, 0);
    uint64_t t = 76; // fail-safe: cap at Tier 1 if telemetry is unavailable
    if (prop) {
        if (!cf_num_u64(prop, &t) || t > 130) t = 76;
        CFRelease(prop);
    }
    return (uint32_t)t;
}

static bool read_prop_str(io_service_t svc, CFStringRef key, char *buf, size_t len) {
    buf[0] = 0;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!prop) return false;
    bool ok = false;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        ok = CFStringGetCString((CFStringRef)prop, buf, (CFIndex)len, kCFStringEncodingUTF8) && buf[0] != 0;
    }
    CFRelease(prop);
    return ok;
}

static uint64_t read_prop_u64(io_service_t svc, CFStringRef key, uint64_t defv) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    uint64_t v = defv;
    if (prop) {
        if (!cf_num_u64(prop, &v)) v = defv;
        CFRelease(prop);
    }
    return v;
}

static void check_gpu_fault_blackbox(io_service_t gpu, int curTier) {
    static uint64_t lastFaultCnt = 0;
    static char lastErr[400] = "";
    char errStr[400] = "";
    uint64_t fcnt = read_prop_u64(gpu, CFSTR("PS-nv-fault-count"), 0);
    bool hasErr = read_prop_str(gpu, CFSTR("PS-nv-errors"), errStr, sizeof(errStr));
    if (fcnt == lastFaultCnt && (!hasErr || strcmp(errStr, lastErr) == 0)) return;
    lastFaultCnt = fcnt;
    if (hasErr) snprintf(lastErr, sizeof(lastErr), "%s", errStr);
    char resStr[128] = "";
    read_prop_str(gpu, CFSTR("PS-nv-result"), resStr, sizeof(resStr));
    uint64_t fctx = read_prop_u64(gpu, CFSTR("PS-nv-fault-ctx"), 0);
    uint64_t fch  = read_prop_u64(gpu, CFSTR("PS-nv-fault-chid"), 0);
    uint64_t vram = read_prop_u64(gpu, CFSTR("PS-nv-vram-used-mb"), 0);
    uint64_t vuv  = read_prop_u64(gpu, CFSTR("PS-vcore-uv"), 0);
    uint64_t tc   = read_prop_u64(gpu, CFSTR("PS-temp-c"), 0);
    time_t nowt = time(NULL);
    struct tm tmnow;
    localtime_r(&nowt, &tmnow);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmnow);
    printf("mx350-governor: [FAULT-BLACKBOX %s] count=%llu ctx=%llu chid=%llu tier=%d vcore=%lluuV T=%lluC vram=%lluMB result=\"%s\" errors=\"%s\"\n",
           ts, (unsigned long long)fcnt, (unsigned long long)fctx, (unsigned long long)fch, curTier,
           (unsigned long long)vuv, (unsigned long long)tc, (unsigned long long)vram, resStr, errStr);
    fflush(stdout);
    fsync(STDOUT_FILENO);
    FILE *ff = fopen("/var/log/mx350-fault.log", "a");
    if (ff) {
        fprintf(ff, "[%s] count=%llu ctx=%llu chid=%llu tier=%d vcore=%lluuV T=%lluC vram=%lluMB result=\"%s\" errors=\"%s\"\n",
                ts, (unsigned long long)fcnt, (unsigned long long)fctx, (unsigned long long)fch, curTier,
                (unsigned long long)vuv, (unsigned long long)tc, (unsigned long long)vram, resStr, errStr);
        fflush(ff);
        fsync(fileno(ff));
        fclose(ff);
    }
}

static bool read_live_flips(uint64_t *out) {
    int64_t v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname("debug.nmintelfb_flips", &v, &sz, NULL, 0) != 0 || v < 0) return false;
    *out = (uint64_t)v;
    return true;
}

static kern_return_t call_op(io_connect_t conn, uint64_t op, uint64_t arg, uint64_t out[4]) {
    uint64_t in[2] = { op, arg };
    uint32_t cnt = 4;
    return IOConnectCallScalarMethod(conn, 18, in, 2, out, &cnt);
}

int main(int argc, char **argv) {
    bool verbose = (argc > 1 && !strcmp(argv[1], "-v"));
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    if (kill_switch_active()) return 0;

    io_service_t gpu = IO_OBJECT_NULL, accel = IO_OBJECT_NULL;
    for (int i = 0; i < 60 && !g_stop; i++) {
        if (kill_switch_active()) {
            if (gpu) IOObjectRelease(gpu);
            if (accel) IOObjectRelease(accel);
            return 0;
        }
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

    const uint32_t kGpc2Tier[5]  = { 810000, 1594687, 2200000, 2600000, 2936000 };
    // Stay strictly on or above VBIOS-safe 800 mV floor (750 mV undervolt caused GP107M brownout / WS DeviceLost)
    const uint32_t kVcoreTier[5] = { 800000, 800000,  900000,  975000,  1025000 };
    int curTier = -1;
    uint64_t out[4] = {0};

    uint64_t prevFlips = 0, prevWait = 0, prevH0 = 0, prevH1 = 0, prevChangeNs = now_ns();
    bool havePrev = accel && read_accel_stats(accel, &prevFlips, &prevWait, &prevH0, &prevH1);
    uint64_t prevLiveFlips = 0, prevLiveNs = now_ns();
    bool haveLive = read_live_flips(&prevLiveFlips);
    uint64_t liveHistFlips[6] = {0}, liveHistNs[6] = {0};
    int liveHistIdx = 0, liveHistCount = 0;
    if (haveLive) { liveHistFlips[0] = prevLiveFlips; liveHistNs[0] = prevLiveNs; liveHistIdx = 1; liveHistCount = 1; }
    int up1Ticks = 0, highTicks = 0, midTicks = 0, downTicks = 0, retryAccelTicks = 0, errBackoff = 0, telemTicks = 0, nafllRetryTicks = 0, statsTicks = 0;
    uint32_t curVcoreUv = 0;
    double lastFps = 0.0, lastBusyPct = 0.0, liveFps = 0.0, liveFps200 = 0.0;
    int lastHeads = 1;
    uint64_t prevMonoSec = now_ns() / 1000000000ull, prevUpSec = uptime_sec();

    while (!g_stop && !kill_switch_active()) {
        usleep(200000); // 200 ms poll for instant drag/animation boost via live debug.nmintelfb_flips
        if (g_stop || kill_switch_active()) break;
        check_gpu_fault_blackbox(gpu, curTier);

        // Detect S3 sleep/wake via MONOTONIC_RAW vs UPTIME_RAW divergence (>= 2s sleep gap)
        uint64_t curMonoSec = now_ns() / 1000000000ull, curUpSec = uptime_sec();
        if (curMonoSec > prevMonoSec && curUpSec >= prevUpSec) {
            uint64_t dMono = curMonoSec - prevMonoSec;
            uint64_t dUp   = curUpSec - prevUpSec;
            if (dMono >= dUp + 2) {
                fprintf(stderr, "mx350-governor: S3 wake detected (slept ~%llus), resetting state\n",
                        (unsigned long long)(dMono - dUp));
                fflush(stderr);
                curTier = -1;
                curVcoreUv = 0;
                errBackoff = 0;
                nafllRetryTicks = 0;
                up1Ticks = 0;
                highTicks = 0;
                midTicks = 0;
                downTicks = 0;
                havePrev = false;
                haveLive = read_live_flips(&prevLiveFlips);
                prevLiveNs = now_ns();
                liveHistIdx = 0; liveHistCount = 0;
                if (haveLive) { liveHistFlips[0] = prevLiveFlips; liveHistNs[0] = prevLiveNs; liveHistIdx = 1; liveHistCount = 1; }
            }
        }
        prevMonoSec = curMonoSec;
        prevUpSec = curUpSec;

        // Re-try attaching PG106Accel if it appeared late after boot
        if (!accel && ++retryAccelTicks >= 25) {
            retryAccelTicks = 0;
            accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PG106Accel"));
            if (accel) {
                havePrev = read_accel_stats(accel, &prevFlips, &prevWait, &prevH0, &prevH1);
                prevChangeNs = now_ns();
            }
        }

        // Do not call VF_CHANGE_INJECT until 580 PMU NAFLL LUT is ready; self-heal after S3 wake if PMU is up
        if (!prop_is_yes(gpu, CFSTR("PS-nafll-lut-ready"))) {
            curTier = -1;
            curVcoreUv = 0;
            if (prop_is_yes(gpu, CFSTR("PS-pmu580-ready"))) {
                if (nafllRetryTicks <= 0) {
                    kern_return_t nkr = call_op(conn, 5, 0, out);
                    fprintf(stderr, "mx350-governor: PS-nafll-lut-ready=No while PMU ready, op=5 (nafll-init) kr=0x%x\n",
                            (unsigned)nkr);
                    fflush(stderr);
                    nafllRetryTicks = 50;
                } else {
                    nafllRetryTicks--;
                }
            }
            continue;
        }
        nafllRetryTicks = 0;
        if (errBackoff > 0) {
            errBackoff--;
            continue;
        }

        // Refresh live BAR0 NV_THERM_TEMP / Vcore / LUT telemetry every 2s via op=0 (~5 us)
        if (++telemTicks >= 10) {
            telemTicks = 0;
            uint64_t tin[2] = { 0, 0 }, tout[4] = {};
            uint32_t toutCnt = 4;
            (void)IOConnectCallScalarMethod(conn, 18, tin, 2, tout, &toutCnt);
        }

        uint64_t tNow = now_ns();

        // Live flip rate from NMIntelFB atomic counter:
        // - liveFps200 (200 ms bin): used only for instant drag/scroll boost (>=28 fps)
        // - liveFps (1.0 s 5-tick sliding window): avoids 2-flip/200ms (8.6 fps) quantization ping-pong at desktop idle
        uint64_t curLiveFlips = 0;
        if (read_live_flips(&curLiveFlips)) {
            double headsDiv = (double)(lastHeads >= 1 ? lastHeads : 1);
            if (haveLive && curLiveFlips >= prevLiveFlips) {
                double ldt = (double)(tNow - prevLiveNs) / 1e9;
                if (ldt >= 0.1) {
                    liveFps200 = ((double)(curLiveFlips - prevLiveFlips) / ldt) / headsDiv;
                }
            } else {
                liveFps200 = 0.0;
                liveHistIdx = 0;
                liveHistCount = 0;
            }
            if (liveHistCount > 0) {
                int oldest = (liveHistCount < 6) ? 0 : liveHistIdx;
                if (curLiveFlips >= liveHistFlips[oldest] && tNow > liveHistNs[oldest]) {
                    double wdt = (double)(tNow - liveHistNs[oldest]) / 1e9;
                    if (wdt >= 0.15) {
                        liveFps = ((double)(curLiveFlips - liveHistFlips[oldest]) / wdt) / headsDiv;
                    }
                }
            }
            liveHistFlips[liveHistIdx] = curLiveFlips;
            liveHistNs[liveHistIdx] = tNow;
            liveHistIdx = (liveHistIdx + 1) % 6;
            if (liveHistCount < 6) liveHistCount++;
            prevLiveFlips = curLiveFlips;
            prevLiveNs = tNow;
            haveLive = true;
        }

        // Poll PG106AccelStats every 1s (5 ticks) for per-head busy% & head count
        if (++statsTicks >= 5) {
            statsTicks = 0;
            uint64_t flips = prevFlips, waitUs = prevWait, h0 = prevH0, h1 = prevH1;
            bool ok = accel && read_accel_stats(accel, &flips, &waitUs, &h0, &h1);
            double dtSec = (double)(tNow - prevChangeNs) / 1e9;
            if (ok && havePrev && flips >= prevFlips && waitUs >= prevWait && h0 >= prevH0 && h1 >= prevH1) {
                if (flips != prevFlips || waitUs != prevWait) {
                    if (dtSec >= 0.25) {
                        uint64_t dh0 = h0 - prevH0, dh1 = h1 - prevH1;
                        int activeHeads = (dh0 > 0 ? 1 : 0) + (dh1 > 0 ? 1 : 0);
                        if (activeHeads < 1) activeHeads = 1;
                        uint64_t maxHeadFlips = (dh0 >= dh1) ? dh0 : dh1;
                        if (maxHeadFlips == 0) maxHeadFlips = flips - prevFlips;
                        lastFps = (double)maxHeadFlips / dtSec;
                        lastBusyPct = (double)(waitUs - prevWait) / (dtSec * 10000.0 * (double)activeHeads);
                        lastHeads = activeHeads;
                    }
                    prevFlips = flips;
                    prevWait = waitUs;
                    prevH0 = h0;
                    prevH1 = h1;
                    prevChangeNs = tNow;
                } else if (dtSec >= 2.5) {
                    lastFps = 0.0;
                    lastBusyPct = 0.0;
                }
            } else {
                prevFlips = flips;
                prevWait = waitUs;
                prevH0 = h0;
                prevH1 = h1;
                prevChangeNs = tNow;
                havePrev = ok;
            }
        }

        uint32_t tempC = read_temp_c(gpu);
        int maxTier = 4;
        if (tempC >= 82)      maxTier = 0;
        else if (tempC >= 78) maxTier = 1;
        else if (tempC >= 75) maxTier = 2;
        else if (tempC >= 72) maxTier = 3;

        // Effective FPS uses 1.0s sliding-window live rate vs 2s PG106AccelStats, plus instant 200ms burst (>=28 fps)
        double effFps = (liveFps > lastFps) ? liveFps : lastFps;
        if (liveFps200 >= 28.0 && liveFps200 > effFps) effFps = liveFps200;

        // Compute target tier (quiet-first curve to eliminate 1.025V desktop ping-pong):
        // - Idle / reading (<6 fps && <10% busy): Tier 0 (405 MHz @ 0.750 V) after 3.0s -> lowest heat/fan.
        // - Light UI / chat / web (<28 fps && <48% busy): Tier 1 (797 MHz @ 0.800 V).
        // - Active drag / scroll / video (<44 fps && <72% busy): Tier 2 (1100 MHz @ 0.875 V).
        // - Sustained heavy 3D/full-60Hz burst (>=0.6s): Tier 3 (1300 MHz @ 0.975 V); (>=1.0s): Tier 4 (1468 MHz @ 1.025 V).
        int targetTier = 0;
        if (maxTier == 0) {
            highTicks = 0; midTicks = 0;
            targetTier = 0;
        } else if (lastBusyPct >= 82.0 || effFps >= 52.0) {
            highTicks++; midTicks++;
            targetTier = (highTicks >= 5) ? 4 : (midTicks >= 3 ? 3 : 2);
        } else if (lastBusyPct >= 72.0 || effFps >= 44.0) {
            highTicks = 0; midTicks++;
            targetTier = (midTicks >= 3) ? 3 : 2;
        } else if (lastBusyPct >= 48.0 || effFps >= 28.0) {
            highTicks = 0; midTicks = 0;
            targetTier = 2;
        } else if (lastBusyPct >= 10.0 || effFps >= 6.0) {
            highTicks = 0; midTicks = 0;
            targetTier = 1;
        } else {
            highTicks = 0; midTicks = 0;
            targetTier = 0;
        }

        // Instant step-up to Tier 2+ on burst; 400 ms (2-tick) debounce for Tier 0->1 to eliminate idle ping-pong;
        // quick 2.0s shed from high-voltage Tiers 2/3/4; 3.0s quiet -> Tier 0 (0.750 V).
        int wantTier = (curTier < 0) ? targetTier : curTier;
        if (curTier >= 0) {
            if (targetTier > curTier) {
                if (curTier == 0 && targetTier == 1) {
                    if (++up1Ticks >= 2) {
                        wantTier = 1;
                        up1Ticks = 0;
                    }
                } else {
                    wantTier = targetTier;
                    up1Ticks = 0;
                }
                downTicks = 0;
            } else if (targetTier < curTier) {
                up1Ticks = 0;
                bool belowDown = false;
                int needTicks = 10; // 2.0s
                if (curTier == 4)      { belowDown = (lastBusyPct < 75.0 && effFps < 46.0); needTicks = 10; }
                else if (curTier == 3) { belowDown = (lastBusyPct < 60.0 && effFps < 38.0); needTicks = 10; }
                else if (curTier == 2) { belowDown = (lastBusyPct < 38.0 && effFps < 22.0); needTicks = 10; }
                else if (curTier == 1) { belowDown = (lastBusyPct < 8.0  && effFps < 5.0);  needTicks = 15; } // 3.0s idle -> Tier 0
                else                   { belowDown = true; }
                if (belowDown) {
                    if (++downTicks >= needTicks) {
                        wantTier = targetTier;
                        downTicks = 0;
                    }
                } else {
                    downTicks = 0;
                }
            } else {
                downTicks = 0;
                up1Ticks = 0;
            }
        } else {
            up1Ticks = 0;
        }
        if (wantTier > maxTier) {
            wantTier = maxTier; // thermal cap always immediate
            downTicks = 0;
            up1Ticks = 0;
            highTicks = 0;
            midTicks = 0;
        }

        if (wantTier != curTier) {
            // Pre-upclock Vcore safety: always raise Vcore BEFORE raising GPC2CLK (fixes 750 mV undervolt on Tier 0->1)
            bool preVoltOk = true;
            if (wantTier > 0 && (wantTier > curTier || curTier < 0) &&
                (curVcoreUv == 0 || curVcoreUv + 6250u < kVcoreTier[wantTier])) {
                uint64_t vOut[4] = {0};
                kern_return_t vkr = call_op(conn, 6, kVcoreTier[wantTier], vOut);
                if (vkr != KERN_SUCCESS || !vOut[0]) {
                    fprintf(stderr, "mx350-governor: pre-upclock op=6 (%u uV) failed kr=0x%x, aborting Tier %d->%d\n",
                            kVcoreTier[wantTier], (unsigned)vkr, curTier, wantTier);
                    fflush(stderr);
                    errBackoff = 25;
                    preVoltOk = false;
                } else {
                    curVcoreUv = (uint32_t)vOut[2];
                    usleep(2000); // 2 ms Vcore rail settle guard before raising GPC2CLK
                }
            }
            if (!preVoltOk) continue;

            kr = call_op(conn, 4, kGpc2Tier[wantTier], out);
            if (kr == KERN_SUCCESS) {
                uint64_t uvNow = out[2];
                // Explicit safe post-downclock Vcore relax (after op=4 lowered frequency)
                if (wantTier < curTier || curTier < 0) {
                    uint64_t vOut[4] = {0};
                    if (uvNow == 0 || uvNow > kVcoreTier[wantTier] + 6250u) {
                        if (call_op(conn, 6, kVcoreTier[wantTier], vOut) == KERN_SUCCESS && vOut[0]) {
                            uvNow = vOut[2];
                        }
                    }
                }
                if (uvNow > 0) curVcoreUv = (uint32_t)uvNow;
                if (verbose) {
                    printf("mx350-governor: GPC2 Tier %d->%d (%u kHz, %llu mV, fps=%.1f/live=%.1f, busy=%.1f%%, heads=%d, T=%uC)\n",
                           curTier, wantTier, kGpc2Tier[wantTier], (unsigned long long)(uvNow / 1000ull),
                           lastFps, liveFps, lastBusyPct, lastHeads, tempC);
                    fflush(stdout);
                }
                curTier = wantTier;
                downTicks = 0;
            } else {
                fprintf(stderr, "mx350-governor: op=4 (%u kHz) failed kr=0x%x, backing off 5s\n",
                        kGpc2Tier[wantTier], (unsigned)kr);
                fflush(stderr);
                errBackoff = 25;
            }
        }
    }

    IOServiceClose(conn);
    IOObjectRelease(gpu);
    if (accel) IOObjectRelease(accel);
    return 0;
}
