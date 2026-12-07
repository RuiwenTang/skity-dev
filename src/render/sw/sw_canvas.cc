// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "src/render/sw/sw_canvas.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <skity/effect/mask_filter.hpp>
#include <skity/effect/path_effect.hpp>
#include <skity/geometry/stroke.hpp>
#include <skity/graphic/bitmap.hpp>
#include <skity/text/font.hpp>
#include <skity/text/text_blob.hpp>
#include <skity/text/text_run.hpp>

#ifdef SKITY_SW_ACCEL
#include "src/render/sw/accel/sw_accel.hpp"
#endif
#include "src/base/fixed_types.hpp"
#include "src/effect/color_filter_base.hpp"
#include "src/effect/gradient_fallback.hpp"
#include "src/effect/image_filter_base.hpp"
#include "src/effect/mask_filter_priv.hpp"
#include "src/effect/pixmap_shader.hpp"
#include "src/graphic/color_priv.hpp"
#include "src/graphic/color_transform.hpp"
#include "src/render/paint_order.hpp"
#include "src/render/sw/sw_glyph_atlas.hpp"
#include "src/render/sw/sw_mipmap_chain.hpp"
#include "src/render/sw/sw_raster.hpp"
#include "src/render/sw/sw_span_brush.hpp"
#include "src/render/sw/sw_stack_blur.hpp"
#include "src/render/sw/sw_thread_pool.hpp"
#include "src/render/text/glyph_position.hpp"
#include "src/text/scaler_context_cache.hpp"
#include "src/tracing.hpp"

namespace skity {

#ifdef SKITY_SW_ACCEL
// Definition of the opaque glyph shader plan declared in sw_canvas.hpp: the
// frozen gradient / image accelerator params for one glyph-mask run plus
// every object their raw pointers reach. All storage is plan-owned - the
// segment tables and the 512-entry LUT are copies (never the per-thread
// gradient cache), the stop table moves in from the build-time descriptor,
// and the pixmap / color filter shared_ptrs keep the texture bytes and the
// callback context alive - so deferred band-parallel tasks can blend long
// after the drawing thread moved on.
struct GlyphShaderPlan {
  bool is_gradient = false;
  sw_accel::GradientParams grad{};
  sw_accel::ImageParams img{};
  Shader::GradientInfo info{};
  std::vector<float> seg_start;
  std::vector<float> seg_end;
  std::vector<uint32_t> lut;
  std::shared_ptr<Pixmap> pixmap;
  // Trilinear second level (null otherwise), pinned like pixmap so the
  // params outlive a cache eviction.
  std::shared_ptr<Pixmap> pixmap_mip2;
  std::shared_ptr<ColorFilter> color_filter;
};
#endif

namespace {
// Deferred-blend batch watermark: a capture beyond this flushes early so a
// long replay cannot pile up unbounded span memory between flush points.
constexpr size_t kMaxPendingTaskBytes = 1u << 22;  // 4 MiB

constexpr ColorType ToColorType(BitmapFormat bitmap_format) {
  switch (bitmap_format) {
    case BitmapFormat::kBGRA8:
      return ColorType::kBGRA;
    case BitmapFormat::kRGBA8:
      return ColorType::kRGBA;
    case BitmapFormat::kGray8:
      return ColorType::kA8;
    case BitmapFormat::kUnknown:
      return ColorType::kUnknown;
  }
}

// A blend filter color recorded in a declared space resolves into the
// target (bitmap) space at draw time, mirroring the GPU uniform
// resolution; the CPU filter otherwise quantizes the declared bytes as
// sRGB (it has no target context at construction time).
std::shared_ptr<ColorFilter> ResolveColorFilterForTarget(
    const std::shared_ptr<ColorFilter>& filter,
    const std::shared_ptr<const ColorSpace>& target_space) {
  if (!filter) {
    return {};
  }
  auto* base = As_CFB(filter.get());
  if (base->GetType() != ColorFilterType::kBlend) {
    return filter;
  }
  auto* blend = static_cast<BlendColorFilter*>(base);
  const auto& declared = blend->GetColorSpace();
  if (ColorSpaceEquals(declared, target_space)) {
    return filter;
  }
  Color4f resolved = blend->GetColor4f();
  auto steps = ColorTransformSteps::Resolve(declared, target_space);
  if (!steps.IsNoop()) {
    resolved = steps.Apply(resolved);
  }
  return ColorFilters::Blend(resolved, blend->GetBlendMode(), nullptr);
}
}  // namespace

// Premul RGBA8888 and BGRA8888 share the 4-byte-per-pixel lane-symmetric
// layout used by the accelerated and glyph-mask paths.
static bool IsRGBAOrBGRA(ColorType type) {
  return type == ColorType::kRGBA || type == ColorType::kBGRA;
}

#ifdef SKITY_SW_ACCEL
// Writable, accel-eligible premul surface of either byte order. Read-only
// bitmaps keep the scalar path, which writes through SWRenderTarget (its
// pixel address is null there).
static bool AccelWritableSurface(const Bitmap* bitmap) {
  return SWRenderTarget::IsWritable(bitmap) &&
         bitmap->GetAlphaType() == AlphaType::kPremul_AlphaType &&
         IsRGBAOrBGRA(bitmap->GetColorType());
}

static bool AccelDstIsBGRA(const Bitmap* bitmap) {
  return bitmap->GetColorType() == ColorType::kBGRA;
}

static uint32_t ResolveSolidPMColor(const Paint& paint, bool stroke,
                                    Bitmap* bitmap) {
  const auto& bitmap_space = bitmap->GetPixmap()->GetColorSpace();
  Color4f color = stroke ? paint.GetStrokeColor(bitmap_space)
                         : paint.GetFillColor(bitmap_space);
  uint32_t src_pm = ColorToPMColor(Color4fToColor(color));
  if (auto filter =
          ResolveColorFilterForTarget(paint.GetColorFilter(), bitmap_space)) {
    src_pm = filter->FilterColor(src_pm);
  }
  return src_pm;
}

// Fast path: constant-color fills (no shader; optional color filter folded
// once into src_pm) on premul RGBA8888/BGRA8888 targets go straight to the
// SIMD kernels; falls back to the legacy brush when anything is unsupported.
static bool TryAccelerateSolidFill(const Span* spans, size_t span_count,
                                   const Paint& paint, bool stroke,
                                   Bitmap* bitmap, const SWContext* context) {
  if (!context->AccelEnabled() || span_count == 0 || paint.GetShader() ||
      !sw_accel::SupportsSolidMode(paint.GetBlendMode()) ||
      !AccelWritableSurface(bitmap)) {
    return false;
  }
  const uint32_t src_pm = ResolveSolidPMColor(paint, stroke, bitmap);
  return sw_accel::FillSolidSpans(paint.GetBlendMode(), src_pm,
                                  bitmap->GetPixelAddr(), bitmap->RowBytes(),
                                  static_cast<int32_t>(bitmap->Width()),
                                  static_cast<int32_t>(bitmap->Height()), spans,
                                  span_count, AccelDstIsBGRA(bitmap));
}

struct DirectSolidSinkCtx {
  sw_accel::SolidBlitter blitter;
  const RasterClip* clip = nullptr;
  int32_t clip_left = 0;
  int32_t clip_top = 0;
  int32_t clip_right = 0;
  int32_t clip_bottom = 0;
  bool has_opaque_clip = false;
  int32_t clip_row_y = std::numeric_limits<int32_t>::min();
  size_t clip_row_begin = 0;
  size_t clip_row_end = 0;
  static constexpr int32_t kInlineClipWidth = 1024;
  uint8_t inline_clip[kInlineClipWidth];
  std::vector<uint8_t> heap_clip;

  uint8_t* ClipScratch(int32_t len) {
    if (len <= kInlineClipWidth) {
      return inline_clip;
    }
    if (heap_clip.size() < static_cast<size_t>(len)) {
      heap_clip.resize(static_cast<size_t>(len));
    }
    return heap_clip.data();
  }

  void SeekClipRow(int32_t y) {
    if (y == clip_row_y) {
      return;
    }
    const Span* runs = clip->runs.data();
    const size_t nruns = clip->runs.size();
    if (y < clip_row_y || clip_row_y == std::numeric_limits<int32_t>::min()) {
      clip_row_begin = static_cast<size_t>(
          std::lower_bound(runs, runs + nruns, y,
                           [](const Span& s, int32_t v) { return s.y < v; }) -
          runs);
    } else {
      clip_row_begin = clip_row_end;
      while (clip_row_begin < nruns && runs[clip_row_begin].y < y) {
        ++clip_row_begin;
      }
    }
    clip_row_end = clip_row_begin;
    while (clip_row_end < nruns && runs[clip_row_end].y == y) {
      ++clip_row_end;
    }
    clip_row_y = y;
  }
};

static void DirectSolidEmitSpanUnclipped(void* raw_ctx, int32_t x, int32_t y,
                                         int32_t len, uint8_t cover) {
  auto* ctx = static_cast<DirectSolidSinkCtx*>(raw_ctx);
  if (ctx->has_opaque_clip) {
    if (y < ctx->clip_top || y >= ctx->clip_bottom) {
      return;
    }
    const int32_t x0 = std::max(x, ctx->clip_left);
    const int32_t x1 = std::min(x + len, ctx->clip_right);
    if (x0 >= x1) {
      return;
    }
    x = x0;
    len = x1 - x0;
  }
  sw_accel::BlitSolidSpan(ctx->blitter, x, y, len, cover);
}

static void DirectSolidEmitAlphasUnclipped(void* raw_ctx, int32_t x, int32_t y,
                                           const uint8_t* alphas, int32_t len) {
  auto* ctx = static_cast<DirectSolidSinkCtx*>(raw_ctx);
  if (ctx->has_opaque_clip) {
    if (y < ctx->clip_top || y >= ctx->clip_bottom) {
      return;
    }
    const int32_t x0 = std::max(x, ctx->clip_left);
    const int32_t x1 = std::min(x + len, ctx->clip_right);
    if (x0 >= x1) {
      return;
    }
    alphas += (x0 - x);
    x = x0;
    len = x1 - x0;
  }
  sw_accel::BlitSolidMaskRow(ctx->blitter, x, y, alphas, len);
}

static void DirectSolidEmitSpanClipped(void* raw_ctx, int32_t x, int32_t y,
                                       int32_t len, uint8_t cover) {
  auto* ctx = static_cast<DirectSolidSinkCtx*>(raw_ctx);
  if (cover == 0 || len <= 0) {
    return;
  }
  ctx->SeekClipRow(y);
  if (ctx->clip_row_begin == ctx->clip_row_end) {
    return;
  }
  const Span* runs = ctx->clip->runs.data();
  const int32_t span_end = x + len;
  for (size_t i = ctx->clip_row_begin; i < ctx->clip_row_end; i++) {
    const Span& cr = runs[i];
    if (cr.x >= span_end) {
      break;
    }
    const int32_t cr_end = cr.x + cr.len;
    if (cr_end <= x) {
      continue;
    }
    const int32_t x0 = std::max(x, cr.x);
    const int32_t x1 = std::min(span_end, cr_end);
    const uint8_t cr_cov = static_cast<uint8_t>(cr.cover);
    const uint8_t combined =
        cover == 255
            ? cr_cov
            : (cr_cov == 255
                   ? cover
                   : static_cast<uint8_t>(MulDiv255Round(cover, cr_cov)));
    if (combined != 0) {
      sw_accel::BlitSolidSpan(ctx->blitter, x0, y, x1 - x0, combined);
    }
  }
}

static void DirectSolidEmitAlphasClipped(void* raw_ctx, int32_t x, int32_t y,
                                         const uint8_t* alphas, int32_t len) {
  auto* ctx = static_cast<DirectSolidSinkCtx*>(raw_ctx);
  if (len <= 0) {
    return;
  }
  ctx->SeekClipRow(y);
  if (ctx->clip_row_begin == ctx->clip_row_end) {
    return;
  }
  const Span* runs = ctx->clip->runs.data();
  const int32_t span_end = x + len;
  // Fast check: if the entire alpha run falls inside one full-coverage clip
  // run, blend the alphas directly without staging or multiplying.
  for (size_t i = ctx->clip_row_begin; i < ctx->clip_row_end; i++) {
    const Span& cr = runs[i];
    if (cr.x > x) {
      break;
    }
    if (cr.x + cr.len >= span_end) {
      if (cr.cover == 255) {
        sw_accel::BlitSolidMaskRow(ctx->blitter, x, y, alphas, len);
        return;
      }
      break;
    }
  }

  uint8_t* buf = ctx->ClipScratch(len);
  std::memset(buf, 0, static_cast<size_t>(len));
  bool any = false;
  for (size_t i = ctx->clip_row_begin; i < ctx->clip_row_end; i++) {
    const Span& cr = runs[i];
    if (cr.x >= span_end) {
      break;
    }
    const int32_t x0 = std::max(x, cr.x);
    const int32_t x1 = std::min(span_end, cr.x + cr.len);
    if (x0 < x1) {
      std::memset(buf + (x0 - x), static_cast<uint8_t>(cr.cover),
                  static_cast<size_t>(x1 - x0));
      any = true;
    }
  }
  if (!any) {
    return;
  }
  sw_accel::MulAlphaRow(buf, alphas, static_cast<size_t>(len));
  sw_accel::BlitSolidMaskRow(ctx->blitter, x, y, buf, len);
}
#endif

static Rect ComputeBoundsIfStroke(Rect bounds, const Paint& paint) {
  if (paint.GetStyle() != Paint::kFill_Style) {
    float stroke_width = paint.GetStrokeWidth();
    bounds.SetLTRB(glm::floor(bounds.Left() - stroke_width),
                   glm::floor(bounds.Top() - stroke_width),
                   glm::floor(bounds.Right() + stroke_width),
                   glm::floor(bounds.Bottom() + stroke_width));
  }
  return bounds;
}

std::unique_ptr<Canvas> Canvas::MakeSoftwareCanvas(Bitmap* bitmap) {
  if (bitmap == nullptr) {
    return {};
  }

  if (bitmap->Width() == 0 || bitmap->Height() == 0) {
    return {};
  }

  return std::make_unique<SWCanvas>(bitmap);
}

void SWCanvas::LayerState::Init(SWCanvas* parent_canvas, Vec2 offset) {
  this->bitmap = std::make_unique<Bitmap>(
      static_cast<uint32_t>(std::ceil(rel_bounds.Width())),
      static_cast<uint32_t>(std::ceil(rel_bounds.Height())),
      AlphaType::kPremul_AlphaType);
  // Layers live in the target canvas' color space: content drawn into the
  // layer and the layer composited back must not gain conversions.
  this->bitmap->GetPixmap()->SetColorInfo(
      AlphaType::kPremul_AlphaType, ColorType::kRGBA,
      parent_canvas->bitmap_->GetPixmap()->GetColorSpace());

  this->canvas = parent_canvas->CreateSubCanvas(
      bitmap.get(), offset + Vec2{rel_bounds.Left(), rel_bounds.Top()});

  // The layer canvas renders through the full CTM, so layer pixels are
  // device-aligned like the GPU's layer texture: regular content lands at
  // the same device position it would without a layer, and SetMatrix
  // inside the layer addresses device coordinates. The composite blits
  // the layer back 1:1 without re-applying the CTM.
  this->canvas->Concat(parent_canvas->CurrentTransform());

  if (bitmap->GetPixelAddr() != nullptr) {
    std::memset(bitmap->GetPixelAddr(), 0,
                bitmap->RowBytes() * bitmap->Height());
  }
}

SWCanvas::SWCanvas(Bitmap* bitmap) : Canvas(), bitmap_(bitmap) {
  state_stack_.emplace_back(State());
}

void SWCanvas::OnDrawLine(float x0, float y0, float x1, float y1,
                          Paint const& paint) {
  SKITY_TRACE_EVENT(SWCanvas_OnDrawLine);

  Path path;
  path.MoveTo(x0, y0);
  path.LineTo(x1, y1);

  this->OnDrawPath(path, paint);
}

void SWCanvas::PushClip(RasterClip clip, ClipOp op) {
  const auto& current = state_stack_.back().clip;
  if (!current) {
    // The first clip op of the state. A leading kDifference subtracts from
    // the whole surface (the implicit base of the clip stack).
    if (op == ClipOp::kDifference) {
      clip =
          DifferenceClip(MakeBoundsClip(Rect::MakeWH(Width(), Height())), clip);
    }
    state_stack_.back().clip =
        std::make_shared<const RasterClip>(std::move(clip));
    return;
  }
  RasterClip resolved = op == ClipOp::kIntersect
                            ? IntersectClip(*current, clip)
                            : DifferenceClip(*current, clip);
  state_stack_.back().clip =
      std::make_shared<const RasterClip>(std::move(resolved));
}

void SWCanvas::OnClipRect(const Rect& rect, ClipOp op) {
  SKITY_TRACE_EVENT(SWCanvas_OnClipRect);

  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->ClipRect(rect, op);
    return;
  }

  const Matrix ctm = CurrentTransform();
  Rect device_rect;
  ctm.MapRect(&device_rect, rect);

  if (op == ClipOp::kIntersect && ctm.OnlyScaleAndTranslate() &&
      device_rect.Left() == std::floor(device_rect.Left()) &&
      device_rect.Top() == std::floor(device_rect.Top()) &&
      device_rect.Right() == std::ceil(device_rect.Right()) &&
      device_rect.Bottom() == std::ceil(device_rect.Bottom())) {
    // Tier 0: an integer-aligned rect intersection is pure bounds; the
    // global clip bounds (updated by Canvas::ClipRect) already carry it.
    PushClip(MakeBoundsClip(device_rect), op);
    return;
  }

  // Tier 1: rasterize the mapped rect - antialiased edges for fractional
  // rects, exact subtractive coverage for kDifference, and correct coverage
  // under non-scale-and-translate transforms.
  Path path;
  path.AddRect(rect);
  ApplyClipPath(path, op);
}

void SWCanvas::ApplyClipPath(const Path& path, ClipOp op) {
  SWRaster raster;
  raster.RastePath(path, CurrentTransform(), GetScanClipBounds());

  PushClip(MakeRunsClip(raster.GetBounds(), raster.CurrentSpans()), op);
}

void SWCanvas::OnClipPath(const Path& path, ClipOp op) {
  SKITY_TRACE_EVENT(SWCanvas_OnClipPath);

  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->ClipPath(path, op);
    return;
  }

  ApplyClipPath(path, op);
}

void SWCanvas::DoBrush(const SWRaster& raster, const Paint& paint,
                       bool stroke) {
  SKITY_TRACE_EVENT(SWCanvas_DoBrush);

  std::vector<Span> clipped;
  std::vector<Span> const* spans = &raster.CurrentSpans();
  if (const auto& clip = state_stack_.back().clip) {
    if (clip->IsEmpty()) {
      return;
    }
    if (!OpaqueClipCoversSpans(*clip, spans->data(), spans->size())) {
      // The resolved clip composes its antialiased coverage into the fill
      // spans (multiplying at clip edges); the brush sees final coverages.
      clipped = ClipSpans(*clip, spans->data(), spans->size());
      if (clipped.empty()) {
        return;
      }
      spans = &clipped;
    }
  }

#ifdef SKITY_SW_ACCEL
  if (TryAccelerateSolidFill(spans->data(), spans->size(), paint, stroke,
                             bitmap_, context_)) {
    return;
  }
#endif

  auto descriptor = MakeBrushDescriptor(paint, stroke, raster.GetBounds());
  auto brush = CreateBrushFromDescriptor(descriptor, *spans);
  brush->Brush();
}

bool SWCanvas::TryRasterAndBlendDirectSolid(Path const& path,
                                            Matrix const& transform,
                                            Rect const& clip_bounds,
                                            Paint const& paint, bool stroke,
                                            bool allow_parallel_defer) {
#ifdef SKITY_SW_ACCEL
  if (!context_->AccelEnabled() || paint.GetShader() ||
      !sw_accel::SupportsSolidMode(paint.GetBlendMode()) ||
      !AccelWritableSurface(bitmap_)) {
    return false;
  }
  const auto& clip = CurrentState()->clip;
  if (clip && clip->IsEmpty()) {
    return true;
  }
  // SIMD solid fills run at ~0.08 ns/px; waking SWThreadPool (~70-95 us) only
  // breaks even at large pixel counts (~627x627+). Smaller shapes and hollow
  // strokes stay on the serial row-direct SIMD path.
  constexpr double kMinAccelSolidParallelArea = 393216.0;
  if (allow_parallel_defer && context_->ParallelEnabled() &&
      context_->ThreadCount() > 1) {
    Rect est_bounds;
    transform.MapRect(&est_bounds, path.GetBounds());
    if (est_bounds.Intersect(clip_bounds)) {
      const double est_area = static_cast<double>(est_bounds.Width()) *
                              static_cast<double>(est_bounds.Height());
      const double parallel_floor =
          std::max<double>(static_cast<double>(context_->MinParallelDrawArea()),
                           kMinAccelSolidParallelArea);
      if (est_area >= parallel_floor) {
        return false;
      }
    }
  }

  const uint32_t src_pm = ResolveSolidPMColor(paint, stroke, bitmap_);
  DirectSolidSinkCtx ctx;
  if (!sw_accel::InitSolidBlitter(paint.GetBlendMode(), src_pm,
                                  bitmap_->GetPixelAddr(), bitmap_->RowBytes(),
                                  static_cast<int32_t>(bitmap_->Width()),
                                  static_cast<int32_t>(bitmap_->Height()),
                                  AccelDstIsBGRA(bitmap_), &ctx.blitter)) {
    return false;
  }
  if (ctx.blitter.is_noop) {
    return true;
  }

  CoverageRowBuffer::RowSink sink;
  sink.ctx = &ctx;
  if (clip && clip->HasRuns()) {
    ctx.clip = clip.get();
    sink.emit_span = &DirectSolidEmitSpanClipped;
    sink.emit_alphas = &DirectSolidEmitAlphasClipped;
  } else {
    if (clip && clip->opaque) {
      ctx.has_opaque_clip = true;
      ctx.clip_left = static_cast<int32_t>(clip->bounds.Left());
      ctx.clip_top = static_cast<int32_t>(clip->bounds.Top());
      ctx.clip_right = static_cast<int32_t>(clip->bounds.Right());
      ctx.clip_bottom = static_cast<int32_t>(clip->bounds.Bottom());
    }
    sink.emit_span = &DirectSolidEmitSpanUnclipped;
    sink.emit_alphas = &DirectSolidEmitAlphasUnclipped;
  }

  SWRaster raster;
  raster.RasterPathDirect(path, transform, clip_bounds, sink, true);
  return true;
#else
  (void)path;
  (void)transform;
  (void)clip_bounds;
  (void)paint;
  (void)stroke;
  (void)allow_parallel_defer;
  return false;
#endif
}

void SWCanvas::BlendSpans(std::vector<Span> spans, Rect const& bounds,
                          Rect const& clip_bounds, Paint const& paint,
                          bool stroke) {
  if (spans.empty()) {
    return;
  }

  if (ShouldCaptureBlend()) {
    // Inside a playback scope the blend defers into the pending batch: the
    // scan output and the draw-time clip snapshot are frozen here, and the
    // flush replays every pending task through row-band workers. Paint
    // order holds by construction: overlapping draws register into the
    // same bands and blend sequentially in record order on one worker, so
    // nothing has to flush for an overlap - only the watermark and the
    // uncapturable immediate writes below flush early.
    Rect blend_bounds = bounds;
    if (!blend_bounds.Intersect(clip_bounds)) {
      return;
    }
    if (pending_task_bytes_ >= kMaxPendingTaskBytes) {
      FlushPendingTasks();
    }
    // Mirror the solid fast path's eligibility so its color resolves once
    // here (the same single GetFillColor the serial DoBrush makes) instead
    // of once per band slice inside the parallel flush.
    ShapeBlendTask shape;
    shape.blend = paint.GetBlendMode();
    shape.stroke = stroke;
    shape.clip = CurrentState()->clip;
    if (!paint.GetShader() && SWRenderTarget::IsWritable(bitmap_) &&
        bitmap_->GetAlphaType() == AlphaType::kPremul_AlphaType &&
        IsRGBAOrBGRA(bitmap_->GetColorType())
#ifdef SKITY_SW_ACCEL
        && sw_accel::SupportsSolidMode(paint.GetBlendMode())
#endif
    ) {
      shape.solid_resolved = true;
      const auto& bitmap_space = bitmap_->GetPixmap()->GetColorSpace();
      shape.solid_color = stroke ? paint.GetStrokeColor(bitmap_space)
                                 : paint.GetFillColor(bitmap_space);
      shape.solid_color_filter =
          ResolveColorFilterForTarget(paint.GetColorFilter(), bitmap_space);
      PMColor pm = ColorToPMColor(Color4fToColor(shape.solid_color));
      if (shape.solid_color_filter) {
        pm = shape.solid_color_filter->FilterColor(pm);
      }
      shape.solid_pm = pm;
    } else {
      shape.paint = paint;
      shape.descriptor = MakeBrushDescriptor(paint, stroke, bounds);
    }
    CaptureShapeBlend(std::move(spans), std::move(shape), blend_bounds);
    return;
  }

  uint32_t workers = context_->ThreadCount();
  bool worth_parallel =
      context_->ParallelEnabled() && workers > 1 && spans.size() > 1;
  int64_t total_px = 0;
  int64_t min_parallel_px =
      static_cast<int64_t>(context_->MinParallelDrawArea());
  if (worth_parallel) {
    // Admission gate: first cheap bbox precheck, then exact covered pixel
    // count so hollow strokes with huge bounding boxes do not wake the thread
    // pool for a few hundred pixels. Accelerated SIMD fills have higher
    // break-even pixel counts than scalar fills.
    if (context_->AccelEnabled()) {
      const int64_t accel_floor = paint.GetShader() ? 65536 : 393216;
      min_parallel_px = std::max(min_parallel_px, accel_floor);
    }
    Rect area = bounds;
    if (area.Intersect(clip_bounds)) {
      const double bbox_area = static_cast<double>(area.Width()) *
                               static_cast<double>(area.Height());
      if (bbox_area >= static_cast<double>(min_parallel_px)) {
        for (const Span& span : spans) {
          total_px += span.len;
        }
        worth_parallel = total_px >= min_parallel_px;
      } else {
        worth_parallel = false;
      }
    } else {
      worth_parallel = false;
    }
  }

  if (worth_parallel) {
    // Blend-band parallelism: the row-sorted span list is split into
    // pixel-balanced jobs. A span is an atomic row interval, so any split
    // point is safe: jobs never write the same pixel.
    uint32_t jobs = std::min<uint32_t>(workers, spans.size());
    // Cumulative-pixel targets; short tails collapse into empty jobs which
    // BlendSpans handles.
    int64_t target = std::max<int64_t>(total_px / jobs, 1);
    std::vector<size_t> job_bounds(jobs + 1, spans.size());
    job_bounds[0] = 0;
    uint32_t next = 1;
    int64_t acc = 0;
    for (size_t i = 0; i < spans.size() && next < jobs; i++) {
      acc += spans[i].len;
      if (acc >= static_cast<int64_t>(next) * target) {
        job_bounds[next++] = i + 1;
      }
    }

    auto clip = CurrentState()->clip;
    SWThreadPool::Get()->RunJobs(
        jobs, workers,
        [this, &spans, &job_bounds, &paint, stroke, &clip,
         &bounds](uint32_t index) {
          std::vector<Span> job_spans(spans.begin() + job_bounds[index],
                                      spans.begin() + job_bounds[index + 1]);
          BlendBandSpans(job_spans, paint, stroke, clip, bounds);
        });
    return;
  }

  BlendBandSpans(spans, paint, stroke, CurrentState()->clip, bounds);
}

void SWCanvas::RasterAndBlend(Path const& path, Matrix const& transform,
                              Rect const& clip_bounds, Paint const& paint,
                              bool stroke) {
  if (!ShouldCaptureBlend() &&
      TryRasterAndBlendDirectSolid(path, transform, clip_bounds, paint, stroke,
                                   true)) {
    return;
  }

  SWRaster raster;
  raster.RastePath(path, transform, clip_bounds);
  auto& spans = raster.CurrentSpans();
  if (spans.empty()) {
    return;
  }
  BlendSpans(std::vector<Span>(spans.begin(), spans.end()), raster.GetBounds(),
             clip_bounds, paint, stroke);
}

void SWCanvas::BlendBandSpans(std::vector<Span> const& raw_spans,
                              Paint const& paint, bool stroke,
                              std::shared_ptr<const RasterClip> const& clip,
                              Rect const& bounds) {
  std::vector<Span> clipped;
  std::vector<Span> const* spans = &raw_spans;
  if (clip) {
    if (clip->IsEmpty()) {
      return;
    }
    if (!OpaqueClipCoversSpans(*clip, raw_spans.data(), raw_spans.size())) {
      // Per-row composition over the const run-encoded clip: jobs touch
      // disjoint spans, so this is lock-free.
      clipped = ClipSpans(*clip, raw_spans.data(), raw_spans.size());
      if (clipped.empty()) {
        return;
      }
      spans = &clipped;
    }
  }

#ifdef SKITY_SW_ACCEL
  if (TryAccelerateSolidFill(spans->data(), spans->size(), paint, stroke,
                             bitmap_, context_)) {
    return;
  }
#endif

  // The descriptor resolves only when the solid fast path declined, so a
  // solid fill resolves its paint color once per draw - identical to the
  // serial DoBrush.
  auto descriptor = MakeBrushDescriptor(paint, stroke, bounds);
  auto brush = CreateBrushFromDescriptor(descriptor, *spans);
  brush->Brush();
}

void SWCanvas::OnBeginPlaybackScope() { playback_scope_depth_++; }

void SWCanvas::OnEndPlaybackScope() {
  if (playback_scope_depth_ > 0) {
    playback_scope_depth_--;
  }
  if (playback_scope_depth_ == 0) {
    // Leaving the outermost replay scope: the target bitmap becomes
    // observable again, so nothing may stay deferred.
    FlushPendingTasks();
  }
}

void SWCanvas::RegisterPendingTask() {
  const uint32_t index = static_cast<uint32_t>(pending_tasks_.size() - 1);
  const Rect& bounds = pending_tasks_[index].bounds;
  if (pending_bands_.empty()) {
    pending_bands_.resize(
        (static_cast<int32_t>(bitmap_->Height()) + kBlendBandRows - 1) /
        kBlendBandRows);
  }
  const int32_t band_count = static_cast<int32_t>(pending_bands_.size());
  int32_t first =
      std::max<int32_t>(0, static_cast<int32_t>(bounds.Top()) / kBlendBandRows);
  int32_t last = std::min<int32_t>(
      band_count - 1,
      static_cast<int32_t>(bounds.Bottom() - 1.f) / kBlendBandRows);
  for (int32_t band = first; band <= last; band++) {
    pending_bands_[band].push_back(index);
  }
}

void SWCanvas::CaptureShapeBlend(std::vector<Span> spans, ShapeBlendTask shape,
                                 Rect const& blend_bounds) {
  pending_task_bytes_ += spans.size() * sizeof(Span) + sizeof(PendingTask);
  PendingTask task;
  task.kind = PendingTask::Kind::kShape;
  task.bounds = blend_bounds;
  shape.spans = std::move(spans);
  task.shape = std::move(shape);
  pending_tasks_.push_back(std::move(task));
  RegisterPendingTask();
}

void SWCanvas::CaptureGlyphMask(
    const uint8_t* mask, size_t stride, int32_t x, int32_t y, int32_t width,
    int32_t height, PMColor color_pm, uint8_t global_alpha, BlendMode blend,
    std::shared_ptr<const GlyphShaderPlan> shader_plan) {
  pending_task_bytes_ += sizeof(PendingTask);
  PendingTask task;
  task.kind = PendingTask::Kind::kGlyphMask;
  task.bounds =
      Rect::MakeXYWH(static_cast<float>(x), static_cast<float>(y),
                     static_cast<float>(width), static_cast<float>(height));
  task.glyph_mask.mask = mask;
  task.glyph_mask.stride = stride;
  task.glyph_mask.x = x;
  task.glyph_mask.y = y;
  task.glyph_mask.width = width;
  task.glyph_mask.height = height;
  task.glyph_mask.color_pm = color_pm;
  task.glyph_mask.global_alpha = global_alpha;
  task.glyph_mask.blend = blend;
  task.glyph_mask.clip = CurrentState()->clip;
  task.glyph_mask.shader_plan = std::move(shader_plan);
  pending_tasks_.push_back(std::move(task));
  RegisterPendingTask();
}

void SWCanvas::BlendGlyphMaskWindow(
    const uint8_t* mask, size_t stride, int32_t x, int32_t y, int32_t width,
    int32_t height, PMColor color_pm, uint8_t global_alpha, BlendMode blend,
    std::shared_ptr<const RasterClip> const& clip,
    std::shared_ptr<const GlyphShaderPlan> const& shader_plan) {
  auto* bitmap_addr = bitmap_->GetPixelAddr();
  auto row_bytes = bitmap_->RowBytes();
  auto surface_w = static_cast<int32_t>(bitmap_->Width());
  auto surface_h = static_cast<int32_t>(bitmap_->Height());
  const bool dst_bgra = bitmap_->GetColorType() == ColorType::kBGRA;
  // One dispatch point for every arm below: solid draws prefer the SIMD
  // BlendMaskRect with the scalar BlendGlyphMaskRect behind it; shader plans
  // always run through FillGradientMask / FillImageMask (which carry their
  // own bit-exact scalar twin for the unavailable-accel case - a deferred
  // glyph task has no legacy re-render to fall back into).
  const auto blend_window = [&](const uint8_t* m, size_t m_stride, int32_t mx,
                                int32_t my, int32_t mw, int32_t mh) {
#ifdef SKITY_SW_ACCEL
    if (shader_plan) {
      if (shader_plan->is_gradient) {
        sw_accel::FillGradientMask(shader_plan->grad, blend, bitmap_addr,
                                   row_bytes, surface_w, surface_h, mx, my, m,
                                   m_stride, mw, mh, dst_bgra);
      } else {
        sw_accel::FillImageMask(shader_plan->img, blend, bitmap_addr, row_bytes,
                                surface_w, surface_h, mx, my, m, m_stride, mw,
                                mh);
      }
      return;
    }
    bool blended = false;
    if (context_->AccelEnabled()) {
      blended = sw_accel::BlendMaskRect(
          blend, color_pm, global_alpha, bitmap_addr, row_bytes, surface_w,
          surface_h, mx, my, m, m_stride, mw, mh, dst_bgra);
    }
    if (!blended)
#endif
    {
      BlendGlyphMaskRect(m, m_stride, mx, my, mw, mh, bitmap_addr, row_bytes,
                         surface_w, surface_h, color_pm, global_alpha, blend,
                         dst_bgra);
    }
  };
  if (clip && clip->HasRuns()) {
    // The clip coverage varies per pixel: compose it into the glyph mask
    // using a monotonic clip cursor and Highway SIMD MulAlphaRow. Typical
    // glyphs fit into one stack block so BlendMaskRect runs once for the whole
    // rect instead of per row.
    const size_t rect_bytes =
        static_cast<size_t>(width) * static_cast<size_t>(height);
    constexpr size_t kInlineBlockBytes = 4096;
    size_t clip_cursor = 0;
    const bool use_accel = context_->AccelEnabled();
    if (rect_bytes <= kInlineBlockBytes) {
      uint8_t combined[kInlineBlockBytes];
      for (int32_t row = 0; row < height; row++) {
        uint8_t* dst_row = combined + static_cast<size_t>(row) * width;
        StageClipRow(*clip, y + row, x, x + width, dst_row, &clip_cursor);
        const uint8_t* glyph_row = mask + static_cast<size_t>(row) * stride;
        bool mul_done = false;
#ifdef SKITY_SW_ACCEL
        if (use_accel) {
          sw_accel::MulAlphaRow(dst_row, glyph_row, static_cast<size_t>(width));
          mul_done = true;
        }
#endif
        if (!mul_done) {
          for (int32_t i = 0; i < width; i++) {
            dst_row[i] =
                static_cast<uint8_t>(MulDiv255Round(glyph_row[i], dst_row[i]));
          }
        }
      }
      blend_window(combined, static_cast<size_t>(width), x, y, width, height);
    } else {
      std::vector<uint8_t> combined(static_cast<size_t>(width));
      for (int32_t row = y; row < y + height; row++) {
        StageClipRow(*clip, row, x, x + width, combined.data(), &clip_cursor);
        const uint8_t* glyph_row = mask + static_cast<size_t>(row - y) * stride;
        bool mul_done = false;
#ifdef SKITY_SW_ACCEL
        if (use_accel) {
          sw_accel::MulAlphaRow(combined.data(), glyph_row,
                                static_cast<size_t>(width));
          mul_done = true;
        }
#endif
        if (!mul_done) {
          for (int32_t i = 0; i < width; i++) {
            combined[i] =
                static_cast<uint8_t>(MulDiv255Round(glyph_row[i], combined[i]));
          }
        }
        blend_window(combined.data(), width, x, row, width, 1);
      }
    }
  } else {
    blend_window(mask, stride, x, y, width, height);
  }
}

void SWCanvas::BlendShapeTaskSlice(ShapeBlendTask const& shape,
                                   Rect const& bounds, const Span* spans,
                                   size_t count) {
  if (shape.solid_resolved) {
    // The hot path: slices pass through as pointers, no per-slice vector.
    std::vector<Span> clipped;
    if (shape.clip) {
      if (shape.clip->IsEmpty()) {
        return;
      }
      if (!OpaqueClipCoversSpans(*shape.clip, spans, count)) {
        clipped = ClipSpans(*shape.clip, spans, count);
        if (clipped.empty()) {
          return;
        }
        spans = clipped.data();
        count = clipped.size();
      }
    }
#ifdef SKITY_SW_ACCEL
    if (context_->AccelEnabled() && SWRenderTarget::IsWritable(bitmap_) &&
        sw_accel::FillSolidSpans(shape.blend, shape.solid_pm,
                                 bitmap_->GetPixelAddr(), bitmap_->RowBytes(),
                                 static_cast<int32_t>(bitmap_->Width()),
                                 static_cast<int32_t>(bitmap_->Height()), spans,
                                 count, AccelDstIsBGRA(bitmap_))) {
      return;
    }
#endif
    // Same fallback the serial DoBrush takes for a solid fill: the
    // resolved color through the plain solid brush (with resolved color
    // filter if present).
    std::vector<Span> brush_spans(spans, spans + count);
    auto brush = std::make_unique<SolidColorBrush>(
        brush_spans, bitmap_, shape.solid_color_filter.get(), shape.blend,
        shape.solid_color);
    brush->Brush();
    return;
  }

  // Shader / color-filter draws blend through the descriptor frozen at
  // capture (see ShapeBlendTask::descriptor); the solid fast path never
  // runs for them, so no accel call here either.
  std::vector<Span> slice;
  if (shape.clip) {
    if (shape.clip->IsEmpty()) {
      return;
    }
    if (OpaqueClipCoversSpans(*shape.clip, spans, count)) {
      slice.assign(spans, spans + count);
    } else {
      slice = ClipSpans(*shape.clip, spans, count);
      if (slice.empty()) {
        return;
      }
    }
  } else {
    slice.assign(spans, spans + count);
  }
  auto brush = CreateBrushFromDescriptor(shape.descriptor, slice);
  brush->Brush();
}

void SWCanvas::BlendGlyphTaskSlice(PendingTask const& task, int32_t band_y0,
                                   int32_t band_y1) {
  GlyphMaskTask const& glyph = task.glyph_mask;
  const int32_t y0 = std::max(glyph.y, band_y0);
  const int32_t y1 = std::min(glyph.y + glyph.height, band_y1);
  if (y0 >= y1) {
    return;
  }
  BlendGlyphMaskWindow(
      glyph.mask + static_cast<size_t>(y0 - glyph.y) * glyph.stride,
      glyph.stride, glyph.x, y0, glyph.width, y1 - y0, glyph.color_pm,
      glyph.global_alpha, glyph.blend, glyph.clip, glyph.shader_plan);
}

std::shared_ptr<const GlyphShaderPlan> SWCanvas::MakeGlyphShaderPlan(
    BrushDescriptor const& descriptor) {
#ifdef SKITY_SW_ACCEL
  if (!context_->AccelEnabled() || !sw_accel::Available()) {
    return nullptr;
  }
  auto plan = std::make_shared<GlyphShaderPlan>();
  const bool bgra = bitmap_->GetColorType() == ColorType::kBGRA;
  if (descriptor.is_gradient) {
    Shader::GradientInfo info = descriptor.gradient_info;
    if (!BuildGradientDrawParams(
            info, descriptor.gradient_type, descriptor.device_to_local,
            descriptor.alpha_f, descriptor.color_filter.get(), bgra,
            /*own_lut=*/true, &plan->grad, &plan->seg_start, &plan->seg_end,
            &plan->lut)) {
      return nullptr;
    }
    // grad.colors points into info.colors' buffer; the move hands that exact
    // buffer to the plan (vector moves steal the storage).
    plan->info = std::move(info);
    plan->is_gradient = true;
    return plan;
  }
  if (descriptor.is_image) {
    // Both mip picks are transparent to the deferred rows: the nearest
    // level swaps in before the params are built, and a trilinear pair
    // rides the fetch kernel's two-level blend (bit-exact with the brush's
    // scalar tail, which FillImageMask's reference twin mirrors).
    const SWMipmapSelection mip =
        ResolveSWImageMipmap(descriptor.pixmap, descriptor.mipmapped,
                             descriptor.sampling, descriptor.points_to_unit);
    // Pin the sampled level (or the base): the params point into it after
    // the draw call returns and the cache entry may be evicted.
    std::shared_ptr<Pixmap> sampled = mip.level ? mip.level : descriptor.pixmap;
    Bitmap texture(sampled);
    std::unique_ptr<Bitmap> mip2_texture;
    if (mip.second_level != nullptr) {
      mip2_texture = std::make_unique<Bitmap>(mip.second_level);
    }
    if (!BuildImageDrawParams(&texture, descriptor.points_to_unit,
                              descriptor.sampling, descriptor.x_tile,
                              descriptor.y_tile, descriptor.alpha_f,
                              descriptor.color_filter.get(), bitmap_,
                              bitmap_->GetPixmap()->GetColorSpace(), &plan->img,
                              mip2_texture.get(), mip.fraction)) {
      return nullptr;
    }
    plan->pixmap = std::move(sampled);
    plan->pixmap_mip2 = mip.second_level;
    plan->color_filter = descriptor.color_filter;
    return plan;
  }
#endif
  return nullptr;
}

// Blends every slice of one task that falls inside the band rows, in the
// order the tasks were captured (op order).
void SWCanvas::BlendTaskInBand(PendingTask const& task, int32_t band_y0,
                               int32_t band_y1) {
  if (task.kind == PendingTask::Kind::kGlyphMask) {
    BlendGlyphTaskSlice(task, band_y0, band_y1);
    return;
  }
  const std::vector<Span>& spans = task.shape.spans;
  if (spans.empty()) {
    return;
  }
  // Spans are row-sorted: the band's slice is one contiguous range.
  const Span* begin_it =
      std::lower_bound(spans.data(), spans.data() + spans.size(), band_y0,
                       [](Span const& span, int32_t y) { return span.y < y; });
  const Span* end_it =
      std::lower_bound(begin_it, spans.data() + spans.size(), band_y1,
                       [](Span const& span, int32_t y) { return span.y < y; });
  if (end_it > begin_it) {
    BlendShapeTaskSlice(task.shape, task.bounds, begin_it,
                        static_cast<size_t>(end_it - begin_it));
  }
}

void SWCanvas::FlushPendingTasks() {
  if (pending_tasks_.empty()) {
    return;
  }

  const int32_t band_count = static_cast<int32_t>(pending_bands_.size());
  if (band_count == 0) {
    pending_tasks_.clear();
    pending_task_bytes_ = 0;
    return;
  }

  // Exact per-band pixel counts: each task's row-sorted spans (or glyph
  // window rows) walked once on the replay thread, so the band-to-worker
  // assignment balances real coverage.
  std::vector<int64_t> band_px(band_count, 0);
  int64_t total_px = 0;
  for (PendingTask const& task : pending_tasks_) {
    if (task.kind == PendingTask::Kind::kShape) {
      for (Span const& span : task.shape.spans) {
        int32_t band = std::min<int32_t>(
            band_count - 1, std::max<int32_t>(0, span.y / kBlendBandRows));
        band_px[band] += span.len;
        total_px += span.len;
      }
    } else {
      GlyphMaskTask const& glyph = task.glyph_mask;
      int32_t first = std::max<int32_t>(0, glyph.y / kBlendBandRows);
      int32_t last = std::min<int32_t>(
          band_count - 1, (glyph.y + glyph.height - 1) / kBlendBandRows);
      const int32_t rows = last - first + 1;
      const int64_t per_band =
          static_cast<int64_t>(glyph.width) * glyph.height / rows;
      for (int32_t band = first; band <= last; band++) {
        band_px[band] += per_band;
      }
      total_px += static_cast<int64_t>(glyph.width) * glyph.height;
    }
  }

  const uint32_t workers = context_->ThreadCount();
  // Aggregate admission: many draws below the per-draw threshold jointly
  // cross it, which is the point of batching. The gate reads the same
  // SWContext knob as the per-draw path.
  const bool parallel =
      context_->ParallelEnabled() && workers > 1 &&
      total_px >= static_cast<int64_t>(context_->MinParallelDrawArea());

  // Contiguous band-to-worker assignment balanced by per-band pixels; the
  // bands of one worker are walked top-down, each band's task list in op
  // order.
  const uint32_t jobs = parallel ? std::min<uint32_t>(workers, band_count) : 1;
  const int64_t job_target = std::max<int64_t>(total_px / jobs, 1);
  std::vector<int32_t> band_bounds(jobs + 1, band_count);
  band_bounds[0] = 0;
  uint32_t next = 1;
  int64_t acc = 0;
  for (int32_t band = 0; band < band_count && next < jobs; band++) {
    acc += band_px[band];
    if (acc >= static_cast<int64_t>(next) * job_target) {
      band_bounds[next++] = band + 1;
    }
  }

  SWThreadPool::Get()->RunJobs(
      jobs, workers, [this, &band_bounds](uint32_t index) {
        const int32_t first_band = band_bounds[index];
        const int32_t last_band = band_bounds[index + 1];
        for (int32_t band = first_band; band < last_band; band++) {
          const int32_t band_y0 = band * kBlendBandRows;
          const int32_t band_y1 = band_y0 + kBlendBandRows;
          for (uint32_t task_index : pending_bands_[band]) {
            BlendTaskInBand(pending_tasks_[task_index], band_y0, band_y1);
          }
        }
      });

  pending_tasks_.clear();
  pending_task_bytes_ = 0;
  for (auto& band : pending_bands_) {
    band.clear();
  }
}

void SWCanvas::OnDrawPath(const Path& path, const Paint& paint) {
  SKITY_TRACE_EVENT(SWCanvas_OnDrawPath);

  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->DrawPath(path, paint);
    return;
  }

  if (paint.GetMaskFilter() || paint.GetImageFilter()) {
    // post processing
    HandleFilter(path, paint);
    return;
  }

  bool need_fill = paint.GetStyle() != Paint::kStroke_Style;
  bool need_stroke = paint.GetStyle() != Paint::kFill_Style;

  auto draw_fill = [&]() {
    Path temp;
    if (paint.GetPathEffect() &&
        paint.GetPathEffect()->FilterPath(&temp, path, false, paint)) {
      RasterAndBlend(temp, CurrentTransform(), GetScanClipBounds(), paint,
                     false);
    } else {
      RasterAndBlend(path, CurrentTransform(), GetScanClipBounds(), paint,
                     false);
    }
  };

  auto draw_stroke = [&]() {
    Stroke stroke(paint);

    Path temp;
    Path quad;
    Path outline;
    if (paint.GetPathEffect() &&
        paint.GetPathEffect()->FilterPath(&temp, path, true, paint)) {
      stroke.QuadPath(temp, &quad);
      stroke.StrokePath(quad, &outline);
    } else {
      stroke.QuadPath(path, &quad);
      stroke.StrokePath(quad, &outline);
    }

    RasterAndBlend(outline, CurrentTransform(), GetScanClipBounds(), paint,
                   true);
  };

  DrawFillStrokeInPaintOrder(paint.GetStyle(), need_fill, need_stroke,
                             draw_fill, draw_stroke);
}

void SWCanvas::OnDrawRect(const Rect& rect, const Paint& paint) {
  SKITY_TRACE_EVENT(SWCanvas_OnDrawRect);

  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->DrawRect(rect, paint);
    return;
  }

  const Matrix& ctm = CurrentTransform();
  if (paint.GetMaskFilter() || paint.GetImageFilter() ||
      paint.GetStyle() != Paint::kFill_Style || paint.GetPathEffect() ||
      !ctm.OnlyScaleAndTranslate()) {
    Canvas::OnDrawRect(rect, paint);
    return;
  }

  if (rect.IsEmpty()) {
    return;
  }

  Rect device_rect;
  ctm.MapRect(&device_rect, rect);
  const float l = device_rect.Left();
  const float t = device_rect.Top();
  const float r = device_rect.Right();
  const float b = device_rect.Bottom();
  constexpr float kMaxExactCoord = 16384.f;
  if (!std::isfinite(l) || !std::isfinite(t) || !std::isfinite(r) ||
      !std::isfinite(b) || l >= r || t >= b || l < -kMaxExactCoord ||
      t < -kMaxExactCoord || r > kMaxExactCoord || b > kMaxExactCoord ||
      l != std::floor(l) || t != std::floor(t) || r != std::floor(r) ||
      b != std::floor(b)) {
    Canvas::OnDrawRect(rect, paint);
    return;
  }

  const auto& clip = CurrentState()->clip;
  if (clip && clip->IsEmpty()) {
    return;
  }

  const Rect clip_bounds = GetScanClipBounds();
  Rect scan_bounds = device_rect;
  if (!scan_bounds.Intersect(clip_bounds)) {
    return;
  }
  int32_t x0 = static_cast<int32_t>(std::floor(scan_bounds.Left()));
  int32_t y0 = static_cast<int32_t>(std::floor(scan_bounds.Top()));
  int32_t x1 = static_cast<int32_t>(std::ceil(scan_bounds.Right()));
  int32_t y1 = static_cast<int32_t>(std::ceil(scan_bounds.Bottom()));
  if (clip && clip->opaque) {
    x0 = std::max(x0, static_cast<int32_t>(clip->bounds.Left()));
    y0 = std::max(y0, static_cast<int32_t>(clip->bounds.Top()));
    x1 = std::min(x1, static_cast<int32_t>(clip->bounds.Right()));
    y1 = std::min(y1, static_cast<int32_t>(clip->bounds.Bottom()));
  }
  const int32_t surf_w = static_cast<int32_t>(bitmap_->Width());
  const int32_t surf_h = static_cast<int32_t>(bitmap_->Height());
  x0 = std::max(x0, 0);
  y0 = std::max(y0, 0);
  x1 = std::min(x1, surf_w);
  y1 = std::min(y1, surf_h);
  if (x0 >= x1 || y0 >= y1) {
    return;
  }

#ifdef SKITY_SW_ACCEL
  if (!ShouldCaptureBlend() && !paint.GetShader() && context_->AccelEnabled() &&
      (!clip || clip->opaque) && AccelWritableSurface(bitmap_) &&
      sw_accel::SupportsSolidMode(paint.GetBlendMode())) {
    const uint32_t src_pm = ResolveSolidPMColor(paint, false, bitmap_);
    const int32_t rect_w = x1 - x0;
    const int32_t rect_h = y1 - y0;
    const uint32_t workers = context_->ThreadCount();
    const double parallel_floor = std::max<double>(
        static_cast<double>(context_->MinParallelDrawArea()), 393216.0);
    const bool parallel =
        context_->ParallelEnabled() && workers > 1 && rect_h > 1 &&
        static_cast<double>(rect_w) * static_cast<double>(rect_h) >=
            parallel_floor;
    if (parallel && sw_accel::Available()) {
      const uint32_t jobs =
          std::min<uint32_t>(workers, static_cast<uint32_t>(rect_h));
      SWThreadPool::Get()->RunJobs(jobs, workers, [&](uint32_t index) {
        const int32_t strip_y0 =
            y0 +
            static_cast<int32_t>((static_cast<int64_t>(rect_h) * index) / jobs);
        const int32_t strip_y1 =
            y0 + static_cast<int32_t>(
                     (static_cast<int64_t>(rect_h) * (index + 1)) / jobs);
        if (strip_y0 < strip_y1) {
          sw_accel::FillSolidRect(
              paint.GetBlendMode(), src_pm, bitmap_->GetPixelAddr(),
              bitmap_->RowBytes(), surf_w, surf_h, x0, strip_y0, rect_w,
              strip_y1 - strip_y0, bitmap_->GetColorType() == ColorType::kBGRA);
        }
      });
      return;
    }
    if (sw_accel::FillSolidRect(paint.GetBlendMode(), src_pm,
                                bitmap_->GetPixelAddr(), bitmap_->RowBytes(),
                                surf_w, surf_h, x0, y0, rect_w, rect_h,
                                bitmap_->GetColorType() == ColorType::kBGRA)) {
      return;
    }
  }
#endif

  std::vector<Span> spans;
  spans.reserve(static_cast<size_t>(y1 - y0));
  const int32_t len = x1 - x0;
  for (int32_t y = y0; y < y1; y++) {
    spans.push_back(Span{x0, y, len, 255});
  }
  BlendSpans(std::move(spans), device_rect, clip_bounds, paint, false);
}

void SWCanvas::OnDrawPaint(const Paint& paint) {
  SKITY_TRACE_EVENT(SWCanvas_OnDrawPaint);

  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->DrawPaint(paint);
    return;
  }

  // A full-surface fill blends immediately: every pending task may overlap
  // it, so the batch flushes first.
  FlushPendingTasks();

  const auto& clip = CurrentState()->clip;
  if (clip && clip->IsEmpty()) {
    return;
  }

  const Rect surface_rect = Rect::MakeWH(Width(), Height());
  const Rect clip_bounds = GetScanClipBounds();
  Rect scan_bounds = surface_rect;
  if (!scan_bounds.Intersect(clip_bounds)) {
    return;
  }
  int32_t x0 = static_cast<int32_t>(std::floor(scan_bounds.Left()));
  int32_t y0 = static_cast<int32_t>(std::floor(scan_bounds.Top()));
  int32_t x1 = static_cast<int32_t>(std::ceil(scan_bounds.Right()));
  int32_t y1 = static_cast<int32_t>(std::ceil(scan_bounds.Bottom()));
  if (clip && clip->opaque) {
    x0 = std::max(x0, static_cast<int32_t>(clip->bounds.Left()));
    y0 = std::max(y0, static_cast<int32_t>(clip->bounds.Top()));
    x1 = std::min(x1, static_cast<int32_t>(clip->bounds.Right()));
    y1 = std::min(y1, static_cast<int32_t>(clip->bounds.Bottom()));
  }
  const int32_t surf_w = static_cast<int32_t>(bitmap_->Width());
  const int32_t surf_h = static_cast<int32_t>(bitmap_->Height());
  x0 = std::max(x0, 0);
  y0 = std::max(y0, 0);
  x1 = std::min(x1, surf_w);
  y1 = std::min(y1, surf_h);
  if (x0 >= x1 || y0 >= y1) {
    return;
  }

#ifdef SKITY_SW_ACCEL
  if (!paint.GetShader() && context_->AccelEnabled() &&
      (!clip || clip->opaque) && AccelWritableSurface(bitmap_) &&
      sw_accel::SupportsSolidMode(paint.GetBlendMode())) {
    const uint32_t src_pm = ResolveSolidPMColor(paint, false, bitmap_);
    const int32_t rect_w = x1 - x0;
    const int32_t rect_h = y1 - y0;
    const uint32_t workers = context_->ThreadCount();
    const double parallel_floor = std::max<double>(
        static_cast<double>(context_->MinParallelDrawArea()), 393216.0);
    const bool parallel =
        context_->ParallelEnabled() && workers > 1 && rect_h > 1 &&
        static_cast<double>(rect_w) * static_cast<double>(rect_h) >=
            parallel_floor;
    if (parallel && sw_accel::Available()) {
      const uint32_t jobs =
          std::min<uint32_t>(workers, static_cast<uint32_t>(rect_h));
      SWThreadPool::Get()->RunJobs(jobs, workers, [&](uint32_t index) {
        const int32_t strip_y0 =
            y0 +
            static_cast<int32_t>((static_cast<int64_t>(rect_h) * index) / jobs);
        const int32_t strip_y1 =
            y0 + static_cast<int32_t>(
                     (static_cast<int64_t>(rect_h) * (index + 1)) / jobs);
        if (strip_y0 < strip_y1) {
          sw_accel::FillSolidRect(
              paint.GetBlendMode(), src_pm, bitmap_->GetPixelAddr(),
              bitmap_->RowBytes(), surf_w, surf_h, x0, strip_y0, rect_w,
              strip_y1 - strip_y0, bitmap_->GetColorType() == ColorType::kBGRA);
        }
      });
      return;
    }
    if (sw_accel::FillSolidRect(paint.GetBlendMode(), src_pm,
                                bitmap_->GetPixelAddr(), bitmap_->RowBytes(),
                                surf_w, surf_h, x0, y0, rect_w, rect_h,
                                bitmap_->GetColorType() == ColorType::kBGRA)) {
      return;
    }
  }
#endif

  std::vector<Span> spans;
  spans.reserve(static_cast<size_t>(y1 - y0));
  const int32_t len = x1 - x0;
  for (int32_t y = y0; y < y1; y++) {
    spans.push_back(Span{x0, y, len, 255});
  }
  BlendBandSpans(spans, paint, false, clip, surface_rect);
}

void SWCanvas::OnSaveLayer(const Rect& bounds, const Paint& paint) {
  SKITY_TRACE_EVENT(SWCanvas_OnSaveLayer);

  state_stack_.emplace_back(state_stack_.back());
  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->OnSave();
  }

  CurrentState()->has_layer = true;

  Paint work_paint{paint};
  work_paint.SetStyle(Paint::kFill_Style);
  auto layer_bounds = work_paint.ComputeFastBounds(bounds);

  SWCanvas* target_canvas = this;
  if (PeekLayerStack()) {
    target_canvas = static_cast<SWCanvas*>(PeekLayerStack()->canvas.get());
  }

  auto canvas_matrix = target_canvas->CurrentTransform();
  Rect device_bounds =
      Rect::MakeWH(target_canvas->Width(), target_canvas->Height());
  Rect scan_clip_bounds = target_canvas->GetScanClipBounds();
  if (!device_bounds.Intersect(scan_clip_bounds)) {
    device_bounds.SetEmpty();
  }

  Matrix device_to_local;
  if (canvas_matrix.Invert(&device_to_local)) {
    Rect local_clip_bounds;
    device_to_local.MapRect(&local_clip_bounds, device_bounds);
    if (!layer_bounds.Intersect(local_clip_bounds)) {
      layer_bounds.SetEmpty();
    }
  }

  Rect rel_bounds{};
  canvas_matrix.MapRect(&rel_bounds, layer_bounds);

  auto layer =
      GenerateLayer(rel_bounds, layer_bounds, target_canvas->global_offset_);

  if (layer == nullptr) {
    // Failed allocation: no layer to restore, keep drawing on the target.
    CurrentState()->has_layer = false;
    return;
  }

  layer->paint = paint;
}

void SWCanvas::OnDrawBlob(const TextBlob* blob, float x, float y,
                          Paint const& paint) {
  SKITY_TRACE_EVENT(SWCanvas_OnDrawBlob);

  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->OnDrawBlob(blob, x, y, paint);
    return;
  }

  if (paint.GetImageFilter()) {
    auto bounds = blob->GetBoundsRect().MakeOffset(x, y);
    if (!bounds.IsEmpty()) {
      DrawFiltered(ComputeBoundsIfStroke(bounds.MakeOutset(1, 1), paint), paint,
                   [&](SWCanvas& canvas, const Paint& source) {
                     canvas.OnDrawBlob(blob, x, y, source);
                   });
    }
    return;
  }

  float advance_x = 0.f;
  for (const auto& run : blob->GetTextRun()) {
    const Font& font = run.GetFont();
    const auto& glyphs = run.GetGlyphInfo();
    if (!font.GetTypeface() || glyphs.empty()) {
      continue;
    }

    const auto& run_x = run.GetPosX();
    const size_t count =
        run_x.empty() ? glyphs.size() : std::min(glyphs.size(), run_x.size());
    std::vector<float> pos_x(count);
    std::vector<float> pos_y(count, y);
    if (run_x.empty()) {
      std::vector<const GlyphData*> metrics(count);
      font.LoadGlyphMetrics(glyphs.data(), count, metrics.data(), paint);
      for (size_t i = 0; i < count; ++i) {
        pos_x[i] = x + advance_x;
        advance_x += metrics[i]->AdvanceX();
      }
    } else {
      const auto& run_y = run.GetPosY();
      for (size_t i = 0; i < count; ++i) {
        pos_x[i] = x + run_x[i];
        if (i < run_y.size()) {
          pos_y[i] += run_y[i];
        }
      }
    }

    this->DrawGlyphsInternal(static_cast<uint32_t>(count), glyphs.data(),
                             pos_x.data(), pos_y.data(), font, paint);
  }
}

void SWCanvas::OnDrawGlyphs(uint32_t count, const GlyphID* glyphs,
                            const float* position_x, const float* position_y,
                            const Font& font, const Paint& paint) {
  if (count == 0) {
    return;
  }
  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->OnDrawGlyphs(count, glyphs, position_x,
                                           position_y, font, paint);
  } else {
    this->DrawGlyphsInternal(count, glyphs, position_x, position_y, font,
                             paint);
  }
}

void SWCanvas::DrawGlyphsInternal(uint32_t count, const GlyphID* glyphs,
                                  const float* position_x,
                                  const float* position_y, const Font& font,
                                  const Paint& paint) {
  SKITY_TRACE_EVENT(SWCanvas_DrawGlyphsInternal);

  bool need_fill = paint.GetStyle() != Paint::kStroke_Style;
  bool need_stroke = paint.GetStyle() != Paint::kFill_Style;

  if (paint.GetMaskFilter() || paint.GetImageFilter()) {
    HandleFilter(count, glyphs, position_x, position_y, font, paint);
    return;
  }

  bool draw_fill = need_fill || font.GetTypeface()->ContainsColorTable();
  auto fill_glyphs = [&]() {
    if (draw_fill) {
      FillGlyphs(count, glyphs, position_x, position_y, font, paint);
    }
  };
  auto stroke_glyphs = [&]() {
    if (need_stroke) {
      StrokeGlyphs(count, glyphs, position_x, position_y, font, paint);
    }
  };

  DrawFillStrokeInPaintOrder(paint.GetStyle(), draw_fill, need_stroke,
                             fill_glyphs, stroke_glyphs);
}

void SWCanvas::FillGlyphs(uint32_t count, const GlyphID* glyphs,
                          const float* position_x, const float* position_y,
                          const Font& font, const Paint& paint) {
  if (font.GetTypeface()->ContainsColorTable()) {
    // Color glyphs render from their own RGBA images, unchanged.
    std::vector<const GlyphData*> glyphs_data(count);
    font.LoadGlyphPath(glyphs, count, glyphs_data.data());
    for (uint32_t k = 0; k < count; k++) {
      float x = position_x[k] + glyphs_data[k]->GetHoriBearingX();
      float y = position_y[k] - glyphs_data[k]->GetHoriBearingY();

      float h = glyphs_data[k]->GetHeight();
      float w = glyphs_data[k]->GetWidth();

      const GlyphID id = glyphs_data[k]->Id();
      const auto& transform = CurrentTransform();
      const Matrix22 transform22{transform.GetScaleX(), transform.GetSkewX(),
                                 transform.GetSkewY(), transform.GetScaleY()};
      const auto desc =
          ScalerContextDesc::MakeTransformed(font, Paint(), 1.f, transform22);
      auto context = ScalerContextCache::GlobalScalerContextCache()
                         ->FindOrCreateScalerContext(desc, font.GetTypeface());
      auto glyph_image = context->PrepareOwnedImage(PackedGlyphID(id), Paint());
      const auto& glyph_bitmap = glyph_image.Image();
      if (!glyph_bitmap.buffer) {
        continue;
      }

      const size_t row_bytes = glyph_bitmap.RowBytes();

      auto pixmap = std::make_shared<Pixmap>(
          skity::Data::MakeWithCopy(
              glyph_bitmap.buffer,
              row_bytes * static_cast<size_t>(glyph_bitmap.height)),
          row_bytes, glyph_bitmap.width, glyph_bitmap.height,
          AlphaType::kOpaque_AlphaType, ToColorType(glyph_bitmap.format));

      this->DrawImage(Image::MakeImage(pixmap),
                      skity::Rect::MakeXYWH(x, y, w, h), SamplingOptions{},
                      nullptr);
    }
    return;
  }

  // Run-level eligibility for the A8 glyph mask path: fills of outline fonts
  // on premul RGBA/BGRA targets with a solid color, a solid color + color
  // filter (folded into one constant, exactly the scalar BrushH chain) or a
  // gradient / image shader (per-pixel colors through the mask, via
  // GlyphShaderPlan). Stroke text and unsupported shader configurations
  // keep the path pipeline. Clips of every tier are supported: bounds
  // through the blit window, run-encoded clips through per-row staging.
  const bool surface_eligible =
      SWRenderTarget::IsWritable(bitmap_) &&
      bitmap_->GetAlphaType() == AlphaType::kPremul_AlphaType &&
      (bitmap_->GetColorType() == ColorType::kRGBA ||
       bitmap_->GetColorType() == ColorType::kBGRA);
  bool mask_eligible = surface_eligible;

  const Matrix ctm = CurrentTransform();
  const auto& bitmap_space = bitmap_->GetPixmap()->GetColorSpace();
  PMColor color_pm =
      ColorToPMColor(Color4fToColor(paint.GetFillColor(bitmap_space)));
  uint8_t global_alpha = static_cast<uint8_t>(255 * paint.GetAlphaF());
  std::shared_ptr<const GlyphShaderPlan> shader_plan;
  if (paint.GetShader() != nullptr || paint.GetColorFilter() != nullptr) {
    // Shader / color-filter runs only ride the mask path through the
    // resolved plan (or the folded constant) below - otherwise the path
    // pipeline keeps them (that includes the accel-off arm, which must
    // render through the legacy brushes).
    mask_eligible = false;
#ifdef SKITY_SW_ACCEL
    if (surface_eligible && context_->AccelEnabled()) {
      // Resolve the color filter / shader once for the whole run; the bounds
      // stay empty because only the layer branches of MakeBrushDescriptor
      // would read them, and shader glyph masks stay on the path pipeline
      // while drawing into a layer (the layer-local gradient / image matrices
      // fold per-glyph ink bounds there, which a shared run plan cannot
      // reproduce).
      const BrushDescriptor descriptor =
          MakeBrushDescriptor(paint, false, Rect{});
      const bool solid_fill =
          paint.GetShader() == nullptr || descriptor.gradient_fallback;
      if (!solid_fill && !IsDrawingLayer()) {
        shader_plan = MakeGlyphShaderPlan(descriptor);
        mask_eligible = shader_plan != nullptr;
      } else if (solid_fill) {
        // Solid + color filter: fold opacity then the filter into one
        // constant (BrushH's exact order); the mask stays the write-side
        // coverage. Degenerate gradients arrive with the opacity already
        // folded into descriptor.color (MakeBrushDescriptor's fallback arm).
        const float alpha_f =
            descriptor.gradient_fallback ? 1.f : descriptor.alpha_f;
        PMColor pm = ColorToPMColor(Color4fToColor(descriptor.color));
        if (alpha_f < 1.f) {
          const uint8_t ga = static_cast<uint8_t>(255 * alpha_f);
          pm = PMColorMul(pm, ColorSetARGB(ga, ga, ga, ga));
        }
        if (descriptor.color_filter) {
          pm = descriptor.color_filter->FilterColor(pm);
        }
        color_pm = pm;
        global_alpha = 255;
        mask_eligible = true;
      }
    }
#endif
  }
  const Matrix22 transform22{ctm.GetScaleX(), ctm.GetSkewX(), ctm.GetSkewY(),
                             ctm.GetScaleY()};
  GlyphPositionRoundingSpec rounding_spec;
  rounding_spec.is_subpixel = font.IsSubpixel();
  rounding_spec.axis_alignment =
      ComputeAxisAlignmentForHorizontalText(font.IsBaselineSnap(), ctm);
  const ScalerContextDesc desc =
      mask_eligible
          ? ScalerContextDesc::MakeTransformed(font, paint, 1.f, transform22)
          : ScalerContextDesc{};
  const Rect clip = GetScanClipBounds();
  // The rasterizer's clip window: floor on the left/top, ceil on the
  // right/bottom (SWRaster::RastePath floors and ceils the intersected
  // scan bounds the same way).
  const int32_t clip_left = static_cast<int32_t>(std::floor(clip.Left()));
  const int32_t clip_top = static_cast<int32_t>(std::floor(clip.Top()));
  const int32_t clip_right = static_cast<int32_t>(std::ceil(clip.Right()));
  const int32_t clip_bottom = static_cast<int32_t>(std::ceil(clip.Bottom()));
  const int32_t surface_w = static_cast<int32_t>(bitmap_->Width());
  const int32_t surface_h = static_cast<int32_t>(bitmap_->Height());

  std::vector<uint32_t> path_glyphs;
  for (uint32_t k = 0; k < count; k++) {
    if (mask_eligible) {
      const Vec2 pen{position_x[k] * ctm.GetScaleX() +
                         position_y[k] * ctm.GetSkewX() + ctm.GetTranslateX(),
                     position_x[k] * ctm.GetSkewY() +
                         position_y[k] * ctm.GetScaleY() + ctm.GetTranslateY()};
      const auto position = QuantizeGlyphPosition(pen, 1.f, rounding_spec);
      const SWGlyphMask mask = SWGlyphAtlas::GetInstance()->GetGlyphMask(
          font, paint, desc,
          PackedGlyphID(glyphs[k], position.x_phase, position.y_phase));
      if (mask.IsReady()) {
        // The mask origin has the packed phase canceled inside, so the blit
        // lands on the integer physical-pixel grid (position + origin is
        // exact in float).
        const int32_t glyph_left = static_cast<int32_t>(
            std::lround(position.position.x + mask.origin_x));
        const int32_t glyph_top = static_cast<int32_t>(
            std::lround(position.position.y - mask.origin_y));
        int32_t x0 = std::max(glyph_left, clip_left);
        int32_t y0 = std::max(glyph_top, clip_top);
        int32_t x1 =
            std::min(glyph_left + static_cast<int32_t>(mask.width), clip_right);
        int32_t y1 = std::min(glyph_top + static_cast<int32_t>(mask.height),
                              clip_bottom);
        x0 = std::max(x0, 0);
        y0 = std::max(y0, 0);
        x1 = std::min(x1, surface_w);
        y1 = std::min(y1, surface_h);
        if (x0 < x1 && y0 < y1) {
          const uint8_t* mask_ptr =
              mask.mask + static_cast<size_t>(y0 - glyph_top) * mask.stride +
              static_cast<size_t>(x0 - glyph_left);
          if (ShouldCaptureBlend()) {
            // Deferred glyph-mask blend task: overlapping glyphs register
            // into the same row band as the draws they overlap and blend
            // in record order there, so no flush is needed for order. The
            // atlas page holding the mask is never freed and the entry is
            // immutable once written, so the raw pointer stays valid until
            // the task blends.
            if (pending_task_bytes_ >= kMaxPendingTaskBytes) {
              FlushPendingTasks();
            }
            CaptureGlyphMask(mask_ptr, mask.stride, x0, y0, x1 - x0, y1 - y0,
                             color_pm, global_alpha, paint.GetBlendMode(),
                             shader_plan);
            continue;
          }
          BlendGlyphMaskWindow(mask_ptr, mask.stride, x0, y0, x1 - x0, y1 - y0,
                               color_pm, global_alpha, paint.GetBlendMode(),
                               CurrentState()->clip, shader_plan);
        }
        continue;
      }
      if (mask.status == AtlasGlyphStatus::kNoImage) {
        continue;  // inkless glyph (space)
      }
      // kTooLarge / kInvalidImage: fall through to the path pipeline.
    }

    path_glyphs.push_back(k);
  }

  if (path_glyphs.empty()) {
    return;
  }
  // Paths are only materialized for the glyphs the mask path rejected; they
  // blend immediately (DoBrush), so any pending batch flushes first.
  FlushPendingTasks();
  std::vector<GlyphID> path_ids;
  path_ids.reserve(path_glyphs.size());
  for (uint32_t k : path_glyphs) {
    path_ids.push_back(glyphs[k]);
  }
  std::vector<const GlyphData*> glyphs_data(path_glyphs.size());
  font.LoadGlyphPath(path_ids.data(), path_ids.size(), glyphs_data.data());
  const Rect scan_clip = GetScanClipBounds();
  for (size_t i = 0; i < path_glyphs.size(); i++) {
    const uint32_t k = path_glyphs[i];
    const auto& path = glyphs_data[i]->GetPath();
    auto transform =
        CurrentTransform() * Matrix::Translate(position_x[k], position_y[k]);
    if (TryRasterAndBlendDirectSolid(path, transform, scan_clip, paint, false,
                                     false)) {
      continue;
    }

    SWRaster raster;
    raster.RastePath(path, transform, scan_clip);
    DoBrush(raster, paint, false);
  }
}

void SWCanvas::StrokeGlyphs(uint32_t count, const GlyphID* glyphs,
                            const float* position_x, const float* position_y,
                            const Font& font, const Paint& paint) {
  // Stroke glyphs blend immediately (DoBrush per glyph): the pending batch
  // flushes first, which also lands a captured fill pass of the same run in
  // paint order before the stroke.
  FlushPendingTasks();
  std::vector<const GlyphData*> glyphs_data(count);
  font.LoadGlyphPath(glyphs, count, glyphs_data.data());
  const Rect scan_clip = GetScanClipBounds();
  for (uint32_t k = 0; k < count; k++) {
    auto& path = glyphs_data[k]->GetPath();
    auto transform =
        CurrentTransform() * Matrix::Translate(position_x[k], position_y[k]);

    Stroke stroke(paint);
    Path quad;
    Path outline;
    stroke.QuadPath(path, &quad);
    stroke.StrokePath(quad, &outline);

    if (TryRasterAndBlendDirectSolid(outline, transform, scan_clip, paint, true,
                                     false)) {
      continue;
    }

    SWRaster raster;
    raster.RastePath(outline, transform, scan_clip);
    DoBrush(raster, paint, true);
  }
}

void SWCanvas::OnDrawImageRect(std::shared_ptr<Image> image, const Rect& src,
                               const Rect& dst, const SamplingOptions& sampling,
                               Paint const* paint) {
  SKITY_TRACE_EVENT(SWCanvas_OnDrawImageRect);

  if (!image) {
    return;
  }

  if (src.Width() == 0 || src.Height() == 0 || dst.Width() == 0 ||
      dst.Height() == 0) {
    return;
  }

  Paint work_paint = (paint == nullptr) ? Paint() : *paint;
  work_paint.SetStyle(Paint::kFill_Style);
  Matrix local_matrix;

  if (IsDrawingLayer()) {
    local_matrix = Matrix::Scale(1.f / src.Width(), 1.f / src.Height()) *
                   Matrix::Translate(-src.Left(), -src.Top());
  } else {
    local_matrix =
        Matrix::Translate(dst.Left(), dst.Top()) *
        Matrix::Scale(dst.Width() / src.Width(), dst.Height() / src.Height()) *
        Matrix::Translate(-src.Left(), -src.Top());
  }

  auto shader = Shader::MakeShader(std::move(image), sampling, TileMode::kDecal,
                                   TileMode::kDecal, local_matrix);
  work_paint.SetShader(std::move(shader));

  this->OnDrawRect(dst, work_paint);
}

void SWCanvas::OnSave() {
  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->Save();
    return;
  }

  state_stack_.emplace_back(state_stack_.back());
}

void SWCanvas::OnRestore() {
  if (state_stack_.size() == 1) {
    return;
  }

  if (PeekLayerStack()) {
    auto sub_canvas = static_cast<SWCanvas*>(PeekLayerStack()->canvas.get());

    if (sub_canvas->state_stack_.size() > 1) {
      sub_canvas->Restore();

      return;
    }
  }

  if (state_stack_.back().has_layer) {
    OnLayerRestore();
  }

  state_stack_.pop_back();
}

void SWCanvas::OnRestoreToCount(int saveCount) {
  if (saveCount < 1) {
    // invalid count
    return;
  }

  while (state_stack_.size() > static_cast<size_t>(saveCount)) {
    this->OnRestore();
  }
}

void SWCanvas::OnFlush() {
  // Explicit flush request: deferred blend work must land now.
  FlushPendingTasks();
}

uint32_t SWCanvas::OnGetWidth() const { return bitmap_->Width(); }

uint32_t SWCanvas::OnGetHeight() const { return bitmap_->Height(); }

SWCanvas::BrushDescriptor SWCanvas::MakeBrushDescriptor(Paint const& paint,
                                                        bool stroke,
                                                        Rect const& bounds) {
  BrushDescriptor d;
  d.blend = paint.GetBlendMode();
  d.alpha_f = paint.GetAlphaF();
  d.color_filter = ResolveColorFilterForTarget(
      paint.GetColorFilter(), bitmap_->GetPixmap()->GetColorSpace());
  auto shader = paint.GetShader();
  if (!shader) {
    // Recorded paint colors resolve into the target (bitmap) color space at
    // draw time, mirroring the GPU geometry uniform resolution. The per-slot
    // getters resolve each color with its OWN recorded space: a stroke pass
    // of a stroke-and-fill paint must not resolve through the fill color's
    // space.
    const auto& bitmap_space = bitmap_->GetPixmap()->GetColorSpace();
    d.color = stroke ? paint.GetStrokeColor(bitmap_space)
                     : paint.GetFillColor(bitmap_space);
    return d;
  }

  const auto* image_ptr = shader->AsImage();
  Shader::GradientInfo info{};
  Shader::GradientType type = shader->AsGradient(&info);

  // Gradient stops resolve from their declared space (all stops share one,
  // default sRGB) into the target (bitmap) color space, so interpolation
  // happens in the space the surface encodes.
  {
    ColorTransformSteps stop_steps = ColorTransformSteps::Resolve(
        info.color_space, bitmap_->GetPixmap()->GetColorSpace());
    if (!stop_steps.IsNoop()) {
      for (auto& stop : info.colors) {
        stop = stop_steps.Apply(stop);
      }
    }
  }

  // A non-zero interpolation flag premultiplies the resolved stops before
  // interpolation (the GPU uploads premultiplied stops for that flag); the
  // brushes then skip the trailing premultiply so both domains land on
  // canonical premul outputs.
  if (info.gradientFlags != 0) {
    for (auto& stop : info.colors) {
      stop.r *= stop.a;
      stop.g *= stop.a;
      stop.b *= stop.a;
    }
  }

  if (type == Shader::kLinear || type == Shader::kRadial ||
      type == Shader::kConical || type == Shader::kSweep) {
    d.is_gradient = true;
    d.gradient_info = info;
    d.gradient_type = type;
    if (NeedsFallbackToSolidColor(type, info, d.color)) {
      d.gradient_fallback = true;
      d.color.a *= paint.GetAlphaF();
      return d;
    }
    Matrix shader_local_inverse;
    shader->GetLocalMatrix().Invert(&shader_local_inverse);
    d.device_to_local = shader_local_inverse;

    if (IsDrawingLayer()) {
      d.device_to_local =
          d.device_to_local *
          Matrix::Scale(1.0f / bounds.Width(), 1.0f / bounds.Height()) *
          Matrix::Translate(-bounds.Left(), -bounds.Top());
    } else {
      Matrix layer_to_local;
      CurrentTransform().Invert(&layer_to_local);
      d.device_to_local = d.device_to_local * layer_to_local;
    }
    return d;
  }

  if (image_ptr) {
    const auto& image = *image_ptr;
    assert(image->GetPixmap());
    auto pixmap_shader =
        std::static_pointer_cast<PixmapShader>(paint.GetShader());

    d.is_image = true;
    d.pixmap = *(image->GetPixmap());
    d.mipmapped = image->IsMipmapped();
    d.sampling = *pixmap_shader->GetSamplingOptions();
    d.x_tile = pixmap_shader->GetXTileMode();
    d.y_tile = pixmap_shader->GetYTileMode();

    uint32_t img_width = d.pixmap->Width();
    uint32_t img_height = d.pixmap->Height();

    Matrix inverse;
    shader->GetLocalMatrix().Invert(&inverse);
    d.points_to_unit =
        Matrix::Scale(1.f / img_width, 1.f / img_height) * inverse;

    if (IsDrawingLayer()) {
      d.points_to_unit =
          d.points_to_unit *
          Matrix::Scale(1.0f / bounds.Width(), 1.0f / bounds.Height()) *
          Matrix::Translate(-bounds.Left(), -bounds.Top());
    } else {
      Matrix layer_to_local;
      CurrentTransform().Invert(&layer_to_local);
      d.points_to_unit = d.points_to_unit * layer_to_local;
    }
    return d;
  }

  // Unsupported shader kind: flat color through the solid brush (the legacy
  // GenerateBrush fell through to the same place with the gradient base
  // brush emitting transparent pixels only for unsupported types).
  const auto& bitmap_space = bitmap_->GetPixmap()->GetColorSpace();
  d.color = stroke ? paint.GetStrokeColor(bitmap_space)
                   : paint.GetFillColor(bitmap_space);
  return d;
}

std::unique_ptr<SWSpanBrush> SWCanvas::CreateBrushFromDescriptor(
    const BrushDescriptor& descriptor, std::vector<Span> const& spans) {
  ColorFilter* color_filter = descriptor.color_filter.get();
  if (descriptor.is_gradient) {
    if (descriptor.gradient_fallback) {
      return std::make_unique<SolidColorBrush>(
          spans, bitmap_, color_filter, descriptor.blend, descriptor.color);
    }
    return GradientColorBrush::MakeGradientColorBrush(
        spans, bitmap_, color_filter, descriptor.blend,
        descriptor.gradient_info, descriptor.gradient_type,
        descriptor.device_to_local, descriptor.alpha_f);
  }
  if (descriptor.is_image) {
    // Mipmap levels resolve here, once per brush: an opt-in mipmapped image
    // with a minifying transform swaps in a smaller level (or a trilinear
    // pair) before the sampler and the accelerator params ever see it.
    const SWMipmapSelection mip =
        ResolveSWImageMipmap(descriptor.pixmap, descriptor.mipmapped,
                             descriptor.sampling, descriptor.points_to_unit);
    return std::make_unique<PixmapBrush>(
        spans, bitmap_, color_filter, descriptor.blend, descriptor.alpha_f,
        mip.level ? mip.level : descriptor.pixmap, descriptor.points_to_unit,
        descriptor.sampling, descriptor.x_tile, descriptor.y_tile,
        bitmap_->GetPixmap()->GetColorSpace(), mip.second_level, mip.fraction);
  }
  return std::make_unique<SolidColorBrush>(spans, bitmap_, color_filter,
                                           descriptor.blend, descriptor.color);
}

template <typename Draw>
void SWCanvas::DrawFiltered(const Rect& bounds, const Paint& paint, Draw draw) {
  if (bounds.IsEmpty()) {
    return;
  }
  auto mask_filter = paint.GetMaskFilter();
  auto image_filter = As_IFB(paint.GetImageFilter().get());

  const float radius_x =
      mask_filter ? mask_filter->GetBlurRadius() : image_filter->GetRadiusX();
  const float radius_y =
      mask_filter ? mask_filter->GetBlurRadius() : image_filter->GetRadiusY();
  auto filter_bounds =
      ImageFilterBase::ApproximateFilteredBounds(bounds, radius_x, radius_y);
  Bitmap bitmap(float_saturate2int(filter_bounds.Width()),
                float_saturate2int(filter_bounds.Height()), kPremul_AlphaType);
  if (!ImageFilterBase::InheritColorSpace(bitmap, *bitmap_)) {
    return;
  }
  SWCanvas surface(&bitmap);
  surface.Translate(-filter_bounds.Left(), -filter_bounds.Top());
  Paint source = paint;
  source.SetImageFilter(nullptr);
  source.SetMaskFilter(nullptr);
  source.SetColorFilter(nullptr);
  source.SetBlendMode(BlendMode::kSrcOver);
  draw(surface, source);

  // Source opacity is already in the bitmap. Filter its colors and blend with
  // the destination once, after evaluating the image filter.
  Paint result;
  result.SetAntiAlias(paint.IsAntiAlias());
  result.SetColorFilter(paint.GetColorFilter());
  result.SetBlendMode(paint.GetBlendMode());
  // Layer canvases share their parent's transform.
  auto* target = parent_canvas_ ? parent_canvas_ : this;
  if (mask_filter) {
    result.SetImageFilter(paint.GetImageFilter());
    MaskFilterOnFilter(target, bitmap, filter_bounds, result,
                       mask_filter.get());
  } else {
    image_filter->OnFilter(target, bitmap, filter_bounds, result);
  }
}

void SWCanvas::HandleFilter(const Path& path, const Paint& paint) {
  DrawFiltered(ComputeBoundsIfStroke(path.GetBounds(), paint), paint,
               [&](SWCanvas& canvas, const Paint& source) {
                 canvas.DrawPath(path, source);
               });
}

void SWCanvas::HandleFilter(uint32_t count, const GlyphID* glyphs,
                            const float* position_x, const float* position_y,
                            const Font& font, const Paint& paint) {
  std::vector<Rect> glyph_bounds(count);
  font.GetWidthsBounds(glyphs, count, nullptr, glyph_bounds.data(), paint);
  Rect bounds = Rect::MakeEmpty();
  for (uint32_t i = 0; i < count; ++i) {
    bounds.Join(glyph_bounds[i].MakeOffset(position_x[i], position_y[i]));
  }
  DrawFiltered(ComputeBoundsIfStroke(bounds, paint), paint,
               [&](SWCanvas& canvas, const Paint& source) {
                 canvas.DrawGlyphsInternal(count, glyphs, position_x,
                                           position_y, font, source);
               });
}

SWCanvas::LayerState* SWCanvas::PeekLayerStack() {
  if (layer_stack_.empty()) {
    return nullptr;
  }

  return layer_stack_.back().get();
}

std::unique_ptr<SWCanvas::LayerState> SWCanvas::PopLayerStack() {
  auto layer = std::move(layer_stack_.back());

  layer_stack_.pop_back();

  return layer;
}

SWCanvas::LayerState* SWCanvas::GenerateLayer(Rect const& rel_bounds,
                                              Rect const& log_bounds,
                                              Vec2 const& offset) {
  layer_stack_.emplace_back(
      std::make_unique<LayerState>(rel_bounds, log_bounds));

  layer_stack_.back()->Init(this, offset);

  if (layer_stack_.back()->bitmap->GetPixelAddr() == nullptr) {
    // The layer bitmap allocation failed (degenerate huge bounds): drop
    // the layer and let the content draw straight onto the current
    // target - the GPU's failed-layer path, which also keeps SetMatrix
    // device-absolute.
    layer_stack_.pop_back();
    return nullptr;
  }

  return layer_stack_.back().get();
}

void SWCanvas::OnLayerRestore() {
  auto layer = PopLayerStack();

  if (PeekLayerStack()) {
    PeekLayerStack()->canvas->OnRestore();
  }

  // The layer bitmap is device-aligned; blit it back 1:1 (the content
  // already carries the CTM it was recorded with). SetMatrix instead of
  // Save/Restore - a saved state carries has_layer and its restore would
  // recurse into OnLayerRestore - and draw outside the drawing-layer flag:
  // its shader fast path drops the destination translate, which only
  // matched the old layer-local composite rect.
  {
    Matrix ctm = CurrentTransform();
    SetMatrix(Matrix{});
    this->DrawImage(Image::MakeImage(layer->bitmap->GetPixmap()),
                    layer->rel_bounds, &layer->paint);
    SetMatrix(ctm);
  }
  SetDrawingLayer(false);
}

std::unique_ptr<SWCanvas> SWCanvas::CreateSubCanvas(Bitmap* bitmap,
                                                    const Vec2& global_offset) {
  auto sub_canvas = std::make_unique<SWCanvas>(bitmap);
  sub_canvas->SetTracingCanvasState(false);
  sub_canvas->parent_canvas_ = this;
  sub_canvas->global_offset_ = global_offset;

  return sub_canvas;
}

}  // namespace skity
