#include "gs_gl_device.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <GL/gl.h>
// winnt.h 把 MemoryBarrier 定义为 __faststorefence 宏；这里取消，避免把 procs_.MemoryBarrier 成员名展开。
#undef MemoryBarrier
#endif

namespace
{
#ifdef _WIN32
// WGL_ARB_create_context / WGL_ARB_create_context_profile 常量
constexpr int kWglContextMajorVersionArb = 0x2091;
constexpr int kWglContextMinorVersionArb = 0x2092;
constexpr int kWglContextFlagsArb = 0x2094;
constexpr int kWglContextProfileMaskArb = 0x9126;
constexpr int kWglContextCoreProfileBitArb = 0x00000001;
constexpr int kWglContextForwardCompatibleBitArb = 0x0002;
constexpr int kWglContextDebugBitArb = 0x0001;

// WGL_ARB_pixel_format / WGL_EXT_framebuffer_sRGB 常量
constexpr int kWglDrawToWindowArb = 0x2001;
constexpr int kWglSupportOpenGlArb = 0x2010;
constexpr int kWglDoubleBufferArb = 0x2011;
constexpr int kWglAccelerationArb = 0x2003;
constexpr int kWglFullAccelerationArb = 0x2027;
constexpr int kWglPixelTypeArb = 0x2013;
constexpr int kWglTypeRgbaArb = 0x202B;
constexpr int kWglColorBitsArb = 0x2014;
constexpr int kWglAlphaBitsArb = 0x201B;
constexpr int kWglDepthBitsArb = 0x2022;
constexpr int kWglFramebufferSrgbCapableArb = 0x20A9;

using PfnWglGetExtensionsStringArb = const char *(WINAPI *)(HDC);
using PfnWglGetExtensionsStringExt = const char *(WINAPI *)();
using PfnWglCreateContextAttribsArb = HGLRC(WINAPI *)(HDC, HGLRC, const int *);
using PfnWglChoosePixelFormatArb = BOOL(WINAPI *)(HDC, const int *, const FLOAT *, UINT, int *, UINT *);

constexpr wchar_t kOffscreenWindowClassName[] = L"PS2X_GS_GL_OFFSCREEN_WND_V1";

bool IsInvalidWglProc(void *p) noexcept
{
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    return addr == 0u || addr == 1u || addr == 2u || addr == 3u || addr == static_cast<std::uintptr_t>(-1);
}

bool EnsureOffscreenWindowClassRegistered() noexcept
{
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW existing{};
    if (GetClassInfoExW(hInst, kOffscreenWindowClassName, &existing) != 0)
    {
        return true;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = kOffscreenWindowClassName;
    if (RegisterClassExW(&wc) != 0)
    {
        return true;
    }
    return GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

HWND CreateHiddenWindow() noexcept
{
    if (!EnsureOffscreenWindowClassRegistered())
    {
        return nullptr;
    }
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    return CreateWindowExW(
        0,
        kOffscreenWindowClassName,
        L"ps2x_gs_gl_hidden",
        WS_POPUP,
        0,
        0,
        1,
        1,
        nullptr,
        nullptr,
        hInst,
        nullptr);
}
#endif

std::string ToLowerAscii(const char *s)
{
    if (s == nullptr)
    {
        return {};
    }
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool ReadEnvString(const char *name, std::string &out)
{
    out.clear();
#ifdef _WIN32
    char *buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr)
    {
        return false;
    }
    out.assign(buf);
    std::free(buf);
    return !out.empty();
#else
    const char *val = std::getenv(name);
    if (val == nullptr || val[0] == '\0')
    {
        return false;
    }
    out.assign(val);
    return true;
#endif
}

bool ReadEnvBool(const char *name, bool defaultValue)
{
    std::string val;
    if (!ReadEnvString(name, val))
    {
        return defaultValue;
    }
    const std::string lower = ToLowerAscii(val.c_str());
    if (lower == "1" || lower == "true" || lower == "yes" || lower == "on")
    {
        return true;
    }
    if (lower == "0" || lower == "false" || lower == "no" || lower == "off")
    {
        return false;
    }
    return defaultValue;
}

bool HasExtensionToken(const std::string &extList, const char *target) noexcept
{
    if (extList.empty() || target == nullptr || target[0] == '\0')
    {
        return false;
    }
    const size_t targetLen = std::strlen(target);
    size_t pos = 0;
    while (pos < extList.size())
    {
        while (pos < extList.size() && extList[pos] == ' ')
        {
            ++pos;
        }
        const size_t start = pos;
        while (pos < extList.size() && extList[pos] != ' ')
        {
            ++pos;
        }
        if (pos - start == targetLen && extList.compare(start, targetLen, target) == 0)
        {
            return true;
        }
    }
    return false;
}

bool IsKnownSoftwareRenderer(const std::string &vendorLower, const std::string &rendererLower) noexcept
{
    if (vendorLower.empty() || rendererLower.empty())
    {
        return true;
    }
    if (rendererLower.find("gdi generic") != std::string::npos)
    {
        return true;
    }
    if (vendorLower.find("microsoft") != std::string::npos)
    {
        return true;
    }
    if (rendererLower.find("llvmpipe") != std::string::npos ||
        rendererLower.find("softpipe") != std::string::npos ||
        rendererLower.find("swrast") != std::string::npos ||
        rendererLower.find("swiftshader") != std::string::npos ||
        rendererLower.find("basic render driver") != std::string::npos)
    {
        return true;
    }
    return false;
}

template <typename FnPtr>
bool AssignProc(const GSGlDevice &device, const char *name, FnPtr &outFn) noexcept
{
    void *raw = device.ResolveGlProc(name);
    outFn = reinterpret_cast<FnPtr>(raw);
    return outFn != nullptr;
}
} // namespace

// -----------------------------------------------------------------------------
// GSGlScopedMakeCurrent
// -----------------------------------------------------------------------------
GSGlScopedMakeCurrent::GSGlScopedMakeCurrent(GSGlDevice &device) noexcept
{
    bound_ = device.MakeCurrentInternal(prevDc_, prevRc_, changed_);
}

GSGlScopedMakeCurrent::~GSGlScopedMakeCurrent() noexcept
{
    Release();
}

void GSGlScopedMakeCurrent::Release() noexcept
{
    if (changed_)
    {
        GSGlDevice::RestoreCurrentStatic(prevDc_, prevRc_, changed_);
        changed_ = false;
    }
    prevDc_ = nullptr;
    prevRc_ = nullptr;
    bound_ = false;
}

// -----------------------------------------------------------------------------
// GSGlDevice
// -----------------------------------------------------------------------------
GSGlDevice::~GSGlDevice()
{
    Shutdown();
}

bool GSGlDevice::Initialize(const GSGlConfig &config)
{
    Shutdown();

    // 一次性解析诊断与测试开关（默认全部 OFF；热路径不再扫描环境变量）
    debugEnabled_ = config.enableDiagnostics || ReadEnvBool("PS2X_GL_DEBUG", false);
    optInReuseCurrentContext_ = ReadEnvBool("PS2X_GL_REUSE_CURRENT_CTX", false);

    failContextTest_ = (config.failTest == GSGlFailTest::Context);
    failShadersTest_ = (config.failTest == GSGlFailTest::Shaders);

    std::string failTestEnv;
    if (ReadEnvString("PS2X_GL_FAIL_TEST", failTestEnv))
    {
        const std::string lower = ToLowerAscii(failTestEnv.c_str());
        if (lower == "context")
        {
            failContextTest_ = true;
        }
        else if (lower == "shaders")
        {
            failShadersTest_ = true;
        }
    }

    if (failContextTest_)
    {
        if (debugEnabled_)
        {
            std::fprintf(stderr, "[GS-GL] PS2X_GL_FAIL_TEST=context triggered; falling back to CPU backend.\n");
        }
        MarkDeviceLost("PS2X_GL_FAIL_TEST=context");
        return false;
    }

#ifndef _WIN32
    if (debugEnabled_)
    {
        std::fprintf(stderr, "[GS-GL] OpenGL WGL backend is only supported on Windows; falling back to CPU.\n");
    }
    MarkDeviceLost("non-Windows platform");
    return false;
#else
    opengl32Module_ = static_cast<void *>(LoadLibraryW(L"opengl32.dll"));
    if (opengl32Module_ == nullptr)
    {
        if (debugEnabled_)
        {
            std::fprintf(stderr, "[GS-GL] Failed to load opengl32.dll; falling back to CPU.\n");
        }
        MarkDeviceLost("LoadLibraryW(opengl32.dll) failed");
        return false;
    }

    ownerThreadId_ = std::this_thread::get_id();

    // 默认走独立离屏隐藏窗口 + wglCreateContextAttribsARB，避免跨线程/状态污染 raylib 主上下文；
    // 仅当用户显式开启 PS2X_GL_REUSE_CURRENT_CTX=1 时才尝试复用当前线程已绑定的上下文（未实测路径）。
    bool contextCreated = false;
    if (optInReuseCurrentContext_)
    {
        contextCreated = TryAdoptCurrentContext();
    }
    if (!contextCreated)
    {
        contextCreated = CreateOffscreenCoreContext();
    }

    if (!contextCreated)
    {
        CleanupPlatformHandles();
        MarkDeviceLost("WGL Core context creation failed");
        return false;
    }

    bool ok = false;
    {
        GSGlScopedMakeCurrent guard(*this);
        if (guard.IsBound() && LoadGlProcs() && ProbeCapabilities())
        {
            ok = caps_.SupportsGl33Baseline();
        }
    }

    if (!ok)
    {
        if (debugEnabled_)
        {
            LogCapabilities();
            std::fprintf(stderr, "[GS-GL] Hardware GL 3.3+ baseline check failed; cleaning up and falling back to CPU.\n");
        }
        CleanupPlatformHandles();
        caps_ = GSGlCaps{};
        procs_ = GSGlProcs{};
        MarkDeviceLost("GL 3.3+ hardware baseline or proc loading failed");
        return false;
    }

    glReady_ = true;
    deviceLost_.store(false, std::memory_order_release);
    if (debugEnabled_)
    {
        LogCapabilities();
    }
    return true;
#endif
}

void GSGlDevice::Shutdown() noexcept
{
    glReady_ = false;
    CleanupPlatformHandles();
    caps_ = GSGlCaps{};
    procs_ = GSGlProcs{};
    ownerThreadId_ = std::thread::id{};
}

void GSGlDevice::MarkDeviceLost(const char *reason) noexcept
{
    const bool alreadyLost = deviceLost_.exchange(true, std::memory_order_acq_rel);
    glReady_ = false;
    if (!alreadyLost && debugEnabled_ && reason != nullptr)
    {
        std::fprintf(stderr, "[GS-GL] Sticky device lost set (%s); delegating all future calls to GSCpuBackend.\n",
                     reason);
    }
}

bool GSGlDevice::CheckAndHandleContextLoss() noexcept
{
    if (!IsReady())
    {
        return true;
    }
    if (caps_.hasGraphicsResetStatus && procs_.GetGraphicsResetStatus != nullptr)
    {
        const GSGlEnum status = procs_.GetGraphicsResetStatus();
        if (status != gs_gl_const::kNoError)
        {
            MarkDeviceLost("glGetGraphicsResetStatus reported reset");
            return true;
        }
    }
    if (procs_.GetError != nullptr)
    {
        const GSGlEnum err = procs_.GetError();
        if (err == gs_gl_const::kContextLost || err == gs_gl_const::kOutOfMemory)
        {
            MarkDeviceLost(err == gs_gl_const::kContextLost ? "GL_CONTEXT_LOST" : "GL_OUT_OF_MEMORY");
            return true;
        }
    }
    return false;
}

void *GSGlDevice::ResolveGlProc(const char *name) const noexcept
{
#ifndef _WIN32
    (void)name;
    return nullptr;
#else
    if (name == nullptr || name[0] == '\0')
    {
        return nullptr;
    }
    void *p = reinterpret_cast<void *>(wglGetProcAddress(name));
    if (!IsInvalidWglProc(p))
    {
        return p;
    }
    if (opengl32Module_ != nullptr)
    {
        p = reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(opengl32Module_), name));
        if (p != nullptr)
        {
            return p;
        }
    }
    return nullptr;
#endif
}

bool GSGlDevice::MakeCurrentInternal(void *&outPrevDc, void *&outPrevRc, bool &outChanged) noexcept
{
    outPrevDc = nullptr;
    outPrevRc = nullptr;
    outChanged = false;

#ifndef _WIN32
    return false;
#else
    if (hdc_ == nullptr || hglrc_ == nullptr || deviceLost_.load(std::memory_order_acquire))
    {
        return false;
    }

    HDC curDc = wglGetCurrentDC();
    HGLRC curRc = wglGetCurrentContext();
    if (curDc == static_cast<HDC>(hdc_) && curRc == static_cast<HGLRC>(hglrc_))
    {
        return true;
    }

    // 复用外部上下文（如 raylib 主上下文）时严禁跨线程窃取所有权
    if (!ownsContext_ && std::this_thread::get_id() != ownerThreadId_)
    {
        MarkDeviceLost("adopted external GL context accessed from non-owner thread");
        return false;
    }

    outPrevDc = static_cast<void *>(curDc);
    outPrevRc = static_cast<void *>(curRc);
    if (wglMakeCurrent(static_cast<HDC>(hdc_), static_cast<HGLRC>(hglrc_)) == FALSE)
    {
        MarkDeviceLost("wglMakeCurrent failed");
        return false;
    }
    outChanged = true;
    return true;
#endif
}

void GSGlDevice::RestoreCurrentStatic(void *prevDc, void *prevRc, bool changed) noexcept
{
#ifndef _WIN32
    (void)prevDc;
    (void)prevRc;
    (void)changed;
#else
    if (!changed)
    {
        return;
    }
    if (prevDc != nullptr && prevRc != nullptr)
    {
        wglMakeCurrent(static_cast<HDC>(prevDc), static_cast<HGLRC>(prevRc));
    }
    else
    {
        wglMakeCurrent(nullptr, nullptr);
    }
#endif
}

bool GSGlDevice::TryAdoptCurrentContext() noexcept
{
#ifndef _WIN32
    return false;
#else
    // [待实测 / 未验证路径] 复用 raylib 已创建的 GL 上下文：仅在显式 opt-in 且当前线程已有上下文时生效
    HDC curDc = wglGetCurrentDC();
    HGLRC curRc = wglGetCurrentContext();
    if (curDc == nullptr || curRc == nullptr)
    {
        if (debugEnabled_)
        {
            std::fprintf(stderr, "[GS-GL] PS2X_GL_REUSE_CURRENT_CTX=1 requested, but no current WGL context; "
                                 "falling back to offscreen hidden window.\n");
        }
        return false;
    }

    hdc_ = static_cast<void *>(curDc);
    hglrc_ = static_cast<void *>(curRc);
    hwnd_ = nullptr;
    ownsContext_ = false;
    caps_.adoptedExistingContext = true;

    if (debugEnabled_)
    {
        std::fprintf(stderr, "[GS-GL] Adopted existing current WGL context on owner thread (non-owning).\n");
    }
    return true;
#endif
}

bool GSGlDevice::CreateOffscreenCoreContext() noexcept
{
#ifndef _WIN32
    return false;
#else
    // 保存调用线程原有 WGL 上下文（例如 raylib/GLFW），退出函数前恢复
    HDC savedDc = wglGetCurrentDC();
    HGLRC savedRc = wglGetCurrentContext();
    auto restoreSaved = [&]() noexcept {
        if (savedDc != nullptr && savedRc != nullptr)
        {
            wglMakeCurrent(savedDc, savedRc);
        }
        else
        {
            wglMakeCurrent(nullptr, nullptr);
        }
    };

    // 第 1 步：创建临时离屏窗口与 GL 1.1 Dummy 上下文以解析 WGL 扩展入口
    HWND dummyWnd = CreateHiddenWindow();
    if (dummyWnd == nullptr)
    {
        return false;
    }
    HDC dummyDc = GetDC(dummyWnd);
    if (dummyDc == nullptr)
    {
        DestroyWindow(dummyWnd);
        return false;
    }

    PIXELFORMATDESCRIPTOR dummyPfd{};
    dummyPfd.nSize = sizeof(PIXELFORMATDESCRIPTOR);
    dummyPfd.nVersion = 1;
    dummyPfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    dummyPfd.iPixelType = PFD_TYPE_RGBA;
    dummyPfd.cColorBits = 32;
    dummyPfd.cAlphaBits = 8;
    dummyPfd.cDepthBits = 24;
    dummyPfd.iLayerType = PFD_MAIN_PLANE;

    const int dummyPf = ChoosePixelFormat(dummyDc, &dummyPfd);
    if (dummyPf == 0 || SetPixelFormat(dummyDc, dummyPf, &dummyPfd) == FALSE)
    {
        ReleaseDC(dummyWnd, dummyDc);
        DestroyWindow(dummyWnd);
        return false;
    }

    HGLRC dummyRc = wglCreateContext(dummyDc);
    if (dummyRc == nullptr || wglMakeCurrent(dummyDc, dummyRc) == FALSE)
    {
        if (dummyRc != nullptr)
        {
            wglDeleteContext(dummyRc);
        }
        ReleaseDC(dummyWnd, dummyDc);
        DestroyWindow(dummyWnd);
        restoreSaved();
        return false;
    }

    auto pWglGetExtArb = reinterpret_cast<PfnWglGetExtensionsStringArb>(wglGetProcAddress("wglGetExtensionsStringARB"));
    auto pWglGetExtExt = reinterpret_cast<PfnWglGetExtensionsStringExt>(wglGetProcAddress("wglGetExtensionsStringEXT"));
    auto pWglCreateCtxAttribs =
        reinterpret_cast<PfnWglCreateContextAttribsArb>(wglGetProcAddress("wglCreateContextAttribsARB"));
    auto pWglChoosePfArb =
        reinterpret_cast<PfnWglChoosePixelFormatArb>(wglGetProcAddress("wglChoosePixelFormatARB"));

    std::string wglExtStr;
    if (!IsInvalidWglProc(reinterpret_cast<void *>(pWglGetExtArb)))
    {
        const char *s = pWglGetExtArb(dummyDc);
        if (s != nullptr)
        {
            wglExtStr.assign(s);
        }
    }
    else if (!IsInvalidWglProc(reinterpret_cast<void *>(pWglGetExtExt)))
    {
        const char *s = pWglGetExtExt();
        if (s != nullptr)
        {
            wglExtStr.assign(s);
        }
    }

    caps_.hasWglCreateContext = HasExtensionToken(wglExtStr, "WGL_ARB_create_context") &&
                                !IsInvalidWglProc(reinterpret_cast<void *>(pWglCreateCtxAttribs));
    caps_.hasWglCreateContextProfile = HasExtensionToken(wglExtStr, "WGL_ARB_create_context_profile");
    const bool hasWglPixelFormat = HasExtensionToken(wglExtStr, "WGL_ARB_pixel_format") &&
                                   !IsInvalidWglProc(reinterpret_cast<void *>(pWglChoosePfArb));
    const bool hasWglSrgb = HasExtensionToken(wglExtStr, "WGL_EXT_framebuffer_sRGB") ||
                            HasExtensionToken(wglExtStr, "WGL_ARB_framebuffer_sRGB");
    caps_.hasFramebufferSrgb = hasWglSrgb;

    // 销毁 Dummy 上下文与窗口
    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(dummyRc);
    ReleaseDC(dummyWnd, dummyDc);
    DestroyWindow(dummyWnd);

    if (!caps_.hasWglCreateContext || !caps_.hasWglCreateContextProfile)
    {
        if (debugEnabled_)
        {
            std::fprintf(stderr, "[GS-GL] WGL_ARB_create_context(_profile) unavailable.\n");
        }
        restoreSaved();
        return false;
    }

    // 第 2 步：创建正式离屏隐藏窗口并选择支持硬件加速（可选 sRGB）的像素格式
    HWND realWnd = CreateHiddenWindow();
    if (realWnd == nullptr)
    {
        restoreSaved();
        return false;
    }
    HDC realDc = GetDC(realWnd);
    if (realDc == nullptr)
    {
        DestroyWindow(realWnd);
        restoreSaved();
        return false;
    }

    int chosenPf = 0;
    if (hasWglPixelFormat)
    {
        int attribs[24]{};
        int idx = 0;
        attribs[idx++] = kWglDrawToWindowArb;
        attribs[idx++] = 1;
        attribs[idx++] = kWglSupportOpenGlArb;
        attribs[idx++] = 1;
        attribs[idx++] = kWglDoubleBufferArb;
        attribs[idx++] = 1;
        attribs[idx++] = kWglAccelerationArb;
        attribs[idx++] = kWglFullAccelerationArb;
        attribs[idx++] = kWglPixelTypeArb;
        attribs[idx++] = kWglTypeRgbaArb;
        attribs[idx++] = kWglColorBitsArb;
        attribs[idx++] = 32;
        attribs[idx++] = kWglAlphaBitsArb;
        attribs[idx++] = 8;
        attribs[idx++] = kWglDepthBitsArb;
        attribs[idx++] = 24;
        if (hasWglSrgb)
        {
            attribs[idx++] = kWglFramebufferSrgbCapableArb;
            attribs[idx++] = 1;
        }
        attribs[idx++] = 0;

        UINT numFormats = 0;
        if (pWglChoosePfArb(realDc, attribs, nullptr, 1, &chosenPf, &numFormats) == FALSE || numFormats == 0)
        {
            chosenPf = 0;
        }
    }

    PIXELFORMATDESCRIPTOR realPfd{};
    if (chosenPf != 0)
    {
        DescribePixelFormat(realDc, chosenPf, sizeof(PIXELFORMATDESCRIPTOR), &realPfd);
    }
    else
    {
        realPfd = dummyPfd;
        chosenPf = ChoosePixelFormat(realDc, &realPfd);
    }

    if (chosenPf == 0 || SetPixelFormat(realDc, chosenPf, &realPfd) == FALSE)
    {
        ReleaseDC(realWnd, realDc);
        DestroyWindow(realWnd);
        restoreSaved();
        return false;
    }

    // 第 3 步：能力分级逐级尝试 GL 4.6 -> 4.5 -> 4.4 -> 4.3 -> 4.2 -> 3.3 Core
    // 禁止假设 4.3+ 一定可用（参考机 HD4400 实际可能只报 GL 3.3）
    struct VersionAttempt
    {
        int major;
        int minor;
    };
    constexpr std::array<VersionAttempt, 6> kAttempts{{
        {4, 6},
        {4, 5},
        {4, 4},
        {4, 3},
        {4, 2},
        {3, 3},
    }};

    HGLRC realRc = nullptr;
    for (const VersionAttempt &attempt : kAttempts)
    {
        const int contextFlags =
            kWglContextForwardCompatibleBitArb | (debugEnabled_ ? kWglContextDebugBitArb : 0);
        const int ctxAttribs[] = {
            kWglContextMajorVersionArb,
            attempt.major,
            kWglContextMinorVersionArb,
            attempt.minor,
            kWglContextProfileMaskArb,
            kWglContextCoreProfileBitArb,
            kWglContextFlagsArb,
            contextFlags,
            0,
        };

        realRc = pWglCreateCtxAttribs(realDc, nullptr, ctxAttribs);
        if (realRc != nullptr)
        {
            if (debugEnabled_)
            {
                std::fprintf(stderr, "[GS-GL] Created offscreen WGL Core context %d.%d.\n",
                             attempt.major, attempt.minor);
            }
            break;
        }
    }

    if (realRc == nullptr)
    {
        if (debugEnabled_)
        {
            std::fprintf(stderr, "[GS-GL] Failed to create any WGL Core context (4.6 down to 3.3).\n");
        }
        ReleaseDC(realWnd, realDc);
        DestroyWindow(realWnd);
        restoreSaved();
        return false;
    }

    hwnd_ = static_cast<void *>(realWnd);
    hdc_ = static_cast<void *>(realDc);
    hglrc_ = static_cast<void *>(realRc);
    ownsContext_ = true;

    restoreSaved();
    return true;
#endif
}

bool GSGlDevice::LoadGlProcs() noexcept
{
    bool requiredOk = true;

    // GL 1.1 必需入口
    requiredOk &= AssignProc(*this, "glGetError", procs_.GetError);
    requiredOk &= AssignProc(*this, "glGetString", procs_.GetString);
    requiredOk &= AssignProc(*this, "glGetIntegerv", procs_.GetIntegerv);
    requiredOk &= AssignProc(*this, "glEnable", procs_.Enable);
    requiredOk &= AssignProc(*this, "glDisable", procs_.Disable);
    requiredOk &= AssignProc(*this, "glViewport", procs_.Viewport);
    requiredOk &= AssignProc(*this, "glScissor", procs_.Scissor);
    requiredOk &= AssignProc(*this, "glClearColor", procs_.ClearColor);
    requiredOk &= AssignProc(*this, "glClear", procs_.Clear);
    requiredOk &= AssignProc(*this, "glColorMask", procs_.ColorMask);
    requiredOk &= AssignProc(*this, "glDepthMask", procs_.DepthMask);
    requiredOk &= AssignProc(*this, "glDepthFunc", procs_.DepthFunc);
    requiredOk &= AssignProc(*this, "glBlendFunc", procs_.BlendFunc);
    requiredOk &= AssignProc(*this, "glDrawArrays", procs_.DrawArrays);
    requiredOk &= AssignProc(*this, "glReadPixels", procs_.ReadPixels);
    requiredOk &= AssignProc(*this, "glFinish", procs_.Finish);
    requiredOk &= AssignProc(*this, "glFlush", procs_.Flush);
    requiredOk &= AssignProc(*this, "glGenTextures", procs_.GenTextures);
    requiredOk &= AssignProc(*this, "glDeleteTextures", procs_.DeleteTextures);
    requiredOk &= AssignProc(*this, "glBindTexture", procs_.BindTexture);
    requiredOk &= AssignProc(*this, "glTexParameteri", procs_.TexParameteri);
    requiredOk &= AssignProc(*this, "glTexImage2D", procs_.TexImage2D);
    requiredOk &= AssignProc(*this, "glTexSubImage2D", procs_.TexSubImage2D);
    requiredOk &= AssignProc(*this, "glPixelStorei", procs_.PixelStorei);
    requiredOk &= AssignProc(*this, "glReadBuffer", procs_.ReadBuffer);
    requiredOk &= AssignProc(*this, "glDrawBuffer", procs_.DrawBuffer);

    // GL 1.3 - 3.3 Core 必需入口
    requiredOk &= AssignProc(*this, "glGetStringi", procs_.GetStringi);
    requiredOk &= AssignProc(*this, "glActiveTexture", procs_.ActiveTexture);
    requiredOk &= AssignProc(*this, "glBlendFuncSeparate", procs_.BlendFuncSeparate);
    requiredOk &= AssignProc(*this, "glBlendEquationSeparate", procs_.BlendEquationSeparate);
    requiredOk &= AssignProc(*this, "glBlendColor", procs_.BlendColor);

    requiredOk &= AssignProc(*this, "glGenBuffers", procs_.GenBuffers);
    requiredOk &= AssignProc(*this, "glDeleteBuffers", procs_.DeleteBuffers);
    requiredOk &= AssignProc(*this, "glBindBuffer", procs_.BindBuffer);
    requiredOk &= AssignProc(*this, "glBufferData", procs_.BufferData);
    requiredOk &= AssignProc(*this, "glBufferSubData", procs_.BufferSubData);
    requiredOk &= AssignProc(*this, "glMapBufferRange", procs_.MapBufferRange);
    requiredOk &= AssignProc(*this, "glUnmapBuffer", procs_.UnmapBuffer);
    requiredOk &= AssignProc(*this, "glTexBuffer", procs_.TexBuffer);

    requiredOk &= AssignProc(*this, "glGenVertexArrays", procs_.GenVertexArrays);
    requiredOk &= AssignProc(*this, "glDeleteVertexArrays", procs_.DeleteVertexArrays);
    requiredOk &= AssignProc(*this, "glBindVertexArray", procs_.BindVertexArray);
    requiredOk &= AssignProc(*this, "glEnableVertexAttribArray", procs_.EnableVertexAttribArray);
    requiredOk &= AssignProc(*this, "glVertexAttribPointer", procs_.VertexAttribPointer);
    requiredOk &= AssignProc(*this, "glVertexAttribIPointer", procs_.VertexAttribIPointer);

    requiredOk &= AssignProc(*this, "glCreateShader", procs_.CreateShader);
    requiredOk &= AssignProc(*this, "glDeleteShader", procs_.DeleteShader);
    requiredOk &= AssignProc(*this, "glShaderSource", procs_.ShaderSource);
    requiredOk &= AssignProc(*this, "glCompileShader", procs_.CompileShader);
    requiredOk &= AssignProc(*this, "glGetShaderiv", procs_.GetShaderiv);
    requiredOk &= AssignProc(*this, "glGetShaderInfoLog", procs_.GetShaderInfoLog);

    requiredOk &= AssignProc(*this, "glCreateProgram", procs_.CreateProgram);
    requiredOk &= AssignProc(*this, "glDeleteProgram", procs_.DeleteProgram);
    requiredOk &= AssignProc(*this, "glAttachShader", procs_.AttachShader);
    requiredOk &= AssignProc(*this, "glLinkProgram", procs_.LinkProgram);
    requiredOk &= AssignProc(*this, "glGetProgramiv", procs_.GetProgramiv);
    requiredOk &= AssignProc(*this, "glGetProgramInfoLog", procs_.GetProgramInfoLog);
    requiredOk &= AssignProc(*this, "glUseProgram", procs_.UseProgram);
    requiredOk &= AssignProc(*this, "glGetUniformLocation", procs_.GetUniformLocation);
    requiredOk &= AssignProc(*this, "glUniform1i", procs_.Uniform1i);
    requiredOk &= AssignProc(*this, "glUniform1ui", procs_.Uniform1ui);
    requiredOk &= AssignProc(*this, "glUniform1f", procs_.Uniform1f);
    requiredOk &= AssignProc(*this, "glUniform2f", procs_.Uniform2f);
    requiredOk &= AssignProc(*this, "glUniform4f", procs_.Uniform4f);
    requiredOk &= AssignProc(*this, "glUniform4ui", procs_.Uniform4ui);
    requiredOk &= AssignProc(*this, "glUniform4iv", procs_.Uniform4iv);

    requiredOk &= AssignProc(*this, "glGenFramebuffers", procs_.GenFramebuffers);
    requiredOk &= AssignProc(*this, "glDeleteFramebuffers", procs_.DeleteFramebuffers);
    requiredOk &= AssignProc(*this, "glBindFramebuffer", procs_.BindFramebuffer);
    requiredOk &= AssignProc(*this, "glFramebufferTexture2D", procs_.FramebufferTexture2D);
    requiredOk &= AssignProc(*this, "glCheckFramebufferStatus", procs_.CheckFramebufferStatus);
    requiredOk &= AssignProc(*this, "glBlitFramebuffer", procs_.BlitFramebuffer);

    requiredOk &= AssignProc(*this, "glFenceSync", procs_.FenceSync);
    requiredOk &= AssignProc(*this, "glClientWaitSync", procs_.ClientWaitSync);
    requiredOk &= AssignProc(*this, "glDeleteSync", procs_.DeleteSync);

    // 可选 GL 4.2+ / 扩展入口（允许为空，由 ProbeCapabilities 保守降级能力位）
    AssignProc(*this, "glBindImageTexture", procs_.BindImageTexture);
    AssignProc(*this, "glMemoryBarrier", procs_.MemoryBarrier);
    AssignProc(*this, "glBufferStorage", procs_.BufferStorage);
    if (!AssignProc(*this, "glTextureBarrier", procs_.TextureBarrier))
    {
        AssignProc(*this, "glTextureBarrierNV", procs_.TextureBarrier);
    }
    if (!AssignProc(*this, "glGetGraphicsResetStatus", procs_.GetGraphicsResetStatus))
    {
        AssignProc(*this, "glGetGraphicsResetStatusARB", procs_.GetGraphicsResetStatus);
    }

    return requiredOk;
}

bool GSGlDevice::ProbeCapabilities() noexcept
{
    if (procs_.GetString == nullptr || procs_.GetIntegerv == nullptr || procs_.GetStringi == nullptr)
    {
        return false;
    }

    const char *vendorRaw = reinterpret_cast<const char *>(procs_.GetString(gs_gl_const::kVendor));
    const char *rendererRaw = reinterpret_cast<const char *>(procs_.GetString(gs_gl_const::kRenderer));
    const char *versionRaw = reinterpret_cast<const char *>(procs_.GetString(gs_gl_const::kVersion));
    const char *glslRaw = reinterpret_cast<const char *>(procs_.GetString(gs_gl_const::kShadingLanguageVersion));

    caps_.vendor = vendorRaw != nullptr ? vendorRaw : "";
    caps_.renderer = rendererRaw != nullptr ? rendererRaw : "";
    caps_.versionString = versionRaw != nullptr ? versionRaw : "";
    caps_.glslVersionString = glslRaw != nullptr ? glslRaw : "";

    const std::string vendorLower = ToLowerAscii(vendorRaw);
    const std::string rendererLower = ToLowerAscii(rendererRaw);
    caps_.isHardwareRenderer = !IsKnownSoftwareRenderer(vendorLower, rendererLower);

    GSGlInt maj = 0;
    GSGlInt min = 0;
    procs_.GetIntegerv(gs_gl_const::kMajorVersion, &maj);
    procs_.GetIntegerv(gs_gl_const::kMinorVersion, &min);
    if (maj > 0)
    {
        caps_.majorVersion = static_cast<uint32_t>(maj);
        caps_.minorVersion = (min >= 0) ? static_cast<uint32_t>(min) : 0u;
    }

    GSGlInt maxTex = 0;
    GSGlInt maxTbo = 0;
    procs_.GetIntegerv(gs_gl_const::kMaxTextureSize, &maxTex);
    procs_.GetIntegerv(gs_gl_const::kMaxTextureBufferSize, &maxTbo);
    caps_.maxTextureSize = (maxTex > 0) ? static_cast<uint32_t>(maxTex) : 0u;
    caps_.maxTextureBufferSize = (maxTbo > 0) ? static_cast<uint32_t>(maxTbo) : 0u;

    // 枚举 Core Profile 扩展列表
    bool extImageLoadStore = false;
    bool extBufferStorage = false;
    bool extTextureBarrier = false;
    bool extFramebufferSrgb = false;
    bool extRobustness = false;

    GSGlInt numExt = 0;
    procs_.GetIntegerv(gs_gl_const::kNumExtensions, &numExt);
    for (GSGlInt i = 0; i < numExt; ++i)
    {
        const char *ext = reinterpret_cast<const char *>(
            procs_.GetStringi(gs_gl_const::kExtensions, static_cast<GSGlUint>(i)));
        if (ext == nullptr)
        {
            continue;
        }
        if (std::strcmp(ext, "GL_ARB_shader_image_load_store") == 0)
        {
            extImageLoadStore = true;
        }
        else if (std::strcmp(ext, "GL_ARB_buffer_storage") == 0)
        {
            extBufferStorage = true;
        }
        else if (std::strcmp(ext, "GL_ARB_texture_barrier") == 0 ||
                 std::strcmp(ext, "GL_NV_texture_barrier") == 0)
        {
            extTextureBarrier = true;
        }
        else if (std::strcmp(ext, "GL_ARB_framebuffer_sRGB") == 0 ||
                 std::strcmp(ext, "GL_EXT_framebuffer_sRGB") == 0)
        {
            extFramebufferSrgb = true;
        }
        else if (std::strcmp(ext, "GL_ARB_robustness") == 0 ||
                 std::strcmp(ext, "GL_KHR_robustness") == 0)
        {
            extRobustness = true;
        }
    }

    const bool ver42Plus = (caps_.majorVersion > 4u) || (caps_.majorVersion == 4u && caps_.minorVersion >= 2u);
    const bool ver44Plus = (caps_.majorVersion > 4u) || (caps_.majorVersion == 4u && caps_.minorVersion >= 4u);
    const bool ver45Plus = (caps_.majorVersion > 4u) || (caps_.majorVersion == 4u && caps_.minorVersion >= 5u);

    caps_.hasSync = (procs_.FenceSync != nullptr && procs_.ClientWaitSync != nullptr && procs_.DeleteSync != nullptr);
    caps_.hasFramebufferSrgb = caps_.hasFramebufferSrgb || extFramebufferSrgb || (caps_.majorVersion >= 3u);

    // 仅当版本/扩展满足且函数指针非空时置位，否则保守降级为 false
    caps_.hasImageLoadStore = (ver42Plus || extImageLoadStore) &&
                              (procs_.BindImageTexture != nullptr) &&
                              (procs_.MemoryBarrier != nullptr);
    caps_.hasPersistentCoherentMap = (ver44Plus || extBufferStorage) &&
                                     (procs_.BufferStorage != nullptr);
    caps_.hasTextureBarrier = (ver45Plus || extTextureBarrier) &&
                              (procs_.TextureBarrier != nullptr);
    caps_.hasGraphicsResetStatus = (ver45Plus || extRobustness) &&
                                   (procs_.GetGraphicsResetStatus != nullptr);

    // 4 MiB VRAM TBO 需要至少 1M 个 R32UI texel（若驱动不支持则降级失败）
    constexpr uint32_t kMinVramTexels = 1024u * 1024u;
    if (caps_.maxTextureBufferSize < kMinVramTexels)
    {
        return false;
    }

    return caps_.SupportsGl33Baseline();
}

void GSGlDevice::LogCapabilities() const noexcept
{
    std::fprintf(
        stderr,
        "[GS-GL] Caps: GL %u.%u (%s) | Vendor='%s' | Renderer='%s' | GLSL='%s' | HW=%d | Adopted=%d | "
        "imageStore=%d | persistentMap=%d | texBarrier=%d | sRGB=%d | resetStatus=%d | maxTex=%u | maxTBO=%u\n",
        caps_.majorVersion,
        caps_.minorVersion,
        caps_.versionString.c_str(),
        caps_.vendor.c_str(),
        caps_.renderer.c_str(),
        caps_.glslVersionString.c_str(),
        caps_.isHardwareRenderer ? 1 : 0,
        caps_.adoptedExistingContext ? 1 : 0,
        caps_.hasImageLoadStore ? 1 : 0,
        caps_.hasPersistentCoherentMap ? 1 : 0,
        caps_.hasTextureBarrier ? 1 : 0,
        caps_.hasFramebufferSrgb ? 1 : 0,
        caps_.hasGraphicsResetStatus ? 1 : 0,
        caps_.maxTextureSize,
        caps_.maxTextureBufferSize);
}

void GSGlDevice::CleanupPlatformHandles() noexcept
{
#ifdef _WIN32
    if (ownsContext_)
    {
        if (hglrc_ != nullptr)
        {
            if (wglGetCurrentContext() == static_cast<HGLRC>(hglrc_))
            {
                wglMakeCurrent(nullptr, nullptr);
            }
            wglDeleteContext(static_cast<HGLRC>(hglrc_));
        }
        if (hdc_ != nullptr && hwnd_ != nullptr)
        {
            ReleaseDC(static_cast<HWND>(hwnd_), static_cast<HDC>(hdc_));
        }
        if (hwnd_ != nullptr)
        {
            // Win32 DestroyWindow 具有线程亲和性：非创建线程改投递 WM_CLOSE 避免静默失败泄漏 HWND
            if (std::this_thread::get_id() == ownerThreadId_)
            {
                DestroyWindow(static_cast<HWND>(hwnd_));
            }
            else
            {
                PostMessageW(static_cast<HWND>(hwnd_), WM_CLOSE, 0, 0);
            }
        }
    }

    hglrc_ = nullptr;
    hdc_ = nullptr;
    hwnd_ = nullptr;
    ownsContext_ = false;

    if (opengl32Module_ != nullptr)
    {
        FreeLibrary(static_cast<HMODULE>(opengl32Module_));
        opengl32Module_ = nullptr;
    }
#else
    hglrc_ = nullptr;
    hdc_ = nullptr;
    hwnd_ = nullptr;
    ownsContext_ = false;
    opengl32Module_ = nullptr;
#endif
}