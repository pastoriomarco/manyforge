#include "manyforge_headless/operator_alarm_catalog.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_deployment/artifact_codec.hpp>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;

constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
constexpr std::size_t kMaximumDefinitionTextBytes = 1024U;
constexpr std::size_t kMaximumDefinitionIdentityBytes = 256U;
constexpr std::size_t kMaximumRuntimeModes = 32U;

/// A refused catalog document: the problem `path` names, of `kind`.
[[noreturn]] void Fail(std::string path,
                       const manyforge::core::ProblemKind kind) {
  throw OperatorAlarmCatalogError(std::move(path), kind);
}

void Require(const bool condition, std::string path,
             const manyforge::core::ProblemKind kind) {
  if (!condition) {
    Fail(std::move(path), kind);
  }
}

/// The catalog could not be obtained: the problem names the step that failed
/// and the operating system's text goes into its outside-text slot.
[[noreturn]] void FailUnavailable(std::string path,
                                  const std::string_view system_text) {
  throw OperatorAlarmCatalogError(
      std::move(path), manyforge::core::ProblemKind::not_allowed,
      std::string(system_text));
}

[[nodiscard]] std::string FieldPath(const std::string_view prefix,
                                    const std::string_view field) {
  std::string path(prefix);
  if (!path.empty()) {
    path.push_back('.');
  }
  path.append(field);
  return path;
}

[[nodiscard]] std::string ItemPath(const std::string_view prefix,
                                   const std::size_t index) {
  return std::string(prefix) + "[" + std::to_string(index) + "]";
}

const CanonicalValue &RequiredMember(const CanonicalValue &root,
                                     const std::string_view name,
                                     const std::string_view prefix) {
  const auto *member = root.find_object_member(name);
  Require(member != nullptr, FieldPath(prefix, name),
          manyforge::core::ProblemKind::missing);
  return *member;
}

void RequireClosedObject(
    const CanonicalValue &root,
    const std::initializer_list<std::string_view> field_names,
    const std::string_view path) {
  Require(root.is_object(), std::string(path),
          manyforge::core::ProblemKind::wrong_type);
  Require(root.as_object().size() <= field_names.size(), std::string(path),
          manyforge::core::ProblemKind::unknown_member);
  for (const auto name : field_names) {
    static_cast<void>(RequiredMember(root, name, path));
  }
}

std::string RequiredString(const CanonicalValue &root,
                           const std::string_view name,
                           const std::size_t maximum_bytes,
                           const std::string_view prefix) {
  const auto path = FieldPath(prefix, name);
  const auto *value =
      std::get_if<std::string>(&RequiredMember(root, name, prefix).storage());
  Require(value != nullptr, path, manyforge::core::ProblemKind::wrong_type);
  Require(!value->empty(), path, manyforge::core::ProblemKind::empty);
  Require(value->size() <= maximum_bytes, path,
          manyforge::core::ProblemKind::too_large);
  Require(content_identity::is_utf8_nfc(*value), path,
          manyforge::core::ProblemKind::not_canonical);
  return *value;
}

bool RequiredBool(const CanonicalValue &root, const std::string_view name,
                  const std::string_view prefix) {
  const auto path = FieldPath(prefix, name);
  const auto *value =
      std::get_if<bool>(&RequiredMember(root, name, prefix).storage());
  Require(value != nullptr, path, manyforge::core::ProblemKind::wrong_type);
  return *value;
}

std::uint64_t RequiredUnsigned(const CanonicalValue &root,
                               const std::string_view name,
                               const std::string_view prefix,
                               const bool nonzero) {
  const auto path = FieldPath(prefix, name);
  const auto *value =
      std::get_if<double>(&RequiredMember(root, name, prefix).storage());
  Require(value != nullptr, path, manyforge::core::ProblemKind::wrong_type);
  Require(std::isfinite(*value), path,
          manyforge::core::ProblemKind::not_finite);
  Require(*value >= 0.0, path, manyforge::core::ProblemKind::out_of_range);
  Require(std::floor(*value) == *value, path,
          manyforge::core::ProblemKind::invalid_value);
  Require(*value <= static_cast<double>(kMaximumSafeInteger), path,
          manyforge::core::ProblemKind::out_of_range);
  Require(!nonzero || *value != 0.0, path,
          manyforge::core::ProblemKind::invalid_value);
  return static_cast<std::uint64_t>(*value);
}

std::vector<std::string>
RequiredStringArray(const CanonicalValue &root, const std::string_view name,
                    const std::size_t minimum_size,
                    const std::size_t maximum_size,
                    const std::size_t maximum_item_bytes,
                    const std::string_view prefix) {
  const auto path = FieldPath(prefix, name);
  const auto *values = std::get_if<CanonicalValue::Array>(
      &RequiredMember(root, name, prefix).storage());
  Require(values != nullptr, path, manyforge::core::ProblemKind::wrong_type);
  Require(values->size() >= minimum_size, path,
          manyforge::core::ProblemKind::cardinality);
  Require(values->size() <= maximum_size, path,
          manyforge::core::ProblemKind::cardinality);
  std::vector<std::string> result;
  result.reserve(values->size());
  std::set<std::string> unique;
  for (const auto &item : *values) {
    const auto *value = std::get_if<std::string>(&item.storage());
    Require(value != nullptr, path, manyforge::core::ProblemKind::wrong_type);
    Require(!value->empty(), path, manyforge::core::ProblemKind::empty);
    Require(value->size() <= maximum_item_bytes, path,
            manyforge::core::ProblemKind::too_large);
    Require(content_identity::is_utf8_nfc(*value), path,
            manyforge::core::ProblemKind::not_canonical);
    Require(unique.insert(*value).second, path,
            manyforge::core::ProblemKind::duplicate);
    result.push_back(*value);
  }
  return result;
}

bool IsDottedIdentifier(const std::string_view value) noexcept {
  if (value.empty() || value.front() < 'a' || value.front() > 'z') {
    return false;
  }
  bool saw_dot = false;
  bool after_dot = false;
  for (const char character : value) {
    if (character == '.') {
      if (after_dot) {
        return false;
      }
      saw_dot = true;
      after_dot = true;
      continue;
    }
    const bool valid = (character >= 'a' && character <= 'z') ||
                       (character >= '0' && character <= '9') ||
                       character == '_';
    if (!valid || (after_dot && !(character >= 'a' && character <= 'z'))) {
      return false;
    }
    after_dot = false;
  }
  return saw_dot && !after_dot;
}

bool IsRuntimeMode(const std::string_view value) noexcept {
  if (value.empty() || value.front() < 'a' || value.front() > 'z') {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](const char character) {
    return (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') || character == '_';
  });
}

void ValidateMessageTemplate(const std::string_view value,
                             const std::string_view path) {
  constexpr std::string_view kPlaceholders[] = {
      "{subject_kind}",
      "{subject_id}",
      "{resource_ids}",
  };
  std::size_t offset = 0U;
  while (offset < value.size()) {
    if (value[offset] == '}') {
      Fail(std::string(path), manyforge::core::ProblemKind::syntax);
    }
    if (value[offset] != '{') {
      ++offset;
      continue;
    }
    const auto matched = std::find_if(
        std::begin(kPlaceholders), std::end(kPlaceholders),
        [value, offset](const auto placeholder) {
          return value.substr(offset, placeholder.size()) == placeholder;
        });
    Require(matched != std::end(kPlaceholders), std::string(path),
            manyforge::core::ProblemKind::unsupported);
    offset += matched->size();
  }
}

OperatorAlarmDefinition DecodeDefinition(const CanonicalValue &root,
                                         const std::size_t index) {
  const auto prefix = ItemPath("definitions", index);
  RequireClosedObject(root,
                      {"definition_id", "version", "title", "message_template",
                       "alarm_class", "priority", "priority_rationale",
                       "consequence", "operator_response", "scope_fields",
                       "set_authority", "clear_authority", "adapter_id",
                       "runtime_modes", "acknowledgement_required",
                       "acknowledgement_reason_required",
                       "requires_motion_attention", "max_evidence_refs"},
                      prefix);
  auto definition_id = RequiredString(root, "definition_id",
                                      kMaximumDefinitionIdentityBytes, prefix);
  Require(IsDottedIdentifier(definition_id), FieldPath(prefix, "definition_id"),
          manyforge::core::ProblemKind::invalid_identifier);
  auto scope_fields = RequiredStringArray(root, "scope_fields", 3U, 3U,
                                          kMaximumDefinitionIdentityBytes,
                                          prefix);
  Require(scope_fields == std::vector<std::string>(
                              {"subject_kind", "subject_id", "resource_ids"}),
          FieldPath(prefix, "scope_fields"),
          manyforge::core::ProblemKind::invalid_value);
  auto alarm_class =
      RequiredString(root, "alarm_class", kMaximumDefinitionIdentityBytes,
                     prefix);
  Require(alarm_class == "motion" || alarm_class == "scene" ||
              alarm_class == "runtime_health",
          FieldPath(prefix, "alarm_class"),
          manyforge::core::ProblemKind::invalid_value);
  auto priority = RequiredString(root, "priority", kMaximumDefinitionIdentityBytes,
                                 prefix);
  Require(priority == "critical" || priority == "high" ||
              priority == "medium" || priority == "low",
          FieldPath(prefix, "priority"),
          manyforge::core::ProblemKind::invalid_value);
  auto runtime_modes =
      RequiredStringArray(root, "runtime_modes", 1U, kMaximumRuntimeModes,
                          kMaximumDefinitionIdentityBytes, prefix);
  Require(std::all_of(runtime_modes.begin(), runtime_modes.end(),
                      [](const auto &mode) { return IsRuntimeMode(mode); }),
          FieldPath(prefix, "runtime_modes"),
          manyforge::core::ProblemKind::invalid_identifier);
  if (std::find(runtime_modes.begin(), runtime_modes.end(), "all") !=
      runtime_modes.end()) {
    Require(runtime_modes.size() == 1U, FieldPath(prefix, "runtime_modes"),
            manyforge::core::ProblemKind::invalid_value);
  }
  const auto max_evidence_refs =
      RequiredUnsigned(root, "max_evidence_refs", prefix, true);
  Require(max_evidence_refs <= 32U, FieldPath(prefix, "max_evidence_refs"),
          manyforge::core::ProblemKind::out_of_range);
  const bool acknowledgement_required =
      RequiredBool(root, "acknowledgement_required", prefix);
  const bool acknowledgement_reason_required =
      RequiredBool(root, "acknowledgement_reason_required", prefix);
  Require(acknowledgement_required || !acknowledgement_reason_required,
          FieldPath(prefix, "acknowledgement_reason_required"),
          manyforge::core::ProblemKind::invalid_value);
  const bool requires_motion_attention =
      RequiredBool(root, "requires_motion_attention", prefix);
  // V2-5: acknowledgement never gates work. Only a condition interlock (no
  // acknowledgement) may gate motion.
  Require(!(acknowledgement_required && requires_motion_attention),
          FieldPath(prefix, "requires_motion_attention"),
          manyforge::core::ProblemKind::invalid_value);
  auto message_template = RequiredString(root, "message_template",
                                         kMaximumDefinitionTextBytes, prefix);
  ValidateMessageTemplate(message_template,
                          FieldPath(prefix, "message_template"));
  auto set_authority = RequiredString(root, "set_authority",
                                      kMaximumDefinitionIdentityBytes, prefix);
  auto clear_authority = RequiredString(root, "clear_authority",
                                        kMaximumDefinitionIdentityBytes, prefix);
  auto adapter_id = RequiredString(root, "adapter_id",
                                   kMaximumDefinitionIdentityBytes, prefix);
  Require(IsDottedIdentifier(set_authority),
          FieldPath(prefix, "set_authority"),
          manyforge::core::ProblemKind::invalid_identifier);
  Require(IsDottedIdentifier(clear_authority),
          FieldPath(prefix, "clear_authority"),
          manyforge::core::ProblemKind::invalid_identifier);
  Require(IsDottedIdentifier(adapter_id), FieldPath(prefix, "adapter_id"),
          manyforge::core::ProblemKind::invalid_identifier);
  return {
      std::move(definition_id),
      RequiredUnsigned(root, "version", prefix, true),
      RequiredString(root, "title", kMaximumDefinitionTextBytes, prefix),
      std::move(message_template),
      std::move(alarm_class),
      std::move(priority),
      RequiredString(root, "priority_rationale", kMaximumDefinitionTextBytes,
                     prefix),
      RequiredString(root, "consequence", kMaximumDefinitionTextBytes, prefix),
      RequiredString(root, "operator_response", kMaximumDefinitionTextBytes,
                     prefix),
      std::move(set_authority),
      std::move(clear_authority),
      std::move(adapter_id),
      std::move(runtime_modes),
      acknowledgement_required,
      acknowledgement_reason_required,
      requires_motion_attention,
      max_evidence_refs,
  };
}

std::string ReadRegularFile(const std::filesystem::path &path) {
  const int descriptor =
      ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) {
    FailUnavailable("catalog.open",
                    std::system_error(errno, std::generic_category()).what());
  }
  struct Descriptor final {
    int value;
    ~Descriptor() { static_cast<void>(::close(value)); }
  } file{descriptor};
  struct stat status {};
  if (::fstat(file.value, &status) != 0) {
    FailUnavailable("catalog.fstat",
                    std::system_error(errno, std::generic_category()).what());
  }
  Require(S_ISREG(status.st_mode), "document",
          manyforge::core::ProblemKind::wrong_type);
  Require(status.st_size > 0, "document",
          manyforge::core::ProblemKind::empty);
  Require(static_cast<std::uint64_t>(status.st_size) <=
              kMaximumOperatorAlarmCatalogBytes,
          "document", manyforge::core::ProblemKind::too_large);

  std::string bytes;
  bytes.reserve(static_cast<std::size_t>(status.st_size));
  char buffer[8192];
  while (bytes.size() < static_cast<std::size_t>(status.st_size)) {
    const auto count = ::read(file.value, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      FailUnavailable("catalog.read",
                      std::system_error(errno, std::generic_category()).what());
    }
    if (count == 0) {
      break;
    }
    bytes.append(buffer, static_cast<std::size_t>(count));
    Require(bytes.size() <= kMaximumOperatorAlarmCatalogBytes, "document",
            manyforge::core::ProblemKind::too_large);
  }
  Require(bytes.size() == static_cast<std::size_t>(status.st_size),
          "document", manyforge::core::ProblemKind::stale);
  return bytes;
}

} // namespace

OperatorAlarmCatalog::OperatorAlarmCatalog(
    std::string schema_version, std::string catalog_version,
    std::string descriptor_digest,
    std::vector<OperatorAlarmDefinition> definitions)
    : schema_version_(std::move(schema_version)),
      catalog_version_(std::move(catalog_version)),
      descriptor_digest_(std::move(descriptor_digest)),
      definitions_(std::move(definitions)) {}

OperatorAlarmCatalog
OperatorAlarmCatalog::Decode(const std::string_view yaml_bytes) {
  Require(!yaml_bytes.empty(), "document",
          manyforge::core::ProblemKind::empty);
  Require(yaml_bytes.size() <= kMaximumOperatorAlarmCatalogBytes, "document",
          manyforge::core::ProblemKind::too_large);
  CanonicalValue root;
  try {
    root = deployment::parse_strict_json_model_yaml(yaml_bytes).root();
  } catch (const std::exception &error) {
    // The YAML parser's own text rides as the error's external_text.
    throw OperatorAlarmCatalogError("document",
                                    manyforge::core::ProblemKind::syntax,
                                    error.what());
  }
  RequireClosedObject(
      root,
      {"schema_version", "catalog_version", "descriptor_digest", "definitions"},
      "");
  auto schema_version = RequiredString(root, "schema_version", 128U, "");
  Require(schema_version == kOperatorAlarmCatalogSchemaVersion,
          "schema_version", manyforge::core::ProblemKind::version_unsupported);
  auto catalog_version = RequiredString(root, "catalog_version", 128U, "");
  auto descriptor_digest = RequiredString(root, "descriptor_digest", 71U, "");
  Require(content_identity::is_sha256_digest(descriptor_digest),
          "descriptor_digest", manyforge::core::ProblemKind::invalid_value);

  const auto &definitions_value = RequiredMember(root, "definitions", "");
  const auto *definitions =
      std::get_if<CanonicalValue::Array>(&definitions_value.storage());
  Require(definitions != nullptr, "definitions",
          manyforge::core::ProblemKind::wrong_type);
  Require(!definitions->empty(), "definitions",
          manyforge::core::ProblemKind::cardinality);
  Require(definitions->size() <= kMaximumOperatorAlarmDefinitions,
          "definitions", manyforge::core::ProblemKind::cardinality);

  const CanonicalValue digest_value(CanonicalValue::Object{
      {"catalog_version", RequiredMember(root, "catalog_version", "")},
      {"definitions", definitions_value},
      {"schema_version", RequiredMember(root, "schema_version", "")},
  });
  const auto computed = content_identity::sha256_digest(
      content_identity::canonical_json(digest_value));
  Require(content_identity::digest_equal(computed, descriptor_digest),
          "descriptor_digest", manyforge::core::ProblemKind::integrity_failed);

  std::vector<OperatorAlarmDefinition> decoded;
  decoded.reserve(definitions->size());
  std::set<std::string> definition_ids;
  for (std::size_t index = 0U; index < definitions->size(); ++index) {
    auto definition = DecodeDefinition((*definitions)[index], index);
    Require(definition_ids.insert(definition.definition_id).second,
            FieldPath(ItemPath("definitions", index), "definition_id"),
            manyforge::core::ProblemKind::duplicate);
    decoded.push_back(std::move(definition));
  }
  return OperatorAlarmCatalog(std::move(schema_version),
                              std::move(catalog_version),
                              std::move(descriptor_digest), std::move(decoded));
}

OperatorAlarmCatalog
OperatorAlarmCatalog::Load(const std::filesystem::path &path) {
  Require(!path.empty(), "path", manyforge::core::ProblemKind::empty);
  return Decode(ReadRegularFile(path));
}

const std::string &OperatorAlarmCatalog::schema_version() const noexcept {
  return schema_version_;
}

const std::string &OperatorAlarmCatalog::catalog_version() const noexcept {
  return catalog_version_;
}

const std::string &OperatorAlarmCatalog::descriptor_digest() const noexcept {
  return descriptor_digest_;
}

const std::vector<OperatorAlarmDefinition> &
OperatorAlarmCatalog::definitions() const noexcept {
  return definitions_;
}

const OperatorAlarmDefinition *OperatorAlarmCatalog::Find(
    const std::string_view definition_id) const noexcept {
  const auto found =
      std::find_if(definitions_.begin(), definitions_.end(),
                   [definition_id](const auto &definition) {
                     return definition.definition_id == definition_id;
                   });
  return found == definitions_.end() ? nullptr : &*found;
}

} // namespace manyforge::headless
