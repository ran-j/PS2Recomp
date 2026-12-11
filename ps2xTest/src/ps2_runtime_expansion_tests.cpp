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

        tc.Run("EE MMI instructions match real PS2 results", [](TestCase &t)
        {
            // Each case runs the statement the code generator emits (checked below) on a context and
            // compares rd and HI/LO with ps2autotests (github.com/unknownbrackets/ps2autotests):
            // tests/cpu/ee_simd/*.expected and tests/cpu/ee/muldiv.expected, recorded on a real PS2.
            // Words are listed low to high (w0..w3); the .expected files print them high to low.
            // HI/LO values are {HI0, LO0, HI1, LO1}, i.e. ctx->hi, ctx->lo, ctx->hi1, ctx->lo1.
            // Every row starts with HI/LO = C_HILO and rd = C_GARBAGE1, except MF* rows, where rd starts as
            // the named constant. Numbers in divide rows are registers as SET_U32 loads them (the value
            // sign-extended to 64 bits in both doublewords).
            alignas(16) static constexpr uint32_t kZero[4] = {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u};
            alignas(16) static constexpr uint32_t kOne[4] = {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u};
            alignas(16) static constexpr uint32_t kNegOne[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
            alignas(16) static constexpr uint32_t kS16Min[4] = {0xFFFF8000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
            alignas(16) static constexpr uint32_t kS32Max[4] = {0x7FFFFFFFu, 0x00000000u, 0x00000000u, 0x00000000u};
            alignas(16) static constexpr uint32_t kS32Min[4] = {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
            alignas(16) static constexpr uint32_t kGarbage1[4] = {0x00001337u, 0x00001338u, 0x00001339u, 0x0000133Au};
            alignas(16) static constexpr uint32_t kGarbage2[4] = {0xDEADBEEFu, 0xDEADBEEEu, 0xDEADBEEDu, 0xDEADBEECu};
            alignas(16) static constexpr uint32_t kPS8A[4] = {0x80808080u, 0xFFFFFFFFu, 0x12345678u, 0x7F7F7F7Fu};
            alignas(16) static constexpr uint32_t kPS8B[4] = {0x80FF127Fu, 0xFF807F34u, 0x567F80FFu, 0x7F78FF80u};
            alignas(16) static constexpr uint32_t kPS16A[4] = {0x80008000u, 0xFFFFFFFFu, 0x12345678u, 0x7FFF7FFFu};
            alignas(16) static constexpr uint32_t kPS16B[4] = {0x8000FFFFu, 0x12347FFFu, 0xFFFF8000u, 0x7FFF5678u};
            alignas(16) static constexpr uint32_t kPS32A[4] = {0x80000000u, 0xFFFFFFFFu, 0x12345678u, 0x7FFFFFFFu};
            alignas(16) static constexpr uint32_t kPS32B[4] = {0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu, 0x12345678u};
            alignas(16) static constexpr uint32_t kOnes4[4] = {0x00000001u, 0x00000001u, 0x00000001u, 0x00000001u};
            alignas(16) static constexpr uint32_t kTwos4[4] = {0x00000002u, 0x00000002u, 0x00000002u, 0x00000002u};
            alignas(16) static constexpr uint32_t kOnePair[4] = {0x00000001u, 0x00000000u, 0x00000001u, 0x00000000u};
            alignas(16) static constexpr uint32_t kS32MinPair[4] = {0x80000000u, 0xFFFFFFFFu, 0x80000000u, 0xFFFFFFFFu};
            alignas(16) static constexpr uint32_t kShiftPattern1[4] = {0x12345678u, 0x9ABCDEF0u, 0x11223344u, 0xDEADBEEFu};
            alignas(16) static constexpr uint32_t kShiftPattern2[4] = {0xAABBCCDDu, 0x12121212u, 0xFFFFFFFFu, 0x1337C0DEu};
            static constexpr uint64_t kHiLo[4] = {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull};

            struct MmiStatement
            {
                const char *text;
                void (*run)(R5900Context *ctx);
            };
#define MMI_TEST_STATEMENT(...) MmiStatement{#__VA_ARGS__, [](R5900Context *ctx) { __VA_ARGS__ }}

            struct MmiRow
            {
                const char *inputs;
                const uint32_t *rs;
                const uint32_t *rt;
                const uint32_t *rd; // rd before the instruction
                uint32_t expectedRd[4];
                uint64_t expectedHiLo[4];
            };

            struct MmiCase
            {
                const char *name;
                uint32_t function;
                uint32_t sa;
                uint8_t rd;
                uint8_t rs;
                uint8_t rt;
                bool checksRd;
                bool checksHiLo;
                uint32_t saRegister; // SA in bits, as MTSAB leaves it
                MmiStatement statement;
                std::vector<MmiRow> rows;
            };

            const std::vector<MmiCase> cases = {
            {"PADDW", MMI_MMI0, MMI0_PADDW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PADDW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0xFFFFFFFEu, 0xFFFFFFFEu, 0xFFFFFFFEu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADD226u, 0xDEADD226u, 0xDEADD226u, 0xDEADD226u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x017F92FFu, 0xFF807F33u, 0x68B3D777u, 0xFEF87EFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00017FFFu, 0x12347FFEu, 0x1233D678u, 0xFFFED677u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x7FFFFFFFu, 0x7FFFFFFFu, 0x92345677u, 0x92345677u}},
                }},
            {"PSUBW", MMI_MMI0, MMI0_PSUBW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PSUBW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000002u, 0x00000001u, 0x00000001u, 0x00000001u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x21525448u, 0x2152544Au, 0x2152544Cu, 0x2152544Eu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0xFF816E01u, 0x007F80CBu, 0xBBB4D579u, 0x00067FFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0xFFFF8001u, 0xEDCB8000u, 0x1234D678u, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80000001u, 0x7FFFFFFFu, 0x92345679u, 0x6DCBA987u}},
                }},
            {"PCGTW", MMI_MMI0, MMI0_PCGTW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PCGTW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu}},
                }},
            {"PMAXW", MMI_MMI0, MMI0_PMAXW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PMAXW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00001337u, 0x00001338u, 0x00001339u, 0x0000133Au}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80FF127Fu, 0xFFFFFFFFu, 0x567F80FFu, 0x7F7F7F7Fu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x8000FFFFu, 0x12347FFFu, 0x12345678u, 0x7FFF7FFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu}},
                }},
            {"PADDH", MMI_MMI0, MMI0_PADDH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PADDH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFF0000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0xFFFEFFFEu, 0xFFFEFFFEu, 0xFFFEFFFEu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADD226u, 0xDEADD226u, 0xDEADD226u, 0xDEADD226u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x017F92FFu, 0xFF7F7F33u, 0x68B3D777u, 0xFEF77EFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00007FFFu, 0x12337FFEu, 0x1233D678u, 0xFFFED677u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x7FFFFFFFu, 0x7FFFFFFFu, 0x92335677u, 0x92335677u}},
                }},
            {"PSUBH", MMI_MMI0, MMI0_PSUBH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PSUBH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00010002u, 0x00010001u, 0x00010001u, 0x00010001u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x21535448u, 0x2153544Au, 0x2153544Cu, 0x2153544Eu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0xFF816E01u, 0x007F80CBu, 0xBBB5D579u, 0x00077FFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00008001u, 0xEDCB8000u, 0x1235D678u, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80010001u, 0x7FFFFFFFu, 0x92355679u, 0x6DCBA987u}},
                }},
            {"PCGTH", MMI_MMI0, MMI0_PCGTH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PCGTH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00000000u, 0xFFFF0000u, 0x0000FFFFu, 0xFFFFFFFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0x0000FFFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x0000FFFFu, 0xFFFF0000u, 0x0000FFFFu, 0xFFFF0000u}},
                }},
            {"PMAXH", MMI_MMI0, MMI0_PMAXH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PMAXH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00001337u, 0x00001338u, 0x00001339u, 0x0000133Au}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80FF127Fu, 0xFFFF7F34u, 0x567F5678u, 0x7F7F7F7Fu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x8000FFFFu, 0x12347FFFu, 0x12345678u, 0x7FFF7FFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0xFFFF0000u, 0xFFFF0000u, 0x7FFF5678u, 0x7FFF5678u}},
                }},
            {"PADDB", MMI_MMI0, MMI0_PADDB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PADDB(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFF00u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0xFEFEFEFEu, 0xFEFEFEFEu, 0xFEFEFEFEu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADD126u, 0xDEADD126u, 0xDEADD126u, 0xDEADD126u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x007F92FFu, 0xFE7F7E33u, 0x68B3D677u, 0xFEF77EFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00007FFFu, 0x11337EFEu, 0x1133D678u, 0xFEFED577u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x7FFFFFFFu, 0x7FFFFFFFu, 0x91335577u, 0x91335577u}},
                }},
            {"PSUBB", MMI_MMI0, MMI0_PSUBB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PSUBB(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x01010102u, 0x01010101u, 0x01010101u, 0x01010101u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x22535548u, 0x2253554Au, 0x2253554Cu, 0x2253554Eu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00816E01u, 0x007F80CBu, 0xBCB5D679u, 0x000780FFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00008101u, 0xEDCB8000u, 0x1335D678u, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x81010101u, 0x7FFFFFFFu, 0x93355779u, 0x6DCBA987u}},
                }},
            {"PCGTB", MMI_MMI0, MMI0_PCGTB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PCGTB(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00000000u, 0x00FF0000u, 0x0000FFFFu, 0x00FFFFFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x000000FFu, 0x00000000u, 0xFFFFFFFFu, 0x0000FF00u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00FFFFFFu, 0xFF000000u, 0x00FFFFFFu, 0xFF000000u}},
                }},
            {"PADDSW", MMI_MMI0, MMI0_PADDSW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PADDSW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFEu, 0xFFFFFFFEu, 0xFFFFFFFEu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADD226u, 0xDEADD226u, 0xDEADD226u, 0xDEADD226u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80000000u, 0xFF807F33u, 0x68B3D777u, 0x7FFFFFFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x80000000u, 0x12347FFEu, 0x1233D678u, 0x7FFFFFFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80000000u, 0x80000000u, 0x7FFFFFFFu, 0x7FFFFFFFu}},
                }},
            {"PSUBSW", MMI_MMI0, MMI0_PSUBSW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PSUBSW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000002u, 0x00000001u, 0x00000001u, 0x00000001u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x21525448u, 0x2152544Au, 0x2152544Cu, 0x2152544Eu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0xFF816E01u, 0x007F80CBu, 0xBBB4D579u, 0x00067FFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0xFFFF8001u, 0xEDCB8000u, 0x1234D678u, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80000001u, 0x7FFFFFFFu, 0x92345679u, 0x6DCBA987u}},
                }},
            {"PEXTLW", MMI_MMI0, MMI0_PEXTLW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PEXTLW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0x00000001u, 0xFFFFFFFFu, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADBEEFu, 0x00001337u, 0xDEADBEEEu, 0x00001338u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80FF127Fu, 0x80808080u, 0xFF807F34u, 0xFFFFFFFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x8000FFFFu, 0x80008000u, 0x12347FFFu, 0xFFFFFFFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0xFFFFFFFFu, 0x80000000u, 0x80000000u, 0xFFFFFFFFu}},
                }},
            {"PPACW", MMI_MMI0, MMI0_PPACW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PPACW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000001u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFFu, 0x80000000u, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADBEEFu, 0xDEADBEEDu, 0x00001337u, 0x00001339u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80FF127Fu, 0x567F80FFu, 0x80808080u, 0x12345678u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x8000FFFFu, 0xFFFF8000u, 0x80008000u, 0x12345678u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u, 0x12345678u}},
                }},
            {"PADDSH", MMI_MMI0, MMI0_PADDSH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_adds_epi16(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFF0000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFEFFFEu, 0xFFFEFFFEu, 0xFFFEFFFEu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADD226u, 0xDEADD226u, 0xDEADD226u, 0xDEADD226u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x800092FFu, 0xFF7F7F33u, 0x68B3D777u, 0x7FFF7EFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x80008000u, 0x12337FFEu, 0x1233D678u, 0x7FFF7FFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x8000FFFFu, 0x8000FFFFu, 0x7FFF5677u, 0x7FFF5677u}},
                }},
            {"PSUBSH", MMI_MMI0, MMI0_PSUBSH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_subs_epi16(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00010002u, 0x00010001u, 0x00010001u, 0x00010001u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x21535448u, 0x2153544Au, 0x2153544Cu, 0x2153544Eu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0xFF818000u, 0x007F80CBu, 0xBBB57FFFu, 0x00077FFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00008001u, 0xEDCB8000u, 0x12357FFFu, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80010001u, 0x7FFFFFFFu, 0x92355679u, 0x6DCBA987u}},
                }},
            {"PEXTLH", MMI_MMI0, MMI0_PEXTLH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PEXTLH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x0001FFFFu, 0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x80008000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x1337BEEFu, 0x0000DEADu, 0x1338BEEEu, 0x0000DEADu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x8080127Fu, 0x808080FFu, 0xFFFF7F34u, 0xFFFFFF80u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x8000FFFFu, 0x80008000u, 0xFFFF7FFFu, 0xFFFF1234u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x0000FFFFu, 0x8000FFFFu, 0xFFFF0000u, 0xFFFF8000u}},
                }},
            {"PPACH", MMI_MMI0, MMI0_PPACH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PPACH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000001u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFF0000u, 0xFFFFFFFFu, 0xFFFF0000u, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xBEEEBEEFu, 0xBEECBEEDu, 0x13381337u, 0x133A1339u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x7F34127Fu, 0xFF8080FFu, 0xFFFF8080u, 0x7F7F5678u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x7FFFFFFFu, 0x56788000u, 0xFFFF8000u, 0x7FFF5678u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x0000FFFFu, 0x5678FFFFu, 0xFFFF0000u, 0xFFFF5678u}},
                }},
            {"PADDSB", MMI_MMI0, MMI0_PADDSB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_adds_epi8(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFF00u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFEFEFEFEu, 0xFEFEFEFEu, 0xFEFEFEFEu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADD126u, 0xDEADD126u, 0xDEADD126u, 0xDEADD126u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x808092FFu, 0xFE807E33u, 0x687FD677u, 0x7F7F7EFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x800080FFu, 0x11337EFEu, 0x1133D678u, 0x7FFE7F77u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80FFFFFFu, 0x80FFFFFFu, 0x7F335577u, 0x7F335577u}},
                }},
            {"PSUBSB", MMI_MMI0, MMI0_PSUBSB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_subs_epi8(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x01010102u, 0x01010101u, 0x01010101u, 0x01010101u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x22535548u, 0x2253554Au, 0x2253554Cu, 0x2253554Eu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00818080u, 0x007F80CBu, 0xBCB57F79u, 0x00077F7Fu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00008101u, 0xEDCB8000u, 0x13357F78u, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x81010101u, 0x7FFFFFFFu, 0x93355779u, 0x6DCBA987u}},
                }},
            {"PEXTLB", MMI_MMI0, MMI0_PEXTLB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PEXTLB(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00FF01FFu, 0x00FF00FFu, 0x00FF00FFu, 0x00FF00FFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x80800000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x13BE37EFu, 0x00DE00ADu, 0x13BE38EEu, 0x00DE00ADu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x8012807Fu, 0x808080FFu, 0xFF7FFF34u, 0xFFFFFF80u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x80FF00FFu, 0x80800000u, 0xFF7FFFFFu, 0xFF12FF34u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00FF00FFu, 0x80FF00FFu, 0xFF00FF00u, 0xFF80FF00u}},
                }},
            {"PPACB", MMI_MMI0, MMI0_PPACB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PPACB(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000001u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFF0000u, 0xFFFFFFFFu, 0xFFFF0000u, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xADEEADEFu, 0xADECADEDu, 0x00380037u, 0x003A0039u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x8034FF7Fu, 0x78807FFFu, 0xFFFF8080u, 0x7F7F3478u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x34FF00FFu, 0xFF78FF00u, 0xFFFF0000u, 0xFFFF3478u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x0000FFFFu, 0x3478FFFFu, 0xFFFF0000u, 0xFFFF3478u}},
                }},
            {"PEXT5", MMI_MMI0, MMI0_PEXT5, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT({ __m128i rt = GPR_VEC(ctx, 5); __m128i m1 = _mm_set1_epi32(0x0000001F); __m128i m2 = _mm_set1_epi32(0x000003E0); __m128i m3 = _mm_set1_epi32(0x00007C00); __m128i m4 = _mm_set1_epi32(0x00008000); __m128i a1 = _mm_slli_epi32(_mm_and_si128(rt, m1), 3); __m128i a2 = _mm_slli_epi32(_mm_and_si128(rt, m2), 6); __m128i a3 = _mm_slli_epi32(_mm_and_si128(rt, m3), 9); __m128i a4 = _mm_slli_epi32(_mm_and_si128(rt, m4), 16); SET_GPR_VEC(ctx, 3, _mm_or_si128(_mm_or_si128(a1, a2), _mm_or_si128(a3, a4))); }),
                {
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000008u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000008u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000008u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S16_MIN", nullptr, kS16Min, kGarbage1, {0x80000000u, 0x80F8F8F8u, 0x80F8F8F8u, 0x80F8F8F8u}},
                    {"C_GARBAGE1", nullptr, kGarbage1, kGarbage1, {0x0020C8B8u, 0x0020C8C0u, 0x0020C8C8u, 0x0020C8D0u}},
                    {"C_P_S8_A", nullptr, kPS8A, kGarbage1, {0x80002000u, 0x80F8F8F8u, 0x00A898C0u, 0x00F8D8F8u}},
                    {"C_P_S16_A", nullptr, kPS16A, kGarbage1, {0x80000000u, 0x80F8F8F8u, 0x00A898C0u, 0x00F8F8F8u}},
                    {"C_P_S32_A", nullptr, kPS32A, kGarbage1, {0x00000000u, 0x80F8F8F8u, 0x00A898C0u, 0x80F8F8F8u}},
                }},
            {"PPAC5", MMI_MMI0, MMI0_PPAC5, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT({ __m128i rt = GPR_VEC(ctx, 5); __m128i m1 = _mm_set1_epi32(0x0000001F); __m128i m2 = _mm_set1_epi32(0x000003E0); __m128i m3 = _mm_set1_epi32(0x00007C00); __m128i m4 = _mm_set1_epi32(0x00008000); __m128i a1 = _mm_and_si128(_mm_srli_epi32(rt, 3), m1); __m128i a2 = _mm_and_si128(_mm_srli_epi32(rt, 6), m2); __m128i a3 = _mm_and_si128(_mm_srli_epi32(rt, 9), m3); __m128i a4 = _mm_and_si128(_mm_srli_epi32(rt, 16), m4); SET_GPR_VEC(ctx, 3, _mm_or_si128(_mm_or_si128(a1, a2), _mm_or_si128(a3, a4))); }),
                {
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S16_MIN", nullptr, kS16Min, kGarbage1, {0x0000FE00u, 0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu}},
                    {"C_GARBAGE1", nullptr, kGarbage1, kGarbage1, {0x00000046u, 0x00000047u, 0x00000047u, 0x00000047u}},
                    {"C_P_S8_A", nullptr, kPS8A, kGarbage1, {0x0000C210u, 0x0000FFFFu, 0x0000194Fu, 0x00003DEFu}},
                    {"C_P_S16_A", nullptr, kPS16A, kGarbage1, {0x00008200u, 0x0000FFFFu, 0x0000194Fu, 0x00007DFFu}},
                    {"C_P_S32_A", nullptr, kPS32A, kGarbage1, {0x00008000u, 0x0000FFFFu, 0x0000194Fu, 0x00007FFFu}},
                }},
            {"PCEQW", MMI_MMI1, MMI1_PCEQW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PCEQW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PMINW", MMI_MMI1, MMI1_PMINW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PMINW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADBEEFu, 0xDEADBEEEu, 0xDEADBEEDu, 0xDEADBEECu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80808080u, 0xFF807F34u, 0x12345678u, 0x7F78FF80u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x80008000u, 0xFFFFFFFFu, 0xFFFF8000u, 0x7FFF5678u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80000000u, 0x80000000u, 0x12345678u, 0x12345678u}},
                }},
            {"PADSBH", MMI_MMI1, MMI1_PADSBH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT({ __m128i rs = GPR_VEC(ctx, 4); __m128i rt = GPR_VEC(ctx, 5); __m128i sub = _mm_sub_epi16(rs, rt); __m128i add = _mm_add_epi16(rs, rt); SET_GPR_VEC(ctx, 3, _mm_unpacklo_epi64(sub, _mm_unpackhi_epi64(add, add))); }),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00010002u, 0x00010001u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0xFFFEFFFEu, 0xFFFEFFFEu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x21535448u, 0x2153544Au, 0xDEADD226u, 0xDEADD226u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0xFF816E01u, 0x007F80CBu, 0x68B3D777u, 0xFEF77EFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00008001u, 0xEDCB8000u, 0x1233D678u, 0xFFFED677u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80010001u, 0x7FFFFFFFu, 0x92335677u, 0x92335677u}},
                }},
            {"PCEQH", MMI_MMI1, MMI1_PCEQH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PCEQH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0xFFFF0000u, 0x00000000u, 0x00000000u, 0xFFFF0000u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PMINH", MMI_MMI1, MMI1_PMINH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PMINH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADBEEFu, 0xDEADBEEEu, 0xDEADBEEDu, 0xDEADBEECu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80808080u, 0xFF80FFFFu, 0x123480FFu, 0x7F78FF80u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x80008000u, 0xFFFFFFFFu, 0xFFFF8000u, 0x7FFF5678u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x8000FFFFu, 0x8000FFFFu, 0x1234FFFFu, 0x1234FFFFu}},
                }},
            {"PCEQB", MMI_MMI1, MMI1_PCEQB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PCEQB(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0xFF000000u, 0xFF000000u, 0x00000000u, 0xFF000000u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0xFFFF0000u, 0x000000FFu, 0x00000000u, 0xFFFF0000u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PADDUW", MMI_MMI1, MMI1_PADDUW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, ps2_paddu32(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADD226u, 0xDEADD226u, 0xDEADD226u, 0xDEADD226u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x68B3D777u, 0xFEF87EFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFED677u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x92345677u, 0x92345677u}},
                }},
            {"PSUBUW", MMI_MMI1, MMI1_PSUBUW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, ps2_psubu32(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00000000u, 0x007F80CBu, 0x00000000u, 0x00067FFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00000000u, 0xEDCB8000u, 0x00000000u, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x6DCBA987u}},
                }},
            {"PEXTUW", MMI_MMI1, MMI1_PEXTUW, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PEXTUW(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADBEEDu, 0x00001339u, 0xDEADBEECu, 0x0000133Au}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x567F80FFu, 0x12345678u, 0x7F78FF80u, 0x7F7F7F7Fu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0xFFFF8000u, 0x12345678u, 0x7FFF5678u, 0x7FFF7FFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x7FFFFFFFu, 0x12345678u, 0x12345678u, 0x7FFFFFFFu}},
                }},
            {"PEXTUH", MMI_MMI1, MMI1_PEXTUH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PEXTUH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x1339BEEDu, 0x0000DEADu, 0x133ABEECu, 0x0000DEADu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x567880FFu, 0x1234567Fu, 0x7F7FFF80u, 0x7F7F7F78u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x56788000u, 0x1234FFFFu, 0x7FFF5678u, 0x7FFF7FFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x5678FFFFu, 0x12347FFFu, 0xFFFF5678u, 0x7FFF1234u}},
                }},
            {"PADDUB", MMI_MMI1, MMI1_PADDUB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_adds_epu8(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFF000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADD1FFu, 0xDEADD1FFu, 0xDEADD1FFu, 0xDEADD1FFu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0xFFFF92FFu, 0xFFFFFFFFu, 0x68B3D6FFu, 0xFEF7FFFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0xFF00FFFFu, 0xFFFFFFFFu, 0xFFFFD678u, 0xFEFFD5FFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x91FFFFFFu, 0x91FFFFFFu}},
                }},
            {"PSUBUB", MMI_MMI1, MMI1_PSUBUB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_subs_epu8(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x00006E01u, 0x007F80CBu, 0x00000000u, 0x00070000u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00000000u, 0xEDCB8000u, 0x00000078u, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00000000u, 0x7FFFFFFFu, 0x00000000u, 0x6DCBA987u}},
                }},
            {"PEXTUB", MMI_MMI1, MMI1_PEXTUB, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PEXTUB(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00FF00FFu, 0x00FF00FFu, 0x00FF00FFu, 0x00FF00FFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x13BE39EDu, 0x00DE00ADu, 0x13BE3AECu, 0x00DE00ADu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x568078FFu, 0x1256347Fu, 0x7FFF7F80u, 0x7F7F7F78u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x56807800u, 0x12FF34FFu, 0x7F56FF78u, 0x7F7FFFFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x56FF78FFu, 0x127F34FFu, 0xFF56FF78u, 0x7F12FF34u}},
                }},
            {"QFSRV mtsab 1", MMI_MMI1, MMI1_QFSRV, 3, 4, 5, true, false, 8,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_QFSRV(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5), ctx->sa & 0x7F));),
                {
                    {"rs = C_SHIFT_PATTERN1, rt = C_SHIFT_PATTERN2", kShiftPattern1, kShiftPattern2, kGarbage1, {0x12AABBCCu, 0xFF121212u, 0xDEFFFFFFu, 0x781337C0u}},
                }},
            {"QFSRV mtsab 4", MMI_MMI1, MMI1_QFSRV, 3, 4, 5, true, false, 32,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_QFSRV(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5), ctx->sa & 0x7F));),
                {
                    {"rs = C_SHIFT_PATTERN1, rt = C_SHIFT_PATTERN2", kShiftPattern1, kShiftPattern2, kGarbage1, {0x12121212u, 0xFFFFFFFFu, 0x1337C0DEu, 0x12345678u}},
                }},
            {"QFSRV mtsab 9", MMI_MMI1, MMI1_QFSRV, 3, 4, 5, true, false, 72,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_QFSRV(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5), ctx->sa & 0x7F));),
                {
                    {"rs = C_SHIFT_PATTERN1, rt = C_SHIFT_PATTERN2", kShiftPattern1, kShiftPattern2, kGarbage1, {0xDEFFFFFFu, 0x781337C0u, 0xF0123456u, 0x449ABCDEu}},
                }},
            {"QFSRV mtsab 15", MMI_MMI1, MMI1_QFSRV, 3, 4, 5, true, false, 120,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_QFSRV(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5), ctx->sa & 0x7F));),
                {
                    {"rs = C_SHIFT_PATTERN1, rt = C_SHIFT_PATTERN2", kShiftPattern1, kShiftPattern2, kGarbage1, {0x34567813u, 0xBCDEF012u, 0x2233449Au, 0xADBEEF11u}},
                }},
            {"QFSRV mtsab 16", MMI_MMI1, MMI1_QFSRV, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_QFSRV(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5), ctx->sa & 0x7F));),
                {
                    {"rs = C_SHIFT_PATTERN1, rt = C_SHIFT_PATTERN2", kShiftPattern1, kShiftPattern2, kGarbage1, {0xAABBCCDDu, 0x12121212u, 0xFFFFFFFFu, 0x1337C0DEu}},
                }},
            {"PMFHI", MMI_MMI2, MMI2_PMFHI, 3, 0, 0, true, true, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_set_epi64x((int64_t)ctx->hi1, (int64_t)ctx->hi));),
                {
                    {"C_ZERO (C_HILO)", nullptr, nullptr, kZero, {0x89ABCDEFu, 0x01234567u, 0xABCDEF01u, 0x23456789u}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_NEGONE (C_HILO)", nullptr, nullptr, kNegOne, {0x89ABCDEFu, 0x01234567u, 0xABCDEF01u, 0x23456789u}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_GARBAGE1 (C_HILO)", nullptr, nullptr, kGarbage1, {0x89ABCDEFu, 0x01234567u, 0xABCDEF01u, 0x23456789u}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                }},
            {"PMFLO", MMI_MMI2, MMI2_PMFLO, 3, 0, 0, true, true, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_set_epi64x((int64_t)ctx->lo1, (int64_t)ctx->lo));),
                {
                    {"C_ZERO (C_HILO)", nullptr, nullptr, kZero, {0x9ABCDEF0u, 0x12345678u, 0xCDEF0123u, 0x456789ABu}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_NEGONE (C_HILO)", nullptr, nullptr, kNegOne, {0x9ABCDEF0u, 0x12345678u, 0xCDEF0123u, 0x456789ABu}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_GARBAGE1 (C_HILO)", nullptr, nullptr, kGarbage1, {0x9ABCDEF0u, 0x12345678u, 0xCDEF0123u, 0x456789ABu}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                }},
            {"PINTH", MMI_MMI2, MMI2_PINTH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PINTH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFF0000u, 0xFFFF8000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x1339BEEFu, 0x0000DEADu, 0x133ABEEEu, 0x0000DEADu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x5678127Fu, 0x123480FFu, 0x7F7F7F34u, 0x7F7FFF80u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x5678FFFFu, 0x12348000u, 0x7FFF7FFFu, 0x7FFF1234u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x5678FFFFu, 0x1234FFFFu, 0xFFFF0000u, 0x7FFF8000u}},
                }},
            {"PCPYLD", MMI_MMI2, MMI2_PCPYLD, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PCPYLD(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000001u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFFu, 0x80000000u, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADBEEFu, 0xDEADBEEEu, 0x00001337u, 0x00001338u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80FF127Fu, 0xFF807F34u, 0x80808080u, 0xFFFFFFFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x8000FFFFu, 0x12347FFFu, 0x80008000u, 0xFFFFFFFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0xFFFFFFFFu, 0x80000000u, 0x80000000u, 0xFFFFFFFFu}},
                }},
            {"PAND", MMI_MMI2, MMI2_PAND, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PAND(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00001227u, 0x00001228u, 0x00001229u, 0x00001228u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80800000u, 0xFF807F34u, 0x12340078u, 0x7F787F00u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x80008000u, 0x12347FFFu, 0x12340000u, 0x7FFF5678u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x80000000u, 0x80000000u, 0x12345678u, 0x12345678u}},
                }},
            {"PXOR", MMI_MMI2, MMI2_PXOR, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PXOR(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFEu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADADD8u, 0xDEADADD6u, 0xDEADADD4u, 0xDEADADD6u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x007F92FFu, 0x007F80CBu, 0x444BD687u, 0x000780FFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x00007FFFu, 0xEDCB8000u, 0xEDCBD678u, 0x00002987u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x7FFFFFFFu, 0x7FFFFFFFu, 0x6DCBA987u, 0x6DCBA987u}},
                }},
            {"PEXEH", MMI_MMI2, MMI2_PEXEH, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_shufflelo_epi16(_mm_shufflehi_epi16(GPR_VEC(ctx, 5), _MM_SHUFFLE(3,0,1,2)), _MM_SHUFFLE(3,0,1,2)));),
                {
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u}},
                    {"C_S16_MIN", nullptr, kS16Min, kGarbage1, {0xFFFFFFFFu, 0xFFFF8000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1", nullptr, kGarbage1, kGarbage1, {0x00001338u, 0x00001337u, 0x0000133Au, 0x00001339u}},
                    {"C_P_S8_A", nullptr, kPS8A, kGarbage1, {0x8080FFFFu, 0xFFFF8080u, 0x12347F7Fu, 0x7F7F5678u}},
                    {"C_P_S16_A", nullptr, kPS16A, kGarbage1, {0x8000FFFFu, 0xFFFF8000u, 0x12347FFFu, 0x7FFF5678u}},
                    {"C_P_S32_A", nullptr, kPS32A, kGarbage1, {0x8000FFFFu, 0xFFFF0000u, 0x1234FFFFu, 0x7FFF5678u}},
                }},
            {"PREVH", MMI_MMI2, MMI2_PREVH, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT({ __m128i mask = _mm_setr_epi8(6,7, 4,5, 2,3, 0,1, 14,15, 12,13, 10,11, 8,9); SET_GPR_VEC(ctx, 3, PS2_SHUFFLE_EPI8(GPR_VEC(ctx, 5), mask)); }),
                {
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00010000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00010000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00010000u, 0x00000000u, 0x00000000u}},
                    {"C_S16_MIN", nullptr, kS16Min, kGarbage1, {0xFFFFFFFFu, 0x8000FFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1", nullptr, kGarbage1, kGarbage1, {0x13380000u, 0x13370000u, 0x133A0000u, 0x13390000u}},
                    {"C_P_S8_A", nullptr, kPS8A, kGarbage1, {0xFFFFFFFFu, 0x80808080u, 0x7F7F7F7Fu, 0x56781234u}},
                    {"C_P_S16_A", nullptr, kPS16A, kGarbage1, {0xFFFFFFFFu, 0x80008000u, 0x7FFF7FFFu, 0x56781234u}},
                    {"C_P_S32_A", nullptr, kPS32A, kGarbage1, {0xFFFFFFFFu, 0x00008000u, 0xFFFF7FFFu, 0x56781234u}},
                }},
            {"PEXEW", MMI_MMI2, MMI2_PEXEW, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_shuffle_epi32(GPR_VEC(ctx, 5), _MM_SHUFFLE(3,0,1,2)));),
                {
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u}},
                    {"C_S16_MIN", nullptr, kS16Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFF8000u, 0xFFFFFFFFu}},
                    {"C_GARBAGE1", nullptr, kGarbage1, kGarbage1, {0x00001339u, 0x00001338u, 0x00001337u, 0x0000133Au}},
                    {"C_P_S8_A", nullptr, kPS8A, kGarbage1, {0x12345678u, 0xFFFFFFFFu, 0x80808080u, 0x7F7F7F7Fu}},
                    {"C_P_S16_A", nullptr, kPS16A, kGarbage1, {0x12345678u, 0xFFFFFFFFu, 0x80008000u, 0x7FFF7FFFu}},
                    {"C_P_S32_A", nullptr, kPS32A, kGarbage1, {0x12345678u, 0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu}},
                }},
            {"PMTHI", MMI_MMI3, MMI3_PMTHI, 0, 4, 0, false, true, 0,
                MMI_TEST_STATEMENT(ctx->hi = GPR_U64(ctx, 4); ctx->hi1 = (uint64_t)PS2_EXTRACT_EPI64_1(GPR_VEC(ctx, 4));),
                {
                    {"C_NEGONE (C_HILO)", kNegOne, nullptr, nullptr, {}, {0xFFFFFFFFFFFFFFFFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFFFFFFFFFull, 0x456789ABCDEF0123ull}},
                    {"C_GARBAGE1 (C_HILO)", kGarbage1, nullptr, nullptr, {}, {0x0000133800001337ull, 0x123456789ABCDEF0ull, 0x0000133A00001339ull, 0x456789ABCDEF0123ull}},
                    {"C_P_S32_A (C_HILO)", kPS32A, nullptr, nullptr, {}, {0xFFFFFFFF80000000ull, 0x123456789ABCDEF0ull, 0x7FFFFFFF12345678ull, 0x456789ABCDEF0123ull}},
                }},
            {"PMTLO", MMI_MMI3, MMI3_PMTLO, 0, 4, 0, false, true, 0,
                MMI_TEST_STATEMENT(ctx->lo = GPR_U64(ctx, 4); ctx->lo1 = (uint64_t)PS2_EXTRACT_EPI64_1(GPR_VEC(ctx, 4));),
                {
                    {"C_NEGONE (C_HILO)", kNegOne, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0xFFFFFFFFFFFFFFFFull, 0x23456789ABCDEF01ull, 0xFFFFFFFFFFFFFFFFull}},
                    {"C_GARBAGE1 (C_HILO)", kGarbage1, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0x0000133800001337ull, 0x23456789ABCDEF01ull, 0x0000133A00001339ull}},
                    {"C_P_S32_A (C_HILO)", kPS32A, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0xFFFFFFFF80000000ull, 0x23456789ABCDEF01ull, 0x7FFFFFFF12345678ull}},
                }},
            {"PINTEH", MMI_MMI3, MMI3_PINTEH, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PINTEH(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x0001FFFFu, 0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x1337BEEFu, 0x1338BEEEu, 0x1339BEEDu, 0x133ABEECu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x8080127Fu, 0xFFFF7F34u, 0x567880FFu, 0x7F7FFF80u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x8000FFFFu, 0xFFFF7FFFu, 0x56788000u, 0x7FFF5678u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x0000FFFFu, 0xFFFF0000u, 0x5678FFFFu, 0xFFFF5678u}},
                }},
            {"PCPYUD", MMI_MMI3, MMI3_PCPYUD, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_unpackhi_epi64(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x00001339u, 0x0000133Au, 0xDEADBEEDu, 0xDEADBEECu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x12345678u, 0x7F7F7F7Fu, 0x567F80FFu, 0x7F78FF80u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x12345678u, 0x7FFF7FFFu, 0xFFFF8000u, 0x7FFF5678u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x12345678u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x12345678u}},
                }},
            {"POR", MMI_MMI3, MMI3_POR, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_POR(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xDEADBFFFu, 0xDEADBFFEu, 0xDEADBFFDu, 0xDEADBFFEu}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x80FF92FFu, 0xFFFFFFFFu, 0x567FD6FFu, 0x7F7FFFFFu}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x8000FFFFu, 0xFFFFFFFFu, 0xFFFFD678u, 0x7FFF7FFFu}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu}},
                }},
            {"PNOR", MMI_MMI3, MMI3_PNOR, 3, 4, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, PS2_PNOR(GPR_VEC(ctx, 4), GPR_VEC(ctx, 5)));),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x7FFFFFFFu, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x21524000u, 0x21524001u, 0x21524002u, 0x21524001u}},
                    {"C_P_S8_A, C_P_S8_B", kPS8A, kPS8B, kGarbage1, {0x7F006D00u, 0x00000000u, 0xA9802900u, 0x80800000u}},
                    {"C_P_S16_A, C_P_S16_B", kPS16A, kPS16B, kGarbage1, {0x7FFF0000u, 0x00000000u, 0x00002987u, 0x80008000u}},
                    {"C_P_S32_A, C_P_S32_B", kPS32A, kPS32B, kGarbage1, {0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u}},
                }},
            {"PEXCH", MMI_MMI3, MMI3_PEXCH, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_shufflelo_epi16(_mm_shufflehi_epi16(GPR_VEC(ctx, 5), _MM_SHUFFLE(3,1,2,0)), _MM_SHUFFLE(3,1,2,0)));),
                {
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S16_MIN", nullptr, kS16Min, kGarbage1, {0xFFFF8000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1", nullptr, kGarbage1, kGarbage1, {0x13381337u, 0x00000000u, 0x133A1339u, 0x00000000u}},
                    {"C_P_S8_A", nullptr, kPS8A, kGarbage1, {0xFFFF8080u, 0xFFFF8080u, 0x7F7F5678u, 0x7F7F1234u}},
                    {"C_P_S16_A", nullptr, kPS16A, kGarbage1, {0xFFFF8000u, 0xFFFF8000u, 0x7FFF5678u, 0x7FFF1234u}},
                    {"C_P_S32_A", nullptr, kPS32A, kGarbage1, {0xFFFF0000u, 0xFFFF8000u, 0xFFFF5678u, 0x7FFF1234u}},
                }},
            {"PCPYH", MMI_MMI3, MMI3_PCPYH, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT({ __m128i src = GPR_VEC(ctx, 5); uint16_t l = _mm_extract_epi16(src, 0); uint16_t h = _mm_extract_epi16(src, 4); SET_GPR_VEC(ctx, 3, _mm_set_epi16(h,h,h,h, l,l,l,l)); }),
                {
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00010001u, 0x00010001u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00010001u, 0x00010001u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00010001u, 0x00010001u, 0x00000000u, 0x00000000u}},
                    {"C_S16_MIN", nullptr, kS16Min, kGarbage1, {0x80008000u, 0x80008000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1", nullptr, kGarbage1, kGarbage1, {0x13371337u, 0x13371337u, 0x13391339u, 0x13391339u}},
                    {"C_P_S8_A", nullptr, kPS8A, kGarbage1, {0x80808080u, 0x80808080u, 0x56785678u, 0x56785678u}},
                    {"C_P_S16_A", nullptr, kPS16A, kGarbage1, {0x80008000u, 0x80008000u, 0x56785678u, 0x56785678u}},
                    {"C_P_S32_A", nullptr, kPS32A, kGarbage1, {0x00000000u, 0x00000000u, 0x56785678u, 0x56785678u}},
                }},
            {"PEXCW", MMI_MMI3, MMI3_PEXCW, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_shuffle_epi32(GPR_VEC(ctx, 5), _MM_SHUFFLE(3,1,2,0)));),
                {
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_ONE", nullptr, kOne, kGarbage1, {0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S16_MIN", nullptr, kS16Min, kGarbage1, {0xFFFF8000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_GARBAGE1", nullptr, kGarbage1, kGarbage1, {0x00001337u, 0x00001339u, 0x00001338u, 0x0000133Au}},
                    {"C_P_S8_A", nullptr, kPS8A, kGarbage1, {0x80808080u, 0x12345678u, 0xFFFFFFFFu, 0x7F7F7F7Fu}},
                    {"C_P_S16_A", nullptr, kPS16A, kGarbage1, {0x80008000u, 0x12345678u, 0xFFFFFFFFu, 0x7FFF7FFFu}},
                    {"C_P_S32_A", nullptr, kPS32A, kGarbage1, {0x80000000u, 0x12345678u, 0xFFFFFFFFu, 0x7FFFFFFFu}},
                }},
            {"MADD", MMI_MADD, 0, 3, 4, 5, true, true, 0,
                MMI_TEST_STATEMENT({ uint64_t acc = Ps2HiLoToU64(ctx->hi, ctx->lo); int64_t prod = (int64_t)GPR_S32(ctx, 4) * (int64_t)GPR_S32(ctx, 5); int64_t result = acc + prod; ctx->lo = Ps2SignExt32ToU64((uint32_t)result); ctx->hi = Ps2SignExt32ToU64((uint32_t)(result >> 32)); SET_GPR_S32(ctx, 3, (int32_t)result); }),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x9ABCDEEFu, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0xFFFFFFFF89ABCDEFull, 0xFFFFFFFF9ABCDEEFull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_S32_MAX, C_S32_MAX", kS32Max, kS32Max, kGarbage1, {0x9ABCDEF1u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0xFFFFFFFFC9ABCDEEull, 0xFFFFFFFF9ABCDEF1ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x9ABCDEF0u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0xFFFFFFFFC9ABCDEFull, 0xFFFFFFFF9ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x573CA149u, 0x00000000u, 0x00001339u, 0x0000133Au}, {0xFFFFFFFF89ABCB6Full, 0x00000000573CA149ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_TWOTWOTWOTWO, C_ONEONEONEONE", kTwos4, kOnes4, kGarbage1, {0x9ABCDEF2u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0xFFFFFFFF89ABCDEFull, 0xFFFFFFFF9ABCDEF2ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                }},
            {"MADDU", MMI_MADDU, 0, 3, 4, 5, true, true, 0,
                MMI_TEST_STATEMENT({ uint64_t acc = Ps2HiLoToU64(ctx->hi, ctx->lo); uint64_t prod = (uint64_t)GPR_U32(ctx, 4) * (uint64_t)GPR_U32(ctx, 5); uint64_t result = acc + prod; ctx->lo = Ps2SignExt32ToU64((uint32_t)result); ctx->hi = Ps2SignExt32ToU64((uint32_t)(result >> 32)); SET_GPR_S32(ctx, 3, (int32_t)result); }),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0x9ABCDEEFu, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0xFFFFFFFF89ABCDF0ull, 0xFFFFFFFF9ABCDEEFull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_S32_MAX, C_S32_MAX", kS32Max, kS32Max, kGarbage1, {0x9ABCDEF1u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0xFFFFFFFFC9ABCDEEull, 0xFFFFFFFF9ABCDEF1ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x9ABCDEF0u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0xFFFFFFFFC9ABCDEFull, 0xFFFFFFFF9ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x573CA149u, 0x00000000u, 0x00001339u, 0x0000133Au}, {0xFFFFFFFF89ABDEA6ull, 0x00000000573CA149ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_TWOTWOTWOTWO, C_ONEONEONEONE", kTwos4, kOnes4, kGarbage1, {0x9ABCDEF2u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0xFFFFFFFF89ABCDEFull, 0xFFFFFFFF9ABCDEF2ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                }},
            {"MADD1", MMI_MADD1, 0, 3, 4, 5, true, true, 0,
                MMI_TEST_STATEMENT({ uint64_t acc = Ps2HiLoToU64(ctx->hi1, ctx->lo1); int64_t prod = (int64_t)GPR_S32(ctx, 4) * (int64_t)GPR_S32(ctx, 5); int64_t result = acc + prod; ctx->lo1 = Ps2SignExt32ToU64((uint32_t)result); ctx->hi1 = Ps2SignExt32ToU64((uint32_t)(result >> 32)); SET_GPR_S32(ctx, 3, (int32_t)result); }),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xCDEF0122u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFABCDEF01ull, 0xFFFFFFFFCDEF0122ull}},
                    {"C_S32_MAX, C_S32_MAX", kS32Max, kS32Max, kGarbage1, {0xCDEF0124u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFEBCDEF00ull, 0xFFFFFFFFCDEF0124ull}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xCDEF0123u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFEBCDEF01ull, 0xFFFFFFFFCDEF0123ull}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x8A6EC37Cu, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFABCDEC81ull, 0xFFFFFFFF8A6EC37Cull}},
                    {"C_TWOTWOTWOTWO, C_ONEONEONEONE", kTwos4, kOnes4, kGarbage1, {0xCDEF0125u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFABCDEF01ull, 0xFFFFFFFFCDEF0125ull}},
                }},
            {"MADDU1", MMI_MADDU1, 0, 3, 4, 5, true, true, 0,
                MMI_TEST_STATEMENT({ uint64_t acc = Ps2HiLoToU64(ctx->hi1, ctx->lo1); uint64_t prod = (uint64_t)GPR_U32(ctx, 4) * (uint64_t)GPR_U32(ctx, 5); uint64_t result = acc + prod; ctx->lo1 = Ps2SignExt32ToU64((uint32_t)result); ctx->hi1 = Ps2SignExt32ToU64((uint32_t)(result >> 32)); SET_GPR_S32(ctx, 3, (int32_t)result); }),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xCDEF0122u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFABCDEF02ull, 0xFFFFFFFFCDEF0122ull}},
                    {"C_S32_MAX, C_S32_MAX", kS32Max, kS32Max, kGarbage1, {0xCDEF0124u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFEBCDEF00ull, 0xFFFFFFFFCDEF0124ull}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0xCDEF0123u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFEBCDEF01ull, 0xFFFFFFFFCDEF0123ull}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0x8A6EC37Cu, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFABCDFFB8ull, 0xFFFFFFFF8A6EC37Cull}},
                    {"C_TWOTWOTWOTWO, C_ONEONEONEONE", kTwos4, kOnes4, kGarbage1, {0xCDEF0125u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFABCDEF01ull, 0xFFFFFFFFCDEF0125ull}},
                }},
            {"MULT1", MMI_MULT1, 0, 3, 4, 5, true, true, 0,
                MMI_TEST_STATEMENT({ int64_t result = (int64_t)GPR_S32(ctx, 4) * (int64_t)GPR_S32(ctx, 5); ctx->lo1 = (uint64_t)(int64_t)(int32_t)result; ctx->hi1 = (uint64_t)(int64_t)(int32_t)(result >> 32); SET_GPR_S32(ctx, 3, (int32_t)result); }),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull}},
                    {"C_S32_MAX, C_S32_MAX", kS32Max, kS32Max, kGarbage1, {0x00000001u, 0x00000000u, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x000000003FFFFFFFull, 0x0000000000000001ull}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000040000000ull, 0x0000000000000000ull}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xBC7FC259u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFFFFFFD7Full, 0xFFFFFFFFBC7FC259ull}},
                    {"C_TWOTWOTWOTWO, C_ONEONEONEONE", kTwos4, kOnes4, kGarbage1, {0x00000002u, 0x00000000u, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000000000ull, 0x0000000000000002ull}},
                }},
            {"MULTU1", MMI_MULTU1, 0, 3, 4, 5, true, true, 0,
                MMI_TEST_STATEMENT({ uint64_t result = (uint64_t)GPR_U32(ctx, 4) * (uint64_t)GPR_U32(ctx, 5); ctx->lo1 = (uint64_t)(int64_t)(int32_t)result; ctx->hi1 = (uint64_t)(int64_t)(int32_t)(result >> 32); SET_GPR_S32(ctx, 3, (int32_t)result); }),
                {
                    {"C_ONE, C_NEGONE", kOne, kNegOne, kGarbage1, {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000000000ull, 0xFFFFFFFFFFFFFFFFull}},
                    {"C_S32_MAX, C_S32_MAX", kS32Max, kS32Max, kGarbage1, {0x00000001u, 0x00000000u, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x000000003FFFFFFFull, 0x0000000000000001ull}},
                    {"C_S32_MIN, C_S32_MIN", kS32Min, kS32Min, kGarbage1, {0x00000000u, 0x00000000u, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000040000000ull, 0x0000000000000000ull}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, kGarbage1, {0xBC7FC259u, 0xFFFFFFFFu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x00000000000010B6ull, 0xFFFFFFFFBC7FC259ull}},
                    {"C_TWOTWOTWOTWO, C_ONEONEONEONE", kTwos4, kOnes4, kGarbage1, {0x00000002u, 0x00000000u, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000000000ull, 0x0000000000000002ull}},
                }},
            {"DIV1", MMI_DIV1, 0, 0, 4, 5, false, true, 0,
                MMI_TEST_STATEMENT({ int32_t divisor = GPR_S32(ctx, 5); int32_t dividend = GPR_S32(ctx, 4); if (divisor != 0) { if (divisor == -1 && dividend == INT32_MIN) { ctx->lo1 = (uint64_t)(int64_t)INT32_MIN; ctx->hi1 = 0; } else { ctx->lo1 = (uint64_t)(int64_t)(dividend / divisor); ctx->hi1 = (uint64_t)(int64_t)(dividend % divisor); } } else { ctx->lo1 = (dividend < 0) ? 1ull : 0xFFFFFFFFFFFFFFFFull; ctx->hi1 = (uint64_t)(int64_t)dividend; } }),
                {
                    {"1, 0", kOnePair, kZero, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000000001ull, 0xFFFFFFFFFFFFFFFFull}},
                    {"1, -1", kOnePair, kNegOne, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000000000ull, 0xFFFFFFFFFFFFFFFFull}},
                    {"-1, 0", kNegOne, kZero, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFFFFFFFFFull, 0x0000000000000001ull}},
                    {"-2147483648, -1", kS32MinPair, kNegOne, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000000000ull, 0xFFFFFFFF80000000ull}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000001337ull, 0x0000000000000000ull}},
                }},
            {"DIVU1", MMI_DIVU1, 0, 0, 4, 5, false, true, 0,
                MMI_TEST_STATEMENT({ uint32_t divisor = GPR_U32(ctx, 5); if (divisor != 0) { ctx->lo1 = (uint64_t)(int64_t)(int32_t)(GPR_U32(ctx, 4) / divisor); ctx->hi1 = (uint64_t)(int64_t)(int32_t)(GPR_U32(ctx, 4) % divisor); } else { ctx->lo1=0xFFFFFFFFFFFFFFFFull; ctx->hi1=(uint64_t)(int64_t)(int32_t)GPR_U32(ctx,4); } }),
                {
                    {"1, 0", kOnePair, kZero, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000000001ull, 0xFFFFFFFFFFFFFFFFull}},
                    {"1, -1", kOnePair, kNegOne, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000000001ull, 0x0000000000000000ull}},
                    {"-1, 0", kNegOne, kZero, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull}},
                    {"-2147483648, -1", kS32MinPair, kNegOne, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFF80000000ull, 0x0000000000000000ull}},
                    {"C_GARBAGE1, C_GARBAGE2", kGarbage1, kGarbage2, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000000001337ull, 0x0000000000000000ull}},
                }},
            {"MFHI1", MMI_MFHI1, 0, 3, 0, 0, true, true, 0,
                MMI_TEST_STATEMENT(SET_GPR_U64(ctx, 3, ctx->hi1);),
                {
                    {"C_NEGONE", nullptr, nullptr, kNegOne, {0xABCDEF01u, 0x23456789u, 0xFFFFFFFFu, 0xFFFFFFFFu}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_GARBAGE1", nullptr, nullptr, kGarbage1, {0xABCDEF01u, 0x23456789u, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_TWOTWOTWOTWO", nullptr, nullptr, kTwos4, {0xABCDEF01u, 0x23456789u, 0x00000002u, 0x00000002u}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                }},
            {"MFLO1", MMI_MFLO1, 0, 3, 0, 0, true, true, 0,
                MMI_TEST_STATEMENT(SET_GPR_U64(ctx, 3, ctx->lo1);),
                {
                    {"C_NEGONE", nullptr, nullptr, kNegOne, {0xCDEF0123u, 0x456789ABu, 0xFFFFFFFFu, 0xFFFFFFFFu}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_GARBAGE1", nullptr, nullptr, kGarbage1, {0xCDEF0123u, 0x456789ABu, 0x00001339u, 0x0000133Au}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                    {"C_TWOTWOTWOTWO", nullptr, nullptr, kTwos4, {0xCDEF0123u, 0x456789ABu, 0x00000002u, 0x00000002u}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x456789ABCDEF0123ull}},
                }},
            {"MTHI1", MMI_MTHI1, 0, 0, 4, 0, false, true, 0,
                MMI_TEST_STATEMENT(ctx->hi1 = GPR_U64(ctx, 4);),
                {
                    {"C_NEGONE", kNegOne, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0xFFFFFFFFFFFFFFFFull, 0x456789ABCDEF0123ull}},
                    {"C_GARBAGE1", kGarbage1, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000133800001337ull, 0x456789ABCDEF0123ull}},
                    {"C_TWOTWOTWOTWO", kTwos4, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x0000000200000002ull, 0x456789ABCDEF0123ull}},
                }},
            {"MTLO1", MMI_MTLO1, 0, 0, 4, 0, false, true, 0,
                MMI_TEST_STATEMENT(ctx->lo1 = GPR_U64(ctx, 4);),
                {
                    {"C_NEGONE", kNegOne, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0xFFFFFFFFFFFFFFFFull}},
                    {"C_GARBAGE1", kGarbage1, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x0000133800001337ull}},
                    {"C_TWOTWOTWOTWO", kTwos4, nullptr, nullptr, {}, {0x0123456789ABCDEFull, 0x123456789ABCDEF0ull, 0x23456789ABCDEF01ull, 0x0000000200000002ull}},
                }},
            {"PLZCW", MMI_PLZCW, 0, 3, 4, 0, true, false, 0,
                MMI_TEST_STATEMENT({ uint64_t v = GPR_U64(ctx, 4); uint32_t lo = (uint32_t)(v & 0xFFFFFFFFu); uint32_t hi = (uint32_t)(v >> 32); uint64_t out = ((uint64_t)ps2_plzcw32(hi) << 32) | (uint64_t)ps2_plzcw32(lo); SET_GPR_U64(ctx, 3, out); }),
                {
                    {"C_ZERO", kZero, nullptr, kGarbage1, {0x0000001Fu, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                    {"C_ZERO", kZero, nullptr, kGarbage1, {0x0000001Fu, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                    {"C_ONE", kOne, nullptr, kGarbage1, {0x0000001Eu, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                    {"C_ONE", kOne, nullptr, kGarbage1, {0x0000001Eu, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                    {"C_ONE", kOne, nullptr, kGarbage1, {0x0000001Eu, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                    {"C_S16_MIN", kS16Min, nullptr, kGarbage1, {0x00000010u, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                    {"C_GARBAGE1", kGarbage1, nullptr, kGarbage1, {0x00000012u, 0x00000012u, 0x00001339u, 0x0000133Au}},
                    {"C_P_S8_A", kPS8A, nullptr, kGarbage1, {0x00000000u, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                    {"C_P_S16_A", kPS16A, nullptr, kGarbage1, {0x00000000u, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                    {"C_P_S32_A", kPS32A, nullptr, kGarbage1, {0x00000000u, 0x0000001Fu, 0x00001339u, 0x0000133Au}},
                }},
            {"PSLLW sa 0", MMI_PSLLW, 0, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_slli_epi32(GPR_VEC(ctx, 5), 0));),
                {
                    {"C_ZERO, 0", nullptr, kZero, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PSLLW sa 31", MMI_PSLLW, 31, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_slli_epi32(GPR_VEC(ctx, 5), 31));),
                {
                    {"C_ONE, 31", nullptr, kOne, kGarbage1, {0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PSLLW sa 3", MMI_PSLLW, 3, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_slli_epi32(GPR_VEC(ctx, 5), 3));),
                {
                    {"C_S16_MIN, 3", nullptr, kS16Min, kGarbage1, {0xFFFC0000u, 0xFFFFFFF8u, 0xFFFFFFF8u, 0xFFFFFFF8u}},
                    {"C_S32_MAX, 3", nullptr, kS32Max, kGarbage1, {0xFFFFFFF8u, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, 3", nullptr, kS32Min, kGarbage1, {0x00000000u, 0xFFFFFFF8u, 0xFFFFFFF8u, 0xFFFFFFF8u}},
                }},
            {"PSRLW sa 0", MMI_PSRLW, 0, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_srli_epi32(GPR_VEC(ctx, 5), 0));),
                {
                    {"C_ZERO, 0", nullptr, kZero, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PSRLW sa 31", MMI_PSRLW, 31, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_srli_epi32(GPR_VEC(ctx, 5), 31));),
                {
                    {"C_ONE, 31", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PSRLW sa 3", MMI_PSRLW, 3, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_srli_epi32(GPR_VEC(ctx, 5), 3));),
                {
                    {"C_S16_MIN, 3", nullptr, kS16Min, kGarbage1, {0x1FFFF000u, 0x1FFFFFFFu, 0x1FFFFFFFu, 0x1FFFFFFFu}},
                    {"C_S32_MAX, 3", nullptr, kS32Max, kGarbage1, {0x0FFFFFFFu, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, 3", nullptr, kS32Min, kGarbage1, {0x10000000u, 0x1FFFFFFFu, 0x1FFFFFFFu, 0x1FFFFFFFu}},
                }},
            {"PSRAW sa 0", MMI_PSRAW, 0, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_srai_epi32(GPR_VEC(ctx, 5), 0));),
                {
                    {"C_ZERO, 0", nullptr, kZero, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PSRAW sa 31", MMI_PSRAW, 31, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_srai_epi32(GPR_VEC(ctx, 5), 31));),
                {
                    {"C_ONE, 31", nullptr, kOne, kGarbage1, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}},
                }},
            {"PSRAW sa 3", MMI_PSRAW, 3, 3, 0, 5, true, false, 0,
                MMI_TEST_STATEMENT(SET_GPR_VEC(ctx, 3, _mm_srai_epi32(GPR_VEC(ctx, 5), 3));),
                {
                    {"C_S16_MIN, 3", nullptr, kS16Min, kGarbage1, {0xFFFFF000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                    {"C_S32_MAX, 3", nullptr, kS32Max, kGarbage1, {0x0FFFFFFFu, 0x00000000u, 0x00000000u, 0x00000000u}},
                    {"C_S32_MIN, 3", nullptr, kS32Min, kGarbage1, {0xF0000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
                }},

            };
#undef MMI_TEST_STATEMENT

            const auto withoutSpaces = [](const std::string &text) {
                std::string result;
                for (char c : text)
                {
                    if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
                        result += c;
                }
                return result;
            };
            const auto load = [](const uint32_t *words) {
                return words ? _mm_loadu_si128(reinterpret_cast<const __m128i *>(words)) : _mm_setzero_si128();
            };

            CodeGenerator gen({}, {});
            for (const MmiCase &item : cases)
            {
                Instruction inst{};
                inst.isMMI = true;
                inst.opcode = OPCODE_MMI;
                inst.function = item.function;
                inst.sa = static_cast<uint8_t>(item.sa);
                inst.rd = item.rd;
                inst.rs = item.rs;
                inst.rt = item.rt;

                const std::string emitted = withoutSpaces(gen.translateInstruction(inst));
                t.IsTrue(emitted.find(withoutSpaces(item.statement.text)) != std::string::npos,
                         std::string(item.name) + " should emit the statement this test runs");

                for (const MmiRow &row : item.rows)
                {
                    R5900Context ctx{};
                    ctx.r[3] = load(row.rd);
                    ctx.r[4] = load(row.rs);
                    ctx.r[5] = load(row.rt);
                    ctx.hi = kHiLo[0];
                    ctx.lo = kHiLo[1];
                    ctx.hi1 = kHiLo[2];
                    ctx.lo1 = kHiLo[3];
                    ctx.sa = item.saRegister;

                    item.statement.run(&ctx);

                    const std::string label = std::string(item.name) + " " + row.inputs;
                    if (item.checksRd)
                    {
                        alignas(16) uint32_t words[4];
                        _mm_store_si128(reinterpret_cast<__m128i *>(words), ctx.r[3]);
                        for (int i = 0; i < 4; ++i)
                            t.Equals(words[i], row.expectedRd[i], label + ": rd word " + std::to_string(i));
                    }
                    if (item.checksHiLo)
                    {
                        t.Equals(ctx.hi, row.expectedHiLo[0], label + ": HI0");
                        t.Equals(ctx.lo, row.expectedHiLo[1], label + ": LO0");
                        t.Equals(ctx.hi1, row.expectedHiLo[2], label + ": HI1");
                        t.Equals(ctx.lo1, row.expectedHiLo[3], label + ": LO1");
                    }
                }
            }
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
