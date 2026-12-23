#include "runtime/ps2_recorder.h"
#include "runtime/ps2_ffmpeg_config.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

#if PS2X_HAS_FFMPEG
extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
#endif

namespace ps2x
{
    namespace
    {
        // 无 FFmpeg 兜底：无外部依赖写入标准 24-bit BMP（自底向上）
        bool writeBmp24(const std::string &path, const uint8_t *rgba, int width, int height, int strideBytes)
        {
            if (rgba == nullptr || width <= 0 || height <= 0)
                return false;

            const uint32_t rowBytes = static_cast<uint32_t>(width) * 3u;
            const uint32_t padBytes = (4u - (rowBytes & 3u)) & 3u;
            const uint32_t bmpStride = rowBytes + padBytes;
            const uint32_t pixelBytes = bmpStride * static_cast<uint32_t>(height);
            const uint32_t fileSize = 54u + pixelBytes;

            uint8_t header[54] = {};
            header[0] = 'B';
            header[1] = 'M';
            std::memcpy(header + 2, &fileSize, 4);
            const uint32_t dataOffset = 54u;
            std::memcpy(header + 10, &dataOffset, 4);
            const uint32_t infoSize = 40u;
            std::memcpy(header + 14, &infoSize, 4);
            const int32_t w = width;
            const int32_t h = height;
            std::memcpy(header + 18, &w, 4);
            std::memcpy(header + 22, &h, 4);
            const uint16_t planes = 1u;
            const uint16_t bpp = 24u;
            std::memcpy(header + 26, &planes, 2);
            std::memcpy(header + 28, &bpp, 2);
            std::memcpy(header + 34, &pixelBytes, 4);

            std::ofstream ofs(path, std::ios::binary);
            if (!ofs)
                return false;
            ofs.write(reinterpret_cast<const char *>(header), sizeof(header));

            std::vector<uint8_t> row(bmpStride, 0u);
            for (int y = height - 1; y >= 0; --y)
            {
                const uint8_t *src = rgba + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
                for (int x = 0; x < width; ++x)
                {
                    row[x * 3 + 0] = src[x * 4 + 2]; // B
                    row[x * 3 + 1] = src[x * 4 + 1]; // G
                    row[x * 3 + 2] = src[x * 4 + 0]; // R
                }
                ofs.write(reinterpret_cast<const char *>(row.data()), static_cast<std::streamsize>(bmpStride));
            }
            return ofs.good();
        }
    }

    struct Ps2Recorder::Impl
    {
        std::string outputPath;
        std::string activeCodec;
        int width = 0;
        int height = 0;
        int fps = 60;
        uint32_t audioSampleRate = 0;
        uint32_t audioChannels = 0;

#if PS2X_HAS_FFMPEG
        AVFormatContext *fmtCtx = nullptr;
        AVStream *videoStream = nullptr;
        AVCodecContext *videoCodecCtx = nullptr;
        AVFrame *yuvFrame = nullptr;
        AVPacket *videoPkt = nullptr;
        SwsContext *swsCtx = nullptr;
        int swsSrcW = 0;
        int swsSrcH = 0;

        AVStream *audioStream = nullptr;
        AVCodecContext *audioCodecCtx = nullptr;
        AVFrame *audioFrame = nullptr;
        AVPacket *audioPkt = nullptr;
        SwrContext *swrCtx = nullptr;
        int64_t nextAudioPts = 0;
        std::mutex muxMutex;
        std::vector<int16_t> audioAccum;

        void cleanup()
        {
            if (swsCtx != nullptr)
            {
                sws_freeContext(swsCtx);
                swsCtx = nullptr;
            }
            if (swrCtx != nullptr)
            {
                swr_free(&swrCtx);
                swrCtx = nullptr;
            }
            if (videoPkt != nullptr)
                av_packet_free(&videoPkt);
            if (audioPkt != nullptr)
                av_packet_free(&audioPkt);
            if (yuvFrame != nullptr)
                av_frame_free(&yuvFrame);
            if (audioFrame != nullptr)
                av_frame_free(&audioFrame);
            if (videoCodecCtx != nullptr)
                avcodec_free_context(&videoCodecCtx);
            if (audioCodecCtx != nullptr)
                avcodec_free_context(&audioCodecCtx);
            if (fmtCtx != nullptr)
            {
                if (!(fmtCtx->oformat->flags & AVFMT_NOFILE) && fmtCtx->pb != nullptr)
                    avio_closep(&fmtCtx->pb);
                avformat_free_context(fmtCtx);
                fmtCtx = nullptr;
            }
            videoStream = nullptr;
            audioStream = nullptr;
            swsSrcW = 0;
            swsSrcH = 0;
            nextAudioPts = 0;
            audioAccum.clear();
        }
#endif
        ~Impl()
        {
#if PS2X_HAS_FFMPEG
            cleanup();
#endif
        }
    };

    Ps2Recorder::Ps2Recorder()
        : m_impl(std::make_unique<Impl>())
    {
    }

    Ps2Recorder::~Ps2Recorder()
    {
        stop();
    }

    std::string Ps2Recorder::makeTimestampedPath(const std::string &dir, const std::string &ext)
    {
        std::error_code ec;
        if (!dir.empty())
            std::filesystem::create_directories(dir, ec);

        const auto now = std::chrono::system_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
        const std::time_t tt = std::chrono::system_clock::to_time_t(now);
        std::tm localTm{};
#if defined(_WIN32)
        localtime_s(&localTm, &tt);
#else
        localtime_r(&tt, &localTm);
#endif
        std::ostringstream oss;
        oss << "ps2x_" << std::put_time(&localTm, "%Y%m%d_%H%M%S")
            << "_" << std::setw(3) << std::setfill('0') << ms.count() << ext;

        return dir.empty() ? oss.str() : (std::filesystem::path(dir) / oss.str()).string();
    }

    bool Ps2Recorder::startFromEnvIfEnabled(int width, int height, int fps,
                                            uint32_t audioSampleRate, uint32_t audioChannels)
    {
        const auto &cfg = getFfmpegRuntimeConfig();
        if (!cfg.recordEnabled)
            return false;

        const std::string path = cfg.recordPath.empty()
                                     ? makeTimestampedPath(cfg.screenshotDir, ".mp4")
                                     : cfg.recordPath;
        return start(path, width, height, fps, cfg.recordBitrate, cfg.recordThreads,
                     audioSampleRate, audioChannels);
    }

    bool Ps2Recorder::start(const std::string &outputPath, int width, int height, int fps,
                            int64_t bitrate, int threads,
                            uint32_t audioSampleRate, uint32_t audioChannels)
    {
#if !PS2X_HAS_FFMPEG
        (void)outputPath;
        (void)width;
        (void)height;
        (void)fps;
        (void)bitrate;
        (void)threads;
        (void)audioSampleRate;
        (void)audioChannels;
        return false;
#else
        stop();
        if (outputPath.empty() || width <= 0 || height <= 0 || fps <= 0)
            return false;

        // 强制偶数分辨率以满足 YUV420P 编码器要求
        const int encW = width & ~1;
        const int encH = height & ~1;
        if (encW <= 0 || encH <= 0)
            return false;

        std::error_code ec;
        const auto parentDir = std::filesystem::path(outputPath).parent_path();
        if (!parentDir.empty())
            std::filesystem::create_directories(parentDir, ec);

        if (avformat_alloc_output_context2(&m_impl->fmtCtx, nullptr, nullptr, outputPath.c_str()) < 0 ||
            m_impl->fmtCtx == nullptr)
        {
            m_impl->cleanup();
            return false;
        }

        // LGPL 软编能力探针：按优先级选择（不依赖 GPL libx264，不在 HD4400 启用硬编）
        const AVCodec *vCodec = avcodec_find_encoder_by_name("libopenh264");
        if (vCodec == nullptr)
            vCodec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
        if (vCodec == nullptr)
            vCodec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
        if (vCodec == nullptr)
        {
            std::cerr << "[Recorder] 未找到可用 LGPL 视频编码器，已跳过录像。" << std::endl;
            m_impl->cleanup();
            return false;
        }

        m_impl->videoStream = avformat_new_stream(m_impl->fmtCtx, vCodec);
        m_impl->videoCodecCtx = avcodec_alloc_context3(vCodec);
        if (m_impl->videoStream == nullptr || m_impl->videoCodecCtx == nullptr)
        {
            m_impl->cleanup();
            return false;
        }

        m_impl->videoCodecCtx->codec_id = vCodec->id;
        m_impl->videoCodecCtx->width = encW;
        m_impl->videoCodecCtx->height = encH;
        m_impl->videoCodecCtx->time_base = AVRational{1, fps};
        m_impl->videoCodecCtx->framerate = AVRational{fps, 1};
        m_impl->videoCodecCtx->bit_rate = bitrate;
        m_impl->videoCodecCtx->gop_size = fps;
        m_impl->videoCodecCtx->max_b_frames = 0; // 降低延迟与内存占用
        m_impl->videoCodecCtx->pix_fmt = (vCodec->id == AV_CODEC_ID_MJPEG) ? AV_PIX_FMT_YUVJ420P : AV_PIX_FMT_YUV420P;
        m_impl->videoCodecCtx->thread_count = std::clamp(threads, 1, 2);

        if (m_impl->fmtCtx->oformat->flags & AVFMT_GLOBALHEADER)
            m_impl->videoCodecCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

        if (avcodec_open2(m_impl->videoCodecCtx, vCodec, nullptr) < 0 ||
            avcodec_parameters_from_context(m_impl->videoStream->codecpar, m_impl->videoCodecCtx) < 0)
        {
            m_impl->cleanup();
            return false;
        }
        m_impl->videoStream->time_base = m_impl->videoCodecCtx->time_base;

        m_impl->yuvFrame = av_frame_alloc();
        m_impl->videoPkt = av_packet_alloc();
        if (m_impl->yuvFrame == nullptr || m_impl->videoPkt == nullptr)
        {
            m_impl->cleanup();
            return false;
        }
        m_impl->yuvFrame->format = m_impl->videoCodecCtx->pix_fmt;
        m_impl->yuvFrame->width = encW;
        m_impl->yuvFrame->height = encH;
        if (av_frame_get_buffer(m_impl->yuvFrame, 32) < 0)
        {
            m_impl->cleanup();
            return false;
        }

        // 可选音频轨（内置 LGPL AAC 编码器）
        if (audioSampleRate > 0 && (audioChannels == 1 || audioChannels == 2))
        {
            const AVCodec *aCodec = avcodec_find_encoder(AV_CODEC_ID_AAC);
            if (aCodec != nullptr)
            {
                m_impl->audioStream = avformat_new_stream(m_impl->fmtCtx, aCodec);
                m_impl->audioCodecCtx = avcodec_alloc_context3(aCodec);
                if (m_impl->audioStream != nullptr && m_impl->audioCodecCtx != nullptr)
                {
                    m_impl->audioCodecCtx->sample_rate = static_cast<int>(audioSampleRate);
                    av_channel_layout_default(&m_impl->audioCodecCtx->ch_layout, static_cast<int>(audioChannels));
                    m_impl->audioCodecCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
                    m_impl->audioCodecCtx->bit_rate = 128000;
                    m_impl->audioCodecCtx->time_base = AVRational{1, static_cast<int>(audioSampleRate)};
                    if (m_impl->fmtCtx->oformat->flags & AVFMT_GLOBALHEADER)
                        m_impl->audioCodecCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

                    if (avcodec_open2(m_impl->audioCodecCtx, aCodec, nullptr) >= 0 &&
                        avcodec_parameters_from_context(m_impl->audioStream->codecpar, m_impl->audioCodecCtx) >= 0)
                    {
                        m_impl->audioStream->time_base = m_impl->audioCodecCtx->time_base;
                        m_impl->audioFrame = av_frame_alloc();
                        m_impl->audioPkt = av_packet_alloc();
                        m_impl->audioFrame->format = m_impl->audioCodecCtx->sample_fmt;
                        av_channel_layout_copy(&m_impl->audioFrame->ch_layout, &m_impl->audioCodecCtx->ch_layout);
                        m_impl->audioFrame->sample_rate = m_impl->audioCodecCtx->sample_rate;
                        m_impl->audioFrame->nb_samples = m_impl->audioCodecCtx->frame_size > 0
                                                             ? m_impl->audioCodecCtx->frame_size
                                                             : 1024;
                        av_frame_get_buffer(m_impl->audioFrame, 0);

                        swr_alloc_set_opts2(
                            &m_impl->swrCtx,
                            &m_impl->audioCodecCtx->ch_layout, AV_SAMPLE_FMT_FLTP, m_impl->audioCodecCtx->sample_rate,
                            &m_impl->audioCodecCtx->ch_layout, AV_SAMPLE_FMT_S16, static_cast<int>(audioSampleRate),
                            0, nullptr);
                        if (m_impl->swrCtx != nullptr && swr_init(m_impl->swrCtx) < 0)
                            swr_free(&m_impl->swrCtx);
                    }
                }
            }
        }

        if (!(m_impl->fmtCtx->oformat->flags & AVFMT_NOFILE))
        {
            if (avio_open(&m_impl->fmtCtx->pb, outputPath.c_str(), AVIO_FLAG_WRITE) < 0)
            {
                m_impl->cleanup();
                return false;
            }
        }

        AVDictionary *muxOpts = nullptr;
        // 对 MP4 启用 faststart，提升播放器兼容度
        if (outputPath.size() >= 4 && outputPath.substr(outputPath.size() - 4) == ".mp4")
            av_dict_set(&muxOpts, "movflags", "+faststart", 0);

        if (avformat_write_header(m_impl->fmtCtx, &muxOpts) < 0)
        {
            av_dict_free(&muxOpts);
            m_impl->cleanup();
            return false;
        }
        av_dict_free(&muxOpts);

        m_impl->outputPath = outputPath;
        m_impl->activeCodec = vCodec->name != nullptr ? vCodec->name : "unknown";
        m_impl->width = encW;
        m_impl->height = encH;
        m_impl->fps = fps;
        m_impl->audioSampleRate = audioSampleRate;
        m_impl->audioChannels = audioChannels;

        m_readIdx = 0;
        m_writeIdx = 0;
        m_queuedCount = 0;
        m_nextVideoPts = 0;
        m_encodedVideoFrames.store(0, std::memory_order_relaxed);
        m_droppedVideoFrames.store(0, std::memory_order_relaxed);
        m_encodedAudioFrames.store(0, std::memory_order_relaxed);
        m_stopRequested.store(false, std::memory_order_release);
        m_running.store(true, std::memory_order_release);

        m_worker = std::thread(&Ps2Recorder::workerLoop, this);
        return true;
#endif
    }

    void Ps2Recorder::submitVideoFrameRgba(const uint8_t *rgba, int width, int height, int strideBytes)
    {
        if (!m_running.load(std::memory_order_acquire) || rgba == nullptr || width <= 0 || height <= 0)
            return;

        std::lock_guard<std::mutex> lock(m_queueMutex);
        // 非阻塞背压：3 帧环形缓冲满时直接丢弃新帧，保护 Present 帧率
        if (m_queuedCount >= kVideoQueueSlots)
        {
            m_droppedVideoFrames.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        VideoSlot &slot = m_slots[m_writeIdx];
        const size_t tightRow = static_cast<size_t>(width) * 4u;
        const size_t totalBytes = tightRow * static_cast<size_t>(height);
        if (slot.rgba.size() != totalBytes)
            slot.rgba.resize(totalBytes);

        if (strideBytes == static_cast<int>(tightRow))
        {
            std::memcpy(slot.rgba.data(), rgba, totalBytes);
        }
        else
        {
            for (int y = 0; y < height; ++y)
                std::memcpy(slot.rgba.data() + static_cast<size_t>(y) * tightRow,
                            rgba + static_cast<size_t>(y) * static_cast<size_t>(strideBytes), tightRow);
        }

        slot.width = width;
        slot.height = height;
        slot.pts = m_nextVideoPts++;
        slot.ready = true;
        m_writeIdx = (m_writeIdx + 1u) % kVideoQueueSlots;
        ++m_queuedCount;
        m_queueCv.notify_one();
    }

    void Ps2Recorder::submitAudioPcmS16(const int16_t *pcm, size_t frameCount)
    {
#if !PS2X_HAS_FFMPEG
        (void)pcm;
        (void)frameCount;
#else
        if (!m_running.load(std::memory_order_acquire) || pcm == nullptr || frameCount == 0)
            return;
        if (m_impl->audioCodecCtx == nullptr || m_impl->swrCtx == nullptr)
            return;

        std::lock_guard<std::mutex> lock(m_impl->muxMutex);
        const size_t ch = m_impl->audioChannels;
        m_impl->audioAccum.insert(m_impl->audioAccum.end(), pcm, pcm + frameCount * ch);

        const size_t neededFrames = static_cast<size_t>(m_impl->audioFrame->nb_samples);
        while (m_impl->audioAccum.size() >= neededFrames * ch)
        {
            if (av_frame_make_writable(m_impl->audioFrame) < 0)
                break;

            const uint8_t *inData[1] = {reinterpret_cast<const uint8_t *>(m_impl->audioAccum.data())};
            swr_convert(m_impl->swrCtx, m_impl->audioFrame->data, static_cast<int>(neededFrames),
                        inData, static_cast<int>(neededFrames));
            m_impl->audioFrame->pts = m_impl->nextAudioPts;
            m_impl->nextAudioPts += static_cast<int64_t>(neededFrames);

            if (avcodec_send_frame(m_impl->audioCodecCtx, m_impl->audioFrame) >= 0)
            {
                while (avcodec_receive_packet(m_impl->audioCodecCtx, m_impl->audioPkt) == 0)
                {
                    av_packet_rescale_ts(m_impl->audioPkt, m_impl->audioCodecCtx->time_base, m_impl->audioStream->time_base);
                    m_impl->audioPkt->stream_index = m_impl->audioStream->index;
                    av_interleaved_write_frame(m_impl->fmtCtx, m_impl->audioPkt);
                    av_packet_unref(m_impl->audioPkt);
                    m_encodedAudioFrames.fetch_add(1, std::memory_order_relaxed);
                }
            }

            m_impl->audioAccum.erase(m_impl->audioAccum.begin(),
                                     m_impl->audioAccum.begin() + static_cast<std::ptrdiff_t>(neededFrames * ch));
        }
#endif
    }

    void Ps2Recorder::workerLoop()
    {
#if PS2X_HAS_FFMPEG
        auto drainVideoPackets = [this]()
        {
            while (avcodec_receive_packet(m_impl->videoCodecCtx, m_impl->videoPkt) == 0)
            {
                std::lock_guard<std::mutex> muxLock(m_impl->muxMutex);
                av_packet_rescale_ts(m_impl->videoPkt, m_impl->videoCodecCtx->time_base, m_impl->videoStream->time_base);
                m_impl->videoPkt->stream_index = m_impl->videoStream->index;
                av_interleaved_write_frame(m_impl->fmtCtx, m_impl->videoPkt);
                av_packet_unref(m_impl->videoPkt);
                m_encodedVideoFrames.fetch_add(1, std::memory_order_relaxed);
            }
        };

        for (;;)
        {
            VideoSlot localSlot;
            {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                m_queueCv.wait(lock, [this]()
                               { return m_queuedCount > 0 || m_stopRequested.load(std::memory_order_acquire); });
                if (m_queuedCount == 0 && m_stopRequested.load(std::memory_order_acquire))
                    break;

                std::swap(localSlot, m_slots[m_readIdx]);
                m_slots[m_readIdx].ready = false;
                m_readIdx = (m_readIdx + 1u) % kVideoQueueSlots;
                --m_queuedCount;
            }

            if (av_frame_make_writable(m_impl->yuvFrame) < 0)
                continue;

            // 按输入帧尺寸懒缓存 SwsContext（RGBA -> YUV420P），仅在后台线程执行
            if (m_impl->swsCtx == nullptr || m_impl->swsSrcW != localSlot.width || m_impl->swsSrcH != localSlot.height)
            {
                const int swsFlags = (localSlot.width == m_impl->width && localSlot.height == m_impl->height)
                                         ? SWS_POINT
                                         : SWS_FAST_BILINEAR;
                m_impl->swsCtx = sws_getCachedContext(
                    m_impl->swsCtx,
                    localSlot.width, localSlot.height, AV_PIX_FMT_RGBA,
                    m_impl->width, m_impl->height, m_impl->videoCodecCtx->pix_fmt,
                    swsFlags, nullptr, nullptr, nullptr);
                m_impl->swsSrcW = localSlot.width;
                m_impl->swsSrcH = localSlot.height;
            }

            if (m_impl->swsCtx == nullptr)
                continue;

            const uint8_t *srcSlice[4] = {localSlot.rgba.data(), nullptr, nullptr, nullptr};
            const int srcStride[4] = {localSlot.width * 4, 0, 0, 0};
            sws_scale(m_impl->swsCtx, srcSlice, srcStride, 0, localSlot.height,
                      m_impl->yuvFrame->data, m_impl->yuvFrame->linesize);

            m_impl->yuvFrame->pts = localSlot.pts;
            if (avcodec_send_frame(m_impl->videoCodecCtx, m_impl->yuvFrame) >= 0)
                drainVideoPackets();
        }

        // 冲刷编码器缓冲并写入容器尾
        if (m_impl->videoCodecCtx != nullptr)
        {
            avcodec_send_frame(m_impl->videoCodecCtx, nullptr);
            drainVideoPackets();
        }
        if (m_impl->fmtCtx != nullptr)
        {
            std::lock_guard<std::mutex> muxLock(m_impl->muxMutex);
            av_write_trailer(m_impl->fmtCtx);
        }
#endif
    }

    void Ps2Recorder::stop()
    {
        if (!m_running.exchange(false, std::memory_order_acq_rel))
            return;

        m_stopRequested.store(true, std::memory_order_release);
        m_queueCv.notify_all();
        if (m_worker.joinable())
            m_worker.join();
#if PS2X_HAS_FFMPEG
        m_impl->cleanup();
#endif
    }

    bool Ps2Recorder::saveScreenshotRgba(const std::string &filePath,
                                         const uint8_t *rgba, int width, int height, int strideBytes)
    {
        if (filePath.empty() || rgba == nullptr || width <= 0 || height <= 0)
            return false;

        std::error_code ec;
        const auto parentDir = std::filesystem::path(filePath).parent_path();
        if (!parentDir.empty())
            std::filesystem::create_directories(parentDir, ec);

#if PS2X_HAS_FFMPEG
        // 优先使用 FFmpeg 内置 LGPL PNG 编码器写无损 PNG
        const AVCodec *pngCodec = avcodec_find_encoder(AV_CODEC_ID_PNG);
        if (pngCodec != nullptr)
        {
            AVCodecContext *ctx = avcodec_alloc_context3(pngCodec);
            AVFrame *frame = av_frame_alloc();
            AVPacket *pkt = av_packet_alloc();
            bool ok = false;
            if (ctx != nullptr && frame != nullptr && pkt != nullptr)
            {
                ctx->width = width;
                ctx->height = height;
                ctx->pix_fmt = AV_PIX_FMT_RGBA;
                ctx->time_base = AVRational{1, 25};
                if (avcodec_open2(ctx, pngCodec, nullptr) >= 0)
                {
                    frame->format = AV_PIX_FMT_RGBA;
                    frame->width = width;
                    frame->height = height;
                    if (av_frame_get_buffer(frame, 32) >= 0)
                    {
                        for (int y = 0; y < height; ++y)
                            std::memcpy(frame->data[0] + static_cast<size_t>(y) * static_cast<size_t>(frame->linesize[0]),
                                        rgba + static_cast<size_t>(y) * static_cast<size_t>(strideBytes),
                                        static_cast<size_t>(width) * 4u);
                        if (avcodec_send_frame(ctx, frame) >= 0 && avcodec_receive_packet(ctx, pkt) == 0)
                        {
                            std::ofstream ofs(filePath, std::ios::binary);
                            if (ofs)
                            {
                                ofs.write(reinterpret_cast<const char *>(pkt->data), pkt->size);
                                ok = ofs.good();
                            }
                        }
                    }
                }
            }
            if (pkt != nullptr)
                av_packet_free(&pkt);
            if (frame != nullptr)
                av_frame_free(&frame);
            if (ctx != nullptr)
                avcodec_free_context(&ctx);
            if (ok)
                return true;
        }
#endif
        // 无 FFmpeg 或 PNG 编码失败时自动回退无依赖 BMP
        const std::string bmpPath = std::filesystem::path(filePath).replace_extension(".bmp").string();
        return writeBmp24(bmpPath, rgba, width, height, strideBytes);
    }

    RecorderStats Ps2Recorder::stats() const
    {
        RecorderStats s;
        s.encodedVideoFrames = m_encodedVideoFrames.load(std::memory_order_relaxed);
        s.droppedVideoFrames = m_droppedVideoFrames.load(std::memory_order_relaxed);
        s.encodedAudioFrames = m_encodedAudioFrames.load(std::memory_order_relaxed);
        s.active = m_running.load(std::memory_order_acquire);
        s.activeCodec = m_impl->activeCodec;
        s.outputPath = m_impl->outputPath;
        return s;
    }
}