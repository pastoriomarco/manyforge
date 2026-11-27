#pragma once

// The model receiver's end of L3 (slice S2.6; contract §1; OD-416 D1): the
// C++ engine-link receiver (engine_link_connection.hpp) on
// `model-receiver.sock` in the Manager run root, for the Python model
// receiver, which reaches it through manyforge_headless_py
// (python/engine_link_bindings.cpp). One implementation of the protocol:
// the envelope, the hello, the sequence rules, the bounds and the framing are
// the link library's; Python only takes requests and hands answers back.
//
// Threads: one link thread (`mf_model_link`) runs EngineLinkReceiver::Run and
// its handler only queues the request (memory, never a wait); Python's
// dispatcher takes them with Next. Send* are memory hand-offs to the link's
// writer, from any thread. One leaf lock guards the request queue; nothing
// else is done under it. No timer, no disk.
//
// The queue is bounded by the requests the engine holds outstanding (its
// capacities, contract §1 "Capacities"): each request leaves it once taken.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace manyforge::headless {

class ModelReceiverServer final {
 public:
  /// Binds `model-receiver.sock` in `manager_run_root` (a private directory
  /// of this user) and starts serving. Throws
  /// gateway::GatewayError(`model_receiver_socket_unavailable`).
  ModelReceiverServer(const std::filesystem::path &manager_run_root,
                      std::string application_start_id);
  /// Close().
  ~ModelReceiverServer();
  ModelReceiverServer(const ModelReceiverServer &) = delete;
  ModelReceiverServer &operator=(const ModelReceiverServer &) = delete;

  /// The next request in send order, waiting at most `wait`; nullopt when
  /// none came or the server closed.
  [[nodiscard]] std::optional<engine_link::Request> Next(std::chrono::milliseconds wait);

  /// Memory hand-offs to the link (false: no link held, the frame dropped).
  bool SendAccepted(std::uint64_t request_id, content_identity::CanonicalValue::Object value);
  bool SendResult(std::uint64_t request_id, content_identity::CanonicalValue::Object value);
  bool SendRefusal(std::uint64_t request_id, engine_link::LinkError error);

  /// Ends the link thread and the link, removes the socket. Idempotent.
  void Close() noexcept;

 private:
  struct Bound;
  std::unique_ptr<Bound> bound_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<engine_link::Request> queue_;
  bool closed_{false};
  std::unique_ptr<engine_link::EngineLinkReceiver> receiver_;
  std::jthread thread_;
};

}  // namespace manyforge::headless
