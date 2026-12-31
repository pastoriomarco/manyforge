#include "manyforge_program_engine/status_stream.hpp"

#include "link_input.hpp"

// P2's engine side (status_stream.hpp). What each section is read from, and
// how a change is found at a publication point:
// - cycle: the cycle owner's own members (Frame()'s cycle part and
//   KernelCycleStatus), encoded alone and compared by bytes (bounded: 9 rows,
//   17 commands, 8 releases).
// - run scalars: six numbers (the active operations kept by the run
//   owner), compared.
// - outcome: built only when its inputs' key moved (OutcomeKey), then
//   compared by bytes.
// - node statuses: the run owner's kept shown statuses (M2), visited only
//   when `node_status_revision` moved, by rank.
// - running-since: the kept stamps (M2), when the revision or terminality
//   moved; wait values (<= 32), look-ahead (the per-leaf table): built and
//   compared by bytes.
// - selections: built and compared by bytes when the run owner's
//   `selection_revision` moved.
// - runtime controls: revision, retry counts and appended audit events when
//   `runtime_control_revision` moved; offers and questions when
//   `offer_revision` or the set of shown offers moved (M3's set), compared by
//   bytes.
// The offer and question tables are read from the memo's wires (their digest
// stays over today's canonical form, OD-467 (h)).

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/look_ahead.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/run_image.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/wait.hpp"

#include "manyforge_link_schema/link_catalog.generated.hpp"
#include "manyforge_link_schema/p2_encode.generated.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace status_stream_internal {

namespace lk = ::manyforge::link;
namespace codes = ::manyforge::core::error_codes;
using Object = CanonicalValue::Object;
// The input views (link_input.hpp, shared with P1's answers).
using link_input::Arena;
using link_input::Build;
using link_input::CountOf;
using link_input::Find;
using link_input::ObjectOf;
using link_input::TextOr;
namespace cat = lk::catalog;

/// Decision 8 (S2-HANDBACK-W2 item 8), C18: a typed error goes on P2 whole
/// (a LinkError member) or as its details (a command row's, an offer's),
/// copied from the TypedError's verified bytes into the message being
/// encoded (S0c Copy, an `In`'s `built`). The stream encodes each section
/// alone for its comparison and then the message, each a new message of the
/// one encoder: the copies are made again right after each Begin (Recopy).
/// Each set's count is fixed by the run's image and reserved at its opening
/// (cycle, leaves and retained audit rows): Add never grows.
class ErrorCopies {
 public:
  void Reserve(const std::size_t count) { entries_.reserve(count); }
  void Clear() noexcept { entries_.clear(); }
  /// `into` carries `from` whole from the next Recopy on.
  void Add(lk::LinkErrorIn &into, const lk::LinkError &from) {
    into.built = {};
    entries_.push_back(Entry{&into, nullptr, &from});
  }
  /// `into` carries `from`'s details from the next Recopy on.
  void Add(lk::UnionIn<lk::ErrorDetails> &into, const lk::LinkError &from) {
    into.type = from.details_type();
    into.value = nullptr;
    entries_.push_back(Entry{nullptr, &into, &from});
  }
  /// After the encoder's Begin, before anything is encoded.
  void Recopy(lk::Encoder &encoder) {
    for (const Entry &entry : entries_)
      if (entry.error != nullptr)
        entry.error->built = lk::Copy(encoder, *entry.from);
      else
        entry.details->built = lk::CopyErrorDetails(encoder, entry.from->details_type(), entry.from->details());
  }

 private:
  struct Entry {
    lk::LinkErrorIn *error;
    lk::UnionIn<lk::ErrorDetails> *details;
    const lk::LinkError *from;
  };
  std::vector<Entry> entries_;
};

/// `error` whole as a LinkError member (its view in the arena), copied by
/// `copies`.
[[nodiscard]] inline lk::LinkErrorIn *Whole(Build &b, ErrorCopies &copies, const lk::LinkError &error) {
  auto *out = b.arena.Make<lk::LinkErrorIn>(1U);
  copies.Add(*out, error);
  return out;
}

/// Whether a typed error has details to show (today's object was not
/// empty): a details value with at least one member present.
[[nodiscard]] inline bool HasDetails(const TypedError &error) {
  if (error.empty() || error.details_type() == lk::ErrorDetails::NONE)
    return false;
  const auto *table = static_cast<const flatbuffers::Table *>(error.error().details());
  const std::uint8_t *vtable = table->GetVTable();
  const auto size = flatbuffers::ReadScalar<flatbuffers::voffset_t>(vtable);
  for (std::size_t at = 2U * sizeof(flatbuffers::voffset_t); at < size; at += sizeof(flatbuffers::voffset_t))
    if (flatbuffers::ReadScalar<flatbuffers::voffset_t>(vtable + at) != 0U)
      return true;
  return false;
}

/// A failed run's error when neither the owner nor a node gave one
/// (program_tree_failed, arm none): made once, primed at the stream's
/// reservation (StatusStream::Reserve), copied like the others.
[[nodiscard]] inline const TypedError &TreeFailed() {
  static const TypedError error = TypedError::Make(codes::kProgramTreeFailed);
  return error;
}

// The bounds the reservation is sized with (OD-470 (bn) 140), each the
// rule of its one owner here.
inline constexpr std::size_t kVector = lk::Encoder::kVectorOverhead;
inline constexpr std::size_t kString = lk::Encoder::kStringOverhead;
inline constexpr std::size_t kFinish = lk::Encoder::kFinishOverhead;
/// runtime.py `_wait_value`: a wait's text is cut to 256 bytes.
inline constexpr std::size_t kCutBytes = 256U;
/// A typed error copied whole (ErrorCopies) when no run gives the bound
/// (the cycle's own errors before a run opens; a run's opening sizes them,
/// StatusStreamCounts::error_bytes): the LinkError's constant bound (OD-547).
inline constexpr std::size_t kCycleErrorBytes = cat::kLinkErrorMaxWireBytes;
/// RO `node_wait_values`: at most the p2.fbs capacity (generated, C16).
inline constexpr std::size_t kWaitRows = cat::kCapacityP2RunStatusNodeWaitValues;
/// RO's audit keeps the newest events up to the p2.fbs `audit` capacity
/// (generated, C16).
inline constexpr std::size_t kAuditRows = cat::kCapacityP2RuntimeControlsAudit;
/// CO Frame's `allowed_commands`: one row per command kind.
inline constexpr std::size_t kAllowedCommands =
    std::extent_v<std::remove_reference_t<decltype(lk::EnumValuesP2AllowedCommandKind())>>;

/// runtime.py `_wait_value`: text cut to 256 bytes; a character cut in two
/// goes whole.
[[nodiscard]] std::string_view Cut(const std::string_view text) noexcept {
  if (text.size() <= kCutBytes)
    return text;
  std::size_t end = kCutBytes;
  std::size_t lead = end;
  while (lead > 0U && (static_cast<unsigned char>(text[lead - 1U]) & 0xC0U) == 0x80U)
    --lead;
  if (lead > 0U) {
    const auto first = static_cast<unsigned char>(text[lead - 1U]);
    const std::size_t length = first < 0x80U ? 1U : first >= 0xF0U ? 4U : first >= 0xE0U ? 3U : 2U;
    if (lead - 1U + length > end)
      end = lead - 1U;
  }
  return text.substr(0U, end);
}

inline constexpr std::uint32_t kNoRank = std::numeric_limits<std::uint32_t>::max();

/// One execution selection's members fixed for the run (RO
/// ExecutionSelections: its nodes, runtime-scale selector and resources).
struct GroupRow {
  std::string_view id;
  const std::vector<std::string> *nodes{nullptr};
  /// The nodes by id (OD-342's first stopped node).
  std::vector<const std::string *> sorted;
  std::vector<lk::TargetReferenceIn> targets;
  bool has_selector{false};
  lk::RuntimeScaleControlSelectorIn selector{};
  std::optional<lk::P2RuntimeScaleUnavailableReason> scale_reason;
  std::vector<std::string_view> resource_views;
};

/// What a run's sections are keyed and built from, made when the run is
/// first shown (sized from the run, OD-470 (l)).
struct RunTables {
  const RunOwner *owner{nullptr};
  RunId run{0U};
  bool attached{false};
  /// The run status's node ids in id order (rank): the leaves merged with
  /// the run image's composites, as StatusObject lists them.
  std::vector<std::string_view> node_ids;
  struct Source {
    bool leaf{true};
    /// The leaf's slot, or the composite's image index.
    std::uint32_t index{0U};
  };
  std::vector<Source> sources;
  std::vector<std::uint32_t> slot_rank;
  /// By slot: a failure hold's groups and captured Stop scope.
  std::vector<std::vector<std::string_view>> hold_groups;
  std::vector<lk::InterventionStopScope> stop_scope;
  std::vector<GroupRow> groups;
  /// Every node of a selection, by id (B `motion_held`).
  std::vector<const std::string *> effectful;
  /// The executing leaves' look-ahead entries: room for every leaf's (the
  /// run owner's per-leaf table, filled at the opening).
  std::vector<const LookAheadEntry *> look_ahead;
  Arena arena{std::size_t{16} * 1024U};
  bool unmapped{false};
  lk::P2RunCaptureIn capture{};
  lk::P2RecoveryFencesIn fences{};
};

/// The outcome key's texts: the reason's code, the failed node and its code,
/// the Halt's kind and label, the Stop's rule.
using OutcomeTexts = std::array<std::string_view, 6>;

/// The outcome's inputs (RO StatusObject: reason, the failure shown, the
/// operation failures, the Halt, the end): the outcome is built again only
/// when one of them moved. The texts are kept back to back in `text`
/// (reserved at the run's opening; `ends`: each one's end).
struct OutcomeKey {
  bool valid{false};
  std::uint8_t state{0U};
  std::uint64_t revision{0U};
  std::uint64_t offer_revision{0U};
  std::size_t failure_rows{0U};
  std::size_t offer_members{0U};
  bool reason{false};
  bool last_failure{false};
  bool cell_fault{false};
  std::vector<char> text;
  std::array<std::size_t, std::tuple_size_v<OutcomeTexts>> ends{};
};

}  // namespace status_stream_internal

namespace si = status_stream_internal;
namespace lk = ::manyforge::link;
namespace cat = ::manyforge::link::catalog;
namespace codes = ::manyforge::core::error_codes;

/// The owners' friend: every read of their state for P2.
class StatusView {
  /// P1's command reply carries the same row (link_input.hpp).
  friend void link_input::RunnerCommandRow(link_input::Build &b, lk::Encoder &encoder, const CycleOwner::Row &row,
                                           lk::P2RunnerCommandRowIn &out);

 public:
  using Build = si::Build;
  using Object = CanonicalValue::Object;

  // --- The cycle (CO Frame, StatusRow, KernelCycleStatus). ---

  [[nodiscard]] static bool Announced(const CycleOwner &c) {
    // K-6 / MR-86: the run number once its claim is held or it is opened.
    return c.run_.has_value() &&
           (c.claim_.present() || (c.state_ != CycleState::kStarting && c.state_ != CycleState::kIdleAfterReset));
  }
  /// The run the frame shows (its status and controls), or null.
  [[nodiscard]] static const RunOwner *Shown(const CycleOwner &c) {
    return c.owner_ != nullptr && Announced(c) ? c.owner_.get() : nullptr;
  }
  [[nodiscard]] static bool CycleRunning(const CycleOwner &c) { return c.state_ == CycleState::kRunning; }

  static void Cycle(Build &b, lk::Encoder &encoder, si::ErrorCopies &copies, const CycleOwner &c,
                    lk::P2CycleScalarsIn &out) {
    out = lk::P2CycleScalarsIn{};
    const bool announced = Announced(c);
    out.cycle_generation = c.generation_;
    out.state = CycleStateOf(c.state_);
    if (announced)
      out.program_run_id = *c.run_;
    out.cycle_claim_generation = c.ClaimGeneration();
    if (c.terminal_reference_.has_value())
      out.terminal_or_settlement_reference = std::string_view(*c.terminal_reference_);
    out.execution_control_revision = c.execution_control_revision_;
    if (c.causal_key_.has_value())
      out.causal_request_key = std::string_view(*c.causal_key_);
    if (c.lifecycle_kind_.has_value())
      out.current_command_kind =
          b.Enum<lk::P2LifecycleCommandKind>(*c.lifecycle_kind_, lk::EnumNamesP2LifecycleCommandKind());
    // runner_commands: the operator commands only (Headless's reconcile
    // after an Apply is never a row).
    auto *commands = b.arena.Make<lk::P2RunnerCommandsIn>(1U);
    std::size_t listed = 0U;
    for (const auto &row : c.ended_)
      listed += Listed(row) ? 1U : 0U;
    auto *ended = b.arena.Make<lk::P2RunnerCommandRowIn>(listed);
    std::size_t at = 0U;
    for (const auto &row : c.ended_)
      if (Listed(row))
        Row(b, encoder, &copies, row, ended[at++]);
    commands->ended = {ended, listed};
    if (c.current_.has_value() && Listed(*c.current_)) {
      auto *row = b.arena.Make<lk::P2RunnerCommandRowIn>(1U);
      Row(b, encoder, &copies, *c.current_, *row);
      commands->in_progress = row;
    }
    out.runner_commands = commands;
    // FailureValue (CO): the error, and the scene preparation failure kept
    // beneath a later one. `failed_phase_` has no member in P2CycleError
    // (schema gap, reported): not carried.
    if (c.failure_.has_value()) {
      auto *failure = b.arena.Make<lk::P2CycleErrorIn>(1U);
      failure->error = si::Whole(b, copies, c.failure_->error());
      if (c.prior_scene_failure_.has_value() && c.failure_->code() != codes::kProgramScenePreparationFailed)
        failure->prior_scene_preparation_failure = si::Whole(b, copies, c.prior_scene_failure_->error());
      out.failure = failure;
    }
    // OD-457: the failure holds operator commands released, newest first.
    auto *releases = b.arena.Make<lk::P2FailureReleaseIn>(c.failure_releases_.size());
    at = 0U;
    for (const auto &release : c.failure_releases_) {
      lk::P2FailureReleaseIn &row = releases[at++];
      row.program_run_id = release.run;
      if (release.node.has_value()) {
        row.node_instance_id = std::string_view(*release.node);
        row.node_attempt_id = release.attempt;
      }
      row.request_key = release.request_key;
    }
    out.failure_releases = {releases, c.failure_releases_.size()};
    if (const std::string_view phase = CycleOwner::PhaseName(c.phase_); !phase.empty())
      out.reset_phase = b.Enum<lk::P2ResetPhase>(phase, lk::EnumNamesP2ResetPhase());
    if (c.state_ == CycleState::kResetting) {
      auto *options = b.arena.Make<lk::P2ResetOptionsIn>(1U);
      options->reload_initial_scene = c.reload_initial_scene_;
      options->reset_robot_position = c.reset_robot_position_;
      options->reset_stored_values = c.reset_stored_values_;
      out.reset_options = options;
    }
    // ResetPositionStatus (CO) from F19.
    static const FactKey kCapability = ResetPositionCapabilityFactKey();
    auto *position = b.arena.Make<lk::P2ResetPositionAvailabilityIn>(1U);
    const KeptFact *kept = c.loop_.LatestFact(kCapability);
    if (const auto *capability = kept != nullptr ? kept->as<lk::ResetPositionCapabilityValue>() : nullptr;
        capability == nullptr) {
      position->available = false;
      position->reason = std::string_view("Position-reset capability is unavailable (not pushed yet)");
    } else {
      position->available = capability->available();
      if (capability->reason() != nullptr)
        position->reason = capability->reason()->string_view();
    }
    out.reset_robot_position = position;
    AllowedCommands(b, c, announced, out);
    // KernelCycleStatus: the accepted Reset's proof and the claimed run.
    if (c.state_ == CycleState::kResetting && !c.reset_request_key_.empty()) {
      auto *accepted = b.arena.Make<lk::AcceptedProgramResetIn>(1U);
      accepted->request_key = c.reset_request_key_;
      accepted->request_payload_digest = c.reset_payload_digest_;
      accepted->reload_initial_scene = c.reload_initial_scene_;
      accepted->reset_robot_position = c.reset_robot_position_;
      if (const lk::CellAdmissionClaim *claim = c.ResetClaim(); claim != nullptr)
        accepted->reset_claim_generation = claim->claim_generation();
      out.accepted_reset = accepted;
    }
    if (c.run_.has_value() && c.claim_.present())
      out.claimed_program_run_id = *c.run_;
  }

  // --- The run's fixed tables (at its first showing). ---

  [[nodiscard]] static bool Attached(const RunOwner &o) { return o.run_ != nullptr; }
  [[nodiscard]] static RunId RunOf(const RunOwner &o) { return o.setup_.program_run_id; }

  static void Open(si::RunTables &t, const RunOwner &o) {
    t.owner = &o;
    t.run = o.setup_.program_run_id;
    t.attached = o.run_ != nullptr;
    t.unmapped = false;
    t.arena.Reset();
    // The node ids as StatusObject lists them: the leaves (by slot, id
    // order) merged with the image's composites (by rank).
    t.node_ids.clear();
    t.sources.clear();
    t.slot_rank.assign(o.ids_.size(), si::kNoRank);
    const RunImage *image = o.run_ != nullptr ? &o.run_->image() : nullptr;
    t.node_ids.reserve(o.ids_.size() + (image != nullptr ? image->size() : 0U));
    std::uint32_t rank = 0U;
    const auto next_composite = [&]() -> NodeIndex {
      while (image != nullptr && rank < image->size() && image->kind(image->by_rank(rank)) == NodeKind::kLeaf)
        ++rank;
      return image != nullptr && rank < image->size() ? image->by_rank(rank) : kNoNode;
    };
    NodeIndex composite = next_composite();
    for (std::uint32_t slot = 0U; slot <= o.ids_.size(); ++slot) {
      while (composite != kNoNode &&
             (slot == o.ids_.size() || image->spec(composite).node_instance_id < *o.ids_[slot])) {
        t.node_ids.push_back(image->spec(composite).node_instance_id);
        t.sources.push_back({false, composite});
        ++rank;
        composite = next_composite();
      }
      if (slot < o.ids_.size()) {
        t.slot_rank[slot] = static_cast<std::uint32_t>(t.node_ids.size());
        t.node_ids.push_back(*o.ids_[slot]);
        t.sources.push_back({true, slot});
      }
    }
    // A failure hold's groups (`node_motion_groups`) and captured Stop scope.
    t.hold_groups.assign(o.ids_.size(), {});
    t.stop_scope.assign(o.ids_.size(), lk::InterventionStopScope::all);
    for (std::uint32_t slot = 0U; slot < o.ids_.size(); ++slot) {
      const std::string &node = *o.ids_[slot];
      if (const auto leaf = o.setup_.leaves.find(node); leaf != o.setup_.leaves.end())
        for (const auto &group : leaf->second.groups)
          if (group != "all")
            t.hold_groups[slot].push_back(group);
      if (t.hold_groups[slot].empty())
        t.hold_groups[slot].push_back("all");
      const Object policy = o.RecoveryPolicyOf(node);
      if (si::TextOr(&policy, "intervention_stop_scope") == "own_groups")
        t.stop_scope[slot] = lk::InterventionStopScope::own_groups;
    }
    OpenSelections(t, o);
    // Every leaf's look-ahead entries made now (they depend on the Program
    // and the leaf only), so the executing leaves' list has room for all.
    std::size_t entries = 0U;
    if (o.setup_.program != nullptr)
      for (std::uint32_t slot = 0U; slot < o.ids_.size(); ++slot)
        entries += o.LookAheadOf(slot).size();
    t.look_ahead.clear();
    t.look_ahead.reserve(entries);
    Build b{t.arena};
    Capture(b, o.setup_.capture, t);
    // Fences (RO Fences): the capture's, 0 when absent.
    const RunOwnerSetup::RecoveryFences &fences = o.setup_.recovery_fences;
    t.fences.program_generation = fences.program_generation;
    t.fences.deployment_generation = fences.deployment_generation;
    t.fences.scene_admission_epoch = fences.scene_admission_epoch;
    t.fences.pose_source_apply_generation = fences.pose_source_apply_generation;
    t.unmapped = t.unmapped || b.unmapped;
  }

  /// OD-470 (bn) 140: the counts of the run Open made the tables of, and the
  /// wire bytes of what is fixed for the run beyond its tables' minimum.
  [[nodiscard]] static StatusStreamCounts CountsOf(const si::RunTables &t, const RunOwner &o) {
    using si::kString;
    using si::kVector;
    StatusStreamCounts c;
    c.nodes = t.node_ids.size();
    c.leaves = o.ids_.size();
    for (const std::string_view id : t.node_ids) {
      c.node_id_bytes += id.size();
      c.longest_node_id = std::max(c.longest_node_id, id.size());
    }
    std::set<std::pair<std::string_view, std::string_view>> targets;
    for (const auto &[node, effects] : o.setup_.effect_targets)
      for (const auto &[component, target] : effects)
        targets.emplace(component, target);
    c.robots = std::max<std::size_t>(targets.size(), 1U);
    c.groups = t.groups.size();
    for (const si::GroupRow &group : t.groups) {
      c.selection_bytes += group.id.size() + group.resource_views.size() * cat::kElementBytesP2SelectionGroupResourceIds;
      for (const std::string_view resource : group.resource_views)
        c.selection_bytes += resource.size();
      if (!group.has_selector)
        continue;
      c.selection_bytes += cat::kMinWireBytesRuntimeScaleControlSelector + group.selector.program_binding_id.size() +
                           kVector + 2U * kString;
      for (const lk::TargetReferenceIn &target : group.targets)
        c.selection_bytes += cat::kElementBytesRuntimeScaleControlSelectorGroupTargets + target.component_id.size() +
                             target.command_target_id.size();
    }
    for (const auto &groups : t.hold_groups)
      for (const std::string_view group : groups)
        c.hold_group_bytes += cat::kElementBytesP2RecoveryHoldMotionGroupIds + group.size();
    if (o.setup_.program != nullptr)
      for (std::uint32_t slot = 0U; slot < o.ids_.size(); ++slot)
        for (const LookAheadEntry &entry : o.LookAheadOf(slot)) {
          ++c.look_ahead_entries;
          c.look_ahead_bytes += entry.component_id.size() + entry.command_target_id.size() + entry.branch.size() +
                                entry.StopNameBytes() + kString + entry.node_kind.size() + kVector +
                                entry.other_timings.size() * cat::kElementBytesP2LookAheadReasonOtherTimings;
        }
    const lk::P2RunCaptureIn &capture = t.capture;
    for (const std::string_view text :
         {capture.applied_record_digest, capture.scenario_id, capture.source_document_digest, capture.program_revision,
          capture.program_binding_id, capture.retained_bundle_id, capture.graph_revision,
          capture.node_environment_digest, capture.node_policy_digest})
      c.capture_bytes += text.size();
    c.capture_bytes += capture.node_policies.size * cat::kElementBytesP2RunCaptureNodePolicies +
                       capture.owner_identities.size * cat::kElementBytesP2RunCaptureOwnerIdentities;
    for (std::size_t i = 0U; i < capture.node_policies.size; ++i)
      c.capture_bytes += capture.node_policies.data[i].instance_id.size();
    for (std::size_t i = 0U; i < capture.owner_identities.size; ++i)
      c.capture_bytes += capture.owner_identities.data[i].application_start_id.size();
    // Every target joint has a resource. Count all roles of a target
    // together, since the planner can command the whole group.
    if (o.setup_.target_bindings != nullptr)
      for (const auto *binding : *o.setup_.target_bindings) {
        std::size_t count = 0U;
        for (const auto *role : *binding->resource_role_bindings())
          count += role->resource_ids()->size();
        c.target_joints = std::max(c.target_joints, count);
      }
    c.error_bytes = o.error_bytes_;
    return c;
  }

  // --- The run's sections. ---

  static void Scalars(const RunOwner &o, lk::P2RunScalarsIn &out) {
    out = lk::P2RunScalarsIn{};
    out.run_revision = o.revision_;
    out.state = RunStateOf(o.state_);
    out.tree_status = o.run_ != nullptr ? lk::P2TreeStatus::running : lk::P2TreeStatus::invalid;
    if (o.tree_end_.has_value())
      out.tree_status = *o.tree_end_ == TreeEnd::kSucceeded ? lk::P2TreeStatus::success
                        : *o.tree_end_ == TreeEnd::kFailed  ? lk::P2TreeStatus::failure
                                                            : lk::P2TreeStatus::invalid;
    out.node_status_revision = o.node_status_revision_;
    // The settlement sample of the run's active operations (RO), kept by the
    // run owner (CountOperation).
    if (o.state_ != RunState::kRunning && o.state_ != RunState::kInterventionRequired)
      out.active_operation_count = std::min<std::uint64_t>(o.active_operations_, 4096U);
    out.values_revision = o.setup_.store != nullptr ? o.setup_.store->revision() : 0U;
  }

  /// F3's latest `program_run_hold` (the status's `halt` and a stopped
  /// run's `run_end` rule); null when none.
  [[nodiscard]] static const lk::ProgramRunHold *RunHold(const RunOwner &o) noexcept {
    const lk::RunScopeValue *scope = o.run_scope_.as<lk::RunScopeValue>();
    return scope != nullptr ? scope->program_run_hold() : nullptr;
  }
  [[nodiscard]] static std::string_view Text(const flatbuffers::String *text) noexcept {
    return text != nullptr ? text->string_view() : std::string_view();
  }
  [[nodiscard]] static std::string_view FrozenKind(const lk::ProgramRunHold *hold) noexcept {
    return hold != nullptr && hold->frozen_kind().has_value() ? lk::EnumNameStopKind(*hold->frozen_kind())
                                                              : std::string_view();
  }
  [[nodiscard]] static si::OutcomeTexts OutcomeTextsOf(const RunOwner &o) {
    const lk::ProgramRunHold *hold = RunHold(o);
    const bool failed = o.last_failure_.has_value();
    return {o.reason_.has_value() ? o.reason_->code() : std::string_view(),
            failed ? std::string_view(o.last_failure_->first) : std::string_view(),
            failed ? o.last_failure_->second.code() : std::string_view(),
            FrozenKind(hold),
            hold != nullptr ? Text(hold->frozen_source_label()) : std::string_view(),
            hold != nullptr ? Text(hold->held_by_rule()) : std::string_view()};
  }
  /// The held operations' failure rows shown (RO `operation_failures`).
  [[nodiscard]] static std::size_t FailureRows(const RunOwner &o) noexcept {
    return static_cast<std::size_t>(std::count_if(o.operation_failures_.begin(), o.operation_failures_.end(),
                                                  [](const OperationFailureRow &row) { return row.present; }));
  }
  [[nodiscard]] static bool SameOutcome(const si::OutcomeKey &k, const RunOwner &o) {
    if (!k.valid || k.state != static_cast<std::uint8_t>(o.state_) || k.revision != o.revision_ ||
        k.offer_revision != o.offer_revision_ || k.failure_rows != FailureRows(o) ||
        k.offer_members != o.offer_members_.size() || k.reason != o.reason_.has_value() ||
        k.last_failure != o.last_failure_.has_value() || k.cell_fault != o.cell_fault_component_.has_value())
      return false;
    const si::OutcomeTexts texts = OutcomeTextsOf(o);
    std::size_t begin = 0U;
    for (std::size_t i = 0U; i < texts.size(); ++i) {
      if (std::string_view(k.text.data() + begin, k.ends[i] - begin) != texts[i])
        return false;
      begin = k.ends[i];
    }
    return true;
  }
  /// The key of the outcome now. Texts past the key's reserved bytes are an
  /// engine defect (OD-470 (bn) 140): thrown, as State::Refuse.
  static void TakeOutcome(si::OutcomeKey &k, const RunOwner &o) {
    k.valid = true;
    k.state = static_cast<std::uint8_t>(o.state_);
    k.revision = o.revision_;
    k.offer_revision = o.offer_revision_;
    k.failure_rows = FailureRows(o);
    k.offer_members = o.offer_members_.size();
    k.reason = o.reason_.has_value();
    k.last_failure = o.last_failure_.has_value();
    k.cell_fault = o.cell_fault_component_.has_value();
    const si::OutcomeTexts texts = OutcomeTextsOf(o);
    k.text.clear();
    for (std::size_t i = 0U; i < texts.size(); ++i) {
      if (texts[i].size() > k.text.capacity() - k.text.size())
        throw std::logic_error("the P2 status could not be encoded: the outcome key passed its reserved bytes");
      k.text.insert(k.text.end(), texts[i].begin(), texts[i].end());
      k.ends[i] = k.text.size();
    }
  }

  /// RO StatusObject's reason, failures, Halt and end.
  [[nodiscard]] static const lk::P2RunOutcomeIn *Outcome(Build &b, si::ErrorCopies &copies, const RunOwner &o) {
    auto *out = b.arena.Make<lk::P2RunOutcomeIn>(1U);
    // operation_failures: each held operation's row, then a failed run's own.
    const bool own_failure = o.state_ == RunState::kFailed && o.last_failure_.has_value() && o.failed_row_.present;
    const std::size_t rows = FailureRows(o) + (own_failure ? 1U : 0U);
    auto *failures = b.arena.Make<lk::P2OperationFailureIn>(rows);
    std::size_t at = 0U;
    for (std::size_t slot = 0U; slot < o.operation_failures_.size(); ++slot)
      if (const OperationFailureRow &row = o.operation_failures_[slot]; row.present)
        FailureRow(b, copies, *o.ids_[slot], row, row.operator_facing_run_revision, failures[at++]);
    if (own_failure)
      FailureRow(b, copies, o.last_failure_->first, o.failed_row_, o.revision_, failures[at++]);
    out->operation_failures = {failures, rows};
    // The run's reason (program_run_owner.py `_set_reason`), OD-520 (4): the
    // typed error whole when there is one, else its code alone (an operator
    // Stop's intervention decided on no cause).
    const TypedError *error = nullptr;
    std::optional<std::string_view> reason_code;
    const lk::P2FailureOriginIn *origin = nullptr;
    std::string_view failed_node;
    if (o.reason_.has_value() && o.state_ != RunState::kSucceeded) {
      error = &*o.reason_;
      auto *runner = b.arena.Make<lk::P2FailureOriginIn>(1U);
      runner->kind = lk::P2FailureOriginKind::program_runner;
      origin = runner;
    } else {
      const std::string *node = nullptr;
      const NodeFailure *failure = nullptr;
      if (o.state_ == RunState::kFailed && o.last_failure_.has_value()) {
        node = &o.last_failure_->first;
        failure = &o.last_failure_->second;
      } else if (o.state_ == RunState::kInterventionRequired) {
        for (const auto &[id, record] : o.nodes_)
          if (record.failure_hold.has_value()) {
            node = &id;
            failure = &*record.failure_hold;
            break;
          }
        // The Stop's cause carries the reason's code (stop_outcome.cpp
        // OperationSnapshotFromFacts): the cause whole, else the code.
        if (failure == nullptr)
          for (const auto &[id, record] : o.nodes_)
            if (record.hold.has_value() && record.offer_id != 0U && record.hold->outcome.reason_code.has_value()) {
              if (!record.hold->outcome.cause.empty())
                error = &record.hold->outcome.cause;
              else
                reason_code = std::string_view(*record.hold->outcome.reason_code);
              break;
            }
      }
      if (failure != nullptr) {
        error = failure;
        origin = NodeOrigin(b, o, *node, *failure);
        failed_node = *node;
      }
    }
    const lk::LinkErrorIn *error_in = error != nullptr ? si::Whole(b, copies, error->error()) : nullptr;
    out->error = error_in;
    out->reason_code = error_in == nullptr ? reason_code : std::nullopt;
    out->origin = origin;
    // F3's Halt cause while halting or halted.
    const lk::ProgramRunHold *hold = RunHold(o);
    if ((o.state_ == RunState::kHalting || o.state_ == RunState::kHalted) && hold != nullptr &&
        hold->frozen_kind().has_value()) {
      auto *halt = b.arena.Make<lk::P2RunHaltIn>(1U);
      halt->kind = *hold->frozen_kind();
      halt->source_label = Text(hold->frozen_source_label());
      out->halt = halt;
    }
    // B `program_run_end`.
    if (o.cell_fault_component_.has_value() && (o.state_ == RunState::kFailed || o.state_ == RunState::kStopped)) {
      auto *details_in = b.arena.Make<lk::P2RunCellFaultDetailsIn>(1U);
      details_in->component_id = *o.cell_fault_component_;
      auto *end = b.arena.Make<lk::P2RunCellFaultIn>(1U);
      end->details = details_in;
      out->run_end = {lk::P2RunEnd::cell_fault, end};
    } else if (o.state_ == RunState::kSucceeded) {
      auto *end = b.arena.Make<lk::P2RunCompletedIn>(1U);
      end->details = b.arena.Make<lk::P2RunCompletedDetailsIn>(1U);
      out->run_end = {lk::P2RunEnd::completed, end};
    } else if (o.state_ == RunState::kFailed) {
      auto *details_in = b.arena.Make<lk::P2RunFailedDetailsIn>(1U);
      details_in->error = error_in != nullptr ? error_in : si::Whole(b, copies, si::TreeFailed().error());
      if (!failed_node.empty())
        details_in->node_instance_id = failed_node;
      auto *end = b.arena.Make<lk::P2RunFailedIn>(1U);
      end->details = details_in;
      out->run_end = {lk::P2RunEnd::failed, end};
    } else if (o.state_ == RunState::kStopped) {
      const std::string_view rule = hold != nullptr ? Text(hold->held_by_rule()) : std::string_view();
      auto *details_in = b.arena.Make<lk::P2RunStoppedDetailsIn>(1U);
      details_in->stopped_by = rule.empty() ? lk::P2RunStoppedBy::operator_ : lk::P2RunStoppedBy::rule;
      if (!rule.empty())
        details_in->rule_id = rule;
      auto *end = b.arena.Make<lk::P2RunStoppedIn>(1U);
      end->details = details_in;
      out->run_end = {lk::P2RunEnd::stopped, end};
    }
    return out;
  }

  [[nodiscard]] static std::uint64_t StatusRevision(const RunOwner &o) { return o.node_status_revision_; }
  [[nodiscard]] static bool Terminal(const RunOwner &o) { return RunStateTerminal(o.state_); }

  /// The shown status (M2's kept value) of the node at `rank`.
  [[nodiscard]] static lk::P2NodeStatus StatusAt(const si::RunTables &t, const RunOwner &o, const std::uint32_t rank) {
    const si::RunTables::Source source = t.sources[rank];
    const RunOwner::Shown shown = source.leaf ? o.shown_[source.index] : o.composite_shown_[source.index];
    switch (shown) {
      case RunOwner::Shown::kRunning:
        return lk::P2NodeStatus::running;
      case RunOwner::Shown::kStopping:
        return lk::P2NodeStatus::stopping;
      case RunOwner::Shown::kHeld:
        return lk::P2NodeStatus::held;
      case RunOwner::Shown::kSuccess:
        return lk::P2NodeStatus::success;
      case RunOwner::Shown::kFailure:
        return lk::P2NodeStatus::failure;
      case RunOwner::Shown::kInterrupted:
        return lk::P2NodeStatus::interrupted;
      case RunOwner::Shown::kUnseen:
      case RunOwner::Shown::kIdle:
        break;
    }
    return lk::P2NodeStatus::idle;
  }
  [[nodiscard]] static std::size_t NodeCount(const si::RunTables &t) { return t.node_ids.size(); }
  [[nodiscard]] static std::uint8_t IoWriteDetailsAt(const si::RunTables &t, const RunOwner &o,
                                                     const std::uint32_t rank) {
    const auto source = t.sources[rank];
    return source.leaf ? o.shown_io_write_details_[source.index] : 0U;
  }
  [[nodiscard]] static std::optional<lk::Seq<lk::IoOutputWriteDetail>> IoWriteDetails(const std::uint8_t bits) {
    const auto details = RunOwner::IoWriteDetails(bits);
    if (details.empty())
      return std::nullopt;
    return lk::Seq<lk::IoOutputWriteDetail>{details.data(), details.size()};
  }
  [[nodiscard]] static std::uint8_t IoWriteDetailsBits(
      const std::optional<lk::Seq<lk::IoOutputWriteDetail>> &details) {
    std::uint8_t bits = 0U;
    if (details.has_value())
      for (std::size_t i = 0U; i < details->size; ++i)
        bits |= RunOwner::IoWriteDetailBit(details->data[i]);
    return bits;
  }
  [[nodiscard]] static std::size_t LeafCount(const RunOwner &o) { return o.ids_.size(); }

  /// `node_running_since_utc_ns` (M2's stamps; none once terminal), by rank.
  [[nodiscard]] static lk::Seq<lk::P2RunningSinceChangeIn> Since(Build &b, const si::RunTables &t, const RunOwner &o) {
    if (RunStateTerminal(o.state_))
      return {};
    std::size_t count = 0U;
    for (const std::int64_t since : o.running_since_)
      count += since != RunOwner::kNotRunning ? 1U : 0U;
    auto *rows = b.arena.Make<lk::P2RunningSinceChangeIn>(count);
    std::size_t at = 0U;
    for (std::uint32_t slot = 0U; slot < o.running_since_.size(); ++slot)
      if (o.running_since_[slot] != RunOwner::kNotRunning) {
        rows[at].node = t.slot_rank[slot];
        rows[at].utc_ns = static_cast<std::uint64_t>(o.running_since_[slot]);
        ++at;
      }
    return {rows, count};
  }

  /// `node_wait_values`: each running wait's last read, at most 32 (RO).
  [[nodiscard]] static lk::Seq<lk::P2WaitValueChangeIn> Waits(Build &b, const si::RunTables &t, const RunOwner &o) {
    // No running leaf: no running-since stamp, so no wait is shown (M2 keeps
    // the count; each candidate's own stamp is checked below).
    if (RunStateTerminal(o.state_) || o.running_shown_ == 0U || o.wait_seen_.empty())
      return {};
    auto *rows = b.arena.Make<lk::P2WaitValueChangeIn>(si::kWaitRows);
    std::size_t count = 0U;
    for (const auto &[node, seen] : o.wait_seen_) {
      const auto found = o.nodes_.find(node);
      if (found == o.nodes_.end() || found->second.attempt != seen.attempt ||
          o.running_since_[found->second.slot] == RunOwner::kNotRunning)
        continue;
      rows[count].node = t.slot_rank[found->second.slot];
      rows[count].value = WaitValue(b, seen);
      if (++count == si::kWaitRows)
        break;
    }
    return {rows, count};
  }

  /// The sparse prepared, armed and last-result marks, in node id order.
  [[nodiscard]] static lk::Seq<lk::P2MotionMarkEntryIn> MotionMarks(Build &b, si::ErrorCopies &copies,
                                                                     const RunOwner &o) {
    if (o.blend_results_.empty() &&
        std::none_of(o.preparations_.begin(), o.preparations_.end(), [](const auto &entry) {
          const auto &prep = entry.second;
          return prep.ready || (prep.arm && prep.arm->status && !prep.committed);
        })) return {};
    auto *marks = b.arena.Make<lk::P2MotionMarkIn>(o.ids_.size());
    auto *rows = b.arena.Make<lk::P2MotionMarkEntryIn>(o.ids_.size());
    const auto find = [&](const std::string_view node) -> lk::P2MotionMarkIn* {
      const auto slot = std::lower_bound(o.ids_.begin(), o.ids_.end(), node,
                                        [](const auto *id, const auto key) { return *id < key; });
      if (slot == o.ids_.end() || **slot != node) return nullptr;
      return &marks[static_cast<std::size_t>(slot - o.ids_.begin())];
    };
    const auto reason = [&](const lk::P2BlendReasonCode code, const std::string_view node) {
      auto *value = b.arena.Make<lk::P2BlendReasonIn>(1U);
      value->code = code;
      if (!node.empty()) value->node_instance_id = node;
      return value;
    };
    for (std::size_t slot = 0U; slot < o.ids_.size(); ++slot) marks[slot].prepared = false;
    for (const auto &[robot, prep] : o.preparations_) {
      if (prep.ready)
        if (auto *mark = find(*prep.candidate)) mark->prepared = true;
      if (prep.arm && prep.arm->status && !prep.committed) {
        const auto &arm = *prep.arm;
        if (auto *mark = find(arm.predecessor.node_instance_id)) {
          auto *blend = b.arena.Make<lk::P2BlendIn>(1U);
          blend->status = *arm.status;
          const bool exact = blend->status == lk::P2BlendStatus::will_stop_exactly;
          if (exact != arm.reason.has_value()) b.unmapped = true;
          if (arm.reason) {
            blend->reason = reason(*arm.reason,
                arm.reason_node ? std::string_view(*arm.reason_node) : std::string_view{});
          }
          mark->blend = blend;
        }
      }
    }
    for (const auto &[node, result] : o.blend_results_)
      if (auto *mark = find(node)) {
        auto *last = b.arena.Make<lk::P2BlendResultIn>(1U);
        last->joined = result.joined;
        if (!result.joined) last->reason = reason(result.code, result.node);
        last->prepared = result.prepared;
        last->misses = result.misses;
        last->error_reason = result.error_reason;
        if (!result.error.empty()) last->error = si::Whole(b, copies, result.error.error());
        mark->last_blend = last;
      }
    std::size_t count = 0U;
    for (std::size_t slot = 0U; slot < o.ids_.size(); ++slot)
      if (marks[slot].prepared || marks[slot].blend || marks[slot].last_blend) {
        rows[count].node_instance_id = *o.ids_[slot];
        rows[count++].value = &marks[slot];
      }
    return {rows, count};
  }

  /// Each executing leaf's look-ahead (its table entry), sorted by robot and
  /// branch.
  [[nodiscard]] static lk::Seq<lk::P2LookAheadEntryIn> LookAhead(Build &b, std::vector<const LookAheadEntry *> &entries,
                                                               const RunOwner &o) {
    entries.clear();
    if (o.setup_.program != nullptr)
      for (const auto slot : o.executing_)
        for (const auto &entry : o.LookAheadOf(slot))
          entries.push_back(&entry.Visible(o.active_writers_));
    SortLookAhead(entries);
    auto *rows = b.arena.Make<lk::P2LookAheadEntryIn>(entries.size());
    for (std::size_t i = 0U; i < entries.size(); ++i) {
      const LookAheadEntry &entry = *entries[i];
      auto *robot = b.arena.Make<lk::TargetReferenceIn>(1U);
      robot->component_id = entry.component_id;
      robot->command_target_id = entry.command_target_id;
      auto *reason = b.arena.Make<lk::P2LookAheadReasonIn>(1U);
      reason->code = b.Enum<lk::P2LookAheadStop>(LookAheadStopName(entry.reason), lk::EnumNamesP2LookAheadStop());
      if (entry.reason == LookAheadStop::kBlockingNode) {
        reason->node_kind = std::string_view(entry.node_kind);
        auto *timings = b.arena.Make<lk::NodeTiming>(entry.other_timings.size());
        for (std::size_t j = 0U; j < entry.other_timings.size(); ++j)
          timings[j] = b.Enum<lk::NodeTiming>(entry.other_timings[j], lk::EnumNamesNodeTiming());
        reason->other_timings = lk::Seq<lk::NodeTiming>{timings, entry.other_timings.size()};
      }
      if (!entry.depends_on.empty())
        reason->depends_on = b.Enum<lk::P2LookAheadDependsOn>(entry.depends_on, lk::EnumNamesP2LookAheadDependsOn());
      rows[i].robot = robot;
      rows[i].branch = entry.branch;
      rows[i].stops_at = entry.stops_at;
      rows[i].reason = reason;
    }
    return {rows, entries.size()};
  }

  [[nodiscard]] static std::uint64_t ControlRevision(const RunOwner &o) { return o.control_revision_; }

  /// Every retry count, by rank.
  [[nodiscard]] static lk::Seq<lk::P2RetryCountChangeIn> Retries(Build &b, const si::RunTables &t, const RunOwner &o) {
    auto *rows = b.arena.Make<lk::P2RetryCountChangeIn>(o.retry_counts_.size());
    std::size_t at = 0U;
    for (const auto &[node, count] : o.retry_counts_) {
      const auto found = o.nodes_.find(node);
      if (found == o.nodes_.end()) {
        b.unmapped = true;
        continue;
      }
      rows[at].node = t.slot_rank[found->second.slot];
      rows[at].count = count;
      ++at;
    }
    return {rows, at};
  }

  /// The audit events after `after` (all: nullopt), oldest first; `last`:
  /// the newest event's revision.
  [[nodiscard]] static lk::Seq<lk::P2AuditEventIn> Audit(Build &b, si::ErrorCopies &copies, const RunOwner &o,
                                                       const std::optional<std::uint64_t> after,
                                                       std::optional<std::uint64_t> &last) {
    std::size_t first = 0U;
    if (after.has_value())
      while (first < o.audit_.size() && o.audit_[first].event_revision <= *after)
        ++first;
    const std::size_t count = o.audit_.size() - first;
    auto *rows = b.arena.Make<lk::P2AuditEventIn>(count);
    for (std::size_t i = 0U; i < count; ++i) {
      const AuditEvent &event = o.audit_[first + i];
      rows[i].event_revision = event.event_revision;
      const auto *error = event.error();
      rows[i].facts = AuditFactsIn(b.arena, event, error != nullptr ? si::Whole(b, copies, *error) : nullptr);
    }
    last = o.audit_.empty() ? after : std::optional<std::uint64_t>(o.audit_.back().event_revision);
    return {rows, count};
  }

  [[nodiscard]] static std::uint64_t OfferRevision(const RunOwner &o) { return o.offer_revision_; }

  /// The shown offers and questions (M3's set), packed: slot << 3 | a
  /// question (4) | a failure (2) | an offer (1). None unless the cycle runs.
  static void OfferEntries(const RunOwner &o, const bool cycle_running, std::vector<std::uint64_t> &out) {
    out.clear();
    if (!cycle_running)
      return;
    for (const auto slot : o.offer_members_) {
      const RunOwner::NodeRecord &record = *o.records_[slot];
      std::uint64_t code = 0U;
      if (record.offer_id != 0U && OfferShown(record))
        code |= 1U | (record.failure_hold.has_value() ? 2U : 0U);
      if (record.question.has_value())
        code |= 4U;
      if (code != 0U)
        out.push_back((static_cast<std::uint64_t>(slot) << 3U) | code);
    }
  }

  /// RO RuntimeControlsObject's offers and questions, from the memo's wires.
  [[nodiscard]] static const lk::P2OffersIn *Offers(Build &b, si::ErrorCopies &copies, const si::RunTables &t,
                                                    const RunOwner &o, const std::vector<std::uint64_t> &entries) {
    auto *out = b.arena.Make<lk::P2OffersIn>(1U);
    std::size_t holds = 0U;
    std::size_t questions = 0U;
    for (const auto entry : entries) {
      holds += (entry & 3U) == 3U ? 1U : 0U;
      questions += (entry & 4U) != 0U ? 1U : 0U;
    }
    auto *hold_rows = b.arena.Make<lk::P2RecoveryHoldIn>(holds);
    auto *question_rows = b.arena.Make<lk::P2OperatorQuestionIn>(questions);
    const lk::P2RecoveryOfferIn *first_failure = nullptr;
    const lk::P2RecoveryOfferIn *first_stop = nullptr;
    std::size_t hold_at = 0U;
    std::size_t question_at = 0U;
    for (const auto entry : entries) {
      const auto slot = static_cast<std::uint32_t>(entry >> 3U);
      const std::string &node = *o.ids_[slot];
      if ((entry & 1U) != 0U) {
        const RunOwner::NodeRecord &record = *o.records_[slot];
        // The typed error the offer's reason names (C18): the held failure,
        // else the Stop's cause (its code is the reason's,
        // stop_outcome.cpp OperationSnapshotFromFacts).
        const TypedError *reason = record.failure_hold.has_value() ? &*record.failure_hold : nullptr;
        if (reason == nullptr && record.hold.has_value() && !record.hold->outcome.cause.empty())
          reason = &record.hold->outcome.cause;
        const lk::P2RecoveryOfferIn *offer = Offer(b, copies, o.offer_memo_.at(node).second, reason);
        if ((entry & 2U) != 0U) {
          first_failure = first_failure != nullptr ? first_failure : offer;
          lk::P2RecoveryHoldIn &hold = hold_rows[hold_at++];
          hold.motion_group_ids = {t.hold_groups[slot].data(), t.hold_groups[slot].size()};
          hold.intervention_stop_scope = t.stop_scope[slot];
          hold.offer = offer;
        } else {
          first_stop = first_stop != nullptr ? first_stop : offer;
        }
      }
      if ((entry & 4U) != 0U)
        Question(b, o.question_memo_.at(node).second, question_rows[question_at++]);
    }
    out->recovery_offer = first_failure != nullptr ? first_failure : first_stop;
    out->recovery_offers = {hold_rows, holds};
    out->operator_questions = {question_rows, questions};
    return out;
  }

  [[nodiscard]] static std::uint64_t SelectionRevision(const RunOwner &o) { return o.selection_revision_; }

  /// RO ExecutionSelections (B `read_selection_controls`).
  [[nodiscard]] static const lk::P2ExecutionSelectionsIn *Selections(Build &b, const si::RunTables &t,
                                                                     const RunOwner &o) {
    const bool eligible = o.state_ == RunState::kRunning || o.state_ == RunState::kInterventionRequired;
    const bool halted = o.state_ == RunState::kHalting || o.state_ == RunState::kHalted;
    // F3's latest scope (its `program_held_nodes` and the Kernel's
    // `selection_release_block_reason`).
    const lk::RunScopeValue *run_scope = o.run_scope_.as<lk::RunScopeValue>();
    const lk::ProgramExecutionScope *fact = run_scope != nullptr ? run_scope->scope() : nullptr;
    const auto block = fact != nullptr ? fact->selection_release_block_reason() : std::nullopt;
    const std::string_view release_block =
        block.has_value() ? std::string_view(lk::EnumNameProgramSelectionReleaseBlockReason(*block)) : std::string_view();
    const auto *pairs = fact != nullptr ? fact->program_held_nodes() : nullptr;
    // F3's Program-node Stop holds: the requester of a held node (the
    // first pair naming it).
    const auto requester = [&](const std::string &node) -> const std::string * {
      if (pairs == nullptr)
        return nullptr;
      for (const auto *pair : *pairs) {
        const std::uint64_t held = pair->node_index();
        const std::uint64_t by = pair->stopped_by_node_index();
        if (held < o.setup_.node_ids.size() && by < o.setup_.node_ids.size() && o.setup_.node_ids[held] == node)
          return &o.setup_.node_ids[by];
      }
      return nullptr;
    };
    using State = RunOwner::SelectionState;
    auto *rows = b.arena.Make<lk::P2SelectionGroupIn>(t.groups.size());
    for (std::size_t i = 0U; i < t.groups.size(); ++i) {
      const si::GroupRow &group = t.groups[i];
      const RunOwner::SelectionRow state_row = o.GroupStateOf(*group.nodes);
      State state = state_row.state;
      std::optional<RunOwner::SelectionReason> reason = state_row.reason;
      if (!eligible && state != State::kFaulted) {
        reason = RunOwner::SelectionReason::kProgramRunNotRunning;
        if (!halted)
          state = State::kUnavailable;
      }
      std::size_t held = 0U;
      std::size_t ordinary = 0U;
      bool all_held = true;
      for (const auto &node : *group.nodes) {
        if (o.ShownHeld(node)) {
          ++held;
          ordinary += o.scope_.ready_nodes.contains(node) ? 0U : 1U;
        } else {
          all_held = false;
        }
      }
      bool release = eligible && !reason.has_value() &&
                     (state == State::kReady || state == State::kHeld || state == State::kMixed);
      lk::P2SelectionGroupIn &row = rows[i];
      if (!release || !release_block.empty()) {
        // The Kernel's block of a release names its own reason.
        const auto code = release ? b.Enum<lk::P2SelectionUnavailableReason>(
                                        release_block, lk::EnumNamesP2SelectionUnavailableReason())
                          : reason.has_value() ? SelectionReasonOf(*reason)
                                               : lk::P2SelectionUnavailableReason::selection_not_releasable;
        release = false;
        row.start_unavailable_reason = code;
        row.resume_unavailable_reason = code;
      }
      // OD-342: `program` when the whole group is held and each stopped node
      // is held by a Program node's own Stop; the first one's requester.
      const std::string *first_stopped = nullptr;
      bool program_held = true;
      for (const std::string *node : group.sorted)
        if (!o.scope_.ready_nodes.contains(*node)) {
          first_stopped = first_stopped != nullptr ? first_stopped : node;
          program_held = program_held && requester(*node) != nullptr;
        }
      if (first_stopped != nullptr && all_held && program_held) {
        row.stopped_by = lk::P2SelectionStoppedBy::program;
        row.stopped_by_node_instance_id = std::string_view(*requester(*first_stopped));
      }
      const bool halt_held = halted && o.state_ != RunState::kHalting && state == State::kHeld;
      const bool counted = !halted && state != State::kStopping && state != State::kFaulted;
      row.group_id = group.id;
      row.node_count = group.nodes->size();
      row.held_node_count = halt_held ? group.nodes->size() : held;
      if (counted)
        row.ordinary_held_node_count = ordinary;
      row.state = SelectionStateOf(state);
      row.stop_allowed = eligible && state != State::kHeld && state != State::kReady;
      row.start_allowed = release;
      row.resume_allowed = release;
      if (group.has_selector)
        row.runtime_scale_selector = &group.selector;
      row.runtime_scale_unavailable_reason = group.scale_reason;
      row.resource_ids = {group.resource_views.data(), group.resource_views.size()};
    }
    auto *out = b.arena.Make<lk::P2ExecutionSelectionsIn>(1U);
    out->hold_revision = o.scope_.hold_revision.value_or(0U);
    out->motion_held = eligible && !t.effectful.empty() &&
                       std::all_of(t.effectful.begin(), t.effectful.end(), [&o](const std::string *node) {
                         return o.scope_.held_nodes.contains(*node) && !o.scope_.stopping_nodes.contains(*node) &&
                                !o.scope_.faulted_nodes.contains(*node);
                       });
    out->groups = {rows, t.groups.size()};
    return out;
  }

 private:
  [[nodiscard]] static lk::ProgramCycleState CycleStateOf(const CycleState state) {
    switch (state) {
      case CycleState::kStarting:
        return lk::ProgramCycleState::starting;
      case CycleState::kRunning:
        return lk::ProgramCycleState::running;
      case CycleState::kResetting:
        return lk::ProgramCycleState::resetting;
      case CycleState::kTerminalAwaitingReset:
        return lk::ProgramCycleState::terminal_awaiting_reset;
      case CycleState::kIdleAfterReset:
        break;
    }
    return lk::ProgramCycleState::idle_after_reset;
  }
  [[nodiscard]] static lk::P2RunState RunStateOf(const RunState state) {
    switch (state) {
      case RunState::kInterventionRequired:
        return lk::P2RunState::intervention_required;
      case RunState::kHalting:
        return lk::P2RunState::halting;
      case RunState::kHalted:
        return lk::P2RunState::halted;
      case RunState::kStopping:
        return lk::P2RunState::stopping;
      case RunState::kStopped:
        return lk::P2RunState::stopped;
      case RunState::kSucceeded:
        return lk::P2RunState::succeeded;
      case RunState::kFailed:
        return lk::P2RunState::failed;
      case RunState::kRunning:
        break;
    }
    return lk::P2RunState::running;
  }
  [[nodiscard]] static lk::P2SelectionGroupState SelectionStateOf(const RunOwner::SelectionState state) {
    using State = RunOwner::SelectionState;
    switch (state) {
      case State::kRunning:
        return lk::P2SelectionGroupState::running;
      case State::kReady:
        return lk::P2SelectionGroupState::ready;
      case State::kMixed:
        return lk::P2SelectionGroupState::mixed;
      case State::kHeld:
        return lk::P2SelectionGroupState::held;
      case State::kStopping:
        return lk::P2SelectionGroupState::stopping;
      case State::kFaulted:
        return lk::P2SelectionGroupState::faulted;
      case State::kUnavailable:
        break;
    }
    return lk::P2SelectionGroupState::unavailable;
  }
  [[nodiscard]] static lk::P2SelectionUnavailableReason SelectionReasonOf(const RunOwner::SelectionReason reason) {
    using Reason = RunOwner::SelectionReason;
    switch (reason) {
      case Reason::kSelectedStopFaultRequiresRecovery:
        return lk::P2SelectionUnavailableReason::selected_stop_fault_requires_recovery;
      case Reason::kSelectedMotionIsStopping:
        return lk::P2SelectionUnavailableReason::selected_motion_is_stopping;
      case Reason::kSelectionNotHeld:
        return lk::P2SelectionUnavailableReason::selection_not_held;
      case Reason::kAssessmentPending:
        return lk::P2SelectionUnavailableReason::assessment_pending;
      case Reason::kProgramRunNotRunning:
        break;
    }
    return lk::P2SelectionUnavailableReason::program_run_not_running;
  }
  [[nodiscard]] static lk::P2CommandDisabledReason CycleReason(const CycleState state) {
    switch (state) {
      case CycleState::kStarting:
        return lk::P2CommandDisabledReason::program_cycle_state_starting;
      case CycleState::kRunning:
        return lk::P2CommandDisabledReason::program_cycle_state_running;
      case CycleState::kResetting:
        return lk::P2CommandDisabledReason::program_cycle_state_resetting;
      case CycleState::kTerminalAwaitingReset:
        return lk::P2CommandDisabledReason::program_cycle_state_terminal_awaiting_reset;
      case CycleState::kIdleAfterReset:
        break;
    }
    return lk::P2CommandDisabledReason::program_cycle_state_idle_after_reset;
  }
  [[nodiscard]] static lk::P2CommandDisabledReason RunReason(const std::optional<RunState> state) {
    if (!state.has_value())
      return lk::P2CommandDisabledReason::program_run_state_unavailable;
    switch (*state) {
      case RunState::kInterventionRequired:
        return lk::P2CommandDisabledReason::program_run_state_intervention_required;
      case RunState::kHalting:
        return lk::P2CommandDisabledReason::program_run_state_halting;
      case RunState::kHalted:
        return lk::P2CommandDisabledReason::program_run_state_halted;
      case RunState::kStopping:
        return lk::P2CommandDisabledReason::program_run_state_stopping;
      case RunState::kStopped:
        return lk::P2CommandDisabledReason::program_run_state_stopped;
      case RunState::kSucceeded:
        return lk::P2CommandDisabledReason::program_run_state_succeeded;
      case RunState::kFailed:
        return lk::P2CommandDisabledReason::program_run_state_failed;
      case RunState::kRunning:
        break;
    }
    return lk::P2CommandDisabledReason::program_run_state_running;
  }

  /// CO Frame's `allowed_commands`: runtime.py `_cycle_status_projection`
  /// allowed_by_state, refined by the run's state (`exact_run_permissions`).
  static void AllowedCommands(Build &b, const CycleOwner &c, const bool announced, lk::P2CycleScalarsIn &out) {
    using Kind = lk::P2AllowedCommandKind;
    const CycleState st = c.state_;
    const bool running = st == CycleState::kRunning;
    const bool scene_failed = c.failure_.has_value() && c.failure_->code() == codes::kProgramScenePreparationFailed;
    const std::optional<RunState> run_state =
        c.owner_ != nullptr && announced ? std::optional<RunState>(c.owner_->state()) : std::nullopt;
    const bool stoppable = run_state == RunState::kRunning || run_state == RunState::kInterventionRequired;
    const bool halted = run_state == RunState::kHalted;
    const bool reset = c.Allowed(lk::P1Command::reset_cycle);
    struct Permission {
      Kind kind;
      bool base;
      std::optional<bool> exact;
    };
    const std::array<Permission, si::kAllowedCommands> permissions{{
        {Kind::execution_recovery, running, std::nullopt},
        {Kind::halt, true, std::nullopt},
        {Kind::operation_reset, st != CycleState::kStarting, std::nullopt},
        {Kind::operation_start, st == CycleState::kIdleAfterReset || running, std::nullopt},
        {Kind::operation_stop, st != CycleState::kResetting, std::nullopt},
        {Kind::program_discard_halt, false, running && halted},
        {Kind::program_manual_handover, running, running && stoppable},
        {Kind::program_manual_result_stage, running, running && run_state == RunState::kRunning},
        {Kind::program_motion_resume, running, running && stoppable},
        {Kind::program_motion_start, running, running && stoppable},
        {Kind::program_motion_stop, st == CycleState::kStarting || running, running && stoppable},
        {Kind::program_reset, reset, reset && (!running || stoppable || halted)},
        {Kind::program_resume_halt, false, running && halted},
        {Kind::program_run, st == CycleState::kIdleAfterReset && !scene_failed, std::nullopt},
        {Kind::program_runtime_blackboard_write, running, running && stoppable},
        {Kind::runtime_scale, true, std::nullopt},
        {Kind::stop_all, true, std::nullopt},
    }};
    auto *target = b.arena.Make<lk::P2CommandTargetIn>(1U);
    target->cycle_generation = c.generation_;
    if (announced)
      target->program_run_id = *c.run_;
    auto *rows = b.arena.Make<lk::P2AllowedCommandIn>(permissions.size());
    for (std::size_t i = 0U; i < permissions.size(); ++i) {
      const Permission &permission = permissions[i];
      const bool ok = permission.exact.value_or(permission.base);
      rows[i].command_kind = permission.kind;
      rows[i].semantic_target = target;
      rows[i].allowed = ok;
      if (!ok)
        rows[i].disabled_reason = permission.exact.has_value() ? RunReason(run_state)
                                  : permission.kind == Kind::program_run && scene_failed
                                      ? lk::P2CommandDisabledReason::program_scene_preparation_failed
                                      : CycleReason(st);
    }
    out.allowed_commands = {rows, permissions.size()};
  }

  [[nodiscard]] static bool Listed(const CycleOwner::Row &row) { return row.kind != "reconcile_persistent_values"; }

  /// cycle_owner.cpp RunnerStep: the runner's closed step token for a row.
  [[nodiscard]] static std::string_view RunnerStep(const std::string_view kind, const std::string_view step) {
    const auto reset_phase = [](const std::string_view name) {
      return name == "stopping" || name == "settling" || name == "restoring_scene" || name == "restoring_position" ||
             name == "releasing";
    };
    if (kind == "start" || kind == "reset")
      return step;
    if (kind == "scene_preparation")
      return step == "admitting" ? step : std::string_view("preparing_scene");
    if (kind == "recovery_action") {
      if (step == "admitting" || step == "recovering" || step == "resuming" || reset_phase(step))
        return step;
      if (step == "checking_motion_attention")
        return "admitting";
      if (step == "applying")
        return "recovering";
      return "resuming";
    }
    if (kind == "runtime_blackboard_write" || kind.starts_with("persistent_value"))
      return "applying";
    return step == "admitting" ? step : std::string_view("applying");
  }

  /// CO StatusRow (`RunnerCommandRowDTO`). A refusal's details are copied
  /// by `copies` (P2's passes), else at once into `encoder`'s begun message
  /// (P1's one pass).
  static void Row(Build &b, lk::Encoder &encoder, si::ErrorCopies *copies, const CycleOwner::Row &row,
                  lk::P2RunnerCommandRowIn &out) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 9> kKinds{{
        {"start_run", "start"},
        {"reset_cycle", "reset"},
        {"prepare_applied_scene", "scene_preparation"},
        {"write_runtime_blackboard", "runtime_blackboard_write"},
        {"stage_manual_result", "manual_result_stage"},
        {"apply_recovery_action", "recovery_action"},
        {"set_persistent_value", "persistent_value_set"},
        {"reset_persistent_value", "persistent_value_reset"},
        {"clear_persistent_values", "persistent_values_clear"},
    }};
    std::string_view kind = row.kind;
    for (const auto &[from, to] : kKinds)
      if (row.kind == from)
        kind = to;
    out.kind = b.Enum<lk::P2RunnerCommandKind>(kind, lk::EnumNamesP2RunnerCommandKind());
    if (!row.request_key.empty())
      out.request_key = std::string_view(row.request_key);
    if (!row.step.empty())
      out.step = b.Enum<lk::P2RunnerCommandStep>(RunnerStep(kind, row.step), lk::EnumNamesP2RunnerCommandStep());
    if (row.accepted_at.has_value())
      out.accepted_at_ns = static_cast<std::int64_t>(*row.accepted_at);
    if (row.finished_at.has_value()) {
      auto *end = b.arena.Make<lk::P2CommandEndIn>(1U);
      end->outcome =
          b.Enum<lk::P2CommandOutcome>(CycleOwner::RowOutcome(row, row.refusal), lk::EnumNamesP2CommandOutcome());
      // The refusal whole (C18, C19); null exactly when succeeded.
      if (row.refusal.has_value())
        end->error = copies != nullptr ? si::Whole(b, *copies, row.refusal->error())
                                       : link_input::ErrorCopy(b, encoder, *row.refusal);
      end->finished_at_ns = static_cast<std::int64_t>(*row.finished_at);
      out.end = end;
    }
  }


  /// RO NodeFailureOrigin: `owner` when an owner refused or failed the
  /// node's request, else `program_node`.
  [[nodiscard]] static const lk::P2FailureOriginIn *NodeOrigin(Build &b, const RunOwner &o, const std::string &node,
                                                               const NodeFailure &failure) {
    const std::string_view producer = failure.producer();
    const bool owner = !producer.empty() && producer != "program_runner" && producer != "program_engine";
    auto *out = b.arena.Make<lk::P2FailureOriginIn>(1U);
    out->kind = owner ? lk::P2FailureOriginKind::owner : lk::P2FailureOriginKind::program_node;
    out->node_instance_id = std::string_view(node);
    if (owner)
      if (const auto leaf = o.setup_.leaves.find(node); leaf != o.setup_.leaves.end() && !leaf->second.owner_api.empty())
        out->owner_api = std::string_view(leaf->second.owner_api);
    return out;
  }

  /// One `operation_failures` row (RO OperationFailureRow over SO FailureFact):
  /// the node's typed row, shown with `run_revision`.
  static void FailureRow(Build &b, si::ErrorCopies &copies, const std::string &node, const OperationFailureRow &row,
                         const std::uint64_t run_revision, lk::P2OperationFailureIn &out) {
    out.node_instance_id = std::string_view(node);
    out.node_attempt_id = row.node_attempt_id;
    auto *reference = b.arena.Make<lk::P2OperationRefIn>(1U);
    reference->operation_id = row.operation_id;
    reference->operation_revision = row.operation_revision;
    out.operation = reference;
    auto *resources = b.arena.Make<std::string_view>(row.resource_ids.size());
    for (std::size_t i = 0U; i < row.resource_ids.size(); ++i)
      resources[i] = row.resource_ids[i];
    out.resource_ids = {resources, row.resource_ids.size()};
    out.failure = si::Whole(b, copies, row.failure.error());
    auto *facts = b.arena.Make<lk::P2TerminalFactIn>(row.terminal_facts.size());
    for (std::size_t i = 0U; i < row.terminal_facts.size(); ++i) {
      facts[i].kind = row.terminal_facts[i].kind;
      facts[i].effect = row.terminal_facts[i].effect;
    }
    out.terminal_facts = {facts, row.terminal_facts.size()};
    out.recovery_class = row.recovery_class;
    out.operator_facing_run_revision = run_revision;
  }

  /// A running wait's read as RO StatusObject shows it: text cut to 256
  /// bytes, a structured value as its canonical JSON text (cut).
  [[nodiscard]] static lk::UnionIn<lk::P2WaitValue> WaitValue(Build &b, const RunOwner::WaitSeen &seen) {
    const WaitObservation &read = seen.observation;
    const auto observed = static_cast<std::uint64_t>(seen.observed_at_utc_ns);
    if (read.kind == WaitObservation::Kind::kKey) {
      auto *value = b.arena.Make<lk::P2KeyWaitValueIn>(1U);
      value->key = si::Cut(read.key);
      if (read.value.has_value())
        value->value = Comparison(b, *read.value);
      value->observed_at_utc_ns = observed;
      return {lk::P2WaitValue::key, value};
    }
    if (read.kind == WaitObservation::Kind::kDataExchange) {
      auto *value = b.arena.Make<lk::P2DataExchangeWaitValueIn>(1U);
      value->component_id = *read.component_id;
      value->operation = read.operation;
      value->observed_at_utc_ns = observed;
      return {lk::P2WaitValue::data_exchange, value};
    }
    auto *value = b.arena.Make<lk::P2GripperWaitValueIn>(1U);
    value->state = read.state;
    if (read.component_id.has_value())
      value->component_id = si::Cut(*read.component_id);
    value->observed_at_utc_ns = observed;
    return {lk::P2WaitValue::gripper, value};
  }
  [[nodiscard]] static lk::UnionIn<lk::P2WaitReadValue> Comparison(Build &b, const CanonicalValue &value) {
    if (value.is_bool()) {
      auto *out = b.arena.Make<lk::BoolValueIn>(1U);
      out->value = value.as_bool();
      return {lk::P2WaitReadValue::bool_value, out};
    }
    if (value.is_number()) {
      const double number = value.as_number();
      if (std::floor(number) == number && number >= -9223372036854775808.0 && number < 9223372036854775808.0) {
        auto *out = b.arena.Make<lk::Int64ValueIn>(1U);
        out->value = static_cast<std::int64_t>(number);
        return {lk::P2WaitReadValue::int64_value, out};
      }
      auto *out = b.arena.Make<lk::Float64ValueIn>(1U);
      out->value = number;
      return {lk::P2WaitReadValue::float64_value, out};
    }
    auto *out = b.arena.Make<lk::P2WaitTextIn>(1U);
    if (value.is_string()) {
      out->value = si::Cut(value.as_string());
    } else if (value.is_array() || value.is_object()) {
      // A structured read shown as its canonical text, cut before it is
      // copied (an allocation: a structured value is shown only by a wait
      // that reads one).
      out->value = b.arena.Copy(si::Cut(content_identity::canonical_json(value)));
    } else {
      b.unmapped = true;  // a null read has no P2WaitReadValue arm
    }
    return {lk::P2WaitReadValue::text_value, out};
  }

  /// RO OfferOf's early returns for a shown offer: an operator Stop's offer
  /// needs its hold, and a released ordinary Stop's stale row is not shown.
  [[nodiscard]] static bool OfferShown(const RunOwner::NodeRecord &record) {
    if (record.failure_hold.has_value())
      return true;
    if (!record.hold.has_value())
      return false;
    // The owner's assessment while the node has an F4 row (its owner
    // result's, else the row's), else the one the Stop was recorded with.
    const lk::RecoveryAssessment *assessment = nullptr;
    if (record.rows.assessment.get() != nullptr)
      assessment = RunOwner::OwnerAssessment(record);
    if (assessment == nullptr)
      assessment = RunOwner::HeldAssessment(record);
    return !(assessment != nullptr && assessment->recovery_class() == lk::RecoveryClass::none &&
             assessment->status() == lk::RecoveryAssessmentStatus::unavailable);
  }

  /// `manyforge.cycle_recovery_offer.v7` from the memo's wire (RO OfferOf);
  /// a failure offer's details are its held failure's own (decision 8: the
  /// TypedError's reason and details, copied by `copies`).
  [[nodiscard]] static const lk::P2RecoveryOfferIn *Offer(Build &b, si::ErrorCopies &copies, const Object &wire,
                                                          const NodeFailure *failure) {
    auto *out = b.arena.Make<lk::P2RecoveryOfferIn>(1U);
    const auto text = [&](const char *name) { return b.Text(si::Find(wire, name)); };
    const auto count = [&](const char *name) { return b.Count(si::Find(wire, name)); };
    if (text("schema_version") != "manyforge.cycle_recovery_offer.v7")
      b.unmapped = true;
    out->schema_version = lk::P2RecoveryOfferSchema::v7;
    out->offer_id = text("offer_id");
    out->offer_revision = count("offer_revision");
    out->generated_at_ns = count("generated_at_ns");
    out->kernel_assessment_revision = count("kernel_assessment_revision");
    out->control_command_epoch = count("control_command_epoch");
    out->operation_id = b.NullableCount(si::Find(wire, "operation_id"));
    out->operation_revision = b.NullableCount(si::Find(wire, "operation_revision"));
    out->program_run_id = count("program_run_id");
    out->program_binding_id = text("program_binding_id");
    out->node_instance_id = text("node_instance_id");
    out->node_attempt_id = count("node_attempt_id");
    out->participants = Participants(b, si::Find(wire, "participants"));
    out->graph_revision = text("graph_revision");
    out->retained_bundle_id = text("retained_bundle_id");
    out->cycle_generation = count("cycle_generation");
    auto *fences = b.arena.Make<lk::P2RecoveryFencesIn>(1U);
    fences->program_generation = count("program_generation");
    fences->deployment_generation = count("deployment_generation");
    fences->scene_admission_epoch = count("scene_admission_epoch");
    fences->pose_source_apply_generation = count("pose_source_apply_generation");
    out->fences = fences;
    out->status = b.Enum<lk::RecoveryAssessmentStatus>(text("status"), lk::EnumNamesRecoveryAssessmentStatus());
    out->recovery_class = b.Enum<lk::RecoveryClass>(text("recovery_class"), lk::EnumNamesRecoveryClass());
    const CanonicalValue *actions = si::Find(wire, "actions");
    if (actions == nullptr || !actions->is_array()) {
      b.unmapped = true;
    } else {
      const auto &items = actions->as_array();
      auto *rows = b.arena.Make<lk::P2RecoveryOfferActionRowIn>(items.size());
      for (std::size_t i = 0U; i < items.size(); ++i) {
        const Object *action = si::ObjectOf(&items[i]);
        rows[i].action_id =
            b.Enum<lk::P2RecoveryOfferAction>(b.Text(si::Find(action, "action_id")), lk::EnumNamesP2RecoveryOfferAction());
        rows[i].requires_confirmation = b.Flag(si::Find(action, "requires_confirmation"));
        rows[i].performs_backend_reset = b.Flag(si::Find(action, "performs_backend_reset"));
        rows[i].enabled = b.Flag(si::Find(action, "enabled"));
        rows[i].disabled_reason_code = b.NullableEnum<lk::P2RecoveryActionDisabledReason>(
            si::Find(action, "disabled_reason_code"), lk::EnumNamesP2RecoveryActionDisabledReason());
      }
      out->actions = {rows, items.size()};
    }
    const Object *manual = si::ObjectOf(si::Find(wire, "manual_result"));
    auto *manual_in = b.arena.Make<lk::P2ManualResultAvailabilityIn>(1U);
    if (manual == nullptr)
      b.unmapped = true;
    manual_in->enabled = b.Flag(si::Find(manual, "enabled"));
    manual_in->disabled_reason_code = b.NullableEnum<lk::P2ManualResultDisabledReason>(
        si::Find(manual, "disabled_reason_code"), lk::EnumNamesP2ManualResultDisabledReason());
    out->manual_result = manual_in;
    out->reason_code = text("reason_code");
    if (failure != nullptr) {
      out->reason = failure->reason();
      if (si::HasDetails(*failure))
        copies.Add(out->details, failure->error());
    }
    if (const Object *origin = si::ObjectOf(si::Find(wire, "origin")); origin != nullptr) {
      auto *origin_in = b.arena.Make<lk::P2FailureOriginIn>(1U);
      origin_in->kind =
          b.Enum<lk::P2FailureOriginKind>(b.Text(si::Find(origin, "kind")), lk::EnumNamesP2FailureOriginKind());
      origin_in->node_instance_id = b.Nullable(si::Find(origin, "node_instance_id"));
      origin_in->owner_api = b.Nullable(si::Find(origin, "owner_api"));
      out->origin = origin_in;
    } else if (const CanonicalValue *value = si::Find(wire, "origin"); value != nullptr && !value->is_null()) {
      b.unmapped = true;
    }
    out->evidence_refs = b.Texts(si::Find(wire, "evidence_refs"));
    out->policy = b.Policy(si::ObjectOf(si::Find(wire, "policy")));
    out->retries_used = count("retries_used");
    return out;
  }
  [[nodiscard]] static lk::Seq<lk::RecoveryParticipantIn> Participants(Build &b, const CanonicalValue *value) {
    if (value == nullptr || !value->is_array()) {
      b.unmapped = true;
      return {};
    }
    const auto &items = value->as_array();
    auto *rows = b.arena.Make<lk::RecoveryParticipantIn>(items.size());
    for (std::size_t i = 0U; i < items.size(); ++i) {
      const Object *row = si::ObjectOf(&items[i]);
      const auto text = [&](const char *name) { return b.Text(si::Find(row, name)); };
      rows[i].active_control_configuration_generation =
          b.Count(si::Find(row, "active_control_configuration_generation"));
      rows[i].active_control_configuration_id = text("active_control_configuration_id");
      rows[i].capability_id = text("capability_id");
      rows[i].capability_provider_binding_id = b.Nullable(si::Find(row, "capability_provider_binding_id"));
      rows[i].command_target_id = text("command_target_id");
      rows[i].controllable_component_id = text("controllable_component_id");
      rows[i].control_binding_id = text("control_binding_id");
      rows[i].control_domain_id = text("control_domain_id");
      rows[i].control_route_id = text("control_route_id");
      const Object *participant = si::ObjectOf(si::Find(row, "operation_participant_id"));
      auto *id = b.arena.Make<lk::OperationParticipantIdIn>(1U);
      if (participant == nullptr)
        b.unmapped = true;
      id->operation_id = b.Count(si::Find(participant, "operation_id"));
      id->ordinal = b.Count(si::Find(participant, "ordinal"));
      rows[i].operation_participant_id = id;
      rows[i].resource_ids = b.Texts(si::Find(row, "resource_ids"));
    }
    return {rows, items.size()};
  }

  /// `manyforge.program_operator_question.v1` from the memo's wire.
  static void Question(Build &b, const Object &wire, lk::P2OperatorQuestionIn &out) {
    if (si::TextOr(&wire, "schema_version") != "manyforge.program_operator_question.v1")
      b.unmapped = true;
    out.schema_version = lk::P2OperatorQuestionSchema::v1;
    out.offer_id = b.Text(si::Find(wire, "offer_id"));
    out.offer_revision = b.Count(si::Find(wire, "offer_revision"));
    out.program_run_id = b.Count(si::Find(wire, "program_run_id"));
    out.node_instance_id = b.Text(si::Find(wire, "node_instance_id"));
    out.node_attempt_id = b.Count(si::Find(wire, "node_attempt_id"));
    out.message = b.Text(si::Find(wire, "message"));
    out.severity =
        b.Enum<lk::P2OperatorQuestionSeverity>(b.Text(si::Find(wire, "severity")), lk::EnumNamesP2OperatorQuestionSeverity());
    const CanonicalValue *options = si::Find(wire, "options");
    if (options == nullptr || !options->is_array()) {
      b.unmapped = true;
    } else {
      const auto &items = options->as_array();
      auto *rows = b.arena.Make<lk::P2OperatorQuestionOptionIn>(items.size());
      for (std::size_t i = 0U; i < items.size(); ++i) {
        const Object *option = si::ObjectOf(&items[i]);
        rows[i].option_id = b.Text(si::Find(option, "option_id"));
        rows[i].label = b.Text(si::Find(option, "label"));
        rows[i].result =
            b.Enum<lk::P2OperatorChoiceResult>(b.Text(si::Find(option, "result")), lk::EnumNamesP2OperatorChoiceResult());
      }
      out.options = {rows, items.size()};
    }
    out.hold_motion_group_ids = b.Texts(si::Find(wire, "hold_motion_group_ids"));
  }

  /// `manyforge.program_run_capture.v3` (RS), fixed per run.
  static void Capture(Build &b, const Object &capture, si::RunTables &t) {
    lk::P2RunCaptureIn &out = t.capture;
    out = lk::P2RunCaptureIn{};
    const auto text = [&](const char *name) { return b.Text(si::Find(capture, name)); };
    if (text("schema_version") != "manyforge.program_run_capture.v3")
      b.unmapped = true;
    out.schema_version = lk::P2RunCaptureSchema::v3;
    out.program_run_id = b.Count(si::Find(capture, "program_run_id"));
    out.applied_record_digest = text("applied_record_digest");
    out.scenario_id = text("scenario_id");
    out.source_document_digest = text("source_document_digest");
    out.program_revision = text("program_revision");
    out.program_binding_id = text("program_binding_id");
    out.retained_bundle_id = text("retained_bundle_id");
    out.graph_revision = text("graph_revision");
    out.node_environment_digest = text("node_environment_digest");
    out.node_policy_digest = text("node_policy_digest");
    const CanonicalValue *policies = si::Find(capture, "node_policies");
    if (policies == nullptr || !policies->is_array()) {
      b.unmapped = true;
    } else {
      const auto &items = policies->as_array();
      auto *rows = b.arena.Make<lk::ProgramNodePolicyIn>(items.size());
      for (std::size_t i = 0U; i < items.size(); ++i) {
        const Object *policy = si::ObjectOf(&items[i]);
        rows[i].instance_id = b.Text(si::Find(policy, "instance_id"));
        rows[i].operator_stop_policy = b.Enum<lk::OperatorStopPolicy>(b.Text(si::Find(policy, "operator_stop_policy")),
                                                                      lk::EnumNamesOperatorStopPolicy());
        rows[i].recovery_policy = b.Policy(si::ObjectOf(si::Find(policy, "recovery_policy")));
      }
      out.node_policies = {rows, items.size()};
    }
    const CanonicalValue *owners = si::Find(capture, "owner_identities");
    if (owners == nullptr || !owners->is_array()) {
      b.unmapped = true;
    } else {
      const auto &items = owners->as_array();
      auto *rows = b.arena.Make<lk::OwnerIdentityIn>(items.size());
      for (std::size_t i = 0U; i < items.size(); ++i) {
        const Object *owner = si::ObjectOf(&items[i]);
        rows[i].application_start_id = b.Text(si::Find(owner, "application_start_id"));
        rows[i].role = b.Enum<lk::OwnerIdentityRole>(b.Text(si::Find(owner, "role")), lk::EnumNamesOwnerIdentityRole());
      }
      out.owner_identities = {rows, items.size()};
    }
  }

  /// The selections' members fixed for the run (RO ExecutionSelections:
  /// the named groups and `all`, in id order; each group's runtime-scale
  /// selector and Kernel resources).
  static void OpenSelections(si::RunTables &t, const RunOwner &o) {
    std::vector<std::pair<std::string_view, const std::vector<std::string> *>> named;
    for (const auto &[group, nodes] : o.setup_.groups)
      named.emplace_back(group, &nodes);
    if (!o.setup_.groups.contains("all"))
      named.emplace_back("all", &o.setup_.node_ids);
    std::sort(named.begin(), named.end(), [](const auto &left, const auto &right) { return left.first < right.first; });
    t.groups.clear();
    t.groups.reserve(named.size());
    const CanonicalValue *binding_id = si::Find(o.setup_.capture, "program_binding_id");
    std::set<std::string_view> effectful;
    for (const auto &[id, nodes] : named) {
      si::GroupRow &row = t.groups.emplace_back();
      row.id = id;
      row.nodes = nodes;
      for (const auto &node : *nodes) {
        row.sorted.push_back(&node);
        effectful.insert(node);
      }
      std::sort(row.sorted.begin(), row.sorted.end(),
                [](const std::string *left, const std::string *right) { return *left < *right; });
      // The runtime-scale selector: the group's captured motion targets,
      // each with one binding.
      std::set<std::pair<std::string_view, std::string_view>> targets;
      if (o.setup_.program != nullptr)
        for (const auto &node : *nodes)
          if (const CapturedNode *captured = o.setup_.program->Node(node);
              captured != nullptr && !captured->robot_component_id.empty())
            targets.emplace(captured->robot_component_id, captured->robot_command_target_id);
      bool unavailable = false;
      if (targets.empty())
        row.scale_reason = lk::P2RuntimeScaleUnavailableReason::selection_has_no_motion_targets;
      for (const auto &[component, target] : targets) {
        std::size_t matches = 0U;
        if (o.setup_.target_bindings != nullptr)
          for (const lk::ProgramTargetBinding *binding : *o.setup_.target_bindings)
            if (const lk::TargetReference *identity = binding->target();
                identity->component_id()->string_view() == component &&
                identity->command_target_id()->string_view() == target)
              ++matches;
        unavailable = unavailable || matches != 1U;
        lk::TargetReferenceIn reference{};
        reference.component_id = component;
        reference.command_target_id = target;
        row.targets.push_back(reference);
      }
      if (unavailable)
        row.scale_reason = lk::P2RuntimeScaleUnavailableReason::captured_motion_target_binding_unavailable;
      if (!row.scale_reason.has_value()) {
        row.has_selector = true;
        row.selector.program_binding_id =
            binding_id != nullptr && binding_id->is_string() ? std::string_view(binding_id->as_string())
                                                             : std::string_view();
        t.unmapped = t.unmapped || binding_id == nullptr || !binding_id->is_string();
        if (row.targets.size() == 1U) {
          row.selector.component_id = row.targets.front().component_id;
          row.selector.command_target_id = row.targets.front().command_target_id;
        } else {
          row.selector.group_targets = lk::Seq<lk::TargetReferenceIn>{row.targets.data(), row.targets.size()};
        }
      }
      // The Kernel resources of the group's release: every effectful target
      // of its nodes through the binding's resource roles.
      std::set<std::pair<std::string_view, std::string_view>> effects;
      for (const auto &node : *nodes)
        if (const auto found = o.setup_.effect_targets.find(node); found != o.setup_.effect_targets.end())
          for (const auto &[component, target] : found->second)
            effects.emplace(component, target);
      std::set<std::string_view> resources;
      if (o.setup_.target_bindings != nullptr)
        for (const lk::ProgramTargetBinding *binding : *o.setup_.target_bindings) {
          const lk::TargetReference *identity = binding->target();
          if (!effects.contains(
                  {identity->component_id()->string_view(), identity->command_target_id()->string_view()}))
            continue;
          for (const lk::ProgramResourceRoleBinding *role : *binding->resource_role_bindings())
            for (const flatbuffers::String *resource : *role->resource_ids())
              resources.insert(resource->string_view());
        }
      // Views into the binding's own text (fixed for the run).
      row.resource_views.assign(resources.begin(), resources.end());
    }
    t.effectful.clear();
    for (const auto &group : t.groups)
      for (const std::string *node : group.sorted)
        if (effectful.erase(*node) != 0U)
          t.effectful.push_back(node);
  }
};

void link_input::RunnerCommandRow(Build &b, lk::Encoder &encoder, const CycleOwner::Row &row,
                                  lk::P2RunnerCommandRowIn &out) {
  StatusView::Row(b, encoder, nullptr, row, out);
}

// ---------------------------------------------------------------------------
// The stream.
// ---------------------------------------------------------------------------

namespace status_stream_internal {

/// The sections compared by their bytes (SectionBytes keeps them).
enum Section : std::uint8_t {
  kCycleBytes,
  kOutcomeBytes,
  kSinceBytes,
  kWaitBytes,
  kLookAheadBytes,
  kMotionMarksBytes,
  kOfferBytes,
  kSelectionBytes,
  kSectionCount
};
using SectionBounds = std::array<std::size_t, kSectionCount>;

/// OD-470 (bn) 140: every compared section's previous (base) and next bytes
/// in one store reserved at once: two slots per section, each its section's
/// bound. Bytes past a bound are an engine defect (thrown, as State::Refuse).
class SectionBytes {
 public:
  /// The store for `bounds`; the cycle's base is kept (the cycle is compared
  /// across runs; its bound is the same for every run), every other
  /// section's starts empty.
  void Reserve(const SectionBounds &bounds) {
    std::size_t total = 0U;
    for (const std::size_t bound : bounds)
      total += 2U * bound;
    auto store = std::make_unique_for_overwrite<std::uint8_t[]>(total);
    std::array<Slot, kSectionCount> slots{};
    std::size_t at = 0U;
    for (std::size_t i = 0U; i < kSectionCount; ++i) {
      slots[i].at = at;
      slots[i].bound = bounds[i];
      at += 2U * bounds[i];
    }
    const std::span<const std::uint8_t> cycle = Base(kCycleBytes);
    std::copy(cycle.begin(), cycle.end(), store.get() + slots[kCycleBytes].at);
    slots[kCycleBytes].size[0] = cycle.size();
    store_ = std::move(store);
    slots_ = slots;
  }
  [[nodiscard]] std::span<const std::uint8_t> Base(const Section section) const noexcept {
    const Slot &slot = slots_[section];
    return {store_.get() + slot.at + slot.base * slot.bound, slot.size[slot.base]};
  }
  /// `bytes` become the section's next bytes: whether they differ from its
  /// base.
  [[nodiscard]] bool Differs(const Section section, const std::span<const std::uint8_t> bytes) {
    Slot &slot = slots_[section];
    if (bytes.size() > slot.bound)
      throw std::logic_error("the P2 status could not be encoded: a section passed its reserved bytes");
    const std::size_t next = slot.base ^ 1U;
    std::copy(bytes.begin(), bytes.end(), store_.get() + slot.at + next * slot.bound);
    slot.size[next] = bytes.size();
    const std::span<const std::uint8_t> base = Base(section);
    return !std::equal(bytes.begin(), bytes.end(), base.begin(), base.end());
  }
  /// The next bytes become the base.
  void Commit(const Section section) noexcept { slots_[section].base ^= 1U; }
  void Clear(const Section section) noexcept { slots_[section].size[slots_[section].base] = 0U; }

 private:
  struct Slot {
    std::size_t at{0U};
    std::size_t bound{0U};
    std::array<std::size_t, 2> size{};
    std::size_t base{0U};
  };
  std::unique_ptr<std::uint8_t[]> store_;
  std::array<Slot, kSectionCount> slots_{};
};

/// The previous message's state, per section (the compared bytes in
/// SectionBytes).
struct Baseline {
  const RunOwner *owner{nullptr};
  RunId run{0U};
  bool attached{false};
  lk::P2RunScalarsIn scalars{};
  OutcomeKey outcome_key;
  std::uint64_t status_revision{0U};
  std::vector<lk::P2NodeStatus> statuses;
  std::vector<std::uint8_t> io_write_details;
  bool since_terminal{false};
  std::uint64_t since_revision{0U};
  std::vector<std::uint32_t> since_ranks;
  std::vector<std::uint32_t> wait_ranks;
  std::uint64_t control_revision{0U};
  std::vector<std::uint64_t> retries;
  std::optional<std::uint64_t> audit_last;
  std::uint64_t offer_revision{0U};
  std::vector<std::uint64_t> offer_entries;
  std::uint64_t selection_revision{0U};

  /// No run shown (a snapshot, a run's opening): every member back to its
  /// start, the buffers kept.
  void Restart() noexcept {
    owner = nullptr;
    run = 0U;
    attached = false;
    scalars = {};
    outcome_key.valid = false;
    status_revision = 0U;
    statuses.clear();
    io_write_details.clear();
    since_terminal = false;
    since_revision = 0U;
    since_ranks.clear();
    wait_ranks.clear();
    control_revision = 0U;
    retries.clear();
    audit_last.reset();
    offer_revision = 0U;
    offer_entries.clear();
    selection_revision = 0U;
  }
};

enum class RunChange : std::uint8_t { kNone, kOpened, kChanged, kClosed };

/// The message Prepare found, with each changed section's next baseline.
struct Pending {
  bool cycle{false};
  lk::P2CycleScalarsIn cycle_in{};
  RunChange run{RunChange::kNone};
  const RunOwner *owner{nullptr};
  // The run's sections (full: all of them, change forms throughout).
  bool full{false};
  bool scalars{false};
  /// A scalar other than the node status and values revisions moved (the
  /// run's revision, state, tree status, settlement count).
  bool scalars_transition{false};
  lk::P2RunScalarsIn scalars_in{};
  bool outcome_computed{false};
  bool outcome{false};
  const lk::P2RunOutcomeIn *outcome_in{nullptr};
  OutcomeKey outcome_key;
  bool statuses{false};
  std::uint64_t status_revision{0U};
  lk::Seq<lk::P2NodeStatusChangeIn> status_changes;
  bool since_computed{false};
  bool since{false};
  bool since_terminal{false};
  lk::Seq<lk::P2RunningSinceChangeIn> since_rows;
  lk::Seq<std::uint32_t> since_removed;
  std::vector<std::uint32_t> since_ranks;
  bool waits{false};
  lk::Seq<lk::P2WaitValueChangeIn> wait_rows;
  lk::Seq<std::uint32_t> waits_removed;
  std::vector<std::uint32_t> wait_ranks;
  bool look_ahead{false};
  lk::Seq<lk::P2LookAheadEntryIn> look_ahead_rows;
  bool motion_marks{false};
  lk::Seq<lk::P2MotionMarkEntryIn> motion_mark_rows;
  bool control{false};
  std::uint64_t control_revision{0U};
  lk::Seq<lk::P2RetryCountChangeIn> retry_rows;
  lk::Seq<lk::P2AuditEventIn> audit_rows;
  std::optional<std::uint64_t> audit_last;
  bool offers_computed{false};
  bool offers{false};
  std::uint64_t offer_revision{0U};
  std::vector<std::uint64_t> offer_entries;
  const lk::P2OffersIn *offers_in{nullptr};
  bool selections_computed{false};
  bool selections{false};
  std::uint64_t selection_revision{0U};
  const lk::P2ExecutionSelectionsIn *selections_in{nullptr};
  bool unmapped{false};
  lk::P2EventClass event_class{lk::P2EventClass::critical};
};

/// The ranks of `base` not in `rows` (sets, then removes).
template <class Row>
[[nodiscard]] lk::Seq<std::uint32_t> Removed(Arena &arena, const std::vector<std::uint32_t> &base,
                                            const lk::Seq<Row> &rows) {
  auto *out = arena.Make<std::uint32_t>(base.size());
  std::size_t count = 0U;
  for (const std::uint32_t rank : base)
    if (std::none_of(rows.data, rows.data + rows.size, [rank](const Row &row) { return row.node == rank; }))
      out[count++] = rank;
  return {out, count};
}

template <class Row>
void Ranks(const lk::Seq<Row> &rows, std::vector<std::uint32_t> &out) {
  out.clear();
  for (std::size_t i = 0U; i < rows.size; ++i)
    out.push_back(rows.data[i].node);
}

// ---------------------------------------------------------------------------
// The reservation (OD-470 (bn) 140): sized at a run's opening from its image:
// the counts (StatusStreamCounts, the fixed caps above) times the generator's
// wire bytes per table (catalog::kMinWireBytes<Table>, kElementBytes<Table>
// <Field>) plus the encoder's overheads, the texts fixed for the run, and one
// content allowance per row for what the image does not fix. The input views
// are summed from the same counts (sizeof each `<Table>In`).
// ---------------------------------------------------------------------------

/// PROPOSED, awaiting the maintainer's decision (OD-470 (bn) 140 names the
/// tables' minimum bytes only): what one row may carry on the wire beyond
/// its tables' minimum where the run's image does not fix it: its free texts
/// (codes, messages, request keys, labels, ids), `details` maps, a manual
/// result's output, its variable lists (resources, terminal facts, evidence,
/// options). Only the sum over a message's rows is a bound.
inline constexpr std::size_t kRowContentBytes = 1024U;
/// Arena::Decimal: an int64's digits and sign.
inline constexpr std::size_t kDecimalBytes = std::numeric_limits<std::int64_t>::digits10 + 2U;
/// CO's command rows: the ended ones and the one in progress.
inline constexpr std::size_t kCommandRows = kMaximumEndedCommandRows + 1U;
/// ErrorCopies: the cycle's failure and its prior one, and each command row's
/// refusal.
inline constexpr std::size_t kErrorCopies = 2U + kCommandRows;
/// The outcome's errors copied whole: a failure row per leaf and the failed
/// run's own, the reason, the end's (the reason's, or program_tree_failed).
[[nodiscard]] constexpr std::size_t kOutcomeErrors(const std::size_t leaves) { return leaves + 3U; }
/// The cycle's rows with content: the command rows, the failure and the
/// scene preparation failure beneath it, the releases, the cycle's texts.
inline constexpr std::size_t kCycleContentRows = kCommandRows + 2U + kMaximumFailureReleases + 1U;
/// An offer's actions: at most one row per action.
inline constexpr std::size_t kOfferActions =
    std::extent_v<std::remove_reference_t<decltype(lk::EnumValuesP2RecoveryOfferAction())>>;
/// A wait value at its largest: a key's text and a text read, each cut.
inline constexpr std::size_t kWaitValueBytes =
    cat::kMinWireBytesP2KeyWaitValue + cat::kMinWireBytesTextValue + 2U * kString + kCutBytes;
inline constexpr std::size_t kEndArmBytes = std::max({cat::kMinWireBytesP2RunCompleted, cat::kMinWireBytesP2RunFailed,
                                                      cat::kMinWireBytesP2RunStopped, cat::kMinWireBytesP2RunCellFault});
inline constexpr std::size_t kAuditFactsBytes = std::max(
    {cat::kMinWireBytesP2AuditRecoveryActionApplied, cat::kMinWireBytesP2AuditHaltResumed,
     cat::kMinWireBytesP2AuditManualResultStaged, cat::kMinWireBytesP2AuditOperatorChoiceAnswered,
     cat::kMinWireBytesP2AuditHeldFailureResolutionRefused, cat::kMinWireBytesP2AuditMockSimulation,
     cat::kMinWireBytesP2AuditRuntimeControlsReset, cat::kMinWireBytesP2AuditNodeRetry,
     cat::kMinWireBytesP2AuditMotionFailed});
/// One Make of one `In`: its bytes and its alignment's padding.
template <class In>
inline constexpr std::size_t kMade = sizeof(In) + alignof(In) - 1U;
inline constexpr std::size_t kAuditFactsViews =
    std::max({kMade<lk::P2AuditRecoveryActionAppliedIn>, kMade<lk::P2AuditHaltResumedIn>,
              kMade<lk::P2AuditManualResultStagedIn>, kMade<lk::P2AuditOperatorChoiceAnsweredIn>,
              kMade<lk::P2AuditHeldFailureResolutionRefusedIn>, kMade<lk::P2AuditMockSimulationIn>,
              kMade<lk::P2AuditRuntimeControlsResetIn>, kMade<lk::P2AuditNodeRetryIn>,
              kMade<lk::P2AuditMotionFailedIn>});
[[nodiscard]] constexpr std::size_t PerWire(const std::size_t views, const std::size_t wire) {
  return (views + wire - 1U) / wire;
}
/// A row's content views per wire byte: its largest element's (a text list's
/// view, a member and its value, a list value, a terminal fact, a signal, an
/// option); copied text is one byte per byte.
inline constexpr std::size_t kContentViewFactor =
    std::max({PerWire(kMade<std::string_view>, cat::kElementBytesP2OperationFailureResourceIds),
              PerWire(kMade<lk::MemberIn> + kMade<lk::ValueIn>, cat::kElementBytesValueMembers),
              PerWire(kMade<lk::ValueIn>, cat::kElementBytesValueItems),
              PerWire(kMade<lk::P2TerminalFactIn>, cat::kElementBytesP2OperationFailureTerminalFacts),
              PerWire(kMade<lk::SignalReferenceIn>, cat::kElementBytesP2AuditMockSimulationApplied),
              PerWire(kMade<lk::P2OperatorQuestionOptionIn>, cat::kElementBytesP2OperatorQuestionOptions),
              std::size_t{1}});

/// Wire bytes (what the encoder needs) and input views (the arena), summed
/// from the same counts.
struct Tally {
  std::size_t wire{0U};
  std::size_t views{0U};
  Tally &Wire(const std::size_t bytes) {
    wire += bytes;
    return *this;
  }
  Tally &Views(const std::size_t bytes) {
    views += bytes;
    return *this;
  }
  /// `count` `In` made in `makes` Makes, each `wire_each` on the wire.
  template <class In>
  Tally &Make(const std::size_t count, const std::size_t wire_each = 0U, const std::size_t makes = 1U) {
    wire += count * wire_each;
    views += count * sizeof(In) + makes * (alignof(In) - 1U);
    return *this;
  }
  template <class In>
  Tally &Each(const std::size_t count, const std::size_t wire_each = 0U) {
    return Make<In>(count, wire_each, count);
  }
  /// `rows` rows' content (kRowContentBytes each).
  Tally &Content(const std::size_t rows) {
    wire += rows * kRowContentBytes;
    views += rows * kRowContentBytes * kContentViewFactor;
    return *this;
  }
  Tally &operator+=(const Tally &other) {
    wire += other.wire;
    views += other.views;
    return *this;
  }
};

/// The reservation and each compared section's bound (encoded alone).
struct Plan {
  StatusStreamReservation reservation;
  SectionBounds sections{};
};

/// CO Frame's cycle (StatusView::Cycle), at its caps.
[[nodiscard]] Tally CycleTally(const std::size_t error_bytes) {
  Tally t;
  t.Wire(cat::kMinWireBytesP2CycleScalars + kFinish)
      .Each<lk::P2RunnerCommandsIn>(1U)
      .Make<lk::P2RunnerCommandRowIn>(kMaximumEndedCommandRows, cat::kElementBytesP2RunnerCommandsEnded)
      .Each<lk::P2RunnerCommandRowIn>(1U, cat::kMinWireBytesP2RunnerCommandRow)
      .Each<lk::P2CommandEndIn>(kCommandRows, cat::kMinWireBytesP2CommandEnd)
      .Wire(kCommandRows * kDecimalBytes)
      .Views(kCommandRows * kDecimalBytes)
      .Each<lk::P2CycleErrorIn>(1U, cat::kMinWireBytesP2CycleError)
      .Each<lk::LinkErrorIn>(kErrorCopies)
      .Wire(kErrorCopies * error_bytes)
      .Make<lk::P2FailureReleaseIn>(kMaximumFailureReleases, cat::kElementBytesP2CycleScalarsFailureReleases)
      .Each<lk::P2ResetOptionsIn>(1U, cat::kMinWireBytesP2ResetOptions)
      .Each<lk::P2ResetPositionAvailabilityIn>(1U)
      .Each<lk::AcceptedProgramResetIn>(1U, cat::kMinWireBytesAcceptedProgramReset)
      .Each<lk::P2CommandTargetIn>(1U)
      .Make<lk::P2AllowedCommandIn>(kAllowedCommands, cat::kElementBytesP2CycleScalarsAllowedCommands)
      .Content(kCycleContentRows);
  return t;
}

/// The plan for a run with `run`'s counts (nullopt: the cycle alone). Each
/// section alone: its table (or P2RunChanges with its one vector), its rows
/// at their counts, kFinishOverhead. The message: the frame's, the
/// snapshot's, the delta's and the opened run's minimum, every section, the
/// node statuses, the controls, the full forms' ids and copies.
[[nodiscard]] Plan PlanFor(const std::optional<StatusStreamCounts> &run) {
  Plan plan;
  Tally all = CycleTally(run.has_value() ? run->error_bytes : kCycleErrorBytes);
  plan.sections[kCycleBytes] = all.wire;
  all.Wire(cat::kMinWireBytesP2Frame + cat::kMinWireBytesP2Snapshot + cat::kMinWireBytesP2Delta +
           cat::kMinWireBytesP2RunClosed + kFinish);
  if (run.has_value()) {
    const StatusStreamCounts &c = *run;
    const std::size_t leaves = c.leaves;
    const std::size_t waits = std::min(leaves, kWaitRows);
    const std::size_t entries = c.look_ahead_entries;
    // An offer (StatusView::Offer): its actions and participants.
    const std::size_t offer = cat::kMinWireBytesP2RecoveryOffer + kOfferActions * cat::kElementBytesP2RecoveryOfferActions +
                              c.robots * cat::kElementBytesP2RecoveryOfferParticipants;
    const std::size_t offer_rows = 1U + c.robots;
    std::array<Tally, kSectionCount> s{};
    // The outcome: a failure row per leaf and the failed run's own, the
    // reason's error whole and its origin, the Halt, the end (its error the
    // reason's, else program_tree_failed). Each error copied whole is at
    // most the run's LinkError (C2: reserved here).
    s[kOutcomeBytes]
        .Wire(cat::kMinWireBytesP2RunOutcome + kFinish)
        .Each<lk::P2RunOutcomeIn>(1U)
        .Make<lk::P2OperationFailureIn>(leaves + 1U, cat::kElementBytesP2RunOutcomeOperationFailures)
        .Each<lk::P2OperationRefIn>(leaves + 1U)
        .Each<lk::LinkErrorIn>(kOutcomeErrors(leaves))
        .Wire(kOutcomeErrors(leaves) * c.error_bytes)
        .Each<lk::P2FailureOriginIn>(1U, cat::kMinWireBytesP2FailureOrigin)
        .Each<lk::P2RunHaltIn>(1U, cat::kMinWireBytesP2RunHalt)
        .Wire(kEndArmBytes)
        .Each<lk::P2RunCellFaultDetailsIn>(1U)
        .Each<lk::P2RunCellFaultIn>(1U)
        .Each<lk::P2RunCompletedIn>(1U)
        .Each<lk::P2RunCompletedDetailsIn>(1U)
        .Each<lk::P2RunFailedDetailsIn>(1U)
        .Each<lk::P2RunFailedIn>(1U)
        .Each<lk::P2RunStoppedDetailsIn>(1U)
        .Each<lk::P2RunStoppedIn>(1U)
        .Content(leaves + 2U);
    // Running-since: a stamp per leaf; the ranks removed.
    s[kSinceBytes]
        .Wire(cat::kMinWireBytesP2RunChanges + kVector + kFinish)
        .Make<lk::P2RunningSinceChangeIn>(leaves, cat::kElementBytesP2RunChangesRunningSince)
        .Make<std::uint32_t>(leaves);
    // Wait values: their rows (all 32 made), each value at its largest.
    s[kWaitBytes]
        .Wire(cat::kMinWireBytesP2RunChanges + kVector + kFinish)
        .Make<lk::P2WaitValueChangeIn>(kWaitRows)
        .Wire(waits * (cat::kElementBytesP2RunChangesWaitValues + kWaitValueBytes))
        .Each<lk::P2KeyWaitValueIn>(waits)
        .Each<lk::P2GripperWaitValueIn>(waits)
        .Each<lk::BoolValueIn>(waits)
        .Each<lk::Int64ValueIn>(waits)
        .Each<lk::Float64ValueIn>(waits)
        .Each<lk::TextValueIn>(waits)
        .Views(waits * kCutBytes)
        .Make<std::uint32_t>(waits);
    // Look-ahead: every leaf's entries (the executing ones are among them).
    s[kLookAheadBytes]
        .Wire(cat::kMinWireBytesP2RunChanges + kVector + kFinish + c.look_ahead_bytes)
        .Make<lk::P2LookAheadEntryIn>(entries, cat::kElementBytesP2RunChangesLookAhead)
        .Each<lk::TargetReferenceIn>(entries)
        .Each<lk::P2LookAheadReasonIn>(entries)
        .Each<lk::NodeTiming>(entries)
        .Views(c.look_ahead_bytes);
    // A leaf's sparse mark contains at most one blend and two reasons.
    // The F11 reason can name a different node, bounded by the link's identity.
    s[kMotionMarksBytes]
        .Wire(cat::kMinWireBytesP2RunChanges + kVector + kFinish + c.node_id_bytes)
        .Make<lk::P2MotionMarkEntryIn>(leaves, cat::kElementBytesP2RunChangesMotionMarks)
        .Each<lk::P2MotionMarkIn>(leaves, cat::kMinWireBytesP2MotionMark)
        .Each<lk::P2BlendIn>(leaves, cat::kMinWireBytesP2Blend)
        .Each<lk::P2BlendReasonIn>(2U * leaves, cat::kMinWireBytesP2BlendReason)
        .Wire(leaves * (2U * kString + cat::kIdentityBytes + c.longest_node_id))
        // A last result per leaf, a miss's error whole (ErrorCopies).
        .Each<lk::P2BlendResultIn>(leaves, cat::kMinWireBytesP2BlendResult)
        .Each<lk::LinkErrorIn>(leaves)
        .Wire(leaves * c.error_bytes);
    // Offers and questions: a hold and a question per leaf, an offer per
    // leaf (`recovery_offer`: one of them again).
    s[kOfferBytes]
        .Wire(cat::kMinWireBytesP2Offers + kFinish + c.hold_group_bytes + offer)
        .Content(offer_rows)
        .Each<lk::P2OffersIn>(1U)
        .Make<lk::P2RecoveryHoldIn>(leaves, cat::kElementBytesP2OffersRecoveryOffers - cat::kMinWireBytesP2RecoveryOffer)
        .Make<lk::P2OperatorQuestionIn>(leaves, cat::kElementBytesP2OffersOperatorQuestions)
        .Content(leaves)
        .Each<lk::P2RecoveryOfferIn>(leaves, offer)
        .Wire(leaves * c.error_bytes)  // each offer's reason's details (ErrorCopies)
        .Each<lk::P2RecoveryFencesIn>(leaves)
        .Make<lk::P2RecoveryOfferActionRowIn>(leaves * kOfferActions, 0U, leaves)
        .Each<lk::P2ManualResultAvailabilityIn>(leaves)
        .Each<lk::P2FailureOriginIn>(leaves)
        .Make<lk::RecoveryParticipantIn>(leaves * c.robots, 0U, leaves)
        .Each<lk::OperationParticipantIdIn>(leaves * c.robots)
        .Each<lk::NodeRecoveryPolicyIn>(leaves)
        .Content(leaves * offer_rows);
    // Selections: a row per group, a stopping node's id.
    s[kSelectionBytes]
        .Wire(cat::kMinWireBytesP2ExecutionSelections + kFinish + c.selection_bytes +
              c.groups * (kString + c.longest_node_id))
        .Make<lk::P2SelectionGroupIn>(c.groups, cat::kElementBytesP2ExecutionSelectionsGroups)
        .Each<lk::P2ExecutionSelectionsIn>(1U);
    for (std::size_t i = kOutcomeBytes; i < kSectionCount; ++i) {
      plan.sections[i] = s[i].wire;
      all += s[i];
    }
    Tally rest;
    rest.Make<lk::P2NodeStatusChangeIn>(c.nodes, cat::kElementBytesP2RunChangesNodeStatuses)
        .Wire(leaves * (kVector + 2U * cat::kElementBytesP2NodeStatusChangeIoWriteDetails))
        // The controls: the retry counts (the delta's changed ones made
        // again) and the audit.
        .Make<lk::P2RetryCountChangeIn>(leaves, cat::kElementBytesP2RunChangesRetryCounts)
        .Make<lk::P2RetryCountChangeIn>(leaves)
        .Make<lk::P2AuditEventIn>(kAuditRows, cat::kElementBytesP2RuntimeControlsAudit + kAuditFactsBytes)
        .Views(kAuditRows * kAuditFactsViews)
        // Each retained move failure carries its whole typed error.
        .Each<lk::LinkErrorIn>(kAuditRows, c.error_bytes)
        .Each<lk::RejectedPoseIn>(kAuditRows, cat::RejectedPoseMaxWireBytes(
            cat::RuntimeCapacities{.target_joints = c.target_joints}))
        .Each<lk::RejectedJointPositionsIn>(kAuditRows)
        .Make<std::string_view>(kAuditRows * c.target_joints, 0U, kAuditRows)
        .Content(kAuditRows)
        // The delta's removed ranks.
        .Wire(2U * kVector + (leaves + waits) * cat::kElementBytesP2RunChangesRunningSinceRemoved)
        // The full forms: the node ids, each entry's id, the capture,
        // `program_cycle`'s recovery offer and end.
        .Wire(cat::kMinWireBytesP2RunOpened + c.capture_bytes + c.nodes * cat::kElementBytesP2SnapshotNodeIds +
              c.node_id_bytes)
        .Make<lk::P2NodeStatusEntryIn>(c.nodes, cat::kElementBytesP2RunStatusNodeStatuses)
        .Make<lk::P2IoWriteDetailsEntryIn>(leaves, cat::kElementBytesP2RunStatusNodeIoWriteDetails)
        .Wire(c.node_id_bytes + leaves * (kVector + 2U * cat::kElementBytesP2IoWriteDetailsEntryValue))
        .Make<lk::P2RunningSinceEntryIn>(leaves, cat::kElementBytesP2RunStatusNodeRunningSinceUtcNs)
        .Make<lk::P2WaitValueEntryIn>(waits, cat::kElementBytesP2RunStatusNodeWaitValues)
        .Make<lk::P2RetryCountEntryIn>(leaves, cat::kElementBytesP2RuntimeControlsRetryCounts)
        .Wire(3U * c.node_id_bytes + waits * c.longest_node_id)
        .Each<lk::P2RunStatusIn>(1U)
        .Each<lk::P2RuntimeControlsIn>(1U)
        .Each<lk::P2RuntimeControlsProjectionIn>(1U)
        .Wire(offer + kEndArmBytes)
        .Content(offer_rows + 1U);
    all += rest;
  }
  plan.reservation.frame = all.wire;
  // Each pending offset is an element of an offset vector: at least a
  // string's (the smallest such element).
  plan.reservation.offsets = all.wire / cat::kElementBytesP2SnapshotNodeIds;
  for (const std::size_t bound : plan.sections)
    plan.reservation.sections += 2U * bound;
  plan.reservation.views = all.views;
  // The outcome key's texts are among the outcome's.
  plan.reservation.outcome_keys = 2U * plan.sections[kOutcomeBytes];
  return plan;
}

}  // namespace status_stream_internal

StatusStreamReservation StatusStreamReserve(const std::optional<StatusStreamCounts> &run) noexcept {
  return status_stream_internal::PlanFor(run).reservation;
}

struct StatusStream::State {
  /// No run yet: the cycle alone.
  State() {
    Reserve(si::PlanFor(std::nullopt));
    copies.Reserve(si::kErrorCopies);
    static_cast<void>(si::TreeFailed());  // made here, not on a failure
  }

  /// OD-470 (bn) 140: the buffers for `plan`, replacing the previous run's
  /// (a run's opening, before anything of its message is made): the
  /// encoder (its buffer and offset stack), the sections' store (the
  /// cycle's base kept), the input views' arena and the outcome keys' texts
  /// (the previous key no longer valid). Nothing is touched but what is
  /// written (the reservations do not initialize).
  void Reserve(const si::Plan &plan) {
    encoder.reset();
    encoder.emplace(plan.reservation.frame, plan.reservation.offsets, true);
    sections.Reserve(plan.sections);
    arena.Reserve(plan.reservation.views);
    for (si::OutcomeKey *key : {&base.outcome_key, &pending.outcome_key}) {
      key->valid = false;
      key->text = std::vector<char>();
      key->text.reserve(plan.reservation.outcome_keys / 2U);
    }
    reservation = plan.reservation;
  }

  /// The one encoder: each section alone for its comparison (Prepare), then
  /// the message (Snapshot, Encode).
  std::optional<lk::Encoder> encoder;
  si::SectionBytes sections;
  si::Arena arena{0U};
  StatusStreamReservation reservation;
  si::RunTables tables;
  /// The typed errors' details copied at each encode pass (ErrorCopies):
  /// the cycle section's, and the offers section's (one per leaf).
  si::ErrorCopies copies;
  si::ErrorCopies offer_copies;
  si::ErrorCopies outcome_copies;
  /// The motion marks' miss errors (one per leaf).
  si::ErrorCopies mark_copies;
  si::ErrorCopies audit_copies;
  std::uint64_t sequence{0U};
  lk::EncodeError refused{lk::EncodeError::kNone};
  si::Baseline base;
  si::Pending pending;

  /// The run's rank and entry lists hold at most one row per leaf (running
  /// since, wait values, shown offers): room for all at the run's opening
  /// (OD-470 (l)), so a delta never grows them.
  static void ReserveLeaves(const std::size_t leaves, std::vector<std::uint32_t> &since,
                            std::vector<std::uint32_t> &waits, std::vector<std::uint64_t> &offers) {
    since.reserve(leaves);
    waits.reserve(leaves);
    offers.reserve(leaves);
  }

  /// `in` encoded alone (deterministic for equal inputs).
  template <class In>
  [[nodiscard]] std::span<const std::uint8_t> Alone(const In &in) {
    encoder->Begin();
    // The errors' copies: each section's own (ErrorCopies).
    if constexpr (std::is_same_v<In, lk::P2CycleScalarsIn>)
      copies.Recopy(*encoder);
    if constexpr (std::is_same_v<In, lk::P2OffersIn>)
      offer_copies.Recopy(*encoder);
    if constexpr (std::is_same_v<In, lk::P2RunOutcomeIn>)
      outcome_copies.Recopy(*encoder);
    if constexpr (std::is_same_v<In, lk::P2RunChangesIn>)
      if (in.motion_marks.has_value()) mark_copies.Recopy(*encoder);
    const auto root = lk::Encode(*encoder, in);
    const auto bytes = encoder->Finish(root, nullptr);
    if (encoder->failed() && refused == lk::EncodeError::kNone)
      refused = encoder->error();
    return bytes;
  }

  void Begin() {
    arena.Reset();
    // The views' error copies are made into a begun message (ErrorCopies).
    encoder->Begin();
    copies.Clear();
    offer_copies.Clear();
    outcome_copies.Clear();
    mark_copies.Clear();
    audit_copies.Clear();
    refused = lk::EncodeError::kNone;
    si::Pending &p = pending;
    p.cycle = false;
    p.run = si::RunChange::kNone;
    p.owner = nullptr;
    p.full = p.scalars = p.scalars_transition = p.outcome_computed = p.outcome = p.statuses = false;
    p.since_computed = p.since = p.waits = p.look_ahead = p.motion_marks = p.control = false;
    p.offers_computed = p.offers = p.selections_computed = p.selections = false;
    p.outcome_in = nullptr;
    p.offers_in = nullptr;
    p.selections_in = nullptr;
    p.status_changes = {};
    p.since_rows = {};
    p.since_removed = {};
    p.wait_rows = {};
    p.waits_removed = {};
    p.look_ahead_rows = {};
    p.motion_mark_rows = {};
    p.retry_rows = {};
    p.audit_rows = {};
    p.unmapped = false;
  }

  /// The run's sections against the baseline; `full`: every one (a
  /// snapshot or the run's opening).
  void Run(si::Build &b, const RunOwner &o, const bool cycle_running, const bool full) {
    si::Pending &p = pending;
    p.full = full;
    // Scalars.
    StatusView::Scalars(o, p.scalars_in);
    const lk::P2RunScalarsIn &s = p.scalars_in;
    const lk::P2RunScalarsIn &was = base.scalars;
    p.scalars_transition = full || s.run_revision != was.run_revision || s.state != was.state ||
                           s.tree_status != was.tree_status ||
                           s.active_operation_count != was.active_operation_count;
    p.scalars = p.scalars_transition || s.node_status_revision != was.node_status_revision ||
                s.values_revision != was.values_revision;
    // OD-470 (bn) 140: a section's views are dropped again when it is
    // unchanged (only the changed ones' are encoded).
    // Outcome: built when its inputs moved.
    if (full || !StatusView::SameOutcome(base.outcome_key, o)) {
      p.outcome_computed = true;
      const si::Arena::Mark mark = arena.Here();
      p.outcome_in = StatusView::Outcome(b, outcome_copies, o);
      StatusView::TakeOutcome(p.outcome_key, o);
      p.outcome = sections.Differs(si::kOutcomeBytes, Alone(*p.outcome_in)) || full;
      if (!p.outcome) {
        arena.Rewind(mark);
        outcome_copies.Clear();
      }
    }
    // Node statuses: visited when the revision moved, by rank.
    const std::size_t nodes = StatusView::NodeCount(tables);
    p.status_revision = StatusView::StatusRevision(o);
    if (full || p.status_revision != base.status_revision) {
      const si::Arena::Mark mark = arena.Here();
      auto *rows = arena.Make<lk::P2NodeStatusChangeIn>(nodes);
      std::size_t count = 0U;
      for (std::uint32_t rank = 0U; rank < nodes; ++rank) {
        const lk::P2NodeStatus status = StatusView::StatusAt(tables, o, rank);
        const auto details = StatusView::IoWriteDetailsAt(tables, o, rank);
        if (full || rank >= base.statuses.size() || base.statuses[rank] != status ||
            base.io_write_details[rank] != details) {
          rows[count].node = rank;
          rows[count].status = status;
          rows[count].io_write_details = StatusView::IoWriteDetails(details);
          ++count;
        }
      }
      p.status_changes = {rows, count};
      p.statuses = full || count != 0U || p.status_revision != base.status_revision;
      if (!p.statuses)
        arena.Rewind(mark);
    }
    // Running-since: the stamps move only with the shown statuses.
    p.since_terminal = StatusView::Terminal(o);
    if (full || p.status_revision != base.since_revision || p.since_terminal != base.since_terminal) {
      p.since_computed = true;
      const si::Arena::Mark mark = arena.Here();
      p.since_rows = StatusView::Since(b, tables, o);
      lk::P2RunChangesIn alone{};
      alone.running_since = p.since_rows;
      if (sections.Differs(si::kSinceBytes, Alone(alone)) || full) {
        p.since = true;
        p.since_removed = si::Removed(arena, base.since_ranks, p.since_rows);
        si::Ranks(p.since_rows, p.since_ranks);
      } else {
        arena.Rewind(mark);
      }
    }
    // Wait values (<= 32): the progress class.
    {
      const si::Arena::Mark mark = arena.Here();
      p.wait_rows = StatusView::Waits(b, tables, o);
      lk::P2RunChangesIn alone{};
      alone.wait_values = p.wait_rows;
      if (sections.Differs(si::kWaitBytes, Alone(alone)) || full) {
        p.waits = true;
        p.waits_removed = si::Removed(arena, base.wait_ranks, p.wait_rows);
        si::Ranks(p.wait_rows, p.wait_ranks);
      } else {
        arena.Rewind(mark);
      }
    }
    // Look-ahead (the per-leaf table, OD-470 (w)).
    {
      const si::Arena::Mark mark = arena.Here();
      p.look_ahead_rows = StatusView::LookAhead(b, tables.look_ahead, o);
      lk::P2RunChangesIn alone{};
      alone.look_ahead = p.look_ahead_rows;
      p.look_ahead = sections.Differs(si::kLookAheadBytes, Alone(alone)) || full;
      if (!p.look_ahead)
        arena.Rewind(mark);
    }
    {
      const si::Arena::Mark mark = arena.Here();
      p.motion_mark_rows = StatusView::MotionMarks(b, mark_copies, o);
      lk::P2RunChangesIn alone{};
      alone.motion_marks = p.motion_mark_rows;
      p.motion_marks = sections.Differs(si::kMotionMarksBytes, Alone(alone)) || full;
      if (!p.motion_marks) {
        arena.Rewind(mark);
        mark_copies.Clear();
      }
    }
    // Runtime controls: the revision moves with every retry and audit event.
    p.control_revision = StatusView::ControlRevision(o);
    if (full || p.control_revision != base.control_revision) {
      p.control = true;
      const auto retries = StatusView::Retries(b, tables, o);
      if (full) {
        p.retry_rows = retries;
      } else {
        auto *rows = arena.Make<lk::P2RetryCountChangeIn>(retries.size);
        std::size_t count = 0U;
        for (std::size_t i = 0U; i < retries.size; ++i) {
          const auto &row = retries.data[i];
          if (row.node >= base.retries.size() || base.retries[row.node] != row.count)
            rows[count++] = row;
        }
        p.retry_rows = {rows, count};
      }
      p.audit_rows = StatusView::Audit(b, audit_copies, o, full ? std::nullopt : base.audit_last, p.audit_last);
    }
    // Offers and questions: when `offer_revision` or the shown set moved.
    p.offer_revision = StatusView::OfferRevision(o);
    StatusView::OfferEntries(o, cycle_running, p.offer_entries);
    if (full || p.offer_revision != base.offer_revision || p.offer_entries != base.offer_entries) {
      p.offers_computed = true;
      const si::Arena::Mark mark = arena.Here();
      p.offers_in = StatusView::Offers(b, offer_copies, tables, o, p.offer_entries);
      p.offers = sections.Differs(si::kOfferBytes, Alone(*p.offers_in)) || full;
      if (!p.offers) {
        arena.Rewind(mark);
        offer_copies.Clear();
      }
    }
    // Selections: when the run owner's selection revision moved.
    p.selection_revision = StatusView::SelectionRevision(o);
    if (full || p.selection_revision != base.selection_revision) {
      p.selections_computed = true;
      const si::Arena::Mark mark = arena.Here();
      p.selections_in = StatusView::Selections(b, tables, o);
      p.selections = sections.Differs(si::kSelectionBytes, Alone(*p.selections_in)) || full;
      if (!p.selections)
        arena.Rewind(mark);
    }
  }

  /// The full forms of the run (a snapshot or the run's opening), from the
  /// change forms Run(full) made.
  [[nodiscard]] std::pair<const lk::P2RunStatusIn *, const lk::P2RuntimeControlsProjectionIn *> Full(
      const RunOwner &o) {
    const si::Pending &p = pending;
    const auto id = [this](const std::uint32_t rank) { return tables.node_ids[rank]; };
    auto *statuses = arena.Make<lk::P2NodeStatusEntryIn>(p.status_changes.size);
    const auto *const status_changes = p.status_changes.data;
    std::size_t detail_count = 0U;
    for (std::size_t i = 0U; i < p.status_changes.size; ++i) {
      statuses[i].node_instance_id = id(p.status_changes.data[i].node);
      statuses[i].status = p.status_changes.data[i].status;
      detail_count += status_changes[i].io_write_details.has_value() ? 1U : 0U;
    }
    auto *details = arena.Make<lk::P2IoWriteDetailsEntryIn>(detail_count);
    std::size_t detail_index = 0U;
    for (std::size_t i = 0U; detail_index < detail_count; ++i) {
      if (const auto &value = status_changes[i].io_write_details; value.has_value()) {
        details[detail_index].node_instance_id = id(status_changes[i].node);
        details[detail_index].value = *value;
        ++detail_index;
      }
    }
    auto *since = arena.Make<lk::P2RunningSinceEntryIn>(p.since_rows.size);
    for (std::size_t i = 0U; i < p.since_rows.size; ++i) {
      since[i].node_instance_id = id(p.since_rows.data[i].node);
      since[i].utc_ns = p.since_rows.data[i].utc_ns;
    }
    auto *waits = arena.Make<lk::P2WaitValueEntryIn>(p.wait_rows.size);
    for (std::size_t i = 0U; i < p.wait_rows.size; ++i) {
      waits[i].node_instance_id = id(p.wait_rows.data[i].node);
      waits[i].value = p.wait_rows.data[i].value;
    }
    auto *run = arena.Make<lk::P2RunStatusIn>(1U);
    run->schema_version = lk::P2RunStatusSchema::v11;
    run->owner_id = lk::P2OwnerId::program_runner;
    run->capture = &tables.capture;
    run->scalars = &p.scalars_in;
    run->outcome = p.outcome_in;
    run->node_statuses = {statuses, p.status_changes.size};
    run->node_io_write_details = {details, detail_count};
    run->node_running_since_utc_ns = {since, p.since_rows.size};
    run->node_wait_values = {waits, p.wait_rows.size};
    run->look_ahead = p.look_ahead_rows;
    run->motion_marks = p.motion_mark_rows;
    auto *retries = arena.Make<lk::P2RetryCountEntryIn>(p.retry_rows.size);
    for (std::size_t i = 0U; i < p.retry_rows.size; ++i) {
      retries[i].node_instance_id = id(p.retry_rows.data[i].node);
      retries[i].count = p.retry_rows.data[i].count;
    }
    auto *controls = arena.Make<lk::P2RuntimeControlsIn>(1U);
    controls->schema_version = lk::P2RuntimeControlsSchema::v4;
    controls->program_run_id = StatusView::RunOf(o);
    controls->runtime_control_revision = p.control_revision;
    controls->recovery_fences = &tables.fences;
    controls->retry_counts = {retries, p.retry_rows.size};
    controls->audit = p.audit_rows;
    auto *projection = arena.Make<lk::P2RuntimeControlsProjectionIn>(1U);
    projection->schema_version = lk::P2RuntimeControlsProjectionSchema::v11;
    projection->owner_id = lk::P2OwnerId::program_runner;
    projection->program_run_id = StatusView::RunOf(o);
    projection->run_revision = p.scalars_in.run_revision;
    projection->runtime_controls = controls;
    projection->offers = p.offers_in;
    projection->execution_selections = p.selections_in;
    return {run, projection};
  }

  /// The run shown now, before anything of the message is made: at its
  /// opening (a snapshot, a new run, its run attached) its tables are made
  /// and the reservation sized from them (OD-470 (bn) 140).
  void OpenRun(const CycleOwner &cycle, const bool snapshot) {
    si::Pending &p = pending;
    const RunOwner *owner = StatusView::Shown(cycle);
    p.owner = owner;
    if (owner == nullptr)
      return;
    p.full = snapshot || owner != base.owner || StatusView::RunOf(*owner) != base.run ||
             StatusView::Attached(*owner) != base.attached;
    if (!p.full)
      return;
    StatusView::Open(tables, *owner);
    ReserveLeaves(StatusView::LeafCount(*owner), p.since_ranks, p.wait_ranks, p.offer_entries);
    audit_copies.Reserve(si::kAuditRows);
    offer_copies.Reserve(StatusView::LeafCount(*owner));
    mark_copies.Reserve(StatusView::LeafCount(*owner));
    outcome_copies.Reserve(si::kOutcomeErrors(StatusView::LeafCount(*owner)));
    Reserve(si::PlanFor(StatusView::CountsOf(tables, *owner)));
  }

  /// The run shown now: closed, opened, or its changes.
  void ShowRun(si::Build &b, const CycleOwner &cycle, const bool snapshot) {
    si::Pending &p = pending;
    const RunOwner *owner = p.owner;
    if (owner == nullptr) {
      p.run = !snapshot && base.owner != nullptr ? si::RunChange::kClosed : si::RunChange::kNone;
      return;
    }
    const bool fresh = p.full;
    Run(b, *owner, StatusView::CycleRunning(cycle), fresh);
    if (fresh) {
      p.run = si::RunChange::kOpened;
      return;
    }
    const bool any = p.scalars || p.outcome || p.statuses || p.since || p.waits || p.look_ahead || p.motion_marks || p.control ||
                     p.offers || p.selections;
    p.run = any ? si::RunChange::kChanged : si::RunChange::kNone;
  }

  /// The sections Prepare found become the baseline (after Encode); with
  /// nothing to send, only the gates' keys move (they are not on the wire).
  void Commit() {
    si::Pending &p = pending;
    if (p.cycle)
      sections.Commit(si::kCycleBytes);
    if (p.run == si::RunChange::kClosed || p.owner == nullptr) {
      base.owner = nullptr;
      base.run = 0U;
      return;
    }
    const RunOwner &o = *p.owner;
    if (p.full) {
      base.Restart();
      base.owner = &o;
      base.run = StatusView::RunOf(o);
      base.attached = StatusView::Attached(o);
      base.statuses.assign(StatusView::NodeCount(tables), lk::P2NodeStatus::idle);
      base.io_write_details.assign(StatusView::NodeCount(tables), 0U);
      base.retries.assign(StatusView::NodeCount(tables), 0U);
      ReserveLeaves(StatusView::LeafCount(o), base.since_ranks, base.wait_ranks, base.offer_entries);
    }
    if (p.scalars)
      base.scalars = p.scalars_in;
    if (p.outcome_computed)
      std::swap(base.outcome_key, p.outcome_key);
    if (p.outcome)
      sections.Commit(si::kOutcomeBytes);
    if (p.statuses) {
      base.status_revision = p.status_revision;
      for (std::size_t i = 0U; i < p.status_changes.size; ++i) {
        base.statuses[p.status_changes.data[i].node] = p.status_changes.data[i].status;
        base.io_write_details[p.status_changes.data[i].node] =
            StatusView::IoWriteDetailsBits(p.status_changes.data[i].io_write_details);
      }
    }
    if (p.since_computed) {
      base.since_revision = p.status_revision;
      base.since_terminal = p.since_terminal;
    }
    if (p.since) {
      sections.Commit(si::kSinceBytes);
      base.since_ranks.swap(p.since_ranks);
    }
    if (p.waits) {
      sections.Commit(si::kWaitBytes);
      base.wait_ranks.swap(p.wait_ranks);
    }
    if (p.look_ahead)
      sections.Commit(si::kLookAheadBytes);
    if (p.motion_marks)
      sections.Commit(si::kMotionMarksBytes);
    if (p.control) {
      base.control_revision = p.control_revision;
      for (std::size_t i = 0U; i < p.retry_rows.size; ++i)
        base.retries[p.retry_rows.data[i].node] = p.retry_rows.data[i].count;
      base.audit_last = p.audit_last;
    }
    if (p.offers_computed) {
      base.offer_revision = p.offer_revision;
      base.offer_entries = p.offer_entries;
    }
    if (p.offers)
      sections.Commit(si::kOfferBytes);
    if (p.selections_computed)
      base.selection_revision = p.selection_revision;
    if (p.selections)
      sections.Commit(si::kSelectionBytes);
  }

  /// OD-470 (w) wave 4: a status the schema cannot carry, or one past the
  /// encoder's bound, is an engine defect: thrown out of the loop's turn, it
  /// is the engine's internal error (EventLoop::RunUntil latches
  /// `program_engine_internal_error`, OD-411 R19); nothing is skipped.
  [[noreturn]] static void Refuse(const lk::EncodeError error) {
    const char *name = error == lk::EncodeError::kCapacityExceeded ? "a capacity was exceeded"
                       : error == lk::EncodeError::kOversized      ? "the message passed its byte bound"
                                                                   : "a required member has no value";
    throw std::logic_error(std::string("the P2 status could not be encoded: ") + name);
  }
};

StatusStream::StatusStream() : state_(std::make_unique<State>()) {}
StatusStream::~StatusStream() = default;

std::span<const std::uint8_t> StatusStream::Snapshot(const CycleOwner &cycle) {
  State &s = *state_;
  s.Begin();
  s.base.Restart();
  s.sections.Clear(si::kCycleBytes);
  s.OpenRun(cycle, true);
  si::Build b{s.arena};
  si::Pending &p = s.pending;
  StatusView::Cycle(b, *s.encoder, s.copies, cycle, p.cycle_in);
  p.cycle = true;
  static_cast<void>(s.sections.Differs(si::kCycleBytes, s.Alone(p.cycle_in)));
  s.ShowRun(b, cycle, true);
  if (b.unmapped || s.tables.unmapped)
    State::Refuse(lk::EncodeError::kMissingRequired);
  if (s.refused != lk::EncodeError::kNone)
    State::Refuse(s.refused);
  lk::P2ProgramCycleIn program_cycle{};
  program_cycle.cycle = &p.cycle_in;
  lk::P2SnapshotIn snapshot{};
  snapshot.sequence = 1U;
  snapshot.schema_version = lk::P2ControlStateSchema::v7;
  snapshot.program_cycle = &program_cycle;
  if (p.owner != nullptr) {
    const auto [run, controls] = s.Full(*p.owner);
    program_cycle.run_revision = p.scalars_in.run_revision;
    program_cycle.node_status_revision = p.scalars_in.node_status_revision;
    program_cycle.runtime_control_revision = p.control_revision;
    program_cycle.recovery_offer = p.offers_in->recovery_offer;
    program_cycle.run = run;
    program_cycle.runtime_controls = controls;
    program_cycle.run_end = p.outcome_in->run_end;
    snapshot.node_ids = lk::Seq<std::string_view>{s.tables.node_ids.data(), s.tables.node_ids.size()};
  }
  lk::P2FrameIn frame{};
  frame.message = {lk::P2Message::snapshot, &snapshot};
  s.encoder->Begin();
  s.copies.Recopy(*s.encoder);
  s.offer_copies.Recopy(*s.encoder);
  s.outcome_copies.Recopy(*s.encoder);
  s.mark_copies.Recopy(*s.encoder);
  s.audit_copies.Recopy(*s.encoder);
  const auto root = lk::Encode(*s.encoder, frame);
  const auto bytes = s.encoder->Finish(root, lk::P2FrameIdentifier());
  if (bytes.empty())
    State::Refuse(s.encoder->error());
  s.sequence = 1U;
  s.Commit();
  return bytes;
}

std::optional<StatusChange> StatusStream::Prepare(const CycleOwner &cycle) {
  State &s = *state_;
  s.Begin();
  s.OpenRun(cycle, false);
  si::Build b{s.arena};
  si::Pending &p = s.pending;
  const si::Arena::Mark mark = s.arena.Here();
  StatusView::Cycle(b, *s.encoder, s.copies, cycle, p.cycle_in);
  p.cycle = s.sections.Differs(si::kCycleBytes, s.Alone(p.cycle_in));
  if (!p.cycle) {
    // The copies' targets were in the rewound views (ErrorCopies).
    s.arena.Rewind(mark);
    s.copies.Clear();
  }
  s.ShowRun(b, cycle, false);
  p.unmapped = b.unmapped || (p.run == si::RunChange::kOpened && s.tables.unmapped);
  if (!p.cycle && p.run == si::RunChange::kNone && !p.unmapped && s.refused == lk::EncodeError::kNone) {
    s.Commit();  // the gates' keys only
    return std::nullopt;
  }
  const bool run_changed = !p.cycle && p.run == si::RunChange::kChanged;
  // Runtime controls beyond audit appends (and their revision): retry counts.
  const bool controls_moved = p.control && p.retry_rows.size != 0U;
  // When it is sent (OD-467 (f), I-088; 0.4.2 ClassifyStatusChange): progress
  // when only wait values, the values revision (a committed value, W13) or
  // audit appends moved (maintainer, 2026-12-14: audit-only as 0.4.2),
  // within NM-7's window; anything else is a transition, sent at once.
  const bool progress = run_changed && !p.scalars_transition && !p.outcome && !p.statuses && !p.since &&
                        !p.look_ahead && !p.motion_marks && !controls_moved && !p.offers && !p.selections;
  // Its event_class (0.4.2 IsCriticalChange, program_cycle.py
  // `program_cycle_event_class`: the GUI coalesces `node_progress`):
  // `critical` when the cycle, the run shown, its state, outcome, retry
  // counts, offers or groups changed, or a node held, stopping, failed or
  // interrupted; routine node progress (idle, running, success, running-
  // since, look-ahead, wait values, values revision, audit appends) is
  // `node_progress`.
  bool routine = run_changed && !p.scalars_transition && !p.outcome && !controls_moved && !p.offers && !p.selections;
  for (std::size_t i = 0U; routine && i < p.status_changes.size; ++i) {
    const lk::P2NodeStatus status = p.status_changes.data[i].status;
    routine = status == lk::P2NodeStatus::idle || status == lk::P2NodeStatus::running ||
              status == lk::P2NodeStatus::success;
  }
  p.event_class = routine ? lk::P2EventClass::node_progress : lk::P2EventClass::critical;
  return progress ? StatusChange::kProgress : StatusChange::kTransition;
}

std::span<const std::uint8_t> StatusStream::Encode() {
  State &s = *state_;
  si::Pending &p = s.pending;
  if (p.unmapped)
    State::Refuse(lk::EncodeError::kMissingRequired);
  if (s.refused != lk::EncodeError::kNone)
    State::Refuse(s.refused);
  lk::P2DeltaIn delta{};
  delta.sequence = s.sequence + 1U;
  delta.event_class = p.event_class;
  if (p.cycle)
    delta.cycle = &p.cycle_in;
  lk::P2RunOpenedIn opened{};
  lk::P2RunChangesIn changes{};
  lk::P2RunClosedIn closed{};
  switch (p.run) {
    case si::RunChange::kOpened: {
      const auto [run, controls] = s.Full(*p.owner);
      opened.node_ids = lk::Seq<std::string_view>{s.tables.node_ids.data(), s.tables.node_ids.size()};
      opened.run = run;
      opened.runtime_controls = controls;
      delta.run = {lk::P2RunChange::opened, &opened};
      break;
    }
    case si::RunChange::kChanged:
      if (p.scalars)
        changes.scalars = &p.scalars_in;
      if (p.outcome)
        changes.outcome = p.outcome_in;
      if (p.statuses && p.status_changes.size != 0U)
        changes.node_statuses = p.status_changes;
      if (p.since) {
        changes.running_since = p.since_rows;
        changes.running_since_removed = p.since_removed;
      }
      if (p.waits) {
        changes.wait_values = p.wait_rows;
        changes.wait_values_removed = p.waits_removed;
      }
      if (p.look_ahead)
        changes.look_ahead = p.look_ahead_rows;
      if (p.motion_marks)
        changes.motion_marks = p.motion_mark_rows;
      if (p.control) {
        changes.runtime_control_revision = p.control_revision;
        if (p.retry_rows.size != 0U)
          changes.retry_counts = p.retry_rows;
        if (p.audit_rows.size != 0U)
          changes.audit_appended = p.audit_rows;
      }
      if (p.offers)
        changes.offers = p.offers_in;
      if (p.selections)
        changes.execution_selections = p.selections_in;
      delta.run = {lk::P2RunChange::changed, &changes};
      break;
    case si::RunChange::kClosed:
      delta.run = {lk::P2RunChange::closed, &closed};
      break;
    case si::RunChange::kNone:
      break;
  }
  lk::P2FrameIn frame{};
  frame.message = {lk::P2Message::delta, &delta};
  s.encoder->Begin();
  s.copies.Recopy(*s.encoder);
  s.offer_copies.Recopy(*s.encoder);
  s.outcome_copies.Recopy(*s.encoder);
  s.mark_copies.Recopy(*s.encoder);
  s.audit_copies.Recopy(*s.encoder);
  const auto root = lk::Encode(*s.encoder, frame);
  const auto bytes = s.encoder->Finish(root, lk::P2FrameIdentifier());
  if (bytes.empty())
    State::Refuse(s.encoder->error());
  ++s.sequence;
  s.Commit();
  return bytes;
}


std::uint64_t StatusStream::sequence() const noexcept { return state_->sequence; }

const StatusStreamReservation &StatusStream::reserved() const noexcept { return state_->reservation; }

}  // namespace manyforge::program_engine
