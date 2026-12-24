#pragma once

// The execution host's own request keys (OD-468 (2); request ids build spec
// 2.4): class 1 (internal), minter 6 (the execution host), sequence from 1
// per start. One minter per execution host start, made before the threads
// that use it and kept until they end. Lock-free, no allocation: any thread
// may mint, and the key is stored on the object that owns the request, so a
// resend reuses it.

#include <manyforge_core/types/request_key.hpp>

#include <atomic>
#include <cstdint>

namespace manyforge::roboplan_backend::host_detail {

class RequestKeyMinter final {
 public:
  RequestKeyMinter() = default;
  RequestKeyMinter(const RequestKeyMinter &) = delete;
  RequestKeyMinter &operator=(const RequestKeyMinter &) = delete;

  /// A fresh key, never one this start minted before.
  [[nodiscard]] core::RequestKey Mint() noexcept {
    return core::RequestKey::Make(
        core::RequestKeyClass::kInternal, 0U,
        static_cast<std::uint64_t>(core::RequestKeyMinter::kExecutionHost),
        next_sequence_.fetch_add(1U, std::memory_order_relaxed));
  }

 private:
  std::atomic<std::uint64_t> next_sequence_{1U};
};

}  // namespace manyforge::roboplan_backend::host_detail
