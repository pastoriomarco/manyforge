// The receiver's one queue per connection (OD-470 (bo), (bp), decision 145 A;
// WIRE-SWITCH-042.md §8b) against a real SEQPACKET engine end: frame slots
// from the hello's owner routes, one slot per declared subject, "latest"
// coalescing, "ordered" edges (first-seen, deduplicated, rows, the F18 scope
// first-entry rule), "queued" frames, send order, the link's end on an
// overflow or an undeclared subject after its typed error frame (C21,
// OD-492 S4-B3), and no allocation after configuration
// (C2). Also the hello's owner routes and SetFactEdges' in-place fill.
//
// Determinism: the engine end holds the writer inside one large frame (it
// reads its first packet, then stops reading), so everything published
// meanwhile waits in the queue and is delivered in one pass.

#include "manyforge_private_stream/engine_link.hpp"
#include "manyforge_private_stream/engine_link_connection.hpp"
#include "manyforge_private_stream/packet_framing.hpp"
#include "manyforge_private_stream/private_stream_server.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/execution_command_encode.generated.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l1_values_encode.generated.hpp>

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// --- allocation counter (every operator new of this binary) ---------------------
namespace {
std::atomic<std::size_t> g_allocations{0U};

// Out of line: inlined, GCC sees `malloc` reach `operator delete` and reports a
// mismatch the pairing does not have (test_link_schema_encode.cpp).
[[gnu::noinline]] void *CountedAlloc(std::size_t size) {
  g_allocations.fetch_add(1U, std::memory_order_relaxed);
  if (void *p = std::malloc(size == 0U ? 1U : size)) return p;
  throw std::bad_alloc();
}
[[gnu::noinline]] void *CountedAlloc(std::size_t size, std::align_val_t align) {
  g_allocations.fetch_add(1U, std::memory_order_relaxed);
  const auto a = static_cast<std::size_t>(align);
  if (void *p = std::aligned_alloc(a, (size + a - 1U) & ~(a - 1U))) return p;
  throw std::bad_alloc();
}
}  // namespace

[[gnu::noinline]] void *operator new(std::size_t size) { return CountedAlloc(size); }
[[gnu::noinline]] void *operator new[](std::size_t size) { return CountedAlloc(size); }
[[gnu::noinline]] void *operator new(std::size_t size, std::align_val_t align) { return CountedAlloc(size, align); }
[[gnu::noinline]] void *operator new[](std::size_t size, std::align_val_t align) { return CountedAlloc(size, align); }
[[gnu::noinline]] void operator delete(void *p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void *p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void *p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void *p, std::align_val_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void *p, std::align_val_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void *p, std::size_t, std::align_val_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void *p, std::size_t, std::align_val_t) noexcept { std::free(p); }
// The nothrow forms too: the library takes its temporary buffers with them, and a
// block must be freed by the allocator that gave it.
[[gnu::noinline]] void *operator new(const std::size_t size, const std::nothrow_t &) noexcept {
  try {
    return operator new(size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
[[gnu::noinline]] void *operator new[](const std::size_t size, const std::nothrow_t &tag) noexcept {
  return operator new(size, tag);
}
[[gnu::noinline]] void operator delete(void *block, const std::nothrow_t &) noexcept { operator delete(block); }
[[gnu::noinline]] void operator delete[](void *block, const std::nothrow_t &) noexcept { operator delete(block); }

namespace {

namespace el = manyforge::engine_link;
namespace link = manyforge::link;
namespace ps = manyforge::private_stream;
namespace cat = manyforge::link::catalog;

constexpr std::string_view kStart = "00000000000000a1";
/// Larger than any send buffer the writer's socket can get (at most twice
/// the frame bound it asks for): the writer stays inside this frame until the
/// engine end reads it.
constexpr std::size_t kHoldBytes = 4U * el::kMaximumHostFrameBytes;
constexpr std::size_t kReadLimit = kHoldBytes + el::kMaximumHostFrameBytes;
constexpr auto kPatience = std::chrono::seconds(30);

// --- frames ---------------------------------------------------------------------

/// One L1 fact frame as its producer encodes it: `placeholders` edge entries
/// (every field ~0) and `edge_count = ~0u` for an "ordered" fact, none else.
std::string FactFrame(const link::L1Fact type, const void *fact, const std::uint32_t placeholders) {
  const std::vector<link::FactEdge> edges(placeholders, link::FactEdge(~0U, 0xFFU, ~0U, ~0U));
  link::L1FactFrameIn frame;
  frame.fact = {type, fact};
  frame.edges = {edges.data(), edges.size()};
  frame.edge_count = placeholders == 0U ? 0U : ~std::uint32_t{0U};
  link::L1FrameIn root;
  root.message = {link::L1Message::fact, &frame};
  link::Encoder encoder(64U * 1024U, 1024U, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
  EXPECT_FALSE(bytes.empty());
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

/// One engine request frame (`io_clear_outside_change`) with `request_id`.
std::string RequestFrame(const std::uint64_t request_id) {
  static const link::ClearOutsideChangeCommandIn kBody{"io", "test_signal", {}};
  link::ElementIn element;
  element.component_id = "io";
  element.command_target_id = "test_signal";
  link::L1RequestFrameIn frame;
  frame.request_id = request_id;
  frame.element = &element;
  frame.body = {link::L1Request::io_clear_outside_change, &kBody};
  link::L1FrameIn root;
  root.message = {link::L1Message::request, &frame};
  link::Encoder encoder(64U * 1024U, 1024U, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
  EXPECT_FALSE(bytes.empty());
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

std::string RuleFrame(const std::optional<link::RuleState> state, const bool installed) {
  const link::RuleStateSubjectIn subject{"part_lost"};
  link::RuleStateValueIn value;
  value.state = state;
  value.installed = installed;
  const link::RuleStateFactIn fact{&subject, &value};
  return FactFrame(link::L1Fact::rule_state, &fact, cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U));
}

std::string GripperFrame(const std::uint64_t command_id, const link::GripperCommandState state,
                         const std::optional<bool> grasp_confirmed) {
  const link::GripperStatusSubjectIn subject{"gripper_cmd", "gripper"};
  link::GripperStatusValueIn value;
  value.active_control_configuration_id = "config";
  value.command_id = command_id;
  value.generation = 1U;
  value.grasp_confirmed = grasp_confirmed;
  value.source_epoch = "epoch";
  value.source_id = "source";
  value.source_revision = "r1";
  value.state = state;
  const link::GripperStatusFactIn fact{&subject, &value};
  return FactFrame(link::L1Fact::gripper_status, &fact,
                   cat::FactEdgeCapacity(link::L1Fact::gripper_status, 0U));
}

std::string CapabilityFrame(const bool available) {
  const link::ResetPositionCapabilitySubjectIn subject;
  link::ResetPositionCapabilityValueIn value;
  value.available = available;
  const link::ResetPositionCapabilityFactIn fact{&subject, &value};
  return FactFrame(link::L1Fact::reset_position_capability, &fact, 0U);
}

std::string JobFrame(const std::uint64_t request_id, const link::PlanningJobState state) {
  const link::RequestSubjectIn subject{request_id};
  link::JobValueIn value;
  value.state = state;
  const link::JobFactIn fact{&subject, &value};
  return FactFrame(link::L1Fact::job, &fact, 0U);
}

const link::L1FactFrame *FactIn(const std::string_view message) {
  if (!el::Verify(el::Link::kL1, message)) return nullptr;
  return link::GetL1Frame(message.data())->message_as_fact();
}

std::vector<el::FactEdgeEntry> EdgesOf(const link::L1FactFrame &fact) {
  std::vector<el::FactEdgeEntry> entries;
  for (std::uint32_t i = 0U; i < fact.edge_count(); ++i) {
    const auto *edge = fact.edges()->Get(i);
    entries.push_back({edge->row(), edge->member(), edge->element(), edge->value()});
  }
  return entries;
}

std::uint32_t U(const link::RuleState state) { return static_cast<std::uint32_t>(state); }
std::uint32_t U(const link::GripperCommandState state) { return static_cast<std::uint32_t>(state); }

// --- the engine end ---------------------------------------------------------------

/// A receiver (the execution host's profile) served on its own thread, and
/// the engine's end of its link.
class Link {
 public:
  Link()
      : listening_(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)),
        receiver_(el::kExecutionHostReceiver, std::string(kStart),
                  [this](el::ReceivedRequest request) {
                    const std::size_t at = handled_.load();
                    if (at < handled_ids_.size()) handled_ids_[at] = request.request_id();
                    handled_.store(at + 1U);
                  },
                  [this] { held_.store(true); }) {
    static std::atomic<int> count{0};
    const std::string name =
        "mf-s4-receiver-" + std::to_string(::getpid()) + "-" + std::to_string(count.fetch_add(1));
    std::memset(&address_, 0, sizeof(address_));
    address_.sun_family = AF_UNIX;
    std::memcpy(address_.sun_path + 1, name.data(), name.size());  // abstract name
    length_ = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1U + name.size());
    EXPECT_EQ(::bind(listening_.get(), reinterpret_cast<const sockaddr *>(&address_), length_), 0);
    EXPECT_EQ(::listen(listening_.get(), 4), 0);
    buffer_.reserve(kReadLimit);
    serving_ = std::jthread([this](const std::stop_token stop) { receiver_.Run(listening_.get(), stop); });
  }
  ~Link() {
    serving_.request_stop();
    if (serving_.joinable()) serving_.join();
  }
  Link(const Link &) = delete;
  Link &operator=(const Link &) = delete;

  el::EngineLinkReceiver &receiver() { return receiver_; }

  /// Sends one engine message on the link.
  void SendFromEngine(const std::string &bytes) {
    ASSERT_EQ(ps::SendMessage(engine_->get(), -1, bytes, el::kMaximumEngineFrameBytes, std::nullopt),
              ps::MessageSent::kSent);
  }
  /// Waits until `count` requests reached the handler; their ids in order.
  std::vector<std::uint64_t> Handled(const std::size_t count) {
    const auto until = std::chrono::steady_clock::now() + kPatience;
    while (handled_.load() < count && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const std::size_t n = std::min(handled_.load(), handled_ids_.size());
    return {handled_ids_.begin(), handled_ids_.begin() + static_cast<std::ptrdiff_t>(n)};
  }

  /// Connects, sends the engine's hello with `owner_routes`, reads the
  /// receiver's and waits until the link is held.
  void Connect(const std::uint32_t owner_routes) {
    engine_ = std::make_unique<ps::Fd>(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    ASSERT_EQ(::connect(engine_->get(), reinterpret_cast<const sockaddr *>(&address_), length_), 0);
    const auto hello = el::EncodeHello(el::Link::kL1, el::Role::program_runner, kStart, owner_routes);
    ASSERT_EQ(ps::SendMessage(engine_->get(), -1, hello, el::kMaximumEngineFrameBytes, std::nullopt),
              ps::MessageSent::kSent);
    const auto answer = Next();
    ASSERT_TRUE(answer.has_value());
    ASSERT_TRUE(el::Verify(el::Link::kL1, *answer));
    const auto *peer = el::HelloOf(el::Link::kL1, *answer);
    ASSERT_NE(peer, nullptr);
    EXPECT_EQ(peer->role(), el::Role::execution_host);
    EXPECT_EQ(peer->owner_routes(), 0U);  // a receiver's hello carries none
    EXPECT_EQ(el::CheckHello(el::Link::kL1, *peer, el::Role::execution_host, kStart), el::HelloCheck::kAccepted);
    const auto until = std::chrono::steady_clock::now() + kPatience;
    while (!held_.load() && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_TRUE(held_.load());
  }

  /// Queues a frame larger than the writer's send buffer and reads its first
  /// packet: the writer has taken it (its frame slot is free again) and stays
  /// inside it until the engine end reads on.
  void HoldWriter(std::string hold) {
    ASSERT_TRUE(receiver_.Send(std::move(hold)));
    buffer_.clear();
    complete_ = false;
    ASSERT_EQ(ps::ReadPacket(engine_->get(), -1, buffer_, kReadLimit, over_,
                             std::chrono::steady_clock::now() + kPatience),
              ps::PacketRead::kMore);
  }
  void HoldWriter() { HoldWriter(std::string(kHoldBytes, 'h')); }

  /// The receiver's next whole message (valid until the next call), or
  /// nullopt at the link's end. Reads into the buffer reserved at
  /// construction: no allocation.
  std::optional<std::string_view> Next() {
    if (complete_) buffer_.clear();
    complete_ = false;
    for (;;) {
      const auto read = ps::ReadPacket(engine_->get(), -1, buffer_, kReadLimit, over_,
                                       std::chrono::steady_clock::now() + kPatience);
      if (read == ps::PacketRead::kMore) continue;
      if (read != ps::PacketRead::kLast) return std::nullopt;
      complete_ = true;
      return std::string_view(buffer_);
    }
  }

  /// The held frame, read to its end.
  void ReadHold() {
    const auto hold = Next();
    ASSERT_TRUE(hold.has_value());
    EXPECT_EQ(hold->size(), kHoldBytes);
  }

  /// C21, OD-492 S4-B3: the link's last message is the receiver's typed
  /// error frame with `code` (nothing queued before it is sent), then the
  /// link ends.
  void ExpectEndWithError(const std::string_view code,
                          const std::optional<link::ErrorReason> reason = std::nullopt) {
    const auto last = Next();
    ASSERT_TRUE(last.has_value());
    ASSERT_TRUE(el::Verify(el::Link::kL1, *last));
    const link::LinkError *error = el::ErrorOf(el::Link::kL1, *last);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code()->string_view(), code);
    if (reason.has_value()) {
      ASSERT_TRUE(error->reason().has_value());
      EXPECT_EQ(*error->reason(), *reason);
    }
    EXPECT_EQ(error->producer()->string_view(), el::kExecutionHostReceiver.producer);
    EXPECT_FALSE(Next().has_value());
  }

 private:
  ps::Fd listening_;
  sockaddr_un address_{};
  socklen_t length_{0};
  std::atomic<bool> held_{false};
  std::atomic<std::size_t> handled_{0U};
  std::array<std::uint64_t, 8> handled_ids_{};
  el::EngineLinkReceiver receiver_;
  std::unique_ptr<ps::Fd> engine_;
  std::string buffer_;
  bool over_{false};
  bool complete_{true};
  std::jthread serving_;
};

constexpr std::uint32_t kRule = 0U;
constexpr std::uint32_t kGripper = 1U;
constexpr std::uint32_t kCapability = 2U;

// --- hello and the in-place fill ---------------------------------------------------

TEST(EngineLinkHello, CarriesTheEnginesOwnerRoutesAndTheSchemaVersion) {
  const auto hello = el::EncodeHello(el::Link::kL2, el::Role::program_runner, kStart, 64U);
  ASSERT_TRUE(el::Verify(el::Link::kL2, hello));
  const auto *read = el::HelloOf(el::Link::kL2, hello);
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->owner_routes(), 64U);
  EXPECT_EQ(read->schema_version(), el::SchemaVersion(el::Link::kL2));
  EXPECT_EQ(read->application_start_id()->string_view(), kStart);
  EXPECT_EQ(el::CheckHello(el::Link::kL2, *read, el::Role::program_runner, kStart), el::HelloCheck::kAccepted);
}

TEST(SetFactEdges, FillsThePlaceholdersInPlaceOnce) {
  auto frame = RuleFrame(link::RuleState::clear, true);
  const std::array<el::FactEdgeEntry, 2> entries{el::FactEdgeEntry{0U, 0U, 0U, 1U},
                                                  el::FactEdgeEntry{1U, 1U, 0U, 1U}};
  const auto size = frame.size();
  ASSERT_TRUE(el::SetFactEdges(el::Link::kL1, frame, entries));
  EXPECT_EQ(frame.size(), size);
  const auto *fact = FactIn(frame);
  ASSERT_NE(fact, nullptr);
  EXPECT_EQ(EdgesOf(*fact), std::vector<el::FactEdgeEntry>(entries.begin(), entries.end()));
  // The unused placeholders stay as the producer wrote them.
  EXPECT_EQ(fact->edges()->size(), cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U));
  EXPECT_EQ(fact->edges()->Get(2)->row(), ~0U);
  // Filled once: the count is no longer the producer's ~0.
  EXPECT_FALSE(el::SetFactEdges(el::Link::kL1, frame, entries));
}

TEST(SetFactEdges, RefusesMoreEntriesThanPlaceholdersAndNonFacts) {
  auto frame = RuleFrame(link::RuleState::clear, true);
  const std::vector<el::FactEdgeEntry> too_many(cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U) + 1U,
                                                el::FactEdgeEntry{0U, 0U, 0U, 0U});
  EXPECT_FALSE(el::SetFactEdges(el::Link::kL1, frame, too_many));
  auto result =
      el::EncodeRefusal(el::Link::kL1, 3U, el::CodeError("execution_command_invalid", std::nullopt, "kernel"));
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(el::SetFactEdges(el::Link::kL1, *result, {}));
  EXPECT_FALSE(el::SetFactEdges(el::Link::kL3, *result, {}));
}

// --- the queue -----------------------------------------------------------------------

TEST(EngineLinkReceiverQueue, NothingIsQueuedBeforeTheLinkIsHeld) {
  Link wire;
  wire.receiver().DeclareSubject(kCapability, 0U);
  EXPECT_FALSE(wire.receiver().Send(CapabilityFrame(true)));
  EXPECT_FALSE(wire.receiver().Publish(kCapability, CapabilityFrame(true)));
}

TEST(EngineLinkReceiverQueue, ALatestFactKeepsOnlyItsNewestFrame) {
  Link wire;
  wire.receiver().DeclareSubject(kCapability, 0U);
  wire.Connect(4U);
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Publish(kCapability, CapabilityFrame(false)));
  EXPECT_TRUE(wire.receiver().SubjectPending(kCapability));
  EXPECT_TRUE(wire.receiver().Publish(kCapability, CapabilityFrame(true)));
  wire.ReadHold();
  const auto next = wire.Next();
  ASSERT_TRUE(next.has_value());
  const auto *fact = FactIn(*next);
  ASSERT_NE(fact, nullptr);
  ASSERT_NE(fact->fact_as_reset_position_capability(), nullptr);
  EXPECT_TRUE(fact->fact_as_reset_position_capability()->value()->available());
  EXPECT_EQ(fact->edge_count(), 0U);
  EXPECT_FALSE(wire.receiver().SubjectPending(kCapability));
}

TEST(EngineLinkReceiverQueue, ASubjectsFactNeverGoesAheadOfAFrameQueuedBeforeIt) {
  Link wire;
  wire.receiver().DeclareSubject(kCapability, 0U);
  wire.receiver().DeclareSubject(kRule, cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U));
  wire.Connect(4U);
  wire.HoldWriter();
  // capability, job 1, rule, capability again: the capability moves behind
  // the rule (its slot goes to the tail), the job keeps its place.
  EXPECT_TRUE(wire.receiver().Publish(kCapability, CapabilityFrame(false)));
  EXPECT_TRUE(wire.receiver().Publish(7U, JobFrame(1U, link::PlanningJobState::accepted)));
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));
  EXPECT_TRUE(wire.receiver().Publish(kCapability, CapabilityFrame(true)));
  wire.ReadHold();
  std::vector<link::L1Fact> order;
  for (int i = 0; i < 3; ++i) {
    const auto next = wire.Next();
    ASSERT_TRUE(next.has_value());
    const auto *fact = FactIn(*next);
    ASSERT_NE(fact, nullptr);
    order.push_back(fact->fact_type());
  }
  EXPECT_EQ(order, (std::vector<link::L1Fact>{link::L1Fact::job, link::L1Fact::rule_state,
                                              link::L1Fact::reset_position_capability}));
}

TEST(EngineLinkReceiverQueue, QueuedFactsAreEachTheirOwnFrame) {
  Link wire;
  wire.Connect(4U);
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Publish(0U, JobFrame(1U, link::PlanningJobState::accepted)));
  EXPECT_TRUE(wire.receiver().Publish(0U, JobFrame(1U, link::PlanningJobState::planning)));
  EXPECT_TRUE(wire.receiver().Publish(0U, JobFrame(1U, link::PlanningJobState::done)));
  wire.ReadHold();
  for (const auto state :
       {link::PlanningJobState::accepted, link::PlanningJobState::planning, link::PlanningJobState::done}) {
    const auto next = wire.Next();
    ASSERT_TRUE(next.has_value());
    const auto *fact = FactIn(*next);
    ASSERT_NE(fact, nullptr);
    ASSERT_NE(fact->fact_as_job(), nullptr);
    EXPECT_EQ(fact->fact_as_job()->value()->state(), state);
  }
}

TEST(EngineLinkReceiverQueue, OrderedEdgesAreFirstSeenOncePerDeliveryWithTheirRows) {
  Link wire;
  wire.receiver().DeclareSubject(kRule, cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U));
  wire.Connect(4U);
  wire.HoldWriter();
  // Rows 0-3; row 2 repeats row 0's states (nothing new), row 3 adds two.
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::tripped, true)));
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::inactive, false)));
  wire.ReadHold();
  {
    const auto next = wire.Next();
    ASSERT_TRUE(next.has_value());
    const auto *fact = FactIn(*next);
    ASSERT_NE(fact, nullptr);
    // The latest frame, with every decisive state since the last delivery.
    EXPECT_EQ(fact->fact_as_rule_state()->value()->state(), link::RuleState::inactive);
    EXPECT_EQ(EdgesOf(*fact), (std::vector<el::FactEdgeEntry>{
                                  {0U, 0U, 0U, U(link::RuleState::clear)},
                                  {0U, 1U, 0U, 1U},
                                  {1U, 0U, 0U, U(link::RuleState::tripped)},
                                  {3U, 0U, 0U, U(link::RuleState::inactive)},
                                  {3U, 1U, 0U, 0U},
                              }));
  }
  // The next delivery starts empty: rows from 0, a state seen before is new again.
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));
  wire.ReadHold();
  const auto next = wire.Next();
  ASSERT_TRUE(next.has_value());
  const auto *fact = FactIn(*next);
  ASSERT_NE(fact, nullptr);
  EXPECT_EQ(EdgesOf(*fact), (std::vector<el::FactEdgeEntry>{{0U, 0U, 0U, U(link::RuleState::clear)},
                                                            {0U, 1U, 0U, 1U}}));
}

TEST(EngineLinkReceiverQueue, AScopeChangeKeepsOnlyTheFirstEntryOfTheNextScope) {
  Link wire;
  wire.receiver().DeclareSubject(kGripper, cat::FactEdgeCapacity(link::L1Fact::gripper_status, 0U));
  wire.Connect(4U);
  wire.HoldWriter();
  using S = link::GripperCommandState;
  EXPECT_TRUE(wire.receiver().Publish(kGripper, GripperFrame(1U, S::executing, std::nullopt)));  // row 0, scope A
  EXPECT_TRUE(wire.receiver().Publish(kGripper, GripperFrame(1U, S::completed, true)));          // row 1, scope A
  EXPECT_TRUE(wire.receiver().Publish(kGripper, GripperFrame(2U, S::executing, false)));         // row 2, scope B
  EXPECT_TRUE(wire.receiver().Publish(kGripper, GripperFrame(2U, S::completed, true)));          // row 3, scope B
  EXPECT_TRUE(wire.receiver().Publish(kGripper, GripperFrame(1U, S::failed, std::nullopt)));     // row 4, scope A
  wire.ReadHold();
  const auto next = wire.Next();
  ASSERT_TRUE(next.has_value());
  const auto *fact = FactIn(*next);
  ASSERT_NE(fact, nullptr);
  EXPECT_EQ(fact->fact_as_gripper_status()->value()->state(), S::failed);
  // Scope ordinal 0: the delivery's first scope; ordinal 1: the first entry of
  // the next scope only (§8b F18: every wait has decided by then).
  EXPECT_EQ(EdgesOf(*fact), (std::vector<el::FactEdgeEntry>{
                                {0U, 0U, 0U, U(S::executing)},
                                {1U, 0U, 0U, U(S::completed)},
                                {1U, 1U, 0U, 1U},
                                {2U, 0U, 1U, U(S::executing)},
                            }));
}

// OD-492 S4-B1, C22: the receiver keeps no request-id rule (the link keeps
// the order; the engine's routes are the one outstanding-request record):
// a request whose id does not increase is handed on like any other and the
// link stays held.
TEST(EngineLinkReceiverRequests, ARequestIdIsNotCheckedForOrder) {
  Link wire;
  wire.Connect(4U);
  wire.SendFromEngine(RequestFrame(5U));
  wire.SendFromEngine(RequestFrame(3U));
  wire.SendFromEngine(RequestFrame(3U));
  EXPECT_EQ(wire.Handled(3U), (std::vector<std::uint64_t>{5U, 3U, 3U}));
  // Still held: an answer is delivered.
  EXPECT_TRUE(wire.receiver().Send(JobFrame(3U, link::PlanningJobState::accepted)));
  const auto next = wire.Next();
  ASSERT_TRUE(next.has_value());
  EXPECT_NE(FactIn(*next), nullptr);
}

TEST(EngineLinkReceiverQueue, AnEdgeBeyondTheDeclaredCapacityEndsTheLink) {
  Link wire;
  wire.receiver().DeclareSubject(kRule, 2U);
  wire.Connect(4U);
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));     // 2 entries
  EXPECT_FALSE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::tripped, true)));  // a third
  EXPECT_FALSE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));    // ended
  wire.ReadHold();
  // Nothing queued is sent: the typed error frame, then the link ends.
  wire.ExpectEndWithError(el::kExecutionHostReceiver.own_frame_invalid_code);
}

TEST(EngineLinkReceiverQueue, AnUndeclaredSubjectEndsTheLink) {
  Link wire;
  wire.receiver().DeclareSubject(kCapability, 0U);
  wire.Connect(4U);
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Publish(kCapability, CapabilityFrame(true)));
  EXPECT_FALSE(wire.receiver().Publish(kCapability + 1U, CapabilityFrame(true)));
  wire.ReadHold();
  wire.ExpectEndWithError(el::kExecutionHostReceiver.own_frame_invalid_code);
}

// A subject index reused for another fact form (the producer frees and
// reuses indices once delivered, SubjectPending false): the slot takes the
// new declared form exactly. Before, the slot kept the larger "ordered" edge
// capacity, the writer tried to fill edges into a "latest" frame without
// placeholders and ended the link (fact_not_encoded_for_edges).
TEST(EngineLinkReceiverQueue, AReusedSubjectTakesItsNewLatestFormExactly) {
  Link wire;
  wire.receiver().DeclareSubject(kRule, cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U));
  wire.Connect(4U);
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));
  {
    const auto next = wire.Next();
    ASSERT_TRUE(next.has_value());
    const auto *fact = FactIn(*next);
    ASSERT_NE(fact, nullptr);
    EXPECT_EQ(EdgesOf(*fact).size(), 2U);
  }
  EXPECT_FALSE(wire.receiver().SubjectPending(kRule));
  wire.receiver().DeclareSubject(kRule, 0U);
  for (const bool available : {true, false}) {  // the second shows the link still open
    EXPECT_TRUE(wire.receiver().Publish(kRule, CapabilityFrame(available)));
    const auto next = wire.Next();
    ASSERT_TRUE(next.has_value());
    const auto *fact = FactIn(*next);
    ASSERT_NE(fact, nullptr);  // not an error frame
    ASSERT_NE(fact->fact_as_reset_position_capability(), nullptr);
    EXPECT_EQ(fact->fact_as_reset_position_capability()->value()->available(), available);
    EXPECT_EQ(fact->edge_count(), 0U);
  }
}

// The same index reused for an "ordered" fact with a smaller capacity: the
// smaller capacity holds (the typed over-capacity refusal), not the old one.
TEST(EngineLinkReceiverQueue, AReusedSubjectTakesItsNewSmallerCapacityExactly) {
  Link wire;
  wire.receiver().DeclareSubject(kRule, cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U));
  wire.Connect(4U);
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));
  ASSERT_TRUE(wire.Next().has_value());
  EXPECT_FALSE(wire.receiver().SubjectPending(kRule));
  wire.receiver().DeclareSubject(kRule, 2U);
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::clear, true)));     // 2 entries
  EXPECT_FALSE(wire.receiver().Publish(kRule, RuleFrame(link::RuleState::tripped, true)));  // a third
  wire.ReadHold();
  wire.ExpectEndWithError(el::kExecutionHostReceiver.own_frame_invalid_code,
                          link::ErrorReason::ordered_fact_over_capacity);
}

// OD-566 (1): a defect of the host's own outgoing frame (here an "ordered"
// fact encoded without its edge placeholders) is reported as the host's own
// response defect under the host's producer, not as an invalid engine command.
TEST(EngineLinkReceiverQueue, AnOwnFrameDefectIsTheHostsResponseInvalidUnderItsProducer) {
  Link wire;
  wire.receiver().DeclareSubject(kRule, cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U));
  wire.Connect(4U);
  const link::RuleStateSubjectIn subject{"part_lost"};
  link::RuleStateValueIn value;
  value.state = link::RuleState::clear;
  value.installed = true;
  const link::RuleStateFactIn fact{&subject, &value};
  EXPECT_TRUE(wire.receiver().Publish(kRule, FactFrame(link::L1Fact::rule_state, &fact, 0U)));
  const auto last = wire.Next();
  ASSERT_TRUE(last.has_value());
  ASSERT_TRUE(el::Verify(el::Link::kL1, *last));
  const link::LinkError *error = el::ErrorOf(el::Link::kL1, *last);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code()->string_view(), "execution_command_response_invalid");
  EXPECT_EQ(error->producer()->string_view(), "kernel");
  ASSERT_TRUE(error->reason().has_value());
  EXPECT_EQ(*error->reason(), link::ErrorReason::fact_not_encoded_for_edges);
  EXPECT_FALSE(wire.Next().has_value());
}

TEST(EngineLinkReceiverQueue, FrameSlotsComeFromTheOwnerRoutesAndAFullQueueEndsTheLink) {
  Link wire;
  wire.Connect(1U);  // one owner route: an accepted and a result
  wire.HoldWriter();  // taken: its slot is free again
  EXPECT_TRUE(wire.receiver().Publish(0U, JobFrame(1U, link::PlanningJobState::accepted)));
  EXPECT_TRUE(wire.receiver().Send(JobFrame(1U, link::PlanningJobState::done)));
  EXPECT_FALSE(wire.receiver().Send(JobFrame(1U, link::PlanningJobState::failed)));
  wire.ReadHold();
  wire.ExpectEndWithError(el::kExecutionHostReceiver.frame_invalid_code);
}

TEST(EngineLinkReceiverQueue, AddedFrameSlotsAreAdmittedAndRemovedOnesNoLonger) {
  Link wire;
  wire.Connect(0U);
  wire.receiver().AddFrameSlots(4U);
  wire.receiver().RemoveFrameSlots(1U);  // nothing queued: at once
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Send(JobFrame(1U, link::PlanningJobState::accepted)));
  EXPECT_TRUE(wire.receiver().Send(JobFrame(1U, link::PlanningJobState::planning)));
  EXPECT_TRUE(wire.receiver().Send(JobFrame(1U, link::PlanningJobState::done)));
  EXPECT_FALSE(wire.receiver().Send(JobFrame(1U, link::PlanningJobState::failed)));
  wire.ReadHold();
  wire.ExpectEndWithError(el::kExecutionHostReceiver.frame_invalid_code);
}

// C3, C17: a run closed while its last frames are still queued keeps their
// slots until they are taken; another scope's answers (a Stop's included)
// keep their own room meanwhile, and the removal holds once they are sent.
TEST(EngineLinkReceiverQueue, AClosedRunsQueuedFramesNeverTakeAnotherScopesRoom) {
  Link wire;
  wire.Connect(1U);                       // owner route: 2 frames
  wire.receiver().AddFrameSlots(2U);      // run A's route
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Send(JobFrame(1U, link::PlanningJobState::accepted)));  // run A
  EXPECT_TRUE(wire.receiver().Send(JobFrame(1U, link::PlanningJobState::done)));      // run A
  wire.receiver().RemoveFrameSlots(2U);   // run A closed, its frames queued
  EXPECT_TRUE(wire.receiver().Send(JobFrame(2U, link::PlanningJobState::accepted)));  // owner
  EXPECT_TRUE(wire.receiver().Send(JobFrame(2U, link::PlanningJobState::done)));      // owner
  wire.ReadHold();
  for (int i = 0; i < 4; ++i) {
    const auto next = wire.Next();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(el::ErrorOf(el::Link::kL1, *next), nullptr);
  }
  // Run A's slots are gone now: the owner route's two frames fill the queue.
  wire.HoldWriter();
  EXPECT_TRUE(wire.receiver().Send(JobFrame(3U, link::PlanningJobState::accepted)));
  EXPECT_TRUE(wire.receiver().Send(JobFrame(3U, link::PlanningJobState::done)));
  EXPECT_FALSE(wire.receiver().Send(JobFrame(3U, link::PlanningJobState::failed)));
  wire.ReadHold();
  wire.ExpectEndWithError(el::kExecutionHostReceiver.frame_invalid_code);
}

// OD-499 (50): a refusal at its schema maxima reaches the engine as it is; a
// refusal whose external text passes its capacity is its producer's defect
// and is answered with the profile's `frame_too_large_code` (C21).
TEST(EngineLinkReceiverQueue, ARefusalAtItsMaximaArrivesAndAnOverCapacityOneIsTheDefectCode) {
  Link wire;
  wire.Connect(2U);
  const std::string code(cat::kIdentityBytes, 'c');
  const std::string producer(cat::kIdentityBytes, 'p');
  const std::string largest(1024U, 't');
  link::ExternalTextIn said{largest, true};
  auto fits = el::CodeError(code, std::nullopt, producer);
  fits.external_text = &said;
  ASSERT_TRUE(wire.receiver().SendRefusal(5U, fits));
  auto next = wire.Next();
  ASSERT_TRUE(next.has_value());
  const auto *result = link::GetL1Frame(next->data())->message_as_result();
  ASSERT_NE(result, nullptr);
  ASSERT_NE(result->error(), nullptr);
  EXPECT_EQ(result->request_id(), 5U);
  EXPECT_EQ(result->error()->code()->string_view(), code);
  ASSERT_NE(result->error()->external_text(), nullptr);
  EXPECT_EQ(result->error()->external_text()->text()->size(), largest.size());
  const std::string over(largest.size() + 1U, 't');
  link::ExternalTextIn too_long{over, false};
  auto defect = el::CodeError(code, std::nullopt, producer);
  defect.external_text = &too_long;
  ASSERT_TRUE(wire.receiver().SendRefusal(6U, defect));
  next = wire.Next();
  ASSERT_TRUE(next.has_value());
  result = link::GetL1Frame(next->data())->message_as_result();
  ASSERT_NE(result, nullptr);
  ASSERT_NE(result->error(), nullptr);
  EXPECT_EQ(result->request_id(), 6U);
  EXPECT_EQ(result->error()->code()->string_view(), el::kExecutionHostReceiver.frame_too_large_code);
}

TEST(EngineLinkReceiverQueue, NothingAllocatesAfterConfiguration) {
  Link wire;
  wire.receiver().DeclareSubject(kRule, cat::FactEdgeCapacity(link::L1Fact::rule_state, 0U));
  wire.receiver().DeclareSubject(kGripper, cat::FactEdgeCapacity(link::L1Fact::gripper_status, 0U));
  wire.receiver().DeclareSubject(kCapability, 0U);
  wire.Connect(8U);
  using S = link::GripperCommandState;
  // The producers' frames (their own allocations, made before the window).
  std::string hold(kHoldBytes, 'h');
  std::vector<std::string> frames;
  frames.push_back(RuleFrame(link::RuleState::clear, true));
  frames.push_back(GripperFrame(1U, S::executing, std::nullopt));
  frames.push_back(CapabilityFrame(false));
  frames.push_back(JobFrame(1U, link::PlanningJobState::accepted));
  frames.push_back(RuleFrame(link::RuleState::tripped, true));
  frames.push_back(GripperFrame(2U, S::completed, true));
  frames.push_back(CapabilityFrame(true));
  frames.push_back(JobFrame(1U, link::PlanningJobState::done));
  const std::array<std::uint32_t, 8> subjects{kRule, kGripper, kCapability, 9U, kRule, kGripper, kCapability, 9U};
  std::array<std::uint32_t, 8> edge_counts{};
  std::size_t delivered = 0U;
  bool published = true;

  const auto before = g_allocations.load();
  wire.HoldWriter(std::move(hold));
  for (std::size_t i = 0; i < frames.size(); ++i)
    published = wire.receiver().Publish(subjects[i], std::move(frames[i])) && published;
  wire.ReadHold();
  // job 1, then rule, gripper, capability (each moved to the tail by its
  // second publish), then job 2.
  for (std::size_t i = 0; i < 5U; ++i) {
    const auto next = wire.Next();
    if (!next.has_value()) break;
    const auto *fact = FactIn(*next);
    if (fact == nullptr) break;
    edge_counts[delivered++] = fact->edge_count();
  }
  const auto allocations = g_allocations.load() - before;

  EXPECT_TRUE(published);
  EXPECT_EQ(delivered, 5U);
  EXPECT_EQ(allocations, 0U);
  // job 1, rule (3 entries), gripper (2: scope 0 and the next scope's first), capability, job 2.
  EXPECT_EQ(edge_counts[0], 0U);
  EXPECT_EQ(edge_counts[1], 3U);
  EXPECT_EQ(edge_counts[2], 2U);
  EXPECT_EQ(edge_counts[3], 0U);
  EXPECT_EQ(edge_counts[4], 0U);
}

}  // namespace
