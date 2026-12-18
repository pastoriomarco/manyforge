// Copyright 2026 Marco Pastorio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#include "manyforge_perception_provider/rfdetr_seg_decoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <utility>

namespace manyforge::perception::rfdetr
{
namespace
{

// decode_rfdetr_seg._axis_weights: output pixel i samples source coordinate
// start + (i + 0.5) * span / out - 0.5, clamped (torch align_corners=False).
void AxisTaps(
  std::uint32_t out, std::uint32_t source, std::vector<std::uint32_t> & i0,
  std::vector<std::uint32_t> & i1, std::vector<float> & fraction)
{
  i0.resize(out);
  i1.resize(out);
  fraction.resize(out);
  const double start = 0.0;
  const double span = static_cast<double>(source);
  for (std::uint32_t i = 0; i < out; ++i) {
    double position = start + (static_cast<double>(i) + 0.5) * (span / out) - 0.5;
    position = std::clamp(position, 0.0, static_cast<double>(source - 1));
    const auto low = static_cast<std::uint32_t>(std::floor(position));
    i0[i] = low;
    i1[i] = std::min(low + 1, source - 1);
    fraction[i] = static_cast<float>(position - low);
  }
}

float Sigmoid(float logit)
{
  const float x = std::clamp(logit, -88.0F, 88.0F);
  return 1.0F / (1.0F + std::exp(-x));
}

struct Rect
{
  std::uint32_t x0, y0, x1, y1;  // exclusive ends
};

std::optional<Rect> Intersection(const PixelRect & a, const PixelRect & b)
{
  const auto x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
  const auto x1 = std::min(a.x + a.width, b.x + b.width);
  const auto y1 = std::min(a.y + a.height, b.y + b.height);
  if (x1 <= x0 || y1 <= y0) {return std::nullopt;}
  return Rect{x0, y0, x1, y1};
}

bool Foreground(const Instance & instance, std::uint32_t x, std::uint32_t y)
{
  const auto & roi = instance.roi;
  if (x < roi.x || y < roi.y || x >= roi.x + roi.width || y >= roi.y + roi.height) {
    return false;
  }
  return instance.mask[static_cast<std::size_t>(y - roi.y) * roi.width + (x - roi.x)] != 0;
}

std::uint64_t CountIn(const Instance & instance, const Rect & region)
{
  std::uint64_t count = 0;
  for (auto y = std::max(region.y0, instance.roi.y);
    y < std::min(region.y1, instance.roi.y + instance.roi.height); ++y)
  {
    for (auto x = std::max(region.x0, instance.roi.x);
      x < std::min(region.x1, instance.roi.x + instance.roi.width); ++x)
    {
      count += Foreground(instance, x, y) ? 1U : 0U;
    }
  }
  return count;
}

// decode_rfdetr_seg.touches_inner_edge: the box reaches within `tolerance` of a
// crop side that lies inside the image (a part cut there).
bool TouchesInnerEdge(
  const std::array<float, 4> & box, const PixelRect & crop, std::uint32_t width,
  std::uint32_t height, double tolerance)
{
  const double x0 = crop.x, y0 = crop.y, x1 = crop.x + crop.width, y1 = crop.y + crop.height;
  bool hit = false;
  if (crop.x > 0) {hit = hit || box[0] <= x0 + tolerance;}
  if (crop.y > 0) {hit = hit || box[1] <= y0 + tolerance;}
  if (crop.x + crop.width < width) {hit = hit || box[2] >= x1 - tolerance;}
  if (crop.y + crop.height < height) {hit = hit || box[3] >= y1 - tolerance;}
  return hit;
}

}  // namespace

std::vector<PixelRect> TileRects(std::uint32_t width, std::uint32_t height, double min_overlap)
{
  if (width == 0 || height == 0 || !(min_overlap >= 0.0 && min_overlap < 1.0)) {
    throw std::invalid_argument("invalid tile geometry");
  }
  const auto side = std::min(width, height);
  const auto length = std::max(width, height);
  if (length == side) {return {PixelRect{0, 0, side, side}};}
  const auto overlap = static_cast<std::int64_t>(std::ceil(min_overlap * side));
  const auto count = std::max<std::int64_t>(2, static_cast<std::int64_t>(std::ceil(
      static_cast<double>(length - overlap) / static_cast<double>(side - overlap))));
  std::vector<PixelRect> tiles;
  // Python round(): halves to even, as std::nearbyint in the default rounding mode.
  for (std::int64_t i = 0; i < count; ++i) {
    const auto start = static_cast<std::uint32_t>(std::nearbyint(
        static_cast<double>(i) * static_cast<double>(length - side) /
        static_cast<double>(count - 1)));
    tiles.push_back(width >= height ? PixelRect{start, 0, side, side} :
      PixelRect{0, start, side, side});
  }
  return tiles;
}

std::vector<Placement> Placements(Fit fit, std::uint32_t width, std::uint32_t height)
{
  if (width == 0 || height == 0) {throw std::invalid_argument("empty image");}
  switch (fit) {
    case Fit::Stretch:
      return {Placement{PixelRect{0, 0, width, height}}};
    case Fit::CenterCrop: {
        const auto side = std::min(width, height);
        return {Placement{PixelRect{(width - side) / 2, (height - side) / 2, side, side}}};
      }
    case Fit::Tiles: {
        std::vector<Placement> placements;
        for (const auto & tile : TileRects(width, height)) {placements.push_back({tile});}
        return placements;
      }
  }
  throw std::invalid_argument("unknown fit");
}

Decoder::Decoder(DecoderConfig config)
: config_(config)
{
  if (config_.input_width < 4 || config_.input_height < 4 || config_.input_width % 4 != 0 ||
    config_.input_height % 4 != 0 || config_.num_classes == 0 || config_.max_queries == 0 ||
    !(config_.score_threshold >= 0.0F && config_.score_threshold < 1.0F) ||
    !(config_.tile_iou >= 0.0 && config_.tile_iou <= 1.0) ||
    !(config_.edge_tolerance_px >= 0.0))
  {
    throw std::invalid_argument("invalid RF-DETR-Seg decoder configuration");
  }
  placements_ = Placements(config_.fit, config_.image_width, config_.image_height);
  mask_height_ = config_.input_height / 4;
  mask_width_ = config_.input_width / 4;
  std::size_t crop_pixels = 0;
  for (const auto & placement : placements_) {
    auto & x = x_taps_.emplace_back();
    AxisTaps(placement.crop.width, mask_width_, x.i0, x.i1, x.fraction);
    auto & y = y_taps_.emplace_back();
    AxisTaps(placement.crop.height, mask_height_, y.i0, y.i1, y.fraction);
    crop_pixels = std::max<std::size_t>(crop_pixels,
        static_cast<std::size_t>(placement.crop.width) * placement.crop.height);
  }
  const std::size_t queries = config_.max_queries;
  const std::size_t slots = config_.num_classes + 1U;
  dets_.resize(queries * 4U);
  labels_.resize(queries * slots);
  plane_.resize(static_cast<std::size_t>(mask_height_) * mask_width_);
  candidates_.reserve(queries * config_.num_classes);
  foreground_.resize(crop_pixels);
  order_.reserve(queries * placements_.size());
  kept_.reserve(queries * placements_.size());
}

DecodeError Decoder::Decode(std::span<const RawOutputs> runs, std::vector<Instance> & out)
{
  out.clear();
  if (runs.size() != placements_.size()) {return DecodeError::RunCount;}
  for (const auto & run : runs) {
    if (run.queries > config_.max_queries) {return DecodeError::TooManyQueries;}
    const std::size_t q = run.queries;
    if (run.queries == 0 || run.label_slots != config_.num_classes + 1U ||
      run.mask_height != mask_height_ || run.mask_width != mask_width_ ||
      run.dets.size() != q * 4U * sizeof(float) ||
      run.labels.size() != q * run.label_slots * sizeof(float) ||
      run.masks.size() != q * mask_height_ * mask_width_ * sizeof(float))
    {
      return DecodeError::Shape;
    }
  }
  for (std::uint32_t tile = 0; tile < runs.size(); ++tile) {DecodeRun(runs[tile], tile, out);}
  if (placements_.size() > 1) {Merge(out);}
  return DecodeError::None;
}

void Decoder::DecodeRun(const RawOutputs & run, std::uint32_t tile, std::vector<Instance> & out)
{
  const auto & crop = placements_[tile].crop;
  const auto & xt = x_taps_[tile];
  const auto & yt = y_taps_[tile];
  const std::uint32_t slots = run.label_slots;
  std::memcpy(dets_.data(), run.dets.data(), run.dets.size());
  std::memcpy(labels_.data(), run.labels.data(), run.labels.size());

  // Scores of every (query, class) pair; the top `queries` by score (ties: lower
  // flat index), kept when above the threshold. Excluded slots are never kept.
  candidates_.clear();
  for (std::uint32_t q = 0; q < run.queries; ++q) {
    for (std::uint32_t c = 0; c < config_.num_classes; ++c) {
      const auto flat = q * slots + c;
      const float score = Sigmoid(labels_[flat]);
      if (score > config_.score_threshold) {candidates_.push_back({score, flat});}
    }
  }
  std::sort(candidates_.begin(), candidates_.end(), [](const Candidate & a, const Candidate & b) {
      return a.score != b.score ? a.score > b.score : a.flat < b.flat;
    });
  if (candidates_.size() > run.queries) {candidates_.resize(run.queries);}

  const std::size_t plane = static_cast<std::size_t>(mask_height_) * mask_width_;
  for (const auto & candidate : candidates_) {
    Instance instance;
    instance.query = candidate.flat / slots;
    instance.class_id = candidate.flat % slots;
    instance.score = candidate.score;
    instance.tile = tile;

    // Network-normalised cxcywh to the crop's source pixels, clamped (float32).
    const float * det = dets_.data() + static_cast<std::size_t>(instance.query) * 4U;
    const float cx = det[0], cy = det[1];
    const float bw = std::max(det[2], 0.0F), bh = std::max(det[3], 0.0F);
    const float cw0 = static_cast<float>(crop.width), ch0 = static_cast<float>(crop.height);
    const float cx0 = static_cast<float>(crop.x), cy0 = static_cast<float>(crop.y);
    const float x1 = (cx - bw / 2.0F) * cw0 + cx0;
    const float x2 = (cx + bw / 2.0F) * cw0 + cx0;
    const float y1 = (cy - bh / 2.0F) * ch0 + cy0;
    const float y2 = (cy + bh / 2.0F) * ch0 + cy0;
    instance.box_xyxy = {std::clamp(x1, cx0, cx0 + cw0), std::clamp(y1, cy0, cy0 + ch0),
      std::clamp(x2, cx0, cx0 + cw0), std::clamp(y2, cy0, cy0 + ch0)};

    // The query's mask logits. A bilinear sample is positive only when one of
    // its taps is, so only pixels whose taps meet a positive cell are computed.
    std::memcpy(plane_.data(), run.masks.data() + instance.query * plane * sizeof(float),
      plane * sizeof(float));
    std::uint32_t gx0 = mask_width_, gx1 = 0, gy0 = mask_height_, gy1 = 0;
    for (std::uint32_t gy = 0; gy < mask_height_; ++gy) {
      for (std::uint32_t gx = 0; gx < mask_width_; ++gx) {
        if (plane_[static_cast<std::size_t>(gy) * mask_width_ + gx] > 0.0F) {
          gx0 = std::min(gx0, gx); gx1 = std::max(gx1, gx);
          gy0 = std::min(gy0, gy); gy1 = std::max(gy1, gy);
        }
      }
    }
    if (gx0 <= gx1 && gy0 <= gy1) {
      auto first = [](const std::vector<std::uint32_t> & i1, std::uint32_t low) {
          return static_cast<std::uint32_t>(
            std::lower_bound(i1.begin(), i1.end(), low) - i1.begin());
        };
      auto last = [](const std::vector<std::uint32_t> & i0, std::uint32_t high) {
          return static_cast<std::uint32_t>(
            std::upper_bound(i0.begin(), i0.end(), high) - i0.begin());
        };
      const auto px0 = first(xt.i1, gx0), px1 = last(xt.i0, gx1);
      const auto py0 = first(yt.i1, gy0), py1 = last(yt.i0, gy1);
      std::uint32_t fx0 = crop.width, fx1 = 0, fy0 = crop.height, fy1 = 0;
      for (auto y = py0; y < py1; ++y) {
        const float * row0 = plane_.data() + static_cast<std::size_t>(yt.i0[y]) * mask_width_;
        const float * row1 = plane_.data() + static_cast<std::size_t>(yt.i1[y]) * mask_width_;
        const float fy = yt.fraction[y];
        for (auto x = px0; x < px1; ++x) {
          const float fx = xt.fraction[x];
          const float h0 = row0[xt.i0[x]] * (1.0F - fx) + row0[xt.i1[x]] * fx;
          const float h1 = row1[xt.i0[x]] * (1.0F - fx) + row1[xt.i1[x]] * fx;
          const bool on = h0 * (1.0F - fy) + h1 * fy > 0.0F;
          foreground_[static_cast<std::size_t>(y) * crop.width + x] = on ? 255U : 0U;
          if (on) {
            fx0 = std::min(fx0, x); fx1 = std::max(fx1, x);
            fy0 = std::min(fy0, y); fy1 = std::max(fy1, y);
          }
        }
      }
      if (fx0 <= fx1 && fy0 <= fy1) {
        instance.roi = {crop.x + fx0, crop.y + fy0, fx1 - fx0 + 1, fy1 - fy0 + 1};
        instance.mask.resize(static_cast<std::size_t>(instance.roi.width) * instance.roi.height);
        for (auto y = fy0; y <= fy1; ++y) {
          std::memcpy(instance.mask.data() + static_cast<std::size_t>(y - fy0) * instance.roi.width,
            foreground_.data() + static_cast<std::size_t>(y) * crop.width + fx0,
            instance.roi.width);
        }
      }
    }
    out.push_back(std::move(instance));
  }
}

void Decoder::Merge(std::vector<Instance> & instances)
{
  const auto count = static_cast<std::uint32_t>(instances.size());
  for (auto & instance : instances) {
    instance.touches_edge = TouchesInnerEdge(instance.box_xyxy,
        placements_[instance.tile].crop, config_.image_width, config_.image_height,
        config_.edge_tolerance_px);
  }
  // Candidates not cut by an inner tile side first, then by descending score
  // (stable: ties keep the tiles' order).
  order_.resize(count);
  for (std::uint32_t i = 0; i < count; ++i) {order_[i] = i;}
  std::stable_sort(order_.begin(), order_.end(), [&](std::uint32_t a, std::uint32_t b) {
      const auto & ia = instances[a];
      const auto & ib = instances[b];
      if (ia.touches_edge != ib.touches_edge) {return !ia.touches_edge;}
      return ia.score > ib.score;
    });
  kept_.assign(count, 0U);
  std::vector<std::uint32_t> & kept = order_;  // reused: kept indices are a prefix written below
  std::uint32_t kept_count = 0;
  for (std::uint32_t visit = 0; visit < count; ++visit) {
    const auto n = order_[visit];
    const auto & candidate = instances[n];
    bool drop = false;
    for (std::uint32_t j = 0; j < kept_count && !drop; ++j) {
      const auto & other = instances[kept[j]];
      if (other.class_id != candidate.class_id || other.tile == candidate.tile) {continue;}
      const auto shared = Intersection(placements_[other.tile].crop,
          placements_[candidate.tile].crop);
      if (!shared) {continue;}
      const auto & a = other.box_xyxy;
      const auto & b = candidate.box_xyxy;
      // Boxes clipped to the shared region must meet, else the masks cannot.
      if (std::min({static_cast<double>(a[2]), static_cast<double>(b[2]),
          static_cast<double>(shared->x1)}) <= std::max({static_cast<double>(a[0]),
          static_cast<double>(b[0]), static_cast<double>(shared->x0)}) ||
        std::min({static_cast<double>(a[3]), static_cast<double>(b[3]),
          static_cast<double>(shared->y1)}) <= std::max({static_cast<double>(a[1]),
          static_cast<double>(b[1]), static_cast<double>(shared->y0)}))
      {
        continue;
      }
      const auto mine = CountIn(candidate, *shared);
      const auto theirs = CountIn(other, *shared);
      std::uint64_t both = 0;
      if (const auto overlap = Intersection(candidate.roi, other.roi)) {
        const Rect region{std::max(overlap->x0, shared->x0), std::max(overlap->y0, shared->y0),
          std::min(overlap->x1, shared->x1), std::min(overlap->y1, shared->y1)};
        for (auto y = region.y0; y < region.y1; ++y) {
          for (auto x = region.x0; x < region.x1; ++x) {
            both += Foreground(candidate, x, y) && Foreground(other, x, y) ? 1U : 0U;
          }
        }
      }
      const auto either = mine + theirs - both;
      if (either != 0 &&
        static_cast<double>(both) / static_cast<double>(either) > config_.tile_iou)
      {
        drop = true;
      }
    }
    // `kept` aliases `order_`: the kept prefix never overtakes the visit index.
    if (!drop) {kept[kept_count++] = n; kept_[n] = 1U;}
  }
  // Kept instances by descending score, ties by their tiles' order.
  std::uint32_t next = 0;
  for (std::uint32_t i = 0; i < count; ++i) {
    if (kept_[i]) {order_[next++] = i;}
  }
  order_.resize(next);
  std::stable_sort(order_.begin(), order_.end(), [&](std::uint32_t a, std::uint32_t b) {
      return instances[a].score > instances[b].score;
    });
  std::vector<Instance> merged;
  merged.reserve(order_.size());
  for (const auto index : order_) {merged.push_back(std::move(instances[index]));}
  instances = std::move(merged);
}

}  // namespace manyforge::perception::rfdetr
