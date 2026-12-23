// File: ps2xRuntime/include/runtime/recomp_feedback.h
// 说明：统一遥测环形缓冲、热点开放寻址表、后台单线程增量提升与安全点提交、
//       PGO 二进制落盘与符号排序导出、白名单自适应热切与退化回退引擎。
#pragma once

#include "runtime/gs/dx11/gs_dx11_config.h"
#include "runtime/recomp_feedback_config.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ps2x::feedback
{

enum class BlockDomain : uint8_t
{
    EeFunction = 0,
    EeBasicBlock = 1,
    Vu1MicroBlock = 2,
};

enum class HotBlockState : uint8_t
{
    Empty = 0,
    Cold = 1,
    Candidate = 2,
    Promoting = 3,
    Promoted = 4,
    Cooldown = 5,
    Blacklisted = 6,
};

enum class ExecutionTier : uint8_t
{
    Tier0Baseline = 0, // 解释器/慢路径
    Tier1FastPath = 1, // 轻量特化/直调缓存/VU1 O1-O2
    Tier2Fused = 2,    // 高阶特化/VU1 O4 + UndoLog
};

enum class FallbackReason : uint8_t
{
    None = 0,
    GuardReject = 1,
    ReservedOp = 2,
    ConflictOrHazard = 3,
    GuestException = 4,
    UnsupportedBlendOrClut = 5,
    CompareForcedSync = 6,
};

// 单帧遥测样本（64 字节，严格对齐单条缓存行，避免伪共享与 L3 膨胀）
struct alignas(64) FrameTelemetrySample
{
    uint64_t frameIndex = 0ull;
    uint64_t timestampUs = 0ull;
    float frameTimeMs = 0.0f;
    uint32_t gsPrims = 0u;
    uint32_t gsDraws = 0u;
    uint32_t gsUploadBytes = 0u;
    uint32_t gsReadbackBytes = 0u;
    uint32_t eeDispatches = 0u;
    uint32_t vu1Kicks = 0u;
    uint32_t vu1Stalls = 0u;
    uint32_t fallbackCount = 0u;
    uint8_t backendChoice = 0u; // 0=Cpu, 1=Dx11
    uint8_t reserved[11]{};
};
static_assert(sizeof(FrameTelemetrySample) == 64, "FrameTelemetrySample must fit in 64 bytes");

// 周期窗口聚合统计（每 windowFrames 帧计算一次）
struct WindowAggregate
{
    uint64_t endFrameIndex = 0ull;
    uint32_t sampleCount = 0u;
    float avgFrameMs = 0.0f;
    float p50FrameMs = 0.0f;
    float p95FrameMs = 0.0f;
    float p99FrameMs = 0.0f;
    float maxFrameMs = 0.0f;
    uint64_t totalFallbackCount = 0ull;
    uint64_t totalGsDraws = 0ull;
    uint64_t totalGsPrims = 0ull;
    uint64_t totalVu1Stalls = 0ull;
    uint32_t overheadUs = 0u; // 本次聚合耗时（用于验收 < 200us 上限）
};

// 热点块键值（禁止使用游戏名或硬编码特定地址；完全基于运行时 PC/块标识与代码版本）
struct HotBlockKey
{
    BlockDomain domain = BlockDomain::EeBasicBlock;
    uint32_t pcOrKey = 0u;
    uint32_t codeEpoch = 0u;

    bool operator==(const HotBlockKey &rhs) const noexcept
    {
        return domain == rhs.domain && pcOrKey == rhs.pcOrKey && codeEpoch == rhs.codeEpoch;
    }
};

// 不可变提升产物（由后台线程构造，主线程安全点原子交接）
struct PromotedArtifact
{
    HotBlockKey key{};
    uint64_t codeHash64 = 0ull;
    uint64_t configEpoch = 0ull;
    ExecutionTier tier = ExecutionTier::Tier1FastPath;
    void *fastEntryPtr = nullptr; // 指向特化 C++ 快路径或分派描述符，仅只读共享
    uint32_t estimatedByteSize = 0u;
};

// 热点表条目（精确 64 字节对齐，4096 槽位 = 256 KiB；promoted 采用原子指针支持单写者/只读共享）
struct alignas(64) HotBlockEntry
{
    uint64_t codeHash64 = 0ull;                                // offset 0..7
    uint64_t totalCycles = 0ull;                               // offset 8..15
    std::atomic<const PromotedArtifact *> promoted{nullptr};   // offset 16..23（主线程安全点 release 写，热路径 acquire 读）
    uint32_t pcOrKey = 0u;                                     // offset 24..27
    uint32_t codeEpoch = 0u;                                   // offset 28..31
    uint32_t hitCount = 0u;                                    // offset 32..35
    uint32_t lastHitFrame = 0u;                                // offset 36..39
    uint32_t branchTaken = 0u;                                 // offset 40..43
    uint32_t branchNotTaken = 0u;                              // offset 44..47
    uint32_t cooldownUntilFrame = 0u;                          // offset 48..51
    uint16_t fallbackCount = 0u;                               // offset 52..53
    uint16_t demotionCount = 0u;                               // offset 54..55
    BlockDomain domain = BlockDomain::EeBasicBlock;            // offset 56
    HotBlockState state = HotBlockState::Empty;                // offset 57
    ExecutionTier tier = ExecutionTier::Tier0Baseline;         // offset 58
    uint8_t pad[5]{};                                          // offset 59..63

    HotBlockKey Key() const noexcept { return HotBlockKey{domain, pcOrKey, codeEpoch}; }

    // 显式复位（因含 std::atomic 成员，禁止默认拷贝赋值）
    void Clear() noexcept
    {
        codeHash64 = 0ull;
        totalCycles = 0ull;
        promoted.store(nullptr, std::memory_order_release);
        pcOrKey = 0u;
        codeEpoch = 0u;
        hitCount = 0u;
        lastHitFrame = 0u;
        branchTaken = 0u;
        branchNotTaken = 0u;
        cooldownUntilFrame = 0u;
        fallbackCount = 0u;
        demotionCount = 0u;
        domain = BlockDomain::EeBasicBlock;
        state = HotBlockState::Empty;
        tier = ExecutionTier::Tier0Baseline;
    }
};
static_assert(sizeof(HotBlockEntry) == 64, "HotBlockEntry must be exactly 64 bytes");

// 后台提升请求
struct PromotionRequest
{
    HotBlockKey key{};
    uint64_t codeHash64 = 0ull;
    uint64_t configEpoch = 0ull;
    ExecutionTier targetTier = ExecutionTier::Tier1FastPath;
};

// 固定容量无锁 SPSC 环形队列（主线程 <-> 单后台提升线程，零堆分配）
template <typename T, size_t CapacityPow2>
class SpscRingQueue
{
    static_assert((CapacityPow2 & (CapacityPow2 - 1u)) == 0u && CapacityPow2 >= 4u,
                  "CapacityPow2 must be power of two >= 4");

public:
    bool TryPush(T &&item) noexcept
    {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        const size_t next = (tail + 1u) & (CapacityPow2 - 1u);
        if (next == head_.load(std::memory_order_acquire))
        {
            return false;
        }
        slots_[tail] = std::move(item);
        tail_.store(next, std::memory_order_release);
        return true;
    }

    bool TryPop(T &out) noexcept
    {
        const size_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_.load(std::memory_order_acquire))
        {
            return false;
        }
        out = std::move(slots_[head]);
        head_.store((head + 1u) & (CapacityPow2 - 1u), std::memory_order_release);
        return true;
    }

    void ClearOnSingleThread() noexcept
    {
        head_.store(0u, std::memory_order_relaxed);
        tail_.store(0u, std::memory_order_relaxed);
    }

private:
    alignas(64) std::atomic<size_t> head_{0u};
    alignas(64) std::atomic<size_t> tail_{0u};
    std::array<T, CapacityPow2> slots_{};
};

// 白名单热切动作枚举（与不可热切项显式隔离）
enum class AdaptiveActionId : uint8_t
{
    SameStateBatching = 0,
    BatchMaxPrims = 1,
    RegionPresentPull = 2,
    AsyncPull = 3,
    BatcherV2MaxPrims = 4,
    EeSliceBudget = 5,
    PerfLadderScale = 6, // 非像素不变；仅 allowVisualScaling=1 && !enableCompare 允许

    // 以下为必须重启项（决策层显式拒绝热切）
    BackendSwitch = 100,
    EnableHwRt = 101,
    EnableCpuAsync = 102,
    RingBytesResize = 103,
    ShaderSemanticsSwitch = 104,
};

enum class SwitchDecisionStatus : uint8_t
{
    Applied = 0,
    NoChange = 1,
    RejectedRequiresRestart = 2,
    RejectedMutexConstraint = 3,
    RejectedSafetyBoundary = 4,
    RejectedRateLimitOrCooldown = 5,
    RolledBackDegraded = 6,
};

// 运行期可热切参数快照（仅存放允许在帧边界热切的像素不变参数）
struct HotSwitchableState
{
    bool sameStateBatching = false;
    uint32_t batchMaxPrims = 256u;
    bool regionPresentPull = true;
    bool asyncPull = false;
    uint32_t batcherV2MaxPrims = 256u;
    uint32_t eeSliceBudget = 1024u;
    bool perfLadderActive = false;
};

struct SwitchAuditRecord
{
    uint64_t frameIndex = 0ull;
    AdaptiveActionId action = AdaptiveActionId::SameStateBatching;
    SwitchDecisionStatus status = SwitchDecisionStatus::NoChange;
    float triggerP95Ms = 0.0f;
};

// PGO 二进制落盘记录（与版本/镜像哈希/CRC32 绑定）
struct PgoProfileRecord
{
    uint8_t domain = 0u;
    uint8_t recommendedTier = 0u;
    uint16_t reserved = 0u;
    uint32_t pcOrKey = 0u;
    uint64_t codeHash64 = 0ull;
    uint32_t hitCount = 0u;
    uint32_t branchTaken = 0u;
    uint32_t branchNotTaken = 0u;
    uint32_t fallbackCount = 0u;
    uint64_t totalCycles = 0ull;
};

// 后台提升构造器回调（由 EE/VU 特化模块注入；默认返回 nullptr 表示回退基线）
using PromotionBuilderFn = std::function<std::unique_ptr<PromotedArtifact>(const PromotionRequest &)>;

class RecompFeedbackEngine
{
public:
    static constexpr size_t kFrameRingCapacity = 256u;
    static constexpr size_t kHotTableCapacity = 4096u; // 必须为 2 的幂
    static constexpr size_t kMaxPromotedArtifactBytes = 2u * 1024u * 1024u; // 产物元数据/缓存上限 2 MiB
    static constexpr size_t kMaxTotalFeedbackBytes    = 4u * 1024u * 1024u; // 反馈子系统总预算上限 4 MiB

    RecompFeedbackEngine();
    ~RecompFeedbackEngine();

    RecompFeedbackEngine(const RecompFeedbackEngine &) = delete;
    RecompFeedbackEngine &operator=(const RecompFeedbackEngine &) = delete;

    // 初始化与复位：绑定当前镜像哈希与 GS 静态配置，启动可选单后台提升线程
    void Initialize(const RecompFeedbackConfig &cfg,
                    const GSDx11Config &gsStaticCfg,
                    uint64_t codeImageHash64,
                    PromotionBuilderFn builder = nullptr);
    void Shutdown();
    void Reset(uint64_t newCodeImageHash64);

    // 热路径零开销快速判定（关闭时单次分支直接返回）
    inline bool IsEnabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }

    // ① 帧级遥测写入与周期聚合（在帧边界 Present 后调用）
    void RecordFrameAndTick(const FrameTelemetrySample &sample);

    // ①② 热点块采样（EE 函数/基本块、VU1 微程序块；关闭时直接短路）
    void RecordBlockHit(BlockDomain domain,
                        uint32_t pcOrKey,
                        uint64_t codeHash64,
                        uint64_t cycles,
                        bool hasBranch = false,
                        bool branchTaken = false) noexcept;

    // 命中守卫拒绝/reserved/冲突/异常时记录回退，必要时立即触发降级与冷却
    void RecordBlockFallback(BlockDomain domain,
                             uint32_t pcOrKey,
                             FallbackReason reason) noexcept;

    // 热路径查询已提交的快路径产物（未提升或已失效返回 nullptr，回退基线）
    const PromotedArtifact *LookupPromoted(BlockDomain domain,
                                           uint32_t pcOrKey,
                                           uint64_t codeHash64) const noexcept;

    // ② 主线程安全点提交：排空后台已完成的提升产物，校验 epoch 后原子发布
    uint32_t CommitReadyPromotionsOnMainThread() noexcept;

    // 代码自修改 / DMA 覆写代码区 / 设置变更时的失效接口
    void NotifyCodeInvalidated() noexcept;
    void NotifyConfigChanged() noexcept;

    // ③ PGO 二进制读写与 AOT 链接器符号排序文件导出
    bool SavePgoProfile(const std::string &path) const;
    bool LoadPgoProfileAndSeed(const std::string &path);
    bool ExportSymbolOrderFile(const std::string &path) const;

    // ④ 自适应开关热切接口（校验白名单、互斥约束、安全边界与退化回退）
    SwitchDecisionStatus TryApplyHotSwitch(AdaptiveActionId action,
                                           const HotSwitchableState &proposed,
                                           uint64_t currentFrame);
    SwitchDecisionStatus ApplyAction(AdaptiveActionId action,
                                     const HotSwitchableState &proposed,
                                     uint64_t currentFrame)
    {
        return TryApplyHotSwitch(action, proposed, currentFrame);
    }
    bool RevertAction(uint64_t currentFrame, bool freezeToBaseline = false) noexcept;
    size_t TotalPromotedBytes() const noexcept { return totalPromotedBytes_; }
    bool IsWorkerRunning() const noexcept { return workerStarted_; }
    const HotSwitchableState &CurrentHotState() const noexcept { return activeState_; }
    bool IsFrozenAtBaseline() const noexcept { return frozenAtBaseline_; }

    // 观测指标与自检访问器
    const WindowAggregate &LastWindowAggregate() const noexcept { return lastAggregate_; }
    uint32_t RollbackCount() const noexcept { return rollbackCount_; }
    uint32_t PromotedCount() const noexcept { return promotedCount_; }
    uint32_t CurrentCodeEpoch() const noexcept { return codeEpoch_.load(std::memory_order_relaxed); }
    const std::vector<SwitchAuditRecord> &AuditLog() const noexcept { return auditLog_; }

    // CRC32 工具（公开以便离线自检验证损坏回退）
    static uint32_t ComputeCrc32(const uint8_t *data, size_t len) noexcept;

private:
    size_t hashSlot(BlockDomain domain, uint32_t pcOrKey, uint32_t epoch) const noexcept;
    HotBlockEntry *findOrInsertEntry(BlockDomain domain,
                                     uint32_t pcOrKey,
                                     uint64_t codeHash64) noexcept;
    void applyAgingDecay() noexcept;
    void evaluateHotCandidates() noexcept;
    void evaluateAdaptivePolicy(const WindowAggregate &agg) noexcept;
    void workerThreadMain();
    bool isActionRequiresRestart(AdaptiveActionId action) const noexcept;
    bool checkMutexConstraints(AdaptiveActionId action,
                               const HotSwitchableState &proposed) const noexcept;
    void enqueuePromotionRequest(const HotBlockEntry &entry, ExecutionTier targetTier) noexcept;
    void retireOldArtifact(std::unique_ptr<PromotedArtifact> artifact);
    // 从 ownedArtifacts_ 中按原始指针摘出并移入退役队列，避免堆产物只增不减
    void detachOwnedArtifact(const PromotedArtifact *rawPtr) noexcept;
    bool evictLruPromotedIfNeeded(uint32_t incomingBytes) noexcept;

    std::atomic<bool> enabled_{false};
    RecompFeedbackConfig cfg_{};
    GSDx11Config gsStaticCfg_{};
    uint64_t codeImageHash64_ = 0ull;

    std::atomic<uint32_t> codeEpoch_{1u};
    std::atomic<uint64_t> configEpoch_{1ull};

    // 帧级环形缓冲与窗口聚合状态
    std::array<FrameTelemetrySample, kFrameRingCapacity> frameRing_{};
    size_t frameRingWrite_ = 0u;
    size_t frameRingCount_ = 0u;
    uint64_t totalFrames_ = 0ull;
    uint32_t framesSinceWindow_ = 0u;
    uint32_t framesSinceDecay_ = 0u;
    uint64_t windowTotalCycles_ = 0ull;
    WindowAggregate lastAggregate_{};

    // 热点开放寻址表
    std::array<HotBlockEntry, kHotTableCapacity> hotTable_{};
    uint32_t activeHotEntries_ = 0u;
    uint32_t promotedCount_ = 0u;
    size_t totalPromotedBytes_ = 0u;

    // 后台单线程增量提升队列与生命周期管理
    PromotionBuilderFn builder_;
    SpscRingQueue<PromotionRequest, 64u> requestQueue_;
    SpscRingQueue<std::unique_ptr<PromotedArtifact>, 64u> readyQueue_;
    std::vector<std::unique_ptr<PromotedArtifact>> ownedArtifacts_;
    std::vector<std::unique_ptr<PromotedArtifact>> retiredArtifacts_;
    std::thread worker_;
    std::mutex workerWakeMutex_;
    std::condition_variable workerWakeCv_;
    std::atomic<bool> workerStop_{false};
    std::atomic<bool> workerHasPending_{false};
    bool workerStarted_ = false;

    // 自适应开关状态、验证观察窗与退化回退
    HotSwitchableState baselineState_{};
    HotSwitchableState activeState_{};
    HotSwitchableState previousState_{};
    bool inVerifyWindow_ = false;
    AdaptiveActionId pendingVerifyAction_ = AdaptiveActionId::SameStateBatching;
    uint64_t verifyStartFrame_ = 0ull;
    float preSwitchP95Ms_ = 0.0f;
    float preSwitchMaxMs_ = 0.0f;
    uint64_t preSwitchFallbacks_ = 0ull;
    uint64_t lastSwitchFrame_ = 0ull;
    uint32_t switchesInLast3600_ = 0u;
    uint64_t switchRateWindowStart_ = 0ull;
    uint32_t rollbackCount_ = 0u;
    bool frozenAtBaseline_ = false;
    std::array<uint64_t, 16u> actionCooldownUntil_{};
    std::array<uint32_t, 16u> actionBackoffLevel_{};
    std::vector<SwitchAuditRecord> auditLog_;
};

} // namespace ps2x::feedback