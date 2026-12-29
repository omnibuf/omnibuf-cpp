#pragma once

#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
#include <immintrin.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include "omnibuf/varint.hpp"

namespace omnibuf {

namespace detail {

// Scalar RFC 3629 UTF-8 validator used for tiny non-ASCII strings (<= 16 bytes)
// and architectures without SIMD table-lookup instructions.
[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_scalar(const uint8_t* p,
                                                                size_t n) noexcept {
  size_t i = 0;
  while (i < n) {
    while (i + 8 <= n) {
      const uint64_t w = read_u64_le(p + i);
      if ((w & 0x8080808080808080ULL) == 0) {
        i += 8;
        continue;
      }
      break;
    }
    while (i < n && p[i] < 0x80u) {
      ++i;
    }
    if (i >= n) break;

    const uint8_t b0 = p[i];
    if (b0 < 0xC2u) {
      // 0x80..0xBF continuation byte or 0xC0..0xC1 overlong 2-byte starter
      return false;
    }
    if (b0 <= 0xDFu) {
      if (i + 2 > n) return false;
      const uint8_t b1 = p[i + 1];
      if ((b1 & 0xC0u) != 0x80u) return false;
      i += 2;
      continue;
    }
    if (b0 <= 0xEFu) {
      if (i + 3 > n) return false;
      const uint8_t b1 = p[i + 1];
      const uint8_t b2 = p[i + 2];
      if ((b2 & 0xC0u) != 0x80u) return false;
      if (b0 == 0xE0u) {
        if (b1 < 0xA0u || b1 > 0xBFu) return false;
      } else if (b0 == 0xEDu) {
        if (b1 < 0x80u || b1 > 0x9Fu) return false;
      } else {
        if ((b1 & 0xC0u) != 0x80u) return false;
      }
      i += 3;
      continue;
    }
    if (b0 <= 0xF4u) {
      if (i + 4 > n) return false;
      const uint8_t b1 = p[i + 1];
      const uint8_t b2 = p[i + 2];
      const uint8_t b3 = p[i + 3];
      if ((b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
      if (b0 == 0xF0u) {
        if (b1 < 0x90u || b1 > 0xBFu) return false;
      } else if (b0 == 0xF4u) {
        if (b1 < 0x80u || b1 > 0x8Fu) return false;
      } else {
        if ((b1 & 0xC0u) != 0x80u) return false;
      }
      i += 4;
      continue;
    }
    return false;
  }
  return true;
}

#if ((defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)) || \
    defined(__AVX2__) || defined(__SSSE3__) ||                              \
    ((defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__)))

// Keiser-Lemire UTF-8 lookup tables (16-byte NEON VTBL / x86 PSHUFB).
alignas(16) inline constexpr uint8_t kUtf8B1Hi16[16] = {
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,  // 0x0_..0x7_ (ASCII)
    0x80, 0x80, 0x80, 0x80,                          // 0x8_..0xB_ (continuation)
    0x21, 0x01,                                      // 0xC_, 0xD_ (2-byte lead)
    0x15,                                            // 0xE_ (3-byte lead)
    0x49,                                            // 0xF_ (4-byte lead)
};

alignas(16) inline constexpr uint8_t kUtf8B1Lo16[16] = {
    0xE7, 0xA3, 0x83, 0x83, 0x8B, 0xCB, 0xCB, 0xCB,  // _0.._7
    0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xDB, 0xCB, 0xCB,  // _8.._F
};

alignas(16) inline constexpr uint8_t kUtf8B2Hi16[16] = {
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,  // 0x0_..0x7_ (ASCII)
    0xE6, 0xAE, 0xBA, 0xBA,                          // 0x8_..0xB_ (continuation)
    0x01, 0x01, 0x01, 0x01,                          // 0xC_..0xF_ (lead)
};

alignas(16) inline constexpr uint8_t kUtf8Incomplete16[16] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xEF, 0xDF, 0xBF,
};

#endif

#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)

// Keiser-Lemire 16-byte NEON UTF-8 validator.
[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_simd_neon(const uint8_t* p,
                                                                   size_t n) noexcept {
  const uint8x16_t lut_b1_hi = vld1q_u8(kUtf8B1Hi16);
  const uint8x16_t lut_b1_lo = vld1q_u8(kUtf8B1Lo16);
  const uint8x16_t lut_b2_hi = vld1q_u8(kUtf8B2Hi16);
  const uint8x16_t v_incomplete = vld1q_u8(kUtf8Incomplete16);
  const uint8x16_t v_0f = vdupq_n_u8(0x0Fu);
  const uint8x16_t v_80 = vdupq_n_u8(0x80u);
  const uint8x16_t v_e0 = vdupq_n_u8(0xE0u);
  const uint8x16_t v_f0 = vdupq_n_u8(0xF0u);
  const uint8x16_t zero = vdupq_n_u8(0u);

  uint8x16_t prev = zero;
  uint8x16_t prev_incomplete = zero;
  uint8x16_t err = zero;

  size_t i = 0;
  while (i + 16 <= n) {
    const uint8x16_t cur = vld1q_u8(p + i);
    if (vmaxvq_u8(cur) < 0x80u) {
      err = vorrq_u8(err, prev_incomplete);
      prev = cur;
      prev_incomplete = zero;
      i += 16;
      continue;
    }
    const uint8x16_t prev1 = vextq_u8(prev, cur, 15);
    const uint8x16_t prev2 = vextq_u8(prev, cur, 14);
    const uint8x16_t prev3 = vextq_u8(prev, cur, 13);

    const uint8x16_t sc = vandq_u8(
        vandq_u8(vqtbl1q_u8(lut_b1_hi, vshrq_n_u8(prev1, 4)),
                 vqtbl1q_u8(lut_b1_lo, vandq_u8(prev1, v_0f))),
        vqtbl1q_u8(lut_b2_hi, vshrq_n_u8(cur, 4)));
    const uint8x16_t is34 =
        vandq_u8(vorrq_u8(vcgeq_u8(prev2, v_e0), vcgeq_u8(prev3, v_f0)), v_80);
    err = vorrq_u8(err, veorq_u8(sc, is34));

    prev = cur;
    prev_incomplete = vqsubq_u8(cur, v_incomplete);
    i += 16;
  }

  const size_t rem = n - i;
  if (rem > 0) {
    uint8_t tail[16] = {};
    std::memcpy(tail, p + i, rem);
    const uint8x16_t cur = vld1q_u8(tail);
    const uint8x16_t prev1 = vextq_u8(prev, cur, 15);
    const uint8x16_t prev2 = vextq_u8(prev, cur, 14);
    const uint8x16_t prev3 = vextq_u8(prev, cur, 13);

    const uint8x16_t sc = vandq_u8(
        vandq_u8(vqtbl1q_u8(lut_b1_hi, vshrq_n_u8(prev1, 4)),
                 vqtbl1q_u8(lut_b1_lo, vandq_u8(prev1, v_0f))),
        vqtbl1q_u8(lut_b2_hi, vshrq_n_u8(cur, 4)));
    const uint8x16_t is34 =
        vandq_u8(vorrq_u8(vcgeq_u8(prev2, v_e0), vcgeq_u8(prev3, v_f0)), v_80);
    err = vorrq_u8(err, veorq_u8(sc, is34));
  } else {
    err = vorrq_u8(err, prev_incomplete);
  }

  return vmaxvq_u8(err) == 0u;
}

[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_long(const uint8_t* p,
                                                              size_t n) noexcept {
  if (n <= 16) {
    return is_valid_utf8_scalar(p, n);
  }
  if (n <= 32) {
    const uint8x16_t v0 = vld1q_u8(p);
    const uint8x16_t v1 = vld1q_u8(p + n - 16);
    if (vmaxvq_u8(vorrq_u8(v0, v1)) < 0x80u) [[likely]] {
      return true;
    }
    return is_valid_utf8_simd_neon(p, n);
  }
  if (n <= 64) {
    const uint8x16_t v0 = vld1q_u8(p);
    const uint8x16_t v1 = vld1q_u8(p + 16);
    const uint8x16_t v2 = vld1q_u8(p + n - 32);
    const uint8x16_t v3 = vld1q_u8(p + n - 16);
    if (vmaxvq_u8(vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3))) < 0x80u) [[likely]] {
      return true;
    }
    return is_valid_utf8_simd_neon(p, n);
  }

  size_t i = 0;
  // 256-byte unrolled NEON ASCII scan (1 horizontal max per 256 bytes).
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
    if (vmaxvq_u8(vorrq_u8(vorrq_u8(a0, a1), vorrq_u8(a2, a3))) >= 0x80u) {
      return is_valid_utf8_simd_neon(p + i, n - i);
    }
    i += 256;
  }
  while (i + 64 <= n) {
    const uint8_t* q = p + i;
    const uint8x16_t ored = vorrq_u8(vorrq_u8(vld1q_u8(q), vld1q_u8(q + 16)),
                                     vorrq_u8(vld1q_u8(q + 32), vld1q_u8(q + 48)));
    if (vmaxvq_u8(ored) >= 0x80u) {
      return is_valid_utf8_simd_neon(p + i, n - i);
    }
    i += 64;
  }
  if (i < n) {
    const uint8_t* q = p + n - 64;
    const uint8x16_t ored = vorrq_u8(vorrq_u8(vld1q_u8(q), vld1q_u8(q + 16)),
                                     vorrq_u8(vld1q_u8(q + 32), vld1q_u8(q + 48)));
    if (vmaxvq_u8(ored) >= 0x80u) {
      return is_valid_utf8_simd_neon(p + i, n - i);
    }
  }
  return true;
}

#elif defined(__AVX2__) || \
    ((defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__)))

alignas(32) inline constexpr uint8_t kUtf8B1Hi32[32] = {
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x80, 0x80, 0x80, 0x80, 0x21, 0x01, 0x15, 0x49,
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x80, 0x80, 0x80, 0x80, 0x21, 0x01, 0x15, 0x49,
};

alignas(32) inline constexpr uint8_t kUtf8B1Lo32[32] = {
    0xE7, 0xA3, 0x83, 0x83, 0x8B, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xDB, 0xCB, 0xCB,
    0xE7, 0xA3, 0x83, 0x83, 0x8B, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xDB, 0xCB, 0xCB,
};

alignas(32) inline constexpr uint8_t kUtf8B2Hi32[32] = {
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xE6, 0xAE, 0xBA, 0xBA, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xE6, 0xAE, 0xBA, 0xBA, 0x01, 0x01, 0x01, 0x01,
};

alignas(32) inline constexpr uint8_t kUtf8Incomplete32[32] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xEF, 0xDF, 0xBF,
};

#if !defined(__AVX2__)
#define OMNIBUF_TARGET_AVX2 [[gnu::target("avx2")]]
#define OMNIBUF_TARGET_SSSE3 [[gnu::target("ssse3")]]
#else
#define OMNIBUF_TARGET_AVX2
#define OMNIBUF_TARGET_SSSE3
#endif

// Keiser-Lemire 32-byte AVX2 UTF-8 validator.
OMNIBUF_TARGET_AVX2 [[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_simd_avx2(
    const uint8_t* p, size_t n) noexcept {
  const __m256i lut_b1_hi = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(kUtf8B1Hi32));
  const __m256i lut_b1_lo = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(kUtf8B1Lo32));
  const __m256i lut_b2_hi = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(kUtf8B2Hi32));
  const __m256i v_incomplete =
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(kUtf8Incomplete32));
  const __m256i v_0f = _mm256_set1_epi8(0x0F);
  const __m256i v_80 = _mm256_set1_epi8(static_cast<char>(0x80u));
  const __m256i v_df = _mm256_set1_epi8(static_cast<char>(0xDFu));
  const __m256i v_ef = _mm256_set1_epi8(static_cast<char>(0xEFu));
  const __m256i zero = _mm256_setzero_si256();

  __m256i prev = zero;
  __m256i prev_incomplete = zero;
  __m256i err = zero;

  size_t i = 0;
  while (i + 32 <= n) {
    const __m256i cur = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
    if (_mm256_movemask_epi8(cur) == 0) {
      err = _mm256_or_si256(err, prev_incomplete);
      prev = cur;
      prev_incomplete = zero;
      i += 32;
      continue;
    }
    const __m256i prev_hi_cur_lo = _mm256_permute2x128_si256(prev, cur, 0x21);
    const __m256i prev1 = _mm256_alignr_epi8(cur, prev_hi_cur_lo, 15);
    const __m256i prev2 = _mm256_alignr_epi8(cur, prev_hi_cur_lo, 14);
    const __m256i prev3 = _mm256_alignr_epi8(cur, prev_hi_cur_lo, 13);

    const __m256i p1_hi = _mm256_and_si256(_mm256_srli_epi16(prev1, 4), v_0f);
    const __m256i p1_lo = _mm256_and_si256(prev1, v_0f);
    const __m256i c_hi = _mm256_and_si256(_mm256_srli_epi16(cur, 4), v_0f);

    const __m256i sc = _mm256_and_si256(
        _mm256_and_si256(_mm256_shuffle_epi8(lut_b1_hi, p1_hi),
                         _mm256_shuffle_epi8(lut_b1_lo, p1_lo)),
        _mm256_shuffle_epi8(lut_b2_hi, c_hi));
    const __m256i is34_raw =
        _mm256_or_si256(_mm256_subs_epu8(prev2, v_df), _mm256_subs_epu8(prev3, v_ef));
    const __m256i is34 = _mm256_and_si256(_mm256_cmpgt_epi8(is34_raw, zero), v_80);
    err = _mm256_or_si256(err, _mm256_xor_si256(sc, is34));

    prev = cur;
    prev_incomplete = _mm256_subs_epu8(cur, v_incomplete);
    i += 32;
  }

  const size_t rem = n - i;
  if (rem > 0) {
    uint8_t tail[32] = {};
    std::memcpy(tail, p + i, rem);
    const __m256i cur = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(tail));
    const __m256i prev_hi_cur_lo = _mm256_permute2x128_si256(prev, cur, 0x21);
    const __m256i prev1 = _mm256_alignr_epi8(cur, prev_hi_cur_lo, 15);
    const __m256i prev2 = _mm256_alignr_epi8(cur, prev_hi_cur_lo, 14);
    const __m256i prev3 = _mm256_alignr_epi8(cur, prev_hi_cur_lo, 13);

    const __m256i p1_hi = _mm256_and_si256(_mm256_srli_epi16(prev1, 4), v_0f);
    const __m256i p1_lo = _mm256_and_si256(prev1, v_0f);
    const __m256i c_hi = _mm256_and_si256(_mm256_srli_epi16(cur, 4), v_0f);

    const __m256i sc = _mm256_and_si256(
        _mm256_and_si256(_mm256_shuffle_epi8(lut_b1_hi, p1_hi),
                         _mm256_shuffle_epi8(lut_b1_lo, p1_lo)),
        _mm256_shuffle_epi8(lut_b2_hi, c_hi));
    const __m256i is34_raw =
        _mm256_or_si256(_mm256_subs_epu8(prev2, v_df), _mm256_subs_epu8(prev3, v_ef));
    const __m256i is34 = _mm256_and_si256(_mm256_cmpgt_epi8(is34_raw, zero), v_80);
    err = _mm256_or_si256(err, _mm256_xor_si256(sc, is34));
  } else {
    err = _mm256_or_si256(err, prev_incomplete);
  }

  return _mm256_testz_si256(err, err) != 0;
}

OMNIBUF_TARGET_AVX2 [[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_long_avx2(
    const uint8_t* p, size_t n) noexcept {
  if (n <= 64) {
    if (n > 32) {
      const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
      const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + n - 32));
      if (_mm256_movemask_epi8(_mm256_or_si256(v0, v1)) == 0) [[likely]] {
        return true;
      }
    }
    return is_valid_utf8_simd_avx2(p, n);
  }

  size_t i = 0;
  while (i + 128 <= n) {
    const uint8_t* q = p + i;
    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q));
    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 32));
    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 64));
    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 96));
    if (_mm256_movemask_epi8(
            _mm256_or_si256(_mm256_or_si256(v0, v1), _mm256_or_si256(v2, v3))) != 0) {
      return is_valid_utf8_simd_avx2(p + i, n - i);
    }
    i += 128;
  }
  while (i + 32 <= n) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
    if (_mm256_movemask_epi8(v) != 0) {
      return is_valid_utf8_simd_avx2(p + i, n - i);
    }
    i += 32;
  }
  if (i < n) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + n - 32));
    if (_mm256_movemask_epi8(v) != 0) {
      return is_valid_utf8_simd_avx2(p + i, n - i);
    }
  }
  return true;
}

#if !defined(__AVX2__)

// Keiser-Lemire 16-byte SSSE3 UTF-8 validator.
OMNIBUF_TARGET_SSSE3 [[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_simd_ssse3(
    const uint8_t* p, size_t n) noexcept {
  const __m128i lut_b1_hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kUtf8B1Hi16));
  const __m128i lut_b1_lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kUtf8B1Lo16));
  const __m128i lut_b2_hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kUtf8B2Hi16));
  const __m128i v_incomplete =
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(kUtf8Incomplete16));
  const __m128i v_0f = _mm_set1_epi8(0x0F);
  const __m128i v_80 = _mm_set1_epi8(static_cast<char>(0x80u));
  const __m128i v_df = _mm_set1_epi8(static_cast<char>(0xDFu));
  const __m128i v_ef = _mm_set1_epi8(static_cast<char>(0xEFu));
  const __m128i zero = _mm_setzero_si128();

  __m128i prev = zero;
  __m128i prev_incomplete = zero;
  __m128i err = zero;

  size_t i = 0;
  while (i + 16 <= n) {
    const __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
    if (_mm_movemask_epi8(cur) == 0) {
      err = _mm_or_si128(err, prev_incomplete);
      prev = cur;
      prev_incomplete = zero;
      i += 16;
      continue;
    }
    const __m128i prev1 = _mm_alignr_epi8(cur, prev, 15);
    const __m128i prev2 = _mm_alignr_epi8(cur, prev, 14);
    const __m128i prev3 = _mm_alignr_epi8(cur, prev, 13);

    const __m128i p1_hi = _mm_and_si128(_mm_srli_epi16(prev1, 4), v_0f);
    const __m128i p1_lo = _mm_and_si128(prev1, v_0f);
    const __m128i c_hi = _mm_and_si128(_mm_srli_epi16(cur, 4), v_0f);

    const __m128i sc = _mm_and_si128(
        _mm_and_si128(_mm_shuffle_epi8(lut_b1_hi, p1_hi), _mm_shuffle_epi8(lut_b1_lo, p1_lo)),
        _mm_shuffle_epi8(lut_b2_hi, c_hi));
    const __m128i is34_raw = _mm_or_si128(_mm_subs_epu8(prev2, v_df), _mm_subs_epu8(prev3, v_ef));
    const __m128i is34 = _mm_and_si128(_mm_cmpgt_epi8(is34_raw, zero), v_80);
    err = _mm_or_si128(err, _mm_xor_si128(sc, is34));

    prev = cur;
    prev_incomplete = _mm_subs_epu8(cur, v_incomplete);
    i += 16;
  }

  const size_t rem = n - i;
  if (rem > 0) {
    uint8_t tail[16] = {};
    std::memcpy(tail, p + i, rem);
    const __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tail));
    const __m128i prev1 = _mm_alignr_epi8(cur, prev, 15);
    const __m128i prev2 = _mm_alignr_epi8(cur, prev, 14);
    const __m128i prev3 = _mm_alignr_epi8(cur, prev, 13);

    const __m128i p1_hi = _mm_and_si128(_mm_srli_epi16(prev1, 4), v_0f);
    const __m128i p1_lo = _mm_and_si128(prev1, v_0f);
    const __m128i c_hi = _mm_and_si128(_mm_srli_epi16(cur, 4), v_0f);

    const __m128i sc = _mm_and_si128(
        _mm_and_si128(_mm_shuffle_epi8(lut_b1_hi, p1_hi), _mm_shuffle_epi8(lut_b1_lo, p1_lo)),
        _mm_shuffle_epi8(lut_b2_hi, c_hi));
    const __m128i is34_raw = _mm_or_si128(_mm_subs_epu8(prev2, v_df), _mm_subs_epu8(prev3, v_ef));
    const __m128i is34 = _mm_and_si128(_mm_cmpgt_epi8(is34_raw, zero), v_80);
    err = _mm_or_si128(err, _mm_xor_si128(sc, is34));
  } else {
    err = _mm_or_si128(err, prev_incomplete);
  }

  return _mm_movemask_epi8(_mm_cmpeq_epi8(err, zero)) == 0xFFFF;
}

OMNIBUF_TARGET_SSSE3 [[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_long_ssse3(
    const uint8_t* p, size_t n) noexcept {
  if (n <= 64) {
    if (n > 32) {
      const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
      const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
      const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 32));
      const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 16));
      if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) == 0)
          [[likely]] {
        return true;
      }
    }
    return is_valid_utf8_simd_ssse3(p, n);
  }

  size_t i = 0;
  while (i + 64 <= n) {
    const uint8_t* q = p + i;
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 32));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 48));
    if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) != 0) {
      return is_valid_utf8_simd_ssse3(p + i, n - i);
    }
    i += 64;
  }
  while (i + 16 <= n) {
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
    if (_mm_movemask_epi8(v) != 0) {
      return is_valid_utf8_simd_ssse3(p + i, n - i);
    }
    i += 16;
  }
  if (i < n) {
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 16));
    if (_mm_movemask_epi8(v) != 0) {
      return is_valid_utf8_simd_ssse3(p + i, n - i);
    }
  }
  return true;
}

[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_long_sse2(const uint8_t* p,
                                                                   size_t n) noexcept {
  size_t i = 0;
  while (i + 64 <= n) {
    const uint8_t* q = p + i;
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 32));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 48));
    if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) != 0) {
      return is_valid_utf8_scalar(p + i, n - i);
    }
    i += 64;
  }
  while (i + 16 <= n) {
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
    if (_mm_movemask_epi8(v) != 0) {
      return is_valid_utf8_scalar(p + i, n - i);
    }
    i += 16;
  }
  if (i < n) {
    return is_valid_utf8_scalar(p + i, n - i);
  }
  return true;
}

[[nodiscard]] inline int x86_utf8_simd_level() noexcept {
  static const int level = []() noexcept {
    if (__builtin_cpu_supports("avx2")) return 2;
    if (__builtin_cpu_supports("ssse3")) return 1;
    return 0;
  }();
  return level;
}

#endif  // !defined(__AVX2__)

[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_long(const uint8_t* p,
                                                              size_t n) noexcept {
  if (n <= 16) {
    return is_valid_utf8_scalar(p, n);
  }
#if defined(__AVX2__)
  return is_valid_utf8_long_avx2(p, n);
#else
  const int level = x86_utf8_simd_level();
  if (level >= 2) return is_valid_utf8_long_avx2(p, n);
  if (level >= 1) return is_valid_utf8_long_ssse3(p, n);
  return is_valid_utf8_long_sse2(p, n);
#endif
}

#undef OMNIBUF_TARGET_AVX2
#undef OMNIBUF_TARGET_SSSE3

#elif defined(__SSSE3__)

[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_simd_ssse3(const uint8_t* p,
                                                                    size_t n) noexcept {
  const __m128i lut_b1_hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kUtf8B1Hi16));
  const __m128i lut_b1_lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kUtf8B1Lo16));
  const __m128i lut_b2_hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kUtf8B2Hi16));
  const __m128i v_incomplete =
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(kUtf8Incomplete16));
  const __m128i v_0f = _mm_set1_epi8(0x0F);
  const __m128i v_80 = _mm_set1_epi8(static_cast<char>(0x80u));
  const __m128i v_df = _mm_set1_epi8(static_cast<char>(0xDFu));
  const __m128i v_ef = _mm_set1_epi8(static_cast<char>(0xEFu));
  const __m128i zero = _mm_setzero_si128();

  __m128i prev = zero;
  __m128i prev_incomplete = zero;
  __m128i err = zero;

  size_t i = 0;
  while (i + 16 <= n) {
    const __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
    if (_mm_movemask_epi8(cur) == 0) {
      err = _mm_or_si128(err, prev_incomplete);
      prev = cur;
      prev_incomplete = zero;
      i += 16;
      continue;
    }
    const __m128i prev1 = _mm_alignr_epi8(cur, prev, 15);
    const __m128i prev2 = _mm_alignr_epi8(cur, prev, 14);
    const __m128i prev3 = _mm_alignr_epi8(cur, prev, 13);

    const __m128i p1_hi = _mm_and_si128(_mm_srli_epi16(prev1, 4), v_0f);
    const __m128i p1_lo = _mm_and_si128(prev1, v_0f);
    const __m128i c_hi = _mm_and_si128(_mm_srli_epi16(cur, 4), v_0f);

    const __m128i sc = _mm_and_si128(
        _mm_and_si128(_mm_shuffle_epi8(lut_b1_hi, p1_hi), _mm_shuffle_epi8(lut_b1_lo, p1_lo)),
        _mm_shuffle_epi8(lut_b2_hi, c_hi));
    const __m128i is34_raw = _mm_or_si128(_mm_subs_epu8(prev2, v_df), _mm_subs_epu8(prev3, v_ef));
    const __m128i is34 = _mm_and_si128(_mm_cmpgt_epi8(is34_raw, zero), v_80);
    err = _mm_or_si128(err, _mm_xor_si128(sc, is34));

    prev = cur;
    prev_incomplete = _mm_subs_epu8(cur, v_incomplete);
    i += 16;
  }

  const size_t rem = n - i;
  if (rem > 0) {
    uint8_t tail[16] = {};
    std::memcpy(tail, p + i, rem);
    const __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tail));
    const __m128i prev1 = _mm_alignr_epi8(cur, prev, 15);
    const __m128i prev2 = _mm_alignr_epi8(cur, prev, 14);
    const __m128i prev3 = _mm_alignr_epi8(cur, prev, 13);

    const __m128i p1_hi = _mm_and_si128(_mm_srli_epi16(prev1, 4), v_0f);
    const __m128i p1_lo = _mm_and_si128(prev1, v_0f);
    const __m128i c_hi = _mm_and_si128(_mm_srli_epi16(cur, 4), v_0f);

    const __m128i sc = _mm_and_si128(
        _mm_and_si128(_mm_shuffle_epi8(lut_b1_hi, p1_hi), _mm_shuffle_epi8(lut_b1_lo, p1_lo)),
        _mm_shuffle_epi8(lut_b2_hi, c_hi));
    const __m128i is34_raw = _mm_or_si128(_mm_subs_epu8(prev2, v_df), _mm_subs_epu8(prev3, v_ef));
    const __m128i is34 = _mm_and_si128(_mm_cmpgt_epi8(is34_raw, zero), v_80);
    err = _mm_or_si128(err, _mm_xor_si128(sc, is34));
  } else {
    err = _mm_or_si128(err, prev_incomplete);
  }

  return _mm_movemask_epi8(_mm_cmpeq_epi8(err, zero)) == 0xFFFF;
}

[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_long(const uint8_t* p,
                                                              size_t n) noexcept {
  if (n <= 16) {
    return is_valid_utf8_scalar(p, n);
  }
  size_t i = 0;
  while (i + 64 <= n) {
    const uint8_t* q = p + i;
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 32));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 48));
    if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) != 0) {
      return is_valid_utf8_simd_ssse3(p + i, n - i);
    }
    i += 64;
  }
  while (i + 16 <= n) {
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
    if (_mm_movemask_epi8(v) != 0) {
      return is_valid_utf8_simd_ssse3(p + i, n - i);
    }
    i += 16;
  }
  if (i < n) {
    return is_valid_utf8_simd_ssse3(p + i, n - i);
  }
  return true;
}

#elif defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)

[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_long(const uint8_t* p,
                                                              size_t n) noexcept {
  size_t i = 0;
  while (i + 64 <= n) {
    const uint8_t* q = p + i;
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 32));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 48));
    if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) != 0) {
      return is_valid_utf8_scalar(p + i, n - i);
    }
    i += 64;
  }
  while (i + 16 <= n) {
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
    if (_mm_movemask_epi8(v) != 0) {
      return is_valid_utf8_scalar(p + i, n - i);
    }
    i += 16;
  }
  return is_valid_utf8_scalar(p + i, n - i);
}

#else

[[nodiscard]] OMNIBUF_NOINLINE inline bool is_valid_utf8_long(const uint8_t* p,
                                                              size_t n) noexcept {
  size_t i = 0;
  while (i + 32 <= n) {
    const uint64_t w0 = read_u64_le(p + i);
    const uint64_t w1 = read_u64_le(p + i + 8);
    const uint64_t w2 = read_u64_le(p + i + 16);
    const uint64_t w3 = read_u64_le(p + i + 24);
    if (((w0 | w1 | w2 | w3) & 0x8080808080808080ULL) != 0) {
      return is_valid_utf8_scalar(p + i, n - i);
    }
    i += 32;
  }
  return is_valid_utf8_scalar(p + i, n - i);
}

#endif

}  // namespace detail

// Strict RFC 3629 UTF-8 validator with inline pure-ASCII fast paths up to 64 bytes
// and out-of-line SIMD/Keiser-Lemire validation for longer or non-ASCII inputs.
[[nodiscard]] inline bool is_valid_utf8(std::span<const uint8_t> b) noexcept {
  const uint8_t* p = b.data();
  const size_t n = b.size();
  if (n <= 16) {
    if (n >= 8) {
      if (((read_u64_le(p) | read_u64_le(p + n - 8)) & 0x8080808080808080ULL) == 0) [[likely]] {
        return true;
      }
    } else if (n >= 4) {
      if (((read_u32_le(p) | read_u32_le(p + n - 4)) & 0x80808080U) == 0) [[likely]] {
        return true;
      }
    } else {
      if (n == 0) return true;
      if (((p[0] | p[n >> 1] | p[n - 1]) & 0x80u) == 0) [[likely]] {
        return true;
      }
    }
    return detail::is_valid_utf8_scalar(p, n);
  }
  if (n <= 32) {
#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)
    const uint8x16_t v0 = vld1q_u8(p);
    const uint8x16_t v1 = vld1q_u8(p + n - 16);
    if (vmaxvq_u8(vorrq_u8(v0, v1)) < 0x80u) [[likely]] {
      return true;
    }
#elif defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 16));
    if (_mm_movemask_epi8(_mm_or_si128(v0, v1)) == 0) [[likely]] {
      return true;
    }
#else
    const uint64_t w0 = read_u64_le(p);
    const uint64_t w1 = read_u64_le(p + 8);
    const uint64_t w2 = read_u64_le(p + n - 16);
    const uint64_t w3 = read_u64_le(p + n - 8);
    if (((w0 | w1 | w2 | w3) & 0x8080808080808080ULL) == 0) [[likely]] {
      return true;
    }
#endif
    return detail::is_valid_utf8_long(p, n);
  }
  if (n <= 64) {
#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)
    const uint8x16_t v0 = vld1q_u8(p);
    const uint8x16_t v1 = vld1q_u8(p + 16);
    const uint8x16_t v2 = vld1q_u8(p + n - 32);
    const uint8x16_t v3 = vld1q_u8(p + n - 16);
    if (vmaxvq_u8(vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3))) < 0x80u) [[likely]] {
      return true;
    }
#elif defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 32));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 16));
    if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) == 0)
        [[likely]] {
      return true;
    }
#else
    const uint64_t a0 = read_u64_le(p) | read_u64_le(p + 8);
    const uint64_t a1 = read_u64_le(p + 16) | read_u64_le(p + 24);
    const uint64_t a2 = read_u64_le(p + n - 32) | read_u64_le(p + n - 24);
    const uint64_t a3 = read_u64_le(p + n - 16) | read_u64_le(p + n - 8);
    if (((a0 | a1 | a2 | a3) & 0x8080808080808080ULL) == 0) [[likely]] {
      return true;
    }
#endif
  }
  return detail::is_valid_utf8_long(p, n);
}

[[nodiscard]] inline bool is_valid_utf8(std::string_view s) noexcept {
  return is_valid_utf8(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(s.data()), s.size()));
}

namespace detail {

[[nodiscard]] OMNIBUF_NOINLINE inline uint8_t* write_utf8_len_bytes_slow(
    uint8_t* OMNIBUF_RESTRICT dst,
    const uint8_t* src,
    size_t n) noexcept {
  if (!is_valid_utf8(std::span<const uint8_t>(src, n))) [[unlikely]] {
    return nullptr;
  }
  dst = write_varint_raw(dst, n);
  if (n > 0) {
    std::memcpy(dst, src, n);
  }
  return dst + n;
}

}  // namespace detail

// Fused strict UTF-8 validation + Prefix-Varint length + inline SIMD/SWAR copy into a
// pre-ensured output buffer (requires >= 9 + n writable bytes at dst).
// Returns advanced cursor on success, or nullptr on invalid UTF-8.
[[nodiscard]] inline uint8_t* write_utf8_len_bytes_raw(uint8_t* OMNIBUF_RESTRICT dst,
                                                       const char* src_chars,
                                                       size_t n) noexcept {
  const auto* p = reinterpret_cast<const uint8_t*>(src_chars);
  if (n <= 16) {
    if (n >= 8) {
      const uint64_t w0 = read_u64_le(p);
      const uint64_t w1 = read_u64_le(p + n - 8);
      if (((w0 | w1) & 0x8080808080808080ULL) == 0) [[likely]] {
        *dst = static_cast<uint8_t>((n << 1) | 1u);
        write_u64_le(dst + 1, w0);
        write_u64_le(dst + 1 + n - 8, w1);
        return dst + 1 + n;
      }
    } else if (n >= 4) {
      const uint32_t w0 = read_u32_le(p);
      const uint32_t w1 = read_u32_le(p + n - 4);
      if (((w0 | w1) & 0x80808080U) == 0) [[likely]] {
        *dst = static_cast<uint8_t>((n << 1) | 1u);
        write_u32_le(dst + 1, w0);
        write_u32_le(dst + 1 + n - 4, w1);
        return dst + 1 + n;
      }
    } else {
      if (n == 0) {
        *dst = 1u;
        return dst + 1;
      }
      const uint8_t b0 = p[0];
      const uint8_t b1 = p[n >> 1];
      const uint8_t b2 = p[n - 1];
      if (((b0 | b1 | b2) & 0x80u) == 0) [[likely]] {
        *dst = static_cast<uint8_t>((n << 1) | 1u);
        dst[1] = b0;
        dst[1 + (n >> 1)] = b1;
        dst[n] = b2;
        return dst + 1 + n;
      }
    }
    return detail::write_utf8_len_bytes_slow(dst, p, n);
  }
  if (n <= 32) {
#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)
    const uint8x16_t v0 = vld1q_u8(p);
    const uint8x16_t v1 = vld1q_u8(p + n - 16);
    if (vmaxvq_u8(vorrq_u8(v0, v1)) < 0x80u) [[likely]] {
      *dst = static_cast<uint8_t>((n << 1) | 1u);
      vst1q_u8(dst + 1, v0);
      vst1q_u8(dst + 1 + n - 16, v1);
      return dst + 1 + n;
    }
#elif defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 16));
    if (_mm_movemask_epi8(_mm_or_si128(v0, v1)) == 0) [[likely]] {
      *dst = static_cast<uint8_t>((n << 1) | 1u);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 1), v0);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 1 + n - 16), v1);
      return dst + 1 + n;
    }
#else
    const uint64_t w0 = read_u64_le(p);
    const uint64_t w1 = read_u64_le(p + 8);
    const uint64_t w2 = read_u64_le(p + n - 16);
    const uint64_t w3 = read_u64_le(p + n - 8);
    if (((w0 | w1 | w2 | w3) & 0x8080808080808080ULL) == 0) [[likely]] {
      *dst = static_cast<uint8_t>((n << 1) | 1u);
      write_u64_le(dst + 1, w0);
      write_u64_le(dst + 9, w1);
      write_u64_le(dst + 1 + n - 16, w2);
      write_u64_le(dst + 1 + n - 8, w3);
      return dst + 1 + n;
    }
#endif
    return detail::write_utf8_len_bytes_slow(dst, p, n);
  }
  if (n <= 64) {
#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_NEON)
    const uint8x16_t v0 = vld1q_u8(p);
    const uint8x16_t v1 = vld1q_u8(p + 16);
    const uint8x16_t v2 = vld1q_u8(p + n - 32);
    const uint8x16_t v3 = vld1q_u8(p + n - 16);
    if (vmaxvq_u8(vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3))) < 0x80u) [[likely]] {
      *dst = static_cast<uint8_t>((n << 1) | 1u);
      vst1q_u8(dst + 1, v0);
      vst1q_u8(dst + 17, v1);
      vst1q_u8(dst + 1 + n - 32, v2);
      vst1q_u8(dst + 1 + n - 16, v3);
      return dst + 1 + n;
    }
#elif defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 32));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + n - 16));
    if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) == 0)
        [[likely]] {
      *dst = static_cast<uint8_t>((n << 1) | 1u);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 1), v0);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 17), v1);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 1 + n - 32), v2);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 1 + n - 16), v3);
      return dst + 1 + n;
    }
#else
    const uint64_t w0 = read_u64_le(p);
    const uint64_t w1 = read_u64_le(p + 8);
    const uint64_t w2 = read_u64_le(p + 16);
    const uint64_t w3 = read_u64_le(p + 24);
    const uint64_t w4 = read_u64_le(p + n - 32);
    const uint64_t w5 = read_u64_le(p + n - 24);
    const uint64_t w6 = read_u64_le(p + n - 16);
    const uint64_t w7 = read_u64_le(p + n - 8);
    if ((((w0 | w1) | (w2 | w3)) | ((w4 | w5) | (w6 | w7))) & 0x8080808080808080ULL) {
      return detail::write_utf8_len_bytes_slow(dst, p, n);
    }
    *dst = static_cast<uint8_t>((n << 1) | 1u);
    write_u64_le(dst + 1, w0);
    write_u64_le(dst + 9, w1);
    write_u64_le(dst + 17, w2);
    write_u64_le(dst + 25, w3);
    write_u64_le(dst + 1 + n - 32, w4);
    write_u64_le(dst + 1 + n - 24, w5);
    write_u64_le(dst + 1 + n - 16, w6);
    write_u64_le(dst + 1 + n - 8, w7);
    return dst + 1 + n;
#endif
  }
  return detail::write_utf8_len_bytes_slow(dst, p, n);
}

}  // namespace omnibuf
