// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Kernel body for the SW accelerator. Re-included once per SIMD target by
// sw_accel.cpp through hwy/foreach_target.h; must not be compiled directly.
//
// Width-generic: ScalableTag (the target's native width) everywhere, so the
// same source instantiates at 128-bit on NEON/SSE and 256/512-bit on
// AVX2/AVX-512. The LowerHalf/UpperHalf pairs and the Combine in each loop
// are expressed against the full-width tags and adapt automatically; shuffle
// control is built arithmetically from Iota instead of 16-byte tables.

#include <hwy/contrib/math/math-inl.h>
#include <hwy/highway.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "src/graphic/blend_mode_priv.hpp"
#include "src/graphic/color_priv.hpp"
#include "src/render/sw/accel/sw_accel.hpp"

// Lambdas inside a target region do not inherit Highway's per-target
// attribute under clang (Highway's README: "Lambda functions currently
// require HWY_ATTR before their opening brace"). GCC's #pragma GCC target
// region already covers them and older GCC misplaces the attribute on
// lambdas, so it stays clang-only; MSVC and NEON expand HWY_ATTR to nothing.
#if HWY_COMPILER_CLANG
#define SKITY_LAMBDA_ATTR HWY_ATTR
#else
#define SKITY_LAMBDA_ATTR
#endif

HWY_BEFORE_NAMESPACE();

namespace skity {
namespace sw_accel {
namespace HWY_NAMESPACE {

namespace hn = hwy::HWY_NAMESPACE;

// Loads one 4-byte texel word; memcpy keeps strict-aliasing clean and
// compiles to a single unaligned load on every target.
inline uint32_t LoadTexelWord(const uint8_t* HWY_RESTRICT p) {
  uint32_t word;
  memcpy(&word, p, 4);
  return word;
}

// Blends a run of premul RGBA8888 pixels in place against a constant premul
// src color. Bit-exact with the scalar path (PorterDuffBlend): coverage has
// already been folded into src_word by the caller.
//
// Memory layout is skity's ColorType::kRGBA: bytes [R, G, B, A], i.e. a
// little-endian u32 word of 0xAABBGGRR. src_word is a PMColor word
// (0xAARRGGBB) and is converted at this boundary; the formulas themselves
// are per-channel symmetric with alpha in the top byte.
//
// Both operands are premultiplied (the accelerator only runs on premul
// surfaces), so every per-channel result fits a byte: the u16 lanes never
// wrap and match the scalar 32-bit arithmetic exactly.

// MulDiv255Round as a per-lane integer op: ((p + 128) + ((p + 128) >> 8)) >> 8.
// p <= 255 * 255 = 65025, and p + 128 + ((p + 128) >> 8) <= 65407 fits u16
// (and trivially u32, which the gradient path uses).
template <class V>
static inline V RoundMul(V a, V b) {
  const hn::DFromV<V> d;
  const V t = hn::Add(hn::Mul(a, b), hn::Set(d, hn::TFromV<V>{128}));
  return hn::ShiftRight<8>(hn::Add(t, hn::ShiftRight<8>(t)));
}

// PMColorWeightedSum's joint round: (x * w1 + y * w2 + 127) / 255 per channel,
// with BOTH products rounded together - two separate RoundMul terms floor
// their own products and can land 1 below the scalar sum. The joint form
// needs u32 lanes (x * w1 + y * w2 reaches 130050). floor(p / 255) stays
// exact over that range by splitting p = 256 * h + l: floor(p / 255) =
// h + floor((h + l) / 255), and (t + 1 + (t >> 8)) >> 8 == floor(t / 255)
// for t <= 65280 (h + l is at most 508 + 255 here).
template <class V32>
static inline V32 JointDiv255(V32 p) {
  const hn::DFromV<V32> d32;
  const auto h = hn::ShiftRight<8>(p);
  const auto l = hn::And(p, hn::Set(d32, uint32_t{255}));
  const auto t = hn::Add(h, l);
  const auto q =
      hn::Add(hn::Add(t, hn::Set(d32, uint32_t{1})), hn::ShiftRight<8>(t));
  return hn::Add(h, hn::ShiftRight<8>(q));
}

// The u32-lane weighted-sum core behind the kSrcATop / kDstATop / kXor
// kernels: one channel value per lane (u8 bytes promoted through u16), one
// weight per lane, byte-safe because every reachable product sum stays
// <= 255 * 255. Weights and channel lanes share the interleaved layout, so
// the per-pixel alpha weights are just the broadcast alpha bytes promoted.
template <class V32>
static inline V32 WeightedSum32(V32 s32, V32 w_src, V32 d32v, V32 w_dst) {
  const hn::DFromV<V32> d32;
  const auto p = hn::Add(hn::Add(hn::Mul(s32, w_src), hn::Mul(d32v, w_dst)),
                         hn::Set(d32, uint32_t{127}));
  return JointDiv255(p);
}

// Trilinear level blend: PMColorWeightedSum(word_a, 255 - w, word_b, w)
// per byte channel on texture-order words - layout-agnostic (every channel
// runs identical arithmetic) and in the joint-round form (two separate
// RoundMul terms floor independently and can land 1 below the scalar sum).
template <class V32>
static inline V32 MipBlendWords(V32 wa32, V32 wb32, uint32_t mip_weight) {
  const hn::DFromV<V32> d32;
  const auto weight = hn::Set(d32, mip_weight);
  const auto inv_weight = hn::Set(d32, uint32_t{255} - mip_weight);
  const auto mask_ff = hn::Set(d32, uint32_t{0xff});
  auto blended = hn::Zero(d32);
  for (int c = 0; c < 4; c++) {
    const auto a_c = hn::And(hn::ShiftRightSame(wa32, c * 8), mask_ff);
    const auto b_c = hn::And(hn::ShiftRightSame(wb32, c * 8), mask_ff);
    const auto m_c = WeightedSum32(a_c, inv_weight, b_c, weight);
    blended = hn::Or(blended, hn::ShiftLeftSame(m_c, c * 8));
  }
  return blended;
}

// ApplyCoverage's joint round as u16 lanes: PMColorWeightedSum(a, w, b,
// 255 - w). The two products are complementary, so the joint sum decomposes
// exactly into b +/- MulDiv255Round(|a - b|, w) - the difference product
// fits u16, while summing both products would overflow it.
template <class V16>
static inline V16 JointLerp(V16 a, V16 b, V16 w) {
  const hn::DFromV<V16> d16;
  const auto a_ge = hn::Ge(a, b);
  const auto diff = hn::IfThenElse(a_ge, hn::Sub(a, b), hn::Sub(b, a));
  const auto mag = RoundMul(diff, w);
  return hn::IfThenElse(a_ge, hn::Add(b, mag), hn::Sub(b, mag));
}

// Expands the constant src color into one group (Lanes(d8) / 4 identical
// pixels) for the vector loops. The word is the DESTINATION memory layout
// (kRGBA bytes [R, G, B, A] / 0xAABBGGRR, or kBGRA bytes [B, G, R, A] /
// 0xAARRGGBB) - the per-channel blend formulas and the alpha byte (lane 3)
// are identical in both orders, so every vector engine below is
// format-agnostic and only the constant's byte order is decided by the
// caller.
static inline void FillSrcBytes(uint8_t* src_bytes, uint32_t src_word,
                                size_t pixels) {
  for (size_t px = 0; px < pixels; px++) {
    src_bytes[px * 4 + 0] = static_cast<uint8_t>(src_word);
    src_bytes[px * 4 + 1] = static_cast<uint8_t>(src_word >> 8);
    src_bytes[px * 4 + 2] = static_cast<uint8_t>(src_word >> 16);
    src_bytes[px * 4 + 3] = static_cast<uint8_t>(src_word >> 24);
  }
}

// Replicates the byte at offset `lane_byte` of every 4-byte pixel into the
// pixel's four byte lanes, so a per-pixel scale can be built after
// PromoteTo. The shuffle control is arithmetic ((i & ~3) + lane_byte), which
// stays correct at any vector width because pixels never cross 128-bit
// lanes. Used for alpha (byte 3) and for the gradient LUT fraction (byte 0).
template <class D8, class V8>
static inline V8 BroadcastLaneByte(D8 d8, V8 px, uint8_t lane_byte) {
  const auto idx = hn::Add(hn::And(hn::Iota(d8, 0), hn::Set(d8, uint8_t{0xFC})),
                           hn::Set(d8, lane_byte));
  return hn::TableLookupBytes(px, idx);
}

void SolidRunClearKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                         uint32_t src_word) {
  (void)src_word;
  memset(dst, 0, count * 4);
}

void SolidRunSrcKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                       uint32_t src_word) {
  const uint32_t src_mem = src_word;
  const hn::ScalableTag<uint32_t> d32;
  const size_t vl = hn::Lanes(d32);
  const auto v = hn::Set(d32, src_mem);
  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);

  size_t i = 0;
  for (; i + vl <= count; i += vl) {
    hn::StoreU(v, d32, dst32 + i);
  }
  for (; i < count; i++) {
    dst32[i] = src_mem;
  }
}

// kDst: r = d - the destination is already the result, nothing to write.
void SolidRunDstKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                       uint32_t src_word) {
  (void)dst;
  (void)count;
  (void)src_word;
}

// How one blend term (src or dst) is scaled before the two terms are added.
// Every Porter-Duff coeff mode is "src term + dst term" per channel, each
// term scaled with MulDiv255Round rounding (RoundMul) - the exact convention
// PorterDuffBlend's scalar formulas use (PMColorScale with 255-based
// factors). Constant scales derive from the constant src alpha, per-pixel
// scales from that pixel's dst alpha. The scalar shortcuts in
// PorterDuffBlend (sa or da at 0/255) are exact special cases:
// RoundMul(c, 255) == c and RoundMul(c, 0) == 0.
enum class ScaleKind : uint8_t {
  kOne,      // 255, the term passes through unchanged
  kInvSrcA,  // 255 - sa, constant
  kSrcA,     // sa, constant
  kInvDstA,  // 255 - da, per pixel
  kDstA,     // da, per pixel
  kZero,     // the term is always zero
};

template <ScaleKind K, class D16, class V16>
static inline V16 TermScale(D16 d16, V16 da16, uint32_t sa) {
  if constexpr (K == ScaleKind::kOne) {
    return hn::Set(d16, uint16_t{255});
  } else if constexpr (K == ScaleKind::kInvSrcA) {
    return hn::Set(d16, static_cast<uint16_t>(255 - sa));
  } else if constexpr (K == ScaleKind::kSrcA) {
    return hn::Set(d16, static_cast<uint16_t>(sa));
  } else if constexpr (K == ScaleKind::kInvDstA) {
    return hn::Sub(hn::Set(d16, uint16_t{255}), da16);
  } else if constexpr (K == ScaleKind::kDstA) {
    return da16;
  } else {
    return hn::Zero(d16);
  }
}

// Shared engine for the Porter-Duff coeff modes expressible as
// (s * src_scale) >> 8 + (d * dst_scale) >> 8; MODE names the scalar formula
// for the tail loop.
template <BlendMode MODE, ScaleKind SRC, ScaleKind DST>
static void SolidRunCoeffKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                                uint32_t src_word) {
  constexpr bool kNeedsDstA =
      SRC == ScaleKind::kInvDstA || SRC == ScaleKind::kDstA ||
      DST == ScaleKind::kInvDstA || DST == ScaleKind::kDstA;

  alignas(HWY_MAX_BYTES) uint8_t src_bytes[HWY_MAX_BYTES];

  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  // Same total bytes as the u8 halves: Rebind keeps lane counts, so the u16
  // tag shares its lane count with d8h.
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);  // bytes; one group is vl / 4 pixels

  FillSrcBytes(src_bytes, src_word, vl / 4);
  const auto src8 = hn::LoadU(d8, src_bytes);
  const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, src8));
  const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, src8));
  const uint32_t sa = ColorGetA(src_word);

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    const auto term_add = [&](const auto& src16, const auto& dst16,
                              const auto& da16) SKITY_LAMBDA_ATTR {
      return hn::Add(RoundMul(src16, TermScale<SRC>(d16, da16, sa)),
                     RoundMul(dst16, TermScale<DST>(d16, da16, sa)));
    };
    if constexpr (kNeedsDstA) {
      const auto a8 = BroadcastLaneByte(d8, d8v, 3);
      const auto a_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, a8));
      const auto a_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, a8));
      const auto r_lo = term_add(s_lo, d_lo, a_lo);
      const auto r_hi = term_add(s_hi, d_hi, a_hi);
      hn::StoreU(
          hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
          d8, dst + px * 4);
    } else {
      const auto r_lo = term_add(s_lo, d_lo, hn::Zero(d16));
      const auto r_hi = term_add(s_hi, d_hi, hn::Zero(d16));
      hn::StoreU(
          hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
          d8, dst + px * 4);
    }
  }
  for (; px < count; px++) {
    // Per-channel formulas with lane-invariant alpha: blending directly on
    // the memory words keeps the lanes aligned for both kRGBA and kBGRA.
    dst32[px] = PorterDuffBlend(src_word, dst32[px], MODE);
  }
}

// kSrcOver: r = s + (1 - sa) * d
void SolidRunSrcOverKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                           uint32_t src_word) {
  SolidRunCoeffKernel<BlendMode::kSrcOver, ScaleKind::kOne,
                      ScaleKind::kInvSrcA>(dst, count, src_word);
}

// kSrcOver at partial span coverage: blend the full color first, then
// interpolate the blended result with the destination - the write-side
// coverage chain, the SIMD lane behind every AA-edged solid edge. Only
// called with cover < 255 (full-cover spans take SolidRunSrcOverKernel).
void SolidRunSrcOverCoverKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                                uint32_t src_word, uint32_t cover) {
  alignas(HWY_MAX_BYTES) uint8_t src_bytes[HWY_MAX_BYTES];

  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);

  FillSrcBytes(src_bytes, src_word, vl / 4);
  const auto src8 = hn::LoadU(d8, src_bytes);
  const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, src8));
  const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, src8));
  const auto sa8 = BroadcastLaneByte(d8, src8, 3);
  const auto k255 = hn::Set(d16, uint16_t{255});
  const auto scale_lo =
      hn::Sub(k255, hn::PromoteTo(d16, hn::LowerHalf(d8h, sa8)));
  const auto scale_hi =
      hn::Sub(k255, hn::PromoteTo(d16, hn::UpperHalf(d8h, sa8)));
  const auto cover16 = hn::Set(d16, static_cast<uint16_t>(cover));

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    // B = s + RoundMul(d, 255 - sa), then lerp toward d by the coverage.
    const auto b_lo = hn::Add(s_lo, RoundMul(d_lo, scale_lo));
    const auto b_hi = hn::Add(s_hi, RoundMul(d_hi, scale_hi));
    const auto r_lo = JointLerp(b_lo, d_lo, cover16);
    const auto r_hi = JointLerp(b_hi, d_hi, cover16);
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  for (; px < count; px++) {
    dst32[px] =
        ApplyCoverage(PorterDuffBlend(src_word, dst32[px], BlendMode::kSrcOver),
                      dst32[px], static_cast<uint8_t>(cover));
  }
}

// kDstOver: r = d + (1 - da) * s
void SolidRunDstOverKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                           uint32_t src_word) {
  SolidRunCoeffKernel<BlendMode::kDstOver, ScaleKind::kInvDstA,
                      ScaleKind::kOne>(dst, count, src_word);
}

// kSrcIn: r = s * da
void SolidRunSrcInKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                         uint32_t src_word) {
  SolidRunCoeffKernel<BlendMode::kSrcIn, ScaleKind::kDstA, ScaleKind::kZero>(
      dst, count, src_word);
}

// kDstIn: r = d * sa
void SolidRunDstInKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                         uint32_t src_word) {
  SolidRunCoeffKernel<BlendMode::kDstIn, ScaleKind::kZero, ScaleKind::kSrcA>(
      dst, count, src_word);
}

// kSrcOut: r = s * (1 - da)
void SolidRunSrcOutKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                          uint32_t src_word) {
  SolidRunCoeffKernel<BlendMode::kSrcOut, ScaleKind::kInvDstA,
                      ScaleKind::kZero>(dst, count, src_word);
}

// kDstOut: r = d * (1 - sa)
void SolidRunDstOutKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                          uint32_t src_word) {
  SolidRunCoeffKernel<BlendMode::kDstOut, ScaleKind::kZero,
                      ScaleKind::kInvSrcA>(dst, count, src_word);
}

// The three WeightedSum modes share one u32 engine: the constant src color
// is promoted once, the dst row per group, and the per-pixel dst alpha (or
// the constant src alpha) feeds the weights. MODE picks the weight pair of
// the scalar PorterDuffBlend formulas; the tail blends through it directly.
template <BlendMode MODE>
static void SolidWeightedSumKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                                   uint32_t src_word) {
  // u32 lanes are required by the joint round, so the group processes its
  // pixels through quarter-width sub-chunks (the same layout the f32
  // advanced engines use): each sub-chunk carries one pixel's four channels
  // as u32 lanes on NEON-sized targets.
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<hn::Half<decltype(d8)>> d8q;
  const hn::Rebind<uint16_t, decltype(d8q)> d16q;
  const hn::Rebind<uint32_t, decltype(d8q)> d32;
  const size_t vl = hn::Lanes(d8);
  const size_t sub = hn::Lanes(d8q);  // bytes (= channels) per sub-chunk
  const uint32_t sa = ColorGetA(src_word);
  const auto sa32 = hn::Set(d32, sa);
  const auto inv_sa32 = hn::Set(d32, 255u - sa);
  const auto k255 = hn::Set(d32, 255u);

  alignas(HWY_MAX_BYTES) uint8_t src_bytes[HWY_MAX_BYTES];
  FillSrcBytes(src_bytes, src_word, vl / 4);

  const auto weighted = [&](const auto& s32, const auto& d32v,
                            const auto& da32) SKITY_LAMBDA_ATTR {
    const auto inv_da32 = hn::Sub(k255, da32);
    if constexpr (MODE == BlendMode::kSrcATop) {
      // r = s * da + d * (255 - sa)
      return WeightedSum32(s32, da32, d32v, inv_sa32);
    } else if constexpr (MODE == BlendMode::kDstATop) {
      // r = d * sa + s * (255 - da)
      return WeightedSum32(d32v, sa32, s32, inv_da32);
    } else {
      // kXor: r = s * (255 - da) + d * (255 - sa)
      return WeightedSum32(s32, inv_da32, d32v, inv_sa32);
    }
  };

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    for (size_t off = 0; off < vl; off += sub) {
      const auto s8v = hn::LoadU(d8q, src_bytes + off);
      const auto d8v = hn::LoadU(d8q, dst + px * 4 + off);
      const auto da8 = BroadcastLaneByte(d8q, d8v, 3);
      const auto s32 = hn::PromoteTo(d32, s8v);
      const auto d32v = hn::PromoteTo(d32, d8v);
      const auto da32 = hn::PromoteTo(d32, da8);
      const auto r32 = weighted(s32, d32v, da32);
      const auto r16 = hn::TruncateTo(d16q, r32);
      hn::StoreU(hn::TruncateTo(d8q, r16), d8q, dst + px * 4 + off);
    }
  }
  for (; px < count; px++) {
    // Per-channel formulas with lane-invariant alpha: blending directly on
    // the memory words keeps the lanes aligned for both kRGBA and kBGRA.
    dst32[px] = PorterDuffBlend(src_word, dst32[px], MODE);
  }
}

// kSrcATop: r = s * da + d * (1 - sa) - the joint-round WeightedSum form.
void SolidRunSrcATopKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                           uint32_t src_word) {
  SolidWeightedSumKernel<BlendMode::kSrcATop>(dst, count, src_word);
}

// kDstATop: r = d * sa + s * (1 - da)
void SolidRunDstATopKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                           uint32_t src_word) {
  SolidWeightedSumKernel<BlendMode::kDstATop>(dst, count, src_word);
}

// kXor: r = s * (1 - da) + d * (1 - sa)
void SolidRunXorKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                       uint32_t src_word) {
  SolidWeightedSumKernel<BlendMode::kXor>(dst, count, src_word);
}

// kPlus: r = min(s + d, 255) per channel (saturating add).
void SolidRunPlusKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                        uint32_t src_word) {
  alignas(HWY_MAX_BYTES) uint8_t src_bytes[HWY_MAX_BYTES];

  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);

  FillSrcBytes(src_bytes, src_word, vl / 4);

  const auto src8 = hn::LoadU(d8, src_bytes);
  const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, src8));
  const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, src8));
  const auto k255 = hn::Set(d16, uint16_t{255});

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto r_lo = hn::Min(
        hn::Add(s_lo, hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v))), k255);
    const auto r_hi = hn::Min(
        hn::Add(s_hi, hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v))), k255);
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  for (; px < count; px++) {
    dst32[px] = PorterDuffBlend(src_word, dst32[px], BlendMode::kPlus);
  }
}

// kModulate: r = s * d per channel (MulDiv255Round rounding product).
void SolidRunModulateKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                            uint32_t src_word) {
  alignas(HWY_MAX_BYTES) uint8_t src_bytes[HWY_MAX_BYTES];

  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);

  FillSrcBytes(src_bytes, src_word, vl / 4);

  const auto src8 = hn::LoadU(d8, src_bytes);
  const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, src8));
  const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, src8));

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto r_lo =
        RoundMul(s_lo, hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v)));
    const auto r_hi =
        RoundMul(s_hi, hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v)));
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  for (; px < count; px++) {
    dst32[px] = PorterDuffBlend(src_word, dst32[px], BlendMode::kModulate);
  }
}

// kScreen: r = s + d - s * d per channel (rounding product, like PMColorMul).
void SolidRunScreenKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                          uint32_t src_word) {
  alignas(HWY_MAX_BYTES) uint8_t src_bytes[HWY_MAX_BYTES];

  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);

  FillSrcBytes(src_bytes, src_word, vl / 4);

  const auto src8 = hn::LoadU(d8, src_bytes);
  const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, src8));
  const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, src8));

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    const auto r_lo = hn::Sub(hn::Add(s_lo, d_lo), RoundMul(s_lo, d_lo));
    const auto r_hi = hn::Sub(hn::Add(s_hi, d_hi), RoundMul(s_hi, d_hi));
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  for (; px < count; px++) {
    dst32[px] = PorterDuffBlend(src_word, dst32[px], BlendMode::kScreen);
  }
}

// ---------------------------------------------------------------------------
// Advanced blend kernels
// ---------------------------------------------------------------------------

// Computes one advanced (non-coeff) blend component per byte lane in the
// interleaved layout: the lane holds a premultiplied channel, and the alpha
// operands arrive pre-broadcast to every lane of their pixel. Formulas
// mirror the scalar AdvancedBlend reference (and behind it the WGSL
// functions) expression for expression; divisions are IEEE-exact vector
// divisions, guards are lane-wise selects whose unused branches may produce
// Inf/NaN that the select discards, exactly like the scalar select.
template <BlendMode MODE, class F>
static inline F AdvancedComponent(F sf, F saf, F df, F daf) {
  const hn::DFromV<F> f32;
  const F zero = hn::Zero(f32);
  const F one = hn::Set(f32, 1.0f);
  const F two = hn::Set(f32, 2.0f);
  const F kMinNormalHalf = hn::Set(f32, 0.0001f);
  // Hoisted so the else-if condition stays on one line (cpplint's brace
  // heuristic misreads a line-wrapped else-if condition as braceless).
  constexpr bool kIsDarkenOrLighten =
      MODE == BlendMode::kDarken || MODE == BlendMode::kLighten;
  if constexpr (MODE == BlendMode::kOverlay || MODE == BlendMode::kHardLight) {
    // HardLight is Overlay with the operands swapped.
    const F sc = MODE == BlendMode::kHardLight ? df : sf;
    const F sa = MODE == BlendMode::kHardLight ? daf : saf;
    const F dc = MODE == BlendMode::kHardLight ? sf : df;
    const F da = MODE == BlendMode::kHardLight ? saf : daf;
    const F mul2 = hn::Mul(two, dc);
    const F base = hn::IfThenElse(
        hn::Le(mul2, da), hn::Mul(two, hn::Mul(sc, dc)),
        hn::Sub(hn::Mul(sa, da),
                hn::Mul(two, hn::Mul(hn::Sub(da, dc), hn::Sub(sa, sc)))));
    // extra = dst * (1 - sa) + src * (1 - da), alpha zeroed.
    return hn::Add(base, hn::Add(hn::Mul(df, hn::Sub(one, saf)),
                                 hn::Mul(sf, hn::Sub(one, daf))));
  } else if constexpr (kIsDarkenOrLighten) {
    const F over = hn::Add(sf, hn::Mul(hn::Sub(one, saf), df));
    const F other = hn::Add(hn::Mul(hn::Sub(one, daf), sf), df);
    if constexpr (MODE == BlendMode::kDarken) {
      return hn::Min(over, other);
    } else {
      return hn::Max(over, other);
    }
  } else if constexpr (MODE == BlendMode::kColorDodge) {
    const F dx_scale = hn::IfThenElse(hn::Eq(df, zero), zero, one);
    const F guarded =
        hn::IfThenElse(hn::Ge(hn::Abs(hn::Sub(saf, sf)), kMinNormalHalf),
                       hn::Div(hn::Mul(df, saf), hn::Sub(saf, sf)), daf);
    const F delta = hn::Mul(dx_scale, hn::Min(daf, guarded));
    return hn::Add(hn::Add(hn::Mul(delta, saf), hn::Mul(sf, hn::Sub(one, daf))),
                   hn::Mul(df, hn::Sub(one, saf)));
  } else if constexpr (MODE == BlendMode::kColorBurn) {
    const F dy_term = hn::IfThenElse(hn::Eq(daf, df), daf, zero);
    const F delta = hn::IfThenElse(
        hn::Ge(hn::Abs(sf), kMinNormalHalf),
        hn::Sub(daf, hn::Min(daf, hn::Div(hn::Mul(hn::Sub(daf, df), saf), sf))),
        dy_term);
    return hn::Add(hn::Add(hn::Mul(delta, saf), hn::Mul(sf, hn::Sub(one, daf))),
                   hn::Mul(df, hn::Sub(one, saf)));
  } else if constexpr (MODE == BlendMode::kSoftLight) {
    // sa - 2*sc (reused) and -sa + 2*sc + 1, mirrored left-to-right from the
    // scalar helper (IEEE addition commutes bit-exactly, so Sub orderings
    // that differ by sign only are still exact).
    const F sm2 = hn::Sub(saf, hn::Mul(two, sf));
    const F m2s_p1 = hn::Add(hn::Sub(hn::Mul(two, sf), saf), one);
    const F branch_a =
        hn::Add(hn::Add(hn::Div(hn::Mul(hn::Mul(df, df), sm2), daf),
                        hn::Mul(hn::Sub(one, daf), sf)),
                hn::Mul(df, m2s_p1));
    // (da^2 * (sc - dc*(3*sa - 6*sc - 1)) + 12*da*dc^2*(sa-2*sc)
    //  - 16*dc^3*(sa-2*sc) - da^3*sc) / da^2, same association as scalar.
    const F d_sq = hn::Mul(df, df);
    const F d_cu = hn::Mul(d_sq, df);
    const F da_sq = hn::Mul(daf, daf);
    const F da_cu = hn::Mul(da_sq, daf);
    const F inner3 = hn::Sub(hn::Sub(hn::Mul(hn::Set(f32, 3.f), saf),
                                     hn::Mul(hn::Set(f32, 6.f), sf)),
                             one);
    const F t_a = hn::Mul(da_sq, hn::Sub(sf, hn::Mul(df, inner3)));
    const F t_b = hn::Mul(hn::Mul(hn::Set(f32, 12.f), daf), hn::Mul(d_sq, sm2));
    const F t_c = hn::Mul(hn::Mul(hn::Set(f32, 16.f), d_cu), sm2);
    const F t_d = hn::Mul(da_cu, sf);
    const F branch_b =
        hn::Div(hn::Sub(hn::Sub(hn::Add(t_a, t_b), t_c), t_d), da_sq);
    const F branch_c =
        hn::Sub(hn::Sub(hn::Add(hn::Mul(df, hn::Add(sm2, one)), sf),
                        hn::Mul(hn::Sqrt(hn::Mul(daf, df)), sm2)),
                hn::Mul(daf, sf));
    F res = hn::IfThenElse(
        hn::Le(hn::Mul(two, sf), saf), branch_a,
        hn::IfThenElse(hn::Le(hn::Mul(hn::Set(f32, 4.f), df), daf), branch_b,
                       branch_c));
    // dst.a == 0 -> the whole result is src.
    res = hn::IfThenElse(hn::Eq(daf, zero), sf, res);
    return res;
  } else if constexpr (MODE == BlendMode::kDifference) {
    return hn::Sub(hn::Add(sf, df),
                   hn::Mul(two, hn::Min(hn::Mul(sf, daf), hn::Mul(df, saf))));
  } else if constexpr (MODE == BlendMode::kExclusion) {
    return hn::Sub(hn::Add(df, sf), hn::Mul(two, hn::Mul(df, sf)));
  } else if constexpr (MODE == BlendMode::kMultiply) {
    return hn::Add(
        hn::Add(hn::Mul(hn::Sub(one, saf), df), hn::Mul(hn::Sub(one, daf), sf)),
        hn::Mul(sf, df));
  }
}

// Engine for the separable advanced modes. Each group is processed as
// quarter-width u8 sub-chunks converted to f32 (one lane per byte), the
// component formula runs lane-wise with pre-broadcast alphas, and the result
// is spliced with the composite alpha (sa + (1 - sa) * da, or src on
// SoftLight's transparent-dst path) back into the interleaved bytes.
// Quantization mirrors the scalar reference exactly: clamp [0, 1], * 255,
// + 0.5, truncating convert.
template <BlendMode MODE>
static void AdvancedRunKernelT(uint8_t* HWY_RESTRICT dst, size_t count,
                               uint32_t src_word) {
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<hn::Half<decltype(d8)>> df8;
  const hn::Rebind<uint32_t, decltype(df8)> du32;
  const hn::Rebind<float, decltype(df8)> df32;
  const size_t vl = hn::Lanes(d8);
  const size_t sub = hn::Lanes(df8);  // f32 lanes per sub-chunk

  alignas(HWY_MAX_BYTES) uint8_t src_bytes[HWY_MAX_BYTES];
  FillSrcBytes(src_bytes, src_word, vl / 4);

  const auto k255f = hn::Set(df32, 255.0f);
  const auto kHalf = hn::Set(df32, 0.5f);
  const auto kOne = hn::Set(df32, 1.0f);
  const auto kInv255 = hn::Set(df32, 255.0f);
  const auto zero32 = hn::Zero(du32);

  // Lane mask selecting each pixel's alpha byte.
  const auto alpha_lanes =
      hn::Eq(hn::And(hn::Iota(df8, 0), hn::Set(df8, uint8_t{3})),
             hn::Set(df8, uint8_t{3}));

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    for (size_t off = 0; off < vl; off += sub) {
      const auto s8 = hn::LoadU(df8, src_bytes + off);
      const auto d8c = hn::LoadU(df8, dst + px * 4 + off);
      const auto sa8 = BroadcastLaneByte(df8, s8, 3);
      const auto da8 = BroadcastLaneByte(df8, d8c, 3);
      const auto sf =
          hn::Div(hn::ConvertTo(df32, hn::PromoteTo(du32, s8)), kInv255);
      const auto df =
          hn::Div(hn::ConvertTo(df32, hn::PromoteTo(du32, d8c)), kInv255);
      const auto saf =
          hn::Div(hn::ConvertTo(df32, hn::PromoteTo(du32, sa8)), kInv255);
      const auto daf =
          hn::Div(hn::ConvertTo(df32, hn::PromoteTo(du32, da8)), kInv255);

      const auto rf = AdvancedComponent<MODE>(sf, saf, df, daf);
      auto af = hn::Add(saf, hn::Mul(hn::Sub(kOne, saf), daf));
      if constexpr (MODE == BlendMode::kSoftLight) {
        af = hn::IfThenElse(hn::Eq(daf, hn::Zero(df32)), saf, af);
      }

      const auto quantize =
          [&](const hn::Vec<decltype(df32)> v) SKITY_LAMBDA_ATTR {
            const auto clamped = hn::Min(kOne, hn::Max(hn::Zero(df32), v));
            return hn::ConvertTo(du32, hn::Add(hn::Mul(clamped, k255f), kHalf));
          };
      const auto qc = quantize(rf);
      const auto qa = quantize(af);
      const auto out8 = hn::IfThenElse(alpha_lanes, hn::TruncateTo(df8, qa),
                                       hn::TruncateTo(df8, qc));
      hn::StoreU(out8, df8, dst + px * 4 + off);
    }
  }
  for (; px < count; px++) {
    dst32[px] = PorterDuffBlend(src_word, dst32[px], MODE);
  }
}

// The four HSL modes mix channels (luminance / saturation across rgb), which
// the interleaved lane layout cannot express cheaply; they run the scalar
// reference per pixel behind the same kernel-table interface. SWAP selects
// the memory layout: kRGBA words (0xAABBGGRR) convert to the PMColor
// convention around the blend, kBGRA words (0xAARRGGBB) already are it.
template <BlendMode MODE, bool SWAP>
static void HSLRunKernelT(uint8_t* HWY_RESTRICT dst, size_t count,
                          uint32_t src_word) {
  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t s_pm = SWAP ? PMColorSwapRB(src_word) : src_word;
  for (size_t i = 0; i < count; i++) {
    const uint32_t d_pm = SWAP ? PMColorSwapRB(dst32[i]) : dst32[i];
    const uint32_t out = PorterDuffBlend(s_pm, d_pm, MODE);
    dst32[i] = SWAP ? PMColorSwapRB(out) : out;
  }
}

void SolidRunOverlayKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                           uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kOverlay>(dst, count, src_word);
}

void SolidRunDarkenKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                          uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kDarken>(dst, count, src_word);
}

void SolidRunLightenKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                           uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kLighten>(dst, count, src_word);
}

void SolidRunColorDodgeKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                              uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kColorDodge>(dst, count, src_word);
}

void SolidRunColorBurnKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                             uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kColorBurn>(dst, count, src_word);
}

void SolidRunHardLightKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                             uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kHardLight>(dst, count, src_word);
}

void SolidRunSoftLightKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                             uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kSoftLight>(dst, count, src_word);
}

void SolidRunDifferenceKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                              uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kDifference>(dst, count, src_word);
}

void SolidRunExclusionKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                             uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kExclusion>(dst, count, src_word);
}

void SolidRunMultiplyKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                            uint32_t src_word) {
  AdvancedRunKernelT<BlendMode::kMultiply>(dst, count, src_word);
}

void SolidRunHueKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                       uint32_t src_word) {
  HSLRunKernelT<BlendMode::kHue, true>(dst, count, src_word);
}

void SolidRunHueKernelBGRA(uint8_t* HWY_RESTRICT dst, size_t count,
                           uint32_t src_word) {
  HSLRunKernelT<BlendMode::kHue, false>(dst, count, src_word);
}

void SolidRunSaturationKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                              uint32_t src_word) {
  HSLRunKernelT<BlendMode::kSaturation, true>(dst, count, src_word);
}

void SolidRunSaturationKernelBGRA(uint8_t* HWY_RESTRICT dst, size_t count,
                                  uint32_t src_word) {
  HSLRunKernelT<BlendMode::kSaturation, false>(dst, count, src_word);
}

void SolidRunColorKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                         uint32_t src_word) {
  HSLRunKernelT<BlendMode::kColor, true>(dst, count, src_word);
}

void SolidRunColorKernelBGRA(uint8_t* HWY_RESTRICT dst, size_t count,
                             uint32_t src_word) {
  HSLRunKernelT<BlendMode::kColor, false>(dst, count, src_word);
}

void SolidRunLuminosityKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                              uint32_t src_word) {
  HSLRunKernelT<BlendMode::kLuminosity, true>(dst, count, src_word);
}

void SolidRunLuminosityKernelBGRA(uint8_t* HWY_RESTRICT dst, size_t count,
                                  uint32_t src_word) {
  HSLRunKernelT<BlendMode::kLuminosity, false>(dst, count, src_word);
}

// ---------------------------------------------------------------------------
// Gradient fetch + blend kernels
// ---------------------------------------------------------------------------

// Per-pixel-src blend engine, shared by the gradient and image kernels:
// blends one group of premul src pixels (carried in the interleaved byte
// layout) SrcOver onto dst and stores back, masking the store to `rem`
// pixels. B = s + MulDiv255Round(d, 255 - sa) per channel - the exact
// PorterDuffBlend kSrcOver formula (RoundMul(c, 255) == c, so the src term
// needs no scale). A partial uniform coverage then interpolates the blended
// result with the destination - the GPU's write-side semantics
// (ApplyCoverage). Full coverage keeps the plain store: the interpolation
// is the identity there, so the span interior never pays the extra rounds.
//
// The destination load is zero-padded into a stack buffer when the group is
// partial, so a span ending at the buffer end never reads past it; the
// blended garbage lanes are discarded by the masked store.
template <class V8>
static inline void VariableSrcOverStore(V8 s8, uint8_t* HWY_RESTRICT dst,
                                        size_t rem, uint32_t cover) {
  const hn::DFromV<V8> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);
  const size_t group = vl / 4;

  const auto sa8 = BroadcastLaneByte(d8, s8, 3);
  const auto k255 = hn::Set(d16, uint16_t{255});
  const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, s8));
  const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, s8));
  const auto scale_lo =
      hn::Sub(k255, hn::PromoteTo(d16, hn::LowerHalf(d8h, sa8)));
  const auto scale_hi =
      hn::Sub(k255, hn::PromoteTo(d16, hn::UpperHalf(d8h, sa8)));

  alignas(HWY_MAX_BYTES) uint8_t dst_buf[HWY_MAX_BYTES];
  if (rem < group) {
    memcpy(dst_buf, dst, rem * 4);
    memset(dst_buf + rem * 4, 0, vl - rem * 4);
  }
  const auto d8v = rem >= group ? hn::LoadU(d8, dst) : hn::LoadU(d8, dst_buf);
  const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
  const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
  auto r_lo = hn::Add(s_lo, RoundMul(d_lo, scale_lo));
  auto r_hi = hn::Add(s_hi, RoundMul(d_hi, scale_hi));
  if (cover != 255) {
    const auto cover16 = hn::Set(d16, static_cast<uint16_t>(cover));
    r_lo = JointLerp(r_lo, d_lo, cover16);
    r_hi = JointLerp(r_hi, d_hi, cover16);
  }
  const auto out8 =
      hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo));
  if (rem >= group) {
    hn::StoreU(out8, d8, dst);
  } else {
    hn::BlendedStore(out8, hn::FirstN(d8, rem * 4), d8, dst);
  }
}

// Fetches the gradient color per pixel and writes/blends it. The parameter t
// keeps the exact legacy float chain (MapPoint of {x + 0.5f, y + 0.5f},
// nearly-zero snaps, tile remap); the color comes from the per-draw LUT
// (built by BuildGradientLUT from the legacy stop chain) with a linear
// interpolation between adjacent entries, like Skia/blend2D CPU gradients:
//   word = lerp(lut[i], lut[i + 1], frac(t * 255)); word' = AlphaMulQ(cover)
// which stays within about 2 per channel of the scalar brush. The final
// partial group is stored masked; lanes past the span end and decal lanes
// compute harmless values (the index is clamped into the LUT) that the
// masked store / decal select discards.
// Gradient type axes for GradientRunKernelT (mirrors GradientParams::type).
constexpr int kGradLinear = 0;
constexpr int kGradRadial = 1;
constexpr int kGradSweep = 2;
constexpr int kGradConicalGeneral = 3;
constexpr int kGradConicalRadial = 4;
constexpr int kGradConicalStrip = 5;

template <int kGradType, bool kBlendSrcOver>
static void GradientRunKernelT(uint8_t* HWY_RESTRICT dst,
                               const GradientParams* gp, int32_t x, int32_t y,
                               size_t count, uint32_t cover) {
  const GradientParams& p = *gp;

  // Width-generic tags: d8 spans the native width (one group is Lanes(d8) / 4
  // pixels); f32/i32/u32 carry one lane per pixel (same bytes as d8, a
  // quarter of the u8 lanes - Rebind keeps lane counts, hence two Halves).
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const hn::Rebind<int16_t, decltype(d16)> di16;
  const hn::Half<hn::Half<hn::Rebind<float, decltype(d8)>>> f32;
  const hn::Half<hn::Half<hn::Rebind<int32_t, decltype(d8)>>> i32;
  const hn::Half<hn::Half<hn::Rebind<uint32_t, decltype(d8)>>> u32;
  const size_t vl = hn::Lanes(d8);  // bytes; one group is vl / 4 pixels

  // MapPoint terms, in the scalar expression order
  // src.x * m00 + src.y * m01 + m02 (left-associative).
  const auto k05 = hn::Set(f32, 0.5f);
  const auto fy = hn::Set(f32, y + 0.5f);
  const auto m00 = hn::Set(f32, p.m00);
  const auto m01 = hn::Set(f32, p.m01);
  const auto m02 = hn::Set(f32, p.m02);
  const auto m10 = hn::Set(f32, p.m10);
  const auto m11 = hn::Set(f32, p.m11);
  const auto m12 = hn::Set(f32, p.m12);

  const auto zero = hn::Zero(f32);
  const auto one = hn::Set(f32, 1.0f);
  const auto two = hn::Set(f32, 2.0f);
  const auto kHalf = hn::Set(f32, 0.5f);
  const auto kEps = hn::Set(f32, 1.0f / (1 << 12));  // skity kNearlyZero

  const bool decal = p.tile_mode == static_cast<int32_t>(TileMode::kDecal);
  const bool clamp_tile = p.tile_mode == static_cast<int32_t>(TileMode::kClamp);
  const bool repeat_tile =
      p.tile_mode == static_cast<int32_t>(TileMode::kRepeat);
  // kMirror and kDecal keep t through RemapFloatTile's fall-through.

  // Per-gradient uniform classification for the conical general case
  // (mirrors ConicalGradientColorBrush::CalculateConical's branches; the
  // kinds were computed at BuildParams time from the renormalized radius).
  const bool conical_r1_near_one =
      kGradType == kGradConicalGeneral && p.conical_r1_kind == 0;
  const bool conical_r1_gt_one =
      kGradType == kGradConicalGeneral && p.conical_r1_kind == 1;
  const bool conical_pick_min = kGradType == kGradConicalGeneral &&
                                p.conical_r1_kind == 2 &&
                                1.0f - p.conical_f < 0.0f;
  const bool conical_swap01 =
      kGradType == kGradConicalGeneral && p.conical_swap01 != 0;

  // LUT addressing.
  const float lut_last = static_cast<float>(p.lut_entries - 1);
  const auto lut_scale = hn::Set(f32, lut_last);
  const auto lut_max = hn::Set(u32, static_cast<uint32_t>(p.lut_entries - 1));
  const auto k256f = hn::Set(f32, 256.0f);
  const auto k255u = hn::Set(u32, 255u);
  const auto kRound128 = hn::Set(d16, uint16_t{128});

  const size_t group = vl / 4;  // pixels per iteration
  size_t px = 0;
  for (; px < count; px += group) {
    // ---- t -----------------------------------------------------------
    const auto fx = hn::Add(
        hn::ConvertTo(f32, hn::Add(hn::Set(i32, x + static_cast<int32_t>(px)),
                                   hn::Iota(i32, 0))),
        k05);
    const auto u0 = hn::Add(hn::Add(hn::Mul(fx, m00), hn::Mul(fy, m01)), m02);
    auto t = u0;
    // Lanes that a conical case proves transparent before LerpColor (strip
    // discriminant < 0, general xt < 0); merged with decal below.
    auto pre_transparent_mask = hn::MaskFalse(f32);
    if constexpr (kGradType != kGradLinear) {
      const auto v0 = hn::Add(hn::Add(hn::Mul(fx, m10), hn::Mul(fy, m11)), m12);
      if constexpr (kGradType == kGradRadial) {
        t = hn::Sqrt(hn::Add(hn::Mul(u0, u0), hn::Mul(v0, v0)));
      }
      if constexpr (kGradType == kGradSweep) {
        // t = ((Atan2(-v, -u) * k1Over2Pi + 0.5f) + bias) * scale, the scalar
        // SweepGradientColorBrush expression order. Highway's Atan2 handles
        // the signed-zero quadrant contract (atan2(+-0, -0) = +-pi) itself.
        const auto angle = hn::Atan2(f32, hn::Neg(v0), hn::Neg(u0));
        constexpr float k1Over2Pi = 0.1591549430918f;
        t = hn::Mul(
            hn::Add(hn::Add(hn::Mul(angle, hn::Set(f32, k1Over2Pi)), kHalf),
                    hn::Set(f32, p.sweep_bias)),
            hn::Set(f32, p.sweep_scale));
      }
      if constexpr (kGradType == kGradConicalRadial) {
        // t = |(p_local - c0) * scale| * sign - bias.
        const auto px_ = hn::Mul(hn::Sub(u0, hn::Set(f32, p.conical_c0x)),
                                 hn::Set(f32, p.conical_scale));
        const auto py_ = hn::Mul(hn::Sub(v0, hn::Set(f32, p.conical_c0y)),
                                 hn::Set(f32, p.conical_scale));
        t = hn::Sub(
            hn::Mul(hn::Sqrt(hn::Add(hn::Mul(px_, px_), hn::Mul(py_, py_))),
                    hn::Set(f32, p.conical_sign)),
            hn::Set(f32, p.conical_bias));
      }
      if constexpr (kGradType == kGradConicalStrip ||
                    kGradType == kGradConicalGeneral) {
        // Second MapPoint over the case matrix (never composed with the
        // device_to_local map - the scalar chain's float order is kept).
        const auto u2 = hn::Add(hn::Add(hn::Mul(u0, hn::Set(f32, p.n00)),
                                        hn::Mul(v0, hn::Set(f32, p.n01))),
                                hn::Set(f32, p.n02));
        const auto v2 = hn::Add(hn::Add(hn::Mul(u0, hn::Set(f32, p.n10)),
                                        hn::Mul(v0, hn::Set(f32, p.n11))),
                                hn::Set(f32, p.n12));
        if constexpr (kGradType == kGradConicalStrip) {
          // t = r^2 - v2^2; negative discriminant -> transparent, else
          // t = u2 + sqrt(t).
          const auto disc =
              hn::Sub(hn::Set(f32, p.conical_r2), hn::Mul(v2, v2));
          pre_transparent_mask = hn::Lt(disc, zero);
          t = hn::Add(u2, hn::Sqrt(hn::Max(disc, zero)));
        } else {
          // General two-point conical (https://skia.org/docs/dev/design/
          // conical/): solve the quadratic for xt, t = f_ + (1-f_) * xt.
          if (conical_r1_near_one) {
            t = hn::Div(hn::Add(hn::Mul(u2, u2), hn::Mul(v2, v2)), two);
          } else {
            const auto m = hn::Set(f32, p.conical_r1sq - 1.0f);
            const auto r1sq = hn::Set(f32, p.conical_r1sq);
            const auto delta = hn::Add(hn::Mul(m, hn::Mul(v2, v2)),
                                       hn::Mul(r1sq, hn::Mul(u2, u2)));
            const auto s = hn::Sqrt(delta);
            const auto xt1 = hn::Div(hn::Sub(s, u2), m);
            auto xt = xt1;
            if (!conical_r1_gt_one) {
              const auto xt2 = hn::Div(hn::Sub(hn::Neg(s), u2), m);
              xt = conical_pick_min ? hn::Min(xt1, xt2) : hn::Max(xt1, xt2);
              // The scalar only accepts roots when the discriminant is
              // positive; invalid lanes fall back to xt = -1 (transparent).
              xt = hn::IfThenElse(hn::Gt(delta, zero), xt, hn::Set(f32, -1.0f));
            }
            pre_transparent_mask = hn::Lt(xt, zero);
            t = hn::Add(hn::Set(f32, p.conical_f),
                        hn::Mul(hn::Set(f32, 1.0f - p.conical_f), xt));
          }
          if (conical_swap01) {
            t = hn::Sub(one, t);
          }
        }
      }
    }
    // FloatNearlyZero snaps (<=), else-if order.
    t = hn::IfThenElse(hn::Le(hn::Abs(t), kEps), zero, t);
    t = hn::IfThenElse(hn::Le(hn::Abs(hn::Sub(t, one)), kEps), one, t);
    // kDecal outside [0, 1) -> transparent, checked before remapping; conical
    // transparency (discriminant / xt) was decided before the snap.
    const auto zero_mask = decal
                               ? hn::Or(hn::Or(hn::Lt(t, zero), hn::Ge(t, one)),
                                        pre_transparent_mask)
                               : pre_transparent_mask;
    // RemapFloatTile.
    if (clamp_tile) {
      t = hn::Max(zero, hn::Min(one, t));
    } else if (repeat_tile) {
      t = hn::Sub(t, hn::Floor(t));
    } else if (!decal) {  // kMirror
      const auto t1 = hn::Sub(t, one);
      const auto t2 = hn::Sub(
          hn::Sub(t1, hn::Mul(two, hn::Floor(hn::Mul(t1, kHalf)))), one);
      t = hn::Abs(t2);
    }

    // ---- LUT fetch + interpolation -------------------------------------
    const auto u = hn::Mul(t, lut_scale);
    const auto i0 =
        hn::Min(hn::Max(hn::ConvertTo(u32, u), hn::Zero(u32)), lut_max);
    const auto frac_f = hn::Sub(u, hn::ConvertTo(f32, i0));
    // Rounded weight: +0.5 before the truncating convert keeps the lerp
    // error below 1 instead of letting it accumulate with the grid error.
    const auto frac8 = hn::Min(
        hn::ConvertTo(u32, hn::Add(hn::Mul(frac_f, k256f), kHalf)), k255u);
    alignas(HWY_MAX_BYTES) uint32_t i0a[HWY_MAX_BYTES / 4];
    hn::Store(i0, u32, i0a);

    alignas(HWY_MAX_BYTES) uint32_t c0a[HWY_MAX_BYTES / 4];
    alignas(HWY_MAX_BYTES) uint32_t c1a[HWY_MAX_BYTES / 4];
    for (size_t j = 0; j < vl / 4; j++) {
      const uint32_t k = i0a[j];
      c0a[j] = p.lut[k];
      c1a[j] = p.lut[k + 1 == static_cast<uint32_t>(p.lut_entries) ? k : k + 1];
    }
    const auto c0_8 = hn::BitCast(d8, hn::Load(u32, c0a));
    const auto c1_8 = hn::BitCast(d8, hn::Load(u32, c1a));
    const auto frac8b = BroadcastLaneByte(d8, hn::BitCast(d8, frac8), 0);
    const auto c16lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, c0_8));
    const auto c16hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, c0_8));
    // Signed per-channel deltas (two's complement in the u16 lanes): the
    // low bits of the wrapping multiply are exact for negative deltas too,
    // and the arithmetic shift below rounds like MulDiv255Round.
    const auto d16lo =
        hn::Sub(hn::PromoteTo(d16, hn::LowerHalf(d8h, c1_8)), c16lo);
    const auto d16hi =
        hn::Sub(hn::PromoteTo(d16, hn::UpperHalf(d8h, c1_8)), c16hi);
    const auto scaled_lo =
        hn::Add(hn::Mul(d16lo, hn::PromoteTo(d16, hn::LowerHalf(d8h, frac8b))),
                kRound128);
    const auto scaled_hi =
        hn::Add(hn::Mul(d16hi, hn::PromoteTo(d16, hn::UpperHalf(d8h, frac8b))),
                kRound128);
    auto w16lo = hn::Add(
        c16lo,
        hn::BitCast(d16, hn::ShiftRight<8>(hn::BitCast(di16, scaled_lo))));
    auto w16hi = hn::Add(
        c16hi,
        hn::BitCast(d16, hn::ShiftRight<8>(hn::BitCast(di16, scaled_hi))));
    if (p.global_alpha != 255) {
      // Paint alpha at the color level (the GPU's gradient_info.
      // global_alpha uniform), the same MulDiv255Round fold the scalar
      // brush applies - never baked into the LUT (the cache keys on the
      // stop table only).
      const auto ga16 = hn::Set(d16, static_cast<uint16_t>(p.global_alpha));
      w16lo = RoundMul(w16lo, ga16);
      w16hi = RoundMul(w16hi, ga16);
    }
    auto word = hn::BitCast(u32, hn::Combine(d8, hn::TruncateTo(d8h, w16hi),
                                             hn::TruncateTo(d8h, w16lo)));
    word = hn::IfThenElse(hn::RebindMask(u32, zero_mask), hn::Zero(u32), word);

    const size_t rem = count - px;
    if constexpr (!kBlendSrcOver) {
      // kSrc: store the fetched words as-is (the gate keeps partial
      // coverage on the scalar write path, so cover is always 255).
      if (rem >= group) {
        hn::StoreU(word, u32, reinterpret_cast<uint32_t*>(dst + px * 4));
      } else {
        hn::BlendedStore(word, hn::FirstN(u32, rem), u32,
                         reinterpret_cast<uint32_t*>(dst + px * 4));
      }
    } else {
      // Blend the full fetched color SrcOver, then interpolate with the
      // destination at partial coverage - the write-side chain.
      alignas(HWY_MAX_BYTES) uint32_t words[HWY_MAX_BYTES / 4];
      hn::Store(word, u32, words);
      VariableSrcOverStore(
          hn::LoadU(d8, reinterpret_cast<const uint8_t*>(words)), dst + px * 4,
          rem, cover);
    }
  }
}

// kSrc variants: store the fetched (coverage-folded, premul) colors.
void GradientRunLinearSrcKernel(uint8_t* HWY_RESTRICT dst,
                                const GradientParams* gp, int32_t x, int32_t y,
                                size_t count, uint32_t cover) {
  GradientRunKernelT<kGradLinear, false>(dst, gp, x, y, count, cover);
}

void GradientRunRadialSrcKernel(uint8_t* HWY_RESTRICT dst,
                                const GradientParams* gp, int32_t x, int32_t y,
                                size_t count, uint32_t cover) {
  GradientRunKernelT<kGradRadial, false>(dst, gp, x, y, count, cover);
}

void GradientRunSweepSrcKernel(uint8_t* HWY_RESTRICT dst,
                               const GradientParams* gp, int32_t x, int32_t y,
                               size_t count, uint32_t cover) {
  GradientRunKernelT<kGradSweep, false>(dst, gp, x, y, count, cover);
}

void GradientRunConicalGeneralSrcKernel(uint8_t* HWY_RESTRICT dst,
                                        const GradientParams* gp, int32_t x,
                                        int32_t y, size_t count,
                                        uint32_t cover) {
  GradientRunKernelT<kGradConicalGeneral, false>(dst, gp, x, y, count, cover);
}

void GradientRunConicalRadialSrcKernel(uint8_t* HWY_RESTRICT dst,
                                       const GradientParams* gp, int32_t x,
                                       int32_t y, size_t count,
                                       uint32_t cover) {
  GradientRunKernelT<kGradConicalRadial, false>(dst, gp, x, y, count, cover);
}

void GradientRunConicalStripSrcKernel(uint8_t* HWY_RESTRICT dst,
                                      const GradientParams* gp, int32_t x,
                                      int32_t y, size_t count, uint32_t cover) {
  GradientRunKernelT<kGradConicalStrip, false>(dst, gp, x, y, count, cover);
}

// kSrcOver variants: fetch, then blend as a variable-src SrcOver.
void GradientRunLinearSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                                    const GradientParams* gp, int32_t x,
                                    int32_t y, size_t count, uint32_t cover) {
  GradientRunKernelT<kGradLinear, true>(dst, gp, x, y, count, cover);
}

void GradientRunRadialSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                                    const GradientParams* gp, int32_t x,
                                    int32_t y, size_t count, uint32_t cover) {
  GradientRunKernelT<kGradRadial, true>(dst, gp, x, y, count, cover);
}

void GradientRunSweepSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                                   const GradientParams* gp, int32_t x,
                                   int32_t y, size_t count, uint32_t cover) {
  GradientRunKernelT<kGradSweep, true>(dst, gp, x, y, count, cover);
}

void GradientRunConicalGeneralSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                                            const GradientParams* gp, int32_t x,
                                            int32_t y, size_t count,
                                            uint32_t cover) {
  GradientRunKernelT<kGradConicalGeneral, true>(dst, gp, x, y, count, cover);
}

void GradientRunConicalRadialSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                                           const GradientParams* gp, int32_t x,
                                           int32_t y, size_t count,
                                           uint32_t cover) {
  GradientRunKernelT<kGradConicalRadial, true>(dst, gp, x, y, count, cover);
}

void GradientRunConicalStripSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                                          const GradientParams* gp, int32_t x,
                                          int32_t y, size_t count,
                                          uint32_t cover) {
  GradientRunKernelT<kGradConicalStrip, true>(dst, gp, x, y, count, cover);
}

// ---------------------------------------------------------------------------
// Variable-src blend engines (staged gradient rows)
// ---------------------------------------------------------------------------

// The staged gradient path fetches each span into a dense row of premul
// memory words with the kSrc fetch kernels (GradientRun*SrcKernel), then
// blends that row with the mode below. The rows are exact-length, so full
// vector groups plus a scalar tail replace the masked-store machinery of the
// fused kernels. Engines are per-pixel-src generalizations of the solid
// kernels: every per-pixel result equals the scalar PorterDuffBlend for that
// pixel's own src (the Validate fuse sweeps per-pixel src words through the
// shortcut boundaries).
//
// The kSrcOver case keeps its fused kernel (fetch and blend in one pass over
// dst, no staging round trip); kClear and kDst need no src at all and are
// handled at dispatch.

// TermScale with a per-pixel src alpha: kInvSrcA and kSrcA derive from each
// pixel's own alpha instead of a run-wide constant.
template <ScaleKind K, class D16, class V16>
static inline V16 VarTermScale(D16 d16, V16 da16, V16 sa16) {
  // Same 255-based weights as TermScale, but per lane: kOne passes through
  // (RoundMul(c, 255) == c), the src/dst alpha weights come from the staged
  // row and the destination respectively.
  if constexpr (K == ScaleKind::kOne) {
    return hn::Set(d16, uint16_t{255});
  } else if constexpr (K == ScaleKind::kInvSrcA) {
    return hn::Sub(hn::Set(d16, uint16_t{255}), sa16);
  } else if constexpr (K == ScaleKind::kSrcA) {
    return sa16;
  } else if constexpr (K == ScaleKind::kInvDstA) {
    return hn::Sub(hn::Set(d16, uint16_t{255}), da16);
  } else if constexpr (K == ScaleKind::kDstA) {
    return da16;
  } else {
    return hn::Zero(d16);
  }
}

template <BlendMode MODE, ScaleKind SRC, ScaleKind DST>
static void VariableCoeffRunT(uint8_t* HWY_RESTRICT dst,
                              const uint8_t* HWY_RESTRICT src, size_t count) {
  constexpr bool kNeedsSrcA =
      SRC == ScaleKind::kInvSrcA || SRC == ScaleKind::kSrcA ||
      DST == ScaleKind::kInvSrcA || DST == ScaleKind::kSrcA;
  constexpr bool kNeedsDstA =
      SRC == ScaleKind::kInvDstA || SRC == ScaleKind::kDstA ||
      DST == ScaleKind::kInvDstA || DST == ScaleKind::kDstA;

  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto s8 = hn::LoadU(d8, src + px * 4);
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, s8));
    const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, s8));
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    auto sa_lo = hn::Zero(d16);
    auto sa_hi = hn::Zero(d16);
    if constexpr (kNeedsSrcA) {
      const auto sa8 = BroadcastLaneByte(d8, s8, 3);
      sa_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, sa8));
      sa_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, sa8));
    }
    auto da_lo = hn::Zero(d16);
    auto da_hi = hn::Zero(d16);
    if constexpr (kNeedsDstA) {
      const auto da8 = BroadcastLaneByte(d8, d8v, 3);
      da_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, da8));
      da_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, da8));
    }
    const auto term_add = [&](const auto& src16, const auto& dst16,
                              const auto& sa16,
                              const auto& da16) SKITY_LAMBDA_ATTR {
      return hn::Add(RoundMul(src16, VarTermScale<SRC>(d16, da16, sa16)),
                     RoundMul(dst16, VarTermScale<DST>(d16, da16, sa16)));
    };
    const auto r_lo = term_add(s_lo, d_lo, sa_lo, da_lo);
    const auto r_hi = term_add(s_hi, d_hi, sa_hi, da_hi);
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  for (; px < count; px++) {
    dst32[px] = PorterDuffBlend(src32[px], dst32[px], MODE);
  }
}

// The three dedicated coeff shapes (saturating add, rounding product,
// screen), parameterized over the per-group combine like SolidRun*.
template <BlendMode MODE>
static void VariableByteRunT(uint8_t* HWY_RESTRICT dst,
                             const uint8_t* HWY_RESTRICT src, size_t count) {
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);
  const auto k255 = hn::Set(d16, uint16_t{255});

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto s8 = hn::LoadU(d8, src + px * 4);
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, s8));
    const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, s8));
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    hn::Vec<decltype(d16)> r_lo;
    hn::Vec<decltype(d16)> r_hi;
    if constexpr (MODE == BlendMode::kPlus) {
      // r = min(s + d, 255) per channel (saturating add).
      r_lo = hn::Min(hn::Add(s_lo, d_lo), k255);
      r_hi = hn::Min(hn::Add(s_hi, d_hi), k255);
    } else if constexpr (MODE == BlendMode::kModulate) {
      // r = s * d per channel (MulDiv255Round rounding product).
      r_lo = RoundMul(s_lo, d_lo);
      r_hi = RoundMul(s_hi, d_hi);
    } else {
      // kScreen: r = s + d - s * d per channel.
      r_lo = hn::Sub(hn::Add(s_lo, d_lo), RoundMul(s_lo, d_lo));
      r_hi = hn::Sub(hn::Add(s_hi, d_hi), RoundMul(s_hi, d_hi));
    }
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  for (; px < count; px++) {
    dst32[px] = PorterDuffBlend(src32[px], dst32[px], MODE);
  }
}

// Variable-src separable advanced modes: same f32 lane layout and component
// formulas as AdvancedRunKernelT, with sf/saf loaded from the staged row
// instead of a broadcast constant. Quantization and the composite alpha are
// identical to the solid engine.
template <BlendMode MODE>
static void VariableAdvancedRunT(uint8_t* HWY_RESTRICT dst,
                                 const uint8_t* HWY_RESTRICT src,
                                 size_t count) {
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<hn::Half<decltype(d8)>> df8;
  const hn::Rebind<uint32_t, decltype(df8)> du32;
  const hn::Rebind<float, decltype(df8)> df32;
  const size_t vl = hn::Lanes(d8);
  const size_t sub = hn::Lanes(df8);  // f32 lanes per sub-chunk

  const auto k255f = hn::Set(df32, 255.0f);
  const auto kHalf = hn::Set(df32, 0.5f);
  const auto kOne = hn::Set(df32, 1.0f);
  const auto zero32 = hn::Zero(du32);

  // Lane mask selecting each pixel's alpha byte.
  const auto alpha_lanes =
      hn::Eq(hn::And(hn::Iota(df8, 0), hn::Set(df8, uint8_t{3})),
             hn::Set(df8, uint8_t{3}));

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    for (size_t off = 0; off < vl; off += sub) {
      const auto s8 = hn::LoadU(df8, src + px * 4 + off);
      const auto d8c = hn::LoadU(df8, dst + px * 4 + off);
      const auto sa8 = BroadcastLaneByte(df8, s8, 3);
      const auto da8 = BroadcastLaneByte(df8, d8c, 3);
      const auto sf =
          hn::Div(hn::ConvertTo(df32, hn::PromoteTo(du32, s8)), k255f);
      const auto df =
          hn::Div(hn::ConvertTo(df32, hn::PromoteTo(du32, d8c)), k255f);
      const auto saf =
          hn::Div(hn::ConvertTo(df32, hn::PromoteTo(du32, sa8)), k255f);
      const auto daf =
          hn::Div(hn::ConvertTo(df32, hn::PromoteTo(du32, da8)), k255f);

      const auto rf = AdvancedComponent<MODE>(sf, saf, df, daf);
      auto af = hn::Add(saf, hn::Mul(hn::Sub(kOne, saf), daf));
      if constexpr (MODE == BlendMode::kSoftLight) {
        af = hn::IfThenElse(hn::Eq(daf, hn::Zero(df32)), saf, af);
      }

      const auto quantize =
          [&](const hn::Vec<decltype(df32)> v) SKITY_LAMBDA_ATTR {
            const auto clamped = hn::Min(kOne, hn::Max(hn::Zero(df32), v));
            return hn::ConvertTo(du32, hn::Add(hn::Mul(clamped, k255f), kHalf));
          };
      const auto qc = quantize(rf);
      const auto qa = quantize(af);
      const auto out8 = hn::IfThenElse(alpha_lanes, hn::TruncateTo(df8, qa),
                                       hn::TruncateTo(df8, qc));
      hn::StoreU(out8, df8, dst + px * 4 + off);
    }
  }
  for (; px < count; px++) {
    dst32[px] = PorterDuffBlend(src32[px], dst32[px], MODE);
  }
}

// The three WeightedSum modes for the staged per-pixel-src path: like the
// solid engine, but both weights come from the pixels themselves (src alpha
// from the staged row, dst alpha from the destination). The joint round
// needs the u32 WeightedSum32 core; MODE picks the weight pairing of the
// scalar PorterDuffBlend formulas, and the tail blends through them.
template <BlendMode MODE>
static void VariableWeightedSumT(uint8_t* HWY_RESTRICT dst,
                                 const uint8_t* HWY_RESTRICT src,
                                 size_t count) {
  // Same quarter-width sub-chunk layout as the solid WeightedSum engine;
  // both weights come from the pixels themselves (src alpha from the staged
  // row, dst alpha from the destination).
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<hn::Half<decltype(d8)>> d8q;
  const hn::Rebind<uint16_t, decltype(d8q)> d16q;
  const hn::Rebind<uint32_t, decltype(d8q)> d32;
  const size_t vl = hn::Lanes(d8);
  const size_t sub = hn::Lanes(d8q);
  const auto k255 = hn::Set(d32, 255u);

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    for (size_t off = 0; off < vl; off += sub) {
      const auto s8v = hn::LoadU(d8q, src + px * 4 + off);
      const auto d8v = hn::LoadU(d8q, dst + px * 4 + off);
      const auto sa8 = BroadcastLaneByte(d8q, s8v, 3);
      const auto da8 = BroadcastLaneByte(d8q, d8v, 3);
      const auto s32 = hn::PromoteTo(d32, s8v);
      const auto d32v = hn::PromoteTo(d32, d8v);
      const auto sa32 = hn::PromoteTo(d32, sa8);
      const auto da32 = hn::PromoteTo(d32, da8);
      const auto inv_sa32 = hn::Sub(k255, sa32);
      const auto inv_da32 = hn::Sub(k255, da32);
      hn::Vec<decltype(d32)> sum;
      if constexpr (MODE == BlendMode::kSrcATop) {
        // r = s * da + d * (255 - sa)
        sum = WeightedSum32(s32, da32, d32v, inv_sa32);
      } else if constexpr (MODE == BlendMode::kDstATop) {
        // r = d * sa + s * (255 - da)
        sum = WeightedSum32(d32v, sa32, s32, inv_da32);
      } else {
        // kXor: r = s * (255 - da) + d * (255 - sa)
        sum = WeightedSum32(s32, inv_da32, d32v, inv_sa32);
      }
      const auto r16 = hn::TruncateTo(d16q, sum);
      hn::StoreU(hn::TruncateTo(d8q, r16), d8q, dst + px * 4 + off);
    }
  }
  for (; px < count; px++) {
    dst32[px] = PorterDuffBlend(src32[px], dst32[px], MODE);
  }
}

// kSrcOver: r = s + (1 - sa) * d (for 1:1 blits and color-filter staged rows).
void VariableRunSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                              const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableCoeffRunT<BlendMode::kSrcOver, ScaleKind::kOne, ScaleKind::kInvSrcA>(
      dst, src, count);
}

// kSrcOver with write-side partial coverage: blend per-pixel src over dst,
// then interpolate toward dst by cover via JointLerp.
void VariableRunSrcOverCoverKernel(uint8_t* HWY_RESTRICT dst,
                                   const uint8_t* HWY_RESTRICT src,
                                   size_t count, uint32_t cover) {
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);
  const auto k255 = hn::Set(d16, uint16_t{255});
  const auto cover16 = hn::Set(d16, static_cast<uint16_t>(cover));

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto s8 = hn::LoadU(d8, src + px * 4);
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, s8));
    const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, s8));
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    const auto sa8 = BroadcastLaneByte(d8, s8, 3);
    const auto inv_sa_lo =
        hn::Sub(k255, hn::PromoteTo(d16, hn::LowerHalf(d8h, sa8)));
    const auto inv_sa_hi =
        hn::Sub(k255, hn::PromoteTo(d16, hn::UpperHalf(d8h, sa8)));
    const auto b_lo = hn::Add(s_lo, RoundMul(d_lo, inv_sa_lo));
    const auto b_hi = hn::Add(s_hi, RoundMul(d_hi, inv_sa_hi));
    const auto r_lo = JointLerp(b_lo, d_lo, cover16);
    const auto r_hi = JointLerp(b_hi, d_hi, cover16);
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  for (; px < count; px++) {
    dst32[px] = ApplyCoverage(
        PorterDuffBlend(src32[px], dst32[px], BlendMode::kSrcOver), dst32[px],
        static_cast<uint8_t>(cover));
  }
}

// kSrcOver with a per-pixel write-side A8 mask (shader-filled glyph rows):
// blend each fetched source pixel over dst, then interpolate toward dst by
// the mask byte. Fuses VariableRunSrcOverKernel + ApplyMaskRunKernel into one
// pass; the mask expansion mirrors ApplyMaskChunks, with the same narrowing
// passes so short glyph rows stay vectorized.
template <class D8>
static inline size_t VariableSrcOverMaskChunks(
    D8 d8, uint8_t* HWY_RESTRICT dst, const uint8_t* HWY_RESTRICT src,
    const uint8_t* HWY_RESTRICT mask_row, size_t px, size_t count) {
  const hn::Half<D8> d8h;
  const hn::Rebind<uint16_t, hn::Half<D8>> d16;
  const hn::CappedTag<uint8_t, 4> d4;
  const size_t group = hn::Lanes(d8) / 4;
  const auto k255 = hn::Set(d16, uint16_t{255});
  const auto mask_idx =
      hn::And(hn::ShiftRight<2>(hn::Iota(d8, 0)), hn::Set(d8, uint8_t{3}));

  for (; px + group <= count; px += group) {
    alignas(HWY_MAX_BYTES) uint8_t mask_buf[HWY_MAX_BYTES];
    for (size_t lane = 0; lane * 4 < group; lane++) {
      hn::StoreU(hn::LoadU(d4, mask_row + px + lane * 4), d4,
                 mask_buf + lane * 16);
    }
    const auto mask8 = hn::TableLookupBytes(hn::LoadU(d8, mask_buf), mask_idx);
    const auto m_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, mask8));
    const auto m_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, mask8));
    const auto s8 = hn::LoadU(d8, src + px * 4);
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, s8));
    const auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, s8));
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    const auto sa8 = BroadcastLaneByte(d8, s8, 3);
    const auto inv_sa_lo =
        hn::Sub(k255, hn::PromoteTo(d16, hn::LowerHalf(d8h, sa8)));
    const auto inv_sa_hi =
        hn::Sub(k255, hn::PromoteTo(d16, hn::UpperHalf(d8h, sa8)));
    const auto b_lo = hn::Add(s_lo, RoundMul(d_lo, inv_sa_lo));
    const auto b_hi = hn::Add(s_hi, RoundMul(d_hi, inv_sa_hi));
    const auto r_lo = JointLerp(b_lo, d_lo, m_lo);
    const auto r_hi = JointLerp(b_hi, d_hi, m_hi);
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  return px;
}

void VariableRunSrcOverMaskKernel(uint8_t* HWY_RESTRICT dst,
                                  const uint8_t* HWY_RESTRICT src,
                                  const uint8_t* HWY_RESTRICT mask_row,
                                  size_t count) {
  const hn::ScalableTag<uint8_t> d8;
  size_t px = 0;
  if (count >= hn::Lanes(d8) / 4) {
    px = VariableSrcOverMaskChunks(d8, dst, src, mask_row, px, count);
  }
  if constexpr (HWY_MAX_BYTES >= 32) {
    const hn::Half<decltype(d8)> d8h;
    if (count - px >= hn::Lanes(d8h) / 4) {
      px = VariableSrcOverMaskChunks(d8h, dst, src, mask_row, px, count);
    }
  }
  if constexpr (HWY_MAX_BYTES >= 64) {
    const hn::Half<hn::Half<decltype(d8)>> d8q;
    if (count - px >= hn::Lanes(d8q) / 4) {
      px = VariableSrcOverMaskChunks(d8q, dst, src, mask_row, px, count);
    }
  }
  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
  for (; px < count; px++) {
    dst32[px] = ApplyCoverage(
        PorterDuffBlend(src32[px], dst32[px], BlendMode::kSrcOver), dst32[px],
        mask_row[px]);
  }
}

// Write-side constant-coverage interpolation: dst[i] = lerp(dst[i], blended[i],
// cover) with JointLerp, bit-exact with ApplyCoverage. Lets every non-SrcOver
// mode serve partial-coverage spans without a per-mode cover kernel family.
void ApplyCoverRunKernel(uint8_t* HWY_RESTRICT dst,
                         const uint8_t* HWY_RESTRICT blended, size_t count,
                         uint32_t cover) {
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);
  const auto cover16 = hn::Set(d16, static_cast<uint16_t>(cover));

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t* blended32 = reinterpret_cast<const uint32_t*>(blended);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto b8 = hn::LoadU(d8, blended + px * 4);
    const auto d8v = hn::LoadU(d8, dst + px * 4);
    const auto b_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, b8));
    const auto b_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, b8));
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    const auto r_lo = JointLerp(b_lo, d_lo, cover16);
    const auto r_hi = JointLerp(b_hi, d_hi, cover16);
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
        d8, dst + px * 4);
  }
  for (; px < count; px++) {
    dst32[px] =
        ApplyCoverage(blended32[px], dst32[px], static_cast<uint8_t>(cover));
  }
}

// Word-level R/B swap on u32 lanes (PMColorSwapRB as a vector op), used when
// the texture's channel order differs from the destination's.
template <class V32>
static inline V32 SwapRBWords(V32 x) {
  const hn::DFromV<V32> d32;
  const auto keep = hn::Set(d32, uint32_t{0xFF00FF00});
  const auto m0 = hn::Set(d32, uint32_t{0x000000FF});
  const auto m2 = hn::Set(d32, uint32_t{0x00FF0000});
  return hn::Or(hn::And(x, keep), hn::Or(hn::And(hn::ShiftRight<16>(x), m0),
                                         hn::And(hn::ShiftLeft<16>(x), m2)));
}

// Contiguous row preparation for 1:1 image blits when the texture is unpremul
// or the paint carries alpha < 255 (or the texture channel order differs from
// the destination's): premultiplies RGB against alpha (when !src_premul),
// folds global_alpha with MulDiv255Round, and optionally swaps R/B, bit-exact
// with PixmapBrush::CalculateColor + BrushH.
void PrepareBlitRowKernel(uint8_t* HWY_RESTRICT dst,
                          const uint8_t* HWY_RESTRICT src, size_t count,
                          bool src_premul, uint32_t global_alpha,
                          uint32_t swap_rb) {
  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const size_t vl = hn::Lanes(d8);
  const auto alpha_lanes =
      hn::Eq(hn::And(hn::Iota(d16, 0), hn::Set(d16, uint16_t{3})),
             hn::Set(d16, uint16_t{3}));
  const auto ga16 = hn::Set(d16, static_cast<uint16_t>(global_alpha));

  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
  size_t px = 0;
  for (; px + vl / 4 <= count; px += vl / 4) {
    const auto s8 = hn::LoadU(d8, src + px * 4);
    auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, s8));
    auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, s8));
    if (!src_premul) {
      const auto a8 = BroadcastLaneByte(d8, s8, 3);
      const auto a_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, a8));
      const auto a_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, a8));
      s_lo = hn::IfThenElse(alpha_lanes, s_lo, RoundMul(s_lo, a_lo));
      s_hi = hn::IfThenElse(alpha_lanes, s_hi, RoundMul(s_hi, a_hi));
    }
    if (global_alpha != 255) {
      s_lo = RoundMul(s_lo, ga16);
      s_hi = RoundMul(s_hi, ga16);
    }
    hn::StoreU(
        hn::Combine(d8, hn::TruncateTo(d8h, s_hi), hn::TruncateTo(d8h, s_lo)),
        d8, dst + px * 4);
  }
  const uint32_t opacity =
      ColorSetARGB(global_alpha, global_alpha, global_alpha, global_alpha);
  const bool swap = swap_rb != 0;
  if (swap) {
    // One extra u32 pass rewrites the channel order for the whole row chunk;
    // the per-lane folds above commute with the lane permutation.
    const hn::Repartition<uint32_t, decltype(d8)> d32w;
    const size_t vlw = hn::Lanes(d32w);
    size_t w = 0;
    for (; w + vlw <= count; w += vlw) {
      hn::StoreU(SwapRBWords(hn::LoadU(d32w, dst32 + w)), d32w, dst32 + w);
    }
    for (; w < count; w++) {
      dst32[w] = PMColorSwapRB(dst32[w]);
    }
  }
  for (; px < count; px++) {
    uint32_t pm = src32[px];
    if (!src_premul) {
      pm = ColorToPMColor(pm);
    }
    if (global_alpha != 255) {
      pm = PMColorMul(pm, opacity);
    }
    dst32[px] = swap ? PMColorSwapRB(pm) : pm;
  }
}

// kDstOver: r = d + (1 - da) * s
void VariableRunDstOverKernel(uint8_t* HWY_RESTRICT dst,
                              const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableCoeffRunT<BlendMode::kDstOver, ScaleKind::kInvDstA, ScaleKind::kOne>(
      dst, src, count);
}

// kSrcIn: r = s * da
void VariableRunSrcInKernel(uint8_t* HWY_RESTRICT dst,
                            const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableCoeffRunT<BlendMode::kSrcIn, ScaleKind::kDstA, ScaleKind::kZero>(
      dst, src, count);
}

// kDstIn: r = d * sa
void VariableRunDstInKernel(uint8_t* HWY_RESTRICT dst,
                            const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableCoeffRunT<BlendMode::kDstIn, ScaleKind::kZero, ScaleKind::kSrcA>(
      dst, src, count);
}

// kSrcOut: r = s * (1 - da)
void VariableRunSrcOutKernel(uint8_t* HWY_RESTRICT dst,
                             const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableCoeffRunT<BlendMode::kSrcOut, ScaleKind::kInvDstA, ScaleKind::kZero>(
      dst, src, count);
}

// kDstOut: r = d * (1 - sa)
void VariableRunDstOutKernel(uint8_t* HWY_RESTRICT dst,
                             const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableCoeffRunT<BlendMode::kDstOut, ScaleKind::kZero, ScaleKind::kInvSrcA>(
      dst, src, count);
}

// kSrcATop: r = s * da + d * (1 - sa) - joint-round WeightedSum form.
void VariableRunSrcATopKernel(uint8_t* HWY_RESTRICT dst,
                              const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableWeightedSumT<BlendMode::kSrcATop>(dst, src, count);
}

// kDstATop: r = d * sa + s * (1 - da)
void VariableRunDstATopKernel(uint8_t* HWY_RESTRICT dst,
                              const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableWeightedSumT<BlendMode::kDstATop>(dst, src, count);
}

// kXor: r = s * (1 - da) + d * (1 - sa)
void VariableRunXorKernel(uint8_t* HWY_RESTRICT dst,
                          const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableWeightedSumT<BlendMode::kXor>(dst, src, count);
}

void VariableRunPlusKernel(uint8_t* HWY_RESTRICT dst,
                           const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableByteRunT<BlendMode::kPlus>(dst, src, count);
}

void VariableRunModulateKernel(uint8_t* HWY_RESTRICT dst,
                               const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableByteRunT<BlendMode::kModulate>(dst, src, count);
}

void VariableRunScreenKernel(uint8_t* HWY_RESTRICT dst,
                             const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableByteRunT<BlendMode::kScreen>(dst, src, count);
}

void VariableRunOverlayKernel(uint8_t* HWY_RESTRICT dst,
                              const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableAdvancedRunT<BlendMode::kOverlay>(dst, src, count);
}

void VariableRunDarkenKernel(uint8_t* HWY_RESTRICT dst,
                             const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableAdvancedRunT<BlendMode::kDarken>(dst, src, count);
}

void VariableRunLightenKernel(uint8_t* HWY_RESTRICT dst,
                              const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableAdvancedRunT<BlendMode::kLighten>(dst, src, count);
}

void VariableRunColorDodgeKernel(uint8_t* HWY_RESTRICT dst,
                                 const uint8_t* HWY_RESTRICT src,
                                 size_t count) {
  VariableAdvancedRunT<BlendMode::kColorDodge>(dst, src, count);
}

void VariableRunColorBurnKernel(uint8_t* HWY_RESTRICT dst,
                                const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableAdvancedRunT<BlendMode::kColorBurn>(dst, src, count);
}

void VariableRunHardLightKernel(uint8_t* HWY_RESTRICT dst,
                                const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableAdvancedRunT<BlendMode::kHardLight>(dst, src, count);
}

void VariableRunSoftLightKernel(uint8_t* HWY_RESTRICT dst,
                                const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableAdvancedRunT<BlendMode::kSoftLight>(dst, src, count);
}

void VariableRunDifferenceKernel(uint8_t* HWY_RESTRICT dst,
                                 const uint8_t* HWY_RESTRICT src,
                                 size_t count) {
  VariableAdvancedRunT<BlendMode::kDifference>(dst, src, count);
}

void VariableRunExclusionKernel(uint8_t* HWY_RESTRICT dst,
                                const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableAdvancedRunT<BlendMode::kExclusion>(dst, src, count);
}

void VariableRunMultiplyKernel(uint8_t* HWY_RESTRICT dst,
                               const uint8_t* HWY_RESTRICT src, size_t count) {
  VariableAdvancedRunT<BlendMode::kMultiply>(dst, src, count);
}

// ---------------------------------------------------------------------------
// Image fetch + blend kernels
// ---------------------------------------------------------------------------

// RemapFloatTile on f32 lanes; branch order mirrors the scalar function.
// kDecal falls through (t passes through unchanged) - the decal early-out is
// a mask on the raw uv applied by the caller, like the scalar GetColor.
template <class F>
static inline F RemapTileLanes(F t, int32_t tile_mode) {
  const hn::DFromV<F> f;
  const auto zero = hn::Zero(f);
  const auto one = hn::Set(f, 1.0f);
  const auto two = hn::Set(f, 2.0f);
  const auto half = hn::Set(f, 0.5f);
  if (tile_mode == static_cast<int32_t>(TileMode::kClamp)) {
    return hn::Max(zero, hn::Min(one, t));
  } else if (tile_mode == static_cast<int32_t>(TileMode::kRepeat)) {
    return hn::Sub(t, hn::Floor(t));
  } else if (tile_mode == static_cast<int32_t>(TileMode::kMirror)) {
    const auto t1 = hn::Sub(t, one);
    const auto t2 =
        hn::Sub(hn::Sub(t1, hn::Mul(two, hn::Floor(hn::Mul(t1, half)))), one);
    return hn::Abs(t2);
  }
  return t;  // kDecal
}

// One transfer-curve stage on every lane, ColorSpaceEvalTransferFn's shape
// (x < tf[4] ? linear-or-mirror segment : pow(max(tf[1]*x + tf[2], 0),
// tf[0]) + tf[5]; tf[3] == 0 && tf[6] == 0 selects the -pow(-x, g) mirror).
// The pow runs through hn::Pow, whose last bits differ from the scalar
// chain's libm powf - the fuse checks the composed block with a +/- 1 byte
// tolerance, matching the approved color-space takeover contract.
template <class F>
static inline hn::VFromD<F> ColorTransformCurve(F f, hn::VFromD<F> x,
                                                const float tf[7]) {
  const auto zero = hn::Zero(f);
  const auto g = hn::Set(f, tf[0]);
  const auto base =
      hn::Max(hn::Add(hn::Mul(x, hn::Set(f, tf[1])), hn::Set(f, tf[2])), zero);
  const auto high = hn::Add(hn::Pow(f, base, g), hn::Set(f, tf[5]));
  hn::VFromD<F> low;
  if (tf[3] == 0.f && tf[6] == 0.f) {
    low = hn::Neg(hn::Pow(f, hn::Neg(x), g));
  } else {
    low = hn::Add(hn::Mul(x, hn::Set(f, tf[3])), hn::Set(f, tf[6]));
  }
  return hn::IfThenElse(hn::Lt(x, hn::Set(f, tf[4])), low, high);
}

// BitmapSampler::GetColor's conversion + quantization block over one
// channel-planar pixel group: the logical R, G, B, A sampled floats in,
// texture-order color words out. Premul textures divide by alpha (guarded
// w > 0), run decode curve -> gamut matrix -> encode curve, clamp the
// unpremul RGB to [0, 1] and re-multiply by the ORIGINAL alpha; unpremul
// textures transform straight through (the quantization clamp is the only
// one). Gamut rows keep the scalar association (separate Mul/Add, no
// contraction); the quantization is Color4fToColor's truncating cast.
template <class F, class DI, class DU>
static inline hn::VFromD<DU> ColorTransformBlock(
    F f, DI di, DU du, hn::VFromD<F> r, hn::VFromD<F> g, hn::VFromD<F> b,
    hn::VFromD<F> a, const ColorTransformParams& t, bool src_premul,
    bool tex_bgra) {
  const auto zero = hn::Zero(f);
  const auto one = hn::Set(f, 1.f);
  if (src_premul) {
    const auto pos = hn::Gt(a, zero);
    const auto sa = hn::IfThenElse(pos, a, one);
    r = hn::IfThenElse(pos, hn::Div(r, sa), zero);
    g = hn::IfThenElse(pos, hn::Div(g, sa), zero);
    b = hn::IfThenElse(pos, hn::Div(b, sa), zero);
    if (t.decode) {
      r = ColorTransformCurve(f, r, t.decode_fn);
      g = ColorTransformCurve(f, g, t.decode_fn);
      b = ColorTransformCurve(f, b, t.decode_fn);
    }
    if (t.gamut) {
      const float* m = t.gamut_matrix;
      const auto in0 = r;
      const auto in1 = g;
      const auto in2 = b;
      r = hn::Add(hn::Add(hn::Mul(in0, hn::Set(f, m[0])),
                          hn::Mul(in1, hn::Set(f, m[1]))),
                  hn::Mul(in2, hn::Set(f, m[2])));
      g = hn::Add(hn::Add(hn::Mul(in0, hn::Set(f, m[3])),
                          hn::Mul(in1, hn::Set(f, m[4]))),
                  hn::Mul(in2, hn::Set(f, m[5])));
      b = hn::Add(hn::Add(hn::Mul(in0, hn::Set(f, m[6])),
                          hn::Mul(in1, hn::Set(f, m[7]))),
                  hn::Mul(in2, hn::Set(f, m[8])));
    }
    if (t.encode) {
      r = ColorTransformCurve(f, r, t.encode_fn);
      g = ColorTransformCurve(f, g, t.encode_fn);
      b = ColorTransformCurve(f, b, t.encode_fn);
    }
    const auto hi = hn::Set(f, 1.f);
    r = hn::Mul(hn::Min(hn::Max(r, zero), hi), a);
    g = hn::Mul(hn::Min(hn::Max(g, zero), hi), a);
    b = hn::Mul(hn::Min(hn::Max(b, zero), hi), a);
  } else {
    if (t.decode) {
      r = ColorTransformCurve(f, r, t.decode_fn);
      g = ColorTransformCurve(f, g, t.decode_fn);
      b = ColorTransformCurve(f, b, t.decode_fn);
    }
    if (t.gamut) {
      const float* m = t.gamut_matrix;
      const auto in0 = r;
      const auto in1 = g;
      const auto in2 = b;
      r = hn::Add(hn::Add(hn::Mul(in0, hn::Set(f, m[0])),
                          hn::Mul(in1, hn::Set(f, m[1]))),
                  hn::Mul(in2, hn::Set(f, m[2])));
      g = hn::Add(hn::Add(hn::Mul(in0, hn::Set(f, m[3])),
                          hn::Mul(in1, hn::Set(f, m[4]))),
                  hn::Mul(in2, hn::Set(f, m[5])));
      b = hn::Add(hn::Add(hn::Mul(in0, hn::Set(f, m[6])),
                          hn::Mul(in1, hn::Set(f, m[7]))),
                  hn::Mul(in2, hn::Set(f, m[8])));
    }
    if (t.encode) {
      r = ColorTransformCurve(f, r, t.encode_fn);
      g = ColorTransformCurve(f, g, t.encode_fn);
      b = ColorTransformCurve(f, b, t.encode_fn);
    }
  }
  // Color4fToColor: clamp(v * 255, 0, 255), truncating convert; pack in
  // texture byte order (BGRA textures hold R at byte 2).
  const auto k255 = hn::Set(f, 255.f);
  const auto qr =
      hn::ConvertTo(di, hn::Min(hn::Max(hn::Mul(r, k255), zero), k255));
  const auto qg =
      hn::ConvertTo(di, hn::Min(hn::Max(hn::Mul(g, k255), zero), k255));
  const auto qb =
      hn::ConvertTo(di, hn::Min(hn::Max(hn::Mul(b, k255), zero), k255));
  const auto qa =
      hn::ConvertTo(di, hn::Min(hn::Max(hn::Mul(a, k255), zero), k255));
  const int rs = tex_bgra ? 16 : 0;
  const int bs = tex_bgra ? 0 : 16;
  const auto wr = hn::ShiftLeftSame(qr, rs);
  const auto wg = hn::ShiftLeftSame(qg, 8);
  const auto wb = hn::ShiftLeftSame(qb, bs);
  const auto wa = hn::ShiftLeftSame(qa, 24);
  return hn::BitCast(du, hn::Or(hn::Or(wr, wg), hn::Or(wb, wa)));
}

// Fetches the image color per pixel and writes/blends it, bit-exact with the
// legacy PixmapBrush chain (BitmapSampler::GetColor through BlendPixelH):
// the uv transform and tile remap run on f32 lanes, the texel gather goes
// through a stored offset array (no SIMD gather on the baseline targets), and
// the bilinear combination reproduces SampleUnitLinear's exact float
// expression, so every lane agrees with the scalar sampler to the bit. The
// premul (unpremul textures), coverage and blend folds reuse the u16 engine
// ops; the store is masked to the span tail and decal lanes are zeroed like
// the scalar GetColor's transparent early-out. Every index is clamped into
// the texture after the tile addressing, so overflowed or out-of-range uv
// lanes (decal axes stay unremapped) still gather in-bounds.
template <bool kLinear, bool kBlendSrcOver>
static void ImageRunKernelT(uint8_t* HWY_RESTRICT dst, const ImageParams* ip,
                            int32_t x, int32_t y, size_t count,
                            uint32_t alpha) {
  const ImageParams& p = *ip;

  const hn::ScalableTag<uint8_t> d8;
  const hn::Half<decltype(d8)> d8h;
  const hn::Rebind<uint16_t, decltype(d8h)> d16;
  const hn::Half<hn::Half<hn::Rebind<float, decltype(d8)>>> f32;
  const hn::Half<hn::Half<hn::Rebind<int32_t, decltype(d8)>>> i32;
  const hn::Half<hn::Half<hn::Rebind<uint32_t, decltype(d8)>>> u32;
  const size_t vl = hn::Lanes(d8);
  const size_t group = vl / 4;  // pixels per iteration

  // MapPoint terms, in the scalar expression order. How the uv chain below
  // is contracted follows the platform's compiled scalar sampler: see the
  // comment at the chain.
  const auto k05 = hn::Set(f32, 0.5f);
  const auto fy = hn::Set(f32, y + 0.5f);
  const auto m00 = hn::Set(f32, p.m00);
  const auto m01 = hn::Set(f32, p.m01);
  const auto m02 = hn::Set(f32, p.m02);
  const auto m10 = hn::Set(f32, p.m10);
  const auto m11 = hn::Set(f32, p.m11);
  const auto m12 = hn::Set(f32, p.m12);

  const auto zero = hn::Zero(f32);
  const auto one = hn::Set(f32, 1.0f);

  const bool x_decal = p.x_tile_mode == static_cast<int32_t>(TileMode::kDecal);
  const bool y_decal = p.y_tile_mode == static_cast<int32_t>(TileMode::kDecal);
  const bool x_repeat =
      p.x_tile_mode == static_cast<int32_t>(TileMode::kRepeat);
  const bool y_repeat =
      p.y_tile_mode == static_cast<int32_t>(TileMode::kRepeat);

  const auto i_zero = hn::Zero(i32);
  const auto k4 = hn::Set(u32, 4u);
  // Alpha byte lanes of the promoted halves (bytes 4k + 3); the halves split
  // at vl / 2, a multiple of 4, so one mask serves both.
  const auto alpha_lanes =
      hn::Eq(hn::And(hn::Iota(d16, 0), hn::Set(d16, uint16_t{3})),
             hn::Set(d16, uint16_t{3}));

  // Texture -> target color-space transform: when active the fetch writes
  // channel-planar sampled floats and ColorTransformBlock quantizes them
  // (single quantization, scalar mix untouched); the noop path keeps the
  // legacy byte pipelines bit-identical.
  const bool has_transform = !p.transform.IsNoop();
  const bool has_mip2 = p.texels_mip2 != nullptr;
  alignas(HWY_MAX_BYTES) float chan[4][HWY_MAX_BYTES / 4];
  alignas(HWY_MAX_BYTES) float chan2[4][HWY_MAX_BYTES / 4];

  size_t px = 0;
  for (; px < count; px += group) {
    const size_t rem = count - px;
    // ---- uv ------------------------------------------------------------
    const auto fx = hn::Add(
        hn::ConvertTo(f32, hn::Add(hn::Set(i32, x + static_cast<int32_t>(px)),
                                   hn::Iota(i32, 0))),
        k05);
    // The uv chain must round exactly like the compiled scalar MapPoint,
    // term by term. sw_span_brush.cc (the scalar sampler's TU) compiles with
    // -ffp-contract=off, so the sampler is NEVER contracted on any platform
    // and the lanes stay unfused here too: Highway's MulAdd is a real FMA on
    // FMA-capable targets (NEON included), and its 1-2 ulp uv drift shifts
    // bilinear taps at boundary pixels - caught by a 4-wide texture probe
    // where all four taps collapse onto one texel and the weight sum rounds
    // across the truncation boundary. (Historically the ARM sampler WAS
    // contracted when the kernels were written; the -ffp-contract flag that
    // unfused it landed later, stranding the NEON MulAdd - the same class
    // of drift bacdddad fixed for x86.)
    auto u = hn::Add(hn::Add(hn::Mul(fx, m00), hn::Mul(fy, m01)), m02);
    auto v = hn::Add(hn::Add(hn::Mul(fx, m10), hn::Mul(fy, m11)), m12);
    // Decal early-out on the raw uv, before remapping (scalar GetColor
    // order): out-of-range decal axes sample as transparent.
    auto decal_mask = hn::MaskFalse(f32);
    if (x_decal) {
      decal_mask = hn::Or(decal_mask, hn::Or(hn::Lt(u, zero), hn::Ge(u, one)));
    }
    if (y_decal) {
      decal_mask = hn::Or(decal_mask, hn::Or(hn::Lt(v, zero), hn::Ge(v, one)));
    }
    u = RemapTileLanes(u, p.x_tile_mode);
    v = RemapTileLanes(v, p.y_tile_mode);

    // ---- fetch ---------------------------------------------------------
    // Both mipmap levels (when a trilinear pair rides the params) run this
    // same fetch at the same remapped uv - only the texels/dims/stride and
    // the output buffers differ per level - and the integer blend below
    // mixes the two quantized words exactly like CalculateColor's
    // PMColorWeightedSum tail.
    alignas(HWY_MAX_BYTES) uint32_t words[HWY_MAX_BYTES / 4];
    alignas(HWY_MAX_BYTES) uint32_t words2[HWY_MAX_BYTES / 4];
    for (int level = 0; level < (has_mip2 ? 2 : 1); level++) {
      const uint8_t* texels_l = level == 0 ? p.texels : p.texels_mip2;
      const int32_t tw = level == 0 ? p.tex_width : p.tex_mip2_width;
      const int32_t th = level == 0 ? p.tex_height : p.tex_mip2_height;
      uint32_t* out_words = level == 0 ? words : words2;
      float (*chan_l)[HWY_MAX_BYTES / 4] = level == 0 ? chan : chan2;
      const auto tex_w_l = hn::Set(f32, static_cast<float>(tw));
      const auto tex_h_l = hn::Set(f32, static_cast<float>(th));
      const auto w_last_l = hn::Set(i32, tw - 1);
      const auto h_last_l = hn::Set(i32, th - 1);
      const auto row_bytes_l =
          hn::Set(u32, level == 0 ? p.tex_row_bytes : p.tex_mip2_row_bytes);
      if constexpr (!kLinear) {
        // Nearest: the scalar sampler truncates the scaled coordinate into
        // uint32 (glm::clamp<uint32_t> on a non-negative value) and clamps to
        // the last texel.
        const auto ix = hn::Min(
            hn::Max(hn::ConvertTo(i32, hn::Mul(u, tex_w_l)), i_zero), w_last_l);
        const auto iy = hn::Min(
            hn::Max(hn::ConvertTo(i32, hn::Mul(v, tex_h_l)), i_zero), h_last_l);
        const auto off = hn::Add(hn::Mul(hn::BitCast(u32, iy), row_bytes_l),
                                 hn::Mul(hn::BitCast(u32, ix), k4));
        alignas(HWY_MAX_BYTES) uint32_t offs[HWY_MAX_BYTES / 4];
        hn::Store(off, u32, offs);
        if (!has_transform) {
          for (size_t j = 0; j < group; j++) {
            out_words[j] = LoadTexelWord(texels_l + offs[j]);
          }
        } else {
          // Color4fFromColor on the texel bytes (byte position c of the
          // texture word, logical channel after the order fix below), then
          // the vector conversion block.
          for (size_t j = 0; j < group; j++) {
            const uint32_t w = LoadTexelWord(texels_l + offs[j]);
            for (int c = 0; c < 4; c++) {
              chan_l[c][j] = static_cast<float>((w >> (c * 8)) & 0xff) / 255.f;
            }
          }
          // Byte position 0 is R on kRGBA textures and B on kBGRA; feed the
          // block the logical channels.
          const auto pos0 = hn::LoadU(f32, chan_l[0]);
          const auto pos2 = hn::LoadU(f32, chan_l[2]);
          hn::StoreU(
              ColorTransformBlock(f32, i32, u32, p.tex_bgra != 0 ? pos2 : pos0,
                                  hn::LoadU(f32, chan_l[1]),
                                  p.tex_bgra != 0 ? pos0 : pos2,
                                  hn::LoadU(f32, chan_l[3]), p.transform,
                                  p.src_premul != 0, p.tex_bgra != 0),
              u32, out_words);
        }
      } else {
        // Bilinear, mirroring SampleUnitLinear exactly: taps at
        // floor(coord - 0.5) and +1, the fraction kept as the raw float
        // difference, kRepeat taps wrapped, every other mode clamped, and the
        // 4-term combination in the scalar expression's association.
        const auto txm = hn::Sub(hn::Mul(u, tex_w_l), k05);
        const auto tym = hn::Sub(hn::Mul(v, tex_h_l), k05);
        const auto i0f = hn::Floor(txm);
        const auto j0f = hn::Floor(tym);
        const auto a = hn::Sub(txm, i0f);
        const auto b = hn::Sub(tym, j0f);
        auto i0 = hn::ConvertTo(i32, i0f);
        auto j0 = hn::ConvertTo(i32, j0f);
        auto i1 = hn::Add(i0, hn::Set(i32, 1));
        auto j1 = hn::Add(j0, hn::Set(i32, 1));
        // kRepeat wraps the taps; glm::mod over the reachable range [-1, dim]
        // reduces to conditional adds.
        if (x_repeat) {
          const auto tw32 = hn::Set(i32, tw);
          i0 = hn::IfThenElse(hn::Lt(i0, i_zero), hn::Add(i0, tw32), i0);
          i1 = hn::IfThenElse(hn::Ge(i1, tw32), hn::Sub(i1, tw32), i1);
        }
        if (y_repeat) {
          const auto th32 = hn::Set(i32, th);
          j0 = hn::IfThenElse(hn::Lt(j0, i_zero), hn::Add(j0, th32), j0);
          j1 = hn::IfThenElse(hn::Ge(j1, th32), hn::Sub(j1, th32), j1);
        }
        // All modes clamp the taps into the texture (SampleXY's clamp; also
        // bounds indices that a degenerate uv could push out of range).
        i0 = hn::Min(hn::Max(i0, i_zero), w_last_l);
        i1 = hn::Min(hn::Max(i1, i_zero), w_last_l);
        j0 = hn::Min(hn::Max(j0, i_zero), h_last_l);
        j1 = hn::Min(hn::Max(j1, i_zero), h_last_l);

        // Non-negative after the clamp, so the i32 -> u32 bit cast is exact.
        const auto ox0 = hn::Mul(hn::BitCast(u32, i0), k4);
        const auto ox1 = hn::Mul(hn::BitCast(u32, i1), k4);
        const auto oy0 = hn::Mul(hn::BitCast(u32, j0), row_bytes_l);
        const auto oy1 = hn::Mul(hn::BitCast(u32, j1), row_bytes_l);
        alignas(HWY_MAX_BYTES) uint32_t offs00[HWY_MAX_BYTES / 4];
        alignas(HWY_MAX_BYTES) uint32_t offs10[HWY_MAX_BYTES / 4];
        alignas(HWY_MAX_BYTES) uint32_t offs01[HWY_MAX_BYTES / 4];
        alignas(HWY_MAX_BYTES) uint32_t offs11[HWY_MAX_BYTES / 4];
        hn::Store(hn::Add(oy0, ox0), u32, offs00);
        hn::Store(hn::Add(oy0, ox1), u32, offs10);
        hn::Store(hn::Add(oy1, ox0), u32, offs01);
        hn::Store(hn::Add(oy1, ox1), u32, offs11);
        alignas(HWY_MAX_BYTES) float aa[HWY_MAX_BYTES / 4];
        alignas(HWY_MAX_BYTES) float bb[HWY_MAX_BYTES / 4];
        hn::Store(a, f32, aa);
        hn::Store(b, f32, bb);

        alignas(HWY_MAX_BYTES) uint32_t t00[HWY_MAX_BYTES / 4];
        alignas(HWY_MAX_BYTES) uint32_t t10[HWY_MAX_BYTES / 4];
        alignas(HWY_MAX_BYTES) uint32_t t01[HWY_MAX_BYTES / 4];
        alignas(HWY_MAX_BYTES) uint32_t t11[HWY_MAX_BYTES / 4];
        for (size_t j = 0; j < group; j++) {
          t00[j] = LoadTexelWord(texels_l + offs00[j]);
          t10[j] = LoadTexelWord(texels_l + offs10[j]);
          t01[j] = LoadTexelWord(texels_l + offs01[j]);
          t11[j] = LoadTexelWord(texels_l + offs11[j]);
        }
        for (size_t j = 0; j < group; j++) {
          // Color4fFromColor on the memory bytes (words are 0xAABBGGRR, bytes
          // R, G, B, A), the SampleUnitLinear float combination in its exact
          // expression order, then either the Color4fToColor quantization
          // (clamp(v * 255, 0, 255), truncating cast) or, when a color-space
          // transform is active, the sampled floats parked channel-planar for
          // the vector conversion block (single quantization, after the
          // transform).
          const float fa = aa[j];
          const float fb = bb[j];
          const float w00 = (1.f - fa) * (1.f - fb);
          const float w10 = fa * (1.f - fb);
          const float w01 = (1.f - fa) * fb;
          const float w11 = fa * fb;
          const uint32_t c00 = t00[j];
          const uint32_t c10 = t10[j];
          const uint32_t c01 = t01[j];
          const uint32_t c11 = t11[j];
          float ch[4];
          for (int c = 0; c < 4; c++) {
            const float v00 =
                static_cast<float>((c00 >> (c * 8)) & 0xff) / 255.f;
            const float v10 =
                static_cast<float>((c10 >> (c * 8)) & 0xff) / 255.f;
            const float v01 =
                static_cast<float>((c01 >> (c * 8)) & 0xff) / 255.f;
            const float v11 =
                static_cast<float>((c11 >> (c * 8)) & 0xff) / 255.f;
            // The four products stay in separate statements: the scalar
            // sampler rounds each product through glm's component-wise
            // operators before summing, and letting the compiler contract
            // this chain into fma (it does, even at -O0) changes the
            // last-bit rounding of the mix.
            const float t0 = w00 * v00;
            const float t1 = w10 * v10;
            const float t2 = w01 * v01;
            const float t3 = w11 * v11;
            const float mixed = t0 + t1 + t2 + t3;
            if (!has_transform) {
              const float scaled =
                  std::min(255.f, std::max(0.f, mixed * 255.f));
              ch[c] = static_cast<float>(static_cast<uint32_t>(scaled));
            } else {
              ch[c] = mixed;
              chan_l[c][j] = mixed;
            }
          }
          if (!has_transform) {
            out_words[j] = static_cast<uint32_t>(ch[0]) |
                           (static_cast<uint32_t>(ch[1]) << 8) |
                           (static_cast<uint32_t>(ch[2]) << 16) |
                           (static_cast<uint32_t>(ch[3]) << 24);
          }
        }
        if (has_transform) {
          // Position 0 is R on kRGBA textures and B on kBGRA; feed the block
          // the logical channels.
          const auto pos0 = hn::LoadU(f32, chan_l[0]);
          const auto pos2 = hn::LoadU(f32, chan_l[2]);
          hn::StoreU(
              ColorTransformBlock(f32, i32, u32, p.tex_bgra != 0 ? pos2 : pos0,
                                  hn::LoadU(f32, chan_l[1]),
                                  p.tex_bgra != 0 ? pos0 : pos2,
                                  hn::LoadU(f32, chan_l[3]), p.transform,
                                  p.src_premul != 0, p.tex_bgra != 0),
              u32, out_words);
        }
      }
    }
    if (has_mip2) {
      hn::Store(MipBlendWords(hn::Load(u32, words), hn::Load(u32, words2),
                              p.mip_weight),
                u32, words);
    }
    // ---- folds + blend ---------------------------------------------------
    const auto w32 = hn::Load(u32, words);
    const auto ordered32 = p.tex_bgra != p.dst_bgra ? SwapRBWords(w32) : w32;
    const auto src32 = hn::IfThenElse(hn::RebindMask(u32, decal_mask),
                                      hn::Zero(u32), ordered32);
    const auto s8 = hn::BitCast(d8, src32);
    auto s_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, s8));
    auto s_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, s8));
    if (!p.src_premul) {
      // ColorToPMColor on the unpremul sample: rounding premul of the RGB
      // bytes against the alpha byte, the alpha byte kept as-is.
      const auto a8 = BroadcastLaneByte(d8, s8, 3);
      const auto a_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, a8));
      const auto a_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, a8));
      s_lo = hn::IfThenElse(alpha_lanes, s_lo, RoundMul(s_lo, a_lo));
      s_hi = hn::IfThenElse(alpha_lanes, s_hi, RoundMul(s_hi, a_hi));
    }
    // The scalar brush applies the paint alpha at the color level with
    // MulDiv255Round rounding (RoundMul(x, 255) == x keeps the identity
    // step free); `alpha` is the raw span cover, which the SrcOver store
    // below interpolates with the destination - the write-side chain.
    if (p.global_alpha != 255) {
      const auto ga16 = hn::Set(d16, static_cast<uint16_t>(p.global_alpha));
      s_lo = RoundMul(s_lo, ga16);
      s_hi = RoundMul(s_hi, ga16);
    }
    const auto out8 =
        hn::Combine(d8, hn::TruncateTo(d8h, s_hi), hn::TruncateTo(d8h, s_lo));
    if constexpr (!kBlendSrcOver) {
      // kSrc: store the fetched (premul, paint-alpha-folded) colors (the
      // gate keeps partial coverage on the scalar write path).
      if (rem >= group) {
        hn::StoreU(out8, d8, dst + px * 4);
      } else {
        hn::BlendedStore(out8, hn::FirstN(d8, rem * 4), d8, dst + px * 4);
      }
    } else {
      VariableSrcOverStore(out8, dst + px * 4, rem, alpha);
    }
  }
}

// kSrc variants: store the fetched colors.
void ImageRunNearestSrcKernel(uint8_t* HWY_RESTRICT dst, const ImageParams* ip,
                              int32_t x, int32_t y, size_t count,
                              uint32_t alpha) {
  ImageRunKernelT<false, false>(dst, ip, x, y, count, alpha);
}

void ImageRunLinearSrcKernel(uint8_t* HWY_RESTRICT dst, const ImageParams* ip,
                             int32_t x, int32_t y, size_t count,
                             uint32_t alpha) {
  ImageRunKernelT<true, false>(dst, ip, x, y, count, alpha);
}

// kSrcOver variants: fetch, then blend as a variable-src SrcOver.
void ImageRunNearestSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                                  const ImageParams* ip, int32_t x, int32_t y,
                                  size_t count, uint32_t alpha) {
  ImageRunKernelT<false, true>(dst, ip, x, y, count, alpha);
}

void ImageRunLinearSrcOverKernel(uint8_t* HWY_RESTRICT dst,
                                 const ImageParams* ip, int32_t x, int32_t y,
                                 size_t count, uint32_t alpha) {
  ImageRunKernelT<true, true>(dst, ip, x, y, count, alpha);
}

// ---------------------------------------------------------------------------
// Glyph mask fetch + blend kernels
// ---------------------------------------------------------------------------

// Blends one row of A8 glyph coverage with a constant premul color, the
// write-side chain: the global alpha folds into the color at the color
// level, the blend runs at full coverage, and the mask byte interpolates the
// blended result with the destination (ApplyCoverage) - exactly like the
// scalar BlendGlyphMaskRect. The mask is one byte per pixel while a dst
// pixel is four bytes, so the per-pixel mask broadcast goes through a
// TableLookupBytes whose index is the lane-local pixel number ((i / 4) mod
// 4). The lookup is per 128-bit lane on every x86 target (pshufb) and
// NEON's single lane, so the table vector is laid out per lane as well:
// lane L carries the mask bytes of pixels 4L..4L+3 at its bytes 0..3. At
// 128 bits that is the plain contiguous row prefix.

// Blends the whole chunks of one mask row over [px, count) with vectors of
// tag d8 and returns the first pixel of the scalar tail. Everything derives
// from d8, so the same body runs at the native width and at its half.
template <bool kBlendSrcOver, class D8>
static inline size_t MaskBlendChunks(D8 d8, uint32_t opacity_src,
                                     uint8_t* HWY_RESTRICT dst_row,
                                     const uint8_t* HWY_RESTRICT mask_row,
                                     size_t px, size_t count) {
  const hn::Half<D8> d8h;
  const hn::Rebind<uint16_t, hn::Half<D8>> d16;
  const hn::CappedTag<uint8_t, 4> d4;  // one 128-bit lane's worth of mask bytes
  const size_t group = hn::Lanes(d8) / 4;  // pixels per iteration
  const auto mask_idx =
      hn::And(hn::ShiftRight<2>(hn::Iota(d8, 0)), hn::Set(d8, uint8_t{3}));

  // Paint alpha folded into the color (RoundMul(c, 255) == c keeps the
  // identity step free); the mask stays the raw coverage.
  alignas(HWY_MAX_BYTES) uint8_t color_bytes[HWY_MAX_BYTES];
  FillSrcBytes(color_bytes, opacity_src, group);
  const auto color8 = hn::LoadU(d8, color_bytes);
  const auto color_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, color8));
  const auto color_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, color8));
  const auto k255 = hn::Set(d16, uint16_t{255});
  const auto sa8 = BroadcastLaneByte(d8, color8, 3);
  const auto scale_lo =
      hn::Sub(k255, hn::PromoteTo(d16, hn::LowerHalf(d8h, sa8)));
  const auto scale_hi =
      hn::Sub(k255, hn::PromoteTo(d16, hn::UpperHalf(d8h, sa8)));

  for (; px + group <= count; px += group) {
    // The table vector, one lane's mask bytes per 128-bit lane.
    alignas(HWY_MAX_BYTES) uint8_t mask_buf[HWY_MAX_BYTES];
    for (size_t lane = 0; lane * 4 < group; lane++) {
      hn::StoreU(hn::LoadU(d4, mask_row + px + lane * 4), d4,
                 mask_buf + lane * 16);
    }
    const auto mask8 = hn::TableLookupBytes(hn::LoadU(d8, mask_buf), mask_idx);
    const auto mask_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, mask8));
    const auto mask_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, mask8));
    if constexpr (!kBlendSrcOver) {
      // kSrc: B = opacity_src, then lerp toward d by the mask byte.
      const auto d8v = hn::LoadU(d8, dst_row + px * 4);
      const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
      const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
      const auto r_lo = JointLerp(color_lo, d_lo, mask_lo);
      const auto r_hi = JointLerp(color_hi, d_hi, mask_hi);
      const auto r8 =
          hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo));
      hn::StoreU(r8, d8, dst_row + px * 4);
    } else {
      // B = s + RoundMul(d, 255 - sa), then lerp toward d by the mask byte.
      const auto d8v = hn::LoadU(d8, dst_row + px * 4);
      const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
      const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
      const auto b_lo = hn::Add(color_lo, RoundMul(d_lo, scale_lo));
      const auto b_hi = hn::Add(color_hi, RoundMul(d_hi, scale_hi));
      const auto r_lo = JointLerp(b_lo, d_lo, mask_lo);
      const auto r_hi = JointLerp(b_hi, d_hi, mask_hi);
      const auto r8 =
          hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo));
      hn::StoreU(r8, d8, dst_row + px * 4);
    }
  }
  return px;
}

template <bool kBlendSrcOver>
static void MaskRunKernelT(uint8_t* HWY_RESTRICT dst_row,
                           const uint8_t* HWY_RESTRICT mask_row, size_t count,
                           uint32_t src_word, uint32_t alpha) {
  const hn::ScalableTag<uint8_t> d8;
  // Paint alpha folded into the color (RoundMul(c, 255) == c keeps the
  // identity step free); the mask stays the raw coverage.
  const uint32_t opacity_src =
      alpha == 255
          ? src_word
          : PMColorMul(src_word, ColorSetARGB(alpha, alpha, alpha, alpha));
  size_t px = 0;
  // Each pass only runs when at least one of its chunks is left, so a shorter
  // row never pays for a pass that would blend nothing.
  if (count >= hn::Lanes(d8) / 4) {
    px = MaskBlendChunks<kBlendSrcOver>(d8, opacity_src, dst_row, mask_row, px,
                                        count);
  }
  // A glyph row is usually narrower than one native vector (8-15 pixels at
  // 512 bits), which would otherwise go through the scalar tail pixel by
  // pixel. Narrowing passes - half width, then at 512 bits quarter width -
  // leave at most a 128-bit vector's worth of pixels to the scalar tail on
  // every target. At 128 bits and below there is nothing narrower than the
  // lane-local table lookup, so those targets keep the single pass.
  if constexpr (HWY_MAX_BYTES >= 32) {
    const hn::Half<decltype(d8)> d8h;
    if (count - px >= hn::Lanes(d8h) / 4) {
      px = MaskBlendChunks<kBlendSrcOver>(d8h, opacity_src, dst_row, mask_row,
                                          px, count);
    }
  }
  if constexpr (HWY_MAX_BYTES >= 64) {
    const hn::Half<hn::Half<decltype(d8)>> d8q;
    if (count - px >= hn::Lanes(d8q) / 4) {
      px = MaskBlendChunks<kBlendSrcOver>(d8q, opacity_src, dst_row, mask_row,
                                          px, count);
    }
  }
  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst_row);
  for (; px < count; px++) {
    const uint32_t m = mask_row[px];
    if constexpr (!kBlendSrcOver) {
      dst32[px] =
          ApplyCoverage(opacity_src, dst32[px], static_cast<uint8_t>(m));
    } else {
      dst32[px] = ApplyCoverage(
          PorterDuffBlend(opacity_src, dst32[px], BlendMode::kSrcOver),
          dst32[px], static_cast<uint8_t>(m));
    }
  }
}

// Per-pixel A8 mask interpolation between a pre-blended row and dst:
// dst[i] = JointLerp(blended[i], dst[i], mask_row[i]). Mirrors MaskBlendChunks
// with the same narrowing passes for wide x86 vectors so every non-Src/SrcOver
// glyph blend stays vectorized on short glyph rows too.
template <class D8>
static inline size_t ApplyMaskChunks(D8 d8, uint8_t* HWY_RESTRICT dst_row,
                                     const uint8_t* HWY_RESTRICT blended_row,
                                     const uint8_t* HWY_RESTRICT mask_row,
                                     size_t px, size_t count) {
  const hn::Half<D8> d8h;
  const hn::Rebind<uint16_t, hn::Half<D8>> d16;
  const hn::CappedTag<uint8_t, 4> d4;
  const size_t group = hn::Lanes(d8) / 4;
  const auto mask_idx =
      hn::And(hn::ShiftRight<2>(hn::Iota(d8, 0)), hn::Set(d8, uint8_t{3}));

  for (; px + group <= count; px += group) {
    alignas(HWY_MAX_BYTES) uint8_t mask_buf[HWY_MAX_BYTES];
    for (size_t lane = 0; lane * 4 < group; lane++) {
      hn::StoreU(hn::LoadU(d4, mask_row + px + lane * 4), d4,
                 mask_buf + lane * 16);
    }
    const auto mask8 = hn::TableLookupBytes(hn::LoadU(d8, mask_buf), mask_idx);
    const auto mask_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, mask8));
    const auto mask_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, mask8));
    const auto b8 = hn::LoadU(d8, blended_row + px * 4);
    const auto d8v = hn::LoadU(d8, dst_row + px * 4);
    const auto b_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, b8));
    const auto b_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, b8));
    const auto d_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, d8v));
    const auto d_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, d8v));
    const auto r_lo = JointLerp(b_lo, d_lo, mask_lo);
    const auto r_hi = JointLerp(b_hi, d_hi, mask_hi);
    const auto r8 =
        hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo));
    hn::StoreU(r8, d8, dst_row + px * 4);
  }
  return px;
}

void ApplyMaskRunKernel(uint8_t* HWY_RESTRICT dst_row,
                        const uint8_t* HWY_RESTRICT blended_row,
                        const uint8_t* HWY_RESTRICT mask_row, size_t count) {
  const hn::ScalableTag<uint8_t> d8;
  size_t px = 0;
  if (count >= hn::Lanes(d8) / 4) {
    px = ApplyMaskChunks(d8, dst_row, blended_row, mask_row, px, count);
  }
  if constexpr (HWY_MAX_BYTES >= 32) {
    const hn::Half<decltype(d8)> d8h;
    if (count - px >= hn::Lanes(d8h) / 4) {
      px = ApplyMaskChunks(d8h, dst_row, blended_row, mask_row, px, count);
    }
  }
  if constexpr (HWY_MAX_BYTES >= 64) {
    const hn::Half<hn::Half<decltype(d8)>> d8q;
    if (count - px >= hn::Lanes(d8q) / 4) {
      px = ApplyMaskChunks(d8q, dst_row, blended_row, mask_row, px, count);
    }
  }
  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst_row);
  const uint32_t* blended32 = reinterpret_cast<const uint32_t*>(blended_row);
  for (; px < count; px++) {
    dst32[px] = ApplyCoverage(blended32[px], dst32[px], mask_row[px]);
  }
}

void MaskRunSrcKernel(uint8_t* HWY_RESTRICT dst_row,
                      const uint8_t* HWY_RESTRICT mask_row, size_t count,
                      uint32_t src_word, uint32_t alpha) {
  MaskRunKernelT<false>(dst_row, mask_row, count, src_word, alpha);
}

void MaskRunSrcOverKernel(uint8_t* HWY_RESTRICT dst_row,
                          const uint8_t* HWY_RESTRICT mask_row, size_t count,
                          uint32_t src_word, uint32_t alpha) {
  MaskRunKernelT<true>(dst_row, mask_row, count, src_word, alpha);
}

// ---------------------------------------------------------------------------
// Separable StackBlur kernels (4 bytes per pixel, bit-exact with SWStackBlur)
// ---------------------------------------------------------------------------

// Maximum radius is 254 (div = 509):
// - in_sum / out_sum <= 255 * 255 = 65025 (fits in uint16_t)
// - sum <= 255 * 255^2 = 16581375 (fits in uint32_t)
// - sum * mul_sum <= 4294576125 <= UINT32_MAX across all radii 0..254.
// All four byte channels run identical arithmetic, so both RGBA and BGRA
// surfaces are supported without swizzling.

// Interleave 4 rows at once: each row's 4 channels sit in one u32x4 register,
// and running 4 independent dependency chains hides the serial sum recurrence
// across multiple SIMD execution pipes.
static void StackBlurHorizontal4Rows(const uint8_t* src, size_t src_row_bytes,
                                     uint8_t* dst, size_t dst_row_bytes,
                                     int32_t width, int32_t radius,
                                     uint32_t mul_sum, int32_t shr_sum,
                                     int32_t y_begin, int32_t y_end) {
  const int32_t div = 2 * radius + 1;
  const int32_t width_minus_1 = width - 1;
  const int32_t radius_plus_1 = radius + 1;
  const uint32_t sum_factor =
      static_cast<uint32_t>(radius_plus_1 * (radius_plus_1 + 1) / 2);
  const hn::CappedTag<uint8_t, 4> d4;
  const hn::Rebind<uint16_t, decltype(d4)> d16;
  const hn::Rebind<uint32_t, decltype(d4)> d32;
  const auto mul_v = hn::Set(d32, mul_sum);
  const auto r1_v = hn::Set(d32, static_cast<uint32_t>(radius_plus_1));
  const auto sf_v = hn::Set(d32, sum_factor);

  alignas(64) uint8_t stack4[509 * 16];
  for (int32_t y = y_begin; y + 4 <= y_end; y += 4) {
    const uint8_t* s0 = src + static_cast<size_t>(y) * src_row_bytes;
    const uint8_t* s1 = src + static_cast<size_t>(y + 1) * src_row_bytes;
    const uint8_t* s2 = src + static_cast<size_t>(y + 2) * src_row_bytes;
    const uint8_t* s3 = src + static_cast<size_t>(y + 3) * src_row_bytes;
    uint8_t* d0 = dst + static_cast<size_t>(y) * dst_row_bytes;
    uint8_t* d1 = dst + static_cast<size_t>(y + 1) * dst_row_bytes;
    uint8_t* d2 = dst + static_cast<size_t>(y + 2) * dst_row_bytes;
    uint8_t* d3 = dst + static_cast<size_t>(y + 3) * dst_row_bytes;

    const auto p0_8 = hn::LoadU(d4, s0);
    const auto p1_8 = hn::LoadU(d4, s1);
    const auto p2_8 = hn::LoadU(d4, s2);
    const auto p3_8 = hn::LoadU(d4, s3);

    for (int32_t i = 0; i < radius_plus_1; i++) {
      uint8_t* slot = stack4 + static_cast<size_t>(i) * 16;
      hn::StoreU(p0_8, d4, slot);
      hn::StoreU(p1_8, d4, slot + 4);
      hn::StoreU(p2_8, d4, slot + 8);
      hn::StoreU(p3_8, d4, slot + 12);
    }

    const auto p0 = hn::PromoteTo(d32, p0_8);
    const auto p1 = hn::PromoteTo(d32, p1_8);
    const auto p2 = hn::PromoteTo(d32, p2_8);
    const auto p3 = hn::PromoteTo(d32, p3_8);

    auto out0 = hn::Mul(p0, r1_v);
    auto out1 = hn::Mul(p1, r1_v);
    auto out2 = hn::Mul(p2, r1_v);
    auto out3 = hn::Mul(p3, r1_v);

    auto sum0 = hn::Mul(p0, sf_v);
    auto sum1 = hn::Mul(p1, sf_v);
    auto sum2 = hn::Mul(p2, sf_v);
    auto sum3 = hn::Mul(p3, sf_v);

    auto in0 = hn::Zero(d32);
    auto in1 = hn::Zero(d32);
    auto in2 = hn::Zero(d32);
    auto in3 = hn::Zero(d32);

    for (int32_t i = 1; i <= radius; i++) {
      const size_t px_off =
          static_cast<size_t>(i < width_minus_1 ? i : width_minus_1) * 4;
      const auto c0_8 = hn::LoadU(d4, s0 + px_off);
      const auto c1_8 = hn::LoadU(d4, s1 + px_off);
      const auto c2_8 = hn::LoadU(d4, s2 + px_off);
      const auto c3_8 = hn::LoadU(d4, s3 + px_off);

      uint8_t* slot = stack4 + static_cast<size_t>(radius_plus_1 + i - 1) * 16;
      hn::StoreU(c0_8, d4, slot);
      hn::StoreU(c1_8, d4, slot + 4);
      hn::StoreU(c2_8, d4, slot + 8);
      hn::StoreU(c3_8, d4, slot + 12);

      const auto c0 = hn::PromoteTo(d32, c0_8);
      const auto c1 = hn::PromoteTo(d32, c1_8);
      const auto c2 = hn::PromoteTo(d32, c2_8);
      const auto c3 = hn::PromoteTo(d32, c3_8);

      const auto rbs = hn::Set(d32, static_cast<uint32_t>(radius_plus_1 - i));
      sum0 = hn::Add(sum0, hn::Mul(c0, rbs));
      sum1 = hn::Add(sum1, hn::Mul(c1, rbs));
      sum2 = hn::Add(sum2, hn::Mul(c2, rbs));
      sum3 = hn::Add(sum3, hn::Mul(c3, rbs));

      in0 = hn::Add(in0, c0);
      in1 = hn::Add(in1, c1);
      in2 = hn::Add(in2, c2);
      in3 = hn::Add(in3, c3);
    }

    int32_t stack_in = 0;
    int32_t stack_out = radius_plus_1;
    for (int32_t x = 0; x < width; x++) {
      const size_t x_off = static_cast<size_t>(x) * 4;
      hn::StoreU(
          hn::TruncateTo(
              d4, hn::TruncateTo(
                      d16, hn::ShiftRightSame(hn::Mul(sum0, mul_v), shr_sum))),
          d4, d0 + x_off);
      hn::StoreU(
          hn::TruncateTo(
              d4, hn::TruncateTo(
                      d16, hn::ShiftRightSame(hn::Mul(sum1, mul_v), shr_sum))),
          d4, d1 + x_off);
      hn::StoreU(
          hn::TruncateTo(
              d4, hn::TruncateTo(
                      d16, hn::ShiftRightSame(hn::Mul(sum2, mul_v), shr_sum))),
          d4, d2 + x_off);
      hn::StoreU(
          hn::TruncateTo(
              d4, hn::TruncateTo(
                      d16, hn::ShiftRightSame(hn::Mul(sum3, mul_v), shr_sum))),
          d4, d3 + x_off);

      sum0 = hn::Sub(sum0, out0);
      sum1 = hn::Sub(sum1, out1);
      sum2 = hn::Sub(sum2, out2);
      sum3 = hn::Sub(sum3, out3);

      uint8_t* in_slot = stack4 + static_cast<size_t>(stack_in) * 16;
      out0 = hn::Sub(out0, hn::PromoteTo(d32, hn::LoadU(d4, in_slot)));
      out1 = hn::Sub(out1, hn::PromoteTo(d32, hn::LoadU(d4, in_slot + 4)));
      out2 = hn::Sub(out2, hn::PromoteTo(d32, hn::LoadU(d4, in_slot + 8)));
      out3 = hn::Sub(out3, hn::PromoteTo(d32, hn::LoadU(d4, in_slot + 12)));

      const int32_t next_x = x + radius_plus_1;
      const size_t in_off =
          static_cast<size_t>(next_x < width_minus_1 ? next_x : width_minus_1) *
          4;
      const auto n0_8 = hn::LoadU(d4, s0 + in_off);
      const auto n1_8 = hn::LoadU(d4, s1 + in_off);
      const auto n2_8 = hn::LoadU(d4, s2 + in_off);
      const auto n3_8 = hn::LoadU(d4, s3 + in_off);

      hn::StoreU(n0_8, d4, in_slot);
      hn::StoreU(n1_8, d4, in_slot + 4);
      hn::StoreU(n2_8, d4, in_slot + 8);
      hn::StoreU(n3_8, d4, in_slot + 12);

      in0 = hn::Add(in0, hn::PromoteTo(d32, n0_8));
      in1 = hn::Add(in1, hn::PromoteTo(d32, n1_8));
      in2 = hn::Add(in2, hn::PromoteTo(d32, n2_8));
      in3 = hn::Add(in3, hn::PromoteTo(d32, n3_8));

      sum0 = hn::Add(sum0, in0);
      sum1 = hn::Add(sum1, in1);
      sum2 = hn::Add(sum2, in2);
      sum3 = hn::Add(sum3, in3);

      if (++stack_in >= div) {
        stack_in = 0;
      }

      const uint8_t* out_slot = stack4 + static_cast<size_t>(stack_out) * 16;
      const auto m0 = hn::PromoteTo(d32, hn::LoadU(d4, out_slot));
      const auto m1 = hn::PromoteTo(d32, hn::LoadU(d4, out_slot + 4));
      const auto m2 = hn::PromoteTo(d32, hn::LoadU(d4, out_slot + 8));
      const auto m3 = hn::PromoteTo(d32, hn::LoadU(d4, out_slot + 12));

      out0 = hn::Add(out0, m0);
      out1 = hn::Add(out1, m1);
      out2 = hn::Add(out2, m2);
      out3 = hn::Add(out3, m3);

      in0 = hn::Sub(in0, m0);
      in1 = hn::Sub(in1, m1);
      in2 = hn::Sub(in2, m2);
      in3 = hn::Sub(in3, m3);

      if (++stack_out >= div) {
        stack_out = 0;
      }
    }
  }
}

void StackBlurHorizontalKernel(const uint8_t* src, size_t src_row_bytes,
                               uint8_t* dst, size_t dst_row_bytes,
                               int32_t width, int32_t radius, uint32_t mul_sum,
                               int32_t shr_sum, int32_t y_begin,
                               int32_t y_end) {
  const int32_t div = 2 * radius + 1;
  const int32_t width_minus_1 = width - 1;
  const int32_t radius_plus_1 = radius + 1;
  const uint32_t sum_factor =
      static_cast<uint32_t>(radius_plus_1 * (radius_plus_1 + 1) / 2);

  if constexpr (HWY_MAX_BYTES >= 16) {
    const int32_t aligned_end = y_begin + ((y_end - y_begin) & ~3);
    if (aligned_end > y_begin) {
      StackBlurHorizontal4Rows(src, src_row_bytes, dst, dst_row_bytes, width,
                               radius, mul_sum, shr_sum, y_begin, aligned_end);
    }

    const hn::CappedTag<uint8_t, 4> d4;
    const hn::Rebind<uint16_t, decltype(d4)> d16;
    const hn::Rebind<uint32_t, decltype(d4)> d32;
    const auto mul_v = hn::Set(d32, mul_sum);
    const auto r1_v = hn::Set(d32, static_cast<uint32_t>(radius_plus_1));
    const auto sf_v = hn::Set(d32, sum_factor);

    // Remaining 0..3 rows: single-row 4-channel SIMD.
    alignas(16) uint8_t stack1[509 * 4];
    for (int32_t y = aligned_end; y < y_end; y++) {
      const uint8_t* s_row = src + static_cast<size_t>(y) * src_row_bytes;
      uint8_t* d_row = dst + static_cast<size_t>(y) * dst_row_bytes;
      const auto p_8 = hn::LoadU(d4, s_row);
      for (int32_t i = 0; i < radius_plus_1; i++) {
        hn::StoreU(p_8, d4, stack1 + static_cast<size_t>(i) * 4);
      }
      const auto p = hn::PromoteTo(d32, p_8);
      auto out_sum = hn::Mul(p, r1_v);
      auto sum = hn::Mul(p, sf_v);
      auto in_sum = hn::Zero(d32);
      for (int32_t i = 1; i <= radius; i++) {
        const size_t px_off =
            static_cast<size_t>(i < width_minus_1 ? i : width_minus_1) * 4;
        const auto c_8 = hn::LoadU(d4, s_row + px_off);
        hn::StoreU(c_8, d4,
                   stack1 + static_cast<size_t>(radius_plus_1 + i - 1) * 4);
        const auto c = hn::PromoteTo(d32, c_8);
        const auto rbs = hn::Set(d32, static_cast<uint32_t>(radius_plus_1 - i));
        sum = hn::Add(sum, hn::Mul(c, rbs));
        in_sum = hn::Add(in_sum, c);
      }
      int32_t stack_in = 0;
      int32_t stack_out = radius_plus_1;
      for (int32_t x = 0; x < width; x++) {
        hn::StoreU(
            hn::TruncateTo(
                d4, hn::TruncateTo(
                        d16, hn::ShiftRightSame(hn::Mul(sum, mul_v), shr_sum))),
            d4, d_row + static_cast<size_t>(x) * 4);
        sum = hn::Sub(sum, out_sum);
        uint8_t* in_slot = stack1 + static_cast<size_t>(stack_in) * 4;
        out_sum = hn::Sub(out_sum, hn::PromoteTo(d32, hn::LoadU(d4, in_slot)));
        const int32_t next_x = x + radius_plus_1;
        const size_t in_off =
            static_cast<size_t>(next_x < width_minus_1 ? next_x
                                                       : width_minus_1) *
            4;
        const auto n_8 = hn::LoadU(d4, s_row + in_off);
        hn::StoreU(n_8, d4, in_slot);
        in_sum = hn::Add(in_sum, hn::PromoteTo(d32, n_8));
        sum = hn::Add(sum, in_sum);
        if (++stack_in >= div) {
          stack_in = 0;
        }
        const auto mid = hn::PromoteTo(
            d32, hn::LoadU(d4, stack1 + static_cast<size_t>(stack_out) * 4));
        out_sum = hn::Add(out_sum, mid);
        in_sum = hn::Sub(in_sum, mid);
        if (++stack_out >= div) {
          stack_out = 0;
        }
      }
    }
    return;
  }

  // Scalar fallback for HWY_SCALAR targets.
  uint8_t stack[509 * 4];
  for (int32_t y = y_begin; y < y_end; y++) {
    const uint8_t* s_row = src + static_cast<size_t>(y) * src_row_bytes;
    uint8_t* d_row = dst + static_cast<size_t>(y) * dst_row_bytes;
    uint32_t in_sum[4] = {0, 0, 0, 0};
    uint32_t out_sum[4];
    uint32_t sum[4];
    for (int c = 0; c < 4; c++) {
      out_sum[c] = s_row[c] * static_cast<uint32_t>(radius_plus_1);
      sum[c] = s_row[c] * sum_factor;
    }
    for (int32_t i = 0; i < radius_plus_1; i++) {
      memcpy(stack + static_cast<size_t>(i) * 4, s_row, 4);
    }
    for (int32_t i = 1; i <= radius; i++) {
      const uint8_t* p =
          s_row +
          static_cast<size_t>(i < width_minus_1 ? i : width_minus_1) * 4;
      memcpy(stack + static_cast<size_t>(radius_plus_1 + i - 1) * 4, p, 4);
      const uint32_t rbs = static_cast<uint32_t>(radius_plus_1 - i);
      for (int c = 0; c < 4; c++) {
        sum[c] += p[c] * rbs;
        in_sum[c] += p[c];
      }
    }
    int32_t stack_in = 0;
    int32_t stack_out = radius_plus_1;
    for (int32_t x = 0; x < width; x++) {
      uint8_t* out_px = d_row + static_cast<size_t>(x) * 4;
      for (int c = 0; c < 4; c++) {
        out_px[c] = static_cast<uint8_t>((sum[c] * mul_sum) >> shr_sum);
        sum[c] -= out_sum[c];
        out_sum[c] -= stack[stack_in * 4 + c];
      }
      const int32_t next_x = x + radius_plus_1;
      const uint8_t* in_px =
          s_row +
          static_cast<size_t>(next_x < width_minus_1 ? next_x : width_minus_1) *
              4;
      for (int c = 0; c < 4; c++) {
        stack[stack_in * 4 + c] = in_px[c];
        in_sum[c] += in_px[c];
        sum[c] += in_sum[c];
      }
      if (++stack_in >= div) {
        stack_in = 0;
      }
      for (int c = 0; c < 4; c++) {
        const uint32_t m = stack[stack_out * 4 + c];
        out_sum[c] += m;
        in_sum[c] -= m;
      }
      if (++stack_out >= div) {
        stack_out = 0;
      }
    }
  }
}

void StackBlurVerticalKernel(uint8_t* dst, size_t row_bytes, int32_t height,
                             int32_t radius, uint32_t mul_sum, int32_t shr_sum,
                             int32_t x_begin, int32_t x_end) {
  const int32_t div = 2 * radius + 1;
  const int32_t height_minus_1 = height - 1;
  const int32_t radius_plus_1 = radius + 1;
  const uint32_t sum_factor =
      static_cast<uint32_t>(radius_plus_1 * (radius_plus_1 + 1) / 2);

  int32_t x = x_begin;
  if constexpr (HWY_MAX_BYTES >= 16) {
    // Process vl / 4 columns in parallel (4 on 128-bit NEON/SSE, 8 on AVX2,
    // 16 on AVX-512) with contiguous loads/stores along each row. in_sum and
    // out_sum stay in u16 (<= 65025), sum and sum * mul_sum in u32.
    const hn::CappedTag<uint8_t, 64> d8;
    const hn::Half<decltype(d8)> d8h;
    const hn::Half<decltype(d8h)> d8q;
    const hn::Rebind<uint16_t, decltype(d8h)> d16;
    const hn::Rebind<uint16_t, decltype(d8q)> d16q;
    const hn::Rebind<uint32_t, decltype(d8q)> d32;
    const size_t vl = hn::Lanes(d8);
    const int32_t group = static_cast<int32_t>(vl / 4);
    const auto r1_16 = hn::Set(d16, static_cast<uint16_t>(radius_plus_1));
    const auto sf_32 = hn::Set(d32, sum_factor);
    const auto mul_32 = hn::Set(d32, mul_sum);

    alignas(64) uint8_t stack[509 * 64];
    for (; x + group <= x_end; x += group) {
      const size_t x_off = static_cast<size_t>(x) * 4;
      const auto p0_8 = hn::LoadU(d8, dst + x_off);
      for (int32_t i = 0; i < radius_plus_1; i++) {
        hn::StoreU(p0_8, d8, stack + static_cast<size_t>(i) * vl);
      }
      const auto p0_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, p0_8));
      const auto p0_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, p0_8));
      auto out_lo = hn::Mul(p0_lo, r1_16);
      auto out_hi = hn::Mul(p0_hi, r1_16);
      auto in_lo = hn::Zero(d16);
      auto in_hi = hn::Zero(d16);
      auto sum0 = hn::Mul(hn::PromoteLowerTo(d32, p0_lo), sf_32);
      auto sum1 = hn::Mul(hn::PromoteUpperTo(d32, p0_lo), sf_32);
      auto sum2 = hn::Mul(hn::PromoteLowerTo(d32, p0_hi), sf_32);
      auto sum3 = hn::Mul(hn::PromoteUpperTo(d32, p0_hi), sf_32);

      for (int32_t i = 1; i <= radius; i++) {
        const int32_t row = i < height_minus_1 ? i : height_minus_1;
        const auto c8 =
            hn::LoadU(d8, dst + static_cast<size_t>(row) * row_bytes + x_off);
        hn::StoreU(c8, d8,
                   stack + static_cast<size_t>(radius_plus_1 + i - 1) * vl);
        const auto c_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, c8));
        const auto c_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, c8));
        in_lo = hn::Add(in_lo, c_lo);
        in_hi = hn::Add(in_hi, c_hi);
        const auto rbs = hn::Set(d32, static_cast<uint32_t>(radius_plus_1 - i));
        sum0 = hn::Add(sum0, hn::Mul(hn::PromoteLowerTo(d32, c_lo), rbs));
        sum1 = hn::Add(sum1, hn::Mul(hn::PromoteUpperTo(d32, c_lo), rbs));
        sum2 = hn::Add(sum2, hn::Mul(hn::PromoteLowerTo(d32, c_hi), rbs));
        sum3 = hn::Add(sum3, hn::Mul(hn::PromoteUpperTo(d32, c_hi), rbs));
      }

      int32_t stack_in = 0;
      int32_t stack_out = radius_plus_1;
      for (int32_t y = 0; y < height; y++) {
        const auto b0 = hn::TruncateTo(
            d8q, hn::TruncateTo(
                     d16q, hn::ShiftRightSame(hn::Mul(sum0, mul_32), shr_sum)));
        const auto b1 = hn::TruncateTo(
            d8q, hn::TruncateTo(
                     d16q, hn::ShiftRightSame(hn::Mul(sum1, mul_32), shr_sum)));
        const auto b2 = hn::TruncateTo(
            d8q, hn::TruncateTo(
                     d16q, hn::ShiftRightSame(hn::Mul(sum2, mul_32), shr_sum)));
        const auto b3 = hn::TruncateTo(
            d8q, hn::TruncateTo(
                     d16q, hn::ShiftRightSame(hn::Mul(sum3, mul_32), shr_sum)));
        const auto res8 =
            hn::Combine(d8, hn::Combine(d8h, b3, b2), hn::Combine(d8h, b1, b0));
        hn::StoreU(res8, d8, dst + static_cast<size_t>(y) * row_bytes + x_off);

        sum0 = hn::Sub(sum0, hn::PromoteLowerTo(d32, out_lo));
        sum1 = hn::Sub(sum1, hn::PromoteUpperTo(d32, out_lo));
        sum2 = hn::Sub(sum2, hn::PromoteLowerTo(d32, out_hi));
        sum3 = hn::Sub(sum3, hn::PromoteUpperTo(d32, out_hi));

        uint8_t* in_slot = stack + static_cast<size_t>(stack_in) * vl;
        const auto old8 = hn::LoadU(d8, in_slot);
        out_lo = hn::Sub(out_lo, hn::PromoteTo(d16, hn::LowerHalf(d8h, old8)));
        out_hi = hn::Sub(out_hi, hn::PromoteTo(d16, hn::UpperHalf(d8h, old8)));

        const int32_t next_y = y + radius_plus_1;
        const int32_t in_row =
            next_y < height_minus_1 ? next_y : height_minus_1;
        const auto new8 = hn::LoadU(
            d8, dst + static_cast<size_t>(in_row) * row_bytes + x_off);
        hn::StoreU(new8, d8, in_slot);
        in_lo = hn::Add(in_lo, hn::PromoteTo(d16, hn::LowerHalf(d8h, new8)));
        in_hi = hn::Add(in_hi, hn::PromoteTo(d16, hn::UpperHalf(d8h, new8)));

        sum0 = hn::Add(sum0, hn::PromoteLowerTo(d32, in_lo));
        sum1 = hn::Add(sum1, hn::PromoteUpperTo(d32, in_lo));
        sum2 = hn::Add(sum2, hn::PromoteLowerTo(d32, in_hi));
        sum3 = hn::Add(sum3, hn::PromoteUpperTo(d32, in_hi));

        if (++stack_in >= div) {
          stack_in = 0;
        }

        const auto mid8 =
            hn::LoadU(d8, stack + static_cast<size_t>(stack_out) * vl);
        const auto mid_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, mid8));
        const auto mid_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, mid8));
        out_lo = hn::Add(out_lo, mid_lo);
        out_hi = hn::Add(out_hi, mid_hi);
        in_lo = hn::Sub(in_lo, mid_lo);
        in_hi = hn::Sub(in_hi, mid_hi);

        if (++stack_out >= div) {
          stack_out = 0;
        }
      }
    }

    // Tail columns: 1 column at a time in 4-channel u32x4 SIMD.
    const hn::CappedTag<uint8_t, 4> d4;
    const hn::Rebind<uint16_t, decltype(d4)> d16_4;
    const hn::Rebind<uint32_t, decltype(d4)> d32_4;
    const auto r1_4 = hn::Set(d32_4, static_cast<uint32_t>(radius_plus_1));
    const auto sf_4 = hn::Set(d32_4, sum_factor);
    const auto mul_4 = hn::Set(d32_4, mul_sum);
    alignas(16) uint8_t stack1[509 * 4];
    for (; x < x_end; x++) {
      const size_t x_off = static_cast<size_t>(x) * 4;
      const auto p_8 = hn::LoadU(d4, dst + x_off);
      for (int32_t i = 0; i < radius_plus_1; i++) {
        hn::StoreU(p_8, d4, stack1 + static_cast<size_t>(i) * 4);
      }
      const auto p = hn::PromoteTo(d32_4, p_8);
      auto out_sum = hn::Mul(p, r1_4);
      auto sum = hn::Mul(p, sf_4);
      auto in_sum = hn::Zero(d32_4);
      for (int32_t i = 1; i <= radius; i++) {
        const int32_t row = i < height_minus_1 ? i : height_minus_1;
        const auto c_8 =
            hn::LoadU(d4, dst + static_cast<size_t>(row) * row_bytes + x_off);
        hn::StoreU(c_8, d4,
                   stack1 + static_cast<size_t>(radius_plus_1 + i - 1) * 4);
        const auto c = hn::PromoteTo(d32_4, c_8);
        const auto rbs =
            hn::Set(d32_4, static_cast<uint32_t>(radius_plus_1 - i));
        sum = hn::Add(sum, hn::Mul(c, rbs));
        in_sum = hn::Add(in_sum, c);
      }
      int32_t stack_in = 0;
      int32_t stack_out = radius_plus_1;
      for (int32_t y = 0; y < height; y++) {
        hn::StoreU(
            hn::TruncateTo(
                d4, hn::TruncateTo(d16_4, hn::ShiftRightSame(
                                              hn::Mul(sum, mul_4), shr_sum))),
            d4, dst + static_cast<size_t>(y) * row_bytes + x_off);
        sum = hn::Sub(sum, out_sum);
        uint8_t* in_slot = stack1 + static_cast<size_t>(stack_in) * 4;
        out_sum =
            hn::Sub(out_sum, hn::PromoteTo(d32_4, hn::LoadU(d4, in_slot)));
        const int32_t next_y = y + radius_plus_1;
        const int32_t in_row =
            next_y < height_minus_1 ? next_y : height_minus_1;
        const auto n_8 = hn::LoadU(
            d4, dst + static_cast<size_t>(in_row) * row_bytes + x_off);
        hn::StoreU(n_8, d4, in_slot);
        in_sum = hn::Add(in_sum, hn::PromoteTo(d32_4, n_8));
        sum = hn::Add(sum, in_sum);
        if (++stack_in >= div) {
          stack_in = 0;
        }
        const auto mid = hn::PromoteTo(
            d32_4, hn::LoadU(d4, stack1 + static_cast<size_t>(stack_out) * 4));
        out_sum = hn::Add(out_sum, mid);
        in_sum = hn::Sub(in_sum, mid);
        if (++stack_out >= div) {
          stack_out = 0;
        }
      }
    }
    return;
  }

  // Scalar fallback for HWY_SCALAR targets.
  uint8_t stack[509 * 4];
  for (; x < x_end; x++) {
    const size_t x_off = static_cast<size_t>(x) * 4;
    uint32_t in_sum[4] = {0, 0, 0, 0};
    uint32_t out_sum[4];
    uint32_t sum[4];
    for (int c = 0; c < 4; c++) {
      out_sum[c] = dst[x_off + c] * static_cast<uint32_t>(radius_plus_1);
      sum[c] = dst[x_off + c] * sum_factor;
    }
    for (int32_t i = 0; i < radius_plus_1; i++) {
      memcpy(stack + static_cast<size_t>(i) * 4, dst + x_off, 4);
    }
    for (int32_t i = 1; i <= radius; i++) {
      const int32_t row = i < height_minus_1 ? i : height_minus_1;
      const uint8_t* p = dst + static_cast<size_t>(row) * row_bytes + x_off;
      memcpy(stack + static_cast<size_t>(radius_plus_1 + i - 1) * 4, p, 4);
      const uint32_t rbs = static_cast<uint32_t>(radius_plus_1 - i);
      for (int c = 0; c < 4; c++) {
        sum[c] += p[c] * rbs;
        in_sum[c] += p[c];
      }
    }
    int32_t stack_in = 0;
    int32_t stack_out = radius_plus_1;
    for (int32_t y = 0; y < height; y++) {
      uint8_t* out_px = dst + static_cast<size_t>(y) * row_bytes + x_off;
      for (int c = 0; c < 4; c++) {
        out_px[c] = static_cast<uint8_t>((sum[c] * mul_sum) >> shr_sum);
        sum[c] -= out_sum[c];
        out_sum[c] -= stack[stack_in * 4 + c];
      }
      const int32_t next_y = y + radius_plus_1;
      const int32_t in_row = next_y < height_minus_1 ? next_y : height_minus_1;
      const uint8_t* in_px =
          dst + static_cast<size_t>(in_row) * row_bytes + x_off;
      for (int c = 0; c < 4; c++) {
        stack[stack_in * 4 + c] = in_px[c];
        in_sum[c] += in_px[c];
        sum[c] += in_sum[c];
      }
      if (++stack_in >= div) {
        stack_in = 0;
      }
      for (int c = 0; c < 4; c++) {
        const uint32_t m = stack[stack_out * 4 + c];
        out_sum[c] += m;
        in_sum[c] -= m;
      }
      if (++stack_out >= div) {
        stack_out = 0;
      }
    }
  }
}

void MulAlphaRowKernel(uint8_t* dst, const uint8_t* src, size_t count) {
  size_t i = 0;
  if constexpr (HWY_MAX_BYTES >= 16) {
    const hn::CappedTag<uint8_t, 64> d8;
    const hn::Half<decltype(d8)> d8h;
    const hn::Rebind<uint16_t, decltype(d8h)> d16;
    const size_t n8 = hn::Lanes(d8);
    const size_t n16 = hn::Lanes(d16);
    const auto half = hn::Set(d16, static_cast<uint16_t>(128));
    for (; i + n8 <= count; i += n8) {
      const auto a8 = hn::LoadU(d8, dst + i);
      const auto b8 = hn::LoadU(d8, src + i);
      const auto a_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, a8));
      const auto a_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, a8));
      const auto b_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, b8));
      const auto b_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, b8));
      const auto p_lo = hn::Add(hn::Mul(a_lo, b_lo), half);
      const auto p_hi = hn::Add(hn::Mul(a_hi, b_hi), half);
      const auto r_lo =
          hn::ShiftRight<8>(hn::Add(p_lo, hn::ShiftRight<8>(p_lo)));
      const auto r_hi =
          hn::ShiftRight<8>(hn::Add(p_hi, hn::ShiftRight<8>(p_hi)));
      hn::StoreU(
          hn::Combine(d8, hn::TruncateTo(d8h, r_hi), hn::TruncateTo(d8h, r_lo)),
          d8, dst + i);
    }
    for (; i + n16 <= count; i += n16) {
      const auto a = hn::PromoteTo(d16, hn::LoadU(d8h, dst + i));
      const auto b = hn::PromoteTo(d16, hn::LoadU(d8h, src + i));
      const auto p = hn::Add(hn::Mul(a, b), half);
      const auto r = hn::ShiftRight<8>(hn::Add(p, hn::ShiftRight<8>(p)));
      hn::StoreU(hn::TruncateTo(d8h, r), d8h, dst + i);
    }
  }
  for (; i < count; i++) {
    const uint32_t prod =
        static_cast<uint32_t>(dst[i]) * static_cast<uint32_t>(src[i]) + 128u;
    dst[i] = static_cast<uint8_t>((prod + (prod >> 8)) >> 8);
  }
}

void AddCoverageRunKernel(uint16_t* dst, size_t count, uint32_t alpha) {
  size_t i = 0;
  if constexpr (HWY_MAX_BYTES >= 16) {
    const hn::CappedTag<uint16_t, 32> d16;
    const size_t n = hn::Lanes(d16);
    const auto a = hn::Set(d16, static_cast<uint16_t>(alpha));
    for (; i + n <= count; i += n) {
      hn::StoreU(hn::Add(hn::LoadU(d16, dst + i), a), d16, dst + i);
    }
  }
  for (; i < count; i++) {
    dst[i] = static_cast<uint16_t>(dst[i] + alpha);
  }
}

void AddCoverageAlphasKernel(uint16_t* dst, const uint8_t* alphas,
                             size_t count) {
  size_t i = 0;
  if constexpr (HWY_MAX_BYTES >= 16) {
    const hn::CappedTag<uint16_t, 32> d16;
    const hn::Rebind<uint8_t, decltype(d16)> d8;
    const size_t n = hn::Lanes(d16);
    for (; i + n <= count; i += n) {
      const auto a = hn::PromoteTo(d16, hn::LoadU(d8, alphas + i));
      hn::StoreU(hn::Add(hn::LoadU(d16, dst + i), a), d16, dst + i);
    }
  }
  for (; i < count; i++) {
    dst[i] = static_cast<uint16_t>(dst[i] + alphas[i]);
  }
}

void ClampCoverageRowKernel(const uint16_t* src, uint8_t* dst, size_t count) {
  size_t i = 0;
  if constexpr (HWY_MAX_BYTES >= 16) {
    const hn::CappedTag<uint8_t, 64> d8;
    const hn::Half<decltype(d8)> d8h;
    const hn::Rebind<uint16_t, decltype(d8h)> d16;
    const size_t n8 = hn::Lanes(d8);
    const size_t n16 = hn::Lanes(d16);
    const auto max_v = hn::Set(d16, static_cast<uint16_t>(255));
    for (; i + n8 <= count; i += n8) {
      const auto lo = hn::Min(hn::LoadU(d16, src + i), max_v);
      const auto hi = hn::Min(hn::LoadU(d16, src + i + n16), max_v);
      hn::StoreU(
          hn::Combine(d8, hn::TruncateTo(d8h, hi), hn::TruncateTo(d8h, lo)), d8,
          dst + i);
    }
    for (; i + n16 <= count; i += n16) {
      const auto v = hn::Min(hn::LoadU(d16, src + i), max_v);
      hn::StoreU(hn::TruncateTo(d8h, v), d8h, dst + i);
    }
  }
  for (; i < count; i++) {
    dst[i] = src[i] >= 255 ? 255 : static_cast<uint8_t>(src[i]);
  }
}

// Drop-shadow tint: one u32 lane per pixel over the blurred kRGBA words.
// The existing top byte is the coverage; the new word is the constant
// shadow RGB (rgb_word, alpha byte clear) with the scaled alpha spliced
// into the top byte, or exactly 0 when the scaled alpha is zero - the
// scalar chain's ColorSetA / Color_TRANSPARENT pair.
void TintShadowRowKernel(uint8_t* HWY_RESTRICT dst, size_t count,
                         uint32_t rgb_word, uint32_t color_a) {
  const hn::ScalableTag<uint32_t> d32;
  const size_t vl = hn::Lanes(d32);
  uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
  const auto base = hn::Set(d32, rgb_word);
  const auto shadow_a = hn::Set(d32, color_a);
  const auto zero = hn::Set(d32, uint32_t{0});
  size_t i = 0;
  for (; i + vl <= count; i += vl) {
    const auto coverage = hn::ShiftRight<24>(hn::LoadU(d32, dst32 + i));
    const auto alpha = RoundMul(coverage, shadow_a);
    hn::StoreU(hn::IfThenZeroElse(hn::Eq(alpha, zero),
                                  hn::Or(base, hn::ShiftLeft<24>(alpha))),
               d32, dst32 + i);
  }
  for (; i < count; i++) {
    const auto coverage = static_cast<uint8_t>(dst32[i] >> 24);
    const uint32_t alpha = static_cast<uint32_t>(
        MulDiv255Round(coverage, static_cast<uint8_t>(color_a)));
    dst32[i] = alpha ? (rgb_word | (alpha << 24)) : 0u;
  }
}

// ---------------------------------------------------------------------------
// Morphology (ImageFilters::Erode / Dilate): per-byte-channel clamped-window
// min (erode) / max (dilate). min/max are idempotent, commutative and
// associative, so any window decomposition matches the scalar morph<> loop
// bit-for-bit; identity elements (0 for dilate, 255 for erode) reproduce the
// scalar clamped window without edge branches.
//
// The horizontal pass treats a row as a flat 4 * width byte array: the
// window of pixel i is the 4-byte-aligned byte range [4i, 4i + 8r + 4), so a
// byte-wise min/max is exactly the scalar loop's per-channel min/max. The
// vertical pass keeps every byte column independent, one column per lane.

template <bool kDilate>
static inline uint8_t MorphByte(uint8_t a, uint8_t b) {
  return kDilate ? (a > b ? a : b) : (a < b ? a : b);
}

template <bool kDilate, class V>
static inline V MorphVec(V a, V b) {
  return kDilate ? hn::Max(a, b) : hn::Min(a, b);
}

// Horizontal morphology over rows [y_begin, y_end). The window of pixel i
// is the 4-byte-aligned byte range [4i, 4i + 8r + 4) of the identity-padded
// staging row, tapped at 4-byte strides so every byte channel stays
// independent. Small windows sweep the taps directly (brute force, no edge
// branches); large windows use a dyadic tap decomposition: levels[0] is the
// staging row and levels[t][s] holds the op over the 2^t consecutive pixels
// (of channel s % 4) starting at staging byte s, built by one shifted-load
// doubling pass per level - pure vector loads, no lane shuffles. The 2r + 1
// window taps tile exactly into popcount(2r + 1) power-of-two pixel runs,
// so the output pass combines that many loads: O(log r) work per pixel
// instead of O(r), exact for every radius (min/max are order-independent).
// Every level carries an identity tail past the row because the doubling
// passes read ahead up to 4 << T bytes.
template <bool kDilate>
static void MorphHorizontalImpl(const uint8_t* HWY_RESTRICT src,
                                size_t src_row_bytes, uint8_t* HWY_RESTRICT dst,
                                size_t dst_row_bytes, int32_t width,
                                int32_t height, int32_t radius, int32_t y_begin,
                                int32_t y_end) {
  const uint8_t identity = kDilate ? 0 : 255;
  const size_t n = static_cast<size_t>(width) * 4;
  const size_t pad = static_cast<size_t>(radius) * 4;
  const size_t p = n + 2 * pad;
  const size_t taps = 2 * static_cast<size_t>(radius) + 1;

  // Highest level needed: the largest power-of-two run of the window.
  int32_t top = 0;
  while ((static_cast<size_t>(2) << top) <= taps) {
    top++;
  }
  const size_t buf = p + (static_cast<size_t>(4) << top);

  // Binary decomposition of the 2r + 1 taps into power-of-two pixel runs.
  int32_t run_level[34];
  int32_t run_off[34];
  int32_t run_count = 0;
  {
    size_t rem = taps;
    size_t off = 0;
    while (rem > 0) {
      int32_t e = 0;
      while ((static_cast<size_t>(2) << e) <= rem) {
        e++;
      }
      run_level[run_count] = e;
      run_off[run_count] = static_cast<int32_t>(off);
      run_count++;
      off += static_cast<size_t>(1) << e;
      rem -= static_cast<size_t>(1) << e;
    }
  }

  // One flat scratch, `top` + 1 levels of `buf` bytes each, reused across
  // rows: level 0 gets the padded row each time, the identity tail survives.
  std::vector<uint8_t> scratch(buf * (static_cast<size_t>(top) + 1), identity);
  uint8_t* HWY_RESTRICT stage = scratch.data();

  for (int32_t y = y_begin; y < y_end; y++) {
    const uint8_t* HWY_RESTRICT row =
        src + static_cast<size_t>(y) * src_row_bytes;
    uint8_t* HWY_RESTRICT out = dst + static_cast<size_t>(y) * dst_row_bytes;
    memcpy(stage + pad, row, n);

    if constexpr (HWY_MAX_BYTES >= 16) {
      const hn::CappedTag<uint8_t, 64> d8;
      const size_t vl = hn::Lanes(d8);
      const auto identity_v = hn::Set(d8, identity);
      if (taps * 4 <= 2 * vl) {
        size_t q = 0;
        for (; q + vl <= n; q += vl) {
          auto acc = identity_v;
          for (size_t j = 0; j < taps; j++) {
            acc = MorphVec<kDilate>(acc, hn::LoadU(d8, stage + q + 4 * j));
          }
          hn::StoreU(acc, d8, out + q);
        }
        for (; q < n; q++) {
          uint8_t acc = identity;
          for (size_t j = 0; j < taps; j++) {
            acc = MorphByte<kDilate>(stage[q + 4 * j], acc);
          }
          out[q] = acc;
        }
      } else {
        // Doubling passes: level t = op of two 2^(t-1)-pixel runs, one
        // shifted-load apart.
        for (int32_t t = 1; t <= top; t++) {
          uint8_t* HWY_RESTRICT cur = stage + static_cast<size_t>(t) * buf;
          const uint8_t* HWY_RESTRICT prev =
              stage + static_cast<size_t>(t - 1) * buf;
          const size_t off = static_cast<size_t>(4) << (t - 1);
          size_t q = 0;
          for (; q + vl <= p; q += vl) {
            hn::StoreU(MorphVec<kDilate>(hn::LoadU(d8, prev + q),
                                         hn::LoadU(d8, prev + q + off)),
                       d8, cur + q);
          }
          for (; q < p; q++) {
            cur[q] = MorphByte<kDilate>(prev[q], prev[q + off]);
          }
        }
        // Output: combine the runs; tap j of row byte q is staged at
        // q + 4 * j (the identity pads flank the row).
        size_t q = 0;
        for (; q + vl <= n; q += vl) {
          auto acc = identity_v;
          for (int32_t k = 0; k < run_count; k++) {
            const uint8_t* HWY_RESTRICT level =
                stage + static_cast<size_t>(run_level[k]) * buf;
            acc = MorphVec<kDilate>(acc,
                                    hn::LoadU(d8, level + q + 4 * run_off[k]));
          }
          hn::StoreU(acc, d8, out + q);
        }
        for (; q < n; q++) {
          uint8_t acc = identity;
          for (int32_t k = 0; k < run_count; k++) {
            const uint8_t* HWY_RESTRICT level =
                stage + static_cast<size_t>(run_level[k]) * buf;
            acc = MorphByte<kDilate>(level[q + 4 * run_off[k]], acc);
          }
          out[q] = acc;
        }
      }
    } else {
      for (size_t q = 0; q < n; q++) {
        uint8_t acc = identity;
        for (size_t j = 0; j < taps; j++) {
          acc = MorphByte<kDilate>(stage[q + 4 * j], acc);
        }
        out[q] = acc;
      }
    }
  }
}

// One vertical strip: `count` byte columns starting at x_off, one column per
// lane. The padded row sequence (radius identity rows, height source rows,
// radius identity rows) is scanned down (prefix) and up (suffix) in
// window-sized blocks; output row y is op(suffix[y], prefix[y + window - 1])
// - the same two-adjacent-blocks property as the horizontal pass. `full`
// strips load and store the vectors directly; the final partial strip stages
// through identity-padded stack buffers so nothing crosses width * 4.
template <bool kDilate>
static void MorphVerticalStrip(const uint8_t* HWY_RESTRICT src,
                               size_t src_row_bytes, int32_t height, size_t pad,
                               size_t rows, size_t window, size_t x_off,
                               size_t count, uint8_t* HWY_RESTRICT dst,
                               size_t dst_row_bytes, uint8_t* HWY_RESTRICT pre,
                               uint8_t* HWY_RESTRICT suf,
                               uint8_t* HWY_RESTRICT load_buf,
                               uint8_t* HWY_RESTRICT store_buf) {
  const hn::CappedTag<uint8_t, 64> d8;
  const size_t vl = hn::Lanes(d8);
  const uint8_t identity = kDilate ? 0 : 255;
  const auto identity_v = hn::Set(d8, identity);
  const bool full = count >= vl;

  for (size_t k = 0; k < rows; k++) {
    auto elem = identity_v;
    if (k >= pad && k < pad + static_cast<size_t>(height)) {
      const uint8_t* row = src + (k - pad) * src_row_bytes + x_off;
      if (full) {
        elem = hn::LoadU(d8, row);
      } else {
        memcpy(load_buf, row, count);
        elem = hn::LoadU(d8, load_buf);
      }
    }
    if (k % window != 0) {
      elem = MorphVec<kDilate>(elem, hn::LoadU(d8, pre + (k - 1) * vl));
    }
    hn::StoreU(elem, d8, pre + k * vl);
  }
  for (size_t k = rows; k-- > 0;) {
    auto elem = identity_v;
    if (k >= pad && k < pad + static_cast<size_t>(height)) {
      const uint8_t* row = src + (k - pad) * src_row_bytes + x_off;
      if (full) {
        elem = hn::LoadU(d8, row);
      } else {
        memcpy(load_buf, row, count);
        elem = hn::LoadU(d8, load_buf);
      }
    }
    if ((k + 1) % window != 0 && k + 1 < rows) {
      elem = MorphVec<kDilate>(elem, hn::LoadU(d8, suf + (k + 1) * vl));
    }
    hn::StoreU(elem, d8, suf + k * vl);
  }
  for (int32_t y = 0; y < height; y++) {
    const size_t k = static_cast<size_t>(y);
    const auto lo = hn::LoadU(d8, suf + k * vl);
    const auto hi = hn::LoadU(d8, pre + (k + window - 1) * vl);
    const auto res = MorphVec<kDilate>(lo, hi);
    if (full) {
      hn::StoreU(res, d8, dst + k * dst_row_bytes + x_off);
    } else {
      hn::StoreU(res, d8, store_buf);
      memcpy(dst + k * dst_row_bytes + x_off, store_buf, count);
    }
  }
}

template <bool kDilate>
static void MorphVerticalImpl(const uint8_t* HWY_RESTRICT src,
                              size_t src_row_bytes, uint8_t* HWY_RESTRICT dst,
                              size_t dst_row_bytes, int32_t width,
                              int32_t height, int32_t radius, int32_t x_begin,
                              int32_t x_end) {
  const uint8_t identity = kDilate ? 0 : 255;
  const size_t pad = static_cast<size_t>(radius);
  const size_t rows = static_cast<size_t>(height) + 2 * pad;
  const size_t window = 2 * static_cast<size_t>(radius) + 1;

  if constexpr (HWY_MAX_BYTES >= 16) {
    const hn::CappedTag<uint8_t, 64> d8;
    const size_t vl = hn::Lanes(d8);
    std::vector<uint8_t> prefix(rows * vl, identity);
    std::vector<uint8_t> suffix(rows * vl, identity);
    alignas(64) uint8_t load_buf[HWY_MAX_BYTES];
    alignas(64) uint8_t store_buf[HWY_MAX_BYTES];
    memset(load_buf, identity, sizeof(load_buf));

    int32_t x = x_begin;
    for (; x + static_cast<int32_t>(vl) <= x_end;
         x += static_cast<int32_t>(vl)) {
      MorphVerticalStrip<kDilate>(src, src_row_bytes, height, pad, rows, window,
                                  static_cast<size_t>(x), vl, dst,
                                  dst_row_bytes, prefix.data(), suffix.data(),
                                  load_buf, store_buf);
    }
    for (; x < x_end; x += static_cast<int32_t>(vl)) {
      MorphVerticalStrip<kDilate>(
          src, src_row_bytes, height, pad, rows, window, static_cast<size_t>(x),
          static_cast<size_t>(x_end) - x, dst, dst_row_bytes, prefix.data(),
          suffix.data(), load_buf, store_buf);
    }
  } else {
    for (int32_t x = x_begin; x < x_end; x++) {
      for (int32_t y = 0; y < height; y++) {
        uint8_t acc = identity;
        const int32_t lo = y - radius > 0 ? y - radius : 0;
        const int32_t hi = y + radius < height - 1 ? y + radius : height - 1;
        for (int32_t t = lo; t <= hi; t++) {
          acc = MorphByte<kDilate>(src[static_cast<size_t>(t) * src_row_bytes +
                                       static_cast<size_t>(x)],
                                   acc);
        }
        dst[static_cast<size_t>(y) * dst_row_bytes + static_cast<size_t>(x)] =
            acc;
      }
    }
  }
}

void MorphHorizontalKernel(const uint8_t* src, size_t src_row_bytes,
                           uint8_t* dst, size_t dst_row_bytes, int32_t width,
                           int32_t height, int32_t radius, int32_t dilate,
                           int32_t y_begin, int32_t y_end) {
  if (dilate != 0) {
    MorphHorizontalImpl<true>(src, src_row_bytes, dst, dst_row_bytes, width,
                              height, radius, y_begin, y_end);
  } else {
    MorphHorizontalImpl<false>(src, src_row_bytes, dst, dst_row_bytes, width,
                               height, radius, y_begin, y_end);
  }
}

void MorphVerticalKernel(const uint8_t* src, size_t src_row_bytes, uint8_t* dst,
                         size_t dst_row_bytes, int32_t width, int32_t height,
                         int32_t radius, int32_t dilate, int32_t x_begin,
                         int32_t x_end) {
  if (dilate != 0) {
    MorphVerticalImpl<true>(src, src_row_bytes, dst, dst_row_bytes, width,
                            height, radius, x_begin, x_end);
  } else {
    MorphVerticalImpl<false>(src, src_row_bytes, dst, dst_row_bytes, width,
                             height, radius, x_begin, x_end);
  }
}

// ---------------------------------------------------------------------------
// Mipmap chain generation (SWMipmapChain's BuildNextLevel): one 2x2 box
// level over 4-byte pixels. Each dst pixel averages the texel columns
// 2j / 2j + 1 of the row pair y0 / y1 with the per-channel rounding
// (sum + 2) >> 2 - pure integer, bit-exact with the scalar loop for every
// channel order and alpha type. Promoting each source byte into its own
// u16 lane lets ShiftLeftLanes<4> align the x0 tap onto the x1 tap (lane
// 4k + c receives byte 4k + c plus byte 4k + c - 4), so lanes 4..7 of
// every 8-lane group hold that dst pixel's four channel sums; the partial
// low lanes are bounded (2 taps <= 2 * 255) and never referenced again.
// A lane lookup compacts the surviving groups; one full-width source load
// per row feeds Lanes(d16) / 4 dst pixels per iteration.

// Scalar reference for the per-row tail (and the whole level on degenerate
// or non-vector shapes): mirrors BuildNextLevel's min-clamped taps exactly.
static void MipBoxScalarRow(const uint8_t* HWY_RESTRICT row_a,
                            const uint8_t* HWY_RESTRICT row_b,
                            uint8_t* HWY_RESTRICT out, uint32_t x_begin,
                            uint32_t dst_w, uint32_t src_w) {
  for (uint32_t x = x_begin; x < dst_w; x++) {
    const uint32_t x0 = x * 2;
    const uint32_t x1 = x0 + 1 < src_w ? x0 + 1 : src_w - 1;
    for (uint32_t c = 0; c < 4; c++) {
      const uint32_t sum = row_a[static_cast<size_t>(x0) * 4 + c] +
                           row_a[static_cast<size_t>(x1) * 4 + c] +
                           row_b[static_cast<size_t>(x0) * 4 + c] +
                           row_b[static_cast<size_t>(x1) * 4 + c];
      out[x * 4 + c] = static_cast<uint8_t>((sum + 2) >> 2);
    }
  }
}

// v[i] + v[i - 4]: lanes 4..7 of each 8-lane group become the dst pixel's
// x0 + x1 channel sums. Four u16 taps max out at 4 * 255 + 2, far inside
// u16.
template <class V>
static inline V MipPairSum(V v) {
  return hn::Add(v, hn::ShiftLeftLanes<4>(v));
}

void MipBoxLevelKernel(const uint8_t* HWY_RESTRICT src, size_t src_row_bytes,
                       uint32_t src_w, uint32_t src_h,
                       uint8_t* HWY_RESTRICT dst, size_t dst_row_bytes,
                       uint32_t dst_w, uint32_t dst_h) {
  if constexpr (HWY_MAX_BYTES >= 16) {
    if (src_w > 1) {
      const hn::ScalableTag<uint8_t> d8;
      const hn::ScalableTag<uint16_t> d16;
      const hn::Half<decltype(d8)> d8h;
      const hn::Half<decltype(d16)> d16h;
      const size_t vl16 = hn::Lanes(d16);
      const size_t pixels = vl16 / 4;  // dst pixels per iteration
      // Compaction lookup: result lane 4p + c takes the surviving tap sum
      // from lane 8p + 4 + c. Only the low half is consumed (Combine pairs
      // two of them); the rest is padded with a valid lane index.
      // Index lanes must match the lane width (int16_t for u16) on every
      // target; max index Lanes(d16) / 2 - 1 fits comfortably.
      int16_t compact[HWY_MAX_BYTES / 2];
      for (size_t i = 0; i < vl16; i++) {
        compact[i] =
            i < vl16 / 2 ? static_cast<int16_t>((i / 4) * 8 + 4 + (i % 4)) : 0;
      }
      const auto compact_idx = hn::SetTableIndices(d16, compact);
      const auto bias = hn::Set(d16, uint16_t{2});
      for (uint32_t y = 0; y < dst_h; y++) {
        const uint32_t y0 = y * 2;
        const uint32_t y1 = y0 + 1 < src_h ? y0 + 1 : src_h - 1;
        const uint8_t* row_a = src + static_cast<size_t>(y0) * src_row_bytes;
        const uint8_t* row_b = src + static_cast<size_t>(y1) * src_row_bytes;
        uint8_t* out = dst + static_cast<size_t>(y) * dst_row_bytes;
        uint32_t j = 0;
        for (; j + pixels <= dst_w; j += static_cast<uint32_t>(pixels)) {
          const size_t off = static_cast<size_t>(j) * 8;
          const auto va = hn::LoadU(d8, row_a + off);
          const auto vb = hn::LoadU(d8, row_b + off);
          const auto va_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, va));
          const auto va_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, va));
          const auto vb_lo = hn::PromoteTo(d16, hn::LowerHalf(d8h, vb));
          const auto vb_hi = hn::PromoteTo(d16, hn::UpperHalf(d8h, vb));
          const auto s_lo =
              hn::Add(hn::Add(MipPairSum(va_lo), MipPairSum(vb_lo)), bias);
          const auto s_hi =
              hn::Add(hn::Add(MipPairSum(va_hi), MipPairSum(vb_hi)), bias);
          const auto c_lo = hn::LowerHalf(
              d16h, hn::TableLookupLanes(hn::ShiftRight<2>(s_lo), compact_idx));
          const auto c_hi = hn::LowerHalf(
              d16h, hn::TableLookupLanes(hn::ShiftRight<2>(s_hi), compact_idx));
          hn::StoreU(hn::DemoteTo(d8h, hn::Combine(d16, c_hi, c_lo)), d8h,
                     out + static_cast<size_t>(j) * 4);
        }
        MipBoxScalarRow(row_a, row_b, out, j, dst_w, src_w);
      }
      return;
    }
  }
  // Degenerate one-texel-wide chains (src_w == 1 duplicates the x taps)
  // and non-vector targets: the full scalar mirror.
  for (uint32_t y = 0; y < dst_h; y++) {
    const uint32_t y0 = y * 2;
    const uint32_t y1 = y0 + 1 < src_h ? y0 + 1 : src_h - 1;
    MipBoxScalarRow(src + static_cast<size_t>(y0) * src_row_bytes,
                    src + static_cast<size_t>(y1) * src_row_bytes,
                    dst + static_cast<size_t>(y) * dst_row_bytes, 0, dst_w,
                    src_w);
  }
}

// ---------------------------------------------------------------------------
// ColorFilter row programs (ColorFilters::Matrix / SRGBGamma): one u32 lane
// per pixel in PMColor convention, bit-exact with the scalar OnFilterColor
// chain - the int16 coefficient quantization ((int16_t)(f * 255)), the
// truncating /255, the clamp order, the UnPreMultiply reciprocal table and
// the 256-entry gamma tables are all replicated exactly.

// kRGBA memory word (0xAABBGGRR) <-> PMColor (0xAARRGGBB): bytes 0 and 2
// trade places; G and A stay put.
template <class D32>
static inline hn::VFromD<D32> ColorFilterSwapRB(D32 d32, hn::VFromD<D32> w) {
  const auto keep = hn::Set(d32, uint32_t{0xFF00FF00});
  const auto rb = hn::AndNot(keep, w);
  return hn::Or(hn::And(w, keep),
                hn::Or(hn::ShiftLeft<16>(rb), hn::ShiftRight<16>(rb)));
}

// c' = (UnPreMultiply::ApplyScale(g_table_[a], c)): the scale multiply and
// shift stay vectorized; the value-indexed table read itself has no vector
// form on this repo's targets, so the alpha vector takes a short stack
// round trip (buffers live in the caller, reused per row).
template <class D32>
static inline hn::VFromD<D32> ColorFilterScaleGather(
    D32 d32, hn::VFromD<D32> alpha, const uint32_t* HWY_RESTRICT scale_table,
    uint32_t* HWY_RESTRICT alpha_buf, uint32_t* HWY_RESTRICT scale_buf) {
  const size_t vl = hn::Lanes(d32);
  hn::StoreU(alpha, d32, alpha_buf);
  for (size_t k = 0; k < vl; k++) {
    scale_buf[k] = scale_table[alpha_buf[k]];
  }
  return hn::LoadU(d32, scale_buf);
}

template <class D32>
static inline hn::VFromD<D32> ColorFilterUnpremul(D32 d32,
                                                  hn::VFromD<D32> scale,
                                                  hn::VFromD<D32> channel) {
  return hn::ShiftRight<24>(
      hn::Add(hn::Mul(scale, channel), hn::Set(d32, uint32_t{1} << 23)));
}

// Exact int32 trunc-toward-zero /255 for the matrix filter's bounded sums
// (|x| <= 255 * 32767 * 4): sign split, then the two-term decomposition
// x = 65536 * hi + lo with x / 255 = 257 * hi + (hi + lo) / 255 (65536 =
// 255 * 257 + 1), where (hi + lo) <= 66044 and the i32-range magic
// (t * 32897) >> 23 is exact over exactly that domain (first failure at
// t = 66299; the fuse sweeps the whole t domain). All native 32-bit ops,
// no widening.
template <class DI>
static inline hn::VFromD<DI> ColorFilterTruncDiv255(DI di, hn::VFromD<DI> v) {
  const hn::RebindToUnsigned<DI> du;
  const auto neg = hn::Lt(v, hn::Zero(di));
  const auto mag = hn::BitCast(du, hn::Abs(v));
  const auto hi = hn::ShiftRight<16>(mag);
  const auto t = hn::Add(hi, hn::And(mag, hn::Set(du, uint32_t{0xffff})));
  const auto q = hn::BitCast(
      di, hn::ShiftRight<23>(hn::Mul(t, hn::Set(du, uint32_t{32897}))));
  const auto total =
      hn::Add(hn::BitCast(di, hn::Mul(hi, hn::Set(du, uint32_t{257}))), q);
  return hn::IfThenElse(neg, hn::Sub(hn::Zero(di), total), total);
}

// MatrixColorFilter::OnFilterColor as a row kernel: unpremul via the
// reciprocal table, the int16 matrix dot with truncating /255 + offset +
// clamp per output channel, then re-premultiply. matrix is the filter's
// row-major [out channel][cR, cG, cB, cA, offset] int16 form.
void MatrixColorFilterRowKernel(uint32_t* HWY_RESTRICT words, size_t count,
                                const int16_t* HWY_RESTRICT matrix,
                                const uint32_t* HWY_RESTRICT scale_table,
                                int32_t swap_rb) {
  const hn::ScalableTag<uint32_t> d32;
  const hn::Rebind<int32_t, decltype(d32)> di;
  const size_t vl = hn::Lanes(d32);
  const auto k255 = hn::Set(di, int32_t{255});
  const auto k0 = hn::Zero(di);

  hn::VFromD<decltype(di)> coef[4][4];
  hn::VFromD<decltype(di)> offset[4];
  for (int32_t j = 0; j < 4; j++) {
    for (int32_t c = 0; c < 4; c++) {
      coef[j][c] = hn::Set(di, static_cast<int32_t>(matrix[j * 5 + c]));
    }
    offset[j] = hn::Set(di, static_cast<int32_t>(matrix[j * 5 + 4]));
  }

  alignas(64) uint32_t alpha_buf[4 * (HWY_MAX_BYTES / 4)];
  alignas(64) uint32_t scale_buf[4 * (HWY_MAX_BYTES / 4)];

  // One pixel vector's full math, PMColor convention in and out.
  auto process = [&](hn::VFromD<decltype(d32)> w,
                     hn::VFromD<decltype(d32)> scale) SKITY_LAMBDA_ATTR {
    const auto ur = ColorFilterUnpremul(
        d32, scale,
        hn::And(hn::ShiftRight<16>(w), hn::Set(d32, uint32_t{255})));
    const auto ug = ColorFilterUnpremul(
        d32, scale, hn::And(hn::ShiftRight<8>(w), hn::Set(d32, uint32_t{255})));
    const auto ub = ColorFilterUnpremul(
        d32, scale, hn::And(w, hn::Set(d32, uint32_t{255})));
    const auto uri = hn::BitCast(di, ur);
    const auto ugi = hn::BitCast(di, ug);
    const auto ubi = hn::BitCast(di, ub);
    const auto ai = hn::BitCast(di, hn::ShiftRight<24>(w));
    hn::VFromD<decltype(di)> outv[4];
    for (int32_t j = 0; j < 4; j++) {
      const auto sum =
          hn::Add(hn::Add(hn::Mul(uri, coef[j][0]), hn::Mul(ugi, coef[j][1])),
                  hn::Add(hn::Mul(ubi, coef[j][2]), hn::Mul(ai, coef[j][3])));
      outv[j] = hn::Min(
          hn::Max(hn::Add(ColorFilterTruncDiv255(di, sum), offset[j]), k0),
          k255);
    }
    const auto av = hn::BitCast(d32, outv[3]);
    return hn::Or(
        hn::ShiftLeft<24>(av),
        hn::Or(hn::ShiftLeft<16>(RoundMul(hn::BitCast(d32, outv[0]), av)),
               hn::Or(hn::ShiftLeft<8>(RoundMul(hn::BitCast(d32, outv[1]), av)),
                      RoundMul(hn::BitCast(d32, outv[2]), av))));
  };

  size_t i = 0;
  // Groups of four vectors share one scale gather: the store-to-load
  // round trip pays its latency once per 4 * vl pixels.
  for (; i + 4 * vl <= count; i += 4 * vl) {
    hn::VFromD<decltype(d32)> w[4];
    hn::VFromD<decltype(d32)> scale[4];
    for (size_t k = 0; k < 4; k++) {
      w[k] = hn::LoadU(d32, words + i + k * vl);
      if (swap_rb != 0) {
        w[k] = ColorFilterSwapRB(d32, w[k]);
      }
      hn::StoreU(hn::ShiftRight<24>(w[k]), d32, alpha_buf + k * vl);
    }
    for (size_t k = 0; k < 4 * vl; k++) {
      scale_buf[k] = scale_table[alpha_buf[k]];
    }
    for (size_t k = 0; k < 4; k++) {
      scale[k] = hn::LoadU(d32, scale_buf + k * vl);
      auto res = process(w[k], scale[k]);
      if (swap_rb != 0) {
        res = ColorFilterSwapRB(d32, res);
      }
      hn::StoreU(res, d32, words + i + k * vl);
    }
  }
  for (; i + vl <= count; i += vl) {
    auto w = hn::LoadU(d32, words + i);
    if (swap_rb != 0) {
      w = ColorFilterSwapRB(d32, w);
    }
    const auto scale = ColorFilterScaleGather(
        d32, hn::ShiftRight<24>(w), scale_table, alpha_buf, scale_buf);
    auto res = process(w, scale);
    if (swap_rb != 0) {
      res = ColorFilterSwapRB(d32, res);
    }
    hn::StoreU(res, d32, words + i);
  }
  // Scalar tail: the OnFilterColor body itself (swizzle included), so the
  // two forms cross-check on every call.
  for (; i < count; i++) {
    const uint32_t src_mem = words[i];
    const uint32_t src_pm =
        swap_rb != 0 ? ((src_mem & 0xFF00FF00u) | ((src_mem & 0xFFu) << 16) |
                        ((src_mem >> 16) & 0xFFu))
                     : src_mem;
    const Color src = PMColorToColor(src_pm);
    const int32_t src_u32[4] = {
        int32_t(ColorGetR(src)), int32_t(ColorGetG(src)),
        int32_t(ColorGetB(src)), int32_t(ColorGetA(src))};
    uint8_t dst_u8[4];
    for (size_t j = 0; j < 4; ++j) {
      const int32_t mul_u32 =
          src_u32[0] * matrix[j * 5] + src_u32[1] * matrix[j * 5 + 1] +
          src_u32[2] * matrix[j * 5 + 2] + src_u32[3] * matrix[j * 5 + 3];
      dst_u8[j] = static_cast<uint8_t>(
          std::clamp(mul_u32 / 255 + matrix[j * 5 + 4], 0, 255));
    }
    const uint32_t out_pm = ColorToPMColor(
        ColorSetARGB(dst_u8[3], dst_u8[0], dst_u8[1], dst_u8[2]));
    words[i] = swap_rb != 0
                   ? ((out_pm & 0xFF00FF00u) | ((out_pm & 0xFFu) << 16) |
                      ((out_pm >> 16) & 0xFFu))
                   : out_pm;
  }
}

// SRGBGammaColorFilter::OnFilterColor as a row kernel: unpremul via the
// reciprocal table, one 256-entry straight-channel table lookup per RGB
// (value-indexed like the scale gather, through a stack round trip), alpha
// passthrough, re-premultiply.
void GammaColorFilterRowKernel(uint32_t* HWY_RESTRICT words, size_t count,
                               const uint8_t* HWY_RESTRICT lut,
                               const uint32_t* HWY_RESTRICT scale_table,
                               int32_t swap_rb) {
  const hn::ScalableTag<uint32_t> d32;
  const size_t vl = hn::Lanes(d32);

  alignas(64) uint32_t chan_buf[3][HWY_MAX_BYTES / 4];
  alignas(64) uint32_t alpha_buf[HWY_MAX_BYTES / 4];
  alignas(64) uint32_t scale_buf[HWY_MAX_BYTES / 4];
  size_t i = 0;
  for (; i + vl <= count; i += vl) {
    auto w = hn::LoadU(d32, words + i);
    if (swap_rb != 0) {
      w = ColorFilterSwapRB(d32, w);
    }
    const auto a = hn::ShiftRight<24>(w);
    const auto scale =
        ColorFilterScaleGather(d32, a, scale_table, alpha_buf, scale_buf);
    const auto ur = ColorFilterUnpremul(
        d32, scale,
        hn::And(hn::ShiftRight<16>(w), hn::Set(d32, uint32_t{255})));
    const auto ug = ColorFilterUnpremul(
        d32, scale, hn::And(hn::ShiftRight<8>(w), hn::Set(d32, uint32_t{255})));
    const auto ub = ColorFilterUnpremul(
        d32, scale, hn::And(w, hn::Set(d32, uint32_t{255})));

    hn::StoreU(ur, d32, chan_buf[0]);
    hn::StoreU(ug, d32, chan_buf[1]);
    hn::StoreU(ub, d32, chan_buf[2]);
    for (size_t k = 0; k < vl; k++) {
      chan_buf[0][k] = lut[chan_buf[0][k]];
      chan_buf[1][k] = lut[chan_buf[1][k]];
      chan_buf[2][k] = lut[chan_buf[2][k]];
    }
    const auto lr = RoundMul(hn::LoadU(d32, chan_buf[0]), a);
    const auto lg = RoundMul(hn::LoadU(d32, chan_buf[1]), a);
    const auto lb = RoundMul(hn::LoadU(d32, chan_buf[2]), a);
    auto res =
        hn::Or(hn::ShiftLeft<24>(a),
               hn::Or(hn::ShiftLeft<16>(lr), hn::Or(hn::ShiftLeft<8>(lg), lb)));
    if (swap_rb != 0) {
      res = ColorFilterSwapRB(d32, res);
    }
    hn::StoreU(res, d32, words + i);
  }
  for (; i < count; i++) {
    const uint32_t src_mem = words[i];
    const uint32_t src_pm =
        swap_rb != 0 ? ((src_mem & 0xFF00FF00u) | ((src_mem & 0xFFu) << 16) |
                        ((src_mem >> 16) & 0xFFu))
                     : src_mem;
    const Color src = PMColorToColor(src_pm);
    const uint32_t out_pm =
        ColorToPMColor(ColorSetARGB(ColorGetA(src), lut[ColorGetR(src)],
                                    lut[ColorGetG(src)], lut[ColorGetB(src)]));
    words[i] = swap_rb != 0
                   ? ((out_pm & 0xFF00FF00u) | ((out_pm & 0xFFu) << 16) |
                      ((out_pm >> 16) & 0xFFu))
                   : out_pm;
  }
}

// ValidateColorTransform's probe: ColorTransformBlock over channel-planar
// floats (in[4 * i + c] = byte position c of pixel i in texture order),
// producing texture-order color words.
void ColorTransformProbeKernel(const float* HWY_RESTRICT in,
                               uint32_t* HWY_RESTRICT out, size_t count,
                               const ColorTransformParams* HWY_RESTRICT t,
                               int32_t src_premul, int32_t tex_bgra) {
  const hn::ScalableTag<float> f;
  const hn::Rebind<int32_t, decltype(f)> di;
  const hn::RebindToUnsigned<decltype(di)> du;
  const size_t vl = hn::Lanes(f);
  alignas(HWY_MAX_BYTES) float pos[4][HWY_MAX_BYTES / 4];
  size_t i = 0;
  for (; i + vl <= count; i += vl) {
    for (size_t k = 0; k < vl; k++) {
      for (int c = 0; c < 4; c++) {
        pos[c][k] = in[(i + k) * 4 + c];
      }
    }
    const auto p0 = hn::LoadU(f, pos[0]);
    const auto p2 = hn::LoadU(f, pos[2]);
    hn::StoreU(ColorTransformBlock(
                   f, di, du, tex_bgra != 0 ? p2 : p0, hn::LoadU(f, pos[1]),
                   tex_bgra != 0 ? p0 : p2, hn::LoadU(f, pos[3]), *t,
                   src_premul != 0, tex_bgra != 0),
               du, out + i);
  }
  // Scalar tail: ColorSpaceEvalTransferFn and the GetColor conversion
  // block, expression for expression (powf - the tolerance vs the vector
  // hn::Pow carries, which is exactly what the fuse checks).
  const auto curve = [](const float tf[7], float x) {
    if (x < tf[4]) {
      if (tf[3] == 0.f && tf[6] == 0.f) {
        return -std::pow(-x, tf[0]);
      }
      return tf[3] * x + tf[6];
    }
    const float base = std::fmax(tf[1] * x + tf[2], 0.f);
    return std::pow(base, tf[0]) + tf[5];
  };
  for (; i < count; i++) {
    const float pos0 = in[i * 4 + 0];
    const float pos1 = in[i * 4 + 1];
    const float pos2 = in[i * 4 + 2];
    const float pos3 = in[i * 4 + 3];
    float r = tex_bgra != 0 ? pos2 : pos0;
    float g = pos1;
    float b = tex_bgra != 0 ? pos0 : pos2;
    const float a = pos3;
    const bool pos = !src_premul || a > 0.f;
    if (src_premul != 0 && pos) {
      r /= a;
      g /= a;
      b /= a;
    }
    if (t->decode) {
      r = curve(t->decode_fn, r);
      g = curve(t->decode_fn, g);
      b = curve(t->decode_fn, b);
    }
    if (t->gamut) {
      const float* m = t->gamut_matrix;
      const float o0 = r;
      const float o1 = g;
      const float o2 = b;
      r = m[0] * o0 + m[1] * o1 + m[2] * o2;
      g = m[3] * o0 + m[4] * o1 + m[5] * o2;
      b = m[6] * o0 + m[7] * o1 + m[8] * o2;
    }
    if (t->encode) {
      r = curve(t->encode_fn, r);
      g = curve(t->encode_fn, g);
      b = curve(t->encode_fn, b);
    }
    if (src_premul != 0) {
      if (pos) {
        r = std::min(1.f, std::max(0.f, r)) * a;
        g = std::min(1.f, std::max(0.f, g)) * a;
        b = std::min(1.f, std::max(0.f, b)) * a;
      } else {
        r = g = b = 0.f;
      }
    }
    const auto quant = [](float v) {
      const float s = std::min(255.f, std::max(0.f, v * 255.f));
      return static_cast<uint32_t>(s);
    };
    out[i] = quant(tex_bgra != 0 ? b : r) | (quant(g) << 8) |
             (quant(tex_bgra != 0 ? r : b) << 16) | (quant(a) << 24);
  }
}

}  // namespace HWY_NAMESPACE
}  // namespace sw_accel
}  // namespace skity

HWY_AFTER_NAMESPACE();
