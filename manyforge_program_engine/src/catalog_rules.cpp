#include "manyforge_program_engine/catalog_rules.hpp"

#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_deployment/program_contract.hpp>

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

using Problem = CatalogParameterRules::Problem;

/// The node catalog is not the one this build reads (`catalog_unreadable`),
/// with the document path of the finding.
[[nodiscard]] TypedError Unreadable(const std::string_view path, const ProblemKind kind) {
  link::ValidationProblemIn problem;
  problem.path = path;
  problem.problem = kind;
  link::ErrorDetailsProgramNodeIn details;
  details.problem = &problem;
  return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::catalog_unreadable, details);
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

[[nodiscard]] Problem At(std::string path, const ProblemKind problem) {
  return Problem{std::move(path), problem, {}};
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

const CatalogParameterRules &CatalogParameterRules::Build() {
  static const CatalogParameterRules rules = [] {
    auto read = FromCatalog(deployment::build_node_catalog());
    // The build's own catalog: its generated kinds come from the same file.
    return std::get<CatalogParameterRules>(std::move(read));
  }();
  return rules;
}

std::variant<CatalogParameterRules, TypedError> CatalogParameterRules::FromCatalog(const CanonicalValue &catalog) {
  if (Text(Member(catalog, "api_version")) != kNodeCatalogApiVersion)
    return Unreadable("api_version", ProblemKind::version_unsupported);
  CatalogParameterRules rules;
  rules.kinds_.resize(params::kKindCount + 1U);
  const CanonicalValue *entries = Member(catalog, "entries");
  if (entries == nullptr || !entries->is_array())
    return Unreadable("entries", ProblemKind::missing);
  if (const CanonicalValue *types = Member(catalog, "schema_types"); types != nullptr && types->is_object())
    for (const auto &[name, schema] : types->as_object())
      rules.schema_types_.emplace(name, schema);
  const CanonicalValue::Array &entry_rows = entries->as_array();
  for (std::size_t entry_row = 0U; entry_row < entry_rows.size(); ++entry_row) {
    const CanonicalValue &entry = entry_rows[entry_row];
    const std::string id = Text(Member(entry, "id"));
    const std::optional<link::NodeParameters> kind_id = params::KindOf(id);
    if (!kind_id.has_value())
      return Unreadable("entries[" + std::to_string(entry_row) + "].id", ProblemKind::unsupported);
    const std::span<const params::ParameterInfo> declared = params::ParametersOf(*kind_id);
    const auto index_of = [&declared](const std::string_view name) -> std::optional<std::size_t> {
      for (std::size_t i = 0U; i < declared.size(); ++i)
        if (declared[i].id == name)
          return i;
      return std::nullopt;
    };
    NodeKindRules &kind = rules.kinds_[static_cast<std::size_t>(*kind_id)];
    kind.schemas.resize(declared.size());
    kind.type_from_key.resize(declared.size());
    const CanonicalValue *parameters = Member(entry, "parameters");
    if (parameters == nullptr || !parameters->is_array() || parameters->as_array().size() != declared.size())
      return Unreadable("entries[" + std::to_string(entry_row) + "].parameters", ProblemKind::cardinality);
    for (std::size_t i = 0U; i < declared.size(); ++i) {
      const CanonicalValue &parameter = parameters->as_array()[i];
      if (Text(Member(parameter, "id")) != declared[i].id)
        return Unreadable("entries[" + std::to_string(entry_row) + "].parameters[" + std::to_string(i) + "].id",
                          ProblemKind::mismatch);
      if (const CanonicalValue *schema = Member(parameter, "schema"))
        kind.schemas[i] = *schema;
      else if (const CanonicalValue *ref = Member(parameter, "schema_ref"))
        kind.schemas[i] = CanonicalValue(CanonicalValue::Object{{"schema_ref", *ref}});
    }
    for (std::size_t i = 0U; i < declared.size(); ++i) {
      if (kind.schemas[i].is_null())
        continue;
      const CanonicalValue *concrete = rules.Resolve(kind.schemas[i]);
      if (const std::string from_key = concrete != nullptr ? Text(Member(*concrete, "value_type_from_key")) : "";
          !from_key.empty())
        kind.type_from_key[i] = index_of(from_key);
    }
    if (const CanonicalValue *blackboard = Member(entry, "blackboard"))
      for (const auto &[side, out] : std::array<std::pair<std::string_view, std::vector<std::size_t> *>, 2U>{
               {{"reads", &kind.read_parameters}, {"writes", &kind.write_parameters}}})
        if (const CanonicalValue *rows = Member(*blackboard, side); rows != nullptr && rows->is_array())
          for (const auto &row : rows->as_array())
            if (const auto index = index_of(Text(Member(row, "key_parameter"))); index.has_value()) {
              if (std::find(out->begin(), out->end(), *index) == out->end())
                out->push_back(*index);
              // P3: `missing_key` per read row (catalog v4 `wait` | `failure`).
              if (out == &kind.read_parameters && Text(Member(row, "missing_key")) == "wait" &&
                  std::find(kind.waiting_read_parameters.begin(), kind.waiting_read_parameters.end(), *index) ==
                      kind.waiting_read_parameters.end())
                kind.waiting_read_parameters.push_back(*index);
            }
    if (const CanonicalValue *requirements = Member(entry, "required_capabilities");
        requirements != nullptr && requirements->is_array())
      for (const auto &row : requirements->as_array()) {
        CapabilityRequirement requirement;
        requirement.capability_id = Text(Member(row, "capability_id"));
        requirement.scope = Text(Member(row, "scope"));
        requirement.target_parameter = index_of(Text(Member(row, "target_parameter")));
        requirement.target_item_field = Text(Member(row, "target_item_field"));
        requirement.component_parameter = index_of(Text(Member(row, "component_parameter")));
        if (const CanonicalValue *when = Member(row, "when")) {
          requirement.when_parameter = index_of(Text(Member(*when, "parameter")));
          if (const CanonicalValue *equals = Member(*when, "equals"))
            requirement.when_equals = *equals;
        }
        requirement.effectful = Flag(Member(row, "effectful"), false);
        kind.capabilities.push_back(std::move(requirement));
      }
    if (const CanonicalValue *execution = Member(entry, "execution")) {
      // Catalog v4 (spec 440 §4.6): `awaits_result`, never v3's `blocking`.
      const CanonicalValue *awaits = Member(*execution, "awaits_result");
      if (awaits == nullptr)
        return Unreadable("entries[" + std::to_string(entry_row) + "].execution.awaits_result", ProblemKind::missing);
      if (!awaits->is_bool())
        return Unreadable("entries[" + std::to_string(entry_row) + "].execution.awaits_result",
                          ProblemKind::wrong_type);
      if (Member(*execution, "blocking") != nullptr)
        return Unreadable("entries[" + std::to_string(entry_row) + "].execution.awaits_result",
                          ProblemKind::not_allowed);
      kind.execution.awaits_result = awaits->as_bool();
      kind.execution.later_motions_depend = Text(Member(*execution, "later_motions_depend"));
      kind.execution.cancellable = Flag(Member(*execution, "cancellable"), false);
      kind.execution.owner_api = Text(Member(*execution, "owner_api"));
      if (const CanonicalValue *timing = Member(*execution, "timing")) {
        if (const CanonicalValue *accepted = Member(*timing, "accepted"); accepted != nullptr && accepted->is_array())
          for (const auto &value : accepted->as_array())
            if (value.is_string())
              kind.execution.accepted_timings.push_back(value.as_string());
        if (const CanonicalValue *value = Member(*timing, "default"); value != nullptr && value->is_string())
          kind.execution.default_timing = value->as_string();
      }
    }
  }
  return rules;
}

const NodeKindRules *CatalogParameterRules::Kind(const link::NodeParameters kind) const noexcept {
  const auto index = static_cast<std::size_t>(kind);
  return index == 0U || index >= kinds_.size() ? nullptr : &kinds_[index];
}

const NodeKindExecution *CatalogParameterRules::Execution(const link::NodeParameters kind) const noexcept {
  const NodeKindRules *rules = Kind(kind);
  return rules != nullptr ? &rules->execution : nullptr;
}

const CanonicalValue *CatalogParameterRules::Type(const std::string_view name) const {
  const auto found = schema_types_.find(name);
  return found == schema_types_.end() ? nullptr : &found->second;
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
    return At(path, ProblemKind::unknown_reference);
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
      return At(path, ProblemKind::out_of_range);
    if (const auto high = bound("max_inclusive"); high && number > *high)
      return At(path, ProblemKind::out_of_range);
    if (const auto low = bound("min_exclusive"); low && number <= *low)
      return At(path, ProblemKind::out_of_range);
    if (const auto high = bound("max_exclusive"); high && number >= *high)
      return At(path, ProblemKind::out_of_range);
    if (const auto other = bound("not_equal"); other && number == *other)
      return At(path, ProblemKind::not_allowed);
    return std::nullopt;
  };
  if (type == "string") {
    if (!value.is_string())
      return At(path, ProblemKind::wrong_type);
  } else if (type == "float") {
    if (!value.is_number())
      return At(path, ProblemKind::wrong_type);
    return numeric(value.as_number());
  } else if (type == "int") {
    if (!value.is_number() || !IsInteger(value.as_number()))
      return At(path, ProblemKind::wrong_type);
    return numeric(value.as_number());
  } else if (type == "bool") {
    if (!value.is_bool())
      return At(path, ProblemKind::wrong_type);
  } else if (type == "key_value") {
    // Context-free: one of the union's types; the node's own key narrows it
    // in Check (value_type_from_key).
    const CanonicalValue *types = Member(*schema, "value_types");
    bool any = false;
    if (types != nullptr && types->is_array())
      for (const auto &item : types->as_array())
        any = any || (item.is_string() && KeyValueMatches(item.as_string(), value));
    if (!any)
      return At(path, ProblemKind::unsupported);
  } else if (type == "enum") {
    const CanonicalValue *values = Member(*schema, "values");
    bool found = false;
    if (value.is_string() && values != nullptr && values->is_array())
      for (const auto &item : values->as_array())
        found = found || item == value;
    if (!found)
      return At(path, ProblemKind::invalid_value);
  } else if (type == "array") {
    if (!value.is_array())
      return At(path, ProblemKind::wrong_type);
    const auto size = static_cast<double>(value.as_array().size());
    if (const CanonicalValue *length = Member(*schema, "length");
        length != nullptr && length->is_number() && size != length->as_number())
      return At(path, ProblemKind::cardinality);
    if (const CanonicalValue *low = Member(*schema, "min_items");
        low != nullptr && low->is_number() && size < low->as_number())
      return At(path, ProblemKind::cardinality);
    if (const CanonicalValue *high = Member(*schema, "max_items");
        high != nullptr && high->is_number() && size > high->as_number())
      return At(path, ProblemKind::cardinality);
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
      return At(path, ProblemKind::wrong_type);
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
        return At(path, ProblemKind::unknown_member);
      if (additional->is_object())
        if (auto problem = CheckValue(*additional, member, path + "." + name))
          return problem;
    }
    if (const CanonicalValue *required = Member(*schema, "required");
        required != nullptr && required->is_array())
      for (const auto &field : required->as_array())
        if (field.is_string() && value.find_object_member(field.as_string()) == nullptr)
          return At(path + "." + field.as_string(), ProblemKind::missing);
    for (const auto &[name, property] : declared) {
      const CanonicalValue *member = value.find_object_member(name);
      if (member != nullptr) {
        const CanonicalValue *allowed = Member(property, "allowed_when");
        if (allowed != nullptr && allowed->is_object() && !allowed->as_object().empty() &&
            !ConditionMatches(allowed, value))
          return At(path + "." + name, ProblemKind::not_allowed);
        if (auto problem = CheckValue(property, *member, path + "." + name))
          return problem;
      } else if (ConditionMatches(Member(property, "required_when"), value)) {
        return At(path + "." + name, ProblemKind::missing);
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
          return At(path, ProblemKind::cardinality);
        if (group_name == "mutually_exclusive" && count > 1U)
          return At(path, ProblemKind::cardinality);
      }
    }
  }
  // The interrupt condition types: their structure is not the attempt
  // resolver's (header).
  return std::nullopt;
}

std::optional<Problem> CatalogParameterRules::CheckParameter(const params::Parameters &parameters,
                                                             const std::size_t parameter,
                                                             const ValueStore &store,
                                                             const ValueProvenance provenance) const {
  const auto kind_id = static_cast<link::NodeParameters>(parameters.index());
  const NodeKindRules *kind = Kind(kind_id);
  const auto declared = params::ParametersOf(kind_id);
  if (kind == nullptr || parameter >= declared.size() || kind->schemas[parameter].is_null())
    return std::nullopt;
  const std::optional<CanonicalValue> value = params::MemberValue(parameters, parameter);
  if (!value.has_value())
    return std::nullopt;  // absent: the node's own reads report it
  const std::string id(declared[parameter].id);
  if (auto problem = CheckValue(kind->schemas[parameter], *value, id))
    return problem;
  // A key-typed value narrowed to the named key's declared type.
  const auto &from_key = kind->type_from_key[parameter];
  if (!from_key.has_value())
    return std::nullopt;
  const std::string *key = params::MemberText(parameters, *from_key);
  if (key == nullptr)
    return std::nullopt;
  const KeyDeclaration *declaration = store.program().Find(*key);
  if (declaration == nullptr)
    return std::nullopt;  // The resolver names an undeclared key itself.
  // A captured-frame refusal carries its details (OD-470 (x): 0.3.1's
  // `frame_error` on the INPUT_INVALID failure and the preview refusal).
  std::optional<FrameRefusal> frame;
  if (auto refusal = store.program().Check(*declaration, *value, id, provenance, &frame))
    return Problem{std::move(refusal->path), refusal->problem, std::move(frame)};
  return std::nullopt;
}

bool CountedInHistory(const std::string_view owner_api, const bool awaits_result) noexcept {
  return owner_api == "orchestration.clock" ||
         (owner_api == "orchestration.blackboard" && !awaits_result);
}

}  // namespace manyforge::program_engine
