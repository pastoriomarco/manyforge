// The execution host's element tables as code (S1.7 (b); engine-receiver
// contract §3 and §5; model E4, E5). Gap 10 (element tables) and gap 11 (the
// pneumatic command as one request, no Stop between valves) of the phase-0
// test inventory. One table-driven test per element over its state and
// request pairs and its rapid successions, through the real router (S1.5):
// typed L1 requests and the urgent Stop handoff in, encoded L1 answers out.
// The fake host scripts today's Kernel answers as typed reply tables, so a
// row marked "today" checks that its outcome and typed code pass through
// unchanged, and a row built here checks the element's own logic and the
// command body it hands to the host. No sleeps: waits are bounded condition
// waits; operation and Stop ends are pumped explicitly.
#include "execution_host_engine_elements.hpp"
#include "execution_host_motion_triggers.hpp"
#include "execution_host_typed_values.hpp"
#include "urgent_stop_element_test_support.hpp"

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/io_signal_subsystem.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/ports/iexecution_port.hpp>
#include <manyforge_core/resource_addressed_execution_kernel.hpp>
#include <manyforge_core/types/io_motion_rule.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>
#include <manyforge_private_stream/run_routes.hpp>
#include <manyforge_roboplan/data_exchange.hpp>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
thread_local bool count_route_allocations = false;
thread_local std::size_t route_allocations = 0U;

void *CountedAllocate(const std::size_t size) {
  if (count_route_allocations) ++route_allocations;
  if (void *memory = std::malloc(size == 0U ? 1U : size)) return memory;
  throw std::bad_alloc();
}

// Keep this out of line so the compiler does not pair the test's malloc and
// free with unrelated call sites' new/delete (see test_execution_host_support).
[[gnu::noinline]] void CountedDeallocate(void *memory) noexcept { std::free(memory); }

template <typename Call>
std::size_t RouteAllocationsDuring(Call &&call) {
  struct Measurement {
    Measurement() {
      route_allocations = 0U;
      count_route_allocations = true;
    }
    ~Measurement() { count_route_allocations = false; }
  } measurement;
  call();
  return route_allocations;
}
} // namespace

void *operator new(const std::size_t size) { return CountedAllocate(size); }
void *operator new[](const std::size_t size) { return CountedAllocate(size); }
void *operator new(const std::size_t size, const std::nothrow_t &) noexcept {
  if (count_route_allocations) ++route_allocations;
  return std::malloc(size == 0U ? 1U : size);
}
void *operator new[](const std::size_t size, const std::nothrow_t &) noexcept {
  if (count_route_allocations) ++route_allocations;
  return std::malloc(size == 0U ? 1U : size);
}
void operator delete(void *memory) noexcept { CountedDeallocate(memory); }
void operator delete[](void *memory) noexcept { CountedDeallocate(memory); }
void operator delete(void *memory, std::size_t) noexcept { CountedDeallocate(memory); }
void operator delete[](void *memory, std::size_t) noexcept { CountedDeallocate(memory); }
void operator delete(void *memory, const std::nothrow_t &) noexcept { CountedDeallocate(memory); }
void operator delete[](void *memory, const std::nothrow_t &) noexcept { CountedDeallocate(memory); }

namespace manyforge::engine_link {

struct SelectionStorageTestAccess {
  static std::size_t AnswerSlots(const SelectionStorage &storage) { return storage.answers_.capacity(); }
  static std::size_t IndexSlots(const SelectionStorage &storage) { return storage.free_.capacity(); }
  static std::size_t QueuedMaskBytes(const SelectionStorage &storage) { return storage.masks_.capacity(); }
  static std::size_t WriterMaskBytes(const SelectionStorage &storage) { return storage.writer_mask_.capacity(); }
};

} // namespace manyforge::engine_link

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

namespace el = manyforge::engine_link;
namespace er = engine_routing;
namespace catalog = manyforge::link::catalog;
namespace ps = manyforge::private_stream;
using Fbb = flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
using Row = link::L1Request;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::uint64_t kRun = 7U;
constexpr std::uint32_t kRouteCapacity = el::RunRoutes(1U);
constexpr std::size_t kStopCapacity = el::RunUrgentStops(1U);
static_assert(kRouteCapacity == 21U && kStopCapacity == 5U);

[[nodiscard]] std::string Str(const flatbuffers::String *text) { return text != nullptr ? text->str() : std::string{}; }

[[nodiscard]] core::ErrorDTO Error(const std::string_view code) { return core::MakeError(code); }

// ---------------------------------------------------------------------------
// Request frames (the engine's side)

using Body = std::function<Offset<void>(Fbb &)>;

/// An element of a request frame (`Element`): robot and gripper by
/// {component_id, command_target_id}, an I/O device by component_id.
struct Target {
  std::optional<std::string> component;
  std::optional<std::string> target;
};
Target Robot(const char *component = "r1") { return {component, "arm"}; }
Target Gripper() { return {"g1", "arm"}; }
Target Io() { return {"io1", std::nullopt}; }
Target Kind() { return {}; }

[[nodiscard]] Offset<void> Empty(Fbb &b) { return Offset<void>(b.EndTable(b.StartTable())); }

/// One L1 request frame of row `row`, as the engine sends it.
el::ReceivedRequest Req(const std::uint64_t id, const Row row, const Target &element, const Body &body = {},
                        const std::optional<std::string> &node = std::string("n1"),
                        const std::optional<std::uint64_t> run = kRun) {
  Fbb b;
  const auto members = body ? body(b) : Empty(b);
  const auto component = element.component ? b.CreateString(*element.component) : Offset<flatbuffers::String>();
  const auto target = element.target ? b.CreateString(*element.target) : Offset<flatbuffers::String>();
  const auto named = link::CreateElement(b, component, target);
  Offset<link::NodeAddress> address;
  if (node) address = link::CreateNodeAddress(b, 1U, b.CreateString(*node));
  const auto frame = link::CreateL1RequestFrame(
      b, id, run ? flatbuffers::Optional<std::uint64_t>(*run) : flatbuffers::nullopt, address, named, row, members);
  b.Finish(link::CreateL1Frame(b, link::L1Message::request, frame.Union()), link::L1FrameIdentifier());
  return el::ReceivedRequest(el::Link::kL1,
                             std::string(reinterpret_cast<const char *>(b.GetBufferPointer()), b.GetSize()));
}

[[nodiscard]] bool VerifiesAsL1(const std::string_view bytes) {
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size());
  return link::VerifyL1FrameBuffer(verifier);
}

[[nodiscard]] Offset<link::RequestAttribution> Attribution(Fbb &b) {
  return link::CreateRequestAttribution(b, link::AttributionAssurance::unverified, 0,
                                        link::AttributionTransport::internal);
}
[[nodiscard]] Offset<link::RequestContext> Context(Fbb &b, const std::string_view key) {
  const auto request_key = b.CreateString(key);
  const auto label = b.CreateString("manyforge_behavior");
  return link::CreateRequestContext(b, request_key, label);
}
[[nodiscard]] Offset<link::TargetReference> TargetRef(Fbb &b, const char *component, const char *target = "arm") {
  const auto c = b.CreateString(component);
  const auto t = b.CreateString(target);
  return link::CreateTargetReference(b, c, t);
}
[[nodiscard]] Offset<link::SignalReference> Signal(Fbb &b, const char *component, const char *name) {
  const auto c = b.CreateString(component);
  const auto n = b.CreateString(name);
  return link::CreateSignalReference(b, c, n);
}

/// The Program-derived request key of request `id` (class 8, part 0).
[[nodiscard]] core::RequestKey SubmitKeyOf(const std::uint64_t id) {
  return core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, id);
}

/// The one participant of a submit: a gripper capability command or a motion-class
/// (`set_tcp`) payload; the host's grasp gate follows the payload type (OD-596 Q1).
[[nodiscard]] Offset<link::OperationIntentParticipant> Participant(Fbb &b, const bool capability) {
  const auto target = link::CreateTargetReference(b, b.CreateString("g1"), b.CreateString("arm"));
  const auto capability_id = b.CreateString("gripper");
  if (capability) {
    const auto position = link::CreateLinearPosition(b, 0.01);
    const auto value = link::CreateGripperPositionCommandValue(b, link::CoordinatePosition::linear_m, position.Union());
    const auto payload = link::CreateCapabilityCommandPayload(
        b, b.CreateString("schema"), b.CreateString("1"), link::CapabilityCommandValue::gripper_position,
        value.Union(), 1.0, b.CreateVector(std::vector<Offset<link::CommandOption>>{}));
    return link::CreateOperationIntentParticipant(b, target, capability_id, 0, link::OperationPayload::capability_command,
                                                  payload.Union());
  }
  const auto payload = link::CreateSetTcpPayload(b, link::TcpSelector::current, link::CreateCurrentTcp(b).Union());
  return link::CreateOperationIntentParticipant(b, target, capability_id, 0, link::OperationPayload::set_tcp,
                                                payload.Union());
}

[[nodiscard]] Offset<link::SubmitCommand> SubmitCommand(Fbb &b, const std::string_view key, const int payload = -1) {
  const auto context = Context(b, key);
  const auto revision = b.CreateString("program-revision");
  const auto binding = b.CreateString("binding");
  const auto graph = b.CreateString("graph");
  const auto bundle = b.CreateString("bundle");
  std::vector<Offset<link::OperationIntentParticipant>> parts;
  // payload: 0 one motion-class participant, 1 one capability command, 2 two capability commands.
  if (payload >= 0) parts.push_back(Participant(b, payload >= 1));
  if (payload == 2) parts.push_back(Participant(b, true));
  const auto participants = b.CreateVector(parts);
  const auto operation = link::CreateOperationIntent(b, context, revision, binding, kRun, graph, bundle, 0, participants);
  const auto attribution = Attribution(b);
  return link::CreateSubmitCommand(b, attribution, operation);
}
/// A robot or gripper `submit` with its request's own key.
Body Submit(const std::uint64_t id, const int payload = -1) {
  return [id, payload](Fbb &b) {
    return link::CreateSubmitMembers(b, SubmitCommand(b, core::RequestKeyText(SubmitKeyOf(id)), payload)).Union();
  };
}
Offset<link::OperationIntent> PreparedMotionIntent(Fbb &b, const std::uint64_t id) {
  const auto move = b.CreateString("prepared-motion");
  const auto component = b.CreateString("r1");
  const auto base = link::CreateFrameReference(b, component, b.CreateString("base"));
  const auto tcp = link::CreateCurrentTcp(b);
  const auto tolerances = link::CreateMotionTolerances(b, 0.01, 0.01, 0.01);
  const auto speed = link::CreateMotionSpeedProfile(b, 1.0, 1.0);
  const auto timeouts = link::CreateMotionTimeouts(b, 1.0, 1.0);
  const auto joints = b.CreateVector(std::vector{b.CreateString("joint_1")});
  const auto positions = b.CreateVector(std::vector{0.1});
  const auto goal = link::CreateJointGoal(b, joints, positions);
  const auto scopes = b.CreateVector(std::vector<Offset<link::MotionInterruptScope>>{});
  const auto collisions = b.CreateVector(std::vector<Offset<link::CollisionRule>>{});
  const auto dynamics = b.CreateVector(std::vector<Offset<link::JointDynamicsLimitEntry>>{});
  const auto objects = b.CreateVector(std::vector<Offset<link::RuntimeObjectBinding>>{});
  link::MotionPayloadBuilder motion(b);
  motion.add_move_id(move);
  motion.add_base_frame(base);
  motion.add_tcp_endpoint_type(link::TcpSelector::current);
  motion.add_tcp_endpoint(tcp.Union());
  motion.add_tolerances(tolerances);
  motion.add_speed_profile(speed);
  motion.add_timeouts(timeouts);
  motion.add_motion_interrupt_scopes(scopes);
  motion.add_motion_type(link::MotionSpec::joint_goal);
  motion.add_motion(goal.Union());
  motion.add_collision_rules(collisions);
  motion.add_per_joint_dynamics_limits(dynamics);
  motion.add_runtime_object_bindings(objects);
  const auto payload = motion.Finish();
  const auto target = link::CreateTargetReference(b, component, b.CreateString("arm"));
  const auto participant = link::CreateOperationIntentParticipant(
      b, target, b.CreateString("motion"), 0, link::OperationPayload::motion, payload.Union());
  return link::CreateOperationIntent(
      b, Context(b, core::RequestKeyText(SubmitKeyOf(id))), b.CreateString("program-revision"),
      b.CreateString("binding"), kRun, b.CreateString("graph"), b.CreateString("bundle"), 0,
      b.CreateVector(std::vector{participant}));
}

Body Prepare(const std::uint64_t id,
             const flatbuffers::Optional<std::uint64_t> after = flatbuffers::nullopt) {
  return [id, after](Fbb &b) {
    const auto operation = PreparedMotionIntent(b, id);
    const auto scene = link::CreateSceneRevision(
        b, b.CreateString("sha256:" + std::string(64U, 'a')), 1U,
        b.CreateString("sha256:" + std::string(64U, 'b')));
    return link::CreatePrepareMembers(
        b, Attribution(b), operation, after, scene, {}, b.CreateString("n1")).Union();
  };
}

Body SubmitPrepared(const std::uint64_t id, const std::uint64_t preparation) {
  return [id, preparation](Fbb &b) {
    const auto submit = link::CreateSubmitCommand(b, Attribution(b), PreparedMotionIntent(b, id));
    return link::CreateSubmitMembers(b, submit, 0, preparation).Union();
  };
}

Body ArmPrepared(const std::uint64_t id, const std::uint64_t source, const std::uint64_t prepared) {
  return [=](Fbb &b) {
    const auto submit = link::CreateSubmitCommand(b, Attribution(b), PreparedMotionIntent(b, id));
    return link::CreateArmMembers(b, submit, source, prepared).Union();
  };
}

/// One output trigger as the engine sends it.
struct Trigger {
  std::string output;
  link::MotionTriggerPointFrom from{link::MotionTriggerPointFrom::start};
  double distance_m{};
  bool fired{false};
  double travelled_m{0.0};
  bool value{true};
};
Offset<flatbuffers::Vector<Offset<link::TriggerRequest>>> Triggers(Fbb &b, const std::vector<Trigger> &triggers) {
  std::vector<Offset<link::TriggerRequest>> rows;
  for (const auto &row : triggers) {
    const auto component = b.CreateString("cell_io");
    const auto name = b.CreateString(row.output);
    const auto signal = link::CreateSignalReference(b, component, name);
    const auto point = link::CreateMotionTriggerPoint(b, row.from, row.distance_m);
    const auto trigger = link::CreateMotionTrigger(b, signal, row.value, point);
    const auto travelled = link::CreateTriggerTravelled(b, row.travelled_m, 0.0);
    rows.push_back(link::CreateTriggerRequest(b, trigger, row.fired, travelled));
  }
  return b.CreateVector(rows);
}
Body SubmitTriggered(const std::uint64_t id, const std::vector<Trigger> triggers) {
  return [=](Fbb &b) {
    const auto submit = link::CreateSubmitCommand(b, Attribution(b), PreparedMotionIntent(b, id));
    const auto rows = Triggers(b, triggers);
    return link::CreateSubmitMembers(b, submit, 0, flatbuffers::nullopt, flatbuffers::nullopt, rows).Union();
  };
}
Body ArmTriggered(const std::uint64_t id, const std::uint64_t source, const std::uint64_t prepared,
                  const std::vector<Trigger> triggers) {
  return [=](Fbb &b) {
    const auto submit = link::CreateSubmitCommand(b, Attribution(b), PreparedMotionIntent(b, id));
    const auto rows = Triggers(b, triggers);
    return link::CreateArmMembers(b, submit, source, prepared, rows).Union();
  };
}

/// OD-651: an arm carrying one confirm item: node `node`'s input plc/di1 at
/// level true, expecting that check's result true.
Body ArmConfirmed(const std::uint64_t id, const std::uint64_t source, const std::uint64_t prepared,
                  const std::string node) {
  return [=](Fbb &b) {
    const auto submit = link::CreateSubmitCommand(b, Attribution(b), PreparedMotionIntent(b, id));
    const auto address = link::CreateNodeAddress(b, 4U, b.CreateString(node));
    const auto signal = link::CreateSignalReference(b, b.CreateString("plc"), b.CreateString("di1"));
    const auto io = link::CreateConfirmIoSource(b, signal, link::CreateIoWatchCondition(b, link::IoWatchConditionKind::level, true));
    const auto item = link::CreateArmConfirm(b, address, link::ArmConfirmSource::io, io.Union(),
                                             link::ArmConfirmExpected::decision,
                                             link::CreateArmConfirmDecision(b, true).Union());
    return link::CreateArmMembers(b, submit, source, prepared, 0, b.CreateVector(std::vector{item})).Union();
  };
}

/// One output write in an arm's gap: request `id` of `node` on `device`.
struct GapWrite {
  std::uint64_t id{};
  std::string node;
  std::string device{"io1"};
};
/// An arm whose gap holds `writes`, in tree order.
Body ArmWithWrites(const std::uint64_t id, const std::uint64_t source, const std::uint64_t prepared,
                   std::vector<GapWrite> writes) {
  return [=](Fbb &b) {
    const auto submit = link::CreateSubmitCommand(b, Attribution(b), PreparedMotionIntent(b, id));
    std::vector<Offset<link::ArmEffect>> effects;
    for (const auto &write : writes) {
      const auto signal = b.CreateString(write.device + "/out1");
      const auto value = link::CreateValue(b, link::ValueKind::Bool, true);
      const auto request = link::CreateSetIoOutputRequest(b, signal, value, link::IoOutputOrigin::program);
      const auto command = link::CreateSetIoOutputCommand(b, request);
      const auto element = link::CreateElement(b, b.CreateString(write.device));
      const auto node = link::CreateNodeAddress(b, 4U, b.CreateString(write.node));
      effects.push_back(link::CreateArmEffect(b, write.id, node, element, link::ArmEffectBody::io_set_io_output,
                                              command.Union()));
    }
    return link::CreateArmMembers(b, submit, source, prepared, 0, 0, b.CreateVector(effects)).Union();
  };
}

/// OD-651: the host's I/O layer for confirm items: input plc/di1.
std::shared_ptr<core::IoSignalSubsystem> ConfirmSignals(core::FakeClock &clock) {
  const core::InterruptSourceId source("plc.inputs");
  core::IoSignalDescriptorDTO di1{{core::ControllableComponentId("plc"), "di1"},
                                  source,
                                  core::IoSignalValueType::kBoolean,
                                  core::IoSignalDirection::kInput,
                                  core::IoSignalUpdateMode::kSampled,
                                  core::IoTransitionCapability::kSampledOnly,
                                  {core::IoFreshnessMode::kSampleAge, 1'000'000'000},
                                  std::nullopt,
                                  core::IoSignalLivenessMode::kPeriodic};
  auto created = core::IoSignalSubsystem::Create({1, {di1}}, {1, 1, 8, 8, 128}, clock);
  if (!created.ok()) return {};
  std::shared_ptr<core::IoSignalSubsystem> signals = std::move(created.value());
  if (!signals->InstallSource(source, core::IoSourceIncarnation("plc.1"), std::nullopt).ok()) return {};
  return signals;
}

bool PublishDi1(core::IoSignalSubsystem &signals, core::FakeClock &clock, const std::uint64_t sequence,
                const bool value) {
  return signals
      .Publish({core::InterruptSourceId("plc.inputs"), core::IoSourceIncarnation("plc.1"), sequence, clock.now(),
                {{{core::ControllableComponentId("plc"), "di1"}, core::IoSampleValidity::kValid, value, std::nullopt}}})
      .ok();
}

Body StopProgramRun() {
  return [](Fbb &b) {
    const auto request = link::CreateProgramRunEndIntent(b, Context(b, "88000000000000070000000000000078"), kRun);
    return link::CreateStopProgramRunCommand(b, Attribution(b), request).Union();
  };
}
Body CellStop() {
  return [](Fbb &b) {
    const auto request = link::CreateFullStopIntent(b, Context(b, "88000000000000070000000000000079"));
    return link::CreateCellStopCommand(b, Attribution(b), request).Union();
  };
}
Body ApplyRecovery() {
  return [](Fbb &b) {
    const auto key = b.CreateString("88000000000000070000000000000040");
    const auto principal = b.CreateString("");
    const auto reason = b.CreateString("resume");
    const auto request = link::CreateOperationRecoveryRequest(b, key, link::RecoveryAction::replan_from_stopped_state,
                                                              principal, 5U, 6U, 4242U, reason);
    return link::CreateApplyOperationRecoveryCommand(b, 7U, 3U, request).Union();
  };
}
Body CloseOperation(const std::optional<std::uint64_t> assessment_revision) {
  return [assessment_revision](Fbb &b) {
    const auto key = b.CreateString("88000000000000070000000000000041");
    const auto principal = b.CreateString("program_runner");
    const auto reason = b.CreateString("close");
    link::CloseOperationCommandBuilder command(b);
    command.add_operation_id(7U);
    command.add_expected_operation_revision(3U);
    command.add_request_key(key);
    command.add_principal_id(principal);
    if (assessment_revision) command.add_expected_assessment_revision(*assessment_revision);
    command.add_expected_control_command_epoch(6U);
    command.add_expected_execution_id(4242U);
    command.add_reason(reason);
    return command.Finish().Union();
  };
}
Body Cancel(const std::uint64_t target) {
  return [target](Fbb &b) { return link::CreateCancelMembers(b, target).Union(); };
}
[[nodiscard]] Offset<link::OperationQuery> Query(Fbb &b, const char *component) {
  const auto binding = b.CreateString("binding");
  const auto target = TargetRef(b, component);
  return link::CreateOperationQuery(b, link::ProgramOperationQuerySchema::v3, binding, kRun, target);
}
Body TargetStop(const char *component = "r1") {
  return [component](Fbb &b) {
    const auto query = Query(b, component);
    const auto context = Context(b, "88000000000000070000000000000050");
    const auto reason = b.CreateString("node stop");
    return link::CreateTargetStopMembers(b, query, context, reason).Union();
  };
}
Body TargetReset(const char *component = "r1") {
  return [component](Fbb &b) {
    const auto query = Query(b, component);
    const auto context = Context(b, "88000000000000070000000000000051");
    const auto reason = b.CreateString("node reset");
    const auto scope = link::CreateNodeAddress(b, 1U, b.CreateString("n1"));
    return link::CreateTargetResetMembers(b, query, context, reason, scope).Union();
  };
}
Body TargetRecovery(const link::RecoveryAction action, const char *component = "r1") {
  return [action, component](Fbb &b) {
    const auto query = Query(b, component);
    const auto key = b.CreateString("88000000000000070000000000000052");
    const auto principal = b.CreateString("operator");
    const auto reason = b.CreateString("resume");
    return link::CreateTargetRecoveryMembers(b, query, key, action, principal, reason).Union();
  };
}
Body OpenRun(const std::uint32_t route_capacity = kRouteCapacity) {
  return [route_capacity](Fbb &b) {
    const auto revision = b.CreateString("program-revision");
    const auto binding = b.CreateString("binding");
    const auto bundle = b.CreateString("bundle");
    const auto graph = b.CreateString("graph");
    return link::CreateOpenRunMembers(b, link::ProgramRunExecutionCaptureSchema::v2, 3U, kRun, revision, binding,
                                      bundle, graph, route_capacity)
        .Union();
  };
}
Body CloseRun() {
  return [](Fbb &b) { return link::CreateCloseRunMembers(b, kRun).Union(); };
}
Body ExchangeRequest() {
  return [](Fbb &b) {
    const auto input = link::CreateDataExchangeValue(b, 0U, false);
    return link::CreateDataExchangeMembers(b, 2U, b.CreateVector(&input, 1U)).Union();
  };
}
[[nodiscard]] Offset<link::IoWatchRequest> WatchRequest(Fbb &b, const link::WatchTrigger trigger) {
  const auto binding = b.CreateString("binding");
  const auto node = b.CreateString("n1");
  const auto signal = Signal(b, "io1", "part_present");
  const auto condition = link::CreateIoWatchCondition(b, link::IoWatchConditionKind::level, true);
  return link::CreateIoWatchRequest(b, link::IoWatchRequestSchema::v4, binding, 3U, kRun, node, 1U, signal, condition,
                                    trigger);
}
[[nodiscard]] Offset<link::MockIoNodeStart> Script(Fbb &b) {
  const auto signal = Signal(b, "io1", "part_present");
  const auto row = link::CreateMockSignalRow(b, signal, true);
  const auto rows = b.CreateVector(&row, 1U);
  const auto binding = b.CreateString("binding");
  const auto node = b.CreateString("n1");
  const auto index = b.CreateString("4");
  return link::CreateMockIoNodeStart(b, link::MockIoNodeStartSchema::v3, binding, 3U, kRun, node, 1U, index, rows);
}
Body RegisterWatch(const link::WatchTrigger trigger = link::WatchTrigger::level, const bool script = false) {
  return [trigger, script](Fbb &b) {
    const auto request = WatchRequest(b, trigger);
    const auto mock = script ? Script(b) : Offset<link::MockIoNodeStart>();
    const auto attribution = Attribution(b);
    return link::CreateRegisterIoWatchMembers(b, attribution, request, mock).Union();
  };
}
/// A release naming the registration `{catalog_generation, registration_id}`.
Body ReleaseWatch(std::string generation, std::string id, const std::optional<bool> keep = std::nullopt) {
  return [generation, id, keep](Fbb &b) {
    const auto catalog_generation = b.CreateString(generation);
    const auto registration_id = b.CreateString(id);
    const auto scope = link::CreateIoWatchScope(b, kRun, link::CreateNodeAddress(b, 1U, b.CreateString("n1")));
    const auto registration = link::CreateIoWatchRegistration(b, catalog_generation, registration_id, scope);
    const auto attribution = Attribution(b);
    return link::CreateReleaseIoWatchMembers(b, attribution, registration, flatbuffers::nullopt,
                                             keep ? flatbuffers::Optional<bool>(*keep) : flatbuffers::nullopt)
        .Union();
  };
}
/// `watch_value` on `key` with `op` to a text value (a bool value when
/// `text` is null), `tolerance` if any.
Body WatchValue(const char *key, const link::ComparisonOperator op, const char *text,
                const link::WatchTrigger trigger = link::WatchTrigger::level,
                const std::optional<double> tolerance = std::nullopt) {
  return [=](Fbb &b) {
    const auto value = text != nullptr ? link::CreateTextValue(b, b.CreateString(text)).Union()
                                       : link::CreateBoolValue(b, true).Union();
    const auto condition = link::CreateWatchValueCondition(
        b, op, text != nullptr ? link::ComparisonValue::text_value : link::ComparisonValue::bool_value, value,
        tolerance ? flatbuffers::Optional<double>(*tolerance) : flatbuffers::nullopt);
    const auto name = b.CreateString(key);
    return link::CreateWatchValueMembers(b, name, condition, trigger).Union();
  };
}
Body Publish(const char *sequence) {
  return [sequence](Fbb &b) {
    const auto binding = b.CreateString("binding");
    const auto message = b.CreateString(sequence);
    const auto values = b.CreateVector(std::vector<Offset<link::ProgramBlackboardValue>>{});
    const auto publication = link::CreateProgramBlackboardPublication(
        b, link::ProgramBlackboardPublicationSchema::v2, 3U, kRun, binding, 1U, 1U, message,
        link::ProgramBlackboardPublicationBody::update, link::CreateProgramBlackboardUpdate(b, values).Union());
    const auto attribution = Attribution(b);
    return link::CreatePublishProgramBbkeysCommand(b, attribution, publication).Union();
  };
}
Body IoQuery() {
  return [](Fbb &b) {
    const auto binding = b.CreateString("binding");
    const auto signal = Signal(b, "io1", "part_present");
    const auto query = link::CreateIoSignalQuery(b, link::TargetObservationQuerySchema::v3, binding, signal);
    const auto read = link::CreateQueryTargetCommand(b, link::TargetObservationQuery::io_signal, query.Union());
    return link::CreateIoQueryTargetMembers(b, read).Union();
  };
}

/// The logical command's request key (class 4, internal part 0).
constexpr const char *kLogicalKey = "4000000000000004000000000000000a";

Body GripperCommand(const link::PneumaticPosition position, const double dwell) {
  return [position, dwell](Fbb &b) {
    const auto target = TargetRef(b, "g1");
    const auto inputs = b.CreateVector(std::vector<Offset<link::PneumaticRequiredInput>>{});
    const auto logical = SubmitCommand(b, kLogicalKey);
    return link::CreateGripperCommandMembers(b, target, position, dwell, inputs, logical).Union();
  };
}

// ---------------------------------------------------------------------------
// Answer frames (the link's side)

/// One frame the router sent on L1, decoded.
struct Frame {
  enum Kind { kAccepted, kResult, kRefusal } kind{kResult};
  std::uint64_t request_id{};
  /// The encoded frame; empty for a router refusal (EngineLinkReceiver::SendRefusal).
  std::string bytes;
  std::string code;
  bool verified{};

  [[nodiscard]] const link::L1Frame *root() const { return flatbuffers::GetRoot<link::L1Frame>(bytes.data()); }
  [[nodiscard]] link::L1Accepted accepted_arm() const {
    const auto *accepted = bytes.empty() ? nullptr : root()->message_as_accepted();
    return accepted != nullptr ? accepted->value_type() : link::L1Accepted::NONE;
  }
  [[nodiscard]] link::L1Result result_arm() const {
    const auto *result = bytes.empty() ? nullptr : root()->message_as_result();
    return result != nullptr ? result->value_type() : link::L1Result::NONE;
  }
  /// The accepted value of arm `arm`; null (a failure) on another arm.
  template <class T>
  [[nodiscard]] const T *Accepted(const link::L1Accepted arm) const {
    if (accepted_arm() != arm) {
      ADD_FAILURE() << "request " << request_id << ": accepted arm " << link::EnumNameL1Accepted(accepted_arm())
                    << ", expected " << link::EnumNameL1Accepted(arm);
      return nullptr;
    }
    return static_cast<const T *>(root()->message_as_accepted()->value());
  }
  /// The result value of arm `arm`; null (a failure) on another arm.
  template <class T>
  [[nodiscard]] const T *Result(const link::L1Result arm) const {
    if (result_arm() != arm) {
      ADD_FAILURE() << "request " << request_id << ": result arm " << link::EnumNameL1Result(result_arm())
                    << ", expected " << link::EnumNameL1Result(arm) << " " << code;
      return nullptr;
    }
    return static_cast<const T *>(root()->message_as_result()->value());
  }
  /// A refused result's typed error (null for a router refusal).
  [[nodiscard]] const link::LinkError *error() const {
    const auto *result = bytes.empty() ? nullptr : root()->message_as_result();
    return result != nullptr ? result->error() : nullptr;
  }
};

/// What happened in order: the frames sent and the link's frame-slot calls.
class Log {
 public:
  void Add(std::string event) {
    const std::lock_guard lock(mutex_);
    events_.push_back(std::move(event));
  }
  std::vector<std::string> Events() {
    const std::lock_guard lock(mutex_);
    return events_;
  }
  /// The position of `event`, or -1.
  std::ptrdiff_t At(const std::string &event) {
    const auto events = Events();
    const auto found = std::find(events.begin(), events.end(), event);
    return found == events.end() ? -1 : found - events.begin();
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> events_;
};

/// The link side: frames in send order, taken with a bounded wait.
class Link {
 public:
  explicit Link(Log &log) : log_(log) {}

  er::EngineRequestRouter::Sink Sink() {
    return er::EngineRequestRouter::Sink{
        [this](std::string bytes) {
          Frame frame;
          frame.verified = VerifiesAsL1(bytes);
          frame.bytes = std::move(bytes);
          if (const auto *accepted = frame.root()->message_as_accepted()) {
            frame.kind = Frame::kAccepted;
            frame.request_id = accepted->request_id();
          } else if (const auto *result = frame.root()->message_as_result()) {
            frame.request_id = result->request_id();
            if (result->error() != nullptr) {
              frame.kind = Frame::kRefusal;
              frame.code = Str(result->error()->code());
            }
          }
          log_.Add("frame " + std::to_string(frame.request_id));
          Push(std::move(frame));
          return true;
        },
        [this](std::uint64_t id, const el::LinkErrorIn &error) {
          log_.Add("frame " + std::to_string(id));
          Push(Frame{Frame::kRefusal, id, {}, std::string(error.code), false});
          return true;
        },
        [this](const std::string &device) { log_.Add("stalled " + device); },
        [this](const std::string &device) { log_.Add("settled " + device); }};
  }
  /// The next frame for `request_id` (frames of other requests stay).
  std::optional<Frame> Next(std::uint64_t request_id) {
    std::unique_lock lock(mutex_);
    std::optional<Frame> found;
    ready_.wait_for(lock, kBound, [&] {
      for (auto it = frames_.begin(); it != frames_.end(); ++it) {
        if (it->request_id != request_id) continue;
        found = std::move(*it);
        frames_.erase(it);
        return true;
      }
      return false;
    });
    return found;
  }
  /// Every request id in send order so far (for order checks).
  std::vector<std::uint64_t> Order() {
    const std::lock_guard lock(mutex_);
    return sent_;
  }
  bool Silent(std::uint64_t request_id) {
    const std::lock_guard lock(mutex_);
    return std::none_of(frames_.begin(), frames_.end(),
                        [&](const Frame &frame) { return frame.request_id == request_id; });
  }

 private:
  void Push(Frame frame) {
    {
      const std::lock_guard lock(mutex_);
      sent_.push_back(frame.request_id);
      frames_.push_back(std::move(frame));
    }
    ready_.notify_all();
  }
  Log &log_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Frame> frames_;
  std::vector<std::uint64_t> sent_;
};

/// A gate a fake call blocks on until the test opens it (bounded).
class Gate {
 public:
  void Wait() {
    std::unique_lock lock(mutex_);
    entered_ = true;
    changed_.notify_all();
    EXPECT_TRUE(changed_.wait_for(lock, kBound, [this] { return open_; }));
  }
  bool Entered() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kBound, [this] { return entered_; });
  }
  void Open() {
    {
      const std::lock_guard lock(mutex_);
      open_ = true;
    }
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool entered_{};
  bool open_{};
};

// ---------------------------------------------------------------------------
// Today's Kernel and surface, scripted (the host port's stand-in)

/// A terminal operation of motion `operation`: one participant of r1/arm.
[[nodiscard]] core::OperationStateDTO OperationState(const std::uint64_t operation, const core::OperationStateKind kind,
                                                     std::optional<core::ErrorDTO> terminal_error = std::nullopt) {
  const core::OperationNumber id(operation);
  core::OperationParticipantStateDTO participant{core::OperationParticipantId{id, 1U},
                                                 core::ControllerGoalId{id, 1U, 1U},
                                                 core::ControllableComponentId("r1"),
                                                 core::CommandTargetId("arm"),
                                                 core::CapabilityId("execution.trajectory.execute"),
                                                 core::ControlDomainId("domain.arm"),
                                                 core::ControlDomainRevision("domain-revision"),
                                                 core::ControlBindingId("binding.arm"),
                                                 core::ControlBindingRevision("binding-revision"),
                                                 std::nullopt,
                                                 std::nullopt,
                                                 core::OperationParticipantPayloadKind::kMotion,
                                                 kind,
                                                 1.0,
                                                 {},
                                                 std::move(terminal_error)};
  std::vector<core::OperationParticipantStateDTO> participants;
  participants.push_back(std::move(participant));
  return core::OperationStateDTO{.operation_id = id,
                                 .operation_revision = core::OperationRevision(2U),
                                 .program_binding_id = core::ProgramBindingId("binding"),
                                 .program_run_id = core::ProgramRunNumber(kRun),
                                 .state = kind,
                                 .participants = std::move(participants),
                                 .updated_at_ns = 0,
                                 .stop_event_id = std::nullopt,
                                 .runtime_scale_generation = std::nullopt,
                                 .journal_capture_order = 0U,
                                 .preemption = std::nullopt,
                                 .motion_takeover = std::nullopt};
}

/// A recovery assessment offering `actions` (the members the element reads,
/// and the schema's required vectors and strings).
[[nodiscard]] Offset<link::RecoveryAssessment> Assessment(Fbb &b, const std::vector<link::RecoveryAction> &actions,
                                                          const std::uint64_t execution_id) {
  const auto allowed = b.CreateVector(actions);
  const auto evidence = b.CreateVectorOfStrings(std::vector<std::string>{});
  const auto profile = b.CreateString("profile");
  const auto source = b.CreateString("source");
  link::RecoveryAssessmentBuilder builder(b);
  builder.add_allowed_actions(allowed);
  builder.add_assessment_revision(5U);
  builder.add_control_command_epoch(6U);
  builder.add_evidence_refs(evidence);
  builder.add_execution_id(execution_id);
  builder.add_observed_state_authority_profile(profile);
  builder.add_observed_state_source_id(source);
  return builder.Finish();
}

// Hold the family completion to exercise the real L1 cancellation and
// run-close ordering without a ROS peer.
class PendingExchange final : public IDataExchange {
 public:
  bool ready{};
  bool Ready() const noexcept override { return ready; }
  bool Busy() const noexcept override { return static_cast<bool>(completion); }
  void Install(std::shared_ptr<const DataExchangeBinding>) noexcept override {}
  void Start(std::uint64_t run, core::ProgramNodeExecutionScopeDTO scope,
             const link::DataExchangeMembers &request, std::stop_token token, Done done) noexcept override {
    EXPECT_EQ(run, kRun);
    EXPECT_EQ(scope.node_instance_id.value(), "n1");
    EXPECT_EQ(scope.node_attempt_id.value(), 1U);
    EXPECT_EQ(request.operation(), 2U);
    ASSERT_EQ(request.inputs()->size(), 1U);
    EXPECT_EQ(request.inputs()->Get(0)->bool_value(), false);
    cancel = token;
    stopped_before_start = token.stop_requested();
    completion = std::move(done);
  }
  void Complete() {
    Fbb b;
    const auto output = link::CreateDataExchangeValue(b, 1U, true);
    b.Finish(link::CreateDataExchangeResult(b, link::DataExchangeOutcome::completed,
                                            b.CreateVector(&output, 1U)));
    auto done = std::move(completion);
    done(std::vector<std::uint8_t>(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()), std::nullopt);
  }
  void Cancelled(bool by_stop, core::ErrorDTO error) {
    Fbb b;
    const std::vector<Offset<link::DataExchangeValue>> outputs;
    b.Finish(link::CreateDataExchangeResult(b, link::DataExchangeOutcome::cancelled,
                                            b.CreateVector(outputs), {}, by_stop));
    auto done = std::move(completion);
    done(std::vector<std::uint8_t>(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()), std::move(error));
  }
  bool stopped_before_start{};
  std::stop_token cancel;
  Done completion;
};

class FakeHost final : public EngineHost {
 public:
  std::vector<core::ProgramDataExchangeBindingDTO> exchanges;
  ExchangeDevices devices;
  std::shared_ptr<PendingExchange> device;
  std::shared_ptr<IDataExchange> ExchangeDevice(std::uint64_t run, std::string_view component) override {
    return run == kRun && component == "camera" ? device : nullptr;
  }
  /// One `Run` of today's command, with the members a test checks.
  struct Call {
    link::Command command{link::Command::NONE};
    Lane lane{};
    std::map<std::string, std::string> fields;
    [[nodiscard]] std::string at(const std::string &name) const {
      const auto found = fields.find(name);
      return found == fields.end() ? std::string{} : found->second;
    }
  };

  // Scripts.
  std::map<link::Command, core::ErrorDTO> refusals;  // by today's command
  std::uint64_t next_operation{100U};
  std::uint64_t next_registration{1U};
  std::uint64_t stop_event{9U};
  /// `reset`'s acceptance: its operation, revision after it, control key.
  std::uint64_t reset_operation{7U};
  std::uint64_t reset_revision{4U};
  std::string reset_key{"88000000000000070000000000000031"};
  /// `query_operation`'s answer: the target's current operation.
  std::uint64_t query_operation{7U};
  std::uint64_t query_revision{3U};
  /// `get_operation_recovery`'s assessment.
  std::vector<link::RecoveryAction> offered{link::RecoveryAction::replan_from_stopped_state};
  std::uint64_t execution_id{4242U};
  std::map<std::uint64_t, MotionEndRead> ended;           // operation -> end
  std::map<std::uint64_t, StopEndRead> stops_complete;    // event -> end
  std::map<std::uint64_t, ControlEndRead> controls_ended;  // operation -> end
  Gate *submit_gate{};
  /// An output write waits here once it is sent.
  Gate *write_gate{};
  /// A Stop that covers the output devices: the writes admitted before it are
  /// not made any more, as the device's own adapter refuses them.
  void StopDevices() {
    const std::lock_guard lock(mutex_);
    write_epoch_.request_stop();
    write_epoch_ = std::stop_source();
  }
  std::stop_token WriteStop(const std::string &) noexcept override {
    const std::lock_guard lock(mutex_);
    return write_epoch_.get_token();
  }
  /// The Active TCP reset's tool-offset send (a wait on ROS).
  std::atomic<int> scene_reloads{0};
  void ClosePerceptionRun(bool scene_reloaded) noexcept override {
    if (scene_reloaded) ++scene_reloads;
  }
  Gate *reset_active_tcp_gate{};
  Gate *valve_gate{};
  std::optional<Gate> planning_gate;
  bool open_run_busy{};
  std::optional<core::ProgramExecutionScopeStateDTO> open_scope;
  std::shared_ptr<const core::ProgramRunExecutionCaptureDTO> open_capture;
  std::vector<std::uint64_t> answered_runs;
  std::vector<std::uint32_t> route_capacities;
  bool close_run_busy{};
  Gate *retirement_gate{};
  std::optional<core::ErrorDTO> retirement_refusal;
  std::atomic<int> retirements{0};
  std::vector<core::PublicRequestContextDTO> manual_releases;
  std::optional<engine_facts::WatchMet> io_watch_met;
  /// OD-673: the Kernel's register_io_watch reply's `matched_when_armed`.
  bool watch_matched_when_armed{false};
  std::optional<engine_facts::WatchMet> rule_watch_met;
  PneumaticPlan plan;
  std::optional<core::ErrorDTO> valve_refusal;
  /// The valves' admission refusal (`admit_output_write`).
  std::optional<core::ErrorDTO> admission_refusal;
  /// The Kernel's scope holds the command's node (a Stop covering it).
  std::atomic<bool> node_held{false};
  /// The dwell waits for its cancel (bounded) instead of ending at once.
  bool dwell_waits_for_cancel{};
  bool inputs_wait_for_cancel{};
  bool grasp_evidence_value{true};
  std::optional<ServoGraspCheck> servo_grasp_check;
  std::atomic<int> grasp_check_calls{0};
  bool servo_grasp_confirmed{true};
  /// The logical position's end: by default succeeded.
  LogicalPositionEnd logical_end{link::MotionOutcome::succeeded, std::nullopt};
  std::variant<SimulationEnd, core::ErrorDTO> simulation{Error("simulation_unavailable")};

  // Records (guarded: lines and the pool call from their workers).
  std::vector<Call> Calls() {
    const std::lock_guard lock(mutex_);
    return calls_;
  }
  std::vector<Call> CallsOf(const link::Command command) {
    std::vector<Call> calls;
    for (auto &call : Calls())
      if (call.command == command) calls.push_back(std::move(call));
    return calls;
  }
  std::vector<std::string> Valves() {
    const std::lock_guard lock(mutex_);
    return valves_;
  }
  struct MotionCancel {
    std::uint64_t operation_id{};
    core::RequestKey submit_key;
    bool attributed{};
  };
  std::vector<MotionCancel> CancelledMotions() {
    const std::lock_guard lock(mutex_);
    return cancelled_motions_;
  }
  struct RuleWatch {
    std::string rule;
    core::IoGlobalRuleState expected{};
    bool not_equal{};
    bool edge{};
  };
  std::vector<RuleWatch> RuleWatches() {
    const std::lock_guard lock(mutex_);
    return rule_watches_;
  }
  std::vector<std::chrono::nanoseconds> dwells;
  std::vector<std::optional<std::chrono::steady_clock::time_point>> input_deadlines;
  std::vector<std::uint64_t> released_rule_watches;
  std::vector<std::uint64_t> released_run_rule_watches;
  std::vector<std::string> pose_components;

  ReplyOutcome Run(const link::Command type, const void *body, const Lane lane, Builder &b,
                   const std::stop_token stop) noexcept override {
    if (type == link::Command::set_io_output && stop.stop_requested())
      return host_detail::Refuse(Error("component_action_interrupted_by_stop"));
    Call call{type, lane, Inspect(type, body)};
    {
      const std::lock_guard lock(mutex_);
      calls_.push_back(call);
    }
    if (type == link::Command::submit && submit_gate != nullptr) submit_gate->Wait();
    if (type == link::Command::set_io_output && write_gate != nullptr) write_gate->Wait();
    if (type == link::Command::reset_active_tcp && reset_active_tcp_gate != nullptr) reset_active_tcp_gate->Wait();
    if (const auto refused = refusals.find(type); refused != refusals.end())
      return host_detail::Refuse(refused->second);
    const auto ok = [](const Offset<void> value) -> ReplyOutcome { return ReplyValue{link::Reply::NONE, value}; };
    switch (type) {
      case link::Command::submit: {
        std::uint64_t operation{};
        {
          const std::lock_guard lock(mutex_);
          operation = next_operation++;
        }
        const auto key = b.CreateString(call.at("request_key"));
        const auto assignments = b.CreateVector(std::vector<Offset<link::ParticipantAssignment>>{});
        const auto accepted = link::CreateOperationAccepted(b, 11, operation, 1U, assignments,
                                                            link::RequestReplayStatus::accepted_new, key);
        const auto tcp = b.CreateVector(std::vector<Offset<link::ActiveTcpRobot>>{});
        return ok(link::CreateSubmitReply(b, accepted, tcp, 3U).Union());
      }
      case link::Command::stop:
      case link::Command::stop_program_run:
      case link::Command::cell_stop: {
        const auto covered = b.CreateVector(std::vector<Offset<link::StopAcceptedParticipant>>{});
        const auto key = b.CreateString("88000000000000070000000000000099");
        const auto stale = b.CreateVector(std::vector<Offset<link::StopStaleDiagnostic>>{});
        const auto accepted = link::CreateStopAccepted(b, 12, link::StopKind::operation, covered, stop_event, 0U,
                                                       flatbuffers::nullopt, link::RequestReplayStatus::accepted_new,
                                                       key, link::StopKind::operation, stale);
        if (type == link::Command::stop_program_run)
          return Ok(link::Reply::stop_program_run, link::CreateStopProgramRunReply(b, accepted));
        if (type == link::Command::cell_stop)
          return Ok(link::Reply::cell_stop, link::CreateCellStopReply(b, accepted));
        return Ok(link::Reply::stop, link::CreateStopReply(b, accepted));
      }
      case link::Command::reset: {
        const auto key = b.CreateString(reset_key);
        const auto accepted = link::CreateOperationControlAccepted(b, 3U, 13, link::OperationControlKind::reset,
                                                                   reset_operation, reset_revision,
                                                                   link::RequestReplayStatus::accepted_new, key);
        return ok(link::CreateResetReply(b, accepted, 4U).Union());
      }
      case link::Command::query_operation: {
        const auto participants = b.CreateVector(std::vector<Offset<link::OperationParticipant>>{});
        const auto binding = b.CreateString("binding");
        const auto operation = link::CreateOperationState(b, flatbuffers::nullopt, query_operation, query_revision,
                                                          participants, binding);
        const auto target = TargetRef(b, "r1");
        return ok(link::CreateQueryOperationReply(b, operation, 0, target).Union());
      }
      case link::Command::get_operation_recovery: {
        const auto participants = b.CreateVector(std::vector<Offset<link::RecoveryParticipant>>{});
        const auto assessment = Assessment(b, offered, execution_id);
        return ok(link::CreateGetOperationRecoveryReply(b, query_revision, flatbuffers::nullopt, participants,
                                                        assessment)
                      .Union());
      }
      case link::Command::apply_operation_recovery: {
        const auto key = b.CreateString(call.at("request_key"));
        const auto assessment = Assessment(b, offered, execution_id);
        const auto result = link::CreateRecoveryActionResult(b, true, link::RecoveryAction::replan_from_stopped_state,
                                                             0, key, assessment);
        return ok(link::CreateApplyOperationRecoveryReply(b, result).Union());
      }
      case link::Command::close_operation: {
        const auto key = b.CreateString(call.at("request_key"));
        const auto assessment = Assessment(b, offered, execution_id);
        const auto result = link::CreateCloseOperationResult(b, true, 0, key, assessment);
        return ok(link::CreateCloseOperationReply(b, result).Union());
      }
      case link::Command::register_io_watch: {
        std::uint64_t id{};
        {
          const std::lock_guard lock(mutex_);
          id = next_registration++;
        }
        const auto generation = b.CreateString("1");
        const auto registration_id = b.CreateString(std::to_string(id));
        const auto scope = link::CreateIoWatchScope(b, kRun, link::CreateNodeAddress(b, 1U, b.CreateString("n1")));
        const auto registration = link::CreateIoWatchRegistration(b, generation, registration_id, scope);
        const auto result = link::CreateIoWatchResult(
            b, watch_matched_when_armed ? link::IoWatchState::matched : link::IoWatchState::pending);
        return ok(link::CreateRegisterIoWatchReply(b, registration, result, watch_matched_when_armed).Union());
      }
      case link::Command::start_mock_io_node_simulation: {
        const auto binding = b.CreateString("binding");
        const auto node = b.CreateString("n1");
        const auto index = b.CreateString("4");
        const auto started = b.CreateString("123");
        const auto signals = b.CreateVector(std::vector<Offset<link::MockSimulationSignalAck>>{});
        return ok(link::CreateStartMockIoNodeSimulationReply(b, link::MockSimulationStartStatus::accepted, binding, 3U,
                                                             kRun, node, 1U, index, started, signals)
                      .Union());
      }
      case link::Command::set_io_output: {
        const auto result = link::CreateIoOutputWriteResult(b, 0, link::ActionOutcome::succeeded);
        return ok(link::CreateSetIoOutputReply(b, result).Union());
      }
      case link::Command::query_target: {
        const auto name = b.CreateString("part_present");
        const auto source = b.CreateString("source");
        const auto continuity = b.CreateString("0");
        const auto observation = link::CreateIoSignalObservation(b, 0, name, link::IoValueType::bool_, true,
                                                                 link::IoSignalQuality::fresh, source, 0, 0,
                                                                 flatbuffers::nullopt, continuity);
        const auto binding = b.CreateString("binding");
        const auto schema = b.CreateString("manyforge.target_observation.v3");
        const auto signal = Signal(b, "io1", "part_present");
        const auto value = link::CreateIoSignalTargetObservation(b, 1U, binding, schema, signal, observation);
        return ok(link::CreateQueryTargetReply(b, link::TargetObservation::io_signal, value.Union()).Union());
      }
      case link::Command::publish_program_bbkeys: {
        const auto binding = b.CreateString("binding");
        const auto epoch = b.CreateString("1");
        return ok(link::CreatePublishProgramBbkeysReply(b, link::BlackboardAckStatus::accepted, binding, 1U, 1U, kRun,
                                                        epoch)
                      .Union());
      }
      default: return ok(Empty(b));
    }
  }
  std::atomic<std::uint64_t> prepared_after{};
  std::optional<link::PreparationDiscardReason> preparation_invalidation;
  std::atomic<std::uint64_t> discarded_preparation{};
  std::atomic<std::uint64_t> submitted_preparation{};
  std::atomic<bool> submitted_via_preparation{};
  std::optional<core::ErrorDTO> DiscardTargetPreparation(
      std::uint64_t run, std::uint64_t request, std::string_view component,
      std::string_view target) noexcept override {
    EXPECT_EQ(run, kRun);
    EXPECT_EQ(component, "r1");
    EXPECT_EQ(target, "arm");
    discarded_preparation.store(request);
    return std::nullopt;
  }
  ReplyOutcome SubmitTarget(std::uint64_t run, const link::SubmitCommand &submit, std::optional<std::uint64_t> id,
                            std::shared_ptr<core::IExecutionMotionEffects> effects, Lane lane, Builder &builder,
                            std::stop_token stop) noexcept override {
    EXPECT_EQ(run, kRun);
    submitted_effects = std::move(effects);
    submitted_via_preparation.store(true);
    submitted_preparation.store(id.value_or(0U));
    return Run(link::Command::submit, &submit, lane, builder, stop);
  }

  std::variant<core::PreparedJoinResult, core::ErrorDTO> PrepareTarget(
      std::uint64_t run, std::uint64_t request, const link::PrepareMembers &,
      std::optional<std::uint64_t> predecessor, std::stop_token) noexcept override {
    EXPECT_EQ(run, kRun);
    EXPECT_NE(request, 0U);
    prepared_after.store(predecessor.value_or(0U));
    const auto status = joined_preparation.load();
    if (status == core::PreparedJoin::kUnavailable)
      return core::PreparedJoinResult{status, link::ErrorDetailsPlanningFailureJoinFailure::limit};
    if (status == core::PreparedJoin::kCollision)
      return core::PreparedJoinResult{status, {}, core::MakeError(core::ErrorCode::kValidationCollision)};
    return core::PreparedJoinResult{status, {}};
  }
  std::optional<link::PreparationDiscardReason> ReadPreparationDiscard(
      std::uint64_t, std::uint64_t, std::string_view, std::string_view) noexcept override {
    return preparation_invalidation;
  }

  /// The motion's object as the Kernel gets it with a Start.
  std::shared_ptr<core::IExecutionMotionEffects> submitted_effects;
  std::variant<double, core::ErrorDTO> OutputLag(std::uint64_t, const SignalKey &output) noexcept override {
    if (output.component_id != "cell_io") return core::MakeError("io_signal_unknown", core::ErrorReason::signal_not_output);
    return 0.02;
  }

  std::atomic<core::PreparedJoin> joined_preparation{core::PreparedJoin::kNone};
  std::atomic<core::BlendDisposition> blend_disposition{core::BlendDisposition::kWaiting};
  std::shared_ptr<core::ExecutionDispatchToken> arm_dispatch;
  std::uint64_t armed_operation{};
  bool arm_refused_after_stop{};
  ReplyOutcome ArmTarget(std::uint64_t run, std::uint64_t, std::uint64_t predecessor,
                         const link::ArmMembers &members,
                         std::shared_ptr<core::ExecutionDispatchToken> dispatch,
                         Builder &builder, std::stop_token stop) noexcept override {
    EXPECT_EQ(run, kRun);
    EXPECT_EQ(predecessor + 1U, next_operation);
    EXPECT_EQ(members.submit()->attribution()->transport(), link::AttributionTransport::internal);
    EXPECT_EQ(members.submit()->attribution()->assurance(), link::AttributionAssurance::unverified);
    EXPECT_EQ(members.submit()->attribution()->principal_id(), nullptr);
    armed_operation = next_operation;
    arm_dispatch = std::move(dispatch);
    if (arm_refused_after_stop) {
      MotionEndRead end;
      end.state = OperationState(predecessor, core::OperationStateKind::kStopped);
      end.state->stop_event_id = core::StopEventId(8U);
      {
        const std::lock_guard lock(mutex_);
        ended[predecessor] = std::move(end);
      }
      return host_detail::Refuse(core::MakeError(core::ErrorCode::kExecutionRejected,
                                                 core::ErrorReason::participant_engine_busy));
    }
    return Run(link::Command::submit, members.submit(), Lane::kPlanning, builder, stop);
  }
  /// OD-651: the confirm items bound on this I/O layer (none: refused).
  std::shared_ptr<core::IoSignalSubsystem> confirm_signals;
  std::variant<ConfirmBinding, core::ErrorDTO> BindConfirm(
      std::uint64_t run, std::span<const core::IoConfirmItemDTO> items) noexcept override {
    EXPECT_EQ(run, kRun);
    if (!confirm_signals) return EngineHost::BindConfirm(run, items);
    auto bound = confirm_signals->BindConfirm(items);
    if (!bound.ok()) return bound.error();
    return ConfirmBinding{confirm_signals, bound.value()};
  }
  core::BlendDisposition BlendState(std::uint64_t id,
      const std::shared_ptr<core::ExecutionDispatchToken> &dispatch) noexcept override {
    EXPECT_EQ(id, armed_operation);
    EXPECT_EQ(dispatch, arm_dispatch);
    if (dispatch->fence_reason() == core::ExecutionDispatchToken::FenceReason::kDisarmed)
      return core::BlendDisposition::kDisarmed;
    return blend_disposition.load();
  }

  std::optional<MotionEndRead> MotionEnd(std::uint64_t operation_id) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = ended.find(operation_id);
    if (found == ended.end()) return std::nullopt;
    return found->second;
  }
  std::optional<core::ErrorDTO> CancelMotion(std::uint64_t operation_id, const core::RequestKey &submit_key,
                                             const link::RequestAttribution *attribution) noexcept override {
    const std::lock_guard lock(mutex_);
    cancelled_motions_.push_back(MotionCancel{operation_id, submit_key, attribution != nullptr});
    return std::nullopt;
  }
  /// Another Stop already covers the running motion.
  std::atomic<bool> motion_stopped{false};
  std::atomic<int> late_stops_asked{0};
  bool StopForLateFailure(std::uint64_t operation_id, const core::RequestKey &submit_key) noexcept override {
    const bool sent = !motion_stopped && EngineHost::StopForLateFailure(operation_id, submit_key);
    ++late_stops_asked;
    return sent;
  }
  std::optional<ServoGraspCheck> GraspCheckOf(const link::SubmitCommand &) noexcept override {
    ++grasp_check_calls;
    return servo_grasp_check;
  }
  bool ReadServoGrasp(const ServoGraspCheck &) noexcept override { return servo_grasp_confirmed; }
  std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> StopTcpPose(
      const core::ParticipantFinalStateDTO &, std::string_view component_id) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      pose_components.emplace_back(component_id);
    }
    core::Pose3DTO pose;
    pose.position_m.z_m = 0.25;
    return std::optional<core::Pose3DTO>(pose);
  }
  std::optional<StopEndRead> StopEnd(std::uint64_t event_id) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = stops_complete.find(event_id);
    if (found == stops_complete.end()) return std::nullopt;
    return found->second;
  }
  std::optional<ControlEndRead> ControlEnd(std::uint64_t operation_id, const core::RequestKey &,
                                           std::uint64_t) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = controls_ended.find(operation_id);
    if (found == controls_ended.end()) return std::nullopt;
    return found->second;
  }
  std::variant<Offset<link::PlanningJob>, core::ErrorDTO> PlanJob(link::Command, const void *, Builder &b,
                                                                  const JobAccepted &accepted,
                                                                  std::stop_token) noexcept override {
    accepted(Job(b, link::PlanningJobState::accepted), "pick-1");
    if (planning_gate) planning_gate->Wait();
    return Job(b, link::PlanningJobState::done);
  }
  std::variant<OpenRunRead, core::ErrorDTO> OpenRun(std::uint64_t run, const link::OpenRunMembers &members,
                                                    er::RunCapacities &capacities) noexcept override {
    route_capacities.push_back(members.route_capacity());
    if (open_run_busy) return Error("apply_in_progress");
    if (auto refusal = CheckExchangeReadiness(exchanges, devices)) return *refusal;
    capacities.any_node = 64U;
    capacities.run_scope = 64U;
    for (const auto *robot : {"r1", "g1"}) {
      capacities.addressed[er::ElementKey{er::ElementKind::kTarget, robot, "arm"}] = 64U;
      capacities.addressed[er::ElementKey{er::ElementKind::kTarget, robot, "arm"}] = 64U;
    }
    capacities.addressed[er::ElementKey{er::ElementKind::kIo, "io1", {}}] = 64U;
    OpenRunRead read;
    read.claim_generation = 3U;
    read.nodes = 4U;
    if (open_capture) {
      read.nodes = static_cast<std::uint32_t>(open_capture->table->nodes.size());
      read.selection_mask_bytes = (open_capture->table->named_selections.size() + 7U) / 8U;
    }
    if (open_scope) {
      read.scope.program_run_id = run;
      read.scope.scope = *open_scope;
    }
    return read;
  }
  void RunAnswered(std::uint64_t program_run_id) noexcept override { answered_runs.push_back(program_run_id); }
  std::optional<core::ErrorDTO> CloseRunGate() noexcept override {
    if (close_run_busy) return Error("apply_in_progress");
    return std::nullopt;
  }
  std::optional<core::ErrorDTO> RetireRunOperations(std::uint64_t, std::stop_token) noexcept override {
    ++retirements;
    if (retirement_gate != nullptr) retirement_gate->Wait();
    return retirement_refusal;
  }
  std::optional<core::ErrorDTO> ReleaseManualOperations(const core::PublicRequestContextDTO &context,
                                                        std::stop_token) noexcept override {
    if (retirement_gate != nullptr) retirement_gate->Wait();
    const std::lock_guard lock(mutex_);
    manual_releases.push_back(context);
    return retirement_refusal;
  }
  std::variant<std::uint64_t, core::ErrorDTO> RegisterRuleWatch(std::uint64_t, std::string_view rule_id,
                                                                core::IoGlobalRuleState expected, bool not_equal,
                                                                bool edge) noexcept override {
    const std::lock_guard lock(mutex_);
    rule_watches_.push_back(RuleWatch{std::string(rule_id), expected, not_equal, edge});
    return std::uint64_t{5U};
  }
  void ReleaseRuleWatch(std::uint64_t watch_id) noexcept override { released_rule_watches.push_back(watch_id); }
  void ReleaseRunRuleWatches(std::uint64_t run) noexcept override { released_run_rule_watches.push_back(run); }
  engine_facts::WatchRead RuleWatchReader(std::uint64_t) override {
    return [this] { return rule_watch_met; };
  }
  engine_facts::WatchRead IoWatchReader(const link::IoWatchRegistration &) override {
    return [this] { return io_watch_met; };
  }
  engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t, const link::PublishProgramBbkeysCommand &) override {
    return [] { return false; };
  }
  std::variant<PneumaticPlan, core::ErrorDTO> ResolvePneumatic(std::uint64_t,
                                                               const link::GripperCommandMembers &) noexcept override {
    return plan;
  }
  std::optional<core::ErrorDTO> AdmitValves(const PneumaticPlan &) noexcept override { return admission_refusal; }
  bool NodeHeld(std::uint64_t, const NodeKey &) noexcept override { return node_held; }
  ValveWriteResult WriteValve(std::uint64_t, const NodeKey &, const PneumaticValve &valve,
                              const std::stop_token &stop) noexcept override {
    if (stop.stop_requested())
      return core::MakeError("component_action_interrupted_by_stop", core::ErrorReason::stop_before_output_sent);
    {
      const std::lock_guard lock(mutex_);
      valves_.push_back(valve.device + "/" + valve.signal.signal_name + "=" + (valve.value ? "1" : "0"));
    }
    if (valve_gate != nullptr) valve_gate->Wait();
    if (valve_refusal) return *valve_refusal;
    return link::ActionOutcome::succeeded;
  }
  std::variant<bool, core::ErrorDTO> AwaitInput(std::uint64_t, const NodeKey &, const PneumaticInput &,
                                                const std::optional<std::chrono::steady_clock::time_point> deadline,
                                                std::stop_token cancel) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      input_deadlines.push_back(deadline);
    }
    if (!inputs_wait_for_cancel) return true;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    changed.wait_until(lock, cancel, deadline.value_or(std::chrono::steady_clock::now() + kBound),
                       [] { return false; });
    return false;
  }
  /// A required input's confirmation read finds it held; the grasp
  /// evidence (its own signal) answers `grasp_evidence_value`.
  std::variant<bool, core::ErrorDTO> ReadInput(std::uint64_t, const NodeKey &,
                                               const PneumaticInput &input) noexcept override {
    if (input.signal.signal_name == "workpiece_grasped") return grasp_evidence_value;
    return input.expected;
  }
  std::variant<LogicalPositionEnd, core::ErrorDTO> RecordLogicalPosition(const link::SubmitCommand &logical,
                                                                         std::stop_token) noexcept override {
    const std::lock_guard lock(mutex_);
    valves_.push_back("logical " + Str(logical.operation()->request_context()->request_key()));
    return logical_end;
  }
  bool Dwell(std::chrono::nanoseconds dwell, std::stop_token cancel) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      dwells.push_back(dwell);
    }
    if (dwell_waits_for_cancel) {
      {
        const std::lock_guard lock(mutex_);
        dwelling_ = true;
      }
      dwell_changed_.notify_all();
      std::mutex mutex;
      std::condition_variable_any ended_wait;
      std::unique_lock lock(mutex);
      ended_wait.wait_for(lock, cancel, kBound, [] { return false; });
    }
    return !cancel.stop_requested();
  }
  /// The dwell has started (bounded wait).
  bool Dwelling() {
    std::unique_lock lock(mutex_);
    return dwell_changed_.wait_for(lock, kBound, [this] { return dwelling_; });
  }
  std::variant<SimulationEnd, core::ErrorDTO> Simulate(link::L1Request, const void *,
                                                       std::stop_token) noexcept override {
    return simulation;
  }

 private:
  static Offset<link::PlanningJob> Job(Builder &b, const link::PlanningJobState state) {
    const auto id = b.CreateString("pick-1");
    const auto schema = b.CreateString("manyforge.planning_job.v1");
    return link::CreatePlanningJob(b, 0, id, link::PickPlaceKind::pick, 0, schema, state);
  }
  /// The members of a command body a test checks (bodies a test built
  /// empty read as empty).
  static std::map<std::string, std::string> Inspect(const link::Command type, const void *body) {
    std::map<std::string, std::string> fields;
    if (body == nullptr) return fields;
    switch (type) {
      case link::Command::submit: {
        const auto *submit = static_cast<const link::SubmitCommand *>(body);
        if (submit->operation() != nullptr && submit->operation()->request_context() != nullptr)
          fields["request_key"] = Str(submit->operation()->request_context()->request_key());
        break;
      }
      case link::Command::stop: {
        const auto *stop = static_cast<const link::StopCommand *>(body);
        if (const auto *request = stop->request()) {
          if (request->request_context() != nullptr) {
            fields["request_key"] = Str(request->request_context()->request_key());
            fields["source_label"] = Str(request->request_context()->source_label());
          }
          fields["reason"] = Str(request->reason());
          if (const auto *operations = request->operations(); operations != nullptr && operations->size() == 1U) {
            fields["operation_id"] = std::to_string(operations->Get(0)->operation_id());
            fields["expected_revision"] = std::to_string(operations->Get(0)->expected_operation_revision());
          }
          if (const auto *components = request->components(); components != nullptr && components->size() == 1U)
            fields["component_id"] = Str(components->Get(0)->controllable_component_id());
        }
        if (stop->attribution() != nullptr)
          fields["transport"] = link::EnumNameAttributionTransport(stop->attribution()->transport());
        break;
      }
      case link::Command::reset: {
        const auto *reset = static_cast<const link::ResetCommand *>(body);
        if (const auto *request = reset->request()) {
          fields["operation_id"] = std::to_string(request->operation_id());
          fields["expected_revision"] = std::to_string(request->expected_operation_revision());
          if (request->request_context() != nullptr)
            fields["request_key"] = Str(request->request_context()->request_key());
          fields["reason"] = Str(request->reason());
          if (request->execution_scope() != nullptr)
            fields["execution_scope"] = Str(request->execution_scope()->node_instance_id());
        }
        break;
      }
      case link::Command::query_operation: {
        const auto *query = static_cast<const link::QueryOperationCommand *>(body)->query();
        if (query != nullptr) {
          fields["program_binding_id"] = Str(query->program_binding_id());
          fields["program_run_id"] = std::to_string(query->program_run_id());
          if (query->target() != nullptr) fields["component_id"] = Str(query->target()->component_id());
        }
        break;
      }
      case link::Command::get_operation_recovery:
        fields["operation_id"] =
            std::to_string(static_cast<const link::GetOperationRecoveryCommand *>(body)->operation_id());
        break;
      case link::Command::apply_operation_recovery: {
        const auto *apply = static_cast<const link::ApplyOperationRecoveryCommand *>(body);
        fields["operation_id"] = std::to_string(apply->operation_id());
        fields["expected_revision"] = std::to_string(apply->expected_operation_revision());
        if (const auto *request = apply->request()) {
          fields["request_key"] = Str(request->request_key());
          fields["action"] = link::EnumNameRecoveryAction(request->action());
          fields["expected_execution_id"] = std::to_string(request->expected_execution_id());
          fields["expected_assessment_revision"] = std::to_string(request->expected_assessment_revision());
          fields["expected_control_command_epoch"] = std::to_string(request->expected_control_command_epoch());
          fields["principal_id"] = Str(request->principal_id());
        }
        break;
      }
      case link::Command::close_operation: {
        const auto *close = static_cast<const link::CloseOperationCommand *>(body);
        fields["operation_id"] = std::to_string(close->operation_id());
        fields["request_key"] = Str(close->request_key());
        const auto revision = close->expected_assessment_revision();
        fields["expected_assessment_revision"] = revision ? std::to_string(*revision) : "absent";
        break;
      }
      case link::Command::register_io_watch: {
        const auto *watch = static_cast<const link::RegisterIoWatchCommand *>(body);
        if (watch->request() != nullptr) {
          fields["trigger"] = link::EnumNameWatchTrigger(watch->request()->trigger());
          if (watch->request()->signal() != nullptr)
            fields["signal_name"] = Str(watch->request()->signal()->signal_name());
        }
        break;
      }
      case link::Command::release_io_watch: {
        const auto *release = static_cast<const link::ReleaseIoWatchCommand *>(body);
        if (release->registration() != nullptr)
          fields["registration_id"] = Str(release->registration()->registration_id());
        break;
      }
      case link::Command::start_mock_io_node_simulation: {
        const auto *start = static_cast<const link::StartMockIoNodeSimulationCommand *>(body);
        if (start->request() != nullptr) fields["node_instance_id"] = Str(start->request()->node_instance_id());
        break;
      }
      case link::Command::end_mock_io_node_simulation: {
        const auto *end = static_cast<const link::EndMockIoNodeSimulationCommand *>(body);
        if (end->request() != nullptr) fields["node_instance_id"] = Str(end->request()->node_instance_id());
        break;
      }
      case link::Command::cancel_planning_job:
        fields["job_id"] = Str(static_cast<const link::CancelPlanningJobCommand *>(body)->job_id());
        break;
      case link::Command::publish_program_bbkeys: {
        const auto *publish = static_cast<const link::PublishProgramBbkeysCommand *>(body);
        if (publish->request() != nullptr) fields["message_sequence"] = Str(publish->request()->message_sequence());
        break;
      }
      default: break;
    }
    return fields;
  }

  std::mutex mutex_;
  std::condition_variable dwell_changed_;
  bool dwelling_{};
  std::vector<Call> calls_;
  std::vector<std::string> valves_;
  std::stop_source write_epoch_;
  std::vector<MotionCancel> cancelled_motions_;
  std::vector<RuleWatch> rule_watches_;
};

/// The facts publisher's and the link's bindings, recorded.
struct Facts {
  explicit Facts(Log &log) : log(log) {}
  Log &log;
  std::mutex mutex;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> operations;
  std::vector<std::uint64_t> watches;
  std::vector<std::string> jobs;
  std::vector<std::uint64_t> pending_sources;
  std::vector<std::pair<std::uint64_t, std::uint32_t>> opened_runs;
  std::vector<std::uint64_t> closed_runs;
  std::vector<std::pair<std::uint64_t, link::PreparationDiscardReason>> discarded_preparations;
  FactHooks Hooks() {
    FactHooks hooks;
    hooks.bind_operation = [this](std::uint64_t request, std::uint64_t operation) {
      const std::lock_guard lock(mutex);
      operations.emplace_back(request, operation);
      log.Add("bind operation " + std::to_string(request));
    };
    hooks.bind_watch = [this](std::uint64_t request, engine_facts::WatchRead) {
      const std::lock_guard lock(mutex);
      watches.push_back(request);
    };
    hooks.bind_planning_job = [this](std::uint64_t, std::string job) {
      const std::lock_guard lock(mutex);
      jobs.push_back(std::move(job));
    };
    hooks.note_value_source_pending = [this](std::uint64_t run, engine_facts::ReadyProbe) {
      const std::lock_guard lock(mutex);
      pending_sources.push_back(run);
    };
    hooks.open_run = [this](std::uint64_t run, std::uint32_t nodes) {
      const std::lock_guard lock(mutex);
      opened_runs.emplace_back(run, nodes);
    };
    hooks.close_run = [this](std::uint64_t run) {
      const std::lock_guard lock(mutex);
      closed_runs.push_back(run);
    };
    hooks.add_frame_slots = [this](std::size_t frames) { log.Add("add_frame_slots " + std::to_string(frames)); };
    hooks.remove_frame_slots = [this](std::size_t frames) {
      log.Add("remove_frame_slots " + std::to_string(frames));
    };
    hooks.current_facts = [](RoutedRequest, Reply) {};
    hooks.preparation_discarded = [this](std::uint64_t request, link::PreparationDiscardReason reason) {
      const std::lock_guard lock(mutex);
      discarded_preparations.emplace_back(request, reason);
    };
    hooks.blend_status = [this](std::uint64_t request, link::P2BlendStatus status,
                                std::optional<engine_facts::BlendReason> reason) {
      if (status == link::P2BlendStatus::ready)
        log.Add("blend ready " + std::to_string(request));
      else if (reason)
        log.Add("blend exact node " + reason->node_instance_id);
    };
    hooks.blend_not_possible = [this](std::uint64_t request, link::P2BlendReasonCode reason,
                                      std::string node, std::optional<link::ErrorReason> error_reason) {
      log.Add("blend miss node " + node);
      log.Add(std::string("blend reason ") + link::EnumNameP2BlendReasonCode(reason));
      log.Add(std::string("blend error reason ") +
              (error_reason ? link::EnumNameErrorReason(*error_reason) : "none"));
      log.Add("blend miss " + std::to_string(request));
    };
    hooks.trigger_fired = [this](std::uint64_t request, const core::ExecutionTriggerDue &due, double) {
      log.Add("fired " + std::to_string(request) + "/" + std::to_string(due.index));
    };
    hooks.trigger_result = [this](std::uint64_t request, std::uint8_t index, link::TriggerOutcome outcome,
                                  std::optional<core::ErrorDTO> error) {
      log.Add("answered " + std::to_string(request) + "/" + std::to_string(index) + " " +
              link::EnumNameTriggerOutcome(outcome) + (error ? " " + error->code : std::string()));
    };
    hooks.late_failure = [this](const LateFailure &failure, std::uint64_t stopped) {
      log.Add("late failure " + std::to_string(failure.request_id) + " " + std::string(failure.error.code) +
              " stopped " + std::to_string(stopped));
    };
    return hooks;
  }
};

/// The router, the tables and the fakes; the run is opened first.
class Bench : public ::testing::Test {
 protected:
  Bench()
      : facts(log), link(log), elements_(host, facts.Hooks(), signal_),
        router(link.Sink(), elements_.Handlers(), 2U) {
    elements_.Attach(router);
  }
  void SetUp() override {
    Route(1U, Row::run_open_run, Kind(), OpenRun(), std::nullopt);
    const auto opened = Expect(1U, Frame::kResult);
    const auto *value = opened.Result<link::OpenRunResult>(link::L1Result::run_open_run);
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(value->program_run_id(), kRun);
    EXPECT_EQ(value->claim_generation(), 3U);
    // OD-429: the run's F3 may follow once its answer is on the link.
    ASSERT_EQ(host.answered_runs.size(), 1U);
  }
  void Route(const std::uint64_t id, const Row row, const Target &element, const Body &body = {},
             const std::optional<std::string> &node = std::string("n1"),
             const std::optional<std::uint64_t> run = kRun) {
    router.Route(Req(id, row, element, body, node, run));
  }
  std::optional<std::uint64_t> UrgentStop(std::uint64_t id, Row row, link::Command command, const Body &body) {
    Fbb request;
    const auto value = body(request);
    const auto accepted = test::SubmitUrgentStop(elements_, host, id, kRun, row, command, request, value);
    EXPECT_TRUE(link.Silent(id));
    return accepted;
  }
  Frame Expect(std::uint64_t id, Frame::Kind kind) {
    auto frame = link.Next(id);
    EXPECT_TRUE(frame) << "request " << id;
    if (!frame) return Frame{};
    EXPECT_EQ(frame->kind, kind) << "request " << id << " " << frame->code;
    return *frame;
  }
  std::string Refused(std::uint64_t id) { return Expect(id, Frame::kRefusal).code; }
  /// The cancel `id`'s own outcome.
  link::CancelOutcome CancelOutcome(std::uint64_t id, const link::L1Result arm = link::L1Result::target_cancel) {
    const auto frame = Expect(id, Frame::kResult);
    const auto *value = frame.Result<link::CancelResult>(arm);
    return value != nullptr ? value->outcome() : link::CancelOutcome::already_ended;
  }
  /// A motion's outcome from its result frame.
  link::MotionOutcome MotionOutcome(std::uint64_t id, const link::L1Result arm = link::L1Result::target_submit) {
    const auto frame = Expect(id, Frame::kResult);
    const auto *value = frame.Result<link::SubmitResult>(arm);
    return value != nullptr ? value->outcome() : link::MotionOutcome::unknown;
  }
  void End(std::uint64_t operation, const core::OperationStateKind state) {
    {
      MotionEndRead end;
      end.state = OperationState(operation, state);
      host.ended[operation] = std::move(end);
    }
    static_cast<void>(PumpUntilEnded());
  }
  /// Test-only, bounded by kBound: until `done()` holds, woken by the
  /// bench's change signal (the host raises it after it keeps a request,
  /// past the steps a test asserts on right after `accepted`).
  template <typename Done>
  bool WaitFor(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (true) {
      const auto seen = signal_.Generation();
      if (done()) return true;
      if (std::chrono::steady_clock::now() >= deadline) return false;
      static_cast<void>(signal_.WaitAfter(seen, deadline, {}));
    }
  }
  /// Test-only, bounded by kBound: until the pool request's handler has
  /// returned (a refused Start answers before it leaves the in-flight set).
  bool PoolSettled(std::uint64_t request_id) {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (router.PoolRunningForTest(request_id)) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::yield();
    }
    return true;
  }
  /// End passes until one ends something, within the bench's bound: the
  /// host answers `accepted` before it keeps the request, and the Kernel's
  /// change signal after the keep wakes the next pass (as the ends thread).
  bool PumpUntilEnded() {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (true) {
      const auto seen = signal_.Generation();
      if (elements_.Pump()) return true;
      if (std::chrono::steady_clock::now() >= deadline) return false;
      static_cast<void>(signal_.WaitAfter(seen, deadline, {}));
    }
  }

  /// Test-only, bounded by kBound: end passes until `done()`. A device's
  /// worker raises the process's change signal, not the bench's.
  template <typename Done>
  bool PumpUntil(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (!done()) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      static_cast<void>(elements_.Pump());
      std::this_thread::yield();
    }
    return true;
  }

  /// The position of the last `event` (a request's result, after its
  /// `accepted`), or -1.
  std::ptrdiff_t Last(const std::string &event) {
    const auto events = log.Events();
    const auto found = std::find(events.rbegin(), events.rend(), event);
    return found == events.rend() ? -1 : events.rend() - found - 1;
  }
  /// Test-only, bounded by kBound: until the device's line has made `count`
  /// output writes (nothing raises the change signal for them).
  bool Written(const std::size_t count) {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (host.CallsOf(link::Command::set_io_output).size() < count) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::yield();
    }
    return true;
  }
  /// A (10, operation 100, node a) runs and B (12, operation 101, node b) is
  /// armed after it with `writes` in the gap.
  void ArmWithGap(std::vector<GapWrite> writes) {
    Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
    Expect(10U, Frame::kAccepted);
    Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
    Expect(11U, Frame::kResult);
    Route(12U, Row::target_arm, Robot(), ArmWithWrites(12U, 10U, 11U, std::move(writes)), "b");
  }
  /// The controller accepted B, and the Kernel took it over from A.
  void CommitB() {
    ASSERT_TRUE(host.arm_dispatch->TryAdmit());
    host.arm_dispatch->ObserveBlendResponse(true);
    host.blend_disposition.store(core::BlendDisposition::kCommitted);
    End(100U, core::OperationStateKind::kCompleted);
  }
  /// After a blend that did not commit: its write was never made, and its
  /// writer has both its places on the device's line again. A gap write sent
  /// after all would have been made before these two.
  void ExpectNoGapWrite() {
    Route(30U, Row::io_set_io_output, Io(), {}, "glue");
    Route(31U, Row::io_set_io_output, Io(), {}, "glue");
    Expect(30U, Frame::kResult);
    Expect(31U, Frame::kResult);
    EXPECT_EQ(host.CallsOf(link::Command::set_io_output).size(), 2U);
    EXPECT_EQ(log.At("frame 20"), -1);
  }

  core::ExecutionEventChangeSignal signal_;
  Log log;
  void CheckExactStopAfterMiss(core::BlendDisposition disposition,
                               std::optional<core::ErrorReason> refusal = std::nullopt);
  FakeHost host;
  Facts facts;
  Link link;
  EngineElements elements_;
  er::EngineRequestRouter router;
};

/// A real receiver with a gate in its first selection encode, so the test
/// can fill the queue before the writer starts expanding the copied masks.
class SelectionReceiver {
 public:
  SelectionReceiver()
      : receiver_(std::in_place, el::kExecutionHostReceiver, std::string(kStart),
                  [](el::ReceivedRequest) {}), peer_(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)) {
    active_ = this;
  }
  ~SelectionReceiver() {
    first_encode_.Open();
    receiver_.reset();
    active_ = nullptr;
  }

  void Connect() {
    const ps::Fd listener(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    ASSERT_GE(listener.get(), 0);
    ASSERT_GE(peer_.get(), 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    auto *socket_address = reinterpret_cast<sockaddr *>(&address);
    // Let Linux assign an abstract socket address.
    ASSERT_EQ(::bind(listener.get(), socket_address, sizeof(address.sun_family)), 0);
    socklen_t address_size = sizeof(address);
    ASSERT_EQ(::getsockname(listener.get(), socket_address, &address_size), 0);
    ASSERT_EQ(::listen(listener.get(), 1), 0);
    ASSERT_EQ(::connect(peer_.get(), socket_address, address_size), 0);
    receiver_->Serve(listener.get(), POLLIN, 0);
    ASSERT_GE(receiver_->connection(), 0);
    const auto hello = el::EncodeHello(el::Link::kL1, el::Role::program_runner, kStart, 1U);
    ASSERT_EQ(ps::SendMessage(peer_.get(), -1, hello, el::kMaximumEngineFrameBytes,
                              ps::FramingClock::now() + kBound), ps::MessageSent::kSent);
    receiver_->Serve(listener.get(), 0, POLLIN);
    const auto reply = Read();
    ASSERT_TRUE(reply);
    ASSERT_TRUE(VerifiesAsL1(*reply));
    ASSERT_NE(el::HelloOf(el::Link::kL1, *reply), nullptr);
  }

  void AddFrameSlots(std::size_t frames) { receiver_->AddFrameSlots(frames); }
  bool Send(const el::SelectionAnswer &answer) {
    if (encode_ == nullptr) {
      encode_ = answer.encode;
      storage_ = answer.storage;
    }
    auto measured = answer;
    measured.encode = &MeasureEncode;
    if (!receiver_->SendSelection(measured)) return false;
    ++queued_selections_;
    return true;
  }
  bool Send(std::string bytes) { return receiver_->Send(std::move(bytes)); }
  bool WriterBlocked() { return first_encode_.Entered(); }
  void StartWriter() { first_encode_.Open(); }
  [[nodiscard]] std::size_t WriterAllocations() const { return writer_allocations_.load(); }
  [[nodiscard]] const el::SelectionStorage *Storage() const { return storage_.get(); }
  [[nodiscard]] std::size_t QueuedSelections() const { return queued_selections_; }

  std::optional<std::string> Read() const {
    std::string bytes;
    bool oversized = false;
    const auto read = ps::ReadMessage(peer_.get(), -1, bytes, el::kMaximumHostFrameBytes,
                                      oversized, ps::FramingClock::now() + kBound);
    if (read != ps::PacketRead::kLast || oversized) return std::nullopt;
    return bytes;
  }

 private:
  static std::string_view MeasureEncode(const el::SelectionAnswer &answer) {
    auto &peer = *active_;
    if (answer.request_id == 2U) peer.first_encode_.Wait();
    std::string_view bytes;
    peer.writer_allocations_.fetch_add(RouteAllocationsDuring([&] { bytes = peer.encode_(answer); }));
    return bytes;
  }

  static constexpr std::string_view kStart = "00000000000000a1";
  static inline SelectionReceiver *active_{};
  decltype(el::SelectionAnswer::encode) encode_{};
  std::shared_ptr<const el::SelectionStorage> storage_;
  std::size_t queued_selections_{};
  Gate first_encode_;
  std::atomic<std::size_t> writer_allocations_{};
  std::optional<el::EngineLinkReceiver> receiver_;
  ps::Fd peer_;
};

/// Capture the ordinary route answers in a preallocated receiving slot.
class StopRouteBench : public ::testing::Test {
 protected:
  StopRouteBench()
      : facts_(log_), elements_(host_, FactsForRoutes(), signal_),
        router_(Sink(), elements_.Handlers(), 1U) {
    frame_.reserve(catalog::kL1FrameAnswerBytes);
    elements_.Attach(router_);
  }

  void Open(const std::uint32_t capacity = kRouteCapacity,
            const std::shared_ptr<const core::ProgramRunExecutionCaptureDTO> &capture = {}) {
    auto &scope = host_.open_scope.emplace();
    scope.claim_generation = core::CellAdmissionClaimGeneration(3U);
    scope.program_run_id = core::ProgramRunNumber(kRun);
    scope.group_release_block_reasons = {{"inspection_station_alpha", {}},
                                         {"inspection_station_beta", {}}};
    host_.open_capture = capture;
    router_.Route(Req(1U, Row::run_open_run, Kind(), OpenRun(capacity), std::nullopt));
    host_.open_capture.reset();
    if (!selection_peer_) {
      ASSERT_EQ(frame_count_, 1U);
    }
    const auto open_frame = selection_peer_ ? selection_peer_->Read() : std::optional<std::string>(frame_);
    ASSERT_TRUE(open_frame);
    ASSERT_TRUE(VerifiesAsL1(*open_frame));
    const auto *result = link::GetL1Frame(open_frame->data())->message_as_result();
    ASSERT_NE(result, nullptr);
    const auto *opened = result->value_as_run_open_run();
    ASSERT_NE(opened, nullptr);
    EXPECT_EQ(opened->program_run_id(), kRun);
    EXPECT_EQ(host_.route_capacities, std::vector<std::uint32_t>{capacity});

    StopEndRead end;
    end.status.emplace();
    end.status->event_id = core::StopEventId(kEvent);
    end.status->complete = true;
    end.status->result = core::StopEventResult::kStopped;
    host_.stops_complete.emplace(kEvent, std::move(end));
  }

  void ExpectCompletion(const std::uint64_t id, const link::L1Result arm) {
    const auto before = frame_count_;
    EXPECT_TRUE(elements_.Pump());
    ASSERT_EQ(frame_count_, before + 1U);
    ASSERT_TRUE(VerifiesAsL1(frame_));
    const auto *result = link::GetL1Frame(frame_.data())->message_as_result();
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->request_id(), id);
    ASSERT_EQ(result->value_type(), arm);
    const auto *stop = static_cast<const link::StopResult *>(result->value());
    ASSERT_NE(stop, nullptr);
    ASSERT_NE(stop->stop_status(), nullptr);
    EXPECT_EQ(stop->stop_status()->event_id(), kEvent);
    EXPECT_EQ(stop->contained(), true);
    EXPECT_FALSE(elements_.Pump());
    EXPECT_EQ(frame_count_, before + 1U);
  }

  static constexpr std::uint64_t kEvent = 9U;
  core::ExecutionEventChangeSignal signal_;
  Log log_;
  FakeHost host_;
  Facts facts_;
  std::string frame_;
  std::size_t frame_count_{};
  std::unique_ptr<SelectionReceiver> selection_peer_;
  EngineElements elements_;
  er::EngineRequestRouter router_;

 private:
  FactHooks FactsForRoutes() {
    auto hooks = facts_.Hooks();
    hooks.add_frame_slots = [this, add = std::move(hooks.add_frame_slots)](std::size_t frames) {
      add(frames);
      if (selection_peer_) selection_peer_->AddFrameSlots(frames);
    };
    return hooks;
  }

  bool Receive(std::string_view bytes) {
    if (bytes.size() > frame_.capacity()) return false;
    frame_.assign(bytes);
    ++frame_count_;
    return true;
  }

  er::EngineRequestRouter::Sink Sink() {
    return {
        [this](std::string bytes) {
          if (selection_peer_) return selection_peer_->Send(std::move(bytes));
          return Receive(bytes);
        },
        [](std::uint64_t, const el::LinkErrorIn &) { return false; },
        [](const std::string &) {},
        [](const std::string &) {},
        [this](const el::SelectionAnswer &answer) {
          return selection_peer_ && selection_peer_->Send(answer);
        }};
  }
};

TEST_F(StopRouteBench, EngineStopRoutesReserveAndBindWithoutAllocatingAfterRunOpen) {
  ASSERT_NO_FATAL_FAILURE(Open());
  const std::array routes{
      std::pair{Row::cell_cell_stop, link::L1Result::cell_cell_stop},
      std::pair{Row::run_stop_program_run, link::L1Result::run_stop_program_run}};
  std::uint64_t id = 2U;
  for (const auto &[row, result] : routes) {
    SCOPED_TRACE(link::EnumNameL1Request(row));
    for (int attempt = 0; attempt < 2; ++attempt, ++id) {
      bool reserved = false;
      EXPECT_EQ(RouteAllocationsDuring([&] {
        reserved = elements_.ReserveUrgentStop(id, kRun, row);
      }), 0U);
      ASSERT_TRUE(reserved);
      const auto before = frame_count_;
      EXPECT_EQ(RouteAllocationsDuring([&] {
        elements_.BindUrgentStop(id, kEvent, nullptr);
      }), 0U);
      EXPECT_EQ(frame_count_, before);
      // The next route can bind the original event, as with a replay on a
      // new request ID, and still settles exactly once on its own L1 route.
      ExpectCompletion(id, result);
    }
  }
}

TEST_F(StopRouteBench, ReleasedStopRoutesReturnAllReservedSlotsWithoutAllocating) {
  ASSERT_NO_FATAL_FAILURE(Open());
  std::uint64_t first = 2U;
  for (int attempt = 0; attempt < 2; ++attempt, first += kStopCapacity) {
    std::size_t reserved = 0U;
    EXPECT_EQ(RouteAllocationsDuring([&] {
      for (std::size_t offset = 0U; offset < kStopCapacity; ++offset) {
        if (elements_.ReserveUrgentStop(first + offset, kRun, Row::run_stop_program_run)) ++reserved;
      }
    }), 0U);
    ASSERT_EQ(reserved, kStopCapacity);
    EXPECT_EQ(RouteAllocationsDuring([&] {
      for (std::size_t offset = 0U; offset < kStopCapacity; ++offset)
        elements_.ReleaseUrgentStop(first + offset);
    }), 0U);
  }
  EXPECT_EQ(frame_count_, 1U);  // Only OpenRun was answered.
}

TEST_F(StopRouteBench, SelectionStopsQueueAndEncodeWithoutAllocatingAndDeliverOrderedAnswers) {
  selection_peer_ = std::make_unique<SelectionReceiver>();
  ASSERT_NO_FATAL_FAILURE(selection_peer_->Connect());
  auto capture = test::SelectionCapture(kRun, 4U, {{"alpha", {0U, 2U}}, {"beta", {1U, 2U}}});
  ASSERT_NO_FATAL_FAILURE(Open(kRouteCapacity, capture));
  const std::weak_ptr<const core::ProgramRunExecutionCaptureDTO> pinned = capture;
  struct Selection {
    std::uint64_t id;
    std::uint64_t event;
    std::optional<std::uint64_t> revision;
    std::uint8_t mask;
    bool all;
    std::vector<std::uint64_t> indices;
  };
  const std::array<Selection, kStopCapacity> stops{{
      {2U, kEvent, 20U, 1U, false, {0U, 2U}},
      {3U, kEvent + 1U, 21U, 2U, false, {1U, 2U}},
      {4U, kEvent + 2U, 22U, 3U, false, {0U, 1U, 2U}},
      {5U, kEvent + 3U, 23U, 0U, true, {0U, 1U, 2U, 3U}},
      {6U, kEvent + 4U, std::nullopt, 0U, false, {}},
  }};
  for (const auto &stop : stops) {
    auto end = host_.stops_complete.at(kEvent);
    end.status->event_id = core::StopEventId(stop.event);
    host_.stops_complete.try_emplace(stop.event, std::move(end));
  }

  // Reuse and overwrite the Kernel's borrowed bitmap before the writer
  // expands any answer. The queue must keep each snapshot's own mask.
  std::array<std::uint8_t, 1U> mask{};
  for (const auto &stop : stops) {
    mask.front() = stop.mask;
    const auto groups = stop.mask != 0U ? std::span<const std::uint8_t>(mask)
                                       : std::span<const std::uint8_t>{};
    const core::ProgramSelectionSnapshot selection{
        stop.revision ? capture : nullptr, stop.revision, stop.all, groups};
    bool reserved = false;
    EXPECT_EQ(RouteAllocationsDuring([&] {
      reserved = elements_.ReserveUrgentStop(stop.id, kRun, Row::run_stop_program_selection);
      if (reserved) elements_.BindUrgentStop(stop.id, stop.event, &selection);
    }), 0U);
    ASSERT_TRUE(reserved);
    if (stop.id == stops.front().id) {
      ASSERT_TRUE(selection_peer_->WriterBlocked());
    }
  }
  capture.reset();
  EXPECT_FALSE(pinned.expired());
  ASSERT_TRUE(elements_.Pump());
  EXPECT_FALSE(elements_.Pump());
  selection_peer_->StartWriter();

  for (const auto &stop : stops) {
    const auto frame = selection_peer_->Read();
    ASSERT_TRUE(frame);
    ASSERT_TRUE(VerifiesAsL1(*frame));
    const auto *accepted = link::GetL1Frame(frame->data())->message_as_accepted();
    ASSERT_NE(accepted, nullptr);
    EXPECT_EQ(accepted->request_id(), stop.id);
    const auto *reply = accepted->value_as_run_stop_program_selection();
    ASSERT_NE(reply, nullptr);
    const auto revision = reply->hold_revision();
    EXPECT_EQ(revision.has_value(), stop.revision.has_value());
    if (revision && stop.revision) {
      EXPECT_EQ(*revision, *stop.revision);
    }
    const auto *indices = reply->selected_node_indices();
    ASSERT_NE(indices, nullptr);
    EXPECT_EQ(std::vector<std::uint64_t>(indices->begin(), indices->end()), stop.indices);
  }
  EXPECT_EQ(selection_peer_->WriterAllocations(), 0U);

  for (const auto &stop : stops) {
    const auto frame = selection_peer_->Read();
    ASSERT_TRUE(frame);
    ASSERT_TRUE(VerifiesAsL1(*frame));
    const auto *result = link::GetL1Frame(frame->data())->message_as_result();
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->request_id(), stop.id);
    const auto *reply = result->value_as_run_stop_program_selection();
    ASSERT_NE(reply, nullptr);
    ASSERT_NE(reply->stop_status(), nullptr);
    EXPECT_EQ(reply->stop_status()->event_id(), stop.event);
    EXPECT_EQ(reply->contained(), true);
  }
}

TEST_F(StopRouteBench, LargeCaptureReservesItsStopBacklogAndMaskStorageAtOpenRun) {
  constexpr std::uint32_t kLeaves = 2048U;
  constexpr std::uint32_t kNodes = kLeaves + 1U;
  constexpr std::uint32_t kGroups = 4096U;
  constexpr std::uint32_t kRunRoutes = el::RunRoutes(kLeaves);
  constexpr std::size_t kStops = el::RunUrgentStops(kLeaves);
  constexpr std::size_t kMaskBytes = (kGroups + 7U) / 8U;
  static_assert(kStops == 6146U && kMaskBytes == 512U);

  std::vector<core::ProgramExecutionSelectionDTO> groups;
  groups.reserve(kGroups);
  for (std::uint32_t group = 0U; group < kGroups; ++group)
    groups.push_back({"group_" + std::to_string(kGroups + group), {1U + group % kLeaves}});
  const auto capture = test::SelectionCapture(kRun, kNodes, std::move(groups));
  selection_peer_ = std::make_unique<SelectionReceiver>();
  ASSERT_NO_FATAL_FAILURE(selection_peer_->Connect());
  ASSERT_NO_FATAL_FAILURE(Open(kRunRoutes, capture));

  std::vector<std::uint8_t> mask(kMaskBytes);
  mask.back() = 0x80U;
  const auto enqueue = [&](std::size_t offset) {
    const std::uint64_t id = 2U + offset;
    if (!elements_.ReserveUrgentStop(id, kRun, Row::run_stop_program_selection)) return;
    const bool all = offset == 0U;
    const auto selected_groups = all ? std::span<const std::uint8_t>{} : std::span<const std::uint8_t>(mask);
    const core::ProgramSelectionSnapshot selection{capture, id, all, selected_groups};
    elements_.BindUrgentStop(id, kEvent, &selection);
  };
  EXPECT_EQ(RouteAllocationsDuring([&] { enqueue(0U); }), 0U);
  ASSERT_TRUE(selection_peer_->WriterBlocked());

  const auto *storage = selection_peer_->Storage();
  ASSERT_NE(storage, nullptr);
  EXPECT_EQ(el::SelectionStorageTestAccess::AnswerSlots(*storage), kStops);
  EXPECT_EQ(el::SelectionStorageTestAccess::IndexSlots(*storage), kStops);
  EXPECT_EQ(el::SelectionStorageTestAccess::QueuedMaskBytes(*storage), kStops * kMaskBytes);
  EXPECT_EQ(el::SelectionStorageTestAccess::WriterMaskBytes(*storage), kMaskBytes);
  EXPECT_EQ(RouteAllocationsDuring([&] {
    for (std::size_t offset = 1U; offset < kStops; ++offset) enqueue(offset);
  }), 0U);
  ASSERT_EQ(selection_peer_->QueuedSelections(), kStops);

  mask.back() = 0U;
  selection_peer_->StartWriter();
  for (std::size_t offset = 0U; offset < kStops; ++offset) {
    const auto frame = selection_peer_->Read();
    ASSERT_TRUE(frame);
    ASSERT_TRUE(VerifiesAsL1(*frame));
    const auto *accepted = link::GetL1Frame(frame->data())->message_as_accepted();
    ASSERT_NE(accepted, nullptr);
    EXPECT_EQ(accepted->request_id(), 2U + offset);
    const auto *reply = accepted->value_as_run_stop_program_selection();
    ASSERT_NE(reply, nullptr);
    const auto revision = reply->hold_revision();
    ASSERT_TRUE(revision);
    EXPECT_EQ(*revision, 2U + offset);
    const auto *indices = reply->selected_node_indices();
    ASSERT_NE(indices, nullptr);
    if (offset == 0U) {
      ASSERT_EQ(indices->size(), kNodes);
      EXPECT_EQ(indices->Get(0U), 0U);
      EXPECT_EQ(indices->Get(kNodes - 1U), kNodes - 1U);
    } else {
      ASSERT_EQ(indices->size(), 1U);
      EXPECT_EQ(indices->Get(0U), kLeaves);
    }
  }
  EXPECT_EQ(selection_peer_->WriterAllocations(), 0U);
}

// ---------------------------------------------------------------------------
// The request catalog and E4 (contract §3)

TEST(EngineElementsCatalog, EveryRowHasItsBodyAndE4Class) {
  using EK = er::ElementKind;
  using catalog::E4;
  // The contract's E4 class of every request the host serves.
  const std::map<std::pair<EK, std::string>, E4> expected{
      {{EK::kTarget, "submit"}, E4::kOpens},
      {{EK::kTarget, "stop"}, E4::kCompletes},
      {{EK::kTarget, "cancel"}, E4::kCompletes},
      {{EK::kTarget, "reset"}, E4::kCompletes},
      {{EK::kTarget, "apply_operation_recovery"}, E4::kCompletes},
      {{EK::kTarget, "close_operation"}, E4::kCompletes},
      {{EK::kTarget, "gripper_command"}, E4::kOpens},
      {{EK::kTarget, "query_target"}, E4::kCompletes},
      {{EK::kDataExchange, "exchange"}, E4::kCompletes},
      {{EK::kDataExchange, "cancel"}, E4::kCompletes},
      {{EK::kIo, "set_io_output"}, E4::kCompletes},
      {{EK::kIo, "query_target"}, E4::kCompletes},
      {{EK::kIo, "register_io_watch"}, E4::kOpens},
      {{EK::kIo, "clear_outside_change"}, E4::kCompletes},
      {{EK::kRules, "set_rule_active"}, E4::kCompletes},
      {{EK::kRules, "watch_value"}, E4::kOpens},
      {{EK::kValues, "publish_program_bbkeys"}, E4::kCompletes},
      {{EK::kFrames, "query_target"}, E4::kCompletes},
      {{EK::kPlanner, "plan_pick"}, E4::kOpens},
      {{EK::kPlanner, "plan_place"}, E4::kOpens},
      {{EK::kSimulator, "simulation_reset"}, E4::kOpens},
      {{EK::kSimulator, "simulation_step"}, E4::kOpens},
      {{EK::kRun, "stop_program_selection"}, E4::kCompletes},
      {{EK::kRun, "open_run"}, E4::kCompletes},
      {{EK::kRun, "close_run"}, E4::kCompletes},
      {{EK::kRun, "release_manual_operations"}, E4::kCompletes},
      {{EK::kRun, "reset_active_tcp"}, E4::kCompletes},
      {{EK::kPerception, "observe"}, E4::kOpens},
      {{EK::kPerception, "select_part"}, E4::kCompletes},
      {{EK::kPerception, "mark_part"}, E4::kCompletes},
      {{EK::kPerception, "cancel"}, E4::kCompletes},
      {{EK::kCell, "cell_stop"}, E4::kCompletes},
  };
  std::set<std::pair<EK, std::string>> seen;
  std::set<Row> bodies;
  for (const auto &row : catalog::kL1Rows) {
    // Every row is found by its body (C6), and every body names one row.
    EXPECT_EQ(catalog::L1RowOf(row.body), &row) << row.command;
    EXPECT_TRUE(bodies.insert(row.body).second) << row.command;
    seen.emplace(row.element, std::string(row.command));
    if (const auto e4 = expected.find({row.element, std::string(row.command)}); e4 != expected.end()) {
      EXPECT_EQ(row.e4, e4->second) << row.command;
    }
    // A Stop is never a line or pool request (OD-119) and never waits for
    // the composition.
    if (row.command == "stop" || row.command == "cell_stop" || row.command == "stop_program_selection" ||
        row.command == "stop_program_run") {
      EXPECT_EQ(row.disposition, catalog::Disposition::kAtOnce) << row.command;
      EXPECT_EQ(row.lane, Lane::kStableKernel) << row.command;
    }
    // At-once rows never wait for the composition (try_lock only).
    if (row.disposition == catalog::Disposition::kAtOnce) {
      EXPECT_NE(row.lane, Lane::kPlanning) << row.command;
    }
  }
  for (const auto &[key, e4] : expected) EXPECT_TRUE(seen.contains(key)) << key.second;
  // Every request union value has its row.
  for (auto value = static_cast<std::uint8_t>(Row::MIN) + 1U; value <= static_cast<std::uint8_t>(Row::MAX); ++value)
    EXPECT_NE(catalog::L1RowOf(static_cast<Row>(value)), nullptr) << value;
  // The two forms of the target's recovery are served alike.
  EXPECT_EQ(catalog::L1RowOf(Row::target_apply_operation_recovery)->disposition,
            catalog::L1RowOf(Row::target_apply_operation_recovery_query)->disposition);
  EXPECT_EQ(catalog::L1RowOf(Row::target_apply_operation_recovery)->lane,
            catalog::L1RowOf(Row::target_apply_operation_recovery_query)->lane);
}

// OD-450: the engine link has no `acknowledge_completed` row; the Kernel
// retires every completed operation itself.
TEST(EngineElementsCatalog, NoAcknowledgementRowIsServed) {
  for (const auto &row : catalog::kL1Rows) EXPECT_NE(row.command, "acknowledge_completed");
}

TEST(EngineElementsCatalog, MotionOutcomesOfContract31) {
  using K = core::OperationStateKind;
  using P = core::OperationPreemptionKind;
  EXPECT_EQ(MotionOutcomeOf(K::kCompleted, std::nullopt), link::MotionOutcome::succeeded);
  EXPECT_EQ(MotionOutcomeOf(K::kStopped, std::nullopt), link::MotionOutcome::interrupted);
  EXPECT_EQ(MotionOutcomeOf(K::kCancelledPreDispatch, std::nullopt), link::MotionOutcome::interrupted);
  EXPECT_EQ(MotionOutcomeOf(K::kInterrupted, std::nullopt), link::MotionOutcome::interrupted);
  EXPECT_EQ(MotionOutcomeOf(K::kFailed, std::nullopt), link::MotionOutcome::failed);
  EXPECT_EQ(MotionOutcomeOf(K::kInterventionRequired, std::nullopt), link::MotionOutcome::failed);
  EXPECT_EQ(MotionOutcomeOf(K::kStopped, P::kPreempted), link::MotionOutcome::preempted);
  EXPECT_EQ(MotionOutcomeOf(K::kStopped, P::kSupersededUnsent), link::MotionOutcome::superseded);
  // The cancel's Stop context of a Program motion (production_ports.py
  // 3538-3555): the submitted key's operation-Stop part.
  EXPECT_EQ(MotionCancelStopKey(SubmitKeyOf(40U)), "88000000000000070000000000000028");
}

// ---------------------------------------------------------------------------
// §5.8 run open (R4)

TEST_F(Bench, OpenRunAddsItsFrameSlotsBeforeItsAnswer) {
  // R4: RunFrameSlots(route_capacity) frame slots, added before open_run's answer is
  // queued; the facts publisher opened the run with its node count first.
  EXPECT_EQ(host.route_capacities, std::vector<std::uint32_t>{kRouteCapacity});
  const auto added = log.At("add_frame_slots " + std::to_string(engine_facts::RunFrameSlots(kRouteCapacity)));
  ASSERT_GE(added, 0);
  EXPECT_LT(added, log.At("frame 1"));
  const std::lock_guard lock(facts.mutex);
  EXPECT_EQ(facts.opened_runs, (std::vector<std::pair<std::uint64_t, std::uint32_t>>{{kRun, 4U}}));
}

// ---------------------------------------------------------------------------
// §5.1 Robot

TEST_F(Bench, PrepareUsesTheAddressedPredecessorAndPublishesOneLaterInvalidation) {
  Route(10U, Row::target_submit, Robot(), Submit(10U));
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U));
  const auto prepared = Expect(11U, Frame::kResult);
  const auto *ready = prepared.Result<link::PrepareResult>(link::L1Result::target_prepare);
  ASSERT_NE(ready, nullptr);
  EXPECT_EQ(ready->preparation_id(), 11U);
  EXPECT_EQ(ready->status(), link::PreparationStatus::ready);
  EXPECT_FALSE(ready->joined_path_ready());
  EXPECT_EQ(host.prepared_after.load(), 100U);
  Route(12U, Row::target_prepare, Robot(), Prepare(12U, 99U));
  const auto missing = Expect(12U, Frame::kResult);
  const auto *failed = missing.Result<link::PrepareResult>(link::L1Result::target_prepare);
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->status(), link::PreparationStatus::failed);
  EXPECT_NE(failed->error(), nullptr);

  const struct {
    std::uint64_t id;
    link::PreparationDiscardReason reason;
  } cases[]{
      // OD-670: a Scene change discards no preparation (no such host cause).
      {11U, link::PreparationDiscardReason::stopped},
      {13U, link::PreparationDiscardReason::executing_motion_failed},
  };
  for (const auto &[id, reason] : cases) {
    if (id != 11U) {
      host.preparation_invalidation.reset();
      Route(id, Row::target_prepare, Robot(), Prepare(id, 10U));
      Expect(id, Frame::kResult);
    }
    host.preparation_invalidation = reason;
    ASSERT_TRUE(WaitFor([&] { return elements_.Pump(); }));
    EXPECT_FALSE(elements_.Pump());
    const std::lock_guard lock(facts.mutex);
    EXPECT_EQ(facts.discarded_preparations.back(),
              (std::pair{id, reason}));
  }
  EXPECT_EQ(facts.discarded_preparations.size(), std::size(cases));
}

TEST_F(Bench, JoinedCollisionKeepsStandalonePreparationReady) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  host.joined_preparation.store(core::PreparedJoin::kCollision);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  const auto prepared = Expect(11U, Frame::kResult);
  const auto *ready = prepared.Result<link::PrepareResult>(link::L1Result::target_prepare);
  ASSERT_NE(ready, nullptr);
  EXPECT_EQ(ready->status(), link::PreparationStatus::ready);
  EXPECT_FALSE(ready->joined_path_ready());
  ASSERT_TRUE(ready->join_miss());
  EXPECT_EQ(*ready->join_miss(), link::P2BlendReasonCode::joined_path_in_collision);
  // Which bodies collide is in the check's own error.
  ASSERT_NE(ready->error(), nullptr);
  EXPECT_EQ(ready->error()->code()->string_view(), "validation_collision");
}

TEST_F(Bench, JoinedLimitFailureCarriesTheCheckAndKeepsStandalonePreparationReady) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  host.joined_preparation.store(core::PreparedJoin::kUnavailable);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  const auto prepared = Expect(11U, Frame::kResult);
  const auto *ready = prepared.Result<link::PrepareResult>(link::L1Result::target_prepare);
  ASSERT_NE(ready, nullptr);
  EXPECT_EQ(ready->status(), link::PreparationStatus::ready);
  EXPECT_FALSE(ready->joined_path_ready());
  ASSERT_TRUE(ready->join_miss());
  EXPECT_EQ(*ready->join_miss(), link::P2BlendReasonCode::joined_path_unavailable);
  ASSERT_TRUE(ready->join_failure());
  EXPECT_EQ(*ready->join_failure(), link::ErrorDetailsPlanningFailureJoinFailure::limit);
  EXPECT_EQ(ready->error(), nullptr);
}

TEST_F(Bench, ExplicitDiscardTakesOnlyTheNamedPreparation) {
  Route(11U, Row::target_prepare, Robot(), Prepare(11U));
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_discard_preparation, Robot(),
        [](Fbb &b) { return link::CreateDiscardPreparationMembers(b, 11U).Union(); });
  const auto discard = Expect(12U, Frame::kResult);
  EXPECT_EQ(discard.result_arm(), link::L1Result::target_discard_preparation);
  EXPECT_EQ(host.discarded_preparation.load(), 11U);
  host.preparation_invalidation = link::PreparationDiscardReason::executing_motion_failed;
  EXPECT_FALSE(elements_.Pump());
}

TEST_F(Bench, OutgoingBlendUsesOrdinaryStartWithoutAnIncomingPreparation) {
  Route(12U, Row::target_submit, Robot(), [](Fbb &b) {
    const auto submit = link::CreateSubmitCommand(b, Attribution(b), PreparedMotionIntent(b, 12U));
    return link::CreateSubmitMembers(b, submit, 0, flatbuffers::nullopt, 0.02).Union();
  });
  Expect(12U, Frame::kAccepted);
  EXPECT_FALSE(host.submitted_via_preparation.load());
  MotionEndRead end;
  end.state = OperationState(100U, core::OperationStateKind::kCompleted);
  host.ended[100U] = std::move(end);
  ASSERT_TRUE(WaitFor([&] { return elements_.Pump(); }));
  Expect(12U, Frame::kResult);
}

TEST_F(Bench, ACompletedMotionIsAnsweredOnceTheKernelRetiredIt) {
  Route(12U, Row::target_submit, Robot(), Submit(12U));
  Expect(12U, Frame::kAccepted);
  MotionEndRead end;
  end.state = OperationState(100U, core::OperationStateKind::kCompleted);
  end.resident = true;
  host.ended[100U] = end;
  // Completed, its robot not yet free: the next node must not start.
  EXPECT_FALSE(elements_.Pump());
  end.resident = false;
  host.ended[100U] = end;
  ASSERT_TRUE(WaitFor([&] { return elements_.Pump(); }));
  const auto response = Expect(12U, Frame::kResult);
  const auto *value = response.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::succeeded);
  EXPECT_EQ(value->resident(), false);
}

TEST_F(Bench, ACompletedMotionThatAStopHoldsIsAnsweredAtOnce) {
  Route(12U, Row::target_submit, Robot(), Submit(12U));
  Expect(12U, Frame::kAccepted);
  MotionEndRead end;
  end.state = OperationState(100U, core::OperationStateKind::kCompleted);
  end.state->stop_event_id = core::StopEventId(8U);
  end.resident = true;
  host.ended[100U] = std::move(end);
  ASSERT_TRUE(WaitFor([&] { return elements_.Pump(); }));
  Expect(12U, Frame::kResult);
}

TEST_F(Bench, SubmitCarriesThePreparationAndReportsActualUsage) {
  Route(11U, Row::target_prepare, Robot(), Prepare(11U));
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_submit, Robot(), SubmitPrepared(12U, 11U));
  Expect(12U, Frame::kAccepted);
  EXPECT_EQ(host.submitted_preparation.load(), 11U);
  MotionEndRead end;
  end.state = OperationState(100U, core::OperationStateKind::kCompleted);
  end.prepared_used = true;
  host.ended[100U] = std::move(end);
  ASSERT_TRUE(WaitFor([&] { return elements_.Pump(); }));
  const auto response = Expect(12U, Frame::kResult);
  const auto *value = response.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  ASSERT_TRUE(value->prepared_used());
  EXPECT_TRUE(*value->prepared_used());
}

TEST_F(Bench, BlendAdmissionDoesNotEnableProgressUntilAfterTheCommitResult) {
  host.joined_preparation.store(core::PreparedJoin::kReady);
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(WaitFor([&] { return log.At("blend ready 12") >= 0; }));
  EXPECT_EQ(log.At("bind operation 12"), -1);
  MotionEndRead end;
  end.state = OperationState(100U, core::OperationStateKind::kCompleted);
  host.ended[100U] = std::move(end);
  EXPECT_FALSE(elements_.Pump());
  EXPECT_EQ(log.At("bind operation 12"), -1);

  ASSERT_TRUE(host.arm_dispatch->TryAdmit());
  EXPECT_FALSE(elements_.Pump());
  host.arm_dispatch->ObserveBlendResponse(true);
  host.blend_disposition.store(core::BlendDisposition::kCommitted);
  ASSERT_TRUE(PumpUntilEnded());
  const auto committed = Expect(10U, Frame::kResult);
  const auto *a = committed.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(a, nullptr);
  ASSERT_TRUE(a->ended_by());
  EXPECT_EQ(*a->ended_by(), link::MotionEndedBy::commit);
  EXPECT_EQ(a->outcome(), link::MotionOutcome::succeeded);
  const auto order = log.Events();
  const auto a_result = std::find(order.rbegin(), order.rend(), "frame 10");
  const auto b_bind = std::find(order.rbegin(), order.rend(), "bind operation 12");
  ASSERT_NE(a_result, order.rend());
  ASSERT_NE(b_bind, order.rend());
  EXPECT_LT(b_bind, a_result);

  End(101U, core::OperationStateKind::kFailed);
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::failed);
}

// The gap's writes are made once the controller accepted B, in tree order and
// by the ends thread, not the one that brought the controller's answer. Their
// answers wait for A's result, which names them; B follows.
TEST_F(Bench, GapEffectsAreSentAtTheAcceptanceAndAnsweredAfterTheFirstMotionsResult) {
  ArmWithGap({{20U, "glue"}, {21U, "valve"}});
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());
  EXPECT_FALSE(elements_.Pump());
  EXPECT_TRUE(host.CallsOf(link::Command::set_io_output).empty());
  host.arm_dispatch->ObserveBlendResponse(true);
  EXPECT_FALSE(elements_.Pump());
  EXPECT_TRUE(host.CallsOf(link::Command::set_io_output).empty());
  host.blend_disposition.store(core::BlendDisposition::kCommitted);
  static_cast<void>(elements_.Pump());
  // Before A's end is even read.
  ASSERT_TRUE(Written(2U));
  EXPECT_EQ(log.At("frame 20"), -1);
  EXPECT_EQ(log.At("frame 21"), -1);

  End(100U, core::OperationStateKind::kCompleted);
  const auto committed = Expect(10U, Frame::kResult);
  const auto *a = committed.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(a, nullptr);
  ASSERT_TRUE(a->ended_by());
  EXPECT_EQ(*a->ended_by(), link::MotionEndedBy::commit);
  ASSERT_NE(a->sent(), nullptr);
  ASSERT_EQ(a->sent()->size(), 2U);
  EXPECT_EQ(a->sent()->Get(0)->request_id(), 20U);
  EXPECT_EQ(Str(a->sent()->Get(0)->node()->node_instance_id()), "glue");
  EXPECT_EQ(a->sent()->Get(0)->node()->node_attempt_id(), 4U);
  EXPECT_EQ(a->sent()->Get(1)->request_id(), 21U);
  EXPECT_EQ(Str(a->sent()->Get(1)->node()->node_instance_id()), "valve");
  EXPECT_NE(Expect(20U, Frame::kResult).Result<link::SetIoOutputReply>(link::L1Result::io_set_io_output), nullptr);
  EXPECT_NE(Expect(21U, Frame::kResult).Result<link::SetIoOutputReply>(link::L1Result::io_set_io_output), nullptr);
  EXPECT_LT(Last("frame 10"), Last("frame 20"));
  EXPECT_LT(Last("frame 20"), Last("frame 21"));
  EXPECT_LT(Last("frame 10"), log.At("bind operation 12"));
  EXPECT_EQ(host.CallsOf(link::Command::set_io_output).size(), 2U);

  End(101U, core::OperationStateKind::kCompleted);
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::succeeded);
}

// One effect the host cannot take refuses the arm before anything is sent;
// the effects before it hold no place.
TEST_F(Bench, AGapEffectTheHostCannotTakeRefusesTheArm) {
  ArmWithGap({{20U, "glue"}, {21U, "glue"}, {22U, "valve", "io9"}});
  EXPECT_EQ(Refused(12U), "engine_link_capacity_exceeded");
  EXPECT_EQ(host.arm_dispatch, nullptr);
  ExpectNoGapWrite();
}

TEST_F(Bench, ARejectedBlendSendsNoGapEffect) {
  ArmWithGap({{20U, "glue"}});
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());
  host.arm_dispatch->ObserveBlendResponse(false);
  host.blend_disposition.store(core::BlendDisposition::kRejected);
  ASSERT_TRUE(PumpUntilEnded());
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  End(100U, core::OperationStateKind::kCompleted);
  const auto exact = Expect(10U, Frame::kResult);
  const auto *a = exact.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(a, nullptr);
  ASSERT_TRUE(a->ended_by());
  EXPECT_EQ(*a->ended_by(), link::MotionEndedBy::target);
  EXPECT_EQ(a->sent(), nullptr);
  ExpectNoGapWrite();
}

TEST_F(Bench, ADisarmedBlendSendsNoGapEffect) {
  ArmWithGap({{20U, "glue"}});
  Expect(12U, Frame::kAccepted);
  EXPECT_EQ(host.arm_dispatch->Fence(core::ExecutionDispatchToken::FenceReason::kDisarmed),
            core::ExecutionDispatchToken::State::kFenced);
  ASSERT_TRUE(PumpUntilEnded());
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  ExpectNoGapWrite();
}

// A Stop that won before the controller's answer: the acceptance commits
// nothing.
TEST_F(Bench, AnAcceptanceAfterAStopSendsNoGapEffect) {
  using Decision = core::ExecutionDispatchToken::BlendDecision;
  ArmWithGap({{20U, "glue"}});
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());
  EXPECT_EQ(host.arm_dispatch->FenceBlendAcceptance(), Decision::kStopped);
  EXPECT_EQ(host.arm_dispatch->ObserveBlendResponse(true), Decision::kStopped);
  host.blend_disposition.store(core::BlendDisposition::kStopped);
  End(100U, core::OperationStateKind::kStopped);
  ExpectNoGapWrite();
}

// The write fails while B runs: its failed answer, one Stop of B, the late
// failure naming B, then B's result naming the write's node.
TEST_F(Bench, AFailedGapEffectStopsTheRunningMotionWhichNamesItsNode) {
  host.refusals[link::Command::set_io_output] = Error("io_device_write_failed");
  ArmWithGap({{20U, "glue"}});
  Expect(12U, Frame::kAccepted);
  CommitB();
  EXPECT_EQ(MotionOutcome(10U), link::MotionOutcome::succeeded);
  EXPECT_EQ(Refused(20U), "io_device_write_failed");
  ASSERT_TRUE(WaitFor([&] {
    static_cast<void>(elements_.Pump());
    return host.late_stops_asked == 1;
  }));
  const auto stops = host.CancelledMotions();
  ASSERT_EQ(stops.size(), 1U);
  EXPECT_EQ(stops.front().operation_id, 101U);
  EXPECT_EQ(stops.front().submit_key, SubmitKeyOf(12U));
  // The engine learns of it with B's end, not before.
  const std::string late = "late failure 20 io_device_write_failed stopped 12";
  EXPECT_EQ(log.At(late), -1);

  End(101U, core::OperationStateKind::kStopped);
  const auto stopped = Expect(12U, Frame::kResult);
  const auto *b = stopped.Result<link::SubmitResult>(link::L1Result::target_arm);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->outcome(), link::MotionOutcome::stopped_by_earlier_failure);
  ASSERT_NE(b->caused_by(), nullptr);
  EXPECT_EQ(Str(b->caused_by()->node_instance_id()), "glue");
  EXPECT_EQ(b->caused_by()->node_attempt_id(), 4U);
  EXPECT_LT(Last("frame 20"), log.At(late));
  EXPECT_LT(log.At(late), Last("frame 12"));
  EXPECT_EQ(host.CancelledMotions().size(), 1U);
}

// A Stop that covers B already wins: no second Stop, B's own result, then
// the late failure naming no motion.
TEST_F(Bench, ALateFailureUnderAnotherStopLeavesTheMotionsOwnResult) {
  host.refusals[link::Command::set_io_output] = Error("io_device_write_failed");
  host.motion_stopped = true;
  ArmWithGap({{20U, "glue"}});
  Expect(12U, Frame::kAccepted);
  CommitB();
  EXPECT_EQ(Refused(20U), "io_device_write_failed");
  ASSERT_TRUE(WaitFor([&] {
    static_cast<void>(elements_.Pump());
    return host.late_stops_asked == 1;
  }));
  EXPECT_TRUE(host.CancelledMotions().empty());
  End(101U, core::OperationStateKind::kStopped);
  const auto stopped = Expect(12U, Frame::kResult);
  const auto *b = stopped.Result<link::SubmitResult>(link::L1Result::target_arm);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->outcome(), link::MotionOutcome::interrupted);
  EXPECT_EQ(b->caused_by(), nullptr);
  EXPECT_LT(Last("frame 12"), log.At("late failure 20 io_device_write_failed stopped 0"));
}

TEST_F(Bench, ALateFailureWithNoMotionRunningNamesNone) {
  elements_.FailLate(LateFailure{kRun, 10U, 20U, std::nullopt, NodeKey{"glue", 4U}, Error("io_device_write_failed")});
  static_cast<void>(elements_.Pump());
  EXPECT_GE(log.At("late failure 20 io_device_write_failed stopped 0"), 0);
  EXPECT_EQ(host.late_stops_asked.load(), 0);
}

// The write belongs to the blend from A into B. B has ended when it fails:
// the robot's next motion did not come from that blend and is not stopped.
TEST_F(Bench, ALateFailureDoesNotStopAMotionOutsideItsBlendChain) {
  Gate device;
  host.write_gate = &device;
  host.refusals[link::Command::set_io_output] = Error("io_device_write_failed");
  ArmWithGap({{20U, "glue"}});
  Expect(12U, Frame::kAccepted);
  CommitB();
  EXPECT_EQ(MotionOutcome(10U), link::MotionOutcome::succeeded);
  End(101U, core::OperationStateKind::kCompleted);
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::succeeded);
  Route(13U, Row::target_submit, Robot(), Submit(13U), "c");
  Expect(13U, Frame::kAccepted);
  ASSERT_TRUE(PoolSettled(13U));

  device.Open();
  EXPECT_EQ(Refused(20U), "io_device_write_failed");
  const std::string late = "late failure 20 io_device_write_failed stopped 0";
  ASSERT_TRUE(WaitFor([&] {
    static_cast<void>(elements_.Pump());
    return log.At(late) >= 0;
  }));
  EXPECT_EQ(host.late_stops_asked.load(), 0);
  EXPECT_TRUE(host.CancelledMotions().empty());
}

// The arm took the write's place on the device's line: a Stop of the device
// after that prevents the write, even when the controller then accepts B.
TEST_F(Bench, AStopOfTheDeviceAfterTheArmPreventsTheGapWrite) {
  ArmWithGap({{20U, "glue"}});
  Expect(12U, Frame::kAccepted);
  host.StopDevices();
  CommitB();
  EXPECT_EQ(MotionOutcome(10U), link::MotionOutcome::succeeded);
  EXPECT_EQ(Refused(20U), "component_action_interrupted_by_stop");
  EXPECT_TRUE(host.CallsOf(link::Command::set_io_output).empty());
}

// A Stop of the device reaches the writes waiting on its line; the one
// already sent completes, and one that comes after the Stop is made.
TEST_F(Bench, AStopOfTheDevicePreventsItsWaitingWrites) {
  Gate device;
  host.write_gate = &device;
  Route(20U, Row::io_set_io_output, Io(), {}, "glue");
  ASSERT_TRUE(device.Entered());
  Route(21U, Row::io_set_io_output, Io(), {}, "valve");
  host.StopDevices();
  Route(22U, Row::io_set_io_output, Io(), {}, "valve");
  device.Open();
  Expect(20U, Frame::kResult);
  EXPECT_EQ(Refused(21U), "component_action_interrupted_by_stop");
  Expect(22U, Frame::kResult);
  EXPECT_EQ(host.CallsOf(link::Command::set_io_output).size(), 2U);
}

TEST_F(Bench, ASecondBlendMissNamesTheImmediatePredecessor) {
  host.joined_preparation.store(core::PreparedJoin::kReady);
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());
  EXPECT_FALSE(elements_.Pump());
  host.arm_dispatch->ObserveBlendResponse(true);
  host.blend_disposition.store(core::BlendDisposition::kCommitted);
  End(100U, core::OperationStateKind::kCompleted);
  EXPECT_EQ(MotionOutcome(10U), link::MotionOutcome::succeeded);

  host.blend_disposition.store(core::BlendDisposition::kWaiting);
  Route(13U, Row::target_prepare, Robot(), Prepare(13U, 12U), "c");
  Expect(13U, Frame::kResult);
  EXPECT_EQ(host.prepared_after.load(), 101U);
  Route(14U, Row::target_arm, Robot(), ArmPrepared(14U, 12U, 13U), "c");
  Expect(14U, Frame::kAccepted);
  host.blend_disposition.store(core::BlendDisposition::kRejected);
  ASSERT_TRUE(PumpUntilEnded());
  EXPECT_EQ(MotionOutcome(14U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  EXPECT_GE(log.At("blend exact node b"), 0);
  EXPECT_GE(log.At("blend reason controller_rejected"), 0);
  EXPECT_GE(log.At("blend miss node b"), 0);
  EXPECT_EQ(log.At("blend miss node a"), -1);
  EXPECT_EQ(log.At("blend miss node c"), -1);
  End(101U, core::OperationStateKind::kCompleted);
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::succeeded);
}

TEST_F(Bench, CancelWhileBResponseIsPendingStopsA) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());

  Route(13U, Row::target_cancel, Robot(), Cancel(12U), "b");
  EXPECT_EQ(CancelOutcome(13U), link::CancelOutcome::cancelling);
  ASSERT_TRUE(WaitFor([&] { return !host.CancelledMotions().empty(); }));
  const auto cancels = host.CancelledMotions();
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().operation_id, 100U);
  EXPECT_EQ(host.arm_dispatch->blend_decision(), core::ExecutionDispatchToken::BlendDecision::kStopped);
  EXPECT_EQ(log.At("bind operation 12"), -1);
}

TEST_F(Bench, CancelAfterBAcceptanceStopsBWithoutWaitingForAResultPublication) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());

  host.arm_dispatch->ObserveBlendResponse(true);
  Route(13U, Row::target_cancel, Robot(), Cancel(12U), "b");
  EXPECT_EQ(CancelOutcome(13U), link::CancelOutcome::cancelling);
  ASSERT_TRUE(WaitFor([&] { return !host.CancelledMotions().empty(); }));
  const auto cancels = host.CancelledMotions();
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().operation_id, 101U);
  EXPECT_EQ(log.At("bind operation 12"), -1);
}

void Bench::CheckExactStopAfterMiss(core::BlendDisposition disposition,
                                    const std::optional<core::ErrorReason> refusal) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  Expect(12U, Frame::kAccepted);
  if (disposition == core::BlendDisposition::kRejected) {
    ASSERT_TRUE(host.arm_dispatch->TryAdmit());
    host.arm_dispatch->ObserveBlendResponse(false);
  }
  // OD-652: the refusal that fenced B's token at its send.
  if (refusal) {
    EXPECT_EQ(host.arm_dispatch->Fence(*refusal), core::ExecutionDispatchToken::State::kFenced);
  }
  host.blend_disposition.store(disposition);
  ASSERT_TRUE(PumpUntilEnded());
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  const auto order = log.Events();
  const auto b_result = std::find(order.rbegin(), order.rend(), "frame 12");
  const auto miss = std::find(order.rbegin(), order.rend(), "blend miss 12");
  EXPECT_GE(log.At("blend miss node a"), 0);
  ASSERT_NE(b_result, order.rend());
  ASSERT_NE(miss, order.rend());
  EXPECT_LT(b_result, miss);
  EXPECT_EQ(log.At("bind operation 12"), -1);
  End(100U, core::OperationStateKind::kCompleted);
  const auto exact = Expect(10U, Frame::kResult);
  const auto *a = exact.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(a, nullptr);
  ASSERT_TRUE(a->ended_by());
  EXPECT_EQ(*a->ended_by(), link::MotionEndedBy::target);
}

// OD-651: a confirm item that misses when the port sends B (its value
// changed since the arm): B is not sent, the miss `value_changed_too_late`
// names the confirm item's node, then B is `not_started`; A completes
// exactly, with no evidence and no gap effect.
TEST_F(Bench, AConfirmMissAtBsSendNamesItsNodeThenBIsNotStarted) {
  core::FakeClock clock;
  host.confirm_signals = ConfirmSignals(clock);
  ASSERT_TRUE(host.confirm_signals);
  ASSERT_TRUE(PublishDi1(*host.confirm_signals, clock, 1U, true));
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmConfirmed(12U, 10U, 11U, "gate"), "b");
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch);
  ASSERT_NE(host.arm_dispatch->motion_effects(), nullptr);
  ASSERT_TRUE(PublishDi1(*host.confirm_signals, clock, 2U, false));
  // The port's read at B's send, and its fence.
  EXPECT_FALSE(host.arm_dispatch->motion_effects()->ConfirmAtSend());
  EXPECT_EQ(host.arm_dispatch->Fence(core::ExecutionDispatchToken::FenceReason::kValueChanged),
            core::ExecutionDispatchToken::State::kFenced);
  host.blend_disposition.store(core::BlendDisposition::kValueChanged);
  ASSERT_TRUE(PumpUntilEnded());
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  EXPECT_GE(log.At("blend miss node gate"), 0);
  EXPECT_GE(log.At("blend exact node gate"), 0);
  EXPECT_GE(log.At("blend reason value_changed_too_late"), 0);
  const auto order = log.Events();
  const auto b_result = std::find(order.rbegin(), order.rend(), "frame 12");
  const auto miss = std::find(order.rbegin(), order.rend(), "blend miss 12");
  ASSERT_NE(b_result, order.rend());
  ASSERT_NE(miss, order.rend());
  EXPECT_LT(b_result, miss);
  EXPECT_EQ(log.At("bind operation 12"), -1);
  End(100U, core::OperationStateKind::kCompleted);
  const auto exact = Expect(10U, Frame::kResult);
  const auto *a = exact.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(a, nullptr);
  ASSERT_TRUE(a->ended_by());
  EXPECT_EQ(*a->ended_by(), link::MotionEndedBy::target);
  EXPECT_EQ(a->confirmed(), nullptr);
}

// --- Output triggers ------------------------------------------------------
// The host's own object between the engine's request and the Kernel. The tests
// play the Kernel: they measure the path and say when a point is reached.

core::ExecutionTriggerPath HalfMetreInOneSecond() { return {{0.0, 0.5, 1.0}, {0.0, 0.1, 0.5}, std::nullopt}; }

MotionTriggerRow RowAt(const bool from_end, const bool is_distance, const double value) {
  MotionTriggerRow row;
  row.point = {from_end, is_distance, value};
  return row;
}

core::ExecutionTriggerSchedule Resolve(std::vector<MotionTriggerRow> rows, core::ExecutionTriggerPath path,
                                       const MotionTriggers::Travelled travelled = {}) {
  MotionTriggers triggers({}, std::move(rows), travelled);
  return triggers.ResolveTriggers(std::move(path));
}

TEST(MotionTriggersResolve, PointsBecomePathTimeOfTheirOwnMotion) {
  auto alternative = RowAt(false, true, 0.1);
  alternative.if_not_blended_in = MotionTriggerPoint{false, true, 0.0};
  auto fired = RowAt(false, true, 0.2);
  fired.fired_before = true;
  const auto schedule =
      Resolve({RowAt(true, true, 0.1), RowAt(false, true, 0.05), RowAt(true, false, 0.4), alternative, fired,
               RowAt(false, true, 0.9)},
              HalfMetreInOneSecond());
  using Used = core::ExecutionTriggerPointUsed;
  ASSERT_EQ(schedule.count, 5U);
  const auto expect = [&](const std::size_t at, const unsigned index, const Used used, const double path_s) {
    EXPECT_EQ(schedule.points[at].index, index);
    EXPECT_EQ(schedule.points[at].used, used);
    EXPECT_NEAR(schedule.points[at].path_s, path_s, 1e-9);
  };
  expect(0U, 3U, Used::kIfNotBlendedIn, 0.0);  // its other point is for a motion blended into
  expect(1U, 5U, Used::kAtStart, 0.0);         // not on this path
  expect(2U, 1U, Used::kPoint, 0.25);
  expect(3U, 2U, Used::kPoint, 0.6);
  expect(4U, 0U, Used::kPoint, 0.875);
}

TEST(MotionTriggersResolve, APositiveDistanceOnAStationaryTcpFiresAtStart) {
  const auto schedule = Resolve({RowAt(false, true, 0.00005)}, {{0.0, 1.0}, {0.0, 0.0}, std::nullopt});
  ASSERT_EQ(schedule.count, 1U);
  EXPECT_EQ(schedule.points[0].used, core::ExecutionTriggerPointUsed::kAtStart);
  EXPECT_DOUBLE_EQ(schedule.points[0].path_s, 0.0);
}

TEST(MotionTriggersResolve, AResumedMotionCountsWhatWasTravelled) {
  const auto schedule = Resolve({RowAt(false, true, 0.3), RowAt(false, true, 0.1), RowAt(true, true, 0.0)},
                                HalfMetreInOneSecond(), {0.2, 0.7});
  using Used = core::ExecutionTriggerPointUsed;
  ASSERT_EQ(schedule.count, 3U);
  EXPECT_EQ(schedule.points[0].index, 1U);
  EXPECT_EQ(schedule.points[0].used, Used::kAtStart);
  EXPECT_EQ(schedule.points[1].index, 0U);
  EXPECT_NEAR(schedule.points[1].path_s, 0.5, 1e-9);
  EXPECT_EQ(schedule.points[2].index, 2U);
  EXPECT_NEAR(schedule.points[2].path_s, 1.0, 1e-9);
}

TEST(MotionTriggersResolve, AJoinedPathCutsOffWhatLiesBeforeItsRejoin) {
  // The motion's own path starts at 2 s of the joined one, which meets it at 2.5 s.
  core::ExecutionTriggerPath path{{2.0, 2.5, 3.0}, {0.0, 0.1, 0.5}, 2.5};
  auto main = RowAt(false, true, 0.3);
  main.if_not_blended_in = MotionTriggerPoint{false, true, 0.0};
  auto leaving = RowAt(true, true, 0.0);
  leaving.if_blending_out = MotionTriggerPoint{true, true, 0.2};
  auto too_early = RowAt(true, true, 0.0);
  too_early.if_blending_out = MotionTriggerPoint{true, true, 0.45};
  const auto schedule = Resolve({RowAt(false, true, 0.05), main, leaving, too_early}, path);
  using Used = core::ExecutionTriggerPointUsed;
  ASSERT_EQ(schedule.count, 4U);
  EXPECT_DOUBLE_EQ(schedule.start_s, 2.5);
  EXPECT_EQ(schedule.points[0].index, 0U);
  EXPECT_EQ(schedule.points[0].used, Used::kAtCommit);
  EXPECT_EQ(schedule.points[1].index, 1U);
  EXPECT_EQ(schedule.points[1].used, Used::kPoint);
  EXPECT_NEAR(schedule.points[1].path_s, 2.75, 1e-9);
  EXPECT_EQ(schedule.points[2].index, 2U);
  ASSERT_TRUE(schedule.points[2].blend_out_path_s);
  EXPECT_NEAR(*schedule.points[2].blend_out_path_s, 2.75, 1e-9);
  EXPECT_EQ(schedule.points[3].index, 3U);
  EXPECT_FALSE(schedule.points[3].blend_out_path_s);
}

TEST_F(Bench, TriggersAreWrittenOnceAndListedWithTheMotionsResult) {
  Route(10U, Row::target_submit, Robot(), SubmitTriggered(10U, {{"glue"}, {"air", link::MotionTriggerPointFrom::end}}),
        "a");
  Expect(10U, Frame::kAccepted);
  ASSERT_TRUE(host.submitted_effects);
  ASSERT_TRUE(host.submitted_effects->HasTriggers());
  const auto schedule = host.submitted_effects->ResolveTriggers(HalfMetreInOneSecond());
  ASSERT_EQ(schedule.count, 2U);
  EXPECT_DOUBLE_EQ(schedule.points[0].lag_s, 0.02);
  EXPECT_TRUE(host.Valves().empty());

  host.submitted_effects->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kPoint, 700, false});
  ASSERT_TRUE(PumpUntil([&] { return host.Valves().size() == 1U && log.At("fired 10/0") >= 0; }));
  EXPECT_EQ(host.Valves().front(), "cell_io/glue=1");
  // The last one just before the end: written, and told before the result.
  host.submitted_effects->OnTriggerDue({1U, core::ExecutionTriggerPointUsed::kPoint, 900, true});
  host.submitted_effects->OnMotionEnded(1.0);
  End(100U, core::OperationStateKind::kCompleted);
  const auto frame = Expect(10U, Frame::kResult);
  const auto *value = frame.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::succeeded);
  EXPECT_EQ(value->travelled(), nullptr);
  ASSERT_NE(value->triggers(), nullptr);
  ASSERT_EQ(value->triggers()->size(), 2U);
  const auto *last = value->triggers()->Get(1U);
  EXPECT_EQ(last->index(), 1U);
  EXPECT_TRUE(last->fired());
  ASSERT_TRUE(last->fired_at_ns());
  EXPECT_EQ(*last->fired_at_ns(), 900U);
  ASSERT_TRUE(last->fired_at_start_by_lag());
  EXPECT_TRUE(*last->fired_at_start_by_lag());
  EXPECT_LT(log.At("fired 10/1"), Last("frame 10"));
  // Each answer is told once: in the list, or as a fact after the result.
  ASSERT_TRUE(PumpUntil([&] { return host.Valves().size() == 2U; }));
  for (const std::uint32_t index : {0U, 1U})
    if (!value->triggers()->Get(index)->outcome()) {
      EXPECT_TRUE(PumpUntil([&] { return log.At("answered 10/" + std::to_string(index) + " succeeded") >= 0; }));
    }
}

TEST_F(Bench, TwoTriggersOnOneOutputKeepTheirFiringOrderAcrossOnePump) {
  using From = link::MotionTriggerPointFrom;
  Route(10U, Row::target_submit, Robot(),
        SubmitTriggered(10U, {{"glue", From::start, 0.101, false, 0.0, false}, {"glue", From::start, 0.100}}), "a");
  Expect(10U, Frame::kAccepted);
  const auto kernel = host.submitted_effects;
  ASSERT_TRUE(kernel);
  const auto schedule = kernel->ResolveTriggers(HalfMetreInOneSecond());
  ASSERT_EQ(schedule.count, 2U);
  ASSERT_EQ(schedule.points[0].index, 1U);
  ASSERT_EQ(schedule.points[1].index, 0U);
  // The participant crossed both points in one sample. Their timestamps tie.
  for (std::size_t row = 0U; row < schedule.count; ++row) {
    const auto &point = schedule.points[row];
    kernel->OnTriggerDue({point.index, point.used, 700, false});
  }
  ASSERT_TRUE(PumpUntil([&] { return host.Valves().size() == 2U; }));
  EXPECT_EQ(host.Valves(), (std::vector<std::string>{"cell_io/glue=1", "cell_io/glue=0"}));
  ASSERT_GE(log.At("fired 10/1"), 0);
  EXPECT_LT(log.At("fired 10/1"), log.At("fired 10/0"));
  kernel->OnMotionEnded(1.0);
  End(100U, core::OperationStateKind::kCompleted);
  EXPECT_EQ(MotionOutcome(10U), link::MotionOutcome::succeeded);
  EXPECT_EQ(host.Valves().size(), 2U);
}

TEST_F(Bench, ADeviceStopAfterTheTriggerFiredButBeforePumpPreventsItsWrite) {
  Route(10U, Row::target_submit, Robot(), SubmitTriggered(10U, {{"glue"}}), "a");
  Expect(10U, Frame::kAccepted);
  const auto kernel = host.submitted_effects;
  ASSERT_TRUE(kernel);
  static_cast<void>(kernel->ResolveTriggers(HalfMetreInOneSecond()));
  kernel->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kPoint, 700, false});
  host.StopDevices();
  host.motion_stopped = true;
  ASSERT_TRUE(PumpUntil([&] { return host.late_stops_asked == 1; }));
  EXPECT_TRUE(host.Valves().empty());
  EXPECT_TRUE(host.CancelledMotions().empty());
  kernel->OnMotionEnded(0.75);
  End(100U, core::OperationStateKind::kStopped);
  const auto frame = Expect(10U, Frame::kResult);
  const auto *value = frame.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::interrupted);
  ASSERT_NE(value->triggers(), nullptr);
  ASSERT_EQ(value->triggers()->size(), 1U);
  const auto *entry = value->triggers()->Get(0U);
  EXPECT_TRUE(entry->fired());
  ASSERT_TRUE(entry->outcome());
  EXPECT_EQ(*entry->outcome(), link::TriggerOutcome::failed);
  ASSERT_NE(entry->error(), nullptr);
  ASSERT_NE(entry->error()->cause(), nullptr);
  EXPECT_EQ(entry->error()->cause()->reason(), link::ErrorReason::stop_before_output_sent);
  const std::string late = "late failure 10 motion_trigger_write_failed stopped 0";
  ASSERT_TRUE(PumpUntil([&] { return log.At(late) >= 0; }));
  EXPECT_LT(Last("frame 10"), log.At(late));
}

TEST_F(Bench, AStoppedMotionTellsWhatFiredAndHowFarItWent) {
  Route(10U, Row::target_submit, Robot(), SubmitTriggered(10U, {{"glue"}, {"air", link::MotionTriggerPointFrom::end}}),
        "a");
  Expect(10U, Frame::kAccepted);
  auto kernel = host.submitted_effects;
  static_cast<void>(kernel->ResolveTriggers(HalfMetreInOneSecond()));
  kernel->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kPoint, 700, false});
  kernel->OnMotionEnded(0.75);
  End(100U, core::OperationStateKind::kStopped);
  const auto frame = Expect(10U, Frame::kResult);
  const auto *value = frame.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::interrupted);
  ASSERT_NE(value->triggers(), nullptr);
  EXPECT_TRUE(value->triggers()->Get(0U)->fired());
  EXPECT_FALSE(value->triggers()->Get(1U)->fired());
  ASSERT_NE(value->travelled(), nullptr);
  EXPECT_NEAR(value->travelled()->distance_m(), 0.3, 1e-9);
  EXPECT_NEAR(value->travelled()->time_s(), 0.75, 1e-9);

  // Resume: the fired one is not sent again, the rest starts from here.
  Route(11U, Row::target_submit, Robot(),
        SubmitTriggered(11U, {{"glue", link::MotionTriggerPointFrom::start, 0.0, true, 0.3},
                              {"air", link::MotionTriggerPointFrom::end, 0.0, false, 0.3}}),
        "a");
  Expect(11U, Frame::kAccepted);
  const auto again = host.submitted_effects->ResolveTriggers(HalfMetreInOneSecond());
  ASSERT_EQ(again.count, 1U);
  EXPECT_EQ(again.points[0].index, 1U);
  ASSERT_TRUE(PumpUntil([&] { return host.Valves().size() == 1U; }));
}

TEST_F(Bench, AWriteThatFailsAfterTheMotionEndedIsToldAfterItsResult) {
  Gate gate;
  host.valve_gate = &gate;
  host.valve_refusal = core::MakeError("cell_latched");
  Route(10U, Row::target_submit, Robot(), SubmitTriggered(10U, {{"glue"}}), "a");
  Expect(10U, Frame::kAccepted);
  static_cast<void>(host.submitted_effects->ResolveTriggers(HalfMetreInOneSecond()));
  host.submitted_effects->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kPoint, 700, false});
  host.submitted_effects->OnMotionEnded(1.0);
  End(100U, core::OperationStateKind::kCompleted);
  const auto frame = Expect(10U, Frame::kResult);
  const auto *value = frame.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  ASSERT_NE(value->triggers(), nullptr);
  EXPECT_TRUE(value->triggers()->Get(0U)->fired());
  EXPECT_FALSE(value->triggers()->Get(0U)->outcome());
  gate.Open();
  ASSERT_TRUE(PumpUntil([&] { return log.At("answered 10/0 failed motion_trigger_write_failed") >= 0; }));
  EXPECT_LT(Last("frame 10"), log.At("answered 10/0 failed motion_trigger_write_failed"));
  const std::string late = "late failure 10 motion_trigger_write_failed stopped 0";
  ASSERT_TRUE(PumpUntil([&] { return log.At(late) >= 0; }));
  EXPECT_LT(log.At("answered 10/0 failed motion_trigger_write_failed"), log.At(late));
}

// Its own motion is the one running: stopped once, and its result names its
// own node after the late failure.
TEST_F(Bench, ATriggerThatFailsWhileItsMotionRunsStopsThatMotion) {
  Gate admission;
  host.submit_gate = &admission;
  host.valve_refusal = core::MakeError("cell_latched");
  Route(10U, Row::target_submit, Robot(), SubmitTriggered(10U, {{"glue"}, {"air", link::MotionTriggerPointFrom::end}}),
        "a");
  ASSERT_TRUE(admission.Entered());
  // The start point is already due when the pool worker returns from Submit.
  static_cast<void>(host.submitted_effects->ResolveTriggers(HalfMetreInOneSecond()));
  host.submitted_effects->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kPoint, 700, false});
  static_cast<void>(elements_.Pump());
  EXPECT_TRUE(host.Valves().empty());
  admission.Open();
  Expect(10U, Frame::kAccepted);
  ASSERT_TRUE(PumpUntil([&] { return host.late_stops_asked == 1; }));
  const std::string answer = "answered 10/0 failed motion_trigger_write_failed";
  ASSERT_GE(log.At(answer), 0);
  EXPECT_LT(log.At("frame 10"), log.At("fired 10/0"));
  EXPECT_LT(log.At("fired 10/0"), log.At(answer));
  const auto stops = host.CancelledMotions();
  ASSERT_EQ(stops.size(), 1U);
  EXPECT_EQ(stops.front().operation_id, 100U);
  const std::string late = "late failure 10 motion_trigger_write_failed stopped 10";
  EXPECT_EQ(log.At(late), -1);

  host.submitted_effects->OnMotionEnded(0.75);
  End(100U, core::OperationStateKind::kStopped);
  const auto frame = Expect(10U, Frame::kResult);
  const auto *value = frame.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::stopped_by_earlier_failure);
  ASSERT_NE(value->caused_by(), nullptr);
  EXPECT_EQ(Str(value->caused_by()->node_instance_id()), "a");
  ASSERT_NE(value->triggers(), nullptr);
  ASSERT_TRUE(value->triggers()->Get(0U)->outcome());
  EXPECT_EQ(*value->triggers()->Get(0U)->outcome(), link::TriggerOutcome::failed);
  EXPECT_FALSE(value->triggers()->Get(1U)->fired());
  ASSERT_NE(value->travelled(), nullptr);
  EXPECT_NEAR(value->travelled()->distance_m(), 0.3, 1e-9);
  EXPECT_GE(log.At(late), 0);
  EXPECT_LT(log.At(answer), log.At(late));
  EXPECT_LT(log.At(late), Last("frame 10"));
  static_cast<void>(elements_.Pump());
  EXPECT_EQ(log.At(answer), Last(answer));
  EXPECT_EQ(host.CancelledMotions().size(), 1U);
  EXPECT_EQ(host.Valves().size(), 1U);
}

// The robot's next motion was started for itself, not blended into: it is not
// stopped for the write of a motion that had ended before.
TEST_F(Bench, ALateFailureStopsNoMotionOutsideItsOwnBlends) {
  Gate gate;
  host.valve_gate = &gate;
  host.valve_refusal = core::MakeError("cell_latched");
  Route(10U, Row::target_submit, Robot(), SubmitTriggered(10U, {{"glue"}}), "a");
  Expect(10U, Frame::kAccepted);
  static_cast<void>(host.submitted_effects->ResolveTriggers(HalfMetreInOneSecond()));
  host.submitted_effects->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kPoint, 700, false});
  host.submitted_effects->OnMotionEnded(1.0);
  End(100U, core::OperationStateKind::kCompleted);
  Expect(10U, Frame::kResult);
  Route(11U, Row::target_submit, Robot(), Submit(11U), "b");
  Expect(11U, Frame::kAccepted);
  gate.Open();
  ASSERT_TRUE(PumpUntil([&] { return log.At("late failure 10 motion_trigger_write_failed stopped 0") >= 0; }));
  EXPECT_EQ(host.late_stops_asked.load(), 0);
  EXPECT_TRUE(host.CancelledMotions().empty());
}

TEST_F(Bench, AnAcceptedBlendWritesTheFirstMotionsLastTriggersBeforeTheNextOnes) {
  host.joined_preparation.store(core::PreparedJoin::kReady);
  Route(10U, Row::target_submit, Robot(), SubmitTriggered(10U, {{"glue", link::MotionTriggerPointFrom::end}}), "a");
  Expect(10U, Frame::kAccepted);
  const auto first = host.submitted_effects;
  static_cast<void>(first->ResolveTriggers(HalfMetreInOneSecond()));
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(),
        ArmTriggered(12U, 10U, 11U, {{"air"}, {"light", link::MotionTriggerPointFrom::end}}), "b");
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch);
  const auto next = host.arm_dispatch->motion_effects();
  ASSERT_TRUE(next);
  static_cast<void>(next->ResolveTriggers({{0.8, 1.3, 1.8}, {0.0, 0.1, 0.5}, 1.3}));
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());
  EXPECT_TRUE(host.Valves().empty());

  host.arm_dispatch->ObserveBlendResponse(true);
  static_cast<void>(elements_.Pump());
  EXPECT_TRUE(host.Valves().empty());
  // The Kernel applies the blend and marks what it cut off; then the blend
  // shows as committed.
  first->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kAtCommit, 700, false});
  first->OnMotionEnded(0.8);
  next->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kAtCommit, 700, false});
  host.blend_disposition.store(core::BlendDisposition::kCommitted);
  ASSERT_TRUE(PumpUntil([&] { return host.Valves().size() == 1U; }));
  EXPECT_EQ(host.Valves().front(), "cell_io/glue=1");
  End(100U, core::OperationStateKind::kCompleted);
  const auto frame = Expect(10U, Frame::kResult);
  const auto *value = frame.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  ASSERT_NE(value->triggers(), nullptr);
  ASSERT_TRUE(value->triggers()->Get(0U)->point_used());
  EXPECT_EQ(*value->triggers()->Get(0U)->point_used(), link::TriggerPointUsed::at_commit);
  EXPECT_EQ(value->travelled(), nullptr);
  ASSERT_TRUE(PumpUntil([&] { return log.At("fired 12/0") >= 0; }));
  EXPECT_LT(log.At("fired 10/0"), Last("frame 10"));
  EXPECT_LT(Last("frame 10"), log.At("fired 12/0"));
  ASSERT_TRUE(PumpUntil([&] { return host.Valves().size() == 2U; }));
  static_cast<void>(elements_.Pump());
  EXPECT_EQ(host.Valves(), (std::vector<std::string>{"cell_io/glue=1", "cell_io/air=1"}));  // each once
}

TEST_F(Bench, ARejectedBlendWritesNoneOfTheNextMotionsTriggers) {
  host.joined_preparation.store(core::PreparedJoin::kReady);
  Route(10U, Row::target_submit, Robot(), SubmitTriggered(10U, {{"glue", link::MotionTriggerPointFrom::end}}), "a");
  Expect(10U, Frame::kAccepted);
  const auto first = host.submitted_effects;
  static_cast<void>(first->ResolveTriggers(HalfMetreInOneSecond()));
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmTriggered(12U, 10U, 11U, {{"air"}}), "b");
  Expect(12U, Frame::kAccepted);
  static_cast<void>(host.arm_dispatch->motion_effects()->ResolveTriggers({{0.8, 1.3, 1.8}, {0.0, 0.1, 0.5}, 1.3}));
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());
  host.arm_dispatch->ObserveBlendResponse(false);
  host.blend_disposition.store(core::BlendDisposition::kRejected);
  ASSERT_TRUE(PumpUntilEnded());
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  // The first motion goes on to its own end, where its trigger is due.
  first->OnTriggerDue({0U, core::ExecutionTriggerPointUsed::kPoint, 900, false});
  first->OnMotionEnded(1.0);
  End(100U, core::OperationStateKind::kCompleted);
  Expect(10U, Frame::kResult);
  ASSERT_TRUE(PumpUntil([&] { return host.Valves().size() == 1U; }));
  EXPECT_EQ(host.Valves().front(), "cell_io/glue=1");
}

TEST_F(Bench, ATriggerOnAnUnknownOutputRefusesTheStart) {
  Route(10U, Row::target_submit, Robot(), [](Fbb &b) {
    const auto submit = link::CreateSubmitCommand(b, Attribution(b), PreparedMotionIntent(b, 10U));
    const auto signal = link::CreateSignalReference(b, b.CreateString("elsewhere"), b.CreateString("glue"));
    const auto point = link::CreateMotionTriggerPoint(b, link::MotionTriggerPointFrom::start, 0.0);
    const auto trigger = link::CreateMotionTrigger(b, signal, true, point);
    const auto row = link::CreateTriggerRequest(b, trigger, false, link::CreateTriggerTravelled(b, 0.0, 0.0));
    const auto rows = b.CreateVector(std::vector{row});
    return link::CreateSubmitMembers(b, submit, 0, flatbuffers::nullopt, flatbuffers::nullopt, rows).Union();
  }, "a");
  EXPECT_EQ(Refused(10U), "io_signal_unknown");
  EXPECT_FALSE(host.submitted_effects);
}

// OD-651: on A's commit, its result carries what each confirm item read
// when B was sent (node, result, receipt time); a change after the send
// undoes nothing.
TEST_F(Bench, ACommittedBlendCarriesWhatEachConfirmItemReadAtBsSend) {
  core::FakeClock clock;
  host.confirm_signals = ConfirmSignals(clock);
  ASSERT_TRUE(host.confirm_signals);
  clock.advance(5);
  ASSERT_TRUE(PublishDi1(*host.confirm_signals, clock, 1U, true));
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmConfirmed(12U, 10U, 11U, "gate"), "b");
  Expect(12U, Frame::kAccepted);
  ASSERT_TRUE(host.arm_dispatch);
  ASSERT_TRUE(host.arm_dispatch->motion_effects()->ConfirmAtSend());
  ASSERT_TRUE(host.arm_dispatch->TryAdmit());
  ASSERT_TRUE(PublishDi1(*host.confirm_signals, clock, 2U, false));  // after the send
  host.arm_dispatch->ObserveBlendResponse(true);
  host.blend_disposition.store(core::BlendDisposition::kCommitted);
  End(100U, core::OperationStateKind::kCompleted);
  const auto committed = Expect(10U, Frame::kResult);
  const auto *a = committed.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(a, nullptr);
  ASSERT_TRUE(a->ended_by());
  EXPECT_EQ(*a->ended_by(), link::MotionEndedBy::commit);
  ASSERT_NE(a->confirmed(), nullptr);
  ASSERT_EQ(a->confirmed()->size(), 1U);
  const auto *evidence = a->confirmed()->Get(0);
  EXPECT_EQ(evidence->node()->node_instance_id()->str(), "gate");
  EXPECT_EQ(evidence->node()->node_attempt_id(), 4U);
  ASSERT_TRUE(evidence->result().has_value());
  EXPECT_TRUE(*evidence->result());
  EXPECT_EQ(evidence->sample_at_ns(), 5U);
}

// OD-651: an arm whose confirm item the host cannot read (no I/O layer
// bound here) is refused; nothing is armed.
TEST_F(Bench, AnArmWhoseConfirmItemCannotBeBoundIsRefused) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmConfirmed(12U, 10U, 11U, "gate"), "b");
  Expect(12U, Frame::kRefusal);
  EXPECT_FALSE(host.arm_dispatch);
}

// OD-652: a refusal at B's send names its check's class, never a generic
// `not_prepared_in_time`.
TEST_F(Bench, ASendRefusalReportsItsTypedClass) {
  CheckExactStopAfterMiss(core::BlendDisposition::kMissed,
                          core::ErrorReason::motion_replacement_monitor_context_changed);
  EXPECT_GE(log.At("blend reason collision_monitoring_changed_before_send"), 0);
  EXPECT_EQ(log.At("blend reason not_prepared_in_time"), -1);
  // The original refusal travels beside its class.
  EXPECT_GE(log.At("blend error reason motion_replacement_monitor_context_changed"), 0);
}

TEST_F(Bench, AnUntypedSendFenceIsASendRefusalNotATimingMiss) {
  CheckExactStopAfterMiss(core::BlendDisposition::kMissed);
  EXPECT_GE(log.At("blend reason send_refused"), 0);
  EXPECT_EQ(log.At("blend reason not_prepared_in_time"), -1);
  EXPECT_GE(log.At("blend error reason none"), 0);
}

// OD-652: a refusal whose check does not prove a class is a neutral
// `send_refused`, with the refusal itself beside it.
TEST_F(Bench, AnAmbiguousSendRefusalIsNeutralWithItsReason) {
  CheckExactStopAfterMiss(core::BlendDisposition::kMissed,
                          core::ErrorReason::motion_replacement_delivery_lead_expired);
  EXPECT_GE(log.At("blend reason send_refused"), 0);
  EXPECT_EQ(log.At("blend reason send_window_missed"), -1);
  EXPECT_GE(log.At("blend error reason motion_replacement_delivery_lead_expired"), 0);
}

TEST(BlendSendRefusal, EachSendCheckMapsToItsClass) {
  using Code = link::P2BlendReasonCode;
  using Reason = core::ErrorReason;
  const std::vector<std::pair<std::optional<Reason>, Code>> cases{
      {std::nullopt, Code::send_refused},
      {Reason::motion_replacement_preparation_budget_expired, Code::not_prepared_in_time},
      {Reason::motion_replacement_not_ready, Code::joined_path_unavailable},
      // OD-670: a Scene change no longer refuses a blend at send.
      {Reason::motion_replacement_projection_mismatch, Code::send_refused},
      {Reason::motion_replacement_monitor_context_changed, Code::collision_monitoring_changed_before_send},
      {Reason::motion_replacement_runtime_protection_stale, Code::collision_monitoring_changed_before_send},
      {Reason::motion_replacement_source_hazard_authority, Code::collision_monitoring_changed_before_send},
      // Several causes behind one reason: neutral (SX-3598).
      {Reason::motion_replacement_scale_authority_stale, Code::send_refused},
      {Reason::motion_replacement_delivery_lead_expired, Code::send_refused},
      {Reason::motion_replacement_scale_or_source_unqualified, Code::send_refused},
      {Reason::motion_replacement_scale_unqualified, Code::speed_changed_before_commit},
      {Reason::motion_replacement_join_origin_expired, Code::send_window_missed},
      {Reason::motion_replacement_source_sample_invalid, Code::controller_state_unconfirmed},
      {Reason::motion_replacement_source_changed, Code::motion_changed_before_send},
      {Reason::goal_reservation_fenced, Code::motion_changed_before_send},
      {Reason::confirm_value_changed, Code::value_changed_too_late},
      {Reason::motion_replacement_goal_moved, Code::goal_moved_before_send},
      {Reason::motion_replacement_send_threw, Code::send_refused},
  };
  for (const auto &[refusal, code] : cases)
    EXPECT_EQ(BlendSendRefusalReason(refusal), code)
        << (refusal ? link::EnumNameErrorReason(*refusal) : "none");
}

TEST_F(Bench, ControllerRejectionKeepsAOnTargetAndDoesNotReportALatePlan) {
  CheckExactStopAfterMiss(core::BlendDisposition::kRejected);
  EXPECT_GE(log.At("blend reason controller_rejected"), 0);
  // A later invalidation still discards B's standalone preparation.
  host.preparation_invalidation = link::PreparationDiscardReason::executing_motion_failed;
  ASSERT_TRUE(WaitFor([&] { return elements_.Pump(); }));
  const std::lock_guard lock(facts.mutex);
  ASSERT_EQ(facts.discarded_preparations.size(), 1U);
  EXPECT_EQ(facts.discarded_preparations.front().first, 11U);
}

TEST_F(Bench, APreSendStopReportsATerminalBeforeBNotStartedWithoutAMiss) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  Expect(12U, Frame::kAccepted);
  host.blend_disposition.store(core::BlendDisposition::kStopped);
  EXPECT_FALSE(elements_.Pump());
  EXPECT_EQ(log.At("blend miss 12"), -1);
  End(100U, core::OperationStateKind::kStopped);
  EXPECT_EQ(MotionOutcome(10U), link::MotionOutcome::interrupted);
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  const auto order = log.Events();
  const auto a_result = std::find(order.rbegin(), order.rend(), "frame 10");
  const auto b_result = std::find(order.rbegin(), order.rend(), "frame 12");
  ASSERT_NE(a_result, order.rend());
  ASSERT_NE(b_result, order.rend());
  EXPECT_LT(b_result, a_result);
  EXPECT_EQ(log.At("bind operation 12"), -1);
  EXPECT_EQ(log.At("blend miss 12"), -1);
}

TEST_F(Bench, ExplicitPreSendDisarmDoesNotReportABlendMiss) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  Expect(12U, Frame::kAccepted);
  Route(13U, Row::target_disarm, Robot(),
        [](Fbb &b) { return link::CreateDisarmMembers(b, 12U).Union(); }, "b");
  Expect(13U, Frame::kResult);
  ASSERT_TRUE(PumpUntilEnded());
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  EXPECT_EQ(log.At("blend miss 12"), -1);
  EXPECT_EQ(log.At("bind operation 12"), -1);
}

TEST_F(Bench, QueuedArmAllowsImmediateDisarmAndDiscardsItsPreparation) {
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Gate occupied;
  const auto pool = router.PlanningPool();
  ASSERT_TRUE(pool->Post({core::ControllableComponentId("r1"), core::CommandTargetId("arm")},
                         [&] { occupied.Wait(); }));
  ASSERT_TRUE(occupied.Entered());

  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  Route(13U, Row::target_disarm, Robot(),
        [](Fbb &b) { return link::CreateDisarmMembers(b, 12U).Union(); }, "b");
  Expect(13U, Frame::kResult);
  EXPECT_EQ(log.At("frame 12"), -1);
  occupied.Open();

  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  EXPECT_FALSE(host.arm_dispatch);
  EXPECT_EQ(host.discarded_preparation.load(), 11U);
  EXPECT_EQ(log.At("blend miss 12"), -1);
  EXPECT_EQ(log.At("bind operation 12"), -1);
}

TEST_F(Bench, ObservedPredecessorStopSettlesAThenUnadmittedBWithoutARefusal) {
  host.arm_refused_after_stop = true;
  Route(10U, Row::target_submit, Robot(), Submit(10U), "a");
  Expect(10U, Frame::kAccepted);
  Route(11U, Row::target_prepare, Robot(), Prepare(11U, 10U), "b");
  Expect(11U, Frame::kResult);
  Route(12U, Row::target_arm, Robot(), ArmPrepared(12U, 10U, 11U), "b");
  ASSERT_TRUE(PumpUntilEnded());
  EXPECT_EQ(MotionOutcome(10U), link::MotionOutcome::interrupted);
  EXPECT_EQ(MotionOutcome(12U, link::L1Result::target_arm), link::MotionOutcome::not_started);
  const auto order = log.Events();
  const auto a_result = std::find(order.rbegin(), order.rend(), "frame 10");
  const auto b_result = std::find(order.rbegin(), order.rend(), "frame 12");
  ASSERT_NE(a_result, order.rend());
  ASSERT_NE(b_result, order.rend());
  EXPECT_LT(b_result, a_result);
  EXPECT_EQ(log.At("blend miss 12"), -1);
  EXPECT_EQ(host.discarded_preparation.load(), 11U);
}

TEST_F(Bench, RobotStartIsAcceptedOnThePoolThenItsOneResult) {
  // Free | Start: admitted at once (the submission's planning lane), then
  // Moving; one result when the operation is terminal.
  Route(10U, Row::target_submit, Robot(), Submit(10U));
  const auto accepted = Expect(10U, Frame::kAccepted);
  const auto *receipt = accepted.Accepted<link::SubmitAccepted>(link::L1Accepted::target_submit);
  ASSERT_NE(receipt, nullptr);
  EXPECT_EQ(receipt->operation_id(), 100U);
  EXPECT_EQ(receipt->operation_revision(), 1U);
  EXPECT_EQ(Str(receipt->request_key()), core::RequestKeyText(SubmitKeyOf(10U)));
  ASSERT_NE(receipt->active_tcp(), nullptr);  // today's active_tcp; no operations_change on L1
  EXPECT_EQ(host.Calls().back().command, link::Command::submit);
  EXPECT_EQ(host.Calls().back().lane, Lane::kPlanning);
  EXPECT_TRUE(WaitFor([&] {
    const std::lock_guard lock(facts.mutex);
    return !facts.operations.empty();
  }));
  {
    const std::lock_guard lock(facts.mutex);
    ASSERT_EQ(facts.operations.size(), 1U);
    EXPECT_EQ(facts.operations.front(), (std::pair<std::uint64_t, std::uint64_t>{10U, 100U}));
  }
  EXPECT_FALSE(elements_.Pump());
  EXPECT_TRUE(link.Silent(10U));
  {
    MotionEndRead end;
    end.state = OperationState(100U, core::OperationStateKind::kCompleted);
    end.resident = false;
    host.ended[100U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(10U, Frame::kResult);
  const auto *value = result.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::succeeded);
  ASSERT_TRUE(value->ended_by().has_value());
  EXPECT_EQ(value->ended_by().value(), link::MotionEndedBy::target);
  EXPECT_EQ(value->state(), link::OperationStateName::completed);
  EXPECT_EQ(value->resident(), false);
  ASSERT_NE(value->operation(), nullptr);
  EXPECT_EQ(value->operation()->operation_id(), 100U);
  EXPECT_EQ(value->terminal_error(), nullptr);
}

core::ErrorDTO BlockedTarget(const bool ik) {
  link::ErrorDetailsPlanningFailureT details;
  details.component_id = "r1";
  details.collision_body_a = "jaw";
  details.collision_body_b = "bin";
  details.rejected_joint_names = {"j2", "j1"};
  details.rejected_positions_rad = {-0.25, 0.5};
  details.rejected_gripper_joint_names = {"jaw_b", "jaw_a"};
  details.rejected_gripper_positions_si = {0.003, -0.002};
  return ik ? core::MakeError("ik_failed", core::ErrorReason::native_ik_collision, std::move(details))
            : core::MakeError("planning_failed", core::ErrorReason::native_goal_state_collision, std::move(details));
}

void CheckRejectedTarget(const link::RejectedPose &pose) {
  EXPECT_EQ(Str(pose.component_id()), "r1");
  const auto *joints = pose.joints();
  ASSERT_NE(joints, nullptr);
  ASSERT_EQ(joints->joint_names()->size(), 2U);
  ASSERT_EQ(joints->positions_rad()->size(), 2U);
  EXPECT_EQ(Str(joints->joint_names()->Get(0)), "j2");
  EXPECT_EQ(Str(joints->joint_names()->Get(1)), "j1");
  EXPECT_EQ(joints->positions_rad()->Get(0), -0.25);
  EXPECT_EQ(joints->positions_rad()->Get(1), 0.5);
  const auto *gripper = pose.gripper_joints();
  ASSERT_NE(gripper, nullptr);
  ASSERT_EQ(gripper->joint_names()->size(), 2U);
  ASSERT_EQ(gripper->positions_si()->size(), 2U);
  EXPECT_EQ(Str(gripper->joint_names()->Get(0)), "jaw_b");
  EXPECT_EQ(Str(gripper->joint_names()->Get(1)), "jaw_a");
  EXPECT_EQ(gripper->positions_si()->Get(0), 0.003);
  EXPECT_EQ(gripper->positions_si()->Get(1), -0.002);
}

TEST_F(Bench, ABlockedTargetCarriesItsRejectedJointsBesideTheTerminalError) {
  Route(11U, Row::target_submit, Robot(), Submit(11U));
  Expect(11U, Frame::kAccepted);
  MotionEndRead end;
  end.state = OperationState(100U, core::OperationStateKind::kFailed, BlockedTarget(false));
  host.ended[100U] = std::move(end);
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(11U, Frame::kResult);
  const auto *value = result.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::failed);
  ASSERT_NE(value->terminal_error(), nullptr);
  EXPECT_EQ(value->terminal_error()->reason(), link::ErrorReason::native_goal_state_collision);
  const auto *pose = value->rejected_pose();
  ASSERT_NE(pose, nullptr);
  CheckRejectedTarget(*pose);
  EXPECT_FALSE(pose->candidate_index().has_value());
  EXPECT_FALSE(pose->stage().has_value());
}

TEST(RejectedPose, NoPoseForStartCollisionPathFailureOrUnsolvedIk) {
  Fbb fbb;
  auto planning = BlockedTarget(false);
  for (const auto reason : {core::ErrorReason::native_start_state_collision, core::ErrorReason::native_rrt_failed}) {
    planning.reason = reason;
    EXPECT_TRUE(typed_values::WriteRejectedPose(fbb, planning).IsNull());
  }
  auto unsolved = BlockedTarget(true);
  unsolved.reason = core::ErrorReason::native_ik_no_solution;
  EXPECT_TRUE(typed_values::WriteRejectedPose(fbb, unsolved).IsNull());
}

TEST(RejectedPose, GripperEvidenceIsOptionalAndMustBeComplete) {
  auto error = BlockedTarget(true);
  auto *details = core::DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
  ASSERT_NE(details, nullptr);
  details->rejected_gripper_positions_si.pop_back();
  Fbb fbb;
  const auto offset = typed_values::WriteRejectedPose(fbb, error);
  ASSERT_FALSE(offset.IsNull());
  EXPECT_EQ(flatbuffers::GetTemporaryPointer(fbb, offset)->gripper_joints(), nullptr);
}

TEST(RejectedPose, CheckedPathSampleKeepsTheGripperSeparateFromTheArmAndPrecedesLaterIk) {
  link::ErrorDetailsCollisionT details;
  details.component_id = "r1";
  details.first_failure_joint_names = {"j1", "peer", "j2", "jaw_a", "jaw_b"};
  details.first_failure_positions_rad = {0.5, 0.8, -0.25, -0.002, 0.003};
  details.collision_result = std::make_unique<link::ErrorDetailsCollisionCollisionResultT>();
  details.collision_result->first_failure_pair = {"jaw", "neighbour"};
  details.collision_result->rejected_joint_indices = {2, 0};
  details.collision_result->rejected_gripper_joint_indices = {4, 3};
  auto error = core::MakeError("validation_collision", std::move(details));
  Fbb fbb;
  const auto ordinary = typed_values::WriteRejectedPose(fbb, error);
  ASSERT_FALSE(ordinary.IsNull());
  CheckRejectedTarget(*flatbuffers::GetTemporaryPointer(fbb, ordinary));
  fbb.Clear();
  using Stage = core::PickCandidateStageDTO;
  core::PickPlacePlanningResultDTO result;
  result.selected_object_id = core::SceneResourceId("part");
  result.reports.push_back({0U, {{Stage::kDescend, false, std::move(error)}}});
  result.reports.push_back({1U, {{Stage::kApproach, false, BlockedTarget(true)}}});
  result.attempted_candidate_count = result.reports.size();
  const PlanningJobSnapshot job{"sequence", true, PlanningJobState::kDone,
                                std::make_shared<const PlanningJobOutcome>(result)};
  fbb.Finish(typed_values::WritePlanningJob(fbb, job));
  const auto *pose = flatbuffers::GetRoot<link::PlanningJob>(fbb.GetBufferPointer())->planning_result()->rejected_pose();
  ASSERT_NE(pose, nullptr);
  CheckRejectedTarget(*pose);
  EXPECT_EQ(pose->stage(), link::PickCandidateStage::descend);
  EXPECT_EQ(pose->candidate_index(), 0U);
}

TEST(PlanningJobResult, FailedPickRecordsTargetAndDistinctBlockingPartFromThePlanningScene) {
  core::PickPlacePlanningResultDTO result;
  result.selected_object_id = core::SceneResourceId("part");
  result.candidate_count = 8U;
  result.attempted_candidate_count = 1U;
  auto error = BlockedTarget(true);
  auto *details = core::DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
  ASSERT_NE(details, nullptr);
  details->collision_body_b = "scene/other/shape/0";
  result.reports.push_back({1U, {{core::PickCandidateStageDTO::kDescend, false, std::move(error)}},
                            core::PickDirectionDTO{false, -5.0}});
  core::LogicalSceneSnapshotDTO scene{{}, core::CellId("cell:test"), 1U, 1U, 1U, {}, {}, {}};
  scene.revision.revision_id = 42U;
  for (const auto *name : {"part", "other"}) {
    scene.objects.push_back({core::SceneResourceId(name), {core::BoxShapeDTO{{0.1, 0.2, 0.3}}},
                             core::CellFixedSceneObjectPlacementDTO{scene.cell_id, core::Pose3DTO{}},
                             std::nullopt, {}});
  }
  result.failed_pick_scene = std::make_shared<const core::LogicalSceneSnapshotDTO>(std::move(scene));
  Fbb fbb;
  const PlanningJobSnapshot job{"sequence", true, PlanningJobState::kDone,
                                std::make_shared<const PlanningJobOutcome>(result)};
  fbb.Finish(typed_values::WritePlanningJob(fbb, job));
  const auto *failed = flatbuffers::GetRoot<link::PlanningJob>(fbb.GetBufferPointer())->planning_result();
  ASSERT_NE(failed, nullptr);
  const auto *evidence = failed->pick_evidence();
  ASSERT_NE(evidence, nullptr);
  EXPECT_EQ(evidence->scene_revision_id(), 42U);
  EXPECT_EQ(evidence->candidate_count(), 8U);
  EXPECT_EQ(evidence->attempted_count(), 1U);
  ASSERT_TRUE(evidence->roll_deg().has_value());
  EXPECT_EQ(*evidence->roll_deg(), -5.0);
  ASSERT_NE(evidence->target(), nullptr);
  ASSERT_NE(evidence->blocker(), nullptr);
  EXPECT_EQ(Str(evidence->target()->scene_resource_id()), "part");
  EXPECT_EQ(Str(evidence->blocker()->scene_resource_id()), "other");
  ASSERT_NE(evidence->blocker()->box_dimensions_m(), nullptr);
  EXPECT_EQ(evidence->blocker()->box_dimensions_m()->z_m(), 0.3);
}

TEST(PlanningJobResult, PreviewTimeoutKeepsItsBudgetAndCauseOnThePickAndPlaceWire) {
  for (const bool pick : {true, false}) {
    link::ErrorDetailsPlanningJobT timing;
    timing.planning_elapsed_ns = 2'250'000'001;
    timing.planning_budget_ns = 2'000'000'000;
    auto error = core::MakeError("planning_timeout", core::ErrorReason::motion_preview_planning_timeout,
                                 std::move(timing));
    error.producer = "kernel";
    auto cause = core::MakeError("planning_failed", core::ErrorReason::planning_cancelled_by_interrupt);
    cause.producer = "kernel";
    core::SetCause(error, std::move(cause));
    core::PickPlacePlanningResultDTO result;
    result.selected_object_id = core::SceneResourceId("part");
    result.attempted_candidate_count = 1U;
    result.reports.push_back({1U, {{core::PickCandidateStageDTO::kApproach, false, std::move(error)}}});
    const PlanningJobSnapshot job{"sequence", pick, PlanningJobState::kDone,
                                  std::make_shared<const PlanningJobOutcome>(result)};
    Fbb fbb;
    ::testing::internal::CaptureStderr();
    fbb.Finish(typed_values::WritePlanningJob(fbb, job));
    const auto output = ::testing::internal::GetCapturedStderr();
    EXPECT_EQ(output.find("manyforge_typed_error_schema_mismatch code=planning_timeout"), std::string::npos)
        << output;
    const auto *planned = flatbuffers::GetRoot<link::PlanningJob>(fbb.GetBufferPointer())->planning_result();
    ASSERT_NE(planned, nullptr);
    ASSERT_EQ(planned->reports()->size(), 1U);
    const auto *stages = planned->reports()->Get(0)->stages();
    ASSERT_EQ(stages->size(), 1U);
    const auto *sent = stages->Get(0)->error();
    ASSERT_NE(sent, nullptr);
    EXPECT_EQ(Str(sent->code()), "planning_timeout");
    EXPECT_EQ(sent->reason(), link::ErrorReason::motion_preview_planning_timeout);
    const auto *budget = sent->details_as_planning_job();
    ASSERT_NE(budget, nullptr);
    EXPECT_EQ(budget->planning_elapsed_ns(), 2'250'000'001);
    EXPECT_EQ(budget->planning_budget_ns(), 2'000'000'000);
    ASSERT_NE(sent->cause(), nullptr);
    EXPECT_EQ(sent->cause()->reason(), link::ErrorReason::planning_cancelled_by_interrupt);
    EXPECT_EQ(planned->rejected_pose(), nullptr);
  }
}

TEST(PlanningJobResult, PickAndPlaceUseOnlyTheFirstNamedCollisionForTheRejectedPose) {
  using Stage = core::PickCandidateStageDTO;
  for (const bool pick : {true, false}) {
    core::PickPlacePlanningResultDTO result;
    result.selected_object_id = core::SceneResourceId("part");
    if (pick) {
      result.reports.push_back({1U, {{Stage::kApproach, false,
                                      core::MakeError("ik_failed", core::ErrorReason::native_ik_no_solution)}}});
    }
    const auto index = pick ? 2U : 1U;
    result.reports.push_back({index, {{Stage::kApproach, true, std::nullopt},
                                      {Stage::kDescend, false, BlockedTarget(true)}}});
    if (pick) result.reports.push_back({3U, {{Stage::kApproach, false, BlockedTarget(false)}}});
    result.attempted_candidate_count = result.reports.size();
    Fbb fbb;
    const auto write = [&]() {
      fbb.Clear();
      const PlanningJobSnapshot job{"sequence", pick, PlanningJobState::kDone,
                                    std::make_shared<const PlanningJobOutcome>(result)};
      fbb.Finish(typed_values::WritePlanningJob(fbb, job));
      return flatbuffers::GetRoot<link::PlanningJob>(fbb.GetBufferPointer())->planning_result();
    };
    const auto *failed = write();
    ASSERT_NE(failed, nullptr);
    const auto *pose = failed->rejected_pose();
    ASSERT_NE(pose, nullptr);
    CheckRejectedTarget(*pose);
    EXPECT_EQ(pose->candidate_index(), index);
    EXPECT_EQ(pose->stage(), link::PickCandidateStage::descend);

    // A named collision without joint evidence must not inherit the next candidate's pose.
    auto &first_pair = *result.reports[index - 1U].stages.back().error;
    auto *details = core::DetailsOf<link::ErrorDetailsPlanningFailureT>(first_pair);
    ASSERT_NE(details, nullptr);
    details->rejected_joint_names.clear();
    details->rejected_positions_rad.clear();
    EXPECT_EQ(write()->rejected_pose(), nullptr);

    if (!pick) continue;
    // A later successful candidate suppresses the failed attempts' pose.
    result.plan.emplace();
    result.plan->selected_object_id = result.selected_object_id;
    result.status = core::PickPlacePlanningStatusDTO::kPlanned;
    result.reports.back().stages.back().error.reset();
    result.reports.back().stages.back().succeeded = true;
    first_pair = BlockedTarget(true);
    EXPECT_EQ(write()->rejected_pose(), nullptr);
  }
}

TEST_F(Bench, AFailedMotionCarriesItsTypedTerminalError) {
  Route(11U, Row::target_submit, Robot(), Submit(11U));
  Expect(11U, Frame::kAccepted);
  {
    MotionEndRead end;
    end.state = OperationState(100U, core::OperationStateKind::kFailed,
                               core::MakeError("execution_aborted", core::ErrorReason::tracking_error_exceeded,
                                               link::ErrorDetailsExecutionAbortT{}));
    host.ended[100U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(11U, Frame::kResult);
  const auto *value = result.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::failed);
  EXPECT_FALSE(value->ended_by().has_value());
  ASSERT_NE(value->terminal_error(), nullptr);
  EXPECT_EQ(Str(value->terminal_error()->code()), "execution_aborted");
  // The typed error round-trips: its reason and its details arm.
  EXPECT_EQ(value->terminal_error()->reason(), link::ErrorReason::tracking_error_exceeded);
  EXPECT_NE(value->terminal_error()->details_as_execution_abort(), nullptr);
  EXPECT_EQ(value->rejected_pose(), nullptr);
}

TEST_F(Bench, AnUnreadableMotionEndIsUnknownWithItsTypedError) {
  // E4: a failed read is no proof; the motion's outcome is unknown, its
  // typed error carried (never re-sent).
  Route(12U, Row::target_submit, Robot(), Submit(12U));
  Expect(12U, Frame::kAccepted);
  {
    MotionEndRead end;
    end.error = Error("operation_state_unavailable");
    host.ended[100U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(12U, Frame::kResult);
  const auto *value = result.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::unknown);
  EXPECT_EQ(value->operation(), nullptr);
  ASSERT_NE(value->error(), nullptr);
  EXPECT_EQ(Str(value->error()->code()), "operation_state_unavailable");
}

TEST_F(Bench, RobotTodaysRefusalsPassThroughTyped) {
  // Free, the node's hold active | Start; Moving A | Start B; Held | Start;
  // Stopping after a Cancel | Start B: today's Kernel answers, unchanged,
  // as the result frame's typed LinkError (producer the host's).
  std::uint64_t id = 20U;
  const std::vector<core::ErrorDTO> answers{
      core::MakeError("program_node_stop_fence_active", core::ErrorReason::held_before_admission),
      core::MakeError("execution_rejected", core::ErrorReason::participant_engine_busy),
      core::MakeError("execution_rejected", core::ErrorReason::resource_scope_busy),
      core::MakeError("refused_by_priority")};
  for (const auto &answer : answers) {
    host.refusals[link::Command::submit] = answer;
    ++id;
    Route(id, Row::target_submit, Robot(), Submit(id));
    const auto refused = Expect(id, Frame::kRefusal);
    EXPECT_EQ(refused.code, answer.code);
    ASSERT_NE(refused.error(), nullptr);
    EXPECT_EQ(Str(refused.error()->producer()), "kernel");
    EXPECT_EQ(refused.error()->reason(), answer.reason);
    EXPECT_EQ(refused.error()->details_type(), answer.details.type);
  }
}

TEST_F(Bench, RobotCancelIsTheStopOfItsOperationAndTheMotionEndsInterrupted) {
  // Preparing or Moving A | Cancel A: A Stopping, then stopped, `interrupted`.
  Route(40U, Row::target_submit, Robot(), Submit(40U));
  Expect(40U, Frame::kAccepted);
  Route(41U, Row::target_cancel, Robot(), Cancel(40U));
  EXPECT_EQ(CancelOutcome(41U), link::CancelOutcome::cancelling);
  // A cancel that met the admission is sent by the Start once it is kept.
  EXPECT_TRUE(WaitFor([&] { return !host.CancelledMotions().empty(); }));
  const auto cancels = host.CancelledMotions();
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().operation_id, 100U);
  // The Stop context the host builds: the submitted key's Stop part.
  EXPECT_EQ(MotionCancelStopKey(cancels.front().submit_key), "88000000000000070000000000000028");
  EXPECT_EQ(kMotionCancelSourceLabel, "manyforge_behavior");
  EXPECT_EQ(kMotionCancelReason, "Program node was invalidated");
  End(100U, core::OperationStateKind::kStopped);
  EXPECT_EQ(MotionOutcome(40U), link::MotionOutcome::interrupted);
  // An ended request: the cancel says so.
  Route(42U, Row::target_cancel, Robot(), Cancel(40U));
  EXPECT_EQ(CancelOutcome(42U), link::CancelOutcome::already_ended);
}

TEST_F(Bench, TargetStopIsAppliedAtOnceAndAnsweredWhenComplete) {
  // Any | Stop of the target's operation: never queued, never refused; its
  // result when the Stop is complete.
  Route(50U, Row::target_stop, Robot(), TargetStop());
  Expect(50U, Frame::kAccepted);
  EXPECT_EQ(host.Calls().back().command, link::Command::stop);
  EXPECT_EQ(host.Calls().back().lane, Lane::kStableKernel);
  EXPECT_EQ(host.Calls().back().at("reason"), "node stop");
  EXPECT_FALSE(elements_.Pump());
  {
    StopEndRead end;
    end.status.emplace();
    end.status->event_id = core::StopEventId(9U);
    end.status->complete = true;
    end.status->result = core::StopEventResult::kStopped;
    host.stops_complete[9U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(50U, Frame::kResult);
  const auto *value = result.Result<link::StopResult>(link::L1Result::target_stop);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->contained(), true);
  ASSERT_NE(value->stop_status(), nullptr);
  EXPECT_EQ(value->stop_status()->event_id(), 9U);
  EXPECT_EQ(value->stop_status()->state(), link::StopRecordState::complete);
  EXPECT_FALSE(value->outcome().has_value());
  // A Stop on a gripper target takes the target_stop row like every target
  // Stop. A Stop is uncontained when some participants fail.
  Route(51U, Row::target_stop, Gripper(), TargetStop("g1"));
  Expect(51U, Frame::kAccepted);
  EXPECT_EQ(host.CallsOf(link::Command::query_operation).back().at("component_id"), "g1");
  {
    StopEndRead end;
    end.status.emplace();
    end.status->event_id = core::StopEventId(9U);
    end.status->complete = true;
    end.status->result = core::StopEventResult::kSomeFailed;
    host.stops_complete[9U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto failed = Expect(51U, Frame::kResult);
  const auto *partial = failed.Result<link::StopResult>(link::L1Result::target_stop);
  ASSERT_NE(partial, nullptr);
  EXPECT_EQ(partial->contained(), false);
}

TEST_F(Bench, AStopWhoseEndReadFailsIsUnknownWithItsTypedError) {
  // B2: a failed read of a complete Stop is no proof of containment: the
  // outcome is unknown and the read's typed error is carried.
  Route(52U, Row::target_stop, Robot(), TargetStop());
  Expect(52U, Frame::kAccepted);
  {
    StopEndRead end;
    end.error = Error("stop_status_unavailable");
    host.stops_complete[9U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(52U, Frame::kResult);
  const auto *value = result.Result<link::StopResult>(link::L1Result::target_stop);
  ASSERT_NE(value, nullptr);
  ASSERT_TRUE(value->outcome().has_value());
  EXPECT_EQ(value->outcome().value(), link::StopEndOutcome::unknown);
  EXPECT_FALSE(value->contained().has_value());
  EXPECT_EQ(value->stop_status(), nullptr);
  ASSERT_NE(value->error(), nullptr);
  EXPECT_EQ(Str(value->error()->code()), "stop_status_unavailable");
}

TEST_F(Bench, TargetedResetIsAcceptedThenAnsweredWhenItsControlEnds) {
  // production_ports.py 4446-4473: the Reset's result is its control's end,
  // decided by the host from the operation; never the acceptance alone.
  Route(70U, Row::target_reset, Robot(), TargetReset());
  const auto accepted = Expect(70U, Frame::kAccepted);
  const auto *reply = accepted.Accepted<link::ResetReply>(link::L1Accepted::target_reset);
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(reply->accepted()->operation_id(), 7U);
  EXPECT_EQ(host.CallsOf(link::Command::reset).back().at("operation_id"), "7");
  EXPECT_FALSE(elements_.Pump());  // the control is still pending
  host.controls_ended[7U] = ControlEndRead{link::ControlOutcome::succeeded, false, std::nullopt};
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(70U, Frame::kResult);
  const auto *value = result.Result<link::ResetResult>(link::L1Result::target_reset);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::ControlOutcome::succeeded);
  EXPECT_EQ(value->resident(), false);
  // A control that settled still resident fails with its typed error.
  host.controls_ended.clear();
  Route(71U, Row::target_reset, Robot(), TargetReset());
  Expect(71U, Frame::kAccepted);
  // An accepted control is never withdrawn (E4).
  Route(72U, Row::target_cancel, Robot(), Cancel(71U));
  EXPECT_EQ(CancelOutcome(72U), link::CancelOutcome::cancelling);
  host.controls_ended[7U] =
      ControlEndRead{link::ControlOutcome::failed, true, Error("operation_reset_failed")};
  EXPECT_TRUE(PumpUntilEnded());
  const auto failed = Expect(71U, Frame::kResult);
  const auto *end = failed.Result<link::ResetResult>(link::L1Result::target_reset);
  ASSERT_NE(end, nullptr);
  EXPECT_EQ(end->outcome(), link::ControlOutcome::failed);
  ASSERT_NE(end->error(), nullptr);
  EXPECT_EQ(Str(end->error()->code()), "operation_reset_failed");
}

TEST_F(Bench, AResetAcceptanceWithoutAnExactControlIsRefused) {
  host.reset_key = "";
  Route(73U, Row::target_reset, Robot(), TargetReset());
  EXPECT_EQ(Refused(73U), "execution_command_invalid");
}

TEST_F(Bench, ServoGripperResetAndRecoveryAreServedAsTheRobots) {
  // Contract §5.2 row 1: a servo gripper is a robot without Prepare and Arm.
  // A Resume recovers its stopped operation (`replan_from_stopped_state`) and
  // a Reset resets it at the gripper element, as at the robot's.
  Route(74U, Row::target_apply_operation_recovery, Gripper(), ApplyRecovery());
  const auto recovered = Expect(74U, Frame::kResult);
  const auto *reply =
      recovered.Result<link::ApplyOperationRecoveryReply>(link::L1Result::target_apply_operation_recovery);
  ASSERT_NE(reply, nullptr);
  EXPECT_TRUE(reply->result()->accepted());
  const auto apply = host.CallsOf(link::Command::apply_operation_recovery);
  ASSERT_EQ(apply.size(), 1U);
  EXPECT_EQ(apply.front().lane, Lane::kPlanning);
  EXPECT_EQ(apply.front().at("operation_id"), "7");
  Route(75U, Row::target_reset, Gripper(), TargetReset("g1"));
  const auto accepted = Expect(75U, Frame::kAccepted);
  EXPECT_NE(accepted.Accepted<link::ResetReply>(link::L1Accepted::target_reset), nullptr);
  host.controls_ended[7U] = ControlEndRead{link::ControlOutcome::succeeded, false, std::nullopt};
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(75U, Frame::kResult);
  const auto *value = result.Result<link::ResetResult>(link::L1Result::target_reset);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::ControlOutcome::succeeded);
}

TEST_F(Bench, ACloseIsServedWithAndWithoutAnAssessment) {
  std::uint64_t id = 81U;
  for (const auto revision : {std::optional<std::uint64_t>{}, std::optional<std::uint64_t>{5U}}) {
    Route(id, Row::target_close_operation, Robot(), CloseOperation(revision));
    const auto closed = Expect(id, Frame::kResult);
    const auto *reply = closed.Result<link::CloseOperationReply>(link::L1Result::target_close_operation);
    ASSERT_NE(reply, nullptr);
    EXPECT_TRUE(reply->result()->accepted());
    EXPECT_EQ(Str(reply->result()->request_key()), "88000000000000070000000000000041");
    const auto calls = host.CallsOf(link::Command::close_operation);
    ASSERT_FALSE(calls.empty());
    EXPECT_EQ(calls.back().lane, Lane::kPlanning);
    EXPECT_EQ(calls.back().at("operation_id"), "7");
    EXPECT_EQ(calls.back().at("expected_assessment_revision"), revision ? "5" : "absent");
    ++id;
  }
  EXPECT_TRUE(host.CallsOf(link::Command::apply_operation_recovery).empty());
}

// ---------------------------------------------------------------------------
// §3.1 targeted controls by the runner's operation query (D17, OD-470 (t))

TEST_F(Bench, TargetStopQueryStopsTheTargetsCurrentOperation) {
  Route(76U, Row::target_stop, Robot(), TargetStop());
  const auto accepted = Expect(76U, Frame::kAccepted);
  EXPECT_NE(accepted.Accepted<link::StopReply>(link::L1Accepted::target_stop), nullptr);
  const auto query = host.CallsOf(link::Command::query_operation);
  ASSERT_EQ(query.size(), 1U);
  EXPECT_EQ(query.front().lane, Lane::kStableKernel);
  EXPECT_EQ(query.front().at("program_binding_id"), "binding");
  EXPECT_EQ(query.front().at("program_run_id"), std::to_string(kRun));
  EXPECT_EQ(query.front().at("component_id"), "r1");
  // Today's Stop of that operation at its current revision, the engine's
  // context and reason, the internal attribution.
  const auto stop = host.CallsOf(link::Command::stop);
  ASSERT_EQ(stop.size(), 1U);
  EXPECT_EQ(stop.front().at("operation_id"), "7");
  EXPECT_EQ(stop.front().at("expected_revision"), "3");
  EXPECT_EQ(stop.front().at("request_key"), "88000000000000070000000000000050");
  EXPECT_EQ(stop.front().at("source_label"), "manyforge_behavior");
  EXPECT_EQ(stop.front().at("reason"), "node stop");
  EXPECT_EQ(stop.front().at("transport"), "internal");
  {
    StopEndRead end;
    end.status.emplace();
    end.status->event_id = core::StopEventId(9U);
    end.status->complete = true;
    end.status->result = core::StopEventResult::kStopped;
    host.stops_complete[9U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(76U, Frame::kResult);
  EXPECT_NE(result.Result<link::StopResult>(link::L1Result::target_stop), nullptr);
}

TEST_F(Bench, TargetResetQueryResetsTheTargetsCurrentOperation) {
  Route(77U, Row::target_reset, Gripper(), TargetReset("g1"));
  const auto accepted = Expect(77U, Frame::kAccepted);
  EXPECT_NE(accepted.Accepted<link::ResetReply>(link::L1Accepted::target_reset), nullptr);
  const auto reset = host.CallsOf(link::Command::reset);
  ASSERT_EQ(reset.size(), 1U);
  EXPECT_EQ(reset.front().at("operation_id"), "7");
  EXPECT_EQ(reset.front().at("expected_revision"), "3");
  EXPECT_EQ(reset.front().at("request_key"), "88000000000000070000000000000051");
  EXPECT_EQ(reset.front().at("reason"), "node reset");
  EXPECT_EQ(reset.front().at("execution_scope"), "n1");
  host.controls_ended[7U] = ControlEndRead{link::ControlOutcome::succeeded, false, std::nullopt};
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(77U, Frame::kResult);
  EXPECT_NE(result.Result<link::ResetResult>(link::L1Result::target_reset), nullptr);
}

TEST_F(Bench, ATargetQueryWithoutACurrentOperationIsRefused) {
  // The target has no operation of this run (revision 0): typed refusal,
  // nothing sent.
  host.query_revision = 0U;
  Route(78U, Row::target_stop, Robot(), TargetStop());
  EXPECT_EQ(Refused(78U), "execution_command_invalid");
  EXPECT_TRUE(host.CallsOf(link::Command::stop).empty());
  // The query's own refusal passes through typed.
  host.query_revision = 3U;
  host.refusals[link::Command::query_operation] = Error("program_operation_query_invalid");
  Route(79U, Row::target_reset, Robot(), TargetReset());
  EXPECT_EQ(Refused(79U), "program_operation_query_invalid");
  EXPECT_TRUE(host.CallsOf(link::Command::reset).empty());
}

TEST_F(Bench, RecoveryQueryCarriesTheAssessmentsExecutionId) {
  // Q6: the ApplyOperationRecoveryCommand the element builds names the
  // current offer exactly: the assessment's execution id, revision and
  // epoch, the target's operation at its current revision.
  host.execution_id = 4242U;
  Route(80U, Row::target_apply_operation_recovery_query, Robot(),
        TargetRecovery(link::RecoveryAction::replan_from_stopped_state));
  const auto result = Expect(80U, Frame::kResult);
  EXPECT_NE(result.Result<link::ApplyOperationRecoveryReply>(link::L1Result::target_apply_operation_recovery_query),
            nullptr);
  const auto read = host.CallsOf(link::Command::get_operation_recovery);
  ASSERT_EQ(read.size(), 1U);
  EXPECT_EQ(read.front().at("operation_id"), "7");
  const auto apply = host.CallsOf(link::Command::apply_operation_recovery);
  ASSERT_EQ(apply.size(), 1U);
  EXPECT_EQ(apply.front().at("expected_execution_id"), "4242");
  EXPECT_EQ(apply.front().at("expected_assessment_revision"), "5");
  EXPECT_EQ(apply.front().at("expected_control_command_epoch"), "6");
  EXPECT_EQ(apply.front().at("operation_id"), "7");
  EXPECT_EQ(apply.front().at("expected_revision"), "3");
  EXPECT_EQ(apply.front().at("action"), "replan_from_stopped_state");
  EXPECT_EQ(apply.front().at("request_key"), "88000000000000070000000000000052");
  EXPECT_EQ(apply.front().at("principal_id"), "operator");
  EXPECT_EQ(apply.front().lane, Lane::kPlanning);
}

TEST_F(Bench, RecoveryQueryRefusesAnActionNotOffered) {
  host.offered = {link::RecoveryAction::reset_cycle};
  Route(81U, Row::target_apply_operation_recovery_query, Gripper(),
        TargetRecovery(link::RecoveryAction::replan_from_stopped_state, "g1"));
  EXPECT_EQ(Refused(81U), "recovery_rejected");
  EXPECT_TRUE(host.CallsOf(link::Command::apply_operation_recovery).empty());
}

TEST_F(Bench, RobotRapidSuccessions) {
  // Start A, Stop, Cancel A: A cancelled before dispatch; the cancel closes
  // it `interrupted`.
  Route(60U, Row::target_submit, Robot(), Submit(60U));
  Expect(60U, Frame::kAccepted);
  Route(61U, Row::target_stop, Robot(), TargetStop());
  Expect(61U, Frame::kAccepted);
  Route(62U, Row::target_cancel, Robot(), Cancel(60U));
  EXPECT_EQ(CancelOutcome(62U), link::CancelOutcome::cancelling);
  End(100U, core::OperationStateKind::kCancelledPreDispatch);
  EXPECT_EQ(MotionOutcome(60U), link::MotionOutcome::interrupted);

  // Stop, Start A: held before admission (today's typed refusal).
  host.refusals[link::Command::submit] = Error("program_node_stop_fence_active");
  Route(63U, Row::target_submit, Robot(), Submit(63U));
  EXPECT_EQ(Refused(63U), "program_node_stop_fence_active");
  ASSERT_TRUE(PoolSettled(63U));
  // Stop, Start A, Cancel A: A not started; the cancel finds nothing open.
  Route(64U, Row::target_cancel, Robot(), Cancel(63U));
  EXPECT_EQ(CancelOutcome(64U), link::CancelOutcome::already_ended);
  host.refusals.erase(link::Command::submit);

  // Cancel A, Start B (other branch), Stop: A Stopping; B refused busy;
  // the Stop joins; A `interrupted`.
  Route(65U, Row::target_submit, Robot(), Submit(65U));
  Expect(65U, Frame::kAccepted);
  Route(66U, Row::target_cancel, Robot(), Cancel(65U));
  Expect(66U, Frame::kResult);
  host.refusals[link::Command::submit] = Error("participant_engine_busy");
  Route(67U, Row::target_submit, Robot(), Submit(67U));
  EXPECT_EQ(Refused(67U), "participant_engine_busy");
  host.refusals.erase(link::Command::submit);
  Route(68U, Row::target_stop, Robot(), TargetStop());
  Expect(68U, Frame::kAccepted);
  End(101U, core::OperationStateKind::kStopped);
  EXPECT_EQ(MotionOutcome(65U), link::MotionOutcome::interrupted);

  // Start A, Cancel A, Start A' (next attempt, sent after A's result): the
  // host answers in that order.
  Route(69U, Row::target_submit, Robot(), Submit(69U));
  Expect(69U, Frame::kAccepted);
  Route(70U, Row::target_cancel, Robot(), Cancel(69U));
  Expect(70U, Frame::kResult);
  End(102U, core::OperationStateKind::kStopped);
  Expect(69U, Frame::kResult);
  Route(71U, Row::target_submit, Robot(), Submit(71U));
  Expect(71U, Frame::kAccepted);
  const auto order = link.Order();
  const auto at = [&](std::uint64_t id) { return std::find(order.begin(), order.end(), id) - order.begin(); };
  EXPECT_LT(at(69U), at(71U));
}

TEST_F(Bench, ACancelOfAStartNotYetSentWithdrawsIt) {
  // E4 row 1: a Start still queued behind its robot's running Start is
  // withdrawn: its own result is the `withdrawn` arm, `not_started`, as if
  // it never ran.
  Gate gate;
  host.submit_gate = &gate;
  Route(82U, Row::target_submit, Robot(), Submit(82U));
  ASSERT_TRUE(gate.Entered());
  Route(83U, Row::target_submit, Robot(), Submit(83U));
  Route(84U, Row::target_cancel, Robot(), Cancel(83U));
  const auto withdrawn = Expect(83U, Frame::kResult);
  const auto *value = withdrawn.Result<link::WithdrawnResult>(link::L1Result::withdrawn);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::WithdrawnOutcome::not_started);
  EXPECT_EQ(CancelOutcome(84U), link::CancelOutcome::cancelling);
  gate.Open();
  Expect(82U, Frame::kAccepted);
  EXPECT_EQ(host.CallsOf(link::Command::submit).size(), 1U);
}

// ---------------------------------------------------------------------------
// §5.2 Gripper

TEST_F(Bench, ServoGripperIsARobotWithoutPrepareAndArm) {
  Route(90U, Row::target_submit, Gripper(), Submit(90U));
  const auto accepted = Expect(90U, Frame::kAccepted);
  EXPECT_NE(accepted.Accepted<link::SubmitAccepted>(link::L1Accepted::target_submit), nullptr);
  End(100U, core::OperationStateKind::kCompleted);
  EXPECT_EQ(MotionOutcome(90U, link::L1Result::target_submit), link::MotionOutcome::succeeded);
  host.refusals[link::Command::submit] = Error("participant_engine_busy");
  Route(91U, Row::target_submit, Gripper(), Submit(91U));
  EXPECT_EQ(Refused(91U), "participant_engine_busy");
  // A read of the gripper: today's query, at once on the composition.
  Route(93U, Row::target_query_target, Gripper(), IoQuery());
  const auto read = Expect(93U, Frame::kResult);
  EXPECT_NE(read.Result<link::QueryTargetReply>(link::L1Result::target_query_target), nullptr);
  EXPECT_EQ(host.Calls().back().lane, Lane::kComposition);
}

TEST_F(Bench, AMoveUntilSignalResultCarriesItsStopPose) {
  // D27: the host's result of a Move until signal says how it ended and
  // where: the stop pose is made on the robot's pool line from the state the
  // operation ended in.
  Route(97U, Row::target_submit, Robot(), Submit(97U));
  Expect(97U, Frame::kAccepted);
  {
    auto state = OperationState(100U, core::OperationStateKind::kCompleted);
    // An outcome row is operation-scoped (core io_rule_outcome_codec.cpp
    // outcome_value; shared.fbs IoRuleRegistrationScope).
    const auto &participant = state.participants.front();
    core::IoMotionRuleOutcomeDTO rule{
        core::IoRuleRegistrationDTO{
            1U, 1U, core::InterruptPolicyId("rule"),
            core::IoOperationRuleScopeDTO{state.operation_id, state.operation_revision,
                                          participant.participant_id, participant.controllable_component_id,
                                          participant.command_target_id, participant.command_id, 1U,
                                          core::ContentDigest("prepared.digest"),
                                          core::MotionInterruptScopeId("scope.move")}},
        core::IoRuleEvidenceDTO{core::IoRuleRegistrationState::kRetired, std::nullopt, {}, std::nullopt}};
    rule.terminal_cause = core::MotionExecutionTerminalCause::kSignalTrip;
    state.participants.front().io_rule_outcomes.push_back(std::move(rule));
    core::ParticipantFinalStateDTO final_state;
    final_state.joint_names = {"j1", "j2"};
    final_state.positions_rad = {0.1, 0.2};
    final_state.base_frame = "base";
    final_state.captured_at_ns = 77;
    state.participants.front().final_state = std::move(final_state);
    MotionEndRead end;
    end.state = std::move(state);
    host.ended[100U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(97U, Frame::kResult);
  const auto *value = result.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::MotionOutcome::succeeded);
  ASSERT_TRUE(value->ended_by().has_value());
  EXPECT_EQ(value->ended_by().value(), link::MotionEndedBy::condition);
  ASSERT_NE(value->stop_pose(), nullptr);
  EXPECT_EQ(Str(value->stop_pose()->frame()), "base");
  EXPECT_EQ(value->stop_pose()->joint_positions()->captured_at_ns(), 77U);
  EXPECT_EQ(value->stop_pose()->joint_positions()->joint_names()->size(), 2U);
  ASSERT_NE(value->stop_pose()->tcp_pose(), nullptr);
  EXPECT_DOUBLE_EQ(value->stop_pose()->tcp_pose()->position_m()->z_m(), 0.25);
  EXPECT_EQ(host.pose_components, std::vector<std::string>{"r1"});
}

TEST_F(Bench, AFailedRuleRowCarriesCodeAndReasonTheMotionTheWholeError) {
  // OD-511 (a): the F4's rule row keeps the error's code and reason only;
  // the motion's terminal error (the rule's failure, D27) stays whole.
  Route(98U, Row::target_submit, Robot(), Submit(98U));
  Expect(98U, Frame::kAccepted);
  {
    auto state = OperationState(100U, core::OperationStateKind::kFailed);
    const auto &participant = state.participants.front();
    core::IoMotionRuleOutcomeDTO rule{
        core::IoRuleRegistrationDTO{
            1U, 1U, core::InterruptPolicyId("rule"),
            core::IoOperationRuleScopeDTO{state.operation_id, state.operation_revision,
                                          participant.participant_id, participant.controllable_component_id,
                                          participant.command_target_id, participant.command_id, 1U,
                                          core::ContentDigest("prepared.digest"),
                                          core::MotionInterruptScopeId("scope.move")}},
        core::IoRuleEvidenceDTO{core::IoRuleRegistrationState::kRetired, std::nullopt, {},
                                core::MakeError(core::kErrorRequestInvalidCode,
                                                core::ErrorReason::io_condition_input_unknown)}};
    rule.terminal_cause = core::MotionExecutionTerminalCause::kFailed;
    rule.error = core::MakeError("interrupt_fault", core::ErrorReason::io_rule_fault_terminal,
                                 link::ErrorDetailsInterruptT{});
    core::DetailsOf<link::ErrorDetailsInterruptT>(*rule.error)->policy_id = "rule";
    core::DetailsOf<link::ErrorDetailsInterruptT>(*rule.error)->source_id = "s";
    state.participants.front().io_rule_outcomes.push_back(std::move(rule));
    MotionEndRead end;
    end.state = std::move(state);
    host.ended[100U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(98U, Frame::kResult);
  const auto *value = result.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(value, nullptr);
  ASSERT_NE(value->terminal_error(), nullptr);
  EXPECT_EQ(Str(value->terminal_error()->code()), "interrupt_fault");
  EXPECT_EQ(value->terminal_error()->reason(), link::ErrorReason::io_rule_fault_terminal);
  ASSERT_NE(value->terminal_error()->details_as_interrupt(), nullptr);
  EXPECT_EQ(Str(value->terminal_error()->details_as_interrupt()->policy_id()), "rule");
  EXPECT_EQ(Str(value->terminal_error()->details_as_interrupt()->source_id()), "s");
  ASSERT_NE(value->operation(), nullptr);
  const auto *rows = value->operation()->participants()->Get(0)->io_rule_outcomes();
  ASSERT_NE(rows, nullptr);
  ASSERT_EQ(rows->size(), 1U);
  const link::ErrorCodeReason *row_error = rows->Get(0)->error();
  ASSERT_NE(row_error, nullptr);
  EXPECT_EQ(Str(row_error->code()), "interrupt_fault");
  ASSERT_TRUE(row_error->reason().has_value());
  EXPECT_EQ(row_error->reason(), link::ErrorReason::io_rule_fault_terminal);
  const link::ErrorCodeReason *evaluation = rows->Get(0)->evidence()->evaluation_error();
  ASSERT_NE(evaluation, nullptr);
  EXPECT_EQ(Str(evaluation->code()), "invalid_request");
  EXPECT_EQ(evaluation->reason(), link::ErrorReason::io_condition_input_unknown);
}

TEST_F(Bench, ServoGraspConfirmationIsPartOfItsOneRequest) {
  // O16 (option b): a Close of a servo gripper whose descriptor policy is
  // `required` reads the grasp evidence after it succeeded; its one result
  // says so, and no evidence fails it `grasp_not_confirmed`.
  host.servo_grasp_check = ServoGraspCheck{"binding", "g1", "arm"};
  Route(94U, Row::target_submit, Gripper(), Submit(94U, 1));
  Expect(94U, Frame::kAccepted);
  End(100U, core::OperationStateKind::kCompleted);
  const auto confirmed = Expect(94U, Frame::kResult);
  const auto *yes = confirmed.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(yes, nullptr);
  EXPECT_EQ(yes->outcome(), link::MotionOutcome::succeeded);
  EXPECT_EQ(yes->grasp_confirmed(), true);
  host.servo_grasp_confirmed = false;
  Route(95U, Row::target_submit, Gripper(), Submit(95U, 1));
  Expect(95U, Frame::kAccepted);
  End(101U, core::OperationStateKind::kCompleted);
  const auto unconfirmed = Expect(95U, Frame::kResult);
  const auto *no = unconfirmed.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(no, nullptr);
  EXPECT_EQ(no->outcome(), link::MotionOutcome::failed);
  EXPECT_EQ(no->grasp_confirmed(), false);
  ASSERT_NE(no->error(), nullptr);
  EXPECT_EQ(Str(no->error()->code()), "grasp_not_confirmed");
  // A failed Close is its own result; no evidence is read.
  Route(96U, Row::target_submit, Gripper(), Submit(96U, 1));
  Expect(96U, Frame::kAccepted);
  End(102U, core::OperationStateKind::kFailed);
  const auto failed = Expect(96U, Frame::kResult);
  const auto *close = failed.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(close, nullptr);
  EXPECT_EQ(close->outcome(), link::MotionOutcome::failed);
  EXPECT_FALSE(close->grasp_confirmed().has_value());
}

TEST_F(Bench, TheGraspCheckFollowsThePayloadTypeNotTheElement) {
  // OD-596 Q1: one target element serves robots and grippers; only a single-participant
  // capability command reaches GraspCheckOf, a motion-class submit never does.
  host.servo_grasp_check = ServoGraspCheck{"binding", "g1", "arm"};
  Route(110U, Row::target_submit, Robot(), Submit(110U, 0));
  Expect(110U, Frame::kAccepted);
  End(100U, core::OperationStateKind::kCompleted);
  const auto motion = Expect(110U, Frame::kResult);
  const auto *done = motion.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(done, nullptr);
  EXPECT_FALSE(done->grasp_confirmed().has_value());
  Route(111U, Row::target_submit, Gripper(), Submit(111U, 1));
  Expect(111U, Frame::kAccepted);
  End(101U, core::OperationStateKind::kCompleted);
  const auto gripper = Expect(111U, Frame::kResult);
  const auto *closed = gripper.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(closed, nullptr);
  EXPECT_EQ(closed->grasp_confirmed(), true);
}

// OD-596 Q1 negatives: the check is asked only of a single capability-command
// participant. A capability command on a robot target is asked, and the host
// (no servo gripper descriptor there) answers none: no grasp evidence; two
// participants and a motion-class payload are never asked.
TEST_F(Bench, TheGraspGateRefusesWhatIsNotASingleGripperCommand) {
  Route(112U, Row::target_submit, Robot(), Submit(112U, 1));
  Expect(112U, Frame::kAccepted);
  End(100U, core::OperationStateKind::kCompleted);
  const auto robot = Expect(112U, Frame::kResult);
  const auto *on_robot = robot.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(on_robot, nullptr);
  EXPECT_FALSE(on_robot->grasp_confirmed().has_value());
  EXPECT_EQ(host.grasp_check_calls.load(), 1);
  host.servo_grasp_check = ServoGraspCheck{"binding", "g1", "arm"};
  Route(113U, Row::target_submit, Gripper(), Submit(113U, 2));
  Expect(113U, Frame::kAccepted);
  End(101U, core::OperationStateKind::kCompleted);
  const auto two = Expect(113U, Frame::kResult);
  const auto *with_two = two.Result<link::SubmitResult>(link::L1Result::target_submit);
  ASSERT_NE(with_two, nullptr);
  EXPECT_FALSE(with_two->grasp_confirmed().has_value());
  EXPECT_EQ(host.grasp_check_calls.load(), 1);
}

PneumaticPlan TwoValvesOneInput(bool grasp) {
  PneumaticPlan plan;
  for (const auto &[signal, value] :
       std::vector<std::pair<const char *, bool>>{{"close_valve", false}, {"open_valve", true}})
    plan.valves.push_back(PneumaticValve{SignalKey{"io1", signal}, "io1", value});
  plan.inputs.push_back(PneumaticInput{SignalKey{"io1", "opened"}, true});
  if (grasp) plan.grasp_evidence = PneumaticInput{SignalKey{"io1", "workpiece_grasped"}, true};
  return plan;
}

const std::string kLogical = std::string("logical ") + kLogicalKey;

// OD-523: the Active TCP reset waits on the vendor's tool-offset service. It
// runs on the run's line, on the deferred lanes' way into the composition
// (which releases the composition lock while it waits); the link thread (the
// test's, which routes) never waits for it.
TEST_F(Bench, AnActiveTcpResetRunsOnTheRunsLineNeverOnTheLinkThread) {
  Gate gate;
  host.reset_active_tcp_gate = &gate;
  Route(170U, Row::run_reset_active_tcp, Kind(),
        [](Fbb &b) { return link::CreateResetActiveTcpCommand(b, Attribution(b)).Union(); }, std::nullopt);
  // Routed: the reset waits on its line meanwhile.
  ASSERT_TRUE(gate.Entered());
  const auto calls = host.CallsOf(link::Command::reset_active_tcp);
  ASSERT_EQ(calls.size(), 1U);
  EXPECT_EQ(calls.front().lane, Lane::kPlanning);
  gate.Open();
  static_cast<void>(Expect(170U, Frame::kResult));
  EXPECT_EQ(host.scene_reloads.load(), 0);
}

TEST_F(Bench, VerifiedSceneReloadClearsPerceptionBeforeTheTcpServiceReturns) {
  Gate gate;
  host.reset_active_tcp_gate = &gate;
  Route(170U, Row::run_reset_active_tcp, Kind(),
        [](Fbb &b) { return link::CreateResetActiveTcpCommand(b, Attribution(b), true).Union(); }, std::nullopt);
  ASSERT_TRUE(gate.Entered());
  EXPECT_EQ(host.scene_reloads.load(), 1);
  gate.Open();
  static_cast<void>(Expect(170U, Frame::kResult));
  EXPECT_EQ(host.scene_reloads.load(), 1);
}

TEST_F(Bench, OpenRunRechecksReferencedDevicesBeforeOpeningRoutes) {
  Route(420U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  Expect(420U, Frame::kAccepted);
  Expect(420U, Frame::kResult);
  const auto answered = host.answered_runs.size();
  auto camera = std::make_shared<PendingExchange>();
  auto scale = std::make_shared<PendingExchange>();
  host.devices.emplace("camera", camera);
  host.devices.emplace("scale", scale);
  host.exchanges.emplace_back().component_id = "camera";
  Route(421U, Row::run_open_run, Kind(), OpenRun(), std::nullopt);
  const auto refused = Expect(421U, Frame::kRefusal);
  ASSERT_TRUE(refused.verified);
  EXPECT_EQ(refused.code, "component_not_ready");
  ASSERT_NE(refused.error(), nullptr);
  const auto *details = refused.error()->details_as_component_action();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(Str(details->component_id()), "camera");
  EXPECT_EQ(Str(details->effect()), "none");
  EXPECT_EQ(host.answered_runs.size(), answered);
  Route(422U, Row::target_submit, Robot(), Submit(422U));
  EXPECT_EQ(Refused(422U), "engine_link_capacity_exceeded");

  // The live description now covers. This capture check is scoped to the
  // Program bindings. The Manager's earlier cell readiness gate is separate.
  camera->ready = true;
  Route(423U, Row::run_open_run, Kind(), OpenRun(), std::nullopt);
  const auto opened = Expect(423U, Frame::kResult);
  EXPECT_EQ(opened.result_arm(), link::L1Result::run_open_run);
  EXPECT_EQ(host.answered_runs.size(), answered + 1U);
}

TEST(ExchangeReadiness, MissingRetiredAndLostDevicesAreRefused) {
  std::vector<core::ProgramDataExchangeBindingDTO> bindings(2U);
  bindings[0].component_id = "camera";
  bindings[1].component_id = "scale";
  ExchangeDevices devices;
  auto camera = std::make_shared<PendingExchange>();
  camera->ready = true;
  devices.emplace("camera", camera);
  EXPECT_TRUE(CheckExchangeReadiness(bindings, devices));
  auto scale = std::make_shared<PendingExchange>();
  devices.emplace("scale", scale);
  scale->ready = true;
  EXPECT_FALSE(CheckExchangeReadiness(bindings, devices));
  scale->ready = false;
  EXPECT_TRUE(CheckExchangeReadiness(bindings, devices));
  scale.reset();
  EXPECT_TRUE(CheckExchangeReadiness(bindings, devices));
  EXPECT_FALSE(CheckExchangeReadiness({}, devices));
}

TEST_F(Bench, ExchangeHoldAndCancelKeepTheRealCompletion) {
  host.device = std::make_shared<PendingExchange>();
  const Target camera{"camera", std::nullopt};
  Route(400U, Row::data_exchange_exchange, camera, ExchangeRequest());
  ASSERT_TRUE(host.device->completion);
  EXPECT_FALSE(host.device->stopped_before_start);
  Route(402U, Row::data_exchange_cancel, {"scale", std::nullopt}, Cancel(400U));
  EXPECT_EQ(CancelOutcome(402U, link::L1Result::data_exchange_cancel), link::CancelOutcome::already_ended);
  EXPECT_FALSE(host.device->cancel.stop_requested());
  host.node_held = true;
  EXPECT_FALSE(elements_.Pump());
  EXPECT_TRUE(host.device->cancel.stop_requested());
  Route(401U, Row::data_exchange_cancel, camera, Cancel(400U));
  EXPECT_EQ(CancelOutcome(401U, link::L1Result::data_exchange_cancel), link::CancelOutcome::cancelling);
  EXPECT_TRUE(link.Silent(400U));
  host.device->Complete();
  ASSERT_TRUE(elements_.Pump());
  const auto ended = Expect(400U, Frame::kResult);
  ASSERT_TRUE(ended.verified);
  const auto *result = ended.Result<link::DataExchangeResult>(link::L1Result::data_exchange_exchange);
  ASSERT_NE(result, nullptr);
  EXPECT_EQ(result->outcome(), link::DataExchangeOutcome::completed);
  EXPECT_FALSE(result->stop_requested());
  ASSERT_EQ(result->outputs()->size(), 1U);
  EXPECT_EQ(result->outputs()->Get(0)->bool_value(), true);
  EXPECT_FALSE(elements_.Pump());
  EXPECT_TRUE(link.Silent(400U));
}

TEST_F(Bench, ExchangeHeldBeforeDispatchCarriesStopCause) {
  host.device = std::make_shared<PendingExchange>();
  host.node_held = true;
  Route(410U, Row::data_exchange_exchange, {"camera", std::nullopt}, ExchangeRequest());
  ASSERT_TRUE(host.device->completion);
  EXPECT_TRUE(host.device->stopped_before_start);
  host.device->Cancelled(true, core::MakeError("node_request_interrupted", core::ErrorReason::request_interrupted));
  ASSERT_TRUE(elements_.Pump());
  const auto ended = Expect(410U, Frame::kResult);
  ASSERT_TRUE(ended.verified);
  const auto *result = ended.Result<link::DataExchangeResult>(link::L1Result::data_exchange_exchange);
  ASSERT_NE(result, nullptr);
  EXPECT_EQ(result->outcome(), link::DataExchangeOutcome::cancelled);
  EXPECT_TRUE(result->stop_requested());
  ASSERT_NE(result->error(), nullptr);
  EXPECT_EQ(Str(result->error()->code()), "node_request_interrupted");
}

TEST_F(Bench, ExchangeLateCompletionAfterCloseDropsTheOutputs) {
  host.device = std::make_shared<PendingExchange>();
  Route(410U, Row::data_exchange_exchange, {"camera", std::nullopt}, ExchangeRequest());
  ASSERT_TRUE(host.device->completion);
  EXPECT_FALSE(host.device->stopped_before_start);
  Route(411U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  Expect(411U, Frame::kAccepted);
  Expect(411U, Frame::kResult);
  EXPECT_TRUE(host.device->cancel.stop_requested());
  EXPECT_TRUE(link.Silent(410U));
  host.device->Complete();
  ASSERT_TRUE(elements_.Pump());
  const auto ended = Expect(410U, Frame::kResult);
  ASSERT_TRUE(ended.verified);
  const auto *result = ended.Result<link::DataExchangeResult>(link::L1Result::data_exchange_exchange);
  ASSERT_NE(result, nullptr);
  EXPECT_EQ(result->outcome(), link::DataExchangeOutcome::completed);
  EXPECT_EQ(result->outputs()->size(), 0U);
}

TEST_F(Bench, PneumaticCommandIsOneRequestInItsOrder) {
  // Pneumatic, idle | gripper_command: valves in order on their device line,
  // required inputs, the logical position, the dwell still to run (O17), a
  // Close's grasp evidence; one result.
  host.plan = TwoValvesOneInput(true);
  Route(100U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::close, 0.25));
  const auto accepted = Expect(100U, Frame::kAccepted);
  const auto *valves = accepted.Accepted<link::GripperCommandAccepted>(link::L1Accepted::target_gripper_command);
  ASSERT_NE(valves, nullptr);
  EXPECT_EQ(valves->valves(), 2U);
  const auto result = Expect(100U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::succeeded);
  EXPECT_EQ(value->valves_written(), 2U);
  EXPECT_EQ(value->inputs_confirmed(), true);
  EXPECT_EQ(value->grasp_confirmed(), true);
  EXPECT_EQ(value->position(), link::PneumaticPosition::close);
  EXPECT_EQ(host.Valves(), (std::vector<std::string>{"io1/close_valve=0", "io1/open_valve=1", kLogical}));
  // The input confirmation's deadline is the remaining dwell, kept by the
  // input wait itself: no dwell (and no timer) of its own.
  EXPECT_TRUE(host.dwells.empty());
  ASSERT_EQ(host.input_deadlines.size(), 1U);
  EXPECT_TRUE(host.input_deadlines.front().has_value());
}

TEST_F(Bench, AnInputUnconfirmedAtTheDwellsDeadlineFailsTyped) {
  // Pneumatic, required input never reaches its level | the remaining dwell
  // ends: `io_wait_timeout`, the logical position is not recorded; the
  // deadline is the wait's own (no timer thread, no host dwell).
  host.plan = TwoValvesOneInput(false);
  host.inputs_wait_for_cancel = true;
  const auto sent = std::chrono::steady_clock::now();
  Route(128U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.05));
  Expect(128U, Frame::kAccepted);
  const auto result = Expect(128U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::failed);
  EXPECT_EQ(value->inputs_confirmed(), false);
  ASSERT_NE(value->error(), nullptr);
  EXPECT_EQ(Str(value->error()->code()), "io_wait_timeout");
  EXPECT_TRUE(host.dwells.empty());
  ASSERT_EQ(host.input_deadlines.size(), 1U);
  ASSERT_TRUE(host.input_deadlines.front().has_value());
  EXPECT_GE(*host.input_deadlines.front(), sent + std::chrono::milliseconds(50));
  EXPECT_EQ(host.Valves(), (std::vector<std::string>{"io1/close_valve=0", "io1/open_valve=1"}));
}

TEST_F(Bench, PneumaticCloseWithoutGraspEvidenceFailsTyped) {
  host.plan = TwoValvesOneInput(true);
  host.grasp_evidence_value = false;
  Route(110U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::close, 0.0));
  Expect(110U, Frame::kAccepted);
  const auto result = Expect(110U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::failed);
  EXPECT_EQ(value->grasp_confirmed(), false);
  ASSERT_NE(value->error(), nullptr);
  EXPECT_EQ(Str(value->error()->code()), "grasp_not_confirmed");
}

TEST_F(Bench, ACancelDuringTheValvesLetsThemCompleteThenEndsTheInputWait) {
  // Pneumatic, command in progress | Stop (the engine's cancel): the valves
  // already being written complete (no Stop between two valves); the input
  // wait ends; the result follows the confirmed cancel.
  host.plan = TwoValvesOneInput(false);
  host.inputs_wait_for_cancel = true;
  Gate gate;
  host.valve_gate = &gate;
  Route(120U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Expect(120U, Frame::kAccepted);
  ASSERT_TRUE(gate.Entered());
  Route(121U, Row::target_cancel, Gripper(), Cancel(120U));
  EXPECT_EQ(CancelOutcome(121U, link::L1Result::target_cancel), link::CancelOutcome::cancelling);
  gate.Open();
  const auto result = Expect(120U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::interrupted);
  EXPECT_EQ(value->valves_written(), 2U);
  // No logical position was recorded, no dwell ran.
  EXPECT_EQ(host.Valves().size(), 2U);
  EXPECT_TRUE(host.dwells.empty());
}

TEST_F(Bench, AStopHoldingTheNodeEndsTheDwellAsTheCancelDoes) {
  // Contract §5.2 row 3: a Stop covering the node (the Kernel's scope holds
  // it) cancels the command at the element on the Kernel's change, as the
  // engine's cancel does: the dwell ends, nothing more is written, the
  // result is `interrupted` (the engine resumes the remainder, O17).
  host.plan = TwoValvesOneInput(false);
  host.plan.inputs.clear();
  host.dwell_waits_for_cancel = true;
  Route(125U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 5.0));
  Expect(125U, Frame::kAccepted);
  ASSERT_TRUE(host.Dwelling());
  static_cast<void>(elements_.Pump());  // a change that holds nothing
  EXPECT_TRUE(link.Silent(125U));
  host.node_held = true;
  static_cast<void>(elements_.Pump());  // the Stop's hold
  const auto result = Expect(125U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::interrupted);
  EXPECT_EQ(value->valves_written(), 2U);
  EXPECT_EQ(host.Valves().size(), 2U);  // no logical position
}

TEST_F(Bench, AStopBeforeTheFirstValvePreventsTheSend) {
  // Pneumatic, accepted, no valve sent | Stop (OD-434; the hold came before
  // the ends thread could see the command, so the line checks once after
  // keeping it): the Stop prevents the send, nothing is written, the result
  // is `interrupted` with `valves_written` 0 (the engine counts no dwell).
  host.plan = TwoValvesOneInput(false);
  host.inputs_wait_for_cancel = true;
  host.node_held = true;
  Route(126U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 2.0));
  Expect(126U, Frame::kAccepted);
  const auto result = Expect(126U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::interrupted);
  EXPECT_EQ(value->valves_written(), 0U);
  EXPECT_TRUE(host.Valves().empty());
  EXPECT_TRUE(host.dwells.empty());
}

TEST_F(Bench, AStopAfterTheFirstValveLetsTheSequenceComplete) {
  // Pneumatic, first valve sent | Stop holding the node (OD-434): no Stop
  // between two valves, so both are written; then the input wait ends and
  // the result is `interrupted` (the engine resumes the dwell, O17).
  host.plan = TwoValvesOneInput(false);
  host.inputs_wait_for_cancel = true;
  Gate gate;
  host.valve_gate = &gate;
  Route(127U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Expect(127U, Frame::kAccepted);
  ASSERT_TRUE(gate.Entered());
  host.node_held = true;
  static_cast<void>(elements_.Pump());  // the Stop's hold
  gate.Open();
  const auto result = Expect(127U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::interrupted);
  EXPECT_EQ(value->valves_written(), 2U);
  EXPECT_EQ(value->inputs_confirmed(), false);
  EXPECT_EQ(host.Valves(), (std::vector<std::string>{"io1/close_valve=0", "io1/open_valve=1"}));
}

// OD-450: the Kernel retires the completed logical operation itself; the
// command succeeds on its result and the host sends nothing more.
TEST_F(Bench, PneumaticCompletedLogicalPositionSucceeds) {
  host.plan = TwoValvesOneInput(false);
  Route(160U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Expect(160U, Frame::kAccepted);
  const auto result = Expect(160U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::succeeded);
  EXPECT_FALSE(value->grasp_confirmed().has_value());  // no grasp policy
  EXPECT_TRUE(host.Calls().empty());                   // no today's command sent
}

// D22, OD-450: every failure of the logical operation keeps its typed
// cause (the host's typed end of the logical record); an interrupted one is
// `interrupted`; a failure without a code carries no error.
TEST_F(Bench, PneumaticLogicalFailureKeepsItsTypedCause) {
  host.plan = TwoValvesOneInput(false);
  host.logical_end = LogicalPositionEnd{
      link::MotionOutcome::failed,
      core::MakeError("execution_aborted", core::ErrorReason::pneumatic_delivery_not_confirmed)};
  Route(170U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Expect(170U, Frame::kAccepted);
  const auto failed = Expect(170U, Frame::kResult);
  const auto *value = failed.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::failed);
  ASSERT_NE(value->error(), nullptr);
  EXPECT_EQ(Str(value->error()->code()), "execution_aborted");
  EXPECT_EQ(value->error()->reason(), link::ErrorReason::pneumatic_delivery_not_confirmed);
  EXPECT_NE(value->error()->details_as_execution_abort(), nullptr);

  host.logical_end = LogicalPositionEnd{link::MotionOutcome::interrupted, std::nullopt};
  Route(171U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Expect(171U, Frame::kAccepted);
  const auto interrupted = Expect(171U, Frame::kResult);
  const auto *stopped = interrupted.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(stopped, nullptr);
  EXPECT_EQ(stopped->outcome(), link::GripperCommandOutcome::interrupted);
  EXPECT_EQ(stopped->error(), nullptr);

  host.logical_end = LogicalPositionEnd{link::MotionOutcome::failed, Error("")};
  Route(172U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Expect(172U, Frame::kAccepted);
  const auto uncoded = Expect(172U, Frame::kResult);
  const auto *bare = uncoded.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(bare, nullptr);
  EXPECT_EQ(bare->outcome(), link::GripperCommandOutcome::failed);
  EXPECT_EQ(bare->error(), nullptr);
}

TEST_F(Bench, AnotherNodesCommandFollowsInSendOrderAndALatchedCellRefuses) {
  // Pneumatic, command in progress | gripper_command from another node:
  // applied after it. Cell latched | command: the write's typed refusal.
  host.plan = TwoValvesOneInput(false);
  Route(130U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Route(131U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::close, 0.0), "n2");
  Expect(130U, Frame::kAccepted);
  Expect(130U, Frame::kResult);
  Expect(131U, Frame::kAccepted);
  Expect(131U, Frame::kResult);
  const auto order = link.Order();
  EXPECT_LT(std::find(order.begin(), order.end(), 130U), std::find(order.begin(), order.end(), 131U));
  // A latch arriving mid-command: the next valve write's typed refusal is
  // the command's typed result.
  host.valve_refusal = Error("cell_latched");
  Route(132U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Expect(132U, Frame::kAccepted);
  const auto result = Expect(132U, Frame::kResult);
  const auto *value = result.Result<link::GripperCommandResult>(link::L1Result::target_gripper_command);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->outcome(), link::GripperCommandOutcome::failed);
  ASSERT_NE(value->error(), nullptr);
  EXPECT_EQ(Str(value->error()->code()), "cell_latched");
  // Latched before: refused at admission, as io.set_output, nothing written.
  const auto written = host.Valves().size();
  host.admission_refusal = Error("cell_latched");
  Route(133U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  EXPECT_EQ(Refused(133U), "cell_latched");
  EXPECT_EQ(host.Valves().size(), written);
}

// ---------------------------------------------------------------------------
// §5.3 I/O device

TEST_F(Bench, IoWritesOnTheDeviceLineReadsAtOnceWatchesKeptUntilReleased) {
  // Idle | Write: on its line, the device's real result (today's call).
  Route(140U, Row::io_set_io_output, Io());
  const auto written = Expect(140U, Frame::kResult);
  const auto *write = written.Result<link::SetIoOutputReply>(link::L1Result::io_set_io_output);
  ASSERT_NE(write, nullptr);
  EXPECT_EQ(write->result()->outcome(), link::ActionOutcome::succeeded);
  EXPECT_EQ(host.Calls().back().command, link::Command::set_io_output);
  EXPECT_EQ(host.Calls().back().lane, Lane::kStableKernel);
  // Any | Read: at once, never behind a write; the io_signal observation.
  Route(141U, Row::io_query_target, Io(), IoQuery());
  const auto read = Expect(141U, Frame::kResult);
  const auto *observed = read.Result<link::IoQueryTargetResult>(link::L1Result::io_query_target);
  ASSERT_NE(observed, nullptr);
  const auto *signal = observed->target_observation_as_io_signal();
  ASSERT_NE(signal, nullptr);
  EXPECT_EQ(signal->value()->value(), true);
  EXPECT_EQ(Str(signal->signal()->signal_name()), "part_present");
  // Cell latched | Write: today's typed refusal.
  host.refusals[link::Command::set_io_output] = Error("cell_latched");
  Route(142U, Row::io_set_io_output, Io());
  EXPECT_EQ(Refused(142U), "cell_latched");
  host.refusals.erase(link::Command::set_io_output);
  // Any | Watch level or edge: registered (today's register_io_watch with
  // the request's trigger), F1 bound; Release: a match already met is the
  // watch's result, before the release's.
  Route(143U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::edge));
  const auto accepted = Expect(143U, Frame::kAccepted);
  const auto *registered = accepted.Accepted<link::RegisterIoWatchAccepted>(link::L1Accepted::io_register_io_watch);
  ASSERT_NE(registered, nullptr);
  EXPECT_EQ(Str(registered->registration()->registration_id()), "1");
  EXPECT_EQ(registered->mock_simulation(), nullptr);
  EXPECT_FALSE(registered->matched_when_armed());
  const auto watch = host.CallsOf(link::Command::register_io_watch);
  ASSERT_EQ(watch.size(), 1U);
  EXPECT_EQ(watch.front().at("trigger"), "edge");
  EXPECT_EQ(watch.front().at("signal_name"), "part_present");
  {
    const std::lock_guard lock(facts.mutex);
    EXPECT_EQ(facts.watches, std::vector<std::uint64_t>{143U});
  }
  host.io_watch_met = engine_facts::WatchMet(core::IoWatchResultDTO{core::IoWatchState::kMatched, {}, {}});
  Route(144U, Row::io_release_io_watch, Io(), ReleaseWatch("1", "1"));
  const auto ended = Expect(143U, Frame::kResult);
  const auto *end = ended.Result<link::RegisterIoWatchResult>(link::L1Result::io_register_io_watch);
  ASSERT_NE(end, nullptr);
  EXPECT_EQ(end->outcome(), link::WatchOutcome::matched);
  EXPECT_EQ(end->released_by(), link::WatchReleasedBy::release_io_watch);
  const auto released = Expect(144U, Frame::kResult);
  EXPECT_NE(released.Result<link::ReleaseIoWatchResult>(link::L1Result::io_release_io_watch), nullptr);
  const auto release = host.CallsOf(link::Command::release_io_watch);
  ASSERT_EQ(release.size(), 1U);  // released at the source once
  EXPECT_EQ(release.front().at("registration_id"), "1");
  const auto order = link.Order();
  EXPECT_LT(std::find(order.begin(), order.end(), 143U), std::find(order.begin(), order.end(), 144U));
  // A release of a registration nothing keeps any more: today's release.
  Route(145U, Row::io_release_io_watch, Io(), ReleaseWatch("1", "9"));
  Expect(145U, Frame::kResult);
  EXPECT_EQ(host.CallsOf(link::Command::release_io_watch).back().at("registration_id"), "9");
}

TEST_F(Bench, IoAThirdOutstandingWriteOfOneNodeStallsTheDevice) {
  // Two writes in flight | a third of the same writing node: refused
  // `io_device_stalled` (O10).
  Gate gate;
  host.valve_gate = &gate;
  host.plan = TwoValvesOneInput(false);
  // The pneumatic command's valve is this node's first write, held on the
  // device line; the node's next write queues; a third is refused.
  Route(150U, Row::target_gripper_command, Gripper(), GripperCommand(link::PneumaticPosition::open, 0.0));
  Expect(150U, Frame::kAccepted);
  ASSERT_TRUE(gate.Entered());
  Route(151U, Row::io_set_io_output, Io());
  Route(152U, Row::io_set_io_output, Io());
  EXPECT_EQ(Refused(152U), "io_device_stalled");
  EXPECT_GE(log.At("stalled io1"), 0);
  gate.Open();
  Expect(150U, Frame::kResult);
  Expect(151U, Frame::kResult);
}

TEST_F(Bench, AWatchsInputScriptStartsBeforeItAndEndsWithIt) {
  // O4 (contract §3.1 `io.*`): the Mock lane's input script riding with a
  // registration is started as today's start_mock_io_node_simulation before
  // the registration; its acknowledgement is the accepted answer's typed
  // `mock_simulation`; the script ends (END, the start's occurrence) once the
  // watch has its result.
  Route(146U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::level, true));
  const auto accepted = Expect(146U, Frame::kAccepted);
  const auto *registered = accepted.Accepted<link::RegisterIoWatchAccepted>(link::L1Accepted::io_register_io_watch);
  ASSERT_NE(registered, nullptr);
  ASSERT_NE(registered->mock_simulation(), nullptr);
  EXPECT_EQ(Str(registered->mock_simulation()->started_at_ns()), "123");
  auto calls = host.Calls();
  ASSERT_EQ(calls.size(), 2U);
  EXPECT_EQ(calls[0].command, link::Command::start_mock_io_node_simulation);
  EXPECT_EQ(calls[0].at("node_instance_id"), "n1");
  EXPECT_EQ(calls[1].command, link::Command::register_io_watch);
  Route(147U, Row::io_cancel, Io(), Cancel(146U));
  const auto ended = Expect(146U, Frame::kResult);
  const auto *end = ended.Result<link::RegisterIoWatchResult>(link::L1Result::io_register_io_watch);
  ASSERT_NE(end, nullptr);
  EXPECT_EQ(end->outcome(), link::WatchOutcome::interrupted);
  EXPECT_EQ(end->released_by(), link::WatchReleasedBy::cancel);
  EXPECT_EQ(CancelOutcome(147U, link::L1Result::io_cancel), link::CancelOutcome::cancelling);
  EXPECT_EQ(host.CallsOf(link::Command::end_mock_io_node_simulation).size(), 1U);
  // A refused START refuses the request `mock_simulation_refused`, the
  // start's refusal its cause (no details, OD-547 (3)); nothing registered.
  auto start_refusal = core::MakeError("io_mock_input_invalid", core::ErrorReason::tool_unknown);
  core::DetailsOf<link::ErrorDetailsIoSignalT>(start_refusal)->signal_name = "part_present";
  host.refusals[link::Command::start_mock_io_node_simulation] = start_refusal;
  Route(148U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::level, true));
  const auto refused = Expect(148U, Frame::kRefusal);
  EXPECT_EQ(refused.code, "mock_simulation_refused");
  ASSERT_NE(refused.error(), nullptr);
  const auto *cause = refused.error()->cause();
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(Str(cause->code()), "io_mock_input_invalid");
  EXPECT_EQ(cause->reason(), link::ErrorReason::tool_unknown);
  EXPECT_EQ(host.CallsOf(link::Command::register_io_watch).size(), 1U);
  // A refused registration ends the started script at once.
  host.refusals.erase(link::Command::start_mock_io_node_simulation);
  host.refusals[link::Command::register_io_watch] = Error("io_watch_capacity_exceeded");
  Route(149U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::level, true));
  const auto after_start = Expect(149U, Frame::kRefusal);
  EXPECT_EQ(after_start.code, "io_watch_capacity_exceeded");
  // BATCH-050-ROWS-2 B1 (OD-499 (59)): the acknowledged START rides once on
  // the refusal's result frame, whatever the refusal's code.
  const auto *refusal_frame = after_start.root()->message_as_result();
  ASSERT_NE(refusal_frame, nullptr);
  ASSERT_NE(refusal_frame->mock_simulation(), nullptr);
  EXPECT_EQ(Str(refusal_frame->mock_simulation()->started_at_ns()), "123");
  EXPECT_EQ(host.CallsOf(link::Command::end_mock_io_node_simulation).size(), 2U);
  // A refusal of a request that started no script carries none.
  Route(150U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::level));
  const auto unscripted = Expect(150U, Frame::kRefusal);
  ASSERT_NE(unscripted.root()->message_as_result(), nullptr);
  EXPECT_EQ(unscripted.root()->message_as_result()->mock_simulation(), nullptr);
}

// OD-673: the Kernel's "matched when armed" (decided at its registration)
// rides on the watch's `accepted` as it is; the match itself still comes as
// the watch's fact and result.
TEST_F(Bench, AWatchMatchedWhenArmedSaysSoOnItsAccepted) {
  host.watch_matched_when_armed = true;
  Route(250U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::level));
  const auto armed = Expect(250U, Frame::kAccepted);
  const auto *registered = armed.Accepted<link::RegisterIoWatchAccepted>(link::L1Accepted::io_register_io_watch);
  ASSERT_NE(registered, nullptr);
  EXPECT_TRUE(registered->matched_when_armed());
  host.watch_matched_when_armed = false;
  Route(251U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::level));
  const auto later = Expect(251U, Frame::kAccepted);
  const auto *pending = later.Accepted<link::RegisterIoWatchAccepted>(link::L1Accepted::io_register_io_watch);
  ASSERT_NE(pending, nullptr);
  EXPECT_FALSE(pending->matched_when_armed());
}

TEST_F(Bench, AReleaseKeepingTheScriptHandsItToTheSameAttemptsNextWatch) {
  // OD-423: a release before the same attempt registers its watch again (a
  // Halt's resume) keeps the attempt's running script; the next watch of
  // that attempt adopts it; the run's close ends it.
  Route(240U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::level, true));
  Expect(240U, Frame::kAccepted);
  Route(241U, Row::io_release_io_watch, Io(), ReleaseWatch("1", "1", true), std::nullopt);
  Expect(240U, Frame::kResult);
  Expect(241U, Frame::kResult);
  EXPECT_TRUE(host.CallsOf(link::Command::end_mock_io_node_simulation).empty());
  Route(242U, Row::io_register_io_watch, Io(), RegisterWatch());
  Expect(242U, Frame::kAccepted);
  EXPECT_EQ(host.CallsOf(link::Command::start_mock_io_node_simulation).size(), 1U);
  Route(243U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  Expect(243U, Frame::kAccepted);
  Expect(242U, Frame::kResult);
  Expect(243U, Frame::kResult);
  EXPECT_EQ(host.CallsOf(link::Command::end_mock_io_node_simulation).size(), 1U);
}

// ---------------------------------------------------------------------------
// §5.4 Rules

TEST_F(Bench, RulesActivationTodayAndStateWatchesLevelOrEdge) {
  Route(160U, Row::rules_set_rule_active, Kind(), [](Fbb &b) {
    return link::CreateSetRuleActiveCommand(b, b.CreateString("door"), true).Union();
  });
  const auto set = Expect(160U, Frame::kResult);
  EXPECT_NE(set.Result<link::SetRuleActiveReply>(link::L1Result::rules_set_rule_active), nullptr);
  Route(161U, Row::rules_reset_rule_activation, Kind());
  const auto reset = Expect(161U, Frame::kResult);
  EXPECT_NE(reset.Result<link::ResetRuleActivationReply>(link::L1Result::rules_reset_rule_activation), nullptr);
  // watch_value on interrupt_state.<rule>: kept when met (F1); a short trip
  // is caught at the source.
  Route(162U, Row::rules_watch_value, Kind(),
        WatchValue("interrupt_state.door", link::ComparisonOperator::eq, "tripped", link::WatchTrigger::edge));
  const auto accepted = Expect(162U, Frame::kAccepted);
  const auto *watch = accepted.Accepted<link::WatchValueAccepted>(link::L1Accepted::rules_watch_value);
  ASSERT_NE(watch, nullptr);
  EXPECT_EQ(watch->watch_id(), 5U);
  auto watches = host.RuleWatches();
  ASSERT_EQ(watches.size(), 1U);
  EXPECT_EQ(watches.back().rule, "door");
  EXPECT_EQ(watches.back().expected, core::IoGlobalRuleState::kTripped);
  EXPECT_TRUE(watches.back().edge);
  EXPECT_FALSE(watches.back().not_equal);
  // Ended by its cancel: matched (met first) or interrupted.
  {
    core::IoRuleStateFactDTO met{core::InterruptPolicyId("door")};
    met.state = core::IoGlobalRuleState::kTripped;
    met.sequence = 3U;
    host.rule_watch_met = engine_facts::WatchMet(std::move(met));
  }
  Route(163U, Row::rules_cancel, Kind(), Cancel(162U));
  const auto ended = Expect(162U, Frame::kResult);
  const auto *end = ended.Result<link::WatchValueResult>(link::L1Result::rules_watch_value);
  ASSERT_NE(end, nullptr);
  EXPECT_EQ(end->outcome(), link::WatchOutcome::matched);
  EXPECT_EQ(end->released_by(), link::WatchReleasedBy::cancel);
  ASSERT_NE(end->matched(), nullptr);
  EXPECT_EQ(Str(end->matched()->rule_id()), "door");
  EXPECT_EQ(end->matched()->state(), link::RuleState::tripped);
  EXPECT_EQ(CancelOutcome(163U, link::L1Result::rules_cancel), link::CancelOutcome::cancelling);
  EXPECT_EQ(host.released_rule_watches, std::vector<std::uint64_t>{5U});
  // `!=` as Wait for value has it on a string key.
  Route(164U, Row::rules_watch_value, Kind(), WatchValue("interrupt_state.door", link::ComparisonOperator::ne, "tripped"));
  Expect(164U, Frame::kAccepted);
  EXPECT_TRUE(host.RuleWatches().back().not_equal);
  EXPECT_FALSE(host.RuleWatches().back().edge);
  // What Wait for value refuses on a string key: an ordering operator, a
  // tolerance, a value that is no text.
  Route(165U, Row::rules_watch_value, Kind(), WatchValue("interrupt_state.door", link::ComparisonOperator::lt, "tripped"));
  EXPECT_EQ(Refused(165U), "watch_value_condition_unsupported");
  Route(166U, Row::rules_watch_value, Kind(),
        WatchValue("interrupt_state.door", link::ComparisonOperator::eq, "tripped", link::WatchTrigger::level, 0.5));
  EXPECT_EQ(Refused(166U), "watch_value_condition_unsupported");
  Route(167U, Row::rules_watch_value, Kind(), WatchValue("interrupt_state.door", link::ComparisonOperator::eq, nullptr));
  EXPECT_EQ(Refused(167U), "watch_value_condition_unsupported");
  // A key that is no rule state.
  Route(168U, Row::rules_watch_value, Kind(), WatchValue("part_count", link::ComparisonOperator::eq, "tripped"));
  EXPECT_EQ(Refused(168U), "execution_command_invalid");
  // A value that is no rule state is registered as today compares it.
  Route(169U, Row::rules_watch_value, Kind(), WatchValue("interrupt_state.door", link::ComparisonOperator::eq, "open"));
  Expect(169U, Frame::kAccepted);
  EXPECT_EQ(host.RuleWatches().back().expected, core::IoGlobalRuleState::kUnknown);
  EXPECT_EQ(host.RuleWatches().size(), 3U);
}

// ---------------------------------------------------------------------------
// §5.5 Program values

TEST_F(Bench, ValuesInSequenceOrderAndASourceNotReadyWaitsForItsFact) {
  Route(170U, Row::values_publish_program_bbkeys, Kind(), Publish("1"));
  Route(171U, Row::values_publish_program_bbkeys, Kind(), Publish("2"));
  const auto first = Expect(170U, Frame::kResult);
  EXPECT_NE(first.Result<link::PublishProgramBbkeysReply>(link::L1Result::values_publish_program_bbkeys), nullptr);
  Expect(171U, Frame::kResult);
  const auto calls = host.CallsOf(link::Command::publish_program_bbkeys);
  ASSERT_EQ(calls.size(), 2U);
  EXPECT_EQ(calls[0].at("message_sequence"), "1");
  EXPECT_EQ(calls[1].at("message_sequence"), "2");
  // Source not ready | baseline frame: refused; the source stays pending
  // (O20), noted before the refusal.
  host.refusals[link::Command::publish_program_bbkeys] = Error("bb_source_not_ready");
  Route(172U, Row::values_publish_program_bbkeys, Kind(), Publish("3"));
  EXPECT_EQ(Refused(172U), "bb_source_not_ready");
  const std::lock_guard lock(facts.mutex);
  EXPECT_EQ(facts.pending_sources, std::vector<std::uint64_t>{kRun});
}

// O20: the run-less source between runs (no run in the request) is noted
// pending too, as run 0.
TEST_F(Bench, ARunLessSourceNotReadyIsNotedAsRunZero) {
  host.refusals[link::Command::publish_program_bbkeys] = Error("bb_source_not_ready");
  Route(173U, Row::values_publish_program_bbkeys, Kind(), Publish("1"), std::nullopt, std::nullopt);
  EXPECT_EQ(Refused(173U), "bb_source_not_ready");
  const std::lock_guard lock(facts.mutex);
  EXPECT_EQ(facts.pending_sources, std::vector<std::uint64_t>{0U});
}

// ---------------------------------------------------------------------------
// §5.7 Planner

TEST_F(Bench, PlanningJobsAreAcceptedThenTheirResultIsPushed) {
  Route(180U, Row::planner_plan_pick, Kind());
  const auto accepted = Expect(180U, Frame::kAccepted);
  const auto *job = accepted.Accepted<link::PlanningJobAccepted>(link::L1Accepted::planner_plan_pick);
  ASSERT_NE(job, nullptr);
  EXPECT_EQ(Str(job->planning_job()->job_id()), "pick-1");
  EXPECT_EQ(job->planning_job()->state(), link::PlanningJobState::accepted);
  const auto result = Expect(180U, Frame::kResult);
  const auto *done = result.Result<link::PlanningJobResult>(link::L1Result::planner_plan_pick);
  ASSERT_NE(done, nullptr);
  EXPECT_EQ(done->planning_job()->state(), link::PlanningJobState::done);
  const std::lock_guard lock(facts.mutex);
  EXPECT_EQ(facts.jobs, std::vector<std::string>{"pick-1"});
}

TEST_F(Bench, PlanningCancelSendsTheAcceptedJobIdToTheStableKernel) {
  auto &gate = host.planning_gate.emplace();
  Route(181U, Row::planner_plan_pick, Kind());
  Expect(181U, Frame::kAccepted);
  EXPECT_TRUE(gate.Entered());
  Route(182U, Row::planner_cancel, Kind(), Cancel(181U));
  EXPECT_EQ(CancelOutcome(182U, link::L1Result::planner_cancel), link::CancelOutcome::cancelling);
  gate.Open();
  Expect(181U, Frame::kResult);

  const auto calls = host.Calls();
  ASSERT_EQ(calls.size(), 1U);
  EXPECT_EQ(calls.front().command, link::Command::cancel_planning_job);
  EXPECT_EQ(calls.front().lane, Lane::kStableKernel);
  EXPECT_EQ(calls.front().at("job_id"), "pick-1");
}

// ---------------------------------------------------------------------------
// §5.8 Run scope

TEST_F(Bench, RunScopeOpenCloseAndTodaysRunCommands) {
  // Held | Run/Resume, Frozen | release_halt: today's commands, the
  // composition at once by try_lock.
  Route(190U, Row::run_release_program_selection, Kind(), {}, std::nullopt);
  Expect(190U, Frame::kResult);
  EXPECT_EQ(host.Calls().back().lane, Lane::kComposition);
  host.refusals[link::Command::release_program_selection] =
      Error("program_selection_revision_stale");  // revision moved
  Route(191U, Row::run_release_program_selection, Kind(), {}, std::nullopt);
  EXPECT_EQ(Refused(191U), "program_selection_revision_stale");
  // Any | stop_program_run: applied on arrival, the Stop path.
  ASSERT_EQ(UrgentStop(192U, Row::run_stop_program_run, link::Command::stop_program_run, StopProgramRun()), 9U);
  EXPECT_EQ(host.Calls().back().lane, Lane::kStableKernel);
  // Any | close_run: everything of the run released, then its result; a
  // later request of the run is refused at its capacity.
  Route(193U, Row::io_register_io_watch, Io(), RegisterWatch());
  Expect(193U, Frame::kAccepted);
  host.close_run_busy = true;
  Route(194U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  const auto announced = Expect(194U, Frame::kAccepted);
  EXPECT_EQ(announced.accepted_arm(), link::L1Accepted::run_close_run);
  EXPECT_EQ(Refused(194U), "apply_in_progress");
  EXPECT_EQ(log.At("remove_frame_slots " + std::to_string(engine_facts::RunFrameSlots(kRouteCapacity))), -1);
  host.close_run_busy = false;
  Route(195U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  Expect(195U, Frame::kAccepted);
  const auto watch = Expect(193U, Frame::kResult);
  const auto *end = watch.Result<link::RegisterIoWatchResult>(link::L1Result::io_register_io_watch);
  ASSERT_NE(end, nullptr);
  EXPECT_EQ(end->outcome(), link::WatchOutcome::interrupted);
  EXPECT_EQ(end->released_by(), link::WatchReleasedBy::close_run);
  const auto closed = Expect(195U, Frame::kResult);
  EXPECT_NE(closed.Result<link::CloseRunResult>(link::L1Result::run_close_run), nullptr);
  // R4: the run's frame slots are removed after its close result is queued.
  const std::string removal = "remove_frame_slots " + std::to_string(engine_facts::RunFrameSlots(kRouteCapacity));
  ASSERT_TRUE(WaitFor([&] { return log.At(removal) >= 0; }));
  const auto removed = log.At(removal);
  EXPECT_GT(removed, log.At("frame 195"));
  EXPECT_EQ(host.released_run_rule_watches, std::vector<std::uint64_t>{kRun});
  {
    const std::lock_guard lock(facts.mutex);
    EXPECT_EQ(facts.closed_runs, std::vector<std::uint64_t>{kRun});
  }
  Route(196U, Row::target_submit, Robot(), Submit(196U));
  EXPECT_EQ(Refused(196U), "engine_link_capacity_exceeded");
  // No run | open_run while an Apply holds the composition: typed refusal,
  // no capacities, no frame slots.
  host.open_run_busy = true;
  const auto answered = host.answered_runs.size();
  Route(197U, Row::run_open_run, Kind(), OpenRun(), std::nullopt);
  EXPECT_EQ(Refused(197U), "apply_in_progress");
  // OD-429: a refused open_run opens no run for F3.
  EXPECT_EQ(host.answered_runs.size(), answered);
  const auto events = log.Events();
  EXPECT_EQ(std::count(events.begin(), events.end(), "add_frame_slots " + std::to_string(engine_facts::RunFrameSlots(kRouteCapacity))), 1);
  Route(198U, Row::target_submit, Robot(), Submit(198U));
  EXPECT_EQ(Refused(198U), "engine_link_capacity_exceeded");
}

// KEEP-AS-REFERENCE test_production_ports.py::test_program_scope_reset_releases_terminal_residency_once
// The run's close is accepted while its terminal work retires, and the
// element line cannot delay another element or finish the close early.
TEST_F(Bench, CloseRunWaitsForKernelRetirementOnItsOwnLine) {
  Gate retirement;
  host.retirement_gate = &retirement;
  Route(400U, Row::io_register_io_watch, Io(), RegisterWatch());
  Expect(400U, Frame::kAccepted);
  Route(401U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  Expect(401U, Frame::kAccepted);
  EXPECT_TRUE(retirement.Entered());
  EXPECT_TRUE(link.Silent(401U));
  EXPECT_TRUE(link.Silent(400U));
  // This request takes the at-once path even while the run's line waits.
  Route(402U, Row::rules_reset_rule_activation, Kind(), {}, std::nullopt, std::nullopt);
  Expect(402U, Frame::kResult);
  retirement.Open();
  const auto watch = Expect(400U, Frame::kResult);
  const auto *end = watch.Result<link::RegisterIoWatchResult>(link::L1Result::io_register_io_watch);
  ASSERT_NE(end, nullptr);
  EXPECT_EQ(end->outcome(), link::WatchOutcome::interrupted);
  Expect(401U, Frame::kResult);
  EXPECT_EQ(host.retirements.load(), 1);
}

// Program Reset's release of the ended manual operations names no run and
// waits on the run element's line: a request served at once passes it.
TEST_F(Bench, ReleaseManualOperationsAnswersOnceTheHostReleasedThem) {
  const Body release = [](Fbb &b) {
    return link::CreateReleaseManualOperationsMembers(b, Context(b, "40000000000000070000000000000007")).Union();
  };
  Gate retirement;
  host.retirement_gate = &retirement;
  Route(430U, Row::run_release_manual_operations, Kind(), release, std::nullopt, std::nullopt);
  EXPECT_TRUE(retirement.Entered());
  EXPECT_TRUE(link.Silent(430U));
  Route(431U, Row::rules_reset_rule_activation, Kind(), {}, std::nullopt, std::nullopt);
  Expect(431U, Frame::kResult);
  retirement.Open();
  const auto released = Expect(430U, Frame::kResult);
  EXPECT_NE(released.Result<link::ReleaseManualOperationsResult>(link::L1Result::run_release_manual_operations),
            nullptr);
  ASSERT_EQ(host.manual_releases.size(), 1U);
  EXPECT_EQ(core::RequestKeyText(host.manual_releases[0].request_key), "40000000000000070000000000000007");
  EXPECT_EQ(host.manual_releases[0].source_label, "manyforge_behavior");

  host.retirement_gate = nullptr;
  host.retirement_refusal = Error("operation_reset_failed");
  Route(432U, Row::run_release_manual_operations, Kind(), release, std::nullopt, std::nullopt);
  EXPECT_EQ(Refused(432U), "operation_reset_failed");
}

TEST_F(Bench, ARefusedRetirementLeavesTheRunOpenForReset) {
  host.retirement_refusal = Error("operation_reset_failed");
  Route(410U, Row::io_register_io_watch, Io(), RegisterWatch());
  Expect(410U, Frame::kAccepted);
  Route(411U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  Expect(411U, Frame::kAccepted);
  EXPECT_EQ(Refused(411U), "operation_reset_failed");
  EXPECT_TRUE(link.Silent(410U));
  EXPECT_TRUE(host.released_run_rule_watches.empty());

  host.retirement_refusal.reset();
  Route(412U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  Expect(412U, Frame::kAccepted);
  Expect(410U, Frame::kResult);
  Expect(412U, Frame::kResult);
}

// ---------------------------------------------------------------------------
// §5.9 Simulator and the cell

TEST_F(Bench, SimulatorRequestsAreServedOnTheirLineAndCellStopIsAStop) {
  // The simulator interface's refusal passes through typed; its end is the
  // row's SimulationResult.
  Route(200U, Row::simulator_simulation_reset, Kind());
  EXPECT_EQ(Refused(200U), "simulation_unavailable");
  host.simulation = SimulationEnd{link::SimulationOutcome::failed, Error("simulation_step_failed")};
  Route(202U, Row::simulator_simulation_step, Kind(), [](Fbb &b) {
    return link::CreateSimulationStepMembers(b, 10U).Union();
  });
  const auto stepped = Expect(202U, Frame::kResult);
  const auto *step = stepped.Result<link::SimulationResult>(link::L1Result::simulator_simulation_step);
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(step->outcome(), link::SimulationOutcome::failed);
  ASSERT_NE(step->terminal_error(), nullptr);
  EXPECT_EQ(Str(step->terminal_error()->code()), "simulation_step_failed");
  ASSERT_EQ(UrgentStop(201U, Row::cell_cell_stop, link::Command::cell_stop, CellStop()), 9U);
  {
    StopEndRead end;
    end.status.emplace();
    end.status->event_id = core::StopEventId(9U);
    end.status->complete = true;
    end.status->result = core::StopEventResult::kStopped;
    host.stops_complete[9U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto result = Expect(201U, Frame::kResult);
  EXPECT_NE(result.Result<link::StopResult>(link::L1Result::cell_cell_stop), nullptr);
}

// ---------------------------------------------------------------------------
// End to end through the router: the engine's verified request frames in,
// the host's answers out as verified L1 frames (C7) whose arms are the
// rows'. The fake host is the Kernel's stand-in.

TEST_F(Bench, ARoutedRequestsAnswersAreVerifiedL1FramesOfItsRow) {
  // The engine's frames verify as L1.
  const auto request = Req(300U, Row::target_submit, Robot(), Submit(300U));
  EXPECT_TRUE(VerifiesAsL1(request.bytes()));
  router.Route(Req(300U, Row::target_submit, Robot(), Submit(300U)));
  const auto accepted = Expect(300U, Frame::kAccepted);
  EXPECT_TRUE(accepted.verified);
  EXPECT_EQ(accepted.root()->message_type(), link::L1Message::accepted);
  EXPECT_EQ(accepted.accepted_arm(), link::L1Accepted::target_submit);
  End(100U, core::OperationStateKind::kCompleted);
  const auto result = Expect(300U, Frame::kResult);
  EXPECT_TRUE(result.verified);
  EXPECT_EQ(result.root()->message_type(), link::L1Message::result);
  EXPECT_EQ(result.result_arm(), link::L1Result::target_submit);
  EXPECT_EQ(result.root()->message_as_result()->request_id(), 300U);
  // A target Stop: verified acceptance, complete record on its L1 route.
  Route(301U, Row::target_stop, Robot(), TargetStop());
  EXPECT_TRUE(Expect(301U, Frame::kAccepted).verified);
  {
    StopEndRead end;
    end.status.emplace();
    end.status->event_id = core::StopEventId(9U);
    end.status->request_key = SubmitKeyOf(301U);
    end.status->complete = true;
    end.status->result = core::StopEventResult::kStopped;
    host.stops_complete[9U] = std::move(end);
  }
  EXPECT_TRUE(PumpUntilEnded());
  const auto stopped = Expect(301U, Frame::kResult);
  EXPECT_TRUE(stopped.verified);
  EXPECT_EQ(stopped.result_arm(), link::L1Result::target_stop);
  EXPECT_EQ(stopped.root()->message_as_result()->request_id(), 301U);
  // A cancel of an ended request.
  Route(302U, Row::target_cancel, Robot(), Cancel(300U));
  const auto cancel = Expect(302U, Frame::kResult);
  EXPECT_TRUE(cancel.verified);
  EXPECT_EQ(cancel.result_arm(), link::L1Result::target_cancel);
  // A refusal: the result frame's typed LinkError, no value.
  host.refusals[link::Command::submit] = core::MakeError("execution_rejected", core::ErrorReason::participant_engine_busy);
  Route(303U, Row::target_submit, Robot(), Submit(303U));
  const auto refused = Expect(303U, Frame::kRefusal);
  EXPECT_TRUE(refused.verified);
  EXPECT_EQ(refused.result_arm(), link::L1Result::NONE);
  ASSERT_NE(refused.error(), nullptr);
  EXPECT_EQ(Str(refused.error()->code()), "execution_rejected");
  EXPECT_EQ(refused.error()->reason(), link::ErrorReason::participant_engine_busy);
  // The run's close: the router's accepted, then the element's result.
  Route(304U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  const auto announced = Expect(304U, Frame::kAccepted);
  EXPECT_TRUE(announced.verified);
  EXPECT_EQ(announced.accepted_arm(), link::L1Accepted::run_close_run);
  const auto closed = Expect(304U, Frame::kResult);
  EXPECT_TRUE(closed.verified);
  EXPECT_EQ(closed.result_arm(), link::L1Result::run_close_run);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
