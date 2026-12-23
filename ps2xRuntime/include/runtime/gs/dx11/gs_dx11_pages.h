// File: ps2xRuntime/include/runtime/gs/dx11/gs_dx11_pages.h
// 来源：reply_06（r_063421df0364ed08 / rc_bfa01ccd048b2404，4 Neon，COMPLETED）
#pragma once

#include <bit>
#include <cstdint>

inline constexpr uint32_t kGSDx11VramBytes = 4u * 1024u * 1024u;
inline constexpr uint32_t kGSDx11PageBytes = 8192u;
inline constexpr uint32_t kGSDx11PageShift = 13u;
inline constexpr uint32_t kGSDx11PageCount = 512u;
inline constexpr uint32_t kGSDx11PageWords = 8u;

struct GSDx11PageSet
{
    uint64_t words[kGSDx11PageWords]{};

    static constexpr uint32_t pageOfOffset(uint32_t offset) noexcept
    {
        return offset >= kGSDx11VramBytes ? (kGSDx11PageCount - 1u) : (offset >> kGSDx11PageShift);
    }

    constexpr void set(uint32_t page) noexcept
    {
        if (page < kGSDx11PageCount) words[page >> 6u] |= (1ull << (page & 63u));
    }

    constexpr void clear(uint32_t page) noexcept
    {
        if (page < kGSDx11PageCount) words[page >> 6u] &= ~(1ull << (page & 63u));
    }

    constexpr bool test(uint32_t page) const noexcept
    {
        return page < kGSDx11PageCount && ((words[page >> 6u] & (1ull << (page & 63u))) != 0ull);
    }

    constexpr void setAll() noexcept
    {
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i) words[i] = ~0ull;
    }

    constexpr void clearAll() noexcept
    {
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i) words[i] = 0ull;
    }

    constexpr void orWith(const GSDx11PageSet &other) noexcept
    {
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i) words[i] |= other.words[i];
    }

    constexpr GSDx11PageSet unionWith(const GSDx11PageSet &other) const noexcept
    {
        GSDx11PageSet out{};
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i) out.words[i] = words[i] | other.words[i];
        return out;
    }

    constexpr GSDx11PageSet intersect(const GSDx11PageSet &other) const noexcept
    {
        GSDx11PageSet out{};
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i) out.words[i] = words[i] & other.words[i];
        return out;
    }

    constexpr void clearBits(const GSDx11PageSet &mask) noexcept
    {
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i) words[i] &= ~mask.words[i];
    }

    constexpr bool intersects(const GSDx11PageSet &other) const noexcept
    {
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i)
        {
            if ((words[i] & other.words[i]) != 0ull) return true;
        }
        return false;
    }

    constexpr bool isEmpty() const noexcept
    {
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i)
        {
            if (words[i] != 0ull) return false;
        }
        return true;
    }

    constexpr uint32_t count() const noexcept
    {
        uint32_t total = 0u;
        for (uint32_t i = 0; i < kGSDx11PageWords; ++i)
        {
            total += static_cast<uint32_t>(std::popcount(words[i]));
        }
        return total;
    }

    static constexpr GSDx11PageSet pagesForRect(uint32_t baseByte, uint32_t sizeBytes) noexcept
    {
        GSDx11PageSet out{};
        if (sizeBytes == 0u || baseByte >= kGSDx11VramBytes) return out;
        const uint64_t endEx = static_cast<uint64_t>(baseByte) + static_cast<uint64_t>(sizeBytes);
        const uint64_t clamped = endEx > kGSDx11VramBytes ? kGSDx11VramBytes : endEx;
        const uint32_t firstPage = pageOfOffset(baseByte);
        const uint32_t lastPage = pageOfOffset(static_cast<uint32_t>(clamped - 1ull));
        for (uint32_t p = firstPage; p <= lastPage; ++p) out.set(p);
        return out;
    }
};
