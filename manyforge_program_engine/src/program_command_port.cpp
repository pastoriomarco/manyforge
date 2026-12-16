#include "manyforge_program_engine/program_command_port.hpp"

#include "link_input.hpp"
#include "operation_intent_in.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p1_generated.h>
#include <manyforge_link_schema/p1_reply_encode.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace catalog = link::catalog;
using Object = CanonicalValue::Object;
using link::P1Answer;
using link::P1Command;
using Cause = engine_link::CloseCause;

static_assert(static_cast<std::uint64_t>(P1Command::MAX) <= 31U,
              "the command takes 5 bits of the reply id");

constexpr double kMaximumSafeInteger = 9007199254740991.0;
/// OD-470 (bj) 132: the pending buffer holds a reply of the bound (the
/// encoder's, catalog::kP1ReplyAnswerBytes) with its length whole.
static_assert(catalog::kP1ReplyAnswerBytes <= std::numeric_limits<std::uint32_t>::max());  // PendingSends
/// A malformed request's refusal: the code's own arm with its typed problem
/// (OD-516 (3.1)), a member p1.fbs has no value for.
[[nodiscard]] TypedError Malformed(const std::string_view path, const link::ProblemKind kind) {
  const link::ValidationProblemIn problem{path, kind, {}, {}};
  link::ErrorDetailsProgramArtifactIn details;
  details.problem = &problem;
  return TypedError::Encode(codes::kProgramEngineRequestInvalid, ErrorReason::request_shape_invalid, details);
}
/// A command p1.fbs has and this port does not decode.
[[nodiscard]] TypedError CommandUnknown(const std::string_view command) {
  link::ErrorDetailsProgramArtifactIn details;
  details.command = command;
  return TypedError::Encode(codes::kProgramEngineRequestInvalid, ErrorReason::command_unknown, details);
}
/// The engine's own answer is not in the schema's form (OD-516 (3.2)).
[[nodiscard]] TypedError ResponseInvalid() {
  return TypedError::Make(codes::kProgramRunnerResponseInvalid);
}
/// The engine's own refusal of a request frame, with its reason (OD-516 (3.3)).
[[nodiscard]] TypedError RequestInvalid(const ErrorReason reason) {
  return TypedError::Make(codes::kProgramEngineRequestInvalid, reason, {.producer = kEngineProducer});
}

[[nodiscard]] const CanonicalValue *Find(const CanonicalValue &value, const std::string_view name) {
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
/// A run id today's JSON held as a safe integer >= 1.
[[nodiscard]] std::optional<std::uint64_t> SafeInteger(const std::uint64_t value) {
  if (value < 1U || static_cast<double>(value) > kMaximumSafeInteger)
    return std::nullopt;
  return value;
}

[[nodiscard]] std::uint64_t Count(const std::uint64_t value) {
  return std::min<std::uint64_t>(value, static_cast<std::uint64_t>(kMaximumSafeInteger));
}

/// How a command is answered and how its request decodes (today's Routes,
/// engine_surface.cpp:79-117).
struct Route {
  enum class Kind : std::uint8_t {
    kUnknown,
    kHealth,
    kDiagnosticHealth,
    kBlackboard,
    kStoredValues,
    /// cycle_status, read_run, read_runtime_controls, runs: the Manager's
    /// (OD-470 (w)).
    kManager,
    /// To the loop's cycle owner.
    kCommand,
  };
  Kind kind{Kind::kUnknown};
  /// A command needs its request key (1.15.1).
  bool keyed{true};
};

[[nodiscard]] Route RouteOf(const P1Command command) noexcept {
  using K = Route::Kind;
  switch (command) {
    case P1Command::health:
      return {K::kHealth};
    case P1Command::diagnostic_health:
      return {K::kDiagnosticHealth};
    case P1Command::read_runtime_blackboard:
      return {K::kBlackboard};
    case P1Command::read_persistent_values:
      return {K::kStoredValues};
    case P1Command::cycle_status:
    case P1Command::read_run:
    case P1Command::read_runtime_controls:
    case P1Command::runs:
      return {K::kManager};
    // Keyless: the loop answers (node_availability, candidate_value_capacity),
    // Headless observed an Apply (reconcile), the scene preparation (its row
    // shows the key it may carry).
    case P1Command::node_availability:
    case P1Command::reconcile_persistent_values:
    case P1Command::prepare_applied_scene:
    case P1Command::candidate_value_capacity:
      return {K::kCommand, false};
    case P1Command::preview_node_correction:
    case P1Command::resume_halt:
    case P1Command::resume_motion:
    case P1Command::start_motion:
    case P1Command::prepare_manual_handover:
    case P1Command::write_runtime_blackboard:
    case P1Command::stage_manual_result:
    case P1Command::start_run:
    case P1Command::reset_cycle:
    case P1Command::apply_recovery_action:
    case P1Command::set_persistent_value:
    case P1Command::reset_persistent_value:
    case P1Command::clear_persistent_values:
      return {K::kCommand};
    default:
      return {};
  }
}

// ---------------------------------------------------------------------------
// The answers' input views (OD-470 (bj) 130): each from the known shape the
// engine builds it in (cycle_owner.cpp, scene_preparation.cpp,
// node_availability.cpp, run_starter.cpp, persistent_register.cpp), member by
// member. A member of another kind, or a text that names no schema value,
// is unmapped: today's `program_runner_response_invalid`, as the view
// refused it (engine_surface.cpp:665-679).
// ---------------------------------------------------------------------------

namespace li = link_input;
using li::Build;

/// The input views' storage of one answer: its first block the cold
/// encoder's first buffer (it grows as an answer needs; cold path).
constexpr std::size_t kInputBlockBytes = link::Encoder::kColdInitialBytes;

namespace sj = link::schema_json;

/// A row's typed error (its canonical LinkError JSON) as the message's
/// `LinkError` member, written into `encoder`'s builder now (the message is
/// begun before its views, as history_records.cpp:248).
[[nodiscard]] const link::LinkErrorIn *ErrorOf(li::Build &b, link::Encoder &encoder,
                                               const CanonicalValue *json) {
  auto *out = b.arena.Make<link::LinkErrorIn>(1U);
  if (json == nullptr || !json->is_object()) {
    b.unmapped = true;
    return out;
  }
  try {
    out->built = flatbuffers::Offset<link::LinkError>(
        sj::FromCanonicalValue(encoder.builder(), sj::TableIndex("LinkError"), *json).o);
  } catch (const sj::SchemaJsonError &) {
    b.unmapped = true;
  }
  return out;
}
/// A row's typed error as an `ErrorCause` member (one level, OD-511 (d)).
[[nodiscard]] const link::ErrorCauseIn *CauseOf(li::Build &b, link::Encoder &encoder,
                                                const CanonicalValue *json) {
  auto *out = b.arena.Make<link::ErrorCauseIn>(1U);
  if (json == nullptr || !json->is_object()) {
    b.unmapped = true;
    return out;
  }
  try {
    out->built = flatbuffers::Offset<link::ErrorCause>(
        sj::FromCanonicalValue(encoder.builder(), sj::TableIndex("ErrorCause"), *json).o);
  } catch (const sj::SchemaJsonError &) {
    b.unmapped = true;
  }
  return out;
}

/// A `schema_version` the schema has one value for: today's text, or unmapped.
void Schema(Build &b, const li::Object *object, const std::string_view expected) {
  if (b.Text(li::Find(object, "schema_version")) != expected)
    b.unmapped = true;
}
[[nodiscard]] link::P2OwnerId OwnerOf(Build &b, const CanonicalValue *value) {
  if (b.Text(value) != "program-runner")
    b.unmapped = true;
  return link::P2OwnerId::program_runner;
}
[[nodiscard]] std::int64_t Signed(Build &b, const CanonicalValue *value) {
  return static_cast<std::int64_t>(b.Count(value));
}

/// An array of objects, each filled by `fill(row, out)` (a row that is not
/// an object reads as no members: unmapped).
template <class In, class Fill>
[[nodiscard]] link::Seq<In> RowsOf(Build &b, const CanonicalValue *value, Fill fill) {
  if (value == nullptr || !value->is_array()) {
    b.unmapped = true;
    return {};
  }
  const auto &items = value->as_array();
  In *rows = b.arena.Make<In>(items.size());
  for (std::size_t i = 0U; i < items.size(); ++i) {
    const li::Object *row = li::ObjectOf(&items[i]);
    if (row == nullptr)
      b.unmapped = true;
    fill(row, rows[i]);
  }
  return {rows, items.size()};
}

[[nodiscard]] link::Seq<double> Reals(Build &b, const CanonicalValue *value) {
  if (value == nullptr || !value->is_array()) {
    b.unmapped = true;
    return {};
  }
  const auto &items = value->as_array();
  double *reals = b.arena.Make<double>(items.size());
  for (std::size_t i = 0U; i < items.size(); ++i) {
    if (items[i].is_number())
      reals[i] = items[i].as_number();
    else
      b.unmapped = true;
  }
  return {reals, items.size()};
}

[[nodiscard]] const link::FrameReferenceIn *FrameOf(Build &b, const li::Object *frame) {
  auto *in = b.arena.Make<link::FrameReferenceIn>(1U);
  in->component_id = b.Text(li::Find(frame, "component_id"));
  in->frame_id = b.Text(li::Find(frame, "frame_id"));
  return in;
}
[[nodiscard]] const link::TargetReferenceIn *TargetOf(Build &b, const li::Object *target) {
  auto *in = b.arena.Make<link::TargetReferenceIn>(1U);
  in->component_id = b.Text(li::Find(target, "component_id"));
  in->command_target_id = b.Text(li::Find(target, "command_target_id"));
  return in;
}

/// shared.fbs StoredPose: {frame_ref {kind, ...}, position_m, orientation}.
[[nodiscard]] const link::StoredPoseIn *PoseOf(Build &b, const li::Object &pose) {
  auto *in = b.arena.Make<link::StoredPoseIn>(1U);
  const li::Object *frame = li::ObjectOf(li::Find(pose, "frame_ref"));
  const std::string_view kind = b.Text(li::Find(frame, "kind"));
  if (kind == "cell_frame") {
    in->frame_ref = {link::PoseFrameRef::cell_frame, b.arena.Make<link::CellFrameReferenceIn>(1U)};
  } else if (kind == "target_frame") {
    auto *ref = b.arena.Make<link::ComponentFrameReferenceIn>(1U);
    ref->frame = FrameOf(b, li::ObjectOf(li::Find(frame, "frame")));
    in->frame_ref = {link::PoseFrameRef::target_frame, ref};
  } else if (kind == "scene_resource") {
    auto *ref = b.arena.Make<link::SceneResourceReferenceIn>(1U);
    ref->scene_resource_id = b.Text(li::Find(frame, "scene_resource_id"));
    in->frame_ref = {link::PoseFrameRef::scene_resource, ref};
  } else {
    b.unmapped = true;
  }
  in->position_m = Reals(b, li::Find(pose, "position_m"));
  const li::Object *orientation = li::ObjectOf(li::Find(pose, "orientation"));
  if (orientation == nullptr)
    b.unmapped = true;
  auto *rotation = b.arena.Make<link::PoseOrientationIn>(1U);
  if (const CanonicalValue *xyzw = li::Find(orientation, "xyzw"))
    rotation->xyzw = Reals(b, xyzw);
  if (const CanonicalValue *rpy = li::Find(orientation, "rpy_deg"))
    rotation->rpy_deg = Reals(b, rpy);
  in->orientation = rotation;
  return in;
}

/// shared.fbs ProgramValue (json_bare): the arm by the JSON's kind, as the
/// view chose it: a bool, an integral number (int64) or another (float64),
/// text, a text list, an object with a `frame_ref` (a stored pose) or
/// another (a TCP entry). Null or absent: none.
[[nodiscard]] link::UnionIn<link::ProgramValue> ProgramValueOf(Build &b, const CanonicalValue *value) {
  using link::ProgramValue;
  if (value == nullptr || value->is_null())
    return {};
  if (value->is_bool()) {
    auto *in = b.arena.Make<link::BoolValueIn>(1U);
    in->value = value->as_bool();
    return {ProgramValue::bool_value, in};
  }
  if (value->is_number()) {
    const double number = value->as_number();
    if (std::trunc(number) == number) {
      auto *in = b.arena.Make<link::Int64ValueIn>(1U);
      in->value = static_cast<std::int64_t>(number);
      return {ProgramValue::int64_value, in};
    }
    auto *in = b.arena.Make<link::Float64ValueIn>(1U);
    in->value = number;
    return {ProgramValue::float64_value, in};
  }
  if (value->is_string()) {
    auto *in = b.arena.Make<link::TextValueIn>(1U);
    in->value = value->as_string();
    return {ProgramValue::text_value, in};
  }
  if (value->is_array()) {
    auto *in = b.arena.Make<link::TextListValueIn>(1U);
    in->value = b.Texts(value);
    return {ProgramValue::text_list_value, in};
  }
  const li::Object &object = value->as_object();
  if (li::Find(object, "frame_ref") != nullptr)
    return {ProgramValue::stored_pose_value, PoseOf(b, object)};
  auto *in = b.arena.Make<link::TcpEntryReferenceIn>(1U);
  in->target = TargetOf(b, li::ObjectOf(li::Find(object, "target")));
  in->frame = FrameOf(b, li::ObjectOf(li::Find(object, "frame")));
  return {ProgramValue::tcp_entry_value, in};
}

[[nodiscard]] link::ProgramValueType TypeOf(Build &b, const li::Object *row) {
  return b.Enum<link::ProgramValueType>(b.Text(li::Find(row, "type")), link::EnumNamesProgramValueType());
}

/// read_runtime_blackboard: CycleOwner::CurrentValues `runtime_blackboard`.
[[nodiscard]] const link::P1RuntimeBlackboardValuesIn *BlackboardOf(Build &b, const li::Object *view) {
  auto *in = b.arena.Make<link::P1RuntimeBlackboardValuesIn>(1U);
  Schema(b, view, "manyforge.program_runtime_blackboard_values.v1");
  in->schema_version = link::P1BlackboardValuesSchema::v1;
  in->owner_id = OwnerOf(b, li::Find(view, "owner_id"));
  in->program_run_id = b.Wide(li::Find(view, "program_run_id"));
  in->run_revision = b.Wide(li::Find(view, "run_revision"));
  in->node_status_revision = b.Wide(li::Find(view, "node_status_revision"));
  in->keys = RowsOf<link::P1BlackboardKeyValueIn>(
      b, li::Find(view, "keys"), [&b](const li::Object *row, link::P1BlackboardKeyValueIn &out) {
        out.key = b.Text(li::Find(row, "key"));
        out.type = TypeOf(b, row);
        out.value_state = b.Enum<link::P1ValueState>(b.Text(li::Find(row, "value_state")),
                                                     link::EnumNamesP1ValueState());
        out.value = ProgramValueOf(b, li::Find(row, "value"));
      });
  return in;
}

/// read_persistent_values: CycleOwner::CurrentValues `persistent_values`
/// (its edits PersistentRegister::Audit's).
[[nodiscard]] const link::P1PersistentValuesIn *PersistentValuesOf(Build &b, link::Encoder &encoder,
                                                                 const li::Object *view) {
  auto *in = b.arena.Make<link::P1PersistentValuesIn>(1U);
  Schema(b, view, "manyforge.persistent_key_values.v3");
  in->schema_version = link::P1PersistentValuesSchema::v3;
  in->scenario_id = b.Text(li::Find(view, "scenario_id"));
  in->project_path = b.Text(li::Find(view, "project_path"));
  in->program_revision = b.Text(li::Find(view, "program_revision"));
  in->program_run_id = b.NullableCount(li::Find(view, "program_run_id"));
  in->sequence = b.Wide(li::Find(view, "sequence"));
  in->keys = RowsOf<link::P1PersistentKeyIn>(
      b, li::Find(view, "keys"), [&b](const li::Object *row, link::P1PersistentKeyIn &out) {
        out.key = b.Text(li::Find(row, "key"));
        out.type = TypeOf(b, row);
        out.access = b.Enum<link::BlackboardAccess>(b.Text(li::Find(row, "access")),
                                                    link::EnumNamesBlackboardAccess());
        out.has_initial = b.Flag(li::Find(row, "has_initial"));
        out.initial = ProgramValueOf(b, li::Find(row, "initial"));
        out.stored = b.Flag(li::Find(row, "stored"));
        out.value = ProgramValueOf(b, li::Find(row, "value"));
        if (const CanonicalValue *sequence = li::Find(row, "sequence"); sequence != nullptr && !sequence->is_null())
          out.sequence = Signed(b, sequence);
      });
  in->edits = RowsOf<link::P1PersistentEditIn>(
      b, li::Find(view, "edits"), [&b, &encoder](const li::Object *row, link::P1PersistentEditIn &out) {
        out.action = b.Enum<link::P1PersistentEditAction>(b.Text(li::Find(row, "action")),
                                                          link::EnumNamesP1PersistentEditAction());
        out.application_start_id = b.Text(li::Find(row, "application_start_id"));
        if (const CanonicalValue *error = li::Find(row, "error"); error != nullptr && !error->is_null())
          out.error = ErrorOf(b, encoder, error);
        out.key = b.Nullable(li::Find(row, "key"));
        out.node_attempt_id = b.NullableCount(li::Find(row, "node_attempt_id"));
        out.node_instance_id = b.Nullable(li::Find(row, "node_instance_id"));
        out.previous_value = ProgramValueOf(b, li::Find(row, "previous_value"));  // OD-521 D-E10
        out.program_run_id = b.NullableCount(li::Find(row, "program_run_id"));
        out.project_path = b.Text(li::Find(row, "project_path"));
        out.reason = b.NullableEnum<link::P1PersistentDropReason>(li::Find(row, "reason"),
                                                                  link::EnumNamesP1PersistentDropReason());
        out.request_key = b.Nullable(li::Find(row, "request_key"));
        out.sequence = Signed(b, li::Find(row, "sequence"));
        out.source_label = b.Text(li::Find(row, "source_label"));
        if (const CanonicalValue *stored = li::Find(row, "stored_detail");
            stored != nullptr && !stored->is_null()) {
          // A 0.4.2 edit's old text, kept as marked outside text (OD-517 E-3).
          const li::Object *detail = li::ObjectOf(stored);
          auto *text = b.arena.Make<link::ExternalTextIn>(1U);
          text->text = b.Text(li::Find(detail, "text"));
          text->cut = b.Flag(li::Find(detail, "cut"));
          out.stored_detail = text;
        }
      });
  return in;
}

/// node_availability: CycleOwner::NodeAvailabilityDone's answer, its
/// `availability` ProjectNodeAvailability's (node_availability.cpp).
[[nodiscard]] const link::P1NodeAvailabilityIn *NodeAvailabilityOf(Build &b, const li::Object *answer) {
  auto *in = b.arena.Make<link::P1NodeAvailabilityIn>(1U);
  Schema(b, answer, "manyforge.program_node_availability.v2");
  in->schema_version = link::P1NodeAvailabilitySchema::v2;
  const li::Object *facts = li::ObjectOf(li::Find(answer, "source"));
  auto *source = b.arena.Make<link::P1NodeAvailabilitySourceIn>(1U);
  source->admission_generation = b.NullableCount(li::Find(facts, "admission_generation"));
  source->applied_record_digest = b.Text(li::Find(facts, "applied_record_digest"));
  source->cycle_generation = b.Wide(li::Find(facts, "cycle_generation"));
  source->graph_revision = b.Text(li::Find(facts, "graph_revision"));
  source->node_environment_digest = b.Text(li::Find(facts, "node_environment_digest"));
  source->owner_id = OwnerOf(b, li::Find(facts, "owner_id"));
  source->program_binding_id = b.Text(li::Find(facts, "program_binding_id"));
  source->program_revision = b.Text(li::Find(facts, "program_revision"));
  source->retained_bundle_id = b.Text(li::Find(facts, "retained_bundle_id"));
  source->scenario_id = b.Text(li::Find(facts, "scenario_id"));
  source->content_digest = b.Text(li::Find(facts, "content_digest"));
  in->source = source;
  const li::Object *shown = li::ObjectOf(li::Find(answer, "availability"));
  auto *availability = b.arena.Make<link::P1NodeExecutionAvailabilityIn>(1U);
  Schema(b, shown, "manyforge.node_execution_availability.v2");
  availability->schema_version = link::P1NodeExecutionAvailabilitySchema::v2;
  availability->environment_digest = b.Nullable(li::Find(shown, "environment_digest"));
  availability->program_binding_id = b.Nullable(li::Find(shown, "program_binding_id"));
  availability->required_node_ids = b.Texts(li::Find(shown, "required_node_ids"));
  availability->portable_authoring_available = b.Flag(li::Find(shown, "portable_authoring_available"));
  availability->execution_available = b.Flag(li::Find(shown, "execution_available"));
  availability->reason_codes = b.Texts(li::Find(shown, "reason_codes"));
  availability->implementations = RowsOf<link::P1NodeImplementationAvailabilityIn>(
      b, li::Find(shown, "implementations"),
      [&b](const li::Object *row, link::P1NodeImplementationAvailabilityIn &out) {
        out.node_id = b.Text(li::Find(row, "node_id"));
        out.engine_id = b.Text(li::Find(row, "engine_id"));
        out.implementation_id = b.Text(li::Find(row, "implementation_id"));
        out.executable_package_id = b.Text(li::Find(row, "executable_package_id"));
        out.authoring_available = b.Flag(li::Find(row, "authoring_available"));
        out.adapter_build_qualified = b.Flag(li::Find(row, "adapter_build_qualified"));
        out.binding_available = b.Flag(li::Find(row, "binding_available"));
        out.owner_port_name = b.NullableEnum<link::P1NodeOwnerPort>(li::Find(row, "owner_port_name"),
                                                                    link::EnumNamesP1NodeOwnerPort());
        out.owner_health_available = b.Flag(li::Find(row, "owner_health_available"));
        out.execution_available = b.Flag(li::Find(row, "execution_available"));
        out.implementation_identity_resolved = b.Flag(li::Find(row, "implementation_identity_resolved"));
        out.reason_codes = b.Texts(li::Find(row, "reason_codes"));
      });
  in->availability = availability;
  return in;
}

/// candidate_value_capacity: CycleOwner::AnswerCandidateCapacity's answer.
[[nodiscard]] const link::P1CandidateCapacityIn *CandidateCapacityOf(Build &b, const li::Object *answer) {
  auto *in = b.arena.Make<link::P1CandidateCapacityIn>(1U);
  const CanonicalValue *shown = li::Find(answer, "excess");
  if (shown == nullptr || shown->is_null())
    return in;
  const li::Object *excess = li::ObjectOf(shown);
  if (excess == nullptr)
    b.unmapped = true;
  auto *out = b.arena.Make<link::P1CapacityExcessIn>(1U);
  out->code = b.Text(li::Find(excess, "code"));
  out->problem = b.Enum<link::P1CapacityExcessProblem>(b.Text(li::Find(excess, "problem")),
                                                       link::EnumNamesP1CapacityExcessProblem());
  out->values = RowsOf<link::P1CapacityExcessValueIn>(
      b, li::Find(excess, "values"), [&b](const li::Object *row, link::P1CapacityExcessValueIn &value) {
        value.capacity = b.Wide(li::Find(row, "capacity"));
        value.key = b.Text(li::Find(row, "key"));
        value.limit = b.Enum<link::P1CapacityLimit>(b.Text(li::Find(row, "limit")), link::EnumNamesP1CapacityLimit());
        value.size = b.Wide(li::Find(row, "size"));
      });
  in->excess = out;
  return in;
}

/// A carried-object detach's refusals (scene_preparation.cpp:395): the owner's
/// typed error, copied whole.
[[nodiscard]] link::Seq<link::P1SceneClearRefusalIn> RefusalsOf(Build &b, link::Encoder &encoder,
                                                               const CanonicalValue *value) {
  return RowsOf<link::P1SceneClearRefusalIn>(
      b, value, [&b, &encoder](const li::Object *row, link::P1SceneClearRefusalIn &out) {
        out.resource_id = b.Text(li::Find(row, "resource_id"));
        out.error = ErrorOf(b, encoder, li::Find(row, "error"));
      });
}

/// An empty-scene clear's outcome by its `state` (scene_preparation.cpp
/// 376-751).
[[nodiscard]] link::UnionIn<link::P1SceneClearOutcome> ClearOutcomeOf(Build &b, link::Encoder &encoder,
                                                                    const li::Object *clear) {
  using link::P1SceneClearOutcome;
  const std::string_view state = b.Text(li::Find(clear, "state"));
  const CanonicalValue *remaining = li::Find(clear, "last_observed_remaining");
  const CanonicalValue *refused = li::Find(clear, "refused");
  if (state == "succeeded" || state == "partial") {
    auto *in = b.arena.Make<link::P1SceneClearDoneIn>(1U);
    in->last_observed_remaining = b.Texts(remaining);
    in->refused = RefusalsOf(b, encoder, refused);
    return {state == "succeeded" ? P1SceneClearOutcome::succeeded : P1SceneClearOutcome::partial, in};
  }
  if (state == "failed") {
    auto *in = b.arena.Make<link::P1SceneClearFailedIn>(1U);
    in->reason = b.Enum<link::P1SceneClearReason>(b.Text(li::Find(clear, "reason")),
                                                   link::EnumNamesP1SceneClearReason());
    if (const CanonicalValue *id = li::Find(clear, "resource_id"))
      in->resource_id = b.Text(id);
    if (const CanonicalValue *owner = li::Find(clear, "owner_refused"))
      in->owner_refused = b.Flag(owner);
    in->last_observed_remaining = b.Texts(remaining);
    if (refused != nullptr)
      in->refused = RefusalsOf(b, encoder, refused);
    if (const CanonicalValue *cause = li::Find(clear, "cause"); cause != nullptr && !cause->is_null())
      in->cause = CauseOf(b, encoder, cause);
    return {P1SceneClearOutcome::failed, in};
  }
  if (state == "unknown") {
    auto *in = b.arena.Make<link::P1SceneClearUnknownIn>(1U);
    in->resource_id = b.Text(li::Find(clear, "resource_id"));
    in->reason = b.Enum<link::P1SceneClearReason>(b.Text(li::Find(clear, "reason")),
                                                   link::EnumNamesP1SceneClearReason());
    // The Manager's refusal, typed: the row's ErrorCause (C18).
    in->cause = CauseOf(b, encoder, li::Find(clear, "cause"));
    in->last_observed_remaining = b.Texts(remaining);
    in->refused = RefusalsOf(b, encoder, refused);
    return {P1SceneClearOutcome::unknown, in};
  }
  if (state == "superseded") {
    auto *in = b.arena.Make<link::P1SceneClearSupersededIn>(1U);
    in->last_observed_remaining = b.Texts(remaining);
    return {P1SceneClearOutcome::superseded, in};
  }
  b.unmapped = true;
  return {};
}

/// prepare_applied_scene's result (ScenePreparation::Finish,
/// scene_preparation.cpp:569-580, 770-781): the first reply's without
/// `scene_revision` (CycleOwner::End), a replay's row keeps it.
[[nodiscard]] const link::P1ScenePreparationIn *ScenePreparationOf(Build &b, link::Encoder &encoder,
                                                                  const li::Object *result) {
  auto *in = b.arena.Make<link::P1ScenePreparationIn>(1U);
  Schema(b, result, "manyforge.program_scene_preparation.v1");
  in->schema_version = link::P1ScenePreparationSchema::v1;
  in->status = b.Enum<link::P1ScenePreparationStatus>(b.Text(li::Find(result, "status")),
                                                      link::EnumNamesP1ScenePreparationStatus());
  in->applied_record_digest = b.Nullable(li::Find(result, "applied_record_digest"));
  in->program_revision = b.Nullable(li::Find(result, "program_revision"));
  in->admission_generation = b.NullableCount(li::Find(result, "admission_generation"));
  const li::Object *prepared = li::ObjectOf(li::Find(result, "prepared_scene"));
  const std::string_view kind = li::TextOr(prepared, "schema_version");
  if (kind == "manyforge.prepared_program_scene.v1") {
    // ScenePreparation::Proof (scene_preparation.cpp:221-230).
    auto *scene = b.arena.Make<link::P1PreparedProgramSceneIn>(1U);
    scene->applied_record_digest = b.Text(li::Find(prepared, "applied_record_digest"));
    scene->program_revision = b.Text(li::Find(prepared, "program_revision"));
    scene->program_binding_id = b.Text(li::Find(prepared, "program_binding_id"));
    scene->retained_bundle_id = b.Text(li::Find(prepared, "retained_bundle_id"));
    scene->graph_revision = b.Text(li::Find(prepared, "graph_revision"));
    scene->desired_scene_digest = b.Text(li::Find(prepared, "desired_scene_digest"));
    const li::Object *identity = li::ObjectOf(li::Find(prepared, "scene_identity"));
    auto *scene_identity = b.arena.Make<link::P1SceneIdentityIn>(1U);
    scene_identity->graph_revision = b.Text(li::Find(identity, "graph_revision"));
    scene_identity->retained_bundle_id = b.Text(li::Find(identity, "retained_bundle_id"));
    scene_identity->scene_id = b.Text(li::Find(identity, "scene_id"));
    scene->scene_identity = scene_identity;
    in->prepared_scene = {link::P1PreparedScene::program_scene, scene};
  } else if (kind == "manyforge.empty_scene_clear.v1") {
    auto *clear = b.arena.Make<link::P1EmptySceneClearIn>(1U);
    clear->outcome = ClearOutcomeOf(b, encoder, prepared);
    in->prepared_scene = {link::P1PreparedScene::empty_scene_clear, clear};
  } else {
    b.unmapped = true;
  }
  if (const li::Object *revision = li::ObjectOf(li::Find(result, "scene_revision"))) {
    auto *scene_revision = b.arena.Make<link::SceneRevisionIn>(1U);
    scene_revision->content_hash = b.Text(li::Find(revision, "content_hash"));
    scene_revision->revision_id = b.Wide(li::Find(revision, "revision_id"));
    scene_revision->scene_id = b.Text(li::Find(revision, "scene_id"));
    in->scene_revision = scene_revision;
  }
  return in;
}

/// The scene preparation's own row (CycleOwner::View, I-081): its replay.
[[nodiscard]] const link::P1ScenePreparationViewIn *SceneRowOf(Build &b, link::Encoder &encoder,
                                                              const CycleOwner::Row &row) {
  auto *in = b.arena.Make<link::P1ScenePreparationViewIn>(1U);
  in->kind = b.Enum<link::P1ScenePreparationKind>(row.kind, link::EnumNamesP1ScenePreparationKind());
  if (!row.request_key.empty())
    in->request_key = std::string_view(row.request_key);
  if (row.accepted_at.has_value())
    in->accepted_at_ns = static_cast<std::int64_t>(*row.accepted_at);
  if (!row.step.empty())
    in->step = b.Enum<link::P1ScenePreparationStep>(row.step, link::EnumNamesP1ScenePreparationStep());
  if (row.result.has_value())
    in->result = ScenePreparationOf(b, encoder, &*row.result);
  if (row.finished_at.has_value()) {
    auto *end = b.arena.Make<link::P1ScenePreparationEndIn>(1U);
    end->finished_at_ns = static_cast<std::int64_t>(*row.finished_at);
    end->outcome = row.refusal.has_value() ? link::P1ScenePreparationEndOutcome::refused
                                           : link::P1ScenePreparationEndOutcome::succeeded;
    if (row.refusal.has_value())
      end->error = li::ErrorCopy(b, encoder, *row.refusal);
    in->end = end;
  }
  return in;
}

// ---------------------------------------------------------------------------
// Decoding (OD-470 (bj) 130): the generated accessors into the typed command.
// Each read keeps today's JSON view's checks: a value p1.fbs does not have
// is unreadable (`program_engine_request_invalid`); text that is not NFC
// UTF-8 and a non-finite or negative-zero number cannot be CanonicalValue
// (content_identity::CanonicalValueError, `program_runner_response_invalid`).
// ---------------------------------------------------------------------------

/// A member p1.fbs has no value for: its typed problem (OD-516 (3.1)).
class Unreadable final : public std::runtime_error {
 public:
  Unreadable(std::string path, const link::ProblemKind kind)
      : std::runtime_error(path), path_(std::move(path)), kind_(kind) {}
  [[nodiscard]] const std::string &path() const noexcept { return path_; }
  [[nodiscard]] link::ProblemKind kind() const noexcept { return kind_; }

 private:
  std::string path_;
  link::ProblemKind kind_;
};

using Texts = flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>>;

[[nodiscard]] std::string Text(const flatbuffers::String *text) {
  if (text == nullptr)
    return {};
  std::string out = text->str();
  if (!content_identity::is_utf8_nfc(out))
    throw content_identity::CanonicalValueError("a P1 text member is not NFC UTF-8");
  return out;
}
[[nodiscard]] std::optional<std::string> OptionalText(const flatbuffers::String *text) {
  return text != nullptr ? std::optional<std::string>(Text(text)) : std::nullopt;
}
[[nodiscard]] std::vector<std::string> TextList(const Texts *texts) {
  std::vector<std::string> out;
  if (texts != nullptr) {
    out.reserve(texts->size());
    for (const auto *text : *texts)
      out.push_back(Text(text));
  }
  return out;
}
template <class T>
[[nodiscard]] std::optional<T> OptionalOf(const flatbuffers::Optional<T> &value) {
  return value.has_value() ? std::optional<T>(value.value()) : std::nullopt;
}
/// A wire integer as JSON holds it (above 2^53 - 1: its decimal text).
template <class I>
[[nodiscard]] CanonicalValue Integer(const I value) {
  const auto number = static_cast<double>(value);
  if (std::fabs(number) > kMaximumSafeInteger)
    return CanonicalValue(std::to_string(value));
  return CanonicalValue(number);
}
[[nodiscard]] CanonicalValue Reals(const flatbuffers::Vector<double> *reals) {
  CanonicalValue::Array out;
  if (reals != nullptr)
    for (const double real : *reals)
      out.emplace_back(real);
  return CanonicalValue(std::move(out));
}
[[nodiscard]] Unreadable UnknownUnion(const std::string_view field, const unsigned, const std::string_view) {
  return Unreadable(std::string(field), link::ProblemKind::unsupported);
}

/// common.fbs Value: any JSON value.
[[nodiscard]] CanonicalValue Json(const link::Value &value) {
  switch (value.kind()) {
    case link::ValueKind::Null:
      return CanonicalValue();
    case link::ValueKind::Bool:
      return CanonicalValue(value.boolean());
    case link::ValueKind::Number:
      return CanonicalValue(value.number());
    case link::ValueKind::Text:
      return CanonicalValue(Text(value.text()));
    case link::ValueKind::Array: {
      CanonicalValue::Array items;
      if (value.items() != nullptr)
        for (const link::Value *item : *value.items())
          items.push_back(Json(*item));
      return CanonicalValue(std::move(items));
    }
    default: {  // Object (and any later kind, as the view reads it)
      Object members;
      if (value.members() != nullptr)
        for (const link::Member *member : *value.members())
          members.emplace_back(Text(member->name()), Json(*member->value()));
      return CanonicalValue(std::move(members));
    }
  }
}

[[nodiscard]] CanonicalValue FrameJson(const link::FrameReference &frame) {
  return CanonicalValue(Object{{"component_id", CanonicalValue(Text(frame.component_id()))},
                               {"frame_id", CanonicalValue(Text(frame.frame_id()))}});
}

/// shared.fbs StoredPose: {frame_ref {..., kind}, position_m, orientation}.
[[nodiscard]] CanonicalValue StoredPoseJson(const link::StoredPose &pose) {
  Object frame;
  switch (pose.frame_ref_type()) {
    case link::PoseFrameRef::cell_frame:
      frame.emplace_back("kind", CanonicalValue("cell_frame"));
      break;
    case link::PoseFrameRef::target_frame:
      frame.emplace_back("frame", FrameJson(*pose.frame_ref_as_target_frame()->frame()));
      frame.emplace_back("kind", CanonicalValue("target_frame"));
      break;
    case link::PoseFrameRef::scene_resource:
      frame.emplace_back("scene_resource_id",
                         CanonicalValue(Text(pose.frame_ref_as_scene_resource()->scene_resource_id())));
      frame.emplace_back("kind", CanonicalValue("scene_resource"));
      break;
    default:
      throw UnknownUnion("frame_ref", static_cast<unsigned>(pose.frame_ref_type()), "PoseFrameRef");
  }
  Object orientation;
  if (pose.orientation()->xyzw() != nullptr)
    orientation.emplace_back("xyzw", Reals(pose.orientation()->xyzw()));
  if (pose.orientation()->rpy_deg() != nullptr)
    orientation.emplace_back("rpy_deg", Reals(pose.orientation()->rpy_deg()));
  return CanonicalValue(Object{{"frame_ref", CanonicalValue(std::move(frame))},
                               {"position_m", Reals(pose.position_m())},
                               {"orientation", CanonicalValue(std::move(orientation))}});
}

/// shared.fbs ProgramValue (json_bare): the value the value store and the
/// persistent register take.
[[nodiscard]] CanonicalValue ProgramValueJson(const link::ProgramValue type, const void *value,
                                              const std::string_view field) {
  using link::ProgramValue;
  switch (type) {
    case ProgramValue::bool_value:
      return CanonicalValue(static_cast<const link::BoolValue *>(value)->value());
    case ProgramValue::int64_value:
      return Integer(static_cast<const link::Int64Value *>(value)->value());
    case ProgramValue::float64_value:
      return CanonicalValue(static_cast<const link::Float64Value *>(value)->value());
    case ProgramValue::text_value:
      return CanonicalValue(Text(static_cast<const link::TextValue *>(value)->value()));
    case ProgramValue::text_list_value: {
      CanonicalValue::Array items;
      for (std::string &text : TextList(static_cast<const link::TextListValue *>(value)->value()))
        items.emplace_back(std::move(text));
      return CanonicalValue(std::move(items));
    }
    case ProgramValue::stored_pose_value:
      return StoredPoseJson(*static_cast<const link::StoredPose *>(value));
    case ProgramValue::tcp_entry_value: {
      const auto *entry = static_cast<const link::TcpEntryReference *>(value);
      return CanonicalValue(
          Object{{"target", CanonicalValue(Object{{"component_id", CanonicalValue(Text(entry->target()->component_id()))},
                                                  {"command_target_id",
                                                   CanonicalValue(Text(entry->target()->command_target_id()))}})},
                 {"frame", FrameJson(*entry->frame())}});
    }
    default:
      throw UnknownUnion(field, static_cast<unsigned>(type), "ProgramValue");
  }
}

/// shared.fbs ProgramValue as its typed form (a manual result's output).
[[nodiscard]] link::params::ProgramValue TypedProgramValue(const link::ProgramValue type, const void *value,
                                                         const std::string_view field) {
  namespace params = link::params;
  using link::ProgramValue;
  const auto frame = [](const link::FrameReference &in) {
    return params::FrameReference{Text(in.component_id()), Text(in.frame_id())};
  };
  switch (type) {
    case ProgramValue::bool_value:
      return {params::BoolValue{static_cast<const link::BoolValue *>(value)->value()}};
    case ProgramValue::int64_value:
      return {params::Int64Value{static_cast<const link::Int64Value *>(value)->value()}};
    case ProgramValue::float64_value:
      return {params::Float64Value{static_cast<const link::Float64Value *>(value)->value()}};
    case ProgramValue::text_value:
      return {params::TextValue{Text(static_cast<const link::TextValue *>(value)->value())}};
    case ProgramValue::text_list_value:
      return {params::TextListValue{TextList(static_cast<const link::TextListValue *>(value)->value())}};
    case ProgramValue::stored_pose_value: {
      const auto &in = *static_cast<const link::StoredPose *>(value);
      params::StoredPose pose;
      switch (in.frame_ref_type()) {
        case link::PoseFrameRef::cell_frame:
          pose.frame_ref.value = params::CellFrameReference{};
          break;
        case link::PoseFrameRef::target_frame:
          pose.frame_ref.value = params::ComponentFrameReference{frame(*in.frame_ref_as_target_frame()->frame())};
          break;
        case link::PoseFrameRef::scene_resource:
          pose.frame_ref.value =
              params::SceneResourceReference{Text(in.frame_ref_as_scene_resource()->scene_resource_id())};
          break;
        default:
          throw UnknownUnion(field, static_cast<unsigned>(in.frame_ref_type()), "PoseFrameRef");
      }
      for (const double item : *in.position_m())
        static_cast<void>(pose.position_m.push_back(item));
      if (const auto *xyzw = in.orientation()->xyzw(); xyzw != nullptr) {
        pose.orientation.xyzw.emplace();
        for (const double item : *xyzw)
          static_cast<void>(pose.orientation.xyzw->push_back(item));
      }
      if (const auto *rpy = in.orientation()->rpy_deg(); rpy != nullptr) {
        pose.orientation.rpy_deg.emplace();
        for (const double item : *rpy)
          static_cast<void>(pose.orientation.rpy_deg->push_back(item));
      }
      return {std::move(pose)};
    }
    case ProgramValue::tcp_entry_value: {
      const auto *entry = static_cast<const link::TcpEntryReference *>(value);
      return {params::TcpEntryReference{
          params::TargetReference{Text(entry->target()->component_id()), Text(entry->target()->command_target_id())},
          frame(*entry->frame())}};
    }
    default:
      throw UnknownUnion(field, static_cast<unsigned>(type), "ProgramValue");
  }
}

[[nodiscard]] ManualOutcome OutcomeOf(const link::P1ManualOutcome outcome) {
  switch (outcome) {
    case link::P1ManualOutcome::succeeded:
      return ManualOutcome::kSucceeded;
    case link::P1ManualOutcome::failed:
      return ManualOutcome::kFailed;
  }
  throw Unreadable("outcome", link::ProblemKind::unsupported);
}

// --- OperationIntent (OD-470 (bl) 137): the typed intent, table by table, with
// the view's checks (an enum or union value the schema does not have is
// unreadable; a non-finite or negative-zero number, text that is not NFC
// UTF-8 and a joint named twice in `per_joint_dynamics_limits` cannot be its
// JSON form, which L1 still carries).

/// A number the JSON form can hold.
[[nodiscard]] double Real(const double value) {
  static_cast<void>(CanonicalValue(value));
  return value;
}
[[nodiscard]] std::optional<double> OptionalReal(const flatbuffers::Optional<double> &value) {
  return value.has_value() ? std::optional<double>(Real(value.value())) : std::nullopt;
}
[[nodiscard]] std::vector<double> RealList(const flatbuffers::Vector<double> *values) {
  std::vector<double> out;
  if (values != nullptr)
    for (const double value : *values)
      out.push_back(Real(value));
  return out;
}
template <class E>
[[nodiscard]] E Known(const E value, const std::string_view field, const std::string_view) {
  if (static_cast<unsigned>(value) > static_cast<unsigned>(E::MAX))
    throw Unreadable(std::string(field), link::ProblemKind::unsupported);
  return value;
}
template <class E>
[[nodiscard]] std::optional<E> OptionalKnown(const flatbuffers::Optional<E> &value, const std::string_view field,
                                             const std::string_view name) {
  return value.has_value() ? std::optional<E>(Known(value.value(), field, name)) : std::nullopt;
}

[[nodiscard]] intent::TargetReference Typed(const link::TargetReference &target) {
  return {Text(target.component_id()), Text(target.command_target_id())};
}
[[nodiscard]] intent::FrameReference Typed(const link::FrameReference &frame) {
  return {Text(frame.component_id()), Text(frame.frame_id())};
}
[[nodiscard]] intent::Pose Typed(const link::Pose &pose) {
  const link::Quaternion &q = *pose.orientation();
  const link::PositionM &p = *pose.position_m();
  return {{Real(q.w()), Real(q.x()), Real(q.y()), Real(q.z())}, {Real(p.x_m()), Real(p.y_m()), Real(p.z_m())}};
}

[[nodiscard]] intent::TcpSelector Typed(const link::TcpSelector type, const void *value, const std::string_view field) {
  switch (type) {
    case link::TcpSelector::current:
      return intent::CurrentTcp{};
    case link::TcpSelector::default_of_target:
      return intent::DefaultTcpOfTarget{Typed(*static_cast<const link::DefaultTcpOfTarget *>(value)->target())};
    case link::TcpSelector::entry: {
      const auto &entry = *static_cast<const link::TcpEntrySelector *>(value);
      return intent::TcpEntrySelector{Typed(*entry.target()), Typed(*entry.frame())};
    }
    default:
      throw UnknownUnion(field, static_cast<unsigned>(type), "TcpSelector");
  }
}

[[nodiscard]] intent::MotionReference Typed(const link::MotionReference type, const void *value,
                                            const std::string_view field) {
  switch (type) {
    case link::MotionReference::cell_frame:
      return intent::CellFrameReference{};
    case link::MotionReference::component_frame:
      return intent::ComponentFrameReference{Typed(*static_cast<const link::ComponentFrameReference *>(value)->frame())};
    case link::MotionReference::component_body: {
      const link::ComponentBodyRef &body = *static_cast<const link::ComponentBodyReference *>(value)->body();
      return intent::ComponentBodyReference{{Text(body.component_id()), Text(body.collision_body_id())}};
    }
    case link::MotionReference::scene_resource:
      return intent::SceneResourceReference{
          Text(static_cast<const link::SceneResourceReference *>(value)->scene_resource_id())};
    case link::MotionReference::runtime_object:
      return intent::RuntimeObjectReference{
          Text(static_cast<const link::RuntimeObjectReference *>(value)->runtime_object_id())};
    case link::MotionReference::pose:
      return intent::PoseReference{Typed(*static_cast<const link::PoseReference *>(value)->pose())};
    default:
      throw UnknownUnion(field, static_cast<unsigned>(type), "MotionReference");
  }
}
/// A nullable or omittable MotionReference.
[[nodiscard]] std::optional<intent::MotionReference> OptionalReference(const link::MotionReference type,
                                                                       const void *value,
                                                                       const std::string_view field) {
  if (value == nullptr)
    return std::nullopt;
  return Typed(type, value, field);
}

[[nodiscard]] intent::MotionSpec Typed(const link::MotionSpec type, const void *value, const std::string_view field) {
  switch (type) {
    case link::MotionSpec::joint_goal: {
      const auto &goal = *static_cast<const link::JointGoal *>(value);
      return intent::JointGoal{TextList(goal.joint_names()), RealList(goal.positions_rad())};
    }
    case link::MotionSpec::pose_goal: {
      const auto &goal = *static_cast<const link::PoseGoal *>(value);
      return intent::PoseGoal{Typed(*goal.goal()),
                              OptionalReal(goal.max_angular_acceleration_rad_s2()),
                              OptionalReal(goal.max_angular_speed_rad_s()),
                              OptionalReal(goal.max_linear_acceleration_mps2()),
                              OptionalReal(goal.max_rotation_step_rad()),
                              OptionalReal(goal.max_translation_step_m()),
                              OptionalKnown(goal.motion_type(), "motion_type", "PoseMotionType"),
                              OptionalKnown(goal.speed_mode(), "speed_mode", "CartesianSpeedMode")};
    }
    case link::MotionSpec::cartesian_path: {
      const auto &path = *static_cast<const link::CartesianPath *>(value);
      std::vector<intent::Pose> waypoints;
      for (const link::Pose *pose : *path.waypoints())
        waypoints.push_back(Typed(*pose));
      return intent::CartesianPath{std::move(waypoints),
                                   Real(path.max_translation_step_m()),
                                   Real(path.max_rotation_step_rad()),
                                   OptionalKnown(path.speed_mode(), "speed_mode", "CartesianSpeedMode"),
                                   Real(path.max_angular_speed_rad_s()),
                                   Real(path.max_linear_acceleration_mps2()),
                                   Real(path.max_angular_acceleration_rad_s2()),
                                   Known(path.fallback_policy(), "fallback_policy", "CartesianFallbackPolicy"),
                                   RealList(path.blend_radii_m())};
    }
    default:
      throw UnknownUnion(field, static_cast<unsigned>(type), "MotionSpec");
  }
}

[[nodiscard]] intent::CollisionRuleSelection Typed(const link::CollisionRuleSelection type, const void *value,
                                                   const std::string_view field) {
  switch (type) {
    case link::CollisionRuleSelection::component:
      return intent::CollisionRuleComponentSelection{
          Text(static_cast<const link::CollisionRuleComponentSelection *>(value)->component_id())};
    case link::CollisionRuleSelection::collision_body: {
      const auto &body = *static_cast<const link::CollisionRuleCollisionBodySelection *>(value);
      return intent::CollisionRuleCollisionBodySelection{Text(body.component_id()), Text(body.collision_body_id())};
    }
    case link::CollisionRuleSelection::link: {
      const auto &named = *static_cast<const link::CollisionRuleLinkSelection *>(value);
      return intent::CollisionRuleLinkSelection{Text(named.component_id()), Text(named.link())};
    }
    case link::CollisionRuleSelection::model_group: {
      const auto &group = *static_cast<const link::CollisionRuleModelGroupSelection *>(value);
      return intent::CollisionRuleModelGroupSelection{Text(group.component_id()), Text(group.group())};
    }
    case link::CollisionRuleSelection::attached_object: {
      const auto &attached = *static_cast<const link::CollisionRuleAttachedObjectSelection *>(value);
      return intent::CollisionRuleAttachedObjectSelection{Text(attached.component_id()),
                                                          OptionalText(attached.collision_body_role_id())};
    }
    case link::CollisionRuleSelection::scene_objects:
      return intent::CollisionRuleSceneObjectsSelection{};
    case link::CollisionRuleSelection::scene_object:
      return intent::CollisionRuleSceneObjectSelection{
          Text(static_cast<const link::CollisionRuleSceneObjectSelection *>(value)->scene_resource_id())};
    case link::CollisionRuleSelection::active_tcp_contact_bodies:
      return intent::CollisionRuleActiveTcpContactBodiesSelection{};
    default:
      throw UnknownUnion(field, static_cast<unsigned>(type), "CollisionRuleSelection");
  }
}
/// An omittable vector of CollisionRuleSelection (its types and values; the
/// verifier checked they have one size).
template <class Types, class Values>
[[nodiscard]] std::optional<std::vector<intent::CollisionRuleSelection>> Selections(const Types *types,
                                                                                    const Values *values,
                                                                                    const std::string_view field) {
  if (values == nullptr)
    return std::nullopt;
  std::vector<intent::CollisionRuleSelection> out;
  for (flatbuffers::uoffset_t i = 0U; i < values->size(); ++i)
    out.push_back(Typed(static_cast<link::CollisionRuleSelection>(types->Get(i)), values->Get(i), field));
  return out;
}

[[nodiscard]] intent::CollisionRule Typed(const link::CollisionRule &rule) {
  intent::CollisionRule out;
  out.rule_id = Text(rule.rule_id());
  out.a = Selections(rule.a_type(), rule.a(), "a");
  out.b = Selections(rule.b_type(), rule.b(), "b");
  out.clearance_m = OptionalReal(rule.clearance_m());
  if (const link::CollisionContactRule *contact = rule.contact()) {
    intent::CollisionContactRule typed{OptionalReal(contact->max_penetration_m()),
                                       OptionalReal(contact->end_from_fraction()),
                                       OptionalReal(contact->max_compression_step_m()), std::nullopt};
    if (const link::CollisionSpringGroup *group = contact->spring_group())
      typed.spring_group =
          intent::CollisionSpringGroup{Text(group->component_id()), Text(group->element_id()), RealList(group->axis())};
    out.contact = std::move(typed);
  }
  if (const link::CollisionReleaseRule *release = rule.release())
    out.release = intent::CollisionReleaseRule{
        Known(release->release_evidence_mode(), "release_evidence_mode", "ContactReleaseEvidenceMode"),
        release->enforce_max_start_penetration(),
        Real(release->max_start_penetration_m()),
        Real(release->release_tolerance_m()),
        Real(release->min_release_progress_m()),
        release->require_separation_by_end(),
        release->require_strictly_decreasing_penetration(),
        release->allow_recontact()};
  return out;
}

[[nodiscard]] intent::MotionPayload Typed(const link::MotionPayload &motion) {
  intent::MotionPayload out;
  out.move_id = Text(motion.move_id());
  out.base_frame = Typed(*motion.base_frame());
  out.tcp_endpoint = Typed(motion.tcp_endpoint_type(), motion.tcp_endpoint(), "tcp_endpoint");
  const link::MotionTolerances &tolerances = *motion.tolerances();
  out.tolerances = {Real(tolerances.joint_position_tol_rad()), Real(tolerances.translation_tol_m()),
                    Real(tolerances.rotation_tol_rad())};
  const link::MotionSpeedProfile &speed = *motion.speed_profile();
  out.speed_profile = {Real(speed.velocity_scale()), Real(speed.acceleration_scale()),
                       OptionalReal(speed.max_tcp_linear_speed_mps())};
  out.timeouts = {Real(motion.timeouts()->planning_timeout_s()), Real(motion.timeouts()->execution_timeout_s())};
  out.cache_mode = Known(motion.cache_mode(), "cache_mode", "MotionCacheMode");
  if (const link::PlannerOverride *planner = motion.planner())
    out.planner = intent::PlannerOverride{OptionalKnown(planner->search(), "search", "PlannerSearch"),
                                          OptionalKnown(planner->optimize(), "optimize", "PlannerOptimize"),
                                          OptionalOf(planner->n()), OptionalReal(planner->collision_check_step_rad()),
                                          OptionalOf(planner->max_nodes())};
  out.target_mode = Known(motion.target_mode(), "target_mode", "MotionTargetMode");
  out.target_reference =
      OptionalReference(motion.target_reference_type(), motion.target_reference(), "target_reference");
  out.offset_reference =
      OptionalReference(motion.offset_reference_type(), motion.offset_reference(), "offset_reference");
  out.goal_frame_reference =
      OptionalReference(motion.goal_frame_reference_type(), motion.goal_frame_reference(), "goal_frame_reference");
  out.motion_interrupt_scopes.resize(motion.motion_interrupt_scopes()->size());
  out.motion = Typed(motion.motion_type(), motion.motion(), "motion");
  for (const link::CollisionRule *rule : *motion.collision_rules())
    out.collision_rules.push_back(Typed(*rule));
  for (const link::JointDynamicsLimitEntry *entry : *motion.per_joint_dynamics_limits()) {
    const link::JointDynamicsLimit &limit = *entry->limit();
    intent::JointDynamicsLimitEntry typed{Text(entry->joint_name()),
                                          {OptionalReal(limit.max_velocity_rad_s()),
                                           OptionalReal(limit.max_acceleration_rad_s2()),
                                           OptionalReal(limit.max_jerk_rad_s3())}};
    for (const auto &other : out.per_joint_dynamics_limits)
      if (other.joint_name == typed.joint_name)
        throw content_identity::CanonicalValueError("per_joint_dynamics_limits names a joint twice");
    out.per_joint_dynamics_limits.push_back(std::move(typed));
  }
  for (const link::RuntimeObjectBinding *binding : *motion.runtime_object_bindings())
    out.runtime_object_bindings.push_back({Text(binding->runtime_object_id()), Text(binding->scene_resource_id())});
  return out;
}

[[nodiscard]] intent::CapabilityCommandPayload Typed(const link::CapabilityCommandPayload &command) {
  if (command.command_value_type() != link::CapabilityCommandValue::gripper_position)
    throw UnknownUnion("command_value", static_cast<unsigned>(command.command_value_type()), "CapabilityCommandValue");
  const link::GripperPositionCommandValue &gripper = *command.command_value_as_gripper_position();
  intent::GripperPositionCommandValue value;
  switch (gripper.position_type()) {
    case link::CoordinatePosition::angular_rad:
      value.position = intent::AngularPosition{Real(gripper.position_as_angular_rad()->value_rad())};
      break;
    case link::CoordinatePosition::linear_m:
      value.position = intent::LinearPosition{Real(gripper.position_as_linear_m()->value_m())};
      break;
    default:
      throw UnknownUnion("position", static_cast<unsigned>(gripper.position_type()), "CoordinatePosition");
  }
  if (gripper.max_effort() != nullptr) {
    switch (gripper.max_effort_type()) {
      case link::CoordinateEffort::angular_newton_meter:
        value.max_effort = intent::AngularEffort{Real(gripper.max_effort_as_angular_newton_meter()->value_nm())};
        break;
      case link::CoordinateEffort::linear_newton:
        value.max_effort = intent::LinearEffort{Real(gripper.max_effort_as_linear_newton()->value_n())};
        break;
      default:
        throw UnknownUnion("max_effort", static_cast<unsigned>(gripper.max_effort_type()), "CoordinateEffort");
    }
  }
  intent::CapabilityCommandPayload out;
  out.command_schema_id = Text(command.command_schema_id());
  out.command_schema_revision = Text(command.command_schema_revision());
  out.command_value = std::move(value);
  out.completion_timeout_s = Real(command.completion_timeout_s());
  for (const link::CommandOption *option : *command.caller_options())
    out.caller_options.push_back(
        {Text(option->option_id()), OptionalOf(option->value_bool()), OptionalReal(option->value_s())});
  return out;
}

[[nodiscard]] intent::OperationPayload Typed(const link::OperationPayload type, const void *value,
                                             const std::string_view field) {
  switch (type) {
    case link::OperationPayload::motion:
      return Typed(*static_cast<const link::MotionPayload *>(value));
    case link::OperationPayload::capability_command:
      return Typed(*static_cast<const link::CapabilityCommandPayload *>(value));
    case link::OperationPayload::set_tcp: {
      const auto &tcp = *static_cast<const link::SetTcpPayload *>(value);
      return intent::SetTcpPayload{Typed(tcp.tcp_type(), tcp.tcp(), "tcp")};
    }
    default:
      throw UnknownUnion(field, static_cast<unsigned>(type), "OperationPayload");
  }
}

[[nodiscard]] intent::OperationIntent Typed(const link::OperationIntent &operation) {
  intent::OperationIntent out;
  out.request_context = {Text(operation.request_context()->request_key()),
                         Text(operation.request_context()->source_label())};
  out.program_revision = Text(operation.program_revision());
  out.program_binding_id = Text(operation.program_binding_id());
  out.program_run_id = OptionalOf(operation.program_run_id());
  out.expected_graph_revision = Text(operation.expected_graph_revision());
  out.expected_retained_bundle_id = Text(operation.expected_retained_bundle_id());
  if (const link::SceneRevision *scene = operation.expected_scene_revision())
    out.expected_scene_revision =
        intent::SceneRevision{Text(scene->content_hash()), scene->revision_id(), Text(scene->scene_id())};
  for (const link::OperationIntentParticipant *participant : *operation.participants()) {
    intent::OperationIntentParticipant typed;
    typed.target = Typed(*participant->target());
    typed.required_capability_id = Text(participant->required_capability_id());
    if (const link::ActionSpan *span = participant->action_span())
      typed.action_span = intent::ActionSpan{Known(span->action_source(), "action_source", "ActionSource"),
                                             Text(span->action_span_id()),
                                             OptionalOf(span->program_run_id()),
                                             OptionalText(span->node_instance_id()),
                                             OptionalText(span->node_attempt_id()),
                                             OptionalText(span->parent_node_attempt_id())};
    typed.payload = Typed(participant->payload_type(), participant->payload(), "payload");
    if (const link::NodeAddress *node = participant->execution_scope())
      typed.execution_scope = intent::NodeAddress{node->node_attempt_id(), Text(node->node_instance_id())};
    out.participants.push_back(std::move(typed));
  }
  if (const link::ManualProgramHandoverContext *context = operation.manual_handover())
    out.manual_handover =
        intent::ManualProgramHandoverContext{context->program_run_id(), context->claim_generation(),
                                             context->hold_revision()};
  return out;
}

/// A scoped command's runs: the path's and the body's.
struct Scope {
  std::uint64_t path{};
  std::uint64_t body{};
};

}  // namespace

std::variant<OperatorCommand, TypedError> DecodeOperatorCommand(const P1Command command, const void *table) {
  OperatorCommand out;
  out.kind = command;
  std::optional<Scope> scope;
  try {
    switch (command) {
      case P1Command::start_run: {
        const auto &r = *static_cast<const link::P1StartRunRequest *>(table);
        out.request = StartRunRequest{Text(r.request_key()),
                                      Text(r.source_label()),
                                      Text(r.scenario_id()),
                                      Text(r.source_document_digest()),
                                      Text(r.expected_applied_record_digest()),
                                      Text(r.draft_program_revision())};
        break;
      }
      case P1Command::reset_cycle: {
        const auto &r = *static_cast<const link::P1ResetCycleRequest *>(table);
        out.request = ResetCycleRequest{Text(r.request_key()),
                                        Text(r.source_label()),
                                        r.reload_initial_scene(),
                                        r.reset_robot_position(),
                                        r.reset_stored_values(),
                                        OptionalOf(r.program_run_id()),
                                        r.expected_cycle_generation(),
                                        OptionalOf(r.expected_claim_generation()),
                                        OptionalText(r.terminal_reference()),
                                        OptionalText(r.settlement_evidence_digest())};
        break;
      }
      case P1Command::apply_recovery_action: {
        const auto &r = *static_cast<const link::P1RecoveryActionRequest *>(table);
        out.request = RecoveryActionRequest{Text(r.request_key()), Text(r.source_label()),
                                            Text(r.offer_id()),    r.offer_revision(),
                                            Text(r.action_id()),   OptionalText(r.reason())};
        break;
      }
      case P1Command::prepare_applied_scene: {
        const auto &r = *static_cast<const link::P1ScenePreparationRequest *>(table);
        out.request = ScenePreparationRequest{OptionalText(r.request_key()),
                                              Text(r.source_label()),
                                              r.clear_empty_scene(),
                                              OptionalText(r.expected_applied_record_digest()),
                                              r.expected_admission_generation(),
                                              OptionalOf(r.expected_publication_generation())};
        break;
      }
      case P1Command::set_persistent_value: {
        const auto &r = *static_cast<const link::P1PersistentValueSetRequest *>(table);
        out.request = PersistentEditRequest{Text(r.request_key()),
                                            Text(r.source_label()),
                                            Text(r.project_path()),
                                            Text(r.key()),
                                            Text(r.expected_program_revision()),
                                            OptionalOf(r.program_run_id()),
                                            OptionalOf(r.expected_run_revision()),
                                            ProgramValueJson(r.value_type(), r.value(), "value")};
        break;
      }
      case P1Command::reset_persistent_value: {
        const auto &r = *static_cast<const link::P1PersistentValueResetRequest *>(table);
        out.request = PersistentEditRequest{Text(r.request_key()),
                                            Text(r.source_label()),
                                            Text(r.project_path()),
                                            Text(r.key()),
                                            Text(r.expected_program_revision()),
                                            OptionalOf(r.program_run_id()),
                                            OptionalOf(r.expected_run_revision()),
                                            std::nullopt};
        break;
      }
      case P1Command::clear_persistent_values: {
        const auto &r = *static_cast<const link::P1PersistentValuesClearRequest *>(table);
        PersistentEditRequest clear;
        clear.request_key = Text(r.request_key());
        clear.source_label = Text(r.source_label());
        clear.project_path = Text(r.project_path());
        out.request = std::move(clear);
        break;
      }
      case P1Command::reconcile_persistent_values:
        out.request = std::monostate{};
        break;
      case P1Command::resume_motion:
      case P1Command::start_motion: {
        const auto &r = *static_cast<const link::P1SelectionReleaseRequest *>(table);
        const auto &b = *r.body();
        scope = Scope{r.program_run_id(), b.program_run_id()};
        out.request = SelectionReleaseRequest{Text(b.request_key()),     Text(b.source_label()),
                                              OptionalText(b.reason()),  TextList(b.group_ids()),
                                              b.expected_hold_revision(), std::nullopt};
        break;
      }
      case P1Command::resume_halt: {
        const auto &r = *static_cast<const link::P1ResumeHaltRequest *>(table);
        const auto &b = *r.body();
        scope = Scope{r.program_run_id(), b.program_run_id()};
        // OD-498 (d): the reason's one bound is the schema's (p1.fbs
        // P1ResumeHaltBody.reason, the audit's P2AuditHaltResumed.reason).
        if (b.reason() != nullptr && b.reason()->size() > catalog::kTextBytes)
          return TypedError::Make(codes::kProgramSelectionInvalid, ErrorReason::reason_text_invalid);
        out.request = ResumeHaltRequest{Text(b.request_key()), Text(b.source_label()), b.expected_run_revision(),
                                        OptionalText(b.reason())};
        break;
      }
      case P1Command::prepare_manual_handover: {
        const auto &r = *static_cast<const link::P1ManualHandoverRequest *>(table);
        const auto &b = *r.body();
        scope = Scope{r.program_run_id(), b.program_run_id()};
        out.request = ManualHandoverRequest{Text(b.request_key()), Text(b.source_label()),
                                            b.expected_run_revision(), OptionalText(b.reason()),
                                            Typed(*b.operation())};
        break;
      }
      case P1Command::write_runtime_blackboard: {
        const auto &r = *static_cast<const link::P1BlackboardWriteRequest *>(table);
        const auto &b = *r.body();
        scope = Scope{r.program_run_id(), b.program_run_id()};
        out.request = BlackboardWriteRequest{Text(b.request_key()), Text(b.source_label()),
                                             b.expected_run_revision(), Text(b.key()),
                                             ProgramValueJson(b.value_type(), b.value(), "value")};
        break;
      }
      case P1Command::stage_manual_result: {
        const auto &r = *static_cast<const link::P1ManualResultRequest *>(table);
        const auto &b = *r.body();
        scope = Scope{r.program_run_id(), b.program_run_id()};
        std::optional<link::params::ProgramValue> output;
        if (b.output() != nullptr)
          output = TypedProgramValue(b.output_type(), b.output(), "output");
        out.request = ManualResultRequest{Text(b.request_key()),      Text(b.source_label()),
                                          b.expected_run_revision(),  Text(b.node_instance_id()),
                                          b.node_attempt_id(),        OutcomeOf(b.outcome()),
                                          std::move(output)};
        break;
      }
      case P1Command::preview_node_correction: {
        const auto &r = *static_cast<const link::P1NodePreviewRequest *>(table);
        const auto &b = *r.body();
        scope = Scope{r.program_run_id(), b.program_run_id()};
        if (b.schema_version() != link::P1NodePreviewRequestSchema::v2)
          throw Unreadable("schema_version", link::ProblemKind::unsupported);
        NodePreviewRequest preview{Text(b.request_key()),        b.program_run_id(),
                                   Text(b.program_revision()),   Text(b.program_binding_id()),
                                   Text(b.node_instance_id()),   b.node_attempt_id(),
                                   {}};
        for (const link::P1ProposedInput *input : *b.proposed_inputs())
          preview.proposed.push_back(ProposedInput{Text(input->path()), Json(*input->value())});
        out.request = std::move(preview);
        break;
      }
      case P1Command::node_availability: {
        const auto &applied = *static_cast<const link::P1NodeAvailabilityRequest *>(table)->applied();
        out.request = NodeAvailabilityRequest{Text(applied.graph_revision()),
                                              Text(applied.node_environment_digest()),
                                              Text(applied.program_binding_id()),
                                              Text(applied.program_revision()),
                                              Text(applied.retained_bundle_id()),
                                              Text(applied.scenario_id()),
                                              Text(applied.source()->record_digest())};
        break;
      }
      case P1Command::candidate_value_capacity: {
        const auto &r = *static_cast<const link::P1CandidateCapacityRequest *>(table);
        CandidateCapacityRequest capacity;
        if (const link::ValueCapacitySetting *setting = r.value_capacity()) {
          capacity.text_bytes = OptionalOf(setting->text_bytes());
          capacity.list_items = OptionalOf(setting->list_items());
        }
        capacity.persistent_keys = TextList(r.persistent_keys());
        out.request = std::move(capacity);
        break;
      }
      default:
        return CommandUnknown(link::EnumNameP1Command(command));
    }
  } catch (const Unreadable &invalid) {
    // OD-470 (s): a member the engine cannot read is a malformed request, its
    // path and kind typed.
    return Malformed(invalid.path(), invalid.kind());
  } catch (const content_identity::CanonicalValueError &) {
    return ResponseInvalid();
  }
  if (scope.has_value()) {
    const auto path = SafeInteger(scope->path);
    if (!path.has_value())
      return Malformed("request", link::ProblemKind::wrong_type);
    const auto named = SafeInteger(scope->body);
    if (!named.has_value())
      return Malformed("program_run_id", link::ProblemKind::missing);
    if (*named != *path) {
      const link::ValidationProblemIn problem{"program_run_id", link::ProblemKind::mismatch, {}, {}};
      link::ErrorDetailsValidationProblemIn details;
      details.problem = &problem;
      return TypedError::Encode(codes::kProgramRunPathInvalid, details);
    }
    out.program_run_id = *path;
  }
  const std::string key = std::visit(
      [](const auto &members) -> std::string {
        if constexpr (requires { members.request_key.value_or(std::string()); })
          return members.request_key.value_or(std::string());
        else if constexpr (requires { members.request_key; })
          return members.request_key;
        else
          return {};
      },
      out.request);
  if (!key.empty())
    out.request_key = key;
  return out;
}

ProgramCommandPort::ProgramCommandPort(const int listener, EventLoop &loop, const CommandFence &fence,
                                       PublicationFaultLatch &latch, const StatusSequence &status,
                                       SurfaceFacts facts, CurrentValues values, LogSink &log)
    : listener_(listener),
      loop_(loop),
      fence_(fence),
      latch_(latch),
      status_(status),
      facts_(std::move(facts)),
      values_(std::move(values)),
      log_(log),
      encoder_(catalog::kP1ReplyAnswerBytes, catalog::kP1ReplyAnswerOffsets,
               catalog::kP1ReplyReservedUpFront) {
  // N2: one request in progress, at most the request bound (markers are read
  // apart, packet_framing.hpp); kept across connections.
  message_.reserve(catalog::kP1RequestRequestBytes);
  loop_.AddSource(*this);
}

ProgramCommandPort::~ProgramCommandPort() {
  Close();
  loop_.RemoveSource(*this);
}

void ProgramCommandPort::Close() noexcept { Drop(Cause::kClosedHere); }

void ProgramCommandPort::OnReadable(EventLoop &) {
  for (;;) {
    const int accepted = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (accepted < 0) {
      if (errno == EINTR || errno == ECONNABORTED)
        continue;
      return;  // EAGAIN: none left.
    }
    if (!private_stream::PeerIsSameUser(accepted)) {
      static_cast<void>(::close(accepted));
      continue;
    }
    if (connection_ >= 0) {
      // N8: the Manager's one connection is open; this one is no Manager's.
      static_cast<void>(::close(accepted));
      log_.Warning(codes::kProgramEngineRequestInvalid,
                   "a second Program command connection was closed: the Manager's is open");
      continue;
    }
    Open(accepted);
  }
}

void ProgramCommandPort::Open(const int connection) {
  connection_ = connection;
  greeted_ = false;
  over_ = false;
  message_.clear();
  // OD-470 (bj) 132: the connection's one buffer of kept replies, allocated
  // at link open (not zeroed: its pages are taken as replies are kept) and
  // released with the link.
  pending_.Open(catalog::kP1ReplyAnswerBytes);
  const std::size_t capacity =
      private_stream::AtomicResponseCapacity(connection_, catalog::kP1ReplyAnswerBytes);
  packet_size_ = private_stream::PacketSize(capacity);
  loop_.AddSource(source_);
  if (capacity == 0U) {
    Drop(Cause::kPeerClosed);
    return;
  }
  // The engine's Hello first (OD-470 (j)).
  link::HelloIn hello;
  hello.role = link::Role::program_runner;
  hello.application_start_id = facts_.application_start_id;
  hello.schema_version = catalog::kP1ReplySchemaVersion;
  link::P1ReplyIn root;
  root.message = {link::P1ReplyMessage::hello, &hello};
  encoder_.Begin();
  Send(encoder_.Finish(link::Encode(encoder_, root), link::P1ReplyIdentifier()));
}

void ProgramCommandPort::Connection::OnReadable(EventLoop &) { port_.Read(); }
void ProgramCommandPort::Connection::OnWritable(EventLoop &) { port_.Write(); }

void ProgramCommandPort::Read() {
  const std::size_t limit = catalog::kP1RequestRequestBytes;
  while (connection_ >= 0) {
    // SEQPACKET: the next packet's real length (0 at the peer's end) and its
    // first byte.
    char first = 0;
    const auto size = ::recv(connection_, &first, sizeof(first), MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
    if (size < 0) {
      const int failure = errno;
      if (failure == EINTR)
        continue;
      if (failure == EAGAIN || failure == EWOULDBLOCK)
        return;  // The rest of the message at a later round.
      Drop(failure == ECONNRESET ? Cause::kPeerClosed : Cause::kReceiveFailed, nullptr, std::strerror(failure));
      return;
    }
    if (size == 0) {
      Drop(Cause::kPeerClosed);
      return;
    }
    if (first != private_stream::kMorePacket && first != private_stream::kLastPacket) {
      // A packet without a valid marker (packet_framing.hpp): the Manager
      // broke the framing; dequeue it and end the connection.
      static_cast<void>(::recv(connection_, &first, sizeof(first), MSG_TRUNC | MSG_DONTWAIT));
      Drop(Cause::kReceiveFailed);
      return;
    }
    const bool continued = first == private_stream::kMorePacket;
    const auto bytes = static_cast<std::size_t>(size) - 1U;
    if (over_ || bytes > limit - std::min(limit, message_.size())) {
      over_ = true;
      // A one-byte read with MSG_TRUNC dequeues the whole packet.
      if (::recv(connection_, &first, sizeof(first), MSG_TRUNC | MSG_DONTWAIT) < 0) {
        Drop(Cause::kReceiveFailed, nullptr, std::strerror(errno));
        return;
      }
    } else {
      const std::size_t offset = message_.size();
      message_.resize(offset + bytes);  // Within the reserved bound.
      iovec pieces[2]{{&first, 1U}, {message_.data() + offset, bytes}};
      msghdr packet{};
      packet.msg_iov = pieces;
      packet.msg_iovlen = 2;
      if (::recvmsg(connection_, &packet, MSG_DONTWAIT) != size) {
        Drop(Cause::kReceiveFailed);
        return;
      }
    }
    if (continued)
      continue;
    Handle();
    message_.clear();  // Keeps its reserved room.
    return;            // One message per round.
  }
}

void ProgramCommandPort::Handle() {
  if (over_) {
    over_ = false;
    // Today's refusal of a request over the bound (program_link.cpp:327-331);
    // the request cannot be named, so it ends the connection.
    SendErrorFrame(TypedError::Make(codes::kProgramRunnerRequestBodyOversized, std::nullopt,
                                    {.producer = kEngineProducer}));
    return;
  }
  const auto *data = reinterpret_cast<const std::uint8_t *>(message_.data());
  flatbuffers::Verifier::Options options;
  options.max_depth = catalog::kP1RequestVerifierMaxDepth;
  options.max_tables = catalog::kP1RequestVerifierMaxTables;
  flatbuffers::Verifier verifier(data, message_.size(), options);
  if (!link::VerifyP1RequestBuffer(verifier)) {
    SendErrorFrame(RequestInvalid(ErrorReason::frame_not_verified));
    return;
  }
  const link::P1Request *root = link::GetP1Request(data);
  if (const link::ErrorFrame *peer = root->message_as_error()) {
    // The Manager's own typed error (C18): the link's error, kept as cause.
    const TypedError refused = TypedError::Of(message_, *peer->error());
    Drop(Cause::kPeerError, &refused);
    return;
  }
  if (!greeted_) {
    const link::Hello *hello = root->message_as_hello();
    if (hello == nullptr || hello->role() != link::Role::manager) {
      SendErrorFrame(RequestInvalid(ErrorReason::first_frame_not_hello));
      return;
    }
    if (hello->schema_version() != catalog::kP1RequestSchemaVersion) {
      link::ErrorDetailsLinkVersionIn details;
      details.expected = static_cast<std::int64_t>(catalog::kP1RequestSchemaVersion);
      details.received = static_cast<std::int64_t>(hello->schema_version());
      SendErrorFrame(TypedError::Encode(codes::kLinkSchemaVersionMismatch, details, {.producer = kEngineProducer}));
      return;
    }
    greeted_ = true;
    return;
  }
  const link::P1RequestFrame *frame = root->message_as_request();
  if (frame == nullptr) {
    // A reply could not name it (p1.fbs P1RequestFrame.request_id).
    SendErrorFrame(RequestInvalid(ErrorReason::frame_after_hello));
    return;
  }
  if (frame->request_id() == nullptr) {
    SendErrorFrame(RequestInvalid(ErrorReason::request_shape_invalid));
    return;
  }
  const P1ReplyTag tag{frame->request_id()->slot(), frame->request_type(),
                       frame->request_id()->generation()};
  if (static_cast<std::size_t>(tag.slot) >= kP1Slots) {
    // p1.fbs P1RequestId.slot: < 64, the Manager's fixed relay workers.
    ReplyRefusal(tag, Malformed("request_id.slot", link::ProblemKind::out_of_range));
    return;
  }
  Dispatch(tag, frame->request());
}

void ProgramCommandPort::Dispatch(const P1ReplyTag &tag, const void *request) {
  using K = Route::Kind;
  const Route route = RouteOf(tag.command);
  const std::string_view name = link::EnumNameP1Command(tag.command);
  switch (route.kind) {
    case K::kUnknown:
      ReplyRefusal(tag, CommandUnknown(name));
      return;
    case K::kHealth:
      ReplyHealth(tag);
      return;
    case K::kDiagnosticHealth:
      ReplyDiagnosticHealth(tag);
      return;
    case K::kManager:
      ReplyRefusal(tag, Malformed("command", link::ProblemKind::not_allowed));
      return;
    case K::kBlackboard:
    case K::kStoredValues:
    case K::kCommand:
      break;
  }
  if (route.kind != K::kCommand) {
    try {
      // OD-470 (w): answered fresh on the loop from the cycle owner's values
      // (today: from the last published ones, engine_surface.cpp:546-580).
      const CanonicalValue values(values_());
      li::Arena arena(kInputBlockBytes);
      encoder_.Begin();  // before the views (ReplyAnswer)
      Build b(arena);
      if (route.kind == K::kBlackboard) {
        const auto run = SafeInteger(static_cast<const link::P1RunRead *>(request)->program_run_id());
        if (!run.has_value()) {
          ReplyRefusal(tag, Malformed("program_run_id", link::ProblemKind::wrong_type));
          return;
        }
        const CanonicalValue *view = Find(values, "runtime_blackboard");
        const auto named = view != nullptr ? SafeInteger(Find(*view, "program_run_id")) : std::nullopt;
        if (named != run) {
          link::ErrorDetailsProgramRunIn details;
          details.program_run_id = *run;
          ReplyRefusal(tag, TypedError::Encode(codes::kProgramRunNotFound, ErrorReason::run_holds_no_values,
                                               details));
          return;
        }
        const auto *blackboard = BlackboardOf(b, li::ObjectOf(view));
        ReplyAnswer(tag, P1Answer::runtime_blackboard_values, *blackboard, b.unmapped);
        return;
      }
      const CanonicalValue *view = Find(values, "persistent_values");
      if (view == nullptr || view->is_null()) {
        const CanonicalValue *configured = Find(values, "persistent_register_configured");
        if (configured != nullptr && configured->is_bool() && !configured->as_bool()) {
          ReplyRefusal(tag, TypedError::Make(codes::kPersistentKeyRegisterUnavailable));
          return;
        }
        ReplyRefusal(tag, TypedError::Make(codes::kPersistentKeyActivationUnavailable));
        return;
      }
      const auto *persistent = PersistentValuesOf(b, encoder_, li::ObjectOf(view));
      ReplyAnswer(tag, P1Answer::persistent_values, *persistent, b.unmapped);
    } catch (const std::exception &) {
      ReplyRefusal(tag, ResponseInvalid());
    }
    return;
  }
  // OD-470 (bj) 130: the typed command (its unreadable members and its
  // scoped checks refused first), then the fence, then its key.
  auto decoded = DecodeOperatorCommand(tag.command, request);
  if (const auto *refusal = std::get_if<TypedError>(&decoded)) {
    ReplyRefusal(tag, *refusal);
    return;
  }
  OperatorCommand posted = std::move(std::get<OperatorCommand>(decoded));
  if (auto refusal = fence_.Refusal()) {
    ReplyRefusal(tag, *refusal);
    return;
  }
  if (route.keyed && !posted.request_key.has_value()) {
    ReplyRefusal(tag, TypedError::Make(codes::kRequestKeyRequired));
    return;
  }
  requests_[tag.slot] = tag;
  posted.reply_id = tag.slot;
  // A failure in the loop's handling is the engine's internal error
  // (EventLoop::RunUntil), not this request's.
  loop_.OperatorCommandArrived(std::move(posted));
}

// ---------------------------------------------------------------------------
// Replies.
// ---------------------------------------------------------------------------

void ProgramCommandPort::Accepted(const std::uint64_t reply_id, const CycleOwner::Row &row) {
  if (connection_ < 0)
    return;
  const P1ReplyTag tag = requests_[reply_id];
  li::Arena arena(kInputBlockBytes);
  encoder_.Begin();  // before the views (ReplyAnswer)
  Build b(arena);
  // engine_surface.cpp:380-385; a resent scene preparation's row is its
  // replay (I-081). The scene preparation's row has its own form
  // (CycleOwner::View), every other row P2's (one encoder, status_stream.cpp):
  // a row of the other form is not this reply's (unmapped, as the view
  // refused it).
  if (tag.command == P1Command::prepare_applied_scene) {
    link::P1ScenePreparationReplayIn replay;
    replay.schema_version = link::P1CommandReplySchema::v1;
    replay.command = SceneRowOf(b, encoder_, row);
    ReplyAnswer(tag, P1Answer::scene_preparation_replay, replay, b.unmapped);
    return;
  }
  auto *command = b.arena.Make<link::P2RunnerCommandRowIn>(1U);
  li::RunnerCommandRow(b, encoder_, row, *command);
  if (row.kind == "prepare_applied_scene")
    b.unmapped = true;
  link::P1CommandReplyIn reply;
  reply.schema_version = link::P1CommandReplySchema::v1;
  reply.command = command;
  ReplyAnswer(tag, P1Answer::command_reply, reply, b.unmapped);
}

void ProgramCommandPort::Refused(const std::uint64_t reply_id, TypedError refusal) {
  if (connection_ < 0)
    return;
  ReplyRefusal(requests_[reply_id], refusal);
}

void ProgramCommandPort::Answered(const std::uint64_t reply_id, CanonicalValue value) {
  if (connection_ < 0)
    return;
  const P1ReplyTag tag = requests_[reply_id];
  li::Arena arena(kInputBlockBytes);
  encoder_.Begin();  // before the views (ReplyAnswer)
  Build b(arena);
  const li::Object *answer = li::ObjectOf(&value);
  // The answer by its request's command.
  switch (tag.command) {
    case P1Command::node_availability: {
      const auto *in = NodeAvailabilityOf(b, answer);
      ReplyAnswer(tag, P1Answer::node_availability, *in, b.unmapped);
      return;
    }
    case P1Command::prepare_applied_scene: {
      const auto *in = ScenePreparationOf(b, encoder_, answer);
      ReplyAnswer(tag, P1Answer::scene_preparation, *in, b.unmapped);
      return;
    }
    case P1Command::candidate_value_capacity: {
      const auto *in = CandidateCapacityOf(b, answer);
      ReplyAnswer(tag, P1Answer::candidate_value_capacity, *in, b.unmapped);
      return;
    }
    default:
      ReplyRefusal(tag, ResponseInvalid());
      return;
  }
}

void ProgramCommandPort::Previewed(const std::uint64_t reply_id, NodePreviewReply reply) {
  if (connection_ < 0)
    return;
  ReplyPreview(requests_[reply_id], reply);
}

void ProgramCommandPort::ReplyHealth(const P1ReplyTag &tag) {
  // engine_surface.cpp:426-437 (v3).
  link::P1HealthIn health;
  health.schema_version = link::P1HealthSchema::v3;
  health.owner_id = link::P2OwnerId::program_runner;
  health.application_start_id = facts_.application_start_id;
  health.started = true;
  health.closed = false;
  encoder_.Begin();
  SendReply(tag, true, P1Answer::health, link::Encode(encoder_, health).Union());
}

void ProgramCommandPort::ReplyDiagnosticHealth(const P1ReplyTag &tag) {
  // engine_surface.cpp:134-145, 439-448 (v3, OD-455).
  const DeliveryHealth records = facts_.record_health ? facts_.record_health() : DeliveryHealth{};
  const DeliveryHealth attempts = facts_.attempt_health ? facts_.attempt_health() : DeliveryHealth{};
  const std::string records_lost = std::to_string(records.lost_count);
  const std::string records_sent = std::to_string(records.sent_count);
  const std::string attempts_lost = std::to_string(attempts.lost_count);
  const std::string attempts_sent = std::to_string(attempts.sent_count);
  const auto delivery = [](const DeliveryHealth &health, const std::string &lost, const std::string &sent) {
    link::P1DeliveryHealthIn in;
    in.delivery_failed = health.delivery_failed;
    in.lost_count = lost;
    in.enqueued_count = Count(health.enqueued_count);
    in.sent_count = sent;
    in.capacity = Count(health.capacity);
    in.closed = health.closed;
    return in;
  };
  const link::P1DeliveryHealthIn record_delivery = delivery(records, records_lost, records_sent);
  const link::P1DeliveryHealthIn attempt_delivery = delivery(attempts, attempts_lost, attempts_sent);
  link::P1NodeAttemptHealthIn node_attempts;
  node_attempts.schema_version = link::P1NodeAttemptHealthSchema::v1;
  node_attempts.delivery = &attempt_delivery;
  link::P1DiagnosticHealthIn diagnostic;
  diagnostic.schema_version = link::P1DiagnosticHealthSchema::v3;
  diagnostic.records = &record_delivery;
  diagnostic.node_attempts = &node_attempts;
  encoder_.Begin();
  SendReply(tag, true, P1Answer::diagnostic_health, link::Encode(encoder_, diagnostic).Union());
}

template <class In>
void ProgramCommandPort::ReplyAnswer(const P1ReplyTag &tag, const P1Answer arm, const In &in, const bool unmapped) {
  if (!unmapped) {
    // The message was begun before its views were made (a typed error's
    // details are copied into it, link_input.hpp CycleError).
    const auto payload = link::Encode(encoder_, in);
    if (!encoder_.failed()) {
      SendReply(tag, true, arm, payload.Union());
      return;
    }
  }
  // Not encodable: today's answer (engine_surface.cpp:665-679).
  ReplyRefusal(tag, ResponseInvalid());
}

void ProgramCommandPort::ReplyPreview(const P1ReplyTag &tag, const NodePreviewReply &reply) {
  // run_starter.cpp PreviewNodeCorrection, and CycleOwner::StartNodePreview's
  // deployment check (target null and no operation, `unavailable_reason`);
  // its OperationIntent typed (OD-470 (bl) 137).
  li::Arena arena(kInputBlockBytes);
  encoder_.Begin();  // before the views (ReplyAnswer)
  Build b(arena);
  const li::Object *preview = &reply.members;
  Schema(b, preview, kNodePreviewIntentSchema);
  link::P1NodeCorrectionPreviewIn in;
  in.schema_version = link::P1NodePreviewIntentSchema::v3;
  in.request_key = b.Text(li::Find(preview, "request_key"));
  in.program_run_id = b.Wide(li::Find(preview, "program_run_id"));
  in.run_revision = b.Wide(li::Find(preview, "run_revision"));
  in.program_revision = b.Text(li::Find(preview, "program_revision"));
  in.program_binding_id = b.Text(li::Find(preview, "program_binding_id"));
  in.retained_bundle_id = b.Text(li::Find(preview, "retained_bundle_id"));
  in.graph_revision = b.Text(li::Find(preview, "graph_revision"));
  in.node_instance_id = b.Text(li::Find(preview, "node_instance_id"));
  in.node_attempt_id = b.Wide(li::Find(preview, "node_attempt_id"));
  in.node_id = b.Nullable(li::Find(preview, "node_id"));
  in.proposed_paths = b.Texts(li::Find(preview, "proposed_paths"));
  in.parameters_digest = b.Nullable(li::Find(preview, "parameters_digest"));
  if (const CanonicalValue *target = li::Find(preview, "target"); target != nullptr && !target->is_null())
    in.target = TargetOf(b, li::ObjectOf(target));
  link::P1PreviewUnavailableIn unavailable;
  if (const CanonicalValue *reason = li::Find(preview, "unavailable_reason");
      reason != nullptr && !reason->is_null()) {
    // run_starter.cpp:3258: `unavailable_reason.error`, the typed error. The
    // engine made it, and `producer` is required on the wire: an empty one is
    // the engine's, as ReplyRefusal names one (OD-520).
    const CanonicalValue *error = li::Find(li::ObjectOf(reason), "error");
    CanonicalValue named;
    if (li::ObjectOf(error) != nullptr && li::TextOr(li::ObjectOf(error), "producer").empty()) {
      Object members;
      members.reserve(error->as_object().size() + 1U);
      for (const auto &[name, value] : error->as_object())
        if (name != "producer")
          members.emplace_back(name, value);
      members.emplace_back("producer", CanonicalValue(std::string(kEngineProducer)));
      named = CanonicalValue(std::move(members));
      error = &named;
    }
    unavailable.error = ErrorOf(b, encoder_, error);
    in.unavailable_reason = &unavailable;
  }
  if (reply.operation.has_value())
    in.operation = &OperationIntentInOf(arena, *reply.operation);
  ReplyAnswer(tag, P1Answer::node_correction_preview, in, b.unmapped);
}

void ProgramCommandPort::ReplyRefusal(const P1ReplyTag &tag, const TypedError &refusal) {
  // engine_surface.cpp:411-424: the producer is the refuser's, else the
  // engine's. The typed error is copied whole (its code's own arm, its cause
  // and outside text). Cold path (p1.fbs).
  encoder_.Begin();
  flatbuffers::Offset<void> offset;
  if (!refusal.empty()) {
    if (refusal.producer().empty()) {
      const TypedError named = TypedError::CopyOf(refusal.error(), kEngineProducer);
      if (!named.empty())
        offset = link::Copy(encoder_, named.error()).Union();
    } else {
      offset = link::Copy(encoder_, refusal.error()).Union();
    }
  }
  if (offset.IsNull() || encoder_.failed()) {
    // Not encodable (beyond the reply bound): today's answer.
    encoder_.Begin();
    const engine_link::LinkErrorIn invalid =
        engine_link::CodeError(codes::kProgramRunnerResponseInvalid, std::nullopt, kEngineProducer);
    offset = link::Encode(encoder_, invalid).Union();
  }
  SendReply(tag, false, P1Answer::NONE, offset);
}
void ProgramCommandPort::SendReply(const P1ReplyTag &tag, const bool ok, const P1Answer arm,
                                   const flatbuffers::Offset<void> payload) {
  auto &fbb = encoder_.builder();
  const auto id = link::CreateP1RequestId(fbb, tag.slot, tag.generation);
  // M10: the last P2 message sent before this reply.
  const auto frame = link::CreateP1ReplyFrame(
      fbb, id, status_.last_sent(), ok, ok ? arm : P1Answer::NONE,
      ok ? payload : flatbuffers::Offset<void>(),
      ok ? flatbuffers::Offset<link::LinkError>() : flatbuffers::Offset<link::LinkError>(payload.o));
  const auto root = link::CreateP1Reply(fbb, link::P1ReplyMessage::reply, frame.Union());
  Send(encoder_.Finish(root, link::P1ReplyIdentifier()));
}

void ProgramCommandPort::SendErrorFrame(const TypedError &error) noexcept {
  // The refusal as the engine's error frame, its typed error copied whole.
  link::ErrorFrameIn frame;
  link::LinkErrorIn in;
  link::P1ReplyIn root;
  encoder_.Begin();
  in.built = link::Copy(encoder_, error.error());
  frame.error = &in;
  root.message = {link::P1ReplyMessage::error, &frame};
  Send(encoder_.Finish(link::Encode(encoder_, root), link::P1ReplyIdentifier()));
  Drop(Cause::kViolation);
}

void ProgramCommandPort::Send(const std::span<const std::uint8_t> bytes) noexcept {
  if (connection_ < 0)
    return;
  if (bytes.empty()) {
    Drop(Cause::kViolation);
    return;
  }
  // OD-470 (bj) 132: behind the kept replies (E5).
  const bool watched = !pending_.empty();
  Sent(pending_.Send(connection_, packet_size_, bytes), watched);
}

void ProgramCommandPort::Write() noexcept {
  if (connection_ >= 0 && !pending_.empty())
    Sent(pending_.Flush(connection_, packet_size_), true);
}

void ProgramCommandPort::Sent(const PendingSends::Outcome outcome, const bool watched) noexcept {
  switch (outcome) {
    case PendingSends::Outcome::kSent:
      if (watched)
        loop_.WatchWritable(source_, false);
      return;
    case PendingSends::Outcome::kKept:
      if (!watched)
        loop_.WatchWritable(source_, true);
      return;
    case PendingSends::Outcome::kNoRoom:
      // No room left: the Manager stopped reading (components never stall,
      // OD-470 (w)).
      Drop(Cause::kPeerStoppedReading);
      return;
    case PendingSends::Outcome::kFailed:
      Drop(Cause::kPeerClosed, nullptr, std::strerror(pending_.error()));  // The Manager is gone.
      return;
  }
}

void ProgramCommandPort::Drop(const Cause cause, const TypedError *peer,
                              const std::string_view external_text) noexcept {
  if (connection_ < 0)
    return;
  loop_.RemoveSource(source_);
  static_cast<void>(::shutdown(connection_, SHUT_RDWR));
  static_cast<void>(::close(connection_));
  connection_ = -1;
  over_ = false;
  greeted_ = false;
  // What was kept goes with the connection (leaving the epoll set ended its
  // writability watch).
  pending_.Close();
  if (cause == Cause::kClosedHere)
    return;
  // OD-517 E-5: the link's connection-lost error, the close cause its reason,
  // the Manager's error frame (when it sent one) the cause, and only the
  // operating system's text the outside text.
  ErrorParts parts;
  parts.producer = kEngineProducer;
  parts.external_text = external_text;
  if (peer != nullptr)
    parts.cause = &peer->error();
  const TypedError lost = TypedError::Make(codes::kManagerConnectionLost, engine_link::CloseCauseReason(cause), parts);
  log_.Warning(codes::kManagerConnectionLost, ErrorJson(lost));
  // OD-470 (bd) (wave 4): a lost P1 connection is the Manager link's fault,
  // as L2's (decision 99).
  latch_.LatchLinkFault(LinkId::kManager, lost);
}

}  // namespace manyforge::program_engine
