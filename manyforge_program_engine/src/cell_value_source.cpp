#include "manyforge_program_engine/cell_value_source.hpp"

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/node_actions.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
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

[[nodiscard]] std::string Text(const Object &object, const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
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
  void Drop(const KeyDeclaration &, std::string_view, std::string) override {}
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
    const bool expected = refused->code == codes::kProgramAppliedSelectionNotFound ||
                          refused->code == codes::kProgramNotSelected;
    Line(expected ? core::LogSeverity::kInfo : core::LogSeverity::kWarning, refused->code,
         "between-runs value source not established: " + refused->message +
             "; the next Apply or Reset establishes it");
    EndFollow();
    return;
  }
  read_ = std::move(std::get<AppliedReads::Result>(outcome));
  // `_applied_publication_generation`: the host's own identity.
  auto sent = requests_.Send(0U, LinkId::kExecutionHost,
                             OutgoingRequest{{{"kind", CanonicalValue(std::string("run"))}}, "targets", {}, false},
                             *this);
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    Line(core::LogSeverity::kWarning, refused->code,
         "between-runs value source not established: the host's targets cannot be read: " + refused->message);
    read_.reset();
    EndFollow();
    return;
  }
  targets_request_ = std::get<RequestRef>(sent);
}

void CellValueSource::Targets(const ReceiverAnswer *answer) {
  AppliedReads::Result read = std::move(*read_);
  read_.reset();
  const auto *result = answer != nullptr ? std::get_if<el::Result>(answer) : nullptr;
  if (result == nullptr || !result->ok()) {
    const std::string code = result != nullptr ? std::get<el::LinkError>(result->outcome).code
                                               : std::string(LinkConnectionLostCode(LinkId::kExecutionHost));
    Line(core::LogSeverity::kWarning, code,
         "between-runs value source not established: the host's targets read failed");
    EndFollow();
    return;
  }
  const Object &value = std::get<Object>(result->outcome);
  const CanonicalValue *identity = Member(value, "identity");
  if (identity == nullptr || !identity->is_object()) {
    Line(core::LogSeverity::kWarning, codes::kExecutionCommandResponseInvalid, "host status omitted its identity");
    EndFollow();
    return;
  }
  const Object &status = identity->as_object();
  const CanonicalValue *generation = Member(status, "active_publication_generation");
  if (generation == nullptr || !generation->is_number() || generation->as_number() < 1.0 ||
      generation->as_number() > 9007199254740991.0 || std::floor(generation->as_number()) != generation->as_number()) {
    Line(core::LogSeverity::kWarning, codes::kExecutionCommandResponseInvalid,
         "host status omitted its Applied publication generation");
    EndFollow();
    return;
  }
  // The host does not publish this Applied occurrence yet (its Apply is
  // still finishing): its notice establishes the source.
  if (Text(status, "retained_bundle_id") != Text(read.applied, "retained_bundle_id") ||
      Text(status, "graph_revision") != Text(read.applied, "graph_revision")) {
    Line(core::LogSeverity::kInfo, {}, "between-runs value source waits for the Applied publication");
    EndFollow();
    return;
  }
  Install(read.applied, read.node_environment.value_or(Object{}),
          static_cast<std::uint64_t>(generation->as_number()));
  EndFollow();
}

void CellValueSource::EndFollow() {
  following_ = false;
  if (again_)
    Follow();
}

void CellValueSource::Install(const Object &applied, const Object &environment,
                              const std::uint64_t publication_generation) {
  const CellContext context = context_();
  // Between runs only: a run's start retires this source, and its Reset
  // follows again.
  if (context.run_open)
    return;
  const std::string binding = Text(applied, "program_binding_id");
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
  auto read = applied_.FromApplied(applied);
  if (auto *refused = std::get_if<TypedError>(&read)) {
    Line(core::LogSeverity::kWarning, refused->code, "between-runs value source not established: " + refused->message);
    return;
  }
  AppliedValues values = std::move(std::get<AppliedValues>(read));
  if (values.activation.program == nullptr)
    return;
  const CanonicalValue *program = Member(applied, "program");
  const CanonicalValue *catalog = Member(environment, "catalog");
  if (program == nullptr || catalog == nullptr) {
    Line(core::LogSeverity::kWarning, codes::kExecutionCommandResponseInvalid,
         "between-runs value source not established: the Applied Program or its catalog is missing");
    return;
  }
  auto rules = CatalogParameterRules::FromCatalog(*catalog);
  if (auto *refused = std::get_if<TypedError>(&rules)) {
    Line(core::LogSeverity::kWarning, refused->code, "between-runs value source not established: " + refused->message);
    return;
  }
  auto compiled = CompileCapturedProgram(*program, *std::get<std::shared_ptr<const CatalogParameterRules>>(rules));
  if (auto *refused = std::get_if<TypedError>(&compiled)) {
    Line(core::LogSeverity::kWarning, refused->code, "between-runs value source not established: " + refused->message);
    return;
  }
  // The fixed union: the Program's node-rule keys and the Program keys the
  // Deployment's rules read (a rule key the Program does not declare waits
  // at the host, as for a run).
  const CapturedProgram &captured = std::get<CapturedProgram>(compiled);
  std::set<std::string, std::less<>> keys(captured.node_rule_keys.begin(), captured.node_rule_keys.end());
  for (const auto &key : context.rule_keys)
    if (values.activation.program->Find(key) != nullptr)
      keys.insert(key);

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
    Line(core::LogSeverity::kWarning, refused->code, "between-runs value source not established: " + refused->message);
    Prune();
    return;
  }
  source->store = std::get<std::unique_ptr<ValueStore>>(std::move(opened));
  for (const auto &[rule, state] : context.rule_states) {
    bool declared = false;
    static_cast<void>(source->store->WriteInterruptState(rule, state, declared));
  }
  // W0: the Active TCP values belong to the robots, independent of
  // publication: the store keeps them between runs even with no key to
  // send (runtime.py `_seed_active_tcp_store(None, ...)`), from F7's latest.
  if (const CanonicalValue *binding_value = Member(applied, "program_binding");
      binding_value != nullptr && binding_value->is_object())
    if (const CanonicalValue *rows = Member(binding_value->as_object(), "target_bindings");
        rows != nullptr && rows->is_array())
      for (const auto &row : rows->as_array()) {
        if (!row.is_object() || Member(row.as_object(), "robot_tcps") == nullptr)
          continue;
        const CanonicalValue *target = Member(row.as_object(), "target");
        if (target == nullptr || !target->is_object())
          continue;
        const std::string robot = Text(target->as_object(), "component_id");
        const std::string command = Text(target->as_object(), "command_target_id");
        if (robot.empty() || command.empty())
          continue;
        auto &targets = source->roles[robot];
        if (std::find(targets.begin(), targets.end(), command) == targets.end())
          targets.insert(std::upper_bound(targets.begin(), targets.end(), command), command);
      }
  for (const auto &[robot, targets] : source->roles) {
    static_cast<void>(targets);
    const CanonicalValue::Object *latest = context.latest_fact ? context.latest_fact(ActiveTcpFactKey(robot)) : nullptr;
    if (latest != nullptr)
      WriteActiveTcp(*source, robot, *latest);
  }
  if (keys.empty()) {
    // No keys: Active TCP is mirrored, but no source is sent.
    current_ = std::move(source);
    Prune();
    return;
  }
  PublicationScope scope;
  scope.program_binding_id = binding;
  scope.active_publication_generation = publication_generation;
  scope.cycle_generation = context.cycle_generation;
  source->publisher = std::make_unique<ValuePublisher>(scope, source->ordinal, this);
  Source *installed = source.get();
  current_ = std::move(source);
  Line(core::LogSeverity::kInfo, {},
       "between-runs value source: publication " + std::to_string(publication_generation) + ", cycle " +
           std::to_string(context.cycle_generation) + ", " + std::to_string(keys.size()) + " keys");
  if (auto refused = installed->store->Subscribe(keys, *installed->publisher)) {
    Line(core::LogSeverity::kWarning, refused->code, "between-runs value source not established: " + refused->message);
    if (current_.get() == installed)
      RetireCurrent();
  }
  Prune();
}

// ---------------------------------------------------------------------------
// Sources, frames and edits.
// ---------------------------------------------------------------------------

void CellValueSource::Retire() {
  RetireCurrent();
  Prune();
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
  // Today's members (kernel_client.py `publish_program_bbkeys`), as the run
  // owner sends its frames: the frame is the command's `request`.
  OutgoingRequest request = frame.request;
  request.members = {{"request", CanonicalValue(std::move(request.members))}};
  auto sent = requests_.Send(0U, LinkId::kExecutionHost, std::move(request), *this);
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    // Not sent: its outcome is unknown, so source loss.
    std::vector<PublicationFrame> next;
    static_cast<void>(source->publisher->OnUnknown(frame, refused->code, next));
    for (auto &following : next)
      SendFrame(*source->publisher, std::move(following));
    Answered(source, frame.sequence);
    return;
  }
  sent_.emplace(std::get<RequestRef>(sent), Sent{source, std::move(frame)});
}

void CellValueSource::Mirror(const std::vector<MirroredEdit> &edits, const WriteOrigin &origin,
                             std::function<void()> done) {
  Source *source = current_.get();
  std::set<std::uint64_t> sequences;
  if (source != nullptr)
    for (const auto &edit : edits) {
      auto written = edit.value.has_value() ? source->store->WriteInput(edit.key, *edit.value, origin)
                                            : source->store->ResetToInitial(edit.key, origin);
      if (auto *refused = std::get_if<TypedError>(&written)) {
        if (source->publisher == nullptr)
          break;  // no source to lose: the store only mirrors
        for (auto &frame : source->publisher->Fail("between-runs edit of '" + edit.key +
                                                   "' cannot be published: " + refused->message))
          SendFrame(*source->publisher, std::move(frame));
        break;
      }
      const auto &sent = std::get<InputWrite>(written).sequences;
      sequences.insert(sent.begin(), sent.end());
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

void CellValueSource::WriteActiveTcp(Source &source, const std::string_view robot, const Object &value) {
  // The F7 value {entry {target, frame} | null, ...}: a null entry makes the
  // robot's keys unavailable (runtime.py `_write_store_active_tcp`).
  const auto roles = source.roles.find(robot);
  if (roles == source.roles.end())
    return;
  std::optional<CanonicalValue> entry;
  if (const CanonicalValue *given = Member(value, "entry"); given != nullptr && given->is_object())
    entry = *given;
  for (const auto &command : roles->second) {
    bool declared = false;
    static_cast<void>(source.store->WriteActiveTcp(robot, command, entry, declared));
  }
}

void CellValueSource::OnActiveTcp(const std::string_view robot, const Object &value) {
  if (current_ != nullptr)
    WriteActiveTcp(*current_, robot, value);
  Prune();
}

void CellValueSource::SourceReady() {
  if (current_ != nullptr)
    current_->store->SourceReady();
  Prune();
}

void CellValueSource::OnRuleState(const std::string_view rule_id, const std::optional<std::string> &state) {
  if (current_ == nullptr)
    return;
  bool declared = false;
  static_cast<void>(current_->store->WriteInterruptState(rule_id, state, declared));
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

void CellValueSource::OnAnswer(const RequestRef request, const ReceiverAnswer &frame) {
  const auto *result = std::get_if<el::Result>(&frame);
  if (targets_request_.has_value() && *targets_request_ == request) {
    if (result == nullptr)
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
    std::vector<PublicationFrame> next;
    static_cast<void>(sent.source->publisher->OnUnknown(
        sent.frame, lost.closed != nullptr ? std::string_view(lost.closed->code) : LinkConnectionLostCode(lost.link),
        next));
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
  Line(core::LogSeverity::kError, fault.code, "between-runs value source lost: " + fault.message);
  if (latch_ != nullptr)
    if (auto reference = latch_->LatchPublicationFault(fault.message))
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
