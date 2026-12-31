#include "activation_deployment_intent_internal.hpp"

#include <algorithm>
#include <map>
#include <cmath>
#include <cstddef>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <manyforge_core/types/component_type.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_data_interfaces/description.hpp>
#include <manyforge_deployment/collision_rule_codec.hpp>
#include <manyforge_private_stream/history_record.hpp>

namespace manyforge::deployment::detail {
namespace {

using Array = CanonicalValue::Array;
using Object = CanonicalValue::Object;

constexpr std::string_view kApiVersion = "manyforge.deployment_intent.v4";
constexpr std::size_t kMaximumComponents = 128U;
constexpr std::size_t kMaximumAttachments = 256U;
constexpr std::size_t kMaximumPackageRoots = 128U;
constexpr std::size_t kMaximumTargets = 128U;
constexpr std::size_t kMaximumCustomTcps = 256U;

[[noreturn]] void fail(std::string path, const core::ProblemKind kind) {
  throw core::ProblemError(std::move(path), kind);
}

/// A refusal that names the token the value must be and the value found.
[[noreturn]] void fail_expecting_token(std::string path, const core::ProblemKind kind,
                                       std::string expected_token, std::string actual) {
  auto problem = core::ProblemError::Problem(std::move(path), kind);
  link::ExpectedTokenT expected;
  expected.token = std::move(expected_token);
  problem.expected.Set(std::move(expected));
  throw core::ProblemError(std::move(problem)).WithActual(std::move(actual));
}

[[nodiscard]] const Object &object(const CanonicalValue &value,
                                   std::string_view label) {
  const auto *result = std::get_if<Object>(&value.storage());
  if (result == nullptr) fail(std::string(label), core::ProblemKind::wrong_type);
  return *result;
}

[[nodiscard]] const Array &array(const CanonicalValue &value,
                                 std::string_view label) {
  const auto *result = std::get_if<Array>(&value.storage());
  if (result == nullptr) fail(std::string(label), core::ProblemKind::wrong_type);
  return *result;
}

[[nodiscard]] const CanonicalValue &member(const CanonicalValue &value,
                                           std::string_view name,
                                           std::string_view label) {
  const auto *result = value.find_object_member(name);
  if (result == nullptr)
    fail(std::string(label) + "." + std::string(name), core::ProblemKind::missing);
  return *result;
}

[[nodiscard]] const std::string &text(const CanonicalValue &value,
                                      std::string_view label) {
  const auto *result = std::get_if<std::string>(&value.storage());
  if (result == nullptr)
    fail(std::string(label), core::ProblemKind::wrong_type);
  if (result->empty())
    fail(std::string(label), core::ProblemKind::empty);
  return *result;
}

void require_fields(const CanonicalValue &value,
                    std::initializer_list<std::string_view> required,
                    std::initializer_list<std::string_view> optional,
                    std::string_view label) {
  const std::set<std::string, std::less<>> required_set(required.begin(),
                                                        required.end());
  std::set<std::string, std::less<>> allowed(required_set);
  allowed.insert(optional.begin(), optional.end());
  std::set<std::string, std::less<>> actual;
  for (const auto &[name, unused] : object(value, label)) {
    static_cast<void>(unused);
    actual.insert(name);
  }
  for (const auto &name : required_set) {
    if (!actual.contains(name)) {
      fail(std::string(label) + "." + name, core::ProblemKind::missing);
    }
  }
  for (const auto &name : actual) {
    if (!allowed.contains(name)) {
      fail(std::string(label) + "." + name, core::ProblemKind::unknown_member);
    }
  }
}

[[nodiscard]] bool portable_id(std::string_view value) noexcept {
  if (value.empty() || value.size() > 128U || value.front() < 'a' ||
      value.front() > 'z') {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](char character) {
    return (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') || character == '.' ||
           character == '_' || character == '-';
  });
}

[[nodiscard]] const std::string &portable_identifier(
    const CanonicalValue &value, std::string_view label) {
  const auto &result = text(value, label);
  if (!portable_id(result)) {
    fail(std::string(label), core::ProblemKind::invalid_identifier);
  }
  return result;
}

[[nodiscard]] bool valid_frame_prefix(std::string_view value) noexcept {
  if (value.empty()) return true;
  if (value.front() == '/' || value.back() != '/') return false;
  return std::all_of(value.begin(), value.end(), [](char character) {
    return (character >= 'a' && character <= 'z') ||
           (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9') || character == '_' ||
           character == '/';
  });
}

void require_source_reference(const CanonicalValue &value,
                              std::string_view label) {
  const auto &members = object(value, label);
  if (members.size() != 1U ||
      (members.front().first != "project_path" &&
       members.front().first != "external_path")) {
    fail(std::string(label), core::ProblemKind::cardinality);
  }
  static_cast<void>(text(members.front().second, label));
}

void require_model_source(const CanonicalValue &value, bool captured_has_srdf,
                          std::string_view label) {
  // OD-352, OD-357: a tool's parameters in place of urdf, srdf and
  // package_roots, inline (a mapping with `api_version`, which capture
  // validated) or a parameter file; the capture generated the URDF and SRDF
  // from them.
  if (value.is_object() && value.find_object_member("parameters") != nullptr) {
    require_fields(value, {"parameters"}, {}, label);
    const auto &parameters = member(value, "parameters", label);
    if (!parameters.is_object() || parameters.find_object_member("api_version") == nullptr)
      require_source_reference(parameters, std::string(label) + ".parameters");
    if (!captured_has_srdf)
      fail(std::string(label) + ".srdf", core::ProblemKind::mismatch);
    return;
  }
  require_fields(value, {"package_roots", "urdf"}, {"srdf", "jaw_geometry"}, label);
  require_source_reference(member(value, "urdf", label),
                           std::string(label) + ".urdf");
  const auto *srdf = value.find_object_member("srdf");
  if ((srdf != nullptr) != captured_has_srdf) {
    fail(std::string(label) + ".srdf", core::ProblemKind::mismatch);
  }
  if (srdf != nullptr) {
    require_source_reference(*srdf, std::string(label) + ".srdf");
  }
  const auto &roots = object(member(value, "package_roots", label),
                             std::string(label) + ".package_roots");
  if (roots.size() > kMaximumPackageRoots) {
    fail(std::string(label) + ".package_roots", core::ProblemKind::too_large);
  }
  for (const auto &[package_name, reference] : roots) {
    if (!portable_id(package_name) || package_name.find('.') != std::string::npos) {
      fail(std::string(label) + ".package_roots." + package_name,
           core::ProblemKind::invalid_identifier);
    }
    require_source_reference(
        reference, std::string(label) + ".package_roots." + package_name);
  }
  // Capture validates the slot selection against the card and bakes the
  // chosen meshes and links into the captured model.
  if (const auto *jaw = value.find_object_member("jaw_geometry"))
    static_cast<void>(object(*jaw, std::string(label) + ".jaw_geometry"));
}

void require_pose(const CanonicalValue &value, std::string_view label) {
  require_fields(value, {"orientation_xyzw", "position_m"}, {}, label);
  const auto require_coordinates = [&](std::string_view name,
                                       std::size_t expected) {
    const auto &coordinates =
        array(member(value, name, label), std::string(label) + "." +
                                           std::string(name));
    if (coordinates.size() != expected) {
      fail(std::string(label) + "." + std::string(name),
           core::ProblemKind::cardinality);
    }
    double norm = 0.0;
    for (const auto &coordinate : coordinates) {
      const auto *number = std::get_if<double>(&coordinate.storage());
      if (number == nullptr || !std::isfinite(*number)) {
        fail(std::string(label) + "." + std::string(name),
             core::ProblemKind::not_finite);
      }
      norm += *number * *number;
    }
    return norm;
  };
  static_cast<void>(require_coordinates("position_m", 3U));
  if (require_coordinates("orientation_xyzw", 4U) <= 1e-24) {
    fail(std::string(label) + ".orientation_xyzw", core::ProblemKind::invalid_value);
  }
}

// `custom_tcps`: `{tcp_id, parent_frame, pose, contact_bodies?}` rows,
// uniquely sorted by tcp_id, each pose with a unit quaternion. The compiler
// resolves parents and contact bodies.
[[nodiscard]] std::vector<ActivationCustomTcp>
custom_tcps(const CanonicalValue *value, std::string_view label) {
  std::vector<ActivationCustomTcp> result;
  if (value == nullptr) return result;
  const auto &rows = array(*value, label);
  if (rows.size() > kMaximumCustomTcps) {
    fail(std::string(label), core::ProblemKind::too_large);
  }
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    const std::string row_label =
        std::string(label) + "[" + std::to_string(index) + "]";
    require_fields(rows[index], {"parent_frame", "pose", "tcp_id"},
                   {"contact_bodies"}, row_label);
    const auto &tcp_id = portable_identifier(
        member(rows[index], "tcp_id", row_label), row_label + ".tcp_id");
    const auto &parent = text(member(rows[index], "parent_frame", row_label),
                              row_label + ".parent_frame");
    // The authoring pose: `position_m` plus `orientation` as either
    // `rpy_deg` (fixed-axis roll, pitch, yaw in degrees) or a unit `xyzw`.
    const auto &pose = member(rows[index], "pose", row_label);
    const std::string pose_label = row_label + ".pose";
    require_fields(pose, {"orientation", "position_m"}, {}, pose_label);
    const auto &orientation = member(pose, "orientation", pose_label);
    const bool rpy = orientation.find_object_member("rpy_deg") != nullptr;
    require_fields(orientation, {rpy ? "rpy_deg" : "xyzw"}, {},
                   pose_label + ".orientation");
    const auto numbers = [&](const CanonicalValue &value, std::size_t count,
                             const std::string &label) {
      const auto &values = array(value, label);
      double norm_squared = 0.0;
      if (values.size() != count)
        fail(label, core::ProblemKind::cardinality);
      for (const auto &coordinate : values) {
        const auto *number = std::get_if<double>(&coordinate.storage());
        if (number == nullptr || !std::isfinite(*number))
          fail(label, core::ProblemKind::not_finite);
        norm_squared += *number * *number;
      }
      return norm_squared;
    };
    static_cast<void>(numbers(member(pose, "position_m", pose_label), 3U,
                              pose_label + ".position_m"));
    if (rpy) {
      static_cast<void>(numbers(member(orientation, "rpy_deg", pose_label), 3U,
                                pose_label + ".orientation.rpy_deg"));
    } else if (std::abs(numbers(member(orientation, "xyzw", pose_label), 4U,
                                pose_label + ".orientation.xyzw") -
                        1.0) > 1e-6) {
      fail(pose_label + ".orientation.xyzw", core::ProblemKind::out_of_range);
    }
    if (!result.empty() && result.back().tcp_id == tcp_id)
      fail(std::string(label), core::ProblemKind::duplicate);
    if (!result.empty() && tcp_id < result.back().tcp_id)
      fail(std::string(label), core::ProblemKind::not_canonical);
    std::optional<std::vector<std::string>> contact_bodies;
    if (const auto *bodies = rows[index].find_object_member("contact_bodies")) {
      const std::string bodies_label = row_label + ".contact_bodies";
      contact_bodies.emplace();
      for (const auto &body : array(*bodies, bodies_label))
        contact_bodies->push_back(portable_identifier(body, bodies_label));
      std::sort(contact_bodies->begin(), contact_bodies->end());
      if (std::adjacent_find(contact_bodies->begin(), contact_bodies->end()) !=
          contact_bodies->end())
        fail(bodies_label, core::ProblemKind::duplicate);
    }
    result.push_back({tcp_id, parent, pose, std::move(contact_bodies)});
  }
  return result;
}

// `default_tcp: {command_target_id, frame_role_id}`. The compiler checks
// the pair against the component's TCPs.
[[nodiscard]] std::optional<core::ComponentDefaultTcpDTO>
default_tcp(const CanonicalValue *value, std::string_view label) {
  if (value == nullptr) return std::nullopt;
  require_fields(*value, {"command_target_id", "frame_role_id"}, {}, label);
  const std::string target_label = std::string(label) + ".command_target_id";
  const std::string role_label = std::string(label) + ".frame_role_id";
  return core::ComponentDefaultTcpDTO{
      core::CommandTargetId(portable_identifier(
          member(*value, "command_target_id", label), target_label)),
      core::FrameRoleId(portable_identifier(
          member(*value, "frame_role_id", label), role_label))};
}

void require_target_settings(const CanonicalValue &value,
                             std::string_view label) {
  const auto &settings = object(value, label);
  if (settings.size() > kMaximumTargets) {
    fail(std::string(label), core::ProblemKind::too_large);
  }
  for (const auto &[target_id, selected] : settings) {
    if (!portable_id(target_id)) {
      fail(std::string(label) + "." + target_id, core::ProblemKind::invalid_identifier);
    }
    const auto &row = object(selected, std::string(label) + "." + target_id);
    // OD-541 (4): the Deployment's override of the target's attached-object
    // limit, an integer of at least 1.
    for (const auto &[name, value] : row) {
      if (name != "max_attached_objects") continue;
      const auto path = std::string(label) + "." + target_id + "." + name;
      const auto *number = std::get_if<double>(&value.storage());
      if (number == nullptr) fail(path, core::ProblemKind::wrong_type);
      if (!std::isfinite(*number) || std::floor(*number) != *number ||
          *number < 1.0 ||
          *number > static_cast<double>(
                        core::kMaxComponentTypeAttachedObjectsPerTarget)) {
        fail(path, core::ProblemKind::out_of_range);
      }
    }
  }
}

[[nodiscard]] std::optional<std::string> optional_portable_identifier(
    const CanonicalValue *value, std::string_view label) {
  if (value == nullptr || value->is_null()) return std::nullopt;
  return portable_identifier(*value, label);
}

void require_mock_input_block(const CanonicalValue &value,
                              const std::string &label) {
  std::set<std::string> names;
  const auto &rows = array(value, label);
  for (std::size_t index = 0; index < rows.size(); ++index) {
    const auto &row = rows[index];
    const auto path = label + "[" + std::to_string(index) + "]";
    const auto &name = text(member(row, "signal_name", path), path + ".signal_name");
    if (!names.insert(name).second)
      fail(path + ".signal_name", core::ProblemKind::duplicate);

    const auto *slider = row.find_object_member("spring_slider");
    const CanonicalValue *fields;
    std::string fields_path;
    if (slider != nullptr) {
      require_fields(row, {"signal_name", "spring_slider", "b"},
                     {"maximum_sample_age_ms"}, path);
      const auto slider_path = path + ".spring_slider";
      require_fields(*slider, {"component_id", "element_id"}, {}, slider_path);
      for (const std::string_view key : {"component_id", "element_id"}) {
        static_cast<void>(portable_identifier(
            member(*slider, key, slider_path), slider_path + "." + std::string(key)));
      }
      fields = &row;
      fields_path = path;
    } else {
      require_fields(row, {"signal_name", "geometric_contact"}, {}, path);
      fields = &member(row, "geometric_contact", path);
      fields_path = path + ".geometric_contact";
      require_fields(*fields, {"robot_component_id", "a", "b"},
                     {"trip_depth_m", "release_depth_m", "maximum_sample_age_ms"},
                     fields_path);
    }
    for (const std::string_view side : {"a", "b"}) {
      const auto *selected = fields->find_object_member(side);
      if (selected != nullptr && array(*selected, fields_path + "." + std::string(side)).empty())
        fail(fields_path + "." + std::string(side), core::ProblemKind::empty);
    }
    for (const std::string_view key :
         {"trip_depth_m", "release_depth_m", "maximum_sample_age_ms"}) {
      if (const auto *selected = fields->find_object_member(key)) {
        const auto *number = std::get_if<double>(&selected->storage());
        const auto field_path = fields_path + "." + std::string(key);
        if (number == nullptr) fail(field_path, core::ProblemKind::wrong_type);
        if (!std::isfinite(*number)) fail(field_path, core::ProblemKind::not_finite);
        if (*number < 0.0) fail(field_path, core::ProblemKind::out_of_range);
      }
    }
  }
}

[[nodiscard]] const CanonicalValue *active_lane_block(
    const CanonicalValue &component, const std::optional<std::string> &lane,
    bool owner_row, bool arm_row, bool standalone_row, bool io_member,
    const std::string &label) {
  const auto *lanes = component.find_object_member("lanes");
  if (lanes == nullptr) return nullptr;

  const auto lanes_path = label + ".lanes";
  require_fields(*lanes, {}, {"mock", "isaac", "real"}, lanes_path);
  for (const auto &[name, block] : lanes->as_object()) {
    const auto path = lanes_path + "." + name;
    if (name == "real") {
      if (owner_row)
        require_fields(block, {}, {"device_address_ref"}, path);
      else if (standalone_row && arm_row)
        require_fields(block, {},
                       {"device_address_ref", "stop_lead_in_anchor", "controller_tcp_offset_sync"},
                       path);
      else if (arm_row)
        require_fields(block, {}, {"stop_lead_in_anchor", "controller_tcp_offset_sync"}, path);
      else
        require_fields(block, {}, {}, path);
    } else if (arm_row) {
      require_fields(block, {}, {"initial_joint_positions_rad"}, path);
    } else if (io_member) {
      require_fields(block, {}, {"mock_inputs"}, path);
    } else {
      require_fields(block, {}, {}, path);
    }
    if (const auto *ref = block.find_object_member("device_address_ref"))
      static_cast<void>(portable_identifier(*ref, path + ".device_address_ref"));
    if (const auto *anchor = block.find_object_member("stop_lead_in_anchor");
        anchor != nullptr && !anchor->is_string())
      fail(path + ".stop_lead_in_anchor", core::ProblemKind::wrong_type);
    if (const auto *sync = block.find_object_member("controller_tcp_offset_sync");
        sync != nullptr && !sync->is_bool())
      fail(path + ".controller_tcp_offset_sync", core::ProblemKind::wrong_type);
    if (const auto *positions = block.find_object_member("initial_joint_positions_rad")) {
      const auto field_path = path + ".initial_joint_positions_rad";
      for (const auto &position : array(*positions, field_path))
        if (!position.is_number()) fail(field_path, core::ProblemKind::wrong_type);
    }
    if (const auto *inputs = block.find_object_member("mock_inputs"))
      require_mock_input_block(*inputs, path + ".mock_inputs");
  }
  return lane.has_value() ? lanes->find_object_member(*lane) : nullptr;
}

[[nodiscard]] CanonicalValue project_lane_configuration(
    const CanonicalValue &configuration, const CanonicalValue *block,
    const std::string &label) {
  auto fields = object(configuration, label);
  for (const std::string_view name : {"device_address_ref", "initial_joint_positions_rad",
                                      "stop_lead_in_anchor", "controller_tcp_offset_sync"}) {
    if (configuration.find_object_member(name) != nullptr)
      fail(label + "." + std::string(name), core::ProblemKind::not_allowed);
  }
  if (block != nullptr) {
    const auto &active = block->as_object();
    fields.insert(fields.end(), active.begin(), active.end());
  }
  return CanonicalValue(std::move(fields));
}

// A component's lifecycle time budget (`configuration.
// lifecycle_command_timeout_s`, seconds, (0, 3600]); absent means the default.
void require_lifecycle_budget(const CanonicalValue &configuration,
                              const std::string &label) {
  const auto *budget =
      configuration.find_object_member("lifecycle_command_timeout_s");
  if (budget == nullptr) return;
  const auto *seconds = std::get_if<double>(&budget->storage());
  if (seconds == nullptr)
    fail(label + ".configuration.lifecycle_command_timeout_s",
         core::ProblemKind::wrong_type);
  if (!std::isfinite(*seconds) || !(*seconds > 0.0) || *seconds > 3600.0)
    fail(label + ".configuration.lifecycle_command_timeout_s",
         core::ProblemKind::out_of_range);
}

[[nodiscard]] bool valid_data_exchange_namespace(const std::string_view value) {
  if (value.empty() || value.front() != '/') return false;
  if (value == "/") return true;
  bool start = true;
  for (const char ch : value.substr(1)) {
    if (ch == '/') {
      if (start) return false;
      start = true;
      continue;
    }
    if (ch != '_' && !(ch >= 'A' && ch <= 'Z') &&
        !(ch >= 'a' && ch <= 'z') &&
        (start || !(ch >= '0' && ch <= '9')))
      return false;
    start = false;
  }
  return !start;
}

[[nodiscard]] CanonicalValue data_exchange_configuration(
    const CanonicalValue &component, const std::string &lane,
    const bool active, const std::string &label) {
  const auto config_path = label + ".configuration";
  const auto runtime_path = config_path + ".runtime_configuration";
  const auto &configuration = member(component, "configuration", label);
  require_fields(configuration, {"runtime_kind", "runtime_configuration"}, {}, config_path);
  const auto &runtime = member(configuration, "runtime_configuration", config_path);
  require_fields(runtime, {"description"}, {}, runtime_path);
  const auto &description_value = member(runtime, "description", runtime_path);
  const auto description = data::DecodeDescription(description_value);
  if (!description)
    fail(runtime_path + ".description", core::ProblemKind::invalid_value);
  for (std::size_t index = 0; index < description->operations.size(); ++index) {
    // The named values alone must fit the shared History record ceiling.
    // The enclosing record also holds the whole error and source metadata.
    if (data::MaxNamedValuesBytes(description->operations[index]) >=
        private_stream::history::kMaximumHistorianPayloadBytes)
      fail(runtime_path + ".description.operations[" + std::to_string(index) + "]",
           core::ProblemKind::too_large);
  }

  const auto lanes_path = label + ".lanes";
  const auto &lanes = member(component, "lanes", label);
  require_fields(lanes, {}, {"mock", "isaac", "real"}, lanes_path);
  if (lane != "mock" && lane != "isaac" && lane != "real")
    fail(label + ".lane", core::ProblemKind::unknown_reference);
  const auto *selected = lanes.find_object_member(lane);
  if (active && selected == nullptr)
    fail(lanes_path + "." + lane, core::ProblemKind::missing);
  for (const auto &[name, block] : lanes.as_object()) {
    const auto path = lanes_path + "." + name;
    require_fields(block, {}, {"mock_results", "ros_namespace"}, path);
    const auto *mock = block.find_object_member("mock_results");
    const auto *ns = block.find_object_member("ros_namespace");
    if ((mock == nullptr) == (ns == nullptr) ||
        (name == "mock" && mock == nullptr) || (name == "real" && ns == nullptr))
      fail(path, core::ProblemKind::cardinality);
    if (mock != nullptr && !data::DecodeStandIn(*description, *mock))
      fail(path + ".mock_results", core::ProblemKind::invalid_value);
    if (ns != nullptr && !valid_data_exchange_namespace(text(*ns, path + ".ros_namespace")))
      fail(path + ".ros_namespace", core::ProblemKind::invalid_identifier);
  }
  auto runtime_fields = runtime.as_object();
  if (selected != nullptr)
    runtime_fields.insert(runtime_fields.end(), selected->as_object().begin(),
                          selected->as_object().end());
  return CanonicalValue(Object{
      {"runtime_kind", CanonicalValue("data_exchange")},
      {"runtime_configuration", CanonicalValue(std::move(runtime_fields))}});
}

} // namespace

ActivationDeploymentIntent parse_activation_deployment_intent(
    const CanonicalValue &value,
    std::vector<CapturedComponentModelSource> captured_sources) {
  require_fields(
      value,
      {"api_version", "attachments", "collision_rules", "components",
       "policies"},
      {"assistant_model_components", "assistant_profile_id"},
      "root");
  if (text(member(value, "api_version", "root"), "api_version") !=
      kApiVersion) {
    fail("root.api_version", core::ProblemKind::version_unsupported);
  }

  const auto &components = array(member(value, "components", "root"),
                                 "components");
  if (components.size() > kMaximumComponents) {
    fail("root.components", core::ProblemKind::too_large);
  }
  // Model-free components (I/O devices, pose sources, AI models) own no model
  // source.
  const auto model_free_profile =
      [](const CanonicalValue &component) -> std::optional<std::string_view> {
    const auto *configuration = component.find_object_member("configuration");
    const auto *kind =
        configuration ? configuration->find_object_member("runtime_kind")
                      : nullptr;
    if (kind == nullptr || !kind->is_string()) return std::nullopt;
    if (kind->as_string() == "io_provider") return "io_device_v0";
    if (kind->as_string() == "pose_source") return "pose_source_v0";
    if (kind->as_string() == "ai_model") return "ai_model_v0";
    if (kind->as_string() == "data_exchange") return "data_exchange_v0";
    return std::nullopt;
  };
  // A lane-free adapter component (a sensor, `runtime_kind: sensor`, or the
  // assistant, `runtime_kind: assistant`) owns no model source and has no
  // lane.
  const auto is_lane_free = [](const CanonicalValue &component) {
    const auto *configuration = component.find_object_member("configuration");
    const auto *kind =
        configuration ? configuration->find_object_member("runtime_kind")
                      : nullptr;
    return kind != nullptr && kind->is_string() &&
           (kind->as_string() == "sensor" || kind->as_string() == "assistant");
  };
  // A simulator (`runtime_kind: simulator`, OD-427) or a perception
  // component (`runtime_kind: perception`, OD-460) owns no model source and
  // names its lane.
  const auto runtime_kind_is = [](const CanonicalValue &component,
                                  std::string_view expected) {
    const auto *configuration = component.find_object_member("configuration");
    const auto *kind =
        configuration ? configuration->find_object_member("runtime_kind")
                      : nullptr;
    return kind != nullptr && kind->is_string() && kind->as_string() == expected;
  };
  const auto is_simulator = [&](const CanonicalValue &component) {
    return runtime_kind_is(component, "simulator");
  };
  const auto is_perception = [&](const CanonicalValue &component) {
    return runtime_kind_is(component, "perception");
  };
  // A member names its owner; an owner is a row with neither
  // an owner, a model source nor a runtime kind; an I/O member has no model
  // source.
  const auto is_member = [](const CanonicalValue &component) {
    return component.find_object_member("owner") != nullptr;
  };
  const auto is_owner = [&](const CanonicalValue &component) {
    return !is_member(component) &&
           component.find_object_member("model_source") == nullptr &&
           !model_free_profile(component).has_value() &&
           (component.find_object_member("configuration") == nullptr ||
            component.find_object_member("configuration")
                    ->find_object_member("runtime_kind") == nullptr);
  };
  const auto has_source = [&](const CanonicalValue &component) {
    return !is_owner(component) && !model_free_profile(component) &&
           !is_lane_free(component) && !is_simulator(component) &&
           !is_perception(component) &&
           (!is_member(component) ||
            component.find_object_member("model_source") != nullptr);
  };
  const auto active = [](const CanonicalValue &component,
                         std::string_view label) {
    const auto *flag = component.find_object_member("active");
    if (flag == nullptr) return true;
    if (!flag->is_bool())
      fail(std::string(label) + ".active", core::ProblemKind::wrong_type);
    return flag->as_bool();
  };
  if (static_cast<std::size_t>(std::count_if(components.begin(), components.end(),
                                             has_source)) !=
      captured_sources.size())
    fail("root.components", core::ProblemKind::mismatch);
  // Member lane blocks use the owner's selection, regardless of row order.
  struct OwnerSelection {
    bool active;
    std::string lane;
  };
  std::map<std::string, OwnerSelection, std::less<>> owners;
  for (std::size_t index = 0U; index < components.size(); ++index) {
    const auto &component = components[index];
    const std::string label = "components[" + std::to_string(index) + "]";
    if (!is_owner(component)) continue;
    owners.emplace(portable_identifier(member(component, "component_id", label),
                                       label + ".component_id"),
                   OwnerSelection{active(component, label),
                                  portable_identifier(member(component, "lane", label),
                                                      label + ".lane")});
  }
  std::set<std::string, std::less<>> dropped;
  for (std::size_t index = 0U; index < components.size(); ++index) {
    const auto &component = components[index];
    const std::string label = "components[" + std::to_string(index) + "]";
    const auto &component_id = portable_identifier(
        member(component, "component_id", label), label + ".component_id");
    if (!is_member(component)) {
      if (is_owner(component) && !owners.at(component_id).active)
        dropped.insert(component_id);
      continue;
    }
    const auto &owner = portable_identifier(member(component, "owner", label),
                                            label + ".owner");
    const auto found = owners.find(owner);
    if (found == owners.end())
      throw core::TypedError(core::MakeError("deployment_member_owner_missing"));
    const bool member_active = active(component, label);
    if (member_active && !found->second.active)
      throw core::TypedError(core::MakeError("deployment_member_owner_inactive"));
    if (!member_active) dropped.insert(component_id);
  }
  const auto &attachments =
      array(member(value, "attachments", "root"), "attachments");
  if (attachments.size() > kMaximumAttachments) {
    fail("root.attachments", core::ProblemKind::too_large);
  }
  // A mounted child takes its placement from the attachment: it omits
  // root_pose_in_cell, and the optional pose defaults to identity. The cell
  // graph and structural validation own references, interfaces and capacity.
  std::set<std::string, std::less<>> mounted_components;
  for (std::size_t index = 0U; index < attachments.size(); ++index) {
    const auto &attachment = attachments[index];
    const std::string label = "attachments[" + std::to_string(index) + "]";
    // `calibration`: a camera's hand-eye record beside its mount pose
    // (OD-471 F4); the compiler checks it against the camera and the pose.
    require_fields(attachment, {"child", "parent"},
                   {"calibration", "collision_exclusions", "pose", "primary"}, label);
    if (const auto *primary = attachment.find_object_member("primary");
        primary != nullptr && !primary->is_bool())
      fail(label + ".primary", core::ProblemKind::wrong_type);
    if (const auto *exclusions =
            attachment.find_object_member("collision_exclusions");
        exclusions != nullptr) {
      const std::string exclusions_label = label + ".collision_exclusions";
      const auto &pairs = array(*exclusions, exclusions_label);
      std::set<std::pair<std::string, std::string>> seen;
      for (std::size_t pair_index = 0U; pair_index < pairs.size(); ++pair_index) {
        const auto &pair = pairs[pair_index];
        const std::string pair_label =
            exclusions_label + "[" + std::to_string(pair_index) + "]";
        require_fields(pair, {"child_link", "parent_link"}, {}, pair_label);
        if (!seen.emplace(text(member(pair, "child_link", pair_label),
                               pair_label + ".child_link"),
                          text(member(pair, "parent_link", pair_label),
                               pair_label + ".parent_link"))
                 .second)
          fail(exclusions_label, core::ProblemKind::duplicate);
      }
    }
    for (const std::string_view end : {"parent", "child"}) {
      const std::string end_label = label + "." + std::string(end);
      const auto &endpoint = member(attachment, end, label);
      require_fields(endpoint, {"component_id", "interface"}, {}, end_label);
      const auto &component_id = portable_identifier(
          member(endpoint, "component_id", end_label), end_label + ".component_id");
      static_cast<void>(portable_identifier(
          member(endpoint, "interface", end_label), end_label + ".interface"));
      if (end == "child") mounted_components.insert(component_id);
    }
    if (const auto *pose = attachment.find_object_member("pose"); pose != nullptr)
      require_pose(*pose, label + ".pose");
  }
  static_cast<void>(object(member(value, "policies", "root"), "policies"));

  std::vector<ActivationDeploymentComponent> parsed_components;
  std::vector<ActivationInactiveMember> inactive_members;
  parsed_components.reserve(components.size());
  std::set<std::string, std::less<>> component_ids;
  std::string previous_component_id;
  std::size_t captured_index = 0U;
  for (std::size_t index = 0U; index < components.size(); ++index) {
    const auto &component = components[index];
    const std::string label = "components[" + std::to_string(index) + "]";
    const auto required_model_free_profile = model_free_profile(component);
    const bool data_exchange_row = required_model_free_profile == "data_exchange_v0";
    const auto *authored_id = component.find_object_member("component_id");
    const bool mounted = authored_id != nullptr && authored_id->is_string() &&
                         mounted_components.contains(authored_id->as_string());
    const bool member_row = is_member(component);
    const bool owner_row = is_owner(component);
    const bool io_member = member_row && !has_source(component);
    const bool lane_free_row = !member_row && is_lane_free(component);
    const bool simulator_row = !member_row && is_simulator(component);
    const bool perception_row = !member_row && is_perception(component);
    if (data_exchange_row)
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "lane", "lanes", "target_settings"},
                     {"active"}, label);
    else if (lane_free_row)
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "target_settings"},
                     {"lanes"}, label);
    else if (simulator_row || perception_row)
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "lane", "target_settings"},
                     {"lanes"}, label);
    else if (owner_row)
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "lane"},
                     {"active", "lanes"}, label);
    else if (io_member)
      require_fields(component,
                     {"component_id", "component_profile_id", "owner", "role"},
                     {"active", "anomaly_reactions", "lanes", "send_period_factor"},
                     label);
    else if (member_row && mounted)
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "model_source", "owner", "role", "target_settings"},
                     {"active", "custom_tcps", "default_tcp", "frame_prefix", "lanes"},
                     label);
    else if (member_row)
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "model_source", "owner", "role", "root_pose_in_cell",
                      "target_settings"},
                     {"active", "custom_tcps", "default_tcp", "frame_prefix", "lanes"},
                     label);
    else if (required_model_free_profile)
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "target_settings"},
                     {"lanes"}, label);
    else if (mounted)
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "model_source", "target_settings"},
                     {"custom_tcps", "default_tcp", "frame_prefix", "lane", "lanes"}, label);
    else
      require_fields(component,
                     {"component_id", "component_profile_id", "configuration",
                      "model_source", "root_pose_in_cell", "target_settings"},
                     {"calibration", "custom_tcps", "default_tcp", "frame_prefix", "lane",
                      "lanes"}, label);
    const auto &component_id = portable_identifier(
        member(component, "component_id", label), label + ".component_id");
    const auto &profile_id = portable_identifier(
        member(component, "component_profile_id", label),
        label + ".component_profile_id");
    if (!component_ids.insert(component_id).second)
      fail("root.components", core::ProblemKind::duplicate);
    if (!previous_component_id.empty() && component_id < previous_component_id)
      fail("root.components", core::ProblemKind::not_canonical);
    previous_component_id = component_id;
    std::optional<std::string> owner;
    std::optional<std::string> role;
    if (member_row) {
      owner = portable_identifier(member(component, "owner", label),
                                  label + ".owner");
      role = portable_identifier(member(component, "role", label),
                                 label + ".role");
    }
    const auto lane = optional_portable_identifier(component.find_object_member("lane"),
                                                   label + ".lane");
    if (data_exchange_row) {
      if (profile_id != *required_model_free_profile)
        fail_expecting_token(label + ".component_profile_id", core::ProblemKind::mismatch,
                             std::string(*required_model_free_profile), profile_id);
      if (!object(member(component, "target_settings", label),
                  label + ".target_settings").empty())
        fail(label + ".target_settings", core::ProblemKind::not_allowed);
      const auto &selected_lane = portable_identifier(member(component, "lane", label),
                                                      label + ".lane");
      const bool enabled = active(component, label);
      auto configuration = data_exchange_configuration(component, selected_lane, enabled, label);
      if (enabled)
        parsed_components.push_back(
            {component_id, profile_id, std::nullopt, CanonicalValue(Object{}),
             std::move(configuration), std::nullopt, std::string{}, {}, std::nullopt,
             selected_lane, std::nullopt, std::nullopt});
      continue;
    }
    const bool standalone_row = !member_row && has_source(component);
    const auto *targets = component.find_object_member("target_settings");
    const bool arm_row = (member_row && !io_member && role == "arm") ||
                         (standalone_row && targets != nullptr &&
                          targets->find_object_member("arm") != nullptr);
    const auto selected_lane = owner ? std::optional(owners.at(*owner).lane) : lane;
    const auto *block = active_lane_block(component, selected_lane, owner_row,
                                          arm_row, standalone_row, io_member, label);
    if (dropped.contains(component_id)) {
      // Left out of the compiled cell; its captured source is consumed (a
      // physical member keeps its description for its owner's process).
      std::optional<std::string> description;
      if (!io_member && !owner_row) {
        if (captured_index == captured_sources.size() ||
            captured_sources[captured_index].component_id != component_id)
          fail("root.components", core::ProblemKind::mismatch);
        description = std::move(captured_sources[captured_index++].urdf.bytes);
      }
      if (member_row)
        inactive_members.push_back(
            {component_id, profile_id, *owner, *role, std::move(description)});
      continue;
    }
    if (owner_row || io_member) {
      // An owner's configuration holds its site address reference and, for
      // an owner-less I/O device, its device settings; an I/O member's
      // signals come from its model, and its `mock_inputs` (OD-356) are
      // checked against them when its signals are expanded. The device
      // settings (`send_period_factor`, `anomaly_reactions`; OD-494 (9))
      // belong to the device's adapter family, which checks them.
      CanonicalValue configuration(Object{});
      if (io_member) {
        Object fields;
        for (const std::string_view key :
             {"anomaly_reactions", "send_period_factor"})
          if (const auto *field = component.find_object_member(key))
            fields.emplace_back(std::string(key), *field);
        if (block != nullptr)
          fields.insert(fields.end(), block->as_object().begin(), block->as_object().end());
        configuration = CanonicalValue(std::move(fields));
      }
      if (owner_row) {
        configuration = member(component, "configuration", label);
        require_fields(configuration, {},
                       {"anomaly_reactions", "send_period_factor"},
                       label + ".configuration");
        configuration = project_lane_configuration(configuration, block, label + ".configuration");
      }
      parsed_components.push_back(
          {component_id, profile_id, std::nullopt, CanonicalValue(Object{}),
           std::move(configuration), std::nullopt, std::string{}, {},
           std::nullopt,
           lane,
           owner, role});
      continue;
    }
    if (simulator_row) {
      // Its model's lane row is its whole configuration: no settings.
      const auto &configuration = member(component, "configuration", label);
      require_fields(configuration, {"runtime_kind", "runtime_configuration"},
                     {"lifecycle_command_timeout_s"}, label + ".configuration");
      require_lifecycle_budget(configuration, label);
      if (!object(member(configuration, "runtime_configuration",
                         label + ".configuration"),
                  label + ".configuration.runtime_configuration")
               .empty())
        fail(label + ".configuration.runtime_configuration",
             core::ProblemKind::not_allowed);
      if (!object(member(component, "target_settings", label),
                  label + ".target_settings")
               .empty())
        fail(label + ".target_settings", core::ProblemKind::not_allowed);
      parsed_components.push_back(
          {component_id, profile_id, std::nullopt, CanonicalValue(Object{}),
           configuration, std::nullopt, std::string{}, {}, std::nullopt,
           portable_identifier(member(component, "lane", label), label + ".lane"),
           std::nullopt, std::nullopt});
      continue;
    }
    if (perception_row) {
      // Its settings (the workpiece model, bounds and the Mock bin) are
      // checked against their closed schema when it is compiled.
      const auto &configuration = member(component, "configuration", label);
      require_fields(configuration, {"runtime_kind", "runtime_configuration"},
                     {"lifecycle_command_timeout_s"}, label + ".configuration");
      require_lifecycle_budget(configuration, label);
      static_cast<void>(object(member(configuration, "runtime_configuration",
                                      label + ".configuration"),
                               label + ".configuration.runtime_configuration"));
      if (!object(member(component, "target_settings", label),
                  label + ".target_settings")
               .empty())
        fail(label + ".target_settings", core::ProblemKind::not_allowed);
      parsed_components.push_back(
          {component_id, profile_id, std::nullopt, CanonicalValue(Object{}),
           configuration, std::nullopt, std::string{}, {}, std::nullopt,
           portable_identifier(member(component, "lane", label), label + ".lane"),
           std::nullopt, std::nullopt});
      continue;
    }
    if (lane_free_row) {
      // Its settings are checked against its model when it is compiled.
      const auto &configuration = member(component, "configuration", label);
      require_fields(configuration, {"runtime_kind", "runtime_configuration"},
                     {"lifecycle_command_timeout_s"}, label + ".configuration");
      require_lifecycle_budget(configuration, label);
      static_cast<void>(object(member(configuration, "runtime_configuration",
                                      label + ".configuration"),
                               label + ".configuration.runtime_configuration"));
      if (!object(member(component, "target_settings", label),
                  label + ".target_settings")
               .empty())
        fail(label + ".target_settings", core::ProblemKind::not_allowed);
      parsed_components.push_back(
          {component_id, profile_id, std::nullopt, CanonicalValue(Object{}),
           configuration, std::nullopt, std::string{}, {}, std::nullopt,
           std::nullopt, std::nullopt, std::nullopt});
      continue;
    }
    const auto &target_settings = member(component, "target_settings", label);
    auto configuration = member(component, "configuration", label);
    require_target_settings(target_settings, label + ".target_settings");
    static_cast<void>(object(configuration, label + ".configuration"));
    std::optional<CapturedComponentModelSource> captured;
    std::optional<CanonicalValue> pose;
    // An I/O device keeps its lifecycle time budget in
    // runtime_configuration.io_provider_devices.
    if (required_model_free_profile == std::string_view("io_device_v0") &&
        configuration.find_object_member("lifecycle_command_timeout_s") != nullptr)
      fail(label + ".configuration.lifecycle_command_timeout_s",
           core::ProblemKind::not_allowed);
    require_lifecycle_budget(configuration, label);
    if (required_model_free_profile) {
      require_fields(configuration, {"runtime_kind", "runtime_configuration"},
                     {"lifecycle_command_timeout_s"}, label + ".configuration");
      if (profile_id != *required_model_free_profile ||
          !target_settings.as_object().empty())
        fail_expecting_token(label + ".component_profile_id", core::ProblemKind::mismatch,
                             std::string(*required_model_free_profile), profile_id);
    } else {
      if (captured_index == captured_sources.size() ||
          captured_sources[captured_index].component_id != component_id)
        fail("root.components", core::ProblemKind::mismatch);
      captured = std::move(captured_sources[captured_index++]);
      require_model_source(member(component, "model_source", label),
                           captured->srdf.has_value(), label + ".model_source");
      if (!mounted) {
        pose = member(component, "root_pose_in_cell", label);
        require_pose(*pose, label + ".root_pose_in_cell");
      }
    }
    const auto *runtime_kind = configuration.find_object_member("runtime_kind");
    if (runtime_kind != nullptr && runtime_kind->is_string() &&
        runtime_kind->as_string() == "ros2_control") {
      const auto configuration_path = label + ".configuration";
      auto fields = project_lane_configuration(configuration, nullptr, configuration_path)
                        .as_object();
      for (auto &[key, field] : fields)
        if (key == "runtime_configuration")
          field = project_lane_configuration(field, block,
                                              configuration_path + ".runtime_configuration");
      configuration = CanonicalValue(std::move(fields));
    }
    std::string frame_prefix;
    if (const auto *prefix = component.find_object_member("frame_prefix"); prefix != nullptr) {
      if (!prefix->is_string())
        fail(label + ".frame_prefix", core::ProblemKind::wrong_type);
      frame_prefix = prefix->as_string();
    }
    if (!valid_frame_prefix(frame_prefix)) {
      fail(label + ".frame_prefix", core::ProblemKind::invalid_identifier);
    }
    parsed_components.push_back(
        {component_id, profile_id, pose, target_settings, configuration,
         std::move(captured), std::move(frame_prefix),
         custom_tcps(component.find_object_member("custom_tcps"),
                     label + ".custom_tcps"),
         default_tcp(component.find_object_member("default_tcp"),
                     label + ".default_tcp"),
         lane,
         owner, role});
    if (const auto *calibration = component.find_object_member("calibration"))
      parsed_components.back().calibration = *calibration;
  }
  // An active component (or a policy) using a signal of a left-out member.
  if (!dropped.empty()) {
    const auto signal_of_dropped = [&](const auto &self,
                                       const CanonicalValue &node) -> void {
      if (const auto *rows = std::get_if<Array>(&node.storage())) {
        for (const auto &row : *rows) self(self, row);
        return;
      }
      const auto *fields = std::get_if<Object>(&node.storage());
      if (fields == nullptr) return;
      const auto *owner = node.find_object_member("controllable_component_id");
      if (owner != nullptr && owner->is_string() &&
          node.find_object_member("signal_name") != nullptr &&
          dropped.contains(owner->as_string()))
        throw core::TypedError(core::MakeError("deployment_signal_member_inactive"));
      for (const auto &[name, child] : *fields) {
        static_cast<void>(name);
        self(self, child);
      }
    };
    for (const auto &parsed : parsed_components)
      signal_of_dropped(signal_of_dropped, parsed.configuration);
    signal_of_dropped(signal_of_dropped, member(value, "policies", "root"));
  }

  if (captured_index != captured_sources.size())
    fail("root", core::ProblemKind::incomplete);

  const auto assistant_profile_id = optional_portable_identifier(
      value.find_object_member("assistant_profile_id"), "assistant_profile_id");
  std::map<std::string, std::string, std::less<>> assistant_model_components;
  if (const auto *mapping = value.find_object_member("assistant_model_components");
      mapping != nullptr) {
    if (!assistant_profile_id.has_value())
      fail("assistant_profile_id", core::ProblemKind::missing);
    for (const auto &[alias, component] :
         object(*mapping, "assistant_model_components")) {
      if (!portable_id(alias))
        fail("assistant_model_components." + alias,
             core::ProblemKind::invalid_identifier);
      assistant_model_components.emplace(
          alias, portable_identifier(component,
                                     "assistant_model_components." + alias));
    }
  }
  CanonicalValue collision_rules{Array{}};
  try {
    collision_rules = encode_collision_rules(decode_cell_collision_rules(
        member(value, "collision_rules", "root"), "collision_rules"));
  } catch (const CollisionRuleCodecError &error) {
    // OD-530: every collision codec refusal (including
    // collision_rules_bound_exceeded) carries its path on the collision arm.
    link::ErrorDetailsCollisionT details;
    details.path = error.path();
    throw core::TypedError(core::MakeError(error.reason(), std::move(details)));
  }
  return ActivationDeploymentIntent{
      assistant_profile_id,
      member(value, "attachments", "root"),
      member(value, "policies", "root"),
      std::move(parsed_components),
      value,
      std::move(assistant_model_components),
      std::move(inactive_members),
      std::move(collision_rules),
  };
}

} // namespace manyforge::deployment::detail
