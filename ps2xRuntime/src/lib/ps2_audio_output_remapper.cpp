#include "runtime/ps2_audio_output_remapper.h"
#include "runtime/ps2_ffmpeg_config.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ps2x
{
    namespace
    {
        struct AtomicAudioRemapStats
        {
            std::atomic<uint64_t> totalCalls{0};
            std::atomic<uint64_t> passThroughCalls{0};
            std::atomic<uint64_t> swrSuccessCalls{0};
            std::atomic<uint64_t> swrFallbackCalls{0};
            std::atomic<uint64_t> abVerifyPassed{0};
            std::atomic<uint64_t> abVerifyRejected{0};
        };

        AtomicAudioRemapStats g_remapStats;

        // 校验静音异常（参考有声而 swr 静音）与立体声 L/R 交织异常
        bool detectSilenceOrInterleaveAnomaly(const std::vector<int16_t> &refPcm,
                                              const std::vector<int16_t> &swrPcm,
                                              uint32_t dstChannels) noexcept
        {
            if (refPcm.empty() || swrPcm.empty())
            {
                return !refPcm.empty();
            }
            const size_t n = std::min(refPcm.size(), swrPcm.size());
            double refEnergy = 0.0;
            double swrEnergy = 0.0;
            for (size_t i = 0; i < n; ++i)
            {
                const double r = static_cast<double>(refPcm[i]);
                const double s = static_cast<double>(swrPcm[i]);
                refEnergy += r * r;
                swrEnergy += s * s;
            }
            const double refRms = std::sqrt(refEnergy / static_cast<double>(n));
            const double swrRms = std::sqrt(swrEnergy / static_cast<double>(n));
            if (refRms > 32.0 && swrRms < 1.0)
            {
                return true;
            }
            if (dstChannels == 2u && n >= 4u)
            {
                double refL = 0.0, refR = 0.0, swrL = 0.0, swrR = 0.0;
                for (size_t i = 0; i + 1u < n; i += 2u)
                {
                    refL += std::abs(static_cast<double>(refPcm[i]));
                    refR += std::abs(static_cast<double>(refPcm[i + 1u]));
                    swrL += std::abs(static_cast<double>(swrPcm[i]));
                    swrR += std::abs(static_cast<double>(swrPcm[i + 1u]));
                }
                const double frames = static_cast<double>(n / 2u);
                if ((refL / frames > 32.0 && swrL / frames < 1.0) ||
                    (refR / frames > 32.0 && swrR / frames < 1.0))
                {
                    return true;
                }
            }
            return false;
        }
    }

    size_t Ps2AudioOutputRemapper::remapMixedPcmS16(const std::vector<int16_t> &srcPcm,
                                                    uint32_t srcRate, uint32_t srcChannels,
                                                    uint32_t dstRate, uint32_t dstChannels,
                                                    std::vector<int16_t> &dstPcm)
    {
        g_remapStats.totalCalls.fetch_add(1u, std::memory_order_relaxed);
        if (srcPcm.empty() || srcRate == 0u || srcChannels == 0u || dstRate == 0u || dstChannels == 0u)
        {
            dstPcm.clear();
            return 0u;
        }

        // 样本数按 srcChannels 整帧截齐，避免尾部半帧破坏声道交织
        const size_t alignedSrcSamples = (srcPcm.size() / srcChannels) * srcChannels;
        if (alignedSrcSamples == 0u)
        {
            dstPcm.clear();
            return 0u;
        }

        // 同采样率同声道直接零开销直通
        if (srcRate == dstRate && srcChannels == dstChannels)
        {
            dstPcm.assign(srcPcm.begin(), srcPcm.begin() + static_cast<std::ptrdiff_t>(alignedSrcSamples));
            g_remapStats.passThroughCalls.fetch_add(1u, std::memory_order_relaxed);
            return alignedSrcSamples / dstChannels;
        }

        const std::vector<int16_t> *srcView = &srcPcm;
        std::vector<int16_t> alignedBuf;
        if (alignedSrcSamples != srcPcm.size())
        {
            alignedBuf.assign(srcPcm.begin(), srcPcm.begin() + static_cast<std::ptrdiff_t>(alignedSrcSamples));
            srcView = &alignedBuf;
        }

        const FfmpegRuntimeConfig &cfg = getFfmpegRuntimeConfig();
        const bool swrAllowed = cfg.audioSwrResample && cfg.dllProbe.hasCoreAudio();
        if (swrAllowed)
        {
            std::vector<int16_t> swrOut;
            if (Ps2AudioResampler::resampleS16(*srcView, srcRate, srcChannels, dstRate, dstChannels, swrOut))
            {
                const size_t alignedSwrSamples = (swrOut.size() / dstChannels) * dstChannels;
                swrOut.resize(alignedSwrSamples);

                // PS2X_AUDIO_SWR_AB_VERIFY=1（无 FFmpeg 或缺库时配置层强制 false）
                if (cfg.audioSwrAbVerify)
                {
                    std::vector<int16_t> refOut;
                    Ps2AudioResampler::resampleS16LinearReference(*srcView, srcRate, srcChannels, dstRate, dstChannels, refOut);
                    const AudioResampleAbMetrics ab = Ps2AudioResampler::verifyAb(refOut, swrOut);
                    const bool anomaly = detectSilenceOrInterleaveAnomaly(refOut, swrOut, dstChannels);
                    if (!ab.passed || anomaly)
                    {
                        g_remapStats.abVerifyRejected.fetch_add(1u, std::memory_order_relaxed);
                        g_remapStats.swrFallbackCalls.fetch_add(1u, std::memory_order_relaxed);
                        static std::atomic<uint32_t> s_abWarnCount{0u};
                        if (s_abWarnCount.fetch_add(1u, std::memory_order_relaxed) < 16u)
                        {
                            std::fprintf(stderr,
                                         "[Audio:SWR:AB] rejected (rmsDiff=%.2f maxDiff=%d anomaly=%d), using linear ref\n",
                                         ab.rmsDiff, ab.maxAbsDiff, anomaly ? 1 : 0);
                        }
                        dstPcm.swap(refOut);
                        return dstPcm.size() / dstChannels;
                    }
                    g_remapStats.abVerifyPassed.fetch_add(1u, std::memory_order_relaxed);
                }

                dstPcm.swap(swrOut);
                g_remapStats.swrSuccessCalls.fetch_add(1u, std::memory_order_relaxed);
                return dstPcm.size() / dstChannels;
            }
            g_remapStats.swrFallbackCalls.fetch_add(1u, std::memory_order_relaxed);
        }

        // 默认关、缺 swresample/avutil 或 swr 失败：回退手写线性重采样参考实现
        Ps2AudioResampler::resampleS16LinearReference(*srcView, srcRate, srcChannels, dstRate, dstChannels, dstPcm);
        const size_t alignedRefSamples = (dstPcm.size() / dstChannels) * dstChannels;
        dstPcm.resize(alignedRefSamples);
        return alignedRefSamples / dstChannels;
    }

    AudioRemapStats Ps2AudioOutputRemapper::stats() noexcept
    {
        AudioRemapStats s{};
        s.totalCalls = g_remapStats.totalCalls.load(std::memory_order_relaxed);
        s.passThroughCalls = g_remapStats.passThroughCalls.load(std::memory_order_relaxed);
        s.swrSuccessCalls = g_remapStats.swrSuccessCalls.load(std::memory_order_relaxed);
        s.swrFallbackCalls = g_remapStats.swrFallbackCalls.load(std::memory_order_relaxed);
        s.abVerifyPassed = g_remapStats.abVerifyPassed.load(std::memory_order_relaxed);
        s.abVerifyRejected = g_remapStats.abVerifyRejected.load(std::memory_order_relaxed);
        return s;
    }

    void Ps2AudioOutputRemapper::resetStats() noexcept
    {
        g_remapStats.totalCalls.store(0u, std::memory_order_relaxed);
        g_remapStats.passThroughCalls.store(0u, std::memory_order_relaxed);
        g_remapStats.swrSuccessCalls.store(0u, std::memory_order_relaxed);
        g_remapStats.swrFallbackCalls.store(0u, std::memory_order_relaxed);
        g_remapStats.abVerifyPassed.store(0u, std::memory_order_relaxed);
        g_remapStats.abVerifyRejected.store(0u, std::memory_order_relaxed);
    }
}