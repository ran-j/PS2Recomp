#include "runtime/gs/gs_capture_hook.h"
#include "runtime/ps2_ffmpeg_config.h"

namespace ps2x
{
    namespace
    {
        thread_local uint32_t t_presentCaptureDepth = 0u;
    }

    GsCaptureHookScope::GsCaptureHookScope() noexcept
    {
        m_isOutermost = (t_presentCaptureDepth == 0u);
        ++t_presentCaptureDepth;
    }

    GsCaptureHookScope::~GsCaptureHookScope() noexcept
    {
        if (t_presentCaptureDepth > 0u)
        {
            --t_presentCaptureDepth;
        }
    }

    GsCaptureHook &GsCaptureHook::instance()
    {
        static GsCaptureHook s_instance;
        return s_instance;
    }

    GsCaptureHook::~GsCaptureHook()
    {
        shutdown();
    }

    int GsCaptureHook::resolveFrameStrideBytes(const PresentationFrame &frame) noexcept
    {
        // CPU 后端固定分配 640x512 RGBA 缓冲，宽度 < 640 时行步长仍为 640*4；
        // GLHW PBO 读回按实际宽高紧密打包，行步长为 width*4。
        constexpr uint32_t kCpuHostWidth = 640u;
        constexpr uint32_t kCpuHostHeight = 512u;
        if (frame.width < kCpuHostWidth &&
            frame.height <= kCpuHostHeight &&
            frame.pixels.size() == static_cast<size_t>(kCpuHostWidth) * kCpuHostHeight * 4u)
        {
            return static_cast<int>(kCpuHostWidth * 4u);
        }
        return static_cast<int>(frame.width * 4u);
    }

    void GsCaptureHook::onPresentFrame(const PresentationFrame &frame)
    {
        if (frame.width == 0u || frame.height == 0u || frame.pixels.empty())
        {
            return;
        }

        const FfmpegRuntimeConfig &cfg = getFfmpegRuntimeConfig();
        const bool wantScreenshot = m_screenshotPending.load(std::memory_order_acquire);
        const bool wantRecord = cfg.recordEnabled && cfg.dllProbe.hasCoreRecord();

        // 开箱默认全关时零锁快速返回
        if (!wantScreenshot && !wantRecord && !m_recorder.isRecording())
        {
            return;
        }

        const int width = static_cast<int>(frame.width);
        const int height = static_cast<int>(frame.height);
        const int strideBytes = resolveFrameStrideBytes(frame);
        if (frame.pixels.size() < static_cast<size_t>(height) * static_cast<size_t>(strideBytes))
        {
            return;
        }

        // 1. 懒启动后台录像（失败静默回退不录像；2C4T 编码线程已在 config 钳制至 [1, 2]）
        if (wantRecord && !m_recordStartAttempted)
        {
            std::lock_guard<std::mutex> lock(m_ctrlMutex);
            if (!m_recordStartAttempted)
            {
                m_recordStartAttempted = true;
                (void)m_recorder.startFromEnvIfEnabled(width, height, 60, 0u, 0u);
            }
        }

        // 2. 非阻塞投递录像帧（满 3 槽直接丢帧，绝不阻塞 Present）
        if (m_recorder.isRecording())
        {
            m_recorder.submitVideoFrameRgba(frame.pixels.data(), width, height, strideBytes);
        }

        // 3. 单帧截图（无 FFmpeg 或 PNG 失败自动回退无依赖 24-bit BMP）
        if (wantScreenshot)
        {
            std::string outPath;
            {
                std::lock_guard<std::mutex> lock(m_ctrlMutex);
                if (m_screenshotPending.exchange(false, std::memory_order_acq_rel))
                {
                    outPath = std::move(m_pendingScreenshotPath);
                    m_pendingScreenshotPath.clear();
                }
            }
            if (outPath.empty())
            {
                const std::string &dir = cfg.screenshotDir.empty() ? std::string("captures") : cfg.screenshotDir;
                const char *ext = cfg.dllProbe.hasCoreVideo() ? ".png" : ".bmp";
                outPath = Ps2Recorder::makeTimestampedPath(dir, ext);
            }
            (void)Ps2Recorder::saveScreenshotRgba(outPath, frame.pixels.data(), width, height, strideBytes);
        }
    }

    void GsCaptureHook::onAudioPcmS16(const int16_t *pcm, size_t frameCount)
    {
        if (m_recorder.isRecording() && pcm != nullptr && frameCount > 0u)
        {
            m_recorder.submitAudioPcmS16(pcm, frameCount);
        }
    }

    void GsCaptureHook::requestScreenshot(const std::string &explicitPath)
    {
        std::lock_guard<std::mutex> lock(m_ctrlMutex);
        m_pendingScreenshotPath = explicitPath;
        m_screenshotPending.store(true, std::memory_order_release);
    }

    void GsCaptureHook::shutdown()
    {
        std::lock_guard<std::mutex> lock(m_ctrlMutex);
        m_recorder.stop();
        m_recordStartAttempted = false;
        m_screenshotPending.store(false, std::memory_order_release);
        m_pendingScreenshotPath.clear();
    }

    RecorderStats GsCaptureHook::recorderStats() const
    {
        return m_recorder.stats();
    }
}