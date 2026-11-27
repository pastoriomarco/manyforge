#include "manyforge_program_engine/applied_reads.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace el = engine_link;
using Object = CanonicalValue::Object;

[[nodiscard]] const CanonicalValue *Member(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return &value;
  return nullptr;
}

[[nodiscard]] TypedError Error(const std::string_view code, std::string message) {
  TypedError error;
  error.code = std::string(code);
  error.message = std::move(message);
  return error;
}

}  // namespace

void PutMember(Object &object, const std::string_view name, CanonicalValue value) {
  for (auto &[member, current] : object)
    if (member == name) {
      current = std::move(value);
      return;
    }
  object.emplace_back(std::string(name), std::move(value));
}

AppliedReads::AppliedReads(OwnerRequests &requests, std::optional<Object> selection,
                           const bool node_environment, Done done, OwnerAnswerSink *route,
                           const bool availability_facts)
    : requests_(requests), route_(route), with_environment_(node_environment),
      with_availability_facts_(availability_facts), done_(std::move(done)) {
  if (selection.has_value()) {
    result_.applied = std::move(*selection);
    step_ = Step::kProgram;
  }
}

void AppliedReads::Start() {
  if (step_ == Step::kSelection)
    Send(Step::kSelection, "applied_selection", {});
  else
    Next();
}

std::optional<CanonicalValue> AppliedReads::Identity(const std::string_view name) const {
  const CanonicalValue *value = Member(result_.applied, name);
  if (value == nullptr || !value->is_string() || value->as_string().empty())
    return std::nullopt;
  return *value;
}

void AppliedReads::Next() {
  // The step after the one whose answer was taken (or the first artifact).
  switch (step_) {
    case Step::kSelection:
    case Step::kProgram: {
      const auto revision = Identity("program_revision");
      if (!revision.has_value()) {
        Finish(Error(codes::kProgramNotSelected, "the Applied selection names no Program"));
        return;
      }
      Send(Step::kProgram, "applied_program", {{"program_revision", *revision}});
      return;
    }
    case Step::kBinding: {
      const auto binding = Identity("program_binding_id");
      if (!binding.has_value()) {
        Finish(Error(codes::kProgramNotSelected, "the Applied selection names no Program binding"));
        return;
      }
      Send(Step::kBinding, "applied_binding", {{"program_binding_id", *binding}});
      return;
    }
    case Step::kModelMap: {
      const auto bundle = Identity("retained_bundle_id");
      if (!bundle.has_value()) {
        Finish(Error(codes::kProgramAppliedSelectionInvalid,
                     "the Applied selection names no retained bundle"));
        return;
      }
      Send(Step::kModelMap, "retained_model_map", {{"retained_bundle_id", *bundle}});
      return;
    }
    case Step::kEnvironment:
      if (!with_environment_) {
        Finish(std::move(result_));
        return;
      }
      Send(Step::kEnvironment, "node_environment", {});
      return;
    case Step::kManagerGraph:
      Send(Step::kManagerGraph, "manager_graph", {});
      return;
    case Step::kTargets: {
      step_ = Step::kTargets;
      auto sent = requests_.Send(0U, LinkId::kExecutionHost,
                                 OutgoingRequest{{{"kind", CanonicalValue(std::string("run"))}}, "targets", {}, false},
                                 route_ != nullptr ? *route_ : *this);
      if (std::holds_alternative<TypedError>(sent))
        Finish(std::move(result_));  // the host link is down: no targets
      return;
    }
    case Step::kDone:
      Finish(std::move(result_));
      return;
  }
}

void AppliedReads::Send(const Step step, std::string command, Object members) {
  step_ = step;
  auto sent = requests_.Send(0U, LinkId::kManager,
                             OutgoingRequest{{{"kind", CanonicalValue(std::string("manager"))}},
                                             std::move(command), std::move(members), false},
                             route_ != nullptr ? *route_ : *this);
  if (auto *refused = std::get_if<TypedError>(&sent))
    Finish(std::move(*refused));
}

void AppliedReads::OnAnswer(const RequestRef, const ReceiverAnswer &frame) {
  const auto *result = std::get_if<el::Result>(&frame);
  if (result == nullptr || step_ == Step::kDone)
    return;
  if (step_ == Step::kTargets) {
    // The host's answer or its refusal: the host ports' fact, not a failure.
    if (result->ok())
      result_.targets = std::get<Object>(result->outcome);
    Finish(std::move(result_));
    return;
  }
  if (!result->ok()) {
    const auto &error = std::get<el::LinkError>(result->outcome);
    TypedError cause = Error(error.code, error.message);
    cause.details = error.details;
    cause.producer = error.producer;
    Finish(std::move(cause));
    return;
  }
  // The manager element's reads answer `{read, value}` (S1.10).
  const Object &reply = std::get<Object>(result->outcome);
  const CanonicalValue *inner = Member(reply, "read") != nullptr ? Member(reply, "value") : nullptr;
  const Object &value = inner != nullptr && inner->is_object() ? inner->as_object() : reply;
  switch (step_) {
    case Step::kSelection:
      result_.applied = value;
      step_ = Step::kProgram;
      break;
    case Step::kProgram: {
      const CanonicalValue *program = Member(value, "program");
      if (program == nullptr) {
        Finish(Error(codes::kExecutionCommandResponseInvalid, "applied_program omitted its Program"));
        return;
      }
      PutMember(result_.applied, "program", *program);
      step_ = Step::kBinding;
      break;
    }
    case Step::kBinding: {
      const CanonicalValue *binding = Member(value, "program_binding");
      if (binding == nullptr) {
        Finish(Error(codes::kExecutionCommandResponseInvalid,
                     "applied_binding omitted its Program binding"));
        return;
      }
      PutMember(result_.applied, "program_binding", *binding);
      step_ = Step::kModelMap;
      break;
    }
    case Step::kModelMap:
      PutMember(result_.applied, "retained_model_map", CanonicalValue(value));
      step_ = Step::kEnvironment;
      break;
    case Step::kEnvironment:
      result_.node_environment = value;
      step_ = with_availability_facts_ ? Step::kManagerGraph : Step::kDone;
      break;
    case Step::kManagerGraph:
      PutMember(result_.applied, "manager_graph", CanonicalValue(value));
      step_ = Step::kTargets;
      break;
    case Step::kTargets:
    case Step::kDone:
      return;
  }
  Next();
}

void AppliedReads::OnLinkLost(const RequestRef, const LinkLost &lost) {
  if (step_ == Step::kTargets) {
    Finish(std::move(result_));  // the host link is lost: no targets
    return;
  }
  // OD-405: a broken L2 is a component fault; the read's outcome is it.
  Finish(Error(LinkConnectionLostCode(lost.link), "the Manager connection was lost"));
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
