#pragma once

// The execution host's routing of engine-link requests (L1) to their
// element: engine-receiver contract §1 ("Threads and rules", "Capacities"),
// §2 and §5; industrial execution model E5 and §2.1; D2, D3, D10, O10.
//
// - The link thread parses `element` and `command` (cheap), applies at once
//   what is a short state change, and hands the rest to the element's line
//   or to the planner pool. It never executes a line's work.
// - One line per element that has one (each I/O device, each pneumatic
//   gripper, the simulator, the Program values): one worker, send order.
//   Reads and watches of a device are at once, so they never wait behind a
//   write.
// - The planner pool: robot and servo-gripper Starts, preparations and
//   pick/place planning, and the Kernel's motion Prepares after `accepted`
//   (`PlanningPool`, OD-418 (1)), as Starts of their robot. Send order is kept per element (one item of an
//   element at a time); across elements the next item is chosen in the
//   model's planning order (§2.4, "Window and deadline"): a motion whose
//   robot is waiting to start, then preparations, then background planning.
//   Different elements never wait for each other beyond a free worker.
// - Capacities per run and element, sized at `open_run` from the captured
//   Program; a frame beyond one is refused `engine_link_capacity_exceeded`.
//   O10: a third outstanding write of one writing node or trigger on a
//   device is refused `io_device_stalled` and the device counts as stalled.
//
// The request handlers (the element tables as code) are S1.7's; they plug in
// through `Handlers`.
//
// Rules (AGENTS.md, "Concurrency and real-time rules"): one router lock
// guards the capacity tables and every queue; under it only bounded memory
// work, never a handler, a link send, a stall callback, a thread start or
// join, or a second lock. Workers wait on condition variables of that lock
// only for work or their stop. No timer, no time limit, no disk.

#include <manyforge_core/ports/iplanning_pool.hpp>
#include <manyforge_core/types/program_contract.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace manyforge::roboplan_backend::host_detail::engine_routing {

using engine_link::CanonicalValue;
using engine_link::LinkError;
using engine_link::Request;

/// The host's elements (contract §2). The scene is the Manager's (L2) and
/// the model the model receiver's (L3); a request naming them here is
/// refused as a command the host does not serve.
enum class ElementKind : std::uint8_t {
  kRobot,
  kGripper,
  kIo,
  kRules,
  kValues,
  kFrames,
  kPlanner,
  kSimulator,
  kRun,
  kCell,
};

[[nodiscard]] std::string_view ElementKindName(ElementKind kind) noexcept;
[[nodiscard]] std::optional<ElementKind> ParseElementKind(std::string_view name) noexcept;

/// One element: robot and gripper by `{component_id, command_target_id}`
/// (`target_reference`), an I/O device by `component_id`, the others by
/// kind alone.
struct ElementKey {
  ElementKind kind{ElementKind::kRun};
  std::string component_id;
  std::string command_target_id;
  friend auto operator<=>(const ElementKey &, const ElementKey &) = default;
};

enum class Disposition : std::uint8_t {
  /// On the link thread: a short state change (Stop, cancel, arm, disarm,
  /// release, rule activation, reads from fresh state, run scope).
  kAtOnce,
  /// On the element's line, in send order.
  kLine,
  /// On the planner pool, in send order per element.
  kPool,
};

/// The planning order of model §2.4: lower first.
enum class PoolClass : std::uint8_t {
  /// A motion whose robot is waiting to start (`submit`, a reset-position
  /// move, a recovery or Reset that acts on the participant).
  kStart = 0,
  /// A preparation (`prepare`).
  kPreparation = 1,
  /// Previews and background planning (pick/place planning jobs).
  kBackground = 2,
};

struct Route {
  Disposition disposition{Disposition::kAtOnce};
  PoolClass pool_class{PoolClass::kStart};
  /// A device write, counted per writing node (O10).
  bool device_write{};
  friend bool operator==(const Route &, const Route &) = default;
};

/// Where `command` on an element of `kind` goes; nullopt when the element
/// does not serve it.
[[nodiscard]] std::optional<Route> RouteOf(ElementKind kind, std::string_view command) noexcept;

/// A request with its parsed element and route.
struct RoutedRequest {
  Request request;
  ElementKey element;
  Route route;
};

/// The element and route of `request`; a malformed element or an unserved
/// command is refused `execution_command_invalid` (the host's code for a
/// command it cannot serve).
[[nodiscard]] std::variant<RoutedRequest, LinkError> ParseRoutedRequest(Request request);

// ---------------------------------------------------------------------------
// Capacities (contract §1, "Capacities"; D10, O10, A1)

/// O10: outstanding writes per writing node or trigger on one device.
inline constexpr std::size_t kOutstandingWritesPerWriter = 2U;
/// Per node that can address an element: two outstanding requests (O10's
/// two writes, or one request and its bookkeeping such as a release) and one
/// cancel.
inline constexpr std::size_t kOutstandingPerAddressingNode = 3U;
/// Per motion node of a robot with look-ahead on: its preparation and the
/// discard of it (A1: at most N per robot and branch; never more than one
/// per motion node).
inline constexpr std::size_t kOutstandingPerPreparedMotion = 2U;
/// Per robot with look-ahead on: the one armed blend and its disarm (A1).
inline constexpr std::size_t kOutstandingPerArmedRobot = 2U;
/// The run scope's own requests (contract §3.2: open/close, selection
/// start/release, Halt release, Program Stop, the Mock pause, the attention
/// check, Reset, cell admission acquire/release, reset position).
inline constexpr std::size_t kRunScopeRequests = 12U;
/// Requests outside a run (`program_run_id` null), per element.
inline constexpr std::size_t kOutsideRunOutstanding = kOutstandingPerAddressingNode;

/// What the captured Program does not carry yet: Program v5's
/// `look_ahead_motions` and triggers (contract §7).
// TODO(S2.3): fill from the Program v5 capture.
struct CapacityInputs {
  std::uint32_t look_ahead_motions{};
};

/// One run's capacities. `addressed` holds the robot, gripper and I/O
/// device elements that the captured nodes name (`target_effects`,
/// `signal_references`); the kinds the capture does not attribute per node
/// (rules, values, frames, planner, simulator, cell) take `any_node`, a
/// bound every node of the Program can reach at once.
struct RunCapacities {
  std::map<ElementKey, std::size_t> addressed;
  std::size_t any_node{};
  std::size_t run_scope{};
  friend bool operator==(const RunCapacities &, const RunCapacities &) = default;
};

/// Sized from the captured Program's execution table: a Program whose nodes
/// are all outstanding at once (one wide Parallel) meets no bound. Target
/// effects are keyed as robot elements (a gripper's key is its own target,
/// looked up by `CapacityOf` for either kind).
[[nodiscard]] RunCapacities SizeRunCapacities(const core::ProgramExecutionTableDTO &table,
                                              CapacityInputs inputs);

/// The bound of `element` in `capacities` (0 for an element no node names).
[[nodiscard]] std::size_t CapacityOf(const RunCapacities &capacities, const ElementKey &element);

// ---------------------------------------------------------------------------
// The router

class EngineRequestRouter;
/// The router's shared state (its tables, queues and workers); defined in
/// the source.
struct RouterState;

/// What a request holds against the tables until it ends.
struct ReplyTicket {
  std::optional<std::uint64_t> program_run_id;
  /// The capacity row; empty for a request counted nowhere (`open_run`).
  std::optional<ElementKey> capacity;
  /// The device and writer of a write (O10).
  std::optional<ElementKey> device;
  std::string writer;
};

/// The answer of one routed request. `Accepted` may be sent any number of
/// times before the end; `Result` or `Refuse` ends the request once and
/// returns its capacity before the frame is queued (the engine counts a
/// request outstanding until it sees the result). Any thread; memory only.
class Reply final {
 public:
  Reply(Reply &&) noexcept = default;
  Reply &operator=(Reply &&) noexcept = default;
  Reply(const Reply &) = delete;
  Reply &operator=(const Reply &) = delete;
  ~Reply() = default;

  [[nodiscard]] std::uint64_t request_id() const noexcept { return request_id_; }
  /// False once ended, or for a Reply moved from.
  [[nodiscard]] bool answerable() const noexcept { return state_ != nullptr && !finished_; }
  bool Accepted(CanonicalValue::Object value) const;
  bool Result(CanonicalValue::Object value);
  bool Refuse(LinkError error);
  /// Members the request's first answer frame carries besides its own
  /// value (its first `Accepted`, else its `Result`, else its refusal's
  /// details): what the element did for the request before serving it,
  /// such as the acknowledged Mock START of its input script (O4).
  void AddToFirstAnswer(CanonicalValue::Object members);

 private:
  friend class EngineRequestRouter;
  Reply(std::shared_ptr<RouterState> state, std::uint64_t request_id, ReplyTicket ticket)
      : state_(std::move(state)), request_id_(request_id), ticket_(std::move(ticket)) {}
  void Release();

  std::shared_ptr<RouterState> state_;
  std::uint64_t request_id_{};
  ReplyTicket ticket_;
  bool counted_{};
  bool finished_{};
  /// AddToFirstAnswer's members until the first answer frame takes them.
  mutable CanonicalValue::Object first_answer_;
};

class EngineRequestRouter final {
 public:
  /// The link's hand-offs and the stall report. Memory only; never block.
  struct Sink {
    std::function<bool(std::uint64_t, CanonicalValue::Object)> accepted;
    std::function<bool(std::uint64_t, CanonicalValue::Object)> result;
    std::function<bool(std::uint64_t, LinkError)> refusal;
    /// O10: the device counts as stalled (a component fault).
    std::function<void(const std::string &component_id)> device_stalled;
    /// The stalled device has no write outstanding any more.
    std::function<void(const std::string &component_id)> device_settled;
  };

  /// The element tables (S1.7). Each gets the request and its `Reply`.
  struct Handlers {
    /// On the link thread. A bounded memory or Kernel state change; never
    /// blocks, never takes the composition lock other than by try_lock.
    std::function<void(RoutedRequest, Reply)> at_once;
    /// On the element's line worker. Runs the request to its end (the
    /// element's next request waits for it; other elements never do).
    /// `stop` is requested when the router is destroyed (a wait of the
    /// request, such as a pneumatic gripper's input wait, ends on it).
    std::function<void(RoutedRequest, Reply, std::stop_token stop)> line;
    /// On a pool worker. Returns when the element may take its next pool
    /// request (a Start: once admitted; the Kernel posts its planning as
    /// the element's next item through `PlanningPool`, OD-418 (1), and its
    /// result comes later through the kept `Reply`). `stop` is requested by
    /// `StopInFlight`.
    std::function<void(RoutedRequest, Reply, std::stop_token stop)> pool;
  };

  EngineRequestRouter(Sink sink, Handlers handlers, std::size_t pool_workers);
  /// Stops and joins every worker; queued items are dropped unanswered (the
  /// link closes with the host).
  ~EngineRequestRouter();
  EngineRequestRouter(const EngineRequestRouter &) = delete;
  EngineRequestRouter &operator=(const EngineRequestRouter &) = delete;

  /// The link thread's request handler. Never blocks.
  void Route(Request request);

  /// `open_run`'s handler: the run's lines and capacities from its captured
  /// Program. `close_run`'s handler: drops the run's rows; its outstanding
  /// requests release nothing afterwards, and a later request of the run is
  /// refused `engine_link_capacity_exceeded`.
  void OpenRun(std::uint64_t program_run_id, RunCapacities capacities);
  void CloseRun(std::uint64_t program_run_id);

  /// A queued line or pool request that has not started (a cancel before it
  /// ran, E4 "not yet sent"): removed with its `Reply`, still counted until
  /// answered. Nullopt when it started, ended or is not queued.
  [[nodiscard]] std::optional<std::pair<RoutedRequest, Reply>> Withdraw(std::uint64_t request_id);

  /// Requests stop of a pool request that is running. False when none is.
  bool StopInFlight(std::uint64_t request_id);
  /// Test use only: whether a pool request is still running (its handler
  /// has not returned). Read-only, memory under the router lock.
  [[nodiscard]] bool PoolRunningForTest(std::uint64_t request_id) const;
  /// The Kernel's port onto the planner pool (OD-418 (1)): a posted item
  /// runs as a Start of its robot element, in post order with that robot's
  /// routed pool requests. `Post` is memory work under the router lock and
  /// returns false once the router is being destroyed (the item is dropped
  /// unrun). The port keeps only the router's shared state alive.
  [[nodiscard]] std::shared_ptr<core::IPlanningPool> PlanningPool() const;

  /// An element's own write entering a device's line: a pneumatic gripper's
  /// valve, a trigger at its fire time, an armed effect at a commit
  /// (S1.7, S4.3). Counted per `writer` under O10 like a link write, no
  /// link capacity. `write` runs on the device's worker. A third outstanding
  /// write of one writer is refused `io_device_stalled` (returned) and the
  /// device counts as stalled.
  [[nodiscard]] std::optional<LinkError> EnqueueDeviceWrite(
      const std::string &device_component_id, std::optional<std::uint64_t> program_run_id,
      std::string writer, std::function<void()> write);

 private:
  std::shared_ptr<RouterState> state_;
};

/// The planner pool's size: the machine's hardware threads (model §2.2,
/// "sized from the machine's compute capacity"), at least one.
[[nodiscard]] std::size_t PlannerPoolWorkers() noexcept;

}  // namespace manyforge::roboplan_backend::host_detail::engine_routing
