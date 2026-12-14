#include <manyforge_headless/manager_package_generation.hpp>

#include <gtest/gtest.h>

#include <filesystem>
#include <cstdlib>
#include <string>
#include <stdexcept>
#include <vector>

#include <manyforge_core/types/typed_error.hpp>

#include <manyforge_core/runtime_contract_manifest_codec.hpp>

namespace manyforge::headless {
namespace {

class TemporaryRoot final {
public:
  TemporaryRoot() {
    path_ = std::filesystem::temp_directory_path() /
            std::filesystem::path("manyforge-manager-package-generation-XXXXXX");
    auto spelling = path_.string();
    spelling.push_back('\0');
    if (::mkdtemp(spelling.data()) == nullptr) {
      throw std::runtime_error("manager package generation mkdtemp failed");
    }
    path_ = spelling.c_str();
  }
  ~TemporaryRoot() { std::filesystem::remove_all(path_); }
  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }

private:
  std::filesystem::path path_;
};

core::RuntimeContractManifestSetDTO Manifest(std::string family) {
  auto offer = core::MakeRuntimeContractOffer(
      core::RuntimeImplementationFamilyId(std::move(family)),
      {core::ApiContractId("manyforge.test.api.v1")}, {});
  EXPECT_TRUE(offer.ok());
  auto manifest =
      core::MakeRuntimeContractManifestSet({std::move(offer.value())});
  EXPECT_TRUE(manifest.ok());
  return std::move(manifest.value());
}

TEST(ManagerPackageGeneration, UnchangedRootAndManifestRemainCurrent) {
  TemporaryRoot root;
  const auto manifest = Manifest("manyforge.test.runtime");
  ManagerPackageGeneration generation(root.path(), manifest);
  EXPECT_EQ(generation.manifest_set(), manifest);
  const auto descriptor_root = generation.descriptor_bound_root();
  EXPECT_TRUE(std::filesystem::is_directory(descriptor_root));
  EXPECT_NE(descriptor_root.generic_string().find("/proc/self/fd/"),
            std::string::npos);
  EXPECT_NO_THROW(generation.RequireCurrent());
  EXPECT_NO_THROW(generation.RequireCurrent());
}

TEST(ManagerPackageGeneration, RootReplacementLatchesRestartRequired) {
  TemporaryRoot holder;
  const auto selected = holder.path() / "selected";
  const auto moved = holder.path() / "moved";
  ASSERT_TRUE(std::filesystem::create_directory(selected));
  const auto manifest = Manifest("manyforge.test.runtime");
  ManagerPackageGeneration generation(selected, manifest);
  std::filesystem::rename(selected, moved);
  ASSERT_TRUE(std::filesystem::create_directory(selected));

  for (int attempt = 0; attempt < 2; ++attempt) {
    try {
      generation.RequireCurrent();
      FAIL() << "replacement must require a full stack restart";
    } catch (const ManagerPackageGenerationRestartRequired &error) {
      EXPECT_EQ(error.error().code, "full_stack_restart_required");
      const auto json = core::ErrorCanonicalValue(error.error());
      const auto *reason = json.find_object_member("reason");
      ASSERT_NE(reason, nullptr);
      EXPECT_EQ(reason->as_string(), "snapshot_integrity_lost");
      const auto *details = json.find_object_member("details");
      ASSERT_NE(details, nullptr);
      ASSERT_TRUE(details->is_object());
      const auto *required_action = details->find_object_member("required_action");
      ASSERT_NE(required_action, nullptr);
      EXPECT_EQ(required_action->as_string(), "complete_stack_stop_start");
      const auto *expected_digest =
          details->find_object_member("expected_manifest_set_digest");
      ASSERT_NE(expected_digest, nullptr);
      EXPECT_EQ(expected_digest->as_string(),
                manifest.manifest_set_digest.value());
      EXPECT_EQ(details->find_object_member("retryable"), nullptr);
    }
  }
}

} // namespace
} // namespace manyforge::headless
