// F17, the scene revision fact, as the Manager's command lane pushes it on
// L2 (scene_revision_fact_internal.hpp; contract §4, R8): over a real link,
// the receiver served on its own thread and the engine's end connected as
// the engine connects. Waits are bounded waits on the link's frames, never
// sleeps.

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include "../src/scene_revision_fact_internal.hpp"
#include "manyforge_headless/gateway_core.hpp"

namespace {

namespace el = manyforge::engine_link;
namespace core = manyforge::core;
using manyforge::content_identity::CanonicalValue;
using manyforge::headless::detail::SceneRevisionFact;
using Object = CanonicalValue::Object;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::string_view kStart = "00000000000000b2";

template <typename T>
class Inbox {
 public:
  void Push(T value) {
    {
      const std::lock_guard lock(mutex_);
      items_.push_back(std::move(value));
    }
    ready_.notify_all();
  }
  std::optional<T> Pop() {
    std::unique_lock lock(mutex_);
    if (!ready_.wait_for(lock, kBound, [this] { return !items_.empty(); }))
      return std::nullopt;
    T value = std::move(items_.front());
    items_.pop_front();
    return value;
  }

 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<T> items_;
};

core::ProjectionRevisionDTO Revision(const std::uint64_t revision_id) {
  const std::string digest = "sha256:" + std::string(64U, 'a');
  return {core::RetainedBundleId(std::string("bundle")),
          core::GraphRevision(std::string("graph")),
          core::SceneRevision{core::SceneId(digest), revision_id,
                              core::ContentDigest(digest)}};
}

const CanonicalValue &Member(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name) return value;
  throw std::runtime_error("missing " + std::string(name));
}

// The projection revision object F17 carries for Revision(revision_id): the
// members a scene commit's `expected_projection_revision` names (contract §4).
CanonicalValue ProjectionObject(const std::uint64_t revision_id) {
  const std::string digest = "sha256:" + std::string(64U, 'a');
  return CanonicalValue(Object{
      {"graph_revision", CanonicalValue(std::string("graph"))},
      {"retained_bundle_id", CanonicalValue(std::string("bundle"))},
      {"scene_revision",
       CanonicalValue(Object{
           {"content_hash", CanonicalValue(digest)},
           {"revision_id", CanonicalValue(static_cast<double>(revision_id))},
           {"scene_id", CanonicalValue(digest)},
       })},
  });
}

class SceneRevisionFactTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "scene-fact-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    root_ = std::filesystem::canonical(pattern);
    ASSERT_EQ(::chmod(root_.c_str(), 0700), 0);
    listener_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    const auto path = (root_ / std::string(el::kManagerEngineSocketName)).string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    ASSERT_EQ(::bind(listener_, reinterpret_cast<const sockaddr *>(&address),
                     sizeof(address)),
              0);
    ASSERT_EQ(::chmod(path.c_str(), 0600), 0);
    ASSERT_EQ(::listen(listener_, 4), 0);
  }
  void TearDown() override {
    if (serving_.joinable()) {
      serving_.request_stop();
      serving_.join();
    }
    ::close(listener_);
    std::filesystem::remove_all(root_);
  }

  /// The receiver's serving thread, as the Manager's lane serves it.
  void Serve() {
    serving_ = std::jthread([this](const std::stop_token stop) {
      receiver_.Run(listener_, stop);
    });
  }

  [[nodiscard]] int Connect() const {
    return manyforge::headless::gateway::PinnedRunRoot(root_).Connect(
        el::kManagerEngineSocketName, 2000ms);
  }

  std::filesystem::path root_;
  int listener_{-1};
  Inbox<el::Request> requests_;
  el::EngineLinkReceiver receiver_{
      el::kManagerReceiver, std::string(kStart),
      [this](el::Request request) { requests_.Push(std::move(request)); }};
  std::jthread serving_;
};

// R8: the fact for an engine commit precedes the commit's result; an
// unchanged revision pushes nothing. The fact is state only (OD-424).
TEST_F(SceneRevisionFactTest, ACommitsRevisionReachesTheEngineBeforeItsResult) {
  Serve();
  Inbox<el::ReceiverFrame> frames;
  el::EngineLink engine(Connect(), el::kManagerLink, std::string(kStart),
                        el::EngineLink::Handlers{
                            [&](el::ReceiverFrame frame) { frames.Push(std::move(frame)); },
                            [](el::LinkClosed) {}});
  const auto sent = engine.Send(el::Request{0U, 3U, std::nullopt,
                                            Object{{"kind", CanonicalValue("scene")}},
                                            "scene_commit", Object{}});
  ASSERT_EQ(sent.index(), 0U);
  const auto commit = std::get<std::uint64_t>(sent);
  ASSERT_TRUE(requests_.Pop().has_value());  // The link is held.

  SceneRevisionFact fact;
  EXPECT_TRUE(fact.Push(receiver_, Revision(4U), {}));
  EXPECT_FALSE(fact.Push(receiver_, Revision(4U), {}));
  EXPECT_TRUE(fact.Push(receiver_, Revision(5U), {}));
  ASSERT_TRUE(receiver_.SendResult(commit, Object{{"replay_status", CanonicalValue("accepted_new")}}));
  EXPECT_TRUE(fact.Push(receiver_, Revision(6U), {}));

  const auto expect_fact = [&](const double revision) {
    const auto frame = frames.Pop();
    ASSERT_TRUE(frame.has_value());
    const auto *pushed = std::get_if<el::Fact>(&*frame);
    ASSERT_NE(pushed, nullptr);
    EXPECT_EQ(pushed->fact, el::kFactSceneRevision);
    EXPECT_TRUE(pushed->subject.empty());
    EXPECT_EQ(Member(pushed->value, "scene_revision_id").as_number(), revision);
    EXPECT_EQ(Member(pushed->value, "projection_revision"),
              ProjectionObject(static_cast<std::uint64_t>(revision)));
  };
  expect_fact(4.0);
  expect_fact(5.0);
  const auto result = frames.Pop();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(std::get_if<el::Result>(&*result), nullptr);
  EXPECT_EQ(std::get<el::Result>(*result).request_id, commit);
  expect_fact(6.0);
  engine.Close();
}

// Before the engine's hello no link is held: the fact is not taken and not
// recorded as pushed, so the same revision goes out once a link is held.
TEST_F(SceneRevisionFactTest, ARevisionNotTakenBeforeTheHelloIsPushedOnceTheLinkIsHeld) {
  SceneRevisionFact fact;
  EXPECT_FALSE(fact.Push(receiver_, Revision(7U), {}));
  Serve();
  Inbox<el::ReceiverFrame> frames;
  el::EngineLink engine(Connect(), el::kManagerLink, std::string(kStart),
                        el::EngineLink::Handlers{
                            [&](el::ReceiverFrame frame) { frames.Push(std::move(frame)); },
                            [](el::LinkClosed) {}});
  ASSERT_EQ(engine.Send(el::Request{0U, std::nullopt, std::nullopt,
                                    Object{{"kind", CanonicalValue("scene")}},
                                    "scene_owner_read", Object{}})
                .index(),
            0U);
  ASSERT_TRUE(requests_.Pop().has_value());
  EXPECT_TRUE(fact.Push(receiver_, Revision(7U), {}));
  const auto frame = frames.Pop();
  ASSERT_TRUE(frame.has_value());
  const auto *pushed = std::get_if<el::Fact>(&*frame);
  ASSERT_NE(pushed, nullptr);
  EXPECT_EQ(Member(pushed->value, "scene_revision_id").as_number(), 7.0);
  EXPECT_EQ(Member(pushed->value, "projection_revision"), ProjectionObject(7U));
  engine.Close();
}

TEST(SceneRevisionValue, IsTheContractsFields) {
  const std::string digest = "sha256:" + std::string(64U, 'a');
  const el::ProjectionRevisionFields projection{
      .retained_bundle_id = "bundle",
      .graph_revision = "graph",
      .scene_id = digest,
      .content_hash = digest,
      .revision_id = 9U,
  };
  EXPECT_EQ(el::SceneRevisionValue(9U, projection, {}),
            (Object{{"attachments", CanonicalValue(CanonicalValue::Array{})},
                    {"projection_revision", ProjectionObject(9U)},
                    {"scene_revision_id", CanonicalValue(9.0)}}));
}

// F17 carries the scene's carried-object attachments (what a detach names),
// ordered by scene resource.
TEST(SceneRevisionValue, CarriesTheAttachmentsADetachNames) {
  const std::string digest = "sha256:" + std::string(64U, 'a');
  const el::ProjectionRevisionFields projection{
      .retained_bundle_id = "bundle",
      .graph_revision = "graph",
      .scene_id = digest,
      .content_hash = digest,
      .revision_id = 9U,
  };
  const el::SceneAttachmentFields rows[] = {
      {"carried-object:b", "rev-b", "box_b", "arm", "tcp"},
      {"carried-object:a", "rev-a", "box_a", "arm", "tcp"},
  };
  const Object value = el::SceneRevisionValue(9U, projection, rows);
  const auto &attachments = Member(value, "attachments").as_array();
  ASSERT_EQ(attachments.size(), 2U);
  EXPECT_EQ(attachments[0], CanonicalValue(Object{
                                {"carried_object_attachment_id", CanonicalValue("carried-object:a")},
                                {"carried_object_attachment_revision", CanonicalValue("rev-a")},
                                {"command_target_id", CanonicalValue("tcp")},
                                {"controllable_component_id", CanonicalValue("arm")},
                                {"scene_resource_id", CanonicalValue("box_a")}}));
  EXPECT_EQ(Member(attachments[1].as_object(), "scene_resource_id"), CanonicalValue("box_b"));
}

}  // namespace
