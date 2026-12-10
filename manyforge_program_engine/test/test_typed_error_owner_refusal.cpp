// S2b A5 (OD-494 (11), OD-491): an owner's no-effect refusal (`accepted:
// false` with its ExecutionError) keeps its code, message, producer and every
// details member when it becomes the engine's TypedError.

#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <gtest/gtest.h>

#include <string>

namespace manyforge::program_engine::test {
namespace {

namespace sj = link::schema_json;
using Object = CanonicalValue::Object;

/// A verified ExecutionError built from its JSON (the schema's reader).
struct OwnerError {
  explicit OwnerError(const CanonicalValue &json) {
    builder.Finish(flatbuffers::Offset<link::ExecutionError>(
        sj::FromCanonicalValue(builder, sj::TableIndex("ExecutionError"), json).o));
  }
  [[nodiscard]] const link::ExecutionError &error() const {
    return *flatbuffers::GetRoot<link::ExecutionError>(builder.GetBufferPointer());
  }
  flatbuffers::FlatBufferBuilder builder;
};

[[nodiscard]] const CanonicalValue *Find(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return &value;
  return nullptr;
}

TEST(TypedErrorOwnerRefusal, KeepsCodeMessageProducerAndEveryDetailsMember) {
  const OwnerError owner(CanonicalValue(Object{
      {"code", CanonicalValue(std::string("owner_refused_for_test"))},
      {"message", CanonicalValue(std::string("the owner refused"))},
      {"details", CanonicalValue(Object{{"reason", CanonicalValue(std::string("not_eligible"))},
                                        {"component_id", CanonicalValue(std::string("lite6_main"))},
                                        {"effect", CanonicalValue(std::string("none"))},
                                        {"extra_member", CanonicalValue(std::string("kept"))}})},
      {"producer", CanonicalValue(std::string("execution_host"))},
  }));
  const TypedError typed = TypedError::OfExecutionError(owner.error());
  ASSERT_FALSE(typed.empty());
  EXPECT_EQ(typed.code(), "owner_refused_for_test");
  EXPECT_EQ(typed.message(), "the owner refused");
  EXPECT_EQ(typed.producer(), "execution_host");
  const Object details = PresentedDetails(typed);
  for (const auto &[name, text] : {std::pair{"reason", "not_eligible"}, std::pair{"component_id", "lite6_main"},
                                   std::pair{"effect", "none"}, std::pair{"extra_member", "kept"}}) {
    const CanonicalValue *value = Find(details, name);
    ASSERT_NE(value, nullptr) << name;
    ASSERT_TRUE(value->is_string()) << name;
    EXPECT_EQ(value->as_string(), text) << name;
  }
}

TEST(TypedErrorOwnerRefusal, AnErrorWithoutProducerHasNone) {
  const OwnerError owner(CanonicalValue(Object{
      {"code", CanonicalValue(std::string("owner_refused_for_test"))},
      {"message", CanonicalValue(std::string("refused"))},
      {"details", CanonicalValue(Object{})},
  }));
  const TypedError typed = TypedError::OfExecutionError(owner.error());
  EXPECT_EQ(typed.code(), "owner_refused_for_test");
  EXPECT_TRUE(typed.producer().empty());
}

// Defect D1 (OD-491): a message over LinkError's `message` capacity keeps the
// failure, its message cut to the capacity and marked `truncated`; never an
// empty error.
TEST(TypedErrorOwnerRefusal, AMessageOverItsCapacityIsCutAndMarked) {
  const std::string message(4096U, 'm');
  const TypedError typed = TypedError::Plain("program_node_failed", message, "program_engine");
  ASSERT_FALSE(typed.empty());
  EXPECT_EQ(typed.code(), "program_node_failed");
  EXPECT_EQ(typed.producer(), "program_engine");
  EXPECT_EQ(typed.message(), message.substr(0U, static_cast<std::size_t>(link::TextCapacity::message)));
  ASSERT_TRUE(typed.error().truncated().has_value());
  EXPECT_TRUE(*typed.error().truncated());
}

}  // namespace
}  // namespace manyforge::program_engine::test
