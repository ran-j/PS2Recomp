#include "MiniTest.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "Stubs/DMA.h"
#include "Stubs/GS.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>

namespace
{
    uint32_t makeVifCmd(uint8_t opcode, uint8_t num, uint16_t imm)
    {
        return (static_cast<uint32_t>(opcode) << 24) |
               (static_cast<uint32_t>(num) << 16) |
               static_cast<uint32_t>(imm);
    }

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    void appendU32(std::vector<uint8_t> &dst, uint32_t value)
    {
        const size_t pos = dst.size();
        dst.resize(pos + sizeof(uint32_t));
        std::memcpy(dst.data() + pos, &value, sizeof(uint32_t));
    }

    void appendU64(std::vector<uint8_t> &dst, uint64_t value)
    {
        const size_t pos = dst.size();
        dst.resize(pos + sizeof(uint64_t));
        std::memcpy(dst.data() + pos, &value, sizeof(uint64_t));
    }

    uint64_t makeDmaTag(uint16_t qwc, uint8_t id, uint32_t addr, bool irq = false)
    {
        return static_cast<uint64_t>(qwc) |
               (static_cast<uint64_t>(id & 0x7u) << 28) |
               (irq ? (1ull << 31) : 0ull) |
               (static_cast<uint64_t>(addr & 0x7FFFFFFFu) << 32);
    }

    void writeDmaTag(uint8_t *rdram, uint32_t tagAddr, uint64_t tagLo)
    {
        std::memset(rdram + tagAddr, 0, 16);
        std::memcpy(rdram + tagAddr, &tagLo, sizeof(tagLo));
    }

    void writeU64(uint8_t *rdram, uint32_t addr, uint64_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    uint32_t readU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t value = 0u;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    void writeU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    // Game-side DMA-tag close: pad to a qword, then one whole-word addu of ((cur - tag) >> 4) - 1.
    void closeOpenDmaTagLikeGame(uint8_t *rdram, uint32_t stateAddr)
    {
        uint32_t currentAddr = readU32(rdram, stateAddr);
        while ((currentAddr & 0xCu) != 0u)
        {
            writeU32(rdram, currentAddr, 0u);
            currentAddr += 4u;
        }

        const uint32_t tagAddr = readU32(rdram, stateAddr + 8u);
        if (tagAddr != 0u)
        {
            const int32_t qwcAdd = (static_cast<int32_t>(currentAddr - tagAddr) >> 4) - 1;
            const uint32_t word0 = static_cast<uint32_t>(static_cast<int32_t>(readU32(rdram, tagAddr)) + qwcAdd);
            writeU32(rdram, tagAddr, word0);
        }

        writeU32(rdram, stateAddr + 8u, 0u);
        writeU32(rdram, stateAddr, currentAddr);
    }

    // Open CNT at base, GIF tag at base+0x10, cur at base+0x20. gifPtrOffset is pk+20 (VIF) or pk+12 (GIF).
    void plantOpenCntPacket(uint8_t *rdram,
                            uint32_t stateAddr,
                            uint32_t baseAddr,
                            uint32_t gifPtrOffset,
                            uint32_t word0 = 0x10000000u)
    {
        std::memset(rdram + stateAddr, 0, 32u);
        std::memset(rdram + baseAddr, 0, 0x80u);
        const uint32_t currentAddr = baseAddr + 0x20u;
        const uint32_t gifPtr = baseAddr + 0x10u;
        writeU32(rdram, stateAddr + 0u, currentAddr);
        writeU32(rdram, stateAddr + 4u, baseAddr);
        writeU32(rdram, stateAddr + 8u, baseAddr);
        writeU32(rdram, stateAddr + gifPtrOffset, gifPtr);
        writeU32(rdram, baseAddr, word0);
        writeU64(rdram, baseAddr + 0x10u, 0x1000000000008000ull);
        writeU64(rdram, baseAddr + 0x18u, 0xEull);
    }

    uint64_t makeGifTag(uint16_t nloop, uint8_t flg, uint8_t nreg, bool eop);

    uint64_t makeBitbltbuf(uint32_t dbp, uint32_t dbw, uint32_t dpsm)
    {
        return (static_cast<uint64_t>(dbp & 0x3FFFu) << 32) |
               (static_cast<uint64_t>(dbw & 0x3Fu) << 48) |
               (static_cast<uint64_t>(dpsm & 0x3Fu) << 56);
    }

    uint32_t writeGifAd(uint8_t *rdram, uint32_t addr, uint64_t value, uint64_t reg)
    {
        writeU64(rdram, addr + 0u, value);
        writeU64(rdram, addr + 8u, reg);
        return addr + 16u;
    }

    uint32_t writeTextureUploadSetup(uint8_t *rdram, uint32_t addr, uint32_t dbp, uint32_t dpsm)
    {
        writeDmaTag(rdram, addr, makeDmaTag(5u, 1u, 0u, false)); // CNT: setup tag + four A+D writes.
        addr += 16u;
        writeU64(rdram, addr + 0u, makeGifTag(4u, GIF_FMT_PACKED, 1u, false));
        writeU64(rdram, addr + 8u, 0x0Eull); // GIF PACKED A+D descriptor.
        addr += 16u;
        addr = writeGifAd(rdram, addr, makeBitbltbuf(dbp, 1u, dpsm), GS_REG_BITBLTBUF);
        addr = writeGifAd(rdram, addr, 0ull, GS_REG_TRXPOS);
        addr = writeGifAd(rdram, addr, (16ull << 0) | (16ull << 32), GS_REG_TRXREG);
        addr = writeGifAd(rdram, addr, 0ull, GS_REG_TRXDIR);
        return addr;
    }

    uint32_t writeTextureImageRef(uint8_t *rdram, uint32_t addr, uint32_t qwc, uint32_t dataAddr)
    {
        writeDmaTag(rdram, addr, makeDmaTag(1u, 1u, 0u, false)); // CNT: GIF IMAGE tag.
        addr += 16u;
        writeU64(rdram, addr + 0u, makeGifTag(static_cast<uint16_t>(qwc), GIF_FMT_IMAGE, 0u, false));
        writeU64(rdram, addr + 8u, 0ull);
        addr += 16u;
        writeDmaTag(rdram, addr, makeDmaTag(static_cast<uint16_t>(qwc), 3u, dataAddr, false)); // REF: image payload.
        return addr + 16u;
    }

    uint64_t makeGifTag(uint16_t nloop, uint8_t flg, uint8_t nreg, bool eop = true)
    {
        uint64_t tag = static_cast<uint64_t>(nloop & 0x7FFFu);
        if (eop)
            tag |= (1ull << 15);
        tag |= (static_cast<uint64_t>(flg & 0x3u) << 58);
        tag |= (static_cast<uint64_t>(nreg & 0xFu) << 60);
        return tag;
    }

    uint64_t makeGifTagPrim(uint16_t nloop, uint16_t prim, uint8_t flg, uint8_t nreg, bool eop = true, bool pre = true)
    {
        uint64_t tag = makeGifTag(nloop, flg, nreg, eop);
        if (pre)
            tag |= (1ull << 46);
        tag |= (static_cast<uint64_t>(prim & 0x7FFu) << 47);
        return tag;
    }

    uint64_t makeGsFrame(uint32_t fbp, uint32_t fbw, uint32_t psm, uint32_t mask = 0u)
    {
        return static_cast<uint64_t>(fbp & 0x1FFu) |
               (static_cast<uint64_t>(fbw & 0x3Fu) << 16u) |
               (static_cast<uint64_t>(psm & 0x3Fu) << 24u) |
               (static_cast<uint64_t>(mask) << 32u);
    }

    uint64_t makeGsScissor(uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
    {
        return static_cast<uint64_t>(x0 & 0x7FFu) |
               (static_cast<uint64_t>(x1 & 0x7FFu) << 16u) |
               (static_cast<uint64_t>(y0 & 0x7FFu) << 32u) |
               (static_cast<uint64_t>(y1 & 0x7FFu) << 48u);
    }

    void appendPackedRgbaq(std::vector<uint8_t> &packet, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        appendU64(packet, static_cast<uint64_t>(r) | (static_cast<uint64_t>(g) << 32u));
        appendU64(packet, static_cast<uint64_t>(b) | (static_cast<uint64_t>(a) << 32u));
    }

    void appendPackedXyzf2(std::vector<uint8_t> &packet, uint32_t x, uint32_t y, uint32_t z)
    {
        appendU64(packet, static_cast<uint64_t>(x & 0xFFFFu) | (static_cast<uint64_t>(y & 0xFFFFu) << 32u));
        appendU64(packet, static_cast<uint64_t>(z & 0xFFFFFFu) << 4u);
    }

    void appendPackedUv(std::vector<uint8_t> &packet, uint32_t u, uint32_t v)
    {
        appendU64(packet, static_cast<uint64_t>(u & 0x3FFFu) | (static_cast<uint64_t>(v & 0x3FFFu) << 32u));
        appendU64(packet, 0u);
    }

}

namespace
{
    // Packs {value, bitCount} fields MSB-first and pads to whole quadwords, as the IPU consumes them.
    std::vector<uint8_t> packIpuBits(const std::vector<std::pair<uint32_t, uint32_t>> &fields)
    {
        std::vector<uint8_t> out;
        uint32_t accumulator = 0u;
        uint32_t bits = 0u;
        for (const auto &[value, count] : fields)
        {
            for (uint32_t i = count; i-- > 0u;)
            {
                accumulator = (accumulator << 1u) | ((value >> i) & 1u);
                if (++bits == 8u)
                {
                    out.push_back(static_cast<uint8_t>(accumulator));
                    accumulator = 0u;
                    bits = 0u;
                }
            }
        }
        if (bits != 0u)
            out.push_back(static_cast<uint8_t>(accumulator << (8u - bits)));
        out.resize((out.size() + 31u) / 16u * 16u, 0u);
        return out;
    }
}

void register_ps2_memory_tests()
{
    MiniTest::Case("PS2Memory", [](TestCase &tc)
    {
        tc.Run("EE LQ/SQ (read128/write128) ignore the low 4 bits of the address", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            // Sony's libc memcpy (sub_003553F0 in MOH:Vanguard) loads unaligned
            // sources with LQ from src+0x00/0x10/0x20/0x30 and repairs the
            // lanes with QFSRV — that only works because EE LQ/SQ truncate the
            // effective address to 16-byte alignment instead of faulting.
            alignas(16) uint8_t pattern[32];
            for (uint32_t i = 0; i < sizeof(pattern); ++i)
            {
                pattern[i] = static_cast<uint8_t>(i);
            }
            mem.write128(0x00002000u, _mm_loadu_si128(reinterpret_cast<const __m128i *>(pattern)));
            mem.write128(0x00002010u, _mm_loadu_si128(reinterpret_cast<const __m128i *>(pattern + 16)));

            __m128i got = mem.read128(0x00002008u);
            alignas(16) uint8_t gotBytes[16];
            _mm_storeu_si128(reinterpret_cast<__m128i *>(gotBytes), got);
            t.IsTrue(std::memcmp(gotBytes, pattern, 16) == 0,
                     "read128 at +8 should return the 16 bytes at the aligned base (EE LQ ignores addr[3:0])");

            mem.write128(0x00002008u, _mm_setzero_si128());
            alignas(16) uint8_t after[32];
            std::memcpy(after, mem.getRDRAM() + 0x2000u, sizeof(after));
            alignas(16) uint8_t zeros[16] = {};
            t.IsTrue(std::memcmp(after, zeros, 16) == 0, "write128 at +8 should land on the aligned base");
            t.IsTrue(std::memcmp(after + 16, pattern + 16, 16) == 0, "write128 at +8 must not touch the next quadword");
        });

        tc.Run("Ps2FastRead128/Ps2FastWrite128 (gen fast path) truncate to 16-byte alignment", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            uint8_t *rdram = mem.getRDRAM();
            t.IsTrue(rdram != nullptr, "RDRAM should be allocated");

            alignas(16) uint8_t pattern[32];
            for (uint32_t i = 0; i < sizeof(pattern); ++i)
            {
                pattern[i] = static_cast<uint8_t>(0x40u + i);
            }
            std::memcpy(rdram + 0x3000u, pattern, sizeof(pattern));

            // Vanguard regression: LQ $t0, 0($a1) with $a1 = ...8 must read the
            // aligned quadword below, otherwise the QFSRV repair copies the
            // stream-manager BRGR blob 8 bytes late and its reload underflows.
            __m128i got = Ps2FastRead128(rdram, 0x3008u);
            alignas(16) uint8_t gotBytes[16];
            _mm_storeu_si128(reinterpret_cast<__m128i *>(gotBytes), got);
            t.IsTrue(std::memcmp(gotBytes, pattern, 16) == 0,
                     "fast read128 at +8 should return the aligned base quadword");

            Ps2FastWrite128(rdram, 0x3008u, _mm_setzero_si128());
            alignas(16) uint8_t after[32];
            std::memcpy(after, rdram + 0x3000u, sizeof(after));
            alignas(16) uint8_t zeros[16] = {};
            t.IsTrue(std::memcmp(after, zeros, 16) == 0, "fast write128 at +8 should land on the aligned base");
            t.IsTrue(std::memcmp(after + 16, pattern + 16, 16) == 0, "fast write128 at +8 must not touch the next quadword");
        });

        tc.Run("all four VU memories take the special-address path", [](TestCase &t)
        {
            t.IsTrue(PS2Runtime::isSpecialAddress(0x11000000u), "VU0 code memory must not be treated as RAM");
            t.IsTrue(PS2Runtime::isSpecialAddress(0x11000FF0u), "end of VU0 code memory must not be treated as RAM");
            t.IsTrue(PS2Runtime::isSpecialAddress(0x11004000u), "VU0 data memory must not be treated as RAM");
            t.IsTrue(PS2Runtime::isSpecialAddress(0x11008000u), "VU1 code memory must not be treated as RAM");
            t.IsTrue(PS2Runtime::isSpecialAddress(0x1100C000u), "VU1 data memory must not be treated as RAM");
            t.IsTrue(PS2Runtime::isSpecialAddress(0x1100FFF0u), "end of VU1 data memory must not be treated as RAM");
            t.IsFalse(PS2Runtime::isSpecialAddress(0x01000000u), "main RAM at 16 MB is ordinary RAM");
        });

        tc.Run("uncached aliases map to same RDRAM bytes", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            mem.write32(0x00001000u, 0xDEADBEEFu);
            t.Equals(mem.read32(0x00001000u), 0xDEADBEEFu, "base readback should match");
            t.Equals(mem.read32(0x20001000u), 0xDEADBEEFu, "0x2000_0000 alias should map to RDRAM");

            // 0x3010_0000 maps to physical 0x0010_0000 (AboutPS2 memory map).
            mem.write32(0x00101000u, 0xDEADBEEFu);
            t.Equals(mem.read32(0x30101000u), 0xDEADBEEFu, "0x3010_0000 accelerated alias should map to RDRAM");

            mem.write32(0x20002000u, 0x13579BDFu);
            t.Equals(mem.read32(0x00002000u), 0x13579BDFu, "writes through 0x2000 alias should land in base RDRAM");

            mem.write32(0x30103000u, 0x2468ACE0u);
            t.Equals(mem.read32(0x00103000u), 0x2468ACE0u, "writes through 0x3010 alias should land in base RDRAM");
        });

        tc.Run("translateAddress handles kseg and uncached aliases", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            t.Equals(mem.translateAddress(0x80001234u), 0x00001234u, "KSEG0 should map directly to physical");
            t.Equals(mem.translateAddress(0xA0005678u), 0x00005678u, "KSEG1 should map directly to physical");
            t.Equals(mem.translateAddress(0x20001234u), 0x00001234u, "0x2000 uncached alias should map to RAM");
            t.Equals(mem.translateAddress(0x30105678u), 0x00105678u, "0x3010 accelerated alias should map to RAM");
            t.Equals(mem.translateAddress(PS2_SCRATCHPAD_BASE + 0x123u), 0x123u, "scratchpad base should translate to local offset");
            t.Equals(mem.translateAddress(PS2_SCRATCHPAD_ALIAS_BASE + 0x123u), 0x123u, "0xF000 scratchpad alias should translate to local offset");
        });

        tc.Run("EE timer0 count advances from scheduler cycles and can be reset", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kTimer0Count = 0x10000000u;
            constexpr uint32_t kTimer0Mode = 0x10000010u;
            constexpr uint32_t kTimer0Compare = 0x10000020u;

            t.IsTrue(mem.writeIORegister(kTimer0Count, 0u), "timer count reset write should succeed");
            t.IsTrue(mem.writeIORegister(kTimer0Compare, 0xFFFFu), "timer compare write should succeed");
            t.IsTrue(mem.writeIORegister(kTimer0Mode, 0x82u), "timer mode write should be retained");
            t.Equals(mem.readIORegister(kTimer0Mode), 0x82u, "timer mode should be readable");

            mem.advanceEeTimers(8u * 512u);
            const uint32_t firstCount = mem.readIORegister(kTimer0Count);
            t.Equals(firstCount, 8u, "BUSCLK/256 should increment once per 512 EE cycles");

            t.IsTrue(mem.writeIORegister(kTimer0Count, 0u), "timer count second reset should succeed");
            mem.advanceEeTimers(512u);
            const uint32_t resetCount = mem.readIORegister(kTimer0Count);
            t.Equals(resetCount, 1u, "timer reset should restart the deterministic count window");
        });

        tc.Run("EE timers 0 through 3 expose independent COUNT MODE and COMP registers", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kTimerBases[] = {
                0x10000000u,
                0x10000800u,
                0x10001000u,
                0x10001800u,
            };
            constexpr uint32_t kBusClockDiv256Cue = 0x82u;
            for (uint32_t index = 0u; index < 4u; ++index)
            {
                const uint32_t base = kTimerBases[index];
                t.IsTrue(mem.writeIORegister(base, 0x100u + index), "timer COUNT write should succeed");
                t.IsTrue(mem.writeIORegister(base + 0x10u, kBusClockDiv256Cue), "timer MODE write should succeed");
                t.IsTrue(mem.writeIORegister(base + 0x20u, 0x200u + index), "timer COMP write should succeed");
            }

            mem.advanceEeTimers(512u);
            for (uint32_t index = 0u; index < 4u; ++index)
            {
                const uint32_t base = kTimerBases[index];
                t.Equals(mem.readIORegister(base), 0x101u + index, "each timer should advance its own COUNT");
                t.Equals(mem.readIORegister(base + 0x10u), kBusClockDiv256Cue, "each timer should retain MODE");
                t.Equals(mem.readIORegister(base + 0x20u), 0x200u + index, "each timer should retain COMP");
            }

            t.IsTrue(mem.writeIORegister(kTimerBases[0] + 0x30u, 0x12345u), "Timer0 HOLD write should succeed");
            t.IsTrue(mem.writeIORegister(kTimerBases[1] + 0x30u, 0x23456u), "Timer1 HOLD write should succeed");
            t.Equals(mem.readIORegister(kTimerBases[0] + 0x30u), 0x2345u, "Timer0 HOLD should be 16-bit");
            t.Equals(mem.readIORegister(kTimerBases[1] + 0x30u), 0x3456u, "Timer1 HOLD should be 16-bit");
        });

        tc.Run("EE Timer2 compare and overflow flags raise INTC_TIM2 and clear on write-one", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kTimer2Count = 0x10001000u;
            constexpr uint32_t kTimer2Mode = 0x10001010u;
            constexpr uint32_t kTimer2Compare = 0x10001020u;
            constexpr uint32_t kCue = 1u << 7u;
            constexpr uint32_t kCmpe = 1u << 8u;
            constexpr uint32_t kOvfe = 1u << 9u;
            constexpr uint32_t kEquf = 1u << 10u;
            constexpr uint32_t kOvff = 1u << 11u;
            constexpr uint32_t kBusClockDiv256 = 2u;

            mem.writeIORegister(kTimer2Count, 0u);
            mem.writeIORegister(kTimer2Compare, 8u);
            mem.writeIORegister(kTimer2Mode, kBusClockDiv256 | kCue | kCmpe | kEquf | kOvff);

            t.Equals(mem.advanceEeTimers(7u * 512u), 0u, "compare should not fire before COUNT reaches COMP");
            t.Equals(mem.readIORegister(kTimer2Count), 7u, "Timer2 should expose its live 16-bit count");
            t.Equals(mem.advanceEeTimers(512u), 1u << 2u, "Timer2 compare should raise the TIM2 interrupt bit");
            t.IsTrue((mem.readIORegister(kTimer2Mode) & kEquf) != 0u, "Timer2 compare should latch EQUF");

            mem.writeIORegister(kTimer2Mode, mem.readIORegister(kTimer2Mode) | kEquf);
            t.IsTrue((mem.readIORegister(kTimer2Mode) & kEquf) == 0u, "writing one should clear EQUF");

            mem.writeIORegister(kTimer2Count, 0xFFFFu);
            mem.writeIORegister(kTimer2Mode, kBusClockDiv256 | kCue | kOvfe | kOvff);
            t.Equals(mem.advanceEeTimers(512u), 1u << 2u, "Timer2 overflow should raise the TIM2 interrupt bit");
            t.Equals(mem.readIORegister(kTimer2Count), 0u, "Timer2 count should wrap at 16 bits");
            t.IsTrue((mem.readIORegister(kTimer2Mode) & kOvff) != 0u, "Timer2 overflow should latch OVFF");

            mem.writeIORegister(kTimer2Mode, mem.readIORegister(kTimer2Mode) | kOvff);
            t.IsTrue((mem.readIORegister(kTimer2Mode) & kOvff) == 0u, "writing one should clear OVFF");
        });

        tc.Run("EE timer zero-return clears COUNT on compare", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kTimer0Count = 0x10000000u;
            constexpr uint32_t kTimer0Mode = 0x10000010u;
            constexpr uint32_t kTimer0Compare = 0x10000020u;
            constexpr uint32_t kZret = 1u << 6u;
            constexpr uint32_t kCue = 1u << 7u;
            constexpr uint32_t kCmpe = 1u << 8u;
            constexpr uint32_t kEquf = 1u << 10u;

            mem.writeIORegister(kTimer0Count, 0u);
            mem.writeIORegister(kTimer0Compare, 3u);
            mem.writeIORegister(kTimer0Mode, kZret | kCue | kCmpe | kEquf);

            t.Equals(mem.advanceEeTimers(6u), 1u, "Timer0 compare should raise TIM0 after three BUSCLK ticks");
            t.Equals(mem.readIORegister(kTimer0Count), 0u, "ZRET should clear COUNT when it equals COMP");
        });

        tc.Run("scratchpad alias accesses the same bytes as base", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kOffset = 0x140u;
            constexpr uint32_t kScratchAddr = PS2_SCRATCHPAD_BASE + kOffset;
            constexpr uint32_t kScratchAliasAddr = PS2_SCRATCHPAD_ALIAS_BASE + kOffset;

            mem.write32(kScratchAliasAddr, 0xCAFEBABEu);
            t.Equals(mem.read32(kScratchAddr), 0xCAFEBABEu, "writes through 0xF000 scratchpad alias should land in scratchpad");
            t.Equals(mem.read32(kScratchAliasAddr), 0xCAFEBABEu, "reads through 0xF000 scratchpad alias should see scratchpad bytes");
        });

        tc.Run("VU0 code and data windows map through EE addresses", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kCodeAddr = PS2_VU0_CODE_BASE + 0x20u;
            mem.write32(kCodeAddr, 0x11223344u);
            t.Equals(mem.read32(kCodeAddr), 0x11223344u, "VU0 code readback should match written word");

            uint32_t codeWord = 0u;
            std::memcpy(&codeWord, mem.getVU0Code() + 0x20u, sizeof(codeWord));
            t.Equals(codeWord, 0x11223344u, "VU0 code write should land in micro memory buffer");

            constexpr uint32_t kDataAddr = PS2_VU0_DATA_BASE + 0x30u;
            const __m128i value = _mm_set_epi32(0x44556677u, 0x01234567u, 0x89ABCDEFu, 0xCAFEBABEu);
            mem.write128(kDataAddr, value);

            alignas(16) uint32_t words[4]{};
            const __m128i readback = mem.read128(kDataAddr);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(words), readback);

            t.Equals(words[0], 0xCAFEBABEu, "VU0 data lane 0 should match");
            t.Equals(words[1], 0x89ABCDEFu, "VU0 data lane 1 should match");
            t.Equals(words[2], 0x01234567u, "VU0 data lane 2 should match");
            t.Equals(words[3], 0x44556677u, "VU0 data lane 3 should match");
        });

        tc.Run("fast memory helpers wrap safely at RAM boundary", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            const uint32_t tail = PS2_RAM_SIZE - 4u;

            // Build a wrapped 64-bit pattern: [tail..tail+3] + [0..3]
            rdram[tail + 0u] = 0xA1u;
            rdram[tail + 1u] = 0xB2u;
            rdram[tail + 2u] = 0xC3u;
            rdram[tail + 3u] = 0xD4u;
            rdram[0u] = 0x11u;
            rdram[1u] = 0x22u;
            rdram[2u] = 0x33u;
            rdram[3u] = 0x44u;

            const uint64_t wrappedRead = Ps2FastRead64(rdram.data(), tail);
            t.Equals(wrappedRead, 0x44332211D4C3B2A1ull,
                     "Ps2FastRead64 should wrap across the 32MB boundary");

            Ps2FastWrite64(rdram.data(), tail, 0x8877665544332211ull);
            t.Equals(static_cast<uint32_t>(rdram[tail + 0u]), 0x11u, "write byte 0 should land at tail+0");
            t.Equals(static_cast<uint32_t>(rdram[tail + 1u]), 0x22u, "write byte 1 should land at tail+1");
            t.Equals(static_cast<uint32_t>(rdram[tail + 2u]), 0x33u, "write byte 2 should land at tail+2");
            t.Equals(static_cast<uint32_t>(rdram[tail + 3u]), 0x44u, "write byte 3 should land at tail+3");
            t.Equals(static_cast<uint32_t>(rdram[0u]), 0x55u, "write byte 4 should wrap to address 0");
            t.Equals(static_cast<uint32_t>(rdram[1u]), 0x66u, "write byte 5 should wrap to address 1");
            t.Equals(static_cast<uint32_t>(rdram[2u]), 0x77u, "write byte 6 should wrap to address 2");
            t.Equals(static_cast<uint32_t>(rdram[3u]), 0x88u, "write byte 7 should wrap to address 3");
        });

        tc.Run("VIF MPG num zero uploads 256 instructions", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<uint8_t> packet;
            packet.reserve(4u + 2048u);
            appendU32(packet, makeVifCmd(0x4Au, 0u, 0u)); // MPG, num=0 -> 256 instructions (2048 bytes)

            for (uint32_t i = 0; i < 2048u; ++i)
            {
                packet.push_back(static_cast<uint8_t>(i & 0xFFu));
            }

            std::memset(mem.getVU1Code(), 0, PS2_VU1_CODE_SIZE);
            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vu1Code = mem.getVU1Code();
            bool matches = true;
            for (uint32_t i = 0; i < 2048u; ++i)
            {
                if (vu1Code[i] != static_cast<uint8_t>(i & 0xFFu))
                {
                    matches = false;
                    break;
                }
            }
            t.IsTrue(matches, "MPG num=0 should copy 2048 bytes into VU1 code memory");
        });

        tc.Run("VIF0 MPG masks and wraps micro memory addresses", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::memset(mem.getVU0Code(), 0xCD, PS2_VU0_CODE_SIZE);
            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x4Au, 2u, 0x01FFu));
            for (uint32_t i = 0; i < 16u; ++i)
                packet.push_back(static_cast<uint8_t>(0x10u + i));

            mem.processVIF0Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *code = mem.getVU0Code();
            bool tailMatches = true;
            bool wrappedStartMatches = true;
            for (uint32_t i = 0; i < 8u; ++i)
            {
                tailMatches &= code[PS2_VU0_CODE_SIZE - 8u + i] == static_cast<uint8_t>(0x10u + i);
                wrappedStartMatches &= code[i] == static_cast<uint8_t>(0x18u + i);
            }
            t.IsTrue(tailMatches, "MPG should write through the end of VU0 micro memory");
            t.IsTrue(wrappedStartMatches, "MPG payload should wrap to the start of VU0 micro memory");

            packet.clear();
            appendU32(packet, makeVifCmd(0x4Au, 1u, 0x0200u));
            for (uint32_t i = 0; i < 8u; ++i)
                packet.push_back(static_cast<uint8_t>(0x80u + i));
            mem.processVIF0Data(packet.data(), static_cast<uint32_t>(packet.size()));

            bool maskedStartMatches = true;
            for (uint32_t i = 0; i < 8u; ++i)
                maskedStartMatches &= code[i] == static_cast<uint8_t>(0x80u + i);
            t.IsTrue(maskedStartMatches, "MPG immediate 0x200 should wrap to VU0 micro address zero");

            std::memset(mem.getVU0Code(), 0xCD, PS2_VU0_CODE_SIZE);
            packet.clear();
            appendU32(packet, makeVifCmd(0x4Au, 2u, 0x01FFu));
            packet.resize(packet.size() + 8u, 0x55u);
            mem.processVIF0Data(packet.data(), static_cast<uint32_t>(packet.size()));
            t.Equals(static_cast<uint32_t>(code[PS2_VU0_CODE_SIZE - 1u]), 0xCDu,
                     "truncated MPG payload should not partially modify VU0 micro memory");
        });

        tc.Run("VIF1 MPG masks and wraps micro memory addresses", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::memset(mem.getVU1Code(), 0xCD, PS2_VU1_CODE_SIZE);
            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x4Au, 2u, 0x07FFu));
            for (uint32_t i = 0; i < 16u; ++i)
                packet.push_back(static_cast<uint8_t>(0x10u + i));

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *code = mem.getVU1Code();
            bool tailMatches = true;
            bool wrappedStartMatches = true;
            for (uint32_t i = 0; i < 8u; ++i)
            {
                tailMatches &= code[PS2_VU1_CODE_SIZE - 8u + i] == static_cast<uint8_t>(0x10u + i);
                wrappedStartMatches &= code[i] == static_cast<uint8_t>(0x18u + i);
            }
            t.IsTrue(tailMatches, "MPG should write through the end of VU1 micro memory");
            t.IsTrue(wrappedStartMatches, "MPG payload should wrap to the start of VU1 micro memory");

            packet.clear();
            appendU32(packet, makeVifCmd(0x4Au, 1u, 0x0800u));
            for (uint32_t i = 0; i < 8u; ++i)
                packet.push_back(static_cast<uint8_t>(0x80u + i));
            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            bool maskedStartMatches = true;
            for (uint32_t i = 0; i < 8u; ++i)
                maskedStartMatches &= code[i] == static_cast<uint8_t>(0x80u + i);
            t.IsTrue(maskedStartMatches, "MPG immediate 0x800 should wrap to VU1 micro address zero");

            std::memset(mem.getVU1Code(), 0xCD, PS2_VU1_CODE_SIZE);
            packet.clear();
            appendU32(packet, makeVifCmd(0x4Au, 2u, 0x07FFu));
            packet.resize(packet.size() + 8u, 0x55u);
            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));
            t.Equals(static_cast<uint32_t>(code[PS2_VU1_CODE_SIZE - 1u]), 0xCDu,
                     "truncated MPG payload should not partially modify VU1 micro memory");
        });

        tc.Run("VIF UNPACK num zero uploads 256 vectors", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            // UNPACK V4_32: opcode 0x6C (vn=3, vl=0), num=0 => 256 vectors, 16 bytes each.
            std::vector<uint8_t> packet;
            packet.reserve(4u + 4096u);
            appendU32(packet, makeVifCmd(0x6Cu, 0u, 0u));
            for (uint32_t i = 0; i < 4096u; ++i)
            {
                packet.push_back(static_cast<uint8_t>((i * 3u) & 0xFFu));
            }

            std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);
            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vu1Data = mem.getVU1Data();
            bool matches = true;
            for (uint32_t i = 0; i < 4096u; ++i)
            {
                if (vu1Data[i] != static_cast<uint8_t>((i * 3u) & 0xFFu))
                {
                    matches = false;
                    break;
                }
            }
            t.IsTrue(matches, "UNPACK num=0 should copy 256 V4_32 vectors (4096 bytes)");
        });

        tc.Run("VIF control commands update MARK MASK ROW and COL registers", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x07u, 0u, 0x1234u)); // MARK

            appendU32(packet, makeVifCmd(0x20u, 0u, 0u));      // STMASK
            appendU32(packet, 0x89ABCDEFu);

            appendU32(packet, makeVifCmd(0x30u, 0u, 0u));      // STROW
            appendU32(packet, 0x11111111u);
            appendU32(packet, 0x22222222u);
            appendU32(packet, 0x33333333u);
            appendU32(packet, 0x44444444u);

            appendU32(packet, makeVifCmd(0x31u, 0u, 0u));      // STCOL
            appendU32(packet, 0xAAAA0001u);
            appendU32(packet, 0xAAAA0002u);
            appendU32(packet, 0xAAAA0003u);
            appendU32(packet, 0xAAAA0004u);

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(mem.vif1_regs.mark, 0x1234u, "MARK should set VIF1 MARK register");
            t.Equals(mem.vif1_regs.mask, 0x89ABCDEFu, "STMASK should set VIF1 MASK register");

            t.Equals(mem.vif1_regs.row[0], 0x11111111u, "STROW should set row[0]");
            t.Equals(mem.vif1_regs.row[1], 0x22222222u, "STROW should set row[1]");
            t.Equals(mem.vif1_regs.row[2], 0x33333333u, "STROW should set row[2]");
            t.Equals(mem.vif1_regs.row[3], 0x44444444u, "STROW should set row[3]");

            t.Equals(mem.vif1_regs.col[0], 0xAAAA0001u, "STCOL should set col[0]");
            t.Equals(mem.vif1_regs.col[1], 0xAAAA0002u, "STCOL should set col[1]");
            t.Equals(mem.vif1_regs.col[2], 0xAAAA0003u, "STCOL should set col[2]");
            t.Equals(mem.vif1_regs.col[3], 0xAAAA0004u, "STCOL should set col[3]");
        });

        tc.Run("VIF UNPACK V4-16 sign and zero extension follow immediate bit14", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);

            // UNPACK V4-16 (opcode 0x6D), num=1, addr=0.
            // Payload components: x=0xFF80, y=0x0001, z=0x7FFF, w=0x8001.
            const uint16_t comps[4] = {0xFF80u, 0x0001u, 0x7FFFu, 0x8001u};

            std::vector<uint8_t> signPacket;
            appendU32(signPacket, makeVifCmd(0x6Du, 1u, 0x0000u)); // sign-extend
            for (uint16_t c : comps)
            {
                const size_t pos = signPacket.size();
                signPacket.resize(pos + sizeof(uint16_t));
                std::memcpy(signPacket.data() + pos, &c, sizeof(uint16_t));
            }
            mem.processVIF1Data(signPacket.data(), static_cast<uint32_t>(signPacket.size()));

            const uint8_t *vu1 = mem.getVU1Data();
            uint32_t sx = 0, sy = 0, sz = 0, sw = 0;
            std::memcpy(&sx, vu1 + 0, 4);
            std::memcpy(&sy, vu1 + 4, 4);
            std::memcpy(&sz, vu1 + 8, 4);
            std::memcpy(&sw, vu1 + 12, 4);
            t.Equals(sx, 0xFFFFFF80u, "sign-extend x");
            t.Equals(sy, 0x00000001u, "sign-extend y");
            t.Equals(sz, 0x00007FFFu, "sign-extend z");
            t.Equals(sw, 0xFFFF8001u, "sign-extend w");

            // Same UNPACK with imm bit14 set => zero-extend.
            std::vector<uint8_t> zeroPacket;
            appendU32(zeroPacket, makeVifCmd(0x6Du, 1u, 0x4000u)); // zero-extend
            for (uint16_t c : comps)
            {
                const size_t pos = zeroPacket.size();
                zeroPacket.resize(pos + sizeof(uint16_t));
                std::memcpy(zeroPacket.data() + pos, &c, sizeof(uint16_t));
            }
            mem.processVIF1Data(zeroPacket.data(), static_cast<uint32_t>(zeroPacket.size()));

            std::memcpy(&sx, vu1 + 0, 4);
            std::memcpy(&sy, vu1 + 4, 4);
            std::memcpy(&sz, vu1 + 8, 4);
            std::memcpy(&sw, vu1 + 12, 4);
            t.Equals(sx, 0x0000FF80u, "zero-extend x");
            t.Equals(sy, 0x00000001u, "zero-extend y");
            t.Equals(sz, 0x00007FFFu, "zero-extend z");
            t.Equals(sw, 0x00008001u, "zero-extend w");
        });

        tc.Run("VIF UNPACK bit15 adds TOPS to destination address", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);

            mem.vif1_regs.tops = 4u;

            // UNPACK V4-32, num=1, addr=2, bit15 set => effective addr = 6.
            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x6Cu, 1u, static_cast<uint16_t>(0x8000u | 0x0002u)));
            appendU32(packet, 0x11111111u);
            appendU32(packet, 0x22222222u);
            appendU32(packet, 0x33333333u);
            appendU32(packet, 0x44444444u);

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vu1 = mem.getVU1Data();

            uint32_t untouched = 0xDEADBEEFu;
            std::memcpy(&untouched, vu1 + (2u * 16u), 4);
            t.Equals(untouched, 0u, "base addr without TOPS should remain untouched");

            uint32_t x = 0, y = 0, z = 0, w = 0;
            const uint32_t dest = 6u * 16u;
            std::memcpy(&x, vu1 + dest + 0u, 4);
            std::memcpy(&y, vu1 + dest + 4u, 4);
            std::memcpy(&z, vu1 + dest + 8u, 4);
            std::memcpy(&w, vu1 + dest + 12u, 4);
            t.Equals(x, 0x11111111u, "TOPS-adjusted x");
            t.Equals(y, 0x22222222u, "TOPS-adjusted y");
            t.Equals(z, 0x33333333u, "TOPS-adjusted z");
            t.Equals(w, 0x44444444u, "TOPS-adjusted w");
        });

        tc.Run("VIF STCYCL skip mode advances destination by CL when CL>=WL", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);

            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x01u, 0u, static_cast<uint16_t>((1u << 8) | 3u))); // STCYCL: WL=1, CL=3
            appendU32(packet, makeVifCmd(0x6Cu, 2u, 0u)); // UNPACK V4-32, NUM=2, ADDR=0

            appendU32(packet, 0x11111111u);
            appendU32(packet, 0x22222222u);
            appendU32(packet, 0x33333333u);
            appendU32(packet, 0x44444444u);

            appendU32(packet, 0xAAAAAAAAu);
            appendU32(packet, 0xBBBBBBBBu);
            appendU32(packet, 0xCCCCCCCCu);
            appendU32(packet, 0xDDDDDDDDu);

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vu = mem.getVU1Data();

            uint32_t v0x = 0, v1x = 0, v2x = 0, v3x = 0;
            std::memcpy(&v0x, vu + 0u * 16u + 0u, 4);
            std::memcpy(&v1x, vu + 1u * 16u + 0u, 4);
            std::memcpy(&v2x, vu + 2u * 16u + 0u, 4);
            std::memcpy(&v3x, vu + 3u * 16u + 0u, 4);

            t.Equals(v0x, 0x11111111u, "first vector should write at addr 0");
            t.Equals(v1x, 0u, "skip mode should leave addr 1 untouched when WL=1 CL=3");
            t.Equals(v2x, 0u, "skip mode should leave addr 2 untouched when WL=1 CL=3");
            t.Equals(v3x, 0xAAAAAAAAu, "second vector should write at addr CL (addr 3)");
        });

        tc.Run("VIF masked UNPACK uses data row col and protect selectors", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);

            // Pre-fill destination W lane for write-protect verification.
            uint32_t preservedW = 0xDEADBEEFu;
            std::memcpy(mem.getVU1Data() + 12u, &preservedW, 4u);

            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x20u, 0u, 0u)); // STMASK
            appendU32(packet, 0x000000E4u); // m0=0(data), m1=1(row), m2=2(col), m3=3(protect)

            appendU32(packet, makeVifCmd(0x30u, 0u, 0u)); // STROW
            appendU32(packet, 0xAAAAB001u);
            appendU32(packet, 0xAAAAB002u);
            appendU32(packet, 0xAAAAB003u);
            appendU32(packet, 0xAAAAB004u);

            appendU32(packet, makeVifCmd(0x31u, 0u, 0u)); // STCOL
            appendU32(packet, 0x11110001u);
            appendU32(packet, 0x11110002u);
            appendU32(packet, 0x11110003u);
            appendU32(packet, 0x11110004u);

            appendU32(packet, makeVifCmd(0x7Cu, 1u, 0u)); // UNPACK V4-32 with CMD bit4 (mask enable)
            appendU32(packet, 0x01020304u);
            appendU32(packet, 0x11121314u);
            appendU32(packet, 0x21222324u);
            appendU32(packet, 0x31323334u);

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vu = mem.getVU1Data();
            uint32_t x = 0, y = 0, z = 0, w = 0;
            std::memcpy(&x, vu + 0u, 4u);
            std::memcpy(&y, vu + 4u, 4u);
            std::memcpy(&z, vu + 8u, 4u);
            std::memcpy(&w, vu + 12u, 4u);

            t.Equals(x, 0x01020304u, "mask=0 should write decompressed data");
            t.Equals(y, 0xAAAAB002u, "mask=1 should write row register for Y field");
            t.Equals(z, 0x11110001u, "mask=2 should write C0 on first write cycle");
            t.Equals(w, preservedW, "mask=3 should write-protect destination field");
        });

        tc.Run("VIF STMOD offset and difference modes apply to UNPACK data", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);

            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x30u, 0u, 0u)); // STROW
            appendU32(packet, 10u);
            appendU32(packet, 20u);
            appendU32(packet, 30u);
            appendU32(packet, 40u);

            appendU32(packet, makeVifCmd(0x05u, 0u, 1u)); // STMOD offset mode
            appendU32(packet, makeVifCmd(0x6Cu, 1u, 0u)); // UNPACK V4-32 -> addr 0
            appendU32(packet, 1u);
            appendU32(packet, 2u);
            appendU32(packet, 3u);
            appendU32(packet, 4u);

            appendU32(packet, makeVifCmd(0x30u, 0u, 0u)); // reset STROW for difference mode
            appendU32(packet, 100u);
            appendU32(packet, 100u);
            appendU32(packet, 100u);
            appendU32(packet, 100u);

            appendU32(packet, makeVifCmd(0x05u, 0u, 2u)); // STMOD difference mode
            appendU32(packet, makeVifCmd(0x6Cu, 2u, 1u)); // UNPACK V4-32 -> addr 1 and 2
            appendU32(packet, 1u);
            appendU32(packet, 1u);
            appendU32(packet, 1u);
            appendU32(packet, 1u);
            appendU32(packet, 2u);
            appendU32(packet, 2u);
            appendU32(packet, 2u);
            appendU32(packet, 2u);

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vu = mem.getVU1Data();
            uint32_t x0 = 0, y0 = 0, z0 = 0, w0 = 0;
            std::memcpy(&x0, vu + 0u * 16u + 0u, 4u);
            std::memcpy(&y0, vu + 0u * 16u + 4u, 4u);
            std::memcpy(&z0, vu + 0u * 16u + 8u, 4u);
            std::memcpy(&w0, vu + 0u * 16u + 12u, 4u);
            t.Equals(x0, 11u, "offset mode X");
            t.Equals(y0, 22u, "offset mode Y");
            t.Equals(z0, 33u, "offset mode Z");
            t.Equals(w0, 44u, "offset mode W");

            uint32_t x1 = 0, x2 = 0;
            std::memcpy(&x1, vu + 1u * 16u + 0u, 4u);
            std::memcpy(&x2, vu + 2u * 16u + 0u, 4u);
            t.Equals(x1, 101u, "difference mode first write should add initial row");
            t.Equals(x2, 103u, "difference mode second write should accumulate updated row");
            t.Equals(mem.vif1_regs.row[0], 103u, "difference mode should update row register");
            t.Equals(mem.vif1_regs.row[1], 103u, "difference mode should update row register for Y");
            t.Equals(mem.vif1_regs.row[2], 103u, "difference mode should update row register for Z");
            t.Equals(mem.vif1_regs.row[3], 103u, "difference mode should update row register for W");
        });

        tc.Run("VIF fill write uses STMASK and STROW when WL>CL", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);

            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x01u, 0u, static_cast<uint16_t>((3u << 8) | 1u))); // STCYCL: WL=3, CL=1

            appendU32(packet, makeVifCmd(0x20u, 0u, 0u)); // STMASK
            appendU32(packet, 0x55555555u); // all fields all cycles use row register

            appendU32(packet, makeVifCmd(0x30u, 0u, 0u)); // STROW
            appendU32(packet, 0x11111111u);
            appendU32(packet, 0x22222222u);
            appendU32(packet, 0x33333333u);
            appendU32(packet, 0x44444444u);

            appendU32(packet, makeVifCmd(0x7Cu, 3u, 0u)); // masked UNPACK V4-32, NUM=3 writes
            // Only one input vector should be consumed for CL=1, WL=3.
            appendU32(packet, 0xAAAABBBB);
            appendU32(packet, 0xCCCCDDDD);
            appendU32(packet, 0xEEEEFFFF);
            appendU32(packet, 0x12345678);

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vu = mem.getVU1Data();
            for (uint32_t i = 0; i < 3u; ++i)
            {
                uint32_t x = 0, y = 0, z = 0, w = 0;
                std::memcpy(&x, vu + i * 16u + 0u, 4u);
                std::memcpy(&y, vu + i * 16u + 4u, 4u);
                std::memcpy(&z, vu + i * 16u + 8u, 4u);
                std::memcpy(&w, vu + i * 16u + 12u, 4u);
                t.Equals(x, 0x11111111u, "fill write X should use row[0]");
                t.Equals(y, 0x22222222u, "fill write Y should use row[1]");
                t.Equals(z, 0x33333333u, "fill write Z should use row[2]");
                t.Equals(w, 0x44444444u, "fill write W should use row[3]");
            }
        });

        tc.Run("VIF irq command sets STAT.INT and CODE until FBRST.STC clears it", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            const uint32_t irqMarkCmd = 0x80000000u | makeVifCmd(0x07u, 0x12u, 0x3456u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&irqMarkCmd), sizeof(irqMarkCmd));

            t.Equals(mem.vif1_regs.code, irqMarkCmd, "VIF CODE should capture the last processed command");
            t.IsTrue((mem.vif1_regs.stat & (1u << 11)) != 0u, "irq bit should raise VIF1 STAT.INT");
            t.Equals(mem.vif1_regs.mark, 0x3456u, "MARK command should still update MARK register");

            t.IsTrue(mem.writeIORegister(0x10003C10u, 0x8u), "FBRST STC write should succeed");
            t.IsTrue((mem.vif1_regs.stat & (1u << 11)) == 0u, "FBRST.STC should clear VIF1 STAT.INT");
        });

        tc.Run("VIF FBRST RST clears VIF1 command state", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            mem.vif1_regs.mark = 0x1234u;
            mem.vif1_regs.cycle = 0x0102u;
            mem.vif1_regs.mode = 2u;
            mem.vif1_regs.num = 7u;
            mem.vif1_regs.mask = 0x89ABCDEFu;
            mem.vif1_regs.code = 0xCAFEBABEu;
            mem.vif1_regs.stat = 0x3F00u;

            t.IsTrue(mem.writeIORegister(0x10003C10u, 0x1u), "FBRST RST write should succeed");

            t.Equals(mem.vif1_regs.mark, 0u, "RST should clear MARK");
            t.Equals(mem.vif1_regs.cycle, 0u, "RST should clear CYCLE");
            t.Equals(mem.vif1_regs.mode, 0u, "RST should clear MODE");
            t.Equals(mem.vif1_regs.num, 0u, "RST should clear NUM");
            t.Equals(mem.vif1_regs.mask, 0u, "RST should clear MASK");
            t.Equals(mem.vif1_regs.code, 0u, "RST should clear CODE");
            t.Equals(mem.vif1_regs.stat, 0u, "RST should clear STAT");
        });

        tc.Run("VIF double-buffer OFFSET BASE and MSCAL update TOPS and ITOPS", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            mem.vif1_regs.base = 0x120u;
            mem.vif1_regs.tops = 0x120u;
            mem.vif1_regs.stat = (1u << 7); // DBF=1 before OFFSET

            struct MscalCall
            {
                uint32_t startPC;
                uint32_t top;
                uint32_t itop;
            };
            std::vector<MscalCall> mscalCalls;
            mem.setVu1MscalCallback([&](uint32_t startPC, uint32_t top, uint32_t itop)
            {
                mscalCalls.push_back({startPC, top, itop});
            });

            const uint32_t offsetCmd = makeVifCmd(0x02u, 0u, 0x0022u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&offsetCmd), sizeof(offsetCmd));
            t.Equals(mem.vif1_regs.ofst, 0x22u, "OFFSET should update OFST");
            t.Equals(mem.vif1_regs.base, 0x120u, "OFFSET should copy old TOPS into BASE");
            t.IsTrue((mem.vif1_regs.stat & (1u << 7)) == 0u, "OFFSET should clear DBF");
            t.Equals(mem.vif1_regs.tops, 0x120u, "DBF=0 should keep TOPS at BASE");

            const uint32_t baseCmd = makeVifCmd(0x03u, 0u, 0x0030u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&baseCmd), sizeof(baseCmd));
            t.Equals(mem.vif1_regs.base, 0x30u, "BASE should update BASE register");
            t.Equals(mem.vif1_regs.tops, 0x120u, "BASE should not rewrite current TOPS");

            const uint32_t itopCmd = makeVifCmd(0x04u, 0u, 0x0044u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&itopCmd), sizeof(itopCmd));
            t.Equals(mem.vif1_regs.itops, 0x44u, "ITOP VIFcode should update pending ITOPS register");

            const uint32_t mscalCmd = makeVifCmd(0x14u, 0u, 0x0003u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&mscalCmd), sizeof(mscalCmd));
            t.Equals(mscalCalls.size(), static_cast<size_t>(1u), "MSCAL should invoke callback once");
            t.Equals(mscalCalls[0].startPC, 0x18u, "MSCAL callback startPC should be IMMEDIATE*8");
            t.Equals(mscalCalls[0].top, 0x120u, "MSCAL callback should receive current TOPS");
            t.Equals(mscalCalls[0].itop, 0x44u, "MSCAL callback should receive pending ITOPS");
            t.Equals(mem.vif1_regs.top, 0x120u, "MSCAL should latch TOP from TOPS");
            t.Equals(mem.vif1_regs.itop, 0x44u, "MSCAL should latch ITOP from ITOPS");
            t.IsTrue((mem.vif1_regs.stat & (1u << 7)) != 0u, "MSCAL should toggle DBF");
            t.Equals(mem.vif1_regs.tops, 0x52u, "DBF=1 should set TOPS to BASE+OFST");

            const uint32_t mscntCmd = makeVifCmd(0x17u, 0u, 0u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&mscntCmd), sizeof(mscntCmd));
            t.IsTrue((mem.vif1_regs.stat & (1u << 7)) == 0u, "MSCNT should toggle DBF again");
            t.Equals(mem.vif1_regs.tops, 0x30u, "DBF=0 should restore TOPS to BASE");
        });

        tc.Run("VIF MSKPATH3 uses immediate bit15", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            const uint32_t setMask = makeVifCmd(0x06u, 0u, 0x8000u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&setMask), sizeof(setMask));
            t.IsTrue(mem.isPath3Masked(), "MSKPATH3 with imm bit15 set should enable PATH3 mask");

            const uint32_t clearMask = makeVifCmd(0x06u, 0u, 0x0000u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&clearMask), sizeof(clearMask));
            t.IsFalse(mem.isPath3Masked(), "MSKPATH3 with imm bit15 clear should disable PATH3 mask");
        });

        tc.Run("VIF1 FIFO MSKPATH3 is visible through GIF_STAT", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            const uint32_t setMask = makeVifCmd(0x06u, 0u, 0x8000u);
            const __m128i setPacket = _mm_set_epi32(0, 0, 0, static_cast<int32_t>(setMask));
            mem.write128(0x10005000u, setPacket);
            t.IsTrue(mem.isPath3Masked(), "a direct VIF1 FIFO command should execute MSKPATH3");
            t.IsTrue((mem.readIORegister(0x10003020u) & 0x2u) != 0u,
                     "GIF_STAT.M3P should report the VIF1 PATH3 mask");

            const uint32_t clearMask = makeVifCmd(0x06u, 0u, 0x0000u);
            const __m128i clearPacket = _mm_set_epi32(0, 0, 0, static_cast<int32_t>(clearMask));
            mem.write128(0x10005000u, clearPacket);
            t.IsFalse(mem.isPath3Masked(), "a direct VIF1 FIFO command should clear MSKPATH3");
            t.IsTrue((mem.readIORegister(0x10003020u) & 0x2u) == 0u,
                     "GIF_STAT.M3P should clear with the VIF1 PATH3 mask");

            mem.writeIORegister(0x10003010u, 0x5u); // GIF_MODE: M3R | IMT
            mem.writeIORegister(0x10003000u, 0x8u); // GIF_CTRL: PSE
            t.Equals(mem.readIORegister(0x10003020u) & 0xDu, 0xDu,
                     "GIF_STAT should mirror GIF_MODE and GIF_CTRL status bits");
        });

        tc.Run("GIF_STAT exposes synchronously drained DMA occupancy for one EE quantum", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifChannel = 0x1000A000u;
            constexpr uint32_t kSource = 0x00020000u;
            mem.setGifPacketCallback([](const uint8_t *, uint32_t) {});

            t.IsTrue(mem.writeIORegister(kGifChannel + 0x10u, kSource),
                     "write GIF MADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifChannel + 0x20u, 1u),
                     "write GIF QWC should succeed");
            t.IsTrue(mem.writeIORegister(kGifChannel + 0x00u, 0x100u),
                     "start GIF normal DMA should succeed");

            const uint32_t visibleFqc = (mem.readIORegister(0x10003020u) >> 24u) & 0x1Fu;
            t.Equals(visibleFqc, 1u,
                     "a synchronously consumed qword should remain observable through GIF_STAT.FQC");

            mem.advanceEeTimers(1u);
            const uint32_t drainedFqc = (mem.readIORegister(0x10003020u) >> 24u) & 0x1Fu;
            t.Equals(drainedFqc, 0u,
                     "the synthetic FIFO observation should expire at the next EE scheduling boundary");
        });

        tc.Run("PATH3 mask queues packets until unmask", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            std::vector<uint8_t> packetA(16u);
            std::vector<uint8_t> packetB(16u);
            for (uint32_t i = 0; i < 16u; ++i)
            {
                packetA[i] = static_cast<uint8_t>(0x10u + i);
                packetB[i] = static_cast<uint8_t>(0x40u + i);
            }

            const uint32_t setMask = makeVifCmd(0x06u, 0u, 0x8000u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&setMask), sizeof(setMask));
            t.IsTrue(mem.isPath3Masked(), "PATH3 mask should be enabled");

            mem.submitGifPacket(GifPathId::Path3, packetA.data(), static_cast<uint32_t>(packetA.size()));
            mem.submitGifPacket(GifPathId::Path3, packetB.data(), static_cast<uint32_t>(packetB.size()));
            t.Equals(captured.size(), static_cast<size_t>(0u), "masked PATH3 packets should be queued, not dropped/emitted");

            const uint32_t clearMask = makeVifCmd(0x06u, 0u, 0x0000u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&clearMask), sizeof(clearMask));

            t.Equals(captured.size(), static_cast<size_t>(2u), "unmask should flush queued PATH3 packets");
            bool firstOk = true;
            bool secondOk = true;
            for (uint32_t i = 0; i < 16u; ++i)
            {
                if (captured[0][i] != static_cast<uint8_t>(0x10u + i))
                    firstOk = false;
                if (captured[1][i] != static_cast<uint8_t>(0x40u + i))
                    secondOk = false;
            }
            t.IsTrue(firstOk, "first queued PATH3 packet should flush in-order");
            t.IsTrue(secondOk, "second queued PATH3 packet should flush in-order");
        });

        tc.Run("GIF arbiter prioritizes PATH1 then PATH2 then PATH3", [](TestCase &t)
        {
            std::vector<uint8_t> order;
            GifArbiter arbiter([&](const uint8_t *data, uint32_t sizeBytes)
            {
                if (data && sizeBytes > 0u)
                    order.push_back(data[0]);
            });

            const std::vector<uint8_t> p1(16u, 0x11u);
            const std::vector<uint8_t> p2(16u, 0x22u);
            const std::vector<uint8_t> p3(16u, 0x33u);

            arbiter.submit(GifPathId::Path3, p3.data(), static_cast<uint32_t>(p3.size()));
            arbiter.submit(GifPathId::Path2, p2.data(), static_cast<uint32_t>(p2.size()));
            arbiter.submit(GifPathId::Path1, p1.data(), static_cast<uint32_t>(p1.size()));
            arbiter.drain();

            t.Equals(order.size(), static_cast<size_t>(3u), "all queued packets should be drained");
            t.Equals(order[0], static_cast<uint8_t>(0x11u), "PATH1 should be drained first");
            t.Equals(order[1], static_cast<uint8_t>(0x22u), "PATH2 should be drained second");
            t.Equals(order[2], static_cast<uint8_t>(0x33u), "PATH3 should be drained third");
        });

        tc.Run("VIF DIRECTHL stalls behind queued PATH3 IMAGE packets", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<uint8_t> firstBytes;
            GifArbiter arbiter([&](const uint8_t *data, uint32_t sizeBytes)
            {
                if (data && sizeBytes > 0u)
                    firstBytes.push_back(data[0]);
            });
            mem.setGifArbiter(&arbiter);

            std::vector<uint8_t> path3Image;
            appendU64(path3Image, makeGifTag(0x00AAu, 2u, 0u, true)); // IMAGE packet marker: first byte 0xAA
            appendU64(path3Image, 0ull);
            mem.submitGifPacket(GifPathId::Path3, path3Image.data(), static_cast<uint32_t>(path3Image.size()), false);

            std::vector<uint8_t> vifPacket;
            appendU32(vifPacket, makeVifCmd(0x51u, 0u, 1u)); // DIRECTHL 1 QW
            for (uint32_t i = 0; i < 16u; ++i)
            {
                vifPacket.push_back(static_cast<uint8_t>(0xD2u + i));
            }
            mem.processVIF1Data(vifPacket.data(), static_cast<uint32_t>(vifPacket.size()));

            t.Equals(firstBytes.size(), static_cast<size_t>(2u), "PATH3 and DIRECTHL packets should both drain");
            t.Equals(firstBytes[0], static_cast<uint8_t>(0xAAu), "DIRECTHL should not preempt queued PATH3 IMAGE packet");
            t.Equals(firstBytes[1], static_cast<uint8_t>(0xD2u), "DIRECTHL packet should drain after PATH3 IMAGE packet");
        });

        tc.Run("GIF DMA mode0 copies RDRAM packet and clears channel", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kSrc = 0x00022000u;
            constexpr uint32_t kQwc = 2u; // 32 bytes

            uint8_t *rdram = mem.getRDRAM();
            for (uint32_t i = 0; i < kQwc * 16u; ++i)
            {
                rdram[kSrc + i] = static_cast<uint8_t>((0x40u + i) & 0xFFu);
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x10u, kSrc), "write MADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x20u, kQwc), "write QWC should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x100u), "write CHCR STR should succeed");

            t.Equals(mem.dmaStartCount(), 1ull, "starting GIF DMA should increment dmaStartCount");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "GIF DMA should emit one packet");
            t.Equals(captured[0].size(), static_cast<size_t>(kQwc * 16u), "GIF packet size should match QWC");

            bool contentOk = true;
            for (uint32_t i = 0; i < kQwc * 16u; ++i)
            {
                if (captured[0][i] != static_cast<uint8_t>((0x40u + i) & 0xFFu))
                {
                    contentOk = false;
                    break;
                }
            }
            t.IsTrue(contentOk, "GIF DMA packet bytes should match source RDRAM");
            t.IsTrue(mem.hasSeenGifCopy(), "GIF DMA should mark seen GIF copy");
            t.Equals(mem.gifCopyCount(), 1ull, "GIF DMA should increment gifCopyCount");
            t.IsTrue((mem.readIORegister(kGifCh + 0x00u) & 0x100u) == 0u, "GIF CHCR STR bit should be cleared after drain");
            t.Equals(mem.readIORegister(kGifCh + 0x20u), 0u, "GIF QWC should be cleared after drain");
        });

        tc.Run("GIF DMA can source from scratchpad", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kSrcScratch = PS2_SCRATCHPAD_BASE + 0x80u;
            constexpr uint32_t kQwc = 1u; // 16 bytes

            uint8_t *scratch = mem.getScratchpad();
            for (uint32_t i = 0; i < 16u; ++i)
            {
                scratch[0x80u + i] = static_cast<uint8_t>((0xA0u + i) & 0xFFu);
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x10u, kSrcScratch), "write MADR scratchpad should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x20u, kQwc), "write QWC should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x100u), "write CHCR STR should succeed");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "scratchpad GIF DMA should emit one packet");
            t.Equals(captured[0].size(), static_cast<size_t>(16u), "scratchpad GIF DMA packet should be 16 bytes");
            bool contentOk = true;
            for (uint32_t i = 0; i < 16u; ++i)
            {
                if (captured[0][i] != static_cast<uint8_t>((0xA0u + i) & 0xFFu))
                {
                    contentOk = false;
                    break;
                }
            }
            t.IsTrue(contentOk, "scratchpad GIF DMA packet bytes should match scratchpad source");
        });

        tc.Run("GIF DMA chain can source tags and payload from 0xF000 scratchpad alias", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kTagAlias = PS2_SCRATCHPAD_ALIAS_BASE + 0x100u;

            uint8_t *scratch = mem.getScratchpad();
            std::memset(scratch + 0x100u, 0, 32u);

            const uint64_t endTag = makeDmaTag(1u, 7u, 0u, false);
            std::memcpy(scratch + 0x100u, &endTag, sizeof(endTag));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                scratch[0x110u + i] = static_cast<uint8_t>(0xC0u + i);
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kTagAlias), "write TADR scratchpad alias should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write CHCR STR|CHAIN should succeed");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "scratchpad alias chain should emit one packet");
            t.Equals(captured[0].size(), static_cast<size_t>(16u), "scratchpad alias chain should emit one qword");

            bool contentOk = true;
            for (uint32_t i = 0; i < 16u; ++i)
            {
                if (captured[0][i] != static_cast<uint8_t>(0xC0u + i))
                {
                    contentOk = false;
                    break;
                }
            }
            t.IsTrue(contentOk, "scratchpad alias chain payload should match scratchpad bytes");
        });

        tc.Run("GIF DMA chain REF tag with ADDR bit 31 reads the scratchpad", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kChain = 0x00020000u;
            uint8_t *rdram = mem.getRDRAM();
            uint8_t *scratch = mem.getScratchpad();

            // REF qwc=1 with ADDR = SPR | 0x100 (bit 31 of the tag's ADDR field), then END.
            const uint64_t refTag = makeDmaTag(1u, 3u, 0u, false) | (static_cast<uint64_t>(0x80000100u) << 32);
            writeDmaTag(rdram, kChain, refTag);
            writeDmaTag(rdram, kChain + 0x10u, makeDmaTag(0u, 7u, 0u, false));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                scratch[0x100u + i] = static_cast<uint8_t>(0x50u + i);
                rdram[0x100u + i] = 0xEEu; // what a masked ADDR would read instead
            }

            std::vector<uint8_t> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.insert(captured.end(), data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kChain), "write TADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write CHCR STR|CHAIN should succeed");
            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(16u), "REF payload should be one qword");
            bool contentOk = captured.size() == 16u;
            for (uint32_t i = 0; contentOk && i < 16u; ++i)
                contentOk = captured[i] == static_cast<uint8_t>(0x50u + i);
            t.IsTrue(contentOk, "REF payload should come from the scratchpad, not RDRAM");
        });

        tc.Run("GIF DMA chain started from a TADR with bit 31 walks the scratchpad", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            uint8_t *scratch = mem.getScratchpad();
            uint8_t *rdram = mem.getRDRAM();

            // CNT qwc=1 at SPR 0x200, then END at SPR 0x220.
            writeDmaTag(scratch, 0x200u, makeDmaTag(1u, 1u, 0u, false));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                scratch[0x210u + i] = static_cast<uint8_t>(0x70u + i);
            }
            writeDmaTag(scratch, 0x220u, makeDmaTag(0u, 7u, 0u, false));
            std::memset(rdram + 0x200u, 0, 0x40u);

            std::vector<uint8_t> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.insert(captured.end(), data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, 0x80000200u), "write TADR SPR|0x200 should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write CHCR STR|CHAIN should succeed");
            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(16u), "CNT payload should be one qword");
            bool contentOk = captured.size() == 16u;
            for (uint32_t i = 0; contentOk && i < 16u; ++i)
                contentOk = captured[i] == static_cast<uint8_t>(0x70u + i);
            t.IsTrue(contentOk, "chain should be read from the scratchpad");
            t.IsTrue((mem.readIORegister(kGifCh + 0x30u) & 0x80000000u) != 0u, "TADR should keep the scratchpad form");
        });

        tc.Run("GIF DMA chain with more than 4096 tags is delivered whole", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kChain = 0x00100000u;
            constexpr uint32_t kTags = 5000u;
            uint8_t *rdram = mem.getRDRAM();

            for (uint32_t i = 0; i < kTags; ++i)
            {
                const uint32_t at = kChain + i * 32u;
                writeDmaTag(rdram, at, makeDmaTag(1u, 1u, 0u, false)); // CNT qwc=1
                std::memcpy(rdram + at + 16u, &i, sizeof(i));
            }
            writeDmaTag(rdram, kChain + kTags * 32u, makeDmaTag(0u, 7u, 0u, false));

            std::vector<uint8_t> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.insert(captured.end(), data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kChain), "write TADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write CHCR STR|CHAIN should succeed");
            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(kTags * 16u), "every tag's payload should be delivered");
            uint32_t last = 0;
            if (captured.size() == kTags * 16u)
                std::memcpy(&last, captured.data() + (kTags - 1u) * 16u, sizeof(last));
            t.Equals(last, kTags - 1u, "the last payload should be the last tag's");
        });

        tc.Run("GIF DMA chain follows SPR-flagged tag and data addresses into scratchpad", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kSprFlag = 0x80000000u;

            // Hardware form: bit 31 selects scratchpad, low bits are the offset (Mana Khemia builds GIF packets there).
            uint8_t *scratch = mem.getScratchpad();
            uint8_t *rdram = mem.getRDRAM();
            std::memset(rdram, 0, 0x400u);
            // makeDmaTag masks bit 31, so build the REFE tag (qwc=1, id=0) with the SPR flag directly.
            const uint64_t refeTag = 1ull | (static_cast<uint64_t>(kSprFlag | 0x200u) << 32);
            std::memcpy(scratch + 0x100u, &refeTag, sizeof(refeTag));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                scratch[0x200u + i] = static_cast<uint8_t>(0x90u + i);
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kSprFlag | 0x100u), "write SPR-flagged TADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write CHCR STR|CHAIN should succeed");
            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "SPR-flagged chain should emit one packet");
            t.IsTrue(!captured.empty() && captured[0].size() == 16u &&
                         std::memcmp(captured[0].data(), scratch + 0x200u, 16u) == 0,
                     "SPR-flagged REFE data should come from scratchpad, not RDRAM");
        });

        tc.Run("GIF REFS tags wait for D_STADR under DMAC stall control", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kFromSpr = 0x1000D000u;
            constexpr uint32_t kChain = 0x00030000u;
            constexpr uint32_t kBuffer = 0x00031000u;
            uint8_t *rdram = mem.getRDRAM();
            uint8_t *scratch = mem.getScratchpad();
            std::memset(rdram + kBuffer, 0, 16u);
            for (uint32_t i = 0; i < 16u; ++i)
                scratch[0x400u + i] = static_cast<uint8_t>(0xA0u + i);

            // Sofdec queues the whole frame's GIF chain first; fromSPR fills each REFS block afterwards.
            const uint64_t refsTag = 1ull | (4ull << 28) | (static_cast<uint64_t>(kBuffer) << 32);
            const uint64_t endTag = (7ull << 28);
            std::memcpy(rdram + kChain, &refsTag, sizeof(refsTag));
            std::memcpy(rdram + kChain + 16u, &endTag, sizeof(endTag));

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
                                     { captured.emplace_back(data, data + sizeBytes); });

            mem.writeIORegister(0x1000E000u, 1u | (2u << 4) | (2u << 6)); // DMAE, STS=fromSPR, STD=GIF
            mem.writeIORegister(0x1000E020u, kBuffer);                    // D_STADR: nothing written yet
            mem.writeIORegister(kGifCh + 0x30u, kChain);
            mem.writeIORegister(kGifCh + 0x00u, 0x105u);
            mem.processPendingTransfers();
            t.IsTrue(captured.empty(), "GIF should not read the REFS block before the source writes it");
            t.IsTrue((mem.readIORegister(kGifCh) & 0x100u) != 0u, "GIF should stay busy while stalled");

            mem.writeIORegister(kFromSpr + 0x10u, kBuffer);
            mem.writeIORegister(kFromSpr + 0x80u, 0x400u);
            mem.writeIORegister(kFromSpr + 0x20u, 1u);
            mem.writeIORegister(kFromSpr + 0x00u, 0x100u);
            mem.processPendingTransfers();
            t.Equals(captured.size(), static_cast<size_t>(1u), "advancing D_STADR should release the stalled REFS block");
            t.IsTrue(!captured.empty() && captured[0].size() == 16u && captured[0][0] == 0xA0u,
                     "the released block should carry the data fromSPR wrote");
            t.Equals(mem.readIORegister(kGifCh) & 0x100u, 0u, "GIF should complete after the END tag");
        });

        tc.Run("IPU FDEC peeks and advances the bitstream fed by toIPU DMA", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kToIpu = 0x1000B400u;
            constexpr uint32_t kSrc = 0x00030000u;
            uint8_t *rdram = mem.getRDRAM();
            const uint8_t stream[16] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0};
            std::memcpy(rdram + kSrc, stream, sizeof(stream));

            mem.writeIORegister(kToIpu + 0x10u, kSrc);
            mem.writeIORegister(kToIpu + 0x20u, 1u);
            mem.writeIORegister(kToIpu + 0x00u, 0x101u);
            t.IsTrue((mem.readIORegister(kToIpu) & 0x100u) == 0u, "toIPU should finish once its data is queued");

            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x40000000u); // FDEC, FB=0
            t.Equals(mem.readIORegister(Ps2Ipu::kRegCmd), 0x12345678u, "FDEC 0 should peek the first 32 bits");
            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x40000008u); // FDEC, FB=8
            t.Equals(mem.readIORegister(Ps2Ipu::kRegCmd), 0x3456789Au, "FDEC 8 should advance one byte before peeking");
            t.Equals(mem.readIORegister(Ps2Ipu::kRegCmd + 4u) & 0x80000000u, 0u, "FDEC should not stay busy");
        });

        tc.Run("toSPR source chain gathers ref-tagged blocks into scratchpad", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kToSpr = 0x1000D400u;
            constexpr uint32_t kTags = 0x00050000u;
            constexpr uint32_t kRowA = 0x00060000u;
            constexpr uint32_t kRowB = 0x00061000u;
            uint8_t *rdram = mem.getRDRAM();
            std::memset(rdram + kRowA, 0xAA, 32);
            std::memset(rdram + kRowB, 0xBB, 16);
            // libmpeg's _getRef0 fetches reference rows with ref tags and closes the list with refe.
            const uint64_t tags[4] = {
                (3ull << 28) | 2u | (static_cast<uint64_t>(kRowA) << 32), 0u, // ref, 2 qw
                (0ull << 28) | 1u | (static_cast<uint64_t>(kRowB) << 32), 0u, // refe, 1 qw
            };
            std::memcpy(rdram + kTags, tags, sizeof(tags));

            mem.writeIORegister(kToSpr + 0x30u, kTags);
            mem.writeIORegister(kToSpr + 0x80u, 0x100u);
            mem.writeIORegister(kToSpr + 0x20u, 0u);
            mem.writeIORegister(kToSpr + 0x00u, 0x105u);

            t.Equals(mem.readIORegister(kToSpr) & 0x100u, 0u, "the chain should complete");
            t.Equals(mem.read8(0x70000100u), static_cast<uint8_t>(0xAA), "the first ref block should land at SADR");
            t.Equals(mem.read8(0x7000011Fu), static_cast<uint8_t>(0xAA), "both quadwords of the first block should arrive");
            t.Equals(mem.read8(0x70000120u), static_cast<uint8_t>(0xBB), "the refe block should follow contiguously");
            t.Equals(mem.readIORegister(kToSpr + 0x80u), 0x130u, "SADR should advance by the transferred quadwords");
        });

        tc.Run("IPU stays BUSY until its output fits in the OUT FIFO", [](TestCase &t)
        {
            // CSC of one macroblock produces 64 quadwords of RGB32; callers start the GS upload once BUSY clears.
            std::vector<std::pair<uint32_t, uint32_t>> fields;
            for (int i = 0; i < 384; ++i)
                fields.push_back({0x80u, 8u});
            const std::vector<uint8_t> stream = packIpuBits(fields);
            Ps2Ipu ipu;
            ipu.feedDmaInput(stream.data(), stream.size());
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x70000001u); // CSC, one macroblock, RGB32
            t.IsTrue((ipu.readRegister(Ps2Ipu::kRegCtrl) & 0x80000000u) != 0u, "CSC should be busy while output is pending");
            ipu.advance(1u << 20);
            std::vector<uint8_t> out(1024u - 128u);
            ipu.takeOutput(out.data(), out.size());
            t.Equals(ipu.readRegister(Ps2Ipu::kRegCtrl) & 0x80000000u, 0u, "BUSY should clear once 8 quadwords remain");
        });

        tc.Run("IPU_CTRL.OFC counts only output that OUT_FIFO reads can return", [](TestCase &t)
        {
            // Sofdec drains CSC output with lq from OUT_FIFO after checking OFC; a count ahead of the data reads zeros.
            std::vector<std::pair<uint32_t, uint32_t>> fields;
            for (int i = 0; i < 384; ++i)
                fields.push_back({0x80u, 8u});
            const std::vector<uint8_t> stream = packIpuBits(fields);
            Ps2Ipu ipu;
            ipu.feedDmaInput(stream.data(), stream.size());
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x70000001u); // CSC, one macroblock, RGB32
            const uint32_t ofc = (ipu.readRegister(Ps2Ipu::kRegCtrl) >> 4u) & 0xFu;
            uint8_t quadword[16] = {};
            for (uint32_t i = 0; i < ofc; ++i)
                t.IsTrue(ipu.readOutputFifo(quadword), "every quadword OFC promises should be readable");
            ipu.advance(1u << 20);
            t.Equals((ipu.readRegister(Ps2Ipu::kRegCtrl) >> 4u) & 0xFu, 8u, "released output should fill OFC");
            t.IsTrue(ipu.readOutputFifo(quadword) && quadword[0] != 0u, "the read should return converted pixels");
        });

        tc.Run("IPU_CTRL reset is a strobe that reads back clear", [](TestCase &t)
        {
            Ps2Ipu ipu;
            ipu.writeRegister(Ps2Ipu::kRegCtrl, 0x40000000u | (1u << 23)); // RST + MP1
            t.Equals(ipu.readRegister(Ps2Ipu::kRegCtrl) & 0x40000000u, 0u, "RST should not read back");
            t.IsTrue((ipu.readRegister(Ps2Ipu::kRegCtrl) & (1u << 23)) != 0u, "MP1 should be kept");

            const std::vector<uint8_t> stream = packIpuBits({{0xABCDEF01u, 32u}});
            ipu.feedDmaInput(stream.data(), stream.size());
            // libmpeg updates PCT with a read-modify-write; that must not wipe the input FIFO.
            ipu.writeRegister(Ps2Ipu::kRegCtrl, ipu.readRegister(Ps2Ipu::kRegCtrl) | (2u << 24));
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x40000000u);
            t.Equals(ipu.readRegister(Ps2Ipu::kRegCmd), 0xABCDEF01u, "the FIFO should survive a CTRL update");
        });

        tc.Run("toIPU DMA advances only as the IPU input FIFO drains", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kToIpu = 0x1000B400u;
            constexpr uint32_t kSrc = 0x00040000u;
            uint8_t *rdram = mem.getRDRAM();
            for (uint32_t i = 0; i < 32u * 16u; ++i)
                rdram[kSrc + i] = static_cast<uint8_t>(i / 16u); // each quadword holds its index

            mem.writeIORegister(kToIpu + 0x10u, kSrc);
            mem.writeIORegister(kToIpu + 0x20u, 32u);
            mem.writeIORegister(kToIpu + 0x00u, 0x101u);
            // sceIpuStopDMA rewinds MADR by the FIFO count, so the channel must not run ahead of the FIFO.
            t.IsTrue((mem.readIORegister(kToIpu) & 0x100u) != 0u, "toIPU should stay busy while the FIFO is full");
            t.Equals(mem.readIORegister(kToIpu + 0x20u) & 0xFFFFu, 24u, "only eight quadwords should have moved");
            t.Equals(mem.readIORegister(kToIpu + 0x10u), kSrc + 8u * 16u, "MADR should follow the moved quadwords");
            t.Equals((mem.readIORegister(Ps2Ipu::kRegCtrl) & 0xFu), 8u, "IPU_CTRL.IFC should report a full FIFO");

            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x40000000u | 32u); // FDEC 32 drains no whole quadword yet
            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x40000000u | 32u);
            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x40000000u | 32u);
            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x40000000u | 32u); // 128 bits: quadword 0 consumed
            t.Equals(mem.readIORegister(Ps2Ipu::kRegCmd) >> 24u, 1u, "the stream should now read from quadword 1");
            t.Equals(mem.readIORegister(kToIpu + 0x20u) & 0xFFFFu, 23u, "draining one quadword should pull exactly one more");
        });

        tc.Run("64-bit reads of IPU_CMD return the command result and BUSY", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            const std::vector<uint8_t> stream = packIpuBits({{0x000001B3u, 32u}});
            mem.ipu().feedDmaInput(stream.data(), stream.size());
            mem.write32(Ps2Ipu::kRegCmd, 0x40000000u); // FDEC 0
            // libmpeg's _sceMpegWaitIpuIdle64 reads the result with ld and checks bit 63 for BUSY.
            t.Equals(mem.read64(Ps2Ipu::kRegCmd), static_cast<uint64_t>(0x000001B3u), "ld IPU_CMD should return DATA with BUSY clear");
            t.Equals(mem.read64(Ps2Ipu::kRegTop), static_cast<uint64_t>(0x000001B3u), "ld IPU_TOP should return BSTOP");
        });

        tc.Run("IPU VDEC reports each VLC symbol with its code length", [](TestCase &t)
        {
            // MBAI 2 '011', P macroblock_type forward-only '001', motion_code -3 '0001'+'1', dmvector -1 '11'.
            const std::vector<uint8_t> stream = packIpuBits({{0x3u, 3u}, {0x1u, 3u}, {0x1u, 4u}, {0x1u, 1u}, {0x3u, 2u}});
            Ps2Ipu ipu;
            ipu.writeRegister(Ps2Ipu::kRegCtrl, 2u << 24); // PCT = P picture
            ipu.feedDmaInput(stream.data(), stream.size());

            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x30000000u); // VDEC TBL=0
            t.Equals(ipu.readRegister(Ps2Ipu::kRegCmd), 0x00030002u, "MBAI should decode 2 from a 3-bit code");
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x34000000u); // VDEC TBL=1
            t.Equals(ipu.readRegister(Ps2Ipu::kRegCmd), 0x00030008u, "a P macroblock '001' is forward motion, not coded");
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x38000000u); // VDEC TBL=2
            t.Equals(ipu.readRegister(Ps2Ipu::kRegCmd), 0x0005FFFDu, "motion_code should be signed and count its sign bit");
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x3C000000u); // VDEC TBL=3
            t.Equals(ipu.readRegister(Ps2Ipu::kRegCmd), 0x0002FFFFu, "dmvector '11' should decode to -1");
            t.Equals(ipu.readRegister(Ps2Ipu::kRegCtrl) & (1u << 14), 0u, "valid symbols should not set ECD");
        });

        tc.Run("IPU BDEC outputs RAW16 residuals for a coded non-intra block and stops on a start code", [](TestCase &t)
        {
            // coded_block_pattern 4 '1101' selects luma block 3; '1'+'0' is DCT first coefficient +1, '10' ends it.
            const std::vector<uint8_t> stream =
                packIpuBits({{0xDu, 4u}, {0x1u, 1u}, {0x0u, 1u}, {0x2u, 2u}, {0x0u, 8u}, {0x000001B3u, 32u}});
            Ps2Ipu ipu;
            ipu.feedDmaInput(stream.data(), stream.size());
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x20080000u); // BDEC, non-intra, quantiser_scale_code 8
            ipu.advance(1u << 20);

            t.Equals(ipu.outputBytes(), static_cast<size_t>(768), "a macroblock is 384 signed halfwords");
            std::vector<uint8_t> out(768);
            ipu.takeOutput(out.data(), out.size());
            const auto sample = [&](size_t index)
            { return static_cast<int16_t>(out[index * 2] | (out[index * 2 + 1] << 8)); };
            // (2*1+1) * 16 * 16 >> 5 = 24 at DC, so every pixel of the block carries 24/8 = 3.
            t.Equals(sample(8 * 16 + 8), static_cast<int16_t>(3), "block 3 starts at luma row 8, column 8");
            t.Equals(sample(15 * 16 + 15), static_cast<int16_t>(3), "the whole block should carry the residual");
            t.Equals(sample(0), static_cast<int16_t>(0), "uncoded blocks should be zero");
            t.Equals(sample(256), static_cast<int16_t>(0), "uncoded chroma should be zero");
            const uint32_t ctrl = ipu.readRegister(Ps2Ipu::kRegCtrl);
            t.IsTrue((ctrl & (1u << 15)) != 0u, "the following start code should set SCD");
            t.Equals(ctrl & (1u << 14), 0u, "a clean slice end should not set ECD");
            t.Equals(ipu.readRegister(Ps2Ipu::kRegTop), 0x000001B3u, "BSTOP should sit on the start code");
        });

        tc.Run("IPU BDEC inverse DCT matches the reference transform for sparse AC blocks", [](TestCase &t)
        {
            static constexpr uint8_t kZigzag[64] = {
                0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
                12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
                35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
            // Coefficients spread over several rows and columns, including all-zero rows in between.
            const std::vector<std::pair<int, int>> coefficients = {{0, 3}, {2, -2}, {9, 5}, {20, -4}, {35, 1}, {44, 7}};

            // coded_block_pattern '1101' codes luma block 3 only; each coefficient uses the MPEG-2 escape code.
            std::vector<std::pair<uint32_t, uint32_t>> fields = {{0xDu, 4u}};
            int previous = -1;
            for (const auto &[index, level] : coefficients)
            {
                fields.push_back({0x01u, 6u});
                fields.push_back({static_cast<uint32_t>(index - previous - 1), 6u});
                fields.push_back({static_cast<uint32_t>(level) & 0xFFFu, 12u});
                previous = index;
            }
            fields.push_back({0x2u, 2u});
            fields.push_back({0x0u, 8u});
            fields.push_back({0x000001B3u, 32u});
            const std::vector<uint8_t> stream = packIpuBits(fields);

            Ps2Ipu ipu;
            ipu.feedDmaInput(stream.data(), stream.size());
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x20080000u); // BDEC, non-intra, quantiser_scale_code 8
            ipu.advance(1u << 20);
            std::vector<uint8_t> out(768);
            t.Equals(ipu.takeOutput(out.data(), out.size()), static_cast<size_t>(768), "BDEC should output one macroblock");

            // Reference: non-intra dequantisation with the flat default matrix, mismatch control, separable IDCT.
            int32_t block[64] = {};
            int32_t sum = 0;
            for (const auto &[index, level] : coefficients)
            {
                const int32_t magnitude = ((2 * std::abs(level) + 1) * 16 * 16) >> 5;
                block[kZigzag[index]] = level < 0 ? -magnitude : magnitude;
                sum += block[kZigzag[index]];
            }
            if ((sum & 1) == 0)
                block[63] ^= 1;
            double cosine[8][8];
            for (int x = 0; x < 8; ++x)
                for (int u = 0; u < 8; ++u)
                    cosine[x][u] = (u == 0 ? std::sqrt(0.5) : 1.0) * std::cos((2.0 * x + 1.0) * u * 3.14159265358979323846 / 16.0);
            bool matches = true;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x)
                {
                    double value = 0.0;
                    for (int v = 0; v < 8; ++v)
                    {
                        double row = 0.0;
                        for (int u = 0; u < 8; ++u)
                            row += cosine[x][u] * block[v * 8 + u];
                        value += cosine[y][v] * row;
                    }
                    const int expected = std::clamp(static_cast<int>(std::floor(value / 4.0 + 0.5)), -256, 255);
                    const size_t sample = static_cast<size_t>((8 + y) * 16 + 8 + x);
                    const int actual = static_cast<int16_t>(out[sample * 2] | (out[sample * 2 + 1] << 8));
                    if (actual != expected)
                        matches = false;
                }
            t.IsTrue(matches, "luma block 3 should equal the reference inverse DCT");
        });

        tc.Run("IPU CSC output drains through fromIPU across QWC re-arms", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kToIpu = 0x1000B400u;
            constexpr uint32_t kFromIpu = 0x1000B000u;
            constexpr uint32_t kSrc = 0x00030000u;
            constexpr uint32_t kDst = 0x00040000u;
            constexpr uint32_t kMacroblocks = 3u;
            uint8_t *rdram = mem.getRDRAM();
            for (uint32_t mb = 0; mb < kMacroblocks; ++mb)
                for (uint32_t i = 0; i < 384u; ++i)
                    rdram[kSrc + mb * 384u + i] = static_cast<uint8_t>(i < 256u ? 16u + ((i * 7u + mb * 31u) % 220u)
                                                                                  : 128u + static_cast<int>((i + mb) % 9u) - 4);
            std::memset(rdram + kDst, 0xEE, kMacroblocks * 1024u + 16u);

            mem.writeIORegister(kToIpu + 0x10u, kSrc);
            mem.writeIORegister(kToIpu + 0x20u, kMacroblocks * 384u / 16u);
            mem.writeIORegister(kToIpu + 0x00u, 0x101u);
            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x70000000u | kMacroblocks); // CSC to RGB32

            // Drain in uneven pieces so the copy crosses chunk and QWC boundaries.
            uint32_t written = 0u;
            for (uint32_t piece : {100u, 1u, 91u})
            {
                mem.writeIORegister(kFromIpu + 0x10u, kDst + written * 16u);
                mem.writeIORegister(kFromIpu + 0x20u, piece);
                mem.writeIORegister(kFromIpu + 0x00u, 0x100u);
                mem.advanceEeTimers(Ps2Ipu::kEeCyclesPerMacroblock);
                t.IsTrue((mem.readIORegister(kFromIpu) & 0x100u) == 0u, "each fromIPU request should complete");
                written += piece;
            }
            t.Equals(written, kMacroblocks * 64u, "the pieces cover the whole CSC output");

            bool matches = true;
            for (uint32_t mb = 0; mb < kMacroblocks; ++mb)
            {
                const uint8_t *in = rdram + kSrc + mb * 384u;
                for (int y = 0; y < 16; ++y)
                    for (int x = 0; x < 16; ++x)
                    {
                        const int lum = 0x95 * (in[y * 16 + x] - 16);
                        const int u = in[256 + (y / 2) * 8 + x / 2] - 128;
                        const int v = in[320 + (y / 2) * 8 + x / 2] - 128;
                        const int r = std::clamp((lum + 0xCC * v) >> 7, 0, 255);
                        const int g = std::clamp((lum - 0x68 * v - 0x32 * u) >> 7, 0, 255);
                        const int b = std::clamp((lum + 0x102 * u) >> 7, 0, 255);
                        const uint8_t *pixel = rdram + kDst + mb * 1024u + static_cast<uint32_t>(y * 16 + x) * 4u;
                        if (pixel[0] != r || pixel[1] != g || pixel[2] != b || pixel[3] != 0x80u)
                            matches = false;
                    }
            }
            t.IsTrue(matches, "every macroblock should convert in order with no lost or repeated quadwords");
            t.Equals(rdram[kDst + kMacroblocks * 1024u], static_cast<uint8_t>(0xEEu), "fromIPU must not write past the output");
        });

        tc.Run("IPU BDEC decodes intra blocks as pixels and honours DC reset", [](TestCase &t)
        {
            // Six blocks with zero DC differentials and immediate end-of-block.
            std::vector<std::pair<uint32_t, uint32_t>> fields;
            for (int i = 0; i < 4; ++i)
            {
                fields.push_back({0x4u, 3u}); // luma dct_dc_size 0
                fields.push_back({0x2u, 2u}); // end of block
            }
            for (int i = 0; i < 2; ++i)
            {
                fields.push_back({0x0u, 2u}); // chroma dct_dc_size 0
                fields.push_back({0x2u, 2u});
            }
            fields.push_back({0x1u, 1u});
            const std::vector<uint8_t> stream = packIpuBits(fields);
            Ps2Ipu ipu;
            ipu.feedDmaInput(stream.data(), stream.size());
            ipu.writeRegister(Ps2Ipu::kRegCmd, 0x2C010000u); // BDEC, intra, DC reset, quantiser_scale_code 1
            ipu.advance(1u << 20);

            std::vector<uint8_t> out(768);
            t.Equals(ipu.takeOutput(out.data(), out.size()), static_cast<size_t>(768), "an intra macroblock should be output");
            t.Equals(out[0] | (out[1] << 8), 128, "a reset DC predictor reconstructs mid-grey luma");
            t.Equals(out[767 - 1] | (out[767] << 8), 128, "chroma should also be mid-grey");
        });

        tc.Run("IPU IDEC decodes an intra macroblock into RGB32 for fromIPU DMA", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            // One intra macroblock with zero DC differentials and immediate end-of-block, then a start code.
            std::vector<uint8_t> stream;
            uint32_t accumulator = 0u;
            uint32_t bits = 0u;
            auto put = [&](uint32_t value, uint32_t count)
            {
                for (uint32_t i = count; i-- > 0u;)
                {
                    accumulator = (accumulator << 1u) | ((value >> i) & 1u);
                    if (++bits == 8u)
                    {
                        stream.push_back(static_cast<uint8_t>(accumulator));
                        accumulator = 0u;
                        bits = 0u;
                    }
                }
            };
            put(1u, 1u); // macroblock_type: intra
            for (int block = 0; block < 4; ++block)
            {
                put(0x4u, 3u); // luma dct_dc_size 0
                put(0x2u, 2u); // end of block (table B.14)
            }
            for (int block = 0; block < 2; ++block)
            {
                put(0x0u, 2u); // chroma dct_dc_size 0
                put(0x2u, 2u);
            }
            while (bits != 0u)
                put(0u, 1u);
            for (uint8_t byte : {0x00, 0x00, 0x01, 0xB0})
                put(byte, 8u);
            while (stream.size() % 16u != 0u)
                stream.push_back(0u);

            constexpr uint32_t kToIpu = 0x1000B400u;
            constexpr uint32_t kFromIpu = 0x1000B000u;
            constexpr uint32_t kSrc = 0x00030000u;
            constexpr uint32_t kDst = 0x00040000u;
            uint8_t *rdram = mem.getRDRAM();
            std::memcpy(rdram + kSrc, stream.data(), stream.size());
            std::memset(rdram + kDst, 0xEE, 1024u + 16u);

            mem.writeIORegister(kToIpu + 0x10u, kSrc);
            mem.writeIORegister(kToIpu + 0x20u, static_cast<uint32_t>(stream.size() / 16u));
            mem.writeIORegister(kToIpu + 0x00u, 0x101u);
            // Mana Khemia arms fromIPU for the whole picture, starts IDEC, then re-arms it per chunk
            // before the (slow, on hardware) IPU has produced anything; the re-arm must win.
            mem.writeIORegister(kFromIpu + 0x10u, kDst + 0x2000u);
            mem.writeIORegister(kFromIpu + 0x20u, 128u);
            mem.writeIORegister(kFromIpu + 0x00u, 0x100u);
            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x10010000u); // IDEC, QSC=1, RGB32
            mem.writeIORegister(kFromIpu + 0x10u, kDst);
            mem.writeIORegister(kFromIpu + 0x20u, 64u);
            mem.writeIORegister(kFromIpu + 0x00u, 0x100u);
            t.IsTrue((mem.readIORegister(kFromIpu) & 0x100u) != 0u, "fromIPU should wait while the IPU is still decoding");
            mem.advanceEeTimers(Ps2Ipu::kEeCyclesPerMacroblock);
            const uint32_t ctrl = mem.readIORegister(Ps2Ipu::kRegCtrl);
            t.Equals(ctrl & (1u << 14), 0u, "IDEC should not report a decode error");
            t.IsTrue((ctrl & (1u << 15)) != 0u, "IDEC should stop at the start code");
            t.IsTrue((mem.readIORegister(kFromIpu) & 0x100u) == 0u, "fromIPU should complete with one macroblock");

            bool uniform = true;
            for (uint32_t i = 0; i < 256u; ++i)
            {
                const uint8_t *pixel = rdram + kDst + i * 4u;
                if (pixel[0] != 130u || pixel[1] != 130u || pixel[2] != 130u || pixel[3] != 0x80u)
                    uniform = false;
            }
            t.IsTrue(uniform, "a flat DC-only macroblock should convert to uniform mid gray with alpha 0x80");
            t.Equals(rdram[kDst + 1024u], static_cast<uint8_t>(0xEEu), "fromIPU must not write past its QWC");
            t.Equals(rdram[kDst + 0x2000u], static_cast<uint8_t>(0u), "the superseded fromIPU request must not receive output");

            mem.writeIORegister(Ps2Ipu::kRegCmd, 0x40000000u); // FDEC
            t.Equals(mem.readIORegister(Ps2Ipu::kRegCmd), 0x000001B0u, "IDEC should leave the start code unconsumed");
        });

        tc.Run("native GIF image upload reads SPR-flagged ref payloads from scratchpad", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());

            constexpr uint32_t kChain = 0x00028000u;
            constexpr uint32_t kSprOffset = 0x1800u;
            uint8_t *rdram = mem.getRDRAM();
            uint8_t *scratch = mem.getScratchpad();
            for (uint32_t i = 0; i < 16u; ++i)
                scratch[kSprOffset + i] = static_cast<uint8_t>(0x60u + i);
            std::memset(rdram + kSprOffset, 0, 16u); // what a plain RAM read would see

            uint32_t chain = kChain;
            chain = writeTextureUploadSetup(rdram, chain, 0u, GS_PSM_CT32);
            chain = writeTextureImageRef(rdram, chain, 1u, 0u);
            // Sofdec stages converted movie macroblocks in scratchpad and refs them with the SPR flag.
            const uint64_t refTag = 1ull | (3ull << 28) | (static_cast<uint64_t>(0x80000000u | kSprOffset) << 32);
            std::memcpy(rdram + chain - 16u, &refTag, sizeof(refTag));
            writeDmaTag(rdram, chain, makeDmaTag(0u, 7u, 0u, false)); // END.

            t.IsTrue(mem.tryProcessNativeGifImageUploadChain(gs, kChain, 0x105u), "the chain should use the native upload path");
            const uint32_t dstOff = GSPSMCT32::addrPSMCT32(0u, 1u, 0u, 0u);
            t.Equals(mem.getGSVRAM()[dstOff], static_cast<uint8_t>(0x60u), "pixels should come from scratchpad, not RDRAM");
        });

        tc.Run("native GIF image upload recognizes canonical load-image chain", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kDStat = 0x1000E010u;
            constexpr uint32_t kChain = 0x00028000u;
            constexpr uint32_t kPixels = 0x00029000u;
            constexpr uint32_t kQwc = 1u;

            uint8_t *rdram = mem.getRDRAM();
            for (uint32_t i = 0; i < kQwc * 16u; ++i)
            {
                rdram[kPixels + i] = static_cast<uint8_t>(0x40u + i);
            }

            uint32_t chain = kChain;
            chain = writeTextureUploadSetup(rdram, chain, 0u, GS_PSM_CT32);
            chain = writeTextureImageRef(rdram, chain, kQwc, kPixels);
            writeDmaTag(rdram, chain, makeDmaTag(0u, 7u, 0u, false)); // END.

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kChain), "write GIF TADR should succeed");
            t.IsTrue(mem.tryProcessNativeGifImageUploadChain(gs, kChain, 0x105u),
                     "canonical load-image chain should use the native upload path");

            t.Equals(gs.nativeImageUploadCount(), 1ull, "native GIF DMA chain should upload through GS fast path");
            t.Equals(mem.gifCopyCount(), 1ull, "native GIF DMA chain should still count as a GIF DMA copy");
            t.IsTrue((mem.readIORegister(kDStat) & (1u << 2u)) != 0u,
                     "native GIF DMA chain should raise D_STAT GIF completion");
            t.Equals(mem.readIORegister(kGifCh + 0x20u), 0u, "native GIF DMA chain should clear GIF QWC");
            t.Equals(mem.readIORegister(kGifCh + 0x00u) & 0x100u, 0u,
                     "native GIF DMA chain should clear GIF STR");
            t.Equals(mem.readIORegister(kGifCh + 0x00u) & 0x70000000u, 0x70000000u,
                     "native GIF DMA chain should latch the terminal END tag id");

            bool pixelsOk = true;
            for (uint32_t x = 0; x < 4u && pixelsOk; ++x)
            {
                const uint32_t dstOff = GSPSMCT32::addrPSMCT32(0u, 1u, x, 0u);
                const uint32_t srcOff = kPixels + x * 4u;
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (mem.getGSVRAM()[dstOff + c] != rdram[srcOff + c])
                    {
                        pixelsOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(pixelsOk, "native GIF DMA chain should upload image payload into GS VRAM");
        });

        tc.Run("native GIF packed chain matches generic packed primitive packet", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS nativeGs;
            nativeGs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());

            GSRegisters genericRegs{};
            std::vector<uint8_t> genericVram(PS2_GS_VRAM_SIZE, 0u);
            GS genericGs;
            genericGs.init(genericVram.data(), static_cast<uint32_t>(genericVram.size()), &genericRegs);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(4u, GIF_FMT_PACKED, 1u, false));
            appendU64(packet, 0x0Eull);
            appendU64(packet, makeGsFrame(0u, 1u, GS_PSM_CT32));
            appendU64(packet, GS_REG_FRAME_1);
            appendU64(packet, makeGsScissor(0u, 7u, 0u, 7u));
            appendU64(packet, GS_REG_SCISSOR_1);
            appendU64(packet, 1ull << 17u); // ZTST always.
            appendU64(packet, GS_REG_TEST_1);
            appendU64(packet, 1ull << 32u); // Mask Z writes so the test framebuffer remains visible.
            appendU64(packet, GS_REG_ZBUF_1);

            constexpr uint16_t kSpritePrim = static_cast<uint16_t>(GS_PRIM_SPRITE);
            appendU64(packet, makeGifTagPrim(2u, kSpritePrim, GIF_FMT_PACKED, 3u, true, true));
            appendU64(packet, static_cast<uint64_t>(GS_REG_UV) |
                                  (static_cast<uint64_t>(GS_REG_RGBAQ) << 4u) |
                                  (static_cast<uint64_t>(GS_REG_XYZF2) << 8u));
            appendPackedUv(packet, 0u, 0u);
            appendPackedRgbaq(packet, 0x20u, 0x40u, 0x80u, 0x80u);
            appendPackedXyzf2(packet, 0u, 0u, 0u);
            appendPackedUv(packet, 0u, 0u);
            appendPackedRgbaq(packet, 0xE0u, 0x30u, 0x10u, 0x80u);
            appendPackedXyzf2(packet, 64u, 64u, 0u);

            genericGs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kDStat = 0x1000E010u;
            constexpr uint32_t kScratchTag = 0xF0000000u;
            uint8_t *scratch = mem.getScratchpad();
            writeDmaTag(scratch, 0u, makeDmaTag(static_cast<uint16_t>(packet.size() / 16u), 7u, 0u, false));
            std::memcpy(scratch + 16u, packet.data(), packet.size());

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kScratchTag), "write GIF TADR scratchpad alias should succeed");
            t.IsTrue(mem.tryProcessNativeGifPackedChain(nativeGs, kScratchTag, 0x105u),
                     "packed primitive chain should use the native packed GIF path");

            t.Equals(nativeGs.nativePackedGIFPacketCount(), 1ull, "native packed GIF packet counter should increment");
            t.Equals(mem.gifCopyCount(), 1ull, "native packed GIF chain should still count as a GIF DMA copy");
            t.IsTrue((mem.readIORegister(kDStat) & (1u << 2u)) != 0u,
                     "native packed GIF chain should raise D_STAT GIF completion");
            t.Equals(mem.readIORegister(kGifCh + 0x20u), 0u, "native packed GIF chain should clear GIF QWC");
            t.Equals(mem.readIORegister(kGifCh + 0x00u) & 0x100u, 0u,
                     "native packed GIF chain should clear GIF STR");

            const uint32_t nativePixel = nativeGs.ReadVram(GS_PSM_CT32, 0u, 1u, 1u, 1u);
            const uint32_t genericPixel = genericGs.ReadVram(GS_PSM_CT32, 0u, 1u, 1u, 1u);
            t.IsTrue(genericPixel != 0u, "generic packed primitive packet should draw a test pixel");
            t.Equals(nativePixel, genericPixel, "native packed GIF chain should match generic GS packet output");
        });

        tc.Run("GIF DMA chain REF keeps CT32 image data after paletted upload", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            std::vector<uint8_t> capturedGifPacket;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                capturedGifPacket.assign(data, data + sizeBytes);
                gs.processGIFPacket(data, sizeBytes);
            });

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kChain = 0x00028000u;
            constexpr uint32_t kT4Data = 0x00029000u;
            constexpr uint32_t kCt32Data = 0x0002A000u;
            constexpr uint32_t kT4Dbp = 0u;
            constexpr uint32_t kCt32Dbp = 32u;
            constexpr uint32_t kWidth = 16u;
            constexpr uint32_t kHeight = 16u;
            constexpr uint32_t kT4Bytes = kWidth * kHeight / 2u;
            constexpr uint32_t kCt32Bytes = kWidth * kHeight * 4u;

            uint8_t *rdram = mem.getRDRAM();
            uint32_t pixel = 0u;
            for (uint32_t i = 0; i < kT4Bytes; ++i)
            {
                const uint8_t lo = static_cast<uint8_t>(pixel & 0xFu);
                const uint8_t hi = static_cast<uint8_t>((pixel + 1u) & 0xFu);
                rdram[kT4Data + i] = static_cast<uint8_t>(lo | (hi << 4));
                pixel += 2u;
                if (pixel > 0xEu)
                {
                    pixel -= 0xEu;
                }
            }

            uint32_t color = 0u;
            for (uint32_t i = 0; i < kCt32Bytes; i += 4u)
            {
                rdram[kCt32Data + i + 0u] = static_cast<uint8_t>((color >> 0) & 0xFFu);
                rdram[kCt32Data + i + 1u] = static_cast<uint8_t>((color >> 8) & 0xFFu);
                rdram[kCt32Data + i + 2u] = static_cast<uint8_t>((color >> 16) & 0xFFu);
                rdram[kCt32Data + i + 3u] = 0x80u;
                color += 0xF1u;
                if (color >= 0xFFFFFFu)
                {
                    color = 0u;
                }
            }

            uint32_t chain = kChain;
            chain = writeTextureUploadSetup(rdram, chain, kT4Dbp, GS_PSM_T4HL);
            chain = writeTextureImageRef(rdram, chain, kT4Bytes / 16u, kT4Data);
            chain = writeTextureUploadSetup(rdram, chain, kCt32Dbp, GS_PSM_CT32);
            chain = writeTextureImageRef(rdram, chain, kCt32Bytes / 16u, kCt32Data);
            writeDmaTag(rdram, chain, makeDmaTag(0u, 7u, 0u, false)); // END.

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kChain), "write GIF TADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write GIF CHCR STR|CHAIN should succeed");

            mem.processPendingTransfers();

            constexpr uint32_t kCt32PayloadOffset = 5u * 16u + 16u + kT4Bytes + 5u * 16u + 16u;
            t.IsTrue(capturedGifPacket.size() >= kCt32PayloadOffset + kCt32Bytes,
                     "flattened GIF chain should contain the full CT32 REF payload");
            bool ct32PayloadOk = capturedGifPacket.size() >= kCt32PayloadOffset + kCt32Bytes;
            for (uint32_t i = 0; i < kCt32Bytes && ct32PayloadOk; ++i)
            {
                if (capturedGifPacket[kCt32PayloadOffset + i] != rdram[kCt32Data + i])
                {
                    ct32PayloadOk = false;
                    break;
                }
            }
            t.IsTrue(ct32PayloadOk, "flattened GIF chain should preserve CT32 REF bytes after the T4 REF payload");

            const uint32_t row1Off = GSPSMCT32::addrPSMCT32(kCt32Dbp, 1u, 0u, 1u);
            uint32_t actualRow1X0 = 0u;
            uint32_t expectedRow1X0 = 0u;
            std::memcpy(&actualRow1X0, mem.getGSVRAM() + row1Off, sizeof(actualRow1X0));
            std::memcpy(&expectedRow1X0, rdram + kCt32Data + kWidth * 4u, sizeof(expectedRow1X0));
            t.Equals(actualRow1X0, expectedRow1X0, "CT32 row 1 must come from CT32 data, not the previous T4 REF payload");

            bool ct32Ok = true;
            for (uint32_t y = 0; y < kHeight && ct32Ok; ++y)
            {
                for (uint32_t x = 0; x < kWidth && ct32Ok; ++x)
                {
                    const uint32_t dstOff = GSPSMCT32::addrPSMCT32(kCt32Dbp, 1u, x, y);
                    const uint32_t srcOff = kCt32Data + ((y * kWidth + x) * 4u);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (mem.getGSVRAM()[dstOff + c] != rdram[srcOff + c])
                        {
                            ct32Ok = false;
                            break;
                        }
                    }
                }
            }
            t.IsTrue(ct32Ok, "all CT32 pixels should survive a preceding paletted upload in the same GIF DMA chain");
        });

        tc.Run("GIF DMA chain uploads CT24 column strips from per-macroblock REF tags", [](TestCase &t)
        {
            // Movie players upload a frame as 16-pixel-wide CT24 strips: one setup CNT that ends in the IMAGE
            // GIFtag, then one REF per 16x16 macroblock (768 bytes = 48 qwords), strips side by side via DSAX.
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
                                     { gs.processGIFPacket(data, sizeBytes); });

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kChain = 0x00030000u;
            constexpr uint32_t kData = 0x00040000u;
            constexpr uint32_t kStrips = 3u;
            constexpr uint32_t kBlocksPerStrip = 2u;
            constexpr uint32_t kBlockBytes = 16u * 16u * 3u;
            constexpr uint32_t kDbp = 0u;
            constexpr uint32_t kDbw = 10u;

            uint8_t *rdram = mem.getRDRAM();
            for (uint32_t i = 0; i < kStrips * kBlocksPerStrip * kBlockBytes; ++i)
                rdram[kData + i] = static_cast<uint8_t>((i * 7u) ^ (i >> 8u));

            uint32_t chain = kChain;
            for (uint32_t strip = 0; strip < kStrips; ++strip)
            {
                writeDmaTag(rdram, chain, makeDmaTag(6u, 1u, 0u, false)); // CNT: setup + IMAGE GIFtag.
                chain += 16u;
                writeU64(rdram, chain + 0u, makeGifTag(4u, GIF_FMT_PACKED, 1u, false));
                writeU64(rdram, chain + 8u, 0x0Eull);
                chain += 16u;
                chain = writeGifAd(rdram, chain, makeBitbltbuf(kDbp, kDbw, GS_PSM_CT24), GS_REG_BITBLTBUF);
                chain = writeGifAd(rdram, chain, static_cast<uint64_t>(strip * 16u) << 32, GS_REG_TRXPOS);
                chain = writeGifAd(rdram, chain, 16ull | (static_cast<uint64_t>(16u * kBlocksPerStrip) << 32), GS_REG_TRXREG);
                chain = writeGifAd(rdram, chain, 0ull, GS_REG_TRXDIR);
                writeU64(rdram, chain + 0u, makeGifTag(static_cast<uint16_t>(kBlocksPerStrip * kBlockBytes / 16u), GIF_FMT_IMAGE, 0u, true));
                writeU64(rdram, chain + 8u, 0ull);
                chain += 16u;
                for (uint32_t block = 0; block < kBlocksPerStrip; ++block)
                {
                    const uint32_t src = kData + (block * kStrips + strip) * kBlockBytes; // raster macroblock order
                    writeDmaTag(rdram, chain, makeDmaTag(static_cast<uint16_t>(kBlockBytes / 16u), 3u, src, false));
                    chain += 16u;
                }
            }
            writeDmaTag(rdram, chain, makeDmaTag(0u, 7u, 0u, false)); // END.

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kChain), "write GIF TADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write GIF CHCR STR|CHAIN should succeed");
            mem.processPendingTransfers();

            bool ok = true;
            for (uint32_t y = 0; y < 16u * kBlocksPerStrip && ok; ++y)
            {
                for (uint32_t x = 0; x < 16u * kStrips && ok; ++x)
                {
                    const uint32_t block = (y / 16u) * kStrips + (x / 16u);
                    const uint32_t src = kData + block * kBlockBytes + ((y % 16u) * 16u + (x % 16u)) * 3u;
                    const uint32_t dst = GSPSMCT32::addrPSMCT32(kDbp, kDbw, x, y);
                    for (uint32_t c = 0; c < 3u; ++c)
                    {
                        if (mem.getGSVRAM()[dst + c] != rdram[src + c])
                        {
                            ok = false;
                            t.IsTrue(false, "CT24 strip pixel mismatch at x=" + std::to_string(x) + " y=" + std::to_string(y));
                            break;
                        }
                    }
                }
            }
            t.IsTrue(ok, "every strip should land at its own DSAX with its own macroblocks");
        });

        tc.Run("VIF1 DMA DIRECT forwards payload to GIF callback and clears channel", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kSrc = 0x00024000u;
            constexpr uint32_t kQwc = 2u; // 32 bytes total transport

            uint8_t *rdram = mem.getRDRAM();
            std::memset(rdram + kSrc, 0, kQwc * 16u);

            // DIRECT 1 QW.
            const uint32_t cmd = makeVifCmd(0x50u, 0u, 1u);
            std::memcpy(rdram + kSrc, &cmd, sizeof(cmd));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                rdram[kSrc + 4u + i] = static_cast<uint8_t>((0x11u + i) & 0xFFu);
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x10u, kSrc), "write VIF1 MADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x20u, kQwc), "write VIF1 QWC should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x100u), "write VIF1 CHCR STR should succeed");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "VIF1 DIRECT should emit one GIF packet");
            t.Equals(captured[0].size(), static_cast<size_t>(16u), "VIF1 DIRECT packet should be 1 QW");
            bool contentOk = true;
            for (uint32_t i = 0; i < 16u; ++i)
            {
                if (captured[0][i] != static_cast<uint8_t>((0x11u + i) & 0xFFu))
                {
                    contentOk = false;
                    break;
                }
            }
            t.IsTrue(contentOk, "VIF1 DIRECT packet bytes should match payload");
            t.IsTrue((mem.readIORegister(kVif1Ch + 0x00u) & 0x100u) == 0u, "VIF1 CHCR STR bit should be cleared after drain");
            t.Equals(mem.readIORegister(kVif1Ch + 0x20u), 0u, "VIF1 QWC should be cleared after drain");
        });

        tc.Run("VIF1 DMA chain preserves compact tag high bytes for DIRECT packets", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kTag = 0x00025000u;

            uint8_t *rdram = mem.getRDRAM();
            std::memset(rdram + kTag, 0, 32u);

            const uint64_t endTag = makeDmaTag(1u, 7u, 0u, false);
            std::memcpy(rdram + kTag, &endTag, sizeof(endTag));

            // Compact VIF1 packet helpers place the DIRECT command in the tag's upper 64 bits.
            const uint32_t directCmd = makeVifCmd(0x50u, 0u, 1u);
            std::memcpy(rdram + kTag + 12u, &directCmd, sizeof(directCmd));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                rdram[kTag + 16u + i] = static_cast<uint8_t>(0x70u + i);
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x30u, kTag), "write VIF1 TADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x144u),
                     "write VIF1 CHCR STR|CHAIN|TTE should succeed");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "compact VIF1 chain should emit one GIF packet");
            t.Equals(captured[0].size(), static_cast<size_t>(16u), "compact VIF1 DIRECT packet should be 1 QW");

            bool payloadOk = true;
            for (uint32_t i = 0; i < 16u; ++i)
            {
                if (captured[0][i] != static_cast<uint8_t>(0x70u + i))
                {
                    payloadOk = false;
                    break;
                }
            }
            t.IsTrue(payloadOk, "compact VIF1 chain payload should reach the GIF callback");
            t.IsTrue((mem.readIORegister(kVif1Ch + 0x00u) & 0x100u) == 0u,
                     "compact VIF1 chain should clear the STR bit after drain");
        });

        tc.Run("VIF1 DMA chain preserves compact tag high bytes when qwc is zero", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kTag = 0x00025100u;

            uint8_t *rdram = mem.getRDRAM();
            std::memset(rdram + kTag, 0, 16u);

            const uint64_t endTag = makeDmaTag(0u, 7u, 0u, false);
            std::memcpy(rdram + kTag, &endTag, sizeof(endTag));

            const uint32_t itopCmd = makeVifCmd(0x04u, 0u, 0x44u);
            std::memcpy(rdram + kTag + 12u, &itopCmd, sizeof(itopCmd));

            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x30u, kTag), "write VIF1 TADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x144u),
                     "write VIF1 CHCR STR|CHAIN|TTE should succeed");

            mem.processPendingTransfers();

            t.Equals(mem.vif1_regs.itops, 0x44u,
                     "qwc-zero compact VIF1 chain should still process high-half VIFcodes");
            t.IsTrue((mem.readIORegister(kVif1Ch + 0x00u) & 0x100u) == 0u,
                     "qwc-zero compact VIF1 chain should clear the STR bit after drain");
        });

        tc.Run("VIF1 DMA chain transfers REF tag high bytes when TTE is enabled", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kTag0 = 0x00025200u;
            constexpr uint32_t kTag1 = kTag0 + 0x10u;
            constexpr uint32_t kRefPayload = 0x00025300u;

            uint8_t *rdram = mem.getRDRAM();
            writeDmaTag(rdram, kTag0, makeDmaTag(1u, 3u, kRefPayload, false)); // REF
            writeDmaTag(rdram, kTag1, makeDmaTag(0u, 7u, 0u, false));         // END

            // With CHCR.TTE set, both VIFcodes stored in every DMAtag's upper half
            // precede that tag's payload, including tags whose payload is referenced.
            const uint32_t directCmd = makeVifCmd(0x50u, 0u, 1u);
            std::memcpy(rdram + kTag0 + 12u, &directCmd, sizeof(directCmd));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                rdram[kRefPayload + i] = static_cast<uint8_t>(0xA0u + i);
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x30u, kTag0), "write VIF1 TADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x144u),
                     "write VIF1 CHCR STR|CHAIN|TTE should succeed");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u),
                     "REF tag high-half DIRECT should emit one GIF packet");
            if (!captured.empty())
            {
                t.Equals(captured[0].size(), static_cast<size_t>(16u),
                         "REF tag high-half DIRECT packet should be 1 QW");

                bool payloadOk = true;
                for (uint32_t i = 0; i < 16u; ++i)
                {
                    if (captured[0][i] != static_cast<uint8_t>(0xA0u + i))
                    {
                        payloadOk = false;
                        break;
                    }
                }
                t.IsTrue(payloadOk, "REF payload should reach the GIF callback without VIF desynchronization");
            }
        });

        tc.Run("VIF1 DMA chain ignores tag high bytes when TTE is disabled", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kTag = 0x00025400u;

            uint8_t *rdram = mem.getRDRAM();
            writeDmaTag(rdram, kTag, makeDmaTag(0u, 7u, 0u, false)); // END
            const uint32_t itopCmd = makeVifCmd(0x04u, 0u, 0x55u);
            std::memcpy(rdram + kTag + 12u, &itopCmd, sizeof(itopCmd));

            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x30u, kTag), "write VIF1 TADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x104u),
                     "write VIF1 CHCR STR|CHAIN without TTE should succeed");

            mem.processPendingTransfers();

            t.Equals(mem.vif1_regs.itops, 0u,
                     "tag high-half VIFcodes must stay hidden when CHCR.TTE is clear");
        });

        tc.Run("VIF1 packet builders store chain qwc on terminate", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kStateAddr = 0x00027000u;
            constexpr uint32_t kBaseAddr = 0x00027100u;

            uint8_t *rdram = mem.getRDRAM();
            std::memset(rdram + kStateAddr, 0, 0x200u);

            R5900Context ctx{};
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, kBaseAddr);
            ps2_stubs::sceVif1PkInit(rdram, &ctx, nullptr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceVif1PkCnt(rdram, &ctx, nullptr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceVif1PkOpenDirectCode(rdram, &ctx, nullptr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, 4u); // reserve one qword of DIRECT payload
            ps2_stubs::sceVif1PkReserve(rdram, &ctx, nullptr);
            const uint32_t payloadAddr = ::getRegU32(&ctx, 2);
            for (uint32_t i = 0; i < 16u; ++i)
            {
                rdram[payloadAddr + i] = static_cast<uint8_t>(0x30u + i);
            }

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkCloseDirectCode(rdram, &ctx, nullptr);

            uint32_t dmaTagWord = 0u;
            std::memcpy(&dmaTagWord, rdram + kBaseAddr, sizeof(dmaTagWord));
            t.Equals(dmaTagWord & 0xFFFFu, 0u, "open CNT qwc stays 0 until terminate");

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkTerminate(rdram, &ctx, nullptr);

            std::memcpy(&dmaTagWord, rdram + kBaseAddr, sizeof(dmaTagWord));
            t.Equals(dmaTagWord & 0xFFFFu, 1u, "terminate addu stores one qword of DIRECT payload");
            t.Equals(dmaTagWord & 0xFFFF0000u, 0x10000000u, "terminate addu keeps the CNT id");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x30u, kBaseAddr), "write VIF1 TADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x144u),
                     "write VIF1 CHCR STR|CHAIN|TTE should succeed");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "live VIF1 packet should emit one GIF packet");
            if (!captured.empty())
            {
                t.Equals(captured[0].size(), static_cast<size_t>(16u), "live VIF1 packet should emit one qword");

                bool payloadOk = true;
                for (uint32_t i = 0; i < 16u; ++i)
                {
                    if (captured[0][i] != static_cast<uint8_t>(0x30u + i))
                    {
                        payloadOk = false;
                        break;
                    }
                }
                t.IsTrue(payloadOk, "live VIF1 packet payload should reach the GIF callback");
            }
        });

        tc.Run("stub AddGsAD plus a game-side ADD close stores qwc once", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            uint8_t *rdram = mem.getRDRAM();

            constexpr uint32_t kVifState = 0x00028000u;
            constexpr uint32_t kVifBase = 0x00028100u;
            plantOpenCntPacket(rdram, kVifState, kVifBase, 20u);

            R5900Context ctx{};
            setRegU32(ctx, 4, kVifState);
            setRegU32(ctx, 5, 0x3Fu);
            ps2_stubs::sceVif1PkAddGsAD(rdram, &ctx, nullptr);
            t.Equals(readU32(rdram, kVifBase), 0x10000000u, "VIF AddGsAD must not write the DMA tag");

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kVifState);
            ps2_stubs::sceVif1PkCloseGifTag(rdram, &ctx, nullptr);
            t.Equals(readU32(rdram, kVifBase), 0x10000000u, "VIF CloseGifTag must not write the DMA tag");

            closeOpenDmaTagLikeGame(rdram, kVifState);
            t.Equals(readU32(rdram, kVifBase), 0x10000002u, "game ADD after one VIF A+D stores qwc 2");
            t.Equals(readU32(rdram, kVifBase + 0x10u), 0x00008001u, "VIF giftag nloop is 1");
            t.Equals(readU32(rdram, kVifBase + 0x14u), 0x10000000u, "VIF giftag keeps nreg and EOP");

            constexpr uint32_t kGifState = 0x00028200u;
            constexpr uint32_t kGifBase = 0x00028300u;
            plantOpenCntPacket(rdram, kGifState, kGifBase, 12u);
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                std::memset(&ctx, 0, sizeof(ctx));
                setRegU32(ctx, 4, kGifState);
                setRegU32(ctx, 5, 0x3Fu);
                ps2_stubs::sceGifPkAddGsAD(rdram, &ctx, nullptr);
            }
            t.Equals(readU32(rdram, kGifBase), 0x10000000u, "GIF AddGsAD must not write the DMA tag");

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kGifState);
            ps2_stubs::sceGifPkCloseGifTag(rdram, &ctx, nullptr);
            t.Equals(readU32(rdram, kGifBase), 0x10000000u, "GIF CloseGifTag must not write the DMA tag");

            closeOpenDmaTagLikeGame(rdram, kGifState);
            t.Equals(readU32(rdram, kGifBase), 0x10000005u, "game ADD after four GIF A+D stores qwc 5");
            t.Equals(readU32(rdram, kGifBase + 0x10u), 0x00008004u, "GIF giftag nloop is 4");
            t.Equals(readU32(rdram, kGifBase + 0x14u), 0x10000000u, "GIF giftag keeps nreg and EOP");

            constexpr uint32_t kTermState = 0x00028400u;
            constexpr uint32_t kTermBase = 0x00028500u;
            plantOpenCntPacket(rdram, kTermState, kTermBase, 20u);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kTermState);
            setRegU32(ctx, 5, 0x3Fu);
            ps2_stubs::sceVif1PkAddGsAD(rdram, &ctx, nullptr);
            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kTermState);
            ps2_stubs::sceVif1PkCloseGifTag(rdram, &ctx, nullptr);
            t.Equals(readU32(rdram, kTermBase), 0x10000000u, "stubs leave qwc 0 for the stubbed terminate");

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kTermState);
            ps2_stubs::sceVif1PkTerminate(rdram, &ctx, nullptr);
            t.Equals(readU32(rdram, kTermBase), 0x10000002u, "stub terminate stores qwc 2 once");
            t.Equals(::getRegU32(&ctx, 2), kTermBase + 0x30u, "stub terminate returns cur");
            t.Equals(readU32(rdram, kTermState + 8u), 0u, "stub terminate clears the open-tag pointer");

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kTermState);
            ps2_stubs::sceVif1PkTerminate(rdram, &ctx, nullptr);
            t.Equals(readU32(rdram, kTermBase), 0x10000002u, "a second terminate does not add again");
        });

        tc.Run("VIF1 Cnt closed before data keeps qwc at zero", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            uint8_t *rdram = mem.getRDRAM();

            constexpr uint32_t kStateAddr = 0x00028600u;
            constexpr uint32_t kBaseAddr = 0x00028700u;
            std::memset(rdram + kStateAddr, 0, 0x200u);

            R5900Context ctx{};
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, kBaseAddr);
            ps2_stubs::sceVif1PkInit(rdram, &ctx, nullptr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceVif1PkCnt(rdram, &ctx, nullptr);

            t.Equals(readU32(rdram, kStateAddr), kBaseAddr + 8u, "VIF Cnt leaves cur 8 bytes past the tag");
            t.Equals(readU32(rdram, kStateAddr + 8u), kBaseAddr, "VIF Cnt points pk+8 at the tag");
            t.Equals(readU32(rdram, kBaseAddr), 0x10000000u, "VIF Cnt opens CNT with qwc 0");

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkTerminate(rdram, &ctx, nullptr);

            t.Equals(readU32(rdram, kBaseAddr), 0x10000000u,
                     "pad to the next qword makes the addu 0, not a wrap to 0x0FFFFFFF");
            t.Equals(::getRegU32(&ctx, 2), kBaseAddr + 16u, "terminate returns the padded cur");
            t.Equals(readU32(rdram, kStateAddr + 8u), 0u, "terminate clears pk+8");

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkTerminate(rdram, &ctx, nullptr);
            t.Equals(readU32(rdram, kBaseAddr), 0x10000000u, "a second terminate leaves the closed tag");
        });

        tc.Run("terminate addu wraps an empty open tag to 0x0FFFFFFF", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            uint8_t *rdram = mem.getRDRAM();

            constexpr uint32_t kStateAddr = 0x00028800u;
            constexpr uint32_t kBaseAddr = 0x00028900u;
            std::memset(rdram + kStateAddr, 0, 32u);
            std::memset(rdram + kBaseAddr, 0, 16u);
            writeU32(rdram, kStateAddr, kBaseAddr);
            writeU32(rdram, kStateAddr + 4u, kBaseAddr);
            writeU32(rdram, kStateAddr + 8u, kBaseAddr);
            writeU32(rdram, kBaseAddr, 0x10000000u);

            R5900Context ctx{};
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkTerminate(rdram, &ctx, nullptr);

            t.Equals(readU32(rdram, kBaseAddr), 0x0FFFFFFFu,
                     "cur still on the tag addu's -1 through the whole word");
            t.Equals(readU32(rdram, kStateAddr + 8u), 0u, "the wrap close still clears pk+8");

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkTerminate(rdram, &ctx, nullptr);
            t.Equals(readU32(rdram, kBaseAddr), 0x0FFFFFFFu, "a second terminate does not add again");
        });

        tc.Run("terminate addu adds to a preloaded qwc", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            uint8_t *rdram = mem.getRDRAM();

            constexpr uint32_t kStateAddr = 0x00028A00u;
            constexpr uint32_t kBaseAddr = 0x00028B00u;
            plantOpenCntPacket(rdram, kStateAddr, kBaseAddr, 20u, 0x10000003u);

            R5900Context ctx{};
            setRegU32(ctx, 4, kStateAddr);
            ps2_stubs::sceVif1PkTerminate(rdram, &ctx, nullptr);

            t.Equals(readU32(rdram, kBaseAddr), 0x10000004u,
                     "one qword past the tag adds 1 to the preloaded low half");
        });

        tc.Run("VIF1 DMA chain latches terminal tag bits in CHCR", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kTag0 = 0x00027400u;
            constexpr uint32_t kTag1 = kTag0 + 0x20u;

            uint8_t *rdram = mem.getRDRAM();
            writeDmaTag(rdram, kTag0, makeDmaTag(1u, 1u, 0u, false)); // CNT
            std::memset(rdram + kTag0 + 0x10u, 0, 0x10u);
            writeDmaTag(rdram, kTag1, makeDmaTag(0u, 7u, 0u, false)); // END

            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x30u, kTag0), "write VIF1 TADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x185u), "write VIF1 CHCR chain start should succeed");

            mem.processPendingTransfers();

            const uint32_t chcr = mem.readIORegister(kVif1Ch + 0x00u);
            t.Equals(chcr & 0x100u, 0u, "VIF1 STR should clear after DMA chain drain");
            t.Equals(chcr & 0x70000000u, 0x70000000u, "VIF1 CHCR should expose the terminal END tag id");
            t.IsTrue((mem.readIORegister(0x1000E010u) & 0x2u) != 0u, "VIF1 DMA completion should raise D_STAT channel bit");
        });

        tc.Run("GIF DMA chain CALL sources payload from TADR+16", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kTag0 = 0x00026000u;
            constexpr uint32_t kTag1 = 0x00026100u;

            uint8_t *rdram = mem.getRDRAM();

            // CALL qwc=1 addr=kTag1
            writeDmaTag(rdram, kTag0, makeDmaTag(1u, 5u, kTag1, false));
            // END qwc=1
            writeDmaTag(rdram, kTag1, makeDmaTag(1u, 7u, 0u, false));

            for (uint32_t i = 0; i < 16u; ++i)
            {
                rdram[kTag0 + 16u + i] = static_cast<uint8_t>(0x40u + i); // CALL payload
                rdram[kTag1 + 16u + i] = static_cast<uint8_t>(0x80u + i); // END payload
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kTag0), "write TADR should succeed");
            // STR + CHAIN mode (MOD=1)
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write CHCR should succeed");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "chain CALL should emit one packet");
            t.Equals(captured[0].size(), static_cast<size_t>(32u), "CALL+END should emit two qwords");

            bool firstQwOk = true;
            bool secondQwOk = true;
            for (uint32_t i = 0; i < 16u; ++i)
            {
                if (captured[0][i] != static_cast<uint8_t>(0x40u + i))
                    firstQwOk = false;
                if (captured[0][16u + i] != static_cast<uint8_t>(0x80u + i))
                    secondQwOk = false;
            }
            t.IsTrue(firstQwOk, "CALL must transfer from TADR+16, not DMAtag ADDR");
            t.IsTrue(secondQwOk, "END payload should follow CALL payload");
        });

        tc.Run("GIF DMA chain RET transfers payload and resumes after CALL", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kTagCall = 0x00026200u;
            constexpr uint32_t kTagRet = 0x00026300u;
            constexpr uint32_t kTagEnd = 0x00026220u;

            uint8_t *rdram = mem.getRDRAM();

            // CALL qwc=1 -> jumps to RET tag
            writeDmaTag(rdram, kTagCall, makeDmaTag(1u, 5u, kTagRet, false));
            // RET qwc=1 -> should return to kTagEnd
            writeDmaTag(rdram, kTagRet, makeDmaTag(1u, 6u, 0u, false));
            // END qwc=1 after CALL payload
            writeDmaTag(rdram, kTagEnd, makeDmaTag(1u, 7u, 0u, false));

            for (uint32_t i = 0; i < 16u; ++i)
            {
                rdram[kTagCall + 16u + i] = static_cast<uint8_t>(0x11u + i); // CALL payload
                rdram[kTagRet + 16u + i] = static_cast<uint8_t>(0x22u + i);  // RET payload
                rdram[kTagEnd + 16u + i] = static_cast<uint8_t>(0x33u + i);  // END payload
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kGifCh + 0x30u, kTagCall), "write TADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x104u), "write CHCR should succeed");

            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "CALL/RET chain should emit one packet");
            t.Equals(captured[0].size(), static_cast<size_t>(48u), "CALL+RET+END should emit three qwords");

            bool q0 = true;
            bool q1 = true;
            bool q2 = true;
            for (uint32_t i = 0; i < 16u; ++i)
            {
                if (captured[0][i] != static_cast<uint8_t>(0x11u + i))
                    q0 = false;
                if (captured[0][16u + i] != static_cast<uint8_t>(0x22u + i))
                    q1 = false;
                if (captured[0][32u + i] != static_cast<uint8_t>(0x33u + i))
                    q2 = false;
            }
            t.IsTrue(q0, "CALL payload should be first");
            t.IsTrue(q1, "RET must still transfer its own payload");
            t.IsTrue(q2, "RET must resume after CALL payload and continue chain");
        });

        tc.Run("GIF DMA chain IRQ stops only when TIE is set", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kTag0 = 0x00026400u;
            constexpr uint32_t kTag1 = 0x00026410u;
            constexpr uint32_t kRefData = 0x00026500u;

            auto runChain = [&](uint32_t chcrValue, std::vector<uint8_t> &packetOut) -> bool
            {
                uint8_t *rdram = mem.getRDRAM();
                writeDmaTag(rdram, kTag0, makeDmaTag(1u, 3u, kRefData, true)); // REF + IRQ
                writeDmaTag(rdram, kTag1, makeDmaTag(1u, 7u, 0u, false));       // END
                for (uint32_t i = 0; i < 16u; ++i)
                {
                    rdram[kRefData + i] = static_cast<uint8_t>(0x55u + i);
                    rdram[kTag1 + 16u + i] = static_cast<uint8_t>(0x77u + i);
                }

                std::vector<std::vector<uint8_t>> captured;
                mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
                {
                    captured.emplace_back(data, data + sizeBytes);
                });

                if (!mem.writeIORegister(kGifCh + 0x30u, kTag0))
                    return false;
                if (!mem.writeIORegister(kGifCh + 0x00u, chcrValue))
                    return false;
                mem.processPendingTransfers();
                if (captured.empty())
                    return false;
                packetOut = captured[0];
                return true;
            };

            std::vector<uint8_t> packetNoTie;
            t.IsTrue(runChain(0x104u, packetNoTie), "chain run without TIE should succeed");
            t.Equals(packetNoTie.size(), static_cast<size_t>(32u), "IRQ tag should not stop chain when TIE is clear");

            std::vector<uint8_t> packetTie;
            // STR + CHAIN + TIE(bit7)
            t.IsTrue(runChain(0x184u, packetTie), "chain run with TIE should succeed");
            t.Equals(packetTie.size(), static_cast<size_t>(16u), "IRQ tag should stop chain when TIE is set");
        });

        tc.Run("DMAC D_STAT toggles masks and clears channel status on write-one", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kDStat = 0x1000E010u;
            constexpr uint32_t kGifMaskBit = (1u << 18); // channel 2 mask
            constexpr uint32_t kGifStatusBit = (1u << 2); // channel 2 status
            constexpr uint32_t kSummaryBit = (1u << 31);

            t.IsTrue(mem.writeIORegister(kDStat, kGifMaskBit), "D_STAT mask toggle write should succeed");
            t.IsTrue((mem.readIORegister(kDStat) & kGifMaskBit) != 0u, "first mask write should enable GIF mask bit");
            t.IsTrue(mem.writeIORegister(kDStat, kGifMaskBit), "D_STAT mask toggle write should succeed");
            t.IsTrue((mem.readIORegister(kDStat) & kGifMaskBit) == 0u, "second mask write should disable GIF mask bit");

            t.IsTrue(mem.writeIORegister(kDStat, kGifMaskBit), "re-enable GIF mask for summary test");

            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kSrc = 0x00027000u;
            uint8_t *rdram = mem.getRDRAM();
            for (uint32_t i = 0; i < 16u; ++i)
            {
                rdram[kSrc + i] = static_cast<uint8_t>(0x90u + i);
            }

            t.IsTrue(mem.writeIORegister(kGifCh + 0x10u, kSrc), "write MADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x20u, 1u), "write QWC should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x100u), "write CHCR STR should succeed");

            t.IsTrue((mem.readIORegister(kDStat) & kGifStatusBit) == 0u, "D_STAT status should not set before transfer drain");

            mem.processPendingTransfers();

            const uint32_t dstatAfter = mem.readIORegister(kDStat);
            t.IsTrue((dstatAfter & kGifStatusBit) != 0u, "GIF transfer completion should set D_STAT channel status bit");
            t.IsTrue((dstatAfter & kSummaryBit) != 0u, "status&mask should raise D_STAT summary bit");

            t.IsTrue(mem.writeIORegister(kDStat, kGifStatusBit), "D_STAT status clear write should succeed");
            const uint32_t dstatCleared = mem.readIORegister(kDStat);
            t.IsTrue((dstatCleared & kGifStatusBit) == 0u, "write-one should clear GIF channel status bit");
            t.IsTrue((dstatCleared & kSummaryBit) == 0u, "summary bit should clear after status clear");
        });

        tc.Run("DMAC D_CTRL DMAE gates GIF DMA start", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kDctrl = 0x1000E000u;
            constexpr uint32_t kGifCh = 0x1000A000u;
            constexpr uint32_t kSrc = 0x00027800u;

            uint8_t *rdram = mem.getRDRAM();
            for (uint32_t i = 0; i < 16u; ++i)
            {
                rdram[kSrc + i] = static_cast<uint8_t>(0xE0u + i);
            }

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            t.IsTrue(mem.writeIORegister(kDctrl, 0u), "clearing D_CTRL.DMAE should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x10u, kSrc), "write MADR should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x20u, 1u), "write QWC should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x100u), "write CHCR STR should succeed");
            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(0u), "DMAE=0 should prevent GIF DMA transfer");
            t.Equals(mem.dmaStartCount(), 0ull, "DMAE=0 should not increment dmaStartCount");

            t.IsTrue(mem.writeIORegister(kDctrl, 1u), "setting D_CTRL.DMAE should succeed");
            t.IsTrue(mem.writeIORegister(kGifCh + 0x00u, 0x100u), "restarting GIF DMA should succeed");
            mem.processPendingTransfers();

            t.Equals(captured.size(), static_cast<size_t>(1u), "DMAE=1 should allow GIF DMA transfer");
            if (!captured.empty())
            {
                t.Equals(captured[0].size(), static_cast<size_t>(16u), "GIF DMA transfer should emit one qword");
            }
        });

        tc.Run("DMAC SPR_FROM copies scratchpad to RDRAM and completes channel 8", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kChannel = 0x1000D000u;
            constexpr uint32_t kMadr = 0x00028000u;
            constexpr uint32_t kSadr = 0x00000120u;
            constexpr uint32_t kQwc = 2u;
            constexpr uint32_t kBytes = kQwc * 16u;

            for (uint32_t i = 0; i < kBytes; ++i)
                mem.getScratchpad()[kSadr + i] = static_cast<uint8_t>(0x30u + i);

            t.IsTrue(mem.writeIORegister(kChannel + 0x10u, kMadr), "write SPR_FROM MADR should succeed");
            t.IsTrue(mem.writeIORegister(kChannel + 0x20u, kQwc), "write SPR_FROM QWC should succeed");
            t.IsTrue(mem.writeIORegister(kChannel + 0x80u, kSadr), "write SPR_FROM SADR should succeed");
            t.IsTrue(mem.writeIORegister(kChannel + 0x00u, 0x100u), "start SPR_FROM should succeed");

            bool copied = true;
            for (uint32_t i = 0; i < kBytes; ++i)
                copied = copied && mem.getRDRAM()[kMadr + i] == static_cast<uint8_t>(0x30u + i);
            t.IsTrue(copied, "SPR_FROM should copy every qword from scratchpad to RDRAM");
            t.IsTrue((mem.readIORegister(kChannel + 0x00u) & 0x100u) == 0u, "SPR_FROM completion should clear CHCR.STR");
            t.Equals(mem.readIORegister(kChannel + 0x20u), 0u, "SPR_FROM completion should consume QWC");
            t.Equals(mem.readIORegister(kChannel + 0x10u), kMadr + kBytes, "SPR_FROM should advance MADR");
            t.Equals(mem.readIORegister(kChannel + 0x80u), (kSadr + kBytes) & 0x3FFFu, "SPR_FROM should advance SADR");
            t.IsTrue((mem.readIORegister(0x1000E010u) & (1u << 8u)) != 0u, "SPR_FROM should raise D_STAT channel 8");

            const std::vector<uint32_t> causes = mem.consumeCompletedDmacCauses();
            t.Equals(causes.size(), static_cast<size_t>(1u), "SPR_FROM should queue one DMAC completion");
            if (!causes.empty())
                t.Equals(causes[0], 8u, "SPR_FROM completion should use DMAC cause 8");
        });

        tc.Run("DMAC SPR_TO copies RDRAM to scratchpad and completes channel 9", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kChannel = 0x1000D400u;
            constexpr uint32_t kMadr = 0x00028400u;
            constexpr uint32_t kSadr = 0x00000240u;
            constexpr uint32_t kQwc = 2u;
            constexpr uint32_t kBytes = kQwc * 16u;

            for (uint32_t i = 0; i < kBytes; ++i)
                mem.getRDRAM()[kMadr + i] = static_cast<uint8_t>(0x70u + i);

            t.IsTrue(mem.writeIORegister(kChannel + 0x10u, kMadr), "write SPR_TO MADR should succeed");
            t.IsTrue(mem.writeIORegister(kChannel + 0x20u, kQwc), "write SPR_TO QWC should succeed");
            t.IsTrue(mem.writeIORegister(kChannel + 0x80u, kSadr), "write SPR_TO SADR should succeed");
            t.IsTrue(mem.writeIORegister(kChannel + 0x00u, 0x100u), "start SPR_TO should succeed");

            bool copied = true;
            for (uint32_t i = 0; i < kBytes; ++i)
                copied = copied && mem.getScratchpad()[kSadr + i] == static_cast<uint8_t>(0x70u + i);
            t.IsTrue(copied, "SPR_TO should copy every qword from RDRAM to scratchpad");
            t.IsTrue((mem.readIORegister(kChannel + 0x00u) & 0x100u) == 0u, "SPR_TO completion should clear CHCR.STR");
            t.Equals(mem.readIORegister(kChannel + 0x20u), 0u, "SPR_TO completion should consume QWC");
            t.IsTrue((mem.readIORegister(0x1000E010u) & (1u << 9u)) != 0u, "SPR_TO should raise D_STAT channel 9");

            const std::vector<uint32_t> causes = mem.consumeCompletedDmacCauses();
            t.Equals(causes.size(), static_cast<size_t>(1u), "SPR_TO should queue one DMAC completion");
            if (!causes.empty())
                t.Equals(causes[0], 9u, "SPR_TO completion should use DMAC cause 9");
        });

        tc.Run("DMAC MFIFO wraps SPR_FROM inside the ring and VIF1 drains packets as they arrive", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kSprFrom = 0x1000D000u;
            constexpr uint32_t kVif1 = 0x10009000u;
            constexpr uint32_t kRbor = 0x00100000u;
            constexpr uint32_t kRbsr = 0x000003F0u; // 1 KB ring
            constexpr uint32_t kStart = kRbor + 0x3E0u; // two qwords before the end, so the packet wraps

            t.IsTrue(mem.writeIORegister(0x1000E050u, kRbor), "write D_RBOR should succeed");
            t.IsTrue(mem.writeIORegister(0x1000E040u, kRbsr), "write D_RBSR should succeed");
            t.IsTrue(mem.writeIORegister(0x1000E000u, 0x1u | (2u << 2u)), "D_CTRL DMAE + MFD=VIF1 should succeed");

            // VIF1 starts in chain mode on the empty ring: it must wait, not walk stale memory.
            t.IsTrue(mem.writeIORegister(kSprFrom + 0x10u, kStart), "write SPR_FROM MADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1 + 0x30u, kStart), "write VIF1 TADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1 + 0x00u, 0x105u), "start VIF1 chain should succeed");
            t.IsTrue((mem.readIORegister(kVif1 + 0x00u) & 0x100u) != 0u, "VIF1 should stay busy on an empty MFIFO");
            t.Equals(mem.readIORegister(kVif1 + 0x30u), kStart, "VIF1 TADR should not move on an empty MFIFO");

            // Packet: CNT tag (qwc 2) + VIF NOP NOP NOP UNPACK V4_32 num=1 + one vector.
            std::vector<uint8_t> packet;
            appendU64(packet, (1ull << 28) | 2ull);
            appendU64(packet, 0ull);
            appendU32(packet, 0u);
            appendU32(packet, 0u);
            appendU32(packet, 0u);
            appendU32(packet, makeVifCmd(0x6Cu, 1u, 0u));
            for (uint32_t i = 0; i < 16u; ++i)
                packet.push_back(static_cast<uint8_t>(0xA0u + i));
            std::memcpy(mem.getScratchpad(), packet.data(), packet.size());
            std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);

            t.IsTrue(mem.writeIORegister(kSprFrom + 0x20u, 3u), "write SPR_FROM QWC should succeed");
            t.IsTrue(mem.writeIORegister(kSprFrom + 0x80u, 0u), "write SPR_FROM SADR should succeed");
            t.IsTrue(mem.writeIORegister(kSprFrom + 0x00u, 0x100u), "start SPR_FROM should succeed");

            t.Equals(mem.readIORegister(kSprFrom + 0x10u), kRbor + 0x10u, "SPR_FROM MADR should wrap to the ring start");
            t.IsTrue(std::memcmp(mem.getRDRAM() + kRbor, packet.data() + 32u, 16u) == 0,
                     "the third qword should land at RBOR after the wrap");
            t.IsTrue(std::memcmp(mem.getVU1Data(), packet.data() + 32u, 16u) == 0,
                     "VIF1 should drain the packet and UNPACK the vector into VU1 memory");
            t.Equals(mem.readIORegister(kVif1 + 0x30u), kRbor + 0x10u, "VIF1 TADR should catch up with SPR_FROM MADR");
            t.IsTrue((mem.readIORegister(kVif1 + 0x00u) & 0x100u) != 0u, "VIF1 should keep STR while waiting for more");
            t.IsTrue((mem.readIORegister(0x1000E010u) & (1u << 1u)) == 0u, "a CNT tag should not complete VIF1");

            const std::vector<uint32_t> causes = mem.consumeCompletedDmacCauses();
            t.Equals(causes.size(), static_cast<size_t>(1u), "only SPR_FROM should complete");
        });

        tc.Run("DMAC MFIFO END tag completes the VIF1 drain", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kSprFrom = 0x1000D000u;
            constexpr uint32_t kVif1 = 0x10009000u;
            constexpr uint32_t kRbor = 0x00100000u;

            t.IsTrue(mem.writeIORegister(0x1000E050u, kRbor), "write D_RBOR should succeed");
            t.IsTrue(mem.writeIORegister(0x1000E040u, 0x7FFF0u), "write D_RBSR should succeed");
            t.IsTrue(mem.writeIORegister(0x1000E000u, 0x1u | (2u << 2u)), "D_CTRL DMAE + MFD=VIF1 should succeed");
            t.IsTrue(mem.writeIORegister(kSprFrom + 0x10u, kRbor), "write SPR_FROM MADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1 + 0x30u, kRbor), "write VIF1 TADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1 + 0x00u, 0x105u), "start VIF1 chain should succeed");

            std::vector<uint8_t> packet;
            appendU64(packet, 7ull << 28); // END, qwc 0
            appendU64(packet, 0ull);
            std::memcpy(mem.getScratchpad(), packet.data(), packet.size());
            t.IsTrue(mem.writeIORegister(kSprFrom + 0x20u, 1u), "write SPR_FROM QWC should succeed");
            t.IsTrue(mem.writeIORegister(kSprFrom + 0x80u, 0u), "write SPR_FROM SADR should succeed");
            t.IsTrue(mem.writeIORegister(kSprFrom + 0x00u, 0x100u), "start SPR_FROM should succeed");

            t.IsTrue((mem.readIORegister(kVif1 + 0x00u) & 0x100u) == 0u, "END should clear VIF1 CHCR.STR");
            t.IsTrue((mem.readIORegister(0x1000E010u) & (1u << 1u)) != 0u, "END should raise D_STAT channel 1");
            const std::vector<uint32_t> causes = mem.consumeCompletedDmacCauses();
            t.Equals(causes.size(), static_cast<size_t>(2u), "SPR_FROM and VIF1 should both complete");
            if (causes.size() == 2u)
                t.Equals(causes[1], 1u, "VIF1 completion should use DMAC cause 1");
        });

        tc.Run("D_ENABLEW is read back through D_ENABLER", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            t.IsTrue(mem.writeIORegister(0x1000F590u, 0x10000u), "write D_ENABLEW CPND should succeed");
            t.Equals(mem.readIORegister(0x1000F520u), 0x10000u, "D_ENABLER should show the suspended state");
            t.IsTrue(mem.writeIORegister(0x1000F590u, 0u), "write D_ENABLEW resume should succeed");
            t.Equals(mem.readIORegister(0x1000F520u), 0u, "D_ENABLER should show DMA resumed");
        });

        tc.Run("sceDmaReset re-enables DMAC DMAE", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kDctrl = 0x1000E000u;
            constexpr uint32_t kDpcr = 0x1000E020u;
            constexpr uint32_t kDsqwc = 0x1000E030u;
            constexpr uint32_t kDrbor = 0x1000E050u;
            constexpr uint32_t kDrbsr = 0x1000E040u;
            constexpr uint32_t kDstadr = 0x1000E060u;

            PS2Memory &mem = runtime.memory();
            t.IsTrue(mem.writeIORegister(kDctrl, 0u), "clearing D_CTRL should succeed");
            t.IsTrue(mem.writeIORegister(kDpcr, 0x12345678u), "writing D_PCR should succeed");
            t.IsTrue(mem.writeIORegister(kDsqwc, 0x11220044u), "writing D_SQWC should succeed");
            t.IsTrue(mem.writeIORegister(kDrbor, 0x2000u), "writing D_RBOR should succeed");
            t.IsTrue(mem.writeIORegister(kDrbsr, 0x3FFFu), "writing D_RBSR should succeed");
            t.IsTrue(mem.writeIORegister(kDstadr, 0x4567u), "writing D_STADR should succeed");

            R5900Context ctx{};
            ps2_stubs::sceDmaReset(mem.getRDRAM(), &ctx, &runtime);

            t.Equals(static_cast<int32_t>(::getRegU32(&ctx, 2)), 0, "sceDmaReset should return 0");
            t.Equals(mem.readIORegister(kDctrl), 1u, "sceDmaReset should leave D_CTRL DMAE enabled");
            t.Equals(mem.readIORegister(kDpcr), 0u, "sceDmaReset should clear D_PCR");
            t.Equals(mem.readIORegister(kDsqwc), 0u, "sceDmaReset should clear D_SQWC");
            t.Equals(mem.readIORegister(kDrbor), 0u, "sceDmaReset should clear D_RBOR");
            t.Equals(mem.readIORegister(kDrbsr), 0u, "sceDmaReset should clear D_RBSR");
            t.Equals(mem.readIORegister(kDstadr), 0u, "sceDmaReset should clear D_STADR");
        });

        tc.Run("sceDmaSend preserves guest-configured VIF1 TTE", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kTag = 0x00028500u;

            PS2Memory &mem = runtime.memory();
            uint8_t *rdram = mem.getRDRAM();
            writeDmaTag(rdram, kTag, makeDmaTag(0u, 7u, 0u, false)); // END
            const uint32_t itopCmd = makeVifCmd(0x04u, 0u, 0x66u);
            std::memcpy(rdram + kTag + 12u, &itopCmd, sizeof(itopCmd));

            // Fatal Frame follows this exact sequence: get channel, set CHCR.TTE,
            // then submit the chain through sceDmaSend.
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x40u),
                     "guest should be able to configure VIF1 CHCR.TTE before submission");

            R5900Context ctx{};
            setRegU32(ctx, 4, 1u); // sceDmaGetChan(1) / VIF1
            setRegU32(ctx, 5, kTag);
            ps2_stubs::sceDmaSend(rdram, &ctx, &runtime);

            t.Equals(static_cast<int32_t>(::getRegU32(&ctx, 2)), 0,
                     "sceDmaSend should accept the VIF1 chain");
            t.IsTrue((mem.readIORegister(kVif1Ch + 0x00u) & 0x40u) != 0u,
                     "sceDmaSend must preserve guest-configured CHCR.TTE");
            t.Equals(mem.vif1_regs.itops, 0x66u,
                     "preserved TTE should deliver the tag high-half VIFcode");
        });

        tc.Run("sceDmaSend leaves CHCR.TIE alone so an IRQ tag does not end the chain", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kTag = 0x00028500u;

            PS2Memory &mem = runtime.memory();
            uint8_t *rdram = mem.getRDRAM();
            // CNT with its IRQ bit set, then END; each carries an ITOP in the tag's high half (TTE).
            writeDmaTag(rdram, kTag, makeDmaTag(0u, 1u, 0u, true));
            const uint32_t firstItop = makeVifCmd(0x04u, 0u, 0x11u);
            std::memcpy(rdram + kTag + 12u, &firstItop, sizeof(firstItop));
            writeDmaTag(rdram, kTag + 16u, makeDmaTag(0u, 7u, 0u, false));
            const uint32_t lastItop = makeVifCmd(0x04u, 0u, 0x66u);
            std::memcpy(rdram + kTag + 16u + 12u, &lastItop, sizeof(lastItop));

            // libdma keeps the guest's CHCR bits: TTE set, TIE clear.
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x40u), "guest should be able to set CHCR.TTE");
            R5900Context ctx{};
            setRegU32(ctx, 4, 1u);
            setRegU32(ctx, 5, kTag);
            ps2_stubs::sceDmaSend(rdram, &ctx, &runtime);

            t.Equals(mem.vif1_regs.itops, 0x66u, "with TIE clear the IRQ tag must not stop the chain");
        });

        tc.Run("sceDmaRecvN copies scratchpad data back to RDRAM", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kFromSprCh = 0x1000D000u;
            constexpr uint32_t kDest = 0x00028000u;
            constexpr uint32_t kScratchOffset = 0x400u;
            constexpr uint32_t kQwc = 3u;

            PS2Memory &mem = runtime.memory();
            uint8_t *rdram = mem.getRDRAM();
            uint8_t *scratch = mem.getScratchpad();
            for (uint32_t i = 0; i < kQwc * 16u; ++i)
            {
                scratch[kScratchOffset + i] = static_cast<uint8_t>(0x30u + i);
            }
            std::memset(rdram + kDest, 0, kQwc * 16u + 16u);

            // Mana Khemia sets the channel's SADR, then calls sceDmaRecvN(fromSPR, dest, qwc).
            t.IsTrue(mem.writeIORegister(kFromSprCh + 0x80u, kScratchOffset), "guest should be able to set SADR");
            R5900Context ctx{};
            setRegU32(ctx, 4, kFromSprCh);
            setRegU32(ctx, 5, kDest);
            setRegU32(ctx, 6, kQwc);
            ps2_stubs::sceDmaRecvN(rdram, &ctx, &runtime);

            t.Equals(static_cast<int32_t>(::getRegU32(&ctx, 2)), 0, "sceDmaRecvN should accept the transfer");
            t.Equals(std::memcmp(rdram + kDest, scratch + kScratchOffset, kQwc * 16u), 0,
                     "sceDmaRecvN should copy QWC quadwords from SADR into RDRAM");
            t.Equals(rdram[kDest + kQwc * 16u], static_cast<uint8_t>(0u), "sceDmaRecvN must not copy past QWC");
            t.IsTrue((mem.readIORegister(kFromSprCh + 0x00u) & 0x100u) == 0u,
                     "the fromSPR channel should finish (STR cleared)");
        });

        tc.Run("VIF1 DMA DIRECT image packet reaches GS through arbiter", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            GifArbiter arbiter([&](const uint8_t *data, uint32_t sizeBytes)
            {
                gs.processGIFPacket(data, sizeBytes);
            });
            mem.setGifArbiter(&arbiter);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            constexpr uint32_t kVif1Ch = 0x10009000u;
            constexpr uint32_t kSrc = 0x00027C00u;
            constexpr uint32_t kQwc = 3u;

            uint8_t *rdram = mem.getRDRAM();
            std::memset(rdram + kSrc, 0, kQwc * 16u);

            const uint32_t directCmd = makeVifCmd(0x50u, 0u, 2u); // DIRECT 2 QW payload.
            std::memcpy(rdram + kSrc, &directCmd, sizeof(directCmd));

            uint8_t *gifPayload = rdram + kSrc + 4u;
            const uint64_t gifTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(gifPayload + 0u, &gifTag, sizeof(gifTag));
            const uint64_t tagHi = 0u;
            std::memcpy(gifPayload + 8u, &tagHi, sizeof(tagHi));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                gifPayload[16u + i] = static_cast<uint8_t>(0x70u + i);
            }

            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x10u, kSrc), "write VIF1 MADR should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x20u, kQwc), "write VIF1 QWC should succeed");
            t.IsTrue(mem.writeIORegister(kVif1Ch + 0x00u, 0x100u), "write VIF1 CHCR STR should succeed");

            mem.processPendingTransfers();

            const uint8_t *vramOut = mem.getGSVRAM();
            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = GSPSMCT32::addrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vramOut[off + c] != static_cast<uint8_t>(0x70u + x * 4u + c))
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "VIF1 DIRECT image should update GS VRAM through GIF path2");
        });

        tc.Run("VIF1 DIRECT image tag can continue with raw image qwords", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            GifArbiter arbiter([&](const uint8_t *data, uint32_t sizeBytes)
            {
                gs.processGIFPacket(data, sizeBytes);
            });
            mem.setGifArbiter(&arbiter);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x50u, 0u, 1u)); // DIRECT 1 QW payload: GIF IMAGE tag only.
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            for (uint32_t i = 0; i < 16u; ++i)
            {
                packet.push_back(static_cast<uint8_t>(0xA0u + i));
            }

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vramOut = mem.getGSVRAM();
            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = GSPSMCT32::addrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vramOut[off + c] != static_cast<uint8_t>(0xA0u + x * 4u + c))
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "raw qwords after a DIRECT image tag should continue the PATH2 image upload");
        });

        tc.Run("VIF1 DIRECT finds an image continuation after packed setup", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            GifArbiter arbiter([&](const uint8_t *data, uint32_t sizeBytes)
            {
                gs.processGIFPacket(data, sizeBytes);
            });
            mem.setGifArbiter(&arbiter);

            const uint64_t bitblt =
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(1u) << 48);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU32(packet, makeVifCmd(0x50u, 0u, 3u)); // PACKED tag + A+D + IMAGE tag.
            appendU64(packet, makeGifTag(1u, GIF_FMT_PACKED, 1u, false));
            appendU64(packet, 0x0Eull);
            appendU64(packet, 0x8000008000ull); // TEXA, harmless setup preceding the IMAGE tag.
            appendU64(packet, GS_REG_TEXA);
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            for (uint32_t i = 0; i < 16u; ++i)
                packet.push_back(static_cast<uint8_t>(0xC0u + i));

            mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));

            const uint8_t *vramOut = mem.getGSVRAM();
            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = GSPSMCT32::addrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vramOut[off + c] != static_cast<uint8_t>(0xC0u + x * 4u + c))
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "raw image continuation after packed setup should not be decoded as VIF/GIF registers");
        });

        tc.Run("unaligned accesses throw", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            bool threwRead32 = false;
            bool threwWrite64 = false;
            try
            {
                (void)mem.read32(0x00000002u);
            }
            catch (const std::exception &)
            {
                threwRead32 = true;
            }

            try
            {
                mem.write64(0x00000004u + 2u, 0x1122334455667788ull);
            }
            catch (const std::exception &)
            {
                threwWrite64 = true;
            }

            t.IsTrue(threwRead32, "unaligned read32 should throw");
            t.IsTrue(threwWrite64, "unaligned write64 should throw");
        });
    });
}
