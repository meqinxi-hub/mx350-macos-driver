#!/bin/bash
set -euo pipefail
SRC=/usr/local/lib/mx350-metal/PG106Accel.kext
EXT=/Library/Extensions/PG106Accel.kext
AUX=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/answers/Desktop/mx350-reverse/metal-offload/backups/$TS"
mkdir -p "$BK"
if [ -e "$EXT" ]; then
  ditto "$EXT" "$BK/PG106Accel.kext"
else
  : > "$BK/PG106Accel.kext.absent"
fi
if [ -e "$AUX" ]; then
  cp -p "$AUX" "$BK/AuxiliaryKernelExtensions.kc"
else
  : > "$BK/AuxiliaryKernelExtensions.kc.absent"
fi
ditto "$SRC" "$EXT"
chown -R root:wheel "$EXT"
chmod -R go-w "$EXT"
chmod 755 "$EXT" "$EXT/Contents" "$EXT/Contents/MacOS"
plutil -lint "$EXT/Contents/Info.plist"
codesign --verify --strict "$EXT"
chown -R answers:staff "$BK"
echo "BACKUP=$BK"
echo "INSTALLED=$EXT"
ls -la /Library/KernelCollections 2>/dev/null || true
set +e
kmutil load -p "$EXT"
rc=$?
set -e
echo "KMUTIL_LOAD_RC=$rc"
exit 0
