#pragma once

// Value publication to the host's values element (model §2.1 "Program
// values"; D23; contract §2 `{"kind":"values"}`, §3.1, §5.5; O9, O20;
// OD-411 (7) R15). One ordered publisher per source: a captured run, or the
// cell between runs (so that global rules read keys with no run).
//
// Runner map: manyforge_program_runner/bbkey_publication.py
// (ProgramBlackboardKeyPublisher, `_row`, `_request`, `_send`, `_latch`,
// `_declare_lost`, `retire`) and runtime.py (`_start_or_defer_bbkey_source`,
// `_retry_pending_bbkey_sources`, `_stop_for_bbkey_publication_fault`).
//
// What changes (decided):
// - A frame is sent when it is captured, by its writer: a node sends the
//   frame of its own write as its one request and records its result (and
//   the store write) when the host answers (D23, E3); an operator edit or a
//   system write is sent by the run owner (S2.4); the between-runs source's
//   frames by the engine (EventLoop::SendOwnerRequest). There is no drain
//   queue: the host applies frames in sequence order (contract §5.5).
// - A baseline answered `bb_source_not_ready` leaves the source pending with
//   no deadline (OD-411 R15): a visible wait, shown in the run status as
//   "waiting for value publication" naming the source; it ends on the
//   host's ready fact `value_source_ready` (O20, SourceReady). The
//   runner's 30 s budget is gone.
// - One frame per write carries every row the write changed, the published
//   computed keys reading it included (E3: one request per node; accepted).
// - `motion_group_state.<group>` is a level (OD-510 (9), amending OD-498 (c)
//   for this key): one frame per engine step carries every changed group key
//   (and the published computed keys reading them); at most one such frame
//   is in flight per source; at its answer the rows that differ from the
//   last published ones go (CaptureLevel), so a state shorter than one round
//   trip may never be published. `interrupt_state.<rule>` is not published:
//   the host reads its own rule state (OD-510 (9)).
// Kept: frames in commit order, never withdrawn or re-sent; the baseline carries every key of
// the union (null when unset), an update the rows its write changed; an
// explicit `superseded` retires the source without a fault; a late answer
// for a source the engine retired is recorded only; any other refusal, an
// unknown answer or a changed source epoch is source loss: the fault
// latches once, publishing stops, the host's source is declared lost by one
// explicit `lost` frame of this sender (OD-498 (c); the link is ordered and
// lossless, so no sequence gap carries meaning, C22), the run's Program Stop
// is requested and one fault is reported (PublicationFaultSink). No retry,
// no resend.
//
// Every call is on the event loop and is memory only.

#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_command_encode.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::program_engine {

inline constexpr std::uint64_t kMaximumPublicationSequence =
    std::numeric_limits<std::uint64_t>::max();
/// The host's typed proof that the source is lost (its answer to a `lost`
/// declaration, or to an update for a source it already lost).
inline constexpr std::string_view kSourceLostReason = "program_bb_source_lost";
/// The identities every frame repeats. The between-runs source has no
/// claim and no run.
struct PublicationScope {
  std::optional<std::uint64_t> claim_generation;
  std::optional<RunId> program_run_id;
  std::string program_binding_id;
  std::uint64_t active_publication_generation{};
  std::uint64_t cycle_generation{};
  friend bool operator==(const PublicationScope &, const PublicationScope &) =
      default;
};

/// One committed change of a published key (orchestration_values.py
/// `PublishedKeyChange`); `value` is nullopt when the key has no value.
struct PublishedChange {
  std::string key;
  std::string value_type;
  std::optional<CanonicalValue> value;
};

/// One published row (bbkey_publication.py `_row`): the key, its type and
/// its wire value (int64 as canonical decimal text, JSON null when unset).
struct PublicationRow {
  std::string name;
  link::ProgramBlackboardValueType value_type{link::ProgramBlackboardValueType::bool_};
  /// Null, Bool, Number or Text.
  link::ValueKind kind{link::ValueKind::Null};
  bool boolean{false};
  double number{0.0};
  std::string text;
  friend bool operator==(const PublicationRow &, const PublicationRow &) = default;
};

/// One captured frame, sent once by its writer. It owns its typed data
/// (S2-HANDBACK-W2 ruling item 10); its request's input views are built at
/// send time (PublicationRequest).
struct PublicationFrame {
  std::uint64_t sequence{};
  /// Which baseline of this source the frame follows (a source left pending
  /// and started again begins a new one).
  std::uint64_t generation{};
  bool baseline{false};
  PublicationScope scope;
  /// The frame's arm (OD-499 (52)): `lost` is this sender's loss
  /// declaration, an arm without value members (no rows).
  link::ProgramBlackboardPublicationBody kind{link::ProgramBlackboardPublicationBody::update};
  /// Sorted by name.
  std::vector<PublicationRow> rows;
  /// The source's level frame (OD-510 (9)): its answer lets the next one go.
  bool level{false};
};

/// One change the publisher cannot put in a row: its reason and the
/// offending key, so the fault names the key (C19, OD-491).
struct RowRefusal {
  ErrorReason reason{};
  std::string key;
};

/// The `values` `publish_program_bbkeys` request of a frame, built at send
/// time into storage this object keeps: one per sender, reserved for its
/// source's key union (`Reserve`), so building allocates nothing then (C2).
/// The request's views are valid until the next Build or this object's end;
/// the sender's Send encodes them at once.
class PublicationRequest {
 public:
  PublicationRequest() = default;
  PublicationRequest(const PublicationRequest &) = delete;
  PublicationRequest &operator=(const PublicationRequest &) = delete;

  /// Room for frames of up to `rows` rows.
  void Reserve(std::size_t rows);
  [[nodiscard]] const OutgoingRequest &Build(const PublicationFrame &frame);

 private:
  /// The decimal sequence (at most 20 digits), written in place.
  std::array<char, 20U> message_sequence_{};
  std::vector<link::ValueIn> values_;
  std::vector<link::ProgramBlackboardValueIn> rows_;
  /// The frame's arm, one of three (OD-499 (52)).
  link::ProgramBlackboardBaselineIn baseline_{};
  link::ProgramBlackboardUpdateIn update_{};
  link::ProgramBlackboardSourceLostIn lost_{};
  link::ProgramBlackboardPublicationIn publication_{};
  link::PublishProgramBbkeysCommandIn command_{};
  OutgoingRequest request_;
};

enum class PublisherState : std::uint8_t {
  /// Not started yet: the key union is unknown (the global rule catalog).
  kUnstarted,
  kBaselineSent,
  /// The baseline was answered `bb_source_not_ready` (O20).
  kPending,
  kInstalled,
  kRetired,
  kFaulted,
};

/// How a frame's answer was taken.
enum class FrameOutcome : std::uint8_t {
  kAccepted,
  kSuperseded,
  /// The source became pending, or the frame belonged to a source or
  /// baseline that is gone: recorded only.
  kRecorded,
  /// Source loss: the fault latched.
  kLost,
};

class ValuePublisher;

/// S2.4 and S2.5: what a source fault does beyond the publisher. Both calls
/// are on the event loop inside a write or an answer; they must only hand
/// over (post the run's Program Stop, latch the runner fault and its fence)
/// and must not call back into the store or the publisher.
class PublicationFaultSink {
 public:
  virtual ~PublicationFaultSink() = default;
  /// Once per source, when the fault latches (`program_bbkey_publication_failed`).
  virtual void OnPublicationFault(const ValuePublisher &publisher,
                                  const TypedError &fault) = 0;
  /// The loss declaration was answered: `confirmed` when the host answered
  /// the typed sequence-gap loss (runtime.py `_settle_bbkey_losses`).
  virtual void OnLossSettled(const ValuePublisher &publisher, bool confirmed) = 0;
};

class ValuePublisher {
 public:
  /// `source_ordinal`: the engine's creation order of its sources (a newer
  /// ACKed between-runs source settles older losses, S2.5).
  ValuePublisher(PublicationScope scope, std::uint64_t source_ordinal,
                 PublicationFaultSink *faults);

  [[nodiscard]] const PublicationScope &scope() const noexcept { return scope_; }
  [[nodiscard]] std::uint64_t source_ordinal() const noexcept {
    return source_ordinal_;
  }
  [[nodiscard]] PublisherState state() const noexcept { return state_; }
  /// Shown in the run status as the step "waiting for value publication"
  /// (O20): not started, or its baseline answered not ready.
  [[nodiscard]] bool pending() const noexcept {
    return state_ == PublisherState::kUnstarted ||
           state_ == PublisherState::kPending;
  }
  [[nodiscard]] bool baseline_accepted() const noexcept {
    return baseline_accepted_;
  }
  [[nodiscard]] bool loss_confirmed() const noexcept { return loss_confirmed_; }
  [[nodiscard]] const std::optional<TypedError> &fault() const noexcept {
    return fault_;
  }
  /// Frames go out once installed or behind the baseline in flight.
  [[nodiscard]] bool capturing() const noexcept {
    return state_ == PublisherState::kBaselineSent ||
           state_ == PublisherState::kInstalled;
  }

  // --- The store's side (capture only). ---

  /// The baseline (sequence 1) of every key of the union, from the store's
  /// values now. Empty when the source is retired or faulted.
  [[nodiscard]] std::vector<PublicationFrame> Start(
      const std::vector<PublishedChange> &baseline);
  /// One frame for one write's changes (sequence n), when capturing;
  /// nothing while the source does not exist yet (writes only commit).
  [[nodiscard]] std::vector<PublicationFrame> CaptureUpdate(
      const std::vector<PublishedChange> &changes);
  /// OD-510 (9): the level frame of `changes`: only the rows that differ
  /// from the last published ones; none when no row differs or the source
  /// is not capturing.
  [[nodiscard]] std::vector<PublicationFrame> CaptureLevel(
      const std::vector<PublishedChange> &changes);

  // --- Answers (the writer hands each frame's answer back). ---

  /// The host's result for `frame`. Frames to send next (a loss
  /// declaration) are appended to `to_send`.
  [[nodiscard]] FrameOutcome OnResult(const PublicationFrame &frame,
                                      const link::L1ResultFrame &result,
                                      std::vector<PublicationFrame> &to_send);
  /// The link closed before the answer: unknown, so source loss (the closed
  /// link is a component fault in its own right, OD-405); `failure` is the
  /// link's typed error, kept as the fault's cause.
  [[nodiscard]] FrameOutcome OnUnknown(const PublicationFrame &frame,
                                       const link::LinkError &failure,
                                       std::vector<PublicationFrame> &to_send);

  // --- Controls. ---

  /// O20: the host's ready fact for this source: a new baseline from the
  /// store's values now.
  [[nodiscard]] std::vector<PublicationFrame> SourceReady(
      const std::vector<PublishedChange> &baseline);
  /// Reset, a new run, a new Applied publication or shutdown: the engine
  /// retires the source itself; later answers are recorded only.
  void Retire();
  /// A writer or the owner found the fault (`refusal`, the typed error it
  /// reports); returns the loss declaration to send (empty when the source
  /// had already ended).
  [[nodiscard]] std::vector<PublicationFrame> Fail(const TypedError &refusal);

 private:
  [[nodiscard]] std::optional<RowRefusal> Rows(
      const std::vector<PublishedChange> &changes,
      std::map<std::string, PublicationRow, std::less<>> &rows) const;
  [[nodiscard]] PublicationFrame Frame(link::ProgramBlackboardPublicationBody kind,
                                       std::uint64_t sequence,
                                       const std::map<std::string, PublicationRow, std::less<>> &rows,
                                       bool baseline);
  [[nodiscard]] std::vector<PublicationFrame> Latch(TypedError fault);

  PublicationScope scope_;
  std::uint64_t source_ordinal_;
  PublicationFaultSink *faults_;
  PublisherState state_{PublisherState::kUnstarted};
  /// The current published row of every key of the fixed union.
  std::map<std::string, PublicationRow, std::less<>> current_;
  std::uint64_t next_sequence_{1U};
  std::uint64_t generation_{0U};
  bool baseline_accepted_{false};
  std::optional<std::string> source_epoch_;
  std::optional<TypedError> fault_;
  bool loss_declared_{false};
  bool loss_confirmed_{false};
};

}  // namespace manyforge::program_engine
