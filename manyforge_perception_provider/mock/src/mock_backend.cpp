// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include "manyforge_perception_provider/mock_backend.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <stdexcept>
#include <utility>

namespace manyforge::perception::mock {

namespace {

using content_identity::CanonicalValue;

const CanonicalValue &Member(const CanonicalValue &object, const std::string_view name) {
  const auto *member = object.is_object() ? object.find_object_member(name) : nullptr;
  if (member == nullptr)
    throw std::invalid_argument("perception configuration lacks " + std::string(name));
  return *member;
}

const std::string &Text(const CanonicalValue &object, const std::string_view name) {
  const auto &member = Member(object, name);
  if (!member.is_string() || member.as_string().empty())
    throw std::invalid_argument("perception configuration " + std::string(name) +
                                " must be a non-empty string");
  return member.as_string();
}

double Number(const CanonicalValue &object, const std::string_view name) {
  const auto &member = Member(object, name);
  if (!member.is_number())
    throw std::invalid_argument("perception configuration " + std::string(name) +
                                " must be a number");
  return member.as_number();
}

template <std::size_t N>
std::array<double, N> Numbers(const CanonicalValue &object, const std::string_view name) {
  const auto &member = Member(object, name);
  if (!member.is_array() || member.as_array().size() != N)
    throw std::invalid_argument("perception configuration " + std::string(name) + " needs " +
                                std::to_string(N) + " numbers");
  std::array<double, N> result{};
  for (std::size_t i = 0; i < N; ++i) {
    if (!member.as_array()[i].is_number())
      throw std::invalid_argument("perception configuration " + std::string(name) +
                                  " needs numbers");
    result[i] = member.as_array()[i].as_number();
  }
  return result;
}

// The closed schema's form: `position_m` [x, y, z], `orientation_xyzw`.
Pose DecodePose(const CanonicalValue &pose) {
  return Pose{Numbers<3>(pose, "position_m"), Numbers<4>(pose, "orientation_xyzw")};
}

// SplitMix64: one 64-bit state, the same sequence on every platform, so the
// same seed gives the same answers everywhere (OD-465 (9)).
class Random final {
 public:
  Random(const std::uint64_t seed, const std::uint64_t observation) noexcept
      : state_(seed ^ (observation * 0x9E3779B97F4A7C15ULL)) {}
  std::uint64_t Next() noexcept {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }
  /// Uniform in (0, 1].
  double Uniform() noexcept {
    return (static_cast<double>(Next() >> 11U) + 1.0) * 0x1.0p-53;
  }
  /// Standard normal (Box-Muller).
  double Normal() noexcept {
    const double radius = std::sqrt(-2.0 * std::log(Uniform()));
    return radius * std::cos(2.0 * std::numbers::pi * Uniform());
  }

 private:
  std::uint64_t state_;
};

}  // namespace

Configuration DecodeConfiguration(const CanonicalValue &runtime_configuration) {
  Configuration result;
  result.optical_frame = Text(Member(runtime_configuration, "camera"), "optical_frame");
  const auto &model = Member(runtime_configuration, "workpiece_model");
  result.model_id = Text(model, "model_id");
  result.model_revision = Text(model, "model_revision");
  const auto &names = Member(model, "class_names");
  if (!names.is_array() || names.as_array().empty() ||
      names.as_array().size() > kMaximumClassNames)
    throw std::invalid_argument("perception configuration class_names must list 1 to 64 names");
  for (const auto &name : names.as_array()) result.class_names.push_back(name.as_string());

  const auto &mock = Member(runtime_configuration, "mock");
  const auto &rows = Member(mock, "bin_contents");
  if (!rows.is_array() || rows.as_array().size() > kMaximumBinEntries)
    throw std::invalid_argument("perception configuration bin_contents holds at most 1024 rows");
  result.bin_contents.reserve(rows.as_array().size());
  for (const auto &row : rows.as_array()) {
    const auto &class_name = Text(row, "class_name");
    const auto found =
        std::find(result.class_names.begin(), result.class_names.end(), class_name);
    if (found == result.class_names.end())
      throw std::invalid_argument("bin_contents names an unlisted class: " + class_name);
    BinEntry entry{static_cast<std::uint32_t>(found - result.class_names.begin()),
                   DecodePose(Member(row, "pose_in_cell"))};
    if (row.find_object_member("score") != nullptr)
      entry.score = static_cast<float>(Number(row, "score"));
    if (row.find_object_member("pose_time_s") != nullptr)
      entry.pose_time_ns = std::llround(Number(row, "pose_time_s") * 1e9);
    result.bin_contents.push_back(entry);
  }
  if (const auto *noise = mock.find_object_member("noise")) {
    result.noise = Noise{static_cast<std::uint64_t>(Number(*noise, "seed")),
                         Number(*noise, "position_stddev_m"),
                         Number(*noise, "miss_probability")};
  }
  return result;
}

Pose Compose(const Pose &transform, const Pose &pose) noexcept {
  const auto &[qx, qy, qz, qw] = transform.orientation_xyzw;
  // p' = t + q p q*: v + 2w (u x v) + 2 u x (u x v), u = (qx, qy, qz).
  const auto &v = pose.position_m;
  const double cx = qy * v[2] - qz * v[1], cy = qz * v[0] - qx * v[2], cz = qx * v[1] - qy * v[0];
  const double dx = qy * cz - qz * cy, dy = qz * cx - qx * cz, dz = qx * cy - qy * cx;
  Pose result;
  result.position_m = {transform.position_m[0] + v[0] + 2.0 * (qw * cx + dx),
                       transform.position_m[1] + v[1] + 2.0 * (qw * cy + dy),
                       transform.position_m[2] + v[2] + 2.0 * (qw * cz + dz)};
  // q' = q * q_pose (Hamilton product, xyzw).
  const auto &[bx, by, bz, bw] = pose.orientation_xyzw;
  result.orientation_xyzw = {qw * bx + qx * bw + qy * bz - qz * by,
                             qw * by - qx * bz + qy * bw + qz * bx,
                             qw * bz + qx * by - qy * bx + qz * bw,
                             qw * bw - qx * bx - qy * by - qz * bz};
  return result;
}

Backend::Backend(Configuration configuration)
    : configuration_(std::move(configuration)),
      gone_(configuration_.bin_contents.size(), 0U) {
  detections_.reserve(configuration_.bin_contents.size());
  for (auto &slot : slots_) slot.rows.reserve(configuration_.bin_contents.size());
}

const Backend::Slot *Backend::Find(const std::uint64_t observation) const noexcept {
  for (const auto &slot : slots_)
    if (slot.used && slot.observation == observation) return &slot;
  return nullptr;
}

Backend::Slot &Backend::SlotFor(const std::uint64_t observation) noexcept {
  for (auto &slot : slots_)
    if (slot.used && slot.observation == observation) return slot;
  // Keep the previous number's rows: a retried observation resolves against
  // them again.
  Slot *choice = nullptr;
  for (auto &slot : slots_) {
    if (slot.used && slot.observation + 1U == observation) continue;
    if (choice == nullptr || !slot.used ||
        (choice->used && slot.observation < choice->observation))
      choice = &slot;
  }
  return *choice;
}

std::span<const std::uint32_t> Backend::RowsToCheck(
    const std::uint64_t observation) const noexcept {
  if (observation == 0U) return {};
  const auto *slot = Find(observation - 1U);
  return slot == nullptr ? std::span<const std::uint32_t>{} : slot->rows;
}

void Backend::ApplyScene(const std::uint64_t observation,
                         const std::span<const ObjectState> states) {
  const auto rows = RowsToCheck(observation);
  if (rows.size() != states.size())
    throw std::invalid_argument("the scene answer does not cover the rows to check");
  for (std::size_t i = 0; i < rows.size(); ++i)
    if (states[i] == ObjectState::kTaken) gone_[rows[i]] = 1U;
}

Answer Backend::Estimate(const Goal &goal, Clock &clock) {
  detections_.clear();
  // Like a real provider, another model is a failed job (C13).
  if (goal.model_id != configuration_.model_id ||
      goal.model_revision != configuration_.model_revision)
    return {Outcome::kFailed, "model_mismatch", 0U, {}, 0U};

  std::optional<Random> random;
  if (configuration_.noise) random.emplace(configuration_.noise->seed, goal.observation);
  for (std::uint32_t entry = 0; entry < configuration_.bin_contents.size(); ++entry) {
    if (gone_[entry] != 0U) continue;
    const auto &truth = configuration_.bin_contents[entry];
    Detection detection{entry, truth.class_id, truth.score, truth.pose_in_cell, Unposed::kPosed};
    if (random) {
      // A fixed number of draws per entry: one entry's miss never shifts
      // another entry's noise.
      // Uniform() is in (0, 1]: probability 0 never misses, 1 always does.
      const bool missed = random->Uniform() <= configuration_.noise->miss_probability;
      for (auto &coordinate : detection.pose_in_cell.position_m)
        coordinate += random->Normal() * configuration_.noise->position_stddev_m;
      if (missed) continue;
    }
    if (detection.score < goal.min_detection_score) continue;
    detections_.push_back(detection);
  }
  const auto total = static_cast<std::uint32_t>(detections_.size());
  auto &slot = SlotFor(goal.observation);
  slot.used = true;
  slot.observation = goal.observation;
  slot.rows.clear();
  if (total == 0U) return {Outcome::kValidEmpty, {}, 0U, {}, 0U};

  // Best-scoring first, ties by bin row (deterministic).
  std::sort(detections_.begin(), detections_.end(),
            [](const Detection &left, const Detection &right) {
              return left.score != right.score ? left.score > right.score
                                               : left.entry < right.entry;
            });
  const std::size_t returned =
      goal.max_instances == 0U ? total : std::min<std::size_t>(total, goal.max_instances);
  detections_.resize(returned);
  const std::size_t pose_limit =
      goal.max_posed == 0U ? returned : std::min<std::size_t>(returned, goal.max_posed);

  const bool budgeted = goal.work_budget_ns > 0;
  const auto budget_end = clock.now_ns() + goal.work_budget_ns;
  bool budget_spent = false;
  std::uint32_t posed = 0U;
  for (std::size_t row = 0; row < returned; ++row) {
    auto &detection = detections_[row];
    if (row >= pose_limit) {
      detection.unposed = Unposed::kMaxPosed;
      continue;
    }
    if (!budget_spent && budgeted && clock.now_ns() >= budget_end) budget_spent = true;
    if (const auto pose_ns = configuration_.bin_contents[detection.entry].pose_time_ns;
        !budget_spent && pose_ns > 0) {
      // The entry takes its pose time; a budget that ends first ends the job.
      const auto done = clock.now_ns() + pose_ns;
      budget_spent = budgeted && done > budget_end;
      if (!clock.WaitUntil(budget_spent ? budget_end : done)) {
        slot.used = false;  // no answer: nothing of it is checked later
        return {Outcome::kInterrupted, {}, 0U, {}, 0U};
      }
    }
    if (budget_spent) {
      detection.unposed = Unposed::kWorkBudget;
      continue;
    }
    slot.rows.push_back(detection.entry);
    ++posed;
  }
  return {budget_spent ? Outcome::kPartial : Outcome::kComplete, {}, total,
          std::span<const Detection>(detections_.data(), returned), posed};
}

}  // namespace manyforge::perception::mock
