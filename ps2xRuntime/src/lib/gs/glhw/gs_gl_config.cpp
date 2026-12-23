#include "runtime/gs/glhw/gs_gl_config.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace
{
std::string ToLowerAscii(const std::string &in)
{
    std::string out = in;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool GetEnvStr(const char *name, std::string &out)
{
    out.clear();
#ifdef _WIN32
    char *buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr)
    {
        return false;
    }
    out.assign(buf);
    std::free(buf);
    return !out.empty();
#else
    const char *v = std::getenv(name);
    if (v == nullptr || v[0] == '\0')
    {
        return false;
    }
    out.assign(v);
    return true;
#endif
}

bool GetEnvBool(const char *name, bool defaultVal)
{
    std::string s;
    if (!GetEnvStr(name, s))
    {
        return defaultVal;
    }
    const std::string lower = ToLowerAscii(s);
    if (lower == "1" || lower == "true" || lower == "yes" || lower == "on")
    {
        return true;
    }
    if (lower == "0" || lower == "false" || lower == "no" || lower == "off")
    {
        return false;
    }
    return defaultVal;
}

uint32_t GetEnvU32(const char *name, uint32_t defaultVal, uint32_t minVal, uint32_t maxVal)
{
    std::string s;
    if (!GetEnvStr(name, s))
    {
        return defaultVal;
    }
    char *endPtr = nullptr;
    const unsigned long parsed = std::strtoul(s.c_str(), &endPtr, 10);
    if (endPtr == s.c_str())
    {
        return defaultVal;
    }
    const uint32_t v = static_cast<uint32_t>(parsed);
    return std::clamp(v, minVal, maxVal);
}

uint32_t RoundUpPow2(uint32_t v) noexcept
{
    if (v <= 1u)
    {
        return 1u;
    }
    --v;
    v |= v >> 1u;
    v |= v >> 2u;
    v |= v >> 4u;
    v |= v >> 8u;
    v |= v >> 16u;
    return v + 1u;
}
} // namespace

GSGlConfig LoadGSGlConfigFromEnv()
{
    GSGlConfig cfg{};

    std::string pathStr;
    if (GetEnvStr("PS2X_GL_PATH", pathStr))
    {
        const std::string lower = ToLowerAscii(pathStr);
        if (lower == "auto")
        {
            cfg.requestedPath = GSGlPathMode::Auto;
        }
        else if (lower == "image43")
        {
            cfg.requestedPath = GSGlPathMode::Image43;
        }
        else
        {
            cfg.requestedPath = GSGlPathMode::Fbo33;
        }
    }

    const uint32_t ringMiB = GetEnvU32("PS2X_GL_RING_MB", 4u, 2u, 16u);
    cfg.ringBufferMiB = std::min(16u, RoundUpPow2(ringMiB));

    const uint32_t maxVerts = GetEnvU32("PS2X_GL_MAX_BATCH_VERTS", 12288u, 300u, 65532u);
    cfg.maxBatchVertices = (maxVerts / 3u) * 3u;

    cfg.enablePboReadback = GetEnvBool("PS2X_GL_PBO_READBACK", true);
    cfg.pboNonBlocking = GetEnvBool("PS2X_GL_PBO_NONBLOCK", false);
    cfg.pboCrossSourceBlockingHarvest = GetEnvBool("PS2X_GL_PBO_CROSS_SOURCE_SYNC", false);
    cfg.enablePersistentRing = GetEnvBool("PS2X_GL_PERSISTENT_RING", false);
    cfg.enableDepthTest = GetEnvBool("PS2X_GL_ENABLE_DEPTH", false);

    // 新增开关默认全部 OFF，保持保守回退口径
    cfg.enableDualSourceBlend = GetEnvBool("PS2X_GL_DUAL_SRC_BLEND", false);
    cfg.enableFullRtHostSync = GetEnvBool("PS2X_GL_FULL_RT_SYNC", false);
    // round11 Q1/Q2：默认归一化显示 alpha；置 1 保留 PBO 原始 alpha（alpha 混合契约测试）
    cfg.presentKeepRawAlpha = GetEnvBool("PS2X_GL_PRESENT_KEEP_ALPHA", false);
    const uint32_t maxTex = GetEnvU32("PS2X_GL_MAX_TEX_CACHE", 0u, 0u, 4096u);
    cfg.maxCachedTextures = (maxTex >= 64u) ? maxTex : 0u;

    cfg.enableDiagnostics = GetEnvBool("PS2X_GL_DIAG", false) || GetEnvBool("PS2X_GL_DEBUG", false);
    cfg.diagnosticsIntervalFrames = GetEnvU32("PS2X_GL_DIAG_INTERVAL", 120u, 10u, 3600u);

    std::string failStr;
    if (GetEnvStr("PS2X_GL_FAIL_TEST", failStr))
    {
        const std::string lower = ToLowerAscii(failStr);
        if (lower == "context")
        {
            cfg.failTest = GSGlFailTest::Context;
        }
        else if (lower == "shaders")
        {
            cfg.failTest = GSGlFailTest::Shaders;
        }
        else if (lower == "runtime_loss")
        {
            cfg.failTest = GSGlFailTest::RuntimeLoss;
        }
    }

    GetEnvStr("PS2X_GL_SHADER_DIR", cfg.shaderOverrideDir);
    return cfg;
}