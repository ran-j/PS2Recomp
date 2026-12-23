// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_hwrt_resolve.h
// R6-D14：HW_RT (RTV/DSV) → staging → hostVram 围栏同步/异步 resolve 管理器
// 严禁依靠 hostNewer_ 反推 RTV 脏页；显式维护 active 目标元数据、脏标志、脏矩形与双 EVENT 槽。
#pragma once

#include "gs_dx11_device.h"
#include "gs_dx11_vram.h"
#include "runtime/gs/dx11/gs_dx11_pages.h"

#include <array>
#include <cstdint>
#include <d3d11_1.h>
#include <wrl/client.h>

struct GSDx11HwRtTargetKey
{
    uint32_t fbp = 0u;
    uint32_t fbw = 0u;
    uint32_t psm = 0u;
    uint32_t zbp = 0u;
    uint32_t zpsm = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;

    bool operator==(const GSDx11HwRtTargetKey &o) const noexcept
    {
        return fbp == o.fbp && fbw == o.fbw && psm == o.psm &&
               zbp == o.zbp && zpsm == o.zpsm &&
               width == o.width && height == o.height;
    }
    bool operator!=(const GSDx11HwRtTargetKey &o) const noexcept { return !(*this == o); }
};

struct GSDx11HwRtRect
{
    uint32_t left = 0u;
    uint32_t top = 0u;
    uint32_t right = 0u;
    uint32_t bottom = 0u;

    bool empty() const noexcept { return left >= right || top >= bottom; }
};

struct GSDx11HwRtResolveStats
{
    uint64_t syncResolves = 0ull;
    uint64_t asyncSubmits = 0ull;
    uint64_t asyncHarvests = 0ull;
    uint64_t asyncPendingSkips = 0ull;
    uint64_t skippedClean = 0ull;
    uint64_t subRegionCopies = 0ull;
    uint64_t fullCopies = 0ull;
    uint64_t resolvedPages = 0ull;
};

class GSDx11HwRtResolver
{
public:
    static constexpr uint32_t kSlotCount = 2u;

    GSDx11HwRtResolver() = default;
    ~GSDx11HwRtResolver();

    GSDx11HwRtResolver(const GSDx11HwRtResolver &) = delete;
    GSDx11HwRtResolver &operator=(const GSDx11HwRtResolver &) = delete;

    bool Initialize(uint8_t *hostVram, uint32_t vramSize, GSDx11Device &device, bool traceEnabled) noexcept;
    void Shutdown() noexcept;
    void SetTraceEnabled(bool enabled) noexcept { traceEnabled_ = enabled; }

    // 绑定/记录当前活跃 HW_RT 表面（RTV 颜色纹理与可选 DSV 深度纹理）
    bool SetActiveTarget(const GSDx11HwRtTargetKey &key,
                         ID3D11Texture2D *colorTex,
                         ID3D11Texture2D *depthTex) noexcept;
    // 主机整块覆盖/上传后失效活跃 HW_RT 缓存，禁止沿用过时 RTV
    void InvalidateActiveTarget() noexcept;

    // 显式记录 HW_RT 绘制脏区（严禁从 hostNewer_ 推断）
    void NoteHwRtDraw(const GSDx11HwRtRect &dirtyRect,
                      bool wroteColor,
                      bool wroteDepth,
                      const GSDx11PageSet &colorPages,
                      const GSDx11PageSet &depthPages) noexcept;

    bool IsTargetActive() const noexcept { return targetActive_; }
    const GSDx11HwRtTargetKey &ActiveKey() const noexcept { return activeKey_; }
    bool HasDirtyWork() const noexcept { return colorDirty_ || depthDirty_; }
    bool HasInFlight() const noexcept;
    bool HasDirtyOrInFlight() const noexcept { return HasDirtyWork() || HasInFlight(); }

    // 强制同步 resolve：先按序排干在途异步槽，再提交剩余脏区并等待 EVENT 完成后写回 hostVram_。
    // markHostNewer=true 时将回写页并入 vram.HostNewer()（供 FBP 切换 / UAV 回退紧接 PushGpu）。
    bool ResolveSync(const char *trigger, GSDx11Vram &vram, bool markHostNewer) noexcept;

    // 仅 Present 非比对路径使用的非阻塞异步 resolve：收割已就绪旧槽并提交当前脏区。
    bool ResolveAsync(const char *trigger, GSDx11Vram &vram) noexcept;

    const GSDx11HwRtResolveStats &Stats() const noexcept { return stats_; }

private:
    struct ResolveSlot
    {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> colorStaging;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> depthStaging;
        Microsoft::WRL::ComPtr<ID3D11Query> eventQuery;
        GSDx11HwRtTargetKey key{};
        GSDx11HwRtRect rect{};
        GSDx11PageSet pages{};
        bool hasColor = false;
        bool hasDepth = false;
        bool inFlight = false;
        uint64_t seq = 0ull;
        uint32_t texWidth = 0u;
        uint32_t texHeight = 0u;
    };

    enum class HarvestStatus : uint8_t
    {
        Ready = 0u,
        Pending = 1u,
        Error = 2u,
    };

    bool ensureSlotStaging(ResolveSlot &slot, uint32_t width, uint32_t height, bool needDepth) noexcept;
    bool submitToSlot(uint32_t slotIdx, bool flushCtx) noexcept;
    HarvestStatus harvestSlot(uint32_t slotIdx, bool wait, GSDx11Vram &vram,
                              bool markHostNewer, uint32_t &outPages) noexcept;
    bool harvestInOrder(bool wait, GSDx11Vram &vram, bool markHostNewer,
                        bool &outCopiedAny, uint32_t &outTotalPages) noexcept;
    void swizzleColorRectToHost(const uint8_t *mappedData, uint32_t rowPitch,
                                const GSDx11HwRtTargetKey &key, const GSDx11HwRtRect &rect) noexcept;
    void swizzleDepthRectToHost(const uint8_t *mappedData, uint32_t rowPitch,
                                const GSDx11HwRtTargetKey &key, const GSDx11HwRtRect &rect) noexcept;
    void traceLog(const char *trigger, const char *mode, const char *outcome,
                  uint32_t pageCount, bool hasDepth, uint64_t elapsedUs) const noexcept;
    void handleDeviceLost(const char *stage, HRESULT hr) noexcept;

    uint8_t *hostVram_ = nullptr;
    uint32_t vramSize_ = 0u;
    GSDx11Device *device_ = nullptr;
    bool traceEnabled_ = false;

    bool targetActive_ = false;
    GSDx11HwRtTargetKey activeKey_{};
    ID3D11Texture2D *activeColorTex_ = nullptr; // 非拥有引用，由 HW_RT 纹理池管理生命周期
    ID3D11Texture2D *activeDepthTex_ = nullptr;

    bool colorDirty_ = false;
    bool depthDirty_ = false;
    GSDx11HwRtRect dirtyRect_{};
    GSDx11PageSet dirtyPages_{};

    std::array<ResolveSlot, kSlotCount> slots_{};
    uint32_t writeSlot_ = 0u;
    uint64_t nextSeq_ = 1ull;
    GSDx11HwRtResolveStats stats_{};
};