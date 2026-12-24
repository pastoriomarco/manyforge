#pragma once

#include <gtest/gtest.h>
#include <manyforge_core/types/typed_error.hpp>

#include <optional>
#include <string>
#include <string_view>

// Assertions on the offending value a ProblemError carries (OD-549 (2)).
namespace manyforge::deployment::problem_actual {

/// The problem's `actual` is the text `value`.
inline void ExpectActualText(const core::ProblemError &error,
                             const std::string_view value) {
  const auto *text = error.problem().actual.Astext();
  ASSERT_NE(text, nullptr) << "no text actual at " << error.problem().path;
  EXPECT_EQ(text->value, std::string(value)) << "at " << error.problem().path;
}

/// The problem's `actual` is the number `value`.
inline void ExpectActualNumber(const core::ProblemError &error, const double value) {
  const auto *number = error.problem().actual.Asnumber();
  ASSERT_NE(number, nullptr) << "no number actual at " << error.problem().path;
  EXPECT_EQ(number->value, value) << "at " << error.problem().path;
}

/// Runs `call`, which must throw a ProblemError at `path` of `kind`; returns
/// it for further assertions.
template <typename Call>
[[nodiscard]] std::optional<core::ProblemError>
CaughtProblem(Call &&call, const std::string_view path, const core::ProblemKind kind) {
  try {
    call();
    ADD_FAILURE() << "accepted; expected problem at " << path;
  } catch (const core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, std::string(path));
    EXPECT_EQ(error.problem().problem, kind);
    return error;
  }
  return std::nullopt;
}

} // namespace manyforge::deployment::problem_actual
