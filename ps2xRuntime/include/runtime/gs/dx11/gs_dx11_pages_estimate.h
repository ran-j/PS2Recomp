#pragma once

#include "runtime/gs/dx11/gs_dx11_pages.h"
#include "runtime/gs/dx11/gs_dx11_eval.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <cstdint>

// round3 B5：目标脏页估计的两套实现，供后端热路径与自检等价性校验共用。
//
// Precise：按 PS2 块 swizzle 地址逐像素求页交集（与 GSCpuBackend 同一套 GSMem 页表）。
//          精确，但全屏大图元约 W*H 次 TargetPixelOffset 调用。
// Fast：   保守上界估计。先按行线性 stride 取页范围（保证不漏标任何被触及的行），
//          再按 64 像素列步长 / 页行步长采样补标；Fast 结果一定是 Precise 的超集
//          （自检用例断言 Fast ⊇ Precise）。未支持 PSM 兜底线性占位。
//
// 注意：Fast 宁可多标页、不可漏标；漏标脏页会导致 GPU 写入未被回拷而出现残影。

namespace
{
inline uint32_t PagesEstimateBpp(uint8_t psm) noexcept
{
    return (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S) ? 2u : 4u;
}
} // namespace

// 逐像素 swizzle 精确估计。
inline GSDx11PageSet EstimateTargetPagesPrecise(uint32_t baseBlocks, uint32_t fbw, uint8_t psm,
                                                const GSDx11Bbox &box) noexcept
{
    GSDx11PageSet out{};
    if (!box.valid || fbw == 0u) return out;
    const GSMem::PixelOffsetFn offset = GSMem::TargetPixelOffset(psm);
    const uint32_t bpp = PagesEstimateBpp(psm);
    for (int32_t y = box.minY; y <= box.maxY; ++y)
    {
        if (y < 0) continue;
        for (int32_t x = box.minX; x <= box.maxX; ++x)
        {
            if (x < 0) continue;
            uint32_t byteOff;
            if (offset != nullptr)
                byteOff = offset(baseBlocks, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
            else
                byteOff = baseBlocks * 256u + static_cast<uint32_t>(y) * fbw * 64u * bpp +
                          static_cast<uint32_t>(x) * bpp;
            out.set(GSDx11PageSet::pageOfOffset(byteOff));
        }
    }
    return out;
}

namespace
{
inline uint32_t FastPageWidth(uint8_t psm) noexcept
{
    return (psm == GS_PSM_T8 || psm == GS_PSM_T8H || psm == GS_PSM_T4 ||
            psm == GS_PSM_T4HL || psm == GS_PSM_T4HH)
               ? 128u
               : 64u;
}

inline uint32_t FastPageHeight(uint8_t psm) noexcept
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
} // namespace

// 块线性瓦片保守快速估计（Fast ⊇ Precise）。
// 以页瓦片（pageW×pageH）网格取 bbox 覆盖的全部瓦片：任一被触及像素必属其瓦片，
// 故瓦片集合是逐像素 swizzle 结果的超集；不做页内逐像素寻址，开销近似 O(瓦片数)。
inline GSDx11PageSet EstimateTargetPagesFast(uint32_t baseBlocks, uint32_t fbw, uint8_t psm,
                                             const GSDx11Bbox &box) noexcept
{
    GSDx11PageSet out{};
    if (!box.valid || fbw == 0u) return out;
    const uint32_t pageW = FastPageWidth(psm);
    const uint32_t pageH = FastPageHeight(psm);
    // round6 R6-5：stridePages 向上取整，避免 T8/T4 奇数 fbw 向下取整少算 1 页。
    const uint32_t stridePages = std::max<uint32_t>(1u, (fbw * 64u + pageW - 1u) / pageW);
    const uint32_t basePage = (baseBlocks >> 5u) & (kGSDx11PageCount - 1u);
    // round6 R6-5：baseBlocks 非 32 块对齐时，页内块偏移可能向 basePage+1 进位，额外置位相邻页防漏标。
    const bool baseMisaligned = (baseBlocks & 31u) != 0u;

    const int32_t col0 = std::max(0, box.minX) / static_cast<int32_t>(pageW);
    const int32_t col1 = std::max(0, box.maxX) / static_cast<int32_t>(pageW);
    const int32_t row0 = std::max(0, box.minY) / static_cast<int32_t>(pageH);
    const int32_t row1 = std::max(0, box.maxY) / static_cast<int32_t>(pageH);
    for (int32_t tr = row0; tr <= row1; ++tr)
    {
        for (int32_t tc = col0; tc <= col1; ++tc)
        {
            const uint32_t page = (basePage + static_cast<uint32_t>(tr) * stridePages +
                                   static_cast<uint32_t>(tc)) &
                                  (kGSDx11PageCount - 1u);
            out.set(page);
            if (baseMisaligned)
            {
                out.set((page + 1u) & (kGSDx11PageCount - 1u));
            }
        }
    }
    // round6 R6-8：行线性兜底仅在标准 PSM 寻址表缺失（TargetPixelOffset==nullptr）时启用；
    // 标准 RT/Z 格式走瓦片网格即可严格 ⊇ Precise，避免整行宽线性区间造成近 1 倍过标。
    if (GSMem::TargetPixelOffset(psm) == nullptr)
    {
        const uint32_t bpp = PagesEstimateBpp(psm);
        const uint32_t strideBytes = fbw * 64u * bpp;
        const uint32_t startByte = baseBlocks * 256u + static_cast<uint32_t>(std::max(0, box.minY)) * strideBytes;
        const uint32_t rows = static_cast<uint32_t>(std::max(0, box.maxY) - std::max(0, box.minY) + 1);
        out.orWith(GSDx11PageSet::pagesForRect(startByte, rows * strideBytes));
    }
    return out;
}

// ---- R6-D5：物理页（1 页 = 32 块 × 256B = 8192B）→ 像素矩形换算 helper ----
struct GSDx11PsmPageGeom
{
    uint32_t pageW = 64u;   // 单页像素宽
    uint32_t pageH = 32u;   // 单页像素高
    uint32_t blockW = 8u;   // 单块（256B）像素宽
    uint32_t blockH = 8u;   // 单块像素高
    uint32_t bitsPerPx = 32u;
};

struct GSDx11PixelRect
{
    uint32_t x0 = 0u; // 含
    uint32_t y0 = 0u; // 含
    uint32_t x1 = 0u; // 不含
    uint32_t y1 = 0u; // 不含
};

// R6-D5：按 PS2 GS 物理页返回各 PSM 页宽/行高几何。
// 注：T8H/T4HL/T4HH 复用 32-bit CT32 高位通道，物理页尺寸为 64×32 而非 128×64/128×128。
inline constexpr GSDx11PsmPageGeom GetPsmPageGeometry(uint32_t psm) noexcept
{
    switch (psm & 0x3Fu)
    {
    case GS_PSM_CT32:
    case GS_PSM_CT24:
    case GS_PSM_Z32:
    case GS_PSM_Z24:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        return GSDx11PsmPageGeom{64u, 32u, 8u, 8u, 32u};
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return GSDx11PsmPageGeom{64u, 64u, 16u, 8u, 16u};
    case GS_PSM_T8:
        return GSDx11PsmPageGeom{128u, 64u, 16u, 16u, 8u};
    case GS_PSM_T4:
        return GSDx11PsmPageGeom{128u, 128u, 32u, 16u, 4u};
    default:
        return GSDx11PsmPageGeom{64u, 32u, 8u, 8u, 32u};
    }
}

// R6-D5：将单个物理页号（0..511，每页 8192B）换算为给定基址（256B 块）与缓冲宽（64px）下的像素矩形。
inline constexpr GSDx11PixelRect PageToPixelRect(uint32_t page, uint32_t baseBlocks,
                                                 uint32_t bw64, uint32_t psm) noexcept
{
    const GSDx11PsmPageGeom geom = GetPsmPageGeometry(psm);
    const uint32_t basePage = (baseBlocks >> 5u) & (kGSDx11PageCount - 1u);
    const uint32_t relPage = (page - basePage) & (kGSDx11PageCount - 1u);
    const uint32_t stridePx = (bw64 == 0u ? 1u : bw64) * 64u;
    const uint32_t stridePages = (stridePx + geom.pageW - 1u) / geom.pageW;
    const uint32_t pageCol = relPage % stridePages;
    const uint32_t pageRow = relPage / stridePages;
    return GSDx11PixelRect{
        pageCol * geom.pageW,
        pageRow * geom.pageH,
        (pageCol + 1u) * geom.pageW,
        (pageRow + 1u) * geom.pageH,
    };
}
