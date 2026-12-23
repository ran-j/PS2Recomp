
#pragma once

#include "ps2_vu1_safety_guards.h"
#include "runtime/ps2_vu1.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace ps2x::vu1
{

enum class Vu1NativeTier : uint8_t
{
    Off = 0u,
    O1  = 1u, // 消除逐拍空管线检查与冗余解码分发
    O2  = 2u, // 无冲突、无停顿直线对组批量发射
    O4  = 4u, // 可静态判定依赖/延迟与尾分支的基本块原生执行
};

// 下校数据区存储指令分类（严格按 PS2 VU1 下校真实指令编码区分）
enum class Vu1LowerStoreKind : uint8_t
{
    None = 0u,
    Sq   = 1u, // op=0x41: SQ  fs, imm11(it)  -> qword = (vi[it] + sext11) & 0x3FF
    Isw  = 2u, // op=0x45: ISW it, imm11(is)  -> qword = (vi[is] + sext11) & 0x3FF
    Sqi  = 3u, // op=0x40, lo6=0x35: SQI fs, (it++) -> 先写 vi[it] & 0x3FF，再 vi[it] += 1
    Sqd  = 4u, // op=0x40, lo6=0x37: SQD fs, (--it) -> 先 vi[it] -= 1，再写 vi[it] & 0x3FF
};

// 下校存储指令静态解码描述（用于精确计算 16KB qword 索引与写入前 UndoLog 记录）
struct Vu1LowerStoreDesc
{
    Vu1LowerStoreKind kind = Vu1LowerStoreKind::None;
    uint8_t baseViReg = 0u; // 基址 VI 寄存器索引 (0..15)
    uint8_t srcReg = 0u;    // SQ/SQI/SQD 为 VF 索引 (0..31)；ISW 为 VI 索引 (0..15)
    uint8_t laneMask4 = 0u; // bit0=X, bit1=Y, bit2=Z, bit3=W（已从 dest[24:21] 翻转对齐）
    int16_t imm11 = 0;      // 有符号 11-bit 偏移（仅 SQ / ISW 有效）
};

struct Vu1NativeConfig
{
    bool enabled = false;                   // PS2X_VU1_NATIVE=1
    Vu1NativeTier tier = Vu1NativeTier::O1; // PS2X_VU1_NATIVE_TIER=O1|O2|O4
    Vu1SafetyDebugConfig safety{};          // PS2X_VU1_FORCE_FALLBACK_REPLAY / PS2X_VU1_UNDO_CHECK
};

inline const Vu1NativeConfig &GetVu1NativeConfigOnce() noexcept
{
    static const Vu1NativeConfig kCfg = []() noexcept {
        Vu1NativeConfig cfg{};
        const char *en = std::getenv("PS2X_VU1_NATIVE");
        cfg.enabled = en != nullptr &&
                      (std::strcmp(en, "1") == 0 || std::strcmp(en, "true") == 0 ||
                       std::strcmp(en, "TRUE") == 0 || std::strcmp(en, "on") == 0);

        const char *tierRaw = std::getenv("PS2X_VU1_NATIVE_TIER");
        if (tierRaw != nullptr)
        {
            if (std::strcmp(tierRaw, "O4") == 0 || std::strcmp(tierRaw, "o4") == 0 || std::strcmp(tierRaw, "4") == 0)
                cfg.tier = Vu1NativeTier::O4;
            else if (std::strcmp(tierRaw, "O2") == 0 || std::strcmp(tierRaw, "o2") == 0 || std::strcmp(tierRaw, "2") == 0)
                cfg.tier = Vu1NativeTier::O2;
            else
                cfg.tier = Vu1NativeTier::O1;
        }
        cfg.safety = LoadVu1SafetyDebugConfigFromEnvOnce();
        return cfg;
    }();
    return kCfg;
}

// 单个基本块内单条指令对的静态预编译描述
struct Vu1CompiledPairDesc
{
    uint32_t pc = 0u;
    uint32_t lower = 0u;
    uint32_t upper = 0u;
    uint8_t upperDstVf = 0u;
    uint8_t upperDestMask4 = 0u;
    uint8_t lowerDstVf = 0u;
    uint8_t effectiveLowerVfMask4 = 0u; // 经 ComputeLowerVfWriteMaskAfterUpper 计算后的有效写掩码
    uint8_t staticStallCycles = 0u;     // O4 静态依赖分析得到的停顿拍数
    bool iBit = false;
    bool eBit = false;
    bool dBit = false;
    bool tBit = false;
    bool isBranch = false;
    bool writesDataMem = false;
    Vu1LowerStoreDesc storeDesc{};      // 下校存储指令精确解码信息
};

// 静态预编译块结构（固定上限 64 对，避免堆分配抖动，控制 12GB UMA 内存占用）
struct Vu1CompiledBlock
{
    static constexpr uint32_t kMaxPairsPerBlock = 64u;

    uint32_t startPc = 0u;
    uint32_t pairCount = 0u;
    uint32_t totalCycles = 0u;
    uint64_t codeGeneration = 0ull;
    uint64_t reqCleanLaneMask = 0ull;   // O4 推测依赖的 clean lane 掩码
    uint64_t knownCleanLaneMask = 0ull; // 块入口验证通过的 clean lane 掩码
    Vu1NativeTier compiledTier = Vu1NativeTier::Off;
    Vu1TranslateRejectReason rejectReason = Vu1TranslateRejectReason::Supported;
    bool valid = false;
    bool endsWithBranch = false;
    std::array<Vu1CompiledPairDesc, kMaxPairsPerBlock> pairs{};
};

// 快路径执行统计（供自检 harness 与回归比对读取）
struct Vu1NativeRunStats
{
    uint64_t entryAttempts = 0ull;
    uint64_t entryDeclinedByGuard = 0ull;
    uint64_t entryDeclinedByConcurrency = 0ull;
    uint64_t blocksCompiled = 0ull;
    uint64_t blocksRejected = 0ull;
    uint64_t blocksCommitted = 0ull;
    uint64_t rollbacksTriggered = 0ull;
    uint64_t forceReplayRollbacks = 0ull;
    uint64_t pairsExecutedNative = 0ull;
};

// 轻量块缓存（直映 256 槽，按 startPc >> 3 索引，总内存约 ~512KB，远低于 UMA 预算上限）
class Vu1CompiledBlockCache
{
public:
    static constexpr size_t kSlotCount = 256u;

    Vu1CompiledBlock *lookup(uint32_t startPc, uint64_t codeGen, Vu1NativeTier maxTier) noexcept
    {
        Vu1CompiledBlock &slot = m_slots[(startPc >> 3u) & (kSlotCount - 1u)];
        if (slot.valid &&
            slot.startPc == startPc &&
            slot.codeGeneration == codeGen &&
            static_cast<uint8_t>(slot.compiledTier) <= static_cast<uint8_t>(maxTier))
        {
            return &slot;
        }
        return nullptr;
    }

    Vu1CompiledBlock &allocateSlot(uint32_t startPc) noexcept
    {
        Vu1CompiledBlock &slot = m_slots[(startPc >> 3u) & (kSlotCount - 1u)];
        slot = Vu1CompiledBlock{};
        slot.startPc = startPc;
        return slot;
    }

    void invalidateAll() noexcept
    {
        for (auto &slot : m_slots)
            slot.valid = false;
    }

private:
    std::array<Vu1CompiledBlock, kSlotCount> m_slots{};
};

// 将 VU1 指令 dest[24:21]（bit3=X, bit2=Y, bit1=Z, bit0=W）转为 lane 掩码（bit0=X..bit3=W）
inline uint8_t VuDestFieldToLaneMask(uint32_t destField4) noexcept
{
    uint8_t mask = 0u;
    if ((destField4 & 0x8u) != 0u) mask |= 0x1u; // X -> lane 0
    if ((destField4 & 0x4u) != 0u) mask |= 0x2u; // Y -> lane 1
    if ((destField4 & 0x2u) != 0u) mask |= 0x4u; // Z -> lane 2
    if ((destField4 & 0x1u) != 0u) mask |= 0x8u; // W -> lane 3
    return mask;
}

// 16-bit VI 寄存器写入（强制保持 vi[0] == 0 与 16-bit 无符号回绕）
inline void WriteVu1Vi16Wrapped(VU1State &state, uint8_t viReg, uint32_t value) noexcept
{
    if (viReg == 0u || viReg >= 16u)
        return;
    state.vi[viReg] = static_cast<uint16_t>(value & 0xFFFFu);
}

// CLIP 24-bit 移位寄存器更新（显式复现每次左移 6 位并截断至 24 位）
inline void ApplyVu1Clip24Bit(VU1State &state, uint32_t clipFlags6) noexcept
{
    state.clip = ((state.clip << 6u) | (clipFlags6 & 0x3Fu)) & 0xFFFFFFu;
}

// FMAC 标志与 sticky 红旗更新（status[5:0]=瞬时标志，status[11:6]=sticky 累积位）

inline void ApplyVu1FmacStickyFlags(VU1State &state, uint16_t macFlags16) noexcept
{
    state.mac = macFlags16;
    uint32_t instant4 = 0u;
    if ((macFlags16 & 0x000Fu) != 0u) instant4 |= (1u << 0u); // Z (Zero)
    if ((macFlags16 & 0x00F0u) != 0u) instant4 |= (1u << 1u); // S (Sign)
    if ((macFlags16 & 0x0F00u) != 0u) instant4 |= (1u << 2u); // U (Underflow)
    if ((macFlags16 & 0xF000u) != 0u) instant4 |= (1u << 3u); // O (Overflow)
    // 瞬时位仅覆盖 Z/S/U/O 四位，保留 FDIV 的 I/D 位（bit4..5）；sticky 红旗做按位或累积
    state.status = (state.status & ~0x0Fu) | instant4 | ((instant4 << 6u) & 0x03C0u);
}

// 16KB VU1 数据区写入前 UndoLog 记录辅助函数（O1/O2/O4 内存写路径统一入口）
inline void WriteVu1DataQwordWithUndo(uint8_t *vuData,
                                      uint32_t dataSize,
                                      uint32_t qwordIndex,
                                      const uint32_t words[4],
                                      uint8_t laneMask,
                                      Vu1QwordUndoLog &undoLog) noexcept
{
    if (!vuData || dataSize < kVu1DataMemBytes || laneMask == 0u)
        return;
    const uint32_t wrappedIdx = qwordIndex & (kVu1DataMemQwords - 1u);
    // 严格在覆盖前保存原始 16 字节，保证中途违例或强回放时可无损还原
    undoLog.RecordBeforeWrite(vuData, wrappedIdx);
    uint32_t *dst = reinterpret_cast<uint32_t *>(vuData + static_cast<size_t>(wrappedIdx) * 16u);
    for (uint32_t lane = 0u; lane < 4u; ++lane)
    {
        if ((laneMask & (1u << lane)) != 0u)
            dst[lane] = words[lane];
    }
}

// 精确解码下校存储指令（SQ / ISW / SQI / SQD）并计算 16KB qword 索引
Vu1LowerStoreDesc DecodeVu1LowerStoreOp(uint32_t lower, bool iBit) noexcept;
uint32_t ComputeAndApplyLowerStoreQwordIndex(VU1State &state, const Vu1LowerStoreDesc &desc) noexcept;

// 块级 O1/O2/O4 静态结构验证与对标志构建
Vu1TranslateRejectReason ValidateBlockPairsForTier(
    Vu1CompiledBlock &block,
    const std::array<Vu1PairFlags, Vu1CompiledBlock::kMaxPairsPerBlock> &flags,
    Vu1NativeTier targetTier) noexcept;

Vu1PairFlags BuildPairFlagsFromRaw(uint32_t upper,
                                   uint32_t lower,
                                   bool iBit,
                                   bool eBit,
                                   bool dBit,
                                   bool tBit,
                                   bool writesClip,
                                   bool hasRwHazard,
                                   bool &outWritesDataMem) noexcept;

// 单对执行回调：对支持指令执行原生语义并通过 undoLog 落盘，遇未覆盖指令返回 false 触发回滚
using Vu1ExecutePairFn = bool (*)(VU1State &state,
                                  uint8_t *vuData,
                                  uint32_t dataSize,
                                  const Vu1CompiledPairDesc &pair,
                                  Vu1QwordUndoLog &undoLog,
                                  void *userCtx);

enum class Vu1BlockExecOutcome : uint8_t
{
    DeclinedByGuard = 0u,    // 入口守卫拒绝，零副作用，直接交精确解释器
    Committed = 1u,          // 整块完整提交
    RolledBackFallback = 2u, // 执行期违例或强回放，已精确回滚 16KB 数据区与状态，交精确解释器重跑
};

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
                                                  void *userCtx) noexcept;

} // namespace ps2x::vu1
