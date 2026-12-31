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
#pragma once

// RF-DETR-Seg decoder (BIN_PICKING_PHASE2_PLAN §4.3): the raw TensorRT outputs of
// one camera image (one network run per placement) to per-instance {box, class,
// score, mono8 mask} in source pixels. A port of `decode()` (mask mapping
// "direct") and `merge_tiles()` (join_cut off) of the NumPy reference
// `sdg_training_custom/rf-detr-seg/decode_rfdetr_seg.py` (rfdetr 1.12.1):
//   - scores: sigmoid per (query, class) pair, the no-object slot and every slot
//     at or above `num_classes` never reported; the top `queries` pairs by score
//     (ties: lower flat index first), kept when score > threshold; one query may
//     yield several detections (different classes);
//   - boxes: network-normalised cx, cy, w, h to source pixels of the placement's
//     crop, clamped to the crop;
//   - masks: the query's mask logits, bilinear (half-pixel centres, no
//     antialias) straight to the crop size, foreground = logit > 0, stored as
//     the tight rectangle around the foreground (`roi`);
//   - repeats: one object reported twice (under two classes, by two queries or
//     by two tiles) is kept once: candidates not cut by an inner crop side
//     first, then by score, are dropped when their mask IoU with a kept
//     instance of any class exceeds `duplicate_iou`. Between tiles the IoU
//     counts only the region both see.
// Arithmetic is float32 in the reference's order; the library is built with
// -ffp-contract=off so the masks match the reference bit for bit.
//
// Threading: one Decoder per calling thread; no lock, no wait. All scratch
// storage is sized in the constructor (C2); per call it allocates only the
// returned instances' masks.

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace manyforge::perception::rfdetr
{

// How the camera image enters the network (the export is static, one image per
// run): `Stretch` resizes the whole image to the input (rfdetr's own predict());
// `CenterCrop` takes the central square; `Tiles` the overlapping squares of side
// min(width, height) along the long axis (1280x720: x 0 and 560).
enum class Fit : std::uint8_t { Stretch, CenterCrop, Tiles };

struct PixelRect
{
  std::uint32_t x{}, y{}, width{}, height{};
  friend bool operator==(const PixelRect &, const PixelRect &) = default;
};

// The source rectangle one network run sees, stretched over the whole input.
struct Placement
{
  PixelRect crop;
};

// The fewest square tiles of side min(w, h) whose neighbours overlap by at least
// min_overlap * side, spread evenly with the first and last on the borders.
std::vector<PixelRect> TileRects(std::uint32_t width, std::uint32_t height,
  double min_overlap = 0.1);
std::vector<Placement> Placements(Fit fit, std::uint32_t width, std::uint32_t height);

struct DecoderConfig
{
  std::uint32_t image_width{}, image_height{};
  // Network input; the mask logits are (input / 4) per side.
  std::uint32_t input_width{}, input_height{};
  Fit fit{Fit::Tiles};
  // Detector classes (the workpiece model's class_names); label slots at or
  // above this index (the no-object slot) are never reported.
  std::uint32_t num_classes{};
  // Upper bound of the export's queries (Seg Medium 200, XLarge 300).
  std::uint32_t max_queries{300};
  float score_threshold{0.5F};
  // Mask IoU above which two instances are the same object, and the tolerance
  // (pixels) for a box cut by an inner side of its crop.
  double duplicate_iou{0.5};
  double edge_tolerance_px{2.0};
};

// The three raw outputs of one run, as TensorRT writes them (float32, host
// byte order, batch 1): dets [Q, 4], labels [Q, label_slots], masks [Q, Hm, Wm].
struct RawOutputs
{
  std::span<const std::uint8_t> dets, labels, masks;
  std::uint32_t queries{}, label_slots{}, mask_height{}, mask_width{};
};

struct Instance
{
  std::uint32_t class_id{};
  float score{};
  std::uint32_t query{};
  std::array<float, 4> box_xyxy{};
  // Tight rectangle around the foreground (empty when the mask is empty).
  PixelRect roi;
  // mono8, roi.width x roi.height, row-major, 255 = instance.
  std::vector<std::uint8_t> mask;
  std::uint32_t tile{};
  bool touches_edge{};
};

enum class DecodeError : std::uint8_t { None, RunCount, Shape, TooManyQueries };

class Decoder
{
public:
  // Throws std::invalid_argument for an inconsistent configuration.
  explicit Decoder(DecoderConfig config);

  const DecoderConfig & config() const {return config_;}
  const std::vector<Placement> & placements() const {return placements_;}

  // One image: one RawOutputs per placement, in placement order. `out` is
  // cleared and filled with the instances, descending score.
  DecodeError Decode(std::span<const RawOutputs> runs, std::vector<Instance> & out);

private:
  struct Taps
  {
    std::vector<std::uint32_t> i0, i1;
    std::vector<float> fraction;
  };
  struct Candidate
  {
    float score;
    std::uint32_t flat;
  };
  void DecodeRun(const RawOutputs & run, std::uint32_t tile, std::vector<Instance> & out);
  void RemoveRepeats(std::vector<Instance> & instances);

  DecoderConfig config_;
  std::vector<Placement> placements_;
  std::uint32_t mask_height_{}, mask_width_{};
  // Per placement: horizontal and vertical bilinear taps of the crop.
  std::vector<Taps> x_taps_, y_taps_;
  // Scratch, sized at construction.
  std::vector<float> dets_, labels_, plane_;
  std::vector<Candidate> candidates_;
  std::vector<std::uint8_t> foreground_;
  std::vector<std::uint32_t> order_;
  std::vector<std::uint8_t> kept_;
};

}  // namespace manyforge::perception::rfdetr
