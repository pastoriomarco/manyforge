#include "execution_host_unit_internal.hpp"
#include <manyforge_deployment/execution_runtime_contract.hpp>

#include <algorithm>
#include <cmath>
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <set>
#include <string>
#include <string_view>

namespace manyforge::deployment {
namespace {
namespace execution = execution_runtime_contract;

[[nodiscard]] core::ValidationProblem problem(std::string path,
                                              const core::ProblemKind kind) {
  core::ValidationProblem value;
  value.path = std::move(path);
  value.problem = kind;
  return value;
}

const core::JsonValueDTO &member(const core::JsonObjectDTO &object,
                                 std::string_view key) {
  const auto found = object.find(key);
  if (found == object.end())
    throw core::ProblemError(std::string(key), core::ProblemKind::missing);
  return found->second;
}

template <typename T>
const T &value(const core::JsonObjectDTO &object, std::string_view key) {
  const auto *result = std::get_if<T>(&member(object, key).value);
  if (!result)
    throw core::ProblemError(std::string(key), core::ProblemKind::wrong_type);
  return *result;
}

bool positive(double number) { return std::isfinite(number) && number > 0.0; }

std::optional<core::ValidationProblem>
invalid_settings(const execution::OrdinaryMotionJerkSettings &settings) {
  if (!positive(settings.preset_reference_time_s))
    return problem("preset_reference_time_s", core::ProblemKind::out_of_range);
  std::set<std::string> seen;
  for (const auto &setting : settings.joint_limits) {
    if (setting.source_joint_name.empty())
      return problem("joint_limits.source_joint_name", core::ProblemKind::empty);
    const auto joint = "joint_limits[" + setting.source_joint_name + "]";
    if (!seen.insert(setting.source_joint_name).second)
      return problem(joint, core::ProblemKind::duplicate);
    if (setting.override_rad_s3 && !positive(*setting.override_rad_s3))
      return problem(joint + ".override_rad_s3", core::ProblemKind::out_of_range);
  }
  return std::nullopt;
}

core::Result<core::OrdinaryMotionJerkPolicy> invalid(core::ValidationProblem value) {
  link::ErrorDetailsInvalidRequestT details;
  details.problem = std::make_unique<core::ValidationProblem>(std::move(value));
  return core::Result<core::OrdinaryMotionJerkPolicy>::Err(
      core::MakeError(core::kErrorRequestInvalidCode,
                      core::ErrorReason::ordinary_motion_jerk_settings_invalid,
                      std::move(details)));
}
} // namespace

execution::OrdinaryMotionJerkSettings detail::decode_ordinary_motion_jerk_settings(
    const core::JsonObjectDTO &source) {
  execution::OrdinaryMotionJerkSettings result{
      value<bool>(source, "enabled"),
      value<double>(source, "preset_reference_time_s"),
      {}};
  for (const auto &item :
       value<core::JsonValueDTO::Array>(source, "joint_limits")) {
    const auto *row = std::get_if<core::JsonObjectDTO>(&item.value);
    if (!row)
      throw core::ProblemError("joint_limits", core::ProblemKind::wrong_type);
    execution::JointJerkSetting setting{
        value<std::string>(*row, "source_joint_name"), {}};
    if (row->contains("override_rad_s3"))
      setting.override_rad_s3 = value<double>(*row, "override_rad_s3");
    result.joint_limits.push_back(std::move(setting));
  }
  if (const auto error = invalid_settings(result))
    throw core::ProblemError(*error);
  return result;
}

core::Result<core::OrdinaryMotionJerkPolicy>
execution::resolve_ordinary_motion_jerk_policy(
    const OrdinaryMotionJerkSettings &settings,
    std::span<const core::RuntimeResourceBindingDTO> resources,
    const core::JointLimitsDTO &model_limits) {
  if (const auto error = invalid_settings(settings))
    return invalid(*error);
  if (settings.joint_limits.size() > resources.size())
    return invalid(problem("joint_limits", core::ProblemKind::too_large));
  for (const auto &setting : settings.joint_limits) {
    const auto resource =
        std::find_if(resources.begin(), resources.end(), [&](const auto &row) {
          return row.source_joint_name == setting.source_joint_name;
        });
    if (resource == resources.end())
      return invalid(problem("joint_limits[" + setting.source_joint_name + "]",
                             core::ProblemKind::unknown_reference));
  }

  core::OrdinaryMotionJerkPolicy policy{settings.enabled, {}};
  for (const auto &resource : resources) {
    if (!resource.source_joint_name ||
        resource.coordinate_kind != core::CoordinateKind::kAngular)
      return invalid(problem("resources", core::ProblemKind::not_allowed));
    const auto setting = std::find_if(
        settings.joint_limits.begin(), settings.joint_limits.end(),
        [&](const auto &row) {
          return row.source_joint_name == resource.source_joint_name;
        });
    std::optional<double> maximum;
    if (setting != settings.joint_limits.end())
      maximum = setting->override_rad_s3;
    if (!maximum && settings.enabled) {
      const auto model = std::find(model_limits.joint_names.begin(),
                                   model_limits.joint_names.end(),
                                   resource.compiled_resource_name);
      const auto index =
          static_cast<std::size_t>(model - model_limits.joint_names.begin());
      if (model == model_limits.joint_names.end() ||
          index >= model_limits.acceleration_max_rad_s2.size() ||
          !positive(model_limits.acceleration_max_rad_s2[index]))
        return invalid(problem("joint_limits[" + *resource.source_joint_name + "]",
                               core::ProblemKind::missing));
      maximum = core::motion_jerk_preset_limit(
          model_limits.acceleration_max_rad_s2[index],
          settings.preset_reference_time_s);
    }
    if (maximum) {
      if (!positive(*maximum))
        return invalid(problem("joint_limits[" + *resource.source_joint_name + "]",
                               core::ProblemKind::out_of_range));
      policy.limits.emplace(*resource.source_joint_name,
                            core::AngularJerkDTO{*maximum});
    }
  }
  return core::Result<core::OrdinaryMotionJerkPolicy>::Ok(std::move(policy));
}
} // namespace manyforge::deployment
