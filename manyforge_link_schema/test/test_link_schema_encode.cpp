// The generated encoder (C2, C3; OD-470): it writes the same bytes' meaning
// as the reference fixture, allocates nothing per message with a reused
// encoder, and refuses with a typed error what does not fit. Verify plus
// zero-copy reads allocate nothing either.

#include "fixture_json.hpp"
#include "json_view.hpp"
#include "manyforge_link_schema/l1_encode.generated.hpp"
#include "manyforge_link_schema/link_catalog.generated.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <vector>

// --- allocation counter (every operator new of this binary) ---------------------
namespace {
std::atomic<std::size_t> g_allocations{0U};

// The replacement operators stay out of line: inlined, GCC sees `malloc`
// reach `operator delete` and reports a mismatch the pairing does not have.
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

namespace jv = manyforge::link::json_view;
namespace ci = manyforge::content_identity;
using namespace manyforge::link;  // NOLINT

/// l1/run_scope_pending.json, as the host's typed state would hand it over.
struct RunScopeMessage {
  std::array<std::uint64_t, 1> ready{0U};
  std::array<std::uint64_t, 1> held{1U};
  std::array<std::uint64_t, 1> stopping{2U};
  std::array<std::uint64_t, 1> faulted{3U};
  std::array<ProgramHeldNodeIn, 1> held_nodes{ProgramHeldNodeIn{1U, 0U}};
  ProgramExecutionScopeIn scope{};
  ProgramRunHoldIn hold{};
  RunScopeValueIn value{};
  RunScopeSubjectIn subject{};
  RunScopeFactIn fact{};
  /// catalog::FactEdgeCapacity(run_scope, 4 nodes) = 4 + 3 x 4 entries.
  std::array<FactEdge, 16> edges{};
  L1FactFrameIn frame{};
  L1FrameIn root{};

  RunScopeMessage() {
    scope.schema_version = "manyforge.program_execution_scope.v4";
    scope.claim_generation = 5U;
    scope.program_run_id = 7U;
    scope.hold_revision = 4U;
    scope.ready_node_indices = {ready.data(), ready.size()};
    scope.held_node_indices = {held.data(), held.size()};
    scope.stopping_node_indices = {stopping.data(), stopping.size()};
    scope.faulted_node_indices = {faulted.data(), faulted.size()};
    scope.stopped_by = ScopeStoppedBy::rule;
    scope.rule_id = std::string_view("part_lost");
    scope.program_held_nodes = {held_nodes.data(), held_nodes.size()};
    scope.frozen = RunFrozenLevel::none;
    hold.program_run_id = 7U;
    hold.hold_revision = 4U;
    hold.frozen = RunFrozenLevel::none;
    value.scope = &scope;
    value.program_run_hold = &hold;
    value.last_stop_event_id = 2U;
    value.stop_progress_sequence = 3U;
    subject.program_run_id = 7U;
    fact.subject = &subject;
    fact.value = &value;
    frame.fact = {L1Fact::run_scope, &fact};
    // OD-470 (bp) 145, WIRE-SWITCH §8b: one delivery of one source change
    // (row 0), its deciding members in member order (catalog::FactEdges):
    // each node's entry into faulted (member 0) and stopping (1), valued with
    // the row's hold_revision (edge_value), and held (2),
    // then `frozen` none (3); the unused placeholders stay ~0.
    edges.fill(FactEdge(~0U, 0xffU, ~0U, ~0U));
    edges[0] = FactEdge(0U, 0U, 3U, 4U);
    edges[1] = FactEdge(0U, 1U, 2U, 4U);
    edges[2] = FactEdge(0U, 2U, 1U, 1U);
    edges[3] = FactEdge(0U, 3U, 0U, 0U);
    frame.edges = {edges.data(), edges.size()};
    frame.edge_count = 4U;
    root.message = {L1Message::fact, &frame};
  }
};

std::span<const std::uint8_t> EncodeOnce(Encoder &encoder, const L1FrameIn &root) {
  encoder.Begin();
  return encoder.Finish(Encode(encoder, root), L1FrameIdentifier());
}

TEST(LinkSchemaEncode, MatchesTheReferenceFixture) {
  const RunScopeMessage message;
  Encoder encoder(64U * 1024U, 256U, true);
  const auto bytes = EncodeOnce(encoder, message.root);
  ASSERT_EQ(encoder.error(), EncodeError::kNone);
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(VerifyL1FrameBuffer(verifier));
  const auto fixture = ci::canonical_json(manyforge::link::test::ReadFixture(
      std::filesystem::path(MANYFORGE_LINK_FIXTURE_DIR) / "l1" / "run_scope_pending.json"));
  EXPECT_EQ(jv::MessageToJson("L1Frame", bytes.data()), fixture);
}

TEST(LinkSchemaEncode, ReusedEncoderAllocatesNothing) {
  const RunScopeMessage message;
  Encoder encoder(64U * 1024U, 256U, true);
  static_cast<void>(EncodeOnce(encoder, message.root));  // warm (vtable dedup scratch)
  const auto before = g_allocations.load();
  std::size_t total = 0;
  for (int i = 0; i < 1000; ++i) total += EncodeOnce(encoder, message.root).size();
  EXPECT_EQ(g_allocations.load() - before, 0U);
  EXPECT_GT(total, 0U);
  EXPECT_EQ(encoder.error(), EncodeError::kNone);
}

TEST(LinkSchemaEncode, VerifyAndZeroCopyReadsAllocateNothing) {
  const RunScopeMessage message;
  Encoder encoder(64U * 1024U, 256U, true);
  const auto bytes = EncodeOnce(encoder, message.root);
  const std::vector<std::uint8_t> wire(bytes.begin(), bytes.end());
  const auto before = g_allocations.load();
  std::uint64_t sum = 0;
  for (int i = 0; i < 1000; ++i) {
    flatbuffers::Verifier verifier(wire.data(), wire.size());
    if (!VerifyL1FrameBuffer(verifier)) FAIL();
    const auto *fact = GetL1Frame(wire.data())->message_as_fact();
    const auto *value = fact->fact_as_run_scope()->value();
    sum += value->scope()->hold_revision() + value->scope()->held_node_indices()->Get(0) +
           value->scope()->program_held_nodes()->Get(0)->node_index() + value->program_run_hold()->hold_revision() +
           value->last_stop_event_id().value_or(0U) + value->scope()->rule_id()->size();
  }
  EXPECT_EQ(g_allocations.load() - before, 0U);
  EXPECT_EQ(sum, 1000U * (4U + 1U + 1U + 4U + 2U + 9U));
}

TEST(LinkSchemaEncode, TypedRefusals) {
  // C3: each refusal is typed and returned before the builder grows: no
  // allocation (a growing builder reallocates).
  RunScopeMessage message;
  {
    // The offset stack is full.
    Encoder encoder(64U * 1024U, 0U, true);
    const auto before = g_allocations.load();
    EXPECT_TRUE(EncodeOnce(encoder, message.root).empty());
    EXPECT_EQ(g_allocations.load() - before, 0U);
    EXPECT_EQ(encoder.error(), EncodeError::kCapacityExceeded);
  }
  {
    Encoder encoder(64U, 256U, true);
    const auto before = g_allocations.load();
    EXPECT_TRUE(EncodeOnce(encoder, message.root).empty());
    EXPECT_EQ(g_allocations.load() - before, 0U);
    EXPECT_EQ(encoder.error(), EncodeError::kOversized);
  }
  {
    message.fact.subject = nullptr;
    Encoder encoder(64U * 1024U, 256U, true);
    const auto before = g_allocations.load();
    EXPECT_TRUE(EncodeOnce(encoder, message.root).empty());
    EXPECT_EQ(g_allocations.load() - before, 0U);
    EXPECT_EQ(encoder.error(), EncodeError::kMissingRequired);
    // The encoder is reusable after a refusal.
    message.fact.subject = &message.subject;
    EXPECT_FALSE(EncodeOnce(encoder, message.root).empty());
    EXPECT_EQ(encoder.error(), EncodeError::kNone);
  }
}

TEST(LinkSchemaEncode, OversizedInputIsRefusedBeforeItIsRead) {
  // A string beyond its capacity (rule_id: "identity", 128 bytes) is refused
  // typed before it is written; a vector larger than the message bound is
  // refused at its reservation: no allocation, and the encoder then encodes
  // the next message.
  RunScopeMessage message;
  Encoder encoder(64U * 1024U, 256U, true);
  static_cast<void>(EncodeOnce(encoder, message.root));  // warm (vtable dedup scratch)
  const std::string text(1024U * 1024U, 'x');
  const std::vector<std::uint64_t> indices(100001U, 1U);
  const auto before = g_allocations.load();
  message.scope.rule_id = std::string_view(text);
  EXPECT_TRUE(EncodeOnce(encoder, message.root).empty());
  EXPECT_EQ(encoder.error(), EncodeError::kCapacityExceeded);
  message.scope.rule_id = std::string_view("part_lost");
  message.scope.ready_node_indices = {indices.data(), indices.size()};
  EXPECT_TRUE(EncodeOnce(encoder, message.root).empty());
  EXPECT_EQ(encoder.error(), EncodeError::kOversized);
  message.scope.ready_node_indices = {message.ready.data(), message.ready.size()};
  EXPECT_FALSE(EncodeOnce(encoder, message.root).empty());
  EXPECT_EQ(encoder.error(), EncodeError::kNone);
  EXPECT_EQ(g_allocations.load() - before, 0U);
}

TEST(LinkSchemaEncode, AColdEncoderGrowsWithinTheSameBound) {
  // OD-470 (u): a cold link's encoder reserves nothing up front; it writes the
  // same message and refuses the same oversized input.
  RunScopeMessage message;
  Encoder cold(64U * 1024U, 256U, false);
  Encoder hot(64U * 1024U, 256U, true);
  const auto cold_bytes = EncodeOnce(cold, message.root);
  const auto hot_bytes = EncodeOnce(hot, message.root);
  ASSERT_EQ(cold.error(), EncodeError::kNone);
  EXPECT_TRUE(std::equal(cold_bytes.begin(), cold_bytes.end(), hot_bytes.begin(), hot_bytes.end()));
  const std::vector<std::uint64_t> indices(100001U, 1U);
  message.scope.ready_node_indices = {indices.data(), indices.size()};
  EXPECT_TRUE(EncodeOnce(cold, message.root).empty());
  EXPECT_EQ(cold.error(), EncodeError::kOversized);
}

TEST(LinkSchemaEncode, FactEdgesAreFilledInPlace) {
  // OD-470 (bp) 145: the producer encodes placeholders (every field ~0,
  // edge_count ~0); the writer fills them in place through the generated
  // mutable accessors, allocating nothing, and gets the filled message's bytes.
  const RunScopeMessage filled;
  RunScopeMessage message;
  message.edges.fill(FactEdge(~0U, 0xffU, ~0U, ~0U));
  message.frame.edge_count = ~0U;
  Encoder encoder(64U * 1024U, 256U, true);
  Encoder reference(64U * 1024U, 256U, true);
  const auto expected = EncodeOnce(reference, filled.root);
  const auto produced = EncodeOnce(encoder, message.root);
  std::vector<std::uint8_t> wire(produced.begin(), produced.end());
  const auto before = g_allocations.load();
  auto *root = GetMutableL1Frame(wire.data());
  ASSERT_EQ(root->message_type(), L1Message::fact);
  auto *frame = static_cast<L1FactFrame *>(root->mutable_message());
  auto *edges = frame->mutable_edges();
  ASSERT_EQ(edges->size(), filled.edges.size());
  for (std::size_t i = 0; i < 4U; ++i) {
    // FlatBuffers 25.12.19 types a mutable struct element `const FactEdge *`
    // (IndirectHelper of `const T *`); the bytes are the mutable buffer's.
    auto *entry = const_cast<FactEdge *>(edges->GetMutableObject(static_cast<flatbuffers::uoffset_t>(i)));
    entry->mutate_row(filled.edges[i].row());
    entry->mutate_member(filled.edges[i].member());
    entry->mutate_element(filled.edges[i].element());
    entry->mutate_value(filled.edges[i].value());
  }
  ASSERT_TRUE(frame->mutate_edge_count(4U));
  EXPECT_EQ(g_allocations.load() - before, 0U);
  EXPECT_TRUE(std::equal(wire.begin(), wire.end(), expected.begin(), expected.end()));
}

// --- Copy (encoder.hpp `Copy`, UnionIn `built`) ---------------------------------

/// The bytes of `wire` (a verified L1Frame) copied into `encoder`.
std::span<const std::uint8_t> CopyOnce(Encoder &encoder, const std::vector<std::uint8_t> &wire) {
  encoder.Begin();
  return encoder.Finish(Copy(encoder, *GetL1Frame(wire.data())), L1FrameIdentifier());
}

std::vector<std::uint8_t> VerifiedWire(std::span<const std::uint8_t> bytes) {
  std::vector<std::uint8_t> wire(bytes.begin(), bytes.end());
  flatbuffers::Verifier verifier(wire.data(), wire.size());
  EXPECT_TRUE(VerifyL1FrameBuffer(verifier));
  return wire;
}

TEST(LinkSchemaEncode, CopyOfAVerifiedMessageReadsTheSame) {
  const RunScopeMessage message;
  Encoder encoder(64U * 1024U, 256U, true);
  const auto wire = VerifiedWire(EncodeOnce(encoder, message.root));
  Encoder copier(64U * 1024U, 256U, true);
  const auto copied = CopyOnce(copier, wire);
  ASSERT_EQ(copier.error(), EncodeError::kNone);
  flatbuffers::Verifier verifier(copied.data(), copied.size());
  ASSERT_TRUE(VerifyL1FrameBuffer(verifier));
  EXPECT_EQ(jv::MessageToJson("L1Frame", copied.data()), jv::MessageToJson("L1Frame", wire.data()));
}

/// An ErrorFrame whose LinkError carries an execution_control_ingress_busy
/// detail (an optional string, enum and long).
struct ErrorMessage {
  ErrorDetailsExecutionControlIn busy{};
  LinkErrorIn error{};
  ErrorFrameIn frame{};
  L1FrameIn root{};

  ErrorMessage() {
    busy.command_in_progress = std::string_view("robot_move");
    busy.lane = ErrorDetailsExecutionControlLane::ordinary;
    busy.maximum_admitted = 3;
    error.code = "execution_control_ingress_busy";
    error.details = {ErrorDetails::execution_control, &busy};
    error.producer = "host";
    frame.error = &error;
    root.message = {L1Message::error, &frame};
  }
};

TEST(LinkSchemaEncode, PhysicalOwnerMismatchSurvivesBothErrorShapes) {
  const auto reason = ErrorReason::runtime_program_binding_crosses_physical_owner;
  for (const std::string_view code : {"invariant_violation", "execution_rejected"}) {
    const auto row = std::find_if(std::begin(kErrorShapes), std::end(kErrorShapes),
                                  [code](const auto &item) { return item.code == code; });
    ASSERT_NE(row, std::end(kErrorShapes));
    EXPECT_TRUE(ErrorShapeAllowed(code, reason, row->arm));
  }
}

/// OD-516 (3.3), common.fbs `error_shape`: an error's reason and details arm
/// are the ones its code allows (the generated sets); any other pair is
/// refused typed, by Encode and by Copy, before the error is written.
TEST(LinkSchemaEncode, AnErrorShapeItsCodeDoesNotAllowIsRefused) {
  // A code that allows a reason and has no members, and a reason it does
  // not allow, from the generated sets.
  const ErrorShapeRow *row = nullptr;
  for (const auto &candidate : kErrorShapes)
    if (candidate.reason_count > 0U && candidate.arm == ErrorDetails::none) row = &candidate;
  ASSERT_NE(row, nullptr);
  const auto allowed = kErrorShapeReasons[row->first_reason];
  std::optional<ErrorReason> other;
  for (const auto reason : kErrorShapeReasons)
    if (!ErrorShapeAllowed(row->code, reason, ErrorDetails::none)) other = reason;
  ASSERT_TRUE(other.has_value());

  const auto encode = [](const ErrorMessage &message) {
    Encoder encoder(64U * 1024U, 256U, true);
    encoder.Begin();
    static_cast<void>(encoder.Finish(Encode(encoder, message.root), L1FrameIdentifier()));
    return encoder.error();
  };
  ErrorDetailsNoneIn none{};
  ErrorMessage message;
  message.error.code = row->code;
  message.error.details = {ErrorDetails::none, &none};
  message.error.reason = allowed;
  EXPECT_EQ(encode(message), EncodeError::kNone);
  message.error.reason = std::nullopt;
  EXPECT_EQ(encode(message), EncodeError::kNone);
  message.error.reason = *other;
  EXPECT_EQ(encode(message), EncodeError::kErrorShapeRefused);
  // A code with members of its own sent with the empty arm, and a code
  // without members sent with an arm.
  ErrorMessage busy;
  busy.busy.lane = std::nullopt;
  EXPECT_EQ(encode(busy), EncodeError::kNone);
  busy.error.details = {ErrorDetails::none, &none};
  EXPECT_EQ(encode(busy), EncodeError::kErrorShapeRefused);
  ErrorMessage unlisted;
  unlisted.error.code = "example_code_without_members";
  EXPECT_EQ(encode(unlisted), EncodeError::kErrorShapeRefused);
  unlisted.error.details = {ErrorDetails::none, &none};
  EXPECT_EQ(encode(unlisted), EncodeError::kNone);

  // Copy refuses a verified error its code does not allow (flatc's Create*
  // writes without the check).
  flatbuffers::FlatBufferBuilder fbb;
  const auto details = CreateErrorDetailsNone(fbb);
  const auto error = CreateLinkErrorDirect(fbb, std::string(row->code).c_str(), *other, ErrorDetails::none,
                                           details.Union(), "host");
  fbb.Finish(CreateL1Frame(fbb, L1Message::error, CreateErrorFrame(fbb, error).Union()), L1FrameIdentifier());
  const auto wire = VerifiedWire({fbb.GetBufferPointer(), fbb.GetSize()});
  Encoder copier(64U * 1024U, 256U, true);
  EXPECT_TRUE(CopyOnce(copier, wire).empty());
  EXPECT_EQ(copier.error(), EncodeError::kErrorShapeRefused);
}

TEST(LinkSchemaEncode, AUnionValueCopiedIntoBuiltEncodesTheSame) {
  const ErrorMessage source;
  Encoder encoder(64U * 1024U, 256U, true);
  const auto wire = VerifiedWire(EncodeOnce(encoder, source.root));
  const auto *error = GetL1Frame(wire.data())->message_as_error()->error();
  ASSERT_EQ(error->details_type(), ErrorDetails::execution_control);

  // Copy first, then encode the parent that refers to it (encoder.hpp `Copy`).
  ErrorMessage parent;
  parent.busy = {};  // not read: `built` is set
  Encoder copier(64U * 1024U, 256U, true);
  copier.Begin();
  parent.error.details = {error->details_type(), nullptr,
                          CopyErrorDetails(copier, error->details_type(), error->details())};
  ASSERT_FALSE(parent.error.details.built.IsNull());
  const auto bytes = copier.Finish(Encode(copier, parent.root), L1FrameIdentifier());
  ASSERT_EQ(copier.error(), EncodeError::kNone);
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(VerifyL1FrameBuffer(verifier));
  EXPECT_EQ(jv::MessageToJson("L1Frame", bytes.data()), jv::MessageToJson("L1Frame", wire.data()));
}

TEST(LinkSchemaEncode, CopyAllocatesNothing) {
  const RunScopeMessage message;
  const ErrorMessage error;
  Encoder encoder(64U * 1024U, 256U, true);
  const auto run_scope = VerifiedWire(EncodeOnce(encoder, message.root));
  const auto link_error = VerifiedWire(EncodeOnce(encoder, error.root));
  Encoder copier(64U * 1024U, 256U, true);
  static_cast<void>(CopyOnce(copier, run_scope));  // warm (vtable dedup scratch)
  static_cast<void>(CopyOnce(copier, link_error));
  const auto before = g_allocations.load();
  std::size_t total = 0;
  for (int i = 0; i < 1000; ++i) total += CopyOnce(copier, run_scope).size() + CopyOnce(copier, link_error).size();
  EXPECT_EQ(g_allocations.load() - before, 0U);
  EXPECT_GT(total, 0U);
  EXPECT_EQ(copier.error(), EncodeError::kNone);
}

/// S2b item 9 ruling: a subject keeps only its fact's value, copied from the
/// verified frame into its own encoder reserved at declaration at the value's
/// generated maximum (RuntimeCapacities from the run image); no allocation.
TEST(LinkSchemaEncode, AKeptValueIsCopiedIntoItsReservedBuffer) {
  const RunScopeMessage message;
  Encoder encoder(64U * 1024U, 256U, true);
  const auto wire = VerifiedWire(EncodeOnce(encoder, message.root));
  const auto *value = GetL1Frame(wire.data())->message_as_fact()->fact_as_run_scope()->value();
  catalog::RuntimeCapacities capacities{};
  capacities.nodes = 4U;
  capacities.groups = 1U;
  const std::size_t bound = catalog::RunScopeValueMaxWireBytes(capacities) + Encoder::kFinishOverhead;
  Encoder kept(bound, bound / 4U, true);
  const auto copy = [&] {
    kept.Begin();
    return kept.Finish(Copy(kept, *value), nullptr);
  };
  static_cast<void>(copy());  // warm (vtable dedup scratch)
  const auto before = g_allocations.load();
  const auto bytes = copy();
  EXPECT_EQ(g_allocations.load() - before, 0U);
  ASSERT_EQ(kept.error(), EncodeError::kNone);
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(verifier.VerifyBuffer<RunScopeValue>(nullptr));
  const auto *back = flatbuffers::GetRoot<RunScopeValue>(bytes.data());
  EXPECT_EQ(back->scope()->hold_revision(), 4U);
  EXPECT_EQ(back->scope()->rule_id()->string_view(), "part_lost");
  EXPECT_LE(bytes.size(), bound);
}

TEST(LinkSchemaEncode, CopyRefusesAStringOverItsCapacity) {
  // A verified source written without the encoder's checks (flatc's Create*):
  // LinkError.code ("identity", 128 bytes) holds 129; Copy refuses it typed,
  // before it is written, and the encoder copies the next message.
  flatbuffers::FlatBufferBuilder fbb;
  const auto busy = CreateErrorDetailsExecutionControl(fbb);
  const auto error = CreateLinkErrorDirect(fbb, std::string(129U, 'c').c_str(), flatbuffers::nullopt,
                                           ErrorDetails::execution_control, busy.Union(), "host");
  const auto frame = CreateErrorFrame(fbb, error);
  fbb.Finish(CreateL1Frame(fbb, L1Message::error, frame.Union()), L1FrameIdentifier());
  const auto oversized = VerifiedWire({fbb.GetBufferPointer(), fbb.GetSize()});

  const ErrorMessage message;
  Encoder encoder(64U * 1024U, 256U, true);
  const auto valid = VerifiedWire(EncodeOnce(encoder, message.root));
  Encoder copier(64U * 1024U, 256U, true);
  static_cast<void>(CopyOnce(copier, valid));  // warm (vtable dedup scratch)
  const auto before = g_allocations.load();
  EXPECT_TRUE(CopyOnce(copier, oversized).empty());
  EXPECT_EQ(copier.error(), EncodeError::kCapacityExceeded);
  EXPECT_FALSE(CopyOnce(copier, valid).empty());
  EXPECT_EQ(copier.error(), EncodeError::kNone);
  EXPECT_EQ(g_allocations.load() - before, 0U);
}

}  // namespace
