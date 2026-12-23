// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_depth_target.h
// Q5-②：I_Z32 / Z24 DX 深度能力探测、DSV+SRV 复用、LRU 深度槽与统一深度门控。
// 不引入 GSDx11PageSet / gs_dx11_pages.h；资源/格式失败仅粘性关闭本模块回退 CPU，不触发整卡 OnDeviceLost。
// 精度口径：
//   - Z24 ↔ D24_UNORM_S8_UINT（R24G8_TYPELESS）：24 位整数 1:1 精确映射；
//   - Z32 在 D32_FLOAT 超 24 位尾数有损：M1 UAV 路径用精确 32 位整数 Z，DSV 路径默认仅承接 Z24；
//   - 反深度归一化未完成前，仅放行 ZTST==1(ALWAYS)，禁止套用 GEQUAL/GREATER。
#pragma once

#include "runtime/gs/dx11/gs_dx11_eval.h"
#include "runtime/gs/gs_types.h"

#include <array>
#include <cstdint>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <wrl/client.h>

class GSDx11Device;

struct GSDx11DepthCaps
{
    bool supportsD24S8 = false; // R24G8_TYPELESS + D24_UNORM_S8_UINT(DSV) + R24_UNORM_X8_TYPELESS(SRV)
    bool supportsD32F = false;  // R32_TYPELESS + D32_FLOAT(DSV) + R32_FLOAT(SRV)
};

struct GSDx11DepthGateInput
{
    GSDx11PathMode mode = GSDx11PathMode::UavM1;
    bool enableZ32Depth = false;
    bool depthTargetReady = false;
    bool supportsD24S8 = false;
    uint8_t zpsm = GS_PSM_Z32;
    bool zte = true;    // TEST.zte（bit16，PS2 深度测试总使能）
    uint8_t ztst = 1u;  // TEST.ztst（0=NEVER, 1=ALWAYS, 2=GEQUAL, 3=GREATER）
    bool zmask = true;  // ZBUF.zmsk（仓库极性：true=禁写深度，false=允许写深度）
    bool date = false;  // TEST.date（目标 Alpha 测试）
    bool datm = false;  // TEST.datm（目标 Alpha 比较位）
};

struct GSDx11DepthTargetStats
{
    uint64_t hits = 0ull;
    uint64_t misses = 0ull;
    uint64_t allocs = 0ull;
    uint64_t evictions = 0ull;
    uint64_t resolves = 0ull;
};

struct GSDx11DepthViews
{
    ID3D11DepthStencilView *dsv = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    uint16_t width = 0u;
    uint16_t height = 0u;
};

class GSDx11DepthTarget
{
public:
    static constexpr uint32_t kCapacity = 8u;
    static constexpr uint16_t kMaxDim = 2048u;

    GSDx11DepthTarget() noexcept = default;
    ~GSDx11DepthTarget() { Shutdown(); }

    GSDx11DepthTarget(const GSDx11DepthTarget &) = delete;
    GSDx11DepthTarget &operator=(const GSDx11DepthTarget &) = delete;

    // 探测 R24G8_TYPELESS 与 R32_TYPELESS 格式支持；失败仅粘性关闭本模块。
    bool Initialize(GSDx11Device &device, uint8_t *hostVram, uint32_t vramSize) noexcept;
    void Shutdown() noexcept;
    void Reset() noexcept;
    void InvalidateVramCache() noexcept;

    bool Ready() const noexcept { return ready_ && !stickyFallback_; }
    bool StickyFallback() const noexcept { return stickyFallback_; }
    const GSDx11DepthCaps &Caps() const noexcept { return caps_; }
    const char *LastError() const noexcept { return lastError_; }
    const GSDx11DepthTargetStats &Stats() const noexcept { return stats_; }

    // 统一深度门控：对齐 zte/ztst/zmask/date/datm 与 enableZ32Depth 开关。
    static GSDx11EvalResult EvaluateDepthGate(const GSDx11DepthGateInput &in) noexcept;

    // Z24 ↔ D24 精确 1:1 映射辅助（24-bit 无符号整数 [0, 0xFFFFFF]）。
    static float EncodeZ24ToD24Unorm(uint32_t z24) noexcept
    {
        return static_cast<float>(z24 & 0x00FFFFFFu) / 16777215.0f;
    }
    static uint32_t DecodeD24UnormToZ24(float d) noexcept
    {
        if (d <= 0.0f) return 0u;
        if (d >= 1.0f) return 0x00FFFFFFu;
        return static_cast<uint32_t>(d * 16777215.0f + 0.5f) & 0x00FFFFFFu;
    }

    // 自检断言：校验 Z24↔D24 1:1 映射、Z32 float 有损事实、ZMSK 极性、GEQUAL/GREATER 禁用与默认关行为。
    static bool RunSelfCheck(char *errBuf = nullptr, size_t errBufSize = 0u) noexcept;

    // 获取或创建 DSV 路径深度槽（默认仅承接 Z24，保证与 D24_UNORM 1:1 精确映射）。
    bool AcquireDsvSlot(uint32_t zbpPages, uint8_t zbw, uint8_t zpsm,
                        uint16_t width, uint16_t height, uint32_t vramWriteEpoch,
                        GSDx11DepthViews &outViews) noexcept;

    // 将脏 DSV 槽同步回读并按 PS2 Z24 swizzle 写回 hostVram_（保留每个 32-bit 字的高 8 位）。
    bool ResolveDirtySlotsToHostVram() noexcept;

private:
    struct DepthKey
    {
        uint32_t zbpPages = 0u;
        uint8_t zbw = 0u;
        uint8_t zpsm = 0u;
        uint16_t width = 0u;
        uint16_t height = 0u;

        bool operator==(const DepthKey &o) const noexcept
        {
            return zbpPages == o.zbpPages && zbw == o.zbw && zpsm == o.zpsm &&
                   width == o.width && height == o.height;
        }
    };

    struct DepthSlot
    {
        bool valid = false;
        bool dirtyOnGpu = false;
        DepthKey key{};
        uint32_t vramEpoch = 0u;
        uint64_t lastUseSeq = 0ull;
        uint16_t allocW = 0u;
        uint16_t allocH = 0u;
        DXGI_FORMAT typelessFmt = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    };

    void MarkStickyFallback(const char *reason) noexcept;
    bool RecreateD24Slot(DepthSlot &slot, uint16_t width, uint16_t height) noexcept;
    bool ResolveSingleSlot(DepthSlot &slot) noexcept;

    GSDx11Device *device_ = nullptr;
    uint8_t *hostVram_ = nullptr;
    uint32_t vramSize_ = 0u;

    bool ready_ = false;
    bool stickyFallback_ = false;
    GSDx11DepthCaps caps_{};
    char lastError_[160]{};

    std::array<DepthSlot, kCapacity> slots_{};
    uint64_t useSeq_ = 0ull;
    GSDx11DepthTargetStats stats_{};
};