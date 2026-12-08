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
// export nothing here either (SKITY_HIDE_CXX_API is defined on the skity and
// skity_sw_accel targets in that shape; see CMakeLists.txt).
//
// This reuses SKITY_API: the two switch definitions live in sw_accel_switch.cc
// (compiled directly into the skity target, which defines
// SKITY_IMPLEMENTATION), so Windows builds export them from skity.dll and
// import them in consumers via skity.lib like every other skity symbol.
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

// Observability for the fuse: the stage name of the failed known-answer
// check, or nullptr while the dispatched kernels are healthy (a first query
// runs the check). A trip also LOGEs once - stage plus the dispatched SIMD
// target - and aborts in debug builds; release builds keep the silent
// scalar fallback. With SetValidateSkipped(true) the marker reads
// "validation skipped by request" instead.
const char* UnavailableReason();

// Name of the SIMD target Highway dispatched this process to (e.g. "AVX2",
// "NEON"), for diagnostics and telemetry next to UnavailableReason().
const char* DispatchedSimdTargetName();

// Escape hatch for deployments that accept running the SIMD kernels without
// the startup known-answer check: fixed pre-qualified hardware, or products
// that knowingly trade the correctness safety net for keeping the
// accelerated path. With the check skipped, a malfunctioning SIMD target
// renders wrong pixels instead of falling back to the scalar path (a trip
// is NOT a small-tolerance issue - per-family tolerances are already part
// of the checks). The skip reports itself (one warning; UnavailableReason
// keeps a marker). Must be set before the first accelerated draw - the
// check runs once per process and later toggles have no effect. Thin
// delegate over SWContext::SetValidateSkipped/ValidateSkipped, defined in
// the skity target like SetEnabled (one mirror per process).
SW_ACCEL_API void SetValidateSkipped(bool skipped);
SW_ACCEL_API bool ValidateSkipped();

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
// blend mode). The destination must be ColorType::kRGBA or kBGRA
// (little-endian u32 0xAABBGGRR / 0xAARRGGBB, selected by dst_bgra);
// src_pm is a PMColor word (0xAARRGGBB).
// Spans are clamped to [0, width) x [0, height) like SWSpanBrush::Brush.
//
// Supported modes today: every BlendMode (kClear through kLuminosity,
// including the kDst no-op); the separable advanced and HSL modes ride the
// same SolidRun* kernel table. The caller must gate on
// SWContext::AccelEnabled() first (the kernels do not read the context
// themselves). Returns false (and does nothing) when the mode is
// unsupported or the accelerator is unavailable (Validate fuse), in which
// case the caller must use the legacy brush path.
bool FillSolidSpans(BlendMode mode, uint32_t src_pm, uint8_t* dst_base,
                    size_t row_bytes, int32_t width, int32_t height,
                    const Span* spans, size_t span_count, bool dst_bgra);

// Fills an integer pixel rectangle [x, x+width) x [y, y+height) at full
// coverage (255), clipping to [0, dst_width) x [0, dst_height). Avoids Span
// list materialization for axis-aligned DrawRect / DrawPaint fast paths.
bool FillSolidRect(BlendMode mode, uint32_t src_pm, uint8_t* dst_base,
                   size_t row_bytes, int32_t dst_width, int32_t dst_height,
                   int32_t x, int32_t y, int32_t width, int32_t height,
                   bool dst_bgra);

// Pre-resolved dispatch state for row-direct solid blitting: initialized once
// per draw so per-row / per-run callbacks invoke the SIMD kernels directly
// without repeating Validate / mode dispatch lookups.
struct SolidBlitter {
  using RunFn = void (*)(uint8_t*, size_t, uint32_t);
  using CoverFn = void (*)(uint8_t*, size_t, uint32_t, uint32_t);
  using ApplyCoverFn = void (*)(uint8_t*, const uint8_t*, size_t, uint32_t);
  using MaskFn = void (*)(uint8_t*, const uint8_t*, size_t, uint32_t, uint32_t);
  using ApplyMaskFn = void (*)(uint8_t*, const uint8_t*, const uint8_t*,
                               size_t);

  uint8_t* dst_base = nullptr;
  size_t row_bytes = 0;
  int32_t dst_width = 0;
  int32_t dst_height = 0;
  uint32_t src_pm = 0;
  // src_pm expanded into the destination's memory word order once.
  uint32_t src_word = 0;
  bool bgra = false;
  BlendMode mode = BlendMode::kSrcOver;
  RunFn run_kernel = nullptr;
  CoverFn src_over_cover = nullptr;
  ApplyCoverFn apply_cover = nullptr;
  MaskFn mask_kernel = nullptr;
  ApplyMaskFn apply_mask = nullptr;
  bool needs_dst_copy = false;
  bool is_noop = false;
};

// Initializes a SolidBlitter for a premul kRGBA/kBGRA destination surface.
// Returns false when the accelerator is unavailable or mode is unsupported.
bool InitSolidBlitter(BlendMode mode, uint32_t src_pm, uint8_t* dst_base,
                      size_t row_bytes, int32_t dst_width, int32_t dst_height,
                      bool dst_bgra, SolidBlitter* out);

// Blends one constant-coverage horizontal span [x, x+len) on row y using a
// pre-initialized SolidBlitter (clips x/y against destination bounds).
void BlitSolidSpan(const SolidBlitter& blitter, int32_t x, int32_t y,
                   int32_t len, uint8_t cover);

// Blends one per-pixel A8 mask row [x, x+len) on row y using a pre-initialized
// SolidBlitter (clips x/y against destination bounds).
void BlitSolidMaskRow(const SolidBlitter& blitter, int32_t x, int32_t y,
                      const uint8_t* mask, int32_t len);

// Multiplies two A8 coverage rows in-place:
// dst[i] = MulDiv255Round(dst[i], src[i]), bit-exact with scalar.
// Falls back to scalar automatically if the accelerator is unavailable.
void MulAlphaRow(uint8_t* dst, const uint8_t* src, size_t count);

// Accumulates a constant alpha into a uint16_t coverage row: dst[i] += alpha.
void AddCoverageRun(uint16_t* dst, size_t count, uint8_t alpha);

// Accumulates per-pixel uint8_t alphas into a uint16_t coverage row:
// dst[i] += alphas[i].
void AddCoverageAlphas(uint16_t* dst, const uint8_t* alphas, size_t count);

// Clamps uint16_t coverage values into uint8_t [0, 255]:
// dst[i] = src[i] >= 255 ? 255 : static_cast<uint8_t>(src[i]).
void ClampCoverageRow(const uint16_t* src, uint8_t* dst, size_t count);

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
  // Word order of the lut entries: 0 = kRGBA memory words (0xAABBGGRR),
  // 1 = kBGRA memory words (0xAARRGGBB). Must match the destination surface;
  // part of the LUT cache identity.
  int32_t lut_bgra = 0;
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
                       int32_t height, const Span* spans, size_t span_count,
                       bool dst_bgra);

// Returns true when FillGradientSpans supports the blend mode (every mode:
// fused kSrc/kSrcOver, variable-src engines for the rest, scalar HSL).
bool SupportsGradientMode(BlendMode mode);

// Precomputed, POD description of an image-row color filter applied to staged
// premultiplied ColorType::kRGBA pixels (0xAABBGGRR) between image fetch and
// destination blend.
enum class ColorFilterKind : uint8_t {
  kNone = 0,
  // BlendColorFilter: PorterDuffBlend(blend_color_pm, pixel, blend_mode),
  // executed in SIMD through the existing SolidRun* kernels.
  kBlend = 1,
  // Arbitrary ColorFilter (Matrix / SRGBGamma / Compose): runs an in-place
  // row callback on the staged buffer while image fetch and destination
  // blend stay accelerated. The CPU brush installs a stage walk that runs
  // the Matrix / SRGBGamma kernels below per stage - bit-exact with the
  // scalar chain.
  kCallback = 2,
};

struct ColorFilterParams {
  ColorFilterKind kind = ColorFilterKind::kNone;
  uint32_t blend_color_pm = 0;
  BlendMode blend_mode = BlendMode::kSrcOver;
  void (*callback)(uint32_t* pixels_mem, size_t count,
                   const void* ctx) = nullptr;
  const void* callback_ctx = nullptr;
};

// Runs one ColorFilterParams stage over `count` in-place words in
// destination order (kRGBA memory words swap R/B against the PMColor
// convention, kBGRA words are already 0xAARRGGBB). The kBlend arm dispatches
// the SolidRun* kernels; the kCallback arm invokes the caller's row
// callback under the same contract.
void ApplyColorFilterRow(uint32_t* pixels_mem, size_t count,
                         const ColorFilterParams& cf, bool dst_bgra);

// MatrixColorFilter's scalar math as row kernels over `count` in-place
// destination-order words: matrix is the filter's row-major int16 form
// ([out channel][cR, cG, cB, cA, offset], quantized as (int16_t)(f * 255)),
// lut the filter's shared 256-entry straight-channel table. Bit-exact with
// the scalar OnFilterColor chain (the UnPreMultiply reciprocal table, the
// truncating /255, the clamp order). The caller must gate on
// SWContext::AccelEnabled() first; returns false (without touching pixels)
// when the accelerator is unavailable (Validate fuse), in which case the
// caller runs its scalar fallback.
bool ApplyMatrixColorFilterRow(uint32_t* pixels_mem, size_t count,
                               const int16_t* matrix, bool dst_bgra);

bool ApplyGammaColorFilterRow(uint32_t* pixels_mem, size_t count,
                              const uint8_t* lut, bool dst_bgra);

// Precomputed, POD description of a texture -> target color-space transform
// (the folded ColorTransformSteps stages), carried in ImageParams. The
// kernels apply it to the sampled unpremultiplied floats BEFORE the single
// byte quantization, mirroring BitmapSampler::GetColor's conversion block
// (premul textures divide by alpha with a w > 0 guard, then decode curve,
// gamut matrix, encode curve, clamp unpremul RGB to [0, 1] and re-multiply
// by the original alpha; unpremul textures transform without the divide).
// The transfer curves run through the vector hn::Pow, whose last bits
// differ from the scalar sampler's libm powf: outputs carry a +/- 1 byte
// tolerance against the scalar chain (the fuse checks exactly that).
struct ColorTransformParams {
  bool decode = false;
  float decode_fn[7] = {};
  bool gamut = false;
  float gamut_matrix[9] = {};
  bool encode = false;
  float encode_fn[7] = {};
  bool IsNoop() const { return !decode && !gamut && !encode; }
};

// Precomputed, POD description of one image draw, built by the software
// brush from the shader's pixmap, transform and sampling options. The
// kernel reproduces the legacy PixmapBrush chain bit-exactly (the sampled
// color, its premul fold, the global-alpha fold, the optional color filter,
// and the write-side coverage blend).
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
  // Optional color filter applied after the paint-alpha fold and before
  // blending into the destination.
  ColorFilterParams color_filter = {};
  // Optional texture -> target color-space transform, applied to the
  // sampled floats before the quantization (noop keeps the fetch kernels'
  // legacy byte paths untouched).
  ColorTransformParams transform = {};
  // Word orders: tex_bgra describes the texture memory (0 = kRGBA bytes
  // [R, G, B, A] / 0xAABBGGRR, 1 = kBGRA bytes [B, G, R, A] /
  // 0xAARRGGBB), dst_bgra the destination surface. Mismatched orders swap
  // R/B during the fetch (the 1:1 memcpy fast path requires a match).
  int32_t tex_bgra = 0;
  int32_t dst_bgra = 0;
  // Trilinear mipmap pair: a non-null texels_mip2 makes the fetch sample
  // BOTH levels at the same uv (same tile modes and word order - a mip
  // chain shares them) and blend per byte channel with
  // PMColorWeightedSum's joint rounding, weight mip_weight on the second
  // level. Like the scalar CalculateColor tail, each level is quantized
  // first and the integers blend second. Mip chains only build for
  // premul-family textures, so both levels ride src_premul as-is.
  const uint8_t* texels_mip2 = nullptr;
  uint32_t tex_mip2_row_bytes = 0;
  int32_t tex_mip2_width = 0;
  int32_t tex_mip2_height = 0;
  uint8_t mip_weight = 0;
};

// Returns true when FillImageSpans supports the blend mode (every mode:
// fused kSrc/kSrcOver and 1:1 blits, variable-src engines for the rest,
// scalar HSL).
bool SupportsImageMode(BlendMode mode);

// Fills a span list with image colors fetched per pixel (1:1 blit fast path
// when eligible, otherwise nearest or bilinear filtering), optionally passed
// through params.color_filter, and blended with the given mode (write-side
// coverage for every mode). Destination contract is the same as FillSolidSpans
// (premul ColorType::kRGBA; spans clamped to the surface).
//
// Like FillSolidSpans, the caller must gate on SWContext::AccelEnabled()
// first. Returns
// false (without touching pixels) when the configuration is unsupported or
// the accelerator is unavailable (Validate fuse), in which case the caller
// must use the legacy brush path.
bool FillImageSpans(const ImageParams& params, BlendMode mode,
                    uint8_t* dst_base, size_t row_bytes, int32_t width,
                    int32_t height, const Span* spans, size_t span_count);

// Blends a dense A8 glyph mask with a constant premul color: global_alpha
// folds into the color at the color level, the blend runs at full coverage,
// and each mask byte interpolates the blended result with the destination
// (write-side coverage, matching BlendGlyphMaskRect). The rect is clipped to
// the destination surface bounds; the mask pointer must cover [0, width) x
// [0, height) of the rect AFTER the clip (the caller shifts it, or lets this
// function do it - pass the unclipped rect and the mask covering it).
// Supports every blend mode: kSrc/kSrcOver through fused kernels, the rest
// through staged blend + mask interpolation. Like FillSolidSpans, the caller
// must gate on SWContext::AccelEnabled() first.
bool BlendMaskRect(BlendMode mode, uint32_t src_pm, uint8_t global_alpha,
                   uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                   int32_t dst_height, int32_t x, int32_t y,
                   const uint8_t* mask, size_t mask_stride, int32_t width,
                   int32_t height, bool dst_bgra);

// Shader-filled glyph masks: the same dense A8 mask rect contract as
// BlendMaskRect, but the per-pixel source colors come from the gradient LUT
// (FillGradientMask; paint alpha and a folded color filter already live in
// the LUT chain like FillGradientSpans) or the image shader
// (FillImageMask; the PixmapBrush chain - paint alpha fold, optional color
// filter on the staged row). Each row is fetched at full coverage and the
// mask bytes apply as write-side coverage, matching the solid glyph path.
//
// Unlike FillGradientSpans these do not defer to the caller when the
// accelerator is unavailable: a deferred glyph task cannot re-render through
// the legacy brush, so a bit-exact scalar reference twin runs instead.
// Returns false only on invalid input or an unsupported gradient type /
// blend mode. Like BlendMaskRect, the caller must gate on
// SWContext::AccelEnabled() first.
bool FillGradientMask(const GradientParams& params, BlendMode mode,
                      uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                      int32_t dst_height, int32_t x, int32_t y,
                      const uint8_t* mask, size_t mask_stride, int32_t width,
                      int32_t height, bool dst_bgra);

bool FillImageMask(const ImageParams& params, BlendMode mode, uint8_t* dst_base,
                   size_t row_bytes, int32_t dst_width, int32_t dst_height,
                   int32_t x, int32_t y, const uint8_t* mask,
                   size_t mask_stride, int32_t width, int32_t height);

// Separable 4-byte-per-pixel StackBlur (RGBA or BGRA, premul or unpremul -
// every byte channel runs identical arithmetic, bit-exact with SWStackBlur).
// Horizontal blurs rows [y_begin, y_end) from src into dst; vertical blurs
// columns [x_begin, x_end) in-place on dst. Radius must be in [2, 254].
// Like FillSolidSpans, the caller must gate on SWContext::AccelEnabled() first.
bool StackBlurHorizontal(const uint8_t* src, size_t src_row_bytes, uint8_t* dst,
                         size_t dst_row_bytes, int32_t width, int32_t height,
                         int32_t radius, int32_t y_begin, int32_t y_end);

bool StackBlurVertical(uint8_t* dst, size_t row_bytes, int32_t width,
                       int32_t height, int32_t radius, int32_t x_begin,
                       int32_t x_end);

// Rewrites a blurred 4-byte-per-pixel bitmap in place into the drop-shadow
// color image (DropShadowImageFilter's tint pass): each pixel's existing
// alpha byte is the coverage, the new alpha is MulDiv255Round(coverage,
// shadow_color's alpha), and RGB becomes the shadow color in straight
// (unpremul) form; a zero new alpha writes exactly 0 - bit-exact with the
// scalar per-pixel loop (Bitmap::GetPixel's alpha byte + SetPixel's
// ColorSetA / Color_TRANSPARENT) the caller keeps as its fallback.
//
// Words are ColorType::kRGBA order ([R, G, B, A]): the pass relabels its
// buffer kRGBA like the scalar loop, and StackBlur is byte-channel
// symmetric, so the blur's input layout never matters. shadow_color is a
// skity Color word (0xAARRGGBB, straight). Like FillSolidSpans, the caller
// must gate on SWContext::AccelEnabled() first. Returns false (without
// touching pixels) on invalid input or when the accelerator is unavailable
// (Validate fuse), in which case the caller runs its scalar loop.
bool TintShadowRows(uint8_t* dst_base, size_t row_bytes, int32_t width,
                    int32_t height, uint32_t shadow_color);

// Separable morphology (ImageFilters::Erode / Dilate) over 4-byte-per-pixel
// buffers (RGBA or BGRA, any alpha type - the operation is a per-byte-channel
// clamped-window min / max, so channel order never matters): MorphHorizontal
// rewrites rows [y_begin, y_end) with the radius-pixel window along x,
// MorphVertical rewrites byte columns [x_begin, x_end) (in bytes, i.e. the
// row spans width * 4) with the window along y. Bit-exact with the scalar
// morph<> loop: min / max are idempotent and order-independent, so the
// clamped window evaluates identically through the kernel's padded
// brute-force sweep (small windows) or its dyadic power-of-two tap runs
// (large windows, O(log radius) per pixel). radius is clamped to the pass
// extent - 1 like the scalar loop; radius <= 0 or a degenerate extent
// returns false. Like FillSolidSpans, the caller must gate on
// SWContext::AccelEnabled() first; returns false (without touching pixels)
// on invalid input or when the accelerator is unavailable (Validate fuse),
// in which case the caller runs its scalar procs.
bool MorphHorizontalRows(const uint8_t* src, size_t src_row_bytes, uint8_t* dst,
                         size_t dst_row_bytes, int32_t width, int32_t height,
                         int32_t radius, bool dilate, int32_t y_begin,
                         int32_t y_end);

bool MorphVerticalRows(const uint8_t* src, size_t src_row_bytes, uint8_t* dst,
                       size_t dst_row_bytes, int32_t width, int32_t height,
                       int32_t radius, bool dilate, int32_t x_begin,
                       int32_t x_end);

// One 2x2 box-filtered mipmap level over 4-byte-per-pixel buffers (RGBA or
// BGRA, any alpha type - every byte channel runs the identical integer
// arithmetic): dst pixel (x, y) is the per-channel rounded average of the
// source texels (2x, 2y), (2x+1, 2y), (2x, 2y+1), (2x+1, 2y+1) with odd
// source edges clamping the second tap to the last texel (the scalar
// BuildNextLevel's min(x0 + 1, src_w - 1) / min(y0 + 1, src_h - 1)).
// dst_w must be max(1, src_w / 2) and dst_h max(1, src_h / 2) like the
// caller's chain builder; row strides come in separately because Pixmaps
// may pad rows. Bit-exact with BuildNextLevel: the math is pure integer
// ((sum + 2) >> 2 per channel), so layout and alpha type never matter.
// Like FillSolidSpans, the caller must gate on SWContext::AccelEnabled()
// first; returns false (without touching pixels) on invalid input or when
// the accelerator is unavailable (Validate fuse), in which case the caller
// runs its scalar loop.
bool MipmapBoxLevel(const uint8_t* src, size_t src_row_bytes, uint32_t src_w,
                    uint32_t src_h, uint8_t* dst, size_t dst_row_bytes,
                    uint32_t dst_w, uint32_t dst_h);

}  // namespace sw_accel
}  // namespace skity

#endif  // SRC_RENDER_SW_ACCEL_SW_ACCEL_HPP
