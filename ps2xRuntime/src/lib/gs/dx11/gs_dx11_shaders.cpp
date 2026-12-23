// File: ps2xRuntime/src/lib/gs/dx11/gs_dx11_shaders.cpp
// 来源：reply_16（r_433d51c846193e42/rc_17035554fbe9ddd6，4 Neon；回执 STREAMING，正文自检完整，待编译验证）
#include "gs_dx11_shaders.h"

#include <cstdio>
#include <cstdlib>
#include <d3dcompiler.h>
#include <filesystem>
#include <string>

namespace
{
D3D11_BLEND_OP ToD3DBlendOp(GSDx11BlendOp op) noexcept
{
    switch (op)
    {
    case GSDx11BlendOp::Subtract: return D3D11_BLEND_OP_SUBTRACT;
    case GSDx11BlendOp::RevSubtract: return D3D11_BLEND_OP_REV_SUBTRACT;
    case GSDx11BlendOp::Add:
    default: return D3D11_BLEND_OP_ADD;
    }
}

D3D11_BLEND ToD3DBlendFactor(GSDx11BlendFactor f) noexcept
{
    switch (f)
    {
    case GSDx11BlendFactor::Zero: return D3D11_BLEND_ZERO;
    case GSDx11BlendFactor::One: return D3D11_BLEND_ONE;
    case GSDx11BlendFactor::SrcAlpha: return D3D11_BLEND_SRC_ALPHA;
    case GSDx11BlendFactor::InvSrcAlpha: return D3D11_BLEND_INV_SRC_ALPHA;
    case GSDx11BlendFactor::BlendFactor: return D3D11_BLEND_BLEND_FACTOR;
    case GSDx11BlendFactor::InvBlendFactor: return D3D11_BLEND_INV_BLEND_FACTOR;
    case GSDx11BlendFactor::Src1Alpha: return D3D11_BLEND_SRC1_ALPHA;
    case GSDx11BlendFactor::InvSrc1Alpha: return D3D11_BLEND_INV_SRC1_ALPHA;
    default: return D3D11_BLEND_ONE;
    }
}

D3D11_COMPARISON_FUNC ToD3DCompFunc(GSDx11ComparisonFunc f) noexcept
{
    switch (f)
    {
    case GSDx11ComparisonFunc::Never: return D3D11_COMPARISON_NEVER;
    case GSDx11ComparisonFunc::Greater: return D3D11_COMPARISON_GREATER;
    case GSDx11ComparisonFunc::GreaterEqual: return D3D11_COMPARISON_GREATER_EQUAL;
    case GSDx11ComparisonFunc::Always:
    default: return D3D11_COMPARISON_ALWAYS;
    }
}

std::filesystem::path LocateShaderDir()
{
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(_MSC_VER)
    char *envDir = nullptr;
    size_t len = 0;
    if (_dupenv_s(&envDir, &len, "PS2X_GS_DX11_SHADER_DIR") == 0 && envDir != nullptr)
    {
        fs::path p(envDir);
        std::free(envDir);
        if (fs::exists(p / "gs_uav_vs.hlsl", ec)) return p;
    }
#endif
    wchar_t exeBuf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (n > 0u && n < MAX_PATH)
    {
        const fs::path exeShaders = fs::path(exeBuf).parent_path() / L"shaders";
        if (fs::exists(exeShaders / L"gs_uav_vs.hlsl", ec)) return exeShaders;
    }
    const fs::path rel("shaders");
    if (fs::exists(rel / "gs_uav_vs.hlsl", ec)) return rel;
    return {};
}
} // namespace

GSDx11Shaders::GSDx11Shaders(GSDx11Device &device, const GSDx11Config &config) noexcept
    : device_(device), config_(config)
{
    lastError_[0] = '\0';
}

GSDx11Shaders::~GSDx11Shaders()
{
    Shutdown();
}

void GSDx11Shaders::recordError(const char *stage, HRESULT hr, ID3DBlob *errBlob) noexcept
{
    const char *msg = (errBlob != nullptr && errBlob->GetBufferPointer() != nullptr)
                          ? static_cast<const char *>(errBlob->GetBufferPointer())
                          : "";
    std::snprintf(lastError_, sizeof(lastError_), "%s (0x%08lX) %.180s",
                  stage != nullptr ? stage : "shader",
                  static_cast<unsigned long>(hr), msg);
}

bool GSDx11Shaders::Initialize() noexcept
{
    Shutdown();
    lastError_[0] = '\0';
    failed_ = false;

    if (config_.failTest == GSDx11FailTestMode::Shaders)
    {
        recordError("PS2X_GS_FAIL_TEST(shaders)", E_FAIL);
        failed_ = true;
        return false;
    }
    if (!device_.Ready())
    {
        recordError("DeviceNotReady", E_FAIL);
        failed_ = true;
        return false;
    }
    // v2：SM5/UAV 是 11_0 基线能力；设备已判 FL<11_0 时这里再兜底拒绝，避免建不成 shader
    if (!device_.Caps().supportsSm5Uav)
    {
        recordError("Sm5UavUnsupported", E_FAIL);
        failed_ = true;
        return false;
    }

    ID3D11Device *dev = device_.Device();
    const std::filesystem::path shaderDir = LocateShaderDir();
    if (dev == nullptr || shaderDir.empty())
    {
        recordError("LocateShaderDir", HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
        failed_ = true;
        return false;
    }

    // v2 DXBC 磁盘缓存（PS2X_DX11_SHADER_CACHE，默认 OFF）：
    //   键 FNV-1a 64 位（offset 14695981039346656037，prime 1099511628211），
    //   路径 %TEMP%\zhz3_dx11_cache\<name>_<16hex>.dxbc；一期仅留开关与路径规范，
    //   Blob 落盘/命中回读【实现待定】（二期）。
    const UINT flags = D3DCOMPILE_PACK_MATRIX_ROW_MAJOR | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const std::wstring vsPath = (shaderDir / L"gs_uav_vs.hlsl").wstring();
    const std::wstring psPath = (shaderDir / L"gs_uav_ps.hlsl").wstring();

    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    HRESULT hr = D3DCompileFromFile(vsPath.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                                    "vsMain", "vs_5_0", flags, 0u,
                                    vsBlob.GetAddressOf(), errBlob.GetAddressOf());
    ++stats_.compileCount;
    if (FAILED(hr) || !vsBlob)
    {
        recordError("CompileVS", FAILED(hr) ? hr : E_FAIL, errBlob.Get());
        failed_ = true;
        return false;
    }

    errBlob.Reset();
    hr = D3DCompileFromFile(psPath.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                            "psMain", "ps_5_0", flags, 0u,
                            psBlob.GetAddressOf(), errBlob.GetAddressOf());
    ++stats_.compileCount;
    if (FAILED(hr) || !psBlob)
    {
        recordError("CompilePS", FAILED(hr) ? hr : E_FAIL, errBlob.Get());
        failed_ = true;
        return false;
    }

    hr = dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                                 nullptr, vs_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !vs_) { recordError("CreateVS", hr); failed_ = true; Shutdown(); return false; }

    hr = dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
                                nullptr, ps_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !ps_) { recordError("CreatePS", hr); failed_ = true; Shutdown(); return false; }

    // 与 gs_uav_common.hlsl 中 VsInput 逐字段对齐（总步长 56B）
    const D3D11_INPUT_ELEMENT_DESC layoutDesc[] = {
        {"POSITION", 0u, DXGI_FORMAT_R32G32_FLOAT,       0u,  0u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"COLOR",    0u, DXGI_FORMAT_R32G32B32A32_FLOAT, 0u,  8u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD", 0u, DXGI_FORMAT_R32G32_FLOAT,       0u, 24u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD", 1u, DXGI_FORMAT_R32_FLOAT,          0u, 32u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD", 2u, DXGI_FORMAT_R32G32_UINT,        0u, 36u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD", 3u, DXGI_FORMAT_R32_FLOAT,          0u, 44u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD", 4u, DXGI_FORMAT_R32G32_FLOAT,       0u, 48u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
    };
    hr = dev->CreateInputLayout(layoutDesc, static_cast<UINT>(sizeof(layoutDesc) / sizeof(layoutDesc[0])),
                                vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                                layout_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !layout_) { recordError("CreateInputLayout", hr); failed_ = true; Shutdown(); return false; }

    D3D11_SAMPLER_DESC sd{};
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MinLOD = 0.0f;
    sd.MaxLOD = 0.0f;
    sd.MaxAnisotropy = 1u;

    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    hr = dev->CreateSamplerState(&sd, pointSampler_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !pointSampler_) { recordError("CreatePointSampler", hr); failed_ = true; Shutdown(); return false; }

    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    hr = dev->CreateSamplerState(&sd, linearSampler_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !linearSampler_) { recordError("CreateLinearSampler", hr); failed_ = true; Shutdown(); return false; }

    ready_ = true;
    return true;
}

ID3D11BlendState *GSDx11Shaders::GetBlendState(const GSDx11BlendMapping &map) noexcept
{
    if (!Ready()) return nullptr;
    ID3D11Device *dev = device_.Device();
    if (dev == nullptr) return nullptr;

    const bool enable = map.supported && !(map.srcBlend == GSDx11BlendFactor::One && map.destBlend == GSDx11BlendFactor::Zero);
    const uint32_t key = (enable ? 1u : 0u) | (static_cast<uint32_t>(map.blendOp) << 1u) |
                         (static_cast<uint32_t>(map.srcBlend) << 5u) |
                         (static_cast<uint32_t>(map.destBlend) << 11u) |
                         (map.dualSource ? (1u << 17u) : 0u);

    if (const auto it = blendCache_.find(key); it != blendCache_.end())
    {
        ++stats_.blendCacheHits;
        return it->second.Get();
    }

    D3D11_BLEND_DESC bd{};
    auto &rt = bd.RenderTarget[0];
    rt.BlendEnable = enable ? TRUE : FALSE;
    rt.BlendOp = ToD3DBlendOp(map.blendOp);
    rt.SrcBlend = ToD3DBlendFactor(map.srcBlend);
    rt.DestBlend = ToD3DBlendFactor(map.destBlend);
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_ZERO;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    Microsoft::WRL::ComPtr<ID3D11BlendState> state;
    if (FAILED(dev->CreateBlendState(&bd, state.GetAddressOf())) || !state) return nullptr;
    auto *raw = state.Get();
    blendCache_.emplace(key, std::move(state));
    return raw;
}

ID3D11DepthStencilState *GSDx11Shaders::GetDepthState(GSDx11ComparisonFunc func, bool zWriteEnable) noexcept
{
    if (!Ready()) return nullptr;
    ID3D11Device *dev = device_.Device();
    if (dev == nullptr) return nullptr;

    const uint32_t key = (static_cast<uint32_t>(func) << 1u) | (zWriteEnable ? 1u : 0u);
    if (const auto it = depthCache_.find(key); it != depthCache_.end())
    {
        ++stats_.depthCacheHits;
        return it->second.Get();
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = zWriteEnable ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.DepthFunc = ToD3DCompFunc(func);
    dsd.StencilEnable = FALSE;

    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> state;
    if (FAILED(dev->CreateDepthStencilState(&dsd, state.GetAddressOf())) || !state) return nullptr;
    auto *raw = state.Get();
    depthCache_.emplace(key, std::move(state));
    return raw;
}

void GSDx11Shaders::Shutdown() noexcept
{
    depthCache_.clear();
    blendCache_.clear();
    linearSampler_.Reset();
    pointSampler_.Reset();
    layout_.Reset();
    ps_.Reset();
    vs_.Reset();
    vsV2Inst_.Reset();
    psV2Inst_.Reset();
    layoutV2_.Reset();
    psV2_.Reset();
    vsV2_.Reset();
    v2Ready_ = false;
    ready_ = false;
}

bool GSDx11Shaders::CompileShaderFile(const char *fileName, const char *entry, const char *profile,
                                      ID3DBlob **outBlob) noexcept
{
    if (outBlob == nullptr) return false;
    *outBlob = nullptr;
    const std::filesystem::path shaderDir = LocateShaderDir();
    if (shaderDir.empty())
    {
        recordError("LocateShaderDir", HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
        failed_ = true;
        return false;
    }
    const std::wstring path = (shaderDir / std::filesystem::path(fileName)).wstring();
    Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
    const UINT flags = D3DCOMPILE_PACK_MATRIX_ROW_MAJOR | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const HRESULT hr = D3DCompileFromFile(path.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                                          entry, profile, flags, 0u,
                                          blob.GetAddressOf(), err.GetAddressOf());
    ++stats_.compileCount;
    if (FAILED(hr) || !blob)
    {
        recordError(entry, FAILED(hr) ? hr : E_FAIL, err.Get());
        failed_ = true;
        return false;
    }
    *outBlob = blob.Detach();
    return true;
}

bool GSDx11Shaders::InitializeV2() noexcept
{
    vsV2Inst_.Reset(); psV2Inst_.Reset(); layoutV2_.Reset(); psV2_.Reset(); vsV2_.Reset();
    v2Ready_ = false;
    lastError_[0] = '\0';
    failed_ = false;
    if (!device_.Ready()) { recordError("DeviceNotReady", E_FAIL); failed_ = true; return false; }
    if (!device_.Caps().supportsSm5Uav) { recordError("Sm5UavUnsupported", E_FAIL); failed_ = true; return false; }

    ID3D11Device *dev = device_.Device();
    if (dev == nullptr) return false;

    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob, vsInstBlob, psInstBlob;
    if (!CompileShaderFile("gs_v2_vs.hlsl", "vsV2Main", "vs_5_0", vsBlob.GetAddressOf()) ||
        !CompileShaderFile("gs_v2_ps.hlsl", "psV2Main", "ps_5_0", psBlob.GetAddressOf()))
        return false;

    static constexpr D3D11_INPUT_ELEMENT_DESC kV2Layout[] = {
        {"POSITION",  0u, DXGI_FORMAT_R32G32_FLOAT,   0u,  0u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD",  0u, DXGI_FORMAT_R32G32_FLOAT,   0u,  8u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"COLOR",     0u, DXGI_FORMAT_R8G8B8A8_UNORM, 0u, 16u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD",  1u, DXGI_FORMAT_R32_FLOAT,      0u, 20u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD",  2u, DXGI_FORMAT_R32G32_FLOAT,     0u, 24u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD",  3u, DXGI_FORMAT_R32_FLOAT,       0u, 32u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD",  4u, DXGI_FORMAT_R32_UINT,       0u, 36u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
        {"TEXCOORD",  5u, DXGI_FORMAT_R32G32_FLOAT,   0u, 40u, D3D11_INPUT_PER_VERTEX_DATA, 0u},
    };
    if (FAILED(dev->CreateInputLayout(kV2Layout, static_cast<UINT>(std::size(kV2Layout)),
                                      vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                                      layoutV2_.GetAddressOf())) ||
        FAILED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, vsV2_.GetAddressOf())) ||
        FAILED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, psV2_.GetAddressOf())))
    {
        layoutV2_.Reset(); vsV2_.Reset(); psV2_.Reset();
        failed_ = true;
        return false;
    }

    if (config_.useBatcherV2UavInst &&
        CompileShaderFile("gs_v2_vs.hlsl", "vsV2InstMain", "vs_5_0", vsInstBlob.GetAddressOf()) &&
        CompileShaderFile("gs_v2_ps.hlsl", "psV2InstMain", "ps_5_0", psInstBlob.GetAddressOf()))
    {
        (void)dev->CreateVertexShader(vsInstBlob->GetBufferPointer(), vsInstBlob->GetBufferSize(), nullptr, vsV2Inst_.GetAddressOf());
        (void)dev->CreatePixelShader(psInstBlob->GetBufferPointer(), psInstBlob->GetBufferSize(), nullptr, psV2Inst_.GetAddressOf());
    }
    v2Ready_ = true;
    return true;
}
