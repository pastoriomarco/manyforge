// Link stand-ins (C13) of the Manager's ends of M1 and M2 for Python tests:
// `ManagerRunStandIn` (manager-run.sock) and `ManagerRunStatusStandIn`
// (manager-run-status.sock). They speak the real frames through the same
// generated codecs as Headless's client (program_link_bindings.cpp), on the
// real binder (ProgramSocket) and framing (packet_framing.hpp):
// - M1: per connection the client's Hello and request (checked: role
//   headless, P1Request's schema version, a request frame without
//   request_id); the test answers with today's JSON {ok: true, value} (the
//   P1Answer value that answers the request's command, link_catalog
//   kReplyRows) or {ok: false, error} (a LinkError), sent after the
//   Manager's Hello, as the Manager does.
// - M2: per subscriber its Hello (checked), then the Manager's Hello and a
//   P2Snapshot written from today's JSON; later P2Delta frames from their
//   JSON view (p2.fbs); close() ends the subscription.
// - The execution host's sockets: the host's view of a command frame
//   (`decode_execution_command`), for a test relay between a client and the
//   real host, and a stand-in host's reply frame from today's JSON
//   (`encode_execution_reply`).
// A stand-in never repairs what it receives: a frame the real Manager would
// refuse raises ValueError in the test. Test-only; it allocates. One Python
// caller at a time; every wait releases the GIL and ends at its limit.

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <manyforge_link_schema/common_encode.generated.hpp>
#include <manyforge_link_schema/document_converter.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p1_reply_encode.generated.hpp>
#include <manyforge_link_schema/p2_encode.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <poll.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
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
namespace ps = private_stream;
using namespace pybind11::literals;

ps::Deadline DeadlineAfter(const double seconds) {
  return ps::FramingClock::now() +
         std::chrono::milliseconds(static_cast<long long>(std::clamp(seconds, 0.0, 86400.0) * 1000.0));
}

/// A frame the real Manager would refuse: the test fails.
[[noreturn]] void Violation(const std::string &what) { throw std::invalid_argument("stand-in: " + what); }

/// One connection of `socket` accepted within `deadline`, or -1.
int AcceptWithin(const ProgramSocket &socket, const ps::Deadline &deadline) {
  for (;;) {
    const int fd = ::accept4(socket.fd(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd >= 0) return fd;
    pollfd ready{socket.fd(), POLLIN, 0};
    if (::poll(&ready, 1, ps::PollTimeout(deadline)) == 0) return -1;
  }
}

std::string ReadWhole(const int fd, const std::size_t limit, const ps::Deadline &deadline) {
  std::string message;
  bool over = false;
  if (ps::ReadMessage(fd, -1, message, limit, over, deadline) != ps::PacketRead::kLast || over)
    Violation("the client's message did not arrive whole");
  return message;
}

void SendWhole(const int fd, const std::string &bytes, const std::size_t maximum) {
  if (ps::SendMessage(fd, -1, bytes, maximum, DeadlineAfter(10.0)) != ps::MessageSent::kSent)
    Violation("a message could not be sent whole");
}

/// The Hello's checks the real Manager keeps (role, schema version).
void CheckHello(const link::Hello *hello, const std::uint32_t version) {
  if (hello == nullptr || hello->role() != link::Role::headless) Violation("the first frame is not Headless's hello");
  if (hello->schema_version() != version) Violation("the hello names another schema version");
}

/// A cold encoder's finished frame, or a violation naming `what`.
template <class In, class Root>
std::string Finish(link::Encoder &encoder, const In &root, const char *identifier, const char *what) {
  const auto bytes = encoder.Finish(link::Encode(encoder, root), identifier);
  if (encoder.failed() || bytes.empty()) Violation(std::string(what) + " does not encode");
  return frames::Text(bytes);
}

/// `json` as table `table` in `encoder`, or a violation (the schema's account).
flatbuffers::Offset<void> Convert(link::Encoder &encoder, const int table, const CanonicalValue &json) {
  const auto converted = doc::Convert(encoder, table, json);
  if (!converted.ok()) Violation("the schema refuses the value: " + converted.refusal.path + ": " +
                              link::EnumNameProblemKind(converted.refusal.problem));
  return converted.offset;
}

CanonicalValue Json(const py::handle &value) {
  try {
    return python::ToCanonical(value);
  } catch (const GatewayError &error) {
    Violation(error.what());
  }
}

class ManagerRunStandIn {
 public:
  ManagerRunStandIn(const std::string &socket_root, const std::string &application_start_id,
                    const std::string &socket_name)
      : start_(application_start_id) {
    try {
      socket_ = std::make_unique<ProgramSocket>(socket_root, socket_name);
    } catch (const GatewayError &error) {
      python::RaiseGatewayError(error);
    }
  }

  /// (token, {command, request}) of the next connection, or None after
  /// `timeout_s`.
  py::object Next(const double timeout_s) {
    static const int kRequestFrame = sj::TableIndex("P1RequestFrame");
    std::optional<CanonicalValue> request;
    int fd = -1;
    {
      const py::gil_scoped_release release;
      const auto deadline = DeadlineAfter(timeout_s);
      fd = AcceptWithin(*socket_, deadline);
      if (fd >= 0) {
        ps::Fd owned(fd);
        const std::string hello = ReadWhole(fd, kMaximumProgramCommandRequestBytes, deadline);
        const link::P1Request *greeting = detail::VerifiedP1Request(hello);
        CheckHello(greeting != nullptr ? greeting->message_as_hello() : nullptr, cat::kP1RequestSchemaVersion);
        const std::string bytes = ReadWhole(fd, kMaximumProgramCommandRequestBytes, deadline);
        const link::P1Request *root = detail::VerifiedP1Request(bytes);
        const link::P1RequestFrame *frame = root != nullptr ? root->message_as_request() : nullptr;
        if (frame == nullptr || frame->request_id() != nullptr) Violation("the second frame is no M1 request");
        request = frames::View(frame, kRequestFrame);
        connections_.emplace(++last_token_, std::move(owned));
      }
    }
    if (!request.has_value()) return py::none();
    py::dict value;
    value["command"] = python::ToPython(*frames::Member(*request, "command"));
    value["request"] = python::ToPython(*frames::Member(*request, "request"));
    commands_[last_token_] = value["command"].cast<std::string>();
    return py::make_tuple(last_token_, value);
  }

  /// Answers connection `token` with the Manager's Hello and `reply`
  /// ({ok: true, value} or {ok: false, error}), then closes it.
  void Reply(const std::uint64_t token, const py::dict &reply) {
    const auto connection = connections_.find(token);
    if (connection == connections_.end()) Violation("no connection has this token");
    const bool ok = reply["ok"].cast<bool>();
    const CanonicalValue member = Json(reply[ok ? "value" : "error"]);
    const std::string command = commands_.at(token);
    const py::gil_scoped_release release;
    link::Encoder encoder(cat::kP1ReplyAnswerBytes, cat::kP1ReplyAnswerOffsets, false);
    encoder.Begin();
    const link::HelloIn hello{link::Role::manager, start_, cat::kP1ReplySchemaVersion};
    link::P1ReplyIn greeting{};
    greeting.message = {link::P1ReplyMessage::hello, &hello};
    const std::string hello_bytes =
        Finish<link::P1ReplyIn, link::P1Reply>(encoder, greeting, link::P1ReplyIdentifier(), "the hello");
    encoder.Begin();
    link::P1ReplyFrameIn frame{};
    frame.ok = ok;
    link::LinkErrorIn error{};
    if (ok) {
      const auto [type, table] = Answer(command, member);
      frame.value = {type, nullptr, Convert(encoder, table, member)};
    } else {
      error.built = flatbuffers::Offset<link::LinkError>(Convert(encoder, frames::LinkErrorTable(), member).o);
      frame.error = &error;
    }
    link::P1ReplyIn root{};
    root.message = {link::P1ReplyMessage::reply, &frame};
    const std::string reply_bytes =
        Finish<link::P1ReplyIn, link::P1Reply>(encoder, root, link::P1ReplyIdentifier(), "the reply");
    SendWhole(connection->second.get(), hello_bytes, kMaximumProgramCommandReplyBytes);
    SendWhole(connection->second.get(), reply_bytes, kMaximumProgramCommandReplyBytes);
    connections_.erase(connection);
  }

  /// Ends every held connection unanswered and removes the socket.
  void Close() {
    const py::gil_scoped_release release;
    connections_.clear();
    socket_.reset();
  }

 private:
  /// The P1Answer value of `command` (kReplyRows) whose table takes `value`.
  static std::pair<link::P1Answer, int> Answer(const std::string &command, const CanonicalValue &value) {
    static const auto &answers = sj::EnumAt(sj::EnumIndex("P1Answer"));
    for (const auto &row : cat::kReplyRows) {
      if (row.request_union != "P1Command" || row.request != command) continue;
      std::string_view names = row.replies;
      while (!names.empty()) {
        const auto end = std::min(names.find(' '), names.size());
        const std::string_view name = names.substr(0U, end);
        names.remove_prefix(std::min(end + 1U, names.size()));
        for (std::size_t i = 1; i < answers.count; ++i) {
          if (name != answers.values[i].name) continue;
          link::Encoder trial(cat::kP1ReplyAnswerBytes, cat::kP1ReplyAnswerOffsets, false);
          trial.Begin();
          if (doc::Convert(trial, answers.values[i].table, value).ok() || names.empty())
            return {static_cast<link::P1Answer>(answers.values[i].value), answers.values[i].table};
        }
      }
    }
    Violation("P1 has no answer to " + command);
  }

  std::string start_;
  std::unique_ptr<ProgramSocket> socket_;
  std::map<std::uint64_t, ps::Fd> connections_;
  std::map<std::uint64_t, std::string> commands_;
  std::uint64_t last_token_{0};
};

class ManagerRunStatusStandIn {
 public:
  ManagerRunStatusStandIn(const std::string &socket_root, const std::string &application_start_id,
                          const std::string &socket_name)
      : start_(application_start_id) {
    try {
      socket_ = std::make_unique<ProgramSocket>(socket_root, socket_name);
    } catch (const GatewayError &error) {
      python::RaiseGatewayError(error);
    }
  }

  /// Takes the next subscriber within `timeout_s` (its Hello checked) and
  /// sends it the Manager's Hello and `snapshot` (P2Snapshot's JSON view).
  /// False when none connected.
  bool Accept(const py::handle &snapshot, const double timeout_s) {
    static const int kSnapshot = sj::TableIndex("P2Snapshot");
    const CanonicalValue json = Json(snapshot);
    const py::gil_scoped_release release;
    const auto deadline = DeadlineAfter(timeout_s);
    const int fd = AcceptWithin(*socket_, deadline);
    if (fd < 0) return false;
    subscriber_ = std::make_unique<ps::Fd>(fd);
    const std::string hello = ReadWhole(fd, kMaximumProgramStatusMessageBytes, deadline);
    const link::P2Frame *greeting = detail::VerifiedP2Frame(hello);
    CheckHello(greeting != nullptr ? greeting->message_as_hello() : nullptr, cat::kP2FrameSchemaVersion);
    link::Encoder encoder(cat::kP2FrameAnswerBytes, cat::kP2FrameAnswerOffsets, false);
    encoder.Begin();
    const link::HelloIn own{link::Role::manager, start_, cat::kP2FrameSchemaVersion};
    link::P2FrameIn frame{};
    frame.message = {link::P2Message::hello, &own};
    Send(Finish<link::P2FrameIn, link::P2Frame>(encoder, frame, link::P2FrameIdentifier(), "the hello"));
    encoder.Begin();
    frame.message = {link::P2Message::snapshot, nullptr, Convert(encoder, kSnapshot, json)};
    Send(Finish<link::P2FrameIn, link::P2Frame>(encoder, frame, link::P2FrameIdentifier(), "the snapshot"));
    return true;
  }

  /// Sends the subscriber one delta (P2Delta's JSON view).
  void Delta(const py::handle &delta) {
    static const int kDelta = sj::TableIndex("P2Delta");
    const CanonicalValue json = Json(delta);
    const py::gil_scoped_release release;
    link::Encoder encoder(cat::kP2FrameAnswerBytes, cat::kP2FrameAnswerOffsets, false);
    encoder.Begin();
    link::P2FrameIn frame{};
    frame.message = {link::P2Message::delta, nullptr, Convert(encoder, kDelta, json)};
    Send(Finish<link::P2FrameIn, link::P2Frame>(encoder, frame, link::P2FrameIdentifier(), "the delta"));
  }

  /// Ends the subscription and removes the socket.
  void Close() {
    const py::gil_scoped_release release;
    subscriber_.reset();
    socket_.reset();
  }

 private:
  void Send(const std::string &bytes) {
    if (subscriber_ == nullptr) Violation("no subscriber is held");
    SendWhole(subscriber_->get(), bytes, kMaximumProgramStatusMessageBytes);
  }

  std::string start_;
  std::unique_ptr<ProgramSocket> socket_;
  std::unique_ptr<ps::Fd> subscriber_;
};

/// The host's view of one execution command frame (ExecutionCommand, MFXC;
/// OD-470 (b), (s)) as today's JSON form, for a test that stands between a
/// client and the host: verified as the host verifies it, then written by
/// the schema's generated writer; a frame the host would refuse is a
/// violation.
py::object DecodeExecutionCommand(const py::bytes &frame) {
  const std::string_view bytes(frame);
  const auto *data = reinterpret_cast<const std::uint8_t *>(bytes.data());
  flatbuffers::Verifier::Options options;
  options.max_depth = cat::kExecutionCommandVerifierMaxDepth;
  options.max_tables = cat::kExecutionCommandVerifierMaxTables;
  flatbuffers::Verifier verifier(data, bytes.size(), options);
  if (!link::VerifyExecutionCommandBuffer(verifier)) Violation("the execution command does not verify");
  const auto *command = link::GetExecutionCommand(data);
  if (command->schema_version() != cat::kExecutionCommandSchemaVersion)
    Violation("the execution command names another schema version");
  static const int table = sj::TableIndex("ExecutionCommand");
  CanonicalValue::Object members{{"api_version", CanonicalValue(std::string(kExecutionCommandApiVersion))}};
  const auto view = sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(command), table);
  for (const auto &member : view.as_object())
    if (member.first != "schema_version") members.push_back(member);
  return python::ToPython(CanonicalValue(std::move(members)));
}

/// A stand-in host's reply frame (ExecutionReply, MFXR) from today's JSON
/// form, written by the schema's generated reader with the link's schema
/// version; a value the schema refuses is a violation.
py::bytes EncodeExecutionReply(const py::handle &reply) {
  auto members = Json(reply);
  if (!members.is_object()) Violation("the execution reply is not an object");
  auto object = members.as_object();
  object.emplace_back("schema_version", CanonicalValue(static_cast<double>(cat::kExecutionReplySchemaVersion)));
  static const int table = sj::TableIndex("ExecutionReply");
  flatbuffers::FlatBufferBuilder builder;
  try {
    builder.Finish(sj::FromCanonicalValue(builder, table, CanonicalValue(std::move(object))),
                   link::ExecutionReplyIdentifier());
  } catch (const sj::SchemaJsonError &error) {
    Violation(std::string("the schema refuses the execution reply: ") + error.what());
  }
  return py::bytes(reinterpret_cast<const char *>(builder.GetBufferPointer()), builder.GetSize());
}

}  // namespace

void RegisterProgramLinkStandIns(py::module_ &module) {
  module.def("decode_execution_command", &DecodeExecutionCommand, "frame"_a);
  module.def("encode_execution_reply", &EncodeExecutionReply, "reply"_a);

  py::class_<ManagerRunStandIn>(module, "ManagerRunStandIn")
      .def(py::init<const std::string &, const std::string &, const std::string &>(), "socket_root"_a,
           "application_start_id"_a, "socket_name"_a = std::string(kManagerRunSocketName))
      .def("next", &ManagerRunStandIn::Next, "timeout_s"_a)
      .def("reply", &ManagerRunStandIn::Reply, "token"_a, "reply"_a)
      .def("close", &ManagerRunStandIn::Close);

  py::class_<ManagerRunStatusStandIn>(module, "ManagerRunStatusStandIn")
      .def(py::init<const std::string &, const std::string &, const std::string &>(), "socket_root"_a,
           "application_start_id"_a, "socket_name"_a = std::string(kManagerRunStatusSocketName))
      .def("accept", &ManagerRunStatusStandIn::Accept, "snapshot"_a, "timeout_s"_a = 10.0)
      .def("delta", &ManagerRunStatusStandIn::Delta, "delta"_a)
      .def("close", &ManagerRunStatusStandIn::Close);
}

}  // namespace manyforge::headless::gateway
