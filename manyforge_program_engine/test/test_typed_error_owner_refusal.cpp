// S2b A5 (OD-494 (11), OD-491), OD-520: an owner's no-effect refusal
// (`accepted: false` with its LinkError) keeps its code, reason, details arm
// with every member, producer, cause and external text when it becomes the
// engine's TypedError; an engine-built error keeps external text cut at its
// ceiling and marked (C19), and a cause arm named by its type alone encodes
// as that arm without members.

#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>

namespace manyforge::program_engine::test {
namespace {

namespace sj = link::schema_json;
using Object = CanonicalValue::Object;

/// A verified LinkError built from its JSON (the schema's reader).
struct OwnerError {
  explicit OwnerError(const CanonicalValue &json) {
    builder.Finish(flatbuffers::Offset<link::LinkError>(
        sj::FromCanonicalValue(builder, sj::TableIndex("LinkError"), json).o));
  }
  [[nodiscard]] const link::LinkError &error() const {
    return *flatbuffers::GetRoot<link::LinkError>(builder.GetBufferPointer());
  }
  flatbuffers::FlatBufferBuilder builder;
};

[[nodiscard]] CanonicalValue Text(const std::string &text) { return CanonicalValue(text); }

TEST(TypedErrorOwnerRefusal, KeepsCodeReasonArmProducerCauseAndExternalText) {
  // 128 'c', '/', 128 't' (257 bytes), built in a named string: GCC 13 reads the
  // temporaries of `string + "/" + string` as out of bounds (-Warray-bounds).
  std::string long_key(257U, 'c');
  long_key[128U] = '/';
  std::fill(long_key.begin() + 129, long_key.end(), 't');
  const OwnerError owner(CanonicalValue(Object{
      {"code", Text("engine_link_capacity_exceeded")},
      {"reason", Text("run_routes_full")},
      {"details", CanonicalValue(Object{{"bound", CanonicalValue(4.0)}, {"element", Text("target")},
                                        {"key", Text(long_key)}})},
      {"producer", Text("execution_host")},
      {"cause", CanonicalValue(Object{{"code", Text("owner_refused_for_test")},
                                      {"producer", Text("kernel")}})},
      {"external_text", CanonicalValue(Object{{"text", Text("the owner's own words")}, {"cut", CanonicalValue(true)}})},
  }));
  const TypedError typed = TypedError::CopyOf(owner.error());
  ASSERT_FALSE(typed.empty());
  EXPECT_EQ(typed.code(), "engine_link_capacity_exceeded");
  EXPECT_EQ(typed.reason(), std::optional<ErrorReason>(ErrorReason::run_routes_full));
  EXPECT_EQ(typed.producer(), "execution_host");
  const auto *limit = typed.error().details_as_size_limit();
  ASSERT_NE(limit, nullptr);
  EXPECT_EQ(limit->bound(), std::optional<std::int64_t>(4));
  EXPECT_EQ(limit->element(), std::optional<link::ErrorDetailsSizeLimitElement>(link::ErrorDetailsSizeLimitElement::target));
  ASSERT_NE(limit->key(), nullptr);
  EXPECT_EQ(limit->key()->size(), 257U);
  ASSERT_NE(typed.cause(), nullptr);
  EXPECT_EQ(typed.cause()->code()->string_view(), "owner_refused_for_test");
  ASSERT_NE(typed.external_text(), nullptr);
  EXPECT_EQ(typed.external_text()->text()->string_view(), "the owner's own words");
  EXPECT_TRUE(typed.external_text()->cut());
  // The same error, whole, through the canonical writer.
  EXPECT_EQ(ErrorJson(typed), sj::CanonicalJsonOf(&owner.error(), "LinkError"));
}

TEST(TypedErrorOwnerRefusal, AnErrorWithoutProducerTakesTheGivenOne) {
  const OwnerError owner(CanonicalValue(Object{
      {"code", Text("owner_refused_for_test")},
      {"details", CanonicalValue(Object{})},
      {"producer", Text("")},  // required; empty until the owner's boundary names it
  }));
  EXPECT_TRUE(TypedError::CopyOf(owner.error()).producer().empty());
  const TypedError typed = TypedError::CopyOf(owner.error(), "execution_host");
  EXPECT_EQ(typed.code(), "owner_refused_for_test");
  EXPECT_EQ(typed.producer(), "execution_host");
}

// Defect D1 (OD-491), C19: text from outside over its ceiling keeps the
// failure, the text cut to the ceiling and marked `cut`; never an empty
// error.
TEST(TypedErrorOwnerRefusal, ExternalTextOverItsCeilingIsCutAndMarked) {
  const std::string said(4096U, 'm');
  ErrorParts parts;
  parts.producer = "program_engine";
  parts.external_text = said;
  const TypedError typed = TypedError::Make("program_node_failed", std::nullopt, parts);
  ASSERT_FALSE(typed.empty());
  EXPECT_EQ(typed.code(), "program_node_failed");
  EXPECT_EQ(typed.producer(), "program_engine");
  ASSERT_NE(typed.external_text(), nullptr);
  EXPECT_EQ(typed.external_text()->text()->size(), link::kExternalTextBytes);
  EXPECT_TRUE(typed.external_text()->cut());
}

// E-1, OD-547 (3): a built cause (a rule row's {code, reason}) encodes as
// its code, reason and producer; a cause carries no details.
TEST(TypedErrorOwnerRefusal, ABuiltCauseEncodesWithoutDetails) {
  link::ErrorCauseIn row;
  row.code = "interrupt_fault";
  ErrorParts parts;
  parts.cause = &row;
  const TypedError typed = TypedError::Make("motion_interrupt_stop_failed", std::nullopt, parts);
  ASSERT_FALSE(typed.empty());
  ASSERT_NE(typed.cause(), nullptr);
  EXPECT_EQ(typed.cause()->code()->string_view(), "interrupt_fault");
  EXPECT_EQ(typed.cause()->reference(), nullptr);
}

// OD-547 (1), (4): an error the engine makes carries the engine's writer
// epoch and the next sequence (from 1 per process, increasing); an error
// from a peer keeps the reference it came with.
TEST(TypedErrorOwnerRefusal, AnEngineErrorCarriesTheEnginesReferenceWithIncreasingSequences) {
  const std::uint64_t epoch = EngineErrorReferences().writer_epoch();
  EXPECT_NE(epoch, 0U);
  const TypedError first = TypedError::Make("motion_interrupt_stop_failed");
  const TypedError second = TypedError::Make("motion_interrupt_stop_failed");
  const link::ErrorReference *a = first.error().reference();
  const link::ErrorReference *b = second.error().reference();
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(a->writer_epoch(), epoch);
  EXPECT_EQ(b->writer_epoch(), epoch);
  EXPECT_GE(a->sequence(), 1U);
  EXPECT_GT(b->sequence(), a->sequence());
  // A copy keeps the reference; it is not minted again.
  const TypedError copy = TypedError::CopyOf(first.error());
  ASSERT_NE(copy.error().reference(), nullptr);
  EXPECT_EQ(copy.error().reference()->sequence(), a->sequence());
}

TEST(TypedErrorOwnerRefusal, APeersErrorKeepsItsOwnReference) {
  const OwnerError owner(CanonicalValue(Object{
      {"code", Text("motion_interrupt_stop_failed")},
      {"details", CanonicalValue(Object{})},
      {"producer", Text("execution_host")},
      {"reference", CanonicalValue(Object{{"writer_epoch", CanonicalValue(7.0)}, {"sequence", CanonicalValue(9.0)}})},
  }));
  const TypedError typed = TypedError::CopyOf(owner.error());
  EXPECT_EQ(typed.producer(), "execution_host");
  ASSERT_NE(typed.error().reference(), nullptr);
  EXPECT_EQ(typed.error().reference()->writer_epoch(), 7U);
  EXPECT_EQ(typed.error().reference()->sequence(), 9U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
