#include <gtest/gtest.h>

#include <manyforge_core/types/error_code_mapping.hpp>

namespace manyforge::core {
namespace {

TEST(ErrorCodeMappingTest, MapsPublicErrorDtoCodes) {
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorStartStateMismatch)),
            ErrorCode::kStartStateMismatch);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorMissingReference)),
            ErrorCode::kMissingReference);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorAmbiguousReference)),
            ErrorCode::kAmbiguousReference);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorStaleGeneration)),
            ErrorCode::kStaleGeneration);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorAuthoringNotReady)),
            ErrorCode::kAuthoringNotReady);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorValidationLimitsViolation)),
            ErrorCode::kValidationLimitsViolation);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorValidationCollision)),
            ErrorCode::kValidationCollision);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorInvalidCollisionRule)),
            ErrorCode::kInvalidCollisionRule);
  EXPECT_EQ(
      error_code_from_dto(MakeError(kErrorContactRuleViolation)),
      ErrorCode::kContactRuleViolation);
  EXPECT_EQ(error_code_from_dto(
                MakeError(kErrorSceneChangedDuringValidation)),
            ErrorCode::kSceneChangedDuringValidation);
  EXPECT_EQ(error_code_from_dto(
                MakeError(kErrorSceneObjectStateConflict)),
            ErrorCode::kSceneObjectStateConflict);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorExecutionTimeout)),
            ErrorCode::kExecutionTimeout);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorStopFailed)),
            ErrorCode::kStopFailed);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorResetFailed)),
            ErrorCode::kResetFailed);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorInvalidRequest)),
            ErrorCode::kInvalidRequest);
  EXPECT_EQ(error_code_from_dto(MakeError(kErrorInvariantViolation)),
            ErrorCode::kInvariantViolation);
}

TEST(ErrorCodeMappingTest, MapsMotionInterruptCodes) {
  EXPECT_EQ(error_code_from_dto(
                MakeError(kErrorMotionInterruptArmFailed)),
            ErrorCode::kMotionInterruptArmFailed);
  EXPECT_EQ(error_code_from_dto(
                MakeError(kErrorMotionInterruptSourceActiveAtArm)),
            ErrorCode::kMotionInterruptSourceActiveAtArm);
  EXPECT_EQ(error_code_from_dto(
                MakeError(kErrorMotionInterruptBackendStopFailed)),
            ErrorCode::kMotionInterruptBackendStopFailed);
  EXPECT_EQ(error_code_from_dto(
                MakeError(kErrorMotionInterruptStopStateInvalid)),
            ErrorCode::kMotionInterruptStopStateInvalid);
}

TEST(ErrorCodeMappingTest, UnknownCodeFailsClosedToInternalError) {
  EXPECT_EQ(error_code_from_dto(MakeError("future_or_bad_code")),
            ErrorCode::kInternalError);
}

}  // namespace
}  // namespace manyforge::core
