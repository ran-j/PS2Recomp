// File: ps2xRuntime/src/lib/gs/gl/gs_gl_backend.cpp
#include "runtime/gs/gl/gs_gl_backend.h"
#include "runtime/gs/gl/gs_gl_context.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
constexpr uint32_t GL_VERTEX_SHADER = 0x8B31;
constexpr uint32_t GL_FRAGMENT_SHADER = 0x8B30;
constexpr uint32_t GL_ARRAY_BUFFER = 0x8892;
constexpr uint32_t GL_STATIC_DRAW = 0x88E4;
constexpr uint32_t GL_DYNAMIC_DRAW = 0x88E8;
constexpr uint32_t GL_TRIANGLES = 0x0004;
constexpr uint32_t GL_COMPILE_STATUS = 0x8B81;
constexpr uint32_t GL_LINK_STATUS = 0x8B82;

constexpr uint32_t GL_TEXTURE_2D = 0x0DE1;
constexpr uint32_t GL_RGBA8 = 0x8058;
constexpr uint32_t GL_RGBA = 0x1908;
constexpr uint32_t GL_UNSIGNED_BYTE = 0x1401;
constexpr uint32_t GL_COLOR_BUFFER_BIT = 0x4000;
constexpr uint32_t GL_FRAMEBUFFER = 0x8D40;
constexpr uint32_t GL_COLOR_ATTACHMENT0 = 0x8CE0;
constexpr uint32_t GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr uint32_t GL_SCISSOR_TEST = 0x0C11;

constexpr int32_t kFboSize = 2048;

const char *kGlVs = R"(#version 330 core
layout(location=0) in vec2 aPos;
layout(location=1) in vec4 aCol;
out vec4 vCol;
void main()
{
    gl_Position = vec4(aPos, 0.0, 1.0);
    vCol = aCol;
})";

const char *kGlFs = R"(#version 330 core
in vec4 vCol;
out vec4 oCol;
void main()
{
    oCol = vCol;
})";

bool BoolEnv(const char *name, bool def) noexcept
{
    const char *e = std::getenv(name);
    if (e == nullptr) return def;
    return e[0] == '1' || (e[0] == 't' && e[1] == 'r');
}

const char *StrEnv(const char *name) noexcept
{
    return std::getenv(name);
}

uint32_t CompileShader(const GSGlFunctions &f, uint32_t type, const char *src, char *log, size_t logSize) noexcept
{
    uint32_t sh = f.CreateShader(type);
    if (sh == 0u) return 0u;
    const char *srcs[1] = {src};
    int32_t lens[1] = {static_cast<int32_t>(std::strlen(src))};
    f.ShaderSource(sh, 1, srcs, lens);
    f.CompileShader(sh);
    int32_t ok = 0;
    f.GetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        if (log != nullptr) f.GetShaderInfoLog(sh, static_cast<int32_t>(logSize), nullptr, log);
        f.DeleteShader(sh);
        return 0u;
    }
    return sh;
}

// 与 GSCpuBackend::encodeFramePixelPSMCT16 同口径（5R5G5B1A）。
uint16_t EncodeCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept
{
    return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                 (((g >> 3) & 0x1Fu) << 5) |
                                 (((b >> 3) & 0x1Fu) << 10) |
                                 ((a >= 0x80u) ? 0x8000u : 0u));
}
} // namespace

GSGlBackend::GSGlBackend() noexcept
{
    cpu_ = std::make_unique<GSCpuBackend>();
    // P0-1 闭环落地后：PS2X_GS_BACKEND=gl 时 GPU 光栅默认开；PS2X_GL_GPU_RASTER=0 为 kill-switch。
    gpuRasterEnabled_ = BoolEnv("PS2X_GL_GPU_RASTER", true);
    // 闭环未真机验证前默认双画 CPU；PS2X_GL_DUAL_SUBMIT=0 关闭双画（自担未验证风险）。
    dualSubmit_ = BoolEnv("PS2X_GL_DUAL_SUBMIT", true);
    glDebug_ = BoolEnv("PS2X_GL_DEBUG", false);
}

GSGlBackend::~GSGlBackend()
{
    ShutdownGlRaster();
}

bool IsGlBackendRequestedFromEnv() noexcept
{
    const char *be = StrEnv("PS2X_GS_BACKEND");
    if (be != nullptr && std::strcmp(be, "gl") == 0) return true;
    return BoolEnv("PS2X_GS_GL", false);
}

std::unique_ptr<GSRasterBackend> CreateGSGlBackend(const GSRegisters *displayRegs)
{
    auto backend = std::make_unique<GSGlBackend>();
    if (displayRegs != nullptr) backend->SetDisplayRegisters(displayRegs);
    return backend;
}

void GSGlBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    hostVram_ = vram;
    vramSize_ = vramSize;
    // cpu_ 构造时已 call_once 初始化 GSMem 页表；这里先把 host VRAM 交给 CPU 后端。
    if (cpu_) cpu_->Initialize(vram, vramSize);

    gl_ = std::make_unique<GSGlContext>();
    if (!gl_->Initialize())
    {
        gl_.reset();
        glReady_ = false;
        if (glDebug_) std::fprintf(stderr, "[gl] context init failed, fallback CPU\n");
        return;
    }

    if (!InitGlRaster())
    {
        // 上下文可用但着色器/管线未就绪：仍标记未就绪，GPU 路径委托 CPU。
        glReady_ = false;
        if (glDebug_) std::fprintf(stderr, "[gl] raster init failed, fallback CPU\n");
        return;
    }
    glReady_ = true;
    if (glDebug_)
    {
        std::fprintf(stderr, "[gl] ready: renderer=%s version=%s\n", gl_->Renderer(), gl_->Version());
    }
}

bool GSGlBackend::EnsureFbo() noexcept
{
    if (fboReady_) return true;
    if (!gl_ || !gl_->Ready()) return false;
    const GSGlFunctions &f = gl_->Functions();
    if (f.GenFramebuffers == nullptr || f.GenTextures == nullptr || f.TexImage2D == nullptr ||
        f.FramebufferTexture2D == nullptr || f.CheckFramebufferStatus == nullptr)
        return false;

    f.GenTextures(1, &glFboTex_);
    f.BindTexture(GL_TEXTURE_2D, glFboTex_);
    f.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kFboSize, kFboSize, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    f.TexParameteri(GL_TEXTURE_2D, 0x2801 /*GL_TEXTURE_MIN_FILTER*/, 0x2600 /*GL_NEAREST*/);
    f.TexParameteri(GL_TEXTURE_2D, 0x2800 /*GL_TEXTURE_MAG_FILTER*/, 0x2600 /*GL_NEAREST*/);

    f.GenFramebuffers(1, &glFbo_);
    f.BindFramebuffer(GL_FRAMEBUFFER, glFbo_);
    f.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, glFboTex_, 0);
    const uint32_t status = f.CheckFramebufferStatus(GL_FRAMEBUFFER);
    f.BindFramebuffer(GL_FRAMEBUFFER, 0u);
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        if (glDebug_) std::fprintf(stderr, "[gl] FBO incomplete 0x%04X\n", static_cast<unsigned>(status));
        return false;
    }
    fboReady_ = true;
    return true;
}

bool GSGlBackend::InitGlRaster() noexcept
{
    if (!gl_ || !gl_->Ready()) return false;
    if (!gl_->MakeCurrent()) return false;

    const GSGlFunctions &f = gl_->Functions();
    char log[256]{};
    uint32_t vs = CompileShader(f, GL_VERTEX_SHADER, kGlVs, log, sizeof(log));
    uint32_t fs = CompileShader(f, GL_FRAGMENT_SHADER, kGlFs, log, sizeof(log));
    if (vs == 0u || fs == 0u)
    {
        if (glDebug_) std::fprintf(stderr, "[gl] shader compile: %s\n", log);
        if (vs) f.DeleteShader(vs);
        if (fs) f.DeleteShader(fs);
        gl_->ReleaseCurrent();
        return false;
    }

    uint32_t prog = f.CreateProgram();
    f.AttachShader(prog, vs);
    f.AttachShader(prog, fs);
    f.LinkProgram(prog);
    int32_t linked = 0;
    f.GetProgramiv(prog, GL_LINK_STATUS, &linked);
    f.DeleteShader(vs);
    f.DeleteShader(fs);
    if (!linked)
    {
        f.GetProgramInfoLog(prog, sizeof(log), nullptr, log);
        if (glDebug_) std::fprintf(stderr, "[gl] link: %s\n", log);
        f.DeleteProgram(prog);
        gl_->ReleaseCurrent();
        return false;
    }
    glProgram_ = prog;

    f.GenVertexArrays(1, &glVao_);
    f.BindVertexArray(glVao_);
    f.GenBuffers(1, &glVbo_);
    f.BindBuffer(GL_ARRAY_BUFFER, glVbo_);
    f.BufferData(GL_ARRAY_BUFFER, static_cast<int64_t>(sizeof(GlVertex) * 1024u), nullptr, GL_DYNAMIC_DRAW);
    f.VertexAttribPointer(0, 2, 0x1406 /*GL_FLOAT*/, 0, sizeof(GlVertex), reinterpret_cast<const void *>(0));
    f.VertexAttribPointer(1, 4, 0x1406 /*GL_FLOAT*/, 0, sizeof(GlVertex), reinterpret_cast<const void *>(8));
    f.EnableVertexAttribArray(0);
    f.EnableVertexAttribArray(1);
    f.BindVertexArray(0u);

    if (!EnsureFbo())
    {
        gl_->ReleaseCurrent();
        return false;
    }

    gl_->ReleaseCurrent();
    glRasterReady_ = true;
    return true;
}

void GSGlBackend::ShutdownGlRaster() noexcept
{
    if (gl_ && glReady_)
    {
        if (gl_->MakeCurrent())
        {
            const GSGlFunctions &f = gl_->Functions();
            if (glFboTex_ && f.DeleteTextures) f.DeleteTextures(1, &glFboTex_);
            if (glFbo_ && f.DeleteFramebuffers) f.DeleteFramebuffers(1, &glFbo_);
            if (glVbo_) f.DeleteBuffers(1, &glVbo_);
            if (glVao_) f.DeleteVertexArrays(1, &glVao_);
            if (glProgram_) f.DeleteProgram(glProgram_);
            gl_->ReleaseCurrent();
        }
    }
    glFboTex_ = 0u;
    glFbo_ = 0u;
    glVbo_ = 0u;
    glVao_ = 0u;
    glProgram_ = 0u;
    fboReady_ = false;
    glRasterReady_ = false;
    glReady_ = false;
    pendingGlVerts_.clear();
    pendingRect_ = GlDirtyRect{};
    gl_.reset();
}

void GSGlBackend::Reset()
{
    if (cpu_) cpu_->Reset();
    pendingGlVerts_.clear();
    pendingRect_ = GlDirtyRect{};
}

bool GSGlBackend::AcceptableForGl(const GSPrimitiveBatch &batch) const noexcept
{
    const auto &st = batch.state;
    const auto &gs = st.context;
    // P1-8：仅放行 3 顶点三角族；POINT/LINE/STRIP/FAN/SPRITE 一律回退 CPU。
    if (batch.vertexCount != 3u || st.prim.type != GS_PRIM_TRIANGLE) return false;
    if (st.prim.tme || st.prim.abe || st.prim.fge || st.prim.aa1 || st.pabe ||
        st.prim.fst || st.dthe != 0u || st.colclamp == 0u)
        return false;
    switch (gs.frame.psm)
    {
    case GS_PSM_CT32: case GS_PSM_CT24: case GS_PSM_CT16: case GS_PSM_CT16S:
        break;
    default:
        return false;
    }
    if (gs.scissor.x0 > gs.scissor.x1 || gs.scissor.y0 > gs.scissor.y1) return false;
    // 深度：无 Z 写入，或 ZTST=Always；其余保守回退 CPU。
    if (gs.zbuf.zmask)
    {
        const uint64_t test = gs.test;
        const uint8_t ztst = static_cast<uint8_t>((test >> 4) & 3u);
        if (ztst != 1u) return false;
    }
    return true;
}

void GSGlBackend::AppendTriangle(const GSPrimitiveBatch &batch) noexcept
{
    auto ndc = [](float px) -> float { return (px / static_cast<float>(kFboSize)) * 2.0f - 1.0f; };
    const auto &v = batch.vertices;
    for (int k = 0; k < 3; ++k)
    {
        const auto &sv = v[k];
        pendingGlVerts_.push_back(GlVertex{ndc(sv.x), ndc(sv.y),
                        sv.r / 255.0f, sv.g / 255.0f, sv.b / 255.0f, sv.a / 255.0f});
    }
    const auto &gs = batch.state.context;
    pendingTarget_.fbp = gs.frame.fbp;
    pendingTarget_.fbw = gs.frame.fbw;
    pendingTarget_.psm = gs.frame.psm;
    pendingTarget_.scX0 = gs.scissor.x0;
    pendingTarget_.scY0 = gs.scissor.y0;
    pendingTarget_.scX1 = gs.scissor.x1;
    pendingTarget_.scY1 = gs.scissor.y1;
    pendingTarget_.fbmsk = gs.frame.fbmsk;

    // 脏区并集：取三顶点像素坐标 ∩ scissor（与 DX11 computePrimBbox 同口径）。
    for (int k = 0; k < 3; ++k)
    {
        int32_t px = static_cast<int32_t>(std::floor(v[k].x));
        int32_t py = static_cast<int32_t>(std::floor(v[k].y));
        px = std::max<int32_t>(px, gs.scissor.x0);
        px = std::min<int32_t>(px, gs.scissor.x1);
        py = std::max<int32_t>(py, gs.scissor.y0);
        py = std::min<int32_t>(py, gs.scissor.y1);
        pendingRect_.Union(px, py);
    }
}

void GSGlBackend::WriteBackRegion(const GlTargetState &target, const GlDirtyRect &rect,
                                  const uint8_t *readback, int32_t readbackW) noexcept
{
    if (hostVram_ == nullptr || !rect.valid || readback == nullptr || readbackW <= 0) return;

    using WriteVramFunc = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using ReadVramFunc = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
    WriteVramFunc write = nullptr;
    ReadVramFunc read = nullptr;
    switch (target.psm)
    {
    case GS_PSM_CT32: write = GSMem::WriteCT32; read = GSMem::ReadCT32; break;
    case GS_PSM_CT24: write = GSMem::WriteCT24; read = GSMem::ReadCT24; break;
    case GS_PSM_CT16: write = GSMem::WriteCT16; read = GSMem::ReadCT16; break;
    case GS_PSM_CT16S: write = GSMem::WriteCT16S; read = GSMem::ReadCT16S; break;
    default: return;
    }

    const bool sixteen = (target.psm == GS_PSM_CT16 || target.psm == GS_PSM_CT16S);
    const uint32_t mask = sixteen ? (static_cast<uint32_t>(target.fbmsk) & 0xFFFFu) : target.fbmsk;
    const int32_t w = rect.maxX - rect.minX + 1;
    const int32_t h = rect.maxY - rect.minY + 1;

    for (int32_t iy = 0; iy < h; ++iy)
    {
        // FBO 原点在左下：readback 行序自上而下 = PS2 y 自高向低。
        const int32_t py = rect.maxY - iy;
        for (int32_t ix = 0; ix < w; ++ix)
        {
            const int32_t px = rect.minX + ix;
            const uint32_t idx = static_cast<uint32_t>(iy * readbackW + ix) * 4u;
            const uint8_t r = readback[idx + 0];
            const uint8_t g = readback[idx + 1];
            const uint8_t b = readback[idx + 2];
            const uint8_t a = readback[idx + 3];

            uint32_t value;
            if (sixteen)
            {
                value = static_cast<uint32_t>(EncodeCT16(r, g, b, a));
            }
            else if (target.psm == GS_PSM_CT24)
            {
                value = static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8u) |
                        (static_cast<uint32_t>(b) << 16u);
            }
            else
            {
                value = static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8u) |
                        (static_cast<uint32_t>(b) << 16u) | (static_cast<uint32_t>(a) << 24u);
            }
            if (mask != 0u)
            {
                const uint32_t old = read(hostVram_, target.fbp, target.fbw, px, py);
                value = (value & ~mask) | (old & mask);
            }
            write(hostVram_, target.fbp, target.fbw, px, py, sixteen ? (value & 0xFFFFu) : value);
        }
    }
}

void GSGlBackend::FlushPendingGl() noexcept
{
    if (!glRasterReady_ || pendingGlVerts_.empty()) return;
    // P1-7：MakeCurrent→GL 调用→ReleaseCurrent 整段互斥，避免异步 GS 线程与主线程串上下文。
    std::lock_guard<std::mutex> lock(glMutex_);
    if (!gl_->MakeCurrent()) return;

    const GSGlFunctions &f = gl_->Functions();
    if (!EnsureFbo())
    {
        gl_->ReleaseCurrent();
        return;
    }

    f.UseProgram(glProgram_);
    f.BindVertexArray(glVao_);
    f.BindBuffer(GL_ARRAY_BUFFER, glVbo_);
    const int64_t bytes = static_cast<int64_t>(pendingGlVerts_.size() * sizeof(GlVertex));
    f.BufferData(GL_ARRAY_BUFFER, bytes, pendingGlVerts_.data(), GL_DYNAMIC_DRAW);

    // P0-1：渲染到离屏 FBO（不是隐藏窗口默认帧缓冲）。
    f.BindFramebuffer(GL_FRAMEBUFFER, glFbo_);
    f.Viewport(0, 0, kFboSize, kFboSize);
    // P2-2：应用 scissor（PS2 x0..x1 / y0..y1 闭区间）。
    f.Enable(GL_SCISSOR_TEST);
    f.Scissor(pendingTarget_.scX0, pendingTarget_.scY0,
               static_cast<int32_t>(pendingTarget_.scX1 - pendingTarget_.scX0 + 1u),
               static_cast<int32_t>(pendingTarget_.scY1 - pendingTarget_.scY0 + 1u));
    f.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    f.Clear(GL_COLOR_BUFFER_BIT);

    f.DrawArrays(GL_TRIANGLES, 0, static_cast<int32_t>(pendingGlVerts_.size()));

    // 脏区（bbox 并集 ∩ scissor）阻塞读回。PBO/Fence 异步收割未做（见报告 P1-5 同类项）。
    const int32_t w = pendingRect_.maxX - pendingRect_.minX + 1;
    const int32_t h = pendingRect_.maxY - pendingRect_.minY + 1;
    if (w > 0 && h > 0 && f.ReadPixels != nullptr)
    {
        std::vector<uint8_t> readback(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        // GL 原点左下：读取矩形底行 = PS2 y=maxY。
        f.ReadPixels(pendingRect_.minX, kFboSize - 1 - pendingRect_.maxY, w, h,
                     GL_RGBA, GL_UNSIGNED_BYTE, readback.data());
        WriteBackRegion(pendingTarget_, pendingRect_, readback.data(), w);
    }

    f.BindFramebuffer(GL_FRAMEBUFFER, 0u);
    f.BindVertexArray(0u);
    gl_->ReleaseCurrent();

    pendingGlVerts_.clear();
    pendingRect_ = GlDirtyRect{};
}

void GSGlBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (!glReady_ || !gpuRasterEnabled_ || !AcceptableForGl(batch))
    {
        if (cpu_) cpu_->Submit(batch);
        return;
    }
    // 保险：闭环未真机验证前，同一图元同时双画 CPU（PS2X_GL_DUAL_SUBMIT=0 关闭）。
    if (dualSubmit_ && cpu_) cpu_->Submit(batch);

    // 目标（帧缓冲/scissor）变化时先冲刷挂起的旧目标图元。
    const auto &gs = batch.state.context;
    GlTargetState next{};
    next.fbp = gs.frame.fbp;
    next.fbw = gs.frame.fbw;
    next.psm = gs.frame.psm;
    next.scX0 = gs.scissor.x0;
    next.scY0 = gs.scissor.y0;
    next.scX1 = gs.scissor.x1;
    next.scY1 = gs.scissor.y1;
    next.fbmsk = gs.frame.fbmsk;
    if (pendingRect_.valid && !(pendingTarget_ == next)) FlushPendingGl();

    AppendTriangle(batch);
}

void GSGlBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (cpu_) cpu_->LoadClut(tex0, texclut);
}

void GSGlBackend::BeginTransfer(const GSTransferCommand &command)
{
    FlushPendingGl();
    if (cpu_) cpu_->BeginTransfer(command);
}

void GSGlBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    FlushPendingGl();
    if (cpu_) cpu_->UploadImage(data, sizeBytes);
}

void GSGlBackend::Flush()
{
    FlushPendingGl();
    if (cpu_) cpu_->Flush();
}

void GSGlBackend::TextureFlush()
{
    FlushPendingGl();
    if (cpu_) cpu_->TextureFlush();
}

void GSGlBackend::Sync(GSSyncReason reason)
{
    FlushPendingGl();
    if (cpu_) cpu_->Sync(reason);
}

PresentationFrame GSGlBackend::Present(const GSPresentationRequest &request)
{
    FlushPendingGl();
    return cpu_ ? cpu_->Present(request) : PresentationFrame{};
}

bool GSGlBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    FlushPendingGl();
    return cpu_ ? cpu_->ClearFramebuffer(context, rgba) : false;
}

uint32_t GSGlBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    return cpu_ ? cpu_->ConsumeLocalToHostBytes(dst, maxBytes) : 0u;
}

uint32_t GSGlBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    return cpu_ ? cpu_->ReadVram(psm, base, bw, x, y) : 0u;
}

void GSGlBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (cpu_) cpu_->WriteVram(psm, base, bw, x, y, value);
}

void GSGlBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    if (cpu_) cpu_->SnapshotVram(out);
}

GSTransferSnapshot GSGlBackend::GetTransferSnapshot() const
{
    return cpu_ ? cpu_->GetTransferSnapshot() : GSTransferSnapshot{};
}

const char *GSGlBackend::GlRenderer() const noexcept
{
    return gl_ ? gl_->Renderer() : "none";
}

const char *GSGlBackend::GlVersion() const noexcept
{
    return gl_ ? gl_->Version() : "none";
}

void GSGlBackend::SetDisplayRegisters(const GSRegisters *regs) noexcept
{
    if (cpu_) cpu_->SetDisplayRegisters(regs);
}
