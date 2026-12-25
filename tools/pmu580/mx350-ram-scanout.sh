#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver)
# Enable NMIntelFB's Gen9 triple-buffered RAM scanout (debug.nmintelfb_ram=3) once the panel kext has registered
# the sysctl. Kill switch: create /var/db/mx350-ram-scanout-off and reboot (or sysctl debug.nmintelfb_ram=0 live).
LOG=/var/log/mx350-ram-scanout.log
[ -e /var/db/mx350-ram-scanout-off ] && { echo "$(date) disabled by /var/db/mx350-ram-scanout-off" >> "$LOG"; exit 0; }
i=0
while [ $i -lt 120 ]; do
  v=$(sysctl -n debug.nmintelfb_ram 2>/dev/null) || { sleep 1; i=$((i+1)); continue; }
  if [ "$v" != "3" ]; then sysctl -w debug.nmintelfb_ram=3 >> "$LOG" 2>&1; fi
  echo "$(date) debug.nmintelfb_ram=$(sysctl -n debug.nmintelfb_ram 2>/dev/null)" >> "$LOG"
  exit 0
done
echo "$(date) timed out waiting for debug.nmintelfb_ram" >> "$LOG"
exit 1
