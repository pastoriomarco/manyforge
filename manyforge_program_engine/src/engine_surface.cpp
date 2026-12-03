#include "manyforge_program_engine/engine_surface.hpp"

#include "manyforge_program_engine/json_text.hpp"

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

/// The runner's request bound (program_link.hpp
/// kMaximumProgramCommandRequestBytes; the core refuses a longer one first).
constexpr std::size_t kMaximumRequestBytes = 1024U * 1024U;
constexpr double kMaximumSafeInteger = 9007199254740991.0;
/// The text of the engine's answer to a malformed request; the decode
/// reason follows it.
constexpr std::string_view kMalformedMessage = "the Program engine refused a malformed request";
constexpr std::string_view kPathMismatch = "Program-run path and body must match";
/// runtime.py `preview_node_correction`.
constexpr std::string_view kPreviewPathMismatch = "Program-run identity in path and body must match";
constexpr std::string_view kHaltPathMismatch =
    "Program-run identity in path and body must match";

[[nodiscard]] CanonicalValue Str(const std::string_view text) {
  return CanonicalValue(std::string(text));
}
[[nodiscard]] CanonicalValue Count(const std::uint64_t value) {
  return CanonicalValue(static_cast<double>(std::min<std::uint64_t>(
      value, static_cast<std::uint64_t>(kMaximumSafeInteger))));
}
[[nodiscard]] const CanonicalValue *Find(const CanonicalValue &value,
                                         const std::string_view name) {
  return value.is_object() ? value.find_object_member(name) : nullptr;
}
[[nodiscard]] std::optional<std::uint64_t> SafeInteger(const CanonicalValue *value) {
  if (value == nullptr || !value->is_number())
    return std::nullopt;
  const double number = value->as_number();
  if (number < 1.0 || number > kMaximumSafeInteger || std::floor(number) != number)
    return std::nullopt;
  return static_cast<std::uint64_t>(number);
}
[[nodiscard]] TypedError Error(const std::string_view code, std::string message,
                               Object details = {}) {
  TypedError error;
  error.code = std::string(code);
  error.message = std::move(message);
  error.details = std::move(details);
  error.producer = std::string(kEngineProducer);
  return error;
}
[[nodiscard]] TypedError Malformed(const std::string_view reason) {
  std::string message(kMalformedMessage);
  message.append(": ").append(reason);
  return Error(codes::kProgramEngineRequestInvalid, std::move(message));
}

/// One command: how it is answered, and how its request decodes.
struct Route {
  enum class Kind { kRead, kCommand };
  Kind kind;
  /// `{program_run_id, body}`; else the request is the body itself.
  bool scoped{false};
  /// The body names its run too; another one is refused with this text.
  std::string_view mismatch{};
  /// A command needs its request key (1.15.1).
  bool keyed{true};
};

[[nodiscard]] const std::map<std::string_view, Route> &Routes() {
  using K = Route::Kind;
  static const std::map<std::string_view, Route> routes{
      {"health", {K::kRead}},
      {"diagnostic_health", {K::kRead}},
      {"runs", {K::kRead}},
      {"read_run", {K::kRead}},
      {"cycle_status", {K::kRead}},
      // A read the loop answers: the selection's artifacts are read on L2
      // by the identities the Manager names (S1.10b).
      {"node_availability", {K::kCommand, false, {}, false}},
      // RP-11: a read the loop answers from the run's memory (and the
      // host's identity), never a row.
      {"preview_node_correction", {K::kCommand, true, kPreviewPathMismatch}},
      // From the last published frame (S2.7).
      {"read_runtime_controls", {K::kRead}},
      {"read_runtime_blackboard", {K::kRead}},
      {"read_persistent_values", {K::kRead}},
      // Headless observed a committed Apply (app.py "lane", no key).
      {"reconcile_persistent_values", {K::kCommand, false, {}, false}},
      // Commands, answered by the loop's cycle owner at acceptance.
      {"start_run", {K::kCommand}},
      // The scene preparation (app.py "lane": answered after its work, with
      // no command key of its own); the cycle owner runs it.
      {"prepare_applied_scene", {K::kCommand, false, {}, false}},
      {"reset_cycle", {K::kCommand}},
      {"apply_recovery_action", {K::kCommand}},
      {"set_persistent_value", {K::kCommand}},
      {"reset_persistent_value", {K::kCommand}},
      {"clear_persistent_values", {K::kCommand}},
      {"resume_motion", {K::kCommand, true, kPathMismatch}},
      {"start_motion", {K::kCommand, true, kPathMismatch}},
      {"prepare_manual_handover", {K::kCommand, true, kPathMismatch}},
      {"resume_halt", {K::kCommand, true, kHaltPathMismatch}},
      {"write_runtime_blackboard", {K::kCommand, true, kPathMismatch}},
      {"stage_manual_result", {K::kCommand, true, kPathMismatch}},
  };
  return routes;
}

[[nodiscard]] bool Exactly(const CanonicalValue &value,
                           const std::set<std::string_view> &names) {
  if (!value.is_object() || value.as_object().size() != names.size())
    return false;
  return std::all_of(value.as_object().begin(), value.as_object().end(),
                     [&names](const auto &member) { return names.contains(member.first); });
}

[[nodiscard]] bool Terminal(const CanonicalValue &run) {
  const CanonicalValue *state = Find(run, "state");
  return state != nullptr && state->is_string() &&
         (state->as_string() == "stopped" || state->as_string() == "succeeded" ||
          state->as_string() == "failed");
}

[[nodiscard]] CanonicalValue Delivery(const DeliveryHealth &health,
                                      const std::string_view schema) {
  return CanonicalValue(Object{
      {"schema_version", Str(schema)},
      {"delivery_failed", CanonicalValue(health.delivery_failed)},
      {"lost_count", Str(std::to_string(health.lost_count))},
      {"enqueued_count", Count(health.enqueued_count)},
      {"sent_count", Str(std::to_string(health.sent_count))},
      {"capacity", Count(health.capacity)},
      {"closed", CanonicalValue(health.closed)},
  });
}

/// program_cycle.py `program_cycle_event_class`, its parts: the control
/// key, each group's operator-facing fields, the questions' offers.
[[nodiscard]] std::vector<CanonicalValue> ControlKey(const CanonicalValue &cycle) {
  std::vector<CanonicalValue> key;
  for (const char *name : {"cycle_generation", "execution_control_revision"}) {
    const CanonicalValue *value = Find(cycle, name);
    key.push_back(value != nullptr ? *value : CanonicalValue());
  }
  return key;
}

[[nodiscard]] const CanonicalValue *Controls(const CanonicalValue &cycle) {
  const CanonicalValue *controls = Find(cycle, "runtime_controls");
  return controls != nullptr && controls->is_object() ? controls : nullptr;
}

[[nodiscard]] std::vector<std::vector<CanonicalValue>> GroupFacts(const CanonicalValue &cycle) {
  std::vector<std::vector<CanonicalValue>> rows;
  const CanonicalValue *controls = Controls(cycle);
  const CanonicalValue *selections = controls != nullptr ? Find(*controls, "execution_selections") : nullptr;
  const CanonicalValue *groups = selections != nullptr ? Find(*selections, "groups") : nullptr;
  if (groups == nullptr || !groups->is_array())
    return rows;
  for (const auto &group : groups->as_array()) {
    std::vector<CanonicalValue> row;
    for (const char *name :
         {"group_id", "ordinary_held_node_count", "state", "stop_allowed", "start_allowed",
          "start_unavailable_reason", "resume_allowed", "resume_unavailable_reason", "runtime_scale_selector",
          "runtime_scale_unavailable_reason", "stopped_by_node_instance_id"}) {
      const CanonicalValue *value = Find(group, name);
      row.push_back(value != nullptr ? *value : CanonicalValue());
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

[[nodiscard]] std::vector<std::pair<CanonicalValue, CanonicalValue>> QuestionFacts(const CanonicalValue &cycle) {
  std::vector<std::pair<CanonicalValue, CanonicalValue>> rows;
  const CanonicalValue *controls = Controls(cycle);
  const CanonicalValue *questions = controls != nullptr ? Find(*controls, "operator_questions") : nullptr;
  if (questions == nullptr || !questions->is_array())
    return rows;
  for (const auto &question : questions->as_array()) {
    if (!question.is_object())
      continue;
    const CanonicalValue *id = Find(question, "offer_id");
    const CanonicalValue *revision = Find(question, "offer_revision");
    rows.emplace_back(id != nullptr ? *id : CanonicalValue(), revision != nullptr ? *revision : CanonicalValue());
  }
  return rows;
}

}  // namespace

// ---------------------------------------------------------------------------
// SurfaceState
// ---------------------------------------------------------------------------

SurfaceState::SurfaceState(const std::size_t retained_runs) : retained_runs_(retained_runs) {
  if (retained_runs < 1U || retained_runs > kMaximumRetainedRunStatuses)
    throw std::invalid_argument("the retained run statuses are 1 to 4096");
}

void SurfaceState::SetFrame(Frame frame) {
  // The flat frame names its run (`program_run_id`) beside `run`, which the
  // DTO pairs with it (ProgramCycleFrameDTO `exact_projection_pairing`).
  std::optional<RunId> run;
  if (frame != nullptr)
    if (const CanonicalValue *status = Find(frame->program_cycle, "run");
        status != nullptr && status->is_object())
      if (const auto id = SafeInteger(Find(frame->program_cycle, "program_run_id")))
        run = *id;
  const std::lock_guard lock(mutex_);
  if (run.has_value()) {
    runs_[*run] = frame;
    while (runs_.size() > retained_runs_)
      runs_.erase(runs_.begin());  // The oldest run number goes first.
  }
  frame_ = std::move(frame);
}

SurfaceState::Frame SurfaceState::frame() const {
  const std::lock_guard lock(mutex_);
  return frame_;
}

std::optional<CanonicalValue> SurfaceState::RunStatus(const RunId run) const {
  Frame frame;
  {
    const std::lock_guard lock(mutex_);
    const auto found = runs_.find(run);
    if (found == runs_.end())
      return std::nullopt;
    frame = found->second;
  }
  const CanonicalValue *status = Find(frame->program_cycle, "run");
  if (status == nullptr)
    return std::nullopt;
  return *status;
}

void SurfaceState::PublishValues(Object values) {
  auto published = std::make_shared<const CanonicalValue>(CanonicalValue(std::move(values)));
  const std::lock_guard lock(mutex_);
  values_ = std::move(published);
}

std::shared_ptr<const CanonicalValue> SurfaceState::values() const {
  const std::lock_guard lock(mutex_);
  return values_;
}

std::vector<CanonicalValue> SurfaceState::Runs() const {
  std::vector<Frame> frames;
  {
    const std::lock_guard lock(mutex_);
    for (const auto &[id, frame] : runs_)
      frames.push_back(frame);
  }
  std::vector<CanonicalValue> runs;
  for (const auto &frame : frames)
    if (const CanonicalValue *status = Find(frame->program_cycle, "run"))
      runs.push_back(*status);
  return runs;
}

// ---------------------------------------------------------------------------
// P2
// ---------------------------------------------------------------------------

bool IsCriticalChange(const CanonicalValue *previous, const CanonicalValue &next) {
  // program_cycle.py `program_cycle_event_class` (the runner's, app.py
  // 464-487), on the flat frame: critical when the cycle's control key
  // moved, or a group's operator-facing fields or the questions' offers
  // changed; anything else is node progress.
  return previous == nullptr || ControlKey(*previous) != ControlKey(next) ||
         GroupFacts(*previous) != GroupFacts(next) || QuestionFacts(*previous) != QuestionFacts(next);
}

StatusPublication::StatusPublication(StatusOutlet &outlet, SurfaceState &state,
                                     const std::size_t capacity)
    : outlet_(outlet), state_(state) {
  if (capacity < 1U)
    throw std::invalid_argument("the status FIFO holds at least one frame");
  frames_.resize(capacity);
}

StatusPublication::~StatusPublication() { Close(); }

void StatusPublication::Update(Frame frame) {
  // OD-467 (f): P1's reads see the frame from here, on the loop and in its
  // order, before any reply the loop sends after it.
  state_.SetFrame(std::move(frame));
}

void StatusPublication::Send(Frame frame) {
  {
    const std::lock_guard lock(mutex_);
    if (count_ == frames_.size())
      throw std::runtime_error("the Program status FIFO is full (the P2 writer fell " +
                               std::to_string(frames_.size()) + " frames behind)");
    frames_[(head_ + count_) % frames_.size()] = std::move(frame);
    ++count_;
  }
  ready_.notify_one();
}

void StatusPublication::Start() {
  writer_ = std::jthread([this](const std::stop_token stop) { Write(stop); });
}

void StatusPublication::Close() {
  if (writer_.joinable()) {
    writer_.request_stop();
    ready_.notify_all();
    writer_.join();
  }
}

bool StatusPublication::WritePending() {
  Frame frame;
  {
    const std::lock_guard lock(mutex_);
    if (count_ == 0U)
      return false;
    frame = std::exchange(frames_[head_], nullptr);
    head_ = (head_ + 1U) % frames_.size();
    --count_;
  }
  // Each frame the loop sent, in order (OD-467 (f): a transition is never
  // replaced by a later frame); one whose content did not move is not sent.
  if (previous_ != nullptr && previous_->program_cycle == frame->program_cycle)
    return true;
  std::string text;
  try {
    text = content_identity::canonical_json(frame->program_cycle);
  } catch (const std::exception &) {
    return true;  // Not encodable: not published; the next change is.
  }
  const bool critical = IsCriticalChange(
      previous_ != nullptr ? &previous_->program_cycle : nullptr, frame->program_cycle);
  outlet_.Publish(std::move(text), critical);
  previous_ = std::move(frame);
  return true;
}

void StatusPublication::Write(const std::stop_token stop) {
  while (!stop.stop_requested()) {
    {
      std::unique_lock lock(mutex_);
      if (!ready_.wait(lock, stop, [this] { return count_ != 0U; }))
        return;
    }
    static_cast<void>(WritePending());
  }
}

// ---------------------------------------------------------------------------
// P1
// ---------------------------------------------------------------------------

ProgramCommandIntake::ProgramCommandIntake(CommandTransport &transport, Poster post,
                                           const SurfaceState &state,
                                           const CommandFence &fence, SurfaceFacts facts)
    : transport_(transport), post_(std::move(post)), state_(state), fence_(fence),
      facts_(std::move(facts)) {}

ProgramCommandIntake::~ProgramCommandIntake() { Close(); }

void ProgramCommandIntake::Start() {
  replier_ = std::jthread([this](const std::stop_token stop) { Replier(stop); });
  intake_ = std::jthread([this](const std::stop_token stop) { Intake(stop); });
}

void ProgramCommandIntake::Close() {
  if (intake_.joinable()) {
    intake_.request_stop();
    intake_.join();
  }
  if (replier_.joinable()) {
    replier_.request_stop();
    ready_.notify_all();
    replier_.join();
  }
}

void ProgramCommandIntake::Accepted(const std::uint64_t reply_id, Object row) {
  QueueValue(reply_id, CanonicalValue(Object{
                           {"schema_version", Str(kProgramCommandReplySchema)},
                           {"command", CanonicalValue(std::move(row))},
                       }));
}

void ProgramCommandIntake::Refused(const std::uint64_t reply_id, TypedError refusal) {
  QueueError(reply_id, refusal);
}

void ProgramCommandIntake::Answered(const std::uint64_t reply_id, CanonicalValue value) {
  QueueValue(reply_id, std::move(value));
}

void ProgramCommandIntake::Queue(const std::uint64_t token, CanonicalValue envelope) {
  {
    const std::lock_guard lock(mutex_);
    replies_.push_back(Reply{token, std::move(envelope)});
  }
  ready_.notify_one();
}

void ProgramCommandIntake::QueueValue(const std::uint64_t token, CanonicalValue value) {
  Queue(token, CanonicalValue(Object{
                   {"api_version", Str(kProgramCommandReplyApiVersion)},
                   {"ok", CanonicalValue(true)},
                   {"value", std::move(value)},
               }));
}

void ProgramCommandIntake::QueueError(const std::uint64_t token, const TypedError &error) {
  Queue(token, CanonicalValue(Object{
                   {"api_version", Str(kProgramCommandReplyApiVersion)},
                   {"ok", CanonicalValue(false)},
                   {"error", CanonicalValue(Object{
                                 {"code", Str(error.code)},
                                 {"details", CanonicalValue(error.details)},
                                 {"message", Str(error.message)},
                                 {"producer", Str(error.producer.empty()
                                                      ? kEngineProducer
                                                      : std::string_view(error.producer))},
                             })},
               }));
}

CanonicalValue ProgramCommandIntake::Health() const {
  // runtime.py `health()` without the model transport, its snapshot source
  // and the simulation port, which are no longer the engine's (O13: the
  // model receiver and the host's simulator element): v3.
  return CanonicalValue(Object{
      {"schema_version", Str(kProgramRunnerHealthSchema)},
      {"owner_id", Str(kEngineOwnerId)},
      {"application_start_id", Str(facts_.application_start_id)},
      {"started", CanonicalValue(true)},
      {"closed", CanonicalValue(false)},
  });
}

CanonicalValue ProgramCommandIntake::DiagnosticHealth() const {
  const DeliveryHealth records = facts_.record_health ? facts_.record_health() : DeliveryHealth{};
  const DeliveryHealth attempts =
      facts_.attempt_health ? facts_.attempt_health() : DeliveryHealth{};
  // v3 (OD-455): the standalone records' delivery's members, and the
  // node-attempt delivery's beside them.
  Object out = Delivery(records, kProgramDiagnosticHealthSchema).as_object();
  out.emplace_back("node_attempts", Delivery(attempts, kProgramNodeAttemptHealthSchema));
  return CanonicalValue(std::move(out));
}

void ProgramCommandIntake::Dispatch(CommandRequest request) {
  const std::uint64_t token = request.token;
  try {
    auto parsed = json_text::Parse(request.bytes, kMaximumRequestBytes);
    if (const auto *reason = std::get_if<std::string>(&parsed)) {
      QueueError(token, Malformed(*reason));
      return;
    }
    const CanonicalValue &envelope = std::get<CanonicalValue>(parsed);
    const CanonicalValue *version = Find(envelope, "api_version");
    const CanonicalValue *command = Find(envelope, "command");
    const CanonicalValue *body = Find(envelope, "request");
    if (!Exactly(envelope, {"api_version", "command", "request"}) ||
        !version->is_string() || version->as_string() != kProgramCommandRequestApiVersion ||
        !command->is_string() || !body->is_object()) {
      QueueError(token, Malformed("the envelope is not {api_version, command, request}"));
      return;
    }
    const std::string &name = command->as_string();
    const auto route = Routes().find(name);
    if (route == Routes().end()) {
      QueueError(token, Malformed("unknown command `" + name + "`"));
      return;
    }
    switch (route->second.kind) {
      case Route::Kind::kRead:
        break;
      case Route::Kind::kCommand: {
        OperatorCommand posted;
        posted.reply_id = token;
        posted.kind = name;
        const CanonicalValue *members = body;
        if (route->second.scoped) {
          const auto run = SafeInteger(Find(*body, "program_run_id"));
          const CanonicalValue *inner = Find(*body, "body");
          if (!Exactly(*body, {"program_run_id", "body"}) || !run.has_value() ||
              !inner->is_object()) {
            QueueError(token, Malformed("the request is not {program_run_id, body}"));
            return;
          }
          if (!route->second.mismatch.empty()) {
            const auto named = SafeInteger(Find(*inner, "program_run_id"));
            if (!named.has_value()) {
              QueueError(token, Malformed("the body names no program_run_id"));
              return;
            }
            if (*named != *run) {
              QueueError(token, Error(codes::kProgramRunPathInvalid,
                                      std::string(route->second.mismatch)));
              return;
            }
          }
          posted.program_run_id = *run;
          members = inner;
        }
        if (auto refusal = fence_.Refusal()) {
          QueueError(token, *refusal);
          return;
        }
        const CanonicalValue *key = Find(*members, "request_key");
        const bool has_key = key != nullptr && key->is_string() && !key->as_string().empty();
        if (route->second.keyed && !has_key) {
          QueueError(token, Error(codes::kRequestKeyRequired,
                                  "the forwarded request carries no request key"));
          return;
        }
        if (has_key)
          posted.request_key = key->as_string();
        posted.members = members->as_object();
        post_(std::move(posted));
        return;
      }
    }
    // Reads: answered here from the last published state; the loop is not
    // asked.
    if (name == "health" || name == "diagnostic_health" || name == "cycle_status") {
      if (!Exactly(*body, {})) {
        QueueError(token, Malformed("invalid `" + name + "` request members"));
        return;
      }
      if (name == "health") {
        QueueValue(token, Health());
      } else if (name == "diagnostic_health") {
        QueueValue(token, DiagnosticHealth());
      } else {
        // runtime.py `cycle_status()`: the complete current frame.
        const auto frame = state_.frame();
        if (frame == nullptr) {
          QueueError(token, Error(codes::kProgramRunnerUnavailable,
                                  "the Program engine has published no cycle yet"));
          return;
        }
        QueueValue(token, frame->program_cycle);
      }
      return;
    }
    if (name == "read_runtime_blackboard" || name == "read_persistent_values") {
      // From what the loop last published (with the status frames, at most
      // 50 ms behind a change); the loop is not asked.
      const bool blackboard = name == "read_runtime_blackboard";
      const auto run = SafeInteger(Find(*body, "program_run_id"));
      if (blackboard ? !(Exactly(*body, {"program_run_id"}) && run.has_value()) : !Exactly(*body, {})) {
        QueueError(token, Malformed("invalid `" + name + "` request members"));
        return;
      }
      const auto values = state_.values();
      const CanonicalValue *view =
          values != nullptr ? Find(*values, blackboard ? "runtime_blackboard" : "persistent_values")
                            : nullptr;
      if (blackboard) {
        const auto named = view != nullptr ? SafeInteger(Find(*view, "program_run_id")) : std::nullopt;
        if (named != run) {
          QueueError(token, Error(codes::kProgramRunNotFound,
                                  "Program run " + std::to_string(*run) + " holds no values now"));
          return;
        }
      } else if (view == nullptr || view->is_null()) {
        const CanonicalValue *configured =
            values != nullptr ? Find(*values, "persistent_register_configured") : nullptr;
        if (configured != nullptr && configured->is_bool() && !configured->as_bool()) {
          QueueError(token, Error(codes::kPersistentKeyRegisterUnavailable,
                                  "persistent key register is unavailable"));
          return;
        }
        QueueError(token, Error(codes::kPersistentKeyActivationUnavailable,
                                "the Applied Program's stored values are not known yet"));
        return;
      }
      QueueValue(token, *view);
      return;
    }
    if (name == "read_runtime_controls") {
      // runtime.py `read_runtime_controls`: the run's
      // `manyforge.program_runtime_control_projection.v11`, as the loop last
      // published it with the frame (`runtime_controls`); the loop is not
      // asked.
      const auto run = SafeInteger(Find(*body, "program_run_id"));
      if (!Exactly(*body, {"program_run_id"}) || !run.has_value()) {
        QueueError(token, Malformed("invalid `" + name + "` request members"));
        return;
      }
      const auto frame = state_.frame();
      const CanonicalValue *controls = frame != nullptr ? Find(frame->program_cycle, "runtime_controls") : nullptr;
      if (controls == nullptr || !controls->is_object() ||
          SafeInteger(Find(*controls, "program_run_id")) != run) {
        QueueError(token, Error(codes::kProgramRunNotFound,
                                "Program run " + std::to_string(*run) + " has no runtime controls now"));
        return;
      }
      QueueValue(token, *controls);
      return;
    }
    if (name == "read_run") {
      const auto run = SafeInteger(Find(*body, "program_run_id"));
      if (!Exactly(*body, {"program_run_id"}) || !run.has_value()) {
        QueueError(token, Malformed("invalid `" + name + "` request members"));
        return;
      }
      auto status = state_.RunStatus(*run);
      if (!status.has_value()) {
        QueueError(token, Error(codes::kProgramRunNotFound,
                                "Program run " + std::to_string(*run) + " is not known"));
        return;
      }
      QueueValue(token, std::move(*status));
      return;
    }
    // runs: {active_only?: bool = false, limit?: 1..4096 = 128}.
    bool active_only = false;
    std::uint64_t limit = 128U;
    for (const auto &[member, value] : body->as_object()) {
      if (member == "active_only" && value.is_bool()) {
        active_only = value.as_bool();
      } else if (member == "limit" && SafeInteger(&value).has_value() &&
                 *SafeInteger(&value) <= 4096U) {
        limit = *SafeInteger(&value);
      } else {
        QueueError(token, Malformed("invalid `" + name + "` request members"));
        return;
      }
    }
    CanonicalValue::Array runs;
    bool truncated = false;
    for (auto &run : state_.Runs()) {
      if (active_only && Terminal(run))
        continue;
      if (runs.size() >= limit) {
        truncated = true;
        break;
      }
      runs.push_back(std::move(run));
    }
    QueueValue(token, CanonicalValue(Object{
                          {"schema_version", Str(kProgramRunIndexSchema)},
                          {"owner_id", Str(kEngineOwnerId)},
                          {"application_start_id", Str(facts_.application_start_id)},
                          {"active_only", CanonicalValue(active_only)},
                          {"truncated", CanonicalValue(truncated)},
                          {"runs", CanonicalValue(std::move(runs))},
                      }));
  } catch (const std::exception &) {
    // An unexpected failure: Headless reports the answer invalid (app.py
    // `_reply_for`).
    QueueError(token, Error(codes::kProgramRunnerResponseInvalid,
                            "Program runner returned an invalid response"));
  }
}

std::size_t ProgramCommandIntake::SendQueued() {
  std::deque<Reply> replies;
  {
    const std::lock_guard lock(mutex_);
    replies.swap(replies_);
  }
  for (auto &reply : replies) {
    std::string bytes;
    try {
      bytes = content_identity::canonical_json(reply.envelope);
    } catch (const std::exception &) {
      bytes = content_identity::canonical_json(CanonicalValue(Object{
          {"api_version", Str(kProgramCommandReplyApiVersion)},
          {"ok", CanonicalValue(false)},
          {"error", CanonicalValue(Object{
                        {"code", Str(codes::kProgramRunnerResponseInvalid)},
                        {"details", CanonicalValue(Object{})},
                        {"message", Str("Program runner returned an invalid response")},
                        {"producer", Str(kEngineProducer)},
                    })},
      }));
    }
    try {
      transport_.Reply(reply.token, std::move(bytes));
    } catch (const std::exception &) {
      // The connection is gone (the transport closed): the reply is dropped,
      // as a response to a closed connection was.
    }
  }
  return replies.size();
}

void ProgramCommandIntake::Intake(const std::stop_token stop) {
  while (!stop.stop_requested()) {
    auto request = transport_.Next();
    if (!request.has_value())
      return;
    Dispatch(std::move(*request));
  }
}

void ProgramCommandIntake::Replier(const std::stop_token stop) {
  while (!stop.stop_requested()) {
    {
      std::unique_lock lock(mutex_);
      if (!ready_.wait(lock, stop, [this] { return !replies_.empty(); }))
        return;
    }
    static_cast<void>(SendQueued());
  }
}

}  // namespace manyforge::program_engine
