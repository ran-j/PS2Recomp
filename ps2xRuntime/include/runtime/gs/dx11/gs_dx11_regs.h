// File: ps2xRuntime/include/runtime/gs/dx11/gs_dx11_regs.h
// 来源：reply_06（r_063421df0364ed08 / rc_bfa01ccd048b2404，4 Neon，COMPLETED）
#pragma once

#include <cstdint>

struct GSDecodedTestReg
{
    bool ate = false;      // bit 0: Alpha Test Enable
    uint8_t atst = 0;      // bits 1..3: Alpha Test Method
    uint8_t aref = 0;      // bits 4..11: Alpha Reference
    uint8_t afail = 0;     // bits 12..13: 0=KEEP,1=FB_ONLY,2=ZB_ONLY,3=RGB_ONLY
    bool date = false;     // bit 14: Destination Alpha Test Enable
    bool datm = false;     // bit 15: Destination Alpha Test Mode
    bool zte = false;      // bit 16: Depth Test Enable
    uint8_t ztst = 0;      // bits 17..18: 0=NEVER,1=ALWAYS,2=GEQUAL,3=GREATER
};

struct GSDecodedAlphaReg
{
    uint8_t a = 0;         // bits 0..1: 0=Cs,1=Cd,2=0,3=reserved
    uint8_t b = 0;         // bits 2..3: 0=Cs,1=Cd,2=0,3=reserved
    uint8_t c = 0;         // bits 4..5: 0=As,1=Ad,2=FIX,3=reserved
    uint8_t d = 0;         // bits 6..7: 0=Cs,1=Cd,2=0,3=reserved
    uint8_t fix = 0;       // bits 32..39: Fixed alpha (0..255)
};

struct GSDecodedClampReg
{
    uint8_t wms = 0;       // bits 0..1: Wrap S
    uint8_t wmt = 0;       // bits 2..3: Wrap T
    uint16_t minu = 0;     // bits 4..13
    uint16_t maxu = 0;     // bits 14..23
    uint16_t minv = 0;     // bits 24..33
    uint16_t maxv = 0;     // bits 34..43
};

struct GSDecodedTex1Reg
{
    bool lcm = false;      // bit 0: LOD Calculation Method
    uint8_t mxl = 0;       // bits 2..4: Max MIP Level
    bool mmag = false;     // bit 5: 0=NEAREST,1=LINEAR
    uint8_t mmin = 0;      // bits 6..8: Min filter
    bool mtba = false;     // bit 9: MIPMAP Base Address auto-calc
    uint8_t l = 0;         // bits 19..20: LOD L
    int16_t k = 0;         // bits 32..43: LOD K (signed 12-bit)
};

constexpr GSDecodedTestReg DecodeTestReg(uint64_t test) noexcept
{
    GSDecodedTestReg r{};
    r.ate = (test & 0x1ull) != 0ull;
    r.atst = static_cast<uint8_t>((test >> 1) & 0x7ull);
    r.aref = static_cast<uint8_t>((test >> 4) & 0xFFull);
    r.afail = static_cast<uint8_t>((test >> 12) & 0x3ull);
    r.date = ((test >> 14) & 0x1ull) != 0ull;
    r.datm = ((test >> 15) & 0x1ull) != 0ull;
    r.zte = ((test >> 16) & 0x1ull) != 0ull;
    r.ztst = static_cast<uint8_t>((test >> 17) & 0x3ull);
    return r;
}

constexpr GSDecodedAlphaReg DecodeAlphaReg(uint64_t alpha) noexcept
{
    GSDecodedAlphaReg r{};
    r.a = static_cast<uint8_t>(alpha & 0x3ull);
    r.b = static_cast<uint8_t>((alpha >> 2) & 0x3ull);
    r.c = static_cast<uint8_t>((alpha >> 4) & 0x3ull);
    r.d = static_cast<uint8_t>((alpha >> 6) & 0x3ull);
    r.fix = static_cast<uint8_t>((alpha >> 32) & 0xFFull);
    return r;
}

constexpr GSDecodedClampReg DecodeClampReg(uint64_t clamp) noexcept
{
    GSDecodedClampReg r{};
    r.wms = static_cast<uint8_t>(clamp & 0x3ull);
    r.wmt = static_cast<uint8_t>((clamp >> 2) & 0x3ull);
    r.minu = static_cast<uint16_t>((clamp >> 4) & 0x3FFull);
    r.maxu = static_cast<uint16_t>((clamp >> 14) & 0x3FFull);
    r.minv = static_cast<uint16_t>((clamp >> 24) & 0x3FFull);
    r.maxv = static_cast<uint16_t>((clamp >> 34) & 0x3FFull);
    return r;
}

constexpr GSDecodedTex1Reg DecodeTex1Reg(uint64_t tex1) noexcept
{
    GSDecodedTex1Reg r{};
    r.lcm = (tex1 & 0x1ull) != 0ull;
    r.mxl = static_cast<uint8_t>((tex1 >> 2) & 0x7ull);
    r.mmag = ((tex1 >> 5) & 0x1ull) != 0ull;
    r.mmin = static_cast<uint8_t>((tex1 >> 6) & 0x7ull);
    r.mtba = ((tex1 >> 9) & 0x1ull) != 0ull;
    r.l = static_cast<uint8_t>((tex1 >> 19) & 0x3ull);
    const uint16_t rawK = static_cast<uint16_t>((tex1 >> 32) & 0xFFFull);
    r.k = (rawK & 0x800u) != 0u ? static_cast<int16_t>(rawK | 0xF000u) : static_cast<int16_t>(rawK);
    return r;
}

constexpr bool DecodeFbaReg(uint64_t fba) noexcept { return (fba & 0x1ull) != 0ull; }
constexpr bool DecodeDtheReg(uint64_t dthe) noexcept { return (dthe & 0x1ull) != 0ull; }
// bit 0: true=CLAMP, false=MASK
constexpr bool DecodeColclampReg(uint64_t colclamp) noexcept { return (colclamp & 0x1ull) != 0ull; }
// bits 0..1: 0=normal, 2=odd masked, 3=even masked
constexpr uint8_t DecodeScanmskReg(uint64_t scanmsk) noexcept { return static_cast<uint8_t>(scanmsk & 0x3ull); }
