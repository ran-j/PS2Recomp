#include "ps2_audio_stream.h"

#include "ps2_host_backend.h"
#include "runtime/gs/gs_capture_hook.h"
#include "runtime/ps2_audio_resampler.h"
#include "runtime/ps2_ffmpeg_config.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if PS2X_HAS_FFMPEG
extern "C"
{
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}
#endif

Spu2FrameRing::Spu2FrameRing(size_t capacityFrames, size_t prebufferFrames, size_t maxLatencyFrames, size_t targetLatencyFrames)
    : m_samples((capacityFrames + 1u) * 2u),
      m_capacity(capacityFrames + 1u),
      m_prebuffer(std::min(prebufferFrames, capacityFrames)),
      m_maxLatency(std::min(maxLatencyFrames, capacityFrames)),
      m_targetLatency(std::min(targetLatencyFrames, capacityFrames))
{
}

size_t Spu2FrameRing::available() const noexcept
{
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    return (write + m_capacity - read) % m_capacity;
}

size_t Spu2FrameRing::push(const int16_t *samples, size_t frames)
{
    const size_t write = m_writeIndex.load(std::memory_order_relaxed);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    const size_t free = m_capacity - 1u - (write + m_capacity - read) % m_capacity;
    const size_t count = std::min(frames, free);
    for (size_t i = 0; i < count;)
    {
        const size_t index = (write + i) % m_capacity;
        const size_t run = std::min(count - i, m_capacity - index);
        std::memcpy(&m_samples[index * 2u], samples + i * 2u, run * 2u * sizeof(int16_t));
        i += run;
    }
    m_writeIndex.store((write + count) % m_capacity, std::memory_order_release);
    return count;
}

size_t Spu2FrameRing::pop(int16_t *out, size_t frames)
{
    size_t read = m_readIndex.load(std::memory_order_relaxed);
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    size_t queued = (write + m_capacity - read) % m_capacity;

    if (m_starving && queued < m_prebuffer)
    {
        std::memset(out, 0, frames * 2u * sizeof(int16_t));
        return 0u;
    }
    m_starving = false;

    if (queued > m_maxLatency)
    {
        m_latencyDroppedFrames.fetch_add(queued - m_maxLatency, std::memory_order_relaxed);
        read = (read + queued - m_maxLatency) % m_capacity;
        queued = m_maxLatency;
    }

    double ratio = 1.0;
    if (m_targetLatency != 0u)
    {
        constexpr double kDeadBand = 0.1;
        constexpr double kMaxDeviation = 0.05;
        const double deviation = (static_cast<double>(queued) - static_cast<double>(m_targetLatency)) /
                                 static_cast<double>(m_targetLatency);
        if (deviation > kDeadBand || deviation < -kDeadBand)
            ratio = 1.0 + std::clamp(deviation, -1.0, 1.0) * kMaxDeviation;
    }

    size_t produced = 0u;
    double phase = (ratio == 1.0) ? 0.0 : m_phase;
    while (produced < frames)
    {
        const size_t base = static_cast<size_t>(phase);
        const double frac = phase - static_cast<double>(base);
        if (base >= queued || (frac > 0.0 && base + 1u >= queued))
            break;
        const size_t index0 = (read + base) % m_capacity;
        const size_t index1 = (read + base + 1u) % m_capacity;
        for (size_t channel = 0; channel < 2u; ++channel)
        {
            const int16_t s0 = m_samples[index0 * 2u + channel];
            const int16_t s1 = (frac > 0.0) ? m_samples[index1 * 2u + channel] : s0;
            out[produced * 2u + channel] = static_cast<int16_t>(std::lrint(s0 + (s1 - s0) * frac));
        }
        ++produced;
        phase += ratio;
    }
    size_t consumed = static_cast<size_t>(phase);
    if (consumed > queued) consumed = queued;
    m_phase = (ratio == 1.0) ? 0.0 : phase - static_cast<double>(consumed);
    m_readIndex.store((read + consumed) % m_capacity, std::memory_order_release);

    if (produced < frames)
    {
        std::memset(out + produced * 2u, 0, (frames - produced) * 2u * sizeof(int16_t));
        m_starving = true;
        m_phase = 0.0;
        m_underruns.fetch_add(1u, std::memory_order_relaxed);
    }
    return produced;
}

namespace
{
    constexpr unsigned int kSpu2SampleRate = 48000u;
    constexpr unsigned int kSpu2Channels = 2u;

    unsigned int resolveHostSampleRate()
    {
        const uint32_t cfgRate = ps2x::getFfmpegRuntimeConfig().audioHostSampleRate;
        return (cfgRate >= 8000u && cfgRate <= 192000u) ? cfgRate : kSpu2SampleRate;
    }

    std::atomic<Spu2FrameRing *> g_activeRing{nullptr};
    std::atomic<uint64_t> g_pushedFrames{0};

#if !defined(PLATFORM_VITA)
    void fillHostAudio(void *buffer, unsigned int frames)
    {
        Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
        if (!ring)
        {
            std::memset(buffer, 0, static_cast<size_t>(frames) * kSpu2Channels * sizeof(int16_t));
            return;
        }
        ring->pop(static_cast<int16_t *>(buffer), frames);
    }
#endif
}

uint64_t spu2AudioPushedFrames() { return g_pushedFrames.load(std::memory_order_relaxed); }
uint64_t spu2AudioUnderruns() { const auto *r = g_activeRing.load(std::memory_order_acquire); return r ? r->underruns() : 0u; }
uint64_t spu2AudioLatencyDroppedFrames() { const auto *r = g_activeRing.load(std::memory_order_acquire); return r ? r->latencyDroppedFrames() : 0u; }

struct Spu2AudioOutput::Impl
{
    unsigned int hostSampleRate = kSpu2SampleRate;
    unsigned int hostChannels = kSpu2Channels;
    std::unique_ptr<Spu2FrameRing> ring;
    bool started = false;
    bool unavailable = false;
    bool swrFallbackLocked = false;
    uint64_t abVerifyBlocks = 0u;
    uint64_t abMismatchCount = 0u;
    std::vector<int16_t> swrScratch;
    std::vector<int16_t> refScratch;
#if PS2X_HAS_FFMPEG
    SwrContext *swrCtx = nullptr;
#endif
#if !defined(PLATFORM_VITA)
    AudioStream stream{};
#endif

    Impl()
    {
        hostSampleRate = resolveHostSampleRate();
        ring = std::make_unique<Spu2FrameRing>(
            hostSampleRate / 4u, hostSampleRate / 25u, hostSampleRate / 5u, hostSampleRate / 10u);
    }

    void releaseSwr()
    {
#if PS2X_HAS_FFMPEG
        if (swrCtx != nullptr) { swr_free(&swrCtx); swrCtx = nullptr; }
#endif
    }

    bool ensureSwrReady()
    {
#if !PS2X_HAS_FFMPEG
        return false;
#else
        if (swrFallbackLocked) return false;
        const auto &cfg = ps2x::getFfmpegRuntimeConfig();
        if (!cfg.audioSwrResample || !cfg.dllProbe.hasCoreAudio()) return false;
        if (swrCtx != nullptr) return true;

        AVChannelLayout inLayout{}, outLayout{};
        av_channel_layout_default(&inLayout, static_cast<int>(kSpu2Channels));
        av_channel_layout_default(&outLayout, static_cast<int>(hostChannels));
        const int ret = swr_alloc_set_opts2(
            &swrCtx, &outLayout, AV_SAMPLE_FMT_S16, static_cast<int>(hostSampleRate),
            &inLayout, AV_SAMPLE_FMT_S16, static_cast<int>(kSpu2SampleRate), 0, nullptr);
        av_channel_layout_uninit(&inLayout);
        av_channel_layout_uninit(&outLayout);
        if (ret < 0 || swrCtx == nullptr || swr_init(swrCtx) < 0)
        {
            releaseSwr();
            swrFallbackLocked = true;
            std::fprintf(stderr, "[audio] swr_init failed (%uHz/%uch -> %uHz/%uch), fallback to handwritten\n",
                         kSpu2SampleRate, kSpu2Channels, hostSampleRate, hostChannels);
            return false;
        }
        return true;
#endif
    }

    bool resampleWithSwrStream(const int16_t *samples, size_t frames, std::vector<int16_t> &outPcm)
    {
#if !PS2X_HAS_FFMPEG
        (void)samples; (void)frames; (void)outPcm;
        return false;
#else
        if (!ensureSwrReady()) return false;
        const int64_t delay = swr_get_delay(swrCtx, static_cast<int64_t>(kSpu2SampleRate));
        const int maxOutFrames = static_cast<int>(
            av_rescale_rnd(delay + static_cast<int64_t>(frames),
                           static_cast<int64_t>(hostSampleRate), static_cast<int64_t>(kSpu2SampleRate), AV_ROUND_UP)) + 16;
        if (maxOutFrames <= 0) return false;
        outPcm.resize(static_cast<size_t>(maxOutFrames) * hostChannels);
        uint8_t *outPtr[1] = {reinterpret_cast<uint8_t *>(outPcm.data())};
        const uint8_t *inPtr[1] = {reinterpret_cast<const uint8_t *>(samples)};
        const int converted = swr_convert(swrCtx, outPtr, maxOutFrames, inPtr, static_cast<int>(frames));
        if (converted < 0)
        {
            releaseSwr();
            swrFallbackLocked = true;
            outPcm.clear();
            return false;
        }
        outPcm.resize(static_cast<size_t>(converted) * hostChannels);
        return true;
#endif
    }

    void start()
    {
#if defined(PLATFORM_VITA)
        unavailable = true;
#else
        if (!IsAudioDeviceReady()) return;
        stream = LoadAudioStream(hostSampleRate, 16u, hostChannels);
        if (!IsAudioStreamValid(stream)) { unavailable = true; return; }
        g_activeRing.store(ring.get(), std::memory_order_release);
        SetAudioStreamCallback(stream, &fillHostAudio);
        PlayAudioStream(stream);
        started = true;
#endif
    }

    ~Impl()
    {
#if !defined(PLATFORM_VITA)
        if (started)
        {
            StopAudioStream(stream);
            g_activeRing.store(nullptr, std::memory_order_release);
            UnloadAudioStream(stream);
        }
#endif
        releaseSwr();
    }
};

Spu2AudioOutput::Spu2AudioOutput() : m_impl(std::make_unique<Impl>()) {}
Spu2AudioOutput::~Spu2AudioOutput() = default;

namespace
{
    class Spu2WavCapture
    {
    public:
        Spu2WavCapture()
        {
            const char *path = std::getenv("PS2X_AUDIO_CAPTURE");
            if (!path || !*path) return;
            m_file = std::fopen(path, "wb");
            if (!m_file)
            {
                std::fprintf(stderr, "[audio] PS2X_AUDIO_CAPTURE: cannot open '%s' for writing\n", path);
                return;
            }
            writeHeader();
        }
        ~Spu2WavCapture() { if (m_file) std::fclose(m_file); }
        void append(const int16_t *samples, size_t frames)
        {
            if (!m_file || frames == 0u) return;
            std::fwrite(samples, sizeof(int16_t) * 2u, frames, m_file);
            m_dataBytes += static_cast<uint32_t>(frames * sizeof(int16_t) * 2u);
            writeHeader();
            std::fseek(m_file, 0, SEEK_END);
        }
    private:
        static void put32(uint8_t *p, uint32_t v)
        {
            p[0] = static_cast<uint8_t>(v); p[1] = static_cast<uint8_t>(v >> 8u);
            p[2] = static_cast<uint8_t>(v >> 16u); p[3] = static_cast<uint8_t>(v >> 24u);
        }
        void writeHeader()
        {
            uint8_t h[44] = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',
                             16,0,0,0,1,0,2,0,0,0,0,0,0,0,0,0,4,0,16,0,'d','a','t','a',0,0,0,0};
            put32(h + 4, 36u + m_dataBytes);
            put32(h + 24, kSpu2SampleRate);
            put32(h + 28, kSpu2SampleRate * 4u);
            put32(h + 40, m_dataBytes);
            std::fseek(m_file, 0, SEEK_SET);
            std::fwrite(h, 1, sizeof(h), m_file);
        }
        std::FILE *m_file = nullptr;
        uint32_t m_dataBytes = 0u;
    };
}

void Spu2AudioOutput::submit(const int16_t *samples, size_t frames)
{
    if (!samples || frames == 0u) return;

    static Spu2WavCapture capture;
    capture.append(samples, frames);
    if (!m_impl->started && !m_impl->unavailable)
        m_impl->start();
    if (!m_impl->started) return;

    g_pushedFrames.fetch_add(frames, std::memory_order_relaxed);
    // 录像音频轨固定吃重采样前的 48 kHz/2ch 原始 SPU2 混音，确保与录像 AAC 采样率 1:1 对齐
    ps2x::GsCaptureHook::instance().onAudioPcmS16(samples, frames);

    const bool needResample = (m_impl->hostSampleRate != kSpu2SampleRate) || (m_impl->hostChannels != kSpu2Channels);
    const auto &cfg = ps2x::getFfmpegRuntimeConfig();

    // 默认路径（同率同声道且未开 AB 对照）：直通 no-op，不改变默认输出口径
    if (!needResample && !cfg.audioSwrAbVerify)
    {
        m_impl->ring->push(samples, frames);
        return;
    }

    const int16_t *outSamples = samples;
    size_t outFrames = frames;

    if (cfg.audioSwrResample && !m_impl->swrFallbackLocked)
    {
        if (m_impl->resampleWithSwrStream(samples, frames, m_impl->swrScratch))
        {
            outSamples = m_impl->swrScratch.data();
            outFrames = m_impl->swrScratch.size() / m_impl->hostChannels;

            if (cfg.audioSwrAbVerify)
            {
                ps2x::Ps2AudioResampler::resampleS16LinearReference(
                    samples, frames, kSpu2SampleRate, kSpu2Channels,
                    m_impl->hostSampleRate, m_impl->hostChannels, m_impl->refScratch);
                const auto metrics = ps2x::Ps2AudioResampler::verifyAb(
                    m_impl->refScratch, m_impl->swrScratch, m_impl->hostChannels);
                ++m_impl->abVerifyBlocks;

                if (!metrics.passed)
                {
                    ++m_impl->abMismatchCount;
                    std::fprintf(stderr,
                                 "[audio][A/B] swr mismatch #%llu (%uHz->%uHz refFrames=%zu swrFrames=%zu rmsDiff=%.1f maxDiff=%d), fallback handwritten\n",
                                 static_cast<unsigned long long>(m_impl->abMismatchCount),
                                 kSpu2SampleRate, m_impl->hostSampleRate,
                                 metrics.refFrames, metrics.swrFrames, metrics.rmsDiff, metrics.maxAbsDiff);
                    m_impl->releaseSwr();
                    m_impl->swrFallbackLocked = true;
                    outSamples = m_impl->refScratch.data();
                    outFrames = m_impl->refScratch.size() / m_impl->hostChannels;
                }
                else if (m_impl->abVerifyBlocks <= 4u || (m_impl->abVerifyBlocks % 250u) == 0u)
                {
                    std::fprintf(stderr, "[audio][A/B] block=%llu OK (refFrames=%zu swrFrames=%zu rmsDiff=%.1f maxDiff=%d)\n",
                                 static_cast<unsigned long long>(m_impl->abVerifyBlocks),
                                 metrics.refFrames, metrics.swrFrames, metrics.rmsDiff, metrics.maxAbsDiff);
                }
            }
        }
        else if (needResample)
        {
            ps2x::Ps2AudioResampler::resampleS16LinearReference(
                samples, frames, kSpu2SampleRate, kSpu2Channels,
                m_impl->hostSampleRate, m_impl->hostChannels, m_impl->refScratch);
            outSamples = m_impl->refScratch.data();
            outFrames = m_impl->refScratch.size() / m_impl->hostChannels;
        }
    }
    else if (needResample)
    {
        ps2x::Ps2AudioResampler::resampleS16LinearReference(
            samples, frames, kSpu2SampleRate, kSpu2Channels,
            m_impl->hostSampleRate, m_impl->hostChannels, m_impl->refScratch);
        outSamples = m_impl->refScratch.data();
        outFrames = m_impl->refScratch.size() / m_impl->hostChannels;
    }

    if (outSamples && outFrames > 0u)
        m_impl->ring->push(outSamples, outFrames);
}