#pragma once

// The engine's end of an engine link in tests (engine_link_connection.hpp):
// a raw connection in a private temporary root, connected through the
// gateway's PinnedRunRoot as the engine connects, that writes and reads
// typed frames with the generated encoders and the link layer's framing.
// Waits are bounded poll waits on the link's own events, never sleeps.
// Shared by test_engine_link.cpp (L1, L2) and test_model_receiver_answers.cpp
// (L3).

#include <gtest/gtest.h>

#include <sys/stat.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include "manyforge_headless/gateway_core.hpp"

namespace engine_link_peer {

using namespace std::chrono_literals;

inline constexpr auto kBound = 5000ms;
inline constexpr std::string_view kStart = "00000000000000a1";

/// The engine's owner-route bound in its hello: the receiver sizes its
/// writer's frame slots from it (routes x 2: `accepted` + `result`; OD-470
/// (bp) 145); with none it can queue no answer.
inline constexpr std::uint32_t kOwnerRoutes = 4U;

/// A private (0700) temporary run root per test; the engine's connect into it.
class EngineLinkTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string pattern = (std::filesystem::temp_directory_path() / "engine-link-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    root_ = std::filesystem::canonical(pattern);
    ASSERT_EQ(::chmod(root_.c_str(), 0700), 0);
  }
  void TearDown() override { std::filesystem::remove_all(root_); }

  /// The engine's connect, as the engine makes it.
  [[nodiscard]] int Connect(const std::string_view leaf) const {
    return manyforge::headless::gateway::PinnedRunRoot(root_).Connect(leaf, 2000ms);
  }

  std::filesystem::path root_;
};

/// One frame of root `RootIn` holding `value` as its `kind`, through the
/// generated encoder.
template <class RootIn, class Kind>
std::string Encoded(const std::size_t bytes, const std::size_t offsets, const char *identifier,
                    const Kind kind, const void *value) {
  manyforge::link::Encoder encoder(bytes, offsets, false);
  encoder.Begin();
  // Found by argument lookup at instantiation: the generated encoders
  // may be included after this header.
  const auto root = Encode(encoder, RootIn{manyforge::link::UnionIn<Kind>{kind, value}});
  EXPECT_FALSE(encoder.failed());
  const auto finished = encoder.Finish(root, identifier);
  return std::string(reinterpret_cast<const char *>(finished.data()), finished.size());
}

/// The next message of a raw connection (at most `bound` bytes), within the
/// wait bound.
inline std::optional<std::string> ReadRaw(const int fd,
                                          const std::size_t bound = manyforge::engine_link::kMaximumHostFrameBytes) {
  namespace ps = manyforge::private_stream;
  std::string message;
  bool over = false;
  const auto read = ps::ReadMessage(fd, -1, message, bound, over, ps::FramingClock::now() + kBound);
  if (read != ps::PacketRead::kLast)
    return std::nullopt;
  return message;
}

inline void SendRaw(const int fd, const std::string &bytes) {
  namespace ps = manyforge::private_stream;
  EXPECT_EQ(ps::SendMessage(fd, -1, bytes, manyforge::engine_link::kMaximumEngineFrameBytes,
                            ps::FramingClock::now() + kBound),
            ps::MessageSent::kSent);
}

}  // namespace engine_link_peer
