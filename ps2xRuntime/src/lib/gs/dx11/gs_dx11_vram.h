// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_vram.h
// 来源：reply_11（r_b4f595dbb8de7f0e/rc_8b3b44d29b7e8ff6，4 Neon）
// Q1 补丁：双 staging + 双 D3D11_QUERY_EVENT 异步回读与强制同步收割
#pragma once

#include "gs_dx11_device.h"
#include "runtime/gs/dx11/gs_dx11_pages.h"
#include "runtime/gs/gs_types.h"

#include <array>
#include <cstdint>
#include <d3d11_1.h>
#include <vector>
#include <wrl/client.h>

struct GSDx11VramStats
{
    uint64_t pushCalls = 0ull;
    uint64_t pullCalls = 0ull;
    uint64_t pushPages = 0ull;
    uint64_t pullPages = 0ull;
    // Q1：异步回读诊断计数（供 smoke 自检与性能观测）
    uint64_t asyncSubmitCalls = 0ull;
    uint64_t asyncHarvestCalls = 0ull;
    uint64_t asyncPendingSkips = 0ull;
    uint64_t asyncBusySkips = 0ull;
    // R6-D5：纹理镜像同步诊断计数（首帧全量、增量命中、空跳过、段数）
    uint64_t mirrorFullCopies = 0ull;
    uint64_t mirrorIncrCopies = 0ull;
    uint64_t mirrorSkipped = 0ull;
    uint64_t mirrorCopiedPages = 0ull;
    uint64_t mirrorCopyRegions = 0ull;
};

class GSDx11Vram
{
public:
    static constexpr uint32_t kStagingSlotCount = 2u;
    // R6-D5：单次增量同步允许的最大连续段数；超过时回退整块 CopyResource
    static constexpr uint32_t kMaxMirrorIncrementalRuns = 32u;

    GSDx11Vram() = default;
    ~GSDx11Vram();

    GSDx11Vram(const GSDx11Vram &) = delete;
    GSDx11Vram &operator=(const GSDx11Vram &) = delete;

    bool Initialize(uint8_t *hostVram, uint32_t vramSize, GSDx11Device &device) noexcept;
    void Reset() noexcept;
    void Shutdown() noexcept;

    // R6-D3：注入 CT16/C16S 与 Z32/Z24 swizzle 地址开关（默认 false，旧线性占位零改动）
    void SetSwizzleFlags(bool enableSwizzleC16, bool enableSwizzleZ32) noexcept;
    // R6-D5：注入增量纹理镜像开关（默认 false，关时沿用整块 CopyResource）
    void SetIncrementalMirror(bool enable) noexcept;
    bool IncrementalMirrorEnabled() const noexcept { return incrementalMirror_; }
    // R6-D5：强制失效纹理镜像（Reset / 设备丢失恢复 / 跨路径全量交接使用）
    void InvalidateTextureMirror() noexcept;
    // R6-D5：统一记录 GPU 写入脏页，同时并入回读页集（gpuColor_/gpuZ_）与镜像脏页集（mirrorDirty_）
    void NoteGpuWrites(const GSDx11PageSet &colorPages, const GSDx11PageSet &zPages) noexcept;

    GSDx11PageSet &HostNewer() noexcept { return hostNewer_; }
    const GSDx11PageSet &HostNewer() const noexcept { return hostNewer_; }
    GSDx11PageSet &GpuColorPages() noexcept { return gpuColor_; }
    const GSDx11PageSet &GpuColorPages() const noexcept { return gpuColor_; }
    GSDx11PageSet &GpuZPages() noexcept { return gpuZ_; }
    const GSDx11PageSet &GpuZPages() const noexcept { return gpuZ_; }
    const GSDx11PageSet &MirrorDirtyPages() const noexcept { return mirrorDirty_; }
    bool MirrorNeedsFullSync() const noexcept { return mirrorNeedsFullSync_; }

    void PushGpu() noexcept;
    // 强制同步回拷：先同步收割全部 in-flight 异步槽，再同步回拷剩余脏页。
    void PullGpu() noexcept { pullGpuInternal(nullptr); }
    // P1-5：只回拷 dirty ∩ mask 的页集（同步）；mask 为空指针表示整块脏页。
    void PullGpuMasked(const GSDx11PageSet &mask) noexcept { pullGpuInternal(&mask); }
    // Q1：非阻塞异步回拷（仅 Present 显示路径使用）；返回本次是否有已就绪槽落盘到 hostVram_。
    bool PullGpuAsync() noexcept { return pullGpuAsyncInternal(nullptr); }
    bool PullGpuMaskedAsync(const GSDx11PageSet &mask) noexcept { return pullGpuAsyncInternal(&mask); }
    // Q1：显式查询是否仍有未收割的异步回拷槽（锁内调用）。
    bool HasInFlightPull() const noexcept;
    // R7-7：返回所有在途异步槽页集并集（索引纹理采样前判重叠用）。
    GSDx11PageSet InFlightPages() const noexcept;
    // R6-D14：从在途 UAV 异步回读槽剔除已被 HW_RT resolve 写回 hostVram_ 的页，防止旧槽倒灌覆盖
    void DiscardInFlightPages(const GSDx11PageSet &pages) const noexcept;

    // P1-1 + R6-D5：flush 前同步只读纹理镜像供 PS 采样（t1）；forceFull=true 强制整块 CopyResource。
    void CopyTextureMirror(bool forceFull = false) noexcept;
    ID3D11ShaderResourceView *TexSrv() const noexcept { return texSrv_.Get(); }

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const noexcept;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) noexcept;
    void SnapshotVram(std::vector<uint8_t> &out) const;

    ID3D11Buffer *GpuBuffer() const noexcept { return gpuBuf_.Get(); }
    ID3D11ShaderResourceView *Srv() const noexcept { return srv_.Get(); }
    ID3D11UnorderedAccessView *Uav() const noexcept { return uav_.Get(); }
    void UnbindUav() const noexcept;
    void MarkUavBound(bool bound) noexcept { uavBound_ = bound; }

    bool Ready() const noexcept
    {
        if (hostVram_ == nullptr || vramSize_ == 0u || device_ == nullptr ||
            !device_->Ready() || !gpuBuf_ || !srv_ || !uav_)
        {
            return false;
        }
        for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
        {
            if (!slots_[i].staging || !slots_[i].eventQuery) return false;
        }
        return true;
    }
    const GSDx11VramStats &Stats() const noexcept { return stats_; }

private:
    struct StagingSlot
    {
        Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
        Microsoft::WRL::ComPtr<ID3D11Query> eventQuery;
        GSDx11PageSet pages{};
        bool inFlight = false;
        uint64_t seq = 0ull;
    };

    enum class HarvestResult : uint8_t
    {
        Ready = 0u,
        Pending = 1u,
        Error = 2u,
    };

    struct MirrorByteRange
    {
        uint32_t startByte = 0u;
        uint32_t endByte = 0u;
    };

    // R6-D5：将 mirrorDirty_ 连续物理页合并为字节段；段数超限或边界非法返回 false 触发全量回退。
    bool buildMirrorCopyRuns(uint32_t maxPages,
                             std::array<MirrorByteRange, kMaxMirrorIncrementalRuns> &outRuns,
                             uint32_t &outRunCount,
                             uint32_t &outCopiedPages) const noexcept;
    // R6-D5：逐段 CopySubresourceRegion 增量更新 texBuf_ 并清 mirrorDirty_。
    void updateMirrorIncremental(ID3D11DeviceContext *ctx,
                                 const std::array<MirrorByteRange, kMaxMirrorIncrementalRuns> &runs,
                                 uint32_t runCount,
                                 uint32_t copiedPages) noexcept;

    void pullGpuInternal(const GSDx11PageSet *mask) const noexcept;
    bool pullGpuAsyncInternal(const GSDx11PageSet *mask) const noexcept;
    bool submitCopyToSlot(uint32_t slotIdx, const GSDx11PageSet &dirty, bool flushCtx) const noexcept;
    HarvestResult harvestSlot(uint32_t slotIdx, bool wait, bool &outCopied) const noexcept;
    bool harvestInOrder(bool wait, bool &outCopiedAny) const noexcept;
    void releaseStagingSlots() const noexcept;
    void handleDeviceLost(const char *stage, HRESULT hr) const noexcept;

    bool ComputePixelOffset(uint32_t psm, uint32_t base, uint32_t bw,
                            uint32_t x, uint32_t y, uint32_t vramSize,
                            uint32_t &outOffset, uint32_t &outBpp) const noexcept;

    // R6-D3：swizzle 地址开关（默认 false；关时 ComputePixelOffset 沿用旧线性占位口径）
    bool enableSwizzleC16_ = false;
    bool enableSwizzleZ32_ = false;
    // R6-D5：增量纹理镜像开关（默认 false，关时走整块 CopyResource）
    bool incrementalMirror_ = false;

    uint8_t *hostVram_ = nullptr;
    uint32_t vramSize_ = 0u;
    uint32_t alignedSize_ = 0u;
    GSDx11Device *device_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Buffer> gpuBuf_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav_;
    // P1-1：只读纹理镜像（SRV 绑定，不做 UAV），CopyResource 自 gpuBuf_。
    Microsoft::WRL::ComPtr<ID3D11Buffer> texBuf_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> texSrv_;

    // Q1：双 staging + 双 D3D11_QUERY_EVENT 轮换槽（const 读路径需收割故标 mutable）。
    mutable std::array<StagingSlot, kStagingSlotCount> slots_{};
    mutable uint32_t writeSlot_ = 0u;
    mutable uint64_t nextSeq_ = 1ull;

    mutable GSDx11PageSet hostNewer_{};
    mutable GSDx11PageSet gpuColor_{};
    mutable GSDx11PageSet gpuZ_{};
    // R6-D5：独立镜像脏页集与首帧/失效全量标记（mutable 以便 const handleDeviceLost 立即失效）
    mutable GSDx11PageSet mirrorDirty_{};
    mutable bool mirrorNeedsFullSync_ = true;
    mutable bool uavBound_ = false;
    mutable GSDx11VramStats stats_{};
};
