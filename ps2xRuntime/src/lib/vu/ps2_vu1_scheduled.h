#ifndef PS2_VU1_SCHEDULED_H
#define PS2_VU1_SCHEDULED_H

// VU1 routines whose timing was settled at build time, by vu_static_schedule.py.
// They hold registers in host registers, know every stall in advance, and run
// with the host FPU rounding toward zero without denormals, which gives the
// interpreter's results without checking their range. They do not track the
// sticky status bits, so a program only starts one with all four FMAC bits set,
// or where nothing can read them.

#include "ps2_vu1_program.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

// Needs the vector unit's own rounding and flush modes, and on x86 SSE4.1.
#if PS2_VU_PROGRAM_NEON || (PS2_VU_PROGRAM_SSE && (defined(__SSE4_1__) || defined(__aarch64__) || defined(_M_X64)))
#define PS2_VU_SCHEDULED 1
#else
#define PS2_VU_SCHEDULED 0
#endif

namespace ps2_vu_program
{
#if PS2_VU_SCHEDULED
namespace simd
{
#if PS2_VU_PROGRAM_NEON
using Vec = float32x4_t;

PS2_VU_FORCE_INLINE Vec load(const void *source) { return vreinterpretq_f32_u8(vld1q_u8(static_cast<const uint8_t *>(source))); }
PS2_VU_FORCE_INLINE void store(void *target, Vec value) { vst1q_u8(static_cast<uint8_t *>(target), vreinterpretq_u8_f32(value)); }
PS2_VU_FORCE_INLINE Vec splat(float value) { return vdupq_n_f32(value); }
PS2_VU_FORCE_INLINE Vec splatBits(uint32_t value) { return vreinterpretq_f32_u32(vdupq_n_u32(value)); }
template <int Component>
PS2_VU_FORCE_INLINE Vec splat(Vec value) { return vdupq_laneq_f32(value, Component); }
template <int Component>
PS2_VU_FORCE_INLINE float component(Vec value) { return vgetq_lane_f32(value, Component); }
template <int Component>
PS2_VU_FORCE_INLINE uint32_t bits(Vec value) { return vgetq_lane_u32(vreinterpretq_u32_f32(value), Component); }
template <int Half>
PS2_VU_FORCE_INLINE uint64_t half(Vec value) { return vgetq_lane_u64(vreinterpretq_u64_f32(value), Half); }

PS2_VU_FORCE_INLINE Vec add(Vec left, Vec right) { return vaddq_f32(left, right); }
PS2_VU_FORCE_INLINE Vec sub(Vec left, Vec right) { return vsubq_f32(left, right); }
PS2_VU_FORCE_INLINE Vec mul(Vec left, Vec right) { return vmulq_f32(left, right); }
PS2_VU_FORCE_INLINE Vec madd(Vec acc, Vec left, Vec right) { return vfmaq_f32(acc, left, right); }
PS2_VU_FORCE_INLINE Vec msub(Vec acc, Vec left, Vec right) { return vfmsq_f32(acc, left, right); }
PS2_VU_FORCE_INLINE Vec max(Vec left, Vec right) { return vbslq_f32(vcgtq_f32(left, right), left, right); }
PS2_VU_FORCE_INLINE Vec min(Vec left, Vec right) { return vbslq_f32(vcltq_f32(left, right), left, right); }
PS2_VU_FORCE_INLINE Vec abs(Vec value) { return vabsq_f32(value); }
PS2_VU_FORCE_INLINE Vec rotate(Vec value) { return vextq_f32(value, value, 1); } // yzwx

// The cross product's operands, yzx and zxy.
PS2_VU_FORCE_INLINE Vec yzx(Vec value) { return vcopyq_laneq_f32(vextq_f32(value, value, 1), 2, value, 0); }
PS2_VU_FORCE_INLINE Vec zxy(Vec value) { return vcopyq_laneq_f32(vextq_f32(value, value, 3), 0, value, 2); }

// The lanes in Mask from value, the others from old.
template <unsigned Mask>
PS2_VU_FORCE_INLINE Vec put(Vec old, Vec value)
{
    if constexpr (Mask == 0xFu)
        return value;
    else if constexpr (std::has_single_bit(Mask))
        return vcopyq_laneq_f32(old, 3 - std::countr_zero(Mask), value, 3 - std::countr_zero(Mask));
    else if constexpr (std::has_single_bit(Mask ^ 0xFu))
        return vcopyq_laneq_f32(value, 3 - std::countr_zero(Mask ^ 0xFu), old, 3 - std::countr_zero(Mask ^ 0xFu));
    else if constexpr (Mask == 0xCu)
        return vreinterpretq_f32_u64(vcopyq_laneq_u64(vreinterpretq_u64_f32(old), 0, vreinterpretq_u64_f32(value), 0));
    else if constexpr (Mask == 0x3u)
        return vreinterpretq_f32_u64(vcopyq_laneq_u64(vreinterpretq_u64_f32(old), 1, vreinterpretq_u64_f32(value), 1));
    else
    {
        const uint32x4_t select = {(Mask & 8u) ? ~0u : 0u, (Mask & 4u) ? ~0u : 0u, (Mask & 2u) ? ~0u : 0u,
                                   (Mask & 1u) ? ~0u : 0u};
        return vbslq_f32(select, value, old);
    }
}

// Infinity and NaN patterns read as the largest number of their sign.
PS2_VU_FORCE_INLINE Vec finite(Vec value)
{
    const int32x4_t positive = vminq_s32(vreinterpretq_s32_f32(value), vdupq_n_s32(0x7F7FFFFF));
    return vreinterpretq_f32_u32(vminq_u32(vreinterpretq_u32_s32(positive), vdupq_n_u32(0xFF7FFFFFu)));
}

// As finite(), and denormals read as zero. Arithmetic flushes those itself.
PS2_VU_FORCE_INLINE Vec normal(Vec value) { return fast::flushDenormals(finite(value)); }

template <int Fraction>
PS2_VU_FORCE_INLINE Vec fromInt(Vec value)
{
    if constexpr (Fraction == 0)
        return vcvtq_f32_s32(vreinterpretq_s32_f32(value));
    else
        return vcvtq_n_f32_s32(vreinterpretq_s32_f32(value), Fraction);
}

template <int Fraction>
PS2_VU_FORCE_INLINE Vec toInt(Vec value)
{
    if constexpr (Fraction == 0)
        return vreinterpretq_f32_s32(vcvtq_s32_f32(value));
    else
        return vreinterpretq_f32_s32(vcvtq_n_s32_f32(value, Fraction));
}

// CLIP's six bits, from the bit patterns: x, y and z beyond +w and beyond -w.
PS2_VU_FORCE_INLINE uint32_t outside(Vec position, Vec limit)
{
    const int32x4_t point = vreinterpretq_s32_f32(position);
    const int32x4_t bound = vmaxq_s32(vreinterpretq_s32_f32(vabsq_f32(splat<3>(limit))), vdupq_n_s32(0x007FFFFF));
    const uint32x4_t above = vcgtq_s32(point, bound);
    const uint32x4_t below = vcgtq_s32(veorq_s32(point, vdupq_n_s32(std::numeric_limits<int32_t>::min())), bound);
    const uint32x4_t aboveBits = {0x01u, 0x04u, 0x10u, 0u}, belowBits = {0x02u, 0x08u, 0x20u, 0u};
    return vaddvq_u32(vorrq_u32(vandq_u32(above, aboveBits), vandq_u32(below, belowBits)));
}
#else
using Vec = __m128;

PS2_VU_FORCE_INLINE Vec load(const void *source) { return _mm_loadu_ps(static_cast<const float *>(source)); }
PS2_VU_FORCE_INLINE void store(void *target, Vec value) { _mm_storeu_ps(static_cast<float *>(target), value); }
PS2_VU_FORCE_INLINE Vec splat(float value) { return _mm_set1_ps(value); }
PS2_VU_FORCE_INLINE Vec splatBits(uint32_t value) { return _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(value))); }
template <int Component>
PS2_VU_FORCE_INLINE Vec splat(Vec value) { return _mm_shuffle_ps(value, value, _MM_SHUFFLE(Component, Component, Component, Component)); }
template <int Component>
PS2_VU_FORCE_INLINE float component(Vec value)
{
    if constexpr (Component == 0)
        return _mm_cvtss_f32(value);
    else
        return _mm_cvtss_f32(splat<Component>(value));
}
template <int Component>
PS2_VU_FORCE_INLINE uint32_t bits(Vec value)
{
    if constexpr (Component == 0)
        return static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(value)));
    else
        return static_cast<uint32_t>(_mm_extract_epi32(_mm_castps_si128(value), Component));
}
template <int Half>
PS2_VU_FORCE_INLINE uint64_t half(Vec value)
{
    if constexpr (Half == 0)
        return static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_castps_si128(value)));
    else
        return static_cast<uint64_t>(_mm_extract_epi64(_mm_castps_si128(value), 1));
}

PS2_VU_FORCE_INLINE Vec add(Vec left, Vec right) { return _mm_add_ps(left, right); }
PS2_VU_FORCE_INLINE Vec sub(Vec left, Vec right) { return _mm_sub_ps(left, right); }
PS2_VU_FORCE_INLINE Vec mul(Vec left, Vec right) { return _mm_mul_ps(left, right); }
#if defined(__aarch64__) || defined(__FMA__)
PS2_VU_FORCE_INLINE Vec madd(Vec acc, Vec left, Vec right) { return fast::productSum<false>(acc, left, right); }
PS2_VU_FORCE_INLINE Vec msub(Vec acc, Vec left, Vec right) { return fast::productSum<true>(acc, left, right); }
#else
// The unit's own modes bring the product into range here.
PS2_VU_FORCE_INLINE Vec madd(Vec acc, Vec left, Vec right) { return add(acc, mul(left, right)); }
PS2_VU_FORCE_INLINE Vec msub(Vec acc, Vec left, Vec right) { return sub(acc, mul(left, right)); }
#endif
#if defined(__aarch64__)
// sse2neon's versions follow NaN rules at best; these keep MAXPS's choice between zeros.
PS2_VU_FORCE_INLINE Vec max(Vec left, Vec right) { return _mm_blendv_ps(right, left, _mm_cmpgt_ps(left, right)); }
PS2_VU_FORCE_INLINE Vec min(Vec left, Vec right) { return _mm_blendv_ps(right, left, _mm_cmplt_ps(left, right)); }
#else
PS2_VU_FORCE_INLINE Vec max(Vec left, Vec right) { return _mm_max_ps(left, right); }
PS2_VU_FORCE_INLINE Vec min(Vec left, Vec right) { return _mm_min_ps(left, right); }
#endif
PS2_VU_FORCE_INLINE Vec abs(Vec value) { return _mm_and_ps(value, splatBits(0x7FFFFFFFu)); }
PS2_VU_FORCE_INLINE Vec rotate(Vec value) { return _mm_shuffle_ps(value, value, _MM_SHUFFLE(0, 3, 2, 1)); }
PS2_VU_FORCE_INLINE Vec yzx(Vec value) { return _mm_shuffle_ps(value, value, _MM_SHUFFLE(3, 0, 2, 1)); }
PS2_VU_FORCE_INLINE Vec zxy(Vec value) { return _mm_shuffle_ps(value, value, _MM_SHUFFLE(3, 1, 0, 2)); }

template <unsigned Mask>
PS2_VU_FORCE_INLINE Vec put(Vec old, Vec value)
{
    if constexpr (Mask == 0xFu)
        return value;
    else
        return _mm_blend_ps(old, value, fast::kReversed[Mask]);
}

PS2_VU_FORCE_INLINE Vec finite(Vec value)
{
    const __m128i positive = _mm_min_epi32(_mm_castps_si128(value), _mm_set1_epi32(0x7F7FFFFF));
    return _mm_castsi128_ps(_mm_min_epu32(positive, _mm_set1_epi32(static_cast<int32_t>(0xFF7FFFFFu))));
}

PS2_VU_FORCE_INLINE Vec normal(Vec value) { return fast::flushDenormals(finite(value)); }

template <int Fraction>
PS2_VU_FORCE_INLINE Vec fromInt(Vec value)
{
    const Vec whole = _mm_cvtepi32_ps(_mm_castps_si128(value));
    if constexpr (Fraction == 0)
        return whole;
    else
        return _mm_mul_ps(whole, _mm_set1_ps(1.0f / static_cast<float>(1 << Fraction)));
}

template <int Fraction>
PS2_VU_FORCE_INLINE Vec toInt(Vec value)
{
    if constexpr (Fraction != 0)
        value = _mm_mul_ps(value, _mm_set1_ps(static_cast<float>(1 << Fraction)));
    // CVTTPS answers INT_MIN for anything out of range; positive values saturate the other way.
    const __m128i large = _mm_castps_si128(_mm_cmpge_ps(value, _mm_set1_ps(2147483648.0f)));
    return _mm_castsi128_ps(_mm_xor_si128(_mm_cvttps_epi32(value), large));
}

PS2_VU_FORCE_INLINE uint32_t outside(Vec position, Vec limit)
{
    static constexpr uint8_t kSpread[8] = {0u, 1u, 4u, 5u, 16u, 17u, 20u, 21u};
    const __m128i point = _mm_castps_si128(position);
    const __m128i bound = _mm_max_epi32(_mm_castps_si128(abs(splat<3>(limit))), _mm_set1_epi32(0x007FFFFF));
    const __m128i sign = _mm_set1_epi32(std::numeric_limits<int32_t>::min());
    const int above = fast::mask(_mm_cmpgt_epi32(point, bound));
    const int below = fast::mask(_mm_cmpgt_epi32(_mm_xor_si128(point, sign), bound));
    return kSpread[above & 7] | static_cast<uint32_t>(kSpread[below & 7]) << 1u;
}
#endif
}

// How a scheduled routine returns: a PC below 0x4000, how it got there, and
// which pipeline state it left, an index into the generated table of states.
inline constexpr uint32_t kNextPc = 0x3FFFu;
inline constexpr uint32_t kNextEnded = 0x4000u;  // the E bit's delay slot issued
inline constexpr uint32_t kNextLeaves = 0x8000u; // the interpreter has to continue
inline constexpr uint32_t kNextChunk = 0xC000u;  // same routine, in another of its functions
inline constexpr uint32_t kNextStateShift = 16u;

// The operands of an FMAC instruction, as registers held them. Its MAC and
// status flags are only worked out when something reads them.
struct FlagSource
{
    simd::Vec fs, ft, acc; // ft is a splat of Q or I for the instructions that use those
    uint32_t upper = 0u;   // none yet if zero
};

// A program's run through scheduled routines, holding what is not in VU1State.
// Cycles count from its start.
struct ScheduledRun
{
    using Vec = simd::Vec;

    ScheduledRun(VU1Interpreter &vu, uint64_t budgetEnd);
    ScheduledRun(const ScheduledRun &) = delete;
    ScheduledRun &operator=(const ScheduledRun &) = delete;

    VU1Interpreter &vu;
    VU1State &state;
    uint8_t *data;
    const uint8_t *code;
    uint64_t base;

    // The clock, with the number of pairs issued in its upper half.
    uint64_t time = 0u;
    uint32_t budget;
    // A loop reaching this cycle leaves the rest to the interpreter.
    uint32_t limit = 0u;
    // How a branch whose delay slot is in another block went: taken, or the target.
    uint32_t branch = 0u;
    // A VI register's value before the last pair wrote it.
    uint32_t backup = 0u;
    // CLIP results, newest in the low bits, with those still in flight included.
    uint64_t clip;
    // The last FMACs, newest first. Those after the first are only kept up near
    // an exit that leaves some in flight.
    FlagSource flags[4]{};
    Vec pendingQ;
    uint32_t pendingDi = 0u;
    Vec pendingP0, pendingP1;

    // XGKICK reads its packet from VU memory over the following cycles. It is
    // only taken from there when the next one starts or the program ends;
    // stores that hit it meanwhile set the old contents aside.
    uint32_t kickAddress = 0u;
    uint32_t kickSize = 0u; // no packet under way if zero
    uint32_t kickIssue = 0u;
    uint32_t nextKickSize = 0u;
    uint32_t overwritten = 0u;
    struct Overwrite
    {
        uint32_t address, cycle;
        uint8_t old[16];
    };
    Overwrite *overwrites;

    PS2_VU_FORCE_INLINE void storing(uint32_t address, uint32_t cycle)
    {
        if (((address - kickAddress) & (PS2_VU1_DATA_SIZE - 1u)) < kickSize) [[unlikely]]
        {
            // A run has at most kMaxBudget cycles, and a cycle at most one store.
            Overwrite &entry = overwrites[overwritten++];
            entry.address = address;
            entry.cycle = cycle;
            std::memcpy(entry.old, data + address, sizeof(entry.old));
        }
    }

    // Wait until PATH1 is free for an XGKICK of the packet at qword; returns
    // the cycles that took. If the packet is malformed, limit drops to zero,
    // which hands the program over before the XGKICK issues.
    uint32_t awaitPath1(uint32_t cycle, uint32_t qword);
    PS2_VU_FORCE_INLINE void kick(uint32_t qword, uint32_t cycle)
    {
        kickAddress = (qword & 0x3FFu) * 16u;
        kickSize = nextKickSize;
        kickIssue = cycle;
    }

    // Send the packet under way to the GIF; returns the cycle it finished at.
    uint32_t finishKick();
};

inline constexpr uint32_t kMaxBudget = 65536u;

// The MAC flags source gives, or the ones from before the program without one.
uint32_t exactMac(const ScheduledRun &run, const FlagSource &source);

// An EFU instruction's result in every lane.
simd::Vec efuResult(uint32_t lower, simd::Vec source);

namespace scheduled
{
using simd::Vec;

// The cycle a pair issues in, some cycles after the clock was last moved on.
PS2_VU_FORCE_INLINE uint32_t cycle(uint64_t time, uint32_t offset = 0u) { return static_cast<uint32_t>(time) + offset; }

// A VI value addresses quadwords; its upper bits can hold anything here.
PS2_VU_FORCE_INLINE uint32_t address(uint32_t qword) { return (qword & 0x3FFu) << 4u; }
PS2_VU_FORCE_INLINE int32_t integer(uint32_t value) { return static_cast<int16_t>(value); }

PS2_VU_FORCE_INLINE uint32_t load16(const uint8_t *source)
{
    uint16_t value;
    std::memcpy(&value, source, sizeof(value));
    return value;
}

PS2_VU_FORCE_INLINE void store32(uint8_t *target, uint32_t value) { std::memcpy(target, &value, sizeof(value)); }

// Only the lanes in Mask, without reading the others back.
template <unsigned Mask>
PS2_VU_FORCE_INLINE void storeLanes(uint8_t *target, Vec value)
{
    if constexpr (Mask == 0xFu)
        simd::store(target, value);
    else
    {
        if constexpr ((Mask & 0xCu) == 0xCu)
        {
            const uint64_t low = simd::half<0>(value);
            std::memcpy(target, &low, sizeof(low));
        }
        else if constexpr ((Mask & 8u) != 0u)
            store32(target, simd::bits<0>(value));
        else if constexpr ((Mask & 4u) != 0u)
            store32(target + 4, simd::bits<1>(value));
        if constexpr ((Mask & 3u) == 3u)
        {
            const uint64_t high = simd::half<1>(value);
            std::memcpy(target + 8, &high, sizeof(high));
        }
        else if constexpr ((Mask & 2u) != 0u)
            store32(target + 8, simd::bits<2>(value));
        else if constexpr ((Mask & 1u) != 0u)
            store32(target + 12, simd::bits<3>(value));
    }
}

// The constant of a pair with the I bit, read from microcode. The compiler
// must not see its value: folding x * 1.0 to x would lose the denormal flush.
PS2_VU_FORCE_INLINE Vec literal(const uint8_t *source)
{
    float value;
    std::memcpy(&value, source, sizeof(value));
    return simd::splat(value);
}

// A division's D and I bits replace the current ones and add to the sticky ones.
PS2_VU_FORCE_INLINE uint32_t landDi(uint32_t status, uint32_t di) { return (status & 0xFCFu) | di | (di << 6u); }

template <int Fsf, int Ftf>
PS2_VU_FORCE_INLINE void divide(Vec fs, Vec ft, Vec &q, uint32_t &di)
{
    const float num = simd::component<Fsf>(fs), den = simd::component<Ftf>(ft);
    if (den == 0.0f) [[unlikely]]
    {
        di = num == 0.0f ? 0x10u : 0x20u;
        q = simd::splatBits(((simd::bits<Fsf>(fs) ^ simd::bits<Ftf>(ft)) & 0x80000000u) | 0x7F7FFFFFu);
        return;
    }
    di = 0u;
    q = simd::splat(num / den);
}

template <int Ftf>
PS2_VU_FORCE_INLINE void squareRoot(Vec ft, Vec &q, uint32_t &di)
{
    const float value = simd::component<Ftf>(ft);
    di = value < 0.0f ? 0x10u : 0u;
    q = simd::splat(std::sqrt(std::fabs(value)));
}

template <int Fsf, int Ftf>
PS2_VU_FORCE_INLINE void divideByRoot(Vec fs, Vec ft, Vec &q, uint32_t &di)
{
    const float num = simd::component<Fsf>(fs), radicand = simd::component<Ftf>(ft);
    const float den = std::sqrt(std::fabs(radicand));
    if (den == 0.0f) [[unlikely]]
    {
        di = num == 0.0f ? 0x10u : 0x20u;
        q = simd::splatBits((simd::bits<Fsf>(fs) & 0x80000000u) | 0x7F7FFFFFu);
        return;
    }
    di = radicand < 0.0f ? 0x10u : 0u;
    q = simd::splat(num / den);
}

// The MAC flags of one instruction, for the reads that follow it in its block.
template <uint32_t Upper>
PS2_VU_FORCE_INLINE uint32_t macFlags(const ScheduledRun &run, Vec fs, Vec ft, Vec acc)
{
    Vec result;
    uint32_t mac, conditions;
    if (fast::fmac<Upper>(fs, ft, acc, result, mac, conditions)) [[likely]]
        return mac;
    return exactMac(run, {fs, ft, acc, Upper});
}
}

// Runs a VU1 program from its current PC through scheduled routines. Returns
// true when its E bit was reached, false when the interpreter has to continue.
bool runScheduled(VU1Interpreter &vu, const uint8_t *code, uint32_t codeSize, uint64_t budgetEnd, const Entry &first);
#endif
}
#endif
