#include "runtime/ps2_ffmpeg_config.h"

#include <algorithm>
#include <cstdlib>
#include <mutex>

#if PS2X_HAS_FFMPEG
extern "C"
{
#include <libavcodec/version_major.h>
#include <libavformat/version_major.h>
#include <libavutil/version.h>
#include <libswresample/version_major.h>
#include <libswscale/version_major.h>
}
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace ps2x
{
    namespace
    {
        std::mutex g_cfgMutex;
        FfmpegRuntimeConfig g_cfg{};
        bool g_cfgLoaded = false;
        std::optional<FfmpegDllProbeResult> g_probeOverride;

        std::string readEnvString(const char *name)
        {
            std::string out;
#ifdef _WIN32
            char *buf = nullptr;
            size_t len = 0;
            if (_dupenv_s(&buf, &len, name) == 0 && buf != nullptr)
            {
                out.assign(buf);
                std::free(buf);
            }
#else
            if (const char *v = std::getenv(name); v != nullptr)
            {
                out.assign(v);
            }
#endif
            return out;
        }

        bool parseEnvBool(const char *name, bool defaultVal = false)
        {
            const std::string v = readEnvString(name);
            if (v.empty())
            {
                return defaultVal;
            }
            return v == "1" || v == "true" || v == "TRUE" || v == "on" || v == "ON";
        }

        int64_t parseEnvInt64(const char *name, int64_t defaultVal, int64_t minVal, int64_t maxVal)
        {
            const std::string v = readEnvString(name);
            if (v.empty())
            {
                return defaultVal;
            }
            char *end = nullptr;
            const long long parsed = std::strtoll(v.c_str(), &end, 10);
            if (end == v.c_str())
            {
                return defaultVal;
            }
            return std::clamp<int64_t>(static_cast<int64_t>(parsed), minVal, maxVal);
        }

        bool isForceMissingDll(const std::string &forceMissingCsv, const char *libName)
        {
            if (forceMissingCsv.empty())
            {
                return false;
            }
            if (forceMissingCsv == "all" || forceMissingCsv == "1")
            {
                return true;
            }
            return forceMissingCsv.find(libName) != std::string::npos;
        }

        bool probeSingleDll(const char *baseName, int majorVersion, const std::string &forceMissingCsv)
        {
            if (isForceMissingDll(forceMissingCsv, baseName))
            {
                return false;
            }
#if !PS2X_HAS_FFMPEG
            (void)majorVersion;
            return false;
#elif defined(_WIN32)
            std::string versioned = std::string(baseName) + "-" + std::to_string(majorVersion) + ".dll";
            std::string plain = std::string(baseName) + ".dll";
            const char *candidates[2] = {versioned.c_str(), plain.c_str()};
            for (const char *name : candidates)
            {
                if (GetModuleHandleA(name) != nullptr)
                {
                    return true;
                }
                HMODULE h = LoadLibraryExA(name, nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
                if (h != nullptr)
                {
                    FreeLibrary(h);
                    return true;
                }
            }
            return false;
#else
            (void)majorVersion;
            return true;
#endif
        }

        FfmpegDllProbeResult runDllProbeLocked()
        {
            if (g_probeOverride.has_value())
            {
                return *g_probeOverride;
            }
            FfmpegDllProbeResult r{};
            r.compiledWithFfmpeg = (PS2X_HAS_FFMPEG != 0);
            if (!r.compiledWithFfmpeg)
            {
                return r;
            }
            const std::string forceMissing = readEnvString("PS2X_FFMPEG_FORCE_MISSING_DLL");
#if PS2X_HAS_FFMPEG
            r.avcodec = probeSingleDll("avcodec", LIBAVCODEC_VERSION_MAJOR, forceMissing);
            r.avformat = probeSingleDll("avformat", LIBAVFORMAT_VERSION_MAJOR, forceMissing);
            r.avutil = probeSingleDll("avutil", LIBAVUTIL_VERSION_MAJOR, forceMissing);
            r.swscale = probeSingleDll("swscale", LIBSWSCALE_VERSION_MAJOR, forceMissing);
            r.swresample = probeSingleDll("swresample", LIBSWRESAMPLE_VERSION_MAJOR, forceMissing);
#else
            (void)forceMissing;
#endif
            return r;
        }

        FfmpegRuntimeConfig buildConfigLocked()
        {
            FfmpegRuntimeConfig cfg{};
            cfg.dllProbe = runDllProbeLocked();

            cfg.ipuFfmpegDecode = cfg.dllProbe.hasCoreIpu() && parseEnvBool("PS2X_IPU_FFMPEG_DECODE", false);
            cfg.ipuFfmpegAbVerify = cfg.ipuFfmpegDecode && parseEnvBool("PS2X_IPU_FFMPEG_AB_VERIFY", false);

            cfg.mpegZeroCopy = cfg.dllProbe.hasCoreVideo() && parseEnvBool("PS2X_MPEG_ZERO_COPY", false);
            cfg.mpegAbVerify = cfg.mpegZeroCopy && parseEnvBool("PS2X_MPEG_AB_VERIFY", false);
            cfg.mpegPoolCapacity = static_cast<size_t>(
                parseEnvInt64("PS2X_MPEG_POOL_CAPACITY", 4, 2, 8));
            cfg.mpegPerfLog = parseEnvBool("PS2X_MPEG_PERF_LOG", false);

            cfg.audioSwrResample = cfg.dllProbe.hasCoreAudio() && parseEnvBool("PS2X_AUDIO_SWR_RESAMPLE", false);
            cfg.audioSwrAbVerify = cfg.audioSwrResample && parseEnvBool("PS2X_AUDIO_SWR_AB_VERIFY", false);
            cfg.audioHostSampleRate = static_cast<uint32_t>(parseEnvInt64("PS2X_AUDIO_HOST_RATE", 0, 0, 192000));

            const std::string recEnv = readEnvString("PS2X_RECORD_MP4");
            if (cfg.dllProbe.hasCoreRecord() && !recEnv.empty() && recEnv != "0" && recEnv != "false")
            {
                cfg.recordEnabled = true;
                cfg.recordPath = (recEnv == "1" || recEnv == "true" || recEnv == "on") ? std::string{} : recEnv;
            }
            cfg.recordBitrate = parseEnvInt64("PS2X_RECORD_BITRATE", 4000000, 250000, 50000000);
            cfg.recordThreads = static_cast<int>(parseEnvInt64("PS2X_RECORD_THREADS", 1, 1, 2));

            const std::string shotDir = readEnvString("PS2X_SCREENSHOT_DIR");
            cfg.screenshotDir = (!shotDir.empty() && shotDir != "0") ? shotDir : "captures";
            return cfg;
        }
    }

    const FfmpegRuntimeConfig &getFfmpegRuntimeConfig()
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        if (!g_cfgLoaded)
        {
            g_cfg = buildConfigLocked();
            g_cfgLoaded = true;
        }
        return g_cfg;
    }

    void reloadFfmpegRuntimeConfig()
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        g_cfg = buildConfigLocked();
        g_cfgLoaded = true;
    }

    void setFfmpegRuntimeProbeOverrideForTesting(std::optional<FfmpegDllProbeResult> overrideResult)
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        g_probeOverride = overrideResult;
        g_cfg = buildConfigLocked();
        g_cfgLoaded = true;
    }
}