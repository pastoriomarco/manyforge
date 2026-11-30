#pragma once

// The common action of every node kind (node_actions.hpp): entry with its
// inputs from one snapshot, the one request, the wait for its pushed result,
// the result with its output keys in one step (E3, D23: through the host's
// publication answer when a host rule reads a key), and End by E4 class.
// Private to the engine's sources.

#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/program_values.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::program_engine {

namespace codes = core::error_codes;
namespace el = engine_link;
using Object = CanonicalValue::Object;

struct NodeActionFactory::Shared {
  explicit Shared(RunnerKeyMinter &keys) : minter(keys) {}
  NodeActionServices services;
  std::map<std::string, LeafCapture, std::less<>> leaves;
  std::map<std::string, NodeCarry, std::less<>> carry;
  /// The engine's one class 1 key counter (the cycle owner's).
  RunnerKeyMinter &minter;
};

// --- Value helpers (memory only; never throw for the values they are given:
// strings come from canonical values or literals, numbers are finite). ---

[[nodiscard]] inline CanonicalValue Str(const std::string_view text) {
  return CanonicalValue(std::string(text));
}
[[nodiscard]] inline CanonicalValue Num(const double value) { return CanonicalValue(value); }
[[nodiscard]] inline CanonicalValue Bool(const bool value) { return CanonicalValue(value); }
[[nodiscard]] inline CanonicalValue Obj(Object members) {
  return CanonicalValue(std::move(members));
}
[[nodiscard]] inline CanonicalValue Count(const std::uint64_t value) {
  return IntegerValue(static_cast<std::int64_t>(value));
}

[[nodiscard]] const CanonicalValue *Find(const Object &object, std::string_view name);
[[nodiscard]] std::string TextOf(const CanonicalValue *value);
[[nodiscard]] std::optional<double> NumberOf(const CanonicalValue *value);
[[nodiscard]] std::optional<bool> BoolOf(const CanonicalValue *value);

[[nodiscard]] NodeFailure Failure(std::string_view code, std::string message,
                                  Object details = {});
/// A plain FAILURE without a stable reason (the runner's
/// `program_node_failed`, program_runtime.py:298), its feedback as message.
[[nodiscard]] NodeFailure PlainFailure(std::string feedback);
/// An owner failure's message with its structured cause and failed
/// reference named once (orchestration_ports.py `describe_owner_failure`).
[[nodiscard]] std::string DescribeOwnerFailure(const std::string &message, const Object &details);
/// A receiver's typed refusal as the node's failure (its message described).
[[nodiscard]] NodeFailure RefusalOf(const el::LinkError &error);
/// The reason an interrupted request carries. A result that names its
/// operation is projected as the runner observed a stopped operation
/// (production_ports.py `_observation`, stop_outcome.hpp
/// OperationSnapshotFromFacts with the request's pushed assessment
/// `assessment_fact`): `operation_<state>`, or the typed cause of a Program
/// or collision Stop with its details; the details also carry the Stop's
/// `stop_event_id` and an operator Stop's authored failure policy. A result
/// with no operation keeps its own terminal error when it names one, else
/// `node_request_interrupted`.
[[nodiscard]] NodeFailure InterruptedReason(const Object *value, std::string message,
                                            const Object *assessment_fact = nullptr);

[[nodiscard]] Object Element(std::string_view kind);
[[nodiscard]] Object TargetElement(std::string_view kind, const TargetBinding &target);
[[nodiscard]] Object IoElement(std::string_view component_id);

/// `_pose3`: {position_m {x_m, y_m, z_m}, orientation {x, y, z, w}}.
[[nodiscard]] std::variant<CanonicalValue, std::string> WirePose(const CanonicalValue &pose);

/// A motion kind's operation target and payload (production_ports.py
/// `program_motion_participant`): MotionAction's, and the correction
/// preview's (RP-11). `move_id` names the move (the attempt's key, or the
/// preview request's own). A binding refusal is the node's failure.
struct MotionPayloadParts {
  TargetBinding target;
  CanonicalValue payload;
};
[[nodiscard]] std::variant<MotionPayloadParts, NodeFailure> MotionPayload(
    const CapturedBinding &binding, const std::string &node_id, const AttemptInputs &inputs,
    const std::string &move_id);

/// The refusal codes of a Start the element held before admission (E4 row 1,
/// contract §5.1: the node's or the run's Stop fence; a simulator that is
/// not playing, OD-411 R21).
[[nodiscard]] bool HeldBeforeAdmission(std::string_view code) noexcept;
/// Such a refusal as the cause of the not-started node: its typed code, with
/// the Stop's `hold_revision` as a number (the Kernel's error details are
/// text); a Manager's `projection_status` (no effect) is no part of it
/// (OD-440, OD-448).
[[nodiscard]] NodeFailure HeldRefusal(const el::LinkError &error);

class ActionBase : public LeafAction {
 public:
  ActionBase(NodeActionFactory::Shared &shared, const LeafCapture &capture,
             NodeCarry &carry, E4Class e4);
  ~ActionBase() override;

  LeafStep Enter(LeafContext &context) final;
  LeafStep Resume(LeafContext &context, const RunEvent &event) final;
  EndResult End(LeafContext &context) final;

 protected:
  /// After the inputs resolved: send the request (or decide at once).
  [[nodiscard]] virtual LeafStep Begin(LeafContext &context) = 0;
  /// The request's one result (ordering R1: after its accepted and facts).
  [[nodiscard]] virtual LeafStep OnResult(LeafContext &context, const el::Result &result) = 0;
  /// The request's `accepted` (kept in `accepted_` before this call).
  virtual void OnAccepted(LeafContext &context) { static_cast<void>(context); }
  /// A fact naming the request (kept in `facts_` before this call).
  [[nodiscard]] virtual LeafStep OnRequestFact(LeafContext &context, const el::Fact &fact);
  /// Any other event the kind waits for (a deadline, a command, a value).
  [[nodiscard]] virtual LeafStep OnOther(LeafContext &context, const RunEvent &event);
  /// End by E4 class (default: L ended; C waits; O cancels).
  [[nodiscard]] virtual EndResult OnEnd(LeafContext &context);
  /// The node's code for its request whose link closed before the result
  /// (outcome unknown, OD-405): the runner's raised request,
  /// `owner_request_failed`, unless the kind's port named its own.
  [[nodiscard]] virtual std::string_view LostRequestCode() const noexcept {
    return codes::kOwnerRequestFailed;
  }

  // --- For the kinds. ---

  [[nodiscard]] const CanonicalValue *Param(std::string_view id) const;
  [[nodiscard]] const CanonicalValue *Read(std::string_view parameter) const;
  [[nodiscard]] const std::string &node_id() const noexcept {
    return capture_.inputs.node_id;
  }
  [[nodiscard]] const CapturedBinding &binding() const { return *shared_.services.binding; }
  [[nodiscard]] ValueStore &store() const { return *shared_.services.store; }
  [[nodiscard]] const NodeActionServices &services() const { return shared_.services; }
  [[nodiscard]] RunnerKeyMinter &minter() const { return shared_.minter; }

  /// Sends the node's request and waits for it; the refusal of the link is
  /// the node's result (`engine_link_capacity_exceeded`, a closed link).
  [[nodiscard]] LeafStep SendAndWait(LeafContext &context, LinkId link, Object element,
                                     std::string command, Object members,
                                     bool facts_follow_result = false);
  /// The wait now (the request, plus a deadline when one is set).
  [[nodiscard]] LeafStep Waiting() const;
  /// Adds a Program-time deadline to the wait.
  void SetDeadline(Nanoseconds program_time);
  void ClearDeadline() { deadline_.reset(); }
  [[nodiscard]] const std::optional<Nanoseconds> &deadline() const noexcept { return deadline_; }
  /// Sends `cancel` naming the request on its element (contract §3.2).
  [[nodiscard]] bool SendCancel(LeafContext &context);
  /// Sends a release-like request (e.g. `release_io_watch`) on the
  /// request's element and keeps waiting for the request's result.
  [[nodiscard]] bool SendOnElement(LeafContext &context, std::string command, Object members);
  /// Hands a bookkeeping request to the owner after the result.
  void AfterResult(LeafContext &context, LinkId link, Object element, std::string command,
                   Object members);
  /// The node's result with its output keys, in one step (E3, D23).
  [[nodiscard]] LeafStep Finish(LeafContext &context, LeafStep step,
                                std::vector<KeyWrite> writes);
  /// Elapsed Program time since entry; `exclude_held` leaves out the time
  /// the node's hold scope was held (AttemptTime, program_clock.py).
  [[nodiscard]] Nanoseconds Elapsed(const LeafContext &context, bool exclude_held) const;
  /// A deadline `limit` after entry, re-armed when held time pushed it back.
  [[nodiscard]] bool TimeLimitReached(LeafContext &context, Nanoseconds limit,
                                      bool exclude_held);

  [[nodiscard]] const std::optional<RequestRef> &request() const noexcept { return request_; }
  [[nodiscard]] const std::optional<Object> &accepted() const noexcept { return accepted_; }
  [[nodiscard]] const Object *RequestFact(std::string_view fact) const;
  [[nodiscard]] bool ending() const noexcept { return ending_; }
  [[nodiscard]] E4Class e4() const noexcept { return e4_; }
  /// Forgets the request (an automatic retry sends a fresh one).
  void ForgetRequest();
  [[nodiscard]] std::string NodeKey(KeyPhase phase, std::uint8_t part = 0U) const;

  NodeActionFactory::Shared &shared_;
  const LeafCapture &capture_;
  NodeCarry &carry_;
  NodeAttempt attempt_;
  AttemptInputs inputs_;

 private:
  [[nodiscard]] LeafStep OnFrameResult(const el::Result &result);
  [[nodiscard]] LeafStep CommitWrite();

  E4Class e4_;
  Nanoseconds entered_at_{0};
  Nanoseconds held_at_entry_{0};
  std::optional<RequestRef> request_;
  Object request_element_;
  std::optional<Object> accepted_;
  std::map<std::string, Object, std::less<>> facts_;
  std::optional<RequestRef> cancel_;
  std::optional<Nanoseconds> deadline_;
  bool ending_{false};
  // The result's write waiting for the host's publication answer.
  std::optional<PreparedWrite> write_;
  std::optional<RequestRef> frame_request_;
  std::optional<LeafStep> after_write_;
};

}  // namespace manyforge::program_engine
