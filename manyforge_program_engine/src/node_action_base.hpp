#pragma once

// The common action of every node kind (node_actions.hpp): entry with its
// inputs from one snapshot, the one request, the wait for its pushed result,
// the result with its output keys in one step (E3, D23: through the host's
// publication answer when a host rule reads a key), and End by E4 class.
// Private to the engine's sources.
//
// Judge and Act (N3, OD-470 (aw), (au); typed latches, OD-470 (bo) decision
// 143 option 1, DESIGN-042-typed-judge.md). A link frame is a typed view
// valid for its arrival turn only (run_event.hpp LinkFrame), so nothing keeps
// it: an event is judged at its arrival without effects, and the judgement
// copies what Act needs into the leaf's LATCHED STATE:
// - its request's `accepted` and ok result: the kind's own latch
//   (LatchAccepted, LatchResult: scalars, typed enums, fixed text);
// - a refusal of its request, its cancel or its publication frame, the
//   publication frame's result, a failed result's LinkError, a motion's
//   or gripper's result and F4 rows: a typed copy (TypedError, TypedCopy,
//   typed_copy.hpp: the whole table) in storage reserved at run open
//   (LeafLatches); the io,
//   scene, recovery, planning and answer failures still keep their frame
//   (LatchedFrame, result_failure) until their own copies are decided;
// - a fact naming its request (watch_matched, operation_assessment, job):
//   the kind's latch for that fact on its side of the request's result, or
//   in one of the two decided slots (decision 103) when it decides;
// - a fact of a declared subject, a command, a met value watch: the kind's
//   own state (a mark of its order), or the event itself when it carries no
//   view (a command, a met watch, a deadline, a lost link: moved in).
// Act then takes them in judged order, each exactly as one resume with that
// event took it, through the kinds' handlers below, which cause the effects.
// While the tree is scheduled a leaf acts in the arrival's turn, so Judge then
// Act is today's resume; while it is not (a Halt, a failure pause) the latch
// holds until Execute, and Pending() names what it will apply (PendingEffect).
//
// Storage (C2, C3, policy 2a): the variable-size latches of a leaf live in
// its branch's LeafLatches, reserved once at run open from the run's tree
// (NodeActionFactory: one per branch that can be in flight at once, D4 b,
// sized for the largest bound among the leaves that branch reaches); the
// fixed-size ones are members of the action (made at attempt start).
// Judging assigns into that storage and allocates nothing (see the STOP
// notes on the bounds below).

#include "manyforge_program_engine/node_actions.hpp"
#include "link_arena.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/typed_copy.hpp"
#include "manyforge_program_engine/value_publication.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/node_parameters_native.generated.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;
namespace params = link::params;

// --- Latch bounds (DESIGN-042-typed-judge.md §5) ---------------------------
//
// Each latch is reserved at run open from the run's capacities
// (NodeActionServices::capacities: the host's, from its `cell` fact of the
// run's publication, OD-505 (72) A, OD-510 (6), C16, and the run image's), so
// judging into it allocates nothing.
// - RefusalFrameBytes: a refused request's or cancel's result frame, on any
//   link (engine_link::TypedErrorMaxWireBytes), kept as its TypedError.
// - FrameResultBytes: the publication frame's result: the host's reply
//   (PublishProgramBbkeysReply) or its refusal.
// - operation_rows::SubmitBytes / AssessmentBytes: a motion's submit result
//   and F4 rows, copied whole at arrival (OD-511, typed_copy.hpp).
// (latch_bounds is declared in typed_copy.hpp: the run owner reserves its
// admission copies with the same bounds.)

/// One verified receiver frame, copied at its arrival into storage reserved
/// at run open, and read again typed at Act (the same bytes, so the same
/// view). Left only for LeafLatches::result_failure (io, scene, recovery,
/// planning, answer); its reservation is kTerminalErrorBytes (0), so latching
/// may allocate until those kinds' own copies are decided (p3.md).
class LatchedFrame {
 public:
  void Reserve(const std::size_t bytes) { bytes_.reserve(bytes); }
  void Latch(const LinkFrame &frame) {
    bytes_.assign(frame.message());
    link_ = frame.link();
    present_ = true;
  }
  void Clear() noexcept { present_ = false; }
  [[nodiscard]] bool present() const noexcept { return present_; }
  /// The frame again (its views valid while this latch is unchanged).
  [[nodiscard]] std::optional<LinkFrame> frame() const noexcept {
    return present_ ? LinkFrame::Of(link_, bytes_) : std::nullopt;
  }
  /// The refusal it carries; null for a result with a value.
  [[nodiscard]] const link::LinkError *refusal() const noexcept {
    const auto view = frame();
    return view.has_value() ? view->refusal() : nullptr;
  }

 private:
  std::string bytes_;
  LinkId link_{LinkId::kExecutionHost};
  bool present_{false};
};

/// The variable-size latches of one branch's pending leaf (one leaf per
/// branch is pending at a time, D4 b), reserved once at run open.
struct LeafLatches {
  /// The request's refusal (its result with `error`), typed (OD-507).
  TypedError request_refusal;
  /// The cancel's refusal (E4: a refused cancellation is the node's failure).
  TypedError cancel_refusal;
  /// The publication frame's result (the host's answer to a published write):
  /// its typed L1ResultFrame (OD-507).
  TypedCopy<link::L1ResultFrame> frame_result;
  /// The request's ok result when the kind's verdict on it is a failure that
  /// names the result's own typed error or value (a terminal error, a
  /// rejected recovery): the failure path reads it again at Act. A result
  /// that does not fail latches only the kind's scalars.
  /// Left for io.set_output(s), scene commit, recovery apply, planning and
  /// answer, pending the maintainer's per-kind decision (p3.md).
  LatchedFrame result_failure;
  // A data exchange result, reserved only on a branch that reaches the node.
  TypedCopy<link::DataExchangeResult> data_exchange_result;
  /// A failed result's LinkError (SetTcp, Reset, Simulation, a gripper
  /// command), read at Act; bounded by latch_bounds::ResultErrorBytes.
  TypedCopy<link::LinkError> result_error;
  /// A stop selection's node indices (motion.stop_groups' accepted
  /// selection), reserved at run open to the run's node count.
  std::vector<std::uint64_t> selected_nodes;
  /// OD-513 (14): a motion's or gripper's rows, in the run owner's store
  /// (typed_copy.hpp): the branch's judged F4 rows (null for a branch that
  /// reaches no motion or gripper kind), and the pending leaf's own
  /// request's rows (its result kept once; NewAttempt).
  JudgedRows *judged{nullptr};
  RequestRows *request{nullptr};
};

/// `error` (null: none) kept in `into` (a branch's result_error) at a
/// result's arrival; one past its schema capacities is not kept.
void KeepError(TypedCopy<link::LinkError> &into, const link::LinkError *error);

/// A typed error inside a result value (the LinkError of every result that
/// carries one: SubmitResult, GripperCommandResult, OD-502 (67); StopResult,
/// ResetResult, SimulationResult, OD-505 (72) C) as the node's failure, copied
/// whole (its producer, else `owner`: production_ports.py); `fallback` its
/// code when it names none. Failure path only (Act).
[[nodiscard]] NodeFailure TerminalFailure(const link::LinkError *error, std::string_view fallback);
/// One schema table as its JSON object (the one generated converter,
/// OD-470 (bj) 130): only where the table's content becomes a Program value
/// (a key the node writes).
[[nodiscard]] Object JsonObjectOf(const void *table, std::string_view table_name);

// --- Value helpers for Program values (the store's values and the keys a
// node writes are user-defined dynamic values, OD-487 item 23; memory only,
// never throw for the values they are given). ---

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
/// A view of a schema string (empty for null).
[[nodiscard]] inline std::string_view View(const flatbuffers::String *text) noexcept {
  return text != nullptr ? text->string_view() : std::string_view();
}

[[nodiscard]] const CanonicalValue *Find(const Object &object, std::string_view name);
[[nodiscard]] std::string TextOf(const CanonicalValue *value);
/// The same as a view into `value` (no copy; for judging, C2).
[[nodiscard]] std::string_view TextView(const CanonicalValue *value);
[[nodiscard]] std::optional<double> NumberOf(const CanonicalValue *value);
[[nodiscard]] std::optional<bool> BoolOf(const CanonicalValue *value);

/// The engine's own failure without members (no producer: the engine's own,
/// S2b ruling 8), `reason` when given, `parts`' cause or outside text.
[[nodiscard]] NodeFailure Failure(std::string_view code, std::optional<ErrorReason> reason = std::nullopt,
                                  const ErrorParts &parts = {});
/// A plain FAILURE (the runner's `program_node_failed`,
/// program_runtime.py:298) with its reason.
[[nodiscard]] NodeFailure PlainFailure(ErrorReason reason);
/// A receiver's typed refusal as the node's failure, by value (its frame's
/// bytes copied).
[[nodiscard]] NodeFailure RefusalOf(const LinkFrame &frame);
/// The refusal a latch holds (it must hold one: not `empty()`), as the
/// node's failure (Act: the failure path owns its copy).
[[nodiscard]] inline NodeFailure RefusalOf(const TypedError &latched) { return latched; }

/// The node's own failure `code` (`reason` when given) caused by `cause` (a
/// refused cancel's `owner_cancellation_failed`, a host refusal): the peer's
/// error whole as the typed cause (C18, OD-517 E-1). Cold.
[[nodiscard]] NodeFailure Recoded(const NodeFailure &cause, std::string_view code,
                                  std::optional<ErrorReason> reason = std::nullopt);
/// A request whose link closed before its result (OD-405): `code` (the
/// kind's LostRequestCode) with reason `link_lost`, member outcome unknown,
/// and the link's typed error as cause (OD-517 E-5): its error frame's
/// error, else the connection-lost code with the close cause as reason.
[[nodiscard]] NodeFailure LostFailure(std::string_view code, const LinkLost &lost);

/// The refusal codes of a Start the element held before admission (E4 row 1,
/// contract §5.1: the node's or the run's Stop fence; a simulator that is
/// not playing, OD-411 R21).
[[nodiscard]] bool HeldBeforeAdmission(std::string_view code) noexcept;
/// Such a refusal is the not-started node's cause as it is (RefusalOf): its
/// typed code and the Stop's `hold_revision` (OD-440, OD-448).

/// A motion kind's operation target and payload (production_ports.py
/// `program_motion_participant`): MotionAction's, and the correction
/// preview's (RP-11). `move_id` names the move (the attempt's key, or the
/// preview request's own). A binding refusal is the node's failure.
struct MotionPayloadParts {
  TargetBinding target;
  intent::MotionPayload payload;
  std::optional<double> blend_zone_m;
  bool blend_recheck_goal{false};  // OD-671
};
[[nodiscard]] std::variant<MotionPayloadParts, NodeFailure> MotionPayload(
    const CapturedBinding &binding, const std::string &node_id, const AttemptInputs &inputs,
    const std::string &move_id);

/// The operation intent of one participant under the run's captured
/// identities (production_ports.py `_operation_intent`): its request key,
/// the source `manyforge_behavior`, the run, no scene revision. A node's
/// operation and the correction preview's (RP-11).
[[nodiscard]] intent::OperationIntent OperationOf(const CapturedBinding &binding, const std::string &request_key,
                                                  RunId program_run_id,
                                                  intent::OperationIntentParticipant participant);

struct NodeActionFactory::Shared {
  explicit Shared(RunnerKeyMinter &keys) : minter(keys) {}
  NodeActionServices services;
  std::map<std::string, LeafCapture, std::less<>> leaves;
  std::map<std::string, NodeCarry, std::less<>> carry;
  /// The run's latch arena (DESIGN-042-typed-judge.md §5): one LeafLatches
  /// per branch that can be in flight at once, reserved at run open; and each
  /// leaf's branch, by node instance id.
  std::vector<LeafLatches> latches;
  std::map<std::string, std::size_t, std::less<>> branch_of;
  /// The engine's one class 1 key counter (the cycle owner's).
  RunnerKeyMinter &minter;
  /// The one publication request of the run's node writes (one node's
  /// result write is sent at a time on the event loop; S2-HANDBACK-W2 ruling
  /// item 10): its input views are built at send and encoded at once.
  PublicationRequest publication;
  /// The input views of a node's own typed request (an operation intent's
  /// tables), made right before its Send and rewound after it (Send encodes
  /// at once); its blocks are kept from one request to the next. Block size
  /// as the run owner's (run_owner.cpp kHandoverArenaBytes).
  link_input::Arena arena{link::Encoder::kColdInitialBytes};
  /// Set while a read taken ahead is judged on its answer (OD-626): its
  /// result's writes are kept here instead of written (E3: written when the
  /// tree passes the node).
  std::vector<KeyWrite> *judged_writes{nullptr};
};

class ActionBase : public LeafAction {
 public:
  ActionBase(NodeActionFactory::Shared &shared, const LeafCapture &capture, NodeCarry &carry,
             LeafLatches &latches, E4Class e4);
  ~ActionBase() override;

  LeafStep Enter(LeafContext &context) final;
  [[nodiscard]] AttemptInputs *FinishedInputs() noexcept final { return resolved_ ? &inputs_ : nullptr; }
  [[nodiscard]] LeafHistoryFacts HistoryFacts() const noexcept final { return history_facts_; }
  /// A shared event (judged by several leaves): never kept by copy.
  bool Judge(LeafContext &context, const RunEvent &event) final;
  /// An event this leaf alone receives: a view latched, an owned event
  /// moved in (C2).
  bool JudgeOwned(LeafContext &context, RunEvent &&event) final;
  LeafStep Act(LeafContext &context) final;
  EndResult End(LeafContext &context) final;
  /// What Act will apply, while the tree is not scheduled (decision 143).
  [[nodiscard]] std::optional<PendingEffect> Pending() const final;

 protected:
  /// Both initial entry and automatic motion retry use this resolution.
  [[nodiscard]] std::optional<NodeFailure> ResolveInputs();
  /// After the inputs resolved: send the request (or decide at once).
  [[nodiscard]] virtual LeafStep Begin(LeafContext &context) = 0;

  // --- Judge (at arrival, no effects, no allocation). ---

  /// The request's `accepted`: the kind copies the members it reads.
  virtual void LatchAccepted(const LinkFrame &accepted) { static_cast<void>(accepted); }
  /// The request's ok result: the kind copies the members it reads and its
  /// verdict (a refusal is latched by the base: refused()).
  virtual void LatchResult(LeafContext &context, const LinkFrame &result) {
    static_cast<void>(context);
    static_cast<void>(result);
  }
  /// Where a fact naming the request is latched: its side of the request's
  /// result, or a decided slot.
  enum class FactSlot : std::uint8_t { kBeforeResult, kAfterResult, kDecided0, kDecided1 };
  /// A fact naming the request (watch_matched, operation_assessment, job),
  /// judged for `slot` when it is kept (the kind copies its members there),
  /// or kDecided when it decides (the base picks the decided slot it is
  /// latched into: `decided_slot`). Default: kept (the kind latches it in
  /// LatchRequestFact).
  enum class Judgement : std::uint8_t {
    /// Kept as the latest of its fact on its side of the result.
    kKeep,
    /// Kept and never replaced (a row that decides; at most two before Act).
    kDecided,
    /// Judged into the kind's own state: only its order is kept (the latest),
    /// and the kind acts on what it judged (OnJudged).
    kMark,
    /// The same for a decision: its order is kept and never replaced.
    kDecidedMark,
    /// Judged into the kind's own state; nothing to act on.
    kNothing,
  };
  [[nodiscard]] virtual Judgement JudgeRequestFact(LeafContext &context, const LinkFrame &fact) {
    static_cast<void>(context);
    static_cast<void>(fact);
    return Judgement::kKeep;
  }
  /// Copies a kept or decided fact naming the request into the kind's latch
  /// `slot` (the base picked it from the judgement).
  virtual void LatchRequestFact(const LinkFrame &fact, FactSlot slot) {
    static_cast<void>(fact);
    static_cast<void>(slot);
  }
  /// Any other event the leaf's wait names (a declared subject's fact, a
  /// command, a met value watch, a deadline, a lost link of another link):
  /// kMark/kDecidedMark/kNothing when the kind judges it into its own state,
  /// kKeep to keep the event itself (an owned event only: a fact's view is
  /// never kept).
  [[nodiscard]] virtual Judgement JudgeOther(LeafContext &context, const RunEvent &event) {
    static_cast<void>(context);
    return std::holds_alternative<LinkFrame>(event) ? Judgement::kNothing : Judgement::kKeep;
  }

  // --- Act (effects, in judged order). ---

  /// The request's one result (ordering R1: after its accepted and facts):
  /// the kind reads its latched result, or refused().
  [[nodiscard]] virtual LeafStep OnResult(LeafContext &context) = 0;
  /// The request's `accepted` (latched by LatchAccepted).
  virtual void OnAccepted(LeafContext &context) { static_cast<void>(context); }
  /// A fact naming the request, latched in `slot`.
  [[nodiscard]] virtual LeafStep OnRequestFact(LeafContext &context, link::L1Fact fact, FactSlot slot);
  /// Any other kept event (a deadline, a command, a value, a lost link that
  /// is none of the leaf's requests').
  [[nodiscard]] virtual LeafStep OnOther(LeafContext &context, const RunEvent &event);
  /// A mark, acted on in its judged order: the kind acts on what it judged.
  [[nodiscard]] virtual LeafStep OnJudged(LeafContext &context, bool decided);
  /// End by E4 class (default: L ended; C waits; O cancels).
  [[nodiscard]] virtual EndResult OnEnd(LeafContext &context);
  /// The step when there is nothing to act on: the kind's wait unchanged
  /// (default: Waiting()).
  [[nodiscard]] virtual LeafStep Unchanged() const { return Waiting(); }
  /// The node's code for its request whose link closed before the result
  /// (outcome unknown, OD-405): the runner's raised request,
  /// `owner_request_failed`, unless the kind's port named its own.
  [[nodiscard]] virtual std::string_view LostRequestCode() const noexcept {
    return codes::kOwnerRequestFailed;
  }
  /// What the kind's latched result, decision or mark will apply at Act
  /// (decision 143); nullopt when nothing it latched decides the node. The
  /// base answers for a refusal and a lost link.
  [[nodiscard]] virtual std::optional<PendingEffect> PendingOfKind() const { return std::nullopt; }

  // --- For the kinds. ---

  /// The attempt's resolved parameters (OD-493: typed per kind; the kind is
  /// known at dispatch, so the arm is the kind's own).
  template <class Parameters>
  [[nodiscard]] const Parameters &Params() const {
    return std::get<Parameters>(inputs_.parameters);
  }
  /// A blackboard read of the attempt (a Program value), by its parameter.
  [[nodiscard]] const CanonicalValue *Read(std::string_view parameter) const;
  [[nodiscard]] std::string_view node_id() const noexcept { return capture_.inputs.node_id(); }
  /// The node's kind (OD-493: the parameters' union tag; F4: by index).
  [[nodiscard]] link::NodeParameters kind() const noexcept { return capture_.inputs.kind; }
  [[nodiscard]] const CapturedBinding &binding() const { return *shared_.services.binding; }
  [[nodiscard]] ValueStore &store() const { return *shared_.services.store; }
  [[nodiscard]] const NodeActionServices &services() const { return shared_.services; }
  [[nodiscard]] RunnerKeyMinter &minter() const { return shared_.minter; }

  /// Sends the node's request and waits for it; the refusal of the link is
  /// the node's result (`engine_link_capacity_exceeded`, a closed link).
  [[nodiscard]] LeafStep SendAndWait(LeafContext &context, const OutgoingRequest &request);
  /// Waits for `sent`, the node's `request` already sent under this attempt
  /// (OD-627: a read taken ahead still in flight at the node's entry).
  [[nodiscard]] LeafStep AwaitSent(RequestRef sent, const OutgoingRequest &request);
  /// The wait now (the request, plus a deadline when one is set).
  [[nodiscard]] LeafStep Waiting() const;
  /// Adds a Program-time deadline to the wait.
  void SetDeadline(Nanoseconds program_time);
  void ClearDeadline() { deadline_.reset(); }
  [[nodiscard]] const std::optional<Nanoseconds> &deadline() const noexcept { return deadline_; }
  /// Sends `cancel` naming the request on its element (contract §3.2).
  [[nodiscard]] bool SendCancel(LeafContext &context);
  /// Sends a release-like request on the request's element and keeps
  /// waiting for the request's result.
  [[nodiscard]] bool SendOnElement(LeafContext &context, const OutgoingRequest &request);
  /// Hands a bookkeeping request to the owner after the result.
  void AfterResult(LeafContext &context, const OutgoingRequest &request);
  /// The node's result with its output keys, in one step (E3, D23).
  [[nodiscard]] LeafStep Finish(LeafContext &context, LeafStep step,
                                std::vector<KeyWrite> writes);
  /// Elapsed Program time since entry; `exclude_held` leaves out the time
  /// the node's hold scope was held (AttemptTime, program_clock.py).
  [[nodiscard]] Nanoseconds Elapsed(const LeafContext &context, bool exclude_held) const;
  /// A deadline `limit` after entry, re-armed when held time pushed it back.
  [[nodiscard]] bool TimeLimitReached(LeafContext &context, Nanoseconds limit,
                                      bool exclude_held);

  void AdoptRequest(RequestRef request, const TargetBinding &target, bool accepted);
  [[nodiscard]] CommittedMotion *committed_motion() const noexcept { return committed_motion_; }
  [[nodiscard]] const std::optional<RequestRef> &request() const noexcept { return request_; }
  /// The request's `accepted` was taken (acted on).
  [[nodiscard]] bool accepted() const noexcept { return accepted_; }
  /// The request's `accepted` was judged (latched), acted on or not.
  [[nodiscard]] bool accepted_judged() const noexcept { return accepted_ || judged_[kSlotAccepted].has_value(); }
  /// The request's refusal, when its latched result is one; null otherwise.
  [[nodiscard]] const link::LinkError *refused() const noexcept {
    return latches_.request_refusal.empty() ? nullptr : &latches_.request_refusal.error();
  }
  /// The request's result is judged and not acted on yet.
  [[nodiscard]] bool result_judged() const noexcept { return judged_[kSlotResult].has_value(); }
  /// OD-423 as 0.4.1 (DropHaltReports): the watch reports (facts, met value
  /// watches) judged and not acted on yet are dropped at the first step
  /// after a Halt (a paused wait's ResumeAfterHalt).
  void DropWatchReports();
  /// The wait also names `key` while the request is open (a fact the kind
  /// judges before its result is acted on, OD-470 (au)).
  void AlsoWaitFor(const FactKey &key) { also_fact_ = key; }
  [[nodiscard]] bool ending() const noexcept { return ending_; }
  [[nodiscard]] E4Class e4() const noexcept { return e4_; }
  /// Forgets the request (an automatic retry sends a fresh one).
  void ForgetRequest();
  [[nodiscard]] std::string NodeKey(KeyPhase phase, std::uint8_t part = 0U) const;
  /// A pending effect of this attempt (for PendingOfKind).
  [[nodiscard]] PendingEffect Effect(PendingEffectKind kind, PendingOutcome outcome) const;

  NodeActionFactory::Shared &shared_;
  const LeafCapture &capture_;
  NodeCarry &carry_;
  LeafLatches &latches_;
  NodeAttempt attempt_;
  AttemptInputs inputs_;
  bool resolved_{false};
  /// OD-673: set by the commit (changed_values) and by a kind that knows
  /// its wait was met when armed (matched_when_armed).
  LeafHistoryFacts history_facts_;

 private:
  /// What an event was judged as (one kept per slot). Accepted and results
  /// are the request's own (the cancel's and the publication frame's results
  /// each have theirs; their accepted frames and facts change nothing); a
  /// lost link is kept per link of the leaf's requests.
  enum Slot : std::uint8_t {
    kSlotAccepted,
    kSlotResult,
    kSlotCancelResult,
    kSlotFrameResult,
    kSlotLostRequestLink,
    kSlotLostFrameLink,
    kSlotDeadline,
    kSlotCommand,
    kSlotValue,
    kSlotMark,
    kSlots,
  };
  /// The facts that name a request (l1_values.fbs RequestSubject):
  /// watch_matched, operation_assessment, job.
  static constexpr std::size_t kRequestFacts = 3U;
  [[nodiscard]] static std::size_t RequestFactIndex(link::L1Fact fact) noexcept;
  /// One judgement kept for Act: its order, and what it was. An owned event
  /// without views (a command, a met value watch, a deadline, a lost link) is
  /// moved in; a latched one is only its order (its content is the latch).
  struct Kept {
    std::uint64_t order{0U};
    /// A mark: the kind judged it into its own state.
    bool mark{false};
    /// The L1 fact of a latched request fact (NONE otherwise).
    link::L1Fact fact{link::L1Fact::NONE};
    /// The fact latch's slot (request facts only).
    FactSlot slot{FactSlot::kBeforeResult};
    /// An owned event (nullopt for a latched one).
    std::optional<RunEvent> event;
  };
  /// Judges `event`; moves an owned event from `owned` (== &event) when given.
  [[nodiscard]] bool Absorb(LeafContext &context, const RunEvent &event, RunEvent *owned);
  [[nodiscard]] bool AbsorbFrame(LeafContext &context, const LinkFrame &frame, const RunEvent &event);
  [[nodiscard]] bool Names(const std::optional<RequestRef> &ref, const LinkFrame &frame) const noexcept;
  [[nodiscard]] bool AnyJudged() const noexcept;
  void ClearJudged() noexcept;
  /// One judgement, as one resume took it (the kinds' handlers; effects).
  [[nodiscard]] LeafStep Take(LeafContext &context, std::size_t slot, Kept &kept, bool decided);
  [[nodiscard]] LeafStep OnLost(LeafContext &context, const LinkLost &lost);
  [[nodiscard]] LeafStep OnFrameResult();
  [[nodiscard]] LeafStep CommitWrite();

  CommittedMotion *committed_motion_{nullptr};
  E4Class e4_;
  Nanoseconds entered_at_{0};
  Nanoseconds held_at_entry_{0};
  std::optional<RequestRef> request_;
  /// The request's union type (its cancel and release go to its element).
  link::L1Request request_type_{link::L1Request::NONE};
  link::ElementIn request_element_;
  std::string request_component_;
  std::string request_target_;
  bool accepted_{false};
  std::optional<RequestRef> cancel_;
  std::optional<Nanoseconds> deadline_;
  bool ending_{false};
  // The result's write waiting for the host's publication answer.
  std::optional<PreparedWrite> write_;
  std::optional<RequestRef> frame_request_;
  std::optional<LeafStep> after_write_;
  std::optional<FactKey> also_fact_;
  // N3: judged, not acted on yet. Fixed storage; owned events moved in (C2).
  std::array<std::optional<Kept>, kSlots> judged_;
  /// Facts naming the request, per fact and per side of the request's
  /// result ([1]: judged after a result not acted on yet).
  std::array<std::array<std::optional<Kept>, kRequestFacts>, 2> judged_facts_;
  /// Decided rows and marks, in judged order (decision 103: at most two).
  std::array<std::optional<Kept>, 2> decided_;
  std::uint64_t judged_order_{0U};
};

}  // namespace manyforge::program_engine
