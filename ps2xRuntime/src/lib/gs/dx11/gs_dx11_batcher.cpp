// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_batcher.cpp
#include "gs_dx11_batcher.h"

#include "runtime/gs/dx11/gs_dx11_regs.h"

#include <algorithm>
#include <cstring>

namespace
{
constexpr uint32_t kMaxStaticSprites = 4096u;

inline uint64_t Fnv1aMix(uint64_t h, uint64_t v) noexcept
{
    h ^= v;
    h *= 1099511628211ull;
    return h;
}
} // namespace

bool GSDx11BatchKey::operator==(const GSDx11BatchKey &o) const noexcept
{
    if (keyComplete == 0u || o.keyComplete == 0u) return false; // 缺字段强制拆批
    return fbp == o.fbp && fbw == o.fbw && fbmsk == o.fbmsk && zbp == o.zbp &&
           scX0 == o.scX0 && scY0 == o.scY0 && scX1 == o.scX1 && scY1 == o.scY1 &&
           xyOffX == o.xyOffX && xyOffY == o.xyOffY &&
           fpsm == o.fpsm && zpsm == o.zpsm && zte == o.zte && ztst == o.ztst && zmask == o.zmask &&
           ate == o.ate && atst == o.atst && aref == o.aref && afail == o.afail &&
           date == o.date && datm == o.datm && pabe == o.pabe && fba == o.fba &&
           dthe == o.dthe && colclamp == o.colclamp && scanmsk == o.scanmsk &&
           abe == o.abe && alphaKind == o.alphaKind && ta0 == o.ta0 && ta1 == o.ta1 &&
           aem == o.aem && primFlags == o.primFlags &&
           alphaWord == o.alphaWord && fogPack == o.fogPack && dimx == o.dimx &&
           tbp0 == o.tbp0 && tbw == o.tbw && cbp == o.cbp && cbw == o.cbw &&
           cou == o.cou && cov == o.cov && texW == o.texW && texH == o.texH &&
           tpsm == o.tpsm && tw == o.tw && th == o.th && tcc == o.tcc && tfx == o.tfx &&
           cpsm == o.cpsm && csm == o.csm && csa == o.csa && cld == o.cld &&
           tex1Mmin == o.tex1Mmin && tex1Pack == o.tex1Pack && clampPack == o.clampPack &&
           clutSlot == o.clutSlot && clutEpoch == o.clutEpoch && vramWriteEpoch == o.vramWriteEpoch;
}

uint64_t GSDx11BatchKey::Hash() const noexcept
{
    uint64_t h = 14695981039346656037ull;
    h = Fnv1aMix(h, (static_cast<uint64_t>(fbp) << 32u) | fbw);
    h = Fnv1aMix(h, (static_cast<uint64_t>(fbmsk) << 32u) | zbp);
    h = Fnv1aMix(h, (static_cast<uint64_t>(scX0) << 48u) | (static_cast<uint64_t>(scY0) << 32u) |
                        (static_cast<uint64_t>(scX1) << 16u) | scY1);
    h = Fnv1aMix(h, (static_cast<uint64_t>(alphaWord) << 32u) | fogPack);
    h = Fnv1aMix(h, dimx);
    h = Fnv1aMix(h, (static_cast<uint64_t>(tbp0) << 32u) | tbw);
    h = Fnv1aMix(h, clampPack);
    h = Fnv1aMix(h, (static_cast<uint64_t>(clutSlot) << 32u) | clutEpoch);
    h = Fnv1aMix(h, vramWriteEpoch);
    h = Fnv1aMix(h, (static_cast<uint64_t>(primFlags) << 16u) | (static_cast<uint64_t>(fpsm) << 8u) | keyComplete);
    return h;
}

GSDx11BatchKey GSDx11BatcherV2::BuildBatchKey(const GSPrimitiveBatch &batch,
                                              const GSDx11BlendMapping &bm,
                                              uint32_t clutSlot,
                                              uint32_t clutEpoch,
                                              uint64_t vramWriteEpoch) noexcept
{
    const auto &st = batch.state;
    const auto &gs = st.context;
    const GSDecodedTestReg test = DecodeTestReg(gs.test);
    const GSDecodedAlphaReg alpha = DecodeAlphaReg(gs.alpha);
    const GSDecodedClampReg cl = DecodeClampReg(gs.clamp);
    const GSDecodedTex1Reg t1 = DecodeTex1Reg(gs.tex1);

    GSDx11BatchKey k{};
    k.fbp = gs.frame.fbp; k.fbw = gs.frame.fbw; k.fpsm = gs.frame.psm; k.fbmsk = gs.frame.fbmsk;
    k.zbp = gs.zbuf.zbp; k.zpsm = gs.zbuf.psm;
    k.zte = static_cast<uint8_t>((gs.test >> 16u) & 1ull);
    k.ztst = test.ztst;
    k.zmask = gs.zbuf.zmask ? 1u : 0u;

    k.scX0 = gs.scissor.x0; k.scY0 = gs.scissor.y0; k.scX1 = gs.scissor.x1; k.scY1 = gs.scissor.y1;
    k.xyOffX = gs.xyoffset.ofx; k.xyOffY = gs.xyoffset.ofy;

    k.ate = test.ate ? 1u : 0u; k.atst = test.atst; k.aref = test.aref; k.afail = test.afail;
    k.date = test.date ? 1u : 0u; k.datm = test.datm ? 1u : 0u;
    k.pabe = st.pabe ? 1u : 0u;
    k.fba = DecodeFbaReg(gs.fba) ? 1u : 0u;
    k.dthe = DecodeDtheReg(st.dthe) ? 1u : 0u;
    k.colclamp = DecodeColclampReg(st.colclamp) ? 1u : 0u;
    k.scanmsk = DecodeScanmskReg(st.scanmsk);

    k.abe = st.prim.abe ? 1u : 0u;
    k.alphaKind = static_cast<uint8_t>((bm.supported ? 1u : 0u) |
                                       ((static_cast<uint32_t>(bm.blendOp) & 0x3u) << 1u) |
                                       (bm.dualSource ? 0x08u : 0u));
    k.alphaWord = static_cast<uint32_t>(alpha.a | (alpha.b << 2u) | (alpha.c << 4u) |
                                        (alpha.d << 6u) | (alpha.fix << 8u));
    k.ta0 = st.texa.ta0; k.ta1 = st.texa.ta1; k.aem = st.texa.aem ? 1u : 0u;
    k.primFlags = static_cast<uint8_t>((st.prim.iip ? 1u : 0u) | ((st.prim.tme ? 1u : 0u) << 1u) |
                                       ((st.prim.fge ? 1u : 0u) << 2u) | ((st.prim.fst ? 1u : 0u) << 3u) |
                                       ((st.prim.aa1 ? 1u : 0u) << 4u) | ((st.prim.ctxt ? 1u : 0u) << 5u) |
                                       ((st.linearFilter ? 1u : 0u) << 6u));
    k.fogPack = static_cast<uint32_t>(st.fogR) | (static_cast<uint32_t>(st.fogG) << 8u) |
                (static_cast<uint32_t>(st.fogB) << 16u);
    k.dimx = st.dimx;

    bool complete = (k.fbw != 0u) && (k.scX0 <= k.scX1) && (k.scY0 <= k.scY1);
    if (st.prim.tme)
    {
        k.tbp0 = gs.tex0.tbp0; k.tbw = gs.tex0.tbw; k.tpsm = gs.tex0.psm;
        k.tw = gs.tex0.tw; k.th = gs.tex0.th;
        k.texW = st.textureWidth; k.texH = st.textureHeight;
        k.tcc = gs.tex0.tcc; k.tfx = gs.tex0.tfx;
        k.cbp = gs.tex0.cbp; k.cpsm = gs.tex0.cpsm; k.csm = gs.tex0.csm;
        k.csa = gs.tex0.csa; k.cld = gs.tex0.cld;
        k.cbw = st.texclut.cbw; k.cou = st.texclut.cou; k.cov = st.texclut.cov;
        k.clampPack = static_cast<uint64_t>(cl.wms) | (static_cast<uint64_t>(cl.wmt) << 2u) |
                      (static_cast<uint64_t>(cl.minu) << 8u) | (static_cast<uint64_t>(cl.maxu) << 24u) |
                      (static_cast<uint64_t>(cl.minv) << 40u) | (static_cast<uint64_t>(cl.maxv) << 56u);
        k.tex1Mmin = t1.mmin;
        k.tex1Pack = static_cast<uint32_t>(t1.lcm ? 1u : 0u) |
                     (static_cast<uint32_t>(t1.mxl & 0x7u) << 1u) |
                     (static_cast<uint32_t>(t1.mmag ? 1u : 0u) << 4u) |
                     (static_cast<uint32_t>(t1.mtba ? 1u : 0u) << 5u) |
                     (static_cast<uint32_t>(t1.l & 0x3u) << 6u) |
                     (static_cast<uint32_t>(static_cast<uint16_t>(t1.k & 0xFFFu)) << 8u);
        k.clutSlot = clutSlot;
        k.clutEpoch = clutEpoch;
        k.vramWriteEpoch = vramWriteEpoch;
        if (k.tbw == 0u || k.texW == 0u || k.texH == 0u) complete = false;
    }
    k.keyComplete = complete ? 1u : 0u;
    return k;
}

bool GSDx11BatcherV2::Initialize(GSDx11Device &device, const GSDx11Config &config) noexcept
{
    Shutdown();
    config_ = config;
    ID3D11Device *dev = device.Device();
    if (dev == nullptr) return false;

    maxPrims_ = std::clamp(config.useBatcherV2MaxPrims, 1u, 1024u);
    supportsInstancing_ = (device.Caps().featureLevel >= D3D_FEATURE_LEVEL_10_0);

    D3D11_BUFFER_DESC vbDesc{};
    vbDesc.ByteWidth = maxRingVerts_ * static_cast<uint32_t>(sizeof(GSDx11BatchVertexV2));
    vbDesc.Usage = D3D11_USAGE_DYNAMIC;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&vbDesc, nullptr, ringVb_.GetAddressOf()))) return false;

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = static_cast<uint32_t>(sizeof(GSDx11BatchCbV2));
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&cbDesc, nullptr, batchCb_.GetAddressOf()))) return false;

    cbDesc.ByteWidth = static_cast<uint32_t>(sizeof(GSDx11TexSampleCbV2));
    if (FAILED(dev->CreateBuffer(&cbDesc, nullptr, texCb_.GetAddressOf()))) return false;

    if (config.useBatcherV2SpriteIb)
    {
        std::vector<uint16_t> idx(kMaxStaticSprites * 6u);
        for (uint32_t i = 0u; i < kMaxStaticSprites; ++i)
        {
            const uint16_t b = static_cast<uint16_t>(i * 4u);
            idx[i * 6u + 0u] = b + 0u; idx[i * 6u + 1u] = b + 1u; idx[i * 6u + 2u] = b + 2u;
            idx[i * 6u + 3u] = b + 0u; idx[i * 6u + 4u] = b + 2u; idx[i * 6u + 5u] = b + 3u;
        }
        D3D11_BUFFER_DESC ibDesc{static_cast<UINT>(idx.size() * sizeof(uint16_t)),
                                 D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0u, 0u, 0u};
        D3D11_SUBRESOURCE_DATA init{idx.data(), 0u, 0u};
        if (FAILED(dev->CreateBuffer(&ibDesc, &init, staticSpriteIb_.GetAddressOf())))
            staticSpriteIb_.Reset();
    }

    if (config.useBatcherV2UavInst && supportsInstancing_)
    {
        const uint16_t quadIdx[6] = {0u, 1u, 2u, 2u, 1u, 3u};
        D3D11_BUFFER_DESC qibDesc{sizeof(quadIdx), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0u, 0u, 0u};
        D3D11_SUBRESOURCE_DATA qInit{quadIdx, 0u, 0u};

        D3D11_BUFFER_DESC instDesc{};
        instDesc.ByteWidth = maxRingInsts_ * static_cast<uint32_t>(sizeof(GSDx11UavInstanceV2));
        instDesc.Usage = D3D11_USAGE_DYNAMIC;
        instDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        instDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        instDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        instDesc.StructureByteStride = static_cast<uint32_t>(sizeof(GSDx11UavInstanceV2));

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srvDesc.Buffer.FirstElement = 0u;
        srvDesc.Buffer.NumElements = maxRingInsts_;

        if (FAILED(dev->CreateBuffer(&qibDesc, &qInit, staticUavQuadIb_.GetAddressOf())) ||
            FAILED(dev->CreateBuffer(&instDesc, nullptr, uavInstBuf_.GetAddressOf())) ||
            FAILED(dev->CreateShaderResourceView(uavInstBuf_.Get(), &srvDesc, uavInstSrv_.GetAddressOf())))
        {
            staticUavQuadIb_.Reset(); uavInstBuf_.Reset(); uavInstSrv_.Reset();
            supportsInstancing_ = false;
        }
    }

    primBoxes_.reserve(maxPrims_);
    vertices_.reserve(maxPrims_ * 6u);
    uavInstances_.reserve(maxPrims_);
    pendingSources_.reserve(maxPrims_);
    ready_ = true;
    return true;
}

void GSDx11BatcherV2::Shutdown() noexcept
{
    ClearPending();
    uavInstSrv_.Reset(); uavInstBuf_.Reset(); staticUavQuadIb_.Reset();
    staticSpriteIb_.Reset(); texCb_.Reset(); batchCb_.Reset();
    spillVb_.Reset(); ringVb_.Reset();
    spillVbCapVerts_ = 0u; ringVertCursor_ = 0u; ringInstCursor_ = 0u;
    ready_ = false;
}

void GSDx11BatcherV2::EndFrame() noexcept
{
    ringVertCursor_ = 0u;
    ringInstCursor_ = 0u;
}

void GSDx11BatcherV2::ClearPending() noexcept
{
    primCount_ = 0u;
    indexedSpriteMode_ = false;
    unionBox_ = GSDx11Bbox{};
    primBoxes_.clear();
    vertices_.clear();
    uavInstances_.clear();
    pendingSources_.clear();
}

void GSDx11BatcherV2::SplitDoubleToDs(double val, float &hi, float &lo) noexcept
{
    hi = static_cast<float>(val);
    lo = static_cast<float>(val - static_cast<double>(hi));
}

uint32_t GSDx11BatcherV2::PackColorRgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept
{
    return static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8u) |
           (static_cast<uint32_t>(b) << 16u) | (static_cast<uint32_t>(a) << 24u);
}

GSDx11BatchVertexV2 GSDx11BatcherV2::MakeVertex(const GSVertex &v, uint32_t overrideColorRgba,
                                                bool useOverrideColor, double overrideZ,
                                                bool useOverrideZ) noexcept
{
    GSDx11BatchVertexV2 out{};
    out.pos[0] = v.x; out.pos[1] = v.y;
    SplitDoubleToDs(useOverrideZ ? overrideZ : v.z, out.zDs[0], out.zDs[1]);
    out.colorRgba = useOverrideColor ? overrideColorRgba : PackColorRgba(v.r, v.g, v.b, v.a);
    out.fog = static_cast<float>(v.fog);
    out.st[0] = v.s; out.st[1] = v.t; out.q = v.q;
    out.primFlags = 0u;
    out.uv[0] = static_cast<float>(v.u); out.uv[1] = static_cast<float>(v.v);
    return out;
}

bool GSDx11BatcherV2::HasUavBoxConflict(const GSDx11Bbox &box) const noexcept
{
    if (!unionBox_.valid || !box.valid) return false;
    if (!bboxIntersects(unionBox_, box)) return false; // O(1) Union AABB 快筛
    for (const auto &existing : primBoxes_)
    {
        if (bboxIntersects(existing, box)) return true;
    }
    return false;
}

bool GSDx11BatcherV2::CanMerge(const GSPrimitiveBatch &batch,
                               const GSDx11BatchKey &key,
                               const GSDx11Bbox &box,
                               bool allowUavOverlap) noexcept
{
    if (primCount_ == 0u) return true;
    if (key.keyComplete == 0u || activeKey_.keyComplete == 0u) { ++stats_.incompleteKeySplits; return false; }
    if (key != activeKey_) { ++stats_.stateSplits; return false; }
    if (primCount_ >= maxPrims_) return false;

    const bool wantSpriteIb = config_.useBatcherV2SpriteIb && (staticSpriteIb_ != nullptr) &&
                              (batch.state.prim.type == GS_PRIM_SPRITE) && (batch.vertexCount == 2u);
    if (wantSpriteIb != indexedSpriteMode_) { ++stats_.stateSplits; return false; }
    if (indexedSpriteMode_ && primCount_ >= kMaxStaticSprites) return false;
    if (!allowUavOverlap && HasUavBoxConflict(box)) { ++stats_.uavOverlapSplits; return false; }
    return true;
}

void GSDx11BatcherV2::Append(const GSPrimitiveBatch &batch,
                             const GSDx11BatchKey &key,
                             const GSDx11BlendMapping &bm,
                             const GSDx11Bbox &box) noexcept
{
    if (primCount_ == 0u)
    {
        activeKey_ = key; activeBlend_ = bm; representative_ = batch; unionBox_ = box;
        indexedSpriteMode_ = config_.useBatcherV2SpriteIb && (staticSpriteIb_ != nullptr) &&
                             (batch.state.prim.type == GS_PRIM_SPRITE) && (batch.vertexCount == 2u);
    }
    else if (box.valid)
    {
        if (!unionBox_.valid) unionBox_ = box;
        else
        {
            unionBox_.minX = std::min(unionBox_.minX, box.minX);
            unionBox_.minY = std::min(unionBox_.minY, box.minY);
            unionBox_.maxX = std::max(unionBox_.maxX, box.maxX);
            unionBox_.maxY = std::max(unionBox_.maxY, box.maxY);
        }
    }

    primBoxes_.push_back(box);
    pendingSources_.push_back(batch);

    const bool flat = !batch.state.prim.iip;
    const uint8_t ptype = batch.state.prim.type;

    auto emitTri = [&](const GSVertex &a, const GSVertex &b, const GSVertex &c,
                       uint32_t flatCol, bool useFlat) {
        vertices_.push_back(MakeVertex(a, flatCol, useFlat, 0.0, false));
        vertices_.push_back(MakeVertex(b, flatCol, useFlat, 0.0, false));
        vertices_.push_back(MakeVertex(c, flatCol, useFlat, 0.0, false));

        if (config_.useBatcherV2UavInst && supportsInstancing_ && uavInstBuf_ != nullptr)
        {
            GSDx11UavInstanceV2 inst{};
            inst.bbox[0] = static_cast<uint32_t>(box.minX); inst.bbox[1] = static_cast<uint32_t>(box.minY);
            inst.bbox[2] = static_cast<uint32_t>(box.maxX); inst.bbox[3] = static_cast<uint32_t>(box.maxY);
            const GSVertex *vs[3] = {&a, &b, &c};
            for (uint32_t k = 0u; k < 3u; ++k)
            {
                inst.vPos[k][0] = vs[k]->x; inst.vPos[k][1] = vs[k]->y;
                inst.vPos[k][2] = vs[k]->q; inst.vPos[k][3] = static_cast<float>(vs[k]->fog);
                inst.vCol[k][0] = static_cast<float>(vs[k]->r); inst.vCol[k][1] = static_cast<float>(vs[k]->g);
                inst.vCol[k][2] = static_cast<float>(vs[k]->b); inst.vCol[k][3] = static_cast<float>(vs[k]->a);
                inst.vTex[k][0] = vs[k]->s; inst.vTex[k][1] = vs[k]->t;
                inst.vTex[k][2] = static_cast<float>(vs[k]->u); inst.vTex[k][3] = static_cast<float>(vs[k]->v);
                SplitDoubleToDs(vs[k]->z, inst.vZDs[k][0], inst.vZDs[k][1]);
            }
            uavInstances_.push_back(inst);
        }
    };

    if (ptype == GS_PRIM_SPRITE && batch.vertexCount >= 2u)
    {
        const GSVertex &v0 = batch.vertices[0];
        const GSVertex &v1 = batch.vertices[1];
        const uint32_t col1 = PackColorRgba(v1.r, v1.g, v1.b, v1.a);
        GSVertex tl = v0, tr = v1, br = v1, bl = v0;
        tr.x = v1.x; tr.y = v0.y; tr.s = v1.s; tr.t = v0.t; tr.u = v1.u; tr.v = v0.v;
        bl.x = v0.x; bl.y = v1.y; bl.s = v0.s; bl.t = v1.t; bl.u = v0.u; bl.v = v1.v;
        if (indexedSpriteMode_)
        {
            vertices_.push_back(MakeVertex(tl, col1, true, v1.z, true));
            vertices_.push_back(MakeVertex(tr, col1, true, v1.z, true));
            vertices_.push_back(MakeVertex(br, col1, true, v1.z, true));
            vertices_.push_back(MakeVertex(bl, col1, true, v1.z, true));
        }
        else
        {
            tl.z = tr.z = bl.z = v1.z;
            tl.r = tr.r = bl.r = v1.r; tl.g = tr.g = bl.g = v1.g;
            tl.b = tr.b = bl.b = v1.b; tl.a = tr.a = bl.a = v1.a;
            emitTri(tl, tr, br, col1, true);
            emitTri(tl, br, bl, col1, true);
        }
    }
    else if (ptype == GS_PRIM_TRISTRIP && batch.vertexCount >= 3u)
    {
        for (uint32_t k = 0u; k + 2u < batch.vertexCount; ++k)
        {
            const GSVertex &prov = batch.vertices[k + 2u];
            const uint32_t flatCol = PackColorRgba(prov.r, prov.g, prov.b, prov.a);
            if ((k & 1u) == 0u) emitTri(batch.vertices[k], batch.vertices[k + 1u], prov, flatCol, flat);
            else emitTri(batch.vertices[k + 1u], batch.vertices[k], prov, flatCol, flat);
        }
    }
    else if (ptype == GS_PRIM_TRIFAN && batch.vertexCount >= 3u)
    {
        for (uint32_t k = 0u; k + 2u < batch.vertexCount; ++k)
        {
            const GSVertex &prov = batch.vertices[k + 2u];
            const uint32_t flatCol = PackColorRgba(prov.r, prov.g, prov.b, prov.a);
            emitTri(batch.vertices[0], batch.vertices[k + 1u], prov, flatCol, flat);
        }
    }
    else if (batch.vertexCount >= 3u)
    {
        const GSVertex &prov = batch.vertices[2];
        const uint32_t flatCol = PackColorRgba(prov.r, prov.g, prov.b, prov.a);
        emitTri(batch.vertices[0], batch.vertices[1], prov, flatCol, flat);
    }

    ++primCount_;
}

bool GSDx11BatcherV2::UploadVertices(ID3D11DeviceContext *ctx, ID3D11Buffer *&outVb, uint32_t &outStartVertex) noexcept
{
    const uint32_t count = static_cast<uint32_t>(vertices_.size());
    if (count == 0u) return false;

    if (count > maxRingVerts_)
    {
        if (count > spillVbCapVerts_)
        {
            Microsoft::WRL::ComPtr<ID3D11Device> dev;
            ctx->GetDevice(dev.GetAddressOf());
            const uint32_t needBytes = ((count * static_cast<uint32_t>(sizeof(GSDx11BatchVertexV2)) + 65535u) & ~65535u);
            D3D11_BUFFER_DESC desc{needBytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0u, 0u};
            spillVb_.Reset();
            if (FAILED(dev->CreateBuffer(&desc, nullptr, spillVb_.GetAddressOf()))) return false;
            spillVbCapVerts_ = needBytes / static_cast<uint32_t>(sizeof(GSDx11BatchVertexV2));
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(spillVb_.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) return false;
        std::memcpy(mapped.pData, vertices_.data(), count * sizeof(GSDx11BatchVertexV2));
        ctx->Unmap(spillVb_.Get(), 0u);
        outVb = spillVb_.Get();
        outStartVertex = 0u;
        ++stats_.spillUploads;
        return true;
    }

    D3D11_MAP mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (ringVertCursor_ + count > maxRingVerts_)
    {
        ringVertCursor_ = 0u;
        mapType = D3D11_MAP_WRITE_DISCARD;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(ringVb_.Get(), 0u, mapType, 0u, &mapped))) return false;
    std::memcpy(static_cast<GSDx11BatchVertexV2 *>(mapped.pData) + ringVertCursor_,
                vertices_.data(), count * sizeof(GSDx11BatchVertexV2));
    ctx->Unmap(ringVb_.Get(), 0u);

    outVb = ringVb_.Get();
    outStartVertex = ringVertCursor_;
    ringVertCursor_ += count;
    return true;
}

bool GSDx11BatcherV2::UploadUavInstances(ID3D11DeviceContext *ctx, uint32_t &outBaseInstance) noexcept
{
    const uint32_t count = static_cast<uint32_t>(uavInstances_.size());
    if (count == 0u || count > maxRingInsts_ || uavInstBuf_ == nullptr) return false;

    D3D11_MAP mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (ringInstCursor_ + count > maxRingInsts_)
    {
        ringInstCursor_ = 0u;
        mapType = D3D11_MAP_WRITE_DISCARD;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(uavInstBuf_.Get(), 0u, mapType, 0u, &mapped))) return false;
    std::memcpy(static_cast<GSDx11UavInstanceV2 *>(mapped.pData) + ringInstCursor_,
                uavInstances_.data(), count * sizeof(GSDx11UavInstanceV2));
    ctx->Unmap(uavInstBuf_.Get(), 0u);

    outBaseInstance = ringInstCursor_;
    ringInstCursor_ += count;
    return true;
}

bool GSDx11BatcherV2::BuildAndUpload(GSDx11Device &device,
                                     const GSDx11Config &config,
                                     bool useIdxTex,
                                     GSDx11BatchV2Submission &outSub) noexcept
{
    if (!ready_ || primCount_ == 0u) return false;
    ID3D11DeviceContext *ctx = device.Context();
    if (ctx == nullptr) return false;

    const bool wantUavInst = config.useBatcherV2UavInst && supportsInstancing_ &&
                             !indexedSpriteMode_ && (uavInstBuf_ != nullptr) &&
                             !uavInstances_.empty() && (uavInstances_.size() <= maxRingInsts_);

    uint32_t baseInst = 0u;
    ID3D11Buffer *vb = nullptr;
    uint32_t startVert = 0u;
    if (wantUavInst) { if (!UploadUavInstances(ctx, baseInst)) return false; }
    else             { if (!UploadVertices(ctx, vb, startVert)) return false; }

    // R6-1：fbp/zbp 显式 <<5 转块单位
    GSDx11BatchCbV2 cb{};
    cb.fbInfo[0] = activeKey_.fbp << 5u; cb.fbInfo[1] = activeKey_.fbw;
    cb.fbInfo[2] = activeKey_.fpsm;      cb.fbInfo[3] = activeKey_.fbmsk;
    cb.zInfo[0] = activeKey_.zbp << 5u;  cb.zInfo[1] = activeKey_.zpsm;
    cb.zInfo[2] = activeKey_.ztst;       cb.zInfo[3] = activeKey_.zmask;
    cb.scissor[0] = activeKey_.scX0;     cb.scissor[1] = activeKey_.scY0;
    cb.scissor[2] = activeKey_.scX1;     cb.scissor[3] = activeKey_.scY1;
    cb.alphaState[0] = activeKey_.alphaWord & 0xFFu;
    cb.alphaState[1] = (activeKey_.alphaWord >> 8u) & 0xFFu;
    cb.alphaState[2] = static_cast<uint32_t>(activeKey_.ta0) | (static_cast<uint32_t>(activeKey_.ta1) << 8u);
    cb.alphaState[3] = static_cast<uint32_t>(activeKey_.tcc) | (static_cast<uint32_t>(activeKey_.tfx) << 8u);
    cb.flags[0] = (activeKey_.abe ? 1u : 0u) |
                  ((activeKey_.primFlags & 1u) ? 2u : 0u) |
                  ((activeKey_.primFlags & 2u) ? 4u : 0u) |
                  ((activeKey_.primFlags & 4u) ? 8u : 0u) |
                  (activeKey_.aem ? 16u : 0u) |
                  ((activeKey_.primFlags & 64u) ? 32u : 0u) |
                  ((activeKey_.primFlags & 8u) ? 64u : 0u) |
                  (config.enableEdgeCoverage ? 128u : 0u) |
                  (config.useBatcherV2Swizzle ? (1u << 8u) : 0u) |
                  (config.enableSwizzleC16 ? (1u << 9u) : 0u) |
                  (config.enableSwizzleZ32 ? (1u << 10u) : 0u);
    cb.flags[1] = activeKey_.clutSlot;
    cb.flags[2] = (activeKey_.csm != 0u ? 1u : 0u) | (useIdxTex ? 2u : 0u);
    cb.flags[3] = baseInst; // 替代 StartInstanceLocation，供 vsV2InstMain 叠加

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(batchCb_.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) return false;
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    ctx->Unmap(batchCb_.Get(), 0u);

    if ((activeKey_.primFlags & 2u) != 0u)
    {
        GSDx11TexSampleCbV2 tcb{};
        tcb.texInfo[0] = activeKey_.tbp0; tcb.texInfo[1] = activeKey_.tbw;
        tcb.texInfo[2] = activeKey_.tpsm;
        tcb.texInfo[3] = (config.useBatcherV2Swizzle ? 1u : 0u) | (activeKey_.aem ? 2u : 0u);
        tcb.texSize[0] = activeKey_.texW; tcb.texSize[1] = activeKey_.texH;
        tcb.texSize[2] = activeKey_.tw;   tcb.texSize[3] = activeKey_.th;
        tcb.texClut[0] = activeKey_.cbp;  tcb.texClut[1] = activeKey_.cpsm;
        tcb.texClut[2] = activeKey_.cou;  tcb.texClut[3] = activeKey_.csa;
        tcb.texClamp[0] = static_cast<uint32_t>(activeKey_.clampPack & 0xFu);
        tcb.texClamp[1] = static_cast<uint32_t>(((activeKey_.clampPack >> 8u) & 0xFFFFu) |
                                                (((activeKey_.clampPack >> 24u) & 0xFFFFu) << 16u));
        tcb.texClamp[2] = static_cast<uint32_t>(((activeKey_.clampPack >> 40u) & 0xFFFFu) |
                                                (((activeKey_.clampPack >> 56u) & 0xFFFFu) << 16u));
        tcb.texClamp[3] = activeKey_.tex1Mmin;

        if (FAILED(ctx->Map(texCb_.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) return false;
        std::memcpy(mapped.pData, &tcb, sizeof(tcb));
        ctx->Unmap(texCb_.Get(), 0u);
    }

    outSub.key = activeKey_; outSub.blend = activeBlend_; outSub.representative = representative_;
    outSub.primCount = wantUavInst ? static_cast<uint32_t>(uavInstances_.size()) : primCount_;
    outSub.vertexCount = static_cast<uint32_t>(vertices_.size());
    outSub.startVertex = startVert; outSub.baseInstance = baseInst;
    outSub.indexedSprite = indexedSpriteMode_; outSub.uavInstanced = wantUavInst;
    outSub.vb = vb;
    outSub.ib = wantUavInst ? staticUavQuadIb_.Get() : (indexedSpriteMode_ ? staticSpriteIb_.Get() : nullptr);
    outSub.batchCb = batchCb_.Get(); outSub.texCb = texCb_.Get();
    outSub.instSrv = wantUavInst ? uavInstSrv_.Get() : nullptr;

    stats_.totalPrims += primCount_;
    ++stats_.totalDraws;
    if (wantUavInst) ++stats_.instancedDraws;
    else if (indexedSpriteMode_) ++stats_.spriteIbDraws;
    return true;
}
