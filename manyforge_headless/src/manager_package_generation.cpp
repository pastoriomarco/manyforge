#include "manyforge_headless/manager_package_generation.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <string>
#include <system_error>
#include <utility>

#include <manyforge_core/runtime_contract_manifest_codec.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::headless {
namespace {

using manyforge::core::RuntimeContractManifestSetDTO;

[[nodiscard]] std::filesystem::path
CanonicalPlainDirectory(std::filesystem::path path) {
  std::error_code error;
  const auto direct = std::filesystem::symlink_status(path, error);
  if (error || std::filesystem::is_symlink(direct) ||
      !std::filesystem::is_directory(direct)) {
    throw manyforge::core::ProblemError("package_root",
                                        manyforge::core::ProblemKind::not_allowed);
  }
  auto canonical = std::filesystem::canonical(path, error);
  if (error || !canonical.is_absolute()) {
    throw manyforge::core::ProblemError("package_root",
                                        manyforge::core::ProblemKind::not_canonical);
  }
  const auto canonical_status =
      std::filesystem::symlink_status(canonical, error);
  if (error || std::filesystem::is_symlink(canonical_status) ||
      !std::filesystem::is_directory(canonical_status)) {
    throw manyforge::core::ProblemError("package_root",
                                        manyforge::core::ProblemKind::invalid_value);
  }
  return canonical;
}

void RequireDirectory(const int descriptor) {
  struct stat status {};
  if (::fstat(descriptor, &status) != 0) {
    throw std::system_error(errno, std::generic_category(),
                            "inspect Manager package root");
  }
  if (!S_ISDIR(status.st_mode)) {
    throw manyforge::core::ProblemError("package_root",
                                        manyforge::core::ProblemKind::wrong_type);
  }
}

} // namespace

ManagerPackageGeneration::ManagerPackageGeneration(
    std::filesystem::path package_root,
    RuntimeContractManifestSetDTO manifest_set)
    : package_root_(CanonicalPlainDirectory(std::move(package_root))),
      manifest_set_(std::move(manifest_set)) {
  const auto verified =
      manyforge::core::VerifyRuntimeContractManifestSet(manifest_set_);
  if (!verified.ok()) {
    throw manyforge::core::ProblemError(
        "manifest_set", manyforge::core::ProblemKind::invalid_value);
  }
  root_descriptor_ = ::open(package_root_.c_str(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (root_descriptor_ < 0) {
    throw std::system_error(errno, std::generic_category(),
                            "open Manager package root");
  }
  try {
    RequireDirectory(root_descriptor_);
  } catch (...) {
    static_cast<void>(::close(root_descriptor_));
    root_descriptor_ = -1;
    throw;
  }
}

ManagerPackageGeneration::~ManagerPackageGeneration() {
  if (root_descriptor_ >= 0) {
    static_cast<void>(::close(root_descriptor_));
  }
}

const std::filesystem::path &
ManagerPackageGeneration::package_root() const noexcept {
  return package_root_;
}

std::filesystem::path ManagerPackageGeneration::descriptor_bound_root() const {
  if (root_descriptor_ < 0) {
    throw manyforge::core::ProblemError(
        "package_root_descriptor", manyforge::core::ProblemKind::invalid_value);
  }
  struct stat status {};
  if (::fstat(root_descriptor_, &status) != 0 || !S_ISDIR(status.st_mode)) {
    throw manyforge::core::ProblemError(
        "package_root_descriptor", manyforge::core::ProblemKind::wrong_type);
  }
  return std::filesystem::path("/proc/self/fd") /
         std::to_string(root_descriptor_);
}

const RuntimeContractManifestSetDTO &
ManagerPackageGeneration::manifest_set() const noexcept {
  return manifest_set_;
}

} // namespace manyforge::headless
