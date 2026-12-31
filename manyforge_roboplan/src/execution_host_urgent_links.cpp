// The execution host's urgent-control links (OD-541; urgent_control.fbs):
// the `mf_urgent_links` reader, the Stop forms' memory-only acceptance on it,
// the speed override's hand-off to the runtime-scale lane, and the links'
// loss.
//
// Rules (AGENTS.md, "Concurrency and real-time"; model C2, C3, C17, C21, C22):
// - One thread reads the three links (a static poll set, no ROS wait, no
//   composition lock, joined when the surface stops); one frame per ready
//   source per turn, round-robin, so a flooding producer never holds up the
//   others' Stops.
// - A Stop is accepted on the reader thread: PreemptPlanning, then the
//   Kernel's Stop (memory only); its reply leaves with MSG_DONTWAIT. A reply
//   that does not fit means the producer stopped reading: the link's loss.
// - The speed override goes to the existing runtime-scale lane with its
//   reply handle {link, request_seq}; that lane answers it once.
// - A peer defect (an unverified, oversized or unexpected frame) closes the
//   link after one UrgentClose (C21); any loss of a link between live
//   processes is a component fault that ends the host (OD-541 (5)).

#include "execution_host_surface.hpp"
#include "execution_host_responses.hpp"
#include "execution_host_typed_values.hpp"

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_link_schema/urgent_control_generated.h>

#include <poll.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <string>
#include <string_view>

namespace manyforge::roboplan_backend::host_detail {
namespace {

constexpr std::array<std::string_view, 3> kUrgentLinkElements{
    "urgent_link.manager", "urgent_link.headless", "urgent_link.engine"};

/// The urgent links' one ExecutionReply encoder and one frame encoder per
/// answering thread (the reader and the runtime-scale lane), reserved to the
/// frame bound at first use and kept (C2: no growth after it).
[[nodiscard]] flatbuffers::FlatBufferBuilder &UrgentReplyBuilder() noexcept {
  thread_local flatbuffers::FlatBufferBuilder fbb(kMaxUrgentFrameBytes);
  fbb.Clear();
  return fbb;
}

[[nodiscard]] flatbuffers::FlatBufferBuilder &UrgentFrameBuilder() noexcept {
  thread_local flatbuffers::FlatBufferBuilder fbb(kMaxUrgentFrameBytes);
  fbb.Clear();
  return fbb;
}

[[nodiscard]] const link::UrgentFrame *VerifiedUrgentFrame(const std::uint8_t *data,
                                                           const std::size_t size) noexcept {
  flatbuffers::Verifier::Options options;
  options.max_depth = link::catalog::kUrgentFrameVerifierMaxDepth;
  options.max_tables = link::catalog::kUrgentFrameVerifierMaxTables;
  flatbuffers::Verifier verifier(data, size, options);
  return link::VerifyUrgentFrameBuffer(verifier) ? link::GetUrgentFrame(data) : nullptr;
}

/// The commands an urgent link carries (OD-541 (1), OD-537).
[[nodiscard]] bool IsUrgentCommand(const link::Command type) noexcept {
  switch (type) {
    case link::Command::stop:
    case link::Command::stop_all:
    case link::Command::halt:
    case link::Command::cell_stop:
    case link::Command::recognized_stop:
    case link::Command::stop_program_run:
    case link::Command::stop_program_selection:
    case link::Command::set_runtime_scale_control:
      return true;
    default:
      return false;
  }
}

/// An engine Stop's L1 row: the arm its terminal result takes on L1. NONE:
/// no engine Stop takes this form (the engine's target Stop is the ordered
/// L1 `target_stop`; a plain `stop` correlated to the engine is refused).
[[nodiscard]] link::L1Request EngineStopRow(const CommandKind kind) noexcept {
  switch (kind) {
    case CommandKind::kStopProgramRun: return link::L1Request::run_stop_program_run;
    case CommandKind::kStopProgramSelection: return link::L1Request::run_stop_program_selection;
    case CommandKind::kCellStop: return link::L1Request::cell_cell_stop;
    default: return link::L1Request::NONE;
  }
}

/// A peer defect's close error (C21): `execution_command_invalid` with its
/// reason.
[[nodiscard]] core::ErrorDTO InvalidFrame(const core::ErrorReason reason) {
  return core::MakeError("execution_command_invalid", reason);
}

/// `execution_command_invalid` with its typed problem (program_run arm).
[[nodiscard]] core::ErrorDTO InvalidMember(std::string path, const core::ProblemKind kind) {
  return core::ProblemError(std::move(path), kind)
      .AsError<link::ErrorDetailsProgramRunT>("execution_command_invalid");
}

}  // namespace

std::optional<core::ErrorDTO> ExecutionCommandSurface::UrgentLinkCapacityRefusal(
    const int fd, const std::size_t frames, const link::UrgentProducer producer) {
  int sent = 0;
  int received = 0;
  socklen_t size = sizeof(int);
  if (::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sent, &size) != 0) FailErrno("read urgent link SO_SNDBUF");
  size = sizeof(int);
  if (::getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &received, &size) != 0) FailErrno("read urgent link SO_RCVBUF");
  const auto capacity = static_cast<std::uint64_t>(std::min(sent, received));
  const auto needed = static_cast<std::uint64_t>(frames) * kMaxUrgentFrameBytes;
  if (needed <= capacity) return std::nullopt;
  link::ErrorDetailsSizeLimitT details;
  details.bound_bytes = capacity;
  details.actual_bytes = needed;
  details.instance_id = std::string(kUrgentLinkElements[static_cast<std::size_t>(producer)]);
  return core::MakeError("urgent_link_capacity_exceeded", std::move(details));
}

void ExecutionCommandSurface::RunUrgentLinks(const std::stop_token stop_token) noexcept {
  const std::stop_callback wake_on_stop(stop_token, [this] { WakeLanes(); });
  for (std::size_t index = 0U; index < urgent_links_.size(); ++index)
    if (urgent_links_[index].fd) SendUrgentHello(index);
  // The one receive buffer: a frame is read whole into it (MSG_TRUNC reports
  // a longer one's real size).
  alignas(8) std::array<std::uint8_t, kMaxUrgentFrameBytes> buffer;
  std::array<pollfd, 4> descriptors{};
  std::size_t cursor = 0U;
  while (!stop_token.stop_requested() && !LanesWoken()) {
    descriptors[0] = {lane_wake_.get(), POLLIN, 0};
    for (std::size_t index = 0U; index < urgent_links_.size(); ++index) {
      // A negative descriptor (no such link, or ended) is ignored by poll().
      const auto &urgent = urgent_links_[index];
      descriptors[1U + index] = {urgent.fd && !urgent.ended ? urgent.fd.get() : -1, POLLIN, 0};
    }
    int ready = -1;
    do {
      ready = ::poll(descriptors.data(), static_cast<nfds_t>(descriptors.size()), -1);
    } while (ready < 0 && errno == EINTR && !stop_token.stop_requested());
    if (stop_token.stop_requested() || (ready > 0 && descriptors[0].revents != 0)) return;
    if (ready < 0) {
      // A static set of four descriptors: an unexplained failure, the links'
      // loss as a whole.
      UrgentLinkLost(cursor, core::ErrorReason::closed_by_peer);
      return;
    }
    // One frame per ready source per turn (OD-541 amendment 2026-12-10),
    // round-robin: the first source visited moves on by one each turn.
    for (std::size_t step = 0U; step < urgent_links_.size(); ++step) {
      const std::size_t index = (cursor + step) % urgent_links_.size();
      const short revents = descriptors[1U + index].revents;
      if (revents == 0) continue;
      if (stop_token.stop_requested() || urgent_link_failed_.load(std::memory_order_acquire)) return;
      ServeUrgentFrame(index, revents, buffer.data());
    }
    cursor = (cursor + 1U) % urgent_links_.size();
    if (urgent_link_failed_.load(std::memory_order_acquire)) return;
  }
}

void ExecutionCommandSurface::SendUrgentHello(const std::size_t index) noexcept {
  auto &fbb = UrgentFrameBuilder();
  const auto hello = link::CreateUrgentHello(fbb, link::catalog::kUrgentFrameSchemaVersion,
                                             urgent_links_[index].producer);
  link::FinishUrgentFrameBuffer(fbb, link::CreateUrgentFrame(fbb, link::UrgentBody::hello, hello.Union()));
  ssize_t sent = -1;
  do {
    sent = ::send(urgent_links_[index].fd.get(), fbb.GetBufferPointer(), fbb.GetSize(),
                  MSG_NOSIGNAL | MSG_DONTWAIT);
  } while (sent < 0 && errno == EINTR);
  if (sent != static_cast<ssize_t>(fbb.GetSize())) UrgentLinkLost(index, core::ErrorReason::peer_closed_link);
}

void ExecutionCommandSurface::ServeUrgentFrame(const std::size_t index, const short revents,
                                               std::uint8_t *const buffer) noexcept {
  auto &urgent = urgent_links_[index];
  if ((revents & POLLIN) == 0) {
    // Hung up or failed with nothing left to read.
    UrgentLinkLost(index, core::ErrorReason::closed_by_peer);
    return;
  }
  ssize_t count = -1;
  do {
    count = ::recv(urgent.fd.get(), buffer, kMaxUrgentFrameBytes, MSG_DONTWAIT | MSG_TRUNC);
  } while (count < 0 && errno == EINTR);
  if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
  if (count <= 0) {
    // EOF: the producer closed its end (it exited).
    if (count == 0 && urgent.producer == link::UrgentProducer::engine && PlannedStopComplete()) {
      urgent.ended = true;
      return;
    }
    UrgentLinkLost(index, core::ErrorReason::closed_by_peer);
    return;
  }
  const auto size = static_cast<std::size_t>(count);
  try {
    if (size > kMaxUrgentFrameBytes) {
      CloseUrgentLink(index, core::MakeError("execution_command_oversized",
                                             core::ErrorReason::member_over_capacity));
      return;
    }
    const auto *frame = VerifiedUrgentFrame(buffer, size);
    if (frame == nullptr) {
      CloseUrgentLink(index, InvalidFrame(core::ErrorReason::frame_not_verified));
      return;
    }
    if (!urgent.hello_seen) {
      // C22: the version once, at the first frame; the producer is the link's.
      const auto *hello = frame->body_as_hello();
      if (hello == nullptr || hello->producer() != urgent.producer) {
        CloseUrgentLink(index, InvalidFrame(core::ErrorReason::hello_invalid));
        return;
      }
      if (hello->schema_version() != link::catalog::kUrgentFrameSchemaVersion) {
        CloseUrgentLink(index, core::MakeError("link_schema_version_mismatch"));
        return;
      }
      // Both record arrays use the cell's prequalified Stop lane count.
      // Hello can precede the first Kernel publication.
      if (std::ranges::none_of(urgent_links_, [](const auto &link) { return link.hello_seen; })) {
        urgent_acceptance_.prepare(kMaximumIdentityBytes);
        urgent_stop_decoder_.prepare();
        typed_values::PrepareStopAccepted(urgent_acceptance_.accepted.stop, kNativeMaximumLiveStopParticipants);
      }
      urgent.hello_seen = true;
      return;
    }
    if (frame->body_type() == link::UrgentBody::hello) {
      CloseUrgentLink(index, InvalidFrame(core::ErrorReason::second_hello));
      return;
    }
    const auto *request = frame->body_as_request();
    const auto *command =
        request == nullptr
            ? nullptr
            : VerifiedExecutionCommand(std::string_view(reinterpret_cast<const char *>(request->command()->data()),
                                                        request->command()->size()));
    if (command == nullptr ||
        (request->engine() != nullptr && urgent.producer != link::UrgentProducer::engine)) {
      CloseUrgentLink(index, InvalidFrame(core::ErrorReason::frame_not_verified));
      return;
    }
    if (!IsUrgentCommand(command->command_type())) {
      CloseUrgentLink(index, core::MakeError("execution_control_command_unsupported"));
      return;
    }
    const auto request_seq = request->request_seq();
    auto &fbb = UrgentReplyBuilder();
    ReplyOutcome response;
    try {
      if (command->command_type() == link::Command::set_runtime_scale_control) {
        auto decoded = DecodeCommand(*command);
        // OD-541 (3): answered by the runtime-scale lane, once.
        if (EnqueueUrgentDeferred(runtime_scale_lane_, UrgentReplyHandle{index, request_seq},
                                  std::move(decoded)))
          return;
        response = RefuseKernel(core::MakeError(runtime_scale_lane_.busy_code));
      } else {
        const auto &decoded = urgent_stop_decoder_.decode(*command);
        if (composition_access_.addressed_kernel.load() == nullptr) {
          response = OwnerNotReadyResponse(decoded);
        } else {
          response = UrgentStop(decoded, request->engine(), fbb);
          if (decoded.kind == CommandKind::kHalt && urgent.producer == link::UrgentProducer::manager)
            planned_stop_ = urgent_acceptance_.accepted.stop.event_id;
        }
      }
    } catch (const std::exception &error) {
      fbb.Clear();
      response = RefuseKernel(ExecutionCommandExceptionError(error));
    }
    SendUrgentReply(index, request_seq, fbb, response);
  } catch (...) {
    // As ServeRequest: a refusal that could not be written leaves the
    // request unanswered, so its producer can no longer be served.
    UrgentLinkLost(index, core::ErrorReason::frame_not_verified);
  }
}

bool ExecutionCommandSurface::PlannedStopComplete() const {
  if (!planned_stop_) return false;
  const auto stop = StableKernel().read_stop(*planned_stop_);
  return stop.ok() && stop.value().complete &&
         stop.value().result != core::StopEventResult::kSomeFailed;
}

ReplyOutcome ExecutionCommandSurface::UrgentStop(const Command &command,
                                                 const link::UrgentEngineCorrelation *const engine,
                                                 flatbuffers::FlatBufferBuilder &fbb) {
  std::optional<std::uint64_t> route;
  if (engine != nullptr) {
    // Engine cross-link: the route the engine reserved, of its current L1
    // session (this application start: one L1 link per host lifetime) and
    // an open run, kept before the Stop so its L1 result has its route.
    const auto row = EngineStopRow(command.kind);
    if (row == link::L1Request::NONE)
      return RefuseKernel(InvalidMember("engine", core::ProblemKind::unsupported));
    if (engine->l1_session_epoch() != application_start_id_.value)
      return RefuseKernel(InvalidMember("engine.l1_session_epoch", core::ProblemKind::stale));
    if (!engine_elements_.ReserveUrgentStop(engine->l1_request_id(), engine->program_run_id(), row))
      return RefuseKernel(InvalidMember("engine.program_run_id", core::ProblemKind::stale));
    route = engine->l1_request_id();
  }
  PreemptPlanning();
  try {
    SubmitStop(command, StableKernel(), urgent_acceptance_);
  } catch (...) {
    if (route) engine_elements_.ReleaseUrgentStop(*route);
    throw;
  }
  const auto *selection = command.kind == CommandKind::kStopProgramSelection ? &urgent_acceptance_.snapshot : nullptr;
  const auto &stop = urgent_acceptance_.accepted.stop;
  if (route)
    engine_elements_.BindUrgentStop(*route, stop.event_id.value(), selection);
  // OD-541 amendment (a): the acceptance only.
  const auto written = typed_values::WriteStopAccepted(fbb, stop);
  switch (command.kind) {
    case CommandKind::kStopProgramRun:
      return Ok(link::Reply::stop_program_run, link::CreateStopProgramRunReply(fbb, written));
    case CommandKind::kStopAll: return Ok(link::Reply::stop_all, link::CreateStopAllReply(fbb, written));
    case CommandKind::kHalt: return Ok(link::Reply::halt, link::CreateHaltReply(fbb, written));
    case CommandKind::kCellStop: return Ok(link::Reply::cell_stop, link::CreateCellStopReply(fbb, written));
    case CommandKind::kRecognizedStop:
      return Ok(link::Reply::recognized_stop, link::CreateRecognizedStopReply(fbb, written));
    // A Program-selection Stop's urgent acceptance is its StopAccepted (the
    // `stop` arm); its whole ProgramSelectionAccepted (up to 800 KB) is read
    // by the caller on the ordinary lane (Gateway::SelectionStop).
    default: return Ok(link::Reply::stop, link::CreateStopReply(fbb, written));
  }
}

void ExecutionCommandSurface::SendUrgentReply(const std::size_t index, const std::uint64_t request_seq,
                                              flatbuffers::FlatBufferBuilder &fbb,
                                              const ReplyOutcome &response) noexcept {
  try {
    auto bytes = typed_values::FinishExecutionReply(fbb, response);
    auto &frame = UrgentFrameBuilder();
    // The frame's own members: root, identifier, vtables, union, sequence
    // and the vector's length (under 64 bytes).
    constexpr std::size_t kFrameOverheadBytes = 64U;
    if (bytes.size() + kFrameOverheadBytes > kMaxUrgentFrameBytes) {
      fbb.Clear();
      ReplyRefusal oversized;
      oversized.error = core::MakeError("execution_command_response_oversized",
                                        core::ErrorReason::member_over_capacity);
      oversized.producer = "kernel";
      bytes = typed_values::FinishExecutionReply(fbb, oversized);
    }
    // The nested reply keeps its 8-byte alignment (its own scalars).
    frame.ForceVectorAlignment(bytes.size(), sizeof(std::uint8_t), 8U);
    const auto nested = frame.CreateVector(bytes.data(), bytes.size());
    const auto reply = link::CreateUrgentReply(frame, request_seq, nested);
    link::FinishUrgentFrameBuffer(frame, link::CreateUrgentFrame(frame, link::UrgentBody::reply, reply.Union()));
    ssize_t sent = -1;
    do {
      sent = ::send(urgent_links_[index].fd.get(), frame.GetBufferPointer(), frame.GetSize(),
                    MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    // OD-521 (1): a refusal's History records go after it.
    if (const auto *refusal = std::get_if<ReplyRefusal>(&response))
      for (const auto &record : refusal->history) record->Write(ExecutionEventStream::kSendDeadline);
    // A full socket: the producer does not read its replies; a gone one:
    // either is the link's loss (OD-541 (5)).
    if (sent != static_cast<ssize_t>(frame.GetSize()))
      UrgentLinkLost(index, core::ErrorReason::peer_closed_link);
  } catch (...) {
    UrgentLinkLost(index, core::ErrorReason::peer_closed_link);
  }
}

void ExecutionCommandSurface::CloseUrgentLink(const std::size_t index, const core::ErrorDTO &error) noexcept {
  try {
    auto &frame = UrgentFrameBuilder();
    const auto written = typed_values::WriteLinkError(frame, error);
    link::FinishUrgentFrameBuffer(
        frame, link::CreateUrgentFrame(frame, link::UrgentBody::close, link::CreateUrgentClose(frame, written).Union()));
    // C21: one typed frame, never waited for.
    static_cast<void>(::send(urgent_links_[index].fd.get(), frame.GetBufferPointer(), frame.GetSize(),
                             MSG_NOSIGNAL | MSG_DONTWAIT));
  } catch (...) {
    // The close frame could not be written: the link closes without it.
  }
  UrgentLinkLost(index, core::ErrorReason::frame_not_verified);
}

void ExecutionCommandSurface::UrgentLinkLost(const std::size_t index, const core::ErrorReason reason) noexcept {
  // Reader thread or runtime-scale lane: the descriptor stays open until the
  // surface ends, so a late deferred reply fails (EPIPE) and never reaches
  // another file; every link stops being read once one is lost.
  static_cast<void>(::shutdown(urgent_links_[index].fd.get(), SHUT_RDWR));
  if (urgent_link_lost_claimed_.exchange(true, std::memory_order_acq_rel)) return;
  urgent_lost_link_ = index;
  urgent_lost_reason_ = reason;
  urgent_link_failed_.store(true, std::memory_order_release);
  core::LogLine(core::LogSeverity::kError,
                std::string("execution host: urgent link lost (") + std::string(kUrgentLinkElements[index]) + ")",
                "urgent_link_lost");
  WakeLanes();
}

core::ErrorDTO ExecutionCommandSurface::UrgentLinkLostError() const {
  link::ErrorDetailsExecutionTimingT details;
  details.element = std::string(kUrgentLinkElements[urgent_lost_link_]);
  return core::MakeError("urgent_link_lost", urgent_lost_reason_, std::move(details));
}

}  // namespace manyforge::roboplan_backend::host_detail
