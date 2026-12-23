#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ps2x
{
    struct RecorderStats
    {
        uint64_t encodedVideoFrames = 0;
        uint64_t droppedVideoFrames = 0;
        uint64_t encodedAudioFrames = 0;
        bool active = false;
        std::string activeCodec;
        std::string outputPath;
    };

    // 后台线程视频录像（MP4/MKV）与单帧截图（PNG，无 FFmpeg 回退 BMP）模块。
    // 严格遵守 LGPL（不依赖 GPL libx264）、2C4T 线程上限与非阻塞背压（满队列丢帧）。
    class Ps2Recorder
    {
    public:
        Ps2Recorder();
        ~Ps2Recorder();

        Ps2Recorder(const Ps2Recorder &) = delete;
        Ps2Recorder &operator=(const Ps2Recorder &) = delete;

        // 按 PS2X_RECORD_MP4 配置自动启动（未开启或无 FFmpeg 时返回 false，不报错）
        bool startFromEnvIfEnabled(int width, int height, int fps = 60,
                                   uint32_t audioSampleRate = 0, uint32_t audioChannels = 0);

        // 显式启动录像；任何初始化失败均自动清理并返回 false（回退不录像）
        bool start(const std::string &outputPath, int width, int height, int fps,
                   int64_t bitrate, int threads,
                   uint32_t audioSampleRate = 0, uint32_t audioChannels = 0);

        // 停止录像并冲刷编码器与容器尾（确保 MP4 moov / MKV Cue 完整落盘）
        void stop();

        bool isRecording() const noexcept { return m_running.load(std::memory_order_acquire); }

        // Present 抓屏钩子（非阻塞）：队列满直接丢帧，绝不阻塞渲染线程。
        void submitVideoFrameRgba(const uint8_t *rgba, int width, int height, int strideBytes);

        // 可选音频轨钩子（交织 S16 PCM）
        void submitAudioPcmS16(const int16_t *pcm, size_t frameCount);

        // 单帧截图：优先 FFmpeg PNG 编码，无 FFmpeg 或编码失败自动回退无依赖 24-bit BMP
        static bool saveScreenshotRgba(const std::string &filePath,
                                       const uint8_t *rgba, int width, int height, int strideBytes);

        // 在 screenshotDir 下生成时间戳文件名（ext 如 ".mp4" / ".png"）
        static std::string makeTimestampedPath(const std::string &dir, const std::string &ext);

        RecorderStats stats() const;

    private:
        struct VideoSlot
        {
            std::vector<uint8_t> rgba;
            int width = 0;
            int height = 0;
            int64_t pts = 0;
            bool ready = false;
        };

        void workerLoop();

        struct Impl;
        std::unique_ptr<Impl> m_impl;

        static constexpr size_t kVideoQueueSlots = 3;
        std::mutex m_queueMutex;
        std::condition_variable m_queueCv;
        VideoSlot m_slots[kVideoQueueSlots];
        size_t m_readIdx = 0;
        size_t m_writeIdx = 0;
        size_t m_queuedCount = 0;

        std::atomic<bool> m_running{false};
        std::atomic<bool> m_stopRequested{false};
        std::atomic<uint64_t> m_encodedVideoFrames{0};
        std::atomic<uint64_t> m_droppedVideoFrames{0};
        std::atomic<uint64_t> m_encodedAudioFrames{0};
        int64_t m_nextVideoPts = 0;
        std::thread m_worker;
    };
}