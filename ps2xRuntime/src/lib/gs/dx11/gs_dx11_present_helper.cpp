#include "gs_dx11_present_helper.h"

#include <algorithm>
#include <cstring>

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86_FP)
#include <emmintrin.h> // x86-64-v2 基线保证 SSE2 可用
#define PS2X_PRESENT_HAS_SSE2 1
#else
#define PS2X_PRESENT_HAS_SSE2 0
#endif

namespace ps2x::gs::dx11
{

namespace
{
constexpr uint32_t kOpaqueBlackRgba = 0xFF000000u;
} // namespace

void GSDx11PresentHelper::Reset() noexcept
{
    m_stagingStridePixels = 0u;
    m_stagingHeight = 0u;
    m_prevValidWidth = 0u;
    m_prevValidHeight = 0u;
    m_lastEpoch = 0ull;
    m_lastDisplaySig = 0ull;
    m_hasValidStaging = false;
}

bool GSDx11PresentHelper::IsFrameAlphaAllOpaque(const uint32_t *pixels,
                                                uint32_t width,
                                                uint32_t height,
                                                uint32_t stridePixels) noexcept
{
    if (!pixels || width == 0u || height == 0u || stridePixels < width)
        return false;

    uint32_t accAlpha = 0xFF000000u;
    for (uint32_t y = 0u; y < height; ++y)
    {
        const uint32_t *row = pixels + static_cast<size_t>(y) * stridePixels;
        uint32_t x = 0u;

#if PS2X_PRESENT_HAS_SSE2
        // 每拍 4 像素按位与归约，只要出现任意 alpha != 0xFF 立刻短路返回，节省 DDR3 UMA 带宽
        __m128i vAcc = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        for (; x + 4u <= width; x += 4u)
        {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(row + x));
            vAcc = _mm_and_si128(vAcc, v);
        }
        alignas(16) uint32_t lanes[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(lanes), vAcc);
        accAlpha &= lanes[0] & lanes[1] & lanes[2] & lanes[3];
        if ((accAlpha & 0xFF000000u) != 0xFF000000u)
            return false;
#endif

        for (; x < width; ++x)
        {
            accAlpha &= row[x];
        }
        if ((accAlpha & 0xFF000000u) != 0xFF000000u)
            return false;
    }
    return true;
}

PresentFrameResult GSDx11PresentHelper::PreparePresent(const PresentFrameInput &in) noexcept
{
    PresentFrameResult out{};
    if (!in.srcPixels || in.width == 0u || in.height == 0u)
        return out;

    const uint32_t outW = std::max(in.surfaceWidth, in.width);
    const uint32_t outH = std::max(in.surfaceHeight, in.height);
    const uint32_t srcStride = std::max(in.srcStridePixels, in.width);

    // 1) 防重复拷贝：同一 VRAM 写入代数与显示签名，直接复用已落盘 staging
    if (m_hasValidStaging &&
        in.vramWriteEpoch == m_lastEpoch &&
        in.displaySignature == m_lastDisplaySig &&
        m_stagingStridePixels == outW &&
        m_stagingHeight == outH)
    {
        ++m_stats.cachedReuses;
        out.pixels = reinterpret_cast<const uint8_t *>(m_staging.data());
        out.width = outW;
        out.height = outH;
        out.strideBytes = outW * 4u;
        out.path = PresentPathTaken::ReusedCached;
        return out;
    }

    // 2) 直传分流：仅线性 RGBA32、无 stride/几何残余、且整帧 alpha==0xFF 才允许直传
    const bool noResidualGeometry = (in.width == outW) && (in.height == outH) && (srcStride == outW);
    if (in.isLinearRgba32 && noResidualGeometry &&
        IsFrameAlphaAllOpaque(in.srcPixels, in.width, in.height, srcStride))
    {
        ++m_stats.directPasses;
        m_prevValidWidth = in.width;
        m_prevValidHeight = in.height;
        m_lastEpoch = in.vramWriteEpoch;
        m_lastDisplaySig = in.displaySignature;
        m_hasValidStaging = false;

        out.pixels = reinterpret_cast<const uint8_t *>(in.srcPixels);
        out.width = outW;
        out.height = outH;
        out.strideBytes = outW * 4u;
        out.path = PresentPathTaken::DirectZeroCopy;
        return out;
    }

    // 3) Staging 回拷：复用缓冲（避免每帧反复分配），强制补齐 alpha=0xFF，清理残余列/尾行
    const size_t needPixels = static_cast<size_t>(outW) * outH;
    const bool geometryChanged = (m_stagingStridePixels != outW || m_stagingHeight != outH);
    if (m_staging.size() < needPixels)
    {
        m_staging.resize(needPixels, kOpaqueBlackRgba);
    }
    else if (geometryChanged)
    {
        std::fill_n(m_staging.data(), needPixels, kOpaqueBlackRgba);
    }

    const uint32_t clearRightEnd = std::min(outW, std::max(m_prevValidWidth, outW));
    const bool needWidthShrinkClear = (in.width < clearRightEnd);

    for (uint32_t y = 0u; y < in.height; ++y)
    {
        const uint32_t *srcRow = in.srcPixels + static_cast<size_t>(y) * srcStride;
        uint32_t *dstRow = m_staging.data() + static_cast<size_t>(y) * outW;

        for (uint32_t x = 0u; x < in.width; ++x)
        {
            dstRow[x] = srcRow[x] | kOpaqueBlackRgba;
        }
        // 宽度收缩清残余列：[in.width, clearRightEnd)
        if (needWidthShrinkClear)
        {
            std::fill(dstRow + in.width, dstRow + clearRightEnd, kOpaqueBlackRgba);
        }
    }
    if (needWidthShrinkClear)
    {
        ++m_stats.widthShrinkClears;
    }

    // 尾部清行：高度收缩或画布高于有效高度时清理 [in.height, clearBottomEnd)
    const uint32_t clearBottomEnd = std::min(outH, std::max(m_prevValidHeight, outH));
    if (in.height < clearBottomEnd)
    {
        for (uint32_t y = in.height; y < clearBottomEnd; ++y)
        {
            uint32_t *dstRow = m_staging.data() + static_cast<size_t>(y) * outW;
            std::fill(dstRow, dstRow + outW, kOpaqueBlackRgba);
        }
        ++m_stats.tailRowClears;
    }

    m_stagingStridePixels = outW;
    m_stagingHeight = outH;
    m_prevValidWidth = in.width;
    m_prevValidHeight = in.height;
    m_lastEpoch = in.vramWriteEpoch;
    m_lastDisplaySig = in.displaySignature;
    m_hasValidStaging = true;
    ++m_stats.stagedCopies;

    out.pixels = reinterpret_cast<const uint8_t *>(m_staging.data());
    out.width = outW;
    out.height = outH;
    out.strideBytes = outW * 4u;
    out.path = PresentPathTaken::StagedConverted;
    return out;
}

} // namespace ps2x::gs::dx11