#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace ps2x::ee
{

// EE 重编译快路径运行期/发射期统一配置（全部默认关闭，零热路径 getenv）
struct EeRecompConfig
{
    bool fastDispatch = false;   // PS2X_RECOMP_FAST_DISPATCH=1：去逐指令 ctx->pc 写回与快速直跳
    bool nativeState = false;    // PS2X_RECOMP_NATIVE_STATE=1：启用原生热状态缓存
    bool closedLoop = false;     // PS2X_RECOMP_CLOSED_LOOP=1：启用块内/调度闭合循环
    bool safepoints = false;     // PS2X_RECOMP_SAFEPOINTS=1：启用回边与边界安全点检查
    uint32_t sliceCycles = 0u;   // PS2X_RECOMP_SLICE_CYCLES=<N>：0 表示使用默认切片周期 4096

    static constexpr uint32_t kDefaultSliceCycles = 4096u;

    uint32_t effectiveSliceCycles() const noexcept
    {
        return sliceCycles != 0u ? sliceCycles : kDefaultSliceCycles;
    }

    bool anyFastPathEnabled() const noexcept
    {
        return fastDispatch || nativeState || closedLoop || safepoints;
    }
};

namespace detail
{
inline bool parseEnvBool(const char *name) noexcept
{
    const char *raw = std::getenv(name);
    if (raw == nullptr)
        return false;
    return std::strcmp(raw, "1") == 0 ||
           std::strcmp(raw, "true") == 0 ||
           std::strcmp(raw, "TRUE") == 0 ||
           std::strcmp(raw, "on") == 0;
}

inline uint32_t parseEnvUint32(const char *name) noexcept
{
    const char *raw = std::getenv(name);
    if (raw == nullptr || raw[0] == '\0')
        return 0u;
    char *endPtr = nullptr;
    unsigned long val = std::strtoul(raw, &endPtr, 10);
    if (endPtr == raw || val > 0xFFFFFFFFul)
        return 0u;
    return static_cast<uint32_t>(val);
}
} // namespace detail

// 进程级单次解析，热路径直接读取常引用，避免重复 getenv 开销
inline const EeRecompConfig &GetEeRecompConfigOnce() noexcept
{
    static const EeRecompConfig kConfig = []() noexcept {
        EeRecompConfig cfg{};
        cfg.fastDispatch = detail::parseEnvBool("PS2X_RECOMP_FAST_DISPATCH");
        cfg.nativeState = detail::parseEnvBool("PS2X_RECOMP_NATIVE_STATE");
        cfg.closedLoop = detail::parseEnvBool("PS2X_RECOMP_CLOSED_LOOP");
        cfg.safepoints = detail::parseEnvBool("PS2X_RECOMP_SAFEPOINTS");
        cfg.sliceCycles = detail::parseEnvUint32("PS2X_RECOMP_SLICE_CYCLES");
        return cfg;
    }();
    return kConfig;
}

} // namespace ps2x::ee