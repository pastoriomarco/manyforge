// The engine links' envelope: verify, hello, cold-path encoders and the
// request-id rule; see engine_link.hpp.

#include "manyforge_private_stream/engine_link.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/l3_link_encode.generated.hpp>

#include <flatbuffers/flatbuffers.h>

#include <algorithm>
#include <iterator>
#include <utility>

namespace manyforge::engine_link {
namespace {

namespace cat = link::catalog;

[[nodiscard]] bool VerifyRoot(const std::span<const std::uint8_t> bytes, const std::uint32_t max_depth,
                              const std::uint32_t max_tables,
                              bool (*verify)(flatbuffers::Verifier &)) noexcept {
  flatbuffers::Verifier::Options options;
  options.max_depth = max_depth;
  options.max_tables = max_tables;
  flatbuffers::Verifier verifier(bytes.data(), bytes.size(), options);
  return verify(verifier);
}

// --- cold encoders ---------------------------------------------------------

/// A cold encoder bounded by the link's answer bound (the larger of its two:
/// every link's answer bound is at least its request bound).
[[nodiscard]] link::Encoder ColdEncoder(const Link which) {
  switch (which) {
    case Link::kL1:
      return link::Encoder(cat::kL1FrameAnswerBytes, cat::kL1FrameAnswerOffsets, false);
    case Link::kL2:
      return link::Encoder(cat::kL2FrameAnswerBytes, cat::kL2FrameAnswerOffsets, false);
    case Link::kL3:
      break;
  }
  return link::Encoder(cat::kL3FrameAnswerBytes, cat::kL3FrameAnswerOffsets, false);
}

/// One message of `which` whose root's message union value is `message`.
template <class Message>
[[nodiscard]] std::optional<std::string> Finish(const Link which, link::Encoder &encoder,
                                                const Message type, const void *message) {
  // `encoder` is a fresh ColdEncoder: a refusal's error is built into it
  // before its frame (EncodeError).
  std::span<const std::uint8_t> bytes;
  switch (which) {
    case Link::kL1: {
      link::L1FrameIn root;
      root.message = {static_cast<link::L1Message>(type), message};
      bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
      break;
    }
    case Link::kL2: {
      link::L2FrameIn root;
      root.message = {static_cast<link::L2Message>(type), message};
      bytes = encoder.Finish(link::Encode(encoder, root), link::L2FrameIdentifier());
      break;
    }
    case Link::kL3: {
      link::L3FrameIn root;
      root.message = {static_cast<link::L3Message>(type), message};
      bytes = encoder.Finish(link::Encode(encoder, root), link::L3FrameIdentifier());
      break;
    }
  }
  if (encoder.failed() || bytes.empty()) return std::nullopt;
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

/// The union index of the hello, the error frame and the result in each
/// link's message union.
struct MessageIndex {
  std::uint8_t hello;
  std::uint8_t error;
  std::uint8_t result;
};

[[nodiscard]] MessageIndex IndexOf(const Link which) noexcept {
  switch (which) {
    case Link::kL1:
      return {static_cast<std::uint8_t>(link::L1Message::hello),
              static_cast<std::uint8_t>(link::L1Message::error),
              static_cast<std::uint8_t>(link::L1Message::result)};
    case Link::kL2:
      return {static_cast<std::uint8_t>(link::L2Message::hello),
              static_cast<std::uint8_t>(link::L2Message::error),
              static_cast<std::uint8_t>(link::L2Message::result)};
    case Link::kL3:
      break;
  }
  return {static_cast<std::uint8_t>(link::L3Message::hello),
          static_cast<std::uint8_t>(link::L3Message::error),
          static_cast<std::uint8_t>(link::L3Message::result)};
}

}  // namespace

std::string_view RoleName(const Role role) noexcept { return link::EnumNameRole(role); }

std::uint32_t SchemaVersion(const Link which) noexcept {
  switch (which) {
    case Link::kL1:
      return cat::kL1FrameSchemaVersion;
    case Link::kL2:
      return cat::kL2FrameSchemaVersion;
    case Link::kL3:
      break;
  }
  return cat::kL3FrameSchemaVersion;
}

bool Verify(const Link which, const std::span<const std::uint8_t> bytes) noexcept {
  switch (which) {
    case Link::kL1:
      return VerifyRoot(bytes, cat::kL1FrameVerifierMaxDepth, cat::kL1FrameVerifierMaxTables,
                        &link::VerifyL1FrameBuffer);
    case Link::kL2:
      return VerifyRoot(bytes, cat::kL2FrameVerifierMaxDepth, cat::kL2FrameVerifierMaxTables,
                        &link::VerifyL2FrameBuffer);
    case Link::kL3:
      break;
  }
  return VerifyRoot(bytes, cat::kL3FrameVerifierMaxDepth, cat::kL3FrameVerifierMaxTables,
                    &link::VerifyL3FrameBuffer);
}

const link::Hello *HelloOf(const Link which, const std::string_view verified) noexcept {
  switch (which) {
    case Link::kL1:
      return link::GetL1Frame(verified.data())->message_as_hello();
    case Link::kL2:
      return link::GetL2Frame(verified.data())->message_as_hello();
    case Link::kL3:
      break;
  }
  return link::GetL3Frame(verified.data())->message_as_hello();
}

const link::LinkError *ErrorOf(const Link which, const std::string_view verified) noexcept {
  const link::ErrorFrame *frame = nullptr;
  switch (which) {
    case Link::kL1:
      frame = link::GetL1Frame(verified.data())->message_as_error();
      break;
    case Link::kL2:
      frame = link::GetL2Frame(verified.data())->message_as_error();
      break;
    case Link::kL3:
      frame = link::GetL3Frame(verified.data())->message_as_error();
      break;
  }
  return frame != nullptr ? frame->error() : nullptr;
}

HelloCheck CheckHello(const Link which, const link::Hello &hello, const Role expected,
                      const std::string_view application_start_id) noexcept {
  if (hello.schema_version() != SchemaVersion(which)) return HelloCheck::kSchemaVersionMismatch;
  if (hello.role() != expected) return HelloCheck::kWrongRole;
  if (hello.application_start_id()->string_view() != application_start_id)
    return HelloCheck::kOtherApplicationStart;
  return HelloCheck::kAccepted;
}

std::string EncodeHello(const Link which, const Role role, const std::string_view application_start_id,
                        const std::uint32_t owner_routes) {
  link::HelloIn hello;
  hello.role = role;
  hello.application_start_id = application_start_id;
  hello.schema_version = SchemaVersion(which);
  hello.owner_routes = owner_routes;
  auto encoder = ColdEncoder(which);
  // A hello is a role, a 16-hex start id and a number: far inside any bound.
  return Finish(which, encoder, IndexOf(which).hello, &hello).value_or(std::string());
}

link::ErrorDetails ArmOf(const std::string_view code) noexcept {
  const auto *const begin = std::begin(link::kErrorShapes);
  const auto *const end = std::end(link::kErrorShapes);
  const auto *row = std::lower_bound(begin, end, code, [](const link::ErrorShapeRow &r, const std::string_view c) {
    return r.code < c;
  });
  return row != end && row->code == code ? row->arm : link::ErrorDetails::none;
}

flatbuffers::Offset<link::LinkError> EncodeError(link::Encoder &encoder, const LinkErrorIn &error) {
  if (!error.built.IsNull() || error.details.value != nullptr || !error.details.built.IsNull())
    return link::Encode(encoder, error);
  // The arm named by its type alone: an empty table of that arm.
  LinkErrorIn in = error;
  if (encoder.failed() || !encoder.Reserve(cat::kErrorDetailsNoneMaxWireBytes)) return {};
  auto &fbb = encoder.builder();
  in.details.built = flatbuffers::Offset<void>(fbb.EndTable(fbb.StartTable()));
  return link::Encode(encoder, in);
}

std::optional<std::string> EncodeErrorFrame(const Link which, const LinkErrorIn &error) {
  auto encoder = ColdEncoder(which);
  LinkErrorIn built;
  built.built = EncodeError(encoder, error);
  link::ErrorFrameIn frame;
  frame.error = &built;
  return Finish(which, encoder, IndexOf(which).error, &frame);
}

namespace {

/// A refused request's result of `which` whose error `build` writes into the
/// frame's own encoder (an input view, or a verified error copied whole).
template <class Build>
[[nodiscard]] std::optional<std::string> RefusalOf(const Link which, const std::uint64_t request_id,
                                                   Build &&build) {
  auto encoder = ColdEncoder(which);
  LinkErrorIn in;
  in.built = build(encoder);
  switch (which) {
    case Link::kL1: {
      link::L1ResultFrameIn frame;
      frame.request_id = request_id;
      frame.error = &in;
      return Finish(which, encoder, IndexOf(which).result, &frame);
    }
    case Link::kL2: {
      link::L2ResultFrameIn frame;
      frame.request_id = request_id;
      frame.error = &in;
      return Finish(which, encoder, IndexOf(which).result, &frame);
    }
    case Link::kL3:
      break;
  }
  link::L3ResultFrameIn frame;
  frame.request_id = request_id;
  frame.error = &in;
  return Finish(which, encoder, IndexOf(which).result, &frame);
}

}  // namespace

std::optional<std::string> EncodeRefusal(const Link which, const std::uint64_t request_id,
                                         const LinkErrorIn &error) {
  return RefusalOf(which, request_id, [&error](link::Encoder &encoder) { return EncodeError(encoder, error); });
}

std::optional<std::string> EncodeRefusal(const Link which, const std::uint64_t request_id,
                                         const link::LinkError &error) {
  return RefusalOf(which, request_id, [&error](link::Encoder &encoder) { return link::Copy(encoder, error); });
}

namespace {

/// `refused` (an encoded refusal), else the profile's defect refusal.
[[nodiscard]] std::string OrDefect(const ReceiverProfile &profile, const std::uint64_t request_id,
                                   std::optional<std::string> refused) {
  if (refused.has_value()) return std::move(*refused);
  // A member over its schema capacity: its producer's defect (a refusal at
  // its schema maxima fits the link's bound: TypedErrorMaxWireBytes).
  // OD-506 (83) L2: the reason names the defect case.
  return *EncodeRefusal(profile.link, request_id,
                        CodeError(profile.frame_too_large_code, link::ErrorReason::member_over_capacity,
                                  profile.producer));
}

}  // namespace

std::string EncodeReceiverRefusal(const ReceiverProfile &profile, const std::uint64_t request_id,
                                  const LinkErrorIn &error) {
  return OrDefect(profile, request_id, EncodeRefusal(profile.link, request_id, error));
}

std::string EncodeReceiverRefusal(const ReceiverProfile &profile, const std::uint64_t request_id,
                                  const link::LinkError &error) {
  return OrDefect(profile, request_id, EncodeRefusal(profile.link, request_id, error));
}

FactView FactOf(const Link which, const std::string_view frame) noexcept {
  switch (which) {
    case Link::kL1:
      if (const auto *fact = link::GetL1Frame(frame.data())->message_as_fact())
        return {static_cast<std::uint8_t>(fact->fact_type()), fact->fact()};
      return {};
    case Link::kL2:
      if (const auto *fact = link::GetL2Frame(frame.data())->message_as_fact())
        return {static_cast<std::uint8_t>(fact->fact_type()), fact->fact()};
      return {};
    case Link::kL3:
      break;
  }
  return {};  // L3 carries no facts.
}

cat::FactForm FactFormOf(const Link which, const FactView fact) noexcept {
  if (which == Link::kL1) return cat::FactFormOf(static_cast<link::L1Fact>(fact.type));
  if (which == Link::kL2) return cat::FactFormOf(static_cast<link::L2Fact>(fact.type));
  return cat::FactForm::kLatest;
}

bool FactScopeSame(const Link which, const FactView first, const FactView other) noexcept {
  if (which == Link::kL1)
    return cat::FactScopeSame(static_cast<link::L1Fact>(first.type), first.fact, other.fact);
  if (which == Link::kL2)
    return cat::FactScopeSame(static_cast<link::L2Fact>(first.type), first.fact, other.fact);
  return true;
}

namespace {

/// Writes `entries` into the frame's placeholders (common.fbs struct
/// FactEdge, filled in place) and sets `edge_count`, which the producer wrote
/// as ~0u (`mutate_edge_count` is false otherwise).
template <class FactFrame>
[[nodiscard]] bool FillFactEdges(FactFrame *fact, const std::span<const FactEdgeEntry> entries) noexcept {
  if (fact == nullptr || fact->edge_count() != ~std::uint32_t{0U}) return false;
  auto *edges = fact->mutable_edges();
  if (edges == nullptr || entries.size() > edges->size()) return false;
  for (flatbuffers::uoffset_t i = 0U; i < entries.size(); ++i) {
    const FactEdgeEntry &entry = entries[i];
    // FlatBuffers types a struct-vector element `const T *` even when mutable.
    *const_cast<link::FactEdge *>(edges->GetMutableObject(i)) =
        link::FactEdge(entry.row, entry.member, entry.element, entry.value);
  }
  return fact->mutate_edge_count(static_cast<std::uint32_t>(entries.size()));
}

}  // namespace

bool SetFactEdges(const Link which, std::string &frame, const std::span<const FactEdgeEntry> entries) noexcept {
  switch (which) {
    case Link::kL1: {
      auto *root = flatbuffers::GetMutableRoot<link::L1Frame>(frame.data());
      if (root->message_type() != link::L1Message::fact) return false;
      return FillFactEdges(static_cast<link::L1FactFrame *>(root->mutable_message()), entries);
    }
    case Link::kL2: {
      auto *root = flatbuffers::GetMutableRoot<link::L2Frame>(frame.data());
      if (root->message_type() != link::L2Message::fact) return false;
      return FillFactEdges(static_cast<link::L2FactFrame *>(root->mutable_message()), entries);
    }
    case Link::kL3:
      break;
  }
  return false;  // L3 carries no facts.
}

const link::RunCapacityNotice *RunCapacityOf(const Link which, const std::string_view verified) noexcept {
  switch (which) {
    case Link::kL1:
      return nullptr;  // L1 carries it in `open_run` / `close_run`.
    case Link::kL2:
      return link::GetL2Frame(verified.data())->message_as_run_capacity();
    case Link::kL3:
      break;
  }
  return link::GetL3Frame(verified.data())->message_as_run_capacity();
}

const link::L1RequestFrame *L1RequestOf(const std::string_view verified) noexcept {
  return link::GetL1Frame(verified.data())->message_as_request();
}

const link::L2RequestFrame *L2RequestOf(const std::string_view verified) noexcept {
  return link::GetL2Frame(verified.data())->message_as_request();
}

const link::L3RequestFrame *L3RequestOf(const std::string_view verified) noexcept {
  return link::GetL3Frame(verified.data())->message_as_request();
}

const link::L1RequestFrame *ReceivedRequest::l1() const noexcept {
  return link_ == Link::kL1 ? L1RequestOf(bytes_) : nullptr;
}

const link::L2RequestFrame *ReceivedRequest::l2() const noexcept {
  return link_ == Link::kL2 ? L2RequestOf(bytes_) : nullptr;
}

const link::L3RequestFrame *ReceivedRequest::l3() const noexcept {
  return link_ == Link::kL3 ? L3RequestOf(bytes_) : nullptr;
}

std::uint64_t ReceivedRequest::request_id() const noexcept {
  switch (link_) {
    case Link::kL1:
      return l1()->request_id();
    case Link::kL2:
      return l2()->request_id();
    case Link::kL3:
      break;
  }
  return l3()->request_id();
}

std::optional<std::uint64_t> ReceivedRequest::program_run_id() const noexcept {
  const auto read = [](const auto *frame) -> std::optional<std::uint64_t> {
    const auto run = frame->program_run_id();
    if (!run.has_value()) return std::nullopt;
    return run.value();
  };
  switch (link_) {
    case Link::kL1:
      return read(l1());
    case Link::kL2:
      return read(l2());
    case Link::kL3:
      break;
  }
  return read(l3());
}

}  // namespace manyforge::engine_link
