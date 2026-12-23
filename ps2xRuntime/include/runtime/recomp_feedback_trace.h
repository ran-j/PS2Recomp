// File: ps2xRuntime/include/runtime/recomp_feedback_trace.h
// 说明：真实游戏只读 Trace 采集器（默认关、无敏感信息、硬开销熔断自动停采）。
#pragma once

#include "runtime/recomp_feedback.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2x::feedback
{

enum class TraceStopReason : uint32_t
{
    ActiveOrNormalShutdown = 0u,
    DisabledByConfig = 1u,
    MaxFramesReached = 2u,
    MemoryBudgetExceeded = 3u,
    FrameOverheadExceeded = 4u,
    TotalCpuBudgetExceeded = 5u,
};

struct FeedbackTraceConfig
{
    bool enable = false;                         // env: PS2X_FEEDBACK_TRACE_ENABLE (默认 0)
    uint32_t sampleFrameStride = 1u;             // env: PS2X_FEEDBACK_TRACE_STRIDE (默认 1，每帧采)
    uint32_t maxFrames = 72000u;                 // env: PS2X_FEEDBACK_TRACE_MAX_FRAMES (默认 20min@60fps)
    uint32_t maxFrameOverheadUs = 50u;           // env: PS2X_FEEDBACK_TRACE_MAX_FRAME_US (单帧上限 50us)
    uint32_t maxConsecutiveOverruns = 8u;        // 连续超限帧数触发熔断
    uint64_t maxTotalCpuUs = 500000ull;          // env: PS2X_FEEDBACK_TRACE_MAX_CPU_US (累计上限 500ms)
    size_t maxMemoryBytes = 4u * 1024u * 1024u;  // env: PS2X_FEEDBACK_TRACE_MAX_MEM_BYTES (默认 4 MiB)
    std::string outputBinPath;                   // env: PS2X_FEEDBACK_TRACE_OUT (二进制 .ps2trace)
    std::string outputTsvSummaryPath;            // env: PS2X_FEEDBACK_TRACE_TSV_OUT (可选退出汇总 TSV)
};

// 从环境变量加载只读采集配置（默认全部关闭）
const FeedbackTraceConfig &LoadFeedbackTraceConfigFromEnv();

// 定长帧级只读记录（48 字节，无敏感字符串）
struct TraceFrameRecord
{
    uint64_t frameIndex = 0ull;
    float frameTimeMs = 0.0f;
    uint32_t gsPrims = 0u;
    uint32_t gsDraws = 0u;
    uint32_t gsUploadBytes = 0u;
    uint32_t eeDispatches = 0u;
    uint32_t vu1Kicks = 0u;
    uint32_t vu1Stalls = 0u;
    uint32_t fallbackCount = 0u;
    uint32_t promotedCount = 0u;
    uint32_t promotedBytes = 0u;
};
static_assert(sizeof(TraceFrameRecord) == 48, "TraceFrameRecord must be 48 bytes");

// 定长块级聚合只读记录（40 字节，固定开放寻址表，零热路径分配）
struct TraceBlockRecord
{
    uint32_t pcOrKey = 0u;
    uint8_t domain = 0u;
    uint8_t occupied = 0u;
    uint16_t reserved = 0u;
    uint64_t hitCount = 0ull;
    uint64_t totalCycles = 0ull;
    uint32_t fallbackCount = 0u;
    uint32_t lastHitFrame = 0u;
    uint32_t promotedHits = 0u;
    uint32_t pad = 0u;
};
static_assert(sizeof(TraceBlockRecord) == 40, "TraceBlockRecord must be 40 bytes");

class ReadOnlyTraceCollector
{
public:
    static constexpr size_t kBlockTableCapacity = 4096u; // 2 的幂，占 160 KiB

    ReadOnlyTraceCollector() = default;
    ~ReadOnlyTraceCollector();

    ReadOnlyTraceCollector(const ReadOnlyTraceCollector &) = delete;
    ReadOnlyTraceCollector &operator=(const ReadOnlyTraceCollector &) = delete;

    // 初始化只读采集（绑定匿名 codeImageHash64，不存游戏名/路径等敏感信息）
    void Initialize(const FeedbackTraceConfig &cfg, uint64_t codeImageHash64);

    // 关闭并落盘（仅在退出阶段写盘，严禁热路径 I/O）
    void ShutdownAndFlush();

    // 热路径快速判定：关闭或熔断后单条 relaxed 读直接返回
    inline bool IsActive() const noexcept { return active_.load(std::memory_order_relaxed); }

    // 钩子 1：Present 帧边界只读记录（挂接在 Present 返回后、与 RecordFrameAndTick 同位点）
    void OnFramePresent(const FrameTelemetrySample &sample,
                        const RecompFeedbackEngine *engineReadOnly) noexcept;

    // 钩子 2/3：EE 函数/基本块与 VU1 微程序块只读记录
    void OnBlockHit(BlockDomain domain,
                    uint32_t pcOrKey,
                    uint64_t cycles,
                    bool hitPromoted) noexcept;
    void OnBlockFallback(BlockDomain domain, uint32_t pcOrKey) noexcept;

    // 只读观测状态
    TraceStopReason StopReason() const noexcept { return stopReason_.load(std::memory_order_acquire); }
    size_t RecordedFrameCount() const noexcept { return frames_.size(); }
    uint64_t TotalOverheadUs() const noexcept { return totalOverheadUs_; }
    size_t EstimatedMemoryBytes() const noexcept;

private:
    size_t hashSlot(BlockDomain domain, uint32_t pcOrKey) const noexcept;
    TraceBlockRecord *findOrInsertBlock(BlockDomain domain, uint32_t pcOrKey) noexcept;
    void tripCircuitBreaker(TraceStopReason reason) noexcept;
    bool writeBinaryTrace(const std::string &path) const;
    bool writeTsvSummary(const std::string &path) const;

    std::atomic<bool> active_{false};
    std::atomic<TraceStopReason> stopReason_{TraceStopReason::DisabledByConfig};

    FeedbackTraceConfig cfg_{};
    uint64_t codeImageHash64_ = 0ull;
    uint32_t currentFrame_ = 0u;
    uint32_t consecutiveOverruns_ = 0u;
    uint64_t totalOverheadUs_ = 0ull;
    size_t maxFrameCapacity_ = 0u;

    std::vector<TraceFrameRecord> frames_;
    std::array<TraceBlockRecord, kBlockTableCapacity> blockTable_{};
};

} // namespace ps2x::feedback