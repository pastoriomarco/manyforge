// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

// The I/O write model (docs/reference/IO_ARCHITECTURE.md, "The I/O model", "What a write's result means", "Anomalies") with a
// fake adapter for each declared capability set: a numbered bank, per-output
// calls (as the xArm) and a loop-back (as Mock). Grouping and last-wins, one
// command per send period, no repeat, every row of the 11.4 end rule,
// resynchronisation, the serial wrap, numbering at Prepare and restart, Stop
// before and after the send, multi-output results, `automatic_retries`, the
// reactions per anomaly with the node override, and outside changes as edges.

#include <manyforge_core/types/typed_error.hpp>
#include <gtest/gtest.h>

#include <algorithm>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_roboplan/io_write_model.hpp>

#include <cstdlib>
#include <new>

// Counts this thread's allocations while enabled (C2: the I/O write path
// allocates nothing after configuration). One unit per executable: this
// file defines the counting operator new.
namespace {
thread_local bool count_allocations = false;
thread_local std::size_t counted_allocations = 0U;
void *CountedAllocate(const std::size_t size) {
  if (count_allocations) ++counted_allocations;
  if (void *memory = std::malloc(size == 0U ? 1U : size); memory != nullptr) return memory;
  throw std::bad_alloc();
}
[[gnu::noinline]] void CountedDeallocate(void *memory) noexcept { std::free(memory); }
template <typename Call> std::size_t AllocationsDuring(Call &&call) {
  counted_allocations = 0U;
  count_allocations = true;
  call();
  count_allocations = false;
  return counted_allocations;
}
} // namespace
void *operator new(const std::size_t size) { return CountedAllocate(size); }
void *operator new[](const std::size_t size) { return CountedAllocate(size); }
void operator delete(void *memory) noexcept { CountedDeallocate(memory); }
void operator delete[](void *memory) noexcept { CountedDeallocate(memory); }
void operator delete(void *memory, std::size_t) noexcept { CountedDeallocate(memory); }
void operator delete[](void *memory, std::size_t) noexcept { CountedDeallocate(memory); }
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
/// The device's own return code of an unanswered write (on the error itself).
std::optional<std::int64_t> VendorReturn(const manyforge::core::ErrorDTO &error) {
  const auto *arm = error.details.Ascontroller_call();
  return arm == nullptr ? std::nullopt : arm->vendor_return;
}
/// A write the device refused: its typed cause is `io_output_write_failed`, a
/// lean cause (OD-547 phase 1; the device's return comes back with phase 2).
bool RefusedByTheDevice(const manyforge::core::ErrorDTO &error) {
  return error.reason == manyforge::core::ErrorReason::output_refused_by_device && error.cause &&
         error.cause->code == "io_output_write_failed";
}
} // namespace

namespace manyforge::roboplan_backend {
namespace {

using core::ActionOutcome;
using core::IoSignalDirection;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kPeriod = 5 * kMs;
constexpr std::int64_t kStale = 50 * kMs;

/// Inputs I0; outputs Q0..Q15 at positions 1..16 (device index = n).
std::vector<IoBankSignal> Signals() {
  std::vector<IoBankSignal> signals{{"I0", IoSignalDirection::kInput, 0}};
  for (int index = 0; index < 16; ++index)
    signals.push_back({"Q" + std::to_string(index), IoSignalDirection::kOutput, index});
  return signals;
}
constexpr std::size_t Q(const std::size_t index) { return index + 1U; }
constexpr std::uint64_t Bit(const std::size_t index) { return std::uint64_t{1} << index; }

class FakeAdapter final : public IIoDeviceAdapter {
public:
  void ArmTick() override {
    arms.fetch_add(1);
    if (on_arm) on_arm();
  }
  bool Send(const IoCommand &command) override {
    {
      const std::lock_guard lock(mutex);
      commands.push_back(command);
    }
    if (on_send) on_send(command);
    return sends;
  }
  void Ended(const IoCommandRecord &record) override {
    const std::lock_guard lock(mutex);
    records.push_back(record);
  }
  std::size_t Commands() {
    const std::lock_guard lock(mutex);
    return commands.size();
  }
  IoCommand Last() {
    const std::lock_guard lock(mutex);
    return commands.back();
  }

  std::mutex mutex;
  std::atomic<int> arms{0};
  bool sends{true};
  std::function<void()> on_arm;
  std::function<void(const IoCommand &)> on_send;
  std::vector<IoCommand> commands;
  std::vector<IoCommandRecord> records;
};

IoDeviceCapabilities Bank() {
  IoDeviceCapabilities caps;
  caps.send_period_ns = kPeriod;
  caps.evidence = IoAppliedEvidence::kAppliedSequence;
  caps.command_numbering = true;
  caps.not_applied_cycles = 40U;
  caps.stale_after_ns = kStale;
  return caps;
}

IoDeviceCapabilities Calls() {
  IoDeviceCapabilities caps;
  caps.send_period_ns = 10 * kMs;
  caps.evidence = IoAppliedEvidence::kCallAnswers;
  caps.exchange_time_ns = 50 * kMs;
  caps.stale_after_ns = 100 * kMs;
  return caps;
}

IoDeviceCapabilities LoopBack() {
  IoDeviceCapabilities caps;
  caps.send_period_ns = kPeriod;
  caps.evidence = IoAppliedEvidence::kCallAnswers;
  caps.exchange_time_ns = kPeriod;
  caps.stale_after_ns = 0;
  return caps;
}

bool WaitUntil(const std::function<bool()> &condition) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > until) return false;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return true;
}

/// One write node on its own thread.
class Writer final {
public:
  Writer(IoWriteModel &model, std::vector<std::pair<std::size_t, bool>> outputs,
         const std::uint8_t retries = 0U,
         IoAnomalyOverrides reactions = {}) {
    for (const auto &[signal, value] : outputs) request_.Add(signal, value);
    request_.automatic_retries = retries;
    request_.reactions = reactions;
    result_ = std::async(std::launch::async,
                         [this, &model] { return model.Write(request_, stop_.get_token()); });
  }
  void Stop() { stop_.request_stop(); }
  bool Done() const {
    return result_.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  }
  SetOutputResult Result() {
    EXPECT_EQ(result_.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    return result_.get();
  }

private:
  IoWriteRequest request_;
  std::stop_source stop_;
  std::future<SetOutputResult> result_;
};

struct World final {
  explicit World(IoDeviceCapabilities caps = Bank(), IoAnomalyReactions reactions = {})
      : model("plc_io", Signals(), std::move(caps), reactions, clock,
              [this](std::span<const IoAnomalyEvent> events) {
                const std::lock_guard lock(mutex);
                this->events.insert(this->events.end(), events.begin(), events.end());
              }) {
    clock.set(1'000 * kMs);
    model.Attach(adapter);
    model.SetEnabled(true);
  }

  /// A fresh bank sample: `cycle` advances by `cycles`.
  std::vector<core::IoSignalUpdateDTO> State(const std::uint16_t applied, const std::uint64_t outputs,
                                             const std::uint32_t cycles = 1U,
                                             const std::uint64_t refused = 0U,
                                             const std::uint16_t device_code = 0U) {
    std::array<std::uint16_t, kIoDeviceOutputs> codes{};
    for (std::size_t i = 0U; i < kIoDeviceOutputs; ++i) {
      if ((refused & Bit(i)) != 0U) codes[i] = device_code;
    }
    return State(applied, outputs, cycles, refused, codes);
  }
  /// A fresh bank sample with a reason per refused output.
  std::vector<core::IoSignalUpdateDTO> State(const std::uint16_t applied, const std::uint64_t outputs,
                                             const std::uint32_t cycles, const std::uint64_t refused,
                                             const std::array<std::uint16_t, kIoDeviceOutputs> &codes) {
    cycle += cycles;
    clock.advance(kPeriod);
    IoObservation sample;
    sample.received_at_ns = clock.now();
    sample.cycle = cycle;
    sample.applied_seq = applied;
    sample.outputs = outputs;
    sample.refused = refused;
    sample.device_code = codes;
    sample.seq_errors = seq_errors;
    sample.seq_error_expected = expected;
    sample.seq_error_received = received;
    return model.OnObservation(sample);
  }
  /// A stream sample without numbering (`kCallAnswers`).
  void Stream(const std::uint64_t outputs, const std::int64_t after = 10 * kMs) {
    clock.advance(after);
    IoObservation sample;
    sample.received_at_ns = clock.now();
    sample.outputs = outputs;
    static_cast<void>(model.OnObservation(sample));
  }
  /// Wait for a newly grouped write before ticking. Retries bypass the table.
  IoCommand Send() {
    EXPECT_TRUE(WaitUntil([&] { return model.Status(clock.now()).waiting > 0U; }));
    return SendArmed();
  }
  IoCommand SendArmed() {
    const auto before = adapter.Commands();
    EXPECT_TRUE(model.Armed());
    static_cast<void>(model.Tick());
    if (adapter.Commands() != before + 1U) {
      ADD_FAILURE() << "the tick sent " << adapter.Commands() - before << " commands, not one";
      return {};
    }
    return adapter.Last();
  }
  std::vector<IoAnomalyEvent> Events() {
    const std::lock_guard lock(mutex);
    return events;
  }

  core::FakeClock clock;
  FakeAdapter adapter;
  std::mutex mutex;
  std::vector<IoAnomalyEvent> events;
  IoWriteModel model;
  std::uint32_t cycle{100U};
  std::uint16_t seq_errors{0U};
  std::uint16_t expected{0U};
  std::uint16_t received{0U};
};

/// A world whose bank applied seq `applied` (numbering from `applied + 1`).
std::unique_ptr<World> Started(const std::uint16_t applied = 9U,
                               IoAnomalyReactions reactions = {}) {
  auto world = std::make_unique<World>(Bank(), reactions);
  static_cast<void>(world->State(applied, 0U));
  return world;
}

/// Waits until `count` outputs wait in the grouping table.
void AwaitWaiting(World &world, const std::size_t count = 1U) {
  ASSERT_TRUE(WaitUntil(
      [&] { return world.model.Status(world.clock.now()).waiting == count; }));
}
void AwaitArmed(World &world) { AwaitWaiting(world); }

// ------------------------------------------------------------- numbered bank

TEST(IoWriteModel, AnAppliedWriteReadBackAsWrittenSucceeds) {
  auto world = Started(9U);
  Writer write(world->model, {{Q(3), true}});
  const auto command = world->Send();
  EXPECT_EQ(command.seq, 10U);
  EXPECT_EQ(command.mask, Bit(3));
  EXPECT_EQ(command.values, Bit(3));
  EXPECT_TRUE(world->model.Status(world->clock.now()).busy);
  // An older sample changes nothing.
  static_cast<void>(world->State(9U, 0U));
  EXPECT_FALSE(write.Done());
  static_cast<void>(world->State(10U, Bit(3)));
  const auto result = write.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(result.detail, IoWriteDetail::kNone);
  EXPECT_FALSE(world->model.Status(world->clock.now()).busy);
  ASSERT_EQ(world->adapter.records.size(), 1U);
  EXPECT_EQ(world->adapter.records[0].outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world->adapter.records[0].outputs, 1U);
}

TEST(IoWriteModel, WritesWithinOneSendPeriodGoOutInOneCommandAndTheLastWins) {
  auto world = Started();
  Writer first(world->model, {{Q(1), true}});
  AwaitArmed(*world);
  Writer second(world->model, {{Q(2), true}});
  AwaitWaiting(*world, 2U);
  Writer third(world->model, {{Q(1), false}});
  // `first` is overwritten at grouping and ends at once (record: superseded).
  const auto overwritten = first.Result();
  EXPECT_EQ(overwritten.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(overwritten.detail, IoWriteDetail::kSuperseded);
  ASSERT_TRUE(WaitUntil([&] { return world->model.Counters().output_overwritten == 1; }));
  const auto command = world->Send();
  EXPECT_EQ(command.mask, Bit(1) | Bit(2));
  EXPECT_EQ(command.values, Bit(2));
  // Group order: the order of the latest write to each output.
  ASSERT_EQ(command.count, 2U);
  EXPECT_EQ(command.order[0], 2U);
  EXPECT_EQ(command.order[1], 1U);
  static_cast<void>(world->State(command.seq, Bit(2)));
  EXPECT_EQ(second.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(third.Result().outcome, ActionOutcome::kSucceeded);
  const auto events = world->Events();
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].anomaly, IoAnomaly::kOutputOverwritten);
  EXPECT_EQ(events[0].signal, Q(1));
  EXPECT_EQ(events[0].written, true);
}

TEST(IoWriteModel, OneCommandPerTickAndNothingIsRepeated) {
  auto world = Started();
  Writer first(world->model, {{Q(1), true}});
  const auto command = world->Send();
  // Nothing waits: the tick sends nothing and stops.
  EXPECT_FALSE(world->model.Tick());
  EXPECT_FALSE(world->model.Armed());
  EXPECT_EQ(world->adapter.Commands(), 1U);
  // A write arriving while a command is in flight goes in the next command.
  Writer second(world->model, {{Q(1), false}});
  const auto next = world->Send();
  EXPECT_EQ(next.seq, static_cast<std::uint16_t>(command.seq + 1U));
  static_cast<void>(world->State(next.seq, 0U));
  EXPECT_EQ(first.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(second.Result().outcome, ActionOutcome::kSucceeded);
  // No externally-set: the read-back of `first` is `second`'s own value.
  EXPECT_EQ(world->model.Counters().output_externally_set, 0);
  EXPECT_FALSE(world->model.Tick());
  EXPECT_EQ(world->adapter.Commands(), 2U);
}

TEST(IoWriteModel, ARefusedOutputFailsWithTheDevicesCode) {
  auto world = Started();
  Writer write(world->model, {{Q(4), true}});
  const auto command = world->Send();
  static_cast<void>(world->State(command.seq, 0U, 1U, Bit(4), 2U));
  const auto result = write.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kFailed);
  ASSERT_TRUE(result.error);
  EXPECT_EQ(result.error->code, "io_output_source_rejected");
  EXPECT_EQ(result.error->reason, core::ErrorReason::output_refused_by_device);
  EXPECT_TRUE(RefusedByTheDevice(*result.error));
  // The output is named on the error; the cause is typed.
  const auto *named = result.error->details.Asio_signal();
  ASSERT_NE(named, nullptr);
  EXPECT_EQ(named->signal_component_id, std::optional<std::string>("plc_io"));
  EXPECT_EQ(named->vendor_code, "2");
  EXPECT_EQ(named->signal_name, std::optional<std::string>("Q4"));
  ASSERT_TRUE(result.error->cause);
  EXPECT_EQ(result.error->cause->code, "io_output_write_failed");
}

TEST(IoWriteModel, AFailedMultiOutputWriteNamesEveryRefusedOutput) {
  auto world = Started();
  Writer write(world->model, {{Q(4), true}, {Q(5), true}, {Q(6), true}});
  const auto command = world->Send();
  // The device refuses two of the three outputs.
  std::array<std::uint16_t, kIoDeviceOutputs> codes{};
  codes[4] = 2U;
  codes[6] = 3U;
  static_cast<void>(world->State(command.seq, 0U, 1U, Bit(4) | Bit(6), codes));
  const auto result = write.Result();
  ASSERT_TRUE(result.error);
  EXPECT_EQ(result.error->code, "io_output_source_rejected");
  const auto *named = result.error->details.Asio_signal();
  ASSERT_NE(named, nullptr);
  EXPECT_EQ(named->signal_name, std::optional<std::string>("Q4"));
  EXPECT_EQ(named->signal_names, (std::vector<std::string>{"Q4", "Q6"}));
  EXPECT_TRUE(RefusedByTheDevice(*result.error));
}

TEST(IoWriteModel, AnOlderRefusalKeepsItsOwnReason) {
  // OD-494: two commands applied before one sample, each refusing a
  // different output; each refusal carries its own device code.
  auto world = Started();
  Writer first(world->model, {{Q(4), true}});
  const auto command = world->Send();
  Writer second(world->model, {{Q(5), true}});
  const auto next = world->Send();
  std::array<std::uint16_t, kIoDeviceOutputs> codes{};
  codes[4] = 2U;
  codes[5] = 7U;
  static_cast<void>(world->State(next.seq, 0U, 1U, Bit(4) | Bit(5), codes));
  const auto older = first.Result();
  ASSERT_TRUE(older.error);
  EXPECT_EQ(older.error->code, "io_output_source_rejected");
  EXPECT_TRUE(RefusedByTheDevice(*older.error));
  const auto newer = second.Result();
  ASSERT_TRUE(newer.error);
  EXPECT_TRUE(RefusedByTheDevice(*newer.error));
  EXPECT_EQ(next.seq, static_cast<std::uint16_t>(command.seq + 1U));
}

TEST(IoWriteModel, AnotherReadBackIsExternallySetAndItsReactionDecides) {
  for (const auto reaction :
       {IoAnomalyReaction::kRecord, IoAnomalyReaction::kAlarm, IoAnomalyReaction::kFailNode}) {
    IoAnomalyReactions reactions;
    reactions.output_externally_set = reaction;
    auto world = Started(9U, reactions);
    Writer write(world->model, {{Q(5), true}});
    const auto command = world->Send();
    static_cast<void>(world->State(command.seq, 0U));
    const auto result = write.Result();
    if (reaction == IoAnomalyReaction::kFailNode) {
      EXPECT_EQ(result.outcome, ActionOutcome::kFailed);
      EXPECT_EQ(result.error->code, "io_output_externally_set");
    } else {
      EXPECT_EQ(result.outcome, ActionOutcome::kSucceeded);
    }
    EXPECT_EQ(world->model.Counters().output_externally_set, 1);
    const auto events = world->Events();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].anomaly, IoAnomaly::kOutputExternallySet);
    EXPECT_EQ(events[0].reaction, reaction);
    EXPECT_EQ(events[0].written, true);
    EXPECT_EQ(events[0].read_back, false);
    // The next sample reports the read-back, from outside.
    bool reported = false;
    for (const auto &update : world->State(command.seq, 0U)) {
      if (update.signal_id.name == "Q5") {
        reported = true;
        EXPECT_EQ(update.source, core::IoSignalSampleSource::kOutside);
      }
    }
    EXPECT_TRUE(reported);
  }
}

TEST(IoWriteModel, NotAppliedWithinKCyclesFailsAndIsNotRetriedByDefault) {
  auto world = Started();
  Writer write(world->model, {{Q(1), true}});
  const auto command = world->Send();
  static_cast<void>(world->State(9U, 0U, 39U));
  EXPECT_FALSE(write.Done());
  static_cast<void>(world->State(9U, 0U, 1U));
  const auto result = write.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(result.error->code, "io_output_not_applied");
  EXPECT_FALSE(world->model.Armed());
  EXPECT_EQ(world->adapter.Commands(), 1U);
  EXPECT_EQ(command.seq, 10U);
  Writer next(world->model, {{Q(2), true}});
  EXPECT_EQ(world->Send().seq, command.seq);
  static_cast<void>(world->State(command.seq, Bit(2)));
  EXPECT_EQ(next.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, ARejectionFailsEveryWriteFromTheExpectedNumberAndResynchronises) {
  auto world = Started(9U);
  Writer lost(world->model, {{Q(1), true}});
  const auto first = world->Send();   // 10: lost on the way
  Writer after(world->model, {{Q(2), true}});
  const auto second = world->Send();  // 11: rejected, the device expects 10
  EXPECT_EQ(second.seq, 11U);
  world->seq_errors = 1U;
  world->expected = 10U;
  world->received = 11U;
  static_cast<void>(world->State(9U, 0U));
  EXPECT_EQ(lost.Result().error->code, "io_output_not_applied");
  EXPECT_EQ(after.Result().error->code, "io_output_not_applied");
  EXPECT_EQ(world->model.Counters().wrong_io_seq_number, 1);
  const auto events = world->Events();
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].anomaly, IoAnomaly::kWrongIoSeqNumber);
  EXPECT_EQ(events[0].seq_expected, 10U);
  EXPECT_EQ(events[0].seq_received, 11U);
  EXPECT_EQ(events[0].signal, std::nullopt);
  // The next command takes the number the device expects.
  Writer next(world->model, {{Q(3), true}});
  EXPECT_EQ(world->Send().seq, 10U);
  // The same rejection reported again counts nothing more.
  static_cast<void>(world->State(10U, Bit(3)));
  EXPECT_EQ(next.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world->model.Counters().wrong_io_seq_number, 1);
  EXPECT_EQ(first.seq, 10U);
}

TEST(IoWriteModel, ARejectionAlarmUsesTheDevicesReaction) {
  IoAnomalyReactions reactions;
  reactions.wrong_io_seq_number = IoAnomalyReaction::kAlarm;
  auto world = Started(9U, reactions);
  Writer write(world->model, {{Q(1), true}});
  static_cast<void>(world->Send());
  world->seq_errors = 3U;
  world->expected = 10U;
  world->received = 12U;
  static_cast<void>(world->State(9U, 0U));
  EXPECT_EQ(write.Result().error->code, "io_output_not_applied");
  EXPECT_EQ(world->model.Counters().wrong_io_seq_number, 3);
  ASSERT_EQ(world->Events().size(), 1U);
  EXPECT_EQ(world->Events()[0].reaction, IoAnomalyReaction::kAlarm);
  EXPECT_EQ(world->Events()[0].count, 3U);
}

TEST(IoWriteModel, AStaleStreamEndsASentWriteUnknownAndAWaitingOneNotSubmitted) {
  auto world = Started();
  Writer sent(world->model, {{Q(1), true}});
  AwaitArmed(*world);
  static_cast<void>(world->Send());
  Writer waiting(world->model, {{Q(2), true}});
  AwaitArmed(*world);
  // The waiting writers end their writes themselves at the stale bound.
  world->clock.advance(kStale + 1);
  const auto unknown = sent.Result();
  EXPECT_EQ(unknown.outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(unknown.error->code, "io_output_acceptance_unknown");
  EXPECT_EQ(waiting.Result().error->code, "io_output_not_submitted");
  EXPECT_TRUE(world->model.Status(world->clock.now()).unknown);
  // A write is refused while the stream is stale.
  IoWriteRequest request;
  request.Add(Q(3), true);
  EXPECT_EQ(world->model.Write(request, {}).error->code, "io_output_not_submitted");
}

TEST(IoWriteModel, ADeviceRestartEndsSentWritesUnknownAndRenumbers) {
  auto world = Started(500U);
  Writer write(world->model, {{Q(1), true}});
  EXPECT_EQ(world->Send().seq, 501U);
  world->cycle = 0U;
  static_cast<void>(world->State(77U, 0U));
  const auto result = write.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(result.error->reason, core::ErrorReason::device_restarted);
  Writer next(world->model, {{Q(1), true}});
  EXPECT_EQ(world->Send().seq, 78U);
  static_cast<void>(world->State(78U, Bit(1)));
  EXPECT_EQ(next.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, PrepareRestartsTheNumberingFromTheNextFreshSample) {
  auto world = Started(5U);
  Writer write(world->model, {{Q(1), true}});
  static_cast<void>(world->Send());
  world->model.Restart();
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kUnknown);
  IoWriteRequest refused;
  refused.Add(Q(1), true);
  EXPECT_EQ(world->model.Write(refused, {}).error->code, "io_output_not_submitted");
  world->seq_errors = 4U;  // the baseline, not counted
  static_cast<void>(world->State(30U, 0U));
  Writer next(world->model, {{Q(1), true}});
  EXPECT_EQ(world->Send().seq, 31U);
  static_cast<void>(world->State(31U, Bit(1)));
  EXPECT_EQ(next.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world->model.Counters().wrong_io_seq_number, 0);
}

TEST(IoWriteModel, SequenceNumbersWrapSerially) {
  auto world = Started(65534U);
  Writer a(world->model, {{Q(1), true}});
  EXPECT_EQ(world->Send().seq, 65535U);
  Writer b(world->model, {{Q(2), true}});
  EXPECT_EQ(world->Send().seq, 0U);
  // `applied_seq` 0 is after 65535: both applied.
  static_cast<void>(world->State(0U, Bit(1) | Bit(2)));
  EXPECT_EQ(a.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(b.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_TRUE(io_seq_after(0U, 65535U));
  EXPECT_FALSE(io_seq_after(65535U, 0U));
  EXPECT_TRUE(io_seq_after(32767U, 0U));
  EXPECT_FALSE(io_seq_after(32768U, 0U));
}

TEST(IoWriteModel, AStopBeforeTheSendRemovesOnlyThatWrite) {
  auto world = Started();
  Writer stopped(world->model, {{Q(1), true}});
  Writer kept(world->model, {{Q(2), true}});
  AwaitWaiting(*world, 2U);
  stopped.Stop();
  const auto result = stopped.Result();
  EXPECT_EQ(result.error->code, "component_action_interrupted_by_stop");
  const auto command = world->Send();
  EXPECT_EQ(command.mask, Bit(2));
  static_cast<void>(world->State(command.seq, Bit(2)));
  EXPECT_EQ(kept.Result().outcome, ActionOutcome::kSucceeded);
}

// ArmTick runs with the model unlocked, before Write can wake and withdraw
// its request. Run the device tick in this window, with no scheduler race.
TEST(IoWriteModel, TheTickSeesStopBeforeTheWriterCanWithdrawItsBatch) {
  for (const bool replay : {false, true}) {
    auto world = Started();
    world->adapter.records.reserve(1U);
    std::stop_source stop;
    IoWriteRequest request;
    request.Add(Q(2), true);
    request.Add(Q(1), false);
    request.automatic_retries = 1U;
    world->adapter.on_arm = [&] {
      if (world->adapter.arms.load() != 1) return;
      if (replay) {
        static_cast<void>(world->SendArmed());
        static_cast<void>(world->State(9U, 0U, 40U));  // number 10 is due again
        world->clock.advance(kMs);
      }
      stop.request_stop();
      EXPECT_EQ(AllocationsDuring([&] { static_cast<void>(world->model.Tick()); }), 0U);
      // Answer an unexpected send too, so a regression fails without hanging.
      if (world->adapter.Commands() > (replay ? 1U : 0U))
        static_cast<void>(world->State(10U, Bit(2)));
    };
    const auto result = world->model.Write(request, stop.get_token());
    EXPECT_EQ(world->adapter.Commands(), replay ? 1U : 0U);
    ASSERT_EQ(world->adapter.records.size(), replay ? 1U : 0U);
    if (replay) {
      EXPECT_EQ(world->adapter.records.front().decided_at_ns, world->clock.now());
    }
    EXPECT_FALSE(world->model.Armed());
    EXPECT_FALSE(world->model.Status(world->clock.now()).busy);
    EXPECT_EQ(result.outcome, ActionOutcome::kFailed);
    ASSERT_TRUE(result.error);
    EXPECT_EQ(result.error->code, "component_action_interrupted_by_stop");
    EXPECT_EQ(result.error->reason, core::ErrorReason::stop_before_output_sent);
  }
}

TEST(IoWriteModel, AStopAfterTheSendLetsTheWriteComplete) {
  auto world = Started();
  Writer write(world->model, {{Q(1), true}});
  const auto command = world->Send();
  write.Stop();
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  EXPECT_FALSE(write.Done());
  static_cast<void>(world->State(command.seq, Bit(1)));
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, AStopRequestedBeforeTheWriteSendsNothing) {
  auto world = Started();
  IoWriteRequest request;
  request.Add(Q(1), true);
  std::stop_source stop;
  stop.request_stop();
  EXPECT_EQ(world->model.Write(request, stop.get_token()).error->code,
            "component_action_interrupted_by_stop");
  EXPECT_FALSE(world->model.Armed());
}

TEST(IoWriteModel, AMultiOutputWriteHasOneResult) {
  auto world = Started();
  // Refused output: failed.
  Writer refused(world->model, {{Q(1), true}, {Q(2), true}});
  auto command = world->Send();
  EXPECT_EQ(command.mask, Bit(1) | Bit(2));
  static_cast<void>(world->State(command.seq, Bit(1), 1U, Bit(2), 7U));
  EXPECT_EQ(refused.Result().error->code, "io_output_source_rejected");
  // One output overwritten by another node: succeeded, superseded.
  Writer multi(world->model, {{Q(3), true}, {Q(4), true}});
  AwaitWaiting(*world, 2U);
  Writer later(world->model, {{Q(4), false}});
  ASSERT_TRUE(WaitUntil([&] { return world->model.Counters().output_overwritten == 1; }));
  command = world->Send();
  static_cast<void>(world->State(command.seq, Bit(1) | Bit(3)));
  const auto result = multi.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(result.detail, IoWriteDetail::kSuperseded);
  EXPECT_EQ(later.Result().outcome, ActionOutcome::kSucceeded);
  // A restart while sent: unknown.
  Writer unknown(world->model, {{Q(5), true}, {Q(6), true}});
  static_cast<void>(world->Send());
  world->cycle = 0U;
  static_cast<void>(world->State(1U, 0U));
  EXPECT_EQ(unknown.Result().outcome, ActionOutcome::kUnknown);
  // A name twice is refused before anything is sent.
  IoWriteRequest twice;
  twice.Add(Q(7), true);
  twice.Add(Q(7), false);
  const auto duplicate = world->model.Write(twice, {});
  EXPECT_EQ(duplicate.error->code, "io_signal_unknown");
  EXPECT_EQ(duplicate.error->reason, core::ErrorReason::multi_output_write_duplicate);
}

TEST(IoWriteModel, AutomaticRetriesResendOnlyANotAppliedWrite) {
  auto world = Started();
  Writer write(world->model, {{Q(1), true}}, 2U);
  auto command = world->Send();
  static_cast<void>(world->State(9U, 0U, 40U));
  // A dropped frame with no rejection reuses the expected number.
  auto retry = world->SendArmed();
  EXPECT_EQ(retry.seq, command.seq);
  EXPECT_EQ(retry.values, command.values);
  EXPECT_EQ(retry.mask, Bit(1));
  EXPECT_FALSE(write.Done());
  static_cast<void>(world->State(retry.seq, Bit(1)));
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kSucceeded);

  // A refusal is never retried.
  Writer refused(world->model, {{Q(2), true}}, 3U);
  command = world->Send();
  static_cast<void>(world->State(command.seq, Bit(1), 1U, Bit(2), 1U));
  EXPECT_EQ(refused.Result().error->code, "io_output_source_rejected");
  EXPECT_FALSE(world->model.Armed());

  // An unknown effect is never retried.
  Writer unknown(world->model, {{Q(3), true}}, 3U);
  static_cast<void>(world->Send());
  world->clock.advance(kStale + 1);
  EXPECT_EQ(unknown.Result().outcome, ActionOutcome::kUnknown);
  EXPECT_FALSE(world->model.Armed());
}

TEST(IoWriteModel, AnIdenticalRetryPrecedesNewWritesAndALateDuplicateHasNoEffect) {
  auto world = Started(65535U);
  Writer write(world->model, {{Q(2), false}, {Q(1), true}}, 1U);
  const auto original = world->Send();
  static_cast<void>(world->State(65535U, 0U, 40U));
  Writer newer(world->model, {{Q(3), true}, {Q(1), false}});
  AwaitWaiting(*world, 2U);
  const auto retry = world->SendArmed();
  EXPECT_EQ(retry.seq, 0U);
  EXPECT_EQ(retry.seq, original.seq);
  EXPECT_EQ(retry.mask, original.mask);
  EXPECT_EQ(retry.values, original.values);
  // The PLC consumes only its next sequence. The old copy arrives second.
  std::uint16_t applied = 65535U;
  std::uint64_t outputs = 0U;
  int applications = 0;
  for (const auto &frame : {retry, original}) {
    if (frame.seq == static_cast<std::uint16_t>(applied + 1U)) {
      outputs = (outputs & ~frame.mask) | frame.values;
      applied = frame.seq;
      ++applications;
    }
    static_cast<void>(world->State(applied, outputs));
  }
  EXPECT_EQ(applications, 1);
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kSucceeded);
  const auto next = world->Send();
  EXPECT_EQ(next.seq, 1U);
  EXPECT_EQ(next.mask, Bit(3) | Bit(1));
  EXPECT_EQ(next.values, Bit(3));
  static_cast<void>(world->State(next.seq, next.values));
  EXPECT_EQ(newer.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, RejectionReplaysTheOriginalFramesInOrder) {
  auto world = Started();
  Writer first(world->model, {{Q(1), true}}, 1U);
  const auto one = world->Send();
  Writer second(world->model, {{Q(2), true}}, 1U);
  const auto two = world->Send();
  world->seq_errors = 1U;
  world->expected = one.seq;
  world->received = two.seq;
  static_cast<void>(world->State(9U, 0U));
  for (const auto &frame : {one, two}) {
    const auto retry = world->SendArmed();
    EXPECT_EQ(retry.seq, frame.seq);
    EXPECT_EQ(retry.mask, frame.mask);
    EXPECT_EQ(retry.values, frame.values);
  }
  static_cast<void>(world->State(two.seq, Bit(1) | Bit(2)));
  EXPECT_EQ(first.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(second.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, AStopWithdrawsAPendingRetryBeforeTheNextTick) {
  auto world = Started();
  Writer write(world->model, {{Q(1), true}}, 1U);
  static_cast<void>(world->Send());
  static_cast<void>(world->State(9U, 0U, 40U));
  write.Stop();
  EXPECT_EQ(write.Result().error->code, "component_action_interrupted_by_stop");
  EXPECT_FALSE(world->model.Tick());
  EXPECT_EQ(world->adapter.Commands(), 1U);
}

TEST(IoWriteModel, ALateOriginalBeforeTheRetryTickSettlesTheWrite) {
  auto world = Started();
  Writer write(world->model, {{Q(1), true}}, 1U);
  const auto original = world->Send();
  static_cast<void>(world->State(9U, 0U, 40U));
  static_cast<void>(world->State(original.seq, original.values));
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_FALSE(world->model.Tick());
  EXPECT_EQ(world->adapter.Commands(), 1U);
  Writer next(world->model, {{Q(2), true}});
  EXPECT_EQ(world->Send().seq, 11U);
  static_cast<void>(world->State(11U, Bit(1) | Bit(2)));
  EXPECT_EQ(next.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, AGroupedFrameCannotRepeatAnOutputWithNoRetryBudget) {
  auto world = Started();
  Writer once(world->model, {{Q(1), true}});
  Writer retryable(world->model, {{Q(2), true}}, 2U);
  AwaitWaiting(*world, 2U);
  EXPECT_EQ(world->Send().mask, Bit(1) | Bit(2));
  static_cast<void>(world->State(9U, 0U, 40U));
  EXPECT_EQ(once.Result().error->code, "io_output_not_applied");
  EXPECT_EQ(retryable.Result().error->code, "io_output_not_applied");
  EXPECT_FALSE(world->model.Tick());
  EXPECT_EQ(world->adapter.Commands(), 1U);
}

// S1: frame 10 lost, the device rejects 11 and 12 once each; 12's rejection
// arrives after the resend of 10 is on the wire. It is counted, but neither
// rewinds again nor charges a budget: every write succeeds with one resend,
// and no number is used twice beyond the replay.
TEST(IoWriteModel, ALateSecondRejectionDuringAReplayIsOnlyCounted) {
  auto world = Started();
  Writer a(world->model, {{Q(1), true}}, 1U);
  const auto one = world->Send();
  Writer b(world->model, {{Q(2), true}}, 1U);
  const auto two = world->Send();
  Writer c(world->model, {{Q(3), true}}, 1U);
  const auto three = world->Send();
  world->seq_errors = 1U;
  world->expected = one.seq;
  world->received = two.seq;
  static_cast<void>(world->State(9U, 0U));
  EXPECT_EQ(world->SendArmed().seq, one.seq);
  world->seq_errors = 2U;
  world->received = three.seq;
  static_cast<void>(world->State(9U, 0U));
  EXPECT_EQ(world->model.Counters().wrong_io_seq_number, 2);
  EXPECT_EQ(world->SendArmed().seq, two.seq);
  EXPECT_EQ(world->SendArmed().seq, three.seq);
  EXPECT_FALSE(world->model.Tick());
  static_cast<void>(world->State(three.seq, Bit(1) | Bit(2) | Bit(3)));
  EXPECT_EQ(a.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(b.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(c.Result().outcome, ActionOutcome::kSucceeded);
  std::vector<std::uint16_t> seqs;
  for (const auto &command : world->adapter.commands) seqs.push_back(command.seq);
  EXPECT_EQ(seqs, (std::vector<std::uint16_t>{10U, 11U, 12U, 10U, 11U, 12U}));
  const auto events = world->Events();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[1].anomaly, IoAnomaly::kWrongIoSeqNumber);
  EXPECT_EQ(events[1].seq_expected, 10U);
  EXPECT_EQ(events[1].seq_received, 12U);
  // Numbering goes on after the replay.
  Writer next(world->model, {{Q(4), true}});
  EXPECT_EQ(world->Send().seq, 13U);
  static_cast<void>(world->State(13U, Bit(1) | Bit(2) | Bit(3) | Bit(4)));
  EXPECT_EQ(next.Result().outcome, ActionOutcome::kSucceeded);
}

// A lost resend is caught by the K-cycle wait, which charges the budget again.
TEST(IoWriteModel, ALostResendIsCaughtByTheKCycleWait) {
  auto world = Started();
  Writer a(world->model, {{Q(1), true}}, 2U);
  const auto one = world->Send();
  Writer b(world->model, {{Q(2), true}}, 2U);
  const auto two = world->Send();
  world->seq_errors = 1U;
  world->expected = one.seq;
  world->received = two.seq;
  static_cast<void>(world->State(9U, 0U));
  EXPECT_EQ(world->SendArmed().seq, one.seq); // lost again
  EXPECT_EQ(world->SendArmed().seq, two.seq); // rejected, expects 10
  world->seq_errors = 2U;
  static_cast<void>(world->State(9U, 0U));
  EXPECT_FALSE(world->model.Tick());
  static_cast<void>(world->State(9U, 0U, 40U));
  EXPECT_EQ(world->SendArmed().seq, one.seq);
  EXPECT_EQ(world->SendArmed().seq, two.seq);
  static_cast<void>(world->State(two.seq, Bit(1) | Bit(2)));
  EXPECT_EQ(a.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(b.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world->adapter.Commands(), 6U);
}

// A frame holding a write with no retries left ends the replay: it and every
// later frame end not applied, whatever their budget; earlier frames resend.
TEST(IoWriteModel, AMixedBudgetSuffixReplaysUpToTheFirstFrameWithoutBudget) {
  auto world = Started();
  Writer a(world->model, {{Q(1), true}}, 1U);
  const auto one = world->Send();
  Writer b(world->model, {{Q(2), true}}, 0U);
  const auto two = world->Send();
  Writer c(world->model, {{Q(3), true}}, 2U);
  static_cast<void>(world->Send());
  world->seq_errors = 1U;
  world->expected = one.seq;
  world->received = two.seq;
  static_cast<void>(world->State(9U, 0U));
  EXPECT_EQ(b.Result().error->code, "io_output_not_applied");
  EXPECT_EQ(c.Result().error->code, "io_output_not_applied");
  const auto retry = world->SendArmed();
  EXPECT_EQ(retry.seq, one.seq);
  EXPECT_EQ(retry.mask, Bit(1));
  EXPECT_FALSE(world->model.Tick());
  static_cast<void>(world->State(one.seq, Bit(1)));
  EXPECT_EQ(a.Result().outcome, ActionOutcome::kSucceeded);
  Writer next(world->model, {{Q(4), true}});
  EXPECT_EQ(world->Send().seq, two.seq);
  EXPECT_EQ(world->adapter.Commands(), 5U);
  static_cast<void>(world->State(two.seq, Bit(1) | Bit(4)));
  EXPECT_EQ(next.Result().outcome, ActionOutcome::kSucceeded);
}

// A Stop of one request inside a replay suffix: its write ends stopped, the
// later frames not applied; the earlier frame still resends.
TEST(IoWriteModel, AStopInsideAReplaySuffixEndsThatWriteStoppedAndTheRestNotApplied) {
  auto world = Started();
  Writer a(world->model, {{Q(1), true}}, 1U);
  const auto one = world->Send();
  Writer b(world->model, {{Q(2), true}}, 1U);
  const auto two = world->Send();
  Writer c(world->model, {{Q(3), true}}, 1U);
  static_cast<void>(world->Send());
  world->seq_errors = 1U;
  world->expected = one.seq;
  world->received = two.seq;
  static_cast<void>(world->State(9U, 0U));
  b.Stop();
  EXPECT_EQ(b.Result().error->code, "component_action_interrupted_by_stop");
  EXPECT_EQ(c.Result().error->code, "io_output_not_applied");
  const auto retry = world->SendArmed();
  EXPECT_EQ(retry.seq, one.seq);
  EXPECT_FALSE(world->model.Tick());
  static_cast<void>(world->State(one.seq, Bit(1)));
  EXPECT_EQ(a.Result().outcome, ActionOutcome::kSucceeded);
}

// Leaving enabled with a replay pending: the frames sent and proven not
// applied end not applied; a write never sent ends not submitted.
TEST(IoWriteModel, DisablingWithAReplayPendingEndsItNotApplied) {
  auto world = Started();
  Writer sent(world->model, {{Q(1), true}}, 1U);
  static_cast<void>(world->Send());
  static_cast<void>(world->State(9U, 0U, 40U));
  Writer waiting(world->model, {{Q(2), true}});
  AwaitWaiting(*world);
  world->model.SetEnabled(false);
  EXPECT_EQ(sent.Result().error->code, "io_output_not_applied");
  EXPECT_EQ(waiting.Result().error->code, "io_output_not_submitted");
  EXPECT_FALSE(world->model.Tick());
  EXPECT_EQ(world->adapter.Commands(), 1U);
}

TEST(IoWriteModel, RetriesRunOutAndTheWriteFails) {
  auto world = Started();
  Writer write(world->model, {{Q(1), true}}, 1U);
  static_cast<void>(world->Send());
  static_cast<void>(world->State(9U, 0U, 40U));
  static_cast<void>(world->SendArmed());
  static_cast<void>(world->State(9U, 0U, 40U));
  EXPECT_EQ(write.Result().error->code, "io_output_not_applied");
  EXPECT_EQ(world->adapter.Commands(), 2U);
}

TEST(IoWriteModel, AFailNodeOverwriteIsNotRetriedAndTheNodeOverrideWins) {
  IoAnomalyReactions fail;
  fail.output_overwritten = IoAnomalyReaction::kFailNode;
  // Device: fail_node; this node overrides to record.
  auto world = Started(9U, fail);
  IoAnomalyOverrides record;
  record.output_overwritten = IoAnomalyReaction::kRecord;
  Writer overridden(world->model, {{Q(1), true}}, 0U, record);
  AwaitArmed(*world);
  Writer newer(world->model, {{Q(1), false}});
  ASSERT_TRUE(WaitUntil([&] { return world->model.Counters().output_overwritten == 1; }));
  const auto result = overridden.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(result.detail, IoWriteDetail::kSuperseded);
  // Device setting applies to a node without an override.
  Writer failing(world->model, {{Q(2), true}});
  AwaitWaiting(*world, 2U);
  Writer newest(world->model, {{Q(2), false}});
  const auto failed = failing.Result();
  EXPECT_EQ(failed.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(failed.error->code, "io_output_overwritten");
  const auto command = world->Send();
  static_cast<void>(world->State(command.seq, 0U));
  EXPECT_EQ(newer.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(newest.Result().outcome, ActionOutcome::kSucceeded);
  // A node that overrides another anomaly only keeps the device's setting for
  // this one (per anomaly, not as a whole).
  IoAnomalyOverrides other;
  other.output_externally_set = IoAnomalyReaction::kAlarm;
  Writer partial(world->model, {{Q(3), true}}, 0U, other);
  AwaitArmed(*world);
  Writer replacement(world->model, {{Q(3), false}});
  const auto partial_result = partial.Result();
  EXPECT_EQ(partial_result.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(partial_result.error->code, "io_output_overwritten");
  const auto last = world->Send();
  static_cast<void>(world->State(last.seq, 0U));
  EXPECT_EQ(replacement.Result().outcome, ActionOutcome::kSucceeded);
  const auto events = world->Events();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[0].reaction, IoAnomalyReaction::kRecord);
  EXPECT_EQ(events[1].reaction, IoAnomalyReaction::kFailNode);
  EXPECT_EQ(events[2].reaction, IoAnomalyReaction::kFailNode);
}

TEST(IoWriteModel, AnOutsideChangeCountsOncePerChangeAndFailNodeRecordsIt) {
  IoAnomalyReactions reactions;
  reactions.output_externally_set = IoAnomalyReaction::kFailNode;
  auto world = Started(9U, reactions);
  static_cast<void>(world->State(9U, Bit(7)));
  static_cast<void>(world->State(9U, Bit(7)));
  static_cast<void>(world->State(9U, 0U));
  EXPECT_EQ(world->model.Counters().output_externally_set, 2);
  const auto events = world->Events();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].reaction, IoAnomalyReaction::kRecord);
  EXPECT_EQ(events[0].read_back, true);
  EXPECT_EQ(events[1].read_back, false);
  world->model.ResetCounters();
  EXPECT_EQ(world->model.Counters(), IoAnomalyCounters{});
  // A repeated cycle is not fresh: nothing is reported.
  IoObservation repeat;
  repeat.cycle = world->cycle;
  repeat.outputs = Bit(7);
  EXPECT_TRUE(world->model.OnObservation(repeat).empty());
}

// OD-499 (51) (i): a sample's updates are the model's fixed-capacity
// storage, one per signal, written in place: every sample returns the same
// storage, never grown.
TEST(IoWriteModel, ASamplesUpdatesAreTheModelsFixedStorage) {
  auto world = Started();
  const auto at = [&](const std::uint64_t outputs) {
    world->cycle += 1U;
    world->clock.advance(kPeriod);
    IoObservation sample;
    sample.received_at_ns = world->clock.now();
    sample.cycle = world->cycle;
    sample.outputs = outputs;
    return &world->model.OnObservation(sample);
  };
  const auto *first = at(0U);
  const auto signals = world->model.signals().size();
  ASSERT_EQ(first->size(), signals);
  const auto *storage = first->data();
  const auto capacity = first->capacity();
  const auto *second = at(Bit(7));
  EXPECT_EQ(second, first);
  EXPECT_EQ(second->data(), storage);
  EXPECT_EQ(second->capacity(), capacity);
  ASSERT_EQ(second->size(), signals);
  const auto q7 = std::find_if(second->begin(), second->end(), [&](const auto &update) {
    return update.signal_id.name == world->model.signals()[Q(7)].name;
  });
  ASSERT_NE(q7, second->end());
  EXPECT_EQ(q7->value, true);
}

TEST(IoWriteModel, DisablingEndsWaitingWritesNotSubmittedAndAFailedSendReusesTheNumber) {
  auto world = Started();
  Writer waiting(world->model, {{Q(1), true}});
  AwaitArmed(*world);
  world->model.SetEnabled(false);
  EXPECT_EQ(waiting.Result().error->code, "io_output_not_submitted");
  world->model.SetEnabled(true);
  world->adapter.sends = false;
  Writer unsent(world->model, {{Q(1), true}});
  EXPECT_EQ(world->Send().seq, 10U);
  EXPECT_EQ(unsent.Result().error->code, "io_output_not_submitted");
  world->adapter.sends = true;
  Writer next(world->model, {{Q(1), true}});
  EXPECT_EQ(world->Send().seq, 10U);
  static_cast<void>(world->State(10U, Bit(1)));
  EXPECT_EQ(next.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, AnomalyReactionsParse) {
  using content_identity::CanonicalValue;
  const auto reactions = io_anomaly_reactions_from_value(CanonicalValue(CanonicalValue::Object{
      {"output_overwritten", CanonicalValue("fail_node")},
      {"wrong_io_seq_number", CanonicalValue("alarm")}}));
  EXPECT_EQ(reactions.output_overwritten, IoAnomalyReaction::kFailNode);
  EXPECT_EQ(reactions.wrong_io_seq_number, IoAnomalyReaction::kAlarm);
  EXPECT_EQ(reactions.output_externally_set, IoAnomalyReaction::kRecord);
  EXPECT_THROW(static_cast<void>(io_anomaly_reactions_from_value(CanonicalValue(
                   CanonicalValue::Object{{"wrong_io_seq_number", CanonicalValue("fail_node")}}))),
               manyforge::core::ProblemError);
  EXPECT_THROW(static_cast<void>(io_anomaly_reactions_from_value(
                   CanonicalValue(CanonicalValue::Object{{"other", CanonicalValue("record")}}))),
               manyforge::core::ProblemError);
}

// ---------------------------------------------------- per-output calls (xArm)

std::unique_ptr<World> StartedCalls() {
  auto world = std::make_unique<World>(Calls());
  world->Stream(0U);
  return world;
}

TEST(IoWriteModel, CallsAnsweredThenReadBackSucceed) {
  auto world = StartedCalls();
  Writer write(world->model, {{Q(2), true}});
  const auto command = world->Send();
  // Read back before the answer: not yet.
  world->Stream(Bit(2), kMs);
  EXPECT_FALSE(write.Done());
  world->model.OnCallAnswer(command.seq, 2U, IoCallAnswer::kApplied);
  world->Stream(0U, kMs);  // an old frame
  EXPECT_FALSE(write.Done());
  world->Stream(Bit(2), kMs);
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, ARefusedCallCarriesItsTypedCause) {
  auto world = StartedCalls();
  Writer write(world->model, {{Q(1), true}});
  const auto command = world->Send();
  world->model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kRefused, 9);
  const auto result = write.Result();
  EXPECT_EQ(result.error->code, "io_output_source_rejected");
  EXPECT_TRUE(RefusedByTheDevice(*result.error));
}

TEST(IoWriteModel, ATransportFailureIsUnknownEvenWithRetriesAvailable) {
  auto world = StartedCalls();
  for (const int code : {3, 8}) {
    Writer write(world->model, {{Q(1), true}}, 3U);
    const auto command = world->Send();
    world->model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kUnknown, code);
    const auto result = write.Result();
    EXPECT_EQ(result.outcome, ActionOutcome::kUnknown);
    ASSERT_TRUE(result.error);
    EXPECT_EQ(VendorReturn(*result.error), code);
    EXPECT_FALSE(world->model.Tick());
  }
  EXPECT_EQ(world->adapter.Commands(), 2U);
}

TEST(IoWriteModel, AnAnsweredWriteWithDifferentReadBackReportsAnOutsideChange) {
  auto world = StartedCalls();
  Writer answered(world->model, {{Q(1), true}});
  auto command = world->Send();
  world->model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  for (int sample = 0; sample < 5; ++sample) world->Stream(0U);
  EXPECT_FALSE(answered.Done());
  world->Stream(0U, 1 * kMs);
  EXPECT_EQ(answered.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world->model.Counters().output_externally_set, 1);
  IoAnomalyOverrides reactions;
  reactions.output_externally_set = IoAnomalyReaction::kFailNode;
  Writer failing(world->model, {{Q(1), true}}, 3U, reactions);
  command = world->Send();
  world->model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  world->Stream(0U, 51 * kMs);
  EXPECT_EQ(failing.Result().error->code, "io_output_externally_set");
  EXPECT_FALSE(world->model.Armed());
  EXPECT_FALSE(world->model.Status(world->clock.now()).busy);
}

// OD-554 (2), maintainer 2026-12-13: an unanswered call waits for its
// answer (the SDK call always returns); no exchange-time cut-off.
TEST(IoWriteModel, AnAnswerAfterTheExchangeTimeStillDecidesTheWrite) {
  auto world = StartedCalls();
  // Shown but unanswered, long past the exchange time: still open.
  Writer shown(world->model, {{Q(3), true}});
  auto command = world->Send();
  for (int sample = 0; sample < 20; ++sample) world->Stream(Bit(3));
  EXPECT_FALSE(shown.Done());
  EXPECT_TRUE(world->model.Status(world->clock.now()).busy);
  world->model.OnCallAnswer(command.seq, 3U, IoCallAnswer::kApplied);
  world->Stream(Bit(3), kMs);
  EXPECT_EQ(shown.Result().outcome, ActionOutcome::kSucceeded);
  // Not shown and unanswered: the same; a late refusal carries its typed cause.
  Writer refused(world->model, {{Q(4), true}}, 3U);
  command = world->Send();
  for (int sample = 0; sample < 20; ++sample) world->Stream(Bit(3));
  EXPECT_FALSE(refused.Done());
  world->model.OnCallAnswer(command.seq, 4U, IoCallAnswer::kRefused, 9);
  EXPECT_TRUE(RefusedByTheDevice(*refused.Result().error));
  // A late SDK response timeout: unknown, never retried.
  Writer timed_out(world->model, {{Q(5), true}}, 3U);
  command = world->Send();
  for (int sample = 0; sample < 20; ++sample) world->Stream(Bit(3));
  EXPECT_FALSE(timed_out.Done());
  world->model.OnCallAnswer(command.seq, 5U, IoCallAnswer::kUnknown, 3);
  EXPECT_EQ(timed_out.Result().error->code, "io_output_acceptance_unknown");
  EXPECT_FALSE(world->model.Tick());
  EXPECT_EQ(world->adapter.Commands(), 3U);
  EXPECT_EQ(world->model.Counters().output_externally_set, 0);
}

// The report-lag window starts at the answer: an old sample right after a
// late answer is no outside change.
TEST(IoWriteModel, ALateAnswerThenOneOldSampleIsNoOutsideChange) {
  auto world = StartedCalls();
  Writer write(world->model, {{Q(1), true}});
  const auto command = world->Send();
  for (int sample = 0; sample < 20; ++sample) world->Stream(0U);
  world->model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  world->Stream(0U, kMs); // reported before the output changed
  EXPECT_FALSE(write.Done());
  world->Stream(Bit(1), kMs);
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world->model.Counters().output_externally_set, 0);
  // Still differing beyond the exchange time from the answer: outside.
  Writer outside(world->model, {{Q(2), true}});
  const auto second = world->Send();
  for (int sample = 0; sample < 20; ++sample) world->Stream(Bit(1));
  world->model.OnCallAnswer(second.seq, 2U, IoCallAnswer::kApplied);
  world->Stream(Bit(1), 50 * kMs);
  EXPECT_FALSE(outside.Done());
  world->Stream(Bit(1), kMs);
  EXPECT_EQ(outside.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world->model.Counters().output_externally_set, 1);
}

TEST(IoWriteModel, AStoppedStreamEndsACallUnknown) {
  auto world = StartedCalls();
  Writer write(world->model, {{Q(1), true}});
  const auto command = world->Send();
  world->model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  world->clock.advance(101 * kMs);
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kUnknown);
}

TEST(IoWriteModel, ConcurrentCallWritesToOneOutputCountOverwritten) {
  auto world = StartedCalls();
  Writer first(world->model, {{Q(1), true}});
  AwaitArmed(*world);
  Writer second(world->model, {{Q(1), false}});
  EXPECT_EQ(first.Result().detail, IoWriteDetail::kSuperseded);
  const auto command = world->Send();
  EXPECT_EQ(command.values, 0U);
  world->model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  world->Stream(0U, kMs);
  EXPECT_EQ(second.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world->model.Counters().output_overwritten, 1);
  EXPECT_EQ(world->model.Counters().wrong_io_seq_number, 0);
}

TEST(IoWriteModel, ACallThatNeverLeftIsNotSubmitted) {
  auto world = StartedCalls();
  Writer write(world->model, {{Q(1), true}}, 3U);
  const auto command = world->Send();
  world->model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kNotSent);
  const auto result = write.Result();
  EXPECT_EQ(result.error->code, "io_output_not_submitted");
  EXPECT_EQ(result.error->reason, core::ErrorReason::command_not_published);
  const auto *named = result.error->details.Asio_signal();
  ASSERT_NE(named, nullptr);
  EXPECT_EQ(named->signal_name, std::optional<std::string>("Q1"));
}

// ---------------------------------------------------------------- loop-back

TEST(IoWriteModel, ALoopBackConfirmsAtOnceAndGroupsAlike) {
  World world(LoopBack());
  std::uint64_t outputs = 0U;
  world.adapter.on_send = [&](const IoCommand &command) {
    outputs = (outputs & ~command.mask) | command.values;
    for (std::size_t nth = 0U; nth < command.count; ++nth)
      world.model.OnCallAnswer(command.seq, command.order[nth], IoCallAnswer::kApplied);
    IoObservation sample;
    sample.received_at_ns = world.clock.now();
    sample.outputs = outputs;
    static_cast<void>(world.model.OnObservation(sample));
  };
  Writer first(world.model, {{Q(1), true}});
  AwaitArmed(world);
  Writer second(world.model, {{Q(1), false}});
  ASSERT_TRUE(WaitUntil([&] { return world.model.Counters().output_overwritten == 1; }));
  Writer third(world.model, {{Q(2), true}});
  AwaitWaiting(world, 2U);
  EXPECT_EQ(first.Result().detail, IoWriteDetail::kSuperseded);
  static_cast<void>(world.Send());
  EXPECT_EQ(second.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(third.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.model.Counters().output_overwritten, 1);
  EXPECT_EQ(outputs, Bit(2));
}

TEST(IoWriteModel, CapabilitiesAreChecked) {
  core::FakeClock clock;
  auto caps = Calls();
  caps.command_numbering = true;
  EXPECT_THROW(IoWriteModel("x", Signals(), caps, {}, clock), manyforge::core::ProblemError);
  caps = Bank();
  caps.send_period_ns = 0;
  EXPECT_THROW(IoWriteModel("x", Signals(), caps, {}, clock), manyforge::core::ProblemError);
  caps = Bank();
  caps.send_period_ns = 1;  // too many commands in flight for its end rule
  EXPECT_THROW(IoWriteModel("x", Signals(), caps, {}, clock), manyforge::core::ProblemError);
}

// ------------------------------------------- ROS boolean outputs (OD-495 (7))

IoDeviceCapabilities AnswerOnly() {
  IoDeviceCapabilities caps;
  caps.send_period_ns = 10 * kMs;
  caps.evidence = IoAppliedEvidence::kAnswerOnly;
  // Short, so that a waiting writer's own wake ends it promptly.
  caps.answer_bound_ns = 100 * kMs;
  caps.one_in_flight = true;
  return caps;
}

IoDeviceCapabilities ReadBack() {
  IoDeviceCapabilities caps;
  caps.send_period_ns = 10 * kMs;
  caps.evidence = IoAppliedEvidence::kReadBack;
  caps.exchange_time_ns = 50 * kMs;
  caps.stale_after_ns = 100 * kMs;
  return caps;
}

IoDeviceCapabilities SentOnly() {
  IoDeviceCapabilities caps;
  caps.send_period_ns = 10 * kMs;
  caps.evidence = IoAppliedEvidence::kSentOnly;
  return caps;
}

TEST(IoWriteModel, AnswerOnlyTheAnswerIsTheOutcome) {
  World world(AnswerOnly());
  Writer applied(world.model, {{Q(1), true}});
  auto command = world.Send();
  EXPECT_FALSE(applied.Done());
  world.model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  EXPECT_EQ(applied.Result().outcome, ActionOutcome::kSucceeded);
  Writer refused(world.model, {{Q(2), true}});
  command = world.Send();
  world.model.OnCallAnswer(command.seq, 2U, IoCallAnswer::kRefused, 0);
  const auto result = refused.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(result.error->code, "io_output_source_rejected");
  Writer unsent(world.model, {{Q(3), true}});
  command = world.Send();
  world.model.OnCallAnswer(command.seq, 3U, IoCallAnswer::kNotSent);
  EXPECT_EQ(unsent.Result().error->code, "io_output_not_submitted");
}

TEST(IoWriteModel, AnswerOnlyNoAnswerWithinTheLostPeerBoundIsUnknown) {
  World world(AnswerOnly());
  Writer write(world.model, {{Q(1), true}});
  const auto command = world.Send();
  world.clock.advance(99 * kMs);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(write.Done());
  // The waiting writer ends it itself at the bound.
  world.clock.advance(2 * kMs);
  const auto result = write.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(result.error->code, "io_output_acceptance_unknown");
  EXPECT_EQ(result.error->reason, core::ErrorReason::write_answer_missing);
  // A late answer changes nothing.
  world.model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  EXPECT_FALSE(world.model.Status(world.clock.now()).busy);
}

TEST(IoWriteModel, AnswerOnlyAWaitingWriterEndsItselfAtTheLostPeerBound) {
  // No other entry point runs: the writer waiting before the send learns
  // the call's deadline from the send and ends the write itself.
  auto caps = AnswerOnly();
  caps.answer_bound_ns = 50 * kMs;
  World world(caps);
  Writer write(world.model, {{Q(1), true}});
  static_cast<void>(world.Send());
  world.clock.advance(60 * kMs);
  const auto result = write.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(result.error->reason, core::ErrorReason::write_answer_missing);
}

TEST(IoWriteModel, AnswerOnlyAServerLeavingEndsItsSentWritesUnknownAtOnce) {
  World world(AnswerOnly());
  Writer lost(world.model, {{Q(1), true}});
  static_cast<void>(world.Send());
  Writer other(world.model, {{Q(2), true}});
  const auto command = world.Send();
  world.model.OnLinkLost(Bit(1));
  const auto result = lost.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(result.error->reason, core::ErrorReason::device_service_gone);
  EXPECT_FALSE(other.Done());
  world.model.OnCallAnswer(command.seq, 2U, IoCallAnswer::kApplied);
  EXPECT_EQ(other.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, AnswerOnlyAStopAfterTheSendWaitsForTheRealAnswer) {
  World world(AnswerOnly());
  Writer write(world.model, {{Q(1), true}});
  const auto command = world.Send();
  write.Stop();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  EXPECT_FALSE(write.Done());
  world.model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteModel, AnswerOnlyKeepsOneCallInFlightPerOutput) {
  World world(AnswerOnly());
  Writer first(world.model, {{Q(1), true}});
  const auto command = world.Send();
  Writer second(world.model, {{Q(1), false}});
  Writer other(world.model, {{Q(2), true}});
  AwaitWaiting(world, 2U);
  // Only the free output goes out; output 1 waits for its earlier call, and
  // the tick stops while it only waits for that answer (B6).
  EXPECT_FALSE(world.model.Tick());
  ASSERT_EQ(world.adapter.Commands(), 2U);
  EXPECT_EQ(world.adapter.Last().mask, Bit(2));
  EXPECT_FALSE(world.model.Armed());
  const auto arms = world.adapter.arms.load();
  EXPECT_FALSE(world.model.Tick());
  EXPECT_EQ(world.adapter.Commands(), 2U);
  // The answer frees output 1 and arms the tick.
  world.model.OnCallAnswer(command.seq, 1U, IoCallAnswer::kApplied);
  EXPECT_EQ(first.Result().outcome, ActionOutcome::kSucceeded);
  EXPECT_TRUE(world.model.Armed());
  EXPECT_EQ(world.adapter.arms.load(), arms + 1);
  EXPECT_FALSE(world.model.Tick());
  ASSERT_EQ(world.adapter.Commands(), 3U);
  EXPECT_EQ(world.adapter.Last().mask, Bit(1));
  EXPECT_EQ(world.adapter.Last().values, 0U);
  world.model.OnLinkLost(Bit(1) | Bit(2));
  EXPECT_EQ(second.Result().outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(other.Result().outcome, ActionOutcome::kUnknown);
}

TEST(IoWriteModel, ReadBackShownSucceedsAndNotShownIsNotApplied) {
  World world(ReadBack());
  world.Stream(0U);
  Writer shown(world.model, {{Q(1), true}});
  static_cast<void>(world.Send());
  world.Stream(Bit(1), kMs);
  EXPECT_EQ(shown.Result().outcome, ActionOutcome::kSucceeded);
  Writer missing(world.model, {{Q(2), true}});
  static_cast<void>(world.Send());
  world.Stream(Bit(1), 20 * kMs);
  EXPECT_FALSE(missing.Done());
  world.Stream(Bit(1), 31 * kMs);
  EXPECT_EQ(missing.Result().error->code, "io_output_not_applied");
  Writer stale(world.model, {{Q(3), true}});
  static_cast<void>(world.Send());
  world.clock.advance(101 * kMs);
  EXPECT_EQ(stale.Result().outcome, ActionOutcome::kUnknown);
}

TEST(IoWriteModel, SentOnlyEndsSucceededWithEffectNotObserved) {
  World world(SentOnly());
  Writer write(world.model, {{Q(1), true}});
  static_cast<void>(world.Send());
  const auto result = write.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(result.detail, IoWriteDetail::kEffectNotObserved);
  EXPECT_FALSE(result.error.has_value());
  world.adapter.sends = false;
  Writer unsent(world.model, {{Q(2), true}});
  static_cast<void>(world.Send());
  EXPECT_EQ(unsent.Result().error->code, "io_output_not_submitted");
}

TEST(IoWriteModel, AnOverwrittenAndSentOnlyBatchKeepsBothDetails) {
  World world(SentOnly());
  Writer multi(world.model, {{Q(1), true}, {Q(2), true}});
  AwaitWaiting(world, 2U);
  Writer later(world.model, {{Q(2), false}});
  ASSERT_TRUE(WaitUntil([&] { return world.model.Counters().output_overwritten == 1; }));
  EXPECT_FALSE(multi.Done());
  const auto command = world.Send();
  EXPECT_EQ(command.mask, Bit(1) | Bit(2));
  EXPECT_EQ(command.values, Bit(1));
  const auto result = multi.Result();
  EXPECT_EQ(result.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(result.detail, IoWriteDetail::kSuperseded | IoWriteDetail::kEffectNotObserved);
  EXPECT_FALSE(result.error.has_value());
  EXPECT_EQ(later.Result().detail, IoWriteDetail::kEffectNotObserved);
}

// ------------------------------------------- inbox: callbacks to the tick

// OD-111, OD-498 (h): a ROS callback posts; nothing reaches the model until
// the device tick drains; the drain applies in post order, an answer at its
// receipt time, and a later sample confirms it.
TEST(IoWriteModel, PostsReachTheModelOnlyAtTheDrainInTheirOrder) {
  auto world = StartedCalls();
  Writer write(world->model, {{Q(2), true}});
  const auto command = world->Send();
  const auto answered_at = world->clock.now();
  EXPECT_TRUE(world->model.PostAnswer(command.seq, 2U, IoCallAnswer::kApplied, 0, answered_at));
  // The wake is asked for once until the drain.
  world->clock.advance(kMs);
  IoObservation sample;
  sample.received_at_ns = world->clock.now();
  sample.outputs = Bit(2);
  EXPECT_FALSE(world->model.PostObservation(sample));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  EXPECT_FALSE(write.Done());
  std::vector<std::int64_t> drained;
  world->model.Drain([&](const std::vector<core::IoSignalUpdateDTO> &updates, const std::int64_t at) {
    EXPECT_FALSE(updates.empty());
    drained.push_back(at);
  });
  EXPECT_EQ(drained, (std::vector<std::int64_t>{sample.received_at_ns}));
  EXPECT_EQ(write.Result().outcome, ActionOutcome::kSucceeded);
  // Drained: the next post asks for a wake again.
  EXPECT_TRUE(world->model.PostObservation(sample));
}

TEST(IoWriteModel, LostPeersPostedAreMergedAndAppliedAtTheDrain) {
  World world(AnswerOnly());
  Writer one(world.model, {{Q(1), true}});
  static_cast<void>(world.Send());
  Writer two(world.model, {{Q(2), true}});
  static_cast<void>(world.Send());
  EXPECT_TRUE(world.model.PostLinkLost(Bit(1)));
  EXPECT_FALSE(world.model.PostLinkLost(Bit(2)));
  EXPECT_FALSE(one.Done());
  world.model.Drain([](const std::vector<core::IoSignalUpdateDTO> &, std::int64_t) {});
  EXPECT_EQ(one.Result().outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(two.Result().outcome, ActionOutcome::kUnknown);
}

// C16: the inbox holds every call that can be unanswered at once and two
// stale bounds of samples, rounded up to a power of two; a device that
// applies its answers on its own tick keeps one slot.
TEST(IoWriteModel, TheInboxIsSizedFromTheCapabilities) {
  core::FakeClock clock;
  auto bank = Bank();
  bank.stream_period_ns = kPeriod;  // 10 periods stale: 20 samples
  EXPECT_EQ(IoWriteModel("x", Signals(), bank, {}, clock).inbox_capacity(), 32U);
  auto calls = Calls();
  calls.stream_period_ns = 10 * kMs;  // 34 commands x 16 outputs + 20 samples
  EXPECT_EQ(IoWriteModel("x", Signals(), calls, {}, clock).inbox_capacity(), 1024U);
  EXPECT_EQ(IoWriteModel("x", Signals(), AnswerOnly(), {}, clock).inbox_capacity(), 16U);
  auto loop_back = LoopBack();
  loop_back.callback_delivery = false;
  EXPECT_EQ(IoWriteModel("x", Signals(), loop_back, {}, clock).inbox_capacity(), 2U);
}

// OD-499 (51) (j): a one-output SetBool device derives one slot; the ring
// keeps at least two cells, so a second item unread is a full inbox, never
// an overwrite of the first.
TEST(IoWriteModel, AOneSlotInboxReportsFullInsteadOfOverwriting) {
  IoInbox inbox(1U);
  EXPECT_EQ(inbox.capacity(), 2U);
  IoInbound first;
  first.seq = 1U;
  IoInbound second;
  second.seq = 2U;
  EXPECT_TRUE(inbox.Push(first));
  EXPECT_TRUE(inbox.Push(second));
  EXPECT_FALSE(inbox.Push(second));
  IoInbound popped;
  ASSERT_TRUE(inbox.Pop(popped));
  EXPECT_EQ(popped.seq, 1U);
  ASSERT_TRUE(inbox.Pop(popped));
  EXPECT_EQ(popped.seq, 2U);
  EXPECT_FALSE(inbox.Pop(popped));
}

// C3: a full inbox keeps nothing more and latches the overflow until
// Restart (the component's fault, cleared by Prepare or Recover).
TEST(IoWriteModel, AFullInboxLatchesItsOverflowUntilRestart) {
  World world(AnswerOnly());
  const auto capacity = world.model.inbox_capacity();
  for (std::size_t nth = 0U; nth < capacity; ++nth)
    static_cast<void>(world.model.PostAnswer(1U, 1U, IoCallAnswer::kApplied, 0, 0));
  EXPECT_FALSE(world.model.InboxOverflowed());
  static_cast<void>(world.model.PostAnswer(1U, 1U, IoCallAnswer::kApplied, 0, 0));
  EXPECT_TRUE(world.model.InboxOverflowed());
  world.model.Drain([](const std::vector<core::IoSignalUpdateDTO> &, std::int64_t) {});
  EXPECT_TRUE(world.model.InboxOverflowed());
  world.model.Restart();
  EXPECT_FALSE(world.model.InboxOverflowed());
}

// Several callback threads post while the tick drains: every item arrives
// once, each producer's in its own order.
TEST(IoWriteModel, ConcurrentPostsAreDrainedOnceInEachProducersOrder) {
  auto caps = Calls();
  caps.stream_period_ns = 10 * kMs;
  World world(caps);
  constexpr int kProducers = 4;
  constexpr int kEach = 200;  // 800 < the 1024 slots: never full
  std::atomic<bool> go{false};
  std::atomic<int> done{0};
  std::vector<std::thread> producers;
  for (int producer = 0; producer < kProducers; ++producer)
    producers.emplace_back([&, producer] {
      while (!go.load()) std::this_thread::yield();
      for (int nth = 0; nth < kEach; ++nth) {
        IoObservation sample;
        // The producer and its sequence ride in the inputs; the stamp is
        // unique so every sample is applied.
        sample.inputs = (static_cast<std::uint64_t>(producer) << 32U) |
                        static_cast<std::uint64_t>(nth);
        sample.received_at_ns = 1'000 * kMs + producer * kEach + nth;
        static_cast<void>(world.model.PostObservation(sample));
      }
      done.fetch_add(1);
    });
  std::vector<std::int64_t> seen;
  go.store(true);
  const auto drain = [&] {
    world.model.Drain([&](const std::vector<core::IoSignalUpdateDTO> &, const std::int64_t at) {
      seen.push_back(at);
    });
  };
  while (done.load() < kProducers) drain();
  for (auto &producer : producers) producer.join();
  drain();
  EXPECT_FALSE(world.model.InboxOverflowed());
  ASSERT_EQ(seen.size(), static_cast<std::size_t>(kProducers * kEach));
  std::array<std::int64_t, kProducers> last{};
  last.fill(-1);
  for (const auto at : seen) {
    const auto offset = at - 1'000 * kMs;
    const auto producer = offset / kEach;
    EXPECT_GT(offset % kEach, last[static_cast<std::size_t>(producer)]);
    last[static_cast<std::size_t>(producer)] = offset % kEach;
  }
}

// C2: after configuration the sample path allocates nothing: a callback's
// post, the device tick's drain and `OnObservation` (repeats included).
TEST(IoWriteModel, PostingDrainingAndApplyingSamplesAllocateNothing) {
  auto world = Started();
  std::size_t reported = 0U;
  const auto sample_at = [&](const std::uint32_t cycle, const std::uint64_t inputs) {
    world->clock.advance(kPeriod);
    IoObservation sample;
    sample.received_at_ns = world->clock.now();
    sample.cycle = cycle;
    sample.applied_seq = 9U;
    sample.inputs = inputs;
    return sample;
  };
  // One round first: function-local statics and first-use state.
  world->cycle += 1U;
  {
    const auto first = sample_at(world->cycle, 1U);
    static_cast<void>(world->model.OnObservation(first));
  }
  std::size_t post_allocations = 0U;
  std::size_t drain_allocations = 0U;
  std::size_t apply_allocations = 0U;
  for (int round = 0; round < 50; ++round) {
    world->cycle += 1U;
    const auto fresh = sample_at(world->cycle, static_cast<std::uint64_t>(round & 1));
    post_allocations += AllocationsDuring([&] { static_cast<void>(world->model.PostObservation(fresh)); });
    drain_allocations += AllocationsDuring([&] {
      world->model.Drain([&](const std::vector<core::IoSignalUpdateDTO> &updates, std::int64_t) {
        reported += updates.size();
      });
    });
    // The same cycle again: a repeat reports nothing.
    const auto repeat = sample_at(world->cycle, 1U);
    bool repeat_empty = false;
    apply_allocations += AllocationsDuring([&] { repeat_empty = world->model.OnObservation(repeat).empty(); });
    EXPECT_TRUE(repeat_empty);
  }
  EXPECT_EQ(post_allocations, 0U);
  EXPECT_EQ(drain_allocations, 0U);
  EXPECT_EQ(apply_allocations, 0U);
  EXPECT_EQ(reported, 50U * world->model.signals().size());
}

/// One write on its own thread, counting that thread's allocations from the
/// call to its return.
struct CountedWrite final {
  SetOutputResult result;
  std::size_t allocations{};
};
std::future<CountedWrite> WriteCounted(IoWriteModel &model, const std::size_t signal,
                                       const bool value) {
  return std::async(std::launch::async, [&model, signal, value] {
    IoWriteRequest request;
    request.Add(signal, value);
    CountedWrite counted{SetOutputResult{ActionOutcome::kFailed, std::nullopt}, 0U};
    counted.allocations = AllocationsDuring([&] { counted.result = model.Write(request, {}); });
    return counted;
  });
}

// C2: a write's admission, send tick, end and result allocate nothing after
// configuration (a numbered bank; the fake adapter's storage is reserved).
TEST(IoWriteModel, ABankWriteAllocatesNothingFromAdmissionToResult) {
  auto world = Started(9U);
  world->adapter.commands.reserve(8U);
  world->adapter.records.reserve(8U);
  auto write = WriteCounted(world->model, Q(3), true);
  ASSERT_TRUE(WaitUntil([&] { return world->model.Status(world->clock.now()).waiting > 0U; }));
  EXPECT_EQ(AllocationsDuring([&] { static_cast<void>(world->model.Tick()); }), 0U);
  ASSERT_EQ(world->adapter.Commands(), 1U);
  world->cycle += 1U;
  world->clock.advance(kPeriod);
  IoObservation applied;
  applied.received_at_ns = world->clock.now();
  applied.cycle = world->cycle;
  applied.applied_seq = world->adapter.Last().seq;
  applied.outputs = Bit(3);
  EXPECT_EQ(AllocationsDuring([&] { static_cast<void>(world->model.OnObservation(applied)); }), 0U);
  ASSERT_EQ(write.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  const auto done = write.get();
  EXPECT_EQ(done.result.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(done.allocations, 0U);
}

// C2: the same for per-output calls: the answer, then the read-back that
// ends the write.
TEST(IoWriteModel, ACallWriteAndItsAnswerAllocateNothing) {
  World world(Calls());
  world.adapter.commands.reserve(8U);
  world.adapter.records.reserve(8U);
  world.Stream(0U);
  auto write = WriteCounted(world.model, Q(3), true);
  ASSERT_TRUE(WaitUntil([&] { return world.model.Status(world.clock.now()).waiting > 0U; }));
  EXPECT_EQ(AllocationsDuring([&] { static_cast<void>(world.model.Tick()); }), 0U);
  ASSERT_EQ(world.adapter.Commands(), 1U);
  const auto seq = world.adapter.Last().seq;
  EXPECT_EQ(AllocationsDuring([&] { world.model.OnCallAnswer(seq, 3U, IoCallAnswer::kApplied); }),
            0U);
  world.clock.advance(10 * kMs);
  IoObservation shown;
  shown.received_at_ns = world.clock.now();
  shown.outputs = Bit(3);
  EXPECT_EQ(AllocationsDuring([&] { static_cast<void>(world.model.OnObservation(shown)); }), 0U);
  ASSERT_EQ(write.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  const auto done = write.get();
  EXPECT_EQ(done.result.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(done.allocations, 0U);
}

TEST(IoWriteModel, RosBooleanCapabilitiesAreChecked) {
  core::FakeClock clock;
  auto caps = AnswerOnly();
  caps.answer_bound_ns = 0;
  EXPECT_THROW(IoWriteModel("x", Signals(), caps, {}, clock), manyforge::core::ProblemError);
  caps = Calls();
  caps.answer_bound_ns = kMs;
  EXPECT_THROW(IoWriteModel("x", Signals(), caps, {}, clock), manyforge::core::ProblemError);
  caps = ReadBack();
  caps.stale_after_ns = 0;
  EXPECT_THROW(IoWriteModel("x", Signals(), caps, {}, clock), manyforge::core::ProblemError);
  // One call in flight per output bounds the commands open, whatever the
  // lost-peer bound.
  EXPECT_NO_THROW(IoWriteModel("x", Signals(), AnswerOnly(), {}, clock));
}

} // namespace
} // namespace manyforge::roboplan_backend
