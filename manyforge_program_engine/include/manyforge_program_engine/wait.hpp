#pragma once

// What a RUNNING leaf waits for (model §2.2, "Quiescence"; E3, E6): an
// answer to its request, a pushed fact, a command addressed to its attempt,
// a deadline on the Program clock, or a Program value watch being met (D8). A Wait is never empty: it can only be
// made by the factories below, so RUNNING without a stated wait cannot be
// written (inventory gap 5).
//
// C2, N9 (OD-470 (aw)): making, copying and combining a Wait allocates
// nothing: each list keeps its entries inline, at a capacity fixed by the
// engine's node kinds (a request and its cancel, one fact, one value watch).
// A longer list is not made by any node kind (a defect, asserted).

#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_private_stream/run_routes.hpp>
#include <algorithm>
#include <array>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

namespace manyforge::program_engine {

/// A kept subject's identity (N4): its fact kind (`link::L1Fact`; F17 is
/// L2's `scene_revision`) and its subject members, as views (an arriving
/// fact's, SubjectOf) or over a declaration's storage (SubjectDeclaration).
/// Only the members the kind's subject has are set.
struct SubjectView {
  /// The L1 fact kind; NONE for F17 (L2 `scene_revision`).
  link::L1Fact fact{link::L1Fact::NONE};
  /// `system_value`'s subject kind (active_tcp, grasp_lost, io_anomaly).
  link::SystemValueSubject system{link::SystemValueSubject::NONE};
  /// rule_state: rule_id; system_value / gripper_status: component_id.
  std::string_view first;
  /// grasp_lost / gripper_status: command_target_id.
  std::string_view second;
  /// run_scope, a run's value_source_ready.
  std::optional<RunId> run;
  friend bool operator==(const SubjectView &, const SubjectView &) = default;
};

/// A pushed fact's subject, identified by one 64-bit hash of its kind and
/// subject members (C6); making it allocates nothing. The subjects the
/// engine keeps (N4) are declared with their full identity, and an arriving
/// fact is checked against the declared one exactly (EventLoop).
class FactKey {
 public:
  FactKey() = default;

  [[nodiscard]] std::uint64_t hash() const noexcept { return hash_; }

  friend bool operator==(const FactKey &, const FactKey &) = default;
  friend auto operator<=>(const FactKey &, const FactKey &) = default;

 private:
  friend FactKey KeyOf(const SubjectView &subject) noexcept;
  std::uint64_t hash_{0U};
};

[[nodiscard]] FactKey KeyOf(const SubjectView &subject) noexcept;
/// The kept subject an arriving fact names; nullopt for a fact that names a
/// request (watch_matched, operation_assessment, job: routed by request) and
/// for stop_record (not kept).
[[nodiscard]] std::optional<SubjectView> SubjectOf(const LinkFrame &fact) noexcept;

// The keys of the subjects the engine keeps or watches.
[[nodiscard]] FactKey CellFactKey() noexcept;
[[nodiscard]] FactKey ResetPositionCapabilityFactKey() noexcept;
[[nodiscard]] FactKey SceneRevisionFactKey() noexcept;
[[nodiscard]] FactKey RunScopeFactKey(RunId run) noexcept;
/// `run` null: the run-less source's readiness.
[[nodiscard]] FactKey ValueSourceReadyFactKey(std::optional<RunId> run) noexcept;
[[nodiscard]] FactKey RuleStateFactKey(std::string_view rule_id) noexcept;
[[nodiscard]] FactKey ActiveTcpFactKey(std::string_view component_id) noexcept;
[[nodiscard]] FactKey IoAnomalyFactKey(std::string_view component_id) noexcept;
[[nodiscard]] FactKey GraspLostFactKey(std::string_view component_id, std::string_view command_target_id) noexcept;
[[nodiscard]] FactKey GripperStatusFactKey(std::string_view component_id,
                                           std::string_view command_target_id) noexcept;

struct FactKeyHash {
  [[nodiscard]] std::uint64_t operator()(const FactKey &key) const noexcept { return key.hash(); }
};

/// A slot that is none (FactWatch::slot).
inline constexpr std::uint32_t kNoSlot = std::numeric_limits<std::uint32_t>::max();

/// One watch on a kept subject (N4): a leaf's fact wait or a run observer's
/// watch, linked into the subject's list of watches in (run, leaf) order.
/// Intrusive: it lives in the run (a leaf's fixed fact entry, an observer
/// watch made at run start), so linking and unlinking allocate nothing.
struct FactWatch {
  RunId run{};
  /// The waiting leaf (a node index); kNoSlot for the run's observer.
  std::uint32_t leaf{kNoSlot};
  /// The subject it is linked to; kNoSlot when not linked.
  std::uint32_t slot{kNoSlot};
  FactWatch *prev{nullptr};
  FactWatch *next{nullptr};
};

/// One of a Wait's lists: at most `Inline` entries, kept in place.
/// Contiguous; no duplicates.
template <typename T, std::size_t Inline>
class WaitList {
 public:
  using value_type = T;
  using const_iterator = const T *;

  [[nodiscard]] const T *begin() const noexcept { return inline_.data(); }
  [[nodiscard]] const T *end() const noexcept { return inline_.data() + count_; }
  [[nodiscard]] std::size_t size() const noexcept { return count_; }
  [[nodiscard]] bool empty() const noexcept { return count_ == 0U; }
  [[nodiscard]] bool contains(const T &value) const {
    return std::find(begin(), end(), value) != end();
  }
  void Add(const T &value) {
    if (contains(value))
      return;
    assert(count_ < Inline && "no node kind waits for more entries than kept inline");
    inline_[count_++] = value;
  }

  friend bool operator==(const WaitList &list, const std::vector<T> &values) {
    return std::equal(list.begin(), list.end(), values.begin(), values.end());
  }

 private:
  std::array<T, Inline> inline_{};
  std::uint8_t count_{0U};
};

/// The entries the engine's node kinds put in one wait (node_action_base.cpp
/// Waiting/OnEnd: a request and its cancel; node_actions.cpp: one fact, one
/// value watch). Kept inline (above).
using engine_link::kInlineWaitRequests;
inline constexpr std::size_t kInlineWaitFacts = 1U;
inline constexpr std::size_t kInlineWaitValues = 1U;

class Wait {
 public:
  /// The answers and facts that name `request` (R1: accepted, facts, result).
  [[nodiscard]] static Wait ForRequest(RequestRef request);
  /// Every fact of one kept subject, as it arrives (a rule state, a run
  /// scope, a gripper status, ...).
  [[nodiscard]] static Wait ForFact(FactKey key);
  /// A command addressed to this node attempt (an operator's answer).
  [[nodiscard]] static Wait ForCommand();
  /// The Program clock reaching `program_time`.
  [[nodiscard]] static Wait Until(Nanoseconds program_time);
  /// A watch on a Program value (S2.2 ValueStore::Watch) being met (D8).
  [[nodiscard]] static Wait ForValue(std::uint64_t watch_id);

  /// Waits for this or `other` (the earlier deadline of the two).
  [[nodiscard]] Wait Or(const Wait &other) const;

  [[nodiscard]] const WaitList<RequestRef, kInlineWaitRequests> &requests() const noexcept {
    return requests_;
  }
  [[nodiscard]] const WaitList<FactKey, kInlineWaitFacts> &facts() const noexcept {
    return facts_;
  }
  [[nodiscard]] bool command() const noexcept { return command_; }
  [[nodiscard]] const std::optional<Nanoseconds> &deadline() const noexcept {
    return deadline_;
  }
  [[nodiscard]] const WaitList<std::uint64_t, kInlineWaitValues> &values() const noexcept {
    return values_;
  }

 private:
  Wait() = default;

  WaitList<RequestRef, kInlineWaitRequests> requests_;
  WaitList<FactKey, kInlineWaitFacts> facts_;
  bool command_{false};
  std::optional<Nanoseconds> deadline_;
  WaitList<std::uint64_t, kInlineWaitValues> values_;
};

}  // namespace manyforge::program_engine
