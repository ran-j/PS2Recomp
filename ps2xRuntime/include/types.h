#pragma once

#include <cstdint>

// Inlining hints for hot paths. MSVC has no __attribute__: __forceinline is its always_inline, and it has
// no equivalent of flatten, which is only a hint, so it expands to nothing there.
#if defined(_MSC_VER) && !defined(__clang__)
#define PS2_FORCE_INLINE __forceinline
#define PS2_FLATTEN
#else
#define PS2_FORCE_INLINE inline __attribute__((always_inline))
#define PS2_FLATTEN __attribute__((flatten))
#endif

using usz = size_t;
using uint = unsigned int;
using sint = signed int;
using ull = unsigned long long;

using u64 = uint64_t;
using u32 = uint32_t;
using u16 = uint16_t;
using u8 = uint8_t;

constexpr usz operator ""_kb(ull bytes)
{
	return bytes * 1024;
}

constexpr usz operator ""_mb(ull bytes)
{
	return bytes * 1024 * 1024;
}