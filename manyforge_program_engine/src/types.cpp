#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/link_error_encode.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <flatbuffers/flatbuffers.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <span>

namespace manyforge::program_engine {

core::ErrorReferenceSource &EngineErrorReferences() {
  static core::ErrorReferenceSource source(core::DrawWriterEpoch());
  return source;
}

std::optional<Nanoseconds> CheckedAdd(const Nanoseconds a,
                                      const Nanoseconds b) noexcept {
  if (a < 0 || b < 0 || a > std::numeric_limits<Nanoseconds>::max() - b)
    return std::nullopt;
  return a + b;
}

std::string_view LinkName(const LinkId link) noexcept {
  switch (link) {
    case LinkId::kExecutionHost:
      return "execution_host";
    case LinkId::kManager:
      return "manager";
    case LinkId::kModelReceiver:
      return "model_receiver";
  }
  return "execution_host";
}

std::string_view LinkConnectionLostCode(const LinkId link) noexcept {
  namespace codes = core::error_codes;
  switch (link) {
    case LinkId::kExecutionHost:
      return codes::kExecutionOwnerConnectionLost;
    case LinkId::kManager:
      return codes::kManagerConnectionLost;
    case LinkId::kModelReceiver:
      return codes::kModelReceiverConnectionLost;
  }
  return codes::kExecutionOwnerConnectionLost;
}

TypedError LinkClosedError(const LinkLost &lost) {
  const engine_link::LinkClosed *closed = lost.closed.get();
  ErrorParts parts;
  parts.producer = kEngineProducer;
  if (const link::LinkError *frame = lost.error(); frame != nullptr)
    parts.cause = frame;
  if (closed == nullptr)
    return TypedError::Make(LinkConnectionLostCode(lost.link), ErrorReason::connection_lost, parts);
  return TypedError::Make(closed->code, engine_link::CloseCauseReason(closed->cause), parts);
}

namespace {

using Object = CanonicalValue::Object;

/// The bytes one engine failure may take: the largest link answer a
/// LinkError travels in (engine_link's cold encoders use the same bounds).
constexpr std::size_t kEncodeBytes = link::catalog::kL2FrameAnswerBytes;
constexpr std::size_t kEncodeOffsets = link::catalog::kL2FrameAnswerOffsets;
// LinkError's identity capacity (error_details.fbs LinkError: code and
// producer "identity").
constexpr std::size_t kIdentityBytes = static_cast<std::size_t>(link::TextCapacity::identity);

/// `text` cut to at most `limit` bytes, at a UTF-8 character boundary.
[[nodiscard]] std::string_view Cut(const std::string_view text, const std::size_t limit) noexcept {
  return link::CutToCeiling(text, limit).text;
}

/// This thread's encoder for the engine's own failures: a cold encoder,
/// its buffer kept from one failure to the next (Encoder::Begin).
[[nodiscard]] link::Encoder &FailureEncoder() {
  thread_local link::Encoder encoder(kEncodeBytes, kEncodeOffsets, false);
  return encoder;
}

[[nodiscard]] int LinkErrorTable() {
  static const int index = link::schema_json::TableIndex("LinkError");
  return index;
}

[[nodiscard]] std::string_view View(const flatbuffers::String *text) noexcept {
  return text != nullptr ? text->string_view() : std::string_view();
}

using link::schema_json::FindMember;

/// `cause` as the error's one-level cause, encoded into `encoder`: its code,
/// reason, producer, external text and reference, no details (OD-547 (3));
/// its own cause is dropped (OD-511 (d)).
[[nodiscard]] flatbuffers::Offset<link::ErrorCause> EncodeCause(link::Encoder &encoder, const ErrorCauseRef &cause) {
  if (cause.built != nullptr)
    return link::Encode(encoder, *cause.built);
  if (cause.cause != nullptr)
    return link::Copy(encoder, *cause.cause);
  if (cause.error == nullptr)
    return {};
  const link::LinkError &error = *cause.error;
  link::ErrorCauseIn in;
  in.code = View(error.code());
  if (const auto reason = error.reason(); reason.has_value())
    in.reason = *reason;
  in.producer = View(error.producer());
  link::ExternalTextIn text;
  if (const auto *external = error.external_text(); external != nullptr) {
    text.built = link::Copy(encoder, *external);
    in.external_text = &text;
  }
  link::ErrorReferenceIn reference;
  if (const auto *given = error.reference(); given != nullptr) {
    reference.built = link::Copy(encoder, *given);
    in.reference = &reference;
  }
  return link::Encode(encoder, in);
}

/// Encodes `error` with `parts` into this thread's failure encoder: the
/// message bytes, or empty when the encoder refused it.
[[nodiscard]] std::span<const std::uint8_t> EncodeFailure(const link::LinkErrorIn &error, const ErrorParts &parts) {
  link::Encoder &encoder = FailureEncoder();
  encoder.Begin();
  link::LinkErrorIn in = error;
  if (in.producer.empty())
    in.producer = parts.producer.empty() ? kEngineProducer : parts.producer;
  link::ErrorReferenceIn minted;
  if (in.reference == nullptr) {
    const core::ErrorReference next = EngineErrorReferences().Next();
    minted.writer_epoch = next.writer_epoch;
    minted.sequence = next.sequence;
    in.reference = &minted;
  }
  link::ErrorCauseIn cause;
  if (in.cause == nullptr && !parts.cause.empty()) {
    cause.built = EncodeCause(encoder, parts.cause);
    in.cause = &cause;
  }
  link::ExternalTextIn text;
  std::string escaped;
  if (in.external_text == nullptr && !parts.external_text.empty()) {
    // C19, OD-552: outside text is made valid where it enters, never dropped:
    // each invalid byte as `\xNN`, the rest NFC; then the entry bound cuts it.
    escaped = content_identity::utf8_nfc_escaping_invalid(parts.external_text);
    const link::CutText kept = link::CutToCeiling(escaped, parts.external_ceiling);
    text.text = kept.text;
    text.cut = kept.cut;
    in.external_text = &text;
  }
  const auto bytes = encoder.Finish(engine_link::EncodeError(encoder, in), nullptr);
  if (encoder.failed())
    return {};
  return bytes;
}

/// The failure kept when its own encoding was refused (a defect of its
/// producer, OD-491: never an empty error): its code, its reason when the
/// code allows it, the code's arm without members, its producer.
[[nodiscard]] std::span<const std::uint8_t> EncodeKept(const link::LinkErrorIn &error) {
  link::Encoder &encoder = FailureEncoder();
  const std::string_view code = Cut(error.code, kIdentityBytes);
  link::ErrorReferenceIn reference;
  if (error.reference != nullptr) {
    reference = *error.reference;
  } else {
    const core::ErrorReference next = EngineErrorReferences().Next();
    reference.writer_epoch = next.writer_epoch;
    reference.sequence = next.sequence;
  }
  for (const bool with_reason : {true, false}) {
    encoder.Begin();
    link::LinkErrorIn kept = engine_link::CodeError(
        code,
        with_reason && link::ErrorShapeAllowed(code, error.reason, engine_link::ArmOf(code)) ? error.reason
                                                                                              : std::nullopt,
        error.producer.empty() ? kEngineProducer : Cut(error.producer, kIdentityBytes));
    kept.reference = &reference;
    const auto bytes = encoder.Finish(engine_link::EncodeError(encoder, kept), nullptr);
    if (!encoder.failed() && !bytes.empty())
      return bytes;
  }
  return {};
}

}  // namespace

TypedError TypedErrorOfCore(const core::ErrorDTO &error, const std::string_view producer_if_none) {
  link::Encoder encoder(kEncodeBytes, kEncodeOffsets, false);
  encoder.Begin();
  const auto root = core::LinkErrorOffset(encoder, error);
  const auto bytes = encoder.Finish(root, nullptr);
  if (encoder.failed() || bytes.empty())
    return TypedError::Make(error.code, std::nullopt, {.producer = producer_if_none});  // OD-491: kept by its code
  return TypedError::CopyOf(*flatbuffers::GetRoot<link::LinkError>(bytes.data()), producer_if_none);
}

TypedError TypedError::Of(const std::string_view verified_message, const link::LinkError &error) {
  TypedError out;
  out.SetOf(verified_message, error);
  return out;
}

TypedError TypedError::CopyOf(const link::LinkError &error, const std::string_view producer_if_none) {
  TypedError out;
  out.SetCopy(error, producer_if_none);
  return out;
}

void TypedError::SetCopy(const link::LinkError &error, const std::string_view producer_if_none) {
  link::Encoder &encoder = FailureEncoder();
  encoder.Begin();
  flatbuffers::Offset<link::LinkError> root;
  if (producer_if_none.empty() || !View(error.producer()).empty()) {
    root = link::Copy(encoder, error);
  } else {
    link::LinkErrorIn in;
    in.code = View(error.code());
    if (const auto reason = error.reason(); reason.has_value())
      in.reason = *reason;
    in.details.type = error.details_type();
    in.details.built = link::CopyErrorDetails(encoder, error.details_type(), error.details());
    in.producer = producer_if_none;
    link::ErrorCauseIn cause;
    if (const auto *kept = error.cause(); kept != nullptr) {
      cause.built = link::Copy(encoder, *kept);
      in.cause = &cause;
    }
    link::ExternalTextIn text;
    if (const auto *external = error.external_text(); external != nullptr) {
      text.built = link::Copy(encoder, *external);
      in.external_text = &text;
    }
    link::ErrorReferenceIn reference;
    if (const auto *given = error.reference(); given != nullptr) {
      reference.built = link::Copy(encoder, *given);
      in.reference = &reference;
    }
    root = link::Encode(encoder, in);
  }
  const auto bytes = encoder.Finish(root, nullptr);
  if (encoder.failed() || bytes.empty()) {
    clear();  // a verified error copies within the bound it came in
    return;
  }
  bytes_.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  offset_ = flatbuffers::ReadScalar<flatbuffers::uoffset_t>(bytes_.data());
}

TypedError TypedError::Encode(const link::LinkErrorIn &error, const ErrorParts &parts) {
  TypedError out;
  out.SetEncoded(error, parts);
  return out;
}

TypedError TypedError::Make(const std::string_view code, const std::optional<ErrorReason> reason,
                            const ErrorParts &parts) {
  TypedError out;
  out.SetMade(code, reason, parts);
  return out;
}

void TypedError::SetOf(const std::string_view verified_message, const link::LinkError &error) {
  bytes_.assign(verified_message);
  offset_ = static_cast<std::size_t>(reinterpret_cast<const char *>(&error) - verified_message.data());
}

void TypedError::SetEncoded(const link::LinkErrorIn &error, const ErrorParts &parts) {
  Store(EncodeFailure(error, parts), error);
}

void TypedError::Store(std::span<const std::uint8_t> bytes, const link::LinkErrorIn &error) {
  if (bytes.empty())
    bytes = EncodeKept(error);
  bytes_.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  offset_ = bytes_.empty() ? 0U : flatbuffers::ReadScalar<flatbuffers::uoffset_t>(bytes_.data());
}

void TypedError::SetMade(const std::string_view code, const std::optional<ErrorReason> reason,
                         const ErrorParts &parts) {
  // The code's own arm (none for a code without members) without members.
  SetEncoded(engine_link::CodeError(code, reason, parts.producer), parts);
}

void TypedError::SetProducer(const std::string_view producer) {
  if (empty() || this->producer() == producer)
    return;
  const link::LinkError &error = this->error();
  link::Encoder &encoder = FailureEncoder();
  encoder.Begin();
  link::LinkErrorIn in;
  in.code = code();
  in.reason = reason();
  in.producer = producer;
  in.details.type = error.details_type();
  in.details.built = link::CopyErrorDetails(encoder, error.details_type(), error.details());
  link::ErrorCauseIn cause;
  if (const auto *kept = error.cause(); kept != nullptr) {
    cause.built = link::Copy(encoder, *kept);
    in.cause = &cause;
  }
  link::ExternalTextIn text;
  if (const auto *external = error.external_text(); external != nullptr) {
    text.built = link::Copy(encoder, *external);
    in.external_text = &text;
  }
  link::ErrorReferenceIn reference;
  if (const auto *given = error.reference(); given != nullptr) {
    reference.built = link::Copy(encoder, *given);
    in.reference = &reference;
  }
  const auto bytes = encoder.Finish(link::Encode(encoder, in), nullptr);
  if (encoder.failed() || bytes.empty())
    return;  // the copy of a verified error fits the bound it came in
  bytes_.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  offset_ = flatbuffers::ReadScalar<flatbuffers::uoffset_t>(bytes_.data());
}

TypedError &TypedError::operator=(const TypedError &other) {
  if (this != &other) {
    bytes_.assign(other.bytes_);
    offset_ = other.offset_;
  }
  return *this;
}

TypedError &TypedError::operator=(TypedError &&other) noexcept {
  if (this == &other)
    return *this;
  // A buffer that holds the bytes is kept (a holder reserved at run open).
  if (bytes_.capacity() >= other.bytes_.size())
    bytes_.assign(other.bytes_);
  else
    bytes_.swap(other.bytes_);
  offset_ = other.offset_;
  other.clear();
  return *this;
}

const link::LinkError &TypedError::error() const noexcept {
  return *reinterpret_cast<const link::LinkError *>(bytes_.data() + offset_);
}

std::string_view TypedError::code() const noexcept { return empty() ? std::string_view() : View(error().code()); }

std::optional<ErrorReason> TypedError::reason() const noexcept {
  if (empty())
    return std::nullopt;
  const auto reason = error().reason();
  return reason.has_value() ? std::optional<ErrorReason>(*reason) : std::nullopt;
}

std::string_view TypedError::producer() const noexcept {
  return empty() ? std::string_view() : View(error().producer());
}

link::ErrorDetails TypedError::details_type() const noexcept {
  return empty() ? link::ErrorDetails::NONE : error().details_type();
}

const link::ErrorCause *TypedError::cause() const noexcept { return empty() ? nullptr : error().cause(); }

const link::ExternalText *TypedError::external_text() const noexcept {
  return empty() ? nullptr : error().external_text();
}

bool operator==(const TypedError &a, const TypedError &b) {
  if (a.empty() || b.empty())
    return a.empty() == b.empty();
  if (a.code() != b.code() || a.reason() != b.reason() || a.producer() != b.producer() ||
      a.details_type() != b.details_type())
    return false;
  const auto *ta = reinterpret_cast<const flatbuffers::Table *>(&a.error());
  const auto *tb = reinterpret_cast<const flatbuffers::Table *>(&b.error());
  return link::schema_json::CanonicalJson(ta, LinkErrorTable()) ==
         link::schema_json::CanonicalJson(tb, LinkErrorTable());
}

Object PresentedDetails(const TypedError &error) {
  if (error.empty())
    return {};
  const CanonicalValue json = link::schema_json::ToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table *>(&error.error()), LinkErrorTable());
  const CanonicalValue *details = json.is_object() ? FindMember(json.as_object(), "details") : nullptr;
  if (details == nullptr || !details->is_object())
    return {};
  Object out = details->as_object();
  std::erase_if(out, [](const auto &member) { return member.first == "mock_simulation"; });
  return out;
}

CanonicalValue ErrorValue(const TypedError &error) {
  if (error.empty())
    return CanonicalValue();
  return link::schema_json::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&error.error()),
                                             LinkErrorTable());
}

std::string ErrorJson(const TypedError &error) {
  if (error.empty())
    return {};
  return link::schema_json::CanonicalJson(reinterpret_cast<const flatbuffers::Table *>(&error.error()),
                                          LinkErrorTable());
}

}  // namespace manyforge::program_engine
