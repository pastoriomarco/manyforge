#include "manyforge_program_engine/engine_options.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <array>
#include <map>
#include <set>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

[[nodiscard]] TypedError InvalidOption(const ErrorReason reason, const std::string_view option) {
  link::ErrorDetailsProgramArtifactIn details;
  details.option = option;
  return TypedError::Encode(codes::kProgramRunnerConfigurationInvalid, reason, details);
}

[[nodiscard]] TypedError InvalidValue(const std::string_view path, const ProblemKind kind) {
  link::ValidationProblemIn problem;
  problem.path = path;
  problem.problem = kind;
  link::ErrorDetailsProgramArtifactIn details;
  details.problem = &problem;
  return TypedError::Encode(codes::kProgramRunnerConfigurationInvalid, details);
}

}  // namespace

bool IsApplicationStartId(const std::string_view text) noexcept {
  if (text.size() != 16U)
    return false;
  bool nonzero = false;
  for (const char c : text) {
    const bool digit = c >= '0' && c <= '9';
    const bool hex = c >= 'a' && c <= 'f';
    if (!digit && !hex)
      return false;
    nonzero = nonzero || c != '0';
  }
  return nonzero;
}

std::variant<EngineOptions, TypedError> ParseEngineOptions(
    const std::vector<std::string> &arguments) {
  static const std::set<std::string_view> kKnown{
      "--application-start-id",   "--execution-run-root",
      "--manager-run-root",
      "--manager-liveness-socket", "--cell-id",
      "--persistent-key-register-directory"};
  std::map<std::string, std::string, std::less<>> given;
  for (std::size_t i = 0; i < arguments.size(); ++i) {
    const std::string &name = arguments[i];
    if (!kKnown.contains(name))
      return InvalidOption(ErrorReason::option_unknown, name);
    if (i + 1U >= arguments.size())
      return InvalidOption(ErrorReason::option_value_missing, name);
    if (!given.emplace(name, arguments[++i]).second)
      return InvalidOption(ErrorReason::option_repeated, name);
  }
  const auto value = [&given](const std::string_view name) -> std::optional<std::string> {
    const auto found = given.find(name);
    if (found == given.end())
      return std::nullopt;
    return found->second;
  };
  EngineOptions options;
  const auto start = value("--application-start-id");
  if (!start.has_value() || !IsApplicationStartId(*start))
    return InvalidValue("--application-start-id", ProblemKind::invalid_value);
  options.application_start_id = *start;
  const std::array<std::pair<std::string_view, std::filesystem::path *>, 2U> required{{
      {"--execution-run-root", &options.execution_run_root},
      {"--manager-run-root", &options.manager_run_root},
  }};
  for (const auto &[name, target] : required) {
    const auto text = value(name);
    if (!text.has_value() || text->empty())
      return InvalidValue(name, ProblemKind::missing);
    *target = *text;
    if (!target->is_absolute())
      return InvalidValue(name, ProblemKind::invalid_value);
  }
  const auto liveness = value("--manager-liveness-socket");
  const auto cell = value("--cell-id");
  if (liveness.has_value() != cell.has_value())
    return InvalidValue(liveness.has_value() ? "--cell-id" : "--manager-liveness-socket", ProblemKind::missing);
  if (liveness.has_value()) {
    const std::filesystem::path path(*liveness);
    if (!path.is_absolute() || !path.has_filename())
      return InvalidValue("--manager-liveness-socket", ProblemKind::invalid_value);
    if (cell->empty())
      return InvalidValue("--cell-id", ProblemKind::empty);
    options.manager_liveness_socket = path;
    options.cell_id = *cell;
  }
  if (const auto directory = value("--persistent-key-register-directory")) {
    const std::filesystem::path path(*directory);
    if (!path.is_absolute())
      return InvalidValue("--persistent-key-register-directory", ProblemKind::invalid_value);
    options.persistent_key_register_directory = path;
  }
  return options;
}

int StartRefusalExitStatus(const std::string_view code) noexcept {
  if (code == codes::kProgramRunnerSocketUnavailable)
    return 1;  // The exit status of the former port bind.
  if (code.find("unavailable") != std::string_view::npos)
    return 69;
  return 65;
}

}  // namespace manyforge::program_engine
