#include "manyforge_program_engine/catalog_rules.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

using Problem = NodeParameterRules::Problem;

[[nodiscard]] TypedError Unreadable(const std::string &problem) {
  return TypedError{std::string(codes::kProgramCaptureResolutionFailed),
                    "the node catalog cannot be read: " + problem,
                    {{"problem", CanonicalValue(problem)}},
                    {}};
}

[[nodiscard]] const CanonicalValue *Member(const CanonicalValue &object,
                                           const std::string_view name) {
  return object.is_object() ? object.find_object_member(name) : nullptr;
}

[[nodiscard]] std::string Text(const CanonicalValue *value) {
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

[[nodiscard]] bool Flag(const CanonicalValue *value, const bool otherwise) {
  return value != nullptr && value->is_bool() ? value->as_bool() : otherwise;
}

[[nodiscard]] std::string Number(const double value) {
  char text[64];
  std::snprintf(text, sizeof(text), "%.17g", value);
  return text;
}

[[nodiscard]] Problem At(std::string path, std::string message) {
  return Problem{std::move(path), std::move(message), {}};
}

/// `_condition_matches`: every named field equals the expected value, or is
/// one of an expected list.
[[nodiscard]] bool ConditionMatches(const CanonicalValue *condition,
                                    const CanonicalValue &value) {
  if (condition == nullptr || !condition->is_object() ||
      condition->as_object().empty())
    return false;
  for (const auto &[field, expected] : condition->as_object()) {
    const CanonicalValue *member = value.find_object_member(field);
    if (expected.is_array()) {
      bool found = false;
      for (const auto &item : expected.as_array())
        found = found || (member != nullptr && *member == item);
      if (!found)
        return false;
    } else if (member == nullptr || !(*member == expected)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool IsInteger(const double number) {
  return std::isfinite(number) && std::floor(number) == number;
}

/// `_key_value_matches` for the scalar key types.
[[nodiscard]] bool KeyValueMatches(const std::string_view type,
                                   const CanonicalValue &value) {
  if (type == "bool")
    return value.is_bool();
  if (type == "int64")
    return value.is_number() && IsInteger(value.as_number()) &&
           std::fabs(value.as_number()) <= 9007199254740991.0;
  if (type == "float64")
    return value.is_number();
  if (type == "string")
    return value.is_string();
  if (type == "string_list") {
    if (!value.is_array())
      return false;
    for (const auto &item : value.as_array())
      if (!item.is_string())
        return false;
    return true;
  }
  // stored_pose: its shape is the store's check (ProgramValues::Check).
  return value.is_object();
}

}  // namespace

std::variant<std::shared_ptr<const CatalogParameterRules>, TypedError>
CatalogParameterRules::FromCatalog(const CanonicalValue &catalog) {
  if (Text(Member(catalog, "api_version")) != kNodeCatalogApiVersion)
    return Unreadable("the format is not " + std::string(kNodeCatalogApiVersion));
  std::shared_ptr<CatalogParameterRules> rules(new CatalogParameterRules());
  const CanonicalValue *entries = Member(catalog, "entries");
  if (entries == nullptr || !entries->is_array())
    return Unreadable("no entries");
  if (const CanonicalValue *types = Member(catalog, "schema_types");
      types != nullptr && types->is_object())
    for (const auto &[name, schema] : types->as_object())
      rules->schema_types_.emplace(name, schema);
  for (const auto &entry : entries->as_array()) {
    const std::string id = Text(Member(entry, "id"));
    if (id.empty())
      return Unreadable("an entry has no id");
    Kind kind;
    if (const CanonicalValue *parameters = Member(entry, "parameters");
        parameters != nullptr && parameters->is_array()) {
      for (const auto &parameter : parameters->as_array()) {
        CatalogParameter row;
        row.id = Text(Member(parameter, "id"));
        if (row.id.empty())
          return Unreadable("a parameter of '" + id + "' has no id");
        row.required = Flag(Member(parameter, "required"), false);
        if (const CanonicalValue *value = Member(parameter, "default"))
          row.default_value = *value;
        if (const CanonicalValue *schema = Member(parameter, "schema")) {
          kind.schemas.emplace(row.id, *schema);
        } else if (const CanonicalValue *ref = Member(parameter, "schema_ref")) {
          kind.schemas.emplace(row.id,
                               CanonicalValue(CanonicalValue::Object{{"schema_ref", *ref}}));
        }
        kind.parameters.push_back(std::move(row));
      }
    }
    if (const CanonicalValue *execution = Member(entry, "execution")) {
      // Catalog v4 (spec 440 §4.6): `awaits_result`, never v3's `blocking`.
      const CanonicalValue *awaits = Member(*execution, "awaits_result");
      if (awaits == nullptr || !awaits->is_bool() || Member(*execution, "blocking") != nullptr)
        return Unreadable("'" + id + "' has no execution.awaits_result (catalog v4)");
      kind.execution.awaits_result = awaits->as_bool();
      kind.execution.later_motions_depend = Text(Member(*execution, "later_motions_depend"));
      kind.execution.cancellable = Flag(Member(*execution, "cancellable"), false);
      kind.execution.owner_api = Text(Member(*execution, "owner_api"));
      if (const CanonicalValue *timing = Member(*execution, "timing")) {
        if (const CanonicalValue *accepted = Member(*timing, "accepted");
            accepted != nullptr && accepted->is_array())
          for (const auto &value : accepted->as_array())
            if (value.is_string())
              kind.execution.accepted_timings.push_back(value.as_string());
        if (const CanonicalValue *value = Member(*timing, "default");
            value != nullptr && value->is_string())
          kind.execution.default_timing = value->as_string();
      }
    }
    rules->kinds_.emplace(id, std::move(kind));
  }
  return std::shared_ptr<const CatalogParameterRules>(std::move(rules));
}

const std::vector<CatalogParameter> *CatalogParameterRules::Parameters(
    const std::string_view node_id) const {
  const auto found = kinds_.find(node_id);
  return found == kinds_.end() ? nullptr : &found->second.parameters;
}

const NodeKindExecution *CatalogParameterRules::Execution(
    const std::string_view node_id) const {
  const auto found = kinds_.find(node_id);
  return found == kinds_.end() ? nullptr : &found->second.execution;
}

const CanonicalValue *CatalogParameterRules::Resolve(const CanonicalValue &schema) const {
  const CanonicalValue *current = &schema;
  // A chain of references is bounded by the number of schema types.
  for (std::size_t depth = 0U; depth <= schema_types_.size(); ++depth) {
    const CanonicalValue *ref = Member(*current, "schema_ref");
    if (ref == nullptr)
      return current;
    const std::string text = Text(ref);
    constexpr std::string_view kPrefix = "#/schema_types/";
    if (text.rfind(kPrefix, 0) != 0)
      return nullptr;
    const auto found = schema_types_.find(std::string_view(text).substr(kPrefix.size()));
    if (found == schema_types_.end())
      return nullptr;
    current = &found->second;
  }
  return nullptr;
}

std::optional<Problem> CatalogParameterRules::CheckValue(const CanonicalValue &raw_schema,
                                                         const CanonicalValue &value,
                                                         const std::string &path) const {
  const CanonicalValue *schema = Resolve(raw_schema);
  if (schema == nullptr)
    return At(path, "has a schema the catalog does not declare");
  if (value.is_null() && Flag(Member(*schema, "nullable"), false))
    return std::nullopt;
  const std::string type = Text(Member(*schema, "type"));
  const auto numeric = [&](const double number) -> std::optional<Problem> {
    const CanonicalValue *constraints = Member(*schema, "constraints");
    if (constraints == nullptr)
      return std::nullopt;
    const auto bound = [&](const std::string_view name) -> std::optional<double> {
      const CanonicalValue *member = Member(*constraints, name);
      if (member == nullptr || !member->is_number())
        return std::nullopt;
      return member->as_number();
    };
    if (const auto low = bound("min_inclusive"); low && number < *low)
      return At(path, "must be >= " + Number(*low));
    if (const auto high = bound("max_inclusive"); high && number > *high)
      return At(path, "must be <= " + Number(*high));
    if (const auto low = bound("min_exclusive"); low && number <= *low)
      return At(path, "must be > " + Number(*low));
    if (const auto high = bound("max_exclusive"); high && number >= *high)
      return At(path, "must be < " + Number(*high));
    if (const auto other = bound("not_equal"); other && number == *other)
      return At(path, "must not be " + Number(*other));
    return std::nullopt;
  };
  if (type == "string") {
    if (!value.is_string())
      return At(path, "must be a string");
  } else if (type == "float") {
    if (!value.is_number())
      return At(path, "must be a number");
    return numeric(value.as_number());
  } else if (type == "int") {
    if (!value.is_number() || !IsInteger(value.as_number()))
      return At(path, "must be an integer");
    return numeric(value.as_number());
  } else if (type == "bool") {
    if (!value.is_bool())
      return At(path, "must be a boolean");
  } else if (type == "key_value") {
    // Context-free: one of the union's types; the node's own key narrows it
    // in Check (value_type_from_key).
    const CanonicalValue *types = Member(*schema, "value_types");
    bool any = false;
    if (types != nullptr && types->is_array())
      for (const auto &item : types->as_array())
        any = any || (item.is_string() && KeyValueMatches(item.as_string(), value));
    if (!any)
      return At(path, "must be a value of one of the key types");
  } else if (type == "enum") {
    const CanonicalValue *values = Member(*schema, "values");
    bool found = false;
    if (value.is_string() && values != nullptr && values->is_array())
      for (const auto &item : values->as_array())
        found = found || item == value;
    if (!found)
      return At(path, "must be one of the enum values");
  } else if (type == "array") {
    if (!value.is_array())
      return At(path, "must be an array");
    const auto size = static_cast<double>(value.as_array().size());
    if (const CanonicalValue *length = Member(*schema, "length");
        length != nullptr && length->is_number() && size != length->as_number())
      return At(path, "must contain exactly " + Number(length->as_number()) + " items");
    if (const CanonicalValue *low = Member(*schema, "min_items");
        low != nullptr && low->is_number() && size < low->as_number())
      return At(path, "must contain at least " + Number(low->as_number()) + " items");
    if (const CanonicalValue *high = Member(*schema, "max_items");
        high != nullptr && high->is_number() && size > high->as_number())
      return At(path, "must contain at most " + Number(high->as_number()) + " items");
    if (const CanonicalValue *items = Member(*schema, "items")) {
      std::size_t index = 0U;
      for (const auto &item : value.as_array()) {
        if (auto problem = CheckValue(*items, item, path + "[" + std::to_string(index) + "]"))
          return problem;
        ++index;
      }
    }
  } else if (type == "object") {
    if (!value.is_object())
      return At(path, "must be an object");
    const CanonicalValue *properties = Member(*schema, "properties");
    const CanonicalValue::Object empty;
    const CanonicalValue::Object &declared =
        properties != nullptr && properties->is_object() ? properties->as_object() : empty;
    const CanonicalValue *additional = Member(*schema, "additional_properties");
    for (const auto &[name, member] : value.as_object()) {
      bool known = false;
      for (const auto &[declared_name, unused] : declared) {
        static_cast<void>(unused);
        known = known || declared_name == name;
      }
      if (known)
        continue;
      if (additional == nullptr || (additional->is_bool() && !additional->as_bool()))
        return At(path, "must not contain unknown fields: " + name);
      if (additional->is_object())
        if (auto problem = CheckValue(*additional, member, path + "." + name))
          return problem;
    }
    if (const CanonicalValue *required = Member(*schema, "required");
        required != nullptr && required->is_array())
      for (const auto &field : required->as_array())
        if (field.is_string() && value.find_object_member(field.as_string()) == nullptr)
          return At(path + "." + field.as_string(), "is required");
    for (const auto &[name, property] : declared) {
      const CanonicalValue *member = value.find_object_member(name);
      if (member != nullptr) {
        const CanonicalValue *allowed = Member(property, "allowed_when");
        if (allowed != nullptr && allowed->is_object() && !allowed->as_object().empty() &&
            !ConditionMatches(allowed, value))
          return At(path + "." + name, "is only allowed by its condition");
        if (auto problem = CheckValue(property, *member, path + "." + name))
          return problem;
      } else if (ConditionMatches(Member(property, "required_when"), value)) {
        return At(path + "." + name, "is required by condition");
      }
    }
    for (const std::string_view group_name : {"exactly_one", "mutually_exclusive"}) {
      const CanonicalValue *groups = Member(*schema, group_name);
      if (groups == nullptr || !groups->is_array())
        continue;
      for (const auto &group : groups->as_array()) {
        if (!group.is_array())
          continue;
        std::size_t count = 0U;
        for (const auto &field : group.as_array())
          if (field.is_string() && value.find_object_member(field.as_string()) != nullptr)
            ++count;
        if (group_name == "exactly_one" && count != 1U)
          return At(path, "must contain exactly one of its exclusive fields");
        if (group_name == "mutually_exclusive" && count > 1U)
          return At(path, "must contain at most one of its exclusive fields");
      }
    }
  }
  // The interrupt condition types: their structure is not the attempt
  // resolver's (header).
  return std::nullopt;
}

std::optional<Problem> CatalogParameterRules::Check(const std::string_view node_id,
                                                    const CanonicalValue::Object &resolved,
                                                    const ValueStore &store) const {
  const auto found = kinds_.find(node_id);
  if (found == kinds_.end())
    return At("$", "node kind '" + std::string(node_id) + "' is not in the catalog");
  const CanonicalValue parameters{CanonicalValue::Object(resolved)};
  for (const auto &[id, value] : resolved) {
    // A parameter the node kind does not declare is refused (program.py:
    // a node's parameters are its catalog's; the legacy `tcp_frame_role`
    // is refused by name, `motion_tcp_selection`).
    const auto &declared = found->second.parameters;
    if (std::none_of(declared.begin(), declared.end(),
                     [&id](const CatalogParameter &parameter) { return parameter.id == id; }))
      return At(id, id == "tcp_frame_role" ? std::string("tcp_frame_role is unsupported; select tcp_endpoint")
                                           : "is not a parameter of node kind '" + std::string(node_id) + "'");
    const auto schema = found->second.schemas.find(id);
    if (schema == found->second.schemas.end())
      continue;
    if (auto problem = CheckValue(schema->second, value, id))
      return problem;
    // A key-typed value narrowed to the named key's declared type.
    const CanonicalValue *concrete = Resolve(schema->second);
    const std::string from_key =
        concrete != nullptr ? Text(Member(*concrete, "value_type_from_key")) : std::string();
    if (from_key.empty())
      continue;
    const CanonicalValue *key = parameters.find_object_member(from_key);
    if (key == nullptr || !key->is_string())
      continue;
    const KeyDeclaration *declaration = store.program().Find(key->as_string());
    if (declaration == nullptr)
      continue;  // The resolver names an undeclared key itself.
    if (auto refusal = store.program().Check(*declaration, value, id))
      return At(id, *refusal);
  }
  return std::nullopt;
}

bool CountedInHistory(const std::string_view owner_api, const bool awaits_result) noexcept {
  return owner_api == "orchestration.clock" ||
         (owner_api == "orchestration.blackboard" && !awaits_result);
}

}  // namespace manyforge::program_engine
