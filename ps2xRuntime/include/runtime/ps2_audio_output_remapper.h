#pragma once

#include "runtime/ps2_audio_resampler.h"

#include <atomic>
#include <cstdint>
#include <vector>

namespace ps2x
{
    struct AudioRemapStats
    {
        uint64_t totalCalls = 0;
        uint64_t passThroughCalls = 0;
        uint64_t swrSuccessCalls = 0;
        uint64_t swrFallbackCalls = 0;
        uint64_t abVerifyPassed = 0;
        uint64_t abVerifyRejected = 0;
    };

    // 已解码/已混音 S16 PCM 宿主输出重映射器（仅做采样率与声道重映射，不替代手写解码与混音）。
    class Ps2AudioOutputRemapper
    {
    public:
        // 返回输出的音频帧数（每帧含 dstChannels 个 int16_t 样本）。
        static size_t remapMixedPcmS16(const std::vector<int16_t> &srcPcm,
                                       uint32_t srcRate, uint32_t srcChannels,
                                       uint32_t dstRate, uint32_t dstChannels,
                                       std::vector<int16_t> &dstPcm);

        static AudioRemapStats stats() noexcept;
        static void resetStats() noexcept;
    };
}