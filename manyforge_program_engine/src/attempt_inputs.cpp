#include "manyforge_program_engine/attempt_inputs.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/program_value_path.hpp>

#include <algorithm>
#include <array>
#include <set>
#include <tuple>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

using Origin = std::pair<std::string, std::optional<std::string>>;
/// (path, source kind, source reference) of an input that reads a key.
using Reader = std::tuple<std::optional<std::string>, std::string, std::optional<std::string>>;

/// The sourced speed scales whose Program parameter of the same name is
/// their ceiling (decision Q1.2-b).
constexpr std::array<std::string_view, 2> kMotionCeilings{"acceleration_scale", "velocity_scale"};

[[nodiscard]] NodeFailure Missing(const std::optional<std::string> &path, const std::string_view kind,
                                  const std::optional<std::string> &reference = std::nullopt) {
  return InputFailure(ProblemKind::missing, true, path, kind, reference);
}

[[nodiscard]] NodeFailure Invalid(const ProblemKind problem, const std::optional<std::string> &path,
                                  const std::string_view kind,
                                  const std::optional<std::string> &reference = std::nullopt) {
  return InputFailure(problem, false, path, kind, reference);
}

[[nodiscard]] ProblemKind ReadProblemKind(const ReadProblem problem) noexcept {
  switch (problem) {
    case ReadProblem::kUndeclared:
      return ProblemKind::unknown_reference;
    case ReadProblem::kNotReadable:
      return ProblemKind::not_allowed;
    case ReadProblem::kNoValue:
      return ProblemKind::missing;
    case ReadProblem::kExpression:
      return ProblemKind::invalid_value;
  }
  return ProblemKind::invalid_value;
}

[[nodiscard]] bool StartsWithPath(const std::string &path, const std::string &prefix) {
  return path.size() > prefix.size() && path.compare(0U, prefix.size(), prefix) == 0 &&
         (path[prefix.size()] == '.' || path[prefix.size()] == '[');
}


/// A checked expression's result kind as a Program value type (the arm a
/// Program value destination takes).
[[nodiscard]] std::optional<link::ProgramValueType> ValueTypeOf(const expr::ValueKind kind) noexcept {
  switch (kind) {
    case expr::ValueKind::kBool:
      return link::ProgramValueType::bool_;
    case expr::ValueKind::kInt64:
      return link::ProgramValueType::int64;
    case expr::ValueKind::kFloat64:
      return link::ProgramValueType::float64;
    case expr::ValueKind::kString:
      return link::ProgramValueType::string_;
    default:
      return std::nullopt;
  }
}

/// The failure path only (B2: today's message): `value` spliced into the
/// root parameter's JSON form at `segments` (orchestration_values.py
/// `replace_at_path`), then checked against the parameter's schema, which
/// names the first issue as the runner did.
[[nodiscard]] std::optional<CanonicalValue> Spliced(const CanonicalValue &value, const deployment::ValuePath &segments,
                                                    const std::size_t at, const CanonicalValue &replacement) {
  if (at == segments.size())
    return replacement;
  const bool last = at + 1U == segments.size();
  if (const auto *index = std::get_if<std::size_t>(&segments[at])) {
    if (!value.is_array() || *index >= value.as_array().size())
      return std::nullopt;
    auto items = value.as_array();
    auto inner = Spliced(items[*index], segments, at + 1U, replacement);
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
    auto inner = Spliced(item, segments, at + 1U, replacement);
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

[[nodiscard]] std::string_view ProblemText(const params::ValueProblem problem) noexcept {
  switch (problem) {
    case params::ValueProblem::kWrongType:
      return "has the wrong type";
    case params::ValueProblem::kUnknownMember:
      return "has an unknown member";
    case params::ValueProblem::kMissingMember:
      return "misses a required member";
    case params::ValueProblem::kUnknownChoice:
      return "is not one of its choices";
    case params::ValueProblem::kNotIntegral:
      return "must be an integer";
    case params::ValueProblem::kOutOfRange:
      return "is out of range";
    case params::ValueProblem::kCapacityExceeded:
      return "has more items than its capacity";
    case params::ValueProblem::kExclusiveMembers:
      return "excludes another member present in its group";
    case params::ValueProblem::kNoValueAtPath:
      return "names no value";
  }
  return "is invalid";
}

[[nodiscard]] ProblemKind ProblemKindOf(const params::ValueProblem problem) noexcept {
  switch (problem) {
    case params::ValueProblem::kWrongType:
      return ProblemKind::wrong_type;
    case params::ValueProblem::kUnknownMember:
      return ProblemKind::unknown_member;
    case params::ValueProblem::kMissingMember:
      return ProblemKind::missing;
    case params::ValueProblem::kUnknownChoice:
      return ProblemKind::invalid_value;
    case params::ValueProblem::kNotIntegral:
      return ProblemKind::wrong_type;
    case params::ValueProblem::kOutOfRange:
      return ProblemKind::out_of_range;
    case params::ValueProblem::kCapacityExceeded:
      return ProblemKind::too_large;
    case params::ValueProblem::kExclusiveMembers:
      return ProblemKind::not_allowed;
    case params::ValueProblem::kNoValueAtPath:
      return ProblemKind::missing;
  }
  return ProblemKind::invalid_value;
}

[[nodiscard]] TypedError Unresolved(const std::string &path, const ProblemKind kind) {
  link::ValidationProblemIn problem;
  problem.path = path;
  problem.problem = kind;
  link::ErrorDetailsProgramNodeIn details;
  details.problem = &problem;
  return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::captured_program_unreadable,
                            details);
}

[[nodiscard]] std::string Text(const flatbuffers::String *text) {
  return text != nullptr ? text->str() : std::string();
}

/// The declared type of a source (the vectors' `declared_type`): its Program
/// parameter, key or key field.
[[nodiscard]] std::optional<link::ProgramValueType> DeclaredType(const link::ProgramDocument &program,
                                                                 const SourceKind kind, const std::string &reference,
                                                                 const std::string &field) {
  if (kind == SourceKind::kProgramParameter) {
    if (const auto *rows = program.parameters())
      for (const auto *row : *rows)
        if (row->parameter_id()->string_view() == reference)
          return row->type();
    return std::nullopt;
  }
  if (kind == SourceKind::kExpression || program.blackboard() == nullptr)
    return std::nullopt;
  for (const auto *key : *program.blackboard()->keys()) {
    if (key->key()->string_view() != reference)
      continue;
    if (kind == SourceKind::kBlackboardKey)
      return key->type();
    if (const auto *fields = key->fields())
      for (const auto *row : *fields)
        if (row->field()->string_view() == field)
          return row->type();
  }
  return std::nullopt;
}

}  // namespace

/// executable_node_resolver.py `_derived_active_tcp_key`: a motion,
/// planning or Set TCP node whose TCP selector is `current` (the default of
/// an absent `tcp_endpoint`) reads its target's Active TCP key.
[[nodiscard]] std::optional<std::string> DerivedActiveTcpKey(const params::Parameters &parameters) {
  return std::visit(
      [](const auto &p) -> std::optional<std::string> {
        const auto key = [](const std::optional<params::TcpSelector> &selector,
                            const std::optional<params::TargetReference> &target) -> std::optional<std::string> {
          if (selector.has_value() && !std::holds_alternative<params::CurrentTcp>(selector->value))
            return std::nullopt;
          if (!target.has_value() || target->component_id.empty() || target->command_target_id.empty())
            return std::nullopt;
          return ActiveTcpKey(target->component_id, target->command_target_id);
        };
        using T = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<T, params::MotionSetTcpParameters>) {
          if (!p.tcp.has_value())
            return std::nullopt;  // `tcp` absent: no selector (the runner's `{}`)
          return key(p.tcp, p.target);
        } else if constexpr (requires { p.tcp_endpoint; p.target; }) {
          return key(p.tcp_endpoint, p.target);
        } else {
          return std::nullopt;
        }
      },
      parameters);
}

std::optional<std::size_t> ParameterIndex(const link::NodeParameters kind, const std::string_view id) {
  const auto declared = params::ParametersOf(kind);
  for (std::size_t i = 0U; i < declared.size(); ++i)
    if (declared[i].id == id)
      return i;
  return std::nullopt;
}

std::optional<params::ParameterPath> CompileValuePath(const link::NodeParameters kind,
                                                      const deployment::ValuePath &segments) {
  std::vector<params::PathSegment> steps;
  steps.reserve(segments.size());
  for (const auto &segment : segments)
    std::visit([&steps](const auto &part) { steps.emplace_back(part); }, segment);
  auto compiled = params::CompilePath(kind, steps);
  if (std::holds_alternative<params::PathProblem>(compiled))
    return std::nullopt;
  return std::get<params::ParameterPath>(std::move(compiled));
}

std::optional<SetProblem> SetParameterValue(const CatalogParameterRules &rules, params::Parameters &parameters,
                                            const params::ParameterPath &path, const std::size_t parameter,
                                            const deployment::ValuePath &segments, const CanonicalValue &value,
                                            const std::optional<link::ProgramValueType> value_type) {
  const auto problem = params::Set(parameters, path, value, value_type);
  if (!problem.has_value())
    return std::nullopt;
  SetProblem out{problem->code, std::nullopt};
  if (problem->code == params::ValueProblem::kNoValueAtPath)
    return out;
  // B2 (HANDBACK-050-s0d): the runner's message for a value of the wrong
  // shape, from the parameter's schema (failure path only).
  const NodeKindRules *kind = rules.Kind(path.kind);
  const std::optional<CanonicalValue> root = params::MemberValue(parameters, parameter);
  const auto spliced = Spliced(root.value_or(CanonicalValue()), segments, 1U, value);
  if (kind != nullptr && spliced.has_value() && !kind->schemas[parameter].is_null())
    out.schema = rules.CheckValue(kind->schemas[parameter], *spliced,
                                  std::string(params::ParametersOf(path.kind)[parameter].id));
  return out;
}

std::string_view ValueProblemText(const params::ValueProblem problem) noexcept { return ProblemText(problem); }

std::string_view SourceKindName(const SourceKind kind) noexcept {
  switch (kind) {
    case SourceKind::kProgramParameter:
      return "program_parameter";
    case SourceKind::kBlackboardKey:
      return "blackboard_key";
    case SourceKind::kBlackboardField:
      return "blackboard_field";
    case SourceKind::kExpression:
      return "expression";
  }
  return "";
}

std::variant<AttemptInputRequest, TypedError> CaptureAttemptInputs(const link::ProgramNode &node,
                                                                   const link::ProgramDocument &program) {
  AttemptInputRequest request;
  request.kind = node.parameters_type();
  request.node_instance_id = Text(node.instance_id());
  request.parameters = params::FromTable(request.kind, node.parameters());
  // OD-499 (60) P8 (C7): the reader's exclusive member groups (catalog
  // `mutually_exclusive` / `exactly_one`) hold for the L2 literals too; a
  // node that breaks one is not captured (it would send one member and drop
  // the other).
  if (const auto problem = params::CheckGroups(request.parameters))
    return Unresolved(request.node_instance_id + ".parameters", ProblemKindOf(problem->code));
  if (const auto *sources = node.value_sources()) {
    request.value_sources.reserve(sources->size());
    for (const auto *entry : *sources) {
      SourcedParameter sourced;
      sourced.path = Text(entry->path());
      const std::string where = request.node_instance_id + ".value_sources." + sourced.path;
      deployment::ValuePath segments;
      try {
        segments = deployment::parse_value_path(sourced.path);
      } catch (const deployment::ValuePathError &error) {
        return Unresolved(where, ProblemKind::invalid_value);
      }
      auto compiled = CompileValuePath(request.kind, segments);
      if (!compiled.has_value())
        return Unresolved(where, ProblemKind::unknown_reference);
      sourced.target = std::move(*compiled);
      sourced.parameter = *ParameterIndex(request.kind, std::get<std::string>(segments.front()));
      switch (entry->source_type()) {
        case link::ValueSource::program_parameter:
          sourced.kind = SourceKind::kProgramParameter;
          sourced.reference = Text(entry->source_as_program_parameter()->reference());
          break;
        case link::ValueSource::blackboard_key:
          sourced.kind = SourceKind::kBlackboardKey;
          sourced.reference = Text(entry->source_as_blackboard_key()->reference());
          break;
        case link::ValueSource::blackboard_field:
          sourced.kind = SourceKind::kBlackboardField;
          sourced.reference = Text(entry->source_as_blackboard_field()->reference());
          sourced.field = Text(entry->source_as_blackboard_field()->field());
          break;
        case link::ValueSource::expression:
          sourced.kind = SourceKind::kExpression;
          sourced.reference = Text(entry->source_as_expression()->expression());
          break;
        default:
          return Unresolved(where, ProblemKind::unsupported);
      }
      sourced.value_type = DeclaredType(program, sourced.kind, sourced.reference, sourced.field);
      request.value_sources.push_back(std::move(sourced));
    }
  }
  request.derived_active_tcp_key = DerivedActiveTcpKey(request.parameters);
  return request;
}

std::variant<AttemptInputs, NodeFailure> ResolveAttemptInputs(const ValueStore &store,
                                                              const CatalogParameterRules &rules,
                                                              const AttemptInputRequest &request,
                                                              const KeyValues *overlay) {
  const ProgramValues &program = store.program();
  const NodeKindRules *kind_rules = rules.Kind(request.kind);
  if (kind_rules == nullptr)
    return Invalid(ProblemKind::unknown_reference, request.node_instance_id, "parameter");
  const auto declared = params::ParametersOf(request.kind);

  std::map<std::string, const expr::CheckedExpression *> expressions;
  std::map<std::string, Origin> origins;
  std::map<std::string, std::vector<Reader>> key_readers;
  std::set<std::string, std::less<>> blackboard_keys;
  std::set<std::string, std::less<>> expression_keys;

  // Keys and origins are collected in path order (`sorted(value_sources)`);
  // the values are applied in authored order below.
  std::vector<const SourcedParameter *> sorted;
  sorted.reserve(request.value_sources.size());
  for (const auto &source : request.value_sources)
    sorted.push_back(&source);
  std::sort(sorted.begin(), sorted.end(),
            [](const SourcedParameter *a, const SourcedParameter *b) { return a->path < b->path; });
  for (const SourcedParameter *pointer : sorted) {
    const SourcedParameter &source = *pointer;
    const std::string kind(SourceKindName(source.kind));
    if (source.kind == SourceKind::kExpression) {
      const auto *checked = program.ValueSource(request.node_instance_id, source.path);
      if (checked == nullptr)
        return Invalid(ProblemKind::unknown_reference, source.path, "expression");
      expressions[source.path] = checked;
      const std::string text(checked->text());
      origins[source.path] = Origin{"expression", text};
      for (const auto &key : ProgramValues::KeyReferences(*checked)) {
        expression_keys.insert(key);
        key_readers[key].emplace_back(source.path, "expression", text);
      }
      continue;
    }
    if (source.reference.empty())
      return Invalid(ProblemKind::empty, source.path, kind);
    origins[source.path] = source.kind == SourceKind::kBlackboardField
                               ? Origin{kind, source.reference + "." + source.field}
                               : Origin{kind, source.reference};
    if (source.kind != SourceKind::kProgramParameter) {
      blackboard_keys.insert(source.reference);
      key_readers[source.reference].emplace_back(source.path, origins[source.path].first,
                                                 origins[source.path].second);
    }
  }
  // The keys the node reads by its key parameters, as authored (before the
  // sources).
  std::vector<std::pair<std::size_t, const std::string *>> read_keys;
  read_keys.reserve(kind_rules->read_parameters.size());
  // P3 (OD-499 (60)): a key only `missing_key: wait` rows read may be empty
  // at entry (the node waits for it, node_catalog.yaml logic.wait_for_value).
  std::set<std::string, std::less<>> waiting_keys;
  for (const std::size_t parameter : kind_rules->read_parameters) {
    const std::string id(declared[parameter].id);
    if (!params::Present(request.parameters, parameter))
      return Missing(id, "parameter");
    const std::string *key = params::MemberText(request.parameters, parameter);
    if (key == nullptr || key->empty())
      return Invalid(ProblemKind::invalid_identifier, id, "parameter");
    if (std::find(kind_rules->waiting_read_parameters.begin(), kind_rules->waiting_read_parameters.end(),
                  parameter) != kind_rules->waiting_read_parameters.end())
      waiting_keys.insert(*key);
    else
      blackboard_keys.insert(*key);
    key_readers[*key].emplace_back(id, "blackboard_key", *key);
    read_keys.emplace_back(parameter, key);
  }

  // A collision rule may name its Scene object by a key, read with the
  // node's other inputs.
  struct RuleObject {
    std::size_t row;
    std::size_t side;  // 0: a, 1: b
    std::size_t selection;
    std::string key;
    std::optional<std::string> field;
  };
  std::vector<RuleObject> rule_objects;
  std::optional<NodeFailure> rule_failure;
  std::visit(
      [&](const auto &p) {
        if constexpr (requires { p.collision_rules; }) {
          if (!p.collision_rules.has_value())
            return;
          const auto &rows = *p.collision_rules;
          for (std::size_t row = 0U; row < rows.size() && !rule_failure.has_value(); ++row)
            for (std::size_t side = 0U; side < 2U && !rule_failure.has_value(); ++side) {
              const auto &selections = side == 0U ? rows[row].a : rows[row].b;
              if (!selections.has_value())
                continue;
              for (std::size_t i = 0U; i < selections->size(); ++i) {
                const auto *object =
                    std::get_if<params::CollisionRuleSelectionParameterSceneObject>(&(*selections)[i].value);
                if (object == nullptr || !object->blackboard_key.has_value())
                  continue;
                const std::string path = "collision_rules[" + std::to_string(row) + "]." + (side == 0U ? "a" : "b") +
                                         "[" + std::to_string(i) + "].blackboard_key";
                if (object->blackboard_key->empty()) {
                  rule_failure = Invalid(ProblemKind::invalid_identifier, path, "parameter");
                  return;
                }
                rule_objects.push_back(RuleObject{row, side, i, *object->blackboard_key, object->field});
                blackboard_keys.insert(*object->blackboard_key);
                key_readers[*object->blackboard_key].emplace_back(path, "blackboard_key", *object->blackboard_key);
              }
            }
        }
      },
      request.parameters);
  if (rule_failure.has_value())
    return std::move(*rule_failure);

  // Motion reference kinds and identifiers are literal. A runtime-object
  // reference names the key, whose value belongs to this attempt's snapshot.
  std::map<std::string, std::string, std::less<>> runtime_object_keys;
  const auto collect_runtime_object = [&](const auto &reference, const std::string_view path) {
    if (reference) {
      if (const auto *object = std::get_if<params::RuntimeObjectReference>(&reference->value))
        runtime_object_keys.try_emplace(object->runtime_object_id, path);
    }
  };
  std::visit(
      [&](const auto &p) {
        if constexpr (requires { p.target_reference; })
          collect_runtime_object(p.target_reference, "target_reference.runtime_object_id");
        if constexpr (requires { p.offset_reference; })
          collect_runtime_object(p.offset_reference, "offset_reference.runtime_object_id");
      }, request.parameters);
  for (const auto &[key, path] : runtime_object_keys) {
    const auto *declaration = program.Find(key);
    if (declaration == nullptr)
      return Invalid(ProblemKind::unknown_reference, path, "blackboard_key", key);
    if (declaration->type != "scene_resource")
      return Invalid(ProblemKind::wrong_type, path, "blackboard_key", key);
    blackboard_keys.insert(key);
    key_readers[key].emplace_back(path, "blackboard_key", key);
  }

  // The active TCP's key is fixed by the bound target role.
  if (request.derived_active_tcp_key.has_value()) {
    if (!IsActiveTcpKey(*request.derived_active_tcp_key))
      return Invalid(ProblemKind::invalid_identifier, std::nullopt, "blackboard_key",
                     *request.derived_active_tcp_key);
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
  all_keys.insert(waiting_keys.begin(), waiting_keys.end());
  for (const auto &key : all_keys) {
    if (const auto failure = store.CheckReadable(key)) {
      const auto [path, kind, reference] = key_reader(key);
      return Invalid(ReadProblemKind(failure->problem), path, kind, reference);
    }
  }
  // One snapshot serves every source, expression and read: a key an
  // expression reads may be empty (the expression then fails naming it); a
  // key bound or read directly must have a value.
  std::set<std::string, std::less<>> optional;
  for (const auto &key : expression_keys)
    if (blackboard_keys.count(key) == 0U)
      optional.insert(key);
  for (const auto &key : waiting_keys)
    if (blackboard_keys.count(key) == 0U)
      optional.insert(key);
  auto taken = store.Snapshot(blackboard_keys, optional);
  if (auto *failure = std::get_if<ReadFailure>(&taken)) {
    if (failure->problem == ReadProblem::kExpression && failure->expression.has_value()) {
      const Reader reader = failure->expression->computed_key.has_value()
                                ? key_reader(*failure->expression->computed_key)
                                : Reader{std::nullopt, "blackboard_key", std::nullopt};
      return ExpressionInputFailure(*failure->expression, std::get<0>(reader), std::get<1>(reader),
                                    std::get<2>(reader));
    }
    const auto [path, kind, reference] = key_reader(failure->key);
    return Missing(path, kind, reference);
  }
  ValueSnapshot &taken_snapshot = std::get<ValueSnapshot>(taken);
  if (overlay != nullptr)
    for (const auto &[key, value] : *overlay)
      if (const auto found = taken_snapshot.values.find(key); found != taken_snapshot.values.end())
        found->second = value;
  const ValueSnapshot &snapshot = taken_snapshot;

  AttemptInputs inputs;
  inputs.parameters = request.parameters;
  for (const auto &[key, path] : runtime_object_keys) {
    const auto &resource = snapshot.values.at(key);
    if (!resource.is_string() || resource.as_string().empty())
      return Invalid(ProblemKind::invalid_identifier, path, "blackboard_key", key);
    inputs.blackboard.emplace(key, resource);
  }
  for (const auto &object : rule_objects) {
    const CanonicalValue *named = &snapshot.values.at(object.key);
    if (object.field.has_value())
      named = named->is_object() ? named->find_object_member(*object.field) : nullptr;
    if (named == nullptr || !named->is_string() || named->as_string().empty()) {
      const std::string path = "collision_rules[" + std::to_string(object.row) + "]." + (object.side == 0U ? "a" : "b") +
                               "[" + std::to_string(object.selection) + "].blackboard_key";
      return Invalid(ProblemKind::unknown_reference, path, "blackboard_key", object.key);
    }
    std::visit(
        [&](auto &p) {
          if constexpr (requires { p.collision_rules; }) {
            auto &rule = (*p.collision_rules)[object.row];
            auto &selection = (*(object.side == 0U ? rule.a : rule.b))[object.selection];
            selection.value = params::CollisionRuleSelectionParameterSceneObject{named->as_string(), std::nullopt,
                                                                                std::nullopt};
          }
        },
        inputs.parameters);
  }

  std::vector<std::size_t> sourced_parameters;
  // The parameters a key's value or an expression fills: runtime values
  // (OD-650 (1)); a literal or a Program parameter is authored.
  std::set<std::size_t> runtime_parameters;
  for (const auto &source : request.value_sources) {
    CanonicalValue value;
    std::optional<link::ProgramValueType> value_type = source.value_type;
    const Origin &origin = origins[source.path];
    if (const auto expression = expressions.find(source.path); expression != expressions.end()) {
      auto evaluated = program.Evaluate(*expression->second, snapshot.values);
      if (auto *failure = std::get_if<ExpressionFailure>(&evaluated)) {
        const std::string text(expression->second->text());
        return ExpressionInputFailure(WithDependency(std::move(*failure), snapshot.failures),
                                      source.path, "expression", text);
      }
      value = std::get<CanonicalValue>(std::move(evaluated));
      value_type = ValueTypeOf(expression->second->result_kind());
    } else if (source.kind == SourceKind::kProgramParameter) {
      const auto found = program.parameters().find(source.reference);
      if (found == program.parameters().end())
        return Missing(source.path, origin.first, source.reference);
      value = found->second;
    } else {
      value = snapshot.values.at(source.reference);
      if (source.kind == SourceKind::kBlackboardField) {
        if (source.field.empty() || !value.is_object())
          return Invalid(ProblemKind::unknown_member, source.path, origin.first, origin.second);
        const auto *field = value.find_object_member(source.field);
        if (field == nullptr)
          return Missing(source.path, origin.first, origin.second);
        value = CanonicalValue(*field);  // copied first: the field is part of `value`
      }
    }
    if (const auto problem = SetParameterValue(rules, inputs.parameters, source.target, source.parameter,
                                               deployment::parse_value_path(source.path), value, value_type)) {
      if (problem->schema.has_value())
        return InputFailure(problem->schema->problem, false, problem->schema->path, origin.first, origin.second,
                            problem->schema->frame.has_value() ? &*problem->schema->frame : nullptr);
      if (problem->code == params::ValueProblem::kNoValueAtPath)
        return Invalid(ProblemKind::missing, source.path, origin.first, origin.second);
      return Invalid(ProblemKindOf(problem->code), source.path, origin.first, origin.second);
    }
    if (std::find(sourced_parameters.begin(), sourced_parameters.end(), source.parameter) == sourced_parameters.end())
      sourced_parameters.push_back(source.parameter);
    if (source.kind != SourceKind::kProgramParameter)
      runtime_parameters.insert(source.parameter);
  }

  // The source of the value at a parameter path.
  const auto origin_of = [&](const std::string &path) -> Origin {
    const std::string *covering = nullptr;
    for (const auto &source : request.value_sources)
      if ((path == source.path || StartsWithPath(path, source.path)) &&
          (covering == nullptr || source.path.size() > covering->size()))
        covering = &source.path;
    if (covering != nullptr)
      return origins[*covering];
    for (const SourcedParameter *source : sorted)
      if (StartsWithPath(source->path, path))
        return origins[source->path];  // The first beneath, in path order.
    return Origin{"parameter", std::nullopt};
  };

  // OD-493: only sourced values are checked at run time, each sourced
  // parameter and a key-typed one whose key parameter is sourced, in
  // parameter id order (the runner checked the resolved object in key order).
  std::vector<std::size_t> checked = sourced_parameters;
  for (std::size_t i = 0U; i < declared.size(); ++i)
    if (const auto &from_key = kind_rules->type_from_key[i];
        from_key.has_value() &&
        std::find(sourced_parameters.begin(), sourced_parameters.end(), *from_key) != sourced_parameters.end() &&
        std::find(checked.begin(), checked.end(), i) == checked.end())
      checked.push_back(i);
  std::sort(checked.begin(), checked.end(),
            [&declared](const std::size_t a, const std::size_t b) { return declared[a].id < declared[b].id; });
  for (const std::size_t parameter : checked)
    if (auto problem = rules.CheckParameter(inputs.parameters, parameter, store,
                                            runtime_parameters.contains(parameter) ? ValueProvenance::kRuntime
                                                                                   : ValueProvenance::kAuthored)) {
      const auto [kind, reference] = origin_of(problem->path);
      // details.update(frame_error.details): the frame's members beside the
      // input's (no name in common).
      return InputFailure(problem->problem, false, problem->path, kind, reference,
                          problem->frame.has_value() ? &*problem->frame : nullptr);
    }

  // A sourced speed scale may not exceed the Program parameter of the same
  // name: refused, never clamped.
  for (const auto ceiling_name : kMotionCeilings) {
    const std::string id(ceiling_name);
    if (std::none_of(request.value_sources.begin(), request.value_sources.end(),
                     [&id](const SourcedParameter &source) { return source.path == id; }))
      continue;
    const auto ceiling = program.parameters().find(id);
    const auto index = ParameterIndex(request.kind, id);
    const std::optional<CanonicalValue> value =
        index.has_value() ? params::MemberValue(inputs.parameters, *index) : std::nullopt;
    if (ceiling == program.parameters().end() || !ceiling->second.is_number() || !value.has_value() ||
        !value->is_number())
      continue;
    if (value->as_number() > ceiling->second.as_number()) {
      const auto [kind, reference] = origin_of(id);
      return LimitFailure(value->as_number(), ceiling->second.as_number(), id, kind, reference);
    }
  }
  for (const auto &[parameter, key] : read_keys)
    if (const auto value = snapshot.values.find(*key); value != snapshot.values.end())
      inputs.blackboard.emplace(std::string(declared[parameter].id), value->second);  // P3: a waited key may be empty
  if (request.derived_active_tcp_key.has_value()) {
    const CanonicalValue &active = snapshot.values.at(*request.derived_active_tcp_key);
    inputs.blackboard.emplace(*request.derived_active_tcp_key, active);
    inputs.blackboard.emplace("active_tcp", active);
  }
  inputs.origins = std::move(origins);
  return inputs;
}

// ---------------------------------------------------------------------------
// StoreParameterResolver.
// ---------------------------------------------------------------------------

StoreParameterResolver::StoreParameterResolver(const ValueStore &store, const CatalogParameterRules &rules,
                                               std::map<std::string, AttemptInputRequest> composites)
    : store_(store), rules_(rules), composites_(std::move(composites)) {}

std::variant<ResolvedParameter, NodeFailure> StoreParameterResolver::Resolve(const NodeSpec &node,
                                                                            const std::string_view parameter) {
  const auto found = composites_.find(node.node_instance_id);
  if (found == composites_.end())
    return Missing(std::string(parameter), "parameter");
  auto resolved = ResolveAttemptInputs(store_, rules_, found->second);
  if (auto *failure = std::get_if<NodeFailure>(&resolved))
    return std::move(*failure);
  auto &inputs = std::get<AttemptInputs>(resolved);
  const auto index = ParameterIndex(found->second.kind, parameter);
  std::optional<CanonicalValue> value =
      index.has_value() ? params::MemberValue(inputs.parameters, *index) : std::nullopt;
  if (!value.has_value())
    return Missing(std::string(parameter), "parameter");
  ResolvedParameter result{std::move(*value), "parameter", std::nullopt};
  const auto origin = inputs.origins.find(std::string(parameter));
  if (origin != inputs.origins.end()) {
    result.source_kind = origin->second.first;
    result.source_reference = origin->second.second;
  }
  return result;
}

}  // namespace manyforge::program_engine
