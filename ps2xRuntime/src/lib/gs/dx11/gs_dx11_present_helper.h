#pragma once

#include <cstdint>
#include <vector>

namespace ps2x::gs::dx11
{

enum class PresentPathTaken : uint8_t
{
    DirectZeroCopy = 0u,  // 整帧 alpha==0xFF 且布局无残余区，零拷贝直传
    ReusedCached = 1u,    // 同一 vramWriteEpoch + displaySignature，跳过重复回拷
    StagedConverted = 2u, // 经 staging 补全 alpha 并清理收缩残余列/尾行
};

struct PresentFrameInput
{
    const uint32_t *srcPixels = nullptr; // 已解 swizzle 的源 RGBA8888 指针
    uint32_t width = 0u;                 // 本帧有效宽度（像素）
    uint32_t height = 0u;                // 本帧有效高度（像素）
    uint32_t srcStridePixels = 0u;       // 源行步长（像素）
    uint32_t surfaceWidth = 0u;          // 目标画布总宽（像素，>= width）
    uint32_t surfaceHeight = 0u;         // 目标画布总高（像素，>= height）
    uint64_t vramWriteEpoch = 0ull;      // VRAM 写入代数（防重复拷贝键）
    uint64_t displaySignature = 0ull;    // 显示寄存器签名（防重复拷贝键）
    bool isLinearRgba32 = false;         // 仅线性 PSMCT32 才允许评估直传
};

struct PresentFrameResult
{
    const uint8_t *pixels = nullptr;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t strideBytes = 0u;
    PresentPathTaken path = PresentPathTaken::StagedConverted;
};

struct PresentHelperStats
{
    uint64_t directPasses = 0ull;
    uint64_t cachedReuses = 0ull;
    uint64_t stagedCopies = 0ull;
    uint64_t widthShrinkClears = 0ull;
    uint64_t tailRowClears = 0ull;
};

class GSDx11PresentHelper
{
public:
    GSDx11PresentHelper() noexcept = default;

    void Reset() noexcept;

    // 探测整帧 alpha 是否全为 0xFF（x86-64-v2 基线 SSE2 加速，无 AVX2/AVX-512 依赖）
    static bool IsFrameAlphaAllOpaque(const uint32_t *pixels,
                                      uint32_t width,
                                      uint32_t height,
                                      uint32_t stridePixels) noexcept;

    PresentFrameResult PreparePresent(const PresentFrameInput &in) noexcept;
    const PresentHelperStats &Stats() const noexcept { return m_stats; }

private:
    std::vector<uint32_t> m_staging{};
    uint32_t m_stagingStridePixels = 0u;
    uint32_t m_stagingHeight = 0u;
    uint32_t m_prevValidWidth = 0u;
    uint32_t m_prevValidHeight = 0u;
    uint64_t m_lastEpoch = 0ull;
    uint64_t m_lastDisplaySig = 0ull;
    bool m_hasValidStaging = false;
    PresentHelperStats m_stats{};
};

} // namespace ps2x::gs::dx11