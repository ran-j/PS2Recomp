// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_non_indexed_tex.h
// R6-D2：非索引纹理（CT32/CT24/CT16/CT16S）最小自包含解码缓存（Texture2D + SRV，绑定 t1）。
// 不复用 CLUT 槽，不依赖 GSDx11PageSet / gs_dx11_pages.h，仅用 vramWriteEpoch 与 InvalidateVramCache 同步失效。
// 资源或格式探测失败仅粘性关闭本模块并回退基线/CPU，绝不触发整卡 OnDeviceLost。
#pragma once

#include "runtime/gs/gs_types.h"

#include <array>
#include <cstdint>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <vector>
#include <wrl/client.h>

class GSDx11Device;

struct GSDx11NonIndexedTexStats
{
    uint64_t hits = 0ull;
    uint64_t misses = 0ull;
    uint64_t allocs = 0ull;
    uint64_t subrectReuses = 0ull;
    uint64_t evictions = 0ull;
    uint64_t invalidations = 0ull;
};

class GSDx11NonIndexedTexCache
{
public:
    static constexpr uint32_t kCapacity = 16u;
    static constexpr uint16_t kMaxTexDim = 1024u;

    GSDx11NonIndexedTexCache() noexcept = default;
    ~GSDx11NonIndexedTexCache() { Shutdown(); }

    GSDx11NonIndexedTexCache(const GSDx11NonIndexedTexCache &) = delete;
    GSDx11NonIndexedTexCache &operator=(const GSDx11NonIndexedTexCache &) = delete;

    // 探测 R8G8B8A8_UNORM 的 2D Texture Load/Sample 能力；失败仅粘性关闭本模块。
    bool Initialize(GSDx11Device &device, const uint8_t *hostVram, uint32_t vramSize) noexcept;
    void Shutdown() noexcept;
    void Reset() noexcept;

    // VRAM 发生写入或 TextureFlush 时调用：仅标记槽位逻辑失效，保留已分配 Texture2D 以便后续子矩形复用。
    void InvalidateVramCache() noexcept;

    bool Ready() const noexcept { return ready_ && !stickyFallback_; }
    bool StickyFallback() const noexcept { return stickyFallback_; }
    const char *LastError() const noexcept { return lastError_; }
    const GSDx11NonIndexedTexStats &Stats() const noexcept { return stats_; }

    static bool IsSupportedPsm(uint8_t psm) noexcept
    {
        return psm == GS_PSM_CT32 || psm == GS_PSM_CT24 ||
               psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
    }

    // 获取或构建 (tbp0, tbw, psm, width, height, vramWriteEpoch) 对应的 R8G8B8A8_UNORM SRV（绑定 t1）。
    // 键刻意不包含 ta0 / ta1 / aem / clutEpoch（CT24/CT16 Alpha 规则在 HLSL ApplyNonIndexedTexAlpha 实时展开）。
    ID3D11ShaderResourceView *EnsureTexSrv(const GSTex0Reg &tex0, uint16_t width, uint16_t height,
                                           uint32_t vramWriteEpoch) noexcept;

private:
    struct TexKey
    {
        uint32_t tbp0 = 0u;
        uint8_t tbw = 0u;
        uint8_t psm = 0u;
        uint16_t width = 0u;
        uint16_t height = 0u;
        uint32_t vramEpoch = 0u;

        bool operator==(const TexKey &o) const noexcept
        {
            return tbp0 == o.tbp0 && tbw == o.tbw && psm == o.psm &&
                   width == o.width && height == o.height && vramEpoch == o.vramEpoch;
        }
    };

    struct TexSlot
    {
        bool valid = false;
        TexKey key{};
        uint64_t lastUseSeq = 0ull;
        uint16_t allocW = 0u;
        uint16_t allocH = 0u;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    };

    void MarkStickyFallback(const char *reason) noexcept;
    bool RecreateSlot(TexSlot &slot, uint16_t width, uint16_t height) noexcept;
    void DecodeToRgba8(const GSTex0Reg &tex0, uint16_t width, uint16_t height, uint32_t *dstRgba) const noexcept;

    GSDx11Device *device_ = nullptr;
    const uint8_t *hostVram_ = nullptr;
    uint32_t vramSize_ = 0u;

    bool ready_ = false;
    bool stickyFallback_ = false;
    char lastError_[160]{};

    std::array<TexSlot, kCapacity> slots_{};
    std::vector<uint32_t> scratchRgba_;
    uint64_t useSeq_ = 0ull;
    GSDx11NonIndexedTexStats stats_{};
};