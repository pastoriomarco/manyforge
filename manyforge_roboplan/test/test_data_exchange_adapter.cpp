#include "data_exchange_adapter.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <gtest/gtest.h>
#include <chrono>
#include <future>

namespace manyforge::roboplan_backend {
namespace {
using namespace std::chrono_literals;
using Status = ExchangeResponse::Status;
using Outcome = link::DataExchangeOutcome;

struct Clock final : core::IClock {
  core::TimePoint now() const override { return 100; }
};

struct Response {
  std::vector<std::uint8_t> bytes;
  std::optional<core::ErrorDTO> error;
  const link::DataExchangeResult *result() const {
    return flatbuffers::GetRoot<link::DataExchangeResult>(bytes.data());
  }
};

std::future<Response> Start(IDataExchange &device, std::stop_token stop = {}) {
  flatbuffers::FlatBufferBuilder b;
  std::vector<flatbuffers::Offset<link::DataExchangeValue>> inputs;
  b.Finish(link::CreateDataExchangeMembers(b, 0, b.CreateVector(inputs)));
  auto done = std::make_shared<std::promise<Response>>();
  device.Start(12, {core::ProgramNodeInstanceId("sample"), core::NodeAttemptNumber(1)},
               *flatbuffers::GetRoot<link::DataExchangeMembers>(b.GetBufferPointer()), stop,
               [done](auto bytes, auto error) { done->set_value({std::move(bytes), std::move(error)}); });
  return done->get_future();
}

struct Goal final : ExchangeGoal {
  std::promise<void> cancelled;
  std::atomic<std::shared_ptr<ExchangeResponse>> response;
  void Cancel() override { cancelled.set_value(); }
  std::optional<ExchangeResponse> Take() override {
    if (auto row = response.load()) return *row;
    return {};
  }
};

struct Peer final : ExchangePeer {
  std::atomic<std::shared_ptr<const ExchangePublication>> published;
  std::promise<Goal *> sent;
  std::atomic<bool> unavailable{};
  ExchangePublication Published() const override {
    auto latest = published.load();
    return latest ? *latest : ExchangePublication{};
  }
  bool Current(const data::Description *checked) const noexcept override {
    auto latest = published.load();
    return latest && latest->server_present && latest->description.get() == checked;
  }
  std::unique_ptr<ExchangeGoal> Send(const data::Operation &, std::span<const data::DataValue>) override {
    if (unavailable.load()) throw core::TypedError(core::MakeError("data_exchange_peer_lost"));
    auto goal = std::make_unique<Goal>();
    sent.set_value(goal.get());
    return goal;
  }
};

struct DataExchange : testing::Test {
  data::Description description;
  std::shared_ptr<core::GenerationWake> wake = std::make_shared<core::GenerationWake>();
  std::shared_ptr<DataExchangeBinding> binding = std::make_shared<DataExchangeBinding>();
  std::shared_ptr<Peer> peer = std::make_shared<Peer>();
  std::vector<core::JournalDataExchangeCompleted> records;
  std::unique_ptr<DataExchangeAdapter> device;

  void SetUp() override {
    description.interface_version = data::schema::version;
    description.device = {"test", "device", "1"};
    data::Operation op;
    op.name = "inspect";
    op.stop = data::Stop::cancellable;
    data::Field field;
    field.key = "ok";
    field.type = data::Type::boolean;
    op.outputs.push_back(field);
    description.operations.push_back(op);
    binding->operations.push_back(op.name);
    binding->indices.insert(0);
    binding->record = [this](auto row) {
      records.push_back(std::move(row));
      return std::optional<core::ErrorReference>{};
    };
  }
  void Publish(ExchangePublication next) {
    peer->published.store(std::make_shared<const ExchangePublication>(std::move(next)));
    wake->Notify();
  }
  void Announce(const data::Description &live, bool present = true) {
    Publish({ExchangePublication::State::received, present, std::make_shared<const data::Description>(live)});
  }
  bool Observed(core::ComponentLifecycle lifecycle, std::string_view reason = {}) {
    auto &events = core::reconcile_wake();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    for (;;) {
      const auto seen = events.Generation();
      const auto state = device->State(100);
      if (state.lifecycle == lifecycle && (reason.empty() ? !state.reason :
          (state.reason && state.reason->code == reason))) return true;
      if (std::chrono::steady_clock::now() >= deadline) return false;
      events.WaitAfter(seen, deadline, {});
    }
  }
  void Open(std::optional<data::StandIn> mock = {}) {
    Announce(description);
    device = std::make_unique<DataExchangeAdapter>("camera", description, std::make_shared<Clock>(),
                                                   wake, mock ? nullptr : peer, std::move(mock));
    device->Install(binding);
    ASSERT_EQ(device->Run(core::ComponentAction::kPrepare, {}).outcome, core::ActionOutcome::kSucceeded);
    ASSERT_EQ(device->Run(core::ComponentAction::kEnable, {}).outcome, core::ActionOutcome::kSucceeded);
  }
  void Answer(Goal *goal, ExchangeResponse response) {
    goal->response.store(std::make_shared<ExchangeResponse>(std::move(response)));
    wake->Notify();
  }
};

TEST_F(DataExchange, PreventedStopDoesNotAdvanceTheScript) {
  Open(data::StandIn(std::vector<std::vector<data::Result>>{
      {{data::Outcome::completed, {{"ok", false}}, {}},
       {data::Outcome::completed, {{"ok", true}}, {}}}}));
  std::stop_source stop;
  stop.request_stop();
  auto prevented = Start(*device, stop.get_token()).get();
  EXPECT_EQ(prevented.result()->outcome(), Outcome::cancelled);
  EXPECT_TRUE(prevented.result()->stop_requested());
  for (const bool expected : {false, true, false}) {
    auto response = Start(*device).get();
    ASSERT_FALSE(response.error);
    ASSERT_EQ(response.result()->outputs()->size(), 1U);
    EXPECT_EQ(response.result()->outputs()->Get(0)->bool_value().value(), expected);
  }
  ASSERT_EQ(records.size(), 4U);
  EXPECT_EQ(records.back().execution_scope->node_instance_id.value(), "sample");
}

TEST_F(DataExchange, CancellationDoesNotReleaseSlotOrOverrideCompletedResult) {
  Open();
  std::stop_source stop;
  auto pending = Start(*device, stop.get_token());
  auto *goal = peer->sent.get_future().get();
  auto cancelled = goal->cancelled.get_future();
  stop.request_stop();
  ASSERT_EQ(cancelled.wait_for(2s), std::future_status::ready);
  auto busy = Start(*device).get();
  ASSERT_TRUE(busy.error);
  EXPECT_EQ(busy.error->code, "data_exchange_component_busy");
  Answer(goal, {Status::succeeded, {data::Outcome::completed, {{"ok", true}}, {}}});
  auto response = pending.get();
  EXPECT_EQ(response.result()->outcome(), Outcome::completed);
  EXPECT_FALSE(response.result()->stop_requested());
  EXPECT_EQ(records.size(), 1U);
}

class DataExchangeCancellation : public DataExchange, public testing::WithParamInterface<bool> {};

TEST_P(DataExchangeCancellation, DeclaredCancellationKeepsItsOutcomeAndStopOrigin) {
  const bool stopped_by_manyforge = GetParam();
  description.operations.front().errors.push_back(
      {"cancelled", {"stopped"}, data::Outcome::cancelled, "low", {}});
  ASSERT_NO_FATAL_FAILURE(Open());
  std::stop_source stop;
  auto pending = Start(*device, stop.get_token());
  auto sent = peer->sent.get_future();
  auto *goal = sent.get();
  auto cancelled = goal->cancelled.get_future();
  if (stopped_by_manyforge) {
    ASSERT_TRUE(stop.request_stop());
    cancelled.get();
  }
  Answer(goal, {Status::cancelled, {data::Outcome::cancelled, {}, {"cancelled", "stopped", {}, ""}}});
  const auto response = pending.get();
  ASSERT_TRUE(response.error);
  EXPECT_EQ(response.error->code, "data_exchange_adapter_error");
  const auto *details = core::DetailsOf<link::ErrorDetailsDataExchangeT>(*response.error);
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->adapter_code, "cancelled");
  EXPECT_EQ(details->adapter_reason, "stopped");
  EXPECT_EQ(response.result()->outcome(), Outcome::cancelled);
  EXPECT_EQ(response.result()->stop_requested(), stopped_by_manyforge);
  EXPECT_EQ(response.result()->outputs()->size(), 0U);
  ASSERT_EQ(records.size(), 1U);
  EXPECT_EQ(records.front().outcome, core::DataExchangeOutcome::kCancelled);
}

INSTANTIATE_TEST_SUITE_P(
    Origin, DataExchangeCancellation, testing::Bool(),
    [](const testing::TestParamInfo<bool> &test) { return test.param ? "ManyForgeStop" : "Device"; });

TEST_F(DataExchange, ConflictingStatusPublishersDoNotSettleAnOpenGoal) {
  Open();
  std::stop_source stop;
  auto pending = Start(*device, stop.get_token());
  auto sent = peer->sent.get_future();
  ASSERT_EQ(sent.wait_for(2s), std::future_status::ready);
  auto *goal = sent.get();
  auto cancelled = goal->cancelled.get_future();

  Publish({ExchangePublication::State::received, false,
           std::make_shared<const data::Description>(description), true});
  ASSERT_TRUE(Observed(core::ComponentLifecycle::kOffline, "data_exchange_server_conflict"));
  EXPECT_TRUE(device->Busy());
  EXPECT_EQ(pending.wait_for(0s), std::future_status::timeout);

  stop.request_stop();
  ASSERT_EQ(cancelled.wait_for(2s), std::future_status::ready);
  Answer(goal, {Status::succeeded, {data::Outcome::completed, {{"ok", true}}, {}}});
  ASSERT_EQ(pending.wait_for(2s), std::future_status::ready);
  const auto response = pending.get();
  EXPECT_FALSE(response.error);
  EXPECT_EQ(response.result()->outcome(), Outcome::completed);
  EXPECT_FALSE(response.result()->stop_requested());
  ASSERT_EQ(records.size(), 1U);
  EXPECT_FALSE(records.front().alarm_priority);
}

TEST_F(DataExchange, PeerLossBeforeDispatchNeverReportsAnUnknownEffect) {
  Open();
  auto sent = peer->sent.get_future();
  auto check = [&] {
    auto pending = Start(*device);
    ASSERT_EQ(pending.wait_for(2s), std::future_status::ready);
    const auto response = pending.get();
    ASSERT_TRUE(response.error);
    EXPECT_EQ(response.error->code, "data_exchange_peer_lost");
    EXPECT_EQ(response.result()->outcome(), Outcome::not_performed);
    ASSERT_FALSE(records.empty());
    EXPECT_EQ(records.back().outcome, core::DataExchangeOutcome::kNotPerformed);
    EXPECT_FALSE(records.back().alarm_priority);
  };
  Publish({});
  check();
  Publish({ExchangePublication::State::lost, false, {}});
  check();
  peer->unavailable.store(true);
  Announce(description);
  ASSERT_TRUE(Observed(core::ComponentLifecycle::kEnabled));
  check();
  EXPECT_EQ(sent.wait_for(0s), std::future_status::timeout);
  EXPECT_EQ(records.size(), 3U);
}

TEST_F(DataExchange, DescriptionRefusalsIdentifyReasonAndComponent) {
  Open();
  auto check = [&](core::ErrorReason reason) {
    auto pending = Start(*device);
    ASSERT_EQ(pending.wait_for(2s), std::future_status::ready);
    const auto response = pending.get();
    ASSERT_TRUE(response.error);
    EXPECT_EQ(response.error->code, "data_exchange_description_incompatible");
    EXPECT_EQ(response.error->reason, reason);
    const auto *details = core::DetailsOf<link::ErrorDetailsComponentActionT>(*response.error);
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->component_id, "camera");
    EXPECT_EQ(response.result()->outcome(), Outcome::not_performed);
    ASSERT_FALSE(records.empty());
    EXPECT_FALSE(records.back().alarm_priority);
  };
  Publish({ExchangePublication::State::malformed, true, {}});
  check(core::ErrorReason::malformed);
  auto incompatible = description;
  incompatible.operations.front().stop = data::Stop::atomic;
  Announce(incompatible);
  check(core::ErrorReason::not_covered);
  EXPECT_EQ(records.size(), 2U);
}

TEST_F(DataExchange, LostAtomicGoalSettlesOnceWithoutCancellation) {
  description.operations.front().stop = data::Stop::atomic;
  Open();
  std::stop_source stop;
  auto pending = Start(*device, stop.get_token());
  auto *goal = peer->sent.get_future().get();
  auto cancelled = goal->cancelled.get_future();
  stop.request_stop();
  Answer(goal, {Status::lost});
  auto response = pending.get();
  ASSERT_TRUE(response.error);
  EXPECT_EQ(response.error->code, "data_exchange_peer_lost");
  EXPECT_EQ(response.result()->outcome(), Outcome::effect_unknown);
  EXPECT_EQ(records.size(), 1U);
  EXPECT_THROW(cancelled.get(), std::future_error);
}

TEST_F(DataExchange, ContradictoryActionStatusKeepsReceivedEvidenceWithoutOutputs) {
  Open();
  auto pending = Start(*device);
  Answer(peer->sent.get_future().get(), {Status::cancelled, {data::Outcome::completed, {{"ok", true}}, {}}});
  auto response = pending.get();
  ASSERT_TRUE(response.error);
  EXPECT_EQ(response.error->code, "data_exchange_result_invalid");
  EXPECT_EQ(response.result()->outputs()->size(), 0U);
  ASSERT_EQ(records.size(), 1U);
  EXPECT_NE(records.front().outputs.find_object_member("ok"), nullptr);
}

TEST_F(DataExchange, RefusedGoalHasNoEffect) {
  Open();
  auto pending = Start(*device);
  Answer(peer->sent.get_future().get(), {Status::rejected});
  auto response = pending.get();
  ASSERT_TRUE(response.error);
  EXPECT_EQ(response.error->code, "data_exchange_goal_rejected");
  EXPECT_EQ(response.result()->outcome(), Outcome::not_performed);
}

TEST(DataExchangeGraph, ActionEndpointReplacementEndsOnlyThePreviousGoal) {
  using Graph = ExchangeGraph<unsigned>;
  EXPECT_NE(Graph{}.Next(true, false, 1U).server, Graph::Server::present);
  const auto initial = Graph{}.Next(true, false, 1U, 10U);
  const auto partial = initial.Next(false, false, {});
  EXPECT_EQ(partial.status_writer, initial.status_writer);
  EXPECT_EQ(partial.Next(true, false, 2U, 10U).status_writer, initial.status_writer);
  for (const auto &before : {initial, partial}) {
    const auto replaced = before.Next(true, false, 1U, 11U);
    EXPECT_NE(replaced.status_writer, initial.status_writer);
    EXPECT_EQ(replaced.server, Graph::Server::present);
    EXPECT_EQ(replaced.Next(true, false, 2U, 11U).status_writer, replaced.status_writer);
  }
  const auto gone = partial.Next(false, true, {});
  EXPECT_NE(gone.Next(true, false, 1U, 10U).status_writer, initial.status_writer);
}

TEST(DataExchangeGraph, ArrivalOrderDoesNotBindAnOldDescriptionToANewServer) {
  using Graph = ExchangeGraph<unsigned>;
  using Server = Graph::Server;
  const auto absent = Graph{}.Next(false, true, {});
  EXPECT_EQ(absent.server, Server::undiscovered);
  const auto first = absent.Next(true, false, 1U, 10U);
  EXPECT_TRUE(first.Matches(1U));
  const auto partial = first.Next(false, false, 1U);
  EXPECT_EQ(partial.server, Server::incomplete);
  const auto gone = partial.Next(false, true, 1U);
  EXPECT_EQ(gone.server, Server::lost);
  EXPECT_FALSE(gone.Matches(1U));
  // A new sample is already cached while the old loss event is processed.
  const auto early = gone.Next(false, true, 2U);
  EXPECT_FALSE(early.Matches(2U));
  EXPECT_TRUE(early.Next(true, false, 2U, 11U).Matches(2U));
  // Conversely, the graph can lead the sample. Never use the cached one.
  const auto returned = gone.Next(true, false, 2U, 11U);
  EXPECT_FALSE(returned.Matches(1U));
  EXPECT_TRUE(returned.Matches(2U));
}

TEST(DataExchangeGraph, MultipleStatusPublishersChangeDiscoveryWithoutEndingTheEndpoint) {
  using Graph = ExchangeGraph<unsigned>;
  using Server = Graph::Server;
  const Graph absent;
  const auto unknown_conflict = absent.Next(true, false, {}, {}, true);
  EXPECT_NE(unknown_conflict, absent);
  EXPECT_TRUE(unknown_conflict.multiple_status_publishers);
  EXPECT_EQ(unknown_conflict.server, Server::undiscovered);
  EXPECT_EQ(unknown_conflict.Next(false, true, {}), absent);

  const auto unique = absent.Next(true, false, 1U, 10U);
  const auto conflict = unique.Next(true, false, 1U, {}, true);
  EXPECT_EQ(conflict.server, Server::incomplete);
  EXPECT_TRUE(conflict.multiple_status_publishers);
  EXPECT_EQ(conflict.status_writer, unique.status_writer);
  EXPECT_EQ(conflict.Next(true, false, 1U, 10U), unique);
  const auto gone = conflict.Next(false, true, {});
  EXPECT_EQ(gone.server, Server::lost);
  EXPECT_FALSE(gone.multiple_status_publishers);
  EXPECT_FALSE(gone.status_writer);
}

TEST_F(DataExchange, OfflineApplyFollowsBothDiscoveryEvents) {
  using Lifecycle = core::ComponentLifecycle;
  device = std::make_unique<DataExchangeAdapter>("camera", description, std::make_shared<Clock>(),
                                                 wake, peer, std::nullopt);
  device->Install(binding);
  EXPECT_TRUE(Observed(Lifecycle::kOffline));
  EXPECT_FALSE(device->Ready());
  auto incompatible = description;
  incompatible.operations.front().stop = data::Stop::atomic;
  Announce(incompatible, false);
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_description_incompatible"));
  EXPECT_FALSE(device->Ready());
  Announce(description, false);
  ASSERT_TRUE(Observed(Lifecycle::kOffline));
  EXPECT_FALSE(device->Ready());
  Announce(description);
  ASSERT_TRUE(Observed(Lifecycle::kNotPrepared));
  EXPECT_TRUE(device->Ready());
}

TEST_F(DataExchange, StatusPublisherConflictClearsAndRechecksReadiness) {
  using Lifecycle = core::ComponentLifecycle;
  using State = ExchangePublication::State;
  device = std::make_unique<DataExchangeAdapter>("camera", description, std::make_shared<Clock>(),
                                                 wake, peer, std::nullopt);
  device->Install(binding);
  ASSERT_TRUE(Observed(Lifecycle::kOffline));
  Publish({State::waiting, false, {}, true});
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_server_conflict"));
  EXPECT_FALSE(device->Ready());
  Publish({});
  ASSERT_TRUE(Observed(Lifecycle::kOffline));

  Announce(description);
  ASSERT_TRUE(Observed(Lifecycle::kNotPrepared));
  Publish({State::received, false, std::make_shared<const data::Description>(description), true});
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_server_conflict"));
  auto incompatible = description;
  incompatible.operations.front().stop = data::Stop::atomic;
  Announce(incompatible);
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_description_incompatible"));
  EXPECT_FALSE(device->Ready());
  Announce(description);
  ASSERT_TRUE(Observed(Lifecycle::kNotPrepared));
  EXPECT_TRUE(device->Ready());

  Publish({State::waiting, false, {}, true});
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_server_conflict"));
  Publish({State::lost, false, {}, true});
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_peer_lost"));
  EXPECT_FALSE(device->Ready());
  EXPECT_TRUE(records.empty());
}

TEST_F(DataExchange, LostAndMalformedReturnOnlyOnCompatibleReadinessWithoutAnExchange) {
  using Lifecycle = core::ComponentLifecycle;
  Open();
  ASSERT_TRUE(Observed(Lifecycle::kEnabled));
  Publish({ExchangePublication::State::lost, false, {}});
  EXPECT_FALSE(device->Ready());
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_peer_lost"));
  EXPECT_FALSE(device->Ready());
  Publish({ExchangePublication::State::malformed, true, {}});
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_description_incompatible"));
  EXPECT_FALSE(device->Ready());
  Announce(description);
  ASSERT_TRUE(Observed(Lifecycle::kEnabled));
  EXPECT_TRUE(device->Ready());
  EXPECT_TRUE(records.empty());
}

TEST_F(DataExchange, RetainedProgramRechecksTheSameLiveDescription) {
  using Lifecycle = core::ComponentLifecycle;
  Open();
  ASSERT_TRUE(Observed(Lifecycle::kEnabled));
  auto incompatible = description;
  incompatible.operations.front().stop = data::Stop::atomic;
  Announce(incompatible);
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_description_incompatible"));
  auto unused = std::make_shared<DataExchangeBinding>();
  device->Install(unused);
  EXPECT_TRUE(device->Ready());
  device->Install(std::make_shared<DataExchangeBinding>(*unused));
  EXPECT_EQ(device->State(100).lifecycle, Lifecycle::kEnabled);
  ASSERT_TRUE(Observed(Lifecycle::kEnabled));
  device->Install(binding);
  EXPECT_FALSE(device->Ready());
  ASSERT_TRUE(Observed(Lifecycle::kOffline, "data_exchange_description_incompatible"));
}

TEST_F(DataExchange, DeclaredErrorRetainsEvidenceAndAlarm) {
  data::Field detail;
  detail.key = "count";
  detail.type = data::Type::int64;
  description.operations.front().errors.push_back(
      {"read_failed", {"disconnected"}, data::Outcome::effect_unknown, "medium", {detail}});
  Open();
  auto pending = Start(*device);
  data::Result failure{data::Outcome::effect_unknown, {},
                       {"read_failed", "disconnected", {{"count", std::int64_t{13}}}, "device disconnected"}};
  Answer(peer->sent.get_future().get(), {Status::succeeded, std::move(failure)});
  auto response = pending.get();
  ASSERT_TRUE(response.error);
  EXPECT_EQ(response.error->code, "data_exchange_adapter_error");
  ASSERT_EQ(records.size(), 1U);
  EXPECT_EQ(records.front().alarm_priority, core::DataExchangeAlarmPriority::kMedium);
  EXPECT_NE(records.front().error_details.find_object_member("count"), nullptr);
}
}  // namespace
}  // namespace manyforge::roboplan_backend
