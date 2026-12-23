#pragma once

#include <cstdint>
#include <string>

enum class GSGlPathMode : uint8_t
{
    CpuFallback = 0,
    Auto = 1,
    Fbo33 = 2,
    // [待实测 / 未验证路径，默认 OFF] 依赖 GL 4.2+ ARB_shader_image_load_store 与 GLSL 430
    Image43 = 3,
};

enum class GSGlFailTest : uint8_t
{
    None = 0,
    Context = 1,
    Shaders = 2,
    RuntimeLoss = 3,
};

struct GSGlConfig
{
    // 能力分级：GL 4.6→4.3 逐级尝试（向下兼容至 GL 3.3 Core 基线）；GLSL 430（可选）/ GLSL 330（基线）；无硬件渲染器回退 CPU
    GSGlPathMode requestedPath = GSGlPathMode::Fbo33;

    // 环形 VBO 总容量（MiB），解析时 clamp 到 [2, 16] 且向上取 2 的幂
    uint32_t ringBufferMiB = 4u;

    // 单批最大顶点数，解析时 clamp 到 [300, 65532] 且向下取 3 的倍数
    uint32_t maxBatchVertices = 12288u;

    // 双 PBO 异步显示矩形读回（默认 ON；置 0 退回同步读回用于排障对照）
    bool enablePboReadback = true;

    // [待实测 / 未验证路径，默认 OFF] 上一帧 PBO 围栏未就绪时直接复用旧帧避免等待
    bool pboNonBlocking = false;

    // [默认 OFF] env: PS2X_GL_PBO_CROSS_SOURCE_SYNC=1
    // pboNonBlocking=true 且发生跨源 FBP 切换时，是否对新源首帧强制阻塞收割本帧 PBO；
    // 默认 0 走保守回退：跨源切帧先拉回显示区脏页再由 CPU 产出并回填权威 sourceFbp，零错帧零漏绘。
    bool pboCrossSourceBlockingHarvest = false;

    // [待实测 / 未验证路径，默认 OFF] 需 GL_ARB_buffer_storage；实测未证明正收益前不翻默认
    bool enablePersistentRing = false;

    // [待实测 / 未验证路径，默认 OFF] 需核实仓库内 GSCpuBackend 的 GSZbufReg::zmask 位极性后方可开启
    bool enableDepthTest = false;

    // [默认 OFF] GL 3.3 Core 双源混合（index=0 写未缩放 Alpha，index=1 供 GL_SRC1_ALPHA 2x 混合）；
    // 关闭时 CT32 写 Alpha 的 SrcAlpha* 混合保序回退 CPU，确保目的 Alpha 不被翻倍破坏。
    bool enableDualSourceBlend = false;

    // [默认 0=呈现 alpha 归一化] PS2X_GL_PRESENT_KEEP_ALPHA=1 时保留 PBO 原始 alpha，
    // 用于 alpha 混合/双源输出契约测试；默认 0 与 GSCpuBackend 单 CRT 呈现一致（显示帧 alpha=255）。
    bool presentKeepRawAlpha = false;

    // [默认 OFF] 排障回退开关：置 1 时 RT host 脏页同步退回整张 RT 上传（仅在 RT 无 GPU 脏页时安全）
    bool enableFullRtHostSync = false;

    // [默认 0=不淘汰] 可选纹理缓存 LRU 上限（directTexCache_ / paletteTexCache_ 各自上限，设 >=64 启用）
    uint32_t maxCachedTextures = 0u;

    // 诊断开关默认 OFF；关闭时热路径仅做单次 bool 读 + 预测分支，不做字符串扫描
    bool enableDiagnostics = false;
    uint32_t diagnosticsIntervalFrames = 120u;

    // 故障注入探测钩子（PS2X_GL_FAIL_TEST=none|context|shaders|runtime_loss），默认关闭
    GSGlFailTest failTest = GSGlFailTest::None;

    // 可选外部 GLSL 覆盖目录（PS2X_GL_SHADER_DIR）；为空时使用内嵌着色器源码
    std::string shaderOverrideDir;
};

GSGlConfig LoadGSGlConfigFromEnv();