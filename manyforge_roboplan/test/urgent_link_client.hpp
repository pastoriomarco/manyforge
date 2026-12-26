#pragma once

// Test-only: one producer's end of an execution host urgent-control link
// (OD-541; schema urgent_control.fbs). Sends its Hello, then requests whose
// nested bytes are ExecutionCommand frames built from their JSON
// (execution_command_frames.hpp); reads the host's frames back.

#include "execution_command_frames.hpp"

#include <flatbuffers/flatbuffers.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/urgent_control_generated.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <array>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

/// The ids an urgent frame carries for an engine-run motion.
struct UrgentEngineIds final {
  std::uint64_t l1_request_id{};
  std::uint64_t l1_session_epoch{};
  std::uint64_t program_run_id{};
};

/// One frame the host sent, verified.
struct UrgentHostFrame final {
  std::vector<std::uint8_t> bytes;
  [[nodiscard]] const link::UrgentFrame &frame() const { return *link::GetUrgentFrame(bytes.data()); }
};

class UrgentClient final {
public:
  /// `descriptor` stays the caller's. `hello` false: the Hello is not sent
  /// (a test sends its own first frame).
  explicit UrgentClient(const int descriptor,
                        const link::UrgentProducer producer = link::UrgentProducer::headless,
                        const bool hello = true, const int receive_bound_seconds = 5)
      : descriptor_(descriptor) {
    const timeval bound{static_cast<time_t>(receive_bound_seconds), 0};
    ::setsockopt(descriptor_, SOL_SOCKET, SO_RCVTIMEO, &bound, sizeof(bound));
    if (hello) SendHello(producer);
  }

  void SendHello(const link::UrgentProducer producer,
                 const std::uint32_t version = link::catalog::kUrgentFrameSchemaVersion) const {
    flatbuffers::FlatBufferBuilder fbb;
    const auto body = link::CreateUrgentHello(fbb, version, producer);
    link::FinishUrgentFrameBuffer(fbb, link::CreateUrgentFrame(fbb, link::UrgentBody::hello, body.Union()));
    SendRaw({fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()});
  }

  /// One request frame: `json`'s ExecutionCommand nested at 8-byte alignment.
  /// `engine` set: the request carries that engine correlation.
  [[nodiscard]] static std::vector<std::uint8_t> RequestFrame(
      const std::uint64_t seq, const std::string_view json,
      const std::optional<UrgentEngineIds> &engine = std::nullopt) {
    const auto command = CommandFrameText(json);
    flatbuffers::FlatBufferBuilder fbb;
    fbb.ForceVectorAlignment(command.size(), sizeof(std::uint8_t), 8U);
    const auto bytes = fbb.CreateVector(command.data(), command.size());
    const auto correlation = engine ? link::CreateUrgentEngineCorrelation(fbb, engine->l1_request_id,
                                                                          engine->l1_session_epoch,
                                                                          engine->program_run_id)
                                    : flatbuffers::Offset<link::UrgentEngineCorrelation>();
    const auto request = link::CreateUrgentRequest(fbb, seq, bytes, correlation);
    link::FinishUrgentFrameBuffer(fbb, link::CreateUrgentFrame(fbb, link::UrgentBody::request, request.Union()));
    return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
  }

  void SendRaw(const std::vector<std::uint8_t> &frame) const {
    if (::send(descriptor_, frame.data(), frame.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(frame.size()))
      throw std::runtime_error("send test urgent frame");
  }

  void Send(const std::uint64_t seq, const std::string_view json) const { SendRaw(RequestFrame(seq, json)); }

  /// Sends `json` as an engine-correlated request.
  void SendEngine(const std::uint64_t seq, const std::string_view json,
                  const UrgentEngineIds &engine) const {
    SendRaw(RequestFrame(seq, json, engine));
  }

  /// The host's next frame; nullopt on EOF or when none arrives in time.
  [[nodiscard]] std::optional<UrgentHostFrame> Receive() const {
    std::array<std::uint8_t, 2U * link::catalog::kUrgentFrameAnswerBytes> buffer{};
    const auto count = ::recv(descriptor_, buffer.data(), buffer.size(), 0);
    if (count <= 0) return std::nullopt;
    flatbuffers::Verifier verifier(buffer.data(), static_cast<std::size_t>(count));
    if (!link::VerifyUrgentFrameBuffer(verifier))
      throw std::runtime_error("the host's frame is not a verified UrgentFrame");
    return UrgentHostFrame{{buffer.data(), buffer.data() + count}};
  }

  /// The next reply (the host's Hello is skipped): its request_seq and the
  /// JSON view of its ExecutionReply; nullopt without one.
  [[nodiscard]] std::optional<std::pair<std::uint64_t, std::string>> NextReply() const {
    while (auto received = Receive()) {
      const auto *reply = received->frame().body_as_reply();
      if (reply == nullptr) continue;
      return std::pair{reply->request_seq(),
                       link::json_view::MessageToJson("ExecutionReply", reply->reply()->data())};
    }
    return std::nullopt;
  }

  /// Sends `json` as request `seq`; the JSON view of its reply, empty
  /// without one.
  [[nodiscard]] std::string Exchange(const std::uint64_t seq, const std::string_view json) const {
    Send(seq, json);
    auto reply = NextReply();
    if (!reply.has_value()) return {};
    EXPECT_EQ(reply->first, seq);
    return std::move(reply->second);
  }

private:
  int descriptor_;
};

}  // namespace manyforge::roboplan_backend::host_detail
