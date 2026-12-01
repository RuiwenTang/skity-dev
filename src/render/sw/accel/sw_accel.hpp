// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_RENDER_SW_ACCEL_SW_ACCEL_HPP
#define SRC_RENDER_SW_ACCEL_SW_ACCEL_HPP

#include <stddef.h>
#include <stdint.h>

#include <skity/graphic/blend_mode.hpp>
#include <skity/graphic/tile_mode.hpp>
#include <skity/macros.hpp>

#include "src/render/sw/sw_subpixel.hpp"

// Only the runtime switch is exported from the shared library (dev tooling
// such as the examples calls it); every other entry point is used inside
// the library or by targets that link skity_sw_accel statically, and stays
// hidden together with the Highway namespace. Unified C-ABI-only builds
// export nothing here either (SKITY_HIDE_CXX_API is defined on the
// skity_sw_accel target in that shape; see CMakeLists.txt).
//
// This reuses SKITY_API: SKITY_DLL / SKITY_WIN are self-defined by
// macros.hpp in every TU, so the macro expands to __declspec(dllexport)
// while compiling sw_accel.cpp too. That is what lifts the two symbols out
// of the statically linked skity_sw_accel into the skity.dll export table -
// the dllexport directive travels with the archive member, whereas
// CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS only scans the target's own objects and
// never sees symbols coming from static archives. Consumers bind through
// the skity.lib import library exactly like every other skity symbol.
#define SW_ACCEL_API SKITY_API

namespace skity {
namespace sw_accel {

// Known-answer health check over the dispatched SIMD target. Called by the
// renderer before the kernels are used (a failed check must disable the
// accelerator and fall back to the scalar path), and by unit tests. Returns
// false on mismatch.
bool Validate();

// Returns true once Validate() has passed; the first call runs the check
// (std::call_once). All accelerator entry points are no-ops / return false
// when this returns false.
bool Available();

// Dev/testing facility: process-global runtime switch for the accelerated
// path, on by default. A thin delegate over the process-wide SWContext
// singleton (SWContext::Get()->SetAccelEnabled/AccelEnabled), kept as an
// exported symbol for existing dev tooling. Defined in the skity target
// itself (one mirror per process), not in the skity_sw_accel archive: test
// and benchmark executables link the archive statically, and a switch
// defined there would shadow the shared library's copy, making A/B arms
// toggle a state the renderer never read. When off, the renderer falls back
// to the legacy scalar path within the same binary - for A/B comparisons of
// rendering results and performance. Takes effect on the next draw; canvases
// read the context per draw, no recreation needed. Compile-time exclusion
// (SKITY_SW_ACCEL=OFF) remains the packaging knob.
SW_ACCEL_API void SetEnabled(bool enabled);
SW_ACCEL_API bool IsEnabled();

// Fills a span list into a premul destination with a constant premul color,
// applying each span's coverage exactly like the legacy SolidColorBrush
// path (coverage folded into src via MulDiv255Round rounding, then the
// blend mode). The destination must be ColorType::kRGBA (memory bytes
// [R, G, B, A], little-endian u32 0xAABBGGRR); src_pm is a PMColor word
// (0xAARRGGBB).
// Spans are clamped to [0, width) x [0, height) like SWSpanBrush::Brush.
//
// Supported modes today: every Porter-Duff coeff mode (kClear through
// kScreen, including the kDst no-op). The caller must gate on
// SWContext::AccelEnabled() first (the kernels do not read the context
// themselves). Returns false (and does nothing) when the mode is
// unsupported or the accelerator is unavailable (Validate fuse), in which
// case the caller must use the legacy brush path.
bool FillSolidSpans(BlendMode mode, uint32_t src_pm, uint8_t* dst_base,
                    size_t row_bytes, int32_t width, int32_t height,
                    const Span* spans, size_t span_count);

// Returns true when FillSolidSpans supports the blend mode.
bool SupportsSolidMode(BlendMode mode);

// Precomputed, POD description of one gradient draw, built by the software
// brush after resolving the shader into stops and a device-space transform.
//
// The per-pixel t keeps the legacy evaluation order exactly (MapPoint of
// {x + 0.5f, y + 0.5f}, nearly-zero snapping, tile remap). The color for a
// given t comes from a 512-entry LUT built per draw by BuildGradientLUT()
// from the legacy chain (tile handling, stop scan, lerp, u8 conversion,
// rounding premul), interpolated between adjacent entries - the same design
// as Skia/blend2D CPU gradients. This trades bit-exactness with the scalar
// brush for speed: the difference is bounded by about 2 per channel, within
// the GPU cross-tolerance.
struct GradientParams {
  // 0 = linear (t = u), 1 = radial (t = sqrt(u*u + v*v)), 2 = sweep
  // (t = (Atan2(-v, -u) * 1/2pi + 0.5 + sweep_bias) * sweep_scale),
  // 3 = conical general (two-point quadratic, Skia design-doc case),
  // 4 = conical radial-degenerate (concentric circles, unequal radii),
  // 5 = conical strip-degenerate (concentric circles, equal radii).
  int32_t type;
  // Entries of points_to_unit_ (the unit-space matrix in device coordinates).
  // u = ((x + 0.5f) * m00 + (y + 0.5f) * m01) + m02, likewise v with m1x.
  // For conical types this is the device_to_local map; the case map below
  // applies AFTER it (two MapPoint calls, never composed - the scalar chain's
  // float order is kept).
  float m00, m01, m02;
  float m10, m11, m12;
  // skity::TileMode value (kClamp / kRepeat / kMirror / kDecal).
  int32_t tile_mode;
  // Paint alpha (255 * paint.GetAlphaF(), the GPU's gradient_info.
  // global_alpha uniform). The kernels fold it into the fetched LUT color
  // with MulDiv255Round rounding, exactly like the scalar brush; it is
  // NEVER baked into the LUT - the cache stays keyed on the stop table
  // only, so animated alpha reuses one entry. Defaults to opaque so a
  // zero-initialized params struct renders like the legacy brushes.
  uint8_t global_alpha = 255;

  // Sweep (type 2): t = ((Atan2(-v, -u) * k1Over2Pi + 0.5f) + sweep_bias) *
  // sweep_scale, the scalar SweepGradientColorBrush expression order.
  float sweep_bias;
  float sweep_scale;

  // Conical (types 3-5): second map applied to (u, v).
  // u2 = (u * n00 + v * n01) + n02, likewise v2 with n1x. Type 4 (radial
  // degenerate) leaves this unused and subtracts/scales directly.
  float n00, n01, n02;
  float n10, n11, n12;
  // General (type 3): f_ = r0/(r0-r1), renormalized r1^2, and the ends-swap
  // flag (t flips to 1 - t at the end through a uniform branch).
  float conical_f;
  float conical_r1sq;
  // Classification of the RENORMALIZED r1 against 1 (the scalar checks
  // |r1 - 1| < kNearlyZero and r1 > 1 on the radius, not its square):
  // 0 = near one (xt = (x^2+y^2)/2), 1 = r1 > 1 (single root), 2 = r1 < 1
  // (guarded two-root case).
  int32_t conical_r1_kind;
  int32_t conical_swap01;
  // Radial degenerate (type 4): scale = 1/|r1-r0| (abs), sign = +-1,
  // bias = r0/|r1-r0|.
  float conical_scale;
  float conical_sign;
  float conical_bias;
  // Center of the radial-degenerate case (the map is (p_local - c0) * scale).
  float conical_c0x;
  float conical_c0y;
  // Strip degenerate (type 5): r^2 with r = r0 / |c1 - c0|.
  float conical_r2;

  // Stop table consumed by BuildGradientLUT (the kernels only read the LUT).
  bool use_offsets;  // explicit offsets present (legacy early-out applies)
  float first_offset;
  // True when the stop table is already premultiplied (the non-zero
  // interpolation flag): interpolation stays in that domain and the
  // trailing rounding premul is skipped.
  bool premul_stops;
  // color_count >= 2 stops; colors is color_count * 4 floats (r, g, b, a).
  int32_t color_count;
  const float* seg_start;  // color_count - 1 entries
  const float* seg_end;    // color_count - 1 entries
  const float* colors;

  // Premul memory words (0xAABBGGRR) built by BuildGradientLUT; entries is
  // 512 and lut[i] is the legacy result at t = i / 511 (the last entry
  // holds the left limit at t = 1).
  const uint32_t* lut;
  int32_t lut_entries;
};

// Builds the 512-entry gradient LUT for the stop table in params (which must
// describe a supported gradient: color_count >= 2, finite transform, and
// seg tables covering every stop). Returns false without touching lut on
// unsupported input.
bool BuildGradientLUT(const GradientParams& params, uint32_t* lut);

// Returns a pointer to the 512-entry LUT for the stop table in params,
// building it on a cache miss. The LUT depends only on the stop table and
// tile mode - not on the transform - so animated gradients (same stops,
// moving matrix) reuse one entry across draws. The cache is per-thread and
// holds a few entries; the pointer stays valid only until the acquiring
// thread has acquired a few other gradients, so it MUST be consumed on the
// same thread, within the current draw - never handed to another thread
// (the slot can be evicted and overwritten under it, which corrupts output
// silently). Band-parallel callers should acquire per worker, or copy the
// 2KB table into the job. Returns nullptr on unsupported input (the caller
// falls back).
const uint32_t* AcquireGradientLUT(const GradientParams& params);

// Fills a span list with gradient colors fetched per pixel and blended with
// the given mode. Destination contract is the same as FillSolidSpans
// (premul ColorType::kRGBA; spans clamped to the surface). Coverage is
// folded into each fetched color with MulDiv255Round rounding, like the
// legacy brush.
//
// kSrc/kSrcOver fuse the fetch and the blend in one pass. Every other mode
// fetches each span row into a dense color buffer (the same fetch kernels)
// and blends it through the per-pixel-src engines - the row-buffer handoff
// keeps one blend call per chunk instead of per-pixel virtual work. The
// cross-channel HSL modes keep a scalar blend. Like FillSolidSpans, the
// caller must gate on SWContext::AccelEnabled() first. Returns false
// (without touching
// pixels) when the gradient type or blend mode is unsupported or the
// accelerator is unavailable (Validate fuse), in which case the caller must
// use the legacy brush path.
bool FillGradientSpans(const GradientParams& params, BlendMode mode,
                       uint8_t* dst_base, size_t row_bytes, int32_t width,
                       int32_t height, const Span* spans, size_t span_count);

// Returns true when FillGradientSpans supports the blend mode (every mode:
// fused kSrc/kSrcOver, variable-src engines for the rest, scalar HSL).
bool SupportsGradientMode(BlendMode mode);

// Precomputed, POD description of one image draw, built by the software
// brush from the shader's pixmap, transform and sampling options. The
// kernel reproduces the legacy PixmapBrush chain bit-exactly (the sampled
// color, its premul fold, the coverage fold and the blend), so accelerated
// and legacy output are identical - unlike the gradient LUT, there is no
// rounding headroom.
struct ImageParams {
  // Texture base pointer, ColorType::kRGBA memory (bytes [R, G, B, A],
  // little-endian u32 0xAABBGGRR) with tex_row_bytes stride.
  const uint8_t* texels;
  uint32_t tex_row_bytes;
  int32_t tex_width;
  int32_t tex_height;
  // Entries of points_to_unit_ (device pixel center -> unit uv), evaluated
  // exactly like the scalar MapPoint:
  // u = ((x + 0.5f) * m00 + (y + 0.5f) * m01) + m02, likewise v with m1x.
  float m00, m01, m02;
  float m10, m11, m12;
  // skity::TileMode values for the u (x) and v (y) axes.
  int32_t x_tile_mode;
  int32_t y_tile_mode;
  // FilterMode::kLinear (false = kNearest). Cubic sampling is not
  // accelerated; the scalar sampler handles it.
  bool bilinear;
  // Texture alpha type == kPremul (kUnpremul textures premultiply the
  // sampled color after filtering, like the scalar brush).
  bool src_premul;
  // Paint alpha (255 * paint.GetAlphaF(), the brush's global_alpha_). The
  // kernel folds it into the sampled color first and the raw span cover
  // second, each with MulDiv255Round - the scalar brush's sequential chain.
  // Defaults to opaque so a zero-initialized params struct renders like the
  // legacy brushes.
  uint8_t global_alpha = 255;
};

// Returns true when FillImageSpans supports the blend mode (kSrc/kSrcOver).
bool SupportsImageMode(BlendMode mode);

// Fills a span list with image colors fetched per pixel (nearest or bilinear
// filtering) and blended with the given mode. Destination contract is the
// same as FillSolidSpans (premul ColorType::kRGBA; spans clamped to the
// surface). Bit-exact with the legacy scalar brush for every supported
// configuration; kSrc / kSrcOver only.
//
// Like FillSolidSpans, the caller must gate on SWContext::AccelEnabled()
// first. Returns
// false (without touching pixels) when the configuration is unsupported or
// the accelerator is unavailable (Validate fuse), in which case the caller
// must use the legacy brush path.
bool FillImageSpans(const ImageParams& params, BlendMode mode,
                    uint8_t* dst_base, size_t row_bytes, int32_t width,
                    int32_t height, const Span* spans, size_t span_count);

// Blends a dense A8 glyph mask with a constant premul color: each mask byte
// is the pixel coverage, folded with global_alpha via MulDiv255Round and
// then into the color via MulDiv255Round (both rounding, exactly like the
// scalar brush; RoundMul(c, 255) == c keeps full-coverage lanes at the raw
// color), then blended with the given mode. The rect is clipped to the
// destination surface bounds; the
// mask pointer must cover [0, width) x [0, height) of the rect AFTER the
// clip (the caller shifts it, or lets this function do it - pass the
// unclipped rect and the mask covering it). kSrc / kSrcOver only; other
// modes go through the scalar mask blend. Like FillSolidSpans, the caller
// must gate on SWContext::AccelEnabled() first.
bool BlendMaskRect(BlendMode mode, uint32_t src_pm, uint8_t global_alpha,
                   uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                   int32_t dst_height, int32_t x, int32_t y,
                   const uint8_t* mask, size_t mask_stride, int32_t width,
                   int32_t height);

}  // namespace sw_accel
}  // namespace skity

#endif  // SRC_RENDER_SW_ACCEL_SW_ACCEL_HPP
