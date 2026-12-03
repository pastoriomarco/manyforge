// The model receiver's end of L3 (model_receiver_link.hpp; S2.6): real
// SEQPACKET sockets in a private temporary root, the engine's end from the
// same link library (kModelReceiverLink), connected through the gateway's
// PinnedRunRoot. Waits are bounded waits on the link's own events, never
// sleeps.

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <variant>

#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/model_receiver_link.hpp"

namespace {

namespace el = manyforge::engine_link;
namespace gw = manyforge::headless::gateway;
using manyforge::content_identity::CanonicalValue;
using manyforge::headless::ModelReceiverServer;
using Object = CanonicalValue::Object;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::string_view kStart = "00000000000000b2";

class Frames {
 public:
  void Push(el::ReceiverFrame frame) {
    {
      const std::lock_guard lock(mutex_);
      frames_.push_back(std::move(frame));
    }
    ready_.notify_all();
  }
  std::optional<el::ReceiverFrame> Pop() {
    std::unique_lock lock(mutex_);
    if (!ready_.wait_for(lock, kBound, [this] { return !frames_.empty(); }))
      return std::nullopt;
    auto frame = std::move(frames_.front());
    frames_.pop_front();
    return frame;
  }

 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<el::ReceiverFrame> frames_;
};

class Root {
 public:
  Root() {
    std::string pattern = (std::filesystem::temp_directory_path() / "mf-l3-XXXXXX").string();
    path_ = ::mkdtemp(pattern.data());
    ::chmod(path_.c_str(), 0700);
  }
  ~Root() { std::filesystem::remove_all(path_); }
  [[nodiscard]] const std::filesystem::path &path() const { return path_; }

 private:
  std::filesystem::path path_;
};

el::Request ModelRequest(std::string command, Object members) {
  el::Request request;
  request.program_run_id = 7U;
  request.node = el::NodeAddress{"query", 3U};
  request.element = {{"kind", CanonicalValue("model")}};
  request.command = std::move(command);
  request.members = std::move(members);
  return request;
}

struct Rig {
  Rig() : server(root.path(), std::string(kStart)) {
    const gw::PinnedRunRoot pinned(root.path(), "model_receiver_connection_lost");
    el::EngineLink::Handlers handlers;
    handlers.frame = [this](el::ReceiverFrame frame) { frames.Push(std::move(frame)); };
    handlers.closed = [](el::LinkClosed) {};
    engine.emplace(pinned.Connect(el::kModelReceiverSocketName, 10000ms), el::kModelReceiverLink,
                   std::string(kStart), std::move(handlers));
  }
  Root root;
  ModelReceiverServer server;
  Frames frames;
  std::optional<el::EngineLink> engine;
};

TEST(ModelReceiverLink, ARequestReachesTheReceiverAndItsResultTheEngine) {
  Rig rig;
  const auto sent = rig.engine->Send(
      ModelRequest("assistant.query_model", {{"parameters", CanonicalValue(Object{})}}));
  ASSERT_TRUE(std::holds_alternative<std::uint64_t>(sent));
  const auto request = rig.server.Next(kBound);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->command, "assistant.query_model");
  EXPECT_EQ(request->program_run_id, 7U);
  EXPECT_EQ(request->node->node_attempt_id, 3U);
  ASSERT_TRUE(rig.server.SendResult(request->request_id,
                                    {{"output", CanonicalValue("sphere_part")},
                                     {"metadata", CanonicalValue(Object{})}}));
  const auto frame = rig.frames.Pop();
  ASSERT_TRUE(frame.has_value());
  const auto &result = std::get<el::Result>(*frame);
  EXPECT_EQ(result.request_id, std::get<std::uint64_t>(sent));
  ASSERT_TRUE(result.ok());
}

TEST(ModelReceiverLink, ARefusalCarriesItsCodeDetailsAndTheReceiversProducer) {
  Rig rig;
  static_cast<void>(rig.engine->Send(ModelRequest("assistant.query_model", {})));
  const auto request = rig.server.Next(kBound);
  ASSERT_TRUE(request.has_value());
  ASSERT_TRUE(rig.server.SendRefusal(
      request->request_id,
      el::LinkError{"model_request_timeout", "model request timed out",
                    {{"authored_failure_policy", CanonicalValue("pause_for_operator")}},
                    "model_receiver"}));
  const auto frame = rig.frames.Pop();
  ASSERT_TRUE(frame.has_value());
  const auto &error = std::get<el::LinkError>(std::get<el::Result>(*frame).outcome);
  EXPECT_EQ(error.code, "model_request_timeout");
  EXPECT_EQ(error.producer, "model_receiver");
  EXPECT_EQ(error.details.size(), 1U);
}

TEST(ModelReceiverLink, AnotherElementIsRefusedAtOnceAndNeverQueued) {
  Rig rig;
  auto request = ModelRequest("simulation_step", {});
  request.element = {{"kind", CanonicalValue("simulator")}};
  static_cast<void>(rig.engine->Send(std::move(request)));
  const auto frame = rig.frames.Pop();
  ASSERT_TRUE(frame.has_value());
  EXPECT_EQ(std::get<el::LinkError>(std::get<el::Result>(*frame).outcome).code,
            "model_receiver_request_invalid");
  EXPECT_FALSE(rig.server.Next(0ms).has_value());
}

TEST(ModelReceiverLink, ASecondReceiverInTheSameRootIsRefusedTyped) {
  Root root;
  ModelReceiverServer first(root.path(), std::string(kStart));
  try {
    ModelReceiverServer second(root.path(), std::string(kStart));
    FAIL() << "a second receiver bound the socket";
  } catch (const gw::GatewayError &error) {
    EXPECT_EQ(error.code(), "model_receiver_socket_unavailable");
  }
}

TEST(ModelReceiverLink, NextReturnsNothingOnceClosedAndAnswersAreDropped) {
  Rig rig;
  rig.server.Close();
  EXPECT_FALSE(rig.server.Next(0ms).has_value());
  EXPECT_FALSE(std::filesystem::exists(rig.root.path() / el::kModelReceiverSocketName));
}

}  // namespace
