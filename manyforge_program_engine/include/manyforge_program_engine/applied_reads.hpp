#pragma once

// The Applied Program as the engine reads it from the Manager on L2 (S1.10b,
// O21; slice S2.5): the selection names identities only, and each artifact is
// read by the identity it named (content-addressed, so an Apply in between
// cannot mix two Programs):
//
//   applied_selection                           -> the identities
//   applied_program    {program_revision}       -> {program, program_revision}
//   applied_binding    {program_binding_id}     -> {program_binding, program_binding_id}
//   retained_model_map {retained_bundle_id}     -> {retained_bundle_id, model_map_product_id,
//                                                   retained_bundle, model_map}
//   node_environment   (optional)               -> the node environment
//
// The result is the selection with `program` and `program_binding` replaced by
// the artifacts' roots and `retained_model_map` set to its read's value (the
// runner's `applied` dict had the same members), and, when asked, the node
// environment beside it. Event loop only; each read is an owner request whose
// answer comes back as an event; no wait, no timer.

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/types.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>

namespace manyforge::program_engine {

/// Replaces (or adds) one member of an object.
void PutMember(CanonicalValue::Object &object, std::string_view name, CanonicalValue value);

class AppliedReads final : public OwnerAnswerSink {
 public:
  struct Result {
    /// The selection with its artifacts.
    CanonicalValue::Object applied;
    /// `node_environment`'s value, when asked for.
    std::optional<CanonicalValue::Object> node_environment;
    /// With `availability_facts` (P1 `node_availability`): the Manager graph
    /// is in `applied.manager_graph`; `targets` is the host's L1 `targets`
    /// reply, nullopt when the host did not answer it (its owner ports are
    /// then unavailable, runtime.py `_current_node_owner_availability`).
    std::optional<CanonicalValue::Object> targets;
  };
  using Done = std::function<void(std::variant<Result, TypedError>)>;

  /// `selection`: the identities when the caller has them (P1's
  /// `node_availability`); nullopt reads `applied_selection` first.
  /// `route`: the sink the reads are sent with when an owner embeds this
  /// and forwards its answers here (null: this).
  /// `availability_facts`: after the environment, also `manager_graph` (L2)
  /// and the host's `targets` (L1), for the node availability's owner facts.
  AppliedReads(OwnerRequests &requests, std::optional<CanonicalValue::Object> selection,
               bool node_environment, Done done, OwnerAnswerSink *route = nullptr,
               bool availability_facts = false);
  ~AppliedReads() override = default;
  AppliedReads(const AppliedReads &) = delete;
  AppliedReads &operator=(const AppliedReads &) = delete;

  void Start();

  // --- OwnerAnswerSink. ---
  void OnAnswer(RequestRef request, const ReceiverAnswer &frame) override;
  void OnLinkLost(RequestRef request, const LinkLost &lost) override;

 private:
  enum class Step : std::uint8_t {
    kSelection, kProgram, kBinding, kModelMap, kEnvironment, kManagerGraph, kTargets, kDone
  };
  void Send(Step step, std::string command, CanonicalValue::Object members);
  void Next();
  void Finish(std::variant<Result, TypedError> outcome);
  [[nodiscard]] std::optional<CanonicalValue> Identity(std::string_view name) const;

  OwnerRequests &requests_;
  OwnerAnswerSink *const route_;
  const bool with_environment_;
  const bool with_availability_facts_;
  Done done_;
  Step step_{Step::kSelection};
  Result result_;
};

}  // namespace manyforge::program_engine
