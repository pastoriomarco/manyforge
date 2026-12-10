#include "manyforge_program_engine/stored_value_commands.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <cmath>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Str(const std::string_view text) {
  return CanonicalValue(std::string(text));
}
[[nodiscard]] CanonicalValue Count(const std::uint64_t value) {
  return CanonicalValue(static_cast<double>(value));
}
/// A JSON safe integer >= 1, or nullopt (absent, or anything else).
[[nodiscard]] std::optional<std::uint64_t> Number(const std::optional<std::uint64_t> &value) {
  if (!value.has_value() || *value < 1U || *value > 9007199254740991U)
    return std::nullopt;
  return value;
}
/// A code without a details shape of its own, or (persistent_key_run_conflict,
/// whose shape requires a `cause_code` this refusal never had) its details
/// left empty as today (see the hand-back's behaviour rows).
[[nodiscard]] TypedError Error(const std::string_view code, const std::string_view message) {
  return TypedError::Plain(code, message);
}
/// `persistent_key_values_stale` with its own shape (absent members stay
/// absent; a HistNullableLong without a value is a null).
[[nodiscard]] TypedError Stale(const std::string_view message, const link::HistErrorDetailsPersistentKeyValuesStaleIn &details) {
  link::LinkErrorIn error;
  error.code = codes::kPersistentKeyValuesStale;
  error.message = message;
  error.details = {link::HistErrorDetails::persistent_key_values_stale, &details};
  return TypedError::Encode(error);
}
[[nodiscard]] std::optional<std::int64_t> Signed(const std::optional<std::uint64_t> value) {
  return value.has_value() ? std::optional<std::int64_t>(static_cast<std::int64_t>(*value)) : std::nullopt;
}
[[nodiscard]] bool OperatorWritable(const KeyAccess access) {
  // persistent_keys.py OPERATOR_WRITABLE_ACCESS: write, read_write.
  return access == KeyAccess::kWrite || access == KeyAccess::kReadWrite;
}
[[nodiscard]] std::string_view OutcomeName(const ReconcileOutcome outcome) {
  switch (outcome) {
    case ReconcileOutcome::kReconciled:
      return "reconciled";
    case ReconcileOutcome::kDuplicate:
      return "duplicate";
    case ReconcileOutcome::kStale:
      return "stale";
  }
  return "reconciled";
}

}  // namespace

std::optional<StoredValueCommand::Action> StoredValueCommand::ActionOf(const std::string_view command) {
  if (command == "set_persistent_value")
    return Action::kSet;
  if (command == "reset_persistent_value")
    return Action::kReset;
  if (command == "clear_persistent_values")
    return Action::kClear;
  if (command == "reconcile_persistent_values")
    return Action::kReconcile;
  return std::nullopt;
}

StoredValueCommand::StoredValueCommand(OwnerRequests &requests, PersistentRegister *stored,
                                       AppliedValueSource &applied, const Action action,
                                       PersistentEditRequest request, std::optional<LiveRun> live, Done done)
    : requests_(requests), register_(stored), applied_(applied), action_(action),
      request_(std::move(request)), live_(std::move(live)), done_(std::move(done)),
      reads_(requests, std::nullopt, false,
             [this](std::variant<AppliedReads::Result, TypedError> outcome) {
               if (auto *refused = std::get_if<TypedError>(&outcome)) {
                 Finish(std::move(*refused));
                 return;
               }
               Finish(Decide(std::get<AppliedReads::Result>(outcome).applied));
             },
             this) {}

void StoredValueCommand::Start() {
  if (register_ == nullptr) {
    Finish(Error(codes::kPersistentKeyRegisterUnavailable,
                 "the Program engine has no stored-values register"));
    return;
  }
  // The committed activation is read from the Manager (O21), as the run
  // start reads it: the selection, then its artifacts by identity.
  reads_.Start();
}

void StoredValueCommand::OnAnswer(const RequestRef request, const LinkFrame &frame) {
  if (!finished_)
    reads_.OnAnswer(request, frame);
}

void StoredValueCommand::OnLinkLost(const RequestRef request, const LinkLost &lost) {
  // OD-405: a broken L2 is a component fault; the reads end with it.
  if (!finished_)
    reads_.OnLinkLost(request, lost);
}

void StoredValueCommand::Finish(Outcome outcome) {
  if (finished_)
    return;
  finished_ = true;
  done_(std::move(outcome));
}

RegisterEditIdentity StoredValueCommand::Identity() const {
  RegisterEditIdentity edit;
  if (!request_.request_key.empty())
    edit.request_key = request_.request_key;
  edit.source_label = request_.source_label;
  return edit;
}

StoredValueCommand::Outcome StoredValueCommand::Decide(const AppliedProgram &applied) {
  auto read = applied_.FromApplied(applied);
  if (auto *refused = std::get_if<TypedError>(&read))
    return std::move(*refused);
  read_values_ = std::get<AppliedValues>(read);
  const AppliedValues &values = *read_values_;
  // `_applied_persistent_keys`: values follow the committed activation
  // first (memory; the writer writes behind).
  if (values.activation.program == nullptr)
    return Error(codes::kPersistentKeyProgramUnavailable,
                 "Applied Scenario '" + values.scenario_id + "' has no Program");
  const Reconciliation reconciliation = register_->Reconcile(values.activation);
  if (action_ == Action::kReconcile) {
    CanonicalValue::Array dropped;
    for (const auto &notice : reconciliation.dropped)
      dropped.emplace_back(Object{
          {"project_path", Str(notice.project_path)},
          {"key", notice.key.has_value() ? Str(*notice.key) : CanonicalValue()},
          {"reason", Str(notice.reason)},
      });
    return Object{
        {"schema_version", Str(kPersistentKeyReconciliationSchema)},
        {"outcome", Str(OutcomeName(reconciliation.outcome))},
        {"record_digest", Str(values.activation.record_digest)},
        {"project_path", Str(values.activation.project_path)},
        {"dropped", CanonicalValue(std::move(dropped))},
    };
  }
  // An edit names the project folder the operator saw.
  const std::string &project = request_.project_path;
  if (project != values.activation.project_path)
    return Error(codes::kPersistentKeyScenarioConflict,
                 "Scenario project '" + project + "' is not the Applied Scenario project");
  return action_ == Action::kClear ? Clear(values) : Edit(values);
}

StoredValueCommand::Outcome StoredValueCommand::Edit(const AppliedValues &values) {
  const bool set = action_ == Action::kSet;
  if (request_.expected_program_revision != values.program_revision)
    return Error(codes::kPersistentKeyProgramStale,
                 "Applied Program changed; review the key before editing it");
  const std::string &key = request_.key;
  const KeyDeclaration *declaration = values.activation.program->Find(key);
  if (declaration == nullptr || declaration->persistence != KeyPersistence::kPersistent)
    return Error(codes::kPersistentKeyNotFound,
                 "Applied Program declares no persistent key '" + key + "'");
  if (!OperatorWritable(declaration->access))
    return Error(codes::kPersistentKeyAccessConflict,
                 "blackboard key '" + key + "' is read-only for the operator");
  const std::optional<CanonicalValue> &value = request_.value;
  if (set) {
    if (!value.has_value())
    {
      const link::HistErrorDetailsPersistentKeyValueInvalidIn details{};
      link::LinkErrorIn error;
      error.code = codes::kPersistentKeyValueInvalid;
      error.message = "the edit carries no value";
      error.details = {link::HistErrorDetails::persistent_key_value_invalid, &details};
      return TypedError::Encode(error);
    }
    if (values.check)
      if (auto refused = values.check(*declaration, *value))
        return std::move(*refused);
    if (auto refused = register_->CheckStorable(*declaration, *value))
      return std::move(*refused);
  }
  // `_require_persistent_fence`: the run the operator saw must be the one
  // that holds the values now, at the revision it saw.
  // A flag and a plain value rather than an optional: GCC 13 flags the
  // optional's comparison as maybe uninitialized (a false positive under
  // -Werror).
  const bool has_live =
      live_.has_value() && live_->applied_record_digest == values.activation.record_digest;
  const RunId live_run = has_live ? live_->program_run_id : RunId{0};
  const std::optional<std::uint64_t> named = Number(request_.program_run_id);
  if (named.has_value() != has_live || (has_live && *named != live_run)) {
    const link::HistNullableLongIn expected{Signed(named)};
    const link::HistNullableLongIn current{has_live ? std::optional<std::int64_t>(static_cast<std::int64_t>(live_run))
                                                    : std::nullopt};
    link::HistErrorDetailsPersistentKeyValuesStaleIn details;
    details.expected_program_run_id = &expected;
    details.current_program_run_id = &current;
    return Stale("the run holding these values changed; review them and try again", details);
  }
  if (has_live) {
    const std::optional<std::uint64_t> revision = Number(request_.expected_run_revision);
    if (revision != live_->run_revision)
    {
      const link::HistNullableLongIn expected{Signed(revision)};
      link::HistErrorDetailsPersistentKeyValuesStaleIn details;
      details.expected_run_revision = &expected;
      details.current_run_revision = static_cast<std::int64_t>(live_->run_revision);
      return Stale("Program run changed before the edit was admitted", details);
    }
    if (set)
      return ToRun{RunCommandKind::kWriteRuntimeBlackboard,
                   BlackboardWriteRequest{request_.request_key, request_.source_label, std::nullopt, key, *value}};
    return ToRun{RunCommandKind::kResetRuntimeBlackboard, ValueResetRequest{request_.request_key, request_.source_label, key}};
  }
  const RegisterEditIdentity edit = Identity();
  if (set) {
    if (auto refused = register_->Commit(values.activation.project_path, *declaration, *value, edit))
      return std::move(*refused);
  } else {
    static_cast<void>(register_->Remove(values.activation.project_path, key, edit));
  }
  return Object{
      {"schema_version", Str(kPersistentKeyEditSchema)},
      {"request_key", Str(request_.request_key)},
      {"action", Str(set ? "set" : "reset")},
      {"key", Str(key)},
  };
}

StoredValueCommand::Outcome StoredValueCommand::Clear(const AppliedValues &values) {
  if (live_.has_value() && live_->applied_record_digest == values.activation.record_digest)
    return Error(codes::kPersistentKeyRunConflict,
                 "Program run " + std::to_string(live_->program_run_id) +
                     " holds these values; reset keys one by one or clear after the run");
  const std::size_t removed =
      register_->Clear(values.activation.project_path, *values.activation.program, Identity());
  return Object{
      {"schema_version", Str(kPersistentKeyEditSchema)},
      {"request_key", Str(request_.request_key)},
      {"action", Str("clear")},
      {"project_path", Str(values.activation.project_path)},
      {"removed", Count(removed)},
  };
}

}  // namespace manyforge::program_engine
