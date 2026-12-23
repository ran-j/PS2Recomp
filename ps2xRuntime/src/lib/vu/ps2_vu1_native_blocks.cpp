#include "ps2_vu1_native_blocks.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <cmath>

namespace ps2x::vu1
{

namespace
{

// 11-bit 有符号立即数符号扩展（用于 SQ / ISW 偏移计算）
int16_t signExtend11(uint32_t raw) noexcept
{
    const uint32_t v = raw & 0x7FFu;
    return (v & 0x400u) != 0u ? static_cast<int16_t>(v | 0xF800u) : static_cast<int16_t>(v);
}

// 检测下校指令是否为 FCSET（与上校 CLIP 同对时必须拒绝，避免同拍覆盖顺序分叉）
bool isLowerFcset(uint32_t lower, bool iBit) noexcept
{
    if (iBit)
        return false;
    return ((lower >> 25u) & 0x7Fu) == 0x1Cu;
}

// 检测下校指令是否为分支/跳转类
bool isLowerBranch(uint32_t lower, bool iBit) noexcept
{
    if (iBit)
        return false;
    const uint32_t op = (lower >> 25u) & 0x7Fu;
    // B(0x20), BAL(0x21), JR(0x24), JALR(0x25), IBEQ(0x28), IBNE(0x29), IBLTZ..IBGEZ(0x2C..0x2F)
    return op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u ||
           op == 0x28u || op == 0x29u || (op >= 0x2Cu && op <= 0x2Fu);
}

// 检测下校指令是否为 XGKICK（带外部 GIF 副作用，块内禁止投机执行，直接拒收交精确解释器）
bool isLowerXgkick(uint32_t lower, bool iBit) noexcept
{
    if (iBit)
        return false;
    const uint32_t op = (lower >> 25u) & 0x7Fu;
    if (op != 0x40u)
        return false;
    const uint32_t lo6 = lower & 0x3Fu;
    const uint32_t hi5 = (lower >> 6u) & 0x1Fu;
    // XGKICK 编码：op=0x40, [10:0]=0x6FC (lo6=0x3C, hi5=0x1B)
    return lo6 == 0x3Cu && hi5 == 0x1Bu;
}

} // namespace

// 按 PS2 VU1 下校真实编码解析存储指令：SQ / ISW / SQI / SQD
Vu1LowerStoreDesc DecodeVu1LowerStoreOp(uint32_t lower, bool iBit) noexcept
{
    Vu1LowerStoreDesc desc{};
    if (iBit)
        return desc; // I-bit 置位时下校 32-bit 为立即数 I，不执行下校指令

    const uint32_t op = (lower >> 25u) & 0x7Fu;
    const uint32_t destField = (lower >> 21u) & 0xFu;
    const uint8_t it = static_cast<uint8_t>((lower >> 16u) & 0xFu);
    const uint8_t is = static_cast<uint8_t>((lower >> 11u) & 0xFu);
    const uint8_t fs = static_cast<uint8_t>((lower >> 11u) & 0x1Fu);

    if (op == 0x41u)
    {
        // SQ fs, imm11(it)：基址为 vi[it]，偏移为有符号 11-bit
        desc.kind = Vu1LowerStoreKind::Sq;
        desc.baseViReg = it;
        desc.srcReg = fs;
        desc.laneMask4 = VuDestFieldToLaneMask(destField);
        desc.imm11 = signExtend11(lower);
    }
    else if (op == 0x45u)
    {
        // ISW it, imm11(is)：基址为 vi[is]，源寄存器为 vi[it]
        desc.kind = Vu1LowerStoreKind::Isw;
        desc.baseViReg = is;
        desc.srcReg = it;
        desc.laneMask4 = VuDestFieldToLaneMask(destField);
        desc.imm11 = signExtend11(lower);
    }
    else if (op == 0x40u)
    {
        const uint32_t lo6 = lower & 0x3Fu;
        if (lo6 == 0x35u)
        {
            // SQI fs, (it++)：先按当前 vi[it] 写，再 16-bit 回绕递增 vi[it]
            desc.kind = Vu1LowerStoreKind::Sqi;
            desc.baseViReg = it;
            desc.srcReg = fs;
            desc.laneMask4 = VuDestFieldToLaneMask(destField);
        }
        else if (lo6 == 0x37u)
        {
            // SQD fs, (--it)：先 16-bit 回绕递减 vi[it]，再按更新后地址写
            desc.kind = Vu1LowerStoreKind::Sqd;
            desc.baseViReg = it;
            desc.srcReg = fs;
            desc.laneMask4 = VuDestFieldToLaneMask(destField);
        }
    }
    return desc;
}

// 计算 16KB VU1 数据区真实 qword 索引（0..1023），同步执行 SQI/SQD 的 vi 16-bit 回绕
uint32_t ComputeAndApplyLowerStoreQwordIndex(VU1State &state, const Vu1LowerStoreDesc &desc) noexcept
{
    const uint16_t baseVal = (desc.baseViReg < 16u) ? state.vi[desc.baseViReg] : 0u;
    switch (desc.kind)
    {
    case Vu1LowerStoreKind::Sq:
    case Vu1LowerStoreKind::Isw:
    {
        const int32_t effective = static_cast<int32_t>(baseVal) + static_cast<int32_t>(desc.imm11);
        return static_cast<uint32_t>(effective) & (kVu1DataMemQwords - 1u);
    }
    case Vu1LowerStoreKind::Sqi:
    {
        const uint32_t qwordIdx = static_cast<uint32_t>(baseVal) & (kVu1DataMemQwords - 1u);
        WriteVu1Vi16Wrapped(state, desc.baseViReg, static_cast<uint32_t>(baseVal) + 1u);
        return qwordIdx;
    }
    case Vu1LowerStoreKind::Sqd:
    {
        const uint16_t decVal = static_cast<uint16_t>(baseVal - 1u);
        WriteVu1Vi16Wrapped(state, desc.baseViReg, decVal);
        return static_cast<uint32_t>(decVal) & (kVu1DataMemQwords - 1u);
    }
    case Vu1LowerStoreKind::None:
    default:
        return 0u;
    }
}

// O1 -> O2/O4 静态结构与守卫验证（不满足条件一律拒收并回退精确解释器）
Vu1TranslateRejectReason ValidateBlockPairsForTier(
    Vu1CompiledBlock &block,
    const std::array<Vu1PairFlags, Vu1CompiledBlock::kMaxPairsPerBlock> &flags,
    Vu1NativeTier targetTier) noexcept
{
    if (block.pairCount == 0u || block.pairCount > Vu1CompiledBlock::kMaxPairsPerBlock)
        return Vu1TranslateRejectReason::UnsupportedOpcodeOrFlagRead;

    bool prevWasBranch = false;
    for (uint32_t idx = 0u; idx < block.pairCount; ++idx)
    {
        const Vu1PairFlags &pf = flags[idx];
        const Vu1CompiledPairDesc &pair = block.pairs[idx];

        // 含 XGKICK 的块具备不可回滚外部 GIF 副作用，严格拒绝原生批处理
        if (isLowerXgkick(pair.lower, pair.iBit))
            return Vu1TranslateRejectReason::UnsupportedOpcodeOrFlagRead;

        // O1/O2 仅允许纯直线无分支块；O4 仅允许标准倒数第二对分支 + 合法延迟槽
        if (targetTier != Vu1NativeTier::O4 && pf.isBranch)
            return Vu1TranslateRejectReason::BranchNotPenultimatePair;

        // 任何 E-bit / D-bit / T-bit 停机延迟槽、CLIP+FCSET 同对、读写冲突由统一守卫裁决
        const Vu1TranslateRejectReason reason =
            ValidateVu1PairStructure(pf, idx, block.pairCount, prevWasBranch);
        if (reason != Vu1TranslateRejectReason::Supported)
            return reason;

        prevWasBranch = pf.isBranch;
    }

    // O4 额外校验 lane 推测守卫：任一依赖 lane 未证实 clean 则拒绝
    if (targetTier == Vu1NativeTier::O4 &&
        !AreSpeculatedLanesSatisfied(block.reqCleanLaneMask, block.knownCleanLaneMask))
    {
        return Vu1TranslateRejectReason::UnsupportedOpcodeOrFlagRead;
    }

    return Vu1TranslateRejectReason::Supported;
}

// 构建单对静态标志与数据区写标记
Vu1PairFlags BuildPairFlagsFromRaw(uint32_t upper,
                                   uint32_t lower,
                                   bool iBit,
                                   bool eBit,
                                   bool dBit,
                                   bool tBit,
                                   bool writesClip,
                                   bool hasRwHazard,
                                   bool &outWritesDataMem) noexcept
{
    Vu1PairFlags pf{};
    pf.isBranch = isLowerBranch(lower, iBit);
    pf.hasEBit = eBit;
    pf.hasDBit = dBit;
    pf.hasTBit = tBit;
    pf.writesClip = writesClip;
    pf.writesFcset = isLowerFcset(lower, iBit);
    pf.hasRwHazard = hasRwHazard;
    const Vu1LowerStoreDesc storeDesc = DecodeVu1LowerStoreOp(lower, iBit);
    outWritesDataMem = (storeDesc.kind != Vu1LowerStoreKind::None);
    (void)upper;
    return pf;
}

// 完整 UndoLog 闭环执行器：入口守卫 -> 入口快照 -> 逐对原生执行 -> 违例/强回放精确回滚
Vu1BlockExecOutcome ExecuteVu1NativeBlockWithUndo(VU1State &state,
                                                  uint8_t *vuData,
                                                  uint32_t dataSize,
                                                  const Vu1CompiledBlock &block,
                                                  const Vu1NativeConfig &cfg,
                                                  bool hasActivePipelineOrXgkick,
                                                  std::atomic<bool> &inFlightGuard,
                                                  Vu1QwordUndoLog &undoLog,
                                                  Vu1NativeRunStats &stats,
                                                  Vu1ExecutePairFn pairExecFn,
                                                  void *userCtx) noexcept
{
    ++stats.entryAttempts;

    // 1) 入口守卫：活跃管线/XGKICK、挂起分支、E-bit/停机延迟槽、块无效均零副作用拒绝
    if (!block.valid || block.pairCount == 0u || pairExecFn == nullptr ||
        hasActivePipelineOrXgkick || state.branchPending || state.ebit)
    {
        ++stats.entryDeclinedByGuard;
        return Vu1BlockExecOutcome::DeclinedByGuard;
    }

    // 2) 非阻塞并发重入守卫，防止重入污染共享 UndoLog
    bool expected = false;
    if (!inFlightGuard.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        ++stats.entryDeclinedByConcurrency;
        return Vu1BlockExecOutcome::DeclinedByGuard;
    }

    // 3) 保存入口完整 VU1State 快照并重置 UndoLog（O(1) 计数清零，无堆分配）
    const VU1State entrySnapshot = state;
    undoLog.BeginRun();

    bool ok = true;
    for (uint32_t i = 0u; i < block.pairCount; ++i)
    {
        const Vu1CompiledPairDesc &pair = block.pairs[i];
        // 遇到未覆盖指令、动态冲突或外部副作用，pairExecFn 返回 false，立刻中止并进入回滚
        if (!pairExecFn(state, vuData, dataSize, pair, undoLog, userCtx))
        {
            ok = false;
            break;
        }
        ++stats.pairsExecutedNative;
    }

    // 4) 违例或调试开关 PS2X_VU1_FORCE_FALLBACK_REPLAY=1：精确回滚 16KB 数据区与全部寄存器
    if (!ok || cfg.safety.forceFallbackReplay)
    {
        (void)undoLog.RollbackAndReturnFalse(vuData);
        state = entrySnapshot;
        ++stats.rollbacksTriggered;
        if (cfg.safety.forceFallbackReplay)
            ++stats.forceReplayRollbacks;
        inFlightGuard.store(false, std::memory_order_release);
        return Vu1BlockExecOutcome::RolledBackFallback;
    }

    ++stats.blocksCommitted;
    inFlightGuard.store(false, std::memory_order_release);
    return Vu1BlockExecOutcome::Committed;
}

} // namespace ps2x::vu1