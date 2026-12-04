// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_RENDER_SW_SW_CANVAS_HPP
#define SRC_RENDER_SW_SW_CANVAS_HPP

#include <glm/gtc/matrix_transform.hpp>
#include <memory>
#include <skity/effect/shader.hpp>
#include <skity/graphic/bitmap.hpp>
#include <skity/graphic/sampling_options.hpp>
#include <skity/graphic/tile_mode.hpp>
#include <skity/io/pixmap.hpp>
#include <skity/render/canvas.hpp>
#include <skity/render/sw_context.hpp>

#include "src/render/canvas_state.hpp"
#include "src/render/sw/sw_raster_clip.hpp"
#include "src/render/sw/sw_subpixel.hpp"

#ifndef SKITY_CPU
#error "NOT Enable CPU Backend"
#endif

namespace skity {

class Bitmap;

class SWSpanBrush;
class SWRaster;

// Resolved shader description for one glyph-mask run (gradient or image
// fill, color filter included): defined in sw_canvas.cc under
// SKITY_SW_ACCEL, opaque here so the mask task and blend entry points stay
// compilable without the accelerator. Holds its own backing storage (stop
// table, segment tables, LUT, pixmap, color filter) - deferred tasks may
// blend on another thread long after the drawing thread's per-thread
// gradient cache or stack descriptors are gone.
struct GlyphShaderPlan;

class SWCanvas : public Canvas {
  struct State {
    // The resolved raster clip of this save state (run-encoded antialiased
    // coverage + device bounds); null means no clip. save() shares the
    // parent's clip, a clip op builds a new one, restore() drops it.
    std::shared_ptr<const RasterClip> clip;

    bool has_layer = false;

    State() = default;
    State(State const&) = default;
    State& operator=(State const&) = default;

    bool HasClip() const { return clip != nullptr; }
  };

  // Paint data fully resolved against the target (color spaces folded,
  // gradient/image matrices computed, blend filter resolved): the pure-data
  // front half of brush creation. Built once per draw on the drawing thread;
  // band workers turn it into their own brush instances, whose only mutable
  // state (the color row scratch, the per-thread gradient LUT) is
  // instance/thread-local.
  struct BrushDescriptor {
    // Resolved color filter; brushes keep a raw pointer, so the descriptor
    // must outlive every Brush() call (it does: it lives on the drawing
    // thread's stack across the parallel join).
    std::shared_ptr<ColorFilter> color_filter;
    BlendMode blend = BlendMode::kSrcOver;
    float alpha_f = 1.f;

    bool is_gradient = false;
    bool gradient_fallback = false;
    Shader::GradientInfo gradient_info{};
    Shader::GradientType gradient_type{};
    Matrix device_to_local{};

    bool is_image = false;
    std::shared_ptr<Pixmap> pixmap;
    // The image's mipmap opt-in (Image::IsMipmapped): together with
    // sampling.mipmap it decides whether a minified draw resolves a smaller
    // mip level (ResolveSWImageMipmap) at brush-creation time.
    bool mipmapped = false;
    Matrix points_to_unit{};
    SamplingOptions sampling{};
    TileMode x_tile = TileMode::kClamp;
    TileMode y_tile = TileMode::kClamp;

    // Solid (or gradient fallback) color, resolved into the target space.
    Color4f color{};
  };

  struct LayerState {
    Rect rel_bounds = {};
    Rect log_bounds = {};

    std::unique_ptr<Bitmap> bitmap = {};
    std::unique_ptr<SWCanvas> canvas = {};

    Paint paint = {};

    LayerState(Rect const& rel_bounds, Rect const& log_bounds)
        : rel_bounds(rel_bounds), log_bounds(log_bounds) {}

    ~LayerState() = default;

    void Init(SWCanvas* parent_canvas, Vec2 offset);
  };

 public:
  explicit SWCanvas(Bitmap* bitmap);
  ~SWCanvas() override = default;

 protected:
  void OnDrawLine(float x0, float y0, float x1, float y1,
                  Paint const& paint) override;

  void OnClipRect(const Rect& rect, ClipOp op) override;

  void OnClipPath(const Path& path, ClipOp op) override;

  // Combines the pending clip with the current state's resolved clip per the
  // op and stores it (see sw_raster_clip.hpp).
  void PushClip(RasterClip clip, ClipOp op);

  // Rasterizes the device-space path into a run-encoded clip and pushes it.
  void ApplyClipPath(const Path& path, ClipOp op);

  void OnDrawPath(const Path& path, const Paint& paint) override;

  void OnDrawRect(const Rect& rect, const Paint& paint) override;

  void OnDrawPaint(const Paint& paint) override;

  void OnSaveLayer(const Rect& bounds, const Paint& paint) override;

  void OnDrawBlob(const TextBlob* blob, float x, float y,
                  Paint const& paint) override;

  void OnDrawGlyphs(uint32_t count, const GlyphID* glyphs,
                    const float* position_x, const float* position_y,
                    const Font& font, const Paint& paint) override;

  void OnDrawImageRect(std::shared_ptr<Image> image, const Rect& src,
                       const Rect& dst, const SamplingOptions& sampling,
                       Paint const* paint) override;

  void OnSave() override;

  void OnRestore() override;

  void OnRestoreToCount(int saveCount) override;

  void OnFlush() override;

  // Recorded-op replay boundaries (DisplayList::Draw): entering a scope
  // switches captureable draws to deferred blending, leaving it flushes the
  // batch. Nesting is reflected by paired calls.
  void OnBeginPlaybackScope() override;
  void OnEndPlaybackScope() override;

  uint32_t OnGetWidth() const override;

  uint32_t OnGetHeight() const override;

  CanvasState* GetCanvasState() const override {
    if (parent_canvas_) {
      return parent_canvas_->GetCanvasState();
    }
    return Canvas::GetCanvasState();
  }

 private:
  // Rasterizes path and blends the result: the scan runs serially (its cost
  // is ~1 ns/px; a draw's time lives in the blending writes at the memory
  // bandwidth wall), then the row-sorted span list is split into
  // pixel-balanced jobs blended in parallel when the admission gate passes
  // (parallel switch on, more than one thread, bounds-clip intersection at
  // least SWContext::MinParallelDrawArea()). Jobs own disjoint spans, so
  // parallel blending is bit-identical to serial.
  void RasterAndBlend(Path const& path, Matrix const& transform,
                      Rect const& clip_bounds, Paint const& paint, bool stroke);

  // Blends a precomputed span list (e.g., from the integer-rect fast path)
  // through the exact same deferred-capture / band-parallel / serial-brush
  // pipeline as RasterAndBlend.
  void BlendSpans(std::vector<Span> spans, Rect const& bounds,
                  Rect const& clip_bounds, Paint const& paint, bool stroke);

  // Attempts row-direct solid rasterization + SIMD blitting straight from
  // CoverageRowBuffer without materializing a Span vector. Returns true if
  // handled.
  bool TryRasterAndBlendDirectSolid(Path const& path, Matrix const& transform,
                                    Rect const& clip_bounds, Paint const& paint,
                                    bool stroke, bool allow_parallel_defer);

  BrushDescriptor MakeBrushDescriptor(Paint const& paint, bool stroke,
                                      Rect const& bounds);

  // Worker-safe: pure construction from the resolved descriptor plus a
  // per-job span view.
  std::unique_ptr<SWSpanBrush> CreateBrushFromDescriptor(
      const BrushDescriptor& descriptor, std::vector<Span> const& spans);

  // Worker-safe span blending: clip composition (per-row over const clip
  // data), the solid fast path, then the brush with a descriptor resolved
  // only when the fast path declines. The clip is passed explicitly: the
  // immediate path hands the current state's clip, a captured task hands
  // its draw-time snapshot (the state stack may have moved on by blend
  // time). bounds feeds the descriptor's layer-local matrices.
  void BlendBandSpans(std::vector<Span> const& raw_spans, Paint const& paint,
                      bool stroke,
                      std::shared_ptr<const RasterClip> const& clip,
                      Rect const& bounds);

  // Blends an A8 glyph mask window (already clipped to the scan window and
  // the surface edges): the run-encoded clip composes its coverage into the
  // mask per row when present, otherwise the window blends as one rect.
  // Shared by the immediate glyph path and deferred glyph-mask tasks.
  // shader_plan null = solid color_pm; non-null = gradient / image colors
  // (color_pm / global_alpha ignored).
  void BlendGlyphMaskWindow(
      const uint8_t* mask, size_t stride, int32_t x, int32_t y, int32_t width,
      int32_t height, PMColor color_pm, uint8_t global_alpha, BlendMode blend,
      std::shared_ptr<const RasterClip> const& clip,
      std::shared_ptr<const GlyphShaderPlan> const& shader_plan = {});

  // Resolves a shader / color-filter descriptor into the deferred-safe glyph
  // plan (see GlyphShaderPlan). Returns null when the configuration keeps
  // the path pipeline. Defined under SKITY_SW_ACCEL; always null otherwise.
  std::shared_ptr<const GlyphShaderPlan> MakeGlyphShaderPlan(
      BrushDescriptor const& descriptor);

  // One deferred blend of a captured draw. Tasks are pairwise disjoint in
  // pixels (a capture intersecting a pending task flushes the batch first),
  // so a batch blends in any order while staying bit-identical to the
  // op-by-op serial blend.
  struct ShapeBlendTask {
    std::vector<Span> spans;
    // Paint copy for the non-solid path (its shader / color filter
    // shared_ptrs keep every referenced object alive until the task
    // blends). Solid tasks leave it default-constructed: capture must stay
    // cheap, and the resolved fields below carry everything the solid
    // blend needs.
    Paint paint;
    BlendMode blend = BlendMode::kSrcOver;
    bool stroke = false;
    std::shared_ptr<const RasterClip> clip;
    // Solid fast path, resolved ONCE here on the replay thread - the same
    // single color resolution the serial DoBrush makes per draw. Resolving
    // at flush time instead would run the color-space machinery (shared_ptr
    // atomics on the interned sRGB) once per band slice, contended across
    // workers, which measured slower than the serial flush. No shader and
    // no color filter, so the brush fallback needs nothing else from the
    // paint.
    bool solid_resolved = false;
    Color4f solid_color{};
    PMColor solid_pm = 0;
    std::shared_ptr<ColorFilter> solid_color_filter;
    // Frozen at capture for shader / color-filter draws: the descriptor
    // folds the draw's CurrentTransform() into the gradient and image
    // inverse mappings, which differs per op - it cannot be re-derived at
    // flush time when the replay has moved on to later ops' matrices.
    BrushDescriptor descriptor;
  };

  // Deferred A8 glyph mask blend. mask points into a process-wide atlas
  // page (pages are never freed and an entry is immutable once written), so
  // the raw pointer stays valid until the task blends. shader_plan is null
  // for solid fills (color_pm / global_alpha carry the folded color); a
  // non-null plan overrides them with per-pixel gradient / image colors.
  struct GlyphMaskTask {
    const uint8_t* mask = nullptr;
    size_t stride = 0;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    PMColor color_pm = 0;
    uint8_t global_alpha = 255;
    BlendMode blend = BlendMode::kSrcOver;
    std::shared_ptr<const RasterClip> clip;
    std::shared_ptr<const GlyphShaderPlan> shader_plan;
  };

  struct PendingTask {
    enum class Kind { kShape, kGlyphMask };

    Kind kind = Kind::kShape;
    // Device-space write bounds: the paint-order guard (an overlapping
    // capture flushes first) and the flush scheduler (pixel accounting,
    // oversized-task row splitting) read it.
    Rect bounds{};
    ShapeBlendTask shape;
    GlyphMaskTask glyph_mask;
  };

  // True when a draw inside a playback scope can defer its blend into the
  // pending batch (playback scope active and the parallel executor
  // available). The scan itself always runs on the calling thread.
  bool ShouldCaptureBlend() const {
    return playback_scope_depth_ > 0 && context_->ParallelEnabled() &&
           context_->ThreadCount() > 1;
  }

  void CaptureShapeBlend(std::vector<Span> spans, ShapeBlendTask shape,
                         Rect const& blend_bounds);

  void CaptureGlyphMask(const uint8_t* mask, size_t stride, int32_t x,
                        int32_t y, int32_t width, int32_t height,
                        PMColor color_pm, uint8_t global_alpha, BlendMode blend,
                        std::shared_ptr<const GlyphShaderPlan> shader_plan);

  // Adds the just-pushed task's index to every row band its bounds span
  // (see pending_bands_).
  void RegisterPendingTask();

  // Blends every pending task and clears the batch: workers claim
  // contiguous row-band ranges and replay every task registered in their
  // bands in op order, blending only the slice inside the band. Overlapping
  // tasks share bands, so they blend sequentially in record order on one
  // worker - paint order holds by construction, with no overlap checks and
  // no flush boundaries inside the scope. Parallel when the aggregate pixel
  // count passes the admission gate; the serial fallback walks the same
  // bands, so output is bit-identical either way.
  void FlushPendingTasks();

  // Blends one span slice of a shape task (the whole span list for the
  // unsplit call). Worker-safe: reads only the task and its clip snapshot.
  void BlendShapeTaskSlice(ShapeBlendTask const& shape, Rect const& bounds,
                           const Span* spans, size_t count);

  // Blends the rows of one glyph-mask task that fall inside the band.
  void BlendGlyphTaskSlice(PendingTask const& task, int32_t band_y0,
                           int32_t band_y1);

  // Blends every slice of one task that falls inside the band rows, in the
  // order the tasks were captured (op order).
  void BlendTaskInBand(PendingTask const& task, int32_t band_y0,
                       int32_t band_y1);

  State* CurrentState() { return &state_stack_.back(); }

  void DoBrush(const SWRaster& raster, const Paint& paint, bool stroke);

  void DrawGlyphsInternal(uint32_t count, const GlyphID* glyphs,
                          const float* position_x, const float* position_y,
                          const Font& font, const Paint& paint);

  void FillGlyphs(uint32_t count, const GlyphID* glyphs,
                  const float* position_x, const float* position_y,
                  const Font& font, const Paint& paint);
  void StrokeGlyphs(uint32_t count, const GlyphID* glyphs,
                    const float* position_x, const float* position_y,
                    const Font& font, const Paint& paint);

  template <typename Draw>
  void DrawFiltered(const Rect& bounds, const Paint& paint, Draw draw);

  void HandleFilter(uint32_t count, const GlyphID* glyphs,
                    const float* position_x, const float* position_y,
                    const Font& font, const Paint& paint);

  void HandleFilter(Path const& path, Paint const& paint);

  LayerState* PeekLayerStack();

  std::unique_ptr<LayerState> PopLayerStack();

  LayerState* GenerateLayer(Rect const& rel_bounds, Rect const& log_bounds,
                            Vec2 const& offset);

  void OnLayerRestore();

  std::unique_ptr<SWCanvas> CreateSubCanvas(Bitmap* bitmap, const Vec2& offset);

  const Rect& GetGlobalClipBounds() const override {
    if (parent_canvas_) {
      return parent_canvas_->GetGlobalClipBounds();
    }
    return Canvas::GetGlobalClipBounds();
  }

  Rect GetScanClipBounds() const {
    Rect clip_bounds = GetGlobalClipBounds();
    clip_bounds.Offset(-global_offset_.x, -global_offset_.y);
    // Keep the scan window inside the device even with no clip: unclipped
    // paths (or coordinates inflated before the perspective fold) would
    // otherwise overflow the rasterizer's 16.16 fixed-point scan range.
    clip_bounds.Intersect(Rect::MakeWH(static_cast<float>(bitmap_->Width()),
                                       static_cast<float>(bitmap_->Height())));
    if (const auto& clip = state_stack_.back().clip) {
      // The resolved clip bounds bound every scan and blit window.
      clip_bounds.Intersect(clip->bounds);
    }
    return clip_bounds;
  }

  bool IsDrawingLayer() const {
    if (parent_canvas_) {
      return parent_canvas_->drawing_layer_;
    }
    return drawing_layer_;
  }

  void SetDrawingLayer(bool drawing_layer) {
    if (parent_canvas_) {
      parent_canvas_->drawing_layer_ = drawing_layer;

    } else {
      drawing_layer_ = drawing_layer;
    }
  }

  Matrix CurrentTransform() {
    Matrix transform = Matrix::Translate(-global_offset_.x, -global_offset_.y) *
                       GetTotalMatrix();
    // A projective CTM whose w row is constant (independent of x/y) has an
    // exact affine equivalent on the z=0 drawing plane: fold it in here so
    // every consumer - the rasterizer's path transform, the brush texture
    // and gradient inverse mappings - sees plain affine coordinates
    // instead of glm's homogeneous (w-scaled) results. Truly projective
    // CTMs (w depends on x/y) are left untouched; the software pipeline
    // has no per-pixel divide for those yet.
    const float w_x = transform[0][3];
    const float w_y = transform[1][3];
    const float w_w = transform[3][3];
    if (w_x == 0.f && w_y == 0.f && w_w != 0.f && w_w != 1.f) {
      const float inv_w = 1.f / w_w;
      for (int col = 0; col < 4; col++) {
        transform[col][0] *= inv_w;
        transform[col][1] *= inv_w;
      }
      // The z row/column carries no 2D information (points live on z=0 and
      // nothing consumes the z output), but a non-standard z row would skew
      // glm's full inverse into the 2x3 consumers (MapPoint): normalize it.
      transform[2][0] = 0.f;
      transform[2][1] = 0.f;
      transform[2][2] = 1.f;
      transform[2][3] = 0.f;
      transform[0][2] = 0.f;
      transform[1][2] = 0.f;
      transform[3][2] = 0.f;
      transform[0][3] = 0.f;
      transform[1][3] = 0.f;
      transform[3][3] = 1.f;
    }
    return transform;
  }

 private:
  Bitmap* bitmap_;
  // Process-wide renderer configuration (accel / parallel switches); read
  // per draw so runtime toggles take effect without recreating the canvas.
  SWContext* context_ = SWContext::Get();
  // TODO(tangruiwen) state can use copy on write time template
  std::vector<State> state_stack_;
  std::vector<std::unique_ptr<LayerState>> layer_stack_;
  SWCanvas* parent_canvas_ = nullptr;
  Vec2 global_offset_ = Vec2{0.f, 0.f};
  bool drawing_layer_ = false;
  // Holds the target-resolved blend filter for the in-flight brush; brushes
  // keep a raw pointer, so the replacement must outlive GenerateBrush.
  std::shared_ptr<ColorFilter> resolved_color_filter_;
  // Deferred-blend batch state (see ShouldCaptureBlend/FlushPendingTasks).
  uint32_t playback_scope_depth_ = 0;
  std::vector<PendingTask> pending_tasks_;
  size_t pending_task_bytes_ = 0;
  // Band replay index: pending task indexes bucketed into row bands of
  // kBlendBandRows device rows, in op order per band. A flush worker owns
  // contiguous bands and replays their task lists in order, blending only
  // the slice inside the band rows - overlapping tasks share a band and
  // blend sequentially on one worker, preserving paint order. Cleared on
  // every flush.
  static constexpr int32_t kBlendBandRows = 32;
  std::vector<std::vector<uint32_t>> pending_bands_;
};

}  // namespace skity

#endif  // SRC_RENDER_SW_SW_CANVAS_HPP
