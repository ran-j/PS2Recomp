#include "gs_gl_ring.h"

#include <algorithm>
#include <cstring>

namespace
{
constexpr GSGlEnum kGlUnsignedInt = 0x1405u;
constexpr GSGlUint64 kRingFenceTimeoutNs = 500000000ull; // 500ms 围栏等待上限

bool IsPowerOfTwo(uint32_t v) noexcept
{
    return v != 0u && (v & (v - 1u)) == 0u;
}

uint32_t RoundUpPowerOfTwo(uint32_t v) noexcept
{
    if (v <= 1u)
    {
        return 1u;
    }
    --v;
    v |= v >> 1u;
    v |= v >> 2u;
    v |= v >> 4u;
    v |= v >> 8u;
    v |= v >> 16u;
    return v + 1u;
}

uint32_t AlignUpPow2(uint32_t offset, uint32_t alignPow2) noexcept
{
    return (offset + alignPow2 - 1u) & ~(alignPow2 - 1u);
}
} // namespace

GSGlRingBuffer::~GSGlRingBuffer()
{
    Shutdown();
}

bool GSGlRingBuffer::Initialize(GSGlDevice &device, const GSGlConfig &config)
{
    Shutdown();

    if (!device.IsReady())
    {
        return false;
    }

    device_ = &device;

    // 环容量 clamp 到 [2, 16] MiB 并向上取 2 的幂，保证 4 个逻辑段均为 2 的幂且 16B 对齐
    const uint32_t clampedMiB = std::clamp(config.ringBufferMiB, 2u, 16u);
    const uint32_t pow2MiB = std::min(16u, RoundUpPowerOfTwo(clampedMiB));
    totalBytes_ = pow2MiB * 1024u * 1024u;
    segmentBytes_ = totalBytes_ / kNumSegments;

    for (uint32_t i = 0u; i < kNumSegments; ++i)
    {
        segments_[i].baseOffset = i * segmentBytes_;
        segments_[i].fence = nullptr;
    }

    GSGlScopedMakeCurrent guard(*device_);
    if (!guard.IsBound())
    {
        Shutdown();
        return false;
    }

    const GSGlProcs &gl = device_->Procs();
    gl.GenVertexArrays(1, &vao_);
    gl.GenBuffers(1, &ringVbo_);
    gl.GenBuffers(1, &drawSpillVbo_);
    gl.GenBuffers(1, &shuffleSpillVbo_);
    if (vao_ == 0u || ringVbo_ == 0u || drawSpillVbo_ == 0u || shuffleSpillVbo_ == 0u)
    {
        Shutdown();
        return false;
    }

    gl.BindBuffer(gs_gl_const::kArrayBuffer, ringVbo_);

    // 模式选择：PersistentCoherent 仅在显式 opt-in 且设备支持 GL_ARB_buffer_storage 时启用；
    // 否则在 GL 3.3+（含 HD4400 GL 4.3）默认走 MapUnsyncFenced（4 段围栏保护），
    // 持久映射失败自动降级至 MapUnsyncFenced。
    bool persistentReady = false;
    if (config.enablePersistentRing &&
        device_->Caps().hasPersistentCoherentMap &&
        gl.BufferStorage != nullptr)
    {
        const GSGlBitfield storageFlags =
            gs_gl_const::kMapWriteBit | gs_gl_const::kMapPersistentBit | gs_gl_const::kMapCoherentBit;
        gl.BufferStorage(gs_gl_const::kArrayBuffer, static_cast<GSGlSizeiptr>(totalBytes_), nullptr, storageFlags);
        if (!device_->CheckAndHandleContextLoss())
        {
            void *mapped = gl.MapBufferRange(gs_gl_const::kArrayBuffer, 0,
                                             static_cast<GSGlSizeiptr>(totalBytes_), storageFlags);
            if (mapped != nullptr)
            {
                persistentBasePtr_ = static_cast<uint8_t *>(mapped);
                mode_ = GSGlRingMode::PersistentCoherent;
                persistentReady = true;
            }
        }
    }

    if (!persistentReady)
    {
        gl.BufferData(gs_gl_const::kArrayBuffer, static_cast<GSGlSizeiptr>(totalBytes_),
                      nullptr, gs_gl_const::kStreamDraw);
        mode_ = device_->Caps().hasSync ? GSGlRingMode::MapUnsyncFenced : GSGlRingMode::SubDataOrphan;
    }

    gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);

    // 预启用 VAO 顶点属性槽位（共 4 个属性，总 stride = 48B）
    gl.BindVertexArray(vao_);
    gl.EnableVertexAttribArray(0u); // pos (x, y, z, q)
    gl.EnableVertexAttribArray(1u); // uv (s, t)
    gl.EnableVertexAttribArray(2u); // rgba, fogAndFlags (uvec2)
    gl.EnableVertexAttribArray(3u); // uvScale (uvScaleX, uvScaleY)
    gl.BindVertexArray(0u);

    activeSegment_ = 0u;
    segmentCursor_ = 0u;
    lastBoundVbo_ = 0u;
    lastBoundBaseOffset_ = 0xFFFFFFFFu;
    drawSpillCapacity_ = 0u;
    shuffleSpillCapacity_ = 0u;

    if (device_->CheckAndHandleContextLoss())
    {
        Shutdown();
        return false;
    }
    return true;
}

void GSGlRingBuffer::Shutdown() noexcept
{
    if (device_ != nullptr && !device_->IsDeviceLost())
    {
        GSGlScopedMakeCurrent guard(*device_);
        if (guard.IsBound())
        {
            const GSGlProcs &gl = device_->Procs();
            for (Segment &seg : segments_)
            {
                if (seg.fence != nullptr && gl.DeleteSync != nullptr)
                {
                    gl.DeleteSync(seg.fence);
                    seg.fence = nullptr;
                }
            }
            if (persistentBasePtr_ != nullptr && ringVbo_ != 0u)
            {
                gl.BindBuffer(gs_gl_const::kArrayBuffer, ringVbo_);
                gl.UnmapBuffer(gs_gl_const::kArrayBuffer);
                gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);
                persistentBasePtr_ = nullptr;
            }
            if (shuffleSpillVbo_ != 0u)
            {
                gl.DeleteBuffers(1, &shuffleSpillVbo_);
                shuffleSpillVbo_ = 0u;
            }
            if (drawSpillVbo_ != 0u)
            {
                gl.DeleteBuffers(1, &drawSpillVbo_);
                drawSpillVbo_ = 0u;
            }
            if (ringVbo_ != 0u)
            {
                gl.DeleteBuffers(1, &ringVbo_);
                ringVbo_ = 0u;
            }
            if (vao_ != 0u)
            {
                gl.DeleteVertexArrays(1, &vao_);
                vao_ = 0u;
            }
        }
    }

    persistentBasePtr_ = nullptr;
    totalBytes_ = 0u;
    segmentBytes_ = 0u;
    activeSegment_ = 0u;
    segmentCursor_ = 0u;
    drawSpillCapacity_ = 0u;
    shuffleSpillCapacity_ = 0u;
    lastBoundVbo_ = 0u;
    lastBoundBaseOffset_ = 0xFFFFFFFFu;
    device_ = nullptr;
}

void GSGlRingBuffer::Reset()
{
    if (device_ == nullptr || !device_->IsReady())
    {
        return;
    }
    const GSGlProcs &gl = device_->Procs();
    for (Segment &seg : segments_)
    {
        if (seg.fence != nullptr)
        {
            WaitSegmentFence(seg);
            gl.DeleteSync(seg.fence);
            seg.fence = nullptr;
        }
    }
    activeSegment_ = 0u;
    segmentCursor_ = 0u;
    lastBoundVbo_ = 0u;
    lastBoundBaseOffset_ = 0xFFFFFFFFu;
}

GSGlRingAllocStatus GSGlRingBuffer::UploadVertices(const GSGlVertex *vertices,
                                                   uint32_t vertexCount,
                                                   uint32_t alignmentBytes,
                                                   GSGlRingSlice &outSlice)
{
    outSlice = GSGlRingSlice{};

    if (device_ == nullptr || !device_->IsReady())
    {
        return GSGlRingAllocStatus::DeviceLost;
    }
    if (vertices == nullptr || vertexCount == 0u)
    {
        return GSGlRingAllocStatus::InvalidRequest;
    }

    // 对齐量必须是 2 的幂且 >= 16B（禁止拿 sizeof(Vertex) 当 alignment）
    const uint32_t safeAlign = (alignmentBytes >= kMinAlignment && IsPowerOfTwo(alignmentBytes))
                                   ? alignmentBytes
                                   : kMinAlignment;

    const uint64_t rawBytes64 = static_cast<uint64_t>(vertexCount) * sizeof(GSGlVertex);
    if (rawBytes64 > segmentBytes_)
    {
        ++stats_.overflowCount;
        return GSGlRingAllocStatus::Overflow;
    }
    const uint32_t byteSize = static_cast<uint32_t>(rawBytes64);

    uint32_t alignedCursor = AlignUpPow2(segmentCursor_, safeAlign);
    if (alignedCursor > segmentBytes_ || (segmentBytes_ - alignedCursor) < byteSize)
    {
        // 当前段剩余空间不足：先为当前段打围栏，再切换到下一段并等待下一段历史围栏完成
        FenceCurrentSegment();
        if (!AdvanceSegmentLocked())
        {
            return GSGlRingAllocStatus::DeviceLost;
        }
        alignedCursor = 0u;
        if (byteSize > segmentBytes_)
        {
            ++stats_.overflowCount;
            return GSGlRingAllocStatus::Overflow;
        }
    }

    const uint32_t ringOffset = segments_[activeSegment_].baseOffset + alignedCursor;
    // 终极越界防御：绝不允许 ringOffset + byteSize 越过 totalBytes_
    if (ringOffset > totalBytes_ || (totalBytes_ - ringOffset) < byteSize)
    {
        ++stats_.overflowCount;
        return GSGlRingAllocStatus::Overflow;
    }

    const GSGlProcs &gl = device_->Procs();
    if (mode_ == GSGlRingMode::PersistentCoherent && persistentBasePtr_ != nullptr)
    {
        std::memcpy(persistentBasePtr_ + ringOffset, vertices, byteSize);
    }
    else if (mode_ == GSGlRingMode::MapUnsyncFenced)
    {
        gl.BindBuffer(gs_gl_const::kArrayBuffer, ringVbo_);
        void *mapped = gl.MapBufferRange(
            gs_gl_const::kArrayBuffer,
            static_cast<GSGlIntptr>(ringOffset),
            static_cast<GSGlSizeiptr>(byteSize),
            gs_gl_const::kMapWriteBit | gs_gl_const::kMapUnsynchronizedBit);
        if (mapped == nullptr)
        {
            gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);
            if (device_->CheckAndHandleContextLoss())
            {
                return GSGlRingAllocStatus::DeviceLost;
            }
            // 映射失败退回 SubData 路径而非越界拷贝
            mode_ = GSGlRingMode::SubDataOrphan;
            gl.BindBuffer(gs_gl_const::kArrayBuffer, ringVbo_);
            gl.BufferSubData(gs_gl_const::kArrayBuffer,
                             static_cast<GSGlIntptr>(ringOffset),
                             static_cast<GSGlSizeiptr>(byteSize),
                             vertices);
            gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);
        }
        else
        {
            std::memcpy(mapped, vertices, byteSize);
            const GSGlBoolean unmapOk = gl.UnmapBuffer(gs_gl_const::kArrayBuffer);
            gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);
            if (unmapOk == 0u)
            {
                device_->MarkDeviceLost("glUnmapBuffer returned GL_FALSE on ring VBO");
                return GSGlRingAllocStatus::DeviceLost;
            }
        }
    }
    else
    {
        gl.BindBuffer(gs_gl_const::kArrayBuffer, ringVbo_);
        gl.BufferSubData(gs_gl_const::kArrayBuffer,
                         static_cast<GSGlIntptr>(ringOffset),
                         static_cast<GSGlSizeiptr>(byteSize),
                         vertices);
        gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);
    }

    segmentCursor_ = alignedCursor + byteSize;
    ++stats_.totalAllocations;
    stats_.totalBytesUploaded += byteSize;

    outSlice.vbo = ringVbo_;
    outSlice.byteOffset = ringOffset;
    outSlice.byteSize = byteSize;
    outSlice.cpuPtr = (persistentBasePtr_ != nullptr) ? (persistentBasePtr_ + ringOffset) : nullptr;
    outSlice.isSpill = false;
    return GSGlRingAllocStatus::Ok;
}

GSGlRingAllocStatus GSGlRingBuffer::UploadSpill(GSGlRingPurpose purpose,
                                                const void *data,
                                                uint32_t byteSize,
                                                GSGlRingSlice &outSlice)
{
    outSlice = GSGlRingSlice{};

    if (device_ == nullptr || !device_->IsReady())
    {
        return GSGlRingAllocStatus::DeviceLost;
    }
    if (data == nullptr || byteSize == 0u)
    {
        return GSGlRingAllocStatus::InvalidRequest;
    }

    GSGlUint &targetVbo = (purpose == GSGlRingPurpose::Shuffle) ? shuffleSpillVbo_ : drawSpillVbo_;
    uint32_t &targetCap = (purpose == GSGlRingPurpose::Shuffle) ? shuffleSpillCapacity_ : drawSpillCapacity_;

    const GSGlProcs &gl = device_->Procs();
    gl.BindBuffer(gs_gl_const::kArrayBuffer, targetVbo);
    // 溢出通道按需扩容或整块 orphan，绝不回绕覆盖主环在途数据
    const uint32_t allocBytes = AlignUpPow2(std::max(byteSize, 65536u), 4096u);
    if (allocBytes > targetCap)
    {
        targetCap = allocBytes;
    }
    gl.BufferData(gs_gl_const::kArrayBuffer, static_cast<GSGlSizeiptr>(targetCap), nullptr, gs_gl_const::kStreamDraw);
    gl.BufferSubData(gs_gl_const::kArrayBuffer, 0, static_cast<GSGlSizeiptr>(byteSize), data);
    gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);

    if (device_->CheckAndHandleContextLoss())
    {
        return GSGlRingAllocStatus::DeviceLost;
    }

    ++stats_.spillUploads;
    stats_.totalBytesUploaded += byteSize;

    outSlice.vbo = targetVbo;
    outSlice.byteOffset = 0u;
    outSlice.byteSize = byteSize;
    outSlice.cpuPtr = nullptr;
    outSlice.isSpill = true;
    return GSGlRingAllocStatus::Ok;
}

void GSGlRingBuffer::FenceCurrentSegment() noexcept
{
    if (device_ == nullptr || !device_->IsReady() || !device_->Caps().hasSync)
    {
        return;
    }
    const GSGlProcs &gl = device_->Procs();
    Segment &seg = segments_[activeSegment_];
    if (seg.fence != nullptr)
    {
        gl.DeleteSync(seg.fence);
        seg.fence = nullptr;
    }
    seg.fence = gl.FenceSync(gs_gl_const::kSyncGpuCommandsComplete, 0u);
}

void GSGlRingBuffer::BindForVertexDraw(GSGlUint vbo, uint32_t baseByteOffset) noexcept
{
    if (device_ == nullptr || !device_->IsReady() || vbo == 0u)
    {
        return;
    }
    const GSGlProcs &gl = device_->Procs();
    gl.BindVertexArray(vao_);
    // 参数级去重：仅当 VBO 与基址偏移均未变时跳过重复属性指针设置
    if (lastBoundVbo_ != vbo || lastBoundBaseOffset_ != baseByteOffset)
    {
        SetupVaoAttribLayout(vbo, baseByteOffset);
        lastBoundVbo_ = vbo;
        lastBoundBaseOffset_ = baseByteOffset;
    }
}

bool GSGlRingBuffer::AdvanceSegmentLocked() noexcept
{
    activeSegment_ = (activeSegment_ + 1u) % kNumSegments;
    segmentCursor_ = 0u;
    ++stats_.segmentWraps;

    Segment &nextSeg = segments_[activeSegment_];
    if (nextSeg.fence != nullptr)
    {
        if (!WaitSegmentFence(nextSeg))
        {
            return false;
        }
        const GSGlProcs &gl = device_->Procs();
        gl.DeleteSync(nextSeg.fence);
        nextSeg.fence = nullptr;
    }
    else if (mode_ == GSGlRingMode::SubDataOrphan && activeSegment_ == 0u)
    {
        // 无 sync 的最保守降级路径：回绕到段 0 时执行一次整块 orphan
        const GSGlProcs &gl = device_->Procs();
        gl.BindBuffer(gs_gl_const::kArrayBuffer, ringVbo_);
        gl.BufferData(gs_gl_const::kArrayBuffer, static_cast<GSGlSizeiptr>(totalBytes_),
                      nullptr, gs_gl_const::kStreamDraw);
        gl.BindBuffer(gs_gl_const::kArrayBuffer, 0u);
    }

    return !device_->CheckAndHandleContextLoss();
}

bool GSGlRingBuffer::WaitSegmentFence(Segment &seg) noexcept
{
    if (seg.fence == nullptr || device_ == nullptr || !device_->IsReady())
    {
        return true;
    }
    const GSGlProcs &gl = device_->Procs();
    GSGlEnum res = gl.ClientWaitSync(seg.fence, 0u, 0ull);
    if (res == gs_gl_const::kAlreadySignaled || res == gs_gl_const::kConditionSatisfied)
    {
        return true;
    }
    ++stats_.fenceWaits;
    res = gl.ClientWaitSync(seg.fence, gs_gl_const::kSyncFlushCommandsBit, kRingFenceTimeoutNs);
    if (res == gs_gl_const::kAlreadySignaled || res == gs_gl_const::kConditionSatisfied)
    {
        return true;
    }
    device_->MarkDeviceLost("ring segment fence wait failed or timed out");
    return false;
}

void GSGlRingBuffer::SetupVaoAttribLayout(GSGlUint vbo, uint32_t baseByteOffset) noexcept
{
    const GSGlProcs &gl = device_->Procs();
    gl.BindBuffer(gs_gl_const::kArrayBuffer, vbo);

    constexpr GSGlSizei kStride = static_cast<GSGlSizei>(sizeof(GSGlVertex));
    gl.VertexAttribPointer(0u, 4, gs_gl_const::kFloat, 0u, kStride,
                           reinterpret_cast<const void *>(static_cast<std::uintptr_t>(baseByteOffset + offsetof(GSGlVertex, x))));
    gl.VertexAttribPointer(1u, 2, gs_gl_const::kFloat, 0u, kStride,
                           reinterpret_cast<const void *>(static_cast<std::uintptr_t>(baseByteOffset + offsetof(GSGlVertex, s))));
    gl.VertexAttribIPointer(2u, 2, kGlUnsignedInt, kStride,
                            reinterpret_cast<const void *>(static_cast<std::uintptr_t>(baseByteOffset + offsetof(GSGlVertex, rgba))));
    gl.VertexAttribPointer(3u, 2, gs_gl_const::kFloat, 0u, kStride,
                           reinterpret_cast<const void *>(static_cast<std::uintptr_t>(baseByteOffset + offsetof(GSGlVertex, uvScaleX))));
}