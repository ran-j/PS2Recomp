#include "runtime/ps2_native_iop.h"

#include "ps2_iop_transport.h"
#include "raylib.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string_view>

namespace ps2_native_iop
{
    namespace
    {
        // raylib's stream callback carries no user pointer.
        std::atomic<ps2x::iop::NativeIop *> g_source{nullptr};
        // The stream starts on the guest's thread while a host menu may set
        // volume or pause from its own.
        std::mutex g_streamMutex;
        AudioStream g_stream{};
        bool g_streaming = false;
        float g_volume = 1.0f;
        bool g_paused = false;
        // Set when guest fields drive the IOP instead of a stream.
        std::atomic<bool> g_fieldClock{false};
        std::atomic<uint64_t> g_fieldFrames{0u};
        constexpr unsigned int kFramesPerField = 800u; // 48 kHz over a 16.667 ms field

        // PS2X_AUDIO_DUMP=file keeps a copy of everything played, as raw
        // 48 kHz stereo s16, to compare against a reference offline.
        void dumpFrames(const void *buffer, unsigned int frames)
        {
            static FILE *dump = [] {
                const char *path = std::getenv("PS2X_AUDIO_DUMP");
                return path && *path ? std::fopen(path, "wb") : nullptr;
            }();
            if (dump)
                std::fwrite(buffer, 4u, frames, dump);
        }

        void fill(void *buffer, unsigned int frames)
        {
            if (ps2x::iop::NativeIop *source = g_source.load(std::memory_order_acquire))
                source->render(static_cast<int16_t *>(buffer), frames);
            dumpFrames(buffer, frames);
        }

        bool fieldClockRequested()
        {
            const char *value = std::getenv("PS2X_AUDIO_CLOCK");
            return value != nullptr && std::string_view(value) == "guest";
        }

        void runFromFields(ps2x::iop::NativeIop *native)
        {
            g_source.store(native, std::memory_order_release);
            g_fieldClock.store(true, std::memory_order_release);
        }
    }

    void setModules(PS2Runtime &runtime, std::vector<std::string> names)
    {
        if (ps2x::iop::NativeIop *native = PS2IopTransport::native(&runtime))
            native->setModules(std::move(names));
    }

    void setVolume(float volume)
    {
        std::lock_guard lock(g_streamMutex);
        g_volume = volume;
#if !defined(PLATFORM_VITA)
        if (g_streaming)
            SetAudioStreamVolume(g_stream, g_volume);
#endif
    }

    void setPaused(bool paused)
    {
        std::lock_guard lock(g_streamMutex);
        if (g_paused == paused)
            return;
        g_paused = paused;
#if !defined(PLATFORM_VITA)
        if (!g_streaming)
            return;
        if (paused)
            PauseAudioStream(g_stream);
        else
            ResumeAudioStream(g_stream);
#endif
    }

    void startAudio(PS2Runtime &runtime)
    {
#if !defined(PLATFORM_VITA)
        std::lock_guard lock(g_streamMutex);
        ps2x::iop::NativeIop *native = PS2IopTransport::native(&runtime);
        if (g_streaming || !native || g_fieldClock.load(std::memory_order_relaxed))
            return;
        if (fieldClockRequested() || !IsAudioDeviceReady())
        {
            runFromFields(native);
            return;
        }
        // 1024 frames is about 21 ms, and the IOP renders a buffer in well under that.
        SetAudioStreamBufferSizeDefault(1024);
        g_stream = LoadAudioStream(48000u, 16u, 2u);
        if (!IsAudioStreamValid(g_stream))
        {
            std::cerr << "[iop] could not open an audio stream; the native IOP runs silently" << std::endl;
            runFromFields(native);
            return;
        }
        g_source.store(native, std::memory_order_release);
        SetAudioStreamCallback(g_stream, &fill);
        SetAudioStreamVolume(g_stream, g_volume);
        PlayAudioStream(g_stream);
        if (g_paused)
            PauseAudioStream(g_stream);
        g_streaming = true;
#else
        (void)runtime;
#endif
    }

    void stopAudio()
    {
#if !defined(PLATFORM_VITA)
        std::lock_guard lock(g_streamMutex);
        if (g_fieldClock.exchange(false, std::memory_order_acq_rel))
            g_source.store(nullptr, std::memory_order_release);
        if (!g_streaming)
            return;
        // Unloading takes the mixer lock, so no callback is running after it.
        UnloadAudioStream(g_stream);
        g_source.store(nullptr, std::memory_order_release);
        g_streaming = false;
#endif
    }

    void advanceField()
    {
        if (!g_fieldClock.load(std::memory_order_acquire))
            return;
        if (ps2x::iop::NativeIop *source = g_source.load(std::memory_order_acquire))
        {
            int16_t frames[kFramesPerField * 2u];
            source->renderOffline(frames, kFramesPerField);
            dumpFrames(frames, kFramesPerField);
            g_fieldFrames.fetch_add(kFramesPerField, std::memory_order_relaxed);
        }
    }

    std::chrono::steady_clock::time_point playbackTime()
    {
        using std::chrono::steady_clock;
        if (!g_fieldClock.load(std::memory_order_acquire))
            return steady_clock::now();
        const std::chrono::duration<uint64_t, std::ratio<1, 48000>> played(g_fieldFrames.load(std::memory_order_relaxed));
        return steady_clock::time_point(std::chrono::duration_cast<steady_clock::duration>(played));
    }
}
