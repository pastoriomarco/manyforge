// The Manager's Program status and the P1/P2/M1/M2 frames it writes; see
// manager_program_state_internal.hpp.

#include "manager_program_state_internal.hpp"
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/link_error_encode.hpp>
#include <manyforge_link_schema/encoder.hpp>

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <flatbuffers/flatbuffers.h>

#include <algorithm>
#include <map>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace manyforge::headless::detail {
namespace {

namespace codes = core::error_codes;
namespace catalog = link::catalog;
using flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;

[[nodiscard]] bool MotionMarksValid(
    const flatbuffers::Vector<Offset<link::P2MotionMarkEntry>> *marks) {
  if (marks == nullptr) return true;
  return std::all_of(marks->begin(), marks->end(), [](const auto *entry) {
    // OD-652: a last result is joined (no reason, no refusal) or not joined
    // with its reason, after at least one miss.
    const auto *last = entry->value()->last_blend();
    if (last != nullptr &&
        (last->joined() ? last->reason() != nullptr || last->error_reason().has_value() ||
                              last->error() != nullptr
                        : last->reason() == nullptr || last->misses() == 0U))
      return false;
    const auto *blend = entry->value()->blend();
    if (blend == nullptr) return entry->value()->prepared() || last != nullptr;
    switch (blend->status()) {
      case link::P2BlendStatus::ready:
        return blend->reason() == nullptr;
      case link::P2BlendStatus::will_stop_exactly:
        return blend->reason() != nullptr;
    }
    return false;
  });
}

/// p2.fbs P2RuntimeControls.audit `capacity` (generated, C16): a delta
/// appends, the receiver keeps the newest.
constexpr std::size_t kAuditCapacity = catalog::kCapacityP2RuntimeControlsAudit;
constexpr double kMaximumSafeInteger = 9007199254740991.0;

[[nodiscard]] std::string Bytes(const FlatBufferBuilder &fbb) {
  return std::string(reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize());
}

// --- LinkError ---------------------------------------------------------------

/// `error` lean into `fbb` (OD-547 (2)): cut through core::LinkErrorOffset,
/// then written here. A member past its schema capacity (a producer defect)
/// is carried as its code, reason, producer and reference only; the error
/// whole is its writer's record. Cold path.
Offset<link::LinkError> EncodeLinkError(FlatBufferBuilder &fbb, const LinkError &error) {
  constexpr std::size_t kBytes = catalog::kLinkErrorMaxWireBytes + link::Encoder::kFinishOverhead;
  link::Encoder lean(kBytes, 64U, false);  // as core::ErrorLeanCanonicalValue
  lean.Begin();
  const auto bytes = lean.Finish(core::LinkErrorOffset(lean, error), nullptr);
  LinkError cut;
  if (!lean.failed() && !bytes.empty()) {
    flatbuffers::GetRoot<link::LinkError>(bytes.data())->UnPackTo(&cut);
  } else {
    cut = error.reason.has_value() ? core::MakeError(error.code, *error.reason)
                                   : core::MakeError(error.code);
    cut.producer = error.producer;
    if (error.reference != nullptr) core::SetReference(cut, *error.reference);
  }
  return link::LinkError::Pack(fbb, &cut);  // already lean
}

Offset<link::Hello> EncodeHello(FlatBufferBuilder &fbb, const std::string_view application_start_id,
                                const std::uint32_t schema_version) {
  const auto start = fbb.CreateString(application_start_id);
  link::HelloBuilder hello(fbb);
  hello.add_role(link::Role::manager);
  hello.add_application_start_id(start);
  hello.add_schema_version(schema_version);
  return hello.Finish();
}

Offset<link::ErrorFrame> EncodeErrorFrame(FlatBufferBuilder &fbb, const LinkError &error) {
  return link::CreateErrorFrame(fbb, EncodeLinkError(fbb, error));
}

/// `P1Reply{reply}` around `frame`.
[[nodiscard]] std::string FinishReply(FlatBufferBuilder &fbb, const Offset<link::P1ReplyFrame> frame) {
  fbb.Finish(link::CreateP1Reply(fbb, link::P1ReplyMessage::reply, frame.Union()),
             link::P1ReplyIdentifier());
  return Bytes(fbb);
}

/// A table of a verified message whose bytes were pushed at the builder's
/// end: its offset in the new buffer (`end`: the builder's size right after
/// the push).
template <class T>
[[nodiscard]] Offset<T> Embedded(const flatbuffers::uoffset_t end, const std::string_view bytes,
                                 const void *table) {
  const auto at = static_cast<const char *>(table) - bytes.data();
  return Offset<T>(end - static_cast<flatbuffers::uoffset_t>(at));
}

/// Pushes `bytes` (a finished FlatBuffer) at the builder's end, at an
/// 8-aligned place (its own alignment kept); returns the builder's size after.
[[nodiscard]] flatbuffers::uoffset_t Embed(FlatBufferBuilder &fbb, const std::string_view bytes) {
  fbb.PreAlign(bytes.size(), 8U);
  fbb.PushBytes(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size());
  return fbb.GetSize();
}

/// A verifier of `bytes` with a root's generated depth and table options.
[[nodiscard]] flatbuffers::Verifier VerifierOf(const std::string_view bytes, const std::uint32_t depth,
                                               const std::uint32_t tables) {
  flatbuffers::Verifier::Options options;
  options.max_depth = depth;
  options.max_tables = tables;
  return flatbuffers::Verifier(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size(),
                               options);
}

// --- The held state ----------------------------------------------------------

/// The 0.4.1 engine's run-number check (SafeInteger: 1 .. 2^53-1).
[[nodiscard]] bool SafeRun(const std::uint64_t value) {
  return value >= 1U && static_cast<double>(value) <= kMaximumSafeInteger;
}

[[nodiscard]] bool Terminal(const link::P2RunStatusT &run) {
  const auto state = run.scalars->state;
  return state == link::P2RunState::stopped || state == link::P2RunState::succeeded ||
         state == link::P2RunState::failed;
}

/// The entry of `id` in a key-sorted map vector, added in its place when
/// absent (entries are kept in node id order, as the engine writes them).
template <class Entry>
Entry &Set(std::vector<std::unique_ptr<Entry>> &entries, const std::string &id) {
  auto at = std::lower_bound(entries.begin(), entries.end(), id,
                             [](const std::unique_ptr<Entry> &entry, const std::string &key) {
                               return entry->node_instance_id < key;
                             });
  if (at == entries.end() || (*at)->node_instance_id != id) {
    at = entries.insert(at, std::make_unique<Entry>());
    (*at)->node_instance_id = id;
  }
  return **at;
}

template <class Entry>
void Erase(std::vector<std::unique_ptr<Entry>> &entries, const std::string &id) {
  std::erase_if(entries, [&id](const std::unique_ptr<Entry> &entry) {
    return entry->node_instance_id == id;
  });
}

[[nodiscard]] core::ProgramCycleStateDTO CycleStateOf(const link::ProgramCycleState state) {
  using S = link::ProgramCycleState;
  using D = core::ProgramCycleStateDTO;
  switch (state) {
    case S::idle_after_reset: return D::kIdleAfterReset;
    case S::starting: return D::kStarting;
    case S::running: return D::kRunning;
    case S::stopping: return D::kStopping;
    case S::terminal_awaiting_reset: return D::kTerminalAwaitingReset;
    case S::intervention_or_recovery: return D::kInterventionOrRecovery;
    case S::resetting: return D::kResetting;
    case S::recovery_required: return D::kRecoveryRequired;
  }
  throw core::TypedError(ProgramError(codes::kProgramRunnerResponseInvalid,
                                      link::ErrorReason::program_cycle_status_state));
}

}  // namespace

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

LinkError ProgramError(const std::string_view code,
                       const std::optional<link::ErrorReason> reason,
                       const std::string_view producer) {
  return detail::ErrorOf(code, reason, producer);
}

/// The refusal of a status read for a run the held state does not show now:
/// `program_run_not_found` with the run's id.
[[nodiscard]] LinkError ProgramRunNotFound(const std::uint64_t run,
                                           const link::ErrorReason reason) {
  link::ErrorDetailsProgramRunT details;
  details.program_run_id = run;
  auto error = core::MakeError(codes::kProgramRunNotFound, reason, std::move(details));
  error.producer = std::string(kRunnerProducer);
  return error;
}

std::string EncodeP1RequestHello(const std::string_view application_start_id) {
  FlatBufferBuilder fbb;
  const auto hello = EncodeHello(fbb, application_start_id, catalog::kP1RequestSchemaVersion);
  fbb.Finish(link::CreateP1Request(fbb, link::P1RequestMessage::hello, hello.Union()),
             link::P1RequestIdentifier());
  return Bytes(fbb);
}

std::string EncodeP1RequestError(const LinkError &error) {
  FlatBufferBuilder fbb;
  const auto frame = EncodeErrorFrame(fbb, error);
  fbb.Finish(link::CreateP1Request(fbb, link::P1RequestMessage::error, frame.Union()),
             link::P1RequestIdentifier());
  return Bytes(fbb);
}

std::string EncodeP1ReplyHello(const std::string_view application_start_id) {
  FlatBufferBuilder fbb;
  const auto hello = EncodeHello(fbb, application_start_id, catalog::kP1ReplySchemaVersion);
  fbb.Finish(link::CreateP1Reply(fbb, link::P1ReplyMessage::hello, hello.Union()),
             link::P1ReplyIdentifier());
  return Bytes(fbb);
}

std::string EncodeP1ReplyError(const LinkError &error) {
  FlatBufferBuilder fbb;
  const auto frame = EncodeErrorFrame(fbb, error);
  fbb.Finish(link::CreateP1Reply(fbb, link::P1ReplyMessage::error, frame.Union()),
             link::P1ReplyIdentifier());
  return Bytes(fbb);
}

std::string EncodeP1Refusal(const LinkError &error, const std::uint64_t status_sequence) {
  FlatBufferBuilder fbb;
  const auto encoded = EncodeLinkError(fbb, error);
  link::P1ReplyFrameBuilder frame(fbb);
  frame.add_status_sequence(status_sequence);
  frame.add_ok(false);
  frame.add_error(encoded);
  return FinishReply(fbb, frame.Finish());
}

std::string EncodeP2Hello(const std::string_view application_start_id) {
  FlatBufferBuilder fbb;
  const auto hello = EncodeHello(fbb, application_start_id, catalog::kP2FrameSchemaVersion);
  fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::hello, hello.Union()),
             link::P2FrameIdentifier());
  return Bytes(fbb);
}

std::string EncodeP2Error(const LinkError &error) {
  FlatBufferBuilder fbb;
  const auto frame = EncodeErrorFrame(fbb, error);
  fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::error, frame.Union()),
             link::P2FrameIdentifier());
  return Bytes(fbb);
}

std::string WithRequestId(const std::string_view m1, const link::P1RequestFrame &request,
                          const std::uint8_t slot, const std::uint64_t generation) {
  FlatBufferBuilder fbb(m1.size() + 128U);
  const auto end = Embed(fbb, m1);
  const auto command = Embedded<void>(end, m1, request.request());
  const auto id = link::CreateP1RequestId(fbb, slot, generation);
  link::P1RequestFrameBuilder frame(fbb);
  frame.add_request_id(id);
  frame.add_request_type(request.request_type());
  frame.add_request(command);
  const auto built = frame.Finish();
  fbb.Finish(link::CreateP1Request(fbb, link::P1RequestMessage::request, built.Union()),
             link::P1RequestIdentifier());
  return Bytes(fbb);
}

std::string WithoutRequestId(const std::string_view p1, const link::P1ReplyFrame &reply) {
  FlatBufferBuilder fbb(p1.size() + 128U);
  const auto end = Embed(fbb, p1);
  link::P1ReplyFrameBuilder frame(fbb);
  frame.add_status_sequence(reply.status_sequence());
  frame.add_ok(reply.ok());
  if (reply.value() != nullptr) {
    frame.add_value_type(reply.value_type());
    frame.add_value(Embedded<void>(end, p1, reply.value()));
  }
  if (reply.error() != nullptr) frame.add_error(Embedded<link::LinkError>(end, p1, reply.error()));
  return FinishReply(fbb, frame.Finish());
}

const link::P1Request *VerifiedP1Request(const std::string_view bytes) {
  flatbuffers::Verifier verifier =
      VerifierOf(bytes, catalog::kP1RequestVerifierMaxDepth, catalog::kP1RequestVerifierMaxTables);
  return link::VerifyP1RequestBuffer(verifier) ? link::GetP1Request(bytes.data()) : nullptr;
}

const link::P1Reply *VerifiedP1Reply(const std::string_view bytes) {
  flatbuffers::Verifier verifier =
      VerifierOf(bytes, catalog::kP1ReplyVerifierMaxDepth, catalog::kP1ReplyVerifierMaxTables);
  return link::VerifyP1ReplyBuffer(verifier) ? link::GetP1Reply(bytes.data()) : nullptr;
}

const link::P2Frame *VerifiedP2Frame(const std::string_view bytes) {
  flatbuffers::Verifier verifier =
      VerifierOf(bytes, catalog::kP2FrameVerifierMaxDepth, catalog::kP2FrameVerifierMaxTables);
  return link::VerifyP2FrameBuffer(verifier) ? link::GetP2Frame(bytes.data()) : nullptr;
}

bool IsStatusRead(const link::P1Command command) noexcept {
  return command == link::P1Command::cycle_status || command == link::P1Command::read_run ||
         command == link::P1Command::read_runtime_controls || command == link::P1Command::runs;
}

// ---------------------------------------------------------------------------
// ProgramStatus
// ---------------------------------------------------------------------------

struct ProgramStatus::State {
  /// The held `program_cycle`; null until the snapshot (and after a loss).
  std::unique_ptr<link::P2ProgramCycleT> cycle;
  /// `LastActiveCycle`.
  std::optional<core::ProgramCycleStatusDTO> last_active_cycle;
  /// The shown run's node ids (P2RunOpened / P2Snapshot), by rank.
  std::vector<std::string> node_ids;
  std::uint64_t sequence{0U};
  std::string application_start_id;
  /// Runs no longer shown, by run number.
  std::map<std::uint64_t, std::unique_ptr<link::P2RunStatusT>> retained;
  std::optional<LinkError> lost;

  /// The shown run's last status is kept (0.4.1 SurfaceState::SetFrame kept
  /// every shown run's newest status); the oldest run numbers go first so
  /// that, with `next_shown` (a run shown next), at most
  /// kMaximumRetainedRunStatuses are known.
  void Retain(const bool next_shown) {
    if (cycle->run != nullptr) {
      const std::uint64_t run = cycle->run->capture->program_run_id;
      retained[run] = std::move(cycle->run);
    }
    while (!retained.empty() &&
           retained.size() + (next_shown ? 1U : 0U) > kMaximumRetainedRunStatuses)
      retained.erase(retained.begin());
  }

  /// After each applied frame: `last_active_cycle` of the held cycle.
  void NoteActiveCycle() {
    const link::P2CycleScalarsT &held = *cycle->cycle;
    const auto cycle_state = CycleStateOf(held.state);
    const bool active = cycle_state == core::ProgramCycleStateDTO::kStarting ||
                        cycle_state == core::ProgramCycleStateDTO::kRunning ||
                        cycle_state == core::ProgramCycleStateDTO::kStopping;
    if (held.claimed_program_run_id.has_value() && held.cycle_claim_generation.has_value() &&
        held.accepted_reset == nullptr) {
      if (active) {
        core::ProgramCycleStatusDTO status;
        status.cycle_generation = held.cycle_generation;
        status.state = cycle_state;
        status.program_run_id = core::ProgramRunNumber(*held.claimed_program_run_id);
        status.cycle_claim_generation =
            core::CellAdmissionClaimGeneration(*held.cycle_claim_generation);
        last_active_cycle = std::move(status);
        return;
      }
      // The same run, ended: its last active cycle stays.
      if (cycle_state != core::ProgramCycleStateDTO::kResetting && last_active_cycle.has_value() &&
          last_active_cycle->program_run_id->value() == *held.claimed_program_run_id &&
          last_active_cycle->cycle_claim_generation->value() == *held.cycle_claim_generation)
        return;
    }
    last_active_cycle.reset();
  }

  /// The five copies of `program_cycle` and the projection's run revision
  /// (CO:2331-2343; the oracle Applier's Copies, test_status_stream.cpp).
  void Copies() {
    auto &shown = *cycle;
    if (shown.run == nullptr || shown.runtime_controls == nullptr) {
      shown.run_revision = flatbuffers::nullopt;
      shown.node_status_revision = flatbuffers::nullopt;
      shown.runtime_control_revision = flatbuffers::nullopt;
      shown.recovery_offer.reset();
      shown.run_end = link::P2RunEndUnion();
      shown.runtime_controls.reset();
      return;
    }
    const auto &scalars = *shown.run->scalars;
    auto &projection = *shown.runtime_controls;
    projection.run_revision = scalars.run_revision;
    shown.run_revision = scalars.run_revision;
    shown.node_status_revision = scalars.node_status_revision;
    shown.run_end = shown.run->outcome->run_end;
    shown.recovery_offer = projection.offers->recovery_offer != nullptr
                               ? std::make_unique<link::P2RecoveryOfferT>(*projection.offers->recovery_offer)
                               : nullptr;
    shown.runtime_control_revision = projection.runtime_controls->runtime_control_revision;
  }

  [[nodiscard]] const std::string *Id(const std::uint32_t rank) const {
    return rank < node_ids.size() ? &node_ids[rank] : nullptr;
  }

  /// P2RunChanges on the shown run (p2.fbs: every section absent when
  /// unchanged; a present one replaces or updates its counterpart).
  [[nodiscard]] bool Changes(const link::P2RunChanges &changes) {
    const auto *motion_marks = changes.motion_marks();
    if (!MotionMarksValid(motion_marks)) return false;
    auto &run = *cycle->run;
    auto &projection = *cycle->runtime_controls;
    auto &controls = *projection.runtime_controls;
    if (const auto *scalars = changes.scalars()) run.scalars.reset(scalars->UnPack());
    if (const auto *outcome = changes.outcome()) run.outcome.reset(outcome->UnPack());
    if (const auto *statuses = changes.node_statuses())
      for (const auto *change : *statuses) {
        const std::string *id = Id(change->node());
        if (id == nullptr) return false;
        Set(run.node_statuses, *id).status = change->status();
        if (const auto *details = change->io_write_details()) {
          auto &value = Set(run.node_io_write_details, *id).value;
          using Detail = std::remove_reference_t<decltype(value)>::value_type;
          value.clear();
          for (const auto detail : *details)
            value.push_back(static_cast<Detail>(detail));
        } else {
          Erase(run.node_io_write_details, *id);
        }
      }
    if (const auto *since = changes.running_since())
      for (const auto *change : *since) {
        const std::string *id = Id(change->node());
        if (id == nullptr) return false;
        Set(run.node_running_since_utc_ns, *id).utc_ns = change->utc_ns();
      }
    if (const auto *removed = changes.running_since_removed())
      for (const auto rank : *removed) {
        const std::string *id = Id(rank);
        if (id == nullptr) return false;
        Erase(run.node_running_since_utc_ns, *id);
      }
    if (const auto *waits = changes.wait_values())
      for (const auto *change : *waits) {
        const std::string *id = Id(change->node());
        if (id == nullptr) return false;
        const std::unique_ptr<link::P2WaitValueChangeT> unpacked(change->UnPack());
        Set(run.node_wait_values, *id).value = std::move(unpacked->value);
      }
    if (const auto *removed = changes.wait_values_removed())
      for (const auto rank : *removed) {
        const std::string *id = Id(rank);
        if (id == nullptr) return false;
        Erase(run.node_wait_values, *id);
      }
    if (const auto *look_ahead = changes.look_ahead()) {
      run.look_ahead.clear();
      for (const auto *entry : *look_ahead) run.look_ahead.emplace_back(entry->UnPack());
    }
    if (motion_marks != nullptr) {
      run.motion_marks.clear();
      run.motion_marks.reserve(motion_marks->size());
      for (const auto *entry : *motion_marks) run.motion_marks.emplace_back(entry->UnPack());
    }
    if (const auto revision = changes.runtime_control_revision(); revision.has_value())
      controls.runtime_control_revision = *revision;
    if (const auto *retries = changes.retry_counts())
      for (const auto *change : *retries) {
        const std::string *id = Id(change->node());
        if (id == nullptr) return false;
        Set(controls.retry_counts, *id).count = change->count();
      }
    if (const auto *appended = changes.audit_appended()) {
      for (const auto *event : *appended) controls.audit.emplace_back(event->UnPack());
      if (controls.audit.size() > kAuditCapacity)
        controls.audit.erase(controls.audit.begin(),
                             controls.audit.begin() +
                                 static_cast<std::ptrdiff_t>(controls.audit.size() - kAuditCapacity));
    }
    if (const auto *offers = changes.offers()) projection.offers.reset(offers->UnPack());
    if (const auto *selections = changes.execution_selections())
      projection.execution_selections.reset(selections->UnPack());
    return true;
  }

  [[nodiscard]] bool Snapshot(const link::P2Snapshot &snapshot) {
    if (cycle != nullptr) return false;  // One snapshot per connection.
    const auto *run = snapshot.program_cycle()->run();
    if (run != nullptr && !MotionMarksValid(run->motion_marks())) return false;
    cycle.reset(snapshot.program_cycle()->UnPack());
    node_ids.clear();
    if (const auto *ids = snapshot.node_ids())
      for (const auto *id : *ids) node_ids.push_back(id->str());
    sequence = snapshot.sequence();
    return true;
  }

  [[nodiscard]] bool Delta(const link::P2Delta &delta) {
    if (cycle == nullptr) return false;
    if (const auto *scalars = delta.cycle()) cycle->cycle.reset(scalars->UnPack());
    switch (delta.run_type()) {
      case link::P2RunChange::NONE:
        break;
      case link::P2RunChange::opened: {
        const auto *opened = delta.run_as_opened();
        if (!MotionMarksValid(opened->run()->motion_marks())) return false;
        Retain(true);
        cycle->run.reset(opened->run()->UnPack());
        cycle->runtime_controls.reset(opened->runtime_controls()->UnPack());
        node_ids.clear();
        for (const auto *id : *opened->node_ids()) node_ids.push_back(id->str());
        break;
      }
      case link::P2RunChange::changed:
        if (cycle->run == nullptr || cycle->runtime_controls == nullptr ||
            !Changes(*delta.run_as_changed()))
          return false;
        break;
      case link::P2RunChange::closed:
        Retain(false);
        cycle->runtime_controls.reset();
        node_ids.clear();
        break;
      default:
        return false;
    }
    Copies();
    sequence = delta.sequence();
    return true;
  }

  [[nodiscard]] const link::P2RunStatusT *Run(const std::uint64_t run) const {
    if (cycle->run != nullptr && cycle->run->capture->program_run_id == run) return cycle->run.get();
    const auto found = retained.find(run);
    return found != retained.end() ? found->second.get() : nullptr;
  }

  // --- The four status reads (0.4.1 engine_surface.cpp:525-649) ---

  [[nodiscard]] std::string Refuse(const LinkError &error) const {
    return EncodeP1Refusal(error, sequence);
  }

  [[nodiscard]] std::string Malformed(const std::string_view name) const {
    return Refuse(core::ProblemError(std::string(name), core::ProblemKind::out_of_range)
                      .AsError<link::ErrorDetailsProgramArtifactT>(
                          codes::kProgramEngineRequestInvalid,
                          link::ErrorReason::request_malformed, kRunnerProducer));
  }

  /// `value` as the reply's answer `arm`; a reply over the P1 reply bound is
  /// refused as Headless's client refused it (program_link.cpp Call).
  [[nodiscard]] std::string Reply(FlatBufferBuilder &fbb, const link::P1Answer arm,
                                  const Offset<void> value) const {
    link::P1ReplyFrameBuilder frame(fbb);
    frame.add_status_sequence(sequence);
    frame.add_ok(true);
    frame.add_value_type(arm);
    frame.add_value(value);
    std::string bytes = FinishReply(fbb, frame.Finish());
    if (bytes.size() > catalog::kP1ReplyAnswerBytes)
      return Refuse(ProgramError(codes::kProgramRunnerResponseOversized));
    return bytes;
  }

  [[nodiscard]] std::string Answer(const link::P1RequestFrame &request) const {
    const std::string name = link::EnumNameP1Command(request.request_type());
    if (lost.has_value()) return Refuse(*lost);
    if (cycle == nullptr)
      return Refuse(ProgramError(codes::kProgramRunnerUnavailable,
                                 link::ErrorReason::no_cycle_published));
    FlatBufferBuilder fbb;
    switch (request.request_type()) {
      case link::P1Command::cycle_status: {
        // runtime.py `cycle_status()`: the complete current frame, as its P1
        // view (p2.fbs P2CycleScalars): without the Manager's own members
        // `accepted_reset` and `claimed_program_run_id`. They are set aside
        // for the pack and put back (KernelCycleStatus reads them), under
        // ProgramStatus's lock.
        link::P2CycleScalarsT &scalars = *cycle->cycle;
        auto accepted_reset = std::move(scalars.accepted_reset);
        const auto claimed_program_run_id = std::exchange(scalars.claimed_program_run_id, {});
        const auto packed = link::P2ProgramCycle::Pack(fbb, cycle.get());
        scalars.accepted_reset = std::move(accepted_reset);
        scalars.claimed_program_run_id = claimed_program_run_id;
        return Reply(fbb, link::P1Answer::program_cycle, packed.Union());
      }
      case link::P1Command::read_runtime_controls: {
        const std::uint64_t run = request.request_as_read_runtime_controls()->program_run_id();
        if (!SafeRun(run)) return Malformed(name);
        if (cycle->runtime_controls == nullptr || cycle->runtime_controls->program_run_id != run)
          return Refuse(ProgramRunNotFound(run, link::ErrorReason::not_current_run));
        return Reply(fbb, link::P1Answer::runtime_controls,
                     link::P2RuntimeControlsProjection::Pack(fbb, cycle->runtime_controls.get()).Union());
      }
      case link::P1Command::read_run: {
        const std::uint64_t run = request.request_as_read_run()->program_run_id();
        if (!SafeRun(run)) return Malformed(name);
        const link::P2RunStatusT *status = Run(run);
        if (status == nullptr)
          return Refuse(ProgramRunNotFound(run, link::ErrorReason::run_unknown));
        return Reply(fbb, link::P1Answer::run_status, link::P2RunStatus::Pack(fbb, status).Union());
      }
      case link::P1Command::runs: {
        const auto *read = request.request_as_runs();
        const bool active_only = read->active_only();
        const std::uint64_t limit = read->limit();
        if (limit < 1U || limit > kMaximumRetainedRunStatuses) return Malformed(name);
        // In run-number order: the kept runs, the shown one in its place.
        std::vector<const link::P2RunStatusT *> ordered;
        ordered.reserve(retained.size() + 1U);
        for (const auto &[id, status] : retained) ordered.push_back(status.get());
        if (cycle->run != nullptr && !retained.contains(cycle->run->capture->program_run_id))
          ordered.insert(std::upper_bound(ordered.begin(), ordered.end(), cycle->run->capture->program_run_id,
                                          [](const std::uint64_t key, const link::P2RunStatusT *status) {
                                            return key < status->capture->program_run_id;
                                          }),
                         cycle->run.get());
        std::vector<Offset<link::P2RunStatus>> runs;
        bool truncated = false;
        for (const link::P2RunStatusT *status : ordered) {
          if (active_only && Terminal(*status)) continue;
          if (runs.size() >= limit) {
            truncated = true;
            break;
          }
          runs.push_back(link::P2RunStatus::Pack(fbb, status));
        }
        const auto listed = fbb.CreateVector(runs);
        const auto start = fbb.CreateString(application_start_id);
        link::P2RunIndexBuilder index(fbb);
        index.add_schema_version(link::P2RunIndexSchema::v4);
        index.add_owner_id(link::P2OwnerId::program_runner);
        index.add_application_start_id(start);
        index.add_active_only(active_only);
        index.add_truncated(truncated);
        index.add_runs(listed);
        return Reply(fbb, link::P1Answer::run_index, index.Finish().Union());
      }
      default:
        throw std::logic_error("not a status read the Manager answers");
    }
  }
};

ProgramStatus::ProgramStatus() : state_(std::make_unique<State>()) {}
ProgramStatus::~ProgramStatus() = default;

void ProgramStatus::Opened(std::string application_start_id) {
  const std::lock_guard lock(mutex_);
  state_->application_start_id = std::move(application_start_id);
}

bool ProgramStatus::Apply(const link::P2Frame &frame) {
  const std::lock_guard lock(mutex_);
  if (state_->lost.has_value()) return false;
  bool applied = false;
  if (const auto *snapshot = frame.message_as_snapshot()) applied = state_->Snapshot(*snapshot);
  else if (const auto *delta = frame.message_as_delta()) applied = state_->Delta(*delta);
  if (applied) state_->NoteActiveCycle();
  return applied;
}

void ProgramStatus::Lose(LinkError error) {
  const std::lock_guard lock(mutex_);
  if (state_->lost.has_value()) return;
  state_->lost = std::move(error);
  state_->cycle.reset();
  state_->node_ids.clear();
  state_->retained.clear();
}

bool ProgramStatus::held() const {
  const std::lock_guard lock(mutex_);
  return state_->cycle != nullptr;
}

std::uint64_t ProgramStatus::sequence() const {
  const std::lock_guard lock(mutex_);
  return state_->sequence;
}

std::optional<LinkError> ProgramStatus::lost() const {
  const std::lock_guard lock(mutex_);
  return state_->lost;
}

std::string ProgramStatus::Snapshot() const {
  const std::lock_guard lock(mutex_);
  const State &state = *state_;
  if (state.cycle == nullptr) return {};
  FlatBufferBuilder fbb;
  const auto cycle = link::P2ProgramCycle::Pack(fbb, state.cycle.get());
  Offset<flatbuffers::Vector<Offset<flatbuffers::String>>> ids;
  if (state.cycle->run != nullptr) ids = fbb.CreateVectorOfStrings(state.node_ids);
  link::P2SnapshotBuilder snapshot(fbb);
  snapshot.add_sequence(state.sequence);
  snapshot.add_schema_version(link::P2ControlStateSchema::v7);
  snapshot.add_program_cycle(cycle);
  if (!ids.IsNull()) snapshot.add_node_ids(ids);
  const auto built = snapshot.Finish();
  fbb.Finish(link::CreateP2Frame(fbb, link::P2Message::snapshot, built.Union()), link::P2FrameIdentifier());
  return Bytes(fbb);
}

std::string ProgramStatus::Answer(const link::P1RequestFrame &request) const {
  const std::lock_guard lock(mutex_);
  return state_->Answer(request);
}

std::optional<core::ProgramCycleStatusDTO> ProgramStatus::KernelCycleStatus() const {
  const std::lock_guard lock(mutex_);
  if (state_->cycle == nullptr) return std::nullopt;
  const link::P2CycleScalarsT &cycle = *state_->cycle->cycle;
  core::ProgramCycleStatusDTO status;
  status.cycle_generation = cycle.cycle_generation;
  status.state = CycleStateOf(cycle.state);
  // The run the cycle has claimed (CycleOwner::KernelCycleStatus: run and
  // claim held), not the announced one.
  if (cycle.claimed_program_run_id.has_value())
    status.program_run_id = core::ProgramRunNumber(*cycle.claimed_program_run_id);
  if (cycle.cycle_claim_generation.has_value())
    status.cycle_claim_generation = core::CellAdmissionClaimGeneration(*cycle.cycle_claim_generation);
  if (!cycle.terminal_or_settlement_reference.empty())
    status.terminal_or_settlement_reference = core::ContentDigest(cycle.terminal_or_settlement_reference);
  if (const auto *reset = cycle.accepted_reset.get()) {
    const auto key = core::ParseRequestKey(reset->request_key);
    if (!key.has_value())
      throw core::TypedError(
          core::ProblemError("accepted_reset.request_key", core::ProblemKind::invalid_identifier)
              .AsError<link::ErrorDetailsValidationProblemT>(
                  codes::kProgramRunnerResponseInvalid,
                  link::ErrorReason::program_cycle_status_state, kRunnerProducer));
    status.accepted_reset = core::AcceptedProgramResetDTO{
        *key, core::ContentDigest(reset->request_payload_digest), reset->reload_initial_scene,
        reset->reset_robot_position,
        reset->reset_claim_generation.has_value()
            ? std::optional<core::CellAdmissionClaimGeneration>(
                  core::CellAdmissionClaimGeneration(*reset->reset_claim_generation))
            : std::nullopt};
  }
  if (!core::ValidateProgramCycleStatus(status).ok())
    throw core::TypedError(core::ProblemError("program_cycle_status", core::ProblemKind::invalid_value)
                               .AsError<link::ErrorDetailsValidationProblemT>(
                                   codes::kProgramRunnerResponseInvalid,
                                   link::ErrorReason::program_cycle_status_state, kRunnerProducer));
  return status;
}

std::optional<std::uint64_t> ProgramStatus::IdleCycleGeneration() const {
  const std::lock_guard lock(mutex_);
  if (state_->cycle == nullptr) return std::nullopt;
  const link::P2CycleScalarsT &cycle = *state_->cycle->cycle;
  if (cycle.state != link::ProgramCycleState::idle_after_reset) return std::nullopt;
  return cycle.cycle_generation;
}

std::optional<core::ProgramCycleStatusDTO> ProgramStatus::LastActiveCycle() const {
  const std::lock_guard lock(mutex_);
  return state_->last_active_cycle;
}

RunReadinessCycle ProgramStatus::RunCycle() const {
  const std::lock_guard lock(mutex_);
  if (state_->cycle == nullptr)
    return RunCycleUnknown{state_->lost.has_value() ? "program_control_source_unavailable"
                                                    : "program_control_state_synchronizing"};
  const link::P2CycleScalarsT &cycle = *state_->cycle->cycle;
  RunCycleFacts facts{link::EnumNameProgramCycleState(cycle.state), false};
  for (const auto &command : cycle.allowed_commands)
    if (command->command_kind == link::P2AllowedCommandKind::program_resume_halt && command->allowed)
      facts.resume_halt_allowed = true;
  return facts;
}

}  // namespace manyforge::headless::detail
