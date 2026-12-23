#pragma once

#include "gs_gl_device.h"
#include "runtime/gs/glhw/gs_gl_config.h"

#include <array>
#include <cstddef>
#include <cstdint>

// 16B 对齐顶点结构（禁止拿 sizeof(Vertex) 当 alignment；对齐量必须为 2 的幂且 >= 16B）
struct alignas(16) GSGlVertex
{
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float q = 1.0f;

    float s = 0.0f;
    float t = 0.0f;
    uint32_t rgba = 0u;
    uint32_t fogAndFlags = 0u;

    float uvScaleX = 1.0f;
    float uvScaleY = 1.0f;
    uint32_t pad0 = 0u;
    uint32_t pad1 = 0u;
};

static_assert(alignof(GSGlVertex) == 16u, "GSGlVertex must be 16-byte aligned");
static_assert(sizeof(GSGlVertex) == 48u, "GSGlVertex size must be 48 bytes (multiple of 16B)");

enum class GSGlRingMode : uint8_t
{
    SubDataOrphan = 0,      // GL 3.3 最保守路径：BufferSubData + 回绕时整段 orphan
    MapUnsyncFenced = 1,    // GL 3.3 默认路径：4 段 GLsync 围栏 + MapBufferRange(WRITE|UNSYNCHRONIZED)
    // [待实测 / 未验证路径，默认 OFF] GL 4.4 / ARB_buffer_storage 持久一致映射
    PersistentCoherent = 2,
};

enum class GSGlRingAllocStatus : uint8_t
{
    Ok = 0,
    Overflow = 1,       // 显式溢出：绝不擅自回绕越界覆盖映射尾部，由调用方转入 spill VBO
    DeviceLost = 2,
    InvalidRequest = 3,
};

enum class GSGlRingPurpose : uint8_t
{
    Draw = 0,           // 绘制顶点溢出时走独立 drawSpillVbo_
    Shuffle = 1,        // 重排/后处理溢出时走独立 shuffleSpillVbo_
};

struct GSGlRingSlice
{
    GSGlUint vbo = 0u;
    uint32_t byteOffset = 0u;
    uint32_t byteSize = 0u;
    void *cpuPtr = nullptr; // 仅 PersistentCoherent 或已映射区有效；SubData 路径由 UploadVertices 写入
    bool isSpill = false;
};

struct GSGlRingStats
{
    uint64_t totalAllocations = 0u;
    uint64_t totalBytesUploaded = 0u;
    uint64_t segmentWraps = 0u;
    uint64_t fenceWaits = 0u;
    uint64_t overflowCount = 0u;
    uint64_t spillUploads = 0u;
};

class GSGlRingBuffer
{
public:
    static constexpr uint32_t kNumSegments = 4u;
    static constexpr uint32_t kMinAlignment = 16u;

    GSGlRingBuffer() = default;
    ~GSGlRingBuffer();

    GSGlRingBuffer(const GSGlRingBuffer &) = delete;
    GSGlRingBuffer &operator=(const GSGlRingBuffer &) = delete;

    bool Initialize(GSGlDevice &device, const GSGlConfig &config);
    void Shutdown() noexcept;
    void Reset();

    GSGlRingMode ActiveMode() const noexcept { return mode_; }
    uint32_t TotalCapacityBytes() const noexcept { return totalBytes_; }
    uint32_t SegmentCapacityBytes() const noexcept { return segmentBytes_; }
    GSGlUint Vao() const noexcept { return vao_; }
    const GSGlRingStats &Stats() const noexcept { return stats_; }
    void ResetStats() noexcept { stats_ = GSGlRingStats{}; }

    // 写入顶点流：优先写入主环（16B 对齐、围栏防 GPU 未读覆盖）；
    // 若单次请求超过段容量或无法安全推进，返回 Overflow 并由 UploadSpill 接管，绝不越界回绕。
    GSGlRingAllocStatus UploadVertices(const GSGlVertex *vertices,
                                       uint32_t vertexCount,
                                       uint32_t alignmentBytes,
                                       GSGlRingSlice &outSlice);

    // 溢出安全通道：绘制路径写入 drawSpillVbo_，shuffle 路径写入 shuffleSpillVbo_
    GSGlRingAllocStatus UploadSpill(GSGlRingPurpose purpose,
                                    const void *data,
                                    uint32_t byteSize,
                                    GSGlRingSlice &outSlice);

    // 在完成一批 Draw 后记录当前段 GPU 读取围栏，保护后续回绕不覆盖在途顶点
    void FenceCurrentSegment() noexcept;

    // 绑定 VAO 并将目标 VBO 的顶点属性指针指向 baseByteOffset（不跳过必要绑定）
    void BindForVertexDraw(GSGlUint vbo, uint32_t baseByteOffset) noexcept;

private:
    struct Segment
    {
        uint32_t baseOffset = 0u;
        GSGlSync fence = nullptr;
    };

    bool AdvanceSegmentLocked() noexcept;
    bool WaitSegmentFence(Segment &seg) noexcept;
    void SetupVaoAttribLayout(GSGlUint vbo, uint32_t baseByteOffset) noexcept;

    GSGlDevice *device_ = nullptr;
    GSGlRingMode mode_ = GSGlRingMode::MapUnsyncFenced;

    GSGlUint ringVbo_ = 0u;
    GSGlUint drawSpillVbo_ = 0u;
    GSGlUint shuffleSpillVbo_ = 0u;
    GSGlUint vao_ = 0u;

    uint32_t drawSpillCapacity_ = 0u;
    uint32_t shuffleSpillCapacity_ = 0u;

    uint32_t totalBytes_ = 0u;
    uint32_t segmentBytes_ = 0u;
    uint32_t activeSegment_ = 0u;
    uint32_t segmentCursor_ = 0u;

    uint8_t *persistentBasePtr_ = nullptr;
    std::array<Segment, kNumSegments> segments_{};

    // 参数级绑定去重（仅记录当前 VAO 所绑定的 VBO 与偏移）
    GSGlUint lastBoundVbo_ = 0u;
    uint32_t lastBoundBaseOffset_ = 0xFFFFFFFFu;
    GSGlRingStats stats_{};
};