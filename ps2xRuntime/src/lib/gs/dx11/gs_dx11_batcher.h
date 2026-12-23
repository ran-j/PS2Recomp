// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_batcher.h
#pragma once

#include "gs_dx11_device.h"
#include "runtime/gs/dx11/gs_dx11_config.h"
#include "runtime/gs/dx11/gs_dx11_eval.h"
#include "runtime/gs/gs_types.h"

#include <cstddef>
#include <cstdint>
#include <d3d11_1.h>
#include <vector>
#include <wrl/client.h>

// 48B 严格 16B 对齐顶点（与 gs_v2_common.hlsl VsV2Input 逐字节对齐）
struct alignas(16) GSDx11BatchVertexV2
{
    float pos[2];
    float zDs[2];
    uint32_t colorRgba;
    float fog;
    float st[2];
    float q;
    uint32_t primFlags;
    float uv[2];
};
static_assert(sizeof(GSDx11BatchVertexV2) == 48u, "GSDx11BatchVertexV2 must be 48B");

// 80B 严格 16B 对齐批常量（register(b0)）
struct alignas(16) GSDx11BatchCbV2
{
    uint32_t fbInfo[4];     // x=fbp<<5(块号, R6-1), y=fbw, z=fbPsm, w=fbmsk
    uint32_t zInfo[4];      // x=zbp<<5(块号, R6-1), y=zPsm, z=ztst, w=zmask
    uint32_t scissor[4];    // x0, y0, x1, y1
    uint32_t alphaState[4]; // x=abcd, y=fix, z=ta0|ta1<<8, w=tcc|(tfx<<8)
    uint32_t flags[4];      // x=V2_FLAG_*, y=clutSlot, z=V2_CLUT_*, w=baseInstanceOffset
};
static_assert(sizeof(GSDx11BatchCbV2) == 80u, "GSDx11BatchCbV2 must be 80B");

// 64B 严格 16B 对齐纹理常量（register(b1)）
struct alignas(16) GSDx11TexSampleCbV2
{
    uint32_t texInfo[4];    // x=tbp0Blocks, y=tbw, z=texPsm, w=texFlags
    uint32_t texSize[4];    // x=texW, y=texH, z=tw, w=th
    uint32_t texClut[4];    // x=cbp, y=cpsm, z=cou, w=csa
    uint32_t texClamp[4];   // x=wms|wmt<<2, y=minu|maxu<<16, z=minv|maxv<<16, w=tex1.mmin
};
static_assert(sizeof(GSDx11TexSampleCbV2) == 64u, "GSDx11TexSampleCbV2 must be 64B");

// 208B 严格 16B 对齐 UAV 实例化盒元素（register(t3)）
struct alignas(16) GSDx11UavInstanceV2
{
    uint32_t bbox[4];
    float vPos[3][4];
    float vCol[3][4];
    float vTex[3][4];
    float vZDs[3][4];
};
static_assert(sizeof(GSDx11UavInstanceV2) == 208u, "GSDx11UavInstanceV2 must be 208B");

struct GSDx11BatchKey
{
    uint32_t fbp = 0u, fbw = 0u, fbmsk = 0u, zbp = 0u;
    uint16_t scX0 = 0u, scY0 = 0u, scX1 = 0u, scY1 = 0u;
    uint16_t xyOffX = 0u, xyOffY = 0u;
    uint8_t fpsm = 0u, zpsm = 0u, zte = 0u, ztst = 0u, zmask = 0u;
    uint8_t ate = 0u, atst = 0u, aref = 0u, afail = 0u, date = 0u, datm = 0u;
    uint8_t pabe = 0u, fba = 0u, dthe = 0u, colclamp = 0u, scanmsk = 0u;
    uint8_t abe = 0u, alphaKind = 0u, ta0 = 0u, ta1 = 0u, aem = 0u, primFlags = 0u;
    uint32_t alphaWord = 0u, fogPack = 0u;
    uint64_t dimx = 0ull;

    uint32_t tbp0 = 0u, tbw = 0u, cbp = 0u, cbw = 0u, cou = 0u, cov = 0u;
    uint16_t texW = 0u, texH = 0u;
    uint8_t tpsm = 0u, tw = 0u, th = 0u, tcc = 0u, tfx = 0u;
    uint8_t cpsm = 0u, csm = 0u, csa = 0u, cld = 0u, tex1Mmin = 0u;
    uint32_t tex1Pack = 0u;
    uint64_t clampPack = 0ull;
    uint32_t clutSlot = 0u;       // 锁定 CLUT 槽号，严禁跨 CLUT 合批
    uint32_t clutEpoch = 0u;      // drawClutEpoch
    uint64_t vramWriteEpoch = 0ull;
    uint8_t keyComplete = 0u;     // 0=缺字段，强制保守拆批

    bool operator==(const GSDx11BatchKey &o) const noexcept;
    bool operator!=(const GSDx11BatchKey &o) const noexcept { return !(*this == o); }
    uint64_t Hash() const noexcept;
};

struct GSDx11BatchV2Stats
{
    uint64_t totalPrims = 0ull;
    uint64_t totalDraws = 0ull;
    uint64_t stateSplits = 0ull;
    uint64_t uavOverlapSplits = 0ull;
    uint64_t incompleteKeySplits = 0ull;
    uint64_t spillUploads = 0ull;
    uint64_t instancedDraws = 0ull;
    uint64_t spriteIbDraws = 0ull;
};

struct GSDx11BatchV2Submission
{
    GSDx11BatchKey key{};
    GSDx11BlendMapping blend{};
    GSPrimitiveBatch representative{};
    uint32_t primCount = 0u;
    uint32_t vertexCount = 0u;
    uint32_t startVertex = 0u;
    uint32_t baseInstance = 0u;
    bool indexedSprite = false;
    bool uavInstanced = false;
    ID3D11Buffer *vb = nullptr;
    ID3D11Buffer *ib = nullptr;
    ID3D11Buffer *batchCb = nullptr;
    ID3D11Buffer *texCb = nullptr;
    ID3D11ShaderResourceView *instSrv = nullptr;
};

class GSDx11BatcherV2
{
public:
    GSDx11BatcherV2() noexcept = default;
    ~GSDx11BatcherV2() { Shutdown(); }

    GSDx11BatcherV2(const GSDx11BatcherV2 &) = delete;
    GSDx11BatcherV2 &operator=(const GSDx11BatcherV2 &) = delete;

    bool Initialize(GSDx11Device &device, const GSDx11Config &config) noexcept;
    void Shutdown() noexcept;
    void EndFrame() noexcept;

    bool Ready() const noexcept { return ready_; }
    bool SupportsInstancing() const noexcept { return supportsInstancing_; }
    bool Empty() const noexcept { return primCount_ == 0u; }
    const GSDx11BatchV2Stats &Stats() const noexcept { return stats_; }
    const std::vector<GSPrimitiveBatch> &PendingSources() const noexcept { return pendingSources_; }

    static GSDx11BatchKey BuildBatchKey(const GSPrimitiveBatch &batch,
                                        const GSDx11BlendMapping &bm,
                                        uint32_t clutSlot,
                                        uint32_t clutEpoch,
                                        uint64_t vramWriteEpoch) noexcept;

    bool CanMerge(const GSPrimitiveBatch &batch,
                  const GSDx11BatchKey &key,
                  const GSDx11Bbox &box,
                  bool allowUavOverlap) noexcept;

    void Append(const GSPrimitiveBatch &batch,
                const GSDx11BatchKey &key,
                const GSDx11BlendMapping &bm,
                const GSDx11Bbox &box) noexcept;

    bool BuildAndUpload(GSDx11Device &device,
                        const GSDx11Config &config,
                        bool useIdxTex,
                        GSDx11BatchV2Submission &outSub) noexcept;

    void ClearPending() noexcept;

private:
    static void SplitDoubleToDs(double val, float &hi, float &lo) noexcept;
    static uint32_t PackColorRgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept;
    static GSDx11BatchVertexV2 MakeVertex(const GSVertex &v, uint32_t overrideColorRgba,
                                          bool useOverrideColor, double overrideZ,
                                          bool useOverrideZ) noexcept;
    bool HasUavBoxConflict(const GSDx11Bbox &box) const noexcept;
    bool UploadVertices(ID3D11DeviceContext *ctx, ID3D11Buffer *&outVb, uint32_t &outStartVertex) noexcept;
    bool UploadUavInstances(ID3D11DeviceContext *ctx, uint32_t &outBaseInstance) noexcept;

    GSDx11Config config_{};
    bool ready_ = false;
    bool supportsInstancing_ = false;
    uint32_t maxPrims_ = 256u;
    uint32_t maxRingVerts_ = 16384u;
    uint32_t ringVertCursor_ = 0u;
    uint32_t maxRingInsts_ = 4096u;
    uint32_t ringInstCursor_ = 0u;

    GSDx11BatchKey activeKey_{};
    GSDx11BlendMapping activeBlend_{};
    GSPrimitiveBatch representative_{};
    uint32_t primCount_ = 0u;
    bool indexedSpriteMode_ = false;
    GSDx11Bbox unionBox_{};
    std::vector<GSDx11Bbox> primBoxes_;
    std::vector<GSDx11BatchVertexV2> vertices_;
    std::vector<GSDx11UavInstanceV2> uavInstances_;
    std::vector<GSPrimitiveBatch> pendingSources_;

    Microsoft::WRL::ComPtr<ID3D11Buffer> ringVb_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> spillVb_;
    uint32_t spillVbCapVerts_ = 0u;
    Microsoft::WRL::ComPtr<ID3D11Buffer> batchCb_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> texCb_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> staticSpriteIb_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> staticUavQuadIb_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> uavInstBuf_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> uavInstSrv_;

    GSDx11BatchV2Stats stats_{};
};
