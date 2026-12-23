#include "gs_gl_vram.h"

#include <algorithm>
#include <cstring>
#include "runtime/gs/ps2_gs_memory.h"

namespace
{
constexpr GSGlEnum kGlRed = 0x1903u;
constexpr GSGlEnum kGlR8 = 0x8229u;
constexpr GSGlEnum kGlDepthComponent = 0x1902u;
constexpr GSGlEnum kGlDepthComponent32F = 0x8CACu;
constexpr GSGlEnum kGlDepthAttachment = 0x8D00u;
constexpr GSGlEnum kGlTextureMinFilter = 0x2801u;
constexpr GSGlEnum kGlTextureMagFilter = 0x2800u;
constexpr GSGlEnum kGlTextureWrapS = 0x2802u;
constexpr GSGlEnum kGlTextureWrapT = 0x2803u;
constexpr GSGlInt kGlNearest = 0x2600;
constexpr GSGlInt kGlLinear = 0x2601;
constexpr GSGlInt kGlClampToEdge = 0x812F;
constexpr GSGlEnum kGlUnpackAlignment = 0x0CF5u;
constexpr GSGlEnum kGlPackAlignment = 0x0D05u;
constexpr GSGlEnum kGlWriteOnly = 0x88B9u;
constexpr GSGlEnum kGlTexture1 = 0x84C1u;
constexpr GSGlEnum kGlTexture2 = 0x84C2u;
constexpr GSGlUint64 kSyncWaitTimeoutNs = 500000000ull; // 500ms 防永久挂死上限

bool IsPalettedPsm(uint8_t psm) noexcept
{
    return psm == GS_PSM_T8 || psm == GS_PSM_T4 || psm == GS_PSM_T8H ||
           psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
}

uint32_t ClampedTexDim(uint8_t shift) noexcept
{
    const uint32_t s = std::min<uint32_t>(shift, 10u);
    return 1u << s;
}

uint32_t AlignUp(uint32_t v, uint32_t align) noexcept
{
    return (v + align - 1u) & ~(align - 1u);
}

// 16-bit PS2 RGBA5551 -> RGBA8888（依据 GSTexaReg ta0/ta1/aem 计算 Alpha）
void ExpandCt16ToRgba8(uint16_t raw, const GSTexaReg &texa, uint8_t out[4]) noexcept
{
    const uint8_t r = static_cast<uint8_t>((raw & 0x1Fu) << 3u);
    const uint8_t g = static_cast<uint8_t>(((raw >> 5u) & 0x1Fu) << 3u);
    const uint8_t b = static_cast<uint8_t>(((raw >> 10u) & 0x1Fu) << 3u);
    const bool aBit = ((raw >> 15u) & 0x1u) != 0u;

    uint8_t a = aBit ? texa.ta1 : texa.ta0;
    if (texa.aem && r == 0u && g == 0u && b == 0u)
    {
        a = 0u;
    }

    out[0] = r;
    out[1] = g;
    out[2] = b;
    out[3] = a;
}

uint16_t PackRgba8ToCt16(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept
{
    const uint16_t r5 = static_cast<uint16_t>((r >> 3u) & 0x1Fu);
    const uint16_t g5 = static_cast<uint16_t>((g >> 3u) & 0x1Fu);
    const uint16_t b5 = static_cast<uint16_t>((b >> 3u) & 0x1Fu);
    const uint16_t a1 = (a >= 0x80u) ? 1u : 0u;
    return static_cast<uint16_t>(r5 | (g5 << 5u) | (b5 << 10u) | (a1 << 15u));
}

// 基础块线性字节偏移（注意：完整 PS2 块内列/像素 swizzle LUT 需与仓库 GSCpuBackend 逐位核对，见风险节）
uint32_t LinearWordAddr32(uint32_t baseBlocks, uint32_t bwUnits, uint32_t x, uint32_t y) noexcept
{
    const uint32_t stridePx = std::max(1u, bwUnits) * 64u;
    const uint32_t baseBytes = (baseBlocks * 256u) & (kGsVramSizeBytes - 1u);
    const uint32_t byteOff = (baseBytes + (y * stridePx + x) * 4u) & (kGsVramSizeBytes - 1u);
    return byteOff;
}

uint32_t LinearWordAddr16(uint32_t baseBlocks, uint32_t bwUnits, uint32_t x, uint32_t y) noexcept
{
    const uint32_t stridePx = std::max(1u, bwUnits) * 64u;
    const uint32_t baseBytes = (baseBlocks * 256u) & (kGsVramSizeBytes - 1u);
    const uint32_t byteOff = (baseBytes + (y * stridePx + x) * 2u) & (kGsVramSizeBytes - 1u);
    return byteOff;
}

uint32_t LinearByteAddr8(uint32_t baseBlocks, uint32_t bwUnits, uint32_t x, uint32_t y) noexcept
{
    const uint32_t stridePx = std::max(1u, bwUnits) * 64u;
    const uint32_t baseBytes = (baseBlocks * 256u) & (kGsVramSizeBytes - 1u);
    return (baseBytes + y * stridePx + x) & (kGsVramSizeBytes - 1u);
}
} // namespace

GSGlVram::~GSGlVram()
{
    Shutdown();
}

bool GSGlVram::Initialize(GSGlDevice &device, const GSGlConfig &config, uint8_t *hostVram, uint32_t vramSize)
{
    Shutdown();

    if (!device.IsReady() || hostVram == nullptr || vramSize < kGsVramSizeBytes)
    {
        return false;
    }

    device_ = &device;
    hostVram_ = hostVram;
    vramSize_ = kGsVramSizeBytes;
    enablePboReadback_ = config.enablePboReadback;
    enableFullRtHostSync_ = config.enableFullRtHostSync;

    // 写回路径分级：ImageStore 仅在显式请求 Image43 且设备支持 GL 4.2+ imageLoadStore 时启用
    if (config.requestedPath == GSGlPathMode::Image43 && device_->Caps().hasImageLoadStore)
    {
        writeMode_ = GSGlWriteMode::ImageStore;
    }
    else
    {
        writeMode_ = GSGlWriteMode::FboBlit;
    }

    GSGlScopedMakeCurrent guard(*device_);
    if (!guard.IsBound())
    {
        Shutdown();
        return false;
    }

    const GSGlProcs &gl = device_->Procs();

    // 1) 创建 4 MiB VRAM GL_TEXTURE_BUFFER（GL_R32UI）
    gl.GenBuffers(1, &vramBuf_);
    gl.GenTextures(1, &vramTbo_);
    if (vramBuf_ == 0u || vramTbo_ == 0u)
    {
        Shutdown();
        return false;
    }

    gl.BindBuffer(gs_gl_const::kTextureBuffer, vramBuf_);
    gl.BufferData(gs_gl_const::kTextureBuffer, static_cast<GSGlSizeiptr>(vramSize_), hostVram_, gs_gl_const::kDynamicDraw);
    gl.BindTexture(gs_gl_const::kTextureBuffer, vramTbo_);
    gl.TexBuffer(gs_gl_const::kTextureBuffer, gs_gl_const::kR32Ui, vramBuf_);
    gl.BindTexture(gs_gl_const::kTextureBuffer, 0u);
    gl.BindBuffer(gs_gl_const::kTextureBuffer, 0u);

    // 2) 创建 256x1 RGBA8 CLUT 纹理槽
    gl.GenTextures(1, &clutTex_);
    if (clutTex_ == 0u)
    {
        Shutdown();
        return false;
    }
    clutShadow_.fill(0u);
    gl.BindTexture(gs_gl_const::kTexture2D, clutTex_);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMinFilter, kGlNearest);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMagFilter, kGlNearest);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapS, kGlClampToEdge);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapT, kGlClampToEdge);
    gl.TexImage2D(gs_gl_const::kTexture2D, 0, static_cast<GSGlInt>(gs_gl_const::kRgba8),
                  256, 1, 0, gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, clutShadow_.data());
    gl.BindTexture(gs_gl_const::kTexture2D, 0u);

    // 3) 创建同步 staging PBO 与双 PBO 异步 Present 槽
    gl.GenBuffers(1, &stagingReadbackPbo_);
    for (PresentPboSlot &slot : presentPbos_)
    {
        gl.GenBuffers(1, &slot.pbo);
        slot.capacityBytes = 0u;
        slot.width = 0u;
        slot.height = 0u;
        slot.fence = nullptr;
        slot.inFlight = false;
    }

    hostNewer_.SetAll();
    gpuNewer_.Clear();
    clutDirty_ = true;
    clutEpoch_ = 1u;
    hostWriteEpoch_ = 1u;
    pageWriteEpoch_.fill(1u);
    texFlushEpoch_ = 0u;
    presentWriteSlot_ = 0u;

    if (device_->CheckAndHandleContextLoss())
    {
        Shutdown();
        return false;
    }
    return true;
}

void GSGlVram::Shutdown() noexcept
{
    if (device_ != nullptr && !device_->IsDeviceLost())
    {
        GSGlScopedMakeCurrent guard(*device_);
        if (guard.IsBound())
        {
            const GSGlProcs &gl = device_->Procs();
            UnbindTextureAndImageSlots();

            for (auto &kv : rtCache_)
            {
                DestroyRenderTarget(kv.second);
            }
            for (auto &kv : directTexCache_)
            {
                if (kv.second.tex != 0u)
                {
                    gl.DeleteTextures(1, &kv.second.tex);
                }
            }
            for (auto &kv : paletteTexCache_)
            {
                if (kv.second.indexTex != 0u)
                {
                    gl.DeleteTextures(1, &kv.second.indexTex);
                }
            }
            for (PresentPboSlot &slot : presentPbos_)
            {
                if (slot.fence != nullptr && gl.DeleteSync != nullptr)
                {
                    gl.DeleteSync(slot.fence);
                    slot.fence = nullptr;
                }
                if (slot.pbo != 0u)
                {
                    gl.DeleteBuffers(1, &slot.pbo);
                    slot.pbo = 0u;
                }
                slot.inFlight = false;
                slot.capacityBytes = 0u;
            }
            if (stagingReadbackPbo_ != 0u)
            {
                gl.DeleteBuffers(1, &stagingReadbackPbo_);
                stagingReadbackPbo_ = 0u;
            }
            if (clutTex_ != 0u)
            {
                gl.DeleteTextures(1, &clutTex_);
                clutTex_ = 0u;
            }
            if (vramTbo_ != 0u)
            {
                gl.DeleteTextures(1, &vramTbo_);
                vramTbo_ = 0u;
            }
            if (vramBuf_ != 0u)
            {
                gl.DeleteBuffers(1, &vramBuf_);
                vramBuf_ = 0u;
            }
        }
    }

    rtCache_.clear();
    directTexCache_.clear();
    paletteTexCache_.clear();
    hostNewer_.Clear();
    gpuNewer_.Clear();
    device_ = nullptr;
    hostVram_ = nullptr;
    vramSize_ = 0u;
    stagingReadbackCapacity_ = 0u;
}

void GSGlVram::Reset()
{
    if (device_ == nullptr || !device_->IsReady())
    {
        return;
    }

    GSGlScopedMakeCurrent guard(*device_);
    if (!guard.IsBound())
    {
        return;
    }

    const GSGlProcs &gl = device_->Procs();
    UnbindTextureAndImageSlots();

    for (auto &kv : rtCache_)
    {
        DestroyRenderTarget(kv.second);
    }
    rtCache_.clear();

    for (PresentPboSlot &slot : presentPbos_)
    {
        if (slot.fence != nullptr)
        {
            gl.DeleteSync(slot.fence);
            slot.fence = nullptr;
        }
        slot.inFlight = false;
        slot.width = 0u;
        slot.height = 0u;
    }

    hostNewer_.SetAll();
    gpuNewer_.Clear();
    ++hostWriteEpoch_;
    pageWriteEpoch_.fill(hostWriteEpoch_);
    texFlushEpoch_ = hostWriteEpoch_;
    ++clutEpoch_;
    clutDirty_ = true;
    presentWriteSlot_ = 0u;
}

void GSGlVram::StampPageWriteEpochs(const GSGlPageSet &pages, uint64_t epoch) noexcept
{
    for (uint32_t w = 0u; w < pages.words.size(); ++w)
    {
        uint64_t bits = pages.words[w];
        while (bits != 0ull)
        {
#ifdef _MSC_VER
            unsigned long bit = 0;
            _BitScanForward64(&bit, bits);
            const uint32_t p = (w << 6u) + static_cast<uint32_t>(bit);
#else
            const uint32_t p = (w << 6u) + static_cast<uint32_t>(__builtin_ctzll(bits));
#endif
            pageWriteEpoch_[p] = epoch;
            bits &= (bits - 1ull);
        }
    }
}

uint64_t GSGlVram::MaxPageWriteEpoch(const GSGlPageSet &pages) const noexcept
{
    uint64_t maxEp = texFlushEpoch_;
    for (uint32_t w = 0u; w < pages.words.size(); ++w)
    {
        uint64_t bits = pages.words[w];
        while (bits != 0ull)
        {
#ifdef _MSC_VER
            unsigned long bit = 0;
            _BitScanForward64(&bit, bits);
            const uint32_t p = (w << 6u) + static_cast<uint32_t>(bit);
#else
            const uint32_t p = (w << 6u) + static_cast<uint32_t>(__builtin_ctzll(bits));
#endif
            if (pageWriteEpoch_[p] > maxEp)
            {
                maxEp = pageWriteEpoch_[p];
            }
            bits &= (bits - 1ull);
        }
    }
    return maxEp;
}

void GSGlVram::MarkHostDirtyPages(const GSGlPageSet &pages) noexcept
{
    if (!pages.Any())
    {
        return;
    }
    hostNewer_.UnionWith(pages);
    gpuNewer_.Subtract(pages);
    ++hostWriteEpoch_;
    StampPageWriteEpochs(pages, hostWriteEpoch_); // 独立记录每页写序号，不受 hostNewer_ 清理影响
}

void GSGlVram::MarkHostDirtyAll() noexcept
{
    hostNewer_.SetAll();
    gpuNewer_.Clear();
    ++hostWriteEpoch_;
    pageWriteEpoch_.fill(hostWriteEpoch_);
}

void GSGlVram::MarkRtDirtyRect(GSGlRenderTarget &rt, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) noexcept
{
    if (x1 <= x0 || y1 <= y0)
    {
        return;
    }
    const uint32_t cx0 = std::min(x0, rt.width);
    const uint32_t cy0 = std::min(y0, rt.height);
    const uint32_t cx1 = std::min(x1, rt.width);
    const uint32_t cy1 = std::min(y1, rt.height);
    if (cx1 <= cx0 || cy1 <= cy0)
    {
        return;
    }

    const GSGlPageSet rectPages = ComputeGsPagesForRect(rt.key.fbp * 32u, rt.key.fbw, rt.key.psm, cx0, cy0, cx1, cy1);
    if (!rt.rtDirtyPages.Any())
    {
        rt.dirtyMinX = cx0;
        rt.dirtyMinY = cy0;
        rt.dirtyMaxX = cx1;
        rt.dirtyMaxY = cy1;
    }
    else
    {
        rt.dirtyMinX = std::min(rt.dirtyMinX, cx0);
        rt.dirtyMinY = std::min(rt.dirtyMinY, cy0);
        rt.dirtyMaxX = std::max(rt.dirtyMaxX, cx1);
        rt.dirtyMaxY = std::max(rt.dirtyMaxY, cy1);
    }

    rt.rtDirtyPages.UnionWith(rectPages);
    gpuNewer_.UnionWith(rectPages);
    hostNewer_.Subtract(rectPages);
}

void GSGlVram::OnTextureFlush() noexcept
{
    // TEXFLUSH 绝不当 no-op：推进 epoch，强迫下次纹理采样重新检查 RT 写后读与直接/调色板缓存有效性
    ++hostWriteEpoch_;
    texFlushEpoch_ = hostWriteEpoch_;
}

void GSGlVram::UpdateClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut, const uint32_t *rgba256)
{
    (void)texclut;
    activeClutSlot_ = tex0.csa;
    if (rgba256 != nullptr)
    {
        std::memcpy(clutShadow_.data(), rgba256, clutShadow_.size() * sizeof(uint32_t));
    }
    clutDirty_ = true;
    ++clutEpoch_;
}

GSGlRenderTarget *GSGlVram::AcquireRenderTarget(const GSFrameReg &frame, uint32_t minHeight)
{
    if (device_ == nullptr || !device_->IsReady())
    {
        return nullptr;
    }

    const uint32_t rtWidth = std::max(64u, std::max(1u, frame.fbw) * 64u);
    const uint32_t rtHeight = std::clamp(AlignUp(std::max(32u, minHeight), 32u), 32u, 1024u);
    const GSGlRtKey key{frame.fbp, std::max(1u, frame.fbw), frame.psm};

    auto it = rtCache_.find(key);
    if (it != rtCache_.end())
    {
        GSGlRenderTarget &existing = it->second;
        existing.lastUsedTick = ++useTick_;
        if (existing.height >= rtHeight)
        {
            return &existing;
        }
        // 高度扩容前先将已有脏页同步回 host，避免丢失内容
        ResolveRenderTargetToHost(existing);
        DestroyRenderTarget(existing);
        rtCache_.erase(it);
    }

    EvictOldestRenderTargetIfNeeded();

    const GSGlProcs &gl = device_->Procs();
    GSGlRenderTarget rt{};
    rt.key = key;
    rt.width = rtWidth;
    rt.height = rtHeight;
    rt.lastUsedTick = ++useTick_;

    gl.GenFramebuffers(1, &rt.fbo);
    gl.GenTextures(1, &rt.colorTex);
    if (rt.fbo == 0u || rt.colorTex == 0u)
    {
        DestroyRenderTarget(rt);
        return nullptr;
    }

    gl.BindTexture(gs_gl_const::kTexture2D, rt.colorTex);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMinFilter, kGlNearest);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMagFilter, kGlNearest);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapS, kGlClampToEdge);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapT, kGlClampToEdge);
    gl.TexImage2D(gs_gl_const::kTexture2D, 0, static_cast<GSGlInt>(gs_gl_const::kRgba8),
                  static_cast<GSGlSizei>(rt.width), static_cast<GSGlSizei>(rt.height), 0,
                  gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, nullptr);
    gl.BindTexture(gs_gl_const::kTexture2D, 0u);

    gl.BindFramebuffer(gs_gl_const::kFramebuffer, rt.fbo);
    gl.FramebufferTexture2D(gs_gl_const::kFramebuffer, gs_gl_const::kColorAttachment0,
                            gs_gl_const::kTexture2D, rt.colorTex, 0);
    const GSGlEnum status = gl.CheckFramebufferStatus(gs_gl_const::kFramebuffer);
    gl.BindFramebuffer(gs_gl_const::kFramebuffer, 0u);

    if (status != gs_gl_const::kFramebufferComplete)
    {
        DestroyRenderTarget(rt);
        return nullptr;
    }

    auto [insertedIt, ok] = rtCache_.emplace(key, rt);
    return ok ? &insertedIt->second : nullptr;
}

bool GSGlVram::AttachDepthForZbp(GSGlRenderTarget &rt, uint32_t zbp, uint8_t zpsm)
{
    const GSGlProcs &gl = device_->Procs();

    // 1) 已知 ZBP：直接重新 FramebufferTexture2D，零新分配
    for (uint32_t i = 0; i < GSGlRenderTarget::kMaxDepthSlots; ++i)
    {
        GSGlDepthSlot &slot = rt.depthSlots[i];
        if (slot.valid && slot.zbp == zbp && slot.zpsm == zpsm && slot.depthTex != 0u &&
            slot.width == rt.width && slot.height == rt.height)
        {
            slot.lastUsedTick = ++useTick_;
            if (rt.activeDepthSlot != i)
            {
                gl.FramebufferTexture2D(gs_gl_const::kFramebuffer, kGlDepthAttachment,
                                        gs_gl_const::kTexture2D, slot.depthTex, 0);
                rt.activeDepthSlot = i;
            }
            return true;
        }
    }

    // 2) 空闲槽分配新深度纹理
    uint32_t targetSlot = GSGlRenderTarget::kMaxDepthSlots;
    for (uint32_t i = 0; i < GSGlRenderTarget::kMaxDepthSlots; ++i)
    {
        if (!rt.depthSlots[i].valid)
        {
            targetSlot = i;
            break;
        }
    }

    // 3) 超过 4 份深度纹理：复用最久未用槽并累加复用计数（对照 R2-17）
    if (targetSlot == GSGlRenderTarget::kMaxDepthSlots)
    {
        uint64_t oldestTick = ~0ull;
        targetSlot = 0u;
        for (uint32_t i = 0; i < GSGlRenderTarget::kMaxDepthSlots; ++i)
        {
            if (rt.depthSlots[i].lastUsedTick < oldestTick)
            {
                oldestTick = rt.depthSlots[i].lastUsedTick;
                targetSlot = i;
            }
        }
        ++rt.depthSlotReuseCount;
        ++stats_.depthSlotReuses;
    }

    GSGlDepthSlot &slot = rt.depthSlots[targetSlot];
    const bool sizeMismatch = (slot.depthTex != 0u) &&
                              (slot.width != rt.width || slot.height != rt.height);
    if (sizeMismatch)
    {
        // 复用槽尺寸与当前 RT 不符：先删除旧深度纹理，重建后避免旧尺寸深度残留
        gl.DeleteTextures(1, &slot.depthTex);
        slot.depthTex = 0u;
    }
    if (slot.depthTex == 0u)
    {
        gl.GenTextures(1, &slot.depthTex);
        if (slot.depthTex == 0u)
        {
            return false;
        }
        gl.BindTexture(gs_gl_const::kTexture2D, slot.depthTex);
        gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMinFilter, kGlNearest);
        gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMagFilter, kGlNearest);
        gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapS, kGlClampToEdge);
        gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapT, kGlClampToEdge);
        gl.TexImage2D(gs_gl_const::kTexture2D, 0, static_cast<GSGlInt>(kGlDepthComponent32F),
                      static_cast<GSGlSizei>(rt.width), static_cast<GSGlSizei>(rt.height), 0,
                      kGlDepthComponent, gs_gl_const::kFloat, nullptr);
        gl.BindTexture(gs_gl_const::kTexture2D, 0u);
        slot.width = rt.width;
        slot.height = rt.height;
    }

    slot.zbp = zbp;
    slot.zpsm = zpsm;
    slot.valid = true;
    slot.lastUsedTick = ++useTick_;

    gl.FramebufferTexture2D(gs_gl_const::kFramebuffer, kGlDepthAttachment,
                            gs_gl_const::kTexture2D, slot.depthTex, 0);
    rt.activeDepthSlot = targetSlot;
    return true;
}

bool GSGlVram::BindRenderTargetForDraw(GSGlRenderTarget &rt, const GSZbufReg *optionalZbuf)
{
    if (device_ == nullptr || !device_->IsReady())
    {
        return false;
    }

    const GSGlProcs &gl = device_->Procs();
    // 禁止同一资源同时绑 SRV 与 UAV/RTV：先解绑纹理与 image 槽
    UnbindTextureAndImageSlots();

    SyncHostDirtyToRenderTarget(rt);

    gl.BindFramebuffer(gs_gl_const::kFramebuffer, rt.fbo);
    if (optionalZbuf != nullptr)
    {
        if (!AttachDepthForZbp(rt, optionalZbuf->zbp, optionalZbuf->psm))
        {
            return false;
        }
    }
    else if (rt.activeDepthSlot != 0xFFFFFFFFu)
    {
        gl.FramebufferTexture2D(gs_gl_const::kFramebuffer, kGlDepthAttachment, gs_gl_const::kTexture2D, 0u, 0);
        rt.activeDepthSlot = 0xFFFFFFFFu;
    }

    return gl.CheckFramebufferStatus(gs_gl_const::kFramebuffer) == gs_gl_const::kFramebufferComplete;
}

bool GSGlVram::ResolveAndBindTexture(const GSTex0Reg &tex0,
                                     const GSTexaReg &texa,
                                     bool linearFilter,
                                     const GSGlRenderTarget *currentlyBoundDrawRt,
                                     GSGlResolvedTexture &outResolved)
{
    if (device_ == nullptr || !device_->IsReady())
    {
        return false;
    }

    const GSGlProcs &gl = device_->Procs();
    const uint32_t texW = ClampedTexDim(tex0.tw);
    const uint32_t texH = ClampedTexDim(tex0.th);
    const GSGlPageSet texPages = ComputeGsPagesForRect(tex0.tbp0, std::max<uint32_t>(1u, tex0.tbw),
                                                       tex0.psm, 0u, 0u, texW, texH);

    outResolved = GSGlResolvedTexture{};
    outResolved.clutEpoch = clutEpoch_;
    outResolved.clutSlot = activeClutSlot_;
    outResolved.width = texW;
    outResolved.height = texH;

    // 路径 3 & 4：检查是否命中活跃 RT 的脏页（同格式为渲染目标采样，跨格式为重解释）
    GSGlRenderTarget *overlappingRt = nullptr;
    for (auto &kv : rtCache_)
    {
        if (kv.second.rtDirtyPages.Intersects(texPages))
        {
            overlappingRt = &kv.second;
            break;
        }
    }

    if (overlappingRt != nullptr)
    {
        const bool exactRtMatch = (tex0.tbp0 == overlappingRt->key.fbp * 32u) &&
                                  (tex0.psm == overlappingRt->key.psm) &&
                                  (std::max<uint32_t>(1u, tex0.tbw) == overlappingRt->key.fbw);
        if (exactRtMatch)
        {
            // B3：先把 host 脏页同步回 RT 纹理，避免自采时读到未回写的旧像素
            SyncHostDirtyToRenderTarget(*overlappingRt);
            // 路径 3：直接采样 RT 纹理；若正在写入同一 RT，有 TextureBarrier 则插屏障，否则 blit 到隔离副本
            GSGlUint sampleTex = overlappingRt->colorTex;
            if (overlappingRt == currentlyBoundDrawRt)
            {
                if (device_->Caps().hasTextureBarrier && gl.TextureBarrier != nullptr)
                {
                    gl.TextureBarrier();
                    outResolved.needsTextureBarrier = true;
                }
                else
                {
                    if (overlappingRt->selfSampleCopyTex == 0u)
                    {
                        gl.GenTextures(1, &overlappingRt->selfSampleCopyTex);
                        gl.BindTexture(gs_gl_const::kTexture2D, overlappingRt->selfSampleCopyTex);
                        gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMinFilter, kGlNearest);
                        gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMagFilter, kGlNearest);
                        gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapS, kGlClampToEdge);
                        gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapT, kGlClampToEdge);
                        gl.TexImage2D(gs_gl_const::kTexture2D, 0, static_cast<GSGlInt>(gs_gl_const::kRgba8),
                                      static_cast<GSGlSizei>(overlappingRt->width),
                                      static_cast<GSGlSizei>(overlappingRt->height), 0,
                                      gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, nullptr);
                    }
                    GSGlUint copyFbo = 0u;
                    gl.GenFramebuffers(1, &copyFbo);
                    gl.BindFramebuffer(gs_gl_const::kReadFramebuffer, overlappingRt->fbo);
                    gl.BindFramebuffer(gs_gl_const::kDrawFramebuffer, copyFbo);
                    gl.FramebufferTexture2D(gs_gl_const::kDrawFramebuffer, gs_gl_const::kColorAttachment0,
                                            gs_gl_const::kTexture2D, overlappingRt->selfSampleCopyTex, 0);
                    gl.BlitFramebuffer(0, 0, static_cast<GSGlInt>(overlappingRt->width),
                                       static_cast<GSGlInt>(overlappingRt->height),
                                       0, 0, static_cast<GSGlInt>(overlappingRt->width),
                                       static_cast<GSGlInt>(overlappingRt->height),
                                       gs_gl_const::kColorBufferBit, kGlNearest);
                    gl.BindFramebuffer(gs_gl_const::kFramebuffer, currentlyBoundDrawRt->fbo);
                    gl.DeleteFramebuffers(1, &copyFbo);
                    sampleTex = overlappingRt->selfSampleCopyTex;
                }
            }

            gl.ActiveTexture(gs_gl_const::kTexture0);
            gl.BindTexture(gs_gl_const::kTexture2D, sampleTex);
            const GSGlInt filter = linearFilter ? kGlLinear : kGlNearest;
            gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMinFilter, filter);
            gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMagFilter, filter);

            outResolved.pathKind = GSGlTexPathKind::RenderTargetSample;
            outResolved.unit0Tex = sampleTex;
            ++stats_.rtSampleBinds;
            return true;
        }

        // 路径 4：重解释（地址映射 + 位重组）——先经 fence 将重叠 RT 脏页 resolve 回 hostVram_
        ResolveRenderTargetToHost(*overlappingRt);
        ++stats_.reinterpretResolves;
        outResolved.pathKind = GSGlTexPathKind::Reinterpret;
    }

    // 路径 2：调色板纹理（索引存 R8，CLUT 存 256x1 RGBA8 挂 t1；CLUT 变化不重解码 R8）
    if (IsPalettedPsm(tex0.psm))
    {
        const GSGlPaletteTexKey key{tex0.tbp0, tex0.tbw, tex0.psm, tex0.tw, tex0.th};
        PaletteTexEntry &entry = paletteTexCache_[key];
        const uint64_t requiredEpoch = MaxPageWriteEpoch(texPages);
        const bool needUpload = (entry.indexTex == 0u) || (entry.uploadedEpoch < requiredEpoch);
        if (entry.indexTex == 0u)
        {
            gl.GenTextures(1, &entry.indexTex);
            entry.width = texW;
            entry.height = texH;
            entry.coveredPages = texPages;
        }

        if (needUpload)
        {
            DecodePalettedRectToR8(tex0, texW, texH, scratchR8_);
            gl.PixelStorei(kGlUnpackAlignment, 1);
            gl.ActiveTexture(gs_gl_const::kTexture0);
            gl.BindTexture(gs_gl_const::kTexture2D, entry.indexTex);
            gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMinFilter, kGlNearest);
            gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMagFilter, kGlNearest);
            gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapS, kGlClampToEdge);
            gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapT, kGlClampToEdge);
            gl.TexImage2D(gs_gl_const::kTexture2D, 0, static_cast<GSGlInt>(kGlR8),
                          static_cast<GSGlSizei>(texW), static_cast<GSGlSizei>(texH), 0,
                          kGlRed, gs_gl_const::kUnsignedByte, scratchR8_.data());
            entry.uploadedEpoch = requiredEpoch;
            ++stats_.paletteTexUploads;
            stats_.hostToGpuBytes += scratchR8_.size();
        }
        else
        {
            gl.ActiveTexture(gs_gl_const::kTexture0);
            gl.BindTexture(gs_gl_const::kTexture2D, entry.indexTex);
        }

        // 同步 CLUT 纹理槽到 t1
        gl.ActiveTexture(kGlTexture1);
        gl.BindTexture(gs_gl_const::kTexture2D, clutTex_);
        if (clutDirty_)
        {
            gl.TexSubImage2D(gs_gl_const::kTexture2D, 0, 0, 0, 256, 1,
                             gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, clutShadow_.data());
            clutDirty_ = false;
            ++stats_.clutUploads;
            stats_.hostToGpuBytes += 256u * 4u;
        }

        if (outResolved.pathKind != GSGlTexPathKind::Reinterpret)
        {
            outResolved.pathKind = GSGlTexPathKind::Paletted;
        }
        outResolved.unit0Tex = entry.indexTex;
        outResolved.unit1ClutTex = clutTex_;
        return true;
    }

    // 路径 1：直接色纹理（CT32/CT24/CT16/CT16S）解码为 RGBA8
    const GSGlDirectTexKey key{tex0.tbp0, tex0.tbw, tex0.psm, tex0.tw, tex0.th,
                               texa.ta0, texa.ta1, static_cast<uint8_t>(texa.aem ? 1u : 0u)};
    DirectTexEntry &entry = directTexCache_[key];
    const uint64_t requiredEpoch = MaxPageWriteEpoch(texPages);
    const bool needUpload = (entry.tex == 0u) || (entry.uploadedEpoch < requiredEpoch);
    if (entry.tex == 0u)
    {
        gl.GenTextures(1, &entry.tex);
        entry.width = texW;
        entry.height = texH;
        entry.coveredPages = texPages;
    }

    gl.ActiveTexture(gs_gl_const::kTexture0);
    gl.BindTexture(gs_gl_const::kTexture2D, entry.tex);
    const GSGlInt filter = linearFilter ? kGlLinear : kGlNearest;
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMinFilter, filter);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureMagFilter, filter);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapS, kGlClampToEdge);
    gl.TexParameteri(gs_gl_const::kTexture2D, kGlTextureWrapT, kGlClampToEdge);

    if (needUpload)
    {
        DecodeDirectRectToRgba8(tex0, texa, texW, texH, scratchRgba_);
        gl.PixelStorei(kGlUnpackAlignment, 4);
        gl.TexImage2D(gs_gl_const::kTexture2D, 0, static_cast<GSGlInt>(gs_gl_const::kRgba8),
                      static_cast<GSGlSizei>(texW), static_cast<GSGlSizei>(texH), 0,
                      gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, scratchRgba_.data());
        entry.uploadedEpoch = requiredEpoch;
        ++stats_.directTexUploads;
        stats_.hostToGpuBytes += scratchRgba_.size();
    }

    if (outResolved.pathKind != GSGlTexPathKind::Reinterpret)
    {
        outResolved.pathKind = GSGlTexPathKind::DirectColor;
    }
    outResolved.unit0Tex = entry.tex;
    return true;
}

void GSGlVram::PushHostDirtyPagesToTbo(const GSGlPageSet &neededPages)
{
    if (device_ == nullptr || !device_->IsReady())
    {
        return;
    }

    const GSGlPageSet toUpload = hostNewer_.Intersection(neededPages);
    if (!toUpload.Any())
    {
        return;
    }

    const GSGlProcs &gl = device_->Procs();
    UnbindTextureAndImageSlots();
    gl.BindBuffer(gs_gl_const::kTextureBuffer, vramBuf_);

    // 按连续脏页区间合并上传，避免空转 512 页
    uint32_t page = 0u;
    while (page < kGsTotalPages)
    {
        if (!toUpload.Test(page))
        {
            ++page;
            continue;
        }
        const uint32_t runStart = page;
        while (page < kGsTotalPages && toUpload.Test(page))
        {
            ++page;
        }
        const uint32_t byteOffset = runStart * kGsPageSizeBytes;
        const uint32_t byteCount = (page - runStart) * kGsPageSizeBytes;
        gl.BufferSubData(gs_gl_const::kTextureBuffer,
                         static_cast<GSGlIntptr>(byteOffset),
                         static_cast<GSGlSizeiptr>(byteCount),
                         hostVram_ + byteOffset);
        stats_.hostToGpuBytes += byteCount;
    }

    gl.BindBuffer(gs_gl_const::kTextureBuffer, 0u);
    hostNewer_.Subtract(toUpload);
}

bool GSGlVram::BindVramForImageStore(GSGlUint imageUnit)
{
    if (device_ == nullptr || !device_->IsReady() || writeMode_ != GSGlWriteMode::ImageStore)
    {
        return false;
    }
    const GSGlProcs &gl = device_->Procs();
    if (gl.BindImageTexture == nullptr || gl.MemoryBarrier == nullptr)
    {
        return false;
    }
    // 严禁同时作为只读 TBO 采样器与可写 image 绑定
    UnbindTextureAndImageSlots();
    gl.BindImageTexture(imageUnit, vramTbo_, 0, 0u, 0, kGlWriteOnly, gs_gl_const::kR32Ui);
    vramImageBoundWrite_ = true;
    return true;
}

void GSGlVram::UnbindTextureAndImageSlots() noexcept
{
    if (device_ == nullptr || device_->IsDeviceLost())
    {
        return;
    }
    const GSGlProcs &gl = device_->Procs();
    if (vramImageBoundWrite_ && gl.BindImageTexture != nullptr)
    {
        gl.BindImageTexture(0u, 0u, 0, 0u, 0, kGlWriteOnly, gs_gl_const::kR32Ui);
        if (gl.MemoryBarrier != nullptr)
        {
            gl.MemoryBarrier(gs_gl_const::kShaderImageAccessBarrierBit | gs_gl_const::kTextureFetchBarrierBit);
        }
        vramImageBoundWrite_ = false;
    }
    if (vramTboBoundRead_)
    {
        gl.ActiveTexture(kGlTexture2);
        gl.BindTexture(gs_gl_const::kTextureBuffer, 0u);
        vramTboBoundRead_ = false;
    }
    gl.ActiveTexture(kGlTexture1);
    gl.BindTexture(gs_gl_const::kTexture2D, 0u);
    gl.ActiveTexture(gs_gl_const::kTexture0);
    gl.BindTexture(gs_gl_const::kTexture2D, 0u);
}

void GSGlVram::PullGpuPagesToHost(const GSGlPageSet &neededPages)
{
    if (device_ == nullptr || !device_->IsReady() || !neededPages.Any())
    {
        return;
    }
    for (auto &kv : rtCache_)
    {
        if (kv.second.rtDirtyPages.Intersects(neededPages))
        {
            ResolveRenderTargetToHost(kv.second);
        }
    }
}

void GSGlVram::PullAllGpuDirtyToHost()
{
    if (device_ == nullptr || !device_->IsReady())
    {
        return;
    }
    for (auto &kv : rtCache_)
    {
        if (kv.second.rtDirtyPages.Any())
        {
            ResolveRenderTargetToHost(kv.second);
        }
    }
}

bool GSGlVram::SubmitAsyncPresentReadback(GSGlRenderTarget &rt, uint32_t width, uint32_t height)
{
    if (device_ == nullptr || !device_->IsReady() || width == 0u || height == 0u)
    {
        return false;
    }

    const GSGlProcs &gl = device_->Procs();
    const uint32_t clampedW = std::min(width, rt.width);
    const uint32_t clampedH = std::min(height, rt.height);
    const uint32_t neededBytes = clampedW * clampedH * 4u;

    PresentPboSlot &slot = presentPbos_[presentWriteSlot_];
    if (slot.fence != nullptr)
    {
        gl.DeleteSync(slot.fence);
        slot.fence = nullptr;
    }

    gl.BindFramebuffer(gs_gl_const::kReadFramebuffer, rt.fbo);
    gl.ReadBuffer(gs_gl_const::kColorAttachment0);
    gl.PixelStorei(kGlPackAlignment, 4);

    gl.BindBuffer(gs_gl_const::kPixelPackBuffer, slot.pbo);
    if (slot.capacityBytes < neededBytes)
    {
        gl.BufferData(gs_gl_const::kPixelPackBuffer, static_cast<GSGlSizeiptr>(neededBytes),
                      nullptr, gs_gl_const::kStreamRead);
        slot.capacityBytes = neededBytes;
    }

    gl.ReadPixels(0, 0, static_cast<GSGlSizei>(clampedW), static_cast<GSGlSizei>(clampedH),
                  gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, nullptr);
    gl.BindBuffer(gs_gl_const::kPixelPackBuffer, 0u);
    gl.BindFramebuffer(gs_gl_const::kReadFramebuffer, 0u);

    slot.width = clampedW;
    slot.height = clampedH;
    slot.sourceFbp = rt.key.fbp;
    slot.fence = gl.FenceSync(gs_gl_const::kSyncGpuCommandsComplete, 0u);
    slot.inFlight = (slot.fence != nullptr);
    gl.Flush();

    presentWriteSlot_ ^= 1u;
    ++stats_.pboReadbacks;
    return slot.inFlight;
}

void GSGlVram::DiscardPendingPresentReadbacks() noexcept
{
    if (device_ == nullptr || device_->IsDeviceLost())
    {
        for (PresentPboSlot &slot : presentPbos_)
        {
            slot.fence = nullptr;
            slot.inFlight = false;
            slot.sourceFbp = 0xFFFFFFFFu;
        }
        return;
    }
    const GSGlProcs &gl = device_->Procs();
    for (PresentPboSlot &slot : presentPbos_)
    {
        if (slot.fence != nullptr && gl.DeleteSync != nullptr)
        {
            gl.DeleteSync(slot.fence);
        }
        slot.fence = nullptr;
        slot.inFlight = false;
        slot.width = 0u;
        slot.height = 0u;
        slot.sourceFbp = 0xFFFFFFFFu;
    }
}

bool GSGlVram::TryHarvestPresentReadback(bool allowBlockingWait,
                                         uint32_t sourceFbp,
                                         uint32_t &outWidth,
                                         uint32_t &outHeight,
                                         std::vector<uint8_t> &outRgbaPixels,
                                         bool *outCrossSourceDiscarded)
{
    if (outCrossSourceDiscarded != nullptr)
    {
        *outCrossSourceDiscarded = false;
    }
    if (device_ == nullptr || !device_->IsReady())
    {
        return false;
    }

    const GSGlProcs &gl = device_->Procs();

    // round6 R6-2：按阻塞/非阻塞分流收割双 PBO 槽。
    // 提交侧：写入 presentWriteSlot_ 后翻转 -> presentWriteSlot_ 是上一帧旧槽（流水 1 帧后最可能就绪），
    //         presentWriteSlot_^1u 是本帧刚提交槽（GPU 尚未完成）。
    // 收割单个槽：非阻塞探 fence；就绪则映射拷贝并清 fence/inFlight。
    auto harvestSlot = [&](PresentPboSlot &slot, bool blocking) -> bool
    {
        if (!slot.inFlight || slot.fence == nullptr)
        {
            return false;
        }
        // B7 + G3：跨源（fbp 已切换）的旧帧读回槽立即销毁 fence 并清槽，防止 fence 泄漏与后续回灌
        if (slot.sourceFbp != sourceFbp)
        {
            gl.DeleteSync(slot.fence);
            slot.fence = nullptr;
            slot.inFlight = false;
            slot.width = 0u;
            slot.height = 0u;
            slot.sourceFbp = 0xFFFFFFFFu;
            if (outCrossSourceDiscarded != nullptr)
            {
                *outCrossSourceDiscarded = true;
            }
            return false;
        }
        GSGlEnum waitRes = gl.ClientWaitSync(slot.fence, 0u, 0ull);
        if (waitRes != gs_gl_const::kAlreadySignaled && waitRes != gs_gl_const::kConditionSatisfied)
        {
            if (!blocking)
            {
                return false;
            }
            ++stats_.pboSyncWaits;
            waitRes = gl.ClientWaitSync(slot.fence, gs_gl_const::kSyncFlushCommandsBit, kSyncWaitTimeoutNs);
            if (waitRes != gs_gl_const::kAlreadySignaled && waitRes != gs_gl_const::kConditionSatisfied)
            {
                return false;
            }
        }

        const uint32_t byteCount = slot.width * slot.height * 4u;
        gl.BindBuffer(gs_gl_const::kPixelPackBuffer, slot.pbo);
        const void *mapped = gl.MapBufferRange(gs_gl_const::kPixelPackBuffer, 0,
                                               static_cast<GSGlSizeiptr>(byteCount), gs_gl_const::kMapReadBit);
        if (mapped == nullptr)
        {
            gl.BindBuffer(gs_gl_const::kPixelPackBuffer, 0u);
            device_->CheckAndHandleContextLoss();
            return false;
        }

        outRgbaPixels.resize(byteCount);
        std::memcpy(outRgbaPixels.data(), mapped, byteCount);
        gl.UnmapBuffer(gs_gl_const::kPixelPackBuffer);
        gl.BindBuffer(gs_gl_const::kPixelPackBuffer, 0u);

        gl.DeleteSync(slot.fence);
        slot.fence = nullptr;
        slot.inFlight = false;

        outWidth = slot.width;
        outHeight = slot.height;
        stats_.gpuToHostBytes += byteCount;
        return true;
    };

    if (allowBlockingWait)
    {
        // 阻塞：收割本帧刚提交槽 ^1u；旧槽若仍在途，释放 fence 清零防泄漏。
        PresentPboSlot &freshSlot = presentPbos_[presentWriteSlot_ ^ 1u];
        PresentPboSlot &staleSlot = presentPbos_[presentWriteSlot_];
        if (staleSlot.inFlight && staleSlot.fence != nullptr)
        {
            gl.DeleteSync(staleSlot.fence);
            staleSlot.fence = nullptr;
            staleSlot.inFlight = false;
            staleSlot.width = 0u;
            staleSlot.height = 0u;
            staleSlot.sourceFbp = 0xFFFFFFFFu;
        }
        return harvestSlot(freshSlot, true);
    }

    // 非阻塞：先收割上一帧旧槽（已完成读回优先回收）；旧槽为空再非阻塞探本帧新槽。
    PresentPboSlot &oldSlot = presentPbos_[presentWriteSlot_];
    if (harvestSlot(oldSlot, false))
    {
        return true;
    }
    PresentPboSlot &newSlot = presentPbos_[presentWriteSlot_ ^ 1u];
    return harvestSlot(newSlot, false);
}

bool GSGlVram::HasGpuDirtyOverlap(const GSGlPageSet &pages) const noexcept
{
    return gpuNewer_.Intersects(pages);
}

bool GSGlVram::HasHostDirtyOverlap(const GSGlPageSet &pages) const noexcept
{
    return hostNewer_.Intersects(pages);
}

void GSGlVram::SyncHostDirtyToRenderTarget(GSGlRenderTarget &rt)
{
    const GSGlPageSet rtPages = ComputeGsPagesForRect(rt.key.fbp * 32u, rt.key.fbw, rt.key.psm,
                                                      0u, 0u, rt.width, rt.height);
    const GSGlPageSet dirty = hostNewer_.Intersection(rtPages);
    if (!dirty.Any())
    {
        return;
    }

    const GSGlProcs &gl = device_->Procs();
    gl.PixelStorei(kGlUnpackAlignment, 4);
    gl.BindTexture(gs_gl_const::kTexture2D, rt.colorTex);

    // 排障开关：仅在显式开启且 RT 无 GPU 脏页时允许整张 RT 上传，避免覆盖前一次 GPU 像素
    if (enableFullRtHostSync_ && !rt.rtDirtyPages.Any())
    {
        DecodeHostVramRectToRgba8(rt, 0u, 0u, rt.width, rt.height, scratchRgba_);
        gl.TexSubImage2D(gs_gl_const::kTexture2D, 0, 0, 0,
                         static_cast<GSGlSizei>(rt.width), static_cast<GSGlSizei>(rt.height),
                         gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, scratchRgba_.data());
        stats_.hostToGpuBytes += scratchRgba_.size();
    }
    else
    {
        // B3：仅按命中的 8KB 页子矩形上传，严格保护同 RT 上其他页的 GPU 绘制像素
        const GSGlPageGeom geom = GetGsPageGeom(rt.key.psm);
        const uint32_t stridePx = std::max(1u, rt.key.fbw) * 64u;
        const uint32_t pagesPerRow = std::max(1u, (stridePx + geom.pageWidthPx - 1u) / geom.pageWidthPx);
        const uint32_t basePage = rt.key.fbp & (kGsTotalPages - 1u);
        const uint32_t numPx = (rt.width + geom.pageWidthPx - 1u) / geom.pageWidthPx;
        const uint32_t numPy = (rt.height + geom.pageHeightPx - 1u) / geom.pageHeightPx;

        for (uint32_t py = 0u; py < numPy; ++py)
        {
            const uint32_t y0 = py * geom.pageHeightPx;
            const uint32_t y1 = std::min(rt.height, y0 + geom.pageHeightPx);
            const uint32_t rowBase = basePage + py * pagesPerRow;
            for (uint32_t px = 0u; px < numPx; ++px)
            {
                const uint32_t pageIdx = (rowBase + px) & (kGsTotalPages - 1u);
                if (!dirty.Test(pageIdx))
                {
                    continue;
                }
                const uint32_t x0 = px * geom.pageWidthPx;
                const uint32_t x1 = std::min(rt.width, x0 + geom.pageWidthPx);
                const uint32_t pw = x1 - x0;
                const uint32_t ph = y1 - y0;
                DecodeHostVramRectToRgba8(rt, x0, y0, pw, ph, scratchRgba_);
                gl.TexSubImage2D(gs_gl_const::kTexture2D, 0,
                                 static_cast<GSGlInt>(x0), static_cast<GSGlInt>(y0),
                                 static_cast<GSGlSizei>(pw), static_cast<GSGlSizei>(ph),
                                 gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, scratchRgba_.data());
                stats_.hostToGpuBytes += scratchRgba_.size();
            }
        }
    }

    gl.BindTexture(gs_gl_const::kTexture2D, 0u);
    hostNewer_.Subtract(dirty);
}

void GSGlVram::ResolveRenderTargetToHost(GSGlRenderTarget &rt)
{
    if (!rt.rtDirtyPages.Any() || device_ == nullptr || !device_->IsReady())
    {
        return;
    }

    const GSGlProcs &gl = device_->Procs();
    const uint32_t x0 = rt.dirtyMinX;
    const uint32_t y0 = rt.dirtyMinY;
    const uint32_t w = (rt.dirtyMaxX > rt.dirtyMinX) ? (rt.dirtyMaxX - rt.dirtyMinX) : 0u;
    const uint32_t h = (rt.dirtyMaxY > rt.dirtyMinY) ? (rt.dirtyMaxY - rt.dirtyMinY) : 0u;
    if (w == 0u || h == 0u)
    {
        rt.rtDirtyPages.Clear();
        return;
    }

    const uint32_t byteCount = w * h * 4u;

    // 经 RT -> staging PBO -> GLsync fence -> host resolve（不调用 glFinish）
    gl.BindFramebuffer(gs_gl_const::kReadFramebuffer, rt.fbo);
    gl.ReadBuffer(gs_gl_const::kColorAttachment0);
    gl.PixelStorei(kGlPackAlignment, 4);

    gl.BindBuffer(gs_gl_const::kPixelPackBuffer, stagingReadbackPbo_);
    if (stagingReadbackCapacity_ < byteCount)
    {
        gl.BufferData(gs_gl_const::kPixelPackBuffer, static_cast<GSGlSizeiptr>(byteCount),
                      nullptr, gs_gl_const::kStreamRead);
        stagingReadbackCapacity_ = byteCount;
    }

    gl.ReadPixels(static_cast<GSGlInt>(x0), static_cast<GSGlInt>(y0),
                  static_cast<GSGlSizei>(w), static_cast<GSGlSizei>(h),
                  gs_gl_const::kRgba, gs_gl_const::kUnsignedByte, nullptr);

    if (rt.lastWriteFence != nullptr)
    {
        gl.DeleteSync(rt.lastWriteFence);
    }
    rt.lastWriteFence = gl.FenceSync(gs_gl_const::kSyncGpuCommandsComplete, 0u);
    if (rt.lastWriteFence != nullptr)
    {
        gl.ClientWaitSync(rt.lastWriteFence, gs_gl_const::kSyncFlushCommandsBit, kSyncWaitTimeoutNs);
        gl.DeleteSync(rt.lastWriteFence);
        rt.lastWriteFence = nullptr;
    }

    const void *mapped = gl.MapBufferRange(gs_gl_const::kPixelPackBuffer, 0,
                                           static_cast<GSGlSizeiptr>(byteCount), gs_gl_const::kMapReadBit);
    GSGlPageSet writtenPages;
    if (mapped != nullptr)
    {
        EncodeRgba8RectToHostVram(rt, x0, y0, w, h, static_cast<const uint8_t *>(mapped));
        // G1：RT→host 写回后，host 页已被 GPU 像素覆盖；标 hostNewer_，强制后续纹理采样按最新 host
        // 内容重新上传，避免旧缓存 GPU 纹理倒灌；gpuNewer_ 已在下方剔除这些页。
        writtenPages = ComputeGsPagesForRect(rt.key.fbp * 32u, rt.key.fbw, rt.key.psm,
                                                                x0, y0, x0 + w, y0 + h);
        hostNewer_.UnionWith(writtenPages);
        gl.UnmapBuffer(gs_gl_const::kPixelPackBuffer);
        stats_.gpuToHostBytes += byteCount;
    }
    else
    {
        device_->CheckAndHandleContextLoss();
    }

    gl.BindBuffer(gs_gl_const::kPixelPackBuffer, 0u);
    gl.BindFramebuffer(gs_gl_const::kReadFramebuffer, 0u);

    gpuNewer_.Subtract(rt.rtDirtyPages);
    rt.rtDirtyPages.Clear();
    rt.dirtyMinX = rt.dirtyMinY = rt.dirtyMaxX = rt.dirtyMaxY = 0u;
    ++hostWriteEpoch_;
    StampPageWriteEpochs(writtenPages, hostWriteEpoch_);
}

void GSGlVram::DestroyRenderTarget(GSGlRenderTarget &rt) noexcept
{
    if (device_ == nullptr || device_->IsDeviceLost())
    {
        return;
    }
    const GSGlProcs &gl = device_->Procs();
    if (rt.lastWriteFence != nullptr && gl.DeleteSync != nullptr)
    {
        gl.DeleteSync(rt.lastWriteFence);
        rt.lastWriteFence = nullptr;
    }
    for (GSGlDepthSlot &slot : rt.depthSlots)
    {
        if (slot.depthTex != 0u)
        {
            gl.DeleteTextures(1, &slot.depthTex);
            slot.depthTex = 0u;
        }
        slot.valid = false;
    }
    if (rt.selfSampleCopyTex != 0u)
    {
        gl.DeleteTextures(1, &rt.selfSampleCopyTex);
        rt.selfSampleCopyTex = 0u;
    }
    if (rt.colorTex != 0u)
    {
        gl.DeleteTextures(1, &rt.colorTex);
        rt.colorTex = 0u;
    }
    if (rt.fbo != 0u)
    {
        gl.DeleteFramebuffers(1, &rt.fbo);
        rt.fbo = 0u;
    }
}

void GSGlVram::EvictOldestRenderTargetIfNeeded()
{
    if (rtCache_.size() < kMaxCachedRts)
    {
        return;
    }
    auto oldestIt = rtCache_.begin();
    for (auto it = rtCache_.begin(); it != rtCache_.end(); ++it)
    {
        if (it->second.lastUsedTick < oldestIt->second.lastUsedTick)
        {
            oldestIt = it;
        }
    }
    ResolveRenderTargetToHost(oldestIt->second);
    DestroyRenderTarget(oldestIt->second);
    rtCache_.erase(oldestIt);
}

void GSGlVram::DecodeDirectRectToRgba8(const GSTex0Reg &tex0,
                                       const GSTexaReg &texa,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outRgba) const
{
    outRgba.resize(static_cast<size_t>(width) * height * 4u);
    const uint32_t bw = std::max<uint32_t>(1u, tex0.tbw);
    using namespace GSMem;

    // 统一走 GSMem 块内 swizzle 解码，tbp0 单位为 256B 块，与 GSCpuBackend 完全同口径
    for (uint32_t y = 0u; y < height; ++y)
    {
        for (uint32_t x = 0u; x < width; ++x)
        {
            uint8_t *dst = &outRgba[(static_cast<size_t>(y) * width + x) * 4u];
            switch (tex0.psm)
            {
            case GS_PSM_CT32:
            {
                const uint32_t v = ReadCT32(hostVram_, tex0.tbp0, bw, x, y);
                dst[0] = static_cast<uint8_t>(v & 0xFFu);
                dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
                dst[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
                dst[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
                break;
            }
            case GS_PSM_CT24:
            {
                const uint32_t v = ReadCT24(hostVram_, tex0.tbp0, bw, x, y);
                dst[0] = static_cast<uint8_t>(v & 0xFFu);
                dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
                dst[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
                dst[3] = (texa.aem && dst[0] == 0u && dst[1] == 0u && dst[2] == 0u) ? 0u : texa.ta0;
                break;
            }
            case GS_PSM_CT16:
            {
                const uint16_t raw = static_cast<uint16_t>(ReadCT16(hostVram_, tex0.tbp0, bw, x, y));
                ExpandCt16ToRgba8(raw, texa, dst);
                break;
            }
            case GS_PSM_CT16S:
            {
                const uint16_t raw = static_cast<uint16_t>(ReadCT16S(hostVram_, tex0.tbp0, bw, x, y));
                ExpandCt16ToRgba8(raw, texa, dst);
                break;
            }
            default:
                dst[0] = dst[1] = dst[2] = 0u;
                dst[3] = 0x80u;
                break;
            }
        }
    }
}

void GSGlVram::DecodePalettedRectToR8(const GSTex0Reg &tex0,
                                      uint32_t width,
                                      uint32_t height,
                                      std::vector<uint8_t> &outIndices) const
{
    outIndices.resize(static_cast<size_t>(width) * height);
    const uint32_t bw = std::max<uint32_t>(1u, tex0.tbw);
    using namespace GSMem;

    // 调色板索引全部走 GSMem swizzle 读取，避免 T8/T4/T8H/T4HL/T4HH 与 CPU 错位
    for (uint32_t y = 0u; y < height; ++y)
    {
        for (uint32_t x = 0u; x < width; ++x)
        {
            uint8_t idx = 0u;
            switch (tex0.psm)
            {
            case GS_PSM_T8:
                idx = static_cast<uint8_t>(ReadP8(hostVram_, tex0.tbp0, bw, x, y) & 0xFFu);
                break;
            case GS_PSM_T4:
                idx = static_cast<uint8_t>(ReadP4(hostVram_, tex0.tbp0, bw, x, y) & 0x0Fu);
                break;
            case GS_PSM_T8H:
                idx = static_cast<uint8_t>(ReadP8H(hostVram_, tex0.tbp0, bw, x, y) & 0xFFu);
                break;
            case GS_PSM_T4HL:
                idx = static_cast<uint8_t>(ReadP4HL(hostVram_, tex0.tbp0, bw, x, y) & 0x0Fu);
                break;
            case GS_PSM_T4HH:
                idx = static_cast<uint8_t>(ReadP4HH(hostVram_, tex0.tbp0, bw, x, y) & 0x0Fu);
                break;
            default:
                idx = 0u;
                break;
            }
            outIndices[static_cast<size_t>(y) * width + x] = idx;
        }
    }
}

void GSGlVram::EncodeRgba8RectToHostVram(const GSGlRenderTarget &rt,
                                         uint32_t x0,
                                         uint32_t y0,
                                         uint32_t w,
                                         uint32_t h,
                                         const uint8_t *rgbaPixels)
{
    // B1：rt.key.fbp 为页号（8KB），GSMem 接受块号（256B），必须乘 32u 对齐非零 FBP
    using namespace GSMem;
    const uint32_t baseBlocks = rt.key.fbp * 32u;
    for (uint32_t row = 0u; row < h; ++row)
    {
        for (uint32_t col = 0u; col < w; ++col)
        {
            const uint8_t *src = &rgbaPixels[(static_cast<size_t>(row) * w + col) * 4u];
            const uint32_t gx = x0 + col;
            const uint32_t gy = y0 + row;
            const uint32_t r = src[0];
            const uint32_t g = src[1];
            const uint32_t b = src[2];
            const uint32_t a = src[3];
            switch (rt.key.psm)
            {
            case GS_PSM_CT32:
                WriteCT32(hostVram_, baseBlocks, rt.key.fbw, gx, gy,
                          r | (g << 8u) | (b << 16u) | (a << 24u));
                break;
            case GS_PSM_CT24:
                WriteCT24(hostVram_, baseBlocks, rt.key.fbw, gx, gy,
                          r | (g << 8u) | (b << 16u));
                break;
            case GS_PSM_CT16:
                WriteCT16(hostVram_, baseBlocks, rt.key.fbw, gx, gy,
                          PackRgba8ToCt16(static_cast<uint8_t>(r), static_cast<uint8_t>(g),
                                          static_cast<uint8_t>(b), static_cast<uint8_t>(a)));
                break;
            case GS_PSM_CT16S:
                WriteCT16S(hostVram_, baseBlocks, rt.key.fbw, gx, gy,
                           PackRgba8ToCt16(static_cast<uint8_t>(r), static_cast<uint8_t>(g),
                                            static_cast<uint8_t>(b), static_cast<uint8_t>(a)));
                break;
            default:
                break;
            }
        }
    }
}

void GSGlVram::DecodeHostVramRectToRgba8(const GSGlRenderTarget &rt,
                                         uint32_t x0,
                                         uint32_t y0,
                                         uint32_t w,
                                         uint32_t h,
                                         std::vector<uint8_t> &outRgba) const
{
    outRgba.resize(static_cast<size_t>(w) * h * 4u);
    using namespace GSMem;
    const uint32_t baseBlocks = rt.key.fbp * 32u; // B1：页号转块号
    const GSTexaReg defaultTexa{0x80u, false, 0x80u};

    for (uint32_t row = 0u; row < h; ++row)
    {
        for (uint32_t col = 0u; col < w; ++col)
        {
            uint8_t *dst = &outRgba[(static_cast<size_t>(row) * w + col) * 4u];
            const uint32_t gx = x0 + col;
            const uint32_t gy = y0 + row;
            switch (rt.key.psm)
            {
            case GS_PSM_CT32:
            {
                const uint32_t v = ReadCT32(hostVram_, baseBlocks, rt.key.fbw, gx, gy);
                dst[0] = static_cast<uint8_t>(v & 0xFFu);
                dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
                dst[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
                dst[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
                break;
            }
            case GS_PSM_CT24:
            {
                const uint32_t v = ReadCT24(hostVram_, baseBlocks, rt.key.fbw, gx, gy);
                dst[0] = static_cast<uint8_t>(v & 0xFFu);
                dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
                dst[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
                dst[3] = 0x80u;
                break;
            }
            case GS_PSM_CT16:
            {
                const uint16_t raw = static_cast<uint16_t>(ReadCT16(hostVram_, baseBlocks, rt.key.fbw, gx, gy));
                ExpandCt16ToRgba8(raw, defaultTexa, dst);
                break;
            }
            case GS_PSM_CT16S:
            {
                const uint16_t raw = static_cast<uint16_t>(ReadCT16S(hostVram_, baseBlocks, rt.key.fbw, gx, gy));
                ExpandCt16ToRgba8(raw, defaultTexa, dst);
                break;
            }
            default:
                dst[0] = dst[1] = dst[2] = 0u;
                dst[3] = 0x80u;
                break;
            }
        }
    }
}