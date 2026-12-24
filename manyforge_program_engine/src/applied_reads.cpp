#include "manyforge_program_engine/applied_reads.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

[[nodiscard]] TypedError Failure(const std::string_view code, const ErrorReason reason) {
  return TypedError::Make(code, reason);
}

/// The Applied selection read answered a capture without the artifact a
/// later step needs.
[[nodiscard]] TypedError NotSelected(const std::string_view path) {
  link::ValidationProblemIn problem;
  problem.path = path;
  problem.problem = ProblemKind::missing;
  link::ErrorDetailsValidationProblemIn details;
  details.problem = &problem;
  return TypedError::Encode(codes::kProgramNotSelected, details);
}

[[nodiscard]] std::string Text(const flatbuffers::String *text) {
  return text != nullptr ? text->str() : std::string();
}

// The reads' empty commands (their input views, encoded inside Send).
const link::ManagerAppliedSelectionCommandIn kSelectionCommand{};
const link::ManagerNodeEnvironmentCommandIn kEnvironmentCommand{};
const link::ManagerManagerGraphCommandIn kManagerGraphCommand{};
const link::TargetsCommandIn kTargetsCommand{};

}  // namespace

void PutMember(CanonicalValue::Object &object, const std::string_view name, CanonicalValue value) {
  for (auto &[member, current] : object)
    if (member == name) {
      current = std::move(value);
      return;
    }
  object.emplace_back(std::string(name), std::move(value));
}

OutgoingRequest ManagerRead(const link::L2Request type, const void *body) noexcept {
  OutgoingRequest request;
  request.frame = OutgoingRequest::L2{link::L2ElementIn{}, {type, body}};
  return request;
}

AppliedReads::AppliedReads(OwnerRequests &requests, std::optional<SelectionIdentities> selection,
                           const bool node_environment, Done done, OwnerAnswerSink *route,
                           const bool availability_facts)
    : requests_(requests), route_(route), with_environment_(node_environment),
      with_availability_facts_(availability_facts), done_(std::move(done)), expected_(std::move(selection)) {}

void AppliedReads::Start() { Send(Step::kSelection, link::L2Request::manager_applied_selection, &kSelectionCommand); }

SelectionIdentities AppliedReads::Identities() const {
  SelectionIdentities identities;
  if (const link::AppliedSelection *selection = result_.applied.selection()) {
    identities.graph_revision = Text(selection->graph_revision());
    identities.node_environment_digest = Text(selection->node_environment_digest());
    identities.program_binding_id = Text(selection->program_binding_id());
    identities.program_revision = Text(selection->program_revision());
    identities.retained_bundle_id = Text(selection->retained_bundle_id());
    identities.scenario_id = Text(selection->scenario_id());
    identities.record_digest = Text(selection->source()->record_digest());
  }
  return identities;
}

void AppliedReads::Next() {
  // The step after the one whose answer was taken (or the first artifact).
  const SelectionIdentities identities = Identities();
  switch (step_) {
    case Step::kSelection:
    case Step::kProgram: {
      if (identities.program_revision.empty()) {
        Finish(NotSelected("applied_selection.program_revision"));
        return;
      }
      const link::ManagerAppliedProgramCommandIn command{identities.program_revision};
      Send(Step::kProgram, link::L2Request::manager_applied_program, &command);
      return;
    }
    case Step::kBinding: {
      if (identities.program_binding_id.empty()) {
        Finish(NotSelected("applied_selection.program_binding_id"));
        return;
      }
      const link::ManagerAppliedBindingCommandIn command{identities.program_binding_id};
      Send(Step::kBinding, link::L2Request::manager_applied_binding, &command);
      return;
    }
    case Step::kFrameFacts: {
      // The frame facts the Manager computes for this Applied capture
      // (OD-470 (x); runtime.py `program_frame_facts`), by the selection's
      // identities; the Manager refuses identities that are not its own.
      const link::FrameFactsIdentitiesIn command{identities.graph_revision, identities.program_binding_id,
                                                 identities.program_revision, identities.record_digest,
                                                 identities.retained_bundle_id};
      Send(Step::kFrameFacts, link::L2Request::manager_program_frame_facts, &command);
      return;
    }
    case Step::kEnvironment:
      if (!with_environment_) {
        Finish(std::move(result_));
        return;
      }
      Send(Step::kEnvironment, link::L2Request::manager_node_environment, &kEnvironmentCommand);
      return;
    case Step::kManagerGraph:
      Send(Step::kManagerGraph, link::L2Request::manager_manager_graph, &kManagerGraphCommand);
      return;
    case Step::kTargets: {
      step_ = Step::kTargets;
      OutgoingRequest request;
      request.frame = OutgoingRequest::L1{link::ElementIn{}, {link::L1Request::run_targets, &kTargetsCommand}};
      auto sent = requests_.Send(0U, request, route_ != nullptr ? *route_ : *this);
      if (std::holds_alternative<TypedError>(sent))
        Finish(std::move(result_));  // the host link is down: no targets
      return;
    }
    case Step::kDone:
      Finish(std::move(result_));
      return;
  }
}

void AppliedReads::Send(const Step step, const link::L2Request type, const void *body) {
  step_ = step;
  auto sent = requests_.Send(0U, ManagerRead(type, body), route_ != nullptr ? *route_ : *this);
  if (auto *refused = std::get_if<TypedError>(&sent))
    Finish(std::move(*refused));
}

void AppliedReads::OnAnswer(const RequestRef, const LinkFrame &frame) {
  if (!frame.is_result() || step_ == Step::kDone)
    return;
  const link::LinkError *refusal = frame.refusal();
  if (step_ == Step::kTargets) {
    // The host's answer or its refusal: the host ports' fact, not a failure.
    if (refusal == nullptr)
      if (const auto *result = frame.l1_result())
        if (const auto *targets = result->value_as_run_targets())
          result_.targets.Keep(frame.message(), targets);
    Finish(std::move(result_));
    return;
  }
  if (refusal != nullptr) {
    Finish(TypedError::Of(frame.message(), *refusal));
    return;
  }
  // The answer of the read this step sent (its result arm); kept whole.
  const auto *result = frame.l2_result();
  using Part = AppliedProgram::Part;
  const auto keep = [&](const Part part, const void *value, const Step next) {
    if (value == nullptr) {
      Finish(Failure(codes::kExecutionCommandResponseInvalid, ErrorReason::other_read_answered));
      return false;
    }
    result_.applied.Keep(part, frame.message(), value);
    step_ = next;
    return true;
  };
  bool kept = false;
  switch (step_) {
    case Step::kSelection: {
      const auto *read = result != nullptr ? result->value_as_manager_applied_selection() : nullptr;
      kept = keep(Part::kSelection, read != nullptr ? read->value() : nullptr, Step::kProgram);
      // OD-499 (60) P1: the caller's identities must be the Applied
      // selection's; the artifacts and the selection's own members (the
      // assistant projection) then come from that one selection.
      if (kept && expected_.has_value() && Identities() != *expected_) {
        Finish(Failure(codes::kProgramRunAppliedSelectionStale, ErrorReason::changed_before_admission));
        return;
      }
      break;
    }
    case Step::kProgram: {
      const auto *read = result != nullptr ? result->value_as_manager_applied_program() : nullptr;
      kept = keep(Part::kProgram, read != nullptr ? read->value() : nullptr, Step::kBinding);
      break;
    }
    case Step::kBinding: {
      const auto *read = result != nullptr ? result->value_as_manager_applied_binding() : nullptr;
      kept = keep(Part::kBinding, read != nullptr ? read->value() : nullptr, Step::kFrameFacts);
      break;
    }
    case Step::kFrameFacts: {
      const auto *read = result != nullptr ? result->value_as_manager_program_frame_facts() : nullptr;
      kept = keep(Part::kFrameFacts, read != nullptr ? read->value() : nullptr, Step::kEnvironment);
      break;
    }
    case Step::kEnvironment: {
      const auto *read = result != nullptr ? result->value_as_manager_node_environment() : nullptr;
      kept = keep(Part::kNodeEnvironment, read != nullptr ? read->value() : nullptr,
                  with_availability_facts_ ? Step::kManagerGraph : Step::kDone);
      break;
    }
    case Step::kManagerGraph: {
      const auto *read = result != nullptr ? result->value_as_manager_manager_graph() : nullptr;
      kept = keep(Part::kManagerGraph, read != nullptr ? read->value() : nullptr, Step::kTargets);
      break;
    }
    case Step::kTargets:
    case Step::kDone:
      return;
  }
  if (kept)
    Next();
}

void AppliedReads::OnLinkLost(const RequestRef, const LinkLost &lost) {
  if (step_ == Step::kTargets) {
    Finish(std::move(result_));  // the host link is lost: no targets
    return;
  }
  // OD-405: a broken L2 is a component fault; the read's outcome is it.
  Finish(Failure(LinkConnectionLostCode(lost.link), ErrorReason::connection_lost));
}

void AppliedReads::Finish(std::variant<Result, TypedError> outcome) {
  if (step_ == Step::kDone && !std::holds_alternative<Result>(outcome))
    return;
  step_ = Step::kDone;
  if (done_) {
    auto done = std::move(done_);
    done_ = nullptr;
    done(std::move(outcome));
  }
}

}  // namespace manyforge::program_engine
