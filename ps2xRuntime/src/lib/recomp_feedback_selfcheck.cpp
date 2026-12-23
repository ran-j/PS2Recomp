// File: ps2xRuntime/tests/recomp_feedback_selfcheck.cpp
// 说明：离线确定性自检 harness（不依赖真机或特定游戏），覆盖四条闭环链路：
//   链路 1：热点发现 + 窗口聚合开销 (< 200 us) + 关闭态零后台线程
//   链路 2：后台单线程提升 + 主线程安全点原子提交 + 守卫回退降级 + codeEpoch 失效
//   链路 3：白名单热切 + 必须重启/安全边界拒绝 + 退化帧触发自动 RevertAction
//   链路 4：PGO 二进制落盘 + 重载预热 + 损坏字节 CRC32 拒绝回退
#include "runtime/recomp_feedback.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

namespace ps2x::feedback
{

bool RunRecompFeedbackSelfcheck(std::string *outReport = nullptr)
{
    auto fail = [outReport](const char *msg) {
        if (outReport) *outReport = msg;
        std::fprintf(stderr, "[FAIL] recomp_feedback_selfcheck: %s\n", msg);
        return false;
    };

    // 0) 验证默认关闭态：后台线程绝不启动
    {
        RecompFeedbackConfig offCfg{}; // 默认 enable=false
        GSDx11Config gsCfg{};
        RecompFeedbackEngine offEngine;
        offEngine.Initialize(offCfg, gsCfg, 0x1111ull, nullptr);
        if (offEngine.IsEnabled() || offEngine.IsWorkerRunning())
        {
            return fail("disabled config must not enable engine or start worker thread");
        }
    }

    // 1) 构造确定性合成 trace 配置
    RecompFeedbackConfig cfg{};
    cfg.enable = true;
    cfg.enableHotPromotion = true;
    cfg.enableAdaptiveSwitches = true;
    cfg.windowFrames = 30u;
    cfg.hotMinHits = 64u;
    cfg.hotMinCycles = 10000ull;
    cfg.maxPromotedFallbacks = 2u;
    cfg.verifyWindowFrames = 30u;
    cfg.switchCooldownFrames = 30u;
    cfg.maxOverheadUs = 200u;

    GSDx11Config gsCfg{};
    gsCfg.enableCompare = false;
    gsCfg.enableBatching = true;
    gsCfg.useBatcherV2 = false;

    static int kDummyFastEntry = 42;
    auto dummyBuilder = [](const PromotionRequest &req) -> std::unique_ptr<PromotedArtifact> {
        auto art = std::make_unique<PromotedArtifact>();
        art->key = req.key;
        art->codeHash64 = req.codeHash64;
        art->configEpoch = req.configEpoch;
        art->tier = req.targetTier;
        art->fastEntryPtr = &kDummyFastEntry;
        art->estimatedByteSize = 256u;
        return art;
    };

    RecompFeedbackEngine engine;
    const uint64_t kImageHash = 0x123456789ABCDEF0ull;
    engine.Initialize(cfg, gsCfg, kImageHash, dummyBuilder);
    if (!engine.IsWorkerRunning()) return fail("worker thread failed to start");

    // 链路 1 & 2：合成热点命中序列与平稳 16.0 ms 帧序列
    const uint32_t kHotPc = 0x00104000u;
    const uint64_t kHotHash = 0xCAFEBABE00000001ull;
    for (uint64_t f = 1; f <= 35; ++f)
    {
        for (int i = 0; i < 4; ++i)
        {
            engine.RecordBlockHit(BlockDomain::EeBasicBlock, kHotPc, kHotHash, 1000ull, true, true);
        }
        FrameTelemetrySample s{};
        s.frameIndex = f;
        s.timestampUs = f * 16667ull;
        s.frameTimeMs = 16.0f;
        s.gsPrims = 120u;
        s.gsDraws = 12u;
        engine.RecordFrameAndTick(s);
    }

    for (int retry = 0; retry < 30; ++retry)
    {
        if (engine.CommitReadyPromotionsOnMainThread() > 0u) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const PromotedArtifact *art = engine.LookupPromoted(BlockDomain::EeBasicBlock, kHotPc, kHotHash);
    if (art == nullptr || art->fastEntryPtr != &kDummyFastEntry)
    {
        return fail("hot block was not promoted and committed at safe point");
    }
    if (engine.TotalPromotedBytes() != 256u)
    {
        return fail("promoted artifact byte accounting mismatch");
    }
#ifdef NDEBUG
    // Release 构建下严格验收 < 200us 窗口聚合开销上限
    if (engine.LastWindowAggregate().overheadUs >= cfg.maxOverheadUs)
    {
        return fail("window aggregation overhead exceeded 200us budget");
    }
#endif

    // 守卫拒绝超限 -> 立即原子置空并降级回基线
    engine.RecordBlockFallback(BlockDomain::EeBasicBlock, kHotPc, FallbackReason::GuardReject);
    engine.RecordBlockFallback(BlockDomain::EeBasicBlock, kHotPc, FallbackReason::GuardReject);
    if (engine.LookupPromoted(BlockDomain::EeBasicBlock, kHotPc, kHotHash) != nullptr)
    {
        return fail("promoted block did not demote after exceeding fallback limit");
    }

    // codeEpoch 失效检查
    const uint32_t prevEpoch = engine.CurrentCodeEpoch();
    engine.NotifyCodeInvalidated();
    if (engine.CurrentCodeEpoch() != prevEpoch + 1u)
    {
        return fail("codeEpoch did not advance on invalidation");
    }

    // 链路 3：必须重启项拒绝 + 像素安全边界拒绝 + 退化自动回退
    HotSwitchableState proposed = engine.CurrentHotState();
    if (engine.ApplyAction(AdaptiveActionId::BackendSwitch, proposed, 40u) !=
        SwitchDecisionStatus::RejectedRequiresRestart)
    {
        return fail("must-restart action was not rejected");
    }
    proposed.perfLadderActive = true;
    if (engine.ApplyAction(AdaptiveActionId::PerfLadderScale, proposed, 40u) !=
        SwitchDecisionStatus::RejectedSafetyBoundary)
    {
        return fail("non-pixel-invariant action violated safety boundary");
    }

    proposed = engine.CurrentHotState();
    proposed.sameStateBatching = true;
    if (engine.ApplyAction(AdaptiveActionId::SameStateBatching, proposed, 40u) !=
        SwitchDecisionStatus::Applied)
    {
        return fail("whitelisted hot switch failed to apply");
    }

    // 注入退化帧序列（22.0 ms > 16.0 ms * 1.08）验证自动回退
    for (uint64_t f = 41; f <= 95; ++f)
    {
        FrameTelemetrySample s{};
        s.frameIndex = f;
        s.timestampUs = f * 22000ull;
        s.frameTimeMs = 22.0f;
        engine.RecordFrameAndTick(s);
    }
    if (engine.CurrentHotState().sameStateBatching != false || engine.RollbackCount() != 1u)
    {
        return fail("degradation did not trigger automatic rollback");
    }

    // 链路 4：PGO 二进制落盘 + 重载预热 + 损坏字节 CRC 拒绝回退
    const std::string pgoFile = "recomp_feedback_selfcheck.ps2pgo";
    const std::string orderFile = "recomp_feedback_selfcheck_order.txt";
    if (!engine.SavePgoProfile(pgoFile) || !engine.ExportSymbolOrderFile(orderFile))
    {
        return fail("PGO save or symbol order export failed");
    }

    RecompFeedbackEngine reloaded;
    reloaded.Initialize(cfg, gsCfg, kImageHash, dummyBuilder);
    if (!reloaded.LoadPgoProfileAndSeed(pgoFile))
    {
        return fail("valid PGO profile failed to load");
    }

    // 篡改文件尾字节，验证 CRC32 拒绝并回退
    {
        std::fstream fs(pgoFile, std::ios::binary | std::ios::in | std::ios::out);
        fs.seekp(0, std::ios::end);
        const std::streamoff sz = static_cast<std::streamoff>(fs.tellp());
        if (sz > 8)
        {
            fs.seekp(sz - 1);
            char bad = '\x5A';
            fs.write(&bad, 1);
        }
    }
    if (reloaded.LoadPgoProfileAndSeed(pgoFile))
    {
        return fail("corrupted PGO file was not rejected by CRC32");
    }

    engine.Shutdown();
    reloaded.Shutdown();
    std::remove(pgoFile.c_str());
    std::remove(orderFile.c_str());

    if (outReport) *outReport = "PASS";
    std::printf("[PASS] recomp_feedback_selfcheck: all 4 chains verified.\n");
    return true;
}

} // namespace ps2x::feedback

int main()
{
    return ps2x::feedback::RunRecompFeedbackSelfcheck() ? 0 : 1;
}