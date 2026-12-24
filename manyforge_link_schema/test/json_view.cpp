// Test-only canonical-JSON view of the link schemas; see json_view.hpp. The
// writer and the reader are production code (src/schema_json.cpp,
// src/schema_json_reader.cpp; L2 D6); this file holds the engine-link frame
// mapping.

#include "json_view.hpp"

#include <map>
#include <set>
#include <utility>

namespace manyforge::link::json_view {
namespace {

namespace fb = flatbuffers;
using Object = CanonicalValue::Object;

const Catalog &C() { return Descriptors(); }
const TableDesc &T(int index) { return TableAt(index); }
const EnumDesc &E(int index) { return EnumAt(index); }

/// The test view's own refusals (a frame shape the mapping does not have):
/// `what` names the case, as the path.
[[noreturn]] void Fail(const std::string &what) { throw ViewError(ProblemKind::mismatch, what, "", ""); }

const CanonicalValue *Find(const Object &object, std::string_view name) { return FindMember(object, name); }

// --- frames ------------------------------------------------------------------------

const FieldDesc &FieldOf(int table, std::string_view json) {
  const auto &t = T(table);
  for (std::size_t i = 0; i < t.count; ++i)
    if (json == t.fields[i].json) return t.fields[i];
  Fail(std::string(t.name) + " has no field " + std::string(json));
}

std::string Prefix(std::string_view root) { return std::string(root.substr(0, 2)); }  // "L1"

/// A frame's JSON (one of the six frame types) as the frame union's value.
CanonicalValue FrameMembersFromJson(std::string_view root, const Object &frame, Hints &hints, std::string &type) {
  const auto *t = Find(frame, "type");
  if (t == nullptr || !t->is_string()) Fail("frame without type");
  type = t->as_string();
  const std::string p = Prefix(root);
  hints[p + "Message"] = type;
  Object out;
  auto copy = [&](std::string_view name) {
    if (const auto *v = Find(frame, name)) out.emplace_back(std::string(name), *v);
  };
  if (type == "hello") {
    copy("application_start_id");
    copy("role");
    copy("schema_version");
    copy("owner_routes");
  } else if (type == "run_capacity") {
    copy("program_run_id");
    copy("routes");
    copy("closed");
  } else if (type == "error") {
    copy("error");
  } else if (type == "request") {
    copy("request_id");
    copy("program_run_id");
    copy("node");
    const auto *element = Find(frame, "element");
    const auto *command = Find(frame, "command");
    const auto *members = Find(frame, "members");
    if (element == nullptr || !element->is_object() || command == nullptr || !command->is_string() ||
        members == nullptr)
      Fail("request frame shape");
    Object rest;
    std::string kind;
    for (const auto &[k, v] : element->as_object()) {
      if (k == "kind") kind = v.as_string();
      else rest.emplace_back(k, v);
    }
    out.emplace_back("element", CanonicalValue(std::move(rest)));
    out.emplace_back("body", *members);
    const auto &u = E(EnumIndex(p + "Request"));
    const std::string key = p + "Request";
    if (!hints.contains(key)) {
      // The row(s) of (element, command); several when a command has two member forms.
      std::vector<std::string> rows;
      for (std::size_t i = 1; i < u.count; ++i)
        if (kind == u.values[i].element && command->as_string() == u.values[i].command)
          rows.emplace_back(u.values[i].name);
      if (rows.empty()) Fail("no catalog row for " + kind + "/" + command->as_string());
      if (rows.size() == 1U) hints[key] = rows.front();
    }
  } else if (type == "accepted" || type == "result") {
    copy("request_id");
    if (type == "result") {
      const auto *ok = Find(frame, "ok");
      if (ok == nullptr || !ok->is_bool()) Fail("result without ok");
      if (ok->as_bool()) copy("value");
      else copy("error");
      // L1ResultFrame.mock_simulation (BATCH-050-ROWS-2 B1): the element's
      // START beside the result, whatever its outcome.
      copy("mock_simulation");
    } else {
      copy("value");
    }
  } else if (type == "fact") {
    copy("edges");
    copy("edge_count");
    const auto *fact = Find(frame, "fact");
    if (fact == nullptr || !fact->is_string()) Fail("fact without name");
    hints[p + "Fact"] = fact->as_string();
    Object body;
    if (const auto *s = Find(frame, "subject")) body.emplace_back("subject", *s);
    if (const auto *v = Find(frame, "value")) body.emplace_back("value", *v);
    out.emplace_back("fact", CanonicalValue(std::move(body)));
  } else {
    Fail("unknown frame type " + type);
  }
  // Every frame member belongs to its type.
  static const std::map<std::string, std::set<std::string>, std::less<>> kAllowed{
      {"hello", {"application_start_id", "role", "schema_version", "owner_routes"}},
      {"run_capacity", {"program_run_id", "routes", "closed"}},
      {"error", {"error"}},
      {"request", {"request_id", "program_run_id", "node", "element", "command", "members"}},
      {"accepted", {"request_id", "value"}},
      {"result", {"request_id", "ok", "value", "error", "mock_simulation"}},
      {"fact", {"edges", "edge_count", "fact", "subject", "value"}}};
  for (const auto &[name, v] : frame)
    if (name != "api_version" && name != "type" && !kAllowed.at(type).contains(name))
      Fail("frame " + type + " has member " + name);
  return CanonicalValue(std::move(out));
}

bool IsFrameRoot(std::string_view root) {
  return root == "L1Frame" || root == "L2Frame" || root == "L3Frame";
}

const char *IdentifierOf(std::string_view root) {
  for (std::size_t i = 0; i < C().root_count; ++i)
    if (root == C().roots[i].table) return C().roots[i].identifier;
  Fail("unknown root " + std::string(root));
}

}  // namespace

std::vector<std::uint8_t> MessageFromJson(std::string_view root, std::string_view json, const Hints &given) {
  const auto value = content_identity::parse_canonical_json(json, {content_identity::kMaximumArtifactMessageBytes, 65U});
  if (!value.is_object()) Fail("message is not an object");
  const int table = TableIndex(root);
  Hints hints = given;
  Object members;
  const std::string api_member = T(table).api_member;
  const auto *api = Find(value.as_object(), api_member);
  const bool root_has_api = [&] {
    const auto &t = T(table);
    for (std::size_t i = 0; i < t.count; ++i)
      if (t.fields[i].json == api_member) return true;
    return false;
  }();
  // A root whose JSON has no api version member (json_api_version "") has none to check.
  if (!root_has_api && T(table).json_api_version[0] != '\0') {
    if (api == nullptr || !api->is_string() || api->as_string() != T(table).json_api_version)
      Fail(api_member + " is not " + std::string(T(table).json_api_version));
  }
  fb::FlatBufferBuilder b;
  fb::Offset<void> body;
  if (IsFrameRoot(root)) {
    std::string type;
    const auto message = FrameMembersFromJson(root, value.as_object(), hints, type);
    // The root's one field `message` (untagged union, hinted by `type`).
    body = FromJson(b, table, CanonicalValue(Object{{"message", message}}), hints);
  } else {
    for (const auto &m : value.as_object())
      if (root_has_api || m.first != api_member) members.push_back(m);
    body = FromJson(b, table, CanonicalValue(std::move(members)), hints);
  }
  b.Finish(body, IdentifierOf(root));
  return {b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()};
}

std::string MessageToJson(std::string_view root, const std::uint8_t *buffer) {
  const int table = TableIndex(root);
  const auto *t = fb::GetRoot<fb::Table>(buffer);
  auto json = ToJson(t, table);
  Object out;
  const std::string p = Prefix(root);
  if (IsFrameRoot(root)) {
    const auto &mf = FieldOf(table, "message");
    const auto &mu = E(mf.ref);
    const auto mtype = t->GetField<std::uint8_t>(mf.voffset - 2, 0);
    std::string type;
    int mtable = -1;
    for (std::size_t i = 1; i < mu.count; ++i)
      if (mu.values[i].value == mtype) {
        type = mu.values[i].name;
        mtable = mu.values[i].table;
      }
    const auto *message = t->GetPointer<const fb::Table *>(mf.voffset);
    const auto inner = json.find_object_member("message")->as_object();
    out.emplace_back("type", CanonicalValue(type));
    for (const auto &[k, v] : inner) {
      if (type == "request" && k == "element") {
        const auto &bf = FieldOf(mtable, "body");
        const auto &bu = E(bf.ref);
        const auto btype = message->GetField<std::uint8_t>(bf.voffset - 2, 0);
        for (std::size_t i = 1; i < bu.count; ++i)
          if (bu.values[i].value == btype) {
            Object element = v.as_object();
            element.emplace_back("kind", CanonicalValue(std::string(bu.values[i].element)));
            out.emplace_back("element", CanonicalValue(std::move(element)));
            out.emplace_back("command", CanonicalValue(std::string(bu.values[i].command)));
          }
      } else if (type == "request" && k == "body") {
        out.emplace_back("members", v);
      } else if (type == "fact" && k == "fact") {
        const auto &ff = FieldOf(mtable, "fact");
        const auto &fu = E(ff.ref);
        const auto ftype = message->GetField<std::uint8_t>(ff.voffset - 2, 0);
        for (std::size_t i = 1; i < fu.count; ++i)
          if (fu.values[i].value == ftype) out.emplace_back("fact", CanonicalValue(std::string(fu.values[i].json)));
        for (const auto &m : v.as_object()) out.push_back(m);
      } else {
        out.emplace_back(k, v);
      }
    }
    if (type == "result") out.emplace_back("ok", CanonicalValue(Find(inner, "value") != nullptr));
    out.emplace_back("api_version", CanonicalValue(std::string(T(table).json_api_version)));
  } else {
    out = json.as_object();
    const std::string api_member = T(table).api_member;
    if (Find(out, api_member) == nullptr && T(table).json_api_version[0] != '\0')
      out.emplace_back(api_member, CanonicalValue(std::string(T(table).json_api_version)));
  }
  return content_identity::canonical_json(CanonicalValue(std::move(out)));
}

}  // namespace manyforge::link::json_view
