// manyforge_program_engine: the Program engine process (engine-receiver
// contract §1). Started and supervised by the Manager under the application
// role `program_runner`; any exit ends the application (OD-122). No Python,
// no ROS and no HTTP run here (OD-404, O13).
//
//   manyforge_program_engine --application-start-id <16 lowercase hex>
//       --execution-run-root <dir> --manager-run-root <dir>
//       --cycle-journal-path <file>
//       [--manager-liveness-socket <path> --cell-id <id>]
//       [--persistent-key-register-directory <dir>]
//   (engine_options.hpp maps the Python runner's options.)
//
// Threads: this thread is the one event loop (DriveLoop). Each kept link
// (L1, L2) has its own reader and writer (EngineLinkPort). The records writer
// carries History records to P4 and log lines to stderr (OD-419); the cycle
// journal and the stored-values register have their own disk writers. P1 has
// an intake and a replier thread beside the command server's listener, P2 a
// writer beside the status publisher's acceptor and writers, P3 the liveness
// server's one thread, P4 its acceptor (program_link.hpp). Nothing on the
// loop waits on a peer, a socket or a disk.
//
// Manager loss (DL-31, OD-121 (1)): nothing here reacts to a quiet Manager;
// there is no timer. A broken L2 is a component fault (OD-405, the loop's
// LinkLost); the Manager's exit ends the application (OD-122), which reaches
// this process as SIGTERM (the supervisor's parent-death signal).
//
// The run starter is S2.7's (run_starter.hpp); the Applied Program's
// initial scene for the scene preparation (SceneTargetSource) is still owed.

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/cycle_journal.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/engine_inbox.hpp"
#include "manyforge_program_engine/engine_link_port.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/engine_options.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/eventfd_waiter.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/model_link.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/records_writer.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/run_starter.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_headless/gateway_core.hpp>
#include <manyforge_headless/program_link.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace codes = manyforge::core::error_codes;
namespace engine = manyforge::program_engine;
namespace gateway = manyforge::headless::gateway;

std::atomic<bool> g_stop{false};
std::atomic<int> g_wake_fd{-1};

void HandleStopSignal(int) {
  g_stop.store(true, std::memory_order_release);
  const int fd = g_wake_fd.load(std::memory_order_acquire);
  if (fd >= 0) {
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto written = ::write(fd, &one, sizeof(one));
  }
}

/// A start refused with its typed cause (one line, an exit status).
class StartRefused : public std::runtime_error {
 public:
  explicit StartRefused(engine::TypedError error)
      : std::runtime_error(error.message), error_(std::move(error)) {}
  [[nodiscard]] const engine::TypedError &error() const noexcept { return error_; }

 private:
  engine::TypedError error_;
};

void InstallSignalHandlers() {
  struct sigaction action {};
  action.sa_handler = HandleStopSignal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;
  if (::sigaction(SIGINT, &action, nullptr) != 0 ||
      ::sigaction(SIGTERM, &action, nullptr) != 0)
    throw std::runtime_error("cannot install the stop signal handlers");
  struct sigaction ignore {};
  ignore.sa_handler = SIG_IGN;
  sigemptyset(&ignore.sa_mask);
  if (::sigaction(SIGPIPE, &ignore, nullptr) != 0)
    throw std::runtime_error("cannot ignore SIGPIPE");
}

// --- The gateway's sockets behind the surface's interfaces. ---

class CommandSocketTransport final : public engine::CommandTransport {
 public:
  explicit CommandSocketTransport(gateway::ProgramCommandServer &server) : server_(server) {}
  std::optional<engine::CommandRequest> Next() override {
    for (;;) {
      // The server ends a waiting Next at its Close; the hour is only the
      // re-check of that (as app.py's 3600 s), never a limit on a request.
      auto request = server_.Next(std::chrono::hours(1));
      if (request.has_value())
        return engine::CommandRequest{request->token, std::move(request->bytes)};
      if (closed_.load(std::memory_order_acquire))
        return std::nullopt;
    }
  }
  void Reply(const std::uint64_t token, std::string bytes) override {
    server_.Reply(token, bytes);
  }
  void Close() {
    closed_.store(true, std::memory_order_release);
    server_.Close();
  }

 private:
  gateway::ProgramCommandServer &server_;
  std::atomic<bool> closed_{false};
};

class StatusSocketOutlet final : public engine::StatusOutlet {
 public:
  explicit StatusSocketOutlet(gateway::ProgramStatusPublisher &publisher)
      : publisher_(publisher) {}
  void Publish(std::string program_cycle, const bool critical) override {
    publisher_.Publish(std::move(program_cycle), critical);
  }

 private:
  gateway::ProgramStatusPublisher &publisher_;
};

class RecordsSocketChannel final : public engine::RecordsChannel {
 public:
  explicit RecordsSocketChannel(gateway::ProgramRecordsPublisher &publisher)
      : publisher_(publisher) {}
  bool Send(const std::string_view frame) override { return publisher_.Send(frame); }

 private:
  gateway::ProgramRecordsPublisher &publisher_;
};

[[nodiscard]] std::int64_t UtcNow() {
  return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count());
}

int Serve(const engine::EngineOptions &options) {
  engine::SteadyMonotonicClock clock;
  engine::EventFdWaiter eventfd_waiter(clock);
  g_wake_fd.store(eventfd_waiter.fd(), std::memory_order_release);
  engine::LoopProgress progress;
  engine::ProgressWaiter waiter(eventfd_waiter, progress);
  engine::EngineInbox inbox(clock, waiter);

  // P4 first: every record and log line from here on goes through the one
  // records writer.
  gateway::ProgramRecordsPublisher records_socket(options.manager_run_root);
  records_socket.Start();
  RecordsSocketChannel channel(records_socket);
  engine::RecordsWriter log(
      options.application_start_id, &channel,
      [](const manyforge::core::LogSeverity severity, const std::string_view text,
         const std::string_view code) { manyforge::core::LogLine(severity, text, code); },
      UtcNow);

  // The stored values (R26), read once before the loop starts; destroyed
  // before the records writer.
  std::unique_ptr<engine::PersistentRegister> stored_values;
  if (options.persistent_key_register_directory.has_value()) {
    auto opened = engine::PersistentRegister::Open(*options.persistent_key_register_directory,
                                                   options.application_start_id, log);
    if (auto *refused = std::get_if<engine::TypedError>(&opened))
      throw StartRefused(std::move(*refused));
    stored_values = std::move(std::get<std::unique_ptr<engine::PersistentRegister>>(opened));
  }

  // The cycle journal (R16): a new file each start.
  auto created = engine::SqliteJournalFile::Create(options.cycle_journal_path, engine::CycleRow{});
  if (auto *refused = std::get_if<engine::TypedError>(&created))
    throw StartRefused(std::move(*refused));
  const auto journal_file = std::move(std::get<std::unique_ptr<engine::SqliteJournalFile>>(created));
  engine::CycleJournal journal(*journal_file, log);

  engine::EventLoop loop(clock, inbox, log);
  // Only the first connect is limited (contract §1, "A broken connection").
  const auto connect_limit = gateway::GatewayConfig{}.connect_limit;
  const gateway::PinnedRunRoot host_root(options.execution_run_root,
                                         std::string(codes::kExecutionOwnerUnavailable));
  engine::EngineLinkPort host(
      engine::LinkId::kExecutionHost,
      host_root.Connect(manyforge::engine_link::kExecutionEngineSocketName, connect_limit),
      manyforge::engine_link::kExecutionHostLink, options.application_start_id, inbox);
  const gateway::PinnedRunRoot manager_root(options.manager_run_root,
                                            std::string(codes::kManagerCommandUnavailable));
  engine::EngineLinkPort manager(
      engine::LinkId::kManager,
      manager_root.Connect(manyforge::engine_link::kManagerEngineSocketName, connect_limit),
      manyforge::engine_link::kManagerLink, options.application_start_id, inbox);
  // L3 (S2.6): connected at the first run start whose Program has a model
  // node; never reopened.
  engine::ModelLinkPort model(
      [&manager_root, connect_limit] {
        return manager_root.Connect(manyforge::engine_link::kModelReceiverSocketName, connect_limit);
      },
      options.application_start_id, inbox);
  loop.AttachLink(engine::LinkId::kExecutionHost, host);
  loop.AttachLink(engine::LinkId::kManager, manager);
  loop.AttachLink(engine::LinkId::kModelReceiver, model);

  engine::SurfaceState surface;
  // P2.
  gateway::ProgramStatusPublisher status_socket(options.manager_run_root);
  status_socket.Start();
  StatusSocketOutlet outlet(status_socket);
  engine::StatusPublication status(outlet, surface);
  // P3.
  engine::EngineLiveness liveness(
      engine::LivenessIdentity{options.cell_id.value_or(std::string()),
                               std::string(engine::kEngineOwnerId),
                               options.application_start_id},
      surface, progress, log, options.manager_liveness_socket.has_value());
  std::unique_ptr<gateway::ProgramLivenessServer> liveness_socket;
  // P1.
  gateway::ProgramCommandServer command_socket(options.manager_run_root);
  CommandSocketTransport transport(command_socket);
  engine::ProgramCommandIntake intake(
      transport,
      [&inbox](engine::OperatorCommand command) { inbox.PostOperatorCommand(std::move(command)); },
      surface, liveness,
      engine::SurfaceFacts{options.application_start_id,
                           [&log] { return log.AttemptHealth(); },
                           [&log] { return log.RecordHealth(); }});

  engine::LoopOwnerRequests requests(loop);
  // S2.7: the Applied Program read into the run's setup. The simulator owner
  // is the Scenario's simulator component (OD-427: ScenarioHasSimulator).
  engine::ProgramRunStarter starter(
      engine::RunStarterConfig{options.application_start_id, stored_values.get(),
                               options.manager_liveness_socket.has_value()});
  engine::AppliedSceneTargets scene_targets;  // RP-09 (S2.7)
  engine::CycleOwner owner(clock, loop, requests, starter, intake, status, journal, scene_targets);
  // History on P4 (run started and finished, attempts, instant-node counts,
  // flight recorders, Reset outcomes), the runner fault of a publication
  // fault, the stored-value commands.
  engine::HistoryRecorder history(log, clock, UtcNow, log, options.application_start_id);
  engine::AppliedProgramValues applied_values;
  owner.SetHistory(&history);
  owner.SetFaultLatch(&liveness);
  owner.SetValuesSink(&surface);
  owner.SetModelLink(model);
  owner.SetStoredValues(stored_values.get(), &applied_values, &log);
  // The first frame is the surface's state before any socket answers.
  status.Publish(owner.Frame());
  static_cast<void>(status.WritePending());
  status.Start();
  if (options.manager_liveness_socket.has_value()) {
    liveness_socket = std::make_unique<gateway::ProgramLivenessServer>(
        *options.manager_liveness_socket,
        [&liveness](const std::string_view packet) { return liveness.Handle(packet); });
    liveness_socket->Start();
  }
  command_socket.Start();
  intake.Start();
  // An already Applied Program gets its between-runs value source at start
  // (its reads are owner requests; the loop takes their answers).
  owner.EstablishBetweenRunsSource();

  engine::DriveLoop(loop, waiter, progress, g_stop, [&log, &liveness](std::string message) {
    log.Line(manyforge::core::LogSeverity::kError, engine::kEngineInternalErrorCode, message);
    liveness.LatchInternalError(std::move(message));
  });

  // Shutdown: commands first, then status and liveness, the links, the
  // disk writers, and P4 last (its writer's queued records are counted lost).
  g_wake_fd.store(-1, std::memory_order_release);
  transport.Close();
  intake.Close();
  if (liveness_socket != nullptr)
    liveness_socket->Close();
  status.Close();
  status_socket.Close();
  model.Close();
  manager.Close();
  host.Close();
  journal.Close();
  stored_values.reset();
  records_socket.Close();
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  manyforge::core::SetProcessRole("program_runner");
  manyforge::core::InstallCrashEvidence();
  const auto refuse = [](const std::string_view code, const std::string_view message) {
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError, message, code);
    return engine::StartRefusalExitStatus(code);
  };
  try {
    InstallSignalHandlers();
    auto parsed = engine::ParseEngineOptions(std::vector<std::string>(argv + 1, argv + argc));
    if (const auto *refused = std::get_if<engine::TypedError>(&parsed))
      return refuse(refused->code, refused->message);
    return Serve(std::get<engine::EngineOptions>(parsed));
  } catch (const StartRefused &refused) {
    return refuse(refused.error().code, refused.error().message);
  } catch (const gateway::GatewayError &error) {
    return refuse(error.code(), error.what());
  } catch (const std::exception &error) {
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError, error.what());
    return 70;
  } catch (...) {
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             "the Program engine failed with an unknown error");
    return 71;
  }
}
