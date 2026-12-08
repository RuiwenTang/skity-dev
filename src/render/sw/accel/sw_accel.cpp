// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Multi-target entry for the SW accelerator. foreach_target.h re-includes
// the kernel body once per enabled SIMD target; the direct include after it
// compiles the static (baseline) target and finalizes the dispatch table.

#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "src/render/sw/accel/sw_accel_kernels.cc"
#include "src/render/sw/accel/sw_accel.hpp"

#include <hwy/foreach_target.h>
#include <hwy/per_target.h>
#include <hwy/targets.h>

#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <skity/graphic/color_space.hpp>
#include <skity/render/sw_context.hpp>
#include <vector>

#include "src/graphic/blend_mode_priv.hpp"
#include "src/graphic/color_priv.hpp"
#include "src/graphic/color_transform.hpp"
#include "src/logging.hpp"
#include "src/render/sw/accel/sw_accel_kernels.cc"

namespace skity {
namespace sw_accel {

HWY_EXPORT(SolidRunClearKernel);
HWY_EXPORT(SolidRunSrcKernel);
HWY_EXPORT(SolidRunDstKernel);
HWY_EXPORT(SolidRunSrcOverKernel);
HWY_EXPORT(SolidRunSrcOverCoverKernel);
HWY_EXPORT(SolidRunDstOverKernel);
HWY_EXPORT(SolidRunSrcInKernel);
HWY_EXPORT(SolidRunDstInKernel);
HWY_EXPORT(SolidRunSrcOutKernel);
HWY_EXPORT(SolidRunDstOutKernel);
HWY_EXPORT(SolidRunSrcATopKernel);
HWY_EXPORT(SolidRunDstATopKernel);
HWY_EXPORT(SolidRunXorKernel);
HWY_EXPORT(SolidRunPlusKernel);
HWY_EXPORT(SolidRunModulateKernel);
HWY_EXPORT(SolidRunScreenKernel);
HWY_EXPORT(SolidRunOverlayKernel);
HWY_EXPORT(SolidRunDarkenKernel);
HWY_EXPORT(SolidRunLightenKernel);
HWY_EXPORT(SolidRunColorDodgeKernel);
HWY_EXPORT(SolidRunColorBurnKernel);
HWY_EXPORT(SolidRunHardLightKernel);
HWY_EXPORT(SolidRunSoftLightKernel);
HWY_EXPORT(SolidRunDifferenceKernel);
HWY_EXPORT(SolidRunExclusionKernel);
HWY_EXPORT(SolidRunMultiplyKernel);
HWY_EXPORT(SolidRunHueKernel);
HWY_EXPORT(SolidRunSaturationKernel);
HWY_EXPORT(SolidRunColorKernel);
HWY_EXPORT(SolidRunLuminosityKernel);
HWY_EXPORT(SolidRunHueKernelBGRA);
HWY_EXPORT(SolidRunSaturationKernelBGRA);
HWY_EXPORT(SolidRunColorKernelBGRA);
HWY_EXPORT(SolidRunLuminosityKernelBGRA);

HWY_EXPORT(GradientRunLinearSrcKernel);
HWY_EXPORT(GradientRunRadialSrcKernel);
HWY_EXPORT(GradientRunSweepSrcKernel);
HWY_EXPORT(GradientRunConicalGeneralSrcKernel);
HWY_EXPORT(GradientRunConicalRadialSrcKernel);
HWY_EXPORT(GradientRunConicalStripSrcKernel);
HWY_EXPORT(GradientRunLinearSrcOverKernel);
HWY_EXPORT(GradientRunRadialSrcOverKernel);
HWY_EXPORT(GradientRunSweepSrcOverKernel);
HWY_EXPORT(GradientRunConicalGeneralSrcOverKernel);
HWY_EXPORT(GradientRunConicalRadialSrcOverKernel);
HWY_EXPORT(GradientRunConicalStripSrcOverKernel);

HWY_EXPORT(VariableRunSrcOverKernel);
HWY_EXPORT(VariableRunSrcOverCoverKernel);
HWY_EXPORT(VariableRunSrcOverMaskKernel);
HWY_EXPORT(ApplyCoverRunKernel);
HWY_EXPORT(PrepareBlitRowKernel);
HWY_EXPORT(VariableRunDstOverKernel);
HWY_EXPORT(VariableRunSrcInKernel);
HWY_EXPORT(VariableRunDstInKernel);
HWY_EXPORT(VariableRunSrcOutKernel);
HWY_EXPORT(VariableRunDstOutKernel);
HWY_EXPORT(VariableRunSrcATopKernel);
HWY_EXPORT(VariableRunDstATopKernel);
HWY_EXPORT(VariableRunXorKernel);
HWY_EXPORT(VariableRunPlusKernel);
HWY_EXPORT(VariableRunModulateKernel);
HWY_EXPORT(VariableRunScreenKernel);
HWY_EXPORT(VariableRunOverlayKernel);
HWY_EXPORT(VariableRunDarkenKernel);
HWY_EXPORT(VariableRunLightenKernel);
HWY_EXPORT(VariableRunColorDodgeKernel);
HWY_EXPORT(VariableRunColorBurnKernel);
HWY_EXPORT(VariableRunHardLightKernel);
HWY_EXPORT(VariableRunSoftLightKernel);
HWY_EXPORT(VariableRunDifferenceKernel);
HWY_EXPORT(VariableRunExclusionKernel);
HWY_EXPORT(VariableRunMultiplyKernel);

HWY_EXPORT(ImageRunNearestSrcKernel);
HWY_EXPORT(ImageRunLinearSrcKernel);
HWY_EXPORT(ImageRunNearestSrcOverKernel);
HWY_EXPORT(ImageRunLinearSrcOverKernel);

HWY_EXPORT(ApplyMaskRunKernel);
HWY_EXPORT(MaskRunSrcKernel);
HWY_EXPORT(MaskRunSrcOverKernel);
HWY_EXPORT(StackBlurHorizontalKernel);
HWY_EXPORT(StackBlurVerticalKernel);
HWY_EXPORT(MulAlphaRowKernel);
HWY_EXPORT(AddCoverageRunKernel);
HWY_EXPORT(AddCoverageAlphasKernel);
HWY_EXPORT(ClampCoverageRowKernel);
HWY_EXPORT(TintShadowRowKernel);
HWY_EXPORT(MorphHorizontalKernel);
HWY_EXPORT(MorphVerticalKernel);
HWY_EXPORT(MipBoxLevelKernel);
HWY_EXPORT(MatrixColorFilterRowKernel);
HWY_EXPORT(GammaColorFilterRowKernel);
HWY_EXPORT(ColorTransformProbeKernel);

namespace {

using RunKernelFn = void (*)(uint8_t*, size_t, uint32_t);
using CoverKernelFn = void (*)(uint8_t*, size_t, uint32_t, uint32_t);

using GradientKernelFn = void (*)(uint8_t*, const GradientParams*, int32_t,
                                  int32_t, size_t, uint32_t);

GradientKernelFn SelectGradientKernel(const GradientParams& params,
                                      BlendMode mode) {
  switch (mode) {
    case BlendMode::kSrc:
      switch (params.type) {
        case 0:
          return HWY_DYNAMIC_DISPATCH(GradientRunLinearSrcKernel);
        case 1:
          return HWY_DYNAMIC_DISPATCH(GradientRunRadialSrcKernel);
        case 2:
          return HWY_DYNAMIC_DISPATCH(GradientRunSweepSrcKernel);
        case 3:
          return HWY_DYNAMIC_DISPATCH(GradientRunConicalGeneralSrcKernel);
        case 4:
          return HWY_DYNAMIC_DISPATCH(GradientRunConicalRadialSrcKernel);
        case 5:
          return HWY_DYNAMIC_DISPATCH(GradientRunConicalStripSrcKernel);
        default:
          return nullptr;
      }
    case BlendMode::kSrcOver:
      switch (params.type) {
        case 0:
          return HWY_DYNAMIC_DISPATCH(GradientRunLinearSrcOverKernel);
        case 1:
          return HWY_DYNAMIC_DISPATCH(GradientRunRadialSrcOverKernel);
        case 2:
          return HWY_DYNAMIC_DISPATCH(GradientRunSweepSrcOverKernel);
        case 3:
          return HWY_DYNAMIC_DISPATCH(GradientRunConicalGeneralSrcOverKernel);
        case 4:
          return HWY_DYNAMIC_DISPATCH(GradientRunConicalRadialSrcOverKernel);
        case 5:
          return HWY_DYNAMIC_DISPATCH(GradientRunConicalStripSrcOverKernel);
        default:
          return nullptr;
      }
    default:
      return nullptr;
  }
}

// The staged path blends rows produced by the kSrc fetch kernels with the
// per-pixel-src engines. Mirrors the solid mode table one-for-one, with the
// constant src alpha replaced by each pixel's own.
using VariableKernelFn = void (*)(uint8_t*, const uint8_t*, size_t);
using VariableCoverKernelFn = void (*)(uint8_t*, const uint8_t*, size_t,
                                       uint32_t);
using VariableMaskKernelFn = void (*)(uint8_t*, const uint8_t*, const uint8_t*,
                                      size_t);
using ApplyCoverFn = void (*)(uint8_t*, const uint8_t*, size_t, uint32_t);
using PrepareBlitRowFn = void (*)(uint8_t*, const uint8_t*, size_t, bool,
                                  uint32_t, uint32_t);
using ApplyMaskFn = void (*)(uint8_t*, const uint8_t*, const uint8_t*, size_t);

VariableKernelFn SelectVariableKernel(BlendMode mode) {
  switch (mode) {
    case BlendMode::kSrcOver:
      return HWY_DYNAMIC_DISPATCH(VariableRunSrcOverKernel);
    case BlendMode::kDstOver:
      return HWY_DYNAMIC_DISPATCH(VariableRunDstOverKernel);
    case BlendMode::kSrcIn:
      return HWY_DYNAMIC_DISPATCH(VariableRunSrcInKernel);
    case BlendMode::kDstIn:
      return HWY_DYNAMIC_DISPATCH(VariableRunDstInKernel);
    case BlendMode::kSrcOut:
      return HWY_DYNAMIC_DISPATCH(VariableRunSrcOutKernel);
    case BlendMode::kDstOut:
      return HWY_DYNAMIC_DISPATCH(VariableRunDstOutKernel);
    case BlendMode::kSrcATop:
      return HWY_DYNAMIC_DISPATCH(VariableRunSrcATopKernel);
    case BlendMode::kDstATop:
      return HWY_DYNAMIC_DISPATCH(VariableRunDstATopKernel);
    case BlendMode::kXor:
      return HWY_DYNAMIC_DISPATCH(VariableRunXorKernel);
    case BlendMode::kPlus:
      return HWY_DYNAMIC_DISPATCH(VariableRunPlusKernel);
    case BlendMode::kModulate:
      return HWY_DYNAMIC_DISPATCH(VariableRunModulateKernel);
    case BlendMode::kScreen:
      return HWY_DYNAMIC_DISPATCH(VariableRunScreenKernel);
    case BlendMode::kOverlay:
      return HWY_DYNAMIC_DISPATCH(VariableRunOverlayKernel);
    case BlendMode::kDarken:
      return HWY_DYNAMIC_DISPATCH(VariableRunDarkenKernel);
    case BlendMode::kLighten:
      return HWY_DYNAMIC_DISPATCH(VariableRunLightenKernel);
    case BlendMode::kColorDodge:
      return HWY_DYNAMIC_DISPATCH(VariableRunColorDodgeKernel);
    case BlendMode::kColorBurn:
      return HWY_DYNAMIC_DISPATCH(VariableRunColorBurnKernel);
    case BlendMode::kHardLight:
      return HWY_DYNAMIC_DISPATCH(VariableRunHardLightKernel);
    case BlendMode::kSoftLight:
      return HWY_DYNAMIC_DISPATCH(VariableRunSoftLightKernel);
    case BlendMode::kDifference:
      return HWY_DYNAMIC_DISPATCH(VariableRunDifferenceKernel);
    case BlendMode::kExclusion:
      return HWY_DYNAMIC_DISPATCH(VariableRunExclusionKernel);
    case BlendMode::kMultiply:
      return HWY_DYNAMIC_DISPATCH(VariableRunMultiplyKernel);
    default:
      return nullptr;
  }
}

using ImageKernelFn = void (*)(uint8_t*, const ImageParams*, int32_t, int32_t,
                               size_t, uint32_t);

ImageKernelFn SelectImageKernel(const ImageParams& params, BlendMode mode) {
  if (mode == BlendMode::kSrc) {
    return params.bilinear ? HWY_DYNAMIC_DISPATCH(ImageRunLinearSrcKernel)
                           : HWY_DYNAMIC_DISPATCH(ImageRunNearestSrcKernel);
  }
  if (mode == BlendMode::kSrcOver) {
    return params.bilinear ? HWY_DYNAMIC_DISPATCH(ImageRunLinearSrcOverKernel)
                           : HWY_DYNAMIC_DISPATCH(ImageRunNearestSrcOverKernel);
  }
  return nullptr;
}

using MaskKernelFn = void (*)(uint8_t*, const uint8_t*, size_t, uint32_t,
                              uint32_t);

MaskKernelFn SelectMaskKernel(BlendMode mode) {
  if (mode == BlendMode::kSrc) {
    return HWY_DYNAMIC_DISPATCH(MaskRunSrcKernel);
  }
  if (mode == BlendMode::kSrcOver) {
    return HWY_DYNAMIC_DISPATCH(MaskRunSrcOverKernel);
  }
  return nullptr;
}

RunKernelFn SelectRunKernel(BlendMode mode, bool dst_bgra) {
  switch (mode) {
    case BlendMode::kClear:
      return HWY_DYNAMIC_DISPATCH(SolidRunClearKernel);
    case BlendMode::kSrc:
      return HWY_DYNAMIC_DISPATCH(SolidRunSrcKernel);
    case BlendMode::kDst:
      return HWY_DYNAMIC_DISPATCH(SolidRunDstKernel);
    case BlendMode::kSrcOver:
      return HWY_DYNAMIC_DISPATCH(SolidRunSrcOverKernel);
    case BlendMode::kDstOver:
      return HWY_DYNAMIC_DISPATCH(SolidRunDstOverKernel);
    case BlendMode::kSrcIn:
      return HWY_DYNAMIC_DISPATCH(SolidRunSrcInKernel);
    case BlendMode::kDstIn:
      return HWY_DYNAMIC_DISPATCH(SolidRunDstInKernel);
    case BlendMode::kSrcOut:
      return HWY_DYNAMIC_DISPATCH(SolidRunSrcOutKernel);
    case BlendMode::kDstOut:
      return HWY_DYNAMIC_DISPATCH(SolidRunDstOutKernel);
    case BlendMode::kSrcATop:
      return HWY_DYNAMIC_DISPATCH(SolidRunSrcATopKernel);
    case BlendMode::kDstATop:
      return HWY_DYNAMIC_DISPATCH(SolidRunDstATopKernel);
    case BlendMode::kXor:
      return HWY_DYNAMIC_DISPATCH(SolidRunXorKernel);
    case BlendMode::kPlus:
      return HWY_DYNAMIC_DISPATCH(SolidRunPlusKernel);
    case BlendMode::kModulate:
      return HWY_DYNAMIC_DISPATCH(SolidRunModulateKernel);
    case BlendMode::kScreen:
      return HWY_DYNAMIC_DISPATCH(SolidRunScreenKernel);
    case BlendMode::kOverlay:
      return HWY_DYNAMIC_DISPATCH(SolidRunOverlayKernel);
    case BlendMode::kDarken:
      return HWY_DYNAMIC_DISPATCH(SolidRunDarkenKernel);
    case BlendMode::kLighten:
      return HWY_DYNAMIC_DISPATCH(SolidRunLightenKernel);
    case BlendMode::kColorDodge:
      return HWY_DYNAMIC_DISPATCH(SolidRunColorDodgeKernel);
    case BlendMode::kColorBurn:
      return HWY_DYNAMIC_DISPATCH(SolidRunColorBurnKernel);
    case BlendMode::kHardLight:
      return HWY_DYNAMIC_DISPATCH(SolidRunHardLightKernel);
    case BlendMode::kSoftLight:
      return HWY_DYNAMIC_DISPATCH(SolidRunSoftLightKernel);
    case BlendMode::kDifference:
      return HWY_DYNAMIC_DISPATCH(SolidRunDifferenceKernel);
    case BlendMode::kExclusion:
      return HWY_DYNAMIC_DISPATCH(SolidRunExclusionKernel);
    case BlendMode::kMultiply:
      return HWY_DYNAMIC_DISPATCH(SolidRunMultiplyKernel);
    case BlendMode::kHue:
      return dst_bgra ? HWY_DYNAMIC_DISPATCH(SolidRunHueKernelBGRA)
                      : HWY_DYNAMIC_DISPATCH(SolidRunHueKernel);
    case BlendMode::kSaturation:
      return dst_bgra ? HWY_DYNAMIC_DISPATCH(SolidRunSaturationKernelBGRA)
                      : HWY_DYNAMIC_DISPATCH(SolidRunSaturationKernel);
    case BlendMode::kColor:
      return dst_bgra ? HWY_DYNAMIC_DISPATCH(SolidRunColorKernelBGRA)
                      : HWY_DYNAMIC_DISPATCH(SolidRunColorKernel);
    case BlendMode::kLuminosity:
      return dst_bgra ? HWY_DYNAMIC_DISPATCH(SolidRunLuminosityKernelBGRA)
                      : HWY_DYNAMIC_DISPATCH(SolidRunLuminosityKernel);
    default:
      return nullptr;
  }
}

// A PMColor word (0xAARRGGBB) as a memory word of the destination layout:
// kBGRA memory already IS the PMColor layout, kRGBA needs the R/B swap.
inline uint32_t PMColorToMemWord(uint32_t pm, bool dst_bgra) {
  return dst_bgra ? pm : PMColorSwapRB(pm);
}

// The memory word of either layout into the PMColor convention.
inline uint32_t MemWordToPMColor(uint32_t word, bool dst_bgra) {
  return dst_bgra ? word : PMColorSwapRB(word);
}

// Scalar reference of the legacy solid path: fold coverage into src, then
// the real PorterDuffBlend. Takes and returns memory words of the given
// layout (kRGBA 0xAABBGGRR / kBGRA 0xAARRGGBB); used by Validate() to check
// the dispatched kernels.
uint32_t ReferenceBlend(BlendMode mode, uint32_t src_pm, uint32_t dst_mem,
                        uint8_t cover, bool dst_bgra) {
  // The write-side chain: blend the full color, then interpolate the result
  // with the destination (ApplyCoverage) - what the scalar BlendPixel and
  // the SrcOver cover kernel both implement.
  const uint32_t d_pm = MemWordToPMColor(dst_mem, dst_bgra);
  return PMColorToMemWord(
      ApplyCoverage(PorterDuffBlend(src_pm, d_pm, mode), d_pm, cover),
      dst_bgra);
}

// Scalar mirror of the legacy gradient chain (GradientColorBrush::
// LerpColor through the rounding premul), evaluated at an explicit t and
// producing the premul memory word (0xAABBGGRR). BuildGradientLUT bakes it
// into the per-draw LUT; Validate() also uses it as the known answer.
uint32_t ReferenceGradientColor(const GradientParams& p, float t) {
  const float kEps = 1.0f / (1 << 12);  // skity kNearlyZero
  if (std::abs(t) <= kEps) {
    t = 0.0f;
  } else if (std::abs(t - 1.0f) <= kEps) {
    t = 1.0f;
  }

  float rgba[4] = {0.f, 0.f, 0.f, 0.f};
  const bool decal = p.tile_mode == static_cast<int32_t>(TileMode::kDecal);
  if (!(decal && (t < 0.0f || t >= 1.0f))) {
    if (p.tile_mode == static_cast<int32_t>(TileMode::kClamp)) {
      t = std::min(1.f, std::max(0.f, t));
    } else if (p.tile_mode == static_cast<int32_t>(TileMode::kRepeat)) {
      t = t - std::floor(t);
    } else if (p.tile_mode == static_cast<int32_t>(TileMode::kMirror)) {
      float t1 = t - 1;
      float t2 = t1 - 2 * std::floor(t1 * 0.5f) - 1;
      t = std::abs(t2);
    }
    // Stop scan: first matching segment, then the two early-outs.
    int32_t start_index = 0;
    float start = 0.f;
    float end = 0.f;
    int32_t i = 0;
    for (i = 0; i < p.color_count - 1; i++) {
      start = p.seg_start[i];
      end = p.seg_end[i];
      if (t >= start && t <= end) {
        start_index = i;
        break;
      }
    }
    const float* c0;
    const float* c1 = nullptr;
    if (p.use_offsets && t <= p.first_offset) {
      c0 = p.colors;
    } else if (i == p.color_count - 1) {
      c0 = p.colors + (p.color_count - 1) * 4;
    } else {
      c0 = p.colors + start_index * 4;
      c1 = p.colors + (start_index + 1) * 4;
    }
    if (c1 == nullptr) {
      for (int c = 0; c < 4; c++) rgba[c] = c0[c];
    } else {
      float total = end - start;
      float value = t - start;
      float mix = 0.5f;
      if (total > 0) {
        mix = value / total;
      }
      for (int c = 0; c < 4; c++) {
        rgba[c] = c0[c] * (1 - mix) + c1[c] * mix;
      }
    }
  }

  // Color4fToColor: truncating cast of clamp(v * 255, 0, 255).
  const auto to_u8 = [](float v) {
    return static_cast<uint32_t>(std::min(255.f, std::max(0.f, v * 255.f)));
  };
  uint32_t ch[4] = {to_u8(rgba[0]), to_u8(rgba[1]), to_u8(rgba[2]),
                    to_u8(rgba[3])};
  if (p.premul_stops) {
    // Premultiplied stop domain: the shader clamps RGB into [0, A] at the
    // output, folding out-of-gamut resolved stops back into range.
    for (int c = 0; c < 3; c++) {
      ch[c] = std::min(ch[c], ch[3]);
    }
  } else if (ch[3] != 255) {
    // ColorToPMColor: rounding premul against the alpha channel.
    for (int c = 0; c < 3; c++) {
      ch[c] = MulDiv255Round(ch[c], ch[3]);
    }
  }
  return ch[0] | (ch[1] << 8) | (ch[2] << 16) | (ch[3] << 24);
}

// Computes the gradient parameter t exactly like the legacy MapPoint path.
float ReferenceGradientT(const GradientParams& p, int32_t x, int32_t y) {
  const float fx = x + 0.5f;
  const float fy = y + 0.5f;
  const float u = fx * p.m00 + fy * p.m01 + p.m02;
  if (p.type == 0) {
    return u;
  }
  const float v = fx * p.m10 + fy * p.m11 + p.m12;
  if (p.type == 1) {
    return std::sqrt(u * u + v * v);
  }
  if (p.type == 2) {
    constexpr float k1Over2Pi = 0.1591549430918f;
    return (std::atan2(-v, -u) * k1Over2Pi + 0.5f + p.sweep_bias) *
           p.sweep_scale;
  }
  if (p.type == 4) {
    const float px = (u - p.conical_c0x) * p.conical_scale;
    const float py = (v - p.conical_c0y) * p.conical_scale;
    return std::sqrt(px * px + py * py) * p.conical_sign - p.conical_bias;
  }
  // Conical types 3/5: the case map applies after device_to_local.
  const float u2 = u * p.n00 + v * p.n01 + p.n02;
  const float v2 = u * p.n10 + v * p.n11 + p.n12;
  if (p.type == 5) {
    const float disc = p.conical_r2 - v2 * v2;
    if (disc < 0.0f) {
      return std::numeric_limits<float>::quiet_NaN();  // transparent lane
    }
    return u2 + std::sqrt(disc);
  }
  // General two-point conical (Skia design doc), the scalar branch order.
  float xt = -1.f;
  if (p.conical_r1_kind == 0) {
    xt = (u2 * u2 + v2 * v2) / 2;
  } else {
    const float m = p.conical_r1sq - 1.f;
    const float delta = m * v2 * v2 + p.conical_r1sq * u2 * u2;
    if (p.conical_r1_kind == 1) {
      xt = (std::sqrt(delta) - u2) / m;
    } else if (delta > 0) {
      const float xt1 = (std::sqrt(delta) - u2) / m;
      const float xt2 = (-std::sqrt(delta) - u2) / m;
      xt = 1.f - p.conical_f < 0 ? std::min(xt1, xt2) : std::max(xt1, xt2);
    }
    if (xt < 0) {
      return std::numeric_limits<float>::quiet_NaN();  // transparent lane
    }
  }
  float t = p.conical_f + (1.f - p.conical_f) * xt;
  if (p.conical_swap01 != 0) {
    t = 1.0f - t;
  }
  return t;
}

// Scalar mirrors of the legacy image chain (PixmapBrush::CalculateColor via
// BitmapSampler::GetColor, then the premul / coverage folds and the blend),
// producing the premul memory word (0xAABBGGRR) for one destination pixel.
// ValidateImages() checks the dispatched kernels against them.
float ReferenceImageRemap(float t, int32_t tile_mode) {
  if (tile_mode == static_cast<int32_t>(TileMode::kClamp)) {
    return std::min(1.f, std::max(0.f, t));
  } else if (tile_mode == static_cast<int32_t>(TileMode::kRepeat)) {
    return t - std::floor(t);
  } else if (tile_mode == static_cast<int32_t>(TileMode::kMirror)) {
    float t1 = t - 1;
    float t2 = t1 - 2 * std::floor(t1 * 0.5f) - 1;
    return std::abs(t2);
  }
  return t;  // kDecal passes through; the decal early-out is a separate check.
}

// Defined next to ValidateColorTransform; texture-order position floats in,
// converted texture-order word out (GetColor's conversion block).
uint32_t ReferenceTransformWord(const ColorTransformParams& t,
                                const float* pos_in, bool src_premul,
                                bool tex_bgra);

// One mip level's scalar fetch: sample (nearest / bilinear, the exact
// scalar sampler expression order), the optional color-space conversion,
// then the unpremul premul fold - everything GetColor + ColorToPMColor do
// for a single level, parameterized over the level's texels/dims/stride.
uint32_t ReferenceImageLevelColor(const ImageParams& p, const uint8_t* texels,
                                  uint32_t row_bytes, int32_t tex_w,
                                  int32_t tex_h, float uu, float vv) {
  const auto texel = [&](int32_t ix, int32_t iy) {
    uint32_t word;
    memcpy(&word,
           texels + static_cast<size_t>(iy) * row_bytes +
               static_cast<size_t>(ix) * 4,
           4);
    return word;
  };

  float ch[4] = {0.f, 0.f, 0.f, 0.f};
  float posf[4] = {0.f, 0.f, 0.f, 0.f};
  if (!p.bilinear) {
    // Nearest: truncating uint32 convert (the value is non-negative after
    // the remap), clamped to the last texel.
    const uint32_t ix = std::min<uint32_t>(static_cast<uint32_t>(uu * tex_w),
                                           static_cast<uint32_t>(tex_w - 1));
    const uint32_t iy = std::min<uint32_t>(static_cast<uint32_t>(vv * tex_h),
                                           static_cast<uint32_t>(tex_h - 1));
    const uint32_t word =
        texel(static_cast<int32_t>(ix), static_cast<int32_t>(iy));
    for (int c = 0; c < 4; c++) {
      // Bytes, not normalized floats: the scalar nearest sampler returns the
      // texel bytes directly (no float round-trip), and the trailing
      // unpremul fold below consumes byte values.
      ch[c] = static_cast<float>((word >> (c * 8)) & 0xff);
      posf[c] = ch[c] / 255.f;
    }
  } else {
    const float tx = uu * tex_w;
    const float ty = vv * tex_h;
    const float txm = tx - 0.5f;
    const float tym = ty - 0.5f;
    const float a = txm - std::floor(txm);
    const float b = tym - std::floor(tym);
    int32_t i0 = static_cast<int32_t>(std::floor(txm));
    int32_t j0 = static_cast<int32_t>(std::floor(tym));
    int32_t i1 = i0 + 1;
    int32_t j1 = j0 + 1;
    const auto wrap = [](int32_t& t0, int32_t& t1, int32_t dim) {
      if (t0 < 0) {
        t0 += dim;
      }
      if (t1 >= dim) {
        t1 -= dim;
      }
    };
    if (p.x_tile_mode == static_cast<int32_t>(TileMode::kRepeat)) {
      wrap(i0, i1, tex_w);
    }
    if (p.y_tile_mode == static_cast<int32_t>(TileMode::kRepeat)) {
      wrap(j0, j1, tex_h);
    }
    i0 = std::min(std::max(i0, 0), tex_w - 1);
    i1 = std::min(std::max(i1, 0), tex_w - 1);
    j0 = std::min(std::max(j0, 0), tex_h - 1);
    j1 = std::min(std::max(j1, 0), tex_h - 1);
    const uint32_t c00 = texel(i0, j0);
    const uint32_t c10 = texel(i1, j0);
    const uint32_t c01 = texel(i0, j1);
    const uint32_t c11 = texel(i1, j1);
    const float w00 = (1.f - a) * (1.f - b);
    const float w10 = a * (1.f - b);
    const float w01 = (1.f - a) * b;
    const float w11 = a * b;
    for (int c = 0; c < 4; c++) {
      const float v00 = static_cast<float>((c00 >> (c * 8)) & 0xff) / 255.f;
      const float v10 = static_cast<float>((c10 >> (c * 8)) & 0xff) / 255.f;
      const float v01 = static_cast<float>((c01 >> (c * 8)) & 0xff) / 255.f;
      const float v11 = static_cast<float>((c11 >> (c * 8)) & 0xff) / 255.f;
      // SampleUnitLinear's combination in its exact expression order. The
      // products stay in separate statements like the kernel's combine (see
      // sw_accel_kernels.cc): contracting them into fma changes the
      // last-bit rounding against the glm-shaped scalar sampler.
      const float t0 = w00 * v00;
      const float t1 = w10 * v10;
      const float t2 = w01 * v01;
      const float t3 = w11 * v11;
      const float mixed = t0 + t1 + t2 + t3;
      if (!p.transform.IsNoop()) {
        // Park the sampled float: the conversion block quantizes once,
        // after the transform.
        posf[c] = mixed;
        continue;
      }
      // Color4fToColor: clamp(v * 255, 0, 255), truncating cast.
      ch[c] = static_cast<float>(
          static_cast<uint32_t>(std::min(255.f, std::max(0.f, mixed * 255.f))));
    }
  }
  if (!p.transform.IsNoop()) {
    // GetColor's conversion block (scalar powf, like the legacy sampler);
    // for unpremul textures the trailing fold below still premultiplies
    // the converted straight bytes.
    const uint32_t word = ReferenceTransformWord(p.transform, posf,
                                                 p.src_premul, p.tex_bgra != 0);
    if (!p.src_premul) {
      uint32_t lo[4] = {word & 0xff, (word >> 8) & 0xff, (word >> 16) & 0xff,
                        (word >> 24) & 0xff};
      for (int c = 0; c < 3; c++) {
        lo[c] = MulDiv255Round(lo[c], lo[3]);
      }
      return lo[0] | (lo[1] << 8) | (lo[2] << 16) | (lo[3] << 24);
    }
    return word;
  }
  uint32_t out[4];
  for (int c = 0; c < 4; c++) {
    out[c] = static_cast<uint32_t>(ch[c]);
  }
  // ColorToPMColor for unpremul textures: rounding premul of RGB by A.
  if (!p.src_premul) {
    for (int c = 0; c < 3; c++) {
      out[c] = MulDiv255Round(out[c], out[3]);
    }
  }
  return out[0] | (out[1] << 8) | (out[2] << 16) | (out[3] << 24);
}

uint32_t ReferenceImageColor(const ImageParams& p, int32_t x, int32_t y) {
  const float fx = x + 0.5f;
  const float fy = y + 0.5f;
  // MapPoint: (fx * sx + fy * skx) + tx, left-associative.
  const float u = (fx * p.m00 + fy * p.m01) + p.m02;
  const float v = (fx * p.m10 + fy * p.m11) + p.m12;
  // Decal early-out on the raw uv, before remapping (GetColor order).
  if ((p.x_tile_mode == static_cast<int32_t>(TileMode::kDecal) &&
       (u < 0.f || u >= 1.f)) ||
      (p.y_tile_mode == static_cast<int32_t>(TileMode::kDecal) &&
       (v < 0.f || v >= 1.f))) {
    return 0;
  }
  const float uu = ReferenceImageRemap(u, p.x_tile_mode);
  const float vv = ReferenceImageRemap(v, p.y_tile_mode);
  uint32_t word = ReferenceImageLevelColor(p, p.texels, p.tex_row_bytes,
                                           p.tex_width, p.tex_height, uu, vv);
  if (p.texels_mip2 != nullptr) {
    // CalculateColor's trilinear tail: the second level samples the same
    // uv, both levels quantize independently, and the words blend with
    // PMColorWeightedSum's joint round. The helper is per-channel
    // symmetric, so applying it to texture-order words is byte-identical
    // to the scalar chain's PMColor words.
    const uint32_t second =
        ReferenceImageLevelColor(p, p.texels_mip2, p.tex_mip2_row_bytes,
                                 p.tex_mip2_width, p.tex_mip2_height, uu, vv);
    word = PMColorWeightedSum(word, uint32_t{255} - p.mip_weight, second,
                              p.mip_weight);
  }
  return word;
}

// Coverage fold + real PorterDuffBlend over memory words, mirroring the
// legacy brush -> BlendPixelH boundary.
uint32_t ReferenceImageBlend(BlendMode mode, uint32_t src_mem, uint32_t dst_mem,
                             uint8_t ga, uint8_t cover, bool dst_bgra) {
  // The kernel chain: paint alpha folds into the color (MulDiv255Round),
  // the blend runs at full coverage, and the span cover interpolates the
  // result with the destination (write-side).
  const uint32_t src_pm = MemWordToPMColor(src_mem, dst_bgra);
  const uint32_t src =
      ga == 255 ? src_pm : PMColorMul(src_pm, ColorSetARGB(ga, ga, ga, ga));
  return PMColorToMemWord(
      ApplyCoverage(
          PorterDuffBlend(src, MemWordToPMColor(dst_mem, dst_bgra), mode),
          MemWordToPMColor(dst_mem, dst_bgra), cover),
      dst_bgra);
}

bool ValidateImages() {
  // Image kernels against the scalar legacy chain: premul and unpremul
  // textures, both filters, every tile-mode pair, both supported blend modes
  // and two coverage levels, on kRGBA and kBGRA destinations (matching
  // texture order plus one mixed order that exercises the fetch swap). The
  // probe rows sweep across and past the texture on both axes (negative uv,
  // wrap seams, right/bottom edges) so every tap branch runs; the bit-exact
  // fuse must not trip on rounding.
  constexpr int32_t kTexW = 7;
  constexpr int32_t kTexH = 5;
  constexpr size_t kRowBytes = static_cast<size_t>(kTexW) * 4;
  uint8_t texels[kTexH * kRowBytes];
  const auto texel_at = [&](int32_t x, int32_t y) -> uint32_t& {
    return *reinterpret_cast<uint32_t*>(texels +
                                        static_cast<size_t>(y) * kRowBytes +
                                        static_cast<size_t>(x) * 4);
  };
  for (int32_t y = 0; y < kTexH; y++) {
    for (int32_t x = 0; x < kTexW; x++) {
      // Premul-legal pseudo-random words (alpha in byte 3, RGB <= alpha) in
      // the kRGBA lane order.
      const uint32_t hash = static_cast<uint32_t>(y * kTexW + x) * 2654435761u;
      const uint32_t alpha = (hash >> 24) % 256;
      const uint32_t r = hash % (alpha + 1);
      const uint32_t g = (hash >> 8) % (alpha + 1);
      const uint32_t b = (hash >> 16) % (alpha + 1);
      texel_at(x, y) = r | (g << 8) | (b << 16) | (alpha << 24);
    }
  }

  const int32_t tiles[] = {static_cast<int32_t>(TileMode::kClamp),
                           static_cast<int32_t>(TileMode::kRepeat),
                           static_cast<int32_t>(TileMode::kMirror),
                           static_cast<int32_t>(TileMode::kDecal)};
  const int orders[4][2] = {{0, 0}, {1, 1}, {0, 1}, {1, 0}};
  // One (params, rows) comparison against the reference twin: both blend
  // modes, two paint alphas, rows across and past the texture.
  const auto probe = [&](const ImageParams& p) {
    ImageParams q = p;
    for (BlendMode mode : {BlendMode::kSrc, BlendMode::kSrcOver}) {
      for (uint32_t alpha : {255u, 128u}) {
        // The value drives the paint alpha for both modes; the span
        // cover only for SrcOver (the runtime gate keeps kSrc at full
        // coverage - its kernel stores without interpolating).
        q.global_alpha = static_cast<uint8_t>(alpha);
        const uint32_t cover = mode == BlendMode::kSrcOver ? alpha : 255u;
        for (int32_t y : {0, 3, 17}) {
          constexpr int32_t kCount = 37;
          uint32_t dst[kCount];
          uint32_t expect[kCount];
          const bool dst_bgra = q.dst_bgra != 0;
          const bool mixed = q.tex_bgra != q.dst_bgra;
          for (int32_t i = 0; i < kCount; i++) {
            dst[i] = ColorToPMColor(
                static_cast<uint32_t>(i * 2654435761u + 0x40404040u));
            // ReferenceImageColor returns the texture's lane order; a
            // mixed draw swaps it into the destination order at fetch.
            uint32_t src_mem = ReferenceImageColor(q, i, y);
            if (mixed) {
              src_mem = PMColorSwapRB(src_mem);
            }
            expect[i] = ReferenceImageBlend(
                mode, src_mem, dst[i], static_cast<uint8_t>(alpha),
                static_cast<uint8_t>(cover), dst_bgra);
          }
          ImageKernelFn kernel = SelectImageKernel(q, mode);
          kernel(reinterpret_cast<uint8_t*>(dst), &q, 0, y, kCount, cover);
          for (int32_t i = 0; i < kCount; i++) {
            if (dst[i] != expect[i]) {
              return false;
            }
          }
        }
      }
    }
    return true;
  };
  for (int alpha_type = 0; alpha_type < 2; alpha_type++) {
    for (int filter = 0; filter < 2; filter++) {
      for (int t = 0; t < 4; t++) {
        for (const auto& order : orders) {
          ImageParams p{};
          p.tex_bgra = order[0];
          p.dst_bgra = order[1];
          p.texels = texels;
          p.tex_row_bytes = kRowBytes;
          p.tex_width = kTexW;
          p.tex_height = kTexH;
          p.m00 = 0.13f;
          p.m01 = 0.007f;
          p.m02 = -0.2f;
          p.m10 = 0.21f;
          p.m11 = 0.011f;
          p.m12 = -0.35f;
          p.x_tile_mode = tiles[t];
          p.y_tile_mode = tiles[(t + 1) % 4];
          p.bilinear = filter == 1;
          p.src_premul = alpha_type == 1;
          if (!probe(p)) {
            return false;
          }
        }
      }
    }
  }

  // ---- trilinear probes -------------------------------------------------
  // A second 4x3 level over the same deterministic words: both filters and
  // the same tile/order sweep, premul only (mip chains never build for
  // unpremul textures), weights across the range. The fetched pair blends
  // inside the kernel - bit-exact against the twin's CalculateColor tail.
  constexpr int32_t kMip2W = 4;
  constexpr int32_t kMip2H = 3;
  constexpr size_t kMip2RowBytes = static_cast<size_t>(kMip2W) * 4;
  uint8_t mip2_texels[kMip2H * kMip2RowBytes];
  for (int32_t y = 0; y < kMip2H; y++) {
    for (int32_t x = 0; x < kMip2W; x++) {
      const uint32_t hash =
          (static_cast<uint32_t>(y * kMip2W + x) * 2654435761u) ^ 0x9e37u;
      const uint32_t alpha = (hash >> 24) % 256;
      const uint32_t r = hash % (alpha + 1);
      const uint32_t g = (hash >> 8) % (alpha + 1);
      const uint32_t b = (hash >> 16) % (alpha + 1);
      *reinterpret_cast<uint32_t*>(mip2_texels +
                                   static_cast<size_t>(y) * kMip2RowBytes +
                                   static_cast<size_t>(x) * 4) =
          r | (g << 8) | (b << 16) | (alpha << 24);
    }
  }
  for (int filter = 0; filter < 2; filter++) {
    for (int t = 0; t < 4; t++) {
      for (const auto& order : orders) {
        for (uint32_t weight : {1u, 73u, 254u}) {
          ImageParams p{};
          p.tex_bgra = order[0];
          p.dst_bgra = order[1];
          p.texels = texels;
          p.tex_row_bytes = kRowBytes;
          p.tex_width = kTexW;
          p.tex_height = kTexH;
          p.texels_mip2 = mip2_texels;
          p.tex_mip2_row_bytes = kMip2RowBytes;
          p.tex_mip2_width = kMip2W;
          p.tex_mip2_height = kMip2H;
          p.mip_weight = static_cast<uint8_t>(weight);
          p.m00 = 0.13f;
          p.m01 = 0.007f;
          p.m02 = -0.2f;
          p.m10 = 0.21f;
          p.m11 = 0.011f;
          p.m12 = -0.35f;
          p.x_tile_mode = tiles[t];
          p.y_tile_mode = tiles[(t + 1) % 4];
          p.bilinear = filter == 1;
          p.src_premul = true;
          if (!probe(p)) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

// Scalar mirror of the legacy glyph-mask blend chain (Brush coverage fold:
// MulDiv255Round(mask, alpha) then MulDiv255Round into the color, then the
// real PorterDuffBlend), over memory words.
uint32_t ReferenceMaskBlend(BlendMode mode, uint32_t src_pm, uint8_t coverage,
                            uint8_t alpha, uint32_t dst_mem, bool dst_bgra) {
  // The scalar BlendGlyphMaskRect chain: the global alpha folds into the
  // color, the blend runs at full coverage, and the raw mask byte
  // interpolates the result with the destination.
  const uint32_t src =
      alpha == 255
          ? src_pm
          : PMColorMul(src_pm, ColorSetARGB(alpha, alpha, alpha, alpha));
  return PMColorToMemWord(
      ApplyCoverage(
          PorterDuffBlend(src, MemWordToPMColor(dst_mem, dst_bgra), mode),
          MemWordToPMColor(dst_mem, dst_bgra), coverage),
      dst_bgra);
}

bool ValidateMasks() {
  // Mask kernels against the scalar legacy chain: both supported modes, two
  // global alphas and mask rows with every coverage edge (0, 1, 64, 128,
  // 254, 255), row lengths past the vector and across the tail. Bit-exact.
  uint8_t mask[71];
  for (size_t i = 0; i < sizeof(mask); i++) {
    static const uint8_t kEdgeValues[] = {0, 1, 64, 128, 254, 255};
    mask[i] = kEdgeValues[(i * 7) % 6];
  }
  for (BlendMode mode : {BlendMode::kSrc, BlendMode::kSrcOver}) {
    // Both kSrc and kSrcOver exercise every coverage edge through write-side
    // interpolation.
    MaskKernelFn kernel = SelectMaskKernel(mode);
    for (int fmt = 0; fmt < 2; fmt++) {
      const bool bgra = fmt == 1;
      for (uint32_t alpha : {255u, 128u}) {
        uint32_t dst[71];
        uint32_t expect[71];
        for (size_t i = 0; i < 71; i++) {
          dst[i] = ColorToPMColor(static_cast<uint32_t>(i * 2654435761u));
          expect[i] =
              ReferenceMaskBlend(mode, 0xff204060u, mask[i],
                                 static_cast<uint8_t>(alpha), dst[i], bgra);
        }
        kernel(reinterpret_cast<uint8_t*>(dst), mask, 71,
               PMColorToMemWord(0xff204060u, bgra), alpha);
        for (size_t i = 0; i < 71; i++) {
          if (dst[i] != expect[i]) {
            return false;
          }
        }
      }
    }
  }
  {
    // ApplyMaskRunKernel: per-pixel A8 interpolation for all non-Src/SrcOver
    // mask blends.
    ApplyMaskFn apply_mask = HWY_DYNAMIC_DISPATCH(ApplyMaskRunKernel);
    uint32_t dst[71];
    uint32_t blended[71];
    uint32_t expect[71];
    for (size_t i = 0; i < 71; i++) {
      dst[i] = ColorToPMColor(static_cast<uint32_t>(i * 2654435761u));
      blended[i] =
          ColorToPMColor(static_cast<uint32_t>((i + 17) * 1597334677u));
      expect[i] = PMColorSwapRB(ApplyCoverage(PMColorSwapRB(blended[i]),
                                              PMColorSwapRB(dst[i]), mask[i]));
    }
    apply_mask(reinterpret_cast<uint8_t*>(dst),
               reinterpret_cast<const uint8_t*>(blended), mask, 71);
    for (size_t i = 0; i < 71; i++) {
      if (dst[i] != expect[i]) {
        return false;
      }
    }
  }
  return true;
}

std::once_flag g_validate_once;
bool g_available = false;
// Stage name of the failed known-answer check, nullptr while healthy.
// Written inside the call_once and read after Available() returns - the
// once_flag provides the happens-before, like g_available itself.
const char* g_unavailable_reason = nullptr;

// Records a failed known-answer stage and makes the trip observable: a
// one-time LOGE naming the stage and the dispatched SIMD target, plus a
// debug-build abort so regressions surface immediately instead of as a
// silent performance loss (release builds keep the scalar fallback; the
// message keeps CHECK's own SKITY_LOG gating).
void TripValidate(const char* stage) {
  g_unavailable_reason = stage;
  LOGE(
      "[skity::sw_accel] SIMD accelerator disabled: the '{}' known-answer "
      "check failed on dispatch target {}; falling back to the scalar path "
      "for the rest of this process.",
      stage, hwy::TargetName(hwy::DispatchedTarget()));
  DEBUG_CHECK(stage == nullptr);
}

bool ValidateGradients();
bool ValidateGradientModes();
bool ValidateStackBlur();
bool ValidateCoverageOps();
bool ValidateShaderMasks();
bool ValidateShadowTint();
bool ValidateMorphology();
bool ValidateMipBox();
bool ValidateColorFilterProgram();
bool ValidateColorTransform();

void ValidateOnce() {
  // Opt-out switch (SWContext::ValidateSkipped, exposed as the exported
  // sw_accel::SetValidateSkipped): run the kernels without the known-answer
  // check. A trip does not mean slightly-off rounding - the per-family
  // tolerances are already part of the checks - it means the dispatched
  // kernels are malfunctioning, so skipping trades the safety net (and the
  // scalar fallback) for keeping the accelerated path. The skip reports
  // itself: one warning here, a marker in UnavailableReason().
  if (SWContext::Get()->ValidateSkipped()) {
    g_available = true;
    g_unavailable_reason = "validation skipped by request";
    LOGW(
        "[skity::sw_accel] known-answer validation skipped by request; "
        "SIMD kernels run unverified.");
    return;
  }
  // Same deterministic pattern shape as the unit tests: rows longer than a
  // vector plus tail, and alpha edges (0, 128, 255). Dispatches the kernels
  // directly - going through FillSolidSpans would re-enter this call_once.
  // Every mode runs on both the kRGBA and the kBGRA word order (the HSL
  // modes pick their dedicated no-swap kernels through SelectRunKernel).
  const BlendMode entries[] = {
      BlendMode::kClear,
      BlendMode::kSrc,
      BlendMode::kDst,
      BlendMode::kSrcOver,
      BlendMode::kDstOver,
      BlendMode::kSrcIn,
      BlendMode::kDstIn,
      BlendMode::kSrcOut,
      BlendMode::kDstOut,
      BlendMode::kSrcATop,
      BlendMode::kDstATop,
      BlendMode::kXor,
      BlendMode::kPlus,
      BlendMode::kModulate,
      BlendMode::kScreen,
      BlendMode::kOverlay,
      BlendMode::kDarken,
      BlendMode::kLighten,
      BlendMode::kColorDodge,
      BlendMode::kColorBurn,
      BlendMode::kHardLight,
      BlendMode::kDifference,
      BlendMode::kExclusion,
      BlendMode::kMultiply,
      // kSoftLight is deliberately absent: Highway's NEON Sqrt is an
      // rsqrte+NR approximation, so the kernel differs from std::sqrt by
      // ~1 ulp and a bit-exact fuse would trip; the unit tests cover it
      // with a +/-1 tolerance instead.
      BlendMode::kHue,
      BlendMode::kSaturation,
      BlendMode::kColor,
      BlendMode::kLuminosity,
  };
  // Premul src colors (channel values bounded by alpha): the mixed
  // Porter-Duff sums are byte-safe only on premul operands, which is the
  // accelerator's guaranteed input domain.
  const uint32_t srcs[] = {0x00000000u, 0x80808080u, 0xffffffffu, 0xff204060u,
                           0x40302010u};
  // Arbitrary words folded to premul for the same reason.
  uint32_t dst[71];
  uint32_t out[71];
  for (size_t i = 0; i < 71; i++) {
    dst[i] = ColorToPMColor(static_cast<uint32_t>(i * 2654435761u));
    out[i] = dst[i];
  }
  for (BlendMode mode : entries) {
    for (int fmt = 0; fmt < 2; fmt++) {
      const bool bgra = fmt == 1;
      RunKernelFn kernel = SelectRunKernel(mode, bgra);
      for (uint32_t src_pm : srcs) {
        // Full coverage for every mode; partial coverage runs through the
        // write-side SrcOver cover kernel below (the non-SrcOver kernels
        // stay gated to full coverage like the runtime call sites).
        kernel(reinterpret_cast<uint8_t*>(out), 71,
               PMColorToMemWord(src_pm, bgra));
        for (size_t i = 0; i < 71; i++) {
          if (out[i] != ReferenceBlend(mode, src_pm, dst[i], 255, bgra)) {
            return TripValidate("solid blend-mode kernel table");
          }
          out[i] = dst[i];
        }
      }
    }
  }
  {
    auto cover_kernel = HWY_DYNAMIC_DISPATCH(SolidRunSrcOverCoverKernel);
    for (int fmt = 0; fmt < 2; fmt++) {
      const bool bgra = fmt == 1;
      for (uint32_t src_pm : srcs) {
        for (int cover_int = 0; cover_int < 256; cover_int += 5) {
          const uint8_t cover = static_cast<uint8_t>(cover_int);
          cover_kernel(reinterpret_cast<uint8_t*>(out), 71,
                       PMColorToMemWord(src_pm, bgra), cover);
          for (size_t i = 0; i < 71; i++) {
            if (out[i] != ReferenceBlend(BlendMode::kSrcOver, src_pm, dst[i],
                                         cover, bgra)) {
              return TripValidate("solid SrcOver cover kernel");
            }
            out[i] = dst[i];
          }
        }
      }
    }
  }
  {
    // ApplyCoverRunKernel: write-side constant-coverage interpolation used by
    // non-SrcOver solid, gradient and image paths.
    ApplyCoverFn apply_cover = HWY_DYNAMIC_DISPATCH(ApplyCoverRunKernel);
    uint32_t blended[71];
    for (size_t i = 0; i < 71; i++) {
      blended[i] =
          ColorToPMColor(static_cast<uint32_t>((i + 13) * 2246822519u));
    }
    for (uint32_t cover : {0u, 1u, 64u, 128u, 254u, 255u}) {
      memcpy(out, dst, sizeof(out));
      apply_cover(reinterpret_cast<uint8_t*>(out),
                  reinterpret_cast<const uint8_t*>(blended), 71, cover);
      for (size_t i = 0; i < 71; i++) {
        const uint32_t expect = PMColorSwapRB(
            ApplyCoverage(PMColorSwapRB(blended[i]), PMColorSwapRB(dst[i]),
                          static_cast<uint8_t>(cover)));
        if (out[i] != expect) {
          return TripValidate("ApplyCoverRunKernel");
        }
      }
    }
  }
  {
    // VariableRunSrcOverKernel / VariableRunSrcOverCoverKernel /
    // PrepareBlitRowKernel: used by 1:1 image blits and staged color filters.
    VariableKernelFn var_src_over =
        HWY_DYNAMIC_DISPATCH(VariableRunSrcOverKernel);
    VariableCoverKernelFn var_src_over_cover =
        HWY_DYNAMIC_DISPATCH(VariableRunSrcOverCoverKernel);
    PrepareBlitRowFn prepare_row = HWY_DYNAMIC_DISPATCH(PrepareBlitRowKernel);
    uint32_t var_src[71];
    for (size_t i = 0; i < 71; i++) {
      var_src[i] = PMColorSwapRB(srcs[i % 5]);
    }
    memcpy(out, dst, sizeof(out));
    var_src_over(reinterpret_cast<uint8_t*>(out),
                 reinterpret_cast<const uint8_t*>(var_src), 71);
    for (size_t i = 0; i < 71; i++) {
      if (out[i] != ReferenceBlend(BlendMode::kSrcOver,
                                   PMColorSwapRB(var_src[i]), dst[i], 255,
                                   false)) {
        return TripValidate("VariableRunSrcOverKernel");
      }
    }
    for (uint32_t cover : {0u, 1u, 128u, 254u}) {
      memcpy(out, dst, sizeof(out));
      var_src_over_cover(reinterpret_cast<uint8_t*>(out),
                         reinterpret_cast<const uint8_t*>(var_src), 71, cover);
      for (size_t i = 0; i < 71; i++) {
        if (out[i] != ReferenceBlend(BlendMode::kSrcOver,
                                     PMColorSwapRB(var_src[i]), dst[i],
                                     static_cast<uint8_t>(cover), false)) {
          return TripValidate("VariableRunSrcOverCoverKernel");
        }
      }
    }
    uint32_t raw_tex[71];
    for (size_t i = 0; i < 71; i++) {
      raw_tex[i] = static_cast<uint32_t>(i * 2654435761u + 0x10203040u);
    }
    for (bool src_premul : {false, true}) {
      for (uint32_t ga : {255u, 128u, 0u}) {
        for (uint32_t swap : {0u, 1u}) {
          prepare_row(reinterpret_cast<uint8_t*>(out),
                      reinterpret_cast<const uint8_t*>(raw_tex), 71, src_premul,
                      ga, swap);
          const uint32_t opacity = ColorSetARGB(ga, ga, ga, ga);
          for (size_t i = 0; i < 71; i++) {
            uint32_t expect = PMColorSwapRB(raw_tex[i]);
            if (!src_premul) {
              expect = ColorToPMColor(expect);
            }
            if (ga != 255) {
              expect = PMColorMul(expect, opacity);
            }
            expect = PMColorSwapRB(expect);
            if (swap != 0) {
              expect = PMColorSwapRB(expect);
            }
            if (out[i] != expect) {
              return TripValidate("PrepareBlitRowKernel");
            }
          }
        }
      }
    }
  }
  // Every stage must pass before the accelerator is marked available: a
  // stage's false return trips the fuse, so the renderer falls back to the
  // scalar path for the whole process. Each check names its kernel family
  // so a trip is observable (see TripValidate / UnavailableReason).
  if (!ValidateGradients()) {
    return TripValidate("gradient fetch/blend kernels");
  }
  if (!ValidateImages()) {
    return TripValidate("image fetch/blend kernels");
  }
  if (!ValidateMasks()) {
    return TripValidate("glyph mask kernels");
  }
  if (!ValidateGradientModes()) {
    return TripValidate("gradient staged-mode engines");
  }
  if (!ValidateStackBlur()) {
    return TripValidate("StackBlur kernels");
  }
  if (!ValidateCoverageOps()) {
    return TripValidate("coverage row ops");
  }
  if (!ValidateShaderMasks()) {
    return TripValidate("shader mask pipelines");
  }
  if (!ValidateShadowTint()) {
    return TripValidate("drop-shadow tint kernel");
  }
  if (!ValidateMorphology()) {
    return TripValidate("morphology kernels");
  }
  if (!ValidateMipBox()) {
    return TripValidate("mipmap box kernel");
  }
  if (!ValidateColorFilterProgram()) {
    return TripValidate("ColorFilter row kernels");
  }
  if (!ValidateColorTransform()) {
    return TripValidate("color transform block");
  }
  g_available = true;
}

bool ValidateGradients() {
  // Gradient kernels against the scalar legacy chain through the LUT: every
  // tile mode, an offsets fixture and a uniform fixture; the row sweeps t
  // across and past [0, 1] so all remap branches run. The SrcOver variant
  // runs on a zeroed destination, where its output is exactly the fetched
  // word. Tolerance covers the LUT interpolation (about 2 per channel);
  // the fuse must not trip on rounding.
  const float colors4[16] = {0.05f, 0.62f, 0.91f, 1.f,   0.80f, 0.15f,
                             0.30f, 1.f,   0.33f, 0.90f, 0.12f, 0.60f,
                             0.95f, 0.05f, 0.55f, 1.f};
  const float seg4s[3] = {0.20f, 0.55f, 0.75f};
  const float seg4e[3] = {0.55f, 0.75f, 0.85f};
  const float colors3[12] = {0.9f, 0.1f,  0.1f, 0.4f, 0.1f, 0.9f,
                             0.1f, 0.85f, 0.1f, 0.1f, 0.9f, 1.f};
  const float seg3s[2] = {0.f, 0.5f};
  const float seg3e[2] = {0.5f, 1.f};
  const int32_t tiles[] = {static_cast<int32_t>(TileMode::kClamp),
                           static_cast<int32_t>(TileMode::kRepeat),
                           static_cast<int32_t>(TileMode::kMirror),
                           static_cast<int32_t>(TileMode::kDecal)};
  for (int32_t tile : tiles) {
    GradientParams lin{};
    lin.type = 0;
    lin.tile_mode = tile;
    lin.global_alpha = 255;
    lin.m00 = 0.09f;
    lin.m01 = 0.013f;
    lin.m02 = -0.35f;
    lin.use_offsets = true;
    lin.first_offset = 0.20f;
    lin.color_count = 4;
    lin.seg_start = seg4s;
    lin.seg_end = seg4e;
    lin.colors = colors4;
    uint32_t lin_lut[512];
    if (!BuildGradientLUT(lin, lin_lut)) {
      return false;
    }
    lin.lut = lin_lut;
    lin.lut_entries = 512;

    GradientParams rad{};
    rad.type = 1;
    rad.tile_mode = tile;
    rad.global_alpha = 255;
    rad.m00 = 0.075f;
    rad.m01 = 0.f;
    rad.m02 = -0.6f;
    rad.m10 = 0.f;
    rad.m11 = 0.07f;
    rad.m12 = -0.45f;
    rad.use_offsets = false;
    rad.color_count = 3;
    rad.seg_start = seg3s;
    rad.seg_end = seg3e;
    rad.colors = colors3;
    uint32_t rad_lut[512];
    if (!BuildGradientLUT(rad, rad_lut)) {
      return false;
    }
    rad.lut = rad_lut;
    rad.lut_entries = 512;

    // Sweep: bias/scale in the MakeSweepFull arc convention; the row sweeps
    // (u, v) across quadrants so every atan2 branch runs.
    GradientParams sw{};
    sw.type = 2;
    sw.tile_mode = tile;
    // Paint-alpha fold: the opaque fixtures sweep tiles; every other tile
    // pass runs the sweep fixture translucent (RoundMul against 128),
    // mirroring the GPU's gradient_info.global_alpha uniform.
    sw.global_alpha = tile % 2 == 0 ? 255 : 128;
    sw.m00 = 0.05f;
    sw.m01 = 0.011f;
    sw.m02 = -0.9f;
    sw.m10 = 0.017f;
    sw.m11 = 0.031f;
    sw.m12 = -0.55f;
    sw.sweep_bias = 0.1f;
    sw.sweep_scale = 1.3f;
    sw.use_offsets = true;
    sw.first_offset = 0.20f;
    sw.color_count = 4;
    sw.seg_start = seg4s;
    sw.seg_end = seg4e;
    sw.colors = colors4;

    // Conical fixtures classified by the same scalar pre-map as
    // ConicalGradientColorBrush::OnPreBrush. The device matrix maps the
    // validate rows into the local space around the circles.
    auto make_conical = [](int32_t type, float n00, float n01, float n02,
                           float n10, float n11, float n12, float f, float r1sq,
                           int32_t r1_kind, int32_t swap01, float scale,
                           float sign, float bias, float c0x, float c0y,
                           float r2) {
      GradientParams p{};
      p.type = type;
      p.n00 = n00;
      p.n01 = n01;
      p.n02 = n02;
      p.n10 = n10;
      p.n11 = n11;
      p.n12 = n12;
      p.conical_f = f;
      p.conical_r1sq = r1sq;
      p.conical_r1_kind = r1_kind;
      p.conical_swap01 = swap01;
      p.conical_scale = scale;
      p.conical_sign = sign;
      p.conical_bias = bias;
      p.conical_c0x = c0x;
      p.conical_c0y = c0y;
      p.conical_r2 = r2;
      return p;
    };
    // General, r1_kind = 2 (two roots): c0=(0,0) r0=0.25, c1=(1,0) r1=0.75.
    GradientParams con_gen2 =
        make_conical(3, 1.f / 1.5f, 0.f, 0.5f / 1.5f, 0.f, 1.f / 1.5f, 0.f,
                     0.25f / (0.25f - 0.75f), (0.75f / 1.5f) * (0.75f / 1.5f),
                     2, 0, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f);
    // General, r1_kind = 0 (near one) with ends swapped: r1 = 0 forces the
    // swap; after it r1n = 1.
    GradientParams con_gen0 =
        make_conical(3, -1.f, 0.f, 1.f, 0.f, 1.f, 0.f, 0.f / (0.f - 1.f), 1.f,
                     0, 1, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f);
    // General, r1_kind = 1 (r1 > 1): c0=(0,0) r0=3, c1=(1,0) r1=1.
    GradientParams con_gen1 =
        make_conical(3, 1.f, 0.f, -1.5f, 0.f, 1.f, 0.f, 3.f / (3.f - 1.f), 4.f,
                     1, 0, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f);
    // Radial degenerate: concentric, r0=0.2 r1=0.6 (scale 2.5, bias 0.5).
    GradientParams con_rad =
        make_conical(4, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0, 0, 2.5f, 1.f,
                     0.2f / 0.4f, 0.f, 0.f, 0.f);
    // Strip degenerate: concentric equal radii r=0.5, centers (0,0)->(1,0).
    GradientParams con_strip =
        make_conical(5, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0, 0, 0.f, 0.f,
                     0.f, 0.f, 0.f, 0.25f);

    // Conical fixtures share one device matrix shape (per-type translate
    // tweaks keep t inside the interesting range).
    for (GradientParams* cp :
         {&con_gen2, &con_gen0, &con_gen1, &con_rad, &con_strip}) {
      cp->tile_mode = tile;
      cp->global_alpha = 255;
      cp->m00 = 0.04f;
      cp->m01 = 0.f;
      cp->m02 = -0.7f;
      cp->m10 = 0.f;
      cp->m11 = 0.04f;
      cp->m12 = -0.9f;
      cp->use_offsets = true;
      cp->first_offset = 0.20f;
      cp->color_count = 4;
      cp->seg_start = seg4s;
      cp->seg_end = seg4e;
      cp->colors = colors4;
    }
    auto build_lut = [](GradientParams& p) -> bool {
      uint32_t* lut = new uint32_t[512];
      if (!BuildGradientLUT(p, lut)) {
        delete[] lut;
        return false;
      }
      p.lut = lut;
      p.lut_entries = 512;
      return true;
    };
    if (!build_lut(sw) || !build_lut(con_gen2) || !build_lut(con_gen0) ||
        !build_lut(con_gen1) || !build_lut(con_rad) || !build_lut(con_strip)) {
      return false;
    }

    struct GEntry {
      const GradientParams* p;
      GradientKernelFn k;
      bool src_over;  // only SrcOver carries partial coverage at runtime
    };
    const GEntry gentries[] = {
        {&lin, HWY_DYNAMIC_DISPATCH(GradientRunLinearSrcKernel), false},
        {&lin, HWY_DYNAMIC_DISPATCH(GradientRunLinearSrcOverKernel), true},
        {&rad, HWY_DYNAMIC_DISPATCH(GradientRunRadialSrcKernel), false},
        {&rad, HWY_DYNAMIC_DISPATCH(GradientRunRadialSrcOverKernel), true},
        {&sw, HWY_DYNAMIC_DISPATCH(GradientRunSweepSrcKernel), false},
        {&sw, HWY_DYNAMIC_DISPATCH(GradientRunSweepSrcOverKernel), true},
        {&con_gen2, HWY_DYNAMIC_DISPATCH(GradientRunConicalGeneralSrcKernel),
         false},
        {&con_gen2,
         HWY_DYNAMIC_DISPATCH(GradientRunConicalGeneralSrcOverKernel)},
        {&con_gen0, HWY_DYNAMIC_DISPATCH(GradientRunConicalGeneralSrcKernel),
         false},
        {&con_gen0,
         HWY_DYNAMIC_DISPATCH(GradientRunConicalGeneralSrcOverKernel)},
        {&con_gen1, HWY_DYNAMIC_DISPATCH(GradientRunConicalGeneralSrcKernel),
         false},
        {&con_gen1,
         HWY_DYNAMIC_DISPATCH(GradientRunConicalGeneralSrcOverKernel)},
        {&con_rad, HWY_DYNAMIC_DISPATCH(GradientRunConicalRadialSrcKernel),
         false},
        {&con_rad, HWY_DYNAMIC_DISPATCH(GradientRunConicalRadialSrcOverKernel),
         true},
        {&con_strip, HWY_DYNAMIC_DISPATCH(GradientRunConicalStripSrcKernel),
         false},
        {&con_strip,
         HWY_DYNAMIC_DISPATCH(GradientRunConicalStripSrcOverKernel)},
    };
    uint32_t out[29];
    for (const GEntry& e : gentries) {
      for (int32_t y : {0, 3, 17}) {
        // kSrc runs at full coverage only (the runtime gate); SrcOver also
        // exercises the write-side interpolation at a partial cover.
        for (uint32_t cover : {255u, 128u}) {
          if (!e.src_over && cover != 255u) {
            continue;
          }
          memset(out, 0, sizeof(out));
          e.k(reinterpret_cast<uint8_t*>(out), e.p, 0, y, 29, cover);
          for (int32_t i = 0; i < 29; i++) {
            const float t = ReferenceGradientT(*e.p, i, y);
            if (std::isnan(t)) {
              // Pre-LerpColor transparent lane (conical discriminant / xt):
              // the kernel zeroes the whole word before any blending.
              if (out[i] != 0) {
                return false;
              }
              continue;
            }
            if (e.p->tile_mode == static_cast<int32_t>(TileMode::kRepeat) &&
                std::abs(t - 1.f) <= 4.f / (1 << 12)) {
              // Left-limit convention at the kRepeat wrap seam (see
              // BuildGradientLUT).
              continue;
            }
            // Write-side coverage for the SrcOver variants. The buffer
            // starts zeroed, so B = word + RoundMul(0, 255 - sa) = word and
            // the interpolation collapses to a per-channel MulDiv255Round
            // toward transparent. kSrc entries run at full coverage (the
            // runtime gate). The paint alpha folds the color first, exactly
            // like the kernel (never into the LUT bake).
            uint32_t expect = ReferenceGradientColor(*e.p, t);
            if (e.p->global_alpha != 255) {
              expect = PMColorMul(
                  expect, ColorSetARGB(e.p->global_alpha, e.p->global_alpha,
                                       e.p->global_alpha, e.p->global_alpha));
            }
            if (cover != 255) {
              expect =
                  PMColorMul(expect, ColorSetARGB(cover, cover, cover, cover));
            }
            for (int shift = 0; shift < 32; shift += 8) {
              const int32_t d = static_cast<int32_t>((out[i] >> shift) & 0xff) -
                                static_cast<int32_t>((expect >> shift) & 0xff);
              if ((d < 0 ? -d : d) > 4) {
                return false;
              }
            }
          }
        }
      }
    }
  }
  return true;
}

bool ValidateGradientModes() {
  // The variable-src engines behind the staged gradient path. Each engine is
  // driven with per-pixel src words cycling the premul patterns (sa varies
  // within one run, covering the 0/255 shortcut boundaries) and is compared
  // against the scalar blend of the very same words. The integer coeff
  // engines are bit-exact; the f32 advanced engines carry a +/-1 tolerance
  // because the scalar reference contracts its expressions into fma (even at
  // -O0, the M2-1 finding) while the intrinsics stay uncontracted - the
  // difference is final rounding only. kSoftLight adds Highway's NEON Sqrt
  // rsqrte+NR approximation on top (+/-2).
  const uint32_t srcs[] = {0x00000000u, 0x80808080u, 0xffffffffu, 0xff204060u,
                           0x40302010u};
  uint32_t src[71];
  uint32_t dst[71];
  for (size_t i = 0; i < 71; i++) {
    src[i] = srcs[i % 5];
    dst[i] = ColorToPMColor(static_cast<uint32_t>(i * 2654435761u));
  }
  const BlendMode modes[] = {
      BlendMode::kDstOver,    BlendMode::kSrcIn,     BlendMode::kDstIn,
      BlendMode::kSrcOut,     BlendMode::kDstOut,    BlendMode::kSrcATop,
      BlendMode::kDstATop,    BlendMode::kXor,       BlendMode::kPlus,
      BlendMode::kModulate,   BlendMode::kScreen,    BlendMode::kOverlay,
      BlendMode::kDarken,     BlendMode::kLighten,   BlendMode::kColorDodge,
      BlendMode::kColorBurn,  BlendMode::kHardLight, BlendMode::kSoftLight,
      BlendMode::kDifference, BlendMode::kExclusion, BlendMode::kMultiply,
  };
  for (BlendMode mode : modes) {
    VariableKernelFn kernel = SelectVariableKernel(mode);
    if (kernel == nullptr) {
      // Dispatch table incomplete: fail the fuse.
      return false;
    }
    uint32_t out[71];
    memcpy(out, dst, sizeof(out));
    kernel(reinterpret_cast<uint8_t*>(out),
           reinterpret_cast<const uint8_t*>(src), 71);
    const int32_t tolerance = mode == BlendMode::kSoftLight ? 2
                              : mode >= BlendMode::kOverlay ? 1
                                                            : 0;
    for (size_t i = 0; i < 71; i++) {
      const uint32_t expect =
          ReferenceBlend(mode, PMColorSwapRB(src[i]), dst[i], 255, false);
      for (int shift = 0; shift < 32; shift += 8) {
        const int32_t d = static_cast<int32_t>((out[i] >> shift) & 0xff) -
                          static_cast<int32_t>((expect >> shift) & 0xff);
        if ((d < 0 ? -d : d) > tolerance) {
          return false;
        }
      }
    }
  }
  return true;
}

const uint32_t kStackBlurMul[255] = {
    512, 512, 456, 512, 328, 456, 335, 512, 405, 328, 271, 456, 388, 335, 292,
    512, 454, 405, 364, 328, 298, 271, 496, 456, 420, 388, 360, 335, 312, 292,
    273, 512, 482, 454, 428, 405, 383, 364, 345, 328, 312, 298, 284, 271, 259,
    496, 475, 456, 437, 420, 404, 388, 374, 360, 347, 335, 323, 312, 302, 292,
    282, 273, 265, 512, 497, 482, 468, 454, 441, 428, 417, 405, 394, 383, 373,
    364, 354, 345, 337, 328, 320, 312, 305, 298, 291, 284, 278, 271, 265, 259,
    507, 496, 485, 475, 465, 456, 446, 437, 428, 420, 412, 404, 396, 388, 381,
    374, 367, 360, 354, 347, 341, 335, 329, 323, 318, 312, 307, 302, 297, 292,
    287, 282, 278, 273, 269, 265, 261, 512, 505, 497, 489, 482, 475, 468, 461,
    454, 447, 441, 435, 428, 422, 417, 411, 405, 399, 394, 389, 383, 378, 373,
    368, 364, 359, 354, 350, 345, 341, 337, 332, 328, 324, 320, 316, 312, 309,
    305, 301, 298, 294, 291, 287, 284, 281, 278, 274, 271, 268, 265, 262, 259,
    257, 507, 501, 496, 491, 485, 480, 475, 470, 465, 460, 456, 451, 446, 442,
    437, 433, 428, 424, 420, 416, 412, 408, 404, 400, 396, 392, 388, 385, 381,
    377, 374, 370, 367, 363, 360, 357, 354, 350, 347, 344, 341, 338, 335, 332,
    329, 326, 323, 320, 318, 315, 312, 310, 307, 304, 302, 299, 297, 294, 292,
    289, 287, 285, 282, 280, 278, 275, 273, 271, 269, 267, 265, 263, 261, 259,
};

const int32_t kStackBlurShr[255] = {
    9,  11, 12, 13, 13, 14, 14, 15, 15, 15, 15, 16, 16, 16, 16, 17, 17, 17, 17,
    17, 17, 17, 18, 18, 18, 18, 18, 18, 18, 18, 18, 19, 19, 19, 19, 19, 19, 19,
    19, 19, 19, 19, 19, 19, 19, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20,
    20, 20, 20, 20, 20, 20, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21,
    21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 22, 22, 22, 22, 22,
    22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22,
    22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 23, 23, 23, 23, 23, 23,
    23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23,
    23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23,
    23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 24, 24, 24, 24, 24, 24, 24, 24, 24,
    24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24,
    24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24,
    24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24,
    24, 24, 24, 24, 24, 24, 24, 24,
};

// Direct O(r) per-pixel triangular-weight reference for StackBlur:
// sum(x) = sum_{k=-r}^{r} (r + 1 - |k|) * pixel[clamp(x + k, 0, len - 1)],
// out(x) = (sum(x) * mul_sum) >> shr_sum. Independent of the sliding-stack
// recurrence, so ValidateStackBlur catches any off-by-one or ring bug.
bool ValidateStackBlur() {
  constexpr int32_t kW = 23;  // spans multi-column vector + tail
  constexpr int32_t kH = 11;  // spans 4-row interleave + tail
  uint8_t src[kW * kH * 4];
  for (int32_t i = 0; i < kW * kH * 4; i++) {
    src[i] = static_cast<uint8_t>((i * 73 + 19) & 0xff);
  }
  uint8_t dst[kW * kH * 4];
  auto horiz = HWY_DYNAMIC_DISPATCH(StackBlurHorizontalKernel);
  auto vert = HWY_DYNAMIC_DISPATCH(StackBlurVerticalKernel);

  for (int32_t radius : {2, 7, 19}) {
    const uint32_t mul = kStackBlurMul[radius];
    const int32_t shr = kStackBlurShr[radius];
    horiz(src, kW * 4, dst, kW * 4, kW, radius, mul, shr, 0, kH);
    for (int32_t y = 0; y < kH; y++) {
      for (int32_t x = 0; x < kW; x++) {
        for (int c = 0; c < 4; c++) {
          uint64_t acc = 0;
          for (int32_t k = -radius; k <= radius; k++) {
            const int32_t sx = std::max(0, std::min(kW - 1, x + k));
            const uint64_t w = static_cast<uint64_t>(radius + 1 - std::abs(k));
            acc += w * src[(y * kW + sx) * 4 + c];
          }
          const uint8_t expect = static_cast<uint8_t>((acc * mul) >> shr);
          if (dst[(y * kW + x) * 4 + c] != expect) {
            return false;
          }
        }
      }
    }
    uint8_t v_in[kW * kH * 4];
    memcpy(v_in, dst, sizeof(v_in));
    vert(dst, kW * 4, kH, radius, mul, shr, 0, kW);
    for (int32_t y = 0; y < kH; y++) {
      for (int32_t x = 0; x < kW; x++) {
        for (int c = 0; c < 4; c++) {
          uint64_t acc = 0;
          for (int32_t k = -radius; k <= radius; k++) {
            const int32_t sy = std::max(0, std::min(kH - 1, y + k));
            const uint64_t w = static_cast<uint64_t>(radius + 1 - std::abs(k));
            acc += w * v_in[(sy * kW + x) * 4 + c];
          }
          const uint8_t expect = static_cast<uint8_t>((acc * mul) >> shr);
          if (dst[(y * kW + x) * 4 + c] != expect) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

bool ValidateCoverageOps() {
  // Cover full vector + half vector + scalar tail on 128/256/512-bit targets.
  constexpr size_t kN = 73;
  uint8_t a[kN];
  uint8_t b[kN];
  uint8_t mul_out[kN];
  uint16_t acc_run[kN];
  uint16_t acc_alphas[kN];
  uint16_t clamp_in[kN];
  uint8_t clamp_out[kN];
  for (size_t i = 0; i < kN; i++) {
    a[i] = static_cast<uint8_t>((i * 37 + 11) & 0xff);
    b[i] = static_cast<uint8_t>((i * 53 + 251) & 0xff);
    if (i == 0) {
      a[i] = 0;
      b[i] = 255;
    } else if (i == 1) {
      a[i] = 255;
      b[i] = 255;
    } else if (i == 2) {
      a[i] = 128;
      b[i] = 128;
    }
    mul_out[i] = a[i];
    acc_run[i] = static_cast<uint16_t>(i * 7);
    acc_alphas[i] = static_cast<uint16_t>(i * 5);
    clamp_in[i] = static_cast<uint16_t>(i == 0   ? 0
                                        : i == 1 ? 254
                                        : i == 2 ? 255
                                        : i == 3 ? 256
                                        : i == 4 ? 65535
                                                 : (i * 19) % 400);
  }
  HWY_DYNAMIC_DISPATCH(MulAlphaRowKernel)(mul_out, b, kN);
  HWY_DYNAMIC_DISPATCH(AddCoverageRunKernel)(acc_run, kN, 64);
  HWY_DYNAMIC_DISPATCH(AddCoverageAlphasKernel)(acc_alphas, a, kN);
  HWY_DYNAMIC_DISPATCH(ClampCoverageRowKernel)(clamp_in, clamp_out, kN);

  for (size_t i = 0; i < kN; i++) {
    if (mul_out[i] != static_cast<uint8_t>(MulDiv255Round(a[i], b[i]))) {
      return false;
    }
    if (acc_run[i] != static_cast<uint16_t>(i * 7 + 64)) {
      return false;
    }
    if (acc_alphas[i] != static_cast<uint16_t>(i * 5 + a[i])) {
      return false;
    }
    const uint8_t expect_clamp =
        clamp_in[i] >= 255 ? 255 : static_cast<uint8_t>(clamp_in[i]);
    if (clamp_out[i] != expect_clamp) {
      return false;
    }
  }
  return true;
}

bool ValidateShadowTint() {
  // The drop-shadow tint kernel against DropShadowImageFilter's scalar
  // per-pixel loop: blurred words with every coverage edge, shadow colors
  // whose alphas hit the zeroing branch (0) and the pass-through (255),
  // row lengths past the vector and across the tail. Bit-exact.
  constexpr size_t kN = 73;
  uint32_t blurred[kN];
  for (size_t i = 0; i < kN; i++) {
    blurred[i] = ColorToPMColor(static_cast<uint32_t>(i * 2654435761u));
  }
  static const uint8_t kEdges[] = {0, 1, 64, 128, 254, 255};
  for (size_t e = 0; e < sizeof(kEdges); e++) {
    blurred[e] =
        (blurred[e] & 0x00ffffffu) | (static_cast<uint32_t>(kEdges[e]) << 24);
  }
  for (uint32_t color : {0xff204060u, 0x8070a0d0u, 0x01ffffffu, 0x00abcdefu}) {
    uint32_t row[kN];
    memcpy(row, blurred, sizeof(row));
    HWY_DYNAMIC_DISPATCH(TintShadowRowKernel)
    (reinterpret_cast<uint8_t*>(row), kN, PMColorSwapRB(color) & 0x00ffffffu,
     ColorGetA(color));
    for (size_t i = 0; i < kN; i++) {
      const auto coverage = static_cast<uint8_t>(blurred[i] >> 24);
      const auto alpha =
          static_cast<uint8_t>(MulDiv255Round(coverage, ColorGetA(color)));
      const uint32_t expect =
          alpha ? PMColorSwapRB(ColorSetA(color, alpha)) : 0u;
      if (row[i] != expect) {
        return false;
      }
    }
  }
  return true;
}

namespace {

// Scalar mirrors of the two morph<> procs (MorphologyImageFilter::OnFilter):
// per-byte-channel clamped-window min / max, radius clamped to the pass
// extent - 1.
void ReferenceMorphX(const uint8_t* src, size_t src_stride, uint8_t* dst,
                     size_t dst_stride, int32_t width, int32_t height,
                     int32_t radius, bool dilate) {
  const int32_t r = std::min(radius, width - 1);
  for (int32_t y = 0; y < height; y++) {
    for (int32_t x = 0; x < width; x++) {
      uint8_t px[4];
      for (int32_t c = 0; c < 4; c++) {
        const int32_t start = dilate ? 0 : 255;
        int32_t acc = start;
        const int32_t lo = x - r > 0 ? x - r : 0;
        const int32_t hi = x + r < width - 1 ? x + r : width - 1;
        for (int32_t t = lo; t <= hi; t++) {
          const int32_t v =
              src[static_cast<size_t>(y) * src_stride +
                  static_cast<size_t>(t) * 4 + static_cast<size_t>(c)];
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

void ReferenceMorphY(const uint8_t* src, size_t src_stride, uint8_t* dst,
                     size_t dst_stride, int32_t width, int32_t height,
                     int32_t radius, bool dilate) {
  const int32_t r = std::min(radius, height - 1);
  for (int32_t y = 0; y < height; y++) {
    for (int32_t x = 0; x < width; x++) {
      uint8_t px[4];
      for (int32_t c = 0; c < 4; c++) {
        const int32_t start = dilate ? 0 : 255;
        int32_t acc = start;
        const int32_t lo = y - r > 0 ? y - r : 0;
        const int32_t hi = y + r < height - 1 ? y + r : height - 1;
        for (int32_t t = lo; t <= hi; t++) {
          const int32_t v =
              src[static_cast<size_t>(t) * src_stride +
                  static_cast<size_t>(x) * 4 + static_cast<size_t>(c)];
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

}  // namespace

bool ValidateMorphology() {
  // The morphology kernels against the scalar morph<> reference: both
  // directions, erode and dilate, radii across the small-window brute-force
  // sweep and the dyadic levels (17 and 40 put the window past 128-bit and
  // 256-bit vector lengths), row lengths across the vector and tail, plus
  // radius >= extent clamping. Bit-exact by construction (min/max are
  // order-independent), so any mismatch trips the fuse.
  constexpr int32_t kW = 73;
  constexpr int32_t kH = 37;
  std::vector<uint8_t> src(static_cast<size_t>(kW) * kH * 4);
  for (size_t i = 0; i < src.size(); i++) {
    src[i] = static_cast<uint8_t>((i * 137 + 29) & 0xff);
  }
  // Channel edges first so the identity padding is exercised against both
  // extreme byte values.
  for (size_t i = 0; i < 8; i++) {
    src[i] = static_cast<uint8_t>(i & 1 ? 255 : 0);
  }
  std::vector<uint8_t> expect(src.size());
  std::vector<uint8_t> actual(src.size());
  for (int32_t dilate = 0; dilate <= 1; dilate++) {
    for (int32_t radius : {1, 2, 3, 5, 8, 17, 40, kW, kH}) {
      for (int32_t w : {2, 3, 7, 16, 31, kW}) {
        for (int32_t h : {2, 3, 5, kH}) {
          const size_t stride = static_cast<size_t>(w) * 4;
          ReferenceMorphX(src.data(), stride, expect.data(), stride, w, h,
                          radius, dilate != 0);
          memset(actual.data(), 0xcc, actual.size());
          HWY_DYNAMIC_DISPATCH(MorphHorizontalKernel)
          (src.data(), stride, actual.data(), stride, w, h, radius, dilate, 0,
           h);
          if (memcmp(expect.data(), actual.data(), stride * h) != 0) {
            return false;
          }

          ReferenceMorphY(src.data(), stride, expect.data(), stride, w, h,
                          radius, dilate != 0);
          memset(actual.data(), 0xcc, actual.size());
          HWY_DYNAMIC_DISPATCH(MorphVerticalKernel)
          (src.data(), stride, actual.data(), stride, w, h, radius, dilate, 0,
           stride);
          if (memcmp(expect.data(), actual.data(), stride * h) != 0) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

// Scalar mirror of SWMipmapChain's BuildNextLevel: the 2x2 box taps with
// the min-clamped odd edges, (sum + 2) >> 2 per byte channel.
void ReferenceMipBoxLevel(const uint8_t* src, size_t src_row, uint32_t src_w,
                          uint32_t src_h, uint8_t* dst, size_t dst_row,
                          uint32_t dst_w, uint32_t dst_h) {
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

bool ValidateMipBox() {
  // The 2x2 box level kernel against the scalar mirror: sizes across even
  // and odd edges (the min-clamped taps), the degenerate one-texel-wide and
  // one-texel-tall chain tails, padded row strides, and a three-level chain
  // that consumes the kernel's own output like BuildChain. Pure integer
  // math, bit-exact by construction; any mismatch trips the fuse.
  struct Shape {
    uint32_t w, h;
    size_t pad;
  };
  const Shape shapes[] = {{16, 16, 0}, {33, 17, 0}, {5, 3, 0},
                          {1, 7, 0},   {7, 1, 0},   {64, 32, 7}};
  uint32_t state = 0x12345678u;  // deterministic LCG
  auto next_byte = [&state]() {
    state = state * 1664525u + 1013904223u;
    return static_cast<uint8_t>((state >> 24) & 0xff);
  };
  for (const auto& s : shapes) {
    const size_t src_row = static_cast<size_t>(s.w) * 4 + s.pad;
    const uint32_t dst_w = std::max(1u, s.w / 2);
    const uint32_t dst_h = std::max(1u, s.h / 2);
    const size_t dst_row = static_cast<size_t>(dst_w) * 4 + s.pad;
    std::vector<uint8_t> src(src_row * s.h);
    for (auto& b : src) {
      b = next_byte();
    }
    // Both buffers get the same fill so the padded tail bytes (which
    // neither the kernel nor the mirror touches) compare equal.
    std::vector<uint8_t> expect(dst_row * dst_h, 0xcc);
    std::vector<uint8_t> actual(dst_row * dst_h, 0xcc);
    ReferenceMipBoxLevel(src.data(), src_row, s.w, s.h, expect.data(), dst_row,
                         dst_w, dst_h);
    HWY_DYNAMIC_DISPATCH(MipBoxLevelKernel)
    (src.data(), src_row, s.w, s.h, actual.data(), dst_row, dst_w, dst_h);
    if (memcmp(expect.data(), actual.data(), dst_row * dst_h) != 0) {
      return false;
    }
  }
  // Three levels deep: level i + 1 consumes the kernel's level i output,
  // both chains starting from the same base.
  {
    uint32_t w = 64;
    uint32_t h = 40;
    size_t src_row = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> src(src_row * h);
    for (auto& b : src) {
      b = next_byte();
    }
    std::vector<uint8_t> reference_chain = src;
    for (int level = 0; level < 2; level++) {
      const uint32_t nw = std::max(1u, w / 2);
      const uint32_t nh = std::max(1u, h / 2);
      const size_t nrow = static_cast<size_t>(nw) * 4;
      std::vector<uint8_t> out(nrow * nh);
      std::vector<uint8_t> ref(nrow * nh);
      HWY_DYNAMIC_DISPATCH(MipBoxLevelKernel)
      (src.data(), src_row, w, h, out.data(), nrow, nw, nh);
      ReferenceMipBoxLevel(reference_chain.data(), src_row, w, h, ref.data(),
                           nrow, nw, nh);
      if (memcmp(out.data(), ref.data(), nrow * nh) != 0) {
        return false;
      }
      src = out;
      reference_chain = ref;
      w = nw;
      h = nh;
      src_row = nrow;
    }
  }
  return true;
}

bool ValidateColorFilterProgram() {
  // The Matrix / SRGBGamma row kernels against local scalar mirrors of the
  // OnFilterColor math (this TU has no SKITY_CPU, so the ColorFilter
  // classes are off limits; the kernels take the raw int16 matrix / table
  // bytes, and the real tables are shared by pointer identity). First the
  // truncating /255 two-term magic: the decomposition x / 255 =
  // hi + (hi + lo) / 255 is exact arithmetic, and the i32-range magic
  // (t * 32897) >> 23 is proven exhaustively over the whole reachable
  // t domain (first failure sits at t = 66299, past the 66044 bound).
  constexpr int64_t kMaxSum = 255ll * 32767 * 4;
  for (int64_t t = 0; t <= kMaxSum / 65536 + 65535; t++) {
    if ((t * 32897) >> 23 != t / 255) {
      return false;
    }
  }

  constexpr size_t kN = 73;  // spans the vector and the scalar tail
  uint32_t row[kN];
  for (size_t i = 0; i < kN; i++) {
    row[i] = static_cast<uint32_t>(i * 2654435761u + 0x1020304u);
  }
  const uint32_t* scale_table = GetUnPreMultiplyScaleTable();

  // int16 matrices as the filters quantize them: identity, a mild color
  // matrix with negative coefficients and offsets, and extreme magnitudes
  // that exercise the magic's full range and the clamps.
  const int16_t kMatrices[][20] = {
      {256, 0, 0, 0, 0, 0, 256, 0, 0, 0, 0, 0, 256, 0, 0, 0, 0, 0, 256, 0},
      {178, -51, 26,  0,  2550, -77, 230, -26, 0,   -5100,
       26,  -51, 204, 26, 1275, 0,   0,   0,   256, 0},
      {32767, 0, 0,     0,     -32767, 0,   -32767, 0,   0,    32767,
       0,     0, 16384, 16384, -32767, 128, 128,    128, -383, 32385},
  };
  for (const auto& matrix : kMatrices) {
    for (int32_t swap = 0; swap <= 1; swap++) {
      uint32_t out[kN];
      memcpy(out, row, sizeof(out));
      HWY_DYNAMIC_DISPATCH(MatrixColorFilterRowKernel)
      (out, kN, matrix, scale_table, swap);
      for (size_t i = 0; i < kN; i++) {
        const uint32_t src = swap != 0 ? PMColorSwapRB(row[i]) : row[i];
        // Scalar mirror: PMColorToColor, the int16 dot with truncating
        // /255 + offset + clamp, PremultiplyARGB.
        const uint32_t a = src >> 24;
        const uint32_t scale = scale_table[a];
        const uint32_t c[4] = {(scale * ((src >> 16) & 0xff) + (1 << 23)) >> 24,
                               (scale * ((src >> 8) & 0xff) + (1 << 23)) >> 24,
                               (scale * (src & 0xff) + (1 << 23)) >> 24, a};
        uint8_t dst_u8[4];
        for (size_t j = 0; j < 4; j++) {
          const int32_t mul = static_cast<int32_t>(c[0]) * matrix[j * 5] +
                              static_cast<int32_t>(c[1]) * matrix[j * 5 + 1] +
                              static_cast<int32_t>(c[2]) * matrix[j * 5 + 2] +
                              static_cast<int32_t>(c[3]) * matrix[j * 5 + 3];
          int32_t v = mul / 255 + matrix[j * 5 + 4];
          v = v < 0 ? 0 : (v > 255 ? 255 : v);
          dst_u8[j] = static_cast<uint8_t>(v);
        }
        uint32_t expect = static_cast<uint32_t>(dst_u8[3]) << 24;
        expect |= MulDiv255Round(dst_u8[0], dst_u8[3]) << 16;
        expect |= MulDiv255Round(dst_u8[1], dst_u8[3]) << 8;
        expect |= MulDiv255Round(dst_u8[2], dst_u8[3]);
        const uint32_t want = swap != 0 ? PMColorSwapRB(expect) : expect;
        if (out[i] != want) {
          return false;
        }
      }
    }
  }

  // Gamma kernel: an arbitrary non-monotonic test table; the real tables
  // are the same bytes the scalar path reads (shared pointer).
  uint8_t lut[256];
  for (size_t i = 0; i < 256; i++) {
    lut[i] = static_cast<uint8_t>((i * 37 + 11) ^ (i >> 3));
  }
  for (int32_t swap = 0; swap <= 1; swap++) {
    uint32_t out[kN];
    memcpy(out, row, sizeof(out));
    HWY_DYNAMIC_DISPATCH(GammaColorFilterRowKernel)
    (out, kN, lut, scale_table, swap);
    for (size_t i = 0; i < kN; i++) {
      const uint32_t src = swap != 0 ? PMColorSwapRB(row[i]) : row[i];
      const uint32_t a = src >> 24;
      const uint32_t scale = scale_table[a];
      const uint32_t r = lut[(scale * ((src >> 16) & 0xff) + (1 << 23)) >> 24];
      const uint32_t g = lut[(scale * ((src >> 8) & 0xff) + (1 << 23)) >> 24];
      const uint32_t b = lut[(scale * (src & 0xff) + (1 << 23)) >> 24];
      uint32_t expect = a << 24;
      expect |= MulDiv255Round(r, a) << 16;
      expect |= MulDiv255Round(g, a) << 8;
      expect |= MulDiv255Round(b, a);
      const uint32_t want = swap != 0 ? PMColorSwapRB(expect) : expect;
      if (out[i] != want) {
        return false;
      }
    }
  }
  return true;
}

// Scalar mirror of BitmapSampler::GetColor's conversion block (the probe
// kernel's tail and the legacy sampler, expression for expression) for
// ValidateColorTransform; returns texture-order color words.
uint32_t ReferenceTransformWord(const ColorTransformParams& t,
                                const float* pos_in, bool src_premul,
                                bool tex_bgra) {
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
  float r = tex_bgra ? pos_in[2] : pos_in[0];
  float g = pos_in[1];
  float b = tex_bgra ? pos_in[0] : pos_in[2];
  const float a = pos_in[3];
  const bool pos = !src_premul || a > 0.f;
  if (src_premul && pos) {
    r /= a;
    g /= a;
    b /= a;
  }
  if (t.decode) {
    r = curve(t.decode_fn, r);
    g = curve(t.decode_fn, g);
    b = curve(t.decode_fn, b);
  }
  if (t.gamut) {
    const float* m = t.gamut_matrix;
    const float o0 = r;
    const float o1 = g;
    const float o2 = b;
    r = m[0] * o0 + m[1] * o1 + m[2] * o2;
    g = m[3] * o0 + m[4] * o1 + m[5] * o2;
    b = m[6] * o0 + m[7] * o1 + m[8] * o2;
  }
  if (t.encode) {
    r = curve(t.encode_fn, r);
    g = curve(t.encode_fn, g);
    b = curve(t.encode_fn, b);
  }
  if (src_premul) {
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
  return quant(tex_bgra ? b : r) | (quant(g) << 8) |
         (quant(tex_bgra ? r : b) << 16) | (quant(a) << 24);
}

bool ValidateColorTransform() {
  // The ColorTransformBlock probe against the scalar ColorSpaceEvalTransferFn
  // / GetColor conversion chain over the folded stage shapes: sRGB -> P3
  // (decode + gamut + encode), sRGB -> linear (decode only), linear -> sRGB
  // (encode only) and sRGB -> AdobeRGB (parametric gamma 2.2), premul and
  // unpremul textures, both texture word orders, alpha edges and
  // out-of-gamut inputs. The curves' vector hn::Pow differs from libm powf
  // in the last bits, so the contract is a +/- 1 per-channel tolerance (the
  // approved takeover decision); alpha bytes must match exactly.
  constexpr size_t kN = 73;  // spans the vector and the scalar tail
  uint32_t state = 0x4c1f7a33u;
  float in[kN * 4];
  for (size_t i = 0; i < kN; i++) {
    uint32_t a = (state = state * 1664525u + 1013904223u) % 256u;
    uint32_t r =
        a == 0 ? 0 : (state = state * 1664525u + 1013904223u) % (a + 1);
    uint32_t g =
        a == 0 ? 0 : (state = state * 1664525u + 1013904223u) % (a + 1);
    uint32_t b =
        a == 0 ? 0 : (state = state * 1664525u + 1013904223u) % (a + 1);
    if (i % 9 == 0) {
      a = 255;
      r = (state = state * 1664525u + 1013904223u) % 256u;
      g = (state = state * 1664525u + 1013904223u) % 256u;
      b = (state = state * 1664525u + 1013904223u) % 256u;
    }
    if (i % 11 == 0) {
      a = 0;
      r = g = b = 0;
    }
    // Texture-order byte positions (BGRA = [B, G, R, A]).
    in[i * 4 + 3] = static_cast<float>(a) / 255.f;
    in[i * 4 + 2] = static_cast<float>(r) / 255.f;
    in[i * 4 + 1] = static_cast<float>(g) / 255.f;
    in[i * 4 + 0] = static_cast<float>(b) / 255.f;
  }

  const std::shared_ptr<const ColorSpace> srgb = ColorSpace::SRGB();
  const std::shared_ptr<const ColorSpace> p3 = ColorSpace::DisplayP3();
  const std::shared_ptr<const ColorSpace> linear = ColorSpace::SRGBLinear();
  const std::shared_ptr<const ColorSpace> adobe = ColorSpace::AdobeRGB();
  const std::pair<std::shared_ptr<const ColorSpace>,
                  std::shared_ptr<const ColorSpace>>
      pairs[] = {{srgb, p3}, {srgb, linear}, {linear, srgb}, {srgb, adobe}};
  for (const auto& pair : pairs) {
    const ColorTransformSteps steps =
        ColorTransformSteps::Resolve(pair.first, pair.second);
    ColorTransformParams t = {};
    t.decode = steps.decode;
    if (steps.decode) {
      memcpy(t.decode_fn, steps.decode_fn, sizeof(float) * 7);
    }
    t.gamut = steps.gamut;
    if (steps.gamut) {
      memcpy(t.gamut_matrix, steps.gamut_matrix, sizeof(float) * 9);
    }
    t.encode = steps.encode;
    if (steps.encode) {
      memcpy(t.encode_fn, steps.encode_fn, sizeof(float) * 7);
    }
    for (int32_t src_premul = 0; src_premul <= 1; src_premul++) {
      for (int32_t tex_bgra = 0; tex_bgra <= 1; tex_bgra++) {
        uint32_t out[kN];
        HWY_DYNAMIC_DISPATCH(ColorTransformProbeKernel)
        (in, out, kN, &t, src_premul, tex_bgra);
        for (size_t i = 0; i < kN; i++) {
          const uint32_t expect = ReferenceTransformWord(
              t, in + i * 4, src_premul != 0, tex_bgra != 0);
          for (int c = 0; c < 4; c++) {
            const int shift = c * 8;
            const int got = static_cast<int>((out[i] >> shift) & 0xff);
            const int want = static_cast<int>((expect >> shift) & 0xff);
            const int slack = c == 3 ? 0 : 1;
            if (std::abs(got - want) > slack) {
              return false;
            }
          }
        }
      }
    }
  }
  return true;
}

constexpr int32_t kStagedChunk = 512;
constexpr int32_t kMaxExactBlitCoord = 16384;

bool IsPowerOfTwo(int32_t v) { return v > 0 && (v & (v - 1)) == 0; }

bool CanBlit1To1(const ImageParams& p, int32_t& out_dx, int32_t& out_dy) {
  // A trilinear pair needs the sampled fetch (a 1:1 draw never picks mip
  // levels, so this is defensive only).
  if (p.texels_mip2 != nullptr) {
    return false;
  }
  if (p.m01 != 0.f || p.m10 != 0.f) {
    return false;
  }
  // The copy path bypasses the sampling math entirely; a color-space
  // transform needs the float pipeline.
  if (!p.transform.IsNoop()) {
    return false;
  }
  if (p.tex_width > kMaxExactBlitCoord || p.tex_height > kMaxExactBlitCoord) {
    return false;
  }
  const float w = static_cast<float>(p.tex_width);
  const float h = static_cast<float>(p.tex_height);
  const float dx_f = p.m02 * w;
  const float dy_f = p.m12 * h;
  if (!std::isfinite(dx_f) || !std::isfinite(dy_f)) {
    return false;
  }
  const int32_t dx = static_cast<int32_t>(std::lround(dx_f));
  const int32_t dy = static_cast<int32_t>(std::lround(dy_f));
  if (std::abs(dx) > kMaxExactBlitCoord || std::abs(dy) > kMaxExactBlitCoord) {
    return false;
  }
  if (!p.bilinear) {
    if (std::abs(p.m00 * w - 1.f) > 1e-6f ||
        std::abs(p.m11 * h - 1.f) > 1e-6f ||
        std::abs(dx_f - static_cast<float>(dx)) > 1e-4f ||
        std::abs(dy_f - static_cast<float>(dy)) > 1e-4f) {
      return false;
    }
    out_dx = dx;
    out_dy = dy;
    return true;
  }
  // Bilinear sampling evaluates floor(u * w - 0.5) and truncates mixed * 255:
  // when w and h are powers of two and the scale/translate are exact
  // reciprocals of w and h, u * w - 0.5 is an exact integer (zero fractional
  // weight), so the 1:1 texel read is bit-exact with SampleUnitLinear.
  if (!IsPowerOfTwo(p.tex_width) || !IsPowerOfTwo(p.tex_height)) {
    return false;
  }
  if (p.m00 != 1.f / w || p.m11 != 1.f / h ||
      p.m02 != static_cast<float>(dx) / w ||
      p.m12 != static_cast<float>(dy) / h) {
    return false;
  }
  out_dx = dx;
  out_dy = dy;
  return true;
}

bool ValidateColorFilterParams(const ColorFilterParams& cf) {
  if (cf.kind == ColorFilterKind::kNone) {
    return true;
  }
  if (cf.kind == ColorFilterKind::kBlend) {
    return SelectRunKernel(cf.blend_mode, false) != nullptr;
  }
  if (cf.kind == ColorFilterKind::kCallback) {
    return cf.callback != nullptr;
  }
  return false;
}

}  // namespace

void ApplyColorFilterRow(uint32_t* pixels_mem, size_t count,
                         const ColorFilterParams& cf, bool dst_bgra) {
  if (cf.kind == ColorFilterKind::kBlend) {
    RunKernelFn kernel = SelectRunKernel(cf.blend_mode, dst_bgra);
    kernel(reinterpret_cast<uint8_t*>(pixels_mem), count,
           PMColorToMemWord(cf.blend_color_pm, dst_bgra));
  } else if (cf.kind == ColorFilterKind::kCallback) {
    cf.callback(pixels_mem, count, cf.callback_ctx);
  }
}

void BlendClearSpan(uint8_t* dst, int32_t len, uint32_t cover,
                    ApplyCoverFn apply_cover) {
  if (cover == 255) {
    memset(dst, 0, static_cast<size_t>(len) * 4);
    return;
  }
  alignas(64) uint32_t zeros[kStagedChunk] = {};
  for (int32_t off = 0; off < len; off += kStagedChunk) {
    const size_t n = static_cast<size_t>(std::min(kStagedChunk, len - off));
    apply_cover(dst + static_cast<size_t>(off) * 4,
                reinterpret_cast<const uint8_t*>(zeros), n, cover);
  }
}

void BlendStagedChunk(BlendMode mode, uint8_t* dst, const uint8_t* src,
                      size_t n, uint32_t cover, VariableKernelFn variable,
                      VariableKernelFn var_src_over,
                      VariableCoverKernelFn var_src_over_cover,
                      ApplyCoverFn apply_cover, bool dst_bgra) {
  if (mode == BlendMode::kSrc) {
    if (cover == 255) {
      memcpy(dst, src, n * 4);
    } else {
      apply_cover(dst, src, n, cover);
    }
    return;
  }
  if (mode == BlendMode::kSrcOver) {
    if (cover == 255) {
      var_src_over(dst, src, n);
    } else {
      var_src_over_cover(dst, src, n, cover);
    }
    return;
  }
  const bool hsl = mode >= BlendMode::kHue;
  if (cover == 255) {
    if (hsl) {
      uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
      const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
      for (size_t k = 0; k < n; k++) {
        dst32[k] = PMColorToMemWord(
            PorterDuffBlend(MemWordToPMColor(src32[k], dst_bgra),
                            MemWordToPMColor(dst32[k], dst_bgra), mode),
            dst_bgra);
      }
    } else {
      variable(dst, src, n);
    }
    return;
  }
  alignas(64) uint32_t blended[kStagedChunk];
  memcpy(blended, dst, n * 4);
  if (hsl) {
    const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
    for (size_t k = 0; k < n; k++) {
      // blended[] feeds ApplyCover (lane-symmetric), so it stays in the
      // destination's word order.
      blended[k] = PMColorToMemWord(
          PorterDuffBlend(MemWordToPMColor(src32[k], dst_bgra),
                          MemWordToPMColor(blended[k], dst_bgra), mode),
          dst_bgra);
    }
  } else {
    variable(reinterpret_cast<uint8_t*>(blended), src, n);
  }
  apply_cover(dst, reinterpret_cast<const uint8_t*>(blended), n, cover);
}

// BlendStagedChunk's glyph-mask twin: a fetched variable-source row meets a
// per-pixel A8 mask (write-side coverage) instead of a constant cover. kSrc
// interpolates toward the fetched row directly; kSrcOver runs the fused
// mask kernel; every other mode stages the blend into a copy of dst and
// interpolates that, mirroring BlendMaskRect's staged arm.
void BlendStagedMaskChunk(BlendMode mode, uint8_t* dst, const uint8_t* src,
                          const uint8_t* mask_row, size_t n,
                          VariableKernelFn variable,
                          VariableMaskKernelFn var_src_over_mask,
                          ApplyMaskFn apply_mask, bool dst_bgra) {
  if (mode == BlendMode::kSrc) {
    apply_mask(dst, src, mask_row, n);
    return;
  }
  if (mode == BlendMode::kSrcOver) {
    var_src_over_mask(dst, src, mask_row, n);
    return;
  }
  if (mode == BlendMode::kClear) {
    alignas(64) uint32_t zeros[kStagedChunk] = {};
    apply_mask(dst, reinterpret_cast<const uint8_t*>(zeros), mask_row, n);
    return;
  }
  const bool hsl = mode >= BlendMode::kHue;
  alignas(64) uint32_t blended[kStagedChunk];
  memcpy(blended, dst, n * 4);
  if (hsl) {
    uint32_t* dst32 = reinterpret_cast<uint32_t*>(blended);
    const uint32_t* src32 = reinterpret_cast<const uint32_t*>(src);
    for (size_t k = 0; k < n; k++) {
      // blended[] feeds the mask interpolation (lane-symmetric), so it stays
      // in the destination's word order.
      dst32[k] = PMColorToMemWord(
          PorterDuffBlend(MemWordToPMColor(src32[k], dst_bgra),
                          MemWordToPMColor(dst32[k], dst_bgra), mode),
          dst_bgra);
    }
  } else {
    variable(reinterpret_cast<uint8_t*>(blended), src, n);
  }
  apply_mask(dst, reinterpret_cast<const uint8_t*>(blended), mask_row, n);
}

bool Validate() {
  // Run the check once through Available(); Validate itself triggers it.
  Available();
  return g_available;
}

bool Available() {
  std::call_once(g_validate_once, ValidateOnce);
  return g_available;
}

const char* UnavailableReason() {
  // Runs the fuse on a first query; the reason stays null while the
  // dispatched kernels are healthy.
  Available();
  return g_unavailable_reason;
}

const char* DispatchedSimdTargetName() {
  return hwy::TargetName(hwy::DispatchedTarget());
}

bool SupportsSolidMode(BlendMode mode) {
  // Every mode has a kernel: coeff modes in integer SIMD, separable advanced
  // modes in f32 SIMD (WGSL formulas), and the cross-channel HSL modes as
  // scalar loops behind the same table.
  return mode <= BlendMode::kLastMode;
}

bool FillSolidSpans(BlendMode mode, uint32_t src_pm, uint8_t* dst_base,
                    size_t row_bytes, int32_t width, int32_t height,
                    const Span* spans, size_t span_count, bool dst_bgra) {
  // Callers gate on SWContext::AccelEnabled() (the context lives in the
  // skity target, not this archive); only the Validate fuse is checked here.
  if (!Available()) {
    return false;
  }
  if (mode == BlendMode::kDst) {
    return true;
  }
  RunKernelFn kernel = SelectRunKernel(mode, dst_bgra);
  if (kernel == nullptr) {
    return false;
  }
  const uint32_t src_word = PMColorToMemWord(src_pm, dst_bgra);
  // The cast resolves the Caller -> function pointer conversion before the
  // conditional: MSVC rejects a conditional whose operands are a Highway
  // Caller and nullptr (no conversion either way).
  CoverKernelFn src_over_cover =
      mode == BlendMode::kSrcOver
          ? static_cast<CoverKernelFn>(
                HWY_DYNAMIC_DISPATCH(SolidRunSrcOverCoverKernel))
          : nullptr;
  ApplyCoverFn apply_cover =
      mode != BlendMode::kSrcOver
          ? static_cast<ApplyCoverFn>(HWY_DYNAMIC_DISPATCH(ApplyCoverRunKernel))
          : nullptr;
  const bool needs_dst_copy =
      mode != BlendMode::kClear && mode != BlendMode::kSrc;
  alignas(64) uint32_t blended[kStagedChunk];

  for (size_t i = 0; i < span_count; i++) {
    int32_t x = spans[i].x;
    int32_t y = spans[i].y;
    int32_t len = spans[i].len;
    if (y < 0 || y >= height || x >= width || len <= 0) {
      continue;
    }
    if (x < 0) {
      len += x;
      x = 0;
    }
    if (x + len > width) {
      len = width - x;
    }
    if (len <= 0) {
      continue;
    }
    int32_t cover = spans[i].cover;
    if (cover <= 0) {
      continue;
    }
    if (cover > 255) {
      cover = 255;
    }
    uint8_t* dst = dst_base + static_cast<size_t>(y) * row_bytes +
                   static_cast<size_t>(x) * 4;
    if (cover == 255) {
      kernel(dst, static_cast<size_t>(len), src_word);
    } else if (src_over_cover != nullptr) {
      // Write-side SrcOver: blend the full color, then interpolate with the
      // destination.
      src_over_cover(dst, static_cast<size_t>(len), src_word,
                     static_cast<uint32_t>(cover));
    } else if (len < 4) {
      // Short AA edge spans (1-3 pixels): avoid staging copy + indirect hops.
      uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
      for (int32_t k = 0; k < len; k++) {
        const uint32_t d_pm = MemWordToPMColor(dst32[k], dst_bgra);
        dst32[k] =
            PMColorToMemWord(ApplyCoverage(PorterDuffBlend(src_pm, d_pm, mode),
                                           d_pm, static_cast<uint8_t>(cover)),
                             dst_bgra);
      }
    } else {
      // Write-side coverage for non-SrcOver modes: blend into a staged chunk
      // through the mode's SIMD kernel, then interpolate toward dst.
      for (int32_t off = 0; off < len; off += kStagedChunk) {
        const size_t n = static_cast<size_t>(std::min(kStagedChunk, len - off));
        uint8_t* dst_chunk = dst + static_cast<size_t>(off) * 4;
        if (needs_dst_copy) {
          memcpy(blended, dst_chunk, n * 4);
        }
        kernel(reinterpret_cast<uint8_t*>(blended), n, src_word);
        apply_cover(dst_chunk, reinterpret_cast<const uint8_t*>(blended), n,
                    static_cast<uint32_t>(cover));
      }
    }
  }
  return true;
}

bool FillSolidRect(BlendMode mode, uint32_t src_pm, uint8_t* dst_base,
                   size_t row_bytes, int32_t dst_width, int32_t dst_height,
                   int32_t x, int32_t y, int32_t width, int32_t height,
                   bool dst_bgra) {
  if (!Available()) {
    return false;
  }
  if (mode == BlendMode::kDst) {
    return true;
  }
  RunKernelFn kernel = SelectRunKernel(mode, dst_bgra);
  if (kernel == nullptr) {
    return false;
  }
  const uint32_t src_word = PMColorToMemWord(src_pm, dst_bgra);
  const int32_t x0 = std::max(x, 0);
  const int32_t y0 = std::max(y, 0);
  const int32_t x1 = std::min(x + width, dst_width);
  const int32_t y1 = std::min(y + height, dst_height);
  if (x0 >= x1 || y0 >= y1) {
    return true;
  }
  const size_t len = static_cast<size_t>(x1 - x0);
  uint8_t* row = dst_base + static_cast<size_t>(y0) * row_bytes +
                 static_cast<size_t>(x0) * 4;
  // Short opaque fills (e.g. many small rects): avoid per-row indirect call
  // overhead into the SIMD run kernel when the row is narrower than a few
  // vectors.
  if (len <= 16 && (mode == BlendMode::kSrc ||
                    (mode == BlendMode::kSrcOver && (src_pm >> 24) == 255u))) {
    const uint32_t word = src_word;
    for (int32_t r = y0; r < y1; r++) {
      uint32_t* dst32 = reinterpret_cast<uint32_t*>(row);
      for (size_t i = 0; i < len; i++) {
        dst32[i] = word;
      }
      row += row_bytes;
    }
    return true;
  }
  for (int32_t r = y0; r < y1; r++) {
    kernel(row, len, src_word);
    row += row_bytes;
  }
  return true;
}

bool InitSolidBlitter(BlendMode mode, uint32_t src_pm, uint8_t* dst_base,
                      size_t row_bytes, int32_t dst_width, int32_t dst_height,
                      bool dst_bgra, SolidBlitter* out) {
  if (out == nullptr || dst_base == nullptr || !Available()) {
    return false;
  }
  out->dst_base = dst_base;
  out->row_bytes = row_bytes;
  out->dst_width = dst_width;
  out->dst_height = dst_height;
  out->src_pm = src_pm;
  out->src_word = PMColorToMemWord(src_pm, dst_bgra);
  out->bgra = dst_bgra;
  out->mode = mode;
  out->is_noop = (mode == BlendMode::kDst);
  if (out->is_noop) {
    out->run_kernel = nullptr;
    out->src_over_cover = nullptr;
    out->apply_cover = nullptr;
    out->mask_kernel = nullptr;
    out->apply_mask = nullptr;
    out->needs_dst_copy = false;
    return true;
  }
  out->run_kernel = SelectRunKernel(mode, dst_bgra);
  if (out->run_kernel == nullptr) {
    return false;
  }
  out->src_over_cover =
      mode == BlendMode::kSrcOver
          ? static_cast<SolidBlitter::CoverFn>(
                HWY_DYNAMIC_DISPATCH(SolidRunSrcOverCoverKernel))
          : nullptr;
  out->apply_cover = mode != BlendMode::kSrcOver
                         ? static_cast<SolidBlitter::ApplyCoverFn>(
                               HWY_DYNAMIC_DISPATCH(ApplyCoverRunKernel))
                         : nullptr;
  out->mask_kernel = SelectMaskKernel(mode);
  out->apply_mask = out->mask_kernel == nullptr
                        ? static_cast<SolidBlitter::ApplyMaskFn>(
                              HWY_DYNAMIC_DISPATCH(ApplyMaskRunKernel))
                        : nullptr;
  out->needs_dst_copy = mode != BlendMode::kClear && mode != BlendMode::kSrc;
  return true;
}

void BlitSolidSpan(const SolidBlitter& blitter, int32_t x, int32_t y,
                   int32_t len, uint8_t cover) {
  if (blitter.is_noop || cover == 0 || y < 0 || y >= blitter.dst_height ||
      x >= blitter.dst_width || len <= 0) {
    return;
  }
  if (x < 0) {
    len += x;
    x = 0;
  }
  if (x + len > blitter.dst_width) {
    len = blitter.dst_width - x;
  }
  if (len <= 0) {
    return;
  }
  uint8_t* dst = blitter.dst_base + static_cast<size_t>(y) * blitter.row_bytes +
                 static_cast<size_t>(x) * 4;
  if (cover == 255) {
    blitter.run_kernel(dst, static_cast<size_t>(len), blitter.src_word);
  } else if (blitter.src_over_cover != nullptr) {
    blitter.src_over_cover(dst, static_cast<size_t>(len), blitter.src_word,
                           static_cast<uint32_t>(cover));
  } else if (len < 4) {
    uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
    for (int32_t k = 0; k < len; k++) {
      const uint32_t d_pm = MemWordToPMColor(dst32[k], blitter.bgra);
      dst32[k] = PMColorToMemWord(
          ApplyCoverage(PorterDuffBlend(blitter.src_pm, d_pm, blitter.mode),
                        d_pm, cover),
          blitter.bgra);
    }
  } else {
    alignas(64) uint32_t blended[kStagedChunk];
    for (int32_t off = 0; off < len; off += kStagedChunk) {
      const size_t n = static_cast<size_t>(std::min(kStagedChunk, len - off));
      uint8_t* dst_chunk = dst + static_cast<size_t>(off) * 4;
      if (blitter.needs_dst_copy) {
        memcpy(blended, dst_chunk, n * 4);
      }
      blitter.run_kernel(reinterpret_cast<uint8_t*>(blended), n,
                         blitter.src_word);
      blitter.apply_cover(dst_chunk, reinterpret_cast<const uint8_t*>(blended),
                          n, static_cast<uint32_t>(cover));
    }
  }
}

void BlitSolidMaskRow(const SolidBlitter& blitter, int32_t x, int32_t y,
                      const uint8_t* mask, int32_t len) {
  if (blitter.is_noop || mask == nullptr || y < 0 || y >= blitter.dst_height ||
      x >= blitter.dst_width || len <= 0) {
    return;
  }
  if (x < 0) {
    mask -= x;
    len += x;
    x = 0;
  }
  if (x + len > blitter.dst_width) {
    len = blitter.dst_width - x;
  }
  if (len <= 0) {
    return;
  }
  uint8_t* dst = blitter.dst_base + static_cast<size_t>(y) * blitter.row_bytes +
                 static_cast<size_t>(x) * 4;
  if (blitter.mask_kernel != nullptr) {
    blitter.mask_kernel(dst, mask, static_cast<size_t>(len), blitter.src_word,
                        255u);
    return;
  }
  alignas(64) uint32_t blended[kStagedChunk];
  for (int32_t off = 0; off < len; off += kStagedChunk) {
    const size_t n = static_cast<size_t>(std::min(kStagedChunk, len - off));
    uint8_t* dst_chunk = dst + static_cast<size_t>(off) * 4;
    if (blitter.needs_dst_copy) {
      memcpy(blended, dst_chunk, n * 4);
    }
    blitter.run_kernel(reinterpret_cast<uint8_t*>(blended), n,
                       blitter.src_word);
    blitter.apply_mask(dst_chunk, reinterpret_cast<const uint8_t*>(blended),
                       mask + off, n);
  }
}

void MulAlphaRow(uint8_t* dst, const uint8_t* src, size_t count) {
  if (count == 0) {
    return;
  }
  if (Available()) {
    HWY_DYNAMIC_DISPATCH(MulAlphaRowKernel)(dst, src, count);
    return;
  }
  for (size_t i = 0; i < count; i++) {
    dst[i] = static_cast<uint8_t>(MulDiv255Round(dst[i], src[i]));
  }
}

void AddCoverageRun(uint16_t* dst, size_t count, uint8_t alpha) {
  if (count == 0) {
    return;
  }
  if (Available()) {
    HWY_DYNAMIC_DISPATCH(AddCoverageRunKernel)(dst, count, alpha);
    return;
  }
  for (size_t i = 0; i < count; i++) {
    dst[i] = static_cast<uint16_t>(dst[i] + alpha);
  }
}

void AddCoverageAlphas(uint16_t* dst, const uint8_t* alphas, size_t count) {
  if (count == 0) {
    return;
  }
  if (Available()) {
    HWY_DYNAMIC_DISPATCH(AddCoverageAlphasKernel)(dst, alphas, count);
    return;
  }
  for (size_t i = 0; i < count; i++) {
    dst[i] = static_cast<uint16_t>(dst[i] + alphas[i]);
  }
}

void ClampCoverageRow(const uint16_t* src, uint8_t* dst, size_t count) {
  if (count == 0) {
    return;
  }
  if (Available()) {
    HWY_DYNAMIC_DISPATCH(ClampCoverageRowKernel)(src, dst, count);
    return;
  }
  for (size_t i = 0; i < count; i++) {
    dst[i] = src[i] >= 255 ? 255 : static_cast<uint8_t>(src[i]);
  }
}

bool BuildGradientLUT(const GradientParams& params, uint32_t* lut) {
  if (params.color_count < 2 || params.seg_start == nullptr ||
      params.seg_end == nullptr || params.colors == nullptr ||
      (params.lut_bgra != 0 && params.lut_bgra != 1)) {
    return false;
  }
  const bool lut_bgra = params.lut_bgra != 0;
  for (int32_t i = 0; i < 512; i++) {
    // The last entry uses the left limit at t = 1: kRepeat is discontinuous
    // there (fract(1) wraps to colors[0]), and interpolating across the
    // jump would smear the wrap seam across the whole last cell. The limit
    // is taken at 1 - 2/4096, safely outside the chain's own nearly-zero
    // snap band (anything closer to 1 snaps back to exactly 1 and wraps).
    // Pixels whose t lands on 1 read this left limit instead of legacy's
    // wrapped colors[0].
    const float t =
        i == 511 ? 1.0f - 2.f / (1 << 12) : static_cast<float>(i) / 511.f;
    // ReferenceGradientColor already emits the kRGBA memory word; the kBGRA
    // LUT is its R/B swap.
    const uint32_t word = ReferenceGradientColor(params, t);
    lut[i] = lut_bgra ? PMColorSwapRB(word) : word;
  }
  return true;
}

namespace {

// Per-thread LUT cache. The entries that matter for an animated UI are very
// few (each gradient of the scene), so a flat array with round-robin
// eviction keeps it simple; the hash only fast-rejects, equality is
// verified against the full stop table.
struct GradientLUTCacheSlot {
  uint64_t hash = 0;
  // Identity of the stop table the LUT was built from.
  int32_t tile_mode = -1;
  int32_t lut_bgra = -1;
  bool use_offsets = false;
  bool premul_stops = false;
  float first_offset = 0.f;
  int32_t color_count = 0;
  std::vector<float> seg_start;
  std::vector<float> seg_end;
  std::vector<float> colors;
  std::vector<uint32_t> lut;
};

// Sized so a typical scene's gradients all stay resident (the example
// scene alone has five); 8 x 2KB of thread-local storage.
constexpr size_t kGradientLUTCacheSlots = 8;

uint64_t StopTableHash(const GradientParams& p) {
  uint64_t h = 1469598103934665603ull;  // FNV-1a
  const auto mix = [&h](const void* data, size_t bytes) {
    const auto* b = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; i++) {
      h ^= b[i];
      h *= 1099511628211ull;
    }
  };
  mix(&p.tile_mode, sizeof(p.tile_mode));
  mix(&p.lut_bgra, sizeof(p.lut_bgra));
  mix(&p.use_offsets, sizeof(p.use_offsets));
  mix(&p.premul_stops, sizeof(p.premul_stops));
  mix(&p.first_offset, sizeof(p.first_offset));
  mix(&p.color_count, sizeof(p.color_count));
  const size_t segs =
      static_cast<size_t>(p.color_count > 0 ? p.color_count - 1 : 0);
  mix(p.seg_start, segs * sizeof(float));
  mix(p.seg_end, segs * sizeof(float));
  mix(p.colors, static_cast<size_t>(p.color_count) * 4 * sizeof(float));
  return h;
}

bool StopTableEqual(const GradientLUTCacheSlot& slot, const GradientParams& p) {
  const size_t segs = static_cast<size_t>(p.color_count - 1);
  return slot.tile_mode == p.tile_mode && slot.lut_bgra == p.lut_bgra &&
         slot.use_offsets == p.use_offsets &&
         slot.premul_stops == p.premul_stops &&
         slot.first_offset == p.first_offset &&
         slot.color_count == p.color_count && slot.seg_start.size() == segs &&
         memcmp(slot.seg_start.data(), p.seg_start, segs * sizeof(float)) ==
             0 &&
         memcmp(slot.seg_end.data(), p.seg_end, segs * sizeof(float)) == 0 &&
         memcmp(slot.colors.data(), p.colors,
                static_cast<size_t>(p.color_count) * 4 * sizeof(float)) == 0;
}

}  // namespace

const uint32_t* AcquireGradientLUT(const GradientParams& params) {
  if (params.color_count < 2 || params.seg_start == nullptr ||
      params.seg_end == nullptr || params.colors == nullptr) {
    return nullptr;
  }
  thread_local GradientLUTCacheSlot slots[kGradientLUTCacheSlots];
  thread_local size_t next = 0;

  const uint64_t hash = StopTableHash(params);
  for (GradientLUTCacheSlot& slot : slots) {
    if (slot.lut.empty() || slot.hash != hash ||
        !StopTableEqual(slot, params)) {
      continue;
    }
    return slot.lut.data();
  }
  GradientLUTCacheSlot& slot = slots[next];
  next = (next + 1) % kGradientLUTCacheSlots;
  slot.hash = hash;
  slot.tile_mode = params.tile_mode;
  slot.lut_bgra = params.lut_bgra;
  slot.use_offsets = params.use_offsets;
  slot.premul_stops = params.premul_stops;
  slot.first_offset = params.first_offset;
  slot.color_count = params.color_count;
  const size_t segs = static_cast<size_t>(params.color_count - 1);
  slot.seg_start.assign(params.seg_start, params.seg_start + segs);
  slot.seg_end.assign(params.seg_end, params.seg_end + segs);
  slot.colors.assign(
      params.colors,
      params.colors + static_cast<size_t>(params.color_count) * 4);
  slot.lut.resize(512);
  if (!BuildGradientLUT(params, slot.lut.data())) {
    slot.lut.clear();
    return nullptr;
  }
  return slot.lut.data();
}

bool FillGradientSpans(const GradientParams& params, BlendMode mode,
                       uint8_t* dst_base, size_t row_bytes, int32_t width,
                       int32_t height, const Span* spans, size_t span_count,
                       bool dst_bgra) {
  // Same contract as FillSolidSpans: the caller checked the SWContext accel
  // gate.
  if (!Available() || params.lut_bgra != (dst_bgra ? 1 : 0)) {
    return false;
  }
  // r = d: nothing to write.
  if (mode == BlendMode::kDst) {
    return true;
  }
  const bool fused = mode == BlendMode::kSrc || mode == BlendMode::kSrcOver;
  GradientKernelFn kernel = nullptr;
  if (fused) {
    kernel = SelectGradientKernel(params, mode);
    if (kernel == nullptr) {
      return false;
    }
  }
  // The remaining modes (and partial-coverage kSrc) fetch each span row into a
  // dense color buffer with the kSrc fetch kernels and blend it through the
  // variable-src engines + write-side coverage interpolation.
  const bool hsl = !fused && mode >= BlendMode::kHue;
  VariableKernelFn variable = nullptr;
  if (!fused && !hsl && mode != BlendMode::kClear) {
    variable = SelectVariableKernel(mode);
    if (variable == nullptr) {
      return false;
    }
  }
  GradientKernelFn fetch_kernel = nullptr;
  if (mode != BlendMode::kClear && mode != BlendMode::kSrcOver) {
    fetch_kernel = SelectGradientKernel(params, BlendMode::kSrc);
    if (fetch_kernel == nullptr) {
      return false;
    }
  }
  VariableKernelFn var_src_over =
      HWY_DYNAMIC_DISPATCH(VariableRunSrcOverKernel);
  VariableCoverKernelFn var_src_over_cover =
      HWY_DYNAMIC_DISPATCH(VariableRunSrcOverCoverKernel);
  ApplyCoverFn apply_cover = HWY_DYNAMIC_DISPATCH(ApplyCoverRunKernel);

  // Stack staging for the dense color rows; long spans fetch and blend in
  // chunks so the buffer stays fixed-size.
  alignas(64) uint32_t staged[kStagedChunk];

  for (size_t i = 0; i < span_count; i++) {
    int32_t x = spans[i].x;
    int32_t y = spans[i].y;
    int32_t len = spans[i].len;
    if (y < 0 || y >= height || x >= width || len <= 0) {
      continue;
    }
    if (x < 0) {
      len += x;
      x = 0;
    }
    if (x + len > width) {
      len = width - x;
    }
    if (len <= 0) {
      continue;
    }
    const uint32_t cover = static_cast<uint32_t>(spans[i].cover) & 0xffu;
    if (cover == 0) {
      continue;
    }
    uint8_t* dst = dst_base + static_cast<size_t>(y) * row_bytes +
                   static_cast<size_t>(x) * 4;
    if (mode == BlendMode::kClear) {
      BlendClearSpan(dst, len, cover, apply_cover);
      continue;
    }
    if (fused && (mode == BlendMode::kSrcOver || cover == 255)) {
      kernel(dst, &params, x, y, static_cast<size_t>(len), cover);
      continue;
    }
    for (int32_t off = 0; off < len; off += kStagedChunk) {
      const size_t n = static_cast<size_t>(std::min(kStagedChunk, len - off));
      // Fetch at full coverage (paint alpha still folds at color level);
      // BlendStagedChunk applies write-side coverage interpolation.
      fetch_kernel(reinterpret_cast<uint8_t*>(staged), &params, x + off, y, n,
                   255);
      BlendStagedChunk(mode, dst + static_cast<size_t>(off) * 4,
                       reinterpret_cast<const uint8_t*>(staged), n, cover,
                       variable, var_src_over, var_src_over_cover, apply_cover,
                       dst_bgra);
    }
  }
  return true;
}

bool SupportsGradientMode(BlendMode mode) {
  // Every mode is served: kSrc/kSrcOver through the fused kernels, the other
  // coeff modes through the variable-src engines, the separable advanced
  // modes in f32, and the cross-channel HSL modes as scalar loops.
  return mode <= BlendMode::kLastMode;
}

bool SupportsImageMode(BlendMode mode) {
  // Every mode is served: 1:1 blits and fused kSrc/kSrcOver directly, the
  // rest through staged fetch + variable-src engines (and scalar HSL).
  return mode <= BlendMode::kLastMode;
}

bool FillImageSpans(const ImageParams& params, BlendMode mode,
                    uint8_t* dst_base, size_t row_bytes, int32_t width,
                    int32_t height, const Span* spans, size_t span_count) {
  // Same contract as FillSolidSpans: the caller checked the SWContext accel
  // gate.
  if (!Available()) {
    return false;
  }
  if (!SupportsImageMode(mode) ||
      !ValidateColorFilterParams(params.color_filter)) {
    return false;
  }
  if (mode == BlendMode::kDst) {
    return true;
  }
  // The caller (PixmapBrush) validates its configuration before building the
  // params; re-check the invariants the kernel itself relies on (the u32
  // offset math needs the texture to fit, and non-finite matrix entries
  // would poison the uv lanes).
  if (params.texels == nullptr || params.tex_width < 1 ||
      params.tex_height < 1 ||
      params.tex_row_bytes < static_cast<size_t>(params.tex_width) * 4 ||
      params.tex_row_bytes * static_cast<size_t>(params.tex_height) >
          0xffffffffull ||
      (params.tex_bgra != 0 && params.tex_bgra != 1) ||
      (params.dst_bgra != 0 && params.dst_bgra != 1)) {
    return false;
  }
  const bool dst_bgra = params.dst_bgra != 0;
  const bool tex_swap_rb = (params.tex_bgra != 0) != (params.dst_bgra != 0);
  const float matrix[6] = {params.m00, params.m01, params.m02,
                           params.m10, params.m11, params.m12};
  for (float entry : matrix) {
    if (!std::isfinite(entry)) {
      return false;
    }
  }

  const bool has_filter = params.color_filter.kind != ColorFilterKind::kNone;
  const bool fused_mode =
      !has_filter && (mode == BlendMode::kSrc || mode == BlendMode::kSrcOver);
  ImageKernelFn fused_kernel =
      fused_mode ? SelectImageKernel(params, mode) : nullptr;
  ImageKernelFn fetch_kernel = mode != BlendMode::kClear
                                   ? SelectImageKernel(params, BlendMode::kSrc)
                                   : nullptr;
  const bool hsl = mode >= BlendMode::kHue;
  VariableKernelFn variable = nullptr;
  if (mode != BlendMode::kClear && mode != BlendMode::kSrc &&
      mode != BlendMode::kSrcOver && !hsl) {
    variable = SelectVariableKernel(mode);
    if (variable == nullptr) {
      return false;
    }
  }
  VariableKernelFn var_src_over =
      HWY_DYNAMIC_DISPATCH(VariableRunSrcOverKernel);
  VariableCoverKernelFn var_src_over_cover =
      HWY_DYNAMIC_DISPATCH(VariableRunSrcOverCoverKernel);
  ApplyCoverFn apply_cover = HWY_DYNAMIC_DISPATCH(ApplyCoverRunKernel);
  PrepareBlitRowFn prepare_row = HWY_DYNAMIC_DISPATCH(PrepareBlitRowKernel);

  int32_t blit_dx = 0;
  int32_t blit_dy = 0;
  const bool can_blit_1to1 = CanBlit1To1(params, blit_dx, blit_dy);
  const bool direct_texel_src = params.src_premul &&
                                params.global_alpha == 255 && !has_filter &&
                                !tex_swap_rb;

  alignas(64) uint32_t staged[kStagedChunk];

  for (size_t i = 0; i < span_count; i++) {
    int32_t x = spans[i].x;
    int32_t y = spans[i].y;
    int32_t len = spans[i].len;
    if (y < 0 || y >= height || x >= width || len <= 0) {
      continue;
    }
    if (x < 0) {
      len += x;
      x = 0;
    }
    if (x + len > width) {
      len = width - x;
    }
    if (len <= 0) {
      continue;
    }
    const uint32_t cover = static_cast<uint32_t>(spans[i].cover) & 0xffu;
    if (cover == 0) {
      continue;
    }
    uint8_t* dst = dst_base + static_cast<size_t>(y) * row_bytes +
                   static_cast<size_t>(x) * 4;
    if (mode == BlendMode::kClear) {
      BlendClearSpan(dst, len, cover, apply_cover);
      continue;
    }

    const bool span_1to1 = can_blit_1to1 && x >= 0 &&
                           x + len <= kMaxExactBlitCoord && y >= 0 &&
                           y < kMaxExactBlitCoord && x + blit_dx >= 0 &&
                           x + len + blit_dx <= params.tex_width &&
                           y + blit_dy >= 0 && y + blit_dy < params.tex_height;
    if (span_1to1) {
      const uint8_t* src_row =
          params.texels +
          static_cast<size_t>(y + blit_dy) * params.tex_row_bytes +
          static_cast<size_t>(x + blit_dx) * 4;
      if (direct_texel_src) {
        if (cover == 255) {
          BlendStagedChunk(mode, dst, src_row, static_cast<size_t>(len), 255,
                           variable, var_src_over, var_src_over_cover,
                           apply_cover, dst_bgra);
        } else {
          for (int32_t off = 0; off < len; off += kStagedChunk) {
            const size_t n =
                static_cast<size_t>(std::min(kStagedChunk, len - off));
            BlendStagedChunk(mode, dst + static_cast<size_t>(off) * 4,
                             src_row + static_cast<size_t>(off) * 4, n, cover,
                             variable, var_src_over, var_src_over_cover,
                             apply_cover, dst_bgra);
          }
        }
        continue;
      }
      for (int32_t off = 0; off < len; off += kStagedChunk) {
        const size_t n = static_cast<size_t>(std::min(kStagedChunk, len - off));
        const uint8_t* src_chunk = src_row + static_cast<size_t>(off) * 4;
        if (params.src_premul && params.global_alpha == 255 && !tex_swap_rb) {
          memcpy(staged, src_chunk, n * 4);
        } else {
          prepare_row(reinterpret_cast<uint8_t*>(staged), src_chunk, n,
                      params.src_premul, params.global_alpha,
                      tex_swap_rb ? 1u : 0u);
        }
        if (has_filter) {
          ApplyColorFilterRow(staged, n, params.color_filter, dst_bgra);
        }
        BlendStagedChunk(mode, dst + static_cast<size_t>(off) * 4,
                         reinterpret_cast<const uint8_t*>(staged), n, cover,
                         variable, var_src_over, var_src_over_cover,
                         apply_cover, dst_bgra);
      }
      continue;
    }

    if (fused_kernel != nullptr &&
        (mode == BlendMode::kSrcOver || cover == 255)) {
      fused_kernel(dst, &params, x, y, static_cast<size_t>(len), cover);
      continue;
    }
    for (int32_t off = 0; off < len; off += kStagedChunk) {
      const size_t n = static_cast<size_t>(std::min(kStagedChunk, len - off));
      fetch_kernel(reinterpret_cast<uint8_t*>(staged), &params, x + off, y, n,
                   255);
      if (has_filter) {
        ApplyColorFilterRow(staged, n, params.color_filter, dst_bgra);
      }
      BlendStagedChunk(mode, dst + static_cast<size_t>(off) * 4,
                       reinterpret_cast<const uint8_t*>(staged), n, cover,
                       variable, var_src_over, var_src_over_cover, apply_cover,
                       dst_bgra);
    }
  }
  return true;
}

bool BlendMaskRect(BlendMode mode, uint32_t src_pm, uint8_t global_alpha,
                   uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                   int32_t dst_height, int32_t x, int32_t y,
                   const uint8_t* mask, size_t mask_stride, int32_t width,
                   int32_t height, bool dst_bgra) {
  // Same contract as FillSolidSpans: the caller checked the SWContext accel
  // gate.
  if (!Available()) {
    return false;
  }
  if (mask == nullptr || width < 0 || height < 0 ||
      mode > BlendMode::kLastMode) {
    return false;
  }
  if (mode == BlendMode::kDst) {
    return true;
  }
  // Clip the rect to the destination surface; the mask pointer follows the
  // clip so the caller can pass an unclipped rect with a full mask.
  int32_t x0 = std::max(x, 0);
  int32_t y0 = std::max(y, 0);
  const int32_t x1 = std::min(x + width, dst_width);
  const int32_t y1 = std::min(y + height, dst_height);
  if (x0 >= x1 || y0 >= y1) {
    return true;  // Fully outside; nothing to blend.
  }
  mask +=
      static_cast<size_t>(y0 - y) * mask_stride + static_cast<size_t>(x0 - x);
  const size_t count = static_cast<size_t>(x1 - x0);
  const uint32_t src_word = PMColorToMemWord(src_pm, dst_bgra);
  MaskKernelFn fused_kernel = SelectMaskKernel(mode);
  if (fused_kernel != nullptr) {
    for (int32_t row = y0; row < y1; row++) {
      fused_kernel(dst_base + static_cast<size_t>(row) * row_bytes +
                       static_cast<size_t>(x0) * 4,
                   mask, count, src_word, global_alpha);
      mask += mask_stride;
    }
    return true;
  }

  RunKernelFn solid_kernel = SelectRunKernel(mode, dst_bgra);
  if (solid_kernel == nullptr) {
    return false;
  }
  ApplyMaskFn apply_mask = HWY_DYNAMIC_DISPATCH(ApplyMaskRunKernel);
  const uint32_t opacity_src =
      global_alpha == 255
          ? src_word
          : PMColorMul(src_word, ColorSetARGB(global_alpha, global_alpha,
                                              global_alpha, global_alpha));
  const bool needs_dst_copy = mode != BlendMode::kClear;
  alignas(64) uint32_t blended[kStagedChunk];
  for (int32_t row = y0; row < y1; row++) {
    uint8_t* dst_row = dst_base + static_cast<size_t>(row) * row_bytes +
                       static_cast<size_t>(x0) * 4;
    for (size_t off = 0; off < count; off += kStagedChunk) {
      const size_t n = std::min<size_t>(kStagedChunk, count - off);
      uint8_t* dst_chunk = dst_row + off * 4;
      if (needs_dst_copy) {
        memcpy(blended, dst_chunk, n * 4);
      }
      solid_kernel(reinterpret_cast<uint8_t*>(blended), n, opacity_src);
      apply_mask(dst_chunk, reinterpret_cast<const uint8_t*>(blended),
                 mask + off, n);
    }
    mask += mask_stride;
  }
  return true;
}

namespace {

// LUT fetch mirroring GradientRunKernelT's addressing bit-exactly (snap and
// tile remap order, truncating index convert, rounded frac8, signed-delta
// wrap-around lerp, paint-alpha fold), so the scalar arm of FillGradientMask
// and its Validate() probe agree with the dispatched kernels to the bit.
uint32_t FetchGradientLUTWord(const GradientParams& p, float t) {
  const float kEps = 1.0f / (1 << 12);
  t = std::abs(t) <= kEps ? 0.f : t;
  t = std::abs(t - 1.f) <= kEps ? 1.f : t;
  if (p.tile_mode == static_cast<int32_t>(TileMode::kDecal)) {
    if (t < 0.f || t >= 1.f) {
      return 0;
    }
  } else if (p.tile_mode == static_cast<int32_t>(TileMode::kClamp)) {
    t = std::min(1.f, std::max(0.f, t));
  } else if (p.tile_mode == static_cast<int32_t>(TileMode::kRepeat)) {
    t = t - std::floor(t);
  } else {  // kMirror (kDecal kept t through the fall-through).
    const float t1 = t - 1;
    const float t2 = t1 - 2 * std::floor(t1 * 0.5f) - 1;
    t = std::abs(t2);
  }
  const float u = t * static_cast<float>(p.lut_entries - 1);
  const uint32_t i0 = std::min(std::max(static_cast<uint32_t>(u), 0u),
                               static_cast<uint32_t>(p.lut_entries - 1));
  const float frac_f = u - static_cast<float>(i0);
  const uint32_t frac8 =
      std::min(static_cast<uint32_t>(frac_f * 256.f + 0.5f), 255u);
  const uint32_t c0 = p.lut[i0];
  const uint32_t c1 =
      p.lut[i0 + 1 == static_cast<uint32_t>(p.lut_entries) ? i0 : i0 + 1];
  uint32_t out = 0;
  for (int ch = 0; ch < 4; ch++) {
    const uint32_t c0v = (c0 >> (ch * 8)) & 0xff;
    const int delta =
        static_cast<int>((c1 >> (ch * 8)) & 0xff) - static_cast<int>(c0v);
    // The kernel's u16 wrap-around product + arithmetic shift; only the low
    // byte of the wrapped intermediate matters, so int here is exact.
    const int scaled =
        (static_cast<int16_t>(
             static_cast<uint16_t>(delta * static_cast<int>(frac8)) + 128u) >>
         8);
    uint16_t w = static_cast<uint16_t>(c0v + scaled);
    if (p.global_alpha != 255) {
      const uint32_t v = static_cast<uint32_t>(w) * p.global_alpha;
      w = static_cast<uint16_t>((v + 128 + ((v + 128) >> 8)) >> 8);
    }
    out |= static_cast<uint32_t>(w & 0xff) << (ch * 8);
  }
  return out;
}

// Clips the glyph rect to the surface and shifts the mask along; shared by
// the shader mask entry points (same contract as BlendMaskRect).
struct MaskRectClip {
  int32_t x0, y0, x1, y1;
  const uint8_t* mask;
  bool empty() const { return x0 >= x1 || y0 >= y1; }
};

MaskRectClip ClipMaskRect(int32_t x, int32_t y, const uint8_t* mask,
                          size_t mask_stride, int32_t width, int32_t height,
                          int32_t dst_width, int32_t dst_height) {
  MaskRectClip c;
  c.x0 = std::max(x, 0);
  c.y0 = std::max(y, 0);
  c.x1 = std::min(x + width, dst_width);
  c.y1 = std::min(y + height, dst_height);
  c.mask = mask + static_cast<size_t>(c.y0 - y) * mask_stride +
           static_cast<size_t>(c.x0 - x);
  return c;
}

// Scalar twin of FillGradientMask: the legacy glyph-mask chain with LUT
// colors. Runs when the SIMD fuse is unavailable (a deferred glyph task has
// no legacy re-render) and serves as the Validate() known answer.
void BlendGradientMaskReference(const GradientParams& p, BlendMode mode,
                                uint8_t* dst_base, size_t row_bytes,
                                int32_t dst_width, int32_t dst_height,
                                int32_t x, int32_t y, const uint8_t* mask,
                                size_t mask_stride, int32_t width,
                                int32_t height, bool dst_bgra) {
  MaskRectClip c = ClipMaskRect(x, y, mask, mask_stride, width, height,
                                dst_width, dst_height);
  if (c.empty()) {
    return;
  }
  if (mode == BlendMode::kDst) {
    return;
  }
  for (int32_t row = c.y0; row < c.y1; row++) {
    uint32_t* dst32 = reinterpret_cast<uint32_t*>(
        dst_base + static_cast<size_t>(row) * row_bytes +
        static_cast<size_t>(c.x0) * 4);
    for (int32_t i = 0; i < c.x1 - c.x0; i++) {
      const float t = ReferenceGradientT(p, c.x0 + i, row);
      const uint32_t word = std::isnan(t) ? 0u : FetchGradientLUTWord(p, t);
      dst32[i] = ReferenceBlend(mode, MemWordToPMColor(word, dst_bgra),
                                dst32[i], c.mask[i], dst_bgra);
    }
    c.mask += mask_stride;
  }
}

// Scalar twin of FillImageMask: PixmapBrush color chain (sample, premul,
// paint alpha, color filter) under the glyph mask's write-side coverage.
void BlendImageMaskReference(const ImageParams& p, BlendMode mode,
                             uint8_t* dst_base, size_t row_bytes,
                             int32_t dst_width, int32_t dst_height, int32_t x,
                             int32_t y, const uint8_t* mask, size_t mask_stride,
                             int32_t width, int32_t height, bool dst_bgra) {
  MaskRectClip c = ClipMaskRect(x, y, mask, mask_stride, width, height,
                                dst_width, dst_height);
  if (c.empty() || mode == BlendMode::kDst) {
    return;
  }
  const bool mixed = (p.tex_bgra != 0) != dst_bgra;
  const uint32_t opacity = ColorSetARGB(p.global_alpha, p.global_alpha,
                                        p.global_alpha, p.global_alpha);
  for (int32_t row = c.y0; row < c.y1; row++) {
    uint32_t* dst32 = reinterpret_cast<uint32_t*>(
        dst_base + static_cast<size_t>(row) * row_bytes +
        static_cast<size_t>(c.x0) * 4);
    for (int32_t i = 0; i < c.x1 - c.x0; i++) {
      uint32_t src_mem = ReferenceImageColor(p, c.x0 + i, row);
      if (mixed) {
        src_mem = PMColorSwapRB(src_mem);
      }
      uint32_t src_pm = MemWordToPMColor(src_mem, dst_bgra);
      if (p.global_alpha != 255) {
        src_pm = PMColorMul(src_pm, opacity);
      }
      if (p.color_filter.kind == ColorFilterKind::kBlend) {
        src_pm = PorterDuffBlend(p.color_filter.blend_color_pm, src_pm,
                                 p.color_filter.blend_mode);
      } else if (p.color_filter.kind == ColorFilterKind::kCallback) {
        uint32_t word = PMColorToMemWord(src_pm, dst_bgra);
        p.color_filter.callback(&word, 1, p.color_filter.callback_ctx);
        src_pm = MemWordToPMColor(word, dst_bgra);
      }
      dst32[i] = ReferenceBlend(mode, src_pm, dst32[i], c.mask[i], dst_bgra);
    }
    c.mask += mask_stride;
  }
}

// Core row loops of FillGradientMask / FillImageMask: the dispatched
// kernels run directly, with NO Available() call - ValidateOnce drives these
// through its probes, and Available() re-enters the pending call_once
// (deadlock). The public entry points own the availability fallback.
bool RunGradientMaskRows(const GradientParams& params, BlendMode mode,
                         uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                         int32_t dst_height, int32_t x, int32_t y,
                         const uint8_t* mask, size_t mask_stride, int32_t width,
                         int32_t height, bool dst_bgra) {
  GradientKernelFn fetch_kernel = SelectGradientKernel(params, BlendMode::kSrc);
  if (fetch_kernel == nullptr) {
    return false;
  }
  VariableKernelFn variable = nullptr;
  const bool hsl = mode >= BlendMode::kHue;
  if (mode != BlendMode::kClear && mode != BlendMode::kSrc &&
      mode != BlendMode::kSrcOver && !hsl) {
    variable = SelectVariableKernel(mode);
    if (variable == nullptr) {
      return false;
    }
  }
  VariableMaskKernelFn var_src_over_mask =
      HWY_DYNAMIC_DISPATCH(VariableRunSrcOverMaskKernel);
  ApplyMaskFn apply_mask = HWY_DYNAMIC_DISPATCH(ApplyMaskRunKernel);

  const MaskRectClip c = ClipMaskRect(x, y, mask, mask_stride, width, height,
                                      dst_width, dst_height);
  if (c.empty()) {
    return true;
  }
  const int32_t count = c.x1 - c.x0;
  alignas(64) uint32_t staged[kStagedChunk];
  const uint8_t* mask_row = c.mask;
  for (int32_t row = c.y0; row < c.y1; row++) {
    uint8_t* dst_row = dst_base + static_cast<size_t>(row) * row_bytes +
                       static_cast<size_t>(c.x0) * 4;
    for (int32_t off = 0; off < count; off += kStagedChunk) {
      const size_t n = std::min<size_t>(kStagedChunk, count - off);
      if (mode != BlendMode::kClear) {
        fetch_kernel(reinterpret_cast<uint8_t*>(staged), &params, c.x0 + off,
                     row, n, 255);
      }
      BlendStagedMaskChunk(mode, dst_row + static_cast<size_t>(off) * 4,
                           reinterpret_cast<const uint8_t*>(staged),
                           mask_row + off, n, variable, var_src_over_mask,
                           apply_mask, dst_bgra);
    }
    mask_row += mask_stride;
  }
  return true;
}

bool RunImageMaskRows(const ImageParams& params, BlendMode mode,
                      uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                      int32_t dst_height, int32_t x, int32_t y,
                      const uint8_t* mask, size_t mask_stride, int32_t width,
                      int32_t height) {
  ImageKernelFn fetch_kernel = SelectImageKernel(params, BlendMode::kSrc);
  VariableKernelFn variable = nullptr;
  const bool hsl = mode >= BlendMode::kHue;
  if (mode != BlendMode::kClear && mode != BlendMode::kSrc &&
      mode != BlendMode::kSrcOver && !hsl) {
    variable = SelectVariableKernel(mode);
    if (variable == nullptr) {
      return false;
    }
  }
  VariableMaskKernelFn var_src_over_mask =
      HWY_DYNAMIC_DISPATCH(VariableRunSrcOverMaskKernel);
  ApplyMaskFn apply_mask = HWY_DYNAMIC_DISPATCH(ApplyMaskRunKernel);

  const MaskRectClip c = ClipMaskRect(x, y, mask, mask_stride, width, height,
                                      dst_width, dst_height);
  if (c.empty()) {
    return true;
  }
  const bool has_filter = params.color_filter.kind != ColorFilterKind::kNone;
  const bool dst_bgra = params.dst_bgra != 0;
  const int32_t count = c.x1 - c.x0;
  alignas(64) uint32_t staged[kStagedChunk];
  const uint8_t* mask_row = c.mask;
  for (int32_t row = c.y0; row < c.y1; row++) {
    uint8_t* dst_row = dst_base + static_cast<size_t>(row) * row_bytes +
                       static_cast<size_t>(c.x0) * 4;
    for (int32_t off = 0; off < count; off += kStagedChunk) {
      const size_t n = std::min<size_t>(kStagedChunk, count - off);
      if (mode != BlendMode::kClear) {
        fetch_kernel(reinterpret_cast<uint8_t*>(staged), &params, c.x0 + off,
                     row, n, 255);
        if (has_filter) {
          ApplyColorFilterRow(staged, n, params.color_filter, dst_bgra);
        }
      }
      BlendStagedMaskChunk(mode, dst_row + static_cast<size_t>(off) * 4,
                           reinterpret_cast<const uint8_t*>(staged),
                           mask_row + off, n, variable, var_src_over_mask,
                           apply_mask, dst_bgra);
    }
    mask_row += mask_stride;
  }
  return true;
}

// One FillGradientMask / FillImageMask probe per (mode, format): dispatched
// kernels against the scalar twins, mask rows with every coverage edge.
bool ValidateShaderMasks() {
  constexpr int32_t kW = 37;
  constexpr int32_t kH = 3;
  uint8_t mask[kW * kH];
  for (size_t i = 0; i < sizeof(mask); i++) {
    static const uint8_t kEdgeValues[] = {0, 1, 64, 128, 254, 255};
    mask[i] = kEdgeValues[(i * 7) % 6];
  }

  // Gradient: linear over a wide t sweep so the LUT interpolation runs.
  float seg_start[] = {0.f, 0.5f};
  float seg_end[] = {0.5f, 1.f};
  float colors[] = {0.9f, 0.1f, 0.05f, 1.f,  0.1f,  0.8f,
                    0.9f, 1.f,  0.05f, 0.2f, 0.75f, 0.6f};
  std::vector<uint32_t> lut(512);
  for (int fmt = 0; fmt < 2; fmt++) {
    const bool bgra = fmt == 1;
    for (BlendMode mode :
         {BlendMode::kSrc, BlendMode::kSrcOver, BlendMode::kSrcATop,
          BlendMode::kMultiply, BlendMode::kLuminosity}) {
      GradientParams p{};
      p.type = 0;
      // Steep diagonal t sweep across the row, biased past both ends for the
      // clamp tile path.
      p.m00 = 0.06f;
      p.m01 = 0.013f;
      p.m02 = -0.3f;
      p.m10 = 0.2f;
      p.m11 = 0.07f;
      p.m12 = 0.1f;
      p.tile_mode = static_cast<int32_t>(TileMode::kClamp);
      p.lut_bgra = fmt;
      p.global_alpha = 200;
      p.use_offsets = true;
      p.first_offset = 0.f;
      p.premul_stops = false;
      p.color_count = 3;
      p.seg_start = seg_start;
      p.seg_end = seg_end;
      p.colors = colors;
      p.lut_entries = 512;
      if (!BuildGradientLUT(p, lut.data())) {
        return false;
      }
      p.lut = lut.data();
      uint32_t dst[kW * kH];
      uint32_t expect[kW * kH];
      for (size_t i = 0; i < kW * kH; i++) {
        dst[i] = ColorToPMColor(static_cast<uint32_t>(i * 2654435761u));
      }
      memcpy(expect, dst, sizeof(dst));
      if (!RunGradientMaskRows(p, mode, reinterpret_cast<uint8_t*>(dst), kW * 4,
                               kW, kH, 1, 0, mask, kW, kW - 2, kH, bgra)) {
        return false;
      }
      BlendGradientMaskReference(p, mode, reinterpret_cast<uint8_t*>(expect),
                                 kW * 4, kW, kH, 1, 0, mask, kW, kW - 2, kH,
                                 bgra);
      for (size_t i = 0; i < kW * kH; i++) {
        if (dst[i] != expect[i]) {
          return false;
        }
      }
    }
  }

  // Image: the ValidateImages texture shape, one mixed-order draw.
  constexpr int32_t kTexW = 7;
  constexpr int32_t kTexH = 5;
  uint8_t texels[kTexH * kTexW * 4];
  for (int32_t y = 0; y < kTexH; y++) {
    for (int32_t x = 0; x < kTexW; x++) {
      const uint32_t hash = static_cast<uint32_t>(y * kTexW + x) * 2654435761u;
      const uint32_t alpha = 128 + (hash >> 24) % 128;
      const uint32_t r = (hash >> 8) % (alpha + 1);
      const uint32_t g = (hash >> 16) % (alpha + 1);
      const uint32_t b = (hash >> 4) % 200;
      *reinterpret_cast<uint32_t*>(texels +
                                   (static_cast<size_t>(y) * kTexW + x) * 4) =
          r | (g << 8) | (b << 16) | (alpha << 24);
    }
  }
  for (int fmt = 0; fmt < 2; fmt++) {
    for (BlendMode mode : {BlendMode::kSrc, BlendMode::kSrcOver,
                           BlendMode::kDstOut, BlendMode::kHue}) {
      ImageParams p{};
      p.tex_bgra = fmt;
      p.dst_bgra = 1 - fmt;  // mixed orders exercise the fetch swap
      p.texels = texels;
      p.tex_row_bytes = static_cast<uint32_t>(kTexW) * 4;
      p.tex_width = kTexW;
      p.tex_height = kTexH;
      p.m00 = 0.13f;
      p.m01 = 0.007f;
      p.m02 = -0.2f;
      p.m10 = 0.21f;
      p.m11 = 0.011f;
      p.m12 = -0.35f;
      p.x_tile_mode = static_cast<int32_t>(TileMode::kClamp);
      p.y_tile_mode = static_cast<int32_t>(TileMode::kRepeat);
      p.bilinear = true;
      p.src_premul = true;
      p.global_alpha = 200;
      uint32_t dst[kW * kH];
      uint32_t expect[kW * kH];
      for (size_t i = 0; i < kW * kH; i++) {
        dst[i] = ColorToPMColor(static_cast<uint32_t>(i * 2654435761u));
      }
      memcpy(expect, dst, sizeof(dst));
      if (!RunImageMaskRows(p, mode, reinterpret_cast<uint8_t*>(dst), kW * 4,
                            kW, kH, 1, 0, mask, kW, kW - 2, kH)) {
        return false;
      }
      BlendImageMaskReference(p, mode, reinterpret_cast<uint8_t*>(expect),
                              kW * 4, kW, kH, 1, 0, mask, kW, kW - 2, kH,
                              p.dst_bgra != 0);
      for (size_t i = 0; i < kW * kH; i++) {
        if (dst[i] != expect[i]) {
          return false;
        }
      }
    }
  }

  // Image, trilinear: a 4x3 second level rides the same mask pipeline
  // (this is the glyph-plan shape the trilinear fetch now serves).
  constexpr int32_t kMip2W = 4;
  constexpr int32_t kMip2H = 3;
  uint8_t mip2_texels[kMip2H * kMip2W * 4];
  for (int32_t y = 0; y < kMip2H; y++) {
    for (int32_t x = 0; x < kMip2W; x++) {
      const uint32_t hash =
          (static_cast<uint32_t>(y * kMip2W + x) * 2654435761u) ^ 0x9e37u;
      const uint32_t alpha = 128 + (hash >> 24) % 128;
      const uint32_t r = (hash >> 8) % (alpha + 1);
      const uint32_t g = (hash >> 16) % (alpha + 1);
      const uint32_t b = (hash >> 4) % 200;
      *reinterpret_cast<uint32_t*>(mip2_texels +
                                   (static_cast<size_t>(y) * kMip2W + x) * 4) =
          r | (g << 8) | (b << 16) | (alpha << 24);
    }
  }
  for (int fmt = 0; fmt < 2; fmt++) {
    for (BlendMode mode : {BlendMode::kSrc, BlendMode::kSrcOver}) {
      ImageParams p{};
      p.tex_bgra = fmt;
      p.dst_bgra = 1 - fmt;
      p.texels = texels;
      p.tex_row_bytes = static_cast<uint32_t>(kTexW) * 4;
      p.tex_width = kTexW;
      p.tex_height = kTexH;
      p.texels_mip2 = mip2_texels;
      p.tex_mip2_row_bytes = static_cast<uint32_t>(kMip2W) * 4;
      p.tex_mip2_width = kMip2W;
      p.tex_mip2_height = kMip2H;
      p.mip_weight = 73;
      p.m00 = 0.13f;
      p.m01 = 0.007f;
      p.m02 = -0.2f;
      p.m10 = 0.21f;
      p.m11 = 0.011f;
      p.m12 = -0.35f;
      p.x_tile_mode = static_cast<int32_t>(TileMode::kClamp);
      p.y_tile_mode = static_cast<int32_t>(TileMode::kRepeat);
      p.bilinear = true;
      p.src_premul = true;
      p.global_alpha = 200;
      uint32_t dst[kW * kH];
      uint32_t expect[kW * kH];
      for (size_t i = 0; i < kW * kH; i++) {
        dst[i] = ColorToPMColor(static_cast<uint32_t>(i * 2654435761u));
      }
      memcpy(expect, dst, sizeof(dst));
      if (!RunImageMaskRows(p, mode, reinterpret_cast<uint8_t*>(dst), kW * 4,
                            kW, kH, 1, 0, mask, kW, kW - 2, kH)) {
        return false;
      }
      BlendImageMaskReference(p, mode, reinterpret_cast<uint8_t*>(expect),
                              kW * 4, kW, kH, 1, 0, mask, kW, kW - 2, kH,
                              p.dst_bgra != 0);
      for (size_t i = 0; i < kW * kH; i++) {
        if (dst[i] != expect[i]) {
          return false;
        }
      }
    }
  }
  return true;
}

}  // namespace

// Glyph-mask blend whose source colors come from a gradient: each row is
// fetched at full coverage through the gradient kSrc kernels (paint alpha and
// the folded color filter already live in the LUT chain, exactly like
// FillGradientSpans) and then meets the mask bytes as write-side coverage.
// Rect / mask / destination contract identical to BlendMaskRect.
//
// Unlike FillGradientSpans this does not fall back to the caller when the
// accelerator is unavailable: a deferred glyph task cannot re-render through
// the legacy brush, so the scalar reference twin runs instead (bit-exact
// with the kernels). Returns false only on invalid input or an unsupported
// mode.
bool FillGradientMask(const GradientParams& params, BlendMode mode,
                      uint8_t* dst_base, size_t row_bytes, int32_t dst_width,
                      int32_t dst_height, int32_t x, int32_t y,
                      const uint8_t* mask, size_t mask_stride, int32_t width,
                      int32_t height, bool dst_bgra) {
  if (mask == nullptr || width < 0 || height < 0 ||
      mode > BlendMode::kLastMode || params.lut == nullptr ||
      params.lut_entries < 2 || params.lut_bgra != (dst_bgra ? 1 : 0)) {
    return false;
  }
  if (mode == BlendMode::kDst) {
    return true;
  }
  if (!Available()) {
    BlendGradientMaskReference(params, mode, dst_base, row_bytes, dst_width,
                               dst_height, x, y, mask, mask_stride, width,
                               height, dst_bgra);
    return true;
  }
  return RunGradientMaskRows(params, mode, dst_base, row_bytes, dst_width,
                             dst_height, x, y, mask, mask_stride, width, height,
                             dst_bgra);
}

// Glyph-mask blend whose source colors come from an image shader: per-row
// fetch through the image kSrc kernels (paint alpha folded, optional color
// filter applied on the staged row - the PixmapBrush chain) with the mask as
// write-side coverage. Contract and fallback semantics as FillGradientMask.
bool FillImageMask(const ImageParams& params, BlendMode mode, uint8_t* dst_base,
                   size_t row_bytes, int32_t dst_width, int32_t dst_height,
                   int32_t x, int32_t y, const uint8_t* mask,
                   size_t mask_stride, int32_t width, int32_t height) {
  if (mask == nullptr || width < 0 || height < 0 ||
      mode > BlendMode::kLastMode) {
    return false;
  }
  if (mode == BlendMode::kDst) {
    return true;
  }
  if (params.texels == nullptr || params.tex_width < 1 ||
      params.tex_height < 1 ||
      params.tex_row_bytes < static_cast<size_t>(params.tex_width) * 4 ||
      params.tex_row_bytes * static_cast<size_t>(params.tex_height) >
          0xffffffffull ||
      (params.tex_bgra != 0 && params.tex_bgra != 1) ||
      (params.dst_bgra != 0 && params.dst_bgra != 1) ||
      !ValidateColorFilterParams(params.color_filter)) {
    return false;
  }
  const float matrix[6] = {params.m00, params.m01, params.m02,
                           params.m10, params.m11, params.m12};
  for (float entry : matrix) {
    if (!std::isfinite(entry)) {
      return false;
    }
  }
  if (!Available()) {
    BlendImageMaskReference(params, mode, dst_base, row_bytes, dst_width,
                            dst_height, x, y, mask, mask_stride, width, height,
                            params.dst_bgra != 0);
    return true;
  }
  return RunImageMaskRows(params, mode, dst_base, row_bytes, dst_width,
                          dst_height, x, y, mask, mask_stride, width, height);
}

bool StackBlurHorizontal(const uint8_t* src, size_t src_row_bytes, uint8_t* dst,
                         size_t dst_row_bytes, int32_t width, int32_t height,
                         int32_t radius, int32_t y_begin, int32_t y_end) {
  if (!Available()) {
    return false;
  }
  if (src == nullptr || dst == nullptr || width <= 0 || height <= 0 ||
      radius < 2 || radius > 254 ||
      src_row_bytes < static_cast<size_t>(width) * 4 ||
      dst_row_bytes < static_cast<size_t>(width) * 4) {
    return false;
  }
  const int32_t y0 = std::max<int32_t>(0, y_begin);
  const int32_t y1 = std::min<int32_t>(height, y_end);
  if (y0 >= y1) {
    return true;
  }
  HWY_DYNAMIC_DISPATCH(StackBlurHorizontalKernel)
  (src, src_row_bytes, dst, dst_row_bytes, width, radius, kStackBlurMul[radius],
   kStackBlurShr[radius], y0, y1);
  return true;
}

bool StackBlurVertical(uint8_t* dst, size_t row_bytes, int32_t width,
                       int32_t height, int32_t radius, int32_t x_begin,
                       int32_t x_end) {
  if (!Available()) {
    return false;
  }
  if (dst == nullptr || width <= 0 || height <= 0 || radius < 2 ||
      radius > 254 || row_bytes < static_cast<size_t>(width) * 4) {
    return false;
  }
  const int32_t x0 = std::max<int32_t>(0, x_begin);
  const int32_t x1 = std::min<int32_t>(width, x_end);
  if (x0 >= x1) {
    return true;
  }
  HWY_DYNAMIC_DISPATCH(StackBlurVerticalKernel)
  (dst, row_bytes, height, radius, kStackBlurMul[radius], kStackBlurShr[radius],
   x0, x1);
  return true;
}

bool TintShadowRows(uint8_t* dst_base, size_t row_bytes, int32_t width,
                    int32_t height, uint32_t shadow_color) {
  // Same contract as FillSolidSpans: the caller checked the SWContext accel
  // gate.
  if (!Available()) {
    return false;
  }
  if (dst_base == nullptr || width <= 0 || height <= 0 ||
      row_bytes < static_cast<size_t>(width) * 4) {
    return false;
  }
  const uint32_t color_a = ColorGetA(shadow_color);
  const uint32_t rgb_word = PMColorSwapRB(shadow_color) & 0x00ffffffu;
  for (int32_t y = 0; y < height; y++) {
    HWY_DYNAMIC_DISPATCH(TintShadowRowKernel)
    (dst_base + static_cast<size_t>(y) * row_bytes, static_cast<size_t>(width),
     rgb_word, color_a);
  }
  return true;
}

bool ApplyMatrixColorFilterRow(uint32_t* pixels_mem, size_t count,
                               const int16_t* matrix, bool dst_bgra) {
  // Same contract as FillSolidSpans: the caller checked the SWContext accel
  // gate.
  if (!Available() || pixels_mem == nullptr || matrix == nullptr ||
      count == 0) {
    return false;
  }
  HWY_DYNAMIC_DISPATCH(MatrixColorFilterRowKernel)
  (pixels_mem, count, matrix, GetUnPreMultiplyScaleTable(), dst_bgra ? 0 : 1);
  return true;
}

bool ApplyGammaColorFilterRow(uint32_t* pixels_mem, size_t count,
                              const uint8_t* lut, bool dst_bgra) {
  if (!Available() || pixels_mem == nullptr || lut == nullptr || count == 0) {
    return false;
  }
  HWY_DYNAMIC_DISPATCH(GammaColorFilterRowKernel)
  (pixels_mem, count, lut, GetUnPreMultiplyScaleTable(), dst_bgra ? 0 : 1);
  return true;
}

bool MorphHorizontalRows(const uint8_t* src, size_t src_row_bytes, uint8_t* dst,
                         size_t dst_row_bytes, int32_t width, int32_t height,
                         int32_t radius, bool dilate, int32_t y_begin,
                         int32_t y_end) {
  // Same contract as FillSolidSpans: the caller checked the SWContext accel
  // gate.
  if (!Available()) {
    return false;
  }
  // width <= 1 degenerates to the identity (the radius clamps to 0), which
  // the caller's scalar procs already handle; the size guard keeps the
  // kernel's scratch buffers bounded.
  if (src == nullptr || dst == nullptr || width <= 1 || height <= 0 ||
      radius <= 0 || radius > (1 << 20) ||
      src_row_bytes < static_cast<size_t>(width) * 4 ||
      dst_row_bytes < static_cast<size_t>(width) * 4 ||
      static_cast<int64_t>(width) + 2 * radius > (1 << 27)) {
    return false;
  }
  const int32_t y0 = std::max<int32_t>(0, y_begin);
  const int32_t y1 = std::min<int32_t>(height, y_end);
  if (y0 >= y1) {
    return true;
  }
  if (radius > width - 1) {
    radius = width - 1;
  }
  HWY_DYNAMIC_DISPATCH(MorphHorizontalKernel)
  (src, src_row_bytes, dst, dst_row_bytes, width, height, radius,
   dilate ? 1 : 0, y0, y1);
  return true;
}

bool MorphVerticalRows(const uint8_t* src, size_t src_row_bytes, uint8_t* dst,
                       size_t dst_row_bytes, int32_t width, int32_t height,
                       int32_t radius, bool dilate, int32_t x_begin,
                       int32_t x_end) {
  if (!Available()) {
    return false;
  }
  // height <= 1 degenerates to the identity along the pass direction.
  if (src == nullptr || dst == nullptr || width <= 0 || height <= 1 ||
      radius <= 0 || radius > (1 << 20) ||
      src_row_bytes < static_cast<size_t>(width) * 4 ||
      dst_row_bytes < static_cast<size_t>(width) * 4 ||
      static_cast<int64_t>(height) + 2 * radius > (1 << 27)) {
    return false;
  }
  const int32_t x0 = std::max<int32_t>(0, x_begin);
  const int32_t x1 = std::min<int32_t>(static_cast<int32_t>(width) * 4, x_end);
  if (x0 >= x1) {
    return true;
  }
  if (radius > height - 1) {
    radius = height - 1;
  }
  HWY_DYNAMIC_DISPATCH(MorphVerticalKernel)
  (src, src_row_bytes, dst, dst_row_bytes, width, height, radius,
   dilate ? 1 : 0, x0, x1);
  return true;
}

bool MipmapBoxLevel(const uint8_t* src, size_t src_row_bytes, uint32_t src_w,
                    uint32_t src_h, uint8_t* dst, size_t dst_row_bytes,
                    uint32_t dst_w, uint32_t dst_h) {
  // Same contract as FillSolidSpans: the caller checked the SWContext accel
  // gate.
  if (!Available()) {
    return false;
  }
  if (src == nullptr || dst == nullptr || src_w == 0 || src_h == 0 ||
      dst_w == 0 || dst_h == 0 ||
      src_row_bytes < static_cast<size_t>(src_w) * 4 ||
      dst_row_bytes < static_cast<size_t>(dst_w) * 4) {
    return false;
  }
  HWY_DYNAMIC_DISPATCH(MipBoxLevelKernel)
  (src, src_row_bytes, src_w, src_h, dst, dst_row_bytes, dst_w, dst_h);
  return true;
}

}  // namespace sw_accel
}  // namespace skity
