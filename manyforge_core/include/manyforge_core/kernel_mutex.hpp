#pragma once

#include <manyforge_core/execution_event_change_signal.hpp>

#include <mutex>
#include <utility>

namespace manyforge::core {

/// A Kernel mutex (OD-456): counts itself in this thread's KernelLockDepth,
/// so a mark or change signal raised while any Kernel lock is held is posted
/// when the thread releases its outermost one. A BasicLockable for
/// `std::lock_guard` and `std::unique_lock`; `Mutex` may be recursive.
template <typename Mutex>
class KernelMutex final {
 public:
  void lock() {
    mutex_.lock();
    KernelLockDepth::Entered();
  }
  [[nodiscard]] bool try_lock() {
    if (!mutex_.try_lock()) return false;
    KernelLockDepth::Entered();
    return true;
  }
  void unlock() noexcept {
    mutex_.unlock();
    KernelLockDepth::Left();
  }

 private:
  Mutex mutex_;
};

/// The same, for a mutex the Kernel shares with another owner (the
/// admission mutex it shares with the resource table and admission gate).
template <typename Mutex>
class KernelMutexRef final {
 public:
  explicit KernelMutexRef(Mutex &mutex) noexcept : mutex_(mutex) {}
  KernelMutexRef(const KernelMutexRef &) = delete;
  KernelMutexRef &operator=(const KernelMutexRef &) = delete;
  void lock() {
    mutex_.lock();
    KernelLockDepth::Entered();
  }
  [[nodiscard]] bool try_lock() {
    if (!mutex_.try_lock()) return false;
    KernelLockDepth::Entered();
    return true;
  }
  void unlock() noexcept {
    mutex_.unlock();
    KernelLockDepth::Left();
  }

 private:
  Mutex &mutex_;
};

/// The Kernel's state lock (and the cell admission owner's). A section that
/// changes state the engine facts read owes the change: the unlock marks the
/// Kernel's engine facts and raises the change signal, after this mutex and
/// every other Kernel lock of the thread are released (KernelLockDepth).
class KernelStateMutex final {
 public:
  void lock() {
    mutex_.lock();
    KernelLockDepth::Entered();
  }
  [[nodiscard]] bool try_lock() {
    if (!mutex_.try_lock()) return false;
    KernelLockDepth::Entered();
    return true;
  }
  void unlock() noexcept {
    const bool owed = std::exchange(change_signal_owed_, false);
    mutex_.unlock();
    if (owed) NotifyExecutionChange(kKernelFactMarks);  // kept until the outermost unlock
    KernelLockDepth::Left();
  }
  /// Held: the change is posted after the thread's outermost Kernel unlock.
  void owe_change_signal() noexcept { change_signal_owed_ = true; }

 private:
  std::mutex mutex_;
  bool change_signal_owed_{false};
};

}  // namespace manyforge::core
