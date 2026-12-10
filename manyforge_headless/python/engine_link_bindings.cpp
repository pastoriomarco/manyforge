// Python binding of the model receiver's end of L3 (model_receiver_link.hpp;
// slice S2.6, OD-416 D1): `manyforge_headless_py.ModelReceiverLink`. The
// protocol is the C++ link library's. This binding is the receiver's thin
// generated-codec adapter (OD-499 (62) B14; OD-470 (br): Python does not
// decode the binary links, the pybind gateway decodes and encodes once):
// - a request: its verified `L3RequestFrame` read through the generated
//   descriptors into today's JSON view (schema_json::ToCanonicalValue) and
//   handed to Python as {request_id, program_run_id, node, command, members},
//   `command` the L3Request value's catalog command, `members` its table;
// - a result: Python's value written as the L3Result value answering
//   `command` (the value of the same name, l3.fbs) through the generated
//   reader (document::Convert), or a refusal as a typed LinkError.
// A value the schema does not take is the receiver's defect: the request is
// still answered once, refused `model_receiver_response_invalid` (or
// `..._oversized` over the frame bound) with the reader's account as its
// message (C11, C24).
// OD-501 (3), OD-506 (77) S2: a refusal whose text is cut names the History
// record that keeps the whole text (LinkError.history_event_id): the model
// attempt's record when Python passes its id, else the receiver's one
// `engine_request_refused` record (manager_link_refusal_internal.hpp),
// appended over manager-history.sock before the refusal is sent, as the
// attempt audit is committed before its answer.
// Cold path (L3 is "cold", l3_link.fbs): conversions allocate. Every wait
// releases the GIL; Python conversions run with it held.

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <manyforge_link_schema/document_converter.hpp>
#include <manyforge_link_schema/l3_link_encode.generated.hpp>
#include <manyforge_link_schema/l3_link_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../src/manager_link_refusal_internal.hpp"
#include "gateway_py_convert.hpp"
#include "manyforge_headless/event_historian.hpp"
#include "manyforge_headless/history_link.hpp"
#include "manyforge_headless/model_receiver_link.hpp"

namespace manyforge::headless::gateway {
namespace {

namespace py = pybind11;
namespace el = engine_link;
namespace sj = link::schema_json;
namespace doc = link::document;

constexpr std::string_view kProducer = el::kModelReceiverReceiver.producer;
/// The History component of the receiver's own refusal records.
constexpr std::string_view kComponent = "manyforge.model_receiver";
constexpr std::string_view kResponseInvalid = "model_receiver_response_invalid";
constexpr std::size_t kIdentityBytes = static_cast<std::size_t>(link::TextCapacity::identity);
constexpr std::size_t kMessageBytes = static_cast<std::size_t>(link::TextCapacity::message);

/// `text` cut at a UTF-8 character boundary within `limit` bytes (`cut` set
/// when it was): OD-491 (157), C19.
std::string_view Cut(const std::string_view text, const std::size_t limit, bool &cut) noexcept {
  if (text.size() <= limit)
    return text;
  cut = true;
  std::size_t end = limit;
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U)
    --end;
  return text.substr(0U, end);
}

/// The L3Request value's catalog command (l3.fbs `command`), and the
/// L3Result value of the same name answering it.
struct Arm {
  std::string_view command;
  link::L3Result result{link::L3Result::NONE};
  int result_table{-1};
};

const Arm *ArmOfRequest(const link::L3Request type) {
  static const auto arms = [] {
    std::vector<std::pair<std::int64_t, Arm>> out;
    const auto &requests = sj::EnumAt(sj::EnumIndex("L3Request"));
    const auto &results = sj::EnumAt(sj::EnumIndex("L3Result"));
    for (std::size_t i = 1; i < requests.count; ++i) {
      Arm arm{requests.values[i].command};
      for (std::size_t j = 1; j < results.count; ++j)
        if (std::string_view(requests.values[i].name) == results.values[j].name) {
          arm.result = static_cast<link::L3Result>(results.values[j].value);
          arm.result_table = results.values[j].table;
        }
      out.emplace_back(requests.values[i].value, arm);
    }
    return out;
  }();
  for (const auto &[value, arm] : arms)
    if (value == static_cast<std::int64_t>(type))
      return &arm;
  return nullptr;
}

const Arm *ArmOfCommand(const std::string_view command) {
  for (const auto type : link::EnumValuesL3Request())
    if (const Arm *arm = ArmOfRequest(type); arm != nullptr && arm->command == command)
      return arm;
  return nullptr;
}

/// The member `name` of a JSON object, or null.
const CanonicalValue *Member(const CanonicalValue &object, const std::string_view name) {
  return object.is_object() ? sj::FindMember(object.as_object(), name) : nullptr;
}

/// A frame for the server, or the code and account of why there is none.
struct Encoded {
  std::string bytes;
  std::string_view refusal_code;
  std::string account;
};

Encoded Finish(link::Encoder &encoder, link::L3ResultFrameIn &frame) {
  link::L3FrameIn root{};
  root.message = {link::L3Message::result, &frame};
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L3FrameIdentifier());
  if (encoder.failed() || bytes.empty())
    return {{},
            encoder.error() == link::EncodeError::kOversized ? el::kModelReceiverReceiver.frame_too_large_code
                                                             : kResponseInvalid,
            "the L3 result frame is refused by its encoder"};
  return {std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()), {}, {}};
}

std::string_view CodeOf(const doc::DocumentError error) noexcept {
  return error == doc::DocumentError::kOversized ? el::kModelReceiverReceiver.frame_too_large_code
                                                 : kResponseInvalid;
}

/// Request `request_id`'s result: `value` as the L3Result value answering
/// `command`.
Encoded EncodeValue(link::Encoder &encoder, const std::uint64_t request_id, const std::string_view command,
                    const CanonicalValue &value) {
  const Arm *arm = ArmOfCommand(command);
  if (arm == nullptr || arm->result == link::L3Result::NONE)
    return {{}, kResponseInvalid, "L3 has no result for " + std::string(command)};
  encoder.Begin();
  const auto converted = doc::Convert(encoder, arm->result_table, value);
  if (!converted.ok())
    return {{}, CodeOf(converted.refusal.error), converted.refusal.where};
  link::L3ResultFrameIn frame{};
  frame.request_id = request_id;
  frame.value.type = arm->result;
  frame.value.built = converted.offset;
  return Finish(encoder, frame);
}

/// Whether the refusal's texts pass their capacities (EncodeRefusal cuts them).
bool RefusalIsCut(const std::string_view code, const std::string_view message) noexcept {
  return code.size() > kIdentityBytes || message.size() > kMessageBytes;
}

/// Request `request_id`'s refusal: the LinkError {code, message, details,
/// producer} (details closed by `code`, error_details.fbs), its message cut
/// at its capacity and marked (OD-491 (157), C19); a cut one names
/// `history_event_id`, the record keeping its whole text, when there is one
/// (OD-501 (3)).
Encoded EncodeRefusal(link::Encoder &encoder, const std::uint64_t request_id, const std::string_view code,
                      const std::string_view message, CanonicalValue::Object details,
                      const std::string_view history_event_id = {}) {
  static const int kLinkError = sj::TableIndex("LinkError");
  bool cut = false;
  CanonicalValue::Object error;
  error.emplace_back("code", CanonicalValue(std::string(Cut(code, kIdentityBytes, cut))));
  error.emplace_back("message", CanonicalValue(std::string(Cut(message, kMessageBytes, cut))));
  error.emplace_back("details", CanonicalValue(std::move(details)));
  error.emplace_back("producer", CanonicalValue(std::string(kProducer)));
  if (cut)
    error.emplace_back("truncated", CanonicalValue(true));
  if (cut && !history_event_id.empty())
    error.emplace_back("history_event_id", CanonicalValue(std::string(history_event_id)));
  encoder.Begin();
  const auto converted = doc::Convert(encoder, kLinkError, CanonicalValue(std::move(error)));
  if (!converted.ok())
    return {{}, CodeOf(converted.refusal.error), converted.refusal.where};
  link::LinkErrorIn typed{};
  typed.built = flatbuffers::Offset<link::LinkError>(converted.offset.o);
  link::L3ResultFrameIn frame{};
  frame.request_id = request_id;
  frame.error = &typed;
  return Finish(encoder, frame);
}

class PyModelReceiverLink {
 public:
  PyModelReceiverLink(const std::string &manager_run_root, std::string application_start_id)
      : manager_run_root_(manager_run_root) {
    std::optional<GatewayError> failure;
    {
      const py::gil_scoped_release release;
      try {
        server_ = std::make_unique<ModelReceiverServer>(manager_run_root,
                                                        std::move(application_start_id));
      } catch (const GatewayError &error) {
        failure = error;
      }
    }
    if (failure.has_value())
      python::RaiseGatewayError(*failure);
  }

  /// {request_id, program_run_id, node {node_instance_id, node_attempt_id}
  /// | None, command, members}, or None after `timeout_s`.
  py::object NextRequest(const double timeout_s) {
    static const int kRequestFrame = sj::TableIndex("L3RequestFrame");
    const auto bounded = std::clamp(timeout_s, 0.0, 86400.0);
    std::optional<el::ReceivedRequest> request;
    CanonicalValue frame;
    std::string_view command;
    {
      const py::gil_scoped_release release;
      request = server_->Next(std::chrono::milliseconds(static_cast<long long>(bounded * 1000.0)));
      if (request.has_value()) {
        const link::L3RequestFrame *typed = request->l3();
        frame = sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(typed), kRequestFrame);
        // The link verified the frame: its body is a value of L3Request.
        command = ArmOfRequest(typed->body_type())->command;
      }
    }
    if (!request.has_value())
      return py::none();
    py::dict value;
    for (const char *name : {"request_id", "program_run_id", "node"})
      value[name] = python::ToPython(*Member(frame, name));
    value["command"] = std::string(command);
    value["members"] = python::ToPython(*Member(frame, "body"));
    return value;
  }

  /// Request `request_id`'s result `value`, answering its `command`.
  bool SendResult(const std::uint64_t request_id, const std::string &command, const py::handle &value) {
    std::optional<CanonicalValue> json;
    std::string account;
    try {
      json = python::ToCanonical(value);
    } catch (const GatewayError &error) {
      account = error.what();
    }
    const py::gil_scoped_release release;
    link::Encoder encoder = ColdEncoder();
    Encoded encoded = json.has_value() ? EncodeValue(encoder, request_id, command, *json)
                                       : Encoded{{}, kResponseInvalid, std::move(account)};
    return Send(encoder, request_id, std::move(encoded));
  }

  /// Request `request_id`'s typed refusal of its `command`. A cut text
  /// names `history_event_id` (the model attempt's record keeping it), or,
  /// without one, the receiver's own record of this refusal.
  bool SendRefusal(const std::uint64_t request_id, const std::string &command, const std::string &code,
                   const std::string &message, const py::handle &details,
                   const std::optional<std::string> &history_event_id) {
    std::optional<CanonicalValue::Object> members;
    std::string account;
    try {
      members = python::ToCanonicalObject(details);
    } catch (const GatewayError &error) {
      account = error.what();
    }
    const py::gil_scoped_release release;
    link::Encoder encoder = ColdEncoder();
    if (!members.has_value())
      return Send(encoder, request_id, Encoded{{}, kResponseInvalid, std::move(account)});
    std::string kept_in = history_event_id.value_or(std::string());
    if (kept_in.empty() && RefusalIsCut(code, message))
      kept_in = KeepRefusal(request_id, command, code, message, *members);
    return Send(encoder, request_id,
                EncodeRefusal(encoder, request_id, code, message, std::move(*members), kept_in));
  }

  void Close() {
    const py::gil_scoped_release release;
    server_->Close();
  }

 private:
  /// A cold encoder bounded by the receiver's frame bound (l3_link.fbs
  /// answer_bytes); it grows as the answer is built.
  static link::Encoder ColdEncoder() {
    return link::Encoder(link::catalog::kL3FrameAnswerBytes, link::catalog::kL3FrameAnswerOffsets, false);
  }

  /// Hands `encoded` to the link, or answers the request with its refusal:
  /// the reader's account as the message (cut and marked at its capacity),
  /// fallback details empty, so it always encodes.
  bool Send(link::Encoder &encoder, const std::uint64_t request_id, Encoded encoded) {
    if (encoded.refusal_code.empty())
      return server_->SendResult(request_id, std::move(encoded.bytes));
    Encoded refusal = EncodeRefusal(encoder, request_id, encoded.refusal_code, encoded.account, {});
    return server_->SendResult(request_id, std::move(refusal.bytes));
  }

  /// OD-501 (3): the receiver's one History record of a refusal whose text
  /// the wire copy cuts and no model attempt keeps (the Manager's record
  /// form, `engine_request_refused`, whole text up to History's record
  /// ceiling), appended before the refusal is sent; its `event_id`, or empty
  /// when History cannot be reached (the cut copy still answers).
  std::string KeepRefusal(const std::uint64_t request_id, const std::string_view command,
                          const std::string_view code, const std::string_view message,
                          const CanonicalValue::Object &members) const {
    try {
      std::map<std::string, std::string> details;
      for (const auto &[key, value] : members)
        details.emplace(key, value.is_string() ? value.as_string() : content_identity::canonical_json(value));
      auto time = HostHistorianRecordTime();
      const auto record =
          headless::detail::LinkRefusalRecord(std::string(kComponent), code, message, details, kProducer,
                                              {request_id, kProducer, command}, time.occurred_at_ns,
                                              std::move(time.occurred_at_wall));
      RemoteEventHistoryStore store(manager_run_root_);
      static_cast<void>(store.Append(record));
      return record.event_id;
    } catch (const std::exception &) {
      return {};
    }
  }

  std::string manager_run_root_;
  std::unique_ptr<ModelReceiverServer> server_;
};

}  // namespace

void RegisterModelReceiver(py::module_ &module) {
  // History's record ceiling, the one bound of a kept free text (OD-501 (3),
  // OD-506 (77) S2): the model attempt's failure text is kept up to it.
  module.attr("MAXIMUM_HISTORIAN_PAYLOAD_BYTES") = kMaximumHistorianPayloadBytes;
  py::class_<PyModelReceiverLink>(module, "ModelReceiverLink")
      .def(py::init<const std::string &, std::string>(), py::arg("manager_run_root"),
           py::arg("application_start_id"))
      .def("next_request", &PyModelReceiverLink::NextRequest, py::arg("timeout_s"))
      .def("send_result", &PyModelReceiverLink::SendResult, py::arg("request_id"), py::arg("command"),
           py::arg("value"))
      .def("send_refusal", &PyModelReceiverLink::SendRefusal, py::arg("request_id"), py::arg("command"),
           py::arg("code"), py::arg("message"), py::arg("details"), py::arg("history_event_id") = py::none())
      .def("close", &PyModelReceiverLink::Close);
}

}  // namespace manyforge::headless::gateway
