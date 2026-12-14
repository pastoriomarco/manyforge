#include "manyforge_headless/manager_package_generation.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <map>
#include <system_error>
#include <utility>
#include <manyforge_core/types/typed_error.hpp>

#include <manyforge_core/runtime_contract_manifest_codec.hpp>

namespace manyforge::headless {
namespace {

using manyforge::core::ErrorDTO;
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

[[nodiscard]] int OpenRoot(const std::filesystem::path &root) {
  return ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
}

[[nodiscard]] struct stat Inspect(const int descriptor,
                                  const char *operation) {
  struct stat status {};
  if (::fstat(descriptor, &status) != 0) {
    throw std::system_error(errno, std::generic_category(), operation);
  }
  if (!S_ISDIR(status.st_mode)) {
    throw manyforge::core::ProblemError("package_root",
                                        manyforge::core::ProblemKind::wrong_type);
  }
  return status;
}

} // namespace

ManagerPackageGenerationRestartRequired::
    ManagerPackageGenerationRestartRequired(ErrorDTO error)
    : std::runtime_error(manyforge::core::ErrorJson(error)),
      error_(std::move(error)) {}

const ErrorDTO &
ManagerPackageGenerationRestartRequired::error() const noexcept {
  return error_;
}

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
  root_descriptor_ = OpenRoot(package_root_);
  if (root_descriptor_ < 0) {
    throw std::system_error(errno, std::generic_category(),
                            "open Manager package root");
  }
  struct stat status {};
  try {
    status = Inspect(root_descriptor_, "inspect Manager package root");
  } catch (...) {
    static_cast<void>(::close(root_descriptor_));
    root_descriptor_ = -1;
    throw;
  }
  root_device_ = static_cast<std::uint64_t>(status.st_dev);
  root_inode_ = static_cast<std::uint64_t>(status.st_ino);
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

void ManagerPackageGeneration::RequireCurrent() {
  if (latched_error_.has_value()) {
    throw ManagerPackageGenerationRestartRequired(*latched_error_);
  }

  try {
    const auto retained =
        Inspect(root_descriptor_, "inspect pinned Manager package root");
    const int current_descriptor = OpenRoot(package_root_);
    if (current_descriptor < 0) {
      LatchAndThrow(manyforge::core::ErrorReason::snapshot_integrity_lost);
    }
    struct DescriptorCloser final {
      int value;
      ~DescriptorCloser() { static_cast<void>(::close(value)); }
    } closer{current_descriptor};
    const auto current =
        Inspect(current_descriptor, "inspect current Manager package root");
    if (static_cast<std::uint64_t>(retained.st_dev) != root_device_ ||
        static_cast<std::uint64_t>(retained.st_ino) != root_inode_ ||
        static_cast<std::uint64_t>(current.st_dev) != root_device_ ||
        static_cast<std::uint64_t>(current.st_ino) != root_inode_) {
      LatchAndThrow(manyforge::core::ErrorReason::snapshot_integrity_lost);
    }
  } catch (const ManagerPackageGenerationRestartRequired &) {
    throw;
  } catch (...) {
    LatchAndThrow(manyforge::core::ErrorReason::snapshot_integrity_lost);
  }
}

[[noreturn]] void ManagerPackageGeneration::LatchAndThrow(
    const manyforge::core::ErrorReason reason) {
  link::ErrorDetailsLinkVersionT details;
  details.expected_manifest_set_digest =
      manifest_set_.manifest_set_digest.value();
  details.required_action = "complete_stack_stop_start";
  latched_error_ = manyforge::core::MakeError(
      "full_stack_restart_required", reason, std::move(details));
  throw ManagerPackageGenerationRestartRequired(*latched_error_);
}

} // namespace manyforge::headless
