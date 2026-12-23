#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace ps2x::vif1
{

// Exact hardware FLUSH command distinction (policy E.11):
// - FLUSHE (0x10): wait VU1 microprogram idle only; do NOT wait GIF PATH1/2/3.
// - FLUSH  (0x11): wait VU1 idle + GIF PATH1/PATH2; do NOT wait PATH3 (except E-bit XGKICK).
// - FLUSHA (0x13): wait VU1 idle + GIF PATH1/PATH2 + GIF PATH3.
enum class Vif1FlushKind : uint8_t
{
    FlushE = 0x10u,
    Flush = 0x11u,
    FlushA = 0x13u,
};

struct Vif1FlushWaitSpec
{
    bool waitVu1 = true;
    bool waitPath1And2 = false;
    bool waitPath3 = false;
};

inline constexpr Vif1FlushWaitSpec ResolveVif1FlushWaitSpec(Vif1FlushKind kind) noexcept
{
    switch (kind)
    {
    case Vif1FlushKind::FlushE:
        return Vif1FlushWaitSpec{true, false, false};
    case Vif1FlushKind::Flush:
        return Vif1FlushWaitSpec{true, true, false};
    case Vif1FlushKind::FlushA:
        return Vif1FlushWaitSpec{true, true, true};
    default:
        return Vif1FlushWaitSpec{true, false, false};
    }
}

// Strict DIRECT / DIRECTHL pending-image accounting (R2-36..42, E.11):
// - NEVER called outside DIRECT / DIRECTHL opcodes.
// - Non-DIRECT opcodes (UNPACK / MSCAL / FLUSH / NOP) between two DIRECT packets
//   execute normally without ever being swallowed as image payload.
struct Vif1Path2ImageDebt
{
    uint32_t pendingQwc = 0u;

    void Reset() noexcept
    {
        pendingQwc = 0u;
    }

    // Consumes continuation qwords ONLY from inside a DIRECT / DIRECTHL payload.
    // Returns the number of qwords from this DIRECT packet that belong to the pending IMAGE transfer.
    uint32_t ConsumeContinuationInDirect(uint32_t directPacketQwc) noexcept
    {
        if (pendingQwc == 0u || directPacketQwc == 0u)
            return 0u;
        const uint32_t chunkQw = std::min<uint32_t>(pendingQwc, directPacketQwc);
        pendingQwc -= chunkQw;
        return chunkQw;
    }

    // Records remaining IMAGE qwords when a GIF IMAGE tag inside DIRECT spans across packets.
    void RecordRemainingImageQwc(uint32_t remainingQwc) noexcept
    {
        pendingQwc = remainingQwc;
    }
};

// Standalone VIF1 event ring toggle (R2-41):
// Controlled ONLY by PS2X_VIF1_TRACE_RING (default OFF) and NEVER OR'd into s_vuAnyProbe.
struct Vif1TraceEvent
{
    uint32_t seq = 0u;
    uint32_t pos = 0u;
    uint32_t opcode = 0u;
    uint32_t qwc = 0u;
    uint32_t pendingImageQwc = 0u;
};

class Vif1IsolatedTraceRing
{
public:
    static constexpr uint32_t kCapacity = 1024u; // power of two

    void ConfigureFromEnvOnce() noexcept
    {
        const char *raw = std::getenv("PS2X_VIF1_TRACE_RING");
        enabled_ = (raw != nullptr) &&
                   (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "true") == 0 ||
                    std::strcmp(raw, "TRUE") == 0);
        writeSeq_.store(0u, std::memory_order_relaxed);
    }

    bool IsEnabled() const noexcept { return enabled_; }

    inline void Record(uint32_t pos, uint32_t opcode, uint32_t qwc, uint32_t pendingImg) noexcept
    {
        if (!enabled_)
            return;
        const uint32_t seq = writeSeq_.fetch_add(1u, std::memory_order_relaxed);
        ring_[seq & (kCapacity - 1u)] = Vif1TraceEvent{seq, pos, opcode, qwc, pendingImg};
    }

private:
    bool enabled_ = false;
    std::atomic<uint32_t> writeSeq_{0u};
    std::array<Vif1TraceEvent, kCapacity> ring_{};
};

} // namespace ps2x::vif1