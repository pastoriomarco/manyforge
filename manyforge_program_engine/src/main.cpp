// manyforge_program_engine: the Program engine process (engine-receiver
// contract §1). Started and supervised by the Manager under the application
// role `program_runner`; any exit ends the application (OD-122). No Python,
// no ROS and no HTTP run here (OD-404, O13).
//
//   manyforge_program_engine --application-start-id <16 lowercase hex>
//       --execution-run-root <dir> --manager-run-root <dir>
//       [--manager-liveness-socket <path> --cell-id <id>]
//       [--persistent-key-register-directory <dir>]
//   (engine_options.hpp maps the Python runner's options.)
//
// Threads: this thread is the one event loop (EventLoop::RunUntil, OD-470
// (aw) N1): one epoll set holding the kept links (L1, L2; L3 once
// connected), which the loop reads and writes itself (EngineLinkPort: no
// reader or writer thread, no inbox), P1 and P2 (their listening sockets and
// the Manager's one connection each: ProgramCommandPort, StatusPort; OD-470
// (aw) N8, (w)), and the wake descriptor the stop signal writes. The records
// writer carries History records to P4 and log lines to stderr (OD-419); P4's
// acceptor is the gateway's (program_link.hpp); P3 is the liveness server's
// one thread (N7); the stored-values register has its own disk writer.
// Nothing on the loop waits on a peer, a socket or a
// disk.
//
// Manager loss (DL-31, OD-121 (1)): nothing here reacts to a quiet Manager;
// there is no timer. A broken L2 is a component fault (OD-405, the loop's
// LinkLost); the Manager's exit ends the application (OD-122), which reaches
// this process as SIGTERM (the supervisor's parent-death signal).
//
// The run starter is S2.7's (run_starter.hpp); the Applied Program's
// initial scene for the scene preparation (SceneTargetSource) is still owed.

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/engine_link_port.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/engine_options.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/eventfd_waiter.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/model_link.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/program_command_port.hpp"
#include "manyforge_program_engine/records_writer.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/run_starter.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"
#include "manyforge_program_engine/urgent_stop_port.hpp"

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_headless/gateway_core.hpp>
#include <manyforge_headless/program_link.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <flatbuffers/flatbuffers.h>

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <charconv>
#include <cstdlib>
#include <system_error>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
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
      : std::runtime_error(engine::ErrorJson(error)), error_(std::move(error)) {}
  [[nodiscard]] const engine::TypedError &error() const noexcept { return error_; }

 private:
  engine::TypedError error_;
};

/// A core error as the engine's own typed error (the same code, reason,
/// details, cause and outside text); `producer_if_none` names this boundary
/// when the error names none. The loop's internal fault and a gateway
/// refusal cross into the engine this way.
[[nodiscard]] engine::TypedError EngineError(const manyforge::core::ErrorDTO &error,
                                             const std::string_view producer_if_none = {}) {
  return engine::TypedErrorOfCore(error, producer_if_none);
}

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

// --- P4's socket behind the records writer's channel. ---

class RecordsSocketChannel final : public engine::RecordsChannel {
 public:
  explicit RecordsSocketChannel(gateway::ProgramRecordsPublisher &publisher)
      : publisher_(publisher) {}
  bool Send(const std::string_view frame) override { return publisher_.Send(frame); }
  void EndWaits() noexcept override { publisher_.EndWaits(); }

 private:
  gateway::ProgramRecordsPublisher &publisher_;
};

/// The environment variable naming the engine's end of the Manager's urgent
/// socketpair (OD-541 (1)): the one descriptor that crossed exec.
// Set by the Manager's supervisor (application_process_supervisor.hpp,
// kUrgentControlFdVariable).
constexpr const char *kUrgentFdVariable = "MANYFORGE_URGENT_FD";

/// The inherited urgent descriptor, read once here (OD-541 (1)): CLOEXEC is
/// set again at once, so no descendant inherits it. Missing or not a
/// descriptor: the start is refused.
[[nodiscard]] int TakeUrgentFd() {
  const char *text = std::getenv(kUrgentFdVariable);
  int fd = -1;
  if (text != nullptr) {
    const std::string_view value(text);
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), fd);
    if (parsed.ec != std::errc() || parsed.ptr != value.data() + value.size())
      fd = -1;
  }
  if (fd < 0 || ::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)
    throw StartRefused(engine::TypedError::Make(codes::kExecutionOwnerUnavailable,
                                                manyforge::link::ErrorReason::link_not_made,
                                                {.producer = engine::kEngineProducer}));
  ::unsetenv(kUrgentFdVariable);
  return fd;
}

[[nodiscard]] std::int64_t UtcNow() {
  return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count());
}

int Serve(const engine::EngineOptions &options) {
  engine::SteadyMonotonicClock clock;
  engine::EventFdWaiter wake;
  g_wake_fd.store(wake.fd(), std::memory_order_release);
  engine::LoopProgress progress;

  // P4 first: every record and log line from here on goes through the one
  // records writer.
  gateway::ProgramRecordsPublisher records_socket(options.manager_run_root,
                                                 engine::EncodeP4Hello(options.application_start_id));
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
                                                   options.application_start_id, log, &log);
    if (auto *refused = std::get_if<engine::TypedError>(&opened))
      throw StartRefused(std::move(*refused));
    stored_values = std::move(std::get<std::unique_ptr<engine::PersistentRegister>>(opened));
  }

  // The build's catalog rules (OD-493 D3), read once here so that no run
  // start pays for it (OD-497 (34)).
  static_cast<void>(engine::CatalogParameterRules::Build());

  engine::EventLoop loop(clock, log);
  loop.SetWakeFd(wake.fd());
  // Only the first connect is limited (contract §1, "A broken connection").
  const auto connect_limit = gateway::GatewayConfig{}.connect_limit;
  const gateway::PinnedRunRoot host_root(options.execution_run_root,
                                         std::string(codes::kExecutionOwnerUnavailable));
  engine::EngineLinkPort host(
      engine::LinkId::kExecutionHost,
      host_root.Connect(manyforge::engine_link::kExecutionEngineSocketName, connect_limit),
      manyforge::engine_link::kExecutionHostLink, options.application_start_id, loop);
  // OD-541: the engine's Stops go on its urgent link to the host, each with
  // its logical L1 route (L1's session: this application start).
  const auto l1_session_epoch = engine::L1SessionEpochOf(options.application_start_id);
  if (!l1_session_epoch.has_value())
    throw StartRefused(engine::TypedError::Make(codes::kExecutionOwnerUnavailable,
                                                manyforge::link::ErrorReason::link_not_made,
                                                {.producer = engine::kEngineProducer}));
  engine::UrgentStopPort urgent(TakeUrgentFd(), host, *l1_session_epoch, loop);
  const gateway::PinnedRunRoot manager_root(options.manager_run_root,
                                            std::string(codes::kManagerCommandUnavailable));
  engine::EngineLinkPort manager(
      engine::LinkId::kManager,
      manager_root.Connect(manyforge::engine_link::kManagerEngineSocketName, connect_limit),
      manyforge::engine_link::kManagerLink, options.application_start_id, loop);
  // L3 (S2.6): connected at the first run start whose Program has a model
  // node; never reopened.
  engine::ModelLinkPort model(
      [&manager_root, connect_limit]() -> std::variant<int, engine::TypedError> {
        try {
          return manager_root.Connect(manyforge::engine_link::kModelReceiverSocketName, connect_limit);
        } catch (const gateway::GatewayError &error) {
          return EngineError(error.error(), engine::kEngineProducer);
        }
      },
      options.application_start_id, loop);
  loop.AttachLink(engine::LinkId::kExecutionHost, host);
  loop.AttachLink(engine::LinkId::kManager, manager);
  loop.AttachLink(engine::LinkId::kModelReceiver, model);
  loop.AttachUrgent(urgent);

  // P3.
  engine::EngineLiveness liveness(
      engine::LivenessIdentity{options.cell_id.value_or(std::string()),
                               std::string(engine::kEngineOwnerId),
                               options.application_start_id},
      progress, log, options.manager_liveness_socket.has_value());
  std::unique_ptr<gateway::ProgramLivenessServer> liveness_socket;
  // P2 and P1 on the loop: their sockets bound now; the Manager's
  // connections are taken in the loop's turns. A lost one latches the
  // Manager link's fault (OD-470 (bd)).
  const gateway::ProgramSocket status_socket(options.manager_run_root, gateway::kProgramStatusSocketName);
  engine::StatusPort status(status_socket.fd(), loop, liveness, options.application_start_id, log);
  const gateway::ProgramSocket command_socket(options.manager_run_root, gateway::kProgramCommandSocketName);
  // The value reads are answered fresh from the cycle owner (OD-470 (w)),
  // which is made below with this port as its reply side.
  const engine::CycleOwner *cycle = nullptr;
  engine::ProgramCommandPort commands(
      command_socket.fd(), loop, liveness, liveness, status,
      engine::SurfaceFacts{options.application_start_id,
                           [&log] { return log.AttemptHealth(); },
                           [&log] { return log.RecordHealth(); }},
      [&cycle] { return cycle->CurrentValues(); }, log);

  engine::LoopOwnerRequests requests(loop);
  // S2.7: the Applied Program read into the run's setup. The simulator owner
  // is the Scenario's simulator component (OD-427: ScenarioHasSimulator).
  engine::AppliedSceneTargets scene_targets;
  engine::ProgramRunStarter starter(
      engine::RunStarterConfig{options.application_start_id, stored_values.get(),
                               options.manager_liveness_socket.has_value(), &scene_targets});
  engine::CycleOwner owner(clock, loop, requests, starter, commands, status, scene_targets);
  cycle = &owner;
  status.Attach(owner);
  // History on P4 (run started and finished, attempts, instant-node counts,
  // flight recorders, Reset outcomes), the runner fault of a publication
  // fault, the stored-value commands.
  engine::HistoryRecorder history(log, clock, UtcNow, log, options.application_start_id);
  engine::AppliedProgramValues applied_values;
  owner.SetHistory(&history);
  owner.SetFaultLatch(&liveness);
  owner.SetModelLink(model);
  owner.SetStoredValues(stored_values.get(), &applied_values, &log);
  if (options.manager_liveness_socket.has_value()) {
    liveness_socket = std::make_unique<gateway::ProgramLivenessServer>(
        *options.manager_liveness_socket,
        [&liveness](const std::string_view packet) { return liveness.Handle(packet); });
    liveness_socket->Start();
  }
  // An already Applied Program gets its between-runs value source at start
  // (its reads are owner requests; the loop takes their answers).
  owner.EstablishBetweenRunsSource();

  loop.RunUntil(g_stop, progress, [&log, &liveness](manyforge::core::ErrorDTO error) {
    log.Line(manyforge::core::LogSeverity::kError, engine::kEngineInternalErrorCode,
             manyforge::core::ErrorJson(error));
    liveness.LatchInternalError(EngineError(error));
  });

  // Shutdown: commands first, then status and liveness, the links, the open
  // History episodes, the disk writers. P4 is last, by its objects' order:
  // the records writer ends with what its queue still holds (no wait for the
  // socket; what does not go is counted lost), then the socket closes.
  g_wake_fd.store(-1, std::memory_order_release);
  commands.Close();
  status.Close();
  if (liveness_socket != nullptr)
    liveness_socket->Close();
  model.Close();
  manager.Close();
  urgent.Close();
  host.Close();
  history.Finish();
  stored_values.reset();
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  manyforge::core::SetProcessRole("program_runner");
  manyforge::core::InstallCrashEvidence();
  // The engine's writer epoch, drawn once at start (OD-547 (1)).
  static_cast<void>(engine::EngineErrorReferences());
  const auto refuse = [](const engine::TypedError &refused) {
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError, engine::ErrorJson(refused), refused.code());
    return engine::StartRefusalExitStatus(refused.code());
  };
  try {
    InstallSignalHandlers();
    auto parsed = engine::ParseEngineOptions(std::vector<std::string>(argv + 1, argv + argc));
    if (const auto *refused = std::get_if<engine::TypedError>(&parsed))
      return refuse(*refused);
    return Serve(std::get<engine::EngineOptions>(parsed));
  } catch (const StartRefused &refused) {
    return refuse(refused.error());
  } catch (const gateway::GatewayError &error) {
    // The gateway's typed error (the Manager's own): its code and its
    // compact JSON.
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             manyforge::core::ErrorJson(error.error()), error.code());
    return engine::StartRefusalExitStatus(error.code());
  } catch (const std::exception &error) {
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError, error.what());
    return 70;
  } catch (...) {
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             "the Program engine failed with an unknown error");
    return 71;
  }
}
