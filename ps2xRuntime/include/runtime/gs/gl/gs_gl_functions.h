// File: ps2xRuntime/include/runtime/gs/gl/gs_gl_functions.h
// 最小 GL 3.3 core 函数指针表（round2 增量，digest R2-11..R2-20）。
// 不引第三方 GL 库；WIN32 经 wglGetProcAddress + opengl32.dll GetProcAddress 自取。
// 仅收录 GL 后端首期实际用到的入口，未收录的能力按回退 CPU 处理。
#pragma once

#include <cstdint>

// 不依赖 <GL/gl.h>：用不透明句柄/裸指针占位，避免头文件符号冲突。
typedef void *GlHandle;
typedef void (*GlProc)();

struct GlShaderSources;

struct GSGlFunctions
{
    // 状态/字符串
    const char *(*GetString)(uint32_t name) = nullptr;
    void (*GetIntegerv)(uint32_t name, int32_t *data) = nullptr;
    uint32_t (*GetError)(void) = nullptr;

    // Shader / Program
    uint32_t (*CreateShader)(uint32_t type) = nullptr;
    void (*ShaderSource)(uint32_t shader, int32_t count, const char *const *str, const int32_t *len) = nullptr;
    void (*CompileShader)(uint32_t shader) = nullptr;
    void (*GetShaderiv)(uint32_t shader, uint32_t pname, int32_t *params) = nullptr;
    void (*GetShaderInfoLog)(uint32_t shader, int32_t bufSize, int32_t *len, char *infoLog) = nullptr;
    void (*DeleteShader)(uint32_t shader) = nullptr;
    uint32_t (*CreateProgram)(void) = nullptr;
    void (*AttachShader)(uint32_t program, uint32_t shader) = nullptr;
    void (*LinkProgram)(uint32_t program) = nullptr;
    void (*GetProgramiv)(uint32_t program, uint32_t pname, int32_t *params) = nullptr;
    void (*GetProgramInfoLog)(uint32_t program, int32_t bufSize, int32_t *len, char *infoLog) = nullptr;
    void (*DeleteProgram)(uint32_t program) = nullptr;
    void (*UseProgram)(uint32_t program) = nullptr;
    int32_t (*GetUniformLocation)(uint32_t program, const char *name) = nullptr;
    void (*Uniform1i)(int32_t location, int32_t value) = nullptr;
    void (*Uniform4f)(int32_t location, float x, float y, float z, float w) = nullptr;

    // Buffer / VAO
    void (*GenBuffers)(int32_t n, uint32_t *buffers) = nullptr;
    void (*BindBuffer)(uint32_t target, uint32_t buffer) = nullptr;
    void (*BufferData)(uint32_t target, int64_t size, const void *data, uint32_t usage) = nullptr;
    void (*BufferSubData)(uint32_t target, int64_t offset, int64_t size, const void *data) = nullptr;
    void (*DeleteBuffers)(int32_t n, const uint32_t *buffers) = nullptr;
    void (*GenVertexArrays)(int32_t n, uint32_t *arrays) = nullptr;
    void (*BindVertexArray)(uint32_t array) = nullptr;
    void (*DeleteVertexArrays)(int32_t n, const uint32_t *arrays) = nullptr;
    void (*VertexAttribPointer)(uint32_t index, int32_t size, uint32_t type, uint8_t normalized,
                                int32_t stride, const void *pointer) = nullptr;
    void (*EnableVertexAttribArray)(uint32_t index) = nullptr;
    void (*DisableVertexAttribArray)(uint32_t index) = nullptr;

    // Texture
    void (*GenTextures)(int32_t n, uint32_t *textures) = nullptr;
    void (*BindTexture)(uint32_t target, uint32_t texture) = nullptr;
    void (*ActiveTexture)(uint32_t texture) = nullptr;
    void (*TexImage2D)(uint32_t target, int32_t level, int32_t internalFormat, int32_t width, int32_t height,
                       int32_t border, uint32_t format, uint32_t type, const void *data) = nullptr;
    void (*TexSubImage2D)(uint32_t target, int32_t level, int32_t xoffset, int32_t yoffset, int32_t width,
                         int32_t height, uint32_t format, uint32_t type, const void *data) = nullptr;
    void (*DeleteTextures)(int32_t n, const uint32_t *textures) = nullptr;
    void (*TexParameteri)(uint32_t target, uint32_t pname, int32_t param) = nullptr;

    // Framebuffer
    void (*GenFramebuffers)(int32_t n, uint32_t *framebuffers) = nullptr;
    void (*BindFramebuffer)(uint32_t target, uint32_t framebuffer) = nullptr;
    void (*FramebufferTexture2D)(uint32_t target, uint32_t attachment, uint32_t textarget,
                                uint32_t texture, int32_t level) = nullptr;
    uint32_t (*CheckFramebufferStatus)(uint32_t target) = nullptr;
    void (*DeleteFramebuffers)(int32_t n, const uint32_t *framebuffers) = nullptr;

    // Draw / raster state
    void (*DrawArrays)(uint32_t mode, int32_t first, int32_t count) = nullptr;
    void (*Clear)(uint32_t mask) = nullptr;
    void (*ClearColor)(float r, float g, float b, float a) = nullptr;
    void (*Viewport)(int32_t x, int32_t y, int32_t width, int32_t height) = nullptr;
    void (*Scissor)(int32_t x, int32_t y, int32_t width, int32_t height) = nullptr;
    void (*Enable)(uint32_t cap) = nullptr;
    void (*Disable)(uint32_t cap) = nullptr;
    void (*BlendFunc)(uint32_t srcFactor, uint32_t dstFactor) = nullptr;
    void (*DepthFunc)(uint32_t func) = nullptr;
    void (*ColorMask)(uint8_t r, uint8_t g, uint8_t b, uint8_t a) = nullptr;
    void (*ReadPixels)(int32_t x, int32_t y, int32_t width, int32_t height, uint32_t format,
                       uint32_t type, void *data) = nullptr;

    // Sync (可选；缺失时回退 CPU 路径，不阻塞)
    GlHandle (*FenceSync)(uint32_t condition, uint32_t flags) = nullptr;
    uint32_t (*WaitSync)(GlHandle sync, uint32_t flags, int64_t timeout) = nullptr;
    void (*DeleteSync)(GlHandle sync) = nullptr;

    bool loaded = false;
};
