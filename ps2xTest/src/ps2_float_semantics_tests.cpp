#include "MiniTest.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/types.h"
#include "ps2_runtime_macros.h"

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

    // COP1 instruction tests: each statement below is compared with what the translator emits for the
    // instruction, then run on a real R5900Context, so the hardware results check the generated code itself.
    // Registers: fd = f2, fs = f3, ft = f4, rt = r5.
    enum class Cop1Output
    {
        Fd,
        Acc,
        Condition
    };

    struct EmittedCop1
    {
        const char *op;
        Instruction inst;
        const char *code;
        void (*run)(R5900Context *ctx);
        Cop1Output output;
    };

#define EMITTED_COP1(...) #__VA_ARGS__, [](R5900Context *ctx) { __VA_ARGS__ }

    constexpr uint32_t kUntouchedBits = 0x00001337u;
    constexpr uint32_t kConditionBit = 0x00800000u;

    Instruction makeCop1Move(uint8_t format, uint8_t rt, uint8_t fs)
    {
        Instruction inst{};
        inst.opcode = OPCODE_COP1;
        inst.rs = format;
        inst.rt = rt;
        inst.rd = fs;
        return inst;
    }

    Instruction makeCop1W(uint32_t function, uint8_t fd, uint8_t fs)
    {
        Instruction inst = makeCop1S(function, fd, fs, 0);
        inst.rs = COP1_W;
        return inst;
    }

    const EmittedCop1 kEmittedCop1[] = {
        {"add", makeCop1S(COP1_S_ADD, 2, 3, 4), EMITTED_COP1(ctx->f[2] = FPU_ADD_S(ctx->f[3], ctx->f[4]);), Cop1Output::Fd},
        {"sub", makeCop1S(COP1_S_SUB, 2, 3, 4), EMITTED_COP1(ctx->f[2] = FPU_SUB_S(ctx->f[3], ctx->f[4]);), Cop1Output::Fd},
        {"mul", makeCop1S(COP1_S_MUL, 2, 3, 4), EMITTED_COP1(ctx->f[2] = FPU_MUL_S(ctx->f[3], ctx->f[4]);), Cop1Output::Fd},
        {"abs", makeCop1S(COP1_S_ABS, 2, 3, 0), EMITTED_COP1(ctx->f[2] = FPU_ABS_S(ctx->f[3]);), Cop1Output::Fd},
        {"mov", makeCop1S(COP1_S_MOV, 2, 3, 0), EMITTED_COP1(ctx->f[2] = FPU_MOV_S(ctx->f[3]);), Cop1Output::Fd},
        {"neg", makeCop1S(COP1_S_NEG, 2, 3, 0), EMITTED_COP1(ctx->f[2] = FPU_NEG_S(ctx->f[3]);), Cop1Output::Fd},
        {"adda", makeCop1S(COP1_S_ADDA, 0, 3, 4), EMITTED_COP1(FPU_SET_ACC(ctx, FPU_ADD_S(ctx->f[3], ctx->f[4]));), Cop1Output::Acc},
        {"suba", makeCop1S(COP1_S_SUBA, 0, 3, 4), EMITTED_COP1(FPU_SET_ACC(ctx, FPU_SUB_S(ctx->f[3], ctx->f[4]));), Cop1Output::Acc},
        {"mula", makeCop1S(COP1_S_MULA, 0, 3, 4), EMITTED_COP1(FPU_SET_ACC(ctx, FPU_MUL_S(ctx->f[3], ctx->f[4]));), Cop1Output::Acc},
        {"madd", makeCop1S(COP1_S_MADD, 2, 3, 4),
         EMITTED_COP1(ctx->f[2] = FPU_MADD_S(ctx->f_acc, ctx->f[3], ctx->f[4]);), Cop1Output::Fd},
        {"msub", makeCop1S(COP1_S_MSUB, 2, 3, 4),
         EMITTED_COP1(ctx->f[2] = FPU_MSUB_S(ctx->f_acc, ctx->f[3], ctx->f[4]);), Cop1Output::Fd},
        {"madda", makeCop1S(COP1_S_MADDA, 0, 3, 4),
         EMITTED_COP1(FPU_SET_ACC(ctx, FPU_MADD_S(ctx->f_acc, ctx->f[3], ctx->f[4]));), Cop1Output::Acc},
        {"msuba", makeCop1S(COP1_S_MSUBA, 0, 3, 4),
         EMITTED_COP1(FPU_SET_ACC(ctx, FPU_MSUB_S(ctx->f_acc, ctx->f[3], ctx->f[4]));), Cop1Output::Acc},
        {"max", makeCop1S(COP1_S_MAX, 2, 3, 4), EMITTED_COP1(ctx->f[2] = FPU_MAX_S(ctx->f[3], ctx->f[4]);), Cop1Output::Fd},
        {"min", makeCop1S(COP1_S_MIN, 2, 3, 4), EMITTED_COP1(ctx->f[2] = FPU_MIN_S(ctx->f[3], ctx->f[4]);), Cop1Output::Fd},
        {"c.f", makeCop1S(COP1_S_C_F, 0, 3, 4), EMITTED_COP1(ctx->fcr31 &= ~0x800000;), Cop1Output::Condition},
        {"c.eq", makeCop1S(COP1_S_C_EQ, 0, 3, 4),
         EMITTED_COP1(ctx->fcr31 = (FPU_C_EQ_S(ctx->f[3], ctx->f[4])) ? (ctx->fcr31 | 0x800000) : (ctx->fcr31 & ~0x800000);),
         Cop1Output::Condition},
        // The R5900 encodes C.LT.S and C.LE.S as 0x34 and 0x36, the MIPS C.OLT.S and C.OLE.S slots.
        {"c.lt", makeCop1S(COP1_S_C_OLT, 0, 3, 4),
         EMITTED_COP1(ctx->fcr31 = (FPU_C_OLT_S(ctx->f[3], ctx->f[4])) ? (ctx->fcr31 | 0x800000) : (ctx->fcr31 & ~0x800000);),
         Cop1Output::Condition},
        {"c.le", makeCop1S(COP1_S_C_OLE, 0, 3, 4),
         EMITTED_COP1(ctx->fcr31 = (FPU_C_OLE_S(ctx->f[3], ctx->f[4])) ? (ctx->fcr31 | 0x800000) : (ctx->fcr31 & ~0x800000);),
         Cop1Output::Condition},
        {"cvt.s.w", makeCop1W(COP1_W_CVT_S, 2, 3),
         EMITTED_COP1({ int32_t tmp; std::memcpy(&tmp, &ctx->f[3], sizeof(tmp)); ctx->f[2] = FPU_CVT_S_W(tmp); }), Cop1Output::Fd},
        {"mfc1", makeCop1Move(COP1_MF, 5, 3),
         EMITTED_COP1({ uint32_t bits; std::memcpy(&bits, &ctx->f[3], sizeof(bits)); SET_GPR_U32(ctx, 5, bits); }), Cop1Output::Fd},
        {"mtc1", makeCop1Move(COP1_MT, 5, 3),
         EMITTED_COP1({ uint32_t bits = GPR_U32(ctx, 5); std::memcpy(&ctx->f[3], &bits, sizeof(bits)); }), Cop1Output::Fd},
    };

#undef EMITTED_COP1

    const EmittedCop1 &emittedCop1(const std::string &op)
    {
        for (const EmittedCop1 &e : kEmittedCop1)
        {
            if (op == e.op)
                return e;
        }
        return kEmittedCop1[0];
    }

    // Runs the statement with fs, ft and ACC set and fd (f2) holding kUntouchedBits; returns the output.
    uint32_t runEmittedCop1(const EmittedCop1 &e, uint32_t acc, uint32_t fs, uint32_t ft, R5900Context &ctx)
    {
        ctx.f[2] = floatOf(kUntouchedBits);
        ctx.f[3] = floatOf(fs);
        ctx.f[4] = floatOf(ft);
        ctx.f_acc = floatOf(acc);
        e.run(&ctx);
        if (e.output == Cop1Output::Acc)
            return bitsOf(ctx.f_acc);
        if (e.output == Cop1Output::Condition)
            return (ctx.fcr31 & kConditionBit) ? 1u : 0u;
        return bitsOf(ctx.f[2]);
    }

    // Rows from ps2autotests tests/cpu/ee_fpu/arithmetic.expected (abs, mov, neg, max, min), muldiv.expected
    // (madd, msub; acc is the ACC the hardware held) and compare.expected (c.eq, c.lt, c.le; result 1 = true).
    struct Cop1HardwareVector
    {
        const char *op;
        uint32_t acc;
        uint32_t fs;
        uint32_t ft;
        uint32_t result;
        int known; // as in HardwareVector
    };

    const Cop1HardwareVector kCop1HardwareVectors[] = {
        {"abs", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {"abs", 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
        {"abs", 0x00000000u, 0x3F800000u, 0x00000000u, 0x3F800000u}, {"abs", 0x00000000u, 0x40000000u, 0x00000000u, 0x40000000u},
        {"abs", 0x00000000u, 0x40400000u, 0x00000000u, 0x40400000u}, {"abs", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x7FFFFFFFu},
        {"abs", 0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0x7FFFFFFFu}, {"abs", 0x00000000u, 0x7F800000u, 0x00000000u, 0x7F800000u},
        {"abs", 0x00000000u, 0xFF800000u, 0x00000000u, 0x7F800000u}, {"abs", 0x00000000u, 0xBF800000u, 0x00000000u, 0x3F800000u},
        {"abs", 0x00000000u, 0x3FFFFFFFu, 0x00000000u, 0x3FFFFFFFu}, {"abs", 0x00000000u, 0x7F800001u, 0x00000000u, 0x7F800001u},
        {"abs", 0x00000000u, 0x00000001u, 0x00000000u, 0x00000001u}, {"abs", 0x00000000u, 0x00001337u, 0x00000000u, 0x00001337u},
        {"abs", 0x00000000u, 0xDEADBEEFu, 0x00000000u, 0x5EADBEEFu},
        {"mov", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {"mov", 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u},
        {"mov", 0x00000000u, 0x3F800000u, 0x00000000u, 0x3F800000u}, {"mov", 0x00000000u, 0x40000000u, 0x00000000u, 0x40000000u},
        {"mov", 0x00000000u, 0x40400000u, 0x00000000u, 0x40400000u}, {"mov", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x7FFFFFFFu},
        {"mov", 0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu}, {"mov", 0x00000000u, 0x7F800000u, 0x00000000u, 0x7F800000u},
        {"mov", 0x00000000u, 0xFF800000u, 0x00000000u, 0xFF800000u}, {"mov", 0x00000000u, 0xBF800000u, 0x00000000u, 0xBF800000u},
        {"mov", 0x00000000u, 0x3FFFFFFFu, 0x00000000u, 0x3FFFFFFFu}, {"mov", 0x00000000u, 0x7F800001u, 0x00000000u, 0x7F800001u},
        {"mov", 0x00000000u, 0x00000001u, 0x00000000u, 0x00000001u}, {"mov", 0x00000000u, 0x00001337u, 0x00000000u, 0x00001337u},
        {"mov", 0x00000000u, 0xDEADBEEFu, 0x00000000u, 0xDEADBEEFu},
        {"neg", 0x00000000u, 0x00000000u, 0x00000000u, 0x80000000u}, {"neg", 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
        {"neg", 0x00000000u, 0x3F800000u, 0x00000000u, 0xBF800000u}, {"neg", 0x00000000u, 0x40000000u, 0x00000000u, 0xC0000000u},
        {"neg", 0x00000000u, 0x40400000u, 0x00000000u, 0xC0400000u}, {"neg", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0xFFFFFFFFu},
        {"neg", 0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0x7FFFFFFFu}, {"neg", 0x00000000u, 0x7F800000u, 0x00000000u, 0xFF800000u},
        {"neg", 0x00000000u, 0xFF800000u, 0x00000000u, 0x7F800000u}, {"neg", 0x00000000u, 0xBF800000u, 0x00000000u, 0x3F800000u},
        {"neg", 0x00000000u, 0x3FFFFFFFu, 0x00000000u, 0xBFFFFFFFu}, {"neg", 0x00000000u, 0x7F800001u, 0x00000000u, 0xFF800001u},
        {"neg", 0x00000000u, 0x00000001u, 0x00000000u, 0x80000001u}, {"neg", 0x00000000u, 0x00001337u, 0x00000000u, 0x80001337u},
        {"neg", 0x00000000u, 0xDEADBEEFu, 0x00000000u, 0x5EADBEEFu},
        {"max", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {"max", 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u},
        {"max", 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u}, {"max", 0x00000000u, 0x80000000u, 0x80000000u, 0x80000000u},
        {"max", 0x00000000u, 0x00000000u, 0x3F800000u, 0x3F800000u}, {"max", 0x00000000u, 0x3F800000u, 0x3F800000u, 0x3F800000u},
        {"max", 0x00000000u, 0x3F800000u, 0x00000000u, 0x3F800000u}, {"max", 0x00000000u, 0x40000000u, 0x40000000u, 0x40000000u},
        {"max", 0x00000000u, 0x40400000u, 0x3F800000u, 0x40400000u}, {"max", 0x00000000u, 0x40400000u, 0x40400000u, 0x40400000u},
        {"max", 0x00000000u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu}, {"max", 0x00000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x7FFFFFFFu},
        {"max", 0x00000000u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu}, {"max", 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {"max", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x7FFFFFFFu}, {"max", 0x00000000u, 0x00000000u, 0x7FFFFFFFu, 0x7FFFFFFFu},
        {"max", 0x00000000u, 0x00000000u, 0x7F800000u, 0x7F800000u}, {"max", 0x00000000u, 0x7F800000u, 0x7F800000u, 0x7F800000u},
        {"max", 0x00000000u, 0xFF800000u, 0x7F800000u, 0x7F800000u}, {"max", 0x00000000u, 0x3F800000u, 0xBF800000u, 0x3F800000u},
        {"max", 0x00000000u, 0x3FFFFFFFu, 0x3F800000u, 0x3FFFFFFFu}, {"max", 0x00000000u, 0x7F800001u, 0x3F800000u, 0x7F800001u},
        {"max", 0x00000000u, 0x00000001u, 0x3F800000u, 0x3F800000u}, {"max", 0x00000000u, 0x3F800000u, 0x3FFFFFFFu, 0x3FFFFFFFu},
        {"max", 0x00000000u, 0x3F800000u, 0x7F800001u, 0x7F800001u}, {"max", 0x00000000u, 0x3F800000u, 0x00000001u, 0x3F800000u},
        {"max", 0x00000000u, 0x7FFFFFFFu, 0x3F800000u, 0x7FFFFFFFu}, {"max", 0x00000000u, 0xFFFFFFFFu, 0x3F800000u, 0x3F800000u},
        {"max", 0x00000000u, 0x3F800000u, 0x7FFFFFFFu, 0x7FFFFFFFu}, {"max", 0x00000000u, 0x3F800000u, 0xFFFFFFFFu, 0x3F800000u},
        {"max", 0x00000000u, 0x00001337u, 0xDEADBEEFu, 0x00001337u},
        {"min", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {"min", 0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u},
        {"min", 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u}, {"min", 0x00000000u, 0x80000000u, 0x80000000u, 0x80000000u},
        {"min", 0x00000000u, 0x00000000u, 0x3F800000u, 0x00000000u}, {"min", 0x00000000u, 0x3F800000u, 0x3F800000u, 0x3F800000u},
        {"min", 0x00000000u, 0x3F800000u, 0x00000000u, 0x00000000u}, {"min", 0x00000000u, 0x40000000u, 0x40000000u, 0x40000000u},
        {"min", 0x00000000u, 0x40400000u, 0x3F800000u, 0x3F800000u}, {"min", 0x00000000u, 0x40400000u, 0x40400000u, 0x40400000u},
        {"min", 0x00000000u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu}, {"min", 0x00000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {"min", 0x00000000u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu}, {"min", 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {"min", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x00000000u}, {"min", 0x00000000u, 0x00000000u, 0x7FFFFFFFu, 0x00000000u},
        {"min", 0x00000000u, 0x00000000u, 0x7F800000u, 0x00000000u}, {"min", 0x00000000u, 0x7F800000u, 0x7F800000u, 0x7F800000u},
        {"min", 0x00000000u, 0xFF800000u, 0x7F800000u, 0xFF800000u}, {"min", 0x00000000u, 0x3F800000u, 0xBF800000u, 0xBF800000u},
        {"min", 0x00000000u, 0x3FFFFFFFu, 0x3F800000u, 0x3F800000u}, {"min", 0x00000000u, 0x7F800001u, 0x3F800000u, 0x3F800000u},
        {"min", 0x00000000u, 0x00000001u, 0x3F800000u, 0x00000001u}, {"min", 0x00000000u, 0x3F800000u, 0x3FFFFFFFu, 0x3F800000u},
        {"min", 0x00000000u, 0x3F800000u, 0x7F800001u, 0x3F800000u}, {"min", 0x00000000u, 0x3F800000u, 0x00000001u, 0x00000001u},
        {"min", 0x00000000u, 0x7FFFFFFFu, 0x3F800000u, 0x3F800000u}, {"min", 0x00000000u, 0xFFFFFFFFu, 0x3F800000u, 0xFFFFFFFFu},
        {"min", 0x00000000u, 0x3F800000u, 0x7FFFFFFFu, 0x3F800000u}, {"min", 0x00000000u, 0x3F800000u, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {"min", 0x00000000u, 0x00001337u, 0xDEADBEEFu, 0xDEADBEEFu},
        {"madd", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {"madd", 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u},
        {"madd", 0x80000000u, 0x00000000u, 0x80000000u, 0x80000000u}, {"madd", 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
        {"madd", 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u}, {"madd", 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u},
        {"madd", 0x00000000u, 0x00000000u, 0x3F800000u, 0x00000000u}, {"madd", 0x00000000u, 0x3F800000u, 0x3F800000u, 0x3F800000u},
        {"madd", 0x3F800000u, 0x3F800000u, 0x3F800000u, 0x40000000u}, {"madd", 0x3F800000u, 0x3F800000u, 0x00000000u, 0x3F800000u},
        {"madd", 0x40000000u, 0x40000000u, 0x40000000u, 0x40C00000u}, {"madd", 0x40400000u, 0x40400000u, 0x3F800000u, 0x40C00000u},
        {"madd", 0x00000000u, 0x40400000u, 0x40400000u, 0x41100000u}, {"madd", 0x00000000u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu},
        {"madd", 0x7FFFFFFFu, 0x00000000u, 0x00000000u, 0x7FFFFFFFu}, {"madd", 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu},
        {"madd", 0xFFFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu}, {"madd", 0x00000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {"madd", 0x7FFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}, {"madd", 0xFFFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {"madd", 0x00000000u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu}, {"madd", 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x7FFFFFFFu},
        {"madd", 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x7FFFFFFFu}, {"madd", 0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0xFFFFFFFFu},
        {"madd", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x00000000u}, {"madd", 0x00000000u, 0x00000000u, 0x7FFFFFFFu, 0x00000000u},
        {"madd", 0x00000000u, 0x00000000u, 0x7F800000u, 0x00000000u}, {"madd", 0x00000000u, 0x7F800000u, 0x7F800000u, 0x7FFFFFFFu},
        {"madd", 0x7F800000u, 0x7F800000u, 0x7F800000u, 0x7FFFFFFFu}, {"madd", 0x00000000u, 0xFF800000u, 0x7F800000u, 0xFFFFFFFFu},
        {"madd", 0xFF800000u, 0xFF800000u, 0x7F800000u, 0xFFFFFFFFu}, {"madd", 0xFF800000u, 0x00000000u, 0x00000000u, 0xFF800000u},
        {"madd", 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {"madd", 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u},
        {"madd", 0x7F800001u, 0x3F800000u, 0x3F800000u, 0x7F800001u}, {"madd", 0x7F800001u, 0x7F800001u, 0x7F800001u, 0x7FFFFFFFu},
        {"madd", 0x00000000u, 0x3F800000u, 0xBF800000u, 0xBF800000u}, {"madd", 0x00000000u, 0x3FFFFFFFu, 0x3F800000u, 0x3FFFFFFFu},
        {"madd", 0x00000000u, 0x7F800001u, 0x3F800000u, 0x7F800001u}, {"madd", 0x00000000u, 0x00000001u, 0x3F800000u, 0x00000000u},
        {"madd", 0x00000000u, 0x3F800000u, 0x3FFFFFFFu, 0x3FFFFFFEu, 1}, {"madd", 0x00000000u, 0x3F800000u, 0x7F800001u, 0x7F800001u},
        {"madd", 0x00000000u, 0x3F800000u, 0x00000001u, 0x00000000u}, {"madd", 0x00000000u, 0x3FFFFFFFu, 0x3FFFFFFFu, 0x407FFFFEu},
        {"madd", 0x00000000u, 0x7F800001u, 0x7F800001u, 0x7FFFFFFFu}, {"madd", 0x00000000u, 0x7FFFFFFFu, 0x3F800000u, 0x7FFFFFFFu},
        {"madd", 0x00000000u, 0xFFFFFFFFu, 0x3F800000u, 0xFFFFFFFFu}, {"madd", 0x00000000u, 0x3F800000u, 0x7FFFFFFFu, 0x7FFFFFFEu, 1},
        {"madd", 0x00000000u, 0x3F800000u, 0xFFFFFFFFu, 0xFFFFFFFEu, 1}, {"madd", 0x00000000u, 0x00001337u, 0xDEADBEEFu, 0x00000000u, 2},
        {"msub", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {"msub", 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u},
        {"msub", 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u}, {"msub", 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
        {"msub", 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u}, {"msub", 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u},
        {"msub", 0x00000000u, 0x00000000u, 0x3F800000u, 0x00000000u}, {"msub", 0x00000000u, 0x3F800000u, 0x3F800000u, 0xBF800000u},
        {"msub", 0x3F800000u, 0x3F800000u, 0x3F800000u, 0x00000000u}, {"msub", 0x3F800000u, 0x3F800000u, 0x00000000u, 0x3F800000u},
        {"msub", 0x40000000u, 0x40000000u, 0x40000000u, 0xC0000000u}, {"msub", 0x40400000u, 0x40400000u, 0x3F800000u, 0x00000000u},
        {"msub", 0x00000000u, 0x40400000u, 0x40400000u, 0xC1100000u}, {"msub", 0x00000000u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu},
        {"msub", 0x7FFFFFFFu, 0x00000000u, 0x00000000u, 0x7FFFFFFFu}, {"msub", 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu},
        {"msub", 0xFFFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu}, {"msub", 0x00000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x7FFFFFFFu},
        {"msub", 0x7FFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x7FFFFFFFu}, {"msub", 0xFFFFFFFFu, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x7FFFFFFFu},
        {"msub", 0x00000000u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu}, {"msub", 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {"msub", 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}, {"msub", 0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0xFFFFFFFFu},
        {"msub", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x00000000u}, {"msub", 0x00000000u, 0x00000000u, 0x7FFFFFFFu, 0x00000000u},
        {"msub", 0x00000000u, 0x00000000u, 0x7F800000u, 0x00000000u}, {"msub", 0x00000000u, 0x7F800000u, 0x7F800000u, 0xFFFFFFFFu},
        {"msub", 0x7F800000u, 0x7F800000u, 0x7F800000u, 0xFFFFFFFFu}, {"msub", 0x00000000u, 0xFF800000u, 0x7F800000u, 0x7FFFFFFFu},
        {"msub", 0xFF800000u, 0xFF800000u, 0x7F800000u, 0x7FFFFFFFu}, {"msub", 0xFF800000u, 0x00000000u, 0x00000000u, 0xFF800000u},
        {"msub", 0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u}, {"msub", 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u},
        {"msub", 0x7F800001u, 0x3F800000u, 0x3F800000u, 0x7F800001u}, {"msub", 0x7F800001u, 0x7F800001u, 0x7F800001u, 0xFFFFFFFFu},
        {"msub", 0x00000000u, 0x3F800000u, 0xBF800000u, 0x3F800000u}, {"msub", 0x00000000u, 0x3FFFFFFFu, 0x3F800000u, 0xBFFFFFFFu},
        {"msub", 0x00000000u, 0x7F800001u, 0x3F800000u, 0xFF800001u}, {"msub", 0x00000000u, 0x00000001u, 0x3F800000u, 0x00000000u},
        {"msub", 0x00000000u, 0x3F800000u, 0x3FFFFFFFu, 0xBFFFFFFEu, 1}, {"msub", 0x00000000u, 0x3F800000u, 0x7F800001u, 0xFF800001u},
        {"msub", 0x00000000u, 0x3F800000u, 0x00000001u, 0x00000000u}, {"msub", 0x00000000u, 0x3FFFFFFFu, 0x3FFFFFFFu, 0xC07FFFFEu},
        {"msub", 0x00000000u, 0x7F800001u, 0x7F800001u, 0xFFFFFFFFu}, {"msub", 0x00000000u, 0x7FFFFFFFu, 0x3F800000u, 0xFFFFFFFFu},
        {"msub", 0x00000000u, 0xFFFFFFFFu, 0x3F800000u, 0x7FFFFFFFu}, {"msub", 0x00000000u, 0x3F800000u, 0x7FFFFFFFu, 0xFFFFFFFEu, 1},
        {"msub", 0x00000000u, 0x3F800000u, 0xFFFFFFFFu, 0x7FFFFFFEu, 1}, {"msub", 0x00000000u, 0x00001337u, 0xDEADBEEFu, 0x00000000u, 2},
        {"c.eq", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u}, {"c.eq", 0x00000000u, 0x00000000u, 0x80000000u, 0x00000001u},
        {"c.eq", 0x00000000u, 0x80000000u, 0x00000000u, 0x00000001u}, {"c.eq", 0x00000000u, 0x80000000u, 0x80000000u, 0x00000001u},
        {"c.eq", 0x00000000u, 0x00000000u, 0x3F800000u, 0x00000000u}, {"c.eq", 0x00000000u, 0x3F800000u, 0x3F800000u, 0x00000001u},
        {"c.eq", 0x00000000u, 0x3F800000u, 0x00000000u, 0x00000000u}, {"c.eq", 0x00000000u, 0x40000000u, 0x40000000u, 0x00000001u},
        {"c.eq", 0x00000000u, 0x40400000u, 0x3F800000u, 0x00000000u}, {"c.eq", 0x00000000u, 0x40400000u, 0x40400000u, 0x00000001u},
        {"c.eq", 0x00000000u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x00000001u}, {"c.eq", 0x00000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
        {"c.eq", 0x00000000u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x00000000u}, {"c.eq", 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000001u},
        {"c.eq", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x00000000u}, {"c.eq", 0x00000000u, 0x00000000u, 0x00000001u, 0x00000001u},
        {"c.eq", 0x00000000u, 0x00000001u, 0x00000000u, 0x00000001u}, {"c.eq", 0x00000000u, 0x00000000u, 0x7FFFFFFFu, 0x00000000u},
        {"c.eq", 0x00000000u, 0x00000000u, 0x7F800000u, 0x00000000u}, {"c.eq", 0x00000000u, 0x7F800000u, 0x7F800000u, 0x00000001u},
        {"c.eq", 0x00000000u, 0x7F800000u, 0x7F800001u, 0x00000000u}, {"c.eq", 0x00000000u, 0x7F800001u, 0x7F800000u, 0x00000000u},
        {"c.eq", 0x00000000u, 0xFF800000u, 0x7F800000u, 0x00000000u}, {"c.eq", 0x00000000u, 0x3F800000u, 0xBF800000u, 0x00000000u},
        {"c.eq", 0x00000000u, 0x3FFFFFFFu, 0x3F800000u, 0x00000000u}, {"c.eq", 0x00000000u, 0x7F800001u, 0x3F800000u, 0x00000000u},
        {"c.eq", 0x00000000u, 0x00000001u, 0x3F800000u, 0x00000000u}, {"c.eq", 0x00000000u, 0x3F800000u, 0x3FFFFFFFu, 0x00000000u},
        {"c.eq", 0x00000000u, 0x3F800000u, 0x7F800001u, 0x00000000u}, {"c.eq", 0x00000000u, 0x3F800000u, 0x00000001u, 0x00000000u},
        {"c.eq", 0x00000000u, 0x7FFFFFFFu, 0x3F800000u, 0x00000000u}, {"c.eq", 0x00000000u, 0xFFFFFFFFu, 0x3F800000u, 0x00000000u},
        {"c.eq", 0x00000000u, 0x3F800000u, 0x7FFFFFFFu, 0x00000000u}, {"c.eq", 0x00000000u, 0x3F800000u, 0xFFFFFFFFu, 0x00000000u},
        {"c.eq", 0x00000000u, 0x00001337u, 0xDEADBEEFu, 0x00000000u},
        {"c.lt", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {"c.lt", 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u}, {"c.lt", 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x00000000u, 0x3F800000u, 0x00000001u}, {"c.lt", 0x00000000u, 0x3F800000u, 0x3F800000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x3F800000u, 0x00000000u, 0x00000000u}, {"c.lt", 0x00000000u, 0x40000000u, 0x40000000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x40400000u, 0x3F800000u, 0x00000000u}, {"c.lt", 0x00000000u, 0x40400000u, 0x40400000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x00000000u}, {"c.lt", 0x00000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
        {"c.lt", 0x00000000u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x00000001u}, {"c.lt", 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
        {"c.lt", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x00000000u}, {"c.lt", 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u}, {"c.lt", 0x00000000u, 0x00000000u, 0x7FFFFFFFu, 0x00000001u},
        {"c.lt", 0x00000000u, 0x00000000u, 0x7F800000u, 0x00000001u}, {"c.lt", 0x00000000u, 0x7F800000u, 0x7F800000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x7F800000u, 0x7F800001u, 0x00000001u}, {"c.lt", 0x00000000u, 0x7F800001u, 0x7F800000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0xFF800000u, 0x7F800000u, 0x00000001u}, {"c.lt", 0x00000000u, 0x3F800000u, 0xBF800000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x3FFFFFFFu, 0x3F800000u, 0x00000000u}, {"c.lt", 0x00000000u, 0x7F800001u, 0x3F800000u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x00000001u, 0x3F800000u, 0x00000001u}, {"c.lt", 0x00000000u, 0x3F800000u, 0x3FFFFFFFu, 0x00000001u},
        {"c.lt", 0x00000000u, 0x3F800000u, 0x7F800001u, 0x00000001u}, {"c.lt", 0x00000000u, 0x3F800000u, 0x00000001u, 0x00000000u},
        {"c.lt", 0x00000000u, 0x7FFFFFFFu, 0x3F800000u, 0x00000000u}, {"c.lt", 0x00000000u, 0xFFFFFFFFu, 0x3F800000u, 0x00000001u},
        {"c.lt", 0x00000000u, 0x3F800000u, 0x7FFFFFFFu, 0x00000001u}, {"c.lt", 0x00000000u, 0x3F800000u, 0xFFFFFFFFu, 0x00000000u},
        {"c.lt", 0x00000000u, 0x00001337u, 0xDEADBEEFu, 0x00000000u},
        {"c.le", 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u}, {"c.le", 0x00000000u, 0x00000000u, 0x80000000u, 0x00000001u},
        {"c.le", 0x00000000u, 0x80000000u, 0x00000000u, 0x00000001u}, {"c.le", 0x00000000u, 0x80000000u, 0x80000000u, 0x00000001u},
        {"c.le", 0x00000000u, 0x00000000u, 0x3F800000u, 0x00000001u}, {"c.le", 0x00000000u, 0x3F800000u, 0x3F800000u, 0x00000001u},
        {"c.le", 0x00000000u, 0x3F800000u, 0x00000000u, 0x00000000u}, {"c.le", 0x00000000u, 0x40000000u, 0x40000000u, 0x00000001u},
        {"c.le", 0x00000000u, 0x40400000u, 0x3F800000u, 0x00000000u}, {"c.le", 0x00000000u, 0x40400000u, 0x40400000u, 0x00000001u},
        {"c.le", 0x00000000u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x00000001u}, {"c.le", 0x00000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
        {"c.le", 0x00000000u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x00000001u}, {"c.le", 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000001u},
        {"c.le", 0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x00000000u}, {"c.le", 0x00000000u, 0x00000000u, 0x00000001u, 0x00000001u},
        {"c.le", 0x00000000u, 0x00000001u, 0x00000000u, 0x00000001u}, {"c.le", 0x00000000u, 0x00000000u, 0x7FFFFFFFu, 0x00000001u},
        {"c.le", 0x00000000u, 0x00000000u, 0x7F800000u, 0x00000001u}, {"c.le", 0x00000000u, 0x7F800000u, 0x7F800000u, 0x00000001u},
        {"c.le", 0x00000000u, 0x7F800000u, 0x7F800001u, 0x00000001u}, {"c.le", 0x00000000u, 0x7F800001u, 0x7F800000u, 0x00000000u},
        {"c.le", 0x00000000u, 0xFF800000u, 0x7F800000u, 0x00000001u}, {"c.le", 0x00000000u, 0x3F800000u, 0xBF800000u, 0x00000000u},
        {"c.le", 0x00000000u, 0x3FFFFFFFu, 0x3F800000u, 0x00000000u}, {"c.le", 0x00000000u, 0x7F800001u, 0x3F800000u, 0x00000000u},
        {"c.le", 0x00000000u, 0x00000001u, 0x3F800000u, 0x00000001u}, {"c.le", 0x00000000u, 0x3F800000u, 0x3FFFFFFFu, 0x00000001u},
        {"c.le", 0x00000000u, 0x3F800000u, 0x7F800001u, 0x00000001u}, {"c.le", 0x00000000u, 0x3F800000u, 0x00000001u, 0x00000000u},
        {"c.le", 0x00000000u, 0x7FFFFFFFu, 0x3F800000u, 0x00000000u}, {"c.le", 0x00000000u, 0xFFFFFFFFu, 0x3F800000u, 0x00000001u},
        {"c.le", 0x00000000u, 0x3F800000u, 0x7FFFFFFFu, 0x00000001u}, {"c.le", 0x00000000u, 0x3F800000u, 0xFFFFFFFFu, 0x00000000u},
        {"c.le", 0x00000000u, 0x00001337u, 0xDEADBEEFu, 0x00000000u},
    };

    std::string describeCop1(const char *op, uint32_t acc, uint32_t fs, uint32_t ft, uint32_t result, uint32_t got)
    {
        char text[192];
        std::snprintf(text, sizeof(text), "%s (acc %08x) %08x, %08x: PS2 gives %08x, got %08x", op, acc, fs, ft, result, got);
        return text;
    }

    void checkCop1Row(TestCase &t, const char *op, const Cop1HardwareVector &v, uint32_t got)
    {
        const std::string message = describeCop1(op, v.acc, v.fs, v.ft, v.result, got);
        if (v.known == 1)
        {
            const uint32_t distance = got > v.result ? got - v.result : v.result - got;
            t.IsTrue(distance == 1u, message);
        }
        else
        {
            t.Equals(got, v.result, message);
        }
    }
}

void register_ps2_float_semantics_tests()
{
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

        // COP1 instruction tests (issue #162): the generated statement for each instruction, run on hardware rows.
        tc.Run("COP1 instructions translate to the statements the instruction tests run", [](TestCase &t)
        {
            CodeGenerator gen({}, {});
            for (const EmittedCop1 &e : kEmittedCop1)
            {
                const std::string generated = gen.translateInstruction(e.inst);
                t.Equals(generated, std::string(e.code), std::string(e.op) + " should translate to: " + e.code);
            }
        });

        tc.Run("ABS.S, MOV.S, NEG.S, MAX.S, MIN.S, MADD.S and MSUB.S match the PS2 hardware results", [](TestCase &t)
        {
            R5900Context ctx;
            for (const Cop1HardwareVector &v : kCop1HardwareVectors)
            {
                const std::string op = v.op;
                if (op.rfind("c.", 0) == 0 || v.known == 2)
                    continue;
                const uint32_t got = runEmittedCop1(emittedCop1(op), v.acc, v.fs, v.ft, ctx);
                checkCop1Row(t, v.op, v, got);
                if (op == "madd" || op == "msub")
                    t.Equals(bitsOf(ctx.f_acc), v.acc, op + " should leave ACC unchanged");
            }
        });

        tc.Run("MADDA.S and MSUBA.S write the MADD.S and MSUB.S hardware results to ACC only", [](TestCase &t)
        {
            // ps2autotests muldiv.expected gives madda the same results as madd and msuba the same as msub.
            R5900Context ctx;
            for (const Cop1HardwareVector &v : kCop1HardwareVectors)
            {
                const std::string op = v.op;
                if ((op != "madd" && op != "msub") || v.known == 2)
                    continue;
                const char *accOp = op == "madd" ? "madda" : "msuba";
                const uint32_t got = runEmittedCop1(emittedCop1(accOp), v.acc, v.fs, v.ft, ctx);
                checkCop1Row(t, accOp, v, got);
                t.Equals(bitsOf(ctx.f[2]), kUntouchedBits, std::string(accOp) + " should not write an FPR");
            }
        });

        tc.Run("ADDA.S, SUBA.S and MULA.S write the ADD.S, SUB.S and MUL.S hardware results to ACC only", [](TestCase &t)
        {
            // ps2autotests arithmetic.expected and muldiv.expected give adda, suba and mula the same results as
            // add, sub and mul, so the add, sub and mul hardware rows are reused.
            R5900Context ctx;
            for (const HardwareVector &v : kHardwareVectors)
            {
                const std::string op = v.op;
                if ((op != "add" && op != "sub" && op != "mul") || v.known == 2)
                    continue;
                const std::string accOp = op + "a";
                const uint32_t got = runEmittedCop1(emittedCop1(accOp), 0x3F800000u, v.fs, v.ft, ctx);
                const std::string message = describeCop1(accOp.c_str(), 0x3F800000u, v.fs, v.ft, v.result, got);
                if (v.known == 1)
                {
                    const uint32_t distance = got > v.result ? got - v.result : v.result - got;
                    t.IsTrue(distance == 1u, message);
                }
                else
                {
                    t.Equals(got, v.result, message);
                }
                t.Equals(bitsOf(ctx.f[2]), kUntouchedBits, accOp + " should not write an FPR");
            }
        });

        tc.Run("C.F.S, C.EQ.S, C.LT.S and C.LE.S set the FCR31 condition bit like the hardware", [](TestCase &t)
        {
            R5900Context ctx;
            const uint32_t otherBits = 0x01000001u;
            for (const Cop1HardwareVector &v : kCop1HardwareVectors)
            {
                const std::string op = v.op;
                if (op.rfind("c.", 0) != 0)
                    continue;
                const EmittedCop1 *compares[] = {&emittedCop1(op), &emittedCop1("c.f")};
                for (const EmittedCop1 *e : compares)
                {
                    const uint32_t expected = std::string(e->op) == "c.f" ? 0u : v.result;
                    // Start from the opposite condition so both setting and clearing the bit are checked.
                    ctx.fcr31 = otherBits | (expected ? 0u : kConditionBit);
                    const uint32_t got = runEmittedCop1(*e, 0, v.fs, v.ft, ctx);
                    t.Equals(got, expected, describeCop1(e->op, 0, v.fs, v.ft, expected, got));
                    t.Equals(ctx.fcr31 & ~kConditionBit, otherBits, std::string(e->op) + " should only change the condition bit");
                }
            }
        });

        tc.Run("MFC1 sign-extends into the GPR and MTC1 copies the low word", [](TestCase &t)
        {
            // ps2autotests tests/cpu/ee_fpu/transfer.expected: the GPR starts as 80f0000f in every word (and
            // 00f0000f for the positive case); MFC1 keeps the upper 64 bits.
            R5900Context ctx;
            uint32_t words[4];

            ctx.r[5] = _mm_set1_epi32(static_cast<int>(0x80F0000Fu));
            ctx.f[3] = -1.0f;
            emittedCop1("mfc1").run(&ctx);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(words), ctx.r[5]);
            t.Equals(words[0], 0xBF800000u, "mfc1 -1.0 low word");
            t.Equals(words[1], 0xFFFFFFFFu, "mfc1 -1.0 should sign-extend to 64 bits");
            t.Equals(words[2], 0x80F0000Fu, "mfc1 should keep GPR bits 64-95");
            t.Equals(words[3], 0x80F0000Fu, "mfc1 should keep GPR bits 96-127");

            ctx.r[5] = _mm_set1_epi32(0x00F0000F);
            ctx.f[3] = 1.0f;
            emittedCop1("mfc1").run(&ctx);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(words), ctx.r[5]);
            t.Equals(words[0], 0x3F800000u, "mfc1 1.0 low word");
            t.Equals(words[1], 0x00000000u, "mfc1 1.0 should zero the upper half of the low doubleword");
            t.Equals(words[2], 0x00F0000Fu, "mfc1 should keep GPR bits 64-95");

            ctx.f[3] = floatOf(0x7FC00001u);
            emittedCop1("mfc1").run(&ctx);
            t.Equals(static_cast<uint32_t>(_mm_cvtsi128_si32(ctx.r[5])), 0x7FC00001u, "mfc1 should copy every bit of fs");

            ctx.r[5] = _mm_set1_epi32(static_cast<int>(0x80F0000Fu));
            emittedCop1("mtc1").run(&ctx);
            t.Equals(bitsOf(ctx.f[3]), 0x80F0000Fu, "mtc1 should copy the low word of rt unchanged");
            ctx.r[5] = _mm_set_epi32(0, 0, 0, 0x00001337);
            emittedCop1("mtc1").run(&ctx);
            t.Equals(bitsOf(ctx.f[3]), 0x00001337u, "mtc1 should not flush an exponent-0 pattern");
        });

        tc.Run("BC1F, BC1T, BC1FL and BC1TL branch on the FCR31 condition bit", [](TestCase &t)
        {
            // ps2autotests tests/cpu/ee_fpu/branch.expected: after c.eq of equal values bc1t/bc1tl are followed
            // and bc1f/bc1fl skipped, after c.f the other way round; a skipped likely branch skips its delay slot.
#define BC1_CONDITION(...) #__VA_ARGS__, [](R5900Context *ctx) -> bool { return __VA_ARGS__; }
            const struct
            {
                const char *op;
                uint8_t condition;
                bool likely;
                bool followedAfterTrueCompare;
                const char *text;
                bool (*taken)(R5900Context *ctx);
            } branches[] = {
                {"bc1f", COP1_BC_BCF, false, false, BC1_CONDITION(!(ctx->fcr31 & 0x800000))},
                {"bc1t", COP1_BC_BCT, false, true, BC1_CONDITION((ctx->fcr31 & 0x800000))},
                {"bc1fl", COP1_BC_BCFL, true, false, BC1_CONDITION(!(ctx->fcr31 & 0x800000))},
                {"bc1tl", COP1_BC_BCTL, true, true, BC1_CONDITION((ctx->fcr31 & 0x800000))},
            };
#undef BC1_CONDITION

            for (const auto &b : branches)
            {
                const std::string op = b.op;
                Function func;
                func.name = "bc1_branch";
                func.start = 0x1000;
                func.end = 0x1014;
                func.isRecompiled = true;

                Instruction branch = makeCop1Move(COP1_BC, b.condition, 0);
                branch.address = 0x1000;
                branch.simmediate = 3; // 0x1010
                branch.isBranch = true;
                branch.hasDelaySlot = true;

                Instruction delaySlot{};
                delaySlot.address = 0x1004;
                delaySlot.opcode = OPCODE_ADDIU;
                delaySlot.rt = 2;
                delaySlot.immediate = 0x77;
                delaySlot.simmediate = 0x77;

                std::vector<Instruction> instructions = {branch, delaySlot};
                for (uint32_t address = 0x1008; address <= 0x1010; address += 4)
                {
                    Instruction nop{};
                    nop.address = address;
                    nop.opcode = OPCODE_ADDIU;
                    instructions.push_back(nop);
                }

                CodeGenerator gen({}, {});
                const std::string generated = gen.generateFunction(func, instructions, false);
                const std::string condition = std::string("const bool branch_taken_0x1000 = (") + b.text + ");";
                t.IsTrue(generated.find(condition) != std::string::npos, op + " should test " + b.text + " but got: " + generated);
                t.IsTrue(generated.find("goto label_1010;") != std::string::npos, op + " should jump to 0x1010");

                const size_t delaySlotAt = generated.find("SET_GPR_S32(ctx, 2, (int32_t)ADD32(GPR_U32(ctx, 0), 119));");
                const size_t takenAt = generated.find("if (branch_taken_0x1000) {");
                t.IsTrue(delaySlotAt != std::string::npos && takenAt != std::string::npos, op + " should emit the delay slot and the branch");
                t.Equals(delaySlotAt > takenAt, b.likely, op + (b.likely ? " should run the delay slot only when taken" : " should always run the delay slot"));

                R5900Context ctx;
                ctx.fcr31 = 0;
                runEmittedCop1(emittedCop1("c.eq"), 0, 0x3F800000u, 0x3F800000u, ctx);
                t.Equals(b.taken(&ctx), b.followedAfterTrueCompare, op + " after a true c.eq");
                runEmittedCop1(emittedCop1("c.f"), 0, 0x3F800000u, 0x3F800000u, ctx);
                t.Equals(b.taken(&ctx), !b.followedAfterTrueCompare, op + " after c.f");
            }
        });

        tc.Run("CVT.S.W converts the integer bits of fs", [](TestCase &t)
        {
            // ps2autotests tests/cpu/ee_fpu/convert.expected (cvt.s.w).
            R5900Context ctx;
            const EmittedCop1 &cvt = emittedCop1("cvt.s.w");
            t.Equals(runEmittedCop1(cvt, 0, 0x00000005u, 0, ctx), 0x40A00000u, "cvt.s.w 5");
            t.Equals(runEmittedCop1(cvt, 0, 0xFFFFFFFFu, 0, ctx), 0xBF800000u, "cvt.s.w -1");
            t.Equals(runEmittedCop1(cvt, 0, 0x7FFFFFFFu, 0, ctx), 0x4EFFFFFFu, "cvt.s.w 0x7fffffff");
            t.Equals(runEmittedCop1(cvt, 0, 0xDEADBEEFu, 0, ctx), 0xCE054904u, "cvt.s.w 0xdeadbeef");
        });
    });
}
