// The execution host's ordinary socket from a test's side: one client
// connection (one request frame, one verified reply read back as JSON) and the
// `set_io_output(s)` request builders, shared by the host-level I/O tests.
#pragma once

#include "execution_command_frames.hpp"
#include "execution_host_commands.hpp"
#include "execution_host_config.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::socket_test {

using Value = content_identity::CanonicalValue;
// Only regression bounds for the test's own waits; the product has none.
inline constexpr auto kTestBound = std::chrono::seconds(10);

/// One client connection of a host socket (the ordinary one unless named):
/// one request (its JSON, sent as its ExecutionCommand frame), one answer.
class Client final {
public:
  Client(const std::filesystem::path &run_root, const std::string &json,
         const std::string_view socket_file_name = kSocketFileName)
      : descriptor_(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)) {
    const auto frame = CommandFrameText(json);
    const std::string request(reinterpret_cast<const char *>(frame.data()), frame.size());
    if (descriptor_ < 0)
      throw std::runtime_error("create test client socket");
    const timeval bound{static_cast<time_t>(kTestBound.count()), 0};
    ::setsockopt(descriptor_, SOL_SOCKET, SO_RCVTIMEO, &bound, sizeof(bound));
    const auto path = (run_root / std::string(socket_file_name)).string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    if (::connect(descriptor_, reinterpret_cast<sockaddr *>(&address),
                  sizeof(address)) != 0 ||
        ::send(descriptor_, request.data(), request.size(), MSG_NOSIGNAL) !=
            static_cast<ssize_t>(request.size()))
      throw std::runtime_error("send test request");
  }
  ~Client() { ::close(descriptor_); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  /// The answer's JSON view (its ExecutionReply frame, verified), or empty
  /// when the host closed the connection without one (or the test bound
  /// passed).
  [[nodiscard]] std::string Answer() const {
    std::array<char, 65536> buffer{};
    const auto count = ::recv(descriptor_, buffer.data(), buffer.size(), 0);
    if (count <= 0) return {};
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(buffer.data()),
                                   static_cast<std::size_t>(count));
    if (!link::ExecutionReplyBufferHasIdentifier(buffer.data()) ||
        !link::VerifyExecutionReplyBuffer(verifier))
      throw std::runtime_error("the host's answer is not a verified ExecutionReply");
    return link::json_view::MessageToJson(
        "ExecutionReply", reinterpret_cast<const std::uint8_t *>(buffer.data()));
  }

private:
  int descriptor_;
};

inline std::string SetOutput(const std::string &signal) {
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value(std::string(kCommandApiVersion))},
      {"command", Value("set_io_output")},
      {"request", Value(Value::Object{{"origin", Value("program")},
                                      {"signal_id", Value("plc/" + signal)},
                                      {"value", Value(true)}})}}));
}

/// A Program write carrying its node's `automatic_retries` and `anomaly_reactions`.
inline std::string SetOutputWithOptions(const std::string &signal, const double retries, Value reactions) {
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value(std::string(kCommandApiVersion))},
      {"command", Value("set_io_output")},
      {"request", Value(Value::Object{{"automatic_retries", Value(retries)},
                                      {"origin", Value("program")},
                                      {"reactions", std::move(reactions)},
                                      {"signal_id", Value("plc/" + signal)},
                                      {"value", Value(true)}})}}));
}

inline std::string SetOutputs(const std::vector<std::string> &signals) {
  Value::Array outputs;
  for (const auto &signal : signals)
    outputs.emplace_back(Value::Object{{"signal_id", Value(signal)}, {"value", Value(true)}});
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value(std::string(kCommandApiVersion))},
      {"command", Value("set_io_outputs")},
      {"request", Value(Value::Object{{"origin", Value("program")}, {"outputs", Value(std::move(outputs))}})}}));
}

inline bool Succeeded(const std::string &answer) {
  return answer.find("\"ok\":true") != std::string::npos &&
         answer.find("\"outcome\":\"succeeded\"") != std::string::npos;
}

inline bool RefusedWith(const std::string &answer, const std::string &code) {
  return answer.find("\"ok\":false") != std::string::npos &&
         answer.find("\"code\":\"" + code + "\"") != std::string::npos;
}

/// A Program write of `signal_id` ("<component>/<output>") to `value`, with the
/// node's optional `automatic_retries` and `anomaly_reactions`.
inline std::string SetIoOutput(const std::string &signal_id, const bool value,
                               std::optional<Value> reactions = {},
                               std::optional<double> retries = {}) {
  Value::Object request{{"origin", Value("program")}, {"signal_id", Value(signal_id)}, {"value", Value(value)}};
  if (reactions) request.emplace_back("reactions", std::move(*reactions));
  if (retries) request.emplace_back("automatic_retries", Value(*retries));
  std::sort(request.begin(), request.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value(std::string(kCommandApiVersion))},
      {"command", Value("set_io_output")},
      {"request", Value(std::move(request))}}));
}

} // namespace manyforge::roboplan_backend::host_detail::socket_test
