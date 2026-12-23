#pragma once

#include "runtime/gs/gs_types.h"

#include <algorithm>
#include <array>
#include <cstdint>

inline constexpr uint32_t kGsVramSizeBytes = 4u * 1024u * 1024u;
inline constexpr uint32_t kGsPageSizeBytes = 8192u;
inline constexpr uint32_t kGsTotalPages = kGsVramSizeBytes / kGsPageSizeBytes; // 512 页

// 8KB 页位集（512 bit = 8 x uint64_t），用于精确 bbox/页交集追踪（禁止整行/整帧宽标脏）
struct GSGlPageSet
{
    std::array<uint64_t, kGsTotalPages / 64u> words{};

    void Clear() noexcept
    {
        words.fill(0ull);
    }

    void SetAll() noexcept
    {
        words.fill(~0ull);
    }

    void Set(uint32_t pageIndex) noexcept
    {
        const uint32_t idx = pageIndex & (kGsTotalPages - 1u);
        words[idx >> 6u] |= (1ull << (idx & 63u));
    }

    void Reset(uint32_t pageIndex) noexcept
    {
        const uint32_t idx = pageIndex & (kGsTotalPages - 1u);
        words[idx >> 6u] &= ~(1ull << (idx & 63u));
    }

    bool Test(uint32_t pageIndex) const noexcept
    {
        const uint32_t idx = pageIndex & (kGsTotalPages - 1u);
        return (words[idx >> 6u] & (1ull << (idx & 63u))) != 0ull;
    }

    bool Any() const noexcept
    {
        for (uint64_t w : words)
        {
            if (w != 0ull)
            {
                return true;
            }
        }
        return false;
    }

    bool Intersects(const GSGlPageSet &other) const noexcept
    {
        for (size_t i = 0; i < words.size(); ++i)
        {
            if ((words[i] & other.words[i]) != 0ull)
            {
                return true;
            }
        }
        return false;
    }

    GSGlPageSet Intersection(const GSGlPageSet &other) const noexcept
    {
        GSGlPageSet out;
        for (size_t i = 0; i < words.size(); ++i)
        {
            out.words[i] = words[i] & other.words[i];
        }
        return out;
    }

    void UnionWith(const GSGlPageSet &other) noexcept
    {
        for (size_t i = 0; i < words.size(); ++i)
        {
            words[i] |= other.words[i];
        }
    }

    void Subtract(const GSGlPageSet &other) noexcept
    {
        for (size_t i = 0; i < words.size(); ++i)
        {
            words[i] &= ~other.words[i];
        }
    }

    uint32_t Count() const noexcept
    {
        uint32_t total = 0u;
        for (uint64_t w : words)
        {
            while (w != 0ull)
            {
                w &= (w - 1ull);
                ++total;
            }
        }
        return total;
    }
};

struct GSGlPageGeom
{
    uint32_t pageWidthPx = 64u;
    uint32_t pageHeightPx = 32u;
};

inline GSGlPageGeom GetGsPageGeom(uint8_t psm) noexcept
{
    switch (psm)
    {
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return {64u, 64u};
    case GS_PSM_T8:
        return {128u, 64u};
    case GS_PSM_T4:
        return {128u, 128u};
    case GS_PSM_CT32:
    case GS_PSM_CT24:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
    case GS_PSM_Z32:
    case GS_PSM_Z24:
    default:
        return {64u, 32u};
    }
}

// 按真实屏幕/纹理矩形 [x0, x1) x [y0, y1) 计算与 8KB 页的精确交集
// baseBlocks 为 GS 块基址（fbp*32 / zbp*32 / tbp0），bwUnits 为 64 像素宽单位（fbw / tbw）
inline GSGlPageSet ComputeGsPagesForRect(uint32_t baseBlocks,
                                         uint32_t bwUnits,
                                         uint8_t psm,
                                         uint32_t x0,
                                         uint32_t y0,
                                         uint32_t x1,
                                         uint32_t y1) noexcept
{
    GSGlPageSet set;
    if (x1 <= x0 || y1 <= y0)
    {
        return set;
    }

    const GSGlPageGeom geom = GetGsPageGeom(psm);
    const uint32_t stridePx = std::max(1u, bwUnits) * 64u;
    const uint32_t pagesPerRow = std::max(1u, (stridePx + geom.pageWidthPx - 1u) / geom.pageWidthPx);

    // 1 页 = 32 块（8192B / 256B）
    const uint32_t basePage = (baseBlocks >> 5u) & (kGsTotalPages - 1u);

    const uint32_t px0 = x0 / geom.pageWidthPx;
    const uint32_t px1 = (x1 - 1u) / geom.pageWidthPx;
    const uint32_t py0 = y0 / geom.pageHeightPx;
    const uint32_t py1 = (y1 - 1u) / geom.pageHeightPx;

    for (uint32_t py = py0; py <= py1; ++py)
    {
        const uint32_t rowBase = basePage + py * pagesPerRow;
        for (uint32_t px = px0; px <= px1; ++px)
        {
            set.Set(rowBase + px);
        }
    }
    return set;
}