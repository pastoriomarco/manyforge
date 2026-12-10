// The engine links' typed refusals and error frames (decision 8: LinkError
// details closed by code): each verifies as its link's root, and its
// canonical JSON (the schema's production writer) is byte for byte today's
// JSON of the same error (0.4.1 engine_link.cpp ErrorValue: {code, details,
// message, producer}, RFC 8785).

#include "manyforge_private_stream/engine_link.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace {

namespace el = manyforge::engine_link;
namespace link = manyforge::link;
using manyforge::link::schema_json::CanonicalJsonOf;

/// The canonical JSON of the error a refusal frame of `which` carries.
std::string RefusalJson(const el::Link which, const el::LinkErrorIn &error) {
  const auto frame = el::EncodeRefusal(which, 7U, error);
  EXPECT_TRUE(frame.has_value());
  if (!frame.has_value()) return {};
  EXPECT_TRUE(el::Verify(which, *frame));
  const link::LinkError *read = nullptr;
  switch (which) {
    case el::Link::kL1:
      read = link::GetL1Frame(frame->data())->message_as_result()->error();
      break;
    case el::Link::kL2:
      read = link::GetL2Frame(frame->data())->message_as_result()->error();
      break;
    case el::Link::kL3:
      read = link::GetL3Frame(frame->data())->message_as_result()->error();
      break;
  }
  EXPECT_NE(read, nullptr);
  return read != nullptr ? CanonicalJsonOf(read, "LinkError") : std::string();
}

TEST(EngineLinkErrors, AFallbackErrorWithoutMembersIsTodaysEmptyDetails) {
  const el::PlainError defect("execution_command_invalid", "an engine frame does not verify", "kernel");
  EXPECT_EQ(RefusalJson(el::Link::kL1, defect.in()),
            R"({"code":"execution_command_invalid","details":{},)"
            R"("message":"an engine frame does not verify","producer":"kernel"})");
}

TEST(EngineLinkErrors, AFallbackErrorCarriesItsTextMembers) {
  // execution_host_engine_routing.cpp (0.4.1): {command, element}.
  const std::array<link::ExecutionErrorDetailEntryIn, 2> members{link::ExecutionErrorDetailEntryIn{"command", "submit"},
                                                                 link::ExecutionErrorDetailEntryIn{"element", "robot"}};
  const el::PlainError invalid("execution_command_invalid", "the engine-link request's element misses a member",
                               "kernel", link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()});
  EXPECT_EQ(RefusalJson(el::Link::kL1, invalid.in()),
            R"({"code":"execution_command_invalid","details":{"command":"submit","element":"robot"},)"
            R"("message":"the engine-link request's element misses a member","producer":"kernel"})");
}

TEST(EngineLinkErrors, ACodesOwnShapeIsTodaysDetails) {
  link::HistErrorDetailsEngineLinkCapacityExceededIn capacity;
  capacity.bound = 0;
  capacity.element = link::HistErrorDetailsEngineLinkCapacityExceededElement::robot;
  el::LinkErrorIn error;
  error.code = "engine_link_capacity_exceeded";
  error.message = "the run has no open capacities on this host";
  error.details = {link::HistErrorDetails::engine_link_capacity_exceeded, &capacity};
  error.producer = "kernel";
  EXPECT_EQ(RefusalJson(el::Link::kL1, error),
            R"({"code":"engine_link_capacity_exceeded","details":{"bound":0,"element":"robot"},)"
            R"("message":"the run has no open capacities on this host","producer":"kernel"})");

  link::HistErrorDetailsIoDeviceStalledIn stalled;
  stalled.component_id = "io_main";
  stalled.outstanding = 2;
  error.code = "io_device_stalled";
  error.message = "the I/O device has two writes of this node outstanding; it counts as stalled";
  error.details = {link::HistErrorDetails::io_device_stalled, &stalled};
  EXPECT_EQ(RefusalJson(el::Link::kL1, error),
            R"({"code":"io_device_stalled","details":{"component_id":"io_main","outstanding":2},)"
            R"("message":"the I/O device has two writes of this node outstanding; it counts as stalled",)"
            R"("producer":"kernel"})");
}

TEST(EngineLinkErrors, TheSameErrorOnEveryLink) {
  const el::PlainError defect("model_receiver_request_invalid", "a second hello", "model_receiver");
  const std::string expected = R"({"code":"model_receiver_request_invalid","details":{},)"
                               R"("message":"a second hello","producer":"model_receiver"})";
  EXPECT_EQ(RefusalJson(el::Link::kL2, defect.in()), expected);
  EXPECT_EQ(RefusalJson(el::Link::kL3, defect.in()), expected);
}

TEST(EngineLinkErrors, AnErrorFrameVerifiesAndReadsBack) {
  const el::PlainError defect("manager_command_response_invalid", "a frame the engine never sends",
                              "program_runner");
  const auto frame = el::EncodeErrorFrame(el::Link::kL2, defect.in());
  ASSERT_TRUE(frame.has_value());
  ASSERT_TRUE(el::Verify(el::Link::kL2, *frame));
  const auto *error = el::ErrorOf(el::Link::kL2, *frame);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(CanonicalJsonOf(error, "LinkError"),
            R"({"code":"manager_command_response_invalid","details":{},)"
            R"("message":"a frame the engine never sends","producer":"program_runner"})");
}

// OD-499 (50): a typed refusal at its schema maxima (code and producer at
// kIdentityBytes, message at kMessageBytes, 64 details members each at its
// key and value capacity) encodes on every link, within the bound derived
// from the generated maxima; one byte over a member capacity is the
// producer-defect path (nullopt: SendRefusal answers `frame_too_large`).
TEST(EngineLinkErrors, ARefusalAtItsSchemaMaximaFitsEveryLink) {
  namespace cat = link::catalog;
  const std::string code(cat::kIdentityBytes, 'c');
  const std::string producer(cat::kIdentityBytes, 'p');
  const std::string message(cat::kMessageBytes, 'm');
  std::vector<std::string> keys;
  for (int i = 0; i < 64; ++i) {
    std::string key(cat::kIdentityBytes, 'k');
    key.replace(0U, 2U, std::to_string(10 + i));  // Distinct keys.
    keys.push_back(std::move(key));
  }
  const std::string value(cat::kTextBytes, 'v');
  std::vector<link::ExecutionErrorDetailEntryIn> members;
  for (const auto &key : keys) members.push_back(link::ExecutionErrorDetailEntryIn{key, value});
  const el::PlainError largest(code, message, producer,
                               link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()});
  for (const auto which : {el::Link::kL1, el::Link::kL2, el::Link::kL3}) {
    const auto refusal = el::EncodeRefusal(which, 7U, largest.in());
    ASSERT_TRUE(refusal.has_value());
    EXPECT_TRUE(el::Verify(which, *refusal));
    EXPECT_LE(refusal->size(), el::TypedErrorMaxWireBytes(which, {}));
    const auto error_frame = el::EncodeErrorFrame(which, largest.in());
    ASSERT_TRUE(error_frame.has_value());
    EXPECT_LE(error_frame->size(), el::TypedErrorMaxWireBytes(which, {}));
    EXPECT_LE(el::TypedErrorMaxWireBytes(which, {}), el::AnswerBytes(which));
  }
  // The message is cut at entry by its producer (OD-498 (e)); one byte more
  // is that producer's defect.
  const std::string too_long(cat::kMessageBytes + 1U, 'm');
  const el::PlainError defect(code, too_long, producer);
  EXPECT_FALSE(el::EncodeRefusal(el::Link::kL2, 7U, defect.in()).has_value());
  const std::string long_value(cat::kTextBytes + 1U, 'v');
  const std::array<link::ExecutionErrorDetailEntryIn, 1> long_member{
      link::ExecutionErrorDetailEntryIn{"key", long_value}};
  const el::PlainError member_defect("c", "m", "p",
                                     link::Seq<link::ExecutionErrorDetailEntryIn>{long_member.data(), 1U});
  EXPECT_FALSE(el::EncodeRefusal(el::Link::kL2, 7U, member_defect.in()).has_value());
}

// OD-506 (83) L1, C16: the run-open check of the configuration-dependent part
// of the typed-error bound. No run capacities fit every link; capacities
// whose typed error passes a link's answer bound name that link.
TEST(EngineLinkErrors, RunCapacitiesWhoseTypedErrorPassesAnAnswerBoundNameTheLink) {
  namespace cat = link::catalog;
  static_assert(!el::TypedErrorOverAnswerBound({}).has_value());
  // The configuration-dependent arms of catalog::LinkErrorMaxWireBytes:
  // components, io_signals, stored_keys.
  cat::RuntimeCapacities small{};
  small.components = 4U;
  small.io_signals = 8U;
  small.stored_keys = 16U;
  EXPECT_FALSE(el::TypedErrorOverAnswerBound(small).has_value());
  cat::RuntimeCapacities huge{};
  huge.components = 8192U;
  huge.io_signals = 8192U;
  huge.stored_keys = 8192U;
  const auto over = el::TypedErrorOverAnswerBound(huge);
  ASSERT_TRUE(over.has_value());
  EXPECT_GT(el::TypedErrorMaxWireBytes(*over, huge), el::AnswerBytes(*over));
  for (const auto which : {el::Link::kL1, el::Link::kL2, el::Link::kL3}) {
    if (which == *over) break;  // the links before it fit
    EXPECT_LE(el::TypedErrorMaxWireBytes(which, huge), el::AnswerBytes(which));
  }
}

}  // namespace
