#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/operation_intent.hpp"
#include "link_input.hpp"
#include "manyforge_program_engine/typed_copy.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <exception>
#include <memory>
#include <utility>

namespace manyforge::program_engine {

// Keep only the bounded diagnostic, never the planning job or its reports.
struct SavedPickEvidence {
  TypedCopy<link::PickEvidence> copy;
};

std::shared_ptr<const SavedPickEvidence> KeepPickEvidence(const link::PickEvidence &evidence) {
  static_assert(!link::catalog::kPickEvidenceMaxWireBytesUnbounded);
  auto saved = std::make_shared<SavedPickEvidence>();
  // The evidence has no vectors and needs no pending vector offsets.
  saved->copy.Reserve(link::catalog::kPickEvidenceMaxWireBytes + link::Encoder::kFinishOverhead, 1U);
  // A failed copy stays empty and is diagnosed by attempt validation.
  static_cast<void>(saved->copy.SetCopy(evidence));
  return saved;
}

std::shared_ptr<const RejectedPoseFacts> KeepRejectedPose(const link::RejectedPose &pose) {
  auto facts = std::make_shared<RejectedPoseFacts>();
  facts->component_id = pose.component_id()->str();
  const auto copy_names = [](const auto &in, auto &out) {
    out.reserve(in.size());
    for (const auto *name : in) out.emplace_back(name->string_view());
  };
  copy_names(*pose.joints()->joint_names(), facts->joints.joint_names);
  const auto &positions = *pose.joints()->positions_rad();
  facts->joints.positions_rad.assign(positions.begin(), positions.end());
  if (const auto *gripper = pose.gripper_joints()) {
    auto &saved = facts->gripper_joints.emplace();
    copy_names(*gripper->joint_names(), saved.joint_names);
    saved.positions_si.assign(gripper->positions_si()->begin(), gripper->positions_si()->end());
  }
  if (const auto index = pose.candidate_index())
    facts->candidate_index = *index;
  if (const auto stage = pose.stage())
    facts->stage = *stage;
  return facts;
}

namespace {

namespace lk = ::manyforge::link;
using link_input::Build;
using link_input::Arena;

constexpr double kMaximumSafeInteger = 9007199254740991.0;
/// models.py MAX_IDENTITY_BYTES.
constexpr std::size_t kMaximumIdentityBytes = 256U;
/// A Program key: the longest system key active_tcp/<id>/<id> (p4.fbs
/// P4RunTextValueSize.key).
constexpr std::size_t kProgramKeyBytes = 268U;
/// A command record's list of keys (p4.fbs P4CommandFinished.keys).
constexpr std::size_t kKeyListBytes = 1024U;

[[nodiscard]] bool Identity(const std::string_view text) {
  return !text.empty() && text.size() <= kMaximumIdentityBytes && content_identity::is_utf8_nfc(text);
}

[[nodiscard]] bool RunNumber(const std::uint64_t value) {
  return value >= 1U && static_cast<double>(value) <= kMaximumSafeInteger;
}

[[nodiscard]] bool StartId(const std::string &text) {
  return text.size() == 16U && std::all_of(text.begin(), text.end(), [](const char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

[[nodiscard]] bool SafeCount(const std::uint64_t value) {
  return static_cast<double>(value) <= kMaximumSafeInteger;
}

[[nodiscard]] bool ErrorCode(const TypedError &error) { return Identity(error.code()); }

/// The enum value named `text` among flatc's EnumNames (a C++ keyword's
/// trailing `_` left out); nullopt when none is.
template <class E>
[[nodiscard]] std::optional<E> Named(const std::string_view text, const char *const *names) {
  for (std::size_t i = 0U; names[i] != nullptr; ++i) {
    std::string_view name(names[i]);
    if (name.size() > 1U && name.back() == '_')
      name.remove_suffix(1U);
    if (!name.empty() && name == text)
      return static_cast<E>(i);
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// The stored canonical form's size (RFC 8785, content_identity
// canonical_json), counted from the typed facts: the count records' split
// and the 255 KiB bound of the count and flight-recorder records.
// ---------------------------------------------------------------------------

/// A JSON string: its quotes and escaped bytes (canonical_value.cpp
/// append_escaped_string).
[[nodiscard]] std::size_t TextBytes(const std::string_view text) {
  std::size_t size = 2U;
  for (const unsigned char byte : text) {
    if (byte == 0x08 || byte == 0x09 || byte == 0x0a || byte == 0x0c || byte == 0x0d || byte == '"' || byte == '\\')
      size += 2U;
    else if (byte <= 0x1fU)
      size += 6U;
    else
      size += 1U;
  }
  return size;
}
/// A safe integer as a JSON number.
[[nodiscard]] std::size_t CountBytes(std::uint64_t value) {
  std::size_t digits = 1U;
  while (value >= 10U) {
    value /= 10U;
    ++digits;
  }
  return digits;
}
[[nodiscard]] std::size_t DecimalBytes(const std::int64_t value) {
  std::array<char, 24> digits{};
  return static_cast<std::size_t>(std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr -
                                  digits.data());
}
/// A monotonic time as decimal text, as declared by the P4 schema.
[[nodiscard]] std::size_t DecimalTextBytes(const std::int64_t value) { return 2U + DecimalBytes(value); }
/// P4 UTC fields are signed integers. schema_json::WriteInteger emits JSON
/// numbers in the safe range and quoted decimal text outside it.
[[nodiscard]] std::size_t UtcBytes(const std::int64_t value) {
  constexpr auto max_safe = static_cast<std::int64_t>(kMaximumSafeInteger);
  return DecimalBytes(value) + (value < -max_safe || value > max_safe ? 2U : 0U);
}
/// A finite double as ECMAScript's shortest form (canonical_value.cpp
/// append_number): fixed notation from 1e-7 to below 1e21, the range of a
/// duration in ms rounded to 3 decimals.
[[nodiscard]] std::size_t NumberBytes(const double value) {
  if (value == 0.0)
    return 1U;
  std::array<char, 400> digits{};
  return static_cast<std::size_t>(
      std::to_chars(digits.data(), digits.data() + digits.size(), value, std::chars_format::fixed).ptr -
      digits.data());
}
constexpr std::size_t kNullBytes = 4U;
/// `"name":`.
[[nodiscard]] constexpr std::size_t NameBytes(const std::string_view name) { return name.size() + 3U; }
/// An object or array of `count` members/items of `inner` bytes in all.
[[nodiscard]] constexpr std::size_t Braced(const std::size_t inner, const std::size_t count) {
  return 2U + inner + (count == 0U ? 0U : count - 1U);
}

/// An entry's error as History keeps it (OD-511 (c)): the typed LinkError,
/// its canonical JSON (the schema's writer, the bytes the Manager stores).
[[nodiscard]] int LinkErrorTable() {
  static const int index = link::schema_json::TableIndex("LinkError");
  return index;
}
[[nodiscard]] std::size_t ErrorJsonBytes(const TypedError &error) {
  return link::schema_json::CanonicalJson(reinterpret_cast<const flatbuffers::Table *>(&error.error()),
                                          LinkErrorTable())
      .size();
}

[[nodiscard]] std::size_t AttemptEntryBytes(const AttemptRecordFacts &facts) {
  std::size_t inner = 0U;
  inner += NameBytes("program_run_id") + CountBytes(facts.attempt.program_run_id);
  inner += NameBytes("node_instance_id") + TextBytes(facts.attempt.node_instance_id);
  inner += NameBytes("node_id") + TextBytes(facts.node_id);
  inner += NameBytes("node_attempt_id") + CountBytes(facts.attempt.node_attempt_id);
  inner += NameBytes("started_at_utc_ns") + UtcBytes(facts.started_at_utc_ns);
  inner += NameBytes("finished_at_ns") + DecimalTextBytes(facts.finished_at_ns);
  inner += NameBytes("finished_at_utc_ns") + UtcBytes(facts.finished_at_utc_ns);
  inner += NameBytes("duration_ms") + NumberBytes(facts.duration_ms);
  inner += NameBytes("outcome") + TextBytes(lk::EnumNameP4AttemptOutcome(facts.outcome));
  inner += NameBytes("error");
  if (facts.error.has_value()) {
    inner += ErrorJsonBytes(*facts.error);
  } else {
    inner += kNullBytes;
  }
  const auto optional_text = [](const std::optional<std::string> &text) {
    return text.has_value() ? TextBytes(*text) : kNullBytes;
  };
  inner += NameBytes("scene_operation") + optional_text(facts.scene_operation);
  inner += NameBytes("scene_resource_id") + optional_text(facts.scene_resource_id);
  inner += NameBytes("caused_by");
  inner += facts.caused_by.has_value()
               ? Braced(NameBytes("node_instance_id") + TextBytes(facts.caused_by->node_instance_id) +
                            NameBytes("node_attempt_id") + CountBytes(facts.caused_by->node_attempt_id),
                        2U)
               : kNullBytes;
  inner += NameBytes("ended_by") +
           (facts.ended_by.has_value() ? TextBytes(lk::EnumNameP4AttemptEndedBy(*facts.ended_by)) : kNullBytes);
  // OD-505 (71): a flight-recorder attempt's `assessment` is null (the
  // attempt's own batch entry carries it).
  inner += NameBytes("assessment") + kNullBytes;
  return Braced(inner, 15U);
}

[[nodiscard]] std::size_t NodeCountEntryBytes(const NodeCountFacts &node) {
  return Braced(NameBytes("node_instance_id") + TextBytes(node.node_instance_id) + NameBytes("node_id") +
                    TextBytes(node.node_id) + NameBytes("succeeded") + CountBytes(node.succeeded) +
                    NameBytes("failed") + CountBytes(node.failed) + NameBytes("first_finished_ns") +
                    DecimalTextBytes(node.first_finished_ns) + NameBytes("last_finished_ns") +
                    DecimalTextBytes(node.last_finished_ns) + NameBytes("first_finished_utc_ns") +
                    UtcBytes(node.first_finished_utc_ns) + NameBytes("last_finished_utc_ns") +
                    UtcBytes(node.last_finished_utc_ns),
                8U);
}

[[nodiscard]] std::size_t WindowBytes(const NodeCountsFacts &facts) {
  return Braced(NameBytes("from_ns") + DecimalTextBytes(facts.from_ns) + NameBytes("to_ns") +
                    DecimalTextBytes(facts.to_ns) + NameBytes("from_utc_ns") + UtcBytes(facts.from_utc_ns) +
                    NameBytes("to_utc_ns") + UtcBytes(facts.to_utc_ns),
                4U);
}

struct Totals {
  std::uint64_t succeeded{0U};
  std::uint64_t failed{0U};
};
[[nodiscard]] Totals TotalsOf(const NodeCountsFacts &facts) {
  Totals totals;
  for (const auto &node : facts.nodes) {
    totals.succeeded += node.succeeded;
    totals.failed += node.failed;
  }
  return totals;
}
[[nodiscard]] std::size_t TotalsBytes(const Totals &totals) {
  return Braced(NameBytes("succeeded") + CountBytes(totals.succeeded) + NameBytes("failed") + CountBytes(totals.failed),
                2U);
}

/// Why a count window does not fit the format.
[[nodiscard]] std::optional<std::string> CountsRefusal(const NodeCountsFacts &facts) {
  if (!StartId(facts.application_start_id))
    return std::string("the counts' application start is not 16 lowercase hex digits");
  if (!RunNumber(facts.program_run_id))
    return std::string("the counts' run number is out of range");
  if (!Named<lk::P4NodeCountsReason>(facts.reason, lk::EnumNamesP4NodeCountsReason()).has_value())
    return "unknown counts reason '" + facts.reason + "'";
  if (facts.from_ns < 0 || facts.to_ns < facts.from_ns)
    return std::string("the counts' window is invalid");
  std::uint64_t succeeded = 0U;
  std::uint64_t failed = 0U;
  const std::string *previous = nullptr;
  for (const auto &node : facts.nodes) {
    if (!Identity(node.node_instance_id) || !Identity(node.node_id))
      return std::string("a counted node's identity is empty, oversized or not NFC");
    if (previous != nullptr && !(*previous < node.node_instance_id))
      return std::string("the counted nodes are not sorted and unique");
    previous = &node.node_instance_id;
    if (node.succeeded + node.failed == 0U || !SafeCount(node.succeeded) || !SafeCount(node.failed))
      return std::string("a counted node's counts are out of range");
    if (node.first_finished_ns < facts.from_ns || node.last_finished_ns < node.first_finished_ns ||
        node.last_finished_ns > facts.to_ns)
      return std::string("a counted node's times are outside its window");
    succeeded += node.succeeded;
    failed += node.failed;
  }
  if (!SafeCount(succeeded) || !SafeCount(failed))
    return std::string("the counts' totals are out of range");
  return std::nullopt;
}

}  // namespace

// ---------------------------------------------------------------------------
// The format checks (the loop; a refusal is dropped, counted and logged).
// ---------------------------------------------------------------------------

std::optional<std::string> AttemptRefusal(const AttemptRecordFacts &facts) {
  using Outcome = lk::P4AttemptOutcome;
  if (!RunNumber(facts.attempt.program_run_id) || !RunNumber(facts.attempt.node_attempt_id))
    return std::string("the attempt's run or attempt number is out of range");
  if (!Identity(facts.attempt.node_instance_id) || !Identity(facts.node_id))
    return std::string("the attempt's node identity is empty, oversized or not NFC");
  // v4: a `not_started` attempt carries its cause as its error (OD-440).
  const bool errored =
      facts.outcome == Outcome::failed || facts.outcome == Outcome::interrupted || facts.outcome == Outcome::not_started;
  if (facts.error.has_value() != errored)
    return std::string(
        "a node attempt carries its error exactly when it failed, was interrupted or was not started");
  if (facts.error.has_value() && !ErrorCode(*facts.error))
    return std::string("the attempt's error code is empty or oversized");
  if (facts.detail.has_value() &&
      (*facts.detail != lk::P4AttemptDetail::effect_not_observed || facts.outcome != Outcome::succeeded ||
       (facts.node_id != "io.set_output" && facts.node_id != "io.set_outputs")))
    return std::string("the attempt's detail requires a successful I/O output write");
  if (facts.caused_by.has_value() != (facts.outcome == Outcome::stopped_by_earlier_failure))
    return std::string("a node attempt names caused_by exactly when it was stopped by an earlier failure");
  if (facts.caused_by.has_value() &&
      (!Identity(facts.caused_by->node_instance_id) || !RunNumber(facts.caused_by->node_attempt_id)))
    return std::string("the attempt's caused_by is malformed");
  if (facts.finished_at_ns < 0 || !std::isfinite(facts.duration_ms) || facts.duration_ms < 0.0)
    return std::string("the attempt's end time or duration is invalid");
  for (const auto *text : {&facts.scene_operation, &facts.scene_resource_id})
    if (text->has_value() && !Identity(**text))
      return std::string("the attempt's scene identity is empty, oversized or not NFC");
  if (facts.blend_joined_into.has_value() && !Identity(*facts.blend_joined_into))
    return std::string("the attempt's blend_joined_into is empty, oversized or not NFC");
  if (facts.pick_evidence && !facts.pick_evidence->copy.get())
    return std::string("pick evidence exceeds its schema capacity");
  if (const auto &model = facts.applied_model) {
    const auto valid = [](const std::string &value) {
      return value.size() <= lk::catalog::kIdentityBytes && Identity(value);
    };
    if (!facts.rejected_pose || !valid(model->graph_revision) || !valid(model->retained_bundle_id))
      return std::string("the applied model requires a rejected pose and both captured identities");
  }
  if (facts.pick_evidence && (facts.outcome != Outcome::failed || facts.node_id != "planning.plan_pick_sequence"))
    return std::string("pick evidence requires a failed pick plan");
  if (const auto &pose = facts.rejected_pose) {
    const auto &tool = pose->gripper_joints;
    if (facts.outcome != Outcome::failed || !Identity(pose->component_id) || pose->joints.joint_names.empty() ||
        pose->joints.joint_names.size() != pose->joints.positions_rad.size() ||
        (tool && (tool->joint_names.empty() || tool->joint_names.size() != tool->positions_si.size())) ||
        pose->candidate_index.has_value() != pose->stage.has_value())
      return std::string("a rejected pose requires a failed attempt, component, paired joints and paired grasp metadata");
  }
  if (facts.trigger_count > kMaxAttemptTriggers)
    return std::string("the attempt lists more than 8 triggers");
  for (std::size_t i = 0U; i < facts.trigger_count; ++i) {
    const TriggerRecord &trigger = facts.triggers[i];
    if (trigger.index >= kMaxAttemptTriggers)
      return std::string("a trigger's index is out of range");
    if (!trigger.fired && (trigger.fired_at_ns.has_value() || trigger.answer.has_value()))
      return std::string("a trigger that did not fire carries no firing and no answer");
    if (trigger.answer.has_value() && trigger.answer->error.has_value() &&
        (trigger.answer->outcome == lk::TriggerOutcome::succeeded || !ErrorCode(*trigger.answer->error)))
      return std::string("a trigger's error is malformed or belongs to a succeeded write");
  }
  return std::nullopt;
}

std::optional<std::string> TriggerAnswerRefusal(const TriggerAnswerFacts &facts) {
  if (!RunNumber(facts.attempt.program_run_id) || !RunNumber(facts.attempt.node_attempt_id))
    return std::string("the trigger answer's run or attempt number is out of range");
  if (!Identity(facts.attempt.node_instance_id))
    return std::string("the trigger answer's node identity is empty, oversized or not NFC");
  if (facts.index >= kMaxAttemptTriggers)
    return std::string("the trigger answer's index is out of range");
  if (facts.answer.error.has_value() &&
      (facts.answer.outcome == lk::TriggerOutcome::succeeded || !ErrorCode(*facts.answer.error)))
    return std::string("the trigger answer's error is malformed or belongs to a succeeded write");
  return std::nullopt;
}

std::optional<std::string> RunEventRefusal(const RunEventFacts &facts) {
  if (!RunNumber(facts.program_run_id))
    return std::string("the run event's run number is out of range");
  if (facts.occurred_at_ns < 0)
    return std::string("the run event's time is negative");
  if (facts.error.has_value() && !ErrorCode(*facts.error))
    return std::string("the run event's error code is empty or oversized");
  return std::nullopt;
}

std::optional<std::string> ResetOutcomeRefusal(const ResetOutcomeFacts &facts) {
  const auto outcome = Named<lk::P4ResetOutcome>(facts.outcome, lk::EnumNamesP4ResetOutcome());
  if (!outcome.has_value())
    return "unknown Reset outcome '" + facts.outcome + "'";
  if (facts.error.has_value() != (*outcome != lk::P4ResetOutcome::succeeded))
    return std::string("a Reset outcome carries its error exactly when it did not succeed");
  if (facts.error.has_value() && !ErrorCode(*facts.error))
    return std::string("the Reset outcome's error code is empty or oversized");
  if (facts.program_run_id.has_value() && !RunNumber(*facts.program_run_id))
    return std::string("the Reset outcome's run number is out of range");
  return std::nullopt;
}

void AppendKey(std::string &text, const std::string_view key) {
  const std::size_t separator = text.empty() ? 0U : 2U;
  if (text.size() + separator + key.size() > kKeyListBytes)
    return;
  if (separator != 0U)
    text += ", ";
  text += key;
}

std::optional<std::string> CommandFinishedRefusal(const CommandFinishedFacts &facts) {
  if (!Identity(facts.command))
    return std::string("the command's name is empty, oversized or not NFC");
  if (facts.error.has_value() != (facts.outcome != lk::P4ResetOutcome::succeeded))
    return std::string("a command carries its error exactly when it did not succeed");
  if (facts.error.has_value() && !ErrorCode(*facts.error))
    return std::string("the command's error code is empty or oversized");
  if (facts.program_run_id.has_value() && !RunNumber(*facts.program_run_id))
    return std::string("the command's run number is out of range");
  if (facts.repeat_count == 0U || !SafeCount(facts.repeat_count))
    return std::string("the command's repeat count is out of range");
  return std::nullopt;
}

std::variant<std::vector<NodeCountsPart>, std::string> NodeCountsParts(const NodeCountsFacts &facts) {
  if (auto why = CountsRefusal(facts))
    return std::move(*why);
  // Each part holds at most 512 nodes and stays within the record bound:
  // its nodes' canonical bytes within the bound less 4 KiB for the members
  // around them (a node entry is at most about 1 KiB: its two identities
  // are at most 256 bytes each).
  constexpr std::size_t kNodeBytes = kMaximumProgramRecordBytes - 4U * 1024U;
  std::vector<NodeCountsPart> parts;
  std::vector<std::size_t> sizes;
  sizes.reserve(facts.nodes.size());
  std::size_t first = 0U;
  std::size_t bytes = 0U;
  for (std::size_t i = 0U; i < facts.nodes.size(); ++i) {
    const std::size_t size = NodeCountEntryBytes(facts.nodes[i]) + 1U;
    if (i > first && (i - first == kNodeCountsPerRecord || bytes + size > kNodeBytes)) {
      parts.push_back(NodeCountsPart{first, i});
      first = i;
      bytes = 0U;
    }
    bytes += size;
    sizes.push_back(size);
  }
  parts.push_back(NodeCountsPart{first, facts.nodes.size()});
  // The record: its window, totals and identity around its nodes.
  const Totals totals = TotalsOf(facts);
  const std::size_t around = NameBytes("schema_version") + TextBytes(kProgramNodeCountsSchema) +
                             NameBytes("application_start_id") + TextBytes(facts.application_start_id) +
                             NameBytes("program_run_id") + CountBytes(facts.program_run_id) + NameBytes("reason") +
                             TextBytes(facts.reason) + NameBytes("part") + NameBytes("parts") +
                             CountBytes(parts.size()) + NameBytes("window") + WindowBytes(facts) +
                             NameBytes("nodes") + NameBytes("totals") + TotalsBytes(totals);
  for (std::size_t part = 0U; part < parts.size(); ++part) {
    std::size_t nodes = 0U;
    for (std::size_t i = parts[part].first; i < parts[part].last; ++i)
      nodes += sizes[i] - 1U;
    const std::size_t count = parts[part].last - parts[part].first;
    if (Braced(around + CountBytes(part + 1U) + Braced(nodes, count), 9U) > kMaximumProgramRecordBytes)
      return std::string("a count record exceeds its byte bound");
  }
  return parts;
}

std::size_t FlightRecorderBytes(const FlightRecorderFacts &facts) {
  const FlightRecorderTrigger &trigger = facts.trigger;
  std::size_t attempts = 0U;
  for (const auto &attempt : facts.attempts)
    attempts += AttemptEntryBytes(attempt);
  const std::size_t trigger_bytes = Braced(
      NameBytes("kind") + TextBytes(trigger.kind) + NameBytes("at_ns") + DecimalTextBytes(facts.at_ns) +
          NameBytes("at_utc_ns") + UtcBytes(facts.at_utc_ns) + NameBytes("node_instance_id") +
          (trigger.node_instance_id.has_value() ? TextBytes(*trigger.node_instance_id) : kNullBytes) +
          NameBytes("node_attempt_id") +
          (trigger.node_attempt_id.has_value() ? CountBytes(*trigger.node_attempt_id) : kNullBytes) +
          NameBytes("stop_event_id") +
          (trigger.stop_event_id.has_value() ? CountBytes(*trigger.stop_event_id) : kNullBytes) + NameBytes("code") +
          (trigger.code.has_value() ? TextBytes(*trigger.code) : kNullBytes),
      7U);
  const std::size_t counts = Braced(NameBytes("window") + WindowBytes(facts.counts) + NameBytes("totals") +
                                        TotalsBytes(TotalsOf(facts.counts)) + NameBytes("parts") +
                                        CountBytes(facts.counts_parts),
                                    3U);
  return Braced(NameBytes("schema_version") + TextBytes(kProgramFlightRecorderSchema) +
                    NameBytes("application_start_id") + TextBytes(facts.application_start_id) +
                    NameBytes("program_run_id") + CountBytes(facts.program_run_id) + NameBytes("trigger") +
                    trigger_bytes + NameBytes("attempts") + Braced(attempts, facts.attempts.size()) +
                    NameBytes("overwritten") + CountBytes(facts.overwritten) + NameBytes("counts") + counts,
                7U);
}

std::optional<std::string> FlightRecorderRefusal(const FlightRecorderFacts &facts) {
  const FlightRecorderTrigger &trigger = facts.trigger;
  if (!StartId(facts.application_start_id))
    return std::string("the flight recorder's application start is not 16 lowercase hex digits");
  if (!RunNumber(facts.program_run_id) || facts.counts.program_run_id != facts.program_run_id)
    return std::string("the flight recorder's run number is out of range or differs from its counts'");
  if (!Named<lk::P4FlightRecorderTriggerKind>(trigger.kind, lk::EnumNamesP4FlightRecorderTriggerKind()).has_value())
    return "unknown flight-recorder trigger '" + trigger.kind + "'";
  if (facts.at_ns < 0)
    return std::string("the flight recorder's time is negative");
  if ((trigger.node_instance_id.has_value() && !Identity(*trigger.node_instance_id)) ||
      (trigger.code.has_value() && !Identity(*trigger.code)))
    return std::string("the flight recorder's trigger node or code is empty, oversized or not NFC");
  if ((trigger.node_attempt_id.has_value() && !RunNumber(*trigger.node_attempt_id)) ||
      (trigger.stop_event_id.has_value() && !RunNumber(*trigger.stop_event_id)))
    return std::string("the flight recorder's trigger attempt or Stop event is out of range");
  if (facts.attempts.size() > kFlightRecorderAttempts || !SafeCount(facts.overwritten))
    return std::string("the flight recorder holds more than 200 attempts or its overwritten count is out of range");
  if (auto why = CountsRefusal(facts.counts))
    return "the flight recorder's counts: " + *why;
  if (!SafeCount(facts.counts_parts))
    return std::string("the flight recorder's counts: the counts' parts are out of range");
  for (const auto &attempt : facts.attempts) {
    if (attempt.attempt.program_run_id != facts.program_run_id)
      return std::string("a flight-recorder attempt belongs to another run");
    if (auto why = AttemptRefusal(attempt))
      return "a flight-recorder attempt: " + *why;
  }
  try {
    if (FlightRecorderBytes(facts) > kMaximumProgramRecordBytes)
      return std::string("the flight recorder exceeds its byte bound");
  } catch (const std::exception &error) {
    return std::string("the flight recorder cannot be encoded: ") + error.what();
  }
  return std::nullopt;
}

std::size_t RunTextSizesBytes(const RunTextSizesFacts &facts) {
  std::size_t sizes = 0U;
  for (const auto &size : facts.sizes)
    sizes += Braced(NameBytes("key") + TextBytes(size.key) + NameBytes("bytes") + CountBytes(size.bytes), 2U);
  return Braced(NameBytes("schema_version") + TextBytes(kProgramRunTextSizesSchema) +
                    NameBytes("application_start_id") + TextBytes(facts.application_start_id) +
                    NameBytes("program_run_id") + CountBytes(facts.program_run_id) + NameBytes("at_ns") +
                    DecimalTextBytes(facts.at_ns) + NameBytes("at_utc_ns") + UtcBytes(facts.at_utc_ns) +
                    NameBytes("sizes") + Braced(sizes, facts.sizes.size()),
                6U);
}

std::optional<std::string> RunTextSizesRefusal(const RunTextSizesFacts &facts) {
  if (!StartId(facts.application_start_id))
    return std::string("the run text sizes' application start is not 16 lowercase hex digits");
  if (!RunNumber(facts.program_run_id))
    return std::string("the run text sizes' run number is out of range");
  if (facts.at_ns < 0)
    return std::string("the run text sizes' time is negative");
  if (facts.sizes.empty())
    return std::string("the run text sizes name no key");
  for (const auto &size : facts.sizes)
    if (size.key.empty() || size.key.size() > kProgramKeyBytes || !SafeCount(size.bytes))
      return std::string("a run text size's key is empty or oversized, or its size is out of range");
  if (RunTextSizesBytes(facts) > kMaximumProgramRecordBytes)
    return std::string("the run text sizes exceed their byte bound");
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// HistoryEncoder: the generated P4 input structs, filled from the facts.
// ---------------------------------------------------------------------------

struct HistoryEncoder::Storage {
  /// The input views and their texts (bump storage, kept across frames).
  Arena arena{64U * 1024U};

  void Reset() { arena.Reset(); }
  /// The entry's error: the typed LinkError as it failed, copied whole with
  /// the generated Copy (OD-511 (c)).
  [[nodiscard]] static const lk::LinkErrorIn *Error(Build &b, link::Encoder &encoder, const TypedError &error) {
    auto *out = b.arena.Make<lk::LinkErrorIn>(1U);
    out->built = lk::Copy(encoder, error.error());
    return out;
  }
  void Attempt(Build &b, link::Encoder &encoder, const AttemptRecordFacts &facts, lk::P4NodeAttemptIn &out) {
    out.program_run_id = facts.attempt.program_run_id;
    out.node_instance_id = facts.attempt.node_instance_id;
    out.node_id = facts.node_id;
    out.node_attempt_id = facts.attempt.node_attempt_id;
    out.started_at_utc_ns = facts.started_at_utc_ns;
    out.finished_at_ns = arena.Decimal(facts.finished_at_ns);
    out.finished_at_utc_ns = facts.finished_at_utc_ns;
    out.duration_ms = facts.duration_ms;
    out.outcome = facts.outcome;
    if (facts.error.has_value())
      out.error = Error(b, encoder, *facts.error);
    if (facts.scene_operation.has_value())
      out.scene_operation = *facts.scene_operation;
    if (facts.scene_resource_id.has_value())
      out.scene_resource_id = *facts.scene_resource_id;
    if (facts.caused_by.has_value()) {
      auto *cause = b.arena.Make<lk::NodeAddressIn>(1U);
      cause->node_attempt_id = facts.caused_by->node_attempt_id;
      cause->node_instance_id = facts.caused_by->node_instance_id;
      out.caused_by = cause;
    }
    out.ended_by = facts.ended_by;
  }
  [[nodiscard]] const lk::P4CountWindowIn *Window(Build &b, const NodeCountsFacts &facts) {
    auto *out = b.arena.Make<lk::P4CountWindowIn>(1U);
    out->from_ns = arena.Decimal(facts.from_ns);
    out->to_ns = arena.Decimal(facts.to_ns);
    out->from_utc_ns = facts.from_utc_ns;
    out->to_utc_ns = facts.to_utc_ns;
    return out;
  }
  [[nodiscard]] static const lk::P4CountTotalsIn *TotalsIn(Build &b, const NodeCountsFacts &facts) {
    const Totals totals = TotalsOf(facts);
    auto *out = b.arena.Make<lk::P4CountTotalsIn>(1U);
    out->succeeded = totals.succeeded;
    out->failed = totals.failed;
    return out;
  }
};

namespace {

/// An audit event's P4 arm: {event_revision, facts}, the facts filled from
/// the typed event (AuditFactsIn; the P2 audit's form).
template <class AuditIn>
[[nodiscard]] const void *AuditArm(Build &b, const AuditEvent &audit, const void *facts) {
  auto *out = b.arena.Make<AuditIn>(1U);
  out->event_revision = audit.event_revision;
  out->facts = static_cast<decltype(out->facts)>(facts);
  return out;
}

[[nodiscard]] lk::UnionIn<lk::P4RunEventFacts> AuditFacts(Build &b, const AuditEvent &audit) {
  using K = lk::P4RunEventFacts;
  using A = lk::P2AuditFacts;
  const auto facts = AuditFactsIn(b.arena, audit, nullptr);
  switch (facts.type) {
    case A::cycle_recovery_action_applied:
      return {K::cycle_recovery_action_applied, AuditArm<lk::P4AuditRecoveryActionAppliedIn>(b, audit, facts.value)};
    case A::halt_resumed:
      return {K::halt_resumed, AuditArm<lk::P4AuditHaltResumedIn>(b, audit, facts.value)};
    case A::manual_result_staged:
      return {K::manual_result_staged, AuditArm<lk::P4AuditManualResultStagedIn>(b, audit, facts.value)};
    case A::program_operator_choice_answered:
      return {K::program_operator_choice_answered,
              AuditArm<lk::P4AuditOperatorChoiceAnsweredIn>(b, audit, facts.value)};
    case A::held_failure_resolution_refused:
      return {K::held_failure_resolution_refused,
              AuditArm<lk::P4AuditHeldFailureResolutionRefusedIn>(b, audit, facts.value)};
    case A::program_node_mock_simulation:
      return {K::program_node_mock_simulation, AuditArm<lk::P4AuditMockSimulationIn>(b, audit, facts.value)};
    case A::program_runtime_controls_reset:
      return {K::program_runtime_controls_reset, AuditArm<lk::P4AuditRuntimeControlsResetIn>(b, audit, facts.value)};
    case A::program_node_retry:
      return {K::program_node_retry, AuditArm<lk::P4AuditNodeRetryIn>(b, audit, facts.value)};
    case A::program_motion_failed:  // P2 only, never sent to History
    case A::NONE:
      break;
  }
  return {};  // unreachable: every History audit event has a P4 arm
}

}  // namespace

HistoryEncoder::HistoryEncoder(const std::size_t frame_bytes)
    : frame_bytes_(frame_bytes),
      storage_(std::make_unique<Storage>()),
      // The encoder's bound is the frame bound plus room for its reserved
      // paddings; the frame bound itself is checked on the finished bytes.
      encoder_(frame_bytes + 64U * 1024U, lk::catalog::kP4FrameRequestOffsets, lk::catalog::kP4FrameReservedUpFront) {}

HistoryEncoder::~HistoryEncoder() = default;

std::span<const std::uint8_t> HistoryEncoder::Finish(const lk::P4Record type, const void *record) {
  lk::P4RecordFrameIn frame;
  frame.record = {type, record};
  lk::P4FrameIn root;
  root.message = {lk::P4Message::record, &frame};
  const auto bytes = encoder_.Finish(lk::Encode(encoder_, root), lk::P4FrameIdentifier());
  if (encoder_.failed() || bytes.size() > frame_bytes_)
    return {};
  return bytes;
}

std::span<const std::uint8_t> HistoryEncoder::Batch(const std::string_view application_start_id,
                                                    const std::span<const AttemptRecordFacts *const> attempts,
                                                    const std::span<const RunEventFacts *const> events,
                                                    const std::optional<Loss> &loss,
                                                    const std::span<const TriggerAnswerFacts *const> answers) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  try {
    auto *batch = b.arena.Make<lk::P4NodeAttemptBatchIn>(1U);
    batch->application_start_id = application_start_id;
    auto *entries = b.arena.Make<lk::P4NodeAttemptIn>(attempts.size());
    for (std::size_t i = 0U; i < attempts.size(); ++i) {
      s.Attempt(b, encoder_, *attempts[i], entries[i]);
      entries[i].detail = attempts[i]->detail;
      if (attempts[i]->blend_joined_into.has_value())
        entries[i].blend_joined_into = *attempts[i]->blend_joined_into;
      if (const auto &model = attempts[i]->applied_model) {
        auto *in = b.arena.Make<lk::P4AppliedModelIn>(1U);
        in->graph_revision = model->graph_revision;
        in->retained_bundle_id = model->retained_bundle_id;
        entries[i].applied_model = in;
      }
      if (const auto &saved = attempts[i]->pick_evidence) {
        auto *in = b.arena.Make<lk::PickEvidenceIn>(1U);
        in->built = lk::Copy(encoder_, *saved->copy.get());
        entries[i].pick_evidence = in;
      }
      if (const auto &pose = attempts[i]->rejected_pose) {
        auto *in = b.arena.Make<lk::RejectedPoseIn>(1U);
        const auto mark = b.arena.Here();
        in->built = lk::Encode(encoder_, *RejectedPoseView(b.arena, *pose, true));
        b.arena.Rewind(mark);
        entries[i].rejected_pose = in;
      }
      if (const auto &inputs = attempts[i]->resolved_inputs) {
        auto *in = b.arena.Make<lk::P4ResolvedInputsIn>(1U);
        // Encode from the immutable attempt now. The projected parameter
        // object and the scratch views need only live through this Encode.
        const auto mark = b.arena.Here();
        const auto parameters = lk::params::ToCanonicalValue(inputs->parameters);
        in->parameters = b.Members(parameters.as_object());
        auto *keys = b.arena.Make<lk::MemberIn>(inputs->blackboard.size());
        std::size_t next = 0U;
        for (const auto &[name, value] : inputs->blackboard) {
          keys[next].name = name;
          keys[next++].value = b.Value(value);
        }
        in->blackboard = {keys, inputs->blackboard.size()};
        auto *origins = b.arena.Make<lk::P4InputOriginIn>(inputs->origins.size());
        next = 0U;
        for (const auto &[path, source] : inputs->origins) {
          auto &origin = origins[next++];
          origin.path = path;
          origin.kind = source.first;
          if (source.second.has_value())
            origin.reference = *source.second;
        }
        in->origins = {origins, inputs->origins.size()};
        const auto offset = lk::Encode(encoder_, *in);
        if (encoder_.failed())
          return {};
        b.arena.Rewind(mark);
        *in = {};
        in->built = offset;
        entries[i].resolved_inputs = in;
      }
      // OD-505 (71): the deciding F4, copied typed from its verified message
      // (built before the batch's tables; Encode takes the built offset).
      if (const auto *assessment = attempts[i]->assessment.as<lk::OperationAssessmentValue>()) {
        auto *in = b.arena.Make<lk::OperationAssessmentValueIn>(1U);
        in->built = lk::Copy(encoder_, *assessment);
        entries[i].assessment = in;
      }
      // v5 (D35): every trigger of a motion, fired or not.
      if (const std::size_t count = attempts[i]->trigger_count; count != 0U) {
        auto *triggers = b.arena.Make<lk::TriggerEntryIn>(count);
        for (std::size_t t = 0U; t < count; ++t) {
          const TriggerRecord &trigger = attempts[i]->triggers[t];
          lk::TriggerEntryIn &out = triggers[t];
          out.index = trigger.index;
          out.fired = trigger.fired;
          out.fired_at_ns = trigger.fired_at_ns;
          out.point_used = trigger.point_used;
          out.lag_s = trigger.lag_s;
          out.fired_at_start_by_lag = trigger.fired_at_start_by_lag;
          if (trigger.answer.has_value()) {
            out.outcome = trigger.answer->outcome;
            if (trigger.answer->error.has_value())
              out.error = Storage::Error(b, encoder_, *trigger.answer->error);
          }
        }
        entries[i].triggers = lk::Seq<lk::TriggerEntryIn>{triggers, count};
      }
    }
    batch->attempts = {entries, attempts.size()};
    if (!answers.empty()) {
      auto *rows = b.arena.Make<lk::P4TriggerAnswerIn>(answers.size());
      for (std::size_t i = 0U; i < answers.size(); ++i) {
        const TriggerAnswerFacts &answer = *answers[i];
        lk::P4TriggerAnswerIn &row = rows[i];
        row.program_run_id = answer.attempt.program_run_id;
        row.node_instance_id = answer.attempt.node_instance_id;
        row.node_attempt_id = answer.attempt.node_attempt_id;
        row.index = answer.index;
        row.outcome = answer.answer.outcome;
        if (answer.answer.error.has_value())
          row.error = Storage::Error(b, encoder_, *answer.answer.error);
      }
      batch->trigger_answers = lk::Seq<lk::P4TriggerAnswerIn>{rows, answers.size()};
    }
    auto *rows = b.arena.Make<lk::P4RunEventIn>(events.size());
    for (std::size_t i = 0U; i < events.size(); ++i) {
      const RunEventFacts &event = *events[i];
      lk::P4RunEventIn &row = rows[i];
      row.program_run_id = event.program_run_id;
      row.outcome = event.outcome;
      row.occurred_at_ns = s.arena.Decimal(event.occurred_at_ns);
      row.occurred_at_utc_ns = event.occurred_at_utc_ns;
      if (event.error.has_value())
        row.error = Storage::Error(b, encoder_, *event.error);
      if (const auto *started = std::get_if<RunStartedFacts>(&event.facts)) {
        auto *facts = b.arena.Make<lk::P4RunStartedFactsIn>(1U);
        facts->scenario_id = started->scenario_id;
        facts->program_revision = started->program_revision;
        facts->applied_record_digest = started->applied_record_digest;
        facts->program_binding_id = started->program_binding_id;
        facts->request_key = started->request_key;
        facts->source_label = started->source_label;
        row.facts = {lk::P4RunEventFacts::program_run_started, facts};
      } else if (const auto *finished = std::get_if<RunFinishedFacts>(&event.facts)) {
        auto *facts = b.arena.Make<lk::P4RunFinishedFactsIn>(1U);
        facts->run_revision = finished->run_revision;
        facts->end_reason = finished->end_reason;
        facts->stopped_by = finished->stopped_by;
        facts->rule_id = finished->rule_id;
        facts->component_id = finished->component_id;
        facts->node_instance_id = finished->node_instance_id;
        facts->late_ticks = finished->late_ticks;
        facts->longest_tick_ms = finished->longest_tick_ms;
        row.facts = {lk::P4RunEventFacts::program_run_finished, facts};
      } else if (const auto *miss = std::get_if<BlendMissFacts>(&event.facts)) {
        auto *facts = b.arena.Make<lk::P4BlendNotPossibleIn>(1U);
        facts->node_instance_id = miss->node_instance_id;
        facts->node_attempt_id = miss->node_attempt_id;
        facts->reason = miss->reason;
        facts->operation_id = miss->operation_id;
        facts->stop_event_id = miss->stop_event_id;
        facts->join_failure = miss->join_failure;
        if (miss->reason_node_instance_id) facts->reason_node_instance_id = *miss->reason_node_instance_id;
        facts->error_reason = miss->error_reason;
        facts->join_part = miss->check.part;
        facts->join_check = miss->check.check;
        facts->join_measured = miss->check.measured;
        facts->join_allowed = miss->check.allowed;
        row.facts = {lk::P4RunEventFacts::blend_not_possible, facts};
      } else {
        row.facts = AuditFacts(b, std::get<AuditEvent>(event.facts));
      }
    }
    batch->run_events = {rows, events.size()};
    if (loss.has_value()) {
      auto *lost = b.arena.Make<lk::P4BatchLossIn>(1U);
      lost->count = loss->count;
      lost->first_lost_utc_ns = loss->first_utc;
      lost->last_lost_utc_ns = loss->last_utc;
      batch->lost_since_last_batch = lost;
    }
    return Finish(lk::P4Record::node_attempt_batch, batch);
  } catch (const std::exception &) {
    return {};  // a record the schema has no form for: lost and counted by the caller
  }
}

std::span<const std::uint8_t> HistoryEncoder::NodeCounts(const NodeCountsFacts &facts, const NodeCountsPart nodes,
                                                         const std::uint64_t part, const std::uint64_t parts) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  auto *record = b.arena.Make<lk::P4NodeCountsIn>(1U);
  record->application_start_id = facts.application_start_id;
  record->program_run_id = facts.program_run_id;
  record->reason = *Named<lk::P4NodeCountsReason>(facts.reason, lk::EnumNamesP4NodeCountsReason());
  record->part = part;
  record->parts = parts;
  record->window = s.Window(b, facts);
  record->totals = Storage::TotalsIn(b, facts);
  const std::size_t count = nodes.last - nodes.first;
  auto *rows = b.arena.Make<lk::P4NodeCountIn>(count);
  for (std::size_t i = 0U; i < count; ++i) {
    const NodeCountFacts &node = facts.nodes[nodes.first + i];
    rows[i].node_instance_id = node.node_instance_id;
    rows[i].node_id = node.node_id;
    rows[i].succeeded = node.succeeded;
    rows[i].failed = node.failed;
    rows[i].first_finished_ns = s.arena.Decimal(node.first_finished_ns);
    rows[i].last_finished_ns = s.arena.Decimal(node.last_finished_ns);
    rows[i].first_finished_utc_ns = node.first_finished_utc_ns;
    rows[i].last_finished_utc_ns = node.last_finished_utc_ns;
  }
  record->nodes = {rows, count};
  return Finish(lk::P4Record::node_counts, record);
}

std::span<const std::uint8_t> HistoryEncoder::FlightRecorder(const FlightRecorderFacts &facts) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  try {
    auto *record = b.arena.Make<lk::P4FlightRecorderIn>(1U);
    record->application_start_id = facts.application_start_id;
    record->program_run_id = facts.program_run_id;
    auto *trigger = b.arena.Make<lk::P4FlightRecorderTriggerIn>(1U);
    trigger->kind =
        *Named<lk::P4FlightRecorderTriggerKind>(facts.trigger.kind, lk::EnumNamesP4FlightRecorderTriggerKind());
    trigger->at_ns = s.arena.Decimal(facts.at_ns);
    trigger->at_utc_ns = facts.at_utc_ns;
    trigger->node_instance_id = facts.trigger.node_instance_id;
    trigger->node_attempt_id = facts.trigger.node_attempt_id;
    trigger->stop_event_id = facts.trigger.stop_event_id;
    trigger->code = facts.trigger.code;
    record->trigger = trigger;
    auto *attempts = b.arena.Make<lk::P4NodeAttemptIn>(facts.attempts.size());
    for (std::size_t i = 0U; i < facts.attempts.size(); ++i)
      s.Attempt(b, encoder_, facts.attempts[i], attempts[i]);
    record->attempts = {attempts, facts.attempts.size()};
    record->overwritten = facts.overwritten;
    auto *counts = b.arena.Make<lk::P4CountsSummaryIn>(1U);
    counts->window = s.Window(b, facts.counts);
    counts->totals = Storage::TotalsIn(b, facts.counts);
    counts->parts = facts.counts_parts;
    record->counts = counts;
    return Finish(lk::P4Record::flight_recorder, record);
  } catch (const std::exception &) {
    return {};
  }
}

std::span<const std::uint8_t> HistoryEncoder::RunTextSizes(const RunTextSizesFacts &facts) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  try {
    auto *record = b.arena.Make<lk::P4RunTextSizesIn>(1U);
    record->application_start_id = facts.application_start_id;
    record->program_run_id = facts.program_run_id;
    record->at_ns = s.arena.Decimal(facts.at_ns);
    record->at_utc_ns = facts.at_utc_ns;
    auto *rows = b.arena.Make<lk::P4RunTextValueSizeIn>(facts.sizes.size());
    for (std::size_t i = 0U; i < facts.sizes.size(); ++i) {
      rows[i].key = facts.sizes[i].key;
      rows[i].bytes = facts.sizes[i].bytes;
    }
    record->sizes = {rows, facts.sizes.size()};
    return Finish(lk::P4Record::run_text_sizes, record);
  } catch (const std::exception &) {
    return {};
  }
}

std::span<const std::uint8_t> HistoryEncoder::ResetOutcome(const ResetOutcomeFacts &facts) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  try {
    auto *reset = b.arena.Make<lk::P4ResetFactsIn>(1U);
    reset->reload_initial_scene = facts.reload_initial_scene;
    reset->reset_robot_position = facts.reset_robot_position;
    reset->reset_stored_values = facts.reset_stored_values;
    reset->program_run_id = facts.program_run_id;
    reset->program_revision = facts.program_revision;
    reset->applied_record_digest = facts.applied_record_digest;
    reset->scene_revision_id = facts.scene_revision_id;
    reset->scene_content_hash = facts.scene_content_hash;
    reset->cause_code = facts.cause_code;
    auto *record = b.arena.Make<lk::P4ResetOutcomeRecordIn>(1U);
    record->outcome = *Named<lk::P4ResetOutcome>(facts.outcome, lk::EnumNamesP4ResetOutcome());
    record->reset = reset;
    if (facts.error.has_value())
      record->error = Storage::Error(b, encoder_, *facts.error);
    record->request_key = facts.request_key;
    record->source_label = facts.source_label;
    return Finish(lk::P4Record::reset_outcome, record);
  } catch (const std::exception &) {
    return {};
  }
}

std::span<const std::uint8_t> HistoryEncoder::CommandFinished(const CommandFinishedFacts &facts) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  try {
    auto *record = b.arena.Make<lk::P4CommandFinishedIn>(1U);
    record->command = facts.command;
    record->outcome = facts.outcome;
    if (facts.error.has_value())
      record->error = Storage::Error(b, encoder_, *facts.error);
    record->request_key = facts.request_key;
    record->source_label = facts.source_label;
    record->program_run_id = facts.program_run_id;
    record->node_instance_id = facts.node_instance_id;
    record->key = facts.key;
    record->keys = facts.keys;
    record->key_count = facts.key_count;
    record->reason = facts.reason;
    record->failed_writes = facts.failed_writes;
    record->repeat_count = facts.repeat_count;
    record->duration_ms = facts.duration_ms;
    return Finish(lk::P4Record::command_finished, record);
  } catch (const std::exception &) {
    return {};
  }
}

// ---------------------------------------------------------------------------
// HistoryRecorder
// ---------------------------------------------------------------------------

HistoryRecorder::HistoryRecorder(RecordSubmitter &records, const MonotonicClock &clock, UtcClock utc, LogSink &log,
                                 std::string application_start_id)
    : records_(records),
      clock_(clock),
      utc_(std::move(utc)),
      log_(log),
      application_start_id_(std::move(application_start_id)) {}

void HistoryRecorder::OpenRun(const RunId run, std::vector<RunLeaf> leaves) {
  std::sort(leaves.begin(), leaves.end(),
            [](const RunLeaf &a, const RunLeaf &b) { return a.node_instance_id < b.node_instance_id; });
  RunRecords records;
  records.counts.reserve(leaves.size());
  records.last.resize(leaves.size());
  records.index.reserve(leaves.size());
  records.ran.reserve(leaves.size());
  for (auto &node : leaves) {
    records.index.emplace(node.node_instance_id, records.counts.size());
    NodeCountFacts row;
    row.node_instance_id = std::move(node.node_instance_id);
    row.node_id = std::move(node.node_id);
    records.counts.push_back(std::move(row));
  }
  records.window_from_ns = clock_.Now();
  records.window_from_utc_ns = utc_();
  records.ring.reserve(kFlightRecorderAttempts);
  runs_.insert_or_assign(run, std::move(records));
}

void HistoryRecorder::AttemptStarted(const NodeAttempt &attempt) {
  const Nanoseconds now = clock_.Now();
  const std::int64_t wall = utc_();
  for (std::size_t i = 0U; i < open_count_; ++i)
    if (open_[i].run == attempt.program_run_id && open_[i].node_instance_id == attempt.node_instance_id) {
      open_[i].started_ns = now;
      open_[i].started_utc_ns = wall;
      return;
    }
  if (open_count_ == open_.size())
    open_.emplace_back();
  OpenAttempt &slot = open_[open_count_++];
  slot.run = attempt.program_run_id;
  slot.node_instance_id.assign(attempt.node_instance_id);  // keeps the slot's buffer
  slot.started_ns = now;
  slot.started_utc_ns = wall;
}

void HistoryRecorder::CloseOpen(const std::size_t slot) {
  std::swap(open_[slot], open_[open_count_ - 1U]);  // both buffers kept
  --open_count_;
}

namespace {

/// OD-673: an error as two attempts' outcomes are compared: whole, without
/// its reference (each error the engine makes carries its own). Failure path
/// only; allocates.
[[nodiscard]] CanonicalValue ErrorOutcome(const std::optional<TypedError> &error) {
  if (!error.has_value() || error->empty())
    return CanonicalValue();
  CanonicalValue value = ErrorValue(*error);
  if (!value.is_object())
    return value;
  CanonicalValue::Object members = std::move(value).take_object();
  std::erase_if(members, [](const auto &member) { return member.first == "reference"; });
  return CanonicalValue(std::move(members));
}

/// The same values read: the resolved parameters, the keys read and where
/// each sourced value came from. Compares in place; allocates nothing.
[[nodiscard]] bool SameInputs(const AttemptInputs *a, const AttemptInputs *b) {
  if (a == nullptr || b == nullptr)
    return a == b;
  return a->parameters == b->parameters && a->blackboard == b->blackboard && a->origins == b->origins;
}

}  // namespace

void HistoryRecorder::AttemptFinished(AttemptRecordFacts facts, const bool instant, AttemptInputs *inputs) {
  const Nanoseconds now = clock_.Now();
  const std::int64_t wall = utc_();
  std::pair<Nanoseconds, std::int64_t> started{now, wall};
  for (std::size_t i = 0U; i < open_count_; ++i)
    if (open_[i].run == facts.attempt.program_run_id && open_[i].node_instance_id == facts.attempt.node_instance_id) {
      started = {open_[i].started_ns, open_[i].started_utc_ns};
      CloseOpen(i);
      break;
    }
  facts.started_at_utc_ns = started.second;
  facts.finished_at_ns = now;
  facts.finished_at_utc_ns = wall;
  // runtime.py: round((finished - started) / 1e6, 3).
  facts.duration_ms = std::round(static_cast<double>(now - started.first) / 1e3) / 1e3;
  if (facts.duration_ms < 0.0)
    facts.duration_ms = 0.0;
  const auto run = runs_.find(facts.attempt.program_run_id);
  RunRecords *records = run != runs_.end() ? &run->second : nullptr;
  const bool succeeded = facts.outcome == link::P4AttemptOutcome::succeeded;
  std::size_t counted_index = 0U;
  LastRecorded *last = nullptr;
  if (records != nullptr)
    if (const auto index = records->index.find(facts.attempt.node_instance_id); index != records->index.end()) {
      counted_index = index->second;
      last = &records->last[counted_index];
    }
  // OD-673: an instant attempt that succeeded or failed with its node's
  // previous recorded outcome is counted; every other attempt gets its batch
  // entry, and once the writer admitted it, it is its node's previous
  // recorded attempt. An entry refused or lost at admission leaves none, so
  // the next attempt is recorded.
  const bool count = last != nullptr && instant && last->present &&
                     (succeeded || facts.outcome == link::P4AttemptOutcome::failed) &&
                     last->outcome == facts.outcome && last->detail == facts.detail &&
                     SameInputs(inputs, last->inputs.get()) &&
                     (facts.error.has_value() ? !last->error.is_null() && ErrorOutcome(facts.error) == last->error
                                              : last->error.is_null());
  if (!count && instant && inputs != nullptr)
    facts.resolved_inputs = std::make_shared<AttemptInputs>(std::move(*inputs));
  if (count) {
    NodeCountFacts &node = records->counts[counted_index];
    if (node.succeeded + node.failed == 0U) {
      node.first_finished_ns = now;
      node.first_finished_utc_ns = wall;
      records->ran.push_back(counted_index);
      if (!records->deadline.has_value())
        records->deadline = now + kNodeCountsPeriod;
    }
    ++(succeeded ? node.succeeded : node.failed);
    node.last_finished_ns = now;
    node.last_finished_utc_ns = wall;
  } else {
    bool admitted = false;
    if (auto why = AttemptRefusal(facts))
      Refused("node attempt", *why);
    else
      admitted = records_.SubmitAttempt(facts);
    if (last != nullptr) {
      last->present = admitted;
      if (admitted) {
        last->outcome = facts.outcome;
        last->detail = facts.detail;
        last->error = ErrorOutcome(facts.error);
        last->inputs = facts.resolved_inputs;
      }
    }
  }
  if (records == nullptr)
    return;
  // The attempt's batch entry carries the deciding F4 and the I/O result
  // detail. Keep the flight recorder's attempt shape.
  facts.assessment = KeptFact{};
  facts.detail.reset();
  facts.blend_joined_into.reset();
  facts.rejected_pose.reset();
  facts.applied_model.reset();
  facts.pick_evidence.reset();
  facts.resolved_inputs.reset();
  // The flight recorder keeps every attempt, the last 200 (memory only; its
  // record is built only when it is saved).
  if (records->ring.size() < kFlightRecorderAttempts) {
    records->ring.push_back(std::move(facts));
  } else {
    records->ring[records->next] = std::move(facts);
    records->next = (records->next + 1U) % kFlightRecorderAttempts;
  }
  ++records->attempts;
}

NodeCountsFacts HistoryRecorder::TakeCounts(const RunId run, RunRecords &records, const std::string_view reason,
                                            const Nanoseconds now, const std::int64_t utc) {
  NodeCountsFacts counts;
  counts.application_start_id = application_start_id_;
  counts.program_run_id = run;
  counts.reason = std::string(reason);
  counts.from_ns = records.window_from_ns;
  counts.from_utc_ns = records.window_from_utc_ns;
  counts.to_ns = now;
  counts.to_utc_ns = utc;
  std::sort(records.ran.begin(), records.ran.end());  // the counts are sorted by node
  counts.nodes.reserve(records.ran.size());
  for (const std::size_t index : records.ran) {
    NodeCountFacts &count = records.counts[index];
    counts.nodes.push_back(count);
    count.succeeded = 0U;
    count.failed = 0U;
  }
  records.ran.clear();
  records.deadline.reset();
  records.window_from_ns = now;
  records.window_from_utc_ns = utc;
  return counts;
}

std::size_t HistoryRecorder::WriteCounts(const NodeCountsFacts &counts) {
  if (counts.nodes.empty())
    return 0U;  // only nodes that ran in the window are listed
  auto built = NodeCountsParts(counts);
  if (auto *why = std::get_if<std::string>(&built)) {
    Refused("node counts", *why);
    return 0U;
  }
  const auto &parts = std::get<std::vector<NodeCountsPart>>(built);
  for (std::size_t part = 0U; part < parts.size(); ++part) {
    const auto frame = encoder_.NodeCounts(counts, parts[part], part + 1U, parts.size());
    if (frame.empty()) {
      Refused("node counts", "the counts cannot be encoded");
      return part;
    }
    records_.SubmitRecord(frame);
  }
  return parts.size();
}

void HistoryRecorder::FlushCounts(const RunId run, const std::string_view reason) {
  const auto found = runs_.find(run);
  if (found == runs_.end() || found->second.ran.empty())
    return;
  WriteCounts(TakeCounts(run, found->second, reason, clock_.Now(), utc_()));
}

void HistoryRecorder::FlushDueCounts() {
  const Nanoseconds now = clock_.Now();
  for (auto &[run, records] : runs_)
    if (records.deadline.has_value() && *records.deadline <= now)
      WriteCounts(TakeCounts(run, records, "period", now, utc_()));
  std::erase_if(episodes_, [&](CommandEpisode &episode) {
    if (episode.last_ns + kHistoryEpisodeQuiet > now)
      return false;
    EndEpisode(episode);
    return true;
  });
  if (next_loss_report_.has_value() && *next_loss_report_ <= now) {
    next_loss_report_.reset();
    if (refused_unreported_ != 0U) {
      records_.CountLost(std::exchange(refused_unreported_, 0U));
      next_loss_report_ = now + kHistoryEpisodeQuiet;
    }
  }
}

void HistoryRecorder::Finish() {
  for (auto &[run, records] : runs_)
    if (!records.ran.empty())
      WriteCounts(TakeCounts(run, records, "period", clock_.Now(), utc_()));
  for (CommandEpisode &episode : episodes_)
    EndEpisode(episode);
  episodes_.clear();
  next_loss_report_.reset();
  if (refused_unreported_ != 0U)
    records_.CountLost(std::exchange(refused_unreported_, 0U));
}

std::optional<Nanoseconds> HistoryRecorder::Deadline() const {
  std::optional<Nanoseconds> earliest;
  for (const auto &[run, records] : runs_) {
    static_cast<void>(run);
    if (records.deadline.has_value() && (!earliest.has_value() || *records.deadline < *earliest))
      earliest = records.deadline;
  }
  const auto due = [&earliest](const Nanoseconds at) {
    if (!earliest.has_value() || at < *earliest)
      earliest = at;
  };
  for (const auto &episode : episodes_)
    due(episode.last_ns + kHistoryEpisodeQuiet);
  if (next_loss_report_.has_value())
    due(*next_loss_report_);
  return earliest;
}

void HistoryRecorder::SaveFlightRecorder(const RunId run, FlightRecorderTrigger trigger) {
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return;
  RunRecords &records = found->second;
  FlightRecorderFacts facts;
  facts.application_start_id = application_start_id_;
  facts.program_run_id = run;
  facts.trigger = std::move(trigger);
  facts.at_ns = clock_.Now();
  facts.at_utc_ns = utc_();
  // The counts of this instant: their nodes in their own records (reason
  // flight_recorder), the flight recorder names the window, totals and parts.
  facts.counts = TakeCounts(run, records, "flight_recorder", facts.at_ns, facts.at_utc_ns);
  facts.counts_parts = WriteCounts(facts.counts);
  // Oldest first: once the ring is full, `next` is its oldest entry.
  facts.attempts.reserve(records.ring.size());
  for (std::size_t i = 0U; i < records.ring.size(); ++i)
    facts.attempts.push_back(records.ring[(records.next + i) % records.ring.size()]);
  facts.overwritten = records.attempts - records.ring.size();
  if (auto why = FlightRecorderRefusal(facts)) {
    Refused("flight recorder", *why);
    return;
  }
  const auto frame = encoder_.FlightRecorder(facts);
  if (frame.empty()) {
    Refused("flight recorder", "the flight recorder cannot be encoded");
    return;
  }
  records_.SubmitRecord(frame);
}

void HistoryRecorder::RunTextSizes(const RunId run, std::vector<RunTextValueSize> sizes) {
  if (sizes.empty())
    return;  // only runs in which a key held text are listed
  RunTextSizesFacts facts;
  facts.application_start_id = application_start_id_;
  facts.program_run_id = run;
  facts.at_ns = clock_.Now();
  facts.at_utc_ns = utc_();
  facts.sizes = std::move(sizes);
  if (auto why = RunTextSizesRefusal(facts)) {
    Refused("run text sizes", *why);
    return;
  }
  const auto frame = encoder_.RunTextSizes(facts);
  if (frame.empty()) {
    Refused("run text sizes", "the run text sizes cannot be encoded");
    return;
  }
  records_.SubmitRecord(frame);
}

void HistoryRecorder::SubmitEvent(RunEventFacts entry) {
  entry.occurred_at_ns = clock_.Now();
  entry.occurred_at_utc_ns = utc_();
  if (auto why = RunEventRefusal(entry)) {
    Refused("run event", *why);
    return;
  }
  records_.SubmitRunEvent(std::move(entry));
}

void HistoryRecorder::RunStarted(const RunId run, RunStartedFacts facts) {
  RunEventFacts entry;
  entry.program_run_id = run;
  entry.outcome = link::P4RunEventOutcome::started;
  entry.facts = std::move(facts);
  SubmitEvent(std::move(entry));
}

void HistoryRecorder::RunFinished(const RunId run, const link::P4RunEventOutcome outcome, RunFinishedFacts facts,
                                  std::optional<TypedError> error) {
  RunEventFacts entry;
  entry.program_run_id = run;
  entry.outcome = outcome;
  entry.error = std::move(error);
  entry.facts = std::move(facts);
  SubmitEvent(std::move(entry));
}

void HistoryRecorder::TriggerAnswered(const TriggerAnswerFacts &facts) {
  if (auto why = TriggerAnswerRefusal(facts)) {
    Refused("trigger answer", *why);
    return;
  }
  records_.SubmitTriggerAnswer(facts);
}

void HistoryRecorder::BlendNotPossible(const NodeAttempt &attempt, const link::P2BlendReasonCode reason,
                                       std::optional<std::uint64_t> operation_id,
                                       std::optional<std::uint64_t> stop_event_id,
                                       std::optional<link::ErrorDetailsPlanningFailureJoinFailure> join_failure,
                                       std::optional<std::string> reason_node,
                                       std::optional<link::ErrorReason> error_reason,
                                       const BlendCheckFacts &check, std::optional<TypedError> error) {
  RunEventFacts entry;
  entry.error = std::move(error);
  entry.program_run_id = attempt.program_run_id;
  entry.outcome = link::P4RunEventOutcome::recorded;
  // The motion itself is the record's node; a reason naming it is no second node.
  if (reason_node == attempt.node_instance_id) reason_node.reset();
  entry.facts = BlendMissFacts{attempt.node_instance_id, attempt.node_attempt_id, reason, operation_id,
                               stop_event_id, join_failure, std::move(reason_node), error_reason, check};
  SubmitEvent(std::move(entry));
}

void HistoryRecorder::Audit(const RunId run, AuditEvent event) {
  RunEventFacts entry;
  entry.program_run_id = run;
  entry.outcome = link::P4RunEventOutcome::recorded;
  entry.facts = std::move(event);
  SubmitEvent(std::move(entry));
}

void HistoryRecorder::ResetOutcome(const ResetOutcomeFacts &facts) {
  if (auto why = ResetOutcomeRefusal(facts)) {
    Refused("Reset outcome", *why);
    return;
  }
  const auto frame = encoder_.ResetOutcome(facts);
  if (frame.empty()) {
    Refused("Reset outcome", "the Reset outcome cannot be encoded");
    return;
  }
  records_.SubmitRecord(frame);
}

void HistoryRecorder::CommandFinished(const CommandFinishedFacts &facts) {
  if (auto why = CommandFinishedRefusal(facts)) {
    Refused("command end", *why);
    return;
  }
  const auto frame = encoder_.CommandFinished(facts);
  if (frame.empty()) {
    Refused("command end", "the command's end cannot be encoded");
    return;
  }
  records_.SubmitRecord(frame);
}

void HistoryRecorder::CommandFailed(CommandFinishedFacts facts) {
  const Nanoseconds now = clock_.Now();
  const auto same = [&facts](const CommandEpisode &episode) {
    const CommandFinishedFacts &kept = episode.facts;
    return kept.command == facts.command && kept.outcome == facts.outcome && kept.source_label == facts.source_label &&
           kept.error.has_value() == facts.error.has_value() &&
           (!facts.error.has_value() ||
            (kept.error->code() == facts.error->code() && kept.error->reason() == facts.error->reason()));
  };
  const auto found = std::find_if(episodes_.begin(), episodes_.end(), same);
  if (found != episodes_.end() && found->last_ns + kHistoryEpisodeQuiet > now) {
    facts.repeat_count = found->facts.repeat_count + 1U;
    found->facts = std::move(facts);
    found->last_ns = now;
    return;
  }
  if (found != episodes_.end()) {
    EndEpisode(*found);
    episodes_.erase(found);
  } else if (episodes_.size() >= kMaximumCommandEpisodes) {
    const auto oldest = std::min_element(episodes_.begin(), episodes_.end(),
                                         [](const auto &a, const auto &b) { return a.last_ns < b.last_ns; });
    EndEpisode(*oldest);
    episodes_.erase(oldest);
  }
  CommandFinished(facts);
  facts.repeat_count = 0U;
  episodes_.push_back(CommandEpisode{std::move(facts), now, now});
}

void HistoryRecorder::EndEpisode(CommandEpisode &episode) {
  if (episode.facts.repeat_count == 0U)
    return;
  episode.facts.duration_ms = static_cast<double>(episode.last_ns - episode.first_ns) / 1e6;
  CommandFinished(episode.facts);
}

void HistoryRecorder::ForgetRun(const RunId run) {
  FlushCounts(run, "run_end");
  runs_.erase(run);
  for (std::size_t i = 0U; i < open_count_;)
    if (open_[i].run == run)
      CloseOpen(i);
    else
      ++i;
}

void HistoryRecorder::Refused(const std::string_view what, const std::string &why) {
  ++refused_;
  log_.Warning({}, "Program History " + std::string(what) + " dropped (refused_count=" + std::to_string(refused_) +
                       "): " + why);
  // The first at once, later ones together (FlushDueCounts).
  ++refused_unreported_;
  if (next_loss_report_.has_value())
    return;
  records_.CountLost(std::exchange(refused_unreported_, 0U));
  next_loss_report_ = clock_.Now() + kHistoryEpisodeQuiet;
}

}  // namespace manyforge::program_engine
