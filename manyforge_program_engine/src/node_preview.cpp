#include "manyforge_program_engine/node_preview.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "node_action_base.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/program_value_path.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

namespace manyforge::program_engine {
namespace {

/// Parameters that name a captured Program Binding row by value
/// (program_runtime.py `_BINDING_SELECTION_PARAMETERS`).
constexpr std::string_view kBindingSelectionParameters[] = {"tcp_endpoint"};

/// production_ports.py `_MOTION_NODE_IDS` and `_INTERRUPT_MOTION_NODE_IDS`.
constexpr std::string_view kMotionKinds[] = {"motion.move_to_joint_target", "motion.move_to_pose",
                                             "motion.follow_cartesian_path"};
constexpr std::string_view kInterruptMotionKinds[] = {"motion.move_until_signal", "motion.probe_search"};

[[nodiscard]] bool OneOf(const std::string_view value, const auto &set) {
  return std::find(std::begin(set), std::end(set), value) != std::end(set);
}

[[nodiscard]] TypedError Invalid(std::string message, Object details = {}) {
  TypedError error;
  error.code = std::string(codes::kProgramNodePreviewInputInvalid);
  error.message = std::move(message);
  error.details = std::move(details);
  return error;
}

[[nodiscard]] std::string Quoted(const std::string_view text) { return "'" + std::string(text) + "'"; }

/// `path_covers(a, b)`: `a` is `b` or one of its ancestors.
[[nodiscard]] bool Covers(const deployment::ValuePath &a, const deployment::ValuePath &b) {
  return a.size() <= b.size() && std::equal(a.begin(), a.end(), b.begin());
}

/// The catalog entry's parameters that keep the captured meaning: its
/// capability parameters (target, component, `when`) and its key
/// parameters (`blackboard.reads` / `writes`).
[[nodiscard]] std::set<std::string, std::less<>> FixedParameters(const CanonicalValue &catalog,
                                                                 const std::string_view node_id) {
  std::set<std::string, std::less<>> fixed(std::begin(kBindingSelectionParameters),
                                           std::end(kBindingSelectionParameters));
  const auto add = [&fixed](const CanonicalValue *name) {
    if (name != nullptr && name->is_string())
      fixed.insert(name->as_string());
  };
  const CanonicalValue *entries = catalog.is_object() ? catalog.find_object_member("entries") : nullptr;
  if (entries == nullptr || !entries->is_array())
    return fixed;
  for (const auto &entry : entries->as_array()) {
    if (!entry.is_object() || TextOf(entry.find_object_member("id")) != node_id)
      continue;
    if (const CanonicalValue *requirements = entry.find_object_member("required_capabilities");
        requirements != nullptr && requirements->is_array())
      for (const auto &requirement : requirements->as_array()) {
        if (!requirement.is_object())
          continue;
        add(requirement.find_object_member("target_parameter"));
        add(requirement.find_object_member("component_parameter"));
        if (const CanonicalValue *when = requirement.find_object_member("when"); when != nullptr && when->is_object())
          add(when->find_object_member("parameter"));
      }
    if (const CanonicalValue *blackboard = entry.find_object_member("blackboard");
        blackboard != nullptr && blackboard->is_object())
      for (const char *side : {"reads", "writes"})
        if (const CanonicalValue *bindings = blackboard->find_object_member(side);
            bindings != nullptr && bindings->is_array())
          for (const auto &binding : bindings->as_array())
            if (binding.is_object())
              add(binding.find_object_member("key_parameter"));
  }
  return fixed;
}

/// `validate`: the first problem of these parameters against their catalog
/// schemas (and a key-typed value against its key), as the proposal error.
[[nodiscard]] std::optional<TypedError> Validate(const NodePreviewCapture &capture, const std::string &node_id,
                                                 const Object &parameters) {
  if (auto problem = capture.rules.Check(node_id, parameters, capture.store))
    return Invalid("node[" + node_id + "].parameters." + problem->path + ": " + problem->message,
                   problem->details);
  return std::nullopt;
}

}  // namespace

std::optional<NodePreviewRequest> DecodeNodePreviewRequest(const RunId path_run, const Object &body) {
  static const std::set<std::string_view> kMembers{"schema_version",     "request_key",      "program_run_id",
                                                   "program_revision",   "program_binding_id",
                                                   "node_instance_id",   "node_attempt_id",  "proposed_inputs"};
  for (const auto &[name, value] : body) {
    static_cast<void>(value);
    if (!kMembers.contains(name))
      return std::nullopt;
  }
  const auto safe = [](const CanonicalValue *value) -> std::optional<std::uint64_t> {
    if (value == nullptr || !value->is_number())
      return std::nullopt;
    const double number = value->as_number();
    if (number < 1.0 || number > 9007199254740991.0 || std::floor(number) != number)
      return std::nullopt;
    return static_cast<std::uint64_t>(number);
  };
  const auto digest = [](const CanonicalValue *value) {
    return value != nullptr && value->is_string() && content_identity::is_sha256_digest(value->as_string());
  };
  if (TextOf(Find(body, "schema_version")) != kNodePreviewRequestSchema || !digest(Find(body, "program_revision")) ||
      !digest(Find(body, "program_binding_id")) || TextOf(Find(body, "node_instance_id")).empty())
    return std::nullopt;
  const auto run = safe(Find(body, "program_run_id"));
  const auto attempt = safe(Find(body, "node_attempt_id"));
  if (!run.has_value() || !attempt.has_value())
    return std::nullopt;
  NodePreviewRequest request;
  request.request_key = TextOf(Find(body, "request_key"));
  request.program_run_id = *run;
  request.program_revision = TextOf(Find(body, "program_revision"));
  request.program_binding_id = TextOf(Find(body, "program_binding_id"));
  request.node_instance_id = TextOf(Find(body, "node_instance_id"));
  request.node_attempt_id = *attempt;
  static_cast<void>(path_run);  // the intake compared the path and the body
  if (const CanonicalValue *proposed = Find(body, "proposed_inputs")) {
    if (!proposed->is_array())
      return std::nullopt;
    std::set<std::string> paths;
    for (const auto &row : proposed->as_array()) {
      const CanonicalValue *path = row.is_object() ? row.find_object_member("path") : nullptr;
      const CanonicalValue *value = row.is_object() ? row.find_object_member("value") : nullptr;
      if (path == nullptr || !path->is_string() || value == nullptr || row.as_object().size() != 2U ||
          !paths.insert(path->as_string()).second)
        return std::nullopt;
      request.proposed.push_back(ProposedInput{path->as_string(), *value});
    }
  }
  return request;
}

std::variant<NodePreviewOutcome, TypedError> PreviewNode(const NodePreviewCapture &capture,
                                                        const NodePreviewRequest &request) {
  // program_runtime.py `preview_node_inputs`.
  const AttemptInputRequest &leaf = capture.leaf.inputs;
  const std::string &node_id = leaf.node_id;
  const std::vector<CatalogParameter> *declared = capture.rules.Parameters(node_id);
  if (declared == nullptr)
    return Invalid("node " + Quoted(node_id) + " is not in the node catalog");
  const auto fixed = FixedParameters(capture.catalog, node_id);
  struct Proposal {
    deployment::ValuePath segments;
    const CanonicalValue *value;
    const std::string *path;
  };
  std::vector<Proposal> proposals;
  for (const auto &proposed : request.proposed) {
    deployment::ValuePath segments;
    try {
      segments = deployment::parse_value_path(proposed.path);
    } catch (const deployment::ValuePathError &error) {
      return Invalid("proposed input path " + Quoted(proposed.path) + " is invalid: " + error.what());
    }
    if (segments.empty() || !std::holds_alternative<std::string>(segments.front()))
      return Invalid("proposed input path " + Quoted(proposed.path) + " names no parameter");
    const std::string &root = std::get<std::string>(segments.front());
    if (std::none_of(declared->begin(), declared->end(),
                     [&root](const CatalogParameter &parameter) { return parameter.id == root; }))
      return Invalid("node " + Quoted(node_id) + " has no parameter " + Quoted(root));
    if (fixed.contains(root))
      return Invalid("node parameter " + Quoted(root) + " selects captured binding meaning");
    // A collision rule's selections name captured collision bodies; only a
    // row's clearance is a plain value of the move.
    if (root == "collision_rules" &&
        !(segments.size() == 3U && std::holds_alternative<std::string>(segments[2]) &&
          std::get<std::string>(segments[2]) == "clearance_m"))
      return Invalid("only the clearance_m of a collision rule row can be proposed");
    for (const auto &other : proposals)
      if (Covers(segments, other.segments) || Covers(other.segments, segments))
        return Invalid("proposed input path " + Quoted(proposed.path) + " overlaps another proposal");
    if (segments.size() == 1U)
      if (auto refused = Validate(capture, node_id, Object{{root, proposed.value}}))
        return std::move(*refused);
    proposals.push_back(Proposal{std::move(segments), &proposed.value, &proposed.path});
  }

  // A fresh attempt's inputs: a whole-parameter proposal replaces the
  // authored value, and every proposal shadows the sources at or under it.
  AttemptInputRequest fresh = leaf;
  std::erase_if(fresh.value_sources, [&proposals](const auto &source) {
    deployment::ValuePath path;
    try {
      path = deployment::parse_value_path(source.first);
    } catch (const deployment::ValuePathError &) {
      return false;  // the resolver names it
    }
    return std::any_of(proposals.begin(), proposals.end(),
                       [&path](const Proposal &proposal) { return Covers(proposal.segments, path); });
  });
  for (const auto &proposal : proposals) {
    if (proposal.segments.size() != 1U)
      continue;
    const std::string &root = std::get<std::string>(proposal.segments.front());
    bool replaced = false;
    for (auto &[name, value] : fresh.parameters)
      if (name == root) {
        value = *proposal.value;
        replaced = true;
      }
    if (!replaced)
      fresh.parameters.emplace_back(root, *proposal.value);
  }
  NodePreviewOutcome outcome;
  auto resolved = ResolveAttemptInputs(capture.store, capture.rules, fresh);
  if (auto *failure = std::get_if<NodeFailure>(&resolved)) {
    // A sourced input other than the proposals cannot be resolved now.
    outcome.unavailable.emplace(failure->code, failure->message.empty() ? failure->code : failure->message);
    return outcome;
  }
  AttemptInputs inputs = std::move(std::get<AttemptInputs>(resolved));
  std::set<std::string> roots;
  for (const auto &proposal : proposals) {
    const std::string &root = std::get<std::string>(proposal.segments.front());
    roots.insert(root);
    if (proposal.segments.size() == 1U)
      continue;
    CanonicalValue *present = nullptr;
    for (auto &[name, value] : inputs.parameters)
      if (name == root)
        present = &value;
    auto replaced = Replaced(present != nullptr ? *present : CanonicalValue(), proposal.segments, 1U, *proposal.value);
    if (!replaced.has_value() || present == nullptr)
      return Invalid("proposed input " + Quoted(*proposal.path) +
                     " names no value of node " + Quoted(node_id));
    *present = std::move(*replaced);
  }
  // Each proposed parameter against its schema and a key-typed value
  // against its key (the others passed the fresh resolution's own check).
  if (!roots.empty())
    if (auto refused = Validate(capture, node_id, inputs.parameters))
      return std::move(*refused);
  outcome.node_id = node_id;
  outcome.parameters_digest =
      content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(inputs.parameters)));

  // production_ports.py `motion_preview_intent`.
  const bool interrupt = OneOf(node_id, kInterruptMotionKinds);
  if (!interrupt && !OneOf(node_id, kMotionKinds)) {
    outcome.unavailable.emplace(std::string(codes::kNodeMotionPreviewUnsupported),
                                "node " + Quoted(node_id) + " has no native motion preview");
    return outcome;
  }
  // One preview request names one preview: its own key.
  auto built = MotionPayload(capture.binding, node_id, inputs, request.request_key);
  if (auto *failure = std::get_if<NodeFailure>(&built))
    return Invalid(failure->message);  // execution would refuse these inputs identically
  auto &parts = std::get<MotionPayloadParts>(built);
  // The native preview plans only an already-resolved absolute target in
  // the moving robot's base frame.
  const CanonicalValue *mode = parts.payload.find_object_member("target_mode");
  if (mode == nullptr || !mode->is_string() || mode->as_string() != "absolute") {
    outcome.unavailable.emplace("relative_motion_preview_unsupported",
                                "the native motion preview cannot resolve a relative target; execution resolves "
                                "it only at motion admission");
    return outcome;
  }
  if (parts.payload.find_object_member("goal_frame_reference") != nullptr) {
    outcome.unavailable.emplace("goal_frame_motion_preview_unsupported",
                                "the native motion preview cannot resolve a goal stated outside the moving robot's "
                                "base frame; execution resolves it only at motion admission");
    return outcome;
  }
  Object participant{{"target", parts.target.reference},
                     {"required_capability_id", Str("execution.trajectory.execute")},
                     // Preview is not node work: no span.
                     {"action_span", CanonicalValue()},
                     {"payload", parts.payload}};
  if (interrupt)
    // The original node context: the host projects the captured node's rule
    // into the preview exactly as at execution.
    participant.emplace_back("execution_scope", Obj({{"node_instance_id", Str(request.node_instance_id)},
                                                     {"node_attempt_id", Count(request.node_attempt_id)}}));
  // production_ports.py `_operation_intent`.
  Object intent = capture.binding.IntentIdentity();
  intent.emplace_back("request_context", Obj({{"request_key", Str(request.request_key)},
                                              {"source_label", Str("manyforge_behavior")}}));
  intent.emplace_back("program_run_id", Count(request.program_run_id));
  intent.emplace_back("expected_scene_revision", CanonicalValue());
  intent.emplace_back("participants", CanonicalValue(CanonicalValue::Array{Obj(std::move(participant))}));
  outcome.target = parts.target.reference;
  outcome.operation = Obj(std::move(intent));
  return outcome;
}

}  // namespace manyforge::program_engine
