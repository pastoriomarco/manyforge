#pragma once

// The I/O devices whose engine-link line counts as stalled (contract O10,
// §1 "Capacities", §5.3): a third outstanding write of one writing node or
// trigger found the device's line full. The host raises it as the device's
// component fault, the same `kOwnerStalled` fault a stalled owner task
// raises, so the cell latches and execution is blocked; it clears by itself
// once the device has no write outstanding, as an owner stall clears when
// its task finishes.
//
// Rules: marking and clearing take `writer_mutex_` alone for a copy of the
// small set (memory only, no second lock); `Fault` is a lock-free atomic
// load, so the component runtime's state hook (a "pure, nonblocking
// snapshot", host_component_runtime.hpp) may read it under its own locks.
// A change is reported to the reconciliation lane (`NotifyComponentChange`,
// lock-free), whose read of the adapters publishes it (OD-499 (57) F11).

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/component_state.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace manyforge::roboplan_backend::host_detail {

class DeviceLineStalls final {
 public:
  void Mark(const std::string &component_id) { Change(component_id, true); }
  void Clear(const std::string &component_id) { Change(component_id, false); }

  [[nodiscard]] std::optional<core::Fault> Fault(const std::string &component_id) const {
    const auto stalled = stalled_.load(std::memory_order_acquire);
    if (!stalled || !stalled->contains(component_id)) return std::nullopt;
    core::Fault fault;
    fault.code = core::FaultCode::kOwnerStalled;
    fault.message = "I/O device " + component_id +
                    " has more output writes waiting than its Program allows";
    fault.details = {{"task", "engine_link_output_writes"}};
    return fault;
  }

 private:
  void Change(const std::string &component_id, const bool stalled) {
    std::lock_guard lock(writer_mutex_);
    const auto current = stalled_.load(std::memory_order_acquire);
    if (current && current->contains(component_id) == stalled) return;
    if (!current && !stalled) return;
    auto next = current ? std::make_shared<std::set<std::string>>(*current)
                        : std::make_shared<std::set<std::string>>();
    if (stalled) {
      next->insert(component_id);
    } else {
      next->erase(component_id);
    }
    stalled_.store(std::move(next), std::memory_order_release);
    core::NotifyComponentChange();
  }

  std::mutex writer_mutex_;
  std::atomic<std::shared_ptr<const std::set<std::string>>> stalled_{};
};

}  // namespace manyforge::roboplan_backend::host_detail
