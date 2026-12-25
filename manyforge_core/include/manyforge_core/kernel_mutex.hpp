#pragma once

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/generation_wake.hpp>

#include <atomic>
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

/// A Kernel mutex whose release can owe the reconcile lane a pass
/// (OD-499 (57) F11): the Kernel's submission mutex. The lane's manual
/// admission settlement never waits for it (`try_lock_or_owe`); when it is
/// held, the holder's unlock raises the change signal once, so the lane runs
/// the settlement again instead of polling. The flag is set before the try,
/// so a release between the two is never missed; a won try clears it.
class KernelOwingMutex final {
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
  /// `try_lock`, recording the owed pass when the mutex is held.
  [[nodiscard]] bool try_lock_or_owe() {
    owed_.store(true, std::memory_order_seq_cst);
    if (!try_lock()) return false;
    owed_.store(false, std::memory_order_relaxed);
    return true;
  }
  void unlock() noexcept {
    mutex_.unlock();
    // Deferred past this thread's other Kernel locks (KernelLockDepth).
    if (owed_.exchange(false, std::memory_order_seq_cst)) NotifyExecutionEventChange();
    KernelLockDepth::Left();
  }

 private:
  std::mutex mutex_;
  std::atomic<bool> owed_{false};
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
    auto* const wake = std::exchange(wake_owed_, nullptr);
    mutex_.unlock();
    if (wake != nullptr) wake->Notify();
    if (owed) NotifyExecutionChange(kKernelFactMarks);  // kept until the outermost unlock
    KernelLockDepth::Left();
  }
  /// Held: the change is posted after the thread's outermost Kernel unlock.
  void owe_change_signal() noexcept { change_signal_owed_ = true; }
  /// Held: `wake` is notified once this mutex is released. The owner of the
  /// mutex has one such wake.
  void owe_wake(GenerationWake& wake) noexcept { wake_owed_ = &wake; }

 private:
  std::mutex mutex_;
  bool change_signal_owed_{false};
  GenerationWake* wake_owed_{nullptr};
};

}  // namespace manyforge::core
