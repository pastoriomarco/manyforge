#pragma once

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/manager_liveness.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/p3_generated.h>

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless::detail {

/// The producer of the engine's own latched fault, kept on the fault's error.
inline constexpr std::string_view kRunnerFaultProducer = "program_runner";

/// The fault's typed error: its code, reason, and the publication or link
/// error behind it as the one-level cause (C18). A code outside the closed
/// enum has no name and is refused like any other malformed fault.
/// Decode only after the existing heartbeat receiver/set/sequence identity
/// checks. The body supplies no predicate or operation/Run authority.
[[nodiscard]] inline std::optional<core::ErrorDTO>
DecodeProgramRunnerFault(const link::P3RunnerFault *fault) {
  if (fault == nullptr)
    return std::nullopt;
  const std::string code = link::EnumNameP3RunnerFaultCode(fault->code());
  if (code.empty())
    throw std::invalid_argument(
        "Program Runner fault has an invalid closed shape");
  core::ErrorDTO error = core::MakeError(code);
  if (fault->reason().has_value()) error.reason = fault->reason();
  error.producer = std::string(kRunnerFaultProducer);
  if (const link::ErrorCause *cause = fault->cause(); cause != nullptr) {
    link::ErrorCauseT typed;
    cause->UnPackTo(&typed);
    core::SetCause(error, core::ErrorOf(typed));
  }
  return error;
}

/// The Runner fault keeps its typed error; `what()` is that error's JSON.
class ProgramRunnerFault final : public std::runtime_error {
public:
  ProgramRunnerFault(core::ErrorDTO error,
                              core::ProgramCycleStatusDTO cycle)
      : std::runtime_error(core::ErrorJson(error)),
        error_(std::move(error)), cycle_(std::move(cycle)) {}
  const core::ErrorDTO &error() const noexcept { return error_; }
  const core::ProgramCycleStatusDTO &cycle() const noexcept { return cycle_; }

private:
  core::ErrorDTO error_;
  core::ProgramCycleStatusDTO cycle_;
};

/// This check precedes ordinary current/reconciliation acceptance and effects.
/// `cycle`: the Program cycle status the Manager holds from P2 (p3.fbs: no
/// longer in the acknowledgement).
inline void CheckProgramRunnerHealth(const link::P3RunnerFault *value,
                                     const core::ProgramCycleStatusDTO &cycle,
                                     bool command_fenced) {
  if (auto fault = DecodeProgramRunnerFault(value)) {
    if (!command_fenced)
      throw std::invalid_argument("Program Runner fault must fence commands");
    throw ProgramRunnerFault(std::move(*fault), cycle);
  }
}

} // namespace manyforge::headless::detail
