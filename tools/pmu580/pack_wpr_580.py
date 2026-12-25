#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver)
"""pack_wpr_580.py - Build GP107/MX350 580.196.11 WPR blob (PMU + SEC2 v2 + FECS + GPCCS).

Follows nouveau gp102_acr_wpr_layout / gp102_acr_wpr_build / nvkm_acr_lsfw_load_sig_image_desc_v2
for PascalGPU V6.6+ (fAcrBase = 0x7fe00000, kAcrHalfMax = 0xC0000, WPR_START = 0x7fec0000).

Usage:
  python3 pack_wpr_580.py <580_fw_dir> <gp107_gr_fw_dir> <out_dir> [wpr_start=0x7fec0000]
"""
import hashlib, os, struct, sys

LSF_PMU, LSF_FECS, LSF_GPCCS, LSF_SEC2 = 0, 2, 3, 7
LSF_FORCE_PRIV_LOAD = 0x8
FALCON_DMAIDX_UCODE, FALCON_SEC2_DMAIDX_UCODE = 0, 6
SEC2_EMEM_ADDR = 0x01000000
WPR_HEADER_V1_STATUS_COPY = 1
INVALID = 0xffffffff
SZ_WPR_HDR, SZ_SIG, SZ_TAIL = 24, 192, 48
SZ_LSB = SZ_SIG + SZ_TAIL
SZ_BLD_V1, SZ_BLD_V2 = 76, 84
K_ACR_HALF_MAX = 0xC0000

def align(x, a): return (x + a - 1) & ~(a - 1)
def u32(b, o): return struct.unpack_from('<I', b, o)[0]

class Lsfw:
    pass

def lsfw_gr(fid, name, grdir, prefix, flags):
    l = Lsfw(); l.id, l.name, l.flags, l.bld_kind, l.bld_size = fid, name, flags, 'v1', SZ_BLD_V1
    bl   = open(os.path.join(grdir, prefix + 'bl.bin'), 'rb').read()
    inst = open(os.path.join(grdir, prefix + 'inst.bin'), 'rb').read()
    data = open(os.path.join(grdir, prefix + 'data.bin'), 'rb').read()
    l.sig = open(os.path.join(grdir, prefix + 'sig.bin'), 'rb').read()
    hdr_off, data_off = u32(bl, 12), u32(bl, 16)
    start_tag, _, _, code_size = struct.unpack_from('<4I', bl, hdr_off)
    bldata = bl[data_off:]
    l.bootloader_size = align(code_size, 256)
    l.bootloader_imem_offset = start_tag << 8
    l.app_start_offset = l.bootloader_size
    l.app_imem_entry = 0
    l.app_resident_code_offset = 0
    l.app_resident_code_size = align(len(inst), 256)
    l.app_resident_data_offset = l.app_resident_code_size
    l.app_resident_data_size = align(len(data), 256)
    l.app_size = l.app_resident_code_size + l.app_resident_data_size
    img = bytearray(l.bootloader_size + l.app_size)
    img[0:l.bootloader_size] = bldata[:l.bootloader_size]
    o = l.app_start_offset + l.app_resident_code_offset; img[o:o+len(inst)] = inst
    o = l.app_start_offset + l.app_resident_data_offset; img[o:o+len(data)] = data
    l.img = bytes(img)
    l.ucode_size = align(l.app_resident_data_offset, 256) + l.bootloader_size
    l.data_size = l.app_size + l.bootloader_size - l.ucode_size
    return l

def lsfw_desc_v2(fid, name, sig_path, img_path, desc_path, bld_kind):
    l = Lsfw()
    l.id, l.name, l.flags = fid, name, 0
    l.bld_kind = bld_kind
    l.bld_size = SZ_BLD_V2 if bld_kind == 'v2' else SZ_BLD_V1
    l.sig = open(sig_path, 'rb').read()
    l.img = open(img_path, 'rb').read()
    desc = open(desc_path, 'rb').read()
    # nvfw_ls_desc_v2: 4*u32 + char date[64] + u32 secure_bootloader (at +80) + 13*u32 (at +84)
    # Wait: check whether desc is v1 (656 B, no secure_bootloader) or v2 (940 B, has secure_bootloader at +80)
    desc_size = u32(desc, 0)
    if len(desc) >= 940:
        # nvfw_ls_desc_v2 (940 B, secure_bootloader at +80)
        h = struct.unpack_from('<13I', desc, 16 + 64 + 4)
    else:
        # nvfw_ls_desc_v1 (656 B, no secure_bootloader)
        h = struct.unpack_from('<13I', desc, 16 + 64)
    (bl_start, bl_size, bl_imem_off, bl_entry, app_start, app_size, app_imem_off, app_imem_entry,
     app_dmem_off, app_res_code_off, app_res_code_size, app_res_data_off, app_res_data_size) = h
    l.bootloader_size = align(bl_size, 256)
    l.bootloader_imem_offset = bl_imem_off
    l.app_size = align(app_size, 256)
    l.app_start_offset = app_start
    l.app_imem_entry = app_imem_entry
    l.app_resident_code_offset = app_res_code_off
    l.app_resident_code_size = app_res_code_size
    l.app_resident_data_offset = app_res_data_off
    l.app_resident_data_size = app_res_data_size
    l.ucode_size = align(l.app_resident_data_offset, 256) + l.bootloader_size
    l.data_size = l.app_size + l.bootloader_size - l.ucode_size
    return l

def main():
    if len(sys.argv) < 4:
        print("Usage: pack_wpr_580.py <580_fw_dir> <gp107_gr_fw_dir> <out_dir> [wpr_start=0x7fec0000]", file=sys.stderr)
        sys.exit(2)
    fw580, grdir, outdir = sys.argv[1], sys.argv[2], sys.argv[3]
    wpr_start = int(sys.argv[4], 0) if len(sys.argv) >= 5 else 0x7fec0000

    pmu = lsfw_desc_v2(
        LSF_PMU, 'PMU',
        os.path.join(fw580, 'pmu-gp102-sig-580.196.bin'),
        os.path.join(fw580, 'pmu-gp102-image-580.196.bin'),
        os.path.join(fw580, 'pmu-gp102-desc-580.196.bin'),
        'v1',
    )
    fecs  = lsfw_gr(LSF_FECS,  'FECS',  grdir, 'fecs_',  0)
    gpccs = lsfw_gr(LSF_GPCCS, 'GPCCS', grdir, 'gpccs_', LSF_FORCE_PRIV_LOAD)
    sec2  = lsfw_desc_v2(
        LSF_SEC2, 'SEC2',
        os.path.join(fw580, 'sec2-gp102-sig-580.196.bin'),
        os.path.join(fw580, 'sec2-gp102-image-580.196.bin'),
        os.path.join(fw580, 'sec2-gp102-desc-580.196.bin'),
        'v2',
    )

    # Order by ascending falcon_id (PMU=0, FECS=2, GPCCS=3, SEC2=7); SEC2 stays bootstrap owner/RTOS
    lsfws = [pmu, fecs, gpccs, sec2]
    rtos_id = LSF_SEC2

    wpr = align(11 * SZ_WPR_HDR, 256) + 0x100
    for l in lsfws:
        wpr = align(wpr, 256); l.off_lsb = wpr; wpr += SZ_LSB
        wpr = align(wpr, 4096); l.off_img = wpr; wpr += len(l.img)
        wpr = align(wpr, 256); l.off_bld = wpr
        l.bl_data_size = align(l.bld_size, 256); wpr += l.bl_data_size
    wpr_size = wpr
    assert wpr_size <= K_ACR_HALF_MAX, f"wpr_size 0x{wpr_size:x} exceeds 0x{K_ACR_HALF_MAX:x}"

    blob = bytearray(wpr_size)
    off = 0
    for l in lsfws:
        assert len(l.sig) == SZ_SIG
        bin_version = u32(l.sig, 80)
        lazy = 0 if l.id in (LSF_SEC2,) else 1
        struct.pack_into('<6I', blob, off, l.id, l.off_lsb, LSF_SEC2, lazy, bin_version, WPR_HEADER_V1_STATUS_COPY)
        off += SZ_WPR_HDR
        blob[l.off_lsb:l.off_lsb + SZ_SIG] = l.sig
        tail = (l.off_img, l.ucode_size, l.data_size, l.bootloader_size, l.bootloader_imem_offset, l.off_bld,
                l.bl_data_size, l.app_start_offset + l.app_resident_code_offset, l.app_resident_code_size,
                l.app_start_offset + l.app_resident_data_offset, l.app_resident_data_size, l.flags)
        struct.pack_into('<12I', blob, l.off_lsb + SZ_SIG, *tail)
        blob[l.off_img:l.off_img + len(l.img)] = l.img
        base = l.off_img + l.app_start_offset
        code = base + l.app_resident_code_offset if l.bld_kind == 'v1' else base
        data = base + l.app_resident_data_offset
        ctx = FALCON_DMAIDX_UCODE if l.bld_kind == 'v1' else FALCON_SEC2_DMAIDX_UCODE
        b = struct.pack('<8I', *([0]*8)) + struct.pack('<I', ctx) + struct.pack('<Q', code + wpr_start) + \
            struct.pack('<5I', l.app_resident_code_offset, l.app_resident_code_size, 0, 0, l.app_imem_entry) + \
            struct.pack('<Q', data + wpr_start) + struct.pack('<I', l.app_resident_data_size)
        if l.bld_kind == 'v2':
            b += struct.pack('<2I', 1, SEC2_EMEM_ADDR)
        assert len(b) == l.bld_size
        blob[l.off_bld:l.off_bld + len(b)] = b
        print(f"  {l.name:5s} (id={l.id}): lsb=0x{l.off_lsb:05x} img=0x{l.off_img:05x} len={len(l.img):6d} ucode=0x{l.ucode_size:x} data=0x{l.data_size:x} bld=0x{l.off_bld:05x} code_va=0x{code+wpr_start:08x}")
    struct.pack_into('<I', blob, off, INVALID)

    os.makedirs(outdir, exist_ok=True)
    out_path = os.path.join(outdir, 'wpr_580_pmu.bin')
    with open(out_path, 'wb') as f:
        f.write(blob)
    sha = hashlib.sha256(blob).hexdigest()
    print(f"WPR_580_OK: {out_path} ({wpr_size} bytes / 0x{wpr_size:x}, wpr_start=0x{wpr_start:08x}, sha256={sha[:16]}...)")

if __name__ == '__main__':
    main()
