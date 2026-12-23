// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_ring.h
// R6-D13 加固：16–64MiB 容量 clamp 工具、StructuredBuffer 对齐校验、设备丢失粘性上报与诊断统计
#pragma once

#include "gs_dx11_device.h"
#include "runtime/gs/dx11/gs_dx11_config.h"

#include <cstdint>
#include <d3d11_1.h>
#include <wrl/client.h>

// 切片生命周期仅到 UnmapSlice() / 下一次 Alloc() / EndFrame() 前有效；
// 未接入分段 ID3D11Query(EVENT) 围栏前严禁跨帧持有切片。
struct GSDx11RingSlice
{
    ID3D11Buffer *buffer = nullptr;
    uint32_t offset = 0u;
    uint32_t size = 0u;
    void *mapped = nullptr;
};

struct GSDx11RingStats
{
    uint64_t wrapCount = 0ull;
    uint64_t discardCount = 0ull;
    uint64_t noOverwriteCount = 0ull;
    uint64_t discardFallbackCount = 0ull; // NO_OVERWRITE 失败退回 DISCARD 次数
    uint64_t mapFailCount = 0ull;
};

class GSDx11RingBuffer
{
public:
    // R6-D13：实验大环形缓冲默认 32MiB，合法范围 clamp [16MiB, 64MiB]，图元步长 320B (80×uint32)
    static constexpr uint32_t kDefaultBigRingBytes = 32u * 1024u * 1024u;
    static constexpr uint32_t kMinBigRingBytes = 16u * 1024u * 1024u;
    static constexpr uint32_t kMaxBigRingBytes = 64u * 1024u * 1024u;
    static constexpr uint32_t kPrimBytes = 320u;

    static uint32_t ClampBigRingBytes(uint32_t requestedBytes) noexcept;

    GSDx11RingBuffer(GSDx11Device &device,
                     const GSDx11Config &config,
                     D3D11_BIND_FLAG bind,
                     uint32_t elementStride,
                     uint32_t capacityElements,
                     const char *debugName = nullptr) noexcept;
    ~GSDx11RingBuffer();

    GSDx11RingBuffer(const GSDx11RingBuffer &) = delete;
    GSDx11RingBuffer &operator=(const GSDx11RingBuffer &) = delete;
    GSDx11RingBuffer(GSDx11RingBuffer &&) = delete;
    GSDx11RingBuffer &operator=(GSDx11RingBuffer &&) = delete;

    bool EnsureCreated() noexcept;
    void EndFrame() noexcept;
    void Shutdown() noexcept;

    bool Alloc(uint32_t elements, GSDx11RingSlice &out) noexcept;
    void UnmapSlice(const GSDx11RingSlice &slice) noexcept;

    uint32_t UsedBytes() const noexcept { return usedBytes_; }
    uint32_t CapacityBytes() const noexcept { return capacityBytes_; }
    uint32_t ElementStride() const noexcept { return elementStride_; }
    uint32_t Alignment() const noexcept { return alignment_; }
    bool RingReuseEnabled() const noexcept;
    ID3D11Buffer *Buffer() const noexcept { return buffer_.Get(); }
    ID3D11ShaderResourceView *Srv() const noexcept { return srv_.Get(); }
    const GSDx11RingStats &Stats() const noexcept { return stats_; }
    const char *LastError() const noexcept { return lastError_; }

private:
    static uint32_t AlignUpSafe(uint32_t value, uint32_t alignment) noexcept;
    static bool IsDeviceRemovedHr(HRESULT hr) noexcept;
    void recordError(const char *stage, HRESULT hr) noexcept;

    GSDx11Device &device_;
    GSDx11Config config_{};
    D3D11_BIND_FLAG bind_ = D3D11_BIND_VERTEX_BUFFER;
    uint32_t elementStride_ = 16u;
    uint32_t capacityElements_ = 0u;
    uint32_t alignment_ = 16u;
    uint32_t capacityBytes_ = 0u;
    uint32_t usedBytes_ = 0u;
    bool mapped_ = false;
    const char *debugName_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Buffer> buffer_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv_;
    GSDx11RingStats stats_{};
    char lastError_[128]{};
};