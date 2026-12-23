// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_depth_target.cpp
// Q5-②：I_Z32 / Z24 深度能力探测、LRU DSV+SRV 槽管理与统一深度门控实现。
#include "gs_dx11_depth_target.h"

#include "gs_dx11_device.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <cstdio>
#include <cstring>

void GSDx11DepthTarget::MarkStickyFallback(const char *reason) noexcept
{
    stickyFallback_ = true;
    ready_ = false;
    std::snprintf(lastError_, sizeof(lastError_), "%s", reason != nullptr ? reason : "depth_target_fallback");
}

bool GSDx11DepthTarget::Initialize(GSDx11Device &device, uint8_t *hostVram, uint32_t vramSize) noexcept
{
    Shutdown();
    device_ = &device;
    hostVram_ = hostVram;
    vramSize_ = vramSize;
    stickyFallback_ = false;
    caps_ = GSDx11DepthCaps{};
    lastError_[0] = '\0';

    if (!device.Ready() || device.Device() == nullptr || device.Context() == nullptr ||
        hostVram_ == nullptr || vramSize_ == 0u)
    {
        MarkStickyFallback("Device or hostVram not ready");
        return false;
    }

    ID3D11Device *dev = device.Device();

    // 1. 探测 R24G8_TYPELESS + D24_UNORM_S8_UINT (DSV) + R24_UNORM_X8_TYPELESS (SRV)
    UINT supTypeless24 = 0u;
    UINT supDsv24 = 0u;
    UINT supSrv24 = 0u;
    const UINT reqTex = D3D11_FORMAT_SUPPORT_TEXTURE2D;
    const UINT reqDsv = D3D11_FORMAT_SUPPORT_DEPTH_STENCIL;
    const UINT reqSrv = D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE;

    if (SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_R24G8_TYPELESS, &supTypeless24)) &&
        SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_D24_UNORM_S8_UINT, &supDsv24)) &&
        SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_R24_UNORM_X8_TYPELESS, &supSrv24)) &&
        (supTypeless24 & reqTex) == reqTex &&
        (supDsv24 & reqDsv) == reqDsv &&
        (supSrv24 & reqSrv) == reqSrv)
    {
        caps_.supportsD24S8 = true;
    }

    // 2. 探测 R32_TYPELESS + D32_FLOAT (DSV) + R32_FLOAT (SRV)（仅记录能力，DSV 路径默认不承接有损 Z32）
    UINT supTypeless32 = 0u;
    UINT supDsv32 = 0u;
    UINT supSrv32 = 0u;
    if (SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_R32_TYPELESS, &supTypeless32)) &&
        SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_D32_FLOAT, &supDsv32)) &&
        SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_R32_FLOAT, &supSrv32)) &&
        (supTypeless32 & reqTex) == reqTex &&
        (supDsv32 & reqDsv) == reqDsv &&
        (supSrv32 & reqSrv) == reqSrv)
    {
        caps_.supportsD32F = true;
    }

    if (!caps_.supportsD24S8 && !caps_.supportsD32F)
    {
        MarkStickyFallback("Neither R24G8_TYPELESS nor R32_TYPELESS depth target supported");
        return false;
    }

    useSeq_ = 0ull;
    stats_ = GSDx11DepthTargetStats{};
    ready_ = true;
    return true;
}

void GSDx11DepthTarget::Shutdown() noexcept
{
    for (auto &s : slots_)
    {
        s.staging.Reset();
        s.srv.Reset();
        s.dsv.Reset();
        s.tex.Reset();
        s.valid = false;
        s.dirtyOnGpu = false;
        s.allocW = 0u;
        s.allocH = 0u;
        s.typelessFmt = DXGI_FORMAT_UNKNOWN;
    }
    device_ = nullptr;
    hostVram_ = nullptr;
    vramSize_ = 0u;
    ready_ = false;
}

void GSDx11DepthTarget::Reset() noexcept
{
    useSeq_ = 0ull;
    for (auto &s : slots_)
    {
        s.valid = false;
        s.dirtyOnGpu = false;
    }
}

void GSDx11DepthTarget::InvalidateVramCache() noexcept
{
    for (auto &s : slots_)
    {
        s.valid = false;
    }
}

GSDx11EvalResult GSDx11DepthTarget::EvaluateDepthGate(const GSDx11DepthGateInput &in) noexcept
{
    // DATE（目标 Alpha 测试）与 DATM 需读取目标像素 Alpha 位，统一回退 CPU
    if (in.date)
    {
        return {false, GSDx11RejectReason::Date};
    }
    // 仅承接 Z32 / Z24（Z16 / Z16S 回退 CPU）
    if (in.zpsm != GS_PSM_Z32 && in.zpsm != GS_PSM_Z24)
    {
        return {false, GSDx11RejectReason::ZPsm};
    }
    // PS2 TEST.zte=0 属非标准态，保守回退 CPU
    if (!in.zte)
    {
        return {false, GSDx11RejectReason::ZWriteOrTest};
    }

    // 默认关（enableZ32Depth=false）：逐项维持仓库现有口径（仅放行 zmask==true 且 ztst==1）
    if (!in.enableZ32Depth)
    {
        if (!in.zmask || in.ztst != 1u)
        {
            return {false, GSDx11RejectReason::ZWriteOrTest};
        }
        return {true, GSDx11RejectReason::Ok};
    }

    // enableZ32Depth=true：反深度归一化未完成前，仅允许 ZTST==1(ALWAYS)；
    // NEVER(0) / GEQUAL(2) / GREATER(3) 一律回退 CPU，绝不套用反深度比较。
    if (in.ztst != 1u)
    {
        return {false, GSDx11RejectReason::ZWriteOrTest};
    }

    // zmask==true（禁写深度）：不改写 Z，直接放行
    if (in.zmask)
    {
        return {true, GSDx11RejectReason::Ok};
    }

    // zmask==false（允许写深度）：
    // - M1 UAV 路径：PS 通过 Double-Single + DsToUint32 写精确 32/24 位整数 Z，Z32 与 Z24 均放行；
    // - HW_RT DSV 路径：D32_FLOAT 对超 24 位 Z32 有尾数精度损失，故默认仅承接 Z24（1:1 D24_UNORM 映射）。
    if (in.mode == GSDx11PathMode::HwRtExperimental)
    {
        if (in.zpsm != GS_PSM_Z24)
        {
            return {false, GSDx11RejectReason::ZWriteOrTest};
        }
        if (!in.depthTargetReady || !in.supportsD24S8)
        {
            return {false, GSDx11RejectReason::CapabilityMissing};
        }
    }
    return {true, GSDx11RejectReason::Ok};
}

bool GSDx11DepthTarget::RunSelfCheck(char *errBuf, size_t errBufSize) noexcept
{
    auto fail = [&](const char *msg) noexcept {
        if (errBuf != nullptr && errBufSize > 0u)
        {
            std::snprintf(errBuf, errBufSize, "%s", msg);
        }
        return false;
    };

    // 1. Z24 ↔ D24 边界值 1:1 精确往返断言
    constexpr uint32_t kZ24Samples[] = {0x000000u, 0x000001u, 0x0000FFu, 0x7FFFFFu, 0x800000u, 0xFFFFFEu, 0xFFFFFFu};
    for (uint32_t z : kZ24Samples)
    {
        if (DecodeD24UnormToZ24(EncodeZ24ToD24Unorm(z)) != z)
        {
            return fail("Z24<->D24_UNORM round-trip mismatch");
        }
    }

    // 2. 验证 float32 对超 24 位 Z32 确实有损（支撑 DSV 路径拒收 Z32 的裁决）
    constexpr uint32_t kLossyZ32 = 0x01000001u;
    const float fZ32 = static_cast<float>(kLossyZ32);
    if (static_cast<uint32_t>(fZ32) == kLossyZ32)
    {
        return fail("Expected float32 precision loss for Z32 > 2^24");
    }

    // 3. 默认关（enableZ32Depth=false）：!zmask 必拒，zmask=true && ztst=1 必过
    GSDx11DepthGateInput g{};
    g.enableZ32Depth = false;
    g.zpsm = GS_PSM_Z32;
    g.zte = true;
    g.ztst = 1u;
    g.zmask = false;
    if (EvaluateDepthGate(g).accepted) return fail("Default-off gate accepted zmask=false");
    g.zmask = true;
    if (!EvaluateDepthGate(g).accepted) return fail("Default-off gate rejected zmask=true && ztst=1");

    // 4. 开启 enableZ32Depth：反深度未完成前 GEQUAL(2)/GREATER(3) 必拒
    g.enableZ32Depth = true;
    g.zmask = false;
    g.ztst = 2u;
    if (EvaluateDepthGate(g).accepted) return fail("Gate accepted GEQUAL(2) before reverse-Z");
    g.ztst = 3u;
    if (EvaluateDepthGate(g).accepted) return fail("Gate accepted GREATER(3) before reverse-Z");

    // 5. M1 UAV 放行 Z32/Z24 ALWAYS 写；HW_RT DSV 放行 Z24、拒收 Z32
    g.ztst = 1u;
    g.mode = GSDx11PathMode::UavM1;
    g.zpsm = GS_PSM_Z32;
    if (!EvaluateDepthGate(g).accepted) return fail("UavM1 gate rejected Z32 ALWAYS write");
    g.mode = GSDx11PathMode::HwRtExperimental;
    g.depthTargetReady = true;
    g.supportsD24S8 = true;
    if (EvaluateDepthGate(g).accepted) return fail("HwRt DSV gate accepted lossy Z32");
    g.zpsm = GS_PSM_Z24;
    if (!EvaluateDepthGate(g).accepted) return fail("HwRt DSV gate rejected exact Z24");

    // 6. DATE=1（不论 DATM=0/1）与 ZTE=0 必拒
    g.date = true;
    g.datm = false;
    if (EvaluateDepthGate(g).accepted) return fail("Gate accepted DATE=1 DATM=0");
    g.datm = true;
    if (EvaluateDepthGate(g).accepted) return fail("Gate accepted DATE=1 DATM=1");
    g.date = false;
    g.zte = false;
    if (EvaluateDepthGate(g).accepted) return fail("Gate accepted ZTE=0");

    return true;
}

bool GSDx11DepthTarget::RecreateD24Slot(DepthSlot &slot, uint16_t width, uint16_t height) noexcept
{
    slot.staging.Reset();
    slot.srv.Reset();
    slot.dsv.Reset();
    slot.tex.Reset();
    slot.valid = false;
    slot.dirtyOnGpu = false;
    slot.allocW = 0u;
    slot.allocH = 0u;
    slot.typelessFmt = DXGI_FORMAT_UNKNOWN;

    ID3D11Device *dev = device_->Device();

    // Typeless 纹理同时支持 DSV 写与 SRV 读，避免额外复制
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R24G8_TYPELESS;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(dev->CreateTexture2D(&td, nullptr, slot.tex.GetAddressOf())))
    {
        MarkStickyFallback("CreateTexture2D(R24G8_TYPELESS) failed");
        return false;
    }

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
    dsvd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    dsvd.Texture2D.MipSlice = 0u;
    if (FAILED(dev->CreateDepthStencilView(slot.tex.Get(), &dsvd, slot.dsv.GetAddressOf())))
    {
        slot.tex.Reset();
        MarkStickyFallback("CreateDepthStencilView(D24_UNORM_S8_UINT) failed");
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1u;
    if (FAILED(dev->CreateShaderResourceView(slot.tex.Get(), &srvd, slot.srv.GetAddressOf())))
    {
        slot.dsv.Reset();
        slot.tex.Reset();
        MarkStickyFallback("CreateShaderResourceView(R24_UNORM_X8_TYPELESS) failed");
        return false;
    }

    slot.allocW = width;
    slot.allocH = height;
    slot.typelessFmt = DXGI_FORMAT_R24G8_TYPELESS;
    ++stats_.allocs;
    return true;
}

bool GSDx11DepthTarget::ResolveSingleSlot(DepthSlot &slot) noexcept
{
    if (!slot.dirtyOnGpu || slot.tex == nullptr || !Ready() ||
        device_ == nullptr || device_->Device() == nullptr || device_->Context() == nullptr ||
        hostVram_ == nullptr)
    {
        slot.dirtyOnGpu = false;
        return true;
    }

    // 延迟按需创建同尺寸 staging 纹理，避免未回读时白占 UMA 内存
    if (slot.staging == nullptr)
    {
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = slot.allocW;
        sd.Height = slot.allocH;
        sd.MipLevels = 1u;
        sd.ArraySize = 1u;
        sd.Format = slot.typelessFmt;
        sd.SampleDesc.Count = 1u;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->Device()->CreateTexture2D(&sd, nullptr, slot.staging.GetAddressOf())))
        {
            MarkStickyFallback("CreateTexture2D(depth staging) failed");
            return false;
        }
    }

    ID3D11DeviceContext *ctx = device_->Context();
    ctx->CopyResource(slot.staging.Get(), slot.tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(slot.staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)) || mapped.pData == nullptr)
    {
        MarkStickyFallback("Map(depth staging) failed");
        return false;
    }

    const GSMem::PixelOffsetFn offsetFn = GSMem::TargetPixelOffset(GS_PSM_Z24);
    const uint32_t zbpBlocks = slot.key.zbpPages << 5u;
    const uint32_t safeBw = (slot.key.zbw == 0u) ? 1u : static_cast<uint32_t>(slot.key.zbw);
    const auto *srcBase = static_cast<const uint8_t *>(mapped.pData);

    for (uint32_t y = 0u; y < slot.key.height; ++y)
    {
        const auto *row = reinterpret_cast<const uint32_t *>(srcBase + static_cast<size_t>(y) * mapped.RowPitch);
        for (uint32_t x = 0u; x < slot.key.width; ++x)
        {
            // R24G8_TYPELESS 低 24 位即为无损整数 D24，直接按 PS2 Z24 swizzle 写回并保留高 8 位
            const uint32_t z24 = row[x] & 0x00FFFFFFu;
            const uint64_t byteOff = (offsetFn != nullptr)
                                         ? offsetFn(zbpBlocks, safeBw, x, y)
                                         : (static_cast<uint64_t>(zbpBlocks) * 256ull +
                                            (static_cast<uint64_t>(y) * safeBw * 64ull + x) * 4ull);
            if (byteOff + 4ull <= vramSize_)
            {
                uint32_t cur = 0u;
                std::memcpy(&cur, hostVram_ + byteOff, 4u);
                cur = (cur & 0xFF000000u) | z24;
                std::memcpy(hostVram_ + byteOff, &cur, 4u);
            }
        }
    }

    ctx->Unmap(slot.staging.Get(), 0u);
    slot.dirtyOnGpu = false;
    ++stats_.resolves;
    return true;
}

bool GSDx11DepthTarget::AcquireDsvSlot(uint32_t zbpPages, uint8_t zbw, uint8_t zpsm,
                                       uint16_t width, uint16_t height, uint32_t vramWriteEpoch,
                                       GSDx11DepthViews &outViews) noexcept
{
    outViews = GSDx11DepthViews{};
    if (!Ready() || !caps_.supportsD24S8 || zpsm != GS_PSM_Z24) return false;
    if (width == 0u || height == 0u || width > kMaxDim || height > kMaxDim) return false;

    const DepthKey key{zbpPages, zbw, zpsm, width, height};
    ++useSeq_;

    // 1. 命中复用
    for (auto &s : slots_)
    {
        if (s.valid && s.key == key && s.vramEpoch == vramWriteEpoch && s.dsv != nullptr && s.srv != nullptr)
        {
            s.lastUseSeq = useSeq_;
            s.dirtyOnGpu = true;
            ++stats_.hits;
            outViews = GSDx11DepthViews{s.dsv.Get(), s.srv.Get(), s.allocW, s.allocH};
            return true;
        }
    }
    ++stats_.misses;

    // 2. 选槽：优先同尺寸失效槽，其次空槽，最后 LRU 淘汰（淘汰前先将脏槽回读至 hostVram_）
    DepthSlot *victim = nullptr;
    for (auto &s : slots_)
    {
        if (!s.valid && s.tex != nullptr && s.allocW == width && s.allocH == height &&
            s.typelessFmt == DXGI_FORMAT_R24G8_TYPELESS)
        {
            victim = &s;
            break;
        }
    }
    if (victim == nullptr)
    {
        for (auto &s : slots_)
        {
            if (!s.valid && s.tex == nullptr)
            {
                victim = &s;
                break;
            }
        }
    }
    if (victim == nullptr)
    {
        victim = &slots_[0];
        for (auto &s : slots_)
        {
            if (s.lastUseSeq < victim->lastUseSeq) victim = &s;
        }
        if (victim->dirtyOnGpu && !ResolveSingleSlot(*victim)) return false;
        if (victim->valid) ++stats_.evictions;
    }

    if (victim->tex == nullptr || victim->dsv == nullptr || victim->srv == nullptr ||
        victim->allocW != width || victim->allocH != height ||
        victim->typelessFmt != DXGI_FORMAT_R24G8_TYPELESS)
    {
        if (!RecreateD24Slot(*victim, width, height)) return false;
    }

    victim->valid = true;
    victim->dirtyOnGpu = true;
    victim->key = key;
    victim->vramEpoch = vramWriteEpoch;
    victim->lastUseSeq = useSeq_;
    outViews = GSDx11DepthViews{victim->dsv.Get(), victim->srv.Get(), victim->allocW, victim->allocH};
    return true;
}

bool GSDx11DepthTarget::ResolveDirtySlotsToHostVram() noexcept
{
    if (!Ready()) return false;
    for (auto &s : slots_)
    {
        if (s.dirtyOnGpu && !ResolveSingleSlot(s)) return false;
    }
    return true;
}