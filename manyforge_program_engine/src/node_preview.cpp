#include "manyforge_program_engine/node_preview.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "node_action_base.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/program_value_path.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace {

/// Parameters that name a captured Program Binding row by value
/// (program_runtime.py `_BINDING_SELECTION_PARAMETERS`).
constexpr std::string_view kBindingSelectionParameters[] = {"tcp_endpoint"};

/// production_ports.py `_MOTION_NODE_IDS` and `_INTERRUPT_MOTION_NODE_IDS`.
constexpr link::NodeParameters kMotionKinds[] = {link::NodeParameters::motion_move_to_joint_target,
                                                 link::NodeParameters::motion_move_to_pose,
                                                 link::NodeParameters::motion_follow_cartesian_path};
constexpr link::NodeParameters kInterruptMotionKinds[] = {link::NodeParameters::motion_move_until_signal,
                                                          link::NodeParameters::motion_probe_search};

[[nodiscard]] bool OneOf(const link::NodeParameters value, const auto &set) {
  return std::find(std::begin(set), std::end(set), value) != std::end(set);
}

/// `program_node_preview_input_invalid` has no details shape of its own
/// (error_details.fbs): the fallback arm, the proposal problem's text
/// members, in key order.
[[nodiscard]] TypedError Invalid(const std::string &message, const std::optional<FrameRefusal> &frame = std::nullopt) {
  if (!frame.has_value())
    return TypedError::Plain(codes::kProgramNodePreviewInputInvalid, message);
  // A captured-frame refusal names its frame (text members, key order).
  const std::array<link::ExecutionErrorDetailEntryIn, 3U> members{
      link::ExecutionErrorDetailEntryIn{"component_id", frame->component_id},
      link::ExecutionErrorDetailEntryIn{"frame_id", frame->frame_id},
      link::ExecutionErrorDetailEntryIn{"reason", frame->ambiguous ? "reference_ambiguous" : "frame_missing"}};
  return TypedError::Plain(codes::kProgramNodePreviewInputInvalid, message, {}, {members.data(), members.size()});
}

[[nodiscard]] std::string Quoted(const std::string_view text) { return "'" + std::string(text) + "'"; }

/// `path_covers(a, b)`: `a` is `b` or one of its ancestors.
[[nodiscard]] bool Covers(const deployment::ValuePath &a, const deployment::ValuePath &b) {
  return a.size() <= b.size() && std::equal(a.begin(), a.end(), b.begin());
}

/// The kind's parameters that keep the captured meaning: its capability
/// parameters (target, component, `when`) and its key parameters
/// (`blackboard.reads` / `writes`), by index.
[[nodiscard]] std::set<std::size_t> FixedParameters(const NodeKindRules &rules, const link::NodeParameters kind) {
  std::set<std::size_t> fixed;
  for (const std::string_view id : kBindingSelectionParameters)
    if (const auto index = ParameterIndex(kind, id))
      fixed.insert(*index);
  for (const CapabilityRequirement &requirement : rules.capabilities)
    for (const auto &index : {requirement.target_parameter, requirement.component_parameter,
                              requirement.when_parameter})
      if (index.has_value())
        fixed.insert(*index);
  fixed.insert(rules.read_parameters.begin(), rules.read_parameters.end());
  fixed.insert(rules.write_parameters.begin(), rules.write_parameters.end());
  return fixed;
}

/// `validate` of the proposed parameters (OD-493: only the values that
/// changed are checked): each against its schema and a key-typed one
/// against its key, also when its key parameter is proposed, in parameter
/// id order; the first problem as the proposal error.
[[nodiscard]] std::optional<TypedError> Validate(const NodePreviewCapture &capture, const NodeKindRules &rules,
                                                 const std::string &node_id, const params::Parameters &parameters,
                                                 const std::set<std::size_t> &proposed) {
  // The variant holds the kind's struct at the kind's index.
  const auto declared = params::ParametersOf(static_cast<link::NodeParameters>(parameters.index()));
  std::vector<std::size_t> checked(proposed.begin(), proposed.end());
  for (std::size_t i = 0U; i < rules.type_from_key.size(); ++i)
    if (const auto &from_key = rules.type_from_key[i];
        from_key.has_value() && proposed.contains(*from_key) && !proposed.contains(i))
      checked.push_back(i);
  std::sort(checked.begin(), checked.end(),
            [&declared](const std::size_t a, const std::size_t b) { return declared[a].id < declared[b].id; });
  for (const std::size_t parameter : checked)
    if (auto problem = capture.rules.CheckParameter(parameters, parameter, capture.store))
      return Invalid("node[" + node_id + "].parameters." + problem->path + ": " + problem->message, problem->frame);
  return std::nullopt;
}

/// A proposal the parameters could not take: the schema's message when the
/// value has the wrong shape.
[[nodiscard]] TypedError SetRefused(const std::string &node_id, const SetProblem &problem,
                                    const std::string &path) {
  if (problem.schema.has_value())
    return Invalid("node[" + node_id + "].parameters." + problem.schema->path + ": " + problem.schema->message,
                   problem.schema->frame);
  return Invalid("proposed input " + Quoted(path) + " " + std::string(ValueProblemText(problem.code)));
}

}  // namespace

bool ValidNodePreviewRequest(const NodePreviewRequest &request) {
  // The schema version, the members and their types are p1.fbs's (checked
  // when the port reads the request).
  const auto safe = [](const std::uint64_t value) { return value >= 1U && value <= 9007199254740991U; };
  if (!content_identity::is_sha256_digest(request.program_revision) ||
      !content_identity::is_sha256_digest(request.program_binding_id) || request.node_instance_id.empty() ||
      !safe(request.program_run_id) || !safe(request.node_attempt_id))
    return false;
  std::set<std::string_view> paths;
  for (const auto &proposal : request.proposed)
    if (!paths.insert(proposal.path).second)
      return false;
  return true;
}

std::variant<NodePreviewOutcome, TypedError> PreviewNode(const NodePreviewCapture &capture,
                                                        const NodePreviewRequest &request) {
  // program_runtime.py `preview_node_inputs`.
  const AttemptInputRequest &leaf = capture.leaf.inputs;
  const std::string node_id(leaf.node_id());
  const NodeKindRules *rules = capture.rules.Kind(leaf.kind);
  if (rules == nullptr)
    return Invalid("node " + Quoted(node_id) + " is not in the node catalog");
  const auto fixed = FixedParameters(*rules, leaf.kind);
  struct Proposal {
    deployment::ValuePath segments;
    params::ParameterPath target;
    std::size_t parameter;
    const CanonicalValue *value;
    const std::string *path;
  };
  std::vector<Proposal> proposals;
  // A fresh attempt's inputs: a whole-parameter proposal replaces the
  // authored value (checked as it is taken), and every proposal shadows the
  // sources at or under it.
  AttemptInputRequest fresh = leaf;
  std::set<std::size_t> proposed;
  for (const auto &proposal : request.proposed) {
    deployment::ValuePath segments;
    try {
      segments = deployment::parse_value_path(proposal.path);
    } catch (const deployment::ValuePathError &error) {
      return Invalid("proposed input path " + Quoted(proposal.path) + " is invalid: " + error.what());
    }
    if (segments.empty() || !std::holds_alternative<std::string>(segments.front()))
      return Invalid("proposed input path " + Quoted(proposal.path) + " names no parameter");
    const std::string &root = std::get<std::string>(segments.front());
    const auto parameter = ParameterIndex(leaf.kind, root);
    if (!parameter.has_value())
      return Invalid("node " + Quoted(node_id) + " has no parameter " + Quoted(root));
    if (fixed.contains(*parameter))
      return Invalid("node parameter " + Quoted(root) + " selects captured binding meaning");
    // A collision rule's selections name captured collision bodies; only a
    // row's clearance is a plain value of the move.
    if (root == "collision_rules" &&
        !(segments.size() == 3U && std::holds_alternative<std::string>(segments[2]) &&
          std::get<std::string>(segments[2]) == "clearance_m"))
      return Invalid("only the clearance_m of a collision rule row can be proposed");
    for (const auto &other : proposals)
      if (Covers(segments, other.segments) || Covers(other.segments, segments))
        return Invalid("proposed input path " + Quoted(proposal.path) + " overlaps another proposal");
    auto target = CompileValuePath(leaf.kind, segments);
    if (!target.has_value())
      return Invalid("proposed input " + Quoted(proposal.path) + " names no value of node " + Quoted(node_id));
    if (segments.size() == 1U) {
      if (auto problem =
              SetParameterValue(capture.rules, fresh.parameters, *target, *parameter, segments, proposal.value))
        return SetRefused(node_id, *problem, proposal.path);
      if (auto refused = Validate(capture, *rules, node_id, fresh.parameters, {*parameter}))
        return std::move(*refused);
    }
    proposed.insert(*parameter);
    proposals.push_back(Proposal{std::move(segments), std::move(*target), *parameter, &proposal.value, &proposal.path});
  }
  std::erase_if(fresh.value_sources, [&proposals](const SourcedParameter &source) {
    // The path parsed at capture (CaptureAttemptInputs).
    const deployment::ValuePath path = deployment::parse_value_path(source.path);
    return std::any_of(proposals.begin(), proposals.end(),
                       [&path](const Proposal &proposal) { return Covers(proposal.segments, path); });
  });
  NodePreviewOutcome outcome;
  auto resolved = ResolveAttemptInputs(capture.store, capture.rules, fresh);
  if (auto *failure = std::get_if<NodeFailure>(&resolved)) {
    // A sourced input other than the proposals cannot be resolved now.
    outcome.unavailable.emplace(std::string(failure->code()),
                                std::string(failure->message().empty() ? failure->code() : failure->message()));
    return outcome;
  }
  AttemptInputs inputs = std::move(std::get<AttemptInputs>(resolved));
  for (const auto &proposal : proposals) {
    if (proposal.segments.size() == 1U)
      continue;
    if (auto problem = SetParameterValue(capture.rules, inputs.parameters, proposal.target, proposal.parameter,
                                         proposal.segments, *proposal.value)) {
      if (problem->code == params::ValueProblem::kNoValueAtPath)
        return Invalid("proposed input " + Quoted(*proposal.path) + " names no value of node " + Quoted(node_id));
      return SetRefused(node_id, *problem, *proposal.path);
    }
  }
  // Each proposed parameter against its schema and a key-typed value
  // against its key (the others passed the fresh resolution's own check).
  if (!proposed.empty())
    if (auto refused = Validate(capture, *rules, node_id, inputs.parameters, proposed))
      return std::move(*refused);
  outcome.node_id = node_id;
  outcome.parameters_digest = params::ParametersDigest(inputs.parameters);

  // production_ports.py `motion_preview_intent`.
  const bool interrupt = OneOf(leaf.kind, kInterruptMotionKinds);
  if (!interrupt && !OneOf(leaf.kind, kMotionKinds)) {
    outcome.unavailable.emplace(std::string(codes::kNodeMotionPreviewUnsupported),
                                "node " + Quoted(node_id) + " has no native motion preview");
    return outcome;
  }
  // One preview request names one preview: its own key.
  auto built = MotionPayload(capture.binding, node_id, inputs, request.request_key);
  if (auto *failure = std::get_if<NodeFailure>(&built))
    return Invalid(std::string(failure->message()));  // execution would refuse these inputs identically
  auto &parts = std::get<MotionPayloadParts>(built);
  // The native preview plans only an already-resolved absolute target in
  // the moving robot's base frame.
  if (parts.payload.target_mode != link::MotionTargetMode::absolute) {
    outcome.unavailable.emplace("relative_motion_preview_unsupported",
                                "the native motion preview cannot resolve a relative target; execution resolves "
                                "it only at motion admission");
    return outcome;
  }
  if (parts.payload.goal_frame_reference.has_value()) {
    outcome.unavailable.emplace("goal_frame_motion_preview_unsupported",
                                "the native motion preview cannot resolve a goal stated outside the moving robot's "
                                "base frame; execution resolves it only at motion admission");
    return outcome;
  }
  intent::OperationIntentParticipant participant{{parts.target.component_id, parts.target.command_target_id},
                                                 "execution.trajectory.execute",
                                                 // Preview is not node work: no span.
                                                 std::nullopt,
                                                 std::move(parts.payload),
                                                 std::nullopt};
  if (interrupt)
    // The original node context: the host projects the captured node's rule
    // into the preview exactly as at execution.
    participant.execution_scope = intent::NodeAddress{request.node_attempt_id, request.node_instance_id};
  // The participant's target reference as the reply carries it.
  outcome.target = CanonicalValue(Object{{"command_target_id", CanonicalValue(parts.target.command_target_id)},
                                         {"component_id", CanonicalValue(parts.target.component_id)}});
  // production_ports.py `_operation_intent`.
  outcome.operation = OperationOf(capture.binding, request.request_key, request.program_run_id, std::move(participant));
  return outcome;
}

}  // namespace manyforge::program_engine
