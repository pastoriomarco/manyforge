#pragma once

// The operator's stored-value commands (slice S2.5 follow-up; runner map
// manyforge_program_runner/runtime.py `set_persistent_value`,
// `reset_persistent_value`, `clear_persistent_values`,
// `reconcile_persistent_values`, `_persistent_edit`,
// `_edit_persistent_value`, `_require_persistent_fence`,
// `_applied_persistent_keys`).
//
// One command at a time, as a row of the cycle owner (OD-144, OD-214). Each
// reads the Applied Program from the Manager (`applied_selection` on L2, as
// the run start does, O21), reconciles the stored-values register with its
// committed activation (memory first, the register's writer writes behind),
// and then:
// - Set / Reset without a live run: the register row is committed or
//   forgotten, audited with the request key and source label.
// - Set / Reset while a run of this activation holds the values: fenced by
//   the run number and revision the operator saw; the edit goes to that
//   run's store (the run owner's `write_runtime_blackboard` /
//   `reset_runtime_blackboard`), which publishes it and keeps it persistent.
// - Clear: every operator-writable key forgotten in one audited change;
//   refused while a run holds the values.
// - Reconcile: the register follows the committed Apply; the reply names the
//   outcome and every dropped row.
// A completed request key is never applied again
// (`persistent_key_request_replayed`, the cycle owner's completed
// stored-value requests).
//
// An edit without a live run is mirrored by the cycle owner into the
// between-runs value source (cell_value_source.hpp,
// `_follow_idle_persistent_edit`); its row ends once the host answered the
// frames (OD-213 part 3).
//
// Rules: the event loop only; memory only; the one L2 read is an owner
// request whose answer comes back as an event. No wait, no timer.

#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/operator_command.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/types.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>

namespace manyforge::program_engine {

inline constexpr std::string_view kPersistentKeyEditSchema = "manyforge.persistent_key_edit.v2";
inline constexpr std::string_view kPersistentKeyReconciliationSchema =
    "manyforge.persistent_key_reconciliation.v2";

/// The Applied Program's stored-value facts (S2.7 builds them from the
/// `applied_selection` value: the committed activation with its compiled
/// ProgramValues, the Scenario, the Program revision, and the Program-level
/// value check of a run's own write, `_validate_persistent_value`).
struct AppliedValues {
  CommittedActivation activation;
  std::string scenario_id;
  std::string program_revision;
  /// nullopt: the value fits the declaration and the Program.
  std::function<std::optional<TypedError>(const KeyDeclaration &, const CanonicalValue &)> check;
};

class CatalogParameterRules;

class AppliedValueSource {
 public:
  virtual ~AppliedValueSource() = default;
  /// `applied`: the Applied Program read on L2 (its selection and
  /// artifacts, typed). A Scenario without a Program is
  /// `persistent_key_program_unavailable`. `rules` null (stored values):
  /// the key declarations only; given (the between-runs value source): the
  /// node value expressions too, as a run reads them (PublishedKeys).
  [[nodiscard]] virtual std::variant<AppliedValues, TypedError> FromApplied(
      const AppliedProgram &applied, const CatalogParameterRules *rules = nullptr) = 0;
};

class StoredValueCommand final : public OwnerAnswerSink {
 public:
  enum class Action : std::uint8_t { kSet, kReset, kClear, kReconcile };
  /// The run whose store holds the values now (a live run of the Applied
  /// activation).
  struct LiveRun {
    RunId program_run_id{};
    std::uint64_t run_revision{};
    /// The Applied record its start named.
    std::string applied_record_digest;
  };
  /// The edit for the live run's owner (a RunCommand's kind and members).
  struct ToRun {
    RunCommandKind kind;
    RunRequest request;
  };
  /// The end: a refusal, done with the reply's result, or the run's edit.
  using Outcome = std::variant<TypedError, CanonicalValue::Object, ToRun>;
  using Done = std::function<void(Outcome)>;

  /// The P1 command name's action (`set_persistent_value`, ...), or nullopt.
  [[nodiscard]] static std::optional<Action> ActionOf(std::string_view command);

  StoredValueCommand(OwnerRequests &requests, PersistentRegister *stored,
                     AppliedValueSource &applied, Action action, PersistentEditRequest request,
                     std::optional<LiveRun> live, Done done);
  ~StoredValueCommand() override = default;
  StoredValueCommand(const StoredValueCommand &) = delete;
  StoredValueCommand &operator=(const StoredValueCommand &) = delete;

  /// Reads the Applied Program with its artifacts (AppliedReads); refusals
  /// end the command at once.
  void Start();
  /// The Applied Program's stored-value facts this command read (for the
  /// published values view), once it decided.
  [[nodiscard]] const std::optional<AppliedValues> &read_values() const noexcept {
    return read_values_;
  }
  [[nodiscard]] Action action() const noexcept { return action_; }
  /// The command's request members (an idle edit's key and value).
  [[nodiscard]] const PersistentEditRequest &request() const noexcept { return request_; }
  /// What the command does with the Applied Program read (tests call it).
  [[nodiscard]] Outcome Decide(const AppliedProgram &applied);

  // --- OwnerAnswerSink. ---
  void OnAnswer(RequestRef request, const LinkFrame &frame) override;
  void OnLinkLost(RequestRef request, const LinkLost &lost) override;

 private:
  [[nodiscard]] Outcome Edit(const AppliedValues &values);
  [[nodiscard]] Outcome Clear(const AppliedValues &values);
  [[nodiscard]] Outcome Reconcile(const AppliedValues &values);
  [[nodiscard]] RegisterEditIdentity Identity() const;
  void Finish(Outcome outcome);

  OwnerRequests &requests_;
  PersistentRegister *const register_;
  AppliedValueSource &applied_;
  const Action action_;
  const PersistentEditRequest request_;
  const std::optional<LiveRun> live_;
  Done done_;
  AppliedReads reads_;
  std::optional<AppliedValues> read_values_;
  bool finished_{false};
};

}  // namespace manyforge::program_engine
