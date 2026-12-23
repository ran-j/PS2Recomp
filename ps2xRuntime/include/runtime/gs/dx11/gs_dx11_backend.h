// File: ps2xRuntime/include/runtime/gs/dx11/gs_dx11_backend.h
// 来源：reply_17（r_faec27f7eac6785c/rc_4938017e8c48cb9d，4 Neon）
// 接口签名已按真实 gs_backend.h 核对（Present->PresentationFrame / ClearFramebuffer->bool /
// Consume->uint32_t / ReadVram 5 参 / WriteVram 6 参）。
#pragma once

#include "runtime/gs/dx11/gs_dx11_config.h"
#include "runtime/gs/dx11/gs_dx11_eval.h"
#include "runtime/gs/dx11/gs_dx11_pages.h"
#include "runtime/gs/gs_backend.h"

namespace ps2x::gs::dx11 { class GSDx11PresentHelper; struct PresentHelperStats; }

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

struct GSRegisters;
class GSCpuBackend;
class GSDx11Device;
class GSDx11Vram;
class GSDx11Shaders;
class GSDx11RingBuffer;
class GSDx11ClutState;
class GSDx11BatcherV2;
class GSDx11HwRtResolver;
class GSDx11NonIndexedTexCache;
class GSDx11DepthTarget;

namespace ps2x::feedback { class RecompFeedbackEngine; }

class GSDx11Backend final : public GSRasterBackend
{
public:
    explicit GSDx11Backend(const GSDx11Config &config = LoadGSDx11ConfigFromEnv()) noexcept;
    ~GSDx11Backend() override;

    GSDx11Backend(const GSDx11Backend &) = delete;
    GSDx11Backend &operator=(const GSDx11Backend &) = delete;
    GSDx11Backend(GSDx11Backend &&) = delete;
    GSDx11Backend &operator=(GSDx11Backend &&) = delete;

    // 非虚辅助扩展（不改动 GSRasterBackend 16 个纯虚 + 虚析构签名）
    void SetDisplayRegisters(const GSRegisters *regs) noexcept;
    void SetCpuRasterThreads(uint32_t participants) noexcept;

    // 反馈引擎接线（总闸关闭时 feedback_=nullptr，Present 热路径单次判空跳过）
    using EeSliceSyncFn = std::function<void(uint32_t)>;
    void SetFeedbackEngine(ps2x::feedback::RecompFeedbackEngine *engine,
                           EeSliceSyncFn eeSliceSync = nullptr) noexcept;
    bool IsDxReady() const noexcept { return dxReady_ && !deviceLost_; }
    bool IsDeviceLost() const noexcept { return deviceLost_; }
    const char *LastError() const noexcept { return lastError_; }

    // D9：present helper 诊断只读快照（默认 0 关闭，统计全 0）
    const ps2x::gs::dx11::PresentHelperStats &PresentHelperStats() const noexcept;

    // 16 个纯虚方法（与 gs_backend.h 逐字一致）
    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;
    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;
    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;
    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;
    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // R2-6：可观测性计数（只读快照，供面板/周期日志使用；默认不打印）
    uint64_t AcceptedCount() const noexcept { return acceptedCount_; }
    uint64_t FallbackCount() const noexcept { return fallbackCount_; }
    uint64_t ClutSkipCount() const noexcept { return clutSkipCount_; }
    uint64_t RejectCount(uint32_t reason) const noexcept
    {
        return reason < rejectCounts_.size() ? rejectCounts_[reason] : 0ull;
    }

private:
    struct PendingBatch
    {
        GSPrimitiveBatch batch{};
        GSDx11BlendMapping blend{};
        GSDx11Bbox bbox{};
        uint32_t clutSlot = 0u;  // 锁定提交时刻的 CLUT 槽号，禁止跨 CLUT 合批
        uint32_t clutEpoch = 0u; // 锁定提交时刻的 CLUT 失效序号
    };

    bool TryInitializeDevice(uint8_t *vram, uint32_t vramSize) noexcept;
    void FlushPending() noexcept;
    void PrepareEvalContext(GSDx11EvalContext &ctx, const GSPrimitiveBatch &batch) const noexcept;
    bool BindAndDrawBatch(const PendingBatch &item) noexcept;
    // R2-3：把同一状态签名的连续图元合批进一次 Draw(4*count)。失败返回 false，
    // 调用方回退逐图元 Draw。
    bool BindAndDrawGroup(const std::vector<PendingBatch> &items, size_t start, size_t count) noexcept;
    void OnDeviceLost(const char *reason) noexcept;
    void MaybeLogStats() noexcept;
    // Q6：V2 batcher 子系统（默认关；IsBatcherV2Active 仅在 batcherV2_ 就绪且设备可用时为真）
    bool IsBatcherV2Active() const noexcept { return batcherV2_ && batcherV2Ready_ && dxReady_ && !deviceLost_; }
    bool FlushBatcherV2Locked() noexcept;
    void SampleTelemetryAndSyncHotSwitchLocked() noexcept;

    GSDx11Config config_{};
    const GSRegisters *displayRegs_ = nullptr;
    std::unique_ptr<GSCpuBackend> cpu_;
    std::unique_ptr<GSDx11Device> device_;
    std::unique_ptr<GSDx11Vram> vram_;
    std::unique_ptr<GSDx11Shaders> shaders_;
    std::unique_ptr<GSDx11RingBuffer> vertexRing_;
    std::unique_ptr<GSDx11RingBuffer> constRing_;
    std::unique_ptr<GSDx11ClutState> clutState_;
    std::unique_ptr<GSDx11NonIndexedTexCache> nonIndexedTex_;
    std::unique_ptr<GSDx11DepthTarget> depthTarget_;
    std::unique_ptr<GSDx11BatcherV2> batcherV2_;
    bool batcherV2Ready_ = false;
    // R6-D14：HW_RT (RTV/DSV) → staging → hostVram 围栏 resolve 管理器；默认随 enableHwRt(关) 不装配
    std::unique_ptr<GSDx11HwRtResolver> hwRtResolve_;

    std::vector<PendingBatch> pending_;
    GSDx11PageSet batchColorPages_{};
    GSDx11PageSet batchZPages_{};
    mutable std::recursive_mutex mtx_;

    bool dxReady_ = false;
    bool deviceLost_ = false;
    bool clutMemoValid_ = false;
    GSTex0Reg lastClutTex0_{};
    GSTexClutReg lastClutReg_{};
    uint64_t vramWriteEpoch_ = 0ull;
    std::unique_ptr<ps2x::gs::dx11::GSDx11PresentHelper> presentHelper_;
    uint64_t clutMemoEpoch_ = 0ull;
    uint32_t clutSlotCursor_ = 0u;
    uint32_t clutEpoch_ = 1u;

    uint64_t acceptedCount_ = 0ull;
    uint64_t fallbackCount_ = 0ull;
    uint64_t clutSkipCount_ = 0ull;
    ps2x::feedback::RecompFeedbackEngine *feedback_ = nullptr; // 关闭时 nullptr，零 QPC
    EeSliceSyncFn eeSliceSyncFn_;
    uint64_t feedbackFrameIndex_ = 0ull;
    uint64_t prevSampleTimestampUs_ = 0ull;
    uint64_t prevAcceptedCount_ = 0ull;
    uint64_t prevFallbackCount_ = 0ull;
    uint64_t frameDrawCalls_ = 0ull;
    uint64_t frameUploadBytes_ = 0ull;
    std::array<uint64_t, 32> rejectCounts_{};
    // R2-5：自上次回拷以来是否有 GPU 写入；无脏页时 Present 跳过 PullGpu。
    mutable bool gpuWroteSinceSync_ = false;
    char lastError_[256]{};
};

std::unique_ptr<GSRasterBackend> CreateGSDx11Backend(const GSDx11Config &config);
std::unique_ptr<GSRasterBackend> CreateGSRasterBackendFromEnv(const GSRegisters *displayRegs = nullptr);
