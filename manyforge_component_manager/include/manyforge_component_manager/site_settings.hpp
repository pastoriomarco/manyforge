#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/component_spec.hpp>

namespace manyforge::component_manager {

/// A site settings document or site resolution that breaks its rules: the
/// typed problem (path, kind) and, where a library/OS text entered, that text.
class SiteSettingsError : public core::ProblemError {
public:
  using core::ProblemError::ProblemError;
};

/// The `ros` entry of a site document that breaks its rules
/// (`site_settings_ros_discovery_invalid`); the typed problem names the member.
class SiteRosDiscoverySettingsError final : public SiteSettingsError {
public:
  using SiteSettingsError::SiteSettingsError;
};

/// No site settings file is configured for this machine.
inline constexpr std::string_view kSiteSettingsUnavailable =
    "site_settings_unavailable";
/// The configured site settings name no address for the reference.
inline constexpr std::string_view kSiteDeviceAddressRefUnknown =
    "site_device_address_ref_unknown";

/// One structurally decoded generic machine-level site document
/// (`manyforge.site.v4`). It holds machine facts only, such as a device's
/// host name or IP keyed by a portable reference name. No file access or
/// defaults.
class SiteSettings final {
public:
  using DeviceAddresses = std::map<std::string, std::string, std::less<>>;

  [[nodiscard]] const DeviceAddresses &device_addresses() const noexcept;
  /// Absolute host project folders, in file order (validated and carried
  /// only; the development launcher reads them).
  [[nodiscard]] const std::vector<std::string> &project_folders() const noexcept;
  /// Host model folders mounted read-only for perception and engine preparation.
  [[nodiscard]] const std::vector<std::string> &model_folders() const noexcept;
  /// The soft core-file size limit, in bytes, every ManyForge process starts
  /// with: `core_dumps.max_bytes` when `core_dumps.enabled`, otherwise 0
  /// (core dumps off). The spawn sites cap it at the hard limit.
  [[nodiscard]] std::uint64_t core_dump_limit_bytes() const noexcept;

private:
  SiteSettings(DeviceAddresses device_addresses,
               std::vector<std::string> project_folders,
               std::vector<std::string> model_folders,
               std::uint64_t core_dump_limit_bytes);

  DeviceAddresses device_addresses_;
  std::vector<std::string> project_folders_;
  std::vector<std::string> model_folders_;
  std::uint64_t core_dump_limit_bytes_{};

  friend SiteSettings ParseSiteSettings(std::string_view bytes);
};

/// Reuses the existing strict JSON/YAML model decoder (duplicate keys refuse)
/// and closes the approved shape: `schema` plus the optional
/// `device_addresses` (absent: none; a sim-only machine), the optional
/// `project_folders` and (in v4) `model_folders` (unique absolute host paths),
/// and the optional disk limits
/// `disk_always_free_bytes` and `disk_machine_minimum_bytes` (integers 0 to
/// 2^53-1), validated and not
/// carried (the launchers read them), and the optional `core_dumps`
/// (`{"enabled": bool, "max_bytes": integer 1 to 2^53-1}`, both members
/// required). Schema v3 and v4 also accept the optional `client_origins`
/// array (unique `http(s)://host[:port]` browser origins, at most 32;
/// validated and not carried, the launchers pass them to Composer); v4 also
/// the optional `ros` object (middleware, domain and discovery; validated and
/// not carried, the launcher generates the session's ROS configuration from
/// it and resolves its hosts and interface before ROS starts). v3 omits
/// `ros`; v2 also omits `client_origins`; v1 also omits disk limits and
/// `core_dumps`.
/// References are portable ids; addresses are non-empty host names or IPs of
/// at most 253 characters from [A-Za-z0-9.:-]. Throws SiteSettingsError.
[[nodiscard]] SiteSettings ParseSiteSettings(std::string_view bytes);

/// The configured address for `device_address_ref`; never a fallback.
/// Errors: kSiteSettingsUnavailable, kSiteDeviceAddressRefUnknown, each with
/// the typed problem at path `device_address_ref`.
[[nodiscard]] core::Result<std::string>
ResolveSiteDeviceAddress(const std::optional<SiteSettings> &settings,
                         std::string_view device_address_ref);

/// The address of `device_address_ref` as `spec` resolved it (the
/// host builds a component from its spec only); the same errors as
/// ResolveSiteDeviceAddress.
[[nodiscard]] core::Result<std::string>
ResolveSpecDeviceAddress(const deployment::ComponentSpec &spec,
                         std::string_view device_address_ref);

/// The site facts every component spec is derived with (build spec plan):
/// the configured device addresses; none without site settings.
[[nodiscard]] deployment::SiteFacts
SiteFactsOf(const std::optional<SiteSettings> &settings);
/// The same from the Manager-validated site document (absent: none).
[[nodiscard]] deployment::SiteFacts
SiteFactsOfDocument(const std::optional<std::string> &document);
/// The core-file size limit of the Manager-validated site document; 0
/// without one. Read once at start; the spawn sites get the number.
[[nodiscard]] std::uint64_t
CoreDumpLimitBytesOfDocument(const std::optional<std::string> &document);

} // namespace manyforge::component_manager
