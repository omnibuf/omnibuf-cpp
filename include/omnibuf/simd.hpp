#pragma once

#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
#include <immintrin.h>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "omnibuf/utf8.hpp"
#include "omnibuf/varint.hpp"

namespace omnibuf::detail {

[[nodiscard]] inline bool is_ascii_swar(const uint8_t* p, size_t n) noexcept {
  size_t i = 0;
  while (i + 32 <= n) {
    const uint64_t w0 = read_u64_le(p + i);
    const uint64_t w1 = read_u64_le(p + i + 8);
    const uint64_t w2 = read_u64_le(p + i + 16);
    const uint64_t w3 = read_u64_le(p + i + 24);
    if (((w0 | w1 | w2 | w3) & 0x8080808080808080ULL) != 0) return false;
    i += 32;
  }
  while (i + 8 <= n) {
    if ((read_u64_le(p + i) & 0x8080808080808080ULL) != 0) return false;
    i += 8;
  }
  if (i < n && n >= 8) {
    return (read_u64_le(p + n - 8) & 0x8080808080808080ULL) == 0;
  }
  for (; i < n; ++i) {
    if (p[i] >= 0x80u) return false;
  }
  return true;
}

[[nodiscard]] inline bool all_valid_bool_bytes_swar(const uint8_t* p, size_t n) noexcept {
  size_t i = 0;
  while (i + 32 <= n) {
    const uint64_t w0 = read_u64_le(p + i);
    const uint64_t w1 = read_u64_le(p + i + 8);
    const uint64_t w2 = read_u64_le(p + i + 16);
    const uint64_t w3 = read_u64_le(p + i + 24);
    if (((w0 | w1 | w2 | w3) & 0xFEFEFEFEFEFEFEFEULL) != 0) return false;
    i += 32;
  }
  while (i + 8 <= n) {
    if ((read_u64_le(p + i) & 0xFEFEFEFEFEFEFEFEULL) != 0) return false;
    i += 8;
  }
  if (i < n && n >= 8) {
    return (read_u64_le(p + n - 8) & 0xFEFEFEFEFEFEFEFEULL) == 0;
  }
  for (; i < n; ++i) {
    if (p[i] > 1u) return false;
  }
  return true;
}

[[nodiscard]] inline size_t validate_1b_varints_swar(const uint8_t* p, size_t limit) noexcept {
  size_t i = 0;
  while (i + 8 <= limit) {
    if ((read_u64_le(p + i) & 0x0101010101010101ULL) != 0x0101010101010101ULL) break;
    i += 8;
  }
  return i;
}

[[nodiscard]] inline size_t decode_1b_varints_u32_swar(const uint8_t* src,
                                                       uint32_t* dst,
                                                       size_t limit) noexcept {
  size_t i = 0;
  while (i + 8 <= limit) {
    const uint64_t w = read_u64_le(src + i);
    if ((w & 0x0101010101010101ULL) != 0x0101010101010101ULL) break;
    dst[i + 0] = static_cast<uint32_t>((w >> 1) & 0x7Fu);
    dst[i + 1] = static_cast<uint32_t>((w >> 9) & 0x7Fu);
    dst[i + 2] = static_cast<uint32_t>((w >> 17) & 0x7Fu);
    dst[i + 3] = static_cast<uint32_t>((w >> 25) & 0x7Fu);
    dst[i + 4] = static_cast<uint32_t>((w >> 33) & 0x7Fu);
    dst[i + 5] = static_cast<uint32_t>((w >> 41) & 0x7Fu);
    dst[i + 6] = static_cast<uint32_t>((w >> 49) & 0x7Fu);
    dst[i + 7] = static_cast<uint32_t>((w >> 57) & 0x7Fu);
    i += 8;
  }
  return i;
}

[[nodiscard]] inline size_t decode_1b_varints_i32_swar(const uint8_t* src,
                                                       int32_t* dst,
                                                       size_t limit) noexcept {
  size_t i = 0;
  while (i + 8 <= limit) {
    const uint64_t w = read_u64_le(src + i);
    if ((w & 0x0101010101010101ULL) != 0x0101010101010101ULL) break;
    for (size_t k = 0; k < 8; ++k) {
      const uint32_t u = static_cast<uint32_t>((w >> (k * 8 + 1)) & 0x7Fu);
      dst[i + k] = static_cast<int32_t>((u >> 1) ^ (0u - (u & 1u)));
    }
    i += 8;
  }
  return i;
}

#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)

[[nodiscard]] inline bool is_ascii_simd(const uint8_t* p, size_t n) noexcept {
  if (n < 16) return is_ascii_swar(p, n);
  size_t i = 0;
  while (i + 256 <= n) {
    const uint8_t* q = p + i;
    const uint8x16_t a0 = vorrq_u8(vorrq_u8(vld1q_u8(q), vld1q_u8(q + 16)),
                                   vorrq_u8(vld1q_u8(q + 32), vld1q_u8(q + 48)));
    const uint8x16_t a1 = vorrq_u8(vorrq_u8(vld1q_u8(q + 64), vld1q_u8(q + 80)),
                                   vorrq_u8(vld1q_u8(q + 96), vld1q_u8(q + 112)));
    const uint8x16_t a2 = vorrq_u8(vorrq_u8(vld1q_u8(q + 128), vld1q_u8(q + 144)),
                                   vorrq_u8(vld1q_u8(q + 160), vld1q_u8(q + 176)));
    const uint8x16_t a3 = vorrq_u8(vorrq_u8(vld1q_u8(q + 192), vld1q_u8(q + 208)),
                                   vorrq_u8(vld1q_u8(q + 224), vld1q_u8(q + 240)));
    if (vmaxvq_u8(vorrq_u8(vorrq_u8(a0, a1), vorrq_u8(a2, a3))) >= 0x80u) return false;
    i += 256;
  }
  uint8x16_t acc = vdupq_n_u8(0);
  while (i + 64 <= n) {
    const uint8_t* q = p + i;
    acc = vorrq_u8(acc, vorrq_u8(vorrq_u8(vld1q_u8(q), vld1q_u8(q + 16)),
                                 vorrq_u8(vld1q_u8(q + 32), vld1q_u8(q + 48))));
    i += 64;
  }
  while (i + 16 <= n) {
    acc = vorrq_u8(acc, vld1q_u8(p + i));
    i += 16;
  }
  if (i < n) {
    acc = vorrq_u8(acc, vld1q_u8(p + n - 16));
  }
  return vmaxvq_u8(acc) < 0x80u;
}

[[nodiscard]] inline bool all_valid_bool_bytes(const uint8_t* p, size_t n) noexcept {
  if (n < 16) return all_valid_bool_bytes_swar(p, n);
  size_t i = 0;
  while (i + 256 <= n) {
    const uint8_t* q = p + i;
    const uint8x16_t a0 = vorrq_u8(vorrq_u8(vld1q_u8(q), vld1q_u8(q + 16)),
                                   vorrq_u8(vld1q_u8(q + 32), vld1q_u8(q + 48)));
    const uint8x16_t a1 = vorrq_u8(vorrq_u8(vld1q_u8(q + 64), vld1q_u8(q + 80)),
                                   vorrq_u8(vld1q_u8(q + 96), vld1q_u8(q + 112)));
    const uint8x16_t a2 = vorrq_u8(vorrq_u8(vld1q_u8(q + 128), vld1q_u8(q + 144)),
                                   vorrq_u8(vld1q_u8(q + 160), vld1q_u8(q + 176)));
    const uint8x16_t a3 = vorrq_u8(vorrq_u8(vld1q_u8(q + 192), vld1q_u8(q + 208)),
                                   vorrq_u8(vld1q_u8(q + 224), vld1q_u8(q + 240)));
    if (vmaxvq_u8(vorrq_u8(vorrq_u8(a0, a1), vorrq_u8(a2, a3))) > 1u) return false;
    i += 256;
  }
  uint8x16_t acc = vdupq_n_u8(0);
  while (i + 64 <= n) {
    const uint8_t* q = p + i;
    acc = vorrq_u8(acc, vorrq_u8(vorrq_u8(vld1q_u8(q), vld1q_u8(q + 16)),
                                 vorrq_u8(vld1q_u8(q + 32), vld1q_u8(q + 48))));
    i += 64;
  }
  while (i + 16 <= n) {
    acc = vorrq_u8(acc, vld1q_u8(p + i));
    i += 16;
  }
  if (i < n) {
    acc = vorrq_u8(acc, vld1q_u8(p + n - 16));
  }
  return vmaxvq_u8(acc) <= 1u;
}

[[nodiscard]] inline size_t validate_1b_varints_prefix(const uint8_t* p, size_t limit) noexcept {
  if (limit < 16) return validate_1b_varints_swar(p, limit);
  const uint8x16_t v01 = vdupq_n_u8(1u);
  size_t i = 0;
  while (i + 64 <= limit) {
    const uint8_t* q = p + i;
    const uint8x16_t a = vandq_u8(vandq_u8(vld1q_u8(q), vld1q_u8(q + 16)),
                                  vandq_u8(vld1q_u8(q + 32), vld1q_u8(q + 48)));
    if (vminvq_u8(vandq_u8(a, v01)) == 0u) break;
    i += 64;
  }
  while (i + 16 <= limit) {
    if (vminvq_u8(vandq_u8(vld1q_u8(p + i), v01)) == 0u) break;
    i += 16;
  }
  return i + validate_1b_varints_swar(p + i, limit - i);
}

[[nodiscard]] inline size_t decode_1b_varints_u32(const uint8_t* src,
                                                  uint32_t* dst,
                                                  size_t limit) noexcept {
  if (limit < 16) return decode_1b_varints_u32_swar(src, dst, limit);
  const uint8x16_t v01 = vdupq_n_u8(1u);
  size_t i = 0;
  while (i + 16 <= limit) {
    const uint8x16_t v = vld1q_u8(src + i);
    if (vminvq_u8(vandq_u8(v, v01)) == 0u) break;
    const uint8x16_t u = vshrq_n_u8(v, 1);
    const uint16x8_t lo16 = vmovl_u8(vget_low_u8(u));
    const uint16x8_t hi16 = vmovl_u8(vget_high_u8(u));
    vst1q_u32(dst + i, vmovl_u16(vget_low_u16(lo16)));
    vst1q_u32(dst + i + 4, vmovl_u16(vget_high_u16(lo16)));
    vst1q_u32(dst + i + 8, vmovl_u16(vget_low_u16(hi16)));
    vst1q_u32(dst + i + 12, vmovl_u16(vget_high_u16(hi16)));
    i += 16;
  }
  return i + decode_1b_varints_u32_swar(src + i, dst + i, limit - i);
}

[[nodiscard]] inline size_t decode_1b_varints_i32(const uint8_t* src,
                                                  int32_t* dst,
                                                  size_t limit) noexcept {
  if (limit < 16) return decode_1b_varints_i32_swar(src, dst, limit);
  const uint8x16_t v01 = vdupq_n_u8(1u);
  size_t i = 0;
  while (i + 16 <= limit) {
    const uint8x16_t v = vld1q_u8(src + i);
    if (vminvq_u8(vandq_u8(v, v01)) == 0u) break;
    const uint8x16_t u = vshrq_n_u8(v, 1);
    const int8x16_t mask = vnegq_s8(vreinterpretq_s8_u8(vandq_u8(u, v01)));
    const int8x16_t s8 = veorq_s8(vreinterpretq_s8_u8(vshrq_n_u8(u, 1)), mask);
    const int16x8_t lo16 = vmovl_s8(vget_low_s8(s8));
    const int16x8_t hi16 = vmovl_s8(vget_high_s8(s8));
    vst1q_s32(dst + i, vmovl_s16(vget_low_s16(lo16)));
    vst1q_s32(dst + i + 4, vmovl_s16(vget_high_s16(lo16)));
    vst1q_s32(dst + i + 8, vmovl_s16(vget_low_s16(hi16)));
    vst1q_s32(dst + i + 12, vmovl_s16(vget_high_s16(hi16)));
    i += 16;
  }
  return i + decode_1b_varints_i32_swar(src + i, dst + i, limit - i);
}

#elif defined(__AVX2__) || \
    ((defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__)))

#if !defined(__AVX2__)
#define OMNIBUF_SIMD_TARGET_AVX2 [[gnu::target("avx2")]]
#else
#define OMNIBUF_SIMD_TARGET_AVX2
#endif

OMNIBUF_SIMD_TARGET_AVX2 [[nodiscard]] inline bool is_ascii_avx2(const uint8_t* p,
                                                                 size_t n) noexcept {
  size_t i = 0;
  while (i + 128 <= n) {
    const uint8_t* q = p + i;
    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q));
    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 32));
    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 64));
    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 96));
    if (_mm256_movemask_epi8(
            _mm256_or_si256(_mm256_or_si256(v0, v1), _mm256_or_si256(v2, v3))) != 0) {
      return false;
    }
    i += 128;
  }
  __m256i acc = _mm256_setzero_si256();
  while (i + 32 <= n) {
    acc = _mm256_or_si256(acc, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)));
    i += 32;
  }
  if (i < n) {
    acc = _mm256_or_si256(acc, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + n - 32)));
  }
  return _mm256_movemask_epi8(acc) == 0;
}

OMNIBUF_SIMD_TARGET_AVX2 [[nodiscard]] inline bool all_valid_bool_bytes_avx2(
    const uint8_t* p, size_t n) noexcept {
  const __m256i mask_fe = _mm256_set1_epi8(static_cast<char>(0xFEu));
  size_t i = 0;
  while (i + 128 <= n) {
    const uint8_t* q = p + i;
    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q));
    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 32));
    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 64));
    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 96));
    const __m256i ored = _mm256_or_si256(_mm256_or_si256(v0, v1), _mm256_or_si256(v2, v3));
    if (_mm256_testz_si256(ored, mask_fe) == 0) return false;
    i += 128;
  }
  __m256i acc = _mm256_setzero_si256();
  while (i + 32 <= n) {
    acc = _mm256_or_si256(acc, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)));
    i += 32;
  }
  if (i < n) {
    acc = _mm256_or_si256(acc, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + n - 32)));
  }
  return _mm256_testz_si256(acc, mask_fe) != 0;
}

OMNIBUF_SIMD_TARGET_AVX2 [[nodiscard]] inline size_t validate_1b_varints_avx2(
    const uint8_t* p, size_t limit) noexcept {
  size_t i = 0;
  while (i + 128 <= limit) {
    const uint8_t* q = p + i;
    const __m256i a = _mm256_and_si256(
        _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(q)),
                         _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 32))),
        _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 64)),
                         _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 96))));
    if (_mm256_movemask_epi8(_mm256_slli_epi16(a, 7)) != -1) break;
    i += 128;
  }
  while (i + 32 <= limit) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
    if (_mm256_movemask_epi8(_mm256_slli_epi16(v, 7)) != -1) break;
    i += 32;
  }
  return i + validate_1b_varints_swar(p + i, limit - i);
}

OMNIBUF_SIMD_TARGET_AVX2 [[nodiscard]] inline size_t decode_1b_varints_u32_avx2(
    const uint8_t* src, uint32_t* dst, size_t limit) noexcept {
  const __m256i v7f = _mm256_set1_epi8(0x7F);
  size_t i = 0;
  while (i + 32 <= limit) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
    if (_mm256_movemask_epi8(_mm256_slli_epi16(v, 7)) != -1) break;
    const __m256i u = _mm256_and_si256(_mm256_srli_epi16(v, 1), v7f);
    const __m128i lo = _mm256_castsi256_si128(u);
    const __m128i hi = _mm256_extracti128_si256(u, 1);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), _mm256_cvtepu8_epi32(lo));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 8),
                        _mm256_cvtepu8_epi32(_mm_srli_si128(lo, 8)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 16), _mm256_cvtepu8_epi32(hi));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 24),
                        _mm256_cvtepu8_epi32(_mm_srli_si128(hi, 8)));
    i += 32;
  }
  return i + decode_1b_varints_u32_swar(src + i, dst + i, limit - i);
}

OMNIBUF_SIMD_TARGET_AVX2 [[nodiscard]] inline size_t decode_1b_varints_i32_avx2(
    const uint8_t* src, int32_t* dst, size_t limit) noexcept {
  const __m256i v7f = _mm256_set1_epi8(0x7F);
  const __m256i v3f = _mm256_set1_epi8(0x3F);
  const __m256i v01 = _mm256_set1_epi8(0x01);
  const __m256i zero = _mm256_setzero_si256();
  size_t i = 0;
  while (i + 32 <= limit) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
    if (_mm256_movemask_epi8(_mm256_slli_epi16(v, 7)) != -1) break;
    const __m256i u = _mm256_and_si256(_mm256_srli_epi16(v, 1), v7f);
    const __m256i mask = _mm256_sub_epi8(zero, _mm256_and_si256(u, v01));
    const __m256i s8 = _mm256_xor_si256(_mm256_and_si256(_mm256_srli_epi16(u, 1), v3f), mask);
    const __m128i lo = _mm256_castsi256_si128(s8);
    const __m128i hi = _mm256_extracti128_si256(s8, 1);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), _mm256_cvtepi8_epi32(lo));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 8),
                        _mm256_cvtepi8_epi32(_mm_srli_si128(lo, 8)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 16), _mm256_cvtepi8_epi32(hi));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 24),
                        _mm256_cvtepi8_epi32(_mm_srli_si128(hi, 8)));
    i += 32;
  }
  return i + decode_1b_varints_i32_swar(src + i, dst + i, limit - i);
}

#undef OMNIBUF_SIMD_TARGET_AVX2

[[nodiscard]] inline bool is_ascii_simd(const uint8_t* p, size_t n) noexcept {
  if (n >= 32) {
#if defined(__AVX2__)
    return is_ascii_avx2(p, n);
#else
    if (x86_utf8_simd_level() >= 2) return is_ascii_avx2(p, n);
#endif
  }
  return is_ascii_swar(p, n);
}

[[nodiscard]] inline bool all_valid_bool_bytes(const uint8_t* p, size_t n) noexcept {
  if (n >= 32) {
#if defined(__AVX2__)
    return all_valid_bool_bytes_avx2(p, n);
#else
    if (x86_utf8_simd_level() >= 2) return all_valid_bool_bytes_avx2(p, n);
#endif
  }
  return all_valid_bool_bytes_swar(p, n);
}

[[nodiscard]] inline size_t validate_1b_varints_prefix(const uint8_t* p, size_t limit) noexcept {
  if (limit >= 32) {
#if defined(__AVX2__)
    return validate_1b_varints_avx2(p, limit);
#else
    if (x86_utf8_simd_level() >= 2) return validate_1b_varints_avx2(p, limit);
#endif
  }
  return validate_1b_varints_swar(p, limit);
}

[[nodiscard]] inline size_t decode_1b_varints_u32(const uint8_t* src,
                                                  uint32_t* dst,
                                                  size_t limit) noexcept {
  if (limit >= 32) {
#if defined(__AVX2__)
    return decode_1b_varints_u32_avx2(src, dst, limit);
#else
    if (x86_utf8_simd_level() >= 2) return decode_1b_varints_u32_avx2(src, dst, limit);
#endif
  }
  return decode_1b_varints_u32_swar(src, dst, limit);
}

[[nodiscard]] inline size_t decode_1b_varints_i32(const uint8_t* src,
                                                  int32_t* dst,
                                                  size_t limit) noexcept {
  if (limit >= 32) {
#if defined(__AVX2__)
    return decode_1b_varints_i32_avx2(src, dst, limit);
#else
    if (x86_utf8_simd_level() >= 2) return decode_1b_varints_i32_avx2(src, dst, limit);
#endif
  }
  return decode_1b_varints_i32_swar(src, dst, limit);
}

#else

[[nodiscard]] inline bool is_ascii_simd(const uint8_t* p, size_t n) noexcept {
  return is_ascii_swar(p, n);
}

[[nodiscard]] inline bool all_valid_bool_bytes(const uint8_t* p, size_t n) noexcept {
  return all_valid_bool_bytes_swar(p, n);
}

[[nodiscard]] inline size_t validate_1b_varints_prefix(const uint8_t* p, size_t limit) noexcept {
  return validate_1b_varints_swar(p, limit);
}

[[nodiscard]] inline size_t decode_1b_varints_u32(const uint8_t* src,
                                                  uint32_t* dst,
                                                  size_t limit) noexcept {
  return decode_1b_varints_u32_swar(src, dst, limit);
}

[[nodiscard]] inline size_t decode_1b_varints_i32(const uint8_t* src,
                                                  int32_t* dst,
                                                  size_t limit) noexcept {
  return decode_1b_varints_i32_swar(src, dst, limit);
}

#endif

}  // namespace omnibuf::detail
