#pragma once

// The execution host's routing of engine-link requests (L1) to their
// element: engine-receiver contract §1 ("Threads and rules", "Capacities"),
// §2 and §5; industrial execution model E5 and §2.1; D2, D3, D10, O10.
//
// - The link thread reads the verified L1 request (l1.fbs `L1RequestFrame`):
//   its catalog row by the body's union value (`L1RowOf`, C6) and its element
//   (zero-copy, cheap), applies at once
//   what is a short state change, and hands the rest to the element's line
//   or to the planner pool. It never executes a line's work.
// - One line per element that has one (each I/O device, each pneumatic
//   gripper, the simulator, the Program values): one worker, send order.
//   Reads and watches of a device are at once, so they never wait behind a
//   write.
// - The planner pool: robot and servo-gripper Starts, preparations and
//   observations, pick/place planning, and the Kernel's motion Prepares after `accepted`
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
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <array>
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
#include <vector>

namespace manyforge::engine_link {
struct SelectionAnswer;
}

namespace manyforge::roboplan_backend::host_detail::engine_routing {

using engine_link::LinkErrorIn;
using engine_link::ReceivedRequest;

/// The host's elements (contract §2): the L1 catalog's element kinds
/// (generated from l1.fbs, OD-470 R2). The scene is the Manager's (L2) and
/// the model the model receiver's (L3); a request naming them here is
/// refused as a command the host does not serve.
using ElementKind = link::catalog::L1Element;
/// The router's disposition and the planning order of model §2.4 (lower
/// first), as the catalog states them per request.
using Disposition = link::catalog::Disposition;
using PoolClass = link::catalog::PoolClass;
/// One catalog row (element, command and its columns: E4, serving, lane,
/// disposition, pool class, device line, cycle scope, capacity class).
using CatalogRow = link::catalog::L1Row;

/// One element: robot and gripper by `{component_id, command_target_id}`
/// (`target_reference`), an I/O device or perception component by `component_id`, the others by
/// kind alone.
struct ElementKey {
  ElementKind kind{ElementKind::kRun};
  std::string component_id;
  std::string command_target_id;
  friend auto operator<=>(const ElementKey &, const ElementKey &) = default;
};

/// A request with its element and its catalog row (a generated constant:
/// where it goes, how it is served and counted). `request` owns the bytes;
/// `frame()` is the typed view (the body by `row->body`: `body_as_<row>()`).
struct RoutedRequest {
  ReceivedRequest request;
  ElementKey element;
  const CatalogRow *row{nullptr};
  /// An output write's: `Handlers::write_stop` at its admission.
  std::stop_token write_stop{};
  [[nodiscard]] const link::L1RequestFrame &frame() const noexcept { return *request.l1(); }
};

/// A refusal the router makes (decision 8: typed details by code): it owns
/// its text and numbers; `in()` builds the view to send, valid while this
/// lives and is not moved.
class Refusal final {
 public:
  /// `execution_command_invalid` (arm program_run): the typed problem at
  /// `path` (the command and its element member, e.g. `submit_motion.robot`).
  static Refusal Invalid(std::string path, link::ProblemKind problem);
  /// `engine_link_capacity_exceeded` {bound, element} with its reason.
  static Refusal CapacityExceeded(link::ErrorReason reason, std::int64_t bound, ElementKind element);
  /// A capacity refusal of a target row: its `key` detail is the target's
  /// identity `component_id/command_target_id`. Formatted by the caller
  /// outside the accounting lock; any other row leaves the key unset.
  void NameTarget(const ElementKey &row);
  /// `io_device_stalled` {component_id, outstanding}.
  static Refusal DeviceStalled(std::string component_id, std::int64_t outstanding);

  Refusal(Refusal &&) noexcept = default;
  Refusal &operator=(Refusal &&) noexcept = default;
  Refusal(const Refusal &) = delete;
  Refusal &operator=(const Refusal &) = delete;

  [[nodiscard]] const LinkErrorIn &in();

 private:
  Refusal() = default;

  std::string_view code_;
  std::optional<link::ErrorReason> reason_;
  link::ErrorDetails arm_{link::ErrorDetails::program_run};
  std::string text_;  // the problem's path, the stalled device's id, or the capacity row's target identity
  link::ProblemKind problem_kind_{};
  std::int64_t number_{};
  ElementKind element_{ElementKind::kRun};
  // The view, built by in().
  link::ValidationProblemIn problem_{};
  link::ErrorDetailsProgramRunIn invalid_{};
  link::ErrorDetailsSizeLimitIn capacity_{};
  link::ErrorDetailsIoSignalIn stalled_{};
  LinkErrorIn error_{};
};

/// The catalog row (by the body's union value) and the element of a verified
/// L1 request; an element member the row's kind does not take, an empty or a
/// missing one, or a body no row names, is refused `execution_command_invalid`
/// (the host's code for a command it cannot serve).
[[nodiscard]] std::variant<RoutedRequest, Refusal> ParseRoutedRequest(ReceivedRequest request);

// ---------------------------------------------------------------------------
// Capacities (contract §1, "Capacities"; D10, O10, A1)

/// O10: outstanding writes per writing node or trigger on one device.
inline constexpr std::size_t kOutstandingWritesPerWriter = 2U;
/// Per node that can address an element: two outstanding requests (O10's
/// two writes, or one request and its bookkeeping such as a release) and one
/// cancel.
inline constexpr std::size_t kOutstandingPerAddressingNode = 3U;
/// Per motion node of a robot with look-ahead on: its preparation and the
/// discard of it (OD-603: one speculative result per robot; request book-keeping
/// remains per addressed node until its replies drain).
inline constexpr std::size_t kOutstandingPerPreparedMotion = 2U;
/// Per robot with look-ahead on: the one armed blend and its disarm (A1).
inline constexpr std::size_t kOutstandingPerArmedRobot = 2U;
/// The run scope's own requests (contract §3.2: open/close, selection
/// start/release, Halt release, Program Stop, the Mock pause, the attention
/// check, Reset, cell admission acquire/release, reset position).
inline constexpr std::size_t kRunScopeRequests = 12U;
/// Requests outside a run (`program_run_id` null), per element.
inline constexpr std::size_t kOutsideRunOutstanding = kOutstandingPerAddressingNode;

/// What the captured Program does not carry yet: its `look_ahead_motions`
/// (contract §7).
struct CapacityInputs {
  std::uint32_t look_ahead_motions{};
};

/// One run's capacities. `addressed` holds the robot, gripper and I/O
/// device elements that the captured nodes name (`target_effects`,
/// `signal_references`); the kinds the capture does not attribute per node
/// (rules, values, frames, planner, simulator, perception, cell) take `any_node`, a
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

/// The bound of `element` in `capacities` for its catalog capacity class:
/// the addressed row (0 for an element no node names), the run scope's or
/// any node's. Never called for an uncounted request.
[[nodiscard]] std::size_t CapacityOf(const RunCapacities &capacities,
                                     link::catalog::CapacityClass capacity_class,
                                     const ElementKey &element);

// ---------------------------------------------------------------------------
// The router

class EngineRequestRouter;
class Reservation;
/// The answers of a reservation's requests, held until it is published;
/// defined in the source.
struct HeldAnswers;
/// The router's shared state (its tables, queues and workers); defined in
/// the source.
struct RouterState;

/// What a request holds against the tables until it ends.
struct ReplyTicket {
  std::optional<std::uint64_t> program_run_id;
  /// The capacity row; empty for a request counted nowhere (catalog
  /// capacity class `uncounted`: `open_run`).
  std::optional<ElementKey> capacity;
  link::catalog::CapacityClass capacity_class{link::catalog::CapacityClass::kUncounted};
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
  /// `frame`: the whole L1 `accepted` / `result` frame of this request,
  /// encoded by the answering thread's own encoder (OD-470 (ax)). What the
  /// element did for the request before serving it (the acknowledged Mock
  /// START of its input script, O4) is the answer table's typed
  /// `mock_simulation` member (l1_values.fbs), written by the element.
  /// A `Result` frame may carry the typed `LinkError` instead of a value (a
  /// refusal written into the answering thread's encoder,
  /// typed_values::WriteLinkError); `Refuse` is for a refusal held as a view.
  bool Accepted(std::string frame) const;
  bool Accepted(const engine_link::SelectionAnswer &selection) const;
  bool Result(std::string frame);
  /// `error`: the typed refusal's view (encoded before this returns).
  bool Refuse(const LinkErrorIn &error);

 private:
  friend class EngineRequestRouter;
  friend class Reservation;
  Reply(std::shared_ptr<RouterState> state, std::uint64_t request_id, ReplyTicket ticket)
      : state_(std::move(state)), request_id_(request_id), ticket_(std::move(ticket)) {}
  void Release();

  std::shared_ptr<RouterState> state_;
  std::uint64_t request_id_{};
  ReplyTicket ticket_;
  /// A reserved request's answers go through these; null: straight out.
  std::shared_ptr<HeldAnswers> held_;
  bool counted_{};
  bool finished_{};
};

/// Told of each result of a reservation's requests (its request id and the
/// encoded frame), after the frame was handed to the link. The thread that
/// answered, or `Reservation::Publish`'s.
using AnsweredFn = std::function<void(std::uint64_t request_id, const std::string &result_frame)>;

/// Requests, or one device write, admitted ahead of the event that sends them:
/// their capacity is taken and their lines run, so sending them cannot be
/// refused.
class Reservation final {
 public:
  struct Items;
  Reservation(std::shared_ptr<RouterState> state, std::unique_ptr<Items> items) noexcept;
  /// `Release()`.
  ~Reservation();
  Reservation(const Reservation &) = delete;
  Reservation &operator=(const Reservation &) = delete;

  /// Starts every request in the reserved order, as its arrival would: into
  /// its element's line or the pool, or handled on this thread. Their answers
  /// are held. Not under a lock, never in a callback. Repeating it, or calling
  /// it after `Release`, does nothing.
  void Commit();
  /// After `Commit`: the answers held so far go out in the order they were
  /// given, later ones at once. Not under a lock.
  void Publish();
  /// Without a `Commit`: nothing is sent and the capacity returns.
  void Release() noexcept;

 private:
  std::shared_ptr<RouterState> state_;
  std::unique_ptr<Items> items_;
};

class EngineRequestRouter final {
 public:
  /// The link's hand-offs and the stall report. Memory only; never block.
  struct Sink {
    /// An encoded `accepted` or `result` frame (EngineLinkReceiver::Send).
    std::function<bool(std::string)> frame;
    /// A refusal (EngineLinkReceiver::SendRefusal).
    std::function<bool(std::uint64_t, const LinkErrorIn &)> refusal;
    /// O10: the device counts as stalled (a component fault).
    std::function<void(const std::string &component_id)> device_stalled;
    /// The stalled device has no write outstanding any more.
    std::function<void(const std::string &component_id)> device_settled;
    /// OD-594: queued in the same L1 order as encoded acceptances.
    std::function<bool(const engine_link::SelectionAnswer &)> selection{};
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
    /// When an output write to `device` is admitted or reserved, on that
    /// thread: requested by the next Stop that covers the device, so a write
    /// still waiting on the line is not sent after it. Memory only.
    std::function<std::stop_token(const std::string &device)> write_stop{};
  };

  EngineRequestRouter(Sink sink, Handlers handlers, std::size_t pool_workers);
  /// Stops and joins every worker; queued items are dropped unanswered (the
  /// link closes with the host).
  ~EngineRequestRouter();
  EngineRequestRouter(const EngineRequestRouter &) = delete;
  EngineRequestRouter &operator=(const EngineRequestRouter &) = delete;

  /// The link thread's request handler. Never blocks.
  void Route(ReceivedRequest request);

  /// `open_run`'s handler: the run's lines and capacities from its captured
  /// Program. `close_run`'s handler: drops the run's rows; its outstanding
  /// requests release nothing afterwards, and a later request of the run is
  /// refused `engine_link_capacity_exceeded`.
  void OpenRun(std::uint64_t program_run_id, RunCapacities capacities);
  void CloseRun(std::uint64_t program_run_id);

  /// OD-541, Engine cross-link: the answer of a Stop the engine sent on its
  /// urgent link under the L1 route `request_id` it reserved there (its
  /// `accepted` and one `result` go on L1 as a routed request's). Counted in
  /// no table here: the engine sizes its run's Stop routes at run open
  /// (C17). Memory only, no lock.
  [[nodiscard]] Reply UrgentStopReply(std::uint64_t request_id, std::uint64_t program_run_id);

  /// A queued line or pool request that has not started (a cancel before it
  /// ran, E4 "not yet sent"): removed with its `Reply`, still counted until
  /// answered. Nullopt when it started, ended or is not queued.
  [[nodiscard]] std::optional<std::pair<RoutedRequest, Reply>> Withdraw(std::uint64_t request_id);

  /// Requests stop of a pool request that is running. False when none is.
  bool StopInFlight(std::uint64_t request_id);
  void CancelPreparation(const ElementKey &element, std::uint64_t request_id, std::uint64_t run);
  /// Test use only: whether a pool request is still running (its handler
  /// has not returned). Read-only, memory under the router lock.
  [[nodiscard]] bool PoolRunningForTest(std::uint64_t request_id) const;
  /// The Kernel's port onto the planner pool (OD-418 (1)): a posted item
  /// runs as a Start of its robot element, in post order with that robot's
  /// routed pool requests. `Post` is memory work under the router lock and
  /// returns false once the router is being destroyed (the item is dropped
  /// unrun). The port keeps only the router's shared state alive.
  [[nodiscard]] std::shared_ptr<core::IPlanningPool> PlanningPool() const;

  /// Admits `requests` together, to be sent by the reservation: each is
  /// counted, queued and answered as if it had arrived on the link. The
  /// refusal of one refuses all, and nothing stays counted.
  [[nodiscard]] std::variant<std::shared_ptr<Reservation>, Refusal> Reserve(
      std::vector<RoutedRequest> requests, AnsweredFn answered);
  /// The same for one device write (EnqueueDeviceWrite), sent by `Commit`.
  [[nodiscard]] std::variant<std::shared_ptr<Reservation>, Refusal> ReserveDeviceWrite(
      const std::string &device_component_id, std::optional<std::uint64_t> program_run_id,
      std::string writer, std::function<void()> write);

  /// An element's own write entering a device's line: a pneumatic gripper's
  /// valve. Counted per `writer` under O10 like a link write, no
  /// link capacity. `write` runs on the device's worker. A third outstanding
  /// write of one writer is refused `io_device_stalled` (returned) and the
  /// device counts as stalled.
  [[nodiscard]] std::optional<Refusal> EnqueueDeviceWrite(
      const std::string &device_component_id, std::optional<std::uint64_t> program_run_id,
      std::string writer, std::function<void()> write);

 private:
  static std::variant<std::shared_ptr<Reservation>, Refusal> Admit(
      const std::shared_ptr<RouterState> &state, std::unique_ptr<Reservation::Items> items);

  std::shared_ptr<RouterState> state_;
};

/// The planner pool's size: the machine's hardware threads (model §2.2,
/// "sized from the machine's compute capacity"), at least one.
[[nodiscard]] std::size_t PlannerPoolWorkers() noexcept;

}  // namespace manyforge::roboplan_backend::host_detail::engine_routing
