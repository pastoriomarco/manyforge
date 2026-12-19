#include "manyforge_program_engine/cell_value_source.hpp"

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
/// An F6 rule state as the store's `interrupt_state.<rule>` value (its
/// schema name), or none.
[[nodiscard]] std::optional<std::string> StateName(const std::optional<link::RuleState> state) {
  return state.has_value() ? std::optional<std::string>(link::EnumNameRuleState(*state)) : std::nullopt;
}

/// The between-runs store mirrors the register, which already holds every
/// value (runtime.py: `persistent_commit` and `persistent_forget` do
/// nothing); a restored value the store refuses starts from `initial:`.
class RegisterMirror final : public PersistentValues {
 public:
  std::optional<TypedError> CheckStorable(const KeyDeclaration &, const CanonicalValue &) const override {
    return std::nullopt;
  }
  std::optional<TypedError> Commit(const KeyDeclaration &, const CanonicalValue &, const WriteOrigin &) override {
    return std::nullopt;
  }
  std::optional<TypedError> Forget(const KeyDeclaration &, const WriteOrigin &) override { return std::nullopt; }
  std::optional<TypedError> CheckBatch(std::span<const PersistentValueEdit>) const override { return std::nullopt; }
  std::optional<TypedError> CommitBatch(std::span<const PersistentValueEdit>, const WriteOrigin &) override {
    return std::nullopt;
  }
  void Drop(const KeyDeclaration &, std::string_view, const TypedError &) override {}
};

}  // namespace

struct CellValueSource::Source {
  std::uint64_t ordinal{};
  std::string binding_id;
  std::uint64_t publication_generation{};
  std::uint64_t cycle_generation{};
  std::unique_ptr<PersistentValues> mirror;
  /// W0: robot → its command targets with TCPs (`_active_tcp_targets`).
  std::map<std::string, std::vector<std::string>, std::less<>> roles;
  /// Declared before the store: the store (which points to it) goes first.
  std::unique_ptr<ValuePublisher> publisher;
  std::unique_ptr<ValueStore> store;
};

CellValueSource::CellValueSource(OwnerRequests &requests, PersistentRegister &stored,
                                 AppliedValueSource &applied, Context context)
    : requests_(requests), stored_(stored), applied_(applied), context_(std::move(context)) {}

CellValueSource::~CellValueSource() {
  // Shutdown retires the source (runtime.py `shutdown`); the owner forgets
  // this sink's routes.
  if (current_ != nullptr && current_->publisher != nullptr)
    current_->publisher->Retire();
}

const ValuePublisher *CellValueSource::publisher() const noexcept {
  return current_ != nullptr ? current_->publisher.get() : nullptr;
}

const ValueStore *CellValueSource::store() const noexcept {
  return current_ != nullptr ? current_->store.get() : nullptr;
}

void CellValueSource::Line(const core::LogSeverity severity, const std::string_view code, std::string text) {
  if (log_ != nullptr)
    log_->Line(severity, code, std::move(text));
}

// ---------------------------------------------------------------------------
// Follow: the reads, then the identity (`_start_idle_bbkey_publication`).
// ---------------------------------------------------------------------------

void CellValueSource::Follow() {
  // One creation at a time, after the host reads; a follow asked for
  // meanwhile runs once after it (runtime.py: serialized followers).
  if (following_) {
    again_ = true;
    return;
  }
  following_ = true;
  again_ = false;
  read_.reset();
  reads_ = std::make_unique<AppliedReads>(
      requests_, std::nullopt, true,
      [this](std::variant<AppliedReads::Result, TypedError> outcome) { Applied(std::move(outcome)); }, this);
  reads_->Start();
}

void CellValueSource::Applied(std::variant<AppliedReads::Result, TypedError> outcome) {
  // Ended from inside its own answer: released at the turn end.
  if (reads_ != nullptr)
    ended_reads_.push_back(std::move(reads_));
  if (auto *refused = std::get_if<TypedError>(&outcome)) {
    // Expected before the first Load (OD-305): one line.
    const bool expected = refused->code() == codes::kProgramAppliedSelectionNotFound ||
                          refused->code() == codes::kProgramNotSelected;
    Line(expected ? core::LogSeverity::kInfo : core::LogSeverity::kWarning, refused->code(),
         "between-runs value source not established: " + ErrorJson(*refused) +
             "; the next Apply or Reset establishes it");
    EndFollow();
    return;
  }
  read_ = std::move(std::get<AppliedReads::Result>(outcome));
  // `_applied_publication_generation`: the host's own identity.
  static const link::TargetsCommandIn kTargets{};
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{link::ElementIn{}, {link::L1Request::run_targets, &kTargets}};
  auto sent = requests_.Send(0U, request, *this);
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    Line(core::LogSeverity::kWarning, refused->code(),
         "between-runs value source not established: the host's targets cannot be read: " + ErrorJson(*refused));
    read_.reset();
    EndFollow();
    return;
  }
  targets_request_ = std::get<RequestRef>(sent);
}

void CellValueSource::Targets(const LinkFrame *answer) {
  AppliedReads::Result read = std::move(*read_);
  read_.reset();
  const link::LinkError *refusal = answer != nullptr ? answer->refusal() : nullptr;
  if (answer == nullptr || refusal != nullptr) {
    const std::string_view code = refusal != nullptr ? refusal->code()->string_view()
                                                     : LinkConnectionLostCode(LinkId::kExecutionHost);
    Line(core::LogSeverity::kWarning, code, "between-runs value source not established: the host's targets read failed");
    EndFollow();
    return;
  }
  const auto *result = answer->l1_result();
  const link::TargetsReply *targets = result != nullptr ? result->value_as_run_targets() : nullptr;
  if (targets == nullptr) {
    Line(core::LogSeverity::kWarning, codes::kExecutionCommandResponseInvalid, "host status omitted its identity");
    EndFollow();
    return;
  }
  const link::ExecutionIdentity &status = *targets->identity();
  const std::uint64_t generation = status.active_publication_generation();
  if (generation < 1U || generation > 9007199254740991U) {
    Line(core::LogSeverity::kWarning, codes::kExecutionCommandResponseInvalid,
         "host status omitted its Applied publication generation");
    EndFollow();
    return;
  }
  // The host does not publish this Applied occurrence yet (its Apply is
  // still finishing): its notice establishes the source.
  const link::AppliedSelection *selection = read.applied.selection();
  if (selection == nullptr || status.retained_bundle_id()->string_view() != selection->retained_bundle_id()->string_view() ||
      status.graph_revision()->string_view() != selection->graph_revision()->string_view()) {
    Line(core::LogSeverity::kInfo, {}, "between-runs value source waits for the Applied publication");
    EndFollow();
    return;
  }
  AtCatalog(std::move(read), generation, LatestCell());
}

const link::CellValue *CellValueSource::LatestCell() const {
  const CellContext context = context_();
  const KeptFact *cell = context.latest_fact ? context.latest_fact(CellFactKey()) : nullptr;
  return cell != nullptr ? cell->as<link::CellValue>() : nullptr;
}

void CellValueSource::AtCatalog(AppliedReads::Result read, const std::uint64_t publication_generation,
                                const link::CellValue *cell) {
  // OD-650 round 4: the source's keys come from its publication's complete
  // rule catalog (F8). The `cell` fact and the `targets` reply travel
  // independently: an older (or no) catalog is waited for; this follow stays
  // in progress, so one asked meanwhile runs after it. Round 5: the host's
  // link already closed: no catalog comes; one line at the wait's entry.
  if (cell == nullptr || cell->rule_catalog() == nullptr || cell->publication_generation() < publication_generation) {
    if (catalog_lost_) {
      Line(core::LogSeverity::kWarning, LinkConnectionLostCode(LinkId::kExecutionHost),
           "between-runs value source not established: the host's link closed before its rule catalog");
      EndFollow();
      return;
    }
    catalog_wait_ = CatalogWait{std::move(read), publication_generation};
    Line(core::LogSeverity::kInfo, {}, "between-runs value source waits for its publication's rule catalog");
    return;
  }
  // A newer publication (a later Apply, whose notice follows again), or
  // this publication's catalog installed for another Applied identity (its
  // Program binding: the targets reply compared the bundle and graph):
  // superseded (round 5: the whole identity, CatalogNames).
  if (cell->publication_generation() > publication_generation ||
      !CatalogNames(*cell, *read.applied.selection())) {
    Line(core::LogSeverity::kInfo, {}, "between-runs value source of a superseded publication dropped");
    EndFollow();
    return;
  }
  Install(read.applied, publication_generation, *RuleCatalogOf(*cell));
  EndFollow();
}

void CellValueSource::OnCatalog(const link::CellValue &cell) {
  // Still older (or none): the wait goes on, logged once at its entry.
  if (!catalog_wait_.has_value() || cell.rule_catalog() == nullptr ||
      cell.publication_generation() < catalog_wait_->publication_generation)
    return;
  CatalogWait wait = std::move(*catalog_wait_);
  catalog_wait_.reset();
  AtCatalog(std::move(wait.read), wait.publication_generation, &cell);
}

void CellValueSource::CatalogLost() {
  catalog_lost_ = true;
  if (!catalog_wait_.has_value())
    return;
  catalog_wait_.reset();
  Line(core::LogSeverity::kWarning, LinkConnectionLostCode(LinkId::kExecutionHost),
       "between-runs value source not established: the host's link closed before its rule catalog");
  EndFollow();
}

void CellValueSource::EndFollow() {
  following_ = false;
  if (again_)
    Follow();
}

void CellValueSource::Install(const AppliedProgram &applied, const std::uint64_t publication_generation,
                              const AppliedRuleCatalog &catalog) {
  const CellContext context = context_();
  // Between runs only: a run's start retires this source, and its Reset
  // follows again.
  if (context.run_open)
    return;
  const std::string binding = applied.selection()->program_binding_id()->str();
  // An unchanged identity keeps its source before anything else: the host
  // keeps the baseline of this exact scope and refuses it again.
  if (current_ != nullptr && current_->binding_id == binding &&
      current_->publication_generation == publication_generation &&
      current_->cycle_generation == context.cycle_generation)
    return;
  const std::pair<std::uint64_t, std::uint64_t> identity{publication_generation, context.cycle_generation};
  if (identity < installed_) {
    Line(core::LogSeverity::kInfo, {}, "between-runs value source of older host reads dropped");
    return;
  }
  // The Applied Program's values, and the keys its node rules read.
  // The values as a run reads them, node value expressions included: the
  // capture below is bound to them, and a guarded write's expression reads
  // are confirm keys. The host's Run/Reset handoff takes a run's baseline
  // only with this source's keys (io_signal_subsystem.cpp,
  // program_bb_handoff_context_stale).
  auto read = applied_.FromApplied(applied, &CatalogParameterRules::Build());
  if (auto *refused = std::get_if<TypedError>(&read)) {
    Line(core::LogSeverity::kWarning, refused->code(),
         "between-runs value source not established: " + ErrorJson(*refused));
    return;
  }
  AppliedValues values = std::move(std::get<AppliedValues>(read));
  if (values.activation.program == nullptr)
    return;
  // OD-493 (D3): the node rules are the build's own; the Applied Program is
  // compiled against them (the catalog is no longer read from L2).
  const link::ProgramDocument *program = applied.program();
  if (program == nullptr) {
    Line(core::LogSeverity::kWarning, codes::kExecutionCommandResponseInvalid,
         "between-runs value source not established: the Applied Program is missing");
    return;
  }
  // The fixed union, a run's own (PublishedKeys): the host's Run/Reset
  // handoff takes a run's baseline only with this source's keys
  // (io_signal_subsystem.cpp). The same derivation as a run's: the Program's
  // reads (a run capture, not an inspection) with the Deployment's rule keys
  // (WithDeploymentRuleKeys, O2), bound to its values as a run's is (the
  // keys its expressions and computed keys read). The rule keys are its
  // publication's complete catalog's (F8, OD-650 round 4).
  const std::vector<std::string> &rule_keys = catalog.read_keys;
  auto compiled = CompileCapturedProgram(*program, CatalogParameterRules::Build(), rule_keys);
  if (auto *refused = std::get_if<TypedError>(&compiled)) {
    Line(core::LogSeverity::kWarning, refused->code(),
         "between-runs value source not established: " + ErrorJson(*refused));
    return;
  }
  auto &captured = std::get<CapturedProgram>(compiled);
  captured.BindExpressions(*values.activation.program);
  const std::set<std::string, std::less<>> keys = PublishedKeys(captured, rule_keys, *values.activation.program);

  installed_ = identity;
  RetireCurrent();
  // A fresh store: persistent keys from the register, run-only keys their
  // declared `initial` (else null), node_outcome.* `none`.
  auto source = std::make_unique<Source>();
  source->ordinal = next_ordinal_++;
  source->binding_id = binding;
  source->publication_generation = publication_generation;
  source->cycle_generation = context.cycle_generation;
  source->mirror = std::make_unique<RegisterMirror>();
  const KeyValues restored = stored_.Restore(values.activation.project_path, *values.activation.program);
  auto opened = ValueStore::Open(values.activation.program, std::nullopt, source->mirror.get(), restored, nullptr, this);
  if (auto *refused = std::get_if<TypedError>(&opened)) {
    Line(core::LogSeverity::kWarning, refused->code(),
         "between-runs value source not established: " + ErrorJson(*refused));
    Prune();
    return;
  }
  source->store = std::get<std::unique_ptr<ValueStore>>(std::move(opened));
  // The catalog's members, each seeded with its latest kept F6 state: not
  // proven this publication's (F6 carries none), so a rebound rule may show
  // its predecessor's until the host's next row (OD-650 round 5).
  for (const auto &rule : catalog.rule_ids) {
    bool declared = false;
    const std::optional<link::RuleState> state = context.rule_state ? context.rule_state(rule) : std::nullopt;
    static_cast<void>(source->store->WriteInterruptState(rule, StateName(state), declared));
  }
  // W0: the Active TCP values belong to the robots, independent of
  // publication: the store keeps them between runs even with no key to
  // send (runtime.py `_seed_active_tcp_store(None, ...)`), from F7's latest.
  for (const link::ProgramTargetBinding *row : *applied.binding()->target_bindings()) {
    if (row->robot_tcps() == nullptr)
      continue;
    const link::TargetReference *target = row->target();
    const std::string robot = target->component_id()->str();
    const std::string command = target->command_target_id()->str();
    if (robot.empty() || command.empty())
      continue;
    auto &targets = source->roles[robot];
    if (std::find(targets.begin(), targets.end(), command) == targets.end())
      targets.insert(std::upper_bound(targets.begin(), targets.end(), command), command);
  }
  for (const auto &[robot, targets] : source->roles) {
    static_cast<void>(targets);
    const KeptFact *latest = context.latest_fact ? context.latest_fact(ActiveTcpFactKey(robot)) : nullptr;
    if (latest != nullptr)
      WriteActiveTcp(*source, robot, *latest->as<link::ActiveTcpValue>());
  }
  // The I/O devices' anomaly counters the Program declares keys for, from
  // F7's latest (the same as the Active TCP values).
  {
    std::set<std::string, std::less<>> devices;
    for (const auto &[key, declaration] : source->store->program().keys()) {
      static_cast<void>(declaration);
      if (const auto component = IoAnomalyKeyComponent(key))
        devices.insert(std::string(*component));
    }
    for (const auto &device : devices) {
      const KeptFact *latest = context.latest_fact ? context.latest_fact(IoAnomalyFactKey(device)) : nullptr;
      if (latest != nullptr && latest->present() &&
          latest->type() == static_cast<std::uint8_t>(link::SystemValueValue::io_anomaly))
        WriteIoAnomaly(*source, device, *latest->as<link::IoAnomalyValue>());
    }
  }
  current_ = std::move(source);
  // No keys: Active TCP is mirrored, but no source is sent (the catalog
  // is its publication's complete one: no later rule adds a key).
  if (!keys.empty())
    Publish(*current_, keys);
  Prune();
}

void CellValueSource::Publish(Source &source, const std::set<std::string, std::less<>> &keys) {
  PublicationScope scope;
  scope.program_binding_id = source.binding_id;
  scope.active_publication_generation = source.publication_generation;
  scope.cycle_generation = source.cycle_generation;
  source.publisher = std::make_unique<ValuePublisher>(scope, source.ordinal, this);
  if (keys.size() > request_rows_) {
    request_rows_ = keys.size();
    request_.Reserve(request_rows_);
  }
  Line(core::LogSeverity::kInfo, {},
       "between-runs value source: publication " + std::to_string(source.publication_generation) + ", cycle " +
           std::to_string(source.cycle_generation) + ", " + std::to_string(keys.size()) + " keys");
  if (auto refused = source.store->Subscribe(keys, *source.publisher)) {
    Line(core::LogSeverity::kWarning, refused->code(),
         "between-runs value source not established: " + ErrorJson(*refused));
    if (current_.get() == &source)
      RetireCurrent();
  }
}

// ---------------------------------------------------------------------------
// Sources, frames and edits.
// ---------------------------------------------------------------------------

void CellValueSource::Retire() {
  RetireCurrent();
  Prune();
  // A follow waiting for its catalog ends: no source is installed while a
  // run is open (OD-650 round 4).
  if (catalog_wait_.has_value()) {
    catalog_wait_.reset();
    EndFollow();
  }
}

void CellValueSource::RetireCurrent() {
  if (current_ == nullptr)
    return;
  if (current_->publisher != nullptr)
    current_->publisher->Retire();
  retired_.push_back(std::move(current_));
}

CellValueSource::Source *CellValueSource::SourceOf(const ValuePublisher &publisher) const {
  if (current_ != nullptr && current_->publisher != nullptr && current_->publisher.get() == &publisher)
    return current_.get();
  for (const auto &source : retired_)
    if (source->publisher != nullptr && source->publisher.get() == &publisher)
      return source.get();
  return nullptr;
}

void CellValueSource::SendFrame(const ValuePublisher &publisher, PublicationFrame frame) {
  Source *source = SourceOf(publisher);
  if (source == nullptr)
    return;
  // The frame owns its typed rows; its request's views are built now and
  // encoded inside Send (ruling item 10).
  auto sent = requests_.Send(0U, request_.Build(frame), *this);
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    // Not sent: its outcome is unknown, so source loss.
    std::vector<PublicationFrame> next;
    static_cast<void>(source->publisher->OnUnknown(frame, refused->error(), next));
    for (auto &following : next)
      SendFrame(*source->publisher, std::move(following));
    Answered(source, frame.sequence);
    return;
  }
  sent_.emplace(std::get<RequestRef>(sent), Sent{source, std::move(frame)});
}

void CellValueSource::Mirror(std::vector<InputEdit> edits, const WriteOrigin &origin,
                             std::function<void()> done) {
  Source *source = current_.get();
  std::set<std::uint64_t> sequences;
  if (source != nullptr && !edits.empty()) {
    // One store write and one publication update for all edits (OD-494 (4):
    // a Clear is all-or-nothing on the wire).
    auto written = source->store->WriteInputs(std::move(edits), origin);
    if (auto *refused = std::get_if<TypedError>(&written)) {
      // No source to lose: the store only mirrors.
      if (source->publisher != nullptr)
        for (auto &frame : source->publisher->Fail(*refused))
          SendFrame(*source->publisher, std::move(frame));
    } else {
      const auto &sent = std::get<InputWrite>(written).sequences;
      sequences.insert(sent.begin(), sent.end());
    }
  }
  // Only frames still in flight are waited for (a frame refused at its send
  // was answered already).
  std::set<std::uint64_t> waiting;
  for (const auto &[request, sent] : sent_)
    if (sent.source == source && sequences.contains(sent.frame.sequence))
      waiting.insert(sent.frame.sequence);
  if (waiting.empty()) {
    Prune();
    done();
    return;
  }
  edit_waits_.push_back(EditWait{source, std::move(waiting), std::move(done)});
}

void CellValueSource::WriteActiveTcp(Source &source, const std::string_view robot, const link::ActiveTcpValue &value) {
  // The F7 value {entry {target, frame} | null, ...}: a null entry makes the
  // robot's keys unavailable (runtime.py `_write_store_active_tcp`).
  const auto roles = source.roles.find(robot);
  if (roles == source.roles.end())
    return;
  const link::TcpEntryReference *entry = value.entry();
  for (const auto &command : roles->second) {
    bool declared = false;
    static_cast<void>(source.store->WriteActiveTcp(robot, command, entry, declared));
  }
}

void CellValueSource::WriteIoAnomaly(Source &source, const std::string_view component_id,
                                     const link::IoAnomalyValue &value) {
  bool declared = false;
  static_cast<void>(source.store->WriteIoAnomaly(component_id, value.output_overwritten(),
                                                 value.wrong_io_seq_number(), value.output_externally_set(),
                                                 declared));
}

void CellValueSource::OnIoAnomaly(const std::string_view component_id, const link::IoAnomalyValue &value) {
  if (current_ != nullptr)
    WriteIoAnomaly(*current_, component_id, value);
  Prune();
}

void CellValueSource::OnActiveTcp(const std::string_view robot, const link::ActiveTcpValue &value) {
  if (current_ != nullptr)
    WriteActiveTcp(*current_, robot, value);
  Prune();
}

void CellValueSource::SourceReady() {
  if (current_ != nullptr)
    current_->store->SourceReady();
  Prune();
}

void CellValueSource::OnRuleState(const std::string_view rule_id, const std::optional<link::RuleState> state) {
  if (current_ == nullptr)
    return;
  bool declared = false;
  static_cast<void>(current_->store->WriteInterruptState(rule_id, StateName(state), declared));
  Prune();
}

void CellValueSource::Answered(const Source *source, const std::uint64_t sequence) {
  std::vector<std::function<void()>> ready;
  for (auto wait = edit_waits_.begin(); wait != edit_waits_.end();) {
    if (wait->source == source)
      wait->sequences.erase(sequence);
    if (wait->sequences.empty()) {
      ready.push_back(std::move(wait->done));
      wait = edit_waits_.erase(wait);
    } else {
      ++wait;
    }
  }
  for (auto &done : ready)
    done();
}

void CellValueSource::Prune() {
  // A retired source lives while a frame of it, or an edit waiting for one,
  // is still answered.
  std::erase_if(retired_, [this](const std::unique_ptr<Source> &source) {
    for (const auto &[request, sent] : sent_)
      if (sent.source == source.get())
        return false;
    for (const auto &wait : edit_waits_)
      if (wait.source == source.get())
        return false;
    return true;
  });
}

void CellValueSource::ReleaseEnded() { ended_reads_.clear(); }

// ---------------------------------------------------------------------------
// Answers.
// ---------------------------------------------------------------------------

void CellValueSource::OnAnswer(const RequestRef request, const LinkFrame &frame) {
  const link::L1ResultFrame *result = frame.l1_result();
  if (targets_request_.has_value() && *targets_request_ == request) {
    if (!frame.is_result())
      return;  // accepted, facts: the result follows
    targets_request_.reset();
    Targets(&frame);
    return;
  }
  if (const auto found = sent_.find(request); found != sent_.end()) {
    if (result == nullptr)
      return;
    Sent sent = std::move(found->second);
    sent_.erase(found);
    std::vector<PublicationFrame> next;
    const FrameOutcome outcome = sent.source->publisher->OnResult(sent.frame, *result, next);
    for (auto &following : next)
      SendFrame(*sent.source->publisher, std::move(following));
    // Only the current between-runs source proves a hand-off: its ACKed
    // baseline replaced every source created before it.
    if (outcome == FrameOutcome::kAccepted && sent.frame.baseline && sent.source == current_.get()) {
      const std::uint64_t ordinal = sent.source->ordinal;
      Settle([ordinal](const std::uint64_t lost) { return lost < ordinal; });
    }
    Answered(sent.source, sent.frame.sequence);
    Prune();
    return;
  }
  if (reads_ != nullptr)
    reads_->OnAnswer(request, frame);
}

void CellValueSource::OnLinkLost(const RequestRef request, const LinkLost &lost) {
  if (targets_request_.has_value() && *targets_request_ == request) {
    targets_request_.reset();
    Targets(nullptr);
    return;
  }
  if (const auto found = sent_.find(request); found != sent_.end()) {
    Sent sent = std::move(found->second);
    sent_.erase(found);
    const TypedError failure = LinkClosedError(lost);
    std::vector<PublicationFrame> next;
    static_cast<void>(sent.source->publisher->OnUnknown(sent.frame, failure.error(), next));
    for (auto &following : next)
      SendFrame(*sent.source->publisher, std::move(following));
    Answered(sent.source, sent.frame.sequence);
    Prune();
    return;
  }
  if (reads_ != nullptr)
    reads_->OnLinkLost(request, lost);
}

// ---------------------------------------------------------------------------
// Faults and the fence (RP-17c; runtime.py `_new_bbkey_publisher` on_fault).
// ---------------------------------------------------------------------------

void CellValueSource::OnPublicationFault(const ValuePublisher &publisher, const TypedError &fault) {
  // Hand-over only. The fence first: nothing gated by the lost source's
  // last value is admitted while its fate is unknown. The source is dropped
  // locally (no edit lands in a dead store); it already declared its own
  // continuity lost at the host. A fault stops no run: there is none.
  Source *source = SourceOf(publisher);
  if (source == nullptr)
    return;
  Line(core::LogSeverity::kError, fault.code(), "between-runs value source lost: " + ErrorJson(fault));
  if (latch_ != nullptr)
    if (auto reference = latch_->LatchPublicationFault(fault))
      fence_reference_ = std::move(*reference);
  open_losses_.insert(source->ordinal);
  if (source == current_.get())
    retired_.push_back(std::move(current_));
}

void CellValueSource::OnLossSettled(const ValuePublisher &publisher, const bool confirmed) {
  const Source *source = SourceOf(publisher);
  if (source == nullptr)
    return;
  if (confirmed) {
    const std::uint64_t ordinal = source->ordinal;
    Settle([ordinal](const std::uint64_t lost) { return lost == ordinal; });
    return;
  }
  // Unconfirmed: the fence stays, unless the current source's baseline was
  // ACKed (a later ACKed successor settles it).
  if (current_ != nullptr && current_->publisher != nullptr && current_->publisher->baseline_accepted()) {
    const std::uint64_t ordinal = current_->ordinal;
    Settle([ordinal](const std::uint64_t lost) { return lost < ordinal; });
  }
}

void CellValueSource::Settle(const std::function<bool(std::uint64_t)> &settles) {
  const std::size_t before = open_losses_.size();
  std::erase_if(open_losses_, settles);
  if (open_losses_.size() == before)
    return;
  bool released = false;
  if (open_losses_.empty() && fence_reference_.has_value()) {
    released = latch_ != nullptr && latch_->ClearPublicationFault(*fence_reference_);
    fence_reference_.reset();
  }
  Line(core::LogSeverity::kWarning, {},
       "between-runs value source loss settled (" + std::to_string(before - open_losses_.size()) + "); fence " +
           (released ? "released" : "kept"));
}

}  // namespace manyforge::program_engine
