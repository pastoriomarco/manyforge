#pragma once

// The engine process's command line (slice S2.5; runner-function account
// R26). The map of the Python runner's options (manyforge_program_runner/
// cli.py):
//
// | Runner option                          | Engine                                     |
// | -------------------------------------- | ------------------------------------------ |
// | --application-start-id (Manager adds)  | kept, required                             |
// | --execution-run-root                   | kept, required (L1)                        |
// | --program-socket-root                  | --manager-run-root (the same directory: P1, P2, P4 and L2) |
// | --cycle-journal-path                   | kept, required                             |
// | --manager-liveness-socket, --cell-id   | kept, given together (P3)                  |
// | --persistent-key-register-directory    | kept                                       |
// | --headless-url, --headless-timeout-s   | dropped: the run-start reads come from the Manager on L2 (O13, O21) |
// | --tick-interval-ms, --tick-workers     | dropped: no tick period, no pool (D5, D19) |
// | --snapshot-url                         | dropped: the model receiver takes it (O13, S2.6) |
// | --simulation-control-config            | dropped: the simulator is a host element (O13, S2.6) |
// | --log-level                            | dropped: the engine's lines are typed and capped (OD-419) |
//
// A refused start is one typed line on stderr and an exit status (the
// runner's): 1 for a socket another engine serves, 69 for an "unavailable"
// code, 65 for any other refusal. The Manager ends the application on any
// exit (OD-122); the status is only what its log shows.

#include "manyforge_program_engine/types.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

struct EngineOptions {
  /// The application start identity `A` (16 lowercase hex, not all zeros).
  std::string application_start_id;
  std::filesystem::path execution_run_root;
  /// The Manager run root: L2 (`manager-engine.sock`) and the engine's own
  /// sockets P1, P2 and P4 (contract §1).
  std::filesystem::path manager_run_root;
  std::filesystem::path cycle_journal_path;
  /// P3, with the cell it reports; both or neither.
  std::optional<std::filesystem::path> manager_liveness_socket;
  std::optional<std::string> cell_id;
  std::optional<std::filesystem::path> persistent_key_register_directory;
};

/// Exactly 16 lowercase hexadecimal characters, not all zeros (the runner's
/// `parse_application_start_id`).
[[nodiscard]] bool IsApplicationStartId(std::string_view text) noexcept;

/// `--name value` pairs (argv without the program name). A missing, unknown,
/// repeated or invalid option is `program_runner_configuration_invalid`.
[[nodiscard]] std::variant<EngineOptions, TypedError> ParseEngineOptions(
    const std::vector<std::string> &arguments);

/// The exit status of a refused start with this code (the runner's cli.py).
[[nodiscard]] int StartRefusalExitStatus(std::string_view code) noexcept;

}  // namespace manyforge::program_engine
