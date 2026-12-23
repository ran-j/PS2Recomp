#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ps2x::ee
{

// S2 最小 EE 重编译函数直映分派表：
// - 4096 槽直映（~96KB，落在 Haswell L2/L3 与 12GB UMA 预算内，零堆分配）
// - 键为 4 字节对齐 EE PC：(guestPc >> 2) & kSlotMask
// - 全表失效采用 O(1) 单调代数递增；单槽失效用于 replaceFunction 精准剔除
class EeFastDispatchTable
{
public:
    static constexpr std::size_t kSlotCount = 4096u;
    static constexpr uint32_t kSlotMask = static_cast<uint32_t>(kSlotCount - 1u);

    struct Entry
    {
        uint32_t guestPc = 0u;
        uint32_t generation = 0u;
        void *fn = nullptr;
        uint8_t isPromoted = 0u;
        uint8_t reserved[7]{};
    };

    struct Stats
    {
        uint64_t lookups = 0ull;
        uint64_t hits = 0ull;
        uint64_t promotedHits = 0ull;
        uint64_t misses = 0ull;
        uint64_t inserts = 0ull;
        uint64_t singleInvalidations = 0ull;
        uint64_t fullInvalidations = 0ull;
    };

    EeFastDispatchTable() noexcept = default;

    // 显式开关状态（由 PS2Runtime 按 fastDispatch && !eeKillSwitch 同步，便于 headless 单测）
    void setEnabled(bool enabled) noexcept;
    [[nodiscard]] bool isEnabled() const noexcept;

    // 原始指针查表/插入/失效核心接口
    [[nodiscard]] void *lookupRaw(uint32_t guestPc, bool *outIsPromoted = nullptr) noexcept;
    [[nodiscard]] bool contains(uint32_t guestPc) const noexcept;
    void insertRaw(uint32_t guestPc, void *fn, bool isPromoted = false) noexcept;
    void invalidate(uint32_t guestPc) noexcept;
    void invalidateAll() noexcept;

    // 类型安全便捷包装（供 PS2Runtime::RecompiledFunction 与单测函数指针调用）
    template <typename FnPtr>
    [[nodiscard]] FnPtr lookup(uint32_t guestPc, bool *outIsPromoted = nullptr) noexcept
    {
        return reinterpret_cast<FnPtr>(lookupRaw(guestPc, outIsPromoted));
    }

    template <typename FnPtr>
    void insert(uint32_t guestPc, FnPtr fn, bool isPromoted = false) noexcept
    {
        insertRaw(guestPc, reinterpret_cast<void *>(fn), isPromoted);
    }

    [[nodiscard]] uint32_t generation() const noexcept { return m_generation; }
    [[nodiscard]] const Stats &stats() const noexcept { return m_stats; }
    void resetStats() noexcept { m_stats = Stats{}; }

private:
    std::array<Entry, kSlotCount> m_slots{};
    uint32_t m_generation = 1u;
    std::atomic<bool> m_enabled{false};
    Stats m_stats{};
};

} // namespace ps2x::ee