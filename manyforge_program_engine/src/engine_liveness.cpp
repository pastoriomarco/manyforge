#include "manyforge_program_engine/engine_liveness.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <set>
#include <stdexcept>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;

constexpr std::uint64_t kMaximumSequence = 9'007'199'254'740'991ULL;
constexpr std::size_t kMaximumPacketBytes = 16U * 1024U;
constexpr std::size_t kMaximumFaultMessageBytes = 1024U;

[[nodiscard]] CanonicalValue Str(const std::string_view text) {
  return CanonicalValue(std::string(text));
}
[[nodiscard]] CanonicalValue Count(const std::uint64_t value) {
  return CanonicalValue(static_cast<double>(std::min(value, kMaximumSequence)));
}

[[noreturn]] void Reject(const std::string &why) { throw std::invalid_argument(why); }

[[nodiscard]] const CanonicalValue &Member(const CanonicalValue &object,
                                           const std::string_view name) {
  const CanonicalValue *member = object.find_object_member(name);
  if (member == nullptr)
    Reject("packet has a non-closed shape");
  return *member;
}

void Exact(const CanonicalValue &value, const std::set<std::string_view> &names) {
  if (!value.is_object() || value.as_object().size() != names.size())
    Reject("packet has a non-closed shape");
  for (const auto &[name, member] : value.as_object()) {
    static_cast<void>(member);
    if (!names.contains(name))
      Reject("packet has a non-closed shape");
  }
}

[[nodiscard]] std::optional<std::uint64_t> SafeInteger(const CanonicalValue &value) {
  if (!value.is_number())
    return std::nullopt;
  const double number = value.as_number();
  if (number < 1.0 || number > static_cast<double>(kMaximumSequence) ||
      std::floor(number) != number)
    return std::nullopt;
  return static_cast<std::uint64_t>(number);
}

[[nodiscard]] bool Sha256Text(const CanonicalValue &value) {
  return value.is_string() && content_identity::is_sha256_digest(value.as_string());
}

/// At most `bytes` bytes of NFC text, cut on a character boundary; the
/// fallback when the text is not NFC UTF-8.
[[nodiscard]] std::string FaultMessage(std::string text) {
  if (text.empty() || !content_identity::is_utf8_nfc(text))
    return "the Program engine failed with an internal error";
  if (text.size() > kMaximumFaultMessageBytes) {
    std::size_t cut = kMaximumFaultMessageBytes;
    while (cut > 0U && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U)
      --cut;
    text.resize(cut);
    if (!content_identity::is_utf8_nfc(text))
      return "the Program engine failed with an internal error";
  }
  return text;
}

}  // namespace

// ---------------------------------------------------------------------------
// The loop driver.
// ---------------------------------------------------------------------------

void DriveLoop(EventLoop &loop, LoopWaiter &waiter, LoopProgress &progress,
               const std::atomic<bool> &stop,
               const std::function<void(std::string)> &on_internal_error) {
  bool faulted = false;
  while (!stop.load(std::memory_order_acquire)) {
    if (faulted) {
      // The engine's state is not trusted after an internal error: no more
      // turns, until the application ends.
      waiter.Wait(std::nullopt);
      continue;
    }
    progress.signalled.store(false, std::memory_order_release);
    progress.in_turn.store(true, std::memory_order_release);
    bool ticked = false;
    std::optional<std::string> failure;
    try {
      ticked = loop.Turn();
    } catch (const std::exception &error) {
      failure = error.what();
    } catch (...) {
      failure = "the Program engine's event loop failed with an unknown error";
    }
    progress.in_turn.store(false, std::memory_order_release);
    const std::uint64_t turns = progress.turns.load(std::memory_order_relaxed);
    if (turns < kMaximumSequence)
      progress.turns.store(turns + 1U, std::memory_order_release);
    if (failure.has_value()) {
      faulted = true;
      on_internal_error(std::move(*failure));
      continue;
    }
    if (ticked)
      continue;
    if (stop.load(std::memory_order_acquire))
      break;
    waiter.Wait(loop.NextDeadline());
  }
}

// ---------------------------------------------------------------------------
// EngineLiveness
// ---------------------------------------------------------------------------

EngineLiveness::EngineLiveness(LivenessIdentity identity, const SurfaceState &state,
                               const LoopProgress &progress, LogSink &log,
                               const bool manager_presence)
    : identity_(std::move(identity)), state_(state), progress_(progress), log_(log),
      manager_presence_(manager_presence) {}

std::optional<std::string> EngineLiveness::Handle(const std::string_view packet) {
  try {
    if (packet.empty() || packet.size() > kMaximumPacketBytes)
      Reject("empty or oversized liveness packet");
    content_identity::CanonicalJsonParseLimits limits;
    limits.maximum_bytes = kMaximumPacketBytes;
    CanonicalValue request;
    try {
      // Canonical JSON only: any other spelling of the same value is refused.
      request = content_identity::parse_canonical_json(packet, limits);
    } catch (const std::exception &) {
      Reject("packet is not canonical JSON");
    }
    if (!request.is_object())
      Reject("packet is not a JSON object");
    std::string reply = content_identity::canonical_json(Respond(request));
    last_rejection_.clear();
    return reply;
  } catch (const std::exception &error) {
    // Strict rejection is response-free; one line per distinct refusal in a
    // row (liveness.py `_last_rejection`).
    const std::string rejection = error.what();
    if (rejection != last_rejection_) {
      log_.Warning({}, "Program engine rejected Manager liveness: " + rejection);
      last_rejection_ = rejection;
    }
    return std::nullopt;
  }
}

CanonicalValue EngineLiveness::Respond(const CanonicalValue &request) {
  const CanonicalValue &version = Member(request, "api_version");
  if (!version.is_string() || version.as_string() != kLivenessApiVersion)
    Reject("unsupported liveness API");
  const CanonicalValue &kind = Member(request, "kind");
  if (kind.is_string() && kind.as_string() == "probe") {
    Exact(request, {"api_version", "cell_id", "kind"});
    return CanonicalValue(Object{
        {"api_version", Str(kLivenessApiVersion)},
        {"cell_id", Str(identity_.cell_id)},
        {"kind", Str("probe_ack")},
        {"program_cycle_status", ProjectCycle()},
        {"receiver_runtime_epoch", Str(identity_.runtime_epoch)},
        {"receiver_runtime_unit_id", Str(identity_.runtime_unit_id)},
        {"runtime_policy_id", Str(kLivenessPolicyId)},
        {"runtime_policy_revision", Str(kLivenessPolicyRevision)},
        {"engine_progress", Progress()},
    });
  }
  if (!kind.is_string() || kind.as_string() != "heartbeat")
    Reject("unsupported liveness packet kind");
  Exact(request, {"active_bundle_id", "api_version", "cell_id", "heartbeat_sequence", "kind",
                  "manager_runtime_unit_id", "receiver_runtime_epoch",
                  "receiver_runtime_unit_id", "reconciliation_digest",
                  "required_runtime_set_digest", "runtime_policy_id",
                  "runtime_policy_revision"});
  for (const std::string_view key :
       {"active_bundle_id", "manager_runtime_unit_id", "required_runtime_set_digest"}) {
    const CanonicalValue &value = Member(request, key);
    if (!value.is_string() || value.as_string().empty())
      Reject("invalid " + std::string(key));
  }
  if (!SafeInteger(Member(request, "heartbeat_sequence")).has_value())
    Reject("foreign heartbeat identity");
  const CanonicalValue &reconciliation = Member(request, "reconciliation_digest");
  if (!reconciliation.is_null() && !Sha256Text(reconciliation))
    Reject("invalid reconciliation digest");
  // The cycle is projected before the state moves: a packet refused for it
  // changes nothing.
  CanonicalValue cycle = ProjectCycle();
  Object status;
  {
    // Memory only; heartbeats are served one at a time on the server's
    // thread.
    const std::lock_guard lock(mutex_);
    if (receiver_status_sequence_ >= kMaximumSequence)
      Reject("receiver status sequence is exhausted");
    ++receiver_status_sequence_;
    // Receipt proves the Manager's presence, not its readiness: only a
    // reconciled heartbeat makes it current; nothing ever expires it.
    if (!reconciliation.is_null())
      current_ = true;
    status = StatusLocked();
  }
  status.emplace_back("api_version", Str(kLivenessApiVersion));
  status.emplace_back("kind", Str("heartbeat_ack"));
  status.emplace_back("program_cycle_status", std::move(cycle));
  status.emplace_back("engine_progress", Progress());
  return CanonicalValue(std::move(status));
}

CanonicalValue EngineLiveness::Progress() const {
  return CanonicalValue(Object{
      {"counter", Count(progress_.turns.load(std::memory_order_acquire))},
      {"work_pending", CanonicalValue(progress_.work_pending())},
  });
}

CanonicalValue EngineLiveness::ProjectCycle() const {
  // The cycle owner's KernelCycleStatus, published with the frame in one
  // value (CycleFrame): the six members, `accepted_reset` among them.
  const auto frame = state_.frame();
  if (frame == nullptr)
    Reject("the Program engine has published no cycle");
  const Object &cycle = frame->kernel_cycle_status;
  const auto find = [&cycle](const std::string_view name) -> const CanonicalValue * {
    for (const auto &[key, value] : cycle)
      if (key == name)
        return &value;
    return nullptr;
  };
  const CanonicalValue *generation = find("cycle_generation");
  const CanonicalValue *state = find("state");
  const CanonicalValue *run = find("program_run_id");
  static const std::set<std::string_view> kStates{
      "idle_after_reset", "starting", "running", "resetting", "terminal_awaiting_reset"};
  if (generation == nullptr || !SafeInteger(*generation).has_value() || state == nullptr ||
      !state->is_string() || !kStates.contains(state->as_string()) || run == nullptr ||
      (!run->is_null() && !SafeInteger(*run).has_value()))
    Reject("malformed Program-cycle identity");
  const std::string &name = state->as_string();
  if (name == "idle_after_reset" && !run->is_null())
    Reject("malformed idle Program cycle");
  if ((name == "running" || name == "terminal_awaiting_reset") && run->is_null())
    Reject("malformed Program-cycle run identity");
  // The claim, terminal evidence and accepted Reset, checked as the
  // runner's projection checked them (liveness.py `_project_cycle_status`).
  const auto member = [&find](const std::string_view member_name) {
    const CanonicalValue *value = find(member_name);
    return value != nullptr ? *value : CanonicalValue();
  };
  CanonicalValue claim = member("cycle_claim_generation");
  if (!claim.is_null() && !SafeInteger(claim).has_value())
    Reject("malformed Program-cycle claim");
  if (!claim.is_null() && run->is_null())
    Reject("malformed Program-cycle run identity");
  CanonicalValue terminal = member("terminal_or_settlement_reference");
  if (!terminal.is_null() && !Sha256Text(terminal))
    Reject("malformed Program-cycle reference");
  if (name == "terminal_awaiting_reset" && terminal.is_null())
    Reject("terminal Program cycle lacks evidence");
  CanonicalValue accepted_reset = member("accepted_reset");
  if (!accepted_reset.is_null() && (!accepted_reset.is_object() || name != "resetting"))
    Reject("accepted Reset context has no current Reset");
  return CanonicalValue(Object{
      {"cycle_generation", *generation},
      {"state", *state},
      {"program_run_id", *run},
      {"cycle_claim_generation", std::move(claim)},
      {"terminal_or_settlement_reference", std::move(terminal)},
      {"accepted_reset", std::move(accepted_reset)},
  });
}

Object EngineLiveness::StatusLocked() const {
  return Object{
      {"schema_version", Str(kLivenessStatusSchema)},
      {"receiver_status_sequence", Count(receiver_status_sequence_)},
      {"state", Str(current_ ? "current" : "unreconciled")},
      {"command_fenced", CanonicalValue(!current_ || fault_.has_value())},
      {"fault_reference", fault_.has_value() ? Str(fault_reference_) : CanonicalValue()},
      {"runner_fault", fault_.has_value() ? *fault_ : CanonicalValue()},
  };
}

Object EngineLiveness::Status() const {
  const std::lock_guard lock(mutex_);
  return StatusLocked();
}

std::optional<TypedError> EngineLiveness::Refusal() const {
  const std::lock_guard lock(mutex_);
  TypedError error;
  error.producer = std::string(kEngineProducer);
  if (fault_.has_value()) {
    const std::string code = fault_->find_object_member("code")->as_string();
    error.code = code;
    error.message = "the Program engine is fenced by its fault: " + code;
    return error;
  }
  if (manager_presence_ && !current_) {
    error.code = std::string(codes::kProgramRunnerManagerLivenessUnavailable);
    error.message = "the Program engine awaits the Manager's reconciliation";
    return error;
  }
  return std::nullopt;
}

void EngineLiveness::Bump() {
  if (receiver_status_sequence_ < kMaximumSequence)
    ++receiver_status_sequence_;
}

void EngineLiveness::LatchInternalError(std::string message) {
  CanonicalValue fault(Object{
      {"code", Str(kEngineInternalErrorCode)},
      {"message", Str(FaultMessage(std::move(message)))},
      {"details", CanonicalValue(Object{})},
  });
  std::string reference =
      content_identity::sha256_digest(content_identity::canonical_json(fault));
  const std::lock_guard lock(mutex_);
  if (fault_.has_value() &&
      fault_->find_object_member("code")->as_string() == kEngineInternalErrorCode)
    return;  // Latched once; never cleared.
  fault_ = std::move(fault);
  fault_reference_ = std::move(reference);
  Bump();
}

std::optional<std::string> EngineLiveness::LatchPublicationFault(std::string message) {
  CanonicalValue fault(Object{
      {"code", Str(kPublicationFaultCode)},
      {"message", Str(FaultMessage(std::move(message)))},
      {"details", CanonicalValue(Object{})},
  });
  std::string reference =
      content_identity::sha256_digest(content_identity::canonical_json(fault));
  const std::lock_guard lock(mutex_);
  if (fault_.has_value())
    return std::nullopt;
  fault_ = std::move(fault);
  fault_reference_ = reference;
  Bump();
  return reference;
}

bool EngineLiveness::ClearPublicationFault(const std::string_view reference) {
  const std::lock_guard lock(mutex_);
  if (!fault_.has_value() ||
      fault_->find_object_member("code")->as_string() != kPublicationFaultCode ||
      fault_reference_ != reference)
    return false;
  fault_.reset();
  fault_reference_.clear();
  Bump();
  return true;
}

}  // namespace manyforge::program_engine
