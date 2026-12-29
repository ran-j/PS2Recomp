#pragma once

#include <chrono>
#include <string>
#include <vector>

class PS2Runtime;

// Modules named here load onto an emulated IOP with an SPU2 instead of being
// stubbed: the game's RPCs run their real code, and what the SPU2 mixes plays
// on the host audio device.
namespace ps2_native_iop
{
    // File names as the game loads them, for example "LIBSD.IRX". Call this
    // before the game starts.
    void setModules(PS2Runtime &runtime, std::vector<std::string> names);
    // 0 mutes the output. The IOP keeps running in step with the device either
    // way, since games wait on their sound driver. Any thread.
    void setVolume(float volume);
    // Stops the device, and with it the IOP that runs in step with it, for a
    // host pause; sound picks up where it left off. Any thread.
    void setPaused(bool paused);

    // Called by the runtime; the stream starts with the first native module.
    void startAudio(PS2Runtime &runtime);
    void stopAudio();
    // Called once per guest field. Without an audio device, or with
    // PS2X_AUDIO_CLOCK=guest, this is what runs the IOP: silently, but in step
    // with the guest, so a run repeats exactly and unpaced ones go fast.
    void advanceField();
    // The clock sound plays by: the host's, or those fields.
    std::chrono::steady_clock::time_point playbackTime();
}
