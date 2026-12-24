#pragma once

#include <filesystem>

#include <manyforge_core/types/runtime_contract_manifest.hpp>

namespace manyforge::headless {

/// Holds the package root and the verified runtime-contract manifest set
/// selected before a Manager generation opens ingress. The root stays open as
/// a descriptor for the generation lifetime.
class ManagerPackageGeneration final {
public:
  ManagerPackageGeneration(
      std::filesystem::path package_root,
      manyforge::core::RuntimeContractManifestSetDTO manifest_set);
  ~ManagerPackageGeneration();

  ManagerPackageGeneration(const ManagerPackageGeneration &) = delete;
  ManagerPackageGeneration &operator=(const ManagerPackageGeneration &) =
      delete;

  [[nodiscard]] const std::filesystem::path &package_root() const noexcept;
  /// Internal descriptor-minted view retained for the generation lifetime.
  /// This is not a canonicalized operator pathname.
  [[nodiscard]] std::filesystem::path descriptor_bound_root() const;
  [[nodiscard]] const manyforge::core::RuntimeContractManifestSetDTO &
  manifest_set() const noexcept;

private:
  std::filesystem::path package_root_;
  manyforge::core::RuntimeContractManifestSetDTO manifest_set_;
  int root_descriptor_{-1};
};

} // namespace manyforge::headless
