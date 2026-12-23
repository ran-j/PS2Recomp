#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/ps2_recorder.h"

#include <atomic>
#include <mutex>
#include <string>

namespace ps2x
{
    // 跨三后端（DX11 / GLHW / CPU）嵌套防重入守卫：
    // DX11 与 GLHW 内部可能委托 cpu_->Present()，仅最外层 Present() 触发一次抓屏提交。
    class GsCaptureHookScope
    {
    public:
        GsCaptureHookScope() noexcept;
        ~GsCaptureHookScope() noexcept;

        GsCaptureHookScope(const GsCaptureHookScope &) = delete;
        GsCaptureHookScope &operator=(const GsCaptureHookScope &) = delete;

        bool isOutermost() const noexcept { return m_isOutermost; }

    private:
        bool m_isOutermost = false;
    };

    // 统一录像与单帧截图协调器（线程安全、满 3 槽丢帧不阻塞 Present、析构自动冲刷 moov）。
    class GsCaptureHook
    {
    public:
        static GsCaptureHook &instance();

        // 仅在最外层 Present() 释放后端 mtx_ 之后调用。
        void onPresentFrame(const PresentationFrame &frame);

        // 可选音频轨投递（交织 S16 PCM）
        void onAudioPcmS16(const int16_t *pcm, size_t frameCount);

        // 请求在下一帧 Present 落盘单帧截图（explicitPath 为空时按 PS2X_SCREENSHOT_DIR 生成时间戳路径）
        void requestScreenshot(const std::string &explicitPath = {});

        // 显式停机冲刷（在 runtime 退出或销毁后端前调用，绝不在持有后端 mtx_ 时调用）
        void shutdown();

        RecorderStats recorderStats() const;

    private:
        GsCaptureHook() = default;
        ~GsCaptureHook();

        GsCaptureHook(const GsCaptureHook &) = delete;
        GsCaptureHook &operator=(const GsCaptureHook &) = delete;

        static int resolveFrameStrideBytes(const PresentationFrame &frame) noexcept;

        mutable std::mutex m_ctrlMutex;
        Ps2Recorder m_recorder;
        bool m_recordStartAttempted = false;
        std::atomic<bool> m_screenshotPending{false};
        std::string m_pendingScreenshotPath;
    };
}