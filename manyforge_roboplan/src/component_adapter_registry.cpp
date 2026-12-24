#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <manyforge_roboplan/controller_launch_artifacts.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <ament_index_cpp/get_resource.hpp>
#include <ament_index_cpp/get_resources.hpp>
#include <dlfcn.h>

#include <filesystem>
#include <stdexcept>
#include <utility>

namespace manyforge::roboplan_backend {

struct ComponentAdapterRegistry::Library final {
  void *handle{};
  ~Library() {
    if (handle != nullptr) static_cast<void>(::dlclose(handle));
  }
};

namespace {

core::ErrorDTO load_failed(const std::string &family) {
  link::ErrorDetailsComponentStreamT details;
  details.adapter_family = family;
  auto failed = core::MakeError("component_adapter_load_failed", std::move(details));
  // The host loads the registry before any composition: its own error (C19).
  failed.producer = "execution_host";
  return failed;
}

std::string trimmed(std::string text) {
  const auto first = text.find_first_not_of(" \t\r\n");
  const auto last = text.find_last_not_of(" \t\r\n");
  return first == std::string::npos ? std::string() : text.substr(first, last - first + 1U);
}

}  // namespace

ComponentAdapterRegistry::ComponentAdapterRegistry(std::vector<ComponentAdapterFamily> families) {
  for (const auto &family : families) families_.emplace(std::string(family.family), family);
}

ComponentAdapterRegistry::ComponentAdapterRegistry(ComponentAdapterRegistry &&) noexcept = default;
ComponentAdapterRegistry &ComponentAdapterRegistry::operator=(ComponentAdapterRegistry &&) noexcept =
    default;
ComponentAdapterRegistry::~ComponentAdapterRegistry() = default;

core::Result<ComponentAdapterRegistry> ComponentAdapterRegistry::LoadInstalled() {
  using Reply = core::Result<ComponentAdapterRegistry>;
  const std::string type(kComponentAdapterResourceType);
  ComponentAdapterRegistry registry({});
  for (const auto &[name, prefix] : ament_index_cpp::get_resources_by_name(type)) {
    const auto resource = ament_index_cpp::get_resource(type, name);
    if (!resource.resourcePath.has_value()) return Reply::Err(load_failed(name));
    const auto library = prefix / "lib" / trimmed(resource.contents);
    auto loaded = std::make_shared<Library>();
    loaded->handle = ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (loaded->handle == nullptr) {
      // The dynamic loader's own text (outside, C19).
      auto failed = load_failed(name);
      core::SetExternalText(failed, ::dlerror());
      return Reply::Err(std::move(failed));
    }
    const auto entry = reinterpret_cast<ComponentAdapterFamilyEntry>(
        ::dlsym(loaded->handle, std::string(kComponentAdapterFamilySymbol).c_str()));
    const auto *family = entry != nullptr ? entry() : nullptr;
    if (family == nullptr || family->make == nullptr || family->family != name)
      return Reply::Err(load_failed(name));
    registry.families_.emplace(name, *family);
    registry.libraries_.push_back(std::move(loaded));
  }
  return Reply::Ok(std::move(registry));
}

core::Result<ComponentAdapters> ComponentAdapterRegistry::Make(
    const ComponentAdapterContext &context) const {
  using Reply = core::Result<ComponentAdapters>;
  const auto &family = context.row.adapter;
  const auto found = families_.find(family);
  if (found == families_.end()) {
    link::ErrorDetailsComponentStreamT details;
    details.adapter_family = family;
    return Reply::Err(core::MakeError("component_adapter_unknown", std::move(details)));
  }
  try {
    auto adapters = found->second.make(context);
    if (adapters.component) return Reply::Ok(std::move(adapters));
    return Reply::Err(core::MakeError("component_adapter_invalid"));
  } catch (const core::TypedError &error) {
    // Only the family's own configuration refusal is a refusal here (it was
    // the family's invalid_argument before); any other typed error, e.g. an
    // owner fault, leaves whole as it did.
    if (error.error().code != "adapter_configuration_invalid") throw;
    // The family's own typed refusal stays the cause: a refusal, not a crash.
    auto refused = core::MakeError("component_adapter_invalid");
    core::SetCause(refused, core::CauseOf(error, refused.code, "execution_host"));
    return Reply::Err(std::move(refused));
  } catch (const std::invalid_argument &error) {
    return Reply::Err(core::CauseOf(error, "component_adapter_invalid", "execution_host"));
  }
}

LaunchContribution ComponentAdapterRegistry::LaunchContributionOf(const ModelLaneRow &row,
                                                                  const bool arm) const {
  const auto found = families_.find(row.adapter);
  if (found == families_.end() || found->second.launch_contribution == nullptr)
    throw ControllerLaunchArtifactError("no installed adapter contributes a launch for '" +
                                        row.adapter + "'");
  try {
    const auto vendor = row.adapter_keys.find("vendor");
    if (vendor == row.adapter_keys.end()) return found->second.launch_contribution(row, arm);
    // A vendor's model on another lane (Mock, Isaac): the vendor's controllers
    // on the lane's hardware.
    const auto source = families_.find(vendor->second);
    if (source == families_.end() || source->second.controllers == nullptr)
      throw ControllerLaunchArtifactError("no installed adapter supplies the controllers of '" +
                                          vendor->second + "'");
    auto lane_row = row;
    lane_row.vendor_controllers_yaml = source->second.controllers(row);
    return found->second.launch_contribution(lane_row, arm);
  } catch (const core::TypedError &error) {
    // The adapter's typed refusal stays a refusal at this boundary.
    auto refused = core::MakeError("component_adapter_invalid");
    core::SetCause(refused, core::CauseOf(error, refused.code, "execution_host"));
    throw core::TypedError(std::move(refused));
  } catch (const std::invalid_argument &error) {
    throw ControllerLaunchArtifactError(error.what());
  }
}

const ComponentAdapterFamily *ComponentAdapterRegistry::Find(const std::string_view adapter) const {
  const auto found = families_.find(adapter);
  return found == families_.end() ? nullptr : &found->second;
}

std::vector<std::string> ComponentAdapterRegistry::families() const {
  std::vector<std::string> names;
  for (const auto &[name, family] : families_) names.push_back(name);
  return names;
}

}  // namespace manyforge::roboplan_backend
