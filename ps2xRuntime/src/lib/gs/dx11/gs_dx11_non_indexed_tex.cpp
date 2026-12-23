// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_non_indexed_tex.cpp
// R6-D2：CT32 / CT24 / CT16 / CT16S 非索引纹理经 GSMem 解 swizzle 上传为行优先 R8G8B8A8_UNORM。
#include "gs_dx11_non_indexed_tex.h"

#include "gs_dx11_device.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <cstdio>
#include <limits>

namespace
{
// 将 16-bit RGBA5551 展开为行优先 R8G8B8A8_UNORM 字节序（小端 uint32_t: R|G<<8|B<<16|A<<24）。
// Alpha 仅编码原始 1-bit（0xFF 表示 A=1，0x00 表示 A=0），与 HLSL ApplyNonIndexedTexAlpha 的
// `outCol.a >= 0x80u ? ta1 : ((aem && rgbZero) ? 0u : ta0)` 精确对齐，避免 ta0/ta1/aem 进入缓存键。
inline uint32_t ExpandCt16ToRgba8(uint32_t raw16) noexcept
{
    const uint32_t r = (raw16 & 0x1Fu) << 3u;
    const uint32_t g = ((raw16 >> 5u) & 0x1Fu) << 3u;
    const uint32_t b = ((raw16 >> 10u) & 0x1Fu) << 3u;
    const uint32_t a = ((raw16 >> 15u) & 1u) != 0u ? 0xFFu : 0x00u;
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}
} // namespace

void GSDx11NonIndexedTexCache::MarkStickyFallback(const char *reason) noexcept
{
    stickyFallback_ = true;
    ready_ = false;
    std::snprintf(lastError_, sizeof(lastError_), "%s", reason != nullptr ? reason : "non_indexed_tex_fallback");
}

bool GSDx11NonIndexedTexCache::Initialize(GSDx11Device &device, const uint8_t *hostVram, uint32_t vramSize) noexcept
{
    Shutdown();
    device_ = &device;
    hostVram_ = hostVram;
    vramSize_ = vramSize;
    stickyFallback_ = false;
    lastError_[0] = '\0';

    if (!device.Ready() || device.Device() == nullptr || device.Context() == nullptr ||
        hostVram_ == nullptr || vramSize_ == 0u)
    {
        MarkStickyFallback("Device or hostVram not ready");
        return false;
    }

    // 能力探测：核实 HD 4400 / 目标驱动支持 R8G8B8A8_UNORM 的 2D Texture Load 与 Sample
    UINT sup = 0u;
    const UINT req = D3D11_FORMAT_SUPPORT_TEXTURE2D |
                     D3D11_FORMAT_SUPPORT_SHADER_LOAD |
                     D3D11_FORMAT_SUPPORT_SHADER_SAMPLE;
    if (FAILED(device.Device()->CheckFormatSupport(DXGI_FORMAT_R8G8B8A8_UNORM, &sup)) || (sup & req) != req)
    {
        MarkStickyFallback("DXGI_FORMAT_R8G8B8A8_UNORM Texture2D Load/Sample unsupported");
        return false;
    }

    useSeq_ = 0ull;
    stats_ = GSDx11NonIndexedTexStats{};
    ready_ = true;
    return true;
}

void GSDx11NonIndexedTexCache::Shutdown() noexcept
{
    for (auto &s : slots_)
    {
        s.srv.Reset();
        s.tex.Reset();
        s.valid = false;
        s.allocW = 0u;
        s.allocH = 0u;
        s.lastUseSeq = 0ull;
    }
    scratchRgba_.clear();
    device_ = nullptr;
    hostVram_ = nullptr;
    vramSize_ = 0u;
    ready_ = false;
}

void GSDx11NonIndexedTexCache::Reset() noexcept
{
    useSeq_ = 0ull;
    InvalidateVramCache();
}

void GSDx11NonIndexedTexCache::InvalidateVramCache() noexcept
{
    for (auto &s : slots_)
    {
        s.valid = false;
    }
    ++stats_.invalidations;
}

bool GSDx11NonIndexedTexCache::RecreateSlot(TexSlot &slot, uint16_t width, uint16_t height) noexcept
{
    slot.srv.Reset();
    slot.tex.Reset();
    slot.valid = false;
    slot.allocW = 0u;
    slot.allocH = 0u;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device_->Device()->CreateTexture2D(&td, nullptr, slot.tex.GetAddressOf())))
    {
        MarkStickyFallback("CreateTexture2D(nonIndexed R8G8B8A8_UNORM) failed");
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1u;
    if (FAILED(device_->Device()->CreateShaderResourceView(slot.tex.Get(), &srvd, slot.srv.GetAddressOf())))
    {
        slot.tex.Reset();
        MarkStickyFallback("CreateShaderResourceView(nonIndexed) failed");
        return false;
    }

    slot.allocW = width;
    slot.allocH = height;
    ++stats_.allocs;
    return true;
}

void GSDx11NonIndexedTexCache::DecodeToRgba8(const GSTex0Reg &tex0, uint16_t width, uint16_t height,
                                             uint32_t *dstRgba) const noexcept
{
    // GSMem Read* 签名接受非 const uint8_t*（只读不写），此处去 const 适配既有接口
    uint8_t *vram = const_cast<uint8_t *>(hostVram_);
    const uint32_t safeBw = (tex0.tbw == 0u) ? 1u : static_cast<uint32_t>(tex0.tbw);
    const uint32_t tbp0 = tex0.tbp0;

    switch (tex0.psm)
    {
    case GS_PSM_CT32:
        for (uint32_t y = 0u; y < height; ++y)
        {
            uint32_t *row = dstRgba + static_cast<size_t>(y) * width;
            for (uint32_t x = 0u; x < width; ++x)
            {
                row[x] = GSMem::ReadCT32(vram, tbp0, safeBw, x, y);
            }
        }
        break;
    case GS_PSM_CT24:
        for (uint32_t y = 0u; y < height; ++y)
        {
            uint32_t *row = dstRgba + static_cast<size_t>(y) * width;
            for (uint32_t x = 0u; x < width; ++x)
            {
                // 高 8 位填 0xFF 占位；实际 CT24 Alpha 由 HLSL 按当前 ta0/aem 实时覆盖
                row[x] = (GSMem::ReadCT24(vram, tbp0, safeBw, x, y) & 0x00FFFFFFu) | 0xFF000000u;
            }
        }
        break;
    case GS_PSM_CT16:
        for (uint32_t y = 0u; y < height; ++y)
        {
            uint32_t *row = dstRgba + static_cast<size_t>(y) * width;
            for (uint32_t x = 0u; x < width; ++x)
            {
                row[x] = ExpandCt16ToRgba8(GSMem::ReadCT16(vram, tbp0, safeBw, x, y));
            }
        }
        break;
    case GS_PSM_CT16S:
        for (uint32_t y = 0u; y < height; ++y)
        {
            uint32_t *row = dstRgba + static_cast<size_t>(y) * width;
            for (uint32_t x = 0u; x < width; ++x)
            {
                row[x] = ExpandCt16ToRgba8(GSMem::ReadCT16S(vram, tbp0, safeBw, x, y));
            }
        }
        break;
    default:
        break;
    }
}

ID3D11ShaderResourceView *GSDx11NonIndexedTexCache::EnsureTexSrv(const GSTex0Reg &tex0,
                                                                 uint16_t width, uint16_t height,
                                                                 uint32_t vramWriteEpoch) noexcept
{
    if (!Ready() || device_ == nullptr || device_->Device() == nullptr || device_->Context() == nullptr ||
        hostVram_ == nullptr)
    {
        return nullptr;
    }
    if (!IsSupportedPsm(tex0.psm) || width == 0u || height == 0u || width > kMaxTexDim || height > kMaxTexDim)
    {
        return nullptr;
    }

    const TexKey key{tex0.tbp0, tex0.tbw, tex0.psm, width, height, vramWriteEpoch};
    ++useSeq_;

    // 1. 命中检查：键不含 ta0/ta1/aem/clutEpoch，直接复用 SRV
    for (auto &s : slots_)
    {
        if (s.valid && s.key == key && s.srv != nullptr)
        {
            s.lastUseSeq = useSeq_;
            ++stats_.hits;
            return s.srv.Get();
        }
    }
    ++stats_.misses;

    // 2. 选槽策略：
    //    (a) 优先复用已失效且物理尺寸 >= (width, height) 中面积最小的槽（走子矩形上传，省 CreateTexture2D）；
    //    (b) 其次选尚未分配的空槽；
    //    (c) 槽满按 LRU（lastUseSeq 最小）淘汰。
    TexSlot *victim = nullptr;
    uint32_t bestArea = UINT32_MAX;
    for (auto &s : slots_)
    {
        if (!s.valid && s.tex != nullptr && s.allocW >= width && s.allocH >= height)
        {
            const uint32_t area = static_cast<uint32_t>(s.allocW) * static_cast<uint32_t>(s.allocH);
            if (area < bestArea)
            {
                bestArea = area;
                victim = &s;
            }
        }
    }
    if (victim == nullptr)
    {
        for (auto &s : slots_)
        {
            if (!s.valid && s.tex == nullptr)
            {
                victim = &s;
                break;
            }
        }
    }
    if (victim == nullptr)
    {
        victim = &slots_[0];
        for (auto &s : slots_)
        {
            if (s.lastUseSeq < victim->lastUseSeq)
            {
                victim = &s;
            }
        }
        if (victim->valid) ++stats_.evictions;
    }

    // 3. 物理尺寸不足或首次分配时重建 Texture2D+SRV；大槽可直接复用并走子矩形上传
    const bool needAlloc = (victim->tex == nullptr || victim->srv == nullptr ||
                            victim->allocW < width || victim->allocH < height);
    if (needAlloc)
    {
        if (!RecreateSlot(*victim, width, height))
        {
            return nullptr;
        }
    }
    else if (victim->allocW != width || victim->allocH != height)
    {
        ++stats_.subrectReuses;
    }

    // 4. 经 GSMem 解 swizzle 至线性 RGBA8 暂存缓冲
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (scratchRgba_.size() < pixelCount) scratchRgba_.resize(pixelCount);
    DecodeToRgba8(tex0, width, height, scratchRgba_.data());

    // 5. 大槽复用走 D3D11_BOX 子矩形 UpdateSubresource；同尺寸直接整图上传。
    //    HLSL 端按逻辑 g_texSize.xy 配合整数 Load 采样，不受底层物理 allocW/allocH 影响。
    const UINT rowPitch = static_cast<UINT>(width) * sizeof(uint32_t);
    if (victim->allocW == width && victim->allocH == height)
    {
        device_->Context()->UpdateSubresource(victim->tex.Get(), 0u, nullptr, scratchRgba_.data(), rowPitch, 0u);
    }
    else
    {
        const D3D11_BOX box{0u, 0u, 0u, width, height, 1u};
        device_->Context()->UpdateSubresource(victim->tex.Get(), 0u, &box, scratchRgba_.data(), rowPitch, 0u);
    }

    victim->valid = true;
    victim->key = key;
    victim->lastUseSeq = useSeq_;
    return victim->srv.Get();
}