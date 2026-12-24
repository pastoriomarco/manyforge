// S2.5: the engine's liveness answers (P3, p3.fbs "MFP3",
// `program_runner_liveness.v3`), its fence, its internal-error fault (OD-411
// R19), the progress counter of a silent engine (OD-418 (3)) and the
// Manager-loss rule (DL-31). The requests are encoded as the Manager encodes
// them (manager_daemon.cpp EncodeP3). Reference (kept):
// manyforge_program_runner/tests/test_liveness.py, protocol half; the socket
// half is manyforge_headless's test_program_engine_sockets.cpp.

#include "engine_test_support.hpp"

#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/eventfd_waiter.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p3_encode.generated.hpp>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace catalog = link::catalog;

/// A P3 request: `message` in a P3Frame of `version` (manager_daemon.cpp
/// EncodeP3).
template <class In>
std::string Encode(const link::P3Message type, const In &message,
                   const std::uint32_t version = catalog::kP3FrameSchemaVersion) {
  link::Encoder encoder(catalog::kP3FrameRequestBytes, catalog::kP3FrameRequestOffsets, false);
  link::P3FrameIn root;
  root.schema_version = version;
  root.message = {type, &message};
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P3FrameIdentifier());
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

std::string Probe(const std::uint32_t version = catalog::kP3FrameSchemaVersion) {
  link::P3ProbeIn probe;
  probe.cell_id = "cell";
  return Encode(link::P3Message::probe, probe, version);
}

struct HeartbeatFields {
  std::uint64_t sequence{1U};
  bool reconciled{true};
  std::string manager_runtime_unit_id{"component-manager.cell"};
  std::optional<std::string> reconciliation;
};

std::string Heartbeat(const HeartbeatFields &fields = {}) {
  const std::string active = "sha256:" + std::string(64U, 'a');
  const std::string digest = fields.reconciliation.value_or("sha256:" + std::string(64U, 'b'));
  const std::string required = "sha256:" + std::string(64U, 'c');
  link::P3HeartbeatIn heartbeat;
  heartbeat.active_bundle_id = active;
  heartbeat.cell_id = "cell";
  heartbeat.heartbeat_sequence = fields.sequence;
  heartbeat.manager_runtime_unit_id = fields.manager_runtime_unit_id;
  heartbeat.receiver_runtime_epoch = "3f9a00000000002a";
  heartbeat.receiver_runtime_unit_id = "program-runner";
  if (fields.reconciled)
    heartbeat.reconciliation_digest = digest;
  heartbeat.required_runtime_set_digest = required;
  heartbeat.runtime_policy_id = link::P3PolicyId::manager_presence_v1;
  heartbeat.runtime_policy_revision = link::P3PolicyRevision::r1;
  return Encode(link::P3Message::heartbeat, heartbeat);
}

HeartbeatFields Sequence(const std::uint64_t sequence, const bool reconciled = true) {
  HeartbeatFields fields;
  fields.sequence = sequence;
  fields.reconciled = reconciled;
  return fields;
}

struct Receiver {
  explicit Receiver(const bool presence = true)
      : liveness(LivenessIdentity{"cell", "program-runner", "3f9a00000000002a"}, progress, log,
                 presence) {}
  /// The reply's verified frame (kept in `reply`), or null when refused.
  const link::P3Frame *Send(const std::string &packet) {
    auto answered = liveness.Handle(packet);
    if (!answered.has_value())
      return nullptr;
    reply = std::move(*answered);
    const auto *data = reinterpret_cast<const std::uint8_t *>(reply.data());
    flatbuffers::Verifier::Options options;
    options.max_depth = catalog::kP3FrameVerifierMaxDepth;
    options.max_tables = catalog::kP3FrameVerifierMaxTables;
    flatbuffers::Verifier verifier(data, reply.size(), options);
    if (!link::VerifyP3FrameBuffer(verifier))
      throw std::runtime_error("the reply does not verify");
    const link::P3Frame *frame = link::GetP3Frame(data);
    if (frame->schema_version() != catalog::kP3FrameSchemaVersion)
      throw std::runtime_error("the reply has another schema version");
    return frame;
  }
  const link::P3HeartbeatAck *Ack(const std::string &packet) {
    const link::P3Frame *frame = Send(packet);
    return frame != nullptr ? frame->message_as_heartbeat_ack() : nullptr;
  }
  LoopProgress progress;
  RecordingLog log;
  EngineLiveness liveness;
  std::string reply;
};

// --- test_liveness.py, protocol half. ---

TEST(EngineLiveness, StartsUnreconciledAndAcceptsOnlyAFreshExactHeartbeat) {
  Receiver receiver;
  EXPECT_FALSE(receiver.liveness.Status().current);
  ASSERT_TRUE(receiver.liveness.Refusal().has_value());
  EXPECT_EQ(receiver.liveness.Refusal()->code(), "program_runner_manager_liveness_unavailable");
  EXPECT_EQ(receiver.liveness.Refusal()->producer(), "program_runner");
  const link::P3HeartbeatAck *ack = receiver.Ack(Heartbeat());
  ASSERT_NE(ack, nullptr);
  EXPECT_EQ(ack->schema_version(), link::P3StatusSchema::v4);
  EXPECT_EQ(ack->state(), link::P3PresenceState::current);
  EXPECT_FALSE(ack->command_fenced());
  EXPECT_EQ(ack->receiver_status_sequence(), 2U);
  EXPECT_EQ(ack->runner_fault(), nullptr);
  EXPECT_EQ(ack->fault_reference(), nullptr);
  EXPECT_FALSE(receiver.liveness.Refusal().has_value());
  EXPECT_EQ(receiver.Send(Heartbeat(Sequence(0))), nullptr);
}

TEST(EngineLiveness, RejectsAMalformedHeartbeat) {
  Receiver receiver;
  HeartbeatFields unnamed;
  unnamed.manager_runtime_unit_id.clear();
  EXPECT_EQ(receiver.Send(Heartbeat(unnamed)), nullptr);
  HeartbeatFields digest;
  digest.reconciliation = "sha256:x";
  EXPECT_EQ(receiver.Send(Heartbeat(digest)), nullptr);
  EXPECT_EQ(receiver.Send(Heartbeat(Sequence(9'007'199'254'740'992ULL))), nullptr);
  EXPECT_EQ(receiver.Send(Heartbeat(Sequence(9'007'199'254'740'992ULL))), nullptr);
  // One log line per distinct refusal in a row.
  EXPECT_EQ(receiver.log.lines.size(), 3U);
}

TEST(EngineLiveness, AHeartbeatWithoutReadinessRenewsOnlyLiveness) {
  for (const bool initially_current : {false, true}) {
    Receiver receiver;
    if (initially_current) {
      ASSERT_NE(receiver.Send(Heartbeat()), nullptr);
    }
    for (std::uint64_t sequence = 2U; sequence < 6U; ++sequence) {
      const link::P3HeartbeatAck *ack = receiver.Ack(Heartbeat(Sequence(sequence, false)));
      ASSERT_NE(ack, nullptr);
      EXPECT_EQ(ack->state(),
                initially_current ? link::P3PresenceState::current : link::P3PresenceState::unreconciled);
      EXPECT_EQ(ack->command_fenced(), !initially_current);
    }
    ASSERT_NE(receiver.Send(Heartbeat(Sequence(6))), nullptr);
    EXPECT_FALSE(receiver.liveness.Refusal().has_value());
  }
}

TEST(EngineLiveness, ABytesPacketThatIsNoP3FrameOrNoRequestIsRejected) {
  Receiver receiver;
  EXPECT_FALSE(receiver.liveness.Handle("{\"api_version\":\"x\"}").has_value());
  EXPECT_FALSE(receiver.liveness.Handle("").has_value());
  // The engine's own answers are no requests.
  link::P3EngineProgressIn progress;
  link::P3ProbeAckIn ack;
  ack.cell_id = "cell";
  ack.receiver_runtime_epoch = "3f9a00000000002a";
  ack.receiver_runtime_unit_id = "program-runner";
  ack.engine_progress = &progress;
  EXPECT_EQ(receiver.Send(Encode(link::P3Message::probe_ack, ack)), nullptr);
  EXPECT_EQ(receiver.log.lines.size(), 2U);
}

// OD-470 (j), (v): another schema version is the one refusal P3 answers.
TEST(EngineLiveness, AnotherSchemaVersionIsAnsweredWithTheMismatchErrorFrame) {
  Receiver receiver;
  const link::P3Frame *frame = receiver.Send(Probe(catalog::kP3FrameSchemaVersion + 1U));
  ASSERT_NE(frame, nullptr);
  const link::ErrorFrame *error = frame->message_as_error();
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->error()->code()->str(), "link_schema_version_mismatch");
  EXPECT_EQ(error->error()->producer()->str(), "program_runner");
  EXPECT_EQ(error->error()->details_type(), link::ErrorDetails::link_version);
  ASSERT_NE(error->error()->details_as_link_version(), nullptr);
  EXPECT_EQ(error->error()->details_as_link_version()->expected(), std::optional<std::int64_t>(
                                                                     catalog::kP3FrameSchemaVersion));
  EXPECT_EQ(error->error()->details_as_link_version()->received(),
            std::optional<std::int64_t>(catalog::kP3FrameSchemaVersion + 1U));
  EXPECT_FALSE(receiver.liveness.Status().current);
}

TEST(EngineLiveness, AProbeIsAnsweredWithTheReceiversIdentity) {
  Receiver receiver;
  const link::P3Frame *frame = receiver.Send(Probe());
  ASSERT_NE(frame, nullptr);
  const link::P3ProbeAck *ack = frame->message_as_probe_ack();
  ASSERT_NE(ack, nullptr);
  EXPECT_EQ(ack->cell_id()->str(), "cell");
  EXPECT_EQ(ack->receiver_runtime_epoch()->str(), "3f9a00000000002a");
  EXPECT_EQ(ack->receiver_runtime_unit_id()->str(), "program-runner");
  EXPECT_EQ(ack->runtime_policy_id(), link::P3PolicyId::manager_presence_v1);
  EXPECT_EQ(ack->runtime_policy_revision(), link::P3PolicyRevision::r1);
  // A probe moves no status.
  EXPECT_EQ(receiver.liveness.Status().receiver_status_sequence, 1U);
}

// --- The engine's fault (OD-411 R19). ---

TEST(EngineLiveness, AnInternalErrorFencesEveryCommandAndIsTheLivenessFaultForGood) {
  Receiver receiver;
  ASSERT_NE(receiver.Send(Heartbeat()), nullptr);
  receiver.liveness.LatchInternalError(
      TypedError::Make("program_engine_internal_error", std::nullopt,
                       {.external_text = "std::logic_error: a tick failed"}));
  const auto refusal = receiver.liveness.Refusal();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code(), "program_engine_internal_error");
  const link::P3HeartbeatAck *ack = receiver.Ack(Heartbeat(Sequence(2)));
  ASSERT_NE(ack, nullptr);
  EXPECT_TRUE(ack->command_fenced());
  ASSERT_NE(ack->runner_fault(), nullptr);
  EXPECT_EQ(ack->runner_fault()->code(), link::P3RunnerFaultCode::program_engine_internal_error);
  // The fault's typed error travels whole as its cause: the exception's own
  // text is outside text.
  ASSERT_NE(ack->runner_fault()->cause(), nullptr);
  EXPECT_EQ(ack->runner_fault()->cause()->code()->string_view(), "program_engine_internal_error");
  ASSERT_NE(ack->runner_fault()->cause()->external_text(), nullptr);
  EXPECT_EQ(ack->runner_fault()->cause()->external_text()->text()->string_view(),
            "std::logic_error: a tick failed");
  ASSERT_NE(ack->fault_reference(), nullptr);
  const std::string reference = ack->fault_reference()->str();
  EXPECT_TRUE(content_identity::is_sha256_digest(reference));
  // Never cleared, never replaced by a publication fault.
  EXPECT_FALSE(receiver.liveness.LatchPublicationFault(
                   TypedError::Make("program_bbkey_publication_failed"))
                   .has_value());
  EXPECT_FALSE(receiver.liveness.ClearPublicationFault(reference));
  EXPECT_TRUE(receiver.liveness.Refusal().has_value());
  // Outside text that is not valid UTF-8 is made valid where it enters (C19,
  // OD-552): each invalid byte kept as `\xNN`, not cut. Latching it never
  // throws, and the fault keeps its reference.
  Receiver other;
  other.liveness.LatchInternalError(
      TypedError::Make("program_engine_internal_error", std::nullopt,
                       {.external_text = std::string("\xff\xfe", 2U)}));
  ASSERT_TRUE(other.liveness.Status().fault.has_value());
  const link::ExternalText *invalid = other.liveness.Status().fault->error.external_text();
  ASSERT_NE(invalid, nullptr);
  EXPECT_EQ(invalid->text()->string_view(), "\\xFF\\xFE");
  EXPECT_FALSE(invalid->cut());
  EXPECT_TRUE(content_identity::is_sha256_digest(other.liveness.Status().fault->reference));
  // A long text is cut to the external ceiling on a character boundary.
  Receiver long_message;
  long_message.liveness.LatchInternalError(
      TypedError::Make("program_engine_internal_error", std::nullopt,
                       {.external_text = std::string(1023U, 'a') + "\xc3\xa9"}));
  const link::ExternalText *cut = long_message.liveness.Status().fault->error.external_text();
  ASSERT_NE(cut, nullptr);
  EXPECT_EQ(cut->text()->string_view(), std::string(1023U, 'a'));
  EXPECT_TRUE(cut->cut());
}

TEST(EngineLiveness, APublicationFaultClearsOnlyByItsReference) {
  Receiver receiver;
  ASSERT_NE(receiver.Send(Heartbeat()), nullptr);
  const auto latched = receiver.liveness.LatchPublicationFault(
      TypedError::Make("program_bbkey_publication_failed"));
  ASSERT_TRUE(latched.has_value());
  const LivenessStatus status = receiver.liveness.Status();
  ASSERT_TRUE(status.fault.has_value());
  EXPECT_EQ(*latched, status.fault->reference);
  EXPECT_EQ(status.receiver_status_sequence, 3U);
  EXPECT_FALSE(receiver.liveness.ClearPublicationFault("sha256:" + std::string(64U, '0')));
  EXPECT_TRUE(receiver.liveness.ClearPublicationFault(*latched));
  EXPECT_FALSE(receiver.liveness.Refusal().has_value());
}

// The reference is liveness v3's identity value: the sha256 of the canonical
// JSON {code, details: {}, reason?}, the typed fault digested (OD-517 E-2;
// pinned).
TEST(EngineLiveness, TheFaultReferenceKeepsItsBytes) {
  Receiver receiver;
  EXPECT_EQ(receiver.liveness.LatchPublicationFault(
                TypedError::Make("program_bbkey_publication_failed")),
            "sha256:6762f4a3024b1eba6f41af7f82ed3725aee21c4126574c4e21c0d6659385dcda");
}

// OD-470 (bd): a lost engine link is the engine's component fault, with the
// link's connection-lost code: it replaces a publication fault, is never
// cleared, and gives way only to the internal error.
TEST(EngineLiveness, ALostLinkIsTheLivenessFaultWithItsConnectionLostCode) {
  Receiver receiver;
  ASSERT_NE(receiver.Send(Heartbeat()), nullptr);
  ASSERT_TRUE(
      receiver.liveness.LatchPublicationFault(TypedError::Make("program_bbkey_publication_failed"))
          .has_value());
  receiver.liveness.LatchLinkFault(LinkId::kExecutionHost,
                                   TypedError::Make("execution_owner_connection_lost"));
  EXPECT_EQ(receiver.liveness.Refusal()->code(), "execution_owner_connection_lost");
  const link::P3HeartbeatAck *ack = receiver.Ack(Heartbeat(Sequence(2)));
  ASSERT_NE(ack, nullptr);
  EXPECT_TRUE(ack->command_fenced());
  EXPECT_EQ(ack->runner_fault()->code(), link::P3RunnerFaultCode::execution_owner_connection_lost);
  const std::string reference = ack->fault_reference()->str();
  EXPECT_FALSE(
      receiver.liveness.LatchPublicationFault(TypedError::Make("program_bbkey_publication_failed"))
          .has_value());
  EXPECT_FALSE(receiver.liveness.ClearPublicationFault(reference));
  receiver.liveness.LatchLinkFault(LinkId::kManager, TypedError::Make("manager_connection_lost"));
  EXPECT_EQ(receiver.liveness.Refusal()->code(), "execution_owner_connection_lost");  // the first stays
  receiver.liveness.LatchInternalError(TypedError::Make("program_engine_internal_error"));
  EXPECT_EQ(receiver.liveness.Refusal()->code(), "program_engine_internal_error");
  receiver.liveness.LatchLinkFault(LinkId::kManager, TypedError::Make("manager_connection_lost"));
  EXPECT_EQ(receiver.liveness.Refusal()->code(), "program_engine_internal_error");
}

// OD-638 fix3: a second internal fault (another defect) leaves the first
// one, its cause included, as the engine's fault.
TEST(EngineLiveness, TheFirstInternalErrorKeepsItsCause) {
  Receiver receiver;
  ASSERT_NE(receiver.Send(Heartbeat()), nullptr);
  receiver.liveness.LatchInternalError(
      TypedError::Make("program_engine_internal_error", std::nullopt, {.external_text = "first"}));
  const std::string reference = receiver.liveness.Status().fault->reference;
  receiver.liveness.LatchInternalError(
      TypedError::Make("program_engine_internal_error", std::nullopt, {.external_text = "second"}));
  const LivenessStatus status = receiver.liveness.Status();
  ASSERT_TRUE(status.fault.has_value());
  EXPECT_EQ(status.fault->reference, reference);
  ASSERT_NE(status.fault->error.external_text(), nullptr);
  EXPECT_EQ(status.fault->error.external_text()->text()->string_view(), "first");
}

TEST(EngineLiveness, WithoutTheLivenessSocketOnlyTheFaultFences) {
  Receiver receiver(false);
  EXPECT_FALSE(receiver.liveness.Refusal().has_value());
  receiver.liveness.LatchInternalError(TypedError::Make("program_engine_internal_error"));
  EXPECT_TRUE(receiver.liveness.Refusal().has_value());
}

// --- DL-31: a quiet Manager fences and stops nothing. ---

TEST(EngineLiveness, AQuietManagerFencesNothingOnceReconciled) {
  // No clock is given to the receiver at all: nothing here can expire.
  Receiver receiver;
  ASSERT_NE(receiver.Send(Heartbeat()), nullptr);
  for (int i = 0; i < 1000; ++i)
    EXPECT_FALSE(receiver.liveness.Refusal().has_value());
}

// --- OD-418 (3): the progress a silent engine is detected from. ---

TEST(EngineLiveness, EveryAnswerCarriesTheLoopsProgressAndWhetherWorkIsPending) {
  Receiver receiver;
  const link::P3EngineProgress *progress = receiver.Send(Probe())->message_as_probe_ack()->engine_progress();
  EXPECT_EQ(progress->counter(), 0U);
  EXPECT_FALSE(progress->work_pending());
  receiver.progress.turns.store(41U);
  // Something waits to be read in the loop's epoll set (N7).
  RecordingLog log;
  FakeClock clock;
  EventLoop loop(clock, log);
  EventFdWaiter wake;
  loop.SetWakeFd(wake.fd());
  receiver.progress.epoll_fd.store(loop.epoll_fd());
  wake.Signal();
  progress = receiver.Ack(Heartbeat())->engine_progress();
  EXPECT_EQ(progress->counter(), 41U);
  EXPECT_TRUE(progress->work_pending());
  receiver.progress.epoll_fd.store(-1);
  receiver.progress.in_turn.store(true);  // A turn that does not end.
  EXPECT_TRUE(receiver.Send(Probe())->message_as_probe_ack()->engine_progress()->work_pending());
}

/// Counts the turns; wakes the loop for another one until `stop_at`, then
/// stops it. Throws at `throw_at`.
class CountingClient final : public LoopClient {
 public:
  CountingClient(std::atomic<bool> &stop, EventFdWaiter &wake) : stop_(stop), wake_(wake) {}
  void OnOperatorCommand(OperatorCommand) override {}
  void OnTurnEnd() override {
    if (++turns == throw_at)
      throw std::logic_error("a turn failed");
    if (turns == stop_at)
      stop_.store(true);
    else
      wake_.Signal();
  }
  int turns{0};
  int throw_at{-1};
  int stop_at{-1};

 private:
  std::atomic<bool> &stop_;
  EventFdWaiter &wake_;
};

/// A socket in the loop's epoll set that asks to be served when writable.
class WritableSource final : public LoopSource {
 public:
  WritableSource(int fd, std::atomic<bool> &stop) : fd_(fd), stop_(stop) {}
  [[nodiscard]] int fd() const noexcept override { return fd_; }
  void OnReadable(EventLoop &) override { ++readable; }
  void OnWritable(EventLoop &loop) override {
    ++writable;
    loop.WatchWritable(*this, false);
    stop_.store(true);
  }
  int readable{0};
  int writable{0};

 private:
  int fd_;
  std::atomic<bool> &stop_;
};

// OD-470 (bj) 132: a source that asks for writability is served by
// OnWritable (not OnReadable) once its socket has room, then no more.
TEST(RunUntil, ASourceWatchingWritabilityIsServedWhenItsSocketHasRoom) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  EventFdWaiter wake;
  loop.SetWakeFd(wake.fd());
  int pair[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair), 0);
  std::atomic<bool> stop{false};
  WritableSource source(pair[0], stop);
  loop.AddSource(source);
  loop.WatchWritable(source, true);
  LoopProgress progress;
  loop.RunUntil(stop, progress, [](core::ErrorDTO) { FAIL(); });
  EXPECT_EQ(source.writable, 1);
  EXPECT_EQ(source.readable, 0);
  loop.RemoveSource(source);
  ::close(pair[0]);
  ::close(pair[1]);
}

TEST(RunUntil, TurnsAreCountedAndAWakeIsPendingWorkUntilItsTurn) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  EventFdWaiter wake;
  loop.SetWakeFd(wake.fd());
  std::atomic<bool> stop{false};
  CountingClient client(stop, wake);
  client.stop_at = 3;
  loop.SetClient(client);
  LoopProgress progress;
  progress.epoll_fd.store(loop.epoll_fd());
  wake.Signal();
  EXPECT_TRUE(progress.work_pending());
  loop.RunUntil(stop, progress, [](core::ErrorDTO) { FAIL(); });
  EXPECT_EQ(progress.turns.load(), 3U);
  EXPECT_FALSE(progress.work_pending());
}

TEST(RunUntil, AnExceptionOutOfATurnIsTheInternalErrorOnceAndTheLoopTurnsNoMore) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  EventFdWaiter wake;
  loop.SetWakeFd(wake.fd());
  std::atomic<bool> stop{false};
  CountingClient client(stop, wake);
  client.throw_at = 3;
  loop.SetClient(client);
  LoopProgress progress;
  std::vector<core::ErrorDTO> errors;
  loop.RunUntil(stop, progress, [&](core::ErrorDTO error) {
    errors.push_back(std::move(error));
    // The application ends (OD-122): the stop signal's write.
    stop.store(true);
    wake.Signal();
  });
  ASSERT_EQ(errors.size(), 1U);
  // The escaping exception is outside text on the internal error.
  EXPECT_EQ(errors.front().code, "program_engine_internal_error");
  ASSERT_TRUE(errors.front().external_text != nullptr);
  EXPECT_EQ(errors.front().external_text->text, "a turn failed");
  // Three turns, the third of which failed; then only the wake descriptor.
  EXPECT_EQ(client.turns, 3);
  EXPECT_EQ(progress.turns.load(), 3U);
  EXPECT_FALSE(progress.in_turn.load());
}

/// Always has a deadline 20 ms ahead (the fake clock stands still); stops the
/// loop at the sixth turn.
class WaitingClient final : public LoopClient {
 public:
  WaitingClient(const FakeClock &clock, std::atomic<bool> &stop) : clock_(clock), stop_(stop) {}
  void OnOperatorCommand(OperatorCommand) override {}
  void OnTurnEnd() override {
    if (++turns == 6)
      stop_.store(true);
  }
  [[nodiscard]] std::optional<Nanoseconds> Deadline() const override { return clock_.Now() + 20 * kMs; }
  int turns{0};

 private:
  const FakeClock &clock_;
  std::atomic<bool> &stop_;
};

TEST(RunUntil, AnIdleLoopSleepsUntilItsDeadline) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  EventFdWaiter wake;
  loop.SetWakeFd(wake.fd());
  std::atomic<bool> stop{false};
  WaitingClient client(clock, stop);
  loop.SetClient(client);
  LoopProgress progress;
  const auto begin = std::chrono::steady_clock::now();
  loop.RunUntil(stop, progress, [](core::ErrorDTO) { FAIL(); });
  // Five full waits lie between the six turns: a lower bound, so a slow
  // machine cannot fail it, and a loop that does not sleep does.
  EXPECT_GE(std::chrono::steady_clock::now() - begin, std::chrono::milliseconds(100));
  EXPECT_EQ(client.turns, 6);
}

// A wait the kernel refuses is the engine's internal error, never retried
// without end on a full core.
TEST(RunUntil, AFailedWaitIsTheInternalErrorAndNotRetried) {
  FakeClock clock;
  RecordingLog log;
  EventLoop loop(clock, log);
  EventFdWaiter wake;
  loop.SetWakeFd(wake.fd());
  // The loop's descriptor is no epoll set any more: its waits fail (EINVAL).
  const int other = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(other, 0);
  ASSERT_EQ(::dup3(other, loop.epoll_fd(), O_CLOEXEC), loop.epoll_fd());
  ::close(other);
  std::atomic<bool> stop{false};
  LoopProgress progress;
  std::vector<core::ErrorDTO> errors;
  loop.RunUntil(stop, progress, [&](core::ErrorDTO error) {
    errors.push_back(std::move(error));
    stop.store(true);
  });
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors.front().code, "program_engine_internal_error");
  ASSERT_TRUE(errors.front().external_text != nullptr);
  EXPECT_NE(errors.front().external_text->text.find("epoll_wait"), std::string::npos);
  EXPECT_EQ(progress.turns.load(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
