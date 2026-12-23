// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_hwrt_resolve.cpp
// R6-D14：HW_RT RTV/DSV → staging → hostVram 同步/异步围栏收割实现
#include "gs_dx11_hwrt_resolve.h"

#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <intrin.h>

namespace
{
uint64_t NowMicros() noexcept
{
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}
} // namespace

GSDx11HwRtResolver::~GSDx11HwRtResolver()
{
    Shutdown();
}

bool GSDx11HwRtResolver::Initialize(uint8_t *hostVram, uint32_t vramSize,
                                    GSDx11Device &device, bool traceEnabled) noexcept
{
    Shutdown();
    if (hostVram == nullptr || vramSize == 0u || !device.Ready()) return false;
    ID3D11Device *dev = device.Device();
    if (dev == nullptr) return false;

    hostVram_ = hostVram;
    vramSize_ = std::min(vramSize, kGSDx11VramBytes);
    device_ = &device;
    traceEnabled_ = traceEnabled;

    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_EVENT;
    qd.MiscFlags = 0u;
    for (uint32_t i = 0u; i < kSlotCount; ++i)
    {
        HRESULT hr = dev->CreateQuery(&qd, slots_[i].eventQuery.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !slots_[i].eventQuery)
        {
            Shutdown();
            return false;
        }
        slots_[i].inFlight = false;
        slots_[i].seq = 0ull;
        slots_[i].pages.clearAll();
    }
    writeSlot_ = 0u;
    nextSeq_ = 1ull;
    stats_ = GSDx11HwRtResolveStats{};
    return true;
}

void GSDx11HwRtResolver::Shutdown() noexcept
{
    for (uint32_t i = 0u; i < kSlotCount; ++i)
    {
        slots_[i].eventQuery.Reset();
        slots_[i].colorStaging.Reset();
        slots_[i].depthStaging.Reset();
        slots_[i].inFlight = false;
        slots_[i].seq = 0ull;
        slots_[i].pages.clearAll();
        slots_[i].texWidth = 0u;
        slots_[i].texHeight = 0u;
    }
    targetActive_ = false;
    activeKey_ = GSDx11HwRtTargetKey{};
    activeColorTex_ = nullptr;
    activeDepthTex_ = nullptr;
    colorDirty_ = false;
    depthDirty_ = false;
    dirtyRect_ = GSDx11HwRtRect{};
    dirtyPages_.clearAll();
    hostVram_ = nullptr;
    vramSize_ = 0u;
    device_ = nullptr;
    writeSlot_ = 0u;
    nextSeq_ = 1ull;
}

bool GSDx11HwRtResolver::SetActiveTarget(const GSDx11HwRtTargetKey &key,
                                         ID3D11Texture2D *colorTex,
                                         ID3D11Texture2D *depthTex) noexcept
{
    if (colorTex == nullptr || key.width == 0u || key.height == 0u) return false;
    targetActive_ = true;
    activeKey_ = key;
    activeColorTex_ = colorTex;
    activeDepthTex_ = depthTex;
    colorDirty_ = false;
    depthDirty_ = false;
    dirtyRect_ = GSDx11HwRtRect{};
    dirtyPages_.clearAll();
    return true;
}

void GSDx11HwRtResolver::InvalidateActiveTarget() noexcept
{
    // 主机整块写 VRAM 后作废当前 HW_RT 缓存，强制下次切入重新装载
    targetActive_ = false;
    activeColorTex_ = nullptr;
    activeDepthTex_ = nullptr;
    colorDirty_ = false;
    depthDirty_ = false;
    dirtyRect_ = GSDx11HwRtRect{};
    dirtyPages_.clearAll();
}

void GSDx11HwRtResolver::NoteHwRtDraw(const GSDx11HwRtRect &dirtyRect,
                                      bool wroteColor,
                                      bool wroteDepth,
                                      const GSDx11PageSet &colorPages,
                                      const GSDx11PageSet &depthPages) noexcept
{
    if (!targetActive_ || (!wroteColor && !wroteDepth)) return;

    const uint32_t l = std::min(dirtyRect.left, activeKey_.width);
    const uint32_t t = std::min(dirtyRect.top, activeKey_.height);
    const uint32_t r = std::min(dirtyRect.right, activeKey_.width);
    const uint32_t b = std::min(dirtyRect.bottom, activeKey_.height);
    if (l < r && t < b)
    {
        if (dirtyRect_.empty())
        {
            dirtyRect_ = GSDx11HwRtRect{l, t, r, b};
        }
        else
        {
            dirtyRect_.left = std::min(dirtyRect_.left, l);
            dirtyRect_.top = std::min(dirtyRect_.top, t);
            dirtyRect_.right = std::max(dirtyRect_.right, r);
            dirtyRect_.bottom = std::max(dirtyRect_.bottom, b);
        }
    }

    if (wroteColor)
    {
        colorDirty_ = true;
        dirtyPages_.orWith(colorPages);
    }
    if (wroteDepth && activeDepthTex_ != nullptr)
    {
        depthDirty_ = true;
        dirtyPages_.orWith(depthPages);
    }
}

bool GSDx11HwRtResolver::HasInFlight() const noexcept
{
    for (uint32_t i = 0u; i < kSlotCount; ++i)
    {
        if (slots_[i].inFlight) return true;
    }
    return false;
}

bool GSDx11HwRtResolver::ensureSlotStaging(ResolveSlot &slot, uint32_t width, uint32_t height, bool needDepth) noexcept
{
    if (device_ == nullptr || !device_->Ready()) return false;
    ID3D11Device *dev = device_->Device();
    if (dev == nullptr) return false;

    const bool needResize = (!slot.colorStaging || slot.texWidth < width || slot.texHeight < height);
    if (needResize)
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        HRESULT hr = dev->CreateTexture2D(&td, nullptr, slot.colorStaging.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !slot.colorStaging)
        {
            handleDeviceLost("HwRtCreateColorStaging", hr);
            return false;
        }
        slot.depthStaging.Reset();
        slot.texWidth = width;
        slot.texHeight = height;
    }

    if (needDepth && !slot.depthStaging)
    {
        D3D11_TEXTURE2D_DESC dd{};
        dd.Width = slot.texWidth;
        dd.Height = slot.texHeight;
        dd.MipLevels = 1u;
        dd.ArraySize = 1u;
        dd.Format = DXGI_FORMAT_R32_FLOAT;
        dd.SampleDesc.Count = 1u;
        dd.Usage = D3D11_USAGE_STAGING;
        dd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        HRESULT hr = dev->CreateTexture2D(&dd, nullptr, slot.depthStaging.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !slot.depthStaging)
        {
            handleDeviceLost("HwRtCreateDepthStaging", hr);
            return false;
        }
    }
    return true;
}

bool GSDx11HwRtResolver::submitToSlot(uint32_t slotIdx, bool flushCtx) noexcept
{
    if (device_ == nullptr || !device_->Ready() || slotIdx >= kSlotCount || !targetActive_ || activeColorTex_ == nullptr)
        return false;
    if (!colorDirty_ && !depthDirty_) return false;

    ID3D11DeviceContext *ctx = device_->Context();
    if (ctx == nullptr) return false;

    ResolveSlot &slot = slots_[slotIdx];
    const bool needDepth = depthDirty_ && (activeDepthTex_ != nullptr);
    if (!ensureSlotStaging(slot, activeKey_.width, activeKey_.height, needDepth)) return false;

    // 拷贝前解除 RTV/DSV 绑定，防止驱动隐式同步或调试层警告
    ctx->OMSetRenderTargets(0u, nullptr, nullptr);

    GSDx11HwRtRect copyRect = dirtyRect_;
    if (copyRect.empty())
    {
        copyRect = GSDx11HwRtRect{0u, 0u, activeKey_.width, activeKey_.height};
    }

    const uint64_t rectArea = static_cast<uint64_t>(copyRect.right - copyRect.left) *
                              static_cast<uint64_t>(copyRect.bottom - copyRect.top);
    const uint64_t fullArea = static_cast<uint64_t>(activeKey_.width) * activeKey_.height;
    // 脏面积 < 75% 且尺寸匹配时走 CopySubresourceRegion 节省 HD 4400 UMA 带宽
    const bool useSubRegion = (fullArea > 0ull) && (rectArea * 4ull < fullArea * 3ull);

    if (colorDirty_)
    {
        if (!useSubRegion && slot.texWidth == activeKey_.width && slot.texHeight == activeKey_.height)
        {
            ctx->CopyResource(slot.colorStaging.Get(), activeColorTex_);
            ++stats_.fullCopies;
        }
        else
        {
            const D3D11_BOX box{copyRect.left, copyRect.top, 0u, copyRect.right, copyRect.bottom, 1u};
            ctx->CopySubresourceRegion(slot.colorStaging.Get(), 0u,
                                       copyRect.left, copyRect.top, 0u,
                                       activeColorTex_, 0u, &box);
            ++stats_.subRegionCopies;
        }
    }

    if (needDepth)
    {
        if (!useSubRegion && slot.texWidth == activeKey_.width && slot.texHeight == activeKey_.height)
        {
            ctx->CopyResource(slot.depthStaging.Get(), activeDepthTex_);
        }
        else
        {
            const D3D11_BOX box{copyRect.left, copyRect.top, 0u, copyRect.right, copyRect.bottom, 1u};
            ctx->CopySubresourceRegion(slot.depthStaging.Get(), 0u,
                                       copyRect.left, copyRect.top, 0u,
                                       activeDepthTex_, 0u, &box);
        }
    }

    // 在拷贝末尾插入 EVENT 围栏并刷新命令流
    ctx->End(slot.eventQuery.Get());
    if (flushCtx) ctx->Flush();

    slot.key = activeKey_;
    slot.rect = copyRect;
    slot.pages = dirtyPages_;
    slot.hasColor = colorDirty_;
    slot.hasDepth = needDepth;
    slot.inFlight = true;
    slot.seq = nextSeq_++;
    writeSlot_ = (slotIdx + 1u) % kSlotCount;

    // 立即清脏位，防止后续相邻触发点（如 FBP 切换后紧接 Present）重复 resolve
    colorDirty_ = false;
    depthDirty_ = false;
    dirtyRect_ = GSDx11HwRtRect{};
    dirtyPages_.clearAll();
    return true;
}

void GSDx11HwRtResolver::swizzleColorRectToHost(const uint8_t *mappedData, uint32_t rowPitch,
                                                const GSDx11HwRtTargetKey &key,
                                                const GSDx11HwRtRect &rect) noexcept
{
    const uint32_t psm = key.psm & 0x3Fu;
    const GSMem::PixelOffsetFn offsetFn = GSMem::TargetPixelOffset(psm);
    if (offsetFn == nullptr || hostVram_ == nullptr) return;

    const uint32_t fbpBlocks = key.fbp << 5u; // FBP 页号转 256B 块基址
    const bool is16 = (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S);
    const bool is24 = (psm == GS_PSM_CT24);

    for (uint32_t y = rect.top; y < rect.bottom; ++y)
    {
        const uint8_t *row = mappedData + static_cast<size_t>(y) * rowPitch;
        for (uint32_t x = rect.left; x < rect.right; ++x)
        {
            const uint64_t byteOff = offsetFn(fbpBlocks, key.fbw, x, y);
            const uint32_t px = *reinterpret_cast<const uint32_t *>(row + static_cast<size_t>(x) * 4u);
            if (is16)
            {
                if (byteOff + 2u > vramSize_) continue;
                const uint16_t r5 = static_cast<uint16_t>((px >> 3u) & 0x1Fu);
                const uint16_t g5 = static_cast<uint16_t>((px >> 11u) & 0x1Fu);
                const uint16_t b5 = static_cast<uint16_t>((px >> 19u) & 0x1Fu);
                const uint16_t a1 = static_cast<uint16_t>(((px >> 24u) >= 0x80u) ? 1u : 0u);
                const uint16_t packed = static_cast<uint16_t>(r5 | (g5 << 5u) | (b5 << 10u) | (a1 << 15u));
                std::memcpy(hostVram_ + byteOff, &packed, 2u);
            }
            else if (is24)
            {
                if (byteOff + 4u > vramSize_) continue;
                uint32_t cur = 0u;
                std::memcpy(&cur, hostVram_ + byteOff, 4u);
                cur = (cur & 0xFF000000u) | (px & 0x00FFFFFFu);
                std::memcpy(hostVram_ + byteOff, &cur, 4u);
            }
            else
            {
                if (byteOff + 4u > vramSize_) continue;
                std::memcpy(hostVram_ + byteOff, &px, 4u);
            }
        }
    }
}

void GSDx11HwRtResolver::swizzleDepthRectToHost(const uint8_t *mappedData, uint32_t rowPitch,
                                                const GSDx11HwRtTargetKey &key,
                                                const GSDx11HwRtRect &rect) noexcept
{
    const uint32_t zpsm = key.zpsm & 0x3Fu;
    const GSMem::PixelOffsetFn offsetFn = GSMem::TargetPixelOffset(zpsm);
    if (offsetFn == nullptr || hostVram_ == nullptr) return;

    const uint32_t zbpBlocks = key.zbp << 5u;
    const bool is16 = (zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S);
    const bool is24 = (zpsm == GS_PSM_Z24);

    for (uint32_t y = rect.top; y < rect.bottom; ++y)
    {
        const uint8_t *row = mappedData + static_cast<size_t>(y) * rowPitch;
        for (uint32_t x = rect.left; x < rect.right; ++x)
        {
            const uint64_t byteOff = offsetFn(zbpBlocks, key.fbw, x, y);
            const float zf = *reinterpret_cast<const float *>(row + static_cast<size_t>(x) * 4u);
            const double clamped = std::clamp(static_cast<double>(zf), 0.0, 1.0);
            if (is16)
            {
                if (byteOff + 2u > vramSize_) continue;
                const uint16_t z16 = static_cast<uint16_t>(clamped * 65535.0 + 0.5);
                std::memcpy(hostVram_ + byteOff, &z16, 2u);
            }
            else if (is24)
            {
                if (byteOff + 4u > vramSize_) continue;
                const uint32_t z24 = static_cast<uint32_t>(clamped * 16777215.0 + 0.5) & 0x00FFFFFFu;
                uint32_t cur = 0u;
                std::memcpy(&cur, hostVram_ + byteOff, 4u);
                cur = (cur & 0xFF000000u) | z24;
                std::memcpy(hostVram_ + byteOff, &cur, 4u);
            }
            else
            {
                if (byteOff + 4u > vramSize_) continue;
                const uint32_t z32 = static_cast<uint32_t>(clamped * 16777216.0 + 0.5);
                std::memcpy(hostVram_ + byteOff, &z32, 4u);
            }
        }
    }
}

GSDx11HwRtResolver::HarvestStatus GSDx11HwRtResolver::harvestSlot(
    uint32_t slotIdx, bool wait, GSDx11Vram &vram, bool markHostNewer, uint32_t &outPages) noexcept
{
    outPages = 0u;
    if (slotIdx >= kSlotCount) return HarvestStatus::Error;
    ResolveSlot &slot = slots_[slotIdx];
    if (!slot.inFlight) return HarvestStatus::Ready;
    if (device_ == nullptr || !device_->Ready()) return HarvestStatus::Error;

    ID3D11DeviceContext *ctx = device_->Context();
    if (ctx == nullptr) return HarvestStatus::Error;

    BOOL done = FALSE;
    if (wait)
    {
        // 强制同步等待 EVENT 完成；使用 YieldProcessor 禁止 Sleep
        while (true)
        {
            const HRESULT qhr = ctx->GetData(slot.eventQuery.Get(), &done, sizeof(done), 0u);
            if (qhr == S_OK && done != FALSE) break;
            if (FAILED(qhr))
            {
                handleDeviceLost("HwRtResolveQuerySync", qhr);
                return HarvestStatus::Error;
            }
            YieldProcessor();
        }
    }
    else
    {
        const HRESULT qhr = ctx->GetData(slot.eventQuery.Get(), &done, sizeof(done), 1u); // DONOTWAIT
        if (qhr == S_FALSE || (qhr == S_OK && done == FALSE))
        {
            ++stats_.asyncPendingSkips;
            return HarvestStatus::Pending;
        }
        if (FAILED(qhr))
        {
            handleDeviceLost("HwRtResolveQueryAsync", qhr);
            return HarvestStatus::Error;
        }
    }

    const UINT mapFlags = wait ? 0u : D3D11_MAP_FLAG_DO_NOT_WAIT;
    if (slot.hasColor && slot.colorStaging)
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = ctx->Map(slot.colorStaging.Get(), 0u, D3D11_MAP_READ, mapFlags, &mapped);
        if (!wait && hr == DXGI_ERROR_WAS_STILL_DRAWING)
        {
            ++stats_.asyncPendingSkips;
            return HarvestStatus::Pending;
        }
        if (FAILED(hr) || mapped.pData == nullptr)
        {
            handleDeviceLost("HwRtResolveMapColor", hr);
            return HarvestStatus::Error;
        }
        swizzleColorRectToHost(static_cast<const uint8_t *>(mapped.pData), mapped.RowPitch, slot.key, slot.rect);
        ctx->Unmap(slot.colorStaging.Get(), 0u);
    }

    if (slot.hasDepth && slot.depthStaging)
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = ctx->Map(slot.depthStaging.Get(), 0u, D3D11_MAP_READ, mapFlags, &mapped);
        if (!wait && hr == DXGI_ERROR_WAS_STILL_DRAWING)
        {
            ++stats_.asyncPendingSkips;
            return HarvestStatus::Pending;
        }
        if (FAILED(hr) || mapped.pData == nullptr)
        {
            handleDeviceLost("HwRtResolveMapDepth", hr);
            return HarvestStatus::Error;
        }
        swizzleDepthRectToHost(static_cast<const uint8_t *>(mapped.pData), mapped.RowPitch, slot.key, slot.rect);
        ctx->Unmap(slot.depthStaging.Get(), 0u);
    }

    // 剔除 UAV 在途异步槽中与本次 RTV resolve 重叠的页，防止旧 UAV 槽稍后倒灌覆写新像素
    vram.DiscardInFlightPages(slot.pages);
    if (markHostNewer)
    {
        vram.HostNewer().orWith(slot.pages);
    }
    else
    {
        vram.HostNewer().clearBits(slot.pages);
    }
    vram.GpuColorPages().clearBits(slot.pages);
    vram.GpuZPages().clearBits(slot.pages);

    outPages = slot.pages.count();
    stats_.resolvedPages += outPages;
    slot.pages.clearAll();
    slot.inFlight = false;
    slot.seq = 0ull;
    return HarvestStatus::Ready;
}

bool GSDx11HwRtResolver::harvestInOrder(bool wait, GSDx11Vram &vram, bool markHostNewer,
                                        bool &outCopiedAny, uint32_t &outTotalPages) noexcept
{
    outCopiedAny = false;
    outTotalPages = 0u;

    uint32_t order[kSlotCount]{};
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < kSlotCount; ++i)
    {
        if (slots_[i].inFlight) order[count++] = i;
    }
    if (count == 0u) return true;
    if (count == 2u && slots_[order[0]].seq > slots_[order[1]].seq)
    {
        std::swap(order[0], order[1]);
    }
    if (wait && device_ != nullptr && device_->Context() != nullptr)
    {
        device_->Context()->Flush();
    }

    for (uint32_t k = 0u; k < count; ++k)
    {
        uint32_t pages = 0u;
        const HarvestStatus st = harvestSlot(order[k], wait, vram, markHostNewer, pages);
        if (st == HarvestStatus::Error) return false;
        if (st == HarvestStatus::Pending) break; // 保序：旧槽未就绪不跨过收割新槽
        outCopiedAny = true;
        outTotalPages += pages;
    }
    return true;
}

bool GSDx11HwRtResolver::ResolveSync(const char *trigger, GSDx11Vram &vram, bool markHostNewer) noexcept
{
    if (!HasDirtyOrInFlight())
    {
        ++stats_.skippedClean;
        return true;
    }

    const uint64_t t0 = traceEnabled_ ? NowMicros() : 0ull;
    const bool hadDepth = depthDirty_;

    // 第一步：同步排干所有在途异步 resolve 槽
    bool drainedAny = false;
    uint32_t totalPages = 0u;
    if (!harvestInOrder(/*wait=*/true, vram, markHostNewer, drainedAny, totalPages))
    {
        traceLog(trigger, "sync", "error", totalPages, hadDepth, traceEnabled_ ? (NowMicros() - t0) : 0ull);
        return false;
    }

    // 第二步：若有新脏区则提交并同步收割
    if (HasDirtyWork())
    {
        const uint32_t slotIdx = writeSlot_;
        if (!submitToSlot(slotIdx, /*flushCtx=*/true))
        {
            traceLog(trigger, "sync", "error", totalPages, hadDepth, traceEnabled_ ? (NowMicros() - t0) : 0ull);
            return false;
        }
        uint32_t pages = 0u;
        const HarvestStatus st = harvestSlot(slotIdx, /*wait=*/true, vram, markHostNewer, pages);
        if (st != HarvestStatus::Ready)
        {
            traceLog(trigger, "sync", "error", totalPages, hadDepth, traceEnabled_ ? (NowMicros() - t0) : 0ull);
            return false;
        }
        totalPages += pages;
    }

    ++stats_.syncResolves;
    traceLog(trigger, "sync", "ready", totalPages, hadDepth, traceEnabled_ ? (NowMicros() - t0) : 0ull);
    return true;
}

bool GSDx11HwRtResolver::ResolveAsync(const char *trigger, GSDx11Vram &vram) noexcept
{
    if (!HasDirtyOrInFlight())
    {
        ++stats_.skippedClean;
        return true;
    }

    const uint64_t t0 = traceEnabled_ ? NowMicros() : 0ull;
    const bool hadDepth = depthDirty_;

    bool harvestedAny = false;
    uint32_t harvestedPages = 0u;
    if (!harvestInOrder(/*wait=*/false, vram, /*markHostNewer=*/false, harvestedAny, harvestedPages))
    {
        traceLog(trigger, "async", "error", harvestedPages, hadDepth, traceEnabled_ ? (NowMicros() - t0) : 0ull);
        return false;
    }
    if (harvestedAny) ++stats_.asyncHarvests;

    if (HasDirtyWork())
    {
        uint32_t freeSlot = kSlotCount;
        for (uint32_t offset = 0u; offset < kSlotCount; ++offset)
        {
            const uint32_t idx = (writeSlot_ + offset) % kSlotCount;
            if (!slots_[idx].inFlight) { freeSlot = idx; break; }
        }
        if (freeSlot < kSlotCount && submitToSlot(freeSlot, /*flushCtx=*/true))
        {
            ++stats_.asyncSubmits;
        }
        else
        {
            ++stats_.asyncPendingSkips;
        }
    }

    traceLog(trigger, "async", harvestedAny ? "ready" : "pending",
             harvestedPages, hadDepth, traceEnabled_ ? (NowMicros() - t0) : 0ull);
    return true;
}

void GSDx11HwRtResolver::traceLog(const char *trigger, const char *mode, const char *outcome,
                                  uint32_t pageCount, bool hasDepth, uint64_t elapsedUs) const noexcept
{
    if (!traceEnabled_) return;
    std::fprintf(stderr,
                 "[dx11-resolve] trigger=%s mode=%s res=%s fbp=0x%X fbw=%u psm=%u zbp=0x%X depth=%u pages=%u us=%llu\n",
                 trigger != nullptr ? trigger : "unknown",
                 mode != nullptr ? mode : "sync",
                 outcome != nullptr ? outcome : "ok",
                 activeKey_.fbp, activeKey_.fbw, activeKey_.psm, activeKey_.zbp,
                 hasDepth ? 1u : 0u,
                 pageCount,
                 static_cast<unsigned long long>(elapsedUs));
}

void GSDx11HwRtResolver::handleDeviceLost(const char *stage, HRESULT hr) noexcept
{
    InvalidateActiveTarget();
    for (uint32_t i = 0u; i < kSlotCount; ++i)
    {
        slots_[i].eventQuery.Reset();
        slots_[i].colorStaging.Reset();
        slots_[i].depthStaging.Reset();
        slots_[i].inFlight = false;
        slots_[i].seq = 0ull;
        slots_[i].pages.clearAll();
    }
    if (device_ != nullptr)
    {
        device_->MarkLost(false, stage, static_cast<long>(hr));
    }
}