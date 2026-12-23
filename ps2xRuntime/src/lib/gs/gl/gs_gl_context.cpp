// File: ps2xRuntime/src/lib/gs/gl/gs_gl_context.cpp
#include "runtime/gs/gl/gs_gl_context.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <GL/gl.h>
#include <wingdi.h>

namespace
{
constexpr int WGL_CONTEXT_MAJOR_VERSION_ARB = 0x2091;
constexpr int WGL_CONTEXT_MINOR_VERSION_ARB = 0x2092;
constexpr int WGL_CONTEXT_PROFILE_MASK_ARB = 0x9126;
constexpr int WGL_CONTEXT_CORE_PROFILE_BIT_ARB = 0x00000001;

constexpr uint32_t GL_VERSION_MAJOR = 0x821B;
constexpr uint32_t GL_VERSION_MINOR = 0x821C;

using PFN_wglCreateContextAttribsARB = HGLRC(WINAPI *)(HDC, HGLRC, const int *);

bool GetProcByName(const char *name, GlProc &out)
{
    out = reinterpret_cast<GlProc>(wglGetProcAddress(name));
    if (out != nullptr) return true;
    static HMODULE opengl32 = nullptr;
    if (opengl32 == nullptr) opengl32 = GetModuleHandleA("opengl32.dll");
    if (opengl32 == nullptr) opengl32 = LoadLibraryA("opengl32.dll");
    if (opengl32 != nullptr)
    {
        out = reinterpret_cast<GlProc>(GetProcAddress(opengl32, name));
        return out != nullptr;
    }
    return false;
}
} // namespace
#endif // _WIN32

GSGlContext::~GSGlContext()
{
    Shutdown();
}

bool GSGlContext::Initialize() noexcept
{
#ifdef _WIN32
    if (ready_) return true;

    HINSTANCE inst = GetModuleHandleA(nullptr);
    const char *cls = "ps2x_gl_hidden_wnd";
    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = inst;
    wc.lpszClassName = cls;
    if (!RegisterClassA(&wc))
    {
        // 已注册也继续；忽略 ERROR_CLASS_ALREADY_EXISTS。
    }

    HWND hwnd = CreateWindowExA(0, cls, "ps2x-gl-hidden", WS_POPUP, 0, 0, 16, 16,
                                nullptr, nullptr, inst, nullptr);
    if (hwnd == nullptr) return false;
    HDC hdc = GetDC(hwnd);
    if (hdc == nullptr) { DestroyWindow(hwnd); return false; }

    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.iLayerType = PFD_MAIN_PLANE;
    int pixFmt = ChoosePixelFormat(hdc, &pfd);
    if (pixFmt == 0 || !SetPixelFormat(hdc, pixFmt, &pfd))
    {
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }

    // 先用 legacy 上下文取 WGL 扩展入口，再逐级尝试 core 版本。
    HGLRC legacy = wglCreateContext(hdc);
    if (legacy == nullptr)
    {
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }
    wglMakeCurrent(hdc, legacy);

    PFN_wglCreateContextAttribsARB createAttribs =
        reinterpret_cast<PFN_wglCreateContextAttribsARB>(
            wglGetProcAddress("wglCreateContextAttribsARB"));

    HGLRC hglrc = nullptr;
    if (createAttribs != nullptr)
    {
        const int versions[][3] = {{4, 6, 0}, {4, 3, 0}, {3, 3, 0}};
        for (const auto &v : versions)
        {
            const int attribs[] = {
                WGL_CONTEXT_MAJOR_VERSION_ARB, v[0],
                WGL_CONTEXT_MINOR_VERSION_ARB, v[1],
                WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
                0};
            hglrc = createAttribs(hdc, legacy, attribs);
            if (hglrc != nullptr) break;
        }
    }
    if (hglrc == nullptr) hglrc = legacy;
    else wglDeleteContext(legacy);

    wglMakeCurrent(hdc, hglrc);

    hwnd_ = hwnd;
    hdc_ = hdc;
    hglrc_ = hglrc;

    if (!DetectVersion()) { Shutdown(); return false; }
    if (std::strcmp(renderer_, "GDI Generic") == 0) { Shutdown(); return false; }
    if (glMajor_ < 3 || (glMajor_ == 3 && glMinor_ < 3)) { Shutdown(); return false; }

    if (!LoadFunctions()) { Shutdown(); return false; }
    ready_ = true;
    return true;
#else
    return false;
#endif
}

bool GSGlContext::DetectVersion() noexcept
{
#ifdef _WIN32
    const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    const char *ren = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    if (ver == nullptr) return false;
    std::snprintf(version_, sizeof(version_), "%s", ver);
    std::snprintf(renderer_, sizeof(renderer_), "%s", ren != nullptr ? ren : "unknown");
    glMajor_ = 0;
    glMinor_ = 0;
    std::sscanf(ver, "%d.%d", &glMajor_, &glMinor_);
    return glMajor_ > 0;
#else
    return false;
#endif
}

bool GSGlContext::LoadFunctions() noexcept
{
#ifdef _WIN32
    auto bind = [](GlProc &slot, const char *name) {
        GlProc p = nullptr;
        GetProcByName(name, p);
        slot = p;
        return p != nullptr;
    };

    GSGlFunctions &f = fns_;
    bind((GlProc &)f.GetString, "glGetString");
    bind((GlProc &)f.GetIntegerv, "glGetIntegerv");
    bind((GlProc &)f.GetError, "glGetError");

    bind((GlProc &)f.CreateShader, "glCreateShader");
    bind((GlProc &)f.ShaderSource, "glShaderSource");
    bind((GlProc &)f.CompileShader, "glCompileShader");
    bind((GlProc &)f.GetShaderiv, "glGetShaderiv");
    bind((GlProc &)f.GetShaderInfoLog, "glGetShaderInfoLog");
    bind((GlProc &)f.DeleteShader, "glDeleteShader");
    bind((GlProc &)f.CreateProgram, "glCreateProgram");
    bind((GlProc &)f.AttachShader, "glAttachShader");
    bind((GlProc &)f.LinkProgram, "glLinkProgram");
    bind((GlProc &)f.GetProgramiv, "glGetProgramiv");
    bind((GlProc &)f.GetProgramInfoLog, "glGetProgramInfoLog");
    bind((GlProc &)f.DeleteProgram, "glDeleteProgram");
    bind((GlProc &)f.UseProgram, "glUseProgram");
    bind((GlProc &)f.GetUniformLocation, "glGetUniformLocation");
    bind((GlProc &)f.Uniform1i, "glUniform1i");
    bind((GlProc &)f.Uniform4f, "glUniform4f");

    bind((GlProc &)f.GenBuffers, "glGenBuffers");
    bind((GlProc &)f.BindBuffer, "glBindBuffer");
    bind((GlProc &)f.BufferData, "glBufferData");
    bind((GlProc &)f.BufferSubData, "glBufferSubData");
    bind((GlProc &)f.DeleteBuffers, "glDeleteBuffers");
    bind((GlProc &)f.GenVertexArrays, "glGenVertexArrays");
    bind((GlProc &)f.BindVertexArray, "glBindVertexArray");
    bind((GlProc &)f.DeleteVertexArrays, "glDeleteVertexArrays");
    bind((GlProc &)f.VertexAttribPointer, "glVertexAttribPointer");
    bind((GlProc &)f.EnableVertexAttribArray, "glEnableVertexAttribArray");
    bind((GlProc &)f.DisableVertexAttribArray, "glDisableVertexAttribArray");

    bind((GlProc &)f.GenTextures, "glGenTextures");
    bind((GlProc &)f.BindTexture, "glBindTexture");
    bind((GlProc &)f.ActiveTexture, "glActiveTexture");
    bind((GlProc &)f.TexImage2D, "glTexImage2D");
    bind((GlProc &)f.TexSubImage2D, "glTexSubImage2D");
    bind((GlProc &)f.DeleteTextures, "glDeleteTextures");
    bind((GlProc &)f.TexParameteri, "glTexParameteri");

    bind((GlProc &)f.GenFramebuffers, "glGenFramebuffers");
    bind((GlProc &)f.BindFramebuffer, "glBindFramebuffer");
    bind((GlProc &)f.FramebufferTexture2D, "glFramebufferTexture2D");
    bind((GlProc &)f.CheckFramebufferStatus, "glCheckFramebufferStatus");
    bind((GlProc &)f.DeleteFramebuffers, "glDeleteFramebuffers");

    bind((GlProc &)f.DrawArrays, "glDrawArrays");
    bind((GlProc &)f.Clear, "glClear");
    bind((GlProc &)f.ClearColor, "glClearColor");
    bind((GlProc &)f.Viewport, "glViewport");
    bind((GlProc &)f.Scissor, "glScissor");
    bind((GlProc &)f.Enable, "glEnable");
    bind((GlProc &)f.Disable, "glDisable");
    bind((GlProc &)f.BlendFunc, "glBlendFunc");
    bind((GlProc &)f.DepthFunc, "glDepthFunc");
    bind((GlProc &)f.ColorMask, "glColorMask");
    bind((GlProc &)f.ReadPixels, "glReadPixels");

    // Sync 入口可选：缺失不阻塞，GPU 路径仍可回退 CPU。
    bind((GlProc &)f.FenceSync, "glFenceSync");
    bind((GlProc &)f.WaitSync, "glWaitSync");
    bind((GlProc &)f.DeleteSync, "glDeleteSync");

    // 首期必需的核心入口缺一即判不可用，回退 CPU。
    return f.GetString != nullptr && f.CreateShader != nullptr && f.CompileShader != nullptr &&
           f.CreateProgram != nullptr && f.LinkProgram != nullptr && f.UseProgram != nullptr &&
           f.GenBuffers != nullptr && f.BindBuffer != nullptr && f.BufferData != nullptr &&
           f.GenVertexArrays != nullptr && f.BindVertexArray != nullptr && f.VertexAttribPointer != nullptr &&
           f.DrawArrays != nullptr && f.Viewport != nullptr;
#else
    return false;
#endif
}

bool GSGlContext::MakeCurrent() noexcept
{
#ifdef _WIN32
    if (hglrc_ == nullptr || hdc_ == nullptr) return false;
    prevHdc_ = wglGetCurrentDC();
    prevHglrc_ = wglGetCurrentContext();
    return wglMakeCurrent(static_cast<HDC>(hdc_), static_cast<HGLRC>(hglrc_)) != 0;
#else
    return false;
#endif
}

void GSGlContext::ReleaseCurrent() noexcept
{
#ifdef _WIN32
    if (hglrc_ == nullptr) return;
    wglMakeCurrent(static_cast<HDC>(hdc_), nullptr);
    if (prevHglrc_ != nullptr)
        wglMakeCurrent(static_cast<HDC>(prevHdc_), static_cast<HGLRC>(prevHglrc_));
    prevHdc_ = nullptr;
    prevHglrc_ = nullptr;
#endif
}

void GSGlContext::Shutdown() noexcept
{
#ifdef _WIN32
    ready_ = false;
    if (hglrc_ != nullptr)
    {
        if (wglGetCurrentContext() == hglrc_) wglMakeCurrent(static_cast<HDC>(hdc_), nullptr);
        wglDeleteContext(static_cast<HGLRC>(hglrc_));
        hglrc_ = nullptr;
    }
    if (hdc_ != nullptr && hwnd_ != nullptr)
    {
        ReleaseDC(static_cast<HWND>(hwnd_), static_cast<HDC>(hdc_));
        hdc_ = nullptr;
    }
    if (hwnd_ != nullptr)
    {
        DestroyWindow(static_cast<HWND>(hwnd_));
        hwnd_ = nullptr;
    }
    fns_ = GSGlFunctions{};
#endif
}
