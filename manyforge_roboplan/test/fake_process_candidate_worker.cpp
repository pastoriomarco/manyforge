#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "roboplan_worker_protocol.hpp"

namespace manyforge::roboplan_backend {
namespace {

using worker_protocol::Frame;
using worker_protocol::MessageType;

constexpr std::size_t kHeaderBytes = 16U;

[[noreturn]] void fail(std::string message) {
  throw std::runtime_error(std::move(message));
}

void constrain_to_parent(int argc, char **argv) {
  if (argc != 3 || std::string_view(argv[1]) != "--parent-pid") {
    fail("usage: fake_process_candidate_worker --parent-pid PID");
  }
  pid_t expected_parent{};
  const std::string_view encoded(argv[2]);
  const auto parsed = std::from_chars(
      encoded.data(), encoded.data() + encoded.size(), expected_parent);
  if (encoded.empty() || parsed.ec != std::errc{} ||
      parsed.ptr != encoded.data() + encoded.size() || expected_parent <= 0) {
    fail("fake worker parent PID is malformed");
  }
  if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
    fail("fake worker could not set its parent-death signal");
  }
  if (::getppid() != expected_parent) {
    fail("parent exited before fake worker containment was established");
  }
}

void read_all(int descriptor, void *output, std::size_t size) {
  auto *bytes = static_cast<char *>(output);
  std::size_t offset = 0U;
  while (offset < size) {
    const auto count = ::read(descriptor, bytes + offset, size - offset);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      fail("fake worker read failed");
    }
    offset += static_cast<std::size_t>(count);
  }
}

void write_all(int descriptor, const void *input, std::size_t size) {
  const auto *bytes = static_cast<const char *>(input);
  std::size_t offset = 0U;
  while (offset < size) {
    const auto count =
        ::send(descriptor, bytes + offset, size - offset, MSG_NOSIGNAL);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      fail("fake worker write failed");
    }
    offset += static_cast<std::size_t>(count);
  }
}

[[nodiscard]] std::uint16_t
u16(const std::array<unsigned char, kHeaderBytes> &header, std::size_t offset) {
  return static_cast<std::uint16_t>(header[offset]) |
         (static_cast<std::uint16_t>(header[offset + 1U]) << 8U);
}

[[nodiscard]] std::uint32_t
u32(const std::array<unsigned char, kHeaderBytes> &header, std::size_t offset) {
  std::uint32_t value = 0U;
  for (unsigned shift = 0U; shift < 32U; shift += 8U) {
    value |= static_cast<std::uint32_t>(header[offset++]) << shift;
  }
  return value;
}

[[nodiscard]] std::uint64_t
u64(const std::array<unsigned char, kHeaderBytes> &header, std::size_t offset) {
  std::uint64_t value = 0U;
  for (unsigned shift = 0U; shift < 64U; shift += 8U) {
    value |= static_cast<std::uint64_t>(header[offset++]) << shift;
  }
  return value;
}

void set_u16(std::array<unsigned char, kHeaderBytes> &header,
             std::size_t offset, std::uint16_t value) {
  header[offset] = static_cast<unsigned char>(value & 0xffU);
  header[offset + 1U] = static_cast<unsigned char>((value >> 8U) & 0xffU);
}

template <typename Value>
void set_integer(std::array<unsigned char, kHeaderBytes> &header,
                 std::size_t offset, Value value) {
  for (unsigned shift = 0U; shift < sizeof(Value) * 8U; shift += 8U) {
    header[offset++] = static_cast<unsigned char>((value >> shift) & 0xffU);
  }
}

[[nodiscard]] Frame receive_frame(int descriptor) {
  std::array<unsigned char, kHeaderBytes> header{};
  read_all(descriptor, header.data(), header.size());
  if (u32(header, 0U) != worker_protocol::kFrameMagic ||
      u16(header, 4U) != worker_protocol::kProtocolVersion) {
    fail("fake worker received malformed frame");
  }
  const auto size = u64(header, 8U);
  if (size > 16U * 1024U * 1024U) {
    fail("fake worker payload is too large");
  }
  std::string payload(static_cast<std::size_t>(size), '\0');
  if (!payload.empty()) {
    read_all(descriptor, payload.data(), payload.size());
  }
  const auto type = static_cast<MessageType>(u16(header, 6U));
  // A Plan or IK starts with its map generation (OD-649), which the fake
  // ignores (read(2) also drops a carried map descriptor).
  if (type == MessageType::kPlan || type == MessageType::kIk) {
    std::string_view request;
    static_cast<void>(worker_protocol::decode_request_map(payload, &request));
    payload = std::string(request);
  }
  return {type, std::move(payload)};
}

void send_frame(int descriptor, MessageType type, std::string_view payload,
                std::uint16_t version = worker_protocol::kProtocolVersion) {
  std::array<unsigned char, kHeaderBytes> header{};
  set_integer(header, 0U, worker_protocol::kFrameMagic);
  set_u16(header, 4U, version);
  set_u16(header, 6U, static_cast<std::uint16_t>(type));
  set_integer(header, 8U, static_cast<std::uint64_t>(payload.size()));
  write_all(descriptor, header.data(), header.size());
  if (!payload.empty()) {
    write_all(descriptor, payload.data(), payload.size());
  }
}

[[nodiscard]] std::vector<double>
angular_positions(const core::ControlledStateDTO &state) {
  std::vector<double> result;
  result.reserve(state.positions.size());
  for (const auto &position : state.positions) {
    const auto *angular = std::get_if<core::AngularPositionDTO>(&position);
    if (angular == nullptr) {
      fail("fake worker requires angular state");
    }
    result.push_back(angular->value_rad);
  }
  return result;
}

[[nodiscard]] core::TrajectoryDTO
trajectory(const RoboPlanCandidateRequestDTO &request) {
  const auto *goal = std::get_if<core::ResolvedJointGoalDTO>(&request.motion);
  if (goal == nullptr) {
    fail("fake worker requires a joint goal");
  }
  auto start = angular_positions(request.start_state);
  if (request.resources.size() != start.size() ||
      request.start_state.joint_names.size() != start.size() ||
      goal->resources.size() != goal->joint_names.size() ||
      goal->resources.size() != goal->positions_rad.size()) {
    fail("fake worker received inconsistent joint dimensions");
  }
  auto target = start;
  for (std::size_t goal_index = 0U; goal_index < goal->resources.size();
       ++goal_index) {
    const auto found =
        std::find(request.resources.begin(), request.resources.end(),
                  goal->resources[goal_index]);
    if (found == request.resources.end()) {
      fail("fake worker goal names an unbound resource");
    }
    const auto index = static_cast<std::size_t>(
        std::distance(request.resources.begin(), found));
    if (request.start_state.joint_names[index] !=
        goal->joint_names[goal_index]) {
      fail("fake worker goal resource and compiled joint disagree");
    }
    target[index] = goal->positions_rad[goal_index];
  }
  const std::vector<double> zeros(start.size(), 0.0);
  return core::TrajectoryDTO{
      request.resources,
      request.start_state.joint_names,
      {core::TrajectoryWaypointDTO{0.0, std::move(start), zeros, zeros},
       core::TrajectoryWaypointDTO{1.0, std::move(target), zeros, zeros}},
      // This no-jerk fixture retains the ordinary native scale slew limits;
      // it grants no extra Stop speed or coordinated-timing certificate.
      core::TrajectoryRuntimeScaleBoundsDTO{4.0, 16.0}};
}

void append_line(const std::string &path, std::string_view text) {
  const int log =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (log < 0 ||
      ::write(log, text.data(), text.size()) != static_cast<ssize_t>(text.size()) ||
      ::close(log) != 0) {
    fail("fake worker could not record an event");
  }
}

[[nodiscard]] const worker_protocol::CancelWord &map_cancel_word() {
  void *mapped = ::mmap(nullptr, sizeof(worker_protocol::CancelWord), PROT_READ,
                        MAP_SHARED, worker_protocol::kCancelWordDescriptor, 0);
  if (mapped == MAP_FAILED) {
    fail("fake worker could not map the cancel word");
  }
  return *static_cast<const worker_protocol::CancelWord *>(mapped);
}

int run() {
  const int descriptor = worker_protocol::kProtocolDescriptor;
  const auto initialize = receive_frame(descriptor);
  if (initialize.type != MessageType::kInitialize) {
    fail("fake worker did not receive initialization");
  }
  const auto input = worker_protocol::decode_initialization(initialize.payload);
  // Cooperative cancel: records "start" per generation and "planning" when
  // its first request arrives, then plans until the client cancels that
  // request and answers it cancelled, like the real worker. Later requests
  // are answered at once; a stale cancel word must not stop them.
  constexpr std::string_view kCooperativeCancelPrefix = "cooperative-cancel:";
  if (input.model.native_scene_name.starts_with(kCooperativeCancelPrefix)) {
    const std::string events(
        input.model.native_scene_name.substr(kCooperativeCancelPrefix.size()));
    const auto &word = map_cancel_word();
    append_line(events, "start\n");
    send_frame(descriptor, MessageType::kReady, {},
               worker_protocol::kProtocolVersion);
    bool first = true;
    for (;;) {
      const auto frame = receive_frame(descriptor);
      if (frame.type == MessageType::kShutdown) {
        return 0;
      }
      if (frame.type != MessageType::kPlan) {
        fail("fake worker received an unsupported request");
      }
      const auto number = worker_protocol::sent_request(word);
      const auto request =
          worker_protocol::decode_candidate_request(frame.payload);
      if (first) {
        first = false;
        append_line(events, "planning\n");
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!worker_protocol::cancel_requested(word, number)) {
          if (std::chrono::steady_clock::now() >= give_up) {
            fail("fake worker was never cancelled");
          }
          ::usleep(1000);
        }
        send_frame(descriptor, MessageType::kPlanResult,
                   worker_protocol::encode_trajectory_result(
                       core::Result<core::TrajectoryDTO>::Err(core::MakeError(
                           "planning_failed",
                           core::ErrorReason::planning_cancelled_by_interrupt))));
        continue;
      }
      send_frame(descriptor, MessageType::kPlanResult,
                 worker_protocol::encode_trajectory_result(
                     worker_protocol::cancel_requested(word, number)
                         ? core::Result<core::TrajectoryDTO>::Err(core::MakeError(
                               "planning_failed",
                               core::ErrorReason::planning_cancelled_by_interrupt))
                         : core::Result<core::TrajectoryDTO>::Ok(trajectory(request))));
    }
  }
  // Occupancy map channel (OD-649). "occupancy-record:<file>": at each plan
  // the worker reads every map datagram queued on its channel, appends its
  // offer number to <file> and acknowledges it, so a test sees exactly what
  // the client sent and when. "occupancy-bad-ack:<marker>": the first
  // generation (no <marker> yet) acknowledges an offer it never received,
  // before it answers ready, while its request stream stays healthy.
  constexpr std::string_view kOccupancyRecordPrefix = "occupancy-record:";
  constexpr std::string_view kOccupancyBadAckPrefix = "occupancy-bad-ack:";
  const bool occupancy_record =
      input.model.native_scene_name.starts_with(kOccupancyRecordPrefix);
  if (occupancy_record ||
      input.model.native_scene_name.starts_with(kOccupancyBadAckPrefix)) {
    const int channel = worker_protocol::kOccupancyMapDescriptor;
    const auto acknowledge = [channel](std::uint64_t offer) {
      const auto bytes = worker_protocol::encode_occupancy_map_acknowledgement(offer);
      if (::send(channel, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT) !=
          static_cast<ssize_t>(bytes.size()))
        fail("fake worker could not acknowledge a map");
    };
    const std::string path(input.model.native_scene_name.substr(
        occupancy_record ? kOccupancyRecordPrefix.size() : kOccupancyBadAckPrefix.size()));
    if (!occupancy_record) {
      const int marker = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (marker >= 0) {
        static_cast<void>(::close(marker));
        acknowledge(7U);
      }
    }
    send_frame(descriptor, MessageType::kReady, {}, worker_protocol::kProtocolVersion);
    for (;;) {
      const auto frame = receive_frame(descriptor);
      if (frame.type == MessageType::kShutdown) {
        return 0;
      }
      if (frame.type != MessageType::kPlan) {
        fail("fake worker received an unsupported request");
      }
      for (; occupancy_record;) {
        std::array<char, worker_protocol::kOccupancyMapMessageBytes> payload{};
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
        iovec data{payload.data(), payload.size()};
        msghdr message{};
        message.msg_iov = &data;
        message.msg_iovlen = 1U;
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        const auto count = ::recvmsg(channel, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (count <= 0) fail("fake worker could not read its map channel");
        for (cmsghdr *header = CMSG_FIRSTHDR(&message); header != nullptr;
             header = CMSG_NXTHDR(&message, header)) {
          int received = -1;
          std::memcpy(&received, CMSG_DATA(header), sizeof(int));
          static_cast<void>(::close(received));
        }
        const auto offer = worker_protocol::decode_occupancy_map_message(
            std::string_view(payload.data(), static_cast<std::size_t>(count)));
        append_line(path, std::to_string(offer.offer) + "\n");
        acknowledge(offer.offer);
      }
      const auto request = worker_protocol::decode_candidate_request(frame.payload);
      send_frame(descriptor, MessageType::kPlanResult,
                 worker_protocol::encode_trajectory_result(
                     core::Result<core::TrajectoryDTO>::Ok(trajectory(request))));
    }
  }
  constexpr std::string_view kCrashOncePrefix = "crash-once:";
  constexpr std::string_view kCountGenerationsPrefix = "count-generations:";
  const bool crash_once =
      input.model.native_scene_name.starts_with(kCrashOncePrefix);
  const bool count_generations =
      input.model.native_scene_name.starts_with(kCountGenerationsPrefix);
  // One line per worker start: the content digest of each scene mesh shape
  // it was initialized with, as carried on the wire.
  constexpr std::string_view kRecordMeshStartsPrefix = "record-mesh-starts:";
  const bool record_mesh_starts =
      input.model.native_scene_name.starts_with(kRecordMeshStartsPrefix);
  if (record_mesh_starts) {
    std::string line;
    for (const auto &geometry : input.model.geometries)
      if (const auto *mesh = std::get_if<core::MeshShapeDTO>(&geometry.shape))
        line += mesh->content_digest + " ";
    line += "\n";
    const std::string path(
        input.model.native_scene_name.substr(kRecordMeshStartsPrefix.size()));
    const int log = ::open(path.c_str(),
                           O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (log < 0 || ::write(log, line.data(), line.size()) !=
                       static_cast<ssize_t>(line.size()) ||
        ::close(log) != 0) {
      fail("fake worker could not record its start");
    }
  }
  const std::filesystem::path generation_counter(
      count_generations
          ? input.model.native_scene_name.substr(kCountGenerationsPrefix.size())
          : std::string{});
  if (count_generations) {
    if (input.model.geometries.size() != 1U ||
        input.model.allowed_collision_pairs.size() != 1U ||
        input.model.geometries.front().compiled_parent_frame != "base" ||
        !std::holds_alternative<core::BoxShapeDTO>(
            input.model.geometries.front().shape)) {
      fail("fake worker received the wrong retained projection");
    }
    const auto &pair = input.model.allowed_collision_pairs.front();
    const auto &geometry_name =
        input.model.geometries.front().native_geometry_name;
    if (!((pair.first == "forearm_link" && pair.second == geometry_name) ||
          (pair.first == geometry_name && pair.second == "forearm_link"))) {
      fail("fake worker received the wrong retained collision policy");
    }
    const int counter = ::open(generation_counter.c_str(),
                               O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (counter < 0) {
      fail("fake worker could not open its generation counter");
    }
    // One letter per generation, from its planner seed (0x1234 -> 'g').
    const char generation = static_cast<char>(
        'a' + input.candidate_config.rng_seed.value_or(0U) % 26U);
    const auto written = ::write(counter, &generation, 1U);
    const auto close_result = ::close(counter);
    if (written != 1 || close_result != 0) {
      fail("fake worker could not record its generation");
    }
  }
  const char *configured_marker = std::getenv("MANYFORGE_FAKE_WORKER_MARKER");
  std::filesystem::path first_generation_marker;
  if (configured_marker != nullptr && configured_marker[0] != '\0') {
    first_generation_marker = configured_marker;
  } else if (count_generations) {
    first_generation_marker = generation_counter;
  } else if (record_mesh_starts) {
    first_generation_marker =
        input.model.native_scene_name.substr(kRecordMeshStartsPrefix.size());
  } else if (crash_once) {
    first_generation_marker =
        input.model.native_scene_name.substr(kCrashOncePrefix.size());
  } else {
    first_generation_marker = input.model.native_scene_name;
  }
  send_frame(descriptor, MessageType::kReady, {},
             input.model.native_scene_name == "old-protocol"
                 ? worker_protocol::kProtocolVersion - 1U
                 : worker_protocol::kProtocolVersion);

  for (;;) {
    const auto frame = receive_frame(descriptor);
    if (frame.type == MessageType::kShutdown) {
      return 0;
    }
    if (frame.type != MessageType::kPlan) {
      fail("fake worker received an unsupported request");
    }
    if (input.model.native_scene_name == "inspect-preview-diagnostic") {
      const auto request = worker_protocol::decode_candidate_request(frame.payload);
      if (request.collision_mode != core::PlannerCollisionMode::kDiagnosticDisabled ||
          !request.diagnostic_deadline_ns ||
          (!std::holds_alternative<core::CartesianPathDTO>(request.motion) &&
           !request.diagnostic_qualified_target))
        fail("diagnostic fields lost in transit");
      const auto remaining = std::chrono::duration<double>(
          std::chrono::nanoseconds(*request.diagnostic_deadline_ns) -
          std::chrono::steady_clock::now().time_since_epoch()).count();
      if (!(remaining > 0.0 && remaining <= 2.0)) fail("diagnostic deadline restarted");
      send_frame(descriptor, MessageType::kPlanResult,
          worker_protocol::encode_trajectory_result(
              core::Result<core::TrajectoryDTO>::Err(core::MakeError(
                  "planning_failed", core::ErrorReason::validation_failed)),
              request.diagnostic_qualified_target));
      continue;
    }
    if (input.model.native_scene_name == "inspect-moving-planning-budget") {
      std::optional<std::int64_t> deadline;
      const auto request = worker_protocol::decode_candidate_request(frame.payload, &deadline);
      if (!request.moving_replacement || !deadline ||
          !request.moving_replacement->remaining_planning_budget_s)
        fail("moving planning cap or same-host deadline was lost in transit");
      const auto& moving = *request.moving_replacement;
      const auto available = std::chrono::duration<double>(
          std::chrono::nanoseconds(*deadline) -
          std::chrono::steady_clock::now().time_since_epoch()).count();
      if (!(available > 0.0 && available <= *moving.remaining_planning_budget_s) ||
          std::abs(moving.remaining_preparation_budget_s -
                   *moving.remaining_planning_budget_s - 2.0) > 1e-6)
        fail("moving planning cap was restarted or charged a different setup interval");
      send_frame(descriptor, MessageType::kPlanResult,
                 worker_protocol::encode_trajectory_result(
                     core::Result<core::TrajectoryDTO>::Ok(trajectory(request))));
      continue;
    }
    const int marker = ::open(first_generation_marker.c_str(),
                              O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (marker >= 0) {
      static_cast<void>(::close(marker));
      if (crash_once) {
        return 42;
      }
      const char *failure_gate =
          std::getenv("MANYFORGE_FAKE_WORKER_FAILURE_GATE");
      if (failure_gate != nullptr && failure_gate[0] != '\0') {
        // Test-only explicit release: exercise the real owner's asynchronous
        // planning failure without racing the initial Prepare return.
        const int gate =
            ::open(failure_gate, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (gate < 0)
          fail("fake worker could not open failure gate");
        pollfd ready{gate, POLLIN, 0};
        char release{};
        const bool released =
            ::poll(&ready, 1, 5000) == 1 && ::read(gate, &release, 1) == 1;
        static_cast<void>(::close(gate));
        if (!released)
          fail("fake worker failure gate was not released");
        send_frame(descriptor, MessageType::kPlanResult,
                   worker_protocol::encode_trajectory_result(
                       core::Result<core::TrajectoryDTO>::Err(core::MakeError(
                           "planning_failed",
                           core::ErrorReason::replacement_preparation_exception))));
        continue;
      }
      for (;;) {
        static_cast<void>(::pause());
      }
    }
    if (errno != EEXIST) {
      fail("fake worker could not create generation marker");
    }
    const auto request =
        worker_protocol::decode_candidate_request(frame.payload);
    send_frame(descriptor, MessageType::kPlanResult,
               worker_protocol::encode_trajectory_result(
                   core::Result<core::TrajectoryDTO>::Ok(trajectory(request))));
  }
}

} // namespace
} // namespace manyforge::roboplan_backend

int main(int argc, char **argv) {
  try {
    manyforge::roboplan_backend::constrain_to_parent(argc, argv);
    return manyforge::roboplan_backend::run();
  } catch (...) {
    return 2;
  }
}
