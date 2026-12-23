// File: ps2xRuntime/src/lib/gs/gs_cpu_opt_avx2.cpp
// R6-D8：独立 /arch:AVX2（MSVC）/ -mavx2（GCC）编译单元。
// 1) 仅当 ProbeCpuAvx2Support() && PS2X_CPU_AVX2!=0 && PS2X_CPU_AVX2_KERNEL=1 全部满足后经函数指针调用。
// 2) 不接触任何 VU/GS 架构状态位（CLIP/VI/Q/R/MAC/STATUS），不支持指令或非 8 对齐尾部直接走标量。
// 3) CMake 强制 SKIP_UNITY_BUILD_INCLUSION TRUE，避免 VEX 指令泄漏进 x86-64-v2 基线 TU。
#include <cstdint>

#if defined(PS2X_COMPILED_WITH_AVX2) && (defined(__AVX2__) || (defined(_MSC_VER) && defined(__AVX2__)))
#include <immintrin.h>
#endif

namespace ps2x::gs::cpu
{

void FillCt32Span32Avx2(uint32_t *dst, uint32_t count, uint32_t rgba) noexcept
{
    uint32_t i = 0u;
#if defined(PS2X_COMPILED_WITH_AVX2) && (defined(__AVX2__) || (defined(_MSC_VER) && defined(__AVX2__)))
    if (count >= 8u)
    {
        const __m256i v = _mm256_set1_epi32(static_cast<int>(rgba));
        // 每次写入 8 个 uint32_t（32 字节）；PS2 CT32 8x8 连续块（64 像素）恰好 8 轮无尾部。
        for (; i + 8u <= count; i += 8u)
        {
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), v);
        }
    }
#endif
    for (; i < count; ++i)
    {
        dst[i] = rgba;
    }
}

// 线性 RGBA32 固定因子 Alpha 混合内核（Present 双 CRT 合成或宿主线性帧缓冲混合）：
// 公式与标量对照逐位一致：out_c = (src_c * factor + dst_c * (255 - factor)) / 255
// Alpha 通道：preserveDstAlpha==true 保留 dst[3]，否则取 src[3]（对应 PMODE.AMOD）。
void BlendLinearRgba8Span32Avx2(uint8_t *dstRgba,
                                const uint8_t *srcRgba,
                                uint32_t pixelCount,
                                uint8_t factor,
                                bool preserveDstAlpha) noexcept
{
    uint32_t i = 0u;
#if defined(PS2X_COMPILED_WITH_AVX2) && (defined(__AVX2__) || (defined(_MSC_VER) && defined(__AVX2__)))
    if (pixelCount >= 8u)
    {
        const uint16_t f16 = static_cast<uint16_t>(factor);
        const uint16_t invF16 = static_cast<uint16_t>(255u - factor);
        const __m256i vFactor = _mm256_set1_epi16(static_cast<short>(f16));
        const __m256i vInvFactor = _mm256_set1_epi16(static_cast<short>(invF16));
        const __m256i vOne = _mm256_set1_epi16(1);
        const __m256i vZero = _mm256_setzero_si256();
        // 写回掩码：仅替换每像素第 3 字节（Alpha）为 dst 或 src 原值
        const __m256i vAlphaMask = _mm256_set1_epi32(static_cast<int>(0xFF000000u));

        // 每轮处理 8 像素（32 字节），拆为两个 128-bit lane 的 16-bit 无符号通道运算
        for (; i + 8u <= pixelCount; i += 8u)
        {
            const __m256i src8 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(srcRgba + i * 4u));
            const __m256i dst8 = _mm256_loadu_si256(reinterpret_cast<__m256i *>(dstRgba + i * 4u));

            // lane 内 8->16 位零扩展，packus 时还原原始像素顺序
            const __m256i srcLo = _mm256_unpacklo_epi8(src8, vZero);
            const __m256i srcHi = _mm256_unpackhi_epi8(src8, vZero);
            const __m256i dstLo = _mm256_unpacklo_epi8(dst8, vZero);
            const __m256i dstHi = _mm256_unpackhi_epi8(dst8, vZero);

            // 最大值 255*255 = 65025，无符号 16-bit 不溢出
            const __m256i sumLo = _mm256_add_epi16(_mm256_mullo_epi16(srcLo, vFactor),
                                                   _mm256_mullo_epi16(dstLo, vInvFactor));
            const __m256i sumHi = _mm256_add_epi16(_mm256_mullo_epi16(srcHi, vFactor),
                                                   _mm256_mullo_epi16(dstHi, vInvFactor));

            // 精确 /255 恒等式：((x + 1 + (x >> 8)) >> 8) 对全部 0 <= x <= 65025 与 x / 255 逐位一致
            const __m256i resLo = _mm256_srli_epi16(
                _mm256_add_epi16(_mm256_add_epi16(sumLo, vOne), _mm256_srli_epi16(sumLo, 8)), 8);
            const __m256i resHi = _mm256_srli_epi16(
                _mm256_add_epi16(_mm256_add_epi16(sumHi, vOne), _mm256_srli_epi16(sumHi, 8)), 8);

            const __m256i blendedRgb = _mm256_packus_epi16(resLo, resHi);
            const __m256i alphaSrc = preserveDstAlpha ? dst8 : src8;
            const __m256i out8 = _mm256_or_si256(_mm256_andnot_si256(vAlphaMask, blendedRgb),
                                                 _mm256_and_si256(vAlphaMask, alphaSrc));
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dstRgba + i * 4u), out8);
        }
    }
#endif
    // 不足 8 像素尾部走标量回退
    const uint32_t f = static_cast<uint32_t>(factor);
    const uint32_t invF = 255u - f;
    for (; i < pixelCount; ++i)
    {
        const uint8_t *s = srcRgba + i * 4u;
        uint8_t *d = dstRgba + i * 4u;
        d[0] = static_cast<uint8_t>((static_cast<uint32_t>(s[0]) * f + static_cast<uint32_t>(d[0]) * invF) / 255u);
        d[1] = static_cast<uint8_t>((static_cast<uint32_t>(s[1]) * f + static_cast<uint32_t>(d[1]) * invF) / 255u);
        d[2] = static_cast<uint8_t>((static_cast<uint32_t>(s[2]) * f + static_cast<uint32_t>(d[2]) * invF) / 255u);
        d[3] = preserveDstAlpha ? d[3] : s[3];
    }
}

} // namespace ps2x::gs::cpu
