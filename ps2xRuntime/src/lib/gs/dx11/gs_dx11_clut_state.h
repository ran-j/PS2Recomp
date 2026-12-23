// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_clut_state.h
// Q2：DX11 M1 UAV 路径 CLUT 与索引纹理资源管理。
// 1) 512 x clutSlots R32_UINT 环形 CLUT 纹理（t0）+ 512 项持久化 shadow CLUT；
// 2) R8_UINT 索引纹理缓存（t2），由 hostVram 经 GSMem 解码上传，避免在 HLSL 重复 swizzle。
// 资源创建失败仅粘性关闭 CLUT 路径，不触发整卡 OnDeviceLost。
#pragma once

#include "runtime/gs/gs_types.h"

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <vector>
#include <wrl/client.h>

class GSDx11Device;

class GSDx11ClutState
{
public:
    static constexpr uint32_t kEntriesPerSlot = 512u;
    static constexpr uint32_t kIdxCacheCapacity = 16u;

    GSDx11ClutState() noexcept = default;
    ~GSDx11ClutState() { Shutdown(); }

    GSDx11ClutState(const GSDx11ClutState &) = delete;
    GSDx11ClutState &operator=(const GSDx11ClutState &) = delete;

    // 探测 R32_UINT / R8_UINT 格式能力并创建 512 x clutSlots 环形 CLUT 纹理。
    // 失败时置 ready_=false（粘性回退 CPU，不触发整卡设备丢失）。
    bool Initialize(GSDx11Device &device, const uint8_t *hostVram, uint32_t vramSize, uint32_t clutSlots) noexcept;
    void Shutdown() noexcept;
    void Reset() noexcept;

    bool Ready() const noexcept { return ready_ && !stickyFallback_; }
    const char *LastError() const noexcept { return lastError_; }

    // VRAM 内容被 Host->Local / WriteVram / ClearFramebuffer / TextureFlush 改动时调用。
    // 仅使索引纹理缓存与 CSM2 备忘录失效；保留 CSM1 shadow CLUT（硬件 CLUT 缓存独立于 VRAM）。
    void InvalidateVramCache() noexcept;

    // 响应 LoadClut：按 CLD(0..5)/CSM(0=CSM1,1=CSM2)/CPSM/CSA/CBW/COU/COV
    // 从 hostVram 解码并上传至下一环形槽，返回当前有效槽号与代次。
    bool LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut, uint32_t vramWriteEpoch,
                  uint32_t &outSlot, uint32_t &outEpoch) noexcept;

    // CSM2 下游戏可能仅改 TEXCLUT 而不重发 TEX0；在 Submit 前校验并在必要时按需上传 CSM2 槽。
    bool EnsureCsm2ForDraw(const GSTex0Reg &tex0, const GSTexClutReg &texclut, uint32_t vramWriteEpoch,
                           uint32_t &outSlot, uint32_t &outEpoch) noexcept;

    // 获取或构建 (tbp0, tbw, psm, w, h, vramWriteEpoch) 对应的 R8_UINT 索引纹理 SRV（绑定到 t2）。
    ID3D11ShaderResourceView *EnsureIndexedTexSrv(const GSTex0Reg &tex0, uint16_t width, uint16_t height,
                                                  uint32_t vramWriteEpoch) noexcept;

    ID3D11ShaderResourceView *ClutSrv() const noexcept { return clutSrv_.Get(); }
    uint32_t CurrentSlot() const noexcept { return currentSlot_; }
    uint32_t CurrentEpoch() const noexcept { return clutEpoch_; }

    // R7-3：CSM1 最近一次上传的槽号/失效序号（CSM2 走独立游标，互不污染）。
    uint32_t Csm1Slot() const noexcept { return csm1Slot_; }
    uint32_t Csm1Epoch() const noexcept { return csm1Epoch_; }

private:
    struct IdxTexKey
    {
        uint32_t tbp0 = 0;
        uint8_t tbw = 0;
        uint8_t psm = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        uint32_t vramEpoch = 0;

        bool operator==(const IdxTexKey &o) const noexcept
        {
            return tbp0 == o.tbp0 && tbw == o.tbw && psm == o.psm &&
                   width == o.width && height == o.height && vramEpoch == o.vramEpoch;
        }
    };

    struct IdxTexEntry
    {
        bool valid = false;
        IdxTexKey key{};
        uint64_t lastUseSeq = 0;
        uint16_t allocW = 0;
        uint16_t allocH = 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    };

    void MarkStickyFallback(const char *reason) noexcept;
    uint32_t ReadClutEntryPacked(uint32_t cpsm, uint32_t cbp, uint32_t bw, uint32_t x, uint32_t y) const noexcept;
    uint8_t ReadIndexedTexel(uint8_t psm, uint32_t tbp0, uint32_t tbw, uint32_t x, uint32_t y) const noexcept;
    bool UploadClutRow(uint32_t slot, const uint32_t *entries512) noexcept;

    GSDx11Device *device_ = nullptr;
    const uint8_t *hostVram_ = nullptr;
    uint32_t vramSize_ = 0;
    uint32_t clutSlots_ = 64u;

    bool ready_ = false;
    bool stickyFallback_ = false;
    bool hasUploadedAny_ = false;
    char lastError_[160]{};

    Microsoft::WRL::ComPtr<ID3D11Texture2D> clutTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> clutSrv_;

    // 模拟 GS 硬件 1 KiB CLUT 缓存（统一展开为 512 x R32_UINT：RGB8 + 原始 A8/A1）
    std::array<uint32_t, kEntriesPerSlot> shadowClut_{};
    uint32_t currentSlot_ = 0;
    uint32_t clutEpoch_ = 1u;

    // R7-3：CSM1 / CSM2 各自独立的上传游标与代次，避免 CSM2 绘制后切回 CSM1 错采临时槽。
    uint32_t csm1Slot_ = 0;
    uint32_t csm1Epoch_ = 0;
    uint32_t csm2Slot_ = 0;
    uint32_t csm2Epoch_ = 0;

    // CLD=2/3/4/5 依赖的硬件 CBP0 / CBP1 寄存器镜像
    uint32_t cbp0_ = 0;
    uint32_t cbp1_ = 0;
    bool cbp0Valid_ = false;
    bool cbp1Valid_ = false;

    // CSM2 最近一次上传备忘录，避免同帧同参数重复上传
    bool csm2MemoValid_ = false;
    uint32_t csm2MemoEpoch_ = 0;
    uint32_t csm2MemoCbp_ = 0;
    uint8_t csm2MemoCpsm_ = 0;
    uint8_t csm2MemoPsm_ = 0;
    uint8_t csm2MemoCbw_ = 0;
    uint8_t csm2MemoCou_ = 0;
    uint16_t csm2MemoCov_ = 0;
    uint32_t csm2MemoSlot_ = 0;

    std::array<IdxTexEntry, kIdxCacheCapacity> idxCache_{};
    std::vector<uint8_t> scratchIdx_;
    uint64_t useSeq_ = 0;
};
