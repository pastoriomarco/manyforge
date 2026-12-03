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
// Kept: frames in commit order, never withdrawn or re-sent; the baseline carries every key of
// the union (null when unset), an update the rows its write changed; an
// explicit `superseded` retires the source without a fault; a late answer
// for a source the engine retired is recorded only; any other refusal, an
// unknown answer or a changed source epoch is source loss: the fault
// latches once, publishing stops, the host's source is declared lost with
// an exact-sender sequence gap, the run's Program Stop is requested and one
// fault is reported (PublicationFaultSink). No retry, no resend.
//
// Every call is on the event loop and is memory only.

#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_private_stream/engine_link.hpp>

#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::program_engine {

inline constexpr std::string_view kPublicationSchema =
    "manyforge.program_bbkey_publication.v2";
inline constexpr std::string_view kPublicationCommand = "publish_program_bbkeys";
inline constexpr std::uint64_t kMaximumPublicationSequence =
    std::numeric_limits<std::uint64_t>::max();
/// The host's typed proof that an exact-sender gap lost the source.
inline constexpr std::string_view kSequenceGapReason = "program_bb_sequence_gap";
/// O20: the host's pushed fact that a pending source is ready (produced by
/// S1.6), subject {program_run_id}. The run owner (S2.4) watches it while
/// the publisher is pending and calls ValueStore::SourceReady on it.
inline constexpr std::string_view kValueSourceReadyFact = "value_source_ready";

/// The fact key of `kValueSourceReadyFact` for one run's source.
[[nodiscard]] FactKey ValueSourceReadyKey(RunId program_run_id);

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

/// One captured frame, sent once by its writer.
struct PublicationFrame {
  std::uint64_t sequence{};
  /// Which baseline of this source the frame follows (a source left pending
  /// and started again begins a new one).
  std::uint64_t generation{};
  bool baseline{false};
  bool loss_declaration{false};
  OutgoingRequest request;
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

  // --- Answers (the writer hands each frame's answer back). ---

  /// The host's result for `frame`. Frames to send next (a loss
  /// declaration) are appended to `to_send`.
  [[nodiscard]] FrameOutcome OnResult(const PublicationFrame &frame,
                                      const engine_link::Result &result,
                                      std::vector<PublicationFrame> &to_send);
  /// The link closed before the answer: unknown, so source loss (the closed
  /// link is a component fault in its own right, OD-405).
  [[nodiscard]] FrameOutcome OnUnknown(const PublicationFrame &frame,
                                       std::string_view code,
                                       std::vector<PublicationFrame> &to_send);

  // --- Controls. ---

  /// O20: the host's ready fact for this source: a new baseline from the
  /// store's values now.
  [[nodiscard]] std::vector<PublicationFrame> SourceReady(
      const std::vector<PublishedChange> &baseline);
  /// Reset, a new run, a new Applied publication or shutdown: the engine
  /// retires the source itself; later answers are recorded only.
  void Retire();
  /// A writer or the owner found the fault; returns the loss declaration to
  /// send (empty when the source had already ended).
  [[nodiscard]] std::vector<PublicationFrame> Fail(std::string message);

 private:
  [[nodiscard]] std::optional<std::string> Rows(
      const std::vector<PublishedChange> &changes,
      std::map<std::string, CanonicalValue> &rows) const;
  [[nodiscard]] PublicationFrame Frame(std::string_view kind,
                                       std::uint64_t sequence,
                                       const std::map<std::string, CanonicalValue> &rows,
                                       bool baseline);
  [[nodiscard]] std::vector<PublicationFrame> Latch(std::string message);

  PublicationScope scope_;
  std::uint64_t source_ordinal_;
  PublicationFaultSink *faults_;
  PublisherState state_{PublisherState::kUnstarted};
  /// The current published row of every key of the fixed union.
  std::map<std::string, CanonicalValue> current_;
  std::uint64_t next_sequence_{1U};
  std::uint64_t generation_{0U};
  bool baseline_accepted_{false};
  std::optional<std::string> source_epoch_;
  std::optional<TypedError> fault_;
  bool loss_declared_{false};
  bool loss_confirmed_{false};
};

}  // namespace manyforge::program_engine
