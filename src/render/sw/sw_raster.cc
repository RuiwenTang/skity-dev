// Copyright 2006 The Android Open Source Project.
// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "src/render/sw/sw_raster.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <skity/geometry/stroke.hpp>

#include "src/logging.hpp"
#include "src/render/sw/sw_coverage_row_buffer.hpp"
#include "src/tracing.hpp"

namespace skity {

static Alpha get_partial_alpha(Alpha alpha, SWFixed partialHeight) {
  return static_cast<Alpha>(SWFixedRoundToInt(alpha * partialHeight));
}

static Alpha get_partial_alpha(Alpha alpha, Alpha fullAlpha) {
  return (alpha * fullAlpha) >> 8;
}

static void update_next_next_y(SWFixed y, SWFixed next_y,
                               SWFixed* next_next_y) {
  *next_next_y = y > next_y && y < *next_next_y ? y : *next_next_y;
}

static void check_intersection(const SWEdge* edge, SWFixed next_y,
                               SWFixed* next_next_y) {
  if (edge->prev->prev && edge->prev->x + edge->prev->dx > edge->x + edge->dx) {
    *next_next_y = next_y + (SW_Fixed1 >> SWEdge::kDefaultAccuracy);
  }
}

static inline void remove_edge(SWEdge* edge) {
  edge->prev->next = edge->next;
  edge->next->prev = edge->prev;
}

static inline void insert_edge_after(SWEdge* edge, SWEdge* after_me) {
  edge->prev = after_me;
  edge->next = after_me->next;
  after_me->next->prev = edge;
  after_me->next = edge;
}

void backward_insert_edge_based_on_x(SWEdge* edge) {
  SWFixed x = edge->x;
  SWEdge* prev = edge->prev;
  while (prev->prev && prev->x > x) {
    prev = prev->prev;
  }
  if (prev->next != edge) {
    remove_edge(edge);
    insert_edge_after(edge, prev);
  }
}

// Start from the right side, searching backwards for the point to begin the
// new edge list insertion, marching forwards from here. The implementation
// could have started from the left of the prior insertion, and search to the
// right, or with some additional caching, binary search the starting point.
// More work could be done to determine optimal new edge insertion.
SWEdge* backward_insert_start(SWEdge* prev, SWFixed x) {
  while (prev->prev && prev->x > x) {
    prev = prev->prev;
  }
  return prev;
}

static void insert_new_edges(SWEdge* newEdge, SWFixed y, SWFixed* next_next_y) {
  if (newEdge->upper_y > y) {
    update_next_next_y(newEdge->upper_y, y, next_next_y);
    return;
  }
  SWEdge* prev = newEdge->prev;
  if (prev->x <= newEdge->x) {
    while (newEdge->upper_y <= y) {
      check_intersection(newEdge, y, next_next_y);
      update_next_next_y(newEdge->lower_y, y, next_next_y);
      newEdge = newEdge->next;
    }
    update_next_next_y(newEdge->upper_y, y, next_next_y);
    return;
  }
  // find first x pos to insert
  SWEdge* start = backward_insert_start(prev, newEdge->x);
  // insert the lot, fixing up the links as we go
  do {
    SWEdge* next = newEdge->next;
    do {
      if (start->next == newEdge) {
        goto nextEdge;
      }
      SWEdge* after = start->next;
      if (after->x >= newEdge->x) {
        break;
      }
      DEBUG_CHECK(start != after);
      start = after;
    } while (true);
    remove_edge(newEdge);
    insert_edge_after(newEdge, start);
  nextEdge:
    check_intersection(newEdge, y, next_next_y);
    update_next_next_y(newEdge->lower_y, y, next_next_y);
    start = newEdge;
    newEdge = next;
  } while (newEdge->upper_y <= y);
  update_next_next_y(newEdge->upper_y, y, next_next_y);
}

static Alpha fixed_to_alpha(SWFixed f) { return get_partial_alpha(0xFF, f); }

// Suppose that line (l1, y)-(r1, y+1) intersects with (l2, y)-(r2, y+1),
// approximate (very coarsely) the x coordinate of the intersection.
static SWFixed approximate_intersection(SWFixed l1, SWFixed r1, SWFixed l2,
                                        SWFixed r2) {
  if (l1 > r1) {
    std::swap(l1, r1);
  }
  if (l2 > r2) {
    std::swap(l2, r2);
  }
  return (std::max(l1, l2) + std::min(r1, r2)) / 2;
}

// Return the alpha of a trapezoid whose height is 1
static Alpha trapezoid_to_alpha(SWFixed l1, SWFixed l2) {
  DEBUG_CHECK(l1 >= 0 && l2 >= 0);
  SWFixed area = (l1 + l2) / 2;
  return static_cast<Alpha>(area >> 8);
}

// The alpha of right-triangle (a, a*b)
static Alpha partial_triangle_to_alpha(SWFixed a, SWFixed b) {
  DEBUG_CHECK(a <= SW_Fixed1);
  // Approximating...
  // SWFixed area = SWFixedMul(a, SWFixedMul(a,b)) / 2;
  SWFixed area = (a >> 11) * (a >> 11) * (b >> 11);
  return static_cast<Alpha>((area >> 8) & 0xFF);
}

// Scales a partial-triangle alpha by the sub-scanline height. Matches the
// legacy direct-emission path which skipped the multiplication at full alpha.
static inline Alpha scale_partial_alpha(Alpha alpha, Alpha fullAlpha) {
  return fullAlpha == 0xFF ? alpha : get_partial_alpha(alpha, fullAlpha);
}

static void blit_single_alpha(CoverageRowBuffer* buffer, int y, int x,
                              Alpha alpha, Alpha fullAlpha) {
  alpha = scale_partial_alpha(alpha, fullAlpha);
  if (fullAlpha == 0xFF) {
    buffer->AddDirectRun(x, y, 1, alpha);
  } else {
    buffer->AddRun(x, y, 1, alpha);
  }
}

static void blit_two_alphas(CoverageRowBuffer* buffer, int y, int x, Alpha a1,
                            Alpha a2, Alpha fullAlpha) {
  // The raw a1/a2 are already expressed per sub-scanline slice by the
  // caller's geometry, and the legacy accumulator received them unscaled on
  // both paths (the direct path is unscaled too; scale_partial_alpha would
  // be a no-op there). Scaling them for the accumulated path halved the
  // coverage of diagonal stroke edges - the ClipPathDifference golden
  // regression - so they pass through untouched, exactly like the legacy
  // SpanBuilder sink.
  if (fullAlpha == 0xFF) {
    buffer->AddDirectRun(x, y, 1, a1);
    buffer->AddDirectRun(x + 1, y, 1, a2);
  } else {
    buffer->AddRun(x, y, 1, a1);
    buffer->AddRun(x + 1, y, 1, a2);
  }
}

static void blit_full_alpha(CoverageRowBuffer* buffer, int y, int x, int len,
                            Alpha fullAlpha) {
  if (fullAlpha == 0xFF) {
    buffer->AddDirectRun(x, y, len, fullAlpha);
  } else {
    buffer->AddRun(x, y, len, fullAlpha);
  }
}

// Here we always send in l < SW_Fixed1, and the first alpha we want to
// compute is alphas[0]
static void compute_alpha_above_line(Alpha* alphas, SWFixed l, SWFixed r,
                                     SWFixed dY, Alpha fullAlpha) {
  DEBUG_CHECK(l <= r);
  DEBUG_CHECK(l >> 16 == 0);
  int R = SWFixedCeilToInt(r);
  if (R == 0) {
    return;
  } else if (R == 1) {
    alphas[0] = get_partial_alpha(((R << 17) - l - r) >> 9, fullAlpha);
  } else {
    SWFixed first =
        SW_Fixed1 - l;  // horizontal edge length of the left-most triangle
    SWFixed last =
        r -
        ((R - 1) << 16);  // horizontal edge length of the right-most triangle
    SWFixed firstH =
        SWFixedMul(first, dY);  // vertical edge of the left-most triangle
    alphas[0] = SWFixedMul(first, firstH) >> 9;  // triangle alpha
    SWFixed alpha16 = firstH + (dY >> 1);        // rectangle plus triangle
    for (int i = 1; i < R - 1; ++i) {
      alphas[i] = alpha16 >> 8;
      alpha16 += dY;
    }
    alphas[R - 1] = fullAlpha - partial_triangle_to_alpha(last, dY);
  }
}

// Here we always send in l < SW_Fixed1, and the first alpha we want to
// compute is alphas[0]
static void compute_alpha_below_line(Alpha* alphas, SWFixed l, SWFixed r,
                                     SWFixed dY, Alpha fullAlpha) {
  DEBUG_CHECK(l <= r);
  DEBUG_CHECK(l >> 16 == 0);
  int R = SWFixedCeilToInt(r);
  if (R == 0) {
    return;
  } else if (R == 1) {
    alphas[0] = get_partial_alpha(trapezoid_to_alpha(l, r), fullAlpha);
  } else {
    SWFixed first =
        SW_Fixed1 - l;  // horizontal edge length of the left-most triangle
    SWFixed last =
        r -
        ((R - 1) << 16);  // horizontal edge length of the right-most triangle
    SWFixed lastH =
        SWFixedMul(last, dY);  // vertical edge of the right-most triangle
    alphas[R - 1] = SWFixedMul(last, lastH) >> 9;  // triangle alpha
    SWFixed alpha16 = lastH + (dY >> 1);           // rectangle plus triangle
    for (int i = R - 2; i > 0; i--) {
      alphas[i] = (alpha16 >> 8) & 0xFF;
      alpha16 += dY;
    }
    alphas[0] = fullAlpha - partial_triangle_to_alpha(first, dY);
  }
}

static void blit_aaa_trapezoid_row(CoverageRowBuffer* buffer, int y, SWFixed ul,
                                   SWFixed ur, SWFixed ll, SWFixed lr,
                                   SWFixed lDY, SWFixed rDY, Alpha fullAlpha) {
  int L = SWFixedFloorToInt(ul), R = SWFixedCeilToInt(lr);
  int len = R - L;
  if (len == 1) {
    Alpha alpha = trapezoid_to_alpha(ur - ul, lr - ll);
    blit_single_alpha(buffer, y, L, alpha, fullAlpha);
    return;
  }

  const int kQuickLen = 31;
  Alpha quickMemory[(kQuickLen + 1) * 2];
  Alpha* alphas;
  std::vector<Alpha> heapAlphas;

  if (len <= kQuickLen) {
    alphas = quickMemory;
  } else {
    heapAlphas.resize(static_cast<size_t>(len + 1) * 2);
    alphas = heapAlphas.data();
  }

  Alpha* tempAlphas = alphas + len + 1;

  for (int i = 0; i < len; ++i) {
    alphas[i] = fullAlpha;
  }

  int uL = SWFixedFloorToInt(ul);
  int lL = SWFixedCeilToInt(ll);
  if (uL + 2 == lL) {  // We only need to compute two triangles, accelerate
                       // this special case
    SWFixed first = SWIntToFixed(uL) + SW_Fixed1 - ul;
    SWFixed second = ll - ul - first;
    Alpha a1 = fullAlpha - partial_triangle_to_alpha(first, lDY);
    Alpha a2 = partial_triangle_to_alpha(second, lDY);
    alphas[0] = alphas[0] > a1 ? alphas[0] - a1 : 0;
    alphas[1] = alphas[1] > a2 ? alphas[1] - a2 : 0;
  } else {
    compute_alpha_below_line(tempAlphas + uL - L, ul - SWIntToFixed(uL),
                             ll - SWIntToFixed(uL), lDY, fullAlpha);
    for (int i = uL; i < lL; ++i) {
      if (alphas[i - L] > tempAlphas[i - L]) {
        alphas[i - L] -= tempAlphas[i - L];
      } else {
        alphas[i - L] = 0;
      }
    }
  }

  int uR = SWFixedFloorToInt(ur);
  int lR = SWFixedCeilToInt(lr);
  if (uR + 2 == lR) {  // We only need to compute two triangles, accelerate
                       // this special case
    SWFixed first = SWIntToFixed(uR) + SW_Fixed1 - ur;
    SWFixed second = lr - ur - first;
    Alpha a1 = partial_triangle_to_alpha(first, rDY);
    Alpha a2 = fullAlpha - partial_triangle_to_alpha(second, rDY);
    alphas[len - 2] = alphas[len - 2] > a1 ? alphas[len - 2] - a1 : 0;
    alphas[len - 1] = alphas[len - 1] > a2 ? alphas[len - 1] - a2 : 0;
  } else {
    compute_alpha_above_line(tempAlphas + uR - L, ur - SWIntToFixed(uR),
                             lr - SWIntToFixed(uR), rDY, fullAlpha);
    for (int i = uR; i < lR; ++i) {
      if (alphas[i - L] > tempAlphas[i - L]) {
        alphas[i - L] -= tempAlphas[i - L];
      } else {
        alphas[i - L] = 0;
      }
    }
  }

  if (fullAlpha == 0xFF) {
    for (int i = 0; i < len; ++i) {
      if (alphas[i] != 0) {
        buffer->AddDirectRun(L + i, y, 1, alphas[i]);
      }
    }
  } else {
    buffer->AddAlphas(L, y, alphas, len);
  }
}

static void blit_trapezoid_row(CoverageRowBuffer* buffer, int y, SWFixed ul,
                               SWFixed ur, SWFixed ll, SWFixed lr, SWFixed lDY,
                               SWFixed rDY, Alpha fullAlpha) {
  DEBUG_CHECK(lDY >= 0 &&
              rDY >= 0);  // We should only send in the absolte value

  // "ul > ur" is invalid
  if (ul > ur) {
    return;
  }

  // Edge crosses. Approximate it. This should only happend due to precision
  // limit, so the approximation could be very coarse.
  if (ll > lr) {
    ll = lr = approximate_intersection(ul, ll, ur, lr);
  }

  if (ul == ur && ll == lr) {
    return;  // empty trapzoid
  }

  // The swap here will not affect the final calculation result, but it can
  // simplify the logic. After the swap, ul <= ll, lr <= ur
  if (ul > ll) {
    std::swap(ul, ll);
  }
  if (ur > lr) {
    std::swap(ur, lr);
  }

  // ceil left bottm
  SWFixed joinLeft = SWFixedCeilToFixed(ll);
  // floor right top
  SWFixed joinRite = SWFixedFloorToFixed(ur);
  if (joinLeft <= joinRite) {  // There's a rect from joinLeft to joinRite
                               // that we can blit
    if (ul < joinLeft) {
      int len = SWFixedCeilToInt(joinLeft - ul);
      if (len == 1) {
        // In this case, ul and ll pass through the same pixel
        Alpha alpha = trapezoid_to_alpha(joinLeft - ul, joinLeft - ll);
        blit_single_alpha(buffer, y, ul >> 16, alpha, fullAlpha);
      } else if (len == 2) {
        // In this case, ul and ll pass through two pixels, first is the size
        // from ul to ceil(ul), second is the size from floor(ll) to ll, and
        // then through these two values ​​​​and the slope, we can
        // calculate the triangle , further calculate the pixel area
        SWFixed first = joinLeft - SW_Fixed1 - ul;
        SWFixed second = ll - ul - first;
        Alpha a1 = partial_triangle_to_alpha(first, lDY);
        Alpha a2 = fullAlpha - partial_triangle_to_alpha(second, lDY);
        blit_two_alphas(buffer, y, ul >> 16, a1, a2, fullAlpha);
      } else {
        blit_aaa_trapezoid_row(buffer, y, ul, joinLeft, ll, joinLeft, lDY,
                               SW_MaxS32, fullAlpha);
      }
    }
    if (joinLeft < joinRite) {
      blit_full_alpha(buffer, y, SWFixedFloorToInt(joinLeft),
                      SWFixedFloorToInt(joinRite - joinLeft), fullAlpha);
    }
    if (lr > joinRite) {
      int len = SWFixedCeilToInt(lr - joinRite);
      if (len == 1) {
        Alpha alpha = trapezoid_to_alpha(ur - joinRite, lr - joinRite);
        blit_single_alpha(buffer, y, joinRite >> 16, alpha, fullAlpha);
      } else if (len == 2) {
        SWFixed first = joinRite + SW_Fixed1 - ur;
        SWFixed second = lr - ur - first;
        Alpha a1 = fullAlpha - partial_triangle_to_alpha(first, rDY);
        Alpha a2 = partial_triangle_to_alpha(second, rDY);
        blit_two_alphas(buffer, y, joinRite >> 16, a1, a2, fullAlpha);
      } else {
        blit_aaa_trapezoid_row(buffer, y, joinRite, ur, joinRite, lr, SW_MaxS32,
                               rDY, fullAlpha);
      }
    }
  } else {
    blit_aaa_trapezoid_row(buffer, y, ul, ur, ll, lr, lDY, rDY, fullAlpha);
  }
}

void WalkEdges(SWEdge* prev_head, SWEdge* next_tail,
               Path::PathFillType fill_type, CoverageRowBuffer* buffer,
               int start_y, int stop_y, SWFixed left_clip, SWFixed right_clip) {
  prev_head->x = prev_head->upper_x = left_clip;
  next_tail->x = next_tail->upper_x = right_clip;
  // During each scan, the scanning line consists of two parallel lines. The
  // upper line is denoted by y, and the lower line by next_y. For the
  // subsequent scan, next_y and next_next_y form the two lines involved.
  SWFixed y = std::max(prev_head->next->upper_y, SWIntToFixed(start_y));
  SWFixed next_next_y = SW_MaxS32;
  {
    SWEdge* edge;
    for (edge = prev_head->next; edge->upper_y <= y; edge = edge->next) {
      edge->GoY(y);
      update_next_next_y(edge->lower_y, y, &next_next_y);
    }
    update_next_next_y(edge->upper_y, y, &next_next_y);
    // Replay the crossing perturbation over the active set: the serial scan
    // discovers upcoming crossings at each row's end and seeds a forced
    // 1/4-row subdivision into next_next_y. A band restart rebuilds that
    // state from the edges alone, so without this replay the band's first
    // row would skip the scheduled subdivision and its trapezoid split
    // would differ. For the serial path this is an idempotent re-check.
    for (SWEdge* active = prev_head->next; active != edge;
         active = active->next) {
      check_intersection(active, y, &next_next_y);
    }
  }

  int winding_mask = fill_type == Path::PathFillType::kEvenOdd ? 1 : -1;

  while (true) {
    int w = 0;
    bool in_interval = false;
    SWFixed prev_x = prev_head->x;
    SWFixed next_y = std::min(next_next_y, SWFixedCeilToFixed(y + 1));
    SWEdge* curr_edge = prev_head->next;
    SWEdge* left_edge = prev_head;
    SWFixed left = left_clip;
    SWFixed left_dy = 0;
    next_next_y = SW_MaxS32;
    // The y_shift here is used to calculate the x value during GoY(). If
    // next_y is 1, then x = x + dx, if it is not an integer, x = x + dx >>
    // y_shift
    int y_shift = 0;
    if ((next_y - y) & (SW_Fixed1 >> 2)) {  // next_y = y + 1/4
      y_shift = 2;
      next_y = y + (SW_Fixed1 >> 2);
    } else if ((next_y - y) & (SW_Fixed1 >> 1)) {  // next_y = y + 1/2
      y_shift = 1;
    }
    // now next_y may be y+1/4 or y+1/2 or y+1
    Alpha full_alpha = fixed_to_alpha(next_y - y);

    while (curr_edge->upper_y <= y) {
      DEBUG_CHECK(curr_edge->lower_y >= next_y);
      DEBUG_CHECK(curr_edge->y == y);
      w += curr_edge->winding;
      bool prev_in_interval = in_interval;
      in_interval = w & winding_mask;

      bool is_left = in_interval && !prev_in_interval;
      bool is_right = !in_interval && prev_in_interval;

      if (is_left) {
        left = std::max(curr_edge->x, left_clip);
        left_dy = curr_edge->dy;
        left_edge = curr_edge;
        curr_edge->GoY(next_y, y_shift);
      } else if (is_right) {
        SWFixed right = std::min(right_clip, curr_edge->x);
        curr_edge->GoY(next_y, y_shift);
        SWFixed next_left = std::max(left_clip, left_edge->x);
        SWFixed next_right = std::min(right_clip, curr_edge->x);
        SWFixed right_dy = curr_edge->dy;
        blit_trapezoid_row(buffer, y >> 16, left, right, next_left, next_right,
                           left_dy, right_dy, full_alpha);
      } else {
        curr_edge->GoY(next_y, y_shift);
      }

      SWEdge* next = curr_edge->next;
      SWFixed new_x;

      while (curr_edge->lower_y <= next_y) {
        if (curr_edge->curve_count > 0) {
          SWQuadEdge* quadEdge = static_cast<SWQuadEdge*>(curr_edge);
          quadEdge->KeepContinuous();
          if (!quadEdge->UpdateQuad()) {
            break;
          }
        } else {
          break;
        }
      }
      DEBUG_CHECK(curr_edge->y == next_y);

      if (curr_edge->lower_y <= next_y) {
        remove_edge(curr_edge);
      } else {
        update_next_next_y(curr_edge->lower_y, next_y, &next_next_y);
        new_x = curr_edge->x;
        DEBUG_CHECK(curr_edge->lower_y > next_y);
        if (new_x < prev_x) {  // ripple currE backwards until it is x-sorted
          backward_insert_edge_based_on_x(curr_edge);
        } else {
          prev_x = new_x;
        }
        check_intersection(curr_edge, next_y, &next_next_y);
      }

      curr_edge = next;
      DEBUG_CHECK(curr_edge);
    }

    // was our right-edge culled away?
    if (in_interval) {
      blit_trapezoid_row(buffer, y >> 16, left, right_clip,
                         std::max(left_clip, left_edge->x), right_clip, left_dy,
                         0, full_alpha);
    }

    y = next_y;
    if (y >= SWIntToFixed(stop_y)) {
      break;
    }

    // now currE points to the first edge with a fUpperY larger than the
    // previous y
    insert_new_edges(curr_edge, y, &next_next_y);
  }
}

static void SortEdges(std::vector<std::unique_ptr<SWEdge>>& edges) {
  std::sort(
      edges.begin(), edges.end(),
      [](const std::unique_ptr<SWEdge>& a, const std::unique_ptr<SWEdge>& b) {
        int valuea = a.get()->upper_y;
        int valueb = b.get()->upper_y;

        if (valuea == valueb) {
          valuea = a.get()->x;
          valueb = b.get()->x;
        }

        if (valuea == valueb) {
          valuea = a.get()->dx;
          valueb = b.get()->dx;
        }

        return valuea < valueb;
      });
  size_t count = edges.size();

  for (size_t i = 1; i < count; i++) {
    edges[i - 1]->next = edges[i].get();
    edges[i]->prev = edges[i - 1].get();
  }
}

static void LinkEdges(std::vector<std::unique_ptr<SWEdge>>& edges, SWEdge& head,
                      SWEdge& tail) {
  // Re-link the whole list: band edges are cloned with their original
  // prev/next pointers, so without this the walk would wander into another
  // band's edge objects.
  for (size_t i = 1; i < edges.size(); i++) {
    edges[i - 1]->next = edges[i].get();
    edges[i]->prev = edges[i - 1].get();
  }
  SWEdge* first = edges[0].get();
  SWEdge* last = edges.back().get();

  head.prev = nullptr;
  head.next = first;
  head.upper_y = head.lower_y = SW_MinS32;
  head.x = SW_MinS32;
  head.dx = 0;
  head.dy = SW_MaxS32;
  head.upper_x = SW_MinS32;
  first->prev = &head;

  tail.prev = last;
  tail.next = nullptr;
  tail.upper_y = tail.lower_y = SW_MaxS32;
  tail.x = SW_MaxS32;
  tail.dx = 0;
  tail.dy = SW_MaxS32;
  tail.upper_x = SW_MaxS32;
  last->next = &tail;
}

static void ProcessEdges(std::vector<std::unique_ptr<SWEdge>>& edges,
                         SWEdge& head, SWEdge& tail) {
  SortEdges(edges);
  LinkEdges(edges, head, tail);
}

void SWRaster::RastePath(Path const& path, Matrix const& transform,
                         const Rect& clip_bounds) {
  SKITY_TRACE_EVENT(SWRaster_RastePath);
  PrepareEdges(path, transform, clip_bounds);
  FinishSpans();
}

void SWRaster::PrepareEdges(Path const& path, Matrix const& transform,
                            const Rect& clip_bounds) {
  Paint paint;
  Stroke stroke(paint);
  Path quad;
  stroke.QuadPath(path, &quad);
  Path transformed_path = quad.CopyWithMatrix(Matrix(transform));
  Rect scan_bounds = transformed_path.GetBounds();
  bounds_ = Rect::MakeLTRB(
      std::floor(scan_bounds.Left()), std::floor(scan_bounds.Top()),
      std::ceil(scan_bounds.Right()), std::ceil(scan_bounds.Bottom()));

  if (!scan_bounds.Intersect(clip_bounds)) {
    scan_bounds.SetEmpty();
  }
  scan_bounds = Rect::MakeLTRB(
      std::floor(scan_bounds.Left()), std::floor(scan_bounds.Top()),
      std::ceil(scan_bounds.Right()), std::ceil(scan_bounds.Bottom()));
  scan_bounds_ = scan_bounds;
  fill_type_ = path.GetFillType();

  if (scan_bounds.IsEmpty()) {
    edges_.clear();
    return;
  }

  SWEdgeBuilder builder;
  int count = builder.BuildEdges(transformed_path, scan_bounds);
  edges_ = std::move(builder.GetEdges());
  if (count == 0) {
    edges_.clear();
    return;
  }
  SortEdges(edges_);

  scan_start_y_ = bounds_.Top();
  scan_stop_y_ = scan_bounds.Bottom();
  left_bound_ = static_cast<uint32_t>(scan_bounds.Left()) << 16;
  right_bound_ = static_cast<uint32_t>(scan_bounds.Right()) << 16;
}

void SWRaster::FinishSpans() {
  if (edges_.empty()) {
    return;
  }
  SWEdge head;
  SWEdge tail;
  ProcessEdges(edges_, head, tail);

  // It makes more sense to start scanning from scan_bounds.Top(), but
  // currently WalkEdges does not support it. If we start from
  // scan_bounds.Top(), the order of edges needs to be rearranged, and the
  // logic of updating quad also needs to be modified.
  CoverageRowBuffer coverage_buffer(static_cast<int>(scan_bounds_.Left()),
                                    static_cast<int>(scan_bounds_.Width()),
                                    static_cast<int>(scan_bounds_.Top()));
  WalkEdges(&head, &tail, fill_type_, &coverage_buffer, scan_start_y_,
            scan_stop_y_, left_bound_, right_bound_);
  spans_ = coverage_buffer.TakeSpans();
}

namespace {

// A band never holds fewer than this many scan rows: below that the fixed
// per-band cost (dispatch, edge chop, buffer setup) outweighs the parallel
// slice (same order as blend2d's 8-64 adaptive band height).
constexpr int kMinBandRows = 64;

}  // namespace

uint32_t SWRaster::PartitionBands(uint32_t band_count) {
  band_spans_.clear();
  band_tops_.clear();
  band_edges_.clear();
  if (edges_.empty() || band_count <= 1) {
    return 0;
  }

  // Quad edges are path-dependent: each segment's endpoint gets pulled to
  // the scan position (KeepContinuous), so a band worker cannot replay the
  // serial segment state at a boundary and the band render would differ.
  // Until the segment protocol is made replayable (follow-up slice), any
  // draw containing quad edges stays serial.
  for (auto& edge : edges_) {
    if (edge->curve_count > 0) {
      return 0;
    }
  }

  int height = scan_stop_y_ - scan_start_y_;
  if (height <= 0) {
    return 0;
  }
  uint32_t n = static_cast<uint32_t>(height) / kMinBandRows + 1;
  n = std::min(band_count, n);
  if (n <= 1) {
    return 0;
  }

  // Integer band boundaries: the sub-scanline (1/4 px) chain restarts at
  // every integer row, so a boundary is a natural restart point and the
  // per-band walk reproduces the serial walk's per-row decisions.
  int step = (height + static_cast<int>(n) - 1) / static_cast<int>(n);
  band_tops_.reserve(n);
  for (uint32_t i = 0; i < n; i++) {
    band_tops_.push_back(scan_start_y_ + static_cast<int>(i) * step);
  }
  band_spans_.resize(n);
  band_edges_.resize(n);

  // Partition the sorted edge table. A band covers rows
  // [band_tops[b], band_tops[b+1]); an edge belongs to every band its
  // [upper_y, lower_y) interval intersects. The first band receives the
  // edge as is (band 0 starts at scan_start_y_ with the serial start
  // semantics); later bands get a clone cut at their top. Band b's list
  // is the upper_y-sorted prefix rule broken only by the chopped copies,
  // so each band list is re-sorted by SortEdges before linking.
  for (auto& edge : edges_) {
    SWFixed upper = edge->upper_y;
    // A quad edge's lower_y is the CURRENT segment's lower (it advances with
    // UpdateQuad during scanning); its total extent ends at q_last_y.
    SWFixed lower = edge->curve_count > 0
                        ? static_cast<const SWQuadEdge*>(edge.get())->q_last_y
                        : edge->lower_y;
    // Last band whose top is <= upper (upper >= scan bounds top >= first
    // top; clamp for safety), and last band whose top is < lower.
    uint32_t fi = 0;
    uint32_t li = 0;
    for (uint32_t b = 0; b < n; b++) {
      SWFixed top = static_cast<SWFixed>(band_tops_[b] << 16);
      if (top <= upper) {
        fi = b;
      }
      if (top < lower) {
        li = b;
      }
    }
    SWEdge* raw = edge.get();
    band_edges_[fi].push_back(std::move(edge));
    for (uint32_t b = fi + 1; b <= li; b++) {
      band_edges_[b].push_back(
          CloneEdgeChoppedTo(raw, static_cast<SWFixed>(band_tops_[b] << 16)));
    }
  }
  edges_.clear();

  // Order each band list the way the serial scan's list would look at the
  // band top: carry-over edges first (they are active at the top row),
  // keyed on (effective upper = max(upper_y, band top), x at that row, dx).
  // The x key recomputes the same absolute interpolation WalkEdges' GoY
  // uses, so the ordering matches the serial active-list order at this row.
  for (uint32_t b = 0; b < n; b++) {
    SWFixed top = static_cast<SWFixed>(band_tops_[b] << 16);
    std::sort(band_edges_[b].begin(), band_edges_[b].end(),
              [top](const std::unique_ptr<SWEdge>& a,
                    const std::unique_ptr<SWEdge>& c) {
                auto key = [top](const SWEdge* e) {
                  SWFixed eff_upper = std::max(e->upper_y, top);
                  SWFixed eff_x =
                      e->upper_x + SWFixedMul(e->dx, eff_upper - e->upper_y);
                  return std::tuple<SWFixed, SWFixed, SWFixed>(eff_upper, eff_x,
                                                               e->dx);
                };
                return key(a.get()) < key(c.get());
              });
  }
  return n;
}

void SWRaster::ScanBand(uint32_t index) {
  auto& band = band_edges_[index];
  if (band.empty()) {
    band_spans_[index] = {};
    return;
  }
  SWEdge head;
  SWEdge tail;
  LinkEdges(band, head, tail);

  int stop_y =
      (index + 1 < band_tops_.size()) ? band_tops_[index + 1] : scan_stop_y_;
  CoverageRowBuffer coverage_buffer(static_cast<int>(scan_bounds_.Left()),
                                    static_cast<int>(scan_bounds_.Width()),
                                    band_tops_[index]);
  WalkEdges(&head, &tail, fill_type_, &coverage_buffer, band_tops_[index],
            stop_y, left_bound_, right_bound_);
  band_spans_[index] = coverage_buffer.TakeSpans();
}

}  // namespace skity
