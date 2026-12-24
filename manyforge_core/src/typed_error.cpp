#include "manyforge_core/types/typed_error.hpp"

#include <manyforge_link_schema/error_details_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>

#include <flatbuffers/flatbuffers.h>

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>

namespace manyforge::core {

namespace {

/// An empty table, read as any details arm with no member set (every arm's
/// members are omittable, OD-520). Built once.
const void *EmptyTable() {
  static const flatbuffers::FlatBufferBuilder kEmpty = [] {
    flatbuffers::FlatBufferBuilder builder(64);
    const auto start = builder.StartTable();
    builder.Finish(flatbuffers::Offset<flatbuffers::Table>(builder.EndTable(start)));
    return builder;
  }();
  return flatbuffers::GetRoot<flatbuffers::Table>(kEmpty.GetBufferPointer());
}

/// The arm `code`'s catalog row names (`kErrorShapes`, sorted by code); the
/// `none` arm for a code not listed.
ErrorDetailsArm ArmOf(const std::string_view code) noexcept {
  const auto *const begin = std::begin(link::kErrorShapes);
  const auto *const end = std::end(link::kErrorShapes);
  const auto *const row = std::lower_bound(
      begin, end, code, [](const link::ErrorShapeRow &r, const std::string_view c) { return r.code < c; });
  return row != end && row->code == code ? row->arm : ErrorDetailsArm::none;
}

}  // namespace

flatbuffers::Offset<link::LinkError> WholeLinkError(flatbuffers::FlatBufferBuilder &builder,
                                                    const ErrorDTO &error) {
  const auto *source = &error;
  ErrorDTO whole;
  if (error.details.type == ErrorDetailsArm::NONE) {
    whole = error;
    whole.details = EmptyDetailsOf(whole.code);
    source = &whole;
  }
  return link::LinkError::Pack(builder, source);
}

void PackLinkError(flatbuffers::FlatBufferBuilder &builder, const ErrorDTO &error) {
  builder.Finish(WholeLinkError(builder, error));
}

namespace {

const flatbuffers::Table *Root(const flatbuffers::FlatBufferBuilder &builder) {
  return reinterpret_cast<const flatbuffers::Table *>(
      flatbuffers::GetRoot<link::LinkError>(builder.GetBufferPointer()));
}

}  // namespace

link::ErrorDetailsUnion EmptyDetailsOf(const std::string_view code) {
  link::ErrorDetailsUnion details;
  details.type = ArmOf(code);
  details.value = link::ErrorDetailsUnion::UnPack(EmptyTable(), details.type, nullptr);
  return details;
}

content_identity::CanonicalValue ErrorCanonicalValue(const ErrorDTO &error) {
  flatbuffers::FlatBufferBuilder builder;
  PackLinkError(builder, error);
  static const int kIndex = link::schema_json::TableIndex("LinkError");
  return link::schema_json::ToCanonicalValue(Root(builder), kIndex);
}

content_identity::CanonicalValue ErrorLeanCanonicalValue(const ErrorDTO &error) {
  flatbuffers::FlatBufferBuilder whole;
  PackLinkError(whole, error);
  // The lean copy: its bytes are bounded by kLinkErrorMaxWireBytes; 64
  // pending offsets cover an error's details members (as the engine's copy).
  link::Encoder encoder(link::catalog::kLinkErrorMaxWireBytes + link::Encoder::kFinishOverhead, 64U,
                        false);
  encoder.Begin();
  const auto root = link::Copy(encoder, *flatbuffers::GetRoot<link::LinkError>(whole.GetBufferPointer()));
  const auto bytes = encoder.Finish(root, nullptr);
  if (encoder.failed() || bytes.empty())
    throw std::length_error("error passes its schema capacities (lean encoder refusal " +
                            std::to_string(static_cast<int>(encoder.error())) + ")");
  static const int kIndex = link::schema_json::TableIndex("LinkError");
  return link::schema_json::ToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table *>(flatbuffers::GetRoot<link::LinkError>(bytes.data())),
      kIndex);
}

ErrorDTO ErrorFromCanonicalValue(const content_identity::CanonicalValue &value) {
  static const int kIndex = link::schema_json::TableIndex("LinkError");
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(flatbuffers::Offset<link::LinkError>(
      link::schema_json::FromCanonicalValue(builder, kIndex, value).o));
  ErrorDTO error;
  flatbuffers::GetRoot<link::LinkError>(builder.GetBufferPointer())->UnPackTo(&error);
  return error;
}

std::string ErrorJson(const ErrorDTO &error) {
  flatbuffers::FlatBufferBuilder builder;
  PackLinkError(builder, error);
  static const int kIndex = link::schema_json::TableIndex("LinkError");
  return link::schema_json::CanonicalJson(Root(builder), kIndex);
}

std::uint64_t DrawWriterEpoch() {
  std::random_device device;
  std::uint64_t epoch = 0U;
  while (epoch == 0U)
    epoch = (static_cast<std::uint64_t>(device()) << 32U) | static_cast<std::uint64_t>(device());
  return epoch;
}

std::string ErrorReferenceText(const ErrorReference &reference) {
  std::array<char, 40> text{};
  const auto count = std::snprintf(text.data(), text.size(), "%016" PRIx64 "-%" PRIu64,
                                   reference.writer_epoch, reference.sequence);
  return std::string(text.data(), static_cast<std::size_t>(count));
}

std::string ProblemError::ProblemJson(const ValidationProblem &problem) {
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(link::ValidationProblem::Pack(builder, &problem));
  return link::schema_json::CanonicalJsonOf(
      flatbuffers::GetRoot<link::ValidationProblem>(builder.GetBufferPointer()), "ValidationProblem");
}

}  // namespace manyforge::core
