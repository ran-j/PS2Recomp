#pragma once

#include "gs_gl_device.h"
#include "gs_gl_pages.h"
#include "gs_gl_ring.h"
#include "gs_gl_vram.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/glhw/gs_gl_hw_backend.h"
#include "runtime/gs/glhw/gs_gl_config.h"

#include <array>
#include <cstdint>
#include <vector>

// -----------------------------------------------------------------------------
// PS2 GS 寄存器位域解码（严格对应 gs_types.h GSContext 字段）
// -----------------------------------------------------------------------------
struct GSGlDecodedTest
{
    bool ate = false;
    uint8_t atst = 0u;
    uint8_t aref = 0u;
    uint8_t afail = 0u;
    bool date = false;
    bool datm = false;
    bool zte = false;
    uint8_t ztst = 0u;
};

struct GSGlDecodedAlpha
{
    uint8_t a = 0u;   // csel / A: 0=Cs, 1=Cd, 2=0
    uint8_t b = 0u;   // B: 0=Cs, 1=Cd, 2=0
    uint8_t c = 0u;   // asel / C: 0=As, 1=Ad, 2=FIX
    uint8_t d = 0u;   // D: 0=Cs, 1=Cd, 2=0
    uint8_t fix = 0u; // 8-bit 固定 Alpha（0x80 == 1.0）
};

struct GSGlDecodedClamp
{
    uint8_t wms = 0u;
    uint8_t wmt = 0u;
    uint16_t minu = 0u;
    uint16_t maxu = 0u;
    uint16_t minv = 0u;
    uint16_t maxv = 0u;
};

enum class GSGlAlphaKind : uint8_t
{
    Disabled = 0,
    SrcAlphaInvSrcAlpha = 1, // (Cs - Cd) * As + Cd
    AdditiveSrcAlpha = 2,    // (Cs - 0)  * As + Cd
    FixAlphaBlend = 3,       // (Cs - Cd) * FIX + Cd
    AdditiveFixAlpha = 4,    // (Cs - 0)  * FIX + Cd
    ReverseSubSrcAlpha = 5,  // (0  - Cs) * As + Cd
    Unsupported = 255,
};

struct GSGlBlendMapping
{
    GSGlAlphaKind kind = GSGlAlphaKind::Disabled;
    GSGlEnum eqRgb = 0x8006u;   // GL_FUNC_ADD
    GSGlEnum eqAlpha = 0x8006u; // GL_FUNC_ADD
    GSGlEnum srcRgb = 1u;       // GL_ONE
    GSGlEnum dstRgb = 0u;       // GL_ZERO
    GSGlEnum srcAlpha = 1u;     // GL_ONE
    GSGlEnum dstAlpha = 0u;     // GL_ZERO
    float constAlpha = 1.0f;
};

struct GSGlBbox
{
    uint32_t x0 = 0u;
    uint32_t y0 = 0u;
    uint32_t x1 = 0u;
    uint32_t y1 = 0u;

    bool Empty() const noexcept { return x1 <= x0 || y1 <= y0; }

    void Expand(const GSGlBbox &other) noexcept
    {
        if (other.Empty())
        {
            return;
        }
        if (Empty())
        {
            *this = other;
            return;
        }
        x0 = (other.x0 < x0) ? other.x0 : x0;
        y0 = (other.y0 < y0) ? other.y0 : y0;
        x1 = (other.x1 > x1) ? other.x1 : x1;
        y1 = (other.y1 > y1) ? other.y1 : y1;
    }
};

// -----------------------------------------------------------------------------
// 完整合批状态键（严格遵守第 E.2：同一次 Draw 只能有一套 OM/深度/混合/纹理状态）
// -----------------------------------------------------------------------------
struct GSGlBatchKey
{
    // 帧缓冲与裁剪
    uint32_t fbp = 0u;
    uint32_t fbw = 0u;
    uint8_t fpsm = 0u;
    uint32_t fbmsk = 0u;
    uint16_t scissorX0 = 0u;
    uint16_t scissorY0 = 0u;
    uint16_t scissorX1 = 0u;
    uint16_t scissorY1 = 0u;
    uint16_t xyOffX = 0u; // XYOFFSET (12.4 定点，存原始位域；变换层按 /16 扣减)
    uint16_t xyOffY = 0u;
    uint64_t fba = 0u;
    uint64_t scanmsk = 0u;

    // 深度配置
    uint32_t zbp = 0u;
    uint8_t zpsm = 0u;
    uint8_t zte = 0u;
    uint8_t ztst = 0u;
    uint8_t zmask = 0u;

    // Alpha 测试与目的 Alpha 测试
    uint8_t ate = 0u;
    uint8_t atst = 0u;
    uint8_t aref = 0u;
    uint8_t afail = 0u;
    uint8_t date = 0u;
    uint8_t datm = 0u;
    uint8_t pabe = 0u;

    // 混合与颜色处理
    uint8_t abe = 0u;
    GSGlAlphaKind alphaKind = GSGlAlphaKind::Disabled;
    uint8_t csel = 0u; // ALPHA.A
    uint8_t bsel = 0u; // ALPHA.B
    uint8_t asel = 0u; // ALPHA.C
    uint8_t dsel = 0u; // ALPHA.D
    uint8_t alphaFix = 0u;
    uint8_t fge = 0u;
    uint8_t fogR = 0u;
    uint8_t fogG = 0u;
    uint8_t fogB = 0u;
    uint64_t colclamp = 0u;
    uint64_t dthe = 0u;
    uint64_t dimx = 0u;

    // 图元与纹理配置（含 CLUT 槽与失效序号，避免 CLUT 刷新后错误合批）
    uint8_t iip = 0u;
    uint8_t tme = 0u;
    uint8_t fst = 0u;
    uint8_t aa1 = 0u;
    uint8_t linearFilter = 0u;
    uint32_t tbp0 = 0u;
    uint8_t tbw = 0u;
    uint8_t tpsm = 0u;
    uint8_t tw = 0u;
    uint8_t th = 0u;
    uint8_t tcc = 0u;
    uint8_t tfx = 0u;
    uint32_t cbp = 0u;
    uint8_t cpsm = 0u;
    uint8_t csm = 0u;
    uint8_t csa = 0u;
    uint64_t clamp = 0u;
    uint8_t ta0 = 0u;
    uint8_t ta1 = 0u;
    uint8_t aem = 0u;
    uint8_t clutSlot = 0u;
    uint64_t clutEpoch = 0u;
    uint64_t texCacheEpoch = 0u;

    bool operator==(const GSGlBatchKey &o) const noexcept;
    bool operator!=(const GSGlBatchKey &o) const noexcept { return !(*this == o); }
};

struct GSGlEvalResult
{
    bool accepted = false;
    GSGlRejectReason rejectReason = GSGlRejectReason::None;
    GSGlBatchKey key{};
    GSGlBlendMapping blend{};
    GSGlBbox clippedBbox{};
    GSGlPageSet targetPages{};
    std::array<GSGlVertex, 6u> expandedVerts{};
    uint32_t expandedVertCount = 0u;
    uint8_t colorMaskBits = 0x0Fu; // bit0=R, bit1=G, bit2=B, bit3=A
};

// 批次边界触发原因（明确排空与上传顺序）
enum class GSGlFlushBoundary : uint8_t
{
    StateChange = 0,
    VramHazard = 1,       // FBP/ZBP/CLUT/纹理/Transfer 冲突
    BatchFull = 2,
    SoftOverlapSplit = 3, // 仅 ImageStore 软路径冲突拆批；FboBlit 路径不因 bbox 重叠拆批
    ExplicitFlush = 4,
    PresentBoundary = 5,
    FallbackPreSync = 6,
};

struct GSGlBatchStats
{
    uint64_t batchesFlushed = 0u;
    uint64_t primsMerged = 0u;
    uint64_t ringOverflows = 0u;
    uint64_t fallbackBatches = 0u;
    uint64_t culledPrims = 0u;
    uint64_t stateChangeFlushes = 0u;
    uint64_t softConflictSplits = 0u;
};

// 合批队列结构（gs_gl_hw_backend.h 中前向声明的 struct GSGlBatchQueue 的完整定义）
struct GSGlBatchQueue
{
    bool active = false;
    GSGlBatchKey key{};
    GSGlBlendMapping blend{};
    uint8_t colorMaskBits = 0x0Fu;
    GSGlBbox batchBbox{};
    GSGlPageSet touchedPages{};
    uint32_t primCount = 0u;
    uint32_t maxVertices = 12288u;
    std::vector<GSGlVertex> vertices;
    GSGlBatchStats stats{};

    void ResetQueue() noexcept
    {
        active = false;
        batchBbox = GSGlBbox{};
        touchedPages.Clear();
        primCount = 0u;
        vertices.clear();
    }

    bool CanAppend(const GSGlEvalResult &eval, GSGlWriteMode writeMode) const noexcept;
    void Append(const GSGlEvalResult &eval);
};

// -----------------------------------------------------------------------------
// 参数级状态去重器（严格遵守第 E.8：只对具体 GL 调用参数去重，不做整条管线跳过 setter）
// -----------------------------------------------------------------------------
class GSGlStateTracker
{
public:
    void InvalidateAll() noexcept;

    void UseProgram(const GSGlProcs &gl, GSGlUint program) noexcept;
    void BindVao(const GSGlProcs &gl, GSGlUint vao) noexcept;
    void BindArrayBuffer(const GSGlProcs &gl, GSGlUint vbo) noexcept;
    void SetViewport(const GSGlProcs &gl, GSGlInt x, GSGlInt y, GSGlSizei w, GSGlSizei h) noexcept;
    void SetScissor(const GSGlProcs &gl, bool enable, GSGlInt x, GSGlInt y, GSGlSizei w, GSGlSizei h) noexcept;
    void SetCullDisabled(const GSGlProcs &gl) noexcept;
    void SetColorMask(const GSGlProcs &gl, uint8_t maskBits) noexcept;
    void SetBlend(const GSGlProcs &gl, const GSGlBlendMapping &blend) noexcept;
    void SetDepthDisabled(const GSGlProcs &gl) noexcept;

private:
    bool programValid_ = false;
    GSGlUint program_ = 0u;

    bool vaoValid_ = false;
    GSGlUint vao_ = 0u;

    bool arrayBufValid_ = false;
    GSGlUint arrayBuf_ = 0u;

    bool viewportValid_ = false;
    GSGlInt vpX_ = 0;
    GSGlInt vpY_ = 0;
    GSGlSizei vpW_ = 0;
    GSGlSizei vpH_ = 0;

    bool scissorValid_ = false;
    bool scissorEnabled_ = false;
    GSGlInt scX_ = 0;
    GSGlInt scY_ = 0;
    GSGlSizei scW_ = 0;
    GSGlSizei scH_ = 0;

    bool cullDisabledKnown_ = false;

    bool colorMaskValid_ = false;
    uint8_t colorMaskBits_ = 0x0Fu;

    bool blendEnableValid_ = false; // 仅守卫 GL_BLEND 开关状态
    bool blendParamsValid_ = false; // 独立守卫 BlendEquation / BlendFunc / BlendColor 参数
    bool blendEnabled_ = false;
    GSGlEnum eqRgb_ = 0u;
    GSGlEnum eqAlpha_ = 0u;
    GSGlEnum srcRgb_ = 0u;
    GSGlEnum dstRgb_ = 0u;
    GSGlEnum srcAlpha_ = 0u;
    GSGlEnum dstAlpha_ = 0u;
    float constAlpha_ = -1.0f;       // 哨兵初值，杜绝与 FIX=0x80(1.0f) 误判命中

    bool depthDisabledKnown_ = false;
};

GSGlDecodedTest DecodeGsTestReg(uint64_t test) noexcept;
GSGlDecodedAlpha DecodeGsAlphaReg(uint64_t alpha) noexcept;
GSGlDecodedClamp DecodeGsClampReg(uint64_t clamp) noexcept;
GSGlBlendMapping MapGsAlphaBlend(bool abe, const GSGlDecodedAlpha &alpha,
                                 bool useDualSource = false) noexcept;

GSGlEvalResult EvaluateGlBatch(const GSPrimitiveBatch &batch,
                               const GSGlConfig &config,
                               uint8_t activeClutSlot,
                               uint64_t clutEpoch,
                               uint64_t texCacheEpoch,
                               bool dualSourceActive = false) noexcept;