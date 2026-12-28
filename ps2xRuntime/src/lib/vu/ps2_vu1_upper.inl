#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"
#include "ps2_vu1_fmac_neon.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace ps2_vu_detail
{
    inline int32_t vuFloatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }
}

using ps2_vu_detail::vuFloatToInt;

// ============================================================================
// Upper instructions (FMAC pipeline)
// ============================================================================

PS2_VU_FORCE_INLINE void VU1Interpreter::execUpperInline(uint32_t instr)
{
    m_currentUpperInstruction = instr;
    uint8_t dest = DEST(instr);
    uint8_t ft = FT(instr);
    uint8_t fs = FS(instr);
    uint8_t fd = FD(instr);
    uint8_t op = instr & 0x3F;

    // Lower-pipeline work often pairs with an upper NOP; it has no operands.
    if (op >= 0x3Cu)
    {
        const uint8_t special = (instr & 3u) | ((instr >> 4) & 0x7Cu);
        if (special == 0x2Fu || special == 0x30u)
            return;
    }

    float *vd = m_state.vf[fd];
    float result[4];
#if defined(__aarch64__)
    const uint8_t arithmeticOp = op < 0x3cu ? op : (instr & 3u) | ((instr >> 4u) & 0x7cu);
    const bool simpleAdd = arithmeticOp <= 3u || arithmeticOp == 0x20u || arithmeticOp == 0x22u || arithmeticOp == 0x28u;
    const bool simpleSub = (arithmeticOp >= 4u && arithmeticOp <= 7u) || arithmeticOp == 0x24u || arithmeticOp == 0x26u || arithmeticOp == 0x2cu;
    const bool simpleMul = (arithmeticOp >= 0x18u && arithmeticOp <= 0x1cu) || arithmeticOp == 0x1eu || arithmeticOp == 0x2au;
    if (m_useCompiledExecution && (simpleAdd || simpleSub || simpleMul))
    {
        float rightBroadcast[4];
        const float *right = m_state.vf[ft];
        if (arithmeticOp <= 7u || (arithmeticOp >= 0x18u && arithmeticOp <= 0x1bu) ||
            arithmeticOp == 0x1cu || arithmeticOp == 0x20u || arithmeticOp == 0x24u ||
            arithmeticOp == 0x1eu || arithmeticOp == 0x22u || arithmeticOp == 0x26u)
        {
            const float scalar = arithmeticOp <= 7u || (arithmeticOp >= 0x18u && arithmeticOp <= 0x1bu)
                ? m_state.vf[ft][arithmeticOp & 3u]
                : arithmeticOp == 0x1cu || arithmeticOp == 0x20u || arithmeticOp == 0x24u
                    ? m_state.q : m_state.i;
            for (auto &lane : rightBroadcast) lane = scalar;
            right = rightBroadcast;
        }
        uint8_t laneFlags[4];
        using Arithmetic = ps2_vu_detail::SimpleArithmetic;
        const bool fast = simpleAdd ? ps2_vu_detail::trySimpleArithmeticVector<Arithmetic::Add>(m_state.vf[fs], right, dest, result, laneFlags)
            : simpleSub ? ps2_vu_detail::trySimpleArithmeticVector<Arithmetic::Subtract>(m_state.vf[fs], right, dest, result, laneFlags)
                        : ps2_vu_detail::trySimpleArithmeticVector<Arithmetic::Multiply>(m_state.vf[fs], right, dest, result, laneFlags);
        if (fast)
        {
            updateFmacFlags(laneFlags, dest, 0u);
            if (op >= 0x3cu)
                applyDestAcc(result, dest);
            else
                applyDest(vd, result, dest);
            return;
        }
    }
    const bool productSum = (arithmeticOp >= 8u && arithmeticOp <= 0xfu) ||
        arithmeticOp == 0x21u || arithmeticOp == 0x23u || arithmeticOp == 0x25u ||
        arithmeticOp == 0x27u || arithmeticOp == 0x29u || arithmeticOp == 0x2du;
    // Keep the scalar execution mode independent for differential replays.
    if (m_useCompiledExecution && productSum)
    {
        float rightBroadcast[4];
        const float *right = m_state.vf[ft];
        if (arithmeticOp <= 0xfu || arithmeticOp == 0x21u || arithmeticOp == 0x25u ||
            arithmeticOp == 0x23u || arithmeticOp == 0x27u)
        {
            const float scalar = arithmeticOp <= 0xfu ? m_state.vf[ft][arithmeticOp & 3u] :
                (arithmeticOp == 0x21u || arithmeticOp == 0x25u ? m_state.q : m_state.i);
            for (auto &lane : rightBroadcast)
                lane = scalar;
            right = rightBroadcast;
        }
        uint8_t laneFlags[4];
        uint32_t extraSticky;
        const bool subtract = (arithmeticOp >= 0xcu && arithmeticOp <= 0xfu) ||
            arithmeticOp == 0x25u || arithmeticOp == 0x27u || arithmeticOp == 0x2du;
        const bool fast = subtract
            ? ps2_vu_detail::tryProductSumVector<true>(m_state.vf[fs], right, m_state.acc, dest, result, laneFlags, extraSticky)
            : ps2_vu_detail::tryProductSumVector<false>(m_state.vf[fs], right, m_state.acc, dest, result, laneFlags, extraSticky);
        if (fast)
        {
            updateFmacFlags(laneFlags, dest, extraSticky);
            if (op >= 0x3cu)
                applyDestAcc(result, dest);
            else
                applyDest(vd, result, dest);
            return;
        }
    }
#endif
    // Normalize only operands used by this opcode, after dispatch selects it.
    const auto vs = [this, fs](unsigned c) { return normalizeOperand(m_state.vf[fs][c]); };
    const auto vt = [this, ft](unsigned c) { return normalizeOperand(m_state.vf[ft][c]); };
    const auto acc = [this](unsigned c) { return normalizeOperand(m_state.acc[c]); };
    const auto q = [this] { return normalizeOperand(m_state.q); };
    const auto i = [this] { return normalizeOperand(m_state.i); };

    // Upper opcode decoding (bits 5:0 of upper word)
    switch (op)
    {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x03: // ADDbc
    {
        float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) + bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07: // SUBbc
    {
        float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) - bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B: // MADDbc
    {
        float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = multiplyAdd(acc(c), vs(c), bc);
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x0C:
    case 0x0D:
    case 0x0E:
    case 0x0F: // MSUBbc
    {
        float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = multiplySubtract(acc(c), vs(c), bc);
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13: // MAXbc
    {
        float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = (vs(c) > bc) ? vs(c) : bc;
        applyDest(vd, result, dest);
        return;
    }
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17: // MINIbc
    {
        float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = (vs(c) < bc) ? vs(c) : bc;
        applyDest(vd, result, dest);
        return;
    }
    case 0x18:
    case 0x19:
    case 0x1A:
    case 0x1B: // MULbc
    {
        float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) * bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x1C: // MULq
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) * q();
        applyFmacDest(vd, result, dest);
        return;
    case 0x1D: // MAXi
        for (int c = 0; c < 4; c++)
            result[c] = (vs(c) > i()) ? vs(c) : i();
        applyDest(vd, result, dest);
        return;
    case 0x1E: // MULi
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) * i();
        applyFmacDest(vd, result, dest);
        return;
    case 0x1F: // MINIi
        for (int c = 0; c < 4; c++)
            result[c] = (vs(c) < i()) ? vs(c) : i();
        applyDest(vd, result, dest);
        return;
    case 0x20: // ADDq
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) + q();
        applyFmacDest(vd, result, dest);
        return;
    case 0x21: // MADDq
        for (int c = 0; c < 4; c++)
            result[c] = multiplyAdd(acc(c), vs(c), q());
        applyFmacDest(vd, result, dest);
        return;
    case 0x22: // ADDi
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) + i();
        applyFmacDest(vd, result, dest);
        return;
    case 0x23: // MADDi
        for (int c = 0; c < 4; c++)
            result[c] = multiplyAdd(acc(c), vs(c), i());
        applyFmacDest(vd, result, dest);
        return;
    case 0x24: // SUBq
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) - q();
        applyFmacDest(vd, result, dest);
        return;
    case 0x25: // MSUBq
        for (int c = 0; c < 4; c++)
            result[c] = multiplySubtract(acc(c), vs(c), q());
        applyFmacDest(vd, result, dest);
        return;
    case 0x26: // SUBi
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) - i();
        applyFmacDest(vd, result, dest);
        return;
    case 0x27: // MSUBi
        for (int c = 0; c < 4; c++)
            result[c] = multiplySubtract(acc(c), vs(c), i());
        applyFmacDest(vd, result, dest);
        return;
    case 0x28: // ADD
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) + vt(c);
        applyFmacDest(vd, result, dest);
        return;
    case 0x29: // MADD
        for (int c = 0; c < 4; c++)
            result[c] = multiplyAdd(acc(c), vs(c), vt(c));
        applyFmacDest(vd, result, dest);
        return;
    case 0x2A: // MUL
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) * vt(c);
        applyFmacDest(vd, result, dest);
        return;
    case 0x2B: // MAX
        for (int c = 0; c < 4; c++)
            result[c] = (vs(c) > vt(c)) ? vs(c) : vt(c);
        applyDest(vd, result, dest);
        return;
    case 0x2C: // SUB
        for (int c = 0; c < 4; c++)
            result[c] = vs(c) - vt(c);
        applyFmacDest(vd, result, dest);
        return;
    case 0x2D: // MSUB
        for (int c = 0; c < 4; c++)
            result[c] = multiplySubtract(acc(c), vs(c), vt(c));
        applyFmacDest(vd, result, dest);
        return;
    case 0x2E: // OPMSUB
        result[0] = multiplySubtract(acc(0), vs(1), vt(2));
        result[1] = multiplySubtract(acc(1), vs(2), vt(0));
        result[2] = multiplySubtract(acc(2), vs(0), vt(1));
        result[3] = 0.0f;
        applyFmacDest(vd, result, dest);
        return;
    case 0x2F: // MINI
        for (int c = 0; c < 4; c++)
            result[c] = (vs(c) < vt(c)) ? vs(c) : vt(c);
        applyDest(vd, result, dest);
        return;

    // Upper special group (low op 0x3C..0x3F).
    // Like lower1 special, the real selector is not just bits 5:0.  Dobie decodes:
    //   op = (instr & 0x3) | ((instr >> 4) & 0x7C)
    // Several instructions in this group also use FT as the destination, not FD.
    case 0x3C:
    case 0x3D:
    case 0x3E:
    case 0x3F:
    {
        const uint8_t specialOp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
        float *vtDest = m_state.vf[ft];

        switch (specialOp)
        {
        case 0x00:
        case 0x01:
        case 0x02:
        case 0x03: // ADDAbc
        {
            float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) + bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x07: // SUBAbc
        {
            float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) - bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x08:
        case 0x09:
        case 0x0A:
        case 0x0B: // MADDAbc
        {
            float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = multiplyAdd(acc(c), vs(c), bc);
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x0C:
        case 0x0D:
        case 0x0E:
        case 0x0F: // MSUBAbc
        {
            float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = multiplySubtract(acc(c), vs(c), bc);
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x10: // ITOF0
            for (int c = 0; c < 4; c++)
            {
                int32_t iv;
                std::memcpy(&iv, &m_state.vf[fs][c], 4);
                result[c] = static_cast<float>(iv);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x11: // ITOF4
            for (int c = 0; c < 4; c++)
            {
                int32_t iv;
                std::memcpy(&iv, &m_state.vf[fs][c], 4);
                result[c] = static_cast<float>(iv) / 16.0f;
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x12: // ITOF12
            for (int c = 0; c < 4; c++)
            {
                int32_t iv;
                std::memcpy(&iv, &m_state.vf[fs][c], 4);
                result[c] = static_cast<float>(iv) / 4096.0f;
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x13: // ITOF15
            for (int c = 0; c < 4; c++)
            {
                int32_t iv;
                std::memcpy(&iv, &m_state.vf[fs][c], 4);
                result[c] = static_cast<float>(iv) / 32768.0f;
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x14: // FTOI0
            for (int c = 0; c < 4; c++)
            {
                int32_t iv = vuFloatToInt(vs(c), 1.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x15: // FTOI4
            for (int c = 0; c < 4; c++)
            {
                int32_t iv = vuFloatToInt(vs(c), 16.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x16: // FTOI12
            for (int c = 0; c < 4; c++)
            {
                int32_t iv = vuFloatToInt(vs(c), 4096.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x17: // FTOI15
            for (int c = 0; c < 4; c++)
            {
                int32_t iv = vuFloatToInt(vs(c), 32768.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x18:
        case 0x19:
        case 0x1A:
        case 0x1B: // MULAbc
        {
            float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) * bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x1C: // MULAq
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) * q();
            applyFmacDestAcc(result, dest);
            return;
        case 0x1D: // ABS
            for (int c = 0; c < 4; c++)
                result[c] = std::fabs(vs(c));
            applyDest(vtDest, result, dest);
            return;
        case 0x1E: // MULAi
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) * i();
            applyFmacDestAcc(result, dest);
            return;
        case 0x1F: // CLIP
        {
            uint32_t wBits = 0u;
            std::memcpy(&wBits, &m_state.vf[ft][3], sizeof(wBits));
            const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;

            const auto exceedsClipPlane = [limit](float value, uint32_t signMask)
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                bits ^= signMask;
                int32_t orderedBits = 0;
                std::memcpy(&orderedBits, &bits, sizeof(orderedBits));
                return orderedBits > limit;
            };

            uint32_t flags = 0u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x00000000u))
                flags |= 0x01u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x80000000u))
                flags |= 0x02u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x00000000u))
                flags |= 0x04u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x80000000u))
                flags |= 0x08u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x00000000u))
                flags |= 0x10u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x80000000u))
                flags |= 0x20u;
            queueClip(flags);
            return;
        }
        case 0x20: // ADDAq
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) + q();
            applyFmacDestAcc(result, dest);
            return;
        case 0x21: // MADDAq
            for (int c = 0; c < 4; c++)
                result[c] = multiplyAdd(acc(c), vs(c), q());
            applyFmacDestAcc(result, dest);
            return;
        case 0x22: // ADDAi
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) + i();
            applyFmacDestAcc(result, dest);
            return;
        case 0x23: // MADDAi
            for (int c = 0; c < 4; c++)
                result[c] = multiplyAdd(acc(c), vs(c), i());
            applyFmacDestAcc(result, dest);
            return;
        case 0x24: // SUBAq
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) - q();
            applyFmacDestAcc(result, dest);
            return;
        case 0x25: // MSUBAq
            for (int c = 0; c < 4; c++)
                result[c] = multiplySubtract(acc(c), vs(c), q());
            applyFmacDestAcc(result, dest);
            return;
        case 0x26: // SUBAi
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) - i();
            applyFmacDestAcc(result, dest);
            return;
        case 0x27: // MSUBAi
            for (int c = 0; c < 4; c++)
                result[c] = multiplySubtract(acc(c), vs(c), i());
            applyFmacDestAcc(result, dest);
            return;
        case 0x28: // ADDA
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) + vt(c);
            applyFmacDestAcc(result, dest);
            return;
        case 0x29: // MADDA
            for (int c = 0; c < 4; c++)
                result[c] = multiplyAdd(acc(c), vs(c), vt(c));
            applyFmacDestAcc(result, dest);
            return;
        case 0x2A: // MULA
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) * vt(c);
            applyFmacDestAcc(result, dest);
            return;
        case 0x2C: // SUBA
            for (int c = 0; c < 4; c++)
                result[c] = vs(c) - vt(c);
            applyFmacDestAcc(result, dest);
            return;
        case 0x2D: // MSUBA
            for (int c = 0; c < 4; c++)
                result[c] = multiplySubtract(acc(c), vs(c), vt(c));
            applyFmacDestAcc(result, dest);
            return;
        case 0x2E: // OPMULA
            result[0] = vs(1) * vt(2);
            result[1] = vs(2) * vt(0);
            result[2] = vs(0) * vt(1);
            result[3] = 0.0f;
            applyFmacDestAcc(result, dest);
            return;
        case 0x2F:
        case 0x30: // NOP
            return;
        default:
            reportReservedInstruction(true, instr);
            return;
        }
    }

    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33:
    default:
        reportReservedInstruction(true, instr);
        return;
    }
}
