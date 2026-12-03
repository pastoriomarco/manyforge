#include "manyforge_program_engine/program_values.hpp"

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

[[nodiscard]] TypedError CaptureRefused(const std::string_view what,
                                        const std::string &name,
                                        std::string problem) {
  TypedError error;
  error.code = std::string(codes::kProgramCaptureResolutionFailed);
  error.message = "the Program values cannot be run: " + std::string(what) +
                  " '" + name + "': " + problem;
  error.details = {{std::string(what), CanonicalValue(name)},
                   {"problem", CanonicalValue(std::move(problem))}};
  return error;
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

[[nodiscard]] std::string DescribeDiagnostic(const expr::Diagnostic &d) {
  return d.code + " at character " + std::to_string(d.position) + ": " +
         d.message;
}

[[nodiscard]] std::string DescribeDiagnostics(
    const std::vector<expr::Diagnostic> &diagnostics) {
  return diagnostics.empty() ? std::string("the expression does not check")
                             : DescribeDiagnostic(diagnostics.front());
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
/// checked by the Program's own declared-type validator (KeyValueRules).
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

// ---------------------------------------------------------------------------
// ProgramValues.
// ---------------------------------------------------------------------------

std::variant<std::shared_ptr<const ProgramValues>, TypedError>
ProgramValues::Compile(ProgramValuesInput input) {
  std::shared_ptr<ProgramValues> values(new ProgramValues());
  values->rules_ = std::move(input.rules);
  for (auto &parameter : input.parameters) {
    values->parameter_types_[parameter.id] = parameter.type;
    values->parameters_[parameter.id] = std::move(parameter.value);
  }
  for (auto &declaration : input.keys) {
    std::string key = declaration.key;
    if (!values->keys_.emplace(key, std::move(declaration)).second)
      return CaptureRefused("key", key, "the key is declared twice");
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
      return CaptureRefused("key", key,
                            "a computed key must be bool, int64, float64 or string");
    auto parsed = expr::parse(*declaration.expression);
    if (auto *diagnostic = std::get_if<expr::Diagnostic>(&parsed))
      return CaptureRefused("key", key, DescribeDiagnostic(*diagnostic));
    auto checked = expr::check(std::get<expr::ParsedExpression>(parsed),
                               environment, *destination);
    if (auto *diagnostics = std::get_if<std::vector<expr::Diagnostic>>(&checked))
      return CaptureRefused("key", key, DescribeDiagnostics(*diagnostics));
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
      return CaptureRefused("key", key, "computed keys read each other: " + *cycle);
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
      return CaptureRefused("node", name, DescribeDiagnostic(*diagnostic));
    auto checked = expr::check(std::get<expr::ParsedExpression>(parsed),
                               environment, source.destination);
    if (auto *diagnostics = std::get_if<std::vector<expr::Diagnostic>>(&checked))
      return CaptureRefused("node", name, DescribeDiagnostics(*diagnostics));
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

std::optional<std::string> ProgramValues::Check(
    const KeyDeclaration &declaration, const CanonicalValue &value,
    const std::string_view label, const bool check_frame_facts) const {
  const std::string name(label);
  if (IsAuthoredType(declaration.type)) {
    if (!MatchesAuthoredShape(value, declaration.type))
      return name + " does not match " + declaration.type;
  } else {
    if (!MatchesScalarType(value, declaration.type))
      return name + " does not match " + declaration.type;
    // _validate_fields: exactly the declared fields, each of its type; the
    // model-response and selection exceptions keep their empty identities.
    if (!declaration.fields.empty() && value.is_object()) {
      const auto &object = value.as_object();
      bool same = object.size() == declaration.fields.size();
      for (const auto &field : declaration.fields)
        same = same && value.find_object_member(field.name) != nullptr;
      if (!same) {
        std::string names;
        for (const auto &field : declaration.fields)
          names += (names.empty() ? "'" : ", '") + field.name + "'";
        return name + " must contain exactly declared fields [" + names + "]";
      }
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
          return name + "." + field.name + " does not match " + field.type;
      }
    }
  }
  if (rules_ != nullptr)
    return rules_->Check(declaration, value, label, check_frame_facts);
  return std::nullopt;
}

std::variant<CanonicalValue, ExpressionFailure> ProgramValues::Evaluate(
    const expr::CheckedExpression &checked, const KeyValues &keys,
    const std::string_view label) const {
  const std::string prefix =
      std::string(label) + " = '" + std::string(checked.text()) + "': ";
  expr::ValueSnapshot snapshot;
  for (const auto &[reference, type] : checked.references()) {
    const bool parameter = reference.source == expr::Source::kParameter;
    const KeyValues &section = parameter ? parameters_ : keys;
    const auto found = section.find(reference.name);
    if (found == section.end())
      continue;  // The engine's missing_value.
    auto converted = ToExpressionValue(found->second, type);
    if (auto *refusal = std::get_if<std::string>(&converted))
      return ExpressionFailure{prefix + "invalid_value: " + *refusal, std::nullopt,
                               std::nullopt};
    (parameter ? snapshot.parameters : snapshot.keys)
        .emplace(reference.name, std::get<expr::Value>(std::move(converted)));
  }
  auto result = expr::evaluate(checked, snapshot);
  if (auto *diagnostic = std::get_if<expr::Diagnostic>(&result))
    return ExpressionFailure{prefix + DescribeDiagnostic(*diagnostic), *diagnostic,
                             std::nullopt};
  auto value = FromExpressionValue(std::get<expr::Value>(result));
  if (auto *refusal = std::get_if<std::string>(&value))
    return ExpressionFailure{prefix + "invalid_value: " + *refusal, std::nullopt,
                             std::nullopt};
  return std::get<CanonicalValue>(std::move(value));
}

}  // namespace manyforge::program_engine
