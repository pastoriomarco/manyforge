#include "manyforge_program_engine/types.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <flatbuffers/flatbuffers.h>

#include <limits>
#include <vector>

namespace manyforge::program_engine {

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

namespace {

using Object = CanonicalValue::Object;

/// The bytes one engine failure may take: the largest link answer a
/// LinkError travels in (engine_link's cold encoders use the same bounds).
/// Owed: catalog::kLinkErrorMaxWireBytes (S0c), the LinkError's own bound.
constexpr std::size_t kEncodeBytes = link::catalog::kL2FrameAnswerBytes;
constexpr std::size_t kEncodeOffsets = link::catalog::kL2FrameAnswerOffsets;

/// This thread's encoder for the engine's own failures: a cold encoder,
/// its buffer kept from one failure to the next (Encoder::Begin).
// LinkError's text capacities (error_details.fbs LinkError: code and producer
// "identity", message "message").
constexpr std::size_t kIdentityBytes = static_cast<std::size_t>(link::TextCapacity::identity);
constexpr std::size_t kMessageBytes = static_cast<std::size_t>(link::TextCapacity::message);

/// `text` cut to at most `limit` bytes, at a UTF-8 character boundary.
[[nodiscard]] std::string_view Cut(const std::string_view text, const std::size_t limit) noexcept {
  if (text.size() <= limit)
    return text;
  std::size_t end = limit;
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U)
    --end;
  return text.substr(0U, end);
}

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

[[nodiscard]] std::string TextOf(const CanonicalValue *value) {
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

[[nodiscard]] std::string Head(const std::string &text, const std::size_t limit) {
  return text.size() > limit ? text.substr(0U, limit) : text;
}

/// Python's `repr` of a short text, as describe_owner_failure prints it.
[[nodiscard]] std::string Repr(const std::string &text) {
  const char quote = text.find('\'') != std::string::npos && text.find('"') == std::string::npos ? '"' : '\'';
  std::string out(1U, quote);
  for (const char c : text) {
    if (c == '\\' || c == quote)
      out.push_back('\\');
    out.push_back(c);
  }
  out.push_back(quote);
  return out;
}

}  // namespace

TypedError TypedError::Of(const std::string_view verified_message, const link::LinkError &error) {
  TypedError out;
  out.SetOf(verified_message, error);
  return out;
}

TypedError TypedError::Encode(const link::LinkErrorIn &error) {
  TypedError out;
  out.SetEncoded(error);
  return out;
}

TypedError TypedError::Plain(const std::string_view code, const std::string_view message,
                             const std::string_view producer,
                             const link::Seq<link::ExecutionErrorDetailEntryIn> members) {
  const engine_link::PlainError plain(code, message, producer, members);
  return Encode(plain.in());
}

TypedError TypedError::OfExecutionError(const link::ExecutionError &error) {
  namespace sj = link::schema_json;
  static const int execution_error = sj::TableIndex("ExecutionError");
  // The two unions name the same codes' details by the same JSON (the
  // `code` discriminator): the canonical JSON of the owner's error read as
  // a LinkError keeps each member typed.
  CanonicalValue json = sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&error), execution_error);
  Object object = json.is_object() ? json.as_object() : Object{};
  if (FindMember(object, "producer") == nullptr)
    object.emplace_back("producer", CanonicalValue(std::string()));
  const std::string code = TextOf(FindMember(object, "code"));
  const std::string message = TextOf(FindMember(object, "message"));
  const std::string producer = TextOf(FindMember(object, "producer"));
  flatbuffers::FlatBufferBuilder builder;
  try {
    builder.Finish(flatbuffers::Offset<link::LinkError>(
        sj::FromCanonicalValue(builder, LinkErrorTable(), CanonicalValue(object)).o));
    const std::string_view bytes(reinterpret_cast<const char *>(builder.GetBufferPointer()), builder.GetSize());
    return Of(bytes, *flatbuffers::GetRoot<link::LinkError>(builder.GetBufferPointer()));
  } catch (const sj::SchemaJsonError &) {
    // A details shape the LinkError arm of the code reads otherwise: every
    // member kept, as text, in the fallback arm (OD-491: nothing dropped;
    // over the arm's bound the encoder keeps code and message, marked cut).
  }
  std::vector<std::string> texts;
  const CanonicalValue *details = FindMember(object, "details");
  if (details != nullptr && details->is_object()) {
    texts.reserve(2U * details->as_object().size());
    for (const auto &[name, value] : details->as_object()) {
      texts.push_back(name);
      texts.push_back(value.is_string() ? value.as_string() : content_identity::canonical_json(value));
    }
  }
  std::vector<link::ExecutionErrorDetailEntryIn> members;
  members.reserve(texts.size() / 2U);
  for (std::size_t i = 0U; i + 1U < texts.size(); i += 2U)
    members.push_back(link::ExecutionErrorDetailEntryIn{texts[i], texts[i + 1U]});
  return Plain(code, message, producer, link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()});
}

void TypedError::SetOf(const std::string_view verified_message, const link::LinkError &error) {
  bytes_.assign(verified_message);
  offset_ = static_cast<std::size_t>(reinterpret_cast<const char *>(&error) - verified_message.data());
}

void TypedError::SetEncoded(const link::LinkErrorIn &error) {
  link::Encoder &encoder = FailureEncoder();
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, error), nullptr);
  if (encoder.failed() || bytes.empty()) {
    // A required member left out (a defect) or a text over its schema
    // capacity: keep the failure itself, its details and texts cut to their
    // capacities and marked (OD-491), never an empty error.
    const engine_link::PlainError plain(Cut(error.code, kIdentityBytes), Cut(error.message, kMessageBytes),
                                        Cut(error.producer, kIdentityBytes));
    link::LinkErrorIn kept = plain.in();
    kept.truncated = true;
    encoder.Begin();
    const auto fallback = encoder.Finish(link::Encode(encoder, kept), nullptr);
    bytes_.assign(reinterpret_cast<const char *>(fallback.data()), fallback.size());
    offset_ = flatbuffers::ReadScalar<flatbuffers::uoffset_t>(bytes_.data());
    return;
  }
  bytes_.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  offset_ = flatbuffers::ReadScalar<flatbuffers::uoffset_t>(bytes_.data());
}

void TypedError::ClearProducer() {
  if (empty() || producer().empty())
    return;
  const link::LinkError &error = this->error();
  link::Encoder &encoder = FailureEncoder();
  encoder.Begin();
  link::LinkErrorIn in;
  in.code = code();
  in.message = message();
  if (const auto truncated = error.truncated(); truncated.has_value())
    in.truncated = *truncated;
  // OD-501 (3): the History record that keeps the whole text.
  if (const auto *kept = error.history_event_id(); kept != nullptr)
    in.history_event_id = kept->string_view();
  in.details.type = error.details_type();
  in.details.built = link::CopyHistErrorDetails(encoder, error.details_type(), error.details());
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

std::string_view TypedError::message() const noexcept {
  return empty() ? std::string_view() : View(error().message());
}

std::string_view TypedError::producer() const noexcept {
  return empty() ? std::string_view() : View(error().producer());
}

link::HistErrorDetails TypedError::details_type() const noexcept {
  return empty() ? link::HistErrorDetails::NONE : error().details_type();
}

bool operator==(const TypedError &a, const TypedError &b) {
  if (a.empty() || b.empty())
    return a.empty() == b.empty();
  if (a.code() != b.code() || a.message() != b.message() || a.producer() != b.producer() ||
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

std::string PresentedMessage(const TypedError &error) {
  if (error.producer().empty())
    return std::string(error.message());
  return DescribeOwnerFailure(std::string(error.message()), PresentedDetails(error));
}

std::string DescribeOwnerFailure(const std::string &message, const Object &details) {
  // orchestration_ports.py `describe_owner_failure`: the structured cause
  // (`reason`) and a failed reference named once in the human message,
  // bounded as production_ports.py `_owner_failure_message` bounds it.
  std::vector<std::string> notes;
  const std::string reason = TextOf(FindMember(details, "reason"));
  if (!reason.empty() && message.find(reason) == std::string::npos)
    notes.push_back(Head(reason, 256U));
  const std::string reference_type = TextOf(FindMember(details, "reference_type"));
  if (!reference_type.empty()) {
    std::string reference = Head(reference_type, 64U);
    if (const std::string id = TextOf(FindMember(details, "reference_id")); !id.empty())
      reference += " " + Repr(Head(id, 256U));
    if (const CanonicalValue *direct = FindMember(details, "reference"); direct != nullptr && direct->is_object()) {
      std::vector<std::string> values;
      for (const char *key : {"component_id", "command_target_id", "signal_name", "frame_id", "collision_body_id"}) {
        const std::string value = TextOf(direct->find_object_member(key));
        if (!value.empty() && value.size() <= (std::string_view(key) == "signal_name" ? 512U : 128U))
          values.push_back(std::string(key) + "=" + Repr(value));
      }
      for (std::size_t i = 0U; i < values.size(); ++i)
        reference += (i == 0U ? " " : ", ") + values[i];
    }
    if (const std::string component = TextOf(FindMember(details, "component_id")); !component.empty())
      reference += " of component " + Repr(Head(component, 256U));
    notes.push_back("reference " + reference);
  }
  std::string described = message;
  if (!notes.empty()) {
    described += " (";
    for (std::size_t i = 0U; i < notes.size(); ++i)
      described += (i == 0U ? "" : "; ") + notes[i];
    described += ")";
  }
  return Head(described, 1024U);
}

}  // namespace manyforge::program_engine
