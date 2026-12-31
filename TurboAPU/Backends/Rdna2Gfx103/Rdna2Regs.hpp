//
//  Rdna2Regs.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace TurboAPU::Rdna2Gfx103 {

// Public AMD GFX10.3 / GC 10.3.3 / NBIO 7.2 / SMU 13.0.1 / SDMA 5.2.3 dword MMIO indices.
inline constexpr uint32_t kGcBase0 = 0x1260U;
inline constexpr uint32_t kGcBase1 = 0xA000U;
inline constexpr uint32_t kMp1Base = 0x16000U;

// GC / SDMA / VM registers (relative to kGcBase0 unless noted)
inline constexpr uint32_t kSdma0GbAddrConfig     = 0x001EU;
inline constexpr uint32_t kSdma0GbAddrConfigRead = 0x001FU;
inline constexpr uint32_t kCcGcShaderArrayConfig = 0x100FU;
inline constexpr uint32_t kGcUserShaderArrayConfig = 0x1010U;
inline constexpr uint32_t kGbAddrConfig          = 0x13DEU;
inline constexpr uint32_t kGcmcVmFbLocationOffset = 0x16E7U;
inline constexpr uint32_t kGcmcVmFbLocationBase   = 0x16FCU;
inline constexpr uint32_t kGcmcVmFbLocationTop    = 0x16FDU;

// NBIO / Thermal absolute dword indices
inline constexpr uint32_t kRccConfigMemsize = 0x0DE3U;
inline constexpr uint32_t kThmTconCurTmp    = 0x16600U;

// DCN 3.1.2 / DAL / DMUB dword MMIO indices (Rembrandt / Yellow Carp)
inline constexpr uint32_t kCcDcPipeDisReg    = kGcBase0 + 0x1700U; // DCN pipe disable mask (5->4 pipe cap)
inline constexpr uint32_t kDmcuBCntl         = 0x30C0U;
inline constexpr uint32_t kDmcuBCntl2        = 0x30C1U;
inline constexpr uint32_t kDmcuBScratch14    = 0x30CEU;
inline constexpr uint32_t kMmhubbubSoftReset = 0x30F0U;
inline constexpr uint32_t kDalSmuMailboxReg  = 0x16274U; // Fast-fail to 0xFF for DAL SMU queries

// SMU 13.0.1 MP1 direct MMIO mailbox (C2PMSG_66 / 82 / 90)
inline constexpr uint32_t kSmuMsgReg  = kMp1Base + 0x282U;
inline constexpr uint32_t kSmuArgReg  = kMp1Base + 0x292U;
inline constexpr uint32_t kSmuRespReg = kMp1Base + 0x29AU;

enum class Smu1301Msg : uint32_t {
    GetSmuVersion        = 0x02U,
    PowerDownVcn         = 0x06U,
    PowerUpVcn           = 0x07U,
    GfxDeviceDriverReset = 0x11U,
    DisallowGfxOff       = 0x1AU,
    PowerDownJpeg        = 0x21U,
    PowerUpJpeg          = 0x22U,
};

struct GoldenRegEntry {
    uint32_t regIndex;
    uint32_t mask;
    uint32_t value;
};

// Public GC 10.3.3 golden register settings (Rembrandt / Yellow Carp).
inline constexpr GoldenRegEntry kGoldenGc1033[] = {
    {kGcBase0 + 0x000CU, 0xFFFFFFFFU, 0x00000000U}, // CB_DCC_CONTROL / CGTT baseline
    {kGcBase0 + 0x1025U, 0xF17FFFFFU, 0x01200007U}, // PA_CL_ENHANCE
    {kGcBase0 + 0x1094U, 0xFFFFFFFFU, 0x00000000U}, // DB_DEBUG2
    {kGcBase0 + 0x10B4U, 0xFFFFFFFFU, 0x00000001U}, // DB_DEBUG3
    {kGcBase0 + 0x10BAU, 0x000017FFU, 0x00001000U}, // SQG_CONFIG
    {kGcBase0 + 0x11B8U, 0xFFFFFF7FU, 0x00010020U}, // SX_DEBUG_1
    {kGcBase0 + 0x124AU, 0x0000003FU, 0x00000003U}, // PA_SC_ENHANCE
    {kGcBase0 + 0x124BU, 0x000000FFU, 0x00000004U}, // PA_SC_ENHANCE_1
    {kGcBase0 + 0x1290U, 0xFFFFFFFFU, 0x00000180U}, // PA_SC_FORCE_EOV_MAX_CNTS
    {kGcBase0 + 0x13DEU, 0x0C1807FFU, 0x00000242U}, // GB_ADDR_CONFIG (GC 10.3.3)
    {kGcBase0 + 0x14A4U, 0xFFFFFFFFU, 0x00100000U}, // GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR / UTCL1
    {kGcBase0 + 0x15D8U, 0x00000001U, 0x00000001U}, // TCP_CHAN_STEER_LO
    {kGcBase1 + 0x2D10U, 0xFFFFFFFFU, 0x000000E4U}, // GL1_PIPE_STEER
    {kGcBase1 + 0x2D90U, 0xFFFFFFFFU, 0x000000E4U}, // CH_PIPE_STEER
    {kGcBase1 + 0x2E03U, 0xFFFFFFFFU, 0xFFFFFFF3U}, // GL2C_ADDR_MATCH_MASK
    {kGcBase1 + 0x2E21U, 0xFFFFFFFFU, 0xFFFFFFF3U}, // GL2A_ADDR_MATCH_MASK
    {kGcBase1 + 0x2E40U, 0x00000001U, 0x00000001U}, // GL2C_CTRL
    {kGcBase1 + 0x2E44U, 0x00000002U, 0x00000002U}, // GL2C_CTRL3
};

inline constexpr size_t kGoldenGc1033Count = sizeof(kGoldenGc1033) / sizeof(kGoldenGc1033[0]);

} // namespace TurboAPU::Rdna2Gfx103
