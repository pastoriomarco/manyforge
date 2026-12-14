// The engine links' typed refusals and error frames (OD-520: a LinkError is
// its code, the code's reason and details arm, producer, cause and external
// text; no text of its own, C19): each verifies as its link's root, its
// canonical JSON (the schema's production writer) reads back every member,
// and the generated shape check refuses a (code, reason, arm) the schema does
// not list.

#include "manyforge_private_stream/engine_link.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <gtest/gtest.h>

#include <string>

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

TEST(EngineLinkErrors, ACodeErrorIsItsArmWithoutMembers) {
  // A code the shape table lists: its own arm, empty; its reason.
  const auto error = el::CodeError("model_receiver_request_invalid", link::ErrorReason::second_hello, "model_receiver");
  EXPECT_EQ(error.details.type, link::ErrorDetails::validation_problem);
  EXPECT_EQ(RefusalJson(el::Link::kL3, error),
            R"({"code":"model_receiver_request_invalid","details":{},)"
            R"("producer":"model_receiver","reason":"second_hello"})");
  // A code it does not list: arm none.
  EXPECT_EQ(el::ArmOf("not_a_listed_code"), link::ErrorDetails::none);
}

TEST(EngineLinkErrors, ACodesArmCarriesItsMembers) {
  link::ErrorDetailsSizeLimitIn capacity;
  capacity.bound = 0;
  capacity.element = link::ErrorDetailsSizeLimitElement::robot;
  auto error = el::CodeError("engine_link_capacity_exceeded", link::ErrorReason::run_routes_full, "kernel");
  error.details = {link::ErrorDetails::size_limit, &capacity};
  EXPECT_EQ(RefusalJson(el::Link::kL1, error),
            R"({"code":"engine_link_capacity_exceeded","details":{"bound":0,"element":"robot"},)"
            R"("producer":"kernel","reason":"run_routes_full"})");

  link::ErrorDetailsIoSignalIn stalled;
  stalled.component_id = "io_main";
  stalled.outstanding = 2;
  error = el::CodeError("io_device_stalled", std::nullopt, "kernel");
  error.details = {link::ErrorDetails::io_signal, &stalled};
  EXPECT_EQ(RefusalJson(el::Link::kL1, error),
            R"({"code":"io_device_stalled","details":{"component_id":"io_main","outstanding":2},)"
            R"("producer":"kernel"})");
}

TEST(EngineLinkErrors, CauseAndExternalTextRoundTrip) {
  // E-1: a wrapper code with the error it wraps as its cause; external text
  // (a peer's own words) kept with its cut flag.
  link::ExternalTextIn said{"the peer's own words", true, std::nullopt};
  link::ErrorCauseIn cause;
  cause.code = "not_a_listed_code";
  cause.producer = "manager";
  cause.external_text = &said;
  auto error = el::CodeError("manager_command_response_invalid", link::ErrorReason::frame_not_verified,
                             "program_runner");
  error.cause = &cause;
  const auto frame = el::EncodeErrorFrame(el::Link::kL2, error);
  ASSERT_TRUE(frame.has_value());
  ASSERT_TRUE(el::Verify(el::Link::kL2, *frame));
  const auto *read = el::ErrorOf(el::Link::kL2, *frame);
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(CanonicalJsonOf(read, "LinkError"),
            R"({"cause":{"code":"not_a_listed_code",)"
            R"("external_text":{"cut":true,"text":"the peer's own words"},"producer":"manager"},)"
            R"("code":"manager_command_response_invalid","details":{},)"
            R"("producer":"program_runner","reason":"frame_not_verified"})");
}

// A verified error built by another component crosses whole (cause,
// external text and producer kept, C18): copied into the refusal's encoder.
TEST(EngineLinkErrors, AVerifiedErrorCrossesWhole) {
  link::ExternalTextIn said{"the peer's own words", true, std::nullopt};
  link::ErrorCauseIn cause;
  cause.code = "not_a_listed_code";
  cause.producer = "manager";
  cause.external_text = &said;
  auto error = el::CodeError("manager_command_response_invalid", link::ErrorReason::frame_not_verified,
                             "program_runner");
  error.cause = &cause;
  error.external_text = &said;
  const auto frame = el::EncodeErrorFrame(el::Link::kL2, error);
  ASSERT_TRUE(frame.has_value());
  const auto *verified = el::ErrorOf(el::Link::kL2, *frame);
  ASSERT_NE(verified, nullptr);
  const auto refusal = el::EncodeRefusal(el::Link::kL1, 7U, *verified);
  ASSERT_TRUE(refusal.has_value());
  ASSERT_TRUE(el::Verify(el::Link::kL1, *refusal));
  const auto *read = link::GetL1Frame(refusal->data())->message_as_result()->error();
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(CanonicalJsonOf(read, "LinkError"), CanonicalJsonOf(verified, "LinkError"));
}

TEST(EngineLinkErrors, TheSameErrorOnEveryLink) {
  const auto defect = el::CodeError("not_a_listed_code", std::nullopt, "model_receiver");
  const std::string expected = R"({"code":"not_a_listed_code","details":{},"producer":"model_receiver"})";
  EXPECT_EQ(RefusalJson(el::Link::kL1, defect), expected);
  EXPECT_EQ(RefusalJson(el::Link::kL2, defect), expected);
  EXPECT_EQ(RefusalJson(el::Link::kL3, defect), expected);
}

// The generated shape check (OD-520 (1)): a reason the code does not list,
// an arm not its own, or a reason on an unlisted code is a producer defect;
// it encodes nothing (nullopt: SendRefusal answers `frame_too_large`).
TEST(EngineLinkErrors, AShapeTheSchemaDoesNotListEncodesNothing) {
  EXPECT_FALSE(el::EncodeRefusal(el::Link::kL1, 7U,
                                 el::CodeError("engine_link_capacity_exceeded", link::ErrorReason::second_hello, "k"))
                   .has_value());
  auto wrong_arm = el::CodeError("engine_link_capacity_exceeded", std::nullopt, "k");
  wrong_arm.details.type = link::ErrorDetails::io_signal;
  EXPECT_FALSE(el::EncodeErrorFrame(el::Link::kL1, wrong_arm).has_value());
  EXPECT_FALSE(el::EncodeRefusal(el::Link::kL2, 7U,
                                 el::CodeError("not_a_listed_code", link::ErrorReason::second_hello, "k"))
                   .has_value());
}

// OD-499 (50): a typed refusal with its strings at their schema maxima (code
// and producer at kIdentityBytes, the external text at its capacity, a cause
// at the same) encodes on every link within the bound derived from the
// generated maxima; one byte over a member capacity is the producer-defect
// path (nullopt).
TEST(EngineLinkErrors, ARefusalAtItsSchemaMaximaFitsEveryLink) {
  namespace cat = link::catalog;
  const std::string code(cat::kIdentityBytes, 'c');
  const std::string producer(cat::kIdentityBytes, 'p');
  const std::string text(1024U, 't');
  const std::string event(cat::kIdentityBytes, 'h');
  link::ExternalTextIn said{text, true, std::string_view(event)};
  link::ErrorCauseIn cause;
  cause.code = code;
  cause.producer = producer;
  cause.external_text = &said;
  auto largest = el::CodeError(code, std::nullopt, producer);
  largest.cause = &cause;
  largest.external_text = &said;
  for (const auto which : {el::Link::kL1, el::Link::kL2, el::Link::kL3}) {
    const auto refusal = el::EncodeRefusal(which, 7U, largest);
    ASSERT_TRUE(refusal.has_value());
    EXPECT_TRUE(el::Verify(which, *refusal));
    EXPECT_LE(refusal->size(), el::TypedErrorMaxWireBytes(which));
    const auto error_frame = el::EncodeErrorFrame(which, largest);
    ASSERT_TRUE(error_frame.has_value());
    EXPECT_LE(error_frame->size(), el::TypedErrorMaxWireBytes(which));
    EXPECT_LE(el::TypedErrorMaxWireBytes(which), el::AnswerBytes(which));
  }
  // External text is cut at entry by its producer (OD-498 (e)); one byte
  // more is that producer's defect, as is a code over its capacity.
  const std::string too_long(1025U, 't');
  link::ExternalTextIn over{too_long, false, std::nullopt};
  auto defect = el::CodeError("c", std::nullopt, "p");
  defect.external_text = &over;
  EXPECT_FALSE(el::EncodeRefusal(el::Link::kL2, 7U, defect).has_value());
  const std::string long_code(cat::kIdentityBytes + 1U, 'c');
  EXPECT_FALSE(el::EncodeRefusal(el::Link::kL2, 7U, el::CodeError(long_code, std::nullopt, "p")).has_value());
}

}  // namespace
