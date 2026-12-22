#include "MiniTest.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2recomp/types.h"
#include "ps2_runtime_macros.h"

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace ps2recomp;

namespace
{
    constexpr uint32_t kPlusMax = 0x7FFFFFFFu;
    constexpr uint32_t kMinusMax = 0xFFFFFFFFu;
    // 2^128: the host's +Inf pattern, an ordinary number on the PS2.
    constexpr uint32_t kTwoPow128 = 0x7F800000u;

    uint32_t bitsOf(float f)
    {
        uint32_t b;
        std::memcpy(&b, &f, sizeof(b));
        return b;
    }

    float floatOf(uint32_t b)
    {
        float f;
        std::memcpy(&f, &b, sizeof(f));
        return f;
    }

    Instruction makeCop1S(uint32_t function, uint8_t fd, uint8_t fs, uint8_t ft)
    {
        Instruction inst{};
        inst.opcode = OPCODE_COP1;
        inst.rs = COP1_S;
        inst.rt = ft;
        inst.rd = fs;
        inst.sa = fd;
        inst.function = function;
        return inst;
    }

    uint32_t laneBits(__m128 v, int lane)
    {
        float lanes[4];
        _mm_storeu_ps(lanes, v);
        return bitsOf(lanes[lane]);
    }

    // VU0 macro instructions. Each test decodes a real COP2 word, translates it, and runs the
    // emitted statements on the host. The statements are pasted into the test as code (see
    // RUN_EMITTED_VU_CODE below), so the results the test checks are the results the recompiled
    // game gets. Expected values follow PCSX2's pcsx2/VUops.cpp and pcsx2/VU0.cpp unless a test
    // names a ps2autotests file, which holds results from a real PS2.
    constexpr uint32_t kDestX = 0x8;
    constexpr uint32_t kDestY = 0x4;
    constexpr uint32_t kDestZ = 0x2;
    constexpr uint32_t kDestW = 0x1;
    constexpr uint32_t kDestXYZW = 0xF;

    // Special1 table: 010010 1 dest(4) ft(5) fs(5) fd(5) function(6).
    uint32_t vuSpecial1(uint32_t function, uint32_t dest, uint32_t ft, uint32_t fs, uint32_t fd)
    {
        return (OPCODE_COP2 << 26) | (1u << 25) | (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | function;
    }

    // Special2 table: the op number's upper five bits sit in bits 6-10, its lower two in bits 0-1.
    uint32_t vuSpecial2(uint32_t op, uint32_t dest, uint32_t ft, uint32_t fs)
    {
        return (OPCODE_COP2 << 26) | (1u << 25) | (dest << 21) | (ft << 16) | (fs << 11) | ((op >> 2) << 6) | 0x3Cu |
               (op & 0x3u);
    }

    // QMFC2/CFC2/QMTC2/CTC2: 010010 format(5) rt(5) rd(5) 0 ... interlock bit 0.
    uint32_t cop2Move(uint32_t format, uint32_t rt, uint32_t rd, bool interlock = false)
    {
        return (OPCODE_COP2 << 26) | (format << 21) | (rt << 16) | (rd << 11) | (interlock ? 1u : 0u);
    }

    // Decodes the word like the recompiler does and returns the C++ it emits for it.
    std::string emitCop2(uint32_t word)
    {
        R5900Decoder decoder;
        CodeGenerator gen({}, {});
        return gen.translateInstruction(decoder.decodeInstruction(0x1000, word, false));
    }

    // Splits C++ into statements: comments, whitespace and braces are dropped, the rest is cut at ';'.
    std::vector<std::string> statementsOf(const std::string &code)
    {
        std::vector<std::string> statements;
        std::string current;
        for (size_t i = 0; i < code.size(); ++i)
        {
            if (code[i] == '/' && i + 1 < code.size() && code[i + 1] == '/')
            {
                while (i < code.size() && code[i] != '\n')
                    ++i;
                continue;
            }
            const char c = code[i];
            if (std::isspace(static_cast<unsigned char>(c)) || c == '{' || c == '}')
                continue;
            if (c == ';')
            {
                if (!current.empty())
                    statements.push_back(current);
                current.clear();
                continue;
            }
            current += c;
        }
        if (!current.empty())
            statements.push_back(current);
        return statements;
    }

    // True when the statements the test runs appear in the emitted code in the same order. The
    // emitter may add statements around them (flag updates, for example) without failing the test.
    bool emitsStatements(const std::string &emitted, const std::string &ran)
    {
        const std::vector<std::string> emittedStatements = statementsOf(emitted);
        size_t next = 0;
        for (const std::string &statement : statementsOf(ran))
        {
            while (next < emittedStatements.size() && emittedStatements[next] != statement)
                ++next;
            if (next == emittedStatements.size())
                return false;
            ++next;
        }
        return true;
    }

    void expectLaneBits(TestCase &t, __m128 v, uint32_t x, uint32_t y, uint32_t z, uint32_t w, const std::string &label)
    {
        const uint32_t want[4] = {x, y, z, w};
        for (int lane = 0; lane < 4; ++lane)
        {
            t.Equals(laneBits(v, lane), want[lane], label + " lane " + "xyzw"[lane]);
        }
    }

    void expectLanes(TestCase &t, __m128 v, float x, float y, float z, float w, const std::string &label)
    {
        expectLaneBits(t, v, bitsOf(x), bitsOf(y), bitsOf(z), bitsOf(w), label);
    }

    __m128 laneBitsVec(uint32_t x, uint32_t y, uint32_t z, uint32_t w)
    {
        return _mm_castsi128_ps(_mm_setr_epi32(static_cast<int>(x), static_cast<int>(y), static_cast<int>(z),
                                               static_cast<int>(w)));
    }

    uint32_t gprWord(const R5900Context &ctx, int reg, int word)
    {
        uint32_t words[4];
        std::memcpy(words, &ctx.r[reg], sizeof(words));
        return words[word];
    }

    struct HardwareVector
    {
        const char *op;
        uint32_t fs;
        uint32_t ft;
        uint32_t result;
        // 0: must match exactly.
        // 1: the hardware does not round to nearest (ADD.S and MUL.S drop the low bits, the divide unit has its
        //    own rule); rounding is not emulated, so the row differs in the last mantissa bit.
        // 2: an ADD.S/SUB.S/MUL.S operand has exponent 0 and a non-zero mantissa. The hardware reads it as
        //    zero; the fast path does not look for it. Not checked.
        int known;
    };

    const HardwareVector kHardwareVectors[] = {
#include "ps2_float_hw_vectors.inc"
    };

    uint32_t runHardwareOp(const HardwareVector &v)
    {
        const float fs = floatOf(v.fs);
        const float ft = floatOf(v.ft);
        const std::string op = v.op;
        if (op == "add")
            return bitsOf(FPU_ADD_S(fs, ft));
        if (op == "sub")
            return bitsOf(FPU_SUB_S(fs, ft));
        if (op == "mul")
            return bitsOf(FPU_MUL_S(fs, ft));
        if (op == "div")
            return bitsOf(FPU_DIV_S(fs, ft));
        if (op == "sqrt")
            return bitsOf(FPU_SQRT_S(fs));
        return bitsOf(FPU_RSQRT_S(fs, ft));
    }

    std::string describe(const HardwareVector &v, uint32_t got)
    {
        char text[160];
        std::snprintf(text, sizeof(text), "%s %08x, %08x: PS2 gives %08x, got %08x", v.op, v.fs, v.ft, v.result, got);
        return text;
    }
}

// Runs the statements after `emitted` on the host once the test has checked that the recompiler
// emitted the same statements in the same order. Needs `ctx` (an R5900Context pointer) in scope.
#define RUN_EMITTED_VU_CODE(t, emitted, ...)                                                          \
    do                                                                                                \
    {                                                                                                 \
        const std::string emittedVuCode = (emitted);                                                  \
        (t).IsTrue(emitsStatements(emittedVuCode, #__VA_ARGS__),                                      \
                   "the test runs statements the recompiler does not emit; emitted: " + emittedVuCode); \
        __VA_ARGS__                                                                                   \
    } while (0)

void register_ps2_float_semantics_tests()
{
    MiniTest::Case("VU0MacroSemantics", [](TestCase &tc)
    {
        tc.Run("VU0 ADD, SUB and MUL write fs op ft to the dest lanes of fd", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[2] = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
            ctx->vu0_vf[3] = _mm_setr_ps(10.0f, 20.0f, 30.0f, 40.0f);
            for (int fd = 4; fd <= 6; ++fd)
                ctx->vu0_vf[fd] = _mm_setr_ps(-1.0f, -2.0f, -3.0f, -4.0f);

            // vadd.xz vf4, vf2, vf3
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VADD, kDestX | kDestZ, 3, 2, 4)),
                __m128 res = PS2_VADD(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128i mask = _mm_set_epi32(0, -1, 0, -1);
                ctx->vu0_vf[4] = PS2_VBLEND(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 11.0f, -2.0f, 33.0f, -4.0f, "vadd.xz");

            // vsub.yw vf5, vf2, vf3
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VSUB, kDestY | kDestW, 3, 2, 5)),
                __m128 res = PS2_VSUB(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128i mask = _mm_set_epi32(-1, 0, -1, 0);
                ctx->vu0_vf[5] = PS2_VBLEND(ctx->vu0_vf[5], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[5], -1.0f, -18.0f, -3.0f, -36.0f, "vsub.yw");

            // vmul.xyzw vf6, vf2, vf3
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMUL, kDestXYZW, 3, 2, 6)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[6] = PS2_VBLEND(ctx->vu0_vf[6], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[6], 10.0f, 40.0f, 90.0f, 160.0f, "vmul.xyzw");
        });

        tc.Run("VU0 ADD, SUB and MUL broadcast one lane of ft or the Q or I register", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[2] = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
            ctx->vu0_vf[3] = _mm_setr_ps(10.0f, 20.0f, 30.0f, 40.0f);
            ctx->vu0_q = 0.5f;
            ctx->vu0_i = 3.0f;
            const __m128 old = _mm_setr_ps(-1.0f, -2.0f, -3.0f, -4.0f);

            // vaddw.xyzw vf4, vf2, vf3w
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VADDw, kDestXYZW, 3, 2, 4)),
                __m128 res = PS2_VADD(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(3,3,3,3)));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 41.0f, 42.0f, 43.0f, 44.0f, "vaddw");

            // vaddq.xyzw vf4, vf2, Q
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VADDq, kDestXYZW, 0, 2, 4)),
                __m128 res = PS2_VADD(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 1.5f, 2.5f, 3.5f, 4.5f, "vaddq");

            // vaddi.x vf4, vf2, I
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VADDi, kDestX, 0, 2, 4)),
                __m128 res = PS2_VADD(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128i mask = _mm_set_epi32(0, 0, 0, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 4.0f, -2.0f, -3.0f, -4.0f, "vaddi.x");

            // vsubx.xyzw vf4, vf2, vf3x
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VSUBx, kDestXYZW, 3, 2, 4)),
                __m128 res = PS2_VSUB(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(0,0,0,0)));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], -9.0f, -8.0f, -7.0f, -6.0f, "vsubx");

            // vsubq.xyzw vf4, vf2, Q
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VSUBq, kDestXYZW, 0, 2, 4)),
                __m128 res = PS2_VSUB(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 0.5f, 1.5f, 2.5f, 3.5f, "vsubq");

            // vsubi.yz vf4, vf2, I
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VSUBi, kDestY | kDestZ, 0, 2, 4)),
                __m128 res = PS2_VSUB(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128i mask = _mm_set_epi32(0, -1, -1, 0);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], -1.0f, -1.0f, 0.0f, -4.0f, "vsubi.yz");

            // vmuly.xyzw vf4, vf2, vf3y
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMULy, kDestXYZW, 3, 2, 4)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(1,1,1,1)));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 20.0f, 40.0f, 60.0f, 80.0f, "vmuly");

            // vmulz.xy vf4, vf2, vf3z
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMULz, kDestX | kDestY, 3, 2, 4)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(2,2,2,2)));
                __m128i mask = _mm_set_epi32(0, 0, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 30.0f, 60.0f, -3.0f, -4.0f, "vmulz.xy");

            // vmulq.xyzw vf4, vf2, Q
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMULq, kDestXYZW, 0, 2, 4)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 0.5f, 1.0f, 1.5f, 2.0f, "vmulq");

            // vmuli.w vf4, vf2, I
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMULi, kDestW, 0, 2, 4)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128i mask = _mm_set_epi32(-1, 0, 0, 0);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], -1.0f, -2.0f, -3.0f, 12.0f, "vmuli.w");
        });

        tc.Run("VU0 MADD and MSUB write ACC plus or minus fs*ft to fd and keep ACC", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[2] = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
            ctx->vu0_vf[3] = _mm_setr_ps(10.0f, 20.0f, 30.0f, 40.0f);
            ctx->vu0_acc = _mm_setr_ps(100.0f, 200.0f, 300.0f, 400.0f);
            ctx->vu0_q = 0.5f;
            ctx->vu0_i = 3.0f;

            // vmadd.xyzw vf4, vf2, vf3
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMADD, kDestXYZW, 3, 2, 4)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 110.0f, 240.0f, 390.0f, 560.0f, "vmadd");

            // vmaddz.xyzw vf4, vf2, vf3z
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMADDz, kDestXYZW, 3, 2, 4)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(2,2,2,2)));
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 130.0f, 260.0f, 390.0f, 520.0f, "vmaddz");

            // vmaddq.xyzw vf4, vf2, Q
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMADDq, kDestXYZW, 0, 2, 4)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 100.5f, 201.0f, 301.5f, 402.0f, "vmaddq");

            // vmaddi.xyzw vf4, vf2, I
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMADDi, kDestXYZW, 0, 2, 4)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 103.0f, 206.0f, 309.0f, 412.0f, "vmaddi");

            // vmsub.xyzw vf4, vf2, vf3
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMSUB, kDestXYZW, 3, 2, 4)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 90.0f, 160.0f, 210.0f, 240.0f, "vmsub");

            // vmsubw.xyzw vf4, vf2, vf3w
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMSUBw, kDestXYZW, 3, 2, 4)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(3,3,3,3)));
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 60.0f, 120.0f, 180.0f, 240.0f, "vmsubw");

            // vmsubq.xyzw vf4, vf2, Q
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMSUBq, kDestXYZW, 0, 2, 4)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 99.5f, 199.0f, 298.5f, 398.0f, "vmsubq");

            // vmsubi.yz vf4, vf2, I: x and w keep the vmsubq result
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMSUBi, kDestY | kDestZ, 0, 2, 4)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(0, -1, -1, 0);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 99.5f, 194.0f, 291.0f, 398.0f, "vmsubi.yz");

            expectLanes(t, ctx->vu0_acc, 100.0f, 200.0f, 300.0f, 400.0f, "ACC after the MADD and MSUB forms");
        });

        tc.Run("VU0 MADD saturates the product and the sum at +-max", [](TestCase &t)
        {
            // The VU has no infinity: an overflowing result is +-0x7FFFFFFF (VU User's Manual, floating point).
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[8] = laneBitsVec(kPlusMax, kPlusMax, kPlusMax, bitsOf(2.0f));
            ctx->vu0_vf[9] = _mm_setr_ps(2.0f, -2.0f, 0.5f, 3.0f);
            ctx->vu0_acc = laneBitsVec(kPlusMax, kMinusMax, kPlusMax, bitsOf(1.0f));

            // vmadd.xyzw vf10, vf8, vf9
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMADD, kDestXYZW, 9, 8, 10)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[8], ctx->vu0_vf[9]);
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[10] = _mm_blendv_ps(ctx->vu0_vf[10], res, _mm_castsi128_ps(mask)););
            // x: max + max*2, y: -max + max*-2, z: max + max/2, w: 1 + 2*3
            expectLaneBits(t, ctx->vu0_vf[10], kPlusMax, kMinusMax, kPlusMax, bitsOf(7.0f), "vmadd overflow");
        });

        tc.Run("VU0 ACC forms write fs op ft to the dest lanes of ACC", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[2] = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
            ctx->vu0_vf[3] = _mm_setr_ps(10.0f, 20.0f, 30.0f, 40.0f);
            const __m128 acc = _mm_setr_ps(100.0f, 200.0f, 300.0f, 400.0f);

            // vadda.xyzw ACC, vf2, vf3
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VADDA, kDestXYZW, 3, 2)),
                __m128 res = PS2_VADD(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 11.0f, 22.0f, 33.0f, 44.0f, "vadda");

            // vaddaw.xyzw ACC, vf2, vf3w
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VADDAw, kDestXYZW, 3, 2)),
                __m128 res = PS2_VADD(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(3,3,3,3)));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 41.0f, 42.0f, 43.0f, 44.0f, "vaddaw");

            // vsuba.xw ACC, vf2, vf3
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VSUBA, kDestX | kDestW, 3, 2)),
                __m128 res = PS2_VSUB(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, 0, 0, -1))););
            expectLanes(t, ctx->vu0_acc, -9.0f, 200.0f, 300.0f, -36.0f, "vsuba.xw");

            // vsubax.xyzw ACC, vf2, vf3x
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VSUBAx, kDestXYZW, 3, 2)),
                __m128 res = PS2_VSUB(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(0,0,0,0)));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, -9.0f, -8.0f, -7.0f, -6.0f, "vsubax");

            // vmula.yz ACC, vf2, vf3
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMULA, kDestY | kDestZ, 3, 2)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, 0))););
            expectLanes(t, ctx->vu0_acc, 100.0f, 40.0f, 90.0f, 400.0f, "vmula.yz");

            // vmulay.xyzw ACC, vf2, vf3y
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMULAy, kDestXYZW, 3, 2)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(1,1,1,1)));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 20.0f, 40.0f, 60.0f, 80.0f, "vmulay");

            // vmadda.xyzw ACC, vf2, vf3
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMADDA, kDestXYZW, 3, 2)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 110.0f, 240.0f, 390.0f, 560.0f, "vmadda");

            // vmaddaz.xyzw ACC, vf2, vf3z
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMADDAz, kDestXYZW, 3, 2)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(2,2,2,2)));
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 130.0f, 260.0f, 390.0f, 520.0f, "vmaddaz");

            // vmsuba.xyzw ACC, vf2, vf3
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMSUBA, kDestXYZW, 3, 2)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 90.0f, 160.0f, 210.0f, 240.0f, "vmsuba");

            // vmsubaw.xy ACC, vf2, vf3w
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMSUBAw, kDestX | kDestY, 3, 2)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(3,3,3,3)));
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(0, 0, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 60.0f, 120.0f, 300.0f, 400.0f, "vmsubaw.xy");
        });

        tc.Run("VU0 ACC forms with Q and I broadcast the register to every lane", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[2] = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
            ctx->vu0_q = 0.5f;
            ctx->vu0_i = 3.0f;
            const __m128 acc = _mm_setr_ps(100.0f, 200.0f, 300.0f, 400.0f);

            // vaddaq.xyzw ACC, vf2, Q
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VADDAq, kDestXYZW, 0, 2)),
                __m128 res = PS2_VADD(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 1.5f, 2.5f, 3.5f, 4.5f, "vaddaq");

            // vaddai.xyzw ACC, vf2, I
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VADDAi, kDestXYZW, 0, 2)),
                __m128 res = PS2_VADD(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 4.0f, 5.0f, 6.0f, 7.0f, "vaddai");

            // vsubaq.xyzw ACC, vf2, Q
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VSUBAq, kDestXYZW, 0, 2)),
                __m128 res = PS2_VSUB(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 0.5f, 1.5f, 2.5f, 3.5f, "vsubaq");

            // vsubai.z ACC, vf2, I
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VSUBAi, kDestZ, 0, 2)),
                __m128 res = PS2_VSUB(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(0, -1, 0, 0))););
            expectLanes(t, ctx->vu0_acc, 100.0f, 200.0f, 0.0f, 400.0f, "vsubai.z");

            // vmulaq.xyzw ACC, vf2, Q
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMULAq, kDestXYZW, 0, 2)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 0.5f, 1.0f, 1.5f, 2.0f, "vmulaq");

            // vmulai.xyzw ACC, vf2, I
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMULAi, kDestXYZW, 0, 2)),
                __m128 res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 3.0f, 6.0f, 9.0f, 12.0f, "vmulai");

            // vmaddaq.xyzw ACC, vf2, Q
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMADDAq, kDestXYZW, 0, 2)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 100.5f, 201.0f, 301.5f, 402.0f, "vmaddaq");

            // vmaddai.xyzw ACC, vf2, I
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMADDAi, kDestXYZW, 0, 2)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128 res = PS2_VADD(ctx->vu0_acc, mul_res);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 103.0f, 206.0f, 309.0f, 412.0f, "vmaddai");

            // vmsubaq.xyzw ACC, vf2, Q
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMSUBAq, kDestXYZW, 0, 2)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_q));
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 99.5f, 199.0f, 298.5f, 398.0f, "vmsubaq");

            // vmsubai.xyzw ACC, vf2, I
            ctx->vu0_acc = acc;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMSUBAi, kDestXYZW, 0, 2)),
                __m128 mul_res = PS2_VMUL(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(-1, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 97.0f, 194.0f, 291.0f, 388.0f, "vmsubai");
        });

        tc.Run("VU0 OPMULA and OPMSUB compute a cross product and leave w alone", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[2] = _mm_setr_ps(1.0f, 2.0f, 3.0f, 9.0f);
            ctx->vu0_vf[3] = _mm_setr_ps(4.0f, 5.0f, 6.0f, 9.0f);
            ctx->vu0_vf[4] = _mm_setr_ps(-1.0f, -2.0f, -3.0f, -4.0f);
            ctx->vu0_acc = _mm_setr_ps(100.0f, 200.0f, 300.0f, 777.0f);

            // vopmula.xyz ACC, vf2, vf3: ACC = (fs.y*ft.z, fs.z*ft.x, fs.x*ft.y)
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VOPMULA, kDestX | kDestY | kDestZ, 3, 2)),
                __m128 fs_yzx = _mm_shuffle_ps(ctx->vu0_vf[2], ctx->vu0_vf[2], _MM_SHUFFLE(3,0,2,1));
                __m128 ft_zxy = _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(3,1,0,2));
                __m128 res = PS2_VMUL(fs_yzx, ft_zxy);
                ctx->vu0_acc = _mm_blendv_ps(ctx->vu0_acc, res, _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1))););
            expectLanes(t, ctx->vu0_acc, 12.0f, 12.0f, 5.0f, 777.0f, "vopmula");

            // vopmsub.xyz vf4, vf3, vf2: vf4 = ACC - (vf3.y*vf2.z, vf3.z*vf2.x, vf3.x*vf2.y) = vf2 x vf3
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VOPMSUB, kDestX | kDestY | kDestZ, 2, 3, 4)),
                __m128 fs_yzx = _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(3,0,2,1));
                __m128 ft_zxy = _mm_shuffle_ps(ctx->vu0_vf[2], ctx->vu0_vf[2], _MM_SHUFFLE(3,1,0,2));
                __m128 mul_res = PS2_VMUL(fs_yzx, ft_zxy);
                __m128 res = PS2_VSUB(ctx->vu0_acc, mul_res);
                __m128i mask = _mm_set_epi32(0, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], -3.0f, 6.0f, -3.0f, -4.0f, "vopmsub");
            expectLanes(t, ctx->vu0_acc, 12.0f, 12.0f, 5.0f, 777.0f, "ACC after vopmsub");
        });

        tc.Run("VU0 MAX and MINI pick the larger or smaller value in each lane", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[2] = _mm_setr_ps(1.0f, -2.0f, 3.0f, -4.0f);
            ctx->vu0_vf[3] = _mm_setr_ps(-1.0f, 2.0f, -3.0f, 4.0f);
            ctx->vu0_i = 0.5f;
            const __m128 old = _mm_setr_ps(7.0f, 7.0f, 7.0f, 7.0f);

            // vmax.xyzw vf4, vf2, vf3
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMAX, kDestXYZW, 3, 2, 4)),
                __m128 res = _mm_max_ps(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 1.0f, 2.0f, 3.0f, 4.0f, "vmax");

            // vmaxy.xyzw vf4, vf2, vf3y
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMAXy, kDestXYZW, 3, 2, 4)),
                __m128 res = _mm_max_ps(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(1,1,1,1)));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 2.0f, 2.0f, 3.0f, 2.0f, "vmaxy");

            // vmaxi.xyz vf4, vf2, I
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMAXi, kDestX | kDestY | kDestZ, 0, 2, 4)),
                __m128 res = _mm_max_ps(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128i mask = _mm_set_epi32(0, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 1.0f, 0.5f, 3.0f, 7.0f, "vmaxi.xyz");

            // vmini.xyzw vf4, vf2, vf3
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMINI, kDestXYZW, 3, 2, 4)),
                __m128 res = _mm_min_ps(ctx->vu0_vf[2], ctx->vu0_vf[3]);
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], -1.0f, -2.0f, -3.0f, -4.0f, "vmini");

            // vminiz.xyzw vf4, vf2, vf3z
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMINIz, kDestXYZW, 3, 2, 4)),
                __m128 res = _mm_min_ps(ctx->vu0_vf[2], _mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(2,2,2,2)));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], -3.0f, -3.0f, -3.0f, -4.0f, "vminiz");

            // vminii.xw vf4, vf2, I
            ctx->vu0_vf[4] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VMINIi, kDestX | kDestW, 0, 2, 4)),
                __m128 res = _mm_min_ps(ctx->vu0_vf[2], _mm_set1_ps(ctx->vu0_i));
                __m128i mask = _mm_set_epi32(-1, 0, 0, -1);
                ctx->vu0_vf[4] = _mm_blendv_ps(ctx->vu0_vf[4], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[4], 0.5f, 7.0f, 7.0f, -4.0f, "vminii.xw");
        });

        tc.Run("VU0 ITOF converts fixed point with 0, 4, 12 and 15 fraction bits", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            const __m128 old = _mm_setr_ps(7.0f, 7.0f, 7.0f, 7.0f);

            // vitof0.xyzw vf3, vf2
            ctx->vu0_vf[2] = laneBitsVec(7u, static_cast<uint32_t>(-5), 0u, 0x00FFFFFFu);
            ctx->vu0_vf[3] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VITOF0, kDestXYZW, 3, 2)),
                __m128i src = _mm_castps_si128(ctx->vu0_vf[2]);
                __m128 res = _mm_cvtepi32_ps(src);
                res = _mm_mul_ps(res, _mm_set1_ps(1.0f));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[3], 7.0f, -5.0f, 0.0f, 16777215.0f, "vitof0");

            // vitof4.xyzw vf3, vf2
            ctx->vu0_vf[2] = laneBitsVec(16u, static_cast<uint32_t>(-40), 8u, 1u);
            ctx->vu0_vf[3] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VITOF4, kDestXYZW, 3, 2)),
                __m128i src = _mm_castps_si128(ctx->vu0_vf[2]);
                __m128 res = _mm_cvtepi32_ps(src);
                res = _mm_mul_ps(res, _mm_set1_ps(0.0625f));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[3], 1.0f, -2.5f, 0.5f, 0.0625f, "vitof4");

            // vitof12.xyzw vf3, vf2
            ctx->vu0_vf[2] = laneBitsVec(4096u, static_cast<uint32_t>(-2048), 1u, 0u);
            ctx->vu0_vf[3] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VITOF12, kDestXYZW, 3, 2)),
                __m128i src = _mm_castps_si128(ctx->vu0_vf[2]);
                __m128 res = _mm_cvtepi32_ps(src);
                res = _mm_mul_ps(res, _mm_set1_ps(0.000244140625f));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[3], 1.0f, -0.5f, 1.0f / 4096.0f, 0.0f, "vitof12");

            // vitof15.xz vf3, vf2
            ctx->vu0_vf[2] = laneBitsVec(32768u, 1u, static_cast<uint32_t>(-16384), 1u);
            ctx->vu0_vf[3] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VITOF15, kDestX | kDestZ, 3, 2)),
                __m128i src = _mm_castps_si128(ctx->vu0_vf[2]);
                __m128 res = _mm_cvtepi32_ps(src);
                res = _mm_mul_ps(res, _mm_set1_ps(3.05175781e-05f));
                __m128i mask = _mm_set_epi32(0, -1, 0, -1);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[3], 1.0f, 7.0f, -0.5f, 7.0f, "vitof15.xz");
        });

        tc.Run("VU0 MOVE, MR32 and ABS copy, rotate and clear the sign of fs into ft", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[2] = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
            const __m128 old = _mm_setr_ps(-1.0f, -2.0f, -3.0f, -4.0f);

            // vmove.yw vf3, vf2
            ctx->vu0_vf[3] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMOVE, kDestY | kDestW, 3, 2)),
                __m128i mask = _mm_set_epi32(-1, 0, -1, 0);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], ctx->vu0_vf[2], _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[3], -1.0f, 2.0f, -3.0f, 4.0f, "vmove.yw");

            // vmr32.xyzw vf3, vf2: (fs.y, fs.z, fs.w, fs.x)
            ctx->vu0_vf[3] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMR32, kDestXYZW, 3, 2)),
                __m128 res = _mm_shuffle_ps(ctx->vu0_vf[2], ctx->vu0_vf[2], _MM_SHUFFLE(0,3,2,1));
                __m128i mask = _mm_set_epi32(-1, -1, -1, -1);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[3], 2.0f, 3.0f, 4.0f, 1.0f, "vmr32");

            // vmr32.w vf3, vf2: only w, which takes fs.x
            ctx->vu0_vf[3] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMR32, kDestW, 3, 2)),
                __m128 res = _mm_shuffle_ps(ctx->vu0_vf[2], ctx->vu0_vf[2], _MM_SHUFFLE(0,3,2,1));
                __m128i mask = _mm_set_epi32(-1, 0, 0, 0);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLanes(t, ctx->vu0_vf[3], -1.0f, -2.0f, -3.0f, 1.0f, "vmr32.w");

            // vabs.xyz vf3, vf5: ABS only clears bit 31, so -max becomes +max and -0 becomes +0
            ctx->vu0_vf[5] = laneBitsVec(bitsOf(-1.5f), 0x80000000u, kMinusMax, bitsOf(-2.0f));
            ctx->vu0_vf[3] = old;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VABS, kDestX | kDestY | kDestZ, 3, 5)),
                __m128 res = _mm_and_ps(ctx->vu0_vf[5], _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
                __m128i mask = _mm_set_epi32(0, -1, -1, -1);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLaneBits(t, ctx->vu0_vf[3], bitsOf(1.5f), 0u, kPlusMax, bitsOf(-4.0f), "vabs.xyz");
        });

        tc.Run("VU0 MFIR sign-extends a VI register and MTIR takes the low 16 bits of one lane", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vi[5] = 0x8001u;
            ctx->vu0_vf[3] = laneBitsVec(0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u);

            // vmfir.xzw vf3, vi5
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMFIR, kDestX | kDestZ | kDestW, 3, 5)),
                uint32_t tmp = (uint32_t)(int32_t)(int16_t)ctx->vi[5];
                float val;
                std::memcpy(&val, &tmp, sizeof(val));
                __m128 res = _mm_set1_ps(val);
                __m128i mask = _mm_set_epi32(-1, -1, 0, -1);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLaneBits(t, ctx->vu0_vf[3], 0xFFFF8001u, 0x22222222u, 0xFFFF8001u, 0xFFFF8001u, "vmfir.xzw");

            ctx->vi[5] = 0x1234u;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMFIR, kDestY, 3, 5)),
                uint32_t tmp = (uint32_t)(int32_t)(int16_t)ctx->vi[5];
                float val;
                std::memcpy(&val, &tmp, sizeof(val));
                __m128 res = _mm_set1_ps(val);
                __m128i mask = _mm_set_epi32(0, 0, -1, 0);
                ctx->vu0_vf[3] = _mm_blendv_ps(ctx->vu0_vf[3], res, _mm_castsi128_ps(mask)););
            expectLaneBits(t, ctx->vu0_vf[3], 0xFFFF8001u, 0x00001234u, 0xFFFF8001u, 0xFFFF8001u, "vmfir.y");

            // vmtir vi6, vf2z: the fsf selector sits in bits 21-22
            ctx->vu0_vf[2] = laneBitsVec(bitsOf(1.0f), bitsOf(2.0f), 0x4321ABCDu, bitsOf(4.0f));
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial2(VU0_S2_VMTIR, 2, 6, 2)),
                uint32_t bits;
                float src = _mm_cvtss_f32(_mm_shuffle_ps(ctx->vu0_vf[2], ctx->vu0_vf[2], _MM_SHUFFLE(0,0,0,2)));
                std::memcpy(&bits, &src, sizeof(bits));
                ctx->vi[6] = (uint16_t)(bits & 0xFFFF););
            t.Equals(ctx->vi[6], static_cast<uint16_t>(0xABCD), "vmtir should take the low 16 bits of vf2z");
        });

        tc.Run("VU0 NOP and WAITQ emit no statements", [](TestCase &t)
        {
            t.IsTrue(statementsOf(emitCop2(vuSpecial2(VU0_S2_VNOP, 0, 0, 0))).empty(), "vnop should emit no statements");
            t.IsTrue(statementsOf(emitCop2(vuSpecial2(VU0_S2_VWAITQ, 0, 0, 0))).empty(),
                     "vwaitq should emit no statements");
        });

        tc.Run("VU0 integer ops wrap at 16 bits like the PS2", [](TestCase &t)
        {
            // Rows from ps2autotests tests/cpu/vu0_macro/integer.expected (results from a real PS2).
            struct IntegerRow
            {
                uint16_t vs;
                uint16_t vt;
                uint16_t add;
                uint16_t sub;
                uint16_t andResult;
                uint16_t orResult;
            };
            const IntegerRow rows[] = {
                {0x0000, 0x0001, 0x0001, 0xFFFF, 0x0000, 0x0001},
                {0x0001, 0x0001, 0x0002, 0x0000, 0x0001, 0x0001},
                {0xFFFF, 0x0001, 0x0000, 0xFFFE, 0x0001, 0xFFFF},
                {0xFFFF, 0xFFFF, 0xFFFE, 0x0000, 0xFFFF, 0xFFFF},
                {0xDEAD, 0xFFFF, 0xDEAC, 0xDEAE, 0xDEAD, 0xFFFF},
                {0xDEAD, 0x0F0F, 0xEDBC, 0xCF9E, 0x0E0D, 0xDFAF},
                {0x7FFF, 0x7FFF, 0xFFFE, 0x0000, 0x7FFF, 0x7FFF},
                {0x8000, 0x8000, 0x0000, 0x0000, 0x8000, 0x8000},
                {0x1337, 0xBEEF, 0xD226, 0x5448, 0x1227, 0xBFFF},
            };

            R5900Context context;
            R5900Context *ctx = &context;
            for (const IntegerRow &row : rows)
            {
                char label[48];
                std::snprintf(label, sizeof(label), "%04x, %04x", row.vs, row.vt);
                ctx->vi[2] = row.vs;
                ctx->vi[3] = row.vt;

                // viadd vi1, vi2, vi3
                RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VIADD, 0, 3, 2, 1)),
                    ctx->vi[1] = ctx->vi[2] + ctx->vi[3];);
                t.Equals(ctx->vi[1], row.add, std::string("viadd ") + label);

                // visub vi1, vi2, vi3
                RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VISUB, 0, 3, 2, 1)),
                    ctx->vi[1] = ctx->vi[2] - ctx->vi[3];);
                t.Equals(ctx->vi[1], row.sub, std::string("visub ") + label);

                // viand vi1, vi2, vi3
                RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VIAND, 0, 3, 2, 1)),
                    ctx->vi[1] = ctx->vi[2] & ctx->vi[3];);
                t.Equals(ctx->vi[1], row.andResult, std::string("viand ") + label);

                // vior vi1, vi2, vi3
                RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VIOR, 0, 3, 2, 1)),
                    ctx->vi[1] = ctx->vi[2] | ctx->vi[3];);
                t.Equals(ctx->vi[1], row.orResult, std::string("vior ") + label);
            }

            // viaddi vi1, vi2, imm5: the immediate is a signed 5-bit field in bits 6-10
            ctx->vi[2] = 0x7FFF;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VIADDI, 0, 1, 2, 15)),
                ctx->vi[1] = ctx->vi[2] + 15;);
            t.Equals(ctx->vi[1], static_cast<uint16_t>(0x800E), "viaddi 7fff, 15");

            ctx->vi[2] = 0x8000;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VIADDI, 0, 1, 2, 0x10)),
                ctx->vi[1] = ctx->vi[2] + -16;);
            t.Equals(ctx->vi[1], static_cast<uint16_t>(0x7FF0), "viaddi 8000, -16");

            ctx->vi[2] = 0x0001;
            RUN_EMITTED_VU_CODE(t, emitCop2(vuSpecial1(VU0_S1_VIADDI, 0, 1, 2, 0x1F)),
                ctx->vi[1] = ctx->vi[2] + -1;);
            t.Equals(ctx->vi[1], static_cast<uint16_t>(0x0000), "viaddi 1, -1");
        });

        tc.Run("QMFC2 and QMTC2 move all 128 bits with or without the interlock bit", [](TestCase &t)
        {
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->vu0_vf[7] = laneBitsVec(0x3F800000u, 0xDEADBEEFu, 0x7FFFFFFFu, 0x80000001u);
            ctx->r[6] = _mm_setr_epi32(0x01234567, static_cast<int>(0x89ABCDEFu), 0x0F0F0F0F, static_cast<int>(0xF0F0F0F0u));

            for (const bool interlock : {false, true})
            {
                const std::string form = interlock ? ".i" : ".ni";
                ctx->r[5] = _mm_setzero_si128();
                ctx->vu0_vf[8] = _mm_setzero_ps();

                // qmfc2 $5, vf7
                RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_QMFC2, 5, 7, interlock)),
                    SET_GPR_VEC(ctx, 5, _mm_castps_si128(ctx->vu0_vf[7])););
                t.Equals(gprWord(context, 5, 0), 0x3F800000u, "qmfc2" + form + " word 0");
                t.Equals(gprWord(context, 5, 1), 0xDEADBEEFu, "qmfc2" + form + " word 1");
                t.Equals(gprWord(context, 5, 2), 0x7FFFFFFFu, "qmfc2" + form + " word 2");
                t.Equals(gprWord(context, 5, 3), 0x80000001u, "qmfc2" + form + " word 3");

                // qmtc2 $6, vf8
                RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_QMTC2, 6, 8, interlock)),
                    ctx->vu0_vf[8] = _mm_castsi128_ps(GPR_VEC(ctx, 6)););
                expectLaneBits(t, ctx->vu0_vf[8], 0x01234567u, 0x89ABCDEFu, 0x0F0F0F0Fu, 0xF0F0F0F0u, "qmtc2" + form);
            }

            // qmfc2 $0, vf7 leaves $0 zero (ps2autotests tests/cpu/vu0_macro/transfer.expected)
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_QMFC2, 0, 7)),
                SET_GPR_VEC(ctx, 0, _mm_castps_si128(ctx->vu0_vf[7])););
            for (int word = 0; word < 4; ++word)
                t.Equals(gprWord(context, 0, word), 0u, "qmfc2 $0 should leave $0 zero");
        });

        tc.Run("CFC2 sign-extends the register into the low 64 bits of rt", [](TestCase &t)
        {
            // ps2autotests tests/cpu/vu0_macro/transfer.expected: after ctc2 -1 to I, cfc2 into a register
            // holding 0x12345678 in every word gives 12345678 12345678 ffffffff ffffffff (word 3 first).
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->r[5] = _mm_set1_epi32(0x12345678);
            uint32_t allOnes = 0xFFFFFFFFu;
            std::memcpy(&ctx->vu0_i, &allOnes, sizeof(allOnes));

            // cfc2 $5, vi21
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_I)),
                uint32_t bits;
                std::memcpy(&bits, &ctx->vu0_i, sizeof(bits));
                SET_GPR_U32(ctx, 5, bits););
            t.Equals(gprWord(context, 5, 0), 0xFFFFFFFFu, "cfc2 I word 0");
            t.Equals(gprWord(context, 5, 1), 0xFFFFFFFFu, "cfc2 I word 1");
            t.Equals(gprWord(context, 5, 2), 0x12345678u, "cfc2 I word 2");
            t.Equals(gprWord(context, 5, 3), 0x12345678u, "cfc2 I word 3");

            // cfc2 $0, vi21 leaves $0 zero
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 0, VU0_CR_I)),
                uint32_t bits;
                std::memcpy(&bits, &ctx->vu0_i, sizeof(bits));
                SET_GPR_U32(ctx, 0, bits););
            t.Equals(gprWord(context, 0, 0), 0u, "cfc2 $0 should leave $0 zero");

            // cfc2 $5, vi3 with the interlock bit: a VI register reads back zero-extended
            ctx->vi[3] = 0x8000u;
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, 3, true)),
                SET_GPR_U32(ctx, 5, static_cast<uint32_t>(ctx->vi[3])););
            t.Equals(gprWord(context, 5, 0), 0x00008000u, "cfc2 vi3 word 0");
            t.Equals(gprWord(context, 5, 1), 0u, "cfc2 vi3 word 1");

            // cfc2 $5, vi22 reads Q
            ctx->vu0_q = -2.5f;
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_Q)),
                uint32_t bits;
                std::memcpy(&bits, &ctx->vu0_q, sizeof(bits));
                SET_GPR_U32(ctx, 5, bits););
            t.Equals(gprWord(context, 5, 0), bitsOf(-2.5f), "cfc2 Q word 0");
            t.Equals(gprWord(context, 5, 1), 0xFFFFFFFFu, "cfc2 Q word 1");
        });

        tc.Run("CTC2 then CFC2 reads back what the PS2 reads back", [](TestCase &t)
        {
            // ps2autotests tests/cpu/vu0_macro/transfer.expected writes -1 with ctc2 and reads it back with cfc2.
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->r[4] = _mm_set1_epi32(-1);

            // vi00 stays 0
            t.IsTrue(statementsOf(emitCop2(cop2Move(COP2_CTC2, 4, 0))).empty(), "ctc2 to vi00 should emit no statements");
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, 0)),
                SET_GPR_U32(ctx, 5, static_cast<uint32_t>(ctx->vi[0])););
            t.Equals(GPR_U32(ctx, 5), 0u, "ctc2 -> vi00");

            // vi01 keeps 16 bits
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CTC2, 4, 1)),
                ctx->vi[1] = static_cast<uint16_t>(GPR_U32(ctx, 4)););
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, 1)),
                SET_GPR_U32(ctx, 5, static_cast<uint32_t>(ctx->vi[1])););
            t.Equals(GPR_U32(ctx, 5), 0x0000FFFFu, "ctc2 -> vi01");

            // vi17 (MAC) is read-only
            t.IsTrue(statementsOf(emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_MAC))).empty(),
                     "ctc2 to the MAC flags should emit no statements");
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_MAC)),
                SET_GPR_U32(ctx, 5, ctx->vu0_mac_flags););
            t.Equals(GPR_U32(ctx, 5), 0u, "ctc2 -> vi17");

            // vi18 (CLIP) keeps 24 bits
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_CLIP)),
                ctx->vu0_clip_flags = GPR_U32(ctx, 4) & 0x00FFFFFFu;);
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_CLIP)),
                SET_GPR_U32(ctx, 5, ctx->vu0_clip_flags & 0x00FFFFFFu););
            t.Equals(GPR_U32(ctx, 5), 0x00FFFFFFu, "ctc2 -> vi18");

            // vi21 (I) and vi22 (Q) keep 32 bits
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_I)),
                uint32_t tmp = GPR_U32(ctx, 4);
                std::memcpy(&ctx->vu0_i, &tmp, sizeof(tmp)););
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_I)),
                uint32_t bits;
                std::memcpy(&bits, &ctx->vu0_i, sizeof(bits));
                SET_GPR_U32(ctx, 5, bits););
            t.Equals(GPR_U32(ctx, 5), 0xFFFFFFFFu, "ctc2 -> vi21");

            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_Q)),
                uint32_t tmp = GPR_U32(ctx, 4);
                std::memcpy(&ctx->vu0_q, &tmp, sizeof(tmp)););
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_Q)),
                uint32_t bits;
                std::memcpy(&bits, &ctx->vu0_q, sizeof(bits));
                SET_GPR_U32(ctx, 5, bits););
            t.Equals(GPR_U32(ctx, 5), 0xFFFFFFFFu, "ctc2 -> vi22");

            // vi29 (VPU-STAT) is read-only
            t.IsTrue(statementsOf(emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_VPU_STAT))).empty(),
                     "ctc2 to VPU-STAT should emit no statements");
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_VPU_STAT)),
                SET_GPR_U32(ctx, 5, ctx->vu0_vpu_stat););
            t.Equals(GPR_U32(ctx, 5), 0u, "ctc2 -> vi29");
        });

        tc.Run("VCALLMS starts the VU0 microprogram at imm15 * 8", [](TestCase &t)
        {
            // vcallms 0x100: imm15 = 0x20 sits in bits 6-20. Running it needs a VU0 microprogram, so only the
            // start address is checked here.
            const std::string code = emitCop2((OPCODE_COP2 << 26) | (1u << 25) | (0x20u << 6) | VU0_S1_VCALLMS);
            t.IsTrue(code.find("ctx->vu0_tpc = 0x100;") != std::string::npos, "vcallms should set TPC to 0x100: " + code);
            t.IsTrue(code.find("executeVU0Microprogram(rdram, ctx, 0x100)") != std::string::npos,
                     "vcallms should start the microprogram at 0x100: " + code);
        });

        tc.Run("VU0 integer ops to vi0 leave vi0 zero", [](TestCase &t)
        {
            // ps2autotests tests/cpu/vu0_macro/integer.expected: every "-> $0" row reads back 0000.
            const uint32_t words[] = {
                vuSpecial1(VU0_S1_VIADD, 0, 3, 2, 0),
                vuSpecial1(VU0_S1_VISUB, 0, 3, 2, 0),
                vuSpecial1(VU0_S1_VIAND, 0, 3, 2, 0),
                vuSpecial1(VU0_S1_VIOR, 0, 3, 2, 0),
                vuSpecial1(VU0_S1_VIADDI, 0, 0, 2, 3),
            };
            for (const uint32_t word : words)
            {
                const std::string code = emitCop2(word);
                t.IsTrue(statementsOf(code).empty(), "a write to vi0 should emit no statements: " + code);
            }
        });

        tc.Run("CTC2 to STATUS, CMSAR0 and CMSAR1 keeps only the writable bits", [](TestCase &t)
        {
            // ps2autotests tests/cpu/vu0_macro/transfer.expected: after ctc2 -1, cfc2 reads back
            // 00000fc0 from vi16 (STATUS), 0000ffff from vi27 (CMSAR0) and 0000ffff from vi31 (CMSAR1).
            // pcsx2/VU0.cpp keeps the low six STATUS bits, which the VU sets itself: (old & 0x3F) | (rt & 0xFC0).
            R5900Context context;
            R5900Context *ctx = &context;
            ctx->r[4] = _mm_set1_epi32(-1);
            ctx->vu0_status = 0x0025u;

            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_STATUS)),
                ctx->vu0_status = static_cast<uint16_t>((ctx->vu0_status & 0x003Fu) | (GPR_U32(ctx, 4) & 0x0FC0u)););
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_STATUS)),
                SET_GPR_U32(ctx, 5, ctx->vu0_status););
            t.Equals(GPR_U32(ctx, 5), 0x00000FE5u, "ctc2 -> vi16 should keep the VU-set low bits and the writable sticky bits");

            ctx->vu0_status = 0u;
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_STATUS)),
                ctx->vu0_status = static_cast<uint16_t>((ctx->vu0_status & 0x003Fu) | (GPR_U32(ctx, 4) & 0x0FC0u)););
            t.Equals(static_cast<uint32_t>(ctx->vu0_status), 0x00000FC0u, "ctc2 -1 -> vi16");

            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_CMSAR0)),
                ctx->vu0_cmsar0 = GPR_U32(ctx, 4) & 0xFFFFu;);
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_CMSAR0)),
                SET_GPR_U32(ctx, 5, ctx->vu0_cmsar0););
            t.Equals(GPR_U32(ctx, 5), 0x0000FFFFu, "ctc2 -> vi27");

            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CTC2, 4, VU0_CR_CMSAR1)),
                ctx->vu0_cmsar1 = GPR_U32(ctx, 4) & 0xFFFFu;);
            RUN_EMITTED_VU_CODE(t, emitCop2(cop2Move(COP2_CFC2, 5, VU0_CR_CMSAR1)),
                SET_GPR_U32(ctx, 5, ctx->vu0_cmsar1););
            t.Equals(GPR_U32(ctx, 5), 0x0000FFFFu, "ctc2 -> vi31");
        });
    });

    MiniTest::Case("PS2FloatSemantics", [](TestCase &tc)
    {
        tc.Run("FPU results match the PS2 hardware results from ps2autotests", [](TestCase &t)
        {
            for (const HardwareVector &v : kHardwareVectors)
            {
                if (v.known == 2)
                    continue;
                const uint32_t got = runHardwareOp(v);
                if (v.known == 1)
                {
                    const uint32_t distance = got > v.result ? got - v.result : v.result - got;
                    t.IsTrue(distance == 1u, describe(v, got));
                }
                else
                {
                    t.Equals(got, v.result, describe(v, got));
                }
            }
        });

        tc.Run("exponent 255 is an ordinary exponent, not Inf or NaN", [](TestCase &t)
        {
            const float twoPow128 = floatOf(kTwoPow128);
            t.Equals(bitsOf(FPU_ADD_S(twoPow128, 0.0f)), kTwoPow128, "2^128 + 0 should stay 2^128");
            t.Equals(bitsOf(FPU_MUL_S(twoPow128, 0.5f)), 0x7F000000u, "2^128 * 0.5 should be 2^127");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x7F000000u), 2.0f)), kTwoPow128, "2^127 * 2 should be 2^128, not saturated");
            t.Equals(bitsOf(FPU_ADD_S(floatOf(0x7F000000u), floatOf(0x7F000000u))), kTwoPow128, "2^127 + 2^127 should be 2^128");
            t.Equals(bitsOf(FPU_SUB_S(floatOf(0x7FC00000u), twoPow128)), 0x7F000000u, "1.5*2^128 - 2^128 should be 2^127");
            t.Equals(bitsOf(FPU_DIV_S(floatOf(0x7FC00000u), 3.0f)), 0x7F000000u, "1.5*2^128 / 3 should be 2^127");
            t.Equals(bitsOf(FPU_SQRT_S(twoPow128)), 0x5F800000u, "sqrt(2^128) should be 2^64");
        });

        tc.Run("FPU results saturate at 0x7FFFFFFF and flush below 2^-126", [](TestCase &t)
        {
            const float maxf = floatOf(kPlusMax);
            const float minf = floatOf(kMinusMax);
            t.Equals(bitsOf(FPU_ADD_S(maxf, maxf)), kPlusMax, "max + max should saturate to +max");
            t.Equals(bitsOf(FPU_ADD_S(minf, minf)), kMinusMax, "-max + -max should saturate to -max");
            t.Equals(bitsOf(FPU_SUB_S(maxf, minf)), kPlusMax, "max - (-max) should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(maxf, 2.0f)), kPlusMax, "max * 2 should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(maxf, -2.0f)), kMinusMax, "max * -2 should saturate to -max");
            t.Equals(bitsOf(FPU_DIV_S(maxf, 0.5f)), kPlusMax, "max / 0.5 should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x00800000u), 0.5f)), 0x00000000u, "2^-126 * 0.5 should flush to +0");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x80800000u), 0.5f)), 0x80000000u, "-2^-126 * 0.5 should flush to -0");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x00000001u), 1.0f)), 0x00000000u, "a result with exponent 0 should flush to +0");
            t.Equals(bitsOf(FPU_ADD_S(1.0f, 2.0f)), bitsOf(3.0f), "ordinary addition should be unchanged");
            t.Equals(bitsOf(FPU_MUL_S(1.5f, 4.0f)), bitsOf(6.0f), "ordinary multiplication should be unchanged");
        });

        tc.Run("FPU DIV.S by zero gives +-max with the sign of fs xor ft", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_DIV_S(1.0f, 0.0f)), kPlusMax, "1/+0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(-1.0f, 0.0f)), kMinusMax, "-1/+0 should be -max");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, -0.0f)), kMinusMax, "1/-0 should be -max");
            t.Equals(bitsOf(FPU_DIV_S(-1.0f, -0.0f)), kPlusMax, "-1/-0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(0.0f, 0.0f)), kPlusMax, "0/0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, floatOf(0x00000001u))), kPlusMax, "an exponent-0 divisor should count as zero");
            t.Equals(bitsOf(FPU_DIV_S(6.0f, 3.0f)), bitsOf(2.0f), "ordinary division should be unchanged");
        });

        tc.Run("FPU RSQRT.S computes fs / sqrt(|ft|) and takes the sign of fs alone on a zero ft", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_RSQRT_S(4.0f, 16.0f)), bitsOf(1.0f), "4 / sqrt(16) should be 1");
            t.Equals(bitsOf(FPU_RSQRT_S(1.0f, 4.0f)), bitsOf(0.5f), "1 / sqrt(4) should be 0.5");
            t.Equals(bitsOf(FPU_RSQRT_S(1.0f, -4.0f)), bitsOf(0.5f), "the sign of the radicand should be ignored");
            t.Equals(bitsOf(FPU_RSQRT_S(2.0f, 0.0f)), kPlusMax, "x / sqrt(+0) should be +max");
            t.Equals(bitsOf(FPU_RSQRT_S(2.0f, -0.0f)), kPlusMax, "x / sqrt(-0) should be +max: the sign of ft is ignored");
            t.Equals(bitsOf(FPU_RSQRT_S(-2.0f, 0.0f)), kMinusMax, "-x / sqrt(+0) should be -max");
            t.Equals(bitsOf(FPU_RSQRT_S(-2.0f, -0.0f)), kMinusMax, "-x / sqrt(-0) should be -max");
        });

        tc.Run("FPU SQRT.S takes the square root of the magnitude", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_SQRT_S(16.0f)), bitsOf(4.0f), "sqrt(16) should be 4");
            t.Equals(bitsOf(FPU_SQRT_S(-16.0f)), bitsOf(4.0f), "sqrt(-16) should be 4");
            t.Equals(bitsOf(FPU_SQRT_S(-0.0f)), bitsOf(0.0f), "sqrt(-0) should be +0");
        });

        tc.Run("VU vector ADD/SUB/MUL follow the same rules in every lane", [](TestCase &t)
        {
            // _mm_set_ps lists lanes 3..0
            const __m128 a = _mm_set_ps(1.0f, floatOf(kTwoPow128), floatOf(kMinusMax), floatOf(kPlusMax));
            const __m128 b = _mm_set_ps(2.0f, 1.0f, floatOf(kMinusMax), floatOf(kPlusMax));

            const __m128 sum = PS2_VADD(a, b);
            t.Equals(laneBits(sum, 0), kPlusMax, "lane 0: max + max should saturate to +max");
            t.Equals(laneBits(sum, 1), kMinusMax, "lane 1: -max + -max should saturate to -max");
            t.Equals(laneBits(sum, 2), kTwoPow128, "lane 2: 2^128 + 1 should stay 2^128");
            t.Equals(laneBits(sum, 3), bitsOf(3.0f), "lane 3: 1 + 2 should be 3");

            const __m128 diff = PS2_VSUB(a, b);
            t.Equals(laneBits(diff, 0), bitsOf(0.0f), "lane 0: max - max should be 0");
            t.Equals(laneBits(diff, 2), kTwoPow128, "lane 2: 2^128 - 1 should stay 2^128");
            t.Equals(laneBits(diff, 3), bitsOf(-1.0f), "lane 3: 1 - 2 should be -1");

            const __m128 prod = PS2_VMUL(a, b);
            t.Equals(laneBits(prod, 0), kPlusMax, "lane 0: max * max should saturate to +max");
            t.Equals(laneBits(prod, 1), kPlusMax, "lane 1: -max * -max should saturate to +max");
            t.Equals(laneBits(prod, 2), kTwoPow128, "lane 2: 2^128 * 1 should stay 2^128");
            t.Equals(laneBits(prod, 3), bitsOf(2.0f), "lane 3: 1 * 2 should be 2");

            const __m128 tiny = _mm_set_ps(1.0f, floatOf(0x80800000u), floatOf(0x00800000u), 3.0f);
            const __m128 half = _mm_set1_ps(0.5f);
            const __m128 flushed = PS2_VMUL(tiny, half);
            t.Equals(laneBits(flushed, 0), bitsOf(1.5f), "lane 0: 3 * 0.5 should be 1.5");
            t.Equals(laneBits(flushed, 1), 0x00000000u, "lane 1: 2^-126 * 0.5 should flush to +0");
            t.Equals(laneBits(flushed, 2), 0x80000000u, "lane 2: -2^-126 * 0.5 should flush to -0");
            t.Equals(laneBits(flushed, 3), bitsOf(0.5f), "lane 3: 1 * 0.5 should be 0.5");
        });

        tc.Run("DIV.S and RSQRT.S translate to the PS2 semantics helpers", [](TestCase &t)
        {
            CodeGenerator gen({}, {});

            // fd = f2, fs = f3, ft = f4 (all distinct so a wrong operand shows up)
            const std::string div = gen.translateInstruction(makeCop1S(COP1_S_DIV, 2, 3, 4));
            t.IsTrue(div.find("ctx->f[2] = FPU_DIV_S(ctx->f[3], ctx->f[4])") != std::string::npos,
                     "DIV.S should write fs / ft to fd but got: " + div);
            t.IsTrue(div.find("INFINITY") == std::string::npos, "DIV.S must not produce IEEE infinity but got: " + div);

            const std::string rsqrt = gen.translateInstruction(makeCop1S(COP1_S_RSQRT, 2, 3, 4));
            t.IsTrue(rsqrt.find("ctx->f[2] = FPU_RSQRT_S(ctx->f[3], ctx->f[4])") != std::string::npos,
                     "RSQRT.S should compute fs / sqrt(ft) but got: " + rsqrt);
        });

        tc.Run("FCR reads and writes match the hardware results from ps2autotests", [](TestCase &t)
        {
            // Expected values from ps2autotests tests/cpu/ee_fpu/fcr.expected.
            t.Equals(ps2_fcr_read(0u, 0u), 0x00002E30u, "FCR0 should read the FPU revision");
            t.Equals(ps2_fcr_read(15u, 0u), 0x00002E30u, "FCR15 should read the FPU revision");
            t.Equals(ps2_fcr_read(31u, 0u), 0x01000001u, "a cleared FCR31 should read 0x01000001");
            t.Equals(ps2_fcr_read(16u, 0x7Cu & PS2_FCR31_WRITABLE), 0x01000079u, "FCR16 should read FCR31");

            const struct
            {
                uint32_t written;
                uint32_t read;
            } writes[] = {
                {0x00000003u, 0x01000001u}, // rounding mode
                {0x0000007Cu, 0x01000079u}, // sticky flags
                {0x00000F80u, 0x01000001u}, // enables
                {0x0001F000u, 0x0101C001u}, // cause
                {0x00020000u, 0x01020001u}, // I
                {0x01000000u, 0x01000001u}, // FS
                {0x00800000u, 0x01800001u}, // C
                {0xFE000000u, 0x01000001u}, // FCC1-7
                {0x001C0000u, 0x01000001u}, // unknown
            };
            for (const auto &w : writes)
            {
                t.Equals(ps2_fcr_read(31u, w.written & PS2_FCR31_WRITABLE), w.read,
                         "CTC1 then CFC1 of FCR31 should match the hardware");
            }
        });

        tc.Run("DIV.S, SQRT.S and RSQRT.S set the FCR31 flags the hardware sets", [](TestCase &t)
        {
            // sqrt(-1), 0/0 and 1/0 from ps2autotests tests/cpu/ee_fpu/fcr.expected.
            uint32_t fcr31 = 0u;
            ps2_fsqrt_flags(fcr31, -1.0f);
            t.Equals(ps2_fcr_read(31u, fcr31), 0x01020041u, "sqrt(-1) should set I and SI");

            fcr31 = 0u;
            ps2_fdiv_flags(fcr31, 0.0f, 0.0f);
            t.Equals(ps2_fcr_read(31u, fcr31), 0x01020041u, "0/0 should set I and SI");

            fcr31 = 0u;
            ps2_fdiv_flags(fcr31, 1.0f, 0.0f);
            t.Equals(ps2_fcr_read(31u, fcr31), 0x01010021u, "1/0 should set D and SD");

            // A later valid division clears I and D but keeps the sticky flags.
            ps2_fdiv_flags(fcr31, 1.0f, 2.0f);
            t.Equals(fcr31, PS2_FCR31_SD, "a valid DIV.S should clear D and keep SD");

            // A zero exponent counts as zero, so a denormal divisor is a division by zero.
            fcr31 = 0u;
            ps2_fdiv_flags(fcr31, 1.0f, floatOf(0x00000001u));
            t.Equals(fcr31, PS2_FCR31_D | PS2_FCR31_SD, "a denormal divisor should set D and SD");

            fcr31 = 0u;
            ps2_frsqrt_flags(fcr31, 1.0f, 0.0f);
            t.Equals(fcr31, PS2_FCR31_D | PS2_FCR31_SD, "RSQRT.S 1/sqrt(0) should set D and SD");

            fcr31 = 0u;
            ps2_frsqrt_flags(fcr31, 1.0f, -4.0f);
            t.Equals(fcr31, PS2_FCR31_I | PS2_FCR31_SI, "RSQRT.S of a negative ft should set I and SI");

            fcr31 = PS2_FCR31_I | PS2_FCR31_D;
            ps2_fsqrt_flags(fcr31, 4.0f);
            t.Equals(fcr31, 0u, "a valid SQRT.S should clear I and D");
        });

        tc.Run("DIV.S, SQRT.S and RSQRT.S update FCR31 before writing fd", [](TestCase &t)
        {
            CodeGenerator gen({}, {});

            // fd = fs, so the flags must be computed from the operands before fd is overwritten.
            const std::string div = gen.translateInstruction(makeCop1S(COP1_S_DIV, 3, 3, 4));
            const size_t divFlags = div.find("ps2_fdiv_flags(ctx->fcr31, ctx->f[3], ctx->f[4])");
            t.IsTrue(divFlags != std::string::npos, "DIV.S should update the flags but got: " + div);
            t.IsTrue(divFlags < div.find("ctx->f[3] = FPU_DIV_S"), "DIV.S should set the flags first but got: " + div);
            t.IsTrue(div.find("0x100000") == std::string::npos, "DIV.S must not set bit 20 but got: " + div);

            Instruction sqrt = makeCop1S(COP1_S_SQRT, 4, 0, 4);
            const std::string sqrtCode = gen.translateInstruction(sqrt);
            const size_t sqrtFlags = sqrtCode.find("ps2_fsqrt_flags(ctx->fcr31, ctx->f[4])");
            t.IsTrue(sqrtFlags != std::string::npos, "SQRT.S should update the flags but got: " + sqrtCode);
            t.IsTrue(sqrtFlags < sqrtCode.find("ctx->f[4] = FPU_SQRT_S"), "SQRT.S should set the flags first but got: " + sqrtCode);

            const std::string rsqrt = gen.translateInstruction(makeCop1S(COP1_S_RSQRT, 4, 3, 4));
            const size_t rsqrtFlags = rsqrt.find("ps2_frsqrt_flags(ctx->fcr31, ctx->f[3], ctx->f[4])");
            t.IsTrue(rsqrtFlags != std::string::npos, "RSQRT.S should update the flags but got: " + rsqrt);
            t.IsTrue(rsqrtFlags < rsqrt.find("ctx->f[4] = FPU_RSQRT_S"), "RSQRT.S should set the flags first but got: " + rsqrt);
        });

        tc.Run("FPU CVT.S.W rounds toward zero like the hardware", [](TestCase &t)
        {
            // Inputs and results from ps2autotests tests/cpu/ee_fpu/convert.expected (cvt.s.w).
            const struct
            {
                uint32_t input;
                uint32_t result;
            } cases[] = {
                {0x00000000u, 0x00000000u}, {0x80000000u, 0xCF000000u}, {0x3F800000u, 0x4E7E0000u},
                {0x40000000u, 0x4E800000u}, {0x40400000u, 0x4E808000u}, {0x7FFFFFFFu, 0x4EFFFFFFu},
                {0xFFFFFFFFu, 0xBF800000u}, {0x7F800000u, 0x4EFF0000u}, {0xFF800000u, 0xCB000000u},
                {0x00000005u, 0x40A00000u}, {0x0000FFFFu, 0x477FFF00u}, {0x4F000000u, 0x4E9E0000u},
                {0xCF000000u, 0xCE440000u}, {0x4EFFFFFFu, 0x4E9DFFFFu}, {0xCEFFFFFFu, 0xCE440000u},
                {0x3FBEB852u, 0x4E7EFAE1u}, {0x3FC00000u, 0x4E7F0000u}, {0x3FC147AEu, 0x4E7F051Eu},
                {0xBFBEB852u, 0xCE80828Fu}, {0xBFC00000u, 0xCE808000u}, {0xBFC147AEu, 0xCE807D70u},
                {0x3FFFFFFFu, 0x4E7FFFFFu}, {0x7F800001u, 0x4EFF0000u}, {0x00000001u, 0x3F800000u},
                {0x00001337u, 0x4599B800u}, {0xDEADBEEFu, 0xCE054904u},
            };
            for (const auto &c : cases)
            {
                char message[96];
                std::snprintf(message, sizeof(message), "cvt.s.w %08x", c.input);
                t.Equals(bitsOf(FPU_CVT_S_W(static_cast<int32_t>(c.input))), c.result, message);
            }
        });
    });
}
