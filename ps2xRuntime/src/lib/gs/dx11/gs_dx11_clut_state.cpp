// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_clut_state.cpp
// Q2：CLUT 512 项环形 R32_UINT 纹理 + R8_UINT 索引纹理缓存。
// 索引/调色板像素一律走仓库 GSMem ReadP8/ReadP4/ReadCT32/ReadCT16 等访问器，
// 保证与 CPU 后端 swizzle 口径零偏差；不在 HLSL 重复实现 swizzle。
#include "gs_dx11_clut_state.h"

#include "gs_dx11_device.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace
{
bool IsT4Family(uint8_t psm) noexcept
{
    return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
}

bool IsClut16Psm(uint32_t cpsm) noexcept
{
    return cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
}

// 将 16-bit RGBA5551 打包为 R32_UINT：低 24 位存展开 RGB8，bit24 保留原始 1-bit Alpha。
// Alpha 的 ta0/ta1/aem 展开延迟到 HLSL，避免只改 TEXA 不重发 LoadClut 时颜色过时。
inline uint32_t PackClut16ToR32(uint32_t raw16) noexcept
{
    const uint32_t r = (raw16 & 0x1Fu) << 3u;
    const uint32_t g = ((raw16 >> 5u) & 0x1Fu) << 3u;
    const uint32_t b = ((raw16 >> 10u) & 0x1Fu) << 3u;
    const uint32_t aBit = (raw16 >> 15u) & 1u;
    return r | (g << 8u) | (b << 16u) | (aBit << 24u);
}
} // namespace

void GSDx11ClutState::MarkStickyFallback(const char *reason) noexcept
{
    stickyFallback_ = true;
    ready_ = false;
    std::snprintf(lastError_, sizeof(lastError_), "%s", reason != nullptr ? reason : "clut_fallback");
}

bool GSDx11ClutState::Initialize(GSDx11Device &device, const uint8_t *hostVram,
                                 uint32_t vramSize, uint32_t clutSlots) noexcept
{
    Shutdown();
    device_ = &device;
    hostVram_ = hostVram;
    vramSize_ = vramSize;
    clutSlots_ = std::clamp<uint32_t>(clutSlots, 8u, 256u);
    stickyFallback_ = false;
    lastError_[0] = '\0';

    if (!device.Ready() || device.Device() == nullptr || device.Context() == nullptr ||
        hostVram_ == nullptr || vramSize_ == 0u)
    {
        MarkStickyFallback("Device or hostVram not ready");
        return false;
    }

    ID3D11Device *dev = device.Device();

    // 能力探测：核实 HD 4400 / 目标驱动支持 R32_UINT 与 R8_UINT 的 2D Texture Load
    UINT sup32 = 0u;
    UINT sup8 = 0u;
    const UINT reqFlags = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_LOAD;
    if (FAILED(dev->CheckFormatSupport(DXGI_FORMAT_R32_UINT, &sup32)) || (sup32 & reqFlags) != reqFlags)
    {
        MarkStickyFallback("DXGI_FORMAT_R32_UINT Texture2D Load unsupported");
        return false;
    }
    if (FAILED(dev->CheckFormatSupport(DXGI_FORMAT_R8_UINT, &sup8)) || (sup8 & reqFlags) != reqFlags)
    {
        MarkStickyFallback("DXGI_FORMAT_R8_UINT Texture2D Load unsupported");
        return false;
    }

    // 创建 512 x clutSlots R32_UINT 环形 CLUT 纹理（默认 512x64x4B = 128 KiB）
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kEntriesPerSlot;
    td.Height = clutSlots_;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R32_UINT;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    std::vector<uint32_t> initZeros(static_cast<size_t>(kEntriesPerSlot) * clutSlots_, 0u);
    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = initZeros.data();
    initData.SysMemPitch = kEntriesPerSlot * sizeof(uint32_t);

    if (FAILED(dev->CreateTexture2D(&td, &initData, clutTex_.GetAddressOf())))
    {
        MarkStickyFallback("CreateTexture2D(clutTex) failed");
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R32_UINT;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1u;
    if (FAILED(dev->CreateShaderResourceView(clutTex_.Get(), &srvd, clutSrv_.GetAddressOf())))
    {
        MarkStickyFallback("CreateShaderResourceView(clutSrv) failed");
        clutTex_.Reset();
        return false;
    }

    shadowClut_.fill(0u);
    currentSlot_ = 0u;
    clutEpoch_ = 1u;
    hasUploadedAny_ = false;
    cbp0Valid_ = false;
    cbp1Valid_ = false;
    csm2MemoValid_ = false;
    ready_ = true;
    return true;
}

void GSDx11ClutState::Shutdown() noexcept
{
    for (auto &e : idxCache_)
    {
        e.srv.Reset();
        e.tex.Reset();
        e.valid = false;
        e.allocW = 0u;
        e.allocH = 0u;
    }
    clutSrv_.Reset();
    clutTex_.Reset();
    scratchIdx_.clear();
    device_ = nullptr;
    ready_ = false;
}

void GSDx11ClutState::Reset() noexcept
{
    shadowClut_.fill(0u);
    currentSlot_ = 0u;
    ++clutEpoch_;
    hasUploadedAny_ = false;
    csm1Slot_ = 0u;
    csm1Epoch_ = 0u;
    csm2Slot_ = 0u;
    csm2Epoch_ = 0u;
    cbp0_ = 0u;
    cbp1_ = 0u;
    cbp0Valid_ = false;
    cbp1Valid_ = false;
    csm2MemoValid_ = false;
    InvalidateVramCache();
}

void GSDx11ClutState::InvalidateVramCache() noexcept
{
    // VRAM 内容变更使索引纹理缓存与 CSM2 备忘录失效；shadowClut_ 保留直到下次 CLD 加载
    for (auto &e : idxCache_)
    {
        e.valid = false;
    }
    csm2MemoValid_ = false;
}

uint32_t GSDx11ClutState::ReadClutEntryPacked(uint32_t cpsm, uint32_t cbp, uint32_t bw,
                                              uint32_t x, uint32_t y) const noexcept
{
    if (hostVram_ == nullptr) return 0u;
    const uint32_t safeBw = (bw == 0u) ? 1u : bw;
    // GSMem Read* 形参为非 const u8*（只读不写），此处去 const 适配既有签名，不改 GSMem。
    uint8_t *vram = const_cast<uint8_t*>(hostVram_);
    switch (cpsm)
    {
    case GS_PSM_CT32:
        return GSMem::ReadCT32(vram, cbp, safeBw, x, y);
    case GS_PSM_CT24:
        return GSMem::ReadCT24(vram, cbp, safeBw, x, y);
    case GS_PSM_CT16:
        return PackClut16ToR32(GSMem::ReadCT16(vram, cbp, safeBw, x, y));
    case GS_PSM_CT16S:
        return PackClut16ToR32(GSMem::ReadCT16S(vram, cbp, safeBw, x, y));
    default:
        return 0u;
    }
}

uint8_t GSDx11ClutState::ReadIndexedTexel(uint8_t psm, uint32_t tbp0, uint32_t tbw,
                                          uint32_t x, uint32_t y) const noexcept
{
    if (hostVram_ == nullptr) return 0u;
    const uint32_t safeBw = (tbw == 0u) ? 1u : tbw;
    uint8_t *vram = const_cast<uint8_t*>(hostVram_);
    switch (psm)
    {
    case GS_PSM_T8:  return static_cast<uint8_t>(GSMem::ReadP8(vram, tbp0, safeBw, x, y) & 0xFFu);
    case GS_PSM_T4:  return static_cast<uint8_t>(GSMem::ReadP4(vram, tbp0, safeBw, x, y) & 0x0Fu);
    case GS_PSM_T8H: return static_cast<uint8_t>(GSMem::ReadP8H(vram, tbp0, safeBw, x, y) & 0xFFu);
    case GS_PSM_T4HL:return static_cast<uint8_t>(GSMem::ReadP4HL(vram, tbp0, safeBw, x, y) & 0x0Fu);
    case GS_PSM_T4HH:return static_cast<uint8_t>(GSMem::ReadP4HH(vram, tbp0, safeBw, x, y) & 0x0Fu);
    default:         return 0u;
    }
}

bool GSDx11ClutState::UploadClutRow(uint32_t slot, const uint32_t *entries512) noexcept
{
    if (!Ready() || device_ == nullptr || device_->Context() == nullptr || clutTex_ == nullptr)
        return false;

    // R7-5：槽环回写到 CSM2 备忘录所在行时，备忘录已被覆写，必须失效。
    if (csm2MemoValid_ && slot == csm2MemoSlot_) csm2MemoValid_ = false;

    D3D11_BOX box{};
    box.left = 0u;
    box.right = kEntriesPerSlot;
    box.top = slot;
    box.bottom = slot + 1u;
    box.front = 0u;
    box.back = 1u;

    device_->Context()->UpdateSubresource(
        clutTex_.Get(), 0u, &box, entries512, kEntriesPerSlot * sizeof(uint32_t), 0u);
    hasUploadedAny_ = true;
    return true;
}

bool GSDx11ClutState::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut,
                               uint32_t vramWriteEpoch, uint32_t &outSlot, uint32_t &outEpoch) noexcept
{
    if (!Ready()) return false;

    // 1. 解析 CLD 加载门控（0=不加载, 1=总加载, 2=总加载+写CBP0, 3=总加载+写CBP1,
    //    4=CBP!=CBP0才加载, 5=CBP!=CBP1才加载）
    bool shouldLoad = false;
    switch (tex0.cld)
    {
    case 0u: shouldLoad = false; break;
    case 1u: shouldLoad = true; break;
    case 2u: shouldLoad = true; cbp0_ = tex0.cbp; cbp0Valid_ = true; break;
    case 3u: shouldLoad = true; cbp1_ = tex0.cbp; cbp1Valid_ = true; break;
    case 4u:
        if (!cbp0Valid_ || cbp0_ != tex0.cbp) { shouldLoad = true; cbp0_ = tex0.cbp; cbp0Valid_ = true; }
        break;
    case 5u:
        if (!cbp1Valid_ || cbp1_ != tex0.cbp) { shouldLoad = true; cbp1_ = tex0.cbp; cbp1Valid_ = true; }
        break;
    default:
        shouldLoad = true;
        break;
    }

    if (!shouldLoad)
    {
        // R7-3：CSM1 未加载（CLD=0/4/5 命中备忘录）时，返回 CSM1 自己的上次槽号；
        // 不能沿用 currentSlot_，否则 CSM2 绘制后会错采 CSM2 临时槽。
        if (!hasUploadedAny_)
        {
            if (!UploadClutRow(currentSlot_, shadowClut_.data()))
            {
                MarkStickyFallback("Initial CLUT upload failed");
                return false;
            }
            csm1Slot_ = currentSlot_;
            csm1Epoch_ = clutEpoch_;
        }
        outSlot = csm1Slot_;
        outEpoch = csm1Epoch_;
        return true;
    }

    const bool isT4 = IsT4Family(tex0.psm);
    const uint32_t count = isT4 ? 16u : 256u;
    const bool clut16 = IsClut16Psm(tex0.cpsm);

    // 2. CSM2（csm != 0）：直接按 texclut(cbw/cou/cov) 线性读出至临时行，不覆盖 CSM1 shadowClut_
    if (tex0.csm != 0u)
    {
        return EnsureCsm2ForDraw(tex0, texclut, vramWriteEpoch, outSlot, outEpoch);
    }

    // 3. CSM1（csm == 0）：按硬件块内布局写入持久化 512 项 shadowClut_
    const uint32_t entryMask = clut16 ? 0x1FFu : 0xFFu;
    const uint32_t csaOffset = clut16
                                   ? (static_cast<uint32_t>(tex0.csa & 0x1Fu) * 16u)
                                   : (isT4 ? (static_cast<uint32_t>(tex0.csa & 0xFu) * 16u) : 0u);

    for (uint32_t i = 0u; i < count; ++i)
    {
        uint32_t cx = 0u;
        uint32_t cy = 0u;
        if (isT4)
        {
            // CSM1 T4：8x2 块排列
            cx = i & 7u;
            cy = i >> 3u;
        }
        else
        {
            // CSM1 T8：16x16 排列，硬件 bit3 与 bit4 交换（每 32 项内两段 8 项对调）
            const uint32_t swiz = (i & 0xE7u) | ((i & 0x08u) << 1u) | ((i & 0x10u) >> 1u);
            cx = swiz & 0xFu;
            cy = swiz >> 4u;
        }
        const uint32_t packed = ReadClutEntryPacked(tex0.cpsm, tex0.cbp, 1u, cx, cy);
        shadowClut_[(csaOffset + i) & entryMask] = packed;
    }

    // 推进槽环并上传 512 项整行（2 KiB），不与前序未完成 Draw 竞争同一槽位
    currentSlot_ = (currentSlot_ + 1u) % clutSlots_;
    ++clutEpoch_;
    if (!UploadClutRow(currentSlot_, shadowClut_.data()))
    {
        MarkStickyFallback("UploadClutRow(CSM1) failed");
        return false;
    }
    csm1Slot_ = currentSlot_;
    csm1Epoch_ = clutEpoch_;
    outSlot = currentSlot_;
    outEpoch = clutEpoch_;
    return true;
}

bool GSDx11ClutState::EnsureCsm2ForDraw(const GSTex0Reg &tex0, const GSTexClutReg &texclut,
                                        uint32_t vramWriteEpoch, uint32_t &outSlot, uint32_t &outEpoch) noexcept
{
    if (!Ready()) return false;

    const bool hit = csm2MemoValid_ &&
                     csm2MemoEpoch_ == csm2Epoch_ &&
                     csm2MemoCbp_ == tex0.cbp &&
                     csm2MemoCpsm_ == tex0.cpsm &&
                     csm2MemoPsm_ == tex0.psm &&
                     csm2MemoCbw_ == texclut.cbw &&
                     csm2MemoCou_ == texclut.cou &&
                     csm2MemoCov_ == texclut.cov;
    if (hit)
    {
        outSlot = csm2MemoSlot_;
        outEpoch = csm2Epoch_;
        return true;
    }

    const bool isT4 = IsT4Family(tex0.psm);
    const uint32_t count = isT4 ? 16u : 256u;
    const uint32_t bw = (texclut.cbw == 0u) ? 1u : static_cast<uint32_t>(texclut.cbw);
    const uint32_t baseX = static_cast<uint32_t>(texclut.cou) * 16u;
    const uint32_t baseY = static_cast<uint32_t>(texclut.cov);

    std::array<uint32_t, kEntriesPerSlot> csm2Row{};
    for (uint32_t i = 0u; i < count; ++i)
    {
        csm2Row[i] = ReadClutEntryPacked(tex0.cpsm, tex0.cbp, bw, baseX + i, baseY);
    }

    // R7-3：CSM2 走独立游标，不占用 CSM1 currentSlot_；避免回环后 CSM1 错采临时槽。
    csm2Slot_ = (csm2Slot_ + 1u) % clutSlots_;
    ++csm2Epoch_;
    if (!UploadClutRow(csm2Slot_, csm2Row.data()))
    {
        MarkStickyFallback("UploadClutRow(CSM2) failed");
        return false;
    }

    csm2MemoValid_ = true;
    csm2MemoEpoch_ = csm2Epoch_;
    csm2MemoCbp_ = tex0.cbp;
    csm2MemoCpsm_ = tex0.cpsm;
    csm2MemoPsm_ = tex0.psm;
    csm2MemoCbw_ = texclut.cbw;
    csm2MemoCou_ = texclut.cou;
    csm2MemoCov_ = texclut.cov;
    csm2MemoSlot_ = csm2Slot_;

    outSlot = csm2Slot_;
    outEpoch = csm2Epoch_;
    return true;
}

ID3D11ShaderResourceView *GSDx11ClutState::EnsureIndexedTexSrv(const GSTex0Reg &tex0,
                                                               uint16_t width, uint16_t height,
                                                               uint32_t vramWriteEpoch) noexcept
{
    if (!Ready() || device_ == nullptr || device_->Device() == nullptr || device_->Context() == nullptr)
        return nullptr;
    if (width == 0u || height == 0u || width > 1024u || height > 1024u)
        return nullptr;

    const IdxTexKey key{tex0.tbp0, tex0.tbw, tex0.psm, width, height, vramWriteEpoch};
    ++useSeq_;

    // 1. 缓存命中检查：同 (tbp0, tbw, psm, w, h, vramWriteEpoch) 直接复用 SRV
    for (auto &e : idxCache_)
    {
        if (e.valid && e.key == key && e.srv != nullptr)
        {
            e.lastUseSeq = useSeq_;
            return e.srv.Get();
        }
    }

    // 2. 优先复用同尺寸的失效槽（省去 CreateTexture2D），否则按 LRU 淘汰最旧槽
    IdxTexEntry *victim = nullptr;
    for (auto &e : idxCache_)
    {
        if (!e.valid && e.tex != nullptr && e.allocW == width && e.allocH == height)
        {
            victim = &e;
            break;
        }
    }
    if (victim == nullptr)
    {
        victim = &idxCache_[0];
        for (auto &e : idxCache_)
        {
            if (!e.valid && e.tex == nullptr)
            {
                victim = &e;
                break;
            }
            if (e.lastUseSeq < victim->lastUseSeq)
            {
                victim = &e;
            }
        }
    }

    // 3. 首次分配或尺寸变化时创建 R8_UINT 2D 纹理与 SRV（失败仅粘性关闭 CLUT）
    if (victim->tex == nullptr || victim->allocW != width || victim->allocH != height)
    {
        victim->srv.Reset();
        victim->tex.Reset();

        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_R8_UINT;
        td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        if (FAILED(device_->Device()->CreateTexture2D(&td, nullptr, victim->tex.GetAddressOf())))
        {
            MarkStickyFallback("CreateTexture2D(idxTex R8_UINT) failed");
            return nullptr;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = DXGI_FORMAT_R8_UINT;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1u;
        if (FAILED(device_->Device()->CreateShaderResourceView(victim->tex.Get(), &srvd, victim->srv.GetAddressOf())))
        {
            victim->tex.Reset();
            MarkStickyFallback("CreateShaderResourceView(idxSrv) failed");
            return nullptr;
        }
        victim->allocW = width;
        victim->allocH = height;
    }

    // 4. 经 GSMem 逐像素解 swizzle 写入线性 R8 缓冲并上传至 t2
    const size_t totalBytes = static_cast<size_t>(width) * height;
    if (scratchIdx_.size() < totalBytes) scratchIdx_.resize(totalBytes);

    for (uint32_t y = 0u; y < height; ++y)
    {
        uint8_t *dstRow = scratchIdx_.data() + static_cast<size_t>(y) * width;
        for (uint32_t x = 0u; x < width; ++x)
        {
            dstRow[x] = ReadIndexedTexel(tex0.psm, tex0.tbp0, tex0.tbw, x, y);
        }
    }

    device_->Context()->UpdateSubresource(
        victim->tex.Get(), 0u, nullptr, scratchIdx_.data(), width, 0u);

    victim->valid = true;
    victim->key = key;
    victim->lastUseSeq = useSeq_;
    return victim->srv.Get();
}
