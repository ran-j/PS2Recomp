// File: ps2xRuntime/include/runtime/gs/gl/gs_gl_context.h
// WGL 独立隐藏窗口 + 自己的 HGLRC（round2，digest R2-12/R2-13）。
// raylib 已在其线程持有 GL 上下文；本上下文在每次 GL 调用束前 MakeCurrent，
// 结束后恢复先前 HGLRC/HDC，避免破坏 raylib 上下文。
// 拿不到硬件 GL（GDI Generic 1.1 / <3.3 / 着色器编译失败）时 ready_=false，
// 上层干净回退 GSCpuBackend，不崩、不卡。
#pragma once

#include "runtime/gs/gl/gs_gl_functions.h"

#include <cstdint>

class GSGlContext
{
public:
    GSGlContext() = default;
    ~GSGlContext();

    GSGlContext(const GSGlContext &) = delete;
    GSGlContext &operator=(const GSGlContext &) = delete;

    bool Initialize() noexcept;
    void Shutdown() noexcept;

    bool MakeCurrent() noexcept;
    void ReleaseCurrent() noexcept;

    bool Ready() const noexcept { return ready_; }
    const char *Renderer() const noexcept { return renderer_; }
    const char *Version() const noexcept { return version_; }
    int GlMajor() const noexcept { return glMajor_; }
    int GlMinor() const noexcept { return glMinor_; }
    const GSGlFunctions &Functions() const noexcept { return fns_; }

private:
    void *hwnd_ = nullptr;    // HWND
    void *hdc_ = nullptr;     // HDC
    void *hglrc_ = nullptr;   // HGLRC
    void *prevHdc_ = nullptr; // 进入前线程原 HDC
    void *prevHglrc_ = nullptr; // 进入前线程原 HGLRC
    GSGlFunctions fns_{};
    int glMajor_ = 0;
    int glMinor_ = 0;
    char renderer_[128]{};
    char version_[128]{};
    bool ready_ = false;

    bool LoadFunctions() noexcept;
    bool DetectVersion() noexcept;
};
