#pragma once

// The model receiver's end of L3 (slice S2.6; contract §1; OD-416 D1): the
// C++ engine-link receiver (engine_link_connection.hpp) on
// `model-receiver.sock` in the Manager run root, for the Python model
// receiver, which reaches it through manyforge_headless_py
// (python/engine_link_bindings.cpp). One implementation of the protocol:
// the envelope, the hello, the sequence rules, the bounds and the framing are
// the link library's. The pybind binding is the thin generated-codec adapter
// (OD-499 (62) B14, OD-470 (br)): it decodes each verified request and
// encodes each result once; Python sees values, never link bytes.
//
// Threads: one link thread (`mf_model_link`) runs EngineLinkReceiver::Run and
// its handler only queues the request (memory, never a wait); Python's
// dispatcher takes them with Next. SendResult is a memory hand-off to the
// link's writer, from any thread. One leaf lock guards the request queue;
// nothing else is done under it. No timer, no disk.
//
// The queue is bounded by the requests the engine holds outstanding (its
// capacities, contract §1 "Capacities"): each request leaves it once taken.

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
  [[nodiscard]] std::optional<engine_link::ReceivedRequest> Next(std::chrono::milliseconds wait);

  /// A memory hand-off to the link (false: no link held, the frame dropped):
  /// `frame` is request `request_id`'s `L3Frame` result (a value or a
  /// refusal). A frame over
  /// the link's bound is answered with the profile's `frame_too_large_code`
  /// refusal instead, as 0.4.1's link replaced an oversized answer.
  bool SendResult(std::uint64_t request_id, std::string frame);

  /// Ends the link thread and the link, removes the socket. Idempotent.
  void Close() noexcept;

 private:
  struct Bound;
  std::unique_ptr<Bound> bound_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<engine_link::ReceivedRequest> queue_;
  bool closed_{false};
  std::unique_ptr<engine_link::EngineLinkReceiver> receiver_;
  std::jthread thread_;
};

}  // namespace manyforge::headless
