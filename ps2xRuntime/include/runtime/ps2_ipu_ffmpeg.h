#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace ps2x
{
    struct IpuFfmpegStats
    {
        uint64_t cscFastCalls = 0;
        uint64_t cscFallbackCalls = 0;
        uint64_t abChecks = 0;
        uint64_t abMismatchFallbacks = 0;
        uint8_t maxChannelDiffSeen = 0;
    };

    // IPU FFmpeg 加速后端：封装 libswscale 宏块色彩转换与可选 A/B 校验，
    // 严格遵守 Ps2Ipu 的同步/无副作用契约（不持有 FIFO 状态，失败直接返回 false 由调用方回退手写）。
    class Ps2IpuFfmpegAccel
    {
    public:
        Ps2IpuFfmpegAccel();
        ~Ps2IpuFfmpegAccel();

        Ps2IpuFfmpegAccel(const Ps2IpuFfmpegAccel &) = delete;
        Ps2IpuFfmpegAccel &operator=(const Ps2IpuFfmpegAccel &) = delete;

        // 加速单个 16x16 YUV420P 宏块 -> RGBA32（仅在无 TH0/TH1 阈值、非 RGB16 时调用）。
        // 成功写入 1024 字节到 outRgba 并返回 true；失败或未启用 FFmpeg 返回 false。
        bool convertMacroblockRgba32(const uint8_t *luma, const uint8_t *cb, const uint8_t *cr,
                                     uint8_t *outRgba);

        // A/B 误差对照：对比手写输出与 FFmpeg 输出，返回最大通道绝对差值。
        // 若超过 maxAllowedDiff，统计递增并返回 false（调用方应采用手写结果）。
        bool verifyMacroblockAb(const uint8_t *handwrittenRgba, const uint8_t *ffmpegRgba,
                                uint8_t maxAllowedDiff = 3);

        void resetStats();
        IpuFfmpegStats stats() const noexcept { return m_stats; }

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
        IpuFfmpegStats m_stats{};
    };
}