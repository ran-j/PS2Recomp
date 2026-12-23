#include "runtime/ps2_ipu_ffmpeg.h"
#include "runtime/ps2_ffmpeg_config.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>

#if PS2X_HAS_FFMPEG
extern "C"
{
#include <libswscale/swscale.h>
}
#endif

namespace ps2x
{
    struct Ps2IpuFfmpegAccel::Impl
    {
#if PS2X_HAS_FFMPEG
        SwsContext *swsMbRgba = nullptr;
        bool initFailed = false;
#endif
        ~Impl()
        {
#if PS2X_HAS_FFMPEG
            if (swsMbRgba != nullptr)
            {
                sws_freeContext(swsMbRgba);
                swsMbRgba = nullptr;
            }
#endif
        }
    };

    Ps2IpuFfmpegAccel::Ps2IpuFfmpegAccel()
        : m_impl(std::make_unique<Impl>())
    {
    }

    Ps2IpuFfmpegAccel::~Ps2IpuFfmpegAccel() = default;

    void Ps2IpuFfmpegAccel::resetStats()
    {
        m_stats = IpuFfmpegStats{};
    }

    bool Ps2IpuFfmpegAccel::convertMacroblockRgba32(const uint8_t *luma, const uint8_t *cb, const uint8_t *cr,
                                                    uint8_t *outRgba)
    {
#if !PS2X_HAS_FFMPEG
        (void)luma;
        (void)cb;
        (void)cr;
        (void)outRgba;
        ++m_stats.cscFallbackCalls;
        return false;
#else
        if (!getFfmpegRuntimeConfig().ipuFfmpegDecode || m_impl->initFailed)
        {
            ++m_stats.cscFallbackCalls;
            return false;
        }

        // 懒初始化并复用 16x16 YUV420P -> RGBA 的 SwsContext，避免每宏块重复建表
        if (m_impl->swsMbRgba == nullptr)
        {
            m_impl->swsMbRgba = sws_getContext(
                16, 16, AV_PIX_FMT_YUV420P,
                16, 16, AV_PIX_FMT_RGBA,
                SWS_POINT, nullptr, nullptr, nullptr);
            if (m_impl->swsMbRgba == nullptr)
            {
                m_impl->initFailed = true;
                ++m_stats.cscFallbackCalls;
                return false;
            }

            // 设置 ITU-R BT.601 Studio Range（16..235）系数，与 PS2 IPU 硬件公式对齐
            const int *invTable = sws_getCoefficients(SWS_CS_ITU601);
            const int *table = sws_getCoefficients(SWS_CS_ITU601);
            sws_setColorspaceDetails(m_impl->swsMbRgba, invTable, 0, table, 1, 0, 1 << 16, 1 << 16);
        }

        const uint8_t *srcSlice[4] = {luma, cb, cr, nullptr};
        const int srcStride[4] = {16, 8, 8, 0};
        uint8_t *dstSlice[4] = {outRgba, nullptr, nullptr, nullptr};
        const int dstStride[4] = {16 * 4, 0, 0, 0};

        const int outHeight = sws_scale(m_impl->swsMbRgba, srcSlice, srcStride, 0, 16, dstSlice, dstStride);
        if (outHeight != 16)
        {
            ++m_stats.cscFallbackCalls;
            return false;
        }

        // PS2 IPU 在无 TH0/TH1 阈值命中时固定输出 Alpha = 0x80（swscale 默认输出 0xFF）
        for (int i = 0; i < 256; ++i)
            outRgba[i * 4 + 3] = 0x80u;

        ++m_stats.cscFastCalls;
        return true;
#endif
    }

    bool Ps2IpuFfmpegAccel::verifyMacroblockAb(const uint8_t *handwrittenRgba, const uint8_t *ffmpegRgba,
                                               uint8_t maxAllowedDiff)
    {
        ++m_stats.abChecks;
        uint8_t maxDiff = 0;
        for (size_t i = 0; i < 1024u; ++i)
        {
            const int diff = std::abs(static_cast<int>(handwrittenRgba[i]) - static_cast<int>(ffmpegRgba[i]));
            if (diff > maxDiff)
                maxDiff = static_cast<uint8_t>(diff);
        }
        if (maxDiff > m_stats.maxChannelDiffSeen)
            m_stats.maxChannelDiffSeen = maxDiff;

        if (maxDiff > maxAllowedDiff)
        {
            ++m_stats.abMismatchFallbacks;
            if (m_stats.abMismatchFallbacks <= 8)
            {
                std::cerr << "[IPU][A/B] FFmpeg 宏块色彩误差超限 (maxDiff=" << static_cast<int>(maxDiff)
                          << " > " << static_cast<int>(maxAllowedDiff) << ")，已回退手写输出" << std::endl;
            }
            return false;
        }
        return true;
    }
}