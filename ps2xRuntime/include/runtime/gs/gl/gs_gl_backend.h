// File: ps2xRuntime/include/runtime/gs/gl/gs_gl_backend.h
// OpenGL GS 光栅后端（round2 增量；round2-fix 闭环修复）。
// 闭环：FBO 离屏 RGBA8 纹理 → flush/状态切换/Present 时按脏区（bbox 并集 ∩ scissor）
// glReadPixels 阻塞读回 → 按 PS2 CT32/CT24/CT16/CT16S swizzle 口径写回 host VRAM，
// 再由 GSCpuBackend::Present 合成。GL 调用段由 glMutex_ 互斥（P1-7）。
// 闭环未在真机验证前，默认同时把同一图元双画给 CPU（PS2X_GL_DUAL_SUBMIT=1），
// 禁止"GPU 画了但没人取"。PS2X_GL_GPU_RASTER=0 为 kill-switch，全委托 CPU。
#pragma once

#include "runtime/gs/gs_backend.h"

#include <array>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

class GSCpuBackend;
class GSGlContext;
struct GSRegisters;

class GSGlBackend final : public GSRasterBackend
{
public:
    GSGlBackend() noexcept;
    ~GSGlBackend() override;

    GSGlBackend(const GSGlBackend &) = delete;
    GSGlBackend &operator=(const GSGlBackend &) = delete;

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

    bool IsGlReady() const noexcept { return glReady_; }
    const char *GlRenderer() const noexcept;
    const char *GlVersion() const noexcept;
    void SetDisplayRegisters(const GSRegisters *regs) noexcept;

private:
    struct GlVertex
    {
        float x = 0.0f, y = 0.0f;
        float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;
    };

    // 挂起图元所属的帧缓冲目标（fbp/fbw/psm/scissor）；目标变化时先冲刷旧目标。
    struct GlTargetState
    {
        uint32_t fbp = 0;
        uint32_t fbw = 0;
        uint8_t psm = 0;
        uint32_t fbmsk = 0;
        uint16_t scX0 = 0, scY0 = 0, scX1 = 0, scY1 = 0;
        bool operator==(const GlTargetState &o) const noexcept
        {
            return fbp == o.fbp && fbw == o.fbw && psm == o.psm && fbmsk == o.fbmsk &&
                   scX0 == o.scX0 && scY0 == o.scY0 && scX1 == o.scX1 && scY1 == o.scY1;
        }
    };

    struct GlDirtyRect
    {
        int32_t minX = 0, minY = 0, maxX = -1, maxY = -1;
        bool valid = false;
        void Union(int32_t x, int32_t y) noexcept
        {
            if (!valid) { minX = maxX = x; minY = maxY = y; valid = true; }
            else
            {
                minX = std::min(minX, x); maxX = std::max(maxX, x);
                minY = std::min(minY, y); maxY = std::max(maxY, y);
            }
        }
    };

    bool InitGlRaster() noexcept;
    void ShutdownGlRaster() noexcept;
    bool EnsureFbo() noexcept;
    bool AcceptableForGl(const GSPrimitiveBatch &batch) const noexcept;
    void AppendTriangle(const GSPrimitiveBatch &batch) noexcept;
    void FlushPendingGl() noexcept;
    // 读回缓冲（RGBA8）→ 按目标 PSM 打包 + fbmsk RMW → 写回 host VRAM。
    void WriteBackRegion(const GlTargetState &target, const GlDirtyRect &rect,
                         const uint8_t *readback, int32_t readbackW) noexcept;

    std::unique_ptr<GSCpuBackend> cpu_;
    std::unique_ptr<GSGlContext> gl_;

    mutable std::mutex glMutex_; // P1-7：MakeCurrent→GL 调用→ReleaseCurrent 整段互斥

    bool glReady_ = false;        // GL 上下文 + 着色器就绪（sticky）
    bool gpuRasterEnabled_ = true; // PS2X_GL_GPU_RASTER=0 回退全委托 CPU（kill-switch）
    bool dualSubmit_ = true;      // PS2X_GL_DUAL_SUBMIT=0：GPU 路径不再双画 CPU（未验证风险）
    bool glDebug_ = false;
    bool glRasterReady_ = false;

    uint32_t glProgram_ = 0u;
    uint32_t glVao_ = 0u;
    uint32_t glVbo_ = 0u;
    uint32_t glFbo_ = 0u;
    uint32_t glFboTex_ = 0u;
    bool fboReady_ = false;
    std::vector<GlVertex> pendingGlVerts_{};

    GlTargetState pendingTarget_{};
    GlDirtyRect pendingRect_{};

    uint8_t *hostVram_ = nullptr;
    uint32_t vramSize_ = 0u;
};

std::unique_ptr<GSRasterBackend> CreateGSGlBackend(const GSRegisters *displayRegs = nullptr);
bool IsGlBackendRequestedFromEnv() noexcept;
