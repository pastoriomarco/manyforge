#include "manyforge_program_engine/run_starter.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/pose_math.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/tree.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/program_value_path.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <regex>
#include <set>
#include <tuple>
#include <type_traits>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace sj = link::schema_json;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;
using link::NodeParameters;

// ---------------------------------------------------------------------------
// Small readers.
// ---------------------------------------------------------------------------

[[nodiscard]] const CanonicalValue *Get(const CanonicalValue &value, const std::string_view name) {
  return value.is_object() ? value.find_object_member(name) : nullptr;
}
[[nodiscard]] const CanonicalValue *Get(const CanonicalValue *value, const std::string_view name) {
  return value != nullptr ? Get(*value, name) : nullptr;
}
[[nodiscard]] const CanonicalValue *Get(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return &value;
  return nullptr;
}
[[nodiscard]] std::string Text(const CanonicalValue *value) {
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}
[[nodiscard]] CanonicalValue Str(const std::string_view text) { return CanonicalValue(std::string(text)); }
[[nodiscard]] CanonicalValue Count(const std::uint64_t value) {
  return IntegerValue(static_cast<std::int64_t>(value));
}
[[nodiscard]] bool NonEmptyText(const CanonicalValue *value, const std::size_t maximum_bytes = 512U) {
  return value != nullptr && value->is_string() && !value->as_string().empty() &&
         value->as_string().size() <= maximum_bytes;
}
[[nodiscard]] bool NonEmptyText(const std::string_view text, const std::size_t maximum_bytes = 512U) {
  return !text.empty() && text.size() <= maximum_bytes;
}
[[nodiscard]] bool Same(const CanonicalValue &left, const CanonicalValue &right) {
  return content_identity::canonical_json(left) == content_identity::canonical_json(right);
}
/// Python's `repr` of a plain identifier string.
[[nodiscard]] std::string Repr(const std::string_view text) { return "'" + std::string(text) + "'"; }
[[nodiscard]] std::string ReprPair(const std::string_view a, const std::string_view b) {
  return "(" + Repr(a) + ", " + Repr(b) + ")";
}
/// The members' names of an object, as a set.
[[nodiscard]] std::set<std::string> Names(const CanonicalValue &value) {
  std::set<std::string> names;
  if (value.is_object())
    for (const auto &[name, member] : value.as_object()) {
      static_cast<void>(member);
      names.insert(name);
    }
  return names;
}
[[nodiscard]] bool Exactly(const CanonicalValue &value, std::set<std::string> names) {
  return value.is_object() && Names(value) == names;
}
[[nodiscard]] Array Copied(const CanonicalValue *rows) {
  return rows != nullptr && rows->is_array() ? rows->as_array() : Array{};
}

/// A typed document's text (an absent optional member reads as empty, as a
/// missing JSON member did).
[[nodiscard]] std::string_view View(const flatbuffers::String *text) noexcept {
  return text != nullptr ? text->string_view() : std::string_view();
}
[[nodiscard]] std::string Own(const flatbuffers::String *text) { return std::string(View(text)); }
/// An enum value's JSON name (flatc appends `_` to a C++ keyword: `bool_` is
/// "bool"); empty for a value outside its enum.
[[nodiscard]] std::string_view JsonName(const char *name) noexcept {
  std::string_view text(name);
  if (!text.empty() && text.back() == '_')
    text.remove_suffix(1U);
  return text;
}

/// An open document the link carries as a schema `Value` (the assistant
/// projection, a target descriptor, a Stop response): the edge where the
/// engine reads a document by that document's own rules, not the link's.
[[nodiscard]] CanonicalValue ValueOf(const link::Value *value) {
  static const int index = sj::TableIndex("Value");
  return value != nullptr ? sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(value), index)
                          : CanonicalValue();
}
/// One authored row as its JSON value, for the members the value store keeps
/// as values (a key's `initial` and `allowed_frames`, a parameter's
/// `default`): the store's edge. Cold: once per row at a run start.
template <class Row>
[[nodiscard]] CanonicalValue RowValue(const Row *row, const std::string_view table) {
  return sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(row), sj::TableIndex(table));
}

/// `program_run_admission_failed` with the site's reason and no finding of
/// this runner's own to name.
[[nodiscard]] TypedError Admission(const ErrorReason reason) {
  return TypedError::Make(codes::kProgramRunAdmissionFailed, reason);
}
/// The same with this runner's finding on the value it refused (OD-516 (3.1)).
[[nodiscard]] TypedError AdmissionProblem(const ErrorReason reason, const link::ValidationProblemIn &problem) {
  link::ErrorDetailsProgramRunIn details;
  details.problem = &problem;
  return TypedError::Encode(codes::kProgramRunAdmissionFailed, reason, details);
}
/// The same for a value of the wrong shape at `path`.
[[nodiscard]] TypedError AdmissionAt(const ErrorReason reason, const std::string_view path,
                                     const ProblemKind problem) {
  link::ValidationProblemIn finding;
  finding.path = path;
  finding.problem = problem;
  return AdmissionProblem(reason, finding);
}
/// The same for a value that must be of one JSON kind.
[[nodiscard]] TypedError AdmissionKind(const ErrorReason reason, const std::string_view path,
                                       const link::ProblemJsonKind kind) {
  link::ExpectedJsonKindIn expected{kind};
  link::ValidationProblemIn finding;
  finding.path = path;
  finding.problem = ProblemKind::wrong_type;
  finding.expected = {link::ProblemExpectedForm::json_kind, &expected};
  return AdmissionProblem(reason, finding);
}
/// The same for a value that must be one token (a version, a digest form).
[[nodiscard]] TypedError AdmissionToken(const ErrorReason reason, const std::string_view path,
                                        const ProblemKind problem, const std::string_view token) {
  link::ExpectedTokenIn expected{token};
  link::ValidationProblemIn finding;
  finding.path = path;
  finding.problem = problem;
  finding.expected = {link::ProblemExpectedForm::token, &expected};
  return AdmissionProblem(reason, finding);
}
/// The same naming the component whose dependency is not current.
[[nodiscard]] TypedError AdmissionComponent(const ErrorReason reason, const std::string_view component) {
  link::ErrorDetailsProgramRunIn details;
  details.component_id = component;
  return TypedError::Encode(codes::kProgramRunAdmissionFailed, reason, details);
}
/// The captured Program's document cannot be read (`captured_program_unreadable`).
[[nodiscard]] TypedError Unreadable(const std::string_view path, const ProblemKind problem) {
  link::ValidationProblemIn finding;
  finding.path = path;
  finding.problem = problem;
  link::ErrorDetailsProgramNodeIn details;
  details.problem = &finding;
  return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::captured_program_unreadable,
                            details);
}
/// A binding refusal (the runner's ProductionPortError): the node's typed
/// failure `owner_request_failed` with the finding on the authored field.
[[nodiscard]] NodeFailure Port(const ErrorReason reason, const std::string_view path, const ProblemKind problem) {
  link::ValidationProblemIn finding;
  finding.path = path;
  finding.problem = problem;
  link::ErrorDetailsOwnerStateIn details;
  details.problem = &finding;
  return TypedError::Encode(codes::kOwnerRequestFailed, reason, details);
}

// ---------------------------------------------------------------------------
// Node kinds and typed parameters (OD-493: by kind index and field).
// ---------------------------------------------------------------------------

[[nodiscard]] bool MotionKind(const NodeParameters kind) noexcept {
  switch (kind) {
    case NodeParameters::motion_move_to_joint_target:
    case NodeParameters::motion_move_to_pose:
    case NodeParameters::motion_follow_cartesian_path:
    case NodeParameters::motion_move_until_signal:
    case NodeParameters::motion_probe_search:
      return true;
    default:
      return false;
  }
}
[[nodiscard]] bool PlanningKind(const NodeParameters kind) noexcept {
  return kind == NodeParameters::planning_plan_pick_sequence || kind == NodeParameters::planning_plan_place_sequence;
}
/// The nodes whose `target` has an Active TCP key (`_declare_active_tcp_selector_keys`).
[[nodiscard]] bool SelectorKind(const NodeParameters kind) noexcept {
  return MotionKind(kind) || PlanningKind(kind) || kind == NodeParameters::motion_set_tcp;
}

/// The node's parameters: the build's catalog defaults, then its L2 literals.
[[nodiscard]] params::Parameters NodeParametersOf(const link::ProgramNode &node) {
  return params::FromTable(node.parameters_type(), node.parameters());
}
/// Parameter `id`'s index in its kind (params::ParametersOf), or nullopt.
[[nodiscard]] std::optional<std::size_t> ParameterIndex(const NodeParameters kind, const std::string_view id) {
  const auto parameters = params::ParametersOf(kind);
  for (std::size_t index = 0U; index < parameters.size(); ++index)
    if (parameters[index].id == id)
      return index;
  return std::nullopt;
}
/// The node's `target` (a kind that has one, authored), or null.
[[nodiscard]] const params::TargetReference *TargetOf(const params::Parameters &parameters) {
  return std::visit(
      []([[maybe_unused]] const auto &kind) -> const params::TargetReference * {
        if constexpr (requires { kind.target; }) {
          if constexpr (std::is_same_v<std::remove_cvref_t<decltype(kind.target)>,
                                       std::optional<params::TargetReference>>)
            return kind.target.has_value() ? &*kind.target : nullptr;
          else
            return nullptr;
        } else {
          return nullptr;
        }
      },
      parameters);
}
/// The node authors Mock input rows (`mock_simulation`, non-empty).
[[nodiscard]] bool AuthorsMockRows(const params::Parameters &parameters) {
  return std::visit(
      []([[maybe_unused]] const auto &kind) {
        if constexpr (requires { kind.mock_simulation; })
          return kind.mock_simulation.has_value() && !kind.mock_simulation->empty();
        else
          return false;
      },
      parameters);
}
/// The robot of an Active TCP selector node, or nullopt.
[[nodiscard]] std::optional<std::pair<std::string, std::string>> SelectorTarget(const NodeParameters kind,
                                                                                const params::Parameters &parameters) {
  if (!SelectorKind(kind))
    return std::nullopt;
  const params::TargetReference *target = TargetOf(parameters);
  if (target == nullptr || target->component_id.empty() || target->command_target_id.empty())
    return std::nullopt;
  return std::make_pair(target->component_id, target->command_target_id);
}

/// The texts of one value source (its reference, field or expression).
template <class Visit>
void SourceTexts(const link::ValueSourceEntry &entry, Visit &&visit) {
  switch (entry.source_type()) {
    case link::ValueSource::program_parameter:
      visit(View(entry.source_as_program_parameter()->reference()));
      break;
    case link::ValueSource::blackboard_key:
      visit(View(entry.source_as_blackboard_key()->reference()));
      break;
    case link::ValueSource::blackboard_field:
      visit(View(entry.source_as_blackboard_field()->reference()));
      visit(View(entry.source_as_blackboard_field()->field()));
      break;
    case link::ValueSource::expression:
      visit(View(entry.source_as_expression()->expression()));
      break;
    default:
      break;
  }
}

/// program.py `_SCHEMA_EXPRESSION_TYPES` / `DESTINATION_TYPES`.
[[nodiscard]] std::optional<expr::ValueKind> ExpressionKind(const std::string_view type) {
  if (type == "bool")
    return expr::ValueKind::kBool;
  if (type == "int" || type == "int64")
    return expr::ValueKind::kInt64;
  if (type == "float" || type == "float64")
    return expr::ValueKind::kFloat64;
  if (type == "string")
    return expr::ValueKind::kString;
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// The Program's values (program.py `program_value_declarations`).
// ---------------------------------------------------------------------------

[[nodiscard]] std::optional<KeyAccess> AccessOf(const std::string_view text) {
  if (text == "read")
    return KeyAccess::kRead;
  if (text == "write")
    return KeyAccess::kWrite;
  if (text == "read_write")
    return KeyAccess::kReadWrite;
  return std::nullopt;
}

/// `_interrupt_state_references` of one text: an exact
/// `interrupt_state.<id>`, or `key.interrupt_state.<id>` inside a formula.
void InterruptStateReferences(const std::string_view view, std::set<std::string> &found) {
  static const std::regex kReference(
      R"((^|[^A-Za-z0-9_.])key\.interrupt_state\.([a-z][a-z0-9_]*(?:\.[a-z][a-z0-9_]*)*))");
  static const std::regex kIdentifier(R"(^[a-z][a-z0-9_.-]*$)");
  const std::string text(view);
  const std::string prefix = std::string(kInterruptStateNamespace) + ".";
  if (text.compare(0U, prefix.size(), prefix) == 0) {
    const std::string rule = text.substr(prefix.size());
    if (std::regex_match(rule, kIdentifier))
      found.insert(rule);
    return;
  }
  for (auto it = std::sregex_iterator(text.begin(), text.end(), kReference); it != std::sregex_iterator(); ++it) {
    std::string rule = (*it)[2].str();
    const auto end = static_cast<std::size_t>(it->position(0) + it->length(0));
    // `key.interrupt_state.a.size()`: the last segment is a call.
    if (end < text.size() && text[end] == '(' && rule.find('.') != std::string::npos)
      rule = rule.substr(0U, rule.rfind('.'));
    found.insert(rule);
  }
}
/// The same over every text of a value (a node's parameters, written once
/// by the generated writer at the run start: a catalog-generic rule).
void InterruptStateReferences(const CanonicalValue &value, std::set<std::string> &found) {
  std::vector<const CanonicalValue *> pending{&value};
  while (!pending.empty()) {
    const CanonicalValue *item = pending.back();
    pending.pop_back();
    if (item->is_object()) {
      for (const auto &[name, member] : item->as_object()) {
        static_cast<void>(name);
        pending.push_back(&member);
      }
    } else if (item->is_array()) {
      for (const auto &member : item->as_array())
        pending.push_back(&member);
    } else if (item->is_string()) {
      InterruptStateReferences(item->as_string(), found);
    }
  }
}

[[nodiscard]] KeyDeclaration SystemKey(std::string key, std::string type, std::optional<CanonicalValue> initial) {
  KeyDeclaration declaration;
  declaration.key = std::move(key);
  declaration.type = std::move(type);
  declaration.access = KeyAccess::kRead;
  declaration.persistence = KeyPersistence::kRun;
  declaration.initial = std::move(initial);
  return declaration;
}

/// The destination type of one value-source expression
/// (`_value_source_destination`, `_expression_destination`), from the
/// build's catalog schema of the parameter the path starts at.
[[nodiscard]] std::variant<expr::ValueKind, TypedError> ExpressionDestination(
    const CatalogParameterRules &rules, const link::ProgramNode &node, const params::Parameters &parameters,
    const std::string &path, const std::map<std::string, KeyDeclaration, std::less<>> &keys) {
  const std::string where = Own(node.instance_id()) + ".value_sources." + path;
  deployment::ValuePath segments;
  try {
    segments = deployment::parse_value_path(path);
  } catch (const deployment::ValuePathError &) {
    return Unreadable(where, ProblemKind::syntax);
  }
  if (segments.empty() || !std::holds_alternative<std::string>(segments.front()))
    return Unreadable(where, ProblemKind::unknown_reference);
  const NodeParameters kind = node.parameters_type();
  const NodeKindRules *entry = rules.Kind(kind);
  const auto parameter = ParameterIndex(kind, std::get<std::string>(segments.front()));
  if (entry == nullptr || !parameter.has_value() || *parameter >= entry->schemas.size())
    return Unreadable(where, ProblemKind::unknown_reference);
  const CanonicalValue *schema = entry->schemas[*parameter].is_null() ? nullptr : &entry->schemas[*parameter];
  if (*parameter < entry->type_from_key.size() && entry->type_from_key[*parameter].has_value()) {
    const std::string *named = params::MemberText(parameters, *entry->type_from_key[*parameter]);
    const auto found = keys.find(named != nullptr ? std::string_view(*named) : std::string_view());
    if (found == keys.end())
      return Unreadable(where, ProblemKind::unknown_reference);
    if (segments.size() == 1U) {
      const auto value_kind = ExpressionKind(found->second.type);
      if (!value_kind.has_value())
        return Unreadable(where, ProblemKind::unsupported);
      return *value_kind;
    }
    schema = rules.Type("stored_pose");
  }
  const auto resolve = [&rules](const CanonicalValue *value) {
    return value != nullptr ? rules.Resolve(*value) : nullptr;
  };
  for (std::size_t index = 1U; index < segments.size(); ++index) {
    const CanonicalValue *concrete = resolve(schema);
    if (std::holds_alternative<std::size_t>(segments[index])) {
      schema = Get(concrete, "items");
    } else {
      const std::string &name = std::get<std::string>(segments[index]);
      const CanonicalValue *child = Get(Get(concrete, "properties"), name);
      if (child == nullptr) {
        const CanonicalValue *extra = Get(concrete, "additional_properties");
        child = extra != nullptr && extra->is_object() ? extra : nullptr;
      }
      schema = child;
    }
    if (schema == nullptr)
      return Unreadable(where, ProblemKind::unknown_reference);
  }
  const CanonicalValue *concrete = resolve(schema);
  const auto value_kind =
      Get(concrete, "semantic_type") != nullptr ? std::nullopt : ExpressionKind(Text(Get(concrete, "type")));
  if (!value_kind.has_value())
    return Unreadable(where, ProblemKind::unsupported);
  return *value_kind;
}

// ---------------------------------------------------------------------------
// The tree (tree.hpp).
// ---------------------------------------------------------------------------

[[nodiscard]] std::optional<NodeKind> CompositeKind(const NodeParameters kind) noexcept {
  switch (kind) {
    case NodeParameters::sequence:
      return NodeKind::kSequence;
    case NodeParameters::fallback:
      return NodeKind::kFallback;
    case NodeParameters::parallel:
      return NodeKind::kParallel;
    case NodeParameters::inverter:
      return NodeKind::kInverter;
    case NodeParameters::repeat:
      return NodeKind::kRepeat;
    case NodeParameters::retry:
      return NodeKind::kRetry;
    default:
      return std::nullopt;
  }
}

/// The NodeSpec tree of the captured Program, the leaves' captures and the
/// composites resolved per attempt.
struct TreeParts {
  NodeSpec root;
  std::map<std::string, LeafCapture, std::less<>> leaves;
  std::map<std::string, AttemptInputRequest> composites;
};

/// Each node's attempt request (CaptureAttemptInputs, once per node at the
/// run start), by instance id.
using NodeInputs = std::map<std::string, AttemptInputRequest, std::less<>>;

[[nodiscard]] std::optional<TypedError> BuildSpec(const link::ProgramNode &node, const CapturedProgram &program,
                                                  const NodeInputs &inputs, TreeParts &parts, NodeSpec &spec) {
  spec.node_instance_id = Own(node.instance_id());
  spec.node_id = Own(node.node_id());
  const CapturedNode *captured = program.Node(spec.node_instance_id);
  const auto input = inputs.find(spec.node_instance_id);
  if (captured == nullptr || input == inputs.end())
    return Unreadable(std::string("program.nodes[") + spec.node_instance_id + "]", ProblemKind::missing);
  const AttemptInputRequest &request = input->second;
  if (const auto composite = CompositeKind(node.parameters_type()); composite.has_value() && !captured->leaf) {
    spec.kind = *composite;
    const std::string_view name = CompositeParameter(spec.kind);
    if (const auto parameter = !name.empty() ? ParameterIndex(request.kind, name) : std::nullopt) {
      const bool sourced = std::any_of(request.value_sources.begin(), request.value_sources.end(),
                                       [&](const SourcedParameter &source) { return source.parameter == *parameter; });
      if (sourced)
        parts.composites.emplace(spec.node_instance_id, request);
      else  // the authored value, else the build's catalog default (D3)
        spec.fixed_parameter = params::MemberValue(request.parameters, *parameter);
    }
  } else {
    spec.kind = NodeKind::kLeaf;
    LeafCapture capture;
    capture.inputs = request;
    capture.hold_scope = captured->hold_scope;
    capture.holds_failure = captured->recovery_policy == RecoveryPolicy::kPauseForOperator;
    parts.leaves.emplace(spec.node_instance_id, std::move(capture));
  }
  for (const link::ProgramNode *child : *node.children()) {
    spec.children.emplace_back();
    if (auto refused = BuildSpec(*child, program, inputs, parts, spec.children.back()))
      return refused;
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// The assistant bind (assistant_program_port.py).
// ---------------------------------------------------------------------------

[[nodiscard]] bool Sha256(const CanonicalValue *value) {
  return value != nullptr && value->is_string() && content_identity::is_sha256_digest(value->as_string());
}

struct AssistantContract {
  std::map<std::string, CanonicalValue, std::less<>> endpoints;
  std::map<std::string, CanonicalValue, std::less<>> templates;
};

/// `_parse_assistant`.
[[nodiscard]] std::variant<AssistantContract, TypedError> ParseAssistant(const CanonicalValue &root) {
  if (!Exactly(root, {"ai_models", "api_version", "projection_digest", "audit_policy", "model_endpoint_aliases",
                      "modes", "prompt_templates", "instruments"}))
    return AdmissionAt(ErrorReason::assistant_projection_invalid, "assistant_projection",
                       ProblemKind::unknown_member);
  if (Text(Get(root, "api_version")) != "manyforge.retained_assistant.v3")
    return AdmissionToken(ErrorReason::assistant_projection_invalid, "assistant_projection.api_version",
                          ProblemKind::version_unsupported, "manyforge.retained_assistant.v3");
  if (!Sha256(Get(root, "projection_digest")))
    return AdmissionToken(ErrorReason::assistant_projection_invalid, "assistant_projection.projection_digest",
                          ProblemKind::invalid_identifier, "sha256");
  const CanonicalValue &audit = *Get(root, "audit_policy");
  if (!audit.is_object())
    return AdmissionKind(ErrorReason::assistant_projection_invalid, "assistant_projection.audit_policy",
                         link::ProblemJsonKind::object);
  if (!Exactly(audit, {"redact_argument_values", "store_full_prompts", "store_full_responses"}))
    return AdmissionAt(ErrorReason::assistant_projection_invalid, "assistant_projection.audit_policy",
                       ProblemKind::unknown_member);
  for (const auto &[name, value] : audit.as_object()) {
    static_cast<void>(name);
    if (!value.is_bool())
      return AdmissionKind(ErrorReason::assistant_projection_invalid,
                           std::string("assistant_projection.audit_policy.") + name, link::ProblemJsonKind::boolean);
  }
  const CanonicalValue &models = *Get(root, "ai_models");
  if (!models.is_array())
    return AdmissionKind(ErrorReason::assistant_projection_invalid, "assistant_projection.ai_models",
                         link::ProblemJsonKind::array);
  std::size_t index = 0U;
  for (const auto &row : models.as_array()) {
    const std::string at = "assistant_projection.ai_models[" + std::to_string(index++) + "]";
    if (!row.is_object())
      return AdmissionKind(ErrorReason::assistant_projection_invalid, at, link::ProblemJsonKind::object);
    if (!Exactly(row, {"api_key_env", "base_url", "controllable_component_id", "model"}))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at, ProblemKind::unknown_member);
    for (const char *name : {"base_url", "controllable_component_id", "model"})
      if (!NonEmptyText(Get(row, name), 4096U))
        return AdmissionAt(ErrorReason::assistant_projection_invalid,
                           std::string("assistant_projection.ai_models.") + name, ProblemKind::invalid_value);
    if (const CanonicalValue *env = Get(row, "api_key_env"); !env->is_null() && !NonEmptyText(env, 128U))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, "assistant_projection.ai_models.api_key_env",
                         ProblemKind::invalid_value);
  }
  AssistantContract contract;
  const CanonicalValue &endpoints = *Get(root, "model_endpoint_aliases");
  if (!endpoints.is_array())
    return AdmissionKind(ErrorReason::assistant_projection_invalid, "assistant_projection.model_endpoint_aliases",
                         link::ProblemJsonKind::array);
  std::string previous;
  index = 0U;
  for (const auto &row : endpoints.as_array()) {
    const std::string at = "assistant_projection.model_endpoint_aliases[" + std::to_string(index++) + "]";
    if (!row.is_object())
      return AdmissionKind(ErrorReason::assistant_projection_invalid, at, link::ProblemJsonKind::object);
    if (!Exactly(row, {"model_endpoint_alias", "external_resource_alias", "model_id", "request_contract"}))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at, ProblemKind::unknown_member);
    if (!NonEmptyText(Get(row, "model_endpoint_alias")))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".model_endpoint_alias",
                         ProblemKind::invalid_value);
    const std::string alias = Text(Get(row, "model_endpoint_alias"));
    if (alias <= previous)
      return AdmissionAt(ErrorReason::assistant_projection_invalid, "assistant_projection.model_endpoint_aliases",
                         ProblemKind::not_canonical);
    previous = alias;
    if (!NonEmptyText(Get(row, "external_resource_alias")))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".external_resource_alias",
                         ProblemKind::invalid_value);
    if (!NonEmptyText(Get(row, "model_id"), 4096U))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".model_id", ProblemKind::invalid_value);
    const CanonicalValue &raw_contract = *Get(row, "request_contract");
    if (!raw_contract.is_object())
      return AdmissionKind(ErrorReason::assistant_projection_invalid, at + ".request_contract",
                           link::ProblemJsonKind::object);
    // `reasoning` and `sampling` apply to the bridge's chat only.
    Object kept;
    for (const auto &[name, value] : raw_contract.as_object())
      if (name != "reasoning" && name != "sampling")
        kept.emplace_back(name, value);
    const CanonicalValue request(std::move(kept));
    if (!Exactly(request, {"default_timeout_s", "max_output_tokens", "supported_image_transports",
                           "supports_image_input", "supports_json_object", "supports_response_tools",
                           "tool_call_family"}))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".request_contract",
                         ProblemKind::unknown_member);
    const CanonicalValue &timeout = *Get(request, "default_timeout_s");
    const CanonicalValue &tokens = *Get(request, "max_output_tokens");
    const bool flags = Get(request, "supports_image_input")->is_bool() &&
                       Get(request, "supports_json_object")->is_bool() &&
                       Get(request, "supports_response_tools")->is_bool();
    if (!timeout.is_number() || !std::isfinite(timeout.as_number()) || !(timeout.as_number() > 0.0) ||
        timeout.as_number() > 3600.0 || !tokens.is_number() ||
        std::floor(tokens.as_number()) != tokens.as_number() || tokens.as_number() < 1.0 ||
        tokens.as_number() > 1048576.0 || !flags)
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".request_contract",
                         ProblemKind::invalid_value);
    const CanonicalValue &transports = *Get(request, "supported_image_transports");
    if (!transports.is_array())
      return AdmissionKind(ErrorReason::assistant_projection_invalid,
                           at + ".request_contract.supported_image_transports", link::ProblemJsonKind::array);
    std::vector<std::string> spelled;
    for (const auto &item : transports.as_array())
      spelled.push_back(Text(&item));
    std::vector<std::string> canonical(spelled);
    std::sort(canonical.begin(), canonical.end());
    canonical.erase(std::unique(canonical.begin(), canonical.end()), canonical.end());
    const bool known = std::all_of(transports.as_array().begin(), transports.as_array().end(),
                                   [](const CanonicalValue &item) {
                                     return item.is_string() &&
                                            (item.as_string() == "http_url" || item.as_string() == "inline_data_url");
                                   });
    const std::string family = Text(Get(request, "tool_call_family"));
    if (spelled != canonical || !known || spelled.empty() == Get(request, "supports_image_input")->as_bool() ||
        (family != "openai_chat_tools" && family != "qwen3_coder" && family != "qwen3_xml"))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".request_contract",
                         ProblemKind::invalid_value);
    Object endpoint = row.as_object();
    for (auto &[name, value] : endpoint)
      if (name == "request_contract")
        value = request;
    contract.endpoints.emplace(alias, CanonicalValue(std::move(endpoint)));
  }
  const CanonicalValue &templates = *Get(root, "prompt_templates");
  if (!templates.is_array())
    return AdmissionKind(ErrorReason::assistant_projection_invalid, "assistant_projection.prompt_templates",
                         link::ProblemJsonKind::array);
  previous.clear();
  index = 0U;
  for (const auto &row : templates.as_array()) {
    const std::string at = "assistant_projection.prompt_templates[" + std::to_string(index++) + "]";
    if (!row.is_object())
      return AdmissionKind(ErrorReason::assistant_projection_invalid, at, link::ProblemJsonKind::object);
    if (!Exactly(row, {"content_digest", "prompt_template_id", "response_contract", "template_text", "variables",
                       "version"}))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at, ProblemKind::unknown_member);
    if (!NonEmptyText(Get(row, "prompt_template_id")))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".prompt_template_id",
                         ProblemKind::invalid_value);
    const std::string id = Text(Get(row, "prompt_template_id"));
    if (id <= previous)
      return AdmissionAt(ErrorReason::assistant_projection_invalid, "assistant_projection.prompt_templates",
                         ProblemKind::not_canonical);
    previous = id;
    if (!Sha256(Get(row, "content_digest")))
      return AdmissionToken(ErrorReason::assistant_projection_invalid, at + ".content_digest",
                            ProblemKind::invalid_identifier, "sha256");
    if (!NonEmptyText(Get(row, "version")))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".version", ProblemKind::invalid_value);
    if (!NonEmptyText(Get(row, "template_text"), 16U * 1024U))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".template_text",
                         ProblemKind::invalid_value);
    const CanonicalValue &variables = *Get(row, "variables");
    if (!variables.is_object())
      return AdmissionKind(ErrorReason::assistant_projection_invalid, at + ".variables",
                           link::ProblemJsonKind::object);
    std::string last;
    for (const auto &[variable, type] : variables.as_object()) {
      const std::string kind = Text(&type);
      if (variable.empty() || variable < last ||
          (kind != "bool" && kind != "float64" && kind != "int64" && kind != "string" && kind != "string_list"))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".variables", ProblemKind::not_canonical);
      last = variable;
    }
    const CanonicalValue &response = *Get(row, "response_contract");
    if (!response.is_object())
      return AdmissionKind(ErrorReason::assistant_projection_invalid, at + ".response_contract",
                           link::ProblemJsonKind::object);
    const std::string mode = Text(Get(response, "response_mode"));
    if (mode == "json_object") {
      if (!Exactly(response, {"response_mode"}))
        return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".response_contract",
                           ProblemKind::unknown_member);
    } else if (mode == "tool_call") {
      if (!Exactly(response, {"response_mode", "tool_name", "tool_description"}))
        return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".response_contract",
                           ProblemKind::unknown_member);
      if (!NonEmptyText(Get(response, "tool_name")))
        return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".response_contract.tool_name",
                           ProblemKind::invalid_value);
      if (!NonEmptyText(Get(response, "tool_description"), 16U * 1024U))
        return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".response_contract.tool_description",
                           ProblemKind::invalid_value);
    } else {
      return AdmissionAt(ErrorReason::assistant_projection_invalid, at + ".response_contract.response_mode",
                         ProblemKind::unsupported);
    }
    contract.templates.emplace(id, row);
  }
  if (contract.endpoints.empty() || contract.templates.empty())
    return Admission(ErrorReason::assistant_pair_missing);
  return contract;
}

/// `_json_schema`'s `confidence` member is numeric, or the declaration's
/// fields cannot form a schema (the refusal).
[[nodiscard]] std::variant<bool, TypedError> NumericConfidence(const link::ProgramBlackboardKey &declaration) {
  bool numeric = false;
  for (const link::BlackboardKeyField *field : *declaration.fields()) {
    const std::string_view name = View(field->field());
    if (!NonEmptyText(name))
      return AdmissionAt(ErrorReason::assistant_projection_invalid, name, ProblemKind::invalid_value);
    const std::string_view type = JsonName(link::EnumNameProgramValueType(field->type()));
    if (type != "bool" && type != "float64" && type != "int64" && type != "scene_resource" && type != "string" &&
        type != "string_list" && type != "stored_pose")
      return AdmissionAt(ErrorReason::assistant_projection_invalid, name, ProblemKind::unsupported);
    if (name == "confidence")
      numeric = type == "int64" || type == "float64";
  }
  return numeric;
}

/// `_template_value_matches` of an authored template variable.
[[nodiscard]] bool TemplateValueMatches(const std::string_view type, const params::ProgramValue &value) {
  const auto *integer = std::get_if<params::Int64Value>(&value.value);
  const auto *real = std::get_if<params::Float64Value>(&value.value);
  if (type == "bool")
    return std::holds_alternative<params::BoolValue>(value.value);
  if (type == "int64")
    return integer != nullptr ||
           (real != nullptr && std::isfinite(real->value) && std::floor(real->value) == real->value &&
            real->value >= -9223372036854775808.0 && real->value < 9223372036854775808.0);
  if (type == "float64")
    return integer != nullptr || (real != nullptr && std::isfinite(real->value));
  if (type == "string")
    return std::holds_alternative<params::TextValue>(value.value);
  return std::holds_alternative<params::TextListValue>(value.value);
}

/// The Program's declared keys and parameters, by name.
struct ProgramDeclarations {
  std::map<std::string, const link::ProgramBlackboardKey *, std::less<>> keys;
  std::map<std::string, std::string, std::less<>> parameters;
};

/// `_validate_template_variable_types`.
[[nodiscard]] std::optional<TypedError> TemplateVariables(const link::ProgramNode &node,
                                                          const params::AssistantQueryModelParameters &query,
                                                          const CanonicalValue &variables,
                                                          const ProgramDeclarations &declared) {
  constexpr std::string_view kPrefix = "template_variables.";
  std::map<std::string, std::optional<std::string>> source_types;
  if (const auto *sources = node.value_sources())
    for (const link::ValueSourceEntry *entry : *sources) {
      const std::string_view path = View(entry->path());
      if (path.compare(0U, kPrefix.size(), kPrefix) != 0)
        continue;
      std::optional<std::string> type;
      switch (entry->source_type()) {
        case link::ValueSource::program_parameter:
          if (const auto found = declared.parameters.find(View(entry->source_as_program_parameter()->reference()));
              found != declared.parameters.end())
            type = found->second;
          break;
        case link::ValueSource::blackboard_key:
          if (const auto found = declared.keys.find(View(entry->source_as_blackboard_key()->reference()));
              found != declared.keys.end())
            type = std::string(JsonName(link::EnumNameProgramValueType(found->second->type())));
          break;
        case link::ValueSource::blackboard_field: {
          const auto *source = entry->source_as_blackboard_field();
          if (const auto found = declared.keys.find(View(source->reference()));
              found != declared.keys.end() && found->second->fields() != nullptr)
            for (const link::BlackboardKeyField *row : *found->second->fields())
              if (View(row->field()) == View(source->field())) {
                type = std::string(JsonName(link::EnumNameProgramValueType(row->type())));
                break;
              }
          break;
        }
        default:
          break;
      }
      source_types[std::string(path.substr(kPrefix.size()))] = type;
    }
  std::map<std::string_view, const params::ProgramValue *> literals;
  if (query.template_variables.has_value())
    for (const auto &entry : query.template_variables->entries)
      literals.emplace(entry.name, &entry.value);
  std::set<std::string> named;
  for (const auto &[variable, value] : literals) {
    static_cast<void>(value);
    named.emplace(variable);
  }
  for (const auto &[variable, type] : source_types) {
    static_cast<void>(type);
    named.insert(variable);
  }
  if (named != Names(variables))
    return AdmissionAt(ErrorReason::query_model_template_mismatch, "query_model.template_variables",
                       ProblemKind::mismatch);
  for (const auto &[variable, type] : variables.as_object()) {
    const std::string declared_type = Text(&type);
    bool matches = false;
    if (const auto source = source_types.find(variable); source != source_types.end())
      matches = source->second.has_value() && *source->second == declared_type;
    else
      matches = TemplateValueMatches(declared_type, *literals.at(variable));
    if (!matches)
      return AdmissionToken(ErrorReason::query_model_template_mismatch, variable, ProblemKind::wrong_type,
                            declared_type);
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Binding readers (production_ports.py).
// ---------------------------------------------------------------------------

[[nodiscard]] std::variant<double, NodeFailure> Number(const CanonicalValue *value, const std::string &field) {
  if (value == nullptr || !value->is_number())
    return Port(ErrorReason::binding_invalid, field, ProblemKind::wrong_type);
  if (!std::isfinite(value->as_number()))
    return Port(ErrorReason::binding_invalid, field, ProblemKind::not_finite);
  return value->as_number();
}

/// `_pose3`: the position and unit quaternion of an authored pose, checked
/// (OD-493: typed; the texts are the JSON reader's).
[[nodiscard]] std::variant<PoseParts, NodeFailure> CheckedPose(const params::InlineVector<double, 3> &position,
                                                               const params::PoseOrientation &orientation,
                                                               const std::string &field) {
  if (position.size() != 3U)
    return Port(ErrorReason::binding_invalid, field + ".position_m", ProblemKind::cardinality);
  for (std::size_t index = 0U; index < 3U; ++index)
    if (!std::isfinite(position[index]))
      return Port(ErrorReason::binding_invalid, field + ".position_m[" + std::to_string(index) + "]",
                  ProblemKind::not_finite);
  if (orientation.xyzw.has_value() == orientation.rpy_deg.has_value())
    return Port(ErrorReason::binding_invalid, field + ".orientation", ProblemKind::wrong_type);
  auto parts = StoredPoseParts(position, orientation);
  if (std::holds_alternative<std::string>(parts))
    return Port(ErrorReason::binding_invalid, field, ProblemKind::invalid_value);
  return std::get<PoseParts>(parts);
}

/// A pose's parts as the wire's {position_m {x_m, y_m, z_m}, orientation {x, y, z, w}}.
[[nodiscard]] CanonicalValue WirePose(const PoseParts &pose) {
  return CanonicalValue(Object{
      {"position_m", CanonicalValue(Object{{"x_m", CanonicalValue(pose.position[0])},
                                           {"y_m", CanonicalValue(pose.position[1])},
                                           {"z_m", CanonicalValue(pose.position[2])}})},
      {"orientation", CanonicalValue(Object{{"x", CanonicalValue(pose.orientation[0])},
                                            {"y", CanonicalValue(pose.orientation[1])},
                                            {"z", CanonicalValue(pose.orientation[2])},
                                            {"w", CanonicalValue(pose.orientation[3])}})}});
}

/// A typed list of at most N numbers as the native inline list.
template <std::size_t N>
[[nodiscard]] params::InlineVector<double, N> Inline(const flatbuffers::Vector<double> *values) {
  params::InlineVector<double, N> out;
  if (values != nullptr)
    for (const double value : *values)
      static_cast<void>(out.push_back(value));
  return out;
}

/// An initial scene row's shape as the node parameters' union (the same
/// shape a scene node authors).
[[nodiscard]] params::ProgramShape ShapeOf(const link::ProgramSceneResource &row) {
  switch (row.shape_type()) {
    case link::ProgramShape::box:
      return {params::ProgramBoxShape{Inline<3>(row.shape_as_box()->box_dimensions_m())}};
    case link::ProgramShape::sphere:
      return {params::SphereShape{row.shape_as_sphere()->sphere_radius_m()}};
    case link::ProgramShape::cylinder:
      return {params::CylinderShape{row.shape_as_cylinder()->cylinder_height_m(),
                                    row.shape_as_cylinder()->cylinder_radius_m()}};
    default: {
      const auto *mesh = row.shape_as_mesh();
      params::ProgramMeshShape shape{Own(mesh->mesh_resource_uri()), std::nullopt};
      if (mesh->mesh_scale() != nullptr)
        shape.mesh_scale = Inline<3>(mesh->mesh_scale());
      return {std::move(shape)};
    }
  }
}

/// `_scene_shape` (field "shape"): a scene operation's shape, checked.
[[nodiscard]] std::variant<SceneCommitShape, NodeFailure> CheckedShape(const params::ProgramShape &shape) {
  const std::string at = "shape";
  const auto triple = [](const params::InlineVector<double, 3> &values,
                         const std::string &where) -> std::variant<intent::PositionM, NodeFailure> {
    if (values.size() != 3U)
      return Port(ErrorReason::binding_invalid, where, ProblemKind::cardinality);
    for (std::size_t index = 0U; index < 3U; ++index)
      if (!std::isfinite(values[index]))
        return Port(ErrorReason::binding_invalid, where + "[" + std::to_string(index) + "]",
                    ProblemKind::not_finite);
    return intent::PositionM{values[0], values[1], values[2]};
  };
  const auto finite = [](const double value, const std::string &where) -> std::optional<NodeFailure> {
    if (!std::isfinite(value))
      return Port(ErrorReason::binding_invalid, where, ProblemKind::not_finite);
    return std::nullopt;
  };
  if (const auto *box = std::get_if<params::ProgramBoxShape>(&shape.value)) {
    auto dimensions = triple(box->box_dimensions_m, at + ".box_dimensions_m");
    if (auto *failure = std::get_if<NodeFailure>(&dimensions))
      return std::move(*failure);
    return SceneCommitShape(SceneCommitBox{std::get<intent::PositionM>(dimensions)});
  }
  if (const auto *sphere = std::get_if<params::SphereShape>(&shape.value)) {
    if (auto failure = finite(sphere->sphere_radius_m, at + ".sphere_radius_m"))
      return std::move(*failure);
    return SceneCommitShape(SceneCommitSphere{sphere->sphere_radius_m});
  }
  if (const auto *cylinder = std::get_if<params::CylinderShape>(&shape.value)) {
    if (auto failure = finite(cylinder->cylinder_radius_m, at + ".cylinder_radius_m"))
      return std::move(*failure);
    if (auto failure = finite(cylinder->cylinder_height_m, at + ".cylinder_height_m"))
      return std::move(*failure);
    return SceneCommitShape(SceneCommitCylinder{cylinder->cylinder_height_m, cylinder->cylinder_radius_m});
  }
  const auto &mesh = std::get<params::ProgramMeshShape>(shape.value);
  if (!mesh.mesh_scale.has_value())  // the closed form names its scale
    return Port(ErrorReason::binding_invalid, at, ProblemKind::unsupported);
  if (!NonEmptyText(mesh.mesh_resource_uri, 4096U))
    return Port(ErrorReason::binding_invalid, at + ".mesh_resource_uri", ProblemKind::invalid_value);
  auto scale = triple(*mesh.mesh_scale, at + ".mesh_scale");
  if (auto *failure = std::get_if<NodeFailure>(&scale))
    return std::move(*failure);
  return SceneCommitShape(SceneCommitMesh{mesh.mesh_resource_uri, std::get<intent::PositionM>(scale)});
}

/// A checked shape as the scene preparation's operation member (its JSON
/// edge, scene_preparation.hpp SceneTarget).
[[nodiscard]] CanonicalValue ShapeValue(const SceneCommitShape &shape) {
  const auto xyz = [](const intent::PositionM &value) {
    return CanonicalValue(Object{{"x_m", CanonicalValue(value.x_m)},
                                 {"y_m", CanonicalValue(value.y_m)},
                                 {"z_m", CanonicalValue(value.z_m)}});
  };
  if (const auto *box = std::get_if<SceneCommitBox>(&shape))
    return CanonicalValue(Object{{"type", Str("box")}, {"box_dimensions_m", xyz(box->box_dimensions_m)}});
  if (const auto *sphere = std::get_if<SceneCommitSphere>(&shape))
    return CanonicalValue(Object{{"type", Str("sphere")}, {"sphere_radius_m", CanonicalValue(sphere->sphere_radius_m)}});
  if (const auto *cylinder = std::get_if<SceneCommitCylinder>(&shape))
    return CanonicalValue(Object{{"type", Str("cylinder")},
                                 {"cylinder_radius_m", CanonicalValue(cylinder->cylinder_radius_m)},
                                 {"cylinder_height_m", CanonicalValue(cylinder->cylinder_height_m)}});
  const auto &mesh = std::get<SceneCommitMesh>(shape);
  return CanonicalValue(Object{{"type", Str("mesh")},
                               {"mesh_resource_uri", Str(mesh.mesh_resource_uri)},
                               {"mesh_scale", xyz(mesh.mesh_scale)}});
}

/// Why the Applied `program_frame_facts` cannot be used: the finding at its
/// document path.
struct FrameFactsRefusal {
  std::string path;
  ProblemKind problem;
};

/// The Applied `program_frame_facts`, the facts the Manager computed for
/// this Applied capture (program_frame_facts.py `ProgramFrameFacts`), checked
/// against the selection; nullopt when they were not read.
[[nodiscard]] std::variant<std::optional<FrameFacts>, FrameFactsRefusal> ReadFrameFacts(
    const AppliedProgram &applied) {
  const link::ProgramFrameFacts *facts = applied.frame_facts();
  const link::AppliedSelection *selection = applied.selection();
  if (facts == nullptr || selection == nullptr)
    return std::optional<FrameFacts>();
  // program_frame_facts.py `ProgramFrameFacts.from_capture`, exactly: the
  // captured Applied identity, sorted unique components, rows whose
  // component is listed, counts 1 or 2, sorted unique rows.
  const FrameFactsRefusal malformed{"program_frame_facts", ProblemKind::invalid_value};
  if (View(facts->applied_record_digest()) != View(selection->source()->record_digest()) ||
      View(facts->program_binding_id()) != View(selection->program_binding_id()) ||
      View(facts->program_revision()) != View(selection->program_revision()) ||
      View(facts->retained_bundle_id()) != View(selection->retained_bundle_id()) ||
      View(facts->graph_revision()) != View(selection->graph_revision()))
    return FrameFactsRefusal{"program_frame_facts", ProblemKind::mismatch};
  const auto &components = *facts->components();
  for (flatbuffers::uoffset_t index = 0U; index < components.size(); ++index)
    if (components.Get(index)->size() == 0U ||
        (index > 0U && !(components.Get(index - 1U)->string_view() < components.Get(index)->string_view())))
      return malformed;
  const auto listed = [&components](const std::string_view component) {
    return std::any_of(components.begin(), components.end(),
                       [component](const flatbuffers::String *item) { return item->string_view() == component; });
  };
  FrameFacts counts;
  std::optional<std::pair<std::string, std::string>> previous;
  for (const link::ProgramFrameFact *row : *facts->frames()) {
    std::pair<std::string, std::string> key{Own(row->reference()->component_id()), Own(row->reference()->frame_id())};
    if (key.first.empty() || key.second.empty() || !listed(key.first) || row->match_count() < 1U ||
        row->match_count() > 2U)
      return malformed;
    if (previous.has_value() && !(*previous < key))
      return malformed;  // sorted and unique
    previous = key;
    counts[std::move(key)] = static_cast<std::int64_t>(row->match_count());
  }
  return std::optional<FrameFacts>(std::move(counts));
}

/// One node-policy row (program.py `program_node_policies`), typed.
struct PolicyRow {
  std::string instance_id;
  link::OperatorStopPolicy stop{link::OperatorStopPolicy::inherit};
  bool allow_intervention{false};
  std::uint8_t max_retries{0U};
  std::optional<link::InterventionStopScope> scope;
};

/// The rows of every node whose recovery or Stop policy is not the default,
/// instance-sorted.
[[nodiscard]] std::vector<PolicyRow> PolicyRows(const link::ProgramDocument &program) {
  std::vector<PolicyRow> rows;
  ForEachProgramNode(program, [&rows](const link::ProgramNode &node) {
    PolicyRow row;
    row.instance_id = Own(node.instance_id());
    row.stop = node.operator_stop_policy().value_or(link::OperatorStopPolicy::inherit);
    if (const link::NodeRecoveryPolicy *recovery = node.recovery_policy()) {
      row.allow_intervention = recovery->allow_intervention();
      row.max_retries = recovery->max_retries();
      if (recovery->intervention_stop_scope().has_value())
        row.scope = *recovery->intervention_stop_scope();
    }
    if (row.allow_intervention || row.max_retries != 0U || row.scope.has_value() ||
        row.stop != link::OperatorStopPolicy::inherit)
      rows.push_back(std::move(row));
  });
  std::sort(rows.begin(), rows.end(),
            [](const PolicyRow &a, const PolicyRow &b) { return a.instance_id < b.instance_id; });
  return rows;
}

[[nodiscard]] CanonicalValue::Array PolicyValues(const std::vector<PolicyRow> &rows) {
  Array policies;
  for (const PolicyRow &row : rows) {
    Object recovery{{"allow_intervention", CanonicalValue(row.allow_intervention)},
                    {"max_retries", IntegerValue(row.max_retries)}};
    if (row.scope.has_value())
      recovery.emplace_back("intervention_stop_scope",
                            Str(JsonName(link::EnumNameInterventionStopScope(*row.scope))));
    policies.emplace_back(Object{{"instance_id", Str(row.instance_id)},
                                 {"recovery_policy", CanonicalValue(std::move(recovery))},
                                 {"operator_stop_policy", Str(JsonName(link::EnumNameOperatorStopPolicy(row.stop)))}});
  }
  return policies;
}

/// The binding's `node_policies` equal the Program's rows, row by row.
[[nodiscard]] bool SamePolicies(const std::vector<PolicyRow> &rows, const link::ProgramBindingDocument &binding) {
  const auto &bound = *binding.node_policies();
  if (bound.size() != rows.size())
    return false;
  for (flatbuffers::uoffset_t index = 0U; index < bound.size(); ++index) {
    const link::ProgramNodePolicy &row = *bound.Get(index);
    const PolicyRow &wanted = rows[index];
    const link::NodeRecoveryPolicy &recovery = *row.recovery_policy();
    const std::optional<link::InterventionStopScope> scope =
        recovery.intervention_stop_scope().has_value()
            ? std::optional<link::InterventionStopScope>(*recovery.intervention_stop_scope())
            : std::nullopt;
    if (View(row.instance_id()) != wanted.instance_id || row.operator_stop_policy() != wanted.stop ||
        recovery.allow_intervention() != wanted.allow_intervention || recovery.max_retries() != wanted.max_retries ||
        scope != wanted.scope)
      return false;
  }
  return true;
}

}  // namespace

namespace run_starter_detail {

/// The store's met watches go to the run once it is attached
/// (Run::DeliverLocal); none is made before the tree's first tick.
class RunEvents final : public RunEventSink {
 public:
  explicit RunEvents(RunOwner &owner) : owner_(owner) {}
  void Post(RunEvent event) override {
    if (Run *run = owner_.run())
      run->DeliverLocal(std::move(event));
  }

 private:
  RunOwner &owner_;
};

}  // namespace run_starter_detail

using run_starter_detail::RunEvents;

// ===========================================================================
// Public pieces.
// ===========================================================================

std::variant<std::optional<TypedError>, TypedError> CandidateCapacityExcess(const link::ProgramDocument &candidate,
                                                                            const KeyValues &stored) {
  auto read = ReadProgramValues(candidate, nullptr);
  if (auto *refused = std::get_if<TypedError>(&read))
    return std::move(*refused);
  const ProgramValuesInput &input = std::get<ProgramValuesInput>(read);
  // The stored values the candidate keeps: those of its persistent keys.
  KeyValues kept;
  for (const auto &key : input.keys)
    if (key.persistence == KeyPersistence::kPersistent)
      if (const auto found = stored.find(key.key); found != stored.end())
        kept.emplace(found->first, found->second);
  return StoredValuesBeyondCapacity(input.capacity, kept);
}

std::variant<ProgramValuesInput, TypedError> ReadProgramValues(const link::ProgramDocument &program,
                                                               const CatalogParameterRules *rules,
                                                               const std::vector<std::string> &deployment_rule_ids) {
  std::map<std::string, KeyDeclaration, std::less<>> keys;
  const auto *rows = program.blackboard() != nullptr ? program.blackboard()->keys() : nullptr;
  if (rows != nullptr) {
    std::size_t index = 0U;
    for (const link::ProgramBlackboardKey *row : *rows) {
      const std::string at = "program.blackboard.keys[" + std::to_string(index++) + "]";
      KeyDeclaration declaration;
      declaration.key = Own(row->key());
      declaration.type = std::string(JsonName(link::EnumNameProgramValueType(row->type())));
      const auto access = AccessOf(JsonName(link::EnumNameBlackboardAccess(row->access())));
      const std::string_view persistence = JsonName(link::EnumNameBlackboardPersistence(row->persistence()));
      if (declaration.key.empty() || declaration.type.empty() || !access.has_value() ||
          (persistence != "run" && persistence != "persistent"))
        return Unreadable(at, ProblemKind::invalid_value);
      declaration.access = *access;
      declaration.persistence = persistence == "persistent" ? KeyPersistence::kPersistent : KeyPersistence::kRun;
      if (const auto *fields = row->fields()) {
        for (const link::BlackboardKeyField *field : *fields)
          declaration.fields.push_back(
              KeyField{Own(field->field()), std::string(JsonName(link::EnumNameProgramValueType(field->type())))});
        std::sort(declaration.fields.begin(), declaration.fields.end(),
                  [](const KeyField &a, const KeyField &b) { return a.name < b.name; });
      }
      if (row->initial_type() != link::ProgramValue::NONE || row->allowed_frames() != nullptr) {
        // The values the store keeps as values: the row's JSON members.
        const CanonicalValue value = RowValue(row, "ProgramBlackboardKey");
        if (const CanonicalValue *initial = Get(value, "initial"))
          declaration.initial = *initial;
        if (const CanonicalValue *allowed = Get(value, "allowed_frames"); allowed != nullptr && allowed->is_array())
          declaration.allowed_frames = allowed->as_array();
      }
      if (const auto *expression = row->expression())
        declaration.expression = expression->str();
      std::string key = declaration.key;
      if (!keys.emplace(std::move(key), std::move(declaration)).second)
        return Unreadable(at, ProblemKind::duplicate);
    }
  }
  // The implicit system keys (program.py `program_value_declarations`).
  std::set<std::string> groups{"all"};
  std::set<std::string> referenced(deployment_rule_ids.begin(), deployment_rule_ids.end());
  ForEachProgramNode(program, [&](const link::ProgramNode &node) {
    const NodeParameters kind = node.parameters_type();
    const params::Parameters parameters = NodeParametersOf(node);
    if (const auto target = SelectorTarget(kind, parameters)) {
      const std::string key = ActiveTcpKey(target->first, target->second);
      keys[key] = SystemKey(key, "tcp_entry", std::nullopt);
    }
    if (const std::string instance = Own(node.instance_id()); MotionKind(kind) && !instance.empty()) {
      const std::string key = NodeOutcomeKey(instance);
      keys[key] = SystemKey(key, "string", Str(kNodeOutcomeNone));
    }
    if (const auto *named = node.execution_groups_as_named_groups())
      for (const flatbuffers::String *group : *named->value())
        if (group->size() != 0U)
          groups.insert(group->str());
    InterruptStateReferences(params::ToCanonicalValue(parameters), referenced);
    if (const auto *sources = node.value_sources())
      for (const link::ValueSourceEntry *entry : *sources)
        SourceTexts(*entry, [&referenced](const std::string_view text) { InterruptStateReferences(text, referenced); });
  });
  if (rows != nullptr)
    for (const link::ProgramBlackboardKey *row : *rows)
      if (const auto *expression = row->expression())
        InterruptStateReferences(expression->string_view(), referenced);
  for (const auto &group : groups) {
    const std::string key = MotionGroupStateKey(group);
    keys[key] = SystemKey(key, "string", Str("unavailable"));
  }
  for (const auto &rule : referenced) {
    const std::string key = InterruptStateKey(rule);
    keys[key] = SystemKey(key, "string", std::nullopt);
  }

  ProgramValuesInput input;
  if (const auto *scene = program.scene())
    for (const link::ProgramSceneResource *row : *scene)
      if (row->scene_resource_id()->size() != 0U)
        input.scene_resource_ids.insert(row->scene_resource_id()->str());
  // The Program setting `value_capacity` (OD-470 (c)): each member in its
  // range; anything else is refused.
  if (const link::ValueCapacitySetting *setting = program.value_capacity()) {
    const auto read = [](const flatbuffers::Optional<std::uint64_t> value, const char *name, const std::size_t minimum,
                         const std::size_t maximum, std::size_t &slot) -> std::optional<TypedError> {
      if (!value.has_value())
        return std::nullopt;
      if (*value < minimum || *value > maximum)
        return Unreadable(std::string("program.value_capacity.") + name, ProblemKind::out_of_range);
      slot = static_cast<std::size_t>(*value);
      return std::nullopt;
    };
    if (auto refused = read(setting->list_items(), "list_items", kValueCapacityListItemsMinimum,
                            kValueCapacityListItemsMaximum, input.capacity.list_items))
      return std::move(*refused);
    if (auto refused = read(setting->text_bytes(), "text_bytes", kValueCapacityTextBytesMinimum,
                            kValueCapacityTextBytesMaximum, input.capacity.text_bytes))
      return std::move(*refused);
  }
  if (const auto *parameters = program.parameters())
    for (const link::ProgramParameter *row : *parameters) {
      CanonicalValue value;
      if (row->default_value_type() != link::ProgramValue::NONE)
        if (const CanonicalValue *given = Get(RowValue(row, "ProgramParameter"), "default"))
          value = *given;
      input.parameters.push_back(ParameterDeclaration{
          Own(row->parameter_id()), std::string(JsonName(link::EnumNameProgramValueType(row->type()))),
          std::move(value)});
    }
  if (rules != nullptr) {
    std::optional<TypedError> refused;
    ForEachProgramNode(*program.tree(), [&](const link::ProgramNode &node) {
      const auto *sources = node.value_sources();
      if (refused.has_value() || sources == nullptr)
        return;
      std::optional<params::Parameters> parameters;
      for (const link::ValueSourceEntry *entry : *sources) {
        const auto *source = entry->source_as_expression();
        if (source == nullptr)
          continue;
        if (!parameters.has_value())
          parameters = NodeParametersOf(node);
        const std::string path = Own(entry->path());
        auto destination = ExpressionDestination(*rules, node, *parameters, path, keys);
        if (auto *problem = std::get_if<TypedError>(&destination)) {
          refused = std::move(*problem);
          return;
        }
        input.value_expressions.push_back(ValueSourceExpression{Own(node.instance_id()), path,
                                                                Own(source->expression()),
                                                                std::get<expr::ValueKind>(destination)});
      }
    });
    if (refused.has_value())
      return std::move(*refused);
  }
  for (auto &[key, declaration] : keys) {
    static_cast<void>(key);
    input.keys.push_back(std::move(declaration));
  }
  return input;
}

CanonicalValue::Array NodePolicies(const link::ProgramDocument &program) { return PolicyValues(PolicyRows(program)); }

std::string NodePolicyDigest(const CanonicalValue::Array &policies) {
  return content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(policies)));
}

std::variant<std::map<std::string, std::string, std::less<>>, TypedError> GraspLostKeys(
    const link::ProgramDocument &program) {
  std::map<std::string, std::string, std::less<>> keys;
  std::optional<TypedError> refused;
  ForEachProgramNode(program, [&](const link::ProgramNode &node) {
    if (refused.has_value() || node.parameters_type() != NodeParameters::scene_attach_carried_object)
      return;
    const params::Parameters parameters = NodeParametersOf(node);
    const auto &attach = std::get<params::SceneAttachCarriedObjectParameters>(parameters);
    if (!attach.on_grasp_lost.has_value() || !attach.on_grasp_lost->set_key.has_value() ||
        !attach.on_grasp_lost->set_key->value.has_value())
      return;
    const std::string &set_key = *attach.on_grasp_lost->set_key->value;
    const std::string name = attach.target.has_value()
                                 ? attach.target->component_id + "/" + attach.target->command_target_id
                                 : std::string("/");
    const auto [slot, added] = keys.emplace(name, set_key);
    if (!added && slot->second != set_key) {
      const std::string_view names[]{slot->second, set_key};
      link::ErrorDetailsProgramNodeIn details;
      details.target = name;
      details.keys = link::Seq<std::string_view>{names, 2U};
      refused = TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::grasp_lost_keys_conflict,
                                   details);
    }
  });
  if (refused.has_value())
    return std::move(*refused);
  return keys;
}

std::vector<std::string> ActiveTcpComponents(const link::ProgramDocument &program) {
  std::set<std::string> components;
  ForEachProgramNode(program, [&](const link::ProgramNode &node) {
    if (!SelectorKind(node.parameters_type()))
      return;
    if (const auto target = SelectorTarget(node.parameters_type(), NodeParametersOf(node)))
      components.insert(target->first);
  });
  return {components.begin(), components.end()};
}

bool UsesMockSimulation(const link::ProgramDocument &program) {
  bool uses = false;
  ForEachProgramNode(program, [&](const link::ProgramNode &node) {
    uses = uses || AuthorsMockRows(NodeParametersOf(node));
  });
  return uses;
}

std::optional<TypedError> RequireAssistantBind(const link::ProgramDocument &program,
                                               const CanonicalValue *assistant_projection) {
  // The node kinds are the build's catalog's (typed): no other `assistant.*`
  // kind can be authored.
  std::vector<const link::ProgramNode *> queries;
  ForEachProgramNode(program, [&](const link::ProgramNode &node) {
    if (node.parameters_type() == NodeParameters::assistant_query_model)
      queries.push_back(&node);
  });
  if (queries.empty())
    return std::nullopt;
  if (assistant_projection == nullptr || assistant_projection->is_null())
    return Admission(ErrorReason::assistant_projection_missing);
  if (!assistant_projection->is_object())
    return AdmissionKind(ErrorReason::query_model_invalid, "assistant_projection", link::ProblemJsonKind::object);
  auto parsed = ParseAssistant(*assistant_projection);
  if (auto *refused = std::get_if<TypedError>(&parsed))
    return std::move(*refused);
  const AssistantContract &contract = std::get<AssistantContract>(parsed);
  ProgramDeclarations declared;
  if (const auto *blackboard = program.blackboard())
    for (const link::ProgramBlackboardKey *row : *blackboard->keys())
      declared.keys.emplace(row->key()->str(), row);
  if (const auto *rows = program.parameters())
    for (const link::ProgramParameter *row : *rows)
      declared.parameters.emplace(row->parameter_id()->str(),
                                  std::string(JsonName(link::EnumNameProgramValueType(row->type()))));
  for (const link::ProgramNode *node : queries) {
    const params::Parameters parameters = NodeParametersOf(*node);
    const auto &query = std::get<params::AssistantQueryModelParameters>(parameters);
    const std::string_view alias = query.model_endpoint_alias ? std::string_view(*query.model_endpoint_alias) : "";
    const std::string_view prompt = query.prompt_template_id ? std::string_view(*query.prompt_template_id) : "";
    if (!NonEmptyText(alias))
      return AdmissionAt(ErrorReason::query_model_invalid, "query_model.model_endpoint_alias",
                         ProblemKind::invalid_value);
    if (!NonEmptyText(prompt))
      return AdmissionAt(ErrorReason::query_model_invalid, "query_model.prompt_template_id",
                         ProblemKind::invalid_value);
    const auto endpoint = contract.endpoints.find(alias);
    const auto found = contract.templates.find(prompt);
    if (endpoint == contract.endpoints.end() || found == contract.templates.end())
      return AdmissionAt(ErrorReason::query_model_invalid, "query_model", ProblemKind::unknown_reference);
    if (auto refused = TemplateVariables(*node, query, *Get(found->second, "variables"), declared))
      return refused;
    const std::string_view output_key = query.output_key ? std::string_view(*query.output_key) : "";
    if (!NonEmptyText(output_key))
      return AdmissionAt(ErrorReason::query_model_invalid, "query_model.output_key", ProblemKind::invalid_value);
    const auto declaration = declared.keys.find(output_key);
    if (declaration == declared.keys.end() || declaration->second->type() != link::ProgramValueType::model_response)
      return AdmissionAt(ErrorReason::query_model_invalid, "query_model.output_key", ProblemKind::unknown_reference);
    if (declaration->second->fields() == nullptr || declaration->second->fields()->size() == 0U)
      return AdmissionAt(ErrorReason::query_model_invalid, "query_model.output_key", ProblemKind::missing);
    auto numeric = NumericConfidence(*declaration->second);
    if (auto *refused = std::get_if<TypedError>(&numeric))
      return std::move(*refused);
    const bool thresholded = query.min_confidence.has_value() && *query.min_confidence != 0.0;
    if (thresholded && !std::get<bool>(numeric))
      return AdmissionAt(ErrorReason::query_model_invalid, "query_model.min_confidence", ProblemKind::invalid_value);
    const std::string mode = Text(Get(Get(found->second, "response_contract"), "response_mode"));
    const CanonicalValue &request = *Get(endpoint->second, "request_contract");
    const auto flag = [&request](const char *name) {
      const CanonicalValue *value = Get(request, name);
      return value != nullptr && value->is_bool() && value->as_bool();
    };
    if ((mode == "json_object" && !flag("supports_json_object")) ||
        (mode == "tool_call" && !flag("supports_response_tools")))
      return AdmissionAt(ErrorReason::query_model_invalid, "query_model", ProblemKind::unsupported);
    if (query.scene_attachment == link::AssistantQueryModelSceneAttachment::snapshot_image) {
      const std::string_view transport = JsonName(link::EnumNameImageTransport(
          query.scene_snapshot_transport.value_or(link::ImageTransport::inline_data_url)));
      bool listed = false;
      for (const auto &item : Copied(Get(request, "supported_image_transports")))
        listed = listed || Text(&item) == transport;
      if (!flag("supports_image_input") || !listed)
        return AdmissionAt(ErrorReason::query_model_invalid, "query_model.scene_snapshot_transport",
                           ProblemKind::unsupported);
    }
    // NOT HERE: `model_transport.validate_endpoint` (the model receiver's
    // site transport) and the durable audit sink (its M5 commit).
  }
  return std::nullopt;
}

std::variant<SimulationRunContext, TypedError> ReadSimulationRunContext(
    const link::ProgramDocument &program, const link::ProgramBindingDocument &binding,
    const link::SimulationScene *simulation_scene) {
  // program_simulation_port.py `_text`: bounded non-empty text without
  // whitespace or control characters.
  const auto text = [](const std::string_view value, const std::string &field) -> std::variant<std::string, TypedError> {
    const CanonicalValue checked{std::string(value)};
    if (!SimulationIdentifierText(&checked))
      return AdmissionAt(ErrorReason::simulation_dependency_invalid, field, ProblemKind::invalid_identifier);
    return std::string(value);
  };
  SimulationRunContext context;
  // `_declared_scene_resources`.
  if (const auto *rows = program.scene())
    for (flatbuffers::uoffset_t index = 0U; index < rows->size(); ++index) {
      const std::string label = "program.scene[" + std::to_string(index) + "]";
      auto id = text(View(rows->Get(index)->scene_resource_id()), label + ".scene_resource_id");
      if (auto *refused = std::get_if<TypedError>(&id))
        return std::move(*refused);
      if (!context.declared_scene_resources.insert(std::get<std::string>(id)).second)
        return AdmissionAt(ErrorReason::captured_binding_invalid, label + ".scene_resource_id", ProblemKind::duplicate);
    }
  // `_simulation_scene`: an object link to an undeclared object is ignored.
  if (simulation_scene != nullptr) {
    auto cell = text(View(simulation_scene->cell_frame_id()), "simulation_scene.cell_frame_id");
    if (auto *refused = std::get_if<TypedError>(&cell))
      return std::move(*refused);
    context.cell_frame_id = std::get<std::string>(std::move(cell));
    for (const link::SimulationSceneEntity *row : *simulation_scene->scene_entities()) {
      const std::string_view resource = View(row->scene_resource_id());
      if (!context.declared_scene_resources.contains(resource))
        continue;
      auto entity = text(View(row->entity()), "simulator entity");
      if (auto *refused = std::get_if<TypedError>(&entity))
        return std::move(*refused);
      context.scene_entities[std::string(resource)] = std::get<std::string>(std::move(entity));
    }
  }
  // `_target_frames`.
  for (const link::ProgramFrameBinding *row : *binding.frame_bindings()) {
    auto component = text(View(row->reference()->component_id()), "captured Program Binding frame component_id");
    if (auto *refused = std::get_if<TypedError>(&component))
      return std::move(*refused);
    auto frame = text(View(row->reference()->frame_id()), "captured Program Binding frame_id");
    if (auto *refused = std::get_if<TypedError>(&frame))
      return std::move(*refused);
    auto compiled = text(View(row->compiled_frame_name()), "captured Program Binding compiled_frame_name");
    if (auto *refused = std::get_if<TypedError>(&compiled))
      return std::move(*refused);
    if (!context.target_frames
             .emplace(std::pair{std::get<std::string>(std::move(component)), std::get<std::string>(std::move(frame))},
                      std::get<std::string>(std::move(compiled)))
             .second)
      return AdmissionAt(ErrorReason::captured_binding_invalid, "program_binding.frame_bindings",
                         ProblemKind::ambiguous_reference);
  }
  return context;
}

bool ScenarioHasSimulator(const link::ManagerGraphProjection *manager_graph) {
  if (manager_graph == nullptr)
    return false;
  for (const link::ControllableComponent *row : *manager_graph->cell_graph()->controllable_components())
    if (View(row->component_type_id()).starts_with(kSimulatorComponentTypePrefix))
      return true;
  return false;
}

std::variant<SimulationNeeds, TypedError> SimulationNeedsOf(const CatalogParameterRules &rules,
                                                           const link::ProgramDocument &program) {
  // `_simulation_node_requirements`, per node, from the catalog's rules.
  SimulationNeeds needs;
  std::optional<TypedError> refused;
  ForEachProgramNode(program, [&](const link::ProgramNode &node) {
    if (refused.has_value())
      return;
    const NodeKindRules *entry = rules.Kind(node.parameters_type());
    if (entry == nullptr || entry->capabilities.empty())
      return;
    // The parameters with the catalog defaults (a catalog-generic rule: its
    // members read as values once per run start).
    const params::Parameters parameters = NodeParametersOf(node);
    for (const CapabilityRequirement &requirement : entry->capabilities) {
      // The catalog's `when {parameter, equals}`.
      if (requirement.when_parameter.has_value()) {
        const auto current = params::MemberValue(parameters, *requirement.when_parameter);
        if (!current.has_value() || !Same(*current, requirement.when_equals))
          continue;
      }
      // OD-505 (73) R3: the catalog build gate (catalog.py
      // SIMULATOR_CELL_CAPABILITIES) admits only the simulator's own
      // cell-global capabilities for its owner.
      if (entry->execution.owner_api == "simulator.control" && requirement.scope == "cell_global")
        needs.simulator_node = true;
      if (requirement.scope != "target_binding")
        continue;
      const std::optional<CanonicalValue> selected =
          requirement.target_parameter.has_value() ? params::MemberValue(parameters, *requirement.target_parameter)
                                                   : std::nullopt;
      // OD-432: `target_item_field` names the target field of each item of
      // a list parameter (Set outputs); every item is a target.
      std::vector<const CanonicalValue *> targets;
      if (!requirement.target_item_field.empty()) {
        if (!selected.has_value() || !selected->is_array()) {
          refused = AdmissionAt(ErrorReason::simulation_dependency_invalid, "target", ProblemKind::wrong_type);
          return;
        }
        for (const auto &item : selected->as_array())
          targets.push_back(Get(item, requirement.target_item_field));
      } else {
        targets.push_back(selected.has_value() ? &*selected : nullptr);
      }
      for (const CanonicalValue *reference : targets) {
        if (reference == nullptr || !reference->is_object()) {
          refused = AdmissionAt(ErrorReason::simulation_dependency_invalid, "target", ProblemKind::wrong_type);
          return;
        }
        if (!NonEmptyText(Get(*reference, "component_id"), std::string::npos)) {
          refused = AdmissionAt(ErrorReason::simulation_dependency_invalid, "target.component_id",
                                ProblemKind::invalid_value);
          return;
        }
        std::string kind;
        std::string identity;
        if (Names(*reference) == std::set<std::string>{"component_id", "command_target_id"}) {
          kind = "target";
          identity = Text(Get(*reference, "command_target_id"));
        } else if (Names(*reference) == std::set<std::string>{"component_id", "signal_name"}) {
          kind = "signal";
          identity = Text(Get(*reference, "signal_name"));
        } else {
          refused = AdmissionAt(ErrorReason::simulation_dependency_invalid, "target", ProblemKind::unknown_member);
          return;
        }
        if (identity.empty()) {
          refused = AdmissionAt(ErrorReason::simulation_dependency_invalid, "target", ProblemKind::empty);
          return;
        }
        needs.references.emplace(kind, Text(Get(*reference, "component_id")), identity);
      }
    }
  });
  if (refused.has_value())
    return std::move(*refused);
  return needs;
}

std::optional<TypedError> RequireSimulatorDependency(const link::ProgramDocument &program,
                                                     const link::ProgramBindingDocument &binding,
                                                     const link::ManagerGraphProjection *manager_graph,
                                                     const std::string_view retained_bundle_id,
                                                     const std::string_view graph_revision) {
  // OD-427: the simulator owner is configured when the Scenario has a
  // simulator component (the runner's `--simulation-control-config`).
  const bool simulator_configured = ScenarioHasSimulator(manager_graph);
  auto read = SimulationNeedsOf(CatalogParameterRules::Build(), program);
  if (auto *refused = std::get_if<TypedError>(&read))
    return std::move(*refused);
  const auto &[simulator_node, references] = std::get<SimulationNeeds>(read);
  if (!simulator_node && references.empty())
    return std::nullopt;
  if (manager_graph == nullptr) {
    // Without the `manager_graph` read a simulator node cannot be judged; a
    // target-bound dependency is then not checked.
    if (simulator_node)
      return Admission(ErrorReason::simulation_dependency_graph_unavailable);
    return std::nullopt;
  }
  const link::ManagerGraphProjection &projection = *manager_graph;
  const link::ManagerSectionSource &source = *projection.source();
  if (View(projection.schema_version()) != "manyforge.manager_graph_projection.v2" || !source.available() ||
      source.freshness() != link::Freshness::fresh || source.known_gaps()->size() != 0U ||
      View(projection.retained_bundle_id()) != retained_bundle_id ||
      View(projection.graph_revision()) != graph_revision)
    return Admission(ErrorReason::simulation_dependency_graph_unavailable);
  const link::L2CellGraph &graph = *projection.cell_graph();
  if (View(graph.graph_revision()) != graph_revision)
    return Admission(ErrorReason::simulation_dependency_graph_unavailable);
  constexpr std::string_view kRosProfile = "manyforge.ros2_control_execution_runtime";
  const auto ros_profiles = [](const link::L2RuntimeUnit &unit)
      -> std::variant<const flatbuffers::Vector<flatbuffers::Offset<link::L2ControllerProfile>> *, TypedError> {
    if (unit.configuration() == nullptr)
      return AdmissionAt(ErrorReason::simulation_dependency_invalid, "runtime_units.configuration",
                         ProblemKind::missing);
    return unit.configuration()->controller_profiles();
  };
  using Profiles = const flatbuffers::Vector<flatbuffers::Offset<link::L2ControllerProfile>> *;
  std::optional<std::map<std::string, bool, std::less<>>> dependencies;
  const auto isaac = [&](const std::string_view component) -> std::variant<bool, TypedError> {
    if (!dependencies.has_value()) {
      const auto *published = projection.component_simulator_dependencies();
      if (published == nullptr)
        return AdmissionAt(ErrorReason::simulation_dependency_invalid, "component_simulator_dependencies",
                           ProblemKind::missing);
      std::map<std::string, bool, std::less<>> parsed;
      for (const link::ComponentSimulatorDependency *row : *published) {
        const std::string_view name = View(row->controllable_component_id());
        const std::string_view simulator = JsonName(link::EnumNameSimulatorKind(row->simulator()));
        if (name.empty() || parsed.contains(name) || (simulator != "none" && simulator != "isaac"))
          return AdmissionAt(ErrorReason::simulation_dependency_invalid, "component_simulator_dependencies",
                             ProblemKind::invalid_value);
        parsed.emplace(std::string(name), simulator == "isaac");
      }
      std::set<std::string, std::less<>> profiled;
      for (const link::L2RuntimeUnit *unit : *graph.runtime_units()) {
        if (View(unit->runtime_profile_id()) != kRosProfile)
          continue;
        auto profiles = ros_profiles(*unit);
        if (auto *problem = std::get_if<TypedError>(&profiles))
          return std::move(*problem);
        for (const link::L2ControllerProfile *profile : *std::get<Profiles>(profiles))
          profiled.insert(profile->controllable_component_id()->str());
      }
      std::set<std::string, std::less<>> named;
      for (const auto &[name, simulator] : parsed) {
        static_cast<void>(simulator);
        named.insert(name);
      }
      if (named != profiled)
        return AdmissionAt(ErrorReason::simulation_dependency_invalid, "component_simulator_dependencies",
                           ProblemKind::mismatch);
      dependencies = std::move(parsed);
    }
    const auto found = dependencies->find(component);
    if (found == dependencies->end())
      return AdmissionAt(ErrorReason::simulation_dependency_invalid, component, ProblemKind::unknown_reference);
    return found->second;
  };
  const auto components_of = [&graph](const std::string_view component) {
    std::vector<const link::ControllableComponent *> matches;
    for (const link::ControllableComponent *row : *graph.controllable_components())
      if (View(row->controllable_component_id()) == component)
        matches.push_back(row);
    return matches;
  };
  const TypedError unavailable =
      Admission(ErrorReason::required_simulator_unavailable);
  if (simulator_node) {
    // CELL_GLOBAL means the actual applied cell, not unused Program roles.
    bool eligible = false;
    std::set<std::string, std::less<>> seen;
    for (const link::L2RuntimeUnit *unit : *graph.runtime_units()) {
      if (View(unit->runtime_profile_id()) != kRosProfile)
        continue;
      auto profiles = ros_profiles(*unit);
      if (auto *problem = std::get_if<TypedError>(&profiles))
        return std::move(*problem);
      for (const link::L2ControllerProfile *profile : *std::get<Profiles>(profiles)) {
        const std::string_view name = View(profile->controllable_component_id());
        const auto matches = components_of(name);
        bool owned = false;
        if (matches.size() == 1U)
          for (const flatbuffers::String *unit_id : *matches.front()->runtime_unit_ids())
            owned = owned || unit_id->string_view() == View(unit->runtime_unit_id());
        if (seen.contains(name) || matches.size() != 1U || !owned)
          return AdmissionAt(ErrorReason::simulation_dependency_invalid, "runtime_units", ProblemKind::invalid_value);
        seen.emplace(name);
        auto depends = isaac(name);
        if (auto *problem = std::get_if<TypedError>(&depends))
          return std::move(*problem);
        eligible = eligible || std::get<bool>(depends);
      }
    }
    if (!(eligible && simulator_configured))
      return unavailable;
    return std::nullopt;
  }
  std::set<std::string, std::less<>> selected;
  for (const auto &[kind, component, identity] : references) {
    std::pair<std::string, std::string> target_identity;
    if (kind == "signal") {
      std::vector<const link::ProgramBindingSignal *> matches;
      for (const link::ProgramBindingSignal *row : *binding.signal_bindings())
        if (View(row->reference()->component_id()) == component && View(row->reference()->signal_name()) == identity)
          matches.push_back(row);
      if (matches.size() != 1U)
        return AdmissionAt(ErrorReason::simulation_dependency_invalid, "program_binding.signal_bindings",
                           ProblemKind::ambiguous_reference);
      target_identity = {Own(matches.front()->target()->component_id()),
                         Own(matches.front()->target()->command_target_id())};
    } else {
      target_identity = {component, identity};
    }
    if (target_identity.first != component)
      return AdmissionAt(ErrorReason::simulation_dependency_invalid, "program_binding.signal_bindings",
                         ProblemKind::mismatch);
    std::size_t matched = 0U;
    for (const link::ProgramTargetBinding *row : *binding.target_bindings())
      if (View(row->target()->component_id()) == target_identity.first &&
          View(row->target()->command_target_id()) == target_identity.second)
        ++matched;
    if (matched != 1U)
      return AdmissionAt(ErrorReason::simulation_dependency_invalid, "program_binding.target_bindings",
                         ProblemKind::ambiguous_reference);
    std::size_t owners = 0U;
    for (const link::ProgramComponentBinding *row : *binding.component_bindings())
      if (View(row->component_id()) == component)
        ++owners;
    if (owners != 1U || !NonEmptyText(target_identity.second, std::string::npos))
      return AdmissionAt(ErrorReason::simulation_dependency_invalid, "program_binding.component_bindings",
                         ProblemKind::mismatch);
    selected.insert(component);
  }
  // A provider-only I/O component has no controller profile and no
  // simulator row; its component state gates it.
  std::set<std::string, std::less<>> io_providers;
  for (const link::ControlDomain *domain : *graph.control_domains())
    if (domain->kind().has_value() && *domain->kind() == link::ControlDomainKind::provider) {
      if (domain->provider() == nullptr)
        return AdmissionAt(ErrorReason::simulation_dependency_invalid, "control_domains", ProblemKind::invalid_value);
      io_providers.insert(domain->provider()->controllable_component_id()->str());
    }
  for (const link::ControlBinding *row : *graph.control_bindings())
    if (const auto found = io_providers.find(View(row->controllable_component_id())); found != io_providers.end())
      io_providers.erase(found);
  bool required = false;
  for (const auto &component : selected) {
    const auto matches = components_of(component);
    if (matches.size() != 1U)
      return AdmissionComponent(ErrorReason::simulation_dependency_not_current, component);
    const auto &unit_ids = *matches.front()->runtime_unit_ids();
    std::set<std::string_view> distinct;
    bool valid = unit_ids.size() != 0U;
    for (const flatbuffers::String *unit_id : unit_ids)
      valid = valid && NonEmptyText(unit_id->string_view(), std::string::npos) &&
              distinct.insert(unit_id->string_view()).second;
    if (!valid)
      return AdmissionAt(ErrorReason::simulation_dependency_invalid, component, ProblemKind::invalid_value);
    bool seen_profile = false;
    for (const flatbuffers::String *unit_id : unit_ids) {
      std::vector<const link::L2RuntimeUnit *> unit_matches;
      for (const link::L2RuntimeUnit *unit : *graph.runtime_units())
        if (unit->runtime_unit_id()->string_view() == unit_id->string_view())
          unit_matches.push_back(unit);
      if (unit_matches.size() != 1U)
        return AdmissionComponent(ErrorReason::simulation_dependency_not_current, component);
      const link::L2RuntimeUnit &unit = *unit_matches.front();
      const std::string_view profile_id = View(unit.runtime_profile_id());
      if (profile_id.empty())
        return AdmissionAt(ErrorReason::simulation_dependency_invalid, component, ProblemKind::missing);
      if (profile_id != kRosProfile || io_providers.contains(component))
        continue;
      auto profiles = ros_profiles(unit);
      if (auto *problem = std::get_if<TypedError>(&profiles))
        return std::move(*problem);
      std::size_t profile_matches = 0U;
      for (const link::L2ControllerProfile *profile : *std::get<Profiles>(profiles))
        if (View(profile->controllable_component_id()) == component)
          ++profile_matches;
      // A no-output pneumatic tool is lane-free: no controller profile.
      if (profile_matches == 0U) {
        bool lane_free = false;
        if (const auto *grippers = unit.configuration()->gripper_target_configurations())
          for (const link::L2GripperTargetConfiguration *row : *grippers)
            lane_free = lane_free || (View(row->controllable_component_id()) == component &&
                                      row->actuation_kind() == link::GripperActuationKind::pneumatic &&
                                      (row->output_mode() == link::GripperOutputMode::none ||
                                       row->pneumatic_io_present()));
        if (lane_free)
          continue;
      }
      if (profile_matches != 1U || seen_profile)
        return AdmissionAt(ErrorReason::simulation_dependency_invalid, component, ProblemKind::cardinality);
      seen_profile = true;
      auto depends = isaac(component);
      if (auto *problem = std::get_if<TypedError>(&depends))
        return std::move(*problem);
      required = required || std::get<bool>(depends);
    }
  }
  // OD-427: a component that runs on Isaac needs no simulator component; it
  // needed the runner's simulator owner configured, and every launcher
  // configured it, so it is never refused for it.
  static_cast<void>(required);
  return std::nullopt;
}

// ===========================================================================
// The captured binding.
// ===========================================================================

std::variant<std::unique_ptr<ProgramBindingView>, TypedError> ProgramBindingView::Read(
    const link::ProgramBindingDocument &binding, const link::TargetsReply *targets,
    const std::uint64_t claim_generation) {
  std::unique_ptr<ProgramBindingView> view(new ProgramBindingView());
  const auto refuse = [](const std::string_view path, const ProblemKind problem) {
    link::ValidationProblemIn finding;
    finding.path = path;
    finding.problem = problem;
    link::ErrorDetailsProgramNodeIn details;
    details.problem = &finding;
    return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::binding_unreadable, details);
  };
  view->claim_generation_ = claim_generation;
  view->identity_ = {Own(binding.program_revision()), Own(binding.program_binding_id()),
                     Own(binding.graph_revision()), Own(binding.retained_bundle_id())};
  for (const link::ProgramFrameBinding *row : *binding.frame_bindings()) {
    const std::string component = Own(row->reference()->component_id());
    const std::string frame = Own(row->reference()->frame_id());
    if (component.empty() || frame.empty())
      return refuse("program_binding.frame_bindings", ProblemKind::missing);
    if (!NonEmptyText(View(row->model_instance_id())))
      return refuse("program_binding.frame_bindings.model_instance_id", ProblemKind::empty);
    ++view->frame_references_[{component, frame}];
    view->component_frames_[{component, frame}] =
        SceneCommitComponentFrame{component, frame, Own(row->model_instance_id())};
  }
  for (const link::ProgramCollisionBodyBinding *row : *binding.collision_body_bindings()) {
    const std::string component = Own(row->reference()->component_id());
    const std::string body = Own(row->reference()->collision_body_id());
    ++view->body_references_[{component, body}];
    view->component_bodies_[component].insert(body);
  }
  for (const link::ProgramTargetBinding *row : *binding.target_bindings()) {
    Pair key{Own(row->target()->component_id()), Own(row->target()->command_target_id())};
    if (key.first.empty() || key.second.empty())
      return refuse("program_binding.target_bindings", ProblemKind::empty);
    TargetRow target;
    for (const link::ProgramCapabilityBinding *capability : *row->capability_bindings()) {
      std::optional<CommandSchema> schema;
      if (const auto *named = capability->command_schema())
        schema = CommandSchema{Own(named->command_schema_id()), Own(named->command_schema_revision())};
      if (!target.capabilities.emplace(Own(capability->capability_id()), std::move(schema)).second)
        return refuse("program_binding.target_bindings.capability_bindings", ProblemKind::duplicate);
    }
    target.pneumatic = row->pneumatic_io() != nullptr;
    for (const link::FrameReference *frame : *row->frame_references())
      if (View(frame->component_id()) == key.first && view->component_frames_.contains({key.first, Own(frame->frame_id())}))
        target.frames.insert(Own(frame->frame_id()));
    for (const link::ComponentBodyRef *body : *row->collision_body_references())
      if (View(body->component_id()) == key.first &&
          view->component_bodies_[key.first].contains(View(body->collision_body_id())))
        target.bodies.insert(Own(body->collision_body_id()));
    if (!view->targets_.emplace(std::move(key), std::move(target)).second)
      return refuse("program_binding.target_bindings", ProblemKind::duplicate);
  }
  for (const link::ProgramBindingSignal *row : *binding.signal_bindings()) {
    Pair key{Own(row->reference()->component_id()), Own(row->reference()->signal_name())};
    if (!view->signals_.emplace(std::move(key), Signal{Own(row->value_type()), row->direction(),
                                                       row->transition_capability()})
             .second)
      return refuse("program_binding.signal_bindings", ProblemKind::duplicate);
  }
  if (const auto *sliders = binding.collision_rule_spring_sliders())
    for (const link::ProgramSpringSliderBinding *row : *sliders) {
      SpringSlider slider;
      for (const double value : *row->axis())
        slider.axis.push_back(value);
      slider.max_compression_step_m = row->max_compression_step_m();
      slider.stroke_m = row->stroke_m();
      view->spring_sliders_[{Own(row->body()->component_id()), Own(row->body()->collision_body_id())}] =
          std::move(slider);
    }
  view->ReadTargets(targets);
  return view;
}

void ProgramBindingView::ReadTargets(const link::TargetsReply *targets) {
  // The host's `targets` read at run start: the cell, then what the gripper
  // descriptors (`_gripper_descriptor`) and the Stop chains
  // (`_interrupt_stop_chains`) read of it, once.
  if (targets != nullptr) {
    cell_id_ = Own(targets->identity()->cell_id());
  }
  targets_current_ = targets != nullptr &&
                     View(targets->identity()->graph_revision()) == identity_.expected_graph_revision &&
                     View(targets->identity()->retained_bundle_id()) == identity_.expected_retained_bundle_id &&
                     View(targets->targets()->schema_version()) == "manyforge.execution_targets.v5";
  for (const auto &[key, row] : targets_)
    if (const auto capability = row.capabilities.find("tool.gripper.command");
        capability != row.capabilities.end() && capability->second.has_value() && !capability->second->id.empty() &&
        !capability->second->revision.empty())
      gripper_descriptors_.emplace(key, ReadDescriptor(targets, key, *capability->second, row.pneumatic));
  if (!targets_current_)
    return;
  for (const link::TargetComponent *component : *targets->targets()->components())
    for (const link::ExecutionTarget *row : *component->targets()) {
      StopChainRow chain;
      chain.motion = row->presentation() == link::TargetPresentation::motion;
      const link::TargetCommandDescriptor *command = row->command();
      if (command != nullptr && command->stop_response_error() == nullptr && command->stop_response() != nullptr) {
        const CanonicalValue response = ValueOf(command->stop_response());
        const CanonicalValue *binding_id = Get(response, "control_binding_id");
        const CanonicalValue *binding_revision = Get(response, "control_binding_revision");
        const CanonicalValue *stages = Get(response, "stages");
        if (binding_id != nullptr && binding_id->is_string() && binding_revision != nullptr &&
            binding_revision->is_string() && stages != nullptr &&
            stages->is_array() && !stages->as_array().empty()) {
          std::vector<std::string> ids;
          std::set<std::string> seen;
          bool valid = true;
          for (const auto &stage : stages->as_array()) {
            const CanonicalValue *id = Get(stage, "stage_id");
            valid = valid && id != nullptr && id->is_string() && !id->as_string().empty() &&
                    seen.insert(id->as_string()).second;
            if (valid)
              ids.push_back(id->as_string());
          }
          chain.control_binding_id = binding_id->as_string();
          chain.control_binding_revision = binding_revision->as_string();
          if (valid)
            chain.stages = std::move(ids);
        }
      }
      stop_chains_[{Own(component->controllable_component_id()), Own(row->command_target_id()),
                    Own(row->operation_capability_id())}]
          .push_back(std::move(chain));
    }
}

std::variant<ProgramBindingView::GripperDescriptor, NodeFailure> ProgramBindingView::ReadDescriptor(
    const link::TargetsReply *targets, const Pair &target, const CommandSchema &schema, const bool pneumatic) const {
  // `_gripper_descriptor`: the bound target's retained configuration, from
  // the host's `targets` read at run start.
  if (targets == nullptr || View(targets->identity()->graph_revision()) != identity_.expected_graph_revision ||
      View(targets->identity()->retained_bundle_id()) != identity_.expected_retained_bundle_id)
    return Port(ErrorReason::deployment_mismatch, "targets.identity", ProblemKind::mismatch);
  if (View(targets->targets()->schema_version()) != "manyforge.execution_targets.v5")
    return Port(ErrorReason::gripper_preset_invalid, "targets.targets.schema_version",
                ProblemKind::version_unsupported);
  std::vector<const link::TargetComponent *> components;
  for (const link::TargetComponent *row : *targets->targets()->components())
    if (View(row->controllable_component_id()) == target.first)
      components.push_back(row);
  if (components.size() != 1U)
    return Port(ErrorReason::gripper_preset_invalid, "targets.targets.components", ProblemKind::cardinality);
  std::vector<const link::ExecutionTarget *> rows;
  for (const link::ExecutionTarget *row : *components.front()->targets())
    if (View(row->command_target_id()) == target.second &&
        View(row->operation_capability_id()) == "tool.gripper.command")
      rows.push_back(row);
  if (rows.size() != 1U || rows.front()->presentation() != link::TargetPresentation::gripper)
    return Port(ErrorReason::gripper_preset_invalid, "targets.targets.command_targets", ProblemKind::cardinality);
  const link::TargetCommandDescriptor *command = rows.front()->command();
  if (command == nullptr)
    return Port(ErrorReason::gripper_preset_invalid, "gripper_descriptor", ProblemKind::missing);
  const CanonicalValue row = ValueOf(command->target_descriptor());
  if (!row.is_object())
    return Port(ErrorReason::gripper_preset_invalid, "gripper_descriptor", ProblemKind::wrong_type);
  const CanonicalValue *contracts = Get(row, "contracts");
  const CanonicalValue wanted_target(
      Object{{"component_id", Str(target.first)}, {"command_target_id", Str(target.second)}});
  const CanonicalValue bound_schema(
      Object{{"command_schema_id", Str(schema.id)}, {"command_schema_revision", Str(schema.revision)}});
  const CanonicalValue *descriptor_target = Get(row, "target");
  const CanonicalValue *contract_schema = Get(contracts, "command_schema");
  if (Text(Get(row, "schema_version")) != "manyforge.manual_control_gripper_descriptor.v5" ||
      Text(Get(row, "controllable_component_id")) != target.first ||
      Text(Get(row, "command_target_id")) != target.second || descriptor_target == nullptr ||
      !Same(*descriptor_target, wanted_target) || Text(Get(row, "source_kind")) != "model_role" ||
      View(command->command_schema_id()) != schema.id || View(command->command_schema_revision()) != schema.revision ||
      contract_schema == nullptr || !Same(*contract_schema, bound_schema))
    return Port(ErrorReason::gripper_preset_invalid, "gripper_descriptor", ProblemKind::mismatch);

  GripperDescriptor gripper;
  // Nulls are the existing explicitly unconfigured legacy descriptor, never
  // an inferred pneumatic kind. Missing fields are not that class.
  constexpr std::string_view kSemantics[] = {"actuation_kind", "output_mode", "completion_policy",
                                             "grasp_confirmation_policy", "command_duration_s"};
  for (const std::string_view field : kSemantics)
    if (Get(row, field) == nullptr)
      return Port(ErrorReason::gripper_preset_invalid, "gripper_descriptor." + std::string(field),
                  ProblemKind::missing);
  const CanonicalValue *actuation = Get(row, "actuation_kind");
  const CanonicalValue *output = Get(row, "output_mode");
  const CanonicalValue *completion = Get(row, "completion_policy");
  const CanonicalValue *confirmation = Get(row, "grasp_confirmation_policy");
  const CanonicalValue *duration = Get(row, "command_duration_s");
  if (actuation->is_null() && output->is_null() && completion->is_null() && confirmation->is_null()) {
    if (!duration->is_null())
      return Port(ErrorReason::gripper_preset_invalid, "gripper_descriptor.command_duration_s",
                  ProblemKind::invalid_value);
  } else {
    // The complete configured output semantics (the v5 mode-policy matrix);
    // a commanded pneumatic output with no output completion needs its
    // captured pneumatic route.
    const auto is = [](const CanonicalValue *value, const std::string_view text) {
      return value->is_string() && value->as_string() == text;
    };
    const bool position = is(actuation, "position_commanded") && is(output, "commanded") &&
                          is(completion, "goal_fenced_target_reached") &&
                          is(confirmation, "binding_feedback_required");
    const bool pneumatic_semantics =
        is(actuation, "pneumatic") && is(confirmation, "not_required") &&
        ((is(output, "commanded") && is(completion, "output_delivery")) ||
         (is(output, "none") && is(completion, "no_output")) ||
         (is(output, "commanded") && is(completion, "no_output") && pneumatic));
    if (!position && !pneumatic_semantics)
      return Port(ErrorReason::gripper_preset_invalid, "gripper_descriptor", ProblemKind::invalid_value);
    auto dwell = Number(duration, "gripper_descriptor.command_duration_s");
    if (auto *failure = std::get_if<NodeFailure>(&dwell))
      return std::move(*failure);
    if (std::get<double>(dwell) < 0.0 || (position && std::get<double>(dwell) == 0.0))
      return Port(ErrorReason::gripper_preset_invalid, "gripper_descriptor.command_duration_s",
                  ProblemKind::invalid_value);
    gripper.default_dwell_s = std::get<double>(dwell);
  }
  auto lower = Number(Get(row, "min_position"), "gripper_descriptor.min_position");
  auto upper = Number(Get(row, "max_position"), "gripper_descriptor.max_position");
  if (auto *failure = std::get_if<NodeFailure>(&lower))
    return std::move(*failure);
  if (auto *failure = std::get_if<NodeFailure>(&upper))
    return std::move(*failure);
  const std::string coordinate = Text(Get(row, "coordinate_kind"));
  const std::string unit = Text(Get(row, "unit"));
  if (std::get<double>(lower) > std::get<double>(upper) ||
      !((coordinate == "angular_rad" && unit == "rad") || (coordinate == "linear_m" && unit == "m")))
    return Port(ErrorReason::gripper_preset_invalid, "gripper_descriptor", ProblemKind::invalid_value);
  gripper.min_position = std::get<double>(lower);
  gripper.max_position = std::get<double>(upper);
  // `_named_gripper_position` of the open and closed aliases. An alias that
  // does not resolve keeps the runner's refusal, for a node that names it.
  const CanonicalValue *presets = Get(row, "named_presets");
  for (const char *alias : {"open", "closed"}) {
    const auto resolved = [&]() -> std::variant<intent::CoordinatePosition, std::string> {
      if (actuation->is_null())
        return std::string("gripper preset has no complete configured output semantics");
      const CanonicalValue *reference = Get(row, std::string(alias) + "_state_ref");
      if (!NonEmptyText(reference))
        return std::string("gripper state reference must be bounded non-empty text");
      if (presets == nullptr || !presets->is_array())
        return std::string("named gripper presets must be a sequence");
      std::vector<const CanonicalValue *> matches;
      for (const auto &preset : presets->as_array()) {
        if (!preset.is_object())
          return std::string("named gripper preset must be a mapping");
        if (Text(Get(preset, "name")) == reference->as_string())
          matches.push_back(&preset);
      }
      if (matches.size() != 1U)
        return std::string("gripper alias has no unique configured model preset");
      auto master = Number(Get(*matches.front(), "master_position"),
                           "gripper_descriptor.named_presets.master_position");
      if (auto *failure = std::get_if<NodeFailure>(&master))
        return std::string(failure->code());
      const double value = std::get<double>(master);
      if (value < gripper.min_position || value > gripper.max_position)
        return std::string("gripper preset is outside its retained limits");
      if (coordinate == "angular_rad")
        return intent::CoordinatePosition(intent::AngularPosition{value});
      return intent::CoordinatePosition(intent::LinearPosition{value});
    }();
    if (const auto *position = std::get_if<intent::CoordinatePosition>(&resolved))
      gripper.named_positions.emplace(alias, *position);
    else
      gripper.named_refusals.emplace(alias, std::get<std::string>(resolved));
  }
  return gripper;
}

std::variant<TargetBinding, NodeFailure> ProgramBindingView::Target(
    const std::optional<params::TargetReference> &reference) const {
  if (!reference.has_value())
    return Port(ErrorReason::binding_invalid, "target", ProblemKind::missing);
  if (!NonEmptyText(reference->component_id))
    return Port(ErrorReason::binding_invalid, "target.component_id", ProblemKind::empty);
  if (!NonEmptyText(reference->command_target_id))
    return Port(ErrorReason::binding_invalid, "target.command_target_id", ProblemKind::empty);
  const auto found = targets_.find({reference->component_id, reference->command_target_id});
  if (found == targets_.end())
    return Port(ErrorReason::binding_invalid, "target", ProblemKind::unknown_reference);
  TargetBinding target;
  target.component_id = reference->component_id;
  target.command_target_id = reference->command_target_id;
  for (const auto &[capability, schema] : found->second.capabilities) {
    static_cast<void>(schema);
    target.capabilities.insert(capability);
  }
  return target;
}

std::optional<NodeFailure> ProgramBindingView::RequireReference(const std::map<Pair, std::size_t> &counts,
                                                                const std::string_view component,
                                                                const std::string_view local,
                                                                const std::string_view field) {
  const auto found = counts.find({std::string(component), std::string(local)});
  const std::size_t matches = found == counts.end() ? 0U : found->second;
  if (matches == 0U)
    return Port(ErrorReason::binding_invalid, field, ProblemKind::missing);
  if (matches != 1U)
    return Port(ErrorReason::binding_invalid, field, ProblemKind::ambiguous_reference);
  return std::nullopt;
}

std::variant<intent::MotionReference, NodeFailure> ProgramBindingView::Frame(const params::PoseFrameRef &frame,
                                                                             const std::string_view field) const {
  const std::string at(field);
  if (std::holds_alternative<params::CellFrameReference>(frame.value))
    return intent::MotionReference(intent::CellFrameReference{});
  if (const auto *resource = std::get_if<params::SceneResourceReference>(&frame.value)) {
    if (!NonEmptyText(resource->scene_resource_id))
      return Port(ErrorReason::binding_invalid, at + ".scene_resource_id", ProblemKind::invalid_value);
    return intent::MotionReference(intent::SceneResourceReference{resource->scene_resource_id});
  }
  const params::FrameReference &reference = std::get<params::ComponentFrameReference>(frame.value).frame;
  if (auto refused = RequireReference(frame_references_, reference.component_id, reference.frame_id, field))
    return std::move(*refused);
  if (!NonEmptyText(reference.component_id))
    return Port(ErrorReason::binding_invalid, at + ".frame.component_id", ProblemKind::invalid_value);
  if (!NonEmptyText(reference.frame_id))
    return Port(ErrorReason::binding_invalid, at + ".frame.frame_id", ProblemKind::invalid_value);
  return intent::MotionReference(intent::ComponentFrameReference{{reference.component_id, reference.frame_id}});
}

bool ProgramBindingView::IsBaseFrame(const std::optional<params::PoseFrameRef> &frame,
                                     const std::optional<params::FrameReference> &base_frame) const {
  if (!frame.has_value())
    return true;
  const auto *named = std::get_if<params::ComponentFrameReference>(&frame->value);
  return named != nullptr && base_frame.has_value() && named->frame == *base_frame;
}

std::optional<NodeFailure> ProgramBindingView::RequireCapturedFrame(const std::optional<params::FrameReference> &frame,
                                                                    const std::string_view field) const {
  if (!frame.has_value())
    return Port(ErrorReason::binding_invalid, field, ProblemKind::missing);
  return RequireReference(frame_references_, frame->component_id, frame->frame_id, field);
}

std::variant<std::optional<intent::MotionReference>, NodeFailure> ProgramBindingView::MotionReference(
    const std::optional<params::MotionReferenceParameter> &value,
    const std::optional<params::FrameReference> &base_frame, const std::string_view field) const {
  using Reference = std::optional<intent::MotionReference>;
  const std::string at(field);
  if (!value.has_value())
    return Reference();
  if (std::holds_alternative<params::CellFrameReference>(value->value))
    return Reference(intent::CellFrameReference{});
  if (const auto *frame = std::get_if<params::ComponentFrameReference>(&value->value)) {
    if (auto refused = RequireReference(frame_references_, frame->frame.component_id, frame->frame.frame_id, field))
      return std::move(*refused);
    if (!NonEmptyText(frame->frame.component_id))
      return Port(ErrorReason::binding_invalid, at + ".frame.component_id", ProblemKind::invalid_value);
    if (!NonEmptyText(frame->frame.frame_id))
      return Port(ErrorReason::binding_invalid, at + ".frame.frame_id", ProblemKind::invalid_value);
    return Reference(intent::ComponentFrameReference{{frame->frame.component_id, frame->frame.frame_id}});
  }
  if (const auto *body = std::get_if<params::ComponentBodyReference>(&value->value)) {
    if (auto refused = RequireReference(body_references_, body->body.component_id, body->body.collision_body_id, field))
      return std::move(*refused);
    if (!NonEmptyText(body->body.component_id))
      return Port(ErrorReason::binding_invalid, at + ".body.component_id", ProblemKind::invalid_value);
    if (!NonEmptyText(body->body.collision_body_id))
      return Port(ErrorReason::binding_invalid, at + ".body.collision_body_id", ProblemKind::invalid_value);
    return Reference(intent::ComponentBodyReference{{body->body.component_id, body->body.collision_body_id}});
  }
  if (const auto *resource = std::get_if<params::SceneResourceReference>(&value->value)) {
    if (!NonEmptyText(resource->scene_resource_id))
      return Port(ErrorReason::binding_invalid, at + ".scene_resource_id", ProblemKind::invalid_value);
    return Reference(intent::SceneResourceReference{resource->scene_resource_id});
  }
  if (const auto *runtime = std::get_if<params::RuntimeObjectReference>(&value->value)) {
    if (!NonEmptyText(runtime->runtime_object_id))
      return Port(ErrorReason::binding_invalid, at + ".runtime_object_id", ProblemKind::invalid_value);
    return Reference(intent::RuntimeObjectReference{runtime->runtime_object_id});
  }
  // A reference pose is the moving robot's base frame by contract.
  const params::MotionPose &pose = std::get<params::MotionReferenceParameterPose>(value->value).pose;
  if (!IsBaseFrame(pose.frame_ref, base_frame))
    return Port(ErrorReason::binding_invalid, at + ".pose.frame_ref", ProblemKind::mismatch);
  auto checked = CheckedPose(pose.position_m, pose.orientation, at + ".pose");
  if (auto *failure = std::get_if<NodeFailure>(&checked))
    return std::move(*failure);
  return Reference(intent::PoseReference{IntentPose(std::get<PoseParts>(checked))});
}

namespace {

/// One authored selection (a Scene object read from the blackboard already
/// resolved to its id by the node).
[[nodiscard]] intent::CollisionRuleSelection SelectionOf(const params::CollisionRuleSelectionParameter &selection) {
  return std::visit(
      [](const auto &arm) -> intent::CollisionRuleSelection {
        using Arm = std::remove_cvref_t<decltype(arm)>;
        if constexpr (std::is_same_v<Arm, params::CollisionRuleComponentSelection>)
          return intent::CollisionRuleComponentSelection{arm.component_id};
        else if constexpr (std::is_same_v<Arm, params::CollisionRuleCollisionBodySelection>)
          return intent::CollisionRuleCollisionBodySelection{arm.component_id, arm.collision_body_id};
        else if constexpr (std::is_same_v<Arm, params::CollisionRuleLinkSelection>)
          return intent::CollisionRuleLinkSelection{arm.component_id, arm.link};
        else if constexpr (std::is_same_v<Arm, params::CollisionRuleAttachedObjectSelection>)
          return intent::CollisionRuleAttachedObjectSelection{arm.component_id, arm.collision_body_role_id};
        else if constexpr (std::is_same_v<Arm, params::CollisionRuleSceneObjectsSelection>)
          return intent::CollisionRuleSceneObjectsSelection{};
        else if constexpr (std::is_same_v<Arm, params::CollisionRuleSelectionParameterSceneObject>)
          return intent::CollisionRuleSceneObjectSelection{arm.scene_resource_id.value_or(std::string())};
        else
          return intent::CollisionRuleActiveTcpContactBodiesSelection{};
      },
      selection.value);
}

[[nodiscard]] std::vector<intent::CollisionRuleSelection> SelectionsOf(
    const std::optional<std::vector<params::CollisionRuleSelectionParameter>> &selections) {
  std::vector<intent::CollisionRuleSelection> out;
  if (selections.has_value())
    for (const auto &selection : *selections)
      out.push_back(SelectionOf(selection));
  return out;
}

/// An authored contact's members (a spring slider row's: its
/// `end_from_fraction`).
[[nodiscard]] intent::CollisionContactRule ContactOf(const std::optional<params::CollisionRuleContactParameter> &contact) {
  if (!contact.has_value())
    return {};
  return {contact->max_penetration_m, contact->end_from_fraction, contact->max_compression_step_m, std::nullopt};
}

/// collision_rules.py `sent_collision_rules` of one row (a move's or a
/// sequence leg's): its selections and its one value, a release with every
/// default spelled out (`release_with_defaults`).
template <class Row>
[[nodiscard]] intent::CollisionRule Sent(const Row &row) {
  intent::CollisionRule rule;
  rule.rule_id = row.rule_id;
  if (row.a.has_value()) {
    rule.a = SelectionsOf(row.a);
    rule.b = SelectionsOf(row.b);
  }
  if (row.clearance_m.has_value()) {
    rule.clearance_m = row.clearance_m;
  } else if (row.contact.has_value()) {
    rule.contact = ContactOf(row.contact);
  } else {
    const params::CollisionRuleReleaseParameter release = row.release.value_or(params::CollisionRuleReleaseParameter{});
    const link::ContactReleaseEvidenceMode evidence =
        release.release_evidence_mode.value_or(link::ContactReleaseEvidenceMode::signed_penetration);
    const bool signed_mode = evidence != link::ContactReleaseEvidenceMode::binary_contact;
    rule.release = intent::CollisionReleaseRule{evidence,
                                                release.enforce_max_start_penetration.value_or(signed_mode),
                                                release.max_start_penetration_m.value_or(0.0),
                                                release.release_tolerance_m.value_or(signed_mode ? 1e-5 : 0.0),
                                                release.min_release_progress_m.value_or(0.0),
                                                release.require_separation_by_end.value_or(true),
                                                release.require_strictly_decreasing_penetration.value_or(signed_mode),
                                                release.allow_recontact.value_or(false)};
  }
  return rule;
}

}  // namespace

intent::CollisionRule SentCollisionRule(const params::CollisionRuleParameter &row) { return Sent(row); }

namespace {

/// The rows of a move or of one sequence leg, as the motion sends them: a
/// spring slider row (OD-371) takes the slider's body and the objects it
/// carries against `b`, the slider's stroke, step and axis joining the
/// authored contact (its `end_from_fraction` only).
template <class Row, class Sliders, class Keep>
[[nodiscard]] std::variant<std::vector<intent::CollisionRule>, NodeFailure> SentRules(
    const std::span<const Row> rules, const Sliders &sliders, const Keep &keep) {
  std::vector<intent::CollisionRule> sent;
  for (std::size_t at = 0U; at < rules.size(); ++at) {
    const Row &row = rules[at];
    if (!keep(row))
      continue;
    if (!row.spring_slider.has_value()) {
      sent.push_back(Sent(row));
      continue;
    }
    const std::string &component = row.spring_slider->component_id;
    const std::string &element = row.spring_slider->element_id;
    const auto found = sliders.find({component, element});
    if (found == sliders.end())
      return Port(ErrorReason::binding_invalid, "collision_rules[" + std::to_string(at) + "].spring_slider",
                  ProblemKind::unknown_reference);
    intent::CollisionRule rule;
    rule.rule_id = row.rule_id;
    rule.a = std::vector<intent::CollisionRuleSelection>{
        intent::CollisionRuleCollisionBodySelection{component, element},
        intent::CollisionRuleAttachedObjectSelection{component, element}};
    rule.b = SelectionsOf(row.b);
    intent::CollisionContactRule contact = ContactOf(row.contact);
    contact.max_penetration_m = found->second.stroke_m;
    contact.max_compression_step_m = found->second.max_compression_step_m;
    contact.spring_group = intent::CollisionSpringGroup{component, element, found->second.axis};
    rule.contact = std::move(contact);
    sent.push_back(std::move(rule));
  }
  return sent;
}

}  // namespace

std::variant<std::vector<intent::CollisionRule>, NodeFailure> ProgramBindingView::CollisionRules(
    const std::span<const params::CollisionRuleParameter> rules) const {
  // collision_rules.py `sent_collision_rules` of a move's rows (the row
  // shape and literals checked at Apply; a sourced value by the catalog).
  return SentRules(rules, spring_sliders_, [](const params::CollisionRuleParameter &) { return true; });
}

std::variant<std::vector<intent::CollisionRule>, NodeFailure> ProgramBindingView::CollisionRules(
    const std::span<const params::SequenceCollisionRule> rules, const link::SequenceCollisionRuleLeg leg) const {
  return SentRules(rules, spring_sliders_, [leg](const params::SequenceCollisionRule &row) { return row.leg == leg; });
}

std::variant<GripperBinding, NodeFailure> ProgramBindingView::Gripper(const TargetBinding &target,
                                                                      const bool read_descriptor) const {
  const Pair key{target.component_id, target.command_target_id};
  const auto found = targets_.find(key);
  if (found == targets_.end())
    return Port(ErrorReason::binding_invalid, "target", ProblemKind::unknown_reference);
  const auto capability = found->second.capabilities.find("tool.gripper.command");
  if (capability == found->second.capabilities.end())
    return Port(ErrorReason::binding_invalid, "target.capability_bindings", ProblemKind::missing);
  if (!capability->second.has_value())
    return Port(ErrorReason::binding_invalid, "gripper_command_schema", ProblemKind::missing);
  GripperBinding gripper;
  gripper.pneumatic = found->second.pneumatic;
  gripper.command_schema_id = capability->second->id;
  gripper.command_schema_revision = capability->second->revision;
  if (gripper.command_schema_id.empty())
    return Port(ErrorReason::binding_invalid, "gripper_command_schema.command_schema_id", ProblemKind::empty);
  if (gripper.command_schema_revision.empty())
    return Port(ErrorReason::binding_invalid, "gripper_command_schema.command_schema_revision", ProblemKind::empty);
  // production_ports.py `_gripper_payload`: the numeric planning preflight
  // reads no descriptor (its existing read scope); every Program gripper
  // command, a named preset and a pneumatic plan read it.
  if (!read_descriptor)
    return gripper;
  const auto &descriptor = gripper_descriptors_.at(key);
  if (const auto *failure = std::get_if<NodeFailure>(&descriptor))
    return *failure;
  const GripperDescriptor &read = std::get<GripperDescriptor>(descriptor);
  gripper.default_dwell_s = read.default_dwell_s;
  gripper.min_position = read.min_position;
  gripper.max_position = read.max_position;
  gripper.named_positions = read.named_positions;
  gripper.named_refusals = read.named_refusals;
  return gripper;
}

namespace {

/// An io_signal_* refusal of `signal`: {reference_type "signal", reference:
/// the signal}, typed in the code's own arm; `reason` where the code has one.
template <class ArmIn>
[[nodiscard]] NodeFailure SignalRefusal(const std::string_view code, const std::optional<ErrorReason> reason,
                                        const params::SignalReference &signal) {
  link::SignalReferenceIn reference;
  reference.component_id = signal.component_id;
  reference.signal_name = signal.signal_name;
  ArmIn details;
  details.reference_type = "signal";
  details.reference = &reference;
  return TypedError::Encode(TypedError::In(code, reason, details));
}

}  // namespace

std::optional<NodeFailure> ProgramBindingView::RequireSignal(const std::optional<params::SignalReference> &signal,
                                                             const bool output) const {
  // production_ports.py `_io_signal`.
  if (!signal.has_value() || signal->component_id.empty() || signal->signal_name.empty())
    return Port(ErrorReason::binding_invalid, "signal", ProblemKind::empty);
  const std::string &component = signal->component_id;
  const std::string &name = signal->signal_name;
  const std::string key = ReprPair(component, name);
  std::optional<Signal> bound;
  constexpr std::string_view kChanged = ".changed_outside";
  if (!output && name.size() > kChanged.size() && name.ends_with(kChanged)) {
    // The derived changed-outside input of a sealed output.
    if (auto refused = RequireSignal(params::SignalReference{component, name.substr(0U, name.size() - kChanged.size())},
                                     true))
      return refused;
    bound = Signal{"bool", link::IoSignalDirection::input, link::IoTransitionCapability::sampled_only};
  } else if (const auto found = signals_.find({component, name}); found != signals_.end()) {
    bound = found->second;
  }
  if (!bound.has_value())
    return SignalRefusal<link::ErrorDetailsIoSignalIn>(codes::kIoSignalUnbound, std::nullopt, *signal);
  if (bound->value_type != "bool")
    return SignalRefusal<link::ErrorDetailsIoSignalIn>(codes::kIoSignalTypeMismatch, std::nullopt, *signal);
  if (output && bound->direction != link::IoSignalDirection::output)
    return SignalRefusal<link::ErrorDetailsIoSignalIn>(codes::kIoSignalDirectionMismatch,
                                                       ErrorReason::not_output, *signal);
  if (!output && bound->direction != link::IoSignalDirection::input)
    return SignalRefusal<link::ErrorDetailsIoSignalIn>(codes::kIoSignalDirectionMismatch,
                                                       ErrorReason::not_input, *signal);
  if (!output && bound->transition != link::IoTransitionCapability::sampled_only &&
      bound->transition != link::IoTransitionCapability::captured)
    return SignalRefusal<link::ErrorDetailsIoSignalIn>(codes::kIoSignalTransitionUnsupported, std::nullopt,
                                                       *signal);
  return std::nullopt;
}

const SceneCommitComponentFrame *ProgramBindingView::ComponentFrame(const std::string_view component,
                                                                 const std::string_view frame) const {
  const auto found = component_frames_.find({std::string(component), std::string(frame)});
  return found == component_frames_.end() ? nullptr : &found->second;
}

std::variant<SceneTarget, TypedError> AppliedSceneTargets::FromApplied(const AppliedProgram &applied) {
  const auto refuse = [](const std::string_view path, const ProblemKind problem) {
    link::ValidationProblemIn finding;
    finding.path = path;
    finding.problem = problem;
    link::ErrorDetailsProgramNodeIn details;
    details.problem = &finding;
    return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::initial_scene_unresolved,
                              details);
  };
  const auto refuse_cause = [](const TypedError &cause) {
    return TypedError::Make(codes::kProgramCaptureResolutionFailed, ErrorReason::initial_scene_unresolved,
                            {.cause = &cause.error()});
  };
  const link::ProgramDocument *program = applied.program();
  const link::ProgramBindingDocument *binding = applied.binding();
  const link::AppliedSelection *selection = applied.selection();
  if (program == nullptr || binding == nullptr || selection == nullptr)
    return refuse("applied.selection", ProblemKind::missing);
  auto read = ProgramBindingView::Read(*binding, nullptr, 0U);
  if (auto *refused = std::get_if<TypedError>(&read))
    return std::move(*refused);
  const auto &view = *std::get<std::unique_ptr<ProgramBindingView>>(read);
  SceneTarget target;
  target.capture.applied_record_digest = Own(selection->source()->record_digest());
  target.capture.program_revision = Str(View(selection->program_revision()));
  target.capture.program_binding_id = Own(selection->program_binding_id());
  target.capture.retained_bundle_id = Own(selection->retained_bundle_id());
  target.capture.graph_revision = Own(selection->graph_revision());
  std::vector<const link::ProgramSceneResource *> rows;
  if (const auto *scene = program->scene())
    rows.assign(scene->begin(), scene->end());
  std::vector<std::string> ids;
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    std::string id = Own(rows[index]->scene_resource_id());
    if (id.empty())
      return refuse("program.scene[" + std::to_string(index) + "].scene_resource_id", ProblemKind::invalid_value);
    ids.push_back(std::move(id));
  }
  if (!std::is_sorted(ids.begin(), ids.end()) || std::adjacent_find(ids.begin(), ids.end()) != ids.end())
    return refuse("program.scene", ProblemKind::not_canonical);
  std::vector<std::pair<bool, Object>> operations;
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    const std::string field = "initial_scene[" + std::to_string(index) + "].pose";
    const link::ProgramSceneResource &row = *rows[index];
    const link::InitialScenePose &pose = *row.pose();
    CanonicalValue frame_ref;
    if (pose.frame_ref_type() == link::ScenePoseFrame::cell_frame) {
      frame_ref = CanonicalValue(Object{{"kind", Str("cell_frame")}, {"cell_id", Str("")}});
    } else {
      const link::FrameReference &reference = *pose.frame_ref_as_component_frame()->frame();
      const auto *found = view.ComponentFrame(View(reference.component_id()), View(reference.frame_id()));
      if (found == nullptr)
        return refuse("program_binding.frame_bindings", ProblemKind::missing);
      frame_ref = CanonicalValue(Object{{"kind", Str("component_frame")},
                                        {"controllable_component_id", Str(found->controllable_component_id)},
                                        {"model_instance_id", Str(found->model_instance_id)},
                                        {"frame_role_id", Str(found->frame_role_id)}});
    }
    params::PoseOrientation orientation;
    if (pose.orientation()->xyzw() != nullptr)
      orientation.xyzw = Inline<4>(pose.orientation()->xyzw());
    if (pose.orientation()->rpy_deg() != nullptr)
      orientation.rpy_deg = Inline<3>(pose.orientation()->rpy_deg());
    if (pose.position_m()->size() != 3U)
      return refuse(field + ".position_m", ProblemKind::cardinality);
    auto checked = CheckedPose(Inline<3>(pose.position_m()), orientation, field);
    if (auto *failure = std::get_if<NodeFailure>(&checked))
      return refuse_cause(*failure);
    auto shape = CheckedShape(ShapeOf(row));
    if (auto *failure = std::get_if<NodeFailure>(&shape))
      return refuse_cause(*failure);
    bool pick = false;
    if (const auto *roles = row.resource_roles())
      for (const flatbuffers::String *role : *roles)
        pick = pick || role->string_view() == "pick_object";
    operations.emplace_back(pick, Object{{"kind", Str("add_object")},
                                         {"scene_resource_id", Str(ids[index])},
                                         {"shape", ShapeValue(std::get<SceneCommitShape>(shape))},
                                         {"pose", WirePose(std::get<PoseParts>(checked))},
                                         {"frame_ref", std::move(frame_ref)}});
  }
  std::stable_sort(operations.begin(), operations.end(), [](const auto &left, const auto &right) {
    return std::make_pair(left.first, Text(Get(left.second, "scene_resource_id"))) <
           std::make_pair(right.first, Text(Get(right.second, "scene_resource_id")));
  });
  for (auto &[pick, operation] : operations) {
    static_cast<void>(pick);
    target.operations.push_back(std::move(operation));
  }
  return target;
}

std::variant<SceneCommitPose, NodeFailure> ProgramBindingView::ScenePose(const std::optional<params::StoredPose> &pose,
                                                                       const std::string_view field) const {
  // `_node_pose_and_frame` (OD-493: typed; the texts are the JSON reader's).
  const std::string at(field);
  if (!pose.has_value())
    return Port(ErrorReason::binding_invalid, at, ProblemKind::missing);
  // BEHAVIOUR ROW GB-1: the type rules out ".frame_ref must be a mapping",
  // ".position_m[i] must be numeric", ".orientation must be a mapping" and
  // "scene pose has an unsupported frame"; those branches are gone.
  auto checked = CheckedPose(pose->position_m, pose->orientation, at);
  if (auto *failure = std::get_if<NodeFailure>(&checked))
    return std::move(*failure);
  const intent::Pose wire = IntentPose(std::get<PoseParts>(checked));
  if (std::holds_alternative<params::CellFrameReference>(pose->frame_ref.value)) {
    if (cell_id_.empty())
      return Port(ErrorReason::cell_identity_unknown, "targets.cell_id", ProblemKind::missing);
    return SceneCommitPose{wire, SceneCommitCellFrame{cell_id_}};
  }
  if (const auto *frame = std::get_if<params::ComponentFrameReference>(&pose->frame_ref.value)) {
    if (!NonEmptyText(frame->frame.component_id))
      return Port(ErrorReason::binding_invalid, "frame.component_id", ProblemKind::empty);
    if (!NonEmptyText(frame->frame.frame_id))
      return Port(ErrorReason::binding_invalid, "frame.frame_id", ProblemKind::empty);
    const SceneCommitComponentFrame *found = ComponentFrame(frame->frame.component_id, frame->frame.frame_id);
    if (found == nullptr)
      return Port(ErrorReason::binding_invalid, "frame", ProblemKind::unknown_reference);
    return SceneCommitPose{wire, *found};
  }
  const auto &resource = std::get<params::SceneResourceReference>(pose->frame_ref.value);
  if (!NonEmptyText(resource.scene_resource_id))
    return Port(ErrorReason::binding_invalid, "scene_resource_id", ProblemKind::empty);
  return SceneCommitPose{wire, SceneCommitResourceFrame{resource.scene_resource_id}};
}

std::variant<SceneCommitShape, NodeFailure> ProgramBindingView::SceneShape(
    const std::optional<params::ProgramShape> &shape) const {
  // `_scene_shape` (field "shape"; OD-493: typed, the texts are the JSON
  // reader's). BEHAVIOUR ROW GB-2: the type rules out the "must be numeric"
  // texts and "has an unsupported shape" for a wrong member set (kept only
  // for a mesh without `mesh_scale`, CheckedShape).
  if (!shape.has_value())
    return Port(ErrorReason::binding_invalid, "shape", ProblemKind::missing);
  return CheckedShape(*shape);
}

std::variant<CarrierResolution, NodeFailure> ProgramBindingView::Carrier(
    const TargetBinding &target, const params::FrameReference &frame, const bool explicit_reference,
    const std::optional<std::vector<params::ComponentBodyRef>> &touch_bodies) const {
  // The attach's carrier (OD-372): the target's own component, or one
  // mounted on the target's robot (Apply checked the mount).
  // BEHAVIOUR ROW GB-3: the type rules out "carrier_frame_ref / resolved
  // carrier frame must be a mapping" and "touch_body must be a mapping".
  if (!NonEmptyText(frame.component_id))
    return Port(ErrorReason::binding_invalid, "carrier_frame_ref.component_id", ProblemKind::empty);
  if (!NonEmptyText(frame.frame_id))
    return Port(ErrorReason::binding_invalid, "carrier_frame_ref.frame_id", ProblemKind::empty);
  const auto found = targets_.find({target.component_id, target.command_target_id});
  if (found == targets_.end())
    return Port(ErrorReason::binding_invalid, "target", ProblemKind::unknown_reference);
  CarrierResolution carrier;
  carrier.carrier_component_id = frame.component_id;
  carrier.frame_role_id = frame.frame_id;
  carrier.own = carrier.carrier_component_id == target.component_id;
  if (explicit_reference &&
      (carrier.own ? !found->second.frames.contains(carrier.frame_role_id)
                   : !component_frames_.contains({carrier.carrier_component_id, carrier.frame_role_id})))
    return Port(ErrorReason::binding_invalid, "carrier_frame_ref", ProblemKind::unknown_reference);
  static const std::set<std::string, std::less<>> kNone;
  const auto bodies = component_bodies_.find(carrier.carrier_component_id);
  const auto &roles = carrier.own ? found->second.bodies : (bodies != component_bodies_.end() ? bodies->second : kNone);
  if (!touch_bodies.has_value())
    return Port(ErrorReason::binding_invalid, "touch_bodies", ProblemKind::missing);
  std::set<std::string_view> seen;
  bool duplicate_or_absent = false;
  for (const params::ComponentBodyRef &body : *touch_bodies) {
    if (body.component_id != carrier.carrier_component_id)
      return Port(ErrorReason::binding_invalid, "touch_bodies.component_id", ProblemKind::mismatch);
    if (!NonEmptyText(body.collision_body_id))
      return Port(ErrorReason::binding_invalid, "touch_body.collision_body_id", ProblemKind::empty);
    duplicate_or_absent =
        duplicate_or_absent || !seen.insert(body.collision_body_id).second || !roles.contains(body.collision_body_id);
    carrier.touch_body_roles.push_back(body.collision_body_id);
  }
  if (duplicate_or_absent)
    return Port(ErrorReason::binding_invalid, "touch_bodies", ProblemKind::duplicate);
  std::sort(carrier.touch_body_roles.begin(), carrier.touch_body_roles.end());
  return carrier;
}

const std::vector<std::string> *ProgramBindingView::StopChain(
    const link::OperationParticipant &participant) const {
  // production_ports.py `_interrupt_stop_chains` (2976-3053): qualified Stop
  // stage order of the exact Targets motion row this participant used
  // (`command.stop_response.stages`), fenced on retained_bundle_id,
  // graph_revision, presentation == "motion", no stop_response_error, and
  // matching control_binding_id / control_binding_revision. Any mismatch or
  // error yields nullptr (never borrows another target's chain). The rows
  // were read once from the run start's `targets` read (ReadTargets). The
  // participant's members are required text (shared.fbs
  // OperationParticipant); the revision compares as that text (a Targets row
  // whose revision is not text keeps no chain, ReadTargets).
  // BEHAVIOUR ROW GB-4: a participant with an absent or non-text member (0.4.1:
  // nullopt) can no longer arrive.
  if (!targets_current_)
    return nullptr;
  const auto found = stop_chains_.find(std::make_tuple(View(participant.controllable_component_id()),
                                                       View(participant.command_target_id()),
                                                       View(participant.capability_id())));
  if (found == stop_chains_.end() || found->second.size() != 1U)
    return nullptr;
  const StopChainRow &row = found->second.front();
  if (!row.motion || !row.stages.has_value() || row.control_binding_id != View(participant.control_binding_id()) ||
      row.control_binding_revision != View(participant.control_binding_revision()))
    return nullptr;
  return &*row.stages;
}

// ===========================================================================
// The Applied Program's stored-value facts.
// ===========================================================================

std::variant<AppliedValues, TypedError> AppliedProgramValues::FromApplied(const AppliedProgram &applied) {
  const link::AppliedSelection *selection = applied.selection();
  const std::string scenario = selection != nullptr ? Own(selection->scenario_id()) : std::string();
  const link::ProgramDocument *program = applied.program();
  if (program == nullptr || selection == nullptr) {
    link::ErrorDetailsPersistentKeyIn details;
    details.scenario_id = scenario;
    return TypedError::Encode(codes::kPersistentKeyProgramUnavailable, ErrorReason::program_missing, details);
  }
  const std::string record = Own(selection->source()->record_digest());
  const std::uint64_t apply = selection->source()->source_generation();
  const std::string project = Own(selection->project_path());
  if (record.empty() || apply < 1U || apply > 9007199254740991U || project.empty())
    return TypedError::Make(codes::kPersistentKeyActivationUnavailable, ErrorReason::typed_origin_missing);
  auto input = ReadProgramValues(*program, nullptr);
  if (auto *refused = std::get_if<TypedError>(&input))
    return TypedError::Make(codes::kPersistentKeyProgramUnavailable, ErrorReason::program_unreadable,
                            {.cause = &refused->error()});
  // `program_frame_facts` (runtime.py `_validate_persistent_value` with the
  // committed capture's facts): stored_pose edits check their target_frame
  // against that exact snapshot. Without them nothing can be checked: the
  // edit fails closed (OD-499 (62) B7; 0.4.2's code and text).
  if (applied.frame_facts() == nullptr) {
    link::ErrorDetailsPersistentKeyIn details;
    details.scenario_id = scenario;
    return TypedError::Encode(codes::kPersistentKeyProgramUnavailable, ErrorReason::frame_facts_missing, details);
  }
  auto facts = ReadFrameFacts(applied);
  if (auto *refused = std::get_if<FrameFactsRefusal>(&facts)) {
    link::ValidationProblemIn finding;
    finding.path = refused->path;
    finding.problem = refused->problem;
    link::ErrorDetailsPersistentKeyIn details;
    details.problem = &finding;
    return TypedError::Encode(codes::kPersistentKeyActivationUnavailable, ErrorReason::activation_refused, details);
  }
  std::get<ProgramValuesInput>(input).frame_facts = std::get<std::optional<FrameFacts>>(std::move(facts));
  auto compiled = ProgramValues::Compile(std::move(std::get<ProgramValuesInput>(input)));
  if (auto *refused = std::get_if<TypedError>(&compiled))
    return TypedError::Make(codes::kPersistentKeyProgramUnavailable, ErrorReason::program_unreadable,
                            {.cause = &refused->error()});
  AppliedValues values;
  values.activation.record_digest = record;
  values.activation.project_path = project;
  values.activation.apply_id = apply;
  values.activation.program = std::get<std::shared_ptr<const ProgramValues>>(std::move(compiled));
  values.scenario_id = scenario;
  values.program_revision = Own(selection->program_revision());
  // `_validate_persistent_value`: the check of a run's own write (access,
  // then the value against the declaration and the Program, its captured
  // frame facts included; a frame refusal carries its details).
  values.check = [program_values = values.activation.program](
                     const KeyDeclaration &declaration,
                     const CanonicalValue &value) -> std::optional<TypedError> {
    if (declaration.expression.has_value()) {
      link::ErrorDetailsPersistentKeyIn details;
      details.key = declaration.key;
      return TypedError::Encode(codes::kPersistentKeyValueInvalid, ErrorReason::key_computed, details);
    }
    if (!Writable(declaration.access)) {
      link::ErrorDetailsPersistentKeyIn details;
      details.key = declaration.key;
      return TypedError::Encode(codes::kPersistentKeyValueInvalid, ErrorReason::key_not_writable, details);
    }
    std::optional<FrameRefusal> frame;
    if (auto problem = program_values->Check(declaration, value, "blackboard key " + Repr(declaration.key), &frame)) {
      // A captured-frame refusal names its frame as node_input_unavailable
      // does (error_details.fbs persistent_key_value_invalid; OD-505 (73) R7).
      link::ErrorDetailsPersistentKeyIn details;
      if (frame.has_value()) {
        details.component_id = frame->component_id;
        details.reference_id = frame->frame_id;
        details.reference_type = link::ErrorDetailsPersistentKeyReferenceType::component_frame;
      }
      link::ValidationProblemIn finding;
      finding.path = problem->path;
      finding.problem = problem->problem;
      details.problem = &finding;
      if (!frame.has_value())
        return TypedError::Encode(codes::kPersistentKeyValueInvalid, details);
      return TypedError::Encode(codes::kPersistentKeyValueInvalid,
                                frame->ambiguous ? ErrorReason::reference_ambiguous : ErrorReason::frame_missing,
                                details);
    }
    return program_values->CheckCapacity(declaration, value);
  };
  return values;
}

// ===========================================================================
// The run starter.
// ===========================================================================

struct ProgramRunStarter::Captured {
  /// The run's documents, read in place from the cycle owner's kept Applied
  /// Program (AppliedProgram, kept until the next run start): Admitted and
  /// Build read them in this start; nothing reads them once Build returned.
  const link::ProgramDocument *program{nullptr};
  const link::ProgramBindingDocument *binding{nullptr};
  const link::SimulationScene *simulation_scene{nullptr};
  std::shared_ptr<const CapturedProgram> compiled;
  std::shared_ptr<const ProgramValues> values;
  /// Each node's attempt request, captured once (CaptureAttemptInputs).
  NodeInputs inputs;
  std::string binding_id;
  std::string project_path;
  bool mock_lane{false};
  /// The Applied assistant projection (null without one), for the bind.
  CanonicalValue assistant_projection;
  /// The keys the Deployment's rules read (F6's catalog).
  std::vector<std::string> deployment_rule_keys;
  // RunStarter::Admitted: the host's identity and the binding read with its
  // `targets` (the refusal, if any, is Build's).
  bool admitted{false};
  std::string host_graph_revision;
  std::string host_retained_bundle_id;
  std::uint64_t active_publication_generation{0U};
  /// OD-510 (6), C16: the host's capacities, from the `cell` fact of the
  /// publication the `targets` read names (the run image's members are 0).
  link::catalog::RuntimeCapacities host_capacities{};
  std::uint64_t claim_generation{0U};
  std::optional<std::variant<std::unique_ptr<ProgramBindingView>, TypedError>> view_read;
  // Build (destroyed in reverse order: the factory first, the store before
  // what it points to).
  std::unique_ptr<ProgramBindingView> view;
  std::unique_ptr<RunEvents> events;
  std::unique_ptr<PersistentValues> persistent;
  std::unique_ptr<ValuePublisher> publisher;
  std::unique_ptr<ValueStore> store;
  std::unique_ptr<StoreParameterResolver> resolver;
  std::unique_ptr<SimulationRunContext> simulation;
  std::unique_ptr<NodeActionFactory> factory;
  /// The leaves as captured (the correction preview resolves one afresh).
  std::map<std::string, LeafCapture, std::less<>> leaves;
};

ProgramRunStarter::ProgramRunStarter(RunStarterConfig config) : config_(std::move(config)) {}
ProgramRunStarter::~ProgramRunStarter() = default;

const ProgramRunStarter::Captured *ProgramRunStarter::captured(const RunId run) const {
  const auto found = runs_.find(run);
  return found == runs_.end() ? nullptr : found->second.get();
}

std::variant<RunStarter::Described, TypedError> ProgramRunStarter::Describe(
    const RunId run, const StartRunRequest &request, const AppliedProgram &applied,
    const std::map<std::string, std::vector<std::string>, std::less<>> &rule_catalog) {
  // A new run: what an earlier start kept (one refused before its claim, or
  // one not released yet) is released, its source retired.
  for (auto it = runs_.begin(); it != runs_.end();) {
    if (it->first != run && it->second->publisher != nullptr)
      it->second->publisher->Retire();
    it = it->first != run ? runs_.erase(it) : std::next(it);
  }
  auto captured = std::make_unique<Captured>();
  const link::ProgramDocument *program = applied.program();
  const link::ProgramBindingDocument *binding = applied.binding();
  const link::AppliedSelection *selection = applied.selection();
  if (program == nullptr || selection == nullptr)
    return AdmissionAt(ErrorReason::scenario_selection_invalid, "applied.program", ProblemKind::missing);
  captured->program = program;
  // 1. The format and the compile, against the build's own catalog (OD-493).
  const CatalogParameterRules &rules = CatalogParameterRules::Build();
  // The Applied Deployment's global rules and the keys their conditions
  // read: F6's rule catalog at install, as the cycle owner holds it
  // (runtime.py `_applied_global_rule_ids`, the host's rule catalog).
  std::vector<std::string> deployment_rule_ids;
  std::set<std::string> rule_keys;
  for (const auto &[rule_id, read_keys] : rule_catalog) {
    if (rule_id.empty())
      continue;
    deployment_rule_ids.push_back(rule_id);
    rule_keys.insert(read_keys.begin(), read_keys.end());
  }
  const std::vector<std::string> deployment_rule_keys(rule_keys.begin(), rule_keys.end());
  captured->deployment_rule_keys = deployment_rule_keys;
  captured->simulation_scene = selection->simulation_scene();
  // The simulator first, as the runner (runtime.py `start_run`:
  // `_simulation_context_requirement` before the admission and the rule
  // check), with its code (`program_run_admission_failed`).
  if (binding == nullptr)
    return AdmissionAt(ErrorReason::scenario_selection_invalid, "applied.binding", ProblemKind::missing);
  captured->binding = binding;
  if (auto refused = RequireSimulatorDependency(*program, *binding, applied.manager_graph(),
                                                View(selection->retained_bundle_id()),
                                                View(selection->graph_revision())))
    return std::move(*refused);
  auto compiled = CompileCapturedProgram(*program, rules, deployment_rule_keys);
  if (auto *refused = std::get_if<TypedError>(&compiled))
    return std::move(*refused);
  captured->compiled = std::make_shared<const CapturedProgram>(std::get<CapturedProgram>(std::move(compiled)));

  // 2. The Applied identities (build_program_run_admission).
  if (request.scenario_id != View(selection->scenario_id()))
    return Admission(ErrorReason::scenario_changed);
  if (request.source_document_digest != View(selection->source_document_digest()))
    return Admission(ErrorReason::scenario_source_changed);
  const link::Value *projection = selection->assistant_projection();
  const bool has_projection = projection != nullptr && projection->kind() != link::ValueKind::Null;
  const std::string_view mode = JsonName(link::EnumNameAssistantMode(selection->assistant_mode()));
  if (mode != "required" && mode != "optional" && mode != "forbidden")
    return AdmissionAt(ErrorReason::scenario_selection_invalid, "assistant_mode", ProblemKind::invalid_value);
  if (has_projection && projection->kind() != link::ValueKind::Object)
    return AdmissionKind(ErrorReason::scenario_selection_invalid, "assistant_projection",
                         link::ProblemJsonKind::object);
  if (mode == "required" && !has_projection)
    return AdmissionAt(ErrorReason::scenario_selection_invalid, "assistant_projection", ProblemKind::missing);
  if (mode == "forbidden" && has_projection)
    return AdmissionAt(ErrorReason::scenario_selection_invalid, "assistant_projection", ProblemKind::not_allowed);
  // The binding's node environment names this build's catalog (OD-493: the
  // engine's catalog is the build's own).
  const link::PackageEnvironment &environment = *binding->node_environment();
  if (View(environment.catalog_id()) != params::kCatalogId ||
      View(environment.content_version()) != params::kContentVersion)
    return Admission(ErrorReason::program_catalog_contract_unsupported);
  const std::string_view program_revision = View(selection->program_revision());
  captured->binding_id = Own(selection->program_binding_id());
  if (View(program->program_revision()) != program_revision ||
      View(binding->program_binding_id()) != captured->binding_id ||
      View(binding->program_revision()) != program_revision ||
      View(binding->retained_bundle_id()) != View(selection->retained_bundle_id()) ||
      View(binding->graph_revision()) != View(selection->graph_revision()) ||
      View(environment.environment_digest()) != View(selection->node_environment_digest()))
    return AdmissionAt(ErrorReason::scenario_selection_invalid, "program", ProblemKind::mismatch);
  const std::vector<PolicyRow> policy_rows = PolicyRows(*program);
  if (!SamePolicies(policy_rows, *binding))
    return AdmissionAt(ErrorReason::scenario_selection_invalid, "program_binding.node_policies",
                       ProblemKind::mismatch);
  const Array policies = PolicyValues(policy_rows);
  // The owner identities: the selection's, role-sorted, and this engine's
  // `program_runner` (ProgramRunOwner.start).
  std::vector<std::pair<std::string, CanonicalValue>> owners;
  for (const link::OwnerIdentity *identity : *selection->owner_identities()) {
    if (identity->role() == link::OwnerIdentityRole::program_runner)
    return AdmissionAt(ErrorReason::scenario_selection_invalid, "owner_identities", ProblemKind::not_allowed);
    const std::string role(JsonName(link::EnumNameOwnerIdentityRole(identity->role())));
    owners.emplace_back(role, CanonicalValue(Object{{"role", Str(role)},
                                                    {"application_start_id",
                                                     Str(View(identity->application_start_id()))}}));
  }
  owners.emplace_back("program_runner", CanonicalValue(Object{{"role", Str("program_runner")},
                                                              {"application_start_id", Str(config_.application_start_id)}}));
  std::sort(owners.begin(), owners.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  for (std::size_t index = 1U; index < owners.size(); ++index)
    if (owners[index].first == owners[index - 1U].first)
      return AdmissionAt(ErrorReason::scenario_selection_invalid, "owner_identities", ProblemKind::duplicate);
  Array owner_identities;
  for (auto &[role, identity] : owners) {
    static_cast<void>(role);
    owner_identities.push_back(std::move(identity));
  }
  // The Program's values (keys, parameters, formulas).
  auto values_input = ReadProgramValues(*program, &rules, deployment_rule_ids);
  if (auto *refused = std::get_if<TypedError>(&values_input))
    return std::move(*refused);
  // The run's values check pose frames against this Applied capture's frame
  // facts (runtime.py start_run: `with_program_frame_facts`).
  auto facts = ReadFrameFacts(applied);
  if (auto *refused = std::get_if<FrameFactsRefusal>(&facts)) {
    link::ValidationProblemIn finding;
    finding.path = refused->path;
    finding.problem = refused->problem;
    link::ErrorDetailsValidationProblemIn details;
    details.problem = &finding;
    return TypedError::Encode(codes::kProgramAppliedSelectionInvalid, details);
  }
  std::get<ProgramValuesInput>(values_input).frame_facts = std::get<std::optional<FrameFacts>>(std::move(facts));
  auto values = ProgramValues::Compile(std::move(std::get<ProgramValuesInput>(values_input)));
  if (auto *refused = std::get_if<TypedError>(&values))
    return std::move(*refused);
  captured->values = std::get<std::shared_ptr<const ProgramValues>>(std::move(values));

  // 3. The Deployment's rules.
  if (auto refused = RequireKnownRules(*captured->compiled, deployment_rule_ids))
    return std::move(*refused);
  // The assistant bind is checked where the runner's bind ran: at the
  // host run's start, after the claim and the capture (Build), so a refusal
  // there needs a Reset as it did.
  if (has_projection)
    captured->assistant_projection = ValueOf(projection);

  auto grasp = GraspLostKeys(*program);
  if (auto *refused = std::get_if<TypedError>(&grasp))
    return std::move(*refused);

  // Each node's attempt request, once (the parameters typed, OD-493).
  std::optional<TypedError> unreadable;
  ForEachProgramNode(*program, [&](const link::ProgramNode &node) {
    if (unreadable.has_value())
      return;
    auto inputs = CaptureAttemptInputs(node, *program);
    if (auto *refused = std::get_if<TypedError>(&inputs)) {
      unreadable = std::move(*refused);
      return;
    }
    captured->inputs.emplace(Own(node.instance_id()), std::get<AttemptInputRequest>(std::move(inputs)));
  });
  if (unreadable.has_value())
    return std::move(*unreadable);

  Described described;
  FillOwnerSetup(*captured->compiled, described.owner);
  // The leaves that author Mock rows: the run's first Mock START gates the
  // Mock pause (production_ports.py `record_run_paused`).
  for (const auto &[instance, input] : captured->inputs)
    if (AuthorsMockRows(input.parameters)) {
      captured->mock_lane = true;
      if (const auto leaf = described.owner.leaves.find(instance); leaf != described.owner.leaves.end())
        leaf->second.mock_script = true;
    }
  described.owner.program = captured->compiled;
  described.owner.grasp_lost_keys = std::get<std::map<std::string, std::string, std::less<>>>(std::move(grasp));
  described.owner.active_tcp_components = ActiveTcpComponents(*program);
  // runtime.py `_active_tcp_targets` (3834-3845).
  for (const link::ProgramTargetBinding *row : *binding->target_bindings()) {
    if (row->robot_tcps() == nullptr)
      continue;
    const std::string robot = Own(row->target()->component_id());
    const std::string command = Own(row->target()->command_target_id());
    if (robot.empty() || command.empty())
      continue;
    auto &targets = described.owner.active_tcp_roles[robot];
    if (std::find(targets.begin(), targets.end(), command) == targets.end())
      targets.insert(std::upper_bound(targets.begin(), targets.end(), command), command);
  }
  for (const auto &[robot, targets] : described.owner.active_tcp_roles) {
    static_cast<void>(targets);
    auto &watched = described.owner.active_tcp_components;
    if (std::find(watched.begin(), watched.end(), robot) == watched.end())
      watched.push_back(robot);
  }
  described.owner.mock_lane = captured->mock_lane;
  described.owner.capture = {
      {"schema_version", Str(kProgramRunCaptureSchema)},
      {"program_run_id", Count(run)},
      {"applied_record_digest", Str(View(selection->source()->record_digest()))},
      {"scenario_id", Str(View(selection->scenario_id()))},
      {"source_document_digest", Str(View(selection->source_document_digest()))},
      {"program_revision", Str(program_revision)},
      {"program_binding_id", Str(captured->binding_id)},
      {"retained_bundle_id", Str(View(selection->retained_bundle_id()))},
      {"graph_revision", Str(View(selection->graph_revision()))},
      {"node_environment_digest", Str(View(selection->node_environment_digest()))},
      {"node_policies", CanonicalValue(policies)},
      {"node_policy_digest", Str(NodePolicyDigest(policies))},
      {"owner_identities", CanonicalValue(std::move(owner_identities))}};
  // OD-495 (8 rule 2): the run's routes, its Stops' included, sized at run
  // open from its leaves (event_loop.hpp RunRoutes).
  described.route_capacity = static_cast<std::uint32_t>(RunRoutes(described.owner.leaves.size()));
  captured->project_path = Own(selection->project_path());
  runs_[run] = std::move(captured);
  return described;
}

std::optional<TypedError> ProgramRunStarter::ReconcileStoredValues(const AppliedProgram &applied) {
  // runtime.py `_reconcile_persistent_keys` (before the claim and again
  // after it): only with a register.
  if (config_.stored_values == nullptr)
    return std::nullopt;
  AppliedProgramValues source;
  auto values = source.FromApplied(applied);
  if (auto *refused = std::get_if<TypedError>(&values)) {
    // A Scenario without a Program has no stored values to follow.
    if (refused->code() == codes::kPersistentKeyProgramUnavailable && applied.program() == nullptr)
      return std::nullopt;
    return std::move(*refused);
  }
  static_cast<void>(config_.stored_values->Reconcile(std::get<AppliedValues>(values).activation));
  return std::nullopt;
}

std::variant<CanonicalValue, TypedError> ProgramRunStarter::NodeAvailability(const AppliedProgram &applied,
                                                                            const KeptFact *targets) {
  // runtime.py `node_availability`: an admission failure is
  // `program_node_availability_incompatible`.
  const auto incompatible = [](const TypedError &refused) {
    return TypedError::Make(codes::kProgramNodeAvailabilityIncompatible,
                            ErrorReason::simulator_dependency_refused, {.cause = &refused.error()});
  };
  const link::ProgramDocument *program = applied.program();
  const link::ProgramBindingDocument *binding = applied.binding();
  const link::AppliedSelection *selection = applied.selection();
  const link::NodeEnvironmentProjection *environment = applied.node_environment();
  if (program == nullptr || binding == nullptr || selection == nullptr || environment == nullptr)
    return TypedError::Make(codes::kProgramNodeAvailabilityIncompatible, ErrorReason::capture_unreadable_yet);
  const CatalogParameterRules &rules = CatalogParameterRules::Build();
  auto compiled = CompileCapturedProgram(*program, rules);
  if (auto *refused = std::get_if<TypedError>(&compiled))
    return incompatible(*refused);
  const CapturedProgram &captured = std::get<CapturedProgram>(compiled);
  std::set<std::string> kinds;
  for (const auto &node : captured.nodes)
    kinds.insert(node.node_id);

  // The owner facts (decided 2026-11-26).
  const auto unavailable = [](const char *reason) { return AvailabilityFact{false, {reason}}; };
  const link::TargetsReply *reply = targets != nullptr ? targets->as<link::TargetsReply>() : nullptr;
  const bool host_serves = reply != nullptr &&
                           View(reply->identity()->graph_revision()) == View(selection->graph_revision()) &&
                           View(reply->identity()->retained_bundle_id()) == View(selection->retained_bundle_id());
  const link::Value *projection = selection->assistant_projection();
  const bool assistant = projection != nullptr && projection->kind() == link::ValueKind::Object;
  AvailabilityFact simulator = unavailable("program_runtime_owner_unavailable");
  if (captured.simulator_nodes) {
    auto refused = RequireSimulatorDependency(*program, *binding, applied.manager_graph(),
                                              View(selection->retained_bundle_id()), View(selection->graph_revision()));
    if (!refused.has_value())
      simulator = AvailabilityFact{};
    else if (!refused->has_reason(ErrorReason::required_simulator_unavailable))
      return incompatible(*refused);
  }
  std::map<std::string, AvailabilityFact, std::less<>> owners;
  for (const auto &port : NodeOwnerPorts(*environment, rules)) {
    if (port == "scene_transactions")
      owners[port] = AvailabilityFact{};
    else if (port == "assistant_requests")
      owners[port] = assistant ? AvailabilityFact{} : unavailable("program_runtime_owner_unavailable");
    else if (port == "simulator_control")
      owners[port] = simulator;
    else  // the execution host's ports
      owners[port] = host_serves ? AvailabilityFact{} : unavailable("program_execution_owner_unavailable");
  }
  return ProjectNodeAvailability(*environment, rules, Own(selection->program_binding_id()), owners,
                                 {kinds.begin(), kinds.end()});
}

void ProgramRunStarter::Admitted(const RunId run, const link::TargetsReply &targets,
                                 const link::CellAdmissionClaim &claim, const link::HostRuntimeCapacities &capacities) {
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return;
  Captured &captured = *found->second;
  captured.admitted = true;
  captured.host_graph_revision = Own(targets.identity()->graph_revision());
  captured.host_retained_bundle_id = Own(targets.identity()->retained_bundle_id());
  captured.active_publication_generation = targets.identity()->active_publication_generation();
  captured.claim_generation = claim.claim_generation();
  link::catalog::FillHostRuntimeCapacities(captured.host_capacities, capacities);
  // The binding as the node actions read it, with the gripper descriptors
  // and Stop chains of this `targets` read (Build reports a refusal).
  if (captured.binding != nullptr)
    captured.view_read = ProgramBindingView::Read(*captured.binding, &targets, captured.claim_generation);
}

std::variant<RunSetup, TypedError> ProgramRunStarter::Build(const RunId run, RunOwner &owner, RunnerKeyMinter &keys) {
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return TypedError::Make(codes::kProgramCaptureResolutionFailed, ErrorReason::run_not_described);
  Captured &captured = *found->second;
  // The ports' binds, where the runner made them (runtime.py: inside
  // `self._host.start_run`, after `register_program_run_capture`), in its
  // composite order: the native port, then the assistant port. A refusal is
  // the runner's generic start failure (`program_run_admission_failed`).
  // Native: the execution host still serves the captured deployment
  // (`_require_captured_deployment`), the binding is read
  // (`_parse_context`) and every I/O node's signal resolves
  // (`_validate_io_signal_nodes`).
  if (!captured.admitted || !captured.view_read.has_value() ||
      captured.host_graph_revision != View(captured.binding->graph_revision()) ||
      captured.host_retained_bundle_id != View(captured.binding->retained_bundle_id()))
    return Admission(ErrorReason::execution_owner_deployment_mismatch);
  if (auto *refused = std::get_if<TypedError>(&*captured.view_read))
    return std::move(*refused);
  captured.view = std::get<std::unique_ptr<ProgramBindingView>>(std::move(*captured.view_read));
  captured.view_read.reset();
  std::optional<TypedError> unbound;
  ForEachProgramNode(*captured.program, [&](const link::ProgramNode &node) {
    if (unbound.has_value())
      return;
    const auto input = captured.inputs.find(View(node.instance_id()));
    if (input == captured.inputs.end())
      return;
    const auto signal = std::visit(
        []([[maybe_unused]] const auto &kind) -> std::pair<const std::optional<params::SignalReference> *, bool> {
          using Kind = std::remove_cvref_t<decltype(kind)>;
          if constexpr (std::is_same_v<Kind, params::IoSetOutputParameters> ||
                        std::is_same_v<Kind, params::IoClearOutsideChangeParameters>)
            return {&kind.signal, true};
          else if constexpr (std::is_same_v<Kind, params::IoGetInputParameters> ||
                             std::is_same_v<Kind, params::IoCheckInputParameters> ||
                             std::is_same_v<Kind, params::IoWaitForInputParameters>)
            return {&kind.signal, false};
          else
            return {nullptr, false};
        },
        input->second.parameters);
    if (signal.first != nullptr && signal.first->has_value())
      if (auto failure = captured.view->RequireSignal(*signal.first, signal.second))
        unbound = TypedError::Make(codes::kProgramRunAdmissionFailed, ErrorReason::io_signal_unresolved,
                                   {.cause = &failure->error()});
  });
  if (unbound.has_value())
    return std::move(*unbound);
  // The simulator port (program_simulation_port.py `bind`, OD-427): bound
  // for a Program with simulator nodes.
  if (captured.compiled->simulator_nodes) {
    auto simulation = ReadSimulationRunContext(*captured.program, *captured.binding, captured.simulation_scene);
    if (auto *refused = std::get_if<TypedError>(&simulation))
      return std::move(*refused);
    captured.simulation =
        std::make_unique<SimulationRunContext>(std::get<SimulationRunContext>(std::move(simulation)));
    captured.simulation->scene_latch = config_.scene_latch;
  }
  // The assistant port (assistant_program_port.py `bind`).
  if (auto refused = RequireAssistantBind(
          *captured.program, captured.assistant_projection.is_null() ? nullptr : &captured.assistant_projection))
    return std::move(*refused);

  // The store: the restored stored values, then the declared initials (S2.2).
  KeyValues restored;
  if (config_.stored_values != nullptr) {
    restored = config_.stored_values->Restore(captured.project_path, *captured.values);
    captured.persistent = config_.stored_values->Bind(captured.project_path, run);
  }
  captured.events = std::make_unique<RunEvents>(owner);
  auto store = ValueStore::Open(captured.values, run, captured.persistent.get(), restored, captured.events.get(),
                                &owner);
  if (auto *refused = std::get_if<TypedError>(&store))
    return std::move(*refused);
  // OD-470 (o), (ap): the run-start backstop of the check at Apply (a change
  // made outside Composer): a stored value beyond the run's value_capacity
  // refuses the start, naming every such key; nothing is dropped. At run
  // start only (the between-runs source loads them as 0.4.1 did).
  if (auto exceeding = StoredValuesBeyondCapacity(captured.values->capacity(), restored))
    return std::move(*exceeding);
  captured.store = std::get<std::unique_ptr<ValueStore>>(std::move(store));
  owner.AttachStore(*captured.store);

  // R15: the run's value source, its key union the keys the Program's
  // interrupt conditions read and the Program keys the Deployment's rules
  // read (F6's catalog; a rule key the Program does not declare is not the
  // run's to publish: the rule waits for it at the host). Never
  // `interrupt_state.<rule>`: the host reads its own rule state (OD-510 (9)).
  std::set<std::string, std::less<>> published;
  for (const auto &key : captured.compiled->node_rule_keys)
    if (!IsInterruptStateKey(key))
      published.insert(key);
  for (const auto &key : captured.deployment_rule_keys)
    if (captured.values->Find(key) != nullptr)
      published.insert(key);
  if (!published.empty()) {
    PublicationScope scope;
    scope.claim_generation = captured.claim_generation;
    scope.program_run_id = run;
    scope.program_binding_id = captured.binding_id;
    scope.active_publication_generation = captured.active_publication_generation;
    scope.cycle_generation = run;  // the run number is the cycle generation (K-6)
    captured.publisher = std::make_unique<ValuePublisher>(scope, next_source_++, &owner);
    if (auto refused = captured.store->Subscribe(published, *captured.publisher))
      return std::move(*refused);
  }

  // The tree, its leaves and the composites resolved per attempt.
  const CatalogParameterRules &rules = CatalogParameterRules::Build();
  TreeParts parts;
  if (auto refused = BuildSpec(*captured.program->tree(), *captured.compiled, captured.inputs, parts, parts.root))
    return std::move(*refused);
  captured.resolver = std::make_unique<StoreParameterResolver>(*captured.store, rules, std::move(parts.composites));
  NodeActionServices services;
  services.store = captured.store.get();
  services.rules = &rules;
  services.binding = captured.view.get();
  services.held = &owner;
  services.after_result = &owner;
  services.frames = &owner;
  services.questions = &owner;
  services.waits = &owner;
  services.evidence = &owner;
  services.rows = &owner;  // OD-513 (14)
  services.mock_lane = captured.mock_lane;
  services.model = owner.model_context();
  services.simulation = captured.simulation.get();
  // OD-510 (6), C16: the latches are reserved from the host's capacities
  // (the `cell` fact of this run's publication) and the run image's stored
  // keys. A typed error's bound has no configuration term (OD-547): no run
  // is refused for its capacities.
  services.capacities = captured.host_capacities;
  for (const auto &[key, declaration] : captured.values->keys())
    if (declaration.persistence == KeyPersistence::kPersistent)
      ++services.capacities.stored_keys;
  captured.leaves = parts.leaves;
  captured.factory = std::make_unique<NodeActionFactory>(services, keys, std::move(parts.leaves), parts.root);
  // OD-511: the run owner's operation rows, from the same capacities.
  owner.ReserveRows(services.capacities);
  // The documents are not read past this point (Captured::program).
  captured.program = nullptr;
  captured.binding = nullptr;
  captured.simulation_scene = nullptr;

  RunSetup setup;
  setup.program_run_id = run;
  setup.root = std::move(parts.root);
  setup.minimum_background_cycle =
      static_cast<Nanoseconds>(std::llround(captured.compiled->min_background_cycle_s * 1e9));
  setup.leaves = captured.factory.get();
  setup.parameters = captured.resolver.get();
  return setup;
}

std::optional<TypedError> ProgramRunStarter::ResetStoredValues(const RunId run, const AppliedProgram &applied) {
  // runtime.py `_reset_persistent_keys_to_initial`: every persistent key of
  // the committed Applied project starts again from `initial:` (OD-393); a
  // refusal refuses this Reset by name and changes nothing.
  if (config_.stored_values == nullptr)
    return std::nullopt;
  AppliedProgramValues source;
  auto values = source.FromApplied(applied);
  if (auto *refused = std::get_if<TypedError>(&values)) {
    // A Scenario without a Program has no stored values to reset.
    if (refused->code() == codes::kPersistentKeyProgramUnavailable && applied.program() == nullptr)
      return std::nullopt;
    return TypedError::Make(codes::kProgramCycleResetPersistentKeysFailed, std::nullopt,
                            {.cause = &refused->error()});
  }
  const CommittedActivation &activation = std::get<AppliedValues>(values).activation;
  if (activation.program == nullptr)
    return std::nullopt;
  RegisterEditIdentity edit;
  edit.source_label = "program_reset";
  if (run != 0U)
    edit.program_run_id = run;
  static_cast<void>(config_.stored_values->ResetToInitial(activation.project_path, *activation.program, edit));
  return std::nullopt;
}

std::variant<NodePreviewReply, TypedError> ProgramRunStarter::PreviewNodeCorrection(
    const RunId run, const std::uint64_t run_revision, const bool held, const NodePreviewRequest &request) {
  // runtime.py `preview_node_correction`.
  const Captured *found = captured(run);
  if (found == nullptr || found->store == nullptr || found->view == nullptr || found->compiled == nullptr) {
    link::ErrorDetailsProgramRunIn details;
    details.program_run_id = run;
    return TypedError::Encode(codes::kProgramRunNotFound, ErrorReason::run_unknown, details);
  }
  const Captured &capture = *found;
  if (capture.compiled->program_revision != request.program_revision ||
      capture.binding_id != request.program_binding_id)
    return TypedError::Make(codes::kProgramNodePreviewIdentityStale);
  const auto leaf = capture.leaves.find(request.node_instance_id);
  if (!held || leaf == capture.leaves.end())
    return TypedError::Make(codes::kProgramNodePreviewAttemptStale);
  const CapturedIdentity &identity = capture.view->IntentIdentity();
  CanonicalValue::Array paths;
  for (const auto &proposal : request.proposed)
    paths.emplace_back(proposal.path);
  auto previewed = PreviewNode(
      NodePreviewCapture{*capture.store, CatalogParameterRules::Build(), *capture.view, leaf->second}, request);
  if (auto *refused = std::get_if<TypedError>(&previewed))
    return std::move(*refused);
  NodePreviewOutcome &outcome = std::get<NodePreviewOutcome>(previewed);
  CanonicalValue unavailable;
  if (outcome.unavailable.has_value())
    unavailable = CanonicalValue(CanonicalValue::Object{{"error", ErrorValue(*outcome.unavailable)}});
  return NodePreviewReply{
      CanonicalValue::Object{
          {"schema_version", CanonicalValue(std::string(kNodePreviewIntentSchema))},
          {"request_key", CanonicalValue(request.request_key)},
          {"program_run_id", IntegerValue(static_cast<std::int64_t>(run))},
          {"run_revision", IntegerValue(static_cast<std::int64_t>(run_revision))},
          {"program_revision", CanonicalValue(capture.compiled->program_revision)},
          {"program_binding_id", CanonicalValue(capture.binding_id)},
          {"retained_bundle_id", CanonicalValue(identity.expected_retained_bundle_id)},
          {"graph_revision", CanonicalValue(identity.expected_graph_revision)},
          {"node_instance_id", CanonicalValue(request.node_instance_id)},
          {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(request.node_attempt_id))},
          {"node_id", outcome.node_id.empty() ? CanonicalValue() : CanonicalValue(outcome.node_id)},
          {"proposed_paths", CanonicalValue(std::move(paths))},
          {"parameters_digest",
           outcome.parameters_digest.has_value() ? CanonicalValue(*outcome.parameters_digest) : CanonicalValue()},
          {"target", std::move(outcome.target)},
          {"unavailable_reason", std::move(unavailable)},
      },
      std::move(outcome.operation)};
}

void ProgramRunStarter::Release(const RunId run) {
  // S2.2: the run's value source is retired at Reset (and at a new run): no
  // clearing frame; later answers are recorded only (runtime.py
  // `_reset_bbkey_publication`).
  if (const auto found = runs_.find(run); found != runs_.end() && found->second->publisher != nullptr)
    found->second->publisher->Retire();
  runs_.erase(run);
}

}  // namespace manyforge::program_engine
