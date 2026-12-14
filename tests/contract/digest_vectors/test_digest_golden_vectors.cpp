// The five cross-language digests against shared golden vectors (OD-470 (aj));
// the Python half is tests/contract/test_digest_golden_vectors.py. Each C++
// site computes sha256 of content_identity::canonical_json over the preimage
// its rule selects (file and lines in each vector's `cpp_site`): the same here.
// The vector file is itself RFC 8785 JSON, so parse_canonical_json reads it
// only if both languages agree on its bytes.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <set>
#include <string>

namespace manyforge::content_identity {
namespace {

CanonicalValue Vectors() {
  std::ifstream file(MANYFORGE_DIGEST_VECTORS, std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (!text.empty() && text.back() == '\n') text.pop_back();
  return parse_canonical_json(text);
}

const std::string &Text(const CanonicalValue &object, std::string_view name) {
  return object.find_object_member(name)->as_string();
}

/// The preimage a vector's rule selects (omit one member, keep named
/// members, or the whole value).
CanonicalValue Preimage(const CanonicalValue &vector) {
  const auto &rule = *vector.find_object_member("rule");
  const auto &document = *vector.find_object_member("document");
  const auto &kind = Text(rule, "kind");
  if (kind == "whole") return document;
  CanonicalValue::Object kept;
  if (kind == "omit_member") {
    const auto &omitted = Text(rule, "member");
    for (const auto &[name, value] : document.as_object())
      if (name != omitted) kept.emplace_back(name, value);
    return CanonicalValue(std::move(kept));
  }
  EXPECT_EQ(kind, "members");
  for (const auto &name : rule.find_object_member("members")->as_array())
    kept.emplace_back(name.as_string(), *document.find_object_member(name.as_string()));
  return CanonicalValue(std::move(kept));
}

TEST(DigestGoldenVectors, TheCppCanonicalFormGivesEachGoldenDigest) {
  const auto vectors = Vectors();
  std::set<std::string> names;
  for (const auto &vector : vectors.find_object_member("vectors")->as_array()) {
    const auto &name = Text(vector, "name");
    names.insert(name);
    const auto preimage = canonical_json(Preimage(vector));
    EXPECT_EQ(preimage, Text(vector, "preimage")) << name;
    EXPECT_EQ(sha256_digest(preimage), Text(vector, "expected")) << name;
    // A document carrying its own digest carries the golden one.
    const auto &document = *vector.find_object_member("document");
    if (document.is_object()) {
      if (const auto *own = document.find_object_member(Text(vector, "digest"))) {
        EXPECT_EQ(own->as_string(), Text(vector, "expected")) << name;
      }
    }
  }
  EXPECT_EQ(names, (std::set<std::string>{"node_catalog", "alarm_descriptor", "prepared_activation_id",
                                          "preview_receipt", "node_policy"}));
}

}  // namespace
}  // namespace manyforge::content_identity
