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
//
// The C++ RF-DETR-Seg decoder against the outputs the NumPy reference
// (decode_rfdetr_seg.py) recorded for the same raw tensors
// (rfdetr_seg_fixtures.inc, written by generate_rfdetr_seg_fixtures.py).
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <span>
#include <vector>

#include "manyforge_perception_provider/rfdetr_seg_decoder.hpp"

namespace
{

struct ExpectedInstance
{
  unsigned class_id;
  float score;
  unsigned query;
  float box[4];
  std::uint8_t mask[40 * 24];  // full frame, row-major
};

#include "rfdetr_seg_fixtures.inc"

using manyforge::perception::rfdetr::Decoder;
using manyforge::perception::rfdetr::DecoderConfig;
using manyforge::perception::rfdetr::DecodeError;
using manyforge::perception::rfdetr::Fit;
using manyforge::perception::rfdetr::Instance;
using manyforge::perception::rfdetr::PixelRect;
using manyforge::perception::rfdetr::Placements;
using manyforge::perception::rfdetr::RawOutputs;
using manyforge::perception::rfdetr::TileRects;

template<std::size_t N>
std::span<const std::uint8_t> Bytes(const float (&values)[N])
{
  return {reinterpret_cast<const std::uint8_t *>(values), sizeof(values)};
}

RawOutputs NetworkRun(int index)
{
  RawOutputs run;
  run.dets = index == 0 ? Bytes(kDets0) : Bytes(kDets1);
  run.labels = index == 0 ? Bytes(kLabels0) : Bytes(kLabels1);
  run.masks = index == 0 ? Bytes(kMasks0) : Bytes(kMasks1);
  run.queries = kQueries;
  run.label_slots = kClasses + 1;
  run.mask_height = kGrid;
  run.mask_width = kGrid;
  return run;
}

DecoderConfig Config(Fit fit)
{
  DecoderConfig config;
  config.image_width = kImageWidth;
  config.image_height = kImageHeight;
  config.input_width = kNet;
  config.input_height = kNet;
  config.fit = fit;
  config.num_classes = kClasses;
  config.max_queries = kQueries;
  config.score_threshold = kThreshold;
  return config;
}

std::vector<std::uint8_t> FullFrame(const Instance & instance)
{
  std::vector<std::uint8_t> frame(kImageWidth * kImageHeight, 0);
  for (std::uint32_t y = 0; y < instance.roi.height; ++y) {
    std::memcpy(frame.data() + (instance.roi.y + y) * kImageWidth + instance.roi.x,
      instance.mask.data() + y * instance.roi.width, instance.roi.width);
  }
  return frame;
}

template<std::size_t N>
void ExpectMatches(const std::vector<Instance> & got, const ExpectedInstance (&expected)[N])
{
  ASSERT_EQ(got.size(), N);
  for (std::size_t i = 0; i < N; ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(got[i].class_id, expected[i].class_id);
    EXPECT_EQ(got[i].query, expected[i].query);
    EXPECT_NEAR(got[i].score, expected[i].score, 1e-6F);
    for (std::size_t k = 0; k < 4; ++k) {EXPECT_FLOAT_EQ(got[i].box_xyxy[k], expected[i].box[k]);}
    const auto frame = FullFrame(got[i]);
    EXPECT_EQ(0, std::memcmp(frame.data(), expected[i].mask, frame.size()));
    // The ROI is the tight rectangle around the foreground.
    if (got[i].roi.width != 0) {
      std::uint32_t x0 = kImageWidth, x1 = 0, y0 = kImageHeight, y1 = 0;
      for (std::uint32_t y = 0; y < kImageHeight; ++y) {
        for (std::uint32_t x = 0; x < kImageWidth; ++x) {
          if (expected[i].mask[y * kImageWidth + x]) {
            x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
          }
        }
      }
      EXPECT_EQ(got[i].roi, (PixelRect{x0, y0, x1 - x0 + 1, y1 - y0 + 1}));
    }
  }
}

TEST(RfDetrSegGeometry, TilesAndCropsMatchTheReference)
{
  // decode_rfdetr_seg.tile_rects docstring: 1280x720 -> x0 = 0, 560;
  // 1920x1080 -> x0 = 0, 840; a square image is one tile.
  EXPECT_EQ(TileRects(1280, 720),
    (std::vector<PixelRect>{{0, 0, 720, 720}, {560, 0, 720, 720}}));
  EXPECT_EQ(TileRects(1920, 1080),
    (std::vector<PixelRect>{{0, 0, 1080, 1080}, {840, 0, 1080, 1080}}));
  EXPECT_EQ(TileRects(640, 640), (std::vector<PixelRect>{{0, 0, 640, 640}}));
  EXPECT_EQ(TileRects(720, 1280),
    (std::vector<PixelRect>{{0, 0, 720, 720}, {0, 560, 720, 720}}));
  EXPECT_EQ(Placements(Fit::CenterCrop, 1280, 720).front().crop, (PixelRect{280, 0, 720, 720}));
  EXPECT_EQ(Placements(Fit::Stretch, 1280, 720).front().crop, (PixelRect{0, 0, 1280, 720}));
}

TEST(RfDetrSegDecoder, StretchMatchesTheReference)
{
  Decoder decoder(Config(Fit::Stretch));
  const std::array runs{NetworkRun(0)};
  std::vector<Instance> out;
  ASSERT_EQ(decoder.Decode(runs, out), DecodeError::None);
  ExpectMatches(out, kStretch);
  // The query whose mask logits are all negative keeps its detection, with an
  // empty mask (the reference reports it too).
  bool empty_seen = false;
  for (const auto & instance : out) {
    if (instance.query == 2) {
      empty_seen = true;
      EXPECT_EQ(instance.roi.width, 0u);
      EXPECT_TRUE(instance.mask.empty());
    }
  }
  EXPECT_TRUE(empty_seen);
}

TEST(RfDetrSegDecoder, CenterCropMatchesTheReference)
{
  Decoder decoder(Config(Fit::CenterCrop));
  const std::array runs{NetworkRun(0)};
  std::vector<Instance> out;
  ASSERT_EQ(decoder.Decode(runs, out), DecodeError::None);
  ExpectMatches(out, kCenterCrop);
}

TEST(RfDetrSegDecoder, TilesDecodeAndMergeMatchTheReference)
{
  Decoder decoder(Config(Fit::Tiles));
  ASSERT_EQ(decoder.placements().size(), 2u);
  const std::array runs{NetworkRun(0), NetworkRun(1)};
  std::vector<Instance> out;
  ASSERT_EQ(decoder.Decode(runs, out), DecodeError::None);
  ExpectMatches(out, kTiles);
  ASSERT_EQ(out.size(), std::size(kTilesTile));
  for (std::size_t i = 0; i < out.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(out[i].tile, kTilesTile[i]);
    EXPECT_EQ(out[i].touches_edge, kTilesTouchEdge[i]);
  }
  // The same part seen by both tiles is reported once (tile 1, higher score).
  std::size_t part = 0;
  for (const auto & instance : out) {part += instance.query == 1 && instance.class_id == 0;}
  EXPECT_EQ(part, 1u);
}

TEST(RfDetrSegDecoder, Medium720UsesAllQueriesAndIgnoresTheNoObjectSlot)
{
  // Synthetic logits with the measured Giotto Medium-720 ONNX output shapes.
  DecoderConfig config;
  config.image_width = 1280;
  config.image_height = 720;
  config.input_width = config.input_height = 720;
  config.fit = Fit::Stretch;
  config.num_classes = 25;
  Decoder decoder(config);
  std::vector<float> dets(200 * 4, 0.5F);
  std::vector<float> labels(200 * 26, -5.0F);
  labels[199 * 26 + 24] = 5.0F;
  labels[199 * 26 + 25] = 6.0F;
  std::vector<float> masks(200 * 180 * 180, -1.0F);
  masks[199 * 180 * 180 + 90 * 180 + 90] = 1.0F;
  const auto bytes = [](const std::vector<float> & data) -> std::span<const std::uint8_t> {
      return {reinterpret_cast<const std::uint8_t *>(data.data()), data.size() * sizeof(float)};
    };
  const std::array runs{RawOutputs{bytes(dets), bytes(labels), bytes(masks), 200, 26, 180, 180}};
  std::vector<Instance> out;
  ASSERT_EQ(decoder.Decode(runs, out), DecodeError::None);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_EQ(out.front().query, 199U);
  EXPECT_EQ(out.front().class_id, 24U);
  EXPECT_FALSE(out.front().mask.empty());
}

TEST(RfDetrSegDecoder, OneObjectIsReportedOnceAndCrossingObjectsStay)
{
  DecoderConfig config;
  config.image_width = config.image_height = 32;
  config.input_width = config.input_height = 32;
  config.fit = Fit::Stretch;
  config.num_classes = 2;
  Decoder decoder(config);
  const std::vector<float> dets(4 * 4, 0.5F);
  std::vector<float> labels(4 * 3, -5.0F);
  std::vector<float> masks(4 * 8 * 8, -1.0F);
  const auto bar = [&](std::size_t query, std::size_t label, float logit, bool upright) {
      labels[query * 3 + label] = logit;
      for (std::size_t along = 0; along < 8; ++along) {
        for (std::size_t across = 3; across < 5; ++across) {
          masks[query * 64 + (upright ? along * 8 + across : across * 8 + along)] = 1.0F;
        }
      }
    };
  bar(0, 0, 1.0F, true);
  bar(1, 1, 2.0F, true);  // the same object under another class, higher score
  bar(2, 1, 0.5F, true);  // and once more under that class
  bar(3, 1, 0.8F, false);  // another object lying across it
  const auto bytes = [](const std::vector<float> & data) -> std::span<const std::uint8_t> {
      return {reinterpret_cast<const std::uint8_t *>(data.data()), data.size() * sizeof(float)};
    };
  const std::array runs{RawOutputs{bytes(dets), bytes(labels), bytes(masks), 4, 3, 8, 8}};
  std::vector<Instance> out;
  ASSERT_EQ(decoder.Decode(runs, out), DecodeError::None);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_EQ(out[0].query, 1U);
  EXPECT_EQ(out[1].query, 3U);
}

TEST(RfDetrSegDecoder, WrongShapesAndRunCountAreTypedErrors)
{
  Decoder decoder(Config(Fit::Tiles));
  std::vector<Instance> out;
  const std::array one{NetworkRun(0)};
  EXPECT_EQ(decoder.Decode(one, out), DecodeError::RunCount);
  auto wrong = NetworkRun(1);
  wrong.label_slots = kClasses + 2;
  const std::array shapes{NetworkRun(0), wrong};
  EXPECT_EQ(decoder.Decode(shapes, out), DecodeError::Shape);
  auto many = NetworkRun(1);
  many.queries = kQueries + 1;
  const std::array queries{NetworkRun(0), many};
  EXPECT_EQ(decoder.Decode(queries, out), DecodeError::TooManyQueries);
  EXPECT_TRUE(out.empty());
}

TEST(RfDetrSegDecoder, InvalidConfigurationIsRefused)
{
  auto config = Config(Fit::Stretch);
  config.input_width = 30;  // not a multiple of the mask stride 4
  EXPECT_THROW(Decoder{config}, std::invalid_argument);
  config = Config(Fit::Stretch);
  config.num_classes = 0;
  EXPECT_THROW(Decoder{config}, std::invalid_argument);
  config = Config(Fit::Stretch);
  config.score_threshold = 1.0F;
  EXPECT_THROW(Decoder{config}, std::invalid_argument);
}

}  // namespace
