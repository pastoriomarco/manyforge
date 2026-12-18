#include <manyforge_deployment/program_reference_validator.hpp>

#include <algorithm>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>

#include <manyforge_core/types/capability_definition.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/program_reference_diagnostics.hpp>

#include "activation_generated_tool_internal.hpp"
#include "data_exchange_binding_internal.hpp"
#include "program_io_condition_compiler_internal.hpp"
#include "program_reference_probe_internal.hpp"

namespace manyforge::deployment {
namespace {

/// One ManyForge validation finding: the path of the checked fact and its
/// closed kind (OD-518 D1/D2); the candidate facts are not reference gaps.
[[noreturn]] void invalid(const std::string_view path,
                          const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

const CanonicalValue &member(const CanonicalValue &value,
                             std::string_view key) {
  const auto *result =
      value.is_object() ? value.find_object_member(key) : nullptr;
  if (result == nullptr)
    invalid(std::string(key), core::ProblemKind::missing);
  return *result;
}

std::string pointer_token(std::string_view value) {
  std::string result;
  for (const char ch : value) {
    if (ch == '~')
      result += "~0";
    else if (ch == '/')
      result += "~1";
    else
      result += ch;
  }
  return result;
}

CanonicalValue text(std::string_view value) {
  return CanonicalValue(std::string(value));
}

class Validator final {
public:
  Validator(const RetainedBundle &bundle,
            const std::optional<VerifiedRetainedModelMap> &map,
            const ICatalogArtifactSource &catalog_source, bool draft,
            std::vector<ProgramReferenceNotice> *notices,
            bool check_exchange_bindings)
      : bundle_(bundle), map_(map), source_(catalog_source), draft_(draft),
        notices_(notices), check_exchange_bindings_(check_exchange_bindings),
        catalog_(qualified_program_catalog(
            bundle.value().catalogs.node_environment)) {
    if (!verify_retained_bundle_identity(bundle_))
      invalid("retained_bundle", core::ProblemKind::integrity_failed);
    if (map_ &&
        map_->query().retained_bundle_id != bundle_.retained_bundle_id())
      invalid("retained_model_map", core::ProblemKind::mismatch);
    const auto catalog =
        ResolveCompiledIoSignalCatalog(bundle_.value().cell_graph);
    if (!catalog.ok())
      throw core::TypedError(catalog.error());
    signals_ = catalog.value();
  }

  std::vector<ProgramReferenceDiagnostic> run(const CanonicalValue &program) {
    if (!program.is_object() || !member(program, "api_version").is_string() ||
        member(program, "api_version").as_string() != "manyforge.program.v5")
      invalid("program.api_version", core::ProblemKind::invalid_value);
    program_ = &program;
    if (const auto *scene = program.find_object_member("scene")) {
      if (!scene->is_array())
        invalid("program.scene", core::ProblemKind::wrong_type);
      for (const auto &row : scene->as_array()) {
        const auto &id = member(row, "scene_resource_id");
        if (!id.is_string())
          invalid("program.scene[].scene_resource_id", core::ProblemKind::wrong_type);
        scene_ids_.insert(id.as_string());
      }
    }
    if (const auto *forest = program.find_object_member("forest")) {
      if (!forest->is_array())
        invalid("program.forest", core::ProblemKind::wrong_type);
      for (std::size_t i = 0; i < forest->as_array().size(); ++i)
        node(forest->as_array()[i], "/forest/" + std::to_string(i), 0);
    } else if (const auto *tree = program.find_object_member("tree")) {
      node(*tree, "/tree", 0);
    } else {
      invalid("program.tree", core::ProblemKind::missing);
    }
    non_node_references(program);
    sort_and_deduplicate();
    return rows_;
  }

private:
  using ElementKey = std::tuple<std::string_view, std::string, std::string>;
  using Elements = std::set<ElementKey>;
  struct Branch {
    bool polling_only{};
    Elements commands;
  };

  static bool polling_leaf(const std::string_view node_id) {
    constexpr std::string_view kinds[]{
        "logic.check_condition", "logic.check_value", "logic.set_value",
        "io.get_input", "io.check_input", "gripper.check_status",
        "model.get_frame_pose", "scene.get_object_pose", "scene.check_object",
        "geometry.check_pose_distance",
        "geometry.check_pose_bounds", "geometry.offset_pose"};
    return std::find(std::begin(kinds), std::end(kinds), node_id) != std::end(kinds);
  }

  void notice(core::event_codes::EventCode code, const std::string &path,
              const std::string &instance) {
    notices_->push_back({code, {path, instance, std::nullopt}});
  }

  const detail::DataExchangeDevices &exchange_devices() {
    if (!data_exchange_devices_) data_exchange_devices_ = detail::data_exchange_devices(bundle_);
    return *data_exchange_devices_;
  }

  void inspect_data_exchange(const CanonicalValue &node, const CanonicalValue &parameters,
                             Elements &commands) {
    if (check_exchange_bindings_) {
      const auto &devices = exchange_devices();
      if (!data_exchange_keys_)
        data_exchange_keys_ = detail::data_exchange_blackboard_keys(*program_);
      auto binding = detail::bind_data_exchange(node, devices, *data_exchange_keys_);
      if (notices_)
        commands.emplace("data_exchange", std::move(binding.component_id), "");
      return;
    }
    const auto *target = parameters.find_object_member("target");
    const auto *operation = parameters.find_object_member("operation");
    if (!target || !target->is_string() || !operation || !operation->is_string())
      return;
    const auto &devices = exchange_devices();
    const auto device = devices.find(target->as_string());
    if (device != devices.end() &&
        std::any_of(device->second.operations.begin(), device->second.operations.end(),
                    [&](const auto &row) { return row.name == operation->as_string(); }))
      commands.emplace("data_exchange", device->first, "");
  }

  bool known_rule(const CanonicalValue &parameters) const {
    const auto *selected = parameters.find_object_member("rule_id");
    const auto *policy = bundle_.normalized_root().find_object_member("interrupt_policy_configuration");
    if (!selected || !selected->is_string() || !policy) return false;
    const auto &rules = member(*policy, "interrupt_rules").as_array();
    return std::any_of(rules.begin(), rules.end(), [&](const auto &row) {
      return member(row, "rule_id") == *selected;
    });
  }

  void sort_and_deduplicate() {
    struct OrderedRow final {
      ProgramReferenceDiagnostic row;
      std::string canonical_payload;
    };
    std::vector<OrderedRow> ordered;
    ordered.reserve(rows_.size());
    for (auto &row : rows_) {
      auto payload = canonical_json(program_reference_payload_value(row));
      ordered.push_back({std::move(row), std::move(payload)});
    }
    const auto key = [](const OrderedRow &entry) {
      return std::tie(entry.row.location.path, entry.row.location.parameter,
                      entry.row.code, entry.canonical_payload,
                      entry.row.location.node_instance_id);
    };
    std::sort(ordered.begin(), ordered.end(), [&](const auto &left, const auto &right) {
      return key(left) < key(right);
    });
    rows_.clear();
    const OrderedRow *previous = nullptr;
    for (auto &entry : ordered) {
      if (previous != nullptr && key(*previous) == key(entry)) continue;
      // Keep the last emitted sort key intact until the next comparison.
      rows_.push_back(entry.row);
      previous = &entry;
    }
  }

  void emit(std::string code, const ProgramReferenceLocation &location,
            CanonicalValue::Object payload,
            std::optional<core::ErrorDTO> cause = std::nullopt) {
    rows_.push_back({std::move(code), location,
                     CanonicalValue(std::move(payload)), std::move(cause)});
  }

  bool has_component(const std::string &component) const {
    const auto &components = bundle_.value().cell_graph.controllable_components;
    return std::any_of(
        components.begin(), components.end(), [&](const auto &row) {
          return row.controllable_component_id.value() == component;
        });
  }

  std::optional<ProgramBindingUnresolvedReason>
  target_status(const std::string &component, const std::string &target) {
    const auto key = std::pair{component, target};
    if (const auto found = target_status_.find(key);
        found != target_status_.end())
      return found->second;
    const auto result =
        probe_program_target(core::ControllableComponentId(component),
                             core::CommandTargetId(target), bundle_, source_);
    target_status_.emplace(key, result);
    return result;
  }

  std::optional<ProgramBindingUnresolvedReason>
  capability_status(const std::string &component, const std::string &target,
                    const core::ProgramCapabilityRequirementDTO &requirement) {
    const auto key =
        std::tuple{component, target, requirement.capability_id.value(),
                   requirement.capability_definition_revision.value()};
    if (const auto found = capability_status_.find(key);
        found != capability_status_.end())
      return found->second;
    if (!map_)
      invalid("retained_model_map", core::ProblemKind::missing);
    const auto result = probe_program_target_capability(
        core::ControllableComponentId(component), core::CommandTargetId(target),
        requirement, bundle_, *map_, source_);
    capability_status_.emplace(key, result);
    return result;
  }

  const std::vector<ProgramSignalMatch> &signal_matches(
      const std::string &component, const std::string &name) {
    const auto key = std::pair{component, name};
    if (const auto found = signal_matches_.find(key); found != signal_matches_.end())
      return found->second;
    return signal_matches_
        .emplace(key, FindProgramSignalMatches(
                          signals_, {core::ControllableComponentId(component), name}))
        .first->second;
  }

  void require_signal_direction(
      const CanonicalValue &value, const ProgramReferenceLocation &location,
      const core::IoSignalDirection expected = core::IoSignalDirection::kInput) {
    if (!value.is_object()) return;
    const auto *component = value.find_object_member("component_id");
    const auto *signal = value.find_object_member("signal_name");
    if (!component || !component->is_string() || !signal || !signal->is_string())
      return;
    const auto &matches = signal_matches(component->as_string(), signal->as_string());
    if (matches.size() != 1U) return;
    const auto &descriptor = matches.front().descriptor;
    const bool input = expected == core::IoSignalDirection::kInput;
    if (descriptor.direction != expected)
      emit("signal_direction_mismatch", location,
           {{"component_id", text(component->as_string())},
            {"signal_name", text(signal->as_string())},
            {"expected_direction", text(input ? "input" : "output")},
            {"actual_direction", text(input ? "output" : "input")}});
  }

  void reference(const CanonicalValue *value, std::string_view kind,
                 const ProgramReferenceLocation &location) {
    const std::string field = kind == "target_reference"   ? "command_target_id"
                              : kind == "signal_reference" ? "signal_name"
                              : kind == "frame_reference"  ? "frame_id"
                                                          : "collision_body_id";
    if (value != nullptr && !value->is_object())
      invalid(location.path, core::ProblemKind::wrong_type);
    CanonicalValue::Array missing;
    if (value == nullptr || !value->is_object() ||
        value->find_object_member("component_id") == nullptr)
      missing.emplace_back("component_id");
    if (value == nullptr || !value->is_object() ||
        value->find_object_member(field) == nullptr)
      missing.emplace_back(field);
    if (!missing.empty()) {
      if (!draft_)
        invalid(location.path, core::ProblemKind::missing);
      emit("reference_required", location,
           {{"reference_kind", text(kind.substr(0, kind.size() - 10U))},
            {"missing_members", CanonicalValue(std::move(missing))}});
      return;
    }
    const auto &component_value = member(*value, "component_id");
    const auto &identity_value = member(*value, field);
    if (!component_value.is_string() || !identity_value.is_string())
      invalid(location.path, core::ProblemKind::wrong_type);
    const auto &component = component_value.as_string();
    const auto &identity = identity_value.as_string();
    if (!has_component(component)) {
      emit("component_reference_missing", location,
           {{"component_id", text(component)}});
      return;
    }
    if (kind == "target_reference") {
      const auto result = target_status(component, identity);
      if (result == ProgramBindingUnresolvedReason::kTargetMissing)
        emit("command_target_missing", location,
             {{"component_id", text(component)},
              {"command_target_id", text(identity)}});
      return;
    }
    if (kind == "signal_reference") {
      std::vector<std::string> matches;
      for (const auto &match : signal_matches(component, identity))
        matches.push_back(match.retained->runtime_unit_id.value() + "/" +
                          match.retained->command_target_id.value());
      check_matches(kind, component, field, identity, location, matches,
                    "signal_missing");
      return;
    }
    std::vector<std::string> matches;
    CanonicalValue::Array qualified_candidates;
    if (!map_)
      invalid("retained_model_map", core::ProblemKind::missing);
    if (kind == "frame_reference") {
      for (const auto &frame : find_program_frame_matches(
               {core::ControllableComponentId(component), core::FrameRoleId(identity)}, *map_)) {
        matches.push_back(frame.model_instance_id.value());
        qualified_candidates.emplace_back(CanonicalValue::Object{
            {"reference", CanonicalValue(CanonicalValue::Object{
                 {"component_id", text(component)}, {"frame_id", text(identity)}})},
            {"model_instance_id", text(frame.model_instance_id.value())},
            {"model_revision", text(frame.model_revision.value())},
            {"compiled_frame_name", text(frame.compiled_frame_name)}});
      }
    } else {
      for (const auto &body : find_program_collision_body_matches(
               {core::ControllableComponentId(component), core::CollisionBodyRoleId(identity)}, *map_)) {
        matches.push_back(body.model_instance_id.value());
        CanonicalValue::Array names;
        for (const auto &name : body.compiled_collision_body_names) names.push_back(text(name));
        qualified_candidates.emplace_back(CanonicalValue::Object{
            {"reference", CanonicalValue(CanonicalValue::Object{
                 {"component_id", text(component)}, {"collision_body_id", text(identity)}})},
            {"model_instance_id", text(body.model_instance_id.value())},
            {"model_revision", text(body.model_revision.value())},
            {"compiled_collision_body_names", CanonicalValue(std::move(names))}});
      }
    }
    check_matches(kind, component, field, identity, location, matches,
                  kind == "frame_reference" ? "frame_missing"
                                            : "collision_body_missing",
                  std::move(qualified_candidates));
  }

  // A `spring_slider` row names a generated tool's spring slider (OD-371).
  void spring_slider(const CanonicalValue &value,
                     const ProgramReferenceLocation &location) {
    const auto *component = value.is_object() ? value.find_object_member("component_id") : nullptr;
    const auto *element = value.is_object() ? value.find_object_member("element_id") : nullptr;
    if (!component || !element || !component->is_string() || !element->is_string()) {
      if (!draft_) invalid(location.path, core::ProblemKind::missing);
      return;
    }
    if (has_component(component->as_string()) &&
        detail::generated_spring_slider(
            qualified_program_component_type(
                core::ControllableComponentId(component->as_string()), bundle_, source_),
            element->as_string()))
      return;
    emit("collision_rule_spring_slider_unresolved", location,
         {{"component_id", text(component->as_string())},
          {"element_id", text(element->as_string())}});
  }

  void condition(const CanonicalValue &value,
                 const ProgramReferenceLocation &location, std::size_t depth) {
    if (depth > 8U || !value.is_object() || value.as_object().size() != 1U)
      invalid(location.path, core::ProblemKind::invalid_value);
    const auto &[op, operand] = value.as_object().front();
    if (op == "all" || op == "any") {
      if (!operand.is_array())
        invalid(location.path, core::ProblemKind::wrong_type);
      for (std::size_t i = 0; i < operand.as_array().size(); ++i) {
        auto nested = location;
        nested.path += "/" + op + "/" + std::to_string(i);
        condition(operand.as_array()[i], nested, depth + 1U);
      }
    } else if (op == "not") {
      auto nested = location;
      nested.path += "/not";
      condition(operand, nested, depth + 1U);
    } else if (op == "compare") {
      const auto &compared = member(operand, "operand");
      if (const auto *signal = compared.is_object()
                                   ? compared.find_object_member("signal")
                                   : nullptr) {
        auto nested = location;
        nested.path += "/compare/operand/signal";
        reference(signal, "signal_reference", nested);
        require_signal_direction(*signal, nested);
        const auto *component = signal->find_object_member("component_id");
        const auto *name = signal->find_object_member("signal_name");
        if (component && component->is_string() && name && name->is_string()) {
          const auto &matches = signal_matches(component->as_string(), name->as_string());
          if (matches.size() == 1U) {
            const auto checked = detail::check_program_signal_comparison(
                matches.front().descriptor, member(operand, "op"), member(operand, "value"));
            if (!checked.ok()) {
              if (core::HasReason(checked.error(),
                                  core::ErrorReason::io_signal_type_mismatch)) {
                // The checker's error is the row's typed cause (C18); the
                // payload carries only the decided members.
                emit("signal_type_mismatch", nested,
                     {{"component_id", text(component->as_string())},
                      {"signal_name", text(name->as_string())}},
                     checked.error().cause
                         ? core::ErrorOf(*checked.error().cause)
                         : checked.error());
              } else {
                throw core::TypedError(checked.error());
              }
            }
          }
        }
      }
    } else {
      invalid(location.path, core::ProblemKind::invalid_value);
    }
  }

  void non_node_references(const CanonicalValue &program) {
    const auto check_typed = [&](const CanonicalValue &row,
                                 std::string_view field,
                                 const std::string &path) {
      const auto *type = row.find_object_member("type");
      const auto *value = row.find_object_member(field);
      if (!type || !type->is_string() || !value)
        return;
      const char *schema_name =
          type->as_string() == "tcp_entry" ? "tcp_entry" : nullptr;
      if (schema_name) {
        const auto *definition =
            catalog_.schema_types.find_object_member(schema_name);
        if (!definition)
          invalid(path, core::ProblemKind::missing);
        walk(value, *definition, {path + "/" + std::string(field), {}, {}}, 0U);
        mounted_frame(*value, {path + "/" + std::string(field), {}, {}});
      } else if (type->as_string() == "stored_pose") {
        const auto *pose_ref = value->find_object_member("frame_ref");
        const auto *definition =
            catalog_.schema_types.find_object_member("pose_frame_ref");
        if (!definition)
          invalid(path, core::ProblemKind::missing);
        if (pose_ref)
          walk(pose_ref, *definition,
               {path + "/" + std::string(field) + "/frame_ref", {}, {}}, 0U);
      }
    };
    if (const auto *parameters = program.find_object_member("parameters")) {
      if (!parameters->is_array())
        invalid("/parameters", core::ProblemKind::wrong_type);
      for (std::size_t i = 0; i < parameters->as_array().size(); ++i)
        check_typed(parameters->as_array()[i], "default",
                    "/parameters/" + std::to_string(i));
    }
    if (const auto *blackboard = program.find_object_member("blackboard")) {
      const auto *keys = blackboard->find_object_member("keys");
      if (keys) {
        if (!keys->is_array())
          invalid("/blackboard/keys", core::ProblemKind::wrong_type);
        for (std::size_t i = 0; i < keys->as_array().size(); ++i) {
          const auto &row = keys->as_array()[i];
          const std::string path = "/blackboard/keys/" + std::to_string(i);
          check_typed(row, "initial", path);
          if (const auto *frames = row.find_object_member("allowed_frames")) {
            const auto *definition =
                catalog_.schema_types.find_object_member("pose_frame_ref");
            if (!definition || !frames->is_array())
              invalid(path, core::ProblemKind::invalid_value);
            for (std::size_t j = 0; j < frames->as_array().size(); ++j)
              walk(&frames->as_array()[j], *definition,
                   {path + "/allowed_frames/" + std::to_string(j), {}, {}}, 0U);
          }
        }
      }
    }
    if (const auto *scene = program.find_object_member("scene")) {
      for (std::size_t i = 0; i < scene->as_array().size(); ++i) {
        const auto &row = scene->as_array()[i];
        const auto *pose = row.find_object_member("pose");
        if (!pose || !pose->is_object())
          continue;
        const auto *frame_ref = pose->find_object_member("frame_ref");
        if (!frame_ref || !frame_ref->is_object())
          continue;
        const auto *kind = frame_ref->find_object_member("kind");
        if (kind && kind->is_string() &&
            (kind->as_string() == "component_frame" ||
             kind->as_string() == "target_frame")) {
          reference(frame_ref->find_object_member("frame"), "frame_reference",
                    {"/scene/" + std::to_string(i) + "/pose/frame_ref/frame",
                     {},
                     {}});
        }
      }
    }
  }

  // `mounted_component`: OD-372, the frame may also be a target frame of a
  // component mounted on the target's robot that its kinematics places.
  void mounted_frame(const CanonicalValue &value,
                     const ProgramReferenceLocation &location,
                     bool nested_frame = true, bool mounted_component = false) {
    if (!map_ || !value.is_object())
      return;
    const auto *target = value.find_object_member("target");
    const auto *frame = value.find_object_member("frame");
    if (!target || !frame || !target->is_object() || !frame->is_object())
      return;
    const auto *tc = target->find_object_member("component_id");
    const auto *ti = target->find_object_member("command_target_id");
    const auto *fc = frame->find_object_member("component_id");
    const auto *fi = frame->find_object_member("frame_id");
    if (!tc || !ti || !fc || !fi || !tc->is_string() || !ti->is_string() ||
        !fc->is_string() || !fi->is_string())
      return;
    if (!has_component(tc->as_string()) || !has_component(fc->as_string()))
      return;
    if (target_status(tc->as_string(), ti->as_string()))
      return;
    const auto matches = find_program_frame_matches(
        {core::ControllableComponentId(fc->as_string()), core::FrameRoleId(fi->as_string())}, *map_);
    if (matches.size() != 1U)
      return;
    const auto &physical = matches.front();
    const auto *target_resolution =
        map_->find_target(core::ControllableComponentId(tc->as_string()),
                          core::CommandTargetId(ti->as_string()));
    if (!target_resolution)
      invalid(location.path, core::ProblemKind::missing);
    const auto lists_frame = [&](const CompositionTargetResolution &target) {
      return std::any_of(
          target.frames.begin(), target.frames.end(), [&](const auto &entry) {
            const auto *resolved =
                std::get_if<CompositionComponentModelFrame>(&entry.frame);
            return resolved &&
                   resolved->controllable_component_id.value() ==
                       fc->as_string() &&
                   resolved->model_instance_id == physical.model_instance_id &&
                   resolved->model_revision == physical.model_revision &&
                   resolved->compiled_frame_name == physical.compiled_frame_name;
          });
    };
    const core::ControllableComponentId robot(tc->as_string());
    const bool own = lists_frame(*target_resolution) &&
                     map_->kinematic_index().carries(
                         robot, core::ControllableComponentId(fc->as_string()));
    const bool mounted =
        mounted_component && fc->as_string() != tc->as_string() &&
        map_->kinematic_index().places_mounted_frame(
            robot, physical.compiled_frame_name) &&
        std::any_of(map_->targets().begin(), map_->targets().end(),
                    [&](const auto &target) {
                      return target.controllable_component_id.value() ==
                                 fc->as_string() &&
                             lists_frame(target);
                    });
    if (!own && !mounted) {
      auto nested = location;
      if (nested_frame) nested.path += "/frame";
      emit("frame_not_mounted", nested,
           {{"component_id", text(fc->as_string())},
            {"frame_id", text(fi->as_string())},
            {"target_component_id", text(tc->as_string())},
            {"command_target_id", text(ti->as_string())}});
    }
  }

  // `mounted_component`: OD-372, the body may also be a body of a component
  // mounted on the target's robot.
  void target_body(const CanonicalValue &target, const CanonicalValue &body,
                   const ProgramReferenceLocation &location,
                   bool mounted_component = false) {
    if (!map_ || !target.is_object() || !body.is_object()) return;
    const auto *tc = target.find_object_member("component_id");
    const auto *ti = target.find_object_member("command_target_id");
    const auto *bc = body.find_object_member("component_id");
    const auto *bi = body.find_object_member("collision_body_id");
    if (!tc || !ti || !bc || !bi || !tc->is_string() || !ti->is_string() ||
        !bc->is_string() || !bi->is_string() || !has_component(tc->as_string()) ||
        !has_component(bc->as_string()) || target_status(tc->as_string(), ti->as_string()))
      return;
    const auto matches = find_program_collision_body_matches(
        {core::ControllableComponentId(bc->as_string()), core::CollisionBodyRoleId(bi->as_string())}, *map_);
    if (matches.size() != 1U) return;
    const auto *selected = map_->find_target(core::ControllableComponentId(tc->as_string()),
                                             core::CommandTargetId(ti->as_string()));
    if (!selected) invalid(location.path, core::ProblemKind::missing);
    const auto &physical = matches.front();
    const auto provides = [&](const CompositionTargetResolution &target) {
      return !physical.compiled_collision_body_names.empty() &&
          std::any_of(target.collision_bodies.begin(), target.collision_bodies.end(),
                      [&](const auto &candidate) {
            return candidate.model_instance_id == physical.model_instance_id &&
                std::all_of(physical.compiled_collision_body_names.begin(),
                            physical.compiled_collision_body_names.end(), [&](const auto &name) {
                  return std::find(candidate.compiled_link_names.begin(), candidate.compiled_link_names.end(), name) !=
                         candidate.compiled_link_names.end();
                });
          });
    };
    const bool provided =
        provides(*selected) ||
        (mounted_component && bc->as_string() != tc->as_string() &&
         std::any_of(map_->targets().begin(), map_->targets().end(), [&](const auto &target) {
           return target.controllable_component_id.value() == bc->as_string() && provides(target);
         }));
    if (!provided || !map_->kinematic_index().carries(
                         core::ControllableComponentId(tc->as_string()),
                         core::ControllableComponentId(bc->as_string())))
      emit("collision_body_not_mounted", location,
           {{"component_id", text(bc->as_string())}, {"collision_body_id", text(bi->as_string())},
            {"target_component_id", text(tc->as_string())}, {"command_target_id", text(ti->as_string())}});
  }

  void check_matches(std::string_view kind, const std::string &component,
                     const std::string &field, const std::string &identity,
                     const ProgramReferenceLocation &location,
                     std::vector<std::string> &matches,
                     std::string_view missing_code,
                     CanonicalValue::Array qualified_candidates = {}) {
    if (matches.empty()) {
      emit(std::string(missing_code), location,
           {{"component_id", text(component)}, {field, text(identity)}});
    } else if (matches.size() > 1U) {
      std::sort(matches.begin(), matches.end());
      CanonicalValue::Array candidates;
      for (const auto &candidate : matches)
        candidates.emplace_back(candidate);
      CanonicalValue::Object payload{
          {"reference_kind", text(kind.substr(0, kind.size() - 10U))},
          {"component_id", text(component)},
          {"identity", text(identity)},
          {"candidate_ids", CanonicalValue(std::move(candidates))}};
      if (!qualified_candidates.empty())
        payload.emplace_back("candidates", CanonicalValue(std::move(qualified_candidates)));
      emit("reference_ambiguous", location, std::move(payload));
    }
  }

  const CanonicalValue &schema(const CanonicalValue &original) const {
    const CanonicalValue *current = &original;
    for (std::size_t i = 0; i < 64U; ++i) {
      if (!current->is_object())
        invalid("catalog.schema", core::ProblemKind::wrong_type);
      const auto *ref = current->find_object_member("schema_ref");
      if (!ref)
        return *current;
      constexpr std::string_view prefix = "#/schema_types/";
      if (!ref->is_string() || !ref->as_string().starts_with(prefix))
        invalid("catalog.schema", core::ProblemKind::invalid_value);
      current = catalog_.schema_types.find_object_member(
          ref->as_string().substr(prefix.size()));
      if (!current)
        invalid("catalog.schema", core::ProblemKind::missing);
    }
    invalid("catalog.schema", core::ProblemKind::too_large);
  }

  bool condition_matches(const CanonicalValue &condition,
                         const CanonicalValue &object) const {
    if (!condition.is_object())
      invalid("catalog.requirements", core::ProblemKind::invalid_value);
    for (const auto &[key, expected] : condition.as_object()) {
      const auto *actual = object.find_object_member(key);
      if (!actual) return false;
      if (expected.is_array()) {
        if (std::find(expected.as_array().begin(), expected.as_array().end(), *actual) ==
            expected.as_array().end()) return false;
      } else if (*actual != expected) return false;
    }
    return true;
  }

  bool required_property(const CanonicalValue &parent_schema,
                         const CanonicalValue &property_schema,
                         const CanonicalValue &object,
                         std::string_view name) const {
    if (const auto *required = parent_schema.find_object_member("required")) {
      if (!required->is_array())
        invalid("catalog.requirements", core::ProblemKind::wrong_type);
      for (const auto &item : required->as_array())
        if (item.is_string() && item.as_string() == name)
          return true;
    }
    if (const auto *when =
            property_schema.find_object_member("required_when")) {
      return condition_matches(*when, object);
    }
    return false;
  }

  void walk(const CanonicalValue *value, const CanonicalValue &definition,
            const ProgramReferenceLocation &location, std::size_t depth) {
    if (depth > 256U)
      invalid(location.path, core::ProblemKind::too_large);
    const auto &resolved = schema(definition);
    if (const auto *type = resolved.find_object_member("type");
        type && type->is_string() &&
        type->as_string() == "component_interrupt_condition") {
      if (value)
        condition(*value, location, 1U);
      return;
    }
    if (const auto *semantic = resolved.find_object_member("semantic_type");
        semantic && semantic->is_string()) {
      const auto &kind = semantic->as_string();
      if (kind == "target_reference" || kind == "signal_reference" ||
          kind == "frame_reference" || kind == "collision_body_reference") {
        reference(value, kind, location);
        return;
      }
      if (kind == "scene_resource" && value && value->is_string() &&
          !scene_ids_.contains(value->as_string()))
        emit("scene_resource_missing", location,
             {{"scene_resource_id", text(value->as_string())}});
    }
    if (!value)
      return;
    if (const auto *ref = definition.find_object_member("schema_ref");
        ref && ref->is_string() &&
        (ref->as_string() == "#/schema_types/tcp_selector" ||
         ref->as_string() == "#/schema_types/tcp_entry"))
      mounted_frame(*value, location);
    if (const auto *ref = definition.find_object_member("schema_ref");
        ref && ref->is_string() &&
        ref->as_string() == "#/schema_types/mock_signal_simulation" &&
        value->is_object()) {
      if (const auto *signal = value->find_object_member("signal")) {
        auto nested = location;
        nested.path += "/signal";
        require_signal_direction(*signal, nested);
      }
    }
    // A motion trigger sets an output of its component (spec 420 §9.2).
    if (const auto *ref = definition.find_object_member("schema_ref");
        ref && ref->is_string() &&
        ref->as_string() == "#/schema_types/motion_trigger" &&
        value->is_object()) {
      if (const auto *signal = value->find_object_member("signal")) {
        auto nested = location;
        nested.path += "/signal";
        require_signal_direction(*signal, nested, core::IoSignalDirection::kOutput);
      }
    }
    if (value->is_object()) {
      const auto *properties = resolved.find_object_member("properties");
      if (!properties || !properties->is_object())
        return;
      for (const auto &[name, child_schema] : properties->as_object()) {
        const auto *child = value->find_object_member(name);
        if (!child && !required_property(resolved, child_schema, *value, name))
          continue;
        auto nested = location;
        nested.path += "/" + pointer_token(name);
        walk(child, child_schema, nested, depth + 1U);
      }
    } else if (value->is_array()) {
      const auto *items = resolved.find_object_member("items");
      if (!items)
        return;
      for (std::size_t i = 0; i < value->as_array().size(); ++i) {
        auto nested = location;
        nested.path += "/" + std::to_string(i);
        walk(&value->as_array()[i], *items, nested, depth + 1U);
      }
    }
  }

  void node_capabilities(const CanonicalValue &entry,
                         const CanonicalValue &parameters,
                         const std::string &path, const std::string &instance,
                         Elements &commands) {
    const auto &requirements = member(entry, "required_capabilities");
    const auto &definitions = member(entry, "parameters");
    if (!requirements.is_array() || !definitions.is_array())
      invalid(path, core::ProblemKind::wrong_type);
    const auto effective =
        [&](const std::string &id) -> const CanonicalValue * {
      if (const auto *selected = parameters.find_object_member(id))
        return selected;
      for (const auto &definition : definitions.as_array()) {
        const auto &name = member(definition, "id");
        if (name.is_string() && name.as_string() == id)
          return definition.find_object_member("default");
      }
      invalid(path, core::ProblemKind::missing);
    };
    for (const auto &requirement : requirements.as_array()) {
      if (const auto *when = requirement.find_object_member("when")) {
        const auto &id = member(*when, "parameter");
        if (!id.is_string())
          invalid(path, core::ProblemKind::invalid_value);
        const auto *selected = effective(id.as_string());
        if (!selected || *selected != member(*when, "equals"))
          continue;
      }
      const auto &id_value = member(requirement, "capability_id");
      const auto &scope_value = member(requirement, "scope");
      if (!id_value.is_string() || !scope_value.is_string())
        invalid(path, core::ProblemKind::invalid_value);
      const auto &id = id_value.as_string();
      const auto *descriptor = core::find_builtin_capability_definition(id);
      if (!descriptor)
        invalid(path, core::ProblemKind::unknown_reference);
      if (scope_value.as_string() == "cell_global") {
        auto found = cell_capability_status_.find(id);
        if (found == cell_capability_status_.end()) {
          const core::ProgramCapabilityRequirementDTO wanted{
              core::CapabilityId(id),
              core::CapabilityDefinitionRevision(std::string(descriptor->capability_definition_revision)),
              core::ProgramCapabilityDisposition::kRequired};
          found = cell_capability_status_
                      .emplace(id, probe_program_cell_capability(wanted, bundle_, source_))
                      .first;
        }
        if (!found->second)
          emit("cell_capability_missing", {path, instance, {}},
               {{"capability_id", text(id)}});
        if (notices_ && found->second && id.starts_with("simulator.control."))
          commands.emplace("simulator", "", "");
        continue;
      }
      const auto &selector = member(requirement, "target_parameter");
      if (!selector.is_string())
        invalid(path, core::ProblemKind::invalid_value);
      const auto *effectful = requirement.find_object_member("effectful");
      const bool command = notices_ && effectful && effectful->is_bool() && effectful->as_bool();
      const auto check = [&](const CanonicalValue *selected, const std::string &parameter_path)
          -> std::optional<ElementKey> {
        if (!selected || !selected->is_object())
          return std::nullopt;
        const auto *component = selected->find_object_member("component_id");
        if (!component || !component->is_string() ||
            !has_component(component->as_string()))
          return std::nullopt;
        const auto *target = selected->find_object_member("command_target_id");
        const auto *signal = selected->find_object_member("signal_name");
        std::optional<ProgramSignalMatch> signal_match;
        if (signal && signal->is_string()) {
          const auto matches = signal_matches(component->as_string(), signal->as_string());
          if (matches.size() != 1U)
            return std::nullopt;
          signal_match = matches.front();
        }
        if ((!target || !target->is_string()) && !signal_match)
          return std::nullopt;
        const auto &target_id = signal_match ? signal_match->retained->command_target_id.value()
                                             : target->as_string();
        if (target_status(component->as_string(), target_id))
          return std::nullopt;
        const ProgramReferenceLocation location{
            parameter_path, instance,
            selector.as_string()};
        if (signal_match && (id == "io.gpio.get_input" ||
                           id == "io.gpio.wait_for_input" ||
                           id == "io.gpio.set_output")) {
          const auto expected = id == "io.gpio.set_output"
                                    ? core::IoSignalDirection::kOutput
                                    : core::IoSignalDirection::kInput;
          const auto actual = signal_match->descriptor.direction;
          if (actual != expected)
            emit("signal_direction_mismatch", location,
                 {{"component_id", text(component->as_string())},
                  {"signal_name", text(signal->as_string())},
                  {"expected_direction",
                   text(expected == core::IoSignalDirection::kInput ? "input"
                                                                    : "output")},
                  {"actual_direction",
                   text(actual == core::IoSignalDirection::kInput ? "input"
                                                                  : "output")}});
          if (expected == core::IoSignalDirection::kInput &&
              signal_match->retained->provider.profile == kSystemCarriedObjectProfile)
            return std::nullopt;
        }
        const core::ProgramCapabilityRequirementDTO wanted{
            core::CapabilityId(id),
            core::CapabilityDefinitionRevision(
                std::string(descriptor->capability_definition_revision)),
            core::ProgramCapabilityDisposition::kRequired};
        const auto status =
            capability_status(component->as_string(), target_id, wanted);
        if (status == ProgramBindingUnresolvedReason::kCapabilityUnavailable)
          emit("capability_missing", location,
               {{"component_id", text(component->as_string())},
                {"command_target_id", text(target_id)},
                {"capability_id", text(id)}});
        if (!command || status) return std::nullopt;
        if (!signal_match) return ElementKey{"target", component->as_string(), target_id};
        if (signal_match->descriptor.direction != core::IoSignalDirection::kOutput)
          return std::nullopt;
        return ElementKey{"io", component->as_string(), ""};
      };
      // OD-432: with `target_item_field`, each item of a list parameter.
      const auto *item_field = requirement.find_object_member("target_item_field");
      const std::string parameter_path = path + "/parameters/" + pointer_token(selector.as_string());
      const auto *selected = effective(selector.as_string());
      if (item_field != nullptr && item_field->is_string()) {
        if (selected != nullptr && selected->is_array()) {
          std::optional<ElementKey> element;
          bool same_element = command;
          for (std::size_t index = 0U; index < selected->as_array().size(); ++index) {
            auto item = check(selected->as_array()[index].find_object_member(item_field->as_string()),
                              parameter_path + "/" + std::to_string(index) + "/" +
                                  pointer_token(item_field->as_string()));
            if (!item || (element && *element != *item)) same_element = false;
            element = std::move(item);
          }
          if (same_element && element) commands.insert(std::move(*element));
        }
      } else {
        if (auto element = check(selected, parameter_path)) commands.insert(std::move(*element));
      }
    }
  }

  // The run-time TCP rule (`select_robot_tcp`) applied to each selector the
  // Program writes; Current and key-sourced selectors resolve at run time.
  void tcp_selectors(const CanonicalValue &definitions,
                     const CanonicalValue &parameters, const std::string &path,
                     const std::string &instance) {
    if (!map_) return;
    const auto robot = string_reference(parameters.find_object_member("target"), "command_target_id");
    if (!robot) return;
    for (const auto &definition : definitions.as_array()) {
      const auto *ref = definition.find_object_member("schema_ref");
      if (const auto *nested = definition.find_object_member("schema"); nested && nested->is_object())
        ref = nested->find_object_member("schema_ref");
      if (!ref || !ref->is_string() || ref->as_string() != "#/schema_types/tcp_selector") continue;
      const auto &id = member(definition, "id").as_string();
      const auto *selector = parameters.find_object_member(id);
      const auto *kind = selector && selector->is_object() ? selector->find_object_member("kind") : nullptr;
      if (!kind || !kind->is_string() || kind->as_string() == "current") continue;
      const auto target = string_reference(selector->find_object_member("target"), "command_target_id");
      if (!target) continue;
      const ProgramReferenceLocation location{path + "/parameters/" + pointer_token(id), instance, id};
      std::optional<core::TcpEntryReferenceDTO> entry;
      if (kind->as_string() == "default_of_target") {
        const auto *tcp = map_->kinematic_index().default_tcp_of(target->component_id);
        if (!tcp) {
          emit("default_tcp_unavailable", location,
               {{"component_id", text(target->component_id.value())},
                {"command_target_id", text(target->command_target_id.value())}});
          continue;
        }
        entry = core::TcpEntryReferenceDTO{{target->component_id, tcp->command_target_id},
                                           {target->component_id, tcp->frame_role_id}};
      } else {
        const auto *frame = selector->find_object_member("frame");
        const auto *fc = frame && frame->is_object() ? frame->find_object_member("component_id") : nullptr;
        const auto *fi = frame && frame->is_object() ? frame->find_object_member("frame_id") : nullptr;
        if (!fc || !fi || !fc->is_string() || !fi->is_string() || !has_component(fc->as_string()))
          continue;
        entry = core::TcpEntryReferenceDTO{
            *target, {core::ControllableComponentId(fc->as_string()), core::FrameRoleId(fi->as_string())}};
        // A frame outside its target is the frame reference's own finding.
        if (!entry_frame_of_target(*entry)) continue;
      }
      const auto rows = robot_tcps(*robot);
      if (!rows) continue;
      const auto selected = select_robot_tcp(*map_, robot->component_id, *rows, *entry);
      if (selected.ok()) continue;
      CanonicalValue::Object payload{
          {"component_id", text(entry->frame.component_id.value())},
          {"frame_id", text(entry->frame.frame_id.value())},
          {"target_component_id", text(robot->component_id.value())},
          {"command_target_id", text(robot->command_target_id.value())}};
      emit(link::EnumNameErrorReason(selected.error().reason.value()), location,
           std::move(payload));
    }
  }

  // A gripper whose owner holds no command state (display-only, or valves
  // written as mapped I/O) cannot answer a status node.
  void gripper_status(const CanonicalValue &parameters, const std::string &path,
                      const std::string &instance) {
    const auto target = string_reference(parameters.find_object_member("target"), "command_target_id");
    if (target && gripper_status_unavailable(bundle_.value().cell_graph, *target))
      emit("gripper_status_unavailable", {path + "/parameters/target", instance, std::string("target")},
           {{"component_id", text(target->component_id.value())},
            {"command_target_id", text(target->command_target_id.value())}});
  }

  // An existing target of an existing component, else nothing to check.
  std::optional<core::ProgramTargetReferenceDTO> string_reference(const CanonicalValue *value,
                                                                  std::string_view field) {
    const auto *component = value && value->is_object() ? value->find_object_member("component_id") : nullptr;
    const auto *target = value && value->is_object() ? value->find_object_member(field) : nullptr;
    if (!component || !target || !component->is_string() || !target->is_string() ||
        !has_component(component->as_string()) ||
        target_status(component->as_string(), target->as_string()))
      return std::nullopt;
    return core::ProgramTargetReferenceDTO{core::ControllableComponentId(component->as_string()),
                                           core::CommandTargetId(target->as_string())};
  }

  bool entry_frame_of_target(const core::TcpEntryReferenceDTO &entry) const {
    const auto *target = map_->find_target(entry.target.component_id, entry.target.command_target_id);
    return target && map_->kinematic_index().carries(entry.target.component_id, entry.frame.component_id) &&
           std::any_of(target->frames.begin(), target->frames.end(), [&](const auto &frame) {
             const auto *model = std::get_if<CompositionComponentModelFrame>(&frame.frame);
             return model && model->controllable_component_id == entry.frame.component_id &&
                    frame.frame_role_id == entry.frame.frame_id;
           });
  }

  // The moving robot's TCP list; none for a target that does not move.
  const std::vector<RobotTcp> *robot_tcps(const core::ProgramTargetReferenceDTO &robot) {
    const auto key = std::pair{robot.component_id.value(), robot.command_target_id.value()};
    if (const auto found = robot_tcps_.find(key); found != robot_tcps_.end())
      return found->second ? &*found->second : nullptr;
    const auto *descriptor = core::find_builtin_capability_definition("execution.trajectory.execute");
    if (!descriptor) invalid("catalog.capability", core::ProblemKind::unknown_reference);
    const core::ProgramCapabilityRequirementDTO motion{
        core::CapabilityId("execution.trajectory.execute"),
        core::CapabilityDefinitionRevision(std::string(descriptor->capability_definition_revision)),
        core::ProgramCapabilityDisposition::kRequired};
    std::optional<std::vector<RobotTcp>> rows;
    if (!capability_status(key.first, key.second, motion))
      rows = reference_probe::compile_robot_tcps(
          bundle_.value(), *map_, robot.component_id, robot.command_target_id,
          reference_probe::load_qualified_catalog_closure(bundle_.value(), source_).capabilities,
          source_);
    const auto &stored = robot_tcps_.emplace(key, std::move(rows)).first->second;
    return stored ? &*stored : nullptr;
  }

  Branch node(const CanonicalValue &value, const std::string &path,
            std::size_t depth) {
    if (depth > 256U || ++nodes_ > core::kMaxProgramTreeNodes)
      invalid(path, core::ProblemKind::too_large);
    const auto &node_id = member(value, "node_id");
    const auto &instance = member(value, "instance_id");
    const auto &parameters = member(value, "parameters");
    if (!node_id.is_string() || !instance.is_string() ||
        !parameters.is_object())
      invalid(path, core::ProblemKind::wrong_type);
    const auto found = catalog_.entries.find(node_id.as_string());
    if (found == catalog_.entries.end())
      invalid(path, core::ProblemKind::unknown_reference);
    const auto &definitions = member(found->second, "parameters");
    if (!definitions.is_array())
      invalid(path, core::ProblemKind::wrong_type);
    if (node_id.as_string() == "io.wait_for_input") {
      const auto *edge = parameters.find_object_member("edge");
      if (edge && edge->is_string() && edge->as_string() != "level")
        emit("io_watch_condition_unsupported",
             {path + "/parameters/edge", instance.as_string(), std::string("edge")},
             {{"edge", text(edge->as_string())}});
    }
    for (const auto &definition : definitions.as_array()) {
      const auto &id = member(definition, "id");
      if (!id.is_string())
        invalid(path, core::ProblemKind::invalid_value);
      const auto *selected = parameters.find_object_member(id.as_string());
      if (!selected)
        selected = definition.find_object_member("default");
      if (!selected) {
        const auto *required = definition.find_object_member("required");
        if (!required || !required->is_bool() || !required->as_bool())
          continue;
      }
      const auto *parameter_schema = definition.find_object_member("schema");
      if (!parameter_schema)
        parameter_schema = &definition;
      walk(selected, *parameter_schema,
           {path + "/parameters/" + pointer_token(id.as_string()),
            instance.as_string(), id.as_string()},
           0);
      // The key-typed schema takes its type from a literal blackboard key,
      // so a stored-pose value needs its frame checked explicitly.
      const auto &resolved = schema(*parameter_schema);
      const auto *from_key = resolved.find_object_member("value_type_from_key");
      const auto *key_name = from_key && from_key->is_string()
                                 ? parameters.find_object_member(from_key->as_string())
                                 : nullptr;
      const auto *blackboard = program_->find_object_member("blackboard");
      const auto *keys = blackboard ? blackboard->find_object_member("keys") : nullptr;
      if (selected && key_name && key_name->is_string() && keys && keys->is_array()) {
        for (const auto &key : keys->as_array()) {
          const auto *name = key.find_object_member("key");
          const auto *type = key.find_object_member("type");
          if (!name || !name->is_string() || name->as_string() != key_name->as_string() ||
              !type || !type->is_string() || type->as_string() != "stored_pose")
            continue;
          const auto *frame = selected->find_object_member("frame_ref");
          const auto *definition = catalog_.schema_types.find_object_member("pose_frame_ref");
          if (!definition) invalid(path, core::ProblemKind::missing);
          if (frame)
            walk(frame, *definition,
                 {path + "/parameters/" + pointer_token(id.as_string()) + "/frame_ref",
                  instance.as_string(), id.as_string()}, 0U);
          break;
        }
      }
    }
    if (const auto *target = parameters.find_object_member("target")) {
      if (const auto *base = parameters.find_object_member("base_frame")) {
        const CanonicalValue pair(CanonicalValue::Object{{"target", *target}, {"frame", *base}});
        mounted_frame(pair, {path + "/parameters/base_frame", instance.as_string(),
                             std::string("base_frame")}, false);
      }
    }
    // OD-372: the attach node's carrier frame and touch bodies may belong to
    // a component mounted on the target's robot.
    const bool attach = node_id.as_string() == "scene.attach_carried_object";
    if (const auto *carrier = parameters.find_object_member("carrier_frame_ref")) {
      const auto *target = parameters.find_object_member("tool_target");
      if (!target) target = parameters.find_object_member("target");
      if (target) {
        const CanonicalValue pair(CanonicalValue::Object{{"target", *target}, {"frame", *carrier}});
        mounted_frame(pair, {path + "/parameters/carrier_frame_ref", instance.as_string(),
                             std::string("carrier_frame_ref")}, false, attach);
      }
    }
    if (const auto *bodies = parameters.find_object_member("touch_bodies"); bodies && bodies->is_array()) {
      const auto *target = parameters.find_object_member("tool_target");
      if (!target) target = parameters.find_object_member("target");
      if (target)
        for (std::size_t i = 0; i < bodies->as_array().size(); ++i)
          target_body(*target, bodies->as_array()[i],
                      {path + "/parameters/touch_bodies/" + std::to_string(i),
                       instance.as_string(), std::string("touch_bodies")}, attach);
    }
    // The collision bodies that the node's collision rules select (a
    // collision_body, the body role of an attached_object) and the spring
    // sliders they switch on.
    if (const auto *rules = parameters.find_object_member("collision_rules");
        rules && rules->is_array()) {
      for (std::size_t i = 0; i < rules->as_array().size(); ++i) {
        const auto &row = rules->as_array()[i];
        if (!row.is_object()) continue;
        const std::string row_path =
            path + "/parameters/collision_rules/" + std::to_string(i);
        if (const auto *slider = row.find_object_member("spring_slider"))
          spring_slider(*slider, {row_path + "/spring_slider", instance.as_string(),
                                  std::string("collision_rules")});
        for (const std::string_view side : {"a", "b"}) {
          const auto *selections = row.find_object_member(side);
          if (!selections || !selections->is_array()) continue;
          for (std::size_t k = 0; k < selections->as_array().size(); ++k) {
            const auto &selection = selections->as_array()[k];
            const auto *kind =
                selection.is_object() ? selection.find_object_member("kind") : nullptr;
            if (!kind || !kind->is_string()) continue;
            const ProgramReferenceLocation location{
                row_path + "/" + std::string(side) + "/" + std::to_string(k),
                instance.as_string(), std::string("collision_rules")};
            if (kind->as_string() == "collision_body") {
              reference(&selection, "collision_body_reference", location);
            } else if (kind->as_string() == "attached_object") {
              const auto *component = selection.find_object_member("component_id");
              const auto *role = selection.find_object_member("collision_body_role_id");
              if (!component || !role) continue;
              const CanonicalValue body(CanonicalValue::Object{
                  {"component_id", *component}, {"collision_body_id", *role}});
              reference(&body, "collision_body_reference", location);
            }
          }
        }
      }
    }
    Branch branch;
    node_capabilities(found->second, parameters, path, instance.as_string(), branch.commands);
    tcp_selectors(definitions, parameters, path, instance.as_string());
    if (node_id.as_string() == "gripper.check_status" ||
        node_id.as_string() == "gripper.wait_for_status")
      gripper_status(parameters, path, instance.as_string());
    if (node_id.as_string() == "io.clear_outside_change") {
      const auto *selected = parameters.find_object_member("signal");
      const auto *component = selected ? selected->find_object_member("component_id") : nullptr;
      const auto *name = selected ? selected->find_object_member("signal_name") : nullptr;
      if (component && name && component->is_string() && name->is_string() &&
          has_component(component->as_string())) {
        const auto matches = signal_matches(component->as_string(), name->as_string());
        if (matches.size() == 1U &&
            matches.front().descriptor.direction != core::IoSignalDirection::kOutput)
          emit("signal_direction_mismatch",
               {path + "/parameters/signal", instance.as_string(), "signal"},
               {{"component_id", text(component->as_string())}, {"signal_name", text(name->as_string())},
                {"expected_direction", text("output")}, {"actual_direction", text("input")}});
        if (notices_ && matches.size() == 1U &&
            matches.front().descriptor.direction == core::IoSignalDirection::kOutput)
          branch.commands.emplace("io", component->as_string(), "");
      }
    }
    const auto &children = member(value, "children");
    if (!children.is_array())
      invalid(path, core::ProblemKind::wrong_type);
    const auto &kind = node_id.as_string();
    const bool parallel = kind == "parallel";
    bool shared_element = false;
    if (notices_) {
      const auto &execution = member(found->second, "execution");
      const auto &owner = member(execution, "owner_api").as_string();
      if (owner == "scene.transaction" || owner == "scene.carried_attachment")
        branch.commands.emplace("scene", "", "");
      if (kind == "rules.set_active" && known_rule(parameters))
        branch.commands.emplace("rules", "", "");
      if (kind == "kernel.cell_stop")
        branch.commands.emplace("cell", "", "");
      branch.polling_only = children.as_array().empty() ? polling_leaf(kind) : true;
    }
    if (kind == "data.exchange" && (notices_ || check_exchange_bindings_))
      inspect_data_exchange(value, parameters, branch.commands);
    for (std::size_t i = 0; i < children.as_array().size(); ++i) {
      auto child = node(children.as_array()[i], path + "/children/" + std::to_string(i),
                        depth + 1U);
      if (notices_) {
        branch.polling_only = branch.polling_only && child.polling_only;
        branch.commands.merge(child.commands);
        shared_element = shared_element || (parallel && !child.commands.empty());
      }
    }
    if (notices_) {
      if (shared_element)
        notice(core::event_codes::kElementCommandedByTwoBranches, path, instance.as_string());
      if (branch.polling_only && (kind == "repeat" || kind == "retry")) {
        const auto limit = kind == "repeat" ? "num_cycles" : "num_attempts";
        const auto *count = parameters.find_object_member(limit);
        const auto *sources = value.find_object_member("value_sources");
        const bool bound = sources && sources->is_object() && sources->find_object_member(limit);
        if (bound || !count ||
            (count->is_number() && (count->as_number() == -1.0 || count->as_number() > 1.0)))
          notice(core::event_codes::kLoopWithoutWait, path, instance.as_string());
      }
    }
    return branch;
  }

  const RetainedBundle &bundle_;
  const CanonicalValue *program_{};
  const std::optional<VerifiedRetainedModelMap> &map_;
  const ICatalogArtifactSource &source_;
  bool draft_;
  std::vector<ProgramReferenceNotice> *notices_;
  bool check_exchange_bindings_;
  QualifiedProgramCatalogView catalog_;
  std::vector<RetainedIoSignalConfiguration> signals_;
  std::map<std::pair<std::string, std::string>, std::vector<ProgramSignalMatch>>
      signal_matches_;
  std::map<std::pair<std::string, std::string>,
           std::optional<ProgramBindingUnresolvedReason>>
      target_status_;
  std::map<std::tuple<std::string, std::string, std::string, std::string>,
           std::optional<ProgramBindingUnresolvedReason>>
      capability_status_;
  std::map<std::string, bool> cell_capability_status_;
  std::map<std::pair<std::string, std::string>, std::optional<std::vector<RobotTcp>>> robot_tcps_;
  std::set<std::string> scene_ids_;
  std::size_t nodes_{};
  std::vector<ProgramReferenceDiagnostic> rows_;
  std::optional<detail::DataExchangeDevices> data_exchange_devices_;
  std::optional<detail::DataExchangeBlackboardKeys> data_exchange_keys_;
};

} // namespace

std::vector<ProgramReferenceDiagnostic> validate_program_references(
    const CanonicalValue &program, bool draft,
    const RetainedBundle &retained_bundle,
    const std::optional<VerifiedRetainedModelMap> &retained_model_map,
    const ICatalogArtifactSource &catalog_artifact_store,
    std::vector<ProgramReferenceNotice> *notices, bool check_exchange_bindings) {
  require_supported_program_format(program);
  std::vector<ProgramReferenceNotice> findings;
  auto diagnostics = Validator(retained_bundle, retained_model_map, catalog_artifact_store,
                               draft, notices == nullptr ? nullptr : &findings,
                               check_exchange_bindings).run(program);
  if (notices) *notices = std::move(findings);
  return diagnostics;
}

} // namespace manyforge::deployment
