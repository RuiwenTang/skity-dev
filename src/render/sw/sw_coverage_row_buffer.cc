// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "src/render/sw/sw_coverage_row_buffer.hpp"

#include <algorithm>
#include <cstring>

#ifdef SKITY_SW_ACCEL
#include "src/render/sw/accel/sw_accel.hpp"
#endif

namespace skity {

CoverageRowBuffer::CoverageRowBuffer(int left, int width, int top,
                                     const RowSink* sink, bool use_simd)
    : use_simd_(use_simd),
      left_(left),
      width_(width > 0 ? width : 0),
      top_(top),
      min_x_(width > 0 ? width : 0),
      max_x_(0) {
  if (sink != nullptr) {
    sink_ = *sink;
  }
}

void CoverageRowBuffer::EnsureDenseRow() {
  if (row_initialized_) {
    return;
  }
  if (width_ <= kInlineRowWidth) {
    row_ = inline_row_;
  } else {
    heap_row_.resize(static_cast<size_t>(width_));
    row_ = heap_row_.data();
  }
  if (width_ > 0) {
    std::memset(row_, 0, static_cast<size_t>(width_) * sizeof(uint16_t));
  }
  row_initialized_ = true;
}

void CoverageRowBuffer::PushDirectRun(const Span& run) {
  if (!using_heap_direct_) {
    if (inline_direct_count_ < kInlineDirectRuns) {
      inline_direct_[inline_direct_count_++] = run;
      return;
    }
    heap_direct_.assign(inline_direct_, inline_direct_ + inline_direct_count_);
    using_heap_direct_ = true;
  }
  heap_direct_.push_back(run);
}

Span* CoverageRowBuffer::DirectRunsData() {
  return using_heap_direct_ ? heap_direct_.data() : inline_direct_;
}

size_t CoverageRowBuffer::DirectRunsSize() const {
  return using_heap_direct_ ? heap_direct_.size() : inline_direct_count_;
}

void CoverageRowBuffer::ClearDirectRuns() {
  if (using_heap_direct_) {
    heap_direct_.clear();
  } else {
    inline_direct_count_ = 0;
  }
  direct_lo_ = 0;
  direct_hi_ = 0;
}

void CoverageRowBuffer::AddDirectRun(int x, int y, int len, uint8_t alpha) {
  if (len <= 0 || alpha == 0 || y < top_) {
    return;
  }
  if (y != curr_y_) {
    SwitchRow(y);
  }
  const size_t n_direct = DirectRunsSize();
  // Runs of one row are emitted in ascending x; merge with the previous run
  // when it is directly adjacent and has equal coverage.
  if (n_direct > 0) {
    Span& last = DirectRunsData()[n_direct - 1];
    if (last.cover == alpha && last.x + last.len == x) {
      last.len += len;
      direct_hi_ = std::max(direct_hi_, x + len);
      return;
    }
  }
  // Blending the same pixel twice darkens the output (SrcOver is not
  // idempotent), so any overlap must be summed into the dense accumulator
  // before emission. Two sources exist: a direct run overlapping the dense
  // dirty extent, and two direct runs overlapping each other (the walker can
  // emit several full-alpha trapezoid pieces into one device row that share
  // an edge pixel). The extent prechecks keep the common non-overlapping
  // path - including the per-pixel AAA emission loop, which walks strictly
  // left to right - at O(1).
  if (max_x_ > min_x_ && x < left_ + max_x_ && x + len > left_ + min_x_) {
    AddRun(x, y, len, alpha);
    return;
  }
  if (n_direct > 0 && x < direct_hi_ && x + len > direct_lo_) {
    FoldDirectRunsIntoDense();
    AddRun(x, y, len, alpha);
    return;
  }
  PushDirectRun(Span{x, y, len, alpha});
  if (n_direct == 0) {
    direct_lo_ = x;
    direct_hi_ = x + len;
  } else {
    direct_lo_ = std::min(direct_lo_, x);
    direct_hi_ = std::max(direct_hi_, x + len);
  }
}

void CoverageRowBuffer::AddDirectAlphas(int x, int y, const uint8_t* alphas,
                                        int len) {
  if (len <= 0 || y < top_) {
    return;
  }
  if (sink_.emit_alphas != nullptr && len >= 4) {
    AddAlphas(x, y, alphas, len);
    return;
  }
  for (int i = 0; i < len; ++i) {
    if (alphas[i] != 0) {
      AddDirectRun(x + i, y, 1, alphas[i]);
    }
  }
}

void CoverageRowBuffer::AddRun(int x, int y, int len, uint8_t alpha) {
  if (len <= 0 || alpha == 0 || y < top_) {
    return;
  }
  if (y != curr_y_) {
    SwitchRow(y);
  }
  const int32_t begin = std::max<int32_t>(x, left_);
  const int32_t end = std::min<int32_t>(x + len, left_ + width_);
  if (begin >= end) {
    return;
  }
  // Dense coverage arriving on top of already-appended direct runs folds
  // them into the accumulator so the flush emits one span per pixel (see
  // AddDirectRun).
  if (DirectRunsSize() > 0 && begin < direct_hi_ && end > direct_lo_) {
    FoldDirectRunsIntoDense();
  }
  EnsureDenseRow();
  const int32_t count = end - begin;
  uint16_t* dst = row_ + (begin - left_);
  bool simd_done = false;
#ifdef SKITY_SW_ACCEL
  if (use_simd_ && count >= 16) {
    sw_accel::AddCoverageRun(dst, static_cast<size_t>(count), alpha);
    simd_done = true;
  }
#endif
  if (!simd_done) {
    for (int32_t i = 0; i < count; i++) {
      dst[i] = static_cast<uint16_t>(dst[i] + alpha);
    }
  }
  min_x_ = std::min(min_x_, begin - left_);
  max_x_ = std::max(max_x_, end - left_);
}

void CoverageRowBuffer::AddAlphas(int x, int y, const uint8_t* alphas,
                                  int len) {
  if (len <= 0 || y < top_) {
    return;
  }
  if (y != curr_y_) {
    SwitchRow(y);
  }
  const int32_t begin = std::max<int32_t>(x, left_);
  const int32_t end = std::min<int32_t>(x + len, left_ + width_);
  if (begin >= end) {
    return;
  }
  // Same direct-run fold as AddRun.
  if (DirectRunsSize() > 0 && begin < direct_hi_ && end > direct_lo_) {
    FoldDirectRunsIntoDense();
  }
  EnsureDenseRow();
  const int32_t count = end - begin;
  uint16_t* dst = row_ + (begin - left_);
  const uint8_t* src = alphas + (begin - x);
  bool simd_done = false;
#ifdef SKITY_SW_ACCEL
  if (use_simd_ && count >= 16) {
    sw_accel::AddCoverageAlphas(dst, src, static_cast<size_t>(count));
    simd_done = true;
  }
#endif
  if (!simd_done) {
    for (int32_t i = 0; i < count; i++) {
      uint8_t alpha = src[i];
      if (alpha != 0) {
        dst[i] = static_cast<uint16_t>(dst[i] + alpha);
      }
    }
  }
  min_x_ = std::min(min_x_, begin - left_);
  max_x_ = std::max(max_x_, end - left_);
}

void CoverageRowBuffer::FoldDirectRunsIntoDense() {
  EnsureDenseRow();
  const Span* runs = DirectRunsData();
  const size_t n_direct = DirectRunsSize();
  for (size_t r = 0; r < n_direct; r++) {
    const Span& run = runs[r];
    const int32_t begin = std::max<int32_t>(run.x, left_);
    const int32_t end = std::min<int32_t>(run.x + run.len, left_ + width_);
    if (begin < end) {
      const int32_t count = end - begin;
      uint16_t* dst = row_ + (begin - left_);
      bool simd_done = false;
#ifdef SKITY_SW_ACCEL
      if (use_simd_ && count >= 16) {
        sw_accel::AddCoverageRun(dst, static_cast<size_t>(count),
                                 static_cast<uint8_t>(run.cover));
        simd_done = true;
      }
#endif
      if (!simd_done) {
        for (int32_t i = 0; i < count; i++) {
          dst[i] = static_cast<uint16_t>(dst[i] + run.cover);
        }
      }
      min_x_ = std::min(min_x_, begin - left_);
      max_x_ = std::max(max_x_, end - left_);
    }
  }
  ClearDirectRuns();
}

void CoverageRowBuffer::Finish() {
  if (curr_y_ != SW_NaN32) {
    FlushRow();
    ClearDirectRuns();
    if (max_x_ > min_x_) {
      std::memset(row_ + min_x_, 0,
                  static_cast<size_t>(max_x_ - min_x_) * sizeof(uint16_t));
      min_x_ = width_;
      max_x_ = 0;
    }
    curr_y_ = SW_NaN32;
  }
}

std::vector<Span> CoverageRowBuffer::TakeSpans() {
  Finish();
  return std::move(spans_);
}

void CoverageRowBuffer::SwitchRow(int y) {
  if (curr_y_ != SW_NaN32) {
    FlushRow();
    ClearDirectRuns();
    // Clear only the dirty extent so the next row starts at zero.
    if (max_x_ > min_x_) {
      std::memset(row_ + min_x_, 0,
                  static_cast<size_t>(max_x_ - min_x_) * sizeof(uint16_t));
      min_x_ = width_;
      max_x_ = 0;
    }
  }
  curr_y_ = y;
}

void CoverageRowBuffer::EmitSpan(int x, int y, int len, uint8_t cover) {
  // Dense segments and direct runs are emitted in ascending x; merge into
  // the previous span when adjacent with equal coverage.
  if (!spans_.empty()) {
    Span& last = spans_.back();
    if (last.y == y && last.cover == cover && last.x + last.len == x) {
      last.len += len;
      return;
    }
  }
  spans_.push_back(Span{x, y, len, cover});
}

void CoverageRowBuffer::FlushRowToSink() {
  const Span* runs = DirectRunsData();
  const size_t n_direct = DirectRunsSize();
  if (max_x_ <= min_x_) {
    for (size_t r = 0; r < n_direct; r++) {
      sink_.emit_span(sink_.ctx, runs[r].x, runs[r].y, runs[r].len,
                      static_cast<uint8_t>(runs[r].cover));
    }
    return;
  }

  const int32_t dense_len = max_x_ - min_x_;
  const int32_t dense_x0 = left_ + min_x_;
  size_t run_index = 0;
  // Emit direct runs strictly left of the dense dirty extent.
  while (run_index < n_direct && runs[run_index].x < dense_x0) {
    const Span& run = runs[run_index++];
    sink_.emit_span(sink_.ctx, run.x, run.y, run.len,
                    static_cast<uint8_t>(run.cover));
  }

  if (sink_.emit_alphas != nullptr) {
    uint8_t inline_clamped[kInlineRowWidth];
    std::vector<uint8_t> heap_clamped;
    uint8_t* clamped = inline_clamped;
    if (dense_len > kInlineRowWidth) {
      heap_clamped.resize(static_cast<size_t>(dense_len));
      clamped = heap_clamped.data();
    }
    bool simd_done = false;
#ifdef SKITY_SW_ACCEL
    if (use_simd_ && dense_len >= 16) {
      sw_accel::ClampCoverageRow(row_ + min_x_, clamped,
                                 static_cast<size_t>(dense_len));
      simd_done = true;
    }
#endif
    if (!simd_done) {
      for (int32_t i = 0; i < dense_len; i++) {
        const uint16_t v = row_[min_x_ + i];
        clamped[i] = v >= 255 ? 255 : static_cast<uint8_t>(v);
      }
    }

    int32_t i = 0;
    while (i < dense_len) {
      while (i < dense_len && clamped[i] == 0) {
        i++;
      }
      if (i >= dense_len) {
        break;
      }
      // Route long solid-255 runs through emit_span so opaque fills skip
      // destination reads entirely.
      if (clamped[i] == 255) {
        int32_t j = i + 1;
        while (j < dense_len && clamped[j] == 255) {
          j++;
        }
        if (j - i >= 8) {
          sink_.emit_span(sink_.ctx, dense_x0 + i, curr_y_, j - i, 255);
          i = j;
          continue;
        }
      }
      // Collect a contiguous AA/partial-alpha mask run; stop on a gap of >= 4
      // zeros (e.g. hollow stroke interior) or an opaque run of >= 8 pixels.
      const int32_t start = i;
      int32_t end = i + 1;
      i++;
      while (i < dense_len) {
        if (clamped[i] == 0) {
          int32_t z = i + 1;
          while (z < dense_len && clamped[z] == 0 && z - i < 4) {
            z++;
          }
          if (z - i >= 4 || z >= dense_len) {
            i = z;
            break;
          }
          i = z;
          continue;
        }
        if (clamped[i] == 255) {
          int32_t o = i + 1;
          while (o < dense_len && clamped[o] == 255 && o - i < 8) {
            o++;
          }
          if (o - i >= 8) {
            break;
          }
          end = o;
          i = o;
          continue;
        }
        end = i + 1;
        i++;
      }
      const int32_t run_len = end - start;
      if (run_len == 1) {
        sink_.emit_span(sink_.ctx, dense_x0 + start, curr_y_, 1,
                        clamped[start]);
      } else {
        sink_.emit_alphas(sink_.ctx, dense_x0 + start, curr_y_, clamped + start,
                          run_len);
      }
    }
  } else {
    int32_t i = min_x_;
    while (i < max_x_) {
      while (i < max_x_ && row_[i] == 0) {
        i++;
      }
      if (i >= max_x_) {
        break;
      }
      const uint16_t value = row_[i];
      const uint8_t cover = value >= 255 ? 255 : static_cast<uint8_t>(value);
      const int32_t start = i;
      i++;
      while (i < max_x_) {
        const uint16_t next = row_[i];
        if (next == 0) {
          break;
        }
        const uint8_t next_cover =
            next >= 255 ? 255 : static_cast<uint8_t>(next);
        if (next_cover != cover) {
          break;
        }
        i++;
      }
      sink_.emit_span(sink_.ctx, left_ + start, curr_y_, i - start, cover);
    }
  }

  while (run_index < n_direct) {
    const Span& run = runs[run_index++];
    sink_.emit_span(sink_.ctx, run.x, run.y, run.len,
                    static_cast<uint8_t>(run.cover));
  }
}

void CoverageRowBuffer::FlushRow() {
  if (curr_y_ == SW_NaN32) {
    return;
  }
  if (sink_.emit_span != nullptr) {
    FlushRowToSink();
    return;
  }
  // Merge the dense dirty extent and the direct runs, both ascending in x,
  // into spans_. Direct runs win ties to keep the legacy emission order.
  //
  // Fast path: rows without dense contributions (the common case for opaque
  // fills) are appended in bulk; merging into spans_ is impossible across
  // rows.
  const Span* runs = DirectRunsData();
  const size_t n_direct = DirectRunsSize();
  if (max_x_ <= min_x_) {
    spans_.insert(spans_.end(), runs, runs + n_direct);
    return;
  }
  size_t run_index = 0;
  int32_t i = min_x_;
  while (true) {
    // Next dense run start (skipping zeros) or end-of-extent.
    while (i < max_x_ && row_[i] == 0) {
      i++;
    }
    if (i >= max_x_) {
      for (; run_index < n_direct; run_index++) {
        const Span& run = runs[run_index];
        EmitSpan(run.x, run.y, run.len, static_cast<uint8_t>(run.cover));
      }
      break;
    }
    // Take the direct run first while it starts before the dense segment.
    if (run_index < n_direct && runs[run_index].x <= left_ + i) {
      const Span& run = runs[run_index];
      EmitSpan(run.x, run.y, run.len, static_cast<uint8_t>(run.cover));
      run_index++;
      continue;
    }
    // Emit one constant segment of the dense extent.
    uint16_t value = row_[i];
    uint8_t cover = value >= 255 ? 255 : static_cast<uint8_t>(value);
    int32_t start = i;
    i++;
    while (i < max_x_) {
      uint16_t next = row_[i];
      if (next == 0) {
        break;
      }
      uint8_t next_cover = next >= 255 ? 255 : static_cast<uint8_t>(next);
      if (next_cover != cover) {
        break;
      }
      i++;
    }
    EmitSpan(left_ + start, curr_y_, i - start, cover);
  }
}

}  // namespace skity
