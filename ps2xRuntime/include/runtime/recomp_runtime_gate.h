#pragma once

#include "runtime/ee_native_state.h"
#include "runtime/ee_recomp_config.h"
#include "runtime/recomp_fastpath_proto.h"
#include "runtime/recomp_selfcheck.h"

#include <atomic>
#include <cstdint>

namespace ps2x::runtime
{

// S1 最小运行期门控聚合体：集中持有 EE 安全点控制与全局自检熔断器
// 约定：所有快路径（S2 EE / S3 VU1）进入前必须先查询 isEeFastPathAllowed() / isVu1FastPathAllowed()
struct RecompRuntimeGate
{
    ps2x::ee::EeSafepointControl safepointCtrl{};
    ps2x::selfcheck::SelfCheckKillSwitch eeKillSwitch{};
    ps2x::selfcheck::SelfCheckKillSwitch vu1KillSwitch{};
    ps2x::selfcheck::SelfCheckConfig selfCheckCfg{};
    bool initialized = false;

    void initializeOnce() noexcept
    {
        if (initialized)
            return;
        // 单次解析环境变量，热路径严禁 getenv
        selfCheckCfg = ps2x::selfcheck::LoadSelfCheckConfigOnce();
        (void)ps2x::ee::GetEeRecompConfigOnce();
        (void)ps2x::fastpath::FastPathDispatcherProto::probeCpuOnce();
        initialized = true;
    }

    // 供 S2 EE 快路径入口调用：配置开关与熔断器双重门控
    bool isEeFastPathAllowed() const noexcept
    {
        if (eeKillSwitch.isTripped())
            return false;
        const auto &cfg = ps2x::ee::GetEeRecompConfigOnce();
        return cfg.anyFastPathEnabled();
    }

    // 供 S3 VU1 快路径入口调用：仅检查熔断状态（具体启用与层级由 Vu1NativeConfig 决定）
    bool isVu1FastPathAllowed() const noexcept
    {
        return !vu1KillSwitch.isTripped();
    }

    // 任一路径检测到 MustRollbackBug / WatchdogTimeout 时统一触发硬熔断
    void tripEeFastPath() noexcept
    {
        eeKillSwitch.trip();
        // 同时向安全点控制字打入强制回退位，确保正在跑闭合循环的线程立刻退出
        safepointCtrl.raiseFlag(ps2x::ee::kSafepointForceFallback);
        safepointCtrl.fallbackCount.fetch_add(1ull, std::memory_order_relaxed);
    }

    void tripVu1FastPath() noexcept
    {
        vu1KillSwitch.trip();
    }
};

// 进程级单实例访问器（供 PS2Runtime、EeScheduler、VU1Core 共享，避免跨模块传参污染签名）
inline RecompRuntimeGate &GetGlobalRecompGate() noexcept
{
    static RecompRuntimeGate g_gate{};
    return g_gate;
}

} // namespace ps2x::runtime