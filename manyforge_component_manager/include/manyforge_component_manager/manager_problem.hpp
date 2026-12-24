#pragma once

// The typed problem a Manager exception carries (OD-516 (3.1), C19).
//
// The Manager's own exceptions (the Apply and bootstrap journals, the
// publication store, the state marker, the coordinators, the daemon's
// Require/Fail) are std::runtime_error subclasses, and their catch sites
// catch them by that family. They carried prose; they now carry one typed
// problem `{path, problem, expected?}` and no code, plus, where it applies: a
// reason token (a runtime condition rather than a document's), text from
// outside ManyForge (SQLite, the operating system), and the typed error of the
// caught failure it reports (its cause, C18). The boundary that catches one
// names the code it has always reported (ManagerCauseOf), exactly as
// core::CauseOf does for a core::ProblemError.
// They stay runtime_errors, so every catch site keeps catching them.

#include <manyforge_core/types/typed_error.hpp>

#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::component_manager {

/// The typed problem (and optional reason, outside text and typed cause) of a
/// Manager exception. The outside text is kept whole here and cut once, by
/// ManagerCauseOf through core::SetExternalText (the one cut helper). The
/// cause is the typed error of the caught failure this one reports (C18,
/// core::CauseOf of the inner exception); it becomes the reported error's
/// one-level cause through core::SetCause (a cause has no cause, OD-511 (d)).
class ManagerProblem {
 public:
  ManagerProblem(core::ValidationProblem problem, const std::optional<core::ErrorReason> reason,
                 std::string external_text = {}, std::optional<core::ErrorDTO> cause = std::nullopt)
      : problem_(std::move(problem)),
        reason_(reason),
        external_text_(std::move(external_text)),
        cause_(std::move(cause)) {}
  virtual ~ManagerProblem() = default;

  [[nodiscard]] const core::ValidationProblem &problem() const noexcept { return problem_; }
  [[nodiscard]] std::optional<core::ErrorReason> reason() const noexcept { return reason_; }
  /// Text from outside ManyForge (a library's or the operating system's), or empty.
  [[nodiscard]] std::string_view external_text() const noexcept { return external_text_; }
  /// The caught failure's typed error, or none.
  [[nodiscard]] const std::optional<core::ErrorDTO> &cause() const noexcept { return cause_; }

 private:
  core::ValidationProblem problem_;
  std::optional<core::ErrorReason> reason_;
  std::string external_text_;
  std::optional<core::ErrorDTO> cause_;
};

/// A runtime_error carrying a typed problem; `what()` is the problem's compact
/// JSON (developer-facing, log lines). A Manager exception class derives from
/// it (or from a class that does) instead of std::runtime_error.
class ManagerProblemError : public std::runtime_error, public ManagerProblem {
 public:
  ManagerProblemError(std::string path, const core::ProblemKind kind,
                      const std::optional<core::ErrorReason> reason = std::nullopt,
                      std::string external_text = {},
                      std::optional<core::ErrorDTO> cause = std::nullopt)
      : ManagerProblemError(core::ProblemError::Problem(std::move(path), kind), reason,
                            std::move(external_text), std::move(cause)) {}
  explicit ManagerProblemError(core::ValidationProblem problem,
                               const std::optional<core::ErrorReason> reason = std::nullopt,
                               std::string external_text = {},
                               std::optional<core::ErrorDTO> cause = std::nullopt)
      : std::runtime_error(core::ProblemError(problem).what()),
        ManagerProblem(std::move(problem), reason, std::move(external_text), std::move(cause)) {}
};

/// The error a Manager boundary reports for a caught exception: a
/// ManagerProblem becomes `fallback_code` with its reason (else
/// `fallback_reason`) and its problem as the `problem` member of `Arm` (the
/// fallback code's arm: `validation_problem` unless the code has its own) and
/// its outside text, if any, as marked external_text, and its typed cause, if
/// any, as the error's cause (core::SetCause); everything else goes
/// through core::CauseOf (a TypedError whole, a
/// core::ProblemError as `fallback_code` + problem, any other exception's
/// `what()` as marked external_text).
template <class Arm = link::ErrorDetailsValidationProblemT>
[[nodiscard]] core::ErrorDTO ManagerCauseOf(
    const std::exception &error, const std::string_view fallback_code,
    const std::string_view boundary_producer,
    const std::optional<core::ErrorReason> fallback_reason = std::nullopt) {
  if (const auto *problem = dynamic_cast<const ManagerProblem *>(&error)) {
    auto out = core::ProblemError(problem->problem())
                   .AsError<Arm>(fallback_code,
                                 problem->reason().has_value() ? problem->reason() : fallback_reason,
                                 boundary_producer);
    if (!problem->external_text().empty()) core::SetExternalText(out, problem->external_text());
    if (problem->cause().has_value()) core::SetCause(out, *problem->cause());
    return out;
  }
  if (const auto *typed = dynamic_cast<const core::ProblemError *>(&error)) {
    return typed->AsError<Arm>(fallback_code, fallback_reason, boundary_producer);
  }
  return core::CauseOf(error, fallback_code, boundary_producer, fallback_reason);
}

}  // namespace manyforge::component_manager
