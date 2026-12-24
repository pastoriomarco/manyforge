// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#include "scene_reader.hpp"

#include <algorithm>
#include <exception>
#include <utility>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/l2_generated.h>
#include <manyforge_link_schema/schema_json.hpp>

namespace manyforge::perception::mock {

namespace gateway = headless::gateway;
using content_identity::CanonicalValue;

namespace {

constexpr std::string_view kProvider = "perception_mock_provider";

const CanonicalValue &Member(const CanonicalValue &reply, const std::string_view name) {
  const auto *value = reply.find_object_member(name);
  if (value == nullptr) throw core::ProblemError(std::string(name), core::ProblemKind::missing);
  return *value;
}

}  // namespace

ManagerSceneReader::ManagerSceneReader(std::filesystem::path manager_run_root,
                                       std::string component_id)
    : gateway_(gateway::GatewayConfig{.execution_run_root = std::nullopt,
                                      .manager_run_root = std::move(manager_run_root)}),
      component_id_(std::move(component_id)) {}

std::optional<core::ErrorDTO> ManagerSceneReader::Read(const std::span<const std::string> ids,
                                                       const std::span<ObjectState> states) {
  CanonicalValue::Array requested;
  requested.reserve(ids.size());
  for (const auto &id : ids) requested.emplace_back(id);
  try {
    const auto reply = gateway_.Manager(
        "scene_owner_read", {{"scene_resource_ids", CanonicalValue(std::move(requested))}});
    if (!Member(reply, "ok").as_bool())
      return core::ErrorFromCanonicalValue(Member(reply, "error"));
    // A selected view carries the full Scene revision. The schema reader
    // validates its shape without recomputing that revision from the subset.
    static const int kSnapshotTable = link::schema_json::TableIndex("LogicalSceneSnapshot");
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(flatbuffers::Offset<link::LogicalSceneSnapshot>(
        link::schema_json::FromCanonicalValue(builder, kSnapshotTable,
                                               Member(reply, "logical_scene")).o));
    const auto *objects =
        flatbuffers::GetRoot<link::LogicalSceneSnapshot>(builder.GetBufferPointer())->objects();
    for (std::size_t i = 0; i < ids.size(); ++i) {
      const auto object = std::lower_bound(
          objects->begin(), objects->end(), ids[i],
          [](const link::SceneObject *row, const std::string &key) {
            return row->scene_resource_id()->string_view() < key;
          });
      // A missing row is a removed object, taken like an attached or placed
      // one (OD-468 (3)).
      const auto *row = object == objects->end() ? nullptr : *object;
      const auto *membership = row != nullptr && row->scene_resource_id()->string_view() == ids[i]
                                   ? row->observed_set()
                                   : nullptr;
      const bool in_set = membership != nullptr &&
                          membership->perception_component_id()->string_view() == component_id_;
      states[i] = in_set ? ObjectState::kInSet : ObjectState::kTaken;
    }
    return std::nullopt;
  } catch (const gateway::GatewayError &error) {
    return error.error();
  } catch (const std::exception &error) {
    // A reply the scene schema refuses: the Manager broke its contract.
    return core::CauseOf<link::ErrorDetailsPeerResponseT>(
        error, "manager_command_response_invalid", kProvider);
  }
}

}  // namespace manyforge::perception::mock
