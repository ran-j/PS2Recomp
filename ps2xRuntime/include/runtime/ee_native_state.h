#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

struct R5900Context;

namespace ps2x::ee
{

// 安全点中断/回退原因位掩码（允许同拍合并多个事件）
enum EeSafepointReason : uint32_t
{
    kSafepointNone           = 0u,
    kSafepointSliceExpired   = 1u << 0, // 周期预算耗尽，需交还 EeScheduler
    kSafepointIrqPending     = 1u << 1, // INT0/INT1/Timer 中断挂起
    kSafepointException      = 1u << 2, // 异常地址/陷阱/SYSCALL/BREAK
    kSafepointCopUnusable    = 1u << 3, // COP0/COP1/COP2 未实现或被禁用
    kSafepointCop0StateWrite = 1u << 4, // MTC0/EI/DI/ERET 改变特权或中断屏蔽状态
    kSafepointSmcDirty       = 1u << 5, // 自修改代码或 I-Cache 失效，需重查分派表
    kSafepointMissingFunc    = 1u << 6, // 目标 PC 未静态重编译，回退解释器
    kSafepointForceFallback  = 1u << 7, // 自检或 kill-switch 强制回退
};

// 原生热状态布局（64B cache line 对齐，适配 Haswell L1D 32KB 8-way）
// 约定：
// - 必须跨函数/安全点持久同步的状态：gprLo[32]（64位标量热路径）、fpu[32]、fpuAcc、fcr31、hiLo、pc、cop0Status
// - 可在基本块内提升为 C++ 局部变量的状态：pcLocal、cycleBudgetLocal、高频标量 GPR（$v0-$v1/$a0-$a3/$t0-$t9/$s0-$s7）
// - 128-bit MMI 高 64 位与非热 COP0 寄存器直接留在 R5900Context，避免无谓拷贝带宽（DDR3-1333 珍贵）
struct alignas(64) EeNativeHotState
{
    // Cache line 0..3: 32 个 GPR 的低 64 位（R5900 绝大多数整数/指针/分支仅触及低 64 位）
    std::array<uint64_t, 32> gprLo{};

    // Cache line 4..5: 32 个单精度 FPU 寄存器
    std::array<float, 32> fpr{};

    // Cache line 6: 累加器、乘除高低位、控制标志与周期账本
    float fpuAcc = 0.0f;
    uint32_t fcr31 = 0u;
    uint64_t lo = 0ull;
    uint64_t hi = 0ull;
    uint32_t pc = 0u;
    uint32_t cop0Status = 0u;
    uint32_t pendingCycles = 0u;
    uint32_t sliceLimit = 4096u;
    uint32_t dirtyMask = 0u;     // bit0=gprLo脏, bit1=fpr脏, bit2=hilo脏
    uint32_t lastSafepoint = kSafepointNone;
};

// 安全点共享原子状态（由 PS2Runtime 持有，供生成代码回边无锁快速轮询）
struct alignas(64) EeSafepointControl
{
    std::atomic<uint32_t> pendingFlags{kSafepointNone}; // 中断/SMC/强制回退的合并标志
    std::atomic<uint64_t> smcEpoch{0ull};               // 代码页写入/SYNCI 时递增，用于失效检测
    std::atomic<uint64_t> safepointHits{0ull};          // 调度回归计数
    std::atomic<uint64_t> fallbackCount{0ull};          // 回退到旧分派/解释器次数

    inline bool hasUrgentEvent() const noexcept
    {
        return pendingFlags.load(std::memory_order_acquire) != kSafepointNone;
    }

    inline void raiseFlag(EeSafepointReason reason) noexcept
    {
        pendingFlags.fetch_or(static_cast<uint32_t>(reason), std::memory_order_release);
    }

    inline void clearFlag(EeSafepointReason reason) noexcept
    {
        pendingFlags.fetch_and(~static_cast<uint32_t>(reason), std::memory_order_release);
    }

    inline void notifyCodeModified() noexcept
    {
        smcEpoch.fetch_add(1ull, std::memory_order_acq_rel);
        raiseFlag(kSafepointSmcDirty);
    }
};

// 通用桥接模板：通过编译期适配访问 R5900Context，不强绑具体字段命名细节
// 使用前提：调用方翻译单元已包含完整 R5900Context 定义
template <typename ContextT>
inline void SyncHotStateFromContext(EeNativeHotState &hot, const ContextT &ctx) noexcept
{
    // 仅在函数入口/安全点恢复后执行；保证 r0 恒为 0
    hot.gprLo[0] = 0ull;
    for (size_t i = 1; i < 32; ++i)
    {
        // R5900Context::r[i] 通常为 128-bit union/struct，取低 64 位
        std::memcpy(&hot.gprLo[i], &ctx.r[i], sizeof(uint64_t));
    }
    std::memcpy(hot.fpr.data(), &ctx.f[0], sizeof(float) * 32u);
    hot.fpuAcc = ctx.fpu_acc;
    hot.fcr31 = ctx.fcr31;
    hot.lo = ctx.lo;
    hot.hi = ctx.hi;
    hot.pc = ctx.pc;
    hot.dirtyMask = 0u;
}

template <typename ContextT>
inline void FlushHotStateToContext(const EeNativeHotState &hot, ContextT &ctx) noexcept
{
    // 函数出口/MMIO/异常/安全点前调用，把热镜像精确写回规范上下文
    if ((hot.dirtyMask & 1u) != 0u)
    {
        for (size_t i = 1; i < 32; ++i)
        {
            std::memcpy(&ctx.r[i], &hot.gprLo[i], sizeof(uint64_t));
        }
    }
    if ((hot.dirtyMask & 2u) != 0u)
    {
        std::memcpy(&ctx.f[0], hot.fpr.data(), sizeof(float) * 32u);
        ctx.fpu_acc = hot.fpuAcc;
        ctx.fcr31 = hot.fcr31;
    }
    if ((hot.dirtyMask & 4u) != 0u)
    {
        ctx.lo = hot.lo;
        ctx.hi = hot.hi;
    }
    ctx.pc = hot.pc;
}

// 轻量级 RAII 作用域：确保异常/提前 return 时热状态不丢失
template <typename ContextT>
class EeNativeStateScope
{
public:
    EeNativeStateScope(EeNativeHotState &hot, ContextT &ctx, bool enabled) noexcept
        : m_hot(hot), m_ctx(ctx), m_enabled(enabled)
    {
        if (m_enabled)
            SyncHotStateFromContext(m_hot, m_ctx);
    }

    ~EeNativeStateScope() noexcept
    {
        if (m_enabled)
            FlushHotStateToContext(m_hot, m_ctx);
    }

    EeNativeStateScope(const EeNativeStateScope &) = delete;
    EeNativeStateScope &operator=(const EeNativeStateScope &) = delete;

private:
    EeNativeHotState &m_hot;
    ContextT &m_ctx;
    bool m_enabled = false;
};

} // namespace ps2x::ee