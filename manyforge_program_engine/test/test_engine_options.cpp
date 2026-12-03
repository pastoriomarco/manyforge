// S2.5: the engine's command line and start refusals. Reference (kept):
// manyforge_program_runner/tests/test_cli.py and test_application_start_id.py.
// The four simulation-port cases of test_cli.py are not ported: the engine
// has no simulation port (O13: the simulator is a host element, S2.6).

#include "manyforge_program_engine/cycle_journal.hpp"
#include "manyforge_program_engine/engine_options.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::program_engine {
namespace {

std::vector<std::string> Arguments(std::vector<std::string> extra = {}) {
  std::vector<std::string> arguments{
      "--execution-run-root", "/run/execution",
      "--manager-run-root",   "/run/manager",
      "--cycle-journal-path", "/state/program-cycle.sqlite3",
      "--application-start-id", "3f9a00000000002a"};
  arguments.insert(arguments.end(), extra.begin(), extra.end());
  return arguments;
}

bool Refused(const std::vector<std::string> &arguments) {
  const auto parsed = ParseEngineOptions(arguments);
  const auto *error = std::get_if<TypedError>(&parsed);
  return error != nullptr && error->code == "program_runner_configuration_invalid";
}

TEST(EngineOptions, TheCommandLineRequiresTheExecutionRootAndCycleJournalPair) {
  const auto parsed = ParseEngineOptions(Arguments());
  ASSERT_TRUE(std::holds_alternative<EngineOptions>(parsed));
  const auto &options = std::get<EngineOptions>(parsed);
  EXPECT_EQ(options.execution_run_root, std::filesystem::path("/run/execution"));
  EXPECT_EQ(options.manager_run_root, std::filesystem::path("/run/manager"));
  EXPECT_EQ(options.cycle_journal_path, std::filesystem::path("/state/program-cycle.sqlite3"));
  EXPECT_FALSE(options.manager_liveness_socket.has_value());
  // The engine serves no TCP port: a complete command line with one is
  // refused.
  EXPECT_TRUE(Refused(Arguments({"--port", "9011"})));
  EXPECT_TRUE(Refused({"--execution-run-root", "/run/execution"}));
  EXPECT_TRUE(Refused({"--cycle-journal-path", "/state/program-cycle.sqlite3"}));
}

TEST(EngineOptions, TheOptionsTheContractDropsAreRefused) {
  // O13, O21, D5, D19: no Headless URL, no snapshot URL, no simulation port,
  // no tick period or pool.
  for (const std::string option :
       {"--headless-url", "--headless-timeout-s", "--snapshot-url",
        "--simulation-control-config", "--tick-interval-ms", "--tick-workers",
        "--program-socket-root", "--log-level"})
    EXPECT_TRUE(Refused(Arguments({option, "x"}))) << option;
}

TEST(EngineOptions, TheLivenessSocketAndTheCellAreGivenTogether) {
  EXPECT_TRUE(Refused(Arguments({"--manager-liveness-socket", "/run/manager/l.sock"})));
  EXPECT_TRUE(Refused(Arguments({"--cell-id", "cell"})));
  EXPECT_TRUE(Refused(Arguments({"--manager-liveness-socket", "relative.sock", "--cell-id", "c"})));
  const auto parsed = ParseEngineOptions(
      Arguments({"--manager-liveness-socket", "/run/manager/l.sock", "--cell-id", "cell"}));
  ASSERT_TRUE(std::holds_alternative<EngineOptions>(parsed));
  EXPECT_EQ(std::get<EngineOptions>(parsed).cell_id, std::optional<std::string>("cell"));
}

TEST(EngineOptions, TheCycleJournalIsOutsideTheHostsDisposableRunStorage) {
  EXPECT_TRUE(Refused({"--execution-run-root", "/run/execution", "--manager-run-root",
                       "/run/manager", "--cycle-journal-path", "/run/execution/c.sqlite3",
                       "--application-start-id", "3f9a00000000002a"}));
  EXPECT_TRUE(Refused(Arguments({"--persistent-key-register-directory", "relative"})));
  EXPECT_TRUE(Refused(Arguments({"--manager-run-root", "/again"})));  // Repeated.
}

TEST(EngineOptions, ACycleJournalThatCannotBeOpenedRefusesTheStartByCode) {
  const auto missing = std::filesystem::temp_directory_path() /
                       "manyforge-engine-options-missing" / "no-such-dir" / "c.sqlite3";
  const auto created = SqliteJournalFile::Create(missing, CycleRow{});
  const auto *error = std::get_if<TypedError>(&created);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, "program_cycle_journal_unavailable");
  // The exit status of the runner's other "unavailable" start refusals.
  EXPECT_EQ(StartRefusalExitStatus(error->code), 69);
}

TEST(EngineOptions, ASocketAnotherEngineServesRefusesTheStartWithTheFormerBindStatus) {
  // The refusal itself is ProgramEngineSocketsTest's (manyforge_headless).
  EXPECT_EQ(StartRefusalExitStatus("program_runner_socket_unavailable"), 1);
  EXPECT_EQ(StartRefusalExitStatus("execution_owner_unavailable"), 69);
  EXPECT_EQ(StartRefusalExitStatus("program_runner_configuration_invalid"), 65);
}

// --- test_application_start_id.py ---

TEST(ApplicationStartId, TheTextFormIsExactlySixteenLowercaseHex) {
  EXPECT_TRUE(IsApplicationStartId("3f9a00000000002a"));
  EXPECT_TRUE(IsApplicationStartId("0000000000000001"));
}

TEST(ApplicationStartId, InvalidOrZeroTextIsRefused) {
  for (const std::string text : {"0000000000000000", "3F9A00000000002A", "3f9a",
                                 "3f9a00000000002a0", " 3f9a00000000002a", "program-runner-1"})
    EXPECT_FALSE(IsApplicationStartId(text)) << text;
}

TEST(ApplicationStartId, TheCommandLineRequiresTheArgumentAndRefusesAnInvalidValue) {
  EXPECT_TRUE(Refused({"--execution-run-root", "/run/execution", "--manager-run-root",
                       "/run/manager", "--cycle-journal-path", "/state/c.sqlite3"}));
  EXPECT_TRUE(Refused({"--execution-run-root", "/run/execution", "--manager-run-root",
                       "/run/manager", "--cycle-journal-path", "/state/c.sqlite3",
                       "--application-start-id", std::string(16U, '0')}));
  const auto parsed = ParseEngineOptions(Arguments());
  ASSERT_TRUE(std::holds_alternative<EngineOptions>(parsed));
  EXPECT_EQ(std::get<EngineOptions>(parsed).application_start_id, "3f9a00000000002a");
}

TEST(ApplicationStartId, TheOwnerIdArgumentIsGone) {
  EXPECT_TRUE(Refused(Arguments({"--owner-id", "x"})));
}

TEST(ApplicationStartId, OnlyANonZero64BitValueIsTaken) {
  // The configuration's integer checks (0, 2^64, a string, a bool) are the
  // text form's here: only 16 lowercase hex characters, not all zeros.
  for (const std::string text : {"0", "18446744073709551616", "true"})
    EXPECT_TRUE(Refused({"--execution-run-root", "/run/execution", "--manager-run-root",
                         "/run/manager", "--cycle-journal-path", "/state/c.sqlite3",
                         "--application-start-id", text}))
        << text;
}

}  // namespace
}  // namespace manyforge::program_engine
