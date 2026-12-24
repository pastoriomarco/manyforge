// The model receiver's answers on L3 through its real adapter: the pybind
// `manyforge_headless_py.ModelReceiverLink` (python/engine_link_bindings.cpp),
// driven through an embedded interpreter as the Python receiver drives it,
// against the engine's end on `model-receiver.sock` (engine_link_test_peer.hpp,
// the raw engine connection of test_engine_link.cpp) and, for the receiver's
// own History record, a stand-in History on `manager-history.sock` answering
// `append` as the Manager's HistoryServer does.
//
// - OD-500 (65) (BR-Py-1; C11, C24): an answer the L3 schema rejects settles
//   the request once, as the typed refusal `model_receiver_response_invalid`
//   (`model_receiver_response_oversized` over the frame bound), producer
//   `model_receiver`.
// - OD-547 (1) (OD-491): a refusal is kept whole in the receiver's one
//   `engine_request_refused` History record, appended before the refusal is
//   sent, under the receiver's reference (top-level `error_reference`); the
//   carried copy names it (`reference`).

#include <gtest/gtest.h>
#include <pybind11/embed.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include <flatbuffers/flatbuffers.h>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/l3_link_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/history_record.hpp>

#include "engine_link_test_peer.hpp"
#include "manyforge_headless/history_link.hpp"

namespace {

namespace core = manyforge::core;
namespace el = manyforge::engine_link;
namespace link = manyforge::link;
namespace catalog = manyforge::link::catalog;
namespace ps = manyforge::private_stream;
namespace py = pybind11;
using manyforge::content_identity::CanonicalValue;
using namespace engine_link_peer;

constexpr std::string_view kQueryModel = "assistant.query_model";

// --- the engine's end of L3 ---------------------------------------------------

std::string L3Hello() {
  const link::HelloIn hello{link::Role::program_runner, kStart, el::SchemaVersion(el::Link::kL3), kOwnerRoutes};
  return Encoded<link::L3FrameIn>(catalog::kL3FrameRequestBytes, catalog::kL3FrameRequestOffsets, "MFL3",
                                  link::L3Message::hello, &hello);
}

/// An `assistant.query_model` request (its members are not what is tested).
std::string QueryModel(const std::uint64_t request_id) {
  const link::ModelQueryContextIn context{};
  link::ModelAssistantQueryModelCommandIn command{};
  command.context = &context;
  const link::L3ElementIn element{};
  link::L3RequestFrameIn frame{};
  frame.request_id = request_id;
  frame.program_run_id = 7U;
  frame.element = &element;
  frame.body = link::UnionIn<link::L3Request>{link::L3Request::model_assistant_query_model, &command};
  return Encoded<link::L3FrameIn>(catalog::kL3FrameRequestBytes, catalog::kL3FrameRequestOffsets, "MFL3",
                                  link::L3Message::request, &frame);
}

/// An engine end that sent its hello and read the receiver's.
int LinkedEngine(const int fd) {
  SendRaw(fd, L3Hello());
  const auto hello = ReadRaw(fd, el::kMaximumModelReceiverFrameBytes);
  EXPECT_TRUE(hello.has_value() && el::Verify(el::Link::kL3, *hello));
  if (hello.has_value()) {
    const auto *answer = el::HelloOf(el::Link::kL3, *hello);
    EXPECT_NE(answer, nullptr);
    if (answer != nullptr) {
      EXPECT_EQ(el::CheckHello(el::Link::kL3, *answer, link::Role::model_receiver, kStart),
                el::HelloCheck::kAccepted);
    }
  }
  return fd;
}

/// The next message on the engine's end, a verified L3 result (it owns the
/// bytes the returned table points into).
struct Result {
  std::string bytes;
  const link::L3ResultFrame *frame{nullptr};
};
Result NextResult(const int fd) {
  Result result;
  const auto message = ReadRaw(fd, el::kMaximumModelReceiverFrameBytes);
  if (!message.has_value() || !el::Verify(el::Link::kL3, *message)) {
    ADD_FAILURE() << "no verified L3 frame";
    return result;
  }
  result.bytes = *message;
  result.frame = flatbuffers::GetRoot<link::L3Frame>(result.bytes.data())->message_as_result();
  EXPECT_NE(result.frame, nullptr) << "not a result";
  return result;
}

// --- the receiver's side: the pybind adapter ---------------------------------

class ModelReceiverAnswers : public EngineLinkTest {
 protected:
  void SetUp() override {
    EngineLinkTest::SetUp();
    receiver_ = py::module_::import("manyforge_headless_py").attr("ModelReceiverLink")(root_.string(), kStart);
    engine_ = LinkedEngine(Connect(el::kModelReceiverSocketName));
  }
  void TearDown() override {
    receiver_.attr("close")();
    receiver_ = py::none();
    ::close(engine_);
    EngineLinkTest::TearDown();
  }

  /// The engine sends request `request_id`; the receiver takes it.
  void Request(const std::uint64_t request_id) {
    SendRaw(engine_, QueryModel(request_id));
    const py::object request = receiver_.attr("next_request")(5.0);
    ASSERT_FALSE(request.is_none());
    EXPECT_EQ(request["request_id"].cast<std::uint64_t>(), request_id);
    EXPECT_EQ(request["command"].cast<std::string>(), kQueryModel);
  }

  py::object receiver_;
  int engine_{-1};
};

/// The carried error of `result`, expected to answer `request_id` with no value.
const link::LinkError &RefusalOf(const Result &result, const std::uint64_t request_id) {
  EXPECT_EQ(result.frame->request_id(), request_id);
  EXPECT_EQ(result.frame->value_type(), link::L3Result::NONE);
  EXPECT_NE(result.frame->error(), nullptr);
  return *result.frame->error();
}

// OD-500 (65): each rejected answer is one typed refusal of its request; the
// next request's answer is the next frame (nothing else was sent for it).
TEST_F(ModelReceiverAnswers, AnAnswerTheSchemaRejectsSettlesItsRequestOnceAsTheReceiversRefusal) {
  Request(1U);
  py::dict unknown;
  unknown["no_such_member"] = 1;
  EXPECT_TRUE(receiver_.attr("send_result")(1U, kQueryModel, unknown).cast<bool>());
  {
    const auto result = NextResult(engine_);
    ASSERT_NE(result.frame, nullptr);
    const auto &error = RefusalOf(result, 1U);
    EXPECT_EQ(error.code()->str(), "model_receiver_response_invalid");
    EXPECT_EQ(error.producer()->str(), "model_receiver");
    EXPECT_EQ(error.reason(), link::ErrorReason::value_not_canonical);
  }

  // Over the L3 answer bound (l3_link.fbs answer_bytes): `output` is a
  // `Value`, which has no text capacity, so only the frame bound refuses it.
  Request(2U);
  py::dict large;
  large["output"] = std::string(catalog::kL3FrameAnswerBytes + 1U, 'm');
  EXPECT_TRUE(receiver_.attr("send_result")(2U, kQueryModel, large).cast<bool>());
  {
    const auto result = NextResult(engine_);
    ASSERT_NE(result.frame, nullptr);
    const auto &error = RefusalOf(result, 2U);
    EXPECT_EQ(error.code()->str(), "model_receiver_response_oversized");
    EXPECT_EQ(error.producer()->str(), "model_receiver");
    EXPECT_EQ(error.reason(), link::ErrorReason::member_over_capacity);
  }

  // The link still answers: a valid answer is the next frame.
  Request(3U);
  py::dict valid;
  valid["output"] = "answered";
  EXPECT_TRUE(receiver_.attr("send_result")(3U, kQueryModel, valid).cast<bool>());
  const auto result = NextResult(engine_);
  ASSERT_NE(result.frame, nullptr);
  EXPECT_EQ(result.frame->request_id(), 3U);
  EXPECT_EQ(result.frame->error(), nullptr);
  ASSERT_EQ(result.frame->value_type(), link::L3Result::model_assistant_query_model);
  EXPECT_EQ(result.frame->value_as_model_assistant_query_model()->output()->text()->str(), "answered");
}

/// A stand-in History listening on `manager-history.sock` in `root`.
class HistoryStandIn {
 public:
  explicit HistoryStandIn(const std::filesystem::path &root)
      : fd_(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)) {
    const auto path = (root / std::string(ps::history::kManagerHistorySocketName)).string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1U);
    EXPECT_EQ(::bind(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    EXPECT_EQ(::listen(fd_, 4), 0);
  }
  ~HistoryStandIn() { ::close(fd_); }
  HistoryStandIn(const HistoryStandIn &) = delete;
  HistoryStandIn &operator=(const HistoryStandIn &) = delete;

  /// On its own thread (the receiver waits for the reply): accepts one
  /// connection, reads one `append` and answers it stored; the request, or
  /// nullopt when none came within the bound.
  std::future<std::optional<CanonicalValue>> ServeOneAppend() {
    return std::async(std::launch::async, [this]() -> std::optional<CanonicalValue> {
      pollfd ready{fd_, POLLIN, 0};
      if (::poll(&ready, 1, 5000) != 1)
        return std::nullopt;
      const int client = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (client < 0)
        return std::nullopt;
      std::string bytes;
      bool over = false;
      std::optional<CanonicalValue> request;
      if (ps::ReadMessage(client, -1, bytes, manyforge::headless::kMaximumHistoryMessageBytes, over,
                          ps::FramingClock::now() + kBound) == ps::PacketRead::kLast) {
        request = manyforge::content_identity::parse_canonical_json(bytes);
        const CanonicalValue reply(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(manyforge::headless::kHistoryCommandResponseApiVersion))},
            {"ok", CanonicalValue(true)},
            {"value", CanonicalValue(CanonicalValue::Object{{"status", CanonicalValue(std::string("stored"))}})}});
        static_cast<void>(ps::SendMessage(client, -1, manyforge::content_identity::canonical_json(reply),
                                          manyforge::headless::kMaximumHistoryMessageBytes,
                                          ps::FramingClock::now() + kBound));
      }
      ::close(client);
      return request;
    });
  }

  /// Whether a connection is waiting (none expected).
  [[nodiscard]] bool Pending() const {
    pollfd ready{fd_, POLLIN, 0};
    return ::poll(&ready, 1, 0) == 1;
  }

 private:
  int fd_;
};

// OD-547 (1): a refusal writes one record over manager-history.sock, whole
// text inline, before the refusal is sent; the carried copy names it by its
// reference, the record's top-level `error_reference`.
TEST_F(ModelReceiverAnswers, ARefusalIsKeptInTheReceiversOneHistoryRecordAndNamedByItsReference) {
  HistoryStandIn history(root_);
  std::string message;
  for (int i = 0; i < 1500; ++i)
    message += "\xC3\xA9";  // 3000 B, over the 1 KiB message capacity
  auto appended = history.ServeOneAppend();
  Request(4U);
  py::dict details;
  py::dict external_text;
  external_text["text"] = message;
  EXPECT_TRUE(receiver_.attr("send_refusal")(4U, kQueryModel, "model_request_failed", py::none(), details,
                                             external_text)
                  .cast<bool>());
  const auto request = appended.get();
  ASSERT_TRUE(request.has_value()) << "no History append";
  EXPECT_EQ(request->find_object_member("command")->as_string(), "append");
  EXPECT_EQ(request->find_object_member("api_version")->as_string(), ps::history::kHistoryCommandApiVersion);
  const auto &event = *request->find_object_member("event");
  const auto event_id = event.find_object_member("event_id")->as_string();
  EXPECT_EQ(event.find_object_member("component")->as_string(), "manyforge.model_receiver");
  EXPECT_EQ(event.find_object_member("event_type")->as_string(), "engine_request_refused");
  EXPECT_EQ(event.find_object_member("severity")->as_string(), "ERROR");
  const auto &payload = *event.find_object_member("payload");
  EXPECT_EQ(payload.find_object_member("code")->as_string(), "model_request_failed");
  EXPECT_EQ(payload.find_object_member("command")->as_string(), kQueryModel);
  EXPECT_EQ(payload.find_object_member("request_id")->as_number(), 4.0);
  // The record keeps the typed error with its outside text whole, not cut.
  const auto &recorded = *payload.find_object_member("error");
  EXPECT_EQ(recorded.find_object_member("producer")->as_string(), "model_receiver");
  const auto &recorded_text = *recorded.find_object_member("external_text");
  EXPECT_EQ(recorded_text.find_object_member("text")->as_string(), message);  // Whole.
  EXPECT_FALSE(recorded_text.find_object_member("cut")->as_bool());
  // The id is History's own rule over the record as sent.
  EXPECT_EQ(ps::history::HistoryEventId(event.find_object_member("component")->as_string(),
                                        event.find_object_member("event_type")->as_string(),
                                        event.find_object_member("severity")->as_string(),
                                        std::stoll(event.find_object_member("occurred_at_ns")->as_string()),
                                        std::stoll(event.find_object_member("occurred_at_utc_ns")->as_string()),
                                        manyforge::content_identity::canonical_json(payload)),
            event_id);
  {
    const auto result = NextResult(engine_);
    ASSERT_NE(result.frame, nullptr);
    const auto &error = RefusalOf(result, 4U);
    EXPECT_EQ(error.code()->str(), "model_request_failed");
    EXPECT_EQ(error.producer()->str(), "model_receiver");
    ASSERT_NE(error.external_text(), nullptr);
    EXPECT_LE(error.external_text()->text()->size(), static_cast<std::size_t>(link::TextCapacity::message));
    EXPECT_EQ(error.external_text()->text()->str(),
              message.substr(0U, error.external_text()->text()->size()));
    EXPECT_TRUE(error.external_text()->cut());
    ASSERT_NE(error.reference(), nullptr);
    core::ErrorReference reference;
    reference.writer_epoch = error.reference()->writer_epoch();
    reference.sequence = error.reference()->sequence();
    ASSERT_NE(payload.find_object_member("error_reference"), nullptr);
    EXPECT_EQ(payload.find_object_member("error_reference")->as_string(),
              core::ErrorReferenceText(reference));
  }
  EXPECT_FALSE(history.Pending());  // One record.
}

// OD-560 (2), C18: a refusal's typed cause (code, outside text) is recorded
// whole with the error and carried: the cause names its code and text, no
// details. Every refusal is numbered by the receiver's one reference source.
TEST_F(ModelReceiverAnswers, ARefusalCarriesItsTypedCauseAndTheReceiversNextReference) {
  HistoryStandIn history(root_);
  auto appended = history.ServeOneAppend();
  Request(8U);
  py::dict cause;
  cause["code"] = "assistant_task_invalid";
  cause["producer"] = "model_receiver";
  py::dict cause_text;
  cause_text["text"] = "scene read unsupported";
  cause_text["cut"] = false;
  cause["external_text"] = cause_text;
  ASSERT_TRUE(receiver_.attr("send_refusal")(8U, kQueryModel, "selection_scene_unavailable", py::none(),
                                             py::dict(), py::none(), cause)
                  .cast<bool>());
  const auto request = appended.get();
  ASSERT_TRUE(request.has_value()) << "no History append";
  const auto *event = request->find_object_member("event");
  ASSERT_NE(event, nullptr);
  const auto *payload = event->find_object_member("payload");
  ASSERT_NE(payload, nullptr);
  const auto *recorded = payload->find_object_member("error");
  ASSERT_NE(recorded, nullptr);
  const auto *recorded_cause = recorded->find_object_member("cause");
  ASSERT_NE(recorded_cause, nullptr) << manyforge::content_identity::canonical_json(*recorded);
  EXPECT_EQ(*recorded_cause, CanonicalValue(CanonicalValue::Object{
      {"code", CanonicalValue("assistant_task_invalid")},
      {"producer", CanonicalValue("model_receiver")},
      {"external_text", CanonicalValue(CanonicalValue::Object{
          {"text", CanonicalValue("scene read unsupported")}, {"cut", CanonicalValue(false)}})}}));
  const auto result = NextResult(engine_);
  ASSERT_NE(result.frame, nullptr);
  ASSERT_NE(result.frame->error(), nullptr);
  const auto &error = RefusalOf(result, 8U);
  EXPECT_EQ(error.code()->str(), "selection_scene_unavailable");
  ASSERT_NE(error.cause(), nullptr);
  EXPECT_EQ(error.cause()->code()->str(), "assistant_task_invalid");
  EXPECT_EQ(error.cause()->producer()->str(), "model_receiver");
  ASSERT_NE(error.cause()->external_text(), nullptr);
  EXPECT_EQ(error.cause()->external_text()->text()->str(), "scene read unsupported");
  EXPECT_FALSE(error.cause()->external_text()->cut());
  ASSERT_NE(error.reference(), nullptr);
  EXPECT_NE(error.reference()->writer_epoch(), 0U);
  core::ErrorReference reference;
  reference.writer_epoch = error.reference()->writer_epoch();
  reference.sequence = error.reference()->sequence();
  const auto *recorded_reference = payload->find_object_member("error_reference");
  ASSERT_NE(recorded_reference, nullptr);
  EXPECT_EQ(recorded_reference->as_string(), core::ErrorReferenceText(reference));
}

// A reason the Python edge gives is read while the GIL is held (it was cast
// with the GIL released: a crash); a reason that is no text is a refusal
// shape the receiver cannot carry, answered as its own refusal.
TEST_F(ModelReceiverAnswers, ARefusalReasonIsReadWithTheInterpreterHeld) {
  Request(6U);
  EXPECT_TRUE(receiver_.attr("send_refusal")(6U, kQueryModel, "model_request_failed", "upstream",
                                             py::dict())
                  .cast<bool>());
  {
    const auto result = NextResult(engine_);
    ASSERT_NE(result.frame, nullptr);
    const auto &error = RefusalOf(result, 6U);
    EXPECT_EQ(error.code()->str(), "model_receiver_response_invalid");
    EXPECT_EQ(error.reason(), link::ErrorReason::refusal_shape_invalid);
  }
  Request(7U);
  EXPECT_TRUE(receiver_.attr("send_refusal")(7U, kQueryModel, "model_request_failed", 3, py::dict())
                  .cast<bool>());
  const auto result = NextResult(engine_);
  ASSERT_NE(result.frame, nullptr);
  const auto &error = RefusalOf(result, 7U);
  EXPECT_EQ(error.code()->str(), "model_receiver_response_invalid");
  EXPECT_EQ(error.reason(), link::ErrorReason::refusal_shape_invalid);
}

// C18, OD-566 (2): a peer's refusal is passed as the refusal's typed cause:
// its code, producer and reason kept, its details dropped (one level).
TEST_F(ModelReceiverAnswers, APeersRefusalIsTheRefusalsTypedCause) {
  Request(8U);
  py::dict cause;
  cause["code"] = "historian_owner_unavailable";
  cause["producer"] = "historian";
  cause["details"] = py::dict();
  EXPECT_TRUE(receiver_.attr("send_refusal")(8U, kQueryModel, "model_audit_commit_failed", py::none(),
                                             py::dict(), py::none(), cause)
                  .cast<bool>());
  const auto result = NextResult(engine_);
  ASSERT_NE(result.frame, nullptr);
  const auto &error = RefusalOf(result, 8U);
  EXPECT_EQ(error.code()->str(), "model_audit_commit_failed");
  EXPECT_EQ(error.external_text(), nullptr);
  ASSERT_NE(error.cause(), nullptr);
  EXPECT_EQ(error.cause()->code()->str(), "historian_owner_unavailable");
  EXPECT_EQ(error.cause()->producer()->str(), "historian");
}

}  // namespace

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  const py::scoped_interpreter interpreter;
  py::module_::import("sys").attr("path").attr("insert")(0, MANYFORGE_HEADLESS_PY_DIR);
  return RUN_ALL_TESTS();
}
