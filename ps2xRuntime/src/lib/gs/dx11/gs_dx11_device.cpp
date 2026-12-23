// ps2xRuntime/src/lib/gs/dx11/gs_dx11_device.cpp
// 版本：v2（来源：第 28 轮 / 匹配第 27 轮 gs_dx11_device.h）
// 回执坐标：r_4f776ab275cdcc75 / rc_413583af57dbb531（4 Neon）
// 相对 v1 变更：
//   1. FL 门槛收紧至 11_1 / 11_0（移除 FL10.x，actualLevel < 11_0 直接 PermanentFail）；
//   2. 落地 4 态生命周期状态机（Never/Ok/TransientFail/PermanentFail）与有界退避重试
//      （kMaxInitRetries=10、kRetryBackoffCalls=120）；
//   3. IsDxReady() 仅检查真实设备与状态机，不读环境变量；
//   4. ProbeCaps 补全 MapNoOverwriteOnDynamicBufferSRV、256B 结构化 DYNAMIC 缓冲、
//      SRC1_ALPHA/INV_SRC1_ALPHA 双源混合与 SM5/UAV 探测；
//   5. 失败路径仅写 lastError 缓冲，诊断日志默认全关、不每帧输出。
// 回执坐标：【待填】

#include "gs_dx11_device.h"

#ifdef _WIN32

#include <cstdio>
#include <cstring>

namespace {

thread_local char g_lastDeviceError[256]{};

const char *HrName(HRESULT hr) noexcept {
    switch (hr) {
    case S_OK: return "S_OK";
    case E_INVALIDARG: return "E_INVALIDARG";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    case E_FAIL: return "E_FAIL";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_UNSUPPORTED: return "DXGI_ERROR_UNSUPPORTED";
    case DXGI_ERROR_SDK_COMPONENT_MISSING: return "DXGI_ERROR_SDK_COMPONENT_MISSING";
    default: return "HRESULT_UNKNOWN";
    }
}

void RecordLastError(const char *stage, const char *reason, HRESULT hr) noexcept {
    std::snprintf(g_lastDeviceError, sizeof(g_lastDeviceError),
                  "[gs_dx11_device] %s failed: %s (0x%08lX %s)",
                  stage ? stage : "?",
                  reason ? reason : "?",
                  static_cast<unsigned long>(hr),
                  HrName(hr));
}

void CopyWideToUtf8(const wchar_t *src, char *dst, size_t dstBytes) noexcept {
    if (!dst || dstBytes == 0u) {
        return;
    }
    dst[0] = '\0';
    if (!src || src[0] == L'\0') {
        return;
    }
    const int written = WideCharToMultiByte(
        CP_UTF8, 0u, src, -1, dst, static_cast<int>(dstBytes), nullptr, nullptr);
    if (written <= 0) {
        dst[0] = '\0';
    } else {
        dst[dstBytes - 1u] = '\0';
    }
}

} // namespace

GSDx11Device::~GSDx11Device() {
    Shutdown();
}

void GSDx11Device::ReleaseComObjects() noexcept {
    context1_.Reset();
    context_.Reset();
    device1_.Reset();
    device_.Reset();
}

void GSDx11Device::Shutdown() noexcept {
    ReleaseComObjects();
    caps_ = GSDx11DeviceCaps{};
    state_ = GSDx11LifecycleState::Never;
    retryCount_ = 0u;
    callsSinceFail_ = 0u;
    flushesSinceCheck_ = 0u;
    lastErrorHr_ = 0;
}

bool GSDx11Device::IsTransientHr(HRESULT hr) noexcept {
    switch (hr) {
    case DXGI_ERROR_DEVICE_RESET:
    case DXGI_ERROR_DEVICE_HUNG:
    case DXGI_ERROR_DEVICE_REMOVED:
    case DXGI_ERROR_WAS_STILL_DRAWING:
    case E_OUTOFMEMORY:
        return true;
    default:
        return false;
    }
}

bool GSDx11Device::IsDxReady() const noexcept {
    return state_ == GSDx11LifecycleState::Ok && device_ != nullptr && context_ != nullptr;
}

const char *GSDx11Device::LastError() const noexcept {
    return g_lastDeviceError;
}

void GSDx11Device::NoteFlush() noexcept {
    ++flushesSinceCheck_;
    if (state_ == GSDx11LifecycleState::TransientFail) {
        ++callsSinceFail_;
    }
}

void GSDx11Device::MarkLost(bool permanent, const char *reason, long hr) noexcept {
    lastErrorHr_ = hr;
    ReleaseComObjects();
    flushesSinceCheck_ = 0u;
    callsSinceFail_ = 0u;

    const HRESULT hres = static_cast<HRESULT>(hr);
    RecordLastError("MarkLost", reason ? reason : HrName(hres), hres);

    if (permanent || retryCount_ >= kMaxInitRetries) {
        state_ = GSDx11LifecycleState::PermanentFail;
    } else {
        ++retryCount_;
        state_ = GSDx11LifecycleState::TransientFail;
    }
}

bool GSDx11Device::Initialize(const GSDx11Config &cfg) {
    if (state_ == GSDx11LifecycleState::PermanentFail) {
        return false;
    }
    if (IsDxReady()) {
        return true;
    }

    errCheckBudget_ = (cfg.errCheckBudget > 0u) ? cfg.errCheckBudget : 64u;
    flushesSinceCheck_ = 0u;
    ReleaseComObjects();

    const D3D_DRIVER_TYPE driverType =
        cfg.useWarpAdapter ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
    const UINT createFlags = D3D11_CREATE_DEVICE_SINGLETHREADED;
    const D3D_FEATURE_LEVEL levels11[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };

    D3D_FEATURE_LEVEL actualLevel = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr, driverType, nullptr, createFlags,
        levels11, 2u, D3D11_SDK_VERSION,
        device_.ReleaseAndGetAddressOf(), &actualLevel, context_.ReleaseAndGetAddressOf());

    if (hr == E_INVALIDARG) {
        const D3D_FEATURE_LEVEL level11_0 = D3D_FEATURE_LEVEL_11_0;
        hr = D3D11CreateDevice(
            nullptr, driverType, nullptr, createFlags,
            &level11_0, 1u, D3D11_SDK_VERSION,
            device_.ReleaseAndGetAddressOf(), &actualLevel, context_.ReleaseAndGetAddressOf());
    }

    if (FAILED(hr) || !device_ || !context_) {
        lastErrorHr_ = static_cast<long>(hr);
        ReleaseComObjects();
        RecordLastError("D3D11CreateDevice", HrName(hr), hr);
        if (IsTransientHr(hr) && retryCount_ < kMaxInitRetries) {
            ++retryCount_;
            callsSinceFail_ = 0u;
            state_ = GSDx11LifecycleState::TransientFail;
        } else {
            state_ = GSDx11LifecycleState::PermanentFail;
        }
        return false;
    }

    // FL10.x 能建设备但无法编译/运行 SM5(vs_5_0/ps_5_0) 与 PS UAV 写 VRAM，直接判 PermanentFail
    if (actualLevel < D3D_FEATURE_LEVEL_11_0) {
        lastErrorHr_ = static_cast<long>(DXGI_ERROR_UNSUPPORTED);
        ReleaseComObjects();
        RecordLastError("FeatureLevelCheck", "FL < 11_0 (SM5/UAV unsupported)", DXGI_ERROR_UNSUPPORTED);
        state_ = GSDx11LifecycleState::PermanentFail;
        return false;
    }

    (void)device_.As(&device1_);
    (void)context_.As(&context1_);

    caps_ = GSDx11DeviceCaps{};
    caps_.featureLevel = actualLevel;
    caps_.isWarp = cfg.useWarpAdapter;
    ProbeCaps(cfg);

    state_ = GSDx11LifecycleState::Ok;
    retryCount_ = 0u;
    callsSinceFail_ = 0u;
    lastErrorHr_ = static_cast<long>(S_OK);
    return true;
}

bool GSDx11Device::TryRecoverIfNeeded(const GSDx11Config &cfg) {
    if (IsDxReady()) {
        return true;
    }
    if (state_ == GSDx11LifecycleState::PermanentFail) {
        return false;
    }
    if (state_ == GSDx11LifecycleState::Never) {
        return Initialize(cfg);
    }
    if (retryCount_ >= kMaxInitRetries) {
        state_ = GSDx11LifecycleState::PermanentFail;
        return false;
    }
    if (callsSinceFail_ < kRetryBackoffCalls) {
        return false;
    }
    callsSinceFail_ = 0u;
    return Initialize(cfg);
}

// 第 29 轮续完（r_c5f0a34c1f2f41a6 / rc_a37b293a1fad4530，4 Neon）：接在 TryRecoverIfNeeded 之后

bool GSDx11Device::CheckDeviceRemoved() noexcept {
    if (!IsDxReady()) {
        return true;
    }
    if (flushesSinceCheck_ < errCheckBudget_) {
        return false;
    }
    flushesSinceCheck_ = 0u;

    const HRESULT reason = device_->GetDeviceRemovedReason();
    if (SUCCEEDED(reason)) {
        return false;
    }

    const bool transient =
        reason == DXGI_ERROR_DEVICE_REMOVED ||
        reason == DXGI_ERROR_DEVICE_RESET ||
        reason == DXGI_ERROR_DEVICE_HUNG ||
        reason == DXGI_ERROR_DRIVER_INTERNAL_ERROR ||
        reason == DXGI_ERROR_WAS_STILL_DRAWING;

    MarkLost(!transient, HrName(reason), static_cast<long>(reason));
    return true;
}

void GSDx11Device::ProbeCaps(const GSDx11Config &cfg) noexcept {
    caps_.isWarp = cfg.useWarpAdapter;
    // SM5 / PS UAV 是 D3D_FEATURE_LEVEL_11_0 基线能力
    caps_.supportsSm5Uav = (caps_.featureLevel >= D3D_FEATURE_LEVEL_11_0);
    caps_.supportsNoOverwriteStructuredSrv = false;
    caps_.supportsStructuredDynamicBuffer = false;
    caps_.supportsDualSourceBlend = false;

    // 1. DXGI 适配器信息（失败不阻断，保持 0 / 空串）
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
    if (SUCCEEDED(device_.As(&dxgiDev)) && dxgiDev) {
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                caps_.vendorId = desc.VendorId;
                caps_.deviceId = desc.DeviceId;
                CopyWideToUtf8(desc.Description, caps_.adapterName, sizeof(caps_.adapterName));
            }
        }
    }

    // 2. MapNoOverwriteOnDynamicBufferSRV（失败保守置 false）
    D3D11_FEATURE_DATA_D3D11_OPTIONS opts{};
    if (SUCCEEDED(device_->CheckFeatureSupport(
            D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof(opts)))) {
        caps_.supportsNoOverwriteStructuredSrv =
            (opts.MapNoOverwriteOnDynamicBufferSRV != FALSE);
    }

    // 3. 实测 256B MISC_BUFFER_STRUCTURED + DYNAMIC 缓冲与 SRV（失败保守置 false）
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 256u;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16u;

        Microsoft::WRL::ComPtr<ID3D11Buffer> probeBuf;
        if (SUCCEEDED(device_->CreateBuffer(&bd, nullptr, &probeBuf)) && probeBuf) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement = 0u;
            sd.Buffer.NumElements = 16u;

            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> probeSrv;
            if (SUCCEEDED(device_->CreateShaderResourceView(probeBuf.Get(), &sd, &probeSrv)) &&
                probeSrv) {
                caps_.supportsStructuredDynamicBuffer = true;
            }
        }
    }

    // 4. 实测双源混合 SRC1_ALPHA / INV_SRC1_ALPHA（失败保守置 false；二期 OM 仅绑 1 RTV）
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC1_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC1_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

        Microsoft::WRL::ComPtr<ID3D11BlendState> probeBlend;
        if (SUCCEEDED(device_->CreateBlendState(&bd, &probeBlend)) && probeBlend) {
            caps_.supportsDualSourceBlend = true;
        }
    }
}

#endif // _WIN32
