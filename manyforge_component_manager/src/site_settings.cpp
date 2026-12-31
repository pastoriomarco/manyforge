#include "manyforge_component_manager/site_settings.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <net/if.h>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <manyforge_deployment/artifact_codec.hpp>
#include <utility>
#include <vector>

namespace manyforge::component_manager {
namespace {

using manyforge::deployment::CanonicalValue;

const CanonicalValue::Object &RequireObject(const CanonicalValue &value,
                                            const std::string &path) {
  if (!value.is_object())
    throw SiteSettingsError(path, core::ProblemKind::wrong_type);
  return value.as_object();
}

const std::string &Text(const CanonicalValue &value, const std::string &path) {
  if (!value.is_string())
    throw SiteSettingsError(path, core::ProblemKind::wrong_type);
  return value.as_string();
}

/// The Deployment's portable id (`^[a-z][a-z0-9._-]{0,127}$`), the rule the
/// compilers and the GUI apply to `device_address_ref`.
[[nodiscard]] bool IsPortableId(const std::string_view value) noexcept {
  const auto lower = [](const char character) { return character >= 'a' && character <= 'z'; };
  return !value.empty() && value.size() <= 128U && lower(value.front()) &&
         std::all_of(value.begin() + 1, value.end(), [&](const char character) {
           return lower(character) || (character >= '0' && character <= '9') ||
                  character == '.' || character == '_' || character == '-';
         });
}

/// Same host rule as the Real lane's xArm hardware address.
[[nodiscard]] bool IsHostAddress(const std::string_view value) noexcept {
  return !value.empty() && value.size() <= 253U &&
         std::all_of(value.begin(), value.end(), [](const char character) {
           return (character >= 'A' && character <= 'Z') ||
                  (character >= 'a' && character <= 'z') ||
                  (character >= '0' && character <= '9') || character == '.' ||
                  character == '-' || character == ':';
         });
}

/// The members a `manyforge.site.v1` file cannot carry.
constexpr const char *kVersionTwoMembers[] = {
    "disk_always_free_bytes", "disk_machine_minimum_bytes", "core_dumps"};

constexpr double kMaxExactInteger = 9007199254740991.0;  // 2^53 - 1

/// The most additional client origins a site document lists.
constexpr std::size_t kMaxClientOrigins = 32U;

/// The one C++ decision on which site settings schema lines are accepted;
/// true when the schema carries the disk limits and `core_dumps`. Decided
/// exception: version 1 files carry neither and use the defaults.
bool AcceptedSchemaHasDiskLimits(const std::string &schema) {
  if (schema == "manyforge.site.v4" || schema == "manyforge.site.v3" ||
      schema == "manyforge.site.v2")
    return true;
  if (schema == "manyforge.site.v1")
    return false;
  throw SiteSettingsError("schema", core::ProblemKind::version_unsupported);
}

/// One `ros.hosts` entry: a host name (0), an IPv4 address (4) or a global
/// IPv6 address (6); -1 for anything else (an IPv6 link-local address too).
int RosPeerFamily(const std::string &name) {
  if (name.find('\0') != std::string::npos) return -1;
  in_addr ipv4{};
  if (::inet_pton(AF_INET, name.c_str(), &ipv4) == 1)
    return ipv4.s_addr != 0 ? 4 : -1;
  in6_addr ipv6{};
  if (::inet_pton(AF_INET6, name.c_str(), &ipv6) == 1)
    return IN6_IS_ADDR_UNSPECIFIED(&ipv6) || IN6_IS_ADDR_LINKLOCAL(&ipv6) ? -1 : 6;
  static const std::regex host(
      R"([a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?(?:\.[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?)*\.?)");
  return name.size() <= 253U && name.find_first_not_of("0123456789.") != std::string::npos &&
                 std::regex_match(name, host)
             ? 0
             : -1;
}

[[nodiscard]] bool IsClientOrigin(std::string_view value) noexcept;

/// `client_origins` (schema v3 and later): the additional browser origins that
/// may call Composer and open `/ws/control`; absent or empty adds none. The
/// launcher hands them to Composer, which accepts nothing else beyond its own
/// origin and its default.
void ValidateClientOrigins(const CanonicalValue &root, const std::string &schema) {
  const auto *origins = root.find_object_member("client_origins");
  if (origins == nullptr) return;
  if (schema != "manyforge.site.v4" && schema != "manyforge.site.v3")
    throw SiteSettingsError("client_origins", core::ProblemKind::not_allowed);
  if (!origins->is_array())
    throw SiteSettingsError("client_origins", core::ProblemKind::wrong_type);
  if (origins->as_array().size() > kMaxClientOrigins)
    throw SiteSettingsError("client_origins", core::ProblemKind::out_of_range);
  std::set<std::string_view> seen;
  for (const auto &origin : origins->as_array()) {
    if (!origin.is_string())
      throw SiteSettingsError("client_origins", core::ProblemKind::wrong_type);
    if (!IsClientOrigin(origin.as_string()))
      throw SiteSettingsError("client_origins", core::ProblemKind::invalid_value);
    if (!seen.insert(origin.as_string()).second)
      throw SiteSettingsError("client_origins", core::ProblemKind::duplicate);
  }
}

/// `ros` (schema v4 only): `middleware` (`fast_dds`, `cyclone_dds`, `zenoh`),
/// `domain_id` (integer 0 to 232), `discovery` (`this_host`, `listed_hosts`,
/// `ros_default`; absent: `ros_default`, plain ROS) and, with `listed_hosts` only and then both required,
/// `hosts` (unique IP addresses or host names) and the local `interface`.
/// Every member is optional otherwise. Launch-time facts (a host resolves,
/// the interface has an address) are the launcher's.
void ValidateRos(const CanonicalValue &root, const std::string &schema) {
  const auto *ros = root.find_object_member("ros");
  if (ros == nullptr) return;
  if (schema != "manyforge.site.v4")
    throw SiteRosDiscoverySettingsError("ros", core::ProblemKind::not_allowed);
  if (!ros->is_object())
    throw SiteRosDiscoverySettingsError("ros", core::ProblemKind::wrong_type);
  for (const auto &[name, ignored] : ros->as_object()) {
    static_cast<void>(ignored);
    if (name != "middleware" && name != "domain_id" && name != "discovery" &&
        name != "hosts" && name != "interface")
      throw SiteRosDiscoverySettingsError("ros." + name, core::ProblemKind::unknown_member);
  }
  const auto choice = [&](const char *member, std::initializer_list<std::string_view> allowed) {
    const auto *value = ros->find_object_member(member);
    const std::string path = std::string("ros.") + member;
    if (value == nullptr) return std::string_view{};
    if (!value->is_string())
      throw SiteRosDiscoverySettingsError(path, core::ProblemKind::wrong_type);
    const std::string_view text = value->as_string();
    if (std::find(allowed.begin(), allowed.end(), text) == allowed.end())
      throw SiteRosDiscoverySettingsError(path, core::ProblemKind::invalid_value);
    return text;
  };
  choice("middleware", {"fast_dds", "cyclone_dds", "zenoh"});
  const bool listed = choice("discovery", {"this_host", "listed_hosts", "ros_default"}) == "listed_hosts";
  if (const auto *domain = ros->find_object_member("domain_id"); domain != nullptr) {
    if (!domain->is_number())
      throw SiteRosDiscoverySettingsError("ros.domain_id", core::ProblemKind::wrong_type);
    if (domain->as_number() < 0.0 || domain->as_number() > 232.0 ||
        std::trunc(domain->as_number()) != domain->as_number())
      throw SiteRosDiscoverySettingsError("ros.domain_id", core::ProblemKind::out_of_range);
  }
  const auto *hosts = ros->find_object_member("hosts");
  const auto *interface = ros->find_object_member("interface");
  if (!listed) {
    if (hosts != nullptr)
      throw SiteRosDiscoverySettingsError("ros.hosts", core::ProblemKind::not_allowed);
    if (interface != nullptr)
      throw SiteRosDiscoverySettingsError("ros.interface", core::ProblemKind::not_allowed);
    return;
  }
  if (hosts == nullptr)
    throw SiteRosDiscoverySettingsError("ros.hosts", core::ProblemKind::missing);
  if (!hosts->is_array())
    throw SiteRosDiscoverySettingsError("ros.hosts", core::ProblemKind::wrong_type);
  if (hosts->as_array().empty())
    throw SiteRosDiscoverySettingsError("ros.hosts", core::ProblemKind::invalid_value);
  // IPv4 or global IPv6 addresses, one family (host names are checked when resolved).
  std::set<std::string_view> names;
  int family = 0;
  for (const auto &host : hosts->as_array()) {
    const int peer = host.is_string() ? RosPeerFamily(host.as_string()) : -1;
    if (peer < 0 || (peer != 0 && family != 0 && peer != family))
      throw SiteRosDiscoverySettingsError("ros.hosts", core::ProblemKind::invalid_value);
    if (peer != 0) family = peer;
    if (!names.insert(host.as_string()).second)
      throw SiteRosDiscoverySettingsError("ros.hosts", core::ProblemKind::duplicate);
  }
  if (interface == nullptr)
    throw SiteRosDiscoverySettingsError("ros.interface", core::ProblemKind::missing);
  if (!interface->is_string())
    throw SiteRosDiscoverySettingsError("ros.interface", core::ProblemKind::wrong_type);
  const auto &name = interface->as_string();
  if (name.empty() || name.size() >= IF_NAMESIZE || name == "." || name == ".." ||
      name.find_first_of(" /:\t\r\n\v\f") != std::string::npos || name.find('\0') != std::string::npos)
    throw SiteRosDiscoverySettingsError("ros.interface", core::ProblemKind::invalid_value);
}

/// One browser origin: `http://` or `https://`, a lowercase host name, IPv4
/// address or bracketed IPv6 address, and an optional port from 1 to 65535
/// that is not the scheme's default (a browser never sends it). No user
/// information, path, query or fragment.
[[nodiscard]] bool IsClientOrigin(const std::string_view value) noexcept {
  std::string_view rest = value;
  std::string_view default_port;
  if (rest.substr(0U, 7U) == "http://") {
    rest.remove_prefix(7U);
    default_port = "80";
  } else if (rest.substr(0U, 8U) == "https://") {
    rest.remove_prefix(8U);
    default_port = "443";
  } else {
    return false;
  }
  std::string_view host;
  std::string_view port;
  if (!rest.empty() && rest.front() == '[') {
    const auto close = rest.find(']');
    if (close == std::string_view::npos || close == 1U)
      return false;
    host = rest.substr(1U, close - 1U);
    // Lowercase hexadecimal address text only (no zone, no upper case); then
    // the system's own parser decides whether it is an address.
    const bool address_characters = std::all_of(
        host.begin(), host.end(), [](const char character) {
          return (character >= '0' && character <= '9') ||
                 (character >= 'a' && character <= 'f') || character == ':' ||
                 character == '.';
        });
    in6_addr address6{};
    if (!address_characters ||
        inet_pton(AF_INET6, std::string(host).c_str(), &address6) != 1)
      return false;
    rest.remove_prefix(close + 1U);
    if (!rest.empty()) {
      if (rest.front() != ':')
        return false;
      port = rest.substr(1U);
    }
  } else {
    const auto colon = rest.find(':');
    host = rest.substr(0U, colon);
    if (colon != std::string_view::npos)
      port = rest.substr(colon + 1U);
    if (host.empty() || host.size() > 253U)
      return false;
    if (std::all_of(host.begin(), host.end(), [](const char character) {
          return (character >= '0' && character <= '9') || character == '.';
        })) {
      // Digits and dots: it must be a valid IPv4 address.
      in_addr address4{};
      if (inet_pton(AF_INET, std::string(host).c_str(), &address4) != 1)
        return false;
    } else {
      // A DNS name: labels of 1 to 63 lowercase letters, digits and hyphens,
      // not starting or ending with a hyphen.
      std::size_t start = 0U;
      while (start <= host.size()) {
        auto end = host.find('.', start);
        if (end == std::string_view::npos)
          end = host.size();
        const auto label = host.substr(start, end - start);
        if (label.empty() || label.size() > 63U || label.front() == '-' ||
            label.back() == '-' ||
            !std::all_of(label.begin(), label.end(), [](const char character) {
              return (character >= 'a' && character <= 'z') ||
                     (character >= '0' && character <= '9') ||
                     character == '-';
            }))
          return false;
        start = end + 1U;
      }
    }
  }
  if (!port.empty() || value.back() == ':') {
    if (port.empty() || port.size() > 5U || port.front() == '0' ||
        port == default_port ||
        !std::all_of(port.begin(), port.end(), [](const char character) {
          return character >= '0' && character <= '9';
        }))
      return false;
    unsigned number = 0U;
    for (const char digit : port)
      number = number * 10U + static_cast<unsigned>(digit - '0');
    if (number > 65535U)
      return false;
  }
  return true;
}

/// The disk limits are read by the launchers; here they are only validated
/// (an integral JSON number in [low, high]).
void RequireInteger(const CanonicalValue &root, const char *name, double low,
                    double high) {
  const auto *value = root.find_object_member(name);
  if (value == nullptr)
    return;
  if (!value->is_number())
    throw SiteSettingsError(name, core::ProblemKind::wrong_type);
  if (value->as_number() < low || value->as_number() > high ||
      std::trunc(value->as_number()) != value->as_number())
    throw SiteSettingsError(name, core::ProblemKind::out_of_range);
}

/// `core_dumps`: absent, or exactly `enabled` (bool) and `max_bytes`
/// (integer 1 to 2^53-1). The soft core-file size limit it asks for; 0 when
/// absent or not enabled.
std::uint64_t CoreDumpLimitBytes(const CanonicalValue &root) {
  const auto *core_dumps = root.find_object_member("core_dumps");
  if (core_dumps == nullptr)
    return 0U;
  if (!core_dumps->is_object())
    throw SiteSettingsError("core_dumps", core::ProblemKind::wrong_type);
  const auto *enabled = core_dumps->find_object_member("enabled");
  if (enabled == nullptr)
    throw SiteSettingsError("core_dumps.enabled", core::ProblemKind::missing);
  if (!enabled->is_bool())
    throw SiteSettingsError("core_dumps.enabled", core::ProblemKind::wrong_type);
  if (core_dumps->find_object_member("max_bytes") == nullptr)
    throw SiteSettingsError("core_dumps.max_bytes", core::ProblemKind::missing);
  if (core_dumps->as_object().size() != 2U)
    throw SiteSettingsError("core_dumps", core::ProblemKind::unknown_member);
  RequireInteger(*core_dumps, "max_bytes", 1.0, kMaxExactInteger);
  return enabled->as_bool()
             ? static_cast<std::uint64_t>(
                   core_dumps->find_object_member("max_bytes")->as_number())
             : 0U;
}

// Host paths need not exist inside the Manager container. The launcher
// checks each directory on the host before starting any services.
std::vector<std::string> HostFolders(const CanonicalValue &root, const char *member) {
  const auto *folders = root.find_object_member(member);
  if (folders == nullptr) return {};
  const std::string path = std::string("site settings ") + member;
  if (!folders->is_array())
    throw SiteSettingsError(path, core::ProblemKind::wrong_type);
  std::vector<std::string> result;
  for (const auto &value : folders->as_array()) {
    const std::string folder = Text(value, path + "[]");
    if (folder.empty() || folder.front() != '/' || folder.find('\0') != std::string::npos)
      throw SiteSettingsError(path + "[" + folder + "]", core::ProblemKind::invalid_value);
    if (std::find(result.begin(), result.end(), folder) != result.end())
      throw SiteSettingsError(path + "[" + folder + "]", core::ProblemKind::duplicate);
    result.push_back(folder);
  }
  return result;
}

} // namespace

SiteSettings::SiteSettings(DeviceAddresses device_addresses,
                           std::vector<std::string> project_folders,
                           std::vector<std::string> model_folders,
                           const std::uint64_t core_dump_limit_bytes)
    : device_addresses_(std::move(device_addresses)),
      project_folders_(std::move(project_folders)),
      model_folders_(std::move(model_folders)),
      core_dump_limit_bytes_(core_dump_limit_bytes) {}

std::uint64_t SiteSettings::core_dump_limit_bytes() const noexcept {
  return core_dump_limit_bytes_;
}

const std::vector<std::string> &SiteSettings::project_folders() const noexcept {
  return project_folders_;
}

const std::vector<std::string> &SiteSettings::model_folders() const noexcept {
  return model_folders_;
}

const SiteSettings::DeviceAddresses &
SiteSettings::device_addresses() const noexcept {
  return device_addresses_;
}

SiteSettings ParseSiteSettings(std::string_view bytes) {
  CanonicalValue root;
  try {
    root = manyforge::deployment::parse_strict_json_model_yaml(bytes).root();
  } catch (const std::exception &) {
    // The strict decoder's own problem (DEPLOY's ArtifactCodecError) is the
    // finding; the site settings document is refused at `site_settings` as
    // not parsing, its prose is not outside text.
    throw SiteSettingsError("site_settings", core::ProblemKind::syntax);
  }
  const auto fields = RequireObject(root, "site settings");
  for (const auto &[name, ignored] : fields) {
    static_cast<void>(ignored);
    if (name != "schema" && name != "device_addresses" &&
        name != "project_folders" && name != "model_folders" &&
        name != "disk_always_free_bytes" &&
        name != "disk_machine_minimum_bytes" && name != "core_dumps" &&
        name != "ros" && name != "client_origins")
      throw SiteSettingsError("site_settings." + name,
                              core::ProblemKind::unknown_member);
  }
  const auto *schema = root.find_object_member("schema");
  const auto *addresses = root.find_object_member("device_addresses");
  if (schema == nullptr)
    throw SiteSettingsError("schema", core::ProblemKind::missing);
  const auto schema_name = Text(*schema, "site settings schema");
  const bool has_disk_limits = AcceptedSchemaHasDiskLimits(schema_name);
  ValidateRos(root, schema_name);
  ValidateClientOrigins(root, schema_name);
  if (!has_disk_limits) {
    for (const char *name : kVersionTwoMembers)
      if (root.find_object_member(name) != nullptr)
        throw SiteSettingsError(name, core::ProblemKind::not_allowed);
  }
  RequireInteger(root, "disk_always_free_bytes", 0.0, kMaxExactInteger);
  RequireInteger(root, "disk_machine_minimum_bytes", 0.0, kMaxExactInteger);
  const std::uint64_t core_dump_limit_bytes = CoreDumpLimitBytes(root);
  SiteSettings::DeviceAddresses device_addresses;
  const auto entries =
      addresses == nullptr
          ? CanonicalValue::Object{}
          : RequireObject(*addresses, "site settings device_addresses");
  for (const auto &[ref, value] : entries) {
    const std::string label = "site settings device_addresses." + ref;
    if (!IsPortableId(ref))
      throw SiteSettingsError("site_settings device_addresses." + ref,
                              core::ProblemKind::invalid_identifier);
    const auto &address = Text(value, label);
    if (!IsHostAddress(address))
      throw SiteSettingsError(label, core::ProblemKind::invalid_value);
    device_addresses.emplace(ref, address);
  }
  auto projects = HostFolders(root, "project_folders");
  if (schema_name != "manyforge.site.v4" && root.find_object_member("model_folders") != nullptr)
    throw SiteSettingsError("model_folders", core::ProblemKind::not_allowed);
  return SiteSettings(std::move(device_addresses), std::move(projects),
                      HostFolders(root, "model_folders"), core_dump_limit_bytes);
}

core::Result<std::string>
ResolveSiteDeviceAddress(const std::optional<SiteSettings> &settings,
                         const std::string_view device_address_ref) {
  if (!settings.has_value()) {
    return core::Result<std::string>::Err(
        core::ProblemError("device_address_ref", core::ProblemKind::missing)
            .AsError(kSiteSettingsUnavailable));
  }
  const auto found = settings->device_addresses().find(device_address_ref);
  if (found == settings->device_addresses().end()) {
    return core::Result<std::string>::Err(
        core::ProblemError("device_address_ref",
                           core::ProblemKind::unknown_reference)
            .AsError(kSiteDeviceAddressRefUnknown));
  }
  return core::Result<std::string>::Ok(found->second);
}

deployment::SiteFacts SiteFactsOf(const std::optional<SiteSettings> &settings) {
  deployment::SiteFacts facts;
  facts.configured = settings.has_value();
  if (settings.has_value())
    facts.device_addresses.insert(settings->device_addresses().begin(),
                                  settings->device_addresses().end());
  return facts;
}

core::Result<std::string> ResolveSpecDeviceAddress(const deployment::ComponentSpec &spec,
                                                   const std::string_view device_address_ref) {
  if (!spec.site_configured)
    return core::Result<std::string>::Err(
        core::ProblemError("device_address_ref", core::ProblemKind::missing)
            .AsError(kSiteSettingsUnavailable));
  const auto found = spec.device_addresses.find(device_address_ref);
  if (found == spec.device_addresses.end() || !found->second)
    return core::Result<std::string>::Err(
        core::ProblemError("device_address_ref",
                           core::ProblemKind::unknown_reference)
            .AsError(kSiteDeviceAddressRefUnknown));
  return core::Result<std::string>::Ok(*found->second);
}

deployment::SiteFacts SiteFactsOfDocument(const std::optional<std::string> &document) {
  return SiteFactsOf(document.has_value()
                         ? std::optional<SiteSettings>(ParseSiteSettings(*document))
                         : std::nullopt);
}

std::uint64_t CoreDumpLimitBytesOfDocument(const std::optional<std::string> &document) {
  return document.has_value() ? ParseSiteSettings(*document).core_dump_limit_bytes()
                              : 0U;
}

} // namespace manyforge::component_manager
