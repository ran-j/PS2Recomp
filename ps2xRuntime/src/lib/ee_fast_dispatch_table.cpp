#include "runtime/ee_fast_dispatch_table.h"

namespace ps2x::ee
{

void EeFastDispatchTable::setEnabled(bool enabled) noexcept
{
    m_enabled.store(enabled, std::memory_order_release);
}

bool EeFastDispatchTable::isEnabled() const noexcept
{
    return m_enabled.load(std::memory_order_acquire);
}

void *EeFastDispatchTable::lookupRaw(uint32_t guestPc, bool *outIsPromoted) noexcept
{
    if (outIsPromoted != nullptr)
    {
        *outIsPromoted = false;
    }
    // 开关关闭或非 4 字节对齐 PC 立即返回 nullptr，不触碰槽数组且不递增 lookups
    if (!isEnabled() || (guestPc & 3u) != 0u)
    {
        return nullptr;
    }

    ++m_stats.lookups;
    const Entry &slot = m_slots[(guestPc >> 2u) & kSlotMask];
    if (slot.generation == m_generation && slot.guestPc == guestPc && slot.fn != nullptr)
    {
        ++m_stats.hits;
        if (slot.isPromoted != 0u)
        {
            ++m_stats.promotedHits;
            if (outIsPromoted != nullptr)
            {
                *outIsPromoted = true;
            }
        }
        return slot.fn;
    }

    ++m_stats.misses;
    return nullptr;
}

bool EeFastDispatchTable::contains(uint32_t guestPc) const noexcept
{
    if (!isEnabled() || (guestPc & 3u) != 0u)
    {
        return false;
    }
    const Entry &slot = m_slots[(guestPc >> 2u) & kSlotMask];
    return slot.generation == m_generation && slot.guestPc == guestPc && slot.fn != nullptr;
}

void EeFastDispatchTable::insertRaw(uint32_t guestPc, void *fn, bool isPromoted) noexcept
{
    if ((guestPc & 3u) != 0u)
    {
        return;
    }
    // 写入空指针时等价于单槽失效，禁止在表内缓存 nullptr
    if (fn == nullptr)
    {
        invalidate(guestPc);
        return;
    }

    Entry &slot = m_slots[(guestPc >> 2u) & kSlotMask];
    slot.guestPc = guestPc;
    slot.generation = m_generation;
    slot.fn = fn;
    slot.isPromoted = isPromoted ? 1u : 0u;
    ++m_stats.inserts;
}

void EeFastDispatchTable::invalidate(uint32_t guestPc) noexcept
{
    if ((guestPc & 3u) != 0u)
    {
        return;
    }
    Entry &slot = m_slots[(guestPc >> 2u) & kSlotMask];
    if (slot.generation == m_generation && slot.guestPc == guestPc)
    {
        slot.fn = nullptr;
        slot.generation = 0u;
        slot.isPromoted = 0u;
        ++m_stats.singleInvalidations;
    }
}

void EeFastDispatchTable::invalidateAll() noexcept
{
    ++m_generation;
    // 32 位代数回绕保护：归零时物理清槽并从 1 重启，保证 0 永为无效代数
    if (m_generation == 0u)
    {
        for (Entry &slot : m_slots)
        {
            slot = Entry{};
        }
        m_generation = 1u;
    }
    ++m_stats.fullInvalidations;
}

} // namespace ps2x::ee