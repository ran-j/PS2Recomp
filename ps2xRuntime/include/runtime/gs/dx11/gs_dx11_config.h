// File: ps2xRuntime/include/runtime/gs/dx11/gs_dx11_config.h
// 来源：reply_05（r_3feae65422dedc5e/rc_c0616bb33dbe25d3，4 Neon）基础结构
//       + reply_21（补读同步追加字段，r_fb9772423daa866e/rc_7ad6b01671118d6a，4 Neon）
#pragma once

#include <cstdint>

enum class GSDx11BackendChoice : uint8_t
{
    Cpu = 0,
    Dx11 = 1,
};

enum class GSDx11FailTestMode : uint8_t
{
    None = 0,
    Context = 1,
    Shaders = 2,
};

struct GSDx11Config
{
    GSDx11BackendChoice backend = GSDx11BackendChoice::Cpu; // PS2X_GS_BACKEND: "cpu"|"dx11"
    bool enableCompare = false;                             // PS2X_GS_COMPARE: 0..1
    uint32_t compareTolerance = 0;                          // PS2X_GS_COMPARE_TOLERANCE: 0..255
    GSDx11FailTestMode failTest = GSDx11FailTestMode::None; // PS2X_GS_FAIL_TEST: ""|"context"|"shaders"

    // 未验证路径，默认全部 OFF
    bool enableHwRt = false;                                // PS2X_GS_DX11_HW_RT: 0..1
    bool enableBatching = false;                            // PS2X_GS_DX11_BATCH: 0..1
    bool enableRingReuse = false;                           // PS2X_GS_DX11_RING_REUSE: 0..1
    bool enableD1D2 = false;                                // PS2X_GS_DX11_D1D2: 0..1
    bool enableGpuTiming = false;                           // PS2X_GS_DX11_GPU_TIMING: 0..1

    uint32_t clutSlots = 64;                                // PS2X_GS_DX11_CLUT_SLOTS: [8,256] pow2
    bool enablePerfProbe = false;                           // PS2X_GS_DX11_PERF_PROBE: 0..1
    uint32_t diagIntervalFrames = 60;                       // PS2X_GS_DX11_DIAG_INTERVAL: [1,3600]
    uint32_t errCheckBudget = 64;                           // PS2X_GS_DX11_ERR_CHECK_BUDGET: [1,4096]

    bool enablePerfLadder = false;                          // PS2X_GS_DX11_PERF_LADDER: 0..1
    uint32_t targetFps = 60;                                // PS2X_GS_DX11_TARGET_FPS: [15,240]
    bool enableCpuAsync = false;                            // PS2X_GS_DX11_CPU_ASYNC: 0..1
    bool useWarpAdapter = false;                            // PS2X_GS_DX11_WARP: 0..1

    // ---- 补读同步追加（reply_21；上游 sec_4.1/4.2 开关口径，一期默认 OFF）----
    uint32_t batchMaxPrims = 256u;     // PS2X_DX11_BATCH_MAX: clamp [1,256]（BATCH=0 时不生效）
    uint32_t skipEmptyMask = 0u;       // PS2X_DX11_SKIP_EMPTY: 0..15 (b0:sprOut b1:sprEmp b2:triDeg b3:triBox; 一期默认0只计数)
    bool enableDynamicRing = false;    // PS2X_DX11_DYNAMIC_RING: primsBuf DYNAMIC+DISCARD 替代 UpdateSubresource
    uint8_t perfProbeMode = 0u;         // PS2X_DX11_PERF_PROBE(0|1|2) / PS2X_DX11_NULL_PS=1(=1); 1/2态【实现待定】
    // 一期诊断开关（默认 OFF，关闭时零 QPC；具体采样字段【实现待定】）
    bool enableFrameDiag = false;       // PS2X_DX11_FRAME_DIAG（增 prims/draws/coveredPx/area/kicks/64哈希/>500ms尖刺）
    bool enablePrimDiag = false;        // PS2X_DX11_PRIM_DIAG（每60帧 Top-3(type,fb,zb,tex)与邻帧顶点哈希）
    bool enableCoveredPx = false;      // PS2X_DX11_COVERED_PX（CPU 几何覆盖估计计入 coveredPx_）
    bool enableHwRtSurvey = false;     // PS2X_DX11_HW_RT_SURVEY（纯计数调研：ZTST/zmask/ABE/ALPHA/ATST/AFAIL/PSM/页重叠）
    uint32_t surveyEvery = 60u;        // PS2X_DX11_SURVEY_EVERY: [1,3600]
    bool enableUpdDiag = false;        // PS2X_DX11_UPD_DIAG（上传路径 QPC 分解）
    uint32_t updEvery = 60u;           // PS2X_DX11_UPD_EVERY: [1,3600]
    // PS2X_DX11_INST_SLOT：一期不做；PS2X_DX11_PRESENT_INTERVAL：二期交换链【实现待定】

    // ---- v2 第二轮补读同步（第 29 轮口径）----
    bool enableShaderCache = false;       // PS2X_DX11_SHADER_CACHE: 0..1（DXBC 磁盘缓存，默认 OFF）
    bool presentFallback = true;          // PS2X_GS_PRESENT_FALLBACK: 非黑像素≤256 时用上下文帧
    bool skipVk = false;                 // PS2X_DX11_SKIP_VK: 本项目无 VK，仅记录口径，不接 Vulkan
    uint32_t ringBytes = 32u * 1024u * 1024u; // PS2X_DX11_RING_BYTES: clamp 16..64 MiB，320B 对齐

    // ---- round2 增量（digest R2-21..R2-81）：新行为默认 ON，env 可回退旧行为 ----
    // R2-1：不在每图元 Flush/Sync/PushGpu，排空只在批边界做一次。
    //       PS2X_DX11_BATCH_DRAIN=0 回退到旧的每图元排空（旧代码保留）。
    bool batchFlushDrain = true;
    // R2-2：脏页按 bbox 像素区间逐行估算，不再整行 fbw*64*bpp 标脏。
    //       PS2X_DX11_PRECISE_PAGES=0 回退整行估算（旧 EstimateTargetPages 保留）。
    bool preciseDirtyPages = true;
    // R2-3：同状态键连续图元合批进一次 Draw(4*n)，状态变化才 flush。
    //       PS2X_DX11_SAME_STATE_BATCH=0 回退逐图元 Draw。
    bool sameStateBatching = false;   // PS2X_DX11_SAME_STATE_BATCH: 0..1（回放验证前保守默认关）
    // R2-4：纹理采样只读副本（SRV）路径；round2-fix 默认 ON，关闭时 tme 仍回退 CPU。
    bool enableTextureSampling = true;  // PS2X_DX11_TEXTURE_SAMPLE: 0..1
    // R2-4：CLUT 256×1 查找表采样（T8/T4 索引）；round2-fix 仍默认 OFF（调色板路径未验）。
    bool enableClutSample = false;      // PS2X_DX11_CLUT_SAMPLE: 0..1
    bool enableCsm2Clut = false;        // PS2X_DX11_CLUT_CSM2: 0..1（默认 0，CSM2 保守回退 CPU）
    // R2-4：放开混合门（走已有 mapBlend/blend state）；round2-fix 默认 ON，不支持组合仍回退。
    bool hwBlendOpen = false;           // PS2X_DX11_HW_BLEND: 0..1（混合未实测前保守默认关）
    // R2-5：Present 仅回拷显示区域/无 GPU 脏页时跳过 PullGpu；PS2X_DX11_REGION_PULL=0 恢复整块回拷。
    bool regionPresentPull = true;
    // Q1：Present 显示路径用双 staging + EVENT 非阻塞异步回读；其他路径/回放比对强制同步。
    //       PS2X_DX11_ASYNC_PULL=1 放开；默认 0 保守同步路径不变。enableCompare 开启时强制同步。
    bool asyncPull = false;
    // R2-6：PS2X_DX11_STATS=1 周期打印 accepted/fallback/reject 计数；默认 OFF。
    bool statsLogging = false;

    // R6-D14：HW_RT resolve 诊断跟踪开关（默认 false；同步 resolve 纪律本身不设关）
    bool resolveTrace = false;

    // R6-D1：边覆盖与重心口径对齐开关（env: PS2X_DX11_EDGE_COVERAGE，默认 false/0 保持旧路径零改动）
    bool enableEdgeCoverage = false;

    // R6-D2：非索引纹理经 C++ GSMem 解 swizzle 上传 + HLSL Load 采样（env: PS2X_DX11_TEX_MIRROR_LAYOUT，默认 0）
    bool enableTexMirrorLayout = false;
    // R6-D3：CT16 / CT16S swizzle 地址（env: PS2X_DX11_SWIZZLE_C16，默认 0）
    bool enableSwizzleC16 = false;
    // R6-D3：Z32 / Z24 swizzle 地址（env: PS2X_DX11_SWIZZLE_Z32，默认 0）
    bool enableSwizzleZ32 = false;
    // Q2-②：I_Z32 / Z24 DX 深度写与深度测试最小路径（env: PS2X_DX11_Z32_DEPTH，默认 0；关时走现有 CPU 回退逐项一致）
    bool enableZ32Depth = false;

    // R6-D5：DX11 纹理镜像增量同步（env: PS2X_DX11_INCREMENTAL_MIRROR，默认 false/0 沿用整块 CopyResource）
    bool incrementalTextureMirror = false;

    // Q6：V2 batcher + 独立 shader 族子系统（env: PS2X_DX11_BATCHER_V2，默认 0；子开关同样默认 0）
    bool useBatcherV2 = false;            // PS2X_DX11_BATCHER_V2
    bool useBatcherV2SpriteIb = false;    // PS2X_DX11_BATCHER_V2_SPRITE_IB
    bool useBatcherV2UavInst = false;     // PS2X_DX11_BATCHER_V2_UAV_INST
    bool useBatcherV2Swizzle = false;     // PS2X_DX11_TEX_SWIZZLE（回执默认 1；本轮按默认关约束下调为 0）
    uint32_t useBatcherV2MaxPrims = 256u; // PS2X_DX11_BATCHER_V2_MAX_PRIMS: [1,1024]

    // D9：present helper 一期封装/自检（env: PS2X_DX11_PRESENT_HELPER，默认 0；关时零额外拷贝与行为变化）
    bool usePresentHelper = false;
};

const GSDx11Config &LoadGSDx11ConfigFromEnv();

inline bool IsDx11BackendRequestedFromEnv() noexcept
{
    return LoadGSDx11ConfigFromEnv().backend == GSDx11BackendChoice::Dx11;
}

inline const char *FailTestModeName(GSDx11FailTestMode mode) noexcept
{
    switch (mode)
    {
    case GSDx11FailTestMode::Context: return "context";
    case GSDx11FailTestMode::Shaders: return "shaders";
    case GSDx11FailTestMode::None:
    default: return "none";
    }
}
