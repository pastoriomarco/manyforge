// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_headless/gateway_core.hpp>

#include "manyforge_perception_provider/mock_backend.hpp"

namespace manyforge::perception::mock {

/// The Mock provider's one read of the Manager scene per goal (spec 100 §6.8).
class SceneReader {
 public:
  virtual ~SceneReader() = default;
  /// `states[i]`: the scene state of the object `ids[i]`: in the
  /// component's observed set, or taken (outside it or absent). `ids` is sorted and
  /// unique. Blocks until the owner answers (no time limit, OD-214).
  [[nodiscard]] virtual std::optional<core::ErrorDTO> Read(
      std::span<const std::string> ids, std::span<ObjectState> states) = 0;
};

/// `scene_owner_read` with `scene_resource_ids` on the Manager command socket,
/// through the one C++ client of that socket (`manyforge::gateway`, OD-380).
class ManagerSceneReader final : public SceneReader {
 public:
  ManagerSceneReader(std::filesystem::path manager_run_root, std::string component_id);
  [[nodiscard]] std::optional<core::ErrorDTO> Read(
      std::span<const std::string> ids, std::span<ObjectState> states) override;

 private:
  headless::gateway::Gateway gateway_;
  std::string component_id_;
};

}  // namespace manyforge::perception::mock
