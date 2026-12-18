#!/bin/bash
set -euo pipefail
TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/answers/Desktop/mx350-reverse/mothbridge-pascal/backups/$TS"
mkdir -p "$BK"
EXT=/Library/Extensions
AUX=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
PB=/System/Volumes/Preboot/9EE10472-8873-45E6-8688-2EED251FF5EE/boot/System/Library/KernelCollections/AuxiliaryKernelExtensions.kc
if [ -d "$EXT/PG106Accel.kext" ]; then ditto "$EXT/PG106Accel.kext" "$BK/PG106Accel.kext"; fi
if [ -d "$EXT/NMIntelFB.kext" ]; then ditto "$EXT/NMIntelFB.kext" "$BK/NMIntelFB.kext"; fi
if [ -f "$AUX" ]; then cp -p "$AUX" "$BK/AuxiliaryKernelExtensions.kc"; fi
echo "$BK" > /Users/answers/Desktop/mx350-reverse/mothbridge-pascal/backups/LATEST
chown -R answers:staff "$BK"
# Install the real-panel driver and panel-aware accelerator.
rm -rf "$EXT/NMIntelFB.kext" "$EXT/PG106Accel.kext"
ditto /Users/answers/Desktop/mx350-reverse/mothbridge-pascal/build/nmintelfb-real/NMIntelFB.kext "$EXT/NMIntelFB.kext"
ditto /Users/answers/Desktop/mx350-reverse/metal-offload/build/PG106Accel-Panel.kext "$EXT/PG106Accel.kext"
chown -R root:wheel "$EXT/NMIntelFB.kext" "$EXT/PG106Accel.kext"
chmod -R go-w "$EXT/NMIntelFB.kext" "$EXT/PG106Accel.kext"
codesign --verify --strict "$EXT/NMIntelFB.kext"
codesign --verify --strict "$EXT/PG106Accel.kext"
# Build a fresh auxiliary collection from the normal /Library/Extensions repository.
TMPAUX="$BK/AuxiliaryKernelExtensions.new.kc"
kmutil create -n aux --volume-root / --allow-missing-kdk \
  -B /System/Library/KernelCollections/BootKernelExtensions.kc \
  -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
  --repository "$EXT" -A "$TMPAUX" -z >"$BK/kmutil-create.log" 2>&1
kmutil inspect -a x86_64 -A "$TMPAUX" >"$BK/aux-inspect.txt" 2>&1
grep -q 'com.nullmoth.NMIntelFB' "$BK/aux-inspect.txt"
grep -q 'com.nullmoth.PG106Accel' "$BK/aux-inspect.txt"
cp "$TMPAUX" "$AUX"
chown root:wheel "$AUX"; chmod 0644 "$AUX"
cp "$AUX" "$PB"
chown root:wheel "$PB"; chmod 0644 "$PB"
sync
chown -R answers:staff "$BK"
echo "INSTALL_OK BACKUP=$BK"
grep -E 'NMIntelFB|PG106Accel' "$BK/aux-inspect.txt"
shasum -a 256 "$AUX" "$PB"
