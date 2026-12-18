#!/bin/bash
set -euo pipefail
AUX=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
PB=/System/Volumes/Preboot/9EE10472-8873-45E6-8688-2EED251FF5EE/boot/System/Library/KernelCollections/AuxiliaryKernelExtensions.kc
SRC=/Users/answers/Desktop/mx350-reverse/metal-offload/aux-test/AuxiliaryKernelExtensions.kc
[ -f "$SRC" ]
kmutil inspect -a x86_64 -A "$SRC" >/dev/null
cp "$SRC" "$AUX"
chown root:wheel "$AUX"
chmod 0644 "$AUX"
cp "$AUX" "$PB"
chown root:wheel "$PB"
chmod 0644 "$PB"
sync
echo "PUBLISHED_AUX=$AUX"
echo "PUBLISHED_PREBOOT=$PB"
shasum -a 256 "$AUX" "$PB"
kmutil inspect -a x86_64 -A "$AUX" 2>/dev/null | grep -E 'PG106Accel|HighPoint|AppleMobileDevice'
