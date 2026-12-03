#include "manyforge_program_engine/run_starter.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/pose_math.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/tree.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/collision_rule_codec.hpp>
#include <manyforge_deployment/program_value_path.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <regex>
#include <set>
#include <tuple>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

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

[[nodiscard]] TypedError Error(const std::string_view code, std::string message, Object details = {}) {
  TypedError error;
  error.code = std::string(code);
  error.message = std::move(message);
  error.details = std::move(details);
  return error;
}
/// The runner's ProgramRunOwnerError / ProgramAssistantPortError at
/// admission (runtime.py `_runner_error`: `program_run_admission_failed`).
[[nodiscard]] TypedError Admission(std::string message) {
  return Error(codes::kProgramRunAdmissionFailed, std::move(message));
}
[[nodiscard]] TypedError Unreadable(const std::string &path, const std::string &problem) {
  return Error(codes::kProgramCaptureResolutionFailed, "the captured Program cannot be read: " + path + ": " + problem,
               {{"path", Str(path)}});
}
/// A binding refusal (the runner's ProductionPortError): the node's typed
/// failure `owner_request_failed`.
[[nodiscard]] NodeFailure Port(std::string message) {
  return NodeFailure{std::string(codes::kOwnerRequestFailed), std::move(message), {}, {}};
}

constexpr std::string_view kMotionKinds[] = {"motion.move_to_joint_target", "motion.move_to_pose",
                                             "motion.follow_cartesian_path"};
constexpr std::string_view kInterruptMotionKinds[] = {"motion.move_until_signal", "motion.probe_search"};
constexpr std::string_view kPlanningKinds[] = {"planning.plan_pick_sequence", "planning.plan_place_sequence"};

[[nodiscard]] bool OneOf(const std::string_view value, const auto &set) {
  return std::find(std::begin(set), std::end(set), value) != std::end(set);
}
[[nodiscard]] bool MotionKind(const std::string_view node_id) {
  return OneOf(node_id, kMotionKinds) || OneOf(node_id, kInterruptMotionKinds);
}
/// The nodes whose `target` has an Active TCP key (`_declare_active_tcp_selector_keys`).
[[nodiscard]] bool SelectorKind(const std::string_view node_id) {
  return MotionKind(node_id) || OneOf(node_id, kPlanningKinds) || node_id == "motion.set_tcp";
}

/// Every node under `root`, pre-order, children in order (`_walk_tree`). The
/// validators bound the tree (256 deep, 100,000 nodes); the walk is iterative.
void Walk(const CanonicalValue &root, const std::function<void(const CanonicalValue &)> &visit) {
  std::vector<const CanonicalValue *> pending{&root};
  while (!pending.empty()) {
    const CanonicalValue *node = pending.back();
    pending.pop_back();
    if (!node->is_object())
      continue;
    visit(*node);
    if (const CanonicalValue *children = Get(*node, "children"); children != nullptr && children->is_array())
      for (auto it = children->as_array().rbegin(); it != children->as_array().rend(); ++it)
        pending.push_back(&*it);
  }
}
/// The Program's tree and its authoring forest (`roots` of program.py).
void WalkRoots(const CanonicalValue &program, const std::function<void(const CanonicalValue &)> &visit) {
  if (const CanonicalValue *tree = Get(program, "tree"))
    Walk(*tree, visit);
  if (const CanonicalValue *forest = Get(program, "forest"); forest != nullptr && forest->is_array())
    for (const auto &root : forest->as_array())
      Walk(root, visit);
}

[[nodiscard]] const CanonicalValue &Parameters(const CanonicalValue &node) {
  static const CanonicalValue kEmpty{Object{}};
  const CanonicalValue *parameters = Get(node, "parameters");
  return parameters != nullptr && parameters->is_object() ? *parameters : kEmpty;
}

// ---------------------------------------------------------------------------
// The catalog document (catalog v4 JSON form).
// ---------------------------------------------------------------------------

class CatalogDoc {
 public:
  explicit CatalogDoc(const CanonicalValue &catalog) : types_(Get(catalog, "schema_types")) {
    if (const CanonicalValue *entries = Get(catalog, "entries"); entries != nullptr && entries->is_array())
      for (const auto &entry : entries->as_array())
        if (const std::string id = Text(Get(entry, "id")); !id.empty())
          entries_.emplace(id, &entry);
  }
  [[nodiscard]] const CanonicalValue *Entry(const std::string_view node_id) const {
    const auto found = entries_.find(node_id);
    return found == entries_.end() ? nullptr : found->second;
  }
  [[nodiscard]] static const CanonicalValue *Parameter(const CanonicalValue *entry, const std::string_view id) {
    const CanonicalValue *parameters = Get(entry, "parameters");
    if (parameters == nullptr || !parameters->is_array())
      return nullptr;
    for (const auto &parameter : parameters->as_array())
      if (Text(Get(parameter, "id")) == id)
        return &parameter;
    return nullptr;
  }
  /// A schema with its `schema_ref`s followed (`#/schema_types/<name>`).
  [[nodiscard]] const CanonicalValue *Resolve(const CanonicalValue *schema) const {
    for (std::size_t hops = 0U; schema != nullptr && hops < 32U; ++hops) {
      const std::string reference = Text(Get(*schema, "schema_ref"));
      if (reference.empty())
        return schema;
      constexpr std::string_view kPrefix = "#/schema_types/";
      if (reference.compare(0U, kPrefix.size(), kPrefix) != 0)
        return nullptr;
      schema = Get(types_, reference.substr(kPrefix.size()));
    }
    return nullptr;
  }
  [[nodiscard]] const CanonicalValue *Type(const std::string_view name) const { return Get(types_, name); }
  /// `blackboard.reads[*].key_parameter`, in order, each once.
  [[nodiscard]] std::vector<std::string> ReadParameters(const std::string_view node_id) const {
    std::vector<std::string> reads;
    const CanonicalValue *rows = Get(Get(Entry(node_id), "blackboard"), "reads");
    if (rows != nullptr && rows->is_array())
      for (const auto &row : rows->as_array())
        if (const std::string parameter = Text(Get(row, "key_parameter"));
            !parameter.empty() && std::find(reads.begin(), reads.end(), parameter) == reads.end())
          reads.push_back(parameter);
    return reads;
  }

 private:
  const CanonicalValue *types_;
  std::map<std::string, const CanonicalValue *, std::less<>> entries_;
};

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

/// `_interrupt_state_references`: an exact `interrupt_state.<id>` string, or
/// `key.interrupt_state.<id>` inside a formula.
void InterruptStateReferences(const CanonicalValue &value, std::set<std::string> &found) {
  static const std::regex kReference(
      R"((^|[^A-Za-z0-9_.])key\.interrupt_state\.([a-z][a-z0-9_]*(?:\.[a-z][a-z0-9_]*)*))");
  static const std::regex kIdentifier(R"(^[a-z][a-z0-9_.-]*$)");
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
      const std::string &text = item->as_string();
      const std::string prefix = std::string(kInterruptStateNamespace) + ".";
      if (text.compare(0U, prefix.size(), prefix) == 0) {
        const std::string rule = text.substr(prefix.size());
        if (std::regex_match(rule, kIdentifier))
          found.insert(rule);
        continue;
      }
      for (auto it = std::sregex_iterator(text.begin(), text.end(), kReference); it != std::sregex_iterator();
           ++it) {
        std::string rule = (*it)[2].str();
        const auto end = static_cast<std::size_t>(it->position(0) + it->length(0));
        // `key.interrupt_state.a.size()`: the last segment is a call.
        if (end < text.size() && text[end] == '(' && rule.find('.') != std::string::npos)
          rule = rule.substr(0U, rule.rfind('.'));
        found.insert(rule);
      }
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
/// (`_value_source_destination`, `_expression_destination`).
[[nodiscard]] std::variant<expr::ValueKind, TypedError> ExpressionDestination(
    const CatalogDoc &catalog, const CanonicalValue &node, const std::string &path,
    const std::map<std::string, KeyDeclaration, std::less<>> &keys) {
  const std::string node_id = Text(Get(node, "node_id"));
  const std::string where = Text(Get(node, "instance_id")) + ".value_sources." + path;
  deployment::ValuePath segments;
  try {
    segments = deployment::parse_value_path(path);
  } catch (const deployment::ValuePathError &error) {
    return Unreadable(where, error.what());
  }
  if (segments.empty() || !std::holds_alternative<std::string>(segments.front()))
    return Unreadable(where, "the path names no parameter");
  const CanonicalValue *parameter =
      CatalogDoc::Parameter(catalog.Entry(node_id), std::get<std::string>(segments.front()));
  if (parameter == nullptr)
    return Unreadable(where, "the parameter is not in the catalog");
  // A parameter names its type inline (`schema`) or by reference
  // (`schema_ref`, catalog.py: both are the parameter's schema).
  const CanonicalValue *schema = Get(*parameter, "schema");
  if (schema == nullptr && Get(*parameter, "schema_ref") != nullptr)
    schema = parameter;
  if (const CanonicalValue *from_key = Get(catalog.Resolve(schema), "value_type_from_key")) {
    const std::string key = Text(Get(Parameters(node), Text(from_key)));
    const auto found = keys.find(key);
    if (found == keys.end())
      return Unreadable(where, "the key its value type comes from is undeclared");
    if (segments.size() == 1U) {
      const auto kind = ExpressionKind(found->second.type);
      if (!kind.has_value())
        return Unreadable(where, "a formula cannot compute a " + found->second.type);
      return *kind;
    }
    schema = catalog.Type("stored_pose");
  }
  for (std::size_t index = 1U; index < segments.size(); ++index) {
    const CanonicalValue *concrete = catalog.Resolve(schema);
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
      return Unreadable(where, "the path names no field of the parameter");
  }
  const CanonicalValue *concrete = catalog.Resolve(schema);
  const auto kind = Get(concrete, "semantic_type") != nullptr ? std::nullopt
                                                              : ExpressionKind(Text(Get(concrete, "type")));
  if (!kind.has_value())
    return Unreadable(where, "a formula cannot compute this value");
  return *kind;
}

/// The robot of an Active TCP selector node, or nullopt.
[[nodiscard]] std::optional<std::pair<std::string, std::string>> SelectorTarget(const CanonicalValue &node) {
  if (!SelectorKind(Text(Get(node, "node_id"))))
    return std::nullopt;
  const CanonicalValue *target = Get(Parameters(node), "target");
  const std::string component = Text(Get(target, "component_id"));
  const std::string command = Text(Get(target, "command_target_id"));
  if (component.empty() || command.empty())
    return std::nullopt;
  return std::make_pair(component, command);
}

/// executable_node_resolver.py `_derived_active_tcp_key`.
[[nodiscard]] std::optional<std::string> DerivedActiveTcpKey(const std::string_view node_id,
                                                             const CanonicalValue &parameters) {
  CanonicalValue selector;
  if (node_id == "motion.set_tcp") {
    const CanonicalValue *tcp = Get(parameters, "tcp");
    selector = tcp != nullptr ? *tcp : CanonicalValue();
  } else if (MotionKind(node_id) || OneOf(node_id, kPlanningKinds)) {
    const CanonicalValue *endpoint = Get(parameters, "tcp_endpoint");
    selector = endpoint != nullptr ? *endpoint : CanonicalValue(Object{{"kind", Str("current")}});
  } else {
    return std::nullopt;
  }
  if (Text(Get(selector, "kind")) != "current")
    return std::nullopt;
  const CanonicalValue *target = Get(parameters, "target");
  const std::string component = Text(Get(target, "component_id"));
  const std::string command = Text(Get(target, "command_target_id"));
  if (component.empty() || command.empty())
    return std::nullopt;
  return ActiveTcpKey(component, command);
}

// ---------------------------------------------------------------------------
// The tree (tree.hpp).
// ---------------------------------------------------------------------------

[[nodiscard]] std::optional<NodeKind> CompositeKind(const std::string_view node_id) {
  if (node_id == "sequence")
    return NodeKind::kSequence;
  if (node_id == "fallback")
    return NodeKind::kFallback;
  if (node_id == "parallel")
    return NodeKind::kParallel;
  if (node_id == "inverter")
    return NodeKind::kInverter;
  if (node_id == "repeat")
    return NodeKind::kRepeat;
  if (node_id == "retry")
    return NodeKind::kRetry;
  return std::nullopt;
}

/// The authored `value_sources` of a node, in their (canonical) order.
[[nodiscard]] std::vector<std::pair<std::string, ValueSourceSpec>> ValueSources(const CanonicalValue &node) {
  std::vector<std::pair<std::string, ValueSourceSpec>> sources;
  const CanonicalValue *rows = Get(node, "value_sources");
  if (rows == nullptr || !rows->is_object())
    return sources;
  for (const auto &[path, row] : rows->as_object()) {
    ValueSourceSpec spec;
    spec.kind = Text(Get(row, "kind"));
    if (const CanonicalValue *reference = Get(row, "reference"); reference != nullptr && reference->is_string())
      spec.reference = reference->as_string();
    if (const CanonicalValue *field = Get(row, "field"); field != nullptr && field->is_string())
      spec.field = field->as_string();
    if (const CanonicalValue *text = Get(row, "expression"); text != nullptr && text->is_string())
      spec.expression = text->as_string();
    sources.emplace_back(path, std::move(spec));
  }
  return sources;
}

[[nodiscard]] AttemptInputRequest InputRequest(const CanonicalValue &node, const CatalogDoc &catalog) {
  AttemptInputRequest request;
  request.node_id = Text(Get(node, "node_id"));
  request.node_instance_id = Text(Get(node, "instance_id"));
  request.parameters = Parameters(node).as_object();
  request.value_sources = ValueSources(node);
  request.blackboard_read_parameters = catalog.ReadParameters(request.node_id);
  request.derived_active_tcp_key = DerivedActiveTcpKey(request.node_id, Parameters(node));
  return request;
}

/// The NodeSpec tree of the captured Program, the leaves' captures and the
/// composites resolved per attempt.
struct TreeParts {
  NodeSpec root;
  std::map<std::string, LeafCapture, std::less<>> leaves;
  std::map<std::string, AttemptInputRequest> composites;
};

[[nodiscard]] std::optional<TypedError> BuildSpec(const CanonicalValue &node, const CapturedProgram &program,
                                                  const CatalogDoc &catalog, const CatalogParameterRules &rules,
                                                  TreeParts &parts, NodeSpec &spec, const std::size_t depth) {
  if (depth > 256U)
    return Unreadable("program.tree", "the tree is deeper than 256");
  spec.node_instance_id = Text(Get(node, "instance_id"));
  spec.node_id = Text(Get(node, "node_id"));
  const CapturedNode *captured = program.Node(spec.node_instance_id);
  if (captured == nullptr)
    return Unreadable("program.tree", "node " + spec.node_instance_id + " was not compiled");
  if (const auto composite = CompositeKind(spec.node_id); composite.has_value() && !captured->leaf) {
    spec.kind = *composite;
    const std::string_view name = CompositeParameter(spec.kind);
    if (!name.empty()) {
      bool sourced = false;
      for (const auto &[path, source] : ValueSources(node)) {
        static_cast<void>(source);
        if (path == name || path.compare(0U, name.size() + 1U, std::string(name) + ".") == 0)
          sourced = true;
      }
      if (sourced) {
        parts.composites.emplace(spec.node_instance_id, InputRequest(node, catalog));
      } else if (const CanonicalValue *authored = Get(Parameters(node), name)) {
        spec.fixed_parameter = *authored;
      } else if (const auto *catalog_parameters = rules.Parameters(spec.node_id)) {
        for (const auto &parameter : *catalog_parameters)
          if (parameter.id == name && parameter.default_value.has_value())
            spec.fixed_parameter = *parameter.default_value;
      }
    }
  } else {
    spec.kind = NodeKind::kLeaf;
    LeafCapture capture;
    capture.inputs = InputRequest(node, catalog);
    capture.hold_scope = captured->hold_scope;
    capture.holds_failure = captured->recovery_policy == RecoveryPolicy::kPauseForOperator;
    if (spec.node_id == "motion.move_until_signal" || spec.node_id == "motion.probe_search")
      if (const CanonicalValue *key = Get(Parameters(node), "stop_pose_key"); key != nullptr && key->is_string())
        capture.stop_pose_key = key->as_string();
    parts.leaves.emplace(spec.node_instance_id, std::move(capture));
  }
  if (const CanonicalValue *children = Get(node, "children"); children != nullptr && children->is_array())
    for (const auto &child : children->as_array()) {
      spec.children.emplace_back();
      if (auto refused = BuildSpec(child, program, catalog, rules, parts, spec.children.back(), depth + 1U))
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

/// `_template_value_matches`.
[[nodiscard]] bool TemplateValueMatches(const std::string_view type, const CanonicalValue &value) {
  if (type == "bool")
    return value.is_bool();
  if (type == "int64")
    return value.is_number() && std::isfinite(value.as_number()) &&
           std::floor(value.as_number()) == value.as_number() && value.as_number() >= -9223372036854775808.0 &&
           value.as_number() < 9223372036854775808.0;
  if (type == "float64")
    return value.is_number() && std::isfinite(value.as_number());
  if (type == "string")
    return value.is_string();
  if (!value.is_array())
    return false;
  return std::all_of(value.as_array().begin(), value.as_array().end(),
                     [](const CanonicalValue &item) { return item.is_string(); });
}

struct AssistantContract {
  std::map<std::string, CanonicalValue, std::less<>> endpoints;
  std::map<std::string, CanonicalValue, std::less<>> templates;
};

/// `_parse_assistant`.
[[nodiscard]] std::variant<AssistantContract, TypedError> ParseAssistant(const CanonicalValue &root) {
  if (!Exactly(root, {"ai_models", "api_version", "projection_digest", "audit_policy", "model_endpoint_aliases",
                      "modes", "prompt_templates", "instruments"}))
    return Admission("assistant_projection has wrong fields");
  if (Text(Get(root, "api_version")) != "manyforge.retained_assistant.v3")
    return Admission("retained assistant version is unsupported");
  if (!Sha256(Get(root, "projection_digest")))
    return Admission("assistant_projection.projection_digest must be an exact SHA-256 identity");
  const CanonicalValue &audit = *Get(root, "audit_policy");
  if (!audit.is_object())
    return Admission("assistant audit_policy must be an object");
  if (!Exactly(audit, {"redact_argument_values", "store_full_prompts", "store_full_responses"}))
    return Admission("assistant audit_policy has wrong fields");
  for (const auto &[name, value] : audit.as_object()) {
    static_cast<void>(name);
    if (!value.is_bool())
      return Admission("assistant audit policy must contain booleans");
  }
  const CanonicalValue &models = *Get(root, "ai_models");
  if (!models.is_array())
    return Admission("ai_models must be an array");
  std::size_t index = 0U;
  for (const auto &row : models.as_array()) {
    const std::string at = "ai_models[" + std::to_string(index++) + "]";
    if (!row.is_object())
      return Admission(at + " must be an object");
    if (!Exactly(row, {"api_key_env", "base_url", "controllable_component_id", "model"}))
      return Admission(at + " has wrong fields");
    for (const char *name : {"base_url", "controllable_component_id", "model"})
      if (!NonEmptyText(Get(row, name), 4096U))
        return Admission(std::string("ai_models.") + name + " must be bounded non-empty text");
    if (const CanonicalValue *env = Get(row, "api_key_env"); !env->is_null() && !NonEmptyText(env, 128U))
      return Admission("ai_models.api_key_env must be bounded non-empty text");
  }
  AssistantContract contract;
  const CanonicalValue &endpoints = *Get(root, "model_endpoint_aliases");
  if (!endpoints.is_array())
    return Admission("model endpoints must be an array");
  std::string previous;
  index = 0U;
  for (const auto &row : endpoints.as_array()) {
    const std::string at = "model endpoints[" + std::to_string(index++) + "]";
    if (!row.is_object())
      return Admission(at + " must be an object");
    if (!Exactly(row, {"model_endpoint_alias", "external_resource_alias", "model_id", "request_contract"}))
      return Admission(at + " has wrong fields");
    if (!NonEmptyText(Get(row, "model_endpoint_alias")))
      return Admission("model_endpoint_alias must be bounded non-empty text");
    const std::string alias = Text(Get(row, "model_endpoint_alias"));
    if (alias <= previous)
      return Admission("model endpoints are not canonical");
    previous = alias;
    if (!NonEmptyText(Get(row, "external_resource_alias")))
      return Admission("external_resource_alias must be bounded non-empty text");
    if (!NonEmptyText(Get(row, "model_id"), 4096U))
      return Admission("model_id must be bounded non-empty text");
    const CanonicalValue &raw_contract = *Get(row, "request_contract");
    if (!raw_contract.is_object())
      return Admission("request_contract must be an object");
    // `reasoning` and `sampling` apply to the bridge's chat only.
    Object kept;
    for (const auto &[name, value] : raw_contract.as_object())
      if (name != "reasoning" && name != "sampling")
        kept.emplace_back(name, value);
    const CanonicalValue request(std::move(kept));
    if (!Exactly(request, {"default_timeout_s", "max_output_tokens", "supported_image_transports",
                           "supports_image_input", "supports_json_object", "supports_response_tools",
                           "tool_call_family"}))
      return Admission(at + ".request_contract has wrong fields");
    const CanonicalValue &timeout = *Get(request, "default_timeout_s");
    const CanonicalValue &tokens = *Get(request, "max_output_tokens");
    const bool flags = Get(request, "supports_image_input")->is_bool() &&
                       Get(request, "supports_json_object")->is_bool() &&
                       Get(request, "supports_response_tools")->is_bool();
    if (!timeout.is_number() || !std::isfinite(timeout.as_number()) || !(timeout.as_number() > 0.0) ||
        timeout.as_number() > 3600.0 || !tokens.is_number() ||
        std::floor(tokens.as_number()) != tokens.as_number() || tokens.as_number() < 1.0 ||
        tokens.as_number() > 1048576.0 || !flags)
      return Admission("model request contract is invalid");
    const CanonicalValue &transports = *Get(request, "supported_image_transports");
    if (!transports.is_array())
      return Admission("supported_image_transports must be an array");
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
      return Admission("model image/tool contract is invalid");
    Object endpoint = row.as_object();
    for (auto &[name, value] : endpoint)
      if (name == "request_contract")
        value = request;
    contract.endpoints.emplace(alias, CanonicalValue(std::move(endpoint)));
  }
  const CanonicalValue &templates = *Get(root, "prompt_templates");
  if (!templates.is_array())
    return Admission("prompt templates must be an array");
  previous.clear();
  index = 0U;
  for (const auto &row : templates.as_array()) {
    const std::string at = "prompt templates[" + std::to_string(index++) + "]";
    if (!row.is_object())
      return Admission(at + " must be an object");
    if (!Exactly(row, {"content_digest", "prompt_template_id", "response_contract", "template_text", "variables",
                       "version"}))
      return Admission(at + " has wrong fields");
    if (!NonEmptyText(Get(row, "prompt_template_id")))
      return Admission("prompt_template_id must be bounded non-empty text");
    const std::string id = Text(Get(row, "prompt_template_id"));
    if (id <= previous)
      return Admission("prompt templates are not canonical");
    previous = id;
    if (!Sha256(Get(row, "content_digest")))
      return Admission("prompt template content_digest must be an exact SHA-256 identity");
    if (!NonEmptyText(Get(row, "version")))
      return Admission("prompt template version must be bounded non-empty text");
    if (!NonEmptyText(Get(row, "template_text"), 16U * 1024U))
      return Admission("prompt template text must be bounded non-empty text");
    const CanonicalValue &variables = *Get(row, "variables");
    if (!variables.is_object())
      return Admission("prompt template variables must be an object");
    std::string last;
    for (const auto &[variable, type] : variables.as_object()) {
      const std::string kind = Text(&type);
      if (variable.empty() || variable < last ||
          (kind != "bool" && kind != "float64" && kind != "int64" && kind != "string" && kind != "string_list"))
        return Admission("prompt template variables are not canonical typed declarations");
      last = variable;
    }
    const CanonicalValue &response = *Get(row, "response_contract");
    if (!response.is_object())
      return Admission("prompt response_contract must be an object");
    const std::string mode = Text(Get(response, "response_mode"));
    if (mode == "json_object") {
      if (!Exactly(response, {"response_mode"}))
        return Admission("prompt response_contract has wrong fields");
    } else if (mode == "tool_call") {
      if (!Exactly(response, {"response_mode", "tool_name", "tool_description"}))
        return Admission("prompt response_contract has wrong fields");
      if (!NonEmptyText(Get(response, "tool_name")))
        return Admission("response tool_name must be bounded non-empty text");
      if (!NonEmptyText(Get(response, "tool_description"), 16U * 1024U))
        return Admission("response tool_description must be bounded non-empty text");
    } else {
      return Admission("prompt response mode is invalid");
    }
    contract.templates.emplace(id, row);
  }
  if (contract.endpoints.empty() || contract.templates.empty())
    return Admission("Program assistant projection has no endpoint/template pair");
  return contract;
}

/// `_json_schema`'s `confidence` member is numeric, or the declaration's
/// fields cannot form a schema (the refusal).
[[nodiscard]] std::variant<bool, TypedError> NumericConfidence(const CanonicalValue &declaration) {
  const CanonicalValue *fields = Get(declaration, "fields");
  if (fields == nullptr || !fields->is_array())
    return Admission("output declaration fields must be an array");
  bool numeric = false;
  std::size_t index = 0U;
  for (const auto &field : fields->as_array()) {
    if (!field.is_object())
      return Admission("output declaration fields[" + std::to_string(index) + "] must be an object");
    ++index;
    if (!NonEmptyText(Get(field, "field")))
      return Admission("output field must be bounded non-empty text");
    const std::string name = Text(Get(field, "field"));
    const std::string type = Text(Get(field, "type"));
    if (type != "bool" && type != "float64" && type != "int64" && type != "scene_resource" && type != "string" &&
        type != "string_list" && type != "stored_pose")
      return Admission("model response field " + Repr(name) + " has unsupported type " +
                       (Get(field, "type") != nullptr && Get(field, "type")->is_string() ? Repr(type) : "None"));
    if (name == "confidence")
      numeric = type == "int64" || type == "float64";
  }
  return numeric;
}

/// `_validate_template_variable_types`.
[[nodiscard]] std::optional<TypedError> TemplateVariables(const CanonicalValue &node, const CanonicalValue &variables,
                                                          const std::map<std::string, CanonicalValue> &blackboard,
                                                          const std::map<std::string, std::string> &parameters) {
  const CanonicalValue *literals = Get(Parameters(node), "template_variables");
  const CanonicalValue empty{Object{}};
  if (literals == nullptr)
    literals = &empty;
  if (!literals->is_object())
    return Admission("template_variables must be an object");
  const CanonicalValue *sources = Get(node, "value_sources");
  if (sources == nullptr)
    sources = &empty;
  if (!sources->is_object())
    return Admission("value_sources must be an object");
  constexpr std::string_view kPrefix = "template_variables.";
  std::map<std::string, std::optional<std::string>> source_types;
  for (const auto &[path, source] : sources->as_object()) {
    if (path.compare(0U, kPrefix.size(), kPrefix) != 0)
      continue;
    if (!source.is_object())
      return Admission("value_sources." + path + " must be an object");
    const std::string kind = Text(Get(source, "kind"));
    const std::string reference = Text(Get(source, "reference"));
    std::optional<std::string> type;
    if (kind == "program_parameter") {
      if (const auto found = parameters.find(reference); found != parameters.end())
        type = found->second;
    } else if (kind == "blackboard_key") {
      if (const auto found = blackboard.find(reference); found != blackboard.end())
        if (const CanonicalValue *declared = Get(found->second, "type"); declared != nullptr && declared->is_string())
          type = declared->as_string();
    } else if (kind == "blackboard_field") {
      if (const auto found = blackboard.find(reference); found != blackboard.end())
        if (const CanonicalValue *fields = Get(found->second, "fields"); fields != nullptr && fields->is_array())
          for (const auto &row : fields->as_array())
            if (Text(Get(row, "field")) == Text(Get(source, "field"))) {
              if (const CanonicalValue *declared = Get(row, "type"); declared != nullptr && declared->is_string())
                type = declared->as_string();
              break;
            }
    }
    source_types[path.substr(kPrefix.size())] = type;
  }
  std::set<std::string> named = Names(*literals);
  for (const auto &[variable, type] : source_types) {
    static_cast<void>(type);
    named.insert(variable);
  }
  if (named != Names(variables))
    return Admission("query_model template_variables differ from the variables of its prompt template");
  for (const auto &[variable, type] : variables.as_object()) {
    const std::string declared = Text(&type);
    bool matches = false;
    if (const auto source = source_types.find(variable); source != source_types.end())
      matches = source->second.has_value() && *source->second == declared;
    else
      matches = TemplateValueMatches(declared, *Get(*literals, variable));
    if (!matches)
      return Admission("query_model template variable " + Repr(variable) + " is not the " + declared +
                       " value its prompt template declares");
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Binding readers (production_ports.py).
// ---------------------------------------------------------------------------

/// `_pose3` / `_scene_pose3`: the wire position and unit quaternion.
[[nodiscard]] std::variant<CanonicalValue, NodeFailure> WirePose(const CanonicalValue &value,
                                                                 const std::string &field) {
  if (!value.is_object())
    return Port(field + " must be a mapping");
  const CanonicalValue *position = Get(value, "position_m");
  if (position == nullptr || !position->is_array() || position->as_array().size() != 3U)
    return Port(field + ".position_m must contain 3 values");
  for (std::size_t index = 0U; index < 3U; ++index) {
    const CanonicalValue &item = position->as_array()[index];
    if (!item.is_number())
      return Port(field + ".position_m[" + std::to_string(index) + "] must be numeric");
    if (!std::isfinite(item.as_number()))
      return Port(field + ".position_m[" + std::to_string(index) + "] must be finite");
  }
  const CanonicalValue *orientation = Get(value, "orientation");
  if (orientation == nullptr || !orientation->is_object())
    return Port(field + ".orientation must be a mapping");
  if (Names(*orientation) != std::set<std::string>{"xyzw"} && Names(*orientation) != std::set<std::string>{"rpy_deg"})
    return Port(field + ".orientation must contain exactly xyzw or rpy_deg");
  auto parts = StoredPoseParts(value);
  if (auto *problem = std::get_if<std::string>(&parts))
    return Port(field + ": " + *problem);
  const PoseParts &pose = std::get<PoseParts>(parts);
  return CanonicalValue(Object{
      {"position_m", CanonicalValue(Object{{"x_m", CanonicalValue(pose.position[0])},
                                           {"y_m", CanonicalValue(pose.position[1])},
                                           {"z_m", CanonicalValue(pose.position[2])}})},
      {"orientation", CanonicalValue(Object{{"x", CanonicalValue(pose.orientation[0])},
                                            {"y", CanonicalValue(pose.orientation[1])},
                                            {"z", CanonicalValue(pose.orientation[2])},
                                            {"w", CanonicalValue(pose.orientation[3])}})}});
}

[[nodiscard]] std::variant<double, NodeFailure> Number(const CanonicalValue *value, const std::string &field) {
  if (value == nullptr || !value->is_number())
    return Port(field + " must be numeric");
  if (!std::isfinite(value->as_number()))
    return Port(field + " must be finite");
  return value->as_number();
}

/// collision_rules.py `release_with_defaults`.
[[nodiscard]] CanonicalValue ReleaseWithDefaults(const CanonicalValue &release) {
  const std::string evidence =
      Get(release, "release_evidence_mode") != nullptr ? Text(Get(release, "release_evidence_mode")) : "signed_penetration";
  const bool signed_mode = evidence != "binary_contact";
  const std::vector<std::pair<std::string, CanonicalValue>> defaults{
      {"enforce_max_start_penetration", CanonicalValue(signed_mode)},
      {"max_start_penetration_m", CanonicalValue(0.0)},
      {"min_release_progress_m", CanonicalValue(0.0)},
      {"release_tolerance_m", CanonicalValue(signed_mode ? 1e-5 : 0.0)},
      {"require_strictly_decreasing_penetration", CanonicalValue(signed_mode)},
      {"require_separation_by_end", CanonicalValue(true)},
      {"allow_recontact", CanonicalValue(false)}};
  Object out{{"release_evidence_mode", Str(evidence)}};
  for (const auto &[name, fallback] : defaults) {
    const CanonicalValue *given = Get(release, name);
    out.emplace_back(name, given != nullptr ? *given : fallback);
  }
  return CanonicalValue(std::move(out));
}

[[nodiscard]] Array Copied(const CanonicalValue *rows) {
  return rows != nullptr && rows->is_array() ? rows->as_array() : Array{};
}

/// A JSON safe integer >= 1 member, or nullopt.
[[nodiscard]] std::optional<std::uint64_t> Counter(const CanonicalValue *value) {
  if (value == nullptr || !value->is_number())
    return std::nullopt;
  const double number = value->as_number();
  if (number < 1.0 || number > 9007199254740991.0 || std::floor(number) != number)
    return std::nullopt;
  return static_cast<std::uint64_t>(number);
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

std::variant<ProgramValuesInput, TypedError> ReadProgramValues(const CanonicalValue &program,
                                                               const CanonicalValue *catalog,
                                                               const std::vector<std::string> &deployment_rule_ids) {
  if (!program.is_object())
    return Unreadable("program", "not an object");
  std::map<std::string, KeyDeclaration, std::less<>> keys;
  const CanonicalValue *rows = Get(Get(program, "blackboard"), "keys");
  if (rows != nullptr && rows->is_array()) {
    std::size_t index = 0U;
    for (const auto &row : rows->as_array()) {
      const std::string at = "program.blackboard.keys[" + std::to_string(index++) + "]";
      KeyDeclaration declaration;
      declaration.key = Text(Get(row, "key"));
      declaration.type = Text(Get(row, "type"));
      const auto access = AccessOf(Text(Get(row, "access")));
      const std::string persistence = Text(Get(row, "persistence"));
      if (declaration.key.empty() || declaration.type.empty() || !access.has_value() ||
          (persistence != "run" && persistence != "persistent"))
        return Unreadable(at, "malformed key declaration");
      declaration.access = *access;
      declaration.persistence = persistence == "persistent" ? KeyPersistence::kPersistent : KeyPersistence::kRun;
      if (const CanonicalValue *fields = Get(row, "fields"); fields != nullptr && fields->is_array()) {
        for (const auto &field : fields->as_array())
          declaration.fields.push_back(KeyField{Text(Get(field, "field")), Text(Get(field, "type"))});
        std::sort(declaration.fields.begin(), declaration.fields.end(),
                  [](const KeyField &a, const KeyField &b) { return a.name < b.name; });
      }
      if (const CanonicalValue *initial = Get(row, "initial"))
        declaration.initial = *initial;
      if (const CanonicalValue *expression = Get(row, "expression"); expression != nullptr && expression->is_string())
        declaration.expression = expression->as_string();
      std::string key = declaration.key;
      if (!keys.emplace(std::move(key), std::move(declaration)).second)
        return Unreadable(at, "the key is declared twice");
    }
  }
  // The implicit system keys (program.py `program_value_declarations`).
  std::set<std::string> groups{"all"};
  std::set<std::string> rules(deployment_rule_ids.begin(), deployment_rule_ids.end());
  WalkRoots(program, [&](const CanonicalValue &node) {
    if (const auto target = SelectorTarget(node)) {
      const std::string key = ActiveTcpKey(target->first, target->second);
      keys[key] = SystemKey(key, "tcp_entry", std::nullopt);
    }
    const std::string instance = Text(Get(node, "instance_id"));
    if (MotionKind(Text(Get(node, "node_id"))) && !instance.empty()) {
      const std::string key = NodeOutcomeKey(instance);
      keys[key] = SystemKey(key, "string", Str(kNodeOutcomeNone));
    }
    if (const CanonicalValue *named = Get(node, "execution_groups"); named != nullptr && named->is_array())
      for (const auto &group : named->as_array())
        if (group.is_string() && !group.as_string().empty())
          groups.insert(group.as_string());
    if (const CanonicalValue *parameters = Get(node, "parameters"))
      InterruptStateReferences(*parameters, rules);
    if (const CanonicalValue *sources = Get(node, "value_sources"))
      InterruptStateReferences(*sources, rules);
  });
  if (rows != nullptr && rows->is_array())
    for (const auto &row : rows->as_array())
      if (const CanonicalValue *expression = Get(row, "expression"))
        InterruptStateReferences(*expression, rules);
  for (const auto &group : groups) {
    const std::string key = MotionGroupStateKey(group);
    keys[key] = SystemKey(key, "string", Str("unavailable"));
  }
  for (const auto &rule : rules) {
    const std::string key = InterruptStateKey(rule);
    keys[key] = SystemKey(key, "string", std::nullopt);
  }

  ProgramValuesInput input;
  if (const CanonicalValue *parameters = Get(program, "parameters"); parameters != nullptr && parameters->is_array())
    for (const auto &row : parameters->as_array()) {
      const CanonicalValue *value = Get(row, "default");
      input.parameters.push_back(ParameterDeclaration{Text(Get(row, "parameter_id")), Text(Get(row, "type")),
                                                      value != nullptr ? *value : CanonicalValue()});
    }
  if (catalog != nullptr) {
    const CatalogDoc doc(*catalog);
    std::optional<TypedError> refused;
    if (const CanonicalValue *tree = Get(program, "tree"))
      Walk(*tree, [&](const CanonicalValue &node) {
        if (refused.has_value())
          return;
        const std::string instance = Text(Get(node, "instance_id"));
        for (const auto &[path, source] : ValueSources(node)) {
          if (source.kind != "expression" || !source.expression.has_value())
            continue;
          auto destination = ExpressionDestination(doc, node, path, keys);
          if (auto *problem = std::get_if<TypedError>(&destination)) {
            refused = std::move(*problem);
            return;
          }
          input.value_expressions.push_back(
              ValueSourceExpression{instance, path, *source.expression, std::get<expr::ValueKind>(destination)});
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

CanonicalValue::Array NodePolicies(const CanonicalValue &program) {
  const CanonicalValue *tree = Get(program, "tree");
  std::vector<std::pair<std::string, CanonicalValue>> rows;
  if (tree == nullptr)
    return {};
  const Object defaults{{"allow_intervention", CanonicalValue(false)}, {"max_retries", IntegerValue(0)}};
  Walk(*tree, [&](const CanonicalValue &node) {
    Object recovery = defaults;
    if (const CanonicalValue *authored = Get(node, "recovery_policy"); authored != nullptr && authored->is_object())
      for (const auto &[name, value] : authored->as_object()) {
        bool replaced = false;
        for (auto &[known, slot] : recovery)
          if (known == name) {
            slot = value;
            replaced = true;
          }
        if (!replaced)
          recovery.emplace_back(name, value);
      }
    const CanonicalValue *stop_value = Get(node, "operator_stop_policy");
    const std::string stop = stop_value != nullptr && stop_value->is_string() ? stop_value->as_string() : "inherit";
    if (!Same(CanonicalValue(recovery), CanonicalValue(defaults)) || stop != "inherit") {
      const std::string instance = Text(Get(node, "instance_id"));
      rows.emplace_back(instance, CanonicalValue(Object{{"instance_id", Str(instance)},
                                                        {"recovery_policy", CanonicalValue(std::move(recovery))},
                                                        {"operator_stop_policy", Str(stop)}}));
    }
  });
  std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  Array policies;
  for (auto &[id, row] : rows) {
    static_cast<void>(id);
    policies.push_back(std::move(row));
  }
  return policies;
}

std::string NodePolicyDigest(const CanonicalValue::Array &policies) {
  return content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(policies)));
}

std::variant<std::map<std::string, std::string, std::less<>>, TypedError> GraspLostKeys(const CanonicalValue &program) {
  std::map<std::string, std::string, std::less<>> keys;
  std::optional<TypedError> refused;
  if (const CanonicalValue *tree = Get(program, "tree"))
    Walk(*tree, [&](const CanonicalValue &node) {
      if (refused.has_value() || Text(Get(node, "node_id")) != "scene.attach_carried_object")
        return;
      const CanonicalValue &parameters = Parameters(node);
      const CanonicalValue *set_key = Get(Get(parameters, "on_grasp_lost"), "set_key");
      if (set_key == nullptr || !set_key->is_string())
        return;
      const CanonicalValue *target = Get(parameters, "target");
      const std::string name = Text(Get(target, "component_id")) + "/" + Text(Get(target, "command_target_id"));
      const auto [slot, added] = keys.emplace(name, set_key->as_string());
      if (!added && slot->second != set_key->as_string())
        refused = Error(codes::kProgramCaptureResolutionFailed,
                        "two carried-object attaches of target " + name +
                            " name different grasp-lost keys; the engine keeps one key per target",
                        {{"target", Str(name)}, {"keys", CanonicalValue(Array{Str(slot->second), *set_key})}});
    });
  if (refused.has_value())
    return std::move(*refused);
  return keys;
}

std::vector<std::string> ActiveTcpComponents(const CanonicalValue &program) {
  std::set<std::string> components;
  WalkRoots(program, [&](const CanonicalValue &node) {
    if (const auto target = SelectorTarget(node))
      components.insert(target->first);
  });
  return {components.begin(), components.end()};
}

bool UsesMockSimulation(const CanonicalValue &program) {
  bool uses = false;
  if (const CanonicalValue *tree = Get(program, "tree"))
    Walk(*tree, [&](const CanonicalValue &node) {
      const CanonicalValue *rows = Get(Parameters(node), "mock_simulation");
      uses = uses || (rows != nullptr && rows->is_array() && !rows->as_array().empty());
    });
  return uses;
}

std::optional<TypedError> RequireAssistantBind(const CanonicalValue &program,
                                               const CanonicalValue *assistant_projection) {
  const CanonicalValue *tree = Get(program, "tree");
  if (tree == nullptr || !tree->is_object())
    return Admission("Program tree must be an object");
  std::set<std::string> nodes;
  std::vector<const CanonicalValue *> queries;
  Walk(*tree, [&](const CanonicalValue &node) {
    const std::string id = Text(Get(node, "node_id"));
    if (id.compare(0U, 10U, "assistant.") == 0)
      nodes.insert(id);
    if (id == "assistant.query_model")
      queries.push_back(&node);
  });
  std::string unknown;
  for (const auto &node : nodes)
    if (node != "assistant.build_scene_selection" && node != "assistant.query_model" &&
        node != "assistant.validate_scene_selection")
      unknown += (unknown.empty() ? "" : ", ") + Repr(node);
  if (!unknown.empty())
    return Admission("Program contains unsupported assistant nodes [" + unknown + "]");
  if (queries.empty())
    return std::nullopt;
  if (assistant_projection == nullptr || assistant_projection->is_null())
    return Admission("query_model has no retained assistant projection");
  if (!assistant_projection->is_object())
    return Admission("scenario assistant projection must be null or an object");
  auto parsed = ParseAssistant(*assistant_projection);
  if (auto *refused = std::get_if<TypedError>(&parsed))
    return std::move(*refused);
  const AssistantContract &contract = std::get<AssistantContract>(parsed);
  std::map<std::string, CanonicalValue> blackboard;
  if (const CanonicalValue *rows = Get(Get(program, "blackboard"), "keys"); rows != nullptr && rows->is_array())
    for (const auto &row : rows->as_array())
      blackboard.emplace(Text(Get(row, "key")), row);
  std::map<std::string, std::string> parameters;
  if (const CanonicalValue *rows = Get(program, "parameters"); rows != nullptr && rows->is_array())
    for (const auto &row : rows->as_array())
      parameters.emplace(Text(Get(row, "parameter_id")), Text(Get(row, "type")));
  for (const CanonicalValue *node : queries) {
    const CanonicalValue *raw = Get(*node, "parameters");
    if (raw == nullptr || !raw->is_object())
      return Admission("query_model parameters must be an object");
    if (!NonEmptyText(Get(*raw, "model_endpoint_alias")))
      return Admission("model_endpoint_alias must be bounded non-empty text");
    if (!NonEmptyText(Get(*raw, "prompt_template_id")))
      return Admission("prompt_template_id must be bounded non-empty text");
    const auto endpoint = contract.endpoints.find(Text(Get(*raw, "model_endpoint_alias")));
    const auto found = contract.templates.find(Text(Get(*raw, "prompt_template_id")));
    if (endpoint == contract.endpoints.end() || found == contract.templates.end())
      return Admission("query_model references an unretained endpoint or template");
    if (auto refused = TemplateVariables(*node, *Get(found->second, "variables"), blackboard, parameters))
      return refused;
    if (!NonEmptyText(Get(*raw, "output_key")))
      return Admission("output_key must be bounded non-empty text");
    const auto declaration = blackboard.find(Text(Get(*raw, "output_key")));
    if (declaration == blackboard.end() || Text(Get(declaration->second, "type")) != "model_response")
      return Admission("query_model output key is not one declared model_response");
    const CanonicalValue *fields = Get(declaration->second, "fields");
    if (fields == nullptr || !fields->is_array() || fields->as_array().empty())
      return Admission("query_model output key has no closed response fields");
    auto numeric = NumericConfidence(declaration->second);
    if (auto *refused = std::get_if<TypedError>(&numeric))
      return std::move(*refused);
    const CanonicalValue *minimum = Get(*raw, "min_confidence");
    const bool thresholded = minimum != nullptr && !(minimum->is_number() && minimum->as_number() == 0.0);
    if (thresholded && !std::get<bool>(numeric))
      return Admission("query_model confidence threshold has no numeric output field");
    const std::string mode = Text(Get(Get(found->second, "response_contract"), "response_mode"));
    const CanonicalValue &request = *Get(endpoint->second, "request_contract");
    const auto flag = [&request](const char *name) {
      const CanonicalValue *value = Get(request, name);
      return value != nullptr && value->is_bool() && value->as_bool();
    };
    if ((mode == "json_object" && !flag("supports_json_object")) ||
        (mode == "tool_call" && !flag("supports_response_tools")))
      return Admission("query_model response mode is unsupported by its endpoint");
    const CanonicalValue *attachment_value = Get(*raw, "scene_attachment");
    const std::string attachment = attachment_value != nullptr ? Text(attachment_value) : "none";
    if (attachment == "snapshot_image") {
      const CanonicalValue *transport_value = Get(*raw, "scene_snapshot_transport");
      const std::string transport = transport_value != nullptr ? Text(transport_value) : "inline_data_url";
      bool listed = false;
      for (const auto &item : Copied(Get(request, "supported_image_transports")))
        listed = listed || Text(&item) == transport;
      if (!flag("supports_image_input") || !listed)
        return Admission("query_model image transport is unsupported by its endpoint");
    } else if (attachment != "none" && attachment != "state_json") {
      return Admission("query_model scene attachment is invalid");
    }
    // NOT HERE: `model_transport.validate_endpoint` (the model receiver's
    // site transport) and the durable audit sink (its M5 commit).
  }
  return std::nullopt;
}

std::variant<SimulationRunContext, TypedError> ReadSimulationRunContext(
    const CanonicalValue &program, const CanonicalValue &binding, const CanonicalValue *simulation_scene) {
  // program_simulation_port.py `_text`: bounded non-empty text without
  // whitespace or control characters.
  const auto text = [](const CanonicalValue *value, const std::string &field) -> std::variant<std::string, TypedError> {
    if (!SimulationIdentifierText(value))
      return Admission(field + " must be bounded non-empty identifier text");
    return value->as_string();
  };
  SimulationRunContext context;
  // `_declared_scene_resources`.
  const CanonicalValue *rows = Get(program, "scene");
  if (rows != nullptr && !rows->is_array())
    return Admission("captured Program scene is invalid");
  if (rows != nullptr)
    for (std::size_t index = 0U; index < rows->as_array().size(); ++index) {
      const auto &row = rows->as_array()[index];
      const std::string label = "captured Program scene[" + std::to_string(index) + "]";
      if (!row.is_object())
        return Admission(label + " is invalid");
      auto id = text(Get(row, "scene_resource_id"), label + ".scene_resource_id");
      if (auto *refused = std::get_if<TypedError>(&id))
        return std::move(*refused);
      if (!context.declared_scene_resources.insert(std::get<std::string>(id)).second)
        return Admission("captured Program scene resources are not unique");
    }
  // `_simulation_scene`: an object link to an undeclared object is ignored.
  if (simulation_scene != nullptr) {
    auto cell = text(Get(*simulation_scene, "cell_frame_id"), "simulation_scene.cell_frame_id");
    if (auto *refused = std::get_if<TypedError>(&cell))
      return std::move(*refused);
    context.cell_frame_id = std::get<std::string>(std::move(cell));
    for (const auto &row : Copied(Get(*simulation_scene, "scene_entities"))) {
      const std::string resource = Text(Get(row, "scene_resource_id"));
      if (!context.declared_scene_resources.contains(resource))
        continue;
      auto entity = text(Get(row, "entity"), "simulator entity");
      if (auto *refused = std::get_if<TypedError>(&entity))
        return std::move(*refused);
      context.scene_entities[resource] = std::get<std::string>(std::move(entity));
    }
  }
  // `_target_frames`.
  const CanonicalValue *frames = Get(binding, "frame_bindings");
  if (frames != nullptr && !frames->is_array())
    return Admission("captured Program Binding frame bindings are invalid");
  if (frames != nullptr)
    for (std::size_t index = 0U; index < frames->as_array().size(); ++index) {
      const auto &row = frames->as_array()[index];
      const std::string label = "captured Program Binding frame_bindings[" + std::to_string(index) + "]";
      if (!row.is_object())
        return Admission(label + " is invalid");
      const CanonicalValue *reference = Get(row, "reference");
      if (reference == nullptr || !reference->is_object())
        return Admission(label + ".reference is invalid");
      auto component = text(Get(*reference, "component_id"), "captured Program Binding frame component_id");
      if (auto *refused = std::get_if<TypedError>(&component))
        return std::move(*refused);
      auto frame = text(Get(*reference, "frame_id"), "captured Program Binding frame_id");
      if (auto *refused = std::get_if<TypedError>(&frame))
        return std::move(*refused);
      auto compiled = text(Get(row, "compiled_frame_name"), "captured Program Binding compiled_frame_name");
      if (auto *refused = std::get_if<TypedError>(&compiled))
        return std::move(*refused);
      if (!context.target_frames
               .emplace(std::pair{std::get<std::string>(std::move(component)), std::get<std::string>(std::move(frame))},
                        std::get<std::string>(std::move(compiled)))
               .second)
        return Admission("captured Program Binding frame reference is ambiguous");
    }
  return context;
}

bool ScenarioHasSimulator(const CanonicalValue *manager_graph) {
  const CanonicalValue *graph = manager_graph != nullptr ? Get(*manager_graph, "cell_graph") : nullptr;
  const CanonicalValue *components = Get(graph, "controllable_components");
  if (components == nullptr || !components->is_array())
    return false;
  for (const auto &row : components->as_array())
    if (Text(Get(row, "component_type_id")).rfind(kSimulatorComponentTypePrefix, 0) == 0)
      return true;
  return false;
}

std::optional<TypedError> RequireSimulatorDependency(const CanonicalValue &program, const CanonicalValue &binding,
                                                     const CanonicalValue &catalog,
                                                     const CanonicalValue *manager_graph,
                                                     const std::string_view retained_bundle_id,
                                                     const std::string_view graph_revision) {
  // OD-427: the simulator owner is configured when the Scenario has a
  // simulator component (the runner's `--simulation-control-config`).
  const bool simulator_configured = ScenarioHasSimulator(manager_graph);
  const CatalogDoc doc(catalog);
  const CanonicalValue *tree = Get(program, "tree");
  if (tree == nullptr || !tree->is_object())
    return Admission("Program simulation dependency has no normalized tree");
  // `_simulation_node_requirements`, per node.
  bool simulator_node = false;
  std::set<std::tuple<std::string, std::string, std::string>> references;
  std::optional<TypedError> refused;
  static const std::set<std::string> kSimulatorCapabilities{
      "simulator.control.reset", "simulator.control.pause", "simulator.control.play", "simulator.control.step",
      "simulator.entity_state.set"};
  Walk(*tree, [&](const CanonicalValue &node) {
    if (refused.has_value())
      return;
    const CanonicalValue *parameters = Get(node, "parameters");
    if (parameters != nullptr && !parameters->is_object()) {
      refused = Admission("Program simulation dependency has invalid parameters");
      return;
    }
    const CanonicalValue *entry = doc.Entry(Text(Get(node, "node_id")));
    if (entry == nullptr)
      return;  // the compile refused an unknown kind already
    Object effective;
    if (const CanonicalValue *rows = Get(*entry, "parameters"); rows != nullptr && rows->is_array())
      for (const auto &row : rows->as_array())
        if (const CanonicalValue *fallback = Get(row, "default"))
          effective.emplace_back(Text(Get(row, "id")), *fallback);
    if (parameters != nullptr)
      for (const auto &[name, value] : parameters->as_object()) {
        bool replaced = false;
        for (auto &[known, slot] : effective)
          if (known == name) {
            slot = value;
            replaced = true;
          }
        if (!replaced)
          effective.emplace_back(name, value);
      }
    const std::string owner_api = Text(Get(Get(*entry, "execution"), "owner_api"));
    for (const auto &requirement : Copied(Get(*entry, "required_capabilities"))) {
      if (const CanonicalValue *when = Get(requirement, "when_parameter"); when != nullptr && when->is_string()) {
        const CanonicalValue *equals = Get(requirement, "when_equals");
        const CanonicalValue *current = Get(effective, when->as_string());
        if (current == nullptr || equals == nullptr || !Same(*current, *equals))
          continue;
      }
      const std::string scope = Text(Get(requirement, "scope"));
      if (owner_api == "simulator.control" && scope == "cell_global") {
        const std::string capability = Text(Get(requirement, "capability_id"));
        if (!kSimulatorCapabilities.contains(capability)) {
          refused = Admission("Configured simulator owner declares an unsupported cell-global capability: " + capability);
          return;
        }
        simulator_node = true;
      }
      if (scope == "target_binding") {
        const CanonicalValue *selected = Get(effective, Text(Get(requirement, "target_parameter")));
        // OD-432: `target_item_field` names the target field of each item of
        // a list parameter (Set outputs); every item is a target.
        std::vector<const CanonicalValue *> targets;
        if (const std::string field = Text(Get(requirement, "target_item_field")); !field.empty()) {
          if (selected == nullptr || !selected->is_array()) {
            refused = Admission("Program simulation dependency has no exact reference");
            return;
          }
          for (const auto &item : selected->as_array())
            targets.push_back(Get(item, field));
        } else {
          targets.push_back(selected);
        }
        for (const CanonicalValue *reference : targets) {
          if (reference == nullptr || !reference->is_object()) {
            refused = Admission("Program simulation dependency has no exact reference");
            return;
          }
          if (!NonEmptyText(Get(*reference, "component_id"), std::string::npos)) {
            refused = Admission("Program simulation dependency has an invalid component");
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
            refused = Admission("Program simulation dependency reference is invalid");
            return;
          }
          if (identity.empty()) {
            refused = Admission("Program simulation dependency identity is invalid");
            return;
          }
          references.emplace(kind, Text(Get(*reference, "component_id")), identity);
        }
      }
    }
  });
  if (refused.has_value())
    return refused;
  if (!simulator_node && references.empty())
    return std::nullopt;
  if (manager_graph == nullptr || manager_graph->is_null()) {
    // OWED (S2.5's start sequence): the `manager_graph` read. Without it a
    // simulator node cannot be judged; a target-bound dependency is then
    // not checked.
    if (simulator_node)
      return Admission("Program simulation dependency has no fresh captured Manager graph");
    return std::nullopt;
  }
  const CanonicalValue &projection = *manager_graph;
  const CanonicalValue *source = Get(projection, "source");
  const CanonicalValue *gaps = Get(source, "known_gaps");
  const CanonicalValue *available = Get(source, "available");
  if (Text(Get(projection, "schema_version")) != "manyforge.manager_graph_projection.v2" || source == nullptr ||
      !source->is_object() || available == nullptr || !available->is_bool() || !available->as_bool() ||
      Text(Get(source, "freshness")) != "fresh" || gaps == nullptr || !gaps->is_array() ||
      !gaps->as_array().empty() || Text(Get(projection, "retained_bundle_id")) != retained_bundle_id ||
      Text(Get(projection, "graph_revision")) != graph_revision)
    return Admission("Program simulation dependency has no fresh captured Manager graph");
  const CanonicalValue *graph = Get(projection, "cell_graph");
  if (graph == nullptr || !graph->is_object() || Text(Get(*graph, "graph_revision")) != graph_revision)
    return Admission("Program simulation dependency has no captured retained graph");
  const auto rows = [](const CanonicalValue *value) -> std::optional<const Array *> {
    if (value == nullptr || !value->is_array())
      return std::nullopt;
    for (const auto &row : value->as_array())
      if (!row.is_object())
        return std::nullopt;
    return &value->as_array();
  };
  const TypedError invalid_rows = Admission("Program simulation dependency has invalid rows");
  const auto graph_components = rows(Get(*graph, "controllable_components"));
  const auto units = rows(Get(*graph, "runtime_units"));
  if (!graph_components || !units)
    return invalid_rows;
  constexpr std::string_view kRosProfile = "manyforge.ros2_control_execution_runtime";
  const auto ros_profiles = [&](const CanonicalValue &unit) -> std::variant<const Array *, TypedError> {
    const CanonicalValue *configuration = Get(unit, "configuration");
    if (configuration == nullptr || !configuration->is_object())
      return Admission("Program simulation dependency has invalid ROS configuration");
    const auto profiles = rows(Get(*configuration, "controller_profiles"));
    if (!profiles)
      return invalid_rows;
    return *profiles;
  };
  std::optional<std::map<std::string, std::string>> dependencies;
  const auto isaac = [&](const std::string &component) -> std::variant<bool, TypedError> {
    if (!dependencies.has_value()) {
      const CanonicalValue *published = Get(projection, "component_simulator_dependencies");
      if (published == nullptr || !published->is_array())
        return Admission("Program simulation dependency has no Manager component simulator rows");
      std::map<std::string, std::string> parsed;
      for (const auto &row : published->as_array()) {
        const std::string name = Text(Get(row, "controllable_component_id"));
        const std::string simulator = Text(Get(row, "simulator"));
        if (!Exactly(row, {"controllable_component_id", "simulator"}) || name.empty() || parsed.contains(name) ||
            (simulator != "none" && simulator != "isaac"))
          return Admission("Program simulation dependency has invalid component simulator rows");
        parsed.emplace(name, simulator);
      }
      std::set<std::string> profiled;
      for (const auto &unit : **units) {
        if (Text(Get(unit, "runtime_profile_id")) != kRosProfile)
          continue;
        auto profiles = ros_profiles(unit);
        if (auto *problem = std::get_if<TypedError>(&profiles))
          return std::move(*problem);
        for (const auto &profile : *std::get<const Array *>(profiles)) {
          const CanonicalValue *name = Get(profile, "controllable_component_id");
          if (name == nullptr || !name->is_string())
            return Admission("Program simulation dependency rows do not match the ROS controller profiles");
          profiled.insert(name->as_string());
        }
      }
      std::set<std::string> named;
      for (const auto &[name, simulator] : parsed) {
        static_cast<void>(simulator);
        named.insert(name);
      }
      if (named != profiled)
        return Admission("Program simulation dependency rows do not match the ROS controller profiles");
      dependencies = std::move(parsed);
    }
    const auto found = dependencies->find(component);
    if (found == dependencies->end())
      return Admission(Repr(component));  // the runner's KeyError text
    return found->second == "isaac";
  };
  const auto components_of = [&](const std::string &component) {
    std::vector<const CanonicalValue *> matches;
    for (const auto &row : **graph_components)
      if (Text(Get(row, "controllable_component_id")) == component)
        matches.push_back(&row);
    return matches;
  };
  const TypedError unavailable =
      Admission("Cannot start Program: required simulator is unavailable for the applied cell or configured owner");
  if (simulator_node) {
    // CELL_GLOBAL means the actual applied cell, not unused Program roles.
    bool eligible = false;
    std::set<std::string> seen;
    for (const auto &unit : **units) {
      if (Text(Get(unit, "runtime_profile_id")) != kRosProfile)
        continue;
      auto profiles = ros_profiles(unit);
      if (auto *problem = std::get_if<TypedError>(&profiles))
        return std::move(*problem);
      for (const auto &profile : *std::get<const Array *>(profiles)) {
        const CanonicalValue *component = Get(profile, "controllable_component_id");
        const std::string name = Text(component);
        const auto matches = components_of(name);
        bool owned = false;
        if (matches.size() == 1U)
          for (const auto &unit_id : Copied(Get(*matches.front(), "runtime_unit_ids")))
            owned = owned || Same(unit_id, Get(unit, "runtime_unit_id") != nullptr ? *Get(unit, "runtime_unit_id")
                                                                                     : CanonicalValue());
        if (component == nullptr || !component->is_string() || seen.contains(name) || matches.size() != 1U ||
            !owned)
          return Admission("Program global simulator profile has foreign runtime ownership");
        seen.insert(name);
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
  const auto targets = rows(Get(binding, "target_bindings"));
  const auto component_rows = rows(Get(binding, "component_bindings"));
  const auto signals = rows(Get(binding, "signal_bindings"));
  if (!targets || !component_rows || !signals)
    return invalid_rows;
  std::set<std::string> selected;
  for (const auto &[kind, component, identity] : references) {
    CanonicalValue target_identity;
    if (kind == "signal") {
      const CanonicalValue wanted(Object{{"component_id", Str(component)}, {"signal_name", Str(identity)}});
      std::vector<const CanonicalValue *> matches;
      for (const auto &row : **signals)
        if (const CanonicalValue *reference = Get(row, "reference"); reference != nullptr && Same(*reference, wanted))
          matches.push_back(&row);
      if (matches.size() != 1U || Get(*matches.front(), "target") == nullptr ||
          !Get(*matches.front(), "target")->is_object())
        return Admission("Program simulation dependency has ambiguous signal binding");
      target_identity = *Get(*matches.front(), "target");
    } else {
      target_identity = CanonicalValue(Object{{"command_target_id", Str(identity)}, {"component_id", Str(component)}});
    }
    if (Text(Get(target_identity, "component_id")) != component)
      return Admission("Program simulation dependency signal crosses its component");
    std::size_t matched = 0U;
    for (const auto &row : **targets)
      if (const CanonicalValue *target = Get(row, "target"); target != nullptr && Same(*target, target_identity))
        ++matched;
    if (matched != 1U)
      return Admission("Program simulation dependency has ambiguous target binding");
    std::size_t owners = 0U;
    for (const auto &row : **component_rows)
      if (Text(Get(row, "component_id")) == component)
        ++owners;
    if (owners != 1U || !NonEmptyText(Get(target_identity, "command_target_id"), std::string::npos))
      return Admission("Program simulation dependency crosses its component binding");
    selected.insert(component);
  }
  // A provider-only I/O component has no controller profile and no
  // simulator row; its component state gates it.
  std::set<std::string> io_providers;
  const auto domains = rows(Get(*graph, "control_domains"));
  const auto control_bindings = rows(Get(*graph, "control_bindings"));
  if (!domains || !control_bindings)
    return invalid_rows;
  for (const auto &domain : **domains)
    if (Text(Get(domain, "kind")) == "provider") {
      const CanonicalValue *provider = Get(domain, "provider");
      if (provider == nullptr || !provider->is_object())
        return Admission("Program simulation dependency has invalid provider domain");
      io_providers.insert(Text(Get(*provider, "controllable_component_id")));
    }
  for (const auto &row : **control_bindings)
    io_providers.erase(Text(Get(row, "controllable_component_id")));
  bool required = false;
  for (const auto &component : selected) {
    const auto matches = components_of(component);
    if (matches.size() != 1U)
      return Admission("Program simulation dependency component is not current");
    const CanonicalValue *unit_ids = Get(*matches.front(), "runtime_unit_ids");
    std::set<std::string> distinct;
    bool valid = unit_ids != nullptr && unit_ids->is_array() && !unit_ids->as_array().empty();
    if (valid)
      for (const auto &unit_id : unit_ids->as_array())
        valid = valid && NonEmptyText(&unit_id, std::string::npos) && distinct.insert(unit_id.as_string()).second;
    if (!valid)
      return Admission("Program simulation dependency has invalid runtime ownership");
    bool seen_profile = false;
    for (const auto &unit_id : unit_ids->as_array()) {
      std::vector<const CanonicalValue *> unit_matches;
      for (const auto &unit : **units)
        if (Text(Get(unit, "runtime_unit_id")) == unit_id.as_string())
          unit_matches.push_back(&unit);
      if (unit_matches.size() != 1U)
        return Admission("Program simulation dependency runtime is not current");
      const CanonicalValue &unit = *unit_matches.front();
      const std::string profile_id = Text(Get(unit, "runtime_profile_id"));
      if (profile_id.empty())
        return Admission("Program simulation dependency has no runtime profile");
      if (profile_id != kRosProfile || io_providers.contains(component))
        continue;
      auto profiles = ros_profiles(unit);
      if (auto *problem = std::get_if<TypedError>(&profiles))
        return std::move(*problem);
      std::size_t profile_matches = 0U;
      for (const auto &profile : *std::get<const Array *>(profiles))
        if (Text(Get(profile, "controllable_component_id")) == component)
          ++profile_matches;
      // A no-output pneumatic tool is lane-free: no controller profile.
      if (profile_matches == 0U) {
        const auto grippers = rows(Get(Get(unit, "configuration"), "gripper_target_configurations"));
        bool lane_free = false;
        if (grippers)
          for (const auto &row : **grippers) {
            const CanonicalValue *pneumatic_io = Get(row, "pneumatic_io");
            lane_free = lane_free || (Text(Get(row, "controllable_component_id")) == component &&
                                      Text(Get(row, "actuation_kind")) == "pneumatic" &&
                                      (Text(Get(row, "output_mode")) == "none" ||
                                       (pneumatic_io != nullptr && !pneumatic_io->is_null())));
          }
        if (lane_free)
          continue;
      }
      if (profile_matches != 1U || seen_profile)
        return Admission("Program simulation dependency has no unique ROS controller profile");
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
    const CanonicalValue &binding, CanonicalValue::Object targets, const std::uint64_t claim_generation) {
  std::unique_ptr<ProgramBindingView> view(new ProgramBindingView());
  const auto refuse = [](const std::string &problem) {
    return Error(codes::kProgramCaptureResolutionFailed, "the captured Program Binding cannot be read: " + problem);
  };
  if (!binding.is_object())
    return refuse("not an object");
  view->binding_ = binding;
  view->binding_id_ = Text(Get(binding, "program_binding_id"));
  view->claim_generation_ = claim_generation;
  view->identity_ = {{"program_revision", Str(Text(Get(binding, "program_revision")))},
                     {"program_binding_id", Str(view->binding_id_)},
                     {"expected_graph_revision", Str(Text(Get(binding, "graph_revision")))},
                     {"expected_retained_bundle_id", Str(Text(Get(binding, "retained_bundle_id")))}};
  view->cell_id_ = Text(Get(Get(targets, "identity"), "cell_id"));
  view->targets_reply_ = std::move(targets);
  for (const auto &row : Copied(Get(binding, "frame_bindings"))) {
    const CanonicalValue *reference = Get(row, "reference");
    const std::string component = Text(Get(reference, "component_id"));
    const std::string frame = Text(Get(reference, "frame_id"));
    if (component.empty() || frame.empty())
      return refuse("a frame binding has no exact reference");
    const CanonicalValue *model = Get(row, "model_instance_id");
    if (!NonEmptyText(model))
      return refuse("a frame binding has no model instance");
    view->component_frames_[{component, frame}] = Object{{"kind", Str("component_frame")},
                                                         {"controllable_component_id", Str(component)},
                                                         {"model_instance_id", *model},
                                                         {"frame_role_id", Str(frame)}};
  }
  for (const auto &row : Copied(Get(binding, "collision_body_bindings"))) {
    const CanonicalValue *reference = Get(row, "reference");
    view->component_bodies_[Text(Get(reference, "component_id"))].insert(Text(Get(reference, "collision_body_id")));
  }
  const CanonicalValue *rows = Get(binding, "target_bindings");
  if (rows == nullptr || !rows->is_array())
    return refuse("Program Binding has no target bindings");
  for (const auto &row : rows->as_array()) {
    const CanonicalValue *reference = Get(row, "target");
    TargetRow target;
    target.component_id = Text(Get(reference, "component_id"));
    target.command_target_id = Text(Get(reference, "command_target_id"));
    if (target.component_id.empty() || target.command_target_id.empty())
      return refuse("a target binding has no exact target");
    for (const auto &capability : Copied(Get(row, "capability_bindings")))
      if (!target.capabilities.emplace(Text(Get(capability, "capability_id")), capability).second)
        return refuse("Program Binding repeats a target capability");
    const CanonicalValue *pneumatic = Get(row, "pneumatic_io");
    target.pneumatic = pneumatic != nullptr && !pneumatic->is_null();
    for (const auto &frame : Copied(Get(row, "frame_references")))
      if (Text(Get(frame, "component_id")) == target.component_id &&
          view->component_frames_.contains({target.component_id, Text(Get(frame, "frame_id"))}))
        target.frames.insert(Text(Get(frame, "frame_id")));
    for (const auto &body : Copied(Get(row, "collision_body_references")))
      if (Text(Get(body, "component_id")) == target.component_id &&
          view->component_bodies_[target.component_id].contains(Text(Get(body, "collision_body_id"))))
        target.bodies.insert(Text(Get(body, "collision_body_id")));
    const auto key = std::make_pair(target.component_id, target.command_target_id);
    if (!view->targets_.emplace(key, std::move(target)).second)
      return refuse("Program Binding repeats a target");
  }
  for (const auto &row : Copied(Get(binding, "signal_bindings"))) {
    const CanonicalValue *reference = Get(row, "reference");
    const auto key = std::make_pair(Text(Get(reference, "component_id")), Text(Get(reference, "signal_name")));
    if (!view->signals_
             .emplace(key, Signal{Text(Get(row, "value_type")), Text(Get(row, "direction")),
                                  Text(Get(row, "transition_capability"))})
             .second)
      return refuse("signal binding repeats");
  }
  for (const auto &row : Copied(Get(binding, "collision_rule_spring_sliders"))) {
    const CanonicalValue *body = Get(row, "body");
    view->spring_sliders_[{Text(Get(body, "component_id")), Text(Get(body, "collision_body_id"))}] = row;
  }
  return view;
}

std::variant<TargetBinding, NodeFailure> ProgramBindingView::Target(const CanonicalValue &reference) const {
  if (!reference.is_object())
    return Port("target must be a mapping");
  if (!NonEmptyText(Get(reference, "component_id")))
    return Port("target.component_id must be bounded non-empty text");
  if (!NonEmptyText(Get(reference, "command_target_id")))
    return Port("target.command_target_id must be bounded non-empty text");
  const std::string component = Text(Get(reference, "component_id"));
  const std::string command = Text(Get(reference, "command_target_id"));
  const auto found = targets_.find({component, command});
  if (found == targets_.end())
    return Port("Program Binding has no target " + ReprPair(component, command));
  TargetBinding target;
  target.component_id = component;
  target.command_target_id = command;
  for (const auto &[capability, row] : found->second.capabilities) {
    static_cast<void>(row);
    target.capabilities.insert(capability);
  }
  target.reference = CanonicalValue(Object{{"component_id", Str(component)}, {"command_target_id", Str(command)}});
  return target;
}

std::optional<NodeFailure> ProgramBindingView::RequireReference(const std::string_view collection,
                                                                const CanonicalValue &reference,
                                                                const std::string_view field) const {
  std::size_t matches = 0U;
  for (const auto &row : Copied(Get(binding_, collection)))
    if (const CanonicalValue *named = Get(row, "reference"); named != nullptr && Same(*named, reference))
      ++matches;
  if (matches == 0U)
    return Port(std::string(field) + " is absent from the Program Binding");
  if (matches != 1U)
    return Port(std::string(field) + " is ambiguous in the Program Binding");
  return std::nullopt;
}

std::variant<CanonicalValue, NodeFailure> ProgramBindingView::Frame(const CanonicalValue &frame,
                                                                    const std::string_view field) const {
  const std::string at(field);
  if (!frame.is_object())
    return Port(at + " must be a mapping");
  const std::string kind = Text(Get(frame, "kind"));
  if (kind == "cell_frame" && Names(frame) == std::set<std::string>{"kind"})
    return CanonicalValue(Object{{"type", Str("cell_frame")}});
  if (kind == "scene_resource" && Names(frame) == std::set<std::string>{"kind", "scene_resource_id"}) {
    if (!NonEmptyText(Get(frame, "scene_resource_id")))
      return Port(at + ".scene_resource_id must be bounded non-empty text");
    return CanonicalValue(
        Object{{"type", Str("scene_resource")}, {"scene_resource_id", *Get(frame, "scene_resource_id")}});
  }
  if (kind == "target_frame" && Names(frame) == std::set<std::string>{"kind", "frame"}) {
    const CanonicalValue &reference = *Get(frame, "frame");
    if (!reference.is_object())
      return Port(at + ".frame must be a mapping");
    if (Names(reference) != std::set<std::string>{"component_id", "frame_id"})
      return Port(at + " has a malformed frame");
    if (auto refused = RequireReference("frame_bindings", reference, field))
      return std::move(*refused);
    if (!NonEmptyText(Get(reference, "component_id")))
      return Port(at + ".frame.component_id must be bounded non-empty text");
    if (!NonEmptyText(Get(reference, "frame_id")))
      return Port(at + ".frame.frame_id must be bounded non-empty text");
    return CanonicalValue(Object{{"type", Str("component_frame")},
                                 {"frame", CanonicalValue(Object{{"component_id", *Get(reference, "component_id")},
                                                                 {"frame_id", *Get(reference, "frame_id")}})}});
  }
  return Port(at + " has an unsupported frame form");
}

bool ProgramBindingView::IsBaseFrame(const CanonicalValue &frame, const CanonicalValue &base_frame) const {
  if (frame.is_null())
    return true;
  const CanonicalValue *named = Get(frame, "frame");
  return Text(Get(frame, "kind")) == "target_frame" && named != nullptr && Same(*named, base_frame);
}

std::optional<NodeFailure> ProgramBindingView::RequireCapturedFrame(const CanonicalValue &frame,
                                                                    const std::string_view field) const {
  return RequireReference("frame_bindings", frame, field);
}

std::variant<CanonicalValue, NodeFailure> ProgramBindingView::MotionReference(const CanonicalValue &value,
                                                                              const CanonicalValue &base_frame,
                                                                              const std::string_view field) const {
  const std::string at(field);
  if (value.is_null())
    return CanonicalValue();
  if (!value.is_object())
    return Port(at + " must be a mapping");
  const std::string type = Text(Get(value, "type"));
  if (type == "cell_frame" && Names(value) == std::set<std::string>{"type"})
    return CanonicalValue(Object{{"type", Str("cell_frame")}});
  if (type == "component_frame" || type == "component_body") {
    const std::string member = type == "component_frame" ? "frame" : "body";
    const std::string local = member == "frame" ? "frame_id" : "collision_body_id";
    if (Names(value) != std::set<std::string>{"type", member})
      return Port(at + " has a malformed reference");
    const CanonicalValue &item = *Get(value, member);
    if (!item.is_object())
      return Port(at + "." + member + " must be a mapping");
    if (Names(item) != std::set<std::string>{"component_id", local})
      return Port(at + " has a malformed " + member);
    if (auto refused =
            RequireReference(member == "frame" ? "frame_bindings" : "collision_body_bindings", item, field))
      return std::move(*refused);
    if (!NonEmptyText(Get(item, "component_id")))
      return Port(at + "." + member + ".component_id must be bounded non-empty text");
    if (!NonEmptyText(Get(item, local)))
      return Port(at + "." + member + "." + local + " must be bounded non-empty text");
    return CanonicalValue(Object{{"type", Str(type)},
                                 {member, CanonicalValue(Object{{"component_id", *Get(item, "component_id")},
                                                                {local, *Get(item, local)}})}});
  }
  if (type == "scene_resource" || type == "runtime_object") {
    const std::string identity = type == "scene_resource" ? "scene_resource_id" : "runtime_object_id";
    if (Names(value) != std::set<std::string>{"type", identity})
      return Port(at + " has a malformed reference");
    if (!NonEmptyText(Get(value, identity)))
      return Port(at + "." + identity + " must be bounded non-empty text");
    return value;
  }
  if (type == "pose" && Names(value) == std::set<std::string>{"type", "pose"}) {
    // A reference pose is the moving robot's base frame by contract.
    const CanonicalValue &pose = *Get(value, "pose");
    if (!pose.is_object())
      return Port(at + ".pose must be a mapping");
    const CanonicalValue *frame = Get(pose, "frame_ref");
    if (!IsBaseFrame(frame != nullptr ? *frame : CanonicalValue(), base_frame))
      return Port(at + ".pose.frame_ref is not the selected target base frame");
    auto wire = WirePose(pose, at + ".pose");
    if (auto *failure = std::get_if<NodeFailure>(&wire))
      return std::move(*failure);
    return CanonicalValue(Object{{"type", Str("pose")}, {"pose", std::move(std::get<CanonicalValue>(wire))}});
  }
  return Port(at + " has an unsupported reference form");
}

std::variant<CanonicalValue, NodeFailure> ProgramBindingView::CollisionRules(
    const CanonicalValue &rules, const std::optional<std::string_view> leg) const {
  // collision_rules.py `sent_collision_rules`, after
  // `validate_collision_rules` on the resolved rows (production_ports.py
  // `_collision_rules`: a move's rows, a sequence's with their legs): the
  // deployment codec is the C++ port of that validator (its Apply check).
  if (!rules.is_array())
    return Port("collision_rules must be a sequence");
  try {
    static_cast<void>(deployment::decode_collision_rules(
        rules, leg.has_value() ? deployment::CollisionRuleRows::kSequence : deployment::CollisionRuleRows::kMove,
        "collision_rules"));
  } catch (const std::invalid_argument &error) {
    return Port(error.what());
  }
  Array sent;
  std::size_t index = 0U;
  for (const auto &row : rules.as_array()) {
    const std::size_t at = index++;
    if (!row.is_object())
      return Port("collision_rules[" + std::to_string(at) + "]: must be an object");
    if (leg.has_value() && Text(Get(row, "leg")) != *leg)
      continue;
    Object item{{"rule_id", Get(row, "rule_id") != nullptr ? *Get(row, "rule_id") : CanonicalValue()}};
    if (const CanonicalValue *slider = Get(row, "spring_slider")) {
      const std::string component = Text(Get(*slider, "component_id"));
      const std::string element = Text(Get(*slider, "element_id"));
      const auto found = spring_sliders_.find({component, element});
      if (found == spring_sliders_.end())
        return Port("collision_rules[" + std::to_string(at) + "].spring_slider: " + component + "/" + element +
                    " is no spring slider of a generated tool");
      item.emplace_back("a", CanonicalValue(Array{
                                 CanonicalValue(Object{{"kind", Str("collision_body")},
                                                       {"component_id", Str(component)},
                                                       {"collision_body_id", Str(element)}}),
                                 CanonicalValue(Object{{"kind", Str("attached_object")},
                                                       {"component_id", Str(component)},
                                                       {"collision_body_role_id", Str(element)}})}));
      item.emplace_back("b", CanonicalValue(Copied(Get(row, "b"))));
      Object contact;
      if (const CanonicalValue *authored = Get(row, "contact"); authored != nullptr && authored->is_object())
        contact = authored->as_object();
      const CanonicalValue &slider_row = found->second;
      contact.emplace_back("max_penetration_m",
                           Get(slider_row, "stroke_m") != nullptr ? *Get(slider_row, "stroke_m") : CanonicalValue());
      contact.emplace_back("max_compression_step_m", Get(slider_row, "max_compression_step_m") != nullptr
                                                         ? *Get(slider_row, "max_compression_step_m")
                                                         : CanonicalValue());
      contact.emplace_back("spring_group",
                           CanonicalValue(Object{{"component_id", Str(component)},
                                                 {"element_id", Str(element)},
                                                 {"axis", CanonicalValue(Copied(Get(slider_row, "axis")))}}));
      item.emplace_back("contact", CanonicalValue(std::move(contact)));
      sent.push_back(CanonicalValue(std::move(item)));
      continue;
    }
    if (Get(row, "a") != nullptr) {
      item.emplace_back("a", CanonicalValue(Copied(Get(row, "a"))));
      item.emplace_back("b", CanonicalValue(Copied(Get(row, "b"))));
    }
    if (const CanonicalValue *clearance = Get(row, "clearance_m"))
      item.emplace_back("clearance_m", *clearance);
    else if (const CanonicalValue *contact = Get(row, "contact"))
      item.emplace_back("contact", *contact);
    else
      item.emplace_back("release", ReleaseWithDefaults(Get(row, "release") != nullptr ? *Get(row, "release")
                                                                                      : CanonicalValue(Object{})));
    sent.push_back(CanonicalValue(std::move(item)));
  }
  return CanonicalValue(std::move(sent));
}

std::variant<GripperBinding, NodeFailure> ProgramBindingView::Gripper(const TargetBinding &target,
                                                                      const bool read_descriptor) const {
  const auto found = targets_.find({target.component_id, target.command_target_id});
  if (found == targets_.end())
    return Port("Program Binding has no target " + ReprPair(target.component_id, target.command_target_id));
  const auto capability = found->second.capabilities.find("tool.gripper.command");
  if (capability == found->second.capabilities.end())
    return Port("target " + ReprPair(target.component_id, target.command_target_id) +
                " lacks 'tool.gripper.command'");
  const CanonicalValue *schema = Get(capability->second, "command_schema");
  if (schema == nullptr || !schema->is_object())
    return Port("gripper command_schema must be a mapping");
  GripperBinding gripper;
  gripper.pneumatic = found->second.pneumatic;
  gripper.command_schema_id = Text(Get(*schema, "command_schema_id"));
  gripper.command_schema_revision = Text(Get(*schema, "command_schema_revision"));
  if (gripper.command_schema_id.empty())
    return Port("command_schema_id must be bounded non-empty text");
  if (gripper.command_schema_revision.empty())
    return Port("command_schema_revision must be bounded non-empty text");
  // production_ports.py `_gripper_payload`: the numeric planning preflight
  // reads no descriptor (its existing read scope); every Program gripper
  // command, a named preset and a pneumatic plan read it.
  if (!read_descriptor)
    return gripper;

  // `_gripper_descriptor`: the bound target's retained configuration, from
  // the host's `targets` read at run start.
  const auto descriptor = [&]() -> std::variant<const CanonicalValue *, NodeFailure> {
    const CanonicalValue *owner = Get(targets_reply_, "identity");
    if (Text(Get(owner, "graph_revision")) != Text(Get(binding_, "graph_revision")) ||
        Text(Get(owner, "retained_bundle_id")) != Text(Get(binding_, "retained_bundle_id")))
      return Port("gripper preset owner and captured deployment disagree");
    const CanonicalValue *inventory = Get(targets_reply_, "targets");
    if (Text(Get(inventory, "schema_version")) != "manyforge.execution_targets.v5")
      return Port("gripper preset target inventory is unsupported");
    std::vector<const CanonicalValue *> components;
    if (const CanonicalValue *rows = Get(inventory, "components"); rows != nullptr && rows->is_array())
      for (const auto &row : rows->as_array())
        if (Text(Get(row, "controllable_component_id")) == target.component_id)
          components.push_back(&row);
    if (components.size() != 1U)
      return Port("gripper preset has no unique bound component");
    std::vector<const CanonicalValue *> rows;
    const CanonicalValue *component_targets = Get(*components.front(), "targets");
    if (component_targets != nullptr && component_targets->is_array())
      for (const auto &row : component_targets->as_array())
        if (Text(Get(row, "command_target_id")) == target.command_target_id &&
            Text(Get(row, "operation_capability_id")) == "tool.gripper.command")
          rows.push_back(&row);
    if (rows.size() != 1U || Text(Get(*rows.front(), "presentation")) != "gripper")
      return Port("gripper preset has no unique bound command target");
    const CanonicalValue *command = Get(*rows.front(), "command");
    const CanonicalValue *found_descriptor = Get(command, "target_descriptor");
    if (found_descriptor == nullptr || !found_descriptor->is_object())
      return Port("gripper preset descriptor must be a mapping");
    const CanonicalValue *contracts = Get(*found_descriptor, "contracts");
    const CanonicalValue wanted_target(
        Object{{"component_id", Str(target.component_id)}, {"command_target_id", Str(target.command_target_id)}});
    const CanonicalValue *descriptor_target = Get(*found_descriptor, "target");
    const CanonicalValue *contract_schema = Get(contracts, "command_schema");
    if (Text(Get(*found_descriptor, "schema_version")) != "manyforge.manual_control_gripper_descriptor.v5" ||
        Text(Get(*found_descriptor, "controllable_component_id")) != target.component_id ||
        Text(Get(*found_descriptor, "command_target_id")) != target.command_target_id ||
        descriptor_target == nullptr || !Same(*descriptor_target, wanted_target) ||
        Text(Get(*found_descriptor, "source_kind")) != "model_role" ||
        Text(Get(command, "command_schema_id")) != gripper.command_schema_id ||
        Text(Get(command, "command_schema_revision")) != gripper.command_schema_revision ||
        contract_schema == nullptr || !Same(*contract_schema, *schema))
      return Port("gripper preset descriptor crosses its retained binding");
    return found_descriptor;
  }();
  if (auto *failure = std::get_if<NodeFailure>(&descriptor))
    return std::move(*failure);
  const CanonicalValue &row = *std::get<const CanonicalValue *>(descriptor);

  // Nulls are the existing explicitly unconfigured legacy descriptor, never
  // an inferred pneumatic kind. Missing fields are not that class.
  constexpr std::string_view kSemantics[] = {"actuation_kind", "output_mode", "completion_policy",
                                             "grasp_confirmation_policy", "command_duration_s"};
  for (const std::string_view field : kSemantics)
    if (Get(row, field) == nullptr)
      return Port("gripper descriptor omits configured semantics");
  const CanonicalValue *actuation = Get(row, "actuation_kind");
  const CanonicalValue *output = Get(row, "output_mode");
  const CanonicalValue *completion = Get(row, "completion_policy");
  const CanonicalValue *confirmation = Get(row, "grasp_confirmation_policy");
  const CanonicalValue *duration = Get(row, "command_duration_s");
  if (actuation->is_null() && output->is_null() && completion->is_null() && confirmation->is_null()) {
    if (!duration->is_null())
      return Port("unconfigured gripper has a configured duration");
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
    const bool pneumatic =
        is(actuation, "pneumatic") && is(confirmation, "not_required") &&
        ((is(output, "commanded") && is(completion, "output_delivery")) ||
         (is(output, "none") && is(completion, "no_output")) ||
         (is(output, "commanded") && is(completion, "no_output") && gripper.pneumatic));
    if (!position && !pneumatic)
      return Port("gripper descriptor has no complete configured output semantics");
    auto dwell = Number(duration, "gripper command duration");
    if (auto *failure = std::get_if<NodeFailure>(&dwell))
      return std::move(*failure);
    if (std::get<double>(dwell) < 0.0 || (position && std::get<double>(dwell) == 0.0))
      return Port("gripper configured duration is invalid");
    gripper.default_dwell_s = std::get<double>(dwell);
  }
  auto lower = Number(Get(row, "min_position"), "gripper minimum position");
  auto upper = Number(Get(row, "max_position"), "gripper maximum position");
  if (auto *failure = std::get_if<NodeFailure>(&lower))
    return std::move(*failure);
  if (auto *failure = std::get_if<NodeFailure>(&upper))
    return std::move(*failure);
  const std::string coordinate = Text(Get(row, "coordinate_kind"));
  const std::string unit = Text(Get(row, "unit"));
  if (std::get<double>(lower) > std::get<double>(upper) ||
      !((coordinate == "angular_rad" && unit == "rad") || (coordinate == "linear_m" && unit == "m")))
    return Port("gripper descriptor limits or coordinate unit are invalid");
  gripper.min_position = std::get<double>(lower);
  gripper.max_position = std::get<double>(upper);
  // `_named_gripper_position` of the open and closed aliases. An alias that
  // does not resolve keeps the runner's refusal, for a node that names it.
  const CanonicalValue *presets = Get(row, "named_presets");
  for (const char *alias : {"open", "closed"}) {
    const auto resolved = [&]() -> std::variant<CanonicalValue, std::string> {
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
      auto master = Number(Get(*matches.front(), "master_position"), "gripper preset master position");
      if (auto *failure = std::get_if<NodeFailure>(&master))
        return std::move(failure->message);
      const double value = std::get<double>(master);
      if (value < gripper.min_position || value > gripper.max_position)
        return std::string("gripper preset is outside its retained limits");
      return coordinate == "angular_rad"
                 ? CanonicalValue(Object{{"kind", Str("angular_rad")}, {"value_rad", CanonicalValue(value)}})
                 : CanonicalValue(Object{{"kind", Str("linear_m")}, {"value_m", CanonicalValue(value)}});
    }();
    if (const auto *position = std::get_if<CanonicalValue>(&resolved))
      gripper.named_positions.emplace(alias, *position);
    else
      gripper.named_refusals.emplace(alias, std::get<std::string>(resolved));
  }
  return gripper;
}

std::optional<NodeFailure> ProgramBindingView::RequireSignal(const CanonicalValue &signal, const bool output) const {
  // production_ports.py `_io_signal`.
  const std::string component = Text(Get(signal, "component_id"));
  std::string name = Text(Get(signal, "signal_name"));
  if (!signal.is_object() || component.empty() || name.empty())
    return Port("signal.component_id must be bounded non-empty text");
  const auto refuse = [&signal](const std::string_view code, const std::string &message) {
    return NodeFailure{std::string(code), std::string(code) + ": " + message,
                       {{"reason", Str(code)}, {"reference_type", Str("signal")}, {"reference", signal}},
                       {}};
  };
  const std::string key = ReprPair(component, name);
  std::optional<Signal> bound;
  constexpr std::string_view kChanged = ".changed_outside";
  if (!output && name.size() > kChanged.size() && name.compare(name.size() - kChanged.size(), kChanged.size(), kChanged) == 0) {
    // The derived changed-outside input of a sealed output.
    const CanonicalValue base(Object{{"component_id", Str(component)},
                                     {"signal_name", Str(name.substr(0U, name.size() - kChanged.size()))}});
    if (auto refused = RequireSignal(base, true))
      return refused;
    bound = Signal{"bool", "input", "sampled_only"};
  } else if (const auto found = signals_.find({component, name}); found != signals_.end()) {
    bound = found->second;
  }
  if (!bound.has_value())
    return refuse(codes::kIoSignalUnbound, "signal " + key + " is not bound");
  if (bound->value_type != "bool")
    return refuse(codes::kIoSignalTypeMismatch, "signal " + key + " is not bool");
  if (output && bound->direction != "output")
    return refuse(codes::kIoSignalDirectionMismatch, "signal " + key + " is not an output");
  if (!output && bound->direction != "input")
    return refuse(codes::kIoSignalDirectionMismatch, "signal " + key + " is not an input");
  if (!output && bound->transition_capability != "sampled_only" && bound->transition_capability != "captured")
    return refuse(codes::kIoSignalTransitionUnsupported, "signal " + key + " has unsupported transition capability");
  return std::nullopt;
}

const CanonicalValue::Object *ProgramBindingView::ComponentFrame(const std::string &component,
                                                                 const std::string &frame) const {
  const auto found = component_frames_.find({component, frame});
  return found == component_frames_.end() ? nullptr : &found->second;
}

std::variant<SceneTarget, TypedError> AppliedSceneTargets::FromApplied(const CanonicalValue::Object &applied) {
  const auto refuse = [](const std::string &problem) {
    return Error(codes::kProgramCaptureResolutionFailed, "the Applied initial scene cannot be resolved: " + problem);
  };
  const CanonicalValue *program = Get(applied, "program");
  const CanonicalValue *binding = Get(applied, "program_binding");
  if (program == nullptr || !program->is_object() || binding == nullptr || !binding->is_object())
    return refuse("the Applied selection carries no Program or Program Binding");
  auto read = ProgramBindingView::Read(*binding, {}, 0U);
  if (auto *refused = std::get_if<TypedError>(&read))
    return std::move(*refused);
  const auto &view = *std::get<std::unique_ptr<ProgramBindingView>>(read);
  SceneTarget target;
  target.capture.applied_record_digest = Text(Get(Get(applied, "source"), "record_digest"));
  if (const CanonicalValue *revision = Get(applied, "program_revision"))
    target.capture.program_revision = *revision;
  target.capture.program_binding_id = Text(Get(applied, "program_binding_id"));
  target.capture.retained_bundle_id = Text(Get(applied, "retained_bundle_id"));
  target.capture.graph_revision = Text(Get(applied, "graph_revision"));
  const Array rows = Copied(Get(*program, "scene"));
  std::vector<std::string> ids;
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    const std::string id = Text(Get(rows[index], "scene_resource_id"));
    if (id.empty())
      return refuse("initial_scene[" + std::to_string(index) + "].scene_resource_id must be bounded non-empty text");
    ids.push_back(id);
  }
  if (!std::is_sorted(ids.begin(), ids.end()) || std::adjacent_find(ids.begin(), ids.end()) != ids.end())
    return refuse("initial scene is not canonical");
  std::vector<std::pair<bool, Object>> operations;
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    const std::string field = "initial_scene[" + std::to_string(index) + "].pose";
    const CanonicalValue &row = rows[index];
    const CanonicalValue *pose = Get(row, "pose");
    const CanonicalValue *frame = Get(pose, "frame_ref");
    if (pose == nullptr || !pose->is_object() || frame == nullptr || !frame->is_object())
      return refuse(field + ".frame_ref must be a mapping");
    CanonicalValue frame_ref;
    const std::string kind = Text(Get(*frame, "kind"));
    if (kind == "cell_frame" && Names(*frame) == std::set<std::string>{"kind"}) {
      frame_ref = CanonicalValue(Object{{"kind", Str("cell_frame")}, {"cell_id", Str("")}});
    } else if (kind == "component_frame" && Names(*frame) == std::set<std::string>{"kind", "frame"}) {
      const CanonicalValue *reference = Get(*frame, "frame");
      const auto *found = view.ComponentFrame(Text(Get(reference, "component_id")), Text(Get(reference, "frame_id")));
      if (found == nullptr)
        return refuse("Program Binding has no exact initial-scene component frame");
      frame_ref = CanonicalValue(*found);
    } else {
      return refuse("initial scene pose has an invalid frame");
    }
    auto wire = WirePose(*pose, field);
    if (auto *failure = std::get_if<NodeFailure>(&wire))
      return refuse(failure->message);
    const CanonicalValue *shape_value = Get(row, "shape");
    auto shape = view.SceneShape(shape_value != nullptr ? *shape_value : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&shape))
      return refuse(failure->message);
    bool pick = false;
    for (const auto &role : Copied(Get(row, "resource_roles")))
      pick = pick || (role.is_string() && role.as_string() == "pick_object");
    operations.emplace_back(pick, Object{{"kind", Str("add_object")},
                                         {"scene_resource_id", Str(ids[index])},
                                         {"shape", std::move(std::get<CanonicalValue>(shape))},
                                         {"pose", std::move(std::get<CanonicalValue>(wire))},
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

std::variant<CanonicalValue::Object, NodeFailure> ProgramBindingView::ScenePose(const CanonicalValue &pose,
                                                                               const std::string_view field) const {
  // `_node_pose_and_frame`.
  const std::string at(field);
  if (!pose.is_object())
    return Port(at + " must be a mapping");
  const CanonicalValue *frame = Get(pose, "frame_ref");
  if (frame == nullptr || !frame->is_object())
    return Port(at + ".frame_ref must be a mapping");
  auto converted = WirePose(pose, at);
  if (auto *failure = std::get_if<NodeFailure>(&converted))
    return std::move(*failure);
  CanonicalValue wire = std::move(std::get<CanonicalValue>(converted));
  const std::string kind = Text(Get(*frame, "kind"));
  if (kind == "cell_frame" && Names(*frame) == std::set<std::string>{"kind"}) {
    if (cell_id_.empty())
      return Port("the cell identity is unknown (the run start's targets read named none)");
    return Object{{"pose", std::move(wire)},
                  {"frame_ref", CanonicalValue(Object{{"kind", Str("cell_frame")}, {"cell_id", Str(cell_id_)}})}};
  }
  if (kind == "target_frame" && Names(*frame) == std::set<std::string>{"kind", "frame"}) {
    const CanonicalValue *reference = Get(*frame, "frame");
    if (!NonEmptyText(Get(reference, "component_id")))
      return Port("frame.component_id must be bounded non-empty text");
    if (!NonEmptyText(Get(reference, "frame_id")))
      return Port("frame.frame_id must be bounded non-empty text");
    const auto found = component_frames_.find({Text(Get(reference, "component_id")), Text(Get(reference, "frame_id"))});
    if (found == component_frames_.end())
      return Port("Program Binding has no exact component frame");
    return Object{{"pose", std::move(wire)}, {"frame_ref", CanonicalValue(found->second)}};
  }
  if (kind == "scene_resource" && Names(*frame) == std::set<std::string>{"kind", "scene_resource_id"}) {
    if (!NonEmptyText(Get(*frame, "scene_resource_id")))
      return Port("scene_resource_id must be bounded non-empty text");
    return Object{{"pose", std::move(wire)},
                  {"frame_ref", CanonicalValue(Object{{"kind", Str("scene_resource")},
                                                      {"scene_resource_id", *Get(*frame, "scene_resource_id")}})}};
  }
  return Port("scene pose has an unsupported frame");
}

std::variant<CanonicalValue, NodeFailure> ProgramBindingView::SceneShape(const CanonicalValue &shape) const {
  // `_scene_shape` (field "shape").
  const std::string at = "shape";
  if (!shape.is_object())
    return Port(at + " must be a mapping");
  const std::string kind = Text(Get(shape, "type"));
  const auto triple = [&](const char *member, const std::string &where) -> std::variant<CanonicalValue, NodeFailure> {
    const CanonicalValue *values = Get(shape, member);
    if (values == nullptr || !values->is_array() || values->as_array().size() != 3U)
      return Port(where + " must contain 3 values");
    Object out;
    const char *names[] = {"x_m", "y_m", "z_m"};
    for (std::size_t index = 0U; index < 3U; ++index) {
      auto number = Number(&values->as_array()[index], where + "[" + std::to_string(index) + "]");
      if (auto *failure = std::get_if<NodeFailure>(&number))
        return std::move(*failure);
      out.emplace_back(names[index], CanonicalValue(std::get<double>(number)));
    }
    return CanonicalValue(std::move(out));
  };
  if (kind == "box" && Names(shape) == std::set<std::string>{"type", "box_dimensions_m"}) {
    auto dimensions = triple("box_dimensions_m", at + ".box_dimensions_m");
    if (auto *failure = std::get_if<NodeFailure>(&dimensions))
      return std::move(*failure);
    return CanonicalValue(
        Object{{"type", Str("box")}, {"box_dimensions_m", std::move(std::get<CanonicalValue>(dimensions))}});
  }
  if (kind == "sphere" && Names(shape) == std::set<std::string>{"type", "sphere_radius_m"}) {
    auto radius = Number(Get(shape, "sphere_radius_m"), at + ".sphere_radius_m");
    if (auto *failure = std::get_if<NodeFailure>(&radius))
      return std::move(*failure);
    return CanonicalValue(
        Object{{"type", Str("sphere")}, {"sphere_radius_m", CanonicalValue(std::get<double>(radius))}});
  }
  if (kind == "cylinder" && Names(shape) == std::set<std::string>{"type", "cylinder_radius_m", "cylinder_height_m"}) {
    auto radius = Number(Get(shape, "cylinder_radius_m"), at + ".cylinder_radius_m");
    if (auto *failure = std::get_if<NodeFailure>(&radius))
      return std::move(*failure);
    auto height = Number(Get(shape, "cylinder_height_m"), at + ".cylinder_height_m");
    if (auto *failure = std::get_if<NodeFailure>(&height))
      return std::move(*failure);
    return CanonicalValue(Object{{"type", Str("cylinder")},
                                 {"cylinder_radius_m", CanonicalValue(std::get<double>(radius))},
                                 {"cylinder_height_m", CanonicalValue(std::get<double>(height))}});
  }
  if (kind == "mesh" && Names(shape) == std::set<std::string>{"type", "mesh_resource_uri", "mesh_scale"}) {
    if (!NonEmptyText(Get(shape, "mesh_resource_uri"), 4096U))
      return Port(at + ".mesh_resource_uri must be bounded non-empty text");
    auto scale = triple("mesh_scale", at + ".mesh_scale");
    if (auto *failure = std::get_if<NodeFailure>(&scale))
      return std::move(*failure);
    return CanonicalValue(Object{{"type", Str("mesh")},
                                 {"mesh_resource_uri", *Get(shape, "mesh_resource_uri")},
                                 {"mesh_scale", std::move(std::get<CanonicalValue>(scale))}});
  }
  return Port(at + " has an unsupported shape");
}

std::variant<CarrierResolution, NodeFailure> ProgramBindingView::Carrier(const TargetBinding &target,
                                                                         const CanonicalValue &frame,
                                                                         const bool explicit_reference,
                                                                         const CanonicalValue &touch_bodies) const {
  // The attach's carrier (OD-372): the target's own component, or one
  // mounted on the target's robot (Apply checked the mount).
  if (!frame.is_object())
    return Port(std::string(explicit_reference ? "carrier_frame_ref" : "resolved carrier frame") + " must be a mapping");
  if (!NonEmptyText(Get(frame, "component_id")))
    return Port("carrier_frame_ref.component_id must be bounded non-empty text");
  if (!NonEmptyText(Get(frame, "frame_id")))
    return Port("carrier_frame_ref.frame_id must be bounded non-empty text");
  const auto found = targets_.find({target.component_id, target.command_target_id});
  if (found == targets_.end())
    return Port("Program Binding has no exact target");
  CarrierResolution carrier;
  carrier.carrier_component_id = Text(Get(frame, "component_id"));
  carrier.frame_role_id = Text(Get(frame, "frame_id"));
  carrier.own = carrier.carrier_component_id == target.component_id;
  if (explicit_reference &&
      (carrier.own ? !found->second.frames.contains(carrier.frame_role_id)
                   : !component_frames_.contains({carrier.carrier_component_id, carrier.frame_role_id})))
    return Port("Program Binding has no exact carrier frame");
  static const std::set<std::string, std::less<>> kNone;
  const auto bodies = component_bodies_.find(carrier.carrier_component_id);
  const auto &roles = carrier.own ? found->second.bodies : (bodies != component_bodies_.end() ? bodies->second : kNone);
  if (!touch_bodies.is_array())
    return Port("touch_bodies must be a sequence");
  std::set<std::string> seen;
  bool duplicate_or_absent = false;
  for (const auto &body : touch_bodies.as_array()) {
    if (!body.is_object())
      return Port("touch_body must be a mapping");
    if (Text(Get(body, "component_id")) != carrier.carrier_component_id)
      return Port("touch body belongs to another component");
    if (!NonEmptyText(Get(body, "collision_body_id")))
      return Port("touch_body.collision_body_id must be bounded non-empty text");
    const std::string role = Text(Get(body, "collision_body_id"));
    duplicate_or_absent = duplicate_or_absent || !seen.insert(role).second || !roles.contains(role);
    carrier.touch_body_roles.push_back(role);
  }
  if (duplicate_or_absent)
    return Port("touch-body roles are duplicate or absent from the binding");
  std::sort(carrier.touch_body_roles.begin(), carrier.touch_body_roles.end());
  return carrier;
}

std::optional<std::vector<std::string>> ProgramBindingView::StopChain(
    const CanonicalValue::Object &participant) const {
  // production_ports.py `_interrupt_stop_chains` (2976-3053): qualified Stop
  // stage order of the exact Targets motion row this participant used
  // (`command.stop_response.stages`), fenced on retained_bundle_id,
  // graph_revision, presentation == "motion", no stop_response_error, and
  // matching control_binding_id / control_binding_revision. Any mismatch or
  // error yields nullopt (never borrows another target's chain).
  const CanonicalValue *owner = Get(targets_reply_, "identity");
  if (Text(Get(owner, "graph_revision")) != Text(Get(binding_, "graph_revision")) ||
      Text(Get(owner, "retained_bundle_id")) != Text(Get(binding_, "retained_bundle_id")))
    return std::nullopt;
  const CanonicalValue *inventory = Get(targets_reply_, "targets");
  if (Text(Get(inventory, "schema_version")) != "manyforge.execution_targets.v5")
    return std::nullopt;
  const CanonicalValue *comp_val = Get(participant, "controllable_component_id");
  const CanonicalValue *target_val = Get(participant, "command_target_id");
  const CanonicalValue *cap_val = Get(participant, "capability_id");
  const CanonicalValue *binding_id_val = Get(participant, "control_binding_id");
  const CanonicalValue *binding_rev_val = Get(participant, "control_binding_revision");
  if (comp_val == nullptr || !comp_val->is_string() || target_val == nullptr || !target_val->is_string() ||
      cap_val == nullptr || !cap_val->is_string() || binding_id_val == nullptr || !binding_id_val->is_string() ||
      binding_rev_val == nullptr)
    return std::nullopt;
  const std::string &component_id = comp_val->as_string();
  const std::string &command_target_id = target_val->as_string();
  const std::string &capability_id = cap_val->as_string();
  std::vector<const CanonicalValue *> matches;
  if (const CanonicalValue *components = Get(inventory, "components");
      components != nullptr && components->is_array()) {
    for (const auto &component : components->as_array()) {
      if (Text(Get(component, "controllable_component_id")) != component_id)
        continue;
      const CanonicalValue *targets = Get(component, "targets");
      if (targets == nullptr || !targets->is_array())
        continue;
      for (const auto &row : targets->as_array())
        if (Text(Get(row, "command_target_id")) == command_target_id &&
            Text(Get(row, "operation_capability_id")) == capability_id)
          matches.push_back(&row);
    }
  }
  if (matches.size() != 1U || Text(Get(*matches.front(), "presentation")) != "motion")
    return std::nullopt;
  const CanonicalValue *command = Get(*matches.front(), "command");
  if (command == nullptr || !command->is_object())
    return std::nullopt;
  if (const CanonicalValue *err = Get(*command, "stop_response_error"); err != nullptr && !err->is_null())
    return std::nullopt;
  const CanonicalValue *response = Get(*command, "stop_response");
  if (response == nullptr || !response->is_object())
    return std::nullopt;
  const CanonicalValue *resp_binding_id = Get(*response, "control_binding_id");
  const CanonicalValue *resp_binding_rev = Get(*response, "control_binding_revision");
  if (resp_binding_id == nullptr || !resp_binding_id->is_string() ||
      resp_binding_id->as_string() != binding_id_val->as_string() || resp_binding_rev == nullptr ||
      !Same(*resp_binding_rev, *binding_rev_val))
    return std::nullopt;
  const CanonicalValue *stages_val = Get(*response, "stages");
  if (stages_val == nullptr || !stages_val->is_array() || stages_val->as_array().empty())
    return std::nullopt;
  std::vector<std::string> stages;
  std::set<std::string> seen;
  stages.reserve(stages_val->as_array().size());
  for (const auto &stage : stages_val->as_array()) {
    const CanonicalValue *id = Get(stage, "stage_id");
    if (id == nullptr || !id->is_string() || id->as_string().empty() || !seen.insert(id->as_string()).second)
      return std::nullopt;
    stages.push_back(id->as_string());
  }
  return stages;
}

// ===========================================================================
// The Applied Program's stored-value facts.
// ===========================================================================

std::variant<AppliedValues, TypedError> AppliedProgramValues::FromApplied(const CanonicalValue::Object &applied) {
  const std::string scenario = Text(Get(applied, "scenario_id"));
  const CanonicalValue *program = Get(applied, "program");
  if (program == nullptr || program->is_null())
    return Error(codes::kPersistentKeyProgramUnavailable, "Applied Scenario " + Repr(scenario) + " has no Program");
  const CanonicalValue *source = Get(applied, "source");
  const std::string record = Text(Get(source, "record_digest"));
  const auto apply = Counter(Get(source, "source_generation"));
  const std::string project = Text(Get(applied, "project_path"));
  if (record.empty() || !apply.has_value() || project.empty())
    return Error(codes::kPersistentKeyActivationUnavailable,
                 "the committed activation lacks the current typed origin");
  auto input = ReadProgramValues(*program, nullptr);
  if (auto *refused = std::get_if<TypedError>(&input))
    return Error(codes::kPersistentKeyProgramUnavailable, "Applied Program cannot be read: " + refused->message);
  auto compiled = ProgramValues::Compile(std::move(std::get<ProgramValuesInput>(input)));
  if (auto *refused = std::get_if<TypedError>(&compiled))
    return Error(codes::kPersistentKeyProgramUnavailable, "Applied Program cannot be read: " + refused->message);
  // `program_frame_facts` (runtime.py:5394-5419, program.py:5385-5420): when
  // the Applied selection carries committed frame facts, stored_pose writes
  // check their target_frame against that exact snapshot.
  using FrameCounts = std::map<std::pair<std::string, std::string>, std::int64_t>;
  std::optional<FrameCounts> frame_facts;
  if (const CanonicalValue *facts = Get(applied, "program_frame_facts"); facts != nullptr) {
    if (facts->is_null())
      return Error(codes::kPersistentKeyProgramUnavailable,
                   "Applied Scenario " + Repr(scenario) + " has no committed program frame facts");
    if (!facts->is_object())
      return Error(codes::kPersistentKeyActivationUnavailable,
                   "committed program frame facts are malformed");
    const std::string facts_record = Text(Get(facts, "applied_record_digest"));
    if (!facts_record.empty() && facts_record != record)
      return Error(codes::kPersistentKeyActivationUnavailable,
                   "committed program frame facts do not match the committed activation");
    FrameCounts counts;
    if (const CanonicalValue *rows = Get(facts, "frames"); rows != nullptr && rows->is_array()) {
      for (const auto &row : rows->as_array()) {
        const CanonicalValue *ref = Get(&row, "reference");
        const std::string comp = Text(Get(ref, "component_id"));
        const std::string fid = Text(Get(ref, "frame_id"));
        const auto count = Counter(Get(&row, "match_count"));
        if (!comp.empty() && !fid.empty() && count.has_value())
          counts[{comp, fid}] = static_cast<std::int64_t>(*count);
      }
    }
    frame_facts = std::move(counts);
  }
  AppliedValues values;
  values.activation.record_digest = record;
  values.activation.project_path = project;
  values.activation.apply_id = *apply;
  values.activation.program = std::get<std::shared_ptr<const ProgramValues>>(std::move(compiled));
  values.scenario_id = scenario;
  values.program_revision = Text(Get(applied, "program_revision"));
  // `_validate_persistent_value`: the check of a run's own write (access,
  // then the value against the declaration and the Program).
  values.check = [program_values = values.activation.program, frame_facts = std::move(frame_facts)](
                     const KeyDeclaration &declaration,
                     const CanonicalValue &value) -> std::optional<TypedError> {
    if (declaration.expression.has_value())
      return Error(codes::kPersistentKeyValueInvalid,
                   "blackboard key " + Repr(declaration.key) + " is computed from its expression and cannot be written");
    if (!Writable(declaration.access))
      return Error(codes::kPersistentKeyValueInvalid, "blackboard key " + Repr(declaration.key) + " is not writable");
    if (auto problem = program_values->Check(declaration, value, "blackboard key " + Repr(declaration.key)))
      return Error(codes::kPersistentKeyValueInvalid, *problem);
    if (declaration.type == "stored_pose" && frame_facts.has_value()) {
      const CanonicalValue *frame_ref = Get(&value, "frame_ref");
      if (Text(Get(frame_ref, "kind")) == "target_frame") {
        const CanonicalValue *frame = Get(frame_ref, "frame");
        const std::string comp = Text(Get(frame, "component_id"));
        const std::string fid = Text(Get(frame, "frame_id"));
        const auto found = frame_facts->find({comp, fid});
        const std::int64_t count = found != frame_facts->end() ? found->second : 0;
        if (count != 1) {
          const std::string reason = count == 0 ? "frame_missing" : "reference_ambiguous";
          return TypedError{std::string(codes::kPersistentKeyValueInvalid),
                            "blackboard key " + Repr(declaration.key) + ".frame_ref: " + reason,
                            {{"component_id", Str(comp)}, {"frame_id", Str(fid)}, {"reason", Str(reason)}},
                            {}};
        }
      }
    }
    return std::nullopt;
  };
  return values;
}

// ===========================================================================
// The run starter.
// ===========================================================================

struct ProgramRunStarter::Captured {
  CanonicalValue program;
  CanonicalValue binding;
  CanonicalValue catalog;
  std::shared_ptr<const CatalogParameterRules> rules;
  std::shared_ptr<const CapturedProgram> compiled;
  std::shared_ptr<const ProgramValues> values;
  std::string binding_id;
  std::string project_path;
  bool mock_lane{false};
  /// The Applied assistant projection (null without one), for the bind.
  CanonicalValue assistant_projection;
  /// The keys the Deployment's rules read (F6's catalog).
  std::vector<std::string> deployment_rule_keys;
  /// The Applied Deployment's object links (`simulation_scene`; null without
  /// one), for the simulator nodes (OD-427).
  CanonicalValue simulation_scene;
  // RunStarter::Admitted.
  CanonicalValue::Object targets;
  std::uint64_t claim_generation{0U};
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
    const RunId run, const CanonicalValue::Object &members, const CanonicalValue::Object &applied,
    const CanonicalValue::Object &node_environment) {
  // A new run: what an earlier start kept (one refused before its claim, or
  // one not released yet) is released, its source retired.
  for (auto it = runs_.begin(); it != runs_.end();) {
    if (it->first != run && it->second->publisher != nullptr)
      it->second->publisher->Retire();
    it = it->first != run ? runs_.erase(it) : std::next(it);
  }
  auto captured = std::make_unique<Captured>();
  const CanonicalValue *program = Get(applied, "program");
  const CanonicalValue *binding = Get(applied, "program_binding");
  const CanonicalValue *catalog = Get(node_environment, "catalog");
  if (program == nullptr || !program->is_object())
    return Admission("scenario selection has no Program object");
  if (catalog == nullptr || !catalog->is_object())
    return Unreadable("node_environment.catalog", "the node environment carries no catalog");
  captured->program = *program;
  captured->catalog = *catalog;

  // 1. The format and the compile.
  auto rules = CatalogParameterRules::FromCatalog(captured->catalog);
  if (auto *refused = std::get_if<TypedError>(&rules))
    return std::move(*refused);
  captured->rules = std::get<std::shared_ptr<const CatalogParameterRules>>(std::move(rules));
  // The Applied Deployment's global rules and the keys their conditions
  // read: F6's rule catalog at install, as the cycle owner holds it
  // (`applied.rule_catalog`; runtime.py `_applied_global_rule_ids`, the
  // host's rule catalog).
  std::vector<std::string> deployment_rule_ids;
  std::vector<std::string> deployment_rule_keys;
  if (const CanonicalValue *catalog_rows = Get(applied, "rule_catalog");
      catalog_rows != nullptr && catalog_rows->is_array()) {
    std::set<std::string> keys;
    for (const auto &row : catalog_rows->as_array()) {
      const std::string rule_id = Text(Get(row, "rule_id"));
      if (rule_id.empty())
        continue;
      deployment_rule_ids.push_back(rule_id);
      if (const CanonicalValue *read = Get(row, "read_keys"); read != nullptr && read->is_array())
        for (const auto &key : read->as_array())
          if (key.is_string())
            keys.insert(key.as_string());
    }
    std::sort(deployment_rule_ids.begin(), deployment_rule_ids.end());
    deployment_rule_keys.assign(keys.begin(), keys.end());
  }
  captured->deployment_rule_keys = deployment_rule_keys;
  if (const CanonicalValue *scene = Get(applied, "simulation_scene"))
    captured->simulation_scene = *scene;
  // The simulator first, as the runner (runtime.py `start_run`:
  // `_simulation_context_requirement` before the admission and the rule
  // check), with its code (`program_run_admission_failed`).
  if (binding == nullptr || !binding->is_object())
    return Admission("scenario selection has no Program Binding object");
  if (auto refused = RequireSimulatorDependency(captured->program, *binding, captured->catalog,
                                                Get(applied, "manager_graph"),
                                                Text(Get(applied, "retained_bundle_id")),
                                                Text(Get(applied, "graph_revision"))))
    return std::move(*refused);
  auto compiled = CompileCapturedProgram(captured->program, *captured->rules, deployment_rule_keys);
  if (auto *refused = std::get_if<TypedError>(&compiled))
    return std::move(*refused);
  captured->compiled = std::make_shared<const CapturedProgram>(std::get<CapturedProgram>(std::move(compiled)));

  // 2. The Applied identities (build_program_run_admission).
  captured->binding = *binding;
  if (Text(Get(members, "scenario_id")) != Text(Get(applied, "scenario_id")))
    return Admission("scenario Program selection changed scenario ID");
  if (Text(Get(members, "source_document_digest")) != Text(Get(applied, "source_document_digest")))
    return Admission("Scenario source document changed during Run admission");
  const std::string mode = Text(Get(applied, "assistant_mode"));
  const CanonicalValue *projection = Get(applied, "assistant_projection");
  const bool has_projection = projection != nullptr && !projection->is_null();
  if (mode != "required" && mode != "optional" && mode != "forbidden")
    return Admission("scenario assistant mode is invalid");
  if (has_projection && !projection->is_object())
    return Admission("scenario assistant projection must be null or an object");
  if (mode == "required" && !has_projection)
    return Admission("scenario requires an absent assistant projection");
  if (mode == "forbidden" && has_projection)
    return Admission("scenario forbids a present assistant projection");
  const CanonicalValue *environment = Get(*binding, "node_environment");
  if (environment == nullptr ||
      !Exactly(*environment, {"catalog_id", "content_version", "catalog_digest", "environment_digest"}))
    return Admission("scenario Program Binding has an invalid node environment");
  if (Text(Get(*environment, "catalog_id")) != Text(Get(node_environment, "catalog_id")) ||
      Text(Get(*environment, "content_version")) != Text(Get(node_environment, "content_version")))
    return Admission("scenario Program catalog contract is unsupported by this runner");
  const std::string program_revision = Text(Get(applied, "program_revision"));
  captured->binding_id = Text(Get(applied, "program_binding_id"));
  if (Text(Get(*program, "program_revision")) != program_revision ||
      Text(Get(*binding, "program_binding_id")) != captured->binding_id ||
      Text(Get(*binding, "program_revision")) != program_revision ||
      Text(Get(*binding, "retained_bundle_id")) != Text(Get(applied, "retained_bundle_id")) ||
      Text(Get(*binding, "graph_revision")) != Text(Get(applied, "graph_revision")) ||
      Text(Get(*environment, "environment_digest")) != Text(Get(applied, "node_environment_digest")))
    return Admission("scenario Program, binding, and retained identities disagree");
  const Array policies = NodePolicies(captured->program);
  const CanonicalValue *bound_policies = Get(*binding, "node_policies");
  if (bound_policies == nullptr || !bound_policies->is_array())
    return Admission("Program Binding node_policies must be one bounded required list");
  if (!Same(*bound_policies, CanonicalValue(policies)))
    return Admission("Program Binding node_policies do not exactly equal the selected Program");
  // The owner identities: the selection's, role-sorted, and this engine's
  // `program_runner` (ProgramRunOwner.start).
  std::vector<std::pair<std::string, CanonicalValue>> owners;
  const CanonicalValue *identities = Get(applied, "owner_identities");
  if (identities == nullptr || !identities->is_array())
    return Admission("Applied Program publication has no exact owner identities");
  for (const auto &identity : identities->as_array()) {
    if (!Exactly(identity, {"role", "application_start_id"}))
      return Admission("scenario selection has a malformed owner identity");
    owners.emplace_back(Text(Get(identity, "role")),
                        CanonicalValue(Object{{"role", *Get(identity, "role")},
                                              {"application_start_id", *Get(identity, "application_start_id")}}));
  }
  for (const auto &[role, identity] : owners) {
    static_cast<void>(identity);
    if (role == "program_runner")
      return Admission("admitted owner identities must be unique, role-sorted, and exclude the local Program runner");
  }
  owners.emplace_back("program_runner", CanonicalValue(Object{{"role", Str("program_runner")},
                                                              {"application_start_id", Str(config_.application_start_id)}}));
  std::sort(owners.begin(), owners.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  for (std::size_t index = 1U; index < owners.size(); ++index)
    if (owners[index].first == owners[index - 1U].first)
      return Admission("scenario selection repeats an owner role");
  Array owner_identities;
  for (auto &[role, identity] : owners) {
    static_cast<void>(role);
    owner_identities.push_back(std::move(identity));
  }
  // The Program's values (keys, parameters, formulas).
  auto values_input = ReadProgramValues(captured->program, &captured->catalog, deployment_rule_ids);
  if (auto *refused = std::get_if<TypedError>(&values_input))
    return std::move(*refused);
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
    captured->assistant_projection = *projection;

  auto grasp = GraspLostKeys(captured->program);
  if (auto *refused = std::get_if<TypedError>(&grasp))
    return std::move(*refused);

  Described described;
  FillOwnerSetup(*captured->compiled, described.owner);
  // The leaves that author Mock rows: the run's first Mock START gates the
  // Mock pause (production_ports.py `record_run_paused`).
  if (const CanonicalValue *tree = Get(captured->program, "tree"))
    Walk(*tree, [&](const CanonicalValue &node) {
      const CanonicalValue *rows = Get(Parameters(node), "mock_simulation");
      if (rows != nullptr && rows->is_array() && !rows->as_array().empty())
        if (const auto leaf = described.owner.leaves.find(Text(Get(node, "instance_id")));
            leaf != described.owner.leaves.end())
          leaf->second.mock_script = true;
    });
  described.owner.program = captured->compiled;
  described.owner.grasp_lost_keys = std::get<std::map<std::string, std::string, std::less<>>>(std::move(grasp));
  described.owner.active_tcp_components = ActiveTcpComponents(captured->program);
  // runtime.py `_active_tcp_targets` (3834-3845).
  if (const CanonicalValue *rows = Get(Get(applied, "program_binding"), "target_bindings");
      rows != nullptr && rows->is_array())
    for (const auto &row : rows->as_array()) {
      if (Get(row, "robot_tcps") == nullptr)
        continue;
      const std::string robot = Text(Get(Get(row, "target"), "component_id"));
      const std::string command = Text(Get(Get(row, "target"), "command_target_id"));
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
  captured->mock_lane = UsesMockSimulation(captured->program);
  described.owner.mock_lane = captured->mock_lane;
  const CanonicalValue *source = Get(applied, "source");
  const auto member = [&applied](const char *name) {
    const CanonicalValue *value = Get(applied, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  described.owner.capture = {
      {"schema_version", Str(kProgramRunCaptureSchema)},
      {"program_run_id", Count(run)},
      {"applied_record_digest", Get(source, "record_digest") != nullptr ? *Get(source, "record_digest") : CanonicalValue()},
      {"scenario_id", member("scenario_id")},
      {"source_document_digest", member("source_document_digest")},
      {"program_revision", member("program_revision")},
      {"program_binding_id", member("program_binding_id")},
      {"retained_bundle_id", member("retained_bundle_id")},
      {"graph_revision", member("graph_revision")},
      {"node_environment_digest", member("node_environment_digest")},
      {"node_policies", CanonicalValue(policies)},
      {"node_policy_digest", Str(NodePolicyDigest(policies))},
      {"owner_identities", CanonicalValue(std::move(owner_identities))}};
  // `register_program_run_capture`'s identities (the cycle owner adds the
  // schema, the claim generation and the run).
  described.open_run = {{"program_revision", member("program_revision")},
                        {"program_binding_id", member("program_binding_id")},
                        {"retained_bundle_id", member("retained_bundle_id")},
                        {"graph_revision", member("graph_revision")}};
  captured->project_path = Text(Get(applied, "project_path"));
  runs_[run] = std::move(captured);
  return described;
}

std::optional<TypedError> ProgramRunStarter::ReconcileStoredValues(const CanonicalValue::Object &applied) {
  // runtime.py `_reconcile_persistent_keys` (before the claim and again
  // after it): only with a register.
  if (config_.stored_values == nullptr)
    return std::nullopt;
  AppliedProgramValues source;
  auto values = source.FromApplied(applied);
  if (auto *refused = std::get_if<TypedError>(&values)) {
    // A Scenario without a Program has no stored values to follow.
    if (refused->code == codes::kPersistentKeyProgramUnavailable &&
        (Get(applied, "program") == nullptr || Get(applied, "program")->is_null()))
      return std::nullopt;
    return std::move(*refused);
  }
  static_cast<void>(config_.stored_values->Reconcile(std::get<AppliedValues>(values).activation));
  return std::nullopt;
}

std::variant<CanonicalValue, TypedError> ProgramRunStarter::NodeAvailability(
    const CanonicalValue::Object &applied, const CanonicalValue::Object &node_environment,
    const std::optional<CanonicalValue::Object> &targets) {
  // runtime.py `node_availability`: an admission failure is
  // `program_node_availability_incompatible`.
  const auto incompatible = [](const std::string &message) {
    return Error(codes::kProgramNodeAvailabilityIncompatible, message);
  };
  const CanonicalValue *program = Get(applied, "program");
  const CanonicalValue *binding = Get(applied, "program_binding");
  const CanonicalValue *catalog = Get(node_environment, "catalog");
  if (program == nullptr || !program->is_object() || binding == nullptr || !binding->is_object() ||
      catalog == nullptr || !catalog->is_object())
    return incompatible("the Applied Program, its binding or the catalog is missing");
  auto rules = CatalogParameterRules::FromCatalog(*catalog);
  if (auto *refused = std::get_if<TypedError>(&rules))
    return incompatible(refused->message);
  const auto &catalog_rules = *std::get<std::shared_ptr<const CatalogParameterRules>>(rules);
  auto compiled = CompileCapturedProgram(*program, catalog_rules);
  if (auto *refused = std::get_if<TypedError>(&compiled))
    return incompatible(refused->message);
  const CapturedProgram &captured = std::get<CapturedProgram>(compiled);
  std::set<std::string> kinds;
  for (const auto &node : captured.nodes)
    kinds.insert(node.node_id);

  // The owner facts (decided 2026-11-26).
  const auto unavailable = [](const char *reason) { return AvailabilityFact{false, {reason}}; };
  const CanonicalValue *identity = targets.has_value() ? Get(*targets, "identity") : nullptr;
  const bool host_serves = identity != nullptr &&
                           Text(Get(identity, "graph_revision")) == Text(Get(applied, "graph_revision")) &&
                           Text(Get(identity, "retained_bundle_id")) == Text(Get(applied, "retained_bundle_id"));
  const CanonicalValue *projection = Get(applied, "assistant_projection");
  const bool assistant = projection != nullptr && projection->is_object();
  AvailabilityFact simulator = unavailable("program_runtime_owner_unavailable");
  if (captured.simulator_nodes) {
    auto refused = RequireSimulatorDependency(*program, *binding, *catalog, Get(applied, "manager_graph"),
                                              Text(Get(applied, "retained_bundle_id")),
                                              Text(Get(applied, "graph_revision")));
    if (!refused.has_value())
      simulator = AvailabilityFact{};
    else if (refused->message.rfind("Cannot start Program: required simulator is unavailable", 0) != 0)
      return incompatible(refused->message);
  }
  std::map<std::string, AvailabilityFact, std::less<>> owners;
  for (const auto &port : NodeOwnerPorts(node_environment, catalog_rules)) {
    if (port == "scene_transactions")
      owners[port] = AvailabilityFact{};
    else if (port == "assistant_requests")
      owners[port] = assistant ? AvailabilityFact{} : unavailable("program_runtime_owner_unavailable");
    else if (port == "simulator_control")
      owners[port] = simulator;
    else  // the execution host's ports
      owners[port] = host_serves ? AvailabilityFact{} : unavailable("program_execution_owner_unavailable");
  }
  return ProjectNodeAvailability(node_environment, catalog_rules, Text(Get(applied, "program_binding_id")), owners,
                                 {kinds.begin(), kinds.end()});
}

void ProgramRunStarter::Admitted(const RunId run, const CanonicalValue::Object &targets,
                                 const CanonicalValue::Object &claim) {
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return;
  found->second->targets = targets;
  found->second->claim_generation = Counter(Get(claim, "claim_generation")).value_or(0U);
}

std::variant<RunSetup, TypedError> ProgramRunStarter::Build(const RunId run, RunOwner &owner, RunnerKeyMinter &keys) {
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return Error(codes::kProgramCaptureResolutionFailed, "the run was not described");
  Captured &captured = *found->second;
  // The ports' binds, where the runner made them (runtime.py: inside
  // `self._host.start_run`, after `register_program_run_capture`), in its
  // composite order: the native port, then the assistant port. A refusal is
  // the runner's generic start failure (`program_run_admission_failed`).
  // Native: the execution host still serves the captured deployment
  // (`_require_captured_deployment`), the binding is read
  // (`_parse_context`) and every I/O node's signal resolves
  // (`_validate_io_signal_nodes`).
  const CanonicalValue *identity = Get(captured.targets, "identity");
  if (Text(Get(identity, "graph_revision")) != Text(Get(captured.binding, "graph_revision")) ||
      Text(Get(identity, "retained_bundle_id")) != Text(Get(captured.binding, "retained_bundle_id")))
    return Admission("native execution owner and captured Program deployment disagree");
  auto view = ProgramBindingView::Read(captured.binding, captured.targets, captured.claim_generation);
  if (auto *refused = std::get_if<TypedError>(&view))
    return std::move(*refused);
  captured.view = std::get<std::unique_ptr<ProgramBindingView>>(std::move(view));
  if (const CanonicalValue *tree = Get(captured.program, "tree")) {
    std::optional<TypedError> refused;
    Walk(*tree, [&](const CanonicalValue &node) {
      if (refused.has_value())
        return;
      const std::string node_id = Text(Get(node, "node_id"));
      const bool output = node_id == "io.set_output" || node_id == "io.clear_outside_change";
      if (!output && node_id != "io.get_input" && node_id != "io.check_input" && node_id != "io.wait_for_input")
        return;
      const CanonicalValue *signal = Get(Parameters(node), "signal");
      if (signal != nullptr && signal->is_object())
        if (auto failure = captured.view->RequireSignal(*signal, output)) {
          refused = Admission(failure->message);
          return;
        }
    });
    if (refused.has_value())
      return std::move(*refused);
  }
  // The simulator port (program_simulation_port.py `bind`, OD-427): bound
  // for a Program with simulator nodes.
  if (captured.compiled->simulator_nodes) {
    auto simulation = ReadSimulationRunContext(captured.program, captured.binding,
                                               captured.simulation_scene.is_null() ? nullptr
                                                                                   : &captured.simulation_scene);
    if (auto *refused = std::get_if<TypedError>(&simulation))
      return std::move(*refused);
    captured.simulation =
        std::make_unique<SimulationRunContext>(std::get<SimulationRunContext>(std::move(simulation)));
    captured.simulation->scene_latch = config_.scene_latch;
  }
  // The assistant port (assistant_program_port.py `bind`).
  if (auto refused = RequireAssistantBind(
          captured.program, captured.assistant_projection.is_null() ? nullptr : &captured.assistant_projection))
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
  captured.store = std::get<std::unique_ptr<ValueStore>>(std::move(store));
  owner.AttachStore(*captured.store);

  // R15: the run's value source, its key union the keys the Program's
  // interrupt conditions read and the Program keys the Deployment's rules
  // read (F6's catalog; a rule key the Program does not declare is not the
  // run's to publish: the rule waits for it at the host).
  std::set<std::string, std::less<>> published(captured.compiled->node_rule_keys.begin(),
                                               captured.compiled->node_rule_keys.end());
  for (const auto &key : captured.deployment_rule_keys)
    if (captured.values->Find(key) != nullptr)
      published.insert(key);
  if (!published.empty()) {
    PublicationScope scope;
    scope.claim_generation = captured.claim_generation;
    scope.program_run_id = run;
    scope.program_binding_id = captured.binding_id;
    scope.active_publication_generation =
        Counter(Get(Get(captured.targets, "identity"), "active_publication_generation")).value_or(0U);
    scope.cycle_generation = run;  // the run number is the cycle generation (K-6)
    captured.publisher = std::make_unique<ValuePublisher>(scope, next_source_++, &owner);
    if (auto refused = captured.store->Subscribe(published, *captured.publisher))
      return std::move(*refused);
  }

  // The tree, its leaves and the composites resolved per attempt.
  const CanonicalValue *tree = Get(captured.program, "tree");
  if (tree == nullptr)
    return Unreadable("program.tree", "missing");
  const CatalogDoc catalog(captured.catalog);
  TreeParts parts;
  if (auto refused = BuildSpec(*tree, *captured.compiled, catalog, *captured.rules, parts, parts.root, 0U))
    return std::move(*refused);
  captured.resolver =
      std::make_unique<StoreParameterResolver>(*captured.store, *captured.rules, std::move(parts.composites));
  NodeActionServices services;
  services.store = captured.store.get();
  services.rules = captured.rules.get();
  services.binding = captured.view.get();
  services.held = &owner;
  services.after_result = &owner;
  services.frames = &owner;
  services.questions = &owner;
  services.waits = &owner;
  services.evidence = &owner;
  services.mock_lane = captured.mock_lane;
  services.model = owner.model_context();
  services.simulation = captured.simulation.get();
  captured.leaves = parts.leaves;
  captured.factory = std::make_unique<NodeActionFactory>(services, keys, std::move(parts.leaves));

  RunSetup setup;
  setup.program_run_id = run;
  setup.root = std::move(parts.root);
  setup.minimum_background_cycle =
      static_cast<Nanoseconds>(std::llround(captured.compiled->min_background_cycle_s * 1e9));
  setup.leaves = captured.factory.get();
  setup.parameters = captured.resolver.get();
  return setup;
}

std::optional<TypedError> ProgramRunStarter::ResetStoredValues(const RunId run, const CanonicalValue::Object &applied) {
  // runtime.py `_reset_persistent_keys_to_initial`: every persistent key of
  // the committed Applied project starts again from `initial:` (OD-393); a
  // refusal refuses this Reset by name and changes nothing.
  if (config_.stored_values == nullptr)
    return std::nullopt;
  AppliedProgramValues source;
  auto values = source.FromApplied(applied);
  if (auto *refused = std::get_if<TypedError>(&values)) {
    // A Scenario without a Program has no stored values to reset.
    if (refused->code == codes::kPersistentKeyProgramUnavailable &&
        (Get(applied, "program") == nullptr || Get(applied, "program")->is_null()))
      return std::nullopt;
    return Error(codes::kProgramCycleResetPersistentKeysFailed,
                 "persistent keys could not be reset to their initial values: " + refused->message,
                 {{"cause_code", Str(refused->code)}});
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

std::variant<CanonicalValue::Object, TypedError> ProgramRunStarter::PreviewNodeCorrection(
    const RunId run, const std::uint64_t run_revision, const bool held, const NodePreviewRequest &request) {
  // runtime.py `preview_node_correction`.
  const Captured *found = captured(run);
  if (found == nullptr || found->store == nullptr || found->view == nullptr || found->compiled == nullptr)
    return Error(codes::kProgramRunNotFound, "Program run " + std::to_string(run) + " is not known");
  const Captured &capture = *found;
  if (capture.compiled->program_revision != request.program_revision ||
      capture.binding_id != request.program_binding_id)
    return Error(codes::kProgramNodePreviewIdentityStale, "the preview names another captured Program");
  const auto leaf = capture.leaves.find(request.node_instance_id);
  if (!held || leaf == capture.leaves.end())
    return Error(codes::kProgramNodePreviewAttemptStale, "the preview names no exact held attempt of this node");
  const CanonicalValue::Object &identity = capture.view->IntentIdentity();
  const auto identity_of = [&identity](const char *name) {
    const CanonicalValue *value = Get(identity, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  CanonicalValue::Array paths;
  for (const auto &proposal : request.proposed)
    paths.emplace_back(proposal.path);
  auto previewed = PreviewNode(
      NodePreviewCapture{*capture.store, *capture.rules, capture.catalog, *capture.view, leaf->second}, request);
  if (auto *refused = std::get_if<TypedError>(&previewed))
    return std::move(*refused);
  NodePreviewOutcome &outcome = std::get<NodePreviewOutcome>(previewed);
  CanonicalValue unavailable;
  if (outcome.unavailable.has_value()) {
    // `message[:1024] or code`, cut on a character boundary.
    std::string message = outcome.unavailable->second;
    if (message.size() > 1024U) {
      std::size_t cut = 1024U;
      while (cut > 0U && (static_cast<unsigned char>(message[cut]) & 0xC0U) == 0x80U)
        --cut;
      message.resize(cut);
    }
    unavailable = CanonicalValue(CanonicalValue::Object{
        {"code", CanonicalValue(outcome.unavailable->first)},
        {"message", CanonicalValue(message.empty() ? outcome.unavailable->first : message)}});
  }
  return CanonicalValue::Object{
      {"schema_version", CanonicalValue(std::string(kNodePreviewIntentSchema))},
      {"request_key", CanonicalValue(request.request_key)},
      {"program_run_id", IntegerValue(static_cast<std::int64_t>(run))},
      {"run_revision", IntegerValue(static_cast<std::int64_t>(run_revision))},
      {"program_revision", CanonicalValue(capture.compiled->program_revision)},
      {"program_binding_id", CanonicalValue(capture.binding_id)},
      {"retained_bundle_id", identity_of("expected_retained_bundle_id")},
      {"graph_revision", identity_of("expected_graph_revision")},
      {"node_instance_id", CanonicalValue(request.node_instance_id)},
      {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(request.node_attempt_id))},
      {"node_id", outcome.node_id.empty() ? CanonicalValue() : CanonicalValue(outcome.node_id)},
      {"proposed_paths", CanonicalValue(std::move(paths))},
      {"parameters_digest",
       outcome.parameters_digest.has_value() ? CanonicalValue(*outcome.parameters_digest) : CanonicalValue()},
      {"target", std::move(outcome.target)},
      {"unavailable_reason", std::move(unavailable)},
      {"operation", std::move(outcome.operation)},
  };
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
