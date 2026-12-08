// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <gtest/gtest.h>

#ifdef SKITY_SW_ACCEL

#include <stdint.h>

#include <cmath>
#include <limits>
#include <skity/effect/color_filter.hpp>
#include <skity/effect/image_filter.hpp>
#include <skity/effect/shader.hpp>
#include <skity/graphic/bitmap.hpp>
#include <skity/graphic/color_space.hpp>
#include <skity/graphic/paint.hpp>
#include <skity/recorder/picture_recorder.hpp>
#include <skity/render/canvas.hpp>
#include <skity/render/sw_context.hpp>
#include <skity/text/font.hpp>
#include <skity/text/text_blob.hpp>
#include <vector>

#include "src/effect/color_filter_base.hpp"
#include "src/graphic/bitmap_sampler.hpp"
#include "src/graphic/blend_mode_priv.hpp"
#include "src/graphic/color_priv.hpp"
#include "src/render/sw/accel/sw_accel.hpp"
#include "src/render/sw/sw_glyph_atlas.hpp"
#include "src/render/sw/sw_render_target.hpp"
#include "src/render/sw/sw_stack_blur.hpp"
#include "src/text/scaler_context_desc.hpp"

namespace {

using skity::BlendMode;
using skity::Span;
using skity::sw_accel::FillSolidSpans;

uint32_t NextRandom(uint32_t& state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

uint32_t RandomColor(uint32_t& state) {
  const uint32_t a = NextRandom(state) % 256;
  const uint32_t r = NextRandom(state) % (a + 1);
  const uint32_t g = NextRandom(state) % (a + 1);
  const uint32_t b = NextRandom(state) % (a + 1);
  return (a << 24) | (r << 16) | (g << 8) | b;
}

// Scalar mirror of the write-side brush chain: blend the full color with
// the real PorterDuffBlend (the exact function the scalar path calls), then
// interpolate the result with the destination (ApplyCoverage) - what
// SWRenderTarget::BlendPixel and the SrcOver cover kernel both implement.
// Takes and returns memory words (0xAABBGGRR, ColorType::kRGBA layout) like
// the kernels do.
uint32_t ReferenceBlend(BlendMode mode, uint32_t src_pm, uint32_t dst_mem,
                        uint8_t cover) {
  return skity::PMColorSwapRB(skity::ApplyCoverage(
      skity::PorterDuffBlend(src_pm, skity::PMColorSwapRB(dst_mem), mode),
      skity::PMColorSwapRB(dst_mem), cover));
}

// Same chain on kBGRA memory words (0xAARRGGBB): the word already IS the
// PMColor layout, so no conversion is needed at the boundary.
uint32_t ReferenceBlendBGRA(BlendMode mode, uint32_t src_pm, uint32_t dst_mem,
                            uint8_t cover) {
  return skity::ApplyCoverage(skity::PorterDuffBlend(src_pm, dst_mem, mode),
                              dst_mem, cover);
}

constexpr int32_t kWidth = 64;
constexpr int32_t kHeight = 5;

void FillReference(std::vector<uint32_t>& bitmap,
                   const std::vector<Span>& spans, BlendMode mode,
                   uint32_t src_pm) {
  for (const Span& span : spans) {
    int32_t x = span.x;
    int32_t y = span.y;
    int32_t len = span.len;
    if (y < 0 || y >= kHeight || x >= kWidth || len <= 0) {
      continue;
    }
    if (x < 0) {
      len += x;
      x = 0;
    }
    if (x + len > kWidth) {
      len = kWidth - x;
    }
    int32_t cover = span.cover < 0 ? 0 : span.cover > 255 ? 255 : span.cover;
    for (int32_t i = 0; i < len; i++) {
      size_t idx = static_cast<size_t>(y) * kWidth + x + i;
      bitmap[idx] = ReferenceBlend(mode, src_pm, bitmap[idx],
                                   static_cast<uint8_t>(cover));
    }
  }
}

std::vector<Span> RandomSpans(uint32_t& state) {
  std::vector<Span> spans;
  for (int y = 0; y < kHeight; y++) {
    int32_t x = static_cast<int32_t>(NextRandom(state) % 20) - 4;
    while (x < kWidth) {
      int32_t len = static_cast<int32_t>(NextRandom(state) % 30) + 1;
      spans.push_back(
          Span{x, y, len, static_cast<int32_t>(NextRandom(state) % 256)});
      x += len + static_cast<int32_t>(NextRandom(state) % 4) - 1;
    }
  }
  return spans;
}
// Same shape, every span at full coverage: the non-SrcOver arms of the
// accel tests, whose contract declines partial-coverage spans (write-side
// coverage blends those on the scalar path).
std::vector<Span> FullCoverSpans(const std::vector<Span>& spans) {
  std::vector<Span> full = spans;
  for (Span& sp : full) {
    sp.cover = 255;
  }
  return full;
}

}  // namespace

TEST(SWAccel, ValidatePasses) {
  EXPECT_TRUE(skity::sw_accel::Validate());
  EXPECT_TRUE(skity::sw_accel::Available());
}

TEST(SWAccel, FuseObservabilityReportsHealthyState) {
  // A healthy fuse leaves no failure reason and names the dispatched SIMD
  // target (the tripped arm - one LOGE plus a debug abort - cannot be
  // injected without a test hook, so it stays covered by the fuse itself).
  EXPECT_EQ(nullptr, skity::sw_accel::UnavailableReason());
  const char* target = skity::sw_accel::DispatchedSimdTargetName();
  ASSERT_NE(nullptr, target);
  EXPECT_NE('\0', target[0]);
}

TEST(SWAccel, ValidateSkipSwitchRoundTrips) {
  // Pure flag round-trip over the exported delegates; the fuse itself has
  // already run in this process (declaration order is not something to rely
  // on), and the switch only takes effect before the first accelerated
  // draw, so the behavioral skip path stays covered by its code review and
  // the LOGW/marker it emits when used.
  EXPECT_FALSE(skity::sw_accel::ValidateSkipped());
  skity::sw_accel::SetValidateSkipped(true);
  EXPECT_TRUE(skity::sw_accel::ValidateSkipped());
  skity::sw_accel::SetValidateSkipped(false);
  EXPECT_FALSE(skity::sw_accel::ValidateSkipped());
}

TEST(SWAccel, SolidSpansMatchScalarReference) {
  uint32_t state = 0x9e3779b9u;
  // Every blend mode, kClear through kLuminosity: coeff modes in integer
  // SIMD, advanced modes in f32 SIMD against the WGSL-aligned scalar
  // reference. kSoftLight carries a +/-1 tolerance (Highway's NEON Sqrt is
  // an rsqrte approximation); everything else is bit-exact.
  std::vector<BlendMode> modes;
  for (int m = 0; m <= static_cast<int>(BlendMode::kLastMode); m++) {
    modes.push_back(static_cast<BlendMode>(m));
  }
  const uint32_t edge_colors[] = {0x00000000u, 0xffffffffu, 0x80404040u};

  for (int round = 0; round < 20; round++) {
    for (BlendMode mode : modes) {
      std::vector<uint32_t> actual(kWidth * kHeight);
      std::vector<uint32_t> expect(kWidth * kHeight);
      for (auto& px : expect) {
        px = RandomColor(state);
      }
      actual = expect;

      std::vector<Span> spans = RandomSpans(state);
      if (mode != BlendMode::kSrcOver) {
        // Non-SrcOver partial-coverage spans blend on the scalar write path
        // (write-side coverage); the accel arms here run full coverage.
        spans = FullCoverSpans(spans);
      }
      uint32_t src_pm =
          round % 3 == 0 ? edge_colors[round % 3] : RandomColor(state);
      ASSERT_TRUE(FillSolidSpans(
          mode, src_pm, reinterpret_cast<uint8_t*>(actual.data()), kWidth * 4,
          kWidth, kHeight, spans.data(), spans.size(), false));
      FillReference(expect, spans, mode, src_pm);
      if (mode == BlendMode::kSoftLight) {
        for (size_t i = 0; i < expect.size(); i++) {
          for (int shift = 0; shift < 32; shift += 8) {
            const int32_t d =
                static_cast<int32_t>((expect[i] >> shift) & 0xff) -
                static_cast<int32_t>((actual[i] >> shift) & 0xff);
            ASSERT_LE(d < 0 ? -d : d, 1)
                << "round " << round << " pixel " << i << " shift " << shift;
          }
        }
      } else {
        ASSERT_EQ(expect, actual) << "round " << round;
      }
    }
  }
}

TEST(SWAccel, SolidSpansBGRAMatchScalarReference) {
  uint32_t state = 0x85ebca6bu;
  std::vector<BlendMode> modes;
  for (int m = 0; m <= static_cast<int>(BlendMode::kLastMode); m++) {
    modes.push_back(static_cast<BlendMode>(m));
  }

  for (int round = 0; round < 10; round++) {
    for (BlendMode mode : modes) {
      // Destination holds BGRA memory words; the same bit patterns work.
      std::vector<uint32_t> actual(kWidth * kHeight);
      std::vector<uint32_t> expect(kWidth * kHeight);
      for (auto& px : expect) {
        px = skity::PMColorSwapRB(RandomColor(state));
      }
      actual = expect;

      std::vector<Span> spans = RandomSpans(state);
      if (mode != BlendMode::kSrcOver) {
        spans = FullCoverSpans(spans);
      }
      uint32_t src_pm = RandomColor(state);
      ASSERT_TRUE(FillSolidSpans(
          mode, src_pm, reinterpret_cast<uint8_t*>(actual.data()), kWidth * 4,
          kWidth, kHeight, spans.data(), spans.size(), true));
      for (const Span& span : spans) {
        int32_t x = span.x;
        int32_t y = span.y;
        int32_t len = span.len;
        if (y < 0 || y >= kHeight || x >= kWidth || len <= 0) {
          continue;
        }
        if (x < 0) {
          len += x;
          x = 0;
        }
        if (x + len > kWidth) {
          len = kWidth - x;
        }
        int32_t cover = span.cover < 0     ? 0
                        : span.cover > 255 ? 255
                                           : span.cover;
        for (int32_t i = 0; i < len; i++) {
          size_t idx = static_cast<size_t>(y) * kWidth + x + i;
          expect[idx] = ReferenceBlendBGRA(mode, src_pm, expect[idx],
                                           static_cast<uint8_t>(cover));
        }
      }
      if (mode == BlendMode::kSoftLight) {
        for (size_t i = 0; i < expect.size(); i++) {
          for (int shift = 0; shift < 32; shift += 8) {
            const int32_t d =
                static_cast<int32_t>((expect[i] >> shift) & 0xff) -
                static_cast<int32_t>((actual[i] >> shift) & 0xff);
            ASSERT_LE(d < 0 ? -d : d, 1)
                << "round " << round << " pixel " << i << " shift " << shift;
          }
        }
      } else {
        ASSERT_EQ(expect, actual) << "round " << round;
      }
    }
  }
}

TEST(SWAccel, SolidSpansClampOutOfBounds) {
  std::vector<uint32_t> actual(kWidth * kHeight, 0xff00ff00u);
  std::vector<uint32_t> expect = actual;
  // Out of bounds on every side; only the in-bounds slice may change.
  std::vector<Span> spans = {
      Span{-10, 2, 30, 255},
      Span{60, 2, 100, 255},
      Span{0, -3, 10, 255},
      Span{0, kHeight + 2, 10, 255},
  };
  ASSERT_TRUE(FillSolidSpans(BlendMode::kSrcOver, 0xffffffffu,
                             reinterpret_cast<uint8_t*>(actual.data()),
                             kWidth * 4, kWidth, kHeight, spans.data(),
                             spans.size(), false));
  FillReference(expect, spans, BlendMode::kSrcOver, 0xffffffffu);
  EXPECT_EQ(expect, actual);
}

TEST(SWAccel, SupportsSolidModeCoversEveryMode) {
  // The kernel table is complete: every BlendMode value is supported.
  for (int m = 0; m <= static_cast<int>(BlendMode::kLastMode); m++) {
    EXPECT_TRUE(skity::sw_accel::SupportsSolidMode(static_cast<BlendMode>(m)));
  }
}

TEST(SWAccel, RuntimeSwitchTogglesFallback) {
  std::vector<uint32_t> bitmap(kWidth, 0xffffffffu);
  Span span{0, 0, 4, 255};

  skity::sw_accel::SetEnabled(true);
  EXPECT_TRUE(skity::sw_accel::IsEnabled());
  EXPECT_TRUE(FillSolidSpans(BlendMode::kSrc, 0xff00ff00u,
                             reinterpret_cast<uint8_t*>(bitmap.data()),
                             kWidth * 4, kWidth, 1, &span, 1, false));

  // Disabled at runtime: the brush layer checks IsEnabled() and falls back
  // to the legacy path; the raw kernel entry points still run the dispatched
  // SIMD target (they only honor the Validate fuse). The renderer-level
  // effect of the toggle is covered end to end by
  // GradientCanvasAccelMatchesLegacy, whose arms must differ.
  skity::sw_accel::SetEnabled(false);
  EXPECT_FALSE(skity::sw_accel::IsEnabled());
  EXPECT_TRUE(FillSolidSpans(BlendMode::kSrc, 0xff00ff00u,
                             reinterpret_cast<uint8_t*>(bitmap.data()),
                             kWidth * 4, kWidth, 1, &span, 1, false));

  // Restore for the other tests.
  skity::sw_accel::SetEnabled(true);
  EXPECT_TRUE(FillSolidSpans(BlendMode::kSrc, 0xff00ff00u,
                             reinterpret_cast<uint8_t*>(bitmap.data()),
                             kWidth * 4, kWidth, 1, &span, 1, false));
}

// ---------------------------------------------------------------------------
// Gradient kernels
// ---------------------------------------------------------------------------

namespace {

constexpr float kTestNearlyZero = 1.0f / (1 << 12);

// Independent scalar mirror of the legacy gradient chain, written from the
// GradientColorBrush source (LerpColor + Color4fToColor + ColorToPMColor +
// the brush coverage fold). Produces the same memory word (0xAABBGGRR)
// FillGradientSpans stores for kSrc.
struct TestGradient {
  // 0 linear, 1 radial, 2 sweep, 3 conical general, 4 conical radial
  // degenerate, 5 conical strip degenerate (the GradientParams values).
  int type = 0;
  float m[6] = {};
  skity::TileMode tile = skity::TileMode::kClamp;
  std::vector<float> offsets;  // empty = uniform stops
  std::vector<skity::Color4f> colors;

  // Sweep (type 2): the MakeSweepFull arc bias/scale pair.
  float sweep_bias = 0.f;
  float sweep_scale = 0.f;
  // Conical (types 3-5): the case map and scalars the kernel consumes,
  // classified like ConicalGradientColorBrush::OnPreBrush.
  float n[6] = {};
  float conical_f = 0.f;
  float conical_r1sq = 0.f;
  int conical_r1_kind = 0;
  int conical_swap01 = 0;
  float conical_scale = 0.f;
  float conical_sign = 0.f;
  float conical_bias = 0.f;
  float conical_c0x = 0.f;
  float conical_c0y = 0.f;
  float conical_r2 = 0.f;
};

// Scalar t of the legacy chain at one pixel center; NaN marks a pre-LerpColor
// transparent lane (conical discriminant / xt < 0).
float TestGradientT(const TestGradient& g, float fx, float fy) {
  const float u = fx * g.m[0] + fy * g.m[1] + g.m[2];
  if (g.type == 0) {
    return u;
  }
  const float v = fx * g.m[3] + fy * g.m[4] + g.m[5];
  if (g.type == 1) {
    return std::sqrt(u * u + v * v);
  }
  if (g.type == 2) {
    constexpr float k1Over2Pi = 0.1591549430918f;
    return (std::atan2(-v, -u) * k1Over2Pi + 0.5f + g.sweep_bias) *
           g.sweep_scale;
  }
  const float u2 = u * g.n[0] + v * g.n[1] + g.n[2];
  const float v2 = u * g.n[3] + v * g.n[4] + g.n[5];
  if (g.type == 4) {
    const float px = (u - g.conical_c0x) * g.conical_scale;
    const float py = (v - g.conical_c0y) * g.conical_scale;
    return std::sqrt(px * px + py * py) * g.conical_sign - g.conical_bias;
  }
  if (g.type == 5) {
    const float disc = g.conical_r2 - v2 * v2;
    if (disc < 0.0f) {
      return std::numeric_limits<float>::quiet_NaN();
    }
    return u2 + std::sqrt(disc);
  }
  // General two-point conical, the scalar branch order.
  float xt = -1.f;
  if (g.conical_r1_kind == 0) {
    xt = (u2 * u2 + v2 * v2) / 2;
  } else {
    const float m = g.conical_r1sq - 1.f;
    const float delta = m * v2 * v2 + g.conical_r1sq * u2 * u2;
    if (g.conical_r1_kind == 1) {
      xt = (std::sqrt(delta) - u2) / m;
    } else if (delta > 0) {
      const float xt1 = (std::sqrt(delta) - u2) / m;
      const float xt2 = (-std::sqrt(delta) - u2) / m;
      xt = 1.f - g.conical_f < 0 ? std::min(xt1, xt2) : std::max(xt1, xt2);
    }
    if (xt < 0) {
      return std::numeric_limits<float>::quiet_NaN();
    }
  }
  float t = g.conical_f + (1.f - g.conical_f) * xt;
  if (g.conical_swap01 != 0) {
    t = 1.0f - t;
  }
  return t;
}

float RemapTileRef(float t, skity::TileMode mode) {
  if (mode == skity::TileMode::kClamp) {
    t = std::min(1.f, std::max(0.f, t));
  } else if (mode == skity::TileMode::kRepeat) {
    t = t - std::floor(t);
  } else if (mode == skity::TileMode::kMirror) {
    float t1 = t - 1;
    float t2 = t1 - 2 * std::floor(t1 * 0.5f) - 1;
    t = std::abs(t2);
  }
  return t;
}

skity::Color4f LerpColorRef(const TestGradient& g, float t) {
  if (std::abs(t) <= kTestNearlyZero) {
    t = 0.0f;
  } else if (std::abs(t - 1.0f) <= kTestNearlyZero) {
    t = 1.0f;
  }
  if (g.tile == skity::TileMode::kDecal && (t < 0.0f || t >= 1.0f)) {
    return skity::Color4f{};
  }
  t = RemapTileRef(t, g.tile);
  const int32_t count = static_cast<int32_t>(g.colors.size());
  const bool has_off = !g.offsets.empty();
  if (has_off && t <= g.offsets[0]) {
    return g.colors[0];
  }
  const float step = 1.f / (count - 1);
  int32_t i = 0;
  float start = 0.f;
  float end = 0.f;
  for (i = 0; i < count - 1; i++) {
    start = has_off ? g.offsets[i] : step * i;
    end = has_off ? g.offsets[i + 1] : step * (i + 1);
    if (t >= start && t <= end) {
      break;
    }
  }
  if (i == count - 1) {
    return g.colors[count - 1];
  }
  float total = end - start;
  float value = t - start;
  float mix = 0.5f;
  if (total > 0) {
    mix = value / total;
  }
  return g.colors[i] * (1 - mix) + g.colors[i + 1] * mix;
}

uint32_t GradientWordRef(const TestGradient& g, int32_t x, int32_t y,
                         uint8_t cover) {
  const float t = TestGradientT(g, x + 0.5f, y + 0.5f);
  if (std::isnan(t)) {
    return 0;  // pre-LerpColor transparent lane
  }
  const skity::Color4f c = LerpColorRef(g, t);
  const float rgba[4] = {c.r, c.g, c.b, c.a};
  uint32_t ch[4];
  for (int i = 0; i < 4; i++) {
    ch[i] =
        static_cast<uint32_t>(std::min(255.f, std::max(0.f, rgba[i] * 255.f)));
  }
  if (ch[3] != 255) {
    for (int i = 0; i < 3; i++) {
      ch[i] = skity::MulDiv255Round(ch[i], ch[3]);
    }
  }
  if (cover != 255) {
    for (int i = 0; i < 4; i++) {
      ch[i] = skity::MulDiv255Round(ch[i], cover);
    }
  }
  return ch[0] | (ch[1] << 8) | (ch[2] << 16) | (ch[3] << 24);
}

skity::sw_accel::GradientParams ToParams(const TestGradient& g,
                                         std::vector<float>* seg_start,
                                         std::vector<float>* seg_end,
                                         std::vector<float>* colors,
                                         std::vector<uint32_t>* lut) {
  const int32_t count = static_cast<int32_t>(g.colors.size());
  const bool has_off = !g.offsets.empty();
  const float step = 1.f / (count - 1);
  seg_start->resize(static_cast<size_t>(count) - 1);
  seg_end->resize(static_cast<size_t>(count) - 1);
  for (int32_t i = 0; i < count - 1; i++) {
    (*seg_start)[i] = has_off ? g.offsets[i] : step * i;
    (*seg_end)[i] = has_off ? g.offsets[i + 1] : step * (i + 1);
  }
  colors->clear();
  for (const skity::Color4f& c : g.colors) {
    colors->push_back(c.r);
    colors->push_back(c.g);
    colors->push_back(c.b);
    colors->push_back(c.a);
  }
  skity::sw_accel::GradientParams p{};
  p.type = g.type;
  p.m00 = g.m[0];
  p.m01 = g.m[1];
  p.m02 = g.m[2];
  p.m10 = g.m[3];
  p.m11 = g.m[4];
  p.m12 = g.m[5];
  p.tile_mode = static_cast<int32_t>(g.tile);
  p.sweep_bias = g.sweep_bias;
  p.sweep_scale = g.sweep_scale;
  p.n00 = g.n[0];
  p.n01 = g.n[1];
  p.n02 = g.n[2];
  p.n10 = g.n[3];
  p.n11 = g.n[4];
  p.n12 = g.n[5];
  p.conical_f = g.conical_f;
  p.conical_r1sq = g.conical_r1sq;
  p.conical_r1_kind = g.conical_r1_kind;
  p.conical_swap01 = g.conical_swap01;
  p.conical_scale = g.conical_scale;
  p.conical_sign = g.conical_sign;
  p.conical_bias = g.conical_bias;
  p.conical_c0x = g.conical_c0x;
  p.conical_c0y = g.conical_c0y;
  p.conical_r2 = g.conical_r2;
  p.use_offsets = has_off;
  p.first_offset = has_off ? g.offsets.front() : 0.f;
  p.color_count = count;
  p.seg_start = seg_start->data();
  p.seg_end = seg_end->data();
  p.colors = colors->data();
  lut->resize(512);
  if (!skity::sw_accel::BuildGradientLUT(p, lut->data())) {
    return p;
  }
  p.lut = lut->data();
  p.lut_entries = static_cast<int32_t>(lut->size());
  return p;
}

TestGradient RandomGradient(uint32_t& state) {
  TestGradient g;
  g.type = NextRandom(state) % 2;
  for (float& v : g.m) {
    v = (static_cast<int32_t>(NextRandom(state) % 4001) - 2000) / 20000.f;
  }
  // Keep one entry big enough that t sweeps well past [0, 1] over a row.
  g.m[NextRandom(state) % (g.type == 1 ? 3 : 2)] +=
      (static_cast<int32_t>(NextRandom(state) % 4001) + 1000) / 20000.f;
  const skity::TileMode tiles[] = {
      skity::TileMode::kClamp, skity::TileMode::kRepeat,
      skity::TileMode::kMirror, skity::TileMode::kDecal};
  g.tile = tiles[NextRandom(state) % 4];
  const int32_t count = 2 + static_cast<int32_t>(NextRandom(state) % 5);
  const bool has_off = NextRandom(state) % 2 == 0;
  if (has_off) {
    float prev = static_cast<int32_t>(NextRandom(state) % 20) / 100.f;
    for (int32_t i = 0; i < count; i++) {
      // Strictly increasing (duplicate offsets / hard stops are baked into
      // the LUT like any other stop; their edge spreads over at most one
      // 1/255 grid cell, which the tolerance below absorbs).
      const float next = prev + 0.08f + (NextRandom(state) % 10) / 100.f;
      g.offsets.push_back(std::min(prev, 1.f));
      prev = std::min(next, 1.f);
    }
  }
  for (int32_t i = 0; i < count; i++) {
    const float a = 0.2f + (NextRandom(state) % 81) / 100.f;
    const float r = (NextRandom(state) % 256) / 255.f * a;
    const float gg = (NextRandom(state) % 256) / 255.f * a;
    const float b = (NextRandom(state) % 256) / 255.f * a;
    g.colors.push_back(skity::Color4f{r, gg, b, a});
  }
  return g;
}

TestGradient RandomSweep(uint32_t& state) {
  TestGradient g;
  g.type = 2;
  for (float& v : g.m) {
    v = (static_cast<int32_t>(NextRandom(state) % 4001) - 2000) / 20000.f;
  }
  // Keep the mapped points near the sweep center so the row sweeps angles
  // across quadrants.
  g.m[NextRandom(state) % 2] +=
      (static_cast<int32_t>(NextRandom(state) % 4001) + 1000) / 20000.f;
  const skity::TileMode tiles[] = {
      skity::TileMode::kClamp, skity::TileMode::kRepeat,
      skity::TileMode::kMirror, skity::TileMode::kDecal};
  g.tile = tiles[NextRandom(state) % 4];
  g.sweep_bias =
      (static_cast<int32_t>(NextRandom(state) % 2001) - 1000) / 1000.f;
  g.sweep_scale = 0.5f + (NextRandom(state) % 150) / 100.f;
  const int32_t count = 2 + static_cast<int32_t>(NextRandom(state) % 4);
  const bool has_off = NextRandom(state) % 2 == 0;
  if (has_off) {
    float prev = static_cast<int32_t>(NextRandom(state) % 20) / 100.f;
    for (int32_t i = 0; i < count; i++) {
      const float next = prev + 0.08f + (NextRandom(state) % 10) / 100.f;
      g.offsets.push_back(std::min(prev, 1.f));
      prev = std::min(next, 1.f);
    }
  }
  for (int32_t i = 0; i < count; i++) {
    const float a = 0.2f + (NextRandom(state) % 81) / 100.f;
    const float r = (NextRandom(state) % 256) / 255.f * a;
    const float gg = (NextRandom(state) % 256) / 255.f * a;
    const float b = (NextRandom(state) % 256) / 255.f * a;
    g.colors.push_back(skity::Color4f{r, gg, b, a});
  }
  return g;
}

// Builds a conical TestGradient from two circles, classifying exactly like
// ConicalGradientColorBrush::OnPreBrush. Returns false for the configurations
// the accelerator declines (negative radii, fully degenerate center+radius).
bool MakeConicalTest(float c0x, float c0y, float r0, float c1x, float c1y,
                     float r1, const float m[6], skity::TileMode tile,
                     TestGradient* out) {
  if (r0 < 0.f || r1 < 0.f) {
    return false;
  }
  const float dcx = c1x - c0x;
  const float dcy = c1y - c0y;
  const float delta_center = std::sqrt(dcx * dcx + dcy * dcy);
  const float delta_radius = std::abs(r1 - r0);
  out->type = 0;
  for (int i = 0; i < 6; i++) {
    out->m[i] = m[i];
  }
  out->tile = tile;
  if (delta_center < kTestNearlyZero) {
    if (delta_radius < kTestNearlyZero) {
      return false;  // concentric equal radii: scalar paints transparent
    }
    out->type = 4;
    out->conical_scale = 1.0 / delta_radius;
    out->conical_sign = delta_radius < 0 ? -1.f : 1.f;
    out->conical_bias = r0 / delta_radius;
    out->conical_c0x = c0x;
    out->conical_c0y = c0y;
    return true;
  }
  if (delta_radius < kTestNearlyZero) {
    out->type = 5;
    const float length = delta_center;
    const float scale = length > 0 ? 1.0f / length : 0;
    const float ux = dcx * scale;
    const float uy = dcy * scale;
    const float sine = -uy;
    const float cosine = ux;
    skity::Matrix rotate;
    rotate.SetScaleX(cosine);
    rotate.SetSkewX(-sine);
    rotate.SetSkewY(sine);
    rotate.SetScaleY(cosine);
    const skity::Matrix case_m = rotate * skity::Matrix::Scale(scale, scale) *
                                 skity::Matrix::Translate(-c0x, -c0y);
    out->n[0] = case_m.GetScaleX();
    out->n[1] = case_m.GetSkewX();
    out->n[2] = case_m.GetTranslateX();
    out->n[3] = case_m.GetSkewY();
    out->n[4] = case_m.GetScaleY();
    out->n[5] = case_m.GetTranslateY();
    const float r = r0 / delta_center;
    out->conical_r2 = r * r;
    return true;
  }
  bool swap01 = r1 < kTestNearlyZero;
  if (swap01) {
    std::swap(c0x, c1x);
    std::swap(c0y, c1y);
    std::swap(r0, r1);
  }
  const float f = r0 / (r0 - r1);
  const float cfx = c0x * (1.f - f) + c1x * f;
  const float cfy = c0y * (1.f - f) + c1y * f;
  const float tail_x = c1x - cfx;
  const float tail_y = c1y - cfy;
  const float r1n = r1 / std::sqrt(tail_x * tail_x + tail_y * tail_y);
  out->type = 3;
  out->conical_f = f;
  out->conical_r1sq = r1n * r1n;
  out->conical_r1_kind =
      std::abs(r1n - 1.f) < kTestNearlyZero ? 0 : (r1n > 1.f ? 1 : 2);
  out->conical_swap01 = swap01 ? 1 : 0;
  const float scale = 1.0f / std::sqrt(tail_x * tail_x + tail_y * tail_y);
  const float ux = tail_x * scale;
  const float uy = tail_y * scale;
  const float sine = -uy;
  const float cosine = ux;
  skity::Matrix rotate;
  rotate.SetScaleX(cosine);
  rotate.SetSkewX(-sine);
  rotate.SetSkewY(sine);
  rotate.SetScaleY(cosine);
  const skity::Matrix case_m = rotate * skity::Matrix::Scale(scale, scale) *
                               skity::Matrix::Translate(-cfx, -cfy);
  out->n[0] = case_m.GetScaleX();
  out->n[1] = case_m.GetSkewX();
  out->n[2] = case_m.GetTranslateX();
  out->n[3] = case_m.GetSkewY();
  out->n[4] = case_m.GetScaleY();
  out->n[5] = case_m.GetTranslateY();
  return true;
}

TestGradient RandomConical(uint32_t& state) {
  const skity::TileMode tiles[] = {
      skity::TileMode::kClamp, skity::TileMode::kRepeat,
      skity::TileMode::kMirror, skity::TileMode::kDecal};
  const skity::TileMode tile = tiles[NextRandom(state) % 4];
  for (;;) {
    float m[6];
    for (float& v : m) {
      v = (static_cast<int32_t>(NextRandom(state) % 4001) - 2000) / 20000.f;
    }
    m[NextRandom(state) % 2] +=
        (static_cast<int32_t>(NextRandom(state) % 4001) + 1000) / 20000.f;
    const float c0x =
        (static_cast<int32_t>(NextRandom(state) % 2001) - 1000) / 1000.f;
    const float c0y =
        (static_cast<int32_t>(NextRandom(state) % 2001) - 1000) / 1000.f;
    float r0 = 0.1f + (NextRandom(state) % 140) / 100.f;
    const float c1x =
        c0x + (static_cast<int32_t>(NextRandom(state) % 101) - 20) / 40.f;
    const float c1y =
        c0y + (static_cast<int32_t>(NextRandom(state) % 101) - 20) / 40.f;
    float r1 = 0.1f + (NextRandom(state) % 140) / 100.f;
    // Occasionally exercise the ends-swap branch (r1 collapsed to zero).
    if (NextRandom(state) % 6 == 0) {
      r1 = 0.f;
    }
    TestGradient g;
    if (!MakeConicalTest(c0x, c0y, r0, c1x, c1y, r1, m, tile, &g)) {
      continue;
    }
    const int32_t count = 2 + static_cast<int32_t>(NextRandom(state) % 4);
    const bool has_off = NextRandom(state) % 2 == 0;
    if (has_off) {
      float prev = static_cast<int32_t>(NextRandom(state) % 20) / 100.f;
      for (int32_t i = 0; i < count; i++) {
        const float next = prev + 0.08f + (NextRandom(state) % 10) / 100.f;
        g.offsets.push_back(std::min(prev, 1.f));
        prev = std::min(next, 1.f);
      }
    }
    for (int32_t i = 0; i < count; i++) {
      const float a = 0.2f + (NextRandom(state) % 81) / 100.f;
      const float r = (NextRandom(state) % 256) / 255.f * a;
      const float gg = (NextRandom(state) % 256) / 255.f * a;
      const float b = (NextRandom(state) % 256) / 255.f * a;
      g.colors.push_back(skity::Color4f{r, gg, b, a});
    }
    return g;
  }
}

}  // namespace

// Fetch-level accuracy: kSrc isolates the fetched (premul, coverage folded)
// words, compared against the independent scalar mirror above. The LUT
// interpolation keeps the difference within about 2 per channel.
TEST(SWAccel, GradientFetchMatchesScalarReference) {
  uint32_t state = 0x85ebca6bu;
  constexpr int32_t kW = 40;
  constexpr int32_t kH = 9;
  std::vector<uint32_t> bitmap(kW * kH, 0xdeadbeefu);
  int64_t exact = 0;
  int64_t total = 0;

  for (int round = 0; round < 60; round++) {
    const TestGradient g = RandomGradient(state);
    std::vector<float> seg_start, seg_end, colors;
    std::vector<uint32_t> lut;
    const skity::sw_accel::GradientParams p =
        ToParams(g, &seg_start, &seg_end, &colors, &lut);
    ASSERT_NE(nullptr, p.lut);
    for (auto& px : bitmap) {
      px = 0xdeadbeefu;
    }
    std::vector<Span> spans;
    for (int32_t y = 0; y < kH; y++) {
      spans.push_back(Span{0, y, kW, 255});
      // The probe spans ride at full coverage: partial-coverage spans of
      // non-SrcOver modes blend on the scalar write path, and the kSrc
      // fetch is only served at full coverage either way. The SrcOver
      // partial-coverage fold is covered by the canvas-level tests and the
      // Validate fuse gentries.
      spans.push_back(Span{static_cast<int32_t>(NextRandom(state) % 10), y,
                           static_cast<int32_t>(NextRandom(state) % 30) + 1,
                           255});
    }
    ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
        p, BlendMode::kSrc, reinterpret_cast<uint8_t*>(bitmap.data()), kW * 4,
        kW, kH, spans.data(), spans.size(), false));
    // Apply in span order like the fill does.
    std::vector<uint32_t> expect(kW * kH, 0xdeadbeefu);
    for (const Span& span : spans) {
      if (span.y < 0 || span.y >= kH || span.x >= kW || span.len <= 0) {
        continue;
      }
      for (int32_t i = 0; i < span.len && span.x + i < kW; i++) {
        expect[static_cast<size_t>(span.y) * kW + span.x + i] = GradientWordRef(
            g, span.x + i, span.y, static_cast<uint8_t>(span.cover & 0xff));
      }
    }
    for (size_t i = 0; i < expect.size(); i++) {
      // Pixels whose t lands in the nearly-zero snap band around 1 under
      // kRepeat follow the left-limit convention (see BuildGradientLUT) and
      // legitimately differ from the legacy wrap-around.
      if (g.tile == skity::TileMode::kRepeat) {
        const int32_t dx = static_cast<int32_t>(i % kW);
        const int32_t dy = static_cast<int32_t>(i / kW);
        const float tv = TestGradientT(g, dx + 0.5f, dy + 0.5f);
        if (!std::isnan(tv) && std::abs(tv - 1.f) <= 4.f / (1 << 12)) {
          continue;
        }
      }
      total++;
      if (expect[i] == bitmap[i]) {
        exact++;
        continue;
      }
      for (int shift = 0; shift < 32; shift += 8) {
        const int32_t d = static_cast<int32_t>((expect[i] >> shift) & 0xff) -
                          static_cast<int32_t>((bitmap[i] >> shift) & 0xff);
        ASSERT_LE(d < 0 ? -d : d, 4) << "round " << round << " pixel " << i;
      }
    }
  }
  // Sanity: the overwhelming majority is exact.
  EXPECT_GT(exact * 100 / total, 80);
}

// Sweep: the vector Atan2 differs from std::atan2 by a few ulps, which
// occasionally shifts the LUT index; the tolerance contract is the same
// +/-4 per channel, with a lower exact-pixel bar than linear/radial (whose
// t chain is bit-identical).
TEST(SWAccel, GradientSweepMatchesScalarReference) {
  uint32_t state = 0x9e3779b9u;
  constexpr int32_t kW = 40;
  constexpr int32_t kH = 9;
  std::vector<uint32_t> bitmap(kW * kH, 0xdeadbeefu);
  int64_t exact = 0;
  int64_t total = 0;

  for (int round = 0; round < 60; round++) {
    const TestGradient g = RandomSweep(state);
    std::vector<float> seg_start, seg_end, colors;
    std::vector<uint32_t> lut;
    const skity::sw_accel::GradientParams p =
        ToParams(g, &seg_start, &seg_end, &colors, &lut);
    ASSERT_NE(nullptr, p.lut);
    for (auto& px : bitmap) {
      px = 0xdeadbeefu;
    }
    std::vector<Span> spans;
    for (int32_t y = 0; y < kH; y++) {
      spans.push_back(Span{0, y, kW, 255});
      // The probe spans ride at full coverage: partial-coverage spans of
      // non-SrcOver modes blend on the scalar write path, and the kSrc
      // fetch is only served at full coverage either way. The SrcOver
      // partial-coverage fold is covered by the canvas-level tests and the
      // Validate fuse gentries.
      spans.push_back(Span{static_cast<int32_t>(NextRandom(state) % 10), y,
                           static_cast<int32_t>(NextRandom(state) % 30) + 1,
                           255});
    }
    ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
        p, BlendMode::kSrc, reinterpret_cast<uint8_t*>(bitmap.data()), kW * 4,
        kW, kH, spans.data(), spans.size(), false));
    std::vector<uint32_t> expect(kW * kH, 0xdeadbeefu);
    for (const Span& span : spans) {
      if (span.y < 0 || span.y >= kH || span.x >= kW || span.len <= 0) {
        continue;
      }
      for (int32_t i = 0; i < span.len && span.x + i < kW; i++) {
        expect[static_cast<size_t>(span.y) * kW + span.x + i] = GradientWordRef(
            g, span.x + i, span.y, static_cast<uint8_t>(span.cover & 0xff));
      }
    }
    for (size_t i = 0; i < expect.size(); i++) {
      if (g.tile == skity::TileMode::kRepeat) {
        const int32_t dx = static_cast<int32_t>(i % kW);
        const int32_t dy = static_cast<int32_t>(i / kW);
        const float tv = TestGradientT(g, dx + 0.5f, dy + 0.5f);
        if (!std::isnan(tv) && std::abs(tv - 1.f) <= 4.f / (1 << 12)) {
          continue;
        }
      }
      total++;
      if (expect[i] == bitmap[i]) {
        exact++;
        continue;
      }
      for (int shift = 0; shift < 32; shift += 8) {
        const int32_t d = static_cast<int32_t>((expect[i] >> shift) & 0xff) -
                          static_cast<int32_t>((bitmap[i] >> shift) & 0xff);
        ASSERT_LE(d < 0 ? -d : d, 4) << "round " << round << " pixel " << i;
      }
    }
  }
  EXPECT_GT(exact * 100 / total, 40) << "exact " << exact << "/" << total;
}

// Conical: all three kernel cases (general two-root / near-one with the
// ends swap / r1 > 1, radial degenerate, strip degenerate) against the
// scalar mirror, plus transparent discriminant lanes (expected word 0).
TEST(SWAccel, GradientConicalMatchesScalarReference) {
  uint32_t state = 0x2545f491u;
  constexpr int32_t kW = 40;
  constexpr int32_t kH = 9;
  std::vector<uint32_t> bitmap(kW * kH, 0xdeadbeefu);
  int64_t exact = 0;
  int64_t total = 0;
  int case_counts[4] = {0, 0, 0, 0};  // kinds 0/1/2 + degenerate hits

  for (int round = 0; round < 80; round++) {
    TestGradient g;
    if (round % 5 == 0) {
      // Fixed fixtures sweeping the classifications: two-root general,
      // swapped near-one, r1 > 1, radial degenerate, strip degenerate.
      const float m[6] = {0.04f, 0.f, -0.7f, 0.f, 0.04f, -0.9f};
      const skity::TileMode tiles[] = {
          skity::TileMode::kClamp, skity::TileMode::kRepeat,
          skity::TileMode::kMirror, skity::TileMode::kDecal};
      const skity::TileMode tile = tiles[(round / 5) % 4];
      // Fixture stop table (uniform 3 stops); the fixtures above only vary
      // the geometry.
      g.offsets.clear();
      g.colors = {{0.9f, 0.1f, 0.1f, 0.4f},
                  {0.1f, 0.9f, 0.1f, 0.85f},
                  {0.1f, 0.1f, 0.9f, 1.f}};
      switch (round / 5) {
        case 0:
          ASSERT_TRUE(
              MakeConicalTest(0.f, 0.f, 0.25f, 1.f, 0.f, 0.75f, m, tile, &g));
          break;
        case 1:
          ASSERT_TRUE(
              MakeConicalTest(0.f, 0.f, 1.f, 1.f, 0.f, 0.f, m, tile, &g));
          break;
        case 2:
          ASSERT_TRUE(
              MakeConicalTest(0.f, 0.f, 3.f, 1.f, 0.f, 1.f, m, tile, &g));
          break;
        case 3:
          ASSERT_TRUE(
              MakeConicalTest(0.f, 0.f, 0.2f, 0.f, 0.f, 0.6f, m, tile, &g));
          break;
        default:
          ASSERT_TRUE(
              MakeConicalTest(0.f, 0.f, 0.5f, 1.f, 0.f, 0.5f, m, tile, &g));
          break;
      }
      case_counts[0]++;
    } else {
      g = RandomConical(state);
    }
    std::vector<float> seg_start, seg_end, colors;
    std::vector<uint32_t> lut;
    const skity::sw_accel::GradientParams p =
        ToParams(g, &seg_start, &seg_end, &colors, &lut);
    ASSERT_NE(nullptr, p.lut);
    for (auto& px : bitmap) {
      px = 0xdeadbeefu;
    }
    std::vector<Span> spans;
    for (int32_t y = 0; y < kH; y++) {
      spans.push_back(Span{0, y, kW, 255});
      // The probe spans ride at full coverage: partial-coverage spans of
      // non-SrcOver modes blend on the scalar write path, and the kSrc
      // fetch is only served at full coverage either way. The SrcOver
      // partial-coverage fold is covered by the canvas-level tests and the
      // Validate fuse gentries.
      spans.push_back(Span{static_cast<int32_t>(NextRandom(state) % 10), y,
                           static_cast<int32_t>(NextRandom(state) % 30) + 1,
                           255});
    }
    ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
        p, BlendMode::kSrc, reinterpret_cast<uint8_t*>(bitmap.data()), kW * 4,
        kW, kH, spans.data(), spans.size(), false));
    std::vector<uint32_t> expect(kW * kH, 0xdeadbeefu);
    for (const Span& span : spans) {
      if (span.y < 0 || span.y >= kH || span.x >= kW || span.len <= 0) {
        continue;
      }
      for (int32_t i = 0; i < span.len && span.x + i < kW; i++) {
        expect[static_cast<size_t>(span.y) * kW + span.x + i] = GradientWordRef(
            g, span.x + i, span.y, static_cast<uint8_t>(span.cover & 0xff));
      }
    }
    for (size_t i = 0; i < expect.size(); i++) {
      if (g.tile == skity::TileMode::kRepeat) {
        const int32_t dx = static_cast<int32_t>(i % kW);
        const int32_t dy = static_cast<int32_t>(i / kW);
        const float tv = TestGradientT(g, dx + 0.5f, dy + 0.5f);
        if (!std::isnan(tv) && std::abs(tv - 1.f) <= 4.f / (1 << 12)) {
          continue;
        }
      }
      total++;
      if (expect[i] == bitmap[i]) {
        exact++;
        continue;
      }
      for (int shift = 0; shift < 32; shift += 8) {
        const int32_t d = static_cast<int32_t>((expect[i] >> shift) & 0xff) -
                          static_cast<int32_t>((bitmap[i] >> shift) & 0xff);
        ASSERT_LE(d < 0 ? -d : d, 4) << "round " << round << " pixel " << i;
      }
    }
  }
  EXPECT_GT(exact * 100 / total, 40) << "exact " << exact << "/" << total;
}

// Every mode must blend the very words the fetch produced: a kSrc run
// captures the staged path's input, so the fused, staged, HSL, kClear and
// kDst outputs must all equal the real PorterDuffBlend of those words
// against the destination - bit-exactly for the integer coeff engines and
// the scalar HSL loops, within +/-1 per channel for the f32 advanced modes
// (the scalar reference contracts into fma while the intrinsics stay
// uncontracted - final rounding only; see ValidateGradientModes), +/-2 for
// SoftLight's approximate NEON Sqrt. This locks the dispatch wiring, the
// chunked fetch -> blend handoff and the per-pixel-src engines end to end,
// including spans longer than the 512 pixel staging chunk.
TEST(SWAccel, GradientStagedModesBlendOwnFetch) {
  uint32_t state = 0xc2b2ae3du;
  constexpr int32_t kW = 1030;
  constexpr int32_t kH = 5;
  std::vector<BlendMode> modes;
  for (int m = 0; m <= static_cast<int>(BlendMode::kLastMode); m++) {
    modes.push_back(static_cast<BlendMode>(m));
  }

  for (int round = 0; round < 6; round++) {
    // Rounds 0-3: linear/radial; round 4: sweep; round 5: conical.
    TestGradient g = round < 4    ? RandomGradient(state)
                     : round == 4 ? RandomSweep(state)
                                  : RandomConical(state);
    std::vector<float> seg_start, seg_end, colors;
    std::vector<uint32_t> lut;
    const skity::sw_accel::GradientParams p =
        ToParams(g, &seg_start, &seg_end, &colors, &lut);
    ASSERT_NE(nullptr, p.lut);
    const uint8_t cover = round % 2 == 0 ? 255u : 137u;

    // The kSrc fetch runs at full coverage (write-side coverage: partial
    // covers of other modes fall back to the scalar write path), and each
    // mode arm uses full-coverage spans unless it is SrcOver, whose folded
    // fast form is exercised at the partial cover.
    std::vector<Span> spans;
    for (int32_t y = 0; y < kH; y++) {
      spans.push_back(Span{0, y, kW, 255});
    }

    std::vector<uint32_t> fetched(kW * kH);
    ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
        p, BlendMode::kSrc, reinterpret_cast<uint8_t*>(fetched.data()), kW * 4,
        kW, kH, spans.data(), spans.size(), false));

    for (BlendMode mode : modes) {
      const uint8_t mode_cover =
          mode == BlendMode::kSrcOver ? cover : uint8_t{255};
      std::vector<Span> mode_spans;
      for (int32_t y = 0; y < kH; y++) {
        mode_spans.push_back(Span{0, y, kW, mode_cover});
      }
      std::vector<uint32_t> actual(kW * kH);
      for (auto& px : actual) {
        px = RandomColor(state);
      }
      const std::vector<uint32_t> dst = actual;
      ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
          p, mode, reinterpret_cast<uint8_t*>(actual.data()), kW * 4, kW, kH,
          mode_spans.data(), mode_spans.size(), false));
      const int32_t tolerance = mode == BlendMode::kSoftLight ? 2
                                : mode >= BlendMode::kOverlay ? 1
                                                              : 0;
      for (int32_t y = 0; y < kH; y++) {
        for (int32_t x = 0; x < kW; x++) {
          const size_t idx = static_cast<size_t>(y) * kW + x;
          // SrcOver at partial coverage interpolates the blended result
          // with the destination (write-side); every other mode runs at
          // full coverage, where the interpolation is the identity.
          const uint32_t blended = skity::PMColorSwapRB(
              skity::PorterDuffBlend(skity::PMColorSwapRB(fetched[idx]),
                                     skity::PMColorSwapRB(dst[idx]), mode));
          // ApplyCoverage is channelwise, so the blended memory word and the
          // destination word can go in directly (both in memory layout);
          // the result stays in memory layout.
          const uint32_t want =
              mode == BlendMode::kSrcOver && mode_cover != 255
                  ? skity::ApplyCoverage(blended, dst[idx], mode_cover)
                  : blended;
          const uint32_t got = actual[idx];
          if (tolerance == 0) {
            ASSERT_EQ(want, got) << "round " << round << " mode "
                                 << static_cast<int>(mode) << " pixel " << idx;
          } else {
            for (int shift = 0; shift < 32; shift += 8) {
              const int32_t d = static_cast<int32_t>((got >> shift) & 0xff) -
                                static_cast<int32_t>((want >> shift) & 0xff);
              ASSERT_LE(d < 0 ? -d : d, tolerance)
                  << "round " << round << " mode " << static_cast<int>(mode)
                  << " pixel " << idx << " shift " << shift;
            }
          }
        }
      }
    }
  }
}

TEST(SWAccel, SupportsGradientModeCoversEveryMode) {
  // The staged path completes the table: every BlendMode value is served.
  for (int m = 0; m <= static_cast<int>(BlendMode::kLastMode); m++) {
    EXPECT_TRUE(
        skity::sw_accel::SupportsGradientMode(static_cast<BlendMode>(m)));
  }
}

namespace {

// A scene exercising every accelerated gradient configuration plus a sweep
// (which must fall back to the legacy brush).
void DrawGradientScene(skity::Canvas* canvas) {
  const skity::Vec4 lin_colors[] = {
      skity::Vec4{0.f, 1.f, 1.f, 0.f},
      skity::Vec4{0.f, 0.f, 1.f, 0.6f},
      skity::Vec4{1.f, 0.f, 0.f, 1.f},
  };
  const float lin_offsets[] = {0.15f, 0.55f, 0.9f};
  skity::Point pts[] = {{8.f, 8.f, 0.f, 1.f}, {70.f, 50.f, 0.f, 1.f}};

  skity::Paint paint;
  paint.SetAntiAlias(true);
  auto lin = skity::Shader::MakeLinear(pts, lin_colors, lin_offsets, 3,
                                       skity::TileMode::kMirror, 0);
  paint.SetShader(lin);
  canvas->DrawRect(skity::Rect::MakeXYWH(4, 4, 80, 60), paint);

  canvas->Save();
  canvas->Rotate(20.f, 40.f, 30.f);
  paint.SetShader(skity::Shader::MakeLinear(pts, lin_colors, nullptr, 3,
                                            skity::TileMode::kRepeat, 0));
  canvas->DrawRect(skity::Rect::MakeXYWH(10, 10, 70, 40), paint);
  canvas->Restore();

  // Third-stop configuration and decal tile.
  const skity::Vec4 hard_colors[] = {
      skity::Vec4{0.1f, 0.9f, 0.3f, 1.f},
      skity::Vec4{0.9f, 0.9f, 0.1f, 0.8f},
      skity::Vec4{0.2f, 0.2f, 0.9f, 1.f},
  };
  const float hard_offsets[] = {0.35f, 0.6f, 0.9f};
  paint.SetShader(skity::Shader::MakeLinear(pts, hard_colors, hard_offsets, 3,
                                            skity::TileMode::kDecal, 0));
  canvas->DrawCircle(40, 30, 24, paint);

  // Radial (uniform stops, no offsets).
  const skity::Vec4 rad_colors[] = {
      skity::Vec4{1.f, 1.f, 1.f, 1.f},
      skity::Vec4{0.f, 0.f, 0.f, 0.5f},
  };
  skity::Point center{60.f, 55.f, 0.f, 1.f};
  paint.SetShader(
      skity::Shader::MakeRadial(center, 30.f, rad_colors, nullptr, 2));
  canvas->DrawRect(skity::Rect::MakeXYWH(30, 30, 60, 40), paint);

  // Sweep (vector Atan2 on the accel arm) and a two-point conical (the
  // Skia design-doc quadratic); both ride the LUT kernels now.
  const skity::Vec4 sweep_colors[] = {
      skity::Vec4{1.f, 0.f, 0.f, 1.f},
      skity::Vec4{0.f, 1.f, 0.f, 1.f},
  };
  paint.SetShader(skity::Shader::MakeSweep(center.x, center.y, 0.f, 360.f,
                                           sweep_colors, nullptr, 2));
  canvas->DrawRect(skity::Rect::MakeXYWH(0, 50, 40, 22), paint);

  const skity::Vec4 con_colors[] = {
      skity::Vec4{0.9f, 0.2f, 0.1f, 1.f},
      skity::Vec4{0.1f, 0.2f, 0.9f, 1.f},
  };
  paint.SetShader(skity::Shader::MakeTwoPointConical(
      skity::Point{10.f, 55.f, 0.f, 1.f}, 4.f,
      skity::Point{30.f, 62.f, 0.f, 1.f}, 18.f, con_colors, nullptr, 2,
      skity::TileMode::kClamp, 0));
  canvas->DrawRect(skity::Rect::MakeXYWH(52, 50, 40, 22), paint);
}

}  // namespace

// End-to-end: the same scene drawn with the accelerator off and on must
// match within the composed tolerance. The off arm renders the gradients
// through the scalar fallback brushes, so the only remaining difference
// source is the LUT interpolation, about 2 per channel; horizontal blending
// is scalar on every architecture (the legacy NEON run blender, which
// differed from the scalar formula by +/-1, was removed with M2-0).
// The test also asserts the switch actually reaches the renderer: if the
// toggle were again confined to a static mirror that the renderer never
// reads (the M1 defect), both arms would be pixel-identical and the
// differing-pixel assertion below would fail.
// Cache semantics of AcquireGradientLUT: the key covers the stop table and
// tile mode but not the transform (animated gradients hit), and round-robin
// eviction under more gradients than cache slots never returns a mismatched
// table.
TEST(SWAccel, GradientLUTCacheKeysOnStopTableOnly) {
  uint32_t state = 0x1234567u;
  constexpr int32_t kW = 24;
  constexpr int32_t kH = 4;
  std::vector<uint32_t> bitmap(kW * kH);
  std::vector<Span> spans;
  for (int32_t y = 0; y < kH; y++) {
    spans.push_back(Span{0, y, kW, 255});
  }

  // Same stop table under two transforms must return the same cached entry.
  TestGradient ga = RandomGradient(state);
  ga.type = 0;
  TestGradient gb = ga;
  gb.m[0] = ga.m[0] * 3.f;
  gb.m[1] = -ga.m[1] + 0.05f;
  gb.m[2] = ga.m[2] + 0.4f;

  std::vector<float> ss, se, co;
  std::vector<uint32_t> fresh_lut;
  auto params_of = [&](const TestGradient& g, bool cached) {
    // ToParams builds a fresh LUT into fresh_lut; for the cached variant the
    // pointer comes from AcquireGradientLUT instead.
    skity::sw_accel::GradientParams p = ToParams(g, &ss, &se, &co, &fresh_lut);
    if (cached) {
      p.lut = skity::sw_accel::AcquireGradientLUT(p);
    }
    return p;
  };

  const skity::sw_accel::GradientParams pa = params_of(ga, true);
  const skity::sw_accel::GradientParams pb = params_of(gb, true);
  ASSERT_NE(nullptr, pa.lut);
  ASSERT_NE(nullptr, pb.lut);
  // Same stop table -> one cache entry, and its content matches a fresh
  // build bit-exactly.
  EXPECT_EQ(pa.lut, pb.lut);
  EXPECT_EQ(0, memcmp(pa.lut, fresh_lut.data(), 512 * sizeof(uint32_t)));

  // Fill with the cached entry and compare against the scalar reference.
  for (const TestGradient* g : {&ga, &gb}) {
    const skity::sw_accel::GradientParams p = params_of(*g, true);
    ASSERT_NE(nullptr, p.lut);
    for (auto& px : bitmap) {
      px = 0xdeadbeefu;
    }
    ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
        p, BlendMode::kSrc, reinterpret_cast<uint8_t*>(bitmap.data()), kW * 4,
        kW, kH, spans.data(), spans.size(), false));
    for (int32_t y = 0; y < kH; y++) {
      for (int32_t x = 0; x < kW; x++) {
        const uint32_t expect = GradientWordRef(*g, x, y, 255);
        const uint32_t got = bitmap[static_cast<size_t>(y) * kW + x];
        for (int shift = 0; shift < 32; shift += 8) {
          const int32_t d = static_cast<int32_t>((expect >> shift) & 0xff) -
                            static_cast<int32_t>((got >> shift) & 0xff);
          ASSERT_LE(d < 0 ? -d : d, 4) << "x " << x << " y " << y;
        }
      }
    }
  }

  // More distinct gradients than cache slots, drawn round-robin twice: the
  // second pass runs entirely on evicted-and-rebuilt entries; every fill
  // must still match its own reference.
  std::vector<TestGradient> many;
  for (int i = 0; i < 12; i++) {
    TestGradient g = RandomGradient(state);
    g.type = i % 2;
    many.push_back(g);
  }
  for (int round = 0; round < 2; round++) {
    for (const TestGradient& g : many) {
      const skity::sw_accel::GradientParams p = params_of(g, true);
      ASSERT_NE(nullptr, p.lut);
      for (auto& px : bitmap) {
        px = 0xdeadbeefu;
      }
      ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
          p, BlendMode::kSrc, reinterpret_cast<uint8_t*>(bitmap.data()), kW * 4,
          kW, kH, spans.data(), spans.size(), false));
      for (int32_t y = 0; y < kH; y++) {
        for (int32_t x = 0; x < kW; x++) {
          const uint32_t expect = GradientWordRef(g, x, y, 255);
          const uint32_t got = bitmap[static_cast<size_t>(y) * kW + x];
          for (int shift = 0; shift < 32; shift += 8) {
            const int32_t d = static_cast<int32_t>((expect >> shift) & 0xff) -
                              static_cast<int32_t>((got >> shift) & 0xff);
            ASSERT_LE(d < 0 ? -d : d, 4)
                << "round " << round << " x " << x << " y " << y;
          }
        }
      }
    }
  }
}

TEST(SWAccel, GradientCanvasAccelMatchesLegacy) {
  constexpr int32_t kW = 96;
  constexpr int32_t kH = 72;
  const uint32_t background = skity::ColorSetA(skity::Color_GRAY, 255);

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  legacy_canvas->DrawColor(background);
  DrawGradientScene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  accel_canvas->DrawColor(background);
  DrawGradientScene(accel_canvas.get());

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  int64_t exact = 0;
  int64_t differing = 0;
  int64_t legacy_gradient_pixels = 0;
  for (size_t i = 0; i < static_cast<size_t>(kW) * kH; i++) {
    // The off arm must paint the gradients through the scalar fallback.
    // A broken fallback (e.g. falling into the transparent unsupported-type
    // base) would leave the flat gray background here.
    if (lp[i] != background) {
      legacy_gradient_pixels++;
    }
    if (lp[i] == ap[i]) {
      exact++;
      continue;
    }
    differing++;
    for (int shift = 0; shift < 32; shift += 8) {
      const int32_t d = static_cast<int32_t>((lp[i] >> shift) & 0xff) -
                        static_cast<int32_t>((ap[i] >> shift) & 0xff);
      ASSERT_LE(d < 0 ? -d : d, 4) << "pixel " << i << " shift " << shift;
    }
  }
  // Sweep and conical ride the LUT kernels on the accel arm now; the arms
  // differ only where the LUT rounding (and sweep's vector Atan2) leaves
  // the scalar chain.
  EXPECT_GT(exact * 100 / (static_cast<int64_t>(kW) * kH), 80);
  // Non-no-op guard for the runtime switch: the LUT fetch and the scalar
  // chain round differently on real gradient interiors, so the arms must
  // differ somewhere. Pixel-identical arms mean the toggle never reached
  // the renderer (the two-mirror defect this test exists to catch).
  EXPECT_GT(differing, 0) << "accel and legacy arms are pixel-identical; "
                             "the runtime switch did not reach the renderer";
  EXPECT_GT(legacy_gradient_pixels, static_cast<int64_t>(kW) * kH / 4)
      << "the scalar gradient fallback did not paint";
}

namespace {

// Advanced-blend gradient draws: every mode here rides the staged path on
// the accel arm (the fused modes are covered by DrawGradientScene). Modes
// with divisions (ColorDodge/ColorBurn) and the sqrt-approximated SoftLight
// stay out of this +/-4 canvas comparison - their branch thresholds could
// flip on the LUT's rounding headroom; GradientStagedModesBlendOwnFetch
// covers them bit-exactly instead.
void DrawGradientAdvancedScene(skity::Canvas* canvas) {
  skity::Point pts[] = {{4.f, 4.f, 0.f, 1.f}, {74.f, 52.f, 0.f, 1.f}};
  const skity::Vec4 colors[] = {
      skity::Vec4{0.9f, 0.1f, 0.2f, 1.f},
      skity::Vec4{0.1f, 0.8f, 0.3f, 0.7f},
      skity::Vec4{0.2f, 0.3f, 0.9f, 1.f},
  };
  const skity::BlendMode modes[] = {
      skity::BlendMode::kMultiply,   skity::BlendMode::kScreen,
      skity::BlendMode::kOverlay,    skity::BlendMode::kDarken,
      skity::BlendMode::kDifference, skity::BlendMode::kPlus,
  };
  skity::Paint paint;
  paint.SetAntiAlias(true);
  for (int row = 0; row < 3; row++) {
    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
      paint.SetBlendMode(modes[m]);
      paint.SetShader(skity::Shader::MakeLinear(pts, colors, nullptr, 3,
                                                skity::TileMode::kClamp, 0));
      canvas->DrawRect(
          skity::Rect::MakeXYWH(4.f + m * 15.f, 4.f + row * 22.f, 18.f, 20.f),
          paint);
    }
  }
}

}  // namespace

// End-to-end staged path: gradient draws under advanced blend modes go
// through the fetch -> dense row -> variable-src engine handoff on the accel
// arm and through the scalar brush chain on the legacy arm; the arms must
// agree within the LUT tolerance and must not be pixel-identical.
TEST(SWAccel, GradientAdvancedModesAccelMatchesLegacy) {
  constexpr int32_t kW = 96;
  constexpr int32_t kH = 72;
  const uint32_t background = skity::ColorSetA(skity::Color_GRAY, 255);

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  legacy_canvas->DrawColor(background);
  DrawGradientAdvancedScene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  accel_canvas->DrawColor(background);
  DrawGradientAdvancedScene(accel_canvas.get());

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  int64_t differing = 0;
  int64_t painted = 0;
  for (size_t i = 0; i < static_cast<size_t>(kW) * kH; i++) {
    if (lp[i] != background) {
      painted++;
    }
    if (lp[i] == ap[i]) {
      continue;
    }
    differing++;
    for (int shift = 0; shift < 32; shift += 8) {
      const int32_t d = static_cast<int32_t>((lp[i] >> shift) & 0xff) -
                        static_cast<int32_t>((ap[i] >> shift) & 0xff);
      ASSERT_LE(d < 0 ? -d : d, 4) << "pixel " << i << " shift " << shift;
    }
  }
  EXPECT_GT(painted, static_cast<int64_t>(kW) * kH / 4)
      << "the scalar gradient fallback did not paint";
  EXPECT_GT(differing, 0) << "accel and legacy arms are pixel-identical; "
                             "the staged path was never taken";
}

// ---------------------------------------------------------------------------
// Image spans
// ---------------------------------------------------------------------------

// Reference through the REAL legacy chain: BitmapSampler::GetColor (the same
// scalar sampler PixmapBrush::CalculateColor calls) + the premul and coverage
// folds + the real PorterDuffBlend. Returns the PMColor word (0xAARRGGBB).
uint32_t ImagePixelRef(skity::Bitmap* texture, const float m[6],
                       skity::TileMode x_tile, skity::TileMode y_tile,
                       skity::FilterMode filter, int32_t x, int32_t y,
                       uint8_t global_alpha, uint8_t cover) {
  skity::SamplingOptions options{filter, skity::MipmapMode::kNone};
  skity::BitmapSampler sampler(*texture, options, x_tile, y_tile);
  const float fx = x + 0.5f;
  const float fy = y + 0.5f;
  const skity::Vec2 uv{(fx * m[0] + fy * m[1]) + m[2],
                       (fx * m[3] + fy * m[4]) + m[5]};
  skity::Color color = sampler.GetColor(uv);
  if (texture->GetAlphaType() == skity::AlphaType::kUnpremul_AlphaType) {
    color = skity::ColorToPMColor(color);
  }
  // The scalar brush folds only the paint alpha at the color level; the
  // span cover is the write-side coverage (ImageBlendRef interpolates with
  // the destination).
  (void)cover;
  if (global_alpha != 255) {
    color = skity::PMColorMul(
        color, skity::ColorSetARGB(global_alpha, global_alpha, global_alpha,
                                   global_alpha));
  }
  return color;
}

// The reference blend: the color arrives with the paint alpha folded; the
// real PorterDuffBlend runs at full coverage and the span cover interpolates
// the result with the destination (write-side chain).
uint32_t ImageBlendRef(skity::BlendMode mode, uint32_t src_pm, uint32_t dst_mem,
                       uint8_t cover) {
  return skity::PMColorSwapRB(skity::ApplyCoverage(
      skity::PorterDuffBlend(src_pm, skity::PMColorSwapRB(dst_mem), mode),
      skity::PMColorSwapRB(dst_mem), cover));
}

skity::sw_accel::ImageParams MakeImageParams(
    skity::Bitmap* texture, const float m[6], skity::TileMode x_tile,
    skity::TileMode y_tile, skity::FilterMode filter, uint8_t global_alpha) {
  skity::sw_accel::ImageParams p{};
  p.texels = texture->GetPixelAddr();
  p.tex_row_bytes = texture->RowBytes();
  p.tex_width = static_cast<int32_t>(texture->Width());
  p.tex_height = static_cast<int32_t>(texture->Height());
  p.m00 = m[0];
  p.m01 = m[1];
  p.m02 = m[2];
  p.m10 = m[3];
  p.m11 = m[4];
  p.m12 = m[5];
  p.x_tile_mode = static_cast<int32_t>(x_tile);
  p.y_tile_mode = static_cast<int32_t>(y_tile);
  p.bilinear = filter == skity::FilterMode::kLinear;
  p.src_premul = texture->GetAlphaType() == skity::AlphaType::kPremul_AlphaType;
  p.global_alpha = global_alpha;
  return p;
}

TEST(SWAccel, ImageSpansMatchLegacySamplerChain) {
  // Two 12x9 textures - a premul one with alpha edges (including zero) and
  // an unpremul one with arbitrary bytes - across both filters, every
  // tile-mode pair, two transforms, both supported blend modes and two
  // global alphas. The reference runs the actual scalar chain
  // (BitmapSampler + PorterDuffBlend), so the SIMD kernels must agree to
  // the bit, including the MulDiv255Round coverage/global-alpha fold.
  skity::Bitmap premul_tex(12, 9, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap unpremul_tex(12, 9, skity::AlphaType::kUnpremul_AlphaType);
  uint32_t state = 0x1234567u;
  for (uint32_t y = 0; y < 9; y++) {
    for (uint32_t x = 0; x < 12; x++) {
      const uint32_t hash = NextRandom(state);
      const uint32_t alpha = ((x * 7 + y * 5) % 8) * 36;
      premul_tex.SetPixel(x, y,
                          skity::ColorSetARGB(alpha, hash % (alpha + 1),
                                              (hash >> 8) % (alpha + 1),
                                              (hash >> 16) % (alpha + 1)));
      unpremul_tex.SetPixel(
          x, y,
          skity::ColorSetARGB((hash >> 24) % 256, hash % 256, (hash >> 8) % 256,
                              (hash >> 16) % 256));
    }
  }

  const skity::TileMode tiles[] = {
      skity::TileMode::kClamp, skity::TileMode::kRepeat,
      skity::TileMode::kMirror, skity::TileMode::kDecal};
  const skity::FilterMode filters[] = {skity::FilterMode::kNearest,
                                       skity::FilterMode::kLinear};
  const float matrices[2][6] = {
      {0.08f, 0.004f, -0.1f, 0.11f, 0.006f, -0.25f},
      {0.9f, -0.35f, 0.15f, 0.4f, 0.85f, -0.4f},
  };
  const std::vector<Span> spans = RandomSpans(state);

  for (skity::Bitmap* tex : {&premul_tex, &unpremul_tex}) {
    for (skity::FilterMode filter : filters) {
      for (int t = 0; t < 4; t++) {
        for (const auto& m : matrices) {
          for (uint8_t global_alpha : {255, 128}) {
            for (skity::BlendMode mode :
                 {skity::BlendMode::kSrc, skity::BlendMode::kSrcOver}) {
              const auto params = MakeImageParams(
                  tex, m, tiles[t], tiles[(t + 1) % 4], filter, global_alpha);
              // Write-side coverage: partial-coverage spans of kSrc blend on
              // the scalar path, so the accel arm only serves kSrc at full
              // span coverage (the fold is then the identity).
              std::vector<Span> mode_spans = spans;
              if (mode == skity::BlendMode::kSrc) {
                for (Span& sp : mode_spans) {
                  sp.cover = 255;
                }
              }
              const std::vector<Span>& spans = mode_spans;
              std::vector<uint32_t> expect(kWidth * kHeight);
              for (auto& px : expect) {
                px = RandomColor(state);
              }
              std::vector<uint32_t> actual = expect;

              for (const Span& span : spans) {
                int32_t x = span.x;
                int32_t y = span.y;
                int32_t len = span.len;
                if (y < 0 || y >= kHeight || x >= kWidth || len <= 0) {
                  continue;
                }
                if (x < 0) {
                  len += x;
                  x = 0;
                }
                if (x + len > kWidth) {
                  len = kWidth - x;
                }
                if (len <= 0) {
                  continue;
                }
                for (int32_t i = 0; i < len; i++) {
                  const size_t idx = static_cast<size_t>(y) * kWidth + x + i;
                  expect[idx] = ImageBlendRef(
                      mode,
                      ImagePixelRef(tex, m, tiles[t], tiles[(t + 1) % 4],
                                    filter, x + i, y, global_alpha,
                                    static_cast<uint8_t>(span.cover)),
                      expect[idx], static_cast<uint8_t>(span.cover));
                }
              }

              ASSERT_TRUE(skity::sw_accel::FillImageSpans(
                  params, mode, reinterpret_cast<uint8_t*>(actual.data()),
                  kWidth * 4, kWidth, kHeight, spans.data(), spans.size()));
              for (size_t i = 0; i < expect.size(); i++) {
                ASSERT_EQ(expect[i], actual[i])
                    << "tex " << (tex == &premul_tex ? "premul" : "unpremul")
                    << " filter " << static_cast<int>(filter) << " tile " << t
                    << " mode " << static_cast<int>(mode) << " ga "
                    << static_cast<int>(global_alpha) << " pixel " << i;
              }
            }
          }
        }
      }
    }
  }
}

void DrawImageScene(skity::Canvas* canvas) {
  // Every draw exercises a different gate: premul nearest/linear and an
  // unpremul texture through the accelerator, tile-mode shader rects, a
  // non-sRGB-tagged texture and a cubic sample through the scalar sampler,
  // and a translucent paint folding span coverage with global alpha. The
  // scene must render identically with the accelerator on and off.
  skity::Bitmap tex_a(8, 8, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap tex_b(8, 8, skity::AlphaType::kUnpremul_AlphaType);
  const skity::Color blocks[] = {skity::Color_RED, skity::Color_GREEN,
                                 skity::Color_BLUE, skity::Color_YELLOW};
  for (uint32_t y = 0; y < 8; y++) {
    for (uint32_t x = 0; x < 8; x++) {
      tex_a.SetPixel(x, y, blocks[(y / 4) * 2 + x / 4]);
      const bool red = ((x / 2) + (y / 2)) % 2 == 0;
      tex_b.SetPixel(x, y, red ? skity::Color_RED : skity::Color_BLUE);
    }
  }
  skity::Bitmap tex_c(4, 4, skity::AlphaType::kPremul_AlphaType);
  ASSERT_TRUE(tex_c.GetPixmap()->SetColorInfo(skity::kPremul_AlphaType,
                                              skity::ColorType::kRGBA,
                                              skity::ColorSpace::SRGBLinear()));
  for (uint32_t y = 0; y < 4; y++) {
    for (uint32_t x = 0; x < 4; x++) {
      tex_c.SetPixel(x, y, skity::ColorSetARGB(255, 64, 64, 64));
    }
  }
  auto image_a = skity::Image::MakeImage(tex_a.GetPixmap());
  auto image_b = skity::Image::MakeImage(tex_b.GetPixmap());
  auto image_c = skity::Image::MakeImage(tex_c.GetPixmap());

  skity::Paint paint;
  paint.SetColor(skity::Color_WHITE);
  canvas->DrawPaint(paint);

  const skity::SamplingOptions linear{skity::FilterMode::kLinear,
                                      skity::MipmapMode::kNone};
  const skity::SamplingOptions nearest{skity::FilterMode::kNearest,
                                       skity::MipmapMode::kNone};
  skity::SamplingOptions cubic{};
  cubic.cubic = skity::CubicResampler{0.f, 0.5f};

  canvas->DrawImageRect(image_a, skity::Rect::MakeWH(8.f, 8.f),
                        skity::Rect::MakeXYWH(2.f, 2.f, 44.f, 40.f), linear);
  canvas->DrawImageRect(image_b, skity::Rect::MakeWH(8.f, 8.f),
                        skity::Rect::MakeXYWH(50.f, 2.f, 40.f, 24.f), nearest);

  paint.SetShader(skity::Shader::MakeShader(
      image_a, nearest, skity::TileMode::kRepeat, skity::TileMode::kMirror));
  canvas->DrawRect(skity::Rect::MakeXYWH(2.f, 44.f, 30.f, 24.f), paint);
  paint.SetShader(skity::Shader::MakeShader(
      image_a, linear, skity::TileMode::kDecal, skity::TileMode::kClamp));
  canvas->DrawRect(skity::Rect::MakeXYWH(34.f, 44.f, 30.f, 24.f), paint);
  paint.SetShader(nullptr);

  canvas->DrawImageRect(image_c, skity::Rect::MakeWH(4.f, 4.f),
                        skity::Rect::MakeXYWH(66.f, 48.f, 26.f, 20.f), linear);

  paint.SetAlphaF(0.5f);
  canvas->DrawImageRect(image_b, skity::Rect::MakeWH(8.f, 8.f),
                        skity::Rect::MakeXYWH(20.f, 10.f, 16.f, 16.f), nearest);
  paint.SetAlphaF(1.f);

  canvas->DrawImageRect(image_a, skity::Rect::MakeWH(8.f, 8.f),
                        skity::Rect::MakeXYWH(50.f, 28.f, 40.f, 18.f), cubic);
}

TEST(SWAccel, ImageCanvasAccelMatchesLegacy) {
  constexpr int32_t kW = 96;
  constexpr int32_t kH = 72;

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  DrawImageScene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  DrawImageScene(accel_canvas.get());

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  for (size_t i = 0; i < static_cast<size_t>(kW) * kH; i++) {
    ASSERT_EQ(lp[i], ap[i])
        << "pixel " << i << " (x " << (i % kW) << ", y " << (i / kW) << ")"
        << std::hex << ": legacy " << lp[i] << " accel " << ap[i];
  }
}

// The mipmap nearest-level pick rides the accelerated image path unchanged:
// the resolved level swaps texels/dims before the params are built (uv is
// level-independent), so both arms must agree to the bit at any minify
// factor. 4x shrinks the 64px checker two levels down.
TEST(SWAccel, MipmapNearestCanvasAccelMatchesLegacy) {
  constexpr int32_t kSrc = 64;
  constexpr int32_t kDst = 16;
  skity::Bitmap checker(kSrc, kSrc, skity::AlphaType::kPremul_AlphaType);
  for (int32_t y = 0; y < kSrc; y++) {
    for (int32_t x = 0; x < kSrc; x++) {
      const bool red = ((x / 2) + (y / 2)) % 2 == 0;
      checker.SetPixel(x, y, red ? skity::Color_RED : skity::Color_BLUE);
    }
  }
  const skity::SamplingOptions sampling{skity::FilterMode::kLinear,
                                        skity::MipmapMode::kNearest};
  const auto image = skity::Image::MakeMipmappedImage(checker.GetPixmap());
  ASSERT_TRUE(image->IsMipmapped());

  auto draw_scene = [&](skity::Canvas* canvas) {
    canvas->DrawImage(image, skity::Rect::MakeWH(kDst, kDst), sampling,
                      nullptr);
    // A second panel at 8x minify (three levels down) exercises another pick.
    canvas->DrawImage(image, skity::Rect::MakeXYWH(kDst, 0, kDst / 2, kDst / 2),
                      sampling, nullptr);
  };

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kDst * 2, kDst * 2, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  draw_scene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kDst * 2, kDst * 2, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  draw_scene(accel_canvas.get());

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  for (size_t i = 0; i < static_cast<size_t>(kDst * 2) * (kDst * 2); i++) {
    ASSERT_EQ(lp[i], ap[i]) << "pixel " << i << " (x " << (i % (kDst * 2))
                            << ", y " << (i / (kDst * 2)) << ")" << std::hex
                            << ": legacy " << lp[i] << " accel " << ap[i];
  }
}

// The 2x2 box level generator behind the mip chain, through the public
// entry: byte-exact against the scalar BuildNextLevel math (the mirror in
// sw_mipmap_chain.cc) across even/odd edges, the degenerate one-texel chain
// tails, padded row strides, and a three-level chain whose middle level is
// odd (the entry consumes its own output like BuildChain).
static void ReferenceMipBoxLevel(const uint8_t* src, size_t src_row,
                                 uint32_t src_w, uint32_t src_h, uint8_t* dst,
                                 size_t dst_row, uint32_t dst_w,
                                 uint32_t dst_h) {
  for (uint32_t y = 0; y < dst_h; y++) {
    const uint32_t y0 = y * 2;
    const uint32_t y1 = std::min(y0 + 1, src_h - 1);
    const uint8_t* row_a = src + static_cast<size_t>(y0) * src_row;
    const uint8_t* row_b = src + static_cast<size_t>(y1) * src_row;
    uint8_t* out = dst + static_cast<size_t>(y) * dst_row;
    for (uint32_t x = 0; x < dst_w; x++) {
      const uint32_t x0 = x * 2;
      const uint32_t x1 = std::min(x0 + 1, src_w - 1);
      for (uint32_t c = 0; c < 4; c++) {
        const uint32_t sum = row_a[static_cast<size_t>(x0) * 4 + c] +
                             row_a[static_cast<size_t>(x1) * 4 + c] +
                             row_b[static_cast<size_t>(x0) * 4 + c] +
                             row_b[static_cast<size_t>(x1) * 4 + c];
        out[x * 4 + c] = static_cast<uint8_t>((sum + 2) >> 2);
      }
    }
  }
}

TEST(SWAccel, MipBoxLevelMatchesScalar) {
  ASSERT_TRUE(skity::sw_accel::Validate());
  struct Shape {
    uint32_t w, h;
    size_t pad;
  };
  const Shape shapes[] = {{16, 16, 0}, {33, 17, 0}, {5, 3, 0},  {1, 7, 0},
                          {7, 1, 0},   {64, 32, 7}, {66, 34, 3}};
  uint32_t state = 0x51ed270bu;
  for (const auto& s : shapes) {
    const size_t src_row = static_cast<size_t>(s.w) * 4 + s.pad;
    const uint32_t dst_w = std::max(1u, s.w / 2);
    const uint32_t dst_h = std::max(1u, s.h / 2);
    const size_t dst_row = static_cast<size_t>(dst_w) * 4 + s.pad;
    std::vector<uint8_t> src(src_row * s.h);
    for (auto& b : src) {
      b = static_cast<uint8_t>(NextRandom(state) & 0xff);
    }
    // Same fill on both sides so the untouched padded tail compares equal.
    std::vector<uint8_t> expect(dst_row * dst_h, 0xcc);
    std::vector<uint8_t> actual(dst_row * dst_h, 0xcc);
    ReferenceMipBoxLevel(src.data(), src_row, s.w, s.h, expect.data(), dst_row,
                         dst_w, dst_h);
    ASSERT_TRUE(skity::sw_accel::MipmapBoxLevel(
        src.data(), src_row, s.w, s.h, actual.data(), dst_row, dst_w, dst_h))
        << s.w << "x" << s.h << " pad " << s.pad;
    ASSERT_EQ(0, memcmp(expect.data(), actual.data(), dst_row * dst_h))
        << s.w << "x" << s.h << " pad " << s.pad;
  }

  // Three levels through the entry: 66x34 -> 33x17 (odd!) -> 16x8.
  uint32_t w = 66;
  uint32_t h = 34;
  size_t src_row = static_cast<size_t>(w) * 4;
  std::vector<uint8_t> src(src_row * h);
  for (auto& b : src) {
    b = static_cast<uint8_t>(NextRandom(state) & 0xff);
  }
  std::vector<uint8_t> reference_chain = src;
  for (int level = 0; level < 2; level++) {
    const uint32_t nw = std::max(1u, w / 2);
    const uint32_t nh = std::max(1u, h / 2);
    const size_t nrow = static_cast<size_t>(nw) * 4;
    std::vector<uint8_t> out(nrow * nh, 0xcc);
    std::vector<uint8_t> ref(nrow * nh, 0xcc);
    ReferenceMipBoxLevel(src.data(), src_row, w, h, ref.data(), nrow, nw, nh);
    ASSERT_TRUE(skity::sw_accel::MipmapBoxLevel(src.data(), src_row, w, h,
                                                out.data(), nrow, nw, nh))
        << "chain level " << level;
    ASSERT_EQ(0, memcmp(out.data(), ref.data(), nrow * nh))
        << "chain level " << level;
    src = out;
    reference_chain = ref;
    w = nw;
    h = nh;
    src_row = nrow;
  }
}

// The trilinear pair rides the accelerated fetch: both levels sample the
// same uv, quantize independently, and the words blend inside the kernel
// with PMColorWeightedSum's joint rounding - bit-exact with CalculateColor's
// scalar tail. 25/64 is a non-integer minify so the fraction is live; the
// second panel at 8x picks a deeper pair.
TEST(SWAccel, MipmapTrilinearCanvasAccelMatchesLegacy) {
  constexpr int32_t kSrc = 64;
  constexpr int32_t kDst = 25;
  skity::Bitmap checker(kSrc, kSrc, skity::AlphaType::kPremul_AlphaType);
  for (int32_t y = 0; y < kSrc; y++) {
    for (int32_t x = 0; x < kSrc; x++) {
      const bool red = ((x / 2) + (y / 2)) % 2 == 0;
      checker.SetPixel(x, y, red ? skity::Color_RED : skity::Color_BLUE);
    }
  }
  const skity::SamplingOptions sampling{skity::FilterMode::kLinear,
                                        skity::MipmapMode::kLinear};
  const auto image = skity::Image::MakeMipmappedImage(checker.GetPixmap());
  ASSERT_TRUE(image->IsMipmapped());

  auto draw_scene = [&](skity::Canvas* canvas) {
    canvas->DrawImage(image, skity::Rect::MakeWH(kDst, kDst), sampling,
                      nullptr);
    canvas->DrawImage(image, skity::Rect::MakeXYWH(kDst, 0, kDst / 2, kDst / 2),
                      sampling, nullptr);
  };

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kDst * 2, kDst, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  draw_scene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kDst * 2, kDst, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  draw_scene(accel_canvas.get());

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  for (size_t i = 0; i < static_cast<size_t>(kDst * 2) * kDst; i++) {
    ASSERT_EQ(lp[i], ap[i]) << "pixel " << i << " (x " << (i % (kDst * 2))
                            << ", y " << (i / (kDst * 2)) << ")" << std::hex
                            << ": legacy " << lp[i] << " accel " << ap[i];
  }
}

// ---------------------------------------------------------------------------
// Glyph masks
// ---------------------------------------------------------------------------

// The mask kernels must agree to the bit with BlendGlyphMaskRect - the same
// scalar chain the canvas falls back to (MulDiv255Round coverage/global-alpha
// fold, AlphaMulQ into the color with the full-coverage lanes skipped, real
// PorterDuffBlend).
TEST(SWAccel, MaskRectMatchesScalarChain) {
  constexpr int32_t kMaskW = 37;  // spans the vector and the scalar tail
  constexpr int32_t kMaskH = 9;
  std::vector<uint8_t> mask(kMaskW * kMaskH);
  uint32_t state = 0x9e3779b9u;
  for (auto& value : mask) {
    // Coverage edges: full, empty, and the truncation-sensitive middles.
    static const uint8_t kEdges[] = {0, 1, 64, 128, 200, 254, 255};
    value = kEdges[(NextRandom(state)) % 7];
  }

  for (skity::BlendMode mode :
       {skity::BlendMode::kSrc, skity::BlendMode::kSrcOver}) {
    // Write-side coverage: partial mask bytes of non-SrcOver modes blend on
    // the scalar path (BlendGlyphMaskRect IS the scalar path here), so the
    // accel arm only serves kSrc with a full mask.
    std::vector<uint8_t> mode_mask = mask;
    if (mode == skity::BlendMode::kSrc) {
      std::fill(mode_mask.begin(), mode_mask.end(), uint8_t{255});
    }
    for (uint8_t global_alpha : {255, 128, 1}) {
      std::vector<uint32_t> expect(kMaskW * kMaskH);
      for (auto& px : expect) {
        px = RandomColor(state);
      }
      std::vector<uint32_t> actual = expect;
      skity::BlendGlyphMaskRect(mode_mask.data(), kMaskW, 0, 0, kMaskW, kMaskH,
                                reinterpret_cast<uint8_t*>(expect.data()),
                                kMaskW * 4, kMaskW, kMaskH, 0xff204060u,
                                global_alpha, mode);
      ASSERT_TRUE(skity::sw_accel::BlendMaskRect(
          mode, 0xff204060u, global_alpha,
          reinterpret_cast<uint8_t*>(actual.data()), kMaskW * 4, kMaskW, kMaskH,
          0, 0, mode_mask.data(), kMaskW, kMaskW, kMaskH, false));
      for (size_t i = 0; i < expect.size(); i++) {
        ASSERT_EQ(expect[i], actual[i])
            << "mode " << static_cast<int>(mode) << " alpha "
            << static_cast<int>(global_alpha) << " pixel " << i;
      }
    }
  }

  // A rect larger than the destination is clipped to the surface with the
  // mask pointer shifted along, matching the scalar clip.
  std::vector<uint32_t> expect(kWidth * kHeight);
  for (auto& px : expect) {
    px = RandomColor(state);
  }
  std::vector<uint32_t> actual = expect;
  skity::BlendGlyphMaskRect(mask.data(), kMaskW, -4, -2, kMaskW, kMaskH,
                            reinterpret_cast<uint8_t*>(expect.data()),
                            kWidth * 4, kWidth, kHeight, 0xff204060u, 200,
                            skity::BlendMode::kSrcOver);
  ASSERT_TRUE(skity::sw_accel::BlendMaskRect(
      skity::BlendMode::kSrcOver, 0xff204060u, 200,
      reinterpret_cast<uint8_t*>(actual.data()), kWidth * 4, kWidth, kHeight,
      -4, -2, mask.data(), kMaskW, kMaskW, kMaskH, false));
  for (size_t i = 0; i < expect.size(); i++) {
    ASSERT_EQ(expect[i], actual[i]) << "clipped pixel " << i;
  }
}

void DrawTextScene(skity::Canvas* canvas) {
  auto typeface = skity::Typeface::GetDefaultTypeface();
  ASSERT_TRUE(typeface);
  skity::Paint paint;
  paint.SetTypeface(typeface);
  paint.SetTextSize(24.f);
  paint.SetAntiAlias(true);
  paint.SetColor(skity::Color_BLACK);
  auto blob =
      skity::TextBlobBuilder().BuildTextBlob("Hello glyph atlas", paint);
  ASSERT_TRUE(blob);
  // Solid fill through the mask atlas.
  canvas->DrawTextBlob(blob.get(), 4.f, 28.f, paint);
  // Translucent fill: the coverage folds against the paint alpha.
  paint.SetAlphaF(0.5f);
  canvas->DrawTextBlob(blob.get(), 4.f, 56.f, paint);
  paint.SetAlphaF(1.f);

  // Under a run-encoded path clip: the glyph coverage composes with the
  // staged clip row per pixel on both arms.
  skity::Path clip_path;
  clip_path.MoveTo(0.f, 72.f);
  clip_path.QuadTo(64.f, 40.f, 128.f, 72.f);
  clip_path.Close();
  canvas->Save();
  canvas->ClipPath(clip_path, skity::Canvas::ClipOp::kIntersect);
  canvas->DrawTextBlob(blob.get(), 4.f, 70.f, paint);
  canvas->Restore();

  skity::Path hole;
  hole.AddRect(skity::Rect::MakeXYWH(60.f, 0.f, 24.f, 72.f));
  canvas->Save();
  canvas->ClipPath(hole, skity::Canvas::ClipOp::kDifference);
  canvas->DrawTextBlob(blob.get(), 4.f, 100.f, paint);
  canvas->Restore();
}

// Canvas-level A/B: the same text scene with the SIMD mask blend on and off
// must be pixel-identical (both arms take the glyph atlas; only the blend
// kernel differs). The glyph atlas is process-wide, so both arms share the
// cached masks.
TEST(SWAccel, TextCanvasAccelMatchesLegacy) {
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface == nullptr) {
    GTEST_SKIP() << "no default typeface on this host";
  }
  constexpr int32_t kW = 128;
  constexpr int32_t kH = 72;

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  legacy_canvas->DrawColor(skity::ColorSetARGB(255, 240, 240, 240));
  DrawTextScene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  accel_canvas->DrawColor(skity::ColorSetARGB(255, 240, 240, 240));
  DrawTextScene(accel_canvas.get());

  // Anti-degenerate: the atlas must have actually served the glyphs (a
  // broken eligibility gate would silently run both arms through the path
  // pipeline and the test would still pass).
  auto typeface_ptr = typeface;
  skity::Font font(typeface_ptr, 24.f);
  const skity::GlyphID glyph = typeface_ptr->UnicharToGlyph('H');
  const auto desc =
      skity::ScalerContextDesc::MakeCanonicalized(font, skity::Paint());
  const auto cached = skity::SWGlyphAtlas::GetInstance()->GetGlyphMask(
      font, skity::Paint(), desc, skity::PackedGlyphID(glyph));
  ASSERT_TRUE(cached.IsReady()) << "the glyph atlas did not serve the scene";

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  int64_t differing = 0;
  for (size_t i = 0; i < static_cast<size_t>(kW) * kH; i++) {
    if (lp[i] != ap[i]) {
      differing++;
      ASSERT_EQ(lp[i], ap[i])
          << "pixel " << i << " (x " << (i % kW) << ", y " << (i / kW) << ")"
          << std::hex << ": legacy " << lp[i] << " accel " << ap[i];
    }
  }
  (void)differing;
}

namespace {

// Text filled with a linear / radial gradient shader: the accel arm rides
// the glyph mask path with a GlyphShaderPlan (per-pixel LUT colors under
// the mask coverage, color-filtered run included), the off arm renders the
// same paint through the legacy path pipeline.
void DrawGradientTextScene(skity::Canvas* canvas) {
  auto typeface = skity::Typeface::GetDefaultTypeface();
  ASSERT_TRUE(typeface);
  skity::Paint paint;
  paint.SetTypeface(typeface);
  paint.SetTextSize(24.f);
  paint.SetAntiAlias(true);
  auto blob =
      skity::TextBlobBuilder().BuildTextBlob("Gradient glyphs 123", paint);
  ASSERT_TRUE(blob);
  skity::Point pts[] = {{4.f, 4.f, 0.f, 1.f}, {110.f, 64.f, 0.f, 1.f}};
  const skity::Vec4 colors[] = {
      skity::Vec4{0.95f, 0.05f, 0.15f, 1.f},
      skity::Vec4{0.05f, 0.85f, 0.35f, 1.f},
      skity::Vec4{0.15f, 0.25f, 0.95f, 1.f},
  };
  paint.SetShader(skity::Shader::MakeLinear(pts, colors, nullptr, 3,
                                            skity::TileMode::kClamp, 0));
  canvas->DrawTextBlob(blob.get(), 4.f, 26.f, paint);
  // Translucent gradient text: the paint alpha folds at the color level.
  paint.SetAlphaF(0.5f);
  canvas->DrawTextBlob(blob.get(), 4.f, 52.f, paint);
  paint.SetAlphaF(1.f);
  // Gradient text under a run-encoded path clip.
  skity::Path clip_path;
  clip_path.MoveTo(0.f, 56.f);
  clip_path.QuadTo(64.f, 36.f, 128.f, 56.f);
  clip_path.Close();
  canvas->Save();
  canvas->ClipPath(clip_path, skity::Canvas::ClipOp::kIntersect);
  canvas->DrawTextBlob(blob.get(), 4.f, 78.f, paint);
  canvas->Restore();
  // Gradient + color filter: the filter folds into the plan's LUT.
  paint.SetColorFilter(skity::ColorFilters::Blend(
      skity::ColorSetARGB(255, 60, 220, 140), skity::BlendMode::kMultiply));
  canvas->DrawTextBlob(blob.get(), 4.f, 104.f, paint);
  paint.SetColorFilter(nullptr);
  // Radial gradient text (a second gradient type through the mask path).
  paint.SetShader(skity::Shader::MakeRadial(skity::Point{60.f, 60.f, 0.f, 1.f},
                                            70.f, colors, nullptr, 3,
                                            skity::TileMode::kMirror, 0));
  canvas->DrawTextBlob(blob.get(), 4.f, 130.f, paint);
}

// Text filled with an image shader: the accel arm's FillImageMask fetches
// per pixel and meets the mask coverage; the chain is bit-exact with the
// scalar sampler, so the arms must be pixel-identical.
void DrawImageTextScene(skity::Canvas* canvas) {
  auto typeface = skity::Typeface::GetDefaultTypeface();
  ASSERT_TRUE(typeface);
  skity::Bitmap texture(16, 16, skity::AlphaType::kPremul_AlphaType);
  for (uint32_t y = 0; y < 16; y++) {
    for (uint32_t x = 0; x < 16; x++) {
      const uint32_t hash = (y * 16 + x) * 2654435761u;
      const uint32_t alpha = 160 + (hash >> 28) % 96;
      // Premul-legal texels: every channel stays within the alpha.
      texture.SetPixel(x, y,
                       skity::ColorSetARGB(alpha, (hash >> 8) % (alpha + 1),
                                           (hash >> 16) % (alpha + 1),
                                           (hash >> 4) % (alpha + 1)));
    }
  }
  auto image = skity::Image::MakeImage(texture.GetPixmap());
  ASSERT_TRUE(image);

  skity::Paint paint;
  paint.SetTypeface(typeface);
  paint.SetTextSize(24.f);
  paint.SetAntiAlias(true);
  auto blob = skity::TextBlobBuilder().BuildTextBlob("Image glyphs", paint);
  ASSERT_TRUE(blob);
  const skity::SamplingOptions linear{skity::FilterMode::kLinear,
                                      skity::MipmapMode::kNone};
  paint.SetShader(skity::Shader::MakeShader(
      image, linear, skity::TileMode::kRepeat, skity::TileMode::kMirror));
  canvas->DrawTextBlob(blob.get(), 4.f, 26.f, paint);
  paint.SetAlphaF(0.5f);
  canvas->DrawTextBlob(blob.get(), 4.f, 52.f, paint);
  paint.SetAlphaF(1.f);
  skity::Path clip_path;
  clip_path.MoveTo(0.f, 56.f);
  clip_path.QuadTo(64.f, 36.f, 128.f, 56.f);
  clip_path.Close();
  canvas->Save();
  canvas->ClipPath(clip_path, skity::Canvas::ClipOp::kIntersect);
  canvas->DrawTextBlob(blob.get(), 4.f, 78.f, paint);
  canvas->Restore();
}

// Solid text under color filters: the accel arm folds opacity + filter
// into the mask constant (BrushH's exact order), which is bit-exact with
// the legacy brush chain.
void DrawColorFilterTextScene(skity::Canvas* canvas) {
  auto typeface = skity::Typeface::GetDefaultTypeface();
  ASSERT_TRUE(typeface);
  skity::Paint paint;
  paint.SetTypeface(typeface);
  paint.SetTextSize(24.f);
  paint.SetAntiAlias(true);
  paint.SetColor(skity::Color_BLACK);
  auto blob = skity::TextBlobBuilder().BuildTextBlob("Filtered glyphs", paint);
  ASSERT_TRUE(blob);
  // Blend color filter.
  paint.SetColorFilter(skity::ColorFilters::Blend(
      skity::ColorSetARGB(255, 40, 200, 120), skity::BlendMode::kSrcOver));
  canvas->DrawTextBlob(blob.get(), 4.f, 26.f, paint);
  // Matrix color filter + translucency (opacity folds before the filter).
  const float matrix[20] = {0.9f, 0.1f, 0.0f, 0.0f, 0.05f,  //
                            0.1f, 0.8f, 0.1f, 0.0f, 0.1f,   //
                            0.0f, 0.2f, 0.7f, 0.0f, 0.2f,   //
                            0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
  paint.SetColorFilter(skity::ColorFilters::Matrix(matrix));
  paint.SetAlphaF(0.6f);
  canvas->DrawTextBlob(blob.get(), 4.f, 52.f, paint);
  paint.SetAlphaF(1.f);
  // Under a run-encoded path clip.
  skity::Path clip_path;
  clip_path.MoveTo(0.f, 56.f);
  clip_path.QuadTo(64.f, 36.f, 128.f, 56.f);
  clip_path.Close();
  canvas->Save();
  canvas->ClipPath(clip_path, skity::Canvas::ClipOp::kIntersect);
  canvas->DrawTextBlob(blob.get(), 4.f, 78.f, paint);
  canvas->Restore();
  paint.SetColorFilter(nullptr);
}

}  // namespace

// Canvas-level A/B for shader-filled text. The off arm renders through the
// legacy path pipeline (unhinted outlines at the raw float positions) while
// the accel arm rides the glyph atlas masks (hinted rasterizer, quantized
// positions), so AA edges legitimately shift by a stem fraction; interiors
// must still agree. Every pixel must match itself or a 3x3 neighbor within
// 16 per channel - the measured mask-vs-path deltas after the neighborhood
// search stay at 4, while a wrong color, a missing filter fold or a swapped
// channel fails everywhere including interiors.
void CompareTextArmsClose(const skity::Bitmap& legacy,
                          const skity::Bitmap& accel, int32_t width,
                          int32_t height, uint32_t background,
                          int64_t min_painted) {
  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  int64_t painted = 0;
  for (int32_t y = 0; y < height; y++) {
    for (int32_t x = 0; x < width; x++) {
      const size_t i = static_cast<size_t>(y) * width + x;
      if (lp[i] != background) {
        painted++;
      }
      if (lp[i] == ap[i]) {
        continue;
      }
      int32_t best = 1 << 30;
      for (int32_t dy = -1; dy <= 1 && best > 16; dy++) {
        for (int32_t dx = -1; dx <= 1 && best > 16; dx++) {
          const int32_t nx = x + dx;
          const int32_t ny = y + dy;
          if (nx < 0 || ny < 0 || nx >= width || ny >= height) {
            continue;
          }
          const size_t ni = static_cast<size_t>(ny) * width + nx;
          for (int shift = 0; shift < 32; shift += 8) {
            const int32_t d = static_cast<int32_t>((lp[i] >> shift) & 0xff) -
                              static_cast<int32_t>((ap[ni] >> shift) & 0xff);
            best = std::min(best, d < 0 ? -d : d);
          }
        }
      }
      ASSERT_LE(best, 16) << "pixel " << i << " (x " << x << ", y " << y << ")"
                          << std::hex << ": legacy " << lp[i] << " accel "
                          << ap[i];
    }
  }
  EXPECT_GT(painted, min_painted) << "the text scene did not paint";
}

TEST(SWAccel, GradientTextCanvasAccelMatchesLegacy) {
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface == nullptr) {
    GTEST_SKIP() << "no default typeface on this host";
  }
  constexpr int32_t kW = 128;
  constexpr int32_t kH = 144;
  const uint32_t background = skity::ColorSetARGB(255, 240, 240, 240);

  // Record once and replay in playback scope: the accel arm captures the
  // shader glyph runs as deferred GlyphShaderPlan tasks (band-parallel
  // blending on worker threads reads the plan's owned LUT / stop tables)
  // while the off arm defers the path-pipeline shape blends.
  skity::PictureRecorder recorder;
  recorder.BeginRecording(skity::Rect::MakeWH(kW, kH));
  DrawGradientTextScene(recorder.GetRecordingCanvas());
  auto dl = recorder.FinishRecording();

  const auto replay = [&](skity::Bitmap* bitmap, bool accel_enabled) {
    skity::sw_accel::SetEnabled(accel_enabled);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(bitmap);
    canvas->DrawColor(background);
    dl->Draw(canvas.get());
  };
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap legacy_bgra(kW, kH, skity::AlphaType::kPremul_AlphaType,
                            skity::ColorType::kBGRA);
  skity::Bitmap accel_bgra(kW, kH, skity::AlphaType::kPremul_AlphaType,
                           skity::ColorType::kBGRA);
  replay(&legacy, false);
  replay(&accel, true);
  replay(&legacy_bgra, false);
  replay(&accel_bgra, true);
  skity::sw_accel::SetEnabled(true);

  CompareTextArmsClose(legacy, accel, kW, kH, background,
                       static_cast<int64_t>(kW) * kH / 8);
  CompareTextArmsClose(legacy_bgra, accel_bgra, kW, kH, background,
                       static_cast<int64_t>(kW) * kH / 8);
}

TEST(SWAccel, ImageTextCanvasAccelMatchesLegacy) {
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface == nullptr) {
    GTEST_SKIP() << "no default typeface on this host";
  }
  constexpr int32_t kW = 128;
  constexpr int32_t kH = 96;
  const uint32_t background = skity::ColorSetARGB(255, 240, 240, 240);

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  legacy_canvas->DrawColor(background);
  DrawImageTextScene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  accel_canvas->DrawColor(background);
  DrawImageTextScene(accel_canvas.get());

  CompareTextArmsClose(legacy, accel, kW, kH, background,
                       static_cast<int64_t>(kW) * kH / 8);
}

// Direct entry-point cross-check, bit-exact: an all-255 glyph mask must
// reproduce FillGradientSpans / FillImageSpans on a full-coverage span of
// the same geometry - both go through the same fetch kernels and the same
// blend math, so any divergence in the mask staging is a bug. Partial masks
// are covered bit-exactly by the Validate fuse (scalar twins).
TEST(SWAccel, ShaderMaskFullCoverageMatchesSpanPath) {
  uint32_t state = 0x27d4eb2fu;
  constexpr int32_t kW = 40;
  constexpr int32_t kH = 9;

  // Gradients: random shapes through the shared test-generator, SrcOver (the
  // fused span kernel vs the staged mask kernel) and one staged mode.
  for (int round = 0; round < 24; round++) {
    const TestGradient g = RandomGradient(state);
    std::vector<float> seg_start, seg_end, colors;
    std::vector<uint32_t> lut;
    const skity::sw_accel::GradientParams p =
        ToParams(g, &seg_start, &seg_end, &colors, &lut);
    ASSERT_NE(nullptr, p.lut);
    for (skity::BlendMode mode :
         {skity::BlendMode::kSrcOver, skity::BlendMode::kDstOut}) {
      std::vector<uint32_t> via_spans(kW * kH);
      std::vector<uint32_t> via_mask(kW * kH);
      for (size_t i = 0; i < via_spans.size(); i++) {
        via_spans[i] = RandomColor(state);
      }
      via_mask = via_spans;
      std::vector<Span> spans;
      std::vector<uint8_t> mask(static_cast<size_t>(kW) * kH, 255);
      for (int32_t y = 0; y < kH; y++) {
        spans.push_back(Span{0, y, kW, 255});
      }
      ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
          p, mode, reinterpret_cast<uint8_t*>(via_spans.data()), kW * 4, kW, kH,
          spans.data(), spans.size(), false));
      ASSERT_TRUE(skity::sw_accel::FillGradientMask(
          p, mode, reinterpret_cast<uint8_t*>(via_mask.data()), kW * 4, kW, kH,
          0, 0, mask.data(), kW, kW, kH, false));
      for (size_t i = 0; i < via_spans.size(); i++) {
        ASSERT_EQ(via_spans[i], via_mask[i])
            << "round " << round << " pixel " << i << std::hex << ": spans "
            << via_spans[i] << " mask " << via_mask[i];
      }
    }
  }

  // Images: both textures / filters / tile pairs / orders through the
  // shared params builder.
  skity::Bitmap premul_tex(12, 9, skity::AlphaType::kPremul_AlphaType);
  for (uint32_t y = 0; y < 9; y++) {
    for (uint32_t x = 0; x < 12; x++) {
      const uint32_t hash = NextRandom(state);
      const uint32_t alpha = ((x * 7 + y * 5) % 8) * 36;
      premul_tex.SetPixel(x, y,
                          skity::ColorSetARGB(alpha, hash % (alpha + 1),
                                              (hash >> 8) % (alpha + 1),
                                              (hash >> 16) % (alpha + 1)));
    }
  }
  const skity::TileMode tiles[] = {
      skity::TileMode::kClamp, skity::TileMode::kRepeat,
      skity::TileMode::kMirror, skity::TileMode::kDecal};
  const float matrix[6] = {0.08f, 0.004f, -0.1f, 0.11f, 0.006f, -0.25f};
  std::vector<Span> spans;
  std::vector<uint8_t> mask(static_cast<size_t>(kW) * kH, 255);
  for (int32_t y = 0; y < kH; y++) {
    spans.push_back(Span{0, y, kW, 255});
  }
  for (skity::FilterMode filter :
       {skity::FilterMode::kNearest, skity::FilterMode::kLinear}) {
    for (int t = 0; t < 4; t++) {
      const auto params = MakeImageParams(&premul_tex, matrix, tiles[t],
                                          tiles[(t + 1) % 4], filter, 200);
      for (skity::BlendMode mode :
           {skity::BlendMode::kSrcOver, skity::BlendMode::kScreen}) {
        std::vector<uint32_t> via_spans(kW * kH);
        for (auto& px : via_spans) {
          px = RandomColor(state);
        }
        std::vector<uint32_t> via_mask = via_spans;
        ASSERT_TRUE(skity::sw_accel::FillImageSpans(
            params, mode, reinterpret_cast<uint8_t*>(via_spans.data()), kW * 4,
            kW, kH, spans.data(), spans.size()));
        ASSERT_TRUE(skity::sw_accel::FillImageMask(
            params, mode, reinterpret_cast<uint8_t*>(via_mask.data()), kW * 4,
            kW, kH, 0, 0, mask.data(), kW, kW, kH));
        for (size_t i = 0; i < via_spans.size(); i++) {
          ASSERT_EQ(via_spans[i], via_mask[i])
              << "pixel " << i << std::hex << ": spans " << via_spans[i]
              << " mask " << via_mask[i];
        }
      }
    }
  }
}

TEST(SWAccel, ColorFilterTextCanvasAccelMatchesLegacy) {
  auto typeface = skity::Typeface::GetDefaultTypeface();
  if (typeface == nullptr) {
    GTEST_SKIP() << "no default typeface on this host";
  }
  constexpr int32_t kW = 128;
  constexpr int32_t kH = 96;
  const uint32_t background = skity::ColorSetARGB(255, 240, 240, 240);

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  legacy_canvas->DrawColor(background);
  DrawColorFilterTextScene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  accel_canvas->DrawColor(background);
  DrawColorFilterTextScene(accel_canvas.get());

  CompareTextArmsClose(legacy, accel, kW, kH, background,
                       static_cast<int64_t>(kW) * kH / 8);
}

// ---------------------------------------------------------------------------
// #1: Non-SrcOver write-side partial coverage (Solid / Gradient / Mask)
// ---------------------------------------------------------------------------

TEST(SWAccel, SolidPartialCoverageAllModesMatchScalar) {
  constexpr int32_t kW = 600;  // exceeds kStagedChunk (512)
  constexpr int32_t kH = 4;
  uint32_t state = 0x13579bdfu;
  const uint32_t srcs[] = {0x00000000u, 0x80305070u, 0xff204060u, 0xffffffffu};
  // Mix short AA edge spans (len 1..3), medium spans, and multi-chunk spans
  // across every coverage boundary.
  const std::vector<Span> spans = {
      {0, 0, 1, 128}, {2, 0, 2, 1},     {5, 0, 3, 254},  {10, 0, 580, 128},
      {0, 1, 600, 0}, {0, 2, 600, 255}, {12, 3, 45, 64}, {70, 3, 520, 200},
  };

  for (int m = 0; m <= static_cast<int>(BlendMode::kLastMode); m++) {
    const auto mode = static_cast<BlendMode>(m);
    const int32_t tol = mode == BlendMode::kSoftLight ? 1 : 0;
    for (uint32_t src_pm : srcs) {
      std::vector<uint32_t> expect(kW * kH);
      for (auto& px : expect) {
        px = RandomColor(state);
      }
      std::vector<uint32_t> actual = expect;

      for (const Span& sp : spans) {
        if (sp.cover == 0) {
          continue;
        }
        for (int32_t i = 0; i < sp.len; i++) {
          const size_t idx = static_cast<size_t>(sp.y) * kW + sp.x + i;
          expect[idx] = ReferenceBlend(mode, src_pm, expect[idx],
                                       static_cast<uint8_t>(sp.cover));
        }
      }

      ASSERT_TRUE(FillSolidSpans(
          mode, src_pm, reinterpret_cast<uint8_t*>(actual.data()), kW * 4, kW,
          kH, spans.data(), spans.size(), false))
          << "mode " << m;
      for (size_t i = 0; i < expect.size(); i++) {
        if (tol == 0) {
          ASSERT_EQ(expect[i], actual[i])
              << "mode " << m << " src " << std::hex << src_pm << " pixel "
              << std::dec << i;
        } else {
          for (int shift = 0; shift < 32; shift += 8) {
            const int32_t d =
                static_cast<int32_t>((actual[i] >> shift) & 0xff) -
                static_cast<int32_t>((expect[i] >> shift) & 0xff);
            ASSERT_LE(std::abs(d), tol) << "mode " << m << " pixel " << i;
          }
        }
      }
    }
  }
}

TEST(SWAccel, MaskRectAllModesMatchScalar) {
  constexpr int32_t kMaskW = 37;
  constexpr int32_t kMaskH = 7;
  std::vector<uint8_t> mask(kMaskW * kMaskH);
  uint32_t state = 0x2468ace0u;
  for (auto& v : mask) {
    static const uint8_t kEdges[] = {0, 1, 64, 128, 200, 254, 255};
    v = kEdges[NextRandom(state) % 7];
  }

  for (int m = 0; m <= static_cast<int>(BlendMode::kLastMode); m++) {
    const auto mode = static_cast<BlendMode>(m);
    const int32_t tol = mode == BlendMode::kSoftLight ? 1 : 0;
    for (bool bgra : {false, true}) {
      for (uint8_t global_alpha : {255, 128}) {
        std::vector<uint32_t> expect(kMaskW * kMaskH);
        for (auto& px : expect) {
          // RandomColor emits premul-legal PMColor words; read as the
          // destination layout selected by the arm.
          px = RandomColor(state);
        }
        std::vector<uint32_t> actual = expect;
        skity::BlendGlyphMaskRect(mask.data(), kMaskW, 0, 0, kMaskW, kMaskH,
                                  reinterpret_cast<uint8_t*>(expect.data()),
                                  kMaskW * 4, kMaskW, kMaskH, 0xc0204060u,
                                  global_alpha, mode, bgra);
        ASSERT_TRUE(skity::sw_accel::BlendMaskRect(
            mode, 0xc0204060u, global_alpha,
            reinterpret_cast<uint8_t*>(actual.data()), kMaskW * 4, kMaskW,
            kMaskH, 0, 0, mask.data(), kMaskW, kMaskW, kMaskH, bgra))
            << "mode " << m;
        for (size_t i = 0; i < expect.size(); i++) {
          if (tol == 0) {
            ASSERT_EQ(expect[i], actual[i])
                << "mode " << m << " alpha " << static_cast<int>(global_alpha)
                << " pixel " << i;
          } else {
            for (int shift = 0; shift < 32; shift += 8) {
              const int32_t d =
                  static_cast<int32_t>((actual[i] >> shift) & 0xff) -
                  static_cast<int32_t>((expect[i] >> shift) & 0xff);
              ASSERT_LE(std::abs(d), tol) << "mode " << m << " pixel " << i;
            }
          }
        }
      }
    }
  }
}

TEST(SWAccel, GradientPartialCoverageAllModesMatchScalar) {
  constexpr int32_t kW = 64;
  constexpr int32_t kH = 8;
  uint32_t state = 0x55aa55aau;
  const float colors[12] = {0.9f, 0.2f, 0.1f, 0.8f, 0.1f, 0.8f,
                            0.3f, 1.0f, 0.2f, 0.3f, 0.9f, 0.6f};
  const float seg_s[2] = {0.f, 0.5f};
  const float seg_e[2] = {0.5f, 1.f};
  skity::sw_accel::GradientParams p{};
  p.type = 0;
  p.m00 = 1.f / kW;
  p.m11 = 1.f / kH;
  p.tile_mode = static_cast<int32_t>(skity::TileMode::kClamp);
  p.global_alpha = 200;
  p.color_count = 3;
  p.seg_start = seg_s;
  p.seg_end = seg_e;
  p.colors = colors;
  uint32_t lut[512];
  ASSERT_TRUE(skity::sw_accel::BuildGradientLUT(p, lut));
  p.lut = lut;
  p.lut_entries = 512;

  const std::vector<Span> spans = {
      {0, 0, 1, 128}, {1, 0, 62, 255}, {63, 0, 1, 64},  {0, 2, 64, 128},
      {4, 4, 50, 1},  {0, 6, 64, 0},   {2, 7, 60, 254},
  };
  const BlendMode modes[] = {
      BlendMode::kClear,   BlendMode::kSrc,      BlendMode::kDst,
      BlendMode::kSrcOver, BlendMode::kSrcIn,    BlendMode::kSrcATop,
      BlendMode::kXor,     BlendMode::kPlus,     BlendMode::kModulate,
      BlendMode::kOverlay, BlendMode::kMultiply, BlendMode::kHue,
  };
  // Reference uses the kernel's own kSrc fetch at full cover, then blends in
  // scalar with ApplyCoverage, isolating blend+coverage math from LUT error.
  std::vector<uint32_t> fetched(kW * kH, 0);
  std::vector<Span> full_spans;
  for (int32_t y = 0; y < kH; y++) {
    full_spans.push_back({0, y, kW, 255});
  }
  ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
      p, BlendMode::kSrc, reinterpret_cast<uint8_t*>(fetched.data()), kW * 4,
      kW, kH, full_spans.data(), full_spans.size(), false));

  for (BlendMode mode : modes) {
    const int32_t tol = mode >= BlendMode::kOverlay ? 1 : 0;
    std::vector<uint32_t> expect(kW * kH);
    for (auto& px : expect) {
      px = RandomColor(state);
    }
    std::vector<uint32_t> actual = expect;
    for (const Span& sp : spans) {
      if (sp.cover == 0) {
        continue;
      }
      for (int32_t i = 0; i < sp.len; i++) {
        const size_t idx = static_cast<size_t>(sp.y) * kW + sp.x + i;
        expect[idx] =
            ReferenceBlend(mode, skity::PMColorSwapRB(fetched[idx]),
                           expect[idx], static_cast<uint8_t>(sp.cover));
      }
    }
    ASSERT_TRUE(skity::sw_accel::FillGradientSpans(
        p, mode, reinterpret_cast<uint8_t*>(actual.data()), kW * 4, kW, kH,
        spans.data(), spans.size(), false))
        << "mode " << static_cast<int>(mode);
    for (size_t i = 0; i < expect.size(); i++) {
      for (int shift = 0; shift < 32; shift += 8) {
        const int32_t d = static_cast<int32_t>((actual[i] >> shift) & 0xff) -
                          static_cast<int32_t>((expect[i] >> shift) & 0xff);
        ASSERT_LE(std::abs(d), tol)
            << "mode " << static_cast<int>(mode) << " pixel " << i;
      }
    }
  }
}

// ---------------------------------------------------------------------------
// #2: Image full BlendMode + 1:1 axis-aligned blit fast path
// ---------------------------------------------------------------------------

TEST(SWAccel, ImageAllModesAndBlit1To1MatchScalar) {
  skity::Bitmap premul_npot(13, 11, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap unpremul_pot(16, 8, skity::AlphaType::kUnpremul_AlphaType);
  uint32_t state = 0xfeedfaceu;
  for (uint32_t y = 0; y < 11; y++) {
    for (uint32_t x = 0; x < 13; x++) {
      const uint32_t h = NextRandom(state);
      const uint32_t a = ((x * 5 + y * 3) % 8) * 36;
      premul_npot.SetPixel(
          x, y,
          skity::ColorSetARGB(a, h % (a + 1), (h >> 8) % (a + 1),
                              (h >> 16) % (a + 1)));
    }
  }
  for (uint32_t y = 0; y < 8; y++) {
    for (uint32_t x = 0; x < 16; x++) {
      const uint32_t h = NextRandom(state);
      unpremul_pot.SetPixel(
          x, y,
          skity::ColorSetARGB((h >> 24) % 256, h % 256, (h >> 8) % 256,
                              (h >> 16) % 256));
    }
  }

  struct Case {
    skity::Bitmap* tex;
    skity::FilterMode filter;
    float m[6];
  };
  const Case cases[] = {
      // 1:1 nearest blit with integer offset (dx = -2, dy = -1), NPOT texture.
      {&premul_npot,
       skity::FilterMode::kNearest,
       {1.f / 13.f, 0.f, -2.f / 13.f, 0.f, 1.f / 11.f, -1.f / 11.f}},
      // 1:1 linear blit on POT texture with integer offset (dx = -3, dy = 0).
      {&unpremul_pot,
       skity::FilterMode::kLinear,
       {1.f / 16.f, 0.f, -3.f / 16.f, 0.f, 1.f / 8.f, 0.f}},
      // General scaled/rotated linear transform.
      {&premul_npot,
       skity::FilterMode::kLinear,
       {0.09f, 0.02f, -0.1f, -0.015f, 0.11f, -0.05f}},
  };

  // Include both strictly in-bounds 1:1 spans and spans crossing boundaries.
  const std::vector<Span> spans = {
      {2, 1, 11, 255}, {3, 2, 10, 128}, {0, 0, 20, 255},
      {1, 3, 18, 64},  {4, 5, 3, 200},  {0, 6, 20, 0},
  };
  const BlendMode modes[] = {
      BlendMode::kClear,      BlendMode::kSrc,        BlendMode::kDst,
      BlendMode::kSrcOver,    BlendMode::kDstOver,    BlendMode::kSrcIn,
      BlendMode::kDstIn,      BlendMode::kSrcOut,     BlendMode::kDstOut,
      BlendMode::kSrcATop,    BlendMode::kDstATop,    BlendMode::kXor,
      BlendMode::kPlus,       BlendMode::kModulate,   BlendMode::kScreen,
      BlendMode::kOverlay,    BlendMode::kDarken,     BlendMode::kLighten,
      BlendMode::kColorDodge, BlendMode::kColorBurn,  BlendMode::kHardLight,
      BlendMode::kSoftLight,  BlendMode::kDifference, BlendMode::kExclusion,
      BlendMode::kMultiply,   BlendMode::kHue,        BlendMode::kSaturation,
      BlendMode::kColor,      BlendMode::kLuminosity,
  };

  for (const Case& c : cases) {
    for (uint8_t ga : {255, 128}) {
      for (BlendMode mode : modes) {
        ASSERT_TRUE(skity::sw_accel::SupportsImageMode(mode));
        const auto params =
            MakeImageParams(c.tex, c.m, skity::TileMode::kClamp,
                            skity::TileMode::kRepeat, c.filter, ga);
        const int32_t tol = mode == BlendMode::kSoftLight ? 2
                            : mode >= BlendMode::kOverlay ? 1
                                                          : 0;
        std::vector<uint32_t> expect(kWidth * kHeight);
        for (auto& px : expect) {
          px = RandomColor(state);
        }
        std::vector<uint32_t> actual = expect;
        for (const Span& sp : spans) {
          if (sp.cover == 0) {
            continue;
          }
          for (int32_t i = 0; i < sp.len; i++) {
            const int32_t px = sp.x + i;
            if (px < 0 || px >= kWidth || sp.y < 0 || sp.y >= kHeight) {
              continue;
            }
            const size_t idx = static_cast<size_t>(sp.y) * kWidth + px;
            expect[idx] = ImageBlendRef(
                mode,
                ImagePixelRef(c.tex, c.m, skity::TileMode::kClamp,
                              skity::TileMode::kRepeat, c.filter, px, sp.y, ga,
                              static_cast<uint8_t>(sp.cover)),
                expect[idx], static_cast<uint8_t>(sp.cover));
          }
        }
        ASSERT_TRUE(skity::sw_accel::FillImageSpans(
            params, mode, reinterpret_cast<uint8_t*>(actual.data()), kWidth * 4,
            kWidth, kHeight, spans.data(), spans.size()))
            << "mode " << static_cast<int>(mode);
        for (size_t i = 0; i < expect.size(); i++) {
          for (int shift = 0; shift < 32; shift += 8) {
            const int32_t d =
                static_cast<int32_t>((actual[i] >> shift) & 0xff) -
                static_cast<int32_t>((expect[i] >> shift) & 0xff);
            ASSERT_LE(std::abs(d), tol)
                << "mode " << static_cast<int>(mode) << " ga "
                << static_cast<int>(ga) << " pixel " << i;
          }
        }
      }
    }
  }
}

// The whole image chain is lane-order invariant: a BGRA texture on a BGRA
// destination, and an RGBA texture on a BGRA destination (the fetch-swap
// path), must both produce the R/B-swapped words of the RGBA-on-RGBA
// baseline for every mode.
TEST(SWAccel, ImageBGRAOrdersMatchRGBABaseline) {
  constexpr uint32_t kTw = 13;
  constexpr uint32_t kTh = 11;
  skity::Bitmap tex_rgba(kTw, kTh, skity::AlphaType::kPremul_AlphaType,
                         skity::ColorType::kRGBA);
  skity::Bitmap tex_bgra(kTw, kTh, skity::AlphaType::kPremul_AlphaType,
                         skity::ColorType::kBGRA);
  uint32_t state = 0x9e3779b1u;
  for (uint32_t y = 0; y < kTh; y++) {
    for (uint32_t x = 0; x < kTw; x++) {
      const uint32_t h = NextRandom(state);
      const uint32_t a = ((x * 7 + y * 5) % 8) * 36;
      const skity::Color c = skity::ColorSetARGB(
          a, h % (a + 1), (h >> 8) % (a + 1), (h >> 16) % (a + 1));
      tex_rgba.SetPixel(x, y, c);
      tex_bgra.SetPixel(x, y, c);
    }
  }

  const float m[6] = {0.11f, 0.02f, -0.1f, -0.015f, 0.13f, -0.05f};
  const std::vector<Span> spans = {
      {2, 1, 30, 255}, {3, 2, 25, 128}, {0, 0, 40, 255},
      {1, 3, 38, 64},  {4, 5, 3, 200},  {0, 6, 40, 0},
  };
  const BlendMode modes[] = {
      BlendMode::kClear,      BlendMode::kSrc,      BlendMode::kDst,
      BlendMode::kSrcOver,    BlendMode::kDstOver,  BlendMode::kSrcIn,
      BlendMode::kPlus,       BlendMode::kModulate, BlendMode::kScreen,
      BlendMode::kOverlay,    BlendMode::kMultiply, BlendMode::kHue,
      BlendMode::kSaturation, BlendMode::kColor,    BlendMode::kLuminosity,
  };
  for (skity::FilterMode filter :
       {skity::FilterMode::kNearest, skity::FilterMode::kLinear}) {
    for (uint8_t ga : {255, 128}) {
      for (BlendMode mode : modes) {
        std::vector<uint32_t> base(kWidth * kHeight);
        for (auto& px : base) {
          px = RandomColor(state);
        }
        auto run = [&](skity::Bitmap* tex, int32_t tex_bgra_flag,
                       int32_t dst_bgra_flag, std::vector<uint32_t> words) {
          auto params = MakeImageParams(tex, m, skity::TileMode::kClamp,
                                        skity::TileMode::kRepeat, filter, ga);
          params.tex_bgra = tex_bgra_flag;
          params.dst_bgra = dst_bgra_flag;
          EXPECT_TRUE(skity::sw_accel::FillImageSpans(
              params, mode, reinterpret_cast<uint8_t*>(words.data()),
              kWidth * 4, kWidth, kHeight, spans.data(), spans.size()));
          return words;
        };
        const std::vector<uint32_t> rgba_base = run(&tex_rgba, 0, 0, base);
        const std::vector<uint32_t> bgra_matched = run(&tex_bgra, 1, 1, [&] {
          std::vector<uint32_t> v(base.size());
          for (size_t i = 0; i < v.size(); i++) {
            v[i] = skity::PMColorSwapRB(base[i]);
          }
          return v;
        }());
        const std::vector<uint32_t> bgra_mixed = run(&tex_rgba, 0, 1, [&] {
          std::vector<uint32_t> v(base.size());
          for (size_t i = 0; i < v.size(); i++) {
            v[i] = skity::PMColorSwapRB(base[i]);
          }
          return v;
        }());
        const int32_t tol = mode == BlendMode::kSoftLight ? 2
                            : mode >= BlendMode::kOverlay ? 1
                                                          : 0;
        for (size_t i = 0; i < base.size(); i++) {
          const uint32_t expect = skity::PMColorSwapRB(rgba_base[i]);
          for (const std::vector<uint32_t>* out :
               {&bgra_matched, &bgra_mixed}) {
            for (int shift = 0; shift < 32; shift += 8) {
              const int32_t d =
                  static_cast<int32_t>(((*out)[i] >> shift) & 0xff) -
                  static_cast<int32_t>((expect >> shift) & 0xff);
              ASSERT_LE(std::abs(d), tol)
                  << "mode " << static_cast<int>(mode) << " pixel " << i;
            }
          }
        }
      }
    }
  }
}

// A kBGRA gradient LUT blends to the R/B-swapped words of the kRGBA run for
// every mode (the kernels are lane-agnostic, the LUT carries the order).
TEST(SWAccel, GradientBGRAMatchesRGBASwapped) {
  constexpr int32_t kW = 64;
  constexpr int32_t kH = 8;
  const float colors[8] = {0.05f, 0.62f, 0.91f, 1.f, 0.80f, 0.15f, 0.30f, 1.f};
  const float segs[2] = {0.f, 0.5f};
  const float sege[2] = {0.5f, 1.f};
  const std::vector<Span> spans = {
      {0, 0, 64, 255}, {4, 1, 56, 128}, {8, 2, 48, 200}, {0, 3, 64, 0},
      {2, 4, 60, 255}, {6, 5, 50, 64},  {1, 6, 62, 254}, {3, 7, 58, 1},
  };
  const BlendMode modes[] = {
      BlendMode::kClear,   BlendMode::kSrc,      BlendMode::kSrcOver,
      BlendMode::kSrcIn,   BlendMode::kPlus,     BlendMode::kModulate,
      BlendMode::kOverlay, BlendMode::kMultiply, BlendMode::kHue,
      BlendMode::kColor,
  };

  uint32_t lut_rgba[512];
  uint32_t lut_bgra[512];
  for (int flag = 0; flag < 2; flag++) {
    skity::sw_accel::GradientParams p{};
    p.type = 0;
    p.tile_mode = static_cast<int32_t>(skity::TileMode::kClamp);
    p.global_alpha = 255;
    p.m00 = 0.09f;
    p.m01 = 0.013f;
    p.m02 = -0.35f;
    p.use_offsets = false;
    p.color_count = 2;
    p.seg_start = segs;
    p.seg_end = sege;
    p.colors = colors;
    p.lut_bgra = flag;
    ASSERT_TRUE(
        skity::sw_accel::BuildGradientLUT(p, flag ? lut_bgra : lut_rgba));
  }
  for (int32_t i = 0; i < 512; i++) {
    ASSERT_EQ(lut_bgra[i], skity::PMColorSwapRB(lut_rgba[i]));
  }

  for (BlendMode mode : modes) {
    skity::sw_accel::GradientParams p{};
    p.type = 0;
    p.tile_mode = static_cast<int32_t>(skity::TileMode::kClamp);
    p.global_alpha = 255;
    p.m00 = 0.09f;
    p.m01 = 0.013f;
    p.m02 = -0.35f;
    p.use_offsets = false;
    p.color_count = 2;
    p.seg_start = segs;
    p.seg_end = sege;
    p.colors = colors;
    p.lut_entries = 512;

    std::vector<uint32_t> base(kW * kH);
    uint32_t state = 0x1b873593u;
    for (auto& px : base) {
      px = RandomColor(state);
    }
    auto run = [&](int32_t lut_bgra_flag, std::vector<uint32_t> words) {
      p.lut_bgra = lut_bgra_flag;
      p.lut = lut_bgra_flag ? lut_bgra : lut_rgba;
      EXPECT_TRUE(skity::sw_accel::FillGradientSpans(
          p, mode, reinterpret_cast<uint8_t*>(words.data()), kW * 4, kW, kH,
          spans.data(), spans.size(), lut_bgra_flag != 0));
      return words;
    };
    const std::vector<uint32_t> rgba_base = run(0, base);
    std::vector<uint32_t> bgra_dst(base.size());
    for (size_t i = 0; i < base.size(); i++) {
      bgra_dst[i] = skity::PMColorSwapRB(base[i]);
    }
    const std::vector<uint32_t> bgra_out = run(1, std::move(bgra_dst));
    const int32_t tol = mode >= BlendMode::kOverlay ? 1 : 0;
    for (size_t i = 0; i < base.size(); i++) {
      const uint32_t expect = skity::PMColorSwapRB(rgba_base[i]);
      for (int shift = 0; shift < 32; shift += 8) {
        const int32_t d = static_cast<int32_t>((bgra_out[i] >> shift) & 0xff) -
                          static_cast<int32_t>((expect >> shift) & 0xff);
        ASSERT_LE(std::abs(d), tol)
            << "mode " << static_cast<int>(mode) << " pixel " << i;
      }
    }
  }
}

// ---------------------------------------------------------------------------
// #3: ColorFilter acceleration (Solid / Gradient / Image, immediate + DL)
// ---------------------------------------------------------------------------

void DrawColorFilterScene(skity::Canvas* canvas) {
  skity::Bitmap tex(16, 16, skity::AlphaType::kPremul_AlphaType);
  for (uint32_t y = 0; y < 16; y++) {
    for (uint32_t x = 0; x < 16; x++) {
      const uint8_t a = (x + y) % 5 == 0 ? 128 : 255;
      const uint8_t r = static_cast<uint8_t>((x * 16) * a / 255);
      const uint8_t g = static_cast<uint8_t>((y * 16) * a / 255);
      const uint8_t b = static_cast<uint8_t>(180 * a / 255);
      tex.SetPixel(x, y, skity::ColorSetARGB(a, r, g, b));
    }
  }
  auto img = skity::Image::MakeImage(tex.GetPixmap());

  const float invert_matrix[20] = {
      -1.f, 0.f, 0.f,  0.f, 1.f, 0.f, -1.f, 0.f, 0.f, 1.f,
      0.f,  0.f, -1.f, 0.f, 1.f, 0.f, 0.f,  0.f, 1.f, 0.f,
  };
  auto blend_cf = skity::ColorFilters::Blend(
      skity::ColorSetARGB(180, 40, 120, 220), BlendMode::kSrcATop);
  auto blend_opaque_cf = skity::ColorFilters::Blend(
      skity::ColorSetARGB(200, 220, 60, 40), BlendMode::kSrc);
  auto matrix_cf = skity::ColorFilters::Matrix(invert_matrix);
  auto gamma_cf = skity::ColorFilters::LinearToSRGBGamma();
  auto compose_cf = skity::ColorFilters::Compose(matrix_cf, blend_cf);

  skity::Paint bg;
  bg.SetColor(skity::ColorSetARGB(255, 235, 240, 245));
  canvas->DrawPaint(bg);

  // 1. Solid shapes with ColorFilters (AA edges + non-SrcOver + Blend/Matrix/
  // Gamma/Compose).
  {
    skity::Paint p;
    p.SetAntiAlias(true);
    p.SetColor(skity::ColorSetARGB(200, 240, 80, 40));
    p.SetColorFilter(blend_cf);
    canvas->DrawCircle(18.f, 18.f, 14.f, p);

    p.SetBlendMode(BlendMode::kMultiply);
    p.SetColorFilter(matrix_cf);
    canvas->DrawRRect(
        skity::RRect::MakeRectXY(skity::Rect::MakeXYWH(34.f, 4.f, 24.f, 24.f),
                                 6.f, 6.f),
        p);

    p.SetBlendMode(BlendMode::kSrc);
    p.SetColorFilter(compose_cf);
    canvas->DrawCircle(74.f, 18.f, 12.f, p);
  }

  // 2. Images (1:1 nearest + 1:1 linear POT + scaled linear) with all
  // ColorFilter kinds and BlendModes.
  {
    const skity::SamplingOptions nearest{skity::FilterMode::kNearest,
                                         skity::MipmapMode::kNone};
    const skity::SamplingOptions linear{skity::FilterMode::kLinear,
                                        skity::MipmapMode::kNone};
    skity::Paint p;
    p.SetAntiAlias(true);
    p.SetColorFilter(blend_cf);
    canvas->DrawImageRect(img, skity::Rect::MakeWH(16.f, 16.f),
                          skity::Rect::MakeXYWH(4.f, 36.f, 16.f, 16.f), nearest,
                          &p);

    p.SetColorFilter(matrix_cf);
    p.SetAlphaF(0.75f);
    p.SetBlendMode(BlendMode::kMultiply);
    canvas->DrawImageRect(img, skity::Rect::MakeWH(16.f, 16.f),
                          skity::Rect::MakeXYWH(24.f, 36.f, 16.f, 16.f), linear,
                          &p);

    p.SetColorFilter(gamma_cf);
    p.SetAlphaF(1.f);
    p.SetBlendMode(BlendMode::kSrcOver);
    canvas->DrawImageRect(img, skity::Rect::MakeWH(16.f, 16.f),
                          skity::Rect::MakeXYWH(44.f, 36.f, 24.f, 18.f), linear,
                          &p);

    p.SetColorFilter(compose_cf);
    p.SetBlendMode(BlendMode::kSrc);
    canvas->DrawImageRect(img, skity::Rect::MakeWH(16.f, 16.f),
                          skity::Rect::MakeXYWH(72.f, 36.f, 16.f, 16.f),
                          nearest, &p);
  }

  // 3. Gradients (Linear Clamp, Radial Decal with FilterColor(0)==0 AND
  // FilterColor(0)!=0 fallback) with ColorFilters + paint alpha.
  {
    skity::Point pts[2] = {{4.f, 60.f, 0.f, 1.f}, {44.f, 88.f, 0.f, 1.f}};
    skity::Color4f cols[2] = {{1.f, 0.2f, 0.1f, 1.f}, {0.1f, 0.3f, 0.9f, 0.5f}};
    skity::Paint p;
    p.SetAntiAlias(true);
    p.SetAlphaF(0.8f);
    p.SetColorFilter(blend_cf);
    p.SetShader(skity::Shader::MakeLinear(pts, cols, nullptr, 2,
                                          skity::TileMode::kClamp));
    canvas->DrawRect(skity::Rect::MakeXYWH(4.f, 60.f, 40.f, 28.f), p);

    // kDecal with FilterColor(0) != 0 must safely fall back to scalar and match
    // legacy even outside the radial circle.
    p.SetColorFilter(blend_opaque_cf);
    p.SetShader(skity::Shader::MakeRadial({68.f, 74.f, 0.f, 1.f}, 10.f, cols,
                                          nullptr, 2, skity::TileMode::kDecal));
    canvas->DrawRect(skity::Rect::MakeXYWH(48.f, 60.f, 40.f, 28.f), p);
  }
}

TEST(SWAccel, ColorFilterCanvasAccelMatchesLegacy) {
  constexpr int32_t kW = 96;
  constexpr int32_t kH = 92;

  // Record once and replay in both immediate and playback-scope (deferred)
  // modes so the capture solid+ColorFilter path is covered too.
  skity::PictureRecorder recorder;
  recorder.BeginRecording(skity::Rect::MakeWH(kW, kH));
  DrawColorFilterScene(recorder.GetRecordingCanvas());
  auto dl = recorder.FinishRecording();

  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap legacy_bgra(kW, kH, skity::AlphaType::kPremul_AlphaType,
                            skity::ColorType::kBGRA);
  skity::Bitmap accel_bgra(kW, kH, skity::AlphaType::kPremul_AlphaType,
                           skity::ColorType::kBGRA);
  auto replay = [&](skity::Bitmap* bitmap, bool accel_enabled) {
    skity::sw_accel::SetEnabled(accel_enabled);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(bitmap);
    dl->Draw(canvas.get());
  };
  replay(&legacy, false);
  replay(&accel, true);
  // The same scene on a kBGRA surface: the accelerated replay must match the
  // legacy scalar replay (gradients keep the LUT tolerance).
  replay(&legacy_bgra, false);
  replay(&accel_bgra, true);

  const auto compare = [&](const skity::Bitmap& ref, const skity::Bitmap& out,
                           const char* what) {
    const uint32_t* lp = reinterpret_cast<const uint32_t*>(ref.GetPixelAddr());
    const uint32_t* ap = reinterpret_cast<const uint32_t*>(out.GetPixelAddr());
    for (int32_t y = 0; y < kH; y++) {
      for (int32_t x = 0; x < kW; x++) {
        const size_t i = static_cast<size_t>(y) * kW + x;
        // Top 56 rows are Solid + Image (bit-exact); bottom gradient rows
        // allow the standard 512-entry LUT tolerance (<= 4 per channel).
        const int32_t tol = y >= 58 ? 4 : 0;
        for (int shift = 0; shift < 32; shift += 8) {
          const int32_t d = static_cast<int32_t>((ap[i] >> shift) & 0xff) -
                            static_cast<int32_t>((lp[i] >> shift) & 0xff);
          ASSERT_LE(std::abs(d), tol)
              << what << " pixel (" << x << ", " << y << ") legacy=" << std::hex
              << lp[i] << " accel=" << ap[i];
        }
      }
    }
  };
  compare(legacy, accel, "RGBA");
  compare(legacy_bgra, accel_bgra, "BGRA");
}

// ---------------------------------------------------------------------------
// #5: StackBlur SIMD acceleration (serial + parallel, isotropic + anisotropic)
// ---------------------------------------------------------------------------

TEST(SWAccel, StackBlurMatchesScalarReference) {
  struct SizeCase {
    uint32_t w;
    uint32_t h;
  };
  const SizeCase sizes[] = {
      {1, 1}, {1, 17}, {19, 1}, {7, 5}, {37, 23}, {96, 80},
  };
  struct RadiusCase {
    int32_t rx;
    int32_t ry;
  };
  const RadiusCase radii[] = {
      {1, 1}, {2, 2}, {5, 5}, {15, 3}, {10, 0}, {0, 10}, {20, 20}, {254, 254},
  };

  uint32_t state = 0xcafebabeu;
  auto* ctx = skity::SWContext::Get();
  const bool prev_parallel = ctx->ParallelEnabled();

  for (const SizeCase& sz : sizes) {
    for (skity::ColorType color_type :
         {skity::ColorType::kRGBA, skity::ColorType::kBGRA}) {
      skity::Bitmap src(sz.w, sz.h, skity::AlphaType::kPremul_AlphaType,
                        color_type);
      uint8_t* sp = src.GetPixelAddr();
      const size_t total_bytes =
          static_cast<size_t>(sz.w) * static_cast<size_t>(sz.h) * 4;
      for (size_t i = 0; i < total_bytes; i++) {
        sp[i] = static_cast<uint8_t>(NextRandom(state) & 0xff);
      }

      for (const RadiusCase& rc : radii) {
        if (rc.rx == 254 &&
            (sz.w > 37 || color_type == skity::ColorType::kBGRA)) {
          continue;
        }
        skity::Bitmap scalar_dst(
            sz.w, sz.h, skity::AlphaType::kPremul_AlphaType, color_type);
        skity::Bitmap accel_dst(sz.w, sz.h, skity::AlphaType::kPremul_AlphaType,
                                color_type);
        skity::Bitmap parallel_dst(
            sz.w, sz.h, skity::AlphaType::kPremul_AlphaType, color_type);

        ctx->SetParallelEnabled(false);
        skity::sw_accel::SetEnabled(false);
        skity::SWStackBlur(&src, &scalar_dst, rc.rx, rc.ry).Blur();

        skity::sw_accel::SetEnabled(true);
        skity::SWStackBlur(&src, &accel_dst, rc.rx, rc.ry).Blur();

        ctx->SetParallelEnabled(true);
        skity::SWStackBlur(&src, &parallel_dst, rc.rx, rc.ry).Blur();
        ctx->SetParallelEnabled(prev_parallel);

        const uint8_t* ep = scalar_dst.GetPixelAddr();
        const uint8_t* ap = accel_dst.GetPixelAddr();
        const uint8_t* pp = parallel_dst.GetPixelAddr();
        for (size_t i = 0; i < total_bytes; i++) {
          ASSERT_EQ(ep[i], ap[i])
              << "serial mismatch size=" << sz.w << "x" << sz.h
              << " r=" << rc.rx << "," << rc.ry << " byte=" << i;
          ASSERT_EQ(ep[i], pp[i])
              << "parallel mismatch size=" << sz.w << "x" << sz.h
              << " r=" << rc.rx << "," << rc.ry << " byte=" << i;
        }
      }
    }
  }
}

// The drop-shadow tint kernel must match DropShadowImageFilter's scalar
// per-pixel loop to the bit: coverage is the blurred word's alpha byte, the
// new alpha is MulDiv255Round(coverage, shadow alpha), RGB is the shadow
// color (straight), and a zero new alpha writes exactly 0
// (Color_TRANSPARENT). Words are the relabeled kRGBA memory layout.
TEST(SWAccel, DropShadowTintMatchesScalarChain) {
  constexpr int32_t kW = 73;  // spans the vector and the scalar tail
  constexpr int32_t kH = 9;
  uint32_t state = 0x160f53b1u;
  for (uint32_t color :
       {0xff204060u, 0x8070a0d0u, 0x01ffffffu, 0x00abcdefu, 0xff000000u}) {
    const auto color_a = static_cast<uint8_t>(color >> 24);
    std::vector<uint32_t> blurred(kW * kH);
    for (auto& px : blurred) {
      px = RandomColor(state);  // premul words stand in for the blur output
      if ((NextRandom(state) % 16) == 0) {
        px &= 0x00ffffffu;  // zero-coverage pixels hit the zero write
      }
    }
    std::vector<uint32_t> expect = blurred;
    for (auto& px : expect) {
      const auto coverage = static_cast<uint8_t>(px >> 24);
      const auto alpha =
          static_cast<uint8_t>(skity::MulDiv255Round(coverage, color_a));
      px = alpha ? skity::PMColorSwapRB(skity::ColorSetA(color, alpha)) : 0u;
    }
    std::vector<uint32_t> actual = blurred;
    ASSERT_TRUE(skity::sw_accel::TintShadowRows(
        reinterpret_cast<uint8_t*>(actual.data()), static_cast<size_t>(kW) * 4,
        kW, kH, color))
        << "color " << std::hex << color;
    for (size_t i = 0; i < expect.size(); i++) {
      ASSERT_EQ(expect[i], actual[i])
          << "color " << std::hex << color << " pixel " << i << " (x "
          << (i % kW) << ", y " << (i / kW) << ")";
    }
  }
}

// End-to-end A/B: the whole DropShadowImageFilter chain (StackBlur + tint +
// the two DrawImage composites) renders identically with the accelerator on
// and off.
static void DrawDropShadowScene(skity::Canvas* canvas) {
  skity::Paint paint;
  paint.SetAntiAlias(true);
  skity::Path path;
  path.AddRect(skity::Rect::MakeXYWH(12.f, 12.f, 60.f, 40.f));
  path.AddCircle(58.f, 42.f, 22.f);
  paint.SetImageFilter(skity::ImageFilters::DropShadow(
      6.f, -5.f, 4.f, 4.f, skity::ColorSetARGB(160, 20, 40, 60), nullptr));
  canvas->DrawPath(path, paint);
  // The content pass on top exercises the unfiltered DrawImage composite
  // over the freshly tinted shadow.
  paint.SetImageFilter(nullptr);
  canvas->DrawPath(path, paint);
}

TEST(SWAccel, DropShadowCanvasAccelMatchesLegacy) {
  constexpr int32_t kW = 96;
  constexpr int32_t kH = 72;

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  DrawDropShadowScene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  DrawDropShadowScene(accel_canvas.get());

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  for (size_t i = 0; i < static_cast<size_t>(kW) * kH; i++) {
    ASSERT_EQ(lp[i], ap[i])
        << "pixel " << i << " (x " << (i % kW) << ", y " << (i / kW) << ")"
        << std::hex << ": legacy " << lp[i] << " accel " << ap[i];
  }
}

// Scalar mirror of the morph<> procs: per-byte-channel clamped-window
// min / max with the radius clamped to the pass extent - 1.
static void ReferenceMorph(const uint8_t* src, size_t src_stride, uint8_t* dst,
                           size_t dst_stride, int32_t width, int32_t height,
                           int32_t radius, bool vertical, bool dilate) {
  const int32_t extent = vertical ? height : width;
  const int32_t r = radius < extent - 1 ? radius : extent - 1;
  for (int32_t y = 0; y < height; y++) {
    for (int32_t x = 0; x < width; x++) {
      uint8_t px[4];
      for (int32_t c = 0; c < 4; c++) {
        int32_t acc = dilate ? 0 : 255;
        const int32_t center = vertical ? y : x;
        const int32_t lo = center - r > 0 ? center - r : 0;
        const int32_t hi = center + r < extent - 1 ? center + r : extent - 1;
        for (int32_t t = lo; t <= hi; t++) {
          const size_t tx =
              vertical ? static_cast<size_t>(x) : static_cast<size_t>(t);
          const size_t ty =
              vertical ? static_cast<size_t>(t) : static_cast<size_t>(y);
          const int32_t v =
              src[ty * src_stride + tx * 4 + static_cast<size_t>(c)];
          acc = dilate ? (v > acc ? v : acc) : (v < acc ? v : acc);
        }
        px[c] = static_cast<uint8_t>(acc);
      }
      memcpy(dst + static_cast<size_t>(y) * dst_stride +
                 static_cast<size_t>(x) * 4,
             px, 4);
    }
  }
}

// Both morphology kernels against the scalar morph<> chain: erode and
// dilate, radii across the padded brute-force sweep and the dyadic levels
// (17/40 push the window past every vector length this repo builds), sizes
// across the vector and tail, radius >= extent clamping, and the row/column
// range parameters leaving the rest of the buffer untouched. Bit-exact.
TEST(SWAccel, MorphRowsMatchScalarChain) {
  ASSERT_TRUE(skity::sw_accel::Validate());
  constexpr int32_t kW = 73;
  constexpr int32_t kH = 37;
  uint32_t state = 0x2f6a91c7u;
  std::vector<uint8_t> src(static_cast<size_t>(kW) * kH * 4);
  for (auto& b : src) {
    b = static_cast<uint8_t>(NextRandom(state) & 0xff);
    if ((NextRandom(state) % 16) == 0) {
      b = NextRandom(state) & 1 ? 0 : 255;  // identity extremes in the data
    }
  }

  std::vector<uint8_t> expect(src.size());
  std::vector<uint8_t> actual(src.size());
  for (bool dilate : {false, true}) {
    for (int32_t radius : {1, 2, 3, 5, 7, 15, 40, kW, kH + 5}) {
      for (int32_t w : {2, 3, 9, 16, 31, kW}) {
        for (int32_t h : {2, 5, kH}) {
          const size_t stride = static_cast<size_t>(w) * 4;
          ReferenceMorph(src.data(), stride, expect.data(), stride, w, h,
                         radius, false, dilate);
          memset(actual.data(), 0xcc, actual.size());
          ASSERT_TRUE(skity::sw_accel::MorphHorizontalRows(
              src.data(), stride, actual.data(), stride, w, h, radius, dilate,
              0, h))
              << "dilate " << dilate << " radius " << radius << " " << w << "x"
              << h;
          for (int32_t y = 0; y < h; y++) {
            for (size_t i = 0; i < stride; i++) {
              ASSERT_EQ(expect[static_cast<size_t>(y) * stride + i],
                        actual[static_cast<size_t>(y) * stride + i])
                  << "dilate " << dilate << " radius " << radius << " " << w
                  << "x" << h << " byte " << i << " row " << y;
            }
          }

          ReferenceMorph(src.data(), stride, expect.data(), stride, w, h,
                         radius, true, dilate);
          memset(actual.data(), 0xcc, actual.size());
          ASSERT_TRUE(skity::sw_accel::MorphVerticalRows(
              src.data(), stride, actual.data(), stride, w, h, radius, dilate,
              0, w * 4))
              << "dilate " << dilate << " radius " << radius << " " << w << "x"
              << h;
          for (int32_t y = 0; y < h; y++) {
            for (size_t i = 0; i < stride; i++) {
              ASSERT_EQ(expect[static_cast<size_t>(y) * stride + i],
                        actual[static_cast<size_t>(y) * stride + i])
                  << "dilate " << dilate << " radius " << radius << " " << w
                  << "x" << h << " byte " << i << " row " << y;
            }
          }
        }
      }
    }
  }

  // Range parameters: rows [1, h) and byte columns [4, stride) are
  // rewritten, the rest of the buffer keeps its fill.
  const int32_t w = 21;
  const int32_t h = 11;
  const size_t stride = static_cast<size_t>(w) * 4;
  ReferenceMorph(src.data(), stride, expect.data(), stride, w, h, 3, false,
                 true);
  memset(actual.data(), 0xcc, actual.size());
  ASSERT_TRUE(skity::sw_accel::MorphHorizontalRows(
      src.data(), stride, actual.data(), stride, w, h, 3, true, 1, h));
  for (int32_t y = 0; y < h; y++) {
    for (size_t i = 0; i < stride; i++) {
      const uint8_t want =
          y == 0 ? 0xcc : expect[static_cast<size_t>(y) * stride + i];
      ASSERT_EQ(want, actual[static_cast<size_t>(y) * stride + i])
          << "row range byte " << i << " row " << y;
    }
  }
  ReferenceMorph(src.data(), stride, expect.data(), stride, w, h, 3, true,
                 false);
  memset(actual.data(), 0xcc, actual.size());
  ASSERT_TRUE(skity::sw_accel::MorphVerticalRows(
      src.data(), stride, actual.data(), stride, w, h, 3, false, 4, stride));
  for (int32_t y = 0; y < h; y++) {
    for (size_t i = 0; i < stride; i++) {
      const uint8_t want =
          i < 4 ? 0xcc : expect[static_cast<size_t>(y) * stride + i];
      ASSERT_EQ(want, actual[static_cast<size_t>(y) * stride + i])
          << "column range byte " << i << " row " << y;
    }
  }

  // Degenerate requests hand control back to the caller: radius 0 and a
  // single-pixel pass extent are the scalar procs' identity cases.
  EXPECT_FALSE(skity::sw_accel::MorphHorizontalRows(
      src.data(), stride, actual.data(), stride, w, h, 0, true, 0, h));
  EXPECT_FALSE(skity::sw_accel::MorphHorizontalRows(
      src.data(), stride, actual.data(), stride, 1, h, 3, true, 0, h));
  EXPECT_FALSE(skity::sw_accel::MorphVerticalRows(
      src.data(), stride, actual.data(), stride, w, 1, 3, true, 0, 4));
}

// End-to-end A/B: the whole MorphologyImageFilter chain (X pass, tmp, Y
// pass, the DrawImage composite) renders identically with the accelerator on
// and off, including the fractional radius that truncates the X pass to a
// scalar identity copy.
static void DrawMorphologyScene(skity::Canvas* canvas) {
  skity::Paint bg;
  bg.SetColor(skity::ColorSetARGB(255, 28, 28, 34));
  canvas->DrawRect(skity::Rect::MakeWH(96, 72), bg);

  skity::Paint paint;
  paint.SetAntiAlias(true);
  paint.SetColor(skity::ColorSetARGB(255, 220, 60, 60));
  paint.SetImageFilter(skity::ImageFilters::Dilate(3.f, 5.f));
  canvas->DrawRect(skity::Rect::MakeXYWH(8, 8, 40, 28), paint);

  paint.SetImageFilter(skity::ImageFilters::Erode(4.f, 2.f));
  paint.SetColor(skity::ColorSetARGB(255, 40, 180, 90));
  canvas->DrawCircle(62, 44, 18, paint);

  // radius 0.5 truncates to an identity X pass; only the Y pass filters.
  paint.SetImageFilter(skity::ImageFilters::Dilate(0.5f, 3.f));
  paint.SetColor(skity::ColorSetARGB(200, 200, 160, 30));
  canvas->DrawRect(skity::Rect::MakeXYWH(52, 8, 36, 20), paint);
}

TEST(SWAccel, MorphologyCanvasAccelMatchesLegacy) {
  constexpr int32_t kW = 96;
  constexpr int32_t kH = 72;

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  DrawMorphologyScene(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  DrawMorphologyScene(accel_canvas.get());

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  for (size_t i = 0; i < static_cast<size_t>(kW) * kH; i++) {
    ASSERT_EQ(lp[i], ap[i])
        << "pixel " << i << " (x " << (i % kW) << ", y " << (i / kW) << ")"
        << std::hex << ": legacy " << lp[i] << " accel " << ap[i];
  }
}

// The Matrix / SRGBGamma row kernels against the scalar FilterColor chain:
// coefficient sets that stress the int16 quantization, the truncating /255
// and both clamp directions, rows past the vector and across the tail, both
// destination word orders. Bit-exact. (The stage walk - Blend arms, Compose
// ordering - rides the same kernels and is covered end-to-end by
// ColorFilterCanvasAccelMatchesLegacy above.)
TEST(SWAccel, ColorFilterMatrixGammaRowsMatchScalar) {
  ASSERT_TRUE(skity::sw_accel::Validate());
  constexpr int32_t kN = 73;
  uint32_t state = 0x5d3a81cfu;
  std::vector<uint32_t> row(kN);
  for (auto& w : row) {
    w = NextRandom(state);
    if ((NextRandom(state) % 8) == 0) {
      // premul-legal words and transparent/opaque edges
      const uint32_t a = NextRandom(state) % 256;
      const uint32_t c = a == 0 ? 0 : NextRandom(state) % (a + 1);
      w = (a << 24) | (c << 16) | (c << 8) | c;
    }
  }

  const float kMatrices[][20] = {
      {1.f, 0.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f,
       0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f},
      {0.7f, -0.2f, 0.1f, 0.f,  10.f, -0.3f, 0.9f, -0.1f, 0.f, -20.f,
       0.1f, -0.2f, 0.8f, 0.1f, 5.f,  0.f,   0.f,  0.f,   1.f, 0.f},
      {128.4f, 0.f, 0.f,   0.f,   -16000.f, 0.f,  -128.4f, 0.f,  0.f,   16000.f,
       0.f,    0.f, 64.2f, 64.2f, -8000.f,  0.5f, 0.5f,    0.5f, -1.5f, 127.f},
  };
  for (const auto& matrix : kMatrices) {
    // Constructed directly: the factory folds the identity matrix to
    // nullptr, and the identity is a valid A/B arm here.
    const skity::MatrixColorFilter filter(matrix);
    const int16_t* matrix_i16 = filter.GetMatrixI16();
    ASSERT_NE(matrix_i16, nullptr);
    for (bool dst_bgra : {false, true}) {
      std::vector<uint32_t> actual = row;
      ASSERT_TRUE(skity::sw_accel::ApplyMatrixColorFilterRow(
          actual.data(), kN, matrix_i16, dst_bgra));
      for (int32_t i = 0; i < kN; i++) {
        const uint32_t src = dst_bgra ? row[i] : skity::PMColorSwapRB(row[i]);
        const uint32_t expect = filter.FilterColor(src);
        const uint32_t want = dst_bgra ? expect : skity::PMColorSwapRB(expect);
        ASSERT_EQ(want, actual[i])
            << "matrix filter word " << i << " bgra " << dst_bgra << std::hex
            << " want " << want << " actual " << actual[i];
      }
    }
  }

  const auto kGammas = std::vector<std::shared_ptr<skity::ColorFilter>>{
      skity::ColorFilters::LinearToSRGBGamma(),
      skity::ColorFilters::SRGBToLinearGamma()};
  for (const auto& filter : kGammas) {
    ASSERT_NE(filter, nullptr);
    const uint8_t* table =
        static_cast<skity::SRGBGammaColorFilter*>(As_CFB(filter.get()))
            ->GetTable();
    for (bool dst_bgra : {false, true}) {
      std::vector<uint32_t> actual = row;
      ASSERT_TRUE(skity::sw_accel::ApplyGammaColorFilterRow(actual.data(), kN,
                                                            table, dst_bgra));
      for (int32_t i = 0; i < kN; i++) {
        const uint32_t src = dst_bgra ? row[i] : skity::PMColorSwapRB(row[i]);
        const uint32_t expect = filter->FilterColor(src);
        const uint32_t want = dst_bgra ? expect : skity::PMColorSwapRB(expect);
        ASSERT_EQ(want, actual[i])
            << "gamma filter word " << i << " bgra " << dst_bgra << std::hex
            << " want " << want << " actual " << actual[i];
      }
    }
  }
}

// End-to-end A/B for the color-space transform takeover: a P3-tagged
// premul image onto the sRGB surface (decode + gamut + encode), nearest and
// bilinear. The vector hn::Pow differs from the scalar sampler's libm powf
// in the last bits, so RGB carries a +/- 1 tolerance; alpha bytes pass
// through exactly.
TEST(SWAccel, ColorTransformImageAccelCloseToLegacy) {
  ASSERT_TRUE(skity::sw_accel::Validate());
  constexpr int32_t kSize = 96;
  skity::Pixmap pixmap(kSize, kSize, skity::AlphaType::kPremul_AlphaType,
                       skity::ColorType::kRGBA);
  ASSERT_TRUE(pixmap.SetColorInfo(skity::AlphaType::kPremul_AlphaType,
                                  skity::ColorType::kRGBA,
                                  skity::ColorSpace::DisplayP3()));
  uint32_t state = 0x36f2c1d5u;
  for (int32_t y = 0; y < kSize; y++) {
    for (int32_t x = 0; x < kSize; x++) {
      const uint32_t a = 128 + (NextRandom(state) % 128);
      const uint32_t r = NextRandom(state) % (a + 1);
      const uint32_t g = NextRandom(state) % (a + 1);
      const uint32_t b = NextRandom(state) % (a + 1);
      pixmap.WritableAddr8(x, y)[0] = static_cast<uint8_t>(r);
      pixmap.WritableAddr8(x, y)[1] = static_cast<uint8_t>(g);
      pixmap.WritableAddr8(x, y)[2] = static_cast<uint8_t>(b);
      pixmap.WritableAddr8(x, y)[3] = static_cast<uint8_t>(a);
    }
  }
  auto image = skity::Image::MakeImage(
      std::shared_ptr<skity::Pixmap>(&pixmap, [](skity::Pixmap*) {}));

  auto draw = [&](skity::Canvas* canvas) {
    skity::Paint paint;
    canvas->DrawImageRect(image, skity::Rect::MakeWH(kSize, kSize),
                          skity::Rect::MakeXYWH(0, 0, kSize, kSize),
                          skity::SamplingOptions{}, &paint);
    canvas->DrawImageRect(image, skity::Rect::MakeWH(kSize, kSize),
                          skity::Rect::MakeXYWH(0, 0, kSize / 2, kSize / 2),
                          skity::SamplingOptions{skity::FilterMode::kLinear,
                                                 skity::MipmapMode::kNone},
                          &paint);
  };

  skity::sw_accel::SetEnabled(false);
  skity::Bitmap legacy(kSize, kSize, skity::AlphaType::kPremul_AlphaType);
  auto legacy_canvas = skity::Canvas::MakeSoftwareCanvas(&legacy);
  draw(legacy_canvas.get());
  skity::sw_accel::SetEnabled(true);

  skity::Bitmap accel(kSize, kSize, skity::AlphaType::kPremul_AlphaType);
  auto accel_canvas = skity::Canvas::MakeSoftwareCanvas(&accel);
  draw(accel_canvas.get());

  const uint32_t* lp = reinterpret_cast<const uint32_t*>(legacy.GetPixelAddr());
  const uint32_t* ap = reinterpret_cast<const uint32_t*>(accel.GetPixelAddr());
  for (size_t i = 0; i < static_cast<size_t>(kSize) * kSize; i++) {
    for (int c = 0; c < 4; c++) {
      const int shift = c * 8;
      const int lv = static_cast<int>((lp[i] >> shift) & 0xff);
      const int av = static_cast<int>((ap[i] >> shift) & 0xff);
      ASSERT_LE(std::abs(lv - av), c == 3 ? 0 : 1)
          << "pixel " << i << " (x " << (i % kSize) << ", y " << (i / kSize)
          << ") channel " << c << ": legacy " << lv << " accel " << av;
    }
  }
}

TEST(SWAccel, CoverageOpsAndSolidBlitterMatchScalar) {
  ASSERT_TRUE(skity::sw_accel::Validate());
  uint32_t state = 0x71e29b41u;

  for (size_t n : {size_t{0}, size_t{1}, size_t{7}, size_t{8}, size_t{15},
                   size_t{16}, size_t{31}, size_t{32}, size_t{63}, size_t{64},
                   size_t{73}, size_t{137}}) {
    std::vector<uint8_t> a(n);
    std::vector<uint8_t> b(n);
    std::vector<uint8_t> mul_out(n);
    std::vector<uint16_t> acc_run(n);
    std::vector<uint16_t> acc_run_ref(n);
    std::vector<uint16_t> acc_alphas(n);
    std::vector<uint16_t> acc_alphas_ref(n);
    std::vector<uint16_t> clamp_in(n);
    std::vector<uint8_t> clamp_out(n);
    for (size_t i = 0; i < n; i++) {
      a[i] = static_cast<uint8_t>(NextRandom(state) & 0xff);
      b[i] = static_cast<uint8_t>(NextRandom(state) & 0xff);
      mul_out[i] = a[i];
      acc_run[i] = acc_run_ref[i] =
          static_cast<uint16_t>(NextRandom(state) % 400);
      acc_alphas[i] = acc_alphas_ref[i] =
          static_cast<uint16_t>(NextRandom(state) % 400);
      clamp_in[i] = static_cast<uint16_t>(NextRandom(state) % 600);
    }
    const uint8_t run_alpha =
        static_cast<uint8_t>(1 + (NextRandom(state) % 255));
    skity::sw_accel::MulAlphaRow(mul_out.data(), b.data(), n);
    skity::sw_accel::AddCoverageRun(acc_run.data(), n, run_alpha);
    skity::sw_accel::AddCoverageAlphas(acc_alphas.data(), a.data(), n);
    skity::sw_accel::ClampCoverageRow(clamp_in.data(), clamp_out.data(), n);
    for (size_t i = 0; i < n; i++) {
      EXPECT_EQ(mul_out[i],
                static_cast<uint8_t>(skity::MulDiv255Round(a[i], b[i])))
          << "n=" << n << " i=" << i;
      EXPECT_EQ(acc_run[i], static_cast<uint16_t>(acc_run_ref[i] + run_alpha))
          << "n=" << n << " i=" << i;
      EXPECT_EQ(acc_alphas[i], static_cast<uint16_t>(acc_alphas_ref[i] + a[i]))
          << "n=" << n << " i=" << i;
      EXPECT_EQ(clamp_out[i],
                clamp_in[i] >= 255 ? 255 : static_cast<uint8_t>(clamp_in[i]))
          << "n=" << n << " i=" << i;
    }
  }

  // FillSolidRect and SolidBlitter (span + mask row) across every BlendMode.
  constexpr int32_t kW = 53;
  constexpr int32_t kH = 11;
  std::vector<uint32_t> base_px(static_cast<size_t>(kW) * kH);
  for (uint32_t& px : base_px) {
    const uint8_t a = static_cast<uint8_t>(NextRandom(state) & 0xff);
    const uint8_t r = static_cast<uint8_t>(NextRandom(state) % (a + 1));
    const uint8_t g = static_cast<uint8_t>(NextRandom(state) % (a + 1));
    const uint8_t b = static_cast<uint8_t>(NextRandom(state) % (a + 1));
    px = skity::PMColorSwapRB(skity::ColorSetARGB(a, r, g, b));
  }
  std::vector<uint8_t> mask_row(kW);
  for (int32_t i = 0; i < kW; i++) {
    mask_row[i] = static_cast<uint8_t>(NextRandom(state) & 0xff);
  }
  const uint32_t src_pm = skity::ColorSetARGB(190, 140, 75, 180);

  for (int m = 0; m <= static_cast<int>(skity::BlendMode::kLastMode); m++) {
    const auto mode = static_cast<skity::BlendMode>(m);
    std::vector<uint32_t> rect_dst = base_px;
    std::vector<uint32_t> rect_ref = base_px;
    ASSERT_TRUE(skity::sw_accel::FillSolidRect(
        mode, src_pm, reinterpret_cast<uint8_t*>(rect_dst.data()), kW * 4, kW,
        kH, 3, 2, 41, 7, false));
    for (int32_t y = 2; y < 9; y++) {
      for (int32_t x = 3; x < 44; x++) {
        uint32_t& d = rect_ref[static_cast<size_t>(y) * kW + x];
        d = skity::PMColorSwapRB(
            skity::PorterDuffBlend(src_pm, skity::PMColorSwapRB(d), mode));
      }
    }
    ASSERT_EQ(rect_dst, rect_ref) << "FillSolidRect mode=" << m;

    std::vector<uint32_t> blit_dst = base_px;
    std::vector<uint32_t> blit_ref = base_px;
    skity::sw_accel::SolidBlitter blitter;
    ASSERT_TRUE(skity::sw_accel::InitSolidBlitter(
        mode, src_pm, reinterpret_cast<uint8_t*>(blit_dst.data()), kW * 4, kW,
        kH, false, &blitter));
    skity::sw_accel::BlitSolidSpan(blitter, 5, 1, 33, 137);
    skity::sw_accel::BlitSolidMaskRow(blitter, 2, 4, mask_row.data() + 2, 47);
    for (int32_t x = 5; x < 38; x++) {
      uint32_t& d = blit_ref[static_cast<size_t>(1) * kW + x];
      const uint32_t d_pm = skity::PMColorSwapRB(d);
      d = skity::PMColorSwapRB(skity::ApplyCoverage(
          skity::PorterDuffBlend(src_pm, d_pm, mode), d_pm, 137));
    }
    for (int32_t x = 2; x < 49; x++) {
      uint32_t& d = blit_ref[static_cast<size_t>(4) * kW + x];
      const uint32_t d_pm = skity::PMColorSwapRB(d);
      d = skity::PMColorSwapRB(skity::ApplyCoverage(
          skity::PorterDuffBlend(src_pm, d_pm, mode), d_pm, mask_row[x]));
    }
    ASSERT_EQ(blit_dst, blit_ref) << "SolidBlitter mode=" << m;
  }
}

TEST(SWAccel, RowDirectAndRectFastPathMatchLegacy) {
  ASSERT_TRUE(skity::sw_accel::Validate());
  constexpr uint32_t kW = 160;
  constexpr uint32_t kH = 140;

  auto render_scene = [&](bool accel_enabled, skity::Bitmap* out) {
    const bool prev = skity::sw_accel::IsEnabled();
    skity::sw_accel::SetEnabled(accel_enabled);
    auto canvas = skity::Canvas::MakeSoftwareCanvas(out);
    ASSERT_TRUE(canvas);

    // DrawPaint (integer full-surface fast path).
    skity::Paint bg;
    bg.SetColor(skity::ColorSetARGB(255, 240, 244, 248));
    canvas->DrawPaint(bg);

    // Integer-aligned and fractional DrawRects (solid, blend mode, color
    // filter, negative scale).
    skity::Paint rect_paint;
    rect_paint.SetStyle(skity::Paint::kFill_Style);
    rect_paint.SetColor(skity::ColorSetARGB(220, 40, 110, 220));
    canvas->DrawRect(skity::Rect::MakeXYWH(8.f, 6.f, 44.f, 30.f), rect_paint);
    canvas->DrawRect(skity::Rect::MakeXYWH(12.3f, 10.7f, 28.4f, 19.6f),
                     rect_paint);

    rect_paint.SetBlendMode(skity::BlendMode::kMultiply);
    rect_paint.SetColorFilter(skity::ColorFilters::Blend(
        skity::ColorSetARGB(180, 210, 90, 40), skity::BlendMode::kSrcATop));
    canvas->Save();
    canvas->Translate(110.f, 40.f);
    canvas->Scale(-1.f, 1.f);
    canvas->DrawRect(skity::Rect::MakeXYWH(0.f, 0.f, 36.f, 24.f), rect_paint);
    canvas->Restore();

    // Self-intersecting EvenOdd star + curves (row-direct solid + AA mask).
    skity::Path star;
    star.SetFillType(skity::Path::PathFillType::kEvenOdd);
    star.MoveTo(70.f, 12.f);
    star.LineTo(32.f, 118.f);
    star.LineTo(118.f, 46.f);
    star.LineTo(22.f, 46.f);
    star.LineTo(108.f, 118.f);
    star.Close();
    skity::Paint star_paint;
    star_paint.SetStyle(skity::Paint::kFill_Style);
    star_paint.SetAntiAlias(true);
    star_paint.SetColor(skity::ColorSetARGB(140, 220, 45, 65));
    canvas->DrawPath(star, star_paint);

    // Cubic & conic curves with stroke under an opaque rect clip.
    canvas->Save();
    canvas->ClipRect(skity::Rect::MakeXYWH(20.f, 20.f, 120.f, 100.f));
    skity::Path curve;
    curve.MoveTo(15.f, 90.f);
    curve.CubicTo(40.f, 10.f, 110.f, 130.f, 145.f, 50.f);
    curve.ConicTo(130.f, 120.f, 15.f, 90.f, 0.7071f);
    curve.Close();
    skity::Paint curve_paint;
    curve_paint.SetStyle(skity::Paint::kStrokeAndFill_Style);
    curve_paint.SetStrokeWidth(3.5f);
    curve_paint.SetAntiAlias(true);
    curve_paint.SetFillColor(0.2f, 0.7f, 0.4f, 0.65f);
    curve_paint.SetStrokeColor(0.9f, 0.6f, 0.1f, 0.85f);
    canvas->DrawPath(curve, curve_paint);
    canvas->Restore();

    // Run-encoded circular path clip + shapes + clipped text (exercises
    // DirectSolidEmit*Clipped and BlendGlyphMaskWindow MulAlphaRow SIMD).
    canvas->Save();
    skity::Path clip_circle;
    clip_circle.AddCircle(80.f, 70.f, 48.f);
    canvas->ClipPath(clip_circle);

    skity::Paint clipped_paint;
    clipped_paint.SetAntiAlias(true);
    clipped_paint.SetColor(skity::ColorSetARGB(170, 90, 40, 200));
    clipped_paint.SetBlendMode(skity::BlendMode::kScreen);
    canvas->DrawRect(skity::Rect::MakeXYWH(30.f, 30.f, 100.f, 80.f),
                     clipped_paint);
    canvas->DrawCircle(90.f, 75.f, 35.f, clipped_paint);

    if (auto typeface = skity::Typeface::GetDefaultTypeface()) {
      skity::Paint text_paint;
      text_paint.SetTypeface(typeface);
      text_paint.SetTextSize(26.f);
      text_paint.SetAntiAlias(true);
      text_paint.SetColor(skity::ColorSetARGB(230, 15, 25, 45));
      auto blob =
          skity::TextBlobBuilder().BuildTextBlob("Skity 01", text_paint);
      if (blob) {
        canvas->DrawTextBlob(blob.get(), 32.f, 82.f, text_paint);
      }
    }
    canvas->Restore();

    skity::sw_accel::SetEnabled(prev);
  };

  skity::Bitmap legacy(kW, kH, skity::AlphaType::kPremul_AlphaType);
  skity::Bitmap accel(kW, kH, skity::AlphaType::kPremul_AlphaType);
  render_scene(false, &legacy);
  render_scene(true, &accel);

  const uint8_t* lp = legacy.GetPixelAddr();
  const uint8_t* ap = accel.GetPixelAddr();
  const size_t bytes = static_cast<size_t>(kW) * kH * 4;
  for (size_t i = 0; i < bytes; i++) {
    ASSERT_EQ(lp[i], ap[i]) << "mismatch at byte " << i << " (pixel " << (i / 4)
                            << ", channel " << (i % 4) << ")";
  }

  // The whole scene on a kBGRA surface: row-direct solid, rect fast path,
  // clip composition and glyph masks must all stay byte-identical to the
  // legacy scalar replay.
  skity::Bitmap legacy_bgra(kW, kH, skity::AlphaType::kPremul_AlphaType,
                            skity::ColorType::kBGRA);
  skity::Bitmap accel_bgra(kW, kH, skity::AlphaType::kPremul_AlphaType,
                           skity::ColorType::kBGRA);
  render_scene(false, &legacy_bgra);
  render_scene(true, &accel_bgra);
  const uint8_t* lbp = legacy_bgra.GetPixelAddr();
  const uint8_t* abp = accel_bgra.GetPixelAddr();
  for (size_t i = 0; i < bytes; i++) {
    ASSERT_EQ(lbp[i], abp[i]) << "BGRA mismatch at byte " << i << " (pixel "
                              << (i / 4) << ", channel " << (i % 4) << ")";
  }
}

#endif  // SKITY_SW_ACCEL
