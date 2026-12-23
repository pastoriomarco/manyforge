#pragma once

#include "manyforge_core/types/error_code.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_link_schema/external_text.hpp>

#include <flatbuffers/flatbuffers.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::core {

/// The error as compact JSON (code, reason, details, producer, cause,
/// external_text: the schema's canonical form, link_schema schema_json) for
/// `what()` and log lines. Developer-facing: C++ renders no catalog text; the
/// catalog is looked up offline (OD-516 (3.2)). Allocates: cold paths only.
[[nodiscard]] std::string ErrorJson(const ErrorDTO &error);

/// The error's canonical JSON value (the same form as ErrorJson): the one form
/// a stored record or a canonical document embeds (journal records, prepared
/// products). Allocates: cold paths only.
[[nodiscard]] content_identity::CanonicalValue ErrorCanonicalValue(const ErrorDTO &error);

/// The error's lean canonical JSON value (OD-547 (2)): the error copied by
/// the generated lean encoder (`link::Copy`: each `lean_cut` list cut to its
/// first item with its `<list>_total`), the form whose maximum is
/// `catalog::kLinkErrorMaxJsonBytes`. For a carrier that sizes from that
/// bound (a status-stream scene change record, OD-400). Throws
/// std::length_error when the error passes its schema capacities (the
/// encoder's typed refusal). Allocates: cold paths only.
[[nodiscard]] content_identity::CanonicalValue ErrorLeanCanonicalValue(const ErrorDTO &error);

/// The error read back from its canonical JSON value (ErrorCanonicalValue's
/// inverse, the schema's strict reader). Throws link::schema_json's error on a
/// value that is not a LinkError.
[[nodiscard]] ErrorDTO ErrorFromCanonicalValue(const content_identity::CanonicalValue &value);

/// The one typed exception thrown across a layer boundary: it carries the
/// typed error whole, so a boundary catch keeps its code, reason, details,
/// cause and producer. `what()` is ErrorJson(error).
class TypedError : public std::runtime_error {
public:
  explicit TypedError(ErrorDTO error)
      : std::runtime_error(ErrorJson(error)), error_(std::move(error)) {}

  [[nodiscard]] const ErrorDTO &error() const noexcept { return error_; }
  [[nodiscard]] const std::string &code() const noexcept { return error_.code; }
  [[nodiscard]] const std::string &producer() const noexcept { return error_.producer; }

private:
  ErrorDTO error_;
};

/// Sets `error.external_text` to `text` cut at `ceiling` bytes through the one
/// cut helper (OD-515 C14); a cut is marked (`cut`). Only for text that
/// entered ManyForge from outside it: a controller's (ceiling
/// link::kControllerTextBytes), a library's, a parser's, the operating
/// system's, or text stored by 0.4.2 (OD-516 (3.1), OD-518 (U)). Text that is
/// not valid UTF-8 is kept, each invalid byte as `\xNN`, and the ceiling
/// counts the escaped bytes (OD-552).
inline void SetExternalText(ErrorDTO &error, const std::string_view text,
                            const std::size_t ceiling = link::kExternalTextBytes) {
  const std::string valid = content_identity::utf8_nfc_escaping_invalid(text);
  const auto kept = link::CutToCeiling(valid, ceiling);
  auto external = std::make_unique<ExternalText>();
  external->text = std::string(kept.text);
  external->cut = kept.cut;
  error.external_text = std::move(external);
}

/// `cause` as a typed cause (C18, OD-547 (3)): its code, reason, producer,
/// external_text and the reference to the record that holds it whole, one
/// level deep (OD-511 (d)): a cause has no details (its record has them) and
/// no cause of its own.
[[nodiscard]] inline ErrorCause AsCause(ErrorDTO cause) {
  ErrorCause out;
  out.code = std::move(cause.code);
  out.reason = cause.reason;
  out.producer = std::move(cause.producer);
  out.external_text = std::move(cause.external_text);
  out.reference = std::move(cause.reference);
  return out;
}

/// Sets `error.cause` to `cause` (AsCause).
inline void SetCause(ErrorDTO &error, ErrorDTO cause) {
  error.cause = std::make_unique<ErrorCause>(AsCause(std::move(cause)));
}

/// A typed cause read back as an error (the same members, its code's arm
/// with no member set, no cause); its details are in the record `reference`
/// names.
[[nodiscard]] inline ErrorDTO ErrorOf(const ErrorCause &cause) {
  ErrorDTO out;
  out.code = cause.code;
  out.reason = cause.reason;
  out.details = EmptyDetailsOf(cause.code);
  out.producer = cause.producer;
  if (cause.external_text) out.external_text = std::make_unique<ExternalText>(*cause.external_text);
  if (cause.reference) out.reference = std::make_unique<ErrorReference>(*cause.reference);
  return out;
}

/// One writer's references (OD-547 (1), (4)): the writer process's epoch, a
/// nonzero 64-bit value drawn once at its start (DrawWriterEpoch), and its
/// record sequence in that epoch, counted from 1 in memory. Next() is two
/// integers and one relaxed atomic add: no allocation, no lock, so a hot path
/// may mint one (C2, C6). The writer sets the reference on the error before
/// the error leaves and writes the error whole under it (its record's
/// top-level `error_reference`, ErrorReferenceText).
class ErrorReferenceSource {
public:
  explicit ErrorReferenceSource(const std::uint64_t writer_epoch) noexcept
      : writer_epoch_(writer_epoch) {}

  [[nodiscard]] std::uint64_t writer_epoch() const noexcept { return writer_epoch_; }

  /// The next reference of this writer.
  [[nodiscard]] ErrorReference Next() noexcept {
    ErrorReference out;
    out.writer_epoch = writer_epoch_;
    out.sequence = next_.fetch_add(1U, std::memory_order_relaxed);
    return out;
  }

private:
  std::uint64_t writer_epoch_;
  std::atomic<std::uint64_t> next_{1U};
};

/// A writer epoch: 64 random bits, never zero (OD-547 (1)). Drawn once per
/// writer process at its start.
[[nodiscard]] std::uint64_t DrawWriterEpoch();

/// Sets `error.reference` to `reference` (cold paths: one allocation).
inline void SetReference(ErrorDTO &error, const ErrorReference &reference) {
  error.reference = std::make_unique<ErrorReference>(reference);
}

/// `error` packed whole as a LinkError into `builder` (finished; an unset arm
/// written as its code's arm). flatc's Pack writes every list whole: this is
/// the form a writer's record holds (OD-547 (1)), and the source the lean
/// carrier copy is cut from (link_error_encode.hpp LinkErrorOffset).
void PackLinkError(flatbuffers::FlatBufferBuilder &builder, const ErrorDTO &error);

/// The same whole form as a member of a table being written into `builder`.
[[nodiscard]] flatbuffers::Offset<link::LinkError> WholeLinkError(
    flatbuffers::FlatBufferBuilder &builder, const ErrorDTO &error);

/// A reference's History key (OD-547 (4)): "<16 lowercase hex epoch>-<decimal
/// sequence>", the value of the holding record's top-level `error_reference`
/// and of the History query's `error_reference` filter. Allocates: cold
/// paths only (readers, the record's writer).
[[nodiscard]] std::string ErrorReferenceText(const ErrorReference &reference);

/// One typed problem of ManyForge's own validation (OD-516 (3.1), OD-518 D1,
/// D2): `path` (the schema path with instance ids filled in), `problem` (a
/// closed kind) and `expected`. It is a member (`problem`) of its boundary's
/// wrapper arm.
using ValidationProblem = link::ValidationProblemT;
using ProblemKind = link::ProblemKind;

/// The one exception a ManyForge validator throws: its typed problem, without
/// a code; the boundary that catches it names the wrapper code
/// (CauseOf(error, fallback_code, ...) or AsError). `what()` is the problem as
/// compact JSON. It is a std::invalid_argument, as the validators threw before.
class ProblemError : public std::invalid_argument {
public:
  /// `external_text`: outside text that came with the problem (an OS or
  /// library message); carried to the boundary's error, cut there by
  /// SetExternalText. Empty: none.
  explicit ProblemError(ValidationProblem problem, std::string external_text = {})
      : std::invalid_argument(ProblemJson(problem)), problem_(std::move(problem)),
        external_text_(std::move(external_text)) {}
  ProblemError(std::string path, const ProblemKind kind, std::string external_text = {})
      : ProblemError(Problem(std::move(path), kind), std::move(external_text)) {}

  [[nodiscard]] const ValidationProblem &problem() const noexcept { return problem_; }
  [[nodiscard]] const std::string &external_text() const noexcept { return external_text_; }

  /// The same problem one level out: `outer` is prefixed to the path
  /// (`outer.path`, or `outer[...]` when the path starts with an index).
  [[nodiscard]] ProblemError Within(const std::string_view outer) const {
    auto problem = problem_;
    if (problem.path.empty()) {
      problem.path = std::string(outer);
    } else if (!outer.empty()) {
      problem.path = std::string(outer) + (problem.path.front() == '[' ? "" : ".") + problem.path;
    }
    return ProblemError(std::move(problem), external_text_);
  }

  /// The boundary's error: `code` with the problem as its arm's `problem`
  /// member (the `validation_problem` arm, or `Arm` when the code has one of
  /// its own), produced at `producer`.
  template <class Arm = link::ErrorDetailsValidationProblemT>
  [[nodiscard]] ErrorDTO AsError(const std::string_view code,
                                 const std::optional<ErrorReason> reason = std::nullopt,
                                 const std::string_view producer = {}) const {
    Arm arm;
    arm.problem = std::make_unique<ValidationProblem>(problem_);
    auto error = MakeError(code, std::move(arm));
    error.reason = reason;
    error.producer = std::string(producer);
    if (!external_text_.empty()) SetExternalText(error, external_text_);
    return error;
  }

  /// The same problem with its offending value (OD-549 (2)): an
  /// identifier-capacity text, or a number. A text past the identifier
  /// capacity (kActualTextBytes) is outside text, not an identifier: it
  /// becomes the problem's external text (cut and marked at its 1 KiB bound
  /// where the error is built), so the error still fits its link; when the
  /// problem already carries external text, the value is kept cut to the
  /// capacity at a UTF-8 boundary.
  [[nodiscard]] ProblemError WithActual(std::string value) const {
    if (value.size() > kActualTextBytes) {
      if (external_text_.empty()) return ProblemError(problem_, std::move(value));
      value = std::string(link::CutToCeiling(value, kActualTextBytes).text);
    }
    auto problem = problem_;
    link::ActualTextT actual;
    actual.value = std::move(value);
    problem.actual.Set(std::move(actual));
    return ProblemError(std::move(problem), external_text_);
  }
  [[nodiscard]] ProblemError WithActual(const double value) const {
    auto problem = problem_;
    link::ActualNumberT actual;
    actual.value = value;
    problem.actual.Set(std::move(actual));
    return ProblemError(std::move(problem), external_text_);
  }
  [[nodiscard]] ProblemError WithActual(const char *value) const {
    return WithActual(std::string(value));
  }
  [[nodiscard]] ProblemError WithActual(const std::string_view value) const {
    return WithActual(std::string(value));
  }

  [[nodiscard]] static ValidationProblem Problem(std::string path, const ProblemKind kind) {
    ValidationProblem problem;
    problem.path = std::move(path);
    problem.problem = kind;
    return problem;
  }

  /// ActualText.value's schema capacity ("identity").
  static constexpr std::size_t kActualTextBytes = 128U;

private:
  [[nodiscard]] static std::string ProblemJson(const ValidationProblem &problem);
  ValidationProblem problem_;
  std::string external_text_;
};

/// The error a caught exception carries. A TypedError keeps its typed error
/// (its producer defaults to `boundary_producer`); a ProblemError becomes
/// `fallback_code` with its problem (the `validation_problem` arm, or `Arm`
/// when `fallback_code` has one of its own, as ProblemError::AsError). Any other
/// exception comes from outside ManyForge (a library, the operating system, a
/// parser: every ManyForge throw is one of the two, OD-516 (3.1)): it becomes
/// `fallback_code` with `fallback_reason`, produced at `boundary_producer`,
/// and its `what()` as external_text (1 KiB, marked when cut).
template <class Arm = link::ErrorDetailsValidationProblemT>
[[nodiscard]] inline ErrorDTO CauseOf(const std::exception &error,
                                      const std::string_view fallback_code,
                                      const std::string_view boundary_producer,
                                      const std::optional<ErrorReason> fallback_reason = std::nullopt) {
  if (const auto *typed = dynamic_cast<const TypedError *>(&error)) {
    auto out = typed->error();
    if (out.producer.empty()) out.producer = std::string(boundary_producer);
    return out;
  }
  if (const auto *problem = dynamic_cast<const ProblemError *>(&error)) {
    return problem->AsError<Arm>(fallback_code, fallback_reason, boundary_producer);
  }
  auto out = MakeError(fallback_code);
  out.reason = fallback_reason;
  out.producer = std::string(boundary_producer);
  SetExternalText(out, error.what());
  return out;
}

/// The request-validation code shared by HTTP and RPC.
inline constexpr std::string_view kErrorRequestInvalidCode = "invalid_request";

/// One request-validation refusal for the field at `path` (OD-516 (3.1)):
/// `invalid_request` with the typed problem.
[[nodiscard]] inline TypedError RequestInvalid(std::string path, const ProblemKind kind,
                                               const std::string_view producer = {}) {
  return TypedError(ProblemError(std::move(path), kind)
                        .AsError<link::ErrorDetailsInvalidRequestT>(kErrorRequestInvalidCode,
                                                                    std::nullopt, producer));
}

}  // namespace manyforge::core
