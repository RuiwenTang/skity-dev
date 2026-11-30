// Copyright 2006 The Android Open Source Project.
// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_RENDER_SW_SW_RASTER_HPP
#define SRC_RENDER_SW_SW_RASTER_HPP

#include <array>
#include <glm/glm.hpp>
#include <limits>
#include <skity/graphic/path.hpp>
#include <vector>

#include "src/render/sw/sw_coverage_row_buffer.hpp"
#include "src/render/sw/sw_edge.hpp"
#include "src/render/sw/sw_subpixel.hpp"

namespace skity {

void WalkEdges(SWEdge* prev_head, SWEdge* next_tail,
               Path::PathFillType fill_type, CoverageRowBuffer* buffer,
               int start_y, int stop_y, SWFixed left_clip, SWFixed right_clip);

class SWRaster {
 public:
  constexpr static Rect kCullRect = Rect::MakeLTRB(-1E9F, -1E9F, 1E9F, 1E9F);
  void SetEvenOdd(bool even_odd) { even_odd_ = even_odd; }
  void RastePath(Path const& path, Matrix const& transform,
                 const Rect& clip_bounds = kCullRect);

  // Split interface for band parallelism. PrepareEdges builds and sorts the
  // edge table once (the transform/flatten/build front half of RastePath);
  // FinishSpans scans it as a single band, bit-identical to the serial
  // RastePath; PartitionBands + ScanBand scan it as N disjoint integer
  // y-bands instead. Bands own disjoint device rows, so their spans and the
  // blending consuming them need no synchronization. Edges crossing a band
  // boundary are cloned and cut at the boundary (lines resume at the exact
  // linear interpolation, quads replay their forward-difference segments),
  // so every band owns a fully independent edge list.
  void PrepareEdges(Path const& path, Matrix const& transform,
                    const Rect& clip_bounds = kCullRect);
  void FinishSpans();
  // Splits the prepared edge table into at most band_count disjoint y-bands
  // (a band never holds fewer than kMinBandRows scan rows) and returns the
  // actual band count; 0 means "not worth splitting", the caller should use
  // FinishSpans. Drains the prepared edge table.
  uint32_t PartitionBands(uint32_t band_count);
  void ScanBand(uint32_t index);
  uint32_t BandCount() const { return band_spans_.size(); }
  std::vector<Span> const& BandSpans(uint32_t index) const {
    return band_spans_[index];
  }

  std::vector<Span> const& CurrentSpans() const { return spans_; }

  Rect GetBounds() const { return bounds_; }

  Path::PathFillType GetFillType() const { return fill_type_; }

 private:
  bool even_odd_;
  std::vector<Span> spans_;
  Rect bounds_;
  // Prepared-edge state (PrepareEdges / PartitionBands / ScanBand).
  Path::PathFillType fill_type_ = Path::PathFillType::kWinding;
  Rect scan_bounds_;
  int scan_start_y_ = 0;
  int scan_stop_y_ = 0;
  SWFixed left_bound_ = 0;
  SWFixed right_bound_ = 0;
  std::vector<std::unique_ptr<SWEdge>> edges_;
  std::vector<int> band_tops_;
  std::vector<std::vector<std::unique_ptr<SWEdge>>> band_edges_;
  std::vector<std::vector<Span>> band_spans_;
};
}  // namespace skity

#endif  // SRC_RENDER_SW_SW_RASTER_HPP
