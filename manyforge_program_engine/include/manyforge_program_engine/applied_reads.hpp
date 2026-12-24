#pragma once

// The Applied Program as the engine reads it from the Manager on L2 (S1.10b,
// O21; slice S2.5): the selection names identities only, and each artifact is
// read by the identity it named (content-addressed, so an Apply in between
// cannot mix two Programs):
//
//   applied_selection                           -> the identities
//   applied_program    {program_revision}       -> {program, program_revision}
//   applied_binding    {program_binding_id}     -> {program_binding, program_binding_id}
//   program_frame_facts {graph_revision, program_binding_id, program_revision,
//                        record_digest, retained_bundle_id}
//                                               -> the frame facts the Manager computed
//   node_environment   (optional)               -> the node environment
//
// The result is the selection with `program` and `program_binding` replaced by
// the artifacts' roots and `program_frame_facts` set to its read's value (the
// runner's `applied` dict had the same members), and, when asked, the node
// environment beside it. Event loop only; each read is an owner request whose
// answer comes back as an event; no wait, no timer.

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/types.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>

namespace manyforge::program_engine {

/// The identities P1's `node_availability` names (the selection's, S1.10b):
/// the reads start at the artifacts.
struct SelectionIdentities {
  std::string graph_revision;
  std::string node_environment_digest;
  std::string program_binding_id;
  std::string program_revision;
  std::string retained_bundle_id;
  std::string scenario_id;
  std::string record_digest;
  friend bool operator==(const SelectionIdentities &, const SelectionIdentities &) = default;
};

/// Replaces (or adds) one member of an object.
void PutMember(CanonicalValue::Object &object, std::string_view name, CanonicalValue value);

/// A manager element read on L2 (no element member): `body` is its command's
/// input view (`type`'s table), encoded inside Send.
[[nodiscard]] OutgoingRequest ManagerRead(link::L2Request type, const void *body) noexcept;

/// The Applied Program as the engine read it on L2 (L2-DOCUMENTS-042 §1.2,
/// coordinator ruling 2026-12-07 (b)): each read's verified answer kept
/// whole (its message copied once: the run-start reads are cold) and read
/// zero-copy through typed accessors. One owner: the reads' result (the
/// cycle owner's run start, AppliedReads). Typed inside: nothing turns it
/// back into JSON; a digest over it uses schema_json::CanonicalJson of its
/// table (an identity edge).
class AppliedProgram {
 public:
  enum class Part : std::uint8_t {
    kSelection,        // applied_selection: AppliedSelection
    kProgram,          // applied_program: AppliedProgramArtifact
    kBinding,          // applied_binding: AppliedBindingArtifact
    kFrameFacts,       // program_frame_facts: ProgramFrameFacts
    kManagerGraph,     // manager_graph: ManagerGraphProjection
    kNodeEnvironment,  // node_environment: NodeEnvironmentProjection
  };
  static constexpr std::size_t kParts = 6U;

  /// Keeps `value` (the result's `value` table inside `message`, the
  /// verified L2 result frame being read in its arrival turn).
  void Keep(Part part, std::string_view message, const void *value) {
    parts_[static_cast<std::size_t>(part)].Keep(message, value);
  }
  void Clear() noexcept {
    for (auto &part : parts_)
      part.Clear();
  }
  [[nodiscard]] bool has(Part part) const noexcept { return parts_[static_cast<std::size_t>(part)].present(); }

  /// Null until the part was read.
  [[nodiscard]] const link::AppliedSelection *selection() const noexcept {
    return parts_[0].as<link::AppliedSelection>();
  }
  [[nodiscard]] const link::AppliedProgramArtifact *program_artifact() const noexcept {
    return parts_[1].as<link::AppliedProgramArtifact>();
  }
  [[nodiscard]] const link::ProgramDocument *program() const noexcept {
    const auto *artifact = program_artifact();
    return artifact != nullptr ? artifact->program() : nullptr;
  }
  [[nodiscard]] const link::AppliedBindingArtifact *binding_artifact() const noexcept {
    return parts_[2].as<link::AppliedBindingArtifact>();
  }
  [[nodiscard]] const link::ProgramBindingDocument *binding() const noexcept {
    const auto *artifact = binding_artifact();
    return artifact != nullptr ? artifact->program_binding() : nullptr;
  }
  [[nodiscard]] const link::ProgramFrameFacts *frame_facts() const noexcept {
    return parts_[3].as<link::ProgramFrameFacts>();
  }
  [[nodiscard]] const link::ManagerGraphProjection *manager_graph() const noexcept {
    return parts_[4].as<link::ManagerGraphProjection>();
  }
  [[nodiscard]] const link::NodeEnvironmentProjection *node_environment() const noexcept {
    return parts_[5].as<link::NodeEnvironmentProjection>();
  }

 private:
  std::array<KeptFact, kParts> parts_;
};

/// Each node of `program`'s tree, parents first, in authored order (the
/// verifier bounds the depth, kMaximumProgramTreeDepth).
template <class Visit>
void ForEachProgramNode(const link::ProgramNode &node, Visit &&visit) {
  visit(node);
  if (const auto *children = node.children())
    for (const link::ProgramNode *child : *children)
      ForEachProgramNode(*child, visit);
}
template <class Visit>
void ForEachProgramNode(const link::ProgramDocument &program, Visit &&visit) {
  if (const link::ProgramNode *root = program.tree())
    ForEachProgramNode(*root, visit);
}

class AppliedReads final : public OwnerAnswerSink {
 public:
  struct Result {
    /// The selection with its artifacts (and the node environment and the
    /// Manager graph, when asked for).
    AppliedProgram applied;
    /// With `availability_facts` (P1 `node_availability`): the host's L1
    /// `targets` reply (TargetsReply), absent when the host did not answer
    /// it (its owner ports are then unavailable, runtime.py
    /// `_current_node_owner_availability`).
    KeptFact targets;
  };
  using Done = std::function<void(std::variant<Result, TypedError>)>;

  /// The reads start at `applied_selection`. `selection`: the identities
  /// the caller names (P1's `node_availability`); a selection that does not
  /// name them all ends the reads `program_run_applied_selection_stale`
  /// (OD-499 (60) P1). nullopt: the selection's own.
  /// `route`: the sink the reads are sent with when an owner embeds this
  /// and forwards its answers here (null: this).
  /// `availability_facts`: after the environment, also `manager_graph` (L2)
  /// and the host's `targets` (L1), for the node availability's owner facts.
  AppliedReads(OwnerRequests &requests, std::optional<SelectionIdentities> selection,
               bool node_environment, Done done, OwnerAnswerSink *route = nullptr,
               bool availability_facts = false);
  ~AppliedReads() override = default;
  AppliedReads(const AppliedReads &) = delete;
  AppliedReads &operator=(const AppliedReads &) = delete;

  void Start();

  // --- OwnerAnswerSink. ---
  void OnAnswer(RequestRef request, const LinkFrame &frame) override;
  void OnLinkLost(RequestRef request, const LinkLost &lost) override;

 private:
  enum class Step : std::uint8_t {
    kSelection, kProgram, kBinding, kFrameFacts, kEnvironment, kManagerGraph, kTargets, kDone
  };
  void Send(Step step, link::L2Request type, const void *body);
  void Next();
  void Finish(std::variant<Result, TypedError> outcome);
  /// The identities the read selection names.
  [[nodiscard]] SelectionIdentities Identities() const;

  OwnerRequests &requests_;
  OwnerAnswerSink *const route_;
  const bool with_environment_;
  const bool with_availability_facts_;
  Done done_;
  Step step_{Step::kSelection};
  /// The identities the caller expects the selection to name.
  std::optional<SelectionIdentities> expected_;
  Result result_;
};

}  // namespace manyforge::program_engine
