#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver)
# Boot-time 580 PMU NAFLL init + GPC2 1442.812 MHz lock for MX350.
# Kill switch: touch /var/db/mx350-pmu580-nafll-off
LOG=/var/log/mx350-pmu580-nafll.log
exec >>"$LOG" 2>&1
echo "=== $(date "+%F %T") pmu580-nafll start ==="
[ -e /var/db/mx350-pmu580-nafll-off ] && { echo "disabled by kill switch"; exit 0; }
i=0
while [ $i -lt 120 ]; do
    if /usr/sbin/ioreg -r -c PascalGPU -d 1 2>/dev/null | /usr/bin/grep -q "\"PS-pmu580-ready\" = \"Yes\""; then
        break
    fi
    sleep 1; i=$((i+1))
done
if ! /usr/sbin/ioreg -r -c PascalGPU -d 1 2>/dev/null | /usr/bin/grep -q "\"PS-pmu580-ready\" = \"Yes\""; then
    echo "timed out waiting for PS-pmu580-ready=Yes"; exit 1
fi
if ! /usr/sbin/ioreg -r -c PascalGPU -d 1 2>/dev/null | /usr/bin/grep -q "\"PS-nafll-lut-ready\" = \"Yes\""; then
    /usr/local/bin/pmu580ctl nafll-init || exit 1
else
    echo "NAFLL LUT already ready; skipping nafll-init"
fi
# V6.11f+ sets early-boot P3 2502 MHz DRAMPLL (with P5 810 MHz fallback) inside PascalGPU::start();
# do NOT call `pmu580ctl mclk 810` here or it could race and downclock 2502 -> 810 MHz.
/usr/local/bin/pmu580ctl lock 1442812 || exit 1
echo "=== $(date "+%F %T") pmu580-nafll locked 1442812 kHz OK ==="
