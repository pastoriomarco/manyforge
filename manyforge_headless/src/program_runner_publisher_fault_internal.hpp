#pragma once

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/manager_liveness.hpp>
#include <manyforge_link_schema/p3_generated.h>

#include <map>
#include <optional>
#include <string>
#include <stdexcept>
#include <utility>

namespace manyforge::headless::detail {

/// A Program engine fault (OD-267; liveness v3; p3.fbs P3RunnerFault): a
/// failed value publication, the engine's internal error (OD-411 R19), or a
/// lost engine link, latched with the link's existing connection-lost code
/// (OD-405, OD-470 (bd) 99). The code is the typed enum P3RunnerFaultCode; a
/// value outside it (the verifier does not check enum ranges) has no name and
/// is refused like any other malformed fault.
/// Decode only after the existing heartbeat receiver/set/sequence identity
/// checks. The body supplies no predicate or operation/Run authority.
[[nodiscard]] inline std::optional<core::ErrorDTO>
DecodeProgramRunnerFault(const link::P3RunnerFault *fault) {
  if (fault == nullptr)
    return std::nullopt;
  const std::string code = link::EnumNameP3RunnerFaultCode(fault->code());
  const auto &message = *fault->message();
  if (code.empty() || message.size() > 1024U ||
      !content_identity::is_utf8_nfc(message.string_view()))
    throw std::invalid_argument(
        "Program Runner fault has an invalid closed shape");
  // v3: an engine fault carries no details (P3FaultDetails is empty).
  return core::ErrorDTO{code, message.str(), {}};
}

/// The Runner fault keeps its typed error; the text is only the diagnostic.
class ProgramRunnerFault final : public std::runtime_error {
public:
  ProgramRunnerFault(core::ErrorDTO error,
                              core::ProgramCycleStatusDTO cycle)
      : std::runtime_error(error.code + ": " + error.message),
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
