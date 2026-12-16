#pragma once

// Test support for the engine links (OD-470 (b), C5): every request a test
// sees is the frame the generated encoder makes of it (as EngineLinkPort
// does), read back through its JSON view; every answer or fact a test sends
// is the verified frame its receiver would send, built from canonical JSON by
// the test-only json_view (strict: the schema's members, no others). No
// transport sequence (model §8.1, OD-487: a link is ordered and lossless).
// A LinkFrame views its bytes for the arrival turn only (run_event.hpp), so
// the helpers hand out a HeldEvent that owns them.

#include "json_view.hpp"
#include "value_test_support.hpp"

#include "../src/operation_intent_in.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run_event.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/l3_link_encode.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {

inline CanonicalValue Obj(CanonicalValue::Object members) { return CanonicalValue(std::move(members)); }
inline CanonicalValue Arr(CanonicalValue::Array items) { return CanonicalValue(std::move(items)); }
inline CanonicalValue Num(const double value) { return CanonicalValue(value); }
inline CanonicalValue Flag(const bool value) { return CanonicalValue(value); }

/// The host's capacities as its `cell` fact carries them (CellValue.capacities,
/// OD-510 (6)): every member, each `each`.
inline CanonicalValue CellCapacities(const std::int64_t each = 8) {
  return Obj({
               {"components", IntegerValue(each)},
               {"participants", IntegerValue(each)},
               {"participant_resources", IntegerValue(each)},
               {"resources", IntegerValue(each)},
               {"io_signals", IntegerValue(each)},
               {"rules", IntegerValue(each)},
               {"rule_read_keys", IntegerValue(each)},
               {"rule_inputs", IntegerValue(each)},
               {"stop_participants", IntegerValue(each)},
               {"component_streams", IntegerValue(each)},
               {"scene_resources", IntegerValue(each)},
               {"component_targets", IntegerValue(each)},
               {"program_bindings", IntegerValue(each)},
               {"system_signals", IntegerValue(each)},
               {"target_frames", IntegerValue(each)},
               {"target_joints", IntegerValue(each)},
               {"planning_capabilities", IntegerValue(each)},
               {"control_domains", IntegerValue(each)}
  });
}

/// The capacities a rig's run has (each `each`: 8, as HostCapacities(8)).
inline link::catalog::RuntimeCapacities RigCapacities(const std::size_t each = 8U) {
  link::catalog::RuntimeCapacities capacities;
  for (std::size_t *member :
       {&capacities.components, &capacities.participants, &capacities.participant_resources, &capacities.resources,
        &capacities.io_signals, &capacities.rules, &capacities.rule_read_keys, &capacities.rule_inputs,
        &capacities.stop_participants, &capacities.component_streams, &capacities.scene_resources,
        &capacities.component_targets, &capacities.program_bindings, &capacities.system_signals,
        &capacities.target_frames, &capacities.target_joints, &capacities.planning_capabilities,
        &capacities.control_domains})
    *member = each;
  return capacities;
}

/// The frame root and the union prefix ("L1") of an engine link.
inline std::string_view FrameRoot(const LinkId link) {
  return link == LinkId::kExecutionHost ? "L1Frame" : link == LinkId::kManager ? "L2Frame" : "L3Frame";
}
inline std::string LinkPrefix(const LinkId link) { return std::string(FrameRoot(link).substr(0, 2)); }

/// A verified receiver frame and the bytes it views: the event is valid while
/// this lives. Move-only (the bytes stay in place when moved); it converts to
/// the event only as an lvalue, so a copy of the event cannot outlive it.
class HeldEvent {
 public:
  HeldEvent(const LinkId link, std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)), event_(Read(link, bytes_)) {}
  HeldEvent(HeldEvent &&) noexcept = default;
  HeldEvent &operator=(HeldEvent &&) noexcept = default;
  HeldEvent(const HeldEvent &) = delete;
  HeldEvent &operator=(const HeldEvent &) = delete;

  operator const RunEvent &() const & noexcept { return event_; }  // NOLINT(google-explicit-constructor)
  operator const RunEvent &() const && = delete;
  [[nodiscard]] const RunEvent &event() const & noexcept { return event_; }
  [[nodiscard]] const RunEvent &event() const && = delete;
  [[nodiscard]] const LinkFrame &frame() const & noexcept { return std::get<LinkFrame>(event_); }
  [[nodiscard]] const LinkFrame &frame() const && = delete;
  /// The verified message (a test that hands it to a port or a decoder).
  [[nodiscard]] std::string_view message() const noexcept {
    return {reinterpret_cast<const char *>(bytes_.data()), bytes_.size()};
  }

 private:
  static RunEvent Read(const LinkId link, const std::vector<std::uint8_t> &bytes) {
    if (!engine_link::Verify(WireLink(link), std::span<const std::uint8_t>(bytes)))
      throw std::logic_error("the test frame does not verify");
    const auto frame =
        LinkFrame::Of(link, std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
    if (!frame.has_value())
      throw std::logic_error("the test frame is no receiver answer or fact");
    return *frame;
  }

  std::vector<std::uint8_t> bytes_;
  RunEvent event_;
};

/// The bytes of a message of `link` from its canonical JSON members (`type`,
/// ...; the api version is added), its unnamed unions taken from `hints`.
inline std::vector<std::uint8_t> FrameBytesOf(const LinkId link, CanonicalValue::Object frame,
                                              const link::json_view::Hints &hints = {}) {
  namespace jv = link::json_view;
  const auto &root = jv::TableAt(jv::TableIndex(FrameRoot(link)));
  frame.emplace_back(root.api_member[0] != '\0' ? root.api_member : "api_version",
                     CanonicalValue(std::string(root.json_api_version)));
  return jv::MessageFromJson(FrameRoot(link), content_identity::canonical_json(Obj(std::move(frame))), hints);
}

/// A receiver frame of `link` from its canonical JSON members.
inline HeldEvent FrameOf(const LinkId link, CanonicalValue::Object frame, const link::json_view::Hints &hints = {}) {
  return HeldEvent(link, FrameBytesOf(link, std::move(frame), hints));
}

/// A request a leaf or an owner sent, as its link carries it: the union arm
/// of its body (`robot_submit`) and the JSON view of its encoded frame
/// (`element` with its `kind`, `command`, `members`).
struct SentRequest {
  LinkId link{LinkId::kExecutionHost};
  std::uint64_t request_id{};
  std::optional<RunId> program_run_id;
  std::optional<NodeAddress> node;
  std::string arm;
  CanonicalValue::Object element;
  std::string command;
  CanonicalValue::Object members;
  bool facts_follow_result{false};
  /// The encoded frame.
  std::vector<std::uint8_t> bytes;
  /// OD-541: an engine Stop sent on the urgent link: its `request_seq`
  /// (`request_id` is its logical L1 route's); recorded as its L1 frame.
  std::optional<std::uint64_t> urgent_seq;
};

/// `request` encoded with `request_id`, `run` and `node` by the generated
/// encoder (as EngineLinkPort::Encode) and read back through its JSON view.
inline SentRequest Recorded(const OutgoingRequest &request, const std::uint64_t request_id,
                            const std::optional<RunId> run = std::nullopt,
                            const link::NodeAddressIn *node = nullptr) {
  link::Encoder encoder(16U * 1024U * 1024U, 1U << 16U, false);
  encoder.Begin();
  std::span<const std::uint8_t> bytes;
  SentRequest sent;
  sent.link = request.link();
  sent.request_id = request_id;
  sent.facts_follow_result = request.facts_follow_result;
  if (const auto *out = std::get_if<OutgoingRequest::L1>(&request.frame)) {
    const link::L1RequestFrameIn frame{request_id, run, node, &out->element, out->body};
    link::L1FrameIn root;
    root.message = {link::L1Message::request, &frame};
    bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
    sent.arm = link::EnumNameL1Request(out->body.type);
  } else if (const auto *l2 = std::get_if<OutgoingRequest::L2>(&request.frame)) {
    const link::L2RequestFrameIn frame{request_id, run, node, &l2->element, l2->body};
    link::L2FrameIn root;
    root.message = {link::L2Message::request, &frame};
    bytes = encoder.Finish(link::Encode(encoder, root), link::L2FrameIdentifier());
    sent.arm = link::EnumNameL2Request(l2->body.type);
  } else {
    const auto &l3 = std::get<OutgoingRequest::L3>(request.frame);
    const link::L3RequestFrameIn frame{request_id, run, node, &l3.element, l3.body};
    link::L3FrameIn root;
    root.message = {link::L3Message::request, &frame};
    bytes = encoder.Finish(link::Encode(encoder, root), link::L3FrameIdentifier());
    sent.arm = link::EnumNameL3Request(l3.body.type);
  }
  if (encoder.failed() || bytes.empty())
    throw std::logic_error("the sent request does not encode (" + std::string(sent.arm) + ", error " +
                           std::to_string(static_cast<int>(encoder.error())) + ")");
  sent.bytes.assign(bytes.begin(), bytes.end());
  const auto json = content_identity::parse_canonical_json(
      link::json_view::MessageToJson(FrameRoot(sent.link), bytes.data()),
      {content_identity::kMaximumArtifactMessageBytes, 65U});
  for (const auto &[name, value] : json.as_object()) {
    if (name == "element")
      sent.element = value.as_object();
    else if (name == "command")
      sent.command = value.as_string();
    else if (name == "members")
      sent.members = value.as_object();
  }
  if (run.has_value())
    sent.program_run_id = *run;
  if (node != nullptr)
    sent.node = NodeAddress{std::string(node->node_instance_id), node->node_attempt_id};
  return sent;
}

/// The answer arm of a request arm: a targeted query form (`robot_stop_query`,
/// `*_reset_query`, `*_apply_operation_recovery_query`) is answered on its
/// command's arm (`robot_stop`), as the host answers it
/// (execution_host_engine_elements.cpp:195-210, l1.fbs:27-39); every other
/// request on its own arm.
inline std::string AnswerArm(const std::string_view arm) {
  // Only the L1 targeted query forms; other `*_query` arms (L2
  // `scene_scene_pose_query`) are answered on their own arm.
  constexpr std::string_view kQuery = "_query";
  for (const std::string_view command : {"_stop_query", "_reset_query", "_apply_operation_recovery_query"})
    if ((arm.starts_with("robot_") || arm.starts_with("gripper_")) && arm.ends_with(command))
      return std::string(arm.substr(0, arm.size() - kQuery.size()));
  return std::string(arm);
}

/// The `result` that answers request `request_id` of `link`, whose request's
/// arm is `arm`, with `value`.
inline HeldEvent ResultFrame(const LinkId link, const std::uint64_t request_id, const std::string_view arm,
                             CanonicalValue::Object value = {}) {
  return FrameOf(link,
                 {{"type", Text("result")},
                  {"request_id", IntegerValue(static_cast<std::int64_t>(request_id))},
                  {"ok", CanonicalValue(true)}, {"value", Obj(std::move(value))}},
                 {{LinkPrefix(link) + "Result", std::string(arm)}});
}
inline HeldEvent ResultOf(const RequestRef ref, const std::string_view arm, CanonicalValue::Object value) {
  return ResultFrame(ref.link, ref.request_id, arm, std::move(value));
}

/// `details` of `code`'s arm with each absent nullable member set to null:
/// the canonical form of what a binary producer sends (an unset nullable
/// member reads as null; the JSON reader needs it present).
inline CanonicalValue::Object WithNullableArmMembers(const std::string_view code, CanonicalValue::Object details) {
  namespace sj = link::schema_json;
  const auto arm = static_cast<std::int64_t>(engine_link::ArmOf(code));
  const sj::Catalog &catalog = sj::Descriptors();
  const sj::EnumDesc &arms = catalog.enums[sj::EnumIndex("ErrorDetails")];
  for (std::size_t v = 0; v < arms.count; ++v) {
    if (arms.values[v].value != arm || arms.values[v].table < 0)
      continue;
    const sj::TableDesc &table = catalog.tables[arms.values[v].table];
    for (std::size_t f = 0; f < table.count; ++f) {
      const sj::FieldDesc &field = table.fields[f];
      if (field.presence != sj::Presence::kNullable)
        continue;
      const bool present = std::any_of(details.begin(), details.end(),
                                       [&](const auto &member) { return member.first == field.json; });
      if (!present)
        details.emplace_back(field.json, CanonicalValue());
    }
  }
  return details;
}

/// The refusal that answers request `request_id` of `link`: error `code`
/// (its `reason`, `producer`, the arm's `details`, a peer's `external_text`).
/// The arm's absent nullable members are null (WithNullableArmMembers).
inline HeldEvent RefusalFrame(const LinkId link, const std::uint64_t request_id, std::string code,
                              CanonicalValue::Object details = {},
                              const std::optional<link::ErrorReason> reason = std::nullopt,
                              std::string producer = "kernel", const std::string_view external_text = {}) {
  details = WithNullableArmMembers(code, std::move(details));
  CanonicalValue::Object error{{"code", Text(std::move(code))},
                               {"details", Obj(std::move(details))},
                               {"producer", Text(std::move(producer))}};
  if (reason.has_value())
    error.emplace_back("reason", Text(std::string(link::EnumNameErrorReason(*reason))));
  if (!external_text.empty()) {
    const auto kept = link::CutToCeiling(external_text, link::kExternalTextBytes);
    error.emplace_back("external_text",
                       Obj({{"text", Text(std::string(kept.text))},
                            {"cut", CanonicalValue(kept.cut)}}));
  }
  return FrameOf(link, {{"type", Text("result")},
                        {"request_id", IntegerValue(static_cast<std::int64_t>(request_id))},
                        {"ok", CanonicalValue(false)}, {"error", Obj(std::move(error))}});
}
inline HeldEvent RefusalOf(const RequestRef ref, std::string code, CanonicalValue::Object details = {},
                           const std::optional<link::ErrorReason> reason = std::nullopt,
                           const std::string_view external_text = {}) {
  return RefusalFrame(ref.link, ref.request_id, std::move(code), std::move(details), reason, "kernel", external_text);
}

/// The `accepted` frame of `ref` (L1 only), whose request's arm is `arm`.
inline HeldEvent AcceptedOf(const RequestRef ref, const std::string_view arm, CanonicalValue::Object value = {}) {
  return FrameOf(ref.link,
                 {{"type", Text("accepted")},
                  {"request_id", IntegerValue(static_cast<std::int64_t>(ref.request_id))},
                  {"value", Obj(std::move(value))}},
                 {{LinkPrefix(ref.link) + "Accepted", std::string(arm)}});
}

/// A `fact` frame of `link` (no ordered edges).
inline HeldEvent FactFrameOf(const LinkId link, const std::string_view fact, CanonicalValue::Object subject,
                             CanonicalValue::Object value) {
  return FrameOf(link, {{"type", Text("fact")}, {"edges", Arr({})},
                        {"edge_count", CanonicalValue(0.0)}, {"fact", Text(std::string(fact))},
                        {"subject", Obj(std::move(subject))}, {"value", Obj(std::move(value))}});
}

/// A fact naming request `ref` (watch_matched, operation_assessment, job).
inline HeldEvent FactOf(const RequestRef ref, const std::string_view fact, CanonicalValue::Object value = {}) {
  return FactFrameOf(ref.link, fact, {{"request_id", IntegerValue(static_cast<std::int64_t>(ref.request_id))}},
                     std::move(value));
}

/// `frame` handed to `loop` as its link port hands a read frame on: the
/// link rules first (EventLoop::Admit), then the arrival. A broken rule is
/// the test's failure (the port would close the link).
inline void Deliver(EventLoop &loop, const HeldEvent &frame) {
  if (const auto broken = loop.Admit(frame.frame()); broken.has_value()) {
    ADD_FAILURE() << "the frame breaks a link rule: " << broken->path << " "
                  << link::EnumNameProblemKind(broken->problem);
    return;
  }
  loop.Arrive(frame.frame());
}

// --- Completion (typed_values_support.hpp's header comment): an answer or fact
// whose authored members are only the ones a test varies, completed to the
// schema's strict shape. ---

namespace completion {

namespace jv = link::json_view;
using Object = CanonicalValue::Object;

inline Object Completed(int table, Object partial);

/// The neutral value of a field left out.
inline CanonicalValue Neutral(const jv::FieldDesc &field) {
  if (field.presence == jv::Presence::kNullable)
    return CanonicalValue();
  if (jv::IsVector(field))
    return CanonicalValue(CanonicalValue::Array{});
  if ((field.flags & jv::kMap) != 0U)
    return CanonicalValue(Object{});
  switch (field.kind) {
    case jv::FieldKind::kBool:
      return CanonicalValue(false);
    case jv::FieldKind::kF32:
    case jv::FieldKind::kF64:
      return CanonicalValue(field.default_value);
    case jv::FieldKind::kString:
      return CanonicalValue(std::string());
    case jv::FieldKind::kEnum:
      return CanonicalValue(std::string(jv::EnumAt(field.ref).values[0].json));
    case jv::FieldKind::kTable: {
      const auto &table = jv::TableAt(field.ref);
      if (table.bare && table.count == 1U)
        return Neutral(table.fields[0]);
      if (table.tuple) {  // each member at its neutral value
        CanonicalValue::Array members;
        for (std::size_t at = 0U; at < table.count; ++at)
          members.push_back(Neutral(table.fields[at]));
        return CanonicalValue(std::move(members));
      }
      if (std::string_view(table.name) == "Value")
        return CanonicalValue();
      return CanonicalValue(Completed(field.ref, {}));
    }
    case jv::FieldKind::kUnion:
    case jv::FieldKind::kStruct:
      return CanonicalValue();
    default:
      return IntegerValue(static_cast<std::int64_t>(field.default_value));
  }
}

/// A member the test named: a table (or a vector of tables) completed, a
/// tagged union's value completed by its arm (or by the arm its sibling
/// `json_discriminator` member `sibling` names).
inline CanonicalValue Kept(const jv::FieldDesc &field, CanonicalValue value, const CanonicalValue *sibling = nullptr) {
  if (field.kind == jv::FieldKind::kTable) {
    const auto &table = jv::TableAt(field.ref);
    if (table.bare || table.tuple || std::string_view(table.name) == "Value" || (field.flags & jv::kMap) != 0U)
      return value;
    if (jv::IsVector(field) && value.is_array()) {
      CanonicalValue::Array items;
      for (const auto &item : value.as_array())
        items.push_back(item.is_object() ? CanonicalValue(Completed(field.ref, item.as_object())) : item);
      return CanonicalValue(std::move(items));
    }
    if (!jv::IsVector(field) && value.is_object())
      return CanonicalValue(Completed(field.ref, value.as_object()));
    return value;
  }
  if (field.kind == jv::FieldKind::kUnion && !jv::IsVector(field) && field.tag[0] == '\0' && value.is_object() &&
      field.discriminator[0] == '\0' && jv::EnumAt(field.ref).count == 2U)  // one value: no choice to make
    return CanonicalValue(Completed(jv::EnumAt(field.ref).values[1].table, value.as_object()));
  if (field.kind == jv::FieldKind::kUnion && !jv::IsVector(field) && field.tag[0] == '\0' && value.is_object() &&
      field.discriminator[0] != '\0' && sibling != nullptr && sibling->is_string()) {
    const auto &arms = jv::EnumAt(field.ref);
    for (std::size_t i = 1U; i < arms.count; ++i)
      if (sibling->as_string() == arms.values[i].json)
        return CanonicalValue(Completed(arms.values[i].table, value.as_object()));
    return value;
  }
  if (field.kind == jv::FieldKind::kUnion && !jv::IsVector(field) && field.tag[0] != '\0' && value.is_object()) {
    const auto *tag = jv::FindMember(value.as_object(), field.tag);
    if (tag == nullptr || !tag->is_string())
      return value;
    const auto &arms = jv::EnumAt(field.ref);
    for (std::size_t i = 1U; i < arms.count; ++i) {
      if (tag->as_string() != arms.values[i].json)
        continue;
      Object rest;
      for (const auto &member : value.as_object())
        if (member.first != field.tag)
          rest.push_back(member);
      Object completed{{field.tag, *tag}};
      for (auto &member : Completed(arms.values[i].table, std::move(rest)))
        completed.push_back(std::move(member));
      return CanonicalValue(std::move(completed));
    }
  }
  return value;
}

inline Object Completed(const int table, Object partial) {
  const auto &desc = jv::TableAt(table);
  Object out;
  for (std::size_t i = 0U; i < desc.count; ++i) {
    const auto &field = desc.fields[i];
    if ((field.flags & (jv::kInline | jv::kOuterTag)) != 0U)
      return partial;  // an inline or spread shape: left as the test wrote it
    auto *named = const_cast<CanonicalValue *>(jv::FindMember(partial, field.json));
    const CanonicalValue *sibling = nullptr;  // already moved into `out`, or still in `partial`
    if (named != nullptr && field.discriminator[0] != '\0') {
      sibling = jv::FindMember(out, field.discriminator);
      if (sibling == nullptr)
        sibling = jv::FindMember(partial, field.discriminator);
    }
    if (named != nullptr)
      out.emplace_back(field.json, Kept(field, std::move(*named), sibling));
    else if (field.presence != jv::Presence::kOmittable && field.kind != jv::FieldKind::kUnion)
      out.emplace_back(field.json, Neutral(field));
  }
  // Members the schema does not have stay, so the reader names them.
  for (auto &member : partial)
    if (jv::FindMember(out, member.first) == nullptr)
      out.push_back(std::move(member));
  return out;
}

/// The table of union `union_name`'s value `arm` (its JSON name).
inline int ArmTable(const std::string_view union_name, const std::string_view arm) {
  const auto &arms = jv::EnumAt(jv::EnumIndex(union_name));
  for (std::size_t i = 1U; i < arms.count; ++i)
    if (arm == arms.values[i].json)
      return arms.values[i].table;
  throw std::logic_error("no value " + std::string(arm) + " of " + std::string(union_name));
}

/// The table of fact `fact`'s `value` member on `link`; -1 when it is a union.
inline int FactValueTable(const LinkId link, const std::string_view fact) {
  const auto &table = jv::TableAt(ArmTable(LinkPrefix(link) + "Fact", fact));
  for (std::size_t i = 0U; i < table.count; ++i)
    if (std::string_view(table.fields[i].json) == "value")
      return table.fields[i].kind == jv::FieldKind::kTable ? table.fields[i].ref : -1;
  return -1;
}

/// `json` as table `table` (an object completed; anything else as it is).
inline CanonicalValue CompletedValue(const int table, const CanonicalValue &json) {
  const auto &desc = jv::TableAt(table);
  if (!json.is_object() || desc.tuple || desc.bare)
    return json;
  return CanonicalValue(Completed(table, json.as_object()));
}

}  // namespace completion

/// `partial` completed as table `table`.
inline CanonicalValue::Object Completed(const std::string_view table, CanonicalValue::Object partial) {
  return completion::Completed(completion::jv::TableIndex(table), std::move(partial));
}

/// One verified table of the schema built from its canonical JSON (the strict
/// json_view: what the schema cannot carry throws); it owns its bytes. The
/// one test builder of a typed table (OD-499 (63)).
class OwnedTable {
 public:
  OwnedTable(const std::string_view table, const CanonicalValue &json) {
    namespace jv = link::json_view;
    builder_.Finish(jv::FromJson(builder_, jv::TableIndex(table), json));
  }
  /// The members a test means, the rest completed (completion::Completed).
  [[nodiscard]] static OwnedTable Complete(const std::string_view table, const CanonicalValue &json) {
    return OwnedTable(table, completion::CompletedValue(completion::jv::TableIndex(table), json));
  }
  template <class Table>
  [[nodiscard]] const Table *as() const {
    return flatbuffers::GetRoot<Table>(builder_.GetBufferPointer());
  }
  [[nodiscard]] std::string_view bytes() const {
    return {reinterpret_cast<const char *>(builder_.GetBufferPointer()), builder_.GetSize()};
  }

 private:
  flatbuffers::FlatBufferBuilder builder_;
};

inline HeldEvent CompleteResultFrame(const LinkId link, const std::uint64_t request_id, const std::string_view arm,
                                     CanonicalValue::Object value = {}) {
  return ResultFrame(link, request_id, arm,
                     completion::Completed(completion::ArmTable(LinkPrefix(link) + "Result", arm), std::move(value)));
}
/// The `accepted` of request `ref` (arm `arm`) with `value` completed.
inline HeldEvent CompleteAcceptedFrame(const RequestRef ref, const std::string_view arm,
                                       CanonicalValue::Object value = {}) {
  return AcceptedOf(ref, arm,
                    completion::Completed(completion::ArmTable(LinkPrefix(ref.link) + "Accepted", arm), std::move(value)));
}

/// `operation` as the producers send it: the production input view
/// (OperationIntentInOf) encoded by the generated encoder and read back
/// through the JSON view (shared.fbs OperationIntent's JSON).
inline CanonicalValue OperationJson(const intent::OperationIntent &operation) {
  link_input::Arena arena(4096U);
  link::Encoder encoder(16U * 1024U * 1024U, 1U << 16U, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, OperationIntentInOf(arena, operation)), nullptr);
  if (encoder.failed() || bytes.empty())
    throw std::logic_error("the operation does not encode (error " +
                           std::to_string(static_cast<int>(encoder.error())) + ")");
  return link::json_view::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(bytes.data()),
                                 link::json_view::TableIndex("OperationIntent"));
}

}  // namespace manyforge::program_engine::test
