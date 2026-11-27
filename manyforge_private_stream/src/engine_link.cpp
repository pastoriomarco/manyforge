// The engine link's frames, codec and sequence rules; see engine_link.hpp.

#include "manyforge_private_stream/engine_link.hpp"

#include <manyforge_content_identity/canonical_value.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <initializer_list>
#include <string>
#include <utility>

namespace manyforge::engine_link {
namespace {

namespace ci = manyforge::content_identity;
using Object = CanonicalValue::Object;

[[noreturn]] void Violation(const std::string &message) {
  throw EnvelopeViolation(message);
}

// --- encoding --------------------------------------------------------------

[[nodiscard]] CanonicalValue Counter(const std::uint64_t value,
                                     const std::string_view name) {
  if (value == 0U || value > kMaximumSafeInteger)
    Violation(std::string(name) + " must be one safe integer from 1");
  return CanonicalValue(static_cast<double>(value));
}

[[nodiscard]] CanonicalValue Text(const std::string &value,
                                  const std::string_view name) {
  if (value.empty())
    Violation(std::string(name) + " must be a non-empty string");
  return CanonicalValue(value);
}

[[nodiscard]] CanonicalValue ErrorValue(const LinkError &error) {
  return CanonicalValue(Object{
      {"code", Text(error.code, "error.code")},
      {"details", CanonicalValue(error.details)},
      {"message", CanonicalValue(error.message)},
      {"producer", CanonicalValue(error.producer)}});
}

[[nodiscard]] std::string Frame(Object members, const std::string_view type) {
  members.emplace_back("api_version",
                       CanonicalValue(std::string(kEngineLinkApiVersion)));
  members.emplace_back("type", CanonicalValue(std::string(type)));
  // The value orders the members (RFC 8785).
  return ci::canonical_json(CanonicalValue(std::move(members)));
}

// --- decoding --------------------------------------------------------------

/// The root's members are exactly `names` (plus api_version and type).
void ExactMembers(const CanonicalValue &root,
                  const std::initializer_list<std::string_view> names,
                  const std::string_view type) {
  const auto &members = root.as_object();
  if (members.size() != names.size() + 2U)
    Violation("a " + std::string(type) + " frame has other members");
  for (const auto name : names)
    if (root.find_object_member(name) == nullptr)
      Violation("a " + std::string(type) + " frame lacks " + std::string(name));
}

[[nodiscard]] const CanonicalValue &Member(const CanonicalValue &root,
                                           const std::string_view name) {
  const auto *member = root.find_object_member(name);
  if (member == nullptr)
    Violation("frame member " + std::string(name) + " is missing");
  return *member;
}

[[nodiscard]] std::uint64_t ReadCounter(const CanonicalValue &value,
                                        const std::string_view name) {
  if (!value.is_number())
    Violation(std::string(name) + " must be a number");
  const double number = value.as_number();
  if (!(number >= 1.0) || std::floor(number) != number ||
      number > static_cast<double>(kMaximumSafeInteger))
    Violation(std::string(name) + " must be one safe integer from 1");
  return static_cast<std::uint64_t>(number);
}

/// A subject's `request_id`: one safe integer from 1, else nullopt.
[[nodiscard]] std::optional<std::uint64_t> SafeCounter(const CanonicalValue &value) {
  if (!value.is_number()) return std::nullopt;
  const double number = value.as_number();
  if (!(number >= 1.0) || std::floor(number) != number ||
      number > static_cast<double>(kMaximumSafeInteger))
    return std::nullopt;
  return static_cast<std::uint64_t>(number);
}

[[nodiscard]] std::string ReadText(const CanonicalValue &value,
                                   const std::string_view name,
                                   const bool non_empty = true) {
  if (!value.is_string() || (non_empty && value.as_string().empty()))
    Violation(std::string(name) + " must be a non-empty string");
  return value.as_string();
}

[[nodiscard]] Object ReadObject(const CanonicalValue &value,
                                const std::string_view name) {
  if (!value.is_object())
    Violation(std::string(name) + " must be an object");
  return value.as_object();
}

[[nodiscard]] Role ReadRole(const CanonicalValue &value) {
  const auto name = ReadText(value, "role");
  for (const auto role : {Role::kProgramRunner, Role::kExecutionHost,
                          Role::kManager, Role::kModelReceiver})
    if (RoleName(role) == name)
      return role;
  Violation("role is unknown");
}

[[nodiscard]] LinkError ReadError(const CanonicalValue &value) {
  if (!value.is_object() || value.as_object().size() != 4U)
    Violation("error must be {code, details, message, producer}");
  return LinkError{ReadText(Member(value, "code"), "error.code"),
                   ReadText(Member(value, "message"), "error.message", false),
                   ReadObject(Member(value, "details"), "error.details"),
                   ReadText(Member(value, "producer"), "error.producer", false)};
}

/// The parsed root of one frame and its type.
struct Parsed {
  CanonicalValue root;
  std::string type;
};

[[nodiscard]] Parsed Parse(const std::string_view bytes,
                           const std::size_t maximum_bytes) {
  if (bytes.size() > maximum_bytes)
    Violation("frame exceeds its byte bound");
  Parsed parsed;
  try {
    ci::CanonicalJsonParseLimits limits;
    limits.maximum_bytes = maximum_bytes;
    limits.maximum_depth = ci::kMaximumCanonicalJsonDepth;
    parsed.root = ci::parse_canonical_json(bytes, limits);
  } catch (const ci::CanonicalValueError &error) {
    Violation(std::string("frame is not canonical JSON: ") + error.what());
  }
  if (!parsed.root.is_object())
    Violation("frame root must be an object");
  const auto *version = parsed.root.find_object_member("api_version");
  if (version == nullptr || !version->is_string() ||
      version->as_string() != kEngineLinkApiVersion)
    Violation("frame version is unsupported");
  parsed.type = ReadText(Member(parsed.root, "type"), "type");
  return parsed;
}

[[nodiscard]] Hello DecodeHello(const CanonicalValue &root) {
  ExactMembers(root, {"application_start_id", "role"}, "hello");
  return Hello{ReadRole(Member(root, "role")),
               ReadText(Member(root, "application_start_id"),
                        "application_start_id")};
}

[[nodiscard]] ErrorFrame DecodeError(const CanonicalValue &root) {
  ExactMembers(root, {"error"}, "error");
  return ErrorFrame{ReadError(Member(root, "error"))};
}

[[nodiscard]] Request DecodeRequest(const CanonicalValue &root) {
  ExactMembers(root,
               {"command", "element", "members", "node", "program_run_id",
                "request_id"},
               "request");
  Request request;
  request.request_id = ReadCounter(Member(root, "request_id"), "request_id");
  if (const auto &run = Member(root, "program_run_id"); !run.is_null())
    request.program_run_id = ReadCounter(run, "program_run_id");
  if (const auto &node = Member(root, "node"); !node.is_null()) {
    if (!node.is_object() || node.as_object().size() != 2U)
      Violation("node must be {node_attempt_id, node_instance_id} or null");
    request.node = NodeAddress{
        ReadText(Member(node, "node_instance_id"), "node.node_instance_id"),
        ReadCounter(Member(node, "node_attempt_id"), "node.node_attempt_id")};
  }
  const auto &element = Member(root, "element");
  request.element = ReadObject(element, "element");
  static_cast<void>(ReadText(Member(element, "kind"), "element.kind"));
  request.command = ReadText(Member(root, "command"), "command");
  request.members = ReadObject(Member(root, "members"), "members");
  return request;
}

[[nodiscard]] Accepted DecodeAccepted(const CanonicalValue &root) {
  ExactMembers(root, {"request_id", "seq", "value"}, "accepted");
  return Accepted{ReadCounter(Member(root, "seq"), "seq"),
                  ReadCounter(Member(root, "request_id"), "request_id"),
                  ReadObject(Member(root, "value"), "value")};
}

[[nodiscard]] Result DecodeResult(const CanonicalValue &root) {
  const auto &ok = Member(root, "ok");
  if (!ok.is_bool())
    Violation("result ok must be a boolean");
  ExactMembers(root, {"ok", "request_id", "seq", ok.as_bool() ? "value" : "error"},
               "result");
  Result result;
  result.seq = ReadCounter(Member(root, "seq"), "seq");
  result.request_id = ReadCounter(Member(root, "request_id"), "request_id");
  if (ok.as_bool())
    result.outcome = ReadObject(Member(root, "value"), "value");
  else
    result.outcome = ReadError(Member(root, "error"));
  return result;
}

[[nodiscard]] Fact DecodeFact(const CanonicalValue &root) {
  ExactMembers(root, {"fact", "seq", "subject", "value"}, "fact");
  return Fact{ReadCounter(Member(root, "seq"), "seq"),
              ReadText(Member(root, "fact"), "fact"),
              ReadObject(Member(root, "subject"), "subject"),
              ReadObject(Member(root, "value"), "value")};
}

}  // namespace

std::string_view RoleName(const Role role) noexcept {
  switch (role) {
    case Role::kProgramRunner:
      return "program_runner";
    case Role::kExecutionHost:
      return "execution_host";
    case Role::kManager:
      return "manager";
    case Role::kModelReceiver:
      return "model_receiver";
  }
  return "program_runner";
}

std::string EncodeFrame(const Hello &frame) {
  return Frame({{"application_start_id",
                 Text(frame.application_start_id, "application_start_id")},
                {"role", CanonicalValue(std::string(RoleName(frame.role)))}},
               "hello");
}

std::string EncodeFrame(const Request &frame) {
  bool has_kind = false;
  for (const auto &[name, value] : frame.element)
    has_kind = has_kind ||
               (name == "kind" && value.is_string() && !value.as_string().empty());
  if (!has_kind)
    Violation("element must carry a non-empty string kind");
  CanonicalValue node(nullptr);
  if (frame.node.has_value())
    node = CanonicalValue(Object{
        {"node_attempt_id",
         Counter(frame.node->node_attempt_id, "node.node_attempt_id")},
        {"node_instance_id",
         Text(frame.node->node_instance_id, "node.node_instance_id")}});
  return Frame(
      {{"command", Text(frame.command, "command")},
       {"element", CanonicalValue(frame.element)},
       {"members", CanonicalValue(frame.members)},
       {"node", std::move(node)},
       {"program_run_id", frame.program_run_id.has_value()
                              ? Counter(*frame.program_run_id, "program_run_id")
                              : CanonicalValue(nullptr)},
       {"request_id", Counter(frame.request_id, "request_id")}},
      "request");
}

std::string EncodeFrame(const Accepted &frame) {
  return Frame({{"request_id", Counter(frame.request_id, "request_id")},
                {"seq", Counter(frame.seq, "seq")},
                {"value", CanonicalValue(frame.value)}},
               "accepted");
}

std::string EncodeFrame(const Result &frame) {
  Object members{{"ok", CanonicalValue(frame.ok())},
                 {"request_id", Counter(frame.request_id, "request_id")},
                 {"seq", Counter(frame.seq, "seq")}};
  if (const auto *value = std::get_if<Object>(&frame.outcome))
    members.emplace_back("value", CanonicalValue(*value));
  else
    members.emplace_back("error", ErrorValue(std::get<LinkError>(frame.outcome)));
  return Frame(std::move(members), "result");
}

std::string EncodeFrame(const Fact &frame) {
  return Frame({{"fact", Text(frame.fact, "fact")},
                {"seq", Counter(frame.seq, "seq")},
                {"subject", CanonicalValue(frame.subject)},
                {"value", CanonicalValue(frame.value)}},
               "fact");
}

std::string EncodeFrame(const ErrorFrame &frame) {
  return Frame({{"error", ErrorValue(frame.error)}}, "error");
}

EngineFrame DecodeEngineFrame(const std::string_view bytes,
                              const std::size_t maximum_bytes) {
  const auto parsed = Parse(bytes, maximum_bytes);
  if (parsed.type == "request")
    return DecodeRequest(parsed.root);
  if (parsed.type == "hello")
    return DecodeHello(parsed.root);
  if (parsed.type == "error")
    return DecodeError(parsed.root);
  Violation("an engine frame has type " + parsed.type);
}

ReceiverFrame DecodeReceiverFrame(const std::string_view bytes,
                                  const std::size_t maximum_bytes) {
  const auto parsed = Parse(bytes, maximum_bytes);
  if (parsed.type == "result")
    return DecodeResult(parsed.root);
  if (parsed.type == "fact")
    return DecodeFact(parsed.root);
  if (parsed.type == "accepted")
    return DecodeAccepted(parsed.root);
  if (parsed.type == "hello")
    return DecodeHello(parsed.root);
  if (parsed.type == "error")
    return DecodeError(parsed.root);
  Violation("a receiver frame has type " + parsed.type);
}

HelloCheck CheckHello(const Hello &hello, const Role expected,
                      const std::string_view application_start_id) {
  if (hello.role != expected)
    return HelloCheck::kWrongRole;
  if (hello.application_start_id != application_start_id)
    return HelloCheck::kOtherApplicationStart;
  return HelloCheck::kAccepted;
}

FactRequestRule FactRequestRuleOf(const std::string_view fact) noexcept {
  if (fact == kFactWatchMatched || fact == kFactFollowedChanged || fact == kFactJob ||
      fact == kFactBlendStatus || fact == kFactBlendNotPossible || fact == kFactTriggerFired)
    return FactRequestRule::kWhileOpen;
  if (fact == kFactOperationAssessment || fact == kFactPreparationDiscarded ||
      fact == kFactTriggerResult || fact == kFactLateFailure)
    return FactRequestRule::kAfterSent;
  return FactRequestRule::kNone;
}

CanonicalValue::Object SceneRevisionValue(
    const std::uint64_t scene_revision_id,
    const ProjectionRevisionFields &projection_revision,
    const std::span<const SceneAttachmentFields> attachments) {
  std::vector<const SceneAttachmentFields *> ordered;
  ordered.reserve(attachments.size());
  for (const auto &attachment : attachments)
    ordered.push_back(&attachment);
  std::sort(ordered.begin(), ordered.end(),
            [](const SceneAttachmentFields *a, const SceneAttachmentFields *b) {
              return a->scene_resource_id < b->scene_resource_id;
            });
  CanonicalValue::Array rows;
  rows.reserve(ordered.size());
  for (const SceneAttachmentFields *attachment : ordered)
    rows.emplace_back(CanonicalValue::Object{
        {"carried_object_attachment_id",
         CanonicalValue(std::string(attachment->carried_object_attachment_id))},
        {"carried_object_attachment_revision",
         CanonicalValue(
             std::string(attachment->carried_object_attachment_revision))},
        {"command_target_id",
         CanonicalValue(std::string(attachment->command_target_id))},
        {"controllable_component_id",
         CanonicalValue(std::string(attachment->controllable_component_id))},
        {"scene_resource_id",
         CanonicalValue(std::string(attachment->scene_resource_id))},
    });
  return {{"attachments", CanonicalValue(std::move(rows))},
          {"projection_revision",
           CanonicalValue(CanonicalValue::Object{
               {"graph_revision", CanonicalValue(std::string(
                                      projection_revision.graph_revision))},
               {"retained_bundle_id",
                CanonicalValue(std::string(
                    projection_revision.retained_bundle_id))},
               {"scene_revision",
                CanonicalValue(CanonicalValue::Object{
                    {"content_hash",
                     CanonicalValue(std::string(
                         projection_revision.content_hash))},
                    {"revision_id",
                     CanonicalValue(static_cast<double>(
                         projection_revision.revision_id))},
                    {"scene_id",
                     CanonicalValue(std::string(projection_revision.scene_id))},
                })},
           })},
          {"scene_revision_id",
           CanonicalValue(static_cast<double>(scene_revision_id))}};
}

void ReceiverSequence::Sent(const Request &request) {
  last_sent_request_id_ = std::max(last_sent_request_id_, request.request_id);
  outstanding_.emplace(request.request_id,
                       OutstandingRequest{request.request_id,
                                          request.program_run_id, request.node,
                                          false});
}

std::optional<std::string> ReceiverSequence::Admit(const ReceiverFrame &frame) {
  if (std::holds_alternative<Hello>(frame))
    return "a second hello";
  if (std::holds_alternative<ErrorFrame>(frame))
    return std::nullopt;  // The link closes on it; it has no seq.
  std::uint64_t seq = 0U;
  if (const auto *accepted = std::get_if<Accepted>(&frame))
    seq = accepted->seq;
  else if (const auto *result = std::get_if<Result>(&frame))
    seq = result->seq;
  else if (const auto *fact = std::get_if<Fact>(&frame))
    seq = fact->seq;
  if (seq != last_seq_ + 1U)
    return seq <= last_seq_ ? "a duplicate seq " + std::to_string(seq)
                            : "a seq gap before " + std::to_string(seq);
  if (const auto *accepted = std::get_if<Accepted>(&frame)) {
    const auto request = outstanding_.find(accepted->request_id);
    if (request == outstanding_.end())
      return "accepted for unknown request " +
             std::to_string(accepted->request_id);
    if (request->second.accepted)
      return "a second accepted for request " +
             std::to_string(accepted->request_id);
    request->second.accepted = true;
  } else if (const auto *result = std::get_if<Result>(&frame)) {
    if (outstanding_.erase(result->request_id) == 0U)
      return "result for unknown request " + std::to_string(result->request_id);
  } else if (const auto *fact = std::get_if<Fact>(&frame)) {
    // Ordering R1 for a fact that names a request (S1.6).
    const auto rule = FactRequestRuleOf(fact->fact);
    if (rule != FactRequestRule::kNone) {
      const CanonicalValue *named = nullptr;
      for (const auto &[name, value] : fact->subject)
        if (name == "request_id") named = &value;
      const auto id = named != nullptr ? SafeCounter(*named) : std::nullopt;
      if (!id) return "fact " + fact->fact + " names no request";
      const auto request = outstanding_.find(*id);
      if (rule == FactRequestRule::kWhileOpen) {
        if (request == outstanding_.end())
          return "fact " + fact->fact + " for a request not outstanding " + std::to_string(*id);
        if (!request->second.accepted)
          return "fact " + fact->fact + " before the accepted of request " + std::to_string(*id);
      } else if (*id > last_sent_request_id_) {
        return "fact " + fact->fact + " for unknown request " + std::to_string(*id);
      } else if (request != outstanding_.end() && !request->second.accepted &&
                 fact->fact == kFactOperationAssessment) {
        return "fact " + fact->fact + " before the accepted of request " + std::to_string(*id);
      }
    }
  }
  last_seq_ = seq;
  return std::nullopt;
}

std::vector<OutstandingRequest> ReceiverSequence::TakeOutstanding() {
  std::vector<OutstandingRequest> taken;
  taken.reserve(outstanding_.size());
  for (auto &[id, request] : outstanding_)
    taken.push_back(std::move(request));
  outstanding_.clear();
  return taken;
}

std::optional<std::string> EngineSequence::Admit(const Request &request) {
  if (request.request_id <= last_request_id_)
    return "request id " + std::to_string(request.request_id) +
           " does not increase";
  last_request_id_ = request.request_id;
  return std::nullopt;
}

}  // namespace manyforge::engine_link
