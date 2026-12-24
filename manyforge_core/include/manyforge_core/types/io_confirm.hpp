#pragma once

#include <cstddef>
#include <manyforge_core/types/io_condition.hpp>

namespace manyforge::core {

/// OD-651: one confirm-at-blend item as the host checks it when it sends B
/// (contract §3.4, D24, D39): one condition over exactly one input (an I/O
/// input, a served Program key as last published, or `interrupt_state.<rule>`)
/// whose result must equal `expected`. A value that does not qualify (stale,
/// missing, unavailable, unknown) fails the item, whatever is expected.
struct IoConfirmItemDTO final {
  IoConditionDefinitionDTO condition;
  bool expected{true};
};

/// What one item read when the whole set passed: the condition's result and
/// the receipt time of the value it was evaluated on (an I/O sample's trusted
/// receipt, the served Program values' publication receipt; for a rule state,
/// the time of the read).
struct IoConfirmEvidenceDTO final {
  bool result{false};
  TimePoint sample_at_ns{0};
};

/// IIoSignalService::ReadConfirm: every item matched.
inline constexpr std::size_t kIoConfirmPassed = static_cast<std::size_t>(-1);

/// One arm's confirm items, bound by the I/O service that made it
/// (IIoSignalService::BindConfirm): source positions and checked conditions
/// resolved at the arm, workspace and evidence preallocated, so the read at
/// B's send allocates nothing. Read by one thread at a time (the send, then
/// the result's writer after the token's decision).
class IoConfirmBinding {
 public:
  virtual ~IoConfirmBinding() = default;
  [[nodiscard]] virtual std::size_t size() const noexcept = 0;
  /// The item's evidence of the last read that passed.
  [[nodiscard]] virtual IoConfirmEvidenceDTO Evidence(std::size_t item) const noexcept = 0;

 protected:
  IoConfirmBinding() = default;
  IoConfirmBinding(const IoConfirmBinding&) = default;
  IoConfirmBinding& operator=(const IoConfirmBinding&) = default;
};

}  // namespace manyforge::core
