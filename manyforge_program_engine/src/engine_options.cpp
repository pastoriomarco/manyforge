#include "manyforge_program_engine/engine_options.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <array>
#include <map>
#include <set>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

[[nodiscard]] TypedError Invalid(const std::string &message) {
  return TypedError::Plain(codes::kProgramRunnerConfigurationInvalid, message);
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
      return Invalid("unknown option " + name);
    if (i + 1U >= arguments.size())
      return Invalid("option " + name + " needs a value");
    if (!given.emplace(name, arguments[++i]).second)
      return Invalid("option " + name + " is given twice");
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
    return Invalid(
        "--application-start-id must be 16 lowercase hex characters, not all zeros");
  options.application_start_id = *start;
  const std::array<std::pair<std::string_view, std::filesystem::path *>, 2U> required{{
      {"--execution-run-root", &options.execution_run_root},
      {"--manager-run-root", &options.manager_run_root},
  }};
  for (const auto &[name, target] : required) {
    const auto text = value(name);
    if (!text.has_value() || text->empty())
      return Invalid(std::string(name) + " is required");
    *target = *text;
    if (!target->is_absolute())
      return Invalid(std::string(name) + " must be an absolute path");
  }
  const auto liveness = value("--manager-liveness-socket");
  const auto cell = value("--cell-id");
  if (liveness.has_value() != cell.has_value())
    return Invalid("Manager liveness socket and cell identity must be configured together");
  if (liveness.has_value()) {
    const std::filesystem::path path(*liveness);
    if (!path.is_absolute() || !path.has_filename())
      return Invalid("Manager liveness socket must be a stable absolute path");
    if (cell->empty())
      return Invalid("--cell-id must not be empty");
    options.manager_liveness_socket = path;
    options.cell_id = *cell;
  }
  if (const auto directory = value("--persistent-key-register-directory")) {
    const std::filesystem::path path(*directory);
    if (!path.is_absolute())
      return Invalid("persistent-key register directory must be a stable absolute path");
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
