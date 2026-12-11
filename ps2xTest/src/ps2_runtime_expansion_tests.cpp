#include "MiniTest.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2recomp/types.h"
#include "ps2_runtime.h"
#include "runtime/ps2_memory.h"
#include "ps2_syscalls.h"
#include "ps2_stubs.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "ps2_runtime_macros.h"
#include "Stubs/MPEG.h"
#include "Stubs/CD.h"
#include "Stubs/Audio.h"
#include "Stubs/GS.h"
#include "Stubs/VU.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

using namespace ps2recomp;
using namespace ps2_syscalls;

// EE general instruction semantics (issue #160): MipsOpcodes, SpecialFunctions and the REGIMM
// traps and SA moves.
//
// Each test decodes a real instruction word, translates it with the code generator and checks the
// emitted C++ against a statement pinned in the test. The pinned statement is then run on a guest
// context through the same runtime macros a recompiled game uses, so a test fails if the recompiler
// emits something else or if what it emits computes the wrong result. A pinned statement may name
// the instruction's immediate as IMM; the check substitutes the value the recompiler printed.
//
// Unless a table says otherwise, expected values are real-hardware results from ps2autotests
// (github.com/unknownbrackets/ps2autotests, tests/cpu/ee/alu, muldiv, lsu and branch .expected).
// Those tests start rd from C_GARBAGE1, so the upper 64 bits of every result are checked as well.
namespace ee_general_instructions
{
    // A 128-bit GPR value, words listed high to low the way ps2autotests prints them.
    struct Gpr128
    {
        uint32_t w3, w2, w1, w0;
    };

    // The register constants of ps2autotests tests/cpu/ee/shared.h.
    constexpr Gpr128 kZero{0x00000000, 0x00000000, 0x00000000, 0x00000000};
    constexpr Gpr128 kOne{0x00000000, 0x00000000, 0x00000000, 0x00000001};
    constexpr Gpr128 kNegOne{0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
    constexpr Gpr128 kS16Max{0x00000000, 0x00000000, 0x00000000, 0x00007FFF};
    constexpr Gpr128 kS16Min{0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFF8000};
    constexpr Gpr128 kS32Max{0x00000000, 0x00000000, 0x00000000, 0x7FFFFFFF};
    constexpr Gpr128 kS32Min{0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x80000000};
    constexpr Gpr128 kS64Max{0x00000000, 0x00000000, 0x7FFFFFFF, 0xFFFFFFFF};
    constexpr Gpr128 kS64Min{0xFFFFFFFF, 0xFFFFFFFF, 0x80000000, 0x00000000};
    constexpr Gpr128 kGarbage1{0x0000133A, 0x00001339, 0x00001338, 0x00001337};
    constexpr Gpr128 kGarbage2{0xDEADBEEC, 0xDEADBEED, 0xDEADBEEE, 0xDEADBEEF};
    constexpr Gpr128 kTwos{0x00000002, 0x00000002, 0x00000002, 0x00000002};
    constexpr Gpr128 kOnes{0x00000001, 0x00000001, 0x00000001, 0x00000001};
    // lsu.cpp sets rt with lui/ori 0xABCD4321 after loading C_GARBAGE1 into it.
    constexpr Gpr128 kAbcd4321{0x0000133A, 0x00001339, 0xFFFFFFFF, 0xABCD4321};

    // muldiv.cpp loads HI, HI1, LO and LO1 with C_HILO before every instruction.
    constexpr uint64_t kInitialHi = 0x0123456789ABCDEFull;
    constexpr uint64_t kInitialHi1 = 0x23456789ABCDEF01ull;
    constexpr uint64_t kInitialLo = 0x123456789ABCDEF0ull;
    constexpr uint64_t kInitialLo1 = 0x456789ABCDEF0123ull;

    // lsu.cpp's C_PATTERN; the base register points at its second quadword.
    constexpr uint32_t kPatternAddress = 0x00100000u;
    constexpr uint32_t kPattern[12] = {
        0x45678123, 0x9ABCDEF0, 0xDEADBEEF, 0xC0DE1337,
        0x23456789, 0xABCDEF01, 0xBEEFDEAD, 0xC0DEC0DE,
        0x8899AABB, 0xCCDDEEFF, 0x00112233, 0x44556677,
    };

    constexpr uint32_t kCodeAddress = 0x1000u;
    constexpr uint32_t kExcCodeMask = 0x7Cu;

    struct AluRow
    {
        Gpr128 first;
        Gpr128 second;
        Gpr128 expected;
    };

    struct AluImmRow
    {
        Gpr128 source;
        uint32_t imm;
        Gpr128 expected;
    };

    struct DivRow
    {
        Gpr128 rs;
        Gpr128 rt;
        uint64_t hi, hi1, lo, lo1;
    };

    struct MultRow
    {
        Gpr128 rs;
        Gpr128 rt;
        Gpr128 rd;
        uint64_t hi, hi1, lo, lo1;
    };

    struct HiLoMoveRow
    {
        Gpr128 reg;
        Gpr128 expectedReg;
        uint64_t hi, hi1, lo, lo1;
    };

    struct MemoryStep
    {
        const char *op;
        int16_t offset;
    };

    // One or two loads/stores run in order; a missing second step has a null op.
    struct MemoryRow
    {
        Gpr128 reg;
        MemoryStep steps[2];
        Gpr128 expected;
    };

    struct BranchRow
    {
        Gpr128 rs;
        Gpr128 rt;
        bool taken;
    };

    // The emitted C++ an instruction must translate to, and that same code compiled into the test.
    using StatementBody = void (*)(R5900Context *ctx, PS2Runtime *runtime, uint8_t *rdram, int64_t IMM);
    struct PinnedStatement
    {
        const char *text;
        StatementBody run;
    };

    using ConditionBody = bool (*)(R5900Context *ctx);
    struct PinnedCondition
    {
        const char *text;
        ConditionBody evaluate;
    };

#define EE_PINNED(...)                                                                              \
    ee_general_instructions::PinnedStatement                                                        \
    {                                                                                               \
        #__VA_ARGS__, [](R5900Context *ctx, PS2Runtime *runtime, uint8_t *rdram, int64_t IMM) {    \
            (void)ctx;                                                                              \
            (void)runtime;                                                                          \
            (void)rdram;                                                                            \
            (void)IMM;                                                                              \
            __VA_ARGS__                                                                             \
        }                                                                                           \
    }

#define EE_PINNED_CONDITION(...)                                                                    \
    ee_general_instructions::PinnedCondition                                                        \
    {                                                                                               \
        #__VA_ARGS__, [](R5900Context *ctx) -> bool { return (__VA_ARGS__); }                       \
    }

    __m128i toVector(const Gpr128 &value)
    {
        return _mm_set_epi32(static_cast<int>(value.w3), static_cast<int>(value.w2),
                             static_cast<int>(value.w1), static_cast<int>(value.w0));
    }

    Gpr128 fromVector(__m128i value)
    {
        alignas(16) uint32_t words[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(words), value);
        return {words[3], words[2], words[1], words[0]};
    }

    std::string hexWord(uint64_t value, int digits)
    {
        static const char kDigits[] = "0123456789abcdef";
        std::string text(static_cast<size_t>(digits), '0');
        for (int i = digits - 1; i >= 0; --i, value >>= 4)
        {
            text[static_cast<size_t>(i)] = kDigits[value & 0xFu];
        }
        return text;
    }

    std::string describe(const Gpr128 &value)
    {
        return hexWord(value.w3, 8) + " " + hexWord(value.w2, 8) + " " + hexWord(value.w1, 8) + " " +
               hexWord(value.w0, 8);
    }

    void expectGpr(TestCase &t, const std::string &what, const Gpr128 &actual, const Gpr128 &expected)
    {
        if (actual.w3 != expected.w3 || actual.w2 != expected.w2 || actual.w1 != expected.w1 ||
            actual.w0 != expected.w0)
        {
            t.Fail(what + ": got " + describe(actual) + ", expected " + describe(expected));
        }
    }

    void expectU64(TestCase &t, const std::string &what, uint64_t actual, uint64_t expected)
    {
        if (actual != expected)
        {
            t.Fail(what + ": got " + hexWord(actual, 16) + ", expected " + hexWord(expected, 16));
        }
    }

    std::string withoutWhitespace(const std::string &text)
    {
        std::string out;
        for (char c : text)
        {
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
            {
                out.push_back(c);
            }
        }
        return out;
    }

    // The pinned text with every IMM token replaced by the literal the recompiler prints.
    std::string substituteImmediate(const std::string &text, int64_t imm)
    {
        const std::string literal = std::to_string(imm);
        const auto isIdentifierChar = [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        };
        std::string out;
        size_t pos = 0;
        while (pos < text.size())
        {
            const bool atToken = text.compare(pos, 3, "IMM") == 0 &&
                                 (pos == 0 || !isIdentifierChar(text[pos - 1])) &&
                                 (pos + 3 >= text.size() || !isIdentifierChar(text[pos + 3]));
            if (atToken)
            {
                out += literal;
                pos += 3;
            }
            else
            {
                out.push_back(text[pos++]);
            }
        }
        return out;
    }

    constexpr uint32_t encodeSpecial(uint32_t function, uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa = 0u)
    {
        return (static_cast<uint32_t>(OPCODE_SPECIAL) << 26) | (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | function;
    }

    constexpr uint32_t encodeImmediate(uint32_t opcode, uint32_t rs, uint32_t rt, uint32_t imm)
    {
        return (opcode << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFFu);
    }

    constexpr uint32_t encodeRegimm(uint32_t function, uint32_t rs, uint32_t imm)
    {
        return (static_cast<uint32_t>(OPCODE_REGIMM) << 26) | (rs << 21) | (function << 16) | (imm & 0xFFFFu);
    }

    // The decimal literal the recompiler prints for a sign-extended 16-bit immediate.
    int64_t signExtendedLiteral(uint32_t imm)
    {
        return static_cast<int64_t>(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(imm))));
    }

    std::string translateWord(uint32_t raw)
    {
        R5900Decoder decoder;
        CodeGenerator generator({}, {});
        return generator.translateInstruction(decoder.decodeInstruction(kCodeAddress, raw));
    }

    // Checks that the instruction word translates to the pinned statement (whitespace ignored).
    bool emitsPinned(TestCase &t, const std::string &what, uint32_t raw, const PinnedStatement &pinned, int64_t imm = 0)
    {
        const std::string generated = translateWord(raw);
        const std::string expected = substituteImmediate(pinned.text, imm);
        if (withoutWhitespace(generated) != withoutWhitespace(expected))
        {
            t.Fail(what + ": the recompiler emitted <" + generated + "> but the test pins <" + expected + ">");
            return false;
        }
        return true;
    }

    void setHiLo(R5900Context &ctx)
    {
        ctx.hi = kInitialHi;
        ctx.hi1 = kInitialHi1;
        ctx.lo = kInitialLo;
        ctx.lo1 = kInitialLo1;
    }

    void expectHiLo(TestCase &t, const std::string &what, const R5900Context &ctx,
                    uint64_t hi, uint64_t hi1, uint64_t lo, uint64_t lo1)
    {
        expectU64(t, what + " HI", ctx.hi, hi);
        expectU64(t, what + " HI1", ctx.hi1, hi1);
        expectU64(t, what + " LO", ctx.lo, lo);
        expectU64(t, what + " LO1", ctx.lo1, lo1);
    }

    // rd = op(first, second) with rd = $3; firstReg/secondReg name the encoded register that gets
    // each operand (shift-variable ops take the value in rt and the amount in rs).
    template <size_t N>
    void checkAluRows(TestCase &t, const std::string &name, uint32_t raw, const PinnedStatement &pinned,
                      int firstReg, int secondReg, const AluRow (&rows)[N])
    {
        if (!emitsPinned(t, name, raw, pinned))
        {
            return;
        }
        for (const AluRow &row : rows)
        {
            R5900Context ctx;
            ctx.r[3] = toVector(kGarbage1);
            ctx.r[firstReg] = toVector(row.first);
            ctx.r[secondReg] = toVector(row.second);
            pinned.run(&ctx, nullptr, nullptr, 0);
            expectGpr(t, name + " " + describe(row.first) + ", " + describe(row.second), fromVector(ctx.r[3]), row.expected);
        }
    }

    enum class ImmediateKind
    {
        SignExtended, // printed as the sign-extended 32-bit value
        Raw,          // printed as the 16-bit field or shift amount
    };

    // $3 = op(source, imm); encode builds the instruction word for an immediate and sourceReg
    // names the register that holds the source operand.
    template <size_t N>
    void checkAluImmRows(TestCase &t, const std::string &name, uint32_t (*encode)(uint32_t imm), ImmediateKind kind,
                         const PinnedStatement &pinned, int sourceReg, const AluImmRow (&rows)[N])
    {
        for (const AluImmRow &row : rows)
        {
            const int64_t literal = (kind == ImmediateKind::SignExtended) ? signExtendedLiteral(row.imm)
                                                                          : static_cast<int64_t>(row.imm);
            const std::string what = name + " " + describe(row.source) + ", " + std::to_string(row.imm);
            if (!emitsPinned(t, what, encode(row.imm), pinned, literal))
            {
                return;
            }
            R5900Context ctx;
            ctx.r[3] = toVector(kGarbage1);
            ctx.r[sourceReg] = toVector(row.source);
            pinned.run(&ctx, nullptr, nullptr, literal);
            expectGpr(t, what, fromVector(ctx.r[3]), row.expected);
        }
    }

    // mult/multu rd, rs, rt with rd = $3, rs = $4, rt = $5.
    template <size_t N>
    void checkMultRows(TestCase &t, const std::string &name, uint32_t raw, const PinnedStatement &pinned,
                       const MultRow (&rows)[N])
    {
        if (!emitsPinned(t, name, raw, pinned))
        {
            return;
        }
        for (const MultRow &row : rows)
        {
            R5900Context ctx;
            setHiLo(ctx);
            ctx.r[3] = toVector(kGarbage1);
            ctx.r[4] = toVector(row.rs);
            ctx.r[5] = toVector(row.rt);
            pinned.run(&ctx, nullptr, nullptr, 0);
            const std::string what = name + " " + describe(row.rs) + ", " + describe(row.rt);
            expectGpr(t, what + " rd", fromVector(ctx.r[3]), row.rd);
            expectHiLo(t, what, ctx, row.hi, row.hi1, row.lo, row.lo1);
        }
    }

    // div/divu rs, rt with rs = $4, rt = $5.
    template <size_t N>
    void checkDivRows(TestCase &t, const std::string &name, uint32_t raw, const PinnedStatement &pinned,
                      const DivRow (&rows)[N])
    {
        if (!emitsPinned(t, name, raw, pinned))
        {
            return;
        }
        for (const DivRow &row : rows)
        {
            R5900Context ctx;
            setHiLo(ctx);
            ctx.r[4] = toVector(row.rs);
            ctx.r[5] = toVector(row.rt);
            pinned.run(&ctx, nullptr, nullptr, 0);
            expectHiLo(t, name + " " + describe(row.rs) + ", " + describe(row.rt), ctx, row.hi, row.hi1, row.lo, row.lo1);
        }
    }

    // mfhi/mflo/mthi/mtlo on $3.
    template <size_t N>
    void checkHiLoMoveRows(TestCase &t, const std::string &name, uint32_t raw, const PinnedStatement &pinned,
                           const HiLoMoveRow (&rows)[N])
    {
        if (!emitsPinned(t, name, raw, pinned))
        {
            return;
        }
        for (const HiLoMoveRow &row : rows)
        {
            R5900Context ctx;
            setHiLo(ctx);
            ctx.r[3] = toVector(row.reg);
            pinned.run(&ctx, nullptr, nullptr, 0);
            const std::string what = name + " " + describe(row.reg);
            expectGpr(t, what + " reg", fromVector(ctx.r[3]), row.expectedReg);
            expectHiLo(t, what, ctx, row.hi, row.hi1, row.lo, row.lo1);
        }
    }

    struct MemoryOp
    {
        const char *name;
        uint32_t opcode;
        PinnedStatement pinned;
    };

    // Runs load/store rows against lsu.cpp's C_PATTERN with rt = $3 and the base in $4. Loads
    // check rt; stores check the quadword lsu.cpp prints, buffer[1 + offset / 16].
    template <size_t N, size_t M>
    void checkMemoryRows(TestCase &t, bool isStore, const MemoryOp (&ops)[M], const MemoryRow (&rows)[N])
    {
        std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
        for (const MemoryRow &row : rows)
        {
            std::memcpy(rdram.data() + kPatternAddress, kPattern, sizeof(kPattern));
            R5900Context ctx;
            ctx.r[3] = toVector(row.reg);
            ctx.r[4] = toVector({0u, 0u, 0u, kPatternAddress + 16u});

            std::string what = describe(row.reg);
            for (const MemoryStep &step : row.steps)
            {
                if (!step.op)
                {
                    continue;
                }
                const MemoryOp *op = nullptr;
                for (const MemoryOp &candidate : ops)
                {
                    if (std::string(candidate.name) == step.op)
                    {
                        op = &candidate;
                    }
                }
                if (!op)
                {
                    t.Fail(std::string("no pinned statement for ") + step.op);
                    return;
                }
                const uint32_t imm = static_cast<uint16_t>(step.offset);
                const int64_t literal = signExtendedLiteral(imm);
                what += std::string(" ") + step.op + " " + std::to_string(step.offset);
                if (!emitsPinned(t, what, encodeImmediate(op->opcode, 4, 3, imm), op->pinned, literal))
                {
                    return;
                }
                op->pinned.run(&ctx, nullptr, rdram.data(), literal);
            }

            if (isStore)
            {
                const uint32_t quad = kPatternAddress + 16u * static_cast<uint32_t>(1 + row.steps[0].offset / 16);
                uint32_t words[4];
                std::memcpy(words, rdram.data() + quad, sizeof(words));
                expectGpr(t, what, {words[3], words[2], words[1], words[0]}, row.expected);
            }
            else
            {
                expectGpr(t, what, fromVector(ctx.r[3]), row.expected);
            }
        }
    }

    std::string generateBranchFunction(uint32_t raw)
    {
        Function func;
        func.name = "ee_branch";
        func.start = kCodeAddress;
        func.end = kCodeAddress + 12u;
        func.isRecompiled = true;
        func.isStub = false;

        R5900Decoder decoder;
        const std::vector<Instruction> instructions = {
            decoder.decodeInstruction(kCodeAddress, raw),
            decoder.decodeInstruction(kCodeAddress + 4u, 0u),
            decoder.decodeInstruction(kCodeAddress + 8u, 0u),
        };
        CodeGenerator generator({}, {});
        return generator.generateFunction(func, instructions, false);
    }

    // Checks the branch condition the function emitter writes for `raw` against hardware rows, and
    // that the and-link forms write $31 = branch + 8 whether or not the branch is taken.
    template <size_t N>
    void checkBranchRows(TestCase &t, const std::string &name, uint32_t raw, bool links,
                         const PinnedCondition &condition, const BranchRow (&rows)[N])
    {
        const std::string generated = withoutWhitespace(generateBranchFunction(raw));
        const std::string takenLine =
            withoutWhitespace(std::string("const bool branch_taken_0x1000 = (") + condition.text + ");");
        const size_t takenAt = generated.find(takenLine);
        if (takenAt == std::string::npos)
        {
            t.Fail(name + ": the generated function does not compute <" + condition.text + ">");
            return;
        }

        const std::string link = "SET_GPR_U32(ctx,31,0x1008u);";
        if (links)
        {
            t.IsTrue(generated.compare(takenAt + takenLine.size(), link.size(), link) == 0,
                     name + " must write the link register before testing the condition");
        }
        else
        {
            t.IsTrue(generated.find("SET_GPR_U32(ctx,31,") == std::string::npos, name + " must not write $31");
        }

        for (const BranchRow &row : rows)
        {
            R5900Context ctx;
            ctx.r[4] = toVector(row.rs);
            ctx.r[5] = toVector(row.rt);
            t.Equals(condition.evaluate(&ctx), row.taken,
                     name + " " + describe(row.rs) + ", " + describe(row.rt) + (row.taken ? " is taken" : " is not taken"));
        }
    }

    struct ExceptionRow
    {
        Gpr128 rs;
        Gpr128 rt;
        bool raises;
        Gpr128 expected; // rd when no exception is raised
    };

    // Overflow-checking arithmetic: on overflow rd ($3) keeps its value and an Integer Overflow
    // exception (ExcCode 12) is raised; otherwise rd gets the result. rs = $4, rt = $5; for the
    // immediate forms rt holds the 16-bit immediate in w0.
    template <size_t N>
    void checkOverflowRows(TestCase &t, const std::string &name, bool immediateForm, uint32_t (*encode)(uint32_t imm),
                           const PinnedStatement &pinned, const ExceptionRow (&rows)[N])
    {
        PS2Runtime runtime;
        for (const ExceptionRow &row : rows)
        {
            const uint32_t imm = immediateForm ? row.rt.w0 : 0u;
            const int64_t literal = immediateForm ? signExtendedLiteral(imm) : 0;
            const std::string what = name + " " + describe(row.rs) + ", " + describe(row.rt);
            if (!emitsPinned(t, what, encode(imm), pinned, literal))
            {
                return;
            }
            R5900Context ctx;
            ctx.r[3] = toVector(kGarbage1);
            ctx.r[4] = toVector(row.rs);
            ctx.r[5] = toVector(row.rt);
            pinned.run(&ctx, &runtime, nullptr, literal);
            if (row.raises)
            {
                t.Equals(ctx.cop0_cause & kExcCodeMask, static_cast<uint32_t>(EXCEPTION_INTEGER_OVERFLOW) << 2,
                         what + " should raise Integer Overflow");
                expectGpr(t, what + " must leave rd unchanged", fromVector(ctx.r[3]), kGarbage1);
            }
            else
            {
                t.Equals(ctx.cop0_cause & kExcCodeMask, 0u, what + " must not raise an exception");
                expectGpr(t, what, fromVector(ctx.r[3]), row.expected);
            }
        }
    }

    // Trap instructions: a taken trap raises a Trap exception (ExcCode 13). rs = $4, rt = $5; for
    // the immediate forms rt holds the 16-bit immediate in w0.
    template <size_t N>
    void checkTrapRows(TestCase &t, const std::string &name, bool immediateForm, uint32_t (*encode)(uint32_t imm),
                       const PinnedStatement &pinned, const ExceptionRow (&rows)[N])
    {
        PS2Runtime runtime;
        for (const ExceptionRow &row : rows)
        {
            const uint32_t imm = immediateForm ? row.rt.w0 : 0u;
            const int64_t literal = immediateForm ? signExtendedLiteral(imm) : 0;
            const std::string what = name + " " + describe(row.rs) + ", " + describe(row.rt);
            if (!emitsPinned(t, what, encode(imm), pinned, literal))
            {
                return;
            }
            R5900Context ctx;
            ctx.r[4] = toVector(row.rs);
            ctx.r[5] = toVector(row.rt);
            pinned.run(&ctx, &runtime, nullptr, literal);
            t.Equals(ctx.cop0_cause & kExcCodeMask,
                     row.raises ? static_cast<uint32_t>(EXCEPTION_TRAP) << 2 : 0u,
                     what + (row.raises ? " should trap" : " must not trap"));
        }
    }

    // True when every line of the translation is a comment, i.e. the instruction has no effect.
    bool translatesToNoEffect(uint32_t raw)
    {
        const std::string text = translateWord(raw);
        size_t start = 0;
        while (start <= text.size())
        {
            const size_t newline = text.find('\n', start);
            const size_t end = (newline == std::string::npos) ? text.size() : newline;
            const std::string line = withoutWhitespace(text.substr(start, end - start));
            if (!line.empty() && line.rfind("//", 0) != 0)
            {
                return false;
            }
            start = end + 1;
        }
        return true;
    }

    // Real-hardware rows from ps2autotests tests/cpu/ee/*.expected, one table per instruction or family.
    // alu.expected: addu
    const AluRow kAdduRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x0000fffe}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff0000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffffe}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffffe}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0xffffffff, 0xdeadd226}},
    };

    // alu.expected: addiu
    const AluImmRow kAddiuRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kOne, 65535, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x0000fffe}},
        {kS16Min, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0xffff0000}},
        {kS32Max, 32767, {0x0000133a, 0x00001339, 0xffffffff, 0x80007ffe}},
        {kS32Min, 32768, {0x0000133a, 0x00001339, 0x00000000, 0x7fff8000}},
        {kS64Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x00007ffe}},
        {kS64Min, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kGarbage1, 57005, {0x0000133a, 0x00001339, 0xffffffff, 0xfffff1e4}},
    };

    // alu.expected: and
    const AluRow kAndRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00007fff}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x7fffffff}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x7fffffff, 0xffffffff}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00001228, 0x00001227}},
    };

    // alu.expected: andi
    const AluImmRow kAndiRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 65535, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS16Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x00007fff}},
        {kS16Min, 32768, {0x0000133a, 0x00001339, 0x00000000, 0x00008000}},
        {kS32Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x00007fff}},
        {kS32Min, 32768, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x00007fff}},
        {kS64Min, 32768, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, 57005, {0x0000133a, 0x00001339, 0x00000000, 0x00001225}},
    };

    // alu.expected: daddu
    const AluRow kDadduRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x0000fffe}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff0000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0xfffffffe}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x00000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffffe}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0xdeadd226, 0xdeadd226}},
    };

    // alu.expected: daddiu
    const AluImmRow kDaddiuRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kOne, 65535, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x0000fffe}},
        {kS16Min, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0xffff0000}},
        {kS32Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x80007ffe}},
        {kS32Min, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0x7fff8000}},
        {kS64Max, 32767, {0x0000133a, 0x00001339, 0x80000000, 0x00007ffe}},
        {kS64Min, 32768, {0x0000133a, 0x00001339, 0x7fffffff, 0xffff8000}},
        {kGarbage1, 57005, {0x0000133a, 0x00001339, 0x00001337, 0xfffff1e4}},
    };

    // alu.expected: dsll
    const AluImmRow kDsllRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000004}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x40000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x80000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x0003fff8}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xfffc0000}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000003, 0xfffffff8}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0xfffffffc, 0x00000000}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffff8}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00026700, 0x000266e0}},
    };

    // alu.expected: dsll32
    const AluImmRow kDsll32Rows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000001, 0x00000000}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000002, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000004, 0x00000000}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x40000000, 0x00000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x0003fff8, 0x00000000}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0xfffc0000, 0x00000000}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0xfffffff8, 0x00000000}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0xfffffff8, 0x00000000}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x000266e0, 0x00000000}},
    };

    // alu.expected: dsllv
    const AluRow kDsllvRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x099b8000, 0x00000000}},
    };

    // alu.expected: dsra
    const AluImmRow kDsraRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000fff}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xfffff000}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x0fffffff}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xf0000000}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0x0fffffff, 0xffffffff}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0xf0000000, 0x00000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000099, 0xc0000099}},
    };

    // alu.expected: dsra32
    const AluImmRow kDsra32Rows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x0fffffff}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xf0000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000000, 0x00000099}},
    };

    // alu.expected: dsrav
    const AluRow kDsravRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
    };

    // alu.expected: dsrl
    const AluImmRow kDsrlRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000fff}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0x1fffffff, 0xfffff000}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x0fffffff}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0x1fffffff, 0xf0000000}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0x0fffffff, 0xffffffff}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x10000000, 0x00000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000099, 0xc0000099}},
    };

    // alu.expected: dsrl32
    const AluImmRow kDsrl32Rows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x1fffffff}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x1fffffff}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x0fffffff}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x10000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000000, 0x00000099}},
    };

    // alu.expected: dsrlv
    const AluRow kDsrlvRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
    };

    // alu.expected: dsubu
    const AluRow kDsubuRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x21525449, 0x21525448}},
    };

    // alu.expected: lui
    const AluImmRow kLuiRows[] = {
        {kGarbage1, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00010000}},
        {kGarbage1, 65535, {0x0000133a, 0x00001339, 0xffffffff, 0xffff0000}},
        {kGarbage1, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x7fff0000}},
        {kGarbage1, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kGarbage1, 57005, {0x0000133a, 0x00001339, 0xffffffff, 0xdead0000}},
    };

    // alu.expected: movn
    const AluRow kMovnRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00007fff}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x7fffffff}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x7fffffff, 0xffffffff}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
    };

    // alu.expected: movz
    const AluRow kMovzRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}},
    };

    // alu.expected: nor
    const AluRow kNorRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffffe}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffffe}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffffe}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00000000, 0x00007fff}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x7fffffff}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x7fffffff, 0xffffffff}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x21524001, 0x21524000}},
    };

    // alu.expected: or
    const AluRow kOrRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00007fff}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x7fffffff}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x7fffffff, 0xffffffff}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x80000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0xdeadbffe, 0xdeadbfff}},
    };

    // alu.expected: ori
    const AluImmRow kOriRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 65535, {0x0000133a, 0x00001339, 0x00000000, 0x0000ffff}},
        {kS16Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x00007fff}},
        {kS16Min, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x7fffffff}},
        {kS32Min, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0x80008000}},
        {kS64Max, 32767, {0x0000133a, 0x00001339, 0x7fffffff, 0xffffffff}},
        {kS64Min, 32768, {0x0000133a, 0x00001339, 0x80000000, 0x00008000}},
        {kGarbage1, 57005, {0x0000133a, 0x00001339, 0x00001338, 0x0000dfbf}},
    };

    // alu.expected: sll
    const AluImmRow kSllRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000004}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x40000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x0003fff8}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xfffc0000}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffff8}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffff8}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000000, 0x000266e0}},
    };

    // alu.expected: sllv
    const AluRow kSllvRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00000000, 0x099b8000}},
    };

    // alu.expected: slt
    const AluRow kSltRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
    };

    // alu.expected: slti
    const AluImmRow kSltiRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
    };

    // alu.expected: sltiu
    const AluImmRow kSltiuRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
    };

    // alu.expected: sltu
    const AluRow kSltuRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
    };

    // alu.expected: sra
    const AluImmRow kSraRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000fff}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xfffff000}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x0fffffff}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xf0000000}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000000, 0x00000099}},
    };

    // alu.expected: srav
    const AluRow kSravRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
    };

    // alu.expected: srl
    const AluImmRow kSrlRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 30, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 31, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000fff}},
        {kS16Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x1ffff000}},
        {kS32Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x0fffffff}},
        {kS32Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x10000000}},
        {kS64Max, 3, {0x0000133a, 0x00001339, 0x00000000, 0x1fffffff}},
        {kS64Min, 3, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, 5, {0x0000133a, 0x00001339, 0x00000000, 0x00000099}},
    };

    // alu.expected: srlv
    const AluRow kSrlvRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
    };

    // alu.expected: subu
    const AluRow kSubuRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0x00000000, 0x21525448}},
    };

    // alu.expected: xor
    const AluRow kXorRows[] = {
        {kZero, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kZero, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0xffffffff, 0xfffffffe}},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0xdeadadd6, 0xdeadadd8}},
    };

    // alu.expected: xori
    const AluImmRow kXoriRows[] = {
        {kZero, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kZero, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 0, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}},
        {kOne, 1, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kOne, 65535, {0x0000133a, 0x00001339, 0x00000000, 0x0000fffe}},
        {kS16Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}},
        {kS16Min, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0xffff0000}},
        {kS32Max, 32767, {0x0000133a, 0x00001339, 0x00000000, 0x7fff8000}},
        {kS32Min, 32768, {0x0000133a, 0x00001339, 0xffffffff, 0x80008000}},
        {kS64Max, 32767, {0x0000133a, 0x00001339, 0x7fffffff, 0xffff8000}},
        {kS64Min, 32768, {0x0000133a, 0x00001339, 0x80000000, 0x00008000}},
        {kGarbage1, 57005, {0x0000133a, 0x00001339, 0x00001338, 0x0000cd9a}},
    };

    // muldiv.expected: div
    const DivRow kDivRows[] = {
        {{0, 0, 0x00000000, 0x00000000}, {0, 0, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000000}, {0, 0, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0x00000000, 0x00000000}, 0x0000000000000001ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000002}, {0, 0, 0x00000000, 0x00000002}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000035}, {0, 0, 0x00000000, 0x00000002}, 0x0000000000000001ull, 0x23456789abcdef01ull, 0x000000000000001aull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000035}, {0, 0, 0x00000000, 0x00000000}, 0x0000000000000035ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0xffffffff, 0xffffffff}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0x00000000, 0x00000000}, 0xffffffffffffffffull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffcb}, {0, 0, 0x00000000, 0x00000000}, 0xffffffffffffffcbull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0xffffffff, 0xffffffff}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0x80000000}, {0, 0, 0xffffffff, 0xffffffff}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffff80000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0x80000000}, {0, 0, 0x00000000, 0x00000000}, 0xffffffff80000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x12341234}, {0, 0, 0x00000000, 0x56785678}, 0x0000000012341234ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kZero, kOne, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kOne, kOne, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kOne, kNegOne, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {kS16Max, kS16Max, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS16Min, kS16Min, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS32Max, kS32Max, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS32Min, kS32Min, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS64Max, kS64Max, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS64Min, kS64Min, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {kGarbage1, kGarbage2, 0x0000000000001337ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kTwos, kOnes, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000002ull, 0x456789abcdef0123ull},
    };

    // muldiv.expected: divu
    const DivRow kDivuRows[] = {
        {{0, 0, 0x00000000, 0x00000000}, {0, 0, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000000}, {0, 0, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0x00000000, 0x00000000}, 0x0000000000000001ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000002}, {0, 0, 0x00000000, 0x00000002}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000035}, {0, 0, 0x00000000, 0x00000002}, 0x0000000000000001ull, 0x23456789abcdef01ull, 0x000000000000001aull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000035}, {0, 0, 0x00000000, 0x00000000}, 0x0000000000000035ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0xffffffff, 0xffffffff}, 0x0000000000000001ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0x00000000, 0x00000000}, 0xffffffffffffffffull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffcb}, {0, 0, 0x00000000, 0x00000000}, 0xffffffffffffffcbull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0xffffffff, 0xffffffff}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0x80000000}, {0, 0, 0xffffffff, 0xffffffff}, 0xffffffff80000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0x80000000}, {0, 0, 0x00000000, 0x00000000}, 0xffffffff80000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x12341234}, {0, 0, 0x00000000, 0x56785678}, 0x0000000012341234ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kZero, kOne, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kOne, kOne, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kOne, kNegOne, 0x0000000000000001ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kS16Max, kS16Max, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS16Min, kS16Min, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS32Max, kS32Max, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS32Min, kS32Min, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS64Max, kS64Max, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS64Min, kS64Min, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {kGarbage1, kGarbage2, 0x0000000000001337ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kTwos, kOnes, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000002ull, 0x456789abcdef0123ull},
    };

    // muldiv.expected: mult
    const MultRow kMultRows[] = {
        {{0, 0, 0x00000000, 0x00000000}, {0, 0, 0x00000000, 0x00000000}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000000}, {0, 0, 0x00000000, 0x00000001}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0x00000000, 0x00000000}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0x00000000, 0x00000001}, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000002}, {0, 0, 0x00000000, 0x00000002}, {0x0000133a, 0x00001339, 0x00000000, 0x00000004}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000004ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000035}, {0, 0, 0x00000000, 0x00000002}, {0x0000133a, 0x00001339, 0x00000000, 0x0000006a}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x000000000000006aull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000035}, {0, 0, 0x00000000, 0x00000000}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0x00000000, 0x00000001}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}, 0xffffffffffffffffull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0xffffffff, 0xffffffff}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}, 0xffffffffffffffffull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0xffffffff, 0xffffffff}, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0x80000000}, {0, 0, 0xffffffff, 0xffffffff}, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffff80000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0x80000000}, {0, 0, 0x00000000, 0x00000000}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x12341234}, {0, 0, 0x00000000, 0x56785678}, {0x0000133a, 0x00001339, 0x00000000, 0x06e60060}, 0x0000000006260cacull, 0x23456789abcdef01ull, 0x0000000006e60060ull, 0x456789abcdef0123ull},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}, 0xffffffffffffffffull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x3fff0001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x000000003fff0001ull, 0x456789abcdef0123ull},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00000000, 0x40000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000040000000ull, 0x456789abcdef0123ull},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0x000000003fffffffull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000040000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0xffffffff, 0xbc7fc259}, 0xfffffffffffffd7full, 0x23456789abcdef01ull, 0xffffffffbc7fc259ull, 0x456789abcdef0123ull},
        {kTwos, kOnes, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000002ull, 0x456789abcdef0123ull},
    };

    // muldiv.expected: multu
    const MultRow kMultuRows[] = {
        {{0, 0, 0x00000000, 0x00000000}, {0, 0, 0x00000000, 0x00000000}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000000}, {0, 0, 0x00000000, 0x00000001}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0x00000000, 0x00000000}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0x00000000, 0x00000001}, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000002}, {0, 0, 0x00000000, 0x00000002}, {0x0000133a, 0x00001339, 0x00000000, 0x00000004}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000004ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000035}, {0, 0, 0x00000000, 0x00000002}, {0x0000133a, 0x00001339, 0x00000000, 0x0000006a}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x000000000000006aull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000035}, {0, 0, 0x00000000, 0x00000000}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0x00000000, 0x00000001}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x00000001}, {0, 0, 0xffffffff, 0xffffffff}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0xffffffff}, {0, 0, 0xffffffff, 0xffffffff}, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0xfffffffffffffffeull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0x80000000}, {0, 0, 0xffffffff, 0xffffffff}, {0x0000133a, 0x00001339, 0xffffffff, 0x80000000}, 0x000000007fffffffull, 0x23456789abcdef01ull, 0xffffffff80000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0xffffffff, 0x80000000}, {0, 0, 0x00000000, 0x00000000}, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {{0, 0, 0x00000000, 0x12341234}, {0, 0, 0x00000000, 0x56785678}, {0x0000133a, 0x00001339, 0x00000000, 0x06e60060}, 0x0000000006260cacull, 0x23456789abcdef01ull, 0x0000000006e60060ull, 0x456789abcdef0123ull},
        {kZero, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kOne, kOne, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kOne, kNegOne, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffff}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {kS16Max, kS16Max, {0x0000133a, 0x00001339, 0x00000000, 0x3fff0001}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x000000003fff0001ull, 0x456789abcdef0123ull},
        {kS16Min, kS16Min, {0x0000133a, 0x00001339, 0x00000000, 0x40000000}, 0xffffffffffff0000ull, 0x23456789abcdef01ull, 0x0000000040000000ull, 0x456789abcdef0123ull},
        {kS32Max, kS32Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0x000000003fffffffull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS32Min, kS32Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000040000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kS64Max, kS64Max, {0x0000133a, 0x00001339, 0x00000000, 0x00000001}, 0xfffffffffffffffeull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kS64Min, kS64Min, {0x0000133a, 0x00001339, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kGarbage1, kGarbage2, {0x0000133a, 0x00001339, 0xffffffff, 0xbc7fc259}, 0x00000000000010b6ull, 0x23456789abcdef01ull, 0xffffffffbc7fc259ull, 0x456789abcdef0123ull},
        {kTwos, kOnes, {0x0000133a, 0x00001339, 0x00000000, 0x00000002}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x0000000000000002ull, 0x456789abcdef0123ull},
    };

    // muldiv.expected: mfhi
    const HiLoMoveRow kMfhiRows[] = {
        {kZero, {0x00000000, 0x00000000, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kOne, {0x00000000, 0x00000000, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kNegOne, {0xffffffff, 0xffffffff, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS16Max, {0x00000000, 0x00000000, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS16Min, {0xffffffff, 0xffffffff, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS32Max, {0x00000000, 0x00000000, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS32Min, {0xffffffff, 0xffffffff, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS64Max, {0x00000000, 0x00000000, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS64Min, {0xffffffff, 0xffffffff, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kGarbage1, {0x0000133a, 0x00001339, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kTwos, {0x00000002, 0x00000002, 0x01234567, 0x89abcdef}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
    };

    // muldiv.expected: mflo
    const HiLoMoveRow kMfloRows[] = {
        {kZero, {0x00000000, 0x00000000, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kOne, {0x00000000, 0x00000000, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kNegOne, {0xffffffff, 0xffffffff, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS16Max, {0x00000000, 0x00000000, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS16Min, {0xffffffff, 0xffffffff, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS32Max, {0x00000000, 0x00000000, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS32Min, {0xffffffff, 0xffffffff, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS64Max, {0x00000000, 0x00000000, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS64Min, {0xffffffff, 0xffffffff, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kGarbage1, {0x0000133a, 0x00001339, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kTwos, {0x00000002, 0x00000002, 0x12345678, 0x9abcdef0}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
    };

    // muldiv.expected: mthi
    const HiLoMoveRow kMthiRows[] = {
        {kZero, {0x00000000, 0x00000000, 0x00000000, 0x00000000}, 0x0000000000000000ull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kOne, {0x00000000, 0x00000000, 0x00000000, 0x00000001}, 0x0000000000000001ull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kNegOne, {0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff}, 0xffffffffffffffffull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS16Max, {0x00000000, 0x00000000, 0x00000000, 0x00007fff}, 0x0000000000007fffull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS16Min, {0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000}, 0xffffffffffff8000ull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS32Max, {0x00000000, 0x00000000, 0x00000000, 0x7fffffff}, 0x000000007fffffffull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS32Min, {0xffffffff, 0xffffffff, 0xffffffff, 0x80000000}, 0xffffffff80000000ull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS64Max, {0x00000000, 0x00000000, 0x7fffffff, 0xffffffff}, 0x7fffffffffffffffull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kS64Min, {0xffffffff, 0xffffffff, 0x80000000, 0x00000000}, 0x8000000000000000ull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kGarbage1, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}, 0x0000133800001337ull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
        {kTwos, {0x00000002, 0x00000002, 0x00000002, 0x00000002}, 0x0000000200000002ull, 0x23456789abcdef01ull, 0x123456789abcdef0ull, 0x456789abcdef0123ull},
    };

    // muldiv.expected: mtlo
    const HiLoMoveRow kMtloRows[] = {
        {kZero, {0x00000000, 0x00000000, 0x00000000, 0x00000000}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x0000000000000000ull, 0x456789abcdef0123ull},
        {kOne, {0x00000000, 0x00000000, 0x00000000, 0x00000001}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x0000000000000001ull, 0x456789abcdef0123ull},
        {kNegOne, {0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0xffffffffffffffffull, 0x456789abcdef0123ull},
        {kS16Max, {0x00000000, 0x00000000, 0x00000000, 0x00007fff}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x0000000000007fffull, 0x456789abcdef0123ull},
        {kS16Min, {0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0xffffffffffff8000ull, 0x456789abcdef0123ull},
        {kS32Max, {0x00000000, 0x00000000, 0x00000000, 0x7fffffff}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x000000007fffffffull, 0x456789abcdef0123ull},
        {kS32Min, {0xffffffff, 0xffffffff, 0xffffffff, 0x80000000}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0xffffffff80000000ull, 0x456789abcdef0123ull},
        {kS64Max, {0x00000000, 0x00000000, 0x7fffffff, 0xffffffff}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x7fffffffffffffffull, 0x456789abcdef0123ull},
        {kS64Min, {0xffffffff, 0xffffffff, 0x80000000, 0x00000000}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x8000000000000000ull, 0x456789abcdef0123ull},
        {kGarbage1, {0x0000133a, 0x00001339, 0x00001338, 0x00001337}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x0000133800001337ull, 0x456789abcdef0123ull},
        {kTwos, {0x00000002, 0x00000002, 0x00000002, 0x00000002}, 0x0123456789abcdefull, 0x23456789abcdef01ull, 0x0000000200000002ull, 0x456789abcdef0123ull},
    };

    // lsu.expected: lb
    const MemoryRow kLbRows[] = {
        {kAbcd4321, {{"lb", 0}}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffff89}},
        {kAbcd4321, {{"lb", 16}}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffbb}},
        {kAbcd4321, {{"lb", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x00000023}},
        {kGarbage1, {{"lb", 0}}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffff89}},
        {kGarbage1, {{"lb", 16}}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffffbb}},
        {kGarbage1, {{"lb", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x00000023}},
    };

    // lsu.expected: lbu
    const MemoryRow kLbuRows[] = {
        {kAbcd4321, {{"lbu", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x00000089}},
        {kAbcd4321, {{"lbu", 16}}, {0x0000133a, 0x00001339, 0x00000000, 0x000000bb}},
        {kAbcd4321, {{"lbu", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x00000023}},
        {kGarbage1, {{"lbu", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x00000089}},
        {kGarbage1, {{"lbu", 16}}, {0x0000133a, 0x00001339, 0x00000000, 0x000000bb}},
        {kGarbage1, {{"lbu", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x00000023}},
    };

    // lsu.expected: ld
    const MemoryRow kLdRows[] = {
        {kAbcd4321, {{"ld", 0}}, {0x0000133a, 0x00001339, 0xabcdef01, 0x23456789}},
        {kAbcd4321, {{"ld", 16}}, {0x0000133a, 0x00001339, 0xccddeeff, 0x8899aabb}},
        {kAbcd4321, {{"ld", -16}}, {0x0000133a, 0x00001339, 0x9abcdef0, 0x45678123}},
        {kGarbage1, {{"ld", 0}}, {0x0000133a, 0x00001339, 0xabcdef01, 0x23456789}},
        {kGarbage1, {{"ld", 16}}, {0x0000133a, 0x00001339, 0xccddeeff, 0x8899aabb}},
        {kGarbage1, {{"ld", -16}}, {0x0000133a, 0x00001339, 0x9abcdef0, 0x45678123}},
    };

    // lsu.expected: ldl / ldr
    const MemoryRow kLdlLdrRows[] = {
        {kAbcd4321, {{"ldl", 0}}, {0x0000133a, 0x00001339, 0x89ffffff, 0xabcd4321}},
        {kAbcd4321, {{"ldr", 0}}, {0x0000133a, 0x00001339, 0xabcdef01, 0x23456789}},
        {kAbcd4321, {{"ldl", 1}}, {0x0000133a, 0x00001339, 0x6789ffff, 0xabcd4321}},
        {kAbcd4321, {{"ldr", 1}}, {0x0000133a, 0x00001339, 0xffabcdef, 0x01234567}},
        {kAbcd4321, {{"ldl", 0}, {"ldr", 7}}, {0x0000133a, 0x00001339, 0x89ffffff, 0xabcd43ab}},
        {kGarbage1, {{"ldl", 0}}, {0x0000133a, 0x00001339, 0x89001338, 0x00001337}},
        {kGarbage1, {{"ldr", 0}}, {0x0000133a, 0x00001339, 0xabcdef01, 0x23456789}},
        {kGarbage1, {{"ldl", 1}}, {0x0000133a, 0x00001339, 0x67891338, 0x00001337}},
        {kGarbage1, {{"ldr", 1}}, {0x0000133a, 0x00001339, 0x00abcdef, 0x01234567}},
        {kGarbage1, {{"ldl", 0}, {"ldr", 7}}, {0x0000133a, 0x00001339, 0x89001338, 0x000013ab}},
    };

    // lsu.expected: lh
    const MemoryRow kLhRows[] = {
        {kAbcd4321, {{"lh", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x00006789}},
        {kAbcd4321, {{"lh", 16}}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffaabb}},
        {kAbcd4321, {{"lh", -16}}, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8123}},
        {kGarbage1, {{"lh", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x00006789}},
        {kGarbage1, {{"lh", 16}}, {0x0000133a, 0x00001339, 0xffffffff, 0xffffaabb}},
        {kGarbage1, {{"lh", -16}}, {0x0000133a, 0x00001339, 0xffffffff, 0xffff8123}},
    };

    // lsu.expected: lhu
    const MemoryRow kLhuRows[] = {
        {kAbcd4321, {{"lhu", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x00006789}},
        {kAbcd4321, {{"lhu", 16}}, {0x0000133a, 0x00001339, 0x00000000, 0x0000aabb}},
        {kAbcd4321, {{"lhu", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x00008123}},
        {kGarbage1, {{"lhu", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x00006789}},
        {kGarbage1, {{"lhu", 16}}, {0x0000133a, 0x00001339, 0x00000000, 0x0000aabb}},
        {kGarbage1, {{"lhu", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x00008123}},
    };

    // lsu.expected: lw
    const MemoryRow kLwRows[] = {
        {kAbcd4321, {{"lw", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x23456789}},
        {kAbcd4321, {{"lw", 16}}, {0x0000133a, 0x00001339, 0xffffffff, 0x8899aabb}},
        {kAbcd4321, {{"lw", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x45678123}},
        {kGarbage1, {{"lw", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x23456789}},
        {kGarbage1, {{"lw", 16}}, {0x0000133a, 0x00001339, 0xffffffff, 0x8899aabb}},
        {kGarbage1, {{"lw", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x45678123}},
    };

    // lsu.expected: lwl / lwr
    const MemoryRow kLwlLwrRows[] = {
        {kAbcd4321, {{"lwl", 0}}, {0x0000133a, 0x00001339, 0xffffffff, 0x89cd4321}},
        {kAbcd4321, {{"lwr", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x23456789}},
        {kAbcd4321, {{"lwl", 1}}, {0x0000133a, 0x00001339, 0x00000000, 0x67894321}},
        {kAbcd4321, {{"lwr", 1}}, {0x0000133a, 0x00001339, 0xffffffff, 0xab234567}},
        {kAbcd4321, {{"lwl", 0}, {"lwr", 3}}, {0x0000133a, 0x00001339, 0xffffffff, 0x89cd4323}},
        {kGarbage1, {{"lwl", 0}}, {0x0000133a, 0x00001339, 0xffffffff, 0x89001337}},
        {kGarbage1, {{"lwr", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x23456789}},
        {kGarbage1, {{"lwl", 1}}, {0x0000133a, 0x00001339, 0x00000000, 0x67891337}},
        {kGarbage1, {{"lwr", 1}}, {0x0000133a, 0x00001339, 0x00001338, 0x00234567}},
        {kGarbage1, {{"lwl", 0}, {"lwr", 3}}, {0x0000133a, 0x00001339, 0xffffffff, 0x89001323}},
    };

    // lsu.expected: lwu
    const MemoryRow kLwuRows[] = {
        {kAbcd4321, {{"lwu", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x23456789}},
        {kAbcd4321, {{"lwu", 16}}, {0x0000133a, 0x00001339, 0x00000000, 0x8899aabb}},
        {kAbcd4321, {{"lwu", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x45678123}},
        {kGarbage1, {{"lwu", 0}}, {0x0000133a, 0x00001339, 0x00000000, 0x23456789}},
        {kGarbage1, {{"lwu", 16}}, {0x0000133a, 0x00001339, 0x00000000, 0x8899aabb}},
        {kGarbage1, {{"lwu", -16}}, {0x0000133a, 0x00001339, 0x00000000, 0x45678123}},
    };

    // lsu.expected: sb
    const MemoryRow kSbRows[] = {
        {kAbcd4321, {{"sb", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x23456721}},
        {kAbcd4321, {{"sb", 16}}, {0x44556677, 0x00112233, 0xccddeeff, 0x8899aa21}},
        {kAbcd4321, {{"sb", -16}}, {0xc0de1337, 0xdeadbeef, 0x9abcdef0, 0x45678121}},
        {kGarbage1, {{"sb", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x23456737}},
        {kGarbage1, {{"sb", 16}}, {0x44556677, 0x00112233, 0xccddeeff, 0x8899aa37}},
        {kGarbage1, {{"sb", -16}}, {0xc0de1337, 0xdeadbeef, 0x9abcdef0, 0x45678137}},
    };

    // lsu.expected: sd
    const MemoryRow kSdRows[] = {
        {kAbcd4321, {{"sd", 0}}, {0xc0dec0de, 0xbeefdead, 0xffffffff, 0xabcd4321}},
        {kAbcd4321, {{"sd", 16}}, {0x44556677, 0x00112233, 0xffffffff, 0xabcd4321}},
        {kAbcd4321, {{"sd", -16}}, {0xc0de1337, 0xdeadbeef, 0xffffffff, 0xabcd4321}},
        {kGarbage1, {{"sd", 0}}, {0xc0dec0de, 0xbeefdead, 0x00001338, 0x00001337}},
        {kGarbage1, {{"sd", 16}}, {0x44556677, 0x00112233, 0x00001338, 0x00001337}},
        {kGarbage1, {{"sd", -16}}, {0xc0de1337, 0xdeadbeef, 0x00001338, 0x00001337}},
    };

    // lsu.expected: sdl / sdr
    const MemoryRow kSdlSdrRows[] = {
        {kAbcd4321, {{"sdl", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x234567ff}},
        {kAbcd4321, {{"sdr", 0}}, {0xc0dec0de, 0xbeefdead, 0xffffffff, 0xabcd4321}},
        {kAbcd4321, {{"sdl", 1}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x2345ffff}},
        {kAbcd4321, {{"sdr", 1}}, {0xc0dec0de, 0xbeefdead, 0xffffffab, 0xcd432189}},
        {kAbcd4321, {{"sdl", 0}, {"sdr", 7}}, {0xc0dec0de, 0xbeefdead, 0x21cdef01, 0x234567ff}},
        {kGarbage1, {{"sdl", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x23456700}},
        {kGarbage1, {{"sdr", 0}}, {0xc0dec0de, 0xbeefdead, 0x00001338, 0x00001337}},
        {kGarbage1, {{"sdl", 1}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x23450000}},
        {kGarbage1, {{"sdr", 1}}, {0xc0dec0de, 0xbeefdead, 0x00133800, 0x00133789}},
        {kGarbage1, {{"sdl", 0}, {"sdr", 7}}, {0xc0dec0de, 0xbeefdead, 0x37cdef01, 0x23456700}},
    };

    // lsu.expected: sh
    const MemoryRow kShRows[] = {
        {kAbcd4321, {{"sh", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x23454321}},
        {kAbcd4321, {{"sh", 16}}, {0x44556677, 0x00112233, 0xccddeeff, 0x88994321}},
        {kAbcd4321, {{"sh", -16}}, {0xc0de1337, 0xdeadbeef, 0x9abcdef0, 0x45674321}},
        {kGarbage1, {{"sh", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x23451337}},
        {kGarbage1, {{"sh", 16}}, {0x44556677, 0x00112233, 0xccddeeff, 0x88991337}},
        {kGarbage1, {{"sh", -16}}, {0xc0de1337, 0xdeadbeef, 0x9abcdef0, 0x45671337}},
    };

    // lsu.expected: sw
    const MemoryRow kSwRows[] = {
        {kAbcd4321, {{"sw", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0xabcd4321}},
        {kAbcd4321, {{"sw", 16}}, {0x44556677, 0x00112233, 0xccddeeff, 0xabcd4321}},
        {kAbcd4321, {{"sw", -16}}, {0xc0de1337, 0xdeadbeef, 0x9abcdef0, 0xabcd4321}},
        {kGarbage1, {{"sw", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x00001337}},
        {kGarbage1, {{"sw", 16}}, {0x44556677, 0x00112233, 0xccddeeff, 0x00001337}},
        {kGarbage1, {{"sw", -16}}, {0xc0de1337, 0xdeadbeef, 0x9abcdef0, 0x00001337}},
    };

    // lsu.expected: swl / swr
    const MemoryRow kSwlSwrRows[] = {
        {kAbcd4321, {{"swl", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x234567ab}},
        {kAbcd4321, {{"swr", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0xabcd4321}},
        {kAbcd4321, {{"swl", 1}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x2345abcd}},
        {kAbcd4321, {{"swr", 1}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0xcd432189}},
        {kAbcd4321, {{"swl", 0}, {"swr", 3}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x214567ab}},
        {kGarbage1, {{"swl", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x23456700}},
        {kGarbage1, {{"swr", 0}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x00001337}},
        {kGarbage1, {{"swl", 1}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x23450000}},
        {kGarbage1, {{"swr", 1}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x00133789}},
        {kGarbage1, {{"swl", 0}, {"swr", 3}}, {0xc0dec0de, 0xbeefdead, 0xabcdef01, 0x37456700}},
    };

    // branch.expected (beq, beql): beq
    const BranchRow kBeqRows[] = {
        {kZero, kZero, true},
        {kZero, kOne, false},
        {kOne, kZero, false},
        {kOne, kOne, true},
        {kOne, kNegOne, false},
        {kS16Max, kS16Max, true},
        {kS16Min, kS16Min, true},
        {kS32Max, kS32Max, true},
        {kS32Min, kS32Min, true},
        {kS64Max, kS64Max, true},
        {kS64Min, kS64Min, true},
        {kGarbage1, kGarbage2, false},
    };

    // branch.expected (bne, bnel): bne
    const BranchRow kBneRows[] = {
        {kZero, kZero, false},
        {kZero, kOne, true},
        {kOne, kZero, true},
        {kOne, kOne, false},
        {kOne, kNegOne, true},
        {kS16Max, kS16Max, false},
        {kS16Min, kS16Min, false},
        {kS32Max, kS32Max, false},
        {kS32Min, kS32Min, false},
        {kS64Max, kS64Max, false},
        {kS64Min, kS64Min, false},
        {kGarbage1, kGarbage2, true},
    };

    // branch.expected (blez, blezl): blez
    const BranchRow kBlezRows[] = {
        {kZero, kZero, true},
        {kOne, kZero, false},
        {kNegOne, kZero, true},
        {kS16Max, kZero, false},
        {kS16Min, kZero, true},
        {kS32Max, kZero, false},
        {kS32Min, kZero, true},
        {kS64Max, kZero, false},
        {kS64Min, kZero, true},
        {kGarbage1, kZero, false},
        {kGarbage2, kZero, true},
    };

    // branch.expected (bgtz, bgtzl): bgtz
    const BranchRow kBgtzRows[] = {
        {kZero, kZero, false},
        {kOne, kZero, true},
        {kNegOne, kZero, false},
        {kS16Max, kZero, true},
        {kS16Min, kZero, false},
        {kS32Max, kZero, true},
        {kS32Min, kZero, false},
        {kS64Max, kZero, true},
        {kS64Min, kZero, false},
        {kGarbage1, kZero, true},
        {kGarbage2, kZero, false},
    };

    // branch.expected (bltz, bltzl, bltzal, bltzall): bltz
    const BranchRow kBltzRows[] = {
        {kZero, kZero, false},
        {kOne, kZero, false},
        {kNegOne, kZero, true},
        {kS16Max, kZero, false},
        {kS16Min, kZero, true},
        {kS32Max, kZero, false},
        {kS32Min, kZero, true},
        {kS64Max, kZero, false},
        {kS64Min, kZero, true},
        {kGarbage1, kZero, false},
        {kGarbage2, kZero, true},
    };

    // branch.expected (bgez, bgezl, bgezal, bgezall): bgez
    const BranchRow kBgezRows[] = {
        {kZero, kZero, true},
        {kOne, kZero, true},
        {kNegOne, kZero, false},
        {kS16Max, kZero, true},
        {kS16Min, kZero, false},
        {kS32Max, kZero, true},
        {kS32Min, kZero, false},
        {kS64Max, kZero, true},
        {kS64Min, kZero, false},
        {kGarbage1, kZero, true},
        {kGarbage2, kZero, false},
    };

    void registerTests(TestCase &tc)
    {
        tc.Run("EE three-register ALU instructions match hardware", [](TestCase &t) {
            checkAluRows(t, "addu", encodeSpecial(SPECIAL_ADDU, 4, 5, 3),
                         EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)ADD32(GPR_U32(ctx, 4), GPR_U32(ctx, 5)));), 4, 5, kAdduRows);
            checkAluRows(t, "subu", encodeSpecial(SPECIAL_SUBU, 4, 5, 3),
                         EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)SUB32(GPR_U32(ctx, 4), GPR_U32(ctx, 5)));), 4, 5, kSubuRows);
            checkAluRows(t, "daddu", encodeSpecial(SPECIAL_DADDU, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, (uint64_t)GPR_U64(ctx, 4) + (uint64_t)GPR_U64(ctx, 5));), 4, 5, kDadduRows);
            checkAluRows(t, "dsubu", encodeSpecial(SPECIAL_DSUBU, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4) - GPR_U64(ctx, 5));), 4, 5, kDsubuRows);
            checkAluRows(t, "and", encodeSpecial(SPECIAL_AND, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4) & GPR_U64(ctx, 5));), 4, 5, kAndRows);
            checkAluRows(t, "or", encodeSpecial(SPECIAL_OR, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4) | GPR_U64(ctx, 5));), 4, 5, kOrRows);
            checkAluRows(t, "xor", encodeSpecial(SPECIAL_XOR, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4) ^ GPR_U64(ctx, 5));), 4, 5, kXorRows);
            checkAluRows(t, "nor", encodeSpecial(SPECIAL_NOR, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, ~(GPR_U64(ctx, 4) | GPR_U64(ctx, 5)));), 4, 5, kNorRows);
            checkAluRows(t, "slt", encodeSpecial(SPECIAL_SLT, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, ((int64_t)GPR_S64(ctx, 4) < (int64_t)GPR_S64(ctx, 5)) ? 1 : 0);), 4, 5, kSltRows);
            checkAluRows(t, "sltu", encodeSpecial(SPECIAL_SLTU, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, ((uint64_t)GPR_U64(ctx, 4) < (uint64_t)GPR_U64(ctx, 5)) ? 1 : 0);), 4, 5, kSltuRows);
            checkAluRows(t, "movz", encodeSpecial(SPECIAL_MOVZ, 4, 5, 3),
                         EE_PINNED(if (GPR_U64(ctx, 5) == 0) SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4));), 4, 5, kMovzRows);
            checkAluRows(t, "movn", encodeSpecial(SPECIAL_MOVN, 4, 5, 3),
                         EE_PINNED(if (GPR_U64(ctx, 5) != 0) SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4));), 4, 5, kMovnRows);
        });

        tc.Run("EE variable shifts match hardware", [](TestCase &t) {
            // "sllv rd, rt, rs": the value is the first operand (rt), the amount the second (rs).
            checkAluRows(t, "sllv", encodeSpecial(SPECIAL_SLLV, 4, 5, 3),
                         EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)SLL32(GPR_U32(ctx, 5), GPR_U32(ctx, 4) & 0x1F));), 5, 4, kSllvRows);
            checkAluRows(t, "srlv", encodeSpecial(SPECIAL_SRLV, 4, 5, 3),
                         EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)SRL32(GPR_U32(ctx, 5), GPR_U32(ctx, 4) & 0x1F));), 5, 4, kSrlvRows);
            checkAluRows(t, "srav", encodeSpecial(SPECIAL_SRAV, 4, 5, 3),
                         EE_PINNED(SET_GPR_S32(ctx, 3, SRA32(GPR_S32(ctx, 5), GPR_U32(ctx, 4) & 0x1F));), 5, 4, kSravRows);
            checkAluRows(t, "dsllv", encodeSpecial(SPECIAL_DSLLV, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 5) << (GPR_U32(ctx, 4) & 0x3F));), 5, 4, kDsllvRows);
            checkAluRows(t, "dsrlv", encodeSpecial(SPECIAL_DSRLV, 4, 5, 3),
                         EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 5) >> (GPR_U32(ctx, 4) & 0x3F));), 5, 4, kDsrlvRows);
            checkAluRows(t, "dsrav", encodeSpecial(SPECIAL_DSRAV, 4, 5, 3),
                         EE_PINNED(SET_GPR_S64(ctx, 3, GPR_S64(ctx, 5) >> (GPR_U32(ctx, 4) & 0x3F));), 5, 4, kDsravRows);
        });

        tc.Run("EE immediate shifts match hardware", [](TestCase &t) {
            const ImmediateKind sa = ImmediateKind::Raw;
            checkAluImmRows(t, "sll", [](uint32_t imm) { return encodeSpecial(SPECIAL_SLL, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)SLL32(GPR_U32(ctx, 5), IMM));), 5, kSllRows);
            checkAluImmRows(t, "srl", [](uint32_t imm) { return encodeSpecial(SPECIAL_SRL, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)SRL32(GPR_U32(ctx, 5), IMM));), 5, kSrlRows);
            checkAluImmRows(t, "sra", [](uint32_t imm) { return encodeSpecial(SPECIAL_SRA, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_S32(ctx, 3, SRA32(GPR_S32(ctx, 5), IMM));), 5, kSraRows);
            checkAluImmRows(t, "dsll", [](uint32_t imm) { return encodeSpecial(SPECIAL_DSLL, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 5) << IMM);), 5, kDsllRows);
            checkAluImmRows(t, "dsrl", [](uint32_t imm) { return encodeSpecial(SPECIAL_DSRL, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 5) >> IMM);), 5, kDsrlRows);
            checkAluImmRows(t, "dsra", [](uint32_t imm) { return encodeSpecial(SPECIAL_DSRA, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_S64(ctx, 3, GPR_S64(ctx, 5) >> IMM);), 5, kDsraRows);
            checkAluImmRows(t, "dsll32", [](uint32_t imm) { return encodeSpecial(SPECIAL_DSLL32, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 5) << (32 + IMM));), 5, kDsll32Rows);
            checkAluImmRows(t, "dsrl32", [](uint32_t imm) { return encodeSpecial(SPECIAL_DSRL32, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 5) >> (32 + IMM));), 5, kDsrl32Rows);
            checkAluImmRows(t, "dsra32", [](uint32_t imm) { return encodeSpecial(SPECIAL_DSRA32, 0, 5, 3, imm); }, sa,
                            EE_PINNED(SET_GPR_S64(ctx, 3, GPR_S64(ctx, 5) >> (32 + IMM));), 5, kDsra32Rows);
        });

        tc.Run("EE immediate ALU instructions match hardware", [](TestCase &t) {
            const ImmediateKind sext = ImmediateKind::SignExtended;
            const ImmediateKind raw = ImmediateKind::Raw;
            checkAluImmRows(t, "addiu", [](uint32_t imm) { return encodeImmediate(OPCODE_ADDIU, 4, 3, imm); }, sext,
                            EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)ADD32(GPR_U32(ctx, 4), IMM));), 4, kAddiuRows);
            checkAluImmRows(t, "daddiu", [](uint32_t imm) { return encodeImmediate(OPCODE_DADDIU, 4, 3, imm); }, sext,
                            EE_PINNED(SET_GPR_S64(ctx, 3, (int64_t)GPR_S64(ctx, 4) + (int64_t)(int32_t)IMM);), 4, kDaddiuRows);
            checkAluImmRows(t, "slti", [](uint32_t imm) { return encodeImmediate(OPCODE_SLTI, 4, 3, imm); }, sext,
                            EE_PINNED(SET_GPR_U64(ctx, 3, ((int64_t)GPR_S64(ctx, 4) < (int64_t)(int32_t)IMM) ? 1 : 0);), 4, kSltiRows);
            checkAluImmRows(t, "sltiu", [](uint32_t imm) { return encodeImmediate(OPCODE_SLTIU, 4, 3, imm); }, sext,
                            EE_PINNED(SET_GPR_U64(ctx, 3, ((uint64_t)GPR_U64(ctx, 4) < (uint64_t)(int64_t)(int32_t)IMM) ? 1 : 0);), 4, kSltiuRows);
            checkAluImmRows(t, "andi", [](uint32_t imm) { return encodeImmediate(OPCODE_ANDI, 4, 3, imm); }, raw,
                            EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4) & (uint64_t)(uint16_t)IMM);), 4, kAndiRows);
            checkAluImmRows(t, "ori", [](uint32_t imm) { return encodeImmediate(OPCODE_ORI, 4, 3, imm); }, raw,
                            EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4) | (uint64_t)(uint16_t)IMM);), 4, kOriRows);
            checkAluImmRows(t, "xori", [](uint32_t imm) { return encodeImmediate(OPCODE_XORI, 4, 3, imm); }, raw,
                            EE_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4) ^ (uint64_t)(uint16_t)IMM);), 4, kXoriRows);
            checkAluImmRows(t, "lui", [](uint32_t imm) { return encodeImmediate(OPCODE_LUI, 0, 3, imm); }, raw,
                            EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)((uint32_t)IMM << 16));), 4, kLuiRows);

            // slti/sltiu rows on hardware only use small positive immediates. MIPS III sign-extends
            // the immediate for both, and sltiu then compares it as an unsigned 64-bit value.
            const AluImmRow negativeSlti[] = {
                {kNegOne, 0xFFFF, {0x0000133A, 0x00001339, 0x00000000, 0x00000000}},
                {kS64Min, 0x8000, {0x0000133A, 0x00001339, 0x00000000, 0x00000001}},
            };
            checkAluImmRows(t, "slti", [](uint32_t imm) { return encodeImmediate(OPCODE_SLTI, 4, 3, imm); }, sext,
                            EE_PINNED(SET_GPR_U64(ctx, 3, ((int64_t)GPR_S64(ctx, 4) < (int64_t)(int32_t)IMM) ? 1 : 0);), 4, negativeSlti);
            const AluImmRow negativeSltiu[] = {
                {kS64Max, 0xFFFF, {0x0000133A, 0x00001339, 0x00000000, 0x00000001}},
                {kNegOne, 0xFFFF, {0x0000133A, 0x00001339, 0x00000000, 0x00000000}},
            };
            checkAluImmRows(t, "sltiu", [](uint32_t imm) { return encodeImmediate(OPCODE_SLTIU, 4, 3, imm); }, sext,
                            EE_PINNED(SET_GPR_U64(ctx, 3, ((uint64_t)GPR_U64(ctx, 4) < (uint64_t)(int64_t)(int32_t)IMM) ? 1 : 0);), 4, negativeSltiu);
        });

        tc.Run("EE multiply and divide match hardware", [](TestCase &t) {
            checkMultRows(t, "mult", encodeSpecial(SPECIAL_MULT, 4, 5, 3),
                          EE_PINNED({ int64_t result = (int64_t)GPR_S32(ctx, 4) * (int64_t)GPR_S32(ctx, 5); ctx->lo = (uint64_t)(int64_t)(int32_t)result; ctx->hi = (uint64_t)(int64_t)(int32_t)(result >> 32); SET_GPR_S32(ctx, 3, (int32_t)result); }),
                          kMultRows);
            checkMultRows(t, "multu", encodeSpecial(SPECIAL_MULTU, 4, 5, 3),
                          EE_PINNED({ uint64_t result = (uint64_t)GPR_U32(ctx, 4) * (uint64_t)GPR_U32(ctx, 5); ctx->lo = (uint64_t)(int64_t)(int32_t)result; ctx->hi = (uint64_t)(int64_t)(int32_t)(result >> 32); SET_GPR_S32(ctx, 3, (int32_t)result); }),
                          kMultuRows);
            checkDivRows(t, "div", encodeSpecial(SPECIAL_DIV, 4, 5, 0),
                         EE_PINNED({ int32_t divisor = GPR_S32(ctx, 5); int32_t dividend = GPR_S32(ctx, 4); if (divisor != 0) { if (divisor == -1 && dividend == INT32_MIN) { ctx->lo = (uint64_t)(int64_t)INT32_MIN; ctx->hi = 0; } else { ctx->lo = (uint64_t)(int64_t)(dividend / divisor); ctx->hi = (uint64_t)(int64_t)(dividend % divisor); } } else { ctx->lo = (dividend < 0) ? 1ull : 0xFFFFFFFFFFFFFFFFull; ctx->hi = (uint64_t)(int64_t)dividend; } }),
                         kDivRows);
            checkDivRows(t, "divu", encodeSpecial(SPECIAL_DIVU, 4, 5, 0),
                         EE_PINNED({ uint32_t divisor = GPR_U32(ctx, 5); if (divisor != 0) { ctx->lo = (uint64_t)(int64_t)(int32_t)(GPR_U32(ctx, 4) / divisor); ctx->hi = (uint64_t)(int64_t)(int32_t)(GPR_U32(ctx, 4) % divisor); } else { ctx->lo = 0xFFFFFFFFFFFFFFFFull; ctx->hi = (uint64_t)(int64_t)(int32_t)GPR_U32(ctx,4); } }),
                         kDivuRows);
        });

        tc.Run("EE HI/LO moves match hardware", [](TestCase &t) {
            checkHiLoMoveRows(t, "mfhi", encodeSpecial(SPECIAL_MFHI, 0, 0, 3), EE_PINNED(SET_GPR_U64(ctx, 3, ctx->hi);), kMfhiRows);
            checkHiLoMoveRows(t, "mflo", encodeSpecial(SPECIAL_MFLO, 0, 0, 3), EE_PINNED(SET_GPR_U64(ctx, 3, ctx->lo);), kMfloRows);
            checkHiLoMoveRows(t, "mthi", encodeSpecial(SPECIAL_MTHI, 3, 0, 0), EE_PINNED(ctx->hi = GPR_U64(ctx, 3);), kMthiRows);
            checkHiLoMoveRows(t, "mtlo", encodeSpecial(SPECIAL_MTLO, 3, 0, 0), EE_PINNED(ctx->lo = GPR_U64(ctx, 3);), kMtloRows);
        });

        tc.Run("EE loads match hardware", [](TestCase &t) {
            const MemoryOp loads[] = {
                {"lb", OPCODE_LB, EE_PINNED(SET_GPR_S32(ctx, 3, (int8_t)READ8(ADD32(GPR_U32(ctx, 4), IMM)));)},
                {"lbu", OPCODE_LBU, EE_PINNED(SET_GPR_ZE32(ctx, 3, (uint8_t)READ8(ADD32(GPR_U32(ctx, 4), IMM)));)},
                {"lh", OPCODE_LH, EE_PINNED(SET_GPR_S32(ctx, 3, (int16_t)READ16(ADD32(GPR_U32(ctx, 4), IMM)));)},
                {"lhu", OPCODE_LHU, EE_PINNED(SET_GPR_ZE32(ctx, 3, (uint16_t)READ16(ADD32(GPR_U32(ctx, 4), IMM)));)},
                {"lw", OPCODE_LW, EE_PINNED(SET_GPR_S32(ctx, 3, (int32_t)READ32(ADD32(GPR_U32(ctx, 4), IMM)));)},
                {"lwu", OPCODE_LWU, EE_PINNED(SET_GPR_ZE32(ctx, 3, READ32(ADD32(GPR_U32(ctx, 4), IMM)));)},
                {"ld", OPCODE_LD, EE_PINNED(SET_GPR_U64(ctx, 3, READ64(ADD32(GPR_U32(ctx, 4), IMM)));)},
                {"lwl", OPCODE_LWL, EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); uint32_t aligned_addr = addr & ~3u; uint32_t offset = addr & 3u; uint32_t mem = READ32(aligned_addr); uint32_t shift = (3u - offset) << 3; uint32_t keepMask = (shift == 0) ? 0u : ((1u << shift) - 1u); uint32_t merged = (GPR_U32(ctx, 3) & keepMask) | (mem << shift); SET_GPR_S32(ctx, 3, (int32_t)merged); })},
                {"lwr", OPCODE_LWR, EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); uint32_t aligned_addr = addr & ~3u; uint32_t offset = addr & 3u; uint32_t mem = READ32(aligned_addr); uint32_t shift = offset << 3; uint32_t keepMask = (offset == 0) ? 0u : (0xFFFFFFFFu << ((4u - offset) << 3)); uint32_t merged32 = (GPR_U32(ctx, 3) & keepMask) | (mem >> shift); uint64_t merged64 = (GPR_U64(ctx, 3) & 0xFFFFFFFF00000000ull) | (uint64_t)merged32; if (offset == 0) merged64 = (uint64_t)(int64_t)(int32_t)merged32; SET_GPR_U64(ctx, 3, merged64); })},
                {"ldl", OPCODE_LDL, EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); uint32_t aligned_addr = addr & ~7u; uint32_t offset = addr & 7u; uint64_t mem = READ64(aligned_addr); uint32_t shift = (7u - offset) << 3; uint64_t keepMask = (shift == 0) ? 0ull : ((1ull << shift) - 1ull); SET_GPR_U64(ctx, 3, (GPR_U64(ctx, 3) & keepMask) | (mem << shift)); })},
                {"ldr", OPCODE_LDR, EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); uint32_t aligned_addr = addr & ~7u; uint32_t offset = addr & 7u; uint64_t mem = READ64(aligned_addr); uint32_t shift = offset << 3; uint64_t keepMask = (offset == 0) ? 0ull : (0xFFFFFFFFFFFFFFFFull << ((8u - offset) << 3)); SET_GPR_U64(ctx, 3, (GPR_U64(ctx, 3) & keepMask) | (mem >> shift)); })},
            };
            checkMemoryRows(t, false, loads, kLbRows);
            checkMemoryRows(t, false, loads, kLbuRows);
            checkMemoryRows(t, false, loads, kLhRows);
            checkMemoryRows(t, false, loads, kLhuRows);
            checkMemoryRows(t, false, loads, kLwRows);
            checkMemoryRows(t, false, loads, kLwuRows);
            checkMemoryRows(t, false, loads, kLdRows);
            checkMemoryRows(t, false, loads, kLwlLwrRows);
            checkMemoryRows(t, false, loads, kLdlLdrRows);
        });

        tc.Run("EE stores match hardware", [](TestCase &t) {
            const MemoryOp stores[] = {
                {"sb", OPCODE_SB, EE_PINNED(WRITE8(ADD32(GPR_U32(ctx, 4), IMM), (uint8_t)GPR_U32(ctx, 3));)},
                {"sh", OPCODE_SH, EE_PINNED(WRITE16(ADD32(GPR_U32(ctx, 4), IMM), (uint16_t)GPR_U32(ctx, 3));)},
                {"sw", OPCODE_SW, EE_PINNED(WRITE32(ADD32(GPR_U32(ctx, 4), IMM), GPR_U32(ctx, 3));)},
                {"sd", OPCODE_SD, EE_PINNED(WRITE64(ADD32(GPR_U32(ctx, 4), IMM), GPR_U64(ctx, 3));)},
                {"swl", OPCODE_SWL, EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); uint32_t aligned_addr = addr & ~3u; uint32_t offset = addr & 3u; uint32_t shift = (3u - offset) << 3; uint32_t mask = 0xFFFFFFFFu >> shift; uint32_t old_data = READ32(aligned_addr); uint32_t val = GPR_U32(ctx, 3); uint32_t new_data = (old_data & ~mask) | ((val >> shift) & mask); WRITE32(aligned_addr, new_data); })},
                {"swr", OPCODE_SWR, EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); uint32_t aligned_addr = addr & ~3u; uint32_t offset = addr & 3u; uint32_t shift = offset << 3; uint32_t mask = 0xFFFFFFFFu << shift; uint32_t old_data = READ32(aligned_addr); uint32_t val = GPR_U32(ctx, 3); uint32_t new_data = (old_data & ~mask) | ((val << shift) & mask); WRITE32(aligned_addr, new_data); })},
                {"sdl", OPCODE_SDL, EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); uint32_t aligned_addr = addr & ~7u; uint32_t offset = addr & 7u; uint32_t shift = (7u - offset) << 3; uint64_t mask = 0xFFFFFFFFFFFFFFFFull >> shift; uint64_t old_data = READ64(aligned_addr); uint64_t val = GPR_U64(ctx, 3); uint64_t new_data = (old_data & ~mask) | ((val >> shift) & mask); WRITE64(aligned_addr, new_data); })},
                {"sdr", OPCODE_SDR, EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); uint32_t aligned_addr = addr & ~7u; uint32_t offset = addr & 7u; uint32_t shift = offset << 3; uint64_t mask = 0xFFFFFFFFFFFFFFFFull << shift; uint64_t old_data = READ64(aligned_addr); uint64_t val = GPR_U64(ctx, 3); uint64_t new_data = (old_data & ~mask) | ((val << shift) & mask); WRITE64(aligned_addr, new_data); })},
            };
            checkMemoryRows(t, true, stores, kSbRows);
            checkMemoryRows(t, true, stores, kShRows);
            checkMemoryRows(t, true, stores, kSwRows);
            checkMemoryRows(t, true, stores, kSdRows);
            checkMemoryRows(t, true, stores, kSwlSwrRows);
            checkMemoryRows(t, true, stores, kSdlSdrRows);
        });

        tc.Run("EE LWC1 and SWC1 move raw FPR bits", [](TestCase &t) {
            // MIPS IV: LWC1/SWC1 copy the 32-bit word unchanged; no conversion happens.
            const PinnedStatement lwc1 =
                EE_PINNED({ uint32_t bits = READ32(ADD32(GPR_U32(ctx, 4), IMM)); float f; std::memcpy(&f, &bits, sizeof(f)); ctx->f[3] = f; });
            const PinnedStatement swc1 =
                EE_PINNED({ float f = ctx->f[3]; uint32_t bits; std::memcpy(&bits, &f, sizeof(bits)); WRITE32(ADD32(GPR_U32(ctx, 4), IMM), bits); });
            const int64_t minus16 = signExtendedLiteral(0xFFF0u);
            if (!emitsPinned(t, "lwc1", encodeImmediate(OPCODE_LWC1, 4, 3, 0xFFF0u), lwc1, minus16) ||
                !emitsPinned(t, "swc1", encodeImmediate(OPCODE_SWC1, 4, 3, 4u), swc1, 4))
            {
                return;
            }

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            std::memcpy(rdram.data() + kPatternAddress, kPattern, sizeof(kPattern));
            R5900Context ctx;
            ctx.r[4] = toVector({0u, 0u, 0u, kPatternAddress + 16u});
            for (const uint32_t bits : {0xC0DE1337u, 0x00112233u})
            {
                std::memcpy(rdram.data() + kPatternAddress, &bits, sizeof(bits));
                lwc1.run(&ctx, nullptr, rdram.data(), minus16);
                uint32_t loaded = 0;
                std::memcpy(&loaded, &ctx.f[3], sizeof(loaded));
                t.Equals(loaded, bits, "lwc1 must load the word's bits into f3 unchanged");

                swc1.run(&ctx, nullptr, rdram.data(), 4);
                uint32_t stored = 0;
                std::memcpy(&stored, rdram.data() + kPatternAddress + 20u, sizeof(stored));
                t.Equals(stored, bits, "swc1 must store f3's bits unchanged");
            }
        });

        tc.Run("EE ADD/ADDI/SUB/DADD/DADDI/DSUB raise Integer Overflow and keep rd", [](TestCase &t) {
            // MIPS IV ISA and the EE Core Instruction Set Manual: on signed overflow these raise an
            // Integer Overflow exception and do not write rd; otherwise they behave like the
            // unsigned forms. The 32-bit forms are only defined for sign-extended inputs.
            const Gpr128 r32 = {0x0000133A, 0x00001339, 0x00000000, 0x7FFFFFFE};
            const Gpr128 minusTwo = {0x0000133A, 0x00001339, 0xFFFFFFFF, 0xFFFFFFFE};
            const Gpr128 zero = {0x0000133A, 0x00001339, 0x00000000, 0x00000000};

            const ExceptionRow add[] = {
                {kS32Max, kOne, true, {}},
                {kS32Min, kNegOne, true, {}},
                {kS32Min, kS32Min, true, {}},
                {kNegOne, kNegOne, false, minusTwo},
                {kS32Max, kNegOne, false, r32},
            };
            checkOverflowRows(t, "add", false, [](uint32_t) { return encodeSpecial(SPECIAL_ADD, 4, 5, 3); },
                              EE_PINNED({ int32_t rs_val = GPR_S32(ctx, 4); int32_t rt_val = GPR_S32(ctx, 5); int64_t result = (int64_t)rs_val + (int64_t)rt_val; if (result > INT32_MAX || result < INT32_MIN) { runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); } else { SET_GPR_S32(ctx, 3, (int32_t)result); } }),
                              add);

            const ExceptionRow addi[] = {
                {kS32Max, {0, 0, 0, 0x0001}, true, {}},
                {kS32Min, {0, 0, 0, 0xFFFF}, true, {}},
                {kS16Max, {0, 0, 0, 0x8000}, false, {0x0000133A, 0x00001339, 0xFFFFFFFF, 0xFFFFFFFF}},
                {kOne, {0, 0, 0, 0x7FFF}, false, {0x0000133A, 0x00001339, 0x00000000, 0x00008000}},
            };
            checkOverflowRows(t, "addi", true, [](uint32_t imm) { return encodeImmediate(OPCODE_ADDI, 4, 3, imm); },
                              EE_PINNED({ uint32_t tmp; bool ov; ADD32_OV(GPR_U32(ctx, 4), (int32_t)IMM, tmp, ov); if (ov) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_S32(ctx, 3, (int32_t)tmp); }),
                              addi);

            const ExceptionRow sub[] = {
                {kS32Min, kOne, true, {}},
                {kS32Max, kNegOne, true, {}},
                {kZero, kS32Min, true, {}},
                {kOne, kOne, false, zero},
                {kZero, kOne, false, {0x0000133A, 0x00001339, 0xFFFFFFFF, 0xFFFFFFFF}},
            };
            checkOverflowRows(t, "sub", false, [](uint32_t) { return encodeSpecial(SPECIAL_SUB, 4, 5, 3); },
                              EE_PINNED({ uint32_t tmp; bool ov; SUB32_OV(GPR_U32(ctx, 4), GPR_U32(ctx, 5), tmp, ov); if (ov) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_S32(ctx, 3, (int32_t)tmp); }),
                              sub);

            const ExceptionRow dadd[] = {
                {kS64Max, kOne, true, {}},
                {kS64Min, kNegOne, true, {}},
                {kS32Max, kS32Max, false, {0x0000133A, 0x00001339, 0x00000000, 0xFFFFFFFE}},
                {kNegOne, kNegOne, false, minusTwo},
            };
            checkOverflowRows(t, "dadd", false, [](uint32_t) { return encodeSpecial(SPECIAL_DADD, 4, 5, 3); },
                              EE_PINNED({ int64_t a = (int64_t)GPR_S64(ctx, 4); int64_t b = (int64_t)GPR_S64(ctx, 5); int64_t r = a + b; if (((a ^ b) >= 0) && ((a ^ r) < 0)) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_S64(ctx, 3, r); }),
                              dadd);

            const ExceptionRow daddi[] = {
                {kS64Max, {0, 0, 0, 0x0001}, true, {}},
                {kS64Min, {0, 0, 0, 0xFFFF}, true, {}},
                {kS32Max, {0, 0, 0, 0x0001}, false, {0x0000133A, 0x00001339, 0x00000000, 0x80000000}},
                {kOne, {0, 0, 0, 0xFFFF}, false, zero},
            };
            checkOverflowRows(t, "daddi", true, [](uint32_t imm) { return encodeImmediate(OPCODE_DADDI, 4, 3, imm); },
                              EE_PINNED({ int64_t src = (int64_t)GPR_S64(ctx, 4); int64_t imm = (int64_t)(int32_t)IMM; int64_t res = src + imm; if (((src ^ imm) >= 0) && ((src ^ res) < 0)) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_S64(ctx, 3, res); }),
                              daddi);

            const ExceptionRow dsub[] = {
                {kS64Min, kOne, true, {}},
                {kZero, kS64Min, true, {}},
                {kS64Max, kNegOne, true, {}},
                {kS32Min, kOne, false, {0x0000133A, 0x00001339, 0xFFFFFFFF, 0x7FFFFFFF}},
            };
            checkOverflowRows(t, "dsub", false, [](uint32_t) { return encodeSpecial(SPECIAL_DSUB, 4, 5, 3); },
                              EE_PINNED({ int64_t a = (int64_t)GPR_S64(ctx, 4); int64_t b = (int64_t)GPR_S64(ctx, 5); int64_t r = a - b; if (((a ^ b) < 0) && ((a ^ r) < 0)) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_S64(ctx, 3, r); }),
                              dsub);
        });

        tc.Run("EE trap instructions compare 64 bits and raise Trap", [](TestCase &t) {
            // MIPS IV ISA: traps compare the full 64-bit registers, signed or unsigned; the
            // immediate forms sign-extend the immediate (also for TGEIU/TLTIU, which then compare
            // unsigned). PCSX2's interpreter (R5900OpcodeImpl.cpp TGE..TNEI) does the same.
            const Gpr128 low64Garbage1 = {0, 0, 0x00001338, 0x00001337};
            const Gpr128 zeroExtendedMinusOne = {0, 0, 0, 0xFFFFFFFF};

            const ExceptionRow tge[] = {{kOne, kOne, true, {}}, {kZero, kOne, false, {}}, {kNegOne, kOne, false, {}}, {kS64Max, kS32Max, true, {}}};
            checkTrapRows(t, "tge", false, [](uint32_t) { return encodeSpecial(SPECIAL_TGE, 4, 5, 0); },
                          EE_PINNED(if (GPR_S64(ctx, 4) >= GPR_S64(ctx, 5)) { runtime->handleTrap(rdram, ctx); }), tge);
            const ExceptionRow tgeu[] = {{kNegOne, kOne, true, {}}, {kOne, kNegOne, false, {}}, {kS64Min, kS64Max, true, {}}};
            checkTrapRows(t, "tgeu", false, [](uint32_t) { return encodeSpecial(SPECIAL_TGEU, 4, 5, 0); },
                          EE_PINNED(if (GPR_U64(ctx, 4) >= GPR_U64(ctx, 5)) { runtime->handleTrap(rdram, ctx); }), tgeu);
            const ExceptionRow tlt[] = {{kNegOne, kOne, true, {}}, {kOne, kOne, false, {}}, {kS32Max, kS64Max, true, {}}};
            checkTrapRows(t, "tlt", false, [](uint32_t) { return encodeSpecial(SPECIAL_TLT, 4, 5, 0); },
                          EE_PINNED(if (GPR_S64(ctx, 4) < GPR_S64(ctx, 5)) { runtime->handleTrap(rdram, ctx); }), tlt);
            const ExceptionRow tltu[] = {{kOne, kNegOne, true, {}}, {kNegOne, kOne, false, {}}};
            checkTrapRows(t, "tltu", false, [](uint32_t) { return encodeSpecial(SPECIAL_TLTU, 4, 5, 0); },
                          EE_PINNED(if (GPR_U64(ctx, 4) < GPR_U64(ctx, 5)) { runtime->handleTrap(rdram, ctx); }), tltu);
            const ExceptionRow teq[] = {{kOne, kOne, true, {}}, {kGarbage1, low64Garbage1, true, {}}, {kS64Max, kNegOne, false, {}}};
            checkTrapRows(t, "teq", false, [](uint32_t) { return encodeSpecial(SPECIAL_TEQ, 4, 5, 0); },
                          EE_PINNED(if (GPR_U64(ctx, 4) == GPR_U64(ctx, 5)) { runtime->handleTrap(rdram, ctx); }), teq);
            const ExceptionRow tne[] = {{kOne, kOne, false, {}}, {kGarbage1, low64Garbage1, false, {}}, {kS64Max, kNegOne, true, {}}};
            checkTrapRows(t, "tne", false, [](uint32_t) { return encodeSpecial(SPECIAL_TNE, 4, 5, 0); },
                          EE_PINNED(if (GPR_U64(ctx, 4) != GPR_U64(ctx, 5)) { runtime->handleTrap(rdram, ctx); }), tne);

            const ExceptionRow tgei[] = {{kZero, {0, 0, 0, 0}, true, {}}, {kNegOne, {0, 0, 0, 0}, false, {}}, {kNegOne, {0, 0, 0, 0xFFFF}, true, {}}};
            checkTrapRows(t, "tgei", true, [](uint32_t imm) { return encodeRegimm(REGIMM_TGEI, 4, imm); },
                          EE_PINNED(if (GPR_S64(ctx, 4) >= (int64_t)(int32_t)IMM) { runtime->handleTrap(rdram, ctx); }), tgei);
            const ExceptionRow tgeiu[] = {{kNegOne, {0, 0, 0, 0xFFFF}, true, {}}, {kS64Max, {0, 0, 0, 0xFFFF}, false, {}}, {kOne, {0, 0, 0, 0}, true, {}}};
            checkTrapRows(t, "tgeiu", true, [](uint32_t imm) { return encodeRegimm(REGIMM_TGEIU, 4, imm); },
                          EE_PINNED(if (GPR_U64(ctx, 4) >= (uint64_t)(int64_t)(int32_t)IMM) { runtime->handleTrap(rdram, ctx); }), tgeiu);
            const ExceptionRow tlti[] = {{kNegOne, {0, 0, 0, 0}, true, {}}, {kZero, {0, 0, 0, 0xFFFF}, false, {}}};
            checkTrapRows(t, "tlti", true, [](uint32_t imm) { return encodeRegimm(REGIMM_TLTI, 4, imm); },
                          EE_PINNED(if (GPR_S64(ctx, 4) < (int64_t)(int32_t)IMM) { runtime->handleTrap(rdram, ctx); }), tlti);
            const ExceptionRow tltiu[] = {{kS64Max, {0, 0, 0, 0x8000}, true, {}}, {kNegOne, {0, 0, 0, 0x8000}, false, {}}};
            checkTrapRows(t, "tltiu", true, [](uint32_t imm) { return encodeRegimm(REGIMM_TLTIU, 4, imm); },
                          EE_PINNED(if (GPR_U64(ctx, 4) < (uint64_t)(int64_t)(int32_t)IMM) { runtime->handleTrap(rdram, ctx); }), tltiu);
            const ExceptionRow teqi[] = {{kNegOne, {0, 0, 0, 0xFFFF}, true, {}}, {zeroExtendedMinusOne, {0, 0, 0, 0xFFFF}, false, {}}};
            checkTrapRows(t, "teqi", true, [](uint32_t imm) { return encodeRegimm(REGIMM_TEQI, 4, imm); },
                          EE_PINNED(if (GPR_S64(ctx, 4) == (int64_t)(int32_t)IMM) { runtime->handleTrap(rdram, ctx); }), teqi);
            const ExceptionRow tnei[] = {{kNegOne, {0, 0, 0, 0xFFFF}, false, {}}, {zeroExtendedMinusOne, {0, 0, 0, 0xFFFF}, true, {}}};
            checkTrapRows(t, "tnei", true, [](uint32_t imm) { return encodeRegimm(REGIMM_TNEI, 4, imm); },
                          EE_PINNED(if (GPR_S64(ctx, 4) != (int64_t)(int32_t)IMM) { runtime->handleTrap(rdram, ctx); }), tnei);
        });

        tc.Run("EE BREAK raises Breakpoint and SYNC/CACHE/PREF have no effect", [](TestCase &t) {
            const PinnedStatement brk = EE_PINNED(runtime->handleBreak(rdram, ctx););
            if (emitsPinned(t, "break", encodeSpecial(SPECIAL_BREAK, 0, 0, 0), brk))
            {
                PS2Runtime runtime;
                R5900Context ctx;
                brk.run(&ctx, &runtime, nullptr, 0);
                t.Equals(ctx.cop0_cause & kExcCodeMask, static_cast<uint32_t>(EXCEPTION_BREAKPOINT) << 2,
                         "break should raise a Breakpoint exception");
            }
            t.IsTrue(translatesToNoEffect(encodeSpecial(SPECIAL_SYNC, 0, 0, 0)), "sync should translate to no code");
            t.IsTrue(translatesToNoEffect(encodeImmediate(OPCODE_CACHE, 4, 0x07, 0)), "cache should translate to no code");
            t.IsTrue(translatesToNoEffect(encodeImmediate(OPCODE_PREF, 4, 0, 0)), "pref should translate to no code");
        });

        tc.Run("EE SA moves feed QFSRV byte and halfword shifts", [](TestCase &t) {
            // EE Core Instruction Set Manual: MTSAB/MTSAH set SA for a QFSRV shift of
            // ((rs ^ imm) & 15) bytes or ((rs ^ imm) & 7) halfwords; MFSA reads back what MTSA wrote.
            const PinnedStatement mtsab = EE_PINNED(ctx->sa = ((GPR_U32(ctx, 6) ^ (uint32_t)IMM) & 0xF) << 3;);
            const PinnedStatement mtsah = EE_PINNED(ctx->sa = ((GPR_U32(ctx, 6) ^ (uint32_t)IMM) & 0x7) << 4;);
            const PinnedStatement qfsrv = EE_PINNED(SET_GPR_VEC(ctx, 3, PS2_QFSRV(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5), ctx->sa & 0x7F)););
            const PinnedStatement mtsa = EE_PINNED(ctx->sa = GPR_U32(ctx, 4) & 0x7F;);
            const PinnedStatement mfsa = EE_PINNED(SET_GPR_U32(ctx, 3, ctx->sa););
            const uint32_t qfsrvWord = (static_cast<uint32_t>(OPCODE_MMI) << 26) | (4u << 21) | (5u << 16) | (3u << 11) |
                                       (static_cast<uint32_t>(MMI1_QFSRV) << 6) | MMI_MMI1;
            if (!emitsPinned(t, "mtsab", encodeRegimm(REGIMM_MTSAB, 6, 6), mtsab, 6) ||
                !emitsPinned(t, "mtsah", encodeRegimm(REGIMM_MTSAH, 6, 1), mtsah, 1) ||
                !emitsPinned(t, "qfsrv", qfsrvWord, qfsrv) ||
                !emitsPinned(t, "mtsa", encodeSpecial(SPECIAL_MTSA, 4, 0, 0), mtsa) ||
                !emitsPinned(t, "mfsa", encodeSpecial(SPECIAL_MFSA, 0, 0, 3), mfsa))
            {
                return;
            }

            // rt ($5) holds bytes 0x00..0x0F and rs ($4) bytes 0x10..0x1F, so (rs || rt) >> n bytes
            // starts at byte n.
            const auto shiftedBy = [&](const PinnedStatement &setSa, int64_t imm) {
                alignas(16) uint8_t bytes[32];
                for (int i = 0; i < 32; ++i)
                {
                    bytes[i] = static_cast<uint8_t>(i);
                }
                R5900Context ctx;
                ctx.r[5] = _mm_load_si128(reinterpret_cast<const __m128i *>(bytes));
                ctx.r[4] = _mm_load_si128(reinterpret_cast<const __m128i *>(bytes + 16));
                ctx.r[6] = _mm_cvtsi32_si128(5);
                setSa.run(&ctx, nullptr, nullptr, imm);
                qfsrv.run(&ctx, nullptr, nullptr, 0);
                alignas(16) uint8_t result[16];
                _mm_store_si128(reinterpret_cast<__m128i *>(result), ctx.r[3]);
                return static_cast<int>(result[0]) * ((std::memcmp(result, bytes + result[0], 16) == 0) ? 1 : -1);
            };
            t.Equals(shiftedBy(mtsab, 6), 3, "mtsab (5 ^ 6) must make qfsrv shift by 3 bytes");
            t.Equals(shiftedBy(mtsah, 1), 8, "mtsah (5 ^ 1) must make qfsrv shift by 4 halfwords");

            R5900Context ctx;
            ctx.r[4] = _mm_cvtsi32_si128(0x38);
            ctx.r[3] = toVector(kGarbage1);
            mtsa.run(&ctx, nullptr, nullptr, 0);
            mfsa.run(&ctx, nullptr, nullptr, 0);
            t.Equals(static_cast<uint64_t>(_mm_cvtsi128_si64(ctx.r[3])), 0x38ull, "mfsa must read back the value mtsa wrote");
        });

        tc.Run("EE LL and SC pair through the link bit", [](TestCase &t) {
            // MIPS III: LL loads a sign-extended word and sets the link; SC stores and writes 1 to rt
            // only while the link is still set for that address, else it stores nothing and writes 0.
            const PinnedStatement ll =
                EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); SET_GPR_S32(ctx, 3, (int32_t)READ32(addr)); ctx->llbit = 1; ctx->lladdr = addr; });
            const PinnedStatement sc =
                EE_PINNED({ uint32_t addr = ADD32(GPR_U32(ctx, 4), IMM); if (ctx->llbit && ctx->lladdr == addr) { WRITE32(addr, GPR_U32(ctx, 3)); SET_GPR_S32(ctx, 3, 1); } else { SET_GPR_S32(ctx, 3, 0); } ctx->llbit = 0; ctx->lladdr = 0; });
            if (!emitsPinned(t, "ll", encodeImmediate(OPCODE_LL, 4, 3, 16), ll, 16) ||
                !emitsPinned(t, "sc", encodeImmediate(OPCODE_SC, 4, 3, 16), sc, 16))
            {
                return;
            }

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            std::memcpy(rdram.data() + kPatternAddress, kPattern, sizeof(kPattern));
            R5900Context ctx;
            ctx.r[4] = toVector({0u, 0u, 0u, kPatternAddress + 16u});
            ctx.r[3] = toVector(kGarbage1);
            ll.run(&ctx, nullptr, rdram.data(), 16);
            expectGpr(t, "ll", fromVector(ctx.r[3]), {0x0000133A, 0x00001339, 0xFFFFFFFF, 0x8899AABB});

            ctx.r[3] = toVector({0u, 0u, 0u, 0x12345678u});
            sc.run(&ctx, nullptr, rdram.data(), 16);
            uint32_t stored = 0;
            std::memcpy(&stored, rdram.data() + kPatternAddress + 32u, sizeof(stored));
            t.Equals(stored, 0x12345678u, "sc after ll must store");
            t.Equals(static_cast<uint64_t>(_mm_cvtsi128_si64(ctx.r[3])), 1ull, "sc after ll must report success");

            ctx.r[3] = toVector({0u, 0u, 0u, 0xCAFEF00Du});
            sc.run(&ctx, nullptr, rdram.data(), 16);
            std::memcpy(&stored, rdram.data() + kPatternAddress + 32u, sizeof(stored));
            t.Equals(stored, 0x12345678u, "a second sc without ll must not store");
            t.Equals(static_cast<uint64_t>(_mm_cvtsi128_si64(ctx.r[3])), 0ull, "a second sc without ll must report failure");
        });

        tc.Run("EE writes to $zero are discarded", [](TestCase &t) {
            // alu.expected "-> $0" rows: an instruction that targets $0 leaves it zero.
            const PinnedStatement addu = EE_PINNED(SET_GPR_S32(ctx, 0, (int32_t)ADD32(GPR_U32(ctx, 4), GPR_U32(ctx, 5))););
            const PinnedStatement lui = EE_PINNED(SET_GPR_S32(ctx, 0, (int32_t)((uint32_t)IMM << 16)););
            if (!emitsPinned(t, "addu $0", encodeSpecial(SPECIAL_ADDU, 4, 5, 0), addu) ||
                !emitsPinned(t, "lui $0", encodeImmediate(OPCODE_LUI, 0, 0, 0xDEAD), lui, 0xDEAD))
            {
                return;
            }
            R5900Context ctx;
            ctx.r[4] = toVector(kGarbage1);
            ctx.r[5] = toVector(kGarbage2);
            addu.run(&ctx, nullptr, nullptr, 0);
            lui.run(&ctx, nullptr, nullptr, 0xDEAD);
            expectGpr(t, "$0", fromVector(ctx.r[0]), kZero);
            t.IsTrue(translatesToNoEffect(encodeImmediate(OPCODE_ADDIU, 4, 0, 1)), "addiu $0 should translate to no code");
            t.IsTrue(translatesToNoEffect(encodeSpecial(SPECIAL_SLL, 0, 5, 0, 3)), "sll $0 should translate to no code");
        });

        tc.Run("EE conditional branches match hardware and always link", [](TestCase &t) {
            // branch.expected: the likely and and-link forms follow exactly the rows of their base
            // branch, and every and-link form sets $31 even when the branch is not taken.
            const PinnedCondition beq = EE_PINNED_CONDITION(GPR_U64(ctx, 4) == GPR_U64(ctx, 5));
            const PinnedCondition bne = EE_PINNED_CONDITION(GPR_U64(ctx, 4) != GPR_U64(ctx, 5));
            const PinnedCondition blez = EE_PINNED_CONDITION(GPR_S64(ctx, 4) <= 0);
            const PinnedCondition bgtz = EE_PINNED_CONDITION(GPR_S64(ctx, 4) > 0);
            const PinnedCondition bltz = EE_PINNED_CONDITION(GPR_S64(ctx, 4) < 0);
            const PinnedCondition bgez = EE_PINNED_CONDITION(GPR_S64(ctx, 4) >= 0);

            checkBranchRows(t, "beq", encodeImmediate(OPCODE_BEQ, 4, 5, 1), false, beq, kBeqRows);
            checkBranchRows(t, "beql", encodeImmediate(OPCODE_BEQL, 4, 5, 1), false, beq, kBeqRows);
            checkBranchRows(t, "bne", encodeImmediate(OPCODE_BNE, 4, 5, 1), false, bne, kBneRows);
            checkBranchRows(t, "bnel", encodeImmediate(OPCODE_BNEL, 4, 5, 1), false, bne, kBneRows);
            checkBranchRows(t, "blez", encodeImmediate(OPCODE_BLEZ, 4, 0, 1), false, blez, kBlezRows);
            checkBranchRows(t, "blezl", encodeImmediate(OPCODE_BLEZL, 4, 0, 1), false, blez, kBlezRows);
            checkBranchRows(t, "bgtz", encodeImmediate(OPCODE_BGTZ, 4, 0, 1), false, bgtz, kBgtzRows);
            checkBranchRows(t, "bgtzl", encodeImmediate(OPCODE_BGTZL, 4, 0, 1), false, bgtz, kBgtzRows);
            checkBranchRows(t, "bltz", encodeRegimm(REGIMM_BLTZ, 4, 1), false, bltz, kBltzRows);
            checkBranchRows(t, "bltzl", encodeRegimm(REGIMM_BLTZL, 4, 1), false, bltz, kBltzRows);
            checkBranchRows(t, "bltzal", encodeRegimm(REGIMM_BLTZAL, 4, 1), true, bltz, kBltzRows);
            checkBranchRows(t, "bltzall", encodeRegimm(REGIMM_BLTZALL, 4, 1), true, bltz, kBltzRows);
            checkBranchRows(t, "bgez", encodeRegimm(REGIMM_BGEZ, 4, 1), false, bgez, kBgezRows);
            checkBranchRows(t, "bgezl", encodeRegimm(REGIMM_BGEZL, 4, 1), false, bgez, kBgezRows);
            checkBranchRows(t, "bgezal", encodeRegimm(REGIMM_BGEZAL, 4, 1), true, bgez, kBgezRows);
            checkBranchRows(t, "bgezall", encodeRegimm(REGIMM_BGEZALL, 4, 1), true, bgez, kBgezRows);
        });
    }
}

#undef EE_PINNED
#undef EE_PINNED_CONDITION

namespace
{
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    constexpr int KE_OK = 0;

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context &ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(&ctx, reg));
    }

    uint32_t makeVifCmd(uint8_t opcode, uint8_t num, uint16_t imm)
    {
        return (static_cast<uint32_t>(opcode) << 24) |
               (static_cast<uint32_t>(num) << 16) |
               static_cast<uint32_t>(imm);
    }

    uint32_t makeVuLq(uint8_t dest, uint8_t targetVf, uint8_t baseVi, int16_t imm)
    {
        return (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(targetVf & 0x1Fu) << 16) |
               (static_cast<uint32_t>(baseVi & 0x1Fu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuSq(uint8_t dest, uint8_t sourceVf, uint8_t baseVi, int16_t imm)
    {
        return (0x01u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(baseVi & 0x1Fu) << 16) |
               (static_cast<uint32_t>(sourceVf & 0x1Fu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuAdd(uint8_t dest, uint8_t fd, uint8_t fs, uint8_t ft)
    {
        return (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(ft & 0x1Fu) << 16) |
               (static_cast<uint32_t>(fs & 0x1Fu) << 11) |
               (static_cast<uint32_t>(fd & 0x1Fu) << 6) |
               0x28u;
    }

    uint32_t makeVuIaddiu(uint8_t it, uint8_t is, int16_t immediate)
    {
        return (0x08u << 25) |
               (static_cast<uint32_t>(it & 0xFu) << 16) |
               (static_cast<uint32_t>(is & 0xFu) << 11) |
               (static_cast<uint32_t>(immediate) & 0x7FFu);
    }

    uint32_t makeVuLowerSpecial(uint8_t specialOp, uint8_t is,
                                uint8_t it = 0u, uint8_t dest = 0u)
    {
        return (0x40u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(it & 0x1Fu) << 16) |
               (static_cast<uint32_t>(is & 0x1Fu) << 11) |
               (static_cast<uint32_t>(specialOp & 0x7Cu) << 4) |
               static_cast<uint32_t>(specialOp & 0x3u) |
               0x3Cu;
    }

    void writeVuInstructionPair(uint8_t *code, uint32_t pc, uint32_t lower, uint32_t upper)
    {
        std::memcpy(code + pc, &lower, sizeof(lower));
        std::memcpy(code + pc + sizeof(lower), &upper, sizeof(upper));
    }

    uint64_t packVuInstructionPair(uint32_t lower, uint32_t upper)
    {
        return static_cast<uint64_t>(lower) |
               (static_cast<uint64_t>(upper) << 32);
    }

    bool hasSignedRdWrite(const std::string &generated, uint8_t rd)
    {
        if (rd == 0u)
        {
            return false;
        }

        const std::string needle = "SET_GPR_S32(ctx, " + std::to_string(rd) + ",";
        return generated.find(needle) != std::string::npos;
    }

    uint32_t frameOffsetBytes(uint32_t x, uint32_t y, uint32_t fbw)
    {
        return GSPSMCT32::addrPSMCT32(0u, (fbw != 0u) ? fbw : 1u, x, y);
    }

    void testResumeOwnerFallbackHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        if (ctx)
        {
            setRegU32(*ctx, 2, 0x00ABC123u);
            ctx->pc = 0u;
        }
    }

    void testResumeNextFunctionHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        if (ctx)
        {
            setRegU32(*ctx, 2, 0x00555555u);
            ctx->pc = 0u;
        }
    }

    void testGuestBranchImplicitReturnHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        if (ctx)
        {
            setRegU32(*ctx, 2, 0x00FACE42u);
            // Leave ctx->pc at the entry point. dispatchGuestBranch should convert
            // unchanged call PC into the supplied fallthrough PC for call-like edges.
        }
    }

    void testGuestBranchTransferHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        if (ctx)
        {
            setRegU32(*ctx, 2, 0x00BEEFu);
            ctx->pc = 0x33330000u;
        }
    }

    std::atomic<uint32_t> gGuestJumpTargetCount{0u};

    void testGuestJumpTargetHandler(uint8_t *, R5900Context *, PS2Runtime *)
    {
        gGuestJumpTargetCount.fetch_add(1u, std::memory_order_relaxed);
    }

    std::atomic<uint32_t> gMpegStreamCallbackCount{0u};
    std::atomic<uint32_t> gMpegStreamCallbackMpeg{0u};
    std::atomic<uint32_t> gMpegStreamCallbackType{0u};
    std::atomic<uint32_t> gMpegStreamCallbackDataAddr{0u};
    std::atomic<uint32_t> gMpegStreamCallbackLen{0u};
    std::atomic<uint32_t> gMpegStreamCallbackUserData{0u};
    constexpr uint32_t kMpegCallbackStopPc = 0x00124FF0u;
    std::atomic<int32_t> gMpegWaitResult{-999};
    std::atomic<uint32_t> gMpegWaitStage{0u};
    std::atomic<uint32_t> gMpegNoDuplicateStage{0u};
    std::atomic<uint32_t> gMpegNoDuplicateProducerStage{0u};

    constexpr uint32_t kMpegWaitMainPc = 0x00125000u;
    constexpr uint32_t kMpegWaitResumePc = 0x00125010u;
    constexpr uint32_t kMpegWaitProducerPc = 0x00125020u;
    constexpr uint32_t kMpegWaitHandle = 0x00123000u;
    constexpr uint32_t kMpegWaitImage = 0x00130000u;
    constexpr uint32_t kMpegNoDuplicateMainPc = 0x00125030u;
    constexpr uint32_t kMpegNoDuplicateResumePc = 0x00125040u;
    constexpr uint32_t kMpegNoDuplicateProducerPc = 0x00125050u;
    constexpr uint32_t kMpegNoDuplicateHandle = 0x00124000u;
    constexpr uint32_t kMpegNoDuplicateImage = 0x00131000u;
    constexpr uint32_t kIpuInitMainPc = 0x00125100u;
    constexpr uint32_t kIpuInitResumePc = 0x00125104u;
    constexpr uint32_t kIpuSetD4Pc = 0x00126428u;
    std::atomic<uint32_t> gIpuSetD4Hits{0u};
    std::atomic<uint32_t> gIpuSetD4Argument{0u};
    std::atomic<int32_t> gIpuInitResult{-999};

    void testIpuSetD4(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        gIpuSetD4Hits.fetch_add(1u, std::memory_order_acq_rel);
        gIpuSetD4Argument.store(::getRegU32(ctx, 4), std::memory_order_release);
        ctx->pc = 0u;
    }

    void testIpuInitMain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = kIpuInitResumePc;
        ps2_stubs::sceIpuInit(rdram, ctx, runtime);
    }

    void testIpuInitResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        gIpuInitResult.store(getRegS32(*ctx, 2), std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void testMpegWaitMain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        gMpegWaitStage.store(1u, std::memory_order_release);
        setRegU32(*ctx, 4, kMpegWaitHandle);
        setRegU32(*ctx, 5, kMpegWaitImage);
        ctx->pc = kMpegWaitResumePc;
        ps2_stubs::sceMpegGetPicture(rdram, ctx, runtime);
    }

    void testMpegWaitResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        gMpegWaitStage.store(3u, std::memory_order_release);
        gMpegWaitResult.store(static_cast<int32_t>(::getRegU32(ctx, 2)), std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void testStopAfterMpegCallback(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void testMpegWaitProducer(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        gMpegWaitStage.store(2u, std::memory_order_release);
        ps2_stubs::notifyMpegCdStreamEof(runtime);
        ctx->pc = 0u;
    }

    void testMpegNoDuplicateMain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setRegU32(*ctx, 4, kMpegNoDuplicateHandle);
        setRegU32(*ctx, 5, kMpegNoDuplicateImage);
        ps2_stubs::sceMpegGetPicture(rdram, ctx, runtime);

        gMpegNoDuplicateStage.store(1u, std::memory_order_release);
        ctx->pc = kMpegNoDuplicateResumePc;
        ps2_stubs::sceMpegGetPicture(rdram, ctx, runtime);

        gMpegNoDuplicateStage.store(4u, std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void testMpegNoDuplicateResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        gMpegNoDuplicateStage.store(3u, std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void testMpegNoDuplicateProducer(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        gMpegNoDuplicateProducerStage.store(
            gMpegNoDuplicateStage.load(std::memory_order_acquire),
            std::memory_order_release);
        gMpegNoDuplicateStage.store(2u, std::memory_order_release);
        ps2_stubs::notifyMpegCdStreamEof(runtime);
        ctx->pc = 0u;
    }

    void testRecordMpegStreamCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!rdram || !ctx)
        {
            return;
        }

        const uint32_t cbData = ::getRegU32(ctx, 5);
        uint32_t type = 0u;
        uint32_t dataAddr = 0u;
        uint32_t len = 0u;
        std::memcpy(&type, rdram + cbData + 0x00u, sizeof(type));
        std::memcpy(&dataAddr, rdram + cbData + 0x08u, sizeof(dataAddr));
        std::memcpy(&len, rdram + cbData + 0x0Cu, sizeof(len));

        gMpegStreamCallbackMpeg.store(::getRegU32(ctx, 4), std::memory_order_release);
        gMpegStreamCallbackType.store(type, std::memory_order_release);
        gMpegStreamCallbackDataAddr.store(dataAddr, std::memory_order_release);
        gMpegStreamCallbackLen.store(len, std::memory_order_release);
        gMpegStreamCallbackUserData.store(::getRegU32(ctx, 6), std::memory_order_release);
        gMpegStreamCallbackCount.fetch_add(1u, std::memory_order_acq_rel);
        ctx->pc = 0u;
        runtime->requestStop();
    }

}

void register_ps2_runtime_expansion_tests()
{
    MiniTest::Case("PS2RuntimeExpansion", [](TestCase &tc)
    {
        ee_general_instructions::registerTests(tc);

        tc.Run("differential decoder/codegen gpr-write contract for MULT and DIV families", [](TestCase &t)
        {
            R5900Decoder decoder;
            CodeGenerator generator({}, {});

            const struct
            {
                const char *name;
                uint32_t raw;
            } cases[] = {
                {"MULT rd!=0", (OPCODE_SPECIAL << 26) | (4u << 21) | (5u << 16) | (3u << 11) | SPECIAL_MULT},
                {"MULT rd==0", (OPCODE_SPECIAL << 26) | (4u << 21) | (5u << 16) | (0u << 11) | SPECIAL_MULT},
                {"DIV rd!=0", (OPCODE_SPECIAL << 26) | (6u << 21) | (7u << 16) | (9u << 11) | SPECIAL_DIV},
                {"MMI MULT1 rd!=0", (OPCODE_MMI << 26) | (8u << 21) | (9u << 16) | (10u << 11) | MMI_MULT1},
                {"MMI DIV1 rd!=0", (OPCODE_MMI << 26) | (8u << 21) | (9u << 16) | (10u << 11) | MMI_DIV1},
            };

            for (size_t i = 0; i < std::size(cases); ++i)
            {
                const Instruction inst = decoder.decodeInstruction(0x1000u + static_cast<uint32_t>(i * 4u), cases[i].raw);
                const std::string generated = generator.translateInstruction(inst);
                const bool emittedRdWrite = hasSignedRdWrite(generated, inst.rd);

                t.Equals(emittedRdWrite, inst.modificationInfo.modifiesGPR,
                         std::string("decoder/codegen mismatch for ") + cases[i].name);
                t.IsTrue(inst.modificationInfo.modifiesControl,
                         std::string("HI/LO control side-effect missing for ") + cases[i].name);
            }
        });

        tc.Run("MOVZ/MOVN code keeps the destination's upper 64 bits", [](TestCase &t)
        {
            // The statements the code generator emits for MOVZ/MOVN rd=3, rs=4, rt=5.
            R5900Context context;
            R5900Context *ctx = &context;
            const auto reset = [&](uint64_t rtValue) {
                ctx->r[3] = _mm_set_epi64x(0x3333333333333333LL, 0x1111111111111111LL);
                ctx->r[4] = _mm_set_epi64x(0x4444444444444444LL, 0x2222222222222222LL);
                ctx->r[5] = _mm_set_epi64x(0, static_cast<int64_t>(rtValue));
            };
            const auto high = [&](int reg) { alignas(16) uint64_t v[2]; _mm_store_si128(reinterpret_cast<__m128i *>(v), ctx->r[reg]); return v[1]; };

            reset(0);
            if (GPR_U64(ctx, 5) == 0) SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4));
            t.Equals(GPR_U64(ctx, 3), 0x2222222222222222ULL, "MOVZ should move rs's low 64 bits");
            t.Equals(high(3), 0x3333333333333333ULL, "MOVZ should keep rd's upper 64 bits");

            reset(1);
            if (GPR_U64(ctx, 5) != 0) SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4));
            t.Equals(GPR_U64(ctx, 3), 0x2222222222222222ULL, "MOVN should move rs's low 64 bits");
            t.Equals(high(3), 0x3333333333333333ULL, "MOVN should keep rd's upper 64 bits");
        });

        tc.Run("lookupFunction rejects internal resume PCs without exact registration", [](TestCase &t)
        {
            PS2Runtime runtime;
            runtime.setMissingFunctionPolicy(PS2Runtime::MissingFunctionPolicy::Stop);
            runtime.registerFunction(0x1000u, &testResumeOwnerFallbackHandler);
            runtime.registerFunction(0x1100u, &testResumeNextFunctionHandler);

            R5900Context ctx{};
            ctx.pc = 0x1010u;
            auto fn = runtime.lookupFunction(ctx.pc);
            fn(nullptr, &ctx, &runtime);

            t.Equals(::getRegU32(&ctx, 2), 0u,
                     "unregistered resume PC should not alias to the nearest owner");
            t.IsTrue(runtime.isStopRequested(),
                     "missing exact dispatch target should request runtime stop");
        });

        tc.Run("lookupFunction rejects final-function PCs inside code regions without exact registration", [](TestCase &t)
        {
            PS2Runtime runtime;
            runtime.setMissingFunctionPolicy(PS2Runtime::MissingFunctionPolicy::Stop);
            runtime.memory().registerCodeRegion(0x2000u, 0x2100u);
            runtime.registerFunction(0x2000u, &testResumeOwnerFallbackHandler);

            R5900Context ctx{};
            ctx.pc = 0x2010u;
            auto fn = runtime.lookupFunction(ctx.pc);
            fn(nullptr, &ctx, &runtime);

            t.Equals(::getRegU32(&ctx, 2), 0u,
                     "code-region membership alone should not alias to the previous function");
            t.IsTrue(runtime.isStopRequested(),
                     "missing exact final-function target should request runtime stop");
        });

        tc.Run("dispatchGuestBranch call normalizes unchanged callee PC to fallthrough", [](TestCase &t)
        {
            PS2Runtime runtime;
            runtime.registerFunction(0x3000u, &testGuestBranchImplicitReturnHandler);

            R5900Context ctx{};
            ctx.pc = 0x2000u;

            const bool returnedToFallthrough = runtime.dispatchGuestBranch(
                nullptr,
                &ctx,
                0x3000u,
                0x2000u,
                0x2008u,
                PS2Runtime::GuestBranchKind::IndirectCall,
                "test-jalr");

            t.IsTrue(returnedToFallthrough,
                     "call-like dispatch should report true when it resumes at fallthrough");
            t.Equals(ctx.pc, 0x2008u,
                     "unchanged callee PC should be converted to call fallthrough");
            t.Equals(::getRegU32(&ctx, 2), 0x00FACE42u,
                     "callee should still execute normally");
        });

        tc.Run("dispatchGuestBranch jump returns to central dispatcher without nesting", [](TestCase &t)
        {
            PS2Runtime runtime;
            runtime.registerFunction(0x3400u, &testGuestJumpTargetHandler);
            gGuestJumpTargetCount.store(0u, std::memory_order_relaxed);

            R5900Context ctx{};
            ctx.pc = 0x2000u;

            const bool continuedInCaller = runtime.dispatchGuestBranch(
                nullptr,
                &ctx,
                0x3400u,
                0x2000u,
                0u,
                PS2Runtime::GuestBranchKind::IndirectJump,
                "test-jr");

            t.IsFalse(continuedInCaller,
                      "jump should stop the current generated wrapper");
            t.Equals(gGuestJumpTargetCount.load(std::memory_order_relaxed), 0u,
                     "jump target must not execute on a nested host stack frame");
            t.Equals(ctx.pc, 0x3400u,
                     "central dispatcher should receive the exact jump target");
        });

        tc.Run("dispatchGuestBranch call returns false when callee transfers elsewhere", [](TestCase &t)
        {
            PS2Runtime runtime;
            runtime.registerFunction(0x3100u, &testGuestBranchTransferHandler);

            R5900Context ctx{};
            ctx.pc = 0x2000u;

            const bool returnedToFallthrough = runtime.dispatchGuestBranch(
                nullptr,
                &ctx,
                0x3100u,
                0x2000u,
                0x2008u,
                PS2Runtime::GuestBranchKind::IndirectCall,
                "test-jalr-transfer");

            t.IsFalse(returnedToFallthrough,
                      "call-like dispatch should stop caller flow when callee transfers elsewhere");
            t.Equals(ctx.pc, 0x33330000u,
                     "callee transfer PC should be preserved");
        });

        tc.Run("dispatchGuestBranch rejects missing exact targets", [](TestCase &t)
        {
            PS2Runtime runtime;
            runtime.setMissingFunctionPolicy(PS2Runtime::MissingFunctionPolicy::Stop);
            runtime.registerFunction(0x3200u, &testGuestBranchImplicitReturnHandler);

            R5900Context ctx{};
            ctx.pc = 0x2000u;

            const bool returnedToFallthrough = runtime.dispatchGuestBranch(
                nullptr,
                &ctx,
                0x3210u,
                0x2000u,
                0x2008u,
                PS2Runtime::GuestBranchKind::IndirectCall,
                "test-missing");

            t.IsFalse(returnedToFallthrough,
                      "missing target should not resume caller flow");
            t.IsTrue(runtime.isStopRequested(),
                     "missing exact target should request runtime stop");
            t.Equals(ctx.pc, 0x3210u,
                     "missing target should remain visible in ctx->pc for diagnostics");
        });

        tc.Run("ContinueToTarget unwinds a missing call without skipping it", [](TestCase &t)
        {
            PS2Runtime runtime;
            runtime.setMissingFunctionPolicy(
                PS2Runtime::MissingFunctionPolicy::ContinueToTarget);

            R5900Context ctx{};
            ctx.pc = 0x2000u;

            const bool continuedInCaller = runtime.dispatchGuestBranch(
                nullptr,
                &ctx,
                0x3210u,
                0x2000u,
                0x2008u,
                PS2Runtime::GuestBranchKind::IndirectCall,
                "test-missing-unwind");

            t.IsFalse(continuedInCaller,
                      "ContinueToTarget must unwind the generated caller");
            t.Equals(ctx.pc, 0x3210u,
                     "the unresolved target should remain visible to the dispatcher");
            t.IsFalse(runtime.isStopRequested(),
                      "ContinueToTarget should remain a non-stopping debug policy");
        });

        tc.Run("MPEG init and callback stubs return success instead of TODO errors", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            ps2_stubs::resetMpegStubState();

            R5900Context initCtx{};
            ps2_stubs::sceMpegInit(rdram.data(), &initCtx, nullptr);
            t.Equals(getRegS32(initCtx, 2), 0,
                     "sceMpegInit should succeed so games can continue through movie setup");

            R5900Context addCtx0{};
            setRegU32(addCtx0, 4, 0x00123000u);
            setRegU32(addCtx0, 5, 1u);
            setRegU32(addCtx0, 6, 0x00124000u);
            setRegU32(addCtx0, 7, 0u);
            ps2_stubs::sceMpegAddCallback(rdram.data(), &addCtx0, nullptr);
            t.Equals(getRegS32(addCtx0, 2), 1,
                     "first sceMpegAddCallback should hand back a non-error callback handle");

            R5900Context addCtx1{};
            setRegU32(addCtx1, 4, 0x00123000u);
            setRegU32(addCtx1, 5, 2u);
            setRegU32(addCtx1, 6, 0x00124010u);
            setRegU32(addCtx1, 7, 0u);
            ps2_stubs::sceMpegAddCallback(rdram.data(), &addCtx1, nullptr);
            t.Equals(getRegS32(addCtx1, 2), 2,
                     "subsequent sceMpegAddCallback calls should keep succeeding");

            R5900Context reinitCtx{};
            ps2_stubs::sceMpegInit(rdram.data(), &reinitCtx, nullptr);

            R5900Context addAfterReinit{};
            setRegU32(addAfterReinit, 4, 0x00123000u);
            setRegU32(addAfterReinit, 5, 3u);
            setRegU32(addAfterReinit, 6, 0x00124020u);
            setRegU32(addAfterReinit, 7, 0u);
            ps2_stubs::sceMpegAddCallback(rdram.data(), &addAfterReinit, nullptr);
            t.Equals(getRegS32(addAfterReinit, 2), 1,
                     "sceMpegInit should reset MPEG callback bookkeeping between runs");
        });

        tc.Run("sceMpegDemuxPssRing dispatches registered video and audio stream callbacks", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            ps2_stubs::resetMpegStubState();

            constexpr uint32_t kMpegAddr = 0x00123000u;
            constexpr uint32_t kCallbackEntry = 0x00124000u;
            constexpr uint32_t kVideoUserData = 0x11223344u;
            constexpr uint32_t kAudioUserData = 0x55667788u;
            constexpr uint32_t kVideoPacketAddr = 0x00128000u;
            constexpr uint32_t kAudioPacketAddr = 0x00129000u;

            runtime.registerFunction(kCallbackEntry, &testRecordMpegStreamCallback);
            runtime.registerFunction(kMpegCallbackStopPc, &testStopAfterMpegCallback);
            auto prepareCallbackDispatch = [&]()
            {
                R5900Context idleContext{};
                idleContext.pc = kMpegCallbackStopPc;
                runtime.eeScheduler().reset(rdram.data(), idleContext);
            };

            auto registerGenericCallback = [&](uint32_t callbackType, uint32_t userData)
            {
                R5900Context addCtx{};
                setRegU32(addCtx, 4, kMpegAddr);
                setRegU32(addCtx, 5, callbackType);
                setRegU32(addCtx, 6, kCallbackEntry);
                setRegU32(addCtx, 7, userData);
                ps2_stubs::sceMpegAddCallback(rdram.data(), &addCtx, &runtime);
            };

            auto registerStreamCallback = [&](uint32_t streamType, uint32_t userData)
            {
                R5900Context addCtx{};
                setRegU32(addCtx, 4, kMpegAddr);
                setRegU32(addCtx, 5, streamType);
                setRegU32(addCtx, 6, 0u);
                setRegU32(addCtx, 7, kCallbackEntry);
                setRegU32(addCtx, 8, userData);
                ps2_stubs::sceMpegAddStrCallback(rdram.data(), &addCtx, &runtime);
            };

            auto writePesPacket = [&](uint32_t addr, uint8_t streamId, const std::vector<uint8_t> &payload)
            {
                const uint16_t packetLen = static_cast<uint16_t>(payload.size() + 3u);
                std::vector<uint8_t> packet = {
                    0x00u, 0x00u, 0x01u, streamId,
                    static_cast<uint8_t>(packetLen >> 8u),
                    static_cast<uint8_t>(packetLen & 0xFFu),
                    0x80u, 0x00u, 0x00u};
                packet.insert(packet.end(), payload.begin(), payload.end());
                std::memcpy(rdram.data() + addr, packet.data(), packet.size());
                return static_cast<uint32_t>(packet.size());
            };

            registerGenericCallback(0u, 0xDEAD0000u);
            registerGenericCallback(2u, 0xDEAD0002u);
            registerStreamCallback(0u, kVideoUserData);
            registerStreamCallback(2u, kAudioUserData);

            const std::vector<uint8_t> videoPayload = {
                0x00u, 0x00u, 0x01u, 0xB3u, 0x14u, 0x00u, 0xF0u, 0x13u};
            const uint32_t videoPacketSize = writePesPacket(kVideoPacketAddr, 0xE0u, videoPayload);

            gMpegStreamCallbackCount.store(0u, std::memory_order_release);
            prepareCallbackDispatch();
            R5900Context videoDemuxCtx{};
            setRegU32(videoDemuxCtx, 4, kMpegAddr);
            setRegU32(videoDemuxCtx, 5, kVideoPacketAddr);
            setRegU32(videoDemuxCtx, 6, videoPacketSize);
            setRegU32(videoDemuxCtx, 7, kVideoPacketAddr);
            setRegU32(videoDemuxCtx, 8, videoPacketSize);
            ps2_stubs::sceMpegDemuxPssRing(rdram.data(), &videoDemuxCtx, &runtime);
            runtime.eeScheduler().run();

            t.Equals(getRegS32(videoDemuxCtx, 2), static_cast<int32_t>(videoPacketSize),
                     "sceMpegDemuxPssRing should consume the video PES packet");
            t.Equals(gMpegStreamCallbackCount.load(std::memory_order_acquire), 1u,
                     "registered video stream callback should be invoked");
            t.Equals(gMpegStreamCallbackMpeg.load(std::memory_order_acquire), kMpegAddr,
                     "video callback should receive the MPEG handle");
            t.Equals(gMpegStreamCallbackType.load(std::memory_order_acquire), 0u,
                     "video callback data should report M2V stream type");
            t.Equals(gMpegStreamCallbackDataAddr.load(std::memory_order_acquire), kVideoPacketAddr + 9u,
                     "video callback data should point at PES payload");
            t.Equals(gMpegStreamCallbackLen.load(std::memory_order_acquire),
                     static_cast<uint32_t>(videoPayload.size()),
                     "video callback data should report PES payload length");
            t.Equals(gMpegStreamCallbackUserData.load(std::memory_order_acquire), kVideoUserData,
                     "video callback should receive registered user data");

            const std::vector<uint8_t> audioPayload = {0x80u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u};
            const uint32_t audioPacketSize = writePesPacket(kAudioPacketAddr, 0xBDu, audioPayload);

            gMpegStreamCallbackCount.store(0u, std::memory_order_release);
            prepareCallbackDispatch();
            R5900Context audioDemuxCtx{};
            setRegU32(audioDemuxCtx, 4, kMpegAddr);
            setRegU32(audioDemuxCtx, 5, kAudioPacketAddr);
            setRegU32(audioDemuxCtx, 6, audioPacketSize);
            setRegU32(audioDemuxCtx, 7, kAudioPacketAddr);
            setRegU32(audioDemuxCtx, 8, audioPacketSize);
            ps2_stubs::sceMpegDemuxPssRing(rdram.data(), &audioDemuxCtx, &runtime);
            runtime.eeScheduler().run();

            t.Equals(getRegS32(audioDemuxCtx, 2), static_cast<int32_t>(audioPacketSize),
                     "sceMpegDemuxPssRing should consume the audio PES packet");
            t.Equals(gMpegStreamCallbackCount.load(std::memory_order_acquire), 1u,
                     "registered audio stream callback should be invoked");
            t.Equals(gMpegStreamCallbackType.load(std::memory_order_acquire), 2u,
                     "audio callback data should report PCM stream type");
            t.Equals(gMpegStreamCallbackDataAddr.load(std::memory_order_acquire), kAudioPacketAddr + 9u,
                     "audio callback data should point at PES payload");
            t.Equals(gMpegStreamCallbackLen.load(std::memory_order_acquire),
                     static_cast<uint32_t>(audioPayload.size()),
                     "audio callback data should report PES payload length");
            t.Equals(gMpegStreamCallbackUserData.load(std::memory_order_acquire), kAudioUserData,
                     "audio callback should receive registered user data");

            ps2_stubs::notifyMpegCdStreamEof();

            gMpegStreamCallbackCount.store(0u, std::memory_order_release);
            R5900Context afterEofDemuxCtx{};
            setRegU32(afterEofDemuxCtx, 4, kMpegAddr);
            setRegU32(afterEofDemuxCtx, 5, kVideoPacketAddr);
            setRegU32(afterEofDemuxCtx, 6, videoPacketSize);
            setRegU32(afterEofDemuxCtx, 7, kVideoPacketAddr);
            setRegU32(afterEofDemuxCtx, 8, videoPacketSize);
            ps2_stubs::sceMpegDemuxPssRing(rdram.data(), &afterEofDemuxCtx, &runtime);

            t.Equals(getRegS32(afterEofDemuxCtx, 2), static_cast<int32_t>(videoPacketSize),
                     "post-EOF demux should continue consuming caller data");
            t.Equals(gMpegStreamCallbackCount.load(std::memory_order_acquire), 0u,
                     "post-EOF demux should not feed callbacks again");

            R5900Context resetCtx{};
            setRegU32(resetCtx, 4, kMpegAddr);
            ps2_stubs::sceMpegReset(rdram.data(), &resetCtx, &runtime);

            gMpegStreamCallbackCount.store(0u, std::memory_order_release);
            R5900Context afterResetDemuxCtx{};
            setRegU32(afterResetDemuxCtx, 4, kMpegAddr);
            setRegU32(afterResetDemuxCtx, 5, kVideoPacketAddr);
            setRegU32(afterResetDemuxCtx, 6, videoPacketSize);
            setRegU32(afterResetDemuxCtx, 7, kVideoPacketAddr);
            setRegU32(afterResetDemuxCtx, 8, videoPacketSize);
            ps2_stubs::sceMpegDemuxPssRing(rdram.data(), &afterResetDemuxCtx, &runtime);

            t.Equals(getRegS32(afterResetDemuxCtx, 2), static_cast<int32_t>(videoPacketSize),
                     "post-EOF reset demux should still drain caller data");
            t.Equals(gMpegStreamCallbackCount.load(std::memory_order_acquire), 0u,
                     "post-EOF reset demux should not restart callbacks on stale data");

            ps2_stubs::notifyMpegCdStreamStart();

            gMpegStreamCallbackCount.store(0u, std::memory_order_release);
            prepareCallbackDispatch();
            R5900Context afterNewStreamDemuxCtx{};
            setRegU32(afterNewStreamDemuxCtx, 4, kMpegAddr);
            setRegU32(afterNewStreamDemuxCtx, 5, kVideoPacketAddr);
            setRegU32(afterNewStreamDemuxCtx, 6, videoPacketSize);
            setRegU32(afterNewStreamDemuxCtx, 7, kVideoPacketAddr);
            setRegU32(afterNewStreamDemuxCtx, 8, videoPacketSize);
            ps2_stubs::sceMpegDemuxPssRing(rdram.data(), &afterNewStreamDemuxCtx, &runtime);
            runtime.eeScheduler().run();

            t.Equals(getRegS32(afterNewStreamDemuxCtx, 2), static_cast<int32_t>(videoPacketSize),
                     "new CD stream demux should reopen an ended MPEG handle");
            t.Equals(gMpegStreamCallbackCount.load(std::memory_order_acquire), 1u,
                     "new CD stream demux should allow callbacks on a reused MPEG handle");

            constexpr uint32_t kMpegWorkAddr = 0x00130000u;
            R5900Context createCtx{};
            setRegU32(createCtx, 4, kMpegAddr);
            setRegU32(createCtx, 5, kMpegWorkAddr);
            setRegU32(createCtx, 6, 0x2000u);
            ps2_stubs::sceMpegCreate(rdram.data(), &createCtx, &runtime);
            t.IsTrue(::getRegU32(&createCtx, 2) != 0u,
                     "sceMpegCreate should reopen the MPEG handle after an ended reset");

            gMpegStreamCallbackCount.store(0u, std::memory_order_release);
            prepareCallbackDispatch();
            R5900Context afterCreateDemuxCtx{};
            setRegU32(afterCreateDemuxCtx, 4, kMpegAddr);
            setRegU32(afterCreateDemuxCtx, 5, kVideoPacketAddr);
            setRegU32(afterCreateDemuxCtx, 6, videoPacketSize);
            setRegU32(afterCreateDemuxCtx, 7, kVideoPacketAddr);
            setRegU32(afterCreateDemuxCtx, 8, videoPacketSize);
            ps2_stubs::sceMpegDemuxPssRing(rdram.data(), &afterCreateDemuxCtx, &runtime);
            runtime.eeScheduler().run();

            t.Equals(gMpegStreamCallbackCount.load(std::memory_order_acquire), 1u,
                     "new MPEG create should allow callbacks for the next stream");

            runtime.requestStop();
        });

        tc.Run("sceMpegGetPicture blocks as a typed scheduler wait and resumes on EOF", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            ps2_stubs::resetMpegStubState();
            ps2_stubs::notifyMpegCdStreamStart();
            runtime.registerFunction(kMpegWaitMainPc, testMpegWaitMain);
            runtime.registerFunction(kMpegWaitResumePc, testMpegWaitResume);
            runtime.registerFunction(kMpegWaitProducerPc, testMpegWaitProducer);
            gMpegWaitResult.store(-999, std::memory_order_release);
            gMpegWaitStage.store(0u, std::memory_order_release);

            R5900Context mainContext{};
            mainContext.pc = kMpegWaitMainPc;
            EeScheduler &ee = runtime.eeScheduler();
            ee.reset(rdram.data(), mainContext);
            const int producerId = ee.createThread(EeThreadCreateParams{
                0u, kMpegWaitProducerPc, 0u, 0u, 0u, 10, 0u});
            t.IsTrue(producerId > 1, "MPEG producer guest thread should be created");
            t.Equals(ee.startThread(producerId, 0u, mainContext, false), 0,
                     "MPEG producer guest thread should become ready");
            ee.run();

            t.Equals(gMpegWaitResult.load(std::memory_order_acquire), 0,
                     "EOF completion should resume GetPicture with success");
            t.Equals(gMpegWaitStage.load(std::memory_order_acquire), 3u,
                     "MPEG waiter should reach its continuation after the producer posts EOF");
            t.Equals(Ps2FastRead32(rdram.data(), kMpegWaitHandle + 0x00u), 320u,
                     "resumed GetPicture should publish the configured width");
            t.Equals(Ps2FastRead32(rdram.data(), kMpegWaitHandle + 0x04u), 240u,
                     "resumed GetPicture should publish the configured height");
        });

        tc.Run("sceMpegGetPicture waits for new decoder output instead of duplicating the last frame", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            ps2_stubs::resetMpegStubState();
            ps2_stubs::notifyMpegCdStreamStart();
            ps2_stubs::enqueueMpegDecodedFrameForTesting(kMpegNoDuplicateHandle);
            runtime.registerFunction(kMpegNoDuplicateMainPc, testMpegNoDuplicateMain);
            runtime.registerFunction(kMpegNoDuplicateResumePc, testMpegNoDuplicateResume);
            runtime.registerFunction(kMpegNoDuplicateProducerPc, testMpegNoDuplicateProducer);
            gMpegNoDuplicateStage.store(0u, std::memory_order_release);
            gMpegNoDuplicateProducerStage.store(0u, std::memory_order_release);

            R5900Context mainContext{};
            mainContext.pc = kMpegNoDuplicateMainPc;
            EeScheduler &ee = runtime.eeScheduler();
            ee.reset(rdram.data(), mainContext);
            const int producerId = ee.createThread(EeThreadCreateParams{
                0u, kMpegNoDuplicateProducerPc, 0u, 0u, 0u, 10, 0u});
            t.IsTrue(producerId > 1, "MPEG producer guest thread should be created");
            t.Equals(ee.startThread(producerId, 0u, mainContext, false), 0,
                     "MPEG producer guest thread should become ready");
            ee.run();

            t.Equals(gMpegNoDuplicateProducerStage.load(std::memory_order_acquire), 1u,
                     "the producer should run while the second GetPicture is waiting");
            t.Equals(gMpegNoDuplicateStage.load(std::memory_order_acquire), 3u,
                     "EOF should resume the blocked GetPicture continuation");
            t.Equals(Ps2FastRead32(rdram.data(), kMpegNoDuplicateHandle + 0x08u), 1u,
                     "only the injected decoder frame should be counted as served");
        });

        tc.Run("sceSdRemote isolates voice transfers from block streaming state", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kStackAddr = 0x00100000u;
            constexpr uint32_t kBlockBase = 0x00012340u;
            constexpr uint32_t kBlockSize = 0x00003000u;
            constexpr uint32_t kBlockPause = 0x00012740u;

            R5900Context initCtx{};
            ps2_stubs::sceSdRemoteInit(rdram.data(), &initCtx, nullptr);

            R5900Context blockCtx{};
            setRegU32(blockCtx, 29, kStackAddr);
            setRegU32(blockCtx, 4, 1u);
            setRegU32(blockCtx, 5, 0x80E0u);
            setRegU32(blockCtx, 6, 1u);
            setRegU32(blockCtx, 7, 0x13u);
            setRegU32(blockCtx, 8, kBlockBase);
            setRegU32(blockCtx, 9, kBlockSize);
            setRegU32(blockCtx, 10, kBlockPause);
            ps2_stubs::sceSdRemote(rdram.data(), &blockCtx, nullptr);

            R5900Context blockStatusCtx{};
            setRegU32(blockStatusCtx, 29, kStackAddr);
            setRegU32(blockStatusCtx, 4, 1u);
            setRegU32(blockStatusCtx, 5, 0x8100u);
            setRegU32(blockStatusCtx, 6, 1u);
            setRegU32(blockStatusCtx, 7, 0u);
            ps2_stubs::sceSdRemote(rdram.data(), &blockStatusCtx, nullptr);
            t.Equals(getRegU32(&blockStatusCtx, 2), 0x00012B40u,
                     "initial block-status poll should advance the streaming ring");

            R5900Context voiceCtx{};
            setRegU32(voiceCtx, 29, kStackAddr);
            setRegU32(voiceCtx, 4, 1u);
            setRegU32(voiceCtx, 5, 0x80D0u);
            setRegU32(voiceCtx, 6, 0u);
            setRegU32(voiceCtx, 7, 0u);
            setRegU32(voiceCtx, 8, 0x00022000u);
            setRegU32(voiceCtx, 9, 0x00004000u);
            setRegU32(voiceCtx, 10, 0x00000800u);
            ps2_stubs::sceSdRemote(rdram.data(), &voiceCtx, nullptr);
            t.Equals(getRegU32(&voiceCtx, 2), 0x00000800u,
                     "DMA voice transfer should report its transferred byte count");

            R5900Context voiceStatusCtx{};
            setRegU32(voiceStatusCtx, 29, kStackAddr);
            setRegU32(voiceStatusCtx, 4, 1u);
            setRegU32(voiceStatusCtx, 5, 0x80F0u);
            setRegU32(voiceStatusCtx, 6, 0u);
            setRegU32(voiceStatusCtx, 7, 1u);
            ps2_stubs::sceSdRemote(rdram.data(), &voiceStatusCtx, nullptr);
            t.Equals(getRegU32(&voiceStatusCtx, 2), 1u,
                     "voice-transfer status should complete independently from block position");

            ps2_stubs::sceSdRemote(rdram.data(), &blockStatusCtx, nullptr);
            t.Equals(getRegU32(&blockStatusCtx, 2), 0x00012F40u,
                     "voice transfer should not replace or advance the block-streaming ring");
        });

        tc.Run("sceSdRemote keeps block cursors and loop banks isolated per core", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kStackAddr = 0x00100000u;

            R5900Context initCtx{};
            ps2_stubs::sceSdRemoteInit(rdram.data(), &initCtx, nullptr);

            auto remote = [&](uint32_t command,
                              uint32_t core,
                              uint32_t mode,
                              uint32_t arg4 = 0u,
                              uint32_t arg5 = 0u,
                              uint32_t arg6 = 0u)
            {
                R5900Context ctx{};
                setRegU32(ctx, 29, kStackAddr);
                setRegU32(ctx, 4, 1u);
                setRegU32(ctx, 5, command);
                setRegU32(ctx, 6, core);
                setRegU32(ctx, 7, mode);
                setRegU32(ctx, 8, arg4);
                setRegU32(ctx, 9, arg5);
                setRegU32(ctx, 10, arg6);
                ps2_stubs::sceSdRemote(rdram.data(), &ctx, nullptr);
                return getRegU32(&ctx, 2);
            };

            t.Equals(remote(0x80E0u, 0u, 0x10u, 0x00010000u, 0x00001000u, 0x00010000u), 0u,
                     "core 0 block stream should start successfully");
            t.Equals(remote(0x80E0u, 1u, 0x13u, 0x00020000u, 0x00002000u, 0x00020800u), 0u,
                     "core 1 block stream should start independently");

            t.Equals(remote(0x8100u, 0u, 0u), 0x00010400u,
                     "core 0 status should advance only the core 0 cursor");
            t.Equals(remote(0x8100u, 1u, 0u), 0x00020C00u,
                     "core 1 status should retain its independent pause position");
            t.Equals(remote(0x8100u, 0u, 0u), 0x01010800u,
                     "loop status should expose the second buffer in the high byte");

            t.Equals(remote(0x80E0u, 0u, 0x02u), 0x01010800u,
                     "block STOP should return the final core 0 cursor");
            t.Equals(remote(0x8100u, 0u, 0u), 0u,
                     "stopped block status should no longer expose a live cursor");
            t.Equals(remote(0x8100u, 1u, 0u), 0x01021000u,
                     "stopping core 0 should not stop or advance core 1");

            ps2_stubs::sceSdRemoteInit(rdram.data(), &initCtx, nullptr);
            t.Equals(remote(0x8100u, 1u, 0u), 0u,
                     "sceSdRemoteInit should reset block state for both cores");
            t.Equals(remote(0x80F0u, 1u, 0u), 1u,
                     "sceSdRemoteInit should restore idle voice status to complete");
        });

        tc.Run("IPU init skips missing optional helper instead of dispatching the default trap", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};
            ctx.pc = 0x0010B470u;

            ps2_stubs::sceIpuInit(rdram.data(), &ctx, &runtime);

            t.IsFalse(runtime.isStopRequested(),
                      "sceIpuInit should tolerate the missing optional SetD4 helper");
            // The final reset strobe empties the FIFO and, being write-only, leaves IPU_CTRL reading clear.
            t.Equals(runtime.memory().read32(0x10002010u), 0u,
                     "sceIpuInit should end by resetting the IPU");
            t.Equals(runtime.memory().read32(0x10002000u), 0u,
                     "sceIpuInit should leave IPU_CMD reset after initialization");
        });

        tc.Run("IPU init executes its guest helper as a scheduler invocation", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            runtime.registerFunction(kIpuInitMainPc, testIpuInitMain);
            runtime.registerFunction(kIpuInitResumePc, testIpuInitResume);
            runtime.registerFunction(kIpuSetD4Pc, testIpuSetD4);
            gIpuSetD4Hits.store(0u, std::memory_order_release);
            gIpuSetD4Argument.store(0u, std::memory_order_release);
            gIpuInitResult.store(-999, std::memory_order_release);

            R5900Context context{};
            context.pc = kIpuInitMainPc;
            runtime.eeScheduler().reset(rdram.data(), context);
            runtime.eeScheduler().run();

            t.Equals(gIpuSetD4Hits.load(std::memory_order_acquire), 1u,
                     "the optional guest helper should execute exactly once through the dispatcher");
            t.Equals(gIpuSetD4Argument.load(std::memory_order_acquire), 1u,
                     "the invocation should receive the SetD4 enable argument");
            t.Equals(gIpuInitResult.load(std::memory_order_acquire), 0,
                     "the HLE completion should resume the preserved base context with success");
            t.Equals(runtime.memory().read32(0x10002010u), 0u,
                     "IPU initialization should leave the IPU reset once the guest invocation completes");
        });

        tc.Run("sprintf consumes EE varargs from a2 a3 t0 and preserves width formatting", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            constexpr uint32_t kDestAddr = 0x00002000u;
            constexpr uint32_t kFormatAddr = 0x00002100u;
            constexpr char kFormat[] = "rm_%1d%02d%1d.rdx";

            std::memcpy(rdram.data() + kFormatAddr, kFormat, sizeof(kFormat));
            setRegU32(ctx, 4, kDestAddr);
            setRegU32(ctx, 5, kFormatAddr);
            setRegU32(ctx, 6, 0u); // a2
            setRegU32(ctx, 7, 3u); // a3
            setRegU32(ctx, 8, 1u); // t0

            ps2_stubs::sprintf(rdram.data(), &ctx, &runtime);

            const std::string rendered(reinterpret_cast<const char *>(rdram.data() + kDestAddr));
            t.Equals(rendered, std::string("rm_0031.rdx"),
                     "sprintf should read the third variadic integer from t0 and honor %02d");
            t.Equals(getRegS32(ctx, 2), static_cast<int32_t>(rendered.size()),
                     "sprintf should return the rendered length");
        });

        tc.Run("rand follows newlib's 31-bit LCG", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            setRegU32(ctx, 4, 1u);
            ps2_stubs::srand(rdram.data(), &ctx, &runtime);
            const int32_t expected[3] = {1481765933, 1085377743, 1270216262};
            for (int32_t value : expected)
            {
                ps2_stubs::rand(rdram.data(), &ctx, &runtime);
                t.Equals(getRegS32(ctx, 2), value, "rand should return newlib's sequence for seed 1");
            }
        });

        tc.Run("vfprintf fills guest newlib string FILEs from doubleword va_list slots", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            // Layout of guest newlib snprintf's stack FILE: _p, _w and __SWR|__SSTR flags.
            constexpr uint32_t kFileAddr = 0x00003000u;
            constexpr uint32_t kDestAddr = 0x00003100u;
            constexpr uint32_t kFormatAddr = 0x00003200u;
            constexpr uint32_t kVaListAddr = 0x00003300u;
            constexpr char kFormat[] = "%s/%02d_%d.bin";
            constexpr char kDir[] = "DATA";
            constexpr uint32_t kDirAddr = 0x00003280u;
            constexpr uint32_t kRoom = 8u;

            std::memcpy(rdram.data() + kFormatAddr, kFormat, sizeof(kFormat));
            std::memcpy(rdram.data() + kDirAddr, kDir, sizeof(kDir));
            const uint32_t fileWords[] = {kDestAddr, 0u, kRoom, 0x0208u};
            std::memcpy(rdram.data() + kFileAddr, fileWords, sizeof(fileWords));
            const uint64_t slots[] = {kDirAddr, 7u, 3u};
            std::memcpy(rdram.data() + kVaListAddr, slots, sizeof(slots));
            std::memset(rdram.data() + kDestAddr, 0xAA, 16u);

            setRegU32(ctx, 4, kFileAddr);
            setRegU32(ctx, 5, kFormatAddr);
            setRegU32(ctx, 6, kVaListAddr);
            ps2_stubs::vfprintf(rdram.data(), &ctx, &runtime);

            const std::string full = "DATA/07_3.bin";
            t.Equals(getRegS32(ctx, 2), static_cast<int32_t>(full.size()),
                     "vfprintf should return the full rendered length");
            t.Equals(std::string(reinterpret_cast<const char *>(rdram.data() + kDestAddr), kRoom),
                     full.substr(0, kRoom), "vfprintf should copy at most _w bytes to _p");
            t.Equals(rdram[kDestAddr + kRoom], static_cast<uint8_t>(0xAAu),
                     "vfprintf must not write past _w; the caller NUL-terminates");
            uint32_t cursor = 0u;
            uint32_t room = 0u;
            std::memcpy(&cursor, rdram.data() + kFileAddr, 4u);
            std::memcpy(&room, rdram.data() + kFileAddr + 8u, 4u);
            t.Equals(cursor, kDestAddr + kRoom, "vfprintf should advance _p");
            t.Equals(room, 0u, "vfprintf should consume _w");
        });

        tc.Run("PMFHL and PMTHL move 32-bit words between HI/LO pipelines and a GPR", [](TestCase &t)
        {
            // MULTU leaves a 64-bit product split across LO/HI; libgcc's soft-double multiply reads it
            // back with PMFHL.LW, so every word must come from the right pipeline register.
            R5900Context ctx{};
            ctx.lo = 0xFFFFFFFF89ABCDEFull; // MULTU sign-extends each 32-bit half into LO/HI
            ctx.hi = 0x0000000001234567ull;
            ctx.lo1 = 0x00000000AAAA5555ull;
            ctx.hi1 = 0xFFFFFFFF80000000ull;

            alignas(16) uint32_t w[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(w), PS2_PMFHL_LW(&ctx));
            t.Equals(w[0], 0x89ABCDEFu, "PMFHL.LW word 0 is LO0's low word");
            t.Equals(w[1], 0x01234567u, "PMFHL.LW word 1 is HI0's low word, completing the 64-bit product");
            t.Equals(w[2], 0xAAAA5555u, "PMFHL.LW word 2 comes from LO1");
            t.Equals(w[3], 0x80000000u, "PMFHL.LW word 3 comes from HI1");

            _mm_store_si128(reinterpret_cast<__m128i *>(w), PS2_PMFHL_UW(&ctx));
            t.Equals(w[0], 0xFFFFFFFFu, "PMFHL.UW word 0 is LO0's high word");
            t.Equals(w[1], 0x00000000u, "PMFHL.UW word 1 is HI0's high word");

            alignas(16) int64_t d[2];
            _mm_store_si128(reinterpret_cast<__m128i *>(d), PS2_PMFHL_SLW(&ctx));
            t.Equals(d[0], static_cast<int64_t>(0x7FFFFFFF), "PMFHL.SLW saturates a large {HI,LO} pair");
            t.Equals(d[1], static_cast<int64_t>(-0x80000000ll), "PMFHL.SLW saturates negative pipeline-1 values");

            alignas(16) uint16_t h[8];
            _mm_store_si128(reinterpret_cast<__m128i *>(h), PS2_PMFHL_LH(&ctx));
            t.Equals(h[0], static_cast<uint16_t>(0xCDEF), "PMFHL.LH takes LO halfword 0");
            t.Equals(h[1], static_cast<uint16_t>(0xFFFF), "PMFHL.LH takes LO halfword 2");
            t.Equals(h[2], static_cast<uint16_t>(0x4567), "PMFHL.LH takes HI halfword 0");

            alignas(16) int16_t sh[8];
            _mm_store_si128(reinterpret_cast<__m128i *>(sh), PS2_PMFHL_SH(&ctx));
            t.Equals(sh[0], static_cast<int16_t>(-0x8000), "PMFHL.SH saturates negative words");
            t.Equals(sh[2], static_cast<int16_t>(0x7FFF), "PMFHL.SH saturates positive words");

            PS2_PMTHL_LW(&ctx, _mm_set_epi32(4, 3, 2, 1));
            t.Equals(ctx.lo, 0xFFFFFFFF00000001ull, "PMTHL.LW replaces only LO0's low word");
            t.Equals(ctx.hi, 0x0000000000000002ull, "PMTHL.LW replaces only HI0's low word");
            t.Equals(ctx.lo1, 0x0000000000000003ull, "PMTHL.LW writes LO1");
            t.Equals(ctx.hi1, 0xFFFFFFFF00000004ull, "PMTHL.LW writes HI1");
        });

        tc.Run("multiply-add matrix writes rd only when R5900 requires it", [](TestCase &t)
        {
            R5900Decoder decoder;
            CodeGenerator generator({}, {});

            const struct
            {
                const char *name;
                uint32_t raw;
                bool expectedRdWrite;
            } cases[] = {
                {"MULTU rd!=0", (OPCODE_SPECIAL << 26) | (2u << 21) | (3u << 16) | (11u << 11) | SPECIAL_MULTU, true},
                {"MMI MADD rd!=0", (OPCODE_MMI << 26) | (2u << 21) | (3u << 16) | (12u << 11) | MMI_MADD, true},
                {"MMI MADDU rd!=0", (OPCODE_MMI << 26) | (2u << 21) | (3u << 16) | (13u << 11) | MMI_MADDU, true},
                {"MMI MADD1 rd!=0", (OPCODE_MMI << 26) | (2u << 21) | (3u << 16) | (14u << 11) | MMI_MADD1, true},
                {"MMI MADDU1 rd!=0", (OPCODE_MMI << 26) | (2u << 21) | (3u << 16) | (15u << 11) | MMI_MADDU1, true},
                {"MMI DIVU1 rd!=0", (OPCODE_MMI << 26) | (2u << 21) | (3u << 16) | (16u << 11) | MMI_DIVU1, false},
            };

            for (size_t i = 0; i < std::size(cases); ++i)
            {
                const Instruction inst = decoder.decodeInstruction(0x2000u + static_cast<uint32_t>(i * 4u), cases[i].raw);
                const std::string generated = generator.translateInstruction(inst);
                const bool emittedRdWrite = hasSignedRdWrite(generated, inst.rd);

                t.Equals(inst.modificationInfo.modifiesGPR, cases[i].expectedRdWrite,
                         std::string("decoder rd-write metadata mismatch for ") + cases[i].name);
                t.Equals(emittedRdWrite, cases[i].expectedRdWrite,
                         std::string("codegen rd-write mismatch for ") + cases[i].name);
            }
        });

        tc.Run("SignalException marks EPC and BD for delay-slot exceptions", [](TestCase &t)
        {
            PS2Runtime runtime;
            R5900Context ctx{};

            ctx.pc = 0x2000u;
            ctx.branch_pc = 0x1FFCu;
            ctx.in_delay_slot = true;
            ctx.cop0_status = 0u;
            ctx.cop0_cause = 0u;

            runtime.SignalException(&ctx, EXCEPTION_ADDRESS_ERROR_LOAD);

            t.Equals(ctx.cop0_epc, 0x1FFCu, "delay-slot exception should capture branch_pc in EPC");
            t.IsTrue((ctx.cop0_cause & COP0_CAUSE_BD) != 0u, "delay-slot exception should set CAUSE.BD");
            t.Equals(ctx.cop0_cause & COP0_CAUSE_EXCCODE_MASK,
                     (static_cast<uint32_t>(EXCEPTION_ADDRESS_ERROR_LOAD) << 2) & COP0_CAUSE_EXCCODE_MASK,
                     "CAUSE.EXCCODE should match exception");
            t.IsTrue((ctx.cop0_status & COP0_STATUS_EXL) != 0u, "exception should set STATUS.EXL");
            t.Equals(ctx.pc, EXCEPTION_VECTOR_GENERAL, "exception should jump to general vector when BEV=0");
            t.IsFalse(ctx.in_delay_slot, "exception delivery should clear delay-slot state");
        });

        tc.Run("SignalException uses current pc without BD and honors BEV vector", [](TestCase &t)
        {
            PS2Runtime runtime;
            R5900Context ctx{};

            ctx.pc = 0x3000u;
            ctx.in_delay_slot = false;
            ctx.cop0_status = COP0_STATUS_BEV;
            ctx.cop0_cause = COP0_CAUSE_BD;

            runtime.SignalException(&ctx, EXCEPTION_ADDRESS_ERROR_STORE);

            t.Equals(ctx.cop0_epc, 0x3000u, "non-delay exception should capture current pc in EPC");
            t.IsTrue((ctx.cop0_cause & COP0_CAUSE_BD) == 0u, "non-delay exception should clear CAUSE.BD");
            t.Equals(ctx.pc, EXCEPTION_VECTOR_BOOT, "BEV=1 should route exception to boot vector");
        });

        tc.Run("handleSyscall rejects invocation in delay slot", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};
            ctx.in_delay_slot = true;

            bool threw = false;
            try
            {
                runtime.handleSyscall(rdram.data(), &ctx, 0x3Cu);
            }
            catch (const std::runtime_error &)
            {
                threw = true;
            }

            t.IsTrue(threw, "syscall from delay slot should throw to preserve block atomicity");
        });

#define PS2X_TEXT(x) #x
#define PS2X_EXPANDED_TEXT(x) PS2X_TEXT(x)
#define PS2X_PINNED(...) PinnedCode{#__VA_ARGS__, [](R5900Context *ctx, PS2Runtime *runtime) { (void)runtime; __VA_ARGS__ }}
        tc.Run("overflow-checked add/sub use unsigned arithmetic and raise Integer Overflow", [](TestCase &t)
        {
            // Signed overflow is undefined behaviour in C++, so the emitted code and the ADD32_OV/SUB32_OV
            // macros must add and subtract in unsigned types. Every signed type they name must be a cast.
            const auto onlySignedCasts = [](const std::string &code) {
                for (const char *type : {"int32_t", "int64_t"})
                {
                    for (size_t pos = code.find(type); pos != std::string::npos; pos = code.find(type, pos + 1))
                    {
                        if (pos == 0 || (code[pos - 1] != 'u' && code[pos - 1] != '('))
                            return false;
                    }
                }
                return true;
            };
            const auto withoutSpaces = [](const std::string &code) {
                std::string compact;
                for (char c : code)
                {
                    if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
                        compact += c;
                }
                return compact;
            };

            t.IsTrue(onlySignedCasts(PS2X_EXPANDED_TEXT(ADD32_OV(a, b, r, o))), "ADD32_OV should not add in a signed type");
            t.IsTrue(onlySignedCasts(PS2X_EXPANDED_TEXT(SUB32_OV(a, b, r, o))), "SUB32_OV should not subtract in a signed type");

            struct PinnedCode
            {
                const char *text;
                void (*run)(R5900Context *, PS2Runtime *);
            };
            struct Row
            {
                uint64_t rs;
                uint64_t rt;
                bool overflows;
                uint64_t result;
            };
            struct OverflowCase
            {
                const char *name;
                uint32_t raw;
                PinnedCode code;
                std::vector<Row> rows;
            };

            constexpr uint64_t kMax64 = 0x7FFFFFFFFFFFFFFFull;
            constexpr uint64_t kMin64 = 0x8000000000000000ull;
            constexpr uint64_t kMax32 = 0x000000007FFFFFFFull;
            constexpr uint64_t kMin32 = 0xFFFFFFFF80000000ull;
            constexpr uint64_t kMinus1 = 0xFFFFFFFFFFFFFFFFull;
            const uint32_t special = static_cast<uint32_t>(OPCODE_SPECIAL) << 26;

            // rd/rt is $3, rs is $4 and rt is $5. Immediate forms ignore Row::rt.
            const OverflowCase cases[] = {
                {"DADD", special | (4u << 21) | (5u << 16) | (3u << 11) | SPECIAL_DADD,
                 PS2X_PINNED({ uint64_t a = GPR_U64(ctx, 4); uint64_t b = GPR_U64(ctx, 5); uint64_t r = a + b; if ((int64_t)((a ^ r) & (b ^ r)) < 0) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_U64(ctx, 3, r); }),
                 {{kMax64, 1u, true, 0u}, {kMin64, kMinus1, true, 0u}, {kMax64, kMinus1, false, kMax64 - 1u}}},
                {"DSUB", special | (4u << 21) | (5u << 16) | (3u << 11) | SPECIAL_DSUB,
                 PS2X_PINNED({ uint64_t a = GPR_U64(ctx, 4); uint64_t b = GPR_U64(ctx, 5); uint64_t r = a - b; if ((int64_t)((a ^ b) & (a ^ r)) < 0) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_U64(ctx, 3, r); }),
                 {{kMin64, 1u, true, 0u}, {kMax64, kMinus1, true, 0u}, {0u, kMin64, true, 0u}, {kMinus1, kMin64, false, kMax64}}},
                {"DADDI +1", (static_cast<uint32_t>(OPCODE_DADDI) << 26) | (4u << 21) | (3u << 16) | 0x0001u,
                 PS2X_PINNED({ uint64_t src = GPR_U64(ctx, 4); uint64_t imm = (uint64_t)(int64_t)(int32_t)1; uint64_t res = src + imm; if ((int64_t)((src ^ res) & (imm ^ res)) < 0) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_U64(ctx, 3, res); }),
                 {{kMax64, 0u, true, 0u}, {kMinus1, 0u, false, 0u}}},
                {"DADDI -1", (static_cast<uint32_t>(OPCODE_DADDI) << 26) | (4u << 21) | (3u << 16) | 0xFFFFu,
                 PS2X_PINNED({ uint64_t src = GPR_U64(ctx, 4); uint64_t imm = (uint64_t)(int64_t)(int32_t)4294967295; uint64_t res = src + imm; if ((int64_t)((src ^ res) & (imm ^ res)) < 0) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_U64(ctx, 3, res); }),
                 {{kMin64, 0u, true, 0u}, {5u, 0u, false, 4u}}},
                {"DADDIU +1", (static_cast<uint32_t>(OPCODE_DADDIU) << 26) | (4u << 21) | (3u << 16) | 0x0001u,
                 PS2X_PINNED(SET_GPR_U64(ctx, 3, GPR_U64(ctx, 4) + (uint64_t)(int64_t)(int32_t)1);),
                 {{kMax64, 0u, false, kMin64}}},
                {"ADDI +1", (static_cast<uint32_t>(OPCODE_ADDI) << 26) | (4u << 21) | (3u << 16) | 0x0001u,
                 PS2X_PINNED({ uint32_t tmp; bool ov; ADD32_OV(GPR_U32(ctx, 4), (int32_t)1, tmp, ov); if (ov) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_S32(ctx, 3, (int32_t)tmp); }),
                 {{kMax32, 0u, true, 0u}, {kMinus1, 0u, false, 0u}}},
                {"ADDI -1", (static_cast<uint32_t>(OPCODE_ADDI) << 26) | (4u << 21) | (3u << 16) | 0xFFFFu,
                 PS2X_PINNED({ uint32_t tmp; bool ov; ADD32_OV(GPR_U32(ctx, 4), (int32_t)4294967295, tmp, ov); if (ov) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_S32(ctx, 3, (int32_t)tmp); }),
                 {{kMin32, 0u, true, 0u}, {0u, 0u, false, kMinus1}}},
                {"SUB", special | (4u << 21) | (5u << 16) | (3u << 11) | SPECIAL_SUB,
                 PS2X_PINNED({ uint32_t tmp; bool ov; SUB32_OV(GPR_U32(ctx, 4), GPR_U32(ctx, 5), tmp, ov); if (ov) runtime->SignalException(ctx, EXCEPTION_INTEGER_OVERFLOW); else SET_GPR_S32(ctx, 3, (int32_t)tmp); }),
                 {{kMin32, 1u, true, 0u}, {kMax32, kMinus1, true, 0u}, {kMinus1, kMin32, false, kMax32}}},
            };

            R5900Decoder decoder;
            CodeGenerator generator({}, {});
            PS2Runtime runtime;
            R5900Context ctx{};
            const uint64_t sentinel = 0x0123456789ABCDEFull;

            for (const OverflowCase &overflowCase : cases)
            {
                const std::string name = overflowCase.name;
                const Instruction inst = decoder.decodeInstruction(0x1000u, overflowCase.raw);
                const std::string generated = generator.translateInstruction(inst);
                t.Equals(withoutSpaces(generated), withoutSpaces(overflowCase.code.text), name + " emitted code should match the pinned code");
                t.IsTrue(onlySignedCasts(generated), name + " should not add or subtract in a signed type");

                for (const Row &row : overflowCase.rows)
                {
                    ctx = R5900Context{};
                    ctx.pc = 0x1000u;
                    ctx.r[3] = _mm_set_epi64x(0x3333333333333333LL, static_cast<int64_t>(sentinel));
                    ctx.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(row.rs));
                    ctx.r[5] = _mm_set_epi64x(0, static_cast<int64_t>(row.rt));

                    overflowCase.code.run(&ctx, &runtime);

                    const std::string label = name + " rs=" + std::to_string(row.rs) + " rt=" + std::to_string(row.rt);
                    if (row.overflows)
                    {
                        t.Equals(ctx.cop0_cause & COP0_CAUSE_EXCCODE_MASK, static_cast<uint32_t>(EXCEPTION_INTEGER_OVERFLOW) << 2,
                                 label + " should raise Integer Overflow");
                        t.Equals(ctx.cop0_epc, 0x1000u, label + " EPC should be the faulting instruction");
                        t.Equals(GPR_U64((&ctx), 3), sentinel, label + " should leave the destination unchanged");
                    }
                    else
                    {
                        t.IsTrue((ctx.cop0_status & COP0_STATUS_EXL) == 0u, label + " should not raise an exception");
                        t.Equals(GPR_U64((&ctx), 3), row.result, label + " result");
                    }
                }
            }
        });
#undef PS2X_PINNED
#undef PS2X_EXPANDED_TEXT
#undef PS2X_TEXT

        tc.Run("VIF MSCAL and MSCNT toggle DBF and keep TOPS/ITOPS coherent", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            mem.vif1_regs.base = 4u;
            mem.vif1_regs.ofst = 2u;
            mem.vif1_regs.tops = 4u;
            mem.vif1_regs.itops = 0x21u;
            mem.vif1_regs.stat &= ~(1u << 7); // DBF = 0

            uint32_t callbackPc = 0xFFFFFFFFu;
            uint32_t callbackTop = 0xFFFFFFFFu;
            uint32_t callbackItop = 0xFFFFFFFFu;
            uint32_t callbackCount = 0u;
            mem.setVu1MscalCallback([&](uint32_t startPC, uint32_t top, uint32_t itop)
            {
                callbackPc = startPC;
                callbackTop = top;
                callbackItop = itop;
                ++callbackCount;
            });

            const uint32_t mscal = makeVifCmd(0x14u, 0u, 3u); // start PC = 3 * 8
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&mscal), sizeof(mscal));

            t.Equals(callbackCount, 1u, "MSCAL should invoke VU1 callback exactly once");
            t.Equals(callbackPc, 24u, "MSCAL should pass startPC=imm*8");
            t.Equals(callbackTop, 4u, "MSCAL callback should receive current TOPS");
            t.Equals(callbackItop, 0x21u, "MSCAL callback should receive pending ITOPS");
            t.Equals(mem.vif1_regs.top, 4u, "MSCAL should latch TOP from TOPS");
            t.Equals(mem.vif1_regs.itop, 0x21u, "MSCAL should latch ITOP from ITOPS");
            t.IsTrue((mem.vif1_regs.stat & (1u << 7)) != 0u, "MSCAL should toggle DBF on");
            t.Equals(mem.vif1_regs.tops, 6u, "DBF=1 should make TOPS=BASE+OFST");

            const uint32_t mscnt = makeVifCmd(0x17u, 0u, 0u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&mscnt), sizeof(mscnt));

            t.Equals(callbackCount, 1u, "MSCNT should not invoke MSCAL callback");
            t.IsTrue((mem.vif1_regs.stat & (1u << 7)) == 0u, "MSCNT should toggle DBF back off");
            t.Equals(mem.vif1_regs.tops, 4u, "DBF=0 should make TOPS=BASE");
            t.Equals(mem.vif1_regs.top, 6u, "MSCNT should latch TOP from current TOPS before toggling");
            t.Equals(mem.vif1_regs.itop, 0x21u, "MSCNT should keep latching ITOP from ITOPS");
        });

        tc.Run("VU0 microprogram executes against VU0 code and data memory", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");
            t.IsTrue(runtime.syncCoreSubsystems(), "runtime core subsystems should bind");

            uint8_t *const code = runtime.memory().getVU0Code();
            uint8_t *const data = runtime.memory().getVU0Data();
            std::memset(code, 0, PS2_VU0_CODE_SIZE);
            std::memset(data, 0, PS2_VU0_DATA_SIZE);

            const float input[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            std::memcpy(data, input, sizeof(input));

            constexpr uint32_t kVuNop = 0x0000003Fu;
            constexpr uint32_t kVuEndNop = 0x4000003Fu;
            writeVuInstructionPair(code, 0u, makeVuLq(0xFu, 1u, 0u, 0), kVuNop);
            writeVuInstructionPair(code, 8u, 0u, makeVuAdd(0xFu, 2u, 1u, 1u));
            writeVuInstructionPair(code, 16u, makeVuSq(0xFu, 2u, 0u, 1), kVuEndNop);

            R5900Context ctx{};
            runtime.executeVU0Microprogram(runtime.memory().getRDRAM(), &ctx, 0u);

            float output[4]{};
            std::memcpy(output, data + 16u, sizeof(output));
            t.Equals(output[0], 2.0f, "VU0 output x should be doubled");
            t.Equals(output[1], 4.0f, "VU0 output y should be doubled");
            t.Equals(output[2], 6.0f, "VU0 output z should be doubled");
            t.Equals(output[3], 8.0f, "VU0 output w should be doubled");

            alignas(16) float vf2[4]{};
            _mm_storeu_ps(vf2, ctx.vu0_vf[2]);
            t.Equals(vf2[0], 2.0f, "VU0 VF2.x should copy back to CPU context");
            t.Equals(static_cast<uint32_t>(ctx.vi[0]), 0u, "VU0 VI0 should remain zero");
        });

        tc.Run("VU0 microprogram preserves the architectural RNG state", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");
            t.IsTrue(runtime.syncCoreSubsystems(), "runtime core subsystems should bind");

            uint8_t *const code = runtime.memory().getVU0Code();
            std::memset(code, 0, PS2_VU0_CODE_SIZE);
            constexpr uint32_t kVuUpperNop = 0x000002FFu;
            constexpr uint32_t kVuUpperEndNop = 0x400002FFu;
            writeVuInstructionPair(
                code, 0u,
                makeVuLowerSpecial(0x40u, 0u, 1u, 0x8u),
                kVuUpperEndNop); // RNEXT.x vf1
            writeVuInstructionPair(code, 8u, 0u, kVuUpperNop);

            constexpr uint32_t seed = 0x3FC00000u;
            const uint32_t x = (seed >> 4) & 1u;
            const uint32_t y = (seed >> 22) & 1u;
            const uint32_t expected =
                (((seed << 1) ^ x ^ y) & 0x007FFFFFu) | 0x3F800000u;
            R5900Context ctx{};
            ctx.vu0_r = _mm_castsi128_ps(
                _mm_set1_epi32(static_cast<int32_t>(seed)));
            runtime.executeVU0Microprogram(runtime.memory().getRDRAM(), &ctx, 0u);

            alignas(16) uint32_t rWords[4]{};
            _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords),
                             _mm_castps_si128(ctx.vu0_r));
            t.Equals(rWords[0], expected, "VU0 micro RNG should advance the imported R seed");
            t.Equals(rWords[1], expected, "VU0 R should remain replicated for macro-mode access");
            alignas(16) uint32_t vf1Words[4]{};
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vf1Words),
                             _mm_castps_si128(ctx.vu0_vf[1]));
            t.Equals(vf1Words[0], expected, "RNEXT should expose the same R value through VF1.x");
        });

        tc.Run("VU0 direct MicroMem writes invalidate the fixed decode cache", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");
            t.IsTrue(runtime.syncCoreSubsystems(), "runtime core subsystems should bind");

            constexpr uint32_t kVuUpperNop = 0x000002FFu;
            constexpr uint32_t kVuUpperEndNop = 0x400002FFu;
            runtime.memory().write64(
                PS2_VU0_CODE_BASE,
                packVuInstructionPair(makeVuIaddiu(1u, 0u, 1), kVuUpperEndNop));
            runtime.memory().write64(
                PS2_VU0_CODE_BASE + 8u,
                packVuInstructionPair(0u, kVuUpperNop));

            R5900Context first{};
            runtime.executeVU0Microprogram(runtime.memory().getRDRAM(), &first, 0u);
            t.Equals(static_cast<uint32_t>(first.vi[1]), 1u,
                     "first cached VU0 microprogram should execute");

            runtime.memory().write64(
                PS2_VU0_CODE_BASE,
                packVuInstructionPair(makeVuIaddiu(1u, 0u, 2), kVuUpperEndNop));
            R5900Context second{};
            runtime.executeVU0Microprogram(runtime.memory().getRDRAM(), &second, 0u);
            t.Equals(static_cast<uint32_t>(second.vi[1]), 2u,
                     "VU0 cache should rebuild after a direct MicroMem write");
        });

        tc.Run("VU0 FBRST TE gates a T-bit microprogram stop", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");
            t.IsTrue(runtime.syncCoreSubsystems(), "runtime core subsystems should bind");

            uint8_t *const code = runtime.memory().getVU0Code();
            std::memset(code, 0, PS2_VU0_CODE_SIZE);
            constexpr uint32_t kVuUpperNop = 0x000002FFu;
            writeVuInstructionPair(
                code, 0u, makeVuIaddiu(1u, 0u, 7),
                kVuUpperNop | 0x08000000u);
            writeVuInstructionPair(
                code, 8u, makeVuIaddiu(2u, 0u, 9),
                kVuUpperNop);

            R5900Context ctx{};
            ctx.vu0_fbrst = 1u << 3; // TE0
            runtime.executeVU0Microprogram(runtime.memory().getRDRAM(), &ctx, 0u);

            t.Equals(static_cast<uint32_t>(ctx.vi[1]), 7u,
                     "the T-marked instruction should execute");
            t.Equals(static_cast<uint32_t>(ctx.vi[2]), 0u,
                     "TE0 should stop VU0 before the following instruction");
            t.IsTrue((ctx.vu0_vpu_stat & (1u << 2)) != 0u,
                     "VPU-STAT should report a VU0 T-bit stop");
            t.Equals(ctx.vu0_tpc, 8u,
                     "TPC should point at the first instruction not executed");
        });

        tc.Run("GS sprite draw applies XYOFFSET and fully-outside scissor should not render", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t frame1 =
                (0ull << 0) |   // FBP
                (1ull << 16) |  // FBW
                (0ull << 24) |  // PSM CT32
                (0ull << 32);   // FBMSK

            const uint64_t zbuf1 = (1ull << 32);

            gs.writeRegister(GS_REG_FRAME_1, frame1);
            gs.writeRegister(GS_REG_ZBUF_1, zbuf1);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);

            // XYOFFSET=1,1 pixels (16.4 fixed point).
            const uint64_t xyoffset = (16ull) | (16ull << 32);
            gs.writeRegister(GS_REG_XYOFFSET_1, xyoffset);

            // Scissor initially includes pixel (1,1).
            const uint64_t scissorInside = (0ull) | (3ull << 16) | (0ull << 32) | (3ull << 48);
            gs.writeRegister(GS_REG_SCISSOR_1, scissorInside);

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_SPRITE));
            gs.writeRegister(GS_REG_RGBAQ, 0xFF3214C8ull); // RGBA=(200,20,50,255)

            // With XYOFFSET=(1,1), vertex at (2,2) draws to pixel (1,1).
            const uint64_t xyz = (32ull) | (32ull << 16) | (0ull << 32);
            gs.writeRegister(GS_REG_XYZ2, xyz);
            gs.writeRegister(GS_REG_XYZ2, xyz);

            const uint32_t insideOff = frameOffsetBytes(1u, 1u, 1u);
            t.Equals(vram[insideOff + 0u], static_cast<uint8_t>(200u), "inside draw should write R");
            t.Equals(vram[insideOff + 1u], static_cast<uint8_t>(20u), "inside draw should write G");
            t.Equals(vram[insideOff + 2u], static_cast<uint8_t>(50u), "inside draw should write B");
            t.Equals(vram[insideOff + 3u], static_cast<uint8_t>(255u), "inside draw should write A");

            std::memset(vram.data(), 0, 1024u);

            // Move scissor so target pixel is fully outside.
            const uint64_t scissorOutside = (3ull) | (4ull << 16) | (3ull << 32) | (4ull << 48);
            gs.writeRegister(GS_REG_SCISSOR_1, scissorOutside);
            gs.writeRegister(GS_REG_XYZ2, xyz);
            gs.writeRegister(GS_REG_XYZ2, xyz);

            bool anyWrite = false;
            for (size_t i = 0; i < 1024u; ++i)
            {
                if (vram[i] != 0u)
                {
                    anyWrite = true;
                    break;
                }
            }
            t.IsFalse(anyWrite, "fully-outside sprite should not render any pixel");
        });

        tc.Run("GS alpha blend uses ALPHA register FIX factor", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t frame1 =
                (0ull << 0) |   // FBP
                (1ull << 16) |  // FBW
                (0ull << 24) |  // PSM CT32
                (0ull << 32);   // FBMSK
            const uint64_t zbuf1 = (1ull << 32);
            gs.writeRegister(GS_REG_FRAME_1, frame1);
            gs.writeRegister(GS_REG_ZBUF_1, zbuf1);
            gs.writeRegister(GS_REG_SCISSOR_1, (0ull) | (4ull << 16) | (0ull << 32) | (4ull << 48));
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);

            const uint32_t pxOff = frameOffsetBytes(1u, 1u, 1u);
            vram[pxOff + 0u] = 40u;
            vram[pxOff + 1u] = 40u;
            vram[pxOff + 2u] = 40u;
            vram[pxOff + 3u] = 255u;

            // ABE on sprite prim.
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_SPRITE) | (1ull << 6));

            // ALPHA: (A-B)*FIX/128 + D
            // A=Cs(0), B=Cd(1), C=FIX(2), D=Cd(1), FIX=64.
            const uint64_t alpha = (0ull << 0) | (1ull << 2) | (2ull << 4) | (1ull << 6) | (64ull << 32);
            gs.writeRegister(GS_REG_ALPHA_1, alpha);
            gs.writeRegister(GS_REG_RGBAQ, 0xFFC8C8C8ull); // src RGB = 200

            const uint64_t xyz = (16ull) | (16ull << 16) | (0ull << 32); // pixel (1,1)
            gs.writeRegister(GS_REG_XYZ2, xyz);
            gs.writeRegister(GS_REG_XYZ2, xyz);

            // ((200 - 40) * 64 >> 7) + 40 = 120
            t.Equals(vram[pxOff + 0u], static_cast<uint8_t>(120u), "alpha blend should update R with FIX factor");
            t.Equals(vram[pxOff + 1u], static_cast<uint8_t>(120u), "alpha blend should update G with FIX factor");
            t.Equals(vram[pxOff + 2u], static_cast<uint8_t>(120u), "alpha blend should update B with FIX factor");
        });

        tc.Run("sceVu0ApplyMatrix uses libvux matrix math with the imported EE ABI", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            constexpr uint32_t kOutAddr = 0x00100000u;
            constexpr uint32_t kMatrixAddr = 0x00100040u;
            constexpr uint32_t kSrcAddr = 0x00100080u;

            const float matrix[16] = {
                1.0f, 2.0f, 3.0f, 4.0f,
                5.0f, 6.0f, 7.0f, 8.0f,
                9.0f, 10.0f, 11.0f, 12.0f,
                13.0f, 14.0f, 15.0f, 16.0f,
            };
            const float src[4] = {1.0f, 2.0f, 3.0f, 1.0f};
            std::memcpy(rdram.data() + kMatrixAddr, matrix, sizeof(matrix));
            std::memcpy(rdram.data() + kSrcAddr, src, sizeof(src));

            setRegU32(ctx, 4, kOutAddr);
            setRegU32(ctx, 5, kMatrixAddr);
            setRegU32(ctx, 6, kSrcAddr);

            ps2_stubs::sceVu0ApplyMatrix(rdram.data(), &ctx, nullptr);

            float out[4]{};
            std::memcpy(out, rdram.data() + kOutAddr, sizeof(out));
            t.Equals(out[0], 51.0f, "sceVu0ApplyMatrix should compute X with libvux layout");
            t.Equals(out[1], 58.0f, "sceVu0ApplyMatrix should compute Y with libvux layout");
            t.Equals(out[2], 65.0f, "sceVu0ApplyMatrix should compute Z with libvux layout");
            t.Equals(out[3], 72.0f, "sceVu0ApplyMatrix should compute W with libvux layout");
            t.Equals(getRegS32(ctx, 2), 0, "sceVu0ApplyMatrix should report success");
        });

        tc.Run("sceVu0TransposeMatrix transposes a 4x4 matrix with dst/src ABI", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            constexpr uint32_t kDstAddr = 0x00100100u;
            constexpr uint32_t kSrcAddr = 0x00100140u;
            const float src[16] = {
                1.0f, 2.0f, 3.0f, 4.0f,
                5.0f, 6.0f, 7.0f, 8.0f,
                9.0f, 10.0f, 11.0f, 12.0f,
                13.0f, 14.0f, 15.0f, 16.0f,
            };
            std::memcpy(rdram.data() + kSrcAddr, src, sizeof(src));

            setRegU32(ctx, 4, kDstAddr);
            setRegU32(ctx, 5, kSrcAddr);

            ps2_stubs::sceVu0TransposeMatrix(rdram.data(), &ctx, nullptr);

            float out[16]{};
            std::memcpy(out, rdram.data() + kDstAddr, sizeof(out));
            t.Equals(out[0], 1.0f, "transpose should preserve [0][0]");
            t.Equals(out[1], 5.0f, "transpose should swap row 0 col 1");
            t.Equals(out[2], 9.0f, "transpose should swap row 0 col 2");
            t.Equals(out[3], 13.0f, "transpose should swap row 0 col 3");
            t.Equals(out[4], 2.0f, "transpose should swap row 1 col 0");
            t.Equals(out[5], 6.0f, "transpose should preserve [1][1]");
            t.Equals(out[10], 11.0f, "transpose should preserve [2][2]");
            t.Equals(out[12], 4.0f, "transpose should swap row 3 col 0");
            t.Equals(out[15], 16.0f, "transpose should preserve [3][3]");
            t.Equals(getRegS32(ctx, 2), 0, "sceVu0TransposeMatrix should report success");
        });

        tc.Run("sceVif1PkReset preserves the packet base pointer and clears open tag state", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            constexpr uint32_t kStateAddr = 0x00100200u;
            constexpr uint32_t kBaseAddr = 0x00101000u;

            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, kBaseAddr);
            ps2_stubs::sceVif1PkInit(rdram.data(), &ctx, nullptr);

            const uint32_t dirtyCurrent = kBaseAddr + 0x40u;
            const uint32_t dirtyPending = 0x12345678u;
            const uint32_t dirtyDirectOpen = 0x00ABCDEFu;
            const uint32_t dirtyGifOpen = 0x00112233u;
            std::memcpy(rdram.data() + kStateAddr + 0u, &dirtyCurrent, sizeof(dirtyCurrent));
            std::memcpy(rdram.data() + kStateAddr + 8u, &dirtyPending, sizeof(dirtyPending));
            std::memcpy(rdram.data() + kStateAddr + 12u, &dirtyDirectOpen, sizeof(dirtyDirectOpen));
            std::memcpy(rdram.data() + kStateAddr + 20u, &dirtyGifOpen, sizeof(dirtyGifOpen));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkReset(rdram.data(), &ctx, nullptr);

            uint32_t current = 0u;
            uint32_t base = 0u;
            uint32_t pending = 0u;
            uint32_t directOpen = 0u;
            uint32_t gifOpen = 0u;
            std::memcpy(&current, rdram.data() + kStateAddr + 0u, sizeof(current));
            std::memcpy(&base, rdram.data() + kStateAddr + 4u, sizeof(base));
            std::memcpy(&pending, rdram.data() + kStateAddr + 8u, sizeof(pending));
            std::memcpy(&directOpen, rdram.data() + kStateAddr + 12u, sizeof(directOpen));
            std::memcpy(&gifOpen, rdram.data() + kStateAddr + 20u, sizeof(gifOpen));

            t.Equals(current, kBaseAddr, "sceVif1PkReset should restore current pointer to the packet base");
            t.Equals(base, kBaseAddr, "sceVif1PkReset should preserve the packet base pointer");
            t.Equals(pending, 0u, "sceVif1PkReset should clear pending count tracking");
            t.Equals(directOpen, 0u, "sceVif1PkReset should clear direct-code open state");
            t.Equals(gifOpen, 0u, "sceVif1PkReset should clear GIF-tag open state");
            t.Equals(::getRegU32(&ctx, 2), kBaseAddr, "sceVif1PkReset should return the packet base pointer");
        });

        tc.Run("sceVif1PkCloseDirectCode encodes DIRECT length in qwords", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            constexpr uint32_t kStateAddr = 0x00100400u;
            constexpr uint32_t kBaseAddr = 0x00102000u;

            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, kBaseAddr);
            ps2_stubs::sceVif1PkInit(rdram.data(), &ctx, nullptr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceVif1PkCnt(rdram.data(), &ctx, nullptr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceVif1PkOpenDirectCode(rdram.data(), &ctx, nullptr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, 4u); // reserve one qword worth of GIF payload
            ps2_stubs::sceVif1PkReserve(rdram.data(), &ctx, nullptr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkCloseDirectCode(rdram.data(), &ctx, nullptr);

            uint32_t directCmd = 0u;
            std::memcpy(&directCmd, rdram.data() + kBaseAddr + 12u, sizeof(directCmd));
            t.Equals(directCmd, 0x50000001u, "sceVif1PkCloseDirectCode should store a 1-QW DIRECT length");
        });
    });
}
