#include "execution_host_commands.hpp"
#include "cell_admission_command_codec.hpp"
#include "execution_host_posix.hpp"
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_core/collision_rule_codec.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_ros2_control_execution/signal_recorder.hpp>
#include <algorithm>
#include <cmath>
#include <charconv>
#include <limits>

namespace manyforge::roboplan_backend::host_detail {

// ===========================================================================
// JSON readers (the Manager's scene replies, the authored Program, this
// host's own reply values)

/// The JSON readers' typed problems (OD-516 (3.1), OD-518 D1): the path is
/// the field's path, so a decoder refusal reaches the boundary as a problem
/// with no rendered text.
[[noreturn]] void RefuseField(const std::string &path, const core::ProblemKind kind) {
  throw core::ProblemError(path, kind);
}

void RequireExactObjectSize(const CanonicalValue &value, std::size_t size,
                            std::string_view label) {
  if (!value.is_object() || value.as_object().size() != size)
    RefuseField(std::string(label), core::ProblemKind::unknown_member);
}

const CanonicalValue &Member(const CanonicalValue &root,
                             std::string_view name) {
  const auto *value = root.find_object_member(name);
  if (value == nullptr) RefuseField("command." + std::string(name), core::ProblemKind::missing);
  return *value;
}

std::string Text(const CanonicalValue &root, std::string_view name,
                 bool allow_empty) {
  const auto *value = std::get_if<std::string>(&Member(root, name).storage());
  if (value == nullptr || (!allow_empty && value->empty()) ||
      value->size() > kMaximumIdentityBytes)
    RefuseField("command." + std::string(name), core::ProblemKind::invalid_value);
  return *value;
}

double Number(const CanonicalValue &root, std::string_view name) {
  const auto *value = std::get_if<double>(&Member(root, name).storage());
  if (value == nullptr || !std::isfinite(*value))
    RefuseField("command." + std::string(name), core::ProblemKind::not_finite);
  return *value;
}

bool Boolean(const CanonicalValue &root, std::string_view name) {
  const auto *value = std::get_if<bool>(&Member(root, name).storage());
  if (value == nullptr) RefuseField("command." + std::string(name), core::ProblemKind::wrong_type);
  return *value;
}

std::uint64_t Counter(const CanonicalValue &root, std::string_view name,
                      std::uint64_t minimum) {
  const double value = Number(root, name);
  if (value < static_cast<double>(minimum) || std::floor(value) != value ||
      value > kMaximumSafeInteger)
    RefuseField("command." + std::string(name), core::ProblemKind::out_of_range);
  return static_cast<std::uint64_t>(value);
}

const CanonicalValue::Array &Array(const CanonicalValue &root,
                                   std::string_view name) {
  const auto &member = Member(root, name);
  const auto *values = std::get_if<CanonicalValue::Array>(&member.storage());
  if (values == nullptr) RefuseField("command." + std::string(name), core::ProblemKind::wrong_type);
  return *values;
}

[[nodiscard]] core::SceneRevision
DecodeSceneRevision(const CanonicalValue &value) {
  RequireExactObjectSize(value, 3U, "scene revision");
  const double revision = Number(value, "revision_id");
  if (!(revision >= 1.0 && std::floor(revision) == revision && revision <= 9'007'199'254'740'991.0))
    RefuseField("revision_id", core::ProblemKind::out_of_range);
  return core::SceneRevision{core::SceneId(Text(value, "scene_id")),
                             static_cast<std::uint64_t>(revision),
                             core::ContentDigest(Text(value, "content_hash"))};
}

namespace {

/// A canonical unsigned decimal (I/O counters and sequences, which the wire
/// carries as text).
std::uint64_t DecimalCounter(const std::string_view text, const std::uint64_t minimum,
                             const std::string_view name) {
  if (!(!text.empty() && text.size() <= 20U && (text.size() == 1U || text.front() != '0')))
    RefuseField(std::string(name), core::ProblemKind::not_canonical);
  std::uint64_t result{};
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
  if (!(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && result >= minimum))
    RefuseField(std::string(name), core::ProblemKind::out_of_range);
  return result;
}

std::uint64_t IoCounter(const CanonicalValue &object, std::string_view name,
                        std::uint64_t minimum) {
  const auto &value = Member(object, name);
  if (!value.is_string()) RefuseField("command." + std::string(name), core::ProblemKind::wrong_type);
  return DecimalCounter(value.as_string(), minimum, name);
}

}  // namespace

core::IoWatchRegistrationDTO DecodeIoWatchRegistration(const CanonicalValue &value) {
  RequireExactObjectSize(value, 3U, "I/O watch registration");
  const auto &scope = Member(value, "scope");
  RequireExactObjectSize(scope, 2U, "I/O watch scope");
  const auto &node = Member(scope, "node");
  RequireExactObjectSize(node, 2U, "I/O watch node scope");
  core::ProgramNodeExecutionScopeDTO node_scope{
      core::ProgramNodeInstanceId(Text(node, "node_instance_id")),
      core::NodeAttemptNumber(Counter(node, "node_attempt_id", 1U))};
  if (!core::valid_program_node_execution_scope(node_scope))
    RefuseField("scope.node", core::ProblemKind::invalid_value);
  return {IoCounter(value, "catalog_generation", 1U),
          IoCounter(value, "registration_id", 1U),
          {core::ProgramRunNumber(Counter(scope, "program_run_id", 1U)),
           std::move(node_scope)}};
}

std::vector<core::ProgramMockSimulationSignalDTO>
DecodeProgramMockSimulationSignals(const CanonicalValue &rows) {
  if (!(rows.is_array() && !rows.as_array().empty()))
    RefuseField("signals", core::ProblemKind::cardinality);
  std::vector<core::ProgramMockSimulationSignalDTO> result;
  result.reserve(rows.as_array().size());
  for (const auto &row : rows.as_array()) {
    RequireExactObjectSize(row, 3U, "Mock simulation row");
    const auto &selector = Member(row, "signal");
    RequireExactObjectSize(selector, 2U, "Mock simulation selector");
    std::optional<core::ProgramMockSimulationChangeDTO> change;
    if (const auto &value = Member(row, "change"); !value.is_null()) {
      RequireExactObjectSize(value, 2U, "Mock simulation change");
      change = core::ProgramMockSimulationChangeDTO{Counter(value, "after_ms", 0U), Boolean(value, "value")};
    }
    core::ProgramMockSimulationSignalDTO next{
        {core::ControllableComponentId(Text(selector, "component_id")),
         Text(selector, "signal_name")}, Boolean(row, "start_value"), change};
    if (!result.empty()) {
      const auto &previous = result.back();
      if (!(previous.signal < next.signal))
        RefuseField("signals.signal", core::ProblemKind::not_canonical);
    }
    result.push_back(std::move(next));
  }
  return result;
}

// ===========================================================================
// The typed execution command (OD-470 (b), (s)). The verifier checked the
// shape (members, types, required members, nesting); what follows are
// today's value checks with today's messages.

namespace {

using FbString = flatbuffers::String;
template <class T> using FbVector = flatbuffers::Vector<T>;
template <class T> using FbTables = flatbuffers::Vector<flatbuffers::Offset<T>>;

std::string Name(const std::string_view name) { return std::string(name); }

/// A required string: non-empty unless `allow_empty`, at most
/// kMaximumIdentityBytes.
std::string_view StrView(const FbString *value, const std::string_view name,
                         const bool allow_empty = false) {
  if (value == nullptr) RefuseField(Name(name), core::ProblemKind::missing);
  if (!allow_empty && value->size() == 0U) RefuseField(Name(name), core::ProblemKind::empty);
  if (value->size() > kMaximumIdentityBytes) RefuseField(Name(name), core::ProblemKind::too_large);
  return value->string_view();
}

std::string Str(const FbString *value, const std::string_view name, const bool allow_empty = false) {
  return std::string(StrView(value, name, allow_empty));
}

/// A nullable string: null, or a non-empty string of at most `maximum` bytes.
std::optional<std::string_view> OptStrView(const FbString *value, const std::string_view name,
                                          const std::size_t maximum) {
  if (value == nullptr) return std::nullopt;
  if (value->size() == 0U) RefuseField(Name(name), core::ProblemKind::empty);
  if (value->size() > maximum) RefuseField(Name(name), core::ProblemKind::too_large);
  return value->string_view();
}

std::optional<std::string> OptStr(const FbString *value, const std::string_view name,
                                  const std::size_t maximum = kMaximumIdentityBytes) {
  return std::optional<std::string>(OptStrView(value, name, maximum));
}

void AssignOptionalString(std::optional<std::string> &target, std::string &storage,
                          const std::optional<std::string_view> value) {
  if (value) {
    if (!target) target.emplace(std::move(storage));
    target->assign(*value);
  } else if (target) {
    storage.swap(*target);
    target.reset();
  }
}

core::RequestKey Key(const FbString *value, const std::string_view name) {
  const auto key = value != nullptr ? core::ParseRequestKey(value->string_view())
                                    : std::optional<core::RequestKey>{};
  if (!key.has_value()) RefuseField(Name(name), core::ProblemKind::invalid_identifier);
  return *key;
}

core::ApplicationStartId StartId(const FbString *value, const std::string_view name) {
  const auto start = value != nullptr ? core::ParseApplicationStartId(value->string_view())
                                      : std::nullopt;
  if (!start.has_value()) RefuseField(Name(name), core::ProblemKind::invalid_identifier);
  return *start;
}

double Finite(const double value, const std::string_view name) {
  if (!std::isfinite(value)) RefuseField(Name(name), core::ProblemKind::not_finite);
  return value;
}

std::optional<double> OptFinite(const flatbuffers::Optional<double> value,
                                const std::string_view name) {
  if (!value.has_value()) return std::nullopt;
  if (!std::isfinite(*value)) RefuseField(Name(name), core::ProblemKind::not_finite);
  return *value;
}

std::uint64_t Count(const std::uint64_t value, const std::string_view name,
                    const std::uint64_t minimum) {
  if (!(value >= minimum && static_cast<double>(value) <= kMaximumSafeInteger))
    RefuseField(Name(name), core::ProblemKind::out_of_range);
  return value;
}

std::optional<std::uint64_t> OptCount(const flatbuffers::Optional<std::uint64_t> value,
                                      const std::string_view name, const std::uint64_t minimum) {
  if (!value.has_value()) return std::nullopt;
  if (!(*value >= minimum && static_cast<double>(*value) <= kMaximumSafeInteger))
    RefuseField(Name(name), core::ProblemKind::out_of_range);
  return *value;
}

/// A Program run number, or null for manual work.
std::optional<core::ProgramRunNumber> OptRun(const flatbuffers::Optional<std::uint64_t> value) {
  const auto run = OptCount(value, "program_run_id", 1U);
  return run ? std::optional{core::ProgramRunNumber(*run)} : std::nullopt;
}

std::uint64_t IoCount(const FbString *value, const std::uint64_t minimum, const std::string_view name) {
  return DecimalCounter(value != nullptr ? value->string_view() : std::string_view{}, minimum, name);
}

flatbuffers::uoffset_t TextArraySize(const FbVector<flatbuffers::Offset<FbString>> *values,
                                    const std::size_t maximum) {
  const auto size = values != nullptr ? values->size() : 0U;
  if (size > maximum) RefuseField("command.text_array", core::ProblemKind::too_large);
  return size;
}

std::string_view TextArrayItem(const FbString *text) {
  if (!(text != nullptr && text->size() != 0U && text->size() <= kMaximumIdentityBytes))
    RefuseField("command.text_array", core::ProblemKind::invalid_value);
  return text->string_view();
}

std::vector<std::string> TextArray(const FbVector<flatbuffers::Offset<FbString>> *values,
                                  const std::size_t maximum) {
  const auto size = TextArraySize(values, maximum);
  std::vector<std::string> result;
  result.reserve(size);
  for (flatbuffers::uoffset_t index = 0U; index < size; ++index)
    result.emplace_back(TextArrayItem(values->Get(index)));
  return result;
}

std::vector<double> NumberArray(const FbVector<double> *values, const std::size_t maximum) {
  const auto size = values != nullptr ? values->size() : 0U;
  if (size > maximum) RefuseField("command.number_array", core::ProblemKind::too_large);
  std::vector<double> result;
  result.reserve(size);
  for (flatbuffers::uoffset_t index = 0U; index < size; ++index) {
    const double number = values->Get(index);
    if (!std::isfinite(number)) RefuseField("command.number_array", core::ProblemKind::not_finite);
    result.push_back(number);
  }
  return result;
}

std::array<double, 3U> Triple(const FbVector<double> *values, const std::string_view name) {
  const auto decoded = NumberArray(values, 3U);
  if (decoded.size() != 3U) RefuseField(Name(name), core::ProblemKind::cardinality);
  return {decoded[0], decoded[1], decoded[2]};
}

bool IsInternalOwner(const core::RequestAttributionDTO &attribution) noexcept {
  return attribution.transport == core::RequestTransportDTO::kInternal &&
         attribution.assurance == core::RequestAssuranceDTO::kUnverified &&
         !attribution.principal_id.has_value();
}

/// The attribution of a command only the Program owner sends.
core::RequestAttributionDTO InternalAttribution(const link::RequestAttribution *value,
                                                const std::string_view path) {
  auto attribution = DecodeRequestAttribution(*value);
  if (!IsInternalOwner(attribution)) RefuseField(std::string(path), core::ProblemKind::not_allowed);
  return attribution;
}

// --- References, poses, targets ----------------------------------------------

core::Pose3DTO DecodePose(const link::Pose &value) {
  const auto &position = *value.position_m();
  const auto &orientation = *value.orientation();
  return core::Pose3DTO{
      core::Vector3DTO{Finite(position.x_m(), "x_m"), Finite(position.y_m(), "y_m"),
                       Finite(position.z_m(), "z_m")},
      core::QuaternionDTO{Finite(orientation.x(), "x"), Finite(orientation.y(), "y"),
                          Finite(orientation.z(), "z"), Finite(orientation.w(), "w")}};
}

core::ProgramTargetReferenceDTO DecodeTarget(const link::TargetReference &value) {
  return {core::ControllableComponentId(Str(value.component_id(), "component_id")),
          core::CommandTargetId(Str(value.command_target_id(), "command_target_id"))};
}

core::ProgramFrameReferenceDTO DecodeFrame(const link::FrameReference &value) {
  return {core::ControllableComponentId(Str(value.component_id(), "component_id")),
          core::FrameRoleId(Str(value.frame_id(), "frame_id"))};
}

core::ProgramSignalReferenceDTO DecodeSignal(const link::SignalReference &value) {
  return {core::ControllableComponentId(Str(value.component_id(), "component_id")),
          Str(value.signal_name(), "signal_name")};
}

/// A direct component, scene, or inline-pose reference.
core::ReferenceDTO DecodeReference(const link::MotionReference type, const void *value) {
  const auto aligned = [](const link::VerticalAlignment *a, core::ReferenceDTO ref) {
    if (!a) return ref;
    if ((a->axis() != link::ReferenceAxis::x && a->axis() != link::ReferenceAxis::y) ||
        (a->mode() != link::AlignmentMode::slope_matched && a->mode() != link::AlignmentMode::straight_down))
      RefuseField("motion.reference.vertical_alignment", core::ProblemKind::invalid_value);
    using Alignment = core::VerticalAlignmentDTO;
    ref.vertical_alignment = Alignment{
        a->axis() == link::ReferenceAxis::x ? Alignment::Axis::kX : Alignment::Axis::kY,
        a->mode() == link::AlignmentMode::straight_down ? Alignment::Mode::kStraightDown
                                                       : Alignment::Mode::kSlopeMatched,
        a->roll_deg().value_or(0.0)};
    return ref;
  };
  switch (type) {
    case link::MotionReference::cell_frame: {
      const auto *arm = static_cast<const link::MotionCellFrameReference *>(value);
      return aligned(arm->vertical_alignment(), core::ReferenceDTO(core::ReferenceDTO::Type::kCellFrame, std::string{}));
    }
    case link::MotionReference::component_frame: {
      const auto *arm = static_cast<const link::MotionComponentFrameReference *>(value);
      return aligned(arm->vertical_alignment(), core::ReferenceDTO(
          DecodeFrame(*arm->frame())));
    }
    case link::MotionReference::component_body: {
      const auto *arm = static_cast<const link::ComponentBodyReference *>(value);
      const auto &body = *arm->body();
      return aligned(arm->vertical_alignment(), core::ReferenceDTO(core::ProgramCollisionBodyReferenceDTO{
          core::ControllableComponentId(Str(body.component_id(), "component_id")),
          core::CollisionBodyRoleId(Str(body.collision_body_id(), "collision_body_id"))}));
    }
    case link::MotionReference::scene_resource: {
      const auto *arm = static_cast<const link::MotionSceneResourceReference *>(value);
      return aligned(arm->vertical_alignment(), core::ReferenceDTO(
          core::ReferenceDTO::Type::kSceneResource,
          Str(arm->scene_resource_id(),
              "scene_resource_id")));
    }
    case link::MotionReference::runtime_object: {
      const auto *arm = static_cast<const link::RuntimeObjectReference *>(value);
      return aligned(arm->vertical_alignment(), core::ReferenceDTO(
          core::ReferenceDTO::Type::kRuntimeObject,
          Str(arm->runtime_object_id(),
              "runtime_object_id")));
    }
    case link::MotionReference::pose: {
      const auto *arm = static_cast<const link::PoseReference *>(value);
      return aligned(arm->vertical_alignment(), core::ReferenceDTO(DecodePose(*arm->pose())));
    }
    default:
      break;
  }
  RefuseField("motion.reference", core::ProblemKind::unsupported);
}

core::ReferenceDTO DecodeTransformFrame(const link::MotionReference type, const void *value) {
  auto frame = DecodeReference(type, value);
  if (frame.vertical_alignment)
    RefuseField("frame_transform.vertical_alignment", core::ProblemKind::not_allowed);
  return frame;
}

std::optional<core::ReferenceDTO> DecodeOptionalReference(const link::MotionReference type,
                                                          const void *value) {
  if (value == nullptr) return std::nullopt;
  return DecodeReference(type, value);
}

core::SceneRevision DecodeSceneRevision(const link::SceneRevision &value) {
  const auto revision = value.revision_id();
  if (!(revision >= 1U && static_cast<double>(revision) <= kMaximumSafeInteger))
    RefuseField("revision_id", core::ProblemKind::out_of_range);
  return core::SceneRevision{core::SceneId(Str(value.scene_id(), "scene_id")), revision,
                             core::ContentDigest(Str(value.content_hash(), "content_hash"))};
}

void DecodeRequestContextInto(const link::RequestContext &value,
                              core::PublicRequestContextDTO &out) {
  out.request_key = Key(value.request_key(), "request_key");
  out.source_label.assign(StrView(value.source_label(), "source_label"));
}

core::PublicRequestContextDTO DecodeRequestContext(const link::RequestContext &value) {
  core::PublicRequestContextDTO decoded{};
  DecodeRequestContextInto(value, decoded);
  return decoded;
}

core::ProgramNodeExecutionScopeDTO DecodeNode(const link::NodeAddress &node, const std::string_view path) {
  core::ProgramNodeExecutionScopeDTO scope{
      core::ProgramNodeInstanceId(Str(node.node_instance_id(), "node_instance_id")),
      core::NodeAttemptNumber(Count(node.node_attempt_id(), "node_attempt_id", 1U))};
  if (!core::valid_program_node_execution_scope(scope))
    RefuseField(std::string(path), core::ProblemKind::invalid_value);
  return scope;
}

// --- Active TCP and collision rules (the motion payload's) -------------------

core::TcpSelectorDTO DecodeTcpSelector(const link::TcpSelector type, const void *value) {
  const auto text = [](const FbString *member) {
    if (!(member != nullptr && member->size() != 0U)) RefuseField("tcp_endpoint", core::ProblemKind::invalid_value);
    return member->str();
  };
  const auto target = [&](const link::TargetReference &reference) {
    return core::ProgramTargetReferenceDTO{core::ControllableComponentId(text(reference.component_id())),
                                           core::CommandTargetId(text(reference.command_target_id()))};
  };
  switch (type) {
    case link::TcpSelector::current:
      return core::TcpSelectorDTO{core::CurrentTcpDTO{}};
    case link::TcpSelector::default_of_target:
      return core::TcpSelectorDTO{core::DefaultTcpOfTargetDTO{
          target(*static_cast<const link::DefaultTcpOfTarget *>(value)->target())}};
    case link::TcpSelector::entry: {
      const auto &entry = *static_cast<const link::TcpEntrySelector *>(value);
      return core::TcpSelectorDTO{core::TcpEntryReferenceDTO{
          target(*entry.target()),
          {core::ControllableComponentId(text(entry.frame()->component_id())),
           core::FrameRoleId(text(entry.frame()->frame_id()))}}};
    }
    default:
      break;
  }
  RefuseField("tcp_endpoint", core::ProblemKind::unsupported);
}

/// The motion's collision rules (manyforge_core/src/collision_rule_codec.cpp
/// decode_value / decode_side: today's reasons) followed by
/// `collision_rules_shape_violation`; a move rule never selects a model group.
std::vector<core::CollisionRuleDTO> DecodeCollisionRules(const FbTables<link::CollisionRule> &rows) {
  if (rows.size() > core::kMaxCollisionRules) RefuseField("collision_rules", core::ProblemKind::too_large);
  const auto selection = [&](const link::CollisionRuleSelection kind,
                             const void *value) -> core::CollisionRuleSelectionDTO {
    switch (kind) {
      case link::CollisionRuleSelection::component:
        return core::CollisionRuleComponentSelection{core::ControllableComponentId(
            static_cast<const link::CollisionRuleComponentSelection *>(value)->component_id()->str())};
      case link::CollisionRuleSelection::collision_body: {
        const auto &body = *static_cast<const link::CollisionRuleCollisionBodySelection *>(value);
        return core::CollisionRuleCollisionBodySelection{core::ProgramCollisionBodyReferenceDTO{
            core::ControllableComponentId(body.component_id()->str()),
            core::CollisionBodyRoleId(body.collision_body_id()->str())}};
      }
      case link::CollisionRuleSelection::link: {
        const auto &link_selection = *static_cast<const link::CollisionRuleLinkSelection *>(value);
        return core::CollisionRuleLinkSelection{
            core::ControllableComponentId(link_selection.component_id()->str()),
            link_selection.link()->str()};
      }
      case link::CollisionRuleSelection::model_group:
        // Model groups are selections of the Deployment's rules only.
        RefuseField("collision_rules.a", core::ProblemKind::not_allowed);
      case link::CollisionRuleSelection::attached_object: {
        const auto &attached = *static_cast<const link::CollisionRuleAttachedObjectSelection *>(value);
        core::CollisionRuleAttachedObjectSelection decoded{
            core::ControllableComponentId(attached.component_id()->str())};
        if (attached.collision_body_role_id() != nullptr)
          decoded.collision_body_role_id = attached.collision_body_role_id()->str();
        return decoded;
      }
      case link::CollisionRuleSelection::scene_objects:
        return core::CollisionRuleSceneObjectsSelection{};
      case link::CollisionRuleSelection::scene_object:
        return core::CollisionRuleSceneObjectSelection{core::SceneResourceId(
            static_cast<const link::CollisionRuleSceneObjectSelection *>(value)
                ->scene_resource_id()->str())};
      case link::CollisionRuleSelection::active_tcp_contact_bodies:
        return core::CollisionRuleActiveTcpContactBodiesSelection{};
      default:
        break;
    }
    RefuseField("collision_rules.a", core::ProblemKind::unsupported);
  };
  const auto side = [&](const FbVector<link::CollisionRuleSelection> *types,
                        const FbVector<flatbuffers::Offset<void>> *values) {
    std::vector<core::CollisionRuleSelectionDTO> selections;
    if (values == nullptr) return selections;
    if (!(values->size() != 0U && types != nullptr && types->size() == values->size()))
      RefuseField("collision_rules.a", core::ProblemKind::mismatch);
    selections.reserve(values->size());
    for (flatbuffers::uoffset_t index = 0U; index < values->size(); ++index)
      selections.push_back(selection(types->Get(index), values->Get(index)));
    return selections;
  };
  std::vector<core::CollisionRuleDTO> rules;
  rules.reserve(rows.size());
  for (const auto *row : rows) {
    core::CollisionRuleDTO rule;
    rule.rule_id = row->rule_id()->str();
    rule.a = side(row->a_type(), row->a());
    rule.b = side(row->b_type(), row->b());
    const auto clearance = row->clearance_m();
    const int values = (clearance.has_value() ? 1 : 0) + (row->contact() != nullptr ? 1 : 0) +
                       (row->release() != nullptr ? 1 : 0);
    if (values != 1) RefuseField("collision_rules.value", core::ProblemKind::cardinality);
    if (clearance.has_value()) {
      rule.value = core::CollisionClearanceRule{*clearance};
    } else if (const auto *contact = row->contact()) {
      core::CollisionContactRule decoded;
      if (contact->max_penetration_m().has_value())
        decoded.max_penetration_m = *contact->max_penetration_m();
      if (contact->end_from_fraction().has_value())
        decoded.end_from_fraction = *contact->end_from_fraction();
      if (contact->max_compression_step_m().has_value())
        decoded.max_compression_step_m = *contact->max_compression_step_m();
      if (const auto *group = contact->spring_group()) {
        if (group->axis()->size() != 3U)
          RefuseField("collision_rules.value.spring_group.axis", core::ProblemKind::cardinality);
        decoded.spring_group = core::CollisionSpringGroup{
            core::ControllableComponentId(group->component_id()->str()), group->element_id()->str(),
            {group->axis()->Get(0), group->axis()->Get(1), group->axis()->Get(2)}};
      }
      rule.value = std::move(decoded);
    } else {
      const auto &release = *row->release();
      core::CollisionReleaseRule decoded;
      switch (release.release_evidence_mode()) {
        case link::ContactReleaseEvidenceMode::signed_penetration:
          decoded.release_evidence_mode = core::ContactReleaseEvidenceMode::kSignedPenetration;
          break;
        case link::ContactReleaseEvidenceMode::binary_contact:
          decoded.release_evidence_mode = core::ContactReleaseEvidenceMode::kBinaryContact;
          break;
        default:
          RefuseField("collision_rules.value.release", core::ProblemKind::unsupported);
      }
      decoded.enforce_max_start_penetration = release.enforce_max_start_penetration();
      decoded.max_start_penetration_m = release.max_start_penetration_m();
      decoded.release_tolerance_m = release.release_tolerance_m();
      decoded.min_release_progress_m = release.min_release_progress_m();
      decoded.require_separation_by_end = release.require_separation_by_end();
      decoded.require_strictly_decreasing_penetration =
          release.require_strictly_decreasing_penetration();
      decoded.allow_recontact = release.allow_recontact();
      rule.value = decoded;
    }
    rules.push_back(std::move(rule));
  }
  if (const auto violation = core::collision_rules_shape_violation(rules); !violation.empty()) {
    const auto kind = violation == "collision_rules_bound_exceeded"  ? core::ProblemKind::too_large
                      : violation == "collision_rule_id_invalid"     ? core::ProblemKind::invalid_identifier
                      : violation == "collision_rule_id_duplicate"   ? core::ProblemKind::duplicate
                      : violation == "collision_rule_selection_invalid" ? core::ProblemKind::mismatch
                                                                       : core::ProblemKind::invalid_value;
    RefuseField("collision_rules", kind);
  }
  return rules;
}

// --- Motion ------------------------------------------------------------------

core::MotionSpecDTO DecodeMotionSpec(const link::MotionSpec type, const void *value) {
  const auto speed_mode = [](const flatbuffers::Optional<link::CartesianSpeedMode> mode)
      -> std::optional<core::CartesianSpeedModeDTO> {
    if (!mode.has_value()) return std::nullopt;
    const auto parsed = core::parse_cartesian_speed_mode(link::EnumNameCartesianSpeedMode(*mode));
    if (!parsed.has_value()) RefuseField("motion.speed_mode", core::ProblemKind::unsupported);
    return parsed;
  };
  switch (type) {
    case link::MotionSpec::joint_goal: {
      const auto &goal = *static_cast<const link::JointGoal *>(value);
      return core::JointGoalDTO{TextArray(goal.joint_names(), core::kMaxOperationParticipants),
                                NumberArray(goal.positions_rad(), core::kMaxOperationParticipants)};
    }
    case link::MotionSpec::pose_goal: {
      const auto &goal = *static_cast<const link::PoseGoal *>(value);
      const bool any_linear =
          goal.max_translation_step_m().has_value() || goal.max_rotation_step_rad().has_value() ||
          goal.max_angular_speed_rad_s().has_value() ||
          goal.max_linear_acceleration_mps2().has_value() ||
          goal.max_angular_acceleration_rad_s2().has_value() || goal.speed_mode().has_value();
      if (!goal.motion_type().has_value()) {
        if (any_linear) RefuseField("motion.pose_goal", core::ProblemKind::unknown_member);
        return core::PoseGoalDTO{DecodePose(*goal.goal())};
      }
      // A linear pose goal (OD-341): `motion_type: linear` and the line's
      // settings; `speed_mode` is the one optional member (absent: the
      // Deployment's `cartesian_timing`).
      if (*goal.motion_type() != link::PoseMotionType::linear)
        RefuseField("motion.pose_goal.motion_type", core::ProblemKind::unsupported);
      if (!(goal.max_translation_step_m().has_value() && goal.max_rotation_step_rad().has_value() &&
            goal.max_angular_speed_rad_s().has_value() && goal.max_linear_acceleration_mps2().has_value() &&
            goal.max_angular_acceleration_rad_s2().has_value()))
        RefuseField("motion.pose_goal", core::ProblemKind::missing);
      core::LinearPoseMotionDTO linear;
      linear.max_translation_step_m = Finite(*goal.max_translation_step_m(), "max_translation_step_m");
      linear.max_rotation_step_rad = Finite(*goal.max_rotation_step_rad(), "max_rotation_step_rad");
      linear.speed_mode = speed_mode(goal.speed_mode());
      linear.max_angular_speed_rad_s = Finite(*goal.max_angular_speed_rad_s(), "max_angular_speed_rad_s");
      linear.max_linear_acceleration_mps2 =
          Finite(*goal.max_linear_acceleration_mps2(), "max_linear_acceleration_mps2");
      linear.max_angular_acceleration_rad_s2 =
          Finite(*goal.max_angular_acceleration_rad_s2(), "max_angular_acceleration_rad_s2");
      return core::PoseGoalDTO{DecodePose(*goal.goal()), std::move(linear)};
    }
    case link::MotionSpec::cartesian_path: {
      const auto &path = *static_cast<const link::CartesianPath *>(value);
      const auto &encoded = *path.waypoints();
      if (!(encoded.size() != 0U && encoded.size() <= core::kMaxOperationParticipants))
        RefuseField("motion.cartesian_path.waypoints", core::ProblemKind::cardinality);
      std::vector<core::Pose3DTO> waypoints;
      waypoints.reserve(encoded.size());
      for (const auto *waypoint : encoded) waypoints.push_back(DecodePose(*waypoint));
      const auto mode = speed_mode(path.speed_mode());
      core::CartesianFallbackPolicyDTO fallback;
      switch (path.fallback_policy()) {
        case link::CartesianFallbackPolicy::fail_closed:
          fallback = core::CartesianFallbackPolicyDTO::kFailClosed;
          break;
        case link::CartesianFallbackPolicy::allow_joint_space_fallback:
          fallback = core::CartesianFallbackPolicyDTO::kAllowJointSpaceFallback;
          break;
        default:
          RefuseField("motion.cartesian_path.fallback_policy", core::ProblemKind::unsupported);
      }
      core::CartesianPathDTO result{
          std::move(waypoints),
          Finite(path.max_translation_step_m(), "max_translation_step_m"),
          Finite(path.max_rotation_step_rad(), "max_rotation_step_rad"),
          mode,
          Finite(path.max_angular_speed_rad_s(), "max_angular_speed_rad_s"),
          Finite(path.max_linear_acceleration_mps2(), "max_linear_acceleration_mps2"),
          Finite(path.max_angular_acceleration_rad_s2(), "max_angular_acceleration_rad_s2"),
          fallback,
          NumberArray(path.blend_radii_m(), core::kMaxOperationParticipants)};
      if (result.blend_radii_m.size() != result.waypoints.size())
        RefuseField("motion.cartesian_path.blend_radii_m", core::ProblemKind::cardinality);
      return result;
    }
    default:
      break;
  }
  RefuseField("motion", core::ProblemKind::unsupported);
}

/// The motion's `planner` block: any subset of its members; an absent
/// member takes the Deployment planner default.
core::PlannerOverrideDTO DecodePlannerOverride(const link::PlannerOverride &value) {
  const auto u32 = [](const std::uint64_t counter, const std::string_view name) {
    const auto checked = Count(counter, name, 0U);
    if (checked > std::numeric_limits<std::uint32_t>::max()) RefuseField(Name(name), core::ProblemKind::out_of_range);
    return static_cast<std::uint32_t>(checked);
  };
  core::PlannerOverrideDTO planner;
  if (value.search().has_value()) {
    planner.search = core::planner_search_from_string(link::EnumNamePlannerSearch(*value.search()));
    if (!planner.search.has_value()) RefuseField("motion.planner.search", core::ProblemKind::unsupported);
  }
  if (value.optimize().has_value()) {
    planner.optimize =
        core::planner_optimize_from_string(link::EnumNamePlannerOptimize(*value.optimize()));
    if (!planner.optimize.has_value()) RefuseField("motion.planner.optimize", core::ProblemKind::unsupported);
  }
  if (value.n().has_value()) planner.n = u32(*value.n(), "n");
  if (value.collision_check_step_rad().has_value())
    planner.collision_check_step_rad =
        Finite(*value.collision_check_step_rad(), "collision_check_step_rad");
  if (value.max_nodes().has_value()) planner.max_nodes = u32(*value.max_nodes(), "max_nodes");
  if (!core::valid_planner_override(planner)) RefuseField("motion.planner", core::ProblemKind::out_of_range);
  return planner;
}

core::MotionParticipantIntentDTO DecodeMotionPayload(const link::MotionPayload &value) {
  // Active TCP: the three-form selector.
  auto endpoint = DecodeTcpSelector(value.tcp_endpoint_type(), value.tcp_endpoint());
  const auto &tolerances = *value.tolerances();
  const auto &speed = *value.speed_profile();
  const auto &timeouts = *value.timeouts();

  core::CacheMode cache_mode;
  switch (value.cache_mode()) {
    case link::MotionCacheMode::default_: cache_mode = core::CacheMode::kDefault; break;
    case link::MotionCacheMode::disable: cache_mode = core::CacheMode::kDisable; break;
    default: RefuseField("motion.cache_mode", core::ProblemKind::unsupported);
  }
  const auto planner = value.planner() != nullptr ? DecodePlannerOverride(*value.planner())
                                                  : core::PlannerOverrideDTO{};
  core::MotionTargetModeDTO target_mode;
  switch (value.target_mode()) {
    case link::MotionTargetMode::absolute: target_mode = core::MotionTargetModeDTO::kAbsolute; break;
    case link::MotionTargetMode::relative: target_mode = core::MotionTargetModeDTO::kRelative; break;
    default: RefuseField("motion.target_mode", core::ProblemKind::unsupported);
  }
  auto target_reference = DecodeOptionalReference(value.target_reference_type(), value.target_reference());
  auto offset_reference = DecodeOptionalReference(value.offset_reference_type(), value.offset_reference());
  auto goal_frame_reference =
      DecodeOptionalReference(value.goal_frame_reference_type(), value.goal_frame_reference());
  if (value.motion_interrupt_scopes()->size() != 0U)
    RefuseField("motion.motion_interrupt_scopes", core::ProblemKind::not_allowed);

  auto decoded_motion = DecodeMotionSpec(value.motion_type(), value.motion());
  const bool joint_goal = std::holds_alternative<core::JointGoalDTO>(decoded_motion);
  if (goal_frame_reference.has_value()) {
    if (!(target_mode == core::MotionTargetModeDTO::kAbsolute &&
          (std::holds_alternative<core::PoseGoalDTO>(decoded_motion) ||
           std::holds_alternative<core::CartesianPathDTO>(decoded_motion)) &&
          !goal_frame_reference->vertical_alignment &&
          goal_frame_reference->type != core::ReferenceDTO::Type::kPose))
      RefuseField("motion.goal_frame_reference", core::ProblemKind::mismatch);
  }
  if (target_mode == core::MotionTargetModeDTO::kAbsolute) {
    if (target_reference.has_value() || offset_reference.has_value())
      RefuseField("motion.offset_reference", core::ProblemKind::not_allowed);
  } else if (joint_goal) {
    if (target_reference.has_value() || offset_reference.has_value())
      RefuseField("motion.offset_reference", core::ProblemKind::not_allowed);
  } else {
    if (!target_reference.has_value()) RefuseField("motion.target_reference", core::ProblemKind::missing);
  }

  // The node's rows: `rule_id`, `a` and `b` together or neither, one value.
  auto collision_rules = DecodeCollisionRules(*value.collision_rules());

  const auto &bindings = *value.runtime_object_bindings();
  if (bindings.size() > core::kMaxOperationRuntimeObjectBindings)
    RefuseField("operation.runtime_object_bindings", core::ProblemKind::too_large);
  std::vector<core::RuntimeObjectReferenceBindingDTO> runtime_objects;
  runtime_objects.reserve(bindings.size());
  for (const auto *binding : bindings)
    runtime_objects.push_back(core::RuntimeObjectReferenceBindingDTO{
        core::RuntimeObjectId(Str(binding->runtime_object_id(), "runtime_object_id")),
        core::SceneResourceId(Str(binding->scene_resource_id(), "scene_resource_id"))});
  // Runtime-object bindings serve target references only; a joint goal has
  // none.
  if (joint_goal)
    if (!runtime_objects.empty()) RefuseField("operation.runtime_object_bindings", core::ProblemKind::not_allowed);

  // OD-470 (bm), decision 141 B: each member is optional; an unset one is
  // null and the planner uses the model limit for it.
  const auto &dynamics = *value.per_joint_dynamics_limits();
  if (dynamics.size() > core::kMaxOperationParticipants)
    RefuseField("motion.per_joint_dynamics_limits", core::ProblemKind::too_large);
  std::map<std::string, core::JointDynamicsLimitDTO> limits;
  for (const auto *entry : dynamics) {
    const auto *joint_name = entry->joint_name();
    if (!(joint_name->size() != 0U && joint_name->size() <= kMaximumIdentityBytes))
      RefuseField("motion.per_joint_dynamics_limits.joint_name", core::ProblemKind::invalid_value);
    const auto &limit = *entry->limit();
    const auto [position, inserted] = limits.emplace(
        joint_name->str(),
        core::JointDynamicsLimitDTO{OptFinite(limit.max_velocity_rad_s(), "max_velocity_rad_s"),
                                    OptFinite(limit.max_acceleration_rad_s2(), "max_acceleration_rad_s2"),
                                    OptFinite(limit.max_jerk_rad_s3(), "max_jerk_rad_s3")});
    static_cast<void>(position);
    if (!inserted) RefuseField("motion.per_joint_dynamics_limits.joint_name", core::ProblemKind::duplicate);
  }

  return core::MotionParticipantIntentDTO{
      core::MoveId(Str(value.move_id(), "move_id")),
      DecodeFrame(*value.base_frame()),
      std::move(endpoint),
      core::TolerancesDTO{Finite(tolerances.joint_position_tol_rad(), "joint_position_tol_rad"),
                          Finite(tolerances.translation_tol_m(), "translation_tol_m"),
                          Finite(tolerances.rotation_tol_rad(), "rotation_tol_rad")},
      core::SpeedProfileDTO{Finite(speed.velocity_scale(), "velocity_scale"),
                            Finite(speed.acceleration_scale(), "acceleration_scale"),
                            OptFinite(speed.max_tcp_linear_speed_mps(), "max_tcp_linear_speed_mps")},
      core::TimeoutsDTO{Finite(timeouts.planning_timeout_s(), "planning_timeout_s"),
                        Finite(timeouts.execution_timeout_s(), "execution_timeout_s")},
      cache_mode,
      planner,
      target_mode,
      std::move(target_reference),
      std::move(offset_reference),
      std::move(decoded_motion),
      std::move(limits),
      {},
      std::move(runtime_objects),
      std::move(goal_frame_reference),
      std::move(collision_rules)};
}

core::CoordinatePositionDTO DecodeCoordinatePosition(const link::CoordinatePosition type,
                                                     const void *value) {
  switch (type) {
    case link::CoordinatePosition::angular_rad:
      return core::AngularPositionDTO{
          Finite(static_cast<const link::AngularPosition *>(value)->value_rad(), "value_rad")};
    case link::CoordinatePosition::linear_m:
      return core::LinearPositionDTO{
          Finite(static_cast<const link::LinearPosition *>(value)->value_m(), "value_m")};
    default:
      break;
  }
  RefuseField("capability_command.command_value.position", core::ProblemKind::unsupported);
}

core::CoordinateEffortDTO DecodeCoordinateEffort(const link::CoordinateEffort type,
                                                 const void *value) {
  switch (type) {
    case link::CoordinateEffort::angular_newton_meter:
      return core::AngularEffortDTO{
          Finite(static_cast<const link::AngularEffort *>(value)->value_nm(), "value_nm")};
    case link::CoordinateEffort::linear_newton:
      return core::LinearEffortDTO{
          Finite(static_cast<const link::LinearEffort *>(value)->value_n(), "value_n")};
    default:
      break;
  }
  RefuseField("capability_command.command_value.max_effort", core::ProblemKind::unsupported);
}

core::CapabilityCommandIntentDTO DecodeCapabilityCommandPayload(
    const link::CapabilityCommandPayload &value) {
  if (value.command_value_type() != link::CapabilityCommandValue::gripper_position)
    RefuseField("capability_command.command_value", core::ProblemKind::unsupported);
  const auto &command_value = *value.command_value_as_gripper_position();
  std::optional<core::CoordinateEffortDTO> max_effort;
  if (command_value.max_effort() != nullptr)
    max_effort = DecodeCoordinateEffort(command_value.max_effort_type(), command_value.max_effort());
  core::GripperPositionCommandValueDTO decoded_value{
      DecodeCoordinatePosition(command_value.position_type(), command_value.position()),
      std::move(max_effort)};
  if (const auto *range = command_value.part_held()) {
    decoded_value.part_held = core::PartHeldRangeDTO{range->min_position(), range->max_position(),
                                                     range->expected_position()};
  }
  const std::optional<double> completion_timeout_s =
      Finite(value.completion_timeout_s(), "completion_timeout_s");

  const auto &options = *value.caller_options();
  if (options.size() > core::kMaxOperationCommandOptions)
    RefuseField("capability_command.caller_options", core::ProblemKind::too_large);
  std::vector<core::CommandOptionDTO> caller_options;
  caller_options.reserve(options.size());
  for (const auto *option : options) {
    if (option->value_bool().has_value() && option->value_s().has_value())
      RefuseField("capability_command.caller_options", core::ProblemKind::unknown_member);
    core::CommandOptionId option_id(Str(option->option_id(), "option_id"));
    if (option->value_bool().has_value()) {
      caller_options.push_back(core::CommandOptionDTO{std::move(option_id), *option->value_bool()});
    } else {
      if (!option->value_s().has_value())
        RefuseField("capability_command.caller_options.value_s", core::ProblemKind::missing);
      caller_options.push_back(
          core::CommandOptionDTO{std::move(option_id), Finite(*option->value_s(), "value_s")});
    }
  }
  return core::CapabilityCommandIntentDTO{
      core::CommandSchemaId(Str(value.command_schema_id(), "command_schema_id")),
      core::CommandSchemaRevision(Str(value.command_schema_revision(), "command_schema_revision")),
      std::move(decoded_value), completion_timeout_s, std::move(caller_options)};
}

core::OperationParticipantPayloadDTO DecodeParticipantPayload(const link::OperationPayload type,
                                                              const void *value) {
  switch (type) {
    case link::OperationPayload::motion:
      return DecodeMotionPayload(*static_cast<const link::MotionPayload *>(value));
    case link::OperationPayload::capability_command:
      return DecodeCapabilityCommandPayload(*static_cast<const link::CapabilityCommandPayload *>(value));
    case link::OperationPayload::set_tcp: {
      // Active TCP: `{"kind": "set_tcp", "tcp": <selector>}`.
      const auto &payload = *static_cast<const link::SetTcpPayload *>(value);
      return core::SetTcpParticipantIntentDTO{DecodeTcpSelector(payload.tcp_type(), payload.tcp())};
    }
    default:
      break;
  }
  RefuseField("operation.payload", core::ProblemKind::unsupported);
}

std::optional<core::ProgramNodeExecutionScopeDTO> DecodeProgramExecutionScope(
    const link::NodeAddress *scope, const core::RequestAttributionDTO &attribution) {
  if (scope == nullptr) return std::nullopt;
  if (!IsInternalOwner(attribution))
    RefuseField("execution_scope.attribution", core::ProblemKind::not_allowed);
  return DecodeNode(*scope, "execution_scope.node");
}

core::ActionSpanDTO DecodeActionSpan(const link::ActionSpan &value) {
  const auto source = core::action_source_from_string(link::EnumNameActionSource(value.action_source()));
  if (!source.has_value()) RefuseField("action_span.action_source", core::ProblemKind::unsupported);
  return core::ActionSpanDTO{*source,
                             Str(value.action_span_id(), "action_span_id"),
                             OptRun(value.program_run_id()),
                             OptStr(value.node_instance_id(), "node_instance_id").value_or(std::string{}),
                             OptStr(value.node_attempt_id(), "node_attempt_id").value_or(std::string{}),
                             OptStr(value.parent_node_attempt_id(), "parent_node_attempt_id")
                                 .value_or(std::string{})};
}

// --- Pick and place -----------------------------------------------------------

core::PickOffsetEnvelopeDTO DecodePickEnvelope(const link::PickOffsetEnvelope &value) {
  const auto position_min = Triple(value.position_min_m(), "position_min_m");
  const auto position_max = Triple(value.position_max_m(), "position_max_m");
  const auto orientation_min = Triple(value.orientation_rpy_min_deg(), "orientation_rpy_min_deg");
  const auto orientation_max = Triple(value.orientation_rpy_max_deg(), "orientation_rpy_max_deg");
  for (std::size_t index = 0U; index < 3U; ++index) {
    if (!(position_min[index] <= position_max[index] && orientation_min[index] <= orientation_max[index]))
      RefuseField("pick.pick_offset_envelope", core::ProblemKind::out_of_range);
  }
  return {position_min, position_max, orientation_min, orientation_max};
}

core::PickCandidateSynthesisIntentDTO DecodePickSynthesis(const link::PickSynthesis &value) {
  core::PickCandidateSearchStrategyDTO strategy;
  switch (value.search_strategy()) {
    case link::PickSearchStrategy::first_feasible:
      strategy = core::PickCandidateSearchStrategyDTO::kFirstFeasible;
      break;
    case link::PickSearchStrategy::best_cost:
      strategy = core::PickCandidateSearchStrategyDTO::kBestCost;
      break;
    default:
      RefuseField("pick.synthesis.search_strategy", core::ProblemKind::unsupported);
  }
  const auto maximum = Count(value.maximum_candidate_count(), "maximum_candidate_count", 1U);
  if (maximum > 4096U) RefuseField("pick.synthesis.maximum_candidate_count", core::ProblemKind::too_large);
  const auto translation_step = Finite(value.translation_step_m(), "translation_step_m");
  const auto rotation_step = Finite(value.rotation_step_deg(), "rotation_step_deg");
  const auto min_tcp_z = OptFinite(value.min_tcp_z_m(), "min_tcp_z_m");
  if (!(translation_step > 0.0 && rotation_step > 0.0 && (!min_tcp_z.has_value() || *min_tcp_z >= 0.0)))
    RefuseField("pick.synthesis", core::ProblemKind::out_of_range);
  std::optional<core::VerticalPlaneDTO> plane;
  if (const auto *v = value.vertical_plane()) {
    plane = core::VerticalPlaneDTO{v->include_straight_down(), v->max_roll_deg(), v->roll_step_deg()};
  }
  return core::PickCandidateSynthesisIntentDTO{
      DecodePickEnvelope(*value.pick_offset_envelope()),
      DecodePickEnvelope(*value.approach_offset_envelope()),
      DecodeOptionalReference(value.pick_offset_reference_type(), value.pick_offset_reference()),
      DecodeOptionalReference(value.approach_offset_reference_type(), value.approach_offset_reference()),
      Triple(value.base_tool_orientation_rpy_deg(), "base_tool_orientation_rpy_deg"),
      translation_step,
      rotation_step,
      value.force_vertical_pick(),
      min_tcp_z,
      static_cast<std::size_t>(maximum),
      strategy, plane};
}

core::PickSequencePlanningIntentDTO DecodePickPlanningIntent(
    const link::PickPlanningIntent &value, const core::RequestAttributionDTO &attribution) {
  // Present only when the synthesis offset names the selected object by its
  // runtime-object key; absent leaves the id empty.
  return core::PickSequencePlanningIntentDTO{
      Str(value.sequence_id(), "sequence_id"),
      core::SceneResourceId(Str(value.selected_object_id(), "selected_object_id")),
      core::RuntimeObjectId(value.selected_runtime_object_id() != nullptr
                                ? Str(value.selected_runtime_object_id(), "selected_runtime_object_id")
                                : std::string{}),
      DecodeFrame(*value.carrier_frame()),
      DecodePickSynthesis(*value.synthesis()),
      DecodeOperation(*value.approach_operation(), attribution),
      DecodeOperation(*value.descend_operation(), attribution),
      DecodeOperation(*value.tool_operation(), attribution),
      DecodeOperation(*value.retreat_operation(), attribution)};
}

core::PlaceSequencePlanningIntentDTO DecodePlacePlanningIntent(
    const link::PlacePlanningIntent &value, const core::RequestAttributionDTO &attribution) {
  return core::PlaceSequencePlanningIntentDTO{
      Str(value.sequence_id(), "sequence_id"),
      core::SceneResourceId(Str(value.selected_object_id(), "selected_object_id")),
      DecodeFrame(*value.carrier_frame()),
      DecodeOperation(*value.approach_operation(), attribution),
      DecodeOperation(*value.descend_operation(), attribution),
      DecodeOperation(*value.tool_operation(), attribution),
      DecodeOperation(*value.retreat_operation(), attribution)};
}

// --- Control, Stop, scale, recovery ------------------------------------------

core::OperationControlRequestDTO DecodeOperationControlRequest(
    const link::OperationControlRequest &value, const core::RequestAttributionDTO &attribution) {
  auto execution_scope = DecodeProgramExecutionScope(value.execution_scope(), attribution);
  return core::OperationControlRequestDTO{
      DecodeRequestContext(*value.request_context()),
      core::OperationNumber(Count(value.operation_id(), "operation_id", 1U)),
      core::OperationRevision(Count(value.expected_operation_revision(), "expected_operation_revision", 1U)),
      OptStr(value.reason(), "reason", kMaximumReasonBytes),
      attribution,
      std::move(execution_scope)};
}

void CheckStopSelector(const link::StopIntent &value) {
  const auto selector_count = static_cast<std::size_t>(value.operations() != nullptr) +
                              static_cast<std::size_t>(value.components() != nullptr) +
                              static_cast<std::size_t>(value.resources() != nullptr);
  if (selector_count != 1U) RefuseField("stop.request", core::ProblemKind::cardinality);
}

template <typename T>
void CheckStopTargets(const FbTables<T> &rows, const char *path) {
  if (!(rows.size() != 0U && rows.size() <= core::kMaximumStopSelectorTargets))
    RefuseField(path, core::ProblemKind::too_large);
}

core::StopOperationTargetDTO DecodeStopOperationTarget(const link::StopOperationTarget &target) {
  return {core::OperationNumber(Count(target.operation_id(), "operation_id", 1U)),
          core::OperationRevision(
              Count(target.expected_operation_revision(), "expected_operation_revision", 1U))};
}

core::StopComponentTargetView DecodeStopComponentTarget(const link::StopComponentTarget &target) {
  return {StrView(target.controllable_component_id(), "controllable_component_id"),
          StrView(target.expected_graph_revision(), "expected_graph_revision"),
          core::ComponentLifecycleGeneration(Count(target.expected_component_lifecycle_generation(),
                                                   "expected_component_lifecycle_generation", 1U))};
}

core::StopResourceTargetView DecodeStopResourceTarget(const link::StopResourceTarget &target) {
  return {StrView(target.resource_id(), "resource_id"),
          StrView(target.expected_graph_revision(), "expected_graph_revision"),
          Count(target.expected_operation_resource_generation(), "expected_operation_resource_generation", 0U)};
}

core::StopIntentDTO DecodeStopIntent(const link::StopIntent &value,
                                     const core::RequestAttributionDTO &attribution) {
  CheckStopSelector(value);
  core::StopSelectorDTO selector;
  if (const auto *operations = value.operations()) {
    CheckStopTargets(*operations, "stop.request.operations");
    std::vector<core::StopOperationTargetDTO> targets;
    targets.reserve(operations->size());
    for (const auto *target : *operations)
      targets.push_back(DecodeStopOperationTarget(*target));
    selector = std::move(targets);
  } else if (const auto *components = value.components()) {
    CheckStopTargets(*components, "stop.request.components");
    std::vector<core::StopComponentTargetDTO> targets;
    targets.reserve(components->size());
    for (const auto *target : *components) {
      const auto decoded = DecodeStopComponentTarget(*target);
      targets.push_back(core::StopComponentTargetDTO{
          core::ControllableComponentId(std::string(decoded.controllable_component_id)),
          core::GraphRevision(std::string(decoded.expected_graph_revision)),
          decoded.expected_component_lifecycle_generation});
    }
    selector = std::move(targets);
  } else {
    const auto *rows = value.resources();
    CheckStopTargets(*rows, "stop.request.resources");
    std::vector<core::StopResourceTargetDTO> targets;
    targets.reserve(rows->size());
    for (const auto *target : *rows) {
      const auto decoded = DecodeStopResourceTarget(*target);
      targets.push_back(core::StopResourceTargetDTO{
          core::ResourceId(std::string(decoded.resource_id)),
          core::GraphRevision(std::string(decoded.expected_graph_revision)),
          decoded.expected_operation_resource_generation});
    }
    selector = std::move(targets);
  }
  return core::StopIntentDTO{DecodeRequestContext(*value.request_context()), std::move(selector),
                             OptStr(value.reason(), "reason", kMaximumReasonBytes), attribution};
}

core::RuntimeScaleControlSelectorDTO DecodeRuntimeScaleControlSelector(
    const link::RuntimeScaleControlSelector &value) {
  const auto *targets = value.group_targets();
  if (targets == nullptr) {
    if (!(value.component_id() != nullptr && value.command_target_id() != nullptr))
      RefuseField("runtime_scale_control.selector", core::ProblemKind::unknown_member);
    return core::RuntimeScaleControlSelectorDTO{
        core::ProgramBindingId(Str(value.program_binding_id(), "program_binding_id")),
        core::ControllableComponentId(Str(value.component_id(), "component_id")),
        core::CommandTargetId(Str(value.command_target_id(), "command_target_id"))};
  }
  if (!(value.component_id() == nullptr && value.command_target_id() == nullptr))
    RefuseField("runtime_scale_control.selector", core::ProblemKind::unknown_member);
  if (!(targets->size() >= 2U && targets->size() <= core::kMaxOperationParticipants))
    RefuseField("runtime_scale_control.selector.group_targets", core::ProblemKind::cardinality);
  std::vector<core::RuntimeScaleControlTargetDTO> decoded;
  decoded.reserve(targets->size());
  for (const auto *target : *targets) {
    const auto reference = DecodeTarget(*target);
    core::RuntimeScaleControlTargetDTO item{reference.component_id, reference.command_target_id};
    if (!std::none_of(decoded.begin(), decoded.end(), [&](const auto &prior) { return prior == item; }))
      RefuseField("runtime_scale_control.selector.group_targets", core::ProblemKind::duplicate);
    decoded.push_back(std::move(item));
  }
  return core::RuntimeScaleControlSelectorDTO{
      core::ProgramBindingId(Str(value.program_binding_id(), "program_binding_id")),
      core::ControllableComponentId(""), core::CommandTargetId(""), std::move(decoded)};
}

core::RecoveryAction DecodeRecoveryAction(const link::RecoveryAction value) {
  switch (value) {
    case link::RecoveryAction::retry_motion_from_current_state:
      return core::RecoveryAction::kRetryMotionFromCurrentState;
    case link::RecoveryAction::acknowledge_and_continue:
      return core::RecoveryAction::kAcknowledgeAndContinue;
    case link::RecoveryAction::retry_after_scene_repair:
      return core::RecoveryAction::kRetryAfterSceneRepair;
    case link::RecoveryAction::replan_from_stopped_state:
      return core::RecoveryAction::kReplanFromStoppedState;
    case link::RecoveryAction::reset_cycle:
      return core::RecoveryAction::kResetCycle;
    default:
      break;
  }
  RefuseField("operation_recovery.request.action", core::ProblemKind::unsupported);
}

core::KernelRecoveryActionRequestDTO DecodeOperationRecoveryRequest(
    const link::OperationRecoveryRequest &value) {
  return core::KernelRecoveryActionRequestDTO{
      Key(value.request_key(), "request_key"),
      DecodeRecoveryAction(value.action()),
      Str(value.principal_id(), "principal_id", true),
      Count(value.expected_assessment_revision(), "expected_assessment_revision", 1U),
      Count(value.expected_control_command_epoch(), "expected_control_command_epoch", 0U),
      Count(value.expected_execution_id(), "expected_execution_id", 1U),
      Str(value.reason(), "reason", true),
      value.fresh_motion_attempt().value_or(false)};
}

// --- Program values, mock I/O, watches ---------------------------------------

/// The Program runner's current cycle status carried by a Reset position
/// command (OD-139); the Kernel validates it in memory.
core::ProgramCycleStatusDTO DecodeProgramCycleStatus(const link::ProgramCycleStatus &status) {
  std::optional<core::ProgramCycleStateDTO> state;
  switch (status.state()) {
    using enum link::ProgramCycleState;
    case idle_after_reset: state = core::ProgramCycleStateDTO::kIdleAfterReset; break;
    case starting: state = core::ProgramCycleStateDTO::kStarting; break;
    case running: state = core::ProgramCycleStateDTO::kRunning; break;
    case stopping: state = core::ProgramCycleStateDTO::kStopping; break;
    case terminal_awaiting_reset: state = core::ProgramCycleStateDTO::kTerminalAwaitingReset; break;
    case intervention_or_recovery: state = core::ProgramCycleStateDTO::kInterventionOrRecovery; break;
    case resetting: state = core::ProgramCycleStateDTO::kResetting; break;
    case recovery_required: state = core::ProgramCycleStateDTO::kRecoveryRequired; break;
    default: break;
  }
  if (!state.has_value()) RefuseField("program_cycle_status.state", core::ProblemKind::unsupported);
  const auto cycle_claim = OptCount(status.cycle_claim_generation(), "cycle_claim_generation", 1U);
  const auto reference = OptStr(status.terminal_or_settlement_reference(), "terminal_or_settlement_reference");
  std::optional<core::AcceptedProgramResetDTO> accepted;
  if (const auto *reset = status.accepted_reset()) {
    const auto reset_claim = OptCount(reset->reset_claim_generation(), "reset_claim_generation", 1U);
    accepted = core::AcceptedProgramResetDTO{
        Key(reset->request_key(), "request_key"),
        core::ContentDigest(Str(reset->request_payload_digest(), "request_payload_digest")),
        reset->reload_initial_scene(), reset->reset_robot_position(),
        reset_claim ? std::optional{core::CellAdmissionClaimGeneration(*reset_claim)} : std::nullopt};
  }
  return core::ProgramCycleStatusDTO{
      Count(status.cycle_generation(), "cycle_generation", 1U), *state, OptRun(status.program_run_id()),
      cycle_claim ? std::optional{core::CellAdmissionClaimGeneration(*cycle_claim)} : std::nullopt,
      reference ? std::optional{core::ContentDigest(*reference)} : std::nullopt, std::move(accepted)};
}

core::IoProgramBlackboardPublicationDTO DecodeBlackboardPublication(
    const link::ProgramBlackboardPublication &request) {
  if (request.schema_version() != link::ProgramBlackboardPublicationSchema::v2)
    RefuseField("program_blackboard_publication.schema_version", core::ProblemKind::version_unsupported);
  if (request.claim_generation().has_value() != request.program_run_id().has_value())
    RefuseField("program_blackboard_publication.claim_generation", core::ProblemKind::incomplete);
  std::optional<core::CellAdmissionClaimGeneration> claim_generation;
  std::optional<core::ProgramRunNumber> program_run_id;
  if (request.claim_generation().has_value()) {
    claim_generation = core::CellAdmissionClaimGeneration(
        Count(*request.claim_generation(), "claim_generation", 1U));
    program_run_id = core::ProgramRunNumber(Count(*request.program_run_id(), "program_run_id", 1U));
  }
  // OD-499 (52): the frame's arm; `lost` has no value members.
  core::IoBlackboardPublicationKind kind = core::IoBlackboardPublicationKind::kLost;
  const flatbuffers::Vector<flatbuffers::Offset<link::ProgramBlackboardValue>> *rows = nullptr;
  switch (request.body_type()) {
    case link::ProgramBlackboardPublicationBody::baseline:
      kind = core::IoBlackboardPublicationKind::kBaseline;
      rows = request.body_as_baseline()->values();
      break;
    case link::ProgramBlackboardPublicationBody::update:
      kind = core::IoBlackboardPublicationKind::kUpdate;
      rows = request.body_as_update()->values();
      break;
    case link::ProgramBlackboardPublicationBody::lost:
      break;
    default:
      RefuseField("program_blackboard_publication.body", core::ProblemKind::unsupported);
  }
  std::vector<core::IoBlackboardValueDTO> values;
  values.reserve(rows != nullptr ? rows->size() : 0U);
  std::string previous;
  if (rows != nullptr)
  for (const auto *row : *rows) {
    auto name = Str(row->name(), "name");
    if (!(previous < name))
      RefuseField("program_blackboard_publication.values.name", core::ProblemKind::not_canonical);
    previous = name;
    core::IoConditionValueKind value_kind = core::IoConditionValueKind::kBoolean;
    switch (row->value_type()) {
      case link::ProgramBlackboardValueType::bool_: value_kind = core::IoConditionValueKind::kBoolean; break;
      case link::ProgramBlackboardValueType::float64: value_kind = core::IoConditionValueKind::kFloat64; break;
      case link::ProgramBlackboardValueType::string_: value_kind = core::IoConditionValueKind::kString; break;
      case link::ProgramBlackboardValueType::int64: value_kind = core::IoConditionValueKind::kInt64; break;
      default: RefuseField("program_blackboard_publication.values.value_type", core::ProblemKind::unsupported);
    }
    const auto &encoded = *row->value();
    std::optional<core::IoConditionValueDTO> value;
    if (encoded.kind() == link::ValueKind::Null) {
      // Truthful unset key: its declared type is retained independently.
    } else if (value_kind == core::IoConditionValueKind::kBoolean) {
      if (encoded.kind() != link::ValueKind::Bool)
        RefuseField("program_blackboard_publication.values.value", core::ProblemKind::wrong_type);
      value = core::IoConditionValueDTO{encoded.boolean()};
    } else if (value_kind == core::IoConditionValueKind::kFloat64) {
      if (encoded.kind() != link::ValueKind::Number)
        RefuseField("program_blackboard_publication.values.value", core::ProblemKind::wrong_type);
      if (!std::isfinite(encoded.number()))
        RefuseField("program_blackboard_publication.values.value", core::ProblemKind::not_finite);
      value = core::IoConditionValueDTO{encoded.number()};
    } else if (value_kind == core::IoConditionValueKind::kString) {
      if (!(encoded.kind() == link::ValueKind::Text && encoded.text() != nullptr))
        RefuseField("program_blackboard_publication.values.value", core::ProblemKind::wrong_type);
      value = core::IoConditionValueDTO{encoded.text()->str()};  // Complete packet bounds the payload.
    } else {
      const auto *text = encoded.kind() == link::ValueKind::Text ? encoded.text() : nullptr;
      if (!(text != nullptr && text->size() != 0U && text->size() <= 20U))
        RefuseField("program_blackboard_publication.values.value", core::ProblemKind::not_canonical);
      std::int64_t integer{};
      const auto parsed = std::from_chars(text->data(), text->data() + text->size(), integer);
      if (!(parsed.ec == std::errc{} && parsed.ptr == text->data() + text->size() &&
            std::to_string(integer) == text->string_view()))
        RefuseField("program_blackboard_publication.values.value", core::ProblemKind::out_of_range);
      value = core::IoConditionValueDTO{integer};
    }
    values.push_back({std::move(name), value_kind, std::move(value)});
  }
  return {
      {Count(request.cycle_generation(), "cycle_generation", 1U), std::move(claim_generation),
       std::move(program_run_id),
       core::ProgramBindingId(Str(request.program_binding_id(), "program_binding_id")),
       core::ActiveBundlePublicationGeneration(
           Count(request.active_publication_generation(), "active_publication_generation", 1U))},
      kind,
      IoCount(request.message_sequence(), 1U, "message_sequence"),
      std::move(values),
      0};  // Kernel replaces this with the trusted receiver clock at admission.
}

std::vector<core::ProgramMockSimulationSignalDTO> DecodeMockSimulationSignals(
    const FbTables<link::MockSimulationSignal> &rows) {
  if (rows.size() == 0U) RefuseField("mock_simulation.signals", core::ProblemKind::cardinality);
  std::vector<core::ProgramMockSimulationSignalDTO> result;
  result.reserve(rows.size());
  for (const auto *row : rows) {
    std::optional<core::ProgramMockSimulationChangeDTO> change;
    if (const auto *value = row->change())
      change = core::ProgramMockSimulationChangeDTO{Count(value->after_ms(), "after_ms", 0U), value->value()};
    core::ProgramMockSimulationSignalDTO next{DecodeSignal(*row->signal()), row->start_value(), change};
    if (!result.empty())
      if (!(result.back().signal < next.signal))
        RefuseField("mock_simulation.signals.signal", core::ProblemKind::not_canonical);
    result.push_back(std::move(next));
  }
  return result;
}

core::ProgramIoWatchScopeReleaseRequestDTO DecodeIoWatchScopeRelease(const link::IoWatchScopeRelease &request) {
  if (request.schema_version() != link::IoWatchScopeReleaseSchema::v2)
    RefuseField("io_watch_scope_release.schema_version", core::ProblemKind::version_unsupported);
  core::ProgramNodeExecutionScopeDTO node{
      core::ProgramNodeInstanceId(Str(request.node_instance_id(), "node_instance_id")),
      core::NodeAttemptNumber(Count(request.node_attempt_id(), "node_attempt_id", 1U))};
  if (!core::valid_program_node_execution_scope(node))
    RefuseField("io_watch_scope_release.node", core::ProblemKind::invalid_value);
  return {core::ProgramBindingId(Str(request.program_binding_id(), "program_binding_id")),
          core::CellAdmissionClaimGeneration(Count(request.claim_generation(), "claim_generation", 1U)),
          core::ProgramRunNumber(Count(request.program_run_id(), "program_run_id", 1U)), std::move(node)};
}

Command DecodeIoWatchRequest(const link::IoWatchRequest &request) {
  // v4 (S1.7): `trigger` level | edge (D8). An older version is refused.
  if (request.schema_version() != link::IoWatchRequestSchema::v4)
    RefuseField("io_watch_request.schema_version", core::ProblemKind::version_unsupported);
  const auto trigger = request.trigger();
  if (!(trigger == link::WatchTrigger::level || trigger == link::WatchTrigger::edge))
    RefuseField("io_watch_request.trigger", core::ProblemKind::unsupported);
  core::ProgramNodeExecutionScopeDTO node{
      core::ProgramNodeInstanceId(Str(request.node_instance_id(), "node_instance_id")),
      core::NodeAttemptNumber(Count(request.node_attempt_id(), "node_attempt_id", 1U))};
  if (!core::valid_program_node_execution_scope(node))
    RefuseField("io_watch_request.node", core::ProblemKind::invalid_value);
  const auto &condition = *request.condition();
  Command decoded{CommandKind::kRegisterIoWatch};
  decoded.io_watch_condition_unsupported = condition.kind() != link::IoWatchConditionKind::level;
  decoded.io_watch_request = core::ProgramIoWatchRequestDTO{
      core::ProgramBindingId(Str(request.program_binding_id(), "program_binding_id")),
      core::CellAdmissionClaimGeneration(Count(request.claim_generation(), "claim_generation", 1U)),
      core::ProgramRunNumber(Count(request.program_run_id(), "program_run_id", 1U)), std::move(node),
      DecodeSignal(*request.signal()),
      condition.expected_value(),
      trigger == link::WatchTrigger::edge ? core::IoWatchTrigger::kEdge : core::IoWatchTrigger::kLevel};
  return decoded;
}

/// `signal_id` is `<component_id>/<signal_name>`; the value a boolean or a
/// number.
std::pair<core::IoSignalId, std::variant<bool, double>> DecodeIoOutputWrite(
    const FbString *signal_id_value, const link::Value &value, const std::string_view label) {
  const auto signal_id = Str(signal_id_value, "signal_id");
  const auto slash = signal_id.find('/');
  if (!(slash != std::string::npos && slash != 0U && slash + 1U < signal_id.size()))
    RefuseField(std::string(label) + ".signal_id", core::ProblemKind::invalid_identifier);
  if (!(value.kind() == link::ValueKind::Bool ||
        (value.kind() == link::ValueKind::Number && std::isfinite(value.number()))))
    RefuseField(std::string(label) + ".value", core::ProblemKind::wrong_type);
  return {core::IoSignalId{core::ControllableComponentId(signal_id.substr(0U, slash)),
                           signal_id.substr(slash + 1U)},
          value.kind() == link::ValueKind::Bool ? std::variant<bool, double>(value.boolean())
                                                : std::variant<bool, double>(value.number())};
}

bool ManualOrigin(const link::IoOutputOrigin origin, const std::string_view label) {
  if (!(origin == link::IoOutputOrigin::manual || origin == link::IoOutputOrigin::program))
    RefuseField(std::string(label) + ".origin", core::ProblemKind::unsupported);
  return origin == link::IoOutputOrigin::manual;
}

/// A write's `automatic_retries` (0 to 10) and the node's `anomaly_reactions`
/// (as the device's setting: an anomaly left out is `record`;
/// `wrong_io_seq_number` takes record or alarm only).
IoWriteOptions DecodeIoWriteOptions(const flatbuffers::Optional<std::uint64_t> retries,
                                    const link::IoOutputReactions *reactions, const std::string_view label) {
  IoWriteOptions options;
  if (retries.has_value()) {
    if (*retries > 10U) RefuseField(std::string(label) + ".automatic_retries", core::ProblemKind::out_of_range);
    options.automatic_retries = static_cast<std::uint8_t>(*retries);
  }
  if (reactions == nullptr) return options;
  // An anomaly the node leaves out stays unset: the device's setting applies.
  const auto reaction = [&](const flatbuffers::Optional<link::IoOutputReaction> wire, const char *name,
                            const bool failing) -> std::optional<IoAnomalyReaction> {
    if (!wire.has_value()) return std::nullopt;
    switch (*wire) {
      case link::IoOutputReaction::record: return IoAnomalyReaction::kRecord;
      case link::IoOutputReaction::alarm: return IoAnomalyReaction::kAlarm;
      case link::IoOutputReaction::fail_node:
        if (failing) return IoAnomalyReaction::kFailNode;
        break;
    }
    RefuseField(std::string(label) + ".reactions." + name, core::ProblemKind::unsupported);
  };
  options.reactions.output_overwritten = reaction(reactions->output_overwritten(), "output_overwritten", true);
  options.reactions.output_externally_set =
      reaction(reactions->output_externally_set(), "output_externally_set", true);
  options.reactions.wrong_io_seq_number = reaction(reactions->wrong_io_seq_number(), "wrong_io_seq_number", false);
  return options;
}

/// A digest over the operation's canonical JSON (today's form; the schema's
/// canonical writer reproduces its bytes, decision 137).
core::ContentDigest OperationDigest(const link::OperationIntent &operation) {
  static const int table = link::schema_json::TableIndex("OperationIntent");
  return core::ContentDigest(content_identity::sha256_digest(link::schema_json::CanonicalJson(
      reinterpret_cast<const flatbuffers::Table *>(&operation), table)));
}

Command OperationCommand(const CommandKind kind, const link::RequestAttribution &attribution,
                         const link::OperationIntent &operation, const bool digest) {
  Command decoded{kind};
  decoded.operation = DecodeOperation(operation, DecodeRequestAttribution(attribution));
  if (digest) decoded.operation_digest = OperationDigest(operation);
  return decoded;
}

void CheckProgramSelection(const CommandKind kind, const core::RequestAttributionDTO &attribution,
                           const link::ProgramExecutionSelectionRequest &request) {
  const bool start = kind == CommandKind::kStartProgramSelection;
  const bool release = kind == CommandKind::kReleaseProgramSelection;
  // A Stop comes from any caller and records its principal (K-10); Run and
  // Resume are the Program owner's.
  if (!(!(start || release) || IsInternalOwner(attribution)))
    RefuseField("program_selection.attribution", core::ProblemKind::not_allowed);
  const bool node_release = request.node_instance_id() != nullptr;
  if (!(!node_release || release))
    RefuseField("program_selection.node_instance_id", core::ProblemKind::not_allowed);
  // OD-342: a Program node's own Stop names the node (stopped_by: program);
  // only the Program owner sends it, and only for a Stop.
  const bool program_stop = request.stopped_by_node_instance_id() != nullptr;
  if (!(!program_stop || (!start && !release)))
    RefuseField("program_selection.stopped_by_node_instance_id", core::ProblemKind::not_allowed);
  if (!(!program_stop || IsInternalOwner(attribution)))
    RefuseField("program_selection.attribution", core::ProblemKind::not_allowed);
  if (node_release && program_stop) RefuseField("program_selection", core::ProblemKind::unknown_member);
  if (request.schema_version() != link::ProgramExecutionSelectionSchema::v3)
    RefuseField("program_selection.schema_version", core::ProblemKind::version_unsupported);
}

Command ProgramSelection(const CommandKind kind, const link::RequestAttribution &attribution_value,
                         const link::ProgramExecutionSelectionRequest &request,
                         const std::optional<std::uint64_t> expected_hold_revision) {
  auto attribution = DecodeRequestAttribution(attribution_value);
  CheckProgramSelection(kind, attribution, request);
  Command decoded{kind};
  decoded.program_selection = core::ProgramExecutionSelectionRequestDTO{
      DecodeRequestContext(*request.request_context()),
      core::ProgramRunNumber(Count(request.program_run_id(), "program_run_id", 1U)),
      TextArray(request.group_ids(), core::kMaxProgramExecutionGroups), std::move(attribution)};
  if (request.node_instance_id() != nullptr) {
    if (!decoded.program_selection->group_ids.empty())
      RefuseField("program_selection.group_ids", core::ProblemKind::not_allowed);
    decoded.program_selection->node_instance_id =
        core::ProgramNodeInstanceId(Str(request.node_instance_id(), "node_instance_id"));
  }
  if (request.stopped_by_node_instance_id() != nullptr)
    decoded.program_selection->stopped_by_node_instance_id =
        core::ProgramNodeInstanceId(Str(request.stopped_by_node_instance_id(), "stopped_by_node_instance_id"));
  if (expected_hold_revision)
    decoded.expected_hold_revision = Count(*expected_hold_revision, "expected_hold_revision", 0U);
  return decoded;
}

Command PlanningJob(const CommandKind kind, const FbString *job_id) {
  Command decoded{kind};
  auto id = Str(job_id, "job_id");
  if (id.size() > core::kMaxPickPlaceSequenceIdBytes) RefuseField("job_id", core::ProblemKind::too_large);
  decoded.planning_job_id = std::move(id);
  return decoded;
}

Command CellWideStop(const CommandKind kind, const link::RequestAttribution &attribution_value,
                     const link::FullStopIntent &request) {
  const auto attribution = DecodeRequestAttribution(attribution_value);
  // The cell Stop is the Program node's own primitive, sent by the runner.
  if (!(kind != CommandKind::kCellStop || IsInternalOwner(attribution)))
    RefuseField("cell_stop.attribution", core::ProblemKind::not_allowed);
  Command decoded{kind};
  decoded.cell_wide_stop =
      core::FullStopIntentDTO{DecodeRequestContext(*request.request_context()), attribution};
  return decoded;
}

std::string_view RecognizedStopRoute(const link::RecognizedStopRoute route) {
  switch (route) {
    case link::RecognizedStopRoute::stops: return "/api/execution/stops";
    case link::RecognizedStopRoute::stop_all: return "/api/execution/stop-all";
    case link::RecognizedStopRoute::halt: return "/api/execution/halt";
    default: RefuseField("recognized_stop.recognized_route", core::ProblemKind::unsupported);
  }
}

Command QueryTarget(const link::QueryTargetCommand &command) {
  const auto schema = [](const link::TargetObservationQuerySchema version) {
    if (version != link::TargetObservationQuerySchema::v3)
      RefuseField("target_observation_query.schema_version", core::ProblemKind::version_unsupported);
  };
  Command decoded{CommandKind::kQueryTarget};
  switch (command.query_type()) {
    case link::TargetObservationQuery::frame_transform: {
      const auto &query = *command.query_as_frame_transform();
      schema(query.schema_version());
      // The echo keeps the request members' canonical JSON.
      static const int table = link::schema_json::TableIndex("FrameTransformQuery");
      const auto echo = link::schema_json::ToCanonicalValue(
          reinterpret_cast<const flatbuffers::Table *>(&query), table);
      decoded.target_query = TargetObservationQuery{
          core::ProgramBindingId(Str(query.program_binding_id(), "program_binding_id")),
          std::nullopt,
          std::nullopt,
          std::nullopt,
          FrameTransformQuery{DecodePose(*query.pose()),
                              DecodeTransformFrame(query.source_frame_type(), query.source_frame()),
                              DecodeTransformFrame(query.target_frame_type(), query.target_frame()),
                              Member(echo, "pose"), Member(echo, "source_frame"),
                              Member(echo, "target_frame")}};
      return decoded;
    }
    case link::TargetObservationQuery::io_signal: {
      const auto &query = *command.query_as_io_signal();
      schema(query.schema_version());
      decoded.target_query = TargetObservationQuery{
          core::ProgramBindingId(Str(query.program_binding_id(), "program_binding_id")),
          std::nullopt, {}, {}, {}, DecodeSignal(*query.signal())};
      return decoded;
    }
    case link::TargetObservationQuery::frame_pose: {
      const auto &query = *command.query_as_frame_pose();
      schema(query.schema_version());
      decoded.target_query = TargetObservationQuery{
          core::ProgramBindingId(Str(query.program_binding_id(), "program_binding_id")),
          DecodeTarget(*query.target()), DecodeFrame(*query.frame()),
          query.relative_to_frame() != nullptr ? std::optional(DecodeFrame(*query.relative_to_frame()))
                                               : std::nullopt};
      return decoded;
    }
    case link::TargetObservationQuery::gripper_status: {
      const auto &query = *command.query_as_gripper_status();
      schema(query.schema_version());
      decoded.target_query = TargetObservationQuery{
          core::ProgramBindingId(Str(query.program_binding_id(), "program_binding_id")),
          DecodeTarget(*query.target()), std::nullopt, std::nullopt};
      return decoded;
    }
    default:
      break;
  }
  RefuseField("target_observation_query", core::ProblemKind::unsupported);
}

Command ComponentAction(const link::ComponentActionRequest &request) {
  Command decoded{CommandKind::kComponentAction};
  decoded.component_id = Str(request.component_id(), "component_id");
  const auto action = core::parse_component_action(link::EnumNameComponentAction(request.action()));
  if (!action.has_value()) RefuseField("component_action.request.action", core::ProblemKind::unsupported);
  decoded.component_action = *action;
  if (const auto *confirmation = request.recovery_preflight()) {
    if (*action != core::ComponentAction::kEnable)
      RefuseField("component_action.request.recovery_preflight", core::ProblemKind::not_allowed);
    ComponentRecoveryConfirmation selected;
    selected.snapshot_id = Str(confirmation->snapshot_id(), "snapshot_id");
    const auto &rows = *confirmation->confirmed();
    if (!(rows.size() != 0U && rows.size() <= 2U))
      RefuseField("component_action.request.recovery_preflight.confirmed", core::ProblemKind::cardinality);
    for (const auto *row : rows) {
      core::ComponentRecoveryFact fact{Str(row->component_id(), "component_id"),
                                       OptStr(row->cause_code(), "cause_code"),
                                       OptStr(row->vendor_code(), "vendor_code"),
                                       link::EnumNameComponentRecoveryEligibility(row->eligibility())};
      fact.stop_code = OptStr(row->stop_code(), "stop_code");
      fact.stop_vendor_code = OptStr(row->stop_vendor_code(), "stop_vendor_code");
      if (!(fact.eligibility == "ready" || fact.eligibility == "recover" || fact.eligibility == "blocked" ||
            fact.eligibility == "unknown" || fact.eligibility == "excluded"))
        RefuseField("component_action.request.recovery_preflight.confirmed.eligibility",
                    core::ProblemKind::unsupported);
      selected.confirmed.push_back(std::move(fact));
    }
    decoded.recovery_preflight = std::move(selected);
  }
  return decoded;
}

Command CellAdmission(component_manager::detail::KernelCellAdmissionRpcPacket packet) {
  Command decoded{CommandKind::kCellAdmission};
  decoded.cell_admission = std::move(packet);
  return decoded;
}

template <class T>
const T &Body(const void *body) {
  return *static_cast<const T *>(body);
}

core::StopAttributionView DecodeRequestAttributionView(const link::RequestAttribution &value) {
  core::RequestTransportDTO transport;
  switch (value.transport()) {
    case link::AttributionTransport::ros: transport = core::RequestTransportDTO::kRos; break;
    case link::AttributionTransport::http: transport = core::RequestTransportDTO::kHttp; break;
    case link::AttributionTransport::internal: transport = core::RequestTransportDTO::kInternal; break;
    case link::AttributionTransport::ws: transport = core::RequestTransportDTO::kWs; break;
    case link::AttributionTransport::mcp: transport = core::RequestTransportDTO::kMcp; break;
    default: RefuseField("attribution.transport", core::ProblemKind::unsupported);
  }
  core::RequestAssuranceDTO assurance;
  switch (value.assurance()) {
    case link::AttributionAssurance::unverified: assurance = core::RequestAssuranceDTO::kUnverified; break;
    case link::AttributionAssurance::externally_authenticated:
      assurance = core::RequestAssuranceDTO::kExternallyAuthenticated;
      break;
    default: RefuseField("attribution.assurance", core::ProblemKind::unsupported);
  }
  const auto principal = OptStrView(value.principal_id(), "principal_id", kMaximumIdentityBytes);
  if (assurance == core::RequestAssuranceDTO::kUnverified && principal)
    RefuseField("attribution", core::ProblemKind::invalid_value);
  core::ClientAddressDTO client_address{};
  if (const auto *text = value.client_address()) {
    const auto address = core::ParseClientAddress(text->string_view());
    if (!address) RefuseField("attribution.client_address", core::ProblemKind::invalid_value);
    client_address = *address;
  }
  return {transport, assurance, principal, client_address};
}

void DecodeRequestAttributionInto(const link::RequestAttribution &value,
                                  core::RequestAttributionDTO &attribution,
                                  std::string &principal_storage) {
  const auto decoded = DecodeRequestAttributionView(value);
  AssignOptionalString(attribution.principal_id, principal_storage, decoded.principal_id);
  attribution.transport = decoded.transport;
  attribution.assurance = decoded.assurance;
  attribution.client_address = decoded.client_address;
}

}  // namespace

core::RequestAttributionDTO DecodeRequestAttribution(const link::RequestAttribution &value) {
  core::RequestAttributionDTO attribution;
  std::string principal_storage;
  DecodeRequestAttributionInto(value, attribution, principal_storage);
  return attribution;
}

void StopCommandDecoder::prepare() {
  if (command_.program_selection) return;
  auto &request = command_.program_selection.emplace(core::ProgramExecutionSelectionRequestDTO{
      {}, core::ProgramRunNumber(0U), {}, {}});
  request.request_context.source_label.reserve(kMaximumIdentityBytes);
  selection_principal_.reserve(kMaximumIdentityBytes);
  stopped_by_storage_.reserve(kMaximumIdentityBytes);

  operation_targets_.reserve(core::kMaximumStopSelectorTargets);
  component_targets_.reserve(core::kMaximumStopSelectorTargets);
  resource_targets_.reserve(core::kMaximumStopSelectorTargets);

  command_.cell_wide_stop.emplace().request_context.source_label.reserve(kMaximumIdentityBytes);
  cell_principal_.reserve(kMaximumIdentityBytes);
  command_.program_run_end.emplace(core::ProgramRunEndIntentDTO{{}, core::ProgramRunNumber(0U), {}})
      .request_context.source_label.reserve(kMaximumIdentityBytes);
  program_end_principal_.reserve(kMaximumIdentityBytes);
  auto &recognized = command_.recognized_stop.emplace();
  recognized.recognized_route.reserve(RecognizedStopRoute(link::RecognizedStopRoute::stop_all).size());
  recognized.reason.reserve(kMaximumIdentityBytes);
  recognized_principal_.reserve(kMaximumIdentityBytes);
  recognized_source_.reserve(kMaximumIdentityBytes);
}

Command &StopCommandDecoder::decode_selection(const link::StopProgramSelectionCommand &wire) {
  command_.kind = CommandKind::kStopProgramSelection;
  const auto &request = *wire.request();
  auto &decoded = *command_.program_selection;
  DecodeRequestAttributionInto(*wire.attribution(), decoded.attribution, selection_principal_);
  CheckProgramSelection(command_.kind, decoded.attribution, request);

  DecodeRequestContextInto(*request.request_context(), decoded.request_context);
  decoded.program_run_id = core::ProgramRunNumber(Count(request.program_run_id(), "program_run_id", 1U));
  const auto *groups = request.group_ids();
  const auto count = TextArraySize(groups, groups_.size());
  for (flatbuffers::uoffset_t index = 0U; index < count; ++index)
    groups_[index] = TextArrayItem(groups->Get(index));
  command_.selection_groups = {groups_.data(), count};

  if (decoded.stopped_by_node_instance_id) {
    stopped_by_storage_ = std::move(*decoded.stopped_by_node_instance_id).take_value();
    decoded.stopped_by_node_instance_id.reset();
  }
  if (const auto *node = request.stopped_by_node_instance_id()) {
    stopped_by_storage_.assign(StrView(node, "stopped_by_node_instance_id"));
    decoded.stopped_by_node_instance_id.emplace(std::move(stopped_by_storage_));
  }
  return command_;
}

Command &StopCommandDecoder::decode_stop(const link::StopCommand &wire) {
  command_.kind = CommandKind::kStop;
  const auto &request = *wire.request();
  const auto attribution = DecodeRequestAttributionView(*wire.attribution());
  CheckStopSelector(request);
  if (const auto *operations = request.operations()) {
    CheckStopTargets(*operations, "stop.request.operations");
    operation_targets_.clear();
    for (const auto *row : *operations)
      operation_targets_.push_back(DecodeStopOperationTarget(*row));
    stop_intent_.selector = std::span<const core::StopOperationTargetDTO>(operation_targets_);
  } else if (const auto *components = request.components()) {
    CheckStopTargets(*components, "stop.request.components");
    component_targets_.clear();
    for (const auto *row : *components)
      component_targets_.push_back(DecodeStopComponentTarget(*row));
    stop_intent_.selector = core::StopComponentTargets{
        std::span<const core::StopComponentTargetView>(component_targets_)};
  } else {
    const auto *rows = request.resources();
    CheckStopTargets(*rows, "stop.request.resources");
    resource_targets_.clear();
    for (const auto *row : *rows)
      resource_targets_.push_back(DecodeStopResourceTarget(*row));
    stop_intent_.selector = core::StopResourceTargets{
        std::span<const core::StopResourceTargetView>(resource_targets_)};
  }
  const auto &context = *request.request_context();
  stop_intent_.request_key = Key(context.request_key(), "request_key");
  stop_intent_.source_label = StrView(context.source_label(), "source_label");
  stop_intent_.reason = OptStrView(request.reason(), "reason", kMaximumReasonBytes);
  stop_intent_.attribution = attribution;
  command_.stop_view = &stop_intent_;
  return command_;
}

bool StopCommandDecoder::handles(const link::Command type) noexcept {
  switch (type) {
    case link::Command::stop:
    case link::Command::stop_program_selection:
    case link::Command::stop_program_run:
    case link::Command::stop_all:
    case link::Command::halt:
    case link::Command::cell_stop:
    case link::Command::recognized_stop: return true;
    default: return false;
  }
}

Command &StopCommandDecoder::decode(const link::Command type, const void *body) {
  using link::Command;
  command_.selection_groups = {};
  command_.stop_view = nullptr;
  const auto cell_stop = [&](const CommandKind kind, const auto &wire) -> host_detail::Command & {
    command_.kind = kind;
    auto &decoded = *command_.cell_wide_stop;
    DecodeRequestAttributionInto(*wire.attribution(), decoded.attribution, cell_principal_);
    if (kind == CommandKind::kCellStop && !IsInternalOwner(decoded.attribution))
      RefuseField("cell_stop.attribution", core::ProblemKind::not_allowed);
    DecodeRequestContextInto(*wire.request()->request_context(), decoded.request_context);
    return command_;
  };
  switch (type) {
    case Command::stop_program_selection:
      return decode_selection(Body<link::StopProgramSelectionCommand>(body));
    case Command::stop_program_run: {
      const auto &wire = Body<link::StopProgramRunCommand>(body);
      command_.kind = CommandKind::kStopProgramRun;
      auto &decoded = *command_.program_run_end;
      DecodeRequestAttributionInto(*wire.attribution(), decoded.attribution, program_end_principal_);
      if (!IsInternalOwner(decoded.attribution))
        RefuseField("stop_program_run.attribution", core::ProblemKind::not_allowed);
      DecodeRequestContextInto(*wire.request()->request_context(), decoded.request_context);
      decoded.program_run_id = core::ProgramRunNumber(Count(wire.request()->program_run_id(), "program_run_id", 1U));
      return command_;
    }
    case Command::stop_all: return cell_stop(CommandKind::kStopAll, Body<link::StopAllCommand>(body));
    case Command::halt: return cell_stop(CommandKind::kHalt, Body<link::HaltCommand>(body));
    case Command::cell_stop: return cell_stop(CommandKind::kCellStop, Body<link::CellStopCommand>(body));
    case Command::recognized_stop: {
      const auto &wire = Body<link::RecognizedStopCommand>(body);
      command_.kind = CommandKind::kRecognizedStop;
      auto &decoded = *command_.recognized_stop;
      decoded.recognized_route.assign(RecognizedStopRoute(wire.recognized_route()));
      decoded.request_key = Key(wire.request_key(), "request_key");
      DecodeRequestAttributionInto(*wire.attribution(), decoded.attribution, recognized_principal_);
      decoded.reason.assign(StrView(wire.reason(), "reason"));
      AssignOptionalString(decoded.source_label, recognized_source_,
                           OptStrView(wire.source_label(), "source_label", kMaximumIdentityBytes));
      return command_;
    }
    case Command::stop: return decode_stop(Body<link::StopCommand>(body));
    default: RefuseField("command", core::ProblemKind::unsupported);
  }
}

core::IoWatchRegistrationDTO DecodeIoWatchRegistration(const link::IoWatchRegistration &value) {
  const auto &scope = *value.scope();
  auto node = DecodeNode(*scope.node(), "scope.node");
  return {IoCount(value.catalog_generation(), 1U, "catalog_generation"),
          IoCount(value.registration_id(), 1U, "registration_id"),
          {core::ProgramRunNumber(Count(scope.program_run_id(), "program_run_id", 1U)), std::move(node)}};
}

core::SceneRevision DecodePreparationScene(const link::SceneRevision &value) {
  return DecodeSceneRevision(value);
}

core::OperationIntentDTO DecodeOperation(const link::OperationIntent &value,
                                         const core::RequestAttributionDTO &attribution) {
  std::optional<core::ManualProgramHandoverContextDTO> manual_handover;
  if (const auto *context = value.manual_handover())
    manual_handover = core::ManualProgramHandoverContextDTO{
        core::ProgramRunNumber(Count(context->program_run_id(), "program_run_id", 1U)),
        core::CellAdmissionClaimGeneration(Count(context->claim_generation(), "claim_generation", 1U)),
        Count(context->hold_revision(), "hold_revision", 0U)};
  const auto &participant_values = *value.participants();
  if (participant_values.size() != 1U) RefuseField("operation.participants", core::ProblemKind::cardinality);
  std::vector<core::OperationParticipantIntentDTO> participants;
  participants.reserve(participant_values.size());
  for (const auto *participant : participant_values) {
    auto execution_scope = DecodeProgramExecutionScope(participant->execution_scope(), attribution);
    std::optional<core::ActionSpanDTO> action_span;
    if (const auto *span = participant->action_span()) action_span = DecodeActionSpan(*span);
    auto payload = DecodeParticipantPayload(participant->payload_type(), participant->payload());
    core::CapabilityId capability(Str(participant->required_capability_id(), "required_capability_id"));
    participants.push_back(core::OperationParticipantIntentDTO{
        DecodeTarget(*participant->target()), std::move(capability), std::move(action_span),
        std::move(payload), std::move(execution_scope)});
  }
  std::optional<core::SceneRevision> expected_scene;
  if (const auto *scene = value.expected_scene_revision()) expected_scene = DecodeSceneRevision(*scene);
  core::OperationIntentDTO result{
      DecodeRequestContext(*value.request_context()),
      core::ProgramRevision(Str(value.program_revision(), "program_revision")),
      core::ProgramBindingId(Str(value.program_binding_id(), "program_binding_id")),
      OptRun(value.program_run_id()),
      core::GraphRevision(Str(value.expected_graph_revision(), "expected_graph_revision")),
      core::RetainedBundleId(Str(value.expected_retained_bundle_id(), "expected_retained_bundle_id")),
      std::move(expected_scene),
      std::move(participants),
      attribution,
      std::move(manual_handover)};
  if (result.manual_handover) {
    const auto valid = core::validate_operation_intent(result);
    if (!valid.ok()) throw core::TypedError(valid.error());
  }
  return result;
}

const link::ExecutionCommand *VerifiedExecutionCommand(const std::string_view bytes) noexcept {
  flatbuffers::Verifier::Options options;
  options.max_depth = link::catalog::kExecutionCommandVerifierMaxDepth;
  options.max_tables = link::catalog::kExecutionCommandVerifierMaxTables;
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size(),
                                 options);
  return link::VerifyExecutionCommandBuffer(verifier) ? link::GetExecutionCommand(bytes.data())
                                                      : nullptr;
}

Command DecodeCommand(const link::Command type, const void *body) {
  using link::Command;
  switch (type) {
    case Command::publish_program_bbkeys: {
      const auto &command = Body<link::PublishProgramBbkeysCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(), "publish_program_bbkeys.attribution"));
      host_detail::Command decoded{CommandKind::kPublishProgramBlackboard};
      decoded.blackboard_publication = DecodeBlackboardPublication(*command.request());
      return decoded;
    }
    case Command::set_mock_io_run_paused: {
      const auto &command = Body<link::SetMockIoRunPausedCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(), "set_mock_io_run_paused.attribution"));
      const auto &request = *command.request();
      if (request.schema_version() != link::MockIoRunPauseSchema::v2)
        RefuseField("set_mock_io_run_paused.schema_version", core::ProblemKind::version_unsupported);
      std::vector<core::ProgramNodeInstanceId> held_nodes;
      held_nodes.reserve(request.held_node_instance_ids()->size());
      for (const auto *id : *request.held_node_instance_ids()) {
        if (!(id->size() != 0U && id->size() <= 128U &&
              id->string_view().find('\0') == std::string_view::npos &&
              (held_nodes.empty() || held_nodes.back().value() < id->string_view())))
          RefuseField("set_mock_io_run_paused.held_node_instance_ids", core::ProblemKind::not_canonical);
        held_nodes.emplace_back(id->str());
      }
      host_detail::Command decoded{CommandKind::kSetMockIoRunPaused};
      decoded.mock_run_simulation_pause = core::ProgramRunMockSimulationPauseRequestDTO{
          {core::ProgramBindingId(Str(request.program_binding_id(), "program_binding_id")),
           core::CellAdmissionClaimGeneration(Count(request.claim_generation(), "claim_generation", 1U)),
           core::ProgramRunNumber(Count(request.program_run_id(), "program_run_id", 1U))},
          IoCount(request.run_revision(), 1U, "run_revision"), request.paused(), std::move(held_nodes)};
      return decoded;
    }
    case Command::start_mock_io_node_simulation:
    case Command::end_mock_io_node_simulation: {
      const bool ending = type == Command::end_mock_io_node_simulation;
      const auto *attribution = ending ? Body<link::EndMockIoNodeSimulationCommand>(body).attribution()
                                       : Body<link::StartMockIoNodeSimulationCommand>(body).attribution();
      static_cast<void>(
          InternalAttribution(attribution, "mock_io_node_simulation.attribution"));
      const auto scope = [](const auto &request) {
        core::ProgramNodeExecutionScopeDTO node{
            core::ProgramNodeInstanceId(Str(request.node_instance_id(), "node_instance_id")),
            core::NodeAttemptNumber(Count(request.node_attempt_id(), "node_attempt_id", 1U))};
        if (!core::valid_program_node_execution_scope(node))
          RefuseField("mock_io_node_simulation.node", core::ProblemKind::invalid_value);
        return core::ProgramNodeMockSimulationScopeDTO{
            core::ProgramBindingId(Str(request.program_binding_id(), "program_binding_id")),
            core::CellAdmissionClaimGeneration(Count(request.claim_generation(), "claim_generation", 1U)),
            core::ProgramRunNumber(Count(request.program_run_id(), "program_run_id", 1U)), std::move(node),
            IoCount(request.node_start_index(), 1U, "node_start_index")};
      };
      if (ending) {
        const auto &request = *Body<link::EndMockIoNodeSimulationCommand>(body).request();
        if (request.schema_version() != link::MockIoNodeEndSchema::v2)
          RefuseField("end_mock_io_node_simulation.schema_version", core::ProblemKind::version_unsupported);
        host_detail::Command decoded{CommandKind::kEndMockIoNodeSimulation};
        decoded.mock_node_simulation_end = scope(request);
        return decoded;
      }
      const auto &request = *Body<link::StartMockIoNodeSimulationCommand>(body).request();
      if (request.schema_version() != link::MockIoNodeStartSchema::v3)
        RefuseField("start_mock_io_node_simulation.schema_version", core::ProblemKind::version_unsupported);
      host_detail::Command decoded{CommandKind::kStartMockIoNodeSimulation};
      decoded.mock_node_simulation = core::ProgramNodeMockSimulationRequestDTO{
          scope(request), DecodeMockSimulationSignals(*request.signals())};
      return decoded;
    }
    case Command::set_mock_io_input: {
      const auto &command = Body<link::SetMockIoInputCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(), "set_mock_io_input.attribution"));
      const auto &request = *command.request();
      if (request.schema_version() != link::MockIoInputRequestSchema::v3)
        RefuseField("set_mock_io_input.schema_version", core::ProblemKind::version_unsupported);
      auto binding = core::ProgramBindingId(Str(request.program_binding_id(), "program_binding_id"));
      auto reference = DecodeSignal(*request.signal());
      auto source_epoch = core::IoSourceIncarnation(Str(request.expected_source_epoch(), "expected_source_epoch"));
      host_detail::Command decoded{CommandKind::kSetMockIoInput};
      decoded.mock_io_input_set = MockIoInputSetRequest{
          {std::move(binding), std::nullopt, {}, {}, {}, std::move(reference)},
          std::move(source_epoch), request.value()};
      return decoded;
    }
    case Command::set_carried_object_lost: {
      const auto &command = Body<link::SetCarriedObjectLostCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(),
                                            "set_carried_object_lost.attribution"));
      const auto &request = *command.request();
      CarriedObjectLostSetRequest decoded_request{
          core::ControllableComponentId(Str(request.controllable_component_id(), "controllable_component_id")),
          core::CommandTargetId(Str(request.command_target_id(), "command_target_id")),
          request.level(),
          OptStr(request.carried_object_attachment_id(), "carried_object_attachment_id"),
          OptStr(request.scene_resource_id(), "scene_resource_id"),
          OptStr(request.loss_event_id(), "loss_event_id"),
          OptStr(request.set_key(), "set_key")};
      const bool identified = decoded_request.carried_object_attachment_id &&
                              decoded_request.scene_resource_id && decoded_request.loss_event_id;
      const bool anonymous = !decoded_request.carried_object_attachment_id &&
                             !decoded_request.scene_resource_id && !decoded_request.loss_event_id &&
                             !decoded_request.set_key;
      if (!(decoded_request.level ? identified : anonymous))
        RefuseField("set_carried_object_lost", core::ProblemKind::incomplete);
      host_detail::Command decoded{CommandKind::kSetCarriedObjectLost};
      decoded.carried_object_lost_set = std::move(decoded_request);
      return decoded;
    }
    case Command::register_io_watch: {
      const auto &command = Body<link::RegisterIoWatchCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(), "io_watch.attribution"));
      return DecodeIoWatchRequest(*command.request());
    }
    case Command::read_io_watch: {
      const auto &command = Body<link::ReadIoWatchCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(), "io_watch.attribution"));
      host_detail::Command decoded{CommandKind::kReadIoWatch};
      decoded.io_watch_registration = DecodeIoWatchRegistration(*command.registration());
      return decoded;
    }
    case Command::release_io_watch: {
      const auto &command = Body<link::ReleaseIoWatchCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(), "io_watch.attribution"));
      if (!(command.registration() == nullptr || command.scope_request() == nullptr))
        RefuseField("release_io_watch", core::ProblemKind::unknown_member);
      host_detail::Command decoded{CommandKind::kReleaseIoWatch};
      if (command.scope_request() != nullptr) {
        decoded.io_watch_scope_release = DecodeIoWatchScopeRelease(*command.scope_request());
      } else {
        if (command.registration() == nullptr)
          RefuseField("release_io_watch.registration", core::ProblemKind::missing);
        decoded.io_watch_registration = DecodeIoWatchRegistration(*command.registration());
      }
      return decoded;
    }
    case Command::stop_program_selection: {
      const auto &command = Body<link::StopProgramSelectionCommand>(body);
      return ProgramSelection(CommandKind::kStopProgramSelection, *command.attribution(),
                              *command.request(), std::nullopt);
    }
    case Command::start_program_selection: {
      const auto &command = Body<link::StartProgramSelectionCommand>(body);
      return ProgramSelection(CommandKind::kStartProgramSelection, *command.attribution(),
                              *command.request(), command.expected_hold_revision());
    }
    case Command::release_program_selection: {
      const auto &command = Body<link::ReleaseProgramSelectionCommand>(body);
      return ProgramSelection(CommandKind::kReleaseProgramSelection, *command.attribution(),
                              *command.request(), command.expected_hold_revision());
    }
    case Command::check_program_node_motion_attention: {
      const auto &command = Body<link::CheckProgramNodeMotionAttentionCommand>(body);
      const auto attribution = InternalAttribution(command.attribution(),
                                                   "check_program_node_motion_attention.attribution");
      const auto &request = *command.request();
      if (request.schema_version() != link::ProgramNodeMotionAttentionCheckSchema::v2)
        RefuseField("check_program_node_motion_attention.schema_version",
                    core::ProblemKind::version_unsupported);
      host_detail::Command decoded{CommandKind::kCheckProgramNodeMotionAttention};
      decoded.program_node_attention = core::ProgramNodeMotionAttentionCheckDTO{
          DecodeRequestContext(*request.request_context()),
          core::ProgramRunNumber(Count(request.program_run_id(), "program_run_id", 1U)),
          core::ProgramNodeInstanceId(Str(request.node_instance_id(), "node_instance_id")), attribution};
      return decoded;
    }
    case Command::read_volatile_motion_trace: {
      const auto &command = Body<link::ReadVolatileMotionTraceCommand>(body);
      static_cast<void>(DecodeRequestAttribution(*command.attribution()));
      host_detail::Command decoded{CommandKind::kReadVolatileMotionTrace};
      decoded.trace_allowance_bytes = Count(command.allowance_bytes(), "allowance_bytes", 1U);
      if (decoded.trace_allowance_bytes > 5U * 1024U * 1024U)
        RefuseField("read_volatile_motion_trace.allowance_bytes", core::ProblemKind::too_large);
      if (const auto cursor = OptStrView(command.cursor(), "cursor",
                                         ros2_control_execution::MotionTraceCursor::kMaximumTextBytes)) {
        if (!ros2_control_execution::MotionTraceCursor::Parse(*cursor))
          RefuseField("read_volatile_motion_trace.cursor", core::ProblemKind::invalid_value);
        decoded.trace_cursor = std::string(*cursor);
      }
      return decoded;
    }
    case Command::mark_signal_recording: {
      const auto &command = Body<link::MarkSignalRecordingCommand>(body);
      static_cast<void>(DecodeRequestAttribution(*command.attribution()));
      host_detail::Command decoded{CommandKind::kMarkSignalRecording};
      decoded.signal_mark_reason = Str(command.reason(), "reason");
      if (decoded.signal_mark_reason.empty() || decoded.signal_mark_reason.size() > 256U)
        RefuseField("mark_signal_recording.reason", core::ProblemKind::out_of_range);
      return decoded;
    }
    case Command::read_program_execution_scope: {
      host_detail::Command decoded{CommandKind::kReadProgramExecutionScope};
      decoded.program_run_id = core::ProgramRunNumber(
          Count(Body<link::ReadProgramExecutionScopeCommand>(body).program_run_id(), "program_run_id", 1U));
      return decoded;
    }
    case Command::register_program_run_capture: {
      const auto &capture = *Body<link::RegisterProgramRunCaptureCommand>(body).capture();
      if (capture.schema_version() != link::ProgramRunExecutionCaptureSchema::v2)
        RefuseField("register_program_run_capture.schema_version", core::ProblemKind::version_unsupported);
      host_detail::Command decoded{CommandKind::kRegisterProgramCapture};
      decoded.program_capture = core::ProgramRunExecutionCaptureDTO{
          core::CellAdmissionClaimGeneration(Count(capture.claim_generation(), "claim_generation", 1U)),
          core::ProgramRunNumber(Count(capture.program_run_id(), "program_run_id", 1U)),
          core::ProgramRevision(Str(capture.program_revision(), "program_revision")),
          core::ProgramBindingId(Str(capture.program_binding_id(), "program_binding_id")),
          core::RetainedBundleId(Str(capture.retained_bundle_id(), "retained_bundle_id")),
          core::GraphRevision(Str(capture.graph_revision(), "graph_revision")),
          {}};
      return decoded;
    }
    case Command::status: return host_detail::Command{CommandKind::kStatus};
    case Command::identity: return host_detail::Command{CommandKind::kIdentity};
    case Command::reset_robot_position_capability:
      return host_detail::Command{CommandKind::kResetRobotPositionCapability};
    case Command::reset_robot_position: {
      const auto &command = Body<link::ResetRobotPositionCommand>(body);
      const auto &authorization = *command.authorization();
      const auto cycle_claim =
          OptCount(authorization.cycle_claim_generation(), "cycle_claim_generation", 1U);
      const auto reference =
          OptStr(authorization.terminal_or_settlement_reference(), "terminal_or_settlement_reference");
      const auto reset_claim =
          OptCount(authorization.reset_claim_generation(), "reset_claim_generation", 1U);
      core::ProgramResetPositionAuthorizationDTO grant{
          Count(authorization.cycle_generation(), "cycle_generation", 1U),
          Key(authorization.request_key(), "request_key"),
          core::ContentDigest(Str(authorization.request_payload_digest(), "request_payload_digest")),
          OptRun(authorization.program_run_id()),
          cycle_claim ? std::optional{core::CellAdmissionClaimGeneration(*cycle_claim)} : std::nullopt,
          reference ? std::optional{core::ContentDigest(*reference)} : std::nullopt,
          reset_claim ? std::optional{core::CellAdmissionClaimGeneration(*reset_claim)} : std::nullopt,
          DecodeProgramCycleStatus(*authorization.program_cycle_status())};
      if (!core::ValidateProgramResetPositionAuthorization(grant).ok())
        RefuseField("reset_robot_position.authorization", core::ProblemKind::invalid_value);
      const auto &expected = *command.expected_deployment_identity();
      host_detail::Command decoded{CommandKind::kResetRobotPosition};
      decoded.reset_robot_position = ProgramResetPositionRequest{
          std::move(grant), StartId(expected.application_start_id(), "application_start_id"),
          core::ActiveBundlePublicationGeneration(
              Count(expected.active_publication_generation(), "active_publication_generation", 1U)),
          core::RetainedBundleId(Str(expected.retained_bundle_id(), "retained_bundle_id")),
          core::GraphRevision(Str(expected.graph_revision(), "graph_revision"))};
      return decoded;
    }
    case Command::targets: return host_detail::Command{CommandKind::kTargets};
    case Command::resolve_attach_active_tcp: {
      const auto &command = Body<link::ResolveAttachActiveTcpCommand>(body);
      host_detail::Command decoded{CommandKind::kResolveAttachActiveTcp};
      decoded.attach_binding_id = core::ProgramBindingId(Str(command.program_binding_id(), "program_binding_id"));
      decoded.attach_holder = DecodeTarget(*command.target());
      return decoded;
    }
    case Command::read_active_tcp:
      return host_detail::Command{Body<link::ReadActiveTcpCommand>(body).ordered().value_or(false)
                                      ? CommandKind::kReadActiveTcpOrdered
                                      : CommandKind::kReadActiveTcp};
    case Command::reset_active_tcp:
      static_cast<void>(InternalAttribution(Body<link::ResetActiveTcpCommand>(body).attribution(),
                                            "reset_active_tcp.attribution"));
      return host_detail::Command{CommandKind::kResetActiveTcp};
    case Command::query_target:
      return QueryTarget(Body<link::QueryTargetCommand>(body));
    case Command::query_operation: {
      const auto &query = *Body<link::QueryOperationCommand>(body).query();
      if (query.schema_version() != link::ProgramOperationQuerySchema::v3)
        RefuseField("query_operation.schema_version", core::ProblemKind::version_unsupported);
      host_detail::Command decoded{CommandKind::kQueryOperation};
      decoded.operation_query = ProgramOperationQuery{
          core::ProgramBindingId(Str(query.program_binding_id(), "program_binding_id")),
          core::ProgramRunNumber(Count(query.program_run_id(), "program_run_id", 1U)),
          DecodeTarget(*query.target())};
      return decoded;
    }
    case Command::control_state: return host_detail::Command{CommandKind::kControlState};
    case Command::observation: {
      // A wholly null cursor is the initial read: answered like the plain
      // observation (ObservationResponseAfter returns the current projection
      // at once for it).
      const auto &command = Body<link::ObservationCommand>(body);
      const auto start = OptStr(command.after_application_start_id(), "after_application_start_id");
      const auto source_epoch = OptStr(command.after_source_epoch(), "after_source_epoch");
      const auto source_sequence = OptCount(command.after_source_sequence(), "after_source_sequence", 0U);
      const bool initial = !start && !source_epoch && !source_sequence;
      const bool complete = start && source_epoch && source_sequence;
      if (!(initial || complete)) RefuseField("observation", core::ProblemKind::incomplete);
      host_detail::Command decoded{CommandKind::kObservation};
      if (complete) {
        decoded.observation_cursor_supplied = true;
        decoded.observation_after_application_start_id = core::ParseApplicationStartId(*start);
        if (!decoded.observation_after_application_start_id.has_value())
          RefuseField("observation.after_application_start_id", core::ProblemKind::invalid_identifier);
        decoded.observation_after_source_epoch = *source_epoch;
        decoded.observation_after_source_sequence = *source_sequence;
      }
      return decoded;
    }
    case Command::events: {
      const auto &command = Body<link::EventsCommand>(body);
      const auto limit = Count(command.limit(), "limit", 1U);
      if (limit > kMaximumEventPage) RefuseField("events.limit", core::ProblemKind::too_large);
      host_detail::Command decoded{CommandKind::kEvents};
      decoded.after_sequence = Count(command.after_sequence(), "after_sequence", 0U);
      decoded.event_limit = static_cast<std::size_t>(limit);
      return decoded;
    }
    case Command::read: {
      host_detail::Command decoded{CommandKind::kRead};
      decoded.operation_id =
          core::OperationNumber(Count(Body<link::ReadCommand>(body).operation_id(), "operation_id", 1U));
      return decoded;
    }
    case Command::read_stop: {
      const auto &command = Body<link::ReadStopCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(), "read_stop.attribution"));
      host_detail::Command decoded{CommandKind::kReadStop};
      decoded.stop_event_id = core::StopEventId(Count(command.event_id(), "event_id", 1U));
      if (const auto known = command.known_state(); known.has_value()) {
        if (!(*known == link::StopStatusState::pending || *known == link::StopStatusState::complete))
          RefuseField("read_stop.known_state", core::ProblemKind::unsupported);
        decoded.stop_known_complete = *known == link::StopStatusState::complete;
      }
      return decoded;
    }
    case Command::get_operation_recovery: {
      host_detail::Command decoded{CommandKind::kGetOperationRecovery};
      decoded.operation_id = core::OperationNumber(
          Count(Body<link::GetOperationRecoveryCommand>(body).operation_id(), "operation_id", 1U));
      return decoded;
    }
    case Command::apply_operation_recovery: {
      const auto &command = Body<link::ApplyOperationRecoveryCommand>(body);
      host_detail::Command decoded{CommandKind::kApplyOperationRecovery};
      decoded.operation_id = core::OperationNumber(Count(command.operation_id(), "operation_id", 1U));
      decoded.expected_operation_revision = core::OperationRevision(
          Count(command.expected_operation_revision(), "expected_operation_revision", 1U));
      decoded.operation_recovery = DecodeOperationRecoveryRequest(*command.request());
      return decoded;
    }
    case Command::close_operation: {
      const auto &command = Body<link::CloseOperationCommand>(body);
      host_detail::Command decoded{CommandKind::kCloseOperation};
      decoded.operation_id = core::OperationNumber(Count(command.operation_id(), "operation_id", 1U));
      decoded.expected_operation_revision = core::OperationRevision(
          Count(command.expected_operation_revision(), "expected_operation_revision", 1U));
      decoded.operation_close = core::KernelCloseRequestDTO{
          Key(command.request_key(), "request_key"),
          Str(command.principal_id(), "principal_id", true),
          OptCount(command.expected_assessment_revision(), "expected_assessment_revision", 1U),
          Count(command.expected_control_command_epoch(), "expected_control_command_epoch", 0U),
          Count(command.expected_execution_id(), "expected_execution_id", 1U),
          Str(command.reason(), "reason", true)};
      return decoded;
    }
    case Command::get_runtime_scale_control: {
      host_detail::Command decoded{CommandKind::kGetRuntimeScaleControl};
      decoded.runtime_scale_control_selector =
          DecodeRuntimeScaleControlSelector(*Body<link::GetRuntimeScaleControlCommand>(body).selector());
      return decoded;
    }
    case Command::submit: {
      const auto &command = Body<link::SubmitCommand>(body);
      return OperationCommand(CommandKind::kSubmit, *command.attribution(), *command.operation(), false);
    }
    case Command::preview_motion: {
      const auto &command = Body<link::PreviewMotionCommand>(body);
      return OperationCommand(CommandKind::kPreviewMotion, *command.attribution(), *command.operation(), true);
    }
    case Command::read_manual_handover: {
      const auto &command = Body<link::ReadManualHandoverCommand>(body);
      return OperationCommand(CommandKind::kReadManualHandover, *command.attribution(),
                              *command.operation(), true);
    }
    case Command::preview_capability_command: {
      const auto &command = Body<link::PreviewCapabilityCommandCommand>(body);
      return OperationCommand(CommandKind::kPreviewCapabilityCommand, *command.attribution(),
                              *command.operation(), true);
    }
    case Command::plan_pick: {
      const auto &command = Body<link::PlanPickCommand>(body);
      host_detail::Command decoded{CommandKind::kPlanPick};
      decoded.pick_planning =
          DecodePickPlanningIntent(*command.intent(), DecodeRequestAttribution(*command.attribution()));
      return decoded;
    }
    case Command::read_planning_job:
      return PlanningJob(CommandKind::kReadPlanningJob, Body<link::ReadPlanningJobCommand>(body).job_id());
    case Command::cancel_planning_job:
      return PlanningJob(CommandKind::kCancelPlanningJob, Body<link::CancelPlanningJobCommand>(body).job_id());
    case Command::release_planning_job:
      return PlanningJob(CommandKind::kReleasePlanningJob,
                         Body<link::ReleasePlanningJobCommand>(body).job_id());
    case Command::plan_place: {
      const auto &command = Body<link::PlanPlaceCommand>(body);
      host_detail::Command decoded{CommandKind::kPlanPlace};
      decoded.place_planning =
          DecodePlacePlanningIntent(*command.intent(), DecodeRequestAttribution(*command.attribution()));
      return decoded;
    }
    case Command::stop: {
      const auto &command = Body<link::StopCommand>(body);
      host_detail::Command decoded{CommandKind::kStop};
      decoded.stop = DecodeStopIntent(*command.request(), DecodeRequestAttribution(*command.attribution()));
      return decoded;
    }
    case Command::stop_program_run: {
      const auto &command = Body<link::StopProgramRunCommand>(body);
      const auto attribution = InternalAttribution(command.attribution(),
                                                   "stop_program_run.attribution");
      const auto &request = *command.request();
      host_detail::Command decoded{CommandKind::kStopProgramRun};
      decoded.program_run_end = core::ProgramRunEndIntentDTO{
          DecodeRequestContext(*request.request_context()),
          core::ProgramRunNumber(Count(request.program_run_id(), "program_run_id", 1U)), attribution};
      return decoded;
    }
    case Command::release_halt: {
      const auto &command = Body<link::ReleaseHaltCommand>(body);
      static_cast<void>(InternalAttribution(command.attribution(), "release_halt.attribution"));
      host_detail::Command decoded{CommandKind::kReleaseHalt};
      decoded.program_run_id = core::ProgramRunNumber(Count(command.program_run_id(), "program_run_id", 1U));
      decoded.expected_hold_revision = Count(command.expected_hold_revision(), "expected_hold_revision", 0U);
      return decoded;
    }
    case Command::stop_all: {
      const auto &command = Body<link::StopAllCommand>(body);
      return CellWideStop(CommandKind::kStopAll, *command.attribution(), *command.request());
    }
    case Command::halt: {
      const auto &command = Body<link::HaltCommand>(body);
      return CellWideStop(CommandKind::kHalt, *command.attribution(), *command.request());
    }
    case Command::cell_stop: {
      const auto &command = Body<link::CellStopCommand>(body);
      return CellWideStop(CommandKind::kCellStop, *command.attribution(), *command.request());
    }
    case Command::recognized_stop: {
      const auto &command = Body<link::RecognizedStopCommand>(body);
      const auto route = RecognizedStopRoute(command.recognized_route());
      host_detail::Command decoded{CommandKind::kRecognizedStop};
      decoded.recognized_stop = RecognizedStopCommand{
          Key(command.request_key(), "request_key"), DecodeRequestAttribution(*command.attribution()),
          std::string(route), Str(command.reason(), "reason"), OptStr(command.source_label(), "source_label")};
      return decoded;
    }
    case Command::read_component_model: return host_detail::Command{CommandKind::kReadComponentModel};
    case Command::component_recovery_preflight: {
      host_detail::Command decoded{CommandKind::kComponentRecoveryPreflight};
      decoded.component_id =
          Str(Body<link::ComponentRecoveryPreflightCommand>(body).request()->component_id(), "component_id");
      return decoded;
    }
    case Command::component_action:
      return ComponentAction(*Body<link::ComponentActionCommand>(body).request());
    case Command::set_rule_active: {
      const auto &command = Body<link::SetRuleActiveCommand>(body);
      host_detail::Command decoded{CommandKind::kSetRuleActive};
      decoded.rule_id = core::InterruptPolicyId(Str(command.rule_id(), "rule_id"));
      decoded.rule_active = command.active();
      return decoded;
    }
    case Command::reset_rule_activation: return host_detail::Command{CommandKind::kResetRuleActivation};
    case Command::clear_outside_change: {
      const auto &command = Body<link::ClearOutsideChangeCommand>(body);
      host_detail::Command decoded{CommandKind::kClearOutsideChange};
      decoded.outside_change_output = core::IoSignalId{
          core::ControllableComponentId(Str(command.controllable_component_id(), "controllable_component_id")),
          Str(command.signal_name(), "signal_name")};
      return decoded;
    }
    case Command::set_io_output: {
      const auto &request = *Body<link::SetIoOutputCommand>(body).request();
      const bool manual = ManualOrigin(request.origin(), "set I/O output");
      auto [signal, value] = DecodeIoOutputWrite(request.signal_id(), *request.value(), "set I/O output");
      host_detail::Command decoded{CommandKind::kSetIoOutput};
      decoded.io_output_signal = std::move(signal);
      decoded.io_output_value = value;
      decoded.io_output_manual = manual;
      decoded.io_write_options =
          DecodeIoWriteOptions(request.automatic_retries(), request.reactions(), "set_io_output");
      return decoded;
    }
    case Command::set_io_outputs: {
      // OD-432: `outputs` [{signal_id, value}] of ONE component, one write.
      const auto &request = *Body<link::SetIoOutputsCommand>(body).request();
      host_detail::Command decoded{CommandKind::kSetIoOutputs};
      decoded.io_output_manual = ManualOrigin(request.origin(), "set I/O outputs");
      decoded.io_write_options =
          DecodeIoWriteOptions(request.automatic_retries(), request.reactions(), "set_io_outputs");
      const auto &outputs = *request.outputs();
      if (!(outputs.size() != 0U && outputs.size() <= 64U))
        RefuseField("set_io_outputs.outputs", core::ProblemKind::cardinality);
      decoded.io_outputs.reserve(outputs.size());
      for (const auto *output : outputs) {
        auto write = DecodeIoOutputWrite(output->signal_id(), *output->value(), "set I/O outputs");
        if (!(decoded.io_outputs.empty() ||
              decoded.io_outputs.front().first.controllable_component_id ==
                  write.first.controllable_component_id))
          RefuseField("set_io_outputs.outputs", core::ProblemKind::mismatch);
        for (const auto &[named, ignored] : decoded.io_outputs)
          if (named == write.first)
            RefuseField("set_io_outputs.outputs", core::ProblemKind::duplicate);
        decoded.io_outputs.push_back(std::move(write));
      }
      return decoded;
    }
    case Command::set_runtime_scale_control: {
      const auto &command = Body<link::SetRuntimeScaleControlCommand>(body);
      const auto attribution = DecodeRequestAttribution(*command.attribution());
      const auto &request = *command.request();
      const double scale = Finite(request.scale(), "scale");
      if (!(scale >= 0.0 && scale <= 1.0))
        RefuseField("set_runtime_scale_control.request.scale", core::ProblemKind::out_of_range);
      host_detail::Command decoded{CommandKind::kSetRuntimeScaleControl};
      decoded.runtime_scale_control = core::RuntimeScaleControlRequestDTO{
          DecodeRequestContext(*request.request_context()),
          DecodeRuntimeScaleControlSelector(*request.selector()),
          core::RuntimeScaleControlGeneration(
              Count(request.expected_control_generation(), "expected_control_generation", 0U)),
          scale, attribution};
      return decoded;
    }
    case Command::reset: {
      const auto &command = Body<link::ResetCommand>(body);
      host_detail::Command decoded{CommandKind::kReset};
      decoded.control =
          DecodeOperationControlRequest(*command.request(), DecodeRequestAttribution(*command.attribution()));
      return decoded;
    }
    case Command::cell_admission_get:
      return CellAdmission(detail::DecodeCellAdmissionBody(Body<link::CellAdmissionGetCommand>(body)));
    case Command::cell_admission_acquire:
      return CellAdmission(detail::DecodeCellAdmissionBody(Body<link::CellAdmissionAcquireCommand>(body)));
    case Command::cell_admission_update_readiness:
      return CellAdmission(
          detail::DecodeCellAdmissionBody(Body<link::CellAdmissionUpdateReadinessCommand>(body)));
    case Command::cell_admission_release:
      return CellAdmission(detail::DecodeCellAdmissionBody(Body<link::CellAdmissionReleaseCommand>(body)));
    case Command::cell_admission_recovery_receipt:
      return CellAdmission(
          detail::DecodeCellAdmissionBody(Body<link::CellAdmissionRecoveryReceiptCommand>(body)));
    case Command::cell_admission_publish_operator_alarm_attention:
      return CellAdmission(detail::DecodeCellAdmissionBody(
          Body<link::CellAdmissionPublishOperatorAlarmAttentionCommand>(body)));
    default:
      break;
  }
  RefuseField("command", core::ProblemKind::unsupported);
}

// ===========================================================================
// Lanes

/// Commands whose addressed-Kernel entry takes its submission ordering. A
/// motion-preview session (and pick/place planning built on one) retains that
/// ordering for its whole planning transaction, so these commands run on the
/// submission-ordered lane, FIFO in host enqueue order, and never occupy the
/// ordinary lane that serves Reset, events and cell admission. Speed scaling takes no submission ordering: it
/// runs on its own lane.
[[nodiscard]] bool IsSubmissionOrdered(const CommandKind kind) noexcept {
  switch (kind) {
  case CommandKind::kPreviewMotion:
  case CommandKind::kPlanPick:
  case CommandKind::kPlanPlace:
  case CommandKind::kPreviewCapabilityCommand:
  case CommandKind::kReadManualHandover:
  case CommandKind::kSubmit:
  case CommandKind::kResetRobotPosition:
  case CommandKind::kResetActiveTcp:
  case CommandKind::kReadActiveTcpOrdered:
    return true;
  default:
    return false;
  }
}

[[nodiscard]] bool LatchesSceneBeforePlanning(const CommandKind kind) noexcept {
  return kind == CommandKind::kPreviewMotion || kind == CommandKind::kPlanPick ||
         kind == CommandKind::kPlanPlace;
}

/// Ordinary projections that first read the live Scene revision from Manager.
/// That round trip waits on Manager (for example during an Apply), so it runs
/// on the Scene-read lane and never occupies the ordinary lane.
[[nodiscard]] bool ReadsManagerScene(const CommandKind kind) noexcept {
  return kind == CommandKind::kIdentity || kind == CommandKind::kStatus ||
         kind == CommandKind::kResetRobotPositionCapability ||
         kind == CommandKind::kTargets || kind == CommandKind::kControlState;
}

/// The in-memory Stop-progression read of the stable Kernel. It is served on
/// the component socket, never on the ordinary one.
[[nodiscard]] bool IsStopStatusRead(const CommandKind kind) noexcept {
  return kind == CommandKind::kReadStop;
}

/// Served only on the independent component socket.
[[nodiscard]] bool IsComponentLaneCommand(const CommandKind kind) noexcept {
  return kind == CommandKind::kReadComponentModel ||
         kind == CommandKind::kComponentRecoveryPreflight ||
         kind == CommandKind::kComponentAction;
}

[[nodiscard]] bool IsPlanningJobCommand(const CommandKind kind) noexcept {
  return kind == CommandKind::kPlanPick || kind == CommandKind::kPlanPlace;
}

[[nodiscard]] bool IsPlanningJobControl(const CommandKind kind) noexcept {
  return kind == CommandKind::kReadPlanningJob ||
         kind == CommandKind::kCancelPlanningJob ||
         kind == CommandKind::kReleasePlanningJob;
}

/// Every Stop form preempts advisory planning before it is dispatched: a
/// preview is effect-free and re-requestable, and containment never waits
/// for one. A pick/place planning job is not preempted by a Stop: only its
/// own cancel stops it (OD-213 (1)). A reset-position move preempts planning
/// jobs too, and an accepted Reset preempts both after acceptance (a refused
/// Reset changed nothing a preview depends on).
[[nodiscard]] bool PreemptsPlanning(const CommandKind kind) noexcept {
  switch (kind) {
  case CommandKind::kStop:
  case CommandKind::kStopProgramRun:
  case CommandKind::kStopProgramSelection:
  case CommandKind::kStopAll:
  case CommandKind::kHalt:
  case CommandKind::kCellStop:
  case CommandKind::kRecognizedStop:
  case CommandKind::kResetRobotPosition:
    return true;
  default:
    return false;
  }
}

/// A Program reset claim is a whole-cell mutation: the Kernel serializes it
/// with the submission lock a preview session retains for its whole planning
/// time. Like Stop, it preempts advisory planning before it is dispatched
/// instead of waiting behind it. Other claim kinds never take that lock.
[[nodiscard]] bool PreemptsPlanning(
    const component_manager::detail::KernelCellAdmissionRpcPacket
        &packet) noexcept {
  return std::holds_alternative<
      component_manager::detail::ProgramResetClaimAcquireRequest>(packet.request);
}

// ===========================================================================
// The Manager's scene replies

[[nodiscard]] core::ProjectionRevisionDTO
DecodeProjectionRevision(const CanonicalValue &value) {
  RequireExactObjectSize(value, 3U, "projection revision");
  core::ProjectionRevisionDTO result{
      core::RetainedBundleId(Text(value, "retained_bundle_id")),
      core::GraphRevision(Text(value, "graph_revision")),
      DecodeSceneRevision(Member(value, "scene_revision"))};
  if (!result.valid()) RefuseField("projection_revision", core::ProblemKind::invalid_value);
  return result;
}

/// The Manager's refusal, whole: the one typed error it answered with
/// (`{code, reason?, details?, producer, cause?, external_text?}`, the
/// schema's canonical LinkError form).
[[nodiscard]] core::ErrorDTO DecodeManagerError(const CanonicalValue &value) {
  return core::ErrorFromCanonicalValue(value);
}

[[nodiscard]] CanonicalValue CanonicalCodecValue(const std::string_view bytes,
                                                 const std::string_view label) {
  const auto parsed = deployment::parse_strict_json_model_yaml(bytes);
  if (content_identity::canonical_json(parsed.root()) != bytes)
    RefuseField(std::string(label), core::ProblemKind::not_canonical);
  return parsed.root();
}

[[nodiscard]] core::RequestReplayStatusDTO
DecodeRequestReplayStatus(const CanonicalValue &root,
                          const std::string_view name) {
  const auto value = Text(root, name);
  if (value == "accepted_new") {
    return core::RequestReplayStatusDTO::kAcceptedNew;
  }
  if (value == "replayed_exact") {
    return core::RequestReplayStatusDTO::kReplayedExact;
  }
  if (value == "request_result_expired") {
    return core::RequestReplayStatusDTO::kRequestResultExpired;
  }
  if (value == "request_id_conflict") {
    return core::RequestReplayStatusDTO::kRequestIdConflict;
  }
  if (value == "request_ledger_full") {
    return core::RequestReplayStatusDTO::kRequestLedgerFull;
  }
  RefuseField(std::string(name), core::ProblemKind::unsupported);
}

[[nodiscard]] core::SceneProjectionCommitStatusDTO
DecodeSceneProjectionCommitStatus(const CanonicalValue &root,
                                  const std::string_view name) {
  const auto value = Text(root, name);
  if (value == "not_attempted") {
    return core::SceneProjectionCommitStatusDTO::kNotAttempted;
  }
  if (value == "committed") {
    return core::SceneProjectionCommitStatusDTO::kCommitted;
  }
  if (value == "rejected_rollback_proven") {
    return core::SceneProjectionCommitStatusDTO::kRejectedRollbackProven;
  }
  if (value == "failed_projection_uncertain") {
    return core::SceneProjectionCommitStatusDTO::kFailedProjectionUncertain;
  }
  RefuseField(std::string(name), core::ProblemKind::unsupported);
}

[[nodiscard]] core::SceneUpdateStatusDTO
DecodeSceneUpdateStatus(const CanonicalValue &value) {
  const auto *text = std::get_if<std::string>(&value.storage());
  if (text == nullptr) RefuseField("scene_update_status", core::ProblemKind::wrong_type);
  if (*text == "geometry_changed") {
    return core::SceneUpdateStatusDTO::kGeometryChanged;
  }
  if (*text == "freshness_only") {
    return core::SceneUpdateStatusDTO::kFreshnessOnly;
  }
  if (*text == "no_op") {
    return core::SceneUpdateStatusDTO::kNoOp;
  }
  RefuseField("scene_update_status", core::ProblemKind::unsupported);
}
} // namespace manyforge::roboplan_backend::host_detail
