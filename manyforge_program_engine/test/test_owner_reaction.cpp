// OD-470 (m), policy rule 9: the run owner's reaction does not depend on the
// tree's size, and its marks reproduce a full re-evaluation.
//
// - Oracle (design N-INDEPENDENT-REACTION-042 §5, "a missed mark gives a
//   stale value"): at every Changed() (the owner's RunStateSink call), the
//   statuses a full walk shows now (NodeStatuses(), run status v6 names) are
//   compared with those of the previous call: `node_status_revision` moves by
//   one exactly when they differ, and `node_running_since_utc_ns` names the
//   first 64 running leaves by id (runtime.py `_stamp_running_nodes`). Over a
//   Sequence, a Parallel wider than 64, a Stop that holds and releases nodes,
//   and a Halt.
// - Allocation counting (the global operator new is replaced in this
//   binary): one reaction (a leaf's result, the next leaf entered and its
//   request sent) makes the same number of allocations with 2, 202 and 2,002
//   leaves. The number itself is reported: the remaining allocations are the
//   leaf's request and the owner's record copies (CanonicalValue), which the
//   typed link (S4) removes.

#include "engine_test_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/run_owner.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <vector>

namespace {

std::atomic<std::size_t> g_allocations{0U};
thread_local bool g_counting = false;

}  // namespace

[[gnu::noinline]] void *operator new(const std::size_t size) {
  if (g_counting)
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
  if (void *block = std::malloc(size == 0U ? 1U : size))
    return block;
  throw std::bad_alloc();
}
[[gnu::noinline]] void *operator new[](const std::size_t size) { return operator new(size); }
// Out of line (new and delete): inlined into a caller, GCC pairs a malloc or
// free with the caller's `new` or `delete` and warns (-Wmismatched-new-delete).
[[gnu::noinline]] void operator delete(void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete(void *block, std::size_t) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block, std::size_t) noexcept { std::free(block); }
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

namespace manyforge::program_engine {
namespace {

using namespace test;
using Object = CanonicalValue::Object;
using EngineRun = ::manyforge::program_engine::Run;

class NoRequests final : public OwnerRequests {
 public:
  std::variant<RequestRef, TypedError> Send(RunId, const OutgoingRequest &request, OwnerAnswerSink &) override {
    return RequestRef{request.link(), next++};
  }
  std::uint64_t next{1'000'000U};
};

class NoProgress final : public CommandProgress {
 public:
  void OnStep(std::uint64_t, std::string_view) override {}
  void OnEnded(std::uint64_t, std::optional<TypedError>) override {}
};

[[nodiscard]] std::string V6(const std::string &status, const bool held) {
  if (status == "succeeded")
    return "success";
  if (status == "failed")
    return "failure";
  if (status == "stopped")
    return "interrupted";
  if (status == "waiting")
    return held ? "held" : "running";
  return status;
}

[[nodiscard]] std::uint64_t CountOf(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return static_cast<std::uint64_t>(value.as_number());
  ADD_FAILURE() << "no " << name;
  return 0U;
}

[[nodiscard]] const CanonicalValue &MemberOf(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return value;
  static const CanonicalValue none;
  ADD_FAILURE() << "no " << name;
  return none;
}

/// The oracle: a full re-evaluation at each Changed().
class Oracle final : public RunStateSink {
 public:
  void OnRunChanged(RunId) override {
    if (owner == nullptr || !checking)
      return;
    ++calls;
    std::map<std::string, std::string> now;
    for (const auto &[node, status] : owner->NodeStatuses())
      now.emplace(node, V6(status, owner->scope().held_nodes.contains(node)));
    const Object status = owner->StatusObject();
    const std::uint64_t revision = CountOf(status, "node_status_revision");
    EXPECT_EQ(revision, last_revision + (now != last ? 1U : 0U)) << "call " << calls;
    last = now;
    last_revision = revision;
    // The first 64 running leaves by id are stamped, no other.
    std::set<std::string> expected;
    for (const auto &[node, shown] : now)
      if (shown == "running" && leaves.contains(node) && expected.size() < 64U)
        expected.insert(node);
    std::set<std::string> stamped;
    for (const auto &[node, stamp] : MemberOf(status, "node_running_since_utc_ns").as_object())
      stamped.insert(node);
    if (!RunStateTerminal(owner->state())) {
      EXPECT_EQ(stamped, expected) << "call " << calls;
    }
  }
  void OnRunEnded(RunId, RunState) override {}

  RunOwner *owner{nullptr};
  bool checking{false};
  std::set<std::string> leaves;
  std::map<std::string, std::string> last;
  std::uint64_t last_revision{1U};
  std::size_t calls{0U};
};

/// One run of `root` over the leaves `ids` (all waiting for a request), with
/// its owner.
struct Rig {
  Rig(NodeSpec root, const std::vector<std::string> &ids, RunStateSink &sink) {
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    setup.node_ids = ids;
    setup.node_ids.insert(setup.node_ids.begin(), root.node_instance_id);
    for (const auto &id : ids) {
      OwnedLeaf leaf;
      leaf.node_id = "test.wait";
      leaf.groups = {"arm"};
      leaf.hold_scope = id;
      leaf.intervention_stop_scope = {"all"};
      setup.leaves.emplace(id, leaf);
      engine.leaves.scripts[id] = Waits(LeafScript::Kind::kWaitRequest);
    }
    setup.groups.emplace("arm", ids);
    setup.utc = [this] { return utc += 1'000; };
    owner = std::make_unique<RunOwner>(std::move(setup), requests, keys, progress, sink);
    RunSetup run_setup;
    run_setup.program_run_id = 7U;
    run_setup.root = std::move(root);
    run_setup.leaves = &engine.leaves;
    run_setup.observer = owner.get();
    run_setup.holds = owner.get();
    auto opened = engine.loop.OpenRun(std::move(run_setup));
    EXPECT_TRUE(std::holds_alternative<EngineRun *>(opened));
    owner->Attach(*std::get<EngineRun *>(opened));
  }
  ~Rig() { engine.loop.CloseRun(7U); }
  Rig(const Rig &) = delete;
  Rig &operator=(const Rig &) = delete;

  /// F3 for the run: `held` and `ready` as indices into node_ids.
  void Scope(const std::int64_t revision, const std::vector<std::int64_t> &held,
             const std::vector<std::int64_t> &ready, const std::string &frozen = "none") {
    const auto indices = [](const std::vector<std::int64_t> &nodes) {
      CanonicalValue::Array out;
      for (const auto index : nodes)
        out.push_back(IntegerValue(index));
      return CanonicalValue(std::move(out));
    };
    const CanonicalValue none(CanonicalValue::Array{});
    const CanonicalValue null;
    // The host's settled F3 (its producer's fixture, run 7) at this hold.
    engine.PostFact("run_scope", {{"program_run_id", IntegerValue(7)}},
                    test_fixtures::L1FixtureValue(
                        "run_scope_settled",
                        {{"scope", CanonicalValue(Object{{"claim_generation", IntegerValue(1)},
                                                         {"hold_revision", IntegerValue(revision)},
                                                         {"ready_node_indices", indices(ready)},
                                                         {"held_node_indices", indices(held)},
                                                         {"stopped_by", null},
                                                         {"rule_id", null},
                                                         {"program_held_nodes", none},
                                                         {"frozen", Text(frozen)}})},
                         {"program_run_hold",
                          CanonicalValue(Object{{"hold_revision", IntegerValue(revision)}, {"frozen", Text(frozen)}})},
                         {"last_stop_event_id", null},
                         {"stop_progress_sequence", IntegerValue(0)}}));
    engine.Settle();
  }

  Engine engine;
  NoRequests requests;
  RunnerKeyMinter keys;
  NoProgress progress;
  std::int64_t utc{1'700'000'000'000'000'000};
  std::unique_ptr<RunOwner> owner;
};

[[nodiscard]] std::vector<std::string> Ids(const std::size_t count) {
  std::vector<std::string> ids;
  for (std::size_t i = 0U; i < count; ++i) {
    std::string id = std::to_string(i);
    ids.push_back(std::string(4U - std::min<std::size_t>(4U, id.size()), '0') + id);
  }
  return ids;
}

[[nodiscard]] std::vector<NodeSpec> LeavesOf(const std::vector<std::string> &ids) {
  std::vector<NodeSpec> leaves;
  for (const auto &id : ids)
    leaves.push_back(Leaf(id));
  return leaves;
}

TEST(OwnerReactionOracle, ASequencesStatusesRevisionsAndStampsFollowAFullWalk) {
  Oracle oracle;
  const auto ids = Ids(12);
  Rig rig(Sequence("root", LeavesOf(ids)), ids, oracle);
  oracle.leaves = {ids.begin(), ids.end()};
  oracle.owner = rig.owner.get();
  oracle.checking = true;  // nothing shown yet: the first change moves the revision
  rig.engine.Settle();
  // A Stop holds the waiting leaf and a later one, then one more; then a
  // Halt freezes the run and Execute releases it.
  rig.Scope(1, {1, 4}, {});
  rig.Scope(2, {1, 4, 5}, {4});
  rig.Scope(3, {}, {});
  rig.Scope(4, {}, {}, "halt");
  rig.Scope(5, {}, {}, "none");
  for (std::size_t answered = 0U; !RunStateTerminal(rig.owner->state()) && answered < 2U * ids.size(); ++answered) {
    rig.engine.Answer(rig.engine.host.sent.back().request_id);
    rig.engine.Settle();
  }
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
  EXPECT_GT(oracle.calls, ids.size());
}

TEST(OwnerReactionOracle, MoreThanSixtyFourRunningLeavesStampTheFirstSixtyFourById) {
  Oracle oracle;
  const auto ids = Ids(70);
  Rig rig(Parallel("root", "all", LeavesOf(ids)), ids, oracle);
  oracle.leaves = {ids.begin(), ids.end()};
  oracle.owner = rig.owner.get();
  oracle.checking = true;
  rig.engine.Settle();
  // The first leaves end: later ones move into the first 64 and are stamped.
  for (std::uint64_t request = 1U; request <= 10U; ++request) {
    rig.engine.Answer(request);
    rig.engine.Settle();
  }
  EXPECT_GT(oracle.calls, 10U);
}

/// One reaction with `count` leaves: the first leaf's result, the second
/// entered and its request sent. The allocations made.
[[nodiscard]] std::size_t ReactionAllocations(const std::size_t count) {
  Oracle quiet;  // not checking
  const auto ids = Ids(count);
  Rig rig(Sequence("root", LeavesOf(ids)), ids, quiet);
  rig.engine.Settle();  // warm: the first leaf waits, every status shown once
  rig.engine.host.sent.reserve(16U);
  rig.engine.journal.reserve(64U);
  EXPECT_EQ(rig.engine.host.sent.size(), 1U);
  rig.engine.Answer(1U);
  const std::size_t before = g_allocations.load();
  g_counting = true;
  rig.engine.Settle();
  g_counting = false;
  const std::size_t made = g_allocations.load() - before;
  EXPECT_EQ(rig.engine.host.sent.size(), 2U);
  return made;
}

TEST(OwnerReactionAllocations, OneReactionAllocatesTheSameWithTwoTwoHundredAndTwoThousandLeaves) {
  const std::size_t two = ReactionAllocations(2U);
  const std::size_t two_hundred = ReactionAllocations(202U);
  const std::size_t two_thousand = ReactionAllocations(2002U);
  std::cout << "allocations per reaction: 2 leaves " << two << ", 202 leaves " << two_hundred
            << ", 2002 leaves " << two_thousand << "\n";
  EXPECT_EQ(two, two_hundred);
  EXPECT_EQ(two, two_thousand);
}

}  // namespace
}  // namespace manyforge::program_engine
