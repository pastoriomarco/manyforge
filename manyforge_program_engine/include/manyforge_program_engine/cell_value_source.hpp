#pragma once

// The cell-level value source between runs (S2.2's "cell between runs";
// model §2.1 "Program values"; R15, O20). Runner map:
// manyforge_program_runner/runtime.py `_start_idle_bbkey_publication`,
// `_follow_idle_persistent_edit`, `_applied_publication_generation`,
// `_follow_cell_bbkey_source`, `_new_bbkey_publisher` (the fence and its
// settlement), `_settle_bbkey_losses`, `_settle_superseded_bbkey_losses`.
//
// The cycle owner owns one. It is followed at startup, at each Apply notice
// (`reconcile_persistent_values`) and at the end of each Reset; each follow:
// 1. reads the Applied Program (AppliedReads on L2, with the node
//    environment), then the host's L1 `targets` for
//    `identity.active_publication_generation`; a host still naming another
//    bundle or graph waits for the next notice (the runner's None);
// 2. keeps the current source when its identity (binding, publication
//    generation, cycle generation) is unchanged; drops reads older than the
//    identity installed;
// 3. otherwise retires the current source and opens a run-less ValueStore
//    over the Applied ProgramValues restored from the register (it only
//    mirrors the register: its persistent side writes nothing), seeds
//    `interrupt_state.*` from F6 and the robots' Active TCP keys from F7
//    (W0: kept even with nothing to send), and, when the key union (the
//    Program's node-rule keys plus the Program keys the Deployment's rules
//    read) is not empty, subscribes a ValuePublisher with no claim and no
//    run. This object is the store's OwnerFrameSender (frames on L1 with
//    run 0) and the publisher's PublicationFaultSink.
// One follow at a time; a follow asked for meanwhile runs after it.
//
// An idle stored-value edit is mirrored into the source's store (`Mirror`);
// the edit's reply follows its frames' answers (OD-213 part 3).
//
// A baseline the host answers `bb_source_not_ready` leaves the source
// pending (O20) until the host's `value_source_ready` fact with subject
// {program_run_id: null} (the run-less source's; a run's names its run):
// then a new baseline from the values now (`SourceReady`). The runner
// retried its pending sources of both kinds at each liveness observation
// (runtime.py `_retry_pending_bbkey_sources`).
//
// A source fault fences (the runner fault latch) and drops the source
// locally; a loss the host confirms, or the ACKed baseline of a newer
// between-runs source, settles it; the fence is released when no loss is
// left open. A fault never stops a run (there is none).
//
// Every call is on the event loop, memory only; the reads and frames are
// owner requests whose answers come back as events. No wait, no timer.

#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/rule_catalog.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"
#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::program_engine {

/// What the cycle owner knows when a follow decides.
struct CellContext {
  /// The idle cycle's generation.
  std::uint64_t cycle_generation{};
  /// A run is open: no between-runs source is installed meanwhile.
  bool run_open{false};
  /// A rule's latest kept F6 state (nullopt: unknown). F6 carries no
  /// publication: after an Apply it may still be the previous rule's of the
  /// same id until the host's next row (OD-650 round 5).
  std::function<std::optional<link::RuleState>(std::string_view rule_id)> rule_state;
  /// The loop's latest engine-wide fact (F7 for the Active TCP; F8, whose
  /// rule catalog a source is installed with, OD-650 round 4), or null.
  std::function<const KeptFact *(const FactKey &)> latest_fact;
};

class CellValueSource final : public OwnerAnswerSink,
                              public OwnerFrameSender,
                              public PublicationFaultSink {
 public:
  using Context = std::function<CellContext()>;

  CellValueSource(OwnerRequests &requests, PersistentRegister &stored, AppliedValueSource &applied,
                  Context context);
  ~CellValueSource() override;
  CellValueSource(const CellValueSource &) = delete;
  CellValueSource &operator=(const CellValueSource &) = delete;

  void SetFaultLatch(PublicationFaultLatch *latch) noexcept { latch_ = latch; }
  void SetLog(LogSink *log) noexcept { log_ = log; }

  /// Startup, an Apply notice, the end of a Reset.
  void Follow();
  /// A run starts (or the engine stops): the source ends here, locally.
  void Retire();
  /// An idle stored-value edit or Clear (the register already holds it),
  /// mirrored as one store write with one publication update (OD-494 (4));
  /// `done` once the host answered every frame it sent (at once when none).
  /// A refused mirror is source loss (`_follow_idle_persistent_edit`).
  void Mirror(std::vector<InputEdit> edits, const WriteOrigin &origin,
              std::function<void()> done);
  /// O20: the host's ready fact for the run-less source.
  void SourceReady();
  /// F7 `active_tcp` of one robot (W0): its TCP keys in the store.
  void OnActiveTcp(std::string_view robot, const link::ActiveTcpValue &value);
  /// F7 `io_anomaly` of one I/O device: its `io_anomaly.<component_id>.*`
  /// keys in the store between runs.
  void OnIoAnomaly(std::string_view component_id, const link::IoAnomalyValue &value);
  /// F6: a rule's state, for `interrupt_state.<rule>` (the keys the source
  /// sends are fixed at its install, from its publication's complete
  /// catalog, OD-650 round 4).
  /// The cycle owner calls it per `state` edge of an ordered F6 (in order),
  /// then with the latest (S2-HANDBACK-W2 item 6); `state`: an
  /// `interrupt_state` value (inactive, clear, tripped), else none.
  void OnRuleState(std::string_view rule_id, std::optional<link::RuleState> state);
  /// OD-650 round 4: a `cell` fact arrived (before the loop keeps it): a
  /// follow waiting for its publication's rule catalog goes on with it.
  void OnCatalog(const link::CellValue &cell);
  /// OD-650 round 4: the host's link closed (for good: no link reopens): a
  /// follow waiting for a catalog ends, and a later one ends at its wait's
  /// entry (OD-650 round 5).
  void CatalogLost();
  /// At the turn end: the reads that ended are released.
  void ReleaseEnded();

  // --- Reads (status, tests). ---
  [[nodiscard]] const ValuePublisher *publisher() const noexcept;
  [[nodiscard]] const ValueStore *store() const noexcept;
  [[nodiscard]] bool following() const noexcept { return following_; }
  [[nodiscard]] std::size_t open_losses() const noexcept { return open_losses_.size(); }

  // --- OwnerAnswerSink (the reads, the `targets` read and the frames). ---
  void OnAnswer(RequestRef request, const LinkFrame &frame) override;
  void OnLinkLost(RequestRef request, const LinkLost &lost) override;

  // --- OwnerFrameSender. ---
  void SendFrame(const ValuePublisher &publisher, PublicationFrame frame) override;

  // --- PublicationFaultSink. ---
  void OnPublicationFault(const ValuePublisher &publisher, const TypedError &fault) override;
  void OnLossSettled(const ValuePublisher &publisher, bool confirmed) override;

 private:
  struct Source;
  struct Sent {
    Source *source{nullptr};
    PublicationFrame frame;
  };
  struct EditWait {
    const Source *source{nullptr};
    std::set<std::uint64_t> sequences;
    std::function<void()> done;
  };

  void Applied(std::variant<AppliedReads::Result, TypedError> outcome);
  /// The host's `targets` answer (its result frame), or null: its link was lost.
  void Targets(const LinkFrame *answer);
  /// The source of `read` once `cell` (F8's latest, or null) carries its
  /// publication's catalog for its Applied selection: waits for an older (or
  /// no) catalog; ends the follow on a newer one or on another identity at
  /// that publication (superseded).
  void AtCatalog(AppliedReads::Result read, std::uint64_t publication_generation, const link::CellValue *cell);
  /// The loop's latest `cell` fact, or null.
  [[nodiscard]] const link::CellValue *LatestCell() const;
  void Install(const AppliedProgram &applied, std::uint64_t publication_generation, const AppliedRuleCatalog &catalog);
  void EndFollow();
  /// Subscribes `source`'s publisher to `keys` and sends its baseline.
  void Publish(Source &source, const std::set<std::string, std::less<>> &keys);
  void Line(core::LogSeverity severity, std::string_view code, std::string text);
  [[nodiscard]] Source *SourceOf(const ValuePublisher &publisher) const;
  void RetireCurrent();
  void Answered(const Source *source, std::uint64_t sequence);
  void Settle(const std::function<bool(std::uint64_t)> &settles);
  void WriteActiveTcp(Source &source, std::string_view robot, const link::ActiveTcpValue &value);
  void WriteIoAnomaly(Source &source, std::string_view component_id, const link::IoAnomalyValue &value);
  void Prune();

  OwnerRequests &requests_;
  PersistentRegister &stored_;
  AppliedValueSource &applied_;
  Context context_;
  PublicationFaultLatch *latch_{nullptr};
  LogSink *log_{nullptr};

  bool following_{false};
  bool again_{false};
  std::unique_ptr<AppliedReads> reads_;
  std::vector<std::unique_ptr<AppliedReads>> ended_reads_;
  std::optional<AppliedReads::Result> read_;
  std::optional<RequestRef> targets_request_;
  /// OD-650 round 4: the host's reads of a follow waiting for its
  /// publication's rule catalog (AtCatalog), and that publication.
  struct CatalogWait {
    AppliedReads::Result read;
    std::uint64_t publication_generation{};
  };
  std::optional<CatalogWait> catalog_wait_;
  /// The host's link closed (CatalogLost): no catalog arrives any more.
  bool catalog_lost_{false};

  std::unique_ptr<Source> current_;
  /// Retired or faulted sources whose frames are still answered.
  std::vector<std::unique_ptr<Source>> retired_;
  std::map<RequestRef, Sent> sent_;
  /// The frames' requests, built at send time (ruling item 10), reserved for
  /// the largest key union published (configuration: a source's install).
  PublicationRequest request_;
  std::size_t request_rows_{0U};
  std::vector<EditWait> edit_waits_;
  /// The identity last installed: (publication generation, cycle generation).
  std::pair<std::uint64_t, std::uint64_t> installed_{0U, 0U};
  std::uint64_t next_ordinal_{1U};
  /// The faulted sources' ordinals whose loss is not settled.
  std::set<std::uint64_t> open_losses_;
  std::optional<std::string> fence_reference_;
};

}  // namespace manyforge::program_engine
