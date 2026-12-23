// File: ps2xRuntime/include/runtime/gs/dx11/gs_dx11_eval.h
// 来源：reply_07（r_09ea1c3e25821a43/rc_1f14e95f2852cde7，4 Neon）基础枚举/接口
//       + reply_26（补读同步/A2 补丁新增 TextureEnabled 拒绝理由，r_30a72e870a7b4206/rc_f9db10f56011582b，4 Neon）
// 说明：reply_26 曾给出一套简化枚举（DeviceNotReady/UnsupportedPrim/...），与既有 27 理由集不兼容，
//       已弃用；此处保留既有全量枚举，仅追加 TextureEnabled。
#pragma once

#include "runtime/gs/dx11/gs_dx11_pages.h"
#include "runtime/gs/dx11/gs_dx11_regs.h"
#include "runtime/gs/gs_types.h"

#include <cstdint>

// 与 D3D11 枚举值 1:1 对齐，避免公有头文件引入 <d3d11.h>/<windows.h> 引发 raylib 符号冲突
enum class GSDx11BlendOp : uint32_t
{
    Add = 1u,         // D3D11_BLEND_OP_ADD
    Subtract = 2u,    // D3D11_BLEND_OP_SUBTRACT
    RevSubtract = 3u, // D3D11_BLEND_OP_REV_SUBTRACT
};

enum class GSDx11BlendFactor : uint32_t
{
    Zero = 1u,           // D3D11_BLEND_ZERO
    One = 2u,            // D3D11_BLEND_ONE
    SrcAlpha = 5u,       // D3D11_BLEND_SRC_ALPHA
    InvSrcAlpha = 6u,    // D3D11_BLEND_INV_SRC_ALPHA
    BlendFactor = 14u,   // D3D11_BLEND_BLEND_FACTOR
    InvBlendFactor = 15u,// D3D11_BLEND_INV_BLEND_FACTOR
    Src1Alpha = 18u,     // D3D11_BLEND_SRC1_ALPHA
    InvSrc1Alpha = 19u,  // D3D11_BLEND_INV_SRC1_ALPHA
};

enum class GSDx11ComparisonFunc : uint32_t
{
    Never = 1u,        // D3D11_COMPARISON_NEVER
    Greater = 5u,      // D3D11_COMPARISON_GREATER
    GreaterEqual = 7u, // D3D11_COMPARISON_GREATER_EQUAL
    Always = 8u,       // D3D11_COMPARISON_ALWAYS
};

enum class GSDx11PathMode : uint8_t
{
    UavM1 = 0,
    HwRtExperimental = 1,
};

enum class GSDx11RejectReason : uint8_t
{
    Ok = 0,
    DeviceUnready,
    PrimType,
    ScissorInvalid,
    FbPsm,
    FbMskNonzero,
    ScanmskActive,
    ZPsm,
    ZWriteOrTest,
    Date,
    Ate,
    AfailNotKeep,
    Pabe,
    Fba,
    Fge,
    Dthe,
    ColclampMask,
    Aa1,
    AbeUnsupported,
    TexPsm,
    TexCfgBad,
    TexHwOwnedOverlap,
    TexBatchOverlap,
    DegenerateOrCulled,
    CapabilityMissing,
    MixedState,
    BboxOverlap,
    TextureEnabled, // 补读同步/A2：t0/t1 纹理与 CLUT 缓存【实现待定】，一期暂拒回退 CPU
    XyOffset,       // xyoffset 非零：变换层扣减（减号）未实现前回退 CPU
    UnsupportedC16Layout, // round11 Q5：enableSwizzleC16=false 时 CT16/CT16S 线性地址与 CPU swizzle 不一致，显式拒收
};

const char *RejectReasonName(GSDx11RejectReason reason) noexcept;

struct GSDx11Bbox
{
    int32_t minX = 0;
    int32_t minY = 0;
    int32_t maxX = -1;
    int32_t maxY = -1;
    bool valid = false;
};

struct GSDx11EvalContext
{
    GSDx11PathMode mode = GSDx11PathMode::UavM1;
    bool dxReady = false;
    bool deviceLost = false;
    bool supportsDualSourceBlend = false;
    bool enableHwBlend = false; // 一期默认 false，待实测风险闭环后再放开
    bool enableTextureSample = false; // R2-4：只读采样副本路径开关，默认 false
    bool enableClutSample = false;    // P1-1：CLUT 索引采样开关，默认关（调色板路径未验）
    bool enableCsm2Clut = false;      // Q2：CSM2 硬件混合 CLUT 开关，默认关（保守回退 CPU）
    // Q5：非索引解码槽 / I_Z32·Z24 深度写开关与就绪态（默认 false，不影响旧路径）
    bool enableTexMirrorLayout = false;
    bool nonIndexedTexReady = false;
    bool enableZ32Depth = false;
    bool enableSwizzleC16 = false; // round11 Q5：透传 GSDx11Config；默认 false 时拒收 CT16/CT16S 回退 CPU 精确 swizzle
    bool depthTargetReady = false;
    bool supportsD24S8 = false;
    bool hasZ = false;

    uint32_t fbp = 0;
    uint32_t fbw = 0;
    uint8_t psm = 0;
    uint32_t zbp = 0;
    uint8_t zpsm = 0;
    uint16_t scX0 = 0;
    uint16_t scX1 = 0;
    uint16_t scY0 = 0;
    uint16_t scY1 = 0;

    GSDx11PageSet batchColorPages{};
    GSDx11PageSet batchZPages{};
    GSDx11PageSet gpuColorPages{};
    GSDx11PageSet gpuZPages{};
};

struct GSDx11EvalResult
{
    bool accepted = false;
    GSDx11RejectReason reason = GSDx11RejectReason::Ok;

    const char *ReasonName() const noexcept { return RejectReasonName(reason); }
};

struct GSDx11BlendMapping
{
    bool supported = false;
    GSDx11BlendOp blendOp = GSDx11BlendOp::Add;
    GSDx11BlendFactor srcBlend = GSDx11BlendFactor::SrcAlpha;
    GSDx11BlendFactor destBlend = GSDx11BlendFactor::InvSrcAlpha;
    float blendFactor = 0.0f;
    bool dualSource = false;
};

GSDx11EvalResult hwEvaluate(const GSPrimitiveBatch &batch, const GSDx11EvalContext &ctx) noexcept;
bool sameTarget(const GSDx11EvalContext &a, const GSDx11EvalContext &b) noexcept;
GSDx11Bbox computePrimBbox(const GSPrimitiveBatch &batch) noexcept;
bool bboxIntersects(const GSDx11Bbox &a, const GSDx11Bbox &b) noexcept;

GSDx11BlendMapping mapBlend(const GSPrimReg &prim,
                            const GSDecodedAlphaReg &alpha,
                            bool supportsDualSource,
                            bool alphaMayExceed128 = false) noexcept;

// 强依赖反深度前提（PS2 Z 越大越近）；HW_RT 未完成 0..1 归一化与反深度翻转前不得套用
GSDx11ComparisonFunc mapDepthFunc(uint8_t ztst) noexcept;
