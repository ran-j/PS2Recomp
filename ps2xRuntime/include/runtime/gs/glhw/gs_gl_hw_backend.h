#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/glhw/gs_gl_config.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

class GSCpuBackend;
class GSGlDevice;
struct GSGlVram;
struct GSRegisters;
class GSGlRingBuffer;
class GSGlShaders;
struct GSGlBatchQueue;
struct GSGlClutCache;

enum class GSGlRejectReason : uint8_t
{
    None = 0,
    BackendFallbackOnly,
    InvalidVertexCount,
    UnsupportedPrimType,
    UnsupportedFramePsm,
    UnsupportedFrameMask,
    UnsupportedDepthConfig,
    UnsupportedAlphaTest,
    UnsupportedDestAlphaTest,
    UnsupportedAlphaBlend,
    UnsupportedTexturePsm,
    UnsupportedTextureClampOrFilter,
    UnsupportedFogOrDitherOrScanmsk,
    CulledByScissor,
    Count
};

struct GSGlDiagnosticsSnapshot
{
    uint64_t gpuAcceptedPrims = 0u;
    uint64_t cpuFallbackPrims = 0u;
    uint64_t batchesSubmitted = 0u;
    uint64_t totalVerticesSubmitted = 0u;
    uint64_t pboReadbackCount = 0u;
    uint64_t pboSyncWaitCount = 0u;
    uint64_t vramUploadBytes = 0u;
    uint64_t vramReadbackBytes = 0u;
    std::array<uint64_t, static_cast<size_t>(GSGlRejectReason::Count)> rejectCounts{};
};

// 能力分级：GL 4.6→4.3 逐级尝试（向下兼容至 GL 3.3 Core 基线）；GLSL 430（可选）/ GLSL 330（基线）；无硬件渲染器回退 CPU
// 本头文件不暴露 <Windows.h>、<GL/gl.h>、wglCreateContextAttribsARB 或任何 glad/GLEW 外部符号。
class GSGlHwBackend final : public GSRasterBackend
{
public:
    GSGlHwBackend();
    explicit GSGlHwBackend(const GSGlConfig &config);
    ~GSGlHwBackend() override;

    GSGlHwBackend(const GSGlHwBackend &) = delete;
    GSGlHwBackend &operator=(const GSGlHwBackend &) = delete;
    GSGlHwBackend(GSGlHwBackend &&) = delete;
    GSGlHwBackend &operator=(GSGlHwBackend &&) = delete;

    // -------------------------------------------------------------------------
    // GSRasterBackend 16 个纯虚方法完整覆盖（签名与 gs_backend.h 逐字一致）
    // -------------------------------------------------------------------------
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

    // -------------------------------------------------------------------------
    // 非虚公有辅助方法（状态探测 / 诊断查询 / CPU 兜底线程配置）
    // -------------------------------------------------------------------------
    bool IsHardwareActive() const noexcept;
    bool IsDeviceLost() const noexcept;
    uint32_t GetActiveGlVersionPacked() const noexcept;
    GSGlPathMode GetActivePathMode() const noexcept;
    const GSGlConfig &GetConfig() const noexcept;
    GSGlDiagnosticsSnapshot GetDiagnosticsSnapshot() const;
    void ResetDiagnostics();
    void SetCpuRasterThreads(uint32_t threads);
    // 前端非虚绑定入口：本后端经 GSPresentationRequest 取显示源帧，不持有 GSRegisters 指针，
    // 此处保留与 CPU/DX11 后端一致的调用入口以满足前端 dynamic_cast 绑定，当前无额外副作用。
    void SetDisplayRegisters(const GSRegisters *regs) noexcept;

private:
    bool IsFallbackOnlyLocked() const noexcept;
    void FlushPendingLocked() const;
    void OnDeviceLostLocked(const char *reason) noexcept;
    void MaybeEmitDiagnosticsLocked() const;

    // 互斥锁（锁序约定：GS 外部锁 → GSGlHwBackend::mtx_ → cpu_）
    mutable std::recursive_mutex mtx_;

    // -------------------------------------------------------------------------
    // 被包裹的 CPU 软件回退后端（初始化失败 / 设备丢失 / 不支持状态时全部委托它）
    // -------------------------------------------------------------------------
    std::unique_ptr<GSCpuBackend> cpu_;

    // -------------------------------------------------------------------------
    // GL 子系统组件（不透明前向声明，隔离 WGL/GL 函数指针与平台头）
    // -------------------------------------------------------------------------
    std::unique_ptr<GSGlDevice> ctx_;              // 离屏 WGL 上下文、版本降级探测与线程绑定
    mutable std::unique_ptr<GSGlVram> vram_;        // 4 MiB TBO、FBO 池、8KB 脏页簿记、双 PBO 异步读回
    std::unique_ptr<GSGlRingBuffer> ring_;          // 16B 对齐顶点环形 VBO（GLsync 围栏保护；持久映射路径待实测默认 OFF）
    std::unique_ptr<GSGlShaders> shaders_;          // GLSL 330/430 着色器与参数级 uniform/状态去重缓存
    std::unique_ptr<GSGlClutCache> clut_;           // 256×1 RGBA8 CLUT 纹理槽与脏标
    mutable std::unique_ptr<GSGlBatchQueue> pending_; // 当前同态合批队列（完整 GSGlBatchKey + 展开顶点）

    // -------------------------------------------------------------------------
    // 粘性运行状态、VRAM 宿主指针与一次性解析配置
    // -------------------------------------------------------------------------
    GSGlConfig cfg_{};
    bool glReady_ = false;                          // 上下文 + 必需扩展 + 基线着色器全部就绪后置 true
    bool deviceLost_ = false;                       // 粘性设备丢失/失败标记，Reset() 不复活，强制留在 cpu_
    uint32_t activeGlVersionPacked_ = 0u;           // 例如 460 / 430 / 330；回退 CPU 时为 0
    GSGlPathMode activePathMode_ = GSGlPathMode::CpuFallback; // Image43 分支属未验证路径，默认 OFF

    uint8_t *hostVram_ = nullptr;
    uint32_t vramSize_ = 0u;
    uint64_t texCacheEpoch_ = 0u;                   // TextureFlush() 递增，驱动 render-to-texture 写后读同步
    uint64_t vramWriteEpoch_ = 0u;
    uint64_t presentFrameCounter_ = 0u;

    // -------------------------------------------------------------------------
    // 诊断计数器（仅在 cfg_.enableDiagnostics == true 时周期输出）
    // -------------------------------------------------------------------------
    mutable GSGlDiagnosticsSnapshot diag_{};
};

// 工厂入口：env PS2X_GS_BACKEND=gl（别名 PS2X_GS_GL=1 / PS2X_GL=1）选中本后端；
// 初始化失败时后端内部粘性回退 GSCpuBackend。
std::unique_ptr<GSRasterBackend> CreateGSGlHwBackendFromEnv();