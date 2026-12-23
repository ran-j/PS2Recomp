// ps2xRuntime/src/lib/gs/dx11/gs_dx11_device.h
// 版本：v2（来源：第 27 轮 / 第二轮补读同步 v2）
// 回执坐标：r_039519957a854ba2 / rc_b5c441b1900dd82b（4 Neon）
// 相对 v1 变更：
//   1. FL 门槛收紧为仅 11_1 / 11_0（移除 FL10.x，低于 11_0 判 PermanentFail 回退 CPU）；
//   2. 落地 4 态生命周期状态机 GSDx11LifecycleState（Never/Ok/TransientFail/PermanentFail）
//      与有界重试常量（kMaxInitRetries=10、kRetryBackoffCalls=120）；
//   3. IsDxReady() 仅反映真实设备与状态机，不读 env；
//   4. 补全 SM5/UAV、dual-source、NoOverwrite structured SRV、structured dynamic buffer 探测；
//   5. 保留预算制设备移除检查（errCheckBudget_）。
// 实测性能墙口径：HD4400 UAV 软光栅 ~1fps、uber-PS ~670ms/帧；一期 M1 基线默认关闭所有实验路径。
#pragma once

#include <cstdint>

#include "runtime/gs/dx11/gs_dx11_config.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

enum class GSDx11LifecycleState : uint8_t {
    Never = 0,
    Ok,
    TransientFail,
    PermanentFail
};

struct GSDx11DeviceCaps {
    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
    bool supportsSm5Uav = false;
    bool supportsDualSourceBlend = false;
    bool supportsNoOverwriteStructuredSrv = false;
    bool supportsStructuredDynamicBuffer = false;
    bool isWarp = false;
    uint32_t vendorId = 0u;
    uint32_t deviceId = 0u;
    char adapterName[128]{};
};

class GSDx11Device {
public:
    static constexpr uint32_t kMaxInitRetries = 10u;
    static constexpr uint32_t kRetryBackoffCalls = 120u; // ~2s @ 60Hz

    GSDx11Device() = default;
    ~GSDx11Device();

    GSDx11Device(const GSDx11Device &) = delete;
    GSDx11Device &operator=(const GSDx11Device &) = delete;

    bool Initialize(const GSDx11Config &cfg);
    bool TryRecoverIfNeeded(const GSDx11Config &cfg);
    void Shutdown() noexcept;

    void MarkLost(bool permanent, const char *reason, long hr = 0) noexcept;
    void NoteFlush() noexcept;
    bool CheckDeviceRemoved() noexcept;

    bool IsDxReady() const noexcept;
    bool Ready() const noexcept { return IsDxReady(); }

    GSDx11LifecycleState State() const noexcept { return state_; }
    uint32_t RetryCount() const noexcept { return retryCount_; }
    long LastErrorHr() const noexcept { return lastErrorHr_; }
    const char *LastError() const noexcept; // 最近一次失败的可读信息（线程本地缓冲）

    ID3D11Device *Device() const noexcept { return device_.Get(); }
    ID3D11Device1 *Device1() const noexcept { return device1_.Get(); }
    ID3D11DeviceContext *Context() const noexcept { return context_.Get(); }
    ID3D11DeviceContext1 *Context1() const noexcept { return context1_.Get(); }
    const GSDx11DeviceCaps &Caps() const noexcept { return caps_; }

private:
    void ProbeCaps(const GSDx11Config &cfg) noexcept;
    void ReleaseComObjects() noexcept;
    static bool IsTransientHr(HRESULT hr) noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Device1> device1_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context1_;

    GSDx11DeviceCaps caps_{};
    GSDx11LifecycleState state_ = GSDx11LifecycleState::Never;
    uint32_t retryCount_ = 0u;
    uint32_t callsSinceFail_ = 0u;
    uint32_t errCheckBudget_ = 64u;
    uint32_t flushesSinceCheck_ = 0u;
    long lastErrorHr_ = 0;
};
#endif // _WIN32
