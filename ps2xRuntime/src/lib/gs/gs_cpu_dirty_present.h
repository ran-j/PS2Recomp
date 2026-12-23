#pragma once

#include "runtime/gs/gs_types.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ps2x::gs::cpu
{

static constexpr uint32_t kCpuVramPages = 512u;    // 4 MiB / 8 KB
static constexpr uint32_t kCpuPageWords = kCpuVramPages / 64u;
static constexpr uint32_t kCpuMaxScanlines = 2048u;
static constexpr uint32_t kCpuRowWords = kCpuMaxScanlines / 64u;
static constexpr uint32_t kCpuCacheSlotCount = 2u; // 覆盖双缓冲 FBP A/B

struct GSDirtyScanlineMask
{
    std::array<uint64_t, kCpuRowWords> words{};
    bool fullFrame = true;

    void Clear() noexcept
    {
        words.fill(0ull);
        fullFrame = false;
    }

    void SetFullFrame() noexcept
    {
        words.fill(~0ull);
        fullFrame = true;
    }

    void SetRow(uint32_t y) noexcept
    {
        if (y >= kCpuMaxScanlines)
            return;
        words[y >> 6u] |= (1ull << (y & 63u));
    }

    void SetRowRange(uint32_t y0, uint32_t y1) noexcept
    {
        if (y0 >= kCpuMaxScanlines || y0 > y1)
            return;
        const uint32_t endY = std::min<uint32_t>(y1, kCpuMaxScanlines - 1u);
        for (uint32_t y = y0; y <= endY; ++y)
            SetRow(y);
    }

    bool TestRow(uint32_t y) const noexcept
    {
        if (fullFrame)
            return true;
        if (y >= kCpuMaxScanlines)
            return false;
        return (words[y >> 6u] & (1ull << (y & 63u))) != 0ull;
    }

    void UnionWith(const GSDirtyScanlineMask &other) noexcept
    {
        if (other.fullFrame)
        {
            SetFullFrame();
            return;
        }
        for (uint32_t i = 0u; i < kCpuRowWords; ++i)
            words[i] |= other.words[i];
    }

    // 将 VRAM 绝对行掩码平移 -originY 后合入显示局部坐标 [0, maxHeight - 1]
    void UnionShiftedFrom(const GSDirtyScanlineMask &src, uint32_t originY, uint32_t maxHeight) noexcept
    {
        if (maxHeight == 0u)
            return;
        if (src.fullFrame)
        {
            SetFullFrame();
            return;
        }
        const uint32_t limit = std::min<uint32_t>(maxHeight, kCpuMaxScanlines);
        if (originY == 0u)
        {
            UnionWith(src);
            return;
        }
        for (uint32_t localY = 0u; localY < limit; ++localY)
        {
            const uint32_t vramY = originY + localY;
            if (vramY >= kCpuMaxScanlines)
                break;
            if (src.TestRow(vramY))
                SetRow(localY);
        }
    }

    bool ComputeDirtyBand(uint32_t maxHeight, uint32_t &outY0, uint32_t &outY1) const noexcept
    {
        if (maxHeight == 0u)
        {
            outY0 = 0u;
            outY1 = 0u;
            return false;
        }
        if (fullFrame)
        {
            outY0 = 0u;
            outY1 = maxHeight - 1u;
            return true;
        }
        uint32_t first = maxHeight;
        uint32_t last = 0u;
        const uint32_t limit = std::min<uint32_t>(maxHeight, kCpuMaxScanlines);
        for (uint32_t y = 0u; y < limit; ++y)
        {
            if (TestRow(y))
            {
                if (first == maxHeight)
                    first = y;
                last = y;
            }
        }
        if (first == maxHeight)
        {
            outY0 = 0u;
            outY1 = 0u;
            return false;
        }
        outY0 = first;
        outY1 = last;
        return true;
    }
};

struct GSCpuPresentCacheKey
{
    uint32_t fbp = 0u; // 统一使用块单位（256B），与写侧 RecordFrameRows 口径一致
    uint32_t fbw = 0u;
    uint8_t psm = 0u;
    uint8_t alphaNormalize = 0u;
    uint8_t dualCrt = 0u;
    uint8_t interlaceMode = 0u; // SMODE2 bits [1:0]
    uint32_t dbx = 0u;
    uint32_t dby = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t hostWidth = 0u;
    uint32_t hostHeight = 0u;
    uint64_t bgcolor = 0ull;
    uint64_t pmode = 0ull;

    bool operator==(const GSCpuPresentCacheKey &o) const noexcept
    {
        return fbp == o.fbp && fbw == o.fbw && psm == o.psm &&
               alphaNormalize == o.alphaNormalize && dualCrt == o.dualCrt &&
               interlaceMode == o.interlaceMode &&
               dbx == o.dbx && dby == o.dby &&
               width == o.width && height == o.height &&
               hostWidth == o.hostWidth && hostHeight == o.hostHeight &&
               bgcolor == o.bgcolor && pmode == o.pmode;
    }

    bool operator!=(const GSCpuPresentCacheKey &o) const noexcept
    {
        return !(*this == o);
    }
};

inline bool ParseDirtyPresentBoolEnv(const char *name) noexcept
{
    const char *raw = std::getenv(name);
    if (!raw || raw[0] == '\0')
        return false;
    return std::strcmp(raw, "1") == 0 || std::strcmp(raw, "true") == 0 ||
           std::strcmp(raw, "TRUE") == 0 || std::strcmp(raw, "on") == 0;
}

// 写侧簿记开关：默认 false（0），保持旧路径零开销。
inline bool LoadCpuDirtyPresentEnabledFromEnv() noexcept
{
    return ParseDirtyPresentBoolEnv("PS2X_CPU_DIRTY_PRESENT");
}

// 读侧行级解码开关：默认 false（0），且生效前提是 PS2X_CPU_DIRTY_PRESENT=1。
inline bool LoadCpuDirtyPresentReadEnabledFromEnv() noexcept
{
    return ParseDirtyPresentBoolEnv("PS2X_CPU_DIRTY_PRESENT_READ");
}

// Present 行数/耗时采样开关：默认 false（0）。
inline bool LoadCpuDirtyPresentStatsEnabledFromEnv() noexcept
{
    return ParseDirtyPresentBoolEnv("PS2X_CPU_DIRTY_STATS");
}

inline uint32_t DirtyPresentPageWidth(uint8_t psm) noexcept
{
    return (psm == GS_PSM_T8 || psm == GS_PSM_T8H || psm == GS_PSM_T4 ||
            psm == GS_PSM_T4HL || psm == GS_PSM_T4HH)
               ? 128u
               : 64u;
}

inline uint32_t DirtyPresentPageHeight(uint8_t psm) noexcept
{
    switch (psm)
    {
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
    case GS_PSM_T8:
    case GS_PSM_T8H:
        return 64u;
    case GS_PSM_T4:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        return 128u;
    default:
        return 32u;
    }
}

// 写侧增量脏记录：独立于读侧解码槽累积，避免异步 CaptureFrameNow 与 Present 的锁竞争与吞脏。
struct GSDirtyDelta
{
    struct FrameRecord
    {
        bool valid = false;
        uint32_t fbpBlocks = 0u;
        uint32_t fbwUnits = 0u;
        uint8_t psm = 0u;
        GSDirtyScanlineMask vramRows{};
        std::array<uint64_t, kCpuPageWords> touchedPages{};
    };

    bool fullInvalidate = false;
    std::array<FrameRecord, kCpuCacheSlotCount> frames{};
    // 超过 2 个不同目标缓冲时的溢出页集合，保守投影到全部读侧槽。
    std::array<uint64_t, kCpuPageWords> overflowPages{};

    void Clear() noexcept
    {
        fullInvalidate = false;
        for (auto &f : frames)
        {
            f.valid = false;
            f.vramRows.Clear();
            f.touchedPages.fill(0ull);
        }
        overflowPages.fill(0ull);
    }

    void SetFullInvalidate() noexcept
    {
        Clear();
        fullInvalidate = true;
    }

    void RecordFrameRows(uint32_t fbpBlocks,
                         uint32_t fbwUnits,
                         uint8_t psm,
                         uint32_t y0,
                         uint32_t y1) noexcept
    {
        if (fullInvalidate || y0 > y1)
            return;
        if (y0 >= kCpuMaxScanlines)
        {
            SetFullInvalidate();
            return;
        }
        const uint32_t clampedY1 = std::min<uint32_t>(y1, kCpuMaxScanlines - 1u);
        const uint32_t normFbw = std::max<uint32_t>(1u, fbwUnits);
        const uint32_t pageW = DirtyPresentPageWidth(psm);
        const uint32_t pageH = DirtyPresentPageHeight(psm);
        const uint32_t stridePixels = normFbw * 64u;
        const uint32_t stridePages = std::max<uint32_t>(1u, (stridePixels + pageW - 1u) / pageW);
        const uint32_t basePage = (fbpBlocks >> 5u) & (kCpuVramPages - 1u);
        // 非页对齐基址（32 块 = 1 页）的 swizzle 块会跨入下一页，必须保守计入 +1 页。
        const bool unalignedBase = (fbpBlocks & 31u) != 0u;
        const uint32_t pyStart = y0 / pageH;
        const uint32_t pyEnd = clampedY1 / pageH;

        std::array<uint64_t, kCpuPageWords> pages{};
        for (uint32_t py = pyStart; py <= pyEnd; ++py)
        {
            const uint32_t rowBase = basePage + py * stridePages;
            for (uint32_t px = 0u; px < stridePages; ++px)
            {
                const uint32_t p = (rowBase + px) & (kCpuVramPages - 1u);
                pages[p >> 6u] |= (1ull << (p & 63u));
                if (unalignedBase)
                {
                    const uint32_t pNext = (p + 1u) & (kCpuVramPages - 1u);
                    pages[pNext >> 6u] |= (1ull << (pNext & 63u));
                }
            }
        }

        FrameRecord *dst = nullptr;
        for (auto &f : frames)
        {
            if (f.valid && f.fbpBlocks == fbpBlocks && f.fbwUnits == normFbw && f.psm == psm)
            {
                dst = &f;
                break;
            }
        }
        if (!dst)
        {
            for (auto &f : frames)
            {
                if (!f.valid)
                {
                    f.valid = true;
                    f.fbpBlocks = fbpBlocks;
                    f.fbwUnits = normFbw;
                    f.psm = psm;
                    f.vramRows.Clear();
                    f.touchedPages.fill(0ull);
                    dst = &f;
                    break;
                }
            }
        }

        if (dst)
        {
            dst->vramRows.SetRowRange(y0, clampedY1);
            for (uint32_t w = 0u; w < kCpuPageWords; ++w)
                dst->touchedPages[w] |= pages[w];
        }
        else
        {
            for (uint32_t w = 0u; w < kCpuPageWords; ++w)
                overflowPages[w] |= pages[w];
        }
    }

    void MergeFrom(const GSDirtyDelta &other) noexcept
    {
        if (fullInvalidate)
            return;
        if (other.fullInvalidate)
        {
            SetFullInvalidate();
            return;
        }
        for (uint32_t w = 0u; w < kCpuPageWords; ++w)
            overflowPages[w] |= other.overflowPages[w];

        for (const auto &src : other.frames)
        {
            if (!src.valid)
                continue;
            FrameRecord *dst = nullptr;
            for (auto &f : frames)
            {
                if (f.valid && f.fbpBlocks == src.fbpBlocks && f.fbwUnits == src.fbwUnits && f.psm == src.psm)
                {
                    dst = &f;
                    break;
                }
            }
            if (!dst)
            {
                for (auto &f : frames)
                {
                    if (!f.valid)
                    {
                        f = src;
                        dst = &f;
                        break;
                    }
                }
            }
            else
            {
                dst->vramRows.UnionWith(src.vramRows);
                for (uint32_t w = 0u; w < kCpuPageWords; ++w)
                    dst->touchedPages[w] |= src.touchedPages[w];
            }
            if (!dst)
            {
                for (uint32_t w = 0u; w < kCpuPageWords; ++w)
                    overflowPages[w] |= src.touchedPages[w];
            }
        }
    }
};

class GSCpuDirtyPresentCache
{
public:
    struct Slot
    {
        bool valid = false;
        GSCpuPresentCacheKey key{};
        std::vector<uint8_t> rgba;
        // 统一保存显示局部坐标 [0, key.height - 1] 的脏行掩码
        GSDirtyScanlineMask dirtyRows{};
        std::array<uint64_t, kCpuPageWords> dirtyPages{};
        uint64_t lastUseSeq = 0ull;
    };

    void ConfigureFromEnv() noexcept
    {
        enabled_ = LoadCpuDirtyPresentEnabledFromEnv();
        InvalidateAll();
    }

    void SetEnabled(bool enabled) noexcept
    {
        enabled_ = enabled;
        InvalidateAll();
    }

    bool IsEnabled() const noexcept { return enabled_; }

    void InvalidateAll() noexcept
    {
        for (auto &slot : slots_)
        {
            slot.valid = false;
            slot.dirtyRows.SetFullFrame();
            slot.dirtyPages.fill(~0ull);
        }
        lastDirtyY0_ = 0u;
        lastDirtyY1_ = 0u;
        lastWasFullFrame_ = true;
    }

    // 仅在 Present 线程持 m_presentCacheMutex 调用：将本次抽出的写侧增量合入持久槽。
    void ApplyDirtyDelta(const GSDirtyDelta &delta) noexcept
    {
        if (!enabled_)
            return;
        if (delta.fullInvalidate)
        {
            InvalidateAll();
            return;
        }
        for (auto &slot : slots_)
        {
            if (!slot.valid)
                continue;
            for (uint32_t w = 0u; w < kCpuPageWords; ++w)
                slot.dirtyPages[w] |= delta.overflowPages[w];

            for (const auto &rec : delta.frames)
            {
                if (!rec.valid)
                    continue;
                if (slot.key.fbp == rec.fbpBlocks && slot.key.fbw == rec.fbwUnits && slot.key.psm == rec.psm)
                {
                    // 同目标布局：扣减 slot.key.dby 转成显示局部坐标精确标脏
                    slot.dirtyRows.UnionShiftedFrom(rec.vramRows, slot.key.dby, slot.key.height);
                }
                else
                {
                    // 异目标/异 PSM 别名写入：合入页级脏掩码，等待读侧保守投影
                    for (uint32_t w = 0u; w < kCpuPageWords; ++w)
                        slot.dirtyPages[w] |= rec.touchedPages[w];
                }
            }
        }
    }

    // 兼容单线程直接记脏入口（单元测试/回退用）
    void MarkFrameRowsDirty(uint32_t fbpBlocks,
                            uint32_t fbwUnits,
                            uint8_t psm,
                            uint32_t y0,
                            uint32_t y1) noexcept
    {
        if (!enabled_)
            return;
        GSDirtyDelta d;
        d.RecordFrameRows(fbpBlocks, fbwUnits, psm, y0, y1);
        ApplyDirtyDelta(d);
    }

    void MarkSinglePixelDirty(uint32_t psm, uint32_t baseBlocks, uint32_t bwUnits, uint32_t x, uint32_t y) noexcept
    {
        (void)x;
        MarkFrameRowsDirty(baseBlocks, bwUnits, static_cast<uint8_t>(psm), y, y);
    }

    // 获取持久槽并计算本帧需解码的显示局部行掩码；不安全模式返回 nullptr 回退全帧。
    // 不在此处清位：调用方解码成功后调 CommitPresentSlot，失败调 AbortPresentSlot。
    Slot *BeginPresentSlot(const GSCpuPresentCacheKey &key, GSDirtyScanlineMask &outRowsToDecode) noexcept
    {
        if (!enabled_)
        {
            outRowsToDecode.SetFullFrame();
            return nullptr;
        }

        // 隔行场模式（INT=1, FFMD=0）与双 CRT 合成保守回退全帧解码。
        const bool isInterlacedFieldMode = (key.interlaceMode == 1u);
        if (isInterlacedFieldMode || key.dualCrt != 0u)
        {
            outRowsToDecode.SetFullFrame();
            return nullptr;
        }

        const size_t requiredBytes =
            static_cast<size_t>(key.hostWidth) * static_cast<size_t>(key.hostHeight) * 4u;
        if (requiredBytes == 0u)
        {
            outRowsToDecode.SetFullFrame();
            return nullptr;
        }

        Slot *chosen = nullptr;
        for (auto &slot : slots_)
        {
            if (slot.valid && slot.key == key && slot.rgba.size() == requiredBytes)
            {
                chosen = &slot;
                break;
            }
        }

        if (!chosen)
        {
            // 未命中：驱逐 LRU 槽并强制首帧全量解码，防止旧缓冲像素残留。
            chosen = &slots_[0];
            for (uint32_t i = 1u; i < kCpuCacheSlotCount; ++i)
            {
                if (!slots_[i].valid || slots_[i].lastUseSeq < chosen->lastUseSeq)
                    chosen = &slots_[i];
            }
            chosen->valid = true;
            chosen->key = key;
            chosen->rgba.assign(requiredBytes, 0u);
            chosen->dirtyRows.SetFullFrame();
            chosen->dirtyPages.fill(0ull);
        }

        chosen->lastUseSeq = ++useSeq_;

        outRowsToDecode = chosen->dirtyRows;
        if (!outRowsToDecode.fullFrame)
        {
            ProjectDirtyPagesToRows(*chosen, outRowsToDecode);
        }

        lastWasFullFrame_ = outRowsToDecode.fullFrame;
        if (!outRowsToDecode.ComputeDirtyBand(key.height, lastDirtyY0_, lastDirtyY1_))
        {
            lastDirtyY0_ = 0u;
            lastDirtyY1_ = 0u;
        }
        return chosen;
    }

    // 解码成功写回 slot->rgba 后调用：原子清零该槽脏位。
    void CommitPresentSlot(Slot *slot) noexcept
    {
        if (!slot)
            return;
        slot->dirtyRows.Clear();
        slot->dirtyPages.fill(0ull);
    }

    // 解码失败时调用：作废该槽，确保下一帧走全量重绘。
    void AbortPresentSlot(Slot *slot) noexcept
    {
        if (!slot)
            return;
        slot->valid = false;
        slot->dirtyRows.SetFullFrame();
        slot->dirtyPages.fill(~0ull);
        lastWasFullFrame_ = true;
    }

    void GetLastPresentDirtyRowBand(uint32_t &outY0, uint32_t &outY1, bool &outFullFrame) const noexcept
    {
        outY0 = lastDirtyY0_;
        outY1 = lastDirtyY1_;
        outFullFrame = lastWasFullFrame_;
    }

private:
    static void ProjectDirtyPagesToRows(const Slot &slot, GSDirtyScanlineMask &outRows) noexcept
    {
        bool anyDirtyPage = false;
        for (uint64_t w : slot.dirtyPages)
        {
            if (w != 0ull)
            {
                anyDirtyPage = true;
                break;
            }
        }
        if (!anyDirtyPage || slot.key.height == 0u)
            return;

        const uint32_t pageW = DirtyPresentPageWidth(slot.key.psm);
        const uint32_t pageH = DirtyPresentPageHeight(slot.key.psm);
        const uint32_t stridePixels = std::max<uint32_t>(1u, slot.key.fbw) * 64u;
        const uint32_t stridePages = std::max<uint32_t>(1u, (stridePixels + pageW - 1u) / pageW);
        const uint32_t basePage = (slot.key.fbp >> 5u) & (kCpuVramPages - 1u);
        const bool unalignedBase = (slot.key.fbp & 31u) != 0u;

        const uint32_t pyStart = slot.key.dby / pageH;
        const uint32_t pyEnd = (slot.key.dby + slot.key.height - 1u) / pageH;

        for (uint32_t py = pyStart; py <= pyEnd; ++py)
        {
            const uint32_t rowBase = basePage + py * stridePages;
            bool pageRowDirty = false;
            for (uint32_t px = 0u; px < stridePages; ++px)
            {
                const uint32_t p = (rowBase + px) & (kCpuVramPages - 1u);
                if ((slot.dirtyPages[p >> 6u] & (1ull << (p & 63u))) != 0ull)
                {
                    pageRowDirty = true;
                    break;
                }
                if (unalignedBase)
                {
                    const uint32_t pNext = (p + 1u) & (kCpuVramPages - 1u);
                    if ((slot.dirtyPages[pNext >> 6u] & (1ull << (pNext & 63u))) != 0ull)
                    {
                        pageRowDirty = true;
                        break;
                    }
                }
            }
            if (pageRowDirty)
            {
                const uint32_t vramY0 = py * pageH;
                const uint32_t vramY1 = (py + 1u) * pageH - 1u;
                if (vramY1 < slot.key.dby)
                    continue;
                const uint32_t localY0 = (vramY0 > slot.key.dby) ? (vramY0 - slot.key.dby) : 0u;
                const uint32_t localY1 = std::min<uint32_t>(slot.key.height - 1u, vramY1 - slot.key.dby);
                if (localY0 <= localY1)
                    outRows.SetRowRange(localY0, localY1);
            }
        }
    }

    bool enabled_ = false;
    std::array<Slot, kCpuCacheSlotCount> slots_{};
    uint64_t useSeq_ = 0ull;
    uint32_t lastDirtyY0_ = 0u;
    uint32_t lastDirtyY1_ = 0u;
    bool lastWasFullFrame_ = true;
};

} // namespace ps2x::gs::cpu