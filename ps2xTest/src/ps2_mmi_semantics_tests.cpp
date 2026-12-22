#include "MiniTest.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/types.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <regex>
#include <string>
#include <vector>

using namespace ps2recomp;

namespace
{
    constexpr uint8_t kRd = 3;
    constexpr uint8_t kRs = 4;
    constexpr uint8_t kRt = 5;

    // Words are listed low to high (w0..w3). Halfword n is the low (even n) or high (odd n) half of word n / 2.
    struct MmiCase
    {
        const char *name;
        uint8_t function;
        uint8_t subfunction;
        uint32_t rs[4];
        uint32_t rt[4];
        uint32_t expected[4];
    };

    __m128i loadWords(const uint32_t (&words)[4])
    {
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(words));
    }

    // The intrinsics and runtime helpers the generator may emit for these ops, so the emitted
    // expression can be evaluated on the host.
    using Unary = std::function<__m128i(__m128i)>;
    using Binary = std::function<__m128i(__m128i, __m128i)>;

    const std::map<std::string, Unary> &unaryOps()
    {
        static const std::map<std::string, Unary> ops = {
            {"PS2_PABSW", [](__m128i a) { return PS2_PABSW(a); }},
            {"PS2_PABSH", [](__m128i a) { return PS2_PABSH(a); }},
        };
        return ops;
    }

    const std::map<std::string, Binary> &binaryOps()
    {
        static const std::map<std::string, Binary> ops = {
            {"_mm_adds_epu16", [](__m128i a, __m128i b) { return _mm_adds_epu16(a, b); }},
            {"_mm_subs_epu16", [](__m128i a, __m128i b) { return _mm_subs_epu16(a, b); }},
            {"PS2_PSLLVW", [](__m128i a, __m128i b) { return PS2_PSLLVW(a, b); }},
            {"PS2_PSRLVW", [](__m128i a, __m128i b) { return PS2_PSRLVW(a, b); }},
            {"PS2_PSRAVW", [](__m128i a, __m128i b) { return PS2_PSRAVW(a, b); }},
        };
        return ops;
    }

    std::string hexWords(const uint32_t (&words)[4])
    {
        char text[64];
        std::snprintf(text, sizeof(text), "{%08x, %08x, %08x, %08x}", words[0], words[1], words[2], words[3]);
        return text;
    }

    // Translates the op with rd = 3, rs = 4, rt = 5, runs the emitted expression on the host with
    // the case's rs and rt values and compares the result with the PS2 result.
    void checkEmittedResult(TestCase &t, CodeGenerator &gen, const MmiCase &item)
    {
        Instruction inst{};
        inst.isMMI = true;
        inst.opcode = OPCODE_MMI;
        inst.function = item.function;
        inst.sa = item.subfunction;
        inst.rd = kRd;
        inst.rs = kRs;
        inst.rt = kRt;

        const std::string label = std::string(item.name) + " rs " + hexWords(item.rs) + " rt " + hexWords(item.rt);
        const std::string out = gen.translateInstruction(inst);

        static const std::regex callPattern(
            R"(SET_GPR_VEC\(ctx, 3, (\w+)\(GPR_VEC\(ctx, (\d+)\)(?:, GPR_VEC\(ctx, (\d+)\))?\)\);)");
        std::smatch match;
        if (!std::regex_search(out, match, callPattern))
        {
            t.IsTrue(false, label + ": unexpected translation: " + out);
            return;
        }

        const __m128i rs = loadWords(item.rs);
        const __m128i rt = loadWords(item.rt);
        auto operand = [&](const std::string &reg) { return std::stoi(reg) == kRs ? rs : rt; };

        const std::string op = match[1].str();
        __m128i result;
        if (!match[3].matched)
        {
            const auto it = unaryOps().find(op);
            if (it == unaryOps().end())
            {
                t.IsTrue(false, label + ": unknown operation " + op);
                return;
            }
            result = it->second(operand(match[2].str()));
        }
        else
        {
            const auto it = binaryOps().find(op);
            if (it == binaryOps().end())
            {
                t.IsTrue(false, label + ": unknown operation " + op);
                return;
            }
            result = it->second(operand(match[2].str()), operand(match[3].str()));
        }

        uint32_t words[4];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(words), result);
        t.Equals(hexWords(words), hexWords(item.expected), label + " should match the PS2");
    }
}

void register_ps2_mmi_semantics_tests()
{
    MiniTest::Case("PS2MmiSemantics", [](TestCase &tc)
    {
        // Expected values follow the EE manual and PCSX2's interpreter (pcsx2/MMI.cpp).
        tc.Run("PADDUH and PSUBUH saturate unsigned halfwords", [](TestCase &t)
        {
            CodeGenerator gen({}, {});
            // rs.h = {FFFF, 8000, 0000, 0001, 1234, FFFE, 0000, 7FFF}
            // rt.h = {0001, 8000, 0001, 0001, 0001, 0003, 0000, 0001}
            const std::vector<MmiCase> cases = {
                {"PADDUH", MMI_MMI1, MMI1_PADDUH,
                 {0x8000FFFFu, 0x00010000u, 0xFFFE1234u, 0x7FFF0000u},
                 {0x80000001u, 0x00010001u, 0x00030001u, 0x00010000u},
                 {0xFFFFFFFFu, 0x00020001u, 0xFFFF1235u, 0x80000000u}},
                {"PSUBUH", MMI_MMI1, MMI1_PSUBUH,
                 {0x8000FFFFu, 0x00010000u, 0xFFFE1234u, 0x7FFF0000u},
                 {0x80000001u, 0x00010001u, 0x00030001u, 0x00010000u},
                 {0x0000FFFEu, 0x00000000u, 0xFFFB1233u, 0x7FFE0000u}},
            };
            for (const MmiCase &item : cases)
                checkEmittedResult(t, gen, item);
        });

        tc.Run("PABSW and PABSH read rt and clamp the most negative value", [](TestCase &t)
        {
            CodeGenerator gen({}, {});
            // rs holds values that must not reach the result.
            const std::vector<MmiCase> cases = {
                {"PABSW", MMI_MMI1, MMI1_PABSW,
                 {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u},
                 {0x80000000u, 0xFFFFFFFFu, 0x00000005u, 0x80000001u},
                 {0x7FFFFFFFu, 0x00000001u, 0x00000005u, 0x7FFFFFFFu}},
                // rt.h = {8000, FFFF, 0005, 8001, 7FFF, 0000, FFFE, 8000}
                {"PABSH", MMI_MMI1, MMI1_PABSH,
                 {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u},
                 {0xFFFF8000u, 0x80010005u, 0x00007FFFu, 0x8000FFFEu},
                 {0x00017FFFu, 0x7FFF0005u, 0x00007FFFu, 0x7FFF0002u}},
            };
            for (const MmiCase &item : cases)
                checkEmittedResult(t, gen, item);
        });

        tc.Run("PSLLVW, PSRLVW and PSRAVW shift rt words 0 and 2 by rs and sign-extend to 64 bits", [](TestCase &t)
        {
            CodeGenerator gen({}, {});
            const std::vector<MmiCase> cases = {
                // Example from issue #397.
                {"PSLLVW", MMI_MMI2, MMI2_PSLLVW,
                 {1u, 0u, 4u, 0u},
                 {0x40000000u, 0u, 1u, 0u},
                 {0x80000000u, 0xFFFFFFFFu, 0x00000010u, 0u}},
                // Words 1 and 3 of both sources are ignored; the count uses its low 5 bits (36 & 31 = 4).
                {"PSLLVW", MMI_MMI2, MMI2_PSLLVW,
                 {1u, 7u, 36u, 9u},
                 {0x40000000u, 0xDEADBEEFu, 0x80000010u, 0xCAFEF00Du},
                 {0x80000000u, 0xFFFFFFFFu, 0x00000100u, 0u}},
                {"PSRLVW", MMI_MMI2, MMI2_PSRLVW,
                 {1u, 7u, 36u, 9u},
                 {0x40000000u, 0xDEADBEEFu, 0x80000010u, 0xCAFEF00Du},
                 {0x20000000u, 0u, 0x08000001u, 0u}},
                {"PSRAVW", MMI_MMI3, MMI3_PSRAVW,
                 {1u, 7u, 36u, 9u},
                 {0x40000000u, 0xDEADBEEFu, 0x80000010u, 0xCAFEF00Du},
                 {0x20000000u, 0u, 0xF8000001u, 0xFFFFFFFFu}},
                // A logical shift by 0 keeps bit 31 set, so the result is still sign-extended.
                {"PSLLVW", MMI_MMI2, MMI2_PSLLVW,
                 {0u, 0u, 31u, 0u},
                 {0x80000000u, 0u, 0xFFFFFFFFu, 0u},
                 {0x80000000u, 0xFFFFFFFFu, 0x80000000u, 0xFFFFFFFFu}},
                {"PSRLVW", MMI_MMI2, MMI2_PSRLVW,
                 {0u, 0u, 31u, 0u},
                 {0x80000000u, 0u, 0xFFFFFFFFu, 0u},
                 {0x80000000u, 0xFFFFFFFFu, 0x00000001u, 0u}},
                {"PSRAVW", MMI_MMI3, MMI3_PSRAVW,
                 {0u, 0u, 31u, 0u},
                 {0x80000000u, 0u, 0xFFFFFFFFu, 0u},
                 {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
            };
            for (const MmiCase &item : cases)
                checkEmittedResult(t, gen, item);
        });
    });
}
