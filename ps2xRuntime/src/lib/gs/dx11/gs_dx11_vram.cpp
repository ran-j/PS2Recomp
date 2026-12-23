// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_vram.cpp
// 版本：v3（Q1 双 staging + 双 D3D11_QUERY_EVENT 异步回读与强制同步收割）
// v2/A4：host 侧 Read/WriteVram 已由后端委托 cpu_ swizzle 路径，本类内线性偏移仅为 UAV 侧占位；
// v2/A6：M1 UAV 路径不写深度（PS 只写颜色 UAV）；写 Z 收窄到二期 HW_RT（SV_Depth=float(zv)/16777216.0）。
// v1 来源：reply_12（r_2c6c945f7d7b2349/rc_09b9ba59a2af5f67）+ reply_26（A1，r_30a72e870a7b4206/rc_f9db10f56011582b）
#include "gs_dx11_vram.h"

#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <cstring>
#include <intrin.h>

GSDx11Vram::~GSDx11Vram()
{
    Shutdown();
}

bool GSDx11Vram::Initialize(uint8_t *hostVram, uint32_t vramSize, GSDx11Device &device) noexcept
{
    Shutdown();
    if (hostVram == nullptr || vramSize == 0u || !device.Ready()) return false;

    ID3D11Device *dev = device.Device();
    if (dev == nullptr) return false;

    hostVram_ = hostVram;
    vramSize_ = std::min(vramSize, kGSDx11VramBytes);
    alignedSize_ = (vramSize_ + 15u) & ~15u;
    device_ = &device;

    const uint32_t numElements = alignedSize_ / 4u; // A1：对齐 HLSL RWStructuredBuffer<uint>（4B 步长）

    // 4 MiB 结构化 VRAM 缓冲（uint 元素，供 UAV 光栅读写与 SRV 纹理采样）
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = alignedSize_;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 4u;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = hostVram_;
    HRESULT hr = dev->CreateBuffer(&bd, &initData, gpuBuf_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !gpuBuf_) { Shutdown(); return false; }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_UNKNOWN;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srvd.Buffer.FirstElement = 0u;
    srvd.Buffer.NumElements = numElements;
    hr = dev->CreateShaderResourceView(gpuBuf_.Get(), &srvd, srv_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !srv_) { Shutdown(); return false; }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = DXGI_FORMAT_UNKNOWN;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavd.Buffer.FirstElement = 0u;
    uavd.Buffer.NumElements = numElements;
    hr = dev->CreateUnorderedAccessView(gpuBuf_.Get(), &uavd, uav_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !uav_) { Shutdown(); return false; }

    // P1-1：只读纹理镜像（SRV-only，不含 UAV 绑定位），避免 gpuBuf 同绑 SRV/UAV 冲突。
    D3D11_BUFFER_DESC tbd{};
    tbd.ByteWidth = alignedSize_;
    tbd.Usage = D3D11_USAGE_DEFAULT;
    tbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    tbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    tbd.StructureByteStride = 4u;
    hr = dev->CreateBuffer(&tbd, nullptr, texBuf_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !texBuf_) { Shutdown(); return false; }

    D3D11_SHADER_RESOURCE_VIEW_DESC tsrvd{};
    tsrvd.Format = DXGI_FORMAT_UNKNOWN;
    tsrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    tsrvd.Buffer.FirstElement = 0u;
    tsrvd.Buffer.NumElements = numElements;
    hr = dev->CreateShaderResourceView(texBuf_.Get(), &tsrvd, texSrv_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !texSrv_) { Shutdown(); return false; }

    // Q1：创建双 staging 缓冲 + 双 D3D11_QUERY_EVENT 围栏，供跨帧非阻塞轮换回读。
    D3D11_BUFFER_DESC sd{};
    sd.ByteWidth = alignedSize_;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_EVENT;
    qd.MiscFlags = 0u;

    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
    {
        hr = dev->CreateBuffer(&sd, nullptr, slots_[i].staging.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !slots_[i].staging) { Shutdown(); return false; }

        hr = dev->CreateQuery(&qd, slots_[i].eventQuery.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !slots_[i].eventQuery) { Shutdown(); return false; }

        slots_[i].pages.clearAll();
        slots_[i].inFlight = false;
        slots_[i].seq = 0ull;
    }

    writeSlot_ = 0u;
    nextSeq_ = 1ull;
    hostNewer_.clearAll();
    gpuColor_.clearAll();
    gpuZ_.clearAll();
    // R6-D5：新建 texBuf_ 内容未定义，强制首帧全量铺满。
    mirrorDirty_.setAll();
    mirrorNeedsFullSync_ = true;
    uavBound_ = false;
    stats_ = GSDx11VramStats{};
    return true;
}

void GSDx11Vram::SetSwizzleFlags(bool enableSwizzleC16, bool enableSwizzleZ32) noexcept
{
    enableSwizzleC16_ = enableSwizzleC16;
    enableSwizzleZ32_ = enableSwizzleZ32;
}

void GSDx11Vram::SetIncrementalMirror(bool enable) noexcept
{
    incrementalMirror_ = enable;
}

void GSDx11Vram::InvalidateTextureMirror() noexcept
{
    mirrorDirty_.setAll();
    mirrorNeedsFullSync_ = true;
}

void GSDx11Vram::NoteGpuWrites(const GSDx11PageSet &colorPages, const GSDx11PageSet &zPages) noexcept
{
    // R6-D5：GPU 写入同时记入回读页集与镜像脏页集；PullGpu 只清前者，CopyTextureMirror 只清后者。
    gpuColor_.orWith(colorPages);
    gpuZ_.orWith(zPages);
    mirrorDirty_.orWith(colorPages);
    mirrorDirty_.orWith(zPages);
}

void GSDx11Vram::Reset() noexcept
{
    // Reset 后 hostVram_ 即将整块推送覆盖 gpuBuf_，所有在途异步槽均已过时，必须作废以免回写污染。
    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
    {
        slots_[i].pages.clearAll();
        slots_[i].inFlight = false;
        slots_[i].seq = 0ull;
    }
    writeSlot_ = 0u;
    gpuColor_.clearAll();
    gpuZ_.clearAll();
    hostNewer_.setAll();
    // R6-D5：Reset 后强制下次镜像同步走整块 CopyResource，防止残留旧帧 texBuf_ 数据。
    InvalidateTextureMirror();
    PushGpu();
}

void GSDx11Vram::releaseStagingSlots() const noexcept
{
    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
    {
        slots_[i].eventQuery.Reset();
        slots_[i].staging.Reset();
        slots_[i].pages.clearAll();
        slots_[i].inFlight = false;
        slots_[i].seq = 0ull;
    }
    writeSlot_ = 0u;
}

void GSDx11Vram::handleDeviceLost(const char *stage, HRESULT hr) const noexcept
{
    // 失败槽立即释放 COM 资源不留泄漏，并走既有 MarkLost 粘性失活路径阻止继续排队。
    releaseStagingSlots();
    // R6-D5：标记镜像失效，防止后续恢复态误走增量。
    mirrorDirty_.setAll();
    mirrorNeedsFullSync_ = true;
    uavBound_ = false;
    if (device_ != nullptr)
    {
        device_->MarkLost(false, stage, static_cast<long>(hr));
    }
}

void GSDx11Vram::Shutdown() noexcept
{
    if (device_ != nullptr && device_->Ready()) UnbindUav();
    releaseStagingSlots();
    uav_.Reset();
    srv_.Reset();
    texSrv_.Reset();
    texBuf_.Reset();
    gpuBuf_.Reset();
    hostVram_ = nullptr;
    vramSize_ = 0u;
    alignedSize_ = 0u;
    device_ = nullptr;
    nextSeq_ = 1ull;
    hostNewer_.clearAll();
    gpuColor_.clearAll();
    gpuZ_.clearAll();
    mirrorDirty_.clearAll();
    mirrorNeedsFullSync_ = true;
    uavBound_ = false;
}

bool GSDx11Vram::HasInFlightPull() const noexcept
{
    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
    {
        if (slots_[i].inFlight) return true;
    }
    return false;
}

GSDx11PageSet GSDx11Vram::InFlightPages() const noexcept
{
    GSDx11PageSet out{};
    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
    {
        if (slots_[i].inFlight) out.orWith(slots_[i].pages);
    }
    return out;
}

void GSDx11Vram::DiscardInFlightPages(const GSDx11PageSet &pages) const noexcept
{
    if (pages.isEmpty()) return;
    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
    {
        if (slots_[i].inFlight)
        {
            slots_[i].pages.clearBits(pages);
        }
    }
}

void GSDx11Vram::UnbindUav() const noexcept
{
    if (device_ == nullptr || !device_->Ready()) return;
    ID3D11DeviceContext *ctx = device_->Context();
    if (ctx == nullptr) return;

    if (uavBound_)
    {
        // 解绑 OM UAV 槽位避免在绑定态下更新缓冲；懒重绑由后端在下次 Draw 前做
        ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView *dsv = nullptr;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ID3D11UnorderedAccessView *nullUav = nullptr;
        ctx->OMSetRenderTargetsAndUnorderedAccessViews(0u, nullptr, dsv, 0u, 1u, &nullUav, nullptr);
        for (auto *rtv : rtvs) { if (rtv != nullptr) rtv->Release(); }
        if (dsv != nullptr) dsv->Release();
        uavBound_ = false;
    }

    // R6-D5：同步解绑 t0 与 t1（texSrv_），避免对 texBuf_ 执行 CopySubresourceRegion 时仍挂在 PS SRV 槽。
    ID3D11ShaderResourceView *nullSrvs[2]{nullptr, nullptr};
    ctx->PSSetShaderResources(0u, 2u, nullSrvs);
}

void GSDx11Vram::PushGpu() noexcept
{
    if (!Ready() || hostNewer_.isEmpty()) return;
    ID3D11DeviceContext *ctx = device_->Context();
    if (ctx == nullptr) return;

    UnbindUav();

    const uint32_t maxPages = (vramSize_ + kGSDx11PageBytes - 1u) / kGSDx11PageBytes;
    uint32_t uploaded = 0u;
    uint32_t p = 0u;
    while (p < maxPages)
    {
        if (!hostNewer_.test(p)) { ++p; continue; }
        const uint32_t startPage = p;
        while (p < maxPages && hostNewer_.test(p)) ++p;
        const uint32_t startByte = startPage * kGSDx11PageBytes;
        const uint32_t endByte = std::min(p * kGSDx11PageBytes, vramSize_);
        if (startByte >= endByte) continue;

        D3D11_BOX box{startByte, 0u, 0u, endByte, 1u, 1u};
        ctx->UpdateSubresource(gpuBuf_.Get(), 0u, &box, hostVram_ + startByte, 0u, 0u);
        uploaded += (p - startPage);
    }

    // Q1：主机新写入并推往 GPU 的页，必须从所有在途旧异步槽的页集中剔除，
    // 防止旧帧 staging 稍后收割时把过期 GPU 数据覆写回 hostVram_。
    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
    {
        if (slots_[i].inFlight)
        {
            slots_[i].pages.clearBits(hostNewer_);
        }
    }

    // R6-D5：Host→Local 上传改写了 gpuBuf_，清 hostNewer_ 前并入 mirrorDirty_，
    // 确保后续 CopyTextureMirror 将最新上传页同步至 texBuf_。
    mirrorDirty_.orWith(hostNewer_);
    gpuColor_.clearBits(hostNewer_);
    gpuZ_.clearBits(hostNewer_);
    hostNewer_.clearAll();
    ++stats_.pushCalls;
    stats_.pushPages += uploaded;
}

bool GSDx11Vram::buildMirrorCopyRuns(uint32_t maxPages,
                                     std::array<MirrorByteRange, kMaxMirrorIncrementalRuns> &outRuns,
                                     uint32_t &outRunCount,
                                     uint32_t &outCopiedPages) const noexcept
{
    outRunCount = 0u;
    outCopiedPages = 0u;

    uint32_t p = 0u;
    while (p < maxPages)
    {
        if (!mirrorDirty_.test(p)) { ++p; continue; }
        const uint32_t startPage = p;
        // 仅当物理页号连续（字节区间首尾紧接）时合并为同一拷贝段
        while (p < maxPages && mirrorDirty_.test(p)) ++p;

        if (outRunCount >= kMaxMirrorIncrementalRuns)
        {
            // 连续段过多（>32）：回退整块 CopyResource，避免碎片化调用开销反超
            return false;
        }

        const uint32_t startByte = startPage * kGSDx11PageBytes;
        const uint32_t rawEnd = std::min(p * kGSDx11PageBytes, vramSize_);
        // StructuredBuffer<uint> 要求 D3D11_BOX 左右边界为 4B 倍数且不越出 alignedSize_
        const uint32_t endByte = std::min((rawEnd + 3u) & ~3u, alignedSize_);

        if (startByte >= endByte || (startByte & 3u) != 0u || (endByte & 3u) != 0u || endByte > alignedSize_)
        {
            return false;
        }

        outRuns[outRunCount++] = MirrorByteRange{startByte, endByte};
        outCopiedPages += (p - startPage);
    }
    return true;
}

void GSDx11Vram::updateMirrorIncremental(ID3D11DeviceContext *ctx,
                                         const std::array<MirrorByteRange, kMaxMirrorIncrementalRuns> &runs,
                                         uint32_t runCount,
                                         uint32_t copiedPages) noexcept
{
    // 1D StructuredBuffer 仅沿 X 轴指定字节范围 [startByte, endByte)，DstX = startByte
    for (uint32_t i = 0u; i < runCount; ++i)
    {
        const D3D11_BOX srcBox{runs[i].startByte, 0u, 0u, runs[i].endByte, 1u, 1u};
        ctx->CopySubresourceRegion(texBuf_.Get(), 0u, runs[i].startByte, 0u, 0u,
                                   gpuBuf_.Get(), 0u, &srcBox);
    }

    // 仅清 mirrorDirty_，绝不触碰 gpuColor_/gpuZ_/hostNewer_
    mirrorDirty_.clearAll();
    ++stats_.mirrorIncrCopies;
    stats_.mirrorCopiedPages += copiedPages;
    stats_.mirrorCopyRegions += runCount;
}

void GSDx11Vram::CopyTextureMirror(bool forceFull) noexcept
{
    if (!Ready() || texBuf_ == nullptr || gpuBuf_ == nullptr) return;
    ID3D11DeviceContext *ctx = device_->Context();
    if (ctx == nullptr) return;

    const uint32_t maxPages = (vramSize_ + kGSDx11PageBytes - 1u) / kGSDx11PageBytes;
    if (maxPages == 0u || alignedSize_ == 0u) return;

    // R6-D5：增量开启且已完成首帧全量、镜像脏页为空时直接跳过（0 字节流量）
    if (!forceFull && incrementalMirror_ && !mirrorNeedsFullSync_ && mirrorDirty_.isEmpty())
    {
        ++stats_.mirrorSkipped;
        return;
    }

    // 拷贝前解绑 u0 与 t0/t1，确保 gpuBuf_/texBuf_ 无绑定态冲突
    UnbindUav();

    const uint32_t dirtyPages = mirrorDirty_.count();
    // 开关关 / 首帧或失效全量 / 强制全量 / 脏页占比 >= 75% → 走整块 CopyResource
    const bool useFull = forceFull || !incrementalMirror_ || mirrorNeedsFullSync_ ||
                         dirtyPages >= maxPages || (dirtyPages * 4u >= maxPages * 3u);

    std::array<MirrorByteRange, kMaxMirrorIncrementalRuns> runs{};
    uint32_t runCount = 0u;
    uint32_t copiedPages = 0u;

    bool doIncremental = !useFull;
    if (doIncremental)
    {
        if (!buildMirrorCopyRuns(maxPages, runs, runCount, copiedPages))
        {
            doIncremental = false;
        }
        else if (runCount == 0u)
        {
            // 防御兜底：dirtyPages>0 但所有置位均超出 maxPages 时直接清位返回
            mirrorDirty_.clearAll();
            ++stats_.mirrorSkipped;
            return;
        }
    }

    if (!doIncremental)
    {
        ctx->CopyResource(texBuf_.Get(), gpuBuf_.Get());
        mirrorDirty_.clearAll();
        mirrorNeedsFullSync_ = false;
        ++stats_.mirrorFullCopies;
        stats_.mirrorCopiedPages += maxPages;
        ++stats_.mirrorCopyRegions;
        return;
    }

    updateMirrorIncremental(ctx, runs, runCount, copiedPages);
}

bool GSDx11Vram::submitCopyToSlot(uint32_t slotIdx, const GSDx11PageSet &dirty, bool flushCtx) const noexcept
{
    if (!Ready() || dirty.isEmpty() || slotIdx >= kStagingSlotCount) return false;
    ID3D11DeviceContext *ctx = device_->Context();
    if (ctx == nullptr) return false;

    UnbindUav();

    StagingSlot &slot = slots_[slotIdx];
    const uint32_t maxPages = (vramSize_ + kGSDx11PageBytes - 1u) / kGSDx11PageBytes;
    if (dirty.count() >= maxPages)
    {
        ctx->CopyResource(slot.staging.Get(), gpuBuf_.Get());
    }
    else
    {
        // 只回拷连续脏页段，避免非全脏时搬运整块 4 MiB（节省 HD 4400 UMA 带宽）
        uint32_t p = 0u;
        while (p < maxPages)
        {
            if (!dirty.test(p)) { ++p; continue; }
            const uint32_t startPage = p;
            while (p < maxPages && dirty.test(p)) ++p;
            const uint32_t startByte = startPage * kGSDx11PageBytes;
            const uint32_t endByte = std::min(p * kGSDx11PageBytes, vramSize_);
            if (startByte >= endByte) continue;
            D3D11_BOX box{startByte, 0u, 0u, endByte, 1u, 1u};
            ctx->CopySubresourceRegion(slot.staging.Get(), 0u, startByte, 0u, 0u, gpuBuf_.Get(), 0u, &box);
        }
    }

    // 在当前槽末尾插入 EVENT 围栏并翻转槽位；flushCtx 确保异步命令立即递交核显执行
    ctx->End(slot.eventQuery.Get());
    if (flushCtx) ctx->Flush();

    slot.pages = dirty;
    slot.inFlight = true;
    slot.seq = nextSeq_++;
    writeSlot_ = (slotIdx + 1u) % kStagingSlotCount;

    // agx round5 复核（P1-5）：入队时只清掉本次实际提交拷贝的脏页，
    // 离屏/未命中 mask 的脏页继续保留在 gpuColor_/gpuZ_ 中。
    gpuColor_.clearBits(dirty);
    gpuZ_.clearBits(dirty);
    return true;
}

GSDx11Vram::HarvestResult GSDx11Vram::harvestSlot(uint32_t slotIdx, bool wait, bool &outCopied) const noexcept
{
    outCopied = false;
    if (slotIdx >= kStagingSlotCount) return HarvestResult::Error;
    StagingSlot &slot = slots_[slotIdx];
    if (!slot.inFlight) return HarvestResult::Ready;
    if (!Ready()) return HarvestResult::Error;

    ID3D11DeviceContext *ctx = device_->Context();
    if (ctx == nullptr) return HarvestResult::Error;

    BOOL done = FALSE;
    if (wait)
    {
        // 强制同步路径：不带 DONOTWAIT 等待 GPU 完成；不用 Sleep 避免违反低延迟红线
        while (true)
        {
            HRESULT qhr = S_OK;
            qhr = ctx->GetData(slot.eventQuery.Get(), &done, sizeof(done), 0u);
            if (qhr == S_OK && done != FALSE) break;
            if (FAILED(qhr))
            {
                handleDeviceLost("VramPullQuerySync", qhr);
                return HarvestResult::Error;
            }
            YieldProcessor();
        }
    }
    else
    {
        // 非阻塞路径：DONOTWAIT 探测，未就绪立即返回并保留槽位。
        // 本机 SDK 10.0.22621 的 d3d11.h 未导出 D3D11_ASYNC_GETDATA_DONOTWAIT 常量，
        // 该异步 GetData 标志位值为 1（D3D11_MAP_FLAG_DO_NOT_WAIT 同值口径）。
        HRESULT qhr = S_OK;
        qhr = ctx->GetData(slot.eventQuery.Get(), &done, sizeof(done), 1u);
        if (qhr == S_FALSE || (qhr == S_OK && done == FALSE))
        {
            ++stats_.asyncPendingSkips;
            return HarvestResult::Pending;
        }
        if (FAILED(qhr))
        {
            handleDeviceLost("VramPullQueryAsync", qhr);
            return HarvestResult::Error;
        }
    }

    // 排除已被 CPU 新写入但尚未 PushGpu 的页，避免旧 GPU 帧覆盖新主机数据
    GSDx11PageSet effective = slot.pages;
    effective.clearBits(hostNewer_);
    if (effective.isEmpty())
    {
        slot.pages.clearAll();
        slot.inFlight = false;
        slot.seq = 0ull;
        return HarvestResult::Ready;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const UINT mapFlags = wait ? 0u : D3D11_MAP_FLAG_DO_NOT_WAIT;
    const HRESULT hr = ctx->Map(slot.staging.Get(), 0u, D3D11_MAP_READ, mapFlags, &mapped);
    if (!wait && hr == DXGI_ERROR_WAS_STILL_DRAWING)
    {
        // 驱动事件已 signaled 但 staging 尚未解绑：非阻塞态保留槽位下帧再探，不判丢失
        ++stats_.asyncPendingSkips;
        return HarvestResult::Pending;
    }
    if (FAILED(hr) || mapped.pData == nullptr)
    {
        handleDeviceLost(wait ? "VramPullMapReadSync" : "VramPullMapReadAsync", hr);
        return HarvestResult::Error;
    }

    const auto *src = static_cast<const uint8_t *>(mapped.pData);
    const uint32_t maxPages = (vramSize_ + kGSDx11PageBytes - 1u) / kGSDx11PageBytes;
    uint32_t pulled = 0u;
    uint32_t p = 0u;
    while (p < maxPages)
    {
        if (!effective.test(p)) { ++p; continue; }
        const uint32_t startPage = p;
        while (p < maxPages && effective.test(p)) ++p;
        const uint32_t startByte = startPage * kGSDx11PageBytes;
        const uint32_t endByte = std::min(p * kGSDx11PageBytes, vramSize_);
        if (startByte < endByte)
        {
            std::memcpy(hostVram_ + startByte, src + startByte, endByte - startByte);
            pulled += (p - startPage);
        }
    }
    ctx->Unmap(slot.staging.Get(), 0u);

    hostNewer_.clearBits(effective);
    slot.pages.clearAll();
    slot.inFlight = false;
    slot.seq = 0ull;

    ++stats_.pullCalls;
    stats_.pullPages += pulled;
    outCopied = (pulled > 0u);
    return HarvestResult::Ready;
}

bool GSDx11Vram::harvestInOrder(bool wait, bool &outCopiedAny) const noexcept
{
    outCopiedAny = false;
    // 收集所有在途槽并按提交序号 seq 升序排列，保证 hostVram_ 严格按时间顺序更新
    uint32_t order[kStagingSlotCount]{};
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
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
        // 同步收割前刷出命令缓冲，确保在途 EVENT 能被 GPU 执行
        device_->Context()->Flush();
    }

    for (uint32_t k = 0u; k < count; ++k)
    {
        bool copied = false;
        const HarvestResult r = harvestSlot(order[k], wait, copied);
        if (r == HarvestResult::Error) return false;
        if (r == HarvestResult::Pending)
        {
            // 旧槽未就绪时停止探测更新的槽，防止逆序落盘
            break;
        }
        if (copied) outCopiedAny = true;
    }
    return true;
}

void GSDx11Vram::pullGpuInternal(const GSDx11PageSet *mask) const noexcept
{
    if (!Ready()) return;

    // 第一步：强制同步排干所有在途异步槽，确保此前已清脏页位的 GPU 写入全部落回 hostVram_
    bool drainedAny = false;
    if (!harvestInOrder(/*wait=*/true, drainedAny)) return;

    // 第二步：计算剩余脏页（可选与 mask 求交），若为空则直接返回
    GSDx11PageSet dirty = gpuColor_.unionWith(gpuZ_);
    if (mask != nullptr) dirty = dirty.intersect(*mask);
    if (dirty.isEmpty()) return;

    const uint32_t slotIdx = writeSlot_;
    if (!submitCopyToSlot(slotIdx, dirty, /*flushCtx=*/true)) return;

    bool copied = false;
    (void)harvestSlot(slotIdx, /*wait=*/true, copied);
}

bool GSDx11Vram::pullGpuAsyncInternal(const GSDx11PageSet *mask) const noexcept
{
    if (!Ready()) return false;

    // 第一步：非阻塞探测并收割已 signaled 的旧槽（可能把上一帧结果显示到 hostVram_）
    bool harvestedAny = false;
    if (!harvestInOrder(/*wait=*/false, harvestedAny)) return false;
    if (harvestedAny) ++stats_.asyncHarvestCalls;

    // 第二步：仅把当前 脏页 ∩ mask 提交到空闲槽；双槽全忙则跳过提交，保留脏页下帧再探（绝不回拷整帧 4MiB）
    GSDx11PageSet dirty = gpuColor_.unionWith(gpuZ_);
    if (mask != nullptr) dirty = dirty.intersect(*mask);
    if (dirty.isEmpty()) return harvestedAny;

    uint32_t freeSlot = kStagingSlotCount;
    for (uint32_t offset = 0u; offset < kStagingSlotCount; ++offset)
    {
        const uint32_t idx = (writeSlot_ + offset) % kStagingSlotCount;
        if (!slots_[idx].inFlight)
        {
            freeSlot = idx;
            break;
        }
    }
    if (freeSlot == kStagingSlotCount)
    {
        ++stats_.asyncBusySkips;
        return harvestedAny;
    }

    if (submitCopyToSlot(freeSlot, dirty, /*flushCtx=*/true))
    {
        ++stats_.asyncSubmitCalls;
    }
    return harvestedAny;
}

bool GSDx11Vram::ComputePixelOffset(uint32_t psm, uint32_t base, uint32_t bw,
                                     uint32_t x, uint32_t y, uint32_t vramSize,
                                     uint32_t &outOffset, uint32_t &outBpp) const noexcept
{
    const uint32_t maskedPsm = psm & 0x3Fu;
    switch (maskedPsm)
    {
    case GS_PSM_CT32: case GS_PSM_CT24: case GS_PSM_Z32: case GS_PSM_Z24:
        outBpp = 4u;
        break;
    case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S:
        outBpp = 2u;
        break;
    default:
        return false; // 未支持 PSM 安全返回
    }

    // R6-D3：CT32/CT24 始终对齐 CPU Oracle 页/块/列 swizzle；
    // CT16/CT16S 与 Z32/Z24 仅在对应开关开启时走 Oracle，关时保留旧线性占位口径。
    const bool useSwizzle =
        (maskedPsm == GS_PSM_CT32 || maskedPsm == GS_PSM_CT24) ||
        ((maskedPsm == GS_PSM_CT16 || maskedPsm == GS_PSM_CT16S) && enableSwizzleC16_) ||
        ((maskedPsm == GS_PSM_Z32 || maskedPsm == GS_PSM_Z24) && enableSwizzleZ32_);

    if (useSwizzle)
    {
        if (const GSMem::PixelOffsetFn fn = GSMem::TargetPixelOffset(maskedPsm); fn != nullptr)
        {
            const uint64_t byteOff = fn(base, bw, x, y);
            if (byteOff + outBpp > vramSize) return false;
            outOffset = static_cast<uint32_t>(byteOff);
            return true;
        }
    }

    // 线性地址占位（旧口径；开关关闭时行为零改动）
    const uint32_t stridePx = (bw == 0u ? 1u : bw) * 64u;
    const uint64_t byteOff = static_cast<uint64_t>(base) * 256ull +
                             (static_cast<uint64_t>(y) * stridePx + x) * outBpp;
    if (byteOff + outBpp > vramSize) return false;
    outOffset = static_cast<uint32_t>(byteOff);
    return true;
}

uint32_t GSDx11Vram::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const noexcept
{
    if (hostVram_ == nullptr || vramSize_ == 0u) return 0u;
    pullGpuInternal(nullptr);

    uint32_t off = 0u, bpp = 0u;
    if (!ComputePixelOffset(psm, base, bw, x, y, vramSize_, off, bpp)) return 0u;

    if (bpp == 2u)
    {
        uint16_t v16 = 0u;
        std::memcpy(&v16, hostVram_ + off, 2u);
        return v16;
    }
    uint32_t v32 = 0u;
    std::memcpy(&v32, hostVram_ + off, 4u);
    return (psm == GS_PSM_CT24 || psm == GS_PSM_Z24) ? (v32 & 0x00FFFFFFu) : v32;
}

void GSDx11Vram::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) noexcept
{
    if (hostVram_ == nullptr || vramSize_ == 0u) return;

    uint32_t off = 0u, bpp = 0u;
    if (!ComputePixelOffset(psm, base, bw, x, y, vramSize_, off, bpp)) return;

    if (bpp == 2u)
    {
        const uint16_t v16 = static_cast<uint16_t>(value & 0xFFFFu);
        std::memcpy(hostVram_ + off, &v16, 2u);
    }
    else if (psm == GS_PSM_CT24 || psm == GS_PSM_Z24)
    {
        uint32_t cur = 0u;
        std::memcpy(&cur, hostVram_ + off, 4u);
        cur = (cur & 0xFF000000u) | (value & 0x00FFFFFFu);
        std::memcpy(hostVram_ + off, &cur, 4u);
    }
    else
    {
        std::memcpy(hostVram_ + off, &value, 4u);
    }

    const uint32_t page = GSDx11PageSet::pageOfOffset(off);
    // 剔除在途异步槽中同一页，防止旧 GPU 数据回写覆盖本次主机写入
    for (uint32_t i = 0u; i < kStagingSlotCount; ++i)
    {
        if (slots_[i].inFlight) slots_[i].pages.clear(page);
    }
    hostNewer_.set(page);
    gpuColor_.clear(page);
    gpuZ_.clear(page);
}

void GSDx11Vram::SnapshotVram(std::vector<uint8_t> &out) const
{
    if (hostVram_ == nullptr || vramSize_ == 0u)
    {
        out.clear();
        return;
    }
    pullGpuInternal(nullptr);
    out.assign(hostVram_, hostVram_ + vramSize_);
}
