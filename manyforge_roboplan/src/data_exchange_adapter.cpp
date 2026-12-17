#include "data_exchange_adapter.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_data_interfaces/description.hpp>
#include <algorithm>
#include <cmath>

namespace manyforge::roboplan_backend {
namespace {
using content_identity::CanonicalValue;
using Outcome = link::DataExchangeOutcome;
using Status = ExchangeResponse::Status;
using Builder = flatbuffers::FlatBufferBuilder;

const DataExchangeBinding::Frame *FrameOf(const DataExchangeBinding &binding, std::string_view name) {
  const auto found = std::ranges::find(binding.frames, name, &DataExchangeBinding::Frame::compiled);
  return found == binding.frames.end() ? nullptr : &*found;
}

std::optional<data::Pose> PoseOf(const link::StoredPose &pose, const DataExchangeBinding &binding) {
  data::Pose value;
  if (pose.frame_ref_type() == link::PoseFrameRef::cell_frame) value.frame_id = binding.cell_frame;
  else if (const auto *target = pose.frame_ref_as_target_frame()) {
    const auto *ref = target->frame();
    for (const auto &frame : binding.frames) {
      if (frame.component != ref->component_id()->string_view() || frame.role != ref->frame_id()->string_view())
        continue;
      if (!value.frame_id.empty()) return std::nullopt;
      value.frame_id = frame.compiled;
    }
  }
  if (value.frame_id.empty() || pose.position_m()->size() != 3U) return std::nullopt;
  std::copy_n(pose.position_m()->begin(), 3U, value.position_m.begin());
  const auto *q = pose.orientation()->xyzw();
  const auto *angles = pose.orientation()->rpy_deg();
  if (q && !angles && q->size() == 4U) {
    std::copy_n(q->begin(), 4U, value.xyzw.begin());
  } else if (!q && angles && angles->size() == 3U) {
    value.xyzw = data::RpyToXyzw({angles->Get(0), angles->Get(1), angles->Get(2)});
  } else return std::nullopt;
  return value;
}

std::optional<data::Value> Input(const link::DataExchangeValue &row, const DataExchangeBinding &binding) {
  if (int(row.bool_value().has_value()) + int(row.int64_value().has_value()) +
      int(row.float64_value().has_value()) + int(row.string_value() != nullptr) +
      int(row.pose_value() != nullptr) != 1) return std::nullopt;
  if (auto v = row.bool_value()) return *v;
  if (auto v = row.int64_value()) return *v;
  if (auto v = row.float64_value()) return *v;
  if (auto *v = row.string_value()) return v->value()->str();
  if (auto pose = PoseOf(*row.pose_value(), binding)) return *pose;
  return std::nullopt;
}

flatbuffers::Offset<link::StoredPose> WritePose(Builder &b, const data::Pose &pose,
                                                const DataExchangeBinding &binding) {
  auto kind = link::PoseFrameRef::cell_frame;
  flatbuffers::Offset<void> ref;
  if (pose.frame_id == binding.cell_frame) ref = link::CreateCellFrameReference(b).Union();
  else {
    const auto *frame = FrameOf(binding, pose.frame_id);
    if (!frame) return {};
    kind = link::PoseFrameRef::target_frame;
    const auto component = b.CreateString(frame->component);
    const auto role = b.CreateString(frame->role);
    ref = link::CreateComponentFrameReference(b, link::CreateFrameReference(b, component, role)).Union();
  }
  const auto position = b.CreateVector(pose.position_m.data(), 3U);
  const auto orientation = link::CreatePoseOrientation(b, b.CreateVector(pose.xyzw.data(), 4U));
  return link::CreateStoredPose(b, kind, ref, position, orientation);
}

std::vector<std::uint8_t> Encode(Outcome outcome, bool stopped, const data::Operation *operation = nullptr,
                                 const data::Result *result = nullptr, const DataExchangeBinding *binding = nullptr) {
  Builder b;
  std::vector<flatbuffers::Offset<link::DataExchangeValue>> outputs;
  if (outcome == Outcome::completed) {
    for (const auto &row : result->outputs) {
      const auto &fields = operation->outputs;
      const auto field = std::ranges::find(fields, row.key, &data::Field::key);
      const auto index = static_cast<std::uint32_t>(field - fields.begin());
      flatbuffers::Offset<link::DataExchangeString> text;
      flatbuffers::Offset<link::StoredPose> pose;
      if (const auto *v = std::get_if<std::string>(&row.value))
        text = link::CreateDataExchangeString(b, b.CreateString(*v));
      if (const auto *v = std::get_if<data::Pose>(&row.value)) pose = WritePose(b, *v, *binding);
      link::DataExchangeValueBuilder builder(b);
      builder.add_index(index);
      if (auto *v = std::get_if<bool>(&row.value)) builder.add_bool_value(*v);
      if (auto *v = std::get_if<std::int64_t>(&row.value)) builder.add_int64_value(*v);
      if (auto *v = std::get_if<double>(&row.value)) builder.add_float64_value(*v);
      if (!text.IsNull()) builder.add_string_value(text);
      if (!pose.IsNull()) builder.add_pose_value(pose);
      outputs.push_back(builder.Finish());
    }
  }
  b.Finish(link::CreateDataExchangeResult(b, outcome, b.CreateVector(outputs), 0, stopped));
  return {b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()};
}

core::ErrorDTO DeviceError(std::string_view code, const data::DataError &device) {
  link::ErrorDetailsDataExchangeT details;
  if (device.code.size() <= data::schema::nameBytes && content_identity::is_utf8_nfc(device.code)) details.adapter_code = device.code;
  if (device.reason.size() <= data::schema::nameBytes && content_identity::is_utf8_nfc(device.reason)) details.adapter_reason = device.reason;
  auto error = core::MakeError(code, std::move(details));
  if (!device.external_text.empty()) core::SetExternalText(error, device.external_text);
  return error;
}

CanonicalValue RecordValues(const std::vector<data::Field> &fields, const std::vector<data::DataValue> &values,
                            const DataExchangeBinding &binding) {
  CanonicalValue::Object rows;
  for (const auto &field : fields) {
    const auto found = std::ranges::find(values, field.key, &data::DataValue::key);
    if (found == values.end() || !data::CheckValue(field, found->value)) continue;
    if (const auto *text = std::get_if<std::string>(&found->value);
        text && !content_identity::is_utf8_nfc(*text)) continue;
    const auto *pose = std::get_if<data::Pose>(&found->value);
    if (!pose) {
      rows.emplace_back(field.key, data::EncodeValue(found->value));
    } else if (pose->frame_id == binding.cell_frame) {
      const CanonicalValue ref(CanonicalValue::Object{{"kind", CanonicalValue("cell_frame")}});
      rows.emplace_back(field.key, data::EncodeValue(found->value, &ref));
    } else if (const auto *frame = FrameOf(binding, pose->frame_id)) {
      const CanonicalValue ref(CanonicalValue::Object{
          {"kind", CanonicalValue("target_frame")},
          {"frame", CanonicalValue(CanonicalValue::Object{
              {"component_id", CanonicalValue(frame->component)}, {"frame_id", CanonicalValue(frame->role)}})}});
      rows.emplace_back(field.key, data::EncodeValue(found->value, &ref));
    }
  }
  return CanonicalValue(std::move(rows));
}
}  // namespace

struct DataExchangeAdapter::Call {
  explicit Call(core::ProgramNodeExecutionScopeDTO value) : scope(std::move(value)) {}
  std::shared_ptr<const DataExchangeBinding> binding;
  std::uint64_t run{};
  core::ProgramNodeExecutionScopeDTO scope;
  std::uint32_t index{};
  std::int64_t started{};
  std::vector<data::DataValue> inputs;
  Done done;
  std::stop_token cancel;
  std::optional<std::stop_callback<std::function<void()>>> on_stop;
  std::unique_ptr<ExchangeGoal> goal;
  std::shared_ptr<const data::Description> published;
  bool cancel_sent{};
};

DataExchangeAdapter::DataExchangeAdapter(std::string component, data::Description description,
                                         std::shared_ptr<core::IClock> clock,
                                         std::shared_ptr<core::GenerationWake> wake,
                                         std::shared_ptr<ExchangePeer> peer, std::optional<data::StandIn> script)
    : component_(std::move(component)), description_(std::move(description)), clock_(std::move(clock)),
      wake_(std::move(wake)), peer_(std::move(peer)), script_(std::move(script)),
      worker_([this](std::stop_token stop) { Serve(stop); }) {}

DataExchangeAdapter::~DataExchangeAdapter() = default;

std::shared_ptr<const DataExchangeAdapter::Observation> DataExchangeAdapter::Observe(
    std::shared_ptr<const DataExchangeBinding> binding, ExchangePublication publication) const {
  using State = ExchangePublication::State;
  auto readiness = Readiness::waiting;
  if (script_) readiness = Readiness::ready;
  else if (publication.state == State::lost) readiness = Readiness::lost;
  else if (publication.state == State::malformed) readiness = Readiness::malformed;
  else if (publication.description && !data::Covers(description_, *publication.description, binding->operations))
    readiness = Readiness::not_covered;
  else if (publication.server_present && publication.description) readiness = Readiness::ready;
  return std::make_shared<const Observation>(std::move(binding), readiness, std::move(publication));
}

void DataExchangeAdapter::Install(std::shared_ptr<const DataExchangeBinding> binding) noexcept {
  // Publish the new Program and its coverage together. A worker still
  // checking the old Program cannot overwrite this observation.
  const auto previous = observation_.load();
  auto publication = previous ? previous->publication : ExchangePublication{};
  observation_.store(Observe(std::move(binding), std::move(publication)));
  core::NotifyComponentChange();
  wake_->Notify();
}

DataExchangeAdapter::Readiness DataExchangeAdapter::CurrentReadiness(const Observation *observed) const noexcept {
  if (!observed) return Readiness::waiting;
  if (observed->readiness == Readiness::ready && peer_ && !peer_->Current(observed->publication.description.get()))
    return Readiness::waiting;
  return observed->readiness;
}

bool DataExchangeAdapter::Ready() const noexcept {
  return CurrentReadiness(observation_.load().get()) == Readiness::ready;
}

core::ComponentState DataExchangeAdapter::State(std::int64_t now) const {
  core::ComponentState state;
  state.observed_at_ns = now;
  const auto observed = observation_.load();
  const auto readiness = CurrentReadiness(observed.get());
  state.lifecycle = readiness == Readiness::ready ? lifecycle_.load() : core::ComponentLifecycle::kOffline;
  if (readiness == Readiness::lost)
    state.reason = core::ComponentStateReason{"data_exchange_peer_lost"};
  else if (state.lifecycle == core::ComponentLifecycle::kOffline && observed &&
           observed->publication.multiple_status_publishers)
    state.reason = core::ComponentStateReason{"data_exchange_server_conflict"};
  else if (readiness == Readiness::malformed || readiness == Readiness::not_covered)
    state.reason = core::ComponentStateReason{"data_exchange_description_incompatible"};
  state.activity = open_.load() ? core::ComponentActivity::kBusy : core::ComponentActivity::kIdle;
  return state;
}

core::ActionResult DataExchangeAdapter::Run(core::ComponentAction action, std::stop_token) {
  core::ActionResult result;
  result.action = action;
  result.outcome = core::ActionOutcome::kSucceeded;
  switch (action) {
    case core::ComponentAction::kPrepare:
    case core::ComponentAction::kDisable:
    case core::ComponentAction::kRecover:
      lifecycle_.store(core::ComponentLifecycle::kPrepared);
      break;
    case core::ComponentAction::kEnable:
      lifecycle_.store(core::ComponentLifecycle::kEnabled);
      break;
    default:
      result.outcome = core::ActionOutcome::kFailed;
      result.error = core::ActionError{"component_action_unsupported", {}, {}, {}, {}};
  }
  core::NotifyComponentChange();
  return result;
}

void DataExchangeAdapter::Start(std::uint64_t run, core::ProgramNodeExecutionScopeDTO scope, const link::DataExchangeMembers &request,
                                std::stop_token cancel, Done done) noexcept {
  const auto refuse = [&](std::string_view code) {
    done(Encode(Outcome::not_performed, false), core::MakeError(code));
  };
  if (Busy()) return refuse("data_exchange_component_busy");
  const auto observed = observation_.load();
  if (!observed || request.operation() >= description_.operations.size())
    return refuse("execution_command_invalid");
  const auto &binding = observed->binding;
  const auto &operation = description_.operations[request.operation()];
  if (!binding->indices.contains(request.operation()) ||
      request.inputs()->size() > operation.inputs.size()) return refuse("execution_command_invalid");
  auto call = std::make_shared<Call>(std::move(scope));
  call->binding = binding;
  call->index = request.operation();
  call->run = run;
  call->started = clock_->now();
  call->cancel = cancel;
  call->inputs.reserve(request.inputs()->size());
  for (const auto *row : *request.inputs()) {
    if (row->index() >= operation.inputs.size()) return refuse("execution_command_invalid");
    auto value = Input(*row, *call->binding);
    if (!value) return refuse("execution_command_invalid");
    call->inputs.push_back({operation.inputs[row->index()].key, std::move(*value)});
  }
  if (!data::CheckInputs(operation, call->inputs)) return refuse("execution_command_invalid");
  call->on_stop.emplace(cancel, [wake = wake_] { wake->Notify(); });
  call->done = std::move(done);
  std::shared_ptr<Call> empty;
  if (!open_.compare_exchange_strong(empty, call)) {
    call->done(Encode(Outcome::not_performed, false), core::MakeError("data_exchange_component_busy"));
    return;
  }
  core::NotifyComponentChange();
  wake_->Notify();
}

void DataExchangeAdapter::Serve(std::stop_token stop) {
  while (!stop.stop_requested()) {
    const auto seen = wake_->Generation();
    auto call = open_.load();
    auto observed = observation_.load();
    auto latest = observed && peer_ ? peer_->Published() : ExchangePublication{};
    if (observed && observed->publication != latest) {
      auto next = Observe(observed->binding, std::move(latest));
      if (!observation_.compare_exchange_strong(observed, next)) continue;
      observed = std::move(next);
      core::NotifyComponentChange();
    }
    if (call) {
      const auto readiness = observed->readiness;
      const auto &operation = description_.operations[call->index];
      std::optional<ExchangeResponse> answer;
      try {
        if (!call->goal) {
          if (call->cancel.stop_requested()) {
            answer = ExchangeResponse{Status::prevented};
          } else if (readiness == Readiness::malformed) {
            answer = ExchangeResponse{Status::malformed};
          } else if (readiness == Readiness::not_covered) {
            answer = ExchangeResponse{Status::not_covered};
          } else if (readiness != Readiness::ready) {
            answer = ExchangeResponse{Status::unavailable};
          } else if (lifecycle_.load() != core::ComponentLifecycle::kEnabled) {
            answer = ExchangeResponse{Status::disabled};
          } else if (script_) {
            const auto &next = script_->Next(call->index);
            answer = ExchangeResponse{next.outcome == data::Outcome::cancelled ? Status::cancelled
                                                                               : Status::succeeded, next};
          } else {
            call->published = observed->publication.description;
            const auto &operations = call->published->operations;
            const auto live = std::ranges::find(operations, operation.name, &data::Operation::name);
            if (live == operations.end() || !data::CheckInputs(*live, call->inputs))
              answer = ExchangeResponse{Status::rejected};
            else call->goal = peer_->Send(operation, call->inputs);
          }
        }
        if (call->goal) {
          answer = call->goal->Take();
          if (!answer && !call->cancel_sent && operation.stop == data::Stop::cancellable &&
              call->cancel.stop_requested()) {
            call->cancel_sent = true;
            call->goal->Cancel();
          }
        }
      } catch (const core::TypedError &error) {
        answer = ExchangeResponse{!call->goal && error.code() == "data_exchange_peer_lost"
                                      ? Status::unavailable : Status::lost};
      } catch (const std::exception &) {
        answer = ExchangeResponse{Status::lost};
      }
      if (answer) Settle(*call, std::move(*answer));
      call.reset();
    }
    wake_->WaitAfter(seen, stop);
  }
  if (auto call = open_.load()) Settle(*call, ExchangeResponse{call->goal ? Status::lost : Status::unavailable});
}

void DataExchangeAdapter::Settle(Call &call, ExchangeResponse response) {
  const auto &operation = description_.operations[call.index];
  auto &received = response.result;
  const auto valid_frames = [&](std::vector<data::DataValue> &values) {
    for (auto &row : values) {
      if (const auto *text = std::get_if<std::string>(&row.value);
          text && !content_identity::is_utf8_nfc(*text)) return false;
      auto *pose = std::get_if<data::Pose>(&row.value);
      if (!pose) continue;
      if (script_ && pose->frame_id.empty()) {
        if (pose->component.empty()) pose->frame_id = call.binding->cell_frame;
        else {
          for (const auto &frame : call.binding->frames) {
            if (frame.component != pose->component || frame.role != pose->role) continue;
            if (!pose->frame_id.empty()) return false;
            pose->frame_id = frame.compiled;
          }
        }
      }
      if (pose->frame_id != call.binding->cell_frame && !FrameOf(*call.binding, pose->frame_id)) return false;
    }
    return true;
  };
  core::JournalDataExchangeCompleted record;
  record.program_run_id = core::ProgramRunNumber(call.run);
  record.execution_scope = call.scope;
  record.component = component_;
  record.operation = operation.name;
  record.occurred_at_ns = clock_->now();
  record.duration_ns = record.occurred_at_ns - call.started;
  auto outcome = Outcome::not_performed;
  const bool prevented = response.status == Status::prevented;
  if (prevented) {
    outcome = Outcome::cancelled;
    record.error = core::MakeError("node_request_interrupted", core::ErrorReason::request_interrupted);
  } else if (response.status == Status::disabled) {
    link::ErrorDetailsComponentActionT details;
    details.component_id = component_;
    record.error = core::MakeError("component_not_enabled", std::move(details));
  } else if (response.status == Status::malformed || response.status == Status::not_covered) {
    link::ErrorDetailsComponentActionT details;
    details.component_id = component_;
    const auto reason = response.status == Status::malformed ? core::ErrorReason::malformed
                                                             : core::ErrorReason::not_covered;
    record.error = core::MakeError("data_exchange_description_incompatible", reason, std::move(details));
  } else if (response.status == Status::lost || response.status == Status::unavailable) {
    if (response.status == Status::lost) outcome = Outcome::effect_unknown;
    record.error = core::MakeError("data_exchange_peer_lost");
  } else if (response.status == Status::rejected) {
    record.error = core::MakeError("data_exchange_goal_rejected");
  } else {
    const auto &operations = call.published ? call.published->operations : description_.operations;
    const auto live = std::ranges::find(operations, operation.name, &data::Operation::name);
    // Validate the outcome independently of who requested cancellation.
    const bool valid = response.status != Status::invalid && live != operations.end() &&
                       data::CheckResult(*live, received, response.status == Status::cancelled) &&
                       valid_frames(received.outputs) &&
                       valid_frames(received.error.details) &&
                       data::CheckResult(operation, received, response.status == Status::cancelled);
    record.outputs = RecordValues(operation.outputs, received.outputs, *call.binding);
    const auto error = std::ranges::find(operation.errors, received.error.code, &data::Error::code);
    if (error != operation.errors.end())
      record.error_details = RecordValues(error->details, received.error.details, *call.binding);
    if (!valid) {
      outcome = Outcome::effect_unknown;
      record.error = DeviceError("data_exchange_result_invalid", received.error);
    } else {
      outcome = static_cast<Outcome>(received.outcome);
      if (error != operation.errors.end()) {
        record.error = DeviceError("data_exchange_adapter_error", received.error);
        using Alarm = core::DataExchangeAlarmPriority;
        if (error->alarm == "low") record.alarm_priority = Alarm::kLow;
        if (error->alarm == "medium") record.alarm_priority = Alarm::kMedium;
        if (error->alarm == "high") record.alarm_priority = Alarm::kHigh;
        if (error->alarm == "critical") record.alarm_priority = Alarm::kCritical;
      }
    }
  }
  record.outcome = static_cast<core::DataExchangeOutcome>(outcome);
  const bool stopped = prevented || (call.cancel_sent && outcome == Outcome::cancelled);
  auto bytes = Encode(outcome, stopped, &operation, &received, call.binding.get());
  auto error = record.error;
  auto reference = call.binding->record(std::move(record));
  if (error && !error->reference && reference) core::SetReference(*error, *reference);
  open_.store(nullptr);
  core::NotifyComponentChange();
  call.done(std::move(bytes), std::move(error));
}

}  // namespace manyforge::roboplan_backend
