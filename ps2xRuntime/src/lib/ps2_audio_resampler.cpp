#include "runtime/ps2_audio_resampler.h"
#include "runtime/ps2_ffmpeg_config.h"

#include <algorithm>
#include <cmath>
#include <iostream>

#if PS2X_HAS_FFMPEG
extern "C"
{
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}
#endif

namespace ps2x
{
    void Ps2AudioResampler::resampleS16LinearReference(const int16_t *srcPcm, size_t srcFrames,
                                                       uint32_t srcRate, uint32_t srcChannels,
                                                       uint32_t dstRate, uint32_t dstChannels,
                                                       std::vector<int16_t> &dstPcm)
    {
        dstPcm.clear();
        if (!srcPcm || srcFrames == 0u || srcRate == 0u || dstRate == 0u || srcChannels == 0u || dstChannels == 0u)
            return;
        if (srcRate == dstRate && srcChannels == dstChannels)
        {
            dstPcm.assign(srcPcm, srcPcm + srcFrames * srcChannels);
            return;
        }
        const size_t dstFrames = std::max<size_t>(
            1u, static_cast<size_t>(std::llround(static_cast<double>(srcFrames) * dstRate / srcRate)));
        dstPcm.resize(dstFrames * dstChannels);
        const double step = static_cast<double>(srcRate) / static_cast<double>(dstRate);
        for (size_t i = 0; i < dstFrames; ++i)
        {
            const double pos = static_cast<double>(i) * step;
            const size_t idx0 = std::min(static_cast<size_t>(pos), srcFrames - 1u);
            const size_t idx1 = std::min(idx0 + 1u, srcFrames - 1u);
            const double frac = pos - static_cast<double>(idx0);
            for (uint32_t ch = 0; ch < dstChannels; ++ch)
            {
                const uint32_t srcCh = std::min(ch, srcChannels - 1u);
                const double s0 = static_cast<double>(srcPcm[idx0 * srcChannels + srcCh]);
                const double s1 = static_cast<double>(srcPcm[idx1 * srcChannels + srcCh]);
                const int32_t val = static_cast<int32_t>(std::lround(s0 + (s1 - s0) * frac));
                dstPcm[i * dstChannels + ch] = static_cast<int16_t>(std::clamp(val, -32768, 32767));
            }
        }
    }

    void Ps2AudioResampler::resampleS16LinearReference(const std::vector<int16_t> &srcPcm,
                                                       uint32_t srcRate, uint32_t srcChannels,
                                                       uint32_t dstRate, uint32_t dstChannels,
                                                       std::vector<int16_t> &dstPcm)
    {
        if (srcChannels == 0u) { dstPcm.clear(); return; }
        resampleS16LinearReference(srcPcm.data(), srcPcm.size() / srcChannels, srcRate, srcChannels, dstRate, dstChannels, dstPcm);
    }

    AudioResampleAbMetrics Ps2AudioResampler::verifyAb(const std::vector<int16_t> &refPcm,
                                                       const std::vector<int16_t> &swrPcm,
                                                       uint32_t channels)
    {
        AudioResampleAbMetrics m;
        const size_t ch = std::max<uint32_t>(1u, channels);
        m.refFrames = refPcm.size() / ch;
        m.swrFrames = swrPcm.size() / ch;
        m.frameCountDiff = (m.refFrames > m.swrFrames) ? (m.refFrames - m.swrFrames) : (m.swrFrames - m.refFrames);

        const size_t n = std::min(refPcm.size(), swrPcm.size());
        if (n == 0u)
        {
            m.passed = refPcm.empty() && swrPcm.empty();
            return m;
        }
        const size_t maxAllowedFrameDiff = std::max<size_t>(16u, m.refFrames / 20u);
        if (m.frameCountDiff > maxAllowedFrameDiff)
            m.passed = false;

        double sumSq = 0.0, refEnergy = 0.0, swrEnergy = 0.0;
        for (size_t i = 0; i < n; ++i)
        {
            const int32_t r = refPcm[i], s = swrPcm[i], d = std::abs(r - s);
            if (d > m.maxAbsDiff) m.maxAbsDiff = d;
            sumSq += static_cast<double>(d) * static_cast<double>(d);
            refEnergy += static_cast<double>(r) * static_cast<double>(r);
            swrEnergy += static_cast<double>(s) * static_cast<double>(s);
        }
        m.rmsDiff = std::sqrt(sumSq / static_cast<double>(n));
        if (refEnergy > 1e6)
        {
            const double refRms = std::sqrt(refEnergy / static_cast<double>(n));
            m.normalizedRmsRatio = (refRms > 1.0) ? (m.rmsDiff / refRms) : 0.0;
            if (swrEnergy < refEnergy * 0.25 || swrEnergy > refEnergy * 4.0)
                m.passed = false;
        }
        return m;
    }

    bool Ps2AudioResampler::resampleS16(const std::vector<int16_t> &srcPcm,
                                        uint32_t srcRate, uint32_t srcChannels,
                                        uint32_t dstRate, uint32_t dstChannels,
                                        std::vector<int16_t> &dstPcm)
    {
#if !PS2X_HAS_FFMPEG
        (void)srcPcm; (void)srcRate; (void)srcChannels; (void)dstRate; (void)dstChannels; (void)dstPcm;
        return false;
#else
        const auto &cfg = getFfmpegRuntimeConfig();
        if (!cfg.audioSwrResample || !cfg.dllProbe.hasCoreAudio())
            return false;
        if (srcPcm.empty() || srcRate == 0 || dstRate == 0 ||
            (srcChannels != 1 && srcChannels != 2) || (dstChannels != 1 && dstChannels != 2))
            return false;
        if (srcRate == dstRate && srcChannels == dstChannels)
        {
            dstPcm = srcPcm;
            return true;
        }

        AVChannelLayout inLayout{}, outLayout{};
        av_channel_layout_default(&inLayout, static_cast<int>(srcChannels));
        av_channel_layout_default(&outLayout, static_cast<int>(dstChannels));
        SwrContext *swr = nullptr;
        const int allocRet = swr_alloc_set_opts2(
            &swr, &outLayout, AV_SAMPLE_FMT_S16, static_cast<int>(dstRate),
            &inLayout, AV_SAMPLE_FMT_S16, static_cast<int>(srcRate), 0, nullptr);
        av_channel_layout_uninit(&inLayout);
        av_channel_layout_uninit(&outLayout);
        if (allocRet < 0 || swr == nullptr) return false;
        if (swr_init(swr) < 0) { swr_free(&swr); return false; }

        const int srcFrames = static_cast<int>(srcPcm.size() / srcChannels);
        const int64_t delay = swr_get_delay(swr, static_cast<int64_t>(srcRate));
        const int maxOutFrames = static_cast<int>(
            av_rescale_rnd(delay + srcFrames, static_cast<int64_t>(dstRate), static_cast<int64_t>(srcRate), AV_ROUND_UP)) + 32;
        dstPcm.resize(static_cast<size_t>(maxOutFrames) * dstChannels);
        uint8_t *outPtr[1] = {reinterpret_cast<uint8_t *>(dstPcm.data())};
        const uint8_t *inPtr[1] = {reinterpret_cast<const uint8_t *>(srcPcm.data())};

        const int converted = swr_convert(swr, outPtr, maxOutFrames, inPtr, srcFrames);
        if (converted < 0) { swr_free(&swr); dstPcm.clear(); return false; }
        int totalFrames = converted;
        const int remaining = maxOutFrames - totalFrames;
        if (remaining > 0)
        {
            uint8_t *tailPtr[1] = {reinterpret_cast<uint8_t *>(dstPcm.data() + static_cast<size_t>(totalFrames) * dstChannels)};
            const int flushed = swr_convert(swr, tailPtr, remaining, nullptr, 0);
            if (flushed > 0) totalFrames += flushed;
        }
        swr_free(&swr);
        dstPcm.resize(static_cast<size_t>(totalFrames) * dstChannels);

        if (cfg.audioSwrAbVerify)
        {
            std::vector<int16_t> refPcm;
            resampleS16LinearReference(srcPcm, srcRate, srcChannels, dstRate, dstChannels, refPcm);
            const auto metrics = verifyAb(refPcm, dstPcm, dstChannels);
            if (!metrics.passed)
            {
                std::cerr << "[Audio][A/B] swresample 异常 (rmsDiff=" << metrics.rmsDiff
                          << " frameDiff=" << metrics.frameCountDiff << ")，已回退手写重采样" << std::endl;
                dstPcm = std::move(refPcm);
            }
        }
        return true;
#endif
    }
}