// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

// The `ros_io_bank` adapter of the I/O write model with a fake link
// (IO_BANK_DESIGN.md §11.0, §11.9): reading and freshness, a write carried
// as one `IoBankCommand` (`value` + `mask`) on the device tick's paced send
// and ended by `applied_seq`, a rejection's fields, refusals before sending,
// numbering at Prepare, the lifecycle, a full inbox and the family's row
// check. Samples reach the model through the device tick (OD-498 (h)): a
// manual scheduler runs it. The end rule itself is tested on the model
// (`test_io_write_model.cpp`).

#include <manyforge_core/types/typed_error.hpp>
#include <cstdint>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_roboplan/io_bank_component.hpp>

namespace {
/// A write the device refused: its typed cause is `io_output_write_failed`, a
/// lean cause (OD-547 phase 1; the device's return comes back with phase 2).
bool RefusedByTheDevice(const manyforge::core::ErrorDTO &error) {
  return error.reason == manyforge::core::ErrorReason::output_refused_by_device && error.cause &&
         error.cause->code == "io_output_write_failed";
}
} // namespace

namespace manyforge::roboplan_backend {
namespace {

using content_identity::CanonicalValue;
using core::ActionOutcome;
using core::ComponentAction;
using core::ComponentLifecycle;
using core::IoSignalDirection;

constexpr std::int64_t kMs = 1'000'000;
/// Ten periods at 100 Hz.
constexpr std::int64_t kStale = 100 * kMs;
constexpr std::uint64_t Bit(const int index) { return std::uint64_t{1} << index; }

class FakeLink final : public IIoBankLink {
public:
  bool Send(const IoBankCommandMessage &command) override {
    const std::lock_guard lock(mutex);
    commands.push_back(command);
    return true;
  }
  void Record(const IoCommandRecord &record) override {
    const std::lock_guard lock(mutex);
    records.push_back(record);
  }
  std::mutex mutex;
  std::vector<IoBankCommandMessage> commands;
  std::vector<IoCommandRecord> records;
};

bool WaitUntil(const std::function<bool()> &condition) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > until) return false;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return true;
}

struct World final {
  World() {
    clock.set(1'000 * kMs);
    std::vector<IoBankSignal> signals{{"I0", IoSignalDirection::kInput, 0}};
    for (int index = 0; index < 16; ++index)
      signals.push_back({"Q" + std::to_string(index), IoSignalDirection::kOutput, index});
    IoBankComponentConfig config;
    config.component_id = "plc_io";
    config.signals = signals;
    config.rate_hz = 100.0;
    config.action_timeout = std::chrono::milliseconds(100);
    config.pause = [this] { clock.advance(20 * kMs); };
    config.scheduler = scheduler;
    config.updates = [this](const std::string &id, const std::vector<core::IoSignalUpdateDTO> &updates,
                            const std::int64_t at_ns) {
      EXPECT_EQ(id, "plc_io");
      EXPECT_EQ(at_ns, clock.now());
      last = updates;
    };
    bank = std::make_shared<IoBankComponent>(std::move(config), clock);
    link = std::make_shared<FakeLink>();
    bank->Attach(link);
  }

  /// One state sample now; `cycle` grows unless given.
  std::vector<core::IoSignalUpdateDTO> Sample(const std::uint64_t outputs,
                                              const std::uint16_t applied_seq,
                                              std::optional<std::uint32_t> at_cycle = {},
                                              const std::uint64_t inputs = 0U,
                                              const std::uint64_t refused = 0U,
                                              const std::uint16_t device_code = 0U) {
    cycle = at_cycle.value_or(cycle + 1U);
    IoBankStateSample sample;
    sample.cycle = cycle;
    sample.applied_seq = applied_seq;
    sample.seq_errors = seq_errors;
    sample.seq_error_expected = expected;
    sample.seq_error_received = received;
    sample.inputs = inputs;
    sample.outputs = outputs;
    sample.refused = refused;
    for (std::size_t i = 0U; i < kIoDeviceOutputs; ++i) {
      if ((refused & Bit(static_cast<int>(i))) != 0U) sample.device_code[i] = device_code;
    }
    sample.received_at_ns = clock.now();
    last.clear();
    bank->OnState(sample);
    // The device tick drains it.
    scheduler->advance_to(clock.now(), core::SchedulerPriority::ControllerCommand);
    return last;
  }

  /// The paced send tick is due.
  [[nodiscard]] bool Armed() const {
    return scheduler->pending_count(core::SchedulerPriority::ControllerCommand) > 0U;
  }

  void Enable(const std::uint16_t applied_seq = 0U) {
    static_cast<void>(Sample(0U, applied_seq));
    ASSERT_EQ(bank->Run(ComponentAction::kEnable, {}).outcome, ActionOutcome::kSucceeded);
  }

  /// One write on its own thread.
  std::future<SetOutputResult> Write(const std::string &name, const bool value) {
    return std::async(std::launch::async,
                      [this, name, value] { return bank->SetOutput(name, value, {}); });
  }

  /// The device tick's send once a write waits; the command it sent.
  IoBankCommandMessage Tick() {
    EXPECT_TRUE(WaitUntil([&] { return Armed(); }));
    const auto before = link->commands.size();
    scheduler->advance_to(clock.now() + 10 * kMs, core::SchedulerPriority::ControllerCommand);
    EXPECT_EQ(link->commands.size(), before + 1U);
    return link->commands.back();
  }

  /// The signal's update in the latest sample (the host's view).
  [[nodiscard]] core::IoSignalUpdateDTO Read(const std::string &name) const {
    for (const auto &update : last)
      if (update.signal_id.name == name) return update;
    throw std::runtime_error("no update " + name);
  }

  core::FakeClock clock;
  std::shared_ptr<core::ManualScheduler> scheduler = std::make_shared<core::ManualScheduler>();
  std::shared_ptr<IoBankComponent> bank;
  std::shared_ptr<FakeLink> link;
  std::vector<core::IoSignalUpdateDTO> last;
  std::uint32_t cycle{100U};
  std::uint16_t seq_errors{0U};
  std::uint16_t expected{0U};
  std::uint16_t received{0U};
};

TEST(IoBankComponent, SamplesGiveInputsAndOutputsAndARepeatedCycleIsNotFresh) {
  World world;
  auto updates = world.Sample(Bit(5), 0U, std::nullopt, 1U);
  ASSERT_EQ(updates.size(), 17U);
  EXPECT_EQ(updates[0].value, true);   // I0
  EXPECT_EQ(updates[1].value, false);  // Q0
  EXPECT_EQ(updates[6].value, true);   // Q5
  world.clock.advance(60 * kMs);
  EXPECT_TRUE(world.Sample(0U, 0U, world.cycle).empty());  // repeat: not fresh
  world.clock.advance(60 * kMs);
  EXPECT_EQ(world.bank->State(world.clock.now()).streams[0].freshness,
            core::StreamFreshness::kStale);
  EXPECT_EQ(world.bank->capabilities(),
            (std::vector<core::Capability>{core::Capability::kIoManualWrite,
                                           core::Capability::kIoOutputReadback}));
}

TEST(IoBankComponent, AWriteGoesOutAsOneCommandOnTheTickAndEndsOnItsSequence) {
  World world;
  world.Enable(41U);
  auto write = world.Write("Q3", true);
  ASSERT_TRUE(WaitUntil([&] { return world.Armed(); }));
  EXPECT_EQ(world.scheduler->last_priority(), core::SchedulerPriority::ControllerCommand);
  const auto command = world.Tick();
  EXPECT_EQ(command.seq, 42U);
  EXPECT_EQ(command.mask, Bit(3));
  EXPECT_EQ(command.value, Bit(3));
  EXPECT_EQ(world.bank->State(world.clock.now()).activity, core::ComponentActivity::kBusy);
  static_cast<void>(world.Sample(0U, 41U));
  static_cast<void>(world.Sample(Bit(3), 42U));
  const auto result = write.get();
  EXPECT_EQ(result.outcome, ActionOutcome::kSucceeded);
  // The next sample reports our write.
  static_cast<void>(world.Sample(Bit(3), 42U));
  EXPECT_EQ(world.Read("Q3").value, true);
  EXPECT_EQ(world.Read("Q3").source, core::IoSignalSampleSource::kManyforgeWrite);
  EXPECT_EQ(world.bank->State(world.clock.now()).activity, core::ComponentActivity::kIdle);
  // The latency record.
  ASSERT_EQ(world.link->records.size(), 1U);
  EXPECT_EQ(world.link->records[0].seq, 42U);
  EXPECT_EQ(world.link->records[0].outcome, ActionOutcome::kSucceeded);
  // Nothing waits: no tick is due, and none sends.
  EXPECT_FALSE(world.Armed());
  world.scheduler->advance_to(world.clock.now() + 100 * kMs);
  EXPECT_EQ(world.link->commands.size(), 1U);
}

TEST(IoBankComponent, TheStateCarriesRefusalsAndRejections) {
  World world;
  world.Enable(9U);
  auto refused = world.Write("Q2", true);
  auto command = world.Tick();
  static_cast<void>(world.Sample(0U, command.seq, std::nullopt, 0U, Bit(2), 4U));
  const auto refusal = refused.get();
  EXPECT_EQ(refusal.error->code, "io_output_source_rejected");
  EXPECT_TRUE(RefusedByTheDevice(*refusal.error));
  auto rejected = world.Write("Q1", true);
  command = world.Tick();
  world.seq_errors = 1U;
  world.expected = static_cast<std::uint16_t>(command.seq - 1U);
  world.received = command.seq;
  static_cast<void>(world.Sample(0U, static_cast<std::uint16_t>(command.seq - 2U)));
  EXPECT_EQ(rejected.get().error->code, "io_output_not_applied");
  EXPECT_EQ(world.bank->model().Counters().wrong_io_seq_number, 1);
  auto next = world.Write("Q1", true);
  EXPECT_EQ(world.Tick().seq, world.expected);
  static_cast<void>(world.Sample(Bit(1), world.expected));
  EXPECT_EQ(next.get().outcome, ActionOutcome::kSucceeded);
}

TEST(IoBankComponent, AMultiOutputWriteGoesOutAsOneCommandWithOneResult) {
  World world;
  world.Enable(0U);
  auto write = std::async(std::launch::async, [&] {
    const std::vector<OutputWrite> writes{{"Q1", true}, {"Q4", false}, {"Q9", true}};
    return world.bank->SetOutputs(writes, {});
  });
  const auto command = world.Tick();
  EXPECT_EQ(command.mask, Bit(1) | Bit(4) | Bit(9));
  EXPECT_EQ(command.value, Bit(1) | Bit(9));
  static_cast<void>(world.Sample(Bit(1) | Bit(9), command.seq));
  EXPECT_EQ(write.get().outcome, ActionOutcome::kSucceeded);
}

TEST(IoBankComponent, WritesAreRefusedBeforeSendingWhenTheyCannotBeSent) {
  World world;
  static_cast<void>(world.Sample(0U, 0U));
  EXPECT_EQ(world.bank->SetOutput("Q1", true, {}).error->code, "io_output_not_submitted");
  world.Enable(0U);
  EXPECT_EQ(world.bank->SetOutput("I0", true, {}).error->code, "io_signal_unknown");
  EXPECT_EQ(world.bank->SetOutput("Q99", true, {}).error->code, "io_signal_unknown");
  EXPECT_EQ(world.bank->SetOutput("Q1", 1.0, {}).error->code, "io_signal_type_mismatch");
  const std::vector<OutputWrite> twice{{"Q1", true}, {"Q1", false}};
  const auto duplicate = world.bank->SetOutputs(twice, {});
  EXPECT_EQ(duplicate.error->code, "io_signal_unknown");
  EXPECT_EQ(duplicate.error->reason, core::ErrorReason::multi_output_write_duplicate);
  EXPECT_EQ(world.bank->SetOutputs({}, {}).error->code, "io_signal_unknown");
  world.clock.advance(kStale + 1);
  EXPECT_EQ(world.bank->SetOutput("Q1", true, {}).error->code, "io_output_not_submitted");
  EXPECT_TRUE(world.link->commands.empty());
}

TEST(IoBankComponent, PrepareRestartsTheNumbering) {
  World world;
  world.Enable(20U);
  ASSERT_EQ(world.bank->Run(ComponentAction::kDisable, {}).outcome, ActionOutcome::kSucceeded);
  static_cast<void>(world.Sample(0U, 300U));
  ASSERT_EQ(world.bank->Run(ComponentAction::kPrepare, {}).outcome, ActionOutcome::kSucceeded);
  // Numbering from the next fresh sample after Prepare.
  world.Enable(300U);
  auto write = world.Write("Q0", true);
  EXPECT_EQ(world.Tick().seq, 301U);
  static_cast<void>(world.Sample(Bit(0), 301U));
  EXPECT_EQ(write.get().outcome, ActionOutcome::kSucceeded);
}

TEST(IoBankComponent, TheSendPeriodIsTheFactorOverTheRate) {
  IoBankComponentConfig config;
  config.rate_hz = 200.0;
  EXPECT_EQ(io_bank_capabilities(config).send_period_ns, 5 * kMs);
  config.send_period_factor = 3;
  EXPECT_EQ(io_bank_capabilities(config).send_period_ns, 15 * kMs);
  EXPECT_TRUE(io_bank_capabilities(config).command_numbering);
  config.send_period_factor = 0;
  EXPECT_THROW(static_cast<void>(io_bank_capabilities(config)), manyforge::core::ProblemError);
  config.send_period_factor = 11;
  EXPECT_THROW(static_cast<void>(io_bank_capabilities(config)), manyforge::core::ProblemError);
}

TEST(IoBankComponent, LifecycleWaitsForAFirstSampleAndAStaleStreamIsAFaultRefusedAtOnce) {
  World world;
  const auto refused = world.bank->Run(ComponentAction::kPrepare, {});
  EXPECT_EQ(refused.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(refused.error->code, "fault_stream_stale");
  EXPECT_FALSE(world.bank->State(world.clock.now()).fault != nullptr);  // not prepared
  static_cast<void>(world.Sample(0U, 0U));
  ASSERT_EQ(world.bank->Run(ComponentAction::kPrepare, {}).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.bank->State(world.clock.now()).lifecycle, ComponentLifecycle::kPrepared);
  EXPECT_EQ(world.bank->State(world.clock.now()).streams[0].freshness,
            core::StreamFreshness::kFresh);
  world.clock.advance(kStale + 1);
  auto state = world.bank->State(world.clock.now());
  EXPECT_EQ(state.lifecycle, ComponentLifecycle::kFault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kStreamStale);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  EXPECT_FALSE(state.fault->reason.has_value());
  // Samples still arrive, with a frozen cycle: the device's program stopped.
  static_cast<void>(world.Sample(0U, 0U, world.cycle));
  state = world.bank->State(world.clock.now());
  EXPECT_EQ(state.fault->reason, core::ErrorReason::cycle_stopped);
  // OD-499 (51) (c): a stale stream (it reported, then stopped) is refused
  // at once; only a stream that has not reported yet is waited for.
  const auto before = world.clock.now();
  const auto stale = world.bank->Run(ComponentAction::kRecover, {});
  EXPECT_EQ(stale.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(stale.error->code, "fault_stream_stale");
  EXPECT_EQ(world.clock.now(), before);  // no pause
  // Fresh again: the fault ends by itself.
  static_cast<void>(world.Sample(0U, 0U));
  EXPECT_FALSE(world.bank->State(world.clock.now()).fault != nullptr);
  EXPECT_EQ(world.bank->Run(ComponentAction::kReboot, {}).error->code,
            "component_action_unsupported");
}

// C3, OD-498 (h): samples the device tick hasn't drained wait in the inbox,
// sized at configuration (two stale bounds of samples); one more is lost and
// latches the component's fault until Recover, which restarts the model.
TEST(IoBankComponent, AFullInboxIsAFaultUntilRecover) {
  World world;
  world.Enable(0U);
  const auto capacity = world.bank->model().inbox_capacity();
  EXPECT_EQ(capacity, 32U);  // 2 x 10 periods, rounded up to a power of two
  // The device tick stalls: nothing drains.
  for (std::size_t nth = 0U; nth <= capacity; ++nth) {
    IoBankStateSample sample;
    sample.cycle = ++world.cycle;
    sample.received_at_ns = world.clock.now();
    world.bank->OnState(sample);
  }
  auto state = world.bank->State(world.clock.now());
  ASSERT_EQ(state.lifecycle, ComponentLifecycle::kFault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kIoInboxFull);  // OD-499 (51) (a)
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  ASSERT_NE(state.fault->details.Ascomponent_fault(), nullptr);
  EXPECT_EQ(state.fault->details.Ascomponent_fault()->inbox_capacity, 32);
  // The tick runs again: still a fault until Recover.
  world.scheduler->advance_to(world.clock.now(), core::SchedulerPriority::ControllerCommand);
  static_cast<void>(world.Sample(0U, 0U));
  EXPECT_EQ(world.bank->State(world.clock.now()).fault->code, core::FaultCode::kIoInboxFull);
  ASSERT_EQ(world.bank->Run(ComponentAction::kRecover, {}).outcome, ActionOutcome::kSucceeded);
  EXPECT_FALSE(world.bank->State(world.clock.now()).fault != nullptr);
}

CanonicalValue Row(CanonicalValue::Object fields) { return CanonicalValue(std::move(fields)); }

TEST(IoBankComponent, TheFamilyChecksItsRow) {
  const CanonicalValue::Object base{
      {"adapter", CanonicalValue("ros_io_bank")},
      {"rate_hz", CanonicalValue(200.0)},
      {"inputs", CanonicalValue(CanonicalValue::Array{CanonicalValue("I0")})},
      {"outputs", CanonicalValue(CanonicalValue::Array{CanonicalValue("Q0")})},
      {"indexes", CanonicalValue(CanonicalValue::Object{{"I0", CanonicalValue(0.0)},
                                                        {"Q0", CanonicalValue(63.0)}})}};
  const auto config = io_bank_config_from_row("plc_io", Row(base));
  ASSERT_EQ(config.signals.size(), 2U);
  EXPECT_EQ(config.signals[1].index, 63);
  EXPECT_EQ(config.rate_hz, 200.0);
  const auto with = [&](const std::string &key, CanonicalValue value) {
    auto fields = base;
    for (auto &[name, field] : fields)
      if (name == key) field = value;
    if (std::none_of(fields.begin(), fields.end(),
                     [&](const auto &field) { return field.first == key; }))
      fields.emplace_back(key, value);
    return Row(fields);
  };
  // Index required, whole, 0..63.
  EXPECT_THROW(static_cast<void>(io_bank_config_from_row(
                   "plc_io", with("indexes", CanonicalValue(CanonicalValue::Object{
                                                 {"I0", CanonicalValue(0.0)}})))),
               manyforge::core::ProblemError);
  EXPECT_THROW(static_cast<void>(io_bank_config_from_row(
                   "plc_io", with("indexes", CanonicalValue(CanonicalValue::Object{
                                                 {"I0", CanonicalValue(0.0)},
                                                 {"Q0", CanonicalValue(64.0)}})))),
               manyforge::core::ProblemError);
  EXPECT_THROW(static_cast<void>(io_bank_config_from_row(
                   "plc_io", with("indexes", CanonicalValue(CanonicalValue::Object{
                                                 {"I0", CanonicalValue(0.5)},
                                                 {"Q0", CanonicalValue(1.0)}})))),
               manyforge::core::ProblemError);
  EXPECT_THROW(static_cast<void>(io_bank_config_from_row("plc_io", with("rate_hz", CanonicalValue(0.0)))),
               manyforge::core::ProblemError);
  EXPECT_THROW(static_cast<void>(io_bank_config_from_row("plc_io", with("adapter", CanonicalValue("xarm")))),
               manyforge::core::ProblemError);
  EXPECT_THROW(static_cast<void>(io_bank_config_from_row("plc_io", with("bank", CanonicalValue("tool")))),
               manyforge::core::ProblemError);
  // Unique per direction: the same index for an input and an output is fine.
  core::FakeClock clock;
  auto twice = io_bank_config_from_row(
      "plc_io", with("indexes", CanonicalValue(CanonicalValue::Object{
                                    {"I0", CanonicalValue(3.0)}, {"Q0", CanonicalValue(3.0)}})));
  twice.scheduler = std::make_shared<core::ManualScheduler>();
  EXPECT_NO_THROW(static_cast<void>(IoBankComponent(twice, clock)));
  twice.signals.push_back({"Q1", IoSignalDirection::kOutput, 3});
  EXPECT_THROW(static_cast<void>(IoBankComponent(twice, clock)), manyforge::core::ProblemError);
}

// OD-494 (9): the device settings of its Deployment row ride on its row; the
// send period its Mock stand-in uses comes from the same check.
TEST(IoBankComponent, TheFamilyReadsTheDeviceSettings) {
  CanonicalValue::Object row{
      {"adapter", CanonicalValue("ros_io_bank")},
      {"rate_hz", CanonicalValue(200.0)},
      {"outputs", CanonicalValue(CanonicalValue::Array{CanonicalValue("Q0")})},
      {"indexes", CanonicalValue(CanonicalValue::Object{{"Q0", CanonicalValue(0.0)}})},
      {"send_period_factor", CanonicalValue(2.0)},
      {"anomaly_reactions",
       CanonicalValue(CanonicalValue::Object{
           {"output_externally_set", CanonicalValue("fail_node")},
           {"wrong_io_seq_number", CanonicalValue("alarm")}})}};
  const auto config = io_bank_config_from_row("plc_io", Row(row));
  EXPECT_EQ(config.send_period_factor, 2);
  EXPECT_EQ(config.anomaly_reactions.output_externally_set, IoAnomalyReaction::kFailNode);
  EXPECT_EQ(config.anomaly_reactions.wrong_io_seq_number, IoAnomalyReaction::kAlarm);
  EXPECT_EQ(config.anomaly_reactions.output_overwritten, IoAnomalyReaction::kRecord);
  // The Mock stand-in's period: the real lane row and the settings only.
  EXPECT_EQ(io_bank_send_period_ns(Row({{"adapter", CanonicalValue("ros_io_bank")},
                                        {"rate_hz", CanonicalValue(200.0)},
                                        {"send_period_factor", CanonicalValue(2.0)}})),
            10'000'000);
  EXPECT_EQ(io_bank_send_period_ns(
                Row({{"adapter", CanonicalValue("ros_io_bank")}, {"rate_hz", CanonicalValue(200.0)}})),
            5'000'000);
  for (const auto &bad : {CanonicalValue(0.0), CanonicalValue(11.0), CanonicalValue(1.5),
                          CanonicalValue("2")}) {
    auto fields = row;
    for (auto &[name, field] : fields)
      if (name == "send_period_factor") field = bad;
    EXPECT_THROW(static_cast<void>(io_bank_config_from_row("plc_io", Row(fields))),
                 manyforge::core::ProblemError);
  }
  auto fields = row;
  for (auto &[name, field] : fields)
    if (name == "anomaly_reactions")
      field = CanonicalValue(
          CanonicalValue::Object{{"wrong_io_seq_number", CanonicalValue("fail_node")}});
  EXPECT_THROW(static_cast<void>(io_bank_config_from_row("plc_io", Row(fields))),
               manyforge::core::ProblemError);
}

} // namespace
} // namespace manyforge::roboplan_backend
