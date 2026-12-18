#!/bin/bash
set -euo pipefail
NEW=/Users/answers/Desktop/mx350-reverse/pascalgpu-nvk-build/build/src/nouveau/vulkan/libvulkan_nouveau.dylib
cp "$NEW" /Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib
cp "$NEW" /usr/local/lib/pascalgpu/libvulkan_nouveau.dylib
chown root:wheel /Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib /usr/local/lib/pascalgpu/libvulkan_nouveau.dylib
chmod 755 /Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib /usr/local/lib/pascalgpu/libvulkan_nouveau.dylib
codesign --force --sign - --timestamp=none /Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib >/dev/null
codesign --force --sign - --timestamp=none /usr/local/lib/pascalgpu/libvulkan_nouveau.dylib >/dev/null
mkdir -p /Users/answers/Desktop/mx350-reverse/metal-offload/backups/efi-20261217
cp /tmp/mx350-efi-check/EFI/OC/config.plist /Users/answers/Desktop/mx350-reverse/metal-offload/backups/efi-20261217/config.before-unblock.plist
chown -R answers:staff /Users/answers/Desktop/mx350-reverse/metal-offload/backups/efi-20261217
python3 - <<'PY'
import plistlib, shutil, os, hashlib
p="/tmp/mx350-efi-check/EFI/OC/config.plist"
d=plistlib.load(open(p,"rb"))
found=False
for a in d["ACPI"]["Add"]:
    if a.get("Path")=="SSDT-DDGPU.aml":
        a["Enabled"]=False
        found=True
assert found, "SSDT-DDGPU not found"
kexts=d["Kernel"]["Add"]
if not any(k.get("BundlePath")=="PascalGPU.kext" for k in kexts):
    src="/Users/answers/Desktop/mx350-reverse/internal-full/EFI/OC/Kexts/PascalGPU.kext"
    dst="/tmp/mx350-efi-check/EFI/OC/Kexts/PascalGPU.kext"
    assert os.path.isfile(src+"/Contents/MacOS/PascalGPU")
    if os.path.exists(dst):
        shutil.rmtree(dst)
    shutil.copytree(src,dst)
    exe=plistlib.load(open(src+"/Contents/Info.plist","rb"))["CFBundleExecutable"]
    digest=hashlib.sha256(open(dst+"/Contents/MacOS/"+exe,"rb").read()).hexdigest()
    assert digest=="7a5ee7c248b2f2dedd515afaff6e9f88de77b54c992cbd0c28df283e0174dc1c", digest
    entry={
        "Arch":"x86_64",
        "BundlePath":"PascalGPU.kext",
        "Comment":"MX350 PascalGPU 0.43 verified",
        "Enabled":True,
        "ExecutablePath":"Contents/MacOS/PascalGPU",
        "MaxKernel":"",
        "MinKernel":"",
        "PlistPath":"Contents/Info.plist",
    }
    idx=next((i+1 for i,k in enumerate(kexts) if k.get("BundlePath")=="WhateverGreen.kext"),len(kexts))
    kexts.insert(idx,entry)
else:
    for k in kexts:
        if k.get("BundlePath")=="PascalGPU.kext":
            k["Enabled"]=True
nv=d["NVRAM"]["Add"]["7C436110-AB2A-4BBB-A880-FE41995C9F82"]
args=nv.get("boot-args","").split()
if "-ppost" not in args:
    args.append("-ppost")
nv["boot-args"]=" ".join(args)
with open(p,"wb") as f:
    plistlib.dump(d,f,fmt=plistlib.FMT_XML)
print("EFI config updated:",nv["boot-args"])
PY
plutil -lint /tmp/mx350-efi-check/EFI/OC/config.plist
sync
echo EFI_RESTORED
