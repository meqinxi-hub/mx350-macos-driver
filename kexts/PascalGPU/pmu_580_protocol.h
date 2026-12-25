/*
 * SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver)
 *
 * pmu_580_protocol.h - GP10x PMU LS RTOS 580.x ABI used by Pascal board
 *                      FIRMWARE loading, super-surface FBQ RPC and the
 *                      board-object clock/voltage path (NAFLL, VIN, VFE).
 *
 * Source of truth (read-only reference, MIT licensed):
 *   aurora-silicon/linux drivers/gpu/drm/nouveau/nvkm/subdev/pmu/gp102.c
 *   aurora-silicon/linux drivers/gpu/drm/nouveau/nvkm/subdev/pmu/gp102_nafll.c
 *   aurora-silicon/linux drivers/gpu/drm/nouveau/include/nvfw/pmu.h
 *   aurora-silicon/linux drivers/gpu/drm/nouveau/include/nvfw/ls.h
 * and disassembly of NVIDIA-Linux-x86_64-580.196.11 nv-kernel.o_binary
 * (PMU/SEC2/ACR firmware records and super-surface offsets).
 *
 * This header is deliberately freestanding (<stdint.h>, <stddef.h>,
 * <string.h> only) so it can be included both by the kext and by host-side
 * self-tests.  All multi-byte fields are little-endian, matching the GPU.
 *
 * NOTE: this file contains protocol metadata only.  It carries no NVIDIA
 * firmware image and no board-private VBIOS contents.
 */
#ifndef PMU_580_PROTOCOL_H
#define PMU_580_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__cplusplus)
#  define PMU580_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define PMU580_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#  define PMU580_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* ------------------------------------------------------------------ */
/* Firmware identity and geometry                                      */
/* ------------------------------------------------------------------ */

/* app_version of pmu-gp102-desc-580.196.bin (image 0x48900 bytes).
 * The NAFLL and inline CLK/VOLT/PERF RPC framing are gated on this exact
 * value in the 580 LS RTOS firmware. */
#define PMU580_APP_VERSION_GP10X_580       0x02525889u

/* nv_pmu_args_gp102 is placed at falcon DMEM limit - sizeof(args). */
#define PMU580_DEFAULT_CPU_FREQ_HZ         540000000u
#define PMU580_DESC_V2_MIN_SIZE            656u

/* Super-surface: 0x280000 bytes, 4 KiB aligned, mapped into PMU VMM. */
#define PMU580_SS_SIZE                     0x00280000u
#define PMU580_SS_ALIGN                    0x1000u

/* Super-surface layout (u32 byte offsets). */
#define PMU580_SS_OFF_SSMD                 0x00000000u
#define PMU580_SS_SSMD_COUNT               32u
#define PMU580_SS_SSMD_SIZE                16u
#define PMU580_SS_CMD_COUNT                2u
#define PMU580_SS_CMD_ELEMENTS             16u
#define PMU580_SS_CMD_ELEMENT_SIZE         2048u
#define PMU580_SS_MSG_ELEMENTS             16u
#define PMU580_SS_MSG_ELEMENT_SIZE         64u
#define PMU580_SS_OFF_CMDQ(i)              (PMU580_SS_SSMD_COUNT * PMU580_SS_SSMD_SIZE + \
                                            (uint32_t)(i) * PMU580_SS_CMD_ELEMENTS * \
                                            PMU580_SS_CMD_ELEMENT_SIZE)
#define PMU580_SS_OFF_MSGQ                 (PMU580_SS_OFF_CMDQ(PMU580_SS_CMD_COUNT))
#define PMU580_SS_OFF_HDR                  (PMU580_SS_OFF_MSGQ + \
                                            PMU580_SS_MSG_ELEMENTS * PMU580_SS_MSG_ELEMENT_SIZE)
#define PMU580_SS_OFF_SSMD_COPY            (PMU580_SS_OFF_HDR + 16u)

/* Falcon register offsets, relative to PMU falcon base (BAR0 + 0x10a000). */
#define PMU580_FLCN_REG_IRQSTAT            0x008u
#define PMU580_FLCN_REG_IRQACK             0x004u
#define PMU580_FLCN_REG_IRQSTAT_0x40       (1u << 6)
#define PMU580_FLCN_REG_CPUCTL             0x100u
#define PMU580_FLCN_REG_CPUCTL_HALT        (1u << 4)
#define PMU580_FLCN_REG_CMDQ_HEAD         0x4a0u
#define PMU580_FLCN_REG_CMDQ_TAIL         0x4b0u
#define PMU580_FLCN_REG_MSGQ_HEAD         0x4c8u
#define PMU580_FLCN_REG_MSGQ_TAIL         0x4ccu
#define PMU580_FLCN_REG_INSTBLK           0x480u
#define PMU580_FLCN_REG_CTXSW             0x0dcu
#define PMU580_FLCN_REG_CTXACK            0x058u
#define PMU580_FLCN_REG_FBIF_INST         0x054u
#define PMU580_FLCN_REG_FBIF_CTL          0x090u

/* ------------------------------------------------------------------ */
/* Basic packed descriptors                                            */
/* ------------------------------------------------------------------ */

typedef struct pmu580_flcn_mem_desc {
    uint32_t addr_lo;
    uint32_t addr_hi;
    uint32_t params;              /* size[23:0], dma_idx[31:29] */
} pmu580_flcn_mem_desc;

#define PMU580_MEM_DESC_SIZE_MASK          0x00ffffffu
#define PMU580_MEM_DESC_DMA_IDX_SHIFT      29u

#define PMU580_DMAIDX_UCODE                0u
#define PMU580_DMAIDX_VIRT                 1u
#define PMU580_DMAIDX_PHYS_VID             2u
#define PMU580_DMAIDX_PHYS_SYS_COH         3u
#define PMU580_DMAIDX_PHYS_SYS_NCOH        4u

#define PMU580_ARGS_FLAGS_FBQ              (1u << 2)

typedef struct pmu580_args_gp102 {
    uint32_t cpu_freq_hz;
    pmu580_flcn_mem_desc trace_buf;
    pmu580_flcn_mem_desc gc6_ctx;
    pmu580_flcn_mem_desc super_surface;
    uint32_t flags;
    uint32_t ctx_bind_addr;
} pmu580_args_gp102;

/* Header of nvfw_ls_desc_v2 (940-byte file; first 656 bytes are parsed). */
typedef struct pmu580_ls_desc_v2 {
    uint32_t descriptor_size;
    uint32_t image_size;
    uint32_t tools_version;
    uint32_t app_version;
    char     date[64];
    uint32_t secure_bootloader;
    uint32_t bootloader_start_offset;
    uint32_t bootloader_size;
    uint32_t bootloader_imem_offset;
    uint32_t bootloader_entry_point;
    uint32_t app_start_offset;
    uint32_t app_size;
    uint32_t app_imem_offset;
    uint32_t app_imem_entry;
    uint32_t app_dmem_offset;
    uint32_t app_resident_code_offset;
    uint32_t app_resident_code_size;
    uint32_t app_resident_data_offset;
    uint32_t app_resident_data_size;
    uint32_t nb_imem_overlays;
    uint32_t nb_dmem_overlays;
    struct {
        uint32_t start;
        uint32_t size;
    } load_ovl[64];
} pmu580_ls_desc_v2;

typedef struct pmu580_ssmd {
    uint32_t id;
    uint32_t offset;
    uint32_t size;
    uint32_t rsvd;
} pmu580_ssmd;

/* ------------------------------------------------------------------ */
/* FBQ command / RPC framing                                           */
/* ------------------------------------------------------------------ */

typedef struct pmu580_fbq_cmd_hdr {
    uint8_t  element_index;
    uint8_t  pad[3];
    uint16_t heap_size;
    uint16_t heap_offset;
} pmu580_fbq_cmd_hdr;

/* struct nvfw_falcon_cmd: four one-byte fields. */
typedef struct pmu580_flcn_cmd {
    uint8_t unit_id;
    uint8_t size;                 /* bytes of pmu580_rpc_cmd = 12 */
    uint8_t ctrl_flags;           /* BIT(0) STATUS, BIT(1) INTR */
    uint8_t seq_id;
} pmu580_flcn_cmd;

typedef struct pmu580_rpc_cmd {
    pmu580_flcn_cmd hdr;
    uint8_t  cmd_type;            /* 0x80 generic, 0 inline 580 CLK/VOLT/PERF */
    uint8_t  flags;               /* 0 = synchronous */
    uint16_t rpc_dmem_size;       /* generic: rpc_size; inline: 0 */
    uint32_t rpc_dmem_ptr;        /* generic: heap_off + 20; inline: 20 */
} pmu580_rpc_cmd;

#define PMU580_RPC_CMD_ID                  0x80u
#define PMU580_RPC_MSG_ID                  0x80u
#define PMU580_FBQ_HDR_BYTES               20u   /* 8 + 12 */
#define PMU580_RPC_HDR_BYTES               16u
#define PMU580_GENERIC_HEAP_OFFSET         0x0400u

typedef struct pmu580_slot_hdr {
    pmu580_fbq_cmd_hdr fbq;
    pmu580_rpc_cmd     cmd;
} pmu580_slot_hdr;

/* struct nvfw_falcon_msg */
typedef struct pmu580_flcn_msg {
    uint8_t unit_id;
    uint8_t size;
    uint8_t ctrl_flags;           /* BIT(2) = async event */
    uint8_t seq_id;
} pmu580_flcn_msg;

typedef struct pmu580_rpc_msg {
    pmu580_flcn_msg hdr;
    uint8_t  msg_type;
    uint8_t  flags;
    uint16_t rpc_dmem_size;
    uint32_t rpc_dmem_ptr;
} pmu580_rpc_msg;

/* First 16 bytes of every RPC payload.  PMU updates the timing/status
 * fields in place; the host copies the CMDQ slot back after the reply. */
typedef struct pmu580_rpc_hdr {
    uint8_t  flags;
    uint8_t  unit_id;
    uint8_t  function;
    uint8_t  pad0;
    uint8_t  task_id;
    uint8_t  flcn_status;
    uint16_t pad1;
    uint32_t exec_time_host_ns;
    uint32_t exec_time_pmu_ns;
} pmu580_rpc_hdr;

/* ------------------------------------------------------------------ */
/* Unit IDs, RPC ids and board-object constants                        */
/* ------------------------------------------------------------------ */

#define PMU580_UNIT_I2C                    0x01u  /* also CMDMGMT */
#define PMU580_UNIT_INIT                   0x07u
#define PMU580_UNIT_ACR                    0x0au
#define PMU580_UNIT_CLK                    0x0du
#define PMU580_UNIT_VOLT                   0x0eu
#define PMU580_UNIT_INIT_DGPU              0x0fu
#define PMU580_UNIT_FAN                    0x12u
#define PMU580_UNIT_PERF                   0x13u
#define PMU580_UNIT_THERM                  0x14u
#define PMU580_UNIT_PMGR                   0x18u
#define PMU580_UNIT_RC                     0x1fu  /* unhandled command */

#define PMU580_ACR_RPC_INIT_WPR_REGION     0x00u
#define PMU580_ACR_RPC_WRITE_CBC_BASE      0x01u
#define PMU580_ACR_RPC_BOOTSTRAP_FALCON    0x02u
#define PMU580_ACR_RPC_BOOTSTRAP_GR        0x03u

#define PMU580_CLK_RPC_LOAD                0x0au
#define PMU580_CLK_RPC_VF_CHANGE_INJECT    0x0bu
#define PMU580_CLK_LOAD_FEATURE_FLL        1u
#define PMU580_CLK_LOAD_FEATURE_VIN        2u
#define PMU580_CLK_LOAD_FEATURE_DOMAIN     5u
#define PMU580_CLK_LOAD_ACTION_FLL_LUT_PROG 0x01u
#define PMU580_CLK_LOAD_ACTION_VIN_LOAD    0x10u

#define PMU580_CLK_DOMAIN_GPC2CLK          0x1000u
#define PMU580_CLK_DOMAIN_XBAR2CLK         0x4000u
#define PMU580_CLK_DOMAIN_SYS2CLK          0x8000u

#define PMU580_CLK_CLASS_DOMAIN            0x01u
#define PMU580_CLK_CLASS_PROG              0x02u
#define PMU580_CLK_CLASS_VIN_DEVICE        0x03u
#define PMU580_CLK_CLASS_FLL_DEVICE        0x04u
#define PMU580_CLK_CLASS_VF_POINT          0x05u

#define PMU580_VOLT_RPC_SET_VOLTAGE        0x02u
#define PMU580_VOLT_RPC_LOAD               0x03u
#define PMU580_VOLT_RPC_RAIL_GET_VOLTAGE   0x04u
#define PMU580_VOLT_RPC_SANITY_CHECK       0x05u
#define PMU580_VOLT_POLICY_CLIENT_VF_SEQ   0x01u
#define PMU580_VOLT_DOMAIN_LOGIC           0x01u
#define PMU580_VOLT_CLASS_RAIL             0x12u
#define PMU580_VOLT_CLASS_DEVICE           0x13u
#define PMU580_VOLT_CLASS_POLICY           0x14u

#define PMU580_PERF_RPC_BOARD_OBJ_GRP_CMD  0x00u
#define PMU580_PERF_CLASS_VFE_VAR          0x19u
#define PMU580_BOARDOBJGRP_CMD_RPC         0x00u
#define PMU580_BOARDOBJGRP_CMD_SET         0u
#define PMU580_BOARDOBJGRP_CMD_GET_STATUS  1u
#define PMU580_BOARDOBJGRP_TYPE_E32        1u
#define PMU580_BOARDOBJGRP_TYPE_E255       2u

/* 580.196 super-surface offsets for board-object groups (verified against
 * nv-kernel.o_binary; only valid for app_version 0x02525889). */
#define PMU580_SS_OFF_VFE_VAR_SET          0x1a23b0u  /* hdr 0x30, obj 0x1e0 */
#define PMU580_SS_OFF_VFE_VAR_STATUS       0x1d9540u
#define PMU580_SS_OFF_CLK_VIN_SET          0x079500u
#define PMU580_SS_OFF_CLK_DOM_SET          0x079d30u
#define PMU580_SS_OFF_CLK_FLL_SET          0x07ebc0u
#define PMU580_SS_OFF_CLK_PROG_SET         0x07f3f0u
#define PMU580_SS_OFF_CLK_VFP_SET          0x08a370u
#define PMU580_SS_OFF_VOLT_DEV_SET         0x1e4b50u
#define PMU580_SS_OFF_VOLT_POL_SET         0x1e5360u
#define PMU580_SS_OFF_VOLT_RAIL_SET        0x1e5770u
#define PMU580_VFE_VAR_HDR_SIZE            0x030u
#define PMU580_VFE_VAR_SET_SIZE            0x1e0u
#define PMU580_VFE_VAR_STATUS_SIZE         0x030u
#define PMU580_VFE_VAR_TYPE_FUSE           7u

/* INIT_DGPU DETACH notification (20-byte RPC on q_idx 0). */
#define PMU580_INIT_DGPU_RPC_DETACH        0x01u

/* NAFLL LUT sanity registers. */
#define PMU580_NAFLL_GPC_LUT_CFG_REG       0x132a40u
#define PMU580_NAFLL_GPC_LUT_CFG_EXPECT    0x80000028u
#define PMU580_NAFLL_GPC_LUT_CTL_REG       0x132a54u
#define PMU580_NAFLL_GPC_LUT_EN_BIT        (1u << 0)
#define PMU580_NAFLL_PWM_CLK_HZ            108000000u
#define PMU580_NAFLL_LUT_ENTRIES           80u
#define PMU580_NAFLL_NDIV_MIN              18u
#define PMU580_NAFLL_NDIV_MAX              160u

/* PERF board-object group command (VFE variables), 16 + 4 + 0x1e0 = 500. */
typedef struct pmu580_vfe_var_cmd {
    pmu580_rpc_hdr hdr;
    uint8_t  class_id;
    uint8_t  command;
    uint16_t rsvd;
    uint8_t  scratch[PMU580_VFE_VAR_SET_SIZE];
} pmu580_vfe_var_cmd;

/* CLK VF_CHANGE_INJECT: 16-byte rpc header + 352-byte body = 368 bytes. */
typedef struct pmu580_clk_vf_change_inject {
    pmu580_rpc_hdr hdr;
    uint8_t body[352];
} pmu580_clk_vf_change_inject;

/*
 * VOLT SET_VOLTAGE (func 0x02) / SANITY_CHECK (func 0x05):
 * 16-byte rpc header + 200-byte body = 216 bytes (0xd8), verified against
 * 580.196.11 nv-kernel.o_binary (_nv060985rm / _nv060984rm):
 *   +0x10: uint8_t  client_id (1 = PERF_CORE_VF_SEQ), 3B pad
 *   +0x14: uint32_t num_rails (1)
 *   +0x18: rails[8], each 24 bytes:
 *            +0: uint8_t  volt_domain (1 = LOGIC), 3B pad
 *            +4: uint32_t voltage_uv
 *            +8: uint32_t voltage_min_noise_unaware_uv
 *            +12..23: int32_t volt_offset_uv[3]
 */
typedef struct pmu580_volt_set_voltage_rpc {
    pmu580_rpc_hdr hdr;
    uint8_t body[200];
} pmu580_volt_set_voltage_rpc;

/* VOLT RAIL_GET_VOLTAGE (func 0x04): 16-byte hdr + 8-byte body = 24 bytes (0x18). */
typedef struct pmu580_volt_rail_get_voltage_rpc {
    pmu580_rpc_hdr hdr;
    uint32_t voltage_uv;
    uint8_t  rail_idx;
    uint8_t  rsvd[3];
} pmu580_volt_rail_get_voltage_rpc;

/* ------------------------------------------------------------------ */
/* Compile-time size checks                                            */
/* ------------------------------------------------------------------ */

PMU580_STATIC_ASSERT(sizeof(pmu580_flcn_mem_desc) == 12, "flcn_mem_desc");
PMU580_STATIC_ASSERT(sizeof(pmu580_args_gp102) == 48, "nv_pmu_args_gp102");
PMU580_STATIC_ASSERT(sizeof(pmu580_ls_desc_v2) == PMU580_DESC_V2_MIN_SIZE, "ls_desc_v2");
PMU580_STATIC_ASSERT(sizeof(pmu580_ssmd) == 16, "ssmd");
PMU580_STATIC_ASSERT(sizeof(pmu580_fbq_cmd_hdr) == 8, "fbq_cmd_hdr");
PMU580_STATIC_ASSERT(sizeof(pmu580_rpc_cmd) == 12, "rpc_cmd");
PMU580_STATIC_ASSERT(sizeof(pmu580_slot_hdr) == PMU580_FBQ_HDR_BYTES, "slot_hdr");
PMU580_STATIC_ASSERT(sizeof(pmu580_rpc_hdr) == 16, "rpc_hdr");
PMU580_STATIC_ASSERT(sizeof(pmu580_rpc_msg) == 12, "rpc_msg");
PMU580_STATIC_ASSERT(sizeof(pmu580_vfe_var_cmd) == 500, "vfe_var_cmd");
PMU580_STATIC_ASSERT(sizeof(pmu580_clk_vf_change_inject) == 16 + 352, "vf_change_inject");
PMU580_STATIC_ASSERT(sizeof(pmu580_volt_set_voltage_rpc) == 0xd8, "volt_set_voltage");
PMU580_STATIC_ASSERT(sizeof(pmu580_volt_rail_get_voltage_rpc) == 0x18, "volt_rail_get_voltage");
PMU580_STATIC_ASSERT(PMU580_SS_OFF_CMDQ(0) == 0x200u, "cmdq0 offset");
PMU580_STATIC_ASSERT(PMU580_SS_OFF_CMDQ(1) == 0x8200u, "cmdq1 offset");
PMU580_STATIC_ASSERT(PMU580_SS_OFF_MSGQ == 0x10200u, "msgq offset");
PMU580_STATIC_ASSERT(PMU580_SS_OFF_HDR == 0x10600u, "hdr offset");

/* ------------------------------------------------------------------ */
/* Inline builders                                                     */
/* ------------------------------------------------------------------ */

static inline uint32_t pmu580_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
    return v;
}

static inline void pmu580_zero(void *p, size_t n)
{
    if (p && n)
        memset(p, 0, n);
}

static inline void pmu580_args_init(pmu580_args_gp102 *args,
                                    uint64_t ss_va, uint32_t ss_size,
                                    uint32_t cpu_freq_hz)
{
    pmu580_zero(args, sizeof(*args));
    args->cpu_freq_hz = cpu_freq_hz ? cpu_freq_hz : PMU580_DEFAULT_CPU_FREQ_HZ;
    args->super_surface.addr_lo = (uint32_t)ss_va;
    args->super_surface.addr_hi = (uint32_t)(ss_va >> 32);
    args->super_surface.params =
        (ss_size & PMU580_MEM_DESC_SIZE_MASK) |
        (PMU580_DMAIDX_VIRT << PMU580_MEM_DESC_DMA_IDX_SHIFT);
    args->flags = PMU580_ARGS_FLAGS_FBQ;
}

/* Fill the 16-byte RPC header embedded in every payload buffer. */
static inline void pmu580_rpc_hdr_init(pmu580_rpc_hdr *h, uint8_t unit_id,
                                       uint8_t function, uint8_t task_id)
{
    pmu580_zero(h, sizeof(*h));
    h->unit_id = unit_id;
    h->function = function;
    h->task_id = task_id;
}

/*
 * Build one 2048-byte FBQ command slot:
 *   [0..7]  pmu580_fbq_cmd_hdr
 *   [8..19] pmu580_rpc_cmd
 *   [20..]  RPC payload (pmu580_rpc_hdr + body)
 *
 * generic layout : heap_offset=0x400, heap_size=ALIGN(20+rpc_size,16),
 *                  cmd_type=0x80, ctrl_flags=STATUS|INTR,
 *                  rpc_dmem_size=rpc_size, rpc_dmem_ptr=0x414.
 * inline layout  : heap_offset=0, heap_size=20+rpc_size (not aligned),
 *                  cmd_type=0, ctrl_flags=STATUS, rpc_dmem_size=0,
 *                  rpc_dmem_ptr=20.  Required for CLK/VOLT/PERF RPCs on
 *                  app_version 0x02525889 (and FAN unconditionally).
 *
 * Returns 0 on success, -1 on bad geometry.
 */
static inline int pmu580_build_slot(uint8_t *slot, uint32_t slot_len,
                                    uint8_t head, uint8_t seq,
                                    uint8_t unit_id, uint8_t function,
                                    uint8_t task_id,
                                    const void *rpc, uint16_t rpc_size,
                                    int inline_layout)
{
    pmu580_fbq_cmd_hdr *fh;
    pmu580_rpc_cmd *cmd;
    uint32_t total;

    if (!slot || !rpc || slot_len < PMU580_SS_CMD_ELEMENT_SIZE ||
        rpc_size < PMU580_RPC_HDR_BYTES)
        return -1;

    total = PMU580_FBQ_HDR_BYTES + (uint32_t)rpc_size;
    if (!inline_layout)
        total = (total + 15u) & ~15u;
    if (total >= PMU580_SS_CMD_ELEMENT_SIZE)
        return -1;

    pmu580_zero(slot, PMU580_SS_CMD_ELEMENT_SIZE);
    fh = (pmu580_fbq_cmd_hdr *)slot;
    cmd = (pmu580_rpc_cmd *)(slot + sizeof(pmu580_fbq_cmd_hdr));

    fh->element_index = head;
    fh->heap_size = (uint16_t)total;
    fh->heap_offset = inline_layout ? 0u : (uint16_t)PMU580_GENERIC_HEAP_OFFSET;

    cmd->hdr.unit_id = unit_id;
    cmd->hdr.size = (uint8_t)sizeof(pmu580_rpc_cmd);
    cmd->hdr.seq_id = seq;
    cmd->hdr.ctrl_flags = inline_layout ? 0x01u : 0x03u;
    cmd->cmd_type = inline_layout ? 0u : (uint8_t)PMU580_RPC_CMD_ID;
    cmd->flags = 0u;
    cmd->rpc_dmem_size = inline_layout ? 0u : rpc_size;
    cmd->rpc_dmem_ptr = (inline_layout ? 0u : PMU580_GENERIC_HEAP_OFFSET) +
                        PMU580_FBQ_HDR_BYTES;

    memcpy(slot + PMU580_FBQ_HDR_BYTES, rpc, rpc_size);
    {
        pmu580_rpc_hdr *dst_hdr = (pmu580_rpc_hdr *)(slot + PMU580_FBQ_HDR_BYTES);
        if (dst_hdr->unit_id == 0 && dst_hdr->function == 0 && dst_hdr->task_id == 0)
            pmu580_rpc_hdr_init(dst_hdr, unit_id, function, task_id);
    }
    return 0;
}

/* CLK LOAD body is 32 bytes on the wire: feature at +0, action at +4. */
static inline void pmu580_clk_load_body_init(uint8_t body[32],
                                             uint8_t feature,
                                             uint32_t action)
{
    pmu580_zero(body, 32);
    body[0] = feature;
    pmu580_put_le32(body + 4, action);
}

/* VOLT SET_VOLTAGE (func=0x02) / SANITY_CHECK (func=0x05) single-rail builder. */
static inline void pmu580_volt_set_voltage_init(pmu580_volt_set_voltage_rpc *rpc,
                                                uint8_t func, uint8_t client_id,
                                                uint8_t volt_domain, uint32_t target_uv)
{
    pmu580_zero(rpc, sizeof(*rpc));
    pmu580_rpc_hdr_init(&rpc->hdr, PMU580_UNIT_VOLT, func, 0x1bu);
    rpc->body[0] = client_id;
    pmu580_put_le32(rpc->body + 4, 1u);          /* num_rails = 1 */
    rpc->body[8] = volt_domain;                  /* rails[0].volt_domain */
    pmu580_put_le32(rpc->body + 12, target_uv);  /* rails[0].voltage_uv */
    pmu580_put_le32(rpc->body + 16, target_uv);  /* rails[0].voltage_min_noise_unaware_uv */
}

/* CLK VF_CHANGE_INJECT: inject GPC2CLK into the FFR regime. */
static inline void pmu580_vf_change_inject_init(pmu580_clk_vf_change_inject *rpc,
                                                uint32_t gpc2_khz)
{
    pmu580_zero(rpc, sizeof(*rpc));
    pmu580_rpc_hdr_init(&rpc->hdr, PMU580_UNIT_CLK,
                        PMU580_CLK_RPC_VF_CHANGE_INJECT, 0x1bu);
    rpc->body[0] = 1;  /* one domain entry */
    pmu580_put_le32(rpc->body + 4, PMU580_CLK_DOMAIN_GPC2CLK);
    pmu580_put_le32(rpc->body + 8, gpc2_khz);
    rpc->body[16] = 1; /* FFR -> FFR */
    rpc->body[17] = 1;
}

/* NAFLL NDIV for a target GPC2CLK ceiling (floor(target*mdiv/ref)). */
static inline uint32_t pmu580_nafll_ndiv(uint32_t ref_mhz, uint32_t mdiv,
                                         uint32_t target_khz)
{
    uint64_t ref_khz = (uint64_t)ref_mhz * 1000u;
    if (!ref_mhz || !mdiv || !target_khz)
        return 0u;
    return (uint32_t)(((uint64_t)target_khz * mdiv) / ref_khz);
}

static inline uint32_t pmu580_nafll_ndiv_khz(uint32_t ref_mhz, uint32_t mdiv,
                                             uint32_t ndiv)
{
    if (!ref_mhz || !mdiv || !ndiv)
        return 0u;
    return (uint32_t)(((uint64_t)ref_mhz * 1000u * ndiv) / mdiv);
}

#ifdef __cplusplus
}
#endif

#endif /* PMU_580_PROTOCOL_H */