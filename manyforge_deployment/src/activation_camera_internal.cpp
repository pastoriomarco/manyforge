#include "activation_camera_internal.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/closed_schema.hpp>

#include "activation_io_provider_internal.hpp"

namespace manyforge::deployment::detail {
namespace {

using Value = CanonicalValue;
using Object = Value::Object;

// `field` is relative to the component's runtime_configuration.
core::TypedError camera_invalid(const std::string &component_id, const std::string &field,
                               core::ProblemKind problem) {
  link::ErrorDetailsComponentReferenceT details;
  details.component_id = component_id;
  details.problem = std::make_unique<core::ValidationProblem>(
      core::ProblemError("runtime_configuration." + field, problem).problem());
  return core::TypedError(
      core::MakeError("sensor_configuration_invalid", std::move(details)));
}

bool digits(const std::string &text) {
  return !text.empty() &&
         std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

} // namespace

CanonicalValue camera_sensor_row(const std::string &component_id, const std::string &lane,
                                 const CanonicalValue &lane_row,
                                 const std::string &frame_prefix,
                                 const std::string &optical_link,
                                 const CanonicalValue *authored) {
  const auto *schema = build_qualified_closed_schema_registry().find_qualified_value_schema(
      core::SchemaId(std::string(kCameraConfigurationSchemaId)),
      core::SchemaRevision(std::string(kCameraConfigurationSchemaRevision)));
  if (schema == nullptr)
    throw std::logic_error("camera configuration schema is not qualified by this build");
  Value settings;
  try {
    settings = validate_and_normalize_build_qualified_value(
                   *schema, authored != nullptr ? *authored : Value(Object{}))
                   .normalized_value();
  } catch (const core::ProblemError &error) {
    throw camera_invalid(component_id, "camera", error.problem().problem);
  }
  const auto *serial = settings.find_object_member("serial");
  const auto *topics = settings.find_object_member("topics");
  // The real lane starts its driver for one device: the one its optional
  // serial (the label/SDK serial) names, else the only one on the host
  // (OD-653 (A)); the Isaac lane watches the simulator's topics, which only
  // the Scenario knows; Mock is passive.
  const bool real = lane == "real";
  const bool isaac = lane == "isaac";
  if (!real && serial != nullptr)
    throw camera_invalid(component_id, "camera.serial", core::ProblemKind::not_allowed);
  if (serial != nullptr && !digits(serial->as_string()))
    throw camera_invalid(component_id, "camera.serial", core::ProblemKind::invalid_identifier);
  if (isaac != (topics != nullptr))
    throw camera_invalid(component_id, "camera.topics",
                         isaac ? core::ProblemKind::missing : core::ProblemKind::not_allowed);
  if (topics != nullptr)
    for (const auto &[name, topic] : topics->as_object())
      if (!absolute_ros_name(topic.as_string()))
        throw camera_invalid(component_id, "camera.topics." + name,
                             core::ProblemKind::invalid_identifier);
  Object merged = settings.as_object();
  merged.emplace_back("frame_prefix", Value(frame_prefix));
  merged.emplace_back("lane", Value(lane));
  merged.emplace_back("optical_frame", Value(frame_prefix + optical_link));
  std::sort(merged.begin(), merged.end(),
            [](const auto &left, const auto &right) { return left.first < right.first; });
  // Its adapter row is its model's lane row (the adapter family and, on the
  // real lane, the driver image and topics); its settings are its lane and
  // normalized configuration, set over that row by the host.
  return Value(Object{{"adapter_row", Value(canonical_json(lane_row))},
                      {"controllable_component_id", Value(component_id)},
                      {"settings", Value(canonical_json(Value(std::move(merged))))}});
}

void check_camera_calibration(const CanonicalValue &record, const CanonicalValue *pose,
                              const std::string &label) {
  if (canonical_json(record).size() > kCameraCalibrationMaxBytes)
    throw core::ProblemError(label, core::ProblemKind::too_large);
  const auto *schema = build_qualified_closed_schema_registry().find_qualified_value_schema(
      core::SchemaId(std::string(kCameraCalibrationSchemaId)),
      core::SchemaRevision(std::string(kCameraCalibrationSchemaRevision)));
  if (schema == nullptr)
    throw std::logic_error("hand-eye record schema is not qualified by this build");
  try {
    static_cast<void>(validate_and_normalize_build_qualified_value(*schema, record));
  } catch (const core::ProblemError &error) {
    throw error.Within(label);
  }
  const auto &id = record.find_object_member("calibration_id")->as_string();
  if (!std::all_of(id.begin(), id.end(),
                   [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
    throw core::ProblemError(label + ".calibration_id", core::ProblemKind::invalid_identifier);
  if (pose == nullptr)
    throw core::ProblemError(label + ".mount_pose", core::ProblemKind::missing);
  if (*record.find_object_member("mount_pose") != *pose)
    throw core::ProblemError(label + ".mount_pose", core::ProblemKind::mismatch);
}

} // namespace manyforge::deployment::detail
