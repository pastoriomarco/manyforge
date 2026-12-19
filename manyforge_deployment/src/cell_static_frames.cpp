#include <manyforge_deployment/cell_static_frames.hpp>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/canonical_value.hpp>
#include <manyforge_deployment/component_spec.hpp>
#include <manyforge_deployment/model_source.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>

#include "component_static_frames_internal.hpp"
#include "frame_publisher_internal.hpp"
#include "mf1_name_internal.hpp"

namespace manyforge::deployment {
namespace {

namespace host_contract = ros2_control_execution_runtime_contract;

[[noreturn]] void missing(std::string path) {
  throw core::ProblemError(std::move(path), core::ProblemKind::missing);
}

/// A URDF origin (fixed-axis roll, pitch, yaw) as a pose.
[[nodiscard]] core::PlacementPoseDTO pose_of(const UrdfOriginIr &origin) {
  const double cr = std::cos(origin.rpy_rad[0] / 2.0), sr = std::sin(origin.rpy_rad[0] / 2.0);
  const double cp = std::cos(origin.rpy_rad[1] / 2.0), sp = std::sin(origin.rpy_rad[1] / 2.0);
  const double cy = std::cos(origin.rpy_rad[2] / 2.0), sy = std::sin(origin.rpy_rad[2] / 2.0);
  return {origin.xyz_m,
          {sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy,
           cr * cp * sy - sr * sp * cy, cr * cp * cy + sr * sp * sy}};
}

[[nodiscard]] CellStaticFrame frame_of(const std::string &prefix, const UrdfJointIr &joint) {
  return {prefix + joint.parent_link_name, prefix + joint.child_link_name, pose_of(joint.origin)};
}

} // namespace

std::string compiled_cell_frame_name(const core::CellId &cell_id) {
  return detail::make_mf1_generated_name("cell",
                                         {{"cell_id", cell_id.value()}, {"kind", "cell_frame"}});
}

namespace detail {

const std::string &root_frame_prefix(const host_contract::Configuration &configuration,
                                     const core::ControllableComponentId &component) {
  const auto *row = host_contract::find_published_frame_prefix(configuration, component);
  // The compiler writes a row for every model-bearing component (a root
  // always has a model), and a bundle sealed before the field is refused at
  // its runtime unit's qualification (require_configuration, which
  // cell_static_frames calls first), so only a hand-made bundle reaches
  // this: fail closed.
  if (row == nullptr) missing("published_frame_prefixes[" + component.value() + "]");
  return row->frame_prefix;
}

std::vector<CellStaticFrame>
root_component_static_frames(const std::string &cell_frame, const RootComponentInput &root,
                             std::span<const OccurrenceSymbolRewrite> symbols,
                             std::span<const CompositionFixedConnection> fixed_connections,
                             std::span<const VerifiedRetainedModelSourceUrdf> sources) {
  // Its anchor in the composed cell: the cell frame → its root model's root link.
  const CompositionFixedConnection *anchor_connection = nullptr;
  const CompositionDirectComponentAnchor *anchor = nullptr;
  for (const auto &connection : fixed_connections) {
    const auto *candidate = std::get_if<CompositionDirectComponentAnchor>(&connection.source);
    if (candidate == nullptr || candidate->controllable_component_id != root.component) continue;
    anchor_connection = &connection;
    anchor = candidate;
    break;
  }
  if (anchor == nullptr) missing("model_map.anchors[" + root.component.value() + "]");
  const auto symbol = std::find_if(symbols.begin(), symbols.end(), [&](const auto &row) {
    return row.source.kind == OccurrenceSymbolKind::kLink &&
           row.compiled_name == anchor_connection->compiled_child_link_name;
  });
  if (symbol == symbols.end()) missing("model_map.symbols[" + anchor_connection->compiled_child_link_name + "]");
  const auto &root_link = symbol->source.source_name;

  std::vector<CellStaticFrame> result{
      {cell_frame, root.frame_prefix + root_link, root.root_pose_in_cell}};
  if (root.publishes_own_frames) return result;

  // No process publishes its frames: its links fixed to its root, then what
  // its description would carry (offset frames, mounts, process-less children).
  const auto &facts = *root.facts;
  const auto instance = std::find_if(facts.models.begin(), facts.models.end(), [&](const auto &row) {
    return row.model_instance_id == anchor->root_model_instance_id;
  });
  if (instance == facts.models.end()) missing("models[" + anchor->root_model_instance_id.value() + "]");
  const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto &row) {
    return row.model_asset_id == instance->model_asset_id &&
           row.model_revision == instance->model_revision;
  });
  if (source == sources.end()) missing("sources[" + instance->model_asset_id.value() + "]");
  const auto parsed = parse_model_documents_for_projection(source->urdf_bytes, std::nullopt);
  for (const auto &joint : fixed_links_below(parsed.urdf, root_link))
    result.push_back(frame_of(root.frame_prefix, joint));
  for (const auto &joint : component_static_frames(
           ComponentDescriptionInput{root.component, facts, symbols, fixed_connections, sources}))
    result.push_back(frame_of(root.frame_prefix, joint));
  return result;
}

std::map<std::string, std::string, std::less<>> published_link_frames(
    const std::string &cell_frame, std::span<const CompositionModelOccurrence> occurrences,
    std::span<const OccurrenceSymbolRewrite> symbols,
    std::span<const host_contract::Configuration::RootFramePrefix> published_frame_prefixes) {
  std::map<std::string_view, const std::string *> prefix_of_instance;
  for (const auto &occurrence : occurrences) {
    if (!occurrence.owner_component_id) continue;
    const auto row = std::find_if(
        published_frame_prefixes.begin(), published_frame_prefixes.end(), [&](const auto &prefix) {
          return prefix.controllable_component_id == *occurrence.owner_component_id;
        });
    if (row != published_frame_prefixes.end())
      prefix_of_instance.emplace(occurrence.model_instance_id.value(), &row->frame_prefix);
  }
  std::map<std::string, std::string, std::less<>> frames;
  frames.emplace(cell_frame, cell_frame);
  for (const auto &symbol : symbols) {
    if (symbol.source.kind != OccurrenceSymbolKind::kLink) continue;
    const auto prefix = prefix_of_instance.find(symbol.source.model_instance_id.value());
    if (prefix == prefix_of_instance.end()) continue;
    frames.emplace(symbol.compiled_name, *prefix->second + symbol.source.source_name);
  }
  return frames;
}

} // namespace detail

std::vector<CellStaticFrame> cell_static_frames(const RetainedBundle &bundle,
                                                const core::RuntimeUnitId &execution_host,
                                                const VerifiedRetainedModelMap &model_map,
                                                const CellModelSourceUrdfs &sources) {
  const auto &typed = bundle.value().cell_graph;
  const auto *graph = bundle.normalized_root().find_object_member("cell_graph");
  if (graph == nullptr) missing("cell_graph");
  const auto configuration = host_contract::require_configuration(bundle, execution_host);
  const auto &cell_frame = model_map.cell_frame().compiled_frame_name;
  std::optional<std::span<const VerifiedRetainedModelSourceUrdf>> loaded;
  std::vector<CellStaticFrame> result;
  for (const auto &component : typed.controllable_components) {
    if (!component.root_pose_in_cell) continue;
    const auto &id = component.controllable_component_id;
    const bool publishes_own_frames = detail::component_publishes_own_frames(*graph, id.value());
    const auto &prefix = detail::root_frame_prefix(configuration, id);
    std::optional<ComponentDescriptionFacts> facts;
    std::span<const VerifiedRetainedModelSourceUrdf> component_sources;
    if (!publishes_own_frames) {
      facts = component_description_facts(typed, *graph, id);
      if (!loaded) loaded = sources();
      component_sources = *loaded;
    }
    auto frames = detail::root_component_static_frames(
        cell_frame,
        detail::RootComponentInput{id, prefix, *component.root_pose_in_cell, publishes_own_frames,
                                   facts ? &*facts : nullptr},
        model_map.symbols(), model_map.fixed_connections(), component_sources);
    result.insert(result.end(), std::make_move_iterator(frames.begin()),
                  std::make_move_iterator(frames.end()));
  }
  return result;
}

std::map<std::string, std::string, std::less<>> published_link_frames(
    const VerifiedRetainedModelMap &model_map,
    const std::span<const host_contract::Configuration::RootFramePrefix> published_frame_prefixes) {
  return detail::published_link_frames(model_map.cell_frame().compiled_frame_name,
                                       model_map.model_occurrences(), model_map.symbols(),
                                       published_frame_prefixes);
}

} // namespace manyforge::deployment
