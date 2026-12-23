#include "runtime/gs/glhw/gs_gl_hw_backend.h"

#include "gs_gl_device.h"
#include "gs_gl_pages.h"
#include "gs_gl_ring.h"
#include "gs_gl_shaders.h"
#include "gs_gl_state.h"
#include "gs_gl_vram.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_capture_hook.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

// -----------------------------------------------------------------------------
// 内部 CLUT 缓存与运行期辅助状态（gs_gl_hw_backend.h 中前向声明的 GSGlClutCache 完整定义）
// -----------------------------------------------------------------------------
struct GSGlClutCache
{
    std::array<uint32_t, 256u> rgba256{};
    GSTransferCommand activeTransfer{};
    GSGlPageSet activeTransferDstPages{};
    bool transferActive = false;
    GSGlStateTracker stateTracker{};
    bool runtimeLossTriggered = false;

    void Reset() noexcept
    {
        rgba256.fill(0u);
        activeTransfer = GSTransferCommand{};
        activeTransferDstPages.Clear();
        transferActive = false;
        stateTracker.InvalidateAll();
        runtimeLossTriggered = false;
    }

    // 直接从 hostVram_ 解码 256 项 RGBA8 CLUT（不假设 GSCpuBackend 暴露私有 m_clut）
    void DecodeFromHostVram(const uint8_t *hostVram,
                            uint32_t vramSize,
                            const GSTex0Reg &tex0,
                            const GSTexClutReg &texclut) noexcept
    {
        if (hostVram == nullptr || vramSize < kGsVramSizeBytes)
        {
            return;
        }
        using namespace GSMem;
        const bool isT4 = (tex0.psm == GS_PSM_T4 || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH);
        const uint32_t entryCount = isT4 ? 16u : 256u;
        const uint32_t csaOffset = static_cast<uint32_t>(tex0.csa) * 16u;
        // CSM1 固定 1 页宽（cbw=1）；CSM2 使用 TEXCLUT.CBW。
        const uint32_t cbw = (tex0.csm == 0u) ? 1u : std::max<uint32_t>(1u, texclut.cbw);

        for (uint32_t i = 0u; i < entryCount; ++i)
        {
            const uint32_t dstIdx = (csaOffset + i) & 0xFFu;
            uint32_t x = 0u;
            uint32_t y = 0u;
            if (tex0.csm == 0u)
            {
                if (isT4)
                {
                    // CSM1 T4：8x2 块内坐标，与 WriteP4 的 swizzle 一致。
                    x = i & 7u;
                    y = i >> 3u;
                }
                else
                {
                    // CSM1 T8：每 32 项中的 [8..15] 与 [16..23] 互换后映射到 16x16。
                    const uint32_t swz = (i & ~0x18u) | ((i & 0x08u) << 1u) | ((i & 0x10u) >> 1u);
                    x = swz & 15u;
                    y = swz >> 4u;
                }
            }
            else
            {
                // CSM2：线性偏移 (cou*16 + i, cov)
                x = static_cast<uint32_t>(texclut.cou) * 16u + i;
                y = static_cast<uint32_t>(texclut.cov);
            }

            if (tex0.cpsm == GS_PSM_CT32)
            {
                rgba256[dstIdx] = ReadCT32(
                    const_cast<uint8_t *>(hostVram), tex0.cbp, cbw, x, y);
            }
            else if (tex0.cpsm == GS_PSM_CT16S)
            {
                const uint16_t raw = static_cast<uint16_t>(ReadCT16S(
                    const_cast<uint8_t *>(hostVram), tex0.cbp, cbw, x, y));
                const uint32_t r = (raw & 0x1Fu) << 3u;
                const uint32_t g = ((raw >> 5u) & 0x1Fu) << 3u;
                const uint32_t b = ((raw >> 10u) & 0x1Fu) << 3u;
                const uint32_t a = ((raw >> 15u) & 0x1u) ? 0x80u : 0x00u;
                rgba256[dstIdx] = r | (g << 8u) | (b << 16u) | (a << 24u);
            }
            else
            {
                const uint16_t raw = static_cast<uint16_t>(ReadCT16(
                    const_cast<uint8_t *>(hostVram), tex0.cbp, cbw, x, y));
                const uint32_t r = (raw & 0x1Fu) << 3u;
                const uint32_t g = ((raw >> 5u) & 0x1Fu) << 3u;
                const uint32_t b = ((raw >> 10u) & 0x1Fu) << 3u;
                const uint32_t a = ((raw >> 15u) & 0x1u) ? 0x80u : 0x00u;
                rgba256[dstIdx] = r | (g << 8u) | (b << 16u) | (a << 24u);
            }
        }
    }
};

namespace
{
GSGlPageSet ComputeFallbackTargetPages(const GSPrimitiveBatch &batch) noexcept
{
    const GSContext &ctx = batch.state.context;
    const uint32_t x0 = ctx.scissor.x0;
    const uint32_t y0 = ctx.scissor.y0;
    const uint32_t x1 = static_cast<uint32_t>(ctx.scissor.x1) + 1u;
    const uint32_t y1 = static_cast<uint32_t>(ctx.scissor.y1) + 1u;
    return ComputeGsPagesForRect(ctx.frame.fbp * 32u,
                                 std::max(1u, ctx.frame.fbw),
                                 ctx.frame.psm,
                                 x0,
                                 y0,
                                 x1,
                                 y1);
}

GSGlPageSet ComputeClutSourcePages(const GSTex0Reg &tex0) noexcept
{
    GSGlPageSet pages;
    const uint32_t basePage = (tex0.cbp >> 5u) & (kGsTotalPages - 1u);
    pages.Set(basePage);
    if (tex0.csm != 0u)
    {
        pages.Set((basePage + 1u) & (kGsTotalPages - 1u));
    }
    return pages;
}

float ComputeZScaleForPsm(uint8_t zpsm) noexcept
{
    switch (zpsm)
    {
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return 1.0f / 65535.0f;
    case GS_PSM_Z24:
        return 1.0f / 16777215.0f;
    case GS_PSM_Z32:
    default:
        return 1.0f / 4294967295.0f;
    }
}
} // namespace

// -----------------------------------------------------------------------------
// 构造 / 析构
// -----------------------------------------------------------------------------
GSGlHwBackend::GSGlHwBackend()
    : GSGlHwBackend(LoadGSGlConfigFromEnv())
{
}

GSGlHwBackend::GSGlHwBackend(const GSGlConfig &config)
    : cpu_(std::make_unique<GSCpuBackend>()),
      cfg_(config)
{
}

GSGlHwBackend::~GSGlHwBackend()
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    // 销毁顺序：先标记停止硬件并排空队列，再按反向依赖依次释放 GL 子系统，绝不在持锁时 join 外部线程
    glReady_ = false;
    if (pending_)
    {
        pending_->ResetQueue();
    }
    if (shaders_)
    {
        shaders_->Shutdown();
        shaders_.reset();
    }
    if (ring_)
    {
        ring_->Shutdown();
        ring_.reset();
    }
    if (vram_)
    {
        vram_->Shutdown();
        vram_.reset();
    }
    if (ctx_)
    {
        ctx_->Shutdown();
        ctx_.reset();
    }
    clut_.reset();
    pending_.reset();
}

// -----------------------------------------------------------------------------
// 1. Initialize
// -----------------------------------------------------------------------------
void GSGlHwBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    hostVram_ = vram;
    vramSize_ = vramSize;
    glReady_ = false;
    deviceLost_ = false;
    activeGlVersionPacked_ = 0u;
    activePathMode_ = GSGlPathMode::CpuFallback;
    texCacheEpoch_ = 1u;
    vramWriteEpoch_ = 1u;
    presentFrameCounter_ = 0u;
    diag_ = GSGlDiagnosticsSnapshot{};

    if (!cpu_)
    {
        cpu_ = std::make_unique<GSCpuBackend>();
    }
    cpu_->Initialize(vram, vramSize);

    // 清理可能存在的旧 GL 子系统实例，不留半初始化对象
    if (shaders_) { shaders_->Shutdown(); shaders_.reset(); }
    if (ring_) { ring_->Shutdown(); ring_.reset(); }
    if (vram_) { vram_->Shutdown(); vram_.reset(); }
    if (ctx_) { ctx_->Shutdown(); ctx_.reset(); }
    clut_.reset();
    pending_.reset();

    if (hostVram_ == nullptr || vramSize_ < kGsVramSizeBytes)
    {
        OnDeviceLostLocked("invalid host VRAM buffer");
        return;
    }

    ctx_ = std::make_unique<GSGlDevice>();
    if (!ctx_->Initialize(cfg_))
    {
        OnDeviceLostLocked("GSGlDevice::Initialize failed");
        return;
    }

    vram_ = std::make_unique<GSGlVram>();
    if (!vram_->Initialize(*ctx_, cfg_, hostVram_, vramSize_))
    {
        OnDeviceLostLocked("GSGlVram::Initialize failed");
        return;
    }

    ring_ = std::make_unique<GSGlRingBuffer>();
    if (!ring_->Initialize(*ctx_, cfg_))
    {
        OnDeviceLostLocked("GSGlRingBuffer::Initialize failed");
        return;
    }

    shaders_ = std::make_unique<GSGlShaders>();
    if (!shaders_->Initialize(*ctx_, cfg_))
    {
        OnDeviceLostLocked("GSGlShaders::Initialize failed");
        return;
    }

    clut_ = std::make_unique<GSGlClutCache>();
    clut_->Reset();

    pending_ = std::make_unique<GSGlBatchQueue>();
    pending_->maxVertices = cfg_.maxBatchVertices;
    pending_->vertices.reserve(std::min<uint32_t>(cfg_.maxBatchVertices, 4096u));

    glReady_ = true;
    deviceLost_ = false;
    activeGlVersionPacked_ = ctx_->Caps().PackedVersion();
    activePathMode_ = (vram_->ActiveWriteMode() == GSGlWriteMode::ImageStore && shaders_->HasImageStoreProgram())
                          ? GSGlPathMode::Image43
                          : GSGlPathMode::Fbo33;
}

// -----------------------------------------------------------------------------
// 2. Reset
// -----------------------------------------------------------------------------
void GSGlHwBackend::Reset()
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (!IsFallbackOnlyLocked())
    {
        pending_->ResetQueue();
        GSGlScopedMakeCurrent guard(*ctx_);
        if (guard.IsBound())
        {
            vram_->Reset();
            ring_->Reset();
            shaders_->InvalidateUniformCache();
            clut_->Reset();
        }
        else
        {
            OnDeviceLostLocked("Reset MakeCurrent failed");
        }
    }

    // 粘性 deviceLost_ 不因 Reset() 复活；始终同步重置 CPU 回退后端
    ++texCacheEpoch_;
    ++vramWriteEpoch_;
    presentFrameCounter_ = 0u;
    cpu_->Reset();
}

// -----------------------------------------------------------------------------
// 3. Submit
// -----------------------------------------------------------------------------
void GSGlHwBackend::Submit(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    // 回退委托规则：未就绪或设备已粘性丢失 -> 直接透传 cpu_
    if (IsFallbackOnlyLocked())
    {
        cpu_->Submit(batch);
        return;
    }

    const GSGlEvalResult eval = EvaluateGlBatch(batch,
                                                cfg_,
                                                vram_->ActiveClutSlot(),
                                                vram_->ClutEpoch(),
                                                texCacheEpoch_,
                                                shaders_ && shaders_->IsDualSourceActive());
    if (!eval.accepted)
    {
        if (eval.rejectReason == GSGlRejectReason::CulledByScissor)
        {
            if (cfg_.enableDiagnostics)
            {
                ++pending_->stats.culledPrims;
                ++diag_.rejectCounts[static_cast<size_t>(eval.rejectReason)];
            }
            return;
        }

        // 不支持的图元/状态：先冲刷已累积的 GL 批次，仅拉回受影响目标页，再保序回退 cpu_
        if (cfg_.enableDiagnostics)
        {
            ++diag_.cpuFallbackPrims;
            ++pending_->stats.fallbackBatches;
            ++diag_.rejectCounts[static_cast<size_t>(eval.rejectReason)];
        }

        if (pending_->active)
        {
            FlushPendingLocked();
            if (IsFallbackOnlyLocked())
            {
                cpu_->Submit(batch);
                return;
            }
        }

        const GSGlPageSet fallbackPages = ComputeFallbackTargetPages(batch);
        if (vram_->HasGpuDirtyOverlap(fallbackPages))
        {
            GSGlScopedMakeCurrent guard(*ctx_);
            if (guard.IsBound())
            {
                vram_->PullGpuPagesToHost(fallbackPages);
            }
            else
            {
                OnDeviceLostLocked("Submit fallback PullGpuPagesToHost MakeCurrent failed");
            }
        }

        cpu_->Submit(batch);
        if (!IsFallbackOnlyLocked())
        {
            vram_->MarkHostDirtyPages(fallbackPages);
            ++vramWriteEpoch_;
        }
        return;
    }

    // 准入放行：检查是否可并入当前同态批次（硬件 FBO 路径不因 bbox 重叠拆批）
    if (!pending_->CanAppend(eval, vram_->ActiveWriteMode()))
    {
        if (cfg_.enableDiagnostics && pending_->active)
        {
            if (pending_->key != eval.key)
            {
                ++pending_->stats.stateChangeFlushes;
            }
            else if (vram_->ActiveWriteMode() == GSGlWriteMode::ImageStore)
            {
                ++pending_->stats.softConflictSplits;
            }
        }
        FlushPendingLocked();
        if (IsFallbackOnlyLocked())
        {
            cpu_->Submit(batch);
            return;
        }
    }

    pending_->Append(eval);
    if (cfg_.enableDiagnostics)
    {
        ++diag_.gpuAcceptedPrims;
    }
}

// -----------------------------------------------------------------------------
// 4. LoadClut
// -----------------------------------------------------------------------------
void GSGlHwBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (IsFallbackOnlyLocked())
    {
        cpu_->LoadClut(tex0, texclut);
        return;
    }

    const GSGlPageSet clutSrcPages = ComputeClutSourcePages(tex0);
    // 若当前待提交批启用了纹理采样，或 CLUT 源页存在 GPU 未回写脏页，先排空批次
    if (pending_->active && (pending_->key.tme != 0u || pending_->touchedPages.Intersects(clutSrcPages)))
    {
        FlushPendingLocked();
        if (IsFallbackOnlyLocked())
        {
            cpu_->LoadClut(tex0, texclut);
            return;
        }
    }

    if (vram_->HasGpuDirtyOverlap(clutSrcPages))
    {
        GSGlScopedMakeCurrent guard(*ctx_);
        if (guard.IsBound())
        {
            vram_->PullGpuPagesToHost(clutSrcPages);
        }
        else
        {
            OnDeviceLostLocked("LoadClut PullGpuPagesToHost MakeCurrent failed");
            cpu_->LoadClut(tex0, texclut);
            return;
        }
    }

    // 更新 CPU 权威 CLUT 并解码至 GL 256x1 RGBA8 槽（递增 clutEpoch_，不重解码 R8 索引纹理）
    cpu_->LoadClut(tex0, texclut);
    clut_->DecodeFromHostVram(hostVram_, vramSize_, tex0, texclut);
    vram_->UpdateClut(tex0, texclut, clut_->rgba256.data());
}

// -----------------------------------------------------------------------------
// 5. BeginTransfer
// -----------------------------------------------------------------------------
void GSGlHwBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (IsFallbackOnlyLocked())
    {
        cpu_->BeginTransfer(command);
        return;
    }

    if (pending_->active)
    {
        FlushPendingLocked();
        if (IsFallbackOnlyLocked())
        {
            cpu_->BeginTransfer(command);
            return;
        }
    }

    const uint32_t w = command.trxreg.rrw;
    const uint32_t h = command.trxreg.rrh;

    // 方向 1=Local->Host, 2=Local->Local 需要先确保源页已从 GPU 同步回 hostVram_
    if ((command.direction == 1u || command.direction == 2u) && w > 0u && h > 0u)
    {
        const GSGlPageSet srcPages = ComputeGsPagesForRect(
            command.bitbltbuf.sbp * 32u,
            std::max<uint32_t>(1u, command.bitbltbuf.sbw),
            command.bitbltbuf.spsm,
            command.trxpos.ssax,
            command.trxpos.ssay,
            static_cast<uint32_t>(command.trxpos.ssax) + w,
            static_cast<uint32_t>(command.trxpos.ssay) + h);

        if (vram_->HasGpuDirtyOverlap(srcPages))
        {
            GSGlScopedMakeCurrent guard(*ctx_);
            if (guard.IsBound())
            {
                vram_->PullGpuPagesToHost(srcPages);
            }
            else
            {
                OnDeviceLostLocked("BeginTransfer PullGpuPagesToHost MakeCurrent failed");
                cpu_->BeginTransfer(command);
                return;
            }
        }
    }

    // 方向 0=Host->Local, 2=Local->Local 登记目标页区间
    GSGlPageSet dstPages{};
    if ((command.direction == 0u || command.direction == 2u) && w > 0u && h > 0u)
    {
        dstPages = ComputeGsPagesForRect(
            command.bitbltbuf.dbp * 32u,
            std::max<uint32_t>(1u, command.bitbltbuf.dbw),
            command.bitbltbuf.dpsm,
            command.trxpos.dsax,
            command.trxpos.dsay,
            static_cast<uint32_t>(command.trxpos.dsax) + w,
            static_cast<uint32_t>(command.trxpos.dsay) + h);
    }

    clut_->activeTransfer = command;
    clut_->activeTransferDstPages = dstPages;
    clut_->transferActive = (command.direction == 0u);

    // 委托 CPU 后端执行精确传输簿记与 Local->Local/Local->Host 队列维护
    cpu_->BeginTransfer(command);

    if (command.direction == 2u && dstPages.Any())
    {
        vram_->MarkHostDirtyPages(dstPages);
        ++vramWriteEpoch_;
    }
}

// -----------------------------------------------------------------------------
// 6. UploadImage
// -----------------------------------------------------------------------------
void GSGlHwBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (IsFallbackOnlyLocked())
    {
        cpu_->UploadImage(data, sizeBytes);
        return;
    }

    if (pending_->active)
    {
        FlushPendingLocked();
        if (IsFallbackOnlyLocked())
        {
            cpu_->UploadImage(data, sizeBytes);
            return;
        }
    }

    // 由 cpu_->UploadImage 按 PS2 格式精确写入 hostVram_，避免整块 4 MiB 冗余拷贝
    cpu_->UploadImage(data, sizeBytes);

    if (clut_->transferActive && clut_->activeTransferDstPages.Any())
    {
        vram_->MarkHostDirtyPages(clut_->activeTransferDstPages);
    }
    else
    {
        vram_->MarkHostDirtyAll();
    }
    ++vramWriteEpoch_;
}

// -----------------------------------------------------------------------------
// 7. Flush
// -----------------------------------------------------------------------------
void GSGlHwBackend::Flush()
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (!IsFallbackOnlyLocked())
    {
        FlushPendingLocked();
        if (!IsFallbackOnlyLocked())
        {
            GSGlScopedMakeCurrent guard(*ctx_);
            if (guard.IsBound() && ctx_->Procs().Flush != nullptr)
            {
                // 仅推进命令队列，严禁在 Flush() 热路径调用 glFinish()
                ctx_->Procs().Flush();
            }
            else if (!guard.IsBound())
            {
                OnDeviceLostLocked("Flush MakeCurrent failed");
            }
        }
    }

    cpu_->Flush();
}

// -----------------------------------------------------------------------------
// 8. TextureFlush
// -----------------------------------------------------------------------------
void GSGlHwBackend::TextureFlush()
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (!IsFallbackOnlyLocked())
    {
        // TEXFLUSH 绝不当 no-op：先排空待批，再推进纹理 epoch 强制后续采样同步写后读
        if (pending_->active)
        {
            FlushPendingLocked();
        }
        if (!IsFallbackOnlyLocked())
        {
            ++texCacheEpoch_;
            vram_->OnTextureFlush();
        }
    }

    cpu_->TextureFlush();
}

// -----------------------------------------------------------------------------
// 9. Sync
// -----------------------------------------------------------------------------
void GSGlHwBackend::Sync(GSSyncReason reason)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (IsFallbackOnlyLocked())
    {
        cpu_->Sync(reason);
        return;
    }

    FlushPendingLocked();
    if (IsFallbackOnlyLocked())
    {
        cpu_->Sync(reason);
        return;
    }

    // 按 GSSyncReason 分级等待/排空：Presentation 不触发整块 4 MiB 回拷；
    // LocalToHost / DebugReadback / Finish / Reset 通过 per-RT fence resolve 脏页，不引入忙等自旋。
    if (reason == GSSyncReason::Presentation)
    {
        GSGlScopedMakeCurrent guard(*ctx_);
        if (guard.IsBound() && ctx_->Procs().Flush != nullptr)
        {
            ctx_->Procs().Flush();
        }
    }
    else
    {
        GSGlScopedMakeCurrent guard(*ctx_);
        if (guard.IsBound())
        {
            vram_->PullAllGpuDirtyToHost();
        }
        else
        {
            OnDeviceLostLocked("Sync PullAllGpuDirtyToHost MakeCurrent failed");
        }
    }

    cpu_->Sync(reason);
}

// -----------------------------------------------------------------------------
// 私有辅助：粘性状态判断、批提交冲刷、设备丢失清理、诊断输出
// -----------------------------------------------------------------------------
bool GSGlHwBackend::IsFallbackOnlyLocked() const noexcept
{
    return !glReady_ || deviceLost_ || !ctx_ || !ctx_->IsReady() || !vram_ || !ring_ || !shaders_ || !pending_;
}

void GSGlHwBackend::OnDeviceLostLocked(const char *reason) noexcept
{
    deviceLost_ = true;
    glReady_ = false;
    activePathMode_ = GSGlPathMode::CpuFallback;
    activeGlVersionPacked_ = 0u;

    if (pending_)
    {
        pending_->ResetQueue();
    }
    if (ctx_)
    {
        ctx_->MarkDeviceLost(reason);
    }
    if (shaders_)
    {
        shaders_->Shutdown();
        shaders_.reset();
    }
    if (ring_)
    {
        ring_->Shutdown();
        ring_.reset();
    }
    if (vram_)
    {
        vram_->Shutdown();
        vram_.reset();
    }
    if (ctx_)
    {
        ctx_->Shutdown();
        ctx_.reset();
    }
    clut_.reset();
}

void GSGlHwBackend::FlushPendingLocked() const
{
    if (IsFallbackOnlyLocked() || !pending_->active || pending_->vertices.empty())
    {
        return;
    }

    // 故障注入探测钩子：PS2X_GL_FAIL_TEST=runtime_loss
    if (cfg_.failTest == GSGlFailTest::RuntimeLoss && clut_ && !clut_->runtimeLossTriggered)
    {
        clut_->runtimeLossTriggered = true;
        const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("PS2X_GL_FAIL_TEST=runtime_loss");
        return;
    }

    GSGlScopedMakeCurrent guard(*ctx_);
    if (!guard.IsBound())
    {
        const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("FlushPending MakeCurrent failed");
        return;
    }

    // B8：复用外部上下文时，外部随时会改写 Program/VAO/VBO/Viewport/Scissor/Blend/ColorMask/纹理绑定
    if (ctx_->Caps().adoptedExistingContext)
    {
        clut_->stateTracker.InvalidateAll();
        shaders_->InvalidateUniformCache();
        vram_->UnbindTextureAndImageSlots();
    }

    const GSGlBatchKey &k = pending_->key;
    const GSFrameReg frameReg{k.fbp, k.fbw, k.fpsm, k.fbmsk};
    const uint32_t minHeight = std::max<uint32_t>(static_cast<uint32_t>(k.scissorY1) + 1u, pending_->batchBbox.y1);

    GSGlRenderTarget *rt = vram_->AcquireRenderTarget(frameReg, minHeight);
    if (rt == nullptr)
    {
        const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("AcquireRenderTarget failed");
        return;
    }

    const GSZbufReg zbufReg{k.zbp, k.zpsm, k.zmask != 0u};
    const GSZbufReg *zbufPtr = (cfg_.enableDepthTest && k.zte != 0u) ? &zbufReg : nullptr;
    if (!vram_->BindRenderTargetForDraw(*rt, zbufPtr))
    {
        const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("BindRenderTargetForDraw failed");
        return;
    }

    GSGlResolvedTexture resolvedTex{};
    if (k.tme != 0u)
    {
        GSTex0Reg tex0{};
        tex0.tbp0 = k.tbp0;
        tex0.tbw = k.tbw;
        tex0.psm = k.tpsm;
        tex0.tw = k.tw;
        tex0.th = k.th;
        tex0.tcc = k.tcc;
        tex0.tfx = k.tfx;
        tex0.cbp = k.cbp;
        tex0.cpsm = k.cpsm;
        tex0.csm = k.csm;
        tex0.csa = k.csa;

        const GSTexaReg texa{k.ta0, k.aem != 0u, k.ta1};
        if (!vram_->ResolveAndBindTexture(tex0, texa, k.linearFilter != 0u, rt, resolvedTex))
        {
            const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("ResolveAndBindTexture failed");
            return;
        }
    }

    // 1) 上传批顶点至环形 VBO（溢出时显式转入独立 drawSpillVbo_，绝不越界回绕）
    const uint32_t vertCount = static_cast<uint32_t>(pending_->vertices.size());
    GSGlRingSlice slice{};
    GSGlRingAllocStatus allocStatus =
        ring_->UploadVertices(pending_->vertices.data(), vertCount, GSGlRingBuffer::kMinAlignment, slice);
    if (allocStatus == GSGlRingAllocStatus::Overflow)
    {
        if (cfg_.enableDiagnostics)
        {
            ++pending_->stats.ringOverflows;
        }
        allocStatus = ring_->UploadSpill(GSGlRingPurpose::Draw,
                                         pending_->vertices.data(),
                                         vertCount * static_cast<uint32_t>(sizeof(GSGlVertex)),
                                         slice);
    }
    if (allocStatus != GSGlRingAllocStatus::Ok)
    {
        const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("RingBuffer upload failed");
        return;
    }

    // 2) 设置批级 uniform（参数级去重）
    const GSGlDecodedClamp clampDec = DecodeGsClampReg(k.clamp);
    GSGlBatchUniformParams u{};
    u.rtWidth = static_cast<float>(rt->width);
    u.rtHeight = static_cast<float>(rt->height);
    // A2：xyoffset 12.4 定点 -> 像素（/16），由 VS 对顶点做减号扣减；与 CPU 后端同口径。
    u.xyOffsetX = static_cast<float>(k.xyOffX) * (1.0f / 16.0f);
    u.xyOffsetY = static_cast<float>(k.xyOffY) * (1.0f / 16.0f);
    u.fst = k.fst;
    u.tme = k.tme;
    u.texPathKind = static_cast<uint32_t>(resolvedTex.pathKind);
    u.filterLinear = k.linearFilter;
    u.tfx = k.tfx;
    u.tcc = k.tcc;
    u.wms = clampDec.wms;
    u.wmt = clampDec.wmt;
    u.ate = k.ate;
    u.atst = k.atst;
    u.aref = k.aref;
    u.afail = k.afail;
    u.fge = k.fge;
    u.colclamp = (k.colclamp != 0ull) ? 1u : 0u;
    u.enableDepth = (cfg_.enableDepthTest && k.zte != 0u) ? 1u : 0u;
    u.alphaScale2x = (pending_->blend.kind == GSGlAlphaKind::SrcAlphaInvSrcAlpha ||
                      pending_->blend.kind == GSGlAlphaKind::AdditiveSrcAlpha ||
                      pending_->blend.kind == GSGlAlphaKind::ReverseSubSrcAlpha)
                         ? 1u
                         : 0u;
    u.fogR = static_cast<float>(k.fogR) * (1.0f / 255.0f);
    u.fogG = static_cast<float>(k.fogG) * (1.0f / 255.0f);
    u.fogB = static_cast<float>(k.fogB) * (1.0f / 255.0f);
    u.zScale = ComputeZScaleForPsm(k.zpsm);
    u.fbpBlocks = k.fbp * 32u;
    u.fbwUnits = k.fbw;
    u.fpsm = k.fpsm;
    u.clutCsaOffset = (static_cast<uint32_t>(k.csa) * 16u) & 0xFFu;

    const GSGlWriteMode writeMode = vram_->ActiveWriteMode();
    if (writeMode == GSGlWriteMode::ImageStore)
    {
        if (!vram_->BindVramForImageStore(0u))
        {
            const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("BindVramForImageStore failed");
            return;
        }
    }

    if (!shaders_->BindAndApplyUniforms(clut_->stateTracker, writeMode, u))
    {
        const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("BindAndApplyUniforms failed");
        return;
    }

    // 3) 参数级去重应用固定管线状态并提交单次 DrawArrays
    const GSGlProcs &gl = ctx_->Procs();
    const GSGlInt scX = static_cast<GSGlInt>(k.scissorX0);
    const GSGlInt scY = static_cast<GSGlInt>(k.scissorY0);
    const GSGlSizei scW = static_cast<GSGlSizei>(k.scissorX1 >= k.scissorX0 ? (k.scissorX1 - k.scissorX0 + 1u) : 0u);
    const GSGlSizei scH = static_cast<GSGlSizei>(k.scissorY1 >= k.scissorY0 ? (k.scissorY1 - k.scissorY0 + 1u) : 0u);

    clut_->stateTracker.SetViewport(gl, 0, 0, static_cast<GSGlSizei>(rt->width), static_cast<GSGlSizei>(rt->height));
    clut_->stateTracker.SetScissor(gl, true, scX, scY, scW, scH);
    clut_->stateTracker.SetCullDisabled(gl);
    clut_->stateTracker.SetColorMask(gl, pending_->colorMaskBits);
    clut_->stateTracker.SetBlend(gl, pending_->blend);
    if (!cfg_.enableDepthTest || k.zte == 0u)
    {
        clut_->stateTracker.SetDepthDisabled(gl);
    }

    ring_->BindForVertexDraw(slice.vbo, slice.byteOffset);
    gl.DrawArrays(gs_gl_const::kTriangles, 0, static_cast<GSGlSizei>(vertCount));

    ring_->FenceCurrentSegment();
    vram_->MarkRtDirtyRect(*rt,
                           pending_->batchBbox.x0,
                           pending_->batchBbox.y0,
                           pending_->batchBbox.x1,
                           pending_->batchBbox.y1);

    if (cfg_.enableDiagnostics)
    {
        ++diag_.batchesSubmitted;
        diag_.totalVerticesSubmitted += vertCount;
        ++pending_->stats.batchesFlushed;
        pending_->stats.primsMerged += pending_->primCount;
    }

    // B8：离开作用域前，adopted 外部上下文归零绑定防反污染
    if (ctx_->Caps().adoptedExistingContext)
    {
        vram_->UnbindTextureAndImageSlots();
        gl.BindFramebuffer(gs_gl_const::kFramebuffer, 0u);
        gl.BindVertexArray(0u);
        gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);
        gl.UseProgram(0u);
        clut_->stateTracker.InvalidateAll();
    }

    pending_->ResetQueue();
}

void GSGlHwBackend::MaybeEmitDiagnosticsLocked() const
{
    if (!cfg_.enableDiagnostics || cfg_.diagnosticsIntervalFrames == 0u)
    {
        return;
    }
    if ((presentFrameCounter_ % cfg_.diagnosticsIntervalFrames) != 0u)
    {
        return;
    }
    const double avgBatch = (diag_.batchesSubmitted > 0u)
                                ? (static_cast<double>(pending_->stats.primsMerged) /
                                   static_cast<double>(diag_.batchesSubmitted))
                                : 0.0;
    std::fprintf(stderr,
                 "[GS-GL] Frame=%llu | GL=%u | DualSrc=%d | GPUPrims=%llu | FallbackPrims=%llu | Batches=%llu | AvgBatch=%.2f | "
                 "RingOverflows=%llu | PboReadbacks=%llu | PboWaits=%llu\n",
                 static_cast<unsigned long long>(presentFrameCounter_),
                 activeGlVersionPacked_,
                 (shaders_ && shaders_->IsDualSourceActive()) ? 1 : 0,
                 static_cast<unsigned long long>(diag_.gpuAcceptedPrims),
                 static_cast<unsigned long long>(diag_.cpuFallbackPrims),
                 static_cast<unsigned long long>(diag_.batchesSubmitted),
                 avgBatch,
                 static_cast<unsigned long long>(pending_->stats.ringOverflows),
                 static_cast<unsigned long long>(vram_ ? vram_->Stats().pboReadbacks : 0u),
                 static_cast<unsigned long long>(vram_ ? vram_->Stats().pboSyncWaits : 0u));
}

#include <chrono>

namespace
{
struct GSGlDisplayRect
{
    GSFrameReg source{};
    uint32_t displayFbp = 0u;
    uint32_t width = 640u;
    uint32_t height = 448u;
    bool usedPreferred = false;
};

void DecodeDisplayRegDims(uint64_t displayReg, uint32_t fallbackW, uint32_t &outW, uint32_t &outH) noexcept
{
    const uint32_t magh = static_cast<uint32_t>((displayReg >> 23u) & 0xFull) + 1u;
    const uint32_t magv = static_cast<uint32_t>((displayReg >> 27u) & 0x3ull) + 1u;
    const uint32_t dw = static_cast<uint32_t>((displayReg >> 32u) & 0xFFFull) + 1u;
    const uint32_t dh = static_cast<uint32_t>((displayReg >> 44u) & 0x7FFull) + 1u;

    uint32_t w = (magh > 0u) ? (dw / magh) : 0u;
    uint32_t h = (magv > 0u) ? (dh / magv) : 0u;
    if (w < 64u || w > 1280u)
    {
        w = std::clamp(fallbackW, 64u, 1280u);
    }
    if (h < 64u || h > 1024u)
    {
        h = 448u;
    }
    outW = w;
    outH = h;
}

GSFrameReg DecodeDispfbReg(uint64_t dispfb) noexcept
{
    GSFrameReg f{};
    f.fbp = static_cast<uint32_t>(dispfb & 0x1FFull);
    f.fbw = static_cast<uint32_t>((dispfb >> 9u) & 0x3Full);
    f.psm = static_cast<uint8_t>((dispfb >> 15u) & 0x1Full);
    f.fbmsk = 0u;
    if (f.fbw == 0u)
    {
        f.fbw = 10u; // 640px 保底步长
    }
    return f;
}

GSGlDisplayRect ResolvePresentationRect(const GSPresentationRequest &request) noexcept
{
    GSGlDisplayRect out{};
    const bool en1 = (request.pmode & 0x1ull) != 0ull;
    const bool en2 = (request.pmode & 0x2ull) != 0ull;
    const uint64_t activeDisplay = en1 ? request.display1 : (en2 ? request.display2 : request.display1);
    const uint64_t activeDispfb = en1 ? request.dispfb1 : (en2 ? request.dispfb2 : request.dispfb1);

    if (request.hasPreferredSource)
    {
        out.source = request.preferredSource;
        if (out.source.fbw == 0u)
        {
            out.source.fbw = 10u;
        }
        out.displayFbp = request.preferredDestFbp;
        out.usedPreferred = true;
    }
    else if (en1 || en2)
    {
        out.source = DecodeDispfbReg(activeDispfb);
        out.displayFbp = out.source.fbp;
        out.usedPreferred = false;
    }
    else
    {
        const GSFrameReg &ctxFrame =
            (request.contextFrames[0].fbw != 0u) ? request.contextFrames[0] : request.contextFrames[1];
        out.source = ctxFrame;
        if (out.source.fbw == 0u)
        {
            out.source.fbw = 10u;
        }
        out.displayFbp = out.source.fbp;
        out.usedPreferred = false;
    }

    const uint32_t fallbackW = std::max(64u, out.source.fbw * 64u);
    DecodeDisplayRegDims(activeDisplay, fallbackW, out.width, out.height);
    out.width = std::min(out.width, fallbackW);
    return out;
}

std::string ReadEnvLower(const char *name)
{
    std::string raw;
#ifdef _WIN32
    char *buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, name) == 0 && buf != nullptr)
    {
        raw.assign(buf);
        std::free(buf);
    }
#else
    if (const char *v = std::getenv(name); v != nullptr)
    {
        raw.assign(v);
    }
#endif
    for (char &c : raw)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return raw;
}
} // namespace

// -----------------------------------------------------------------------------
// 10. Present
// -----------------------------------------------------------------------------
namespace {
// round11 Q1/Q2：与 GSCpuBackend::normalizePresentationAlpha 对齐。
// GL PBO 直读的显示帧在单 CRT/不透明呈现契约下 alpha 可能为 0 或半透明；CPU 路径统一置 255。
// 仅在调用方明确要求保留原始 alpha（PS2X_GL_PRESENT_KEEP_ALPHA=1，用于 alpha 混合/双源测试）时跳过。
void NormalizeGlPresentAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
{
    if (width == 0u || height == 0u)
        return;
    const size_t stride = static_cast<size_t>(width) * 4u;
    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *row = pixels.data() + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < width; ++x)
            row[x * 4u + 3u] = 255u;
    }
}
} // namespace

PresentationFrame GSGlHwBackend::Present(const GSPresentationRequest &request)
{
    ps2x::GsCaptureHookScope captureScope;
    PresentationFrame result = [&]() -> PresentationFrame
    {
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (IsFallbackOnlyLocked())
    {
        return cpu_->Present(request);
    }

    FlushPendingLocked();
    if (IsFallbackOnlyLocked())
    {
        return cpu_->Present(request);
    }

    const GSGlDisplayRect disp = ResolvePresentationRect(request);
    const GSGlPageSet dispPages = ComputeGsPagesForRect(disp.source.fbp * 32u,
                                                        std::max(1u, disp.source.fbw),
                                                        disp.source.psm,
                                                        0u,
                                                        0u,
                                                        disp.width,
                                                        disp.height);

    const bool gpuDirtyInDisplay = vram_->HasGpuDirtyOverlap(dispPages);
    const bool hostDirtyInDisplay = vram_->HasHostDirtyOverlap(dispPages);

    // 路径 A：显示区完全在 CPU 侧（无 GPU 脏页）-> 释放全部在途 PBO fence 防泄漏，直接由 cpu_ 产出 RGBA
    if (!gpuDirtyInDisplay)
    {
        {
            GSGlScopedMakeCurrent guard(*ctx_);
            if (guard.IsBound())
            {
                vram_->DiscardPendingPresentReadbacks();
            }
        }
        ++presentFrameCounter_;
        MaybeEmitDiagnosticsLocked();
        return cpu_->Present(request);
    }

    // 路径 B：显示区同时存在 GPU 渲染与 CPU 回退图元，或关闭了 PBO 读回 ->
    // 仅拉回显示矩形相交页到 hostVram_（不拉整块 4 MiB），再由 cpu_ 产出混合后完整画面
    if (hostDirtyInDisplay || !cfg_.enablePboReadback ||
        (disp.source.psm != GS_PSM_CT32 && disp.source.psm != GS_PSM_CT24))
    {
        GSGlScopedMakeCurrent guard(*ctx_);
        if (guard.IsBound())
        {
            vram_->DiscardPendingPresentReadbacks();
            vram_->PullGpuPagesToHost(dispPages);
        }
        else
        {
            OnDeviceLostLocked("Present mixed PullGpuPagesToHost MakeCurrent failed");
        }
        ++presentFrameCounter_;
        MaybeEmitDiagnosticsLocked();
        return cpu_->Present(request);
    }

    // 路径 C：显示区完全由 GPU FBO 持有 -> 双 PBO + GL_SYNC_FENCE 仅异步读回显示矩形
    PresentationFrame frame{};
    bool harvested = false;
    bool crossSourceDiscarded = false;
    {
        GSGlScopedMakeCurrent guard(*ctx_);
        if (!guard.IsBound())
        {
            OnDeviceLostLocked("Present PBO MakeCurrent failed");
            return cpu_->Present(request);
        }

        GSGlRenderTarget *rt = vram_->AcquireRenderTarget(disp.source, disp.height);
        // RT 不可用或尺寸小于显示矩形：退回 Path B 避免静默裁剪导致与 CPU 帧几何失配
        if (rt == nullptr || rt->width < disp.width || rt->height < disp.height)
        {
            vram_->DiscardPendingPresentReadbacks();
            vram_->PullGpuPagesToHost(dispPages);
            ++presentFrameCounter_;
            MaybeEmitDiagnosticsLocked();
            return cpu_->Present(request);
        }

        // 先尝试非阻塞收割同源旧槽（同时检测跨源弃槽），再按当前请求 fbp 提交本帧异步 PBO ReadPixels
        uint32_t outW = 0u;
        uint32_t outH = 0u;
        harvested = vram_->TryHarvestPresentReadback(false, disp.source.fbp, outW, outH,
                                                     frame.pixels, &crossSourceDiscarded);
        const bool submitted = vram_->SubmitAsyncPresentReadback(*rt, disp.width, disp.height);

        // 阻塞模式（默认）：未收割时阻塞等待本帧槽；非阻塞 + 跨源切换按开关决定是否阻塞收割新源首帧
        const bool needBlockingHarvest =
            !harvested && submitted &&
            (!cfg_.pboNonBlocking || (crossSourceDiscarded && cfg_.pboCrossSourceBlockingHarvest));
        if (needBlockingHarvest)
        {
            harvested = vram_->TryHarvestPresentReadback(true, disp.source.fbp, outW, outH, frame.pixels);
        }

        if (harvested && outW == disp.width && outH == disp.height)
        {
            // round11 Q1/Q2：对齐 GSCpuBackend 呈现 alpha=255 契约（B1_B2/B3/B6 整帧 alpha 通道失配）。
            // PS2X_GL_PRESENT_KEEP_ALPHA=1 时保留 PBO 原始 alpha（alpha 混合输出契约排查）。
            if (!cfg_.presentKeepRawAlpha)
                NormalizeGlPresentAlpha(frame.pixels, outW, outH);
            frame.width = outW;
            frame.height = outH;
            frame.displayFbp = disp.displayFbp;
            frame.sourceFbp = disp.source.fbp;
            frame.usedPreferred = disp.usedPreferred;
        }
        else
        {
            harvested = false;
        }
    }

    // frameWall 时间戳严格打在 pull/收割完成之后（对照 R2-27）
    const auto frameWallAfterHarvest = std::chrono::steady_clock::now();
    (void)frameWallAfterHarvest;

    ++presentFrameCounter_;
    MaybeEmitDiagnosticsLocked();

    if (harvested && static_cast<bool>(frame))
    {
        return frame;
    }

    // 阻塞模式失败、跨源切帧未收割或非阻塞首帧落空：拉回显示区脏页并由 cpu_->Present 产出，
    // 同时回填权威 sourceFbp/displayFbp/usedPreferred，彻底杜绝 B7 f2_fbp=0 错源。
    if (!IsFallbackOnlyLocked() && vram_->HasGpuDirtyOverlap(dispPages))
    {
        GSGlScopedMakeCurrent guard(*ctx_);
        if (guard.IsBound())
        {
            vram_->PullGpuPagesToHost(dispPages);
        }
        else
        {
            OnDeviceLostLocked("Present PBO-fallback PullGpuPagesToHost MakeCurrent failed");
        }
    }
    PresentationFrame cpuFrame = cpu_->Present(request);
    cpuFrame.sourceFbp = disp.source.fbp;
    cpuFrame.displayFbp = disp.displayFbp;
    cpuFrame.usedPreferred = disp.usedPreferred;
    return cpuFrame;
    }(); // 释放 mtx_ 后再触发录像/截图，且收敛全部出口

    if (captureScope.isOutermost())
    {
        ps2x::GsCaptureHook::instance().onPresentFrame(result);
    }
    return result;
}

// -----------------------------------------------------------------------------
// 11. ClearFramebuffer
// -----------------------------------------------------------------------------
bool GSGlHwBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (IsFallbackOnlyLocked())
    {
        return cpu_->ClearFramebuffer(context, rgba);
    }

    // 先排空待批，严格保持 Clear 与前后图元的顺序语义
    FlushPendingLocked();
    if (IsFallbackOnlyLocked())
    {
        return cpu_->ClearFramebuffer(context, rgba);
    }

    const uint32_t x0 = context.scissor.x0;
    const uint32_t y0 = context.scissor.y0;
    const uint32_t x1 = static_cast<uint32_t>(context.scissor.x1) + 1u;
    const uint32_t y1 = static_cast<uint32_t>(context.scissor.y1) + 1u;
    if (x1 <= x0 || y1 <= y0)
    {
        return true;
    }

    const GSGlPageSet clearPages = ComputeGsPagesForRect(context.frame.fbp * 32u,
                                                         std::max(1u, context.frame.fbw),
                                                         context.frame.psm,
                                                         x0,
                                                         y0,
                                                         x1,
                                                         y1);

    const bool hwClearSupported =
        (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24) &&
        (context.frame.fbmsk == 0u);

    if (!hwClearSupported)
    {
        if (vram_->HasGpuDirtyOverlap(clearPages))
        {
            GSGlScopedMakeCurrent guard(*ctx_);
            if (guard.IsBound())
            {
                vram_->PullGpuPagesToHost(clearPages);
            }
            else
            {
                OnDeviceLostLocked("ClearFramebuffer fallback MakeCurrent failed");
            }
        }
        const bool ok = cpu_->ClearFramebuffer(context, rgba);
        if (!IsFallbackOnlyLocked())
        {
            vram_->MarkHostDirtyPages(clearPages);
            ++vramWriteEpoch_;
        }
        return ok;
    }

    GSGlScopedMakeCurrent guard(*ctx_);
    if (!guard.IsBound())
    {
        OnDeviceLostLocked("ClearFramebuffer MakeCurrent failed");
        return cpu_->ClearFramebuffer(context, rgba);
    }

    GSGlRenderTarget *rt = vram_->AcquireRenderTarget(context.frame, y1);
    if (rt == nullptr)
    {
        vram_->PullGpuPagesToHost(clearPages);
        const bool ok = cpu_->ClearFramebuffer(context, rgba);
        vram_->MarkHostDirtyPages(clearPages);
        ++vramWriteEpoch_;
        return ok;
    }

    // 深度清理由 ZBP 拥有：若启用了硬件深度，则按 context.zbuf.zbp 绑定对应深度纹理一并清零
    const GSZbufReg *zbufPtr = cfg_.enableDepthTest ? &context.zbuf : nullptr;
    if (!vram_->BindRenderTargetForDraw(*rt, zbufPtr))
    {
        OnDeviceLostLocked("ClearFramebuffer BindRenderTargetForDraw failed");
        return cpu_->ClearFramebuffer(context, rgba);
    }

    const GSGlProcs &gl = ctx_->Procs();
    const float r = static_cast<float>(rgba & 0xFFu) * (1.0f / 255.0f);
    const float g = static_cast<float>((rgba >> 8u) & 0xFFu) * (1.0f / 255.0f);
    const float b = static_cast<float>((rgba >> 16u) & 0xFFu) * (1.0f / 255.0f);
    const float a = static_cast<float>((rgba >> 24u) & 0xFFu) * (1.0f / 255.0f);

    gl.Enable(gs_gl_const::kScissorTest);
    gl.Scissor(static_cast<GSGlInt>(x0),
               static_cast<GSGlInt>(y0),
               static_cast<GSGlSizei>(x1 - x0),
               static_cast<GSGlSizei>(y1 - y0));
    gl.ColorMask(1u, 1u, 1u, (context.frame.psm == GS_PSM_CT32) ? 1u : 0u);
    gl.ClearColor(r, g, b, a);

    GSGlBitfield clearMask = gs_gl_const::kColorBufferBit;
    if (zbufPtr != nullptr)
    {
        gl.DepthMask(1u);
        clearMask |= gs_gl_const::kDepthBufferBit;
    }
    gl.Clear(clearMask);

    // 失效参数级状态跟踪器，避免后续 Draw 沿用 Clear 的 scissor/colorMask
    clut_->stateTracker.InvalidateAll();
    vram_->MarkRtDirtyRect(*rt, x0, y0, x1, y1);
    return true;
}

// -----------------------------------------------------------------------------
// 12. ConsumeLocalToHostBytes
// -----------------------------------------------------------------------------
uint32_t GSGlHwBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (!IsFallbackOnlyLocked() && pending_->active)
    {
        FlushPendingLocked();
    }
    // BeginTransfer(direction==1) 已按精确源页集拉回 hostVram_，此处由 cpu_ 消费字节队列
    return cpu_->ConsumeLocalToHostBytes(dst, maxBytes);
}

// -----------------------------------------------------------------------------
// 13. ReadVram (const)
// -----------------------------------------------------------------------------
uint32_t GSGlHwBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (!IsFallbackOnlyLocked())
    {
        // round6 R6-1：ReadVram/WriteVram 的 base 契约与 CPU 一致 = GSMem 块单位（256B/块），
        // 直传 ComputeGsPagesForRect（其第一参数即 block 基址，basePage=base>>5）；不再 ×32u。
        // fbp/zbp 属页单位，进入本函数前已由调用侧按帧缓冲寄存器换算。
        const GSGlPageSet pixelPage = ComputeGsPagesForRect(
            base, std::max(1u, bw), static_cast<uint8_t>(psm), x, y, x + 1u, y + 1u);

        if (pending_->active && pending_->touchedPages.Intersects(pixelPage))
        {
            FlushPendingLocked();
        }
        if (!IsFallbackOnlyLocked() && vram_->HasGpuDirtyOverlap(pixelPage))
        {
            GSGlScopedMakeCurrent guard(*ctx_);
            if (guard.IsBound())
            {
                // 经 per-RT fence + staging PBO 仅 resolve 命中页至 hostVram_
                vram_->PullGpuPagesToHost(pixelPage);
            }
            else
            {
                const_cast<GSGlHwBackend *>(this)->OnDeviceLostLocked("ReadVram PullGpuPagesToHost MakeCurrent failed");
            }
        }
    }

    return cpu_->ReadVram(psm, base, bw, x, y);
}

// -----------------------------------------------------------------------------
// 14. WriteVram
// -----------------------------------------------------------------------------
void GSGlHwBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    if (IsFallbackOnlyLocked())
    {
        cpu_->WriteVram(psm, base, bw, x, y, value);
        return;
    }

    // round6 R6-1：base 为 GSMem 块单位（与 CPU WriteVramUnlocked 直传一致），直传页集计算；
    // 不再 ×32u（fbp/zbp 页单位换算只在帧缓冲/深度寄存器进页集路径做）。
    const GSGlPageSet pixelPage = ComputeGsPagesForRect(
        base, std::max(1u, bw), static_cast<uint8_t>(psm), x, y, x + 1u, y + 1u);

    bool needFlushPending = false;
    if (pending_->active)
    {
        if (pending_->touchedPages.Intersects(pixelPage))
        {
            needFlushPending = true;
        }
        else if (pending_->key.tme != 0u)
        {
            // B1_B2：挂起批次正在采样的纹理/CLUT 页若被 host 写改写，必须先冲刷，
            // 否则 hostVram_ 的新内容可能在旧图元的 GPU 执行阶段被错误采样。
            const GSGlBatchKey &k = pending_->key;
            const uint32_t texW = 1u << std::min<uint32_t>(k.tw, 10u);
            const uint32_t texH = 1u << std::min<uint32_t>(k.th, 10u);
            const GSGlPageSet pendingTexPages = ComputeGsPagesForRect(
                k.tbp0, std::max<uint32_t>(1u, k.tbw), k.tpsm,
                0u, 0u, texW, texH);
            if (pendingTexPages.Intersects(pixelPage))
            {
                needFlushPending = true;
            }
            else if (k.tpsm == GS_PSM_T8 || k.tpsm == GS_PSM_T4 ||
                     k.tpsm == GS_PSM_T8H || k.tpsm == GS_PSM_T4HL || k.tpsm == GS_PSM_T4HH)
            {
                GSTex0Reg tmpTex0{};
                tmpTex0.cbp = k.cbp;
                tmpTex0.csm = k.csm;
                if (ComputeClutSourcePages(tmpTex0).Intersects(pixelPage))
                {
                    needFlushPending = true;
                }
            }
        }
    }

    if (needFlushPending)
    {
        FlushPendingLocked();
        if (IsFallbackOnlyLocked())
        {
            cpu_->WriteVram(psm, base, bw, x, y, value);
            return;
        }
    }

    if (vram_->HasGpuDirtyOverlap(pixelPage))
    {
        GSGlScopedMakeCurrent guard(*ctx_);
        if (guard.IsBound())
        {
            vram_->PullGpuPagesToHost(pixelPage);
        }
        else
        {
            OnDeviceLostLocked("WriteVram PullGpuPagesToHost MakeCurrent failed");
            cpu_->WriteVram(psm, base, bw, x, y, value);
            return;
        }
    }

    cpu_->WriteVram(psm, base, bw, x, y, value);
    // 严格按精确单页标脏，绝不整行/整帧标脏
    vram_->MarkHostDirtyPages(pixelPage);
    ++vramWriteEpoch_;
}

// -----------------------------------------------------------------------------
// 15. SnapshotVram (const)
// -----------------------------------------------------------------------------
void GSGlHwBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);

    // 与 Present 仅局部读回显示矩形不同，SnapshotVram 要求完整 4 MiB VRAM 一致：
    // 先冲刷待批，再将所有含 GPU 脏页的 RT 经 fence resolve 回 hostVram_。
    if (!IsFallbackOnlyLocked())
    {
        FlushPendingLocked();
        if (!IsFallbackOnlyLocked())
        {
            GSGlScopedMakeCurrent guard(*ctx_);
            if (guard.IsBound())
            {
                vram_->PullAllGpuDirtyToHost();
            }
        }
    }

    cpu_->SnapshotVram(out);
}

// -----------------------------------------------------------------------------
// 16. GetTransferSnapshot (const)
// -----------------------------------------------------------------------------
GSTransferSnapshot GSGlHwBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    return cpu_->GetTransferSnapshot();
}

// -----------------------------------------------------------------------------
// 非虚公有辅助方法
// -----------------------------------------------------------------------------
bool GSGlHwBackend::IsHardwareActive() const noexcept
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    return !IsFallbackOnlyLocked();
}

bool GSGlHwBackend::IsDeviceLost() const noexcept
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    return deviceLost_;
}

uint32_t GSGlHwBackend::GetActiveGlVersionPacked() const noexcept
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    return activeGlVersionPacked_;
}

GSGlPathMode GSGlHwBackend::GetActivePathMode() const noexcept
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    return activePathMode_;
}

const GSGlConfig &GSGlHwBackend::GetConfig() const noexcept
{
    return cfg_;
}

GSGlDiagnosticsSnapshot GSGlHwBackend::GetDiagnosticsSnapshot() const
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    GSGlDiagnosticsSnapshot snap = diag_;
    if (vram_)
    {
        const GSGlVramStats &vs = vram_->Stats();
        snap.pboReadbackCount = vs.pboReadbacks;
        snap.pboSyncWaitCount = vs.pboSyncWaits;
        snap.vramUploadBytes = vs.hostToGpuBytes;
        snap.vramReadbackBytes = vs.gpuToHostBytes;
    }
    return snap;
}

void GSGlHwBackend::ResetDiagnostics()
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    diag_ = GSGlDiagnosticsSnapshot{};
    if (vram_)
    {
        vram_->ResetStats();
    }
    if (ring_)
    {
        ring_->ResetStats();
    }
    if (pending_)
    {
        pending_->stats = GSGlBatchStats{};
    }
}

void GSGlHwBackend::SetCpuRasterThreads(uint32_t threads)
{
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    // 若仓库 GSCpuBackend 暴露线程数设置接口，在此透传；默认保持无副作用安全调用
    (void)threads;
}

void GSGlHwBackend::SetDisplayRegisters(const GSRegisters *regs) noexcept
{
    // 本后端经 GSPresentationRequest 取得显示源帧，不持有 GSRegisters 指针；
    // 保留与 CPU/DX11 后端一致的前端绑定入口，当前无额外副作用。
    (void)regs;
}

// -----------------------------------------------------------------------------
// 工厂入口：env PS2X_GS_BACKEND=cpu|dx11|gl（别名 PS2X_GS_GL=1 / PS2X_GL=1）
// 默认 OFF（未设置时返回 GSCpuBackend）；GL 初始化失败时 GSGlHwBackend 内部粘性回退 cpu_
// -----------------------------------------------------------------------------
bool ShouldSelectGSGlHwBackendFromEnv()
{
    const std::string backend = ReadEnvLower("PS2X_GS_BACKEND");
    if (!backend.empty())
    {
        return (backend == "gl" || backend == "opengl");
    }
    const std::string alias1 = ReadEnvLower("PS2X_GS_GL");
    if (alias1 == "1" || alias1 == "true" || alias1 == "on")
    {
        return true;
    }
    const std::string alias2 = ReadEnvLower("PS2X_GL");
    if (alias2 == "1" || alias2 == "true" || alias2 == "on")
    {
        return true;
    }
    return false;
}

std::unique_ptr<GSRasterBackend> CreateGSGlHwBackendFromEnv()
{
    if (!ShouldSelectGSGlHwBackendFromEnv())
    {
        return std::make_unique<GSCpuBackend>();
    }
    return std::make_unique<GSGlHwBackend>(LoadGSGlConfigFromEnv());
}