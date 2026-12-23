// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_ring.cpp
// R6-D13 加固：保守 DISCARD 默认策略、64 位回绕防溢出、StructuredBuffer 步长整除门、设备丢失粘性上报
#include "gs_dx11_ring.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

uint32_t GSDx11RingBuffer::ClampBigRingBytes(uint32_t requestedBytes) noexcept
{
    if (requestedBytes == 0u) return kDefaultBigRingBytes;
    return std::clamp(requestedBytes, kMinBigRingBytes, kMaxBigRingBytes);
}

GSDx11RingBuffer::GSDx11RingBuffer(GSDx11Device &device,
                                   const GSDx11Config &config,
                                   D3D11_BIND_FLAG bind,
                                   uint32_t elementStride,
                                   uint32_t capacityElements,
                                   const char *debugName) noexcept
    : device_(device),
      config_(config),
      bind_(bind),
      elementStride_(elementStride == 0u ? 16u : elementStride),
      capacityElements_(capacityElements),
      // 仅使用 2 的幂对齐：CB 256B（FL11_1 常量块粒度），VB/SRV 16B（禁止用 40B 等非 2 次幂步长当 alignment）
      alignment_(bind == D3D11_BIND_CONSTANT_BUFFER ? 256u : 16u),
      debugName_(debugName)
{
    lastError_[0] = '\0';
}

GSDx11RingBuffer::~GSDx11RingBuffer()
{
    Shutdown();
}

uint32_t GSDx11RingBuffer::AlignUpSafe(uint32_t value, uint32_t alignment) noexcept
{
    // 非 2 的幂对齐强制回退 16B
    if (alignment == 0u || (alignment & (alignment - 1u)) != 0u)
    {
        alignment = 16u;
    }
    const uint64_t aligned = (static_cast<uint64_t>(value) + alignment - 1ull) &
                             ~static_cast<uint64_t>(alignment - 1u);
    return aligned > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(aligned);
}

bool GSDx11RingBuffer::IsDeviceRemovedHr(HRESULT hr) noexcept
{
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

void GSDx11RingBuffer::recordError(const char *stage, HRESULT hr) noexcept
{
    std::snprintf(lastError_, sizeof(lastError_), "%s[%s]: 0x%08lX",
                  debugName_ != nullptr ? debugName_ : "ring",
                  stage != nullptr ? stage : "err",
                  static_cast<unsigned long>(hr));
}

bool GSDx11RingBuffer::RingReuseEnabled() const noexcept
{
    // 保守默认：config_.enableRingReuse 默认为 false；
    // CB 绑定位使用无偏移 *SSetConstantBuffers，硬禁用复用以防偏移错读。
    if (!config_.enableRingReuse || bind_ == D3D11_BIND_CONSTANT_BUFFER)
    {
        return false;
    }
    if (!device_.IsDxReady()) return false;

    if (bind_ == D3D11_BIND_SHADER_RESOURCE)
    {
        const GSDx11DeviceCaps &caps = device_.Caps();
        // StructuredBuffer 帧内 NO_OVERWRITE 要求驱动支持 + 元素步长为 alignment_ 整数倍，
        // 保证任意对齐后 allocOffset 均对应整数个 StructuredBuffer 元素（如 kPrimBytes=320B）。
        return caps.supportsNoOverwriteStructuredSrv &&
               caps.supportsStructuredDynamicBuffer &&
               (elementStride_ % alignment_) == 0u;
    }

    // D3D11 核心规范对 VB/IB 原生支持帧内 WRITE_NO_OVERWRITE（帧首与回绕仍强制 DISCARD）
    return bind_ == D3D11_BIND_VERTEX_BUFFER || bind_ == D3D11_BIND_INDEX_BUFFER;
}

bool GSDx11RingBuffer::EnsureCreated() noexcept
{
    if (buffer_) return device_.Ready();
    if (!device_.Ready() || capacityElements_ == 0u) return false;

    ID3D11Device *dev = device_.Device();
    if (dev == nullptr) return false;

    const uint64_t rawBytes = static_cast<uint64_t>(elementStride_) * capacityElements_;
    // CB 遵循 D3D11 64KiB 上限；其余缓冲上限钳位 64MiB（与 R6-D13 clamp 口径对齐）
    const uint64_t maxAllowedBytes = (bind_ == D3D11_BIND_CONSTANT_BUFFER)
                                         ? 65536ull
                                         : static_cast<uint64_t>(kMaxBigRingBytes);
    if (rawBytes == 0ull || rawBytes > maxAllowedBytes)
    {
        recordError("CapacityOverflow", E_INVALIDARG);
        return false;
    }

    const uint32_t alignedBytes = AlignUpSafe(static_cast<uint32_t>(rawBytes), alignment_);
    if (alignedBytes == 0u || alignedBytes > maxAllowedBytes)
    {
        recordError("CapacityAlignedOverflow", E_INVALIDARG);
        return false;
    }
    capacityBytes_ = alignedBytes;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = capacityBytes_;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = static_cast<UINT>(bind_);
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    const bool useStructured =
        (bind_ == D3D11_BIND_SHADER_RESOURCE) && device_.Caps().supportsStructuredDynamicBuffer;
    if (useStructured)
    {
        // StructuredBuffer 要求 ByteWidth 为 StructureByteStride 整数倍
        if ((capacityBytes_ % elementStride_) != 0u)
        {
            recordError("StructuredStrideMisaligned", E_INVALIDARG);
            return false;
        }
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = elementStride_;
    }

    HRESULT hr = dev->CreateBuffer(&bd, nullptr, buffer_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !buffer_)
    {
        recordError("CreateBuffer", FAILED(hr) ? hr : E_FAIL);
        if (IsDeviceRemovedHr(hr)) device_.MarkLost(false, "RingCreateBufferLost", static_cast<long>(hr));
        Shutdown();
        return false;
    }

    if (useStructured)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = DXGI_FORMAT_UNKNOWN;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srvd.Buffer.FirstElement = 0u;
        srvd.Buffer.NumElements = capacityBytes_ / elementStride_;
        hr = dev->CreateShaderResourceView(buffer_.Get(), &srvd, srv_.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !srv_)
        {
            recordError("CreateSRV", FAILED(hr) ? hr : E_FAIL);
            if (IsDeviceRemovedHr(hr)) device_.MarkLost(false, "RingCreateSrvLost", static_cast<long>(hr));
            Shutdown();
            return false;
        }
    }

    if (debugName_ != nullptr)
    {
        buffer_->SetPrivateData(WKPDID_D3DDebugObjectName,
                                static_cast<UINT>(std::strlen(debugName_)), debugName_);
    }
    usedBytes_ = 0u;
    mapped_ = false;
    return true;
}

bool GSDx11RingBuffer::Alloc(uint32_t elements, GSDx11RingSlice &out) noexcept
{
    out = GSDx11RingSlice{};
    if (!device_.Ready() || elements == 0u || !EnsureCreated()) return false;
    if (mapped_)
    {
        recordError("AlreadyMapped", E_FAIL);
        return false;
    }

    ID3D11DeviceContext *ctx = device_.Context();
    if (ctx == nullptr) return false;

    const uint64_t rawReq = static_cast<uint64_t>(elements) * elementStride_;
    if (rawReq == 0ull || rawReq > capacityBytes_)
    {
        recordError("AllocTooLarge", E_INVALIDARG);
        return false;
    }
    const uint32_t reqBytes = AlignUpSafe(static_cast<uint32_t>(rawReq), alignment_);
    if (reqBytes == 0u || reqBytes > capacityBytes_)
    {
        recordError("AllocAlignedTooLarge", E_INVALIDARG);
        return false;
    }

    const bool reuse = RingReuseEnabled();
    uint32_t allocOffset = AlignUpSafe(usedBytes_, alignment_);
    D3D11_MAP mapType = D3D11_MAP_WRITE_DISCARD;

    if (!reuse)
    {
        // 保守默认：未实现分段 EVENT 围栏前每次 DISCARD 重置，由驱动重命名隔离 GPU 读，绝不跨帧复用
        if (usedBytes_ > 0u) ++stats_.wrapCount;
        allocOffset = 0u;
        mapType = D3D11_MAP_WRITE_DISCARD;
        ++stats_.discardCount;
    }
    else if (usedBytes_ == 0u ||
             static_cast<uint64_t>(allocOffset) + static_cast<uint64_t>(reqBytes) > capacityBytes_)
    {
        // 帧首或满容回绕：强制 WRITE_DISCARD 触发驱动重命名，杜绝覆盖 GPU 仍在读取的前半段
        if (usedBytes_ > 0u) ++stats_.wrapCount;
        allocOffset = 0u;
        mapType = D3D11_MAP_WRITE_DISCARD;
        ++stats_.discardCount;
    }
    else
    {
        mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
        ++stats_.noOverwriteCount;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = ctx->Map(buffer_.Get(), 0u, mapType, 0u, &mapped);
    if ((FAILED(hr) || mapped.pData == nullptr) &&
        mapType == D3D11_MAP_WRITE_NO_OVERWRITE &&
        !IsDeviceRemovedHr(hr))
    {
        // 非设备丢失下的 NO_OVERWRITE 失败：单次安全降级为 WRITE_DISCARD 重试（USAGE_DYNAMIC 不可 UpdateSubresource）
        allocOffset = 0u;
        ++stats_.wrapCount;
        ++stats_.discardCount;
        ++stats_.discardFallbackCount;
        mapped = D3D11_MAPPED_SUBRESOURCE{};
        hr = ctx->Map(buffer_.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped);
    }

    if (FAILED(hr) || mapped.pData == nullptr)
    {
        ++stats_.mapFailCount;
        recordError("Map", FAILED(hr) ? hr : E_FAIL);
        // 设备丢失立即走粘性 MarkLost，阻断后续继续排队
        if (IsDeviceRemovedHr(hr))
        {
            device_.MarkLost(false, "RingMapDeviceLost", static_cast<long>(hr));
        }
        return false;
    }

    mapped_ = true;
    usedBytes_ = allocOffset + reqBytes;
    out.buffer = buffer_.Get();
    out.offset = allocOffset;
    out.size = reqBytes;
    out.mapped = static_cast<uint8_t *>(mapped.pData) + allocOffset;
    return true;
}

void GSDx11RingBuffer::UnmapSlice(const GSDx11RingSlice &slice) noexcept
{
    if (!mapped_ || !buffer_ || slice.buffer != buffer_.Get()) return;
    if (ID3D11DeviceContext *ctx = device_.Context(); ctx != nullptr)
    {
        ctx->Unmap(buffer_.Get(), 0u);
    }
    mapped_ = false;
}

void GSDx11RingBuffer::EndFrame() noexcept
{
    // 未实现分段 EVENT 围栏前绝不跨帧持有切片，帧末归零确保下帧首包走 DISCARD
    if (mapped_ && buffer_)
    {
        if (ID3D11DeviceContext *ctx = device_.Context(); ctx != nullptr)
        {
            ctx->Unmap(buffer_.Get(), 0u);
        }
        mapped_ = false;
    }
    usedBytes_ = 0u;
}

void GSDx11RingBuffer::Shutdown() noexcept
{
    EndFrame();
    srv_.Reset();
    buffer_.Reset();
    capacityBytes_ = 0u;
    usedBytes_ = 0u;
}