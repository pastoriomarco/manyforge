#include "manager_urgent_link.hpp"

#include <gtest/gtest.h>

#include <manyforge_core/types/carried_object_limits.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/urgent_control_generated.h>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::headless {
namespace {

namespace cat = link::catalog;

/// One settlement as the test saw it.
struct Seen final {
  std::size_t sender;
  std::uint64_t token;
  bool replied;
  std::string code;  // the refusal's or the unknown settlement's
  std::optional<link::ErrorReason> reason;
};

/// The test plays the execution host on the link's other end.
class UrgentLinkTest : public ::testing::Test {
protected:
  void SetUp() override {
    int fds[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds), 0);
    host_ = fds[1];
    link_ = std::make_unique<ManagerUrgentLink>(
        fds[0],
        [this](const ManagerUrgentLink::Settlement &settled) {
          Seen seen{settled.sender, settled.token, settled.reply != nullptr, {}, {}};
          if (settled.reply != nullptr && settled.reply->refusal() != nullptr)
            seen.code = settled.reply->refusal()->error()->code()->str();
          if (settled.unknown != nullptr) {
            seen.code = settled.unknown->code;
            seen.reason = settled.unknown->reason;
          }
          std::lock_guard lock(mutex_);
          seen_.push_back(std::move(seen));
          changed_.notify_all();
        },
        [this](const core::ErrorDTO &error) {
          std::lock_guard lock(mutex_);
          ++losses_;
          loss_ = error.reason;
          changed_.notify_all();
        });
    link_->Start();
    // C22: the Manager's Hello first.
    const auto hello = Receive();
    ASSERT_TRUE(hello.has_value());
    const auto *frame = link::GetUrgentFrame(hello->data());
    ASSERT_NE(frame->body_as_hello(), nullptr);
    EXPECT_EQ(frame->body_as_hello()->producer(), link::UrgentProducer::manager);
    EXPECT_EQ(frame->body_as_hello()->schema_version(), cat::kUrgentFrameSchemaVersion);
  }
  void TearDown() override {
    link_.reset();
    if (host_ >= 0) ::close(host_);
  }

  void SendHello(const link::UrgentProducer producer = link::UrgentProducer::manager) {
    flatbuffers::FlatBufferBuilder fbb;
    const auto hello = link::CreateUrgentHello(fbb, cat::kUrgentFrameSchemaVersion, producer);
    Finish(fbb, link::UrgentBody::hello, hello.Union());
  }
  /// The host's reply to `seq`: a typed refusal (`carrier_stop_unavailable`).
  void SendRefusal(const std::uint64_t seq) {
    flatbuffers::FlatBufferBuilder inner;
    const auto refused = core::MakeError(core::error_codes::kCarrierStopUnavailable);
    const auto error = link::LinkError::Pack(inner, &refused);
    link::ExecutionRefusalBuilder refusal(inner);
    refusal.add_error(error);
    const auto refusal_table = refusal.Finish();
    link::ExecutionReplyBuilder reply(inner);
    reply.add_schema_version(cat::kExecutionReplySchemaVersion);
    reply.add_ok(false);
    reply.add_refusal(refusal_table);
    inner.Finish(reply.Finish(), link::ExecutionReplyIdentifier());
    flatbuffers::FlatBufferBuilder fbb;
    const auto bytes = fbb.CreateVector(inner.GetBufferPointer(), inner.GetSize());
    const auto answer = link::CreateUrgentReply(fbb, seq, bytes);
    Finish(fbb, link::UrgentBody::reply, answer.Union());
  }
  void Finish(flatbuffers::FlatBufferBuilder &fbb, const link::UrgentBody type,
              const flatbuffers::Offset<void> body) {
    fbb.Finish(link::CreateUrgentFrame(fbb, type, body), link::UrgentFrameIdentifier());
    ASSERT_EQ(::send(host_, fbb.GetBufferPointer(), fbb.GetSize(), MSG_NOSIGNAL),
              static_cast<ssize_t>(fbb.GetSize()));
  }
  /// The next frame the Manager sent, waiting `wait` at most (test bound).
  std::optional<std::vector<std::uint8_t>>
  Receive(const std::chrono::milliseconds wait = std::chrono::seconds(10)) {
    pollfd ready{host_, POLLIN, 0};
    if (::poll(&ready, 1, static_cast<int>(wait.count())) != 1) return std::nullopt;
    std::vector<std::uint8_t> bytes(cat::kUrgentFrameRequestBytes);
    const auto count = ::recv(host_, bytes.data(), bytes.size(), MSG_DONTWAIT);
    if (count <= 0) return std::nullopt;
    bytes.resize(static_cast<std::size_t>(count));
    return bytes;
  }
  /// The request_seq of the next request the Manager sent.
  std::optional<std::uint64_t> ReceiveRequest() {
    const auto bytes = Receive();
    if (!bytes.has_value()) return std::nullopt;
    const auto *request = link::GetUrgentFrame(bytes->data())->body_as_request();
    if (request == nullptr) return std::nullopt;
    return request->request_seq();
  }
  bool WaitFor(const std::size_t settled, const int losses = 0) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10), [&] {
      return seen_.size() >= settled && losses_ >= losses;
    });
  }
  void Submit(const std::string &attachment, const std::uint64_t token) {
    link_->SubmitCarrierStop(attachment, token, std::string(8U, '\x01'));
  }

  int host_{-1};
  std::unique_ptr<ManagerUrgentLink> link_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<Seen> seen_;
  int losses_{};
  std::optional<link::ErrorReason> loss_;
};

// OD-541 (2): one request awaiting acceptance per sender; the attachment's
// next Stop waits in its sender's FIFO and goes when the reply comes; another
// attachment has its own sender; replies correlate by request_seq.
TEST_F(UrgentLinkTest, OneAwaitingPerSenderAndAPerAttachmentFifo) {
  SendHello();
  link_->ConfigureCarrierLossSenders(2U);
  Submit("attachment.a", 1U);
  const auto first = ReceiveRequest();
  ASSERT_TRUE(first.has_value());
  Submit("attachment.a", 2U);  // waits behind token 1
  EXPECT_FALSE(Receive(std::chrono::milliseconds(100)).has_value());
  // The FIFO holds one (C3): a third is refused, typed.
  EXPECT_THROW(Submit("attachment.a", 99U), core::ProblemError);
  Submit("attachment.b", 3U);  // the second sender, at once
  const auto second = ReceiveRequest();
  ASSERT_TRUE(second.has_value());
  EXPECT_GT(*second, *first);  // monotonic on the link
  // Both senders busy: a third attachment has none (the sum Apply set).
  EXPECT_THROW(Submit("attachment.c", 98U), core::ProblemError);
  SendRefusal(*first);
  ASSERT_TRUE(WaitFor(1U));
  const auto third = ReceiveRequest();  // token 2, now sent
  ASSERT_TRUE(third.has_value());
  EXPECT_GT(*third, *second);
  SendRefusal(*third);
  SendRefusal(*second);
  ASSERT_TRUE(WaitFor(3U));
  std::lock_guard lock(mutex_);
  ASSERT_EQ(seen_.size(), 3U);
  EXPECT_EQ(seen_[0].token, 1U);
  EXPECT_EQ(seen_[1].token, 2U);
  EXPECT_EQ(seen_[2].token, 3U);
  EXPECT_EQ(seen_[0].sender, seen_[1].sender);
  EXPECT_NE(seen_[0].sender, seen_[2].sender);
  for (const auto &seen : seen_) {
    EXPECT_TRUE(seen.replied);
    EXPECT_EQ(seen.code, "carrier_stop_unavailable");
  }
  EXPECT_EQ(losses_, 0);
}

// W2.7: the senders are the sum of the applied bundle's attached-object
// limits (the Manager configures them when the applied bundle changes): every
// attachment of the declared total has a sender and its Stop frame reaches the
// host (the Kernel's `stop`); one more is a typed refusal. Before any
// configuration there is none, the failure this fix removes.
TEST_F(UrgentLinkTest, SendersAreTheSumOfTheAppliedBundlesLimits) {
  SendHello();
  EXPECT_THROW(Submit("attachment.a", 1U), core::ProblemError);
  const std::vector<core::CarriedObjectTargetLimitDTO> limits{
      {core::ControllableComponentId("arm.1"), core::CommandTargetId("arm"), 2U},
      {core::ControllableComponentId("tool.1"), core::CommandTargetId("gripper"), 1U}};
  link_->ConfigureCarrierLossSenders(core::SumAttachedObjectLimits(limits));
  Submit("attachment.a", 2U);
  Submit("attachment.b", 3U);
  Submit("attachment.c", 4U);
  EXPECT_TRUE(ReceiveRequest().has_value());
  EXPECT_TRUE(ReceiveRequest().has_value());
  EXPECT_TRUE(ReceiveRequest().has_value());
  EXPECT_THROW(Submit("attachment.d", 5U), core::ProblemError);
}

// W2.7, C16: the Apply acceptance refuses (`deployment_attached_objects_over_
// ceiling`, no effect) a bundle whose limits sum above the ceiling; this is
// the predicate it asks, and ConfigureCarrierLossSenders refuses the same sum.
TEST_F(UrgentLinkTest, ALimitSumAboveTheCeilingDoesNotFit) {
  const auto ceiling = link_->CarrierLossSenderCeiling();
  ASSERT_GT(ceiling, 1U);
  const std::vector<core::CarriedObjectTargetLimitDTO> at{
      {core::ControllableComponentId("arm.1"), core::CommandTargetId("arm"), ceiling - 1U},
      {core::ControllableComponentId("tool.1"), core::CommandTargetId("gripper"), 1U}};
  EXPECT_TRUE(link_->AttachedObjectLimitsFit(at));
  auto above = at;
  above[1].max_attached_objects = 2U;
  EXPECT_FALSE(link_->AttachedObjectLimitsFit(above));
  EXPECT_THROW(link_->ConfigureCarrierLossSenders(core::SumAttachedObjectLimits(above)),
               core::ProblemError);
  EXPECT_NO_THROW(link_->ConfigureCarrierLossSenders(core::SumAttachedObjectLimits(at)));
}

// OD-541 (2): a sender is free again once its requests are answered.
TEST_F(UrgentLinkTest, AnAnsweredSenderServesTheNextAttachment) {
  SendHello();
  link_->ConfigureCarrierLossSenders(1U);
  Submit("attachment.a", 1U);
  const auto first = ReceiveRequest();
  ASSERT_TRUE(first.has_value());
  EXPECT_THROW(Submit("attachment.b", 2U), core::ProblemError);
  SendRefusal(*first);
  ASSERT_TRUE(WaitFor(1U));
  Submit("attachment.b", 3U);
  EXPECT_TRUE(ReceiveRequest().has_value());
}

// OD-541 (5), OD-214: EOF settles every request without its acceptance once
// as unknown (awaiting and queued alike), calls `lost` once, and nothing is
// sent any more.
TEST_F(UrgentLinkTest, EofSettlesEveryUnacceptedRequestUnknown) {
  SendHello();
  link_->ConfigureCarrierLossSenders(1U);
  link_->SubmitHalt(7U, std::string(8U, '\x01'));
  Submit("attachment.a", 8U);
  Submit("attachment.a", 9U);
  ASSERT_TRUE(ReceiveRequest().has_value());
  ASSERT_TRUE(ReceiveRequest().has_value());
  ::close(host_);
  host_ = -1;
  ASSERT_TRUE(WaitFor(3U, 1));
  {
    std::lock_guard lock(mutex_);
    ASSERT_EQ(seen_.size(), 3U);
    for (const auto &seen : seen_) {
      EXPECT_FALSE(seen.replied);
      EXPECT_EQ(seen.code, "urgent_link_lost");
      EXPECT_EQ(seen.reason, link::ErrorReason::link_lost);
    }
    EXPECT_EQ(losses_, 1);
  }
  try {
    link_->SubmitHalt(10U, std::string(8U, '\x01'));
    ADD_FAILURE() << "a lost link took a request";
  } catch (const core::TypedError &error) {
    EXPECT_EQ(error.error().code, "urgent_link_lost");
  }
  std::lock_guard lock(mutex_);
  EXPECT_EQ(seen_.size(), 3U);  // never resent, settled once
  EXPECT_EQ(losses_, 1);
}

// C22, C21: a first frame other than the host's Hello is a peer defect: the
// Manager sends one typed close frame, then the link is lost.
TEST_F(UrgentLinkTest, AFirstFrameOtherThanHelloLosesTheLinkWithACloseFrame) {
  SendRefusal(1U);
  ASSERT_TRUE(WaitFor(0U, 1));
  const auto close = Receive();
  ASSERT_TRUE(close.has_value());
  EXPECT_NE(link::GetUrgentFrame(close->data())->body_as_close(), nullptr);
  std::lock_guard lock(mutex_);
  EXPECT_EQ(loss_, link::ErrorReason::first_frame_not_hello);
}

// A Hello for another producer is refused the same way.
TEST_F(UrgentLinkTest, AHelloForAnotherProducerLosesTheLink) {
  SendHello(link::UrgentProducer::headless);
  ASSERT_TRUE(WaitFor(0U, 1));
  std::lock_guard lock(mutex_);
  EXPECT_EQ(loss_, link::ErrorReason::hello_invalid);
}

// A reply to no awaiting request breaks the link's order: the awaiting
// Stop settles unknown.
TEST_F(UrgentLinkTest, AReplyToNoAwaitingRequestLosesTheLink) {
  SendHello();
  link_->SubmitHalt(1U, std::string(8U, '\x01'));
  const auto seq = ReceiveRequest();
  ASSERT_TRUE(seq.has_value());
  SendRefusal(*seq + 100U);
  ASSERT_TRUE(WaitFor(1U, 1));
  std::lock_guard lock(mutex_);
  EXPECT_EQ(loss_, link::ErrorReason::link_rule_broken);
  EXPECT_FALSE(seen_[0].replied);
}

// C16: the carrier-loss senders fit the measured socket buffer beside the
// Halt's frame; more is refused, typed, and nothing changes.
TEST_F(UrgentLinkTest, MoreCarrierLossSendersThanTheSocketHoldsAreRefused) {
  SendHello();
  const auto ceiling = link_->CarrierLossSenderCeiling();
  EXPECT_NO_THROW(link_->ConfigureCarrierLossSenders(ceiling));
  EXPECT_THROW(link_->ConfigureCarrierLossSenders(ceiling + 1U), core::ProblemError);
}

}  // namespace
}  // namespace manyforge::headless
