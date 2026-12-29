#include "ps2_vu1_scheduled.h"

#include <algorithm>
#include <memory>
#include <utility>

#if PS2_VU_SCHEDULED
namespace ps2_vu_program
{
namespace
{
#ifdef PS2X_VU_PROGRAM_STATES_INCLUDE
#include PS2X_VU_PROGRAM_STATES_INCLUDE
#else
constexpr InFlight kInFlight[] = {{InFlight::Vf, 0u, 0u, 0u}};
constexpr uint16_t kInFlightFirst[] = {0u, 0u};
constexpr bool kStatusRead = true;
#endif

bool g_statusRead = kStatusRead;

// The host FPU's rounding and denormal controls.
#if defined(__aarch64__)
using FloatMode = uint64_t;
constexpr FloatMode kTowardZero = 3ull << 22u, kFlush = 1ull << 24u;
PS2_VU_FORCE_INLINE FloatMode floatMode()
{
    FloatMode mode;
    __asm__ volatile("mrs %0, fpcr" : "=r"(mode));
    return mode;
}
PS2_VU_FORCE_INLINE void setFloatMode(FloatMode mode)
{
    __asm__ volatile("msr fpcr, %0" : : "r"(mode));
}
#else
using FloatMode = unsigned int;
constexpr FloatMode kTowardZero = 0x6000u, kFlush = 0x8040u; // FTZ and DAZ
PS2_VU_FORCE_INLINE FloatMode floatMode() { return _mm_getcsr(); }
PS2_VU_FORCE_INLINE void setFloatMode(FloatMode mode) { _mm_setcsr(mode); }
#endif

// Compilers do not know that floating-point operations depend on the mode, and
// move them across a switch. So arithmetic under a mode, and anything that
// switches it for a caller with arithmetic of its own, must not be inlined.
class ScopedFloatMode
{
public:
    explicit ScopedFloatMode(bool flush) : m_previous(floatMode())
    {
        setFloatMode(((m_previous & ~kFlush) | kTowardZero) | (flush ? kFlush : 0u));
    }
    ~ScopedFloatMode() { setFloatMode(m_previous); }
    ScopedFloatMode(const ScopedFloatMode &) = delete;
    ScopedFloatMode &operator=(const ScopedFloatMode &) = delete;

private:
    FloatMode m_previous;
};

// Bytes the GIF takes from a packet, every tag up to one with EOP. Zero for a
// packet the interpreter would stop at, or one longer than VU memory.
uint32_t packetSize(const uint8_t *data, uint32_t address)
{
    uint32_t offset = 0u;
    while (offset < PS2_VU1_DATA_SIZE)
    {
        uint64_t tag;
        std::memcpy(&tag, data + ((address + offset) & (PS2_VU1_DATA_SIZE - 1u)), sizeof(tag));
        const uint32_t loops = static_cast<uint32_t>(tag & 0x7FFFu);
        const uint32_t named = static_cast<uint32_t>(tag >> 60u);
        const uint32_t registers = named != 0u ? named : 16u;
        const uint32_t format = static_cast<uint32_t>(tag >> 58u) & 3u;
        if (format == 3u)
            return 0u;
        offset += 16u + (format == 0u   ? loops * registers * 16u
                         : format == 1u ? ((loops * registers + 1u) & ~1u) * 8u
                                        : loops * 16u);
        if (offset > PS2_VU1_DATA_SIZE)
            return 0u;
        if ((tag & 0x8000u) != 0u)
            return offset;
    }
    return 0u;
}

PS2_VU_NOINLINE void computeFlags(uint32_t upper, const UpperInputs &inputs, UpperSink &sink)
{
    ps2_vu_detail::upper::computeUpper(upper, inputs, sink);
}

// The full arithmetic behind an FMAC instruction's flags; false if none has run.
bool exactFlags(const FlagSource &source, UpperSink &sink)
{
    if (source.upper == 0u)
        return false;
    float fs[4], ft[4], acc[4];
    simd::store(fs, source.fs);
    simd::store(ft, source.ft);
    simd::store(acc, source.acc);
    const ScopedFloatMode mode(false);
    computeFlags(source.upper, UpperInputs{fs, ft, acc, ft[0], ft[0]}, sink);
    return sink.hasFmac;
}

void landFlags(VU1State &state, const UpperSink &flags)
{
    state.mac = flags.mac;
    state.status = (state.status & 0xFF0u) | (flags.status & 0xFu);
}

PS2_VU_NOINLINE float efu(uint32_t lower, const float *source)
{
    using ps2_vu_detail::upper::normalizeOperand;
    uint32_t ignored = 0u;
    return ps2_vu_detail::upper::normalizeResult(
        efuValue((lower & 3u) | ((lower >> 4u) & 0x7Cu), normalizeOperand(source[0]), normalizeOperand(source[1]),
                 normalizeOperand(source[2]), normalizeOperand(source[3]),
                 normalizeOperand(source[(lower >> 21u) & 3u])),
        ignored);
}

PS2_VU_NOINLINE void send(PS2Memory &memory, const uint8_t *packet, uint32_t size)
{
    memory.submitGifPacket(GifPathId::Path1, packet, size);
}

ScheduledRun::Overwrite *overwriteLog()
{
    // Left uninitialized, so the pages stay untouched until a store needs them.
    thread_local std::unique_ptr<ScheduledRun::Overwrite[]> log;
    if (!log)
        log.reset(new ScheduledRun::Overwrite[kMaxBudget]);
    return log.get();
}

// Whether XGKICK had already read the bytes a store replaced.
bool beforeStore(const ScheduledRun &run, const ScheduledRun::Overwrite &entry)
{
    // Quadword k leaves at kickIssue + 1 + 2k and sees the stores issued before that cycle.
    const uint32_t quadword = ((entry.address - run.kickAddress) & (PS2_VU1_DATA_SIZE - 1u)) / 16u;
    return entry.cycle > run.kickIssue + 2u * quadword;
}

// Exchange memory and the log for those stores. Newest first puts the old
// contents back into memory, oldest first undoes that.
void exchangeOverwritten(ScheduledRun &run, bool newestFirst)
{
    for (uint32_t index = 0u; index < run.overwritten; ++index)
    {
        ScheduledRun::Overwrite &entry = run.overwrites[newestFirst ? run.overwritten - 1u - index : index];
        if (beforeStore(run, entry))
            std::swap_ranges(entry.old, entry.old + sizeof(entry.old), run.data + entry.address);
    }
}

// Give the interpreter the state it would have reached at pc itself.
void handBack(ScheduledRun &run, uint32_t pc, uint32_t stateIndex)
{
    VU1Interpreter &vu = run.vu;
    VU1State &state = run.state;
    const uint32_t now = static_cast<uint32_t>(run.time);
    const uint64_t cycle = run.base + now;
    const InFlight *const first = kInFlight + kInFlightFirst[stateIndex];
    const InFlight *const last = kInFlight + kInFlightFirst[stateIndex + 1u];

    uint32_t clipBits = 0u, fmacs = 0u;
    for (const InFlight *item = first; item != last; ++item)
    {
        clipBits += item->kind == InFlight::Clip ? item->what : 0u;
        fmacs += item->kind == InFlight::Mac ? 1u : 0u;
    }
    state.pc = pc;
    state.clip = static_cast<uint32_t>(run.clip >> clipBits) & 0xFFFFFFu;

    // The FMAC flags already in force, and those that land later.
    const auto passFlags = [&](const FlagSource &source, uint32_t cycles)
    {
        UpperSink flags;
        if (!exactFlags(source, flags))
            return;
        if (cycles != 0u)
            Access::pendFlags(vu, cycle + cycles - 4u, flags.mac, flags.status, flags.sticky, 0u, 3u);
        else
            landFlags(state, flags);
    };
    if (fmacs == 0u)
        passFlags(run.flags[0], 0u);

    uint32_t results = 0u;
    uint8_t backupReg = 0u;
    for (const InFlight *item = first; item != last; ++item)
    {
        const uint64_t ready = cycle + item->cycles;
        switch (item->kind)
        {
        case InFlight::Vf:
            Access::pendVf(vu, item->what, item->lanes, ready);
            break;
        case InFlight::Vi:
            Access::pendVi(vu, item->what, ready);
            break;
        case InFlight::Clip:
            clipBits -= item->what;
            Access::pendFlags(vu, ready - 4u, 0u, 0u, 0u, static_cast<uint32_t>(run.clip >> clipBits) & 0xFFFFFFu, 8u);
            break;
        case InFlight::Mac: // the oldest first
            passFlags(run.flags[--fmacs], item->cycles);
            break;
        case InFlight::Q:
            Access::fdiv(vu) = {ready, simd::component<0>(run.pendingQ), run.pendingDi, true};
            break;
        case InFlight::P:
            Access::efu(vu)[results] = {ready, simd::component<0>(results == 0u ? run.pendingP0 : run.pendingP1), 0u, true};
            ++results;
            break;
        case InFlight::Efu:
            Access::setEfuResourceReady(vu, ready);
            break;
        case InFlight::Backup:
            backupReg = item->what;
            break;
        }
    }

    if (run.kickSize != 0u)
    {
        if (run.kickIssue + run.kickSize / 8u - 1u <= now)
            run.finishKick();
        else
        {
            exchangeOverwritten(run, true);
            Access::resumeXgkick(vu, run.kickAddress / 16u, run.base + run.kickIssue, cycle);
            exchangeOverwritten(run, false);
        }
    }
    Access::finish(vu, cycle, static_cast<uint32_t>(run.clip) & 0xFFFFFFu, backupReg,
                   scheduled::integer(run.backup), run.time >> 32u);
}

void end(ScheduledRun &run, uint32_t pc, uint32_t stateIndex)
{
    uint32_t cycle = static_cast<uint32_t>(run.time);
    if (run.kickSize != 0u)
        cycle = std::max(cycle, run.finishKick());
    UpperSink flags;
    if (exactFlags(run.flags[0], flags))
        landFlags(run.state, flags);
    run.state.pc = pc;
    run.state.clip = static_cast<uint32_t>(run.clip) & 0xFFFFFFu;
    // The state names nothing but the register the last pair wrote, if a branch could tell.
    const bool backup = kInFlightFirst[stateIndex] != kInFlightFirst[stateIndex + 1u];
    Access::finish(run.vu, run.base + cycle, run.state.clip, backup ? kInFlight[kInFlightFirst[stateIndex]].what : 0u,
                   scheduled::integer(run.backup), run.time >> 32u);
}
}

ScheduledRun::ScheduledRun(VU1Interpreter &interpreter, uint64_t budgetEnd)
    : vu(interpreter), state(Access::state(interpreter)), data(Access::data(interpreter)),
      code(Access::code(interpreter)), base(Access::cycle(interpreter)),
      budget(static_cast<uint32_t>(std::min<uint64_t>(budgetEnd - base, kMaxBudget))), clip(state.clip & 0xFFFFFFu),
      pendingQ(simd::splat(0.0f)), pendingP0(simd::splat(0.0f)), pendingP1(simd::splat(0.0f)),
      overwrites(overwriteLog())
{
}

PS2_VU_NOINLINE uint32_t ScheduledRun::awaitPath1(uint32_t cycle, uint32_t qword)
{
    uint32_t waited = 0u;
    if (kickSize != 0u)
    {
        const uint32_t free = finishKick();
        waited = free > cycle ? free - cycle : 0u;
    }
    nextKickSize = packetSize(data, (qword & 0x3FFu) * 16u);
    if (nextKickSize == 0u)
        limit = 0u;
    return waited;
}

PS2_VU_NOINLINE uint32_t ScheduledRun::finishKick()
{
    const uint8_t *packet = data + kickAddress;
    uint32_t size = kickSize;
    alignas(16) uint8_t copy[PS2_VU1_DATA_SIZE];
    if (overwritten != 0u || kickAddress + size > PS2_VU1_DATA_SIZE)
    {
        exchangeOverwritten(*this, true);
        // A store can have changed a tag before it left.
        if (overwritten != 0u)
            size = std::max(packetSize(data, kickAddress), 16u);
        const uint32_t straight = std::min(size, static_cast<uint32_t>(PS2_VU1_DATA_SIZE) - kickAddress);
        std::memcpy(copy, packet, straight);
        std::memcpy(copy + straight, data, size - straight);
        exchangeOverwritten(*this, false);
        packet = copy;
    }
    const uint32_t finished = kickIssue + size / 8u - 1u;
    kickSize = 0u;
    overwritten = 0u;
    // The GS code expects denormals to work.
    const ScopedFloatMode mode(false);
    send(*Access::memory(vu), packet, size);
    return finished;
}

PS2_VU_NOINLINE uint32_t exactMac(const ScheduledRun &run, const FlagSource &source)
{
    UpperSink flags;
    return exactFlags(source, flags) ? flags.mac : run.state.mac;
}

PS2_VU_NOINLINE simd::Vec efuResult(uint32_t lower, simd::Vec source)
{
    // The interpreter keeps the denormals these compute on the way.
    float lanes[4];
    simd::store(lanes, source);
    const ScopedFloatMode mode(false);
    return simd::splat(efu(lower, lanes));
}

bool setStatusFlagsRead(bool read)
{
    return std::exchange(g_statusRead, read);
}

bool canSchedule(const VU1Interpreter &vu, const uint8_t *code, uint64_t budgetEnd, const Entry &entry)
{
    // Without all four sticky FMAC bits a program's flags still have to be tracked,
    // if a program reads them or it is VU0, whose status the EE can read as well.
    const VU1State &state = Access::state(vu);
    const bool track = (state.status & 0x3C0u) != 0x3C0u && (g_statusRead || !Access::isVu1(vu));
    if (!entry.scheduled || track || budgetEnd - Access::cycle(vu) < entry.scheduledMargin)
        return false;
    // A branch in the first pair can depend on the last write of the program before.
    uint32_t reg = 0u, lower, upper;
    Access::branchBackup(vu, reg);
    std::memcpy(&lower, code + state.pc, sizeof(lower));
    std::memcpy(&upper, code + state.pc + 4u, sizeof(upper));
    const uint32_t op = lower >> 25u;
    const bool conditional = (upper & 0x80000000u) == 0u && op >= 0x28u && op <= 0x2Fu;
    return !conditional || reg == 0u || (((lower >> 11u) & 15u) != reg && ((lower >> 16u) & 15u) != reg);
}

bool runScheduled(VU1Interpreter &vu, const uint8_t *code, uint32_t codeSize, uint64_t budgetEnd, const Entry &first)
{
    const ScopedFloatMode mode(true);
    ScheduledRun run(vu, budgetEnd);
    const uint64_t generation = Access::codeGeneration(vu);
    const Entry *entry = &first;
    uint32_t pc = run.state.pc, stateIndex = 0u;
    for (;;)
    {
        const uint32_t start = entry && entry->scheduled ? entry->scheduledEntries[stateIndex] : kNoScheduledEntry;
        if (start == kNoScheduledEntry || static_cast<uint32_t>(run.time) + entry->scheduledMargin > run.budget)
            break;
        run.limit = run.budget - entry->scheduledMargin;
        const uint32_t next = entry->scheduled(run, start);
        pc = next & kNextPc;
        stateIndex = next >> kNextStateShift;
        if ((next & kNextEnded) != 0u)
        {
            end(run, pc, stateIndex);
            Access::countScheduled(vu, run.time >> 32u);
            return true;
        }
        if ((next & kNextLeaves) != 0u)
            break;
        entry = find(code, codeSize, pc, generation);
        if (!entry)
            recordMissing(code, codeSize, pc);
    }
    handBack(run, pc, stateIndex);
    Access::countScheduled(vu, run.time >> 32u);
    return false;
}
}
#else
namespace ps2_vu_program
{
bool canSchedule(const VU1Interpreter &, const uint8_t *, uint64_t, const Entry &) { return false; }
bool runScheduled(VU1Interpreter &, const uint8_t *, uint32_t, uint64_t, const Entry &) { return false; }
bool setStatusFlagsRead(bool) { return true; }
}
#endif
