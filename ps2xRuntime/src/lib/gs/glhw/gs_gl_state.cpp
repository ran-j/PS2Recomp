#include "gs_gl_state.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace
{
constexpr GSGlEnum kGlCullFace = 0x0B44u;
constexpr GSGlEnum kGlFuncAdd = 0x8006u;
constexpr GSGlEnum kGlFuncReverseSubtract = 0x800Bu;
constexpr GSGlEnum kGlZero = 0u;
constexpr GSGlEnum kGlOne = 1u;
constexpr GSGlEnum kGlSrcAlpha = 0x0302u;
constexpr GSGlEnum kGlOneMinusSrcAlpha = 0x0303u;
constexpr GSGlEnum kGlConstantAlpha = 0x8003u;
constexpr GSGlEnum kGlOneMinusConstantAlpha = 0x8004u;
constexpr GSGlEnum kGlSrc1Alpha = 0x8589u;
constexpr GSGlEnum kGlOneMinusSrc1Alpha = 0x88FBu;

uint32_t PackRgba8(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept
{
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8u) |
           (static_cast<uint32_t>(b) << 16u) |
           (static_cast<uint32_t>(a) << 24u);
}

bool MapFrameMaskToColorMask(uint32_t fbmsk, uint8_t psm, uint8_t &outMaskBits) noexcept
{
    if (fbmsk == 0u)
    {
        outMaskBits = (psm == GS_PSM_CT24) ? 0x07u : 0x0Fu;
        return true;
    }
    if (psm == GS_PSM_CT32 || psm == GS_PSM_CT24)
    {
        const uint32_t rMask = fbmsk & 0x000000FFu;
        const uint32_t gMask = (fbmsk >> 8u) & 0x000000FFu;
        const uint32_t bMask = (fbmsk >> 16u) & 0x000000FFu;
        const uint32_t aMask = (fbmsk >> 24u) & 0x000000FFu;

        // 仅允许按整通道全开(0x00)或全禁(0xFF)映射到 glColorMask；部分位掩码回退 CPU
        const bool rClean = (rMask == 0x00u || rMask == 0xFFu);
        const bool gClean = (gMask == 0x00u || gMask == 0xFFu);
        const bool bClean = (bMask == 0x00u || bMask == 0xFFu);
        const bool aClean = (psm == GS_PSM_CT24) || (aMask == 0x00u || aMask == 0xFFu);
        if (!rClean || !gClean || !bClean || !aClean)
        {
            return false;
        }
        outMaskBits = 0u;
        if (rMask == 0x00u)
        {
            outMaskBits |= 0x01u;
        }
        if (gMask == 0x00u)
        {
            outMaskBits |= 0x02u;
        }
        if (bMask == 0x00u)
        {
            outMaskBits |= 0x04u;
        }
        if (psm == GS_PSM_CT32 && aMask == 0x00u)
        {
            outMaskBits |= 0x08u;
        }
        return true;
    }
    return false;
}

GSGlVertex BuildVertex(const GSVertex &src, const GSDrawState &state, const GSVertex &flatColorSrc) noexcept
{
    GSGlVertex v{};
    v.x = src.x;
    v.y = src.y;
    v.z = static_cast<float>(src.z);
    v.q = state.prim.fst ? 1.0f : src.q;

    if (state.prim.fst)
    {
        // FST=1: 12.4 定点 UV 像素坐标
        v.s = static_cast<float>(src.u) * (1.0f / 16.0f);
        v.t = static_cast<float>(src.v) * (1.0f / 16.0f);
    }
    else
    {
        v.s = src.s;
        v.t = src.t;
    }

    const GSVertex &c = state.prim.iip ? src : flatColorSrc;
    v.rgba = PackRgba8(c.r, c.g, c.b, c.a);
    v.fogAndFlags = static_cast<uint32_t>(src.fog);
    v.uvScaleX = static_cast<float>(std::max<uint16_t>(1u, state.textureWidth));
    v.uvScaleY = static_cast<float>(std::max<uint16_t>(1u, state.textureHeight));
    return v;
}
} // namespace

GSGlDecodedTest DecodeGsTestReg(uint64_t test) noexcept
{
    GSGlDecodedTest d{};
    d.ate = (test & 0x1ull) != 0ull;
    d.atst = static_cast<uint8_t>((test >> 1u) & 0x7ull);
    d.aref = static_cast<uint8_t>((test >> 4u) & 0xFFull);
    d.afail = static_cast<uint8_t>((test >> 12u) & 0x3ull);
    d.date = ((test >> 14u) & 0x1ull) != 0ull;
    d.datm = ((test >> 15u) & 0x1ull) != 0ull;
    d.zte = ((test >> 16u) & 0x1ull) != 0ull;
    d.ztst = static_cast<uint8_t>((test >> 17u) & 0x3ull);
    return d;
}

GSGlDecodedAlpha DecodeGsAlphaReg(uint64_t alpha) noexcept
{
    GSGlDecodedAlpha d{};
    d.a = static_cast<uint8_t>(alpha & 0x3ull);
    d.b = static_cast<uint8_t>((alpha >> 2u) & 0x3ull);
    d.c = static_cast<uint8_t>((alpha >> 4u) & 0x3ull);
    d.d = static_cast<uint8_t>((alpha >> 6u) & 0x3ull);
    d.fix = static_cast<uint8_t>((alpha >> 32u) & 0xFFull);
    return d;
}

GSGlDecodedClamp DecodeGsClampReg(uint64_t clamp) noexcept
{
    GSGlDecodedClamp d{};
    d.wms = static_cast<uint8_t>(clamp & 0x3ull);
    d.wmt = static_cast<uint8_t>((clamp >> 2u) & 0x3ull);
    d.minu = static_cast<uint16_t>((clamp >> 4u) & 0x3FFull);
    d.maxu = static_cast<uint16_t>((clamp >> 14u) & 0x3FFull);
    d.minv = static_cast<uint16_t>((clamp >> 24u) & 0x3FFull);
    d.maxv = static_cast<uint16_t>((clamp >> 34u) & 0x3FFull);
    return d;
}

GSGlBlendMapping MapGsAlphaBlend(bool abe, const GSGlDecodedAlpha &alpha,
                                 bool useDualSource) noexcept
{
    GSGlBlendMapping m{};
    if (!abe)
    {
        m.kind = GSGlAlphaKind::Disabled;
        return m;
    }

    // B5：FIX > 128 在 PS2 上对应 >1.0 倍率，GL GL_CONSTANT_ALPHA 无法精确表达，必须回退 CPU
    if (alpha.c == 2u && alpha.fix > 128u)
    {
        m.kind = GSGlAlphaKind::Unsupported;
        return m;
    }

    const float fixNorm = static_cast<float>(alpha.fix) / 128.0f;
    const GSGlEnum srcA = useDualSource ? kGlSrc1Alpha : kGlSrcAlpha;
    const GSGlEnum invSrcA = useDualSource ? kGlOneMinusSrc1Alpha : kGlOneMinusSrcAlpha;

    if (alpha.a == 0u && alpha.b == 1u && alpha.c == 0u && alpha.d == 1u)
    {
        m.kind = GSGlAlphaKind::SrcAlphaInvSrcAlpha;
        m.eqRgb = kGlFuncAdd;
        m.eqAlpha = kGlFuncAdd;
        m.srcRgb = srcA;
        m.dstRgb = invSrcA;
        m.srcAlpha = kGlOne;
        m.dstAlpha = kGlZero;
        return m;
    }
    if (alpha.a == 0u && alpha.b == 2u && alpha.c == 0u && alpha.d == 1u)
    {
        m.kind = GSGlAlphaKind::AdditiveSrcAlpha;
        m.eqRgb = kGlFuncAdd;
        m.eqAlpha = kGlFuncAdd;
        m.srcRgb = srcA;
        m.dstRgb = kGlOne;
        m.srcAlpha = kGlOne;
        m.dstAlpha = kGlZero;
        return m;
    }
    if (alpha.a == 0u && alpha.b == 1u && alpha.c == 2u && alpha.d == 1u)
    {
        m.kind = GSGlAlphaKind::FixAlphaBlend;
        m.eqRgb = kGlFuncAdd;
        m.eqAlpha = kGlFuncAdd;
        m.srcRgb = kGlConstantAlpha;
        m.dstRgb = kGlOneMinusConstantAlpha;
        m.srcAlpha = kGlOne;
        m.dstAlpha = kGlZero;
        m.constAlpha = fixNorm;
        return m;
    }
    if (alpha.a == 0u && alpha.b == 2u && alpha.c == 2u && alpha.d == 1u)
    {
        m.kind = GSGlAlphaKind::AdditiveFixAlpha;
        m.eqRgb = kGlFuncAdd;
        m.eqAlpha = kGlFuncAdd;
        m.srcRgb = kGlConstantAlpha;
        m.dstRgb = kGlOne;
        m.srcAlpha = kGlOne;
        m.dstAlpha = kGlZero;
        m.constAlpha = fixNorm;
        return m;
    }
    if (alpha.a == 2u && alpha.b == 0u && alpha.c == 0u && alpha.d == 1u)
    {
        m.kind = GSGlAlphaKind::ReverseSubSrcAlpha;
        m.eqRgb = kGlFuncReverseSubtract;
        m.eqAlpha = kGlFuncAdd;
        m.srcRgb = srcA;
        m.dstRgb = kGlOne;
        m.srcAlpha = kGlOne;
        m.dstAlpha = kGlZero;
        return m;
    }

    m.kind = GSGlAlphaKind::Unsupported;
    return m;
}

bool GSGlBatchKey::operator==(const GSGlBatchKey &o) const noexcept
{
    return fbp == o.fbp && fbw == o.fbw && fpsm == o.fpsm && fbmsk == o.fbmsk &&
           scissorX0 == o.scissorX0 && scissorY0 == o.scissorY0 &&
           scissorX1 == o.scissorX1 && scissorY1 == o.scissorY1 &&
           xyOffX == o.xyOffX && xyOffY == o.xyOffY &&
           fba == o.fba && scanmsk == o.scanmsk &&
           zbp == o.zbp && zpsm == o.zpsm && zte == o.zte && ztst == o.ztst && zmask == o.zmask &&
           ate == o.ate && atst == o.atst && aref == o.aref && afail == o.afail &&
           date == o.date && datm == o.datm && pabe == o.pabe &&
           abe == o.abe && alphaKind == o.alphaKind &&
           csel == o.csel && bsel == o.bsel && asel == o.asel && dsel == o.dsel && alphaFix == o.alphaFix &&
           fge == o.fge && fogR == o.fogR && fogG == o.fogG && fogB == o.fogB &&
           colclamp == o.colclamp && dthe == o.dthe && dimx == o.dimx &&
           iip == o.iip && tme == o.tme && fst == o.fst && aa1 == o.aa1 && linearFilter == o.linearFilter &&
           tbp0 == o.tbp0 && tbw == o.tbw && tpsm == o.tpsm && tw == o.tw && th == o.th &&
           tcc == o.tcc && tfx == o.tfx && cbp == o.cbp && cpsm == o.cpsm && csm == o.csm && csa == o.csa &&
           clamp == o.clamp && ta0 == o.ta0 && ta1 == o.ta1 && aem == o.aem &&
           clutSlot == o.clutSlot && clutEpoch == o.clutEpoch && texCacheEpoch == o.texCacheEpoch;
}

bool GSGlBatchQueue::CanAppend(const GSGlEvalResult &eval, GSGlWriteMode writeMode) const noexcept
{
    if (!active)
    {
        return true;
    }
    if (key != eval.key)
    {
        return false;
    }
    if (vertices.size() + eval.expandedVertCount > maxVertices)
    {
        return false;
    }
    // 第 E.3：FboBlit 硬件光栅路径由 ROP/Early-Z 保序，不因 bbox 重叠拆批；
    // 仅 ImageStore 软路径保留页冲突拆批。
    if (writeMode == GSGlWriteMode::ImageStore && touchedPages.Intersects(eval.targetPages))
    {
        return false;
    }
    return true;
}

void GSGlBatchQueue::Append(const GSGlEvalResult &eval)
{
    if (!active)
    {
        active = true;
        key = eval.key;
        blend = eval.blend;
        colorMaskBits = eval.colorMaskBits;
        batchBbox = eval.clippedBbox;
        touchedPages = eval.targetPages;
        primCount = 0u;
    }
    else
    {
        batchBbox.Expand(eval.clippedBbox);
        touchedPages.UnionWith(eval.targetPages);
    }

    for (uint32_t i = 0u; i < eval.expandedVertCount; ++i)
    {
        vertices.push_back(eval.expandedVerts[i]);
    }
    ++primCount;
}

GSGlEvalResult EvaluateGlBatch(const GSPrimitiveBatch &batch,
                               const GSGlConfig &config,
                               uint8_t activeClutSlot,
                               uint64_t clutEpoch,
                               uint64_t texCacheEpoch,
                               bool dualSourceActive) noexcept
{
    GSGlEvalResult res{};
    const GSDrawState &st = batch.state;
    const GSContext &ctx = st.context;
    const bool isSprite = (st.prim.type == GS_PRIM_SPRITE);

    // round4 拓扑展开（PS2X_GL_TOPO_EXPAND=0 可回退到只放行 TRIANGLE）：
    // strip/fan/SPRITE 在准入侧展开为 GL_TRIANGLES 顶点流；展开后顶点数受 expandedVerts[6] 上限约束，
    // 超出即保序回退 CPU。GL 侧 cull 已禁用（SetCullDisabled），绕序不影响可见性。
    static const bool topoExpand = []() noexcept
    {
        const char *raw = std::getenv("PS2X_GL_TOPO_EXPAND");
        if (raw != nullptr && (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "false") == 0))
            return false;
        return true;
    }();

    // 1) 图元类型与顶点数校验
    const bool isTri = (st.prim.type == GS_PRIM_TRIANGLE);
    const bool isStrip = (st.prim.type == GS_PRIM_TRISTRIP);
    const bool isFan = (st.prim.type == GS_PRIM_TRIFAN);
    if (!isTri && !(topoExpand && (isStrip || isFan || isSprite)))
    {
        res.rejectReason = GSGlRejectReason::UnsupportedPrimType;
        return res;
    }
    if (isSprite)
    {
        if (batch.vertexCount != 2u)
        {
            res.rejectReason = GSGlRejectReason::InvalidVertexCount;
            return res;
        }
    }
    else if (isStrip || isFan)
    {
        if (batch.vertexCount < 3u || batch.vertexCount > 4u)
        {
            res.rejectReason = GSGlRejectReason::InvalidVertexCount;
            return res;
        }
    }
    else if (batch.vertexCount != 3u)
    {
        res.rejectReason = GSGlRejectReason::InvalidVertexCount;
        return res;
    }
    // round3 A2：xyoffset 在变换层扣减（减号，12.4 定点 -> 像素 = 原始位域/16），
    // 与 GSCpuBackend::DrawTriangle 同一口径；不再因非零 xyoffset 一律回退 CPU。
    // round6 R6-3：与 VS uniform 同口径用精确 float(ofx)*(1/16.0f)，不用 >>4 截断丢低 4 位小数；
    // bbox 转整数像素时下方统一用 floor/ceil 夹紧 scissor。
    const float ofxPx = static_cast<float>(ctx.xyoffset.ofx) * (1.0f / 16.0f);
    const float ofyPx = static_cast<float>(ctx.xyoffset.ofy) * (1.0f / 16.0f);

    // 2) 帧缓冲格式与 fbmsk 校验
    if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24)
    {
        res.rejectReason = GSGlRejectReason::UnsupportedFramePsm;
        return res;
    }
    if (!MapFrameMaskToColorMask(ctx.frame.fbmsk, ctx.frame.psm, res.colorMaskBits))
    {
        res.rejectReason = GSGlRejectReason::UnsupportedFrameMask;
        return res;
    }

    // 3) 特殊光栅特性保守检查（未证明安全一律保序回退 CPU）
    if (st.scanmsk != 0ull || st.dthe != 0ull || st.pabe || ctx.fba != 0ull || st.prim.aa1)
    {
        res.rejectReason = GSGlRejectReason::UnsupportedFogOrDitherOrScanmsk;
        return res;
    }

    // 4) TEST 寄存器（ATE / DATE / ZTE / ZTST / ZMSK）检查
    const GSGlDecodedTest test = DecodeGsTestReg(ctx.test);
    if (test.date)
    {
        res.rejectReason = GSGlRejectReason::UnsupportedDestAlphaTest;
        return res;
    }
    // ATE 仅放行 afail==0（KEEP，等价片元 discard）；FB_ONLY/ZB_ONLY/RGB_ONLY 保序回退
    if (test.ate && test.afail != 0u)
    {
        res.rejectReason = GSGlRejectReason::UnsupportedAlphaTest;
        return res;
    }
    // 遵守 E.13 / E.14：未核实 GSCpuBackend 的 GSZbufReg::zmask 位极性前，enableDepthTest 默认 OFF；
    // 禁止 DepthEnable=TRUE 时用常数 z=0 冒充深度测试。
    // round3 Q1：反深度归一化与深度状态绑定完成前，即使开启 enableDepthTest 也绝不放行
    // GEQUAL(2)/GREATER(3)/NEVER(0)，仅放行 zmask==true 且 (zte==0 || ztst==1(Always))。
    if (!ctx.zbuf.zmask || (test.zte && test.ztst != 1u))
    {
        res.rejectReason = GSGlRejectReason::UnsupportedDepthConfig;
        return res;
    }

    // 5) Alpha 混合检查
    const GSGlDecodedAlpha alpha = DecodeGsAlphaReg(ctx.alpha);
    const bool writesAlpha = (res.colorMaskBits & 0x08u) != 0u;
    const bool effectiveDualSrc = config.enableDualSourceBlend && dualSourceActive;
    res.blend = MapGsAlphaBlend(st.prim.abe, alpha, effectiveDualSrc);
    if (res.blend.kind == GSGlAlphaKind::Unsupported)
    {
        res.rejectReason = GSGlRejectReason::UnsupportedAlphaBlend;
        return res;
    }
    const bool isSrcAlphaBlend = (res.blend.kind == GSGlAlphaKind::SrcAlphaInvSrcAlpha ||
                                  res.blend.kind == GSGlAlphaKind::AdditiveSrcAlpha ||
                                  res.blend.kind == GSGlAlphaKind::ReverseSubSrcAlpha);
    // B5：CT32 写 Alpha 的 SrcAlpha* 混合在未开启双源混合时必须保序回退 CPU，防目的 Alpha 被翻倍破坏
    if (isSrcAlphaBlend && writesAlpha && !effectiveDualSrc)
    {
        res.rejectReason = GSGlRejectReason::UnsupportedAlphaBlend;
        return res;
    }
    // 未纹理化的固定 Alpha 混合中，PS2 源 Alpha>128 会得到 >1 的系数；
    // GL 固定功能/双源输出会饱和到 1.0，无法逐像素等价，保持 CPU 回退。
    if (isSrcAlphaBlend && !st.prim.tme)
    {
        for (uint32_t i = 0u; i < batch.vertexCount; ++i)
        {
            if (batch.vertices[i].a > 0x80u)
            {
                res.rejectReason = GSGlRejectReason::UnsupportedAlphaBlend;
                return res;
            }
        }
    }

    // 6) 纹理配置检查
    if (st.prim.tme)
    {
        const uint8_t psm = ctx.tex0.psm;
        const bool psmOk = (psm == GS_PSM_CT32 || psm == GS_PSM_CT24 ||
                            psm == GS_PSM_CT16 || psm == GS_PSM_CT16S ||
                            psm == GS_PSM_T8 || psm == GS_PSM_T4 ||
                            psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH);
        if (!psmOk)
        {
            res.rejectReason = GSGlRejectReason::UnsupportedTexturePsm;
            return res;
        }
        const GSGlDecodedClamp clamp = DecodeGsClampReg(ctx.clamp);
        // 一期放行 REPEAT(0) / CLAMP(1)，REGION_CLAMP(2) / REGION_REPEAT(3) 保序回退
        if (clamp.wms > 1u || clamp.wmt > 1u)
        {
            res.rejectReason = GSGlRejectReason::UnsupportedTextureClampOrFilter;
            return res;
        }
    }

    // 7) 计算屏幕 bbox 并按 GSScissorReg 掩码精确裁剪/剔除
    const uint32_t vCount = batch.vertexCount;
    // A2：bbox 在 xyoffset 扣减后的屏幕坐标系中计算（与 CPU 后端一致），再按 scissor 掩码。
    float minX = batch.vertices[0].x - ofxPx;
    float maxX = batch.vertices[0].x - ofxPx;
    float minY = batch.vertices[0].y - ofyPx;
    float maxY = batch.vertices[0].y - ofyPx;
    for (uint32_t i = 1u; i < vCount; ++i)
    {
        minX = std::min(minX, batch.vertices[i].x - ofxPx);
        maxX = std::max(maxX, batch.vertices[i].x - ofxPx);
        minY = std::min(minY, batch.vertices[i].y - ofyPx);
        maxY = std::max(maxY, batch.vertices[i].y - ofyPx);
    }

    const int32_t scX0 = static_cast<int32_t>(ctx.scissor.x0);
    const int32_t scY0 = static_cast<int32_t>(ctx.scissor.y0);
    const int32_t scX1 = static_cast<int32_t>(ctx.scissor.x1) + 1;
    const int32_t scY1 = static_cast<int32_t>(ctx.scissor.y1) + 1;

    const int32_t bx0 = std::max(scX0, static_cast<int32_t>(std::floor(minX)));
    const int32_t by0 = std::max(scY0, static_cast<int32_t>(std::floor(minY)));
    const int32_t bx1 = std::min(scX1, static_cast<int32_t>(std::ceil(maxX)));
    const int32_t by1 = std::min(scY1, static_cast<int32_t>(std::ceil(maxY)));

    if (bx1 <= bx0 || by1 <= by0 || bx1 <= 0 || by1 <= 0)
    {
        res.rejectReason = GSGlRejectReason::CulledByScissor;
        return res;
    }

    res.clippedBbox.x0 = static_cast<uint32_t>(std::max(0, bx0));
    res.clippedBbox.y0 = static_cast<uint32_t>(std::max(0, by0));
    res.clippedBbox.x1 = static_cast<uint32_t>(bx1);
    res.clippedBbox.y1 = static_cast<uint32_t>(by1);

    res.targetPages = ComputeGsPagesForRect(ctx.frame.fbp * 32u,
                                            std::max(1u, ctx.frame.fbw),
                                            ctx.frame.psm,
                                            res.clippedBbox.x0,
                                            res.clippedBbox.y0,
                                            res.clippedBbox.x1,
                                            res.clippedBbox.y1);

    // 8) 填充完整状态键
    GSGlBatchKey &k = res.key;
    k.fbp = ctx.frame.fbp;
    k.fbw = std::max(1u, ctx.frame.fbw);
    k.fpsm = ctx.frame.psm;
    k.fbmsk = ctx.frame.fbmsk;
    k.scissorX0 = ctx.scissor.x0;
    k.scissorY0 = ctx.scissor.y0;
    k.scissorX1 = ctx.scissor.x1;
    k.scissorY1 = ctx.scissor.y1;
    k.xyOffX = ctx.xyoffset.ofx;
    k.xyOffY = ctx.xyoffset.ofy;
    k.fba = ctx.fba;
    k.scanmsk = st.scanmsk;

    k.zbp = ctx.zbuf.zbp;
    k.zpsm = ctx.zbuf.psm;
    k.zte = test.zte ? 1u : 0u;
    k.ztst = test.ztst;
    k.zmask = ctx.zbuf.zmask ? 1u : 0u;

    k.ate = test.ate ? 1u : 0u;
    k.atst = test.atst;
    k.aref = test.aref;
    k.afail = test.afail;
    k.date = test.date ? 1u : 0u;
    k.datm = test.datm ? 1u : 0u;
    k.pabe = st.pabe ? 1u : 0u;

    k.abe = st.prim.abe ? 1u : 0u;
    k.alphaKind = res.blend.kind;
    k.csel = alpha.a;
    k.bsel = alpha.b;
    k.asel = alpha.c;
    k.dsel = alpha.d;
    k.alphaFix = alpha.fix;
    k.fge = st.prim.fge ? 1u : 0u;
    k.fogR = st.fogR;
    k.fogG = st.fogG;
    k.fogB = st.fogB;
    k.colclamp = st.colclamp;
    k.dthe = st.dthe;
    k.dimx = st.dimx;

    k.iip = st.prim.iip ? 1u : 0u;
    k.tme = st.prim.tme ? 1u : 0u;
    k.fst = st.prim.fst ? 1u : 0u;
    k.aa1 = st.prim.aa1 ? 1u : 0u;
    k.linearFilter = st.linearFilter ? 1u : 0u;

    if (st.prim.tme)
    {
        k.tbp0 = ctx.tex0.tbp0;
        k.tbw = ctx.tex0.tbw;
        k.tpsm = ctx.tex0.psm;
        k.tw = ctx.tex0.tw;
        k.th = ctx.tex0.th;
        k.tcc = ctx.tex0.tcc;
        k.tfx = ctx.tex0.tfx;
        k.cbp = ctx.tex0.cbp;
        k.cpsm = ctx.tex0.cpsm;
        k.csm = ctx.tex0.csm;
        k.csa = ctx.tex0.csa;
        k.clamp = ctx.clamp;
        k.ta0 = st.texa.ta0;
        k.ta1 = st.texa.ta1;
        k.aem = st.texa.aem ? 1u : 0u;
        k.clutSlot = activeClutSlot;
        k.clutEpoch = clutEpoch;
        k.texCacheEpoch = texCacheEpoch;
    }

    // 9) 展开为三角形顶点（SPRITE 2 顶点 -> 2 三角形 6 顶点；STRIP/FAN 3-4 顶点 -> 1-2 三角形；三角形 -> 3 顶点）
    uint32_t expIdx = 0u;
    if (isSprite)
    {
        const GSVertex &v0 = batch.vertices[0];
        const GSVertex &v1 = batch.vertices[1];
        const GSVertex &prov = v1; // PS2 Sprite 颜色与 Z 取末顶点

        GSGlVertex tl = BuildVertex(v0, st, prov);
        GSGlVertex br = BuildVertex(v1, st, prov);
        // B6：FST=0 的 2D Sprite 先按各自 q 归一化到线性 UV，避免 v0.q != v1.q 时 tr/bl 透视错位
        if (!st.prim.fst)
        {
            if (std::abs(tl.q) > 1.0e-6f) { tl.s /= tl.q; tl.t /= tl.q; }
            if (std::abs(br.q) > 1.0e-6f) { br.s /= br.q; br.t /= br.q; }
            tl.q = 1.0f;
            br.q = 1.0f;
        }
        tl.z = br.z;
        tl.rgba = br.rgba;

        GSGlVertex tr = tl;
        tr.x = br.x;
        tr.s = br.s;

        GSGlVertex bl = tl;
        bl.y = br.y;
        bl.t = br.t;

        res.expandedVerts[expIdx++] = tl;
        res.expandedVerts[expIdx++] = tr;
        res.expandedVerts[expIdx++] = br;
        res.expandedVerts[expIdx++] = tl;
        res.expandedVerts[expIdx++] = br;
        res.expandedVerts[expIdx++] = bl;
    }
    else if (isStrip)
    {
        // B6：每片独立取自身末顶点作 provoking vertex（片 0 取 v2，片 1 取 v3）
        const GSVertex &prov0 = batch.vertices[2];
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[0], st, prov0);
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[1], st, prov0);
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[2], st, prov0);
        if (batch.vertexCount == 4u)
        {
            const GSVertex &prov1 = batch.vertices[3];
            res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[2], st, prov1);
            res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[1], st, prov1);
            res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[3], st, prov1);
        }
    }
    else if (isFan)
    {
        // B6：片 0 取 v2，片 1 取 v3
        const GSVertex &prov0 = batch.vertices[2];
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[0], st, prov0);
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[1], st, prov0);
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[2], st, prov0);
        if (batch.vertexCount == 4u)
        {
            const GSVertex &prov1 = batch.vertices[3];
            res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[0], st, prov1);
            res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[2], st, prov1);
            res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[3], st, prov1);
        }
    }
    else
    {
        const GSVertex &prov = batch.vertices[2];
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[0], st, prov);
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[1], st, prov);
        res.expandedVerts[expIdx++] = BuildVertex(batch.vertices[2], st, prov);
    }
    res.expandedVertCount = expIdx;

    res.accepted = true;
    res.rejectReason = GSGlRejectReason::None;
    return res;
}

// -----------------------------------------------------------------------------
// GSGlStateTracker（仅参数级去重）
// -----------------------------------------------------------------------------
void GSGlStateTracker::InvalidateAll() noexcept
{
    programValid_ = false;
    vaoValid_ = false;
    arrayBufValid_ = false;
    viewportValid_ = false;
    scissorValid_ = false;
    cullDisabledKnown_ = false;
    colorMaskValid_ = false;
    blendEnableValid_ = false;
    blendParamsValid_ = false;
    depthDisabledKnown_ = false;
    constAlpha_ = -1.0f;
}

void GSGlStateTracker::UseProgram(const GSGlProcs &gl, GSGlUint program) noexcept
{
    if (!programValid_ || program_ != program)
    {
        gl.UseProgram(program);
        program_ = program;
        programValid_ = true;
    }
}

void GSGlStateTracker::BindVao(const GSGlProcs &gl, GSGlUint vao) noexcept
{
    if (!vaoValid_ || vao_ != vao)
    {
        gl.BindVertexArray(vao);
        vao_ = vao;
        vaoValid_ = true;
    }
}

void GSGlStateTracker::BindArrayBuffer(const GSGlProcs &gl, GSGlUint vbo) noexcept
{
    if (!arrayBufValid_ || arrayBuf_ != vbo)
    {
        gl.BindBuffer(gs_gl_const::kArrayBuffer, vbo);
        arrayBuf_ = vbo;
        arrayBufValid_ = true;
    }
}

void GSGlStateTracker::SetViewport(const GSGlProcs &gl, GSGlInt x, GSGlInt y, GSGlSizei w, GSGlSizei h) noexcept
{
    if (!viewportValid_ || vpX_ != x || vpY_ != y || vpW_ != w || vpH_ != h)
    {
        gl.Viewport(x, y, w, h);
        vpX_ = x;
        vpY_ = y;
        vpW_ = w;
        vpH_ = h;
        viewportValid_ = true;
    }
}

void GSGlStateTracker::SetScissor(const GSGlProcs &gl,
                                  bool enable,
                                  GSGlInt x,
                                  GSGlInt y,
                                  GSGlSizei w,
                                  GSGlSizei h) noexcept
{
    if (!scissorValid_ || scissorEnabled_ != enable)
    {
        if (enable)
        {
            gl.Enable(gs_gl_const::kScissorTest);
        }
        else
        {
            gl.Disable(gs_gl_const::kScissorTest);
        }
        scissorEnabled_ = enable;
    }
    if (enable && (!scissorValid_ || scX_ != x || scY_ != y || scW_ != w || scH_ != h))
    {
        gl.Scissor(x, y, w, h);
        scX_ = x;
        scY_ = y;
        scW_ = w;
        scH_ = h;
    }
    scissorValid_ = true;
}

void GSGlStateTracker::SetCullDisabled(const GSGlProcs &gl) noexcept
{
    if (!cullDisabledKnown_)
    {
        gl.Disable(kGlCullFace);
        cullDisabledKnown_ = true;
    }
}

void GSGlStateTracker::SetColorMask(const GSGlProcs &gl, uint8_t maskBits) noexcept
{
    if (!colorMaskValid_ || colorMaskBits_ != maskBits)
    {
        gl.ColorMask((maskBits & 0x01u) ? 1u : 0u,
                     (maskBits & 0x02u) ? 1u : 0u,
                     (maskBits & 0x04u) ? 1u : 0u,
                     (maskBits & 0x08u) ? 1u : 0u);
        colorMaskBits_ = maskBits;
        colorMaskValid_ = true;
    }
}

void GSGlStateTracker::SetBlend(const GSGlProcs &gl, const GSGlBlendMapping &blend) noexcept
{
    const bool wantEnable = (blend.kind != GSGlAlphaKind::Disabled &&
                             blend.kind != GSGlAlphaKind::Unsupported);

    // 仅更新 GL_BLEND 开关，ABE=0 绝不置 blendParamsValid_=true
    if (!blendEnableValid_ || blendEnabled_ != wantEnable)
    {
        if (wantEnable)
        {
            gl.Enable(gs_gl_const::kBlend);
        }
        else
        {
            gl.Disable(gs_gl_const::kBlend);
        }
        blendEnabled_ = wantEnable;
        blendEnableValid_ = true;
    }

    if (wantEnable)
    {
        // 首次开启混合或参数变化时强制下发方程、因子与 BlendColor
        if (!blendParamsValid_ || eqRgb_ != blend.eqRgb || eqAlpha_ != blend.eqAlpha)
        {
            gl.BlendEquationSeparate(blend.eqRgb, blend.eqAlpha);
            eqRgb_ = blend.eqRgb;
            eqAlpha_ = blend.eqAlpha;
        }
        if (!blendParamsValid_ || srcRgb_ != blend.srcRgb || dstRgb_ != blend.dstRgb ||
            srcAlpha_ != blend.srcAlpha || dstAlpha_ != blend.dstAlpha)
        {
            gl.BlendFuncSeparate(blend.srcRgb, blend.dstRgb, blend.srcAlpha, blend.dstAlpha);
            srcRgb_ = blend.srcRgb;
            dstRgb_ = blend.dstRgb;
            srcAlpha_ = blend.srcAlpha;
            dstAlpha_ = blend.dstAlpha;
        }
        if (!blendParamsValid_ || constAlpha_ != blend.constAlpha)
        {
            gl.BlendColor(0.0f, 0.0f, 0.0f, blend.constAlpha);
            constAlpha_ = blend.constAlpha;
        }
        blendParamsValid_ = true;
    }
}

void GSGlStateTracker::SetDepthDisabled(const GSGlProcs &gl) noexcept
{
    if (!depthDisabledKnown_)
    {
        gl.Disable(gs_gl_const::kDepthTest);
        gl.DepthMask(0u);
        depthDisabledKnown_ = true;
    }
}