#include "manyforge_program_engine/attempt_inputs.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/program_value_path.hpp>

#include <array>
#include <cstdio>
#include <set>
#include <tuple>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

using Origin = std::pair<std::string, std::optional<std::string>>;
/// (path, source kind, source reference) of an input that reads a key.
using Reader = std::tuple<std::optional<std::string>, std::string,
                          std::optional<std::string>>;

/// The sourced speed scales whose Program parameter of the same name is
/// their ceiling (decision Q1.2-b).
constexpr std::array<std::string_view, 2> kMotionCeilings{"acceleration_scale",
                                                          "velocity_scale"};

[[nodiscard]] std::string Quoted(const std::string_view text) {
  return "'" + std::string(text) + "'";
}

[[nodiscard]] std::string Number(const double value) {
  char text[64];
  std::snprintf(text, sizeof(text), "%g", value);
  return text;
}

[[nodiscard]] NodeFailure Missing(const std::string_view cause,
                                  const std::optional<std::string> &path,
                                  const std::string_view kind,
                                  const std::optional<std::string> &reference =
                                      std::nullopt) {
  return InputFailure(cause, true, path, kind, reference);
}

[[nodiscard]] NodeFailure Invalid(const std::string_view cause,
                                  const std::optional<std::string> &path,
                                  const std::string_view kind,
                                  const std::optional<std::string> &reference =
                                      std::nullopt) {
  return InputFailure(cause, false, path, kind, reference);
}

}  // namespace

std::optional<CanonicalValue> Replaced(
    const CanonicalValue &value, const deployment::ValuePath &segments,
    const std::size_t at, const CanonicalValue &replacement) {
  if (at == segments.size())
    return replacement;
  const bool last = at + 1U == segments.size();
  if (const auto *index = std::get_if<std::size_t>(&segments[at])) {
    if (!value.is_array() || *index >= value.as_array().size())
      return std::nullopt;
    auto items = value.as_array();
    auto inner = Replaced(items[*index], segments, at + 1U, replacement);
    if (!inner.has_value())
      return std::nullopt;
    items[*index] = std::move(*inner);
    return CanonicalValue(std::move(items));
  }
  const auto &name = std::get<std::string>(segments[at]);
  if (!value.is_object())
    return std::nullopt;
  auto members = value.as_object();
  for (auto &[member, item] : members) {
    if (member != name)
      continue;
    auto inner = Replaced(item, segments, at + 1U, replacement);
    if (!inner.has_value())
      return std::nullopt;
    item = std::move(*inner);
    return CanonicalValue(std::move(members));
  }
  if (!last)
    return std::nullopt;
  members.emplace_back(name, replacement);
  return CanonicalValue(std::move(members));
}

namespace {

[[nodiscard]] const CanonicalValue *Member(const CanonicalValue &object,
                                           const std::string_view name) {
  return object.is_object() ? object.find_object_member(name) : nullptr;
}

[[nodiscard]] bool StartsWithPath(const std::string &path,
                                  const std::string &prefix) {
  return path.size() > prefix.size() && path.compare(0U, prefix.size(), prefix) == 0 &&
         (path[prefix.size()] == '.' || path[prefix.size()] == '[');
}

}  // namespace

std::variant<AttemptInputs, NodeFailure> ResolveAttemptInputs(
    const ValueStore &store, const NodeParameterRules &rules,
    const AttemptInputRequest &request) {
  const ProgramValues &program = store.program();
  const auto *catalog = rules.Parameters(request.node_id);
  if (catalog == nullptr)
    return Invalid("node " + Quoted(request.node_id) + " is not in the node catalog",
                   std::nullopt, "parameter");
  std::map<std::string, CanonicalValue> resolved;
  for (const auto &parameter : *catalog)
    if (parameter.default_value.has_value())
      resolved[parameter.id] = *parameter.default_value;
  for (const auto &[id, value] : request.parameters)
    resolved[id] = value;

  std::map<std::string, const expr::CheckedExpression *> expressions;
  std::map<std::string, Origin> origins;
  std::map<std::string, std::vector<Reader>> key_readers;
  std::set<std::string, std::less<>> blackboard_keys;
  std::set<std::string, std::less<>> expression_keys;

  const auto source_reference =
      [](const std::string &path,
         const ValueSourceSpec &source) -> std::variant<Origin, NodeFailure> {
    if (source.kind != "program_parameter" && source.kind != "blackboard_key" &&
        source.kind != "blackboard_field")
      return Invalid("value source kind is unsupported", path, "parameter");
    if (!source.reference.has_value() || source.reference->empty())
      return Invalid("value source reference is invalid", path, source.kind);
    return Origin{source.kind, *source.reference};
  };

  // Keys and origins are collected in path order (`sorted(value_sources)`);
  // the values are applied in authored order below.
  std::map<std::string, const ValueSourceSpec *> sorted_sources;
  for (const auto &[path, source] : request.value_sources)
    if (!sorted_sources.emplace(path, &source).second)
      return Invalid("value source " + Quoted(path) + " is repeated", path,
                     "parameter");
  for (const auto &[path, source_pointer] : sorted_sources) {
    const ValueSourceSpec &source = *source_pointer;
    if (source.kind == "expression") {
      const auto *checked = program.ValueSource(request.node_instance_id, path);
      if (checked == nullptr)
        return Invalid("expression source " + Quoted(path) + " of node " +
                           Quoted(request.node_instance_id) +
                           " is not part of the validated Program",
                       path, "expression");
      expressions[path] = checked;
      const std::string text(checked->text());
      origins[path] = Origin{"expression", text};
      for (const auto &key : ProgramValues::KeyReferences(*checked)) {
        expression_keys.insert(key);
        key_readers[key].emplace_back(path, "expression", text);
      }
      continue;
    }
    auto origin = source_reference(path, source);
    if (auto *failure = std::get_if<NodeFailure>(&origin))
      return std::move(*failure);
    const auto &[kind, reference] = std::get<Origin>(origin);
    origins[path] =
        kind == "blackboard_field"
            ? Origin{kind, *reference + "." + source.field.value_or("None")}
            : Origin{kind, reference};
    if (kind != "program_parameter") {
      blackboard_keys.insert(*reference);
      key_readers[*reference].emplace_back(path, origins[path].first,
                                           origins[path].second);
    }
  }
  for (const auto &parameter : request.blackboard_read_parameters) {
    const auto found = resolved.find(parameter);
    if (found == resolved.end())
      return Missing("blackboard key parameter " + Quoted(parameter) + " is absent",
                     parameter, "parameter");
    if (!found->second.is_string() || found->second.as_string().empty())
      return Invalid("blackboard key parameter " + Quoted(parameter) + " is invalid",
                     parameter, "parameter");
    const std::string &key = found->second.as_string();
    blackboard_keys.insert(key);
    key_readers[key].emplace_back(parameter, "blackboard_key", key);
  }

  // A collision rule may name its Scene object by a key, read with the
  // node's other inputs.
  struct RuleObject {
    std::size_t row;
    std::string side;
    std::size_t selection;
    std::string key;
    std::optional<std::string> field;
  };
  std::vector<RuleObject> rule_objects;
  if (const auto rules_value = resolved.find("collision_rules");
      rules_value != resolved.end() && rules_value->second.is_array()) {
    const auto &rows = rules_value->second.as_array();
    for (std::size_t row = 0U; row < rows.size(); ++row) {
      if (!rows[row].is_object())
        continue;
      for (const std::string side : {"a", "b"}) {
        const auto *selections = Member(rows[row], side);
        if (selections == nullptr || !selections->is_array())
          continue;
        for (std::size_t i = 0U; i < selections->as_array().size(); ++i) {
          const auto &selection = selections->as_array()[i];
          const auto *kind = Member(selection, "kind");
          const auto *key = Member(selection, "blackboard_key");
          if (kind == nullptr || !kind->is_string() ||
              kind->as_string() != "scene_object" || key == nullptr)
            continue;
          const std::string path = "collision_rules[" + std::to_string(row) + "]." +
                                   side + "[" + std::to_string(i) + "].blackboard_key";
          if (!key->is_string() || key->as_string().empty())
            return Invalid("collision rule blackboard key at " + Quoted(path) +
                               " is invalid",
                           path, "parameter");
          const auto *field = Member(selection, "field");
          rule_objects.push_back(RuleObject{
              row, side, i, key->as_string(),
              field != nullptr && field->is_string()
                  ? std::optional<std::string>(field->as_string())
                  : std::nullopt});
          blackboard_keys.insert(key->as_string());
          key_readers[key->as_string()].emplace_back(path, "blackboard_key",
                                                     key->as_string());
        }
      }
    }
  }

  // The active TCP's key is fixed by the bound target role.
  if (request.derived_active_tcp_key.has_value()) {
    if (!IsActiveTcpKey(*request.derived_active_tcp_key))
      return Invalid("derived Active TCP key is invalid", std::nullopt,
                     "blackboard_key", *request.derived_active_tcp_key);
    blackboard_keys.insert(*request.derived_active_tcp_key);
  }

  const auto key_reader = [&key_readers](const std::string &key) -> Reader {
    const auto found = key_readers.find(key);
    if (found == key_readers.end() || found->second.empty())
      return Reader{std::nullopt, "blackboard_key", key};
    return found->second.front();
  };

  std::set<std::string, std::less<>> all_keys = blackboard_keys;
  all_keys.insert(expression_keys.begin(), expression_keys.end());
  for (const auto &key : all_keys) {
    if (const auto failure = store.CheckReadable(key)) {
      const auto [path, kind, reference] = key_reader(key);
      return Invalid(failure->message, path, kind, reference);
    }
  }
  // One snapshot serves every source, expression and read: a key an
  // expression reads may be empty (the expression then fails naming it); a
  // key bound or read directly must have a value.
  std::set<std::string, std::less<>> optional;
  for (const auto &key : expression_keys)
    if (blackboard_keys.count(key) == 0U)
      optional.insert(key);
  auto taken = store.Snapshot(blackboard_keys, optional);
  if (auto *failure = std::get_if<ReadFailure>(&taken)) {
    if (failure->problem == ReadProblem::kExpression &&
        failure->expression.has_value()) {
      const Reader reader =
          failure->expression->computed_key.has_value()
              ? key_reader(*failure->expression->computed_key)
              : Reader{std::nullopt, "blackboard_key", std::nullopt};
      return ExpressionInputFailure(*failure->expression, std::get<0>(reader),
                                    std::get<1>(reader), std::get<2>(reader));
    }
    const auto [path, kind, reference] = key_reader(failure->key);
    return Missing("blackboard key " + Quoted(failure->key) + " has no value",
                   path, kind, reference);
  }
  const ValueSnapshot &snapshot = std::get<ValueSnapshot>(taken);

  for (const auto &object : rule_objects) {
    const CanonicalValue *named = &snapshot.values.at(object.key);
    if (object.field.has_value())
      named = Member(*named, *object.field);
    const std::string path = "collision_rules[" + std::to_string(object.row) + "]." +
                             object.side + "[" + std::to_string(object.selection) +
                             "].blackboard_key";
    if (named == nullptr || !named->is_string() || named->as_string().empty())
      return Invalid("blackboard key " + Quoted(object.key) + " names no Scene object",
                     path, "blackboard_key", object.key);
    deployment::ValuePath segments{std::string("collision_rules"), object.row,
                                   object.side, object.selection};
    auto replaced = Replaced(
        resolved["collision_rules"], segments, 1U,
        CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("scene_object")},
            {"scene_resource_id", *named}}));
    resolved["collision_rules"] = std::move(*replaced);
  }

  for (const auto &[path, source] : request.value_sources) {
    CanonicalValue value;
    if (const auto expression = expressions.find(path);
        expression != expressions.end()) {
      const std::string label = "node " + Quoted(request.node_instance_id) +
                                " value_sources." + path;
      auto evaluated =
          program.Evaluate(*expression->second, snapshot.values, label);
      if (auto *failure = std::get_if<ExpressionFailure>(&evaluated)) {
        const std::string text(expression->second->text());
        return ExpressionInputFailure(
            WithDependency(std::move(*failure), label, text, snapshot.failures),
            path, "expression", text);
      }
      value = std::get<CanonicalValue>(std::move(evaluated));
    } else if (source.kind == "program_parameter") {
      const auto found = program.parameters().find(*source.reference);
      if (found == program.parameters().end())
        return Missing("Program parameter " + Quoted(*source.reference) +
                           " has no run value",
                       path, source.kind, *source.reference);
      value = found->second;
    } else {
      value = snapshot.values.at(*source.reference);
      if (source.kind == "blackboard_field") {
        const auto &origin = origins[path];
        if (!source.field.has_value() || source.field->empty() ||
            !value.is_object())
          return Invalid("blackboard field " + Quoted(*source.reference) + "." +
                             source.field.value_or("None") +
                             " is unavailable: blackboard key " +
                             Quoted(*source.reference) + " holds no such field",
                         path, origin.first, origin.second);
        const auto *field = value.find_object_member(*source.field);
        if (field == nullptr)
          return Missing("blackboard field " + Quoted(*source.reference) + "." +
                             *source.field +
                             " is unavailable: the stored value has no such field",
                         path, origin.first, origin.second);
        value = *field;
      }
    }
    deployment::ValuePath segments;
    try {
      segments = deployment::parse_value_path(path);
    } catch (const deployment::ValuePathError &error) {
      return Invalid(error.what(), path, origins[path].first, origins[path].second);
    }
    if (segments.empty() || !std::holds_alternative<std::string>(segments.front()))
      return Invalid("value source " + Quoted(path) + " names no parameter", path,
                     origins[path].first, origins[path].second);
    const auto &root = std::get<std::string>(segments.front());
    const auto present = resolved.find(root);
    const std::string names_nothing = "value source " + Quoted(path) +
                                      " names no value of node " +
                                      Quoted(request.node_id);
    if (segments.size() > 1U && present == resolved.end())
      return Invalid(names_nothing, path, origins[path].first, origins[path].second);
    auto replaced = Replaced(present == resolved.end() ? CanonicalValue()
                                                       : present->second,
                             segments, 1U, value);
    if (!replaced.has_value())
      return Invalid(names_nothing, path, origins[path].first, origins[path].second);
    resolved[root] = std::move(*replaced);
  }

  // The source of the value at a parameter path.
  const auto origin = [&](const std::string &path) -> Origin {
    const std::string *covering = nullptr;
    for (const auto &[source_path, source] : request.value_sources) {
      static_cast<void>(source);
      if ((path == source_path || StartsWithPath(path, source_path)) &&
          (covering == nullptr || source_path.size() > covering->size()))
        covering = &source_path;
    }
    if (covering != nullptr)
      return origins[*covering];
    for (const auto &[source_path, source] : sorted_sources) {
      static_cast<void>(source);
      if (StartsWithPath(source_path, path))
        return origins[source_path];  // The first beneath, in path order.
    }
    return Origin{"parameter", std::nullopt};
  };

  std::set<std::string> known;
  for (const auto &parameter : *catalog)
    known.insert(parameter.id);
  for (const auto &[id, value] : resolved) {
    static_cast<void>(value);
    if (known.count(id) == 0U) {
      const auto [kind, reference] = origin(id);
      return Invalid("node " + Quoted(request.node_id) +
                         " has unknown resolved parameters ['" + id + "']",
                     id, kind, reference);
    }
  }
  for (const auto &parameter : *catalog) {
    if (parameter.required && resolved.count(parameter.id) == 0U)
      return Missing("node " + Quoted(request.node_id) + " is missing parameters ['" +
                         parameter.id + "']",
                     parameter.id, "parameter");
  }
  CanonicalValue::Object members;
  for (auto &[id, value] : resolved)
    members.emplace_back(id, std::move(value));
  const CanonicalValue parameters(std::move(members));
  if (auto problem = rules.Check(request.node_id, parameters.as_object(), store)) {
    const auto [kind, reference] = origin(problem->path);
    NodeFailure failure = Invalid(problem->message, problem->path, kind, reference);
    // details.update(frame_error.details): the problem's own details win.
    for (auto &[name, value] : problem->details) {
      bool replaced = false;
      for (auto &[existing, item] : failure.details)
        if (existing == name) {
          item = std::move(value);
          replaced = true;
        }
      if (!replaced)
        failure.details.emplace_back(name, std::move(value));
    }
    CanonicalValue ordered(std::move(failure.details));
    failure.details = ordered.as_object();
    return failure;
  }
  // A sourced speed scale may not exceed the Program parameter of the same
  // name: refused, never clamped.
  for (const auto ceiling_name : kMotionCeilings) {
    const std::string id(ceiling_name);
    if (sorted_sources.count(id) == 0U)
      continue;
    const auto ceiling = program.parameters().find(id);
    const auto *value = parameters.find_object_member(id);
    if (ceiling == program.parameters().end() || !ceiling->second.is_number() ||
        value == nullptr || !value->is_number())
      continue;
    if (value->as_number() > ceiling->second.as_number()) {
      const auto [kind, reference] = origin(id);
      NodeFailure failure =
          Invalid(id + "=" + Number(value->as_number()) + " exceeds Program " + id +
                      "=" + Number(ceiling->second.as_number()),
                  id, kind, reference);
      failure.code = std::string(codes::kMotionValueAboveProgramLimit);
      return failure;
    }
  }
  AttemptInputs inputs;
  inputs.parameters = parameters.as_object();
  for (const auto &parameter : request.blackboard_read_parameters) {
    const auto *key = parameters.find_object_member(parameter);
    inputs.blackboard.emplace(parameter, snapshot.values.at(key->as_string()));
  }
  if (request.derived_active_tcp_key.has_value()) {
    const CanonicalValue &active =
        snapshot.values.at(*request.derived_active_tcp_key);
    inputs.blackboard.emplace(*request.derived_active_tcp_key, active);
    inputs.blackboard.emplace("active_tcp", active);
  }
  inputs.origins = std::move(origins);
  return inputs;
}

// ---------------------------------------------------------------------------
// StoreParameterResolver.
// ---------------------------------------------------------------------------

StoreParameterResolver::StoreParameterResolver(
    const ValueStore &store, const NodeParameterRules &rules,
    std::map<std::string, AttemptInputRequest> composites)
    : store_(store), rules_(rules), composites_(std::move(composites)) {}

std::variant<ResolvedParameter, NodeFailure> StoreParameterResolver::Resolve(
    const NodeSpec &node, const std::string_view parameter) {
  const auto found = composites_.find(node.node_instance_id);
  if (found == composites_.end())
    return Missing("the node's parameter " + Quoted(parameter) + " has no source",
                   std::string(parameter), "parameter");
  auto resolved = ResolveAttemptInputs(store_, rules_, found->second);
  if (auto *failure = std::get_if<NodeFailure>(&resolved))
    return std::move(*failure);
  auto &inputs = std::get<AttemptInputs>(resolved);
  const CanonicalValue *value = nullptr;
  for (const auto &[name, item] : inputs.parameters)
    if (name == parameter)
      value = &item;
  if (value == nullptr)
    return Missing("the node's parameter " + Quoted(parameter) + " has no value",
                   std::string(parameter), "parameter");
  ResolvedParameter result{*value, "parameter", std::nullopt};
  const auto origin = inputs.origins.find(std::string(parameter));
  if (origin != inputs.origins.end()) {
    result.source_kind = origin->second.first;
    result.source_reference = origin->second.second;
  }
  return result;
}

}  // namespace manyforge::program_engine
