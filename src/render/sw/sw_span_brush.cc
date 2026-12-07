// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "src/render/sw/sw_span_brush.hpp"

#include <cmath>

#ifdef SKITY_SW_ACCEL
#include "src/render/sw/accel/sw_accel.hpp"
#endif

#include <skity/effect/color_filter.hpp>
#include <skity/graphic/bitmap.hpp>

#include "src/effect/color_filter_base.hpp"
#include "src/geometry/geometry.hpp"
#include "src/graphic/color_priv.hpp"
#include "src/tracing.hpp"

namespace skity {

namespace {
float RemapFloatTile(float t, TileMode tile_mode) {
  if (tile_mode == TileMode::kClamp) {
    t = std::clamp(t, 0.0f, 1.0f);
  } else if (tile_mode == TileMode::kRepeat) {
    t = glm::fract(t);
  } else if (tile_mode == TileMode::kMirror) {
    float t1 = t - 1;
    float t2 = t1 - 2 * std::floor(t1 * 0.5) - 1;
    t = std::abs(t2);
  }
  return t;
}
}  // namespace

void SWSpanBrush::Brush() {
  SKITY_TRACE_EVENT(SWSpanBrush_Brush);

  auto i_width = static_cast<int32_t>(bitmap_->Width());
  auto i_height = static_cast<int32_t>(bitmap_->Height());

  OnPreBrush();
  for (size_t i = 0; i < spans_size_; i++) {
    Span const& span = p_spans_[i];

    auto x = span.x;
    auto y = span.y;
    auto len = span.len;

    if (y < 0 || y >= i_height) {
      continue;
    }

    if (x >= i_width || x + len < 0) {
      continue;
    }

    if (x < 0) {
      len += x;
      x = 0;
    }

    if (x + len >= i_width) {
      len = i_width - x;
    }

    if (len <= 0) {
      continue;
    }

    BrushH(x, y, len, static_cast<uint8_t>(span.cover & 0xffu));
  }
  OnPostBrush();
}

// Opacity (the paint's global alpha) folds into the color at the color
// level; the span coverage travels untouched to the write, where it
// interpolates the blended result with the destination
// (SWRenderTarget::BlendPixel) - the write-side coverage semantics, for
// SrcOver included (the accelerated SrcOver lanes implement the same
// interpolation; their interior fast path is exact at full coverage). The
// order matters: a color filter sees the opacity-applied color, and only
// the filter's OUTPUT is coverage-faded - a filter that replaces the color
// outright (e.g. Blend(kSrc)) must not restore the opacity the fold
// applied, which is exactly what the write-side interpolation guarantees.
void SWSpanBrush::BrushH(int32_t x, int32_t y, int32_t length,
                         uint8_t coverage) {
  const PMColor opacity =
      ColorSetARGB(global_alpha_, global_alpha_, global_alpha_, global_alpha_);

  if (length == 1 || PureColor()) {
    PMColor color = CalculateColor(x, y);

    if (global_alpha_ != 255) {
      color = PMColorMul(color, opacity);
    }

    if (color_filter_) {
      color = color_filter_->FilterColor(color);
    }
    render_target_.BlendPixelH(x, y, color, length, blend_, coverage);
  } else {
    // Produce the dense color row once, blend it in one call: the
    // per-span heap buffer and the per-span virtual hop are gone.
    if (row_colors_.size() < static_cast<size_t>(length)) {
      row_colors_.resize(static_cast<size_t>(length));
    }

    for (int32_t l = 0; l < length; l++) {
      PMColor color = CalculateColor(x + l, y);
      if (global_alpha_ != 255) {
        color = PMColorMul(color, opacity);
      }

      if (color_filter_) {
        color = color_filter_->FilterColor(color);
      }

      row_colors_[l] = color;
    }

    render_target_.BlendPixelH(x, y, row_colors_.data(), length, blend_,
                               coverage);
  }
}

SolidColorBrush::SolidColorBrush(std::vector<Span> const& spans, Bitmap* bitmap,
                                 ColorFilter* color_filter, BlendMode blend,
                                 Color4f color)
    : SWSpanBrush(spans, bitmap, color_filter, blend, 1.f),
      color_(Color4fToColor(color)) {
  color_ = ColorToPMColor(color_);
}

Color SolidColorBrush::CalculateColor(int32_t, int32_t) {
  SKITY_TRACE_EVENT(SolidColorBrush_CalculateColor);

  return color_;
}

Color GradientColorBrush::CalculateColor(int32_t x, int32_t y) {
  // for unsupport gradient type
  Color4f c = Color4f{};
  Color color = Color4fToColor(c);
  color = ColorToPMColor(color);
  return color;
}

namespace {

Matrix PointsToUnit(const Shader::GradientInfo& info,
                    Shader::GradientType type) {
  if (type == Shader::GradientType::kLinear) {
    Vec2 start = Vec2{(info.point[0])};
    Vec2 stop = Vec2{info.point[1]};
    Vec2 ss = stop - start;
    float length = ss.Length();
    float scale = length > 0 ? 1.0f / length : 0;
    Vec2 unit_ss = ss * scale;
    float sine = -unit_ss.y;
    float cosine = unit_ss.x;

    Matrix rotate;
    rotate.SetScaleX(cosine);
    rotate.SetSkewX(-sine);
    rotate.SetSkewY(sine);
    rotate.SetScaleY(cosine);

    return rotate *                       //
           Matrix::Scale(scale, scale) *  //
           Matrix::Translate(-start.x, -start.y);

  } else if (type == Shader::GradientType::kRadial) {
    float radius = info.radius[0];
    Vec2 center = FromPoint(info.point[0]);
    float scale = radius > 0 ? 1.0f / radius : 0;
    return Matrix::Scale(scale, scale) *
           Matrix::Translate(-center.x, -center.y);
  } else if (type == Shader::GradientType::kSweep) {
    Vec2 center = FromPoint(info.point[0]);
    return Matrix::Translate(-center.x, -center.y);
  }

  return Matrix{};
}

Matrix PointsToUnit(const Point& p0, const Point& p1) {
  Vec2 start = FromPoint(p0);
  Vec2 stop = FromPoint(p1);
  Vec2 ss = stop - start;
  float length = ss.Length();
  float scale = length > 0 ? 1.0f / length : 0;
  Vec2 unit_ss = ss * scale;
  float sine = -unit_ss.y;
  float cosine = unit_ss.x;

  Matrix rotate;
  rotate.SetScaleX(cosine);
  rotate.SetSkewX(-sine);
  rotate.SetSkewY(sine);
  rotate.SetScaleY(cosine);

  return rotate *                       //
         Matrix::Scale(scale, scale) *  //
         Matrix::Translate(-start.x, -start.y);
}

}  // namespace

GradientColorBrush::GradientColorBrush(
    std::vector<Span> const& spans, Bitmap* bitmap, ColorFilter* color_filter,
    BlendMode blend, Shader::GradientInfo info, Shader::GradientType type,
    float global_alpha)
    : SWSpanBrush(spans, bitmap, color_filter, blend, global_alpha),
      info_(std::move(info)),
      type_(type) {}

namespace {

Vec2 inline MapPoint(const Vec2& src, const Matrix& m) {
  return {src.x * m.GetScaleX() + src.y * m.GetSkewX() + m.GetTranslateX(),
          src.x * m.GetSkewY() + src.y * m.GetScaleY() + m.GetTranslateY()};
}

}  // namespace

Color4f GradientColorBrush::LerpColor(float current) {
  if (FloatNearlyZero(current)) {
    current = 0.0f;
  } else if (FloatNearlyZero(current - 1.0f)) {
    current = 1.0f;
  }

  if ((info_.tile_mode == TileMode::kDecal &&
       (current < 0.0 || current >= 1.0))) {
    return Colors::kTransparent;
  }

  current = RemapFloatTile(current, info_.tile_mode);

  int32_t color_count = info_.colors.size();
  int32_t stop_count = info_.color_offsets.size();

  int32_t start_index = 0;
  int32_t end_index = 1;

  float step = 1.f / (color_count - 1);

  if (stop_count > 0 && current <= info_.color_offsets[0]) {
    return info_.colors[0];
  }

  int32_t i = 0;
  float start = 0.f;
  float end = 0.f;

  for (i = 0; i < color_count - 1; i++) {
    if (stop_count > 0) {
      start = info_.color_offsets[i];
      end = info_.color_offsets[i + 1];
    } else {
      start = step * i;
      end = step * (i + 1);
    }

    if (current >= start && current <= end) {
      start_index = i;
      end_index = i + 1;
      break;
    }
  }

  if (i == color_count - 1 && color_count > 0) {
    return info_.colors[color_count - 1];
  }

  float total = end - start;
  float value = current - start;

  float mix_value = 0.5f;
  if (total > 0) {
    mix_value = value / total;
  }

  return info_.colors[start_index] * (1 - mix_value) +
         info_.colors[end_index] * mix_value;
}

class LinearGradientColorBrush : public GradientColorBrush {
 public:
  LinearGradientColorBrush(std::vector<Span> const& spans, Bitmap* bitmap,
                           ColorFilter* color_filter, BlendMode blend,
                           Shader::GradientInfo info, Shader::GradientType type,
                           const Matrix& device_to_local, float global_alpha)
      : GradientColorBrush(spans, bitmap, color_filter, blend, info, type,
                           global_alpha),
        points_to_unit_(PointsToUnit(info_, type_) * device_to_local) {}
  ~LinearGradientColorBrush() override = default;

 protected:
  Color CalculateColor(int32_t x, int32_t y) override {
    SKITY_TRACE_EVENT(LinearGradientColorBrush_CalculateColor);

    Vec2 src{x + 0.5f, y + 0.5f};
    Color4f c = LerpColor(MapPoint(src, points_to_unit_).x);
    Color color = FinalizeColor4f(c);
    return color;
  }

 private:
  Matrix points_to_unit_ = {};
};

class SweepGradientColorBrush : public GradientColorBrush {
 public:
  SweepGradientColorBrush(std::vector<Span> const& spans, Bitmap* bitmap,
                          ColorFilter* color_filter, BlendMode blend,
                          Shader::GradientInfo info, Shader::GradientType type,
                          const Matrix& device_to_local, float global_alpha)
      : GradientColorBrush(spans, bitmap, color_filter, blend, info, type,
                           global_alpha),
        points_to_unit_(PointsToUnit(info_, type_) * device_to_local) {}
  ~SweepGradientColorBrush() override = default;

 protected:
  Color CalculateColor(int32_t x, int32_t y) override {
    SKITY_TRACE_EVENT(SweepGradientColorBrush_CalculateColor);

    Vec2 src{x + 0.5f, y + 0.5f};
    auto mapped = MapPoint(src, points_to_unit_);

    float angle = std::atan2(-mapped.y, -mapped.x);

    auto bias = info_.radius[0];
    auto scale = info_.radius[1];

    constexpr static float k1Over2Pi = 0.1591549430918;
    float t = (angle * k1Over2Pi + 0.5 + bias) * scale;
    Color4f c = LerpColor(t);
    Color color = FinalizeColor4f(c);
    return color;
  }

 private:
  Matrix points_to_unit_ = {};
};

class RadialGradientColorBrush : public GradientColorBrush {
 public:
  RadialGradientColorBrush(std::vector<Span> const& spans, Bitmap* bitmap,
                           ColorFilter* color_filter, BlendMode blend,
                           Shader::GradientInfo info, Shader::GradientType type,
                           const Matrix& device_to_local, float global_alpha)
      : GradientColorBrush(spans, bitmap, color_filter, blend, info, type,
                           global_alpha),
        points_to_unit_(PointsToUnit(info_, type_) * device_to_local) {}
  ~RadialGradientColorBrush() override = default;

 protected:
  Color CalculateColor(int32_t x, int32_t y) override {
    SKITY_TRACE_EVENT(RadialGradientColorBrush_CalculateColor);

    Vec2 src{x + 0.5f, y + 0.5f};
    Color4f c = LerpColor(MapPoint(src, points_to_unit_).Length());
    Color color = FinalizeColor4f(c);
    return color;
  }

 private:
  Matrix points_to_unit_ = {};
};

class ConicalGradientColorBrush : public GradientColorBrush {
 public:
  ConicalGradientColorBrush(std::vector<Span> const& spans, Bitmap* bitmap,
                            ColorFilter* color_filter, BlendMode blend,
                            Shader::GradientInfo info,
                            Shader::GradientType type,
                            const Matrix& device_to_local, float global_alpha)
      : GradientColorBrush(spans, bitmap, color_filter, blend, info, type,
                           global_alpha),
        device_to_local_(device_to_local),
        points_to_unit_(PointsToUnit(info_, type_)) {}
  ~ConicalGradientColorBrush() override = default;

 protected:
  Color CalculateColor(int32_t x, int32_t y) override {
    SKITY_TRACE_EVENT(ConicalGradientColorBrush_CalculateColor);

    Color4f c = CalculateConical(x, y);
    Color color = FinalizeColor4f(c);
    return color;
  }

  void OnPreBrush() override {
    SKITY_TRACE_EVENT(ConicalGradientColorBrush_OnPreBrush);

    c0_ = info_.point[0];
    c1_ = info_.point[1];
    r0_ = info_.radius[0];
    r1_ = info_.radius[1];
    delta_center_ = (c1_ - c0_).Length();
    delta_radius_ = std::abs(r1_ - r0_);

    if (r0_ < 0 || r1_ < 0) {
      return;
    }

    radial_ = delta_center_ < kNearlyZero;
    strip_ = delta_radius_ < kNearlyZero;

    if (radial_) {
      if (!strip_) {
        scale_ = 1.0 / delta_radius_;
        scale_sign_ = delta_radius_ < 0 ? -1.f : 1.f;
        bias_ = r0_ / delta_radius_;
      }
    } else if (strip_) {
      c0c1_transform_ = PointsToUnit(c0_, c1_);
    } else {
      swap_01_ = r1_ < kNearlyZero;
      if (swap_01_) {
        std::swap(c0_, c1_);
        std::swap(r0_, r1_);
      }
      f_ = r0_ / (r0_ - r1_);
      cf_ = c0_ * (1.f - f_) + c1_ * f_;
      r1_ = r1_ / (c1_ - cf_).Length();
      r1_square_ = r1_ * r1_;

      cfc1_tranform_ = PointsToUnit(cf_, c1_);
    }
  }
  void OnPostBrush() override {}

 private:
  Color4f CalculateConical(int32_t x, int32_t y) {
    if (r0_ < 0 || r1_ < 0) {
      return Colors::kTransparent;
    }

    float t = 0;
    Vec2 p{x + 0.5f, y + 0.5f};
    p = MapPoint(p, device_to_local_);
    if (radial_) {
      // degenerate case 1: codes from shader
      if (strip_) {
        return Colors::kTransparent;
      }
      Vec2 pt = (p - FromPoint(c0_)) * scale_;
      t = pt.Length() * scale_sign_ - bias_;
    } else if (strip_) {
      // degenerate case 2: codes from shader
      float r = r0_ / delta_center_;
      float r_2 = r * r;

      p = MapPoint(p, c0c1_transform_);
      t = r_2 - p.y * p.y;
      if (t < 0.0) {
        return Colors::kTransparent;
      }
      t = p.x + sqrt(t);
    } else {
      // general case: codes from https://skia.org/docs/dev/design/conical/
      p = MapPoint(p, cfc1_tranform_);

      float xt = -1.f;
      if (std::abs(r1_ - 1.f) < kNearlyZero) {
        xt = (p.x * p.x + p.y * p.y) / 2;
      } else if (r1_ > 1.f) {
        float m = r1_square_ - 1.f;
        float delta = m * p.y * p.y + r1_square_ * p.x * p.x;
        xt = (std::sqrt(delta) - p.x) / m;
      } else {
        float m = r1_square_ - 1.f;
        float delta = m * p.y * p.y + r1_square_ * p.x * p.x;
        if (delta > 0) {
          float xt1 = (std::sqrt(delta) - p.x) / m;
          float xt2 = (-std::sqrt(delta) - p.x) / m;
          xt = 1.f - f_ < 0 ? std::min(xt1, xt2) : std::max(xt1, xt2);
        }
      }

      if (xt < 0) {
        return Colors::kTransparent;
      }

      t = f_ + (1.f - f_) * xt;
      if (swap_01_) {
        t = 1.0 - t;
      }
    }

    return LerpColor(t);
  }

 private:
  Matrix device_to_local_ = {};
  Matrix points_to_unit_ = {};
  // All filed names are from https://skia.org/docs/dev/design/conical/
  Point c0_ = {};
  Point c1_ = {};
  float r0_ = {};
  float r1_ = {};
  float r1_square_ = {};
  float delta_center_ = {};
  float delta_radius_ = {};
  bool radial_ = {};
  bool strip_ = {};
  float scale_ = {};
  float scale_sign_ = {};
  float bias_ = {};
  Matrix c0c1_transform_ = {};
  bool swap_01_ = {};
  float f_ = {};
  Point cf_ = {};
  Matrix cfc1_tranform_ = {};
};

#ifdef SKITY_SW_ACCEL
// Gradient fill through the SIMD accelerator: precomputes the stop table in
// OnPreBrush and hands the whole span list to sw_accel::FillGradientSpans in
// one pass, for every blend mode (kSrc/kSrcOver fused, the rest staged).
// The LUT fetch matches the scalar chain within about 2 per channel, so the
// accepted configurations are the ones that tolerate that headroom;
// everything else (unpremul or non-RGBA surfaces, color filters, negative
// radii or fully degenerate gradients) keeps the legacy path. Sweep and
// conical gradients join linear/radial: sweep evaluates Highway's vector
// Atan2, conical runs the Skia design-doc quadratic through the same LUT.
class AcceleratedGradientColorBrush : public GradientColorBrush {
 public:
  AcceleratedGradientColorBrush(std::vector<Span> const& spans, Bitmap* bitmap,
                                ColorFilter* color_filter, BlendMode blend,
                                Shader::GradientInfo info,
                                Shader::GradientType type,
                                const Matrix& device_to_local,
                                float global_alpha)
      : GradientColorBrush(spans, bitmap, color_filter, blend, info, type,
                           global_alpha),
        device_to_local_(device_to_local),
        global_alpha(global_alpha) {
    // The scalar twin that renders when the accelerator is disabled, trips
    // its Validate fuse, or rejects this configuration at draw time. This
    // factory only creates the accelerated brush for the four supported
    // gradient types, so the fallback is always the matching real legacy
    // brush - never the transparent unsupported-type base.
    switch (type) {
      case Shader::GradientType::kRadial:
        fallback_ = std::make_unique<RadialGradientColorBrush>(
            spans, bitmap, color_filter, blend, info, type, device_to_local,
            global_alpha);
        break;
      case Shader::GradientType::kSweep:
        fallback_ = std::make_unique<SweepGradientColorBrush>(
            spans, bitmap, color_filter, blend, info, type, device_to_local,
            global_alpha);
        break;
      case Shader::GradientType::kConical:
        fallback_ = std::make_unique<ConicalGradientColorBrush>(
            spans, bitmap, color_filter, blend, info, type, device_to_local,
            global_alpha);
        break;
      default:
        fallback_ = std::make_unique<LinearGradientColorBrush>(
            spans, bitmap, color_filter, blend, info, type, device_to_local,
            global_alpha);
        break;
    }
  }

  ~AcceleratedGradientColorBrush() override = default;

  void Brush() override {
    // Brush() runs before the base class would call OnPreBrush(), so the
    // params (including the LUT build) are constructed here, once, lazily -
    // and only when the accelerator would actually run, so the legacy
    // fallback arm never pays for them.
    if (!params_built_ && GetContext()->AccelEnabled() &&
        sw_accel::Available()) {
      params_built_ = true;
      use_accel_ = BuildParams();
    }
    if (use_accel_) {
      Bitmap* bitmap = CurrentBitmap();
      const bool bgra = bitmap->GetColorType() == ColorType::kBGRA;
      if (sw_accel::FillGradientSpans(
              params_, GetBlendMode(), bitmap->GetPixelAddr(),
              bitmap->RowBytes(), static_cast<int32_t>(bitmap->Width()),
              static_cast<int32_t>(bitmap->Height()), GetSpans(), GetSpanSize(),
              bgra)) {
        return;
      }
      // Disabled or unavailable at draw time; nothing has been written yet.
    }
    fallback_->Brush();
  }

 private:
  bool BuildParams() {
    return BuildGradientDrawParams(
        info_, type_, device_to_local_, global_alpha, GetColorFilter(),
        CurrentBitmap()->GetColorType() == ColorType::kBGRA,
        /*own_lut=*/false, &params_, &seg_start_, &seg_end_, &filtered_lut_);
  }

  Matrix device_to_local_ = {};
  float global_alpha = 1.f;
  sw_accel::GradientParams params_ = {};
  std::vector<float> seg_start_;
  std::vector<float> seg_end_;
  std::vector<uint32_t> filtered_lut_;
  std::unique_ptr<SWSpanBrush> fallback_;
  bool params_built_ = false;
  bool use_accel_ = false;
};
#endif

#ifdef SKITY_SW_ACCEL
namespace {

// Stage walk over one ColorFilter: Blend stages ride the SolidRun* kernels
// through ApplyColorFilterRow, Matrix / SRGBGamma stages ride their SIMD
// row kernels, Compose walks its flattened inner-first stage list, and
// anything unrecognized keeps the scalar FilterColor loop. Every stage
// boundary reproduces the scalar chain's intermediate premul quantization,
// so all arms are bit-exact with ColorFilter::FilterColor.
void ApplyColorFilterStages(uint32_t* pixels_mem, size_t count,
                            const ColorFilter* filter, bool dst_bgra) {
  const ColorFilterBase* base = As_CFB(filter);
  switch (base->GetType()) {
    case ColorFilterType::kBlend: {
      auto* blend_cf = static_cast<const BlendColorFilter*>(base);
      sw_accel::ColorFilterParams params;
      params.kind = sw_accel::ColorFilterKind::kBlend;
      params.blend_color_pm = blend_cf->GetPMColor();
      params.blend_mode = blend_cf->GetBlendMode();
      sw_accel::ApplyColorFilterRow(pixels_mem, count, params, dst_bgra);
      return;
    }
    case ColorFilterType::kMatrix:
      if (sw_accel::ApplyMatrixColorFilterRow(
              pixels_mem, count,
              static_cast<const MatrixColorFilter*>(base)->GetMatrixI16(),
              dst_bgra)) {
        return;
      }
      break;
    case ColorFilterType::kLinearToSRGBGamma:
    case ColorFilterType::kSRGBToLinearGamma:
      if (sw_accel::ApplyGammaColorFilterRow(
              pixels_mem, count,
              static_cast<const SRGBGammaColorFilter*>(base)->GetTable(),
              dst_bgra)) {
        return;
      }
      break;
    case ColorFilterType::kCompose:
      for (const ColorFilter* stage :
           static_cast<const ComposeColorFilter*>(base)->GetFilters()) {
        ApplyColorFilterStages(pixels_mem, count, stage, dst_bgra);
      }
      return;
    default:
      break;
  }
  for (size_t i = 0; i < count; i++) {
    const uint32_t word = pixels_mem[i];
    const PMColor src = dst_bgra ? word : PMColorSwapRB(word);
    const PMColor out = filter->FilterColor(src);
    pixels_mem[i] = dst_bgra ? out : PMColorSwapRB(out);
  }
}

// The callback contract works on destination-order memory words;
// FilterColor itself works in the PMColor convention, so the conversions
// depend on the surface layout (identity for kBGRA).
void ApplyColorFilterRowCallbackRGBA(uint32_t* pixels_mem, size_t count,
                                     const void* ctx) {
  ApplyColorFilterStages(pixels_mem, count,
                         static_cast<const ColorFilter*>(ctx), false);
}

void ApplyColorFilterRowCallbackBGRA(uint32_t* pixels_mem, size_t count,
                                     const void* ctx) {
  ApplyColorFilterStages(pixels_mem, count,
                         static_cast<const ColorFilter*>(ctx), true);
}

}  // namespace
#endif

#ifdef SKITY_SW_ACCEL
bool BuildGradientDrawParams(Shader::GradientInfo const& info,
                             Shader::GradientType type,
                             Matrix const& device_to_local, float global_alpha,
                             ColorFilter* color_filter, bool dst_bgra,
                             bool own_lut, sw_accel::GradientParams* params,
                             std::vector<float>* seg_start,
                             std::vector<float>* seg_end,
                             std::vector<uint32_t>* lut_store) {
  sw_accel::GradientParams& p = *params;
  p = {};
  p.lut_bgra = dst_bgra ? 1 : 0;
  const auto& offsets = info.color_offsets;
  const int32_t count = static_cast<int32_t>(info.colors.size());
  // A short offsets table would read out of bounds below (the legacy scan
  // has the same assumption); keep such gradients on the scalar path.
  if (count < 2 || (!offsets.empty() && offsets.size() < info.colors.size())) {
    return false;
  }
  const Matrix m = PointsToUnit(info, type) * device_to_local;
  // Sweep bias/scale ride GradientInfo::radius (MakeSweepFull: bias = -t0,
  // scale = 1/(t1 - t0)).
  p.type = type == Shader::GradientType::kSweep    ? 2
           : type == Shader::GradientType::kRadial ? 1
                                                   : 0;
  p.sweep_bias = info.radius[0];
  p.sweep_scale = info.radius[1];
  p.m00 = m.GetScaleX();
  p.m01 = m.GetSkewX();
  p.m02 = m.GetTranslateX();
  p.m10 = m.GetSkewY();
  p.m11 = m.GetScaleY();
  p.m12 = m.GetTranslateY();
  const float values[6] = {p.m00, p.m01, p.m02, p.m10, p.m11, p.m12};
  for (float v : values) {
    // Degenerate transforms make t non-finite.
    if (!std::isfinite(v)) {
      return false;
    }
  }
  if (type == Shader::GradientType::kConical) {
    // Classify exactly like ConicalGradientColorBrush::OnPreBrush (same
    // float expression order - the kernel mirrors these scalars).
    Point c0 = info.point[0];
    Point c1 = info.point[1];
    float r0 = info.radius[0];
    float r1 = info.radius[1];
    if (r0 < 0 || r1 < 0) {
      // The scalar brush paints these fully transparent; keep it there.
      return false;
    }
    const float delta_center = (c1 - c0).Length();
    const float delta_radius = std::abs(r1 - r0);
    constexpr float kNearlyZero = 1.0f / (1 << 12);
    auto fill_case_matrix = [&](const Point& a, const Point& b) {
      const Matrix case_m = PointsToUnit(a, b);
      p.n00 = case_m.GetScaleX();
      p.n01 = case_m.GetSkewX();
      p.n02 = case_m.GetTranslateX();
      p.n10 = case_m.GetSkewY();
      p.n11 = case_m.GetScaleY();
      p.n12 = case_m.GetTranslateY();
    };
    if (delta_center < kNearlyZero) {
      if (delta_radius < kNearlyZero) {
        // Concentric equal radii: the scalar paints transparent; keep it.
        return false;
      }
      p.type = 4;
      p.conical_scale = 1.0 / delta_radius;
      p.conical_sign = delta_radius < 0 ? -1.f : 1.f;
      p.conical_bias = r0 / delta_radius;
      p.conical_c0x = c0.x;
      p.conical_c0y = c0.y;
    } else if (delta_radius < kNearlyZero) {
      p.type = 5;
      fill_case_matrix(c0, c1);
      const float r = r0 / delta_center;
      p.conical_r2 = r * r;
    } else {
      p.type = 3;
      const bool swap01 = r1 < kNearlyZero;
      if (swap01) {
        std::swap(c0, c1);
        std::swap(r0, r1);
      }
      const float f = r0 / (r0 - r1);
      const Point cf = c0 * (1.f - f) + c1 * f;
      const float r1n = r1 / (c1 - cf).Length();
      p.conical_f = f;
      p.conical_r1sq = r1n * r1n;
      p.conical_r1_kind =
          std::abs(r1n - 1.f) < kNearlyZero ? 0 : (r1n > 1.f ? 1 : 2);
      p.conical_swap01 = swap01 ? 1 : 0;
      fill_case_matrix(cf, c1);
    }
    const float case_values[6] = {p.n00, p.n01, p.n02, p.n10, p.n11, p.n12};
    const float scalar_values[5] = {p.conical_f, p.conical_r1sq,
                                    p.conical_scale, p.conical_bias,
                                    p.conical_r2};
    for (float v : case_values) {
      if (!std::isfinite(v)) {
        return false;
      }
    }
    for (float v : scalar_values) {
      if (!std::isfinite(v)) {
        return false;
      }
    }
  }
  p.tile_mode = static_cast<int32_t>(info.tile_mode);
  // Paint alpha (the GPU's gradient_info.global_alpha uniform): folded
  // color-level by the kernels, never baked into the LUT (the cache is
  // keyed on the stop table only).
  p.global_alpha = static_cast<uint8_t>(255 * global_alpha);
  p.use_offsets = !offsets.empty();
  p.premul_stops = info.gradientFlags != 0;
  if (p.use_offsets) {
    p.first_offset = offsets.front();
  }
  p.color_count = count;
  // Segment table with the legacy values: declared offsets, or the uniform
  // step grid (LerpColor computes step * i with the same float ops).
  const float step = 1.f / (count - 1);
  seg_start->resize(static_cast<size_t>(count) - 1);
  seg_end->resize(static_cast<size_t>(count) - 1);
  for (int32_t i = 0; i < count - 1; i++) {
    if (p.use_offsets) {
      (*seg_start)[i] = offsets[i];
      (*seg_end)[i] = offsets[i + 1];
    } else {
      (*seg_start)[i] = step * i;
      (*seg_end)[i] = step * (i + 1);
    }
  }
  p.seg_start = seg_start->data();
  p.seg_end = seg_end->data();
  p.colors = &info.colors.front().e[0];
  // Fetch the baked stop chain from the per-thread LUT cache (keyed on
  // the stop table only - animated transforms reuse one entry). When a
  // ColorFilter is attached, fold global_alpha and the filter into a
  // draw-local 512-entry LUT (preserving BrushH's opacity -> filter order
  // without polluting the shared cache). Out-of-domain pixels (kDecal /
  // conical invalid) bypass the LUT and emit transparent 0, so a filter that
  // maps 0 to a non-zero color stays on the scalar fallback there.
  ColorFilter* cf = color_filter;
  if (cf != nullptr && (info.tile_mode == TileMode::kDecal ||
                        type == Shader::GradientType::kConical)) {
    if (cf->FilterColor(0) != 0) {
      return false;
    }
  }
  const uint32_t* base_lut = sw_accel::AcquireGradientLUT(p);
  if (base_lut == nullptr) {
    return false;
  }
  if (cf != nullptr) {
    // FilterColor works in the PMColor convention; the draw-local LUT
    // lands back in the destination's word order. The filter pass runs as
    // one bulk row through the SIMD stage walk when the accelerator is up
    // (bit-exact with the per-entry loop kept as the fallback).
    const bool bgra = p.lut_bgra != 0;
    const uint8_t ga = p.global_alpha;
    const PMColor opacity = ColorSetARGB(ga, ga, ga, ga);
    lut_store->resize(512);
    for (int32_t i = 0; i < 512; i++) {
      PMColor c = bgra ? base_lut[i] : PMColorSwapRB(base_lut[i]);
      if (ga != 255) {
        c = PMColorMul(c, opacity);
      }
      (*lut_store)[i] = c;
    }
#ifdef SKITY_SW_ACCEL
    if (sw_accel::Available()) {
      ApplyColorFilterStages(lut_store->data(), 512, cf, /*dst_bgra=*/true);
    } else {
#endif
      for (int32_t i = 0; i < 512; i++) {
        (*lut_store)[i] = cf->FilterColor((*lut_store)[i]);
      }
#ifdef SKITY_SW_ACCEL
    }
#endif
    if (!bgra) {
      for (int32_t i = 0; i < 512; i++) {
        (*lut_store)[i] = PMColorSwapRB((*lut_store)[i]);
      }
    }
    p.lut = lut_store->data();
    p.global_alpha = 255;
  } else if (own_lut) {
    // Deferred glyph plans copy the cached table: the per-thread slot may be
    // evicted before the task blends. The paint alpha keeps folding in the
    // kernels, exactly like the span path.
    lut_store->resize(512);
    memcpy(lut_store->data(), base_lut, 512 * sizeof(uint32_t));
    p.lut = lut_store->data();
  } else {
    p.lut = base_lut;
  }
  p.lut_entries = 512;
  return true;
}
#endif

std::unique_ptr<GradientColorBrush> GradientColorBrush::MakeGradientColorBrush(
    std::vector<Span> const& spans, Bitmap* bitmap, ColorFilter* color_filter,
    BlendMode blend, Shader::GradientInfo info, Shader::GradientType type,
    const Matrix& device_to_local, float global_alpha) {
#ifdef SKITY_SW_ACCEL
  if (sw_accel::SupportsGradientMode(blend) &&
      (type == Shader::GradientType::kLinear ||
       type == Shader::GradientType::kRadial ||
       type == Shader::GradientType::kSweep ||
       type == Shader::GradientType::kConical) &&
      info.colors.size() >= 2 && SWRenderTarget::IsWritable(bitmap) &&
      bitmap->GetAlphaType() == AlphaType::kPremul_AlphaType &&
      (bitmap->GetColorType() == ColorType::kRGBA ||
       bitmap->GetColorType() == ColorType::kBGRA)) {
    return std::make_unique<AcceleratedGradientColorBrush>(
        spans, bitmap, color_filter, blend, info, type, device_to_local,
        global_alpha);
  }
#endif
  switch (type) {
    case Shader::GradientType::kLinear:
      return std::make_unique<LinearGradientColorBrush>(
          spans, bitmap, color_filter, blend, info, type, device_to_local,
          global_alpha);
    case Shader::GradientType::kRadial:
      return std::make_unique<RadialGradientColorBrush>(
          spans, bitmap, color_filter, blend, info, type, device_to_local,
          global_alpha);
    case Shader::GradientType::kConical:
      return std::make_unique<ConicalGradientColorBrush>(
          spans, bitmap, color_filter, blend, info, type, device_to_local,
          global_alpha);
    case Shader::GradientType::kSweep:
      return std::make_unique<SweepGradientColorBrush>(
          spans, bitmap, color_filter, blend, info, type, device_to_local,
          global_alpha);
    default:
      return std::make_unique<GradientColorBrush>(
          spans, bitmap, color_filter, blend, info, type, global_alpha);
  }
}

PixmapBrush::PixmapBrush(std::vector<Span> const& spans, Bitmap* bitmap,
                         ColorFilter* color_filter, BlendMode blend,
                         float global_alpha, std::shared_ptr<Pixmap> pixmap,
                         const Matrix& points_to_unit,
                         const SamplingOptions& sampling, TileMode x_tile_mode,
                         TileMode y_tile_mode,
                         const std::shared_ptr<const ColorSpace>& target_space,
                         std::shared_ptr<Pixmap> mip_second_level,
                         float mip_fraction)
    : SWSpanBrush(spans, bitmap, color_filter, blend, global_alpha),
      texture_(new Bitmap(std::move(pixmap))),
      points_to_unit_(points_to_unit),
      x_tile_mode_(x_tile_mode),
      y_tile_mode_(y_tile_mode),
      bitmap_sampler_(*texture_.get(), sampling, x_tile_mode, y_tile_mode,
                      target_space),
      texture_mip2_(mip_second_level
                        ? std::make_unique<Bitmap>(std::move(mip_second_level))
                        : nullptr),
      mip_fraction_(mip_fraction),
      sampler_mip2_(texture_mip2_ ? std::make_unique<BitmapSampler>(
                                        *texture_mip2_.get(), sampling,
                                        x_tile_mode, y_tile_mode, target_space)
                                  : nullptr) {
#ifdef SKITY_SW_ACCEL
  // The mipmap level pick is transparent below this point: texture_ already
  // wraps the chosen level, so the params carry its texels and dims (the uv
  // matrix is level-independent), and a trilinear pair rides the fetch
  // kernel's two-level blend - bit-exact with CalculateColor's tail, which
  // stays as the scalar fallback.
  accel_ok_ = BuildImageDrawParams(
      texture_.get(), points_to_unit, sampling, x_tile_mode, y_tile_mode,
      global_alpha, color_filter, bitmap, target_space, &accel_params_,
      texture_mip2_.get(), mip_fraction_);
#endif
}

#ifdef SKITY_SW_ACCEL
bool BuildImageDrawParams(Bitmap* texture, Matrix const& points_to_unit,
                          SamplingOptions const& sampling, TileMode x_tile,
                          TileMode y_tile, float global_alpha,
                          ColorFilter* color_filter, Bitmap* bitmap,
                          std::shared_ptr<const ColorSpace> const& target_space,
                          sw_accel::ImageParams* params, Bitmap* mip_second,
                          float mip_fraction) {
  // Accelerated configurations: kRGBA/kBGRA textures with optional
  // color-space conversion (the kernels run the folded stages on the
  // sampled floats before the quantization), nearest/linear filtering,
  // every blend mode, optional color filter, a finite transform and a
  // texture whose byte offsets fit the kernel's u32 math. Cubic sampling,
  // exotic texture formats and degenerate textures keep the scalar sampler
  // path.
  const BitmapSampler sampler(*texture, sampling, x_tile, y_tile, target_space);
  const bool offsets_fit =
      texture->RowBytes() >= static_cast<size_t>(texture->Width()) * 4 &&
      texture->RowBytes() * texture->Height() <= 0xffffffffull;
  // The trilinear pair's second level must fit the same u32 offset math.
  const bool mip2_offsets_fit =
      mip_second == nullptr ||
      (mip_second->RowBytes() >= static_cast<size_t>(mip_second->Width()) * 4 &&
       mip_second->RowBytes() * mip_second->Height() <= 0xffffffffull);
  const float matrix[6] = {
      points_to_unit.GetScaleX(),     points_to_unit.GetSkewX(),
      points_to_unit.GetTranslateX(), points_to_unit.GetSkewY(),
      points_to_unit.GetScaleY(),     points_to_unit.GetTranslateY()};
  bool finite = true;
  for (float entry : matrix) {
    finite = finite && std::isfinite(entry);
  }
  // The destination surface must be premul RGBA or BGRA: the kernels blend
  // and store raw memory words, and a texture whose channel order differs
  // from the destination's swaps R/B during the fetch. Unpremul targets keep
  // the scalar path (same gate as the gradient brush).
  const bool ok = texture->Width() >= 1 && texture->Height() >= 1 &&
                  offsets_fit && mip2_offsets_fit && finite &&
                  !sampling.UseCubic() && SWRenderTarget::IsWritable(bitmap) &&
                  (texture->GetColorType() == ColorType::kRGBA ||
                   texture->GetColorType() == ColorType::kBGRA) &&
                  (bitmap->GetColorType() == ColorType::kRGBA ||
                   bitmap->GetColorType() == ColorType::kBGRA) &&
                  bitmap->GetAlphaType() == AlphaType::kPremul_AlphaType;
  if (!ok) {
    return false;
  }
  sw_accel::ImageParams& p = *params;
  p = {};
  const ColorTransformSteps& steps = sampler.GetColorTransformSteps();
  p.transform.decode = steps.decode;
  if (steps.decode) {
    memcpy(p.transform.decode_fn, steps.decode_fn, sizeof(float) * 7);
  }
  p.transform.gamut = steps.gamut;
  if (steps.gamut) {
    memcpy(p.transform.gamut_matrix, steps.gamut_matrix, sizeof(float) * 9);
  }
  p.transform.encode = steps.encode;
  if (steps.encode) {
    memcpy(p.transform.encode_fn, steps.encode_fn, sizeof(float) * 7);
  }
  p.texels = texture->GetPixelAddr();
  p.tex_row_bytes = texture->RowBytes();
  p.tex_width = static_cast<int32_t>(texture->Width());
  p.tex_height = static_cast<int32_t>(texture->Height());
  if (mip_second != nullptr) {
    p.texels_mip2 = mip_second->GetPixelAddr();
    p.tex_mip2_row_bytes = mip_second->RowBytes();
    p.tex_mip2_width = static_cast<int32_t>(mip_second->Width());
    p.tex_mip2_height = static_cast<int32_t>(mip_second->Height());
    // CalculateColor's quantization: (fraction * 255 + 0.5), clamped.
    p.mip_weight = static_cast<uint8_t>(std::min<uint32_t>(
        255u, static_cast<uint32_t>(mip_fraction * 255.f + 0.5f)));
  }
  p.m00 = matrix[0];
  p.m01 = matrix[1];
  p.m02 = matrix[2];
  p.m10 = matrix[3];
  p.m11 = matrix[4];
  p.m12 = matrix[5];
  p.x_tile_mode = static_cast<int32_t>(x_tile);
  p.y_tile_mode = static_cast<int32_t>(y_tile);
  p.bilinear = sampling.filter == FilterMode::kLinear;
  p.tex_bgra = texture->GetColorType() == ColorType::kBGRA ? 1 : 0;
  p.dst_bgra = bitmap->GetColorType() == ColorType::kBGRA ? 1 : 0;
  // Premul-fold only for kUnpremul textures, exactly like the scalar
  // brush's CalculateColor (ColorToPMColor on the unpremul sample): a
  // kOpaque label means the texels are taken as premul already - CBDT
  // emoji bitmaps ride this branch.
  p.src_premul = texture->GetAlphaType() != AlphaType::kUnpremul_AlphaType;
  p.global_alpha = static_cast<uint8_t>(255 * global_alpha);
  p.color_filter = {};
  if (color_filter != nullptr) {
    auto* base = As_CFB(color_filter);
    if (base->GetType() == ColorFilterType::kBlend) {
      auto* blend_cf = static_cast<BlendColorFilter*>(base);
      p.color_filter.kind = sw_accel::ColorFilterKind::kBlend;
      p.color_filter.blend_color_pm = blend_cf->GetPMColor();
      p.color_filter.blend_mode = blend_cf->GetBlendMode();
    } else {
      // Matrix / SRGBGamma / Compose: the callback is the stage walk above,
      // which runs their SIMD row kernels bit-exactly with FilterColor and
      // keeps the scalar chain as its own fallback.
      p.color_filter.kind = sw_accel::ColorFilterKind::kCallback;
      p.color_filter.callback = p.dst_bgra != 0
                                    ? &ApplyColorFilterRowCallbackBGRA
                                    : &ApplyColorFilterRowCallbackRGBA;
      p.color_filter.callback_ctx = color_filter;
    }
  }
  return true;
}
#endif

Color PixmapBrush::CalculateColor(int32_t x, int32_t y) {
  SKITY_TRACE_EVENT(PixmapBrush_CalculateColor);

  auto uv = MapPoint(Vec2{x + 0.5f, y + 0.5f}, points_to_unit_);
  Color color = bitmap_sampler_.GetColor(uv);
  if (texture_->GetAlphaType() == kUnpremul_AlphaType) {
    color = ColorToPMColor(color);
  }
  if (sampler_mip2_) {
    // Trilinear tail: blend the second level's color in the premul domain
    // with PMColorWeightedSum's joint rounding - the same convention the
    // write-side coverage chain applies. (Mip chains only build for
    // premul-family textures, so both colors are already premul here.)
    Color second = sampler_mip2_->GetColor(uv);
    if (texture_mip2_->GetAlphaType() == kUnpremul_AlphaType) {
      second = ColorToPMColor(second);
    }
    auto weight = static_cast<uint32_t>(mip_fraction_ * 255.f + 0.5f);
    weight = std::min<uint32_t>(weight, 255u);
    color = PMColorWeightedSum(color, 255u - weight, second, weight);
  }

  return color;
}

void PixmapBrush::Brush() {
#ifdef SKITY_SW_ACCEL
  // The whole span list goes through the SIMD fetch + blend kernels in one
  // pass when the draw matches the accelerated configurations built by the
  // constructor; the kernel reproduces the scalar chain bit-exactly.
  if (accel_ok_ && GetContext()->AccelEnabled() && sw_accel::Available()) {
    Bitmap* bitmap = CurrentBitmap();
    if (sw_accel::FillImageSpans(accel_params_, GetBlendMode(),
                                 bitmap->GetPixelAddr(), bitmap->RowBytes(),
                                 static_cast<int32_t>(bitmap->Width()),
                                 static_cast<int32_t>(bitmap->Height()),
                                 GetSpans(), GetSpanSize())) {
      return;
    }
    // Disabled or unavailable at draw time; nothing has been written yet.
  }
#endif
  SWSpanBrush::Brush();
}

}  // namespace skity
