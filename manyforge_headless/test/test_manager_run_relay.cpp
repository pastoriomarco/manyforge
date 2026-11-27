// The Manager's run relay to the Program engine (S1.10, OD-416: M1 and M2),
// over real sockets: a fake engine serves program-command.sock and
// program-status.sock, Headless's side is the ProgramRunnerLink aimed at the
// Manager's sockets. Ported from the start-run rows of
// manyforge_headless_api/tests/test_app.py and the link rows of
// test_program_runner_client.py.

#include "manager_run_relay_internal.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_deployment/artifact_codec.hpp>

#include <gtest/gtest.h>

#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>

namespace manyforge::headless::detail {
namespace {

using namespace std::chrono_literals;
using content_identity::CanonicalValue;

class TemporaryRoot final {
 public:
  TemporaryRoot() {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "mf-run-relay-XXXXXX").string();
    const char *made = ::mkdtemp(pattern.data());
    if (made == nullptr) throw std::runtime_error("mkdtemp failed");
    path_ = made;
    ::chmod(path_.c_str(), 0700);
  }
  ~TemporaryRoot() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

CanonicalValue Parse(const std::string &bytes) {
  return deployment::parse_strict_json_model_yaml(bytes).root();
}

std::string Request(const std::string &command) {
  return "{\"api_version\":\"manyforge.program_command.v1\",\"command\":\"" +
         command + "\",\"request\":{\"scale\":1.0}}";
}

gateway::ProgramRunnerLink HeadlessLink(const std::filesystem::path &root) {
  return gateway::ProgramRunnerLink(root, 2000ms, gateway::kManagerRunSocketName,
                                    gateway::kManagerRunStatusSocketName);
}

TEST(ManagerRunRelay, RelaysARequestAndItsReplyUnchanged) {
  const TemporaryRoot root;
  gateway::ProgramCommandServer engine(root.path());
  engine.Start();
  ManagerRunRelay relay(root.path(), 2000ms,
                        [](std::string_view, const gateway::ProgramRunnerLink &) {
                          return std::optional<std::string>();
                        });
  relay.Start();
  const auto link = HeadlessLink(root.path());
  std::string reply;
  std::thread caller([&] { reply = link.Call(Request("cycle_status")); });
  const auto request = engine.Next(10s);
  ASSERT_TRUE(request.has_value());
  // The bytes reach the engine as Headless sent them (floats stay floats).
  EXPECT_EQ(request->bytes, Request("cycle_status"));
  const std::string answer =
      "{\"api_version\":\"manyforge.program_command_response.v2\",\"ok\":true,"
      "\"value\":{\"scale\":1.0}}";
  engine.Reply(request->token, answer);
  caller.join();
  EXPECT_EQ(reply, answer);
  relay.Close();
  engine.Close();
}

TEST(ManagerRunRelay, ARefusedRunStartNeverReachesTheEngine) {
  const TemporaryRoot root;
  gateway::ProgramCommandServer engine(root.path());
  engine.Start();
  std::atomic<int> checked{0};
  ManagerRunRelay relay(
      root.path(), 2000ms,
      [&](std::string_view request, const gateway::ProgramRunnerLink &) {
        ++checked;
        EXPECT_EQ(std::string(request), Request("start_run"));
        return std::optional(ProgramCommandRefusal(
            "program_run_applied_selection_stale",
            "Applied Program changed before Run admission", {},
            kRunStartRefusalProducer));
      });
  relay.Start();
  const auto reply = Parse(HeadlessLink(root.path()).Call(Request("start_run")));
  EXPECT_EQ(checked.load(), 1);
  EXPECT_FALSE(reply.find_object_member("ok")->as_bool());
  const auto &error = *reply.find_object_member("error");
  EXPECT_EQ(error.find_object_member("code")->as_string(),
            "program_run_applied_selection_stale");
  EXPECT_EQ(error.find_object_member("producer")->as_string(), "manager");
  EXPECT_FALSE(engine.Next(50ms).has_value());
  relay.Close();
  engine.Close();
}

TEST(ManagerRunRelay, AnAbsentEngineIsUnavailableWithItsCause) {
  const TemporaryRoot root;
  ManagerRunRelay relay(root.path(), 200ms,
                        [](std::string_view, const gateway::ProgramRunnerLink &) {
                          return std::optional<std::string>();
                        });
  relay.Start();
  const auto reply = Parse(HeadlessLink(root.path()).Call(Request("runs")));
  const auto &error = *reply.find_object_member("error");
  EXPECT_EQ(error.find_object_member("code")->as_string(),
            "program_runner_unavailable");
  EXPECT_EQ(error.find_object_member("producer")->as_string(), "program_runner");
  EXPECT_EQ(error.find_object_member("details")
                ->find_object_member("transport_error")
                ->as_string(),
            "connect_failed");
  relay.Close();
}

TEST(ManagerRunStatusRelay, RelaysFramesWithTheirBytesAndClass) {
  const TemporaryRoot root;
  gateway::ProgramStatusPublisher engine(root.path());
  engine.Start();
  engine.Publish("{\"b\":1.0,\"a\":\"x\"}", true);
  ManagerRunStatusRelay relay(root.path(), 2000ms);
  relay.Start();
  const auto link = HeadlessLink(root.path());
  auto subscription = link.SubscribeStatus();
  // The first subscriber finds the state unread and asks for it: the relay
  // subscribes to the engine and publishes its newest frame.
  std::optional<std::string> frame;
  for (int attempt = 0; attempt < 100 && !frame.has_value(); ++attempt) {
    try {
      frame = subscription->Next(100ms);
    } catch (const gateway::GatewayError &) {
      subscription = link.SubscribeStatus();
    }
  }
  ASSERT_TRUE(frame.has_value());
  const auto split = SplitStatusFrame(*frame);
  ASSERT_TRUE(split.has_value());
  EXPECT_EQ(split->program_cycle, "{\"b\":1.0,\"a\":\"x\"}");
  EXPECT_TRUE(split->critical);
  const auto newest = relay.Load();
  ASSERT_NE(newest.program_cycle, nullptr);
  EXPECT_EQ(*newest.program_cycle, "{\"b\":1.0,\"a\":\"x\"}");
  subscription->Close();
  relay.Close();
  engine.Close();
}

TEST(ManagerRunStatusRelay, SplitsOnlyFrames) {
  EXPECT_FALSE(SplitStatusFrame("{\"api_version\":\"x\",\"type\":\"error\"}").has_value());
  const std::string frame =
      "{\"api_version\":\"" + std::string(gateway::kProgramStatusStreamApiVersion) +
      "\",\"frame\":{\"event_class\":\"node_progress\",\"program_cycle\":"
      "{\"schema_version\":\"inner\"},\"schema_version\":\"" +
      std::string(gateway::kProgramControlStateSchema) +
      "\",\"server_sequence\":\"12\"},\"type\":\"frame\"}";
  const auto split = SplitStatusFrame(frame);
  ASSERT_TRUE(split.has_value());
  EXPECT_FALSE(split->critical);
  EXPECT_EQ(split->program_cycle, "{\"schema_version\":\"inner\"}");
}

}  // namespace
}  // namespace manyforge::headless::detail
