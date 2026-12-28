#include "MiniTest.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_types.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#include "../../ps2xRuntime/src/lib/vu/ps2_vu1_program.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

// Compiled VU1 routines against the interpreter, on the vu_programs.py programs
// the runtime was built with, named by PS2_VU_PROGRAM_FIXTURES. With
// PS2_VU_REQUIRE_PROGRAMS, an entry without a routine fails.

namespace
{
    constexpr uint32_t kWideBudget = 65536u;
    constexpr uint32_t kKickQword = 0x3F0u;
    // With all four sticky FMAC bits set, a program runs its scheduled routines.
    constexpr uint32_t kSticky = 0x3C0u;

    struct ProgramEntry
    {
        std::string name;
        uint32_t pc = 0u;
        std::vector<uint8_t> code;
    };

    std::vector<ProgramEntry> loadEntries(std::string &error)
    {
        std::vector<ProgramEntry> entries;
        const char *list = std::getenv("PS2_VU_PROGRAM_FIXTURES");
        std::stringstream directories(list ? list : "");
        std::string directory;
        while (std::getline(directories, directory, ';'))
        {
            if (directory.empty())
                continue;
            std::ifstream listing(directory + "/entries.txt");
            if (!listing)
            {
                error = "cannot read " + directory + "/entries.txt";
                return {};
            }
            ProgramEntry entry;
            while (listing >> entry.name >> std::hex >> entry.pc)
            {
                std::ifstream image(directory + "/vu1-" + entry.name + ".code", std::ios::binary);
                entry.code.assign(PS2_VU1_CODE_SIZE, 0u);
                if (!image.read(reinterpret_cast<char *>(entry.code.data()), PS2_VU1_CODE_SIZE))
                {
                    error = "cannot read the code image " + entry.name;
                    return {};
                }
                entries.push_back(entry);
            }
        }
        return entries;
    }

    // Ordinary values, with zeros, a host denormal and a huge value mixed in.
    float pattern(uint32_t n)
    {
        switch (n % 16u)
        {
        case 3u:
            return 0.0f;
        case 7u:
            return -0.0f;
        case 10u:
            return 1e-39f;
        case 13u:
            return 3.0e38f;
        default:
            return (static_cast<float>(n % 29u) - 14.0f) * 0.625f + static_cast<float>(n / 16u);
        }
    }

    VU1State initialState(uint32_t status = 0u)
    {
        VU1State state{};
        state.status = status;
        for (uint32_t reg = 1u; reg < 32u; ++reg)
            for (uint32_t lane = 0u; lane < 4u; ++lane)
                state.vf[reg][lane] = pattern(reg * 4u + lane);
        state.vf[0][3] = 1.0f;
        // Only FMAC results reach ACC, so it never holds a denormal, an
        // infinity or a NaN, and the compiled product sums rely on that.
        const float acc[4] = {-7.25f, 0.0f, 3.0e38f, -0.0f};
        std::memcpy(state.acc, acc, sizeof(acc));
        state.q = 1.5f;
        state.p = 0.75f;
        state.i = 2.0f;
        state.r = 0x3F812345u;
        return state;
    }

    // Floats everywhere but the GIF packet the programs kick.
    std::vector<uint8_t> initialData()
    {
        std::vector<uint8_t> data(PS2_VU1_DATA_SIZE, 0u);
        for (uint32_t qword = 0u; qword < kKickQword; ++qword)
            for (uint32_t lane = 0u; lane < 4u; ++lane)
            {
                const float value = pattern(1000u + qword * 4u + lane);
                std::memcpy(&data[qword * 16u + lane * 4u], &value, sizeof(value));
            }
        const uint64_t tag = 2u | (1ull << 15) | (static_cast<uint64_t>(GIF_FMT_IMAGE) << 58);
        std::memcpy(&data[kKickQword * 16u], &tag, sizeof(tag));
        for (uint32_t byte = 0u; byte < 32u; ++byte)
            data[(kKickQword + 1u) * 16u + byte] = static_cast<uint8_t>(0xA0u + byte);
        return data;
    }

    using Unit = VU1Interpreter::Unit;

    struct Side
    {
        PS2Memory mem;
        GS gs;
        VU1Interpreter vu;
        std::vector<std::vector<uint8_t>> packets;
        const bool vu1;
        const uint32_t codeSize, dataSize;
        // Whether the sticky FMAC bits may be missing.
        bool withoutSticky = false;

        explicit Side(Unit unit = Unit::VU1)
            : vu(unit), vu1(unit == Unit::VU1), codeSize(vu1 ? PS2_VU1_CODE_SIZE : PS2_VU0_CODE_SIZE),
              dataSize(vu1 ? PS2_VU1_DATA_SIZE : PS2_VU0_DATA_SIZE)
        {
        }

        uint8_t *code() { return vu1 ? mem.getVU1Code() : mem.getVU0Code(); }
        uint8_t *data() { return vu1 ? mem.getVU1Data() : mem.getVU0Data(); }

        // VU0 gets the start of the code and of the data.
        void upload(const std::vector<uint8_t> &image)
        {
            std::memcpy(code(), image.data(), codeSize);
            vu1 ? mem.markVU1CodeModified() : mem.markVU0CodeModified();
        }

        bool initialize(const std::vector<uint8_t> &image, bool compiled)
        {
            if (!mem.initialize())
                return false;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            upload(image);
            mem.setGifPacketCallback([this](const uint8_t *data, uint32_t size)
                                     { packets.emplace_back(data, data + size); });
            vu.setCompiledExecutionEnabled(compiled);
            return true;
        }

        const ps2_vu_program::Entry *routine(uint32_t pc)
        {
            return ps2_vu_program::find(code(), codeSize, pc,
                                        vu1 ? mem.getVU1CodeGeneration() : mem.getVU0CodeGeneration());
        }

        void reset(const VU1State &initial, const std::vector<uint8_t> &contents)
        {
            vu.reset();
            vu.state() = initial;
            std::memcpy(data(), contents.data(), dataSize);
            packets.clear();
        }

        void start(uint32_t pc, uint32_t cycles)
        {
            vu.execute(code(), codeSize, data(), dataSize, gs, &mem, pc, 0u, 0u, cycles);
        }

        void resume(uint32_t cycles) { vu.resume(code(), codeSize, data(), dataSize, gs, &mem, 0u, 0u, cycles); }

        uint64_t cycles() const { return vu.state().cycles; }
    };

    bool same(Side &native, Side &oracle)
    {
        VU1State state;
        std::memcpy(&state, &native.vu.state(), sizeof(state));
        if (native.withoutSticky)
            state.status |= oracle.vu.state().status & kSticky;
        return std::memcmp(&state, &oracle.vu.state(), sizeof(VU1State)) == 0 &&
               std::memcmp(native.data(), oracle.data(), native.dataSize) == 0 && native.packets == oracle.packets;
    }

    std::string describe(const ProgramEntry &entry, uint64_t budget, const Side &oracle)
    {
        std::ostringstream text;
        text << entry.name << " entry 0x" << std::hex << entry.pc << std::dec << ", budget " << budget
             << ", cycle " << oracle.cycles();
        return text.str();
    }

    // What differs, compiled first, so that a failure says where to look.
    std::string difference(Side &native, Side &oracle)
    {
        const VU1State &a = native.vu.state(), &b = oracle.vu.state();
        std::ostringstream text;
        const auto differs = [](const void *x, const void *y, size_t size) { return std::memcmp(x, y, size) != 0; };
        const auto both = [&](const char *name, uint64_t x, uint64_t y) {
            if (x != y)
                text << ' ' << name << " 0x" << std::hex << x << "/0x" << y << std::dec;
        };
        both("pc", a.pc, b.pc);
        both("cycles", a.cycles, b.cycles);
        both("mac", a.mac, b.mac);
        both("status", a.status, b.status);
        both("clip", a.clip, b.clip);
        both("ebit", a.ebit, b.ebit);
        both("branch", a.branchPending, b.branchPending);
        both("target", a.branchTarget, b.branchTarget);
        both("delay", a.branchDelay, b.branchDelay);
        bool shown = false;
        for (uint32_t reg = 0u; reg < 32u; ++reg)
            if (differs(a.vf[reg], b.vf[reg], sizeof(a.vf[reg])))
            {
                text << " vf" << reg;
                // The first one in full, as bit patterns.
                for (const VU1State *state : {shown ? nullptr : &a, shown ? nullptr : &b})
                    if (state)
                    {
                        uint32_t bits[4];
                        std::memcpy(bits, state->vf[reg], sizeof(bits));
                        text << (state == &a ? " (" : " / ") << std::hex << bits[0] << ' ' << bits[1] << ' '
                             << bits[2] << ' ' << bits[3] << std::dec << (state == &a ? "" : ")");
                    }
                shown = true;
            }
        for (uint32_t reg = 0u; reg < 16u; ++reg)
            both(("vi" + std::to_string(reg)).c_str(), static_cast<uint32_t>(a.vi[reg]), static_cast<uint32_t>(b.vi[reg]));
        if (differs(a.acc, b.acc, sizeof(a.acc)))
            text << " acc";
        for (const auto &[name, x, y] : {std::tuple{"q", &a.q, &b.q}, {"p", &a.p, &b.p}, {"i", &a.i, &b.i}})
            if (differs(x, y, sizeof(float)))
                text << ' ' << name;
        for (uint32_t qword = 0u; qword < native.dataSize / 16u; ++qword)
            if (differs(native.data() + qword * 16u, oracle.data() + qword * 16u, 16u))
            {
                text << " data qword 0x" << std::hex << qword << std::dec;
                break;
            }
        both("packets", native.packets.size(), oracle.packets.size());
        return text.str();
    }

    // Record a failure like IsTrue, and say whether to go on: after the first
    // difference the rest of an entry only repeats it.
    bool check(TestCase &t, bool condition, const std::string &message)
    {
        t.IsTrue(condition, message);
        return condition;
    }

    bool matches(TestCase &t, Side &native, Side &oracle, const std::string &message)
    {
        if (same(native, oracle))
            return true;
        t.Fail(message + " (compiled/interpreted:" + difference(native, oracle) + ")");
        return false;
    }

    // Returns whether the entry has a scheduled routine. With unread, it runs
    // that without the sticky bits as well.
    bool checkEntry(TestCase &t, const ProgramEntry &entry, bool require, uint32_t status, Unit unit = Unit::VU1,
                    bool unread = false)
    {
        Side native(unit), oracle(unit);
        native.withoutSticky = unread;
        if (!native.initialize(entry.code, true) || !oracle.initialize(entry.code, false))
        {
            t.Fail("VU1 fixtures should initialize");
            return false;
        }
        const auto *const routine = native.routine(entry.pc);
        const bool scheduled = routine != nullptr && routine->scheduled != nullptr;
        if (require)
            t.IsTrue(routine != nullptr, describe(entry, 0u, oracle) + ": the entry has a compiled routine");
        const VU1State initial = initialState(status);
        const std::vector<uint8_t> data = initialData();

        // One uninterrupted run gives the cycle the program ends on.
        oracle.reset(initial, data);
        native.reset(initial, data);
        oracle.start(entry.pc, kWideBudget);
        native.start(entry.pc, kWideBudget);
        const uint64_t end = oracle.cycles();
        t.Equals(native.vu.scheduledPairsExecuted() != 0u, scheduled && (status == kSticky || unread),
                 describe(entry, kWideBudget, oracle) + ": ran scheduled exactly when it can");
        if (!check(t, end < kWideBudget, describe(entry, kWideBudget, oracle) + ": the program ends") ||
            !matches(t, native, oracle, describe(entry, kWideBudget, oracle) + ": uninterrupted run"))
            return scheduled;
        if (require)
            t.IsTrue(native.vu.compiledPairsExecuted() != 0u, describe(entry, kWideBudget, oracle) + ": ran compiled");
        const VU1State finalState = oracle.vu.state();
        const std::vector<uint8_t> finalData(oracle.data(), oracle.data() + oracle.dataSize);
        const auto finalPackets = oracle.packets;

        // A budget the program outlasts stops it at a block boundary and the
        // interpreter takes over; then the rest in uneven slices.
        std::vector<uint64_t> budgets;
        if (end > ps2_vu_program::kMinimumBudget)
        {
            const uint64_t span = end - ps2_vu_program::kMinimumBudget;
            budgets = {ps2_vu_program::kMinimumBudget, ps2_vu_program::kMinimumBudget + span / 3u,
                       ps2_vu_program::kMinimumBudget + span * 2u / 3u, end - 1u};
            budgets.erase(std::unique(budgets.begin(), budgets.end()), budgets.end());
        }
        for (const uint64_t budget : budgets)
        {
            oracle.reset(initial, data);
            native.reset(initial, data);
            oracle.start(entry.pc, static_cast<uint32_t>(budget));
            native.start(entry.pc, static_cast<uint32_t>(budget));
            if (!matches(t, native, oracle, describe(entry, budget, oracle) + ": stopped by the budget"))
                return scheduled;
            for (uint32_t slice : {1u, 2u, 3u, 5u, 8u, 13u, kWideBudget})
            {
                while (oracle.cycles() < end)
                {
                    const uint32_t cycles = static_cast<uint32_t>(std::min<uint64_t>(slice, end - oracle.cycles()));
                    oracle.resume(cycles);
                    native.resume(cycles);
                    if (!matches(t, native, oracle, describe(entry, budget, oracle) + ": resumed"))
                        return scheduled;
                    if (slice != kWideBudget)
                        break;
                }
            }
            t.IsTrue(std::memcmp(&oracle.vu.state(), &finalState, sizeof(VU1State)) == 0 &&
                         std::memcmp(oracle.data(), finalData.data(), finalData.size()) == 0 &&
                         oracle.packets == finalPackets,
                     describe(entry, budget, oracle) + ": sliced run ends like the uninterrupted one");
        }
        return scheduled;
    }
}

void register_ps2_vu1_program_tests()
{
    MiniTest::Case("PS2VU1Programs", [](TestCase &tc)
    {
        tc.Run("compiled routines match the interpreter on authored programs", [](TestCase &t)
        {
            std::string error;
            const auto entries = loadEntries(error);
            t.IsTrue(error.empty(), error);
            const bool require = std::getenv("PS2_VU_REQUIRE_PROGRAMS") != nullptr;
            if (require)
                t.IsTrue(!entries.empty(), "PS2_VU_PROGRAM_FIXTURES names the compiled programs");
            for (const auto &entry : entries)
                checkEntry(t, entry, require, 0u);
        });

        tc.Run("scheduled routines match the interpreter on authored programs", [](TestCase &t)
        {
            std::string error;
            const auto entries = loadEntries(error);
            size_t scheduled = 0u;
            for (const auto &entry : entries)
                scheduled += checkEntry(t, entry, false, kSticky) ? 1u : 0u;
            if (std::getenv("PS2_VU_REQUIRE_PROGRAMS") && ps2_vu_program::kScheduledSupported)
                t.IsTrue(scheduled * 4u >= entries.size(), "enough of the programs have a scheduled routine");
        });

        tc.Run("VU0 runs the routines that need nothing only VU1 has", [](TestCase &t)
        {
            std::string error;
            size_t shared = 0u, scheduled = 0u;
            for (const auto &entry : loadEntries(error))
            {
                Side side(Unit::VU0);
                if (!side.initialize(entry.code, true) || !side.routine(entry.pc))
                    continue;
                ++shared;
                checkEntry(t, entry, true, 0u, Unit::VU0);
                scheduled += checkEntry(t, entry, true, kSticky, Unit::VU0) ? 1u : 0u;
            }
            if (std::getenv("PS2_VU_REQUIRE_PROGRAMS"))
                t.IsTrue(shared >= 8u && (scheduled >= 4u || !ps2_vu_program::kScheduledSupported),
                         "enough of the programs run on VU0");
        });

        tc.Run("where no program reads the status flags, VU1 needs no sticky bits for scheduled routines", [](TestCase &t)
        {
            const auto readsStatus = [](const std::vector<uint8_t> &code)
            {
                for (size_t offset = 0u; offset < code.size(); offset += 8u)
                {
                    uint32_t lower, upper;
                    std::memcpy(&lower, &code[offset], sizeof(lower));
                    std::memcpy(&upper, &code[offset + 4u], sizeof(upper));
                    const uint32_t op = lower >> 25u;
                    if ((upper & 0x80000000u) == 0u && (op == 0x14u || op == 0x16u || op == 0x17u)) // FSEQ, FSAND, FSOR
                        return true;
                }
                return false;
            };
            std::string error;
            size_t scheduled = 0u;
            const bool before = ps2_vu_program::setStatusFlagsRead(false);
            for (const auto &entry : loadEntries(error))
            {
                if (readsStatus(entry.code))
                    continue;
                scheduled += checkEntry(t, entry, false, 0u, Unit::VU1, true) ? 1u : 0u;
                // The EE can read VU0's, so there they still have to be right.
                Side side(Unit::VU0);
                if (side.initialize(entry.code, true) && side.routine(entry.pc))
                    checkEntry(t, entry, true, 0u, Unit::VU0);
            }
            ps2_vu_program::setStatusFlagsRead(before);
            if (std::getenv("PS2_VU_REQUIRE_PROGRAMS") && ps2_vu_program::kScheduledSupported)
                t.IsTrue(before && scheduled >= 8u, "the programs read status flags, and enough of them do not");
        });

        tc.Run("new microcode does not run the routines of the old", [](TestCase &t)
        {
            std::string error;
            const auto entries = loadEntries(error);
            const std::vector<uint8_t> data = initialData();
            for (const Unit unit : {Unit::VU1, Unit::VU0})
            {
                Side native(unit), oracle(unit);
                const std::vector<uint8_t> nothing(PS2_VU1_CODE_SIZE, 0u);
                t.IsTrue(native.initialize(nothing, true) && oracle.initialize(nothing, false), "memory initializes");
                std::vector<const ProgramEntry *> compiled;
                for (const auto &entry : entries)
                    if (entry.pc == 0u && ps2_vu_program::find(entry.code.data(), native.codeSize, 0u, 0u))
                        compiled.push_back(&entry);
                for (const ProgramEntry *entry : compiled)
                {
                    for (Side *side : {&native, &oracle})
                    {
                        side->upload(entry->code);
                        // A reset would forget the routines anyway.
                        VU1State state = initialState();
                        state.cycles = side->cycles();
                        side->vu.state() = state;
                        std::memcpy(side->data(), data.data(), side->dataSize);
                        side->start(0u, kWideBudget);
                    }
                    if (!matches(t, native, oracle, describe(*entry, kWideBudget, oracle) + ": after another program"))
                        return;
                }
            }
        });

        tc.Run("a routine is only used for the memory it was found in", [](TestCase &t)
        {
            // Two memories may well be at the same code generation.
            constexpr uint64_t kGeneration = ~0ull;
            const std::vector<uint8_t> other(PS2_VU1_CODE_SIZE, 0u);
            std::string error;
            const auto entries = loadEntries(error);
            for (const auto &entry : entries)
            {
                const auto has = [&entry](const std::vector<uint8_t> &code)
                {
                    return ps2_vu_program::find(code.data(), static_cast<uint32_t>(code.size()), entry.pc,
                                                kGeneration) != nullptr;
                };
                if (has(entry.code))
                    t.IsTrue(!has(other) && has(entry.code), "found in its own code and nowhere else");
            }
        });

        tc.Run("a recording notes where register jumps land", [](TestCase &t)
        {
            // The target comes from VU memory, so only running the code finds it.
            constexpr uint32_t kLowerNop = 0x8000033Cu;
            constexpr uint32_t kUpperNop = 0x000002FFu;
            constexpr uint32_t kEBit = 0x40000000u;
            std::vector<uint8_t> code(PS2_VU1_CODE_SIZE, 0u);
            const auto pair = [&code](uint32_t pc, uint32_t lower, uint32_t upper)
            {
                std::memcpy(&code[pc], &lower, sizeof(lower));
                std::memcpy(&code[pc + 4u], &upper, sizeof(upper));
            };
            for (uint32_t pc = 0u; pc < 0x210u; pc += 8u)
                pair(pc, kLowerNop, kUpperNop);
            pair(0x000u, 0x09010010u, kUpperNop); // ILW.x vi1, 0x10(vi0)
            pair(0x028u, 0x48000800u, kUpperNop); // JR vi1
            pair(0x200u, kLowerNop, kUpperNop | kEBit);
            std::vector<uint8_t> data = initialData();
            const uint32_t target = 0x200u / 8u;
            std::memcpy(&data[0x10u * 16u], &target, sizeof(target));

            const std::filesystem::path directory =
                std::filesystem::temp_directory_path() / "ps2x-vu-jump-recording";
            std::filesystem::remove_all(directory);
            ps2_vu_program::setProfileDirectory(directory.string());
            for (const Unit unit : {Unit::VU1, Unit::VU0})
            {
                Side side(unit);
                t.IsTrue(side.initialize(code, true), "memory initializes");
                side.reset(initialState(), data);
                side.start(0u, kWideBudget);
            }
            ps2_vu_program::setProfileDirectory({});

            std::ifstream entries(directory / "entries.txt");
            std::string hash;
            std::string pc;
            bool recorded = false;
            while (entries >> hash >> pc)
                recorded = recorded || pc == "200";
            t.IsTrue(recorded, "the jump target 0x200 is saved as an entry");
            entries.close(); // Windows will not delete a file that is still open
            size_t images = 0u;
            for (const auto &file : std::filesystem::directory_iterator(directory))
                images += file.path().extension() == ".code" && file.file_size() == PS2_VU1_CODE_SIZE ? 1u : 0u;
            t.Equals(images, static_cast<size_t>(2u), "VU0's code is saved as the start of a VU1 image");
            std::filesystem::remove_all(directory);
        });
    });
}
