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
// OD-547 (1), OD-560 (2): the receiver is a writer of its own refusals: it
// draws one nonzero epoch at its start, counts its references from 1, and
// records each refusal whole (the typed error with its outside text uncut,
// and its cause) in one `engine_request_refused` record
// (manager_link_refusal_internal.hpp, component `manyforge.model_receiver`,
// top-level `error_reference`), appended over manager-history.sock before the
// refusal is sent. The carried refusal is lean (core::LinkErrorOffset) and
// names the reference when History takes the record. A refusal's typed cause
// comes from Python.
// Cold path (L3 is "cold", l3_link.fbs): conversions allocate. Every wait
// releases the GIL; Python conversions run with it held.

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <manyforge_core/types/link_error_encode.hpp>
#include <manyforge_core/types/typed_error.hpp>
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

/// A frame for the server, or the refusal that answers the request instead.
struct Encoded {
  std::string bytes;
  /// The refusal's code; empty when `bytes` is the frame.
  std::string_view code;
  std::optional<link::ErrorReason> reason;
  bool refused{false};
};

Encoded Refused(const std::string_view code, const link::ErrorReason reason) {
  return {{}, code, reason, true};
}

Encoded Finish(link::Encoder &encoder, link::L3ResultFrameIn &frame) {
  link::L3FrameIn root{};
  root.message = {link::L3Message::result, &frame};
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L3FrameIdentifier());
  if (encoder.failed() || bytes.empty())
    return Refused(encoder.error() == link::EncodeError::kOversized
                       ? el::kModelReceiverReceiver.frame_too_large_code
                       : kResponseInvalid,
                   encoder.error() == link::EncodeError::kOversized
                       ? link::ErrorReason::member_over_capacity
                       : link::ErrorReason::result_frame_refused);
  return {std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()), {}, {}, false};
}

/// Request `request_id`'s result: `value` as the L3Result value answering
/// `command`.
Encoded EncodeValue(link::Encoder &encoder, const std::uint64_t request_id, const std::string_view command,
                    const CanonicalValue &value) {
  const Arm *arm = ArmOfCommand(command);
  if (arm == nullptr || arm->result == link::L3Result::NONE)
    return Refused(kResponseInvalid, link::ErrorReason::command_has_no_result);
  encoder.Begin();
  const auto converted = doc::Convert(encoder, arm->result_table, value);
  if (!converted.ok())
    return Refused(converted.refusal.error == doc::DocumentError::kOversized
                       ? el::kModelReceiverReceiver.frame_too_large_code
                       : kResponseInvalid,
                   converted.refusal.error == doc::DocumentError::kOversized
                       ? link::ErrorReason::member_over_capacity
                       : link::ErrorReason::value_not_canonical);
  link::L3ResultFrameIn frame{};
  frame.request_id = request_id;
  frame.value.type = arm->result;
  frame.value.built = converted.offset;
  return Finish(encoder, frame);
}

/// The typed refusal `code`/`reason`/`details`/`cause` of the Python edge,
/// produced here (the schema's canonical form reads back into the one error
/// type). The peer's `cause` (C18) keeps only the ErrorCause members: code,
/// reason, producer, external_text, reference; one level (OD-511 (d)).
[[nodiscard]] core::ErrorDTO RefusalError(const std::string_view code,
                                          const std::string_view reason,
                                          const CanonicalValue::Object &details,
                                          const std::optional<CanonicalValue::Object> &cause) {
  CanonicalValue::Object value{{"code", CanonicalValue(std::string(code))}};
  if (!reason.empty())
    value.emplace_back("reason", CanonicalValue(std::string(reason)));
  value.emplace_back("details", CanonicalValue(details));
  value.emplace_back("producer", CanonicalValue(std::string(kProducer)));
  if (cause.has_value()) {
    CanonicalValue::Object kept;
    for (const auto &[name, member] : *cause)
      if (name == "code" || name == "reason" || name == "producer" || name == "external_text" ||
          name == "reference")
        kept.emplace_back(name, member);
    value.emplace_back("cause", CanonicalValue(std::move(kept)));
  }
  return core::ErrorFromCanonicalValue(CanonicalValue(std::move(value)));
}

/// Request `request_id`'s refusal: the typed error lean (code, reason, the
/// code's details arm, producer, cause, external text, reference; C19,
/// OD-547 (2)).
Encoded EncodeRefusal(link::Encoder &encoder, const std::uint64_t request_id,
                      const core::ErrorDTO &error) {
  encoder.Begin();
  link::LinkErrorIn typed{};
  typed.built = core::LinkErrorOffset(encoder, error);
  if (encoder.failed())
    return Refused(kResponseInvalid, link::ErrorReason::refusal_shape_invalid);
  link::L3ResultFrameIn frame{};
  frame.request_id = request_id;
  frame.error = &typed;
  return Finish(encoder, frame);
}

/// The receiver's references (OD-547 (1)): one epoch for the process, drawn
/// at its first use (the link's creation), a sequence from 1.
core::ErrorReferenceSource &References() {
  static core::ErrorReferenceSource references(core::DrawWriterEpoch());
  return references;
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
    try {
      json = python::ToCanonical(value);
    } catch (const GatewayError &) {
      json = std::nullopt;
    }
    const py::gil_scoped_release release;
    link::Encoder encoder = ColdEncoder();
    Encoded encoded =
        json.has_value()
            ? EncodeValue(encoder, request_id, command, *json)
            : Refused(kResponseInvalid, link::ErrorReason::value_not_canonical);
    return Send(encoder, request_id, command, std::move(encoded));
  }

  /// Request `request_id`'s typed refusal of its `command` (§0:
  /// `send_refusal(request_id, command, code, reason, details,
  /// external_text=None, cause=None)`). `external_text` carries the outside
  /// text as `{text}`, and `cause` carries the peer's typed error (C18).
  bool SendRefusal(const std::uint64_t request_id, const std::string &command, const std::string &code,
                   const py::object &reason, const py::handle &details,
                   const py::object &external_text, const py::object &cause) {
    std::optional<CanonicalValue::Object> members;
    try {
      members = python::ToCanonicalObject(details);
    } catch (const GatewayError &) {
      members = std::nullopt;
    }
    // The cause is converted with the GIL held, like the details.
    std::optional<CanonicalValue::Object> cause_members;
    if (!cause.is_none()) {
      try {
        cause_members = python::ToCanonicalObject(cause);
      } catch (const GatewayError &) {
        members = std::nullopt;
      }
    }
    std::optional<std::string> text;
    if (!external_text.is_none()) {
      try {
        for (const auto &[name, member] : python::ToCanonicalObject(external_text))
          if (name == "text" && member.is_string())
            text = member.as_string();
      } catch (const GatewayError &) {
        members = std::nullopt;
      }
    }
    // The reason is read while the GIL is still held; a reason that is not
    // text is a refusal shape the receiver cannot carry.
    std::string reason_text;
    bool reason_valid = true;
    if (!reason.is_none()) {
      if (py::isinstance<py::str>(reason))
        reason_text = reason.cast<std::string>();
      else
        reason_valid = false;
    }
    const py::gil_scoped_release release;
    link::Encoder encoder = ColdEncoder();
    if (!members.has_value())
      return Send(encoder, request_id, command,
                  Refused(kResponseInvalid, link::ErrorReason::value_not_canonical));
    if (!reason_valid)
      return Send(encoder, request_id, command,
                  Refused(kResponseInvalid, link::ErrorReason::refusal_shape_invalid));
    core::ErrorDTO error;
    try {
      error = RefusalError(code, reason_text, *members, cause_members);
    } catch (const std::exception &) {
      return Send(encoder, request_id, command,
                  Refused(kResponseInvalid, link::ErrorReason::refusal_shape_invalid));
    }
    if (text.has_value()) core::SetExternalText(error, *text);
    return SendRefused(encoder, request_id, command, std::move(error),
                       text.has_value() ? std::string_view(*text) : std::string_view());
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

  /// Hands `encoded` to the link, or answers the request with its refusal.
  bool Send(link::Encoder &encoder, const std::uint64_t request_id, const std::string_view command,
            Encoded encoded) {
    if (!encoded.refused) return server_->SendResult(request_id, std::move(encoded.bytes));
    auto error = core::MakeError(encoded.code);
    error.reason = encoded.reason;
    error.producer = std::string(kProducer);
    return SendRefused(encoder, request_id, command, std::move(error), {});
  }

  /// Records `error` whole under the receiver's next reference and sends it
  /// lean, naming that reference (OD-547 (1), (2)). `whole_text`: the
  /// refusal's outside text before its entry cut (empty: the error's own).
  bool SendRefused(link::Encoder &encoder, const std::uint64_t request_id,
                   const std::string_view command, core::ErrorDTO error,
                   const std::string_view whole_text) {
    core::SetReference(error, References().Next());
    if (!KeepRefusal(request_id, command, error, whole_text)) error.reference.reset();
    const Encoded refusal = EncodeRefusal(encoder, request_id, error);
    return server_->SendResult(request_id, std::move(refusal.bytes));
  }

  /// OD-547 (1): the receiver's one History record of a refusal (the
  /// Manager's record form, `engine_request_refused`, the error whole, its
  /// text up to History's record ceiling), appended before the refusal is
  /// sent; false when History cannot be reached (the refusal then answers
  /// without a reference).
  bool KeepRefusal(const std::uint64_t request_id, const std::string_view command,
                   const core::ErrorDTO &error, const std::string_view whole_text) const {
    try {
      auto time = HostHistorianRecordTime();
      const auto record = headless::detail::LinkRefusalRecord(
          std::string(kComponent), error, whole_text,
          {request_id, kProducer, command}, time.occurred_at_ns,
          std::move(time.occurred_at_wall));
      RemoteEventHistoryStore store(manager_run_root_);
      static_cast<void>(store.Append(record));
      return true;
    } catch (const std::exception &) {
      return false;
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
      .def("send_refusal", &PyModelReceiverLink::SendRefusal, py::arg("request_id"),
           py::arg("command"), py::arg("code"), py::arg("reason"), py::arg("details"),
           py::arg("external_text") = py::none(), py::arg("cause") = py::none())
      .def("close", &PyModelReceiverLink::Close);
}

}  // namespace manyforge::headless::gateway
