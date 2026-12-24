#pragma once

// A run's Program value store (model §2.1 "Program values", §2.3; E3, D8,
// D23, D38, OD-406; slice S2.2 step "The store").
//
// Runner map: manyforge_behavior/orchestration_values.py `ProgramValueStore`
// (typed records, computed keys evaluated on read from one view, the
// system-owned key writers, the published-key subscription), `snapshot`,
// `snapshot_with_failures`, `current_values`; v2_pure.py `LogicWaitForValue`
// and `PublishedWriteHold`.
//
// Ownership and rules: one store per run (and one between runs, the
// cell-level source of R15). It is owned by the run owner and used on the
// event loop only, so it has no lock: a snapshot is one consistent view
// because nothing else runs while it is taken, and "capture, release,
// publish" (the slice step) is capture, then the caller's memory hand-off to
// the link writer. Nothing here waits, reads the disk or calls a peer.
//
// When a key changes (decided):
// - A node's output keys are written exactly in the step that records its
//   result (E3, D23). A node prepares its write (PrepareResultWrite: checked,
//   nothing visible yet); when a host rule reads one of the keys, the
//   prepared write carries the publication frame the node sends as its one
//   request, and the node commits (CommitAtResult) in the step that records
//   its result once the host answered. Before that, every snapshot, read and
//   wait sees the previous value. An in-flow write at a blend commits at the
//   commit fact (O9): the same CommitAtResult, called from that fact.
// - Operator edits and asynchronous system writes (rule states, the active
//   TCP, the grasp-lost key, motion group states) are inputs, not writers
//   (OD-406): they commit at once; a frame they need is sent by the run
//   owner, whose reply to the operator waits for the host's answer (today).
// - `node_outcome.<id>` is `none` from run start and from each new attempt
//   of its node (ResetNodeOutcome, today's system start value), and the
//   outcome from that attempt's result record (a result write).
// - A wait on a value (D8) is evaluated here, where the value is written:
//   at once when the watch is made, then at every commit that changes the
//   watched key or a stored key a watched computed key reads. When met it is
//   kept, and pushed once to its node as a `ValueMet` event; it never
//   re-reads per tick.

#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/value_publication.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// Whether a key of declared type `type` is published to the host (a value
/// source carries bool, int64, float64 and string; ValueStore::Subscribe).
[[nodiscard]] bool PublishedKeyType(std::string_view type) noexcept;

/// Who wrote a value (the runner's record metadata), audited with a
/// persistent change.
struct WriteOrigin {
  /// "program_node", "runtime_control", "persistent_register", "initial",
  /// "interrupt_state_mirror", "program_run_owner", "active_tcp_mirror",
  /// "grasp_lost", "expression".
  std::string value_source;
  std::optional<RunId> program_run_id;
  std::optional<std::string> node_instance_id;
  std::optional<std::uint64_t> node_attempt_id;
  /// An operator edit's request key (32 lowercase hex).
  std::optional<std::string> request_key;
  /// An operator edit's source label (persistent edits).
  std::optional<std::string> source_label;
  /// A node's write: its catalog kind (`logic.set_value`, ...), part of the
  /// edit details the register is given (program_runtime.py record
  /// metadata); not a field of the stored edit record.
  std::optional<std::string> node_id;
};

struct ValueRecord {
  CanonicalValue value;
  WriteOrigin origin;
};

struct KeyWrite {
  std::string key;
  // Empty removes the current value without restoring the initial value.
  std::optional<CanonicalValue> value;
};

/// One operator input edit: a value set, or nullopt for a Reset of a
/// persistent key to `initial:`.
struct InputEdit {
  std::string key;
  std::optional<CanonicalValue> value;
};

/// One motion group's state for `motion_group_state.<group>`.
struct MotionGroupWrite {
  std::string_view group;
  std::string_view state;
};

struct PersistentValueEdit {
  const KeyDeclaration *declaration;
  // Null removes the stored row.
  const CanonicalValue *value;
};

/// The register's side of one Scenario project (PersistentRegister binds
/// it). Memory only: the register's own writer writes the disk behind.
class PersistentValues {
 public:
  virtual ~PersistentValues() = default;
  /// The bounds and storability of a value, before it is published.
  [[nodiscard]] virtual std::optional<TypedError> CheckStorable(
      const KeyDeclaration &declaration, const CanonicalValue &value) const = 0;
  [[nodiscard]] virtual std::optional<TypedError> Commit(
      const KeyDeclaration &declaration, const CanonicalValue &value,
      const WriteOrigin &origin) = 0;
  [[nodiscard]] virtual std::optional<TypedError> Forget(
      const KeyDeclaration &declaration, const WriteOrigin &origin) = 0;
  /// A node result batch is preflighted before publication and rechecked at commit.
  [[nodiscard]] virtual std::optional<TypedError> CheckBatch(
      std::span<const PersistentValueEdit> edits) const = 0;
  [[nodiscard]] virtual std::optional<TypedError> CommitBatch(
      std::span<const PersistentValueEdit> edits, const WriteOrigin &origin) = 0;
  /// A restored value the committed Program refuses: forgotten with a notice.
  virtual void Drop(const KeyDeclaration &declaration, std::string_view reason,
                    const TypedError &error) = 0;
};

/// Where a met watch is pushed: S2.4 binds it to the run (Run::DeliverLocal).
class RunEventSink {
 public:
  virtual ~RunEventSink() = default;
  /// On the event loop, memory only.
  virtual void Post(RunEvent event) = 0;
};

/// What a watched key holds when its watch is evaluated.
struct ValueObservation {
  /// Nullopt while the key has no value (the wait keeps waiting).
  std::optional<CanonicalValue> value;
  /// A watched computed key whose formula failed.
  std::optional<NodeFailure> failure;
};

/// The node's condition (S2.3: Wait for value's comparison): met, not met,
/// or the node's typed failure. Called on the loop, memory only.
using ValueCondition =
    std::function<std::variant<bool, NodeFailure>(const ValueObservation &)>;

/// A node write, checked and not yet visible.
struct PreparedWrite {
  std::vector<KeyWrite> writes;
  WriteOrigin origin;
  /// The frame the node sends as its one request when a host rule reads a
  /// key it changes; nullopt when no publication is needed (or the source
  /// does not exist yet): the write then commits at the result at once.
  std::optional<PublicationFrame> frame;
  /// The store's identity of this write (its pending overlay).
  std::uint64_t write_id{};
};

/// S2.4 (a run's source) and S2.5 (the between-runs source): sends a frame
/// that is no node's own request (a baseline, an input's update, a loss
/// declaration) at once, as a memory hand-off to the link writer
/// (EventLoop::SendOwnerRequest), and hands its answer back to the
/// publisher (ValuePublisher::OnResult). On the event loop; never waits.
class OwnerFrameSender {
 public:
  virtual ~OwnerFrameSender() = default;
  virtual void SendFrame(const ValuePublisher &publisher,
                         PublicationFrame frame) = 0;
};

/// A committed input: the sequences of the frames sent for it, whose
/// answers an operator's reply waits for (today's reply after the host's
/// answer); empty when nothing was published.
struct InputWrite {
  std::vector<std::uint64_t> sequences;
};

/// One row of the display listing (`current_values`).
struct CurrentValueRow {
  std::string key;
  std::string type;
  /// "value", "no_value" or "omitted" (beyond the display budgets).
  std::string value_state;
  std::optional<CanonicalValue> value;
};

/// One consistent view of keys for one attempt (`snapshot_with_failures`).
struct ValueSnapshot {
  KeyValues values;
  /// Optional computed keys whose formula failed (left out of `values`).
  std::map<std::string, ExpressionFailure, std::less<>> failures;
};

enum class ReadProblem : std::uint8_t {
  kUndeclared,
  kNotReadable,
  /// The key has no value (a required key of a snapshot, or a read).
  kNoValue,
  /// A computed key's formula failed.
  kExpression,
};

struct ReadFailure {
  ReadProblem problem{ReadProblem::kNoValue};
  std::string key;
  std::optional<ExpressionFailure> expression;
};

using ValueWatchId = std::uint64_t;

class ValueStore {
 public:
  /// Loads restored persistent values (each checked by the committed
  /// Program; a refused one is dropped through `persistent` with
  /// `value_invalid` and the key starts as if nothing were stored), then the
  /// declared `initial:` values. Refused with `persistent_key_register_unavailable`
  /// when persistent keys are declared and there is no register, and with
  /// `persistent_key_value_invalid` when a restored value names a key that
  /// is not persistent. A restored value beyond the Program value bounds
  /// (kProgramValueTextBytes, `value_capacity`) is loaded as it is (it was
  /// valid under the rules it was recorded with); an `initial:` beyond it
  /// refuses the open with `program_value_capacity_exceeded` for that key.
  /// Every write below is checked against the capacity
  /// (ProgramValues::CheckCapacity).
  [[nodiscard]] static std::variant<std::unique_ptr<ValueStore>, TypedError> Open(
      std::shared_ptr<const ProgramValues> program,
      std::optional<RunId> program_run_id, PersistentValues *persistent,
      const KeyValues &restored, RunEventSink *events,
      OwnerFrameSender *frames);

  [[nodiscard]] const ProgramValues &program() const noexcept { return *program_; }
  [[nodiscard]] std::optional<RunId> program_run_id() const noexcept {
    return program_run_id_;
  }

  // --- Reads. ---

  /// Nullopt when `key` is declared and readable; else why not.
  [[nodiscard]] std::optional<ReadFailure> CheckReadable(std::string_view key) const;
  /// One key's current value; a computed key evaluated now.
  [[nodiscard]] std::variant<CanonicalValue, ReadFailure> Read(
      std::string_view key) const;
  /// The record of a stored key (diagnostics).
  [[nodiscard]] const ValueRecord *Record(std::string_view key) const;
  /// One view of `keys` (each must be readable and have a value) and of the
  /// readable `optional` keys that have one; computed keys evaluated in it.
  /// A failing optional computed key is left out and reported in `failures`.
  [[nodiscard]] std::variant<ValueSnapshot, ReadFailure> Snapshot(
      const std::set<std::string, std::less<>> &keys,
      const std::set<std::string, std::less<>> &optional) const;
  /// A key that held text in this run and the largest text it held
  /// (LargestTextBytes of every value it was given: loaded, committed result,
  /// input or system state; a prepared write that is abandoned never counts).
  struct KeyTextSize {
    std::string_view key;
    std::size_t bytes{0U};
  };
  /// Every key that held text, key order. The slots are fixed at open; a
  /// write only raises one.
  [[nodiscard]] std::vector<KeyTextSize> TextSizes() const;
  /// Every declared key in key order, for display.
  [[nodiscard]] std::vector<CurrentValueRow> CurrentValues() const;
  /// The values revision (W13, OD-470 (ao)): 0 at open, one more at each
  /// commit of a node's result write or an input (a value set or removed);
  /// a prepared write not committed yet leaves it.
  [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }

  // --- Node writes (E3, D23). ---

  /// Whether this result key or one of its computed dependents is sent to
  /// a host subscriber before the tree can take the result.
  [[nodiscard]] bool PublishesResultOf(std::string_view key) const;

  /// Checks a node's result write (declared, stored, writable, its type,
  /// a scene_resource as a runtime value (OD-650 (1)); a persistent value
  /// storable). `node_outcome.<id>` of the writing node
  /// is accepted as a system-owned key with an ended outcome. Nothing is
  /// visible until CommitAtResult. The failure is the node's
  /// (`blackboard_write_failed`, or the register's code).
  [[nodiscard]] std::variant<PreparedWrite, NodeFailure> PrepareResultWrite(
      std::vector<KeyWrite> writes, WriteOrigin origin);
  /// Writes the prepared values in the step that records the node's result
  /// (also for a parent-ended node that completed, E4). A persistent value
  /// the register cannot hold fails the node with the register's code and
  /// invalidates an admitted publication of the write. `changed_values`,
  /// when given, is set to whether the commit changed a stored value (a
  /// value written that differs from the one held, or a held value
  /// forgotten; OD-673).
  [[nodiscard]] std::optional<NodeFailure> CommitAtResult(PreparedWrite write, bool *changed_values = nullptr);
  /// The node ended without its result (its request not sent): the
  /// prepared write is forgotten.
  void Abandon(const PreparedWrite &write);

  // --- Inputs (OD-406): commit at once. ---

  /// An operator's runtime write (or the grasp-lost key): writable keys only.
  [[nodiscard]] std::variant<InputWrite, TypedError> WriteInput(
      std::string_view key, CanonicalValue value, WriteOrigin origin);
  /// An operator Reset of a writable persistent key: its stored value is
  /// forgotten and it starts again from `initial:` (or empty).
  [[nodiscard]] std::variant<InputWrite, TypedError> ResetToInitial(
      std::string_view key, WriteOrigin origin);
  /// Several operator edits as one write (OD-494 (4): a stored-values Clear
  /// is one store write and one publication update): every edit is checked
  /// first (as WriteInput / ResetToInitial check it), a refused one changes
  /// nothing; then the persistent rows, then all values at once with one
  /// CaptureUpdate. Several edits are the between-runs mirror's, whose
  /// register already holds them (its rows never refuse).
  [[nodiscard]] std::variant<InputWrite, TypedError> WriteInputs(
      std::vector<InputEdit> edits, const WriteOrigin &origin);
  /// A new attempt of a motion node: its outcome key is `none` again. A
  /// node whose outcome key the Program does not declare is a defect, refused
  /// with `blackboard_write_failed` (the runner raised; it is not ignored).
  [[nodiscard]] std::variant<InputWrite, TypedError> ResetNodeOutcome(
      std::string_view node_instance_id);
  /// The host's rule state for `interrupt_state.<rule>`; nullopt makes the
  /// key unavailable. False when the Program declares no such key.
  [[nodiscard]] std::variant<InputWrite, TypedError> WriteInterruptState(
      std::string_view rule_id, const std::optional<std::string> &state,
      bool &declared);
  /// One engine step's motion group states (OD-510 (9)): every state is
  /// checked first (a refused one changes nothing), then the changed keys
  /// commit at once. Their publication is a level: one frame for all of
  /// them, at most one in flight; while one is, later changes wait and the
  /// latest values go at its answer (LevelAnswered).
  [[nodiscard]] std::variant<InputWrite, TypedError> WriteMotionGroupStates(
      std::span<const MotionGroupWrite> states);
  /// The level frame was answered, lost or not sent: the changes that
  /// waited go now, as one frame of their latest values.
  void LevelAnswered();
  /// The robot's confirmed TCP (F7 `entry`); null makes the key unavailable.
  /// The key's value is the entry as a Program value {target, frame}. A
  /// target the Program does not declare is ignored (`declared` false).
  [[nodiscard]] std::variant<InputWrite, TypedError> WriteActiveTcp(
      std::string_view component_id, std::string_view command_target_id,
      const link::TcpEntryReference *entry, bool &declared);

  /// F7 `io_anomaly`: an I/O device's counters. Each key the Program
  /// declares is written when its value changed; a device the Program
  /// declares no key for is ignored (`declared` false).
  [[nodiscard]] std::variant<InputWrite, TypedError> WriteIoAnomaly(
      std::string_view component_id, std::int64_t output_overwritten,
      std::int64_t wrong_io_seq_number, std::int64_t output_externally_set, bool &declared);

  // --- Waits on values (D8). ---

  /// Watches a readable key with the node's condition. Evaluated at once and
  /// at each change; when met it is kept and `ValueMet{watch}` is posted to
  /// the run once. A key that is not readable is refused.
  [[nodiscard]] std::variant<ValueWatchId, ReadFailure> Watch(
      std::string_view key, ValueCondition condition);
  void Unwatch(ValueWatchId watch);
  /// The last value a waiting watch saw: a waiting Wait for value keeps
  /// showing it (OD-411 (4)).
  [[nodiscard]] const std::optional<CanonicalValue> *LastObserved(
      ValueWatchId watch) const;

  // --- Publication (R15). ---

  /// Fixes the source's key union once and sends its baseline (through the
  /// OwnerFrameSender). Keys must be declared and of a published type (bool,
  /// int64, float64, string); refused otherwise with
  /// `program_capture_resolution_failed`. Called once the union is known
  /// (the Program's keys and the global rules' keys, from the rule catalog);
  /// until then the publisher is pending (O20).
  [[nodiscard]] std::optional<TypedError> Subscribe(
      const std::set<std::string, std::less<>> &keys, ValuePublisher &publisher);
  /// O20: the host's ready fact for a pending source: a new baseline from
  /// the values now (prepared node writes included: they commit at their
  /// result).
  void SourceReady();
  [[nodiscard]] ValuePublisher *publisher() const noexcept { return publisher_; }
  /// Whether a node's write of `key` needs the host first (a host rule
  /// reads it, or a published computed key reads it).
  [[nodiscard]] bool Published(std::string_view key) const;

 private:
  ValueStore(std::shared_ptr<const ProgramValues> program,
             std::optional<RunId> run, PersistentValues *persistent,
             RunEventSink *events, OwnerFrameSender *frames);

  struct Watched {
    std::string key;
    ValueCondition condition;
    std::optional<CanonicalValue> last;
    bool met{false};
  };

  [[nodiscard]] std::variant<const KeyDeclaration *, ReadFailure> Readable(
      std::string_view key) const;
  void Load(const KeyDeclaration &declaration, CanonicalValue value,
            std::string_view source);
  /// A value about to be held under `key` (load, result commit, input or
  /// system mirror): raises the key's largest text. The one traversal of the
  /// measurement, at the assignment; the capacity checks stay pure.
  void NoteText(std::string_view key, const CanonicalValue &value);
  /// The same for a text of `bytes` (a state text, no value built for it).
  void NoteBytes(std::string_view key, std::size_t bytes);
  /// One key of a change the host is to see: its new value, or null for
  /// no value. Points into the change; nothing is copied (F3).
  struct HostEdit {
    std::string_view key;
    const CanonicalValue *value{nullptr};
  };
  using HostOverlay = std::vector<HostEdit>;
  /// One input committed with others (CommitInputs).
  struct CommittedInput {
    const KeyDeclaration *declaration{nullptr};
    std::optional<CanonicalValue> value;
    WriteOrigin origin;
    /// An operator Reset to `initial:`: its stored row is forgotten.
    bool reset{false};
  };

  /// Computed keys of `keys` and every computed key they read, in dependency
  /// order, from the committed values, or, with `overlay`, from the host's
  /// view (HostValue).
  void EvaluateComputed(const std::set<std::string, std::less<>> &keys,
                        const HostOverlay *overlay, KeyValues &results,
                        std::map<std::string, ExpressionFailure, std::less<>>
                            &failures) const;
  /// One stored key in the host's view: `overlay` first, then the prepared
  /// (sent, not yet committed) node writes, newest first, then the committed
  /// value; null when it has no value. Reads only the key (F3: no view of
  /// all keys is built).
  [[nodiscard]] const CanonicalValue *HostValue(std::string_view key,
                                                const HostOverlay &overlay) const;
  /// The rows a change of `changed` stored keys publishes: each published
  /// stored key that changed, and each published computed key reading them
  /// whose value changed (the last published value is updated). Before is
  /// the host's view, after is it with `after` on top.
  [[nodiscard]] std::vector<PublishedChange> PublishedChanges(
      const std::set<std::string, std::less<>> &changed, const HostOverlay &after);
  /// The published computed keys of `dependents` whose value changed (the
  /// last published value is updated), appended to `changes`.
  void PublishedComputed(const std::set<std::string, std::less<>> &dependents,
                         const HostOverlay &after, std::vector<PublishedChange> &changes);
  /// OD-510 (9): the level frame of the changed motion group keys, unless
  /// one is in flight.
  void SendLevel();
  [[nodiscard]] std::vector<PublishedChange> Baseline();
  void SendOwnerFrames(std::vector<PublicationFrame> frames,
                       std::vector<std::uint64_t> *sequences);
  /// Evaluates the watches a change of these stored keys touches.
  void Changed(const std::set<std::string, std::less<>> &keys);
  [[nodiscard]] std::vector<PersistentValueEdit> PersistentEdits(const std::vector<KeyWrite> &writes) const;
  [[nodiscard]] InputWrite CommitInput(const KeyDeclaration &declaration,
                                       std::optional<CanonicalValue> value,
                                       WriteOrigin origin);
  /// Inputs committed at once: one publication update for all of them.
  [[nodiscard]] InputWrite CommitInputs(std::vector<CommittedInput> inputs);
  void Evaluate(ValueWatchId id, Watched &watch);

  std::shared_ptr<const ProgramValues> program_;
  std::optional<RunId> program_run_id_;
  PersistentValues *persistent_;
  RunEventSink *events_;
  OwnerFrameSender *frames_;
  /// Stored key → the computed keys reading it (through computed keys).
  std::map<std::string, std::set<std::string>, std::less<>> dependents_;
  std::map<std::string, ValueRecord, std::less<>> values_;
  /// One slot per stored key, made at open: the largest text the key held
  /// (nullopt: none yet).
  std::map<std::string, std::optional<std::size_t>, std::less<>> text_sizes_;
  /// Prepared node writes not committed yet (write id → values): only the
  /// publication frames are computed with them.
  std::map<std::uint64_t, std::vector<KeyWrite>> pending_;
  std::uint64_t next_write_{1U};
  ValuePublisher *publisher_{nullptr};
  std::set<std::string, std::less<>> published_;
  /// The last published value of each published computed key.
  std::map<std::string, std::optional<CanonicalValue>, std::less<>>
      published_computed_;
  /// OD-510 (9): the motion group keys changed since the last level frame,
  /// and whether that frame is in flight.
  std::set<std::string, std::less<>> level_changed_;
  bool level_in_flight_{false};
  std::map<ValueWatchId, Watched> watches_;
  std::map<std::string, std::set<ValueWatchId>, std::less<>> watchers_;
  ValueWatchId next_watch_{1U};
  std::uint64_t revision_{0U};
};

/// The common diagnostic of one node input that could not be resolved
/// (orchestration_values.py `input_failure_details`, `describe_input_failure`):
/// code `node_input_unavailable`, details {input_problem, path, source_kind,
/// source_reference, problem} (and a captured-frame refusal's `frame`
/// members). `problem` is the finding on the input value.
[[nodiscard]] NodeFailure InputFailure(ProblemKind problem, bool missing,
                                       const std::optional<std::string> &path,
                                       std::string_view source_kind,
                                       const std::optional<std::string> &reference,
                                       const FrameRefusal *frame = nullptr);
/// The same invalid input under `motion_value_above_program_limit` (a sourced
/// speed scale above the Program parameter of the same name).
[[nodiscard]] NodeFailure LimitFailure(double value, double limit, const std::optional<std::string> &path,
                                       std::string_view source_kind,
                                       const std::optional<std::string> &reference);
/// An expression failure attributed to the node input it was read for
/// (`expression_evaluation_failed`).
[[nodiscard]] NodeFailure ExpressionInputFailure(
    const ExpressionFailure &failure, const std::optional<std::string> &path,
    std::string_view source_kind, const std::optional<std::string> &reference);
/// orchestration_values.py `_dependency_failure`: an expression that read a
/// computed key which could not be computed reports that key's own failure,
/// not merely "has no value".
[[nodiscard]] ExpressionFailure WithDependency(
    ExpressionFailure failure, const std::map<std::string, ExpressionFailure, std::less<>> &failures);
/// A read failure as a node's failure: `expression_evaluation_failed` for a
/// computed key's formula, else `blackboard_read_failed`.
[[nodiscard]] NodeFailure ReadFailureOf(const ReadFailure &failure);

}  // namespace manyforge::program_engine
