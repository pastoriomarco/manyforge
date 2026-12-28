#include <gtest/gtest.h>

#include <manyforge_core/types/execution_result.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <stdexcept>
#include <string>

namespace manyforge::core {
namespace {

using link::ErrorDetailsProgramRunT;

ErrorDTO AdmissionRefused() {
  ErrorDetailsProgramRunT details;
  details.bound = 4;
  auto error = MakeError("program_run_admission_failed",
                         ErrorReason::limit_expired, std::move(details));
  error.producer = "kernel";
  return error;
}

TEST(TypedErrorTest, PhysicalOwnerMismatchKeepsItsReason) {
  const auto reason = ErrorReason::runtime_program_binding_crosses_physical_owner;
  EXPECT_TRUE(HasReason(MakeError("invariant_violation", reason), reason));
  EXPECT_TRUE(HasReason(MakeError("execution_rejected", reason), reason));
}

TEST(TypedErrorTest, MakeErrorCarriesCodeReasonAndTypedDetails) {
  const auto error = AdmissionRefused();
  EXPECT_EQ(error.code, "program_run_admission_failed");
  EXPECT_TRUE(HasReason(error, ErrorReason::limit_expired));
  const auto *details = DetailsOf<ErrorDetailsProgramRunT>(error);
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->bound, 4);
  EXPECT_EQ(error.cause, nullptr);
  EXPECT_EQ(error.external_text, nullptr);
}

// OD-520: MakeError sets the code's own concept arm with no member set; a code
// without members gets the `none` arm.
TEST(TypedErrorTest, MakeErrorSetsTheCodesArmWithNoMemberSet) {
  const auto error = MakeError("cleanup_failed", ErrorReason::limit_expired);
  EXPECT_EQ(error.details.type, ErrorDetailsArm::none);
  EXPECT_EQ(DetailsOf<ErrorDetailsProgramRunT>(error), nullptr);
  const auto run = MakeError("program_run_admission_failed");
  const auto *details = DetailsOf<ErrorDetailsProgramRunT>(run);
  ASSERT_NE(details, nullptr);
  EXPECT_FALSE(details->bound.has_value());
  EXPECT_EQ(ErrorFromCanonicalValue(ErrorCanonicalValue(run)), run);
  EXPECT_EQ(MakeError(ErrorCode::kInternalError).code, "internal_error");
}

TEST(TypedErrorTest, WhatIsTheErrorAsCompactJson) {
  const TypedError error(AdmissionRefused());
  EXPECT_EQ(std::string(error.what()),
            R"({"code":"program_run_admission_failed",)"
            R"("details":{"bound":4,"claim_generation":null,"program_run_id":null},)"
            R"("producer":"kernel","reason":"limit_expired"})");
  EXPECT_EQ(error.code(), "program_run_admission_failed");
  EXPECT_EQ(error.producer(), "kernel");
  EXPECT_EQ(error.error(), AdmissionRefused());
  const TypedError copied(error.error());
  EXPECT_EQ(copied.error(), error.error());
}

TEST(TypedErrorTest, TheCanonicalValueReadsBackAsTheSameError) {
  auto error = AdmissionRefused();
  SetCause(error, MakeError("execution_owner_unavailable", ErrorReason::limit_expired));
  SetExternalText(error, "socket closed");
  EXPECT_EQ(ErrorFromCanonicalValue(ErrorCanonicalValue(error)), error);
}

TEST(TypedErrorTest, CauseKeepsTheTypedErrorThroughAStdExceptionCatch) {
  try {
    throw TypedError(AdmissionRefused());
  } catch (const std::exception &error) {
    const auto cause = CauseOf(error, "apply_admission_failed", "component_manager");
    EXPECT_EQ(cause, AdmissionRefused());
    EXPECT_EQ(cause.producer, "kernel");
  }
}

TEST(TypedErrorTest, TypedCauseWithoutProducerIsTheBoundary) {
  const TypedError error(MakeError("actual_installed_state_unknown"));
  const auto cause = CauseOf(error, "apply_fence_evidence_failed", "component_manager");
  EXPECT_EQ(cause.code, "actual_installed_state_unknown");
  EXPECT_EQ(cause.producer, "component_manager");
}

TEST(TypedErrorTest, AnOutsideExceptionIsTheBoundaryCodeWithItsTextAsExternalText) {
  const std::runtime_error error("database disk image is malformed");
  const auto cause = CauseOf(error, "apply_progression_failed", "component_manager");
  EXPECT_EQ(cause.code, "apply_progression_failed");
  EXPECT_FALSE(cause.reason.has_value());
  // The code's own arm (MakeError, OD-520), with no member set.
  EXPECT_EQ(cause.details.type, MakeError("apply_progression_failed").details.type);
  const auto *details = DetailsOf<link::ErrorDetailsValidationProblemT>(cause);
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->problem, nullptr);
  EXPECT_EQ(cause.producer, "component_manager");
  ASSERT_NE(cause.external_text, nullptr);
  EXPECT_EQ(cause.external_text->text, "database disk image is malformed");
  EXPECT_FALSE(cause.external_text->cut);
}

TEST(TypedErrorTest, ExternalTextIsCutAtItsCeilingOnAUtf8BoundaryAndMarked) {
  // 1023 ASCII bytes and a 2-byte sequence across the 1 KiB ceiling.
  const std::string text = std::string(1023U, 'a') + "\xC3\xA9" + "tail";
  const std::runtime_error error(text);
  const auto cause = CauseOf(error, "apply_progression_failed", "component_manager");
  ASSERT_NE(cause.external_text, nullptr);
  EXPECT_EQ(cause.external_text->text, std::string(1023U, 'a'));
  EXPECT_TRUE(cause.external_text->cut);

  auto controller = MakeError("execution_aborted");
  SetExternalText(controller, std::string(300U, 'v'), link::kControllerTextBytes);
  EXPECT_EQ(controller.external_text->text.size(), link::kControllerTextBytes);
  EXPECT_TRUE(controller.external_text->cut);
}

// OD-552: outside text that is not valid UTF-8 is kept, each invalid byte as
// `\xNN`, and the ceiling counts the escaped bytes.
TEST(TypedErrorTest, InvalidUtf8ExternalTextIsKeptEscapedAndCutAfterEscaping) {
  auto error = MakeError("execution_aborted");
  SetExternalText(error, "temp \xB0" "C");
  ASSERT_NE(error.external_text, nullptr);
  EXPECT_EQ(error.external_text->text, "temp \\xB0C");
  EXPECT_FALSE(error.external_text->cut);
  // 200 invalid bytes are 800 escaped bytes: over the controller's 256 B.
  SetExternalText(error, std::string(200U, '\xFF'), link::kControllerTextBytes);
  EXPECT_EQ(error.external_text->text.size(), 256U);
  EXPECT_EQ(error.external_text->text.substr(0U, 8U), "\\xFF\\xFF");
  EXPECT_TRUE(error.external_text->cut);
  // The error encodes on the link (its text is valid NFC UTF-8).
  EXPECT_EQ(ErrorFromCanonicalValue(ErrorCanonicalValue(error)), error);
}

TEST(TypedErrorTest, ACauseIsOneLevelDeep) {
  auto inner = MakeError("execution_owner_unavailable", ErrorReason::limit_expired);
  SetCause(inner, MakeError("internal_error"));
  auto outer = MakeError("apply_progression_failed");
  SetCause(outer, inner);
  ASSERT_NE(outer.cause, nullptr);
  EXPECT_EQ(outer.cause->code, "execution_owner_unavailable");
  EXPECT_TRUE(outer.cause->reason == ErrorReason::limit_expired);
  // ErrorCause has no cause member: the inner error's own cause is not kept.
  const auto back = ErrorOf(*outer.cause);
  EXPECT_EQ(back.code, "execution_owner_unavailable");
  EXPECT_EQ(back.cause, nullptr);
}

ErrorReference Reference(const std::uint64_t epoch, const std::uint64_t sequence) {
  ErrorReference reference;
  reference.writer_epoch = epoch;
  reference.sequence = sequence;
  return reference;
}

// OD-547 (3): a cause is the peer's code, reason, producer, external text and
// the reference to the peer's own whole record; its details stay in that
// record, and the cause reads back through its canonical JSON unchanged.
TEST(TypedErrorTest, ACauseCarriesItsRecordByReferenceNotItsDetails) {
  auto peer = AdmissionRefused();
  peer.reference = std::make_unique<ErrorReference>(Reference(0xF00DCAFE12345678ULL, 42U));
  SetExternalText(peer, "socket closed");
  auto error = MakeError("apply_progression_failed");
  error.producer = "component_manager";
  error.reference = std::make_unique<ErrorReference>(Reference(0x0123456789ABCDEFULL, 7U));
  SetCause(error, peer);
  ASSERT_NE(error.cause, nullptr);
  EXPECT_EQ(error.cause->code, "program_run_admission_failed");
  EXPECT_TRUE(error.cause->reason == ErrorReason::limit_expired);
  EXPECT_EQ(error.cause->producer, "kernel");
  ASSERT_NE(error.cause->reference, nullptr);
  EXPECT_EQ(*error.cause->reference, Reference(0xF00DCAFE12345678ULL, 42U));
  ASSERT_NE(error.cause->external_text, nullptr);
  EXPECT_EQ(error.cause->external_text->text, "socket closed");

  const auto value = ErrorCanonicalValue(error);
  const auto *cause = value.find_object_member("cause");
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->find_object_member("details"), nullptr);
  ASSERT_NE(cause->find_object_member("reference"), nullptr);
  EXPECT_EQ(ErrorFromCanonicalValue(value), error);

  // Read back as an error: its code's arm with no member set; the details
  // are the record's.
  const auto back = ErrorOf(*error.cause);
  EXPECT_EQ(back.code, "program_run_admission_failed");
  const auto *details = DetailsOf<ErrorDetailsProgramRunT>(back);
  ASSERT_NE(details, nullptr);
  EXPECT_FALSE(details->bound.has_value());
  ASSERT_NE(back.reference, nullptr);
  EXPECT_EQ(back.reference->sequence, 42U);
}

// OD-547 (4): the History key of a reference.
TEST(TypedErrorTest, AReferencesHistoryKeyIsItsEpochInHexAndItsSequence) {
  EXPECT_EQ(ErrorReferenceText(Reference(0xF00DCAFE12345678ULL, 42U)), "f00dcafe12345678-42");
  EXPECT_EQ(ErrorReferenceText(Reference(1U, 18446744073709551615ULL)),
            "0000000000000001-18446744073709551615");
}

TEST(TypedErrorTest, AProblemErrorIsTheBoundaryCodeWithItsTypedProblem) {
  try {
    throw ProblemError("tcps[0].frame", ProblemKind::unknown_reference).Within("component_types[robot_1]");
  } catch (const std::exception &error) {
    EXPECT_EQ(std::string(error.what()),
              R"({"path":"component_types[robot_1].tcps[0].frame","problem":"unknown_reference"})");
    const auto cause = CauseOf(error, "invalid_request", "kernel");
    EXPECT_EQ(cause.code, "invalid_request");
    EXPECT_EQ(cause.producer, "kernel");
    const auto *details = DetailsOf<link::ErrorDetailsValidationProblemT>(cause);
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem, nullptr);
    EXPECT_EQ(details->problem->path, "component_types[robot_1].tcps[0].frame");
    EXPECT_EQ(details->problem->problem, ProblemKind::unknown_reference);
  }
}

// OD-549 (2): the offending value is `actual`; a text past the identifier
// capacity is outside text, so it becomes the error's external text and the
// error still fits its link.
TEST(TypedErrorTest, AnOffendingValueIsActualAndALongOneIsExternalText) {
  const auto shortValue =
      ProblemError("command", ProblemKind::unknown_reference).WithActual("stop_all").AsError<link::ErrorDetailsInvalidRequestT>("invalid_request");
  ASSERT_NE(shortValue.details.Asinvalid_request(), nullptr);
  const auto *problem = shortValue.details.Asinvalid_request()->problem.get();
  ASSERT_NE(problem, nullptr);
  ASSERT_NE(problem->actual.Astext(), nullptr);
  EXPECT_EQ(problem->actual.Astext()->value, "stop_all");
  EXPECT_EQ(shortValue.external_text, nullptr);

  const std::string longValue(300U, 'x');
  const auto longError =
      ProblemError("command", ProblemKind::unknown_reference).WithActual(longValue).AsError<link::ErrorDetailsInvalidRequestT>("invalid_request");
  ASSERT_NE(longError.details.Asinvalid_request(), nullptr);
  const auto *longProblem = longError.details.Asinvalid_request()->problem.get();
  ASSERT_NE(longProblem, nullptr);
  EXPECT_EQ(longProblem->actual.type, link::ProblemActualForm::NONE);
  ASSERT_NE(longError.external_text, nullptr);
  EXPECT_EQ(longError.external_text->text, longValue);
  EXPECT_FALSE(longError.external_text->cut);

  const auto number =
      ProblemError("count", ProblemKind::too_large).WithActual(7.0).AsError<link::ErrorDetailsInvalidRequestT>("invalid_request");
  ASSERT_NE(number.details.Asinvalid_request(), nullptr);
  ASSERT_NE(number.details.Asinvalid_request()->problem, nullptr);
  ASSERT_NE(number.details.Asinvalid_request()->problem->actual.Asnumber(), nullptr);
  EXPECT_EQ(number.details.Asinvalid_request()->problem->actual.Asnumber()->value, 7.0);
}

TEST(TypedErrorTest, RequestInvalidNamesTheFieldPathAndItsProblem) {
  const auto error = RequestInvalid("request_id", ProblemKind::missing);
  EXPECT_EQ(error.code(), "invalid_request");
  const auto *details = DetailsOf<link::ErrorDetailsInvalidRequestT>(error.error());
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem, nullptr);
  EXPECT_EQ(details->problem->path, "request_id");
  EXPECT_EQ(details->problem->problem, ProblemKind::missing);
}

TEST(TypedErrorTest, StopResultNotInFlightPredicateMatchesOnlyExecutionNotInFlight) {
  const StopResultDTO not_in_flight{false, MakeError(ErrorCode::kExecutionNotInFlight)};
  EXPECT_TRUE(not_in_flight.not_in_flight());
  EXPECT_EQ(not_in_flight.error->code, kErrorExecutionNotInFlight);
  EXPECT_EQ(not_in_flight.error->details.type, link::ErrorDetails::none);

  const StopResultDTO stop_failed{false, MakeError(ErrorCode::kStopFailed)};
  EXPECT_FALSE(stop_failed.not_in_flight());
  const StopResultDTO invalid_req{false, MakeError(ErrorCode::kInvalidRequest)};
  EXPECT_FALSE(invalid_req.not_in_flight());
  const StopResultDTO accepted{true, std::nullopt};
  EXPECT_FALSE(accepted.not_in_flight());
}

}  // namespace
}  // namespace manyforge::core
