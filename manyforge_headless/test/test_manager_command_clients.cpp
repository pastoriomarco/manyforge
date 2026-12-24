// SX-3021: the Manager command socket's one-shot clients hold a fixed number
// of slots; one beyond is answered busy and closed, a released slot admits
// the next, and a full descriptor table pauses accepting without ending it.
#include "../src/manager_command_clients.hpp"

#include <gtest/gtest.h>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_headless/gateway_core.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::headless::detail {
namespace {

constexpr std::string_view kBusy = "manager_command_lane_busy";

class Descriptor final {
 public:
  explicit Descriptor(const int value = -1) noexcept : value_(value) {}
  ~Descriptor() {
    if (value_ >= 0) ::close(value_);
  }
  Descriptor(Descriptor &&other) noexcept : value_(std::exchange(other.value_, -1)) {}
  Descriptor &operator=(Descriptor &&other) noexcept {
    std::swap(value_, other.value_);
    return *this;
  }
  Descriptor(const Descriptor &) = delete;
  Descriptor &operator=(const Descriptor &) = delete;
  [[nodiscard]] int get() const noexcept { return value_; }

 private:
  int value_;
};

class CommandClientsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char pattern[] = "/tmp/mf-command-clients-XXXXXX";
    ASSERT_NE(::mkdtemp(pattern), nullptr);
    root_ = pattern;
    path_ = (root_ / "manager-command.sock").string();
    listening_ = Descriptor(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    ASSERT_GE(listening_.get(), 0);
    const auto address = Address();
    ASSERT_EQ(::bind(listening_.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listening_.get(), 16), 0);
  }
  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove_all(root_, ignored);
  }
  [[nodiscard]] sockaddr_un Address() const {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path_.c_str(), path_.size() + 1U);
    return address;
  }
  /// A client that connected and sent its request.
  [[nodiscard]] Descriptor Connect() const {
    Descriptor client(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    const auto address = Address();
    EXPECT_EQ(::connect(client.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)), 0);
    EXPECT_EQ(::send(client.get(), "{}", 2U, MSG_NOSIGNAL), 2);
    return client;
  }
  /// The answer the client reads (empty: the connection closed without one).
  [[nodiscard]] static std::string Answer(const Descriptor &client) {
    std::array<char, 4096> buffer{};
    const auto count = ::recv(client.get(), buffer.data(), buffer.size(), MSG_DONTWAIT);
    return count > 0 ? std::string(buffer.data(), static_cast<std::size_t>(count)) : std::string{};
  }
  [[nodiscard]] AcceptedCommandClient Accept(CommandClientSlots &slots) const {
    return AcceptCommandClient(listening_.get(), slots, [](const int client) {
      static_cast<void>(::send(client, kBusy.data(), kBusy.size(), MSG_NOSIGNAL | MSG_DONTWAIT));
    });
  }

  std::filesystem::path root_;
  std::string path_;
  Descriptor listening_;
};

TEST(CommandClientCapacity, IsHalfTheDescriptorsLeftUnderTheCeiling) {
  EXPECT_EQ(CommandClientCapacity(1024U, 60U, 40U), 462U);
  // A container's limit counts only up to the Manager's own ceiling.
  EXPECT_EQ(CommandClientCapacity(1048576U, 96U, 40U), (kManagerDescriptorCeiling - 136U) / 2U);
  // None left: refused at configuration (OD-529: the declared bounds of the
  // other descriptor users with the standing ones reach the ceiling).
  EXPECT_EQ(CommandClientCapacity(100U, 80U, 40U), 0U);
  EXPECT_EQ(CommandClientCapacity(4096U, 96U, 4000U), 0U);
  EXPECT_THROW(CommandClientSlots(0U), core::ProblemError);
}

TEST_F(CommandClientsTest, OneBeyondTheSlotsIsAnsweredBusyAndAReleasedSlotAdmitsTheNext) {
  CommandClientSlots slots(2U);
  auto first = Connect();
  auto second = Connect();
  auto third = Connect();
  std::vector<AcceptedCommandClient> held;
  for (int index = 0; index < 2; ++index) {
    held.push_back(Accept(slots));
    ASSERT_EQ(held.back().end, CommandAcceptEnd::kAdmitted);
  }
  EXPECT_EQ(slots.held(), 2U);
  // The third: answered busy and closed at once, never held.
  EXPECT_EQ(Accept(slots).end, CommandAcceptEnd::kBusy);
  EXPECT_EQ(Answer(third), kBusy);
  EXPECT_EQ(slots.held(), 2U);
  // A client closed: its slot is released and the release is signalled.
  ::close(held.front().client);
  held.front().slot.Release();
  EXPECT_EQ(slots.held(), 1U);
  pollfd released{slots.released_fd(), POLLIN, 0};
  ASSERT_EQ(::poll(&released, 1U, 0), 1);
  slots.TakeReleased();
  // The lane keeps serving: the next client is admitted.
  auto fourth = Connect();
  auto admitted = Accept(slots);
  EXPECT_EQ(admitted.end, CommandAcceptEnd::kAdmitted);
  EXPECT_EQ(slots.held(), 2U);
  ::close(admitted.client);
  ::close(held.back().client);
}

// BX-63: the busy answer takes at most the one request a one-shot client
// sends, without waiting: a client that already closed (its end reads as zero
// bytes, forever) or sends more never holds the listener; the answer it sent
// is read after the reset its close causes.
TEST_F(CommandClientsTest, ABusyAnswerToAClosedOrRefillingClientNeverHoldsTheListener) {
  using namespace std::chrono_literals;
  CommandClientSlots slots(1U);
  auto holder = Connect();
  auto held = Accept(slots);
  ASSERT_EQ(held.end, CommandAcceptEnd::kAdmitted);
  // Closed after its request.
  static_cast<void>(Connect());
  auto closed = std::async(std::launch::async, [&] { return Accept(slots).end; });
  ASSERT_EQ(closed.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(closed.get(), CommandAcceptEnd::kBusy);
  // Two packets beyond its request stay unread: the close resets the
  // connection, and the busy answer is read after the reset.
  auto refilling = Connect();
  for (int packet = 0; packet < 2; ++packet)
    ASSERT_EQ(::send(refilling.get(), "{}", 2U, MSG_NOSIGNAL), 2);
  EXPECT_EQ(Accept(slots).end, CommandAcceptEnd::kBusy);
  std::array<char, 64> buffer{};
  ASSERT_LT(::recv(refilling.get(), buffer.data(), buffer.size(), MSG_DONTWAIT), 0);
  EXPECT_EQ(errno, ECONNRESET);
  EXPECT_EQ(Answer(refilling), kBusy);
  ::close(held.client);
}

TEST_F(CommandClientsTest, AFullDescriptorTablePausesAcceptingAndNeverEndsIt) {
  CommandClientSlots slots(4U);
  auto client = Connect();
  rlimit saved{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &saved), 0);
  rlimit lowered = saved;
  // No descriptor left above the ones open now.
  lowered.rlim_cur = OpenDescriptorCount();
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &lowered), 0);
  const auto full = Accept(slots);
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &saved), 0);
  EXPECT_EQ(full.end, CommandAcceptEnd::kOutOfDescriptors);
  EXPECT_EQ(full.error, EMFILE);
  EXPECT_EQ(slots.held(), 0U);
  // OD-529: the Manager section's fault for it.
  EXPECT_EQ(content_identity::canonical_json(ManagerDescriptorsExhaustedFault(full.error)),
            R"({"code":"manager_descriptors_exhausted","details":{},"producer":"","reason":"process_descriptor_limit"})");
  EXPECT_EQ(content_identity::canonical_json(ManagerDescriptorsExhaustedFault(ENFILE)),
            R"({"code":"manager_descriptors_exhausted","details":{},"producer":"","reason":"system_descriptor_limit"})");
  // The connection waited in the backlog and is admitted once a descriptor
  // is free.
  const auto admitted = Accept(slots);
  EXPECT_EQ(admitted.end, CommandAcceptEnd::kAdmitted);
  ::close(admitted.client);
}


// C21: a Manager that answers busy and closes with the request unread resets
// the connection; the reset is reported before the answer it sent first,
// which the gateway reads on, so its caller sees `manager_command_lane_busy`,
// not a transport failure. Whether the close lands before the gateway's read
// is the scheduler's choice, so the exchange is repeated.
TEST_F(CommandClientsTest, TheGatewayReadsTheBusyAnswerSentBeforeTheReset) {
  ASSERT_EQ(::chmod(path_.c_str(), 0600), 0);
  const std::string busy =
      R"({"api_version":"manyforge.manager_command_response.v3","error":{"code":"manager_command_lane_busy","details":{},"message":"busy"},"ok":false})";
  const gateway::Gateway gateway(gateway::GatewayConfig{
      std::nullopt, root_, gateway::AttributionTransport::kInternal,
      std::chrono::milliseconds(2000)});
  std::size_t lost = 0U;
  for (int exchange = 0; exchange < 200; ++exchange) {
    std::thread owner([&] {
      pollfd waiting{listening_.get(), POLLIN, 0};
      ASSERT_EQ(::poll(&waiting, 1U, 10000), 1);
      const Descriptor client(::accept4(listening_.get(), nullptr, nullptr, SOCK_CLOEXEC));
      // The request is here and stays unread.
      pollfd request{client.get(), POLLIN, 0};
      ASSERT_EQ(::poll(&request, 1U, 10000), 1);
      EXPECT_EQ(private_stream::SendMessage(client.get(), -1, busy, busy.size() + 1U,
                                            std::nullopt),
                private_stream::MessageSent::kSent);
    });
    std::string answer;
    try {
      answer = content_identity::canonical_json(gateway.Manager("apply_status", {}));
    } catch (const gateway::GatewayError &error) {
      answer = error.code();
    }
    owner.join();
    if (answer != busy) ++lost;
  }
  EXPECT_EQ(lost, 0U);
}

// C21, BX-63: the gateway's exchange with an owner that answers and closes
// with the request unread. A malformed answer ahead of the reset is reported
// as itself (`manager_command_response_invalid`, reason `malformed_packet`:
// OD-518 G-9), never as the reset; an owner that closes without an answer
// ends the call `manager_command_unavailable`, never a wait.
TEST_F(CommandClientsTest, TheGatewayNeverTakesAMalformedAnswerOrAClosedOwnerForAnAnswer) {
  ASSERT_EQ(::chmod(path_.c_str(), 0600), 0);
  const gateway::Gateway gateway(gateway::GatewayConfig{
      std::nullopt, root_, gateway::AttributionTransport::kInternal,
      std::chrono::milliseconds(2000)});
  const std::string reset_text = std::strerror(ECONNRESET);
  for (const bool malformed : {true, false}) {
    for (int exchange = 0; exchange < 50; ++exchange) {
      SCOPED_TRACE(std::string(malformed ? "malformed " : "closed ") + std::to_string(exchange));
      std::thread owner([&] {
        pollfd waiting{listening_.get(), POLLIN, 0};
        ASSERT_EQ(::poll(&waiting, 1U, 10000), 1);
        const Descriptor client(::accept4(listening_.get(), nullptr, nullptr, SOCK_CLOEXEC));
        pollfd request{client.get(), POLLIN, 0};
        ASSERT_EQ(::poll(&request, 1U, 10000), 1);
        // A packet without a valid marker.
        if (malformed) {
          EXPECT_EQ(::send(client.get(), "x{}", 3U, MSG_NOSIGNAL), 3);
        }
      });
      std::optional<gateway::GatewayError> failure;
      try {
        static_cast<void>(gateway.Manager("apply_status", {}));
      } catch (const gateway::GatewayError &error) {
        failure = error;
      }
      owner.join();
      ASSERT_TRUE(failure.has_value());
      if (malformed) {
        EXPECT_EQ(failure->code(), "manager_command_response_invalid");
        ASSERT_TRUE(failure->error().reason.has_value());
        EXPECT_EQ(*failure->error().reason, link::ErrorReason::malformed_packet);
      } else {
        EXPECT_EQ(failure->code(), "manager_command_unavailable");
      }
      if (malformed) {
        EXPECT_EQ(std::string(failure->what()).find(reset_text), std::string::npos)
            << failure->what();
      }
    }
  }
}

}  // namespace
}  // namespace manyforge::headless::detail
