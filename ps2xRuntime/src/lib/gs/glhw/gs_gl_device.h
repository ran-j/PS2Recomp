#pragma once

#include "runtime/gs/glhw/gs_gl_config.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>

#ifdef _WIN32
#define GS_GL_APIENTRY __stdcall
#else
#define GS_GL_APIENTRY
#endif

// -----------------------------------------------------------------------------
// 独立于 glad/GLEW 与 <GL/gl.h> 的最小 GL 类型与常量定义（避免污染平台宏）
// -----------------------------------------------------------------------------
using GSGlEnum = uint32_t;
using GSGlBoolean = uint8_t;
using GSGlBitfield = uint32_t;
using GSGlInt = int32_t;
using GSGlUint = uint32_t;
using GSGlSizei = int32_t;
using GSGlUbyte = uint8_t;
using GSGlFloat = float;
using GSGlChar = char;
using GSGlIntptr = std::intptr_t;
using GSGlSizeiptr = std::ptrdiff_t;
using GSGlUint64 = uint64_t;
struct GSGlSyncOpaque;
using GSGlSync = GSGlSyncOpaque *;

namespace gs_gl_const
{
inline constexpr GSGlEnum kNoError = 0x0000u;
inline constexpr GSGlEnum kOutOfMemory = 0x0505u;
inline constexpr GSGlEnum kContextLost = 0x0507u;

inline constexpr GSGlEnum kVendor = 0x1F00u;
inline constexpr GSGlEnum kRenderer = 0x1F01u;
inline constexpr GSGlEnum kVersion = 0x1F02u;
inline constexpr GSGlEnum kShadingLanguageVersion = 0x8B8Cu;
inline constexpr GSGlEnum kMajorVersion = 0x821Bu;
inline constexpr GSGlEnum kMinorVersion = 0x821Cu;
inline constexpr GSGlEnum kNumExtensions = 0x821Du;
inline constexpr GSGlEnum kExtensions = 0x1F03u;
inline constexpr GSGlEnum kMaxTextureSize = 0x0D33u;
inline constexpr GSGlEnum kMaxTextureBufferSize = 0x8C2Bu;

inline constexpr GSGlEnum kColorBufferBit = 0x00004000u;
inline constexpr GSGlEnum kDepthBufferBit = 0x00000100u;
inline constexpr GSGlEnum kTriangles = 0x0004u;
inline constexpr GSGlEnum kScissorTest = 0x0C11u;
inline constexpr GSGlEnum kBlend = 0x0BE2u;
inline constexpr GSGlEnum kDepthTest = 0x0B71u;
inline constexpr GSGlEnum kFramebufferSrgb = 0x8DB9u;

inline constexpr GSGlEnum kUnsignedByte = 0x1401u;
inline constexpr GSGlEnum kFloat = 0x1406u;
inline constexpr GSGlEnum kRgba = 0x1908u;
inline constexpr GSGlEnum kBgra = 0x80E1u;
inline constexpr GSGlEnum kRgba8 = 0x8058u;
inline constexpr GSGlEnum kR32Ui = 0x8236u;

inline constexpr GSGlEnum kTexture2D = 0x0DE1u;
inline constexpr GSGlEnum kTextureBuffer = 0x8C2Au;
inline constexpr GSGlEnum kTexture0 = 0x84C0u;
inline constexpr GSGlEnum kArrayBuffer = 0x8892u;
inline constexpr GSGlEnum kPixelPackBuffer = 0x88EBu;

inline constexpr GSGlEnum kStreamDraw = 0x88E0u;
inline constexpr GSGlEnum kDynamicDraw = 0x88E8u;
inline constexpr GSGlEnum kStreamRead = 0x88E1u;

inline constexpr GSGlBitfield kMapReadBit = 0x0001u;
inline constexpr GSGlBitfield kMapWriteBit = 0x0002u;
inline constexpr GSGlBitfield kMapInvalidateRangeBit = 0x0004u;
inline constexpr GSGlBitfield kMapUnsynchronizedBit = 0x0020u;
inline constexpr GSGlBitfield kMapPersistentBit = 0x0040u;
inline constexpr GSGlBitfield kMapCoherentBit = 0x0080u;

inline constexpr GSGlEnum kSyncGpuCommandsComplete = 0x9117u;
inline constexpr GSGlBitfield kSyncFlushCommandsBit = 0x00000001u;
inline constexpr GSGlEnum kAlreadySignaled = 0x911Au;
inline constexpr GSGlEnum kConditionSatisfied = 0x911Cu;
inline constexpr GSGlEnum kTimeoutExpired = 0x911Bu;
inline constexpr GSGlEnum kWaitFailed = 0x911Du;

inline constexpr GSGlEnum kFramebuffer = 0x8D40u;
inline constexpr GSGlEnum kReadFramebuffer = 0x8CA8u;
inline constexpr GSGlEnum kDrawFramebuffer = 0x8CA9u;
inline constexpr GSGlEnum kColorAttachment0 = 0x8CE0u;
inline constexpr GSGlEnum kFramebufferComplete = 0x8CD5u;

inline constexpr GSGlEnum kVertexShader = 0x8B31u;
inline constexpr GSGlEnum kFragmentShader = 0x8B30u;
inline constexpr GSGlEnum kCompileStatus = 0x8B81u;
inline constexpr GSGlEnum kLinkStatus = 0x8B82u;
inline constexpr GSGlEnum kInfoLogLength = 0x8B84u;

inline constexpr GSGlBitfield kShaderImageAccessBarrierBit = 0x00000020u;
inline constexpr GSGlBitfield kTextureFetchBarrierBit = 0x00000008u;
} // namespace gs_gl_const

// -----------------------------------------------------------------------------
// GL 能力分级结构（供着色器路径与环形缓冲路径选择；探测失败一律保守降级）
// -----------------------------------------------------------------------------
struct GSGlCaps
{
    uint32_t majorVersion = 0u;
    uint32_t minorVersion = 0u;
    uint32_t maxTextureSize = 0u;
    uint32_t maxTextureBufferSize = 0u;

    bool isHardwareRenderer = false;
    bool adoptedExistingContext = false;

    bool hasWglCreateContext = false;
    bool hasWglCreateContextProfile = false;
    bool hasFramebufferSrgb = false;
    bool hasSync = false;

    // 可选高版本能力（同时要求扩展/版本满足且函数指针非空）
    bool hasImageLoadStore = false;         // GL 4.2+ 或 GL_ARB_shader_image_load_store
    bool hasPersistentCoherentMap = false;  // GL 4.4+ 或 GL_ARB_buffer_storage
    bool hasTextureBarrier = false;         // GL 4.5+ / GL_ARB_texture_barrier / GL_NV_texture_barrier
    bool hasGraphicsResetStatus = false;    // GL 4.5+ / GL_ARB_robustness / GL_KHR_robustness

    std::string vendor;
    std::string renderer;
    std::string versionString;
    std::string glslVersionString;

    uint32_t PackedVersion() const noexcept
    {
        return majorVersion * 100u + minorVersion * 10u;
    }

    bool SupportsGlsl430() const noexcept
    {
        return (majorVersion > 4u) || (majorVersion == 4u && minorVersion >= 3u);
    }

    bool SupportsGl33Baseline() const noexcept
    {
        return isHardwareRenderer && hasSync &&
               ((majorVersion > 3u) || (majorVersion == 3u && minorVersion >= 3u));
    }
};

// -----------------------------------------------------------------------------
// 手写 GL 函数指针表（仅链接 opengl32，经 GetProcAddress / wglGetProcAddress 解析）
// -----------------------------------------------------------------------------
struct GSGlProcs
{
    // GL 1.1 Core
    GSGlEnum(GS_GL_APIENTRY *GetError)() = nullptr;
    const GSGlUbyte *(GS_GL_APIENTRY *GetString)(GSGlEnum name) = nullptr;
    void(GS_GL_APIENTRY *GetIntegerv)(GSGlEnum pname, GSGlInt *data) = nullptr;
    void(GS_GL_APIENTRY *Enable)(GSGlEnum cap) = nullptr;
    void(GS_GL_APIENTRY *Disable)(GSGlEnum cap) = nullptr;
    void(GS_GL_APIENTRY *Viewport)(GSGlInt x, GSGlInt y, GSGlSizei width, GSGlSizei height) = nullptr;
    void(GS_GL_APIENTRY *Scissor)(GSGlInt x, GSGlInt y, GSGlSizei width, GSGlSizei height) = nullptr;
    void(GS_GL_APIENTRY *ClearColor)(GSGlFloat r, GSGlFloat g, GSGlFloat b, GSGlFloat a) = nullptr;
    void(GS_GL_APIENTRY *Clear)(GSGlBitfield mask) = nullptr;
    void(GS_GL_APIENTRY *ColorMask)(GSGlBoolean r, GSGlBoolean g, GSGlBoolean b, GSGlBoolean a) = nullptr;
    void(GS_GL_APIENTRY *DepthMask)(GSGlBoolean flag) = nullptr;
    void(GS_GL_APIENTRY *DepthFunc)(GSGlEnum func) = nullptr;
    void(GS_GL_APIENTRY *BlendFunc)(GSGlEnum sfactor, GSGlEnum dfactor) = nullptr;
    void(GS_GL_APIENTRY *DrawArrays)(GSGlEnum mode, GSGlInt first, GSGlSizei count) = nullptr;
    void(GS_GL_APIENTRY *ReadPixels)(GSGlInt x, GSGlInt y, GSGlSizei width, GSGlSizei height,
                                     GSGlEnum format, GSGlEnum type, void *pixels) = nullptr;
    void(GS_GL_APIENTRY *Finish)() = nullptr;
    void(GS_GL_APIENTRY *Flush)() = nullptr;
    void(GS_GL_APIENTRY *GenTextures)(GSGlSizei n, GSGlUint *textures) = nullptr;
    void(GS_GL_APIENTRY *DeleteTextures)(GSGlSizei n, const GSGlUint *textures) = nullptr;
    void(GS_GL_APIENTRY *BindTexture)(GSGlEnum target, GSGlUint texture) = nullptr;
    void(GS_GL_APIENTRY *TexParameteri)(GSGlEnum target, GSGlEnum pname, GSGlInt param) = nullptr;
    void(GS_GL_APIENTRY *TexImage2D)(GSGlEnum target, GSGlInt level, GSGlInt internalformat,
                                     GSGlSizei width, GSGlSizei height, GSGlInt border,
                                     GSGlEnum format, GSGlEnum type, const void *pixels) = nullptr;
    void(GS_GL_APIENTRY *TexSubImage2D)(GSGlEnum target, GSGlInt level, GSGlInt xoffset, GSGlInt yoffset,
                                        GSGlSizei width, GSGlSizei height, GSGlEnum format,
                                        GSGlEnum type, const void *pixels) = nullptr;
    void(GS_GL_APIENTRY *PixelStorei)(GSGlEnum pname, GSGlInt param) = nullptr;
    void(GS_GL_APIENTRY *ReadBuffer)(GSGlEnum src) = nullptr;
    void(GS_GL_APIENTRY *DrawBuffer)(GSGlEnum buf) = nullptr;

    // GL 1.3 - 3.3 Core
    const GSGlUbyte *(GS_GL_APIENTRY *GetStringi)(GSGlEnum name, GSGlUint index) = nullptr;
    void(GS_GL_APIENTRY *ActiveTexture)(GSGlEnum texture) = nullptr;
    void(GS_GL_APIENTRY *BlendFuncSeparate)(GSGlEnum srcRGB, GSGlEnum dstRGB,
                                            GSGlEnum srcAlpha, GSGlEnum dstAlpha) = nullptr;
    void(GS_GL_APIENTRY *BlendEquationSeparate)(GSGlEnum modeRGB, GSGlEnum modeAlpha) = nullptr;
    void(GS_GL_APIENTRY *BlendColor)(GSGlFloat r, GSGlFloat g, GSGlFloat b, GSGlFloat a) = nullptr;

    void(GS_GL_APIENTRY *GenBuffers)(GSGlSizei n, GSGlUint *buffers) = nullptr;
    void(GS_GL_APIENTRY *DeleteBuffers)(GSGlSizei n, const GSGlUint *buffers) = nullptr;
    void(GS_GL_APIENTRY *BindBuffer)(GSGlEnum target, GSGlUint buffer) = nullptr;
    void(GS_GL_APIENTRY *BufferData)(GSGlEnum target, GSGlSizeiptr size, const void *data, GSGlEnum usage) = nullptr;
    void(GS_GL_APIENTRY *BufferSubData)(GSGlEnum target, GSGlIntptr offset, GSGlSizeiptr size, const void *data) = nullptr;
    void *(GS_GL_APIENTRY *MapBufferRange)(GSGlEnum target, GSGlIntptr offset, GSGlSizeiptr length,
                                           GSGlBitfield access) = nullptr;
    GSGlBoolean(GS_GL_APIENTRY *UnmapBuffer)(GSGlEnum target) = nullptr;
    void(GS_GL_APIENTRY *TexBuffer)(GSGlEnum target, GSGlEnum internalformat, GSGlUint buffer) = nullptr;

    void(GS_GL_APIENTRY *GenVertexArrays)(GSGlSizei n, GSGlUint *arrays) = nullptr;
    void(GS_GL_APIENTRY *DeleteVertexArrays)(GSGlSizei n, const GSGlUint *arrays) = nullptr;
    void(GS_GL_APIENTRY *BindVertexArray)(GSGlUint array) = nullptr;
    void(GS_GL_APIENTRY *EnableVertexAttribArray)(GSGlUint index) = nullptr;
    void(GS_GL_APIENTRY *VertexAttribPointer)(GSGlUint index, GSGlInt size, GSGlEnum type,
                                              GSGlBoolean normalized, GSGlSizei stride,
                                              const void *pointer) = nullptr;
    void(GS_GL_APIENTRY *VertexAttribIPointer)(GSGlUint index, GSGlInt size, GSGlEnum type,
                                               GSGlSizei stride, const void *pointer) = nullptr;

    GSGlUint(GS_GL_APIENTRY *CreateShader)(GSGlEnum type) = nullptr;
    void(GS_GL_APIENTRY *DeleteShader)(GSGlUint shader) = nullptr;
    void(GS_GL_APIENTRY *ShaderSource)(GSGlUint shader, GSGlSizei count, const GSGlChar *const *string,
                                       const GSGlInt *length) = nullptr;
    void(GS_GL_APIENTRY *CompileShader)(GSGlUint shader) = nullptr;
    void(GS_GL_APIENTRY *GetShaderiv)(GSGlUint shader, GSGlEnum pname, GSGlInt *params) = nullptr;
    void(GS_GL_APIENTRY *GetShaderInfoLog)(GSGlUint shader, GSGlSizei bufSize, GSGlSizei *length,
                                           GSGlChar *infoLog) = nullptr;

    GSGlUint(GS_GL_APIENTRY *CreateProgram)() = nullptr;
    void(GS_GL_APIENTRY *DeleteProgram)(GSGlUint program) = nullptr;
    void(GS_GL_APIENTRY *AttachShader)(GSGlUint program, GSGlUint shader) = nullptr;
    void(GS_GL_APIENTRY *LinkProgram)(GSGlUint program) = nullptr;
    void(GS_GL_APIENTRY *GetProgramiv)(GSGlUint program, GSGlEnum pname, GSGlInt *params) = nullptr;
    void(GS_GL_APIENTRY *GetProgramInfoLog)(GSGlUint program, GSGlSizei bufSize, GSGlSizei *length,
                                            GSGlChar *infoLog) = nullptr;
    void(GS_GL_APIENTRY *UseProgram)(GSGlUint program) = nullptr;
    GSGlInt(GS_GL_APIENTRY *GetUniformLocation)(GSGlUint program, const GSGlChar *name) = nullptr;
    void(GS_GL_APIENTRY *Uniform1i)(GSGlInt location, GSGlInt v0) = nullptr;
    void(GS_GL_APIENTRY *Uniform1ui)(GSGlInt location, GSGlUint v0) = nullptr;
    void(GS_GL_APIENTRY *Uniform1f)(GSGlInt location, GSGlFloat v0) = nullptr;
    void(GS_GL_APIENTRY *Uniform2f)(GSGlInt location, GSGlFloat v0, GSGlFloat v1) = nullptr;
    void(GS_GL_APIENTRY *Uniform4f)(GSGlInt location, GSGlFloat v0, GSGlFloat v1, GSGlFloat v2, GSGlFloat v3) = nullptr;
    void(GS_GL_APIENTRY *Uniform4ui)(GSGlInt location, GSGlUint v0, GSGlUint v1, GSGlUint v2, GSGlUint v3) = nullptr;
    void(GS_GL_APIENTRY *Uniform4iv)(GSGlInt location, GSGlSizei count, const GSGlInt *value) = nullptr;

    void(GS_GL_APIENTRY *GenFramebuffers)(GSGlSizei n, GSGlUint *framebuffers) = nullptr;
    void(GS_GL_APIENTRY *DeleteFramebuffers)(GSGlSizei n, const GSGlUint *framebuffers) = nullptr;
    void(GS_GL_APIENTRY *BindFramebuffer)(GSGlEnum target, GSGlUint framebuffer) = nullptr;
    void(GS_GL_APIENTRY *FramebufferTexture2D)(GSGlEnum target, GSGlEnum attachment,
                                               GSGlEnum textarget, GSGlUint texture, GSGlInt level) = nullptr;
    GSGlEnum(GS_GL_APIENTRY *CheckFramebufferStatus)(GSGlEnum target) = nullptr;
    void(GS_GL_APIENTRY *BlitFramebuffer)(GSGlInt srcX0, GSGlInt srcY0, GSGlInt srcX1, GSGlInt srcY1,
                                          GSGlInt dstX0, GSGlInt dstY0, GSGlInt dstX1, GSGlInt dstY1,
                                          GSGlBitfield mask, GSGlEnum filter) = nullptr;

    GSGlSync(GS_GL_APIENTRY *FenceSync)(GSGlEnum condition, GSGlBitfield flags) = nullptr;
    GSGlEnum(GS_GL_APIENTRY *ClientWaitSync)(GSGlSync sync, GSGlBitfield flags, GSGlUint64 timeout) = nullptr;
    void(GS_GL_APIENTRY *DeleteSync)(GSGlSync sync) = nullptr;

    // 可选 GL 4.2 - 4.5 / 扩展入口（加载失败时保持 nullptr，对应能力位降级为 false）
    void(GS_GL_APIENTRY *BindImageTexture)(GSGlUint unit, GSGlUint texture, GSGlInt level,
                                           GSGlBoolean layered, GSGlInt layer,
                                           GSGlEnum access, GSGlEnum format) = nullptr;
    void(GS_GL_APIENTRY *MemoryBarrier)(GSGlBitfield barriers) = nullptr;
    void(GS_GL_APIENTRY *BufferStorage)(GSGlEnum target, GSGlSizeiptr size, const void *data,
                                        GSGlBitfield flags) = nullptr;
    void(GS_GL_APIENTRY *TextureBarrier)() = nullptr;
    GSGlEnum(GS_GL_APIENTRY *GetGraphicsResetStatus)() = nullptr;
};

class GSGlDevice;

// -----------------------------------------------------------------------------
// RAII 上下文绑定守卫：析构仅调用静态 RestoreCurrentStatic(prevDc_, prevRc_)，
// 不持有/解引用 GSGlDevice*，彻底消除作用域内触发 OnDeviceLostLocked()->ctx_.reset() 后的堆 UAF。
// -----------------------------------------------------------------------------
class GSGlScopedMakeCurrent
{
public:
    explicit GSGlScopedMakeCurrent(GSGlDevice &device) noexcept;
    ~GSGlScopedMakeCurrent() noexcept;

    GSGlScopedMakeCurrent(const GSGlScopedMakeCurrent &) = delete;
    GSGlScopedMakeCurrent &operator=(const GSGlScopedMakeCurrent &) = delete;

    bool IsBound() const noexcept { return bound_; }
    void Release() noexcept;

private:
    void *prevDc_ = nullptr;
    void *prevRc_ = nullptr;
    bool changed_ = false;
    bool bound_ = false;
};

// -----------------------------------------------------------------------------
// GL 设备与 WGL 上下文封装（对应架构中的 GSGlContext / GSGlDevice）
// 能力分级：GL 4.6 → 4.5 → 4.4 → 4.3 → 4.2 → 3.3 Core 逐级尝试；
// 拿不到硬件渲染器（如 Microsoft GDI Generic 1.1）立即判失败，由调用方粘性回退 GSCpuBackend。
// -----------------------------------------------------------------------------
class GSGlDevice
{
public:
    GSGlDevice() = default;
    ~GSGlDevice();

    GSGlDevice(const GSGlDevice &) = delete;
    GSGlDevice &operator=(const GSGlDevice &) = delete;
    GSGlDevice(GSGlDevice &&) = delete;
    GSGlDevice &operator=(GSGlDevice &&) = delete;

    // 初始化顺序：读取一次性诊断 env -> 故障注入检查 -> 复用(opt-in)或创建离屏 WGL Core 上下文
    // -> 解析 GL 函数指针 -> 硬件渲染器校验与能力位分级。任一步失败自动清理所有半初始化句柄。
    bool Initialize(const GSGlConfig &config);

    // 销毁前提：调用方必须先切换至 CPU 后端并排空队列，且不得在持锁状态下 join 外部线程。
    void Shutdown() noexcept;

    bool IsReady() const noexcept { return glReady_ && !deviceLost_.load(std::memory_order_acquire); }
    bool IsDeviceLost() const noexcept { return deviceLost_.load(std::memory_order_acquire); }
    bool IsDebugEnabled() const noexcept { return debugEnabled_; }
    bool ShouldFailShadersTest() const noexcept { return failShadersTest_; }

    // 粘性标记设备丢失，后续所有提交由上层退回 GSCpuBackend
    void MarkDeviceLost(const char *reason) noexcept;
    bool CheckAndHandleContextLoss() noexcept;

    const GSGlCaps &Caps() const noexcept { return caps_; }
    const GSGlProcs &Procs() const noexcept { return procs_; }
    std::thread::id OwnerThreadId() const noexcept { return ownerThreadId_; }

    // 解析单个 GL 函数指针（wglGetProcAddress 优先，失败时回退 opengl32.dll GetProcAddress）
    void *ResolveGlProc(const char *name) const noexcept;

private:
    friend class GSGlScopedMakeCurrent;

    bool MakeCurrentInternal(void *&outPrevDc, void *&outPrevRc, bool &outChanged) noexcept;
    static void RestoreCurrentStatic(void *prevDc, void *prevRc, bool changed) noexcept;

    bool TryAdoptCurrentContext() noexcept;
    bool CreateOffscreenCoreContext() noexcept;
    bool LoadGlProcs() noexcept;
    bool ProbeCapabilities() noexcept;
    void LogCapabilities() const noexcept;
    void CleanupPlatformHandles() noexcept;

    // 平台不透明句柄（Windows 下对应 HMODULE / HWND / HDC / HGLRC）
    void *opengl32Module_ = nullptr;
    void *hwnd_ = nullptr;
    void *hdc_ = nullptr;
    void *hglrc_ = nullptr;
    bool ownsContext_ = false;

    std::thread::id ownerThreadId_{};
    bool glReady_ = false;
    std::atomic<bool> deviceLost_{false};

    // 诊断与故障注入状态（Initialize 阶段一次性解析，热路径只读 bool）
    bool debugEnabled_ = false;
    bool failContextTest_ = false;
    bool failShadersTest_ = false;
    bool optInReuseCurrentContext_ = false;

    GSGlCaps caps_{};
    GSGlProcs procs_{};
};