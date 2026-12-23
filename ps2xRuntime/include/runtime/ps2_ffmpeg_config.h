#pragma once

#include <cstdint>
#include <optional>
#include <string>

#ifndef PS2X_HAS_FFMPEG
#define PS2X_HAS_FFMPEG 0
#endif

namespace ps2x
{
    // 分库运行期 DLL 探针结果
    struct FfmpegDllProbeResult
    {
        bool compiledWithFfmpeg = (PS2X_HAS_FFMPEG != 0);
        bool avcodec = false;
        bool avformat = false;
        bool avutil = false;
        bool swscale = false;
        bool swresample = false;

        bool hasCoreIpu() const noexcept { return compiledWithFfmpeg && avcodec && avutil; }
        bool hasCoreVideo() const noexcept { return compiledWithFfmpeg && avcodec && avutil && swscale; }
        bool hasCoreAudio() const noexcept { return compiledWithFfmpeg && avutil && swresample; }
        bool hasCoreRecord() const noexcept { return compiledWithFfmpeg && avcodec && avformat && avutil && swscale; }
        bool allCoreReady() const noexcept { return hasCoreRecord() && swresample; }
    };

    struct FfmpegRuntimeConfig
    {
        FfmpegDllProbeResult dllProbe{};

        // ① IPU FFmpeg 快路径开关（PS2X_IPU_FFMPEG_DECODE，默认 0）
        bool ipuFfmpegDecode = false;
        // ① IPU 手写 vs FFmpeg 逐像素 A/B 对照开关（PS2X_IPU_FFMPEG_AB_VERIFY，默认 0）
        bool ipuFfmpegAbVerify = false;

        // ② MPEG 零拷贝帧池开关（PS2X_MPEG_ZERO_COPY，默认 0）
        bool mpegZeroCopy = false;
        // ② MPEG 零拷贝逐像素 A/B 校验开关（PS2X_MPEG_AB_VERIFY，默认 0；仅零拷贝启用时有效）
        bool mpegAbVerify = false;
        // ② MPEG 帧池容量（PS2X_MPEG_POOL_CAPACITY，默认 4，钳制 [2,8]）
        size_t mpegPoolCapacity = 4u;
        // ② MPEG 性能诊断计数日志开关（PS2X_MPEG_PERF_LOG，默认 0）
        bool mpegPerfLog = false;

        // ③ 音频 libswresample 重采样开关（PS2X_AUDIO_SWR_RESAMPLE，默认 0）
        bool audioSwrResample = false;
        // ③ 音频重采样 A/B 校验开关（PS2X_AUDIO_SWR_AB_VERIFY，默认 0；无 FFmpeg 强制 false）
        bool audioSwrAbVerify = false;
        // ③ 宿主采样率（PS2X_AUDIO_HOST_RATE，默认 0 = 跟随 48000 Hz）
        uint32_t audioHostSampleRate = 0u;

        // ④ 录像开关与目标路径（PS2X_RECORD_MP4，默认 0）
        bool recordEnabled = false;
        std::string recordPath;
        // ④ 录像码率（PS2X_RECORD_BITRATE，默认 4 Mbps）
        int64_t recordBitrate = 4000000;
        // ④ 录像编码线程数（PS2X_RECORD_THREADS，2C4T 默认 1，钳制 [1, 2]）
        int recordThreads = 1;
        // ④ 截图落盘目录（PS2X_SCREENSHOT_DIR，默认 "captures"；无 FFmpeg 仍走 24-bit BMP）
        std::string screenshotDir = "captures";
    };

    const FfmpegRuntimeConfig &getFfmpegRuntimeConfig();
    void reloadFfmpegRuntimeConfig();
    void setFfmpegRuntimeProbeOverrideForTesting(std::optional<FfmpegDllProbeResult> overrideResult);
}