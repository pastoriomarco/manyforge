#include "manyforge_program_engine/program_values.hpp"

#include "manyforge_program_engine/json_text.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

constexpr double kMaximumExactInteger = 9007199254740991.0;

[[nodiscard]] std::string Prefixed(const std::string_view space,
                                   const std::string_view name) {
  std::string key(space);
  key.push_back('.');
  key.append(name);
  return key;
}

[[nodiscard]] bool HasPrefix(const std::string_view key,
                             const std::string_view space) noexcept {
  return key.size() > space.size() && key.substr(0U, space.size()) == space &&
         key[space.size()] == '.';
}

/// `what`: the refused `key` or `node` (the details member naming it).
enum class Refused { kKey, kNode };

[[nodiscard]] TypedError CaptureRefused(const Refused what, const std::string &name, const ProblemKind kind) {
  link::ValidationProblemIn problem;
  problem.path = name;
  problem.problem = kind;
  link::ErrorDetailsProgramNodeIn details;
  (what == Refused::kKey ? details.key : details.node) = name;
  details.problem = &problem;
  return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::program_values_not_runnable,
                            details);
}

/// The expression engine's finding on the key's or node's expression.
[[nodiscard]] TypedError DiagnosticRefused(const Refused what, const std::string &name,
                                           const expr::Diagnostic &diagnostic) {
  link::ErrorDetailsProgramNodeDiagnosticIn row;
  row.code = diagnostic.code;
  row.position = static_cast<std::uint64_t>(diagnostic.position);
  row.length = static_cast<std::uint64_t>(diagnostic.length);
  if (!diagnostic.name.empty())
    row.name = diagnostic.name;
  link::ErrorDetailsProgramNodeIn details;
  (what == Refused::kKey ? details.key : details.node) = name;
  details.diagnostic = &row;
  return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::program_values_not_runnable,
                            details);
}

/// program_expressions.py `_ENGINE_TYPES`.
[[nodiscard]] std::optional<expr::ValueKind> EngineKind(
    const std::string_view type) noexcept {
  if (type == "bool")
    return expr::ValueKind::kBool;
  if (type == "int64")
    return expr::ValueKind::kInt64;
  if (type == "float64")
    return expr::ValueKind::kFloat64;
  if (type == "string" || type == "scene_resource")
    return expr::ValueKind::kString;
  if (type == "stored_pose")
    return expr::ValueKind::kPose;
  return std::nullopt;
}

/// The destination of a computed key: its declared type, one of bool,
/// int64, float64, string (program_expressions.py `DESTINATION_TYPES`).
[[nodiscard]] std::optional<expr::ValueKind> Destination(
    const std::string_view type) noexcept {
  if (type == "bool")
    return expr::ValueKind::kBool;
  if (type == "int64")
    return expr::ValueKind::kInt64;
  if (type == "float64")
    return expr::ValueKind::kFloat64;
  if (type == "string")
    return expr::ValueKind::kString;
  return std::nullopt;
}

[[nodiscard]] bool IsString(const CanonicalValue &value) noexcept {
  return value.is_string();
}

[[nodiscard]] bool IsNonEmptyString(const CanonicalValue &value) noexcept {
  return value.is_string() && !value.as_string().empty();
}

/// orchestration_values.py `_matches_scalar_type`.
[[nodiscard]] bool MatchesScalarType(const CanonicalValue &value,
                                     const std::string_view type) {
  if (type == "bool")
    return value.is_bool();
  if (type == "float64")
    return value.is_number();  // CanonicalValue numbers are finite.
  if (type == "int64")
    return IsExactInteger(value);
  if (type == "scene_resource" || type == "string")
    return IsNonEmptyString(value);
  if (type == "string_list") {
    if (!value.is_array())
      return false;
    return std::all_of(value.as_array().begin(), value.as_array().end(),
                       IsString);
  }
  if (type == "cartesian_path") {
    if (!value.is_array() || value.as_array().size() < 2U)
      return false;
    return std::all_of(value.as_array().begin(), value.as_array().end(),
                       [](const CanonicalValue &item) { return item.is_object(); });
  }
  return value.is_object();
}

/// The types a Program can author (`_AUTHORED_VALUE_TYPES`): their values are
/// checked by the Program's own declared-type validator (`validate_key_value`).
[[nodiscard]] bool IsAuthoredType(const std::string_view type) noexcept {
  return type == "bool" || type == "float64" || type == "int64" ||
         type == "scene_resource" || type == "stored_pose" || type == "string" ||
         type == "string_list" || type == "tcp_entry";
}

/// The shape of an authored type's value, before the Program's rules.
[[nodiscard]] bool MatchesAuthoredShape(const CanonicalValue &value,
                                        const std::string_view type) {
  if (type == "bool")
    return value.is_bool();
  if (type == "float64")
    return value.is_number();
  if (type == "int64")
    return IsExactInteger(value);
  if (type == "scene_resource" || type == "string")
    return value.is_string();
  if (type == "string_list")
    return MatchesScalarType(value, "string_list");
  return value.is_object();  // stored_pose, tcp_entry
}

/// The first text or list of a value beyond kProgramValueTextBytes or the
/// list capacity.
struct Excess {
  std::string_view limit;
  std::size_t size{};
};

[[nodiscard]] std::optional<Excess> FirstExcess(const CanonicalValue &value,
                                                const ValueCapacity &capacity) {
  if (value.is_string()) {
    if (value.as_string().size() > kProgramValueTextBytes)
      return Excess{"text_bytes", value.as_string().size()};
    return std::nullopt;
  }
  if (value.is_array()) {
    const auto &items = value.as_array();
    if (items.size() > capacity.list_items)
      return Excess{"list_items", items.size()};
    if (!items.empty() && std::all_of(items.begin(), items.end(), IsString)) {
      std::size_t bytes = 0U;
      for (const auto &text : items)
        bytes += text.as_string().size();
      if (bytes > kProgramValueTextBytes)
        return Excess{"text_bytes", bytes};
      return std::nullopt;
    }
    for (const auto &item : items)
      if (auto excess = FirstExcess(item, capacity))
        return excess;
    return std::nullopt;
  }
  if (value.is_object())
    for (const auto &[name, item] : value.as_object()) {
      // A pose's position and orientation are fixed-size numbers, not lists
      // (OD-470 (ad)).
      if ((name == "position_m" || name == "xyzw" || name == "rpy_deg") && item.is_array() &&
          std::all_of(item.as_array().begin(), item.as_array().end(),
                      [](const CanonicalValue &number) { return number.is_number(); }))
        continue;
      if (auto excess = FirstExcess(item, capacity))
        return excess;
    }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// The Program's value rules (program.py, format v5 with its direct
// references): a finding names the value's path and its problem.
// ---------------------------------------------------------------------------

struct RuleFailure {
  std::string path;
  ProblemKind problem{ProblemKind::invalid_value};
  /// A captured-frame refusal (ProgramFrameReferenceError).
  std::optional<FrameRefusal> frame;
};
using RuleResult = std::optional<RuleFailure>;

[[nodiscard]] RuleResult Refused(const std::string &path, const ProblemKind problem) {
  return RuleFailure{path, problem, {}};
}

/// `_program_closed`: exactly the required fields.
[[nodiscard]] RuleResult Closed(const CanonicalValue &row,
                                const std::vector<std::string_view> &required,
                                const std::string &path) {
  std::vector<std::string> missing;
  std::vector<std::string> unknown;
  for (const auto name : required)
    if (row.find_object_member(name) == nullptr)
      missing.emplace_back(name);
  for (const auto &[name, item] : row.as_object()) {
    static_cast<void>(item);
    if (std::find(required.begin(), required.end(), name) == required.end())
      unknown.push_back(name);
  }
  std::sort(missing.begin(), missing.end());
  std::sort(unknown.begin(), unknown.end());
  if (!missing.empty())
    return Refused(path, ProblemKind::missing);
  if (!unknown.empty())
    return Refused(path, ProblemKind::unknown_member);
  return std::nullopt;
}

[[nodiscard]] bool IdentifierText(const std::string &text, const bool catalog) {
  if (text.empty())
    return false;
  const auto lower = [](const char c) { return c >= 'a' && c <= 'z'; };
  const auto digit = [](const char c) { return c >= '0' && c <= '9'; };
  const auto upper = [](const char c) { return c >= 'A' && c <= 'Z'; };
  const char first = text.front();
  if (catalog ? !(lower(first) || upper(first) || digit(first)) : !lower(first))
    return false;
  return std::all_of(text.begin() + 1, text.end(), [&](const char c) {
    return lower(c) || digit(c) || c == '_' || c == '.' || c == '-' || (catalog && upper(c));
  });
}

/// A text's length as Python counts it: the UTF-8 bytes that start a
/// character.
[[nodiscard]] std::size_t Characters(const std::string &text) noexcept {
  return static_cast<std::size_t>(std::count_if(
      text.begin(), text.end(), [](const char c) { return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U; }));
}

/// `_program_identifier`: bounded text of the portable identifier grammar.
[[nodiscard]] RuleResult Identifier(const CanonicalValue &value, const std::string &path) {
  constexpr std::size_t kMaximumIdentifierCharacters = 256U;  // _MAX_IDENTIFIER_CHARS
  if (!IsNonEmptyString(value))
    return Refused(path, value.is_string() ? ProblemKind::empty : ProblemKind::wrong_type);
  const std::string &text = value.as_string();
  if (Characters(text) > kMaximumIdentifierCharacters || text.find('\0') != std::string::npos)
    return Refused(path, ProblemKind::too_large);
  if (!IdentifierText(text, false))
    return Refused(path, ProblemKind::invalid_identifier);
  return std::nullopt;
}

/// `_program_direct_reference`: {component_id, <member>}.
[[nodiscard]] RuleResult DirectReference(const CanonicalValue &value, const std::string &path,
                                         const std::string_view member) {
  constexpr std::size_t kMaximumReferenceCharacters = 128U;
  if (!value.is_object())
    return Refused(path, ProblemKind::wrong_type);
  if (auto closed = Closed(value, {"component_id", member}, path))
    return closed;
  const CanonicalValue &component = *value.find_object_member("component_id");
  if (!component.is_string() || Characters(component.as_string()) > kMaximumReferenceCharacters ||
      !IdentifierText(component.as_string(), false))
    return Refused(path + ".component_id", ProblemKind::invalid_identifier);
  const CanonicalValue &identity = *value.find_object_member(member);
  if (!identity.is_string() || Characters(identity.as_string()) > kMaximumReferenceCharacters ||
      !IdentifierText(identity.as_string(), true))
    return Refused(path + "." + std::string(member), ProblemKind::invalid_identifier);
  return std::nullopt;
}

/// The Program's facts a value is checked against.
struct ValueRules {
  const std::set<std::string, std::less<>> &scene_resource_ids;
  /// A runtime scene_resource value need not be declared (OD-650 (1)).
  ValueProvenance provenance;
  /// Null: no captured-frame check (no facts, or not asked).
  const FrameFacts *frame_facts;

  /// `_validate_pose_frame_ref` (direct references).
  [[nodiscard]] RuleResult FrameRef(const CanonicalValue &frame, const std::string &path) const {
    if (!frame.is_object())
      return Refused(path, ProblemKind::wrong_type);
    const CanonicalValue *kind = frame.find_object_member("kind");
    const std::string text = kind != nullptr && kind->is_string() ? kind->as_string() : std::string();
    if (text == "cell_frame")
      return Closed(frame, {"kind"}, path);
    if (text == "scene_resource") {
      if (auto closed = Closed(frame, {"kind", "scene_resource_id"}, path))
        return closed;
      const CanonicalValue &resource = *frame.find_object_member("scene_resource_id");
      if (auto refused = Identifier(resource, path + ".scene_resource_id"))
        return refused;
      // M3 (OD-650 (1)): a runtime pose may be in the frame of an object
      // created at runtime; the consumer resolves it against the live Scene.
      if (provenance == ValueProvenance::kAuthored &&
          scene_resource_ids.find(resource.as_string()) == scene_resource_ids.end())
        return Refused(path + ".scene_resource_id", ProblemKind::unknown_reference);
      return std::nullopt;
    }
    if (text != "target_frame")
      return Refused(path + ".kind", ProblemKind::invalid_value);
    if (auto closed = Closed(frame, {"kind", "frame"}, path))
      return closed;
    return DirectReference(*frame.find_object_member("frame"), path + ".frame", "frame_id");
  }

  /// `_validate_captured_frame`: a target frame matches exactly one frame of
  /// the applied component model.
  [[nodiscard]] RuleResult CapturedFrame(const CanonicalValue &frame, const std::string &path) const {
    if (frame_facts == nullptr)
      return std::nullopt;
    const CanonicalValue *kind = frame.find_object_member("kind");
    if (kind == nullptr || !kind->is_string() || kind->as_string() != "target_frame")
      return std::nullopt;
    const CanonicalValue &reference = *frame.find_object_member("frame");
    const std::string &component = reference.find_object_member("component_id")->as_string();
    const std::string &frame_id = reference.find_object_member("frame_id")->as_string();
    const auto found = frame_facts->find({component, frame_id});
    const std::int64_t count = found == frame_facts->end() ? 0 : found->second;
    if (count == 1)
      return std::nullopt;
    return RuleFailure{path, count == 0 ? ProblemKind::missing : ProblemKind::ambiguous_reference,
                       FrameRefusal{component, frame_id, count != 0}};
  }

  /// `validate_pose_frame`.
  [[nodiscard]] RuleResult PoseFrame(const CanonicalValue &frame, const std::string &path) const {
    if (auto refused = FrameRef(frame, path))
      return refused;
    return CapturedFrame(frame, path);
  }

  /// `validate_key_value` of an authored type, after its shape (program.py
  /// `_validate_declared_type_value` with direct references,
  /// `_require_allowed_frame`, `_validate_captured_frame`; OD-470 (x), (ae)).
  [[nodiscard]] RuleResult KeyValue(const KeyDeclaration &declaration, const CanonicalValue &value,
                                    const std::string &path) const {
    const std::string_view type = declaration.type;
    if (type == "string")
      return Text(value, path);
    if (type == "scene_resource") {
      if (auto refused = Identifier(value, path))
        return refused;
      if (provenance == ValueProvenance::kAuthored &&
          scene_resource_ids.find(value.as_string()) == scene_resource_ids.end())
        return Refused(path, ProblemKind::unknown_reference);
      return std::nullopt;
    }
    if (type == "string_list") {
      // `_bounded_text_list`: a bounded list of texts.
      if (auto refused = List(value, path))
        return refused;
      const auto &items = value.as_array();
      for (std::size_t index = 0U; index < items.size(); ++index)
        if (auto refused = Text(items[index], path + "[" + std::to_string(index) + "]"))
          return refused;
      return std::nullopt;
    }
    if (type == "tcp_entry") {
      if (auto closed = Closed(value, {"frame", "target"}, path))
        return closed;
      if (auto refused = DirectReference(*value.find_object_member("target"), path + ".target", "command_target_id"))
        return refused;
      return DirectReference(*value.find_object_member("frame"), path + ".frame", "frame_id");
    }
    if (type == "float64")
      return SafeInteger(value, path);  // `_program_number`
    if (type != "stored_pose")
      return std::nullopt;  // bool, int64: their shape is all
    if (auto closed = Closed(value, {"frame_ref", "orientation", "position_m"}, path))
      return closed;
    const CanonicalValue &position = *value.find_object_member("position_m");
    if (auto refused = List(position, path + ".position_m"))
      return refused;
    if (position.as_array().size() != 3U)
      return Refused(path + ".position_m", ProblemKind::cardinality);
    if (auto refused = Numbers(position, path + ".position_m"))
      return refused;
    if (auto refused = Orientation(*value.find_object_member("orientation"), path + ".orientation"))
      return refused;
    const CanonicalValue &frame = *value.find_object_member("frame_ref");
    if (auto refused = FrameRef(frame, path + ".frame_ref"))
      return refused;
    if (declaration.allowed_frames.has_value() &&
        std::none_of(declaration.allowed_frames->begin(), declaration.allowed_frames->end(),
                     [&frame](const CanonicalValue &allowed) { return allowed == frame; }))
      return Refused(path + ".frame_ref", ProblemKind::not_allowed);
    return CapturedFrame(frame, path + ".frame_ref");
  }

  /// `_program_text`: a non-empty text of at most 1,000,000 characters
  /// without NUL.
  [[nodiscard]] static RuleResult Text(const CanonicalValue &value, const std::string &path) {
    constexpr std::size_t kMaximumValueCharacters = 1000000U;  // _MAX_VALUE_STRING_CHARS
    if (!IsNonEmptyString(value))
      return Refused(path, value.is_string() ? ProblemKind::empty : ProblemKind::wrong_type);
    const std::string &text = value.as_string();
    if (Characters(text) > kMaximumValueCharacters || text.find('\0') != std::string::npos)
      return Refused(path, ProblemKind::too_large);
    return std::nullopt;
  }

  /// `_program_list`: a list of at most 100,000 items.
  [[nodiscard]] static RuleResult List(const CanonicalValue &value, const std::string &path) {
    constexpr std::size_t kMaximumItems = 100000U;  // _MAX_PROGRAM_DECLARATIONS
    if (!value.is_array())
      return Refused(path, ProblemKind::wrong_type);
    if (value.as_array().size() > kMaximumItems)
      return Refused(path, ProblemKind::too_large);
    return std::nullopt;
  }

  /// `_program_number` of each item (a canonical number is finite).
  [[nodiscard]] static RuleResult Numbers(const CanonicalValue &list, const std::string &path) {
    const auto &items = list.as_array();
    for (std::size_t index = 0U; index < items.size(); ++index) {
      const std::string item = path + "[" + std::to_string(index) + "]";
      if (!items[index].is_number())
        return Refused(item, ProblemKind::not_finite);
      if (auto refused = SafeInteger(items[index], item))
        return refused;
    }
    return std::nullopt;
  }

  /// `_program_number`'s `_require_safe_integer_literal` (program.py
  /// 258-263): an integer beyond ±(2^53−1). A canonical number carries no
  /// literal form, so every integral number beyond it is refused (a float
  /// written in exponent form too, unlike 0.3.1).
  [[nodiscard]] static RuleResult SafeInteger(const CanonicalValue &value, const std::string &path) {
    constexpr double kMaximumSafeInteger = 9007199254740991.0;  // MAX_SAFE_INTEGER_LITERAL
    if (!value.is_number())
      return std::nullopt;
    const double number = value.as_number();
    if (std::trunc(number) != number || std::fabs(number) <= kMaximumSafeInteger)
      return std::nullopt;
    return RuleFailure{path, ProblemKind::out_of_range, {}};
  }

  /// `_validate_orientation`: exactly one of xyzw (a unit quaternion) or
  /// rpy_deg.
  [[nodiscard]] static RuleResult Orientation(const CanonicalValue &value, const std::string &path) {
    if (!value.is_object())
      return Refused(path, ProblemKind::wrong_type);
    const auto &row = value.as_object();
    if (row.size() != 1U || (row.front().first != "xyzw" && row.front().first != "rpy_deg"))
      return Refused(path, ProblemKind::cardinality);
    const std::string &name = row.front().first;
    const std::string field = path + "." + name;
    if (auto refused = List(row.front().second, field))
      return refused;
    const std::size_t expected = name == "xyzw" ? 4U : 3U;
    if (row.front().second.as_array().size() != expected)
      return Refused(field, ProblemKind::cardinality);
    if (auto refused = Numbers(row.front().second, field))
      return refused;
    if (name == "xyzw") {
      double squared = 0.0;
      for (const auto &item : row.front().second.as_array())
        squared += item.as_number() * item.as_number();
      if (std::fabs(squared - 1.0) > 1e-6)
        return Refused(field, ProblemKind::invalid_value);
    }
    return std::nullopt;
  }

  /// `_validate_pose_frames`: the poses inside a value of a type that cannot
  /// be authored still name declared frames.
  [[nodiscard]] RuleResult PoseFrames(const std::string_view type, const CanonicalValue &value,
                                      const std::string &path) const {
    if (type == "stored_pose") {
      const CanonicalValue *frame = value.is_object() ? value.find_object_member("frame_ref") : nullptr;
      if (frame == nullptr)
        return RuleFailure{path, ProblemKind::missing, {}};
      return PoseFrame(*frame, path + ".frame_ref");
    }
    if (type != "cartesian_path" || !value.is_array())
      return std::nullopt;
    const auto &poses = value.as_array();
    for (std::size_t index = 0U; index < poses.size(); ++index) {
      const CanonicalValue *frame =
          poses[index].is_object() ? poses[index].find_object_member("frame_ref") : nullptr;
      if (frame == nullptr)
        continue;
      if (auto refused = PoseFrame(*frame, path + "[" + std::to_string(index) + "].frame_ref"))
        return refused;
    }
    return std::nullopt;
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// System-owned keys.
// ---------------------------------------------------------------------------

std::string NodeOutcomeKey(const std::string_view node_instance_id) {
  return Prefixed(kNodeOutcomeNamespace, node_instance_id);
}
std::string InterruptStateKey(const std::string_view rule_id) {
  return Prefixed(kInterruptStateNamespace, rule_id);
}
std::string MotionGroupStateKey(const std::string_view group_id) {
  return Prefixed(kMotionGroupStateNamespace, group_id);
}
std::string ActiveTcpKey(const std::string_view component_id,
                         const std::string_view command_target_id) {
  std::string key(kActiveTcpNamespace);
  key.push_back('/');
  key.append(component_id);
  key.push_back('/');
  key.append(command_target_id);
  return key;
}
bool IsNodeOutcomeKey(const std::string_view key) noexcept {
  return HasPrefix(key, kNodeOutcomeNamespace);
}
std::string IoAnomalyKey(const std::string_view component_id, const std::string_view name) {
  return Prefixed(kIoAnomalyNamespace, std::string(component_id) + "." + std::string(name));
}
bool IsIoAnomalyKey(const std::string_view key) noexcept {
  return HasPrefix(key, kIoAnomalyNamespace);
}
std::optional<std::string_view> IoAnomalyKeyComponent(const std::string_view key) noexcept {
  if (!IsIoAnomalyKey(key))
    return std::nullopt;
  const std::string_view rest = key.substr(kIoAnomalyNamespace.size() + 1U);
  const auto dot = rest.rfind('.');
  if (dot == std::string_view::npos || dot == 0U)
    return std::nullopt;
  const std::string_view name = rest.substr(dot + 1U);
  if (std::find(kIoAnomalyCounters.begin(), kIoAnomalyCounters.end(), name) == kIoAnomalyCounters.end())
    return std::nullopt;
  return rest.substr(0U, dot);
}
bool IsInterruptStateKey(const std::string_view key) noexcept {
  return HasPrefix(key, kInterruptStateNamespace);
}
bool IsMotionGroupStateKey(const std::string_view key) noexcept {
  return HasPrefix(key, kMotionGroupStateNamespace);
}
bool IsActiveTcpKey(const std::string_view key) noexcept {
  if (key.substr(0U, kActiveTcpNamespace.size()) != kActiveTcpNamespace)
    return false;
  const std::string_view rest = key.substr(kActiveTcpNamespace.size());
  if (rest.size() < 4U || rest.front() != '/')
    return false;
  const auto slash = rest.find('/', 1U);
  return slash != std::string_view::npos && slash > 1U &&
         slash + 1U < rest.size() &&
         rest.find('/', slash + 1U) == std::string_view::npos;
}

// ---------------------------------------------------------------------------
// Numbers.
// ---------------------------------------------------------------------------

bool IsExactInteger(const CanonicalValue &value) noexcept {
  if (!value.is_number())
    return false;
  const double number = value.as_number();
  return std::trunc(number) == number && std::fabs(number) <= kMaximumExactInteger;
}

CanonicalValue IntegerValue(const std::int64_t value) {
  return CanonicalValue(static_cast<double>(value));
}

namespace {

namespace params = link::params;

/// A number as a Program value (a CanonicalValue holds no -0.0).
[[nodiscard]] CanonicalValue RealValue(const double value) { return CanonicalValue(value == 0.0 ? 0.0 : value); }

template <std::size_t N>
[[nodiscard]] CanonicalValue RealsValue(const params::InlineVector<double, N> &values) {
  CanonicalValue::Array items;
  items.reserve(values.size());
  for (const double value : values)
    items.push_back(RealValue(value));
  return CanonicalValue(std::move(items));
}

[[nodiscard]] CanonicalValue Text(const std::string &text) { return CanonicalValue(text); }

}  // namespace

CanonicalValue PoseFrameRefJson(const params::PoseFrameRef &frame) {
  using Object = CanonicalValue::Object;
  if (const auto *component = std::get_if<params::ComponentFrameReference>(&frame.value))
    return CanonicalValue(Object{{"kind", Text("target_frame")},
                                 {"frame", CanonicalValue(Object{{"component_id", Text(component->frame.component_id)},
                                                                 {"frame_id", Text(component->frame.frame_id)}})}});
  if (const auto *resource = std::get_if<params::SceneResourceReference>(&frame.value))
    return CanonicalValue(
        Object{{"kind", Text("scene_resource")}, {"scene_resource_id", Text(resource->scene_resource_id)}});
  return CanonicalValue(Object{{"kind", Text("cell_frame")}});
}

CanonicalValue StoredPoseJson(const params::StoredPose &pose) {
  using Object = CanonicalValue::Object;
  Object orientation;
  if (pose.orientation.xyzw.has_value())
    orientation.emplace_back("xyzw", RealsValue(*pose.orientation.xyzw));
  if (pose.orientation.rpy_deg.has_value())
    orientation.emplace_back("rpy_deg", RealsValue(*pose.orientation.rpy_deg));
  return CanonicalValue(Object{{"frame_ref", PoseFrameRefJson(pose.frame_ref)},
                               {"position_m", RealsValue(pose.position_m)},
                               {"orientation", CanonicalValue(std::move(orientation))}});
}

CanonicalValue ProgramValueJson(const params::ProgramValue &value) {
  using Object = CanonicalValue::Object;
  if (const auto *flag = std::get_if<params::BoolValue>(&value.value))
    return CanonicalValue(flag->value);
  if (const auto *integer = std::get_if<params::Int64Value>(&value.value))
    return IntegerValue(integer->value);
  if (const auto *real = std::get_if<params::Float64Value>(&value.value))
    return RealValue(real->value);
  if (const auto *text = std::get_if<params::TextValue>(&value.value))
    return Text(text->value);
  if (const auto *texts = std::get_if<params::TextListValue>(&value.value)) {
    CanonicalValue::Array items;
    items.reserve(texts->value.size());
    for (const auto &item : texts->value)
      items.push_back(Text(item));
    return CanonicalValue(std::move(items));
  }
  if (const auto *pose = std::get_if<params::StoredPose>(&value.value))
    return StoredPoseJson(*pose);
  const auto &entry = std::get<params::TcpEntryReference>(value.value);
  return CanonicalValue(
      Object{{"target", CanonicalValue(Object{{"component_id", Text(entry.target.component_id)},
                                              {"command_target_id", Text(entry.target.command_target_id)}})},
             {"frame", CanonicalValue(Object{{"component_id", Text(entry.frame.component_id)},
                                             {"frame_id", Text(entry.frame.frame_id)}})}});
}

// ---------------------------------------------------------------------------
// The expression bridge.
// ---------------------------------------------------------------------------

std::optional<expr::ValueType> ExpressionType(
    const std::string_view type, const std::vector<KeyField> &fields) {
  if (!fields.empty()) {
    expr::ValueType record{expr::ValueKind::kRecord, {}};
    for (const auto &field : fields) {
      const auto kind = EngineKind(field.type);
      if (kind.has_value())
        record.fields.push_back({field.name, expr::ValueType{*kind, {}}});
    }
    if (record.fields.empty())
      return std::nullopt;
    return record;
  }
  const auto kind = EngineKind(type);
  if (!kind.has_value())
    return std::nullopt;
  return expr::ValueType{*kind, {}};
}

namespace {

template <std::size_t Size>
[[nodiscard]] std::optional<std::array<double, Size>> Numbers(
    const CanonicalValue &value) {
  if (!value.is_array() || value.as_array().size() != Size)
    return std::nullopt;
  std::array<double, Size> result{};
  for (std::size_t i = 0U; i < Size; ++i) {
    const auto &item = value.as_array()[i];
    if (!item.is_number())
      return std::nullopt;
    result[i] = item.as_number();
  }
  return result;
}

/// A value that does not convert to the expression's type, as the engine's
/// diagnostic (C19): code `invalid_value`, naming the reference it was read
/// from (empty for a result that is not representable).
[[nodiscard]] expr::Diagnostic ConversionDiagnostic(std::string message,
                                                    std::string name) {
  expr::Diagnostic diagnostic;
  diagnostic.code = "invalid_value";
  diagnostic.message = std::move(message);
  diagnostic.name = std::move(name);
  return diagnostic;
}

}  // namespace

std::variant<expr::Value, std::string> ToExpressionValue(
    const CanonicalValue &value, const expr::ValueType &type) {
  switch (type.kind) {
    case expr::ValueKind::kBool:
      if (!value.is_bool())
        return std::string("expression bool value must be a bool");
      return expr::Value{value.as_bool()};
    case expr::ValueKind::kInt64:
      if (!IsExactInteger(value))
        return std::string("expression int64 value must be an int");
      return expr::Value{static_cast<std::int64_t>(value.as_number())};
    case expr::ValueKind::kFloat64:
      if (!value.is_number())
        return std::string("expression float64 value must be a number");
      return expr::Value{value.as_number()};
    case expr::ValueKind::kString:
      if (!value.is_string())
        return std::string("expression string value must be a str");
      return expr::Value{value.as_string()};
    case expr::ValueKind::kPose: {
      if (!value.is_object())
        return std::string("expression pose value must be a mapping");
      for (const auto &[name, item] : value.as_object()) {
        static_cast<void>(item);
        if (name != "position_m" && name != "orientation" && name != "frame_ref")
          return "expression pose has unknown field '" + name + "'";
      }
      const auto *position = value.find_object_member("position_m");
      const auto *orientation = value.find_object_member("orientation");
      if (position == nullptr || orientation == nullptr ||
          !orientation->is_object() || orientation->as_object().size() != 1U)
        return std::string(
            "expression pose orientation needs exactly one of rpy_deg or xyzw");
      const auto xyz = Numbers<3>(*position);
      if (!xyz.has_value())
        return std::string("expression pose list must have 3 numbers");
      expr::Pose pose;
      pose.position_m = *xyz;
      if (const auto *rpy = orientation->find_object_member("rpy_deg")) {
        const auto numbers = Numbers<3>(*rpy);
        if (!numbers.has_value())
          return std::string("expression pose list must have 3 numbers");
        pose.orientation = expr::RpyDeg{*numbers};
      } else if (const auto *xyzw = orientation->find_object_member("xyzw")) {
        const auto numbers = Numbers<4>(*xyzw);
        if (!numbers.has_value())
          return std::string("expression pose list must have 4 numbers");
        pose.orientation = expr::Xyzw{*numbers};
      } else {
        return std::string(
            "expression pose orientation needs exactly one of rpy_deg or xyzw");
      }
      return expr::Value{std::move(pose)};
    }
    case expr::ValueKind::kRecord: {
      if (!value.is_object())
        return std::string("expression record value must be a mapping");
      expr::Record record;
      // engine_value: only the fields expressions can read.
      for (const auto &[name, item] : value.as_object()) {
        const auto field =
            std::find_if(type.fields.begin(), type.fields.end(),
                         [&name](const auto &row) { return row.name == name; });
        if (field == type.fields.end())
          continue;
        auto converted = ToExpressionValue(item, field->type);
        if (auto *refusal = std::get_if<std::string>(&converted))
          return std::move(*refusal);
        record.push_back({name, std::get<expr::Value>(std::move(converted))});
      }
      return expr::Value{std::move(record)};
    }
  }
  return std::string("expression kind has no conversion");
}

std::variant<CanonicalValue, std::string> FromExpressionValue(
    const expr::Value &value) {
  return std::visit(
      [](const auto &item) -> std::variant<CanonicalValue, std::string> {
        using Item = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<Item, bool>) {
          return CanonicalValue(item);
        } else if constexpr (std::is_same_v<Item, std::int64_t>) {
          constexpr std::int64_t kExact = 9007199254740991;
          if (item > kExact || item < -kExact)
            return std::string("int64 result exceeds the exact JSON integer range");
          return IntegerValue(item);
        } else if constexpr (std::is_same_v<Item, double>) {
          return CanonicalValue(item == 0.0 ? 0.0 : item);
        } else if constexpr (std::is_same_v<Item, std::string>) {
          return CanonicalValue(item);
        } else {
          return std::string("expression result is not a scalar");
        }
      },
      value.data);
}

std::string DeclarationFingerprint(const KeyDeclaration &declaration) {
  CanonicalValue::Object fields;
  for (const auto &field : declaration.fields)
    fields.emplace_back(field.name, CanonicalValue(field.type));
  const CanonicalValue structure(CanonicalValue::Object{
      {"fields", CanonicalValue(std::move(fields))},
      {"type", CanonicalValue(declaration.type)},
  });
  return content_identity::sha256_digest(json_text::PythonCompactAscii(structure));
}

// ---------------------------------------------------------------------------
// ProgramValues.
// ---------------------------------------------------------------------------

std::variant<std::shared_ptr<const ProgramValues>, TypedError>
ProgramValues::Compile(ProgramValuesInput input) {
  std::shared_ptr<ProgramValues> values(new ProgramValues());
  values->scene_resource_ids_ = std::move(input.scene_resource_ids);
  values->frame_facts_ = std::move(input.frame_facts);
  values->capacity_ = input.capacity;
  for (auto &parameter : input.parameters) {
    values->parameter_types_[parameter.id] = parameter.type;
    values->parameters_[parameter.id] = std::move(parameter.value);
  }
  for (auto &declaration : input.keys) {
    std::string key = declaration.key;
    // F7: the register compares this per write; computed once here.
    if (declaration.persistence == KeyPersistence::kPersistent)
      declaration.fingerprint = DeclarationFingerprint(declaration);
    if (!values->keys_.emplace(key, std::move(declaration)).second)
      return CaptureRefused(Refused::kKey, key, ProblemKind::duplicate);
  }
  // ExpressionEnvironment.from_declarations.
  expr::TypeEnvironment environment;
  for (const auto &[id, type] : values->parameter_types_) {
    const auto engine = ExpressionType(type, {});
    if (engine.has_value())
      environment.parameters.emplace(id, *engine);
  }
  for (const auto &[key, declaration] : values->keys_) {
    if (!Readable(declaration.access))
      continue;
    const auto engine = ExpressionType(declaration.type, declaration.fields);
    if (engine.has_value())
      environment.keys.emplace(key, *engine);
  }
  for (const auto &[key, declaration] : values->keys_) {
    if (!declaration.expression.has_value())
      continue;
    const auto destination = Destination(declaration.type);
    if (!destination.has_value())
      return CaptureRefused(Refused::kKey, key, ProblemKind::wrong_type);
    auto parsed = expr::parse(*declaration.expression);
    if (auto *diagnostic = std::get_if<expr::Diagnostic>(&parsed))
      return DiagnosticRefused(Refused::kKey, key, *diagnostic);
    auto checked = expr::check(std::get<expr::ParsedExpression>(parsed),
                               environment, *destination);
    if (auto *diagnostics = std::get_if<std::vector<expr::Diagnostic>>(&checked)) {
      if (!diagnostics->empty())
        return DiagnosticRefused(Refused::kKey, key, diagnostics->front());
      return CaptureRefused(Refused::kKey, key, ProblemKind::invalid_value);
    }
    values->computed_.emplace(key,
                              std::get<expr::CheckedExpression>(std::move(checked)));
  }
  // computed_key_order: each computed key follows those it reads.
  std::map<std::string, int, std::less<>> state;  // 1 active, 2 done
  std::vector<std::string> order;
  std::optional<std::string> cycle;
  std::function<void(const std::string &, std::vector<std::string> &)> visit =
      [&](const std::string &key, std::vector<std::string> &stack) {
        if (cycle.has_value() || state[key] == 2)
          return;
        if (state[key] == 1) {
          std::string text;
          const auto start = std::find(stack.begin(), stack.end(), key);
          for (auto it = start; it != stack.end(); ++it)
            text += *it + " -> ";
          cycle = text + key;
          return;
        }
        state[key] = 1;
        stack.push_back(key);
        for (const auto &dependency : KeyReferences(values->computed_.at(key)))
          if (values->computed_.count(dependency) != 0U)
            visit(dependency, stack);
        stack.pop_back();
        state[key] = 2;
        order.push_back(key);
      };
  for (const auto &[key, checked] : values->computed_) {
    static_cast<void>(checked);
    std::vector<std::string> stack;
    visit(key, stack);
    if (cycle.has_value())
      return CaptureRefused(Refused::kKey, key, ProblemKind::graph_shape);
  }
  values->computed_order_ = std::move(order);
  // The stored keys each computed key reads, through computed keys.
  for (const auto &key : values->computed_order_) {
    std::set<std::string> stored;
    for (const auto &reference : KeyReferences(values->computed_.at(key))) {
      const auto inner = values->stored_inputs_.find(reference);
      if (inner != values->stored_inputs_.end())
        stored.insert(inner->second.begin(), inner->second.end());
      else
        stored.insert(reference);
    }
    values->stored_inputs_[key] = {stored.begin(), stored.end()};
  }
  for (auto &source : input.value_expressions) {
    const std::string name = source.node_instance_id + " value_sources." + source.path;
    auto parsed = expr::parse(source.text);
    if (auto *diagnostic = std::get_if<expr::Diagnostic>(&parsed))
      return DiagnosticRefused(Refused::kNode, name, *diagnostic);
    auto checked = expr::check(std::get<expr::ParsedExpression>(parsed),
                               environment, source.destination);
    if (auto *diagnostics = std::get_if<std::vector<expr::Diagnostic>>(&checked)) {
      if (!diagnostics->empty())
        return DiagnosticRefused(Refused::kNode, name, diagnostics->front());
      return CaptureRefused(Refused::kNode, name, ProblemKind::invalid_value);
    }
    values->value_sources_.emplace(
        std::make_pair(std::move(source.node_instance_id), std::move(source.path)),
        std::get<expr::CheckedExpression>(std::move(checked)));
  }
  return std::shared_ptr<const ProgramValues>(std::move(values));
}

const KeyDeclaration *ProgramValues::Find(const std::string_view key) const {
  const auto found = keys_.find(key);
  return found == keys_.end() ? nullptr : &found->second;
}

const expr::CheckedExpression *ProgramValues::Computed(
    const std::string_view key) const {
  const auto found = computed_.find(key);
  return found == computed_.end() ? nullptr : &found->second;
}

const expr::CheckedExpression *ProgramValues::ValueSource(
    const std::string_view node_instance_id, const std::string_view path) const {
  const auto found = value_sources_.find(
      std::make_pair(std::string(node_instance_id), std::string(path)));
  return found == value_sources_.end() ? nullptr : &found->second;
}

std::vector<std::string> ProgramValues::KeyReferences(
    const expr::CheckedExpression &checked) {
  std::vector<std::string> names;
  for (const auto &[reference, type] : checked.references()) {
    static_cast<void>(type);
    if (reference.source == expr::Source::kKey)
      names.push_back(reference.name);
  }
  return names;
}

const std::vector<std::string> &ProgramValues::StoredInputs(
    const std::string_view computed_key) const {
  static const std::vector<std::string> kNone;
  const auto found = stored_inputs_.find(computed_key);
  return found == stored_inputs_.end() ? kNone : found->second;
}

std::optional<ValueProblem> ProgramValues::Check(
    const KeyDeclaration &declaration, const CanonicalValue &value,
    const std::string_view label, const ValueProvenance provenance,
    std::optional<FrameRefusal> *frame) const {
  const std::string name(label);
  const ValueRules rules{scene_resource_ids_, provenance,
                         frame_facts_.has_value() ? &*frame_facts_ : nullptr};
  std::optional<RuleFailure> failure;
  if (IsAuthoredType(declaration.type)) {
    if (!MatchesAuthoredShape(value, declaration.type))
      return ValueProblem{name, ProblemKind::wrong_type};
    failure = rules.KeyValue(declaration, value, name);
  } else {
    if (!MatchesScalarType(value, declaration.type))
      return ValueProblem{name, ProblemKind::wrong_type};
    // _validate_fields: exactly the declared fields, each of its type; the
    // model-response and selection exceptions keep their empty identities.
    if (!declaration.fields.empty() && value.is_object()) {
      const auto &object = value.as_object();
      bool same = object.size() == declaration.fields.size();
      for (const auto &field : declaration.fields)
        same = same && value.find_object_member(field.name) != nullptr;
      if (!same)
        return ValueProblem{name, ProblemKind::cardinality};
      const bool model = declaration.type == "model_response" ||
                         declaration.type == "scene_selection_result";
      for (const auto &field : declaration.fields) {
        const CanonicalValue &item = *value.find_object_member(field.name);
        const auto *outcome = value.find_object_member("outcome");
        const bool empty_identity =
            model && field.name == "selected_object_id" &&
            field.type == "scene_resource" && item.is_string() &&
            item.as_string().empty() && outcome != nullptr &&
            outcome->is_string() &&
            (outcome->as_string() == "no_match" ||
             outcome->as_string() == "ambiguous");
        const bool empty_reason = model && field.name == "reason" &&
                                  field.type == "string" && item.is_string() &&
                                  item.as_string().empty();
        if (!empty_identity && !empty_reason &&
            !MatchesScalarType(item, field.type))
          return ValueProblem{name + "." + field.name, ProblemKind::wrong_type};
      }
    }
    // _validate_pose_frames: the poses inside the value, and inside each
    // declared field, name declared frames.
    failure = rules.PoseFrames(declaration.type, value, name);
    for (const auto &field : declaration.fields) {
      if (failure.has_value() || !value.is_object())
        break;
      if (const CanonicalValue *item = value.find_object_member(field.name))
        failure = rules.PoseFrames(field.type, *item, name + "." + field.name);
    }
  }
  if (!failure.has_value())
    return std::nullopt;
  if (frame != nullptr)
    *frame = std::move(failure->frame);
  return ValueProblem{std::move(failure->path), failure->problem};
}

std::optional<std::size_t> LargestTextBytes(const CanonicalValue &value) {
  if (value.is_string())
    return value.as_string().size();
  std::optional<std::size_t> largest;
  const auto keep = [&largest](const std::optional<std::size_t> bytes) {
    if (bytes.has_value() && (!largest.has_value() || *bytes > *largest))
      largest = bytes;
  };
  if (value.is_array()) {
    const auto &items = value.as_array();
    if (!items.empty() && std::all_of(items.begin(), items.end(), IsString)) {
      std::size_t bytes = 0U;
      for (const auto &text : items)
        bytes += text.as_string().size();
      return bytes;
    }
    for (const auto &item : items)
      keep(LargestTextBytes(item));
  } else if (value.is_object()) {
    for (const auto &member : value.as_object())
      keep(LargestTextBytes(member.second));
  }
  return largest;
}

std::optional<TypedError> CheckValueCapacity(const ValueCapacity &capacity, const std::string_view key,
                                             const CanonicalValue &value) {
  const auto excess = FirstExcess(value, capacity);
  if (!excess.has_value())
    return std::nullopt;
  const bool text = excess->limit == "text_bytes";
  const std::size_t limit = text ? kProgramValueTextBytes : capacity.list_items;
  link::ErrorDetailsProgramValueIn details;
  details.capacity = static_cast<std::int64_t>(limit);
  details.key = key;
  details.limit = text ? link::ErrorDetailsProgramValueLimit::text_bytes
                       : link::ErrorDetailsProgramValueLimit::list_items;
  details.size = static_cast<std::int64_t>(excess->size);
  return TypedError::Encode(codes::kProgramValueCapacityExceeded, details);
}

std::optional<TypedError> ProgramValues::CheckCapacity(
    const KeyDeclaration &declaration, const CanonicalValue &value) const {
  return CheckValueCapacity(capacity_, declaration.key, value);
}

std::variant<CanonicalValue, ExpressionFailure> ProgramValues::Evaluate(
    const expr::CheckedExpression &checked, const KeyValues &keys) const {
  expr::ValueSnapshot snapshot;
  for (const auto &[reference, type] : checked.references()) {
    const bool parameter = reference.source == expr::Source::kParameter;
    const KeyValues &section = parameter ? parameters_ : keys;
    const auto found = section.find(reference.name);
    if (found == section.end())
      continue;  // The engine's missing_value.
    auto converted = ToExpressionValue(found->second, type);
    if (auto *refusal = std::get_if<std::string>(&converted))
      // The value read does not convert to the reference's type: an
      // `invalid_value` diagnostic naming that reference (C19).
      return ExpressionFailure{
          ConversionDiagnostic(std::move(*refusal),
                               std::string(parameter ? "param." : "key.") + reference.name),
          std::nullopt};
    (parameter ? snapshot.parameters : snapshot.keys)
        .emplace(reference.name, std::get<expr::Value>(std::move(converted)));
  }
  auto result = expr::evaluate(checked, snapshot);
  if (auto *diagnostic = std::get_if<expr::Diagnostic>(&result))
    return ExpressionFailure{*diagnostic, std::nullopt};
  auto value = FromExpressionValue(std::get<expr::Value>(result));
  if (auto *refusal = std::get_if<std::string>(&value))
    return ExpressionFailure{ConversionDiagnostic(std::move(*refusal), {}), std::nullopt};
  return std::get<CanonicalValue>(std::move(value));
}

}  // namespace manyforge::program_engine
