// File: ps2xRuntime/include/runtime/gs/dx11/gs_dx11_perf_ladder.h
// 来源：reply_06（基础状态机，r_063421df0364ed08/rc_bfa01ccd048b2404，4 Neon）
//       + reply_23（口径并列常量命名空间，r_36927193618e4233/rc_912e3ec2b93fca70，4 Neon）
// 注意：两份口径并列，落地前以本机实测为准，不预设 auto 可用；一期 PERF_LADDER=0 默认关。
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>

class GSDx11PerfLadder
{
public:
    static constexpr std::array<float, 6> kScales = {0.35f, 0.45f, 0.55f, 0.70f, 0.85f, 1.00f};
    static constexpr uint32_t kDeadbandFrames = 3u;
    static constexpr uint64_t kDownCooldownMs = 2000ull;
    static constexpr uint64_t kUpCooldownMs = 6000ull;
    static constexpr uint64_t kStableWindowMs = 3000ull;
    static constexpr uint64_t kStableLockMs = 10000ull;

    explicit GSDx11PerfLadder(uint32_t targetFps = 60u) noexcept
        : targetFps_(targetFps == 0u ? 60u : targetFps)
    {
    }

    void Reset(uint32_t initialIndex = static_cast<uint32_t>(kScales.size() - 1u)) noexcept
    {
        index_ = initialIndex < kScales.size() ? initialIndex : static_cast<uint32_t>(kScales.size() - 1u);
        prevScale_ = kScales[index_];
        lastFps_ = 0.0f;
        changedThisUpdate_ = false;
        downStreak_ = 0u;
        upStreak_ = 0u;
        lastNowMs_ = 0ull;
        lastChangeMs_ = 0ull;
        stableSinceMs_ = 0ull;
        lockedUntilMs_ = 0ull;
        hasTimestamp_ = false;
        hasChangedOnce_ = false;
        invalidInputs_ = 0u;
    }

    void Update(float fps, uint64_t nowMs) noexcept
    {
        changedThisUpdate_ = false;
        prevScale_ = kScales[index_];

        if (!std::isfinite(fps) || fps <= 0.0f)
        {
            ++invalidInputs_;
            downStreak_ = 0u;
            upStreak_ = 0u;
            return;
        }
        lastFps_ = fps;

        if (!hasTimestamp_ || nowMs < lastNowMs_)
        {
            hasTimestamp_ = true;
            lastNowMs_ = nowMs;
            stableSinceMs_ = nowMs;
        }
        else
        {
            lastNowMs_ = nowMs;
        }

        const float target = static_cast<float>(targetFps_);
        if (fps < (target - 2.0f))
        {
            ++downStreak_;
            upStreak_ = 0u;
            stableSinceMs_ = nowMs;
        }
        else if (fps > (target + 1.0f))
        {
            ++upStreak_;
            downStreak_ = 0u;
            stableSinceMs_ = nowMs;
        }
        else
        {
            downStreak_ = 0u;
            upStreak_ = 0u;
            if (nowMs >= lockedUntilMs_ && (nowMs - stableSinceMs_) >= kStableWindowMs)
            {
                lockedUntilMs_ = nowMs + kStableLockMs;
            }
            return;
        }

        if (nowMs < lockedUntilMs_) return;

        if (downStreak_ >= kDeadbandFrames && index_ > 0u)
        {
            if (!hasChangedOnce_ || (nowMs - lastChangeMs_) >= kDownCooldownMs)
            {
                applyTransition(index_ - 1u, nowMs);
            }
        }
        else if (upStreak_ >= kDeadbandFrames && index_ + 1u < kScales.size())
        {
            if (!hasChangedOnce_ || (nowMs - lastChangeMs_) >= kUpCooldownMs)
            {
                applyTransition(index_ + 1u, nowMs);
            }
        }
    }

    float CurrentScale() const noexcept { return kScales[index_]; }
    bool ChangedThisUpdate() const noexcept { return changedThisUpdate_; }
    uint32_t invalidInputs() const noexcept { return invalidInputs_; }

    void FormatLog(char *out, size_t cap) const noexcept
    {
        if (out == nullptr || cap == 0u) return;
        std::snprintf(out, cap, "%.2f -> %.2f (fps %.1f, target %u)",
                      static_cast<double>(prevScale_), static_cast<double>(kScales[index_]),
                      static_cast<double>(lastFps_), targetFps_);
    }

private:
    void applyTransition(uint32_t nextIdx, uint64_t nowMs) noexcept
    {
        prevScale_ = kScales[index_];
        index_ = nextIdx;
        changedThisUpdate_ = true;
        downStreak_ = 0u;
        upStreak_ = 0u;
        lastChangeMs_ = nowMs;
        stableSinceMs_ = nowMs;
        hasChangedOnce_ = true;
    }

    uint32_t targetFps_ = 60u;
    uint32_t index_ = static_cast<uint32_t>(kScales.size() - 1u);
    float prevScale_ = 1.00f;
    float lastFps_ = 0.0f;
    bool changedThisUpdate_ = false;
    uint32_t downStreak_ = 0u;
    uint32_t upStreak_ = 0u;
    uint64_t lastNowMs_ = 0ull;
    uint64_t lastChangeMs_ = 0ull;
    uint64_t stableSinceMs_ = 0ull;
    uint64_t lockedUntilMs_ = 0ull;
    bool hasTimestamp_ = false;
    bool hasChangedOnce_ = false;
    uint32_t invalidInputs_ = 0u;
};

// 自适应分辨率梯子口径并列声明（reply_23，补读同步）：
//   口径 A（本地状态机实现，见上 GSDx11PerfLadder）：6 档，按目标 FPS 绝对偏移降/升档，2s/6s 冷却，稳 3s 锁 10s
//   口径 B（上游补篇记录）：13 档，按目标占比 <92% / >97% 降/升档，15s 锁定期防抖动
// 【重要】两份口径并列，落地前以本机实测为准，不预设 auto 可用；一期 PERF_LADDER=0 默认关闭。
namespace gs_dx11_ladder_profiles
{
// 口径 A（本地 6 档）
inline constexpr std::array<float, 6> kProfileAScales = {0.35f, 0.45f, 0.55f, 0.70f, 0.85f, 1.00f};
inline constexpr float kProfileADownDeltaFps = 2.0f;   // fps < target - 2
inline constexpr float kProfileAUpDeltaFps   = 1.0f;   // fps > target + 1
inline constexpr uint32_t kProfileADownCooldownSec = 2u;
inline constexpr uint32_t kProfileAUpCooldownSec   = 6u;
inline constexpr uint32_t kProfileAStableWindowSec = 3u;
inline constexpr uint32_t kProfileALockSec         = 10u;

// 口径 B（上游 13 档，仅留档对照【实现待定】）
inline constexpr std::array<float, 13> kProfileBScales = {
    0.35f, 0.40f, 0.50f, 0.60f, 0.70f, 0.80f, 0.90f, 1.00f, 1.15f, 1.30f, 1.50f, 1.75f, 2.00f};
inline constexpr float kProfileBDownRatio = 0.92f;
inline constexpr float kProfileBUpRatio   = 0.97f;
inline constexpr uint32_t kProfileBLockSec = 15u;
} // namespace gs_dx11_ladder_profiles
