#pragma once

#include "gs_gl_device.h"
#include "gs_gl_state.h"
#include "gs_gl_vram.h"
#include "runtime/gs/glhw/gs_gl_config.h"

#include <cstdint>
#include <string>

struct GSGlBatchUniformParams
{
    float rtWidth = 640.0f;
    float rtHeight = 448.0f;
    float xyOffsetX = 0.0f;
    float xyOffsetY = 0.0f;

    uint32_t fst = 0u;
    uint32_t tme = 0u;
    uint32_t texPathKind = 0u;    // 0=Direct, 1=Paletted, 2=RtSample, 3=Reinterpret
    uint32_t filterLinear = 0u;   // 避免 GLSL 保留字 linear

    uint32_t tfx = 0u;            // 0=MODULATE, 1=DECAL, 2=HIGHLIGHT, 3=HIGHLIGHT2
    uint32_t tcc = 1u;            // 0=RGB, 1=RGBA
    uint32_t wms = 0u;            // 0=REPEAT, 1=CLAMP
    uint32_t wmt = 0u;            // 0=REPEAT, 1=CLAMP

    uint32_t ate = 0u;
    uint32_t atst = 1u;
    uint32_t aref = 0u;
    uint32_t afail = 0u;

    uint32_t fge = 0u;
    uint32_t colclamp = 1u;
    uint32_t enableDepth = 0u;
    uint32_t alphaScale2x = 0u;

    float fogR = 0.0f;
    float fogG = 0.0f;
    float fogB = 0.0f;
    float zScale = 1.0f;

    // ImageStore 路径专用参数（FBO 路径不使用）
    uint32_t fbpBlocks = 0u;
    uint32_t fbwUnits = 1u;
    uint32_t fpsm = 0u;
    uint32_t pad0 = 0u;

    // B2：(tex0.csa & 0x1Fu) * 16u，供片元 CLUT 256 环绕寻址
    uint32_t clutCsaOffset = 0u;
};

struct GSGlUniformLocs
{
    GSGlInt uRtSize = -1;
    GSGlInt uXyOffset = -1;
    GSGlInt uTexFlags = -1;       // uvec4(fst, tme, texPathKind, filterLinear)
    GSGlInt uTexFunc = -1;        // uvec4(tfx, tcc, wms, wmt)
    GSGlInt uAlphaTest = -1;      // uvec4(ate, atst, aref, afail)
    GSGlInt uMiscFlags = -1;      // uvec4(fge, colclamp, enableDepth, alphaScale2x)
    GSGlInt uFogAndZ = -1;        // vec4(fogR, fogG, fogB, zScale)
    GSGlInt uFrameInfo = -1;      // uvec4(fbpBlocks, fbwUnits, fpsm, 0)
    GSGlInt uTex0 = -1;
    GSGlInt uClutTex = -1;
    GSGlInt uClutOffset = -1;
};

// -----------------------------------------------------------------------------
// GL 着色器编译、程序缓存与参数级 uniform 去重管理
// 注意：遵守第 E.9，不使用 std140 UBO 替代 glUniform，也不跨 CLUT 合批。
// -----------------------------------------------------------------------------
class GSGlShaders
{
public:
    GSGlShaders() = default;
    ~GSGlShaders();

    GSGlShaders(const GSGlShaders &) = delete;
    GSGlShaders &operator=(const GSGlShaders &) = delete;

    // 编译并链接 FBO+blit 路径着色器（GLSL 430 优先，GL 3.3 驱动降级 GLSL 330）；
    // 仅在显式请求 Image43 且驱动支持 GL 4.3 + imageStore 时额外编译 ImageStore 路径。
    // 任一必需着色器编译/链接失败立即清理并返回 false，触发粘性回退 GSCpuBackend。
    bool Initialize(GSGlDevice &device, const GSGlConfig &config);
    void Shutdown() noexcept;

    bool IsReady() const noexcept { return fboProgram_ != 0u; }
    bool HasImageStoreProgram() const noexcept { return imageProgram_ != 0u; }
    bool UsesGlsl430() const noexcept { return usesGlsl430_; }
    bool SupportsDualSourceBlend() const noexcept { return supportsDualSourceBlend_; }
    bool IsDualSourceActive() const noexcept { return dualSourceActive_; }

    GSGlUint ProgramForMode(GSGlWriteMode mode) const noexcept;

    // 绑定目标路径程序并按参数级去重提交 uniform（绝不跳过变更字段）
    bool BindAndApplyUniforms(GSGlStateTracker &tracker,
                              GSGlWriteMode mode,
                              const GSGlBatchUniformParams &params) noexcept;

    void InvalidateUniformCache() noexcept;

private:
    GSGlUint CompileShader(GSGlEnum stage, const std::string &source, const char *label) const noexcept;
    GSGlUint LinkProgram(GSGlUint vs, GSGlUint fs, const char *label) const noexcept;
    void QueryUniformLocs(GSGlUint program, GSGlUniformLocs &outLocs) const noexcept;
    bool LoadOptionalOverrideFile(const std::string &dir, const char *filename, std::string &outText) const;

    GSGlDevice *device_ = nullptr;
    GSGlUint fboProgram_ = 0u;
    GSGlUint imageProgram_ = 0u;
    GSGlUniformLocs fboLocs_{};
    GSGlUniformLocs imageLocs_{};

    bool usesGlsl430_ = false;
    bool supportsDualSourceBlend_ = false;
    bool dualSourceActive_ = false;

    // 参数级 uniform 影子缓存（按 program 分别失效）
    GSGlUint lastUniformProgram_ = 0u;
    bool uniformShadowValid_ = false;
    GSGlBatchUniformParams uniformShadow_{};
};