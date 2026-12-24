// OD-651: a blend's confirm items, bound at the arm and read once when B is
// sent (IIoSignalService::BindConfirm, ReadConfirm). Own executable: it
// defines the counting global operator new (one per test executable).
#include <gtest/gtest.h>

#include <manyforge_core/io_signal_subsystem.hpp>
#include <manyforge_core/time/fake_clock.hpp>

#include <cstdlib>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {
thread_local bool count_allocations = false;
thread_local std::size_t counted_allocations = 0U;
void* CountedAllocate(const std::size_t size) {
  if (count_allocations) ++counted_allocations;
  if (void* memory = std::malloc(size == 0U ? 1U : size); memory != nullptr) return memory;
  throw std::bad_alloc();
}
[[gnu::noinline]] void CountedDeallocate(void* memory) noexcept { std::free(memory); }
template <typename Call>
std::size_t AllocationsDuring(Call&& call) {
  counted_allocations = 0U;
  count_allocations = true;
  call();
  count_allocations = false;
  return counted_allocations;
}
}  // namespace
void* operator new(const std::size_t size) { return CountedAllocate(size); }
void* operator new[](const std::size_t size) { return CountedAllocate(size); }
void operator delete(void* memory) noexcept { CountedDeallocate(memory); }
void operator delete[](void* memory) noexcept { CountedDeallocate(memory); }
void operator delete(void* memory, std::size_t) noexcept { CountedDeallocate(memory); }
void operator delete[](void* memory, std::size_t) noexcept { CountedDeallocate(memory); }
// The nothrow forms too: the library takes its temporary buffers with them, and a
// block must be freed by the allocator that gave it.
[[gnu::noinline]] void* operator new(const std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return operator new(size);
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}
[[gnu::noinline]] void* operator new[](const std::size_t size, const std::nothrow_t& tag) noexcept {
  return operator new(size, tag);
}
[[gnu::noinline]] void operator delete(void* block, const std::nothrow_t&) noexcept { operator delete(block); }
[[gnu::noinline]] void operator delete[](void* block, const std::nothrow_t&) noexcept { operator delete(block); }

namespace manyforge::core {
namespace {

using Kind = IoConditionValueKind;
const InterruptSourceId kSource("source.a");
const IoSourceIncarnation kIncarnation("source.1");
const InterruptSourceId kBlackboard("program.bb");
const InterruptPolicyId kCurtain("light_curtain");

IoSignalId input(std::string name = "a") { return {ControllableComponentId("io"), std::move(name)}; }

IoSignalDescriptorDTO descriptor(std::string name) {
  return {input(std::move(name)),
          kSource,
          IoSignalValueType::kBoolean,
          IoSignalDirection::kInput,
          IoSignalUpdateMode::kSampled,
          IoTransitionCapability::kSampledOnly,
          {IoFreshnessMode::kSampleAge, 10},
          std::nullopt,
          IoSignalLivenessMode::kPeriodic};
}

IoSourceAcquisitionDTO frame(std::uint64_t sequence, TimePoint received, bool value) {
  return {kSource, kIncarnation, sequence, received, {{input(), IoSampleValidity::kValid, value, std::nullopt}}};
}

IoProgramBlackboardSourceBindingDTO bb_binding() {
  return {{1U, std::nullopt, std::nullopt, ProgramBindingId("binding"), ActiveBundlePublicationGeneration(1U)},
          kBlackboard,
          IoSourceIncarnation("bb.1"),
          {{"count", Kind::kInt64}, {"label", Kind::kString}},
          8192U};
}

IoProgramBlackboardPublicationDTO bb_baseline(const IoProgramBlackboardSourceBindingDTO& binding,
                                              std::int64_t count) {
  return {binding.scope,
          IoBlackboardPublicationKind::kBaseline,
          1U,
          {{"count", Kind::kInt64, IoConditionValueDTO{count}},
           {"label", Kind::kString, IoConditionValueDTO{std::string("ready")}}},
          0};
}

/// Signals "a", a Program blackboard source and two rule-state slots, as a
/// running cell has them.
std::unique_ptr<IoSignalSubsystem> service(FakeClock& clock) {
  auto created = IoSignalSubsystem::Create({1, {descriptor("a")}}, {2, 4, 8, 8, 128}, clock);
  if (!created.ok()) return {};
  auto signals = std::move(created.value());
  if (!signals->InstallSource(kSource, kIncarnation, std::nullopt).ok()) return {};
  const std::vector<InterruptPolicyId> rules{InterruptPolicyId("door"), kCurtain};
  if (!signals->ReserveRuleStates(rules).ok()) return {};
  return signals;
}

/// An unknown state carries its typed cause (UpdateRuleStates refuses one
/// without).
Result<void> rule_state(IoSignalSubsystem& signals, IoGlobalRuleState state, std::uint64_t sequence) {
  std::optional<ErrorDTO> reason;
  if (state == IoGlobalRuleState::kUnknown) reason = MakeError("io_rule_source_disabled");
  std::vector<IoRuleStateSlotDTO> states{{1U, state, sequence, std::move(reason)}};
  return signals.UpdateRuleStates(states);
}

/// `input == value`, expecting `expected` (an input's level, a decision).
IoConfirmItemDTO level(bool value, bool expected = true) {
  IoConfirmItemDTO item;
  item.condition.inputs.push_back({input(), Kind::kBoolean});
  item.condition.nodes.push_back(
      IoConditionCompareDTO{IoConditionComparison::kEqual, IoConditionInputReferenceDTO{0U}, IoConditionValueDTO{value}});
  item.expected = expected;
  return item;
}

IoConfirmItemDTO key_equals(std::string key, IoConditionValueDTO value, Kind kind) {
  IoConfirmItemDTO item;
  item.condition.inputs.push_back({IoConditionBlackboardKeyDTO{std::move(key)}, kind});
  item.condition.nodes.push_back(
      IoConditionCompareDTO{IoConditionComparison::kEqual, IoConditionInputReferenceDTO{0U}, std::move(value)});
  return item;
}

IoConfirmItemDTO rule_is(const char* state) {
  IoConfirmItemDTO item;
  item.condition.inputs.push_back({IoConditionRuleStateDTO{kCurtain}, Kind::kString});
  item.condition.nodes.push_back(IoConditionCompareDTO{
      IoConditionComparison::kEqual, IoConditionInputReferenceDTO{0U}, IoConditionValueDTO{std::string(state)}});
  return item;
}

std::shared_ptr<IoConfirmBinding> bind(IoSignalSubsystem& signals, std::vector<IoConfirmItemDTO> items) {
  auto bound = signals.BindConfirm(items);
  return bound.ok() ? bound.value() : nullptr;
}

// A wait whose input became true before B's send passes; its evidence is the
// level read and its receipt time.
TEST(IoConfirmTest, AWaitMetBeforeTheSendPasses) {
  FakeClock clock;
  auto signals = service(clock);
  ASSERT_TRUE(signals);
  ASSERT_TRUE(signals->Publish(frame(1, clock.now(), false)).ok());
  const auto binding = bind(*signals, {level(true)});
  ASSERT_TRUE(binding);
  EXPECT_EQ(signals->ReadConfirm(*binding), 0U);  // false now: missed
  clock.advance(3);
  ASSERT_TRUE(signals->Publish(frame(2, clock.now(), true)).ok());
  EXPECT_EQ(signals->ReadConfirm(*binding), kIoConfirmPassed);
  EXPECT_TRUE(binding->Evidence(0).result);
  EXPECT_EQ(binding->Evidence(0).sample_at_ns, 3);
}

// The level at the send decides: a value that changed and changed back
// since the arm passes (no latch).
TEST(IoConfirmTest, AValueThatChangedAndChangedBackPasses) {
  FakeClock clock;
  auto signals = service(clock);
  ASSERT_TRUE(signals);
  ASSERT_TRUE(signals->Publish(frame(1, clock.now(), true)).ok());
  const auto binding = bind(*signals, {level(true)});
  ASSERT_TRUE(binding);
  ASSERT_TRUE(signals->Publish(frame(2, clock.now(), false)).ok());
  ASSERT_TRUE(signals->Publish(frame(3, clock.now(), true)).ok());
  EXPECT_EQ(signals->ReadConfirm(*binding), kIoConfirmPassed);
}

// Stale, missing or unavailable counts as changed, even when false is
// expected; the age limit is inclusive (received + maximum_age is fresh).
TEST(IoConfirmTest, StaleMissingOrUnavailableMissesEvenWhenFalseIsExpected) {
  FakeClock clock;
  auto signals = service(clock);
  ASSERT_TRUE(signals);
  const auto expect_false = bind(*signals, {level(true, false)});
  ASSERT_TRUE(expect_false);
  EXPECT_EQ(signals->ReadConfirm(*expect_false), 0U);  // missing
  ASSERT_TRUE(signals->Publish(frame(1, clock.now(), false)).ok());
  EXPECT_EQ(signals->ReadConfirm(*expect_false), kIoConfirmPassed);
  clock.advance(10);
  EXPECT_EQ(signals->ReadConfirm(*expect_false), kIoConfirmPassed);  // exactly at the age limit
  clock.advance(1);
  EXPECT_EQ(signals->ReadConfirm(*expect_false), 0U);  // stale
  ASSERT_TRUE(signals->Publish(frame(2, clock.now(), false)).ok());
  ASSERT_TRUE(signals->MarkSourceUnavailable(kSource, kIncarnation, 2, MakeError("source_disconnected")).ok());
  EXPECT_EQ(signals->ReadConfirm(*expect_false), 0U);
}

// One read covers I/O, Program values and rule states; the first item that
// misses is named; an unknown rule state is a miss.
TEST(IoConfirmTest, MixedItemsAreReadInOneReadAndTheFirstMissIsNamed) {
  FakeClock clock;
  auto signals = service(clock);
  ASSERT_TRUE(signals);
  const auto binding_bb = bb_binding();
  ASSERT_TRUE(signals->InstallProgramBlackboardSource(binding_bb, std::nullopt).ok());
  ASSERT_TRUE(signals->PublishProgramBlackboard(bb_baseline(binding_bb, 3)).ok());
  ASSERT_TRUE(signals->Publish(frame(1, clock.now(), true)).ok());
  ASSERT_TRUE(rule_state(*signals, IoGlobalRuleState::kClear, 0U).ok());
  const auto binding = bind(*signals, {level(true), key_equals("count", IoConditionValueDTO{std::int64_t{3}}, Kind::kInt64),
                                       key_equals("label", IoConditionValueDTO{std::string("ready")}, Kind::kString),
                                       rule_is("clear")});
  ASSERT_TRUE(binding);
  ASSERT_EQ(binding->size(), 4U);
  EXPECT_EQ(signals->ReadConfirm(*binding), kIoConfirmPassed);
  ASSERT_TRUE(rule_state(*signals, IoGlobalRuleState::kTripped, 1U).ok());
  EXPECT_EQ(signals->ReadConfirm(*binding), 3U);
  ASSERT_TRUE(rule_state(*signals, IoGlobalRuleState::kUnknown, 2U).ok());
  EXPECT_EQ(signals->ReadConfirm(*binding), 3U);
  ASSERT_TRUE(signals->Publish(frame(2, clock.now(), false)).ok());
  EXPECT_EQ(signals->ReadConfirm(*binding), 0U);
}

// Bound against what exists: an undeclared signal, key or rule, or a key of
// another type, refuses the bind (the arm is refused, nothing is read).
TEST(IoConfirmTest, AnItemTheHostCannotReadRefusesTheBind) {
  FakeClock clock;
  auto signals = service(clock);
  ASSERT_TRUE(signals);
  const auto binding_bb = bb_binding();
  ASSERT_TRUE(signals->InstallProgramBlackboardSource(binding_bb, std::nullopt).ok());
  ASSERT_TRUE(signals->PublishProgramBlackboard(bb_baseline(binding_bb, 3)).ok());
  EXPECT_FALSE(signals->BindConfirm({}).ok());
  auto unknown = level(true);
  unknown.condition.inputs.front().source = input("absent");
  EXPECT_FALSE(signals->BindConfirm(std::vector{unknown}).ok());
  EXPECT_FALSE(signals->BindConfirm(std::vector{key_equals("absent", IoConditionValueDTO{true}, Kind::kBoolean)}).ok());
  EXPECT_FALSE(
      signals->BindConfirm(std::vector{key_equals("count", IoConditionValueDTO{std::string("3")}, Kind::kString)}).ok());
  IoConfirmItemDTO foreign = rule_is("clear");
  foreign.condition.inputs.front().source = IoConditionRuleStateDTO{InterruptPolicyId("absent")};
  EXPECT_FALSE(signals->BindConfirm(std::vector{foreign}).ok());
}

// A binding is read only by the service that made it.
TEST(IoConfirmTest, AnotherServicesBindingIsNotRead) {
  FakeClock clock;
  auto signals = service(clock);
  auto other = service(clock);
  ASSERT_TRUE(signals && other);
  ASSERT_TRUE(signals->Publish(frame(1, clock.now(), true)).ok());
  const auto binding = bind(*signals, {level(true)});
  ASSERT_TRUE(binding);
  EXPECT_EQ(other->ReadConfirm(*binding), 0U);
}

// The read at B's send allocates nothing, whatever it reads.
TEST(IoConfirmTest, TheReadAtTheSendAllocatesNothing) {
  FakeClock clock;
  auto signals = service(clock);
  ASSERT_TRUE(signals);
  const auto binding_bb = bb_binding();
  ASSERT_TRUE(signals->InstallProgramBlackboardSource(binding_bb, std::nullopt).ok());
  ASSERT_TRUE(signals->PublishProgramBlackboard(bb_baseline(binding_bb, 3)).ok());
  ASSERT_TRUE(signals->Publish(frame(1, clock.now(), true)).ok());
  ASSERT_TRUE(rule_state(*signals, IoGlobalRuleState::kClear, 0U).ok());
  const auto binding = bind(*signals, {level(true), key_equals("count", IoConditionValueDTO{std::int64_t{3}}, Kind::kInt64),
                                       key_equals("label", IoConditionValueDTO{std::string("ready")}, Kind::kString),
                                       rule_is("clear")});
  ASSERT_TRUE(binding);
  std::size_t passed = 0U;
  EXPECT_EQ(AllocationsDuring([&] { passed = signals->ReadConfirm(*binding); }), 0U);
  EXPECT_EQ(passed, kIoConfirmPassed);
  ASSERT_TRUE(signals->Publish(frame(2, clock.now(), false)).ok());
  EXPECT_EQ(AllocationsDuring([&] { passed = signals->ReadConfirm(*binding); }), 0U);
  EXPECT_EQ(passed, 0U);
}

}  // namespace
}  // namespace manyforge::core
