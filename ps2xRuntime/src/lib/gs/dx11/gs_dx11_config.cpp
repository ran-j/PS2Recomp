// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_config.cpp
// 来源：reply_05（r_3feae65422dedc5e/rc_c0616bb33dbe25d3，4 Neon）基础解析
//       + reply_21（补读同步追加上游别名与新项，r_fb9772423daa866e/rc_7ad6b01671118d6a，4 Neon）
#include "runtime/gs/dx11/gs_dx11_config.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <string>

namespace
{
std::string ReadEnvRaw(const char *name)
{
    if (name == nullptr) return {};
#if defined(_MSC_VER)
    char *buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) return {};
    std::string out(buf);
    std::free(buf);
    return out;
#else
    const char *val = std::getenv(name);
    return val != nullptr ? std::string(val) : std::string{};
#endif
}

std::string NormalizeToken(std::string s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) s.pop_back();
    for (char &ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

bool ParseBoolEnv(const char *name, bool defaultVal)
{
    const std::string t = NormalizeToken(ReadEnvRaw(name));
    if (t.empty()) return defaultVal;
    if (t == "1" || t == "true" || t == "yes" || t == "on") return true;
    if (t == "0" || t == "false" || t == "no" || t == "off") return false;
    return defaultVal;
}

uint32_t ParseUintClampedEnv(const char *name, uint32_t defaultVal, uint32_t minVal, uint32_t maxVal)
{
    const std::string t = NormalizeToken(ReadEnvRaw(name));
    if (t.empty() || t[0] == '-' || t[0] == '+') return defaultVal;
    char *endPtr = nullptr;
    const unsigned long parsed = std::strtoul(t.c_str(), &endPtr, 10);
    if (endPtr == t.c_str() || *endPtr != '\0') return defaultVal;
    const uint32_t val = static_cast<uint32_t>(
        std::min<unsigned long>(parsed, std::numeric_limits<uint32_t>::max()));
    return std::clamp(val, minVal, maxVal);
}

uint32_t RoundUpPow2(uint32_t v) noexcept
{
    if (v <= 1u) return 1u;
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

GSDx11Config ParseAllConfigFromEnv()
{
    GSDx11Config cfg{};
    const std::string backendTok = NormalizeToken(ReadEnvRaw("PS2X_GS_BACKEND"));
    if (backendTok == "dx11") cfg.backend = GSDx11BackendChoice::Dx11;
    else if (backendTok == "cpu") cfg.backend = GSDx11BackendChoice::Cpu;

    cfg.enableCompare = ParseBoolEnv("PS2X_GS_COMPARE", false);
    cfg.compareTolerance = ParseUintClampedEnv("PS2X_GS_COMPARE_TOLERANCE", 0u, 0u, 255u);

    const std::string failTok = NormalizeToken(ReadEnvRaw("PS2X_GS_FAIL_TEST"));
    if (failTok == "context") cfg.failTest = GSDx11FailTestMode::Context;
    else if (failTok == "shaders") cfg.failTest = GSDx11FailTestMode::Shaders;

    cfg.enableHwRt = ParseBoolEnv("PS2X_GS_DX11_HW_RT", false);
    cfg.enableBatching = ParseBoolEnv("PS2X_GS_DX11_BATCH", false);
    cfg.enableRingReuse = ParseBoolEnv("PS2X_GS_DX11_RING_REUSE", false);
    cfg.enableD1D2 = ParseBoolEnv("PS2X_GS_DX11_D1D2", false);
    cfg.enableGpuTiming = ParseBoolEnv("PS2X_GS_DX11_GPU_TIMING", false);

    const uint32_t rawClut = ParseUintClampedEnv("PS2X_GS_DX11_CLUT_SLOTS", 64u, 8u, 256u);
    cfg.clutSlots = std::clamp(RoundUpPow2(rawClut), 8u, 256u);

    cfg.enablePerfProbe = ParseBoolEnv("PS2X_GS_DX11_PERF_PROBE", false);
    cfg.diagIntervalFrames = ParseUintClampedEnv("PS2X_GS_DX11_DIAG_INTERVAL", 60u, 1u, 3600u);
    cfg.errCheckBudget = ParseUintClampedEnv("PS2X_GS_DX11_ERR_CHECK_BUDGET", 64u, 1u, 4096u);
    cfg.enablePerfLadder = ParseBoolEnv("PS2X_GS_DX11_PERF_LADDER", false);
    cfg.targetFps = ParseUintClampedEnv("PS2X_GS_DX11_TARGET_FPS", 60u, 15u, 240u);
    cfg.enableCpuAsync = ParseBoolEnv("PS2X_GS_DX11_CPU_ASYNC", false);
    cfg.useWarpAdapter = ParseBoolEnv("PS2X_GS_DX11_WARP", false);

    // ---- 补读同步追加（reply_21）：上游别名 + 新诊断项 ----
    // 别名：PS2X_GS_DX11=1（GS 后端）与 PS2X_DX11=1（present 路径口径，sec_4.2）同义启用 DX11
    if (ParseBoolEnv("PS2X_GS_DX11", false) || ParseBoolEnv("PS2X_DX11", false))
        cfg.backend = GSDx11BackendChoice::Dx11;
    if (!ReadEnvRaw("PS2X_DX11_BATCH").empty())
        cfg.enableBatching = ParseBoolEnv("PS2X_DX11_BATCH", cfg.enableBatching);
    cfg.batchMaxPrims = ParseUintClampedEnv("PS2X_DX11_BATCH_MAX", 256u, 1u, 256u);
    if (!ReadEnvRaw("PS2X_DX11_STAT_EVERY").empty())
    {
        const uint32_t statN = ParseUintClampedEnv("PS2X_DX11_STAT_EVERY", 10u, 0u, 3600u);
        cfg.diagIntervalFrames = (statN == 0u) ? 1u : statN;
    }
    cfg.skipEmptyMask = ParseUintClampedEnv("PS2X_DX11_SKIP_EMPTY", 0u, 0u, 15u);
    cfg.enableDynamicRing = ParseBoolEnv("PS2X_DX11_DYNAMIC_RING", false);

    uint32_t probe = ParseUintClampedEnv("PS2X_DX11_PERF_PROBE", cfg.enablePerfProbe ? 1u : 0u, 0u, 2u);
    if (probe == 0u && ParseBoolEnv("PS2X_DX11_NULL_PS", false)) probe = 1u;
    cfg.perfProbeMode = static_cast<uint8_t>(probe);
    cfg.enablePerfProbe = (cfg.perfProbeMode > 0u);

    cfg.enableFrameDiag = ParseBoolEnv("PS2X_DX11_FRAME_DIAG", false);
    cfg.enablePrimDiag = ParseBoolEnv("PS2X_DX11_PRIM_DIAG", false);
    cfg.enableCoveredPx = ParseBoolEnv("PS2X_DX11_COVERED_PX", false);
    cfg.enableHwRtSurvey = ParseBoolEnv("PS2X_DX11_HW_RT_SURVEY", false);
    cfg.surveyEvery = ParseUintClampedEnv("PS2X_DX11_SURVEY_EVERY", 60u, 1u, 3600u);
    cfg.enableUpdDiag = ParseBoolEnv("PS2X_DX11_UPD_DIAG", false);
    cfg.updEvery = ParseUintClampedEnv("PS2X_DX11_UPD_EVERY", 60u, 1u, 3600u);

    // v2：DXBC 磁盘缓存（默认 OFF）、Present 回退帧、跳过 VK（仅口径）、环形缓冲容量
    cfg.enableShaderCache = ParseBoolEnv("PS2X_DX11_SHADER_CACHE", false);
    cfg.presentFallback = ParseBoolEnv("PS2X_GS_PRESENT_FALLBACK", true);
    cfg.skipVk = ParseBoolEnv("PS2X_DX11_SKIP_VK", false);
    const uint32_t minRing = 16u * 1024u * 1024u;
    const uint32_t maxRing = 64u * 1024u * 1024u;
    cfg.ringBytes = ParseUintClampedEnv("PS2X_DX11_RING_BYTES", 32u * 1024u * 1024u, minRing, maxRing);

    // round2 增量：新行为默认 ON，env 可回退（旧实现保留在分支里）
    cfg.batchFlushDrain = ParseBoolEnv("PS2X_DX11_BATCH_DRAIN", true);
    cfg.preciseDirtyPages = ParseBoolEnv("PS2X_DX11_PRECISE_PAGES", true);
    // agx round5 复核（P1-4）：回放逐像素验证前合批保守默认关；env 置 1 可显式放开。
    cfg.sameStateBatching = ParseBoolEnv("PS2X_DX11_SAME_STATE_BATCH", false);
    cfg.enableTextureSampling = ParseBoolEnv("PS2X_DX11_TEXTURE_SAMPLE", true);
    cfg.enableClutSample = ParseBoolEnv("PS2X_DX11_CLUT_SAMPLE", false);
    cfg.enableCsm2Clut = ParseBoolEnv("PS2X_DX11_CLUT_CSM2", false);
    // agx round5 复核（P1-2）：混合双源/alpha>128 翻倍尚未真机逐像素实测，
    // 未实测前默认关，保守回退 CPU 混合；env PS2X_DX11_HW_BLEND=1 可显式开启。
    cfg.hwBlendOpen = ParseBoolEnv("PS2X_DX11_HW_BLEND", false);
    cfg.regionPresentPull = ParseBoolEnv("PS2X_DX11_REGION_PULL", true);
    cfg.asyncPull = ParseBoolEnv("PS2X_DX11_ASYNC_PULL", false);
    cfg.statsLogging = ParseBoolEnv("PS2X_DX11_STATS", false);
    cfg.resolveTrace = ParseBoolEnv("PS2X_DX11_RESOLVE_TRACE", false);
    // R6-D1：PS2X_DX11_EDGE_COVERAGE，默认 0(false)；显式置 1/true 时启用完整 bbox 四边形与 CPU 同口径重心容差
    cfg.enableEdgeCoverage = ParseBoolEnv("PS2X_DX11_EDGE_COVERAGE", false);
    // R6-D2/D3：三项新门控开关默认均关，保留旧路径零改动
    cfg.enableTexMirrorLayout = ParseBoolEnv("PS2X_DX11_TEX_MIRROR_LAYOUT", false);
    // round11 Q5：兼容测试脚本中的 PS2X_GS_SWIZZLE_C16 别名；默认仍为 false（显式 C16 实验）
    cfg.enableSwizzleC16 = ParseBoolEnv("PS2X_DX11_SWIZZLE_C16",
                                        ParseBoolEnv("PS2X_GS_SWIZZLE_C16", false));
    cfg.enableSwizzleZ32 = ParseBoolEnv("PS2X_DX11_SWIZZLE_Z32", false);
    cfg.enableZ32Depth = ParseBoolEnv("PS2X_DX11_Z32_DEPTH", false);
    // R6-D5：增量镜像同步默认关；关时保持每次 flush 整块 CopyResource 零改动
    cfg.incrementalTextureMirror = ParseBoolEnv("PS2X_DX11_INCREMENTAL_MIRROR", false);
    // Q6：V2 batcher 子系统默认关；子开关默认 0（回执 swizzle 默认为 1，按本轮默认关约束下调）
    cfg.useBatcherV2 = ParseBoolEnv("PS2X_DX11_BATCHER_V2", false);
    cfg.useBatcherV2SpriteIb = ParseBoolEnv("PS2X_DX11_BATCHER_V2_SPRITE_IB", false);
    cfg.useBatcherV2UavInst = ParseBoolEnv("PS2X_DX11_BATCHER_V2_UAV_INST", false);
    cfg.useBatcherV2Swizzle = ParseBoolEnv("PS2X_DX11_TEX_SWIZZLE", false);
    cfg.useBatcherV2MaxPrims = ParseUintClampedEnv("PS2X_DX11_BATCHER_V2_MAX_PRIMS", 256u, 1u, 1024u);
    // D9：present helper 一期封装/自检，默认关
    cfg.usePresentHelper = ParseBoolEnv("PS2X_DX11_PRESENT_HELPER", false);
    return cfg;
}
} // namespace

const GSDx11Config &LoadGSDx11ConfigFromEnv()
{
    static const GSDx11Config s_cached = ParseAllConfigFromEnv();
    return s_cached;
}
