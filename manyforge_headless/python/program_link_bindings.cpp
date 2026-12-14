// Python binding of Headless's side of the Manager's run sockets M1 and M2
// (program_link.hpp). OD-470 (br) (decision 144): Python does not decode the
// binary links; this gateway encodes and decodes each frame once with the
// generated codecs and hands Python today's JSON through the shared
// canonical writer (schema_json::ToCanonicalValue):
// - `call(command, request, limit_s)` (M1): Headless's Hello (role headless,
//   P1Request's schema version; encoded once per link) and the request
//   written from Python's canonical-JSON value as P1RequestFrame
//   {command, request} (document::Convert); the Manager's Hello checked at
//   the connection's first frame (C22: its role and P1Reply's schema
//   version), its reply read into {ok: true, value} or {ok: false, error};
//   an error frame raised as its typed LinkError (C18, C19).
// - `subscribe_status()` (M2): Headless's Hello; the Manager's Hello checked
//   once, then its snapshot and P2's deltas applied in order by the
//   Manager's own P2 state (manager_program_state_internal.hpp
//   ProgramStatus, the one applier of p2.fbs deltas); each publication point
//   given to Python as today's frame {event_class, program_cycle (without
//   kManagerOnlyCycleMembers),
//   schema_version, server_sequence}.
// Cold path (P1Request path "cold"; M2 here feeds the display): conversions
// allocate. Every wait releases the GIL; Python conversions run with it held.
// The link stand-ins of the Manager's M1/M2 for Python tests:
// program_link_standin_bindings.cpp.

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <manyforge_link_schema/common_encode.generated.hpp>
#include <manyforge_link_schema/document_converter.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p1_encode.generated.hpp>
#include <manyforge_link_schema/p2_encode.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "../src/manager_program_state_internal.hpp"
#include "gateway_py_convert.hpp"
#include "manyforge_headless/program_link.hpp"
#include "program_link_frames.hpp"

namespace manyforge::headless::gateway {
namespace {

namespace py = pybind11;
namespace sj = link::schema_json;
namespace doc = link::document;
namespace cat = link::catalog;
using namespace pybind11::literals;
using Clock = std::chrono::steady_clock;

std::chrono::milliseconds Milliseconds(const double seconds) {
  // poll() takes an int; a day bounds one wait call, not the caller's wait.
  const double bounded = std::clamp(seconds, 0.0, 86400.0);
  return std::chrono::milliseconds(static_cast<long long>(bounded * 1000.0));
}

/// P1's refusal of a request that its schema does not take, as the Manager
/// gives it for a malformed M1 request (manager_run_relay_internal.hpp
/// `Malformed`), here before it is sent.
GatewayError RequestRefused(const doc::DocumentRefusal &refusal) {
  if (refusal.error == doc::DocumentError::kOversized) {
    auto error = core::MakeError("program_runner_request_body_oversized",
                                 link::ErrorReason::request_over_bound);
    error.producer = std::string(frames::kRunnerProducer);
    return GatewayError(std::move(error));
  }
  auto error =
      core::ProblemError(refusal.where.empty() ? "p1_request" : refusal.where,
                         core::ProblemKind::mismatch)
          .AsError<link::ErrorDetailsProgramArtifactT>(
              "program_engine_request_invalid",
              link::ErrorReason::request_shape_invalid);
  error.producer = std::string(frames::kRunnerProducer);
  return GatewayError(std::move(error));
}

/// `request` as the M1 request frame of `command` (P1Request{request}).
std::string EncodeRequest(const std::string &command, CanonicalValue request) {
  static const int kFrame = sj::TableIndex("P1RequestFrame");
  CanonicalValue::Object members;
  members.emplace_back("command", CanonicalValue(command));
  members.emplace_back("request", std::move(request));
  link::Encoder encoder(cat::kP1RequestRequestBytes, cat::kP1RequestRequestOffsets,
                        cat::kP1RequestReservedUpFront);
  encoder.Begin();
  const auto converted = doc::Convert(encoder, kFrame, CanonicalValue(std::move(members)));
  if (!converted.ok())
    throw RequestRefused(converted.refusal);
  link::P1RequestFrameIn frame{};
  frame.built = flatbuffers::Offset<link::P1RequestFrame>(converted.offset.o);
  link::P1RequestIn root{};
  root.message = {link::P1RequestMessage::request, &frame};
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P1RequestIdentifier());
  if (encoder.failed() || bytes.empty())
    throw RequestRefused({encoder.error() == link::EncodeError::kOversized
                              ? doc::DocumentError::kOversized
                              : doc::DocumentError::kShape,
                          "the P1 request frame is refused by its encoder"});
  return frames::Text(bytes);
}

/// Headless's Hello on M1 (P1Request{hello}) and M2 (P2Frame{hello}).
std::string EncodeP1Hello(const std::string_view application_start_id) {
  link::Encoder encoder(cat::kP1RequestRequestBytes, cat::kP1RequestRequestOffsets, false);
  encoder.Begin();
  const link::HelloIn hello{link::Role::headless, application_start_id, cat::kP1RequestSchemaVersion};
  link::P1RequestIn root{};
  root.message = {link::P1RequestMessage::hello, &hello};
  return frames::Text(encoder.Finish(link::Encode(encoder, root), link::P1RequestIdentifier()));
}

std::string EncodeP2Hello(const std::string_view application_start_id) {
  link::Encoder encoder(cat::kP2FrameRequestBytes, cat::kP2FrameRequestOffsets, false);
  encoder.Begin();
  const link::HelloIn hello{link::Role::headless, application_start_id, cat::kP2FrameSchemaVersion};
  link::P2FrameIn root{};
  root.message = {link::P2Message::hello, &hello};
  return frames::Text(encoder.Finish(link::Encode(encoder, root), link::P2FrameIdentifier()));
}

/// The decoded M1 reply: {ok, value} or {ok: false, error}.
struct Reply {
  bool ok{false};
  CanonicalValue member;
};

/// The Manager's two messages of one M1 exchange, decoded (GIL released).
Reply DecodeExchange(const ProgramRunnerLink::Exchange &answer) {
  const link::P1Reply *greeting = detail::VerifiedP1Reply(answer.hello);
  const link::Hello *hello = greeting != nullptr ? greeting->message_as_hello() : nullptr;
  if (hello == nullptr || hello->role() != link::Role::manager)
    throw frames::ResponseInvalid(link::ErrorReason::first_frame_not_hello,
                                  "m1.hello");
  if (hello->schema_version() != cat::kP1ReplySchemaVersion)
    throw frames::Mismatch("M1", cat::kP1ReplySchemaVersion, hello->schema_version());
  const link::P1Reply *root = detail::VerifiedP1Reply(answer.reply);
  if (root == nullptr)
    throw frames::ResponseInvalid(link::ErrorReason::reply_not_p1reply,
                                  "m1.reply");
  if (const link::ErrorFrame *error = root->message_as_error())
    throw frames::FromLinkError(*error->error());
  const link::P1ReplyFrame *frame = root->message_as_reply();
  if (frame == nullptr)
    throw frames::ResponseInvalid(
        link::ErrorReason::reply_neither_reply_nor_error, "m1.reply");
  if (frame->ok()) {
    static const auto &answers = sj::EnumAt(sj::EnumIndex("P1Answer"));
    const auto type = static_cast<std::size_t>(frame->value_type());
    if (frame->value() == nullptr || type == 0U || type >= answers.count)
      throw frames::ResponseInvalid(
          link::ErrorReason::accepted_reply_without_value, "m1.reply.value",
          core::ProblemKind::missing);
    return {true, frames::View(frame->value(), answers.values[type].table)};
  }
  if (frame->error() == nullptr)
    throw frames::ResponseInvalid(
        link::ErrorReason::refused_reply_without_error, "m1.reply.error",
        core::ProblemKind::missing);
  return {false, frames::View(frame->error(), frames::LinkErrorTable())};
}

/// One M2 subscription: the Manager's frames applied to the Manager's own
/// P2 state, read one publication point at a time.
class StatusSubscription {
 public:
  explicit StatusSubscription(std::unique_ptr<ProgramRunnerLink::Subscription> subscription)
      : subscription_(std::move(subscription)) {}

  /// The next publication point {event_class, program_cycle,
  /// schema_version, server_sequence}, or None after `timeout_s`.
  py::object Next(const double timeout_s) {
    std::optional<Frame> frame;
    std::optional<GatewayError> failure;
    {
      const py::gil_scoped_release release;
      try {
        frame = Read(Clock::now() + Milliseconds(timeout_s));
      } catch (const GatewayError &error) {
        failure = error;
      }
    }
    if (failure.has_value())
      python::RaiseGatewayError(*failure);
    if (!frame.has_value())
      return py::none();
    py::dict value;
    value["event_class"] = frame->event_class;
    // The `program_cycle` view: without the Manager's own members.
    py::dict cycle = python::ToPython(*frames::Member(frame->snapshot, "program_cycle"));
    for (const std::string_view member : detail::kManagerOnlyCycleMembers)
      cycle.attr("pop")(py::str(member.data(), member.size()), py::none());
    value["program_cycle"] = std::move(cycle);
    value["schema_version"] = python::ToPython(*frames::Member(frame->snapshot, "schema_version"));
    value["server_sequence"] = std::to_string(frame->sequence);
    return value;
  }

  void Close() noexcept { subscription_->Close(); }

 private:
  struct Frame {
    std::string_view event_class;
    std::uint64_t sequence{0};
    /// The held state's P2Snapshot as today's JSON.
    CanonicalValue snapshot;
  };

  std::optional<Frame> Read(const Clock::time_point deadline) {
    static const int kSnapshot = sj::TableIndex("P2Snapshot");
    for (;;) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
      const auto message = subscription_->Next(std::max(left, std::chrono::milliseconds(0)));
      if (!message.has_value())
        return std::nullopt;
      const link::P2Frame *frame = detail::VerifiedP2Frame(*message);
      if (frame == nullptr)
        throw frames::ResponseInvalid(link::ErrorReason::message_not_p2frame,
                                      "m2.message");
      if (!greeted_) {
        // C22: the version is checked once, at the first frame.
        const link::Hello *hello = frame->message_as_hello();
        if (hello == nullptr || hello->role() != link::Role::manager)
          throw frames::ResponseInvalid(
              link::ErrorReason::first_frame_not_hello, "m2.hello");
        if (hello->schema_version() != cat::kP2FrameSchemaVersion)
          throw frames::Mismatch("M2", cat::kP2FrameSchemaVersion, hello->schema_version());
        status_.Opened(hello->application_start_id()->str());
        greeted_ = true;
        continue;
      }
      if (const link::ErrorFrame *error = frame->message_as_error())
        throw frames::FromLinkError(*error->error());
      if (!status_.Apply(*frame))
        throw frames::ResponseInvalid(
            link::ErrorReason::message_out_of_sequence, "m2.frame",
            core::ProblemKind::stale);
      const link::P2Delta *delta = frame->message_as_delta();
      const std::string snapshot = status_.Snapshot();
      const link::P2Frame *held = detail::VerifiedP2Frame(snapshot);
      return Frame{delta != nullptr ? link::EnumNameP2EventClass(delta->event_class())
                                    : link::EnumNameP2EventClass(link::P2EventClass::critical),
                   status_.sequence(), frames::View(held->message_as_snapshot(), kSnapshot)};
    }
  }

  std::unique_ptr<ProgramRunnerLink::Subscription> subscription_;
  detail::ProgramStatus status_;
  bool greeted_{false};
};

class PyProgramRunnerLink {
 public:
  PyProgramRunnerLink(const std::string &socket_root, const std::string &application_start_id,
                      const double connect_limit_s, const std::string &command_socket,
                      const std::string &status_socket)
      : p1_hello_(EncodeP1Hello(application_start_id)), p2_hello_(EncodeP2Hello(application_start_id)) {
    // The Hello's application start is at most 16 bytes (common.fbs Hello).
    if (p1_hello_.empty() || p2_hello_.empty())
      throw py::value_error("application_start_id is not an application start (16 hex digits)");
    try {
      link_ = std::make_unique<ProgramRunnerLink>(socket_root, Milliseconds(connect_limit_s), command_socket,
                                                  status_socket);
    } catch (const GatewayError &error) {
      python::RaiseGatewayError(error);
    }
  }

  /// One M1 exchange: {ok: true, value} or {ok: false, error}.
  py::dict Call(const std::string &command, const py::handle &request, const std::optional<double> limit_s) const {
    std::optional<CanonicalValue> json;
    std::optional<GatewayError> failure;
    try {
      json = python::ToCanonical(request);
    } catch (const GatewayError &error) {
      failure = RequestRefused({doc::DocumentError::kShape, error.what()});
    }
    Reply reply;
    if (!failure.has_value()) {
      const py::gil_scoped_release release;
      try {
        const std::string bytes = EncodeRequest(command, std::move(*json));
        reply = DecodeExchange(
            link_->Call(p1_hello_, bytes, limit_s.has_value() ? std::optional(Milliseconds(*limit_s)) : std::nullopt));
      } catch (const GatewayError &error) {
        failure = error;
      }
    }
    if (failure.has_value())
      python::RaiseGatewayError(*failure);
    py::dict result;
    result["ok"] = reply.ok;
    result[reply.ok ? "value" : "error"] = python::ToPython(reply.member);
    return result;
  }

  std::unique_ptr<StatusSubscription> SubscribeStatus() const {
    std::unique_ptr<ProgramRunnerLink::Subscription> subscription;
    std::optional<GatewayError> failure;
    {
      const py::gil_scoped_release release;
      try {
        subscription = link_->SubscribeStatus(p2_hello_);
      } catch (const GatewayError &error) {
        failure = error;
      }
    }
    if (failure.has_value())
      python::RaiseGatewayError(*failure);
    return std::make_unique<StatusSubscription>(std::move(subscription));
  }

 private:
  const std::string p1_hello_;
  const std::string p2_hello_;
  std::unique_ptr<ProgramRunnerLink> link_;
};

}  // namespace

void RegisterProgramLinkStandIns(py::module_ &module);

void RegisterProgramLink(py::module_ &module) {
  // The Manager's relay of the engine's two sockets (S1.10, M1 and M2).
  module.attr("MANAGER_RUN_SOCKET") = std::string(kManagerRunSocketName);
  module.attr("MANAGER_RUN_STATUS_SOCKET") = std::string(kManagerRunStatusSocketName);

  py::class_<StatusSubscription>(module, "ProgramStatusSubscription")
      .def("next", &StatusSubscription::Next, "timeout_s"_a)
      .def("close", &StatusSubscription::Close);

  py::class_<PyProgramRunnerLink>(module, "ProgramRunnerLink")
      .def(py::init<const std::string &, const std::string &, double, const std::string &, const std::string &>(),
           "socket_root"_a, "application_start_id"_a, "connect_limit_s"_a = 10.0,
           "command_socket"_a = std::string(kManagerRunSocketName),
           "status_socket"_a = std::string(kManagerRunStatusSocketName))
      .def("call", &PyProgramRunnerLink::Call, "command"_a, "request"_a, "limit_s"_a = py::none())
      .def("subscribe_status", &PyProgramRunnerLink::SubscribeStatus);

  RegisterProgramLinkStandIns(module);
}

}  // namespace manyforge::headless::gateway
