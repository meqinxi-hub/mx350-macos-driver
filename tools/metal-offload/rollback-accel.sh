#!/bin/bash
# Roll back only the PG106Accel experiment. Run with sudo, then reboot manually.
set -euo pipefail
ROOT=/Users/answers/Desktop/mx350-reverse/metal-offload
BK=${1:-$(ls -1dt "$ROOT"/backups/* | head -1)}
AUX=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
PB=/System/Volumes/Preboot/9EE10472-8873-45E6-8688-2EED251FF5EE/boot/System/Library/KernelCollections/AuxiliaryKernelExtensions.kc
[ -d "$BK" ] || { echo "Backup not found: $BK"; exit 2; }
if [ -d "$BK/PG106Accel.kext" ]; then
  rm -rf /Library/Extensions/PG106Accel.kext
  ditto "$BK/PG106Accel.kext" /Library/Extensions/PG106Accel.kext
  chown -R root:wheel /Library/Extensions/PG106Accel.kext
else
  rm -rf /Library/Extensions/PG106Accel.kext
fi
if [ -f "$BK/AuxiliaryKernelExtensions.kc" ]; then
  cp -p "$BK/AuxiliaryKernelExtensions.kc" "$AUX"
  cp -p "$AUX" "$PB"
else
  rm -f "$AUX" "$PB"
fi
chown root:wheel "$AUX" "$PB" 2>/dev/null || true
echo "ROLLBACK_OK from $BK"
echo "Reboot manually to load the restored auxiliary collection."
