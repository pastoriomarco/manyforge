// S2.5: the engine's decoder of the Manager's `retained_model_map` read
// (retained_model_map.hpp, deployment RetainedFrameFactsMap): the map's
// bytes are checked against the named product's content digest and parsed
// with the deployment's map parser; nothing else is re-derived.

#include "manyforge_program_engine/retained_model_map.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <gtest/gtest.h>

#include <string>
#include <variant>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;

/// A small map: the empty composed model of a cell without models; its one
/// frame path is the cell frame's own (the verifier requires it).
CanonicalValue Map(const std::string &cell_frame = "world") {
  const CanonicalValue none(CanonicalValue::Array{});
  const CanonicalValue cell_path(CanonicalValue::Array{CanonicalValue(Object{
      {"terminal_frame", CanonicalValue(Object{{"kind", CanonicalValue("cell")},
                                               {"cell_id", CanonicalValue("cell")},
                                               {"compiled_frame_name", CanonicalValue(cell_frame)}})},
      {"segments", none}})});
  return CanonicalValue(Object{
      {"api_version", CanonicalValue("manyforge.composed_model_symbol_role_map.v2")},
      {"cell_id", CanonicalValue("cell")},
      {"cell_frame", CanonicalValue(Object{{"compiled_frame_name", CanonicalValue(cell_frame)}})},
      {"model_occurrences", none},
      {"symbol_rows", none},
      {"reference_rows", none},
      {"coordinate_rows", none},
      {"fixed_connections", none},
      {"frame_paths", cell_path},
      {"control_binding_coordinate_maps", none},
      {"target_role_maps", none},
  });
}

/// The Manager's read: the map carried as its JSON value, the digest of its
/// stored (canonical) bytes.
Object Read(const CanonicalValue &map, const std::string &digest,
            const std::string &product = "cell_composed_model_symbol_role_map") {
  return {{"retained_bundle_id", CanonicalValue("sha256:" + std::string(64U, 'b'))},
          {"model_map_product_id", CanonicalValue(product)},
          {"model_map_content_digest", CanonicalValue(digest)},
          {"model_map", map}};
}

std::string Digest(const CanonicalValue &map) {
  return content_identity::sha256_digest(content_identity::canonical_json(map));
}

TEST(RetainedModelMap, TheNamedProductsBytesAreAccepted) {
  const CanonicalValue map_value = Map();
  const auto decoded = DecodeRetainedModelMap(Read(map_value, Digest(map_value)));
  ASSERT_TRUE(std::holds_alternative<deployment::RetainedFrameFactsMap>(decoded))
      << std::get<TypedError>(decoded).message;
  const auto &map = std::get<deployment::RetainedFrameFactsMap>(decoded);
  EXPECT_EQ(map.product_id().value(), "cell_composed_model_symbol_role_map");
  EXPECT_TRUE(map.targets().empty());
  EXPECT_EQ(map.frame_paths().size(), 1U);  // the cell frame's own path
}

TEST(RetainedModelMap, OneChangedByteIsRefused) {
  // "worle" for "world": one byte of the stored bytes, still a valid map.
  const auto decoded = DecodeRetainedModelMap(Read(Map("worle"), Digest(Map())));
  ASSERT_TRUE(std::holds_alternative<TypedError>(decoded));
  EXPECT_EQ(std::get<TypedError>(decoded).code, "program_applied_selection_invalid");
}

TEST(RetainedModelMap, AnotherProductOrAMissingMemberIsRefused) {
  const std::string digest = Digest(Map());
  EXPECT_TRUE(std::holds_alternative<TypedError>(
      DecodeRetainedModelMap(Read(Map(), digest, "cell_planning_model"))));
  Object missing = Read(Map(), digest);
  missing.pop_back();
  EXPECT_TRUE(std::holds_alternative<TypedError>(DecodeRetainedModelMap(missing)));
}

}  // namespace
}  // namespace manyforge::program_engine
