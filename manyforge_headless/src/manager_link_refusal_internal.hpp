#pragma once

// The Manager's typed refusal on the engine link (L2): one typed error (code,
// reason, details arm, producer, cause, external text) as the link's result
// frame, and, when its external text did not fit the link, the Manager's one
// History record of that refusal, whose id the wire copy names (OD-501 (3),
// OD-516 (3.5)). Cold path only: a refusal allocates its encoder and, when the
// text was cut, its record.

#include "manager_link_error_internal.hpp"
#include "manyforge_headless/event_historian.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless::detail {

/// What the Manager answered and to which engine request.
struct RefusedRequest {
  std::uint64_t request_id{};
  std::string_view element;
  std::string_view command;
};

/// `error` whole as the L2 result frame answering `request_id`, written into
/// `encoder` (bounded by the link's answer bound). A member past its schema
/// capacity is a producer defect: the profile's `frame_too_large_code`, as
/// every refusal of the receiver (OD-499 (50), C21).
[[nodiscard]] inline std::string EncodeL2Refusal(link::Encoder &encoder,
                                                 const std::uint64_t request_id,
                                                 const core::ErrorDTO &error) {
  encoder.Begin();
  link::LinkErrorIn in;
  in.built = encoder.Adopt(link::LinkError::Pack(encoder.builder(), &error));
  link::L2ResultFrameIn frame;
  frame.request_id = request_id;
  frame.error = &in;
  link::L2FrameIn root;
  root.message = {link::L2Message::result, &frame};
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L2FrameIdentifier());
  if (encoder.failed() || bytes.empty())
    return engine_link::EncodeReceiverRefusal(
        engine_link::kManagerReceiver, request_id,
        engine_link::CodeError(engine_link::kManagerReceiver.frame_too_large_code,
                               link::ErrorReason::member_over_capacity,
                               engine_link::kManagerReceiver.producer));
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

/// OD-501 (3), OD-491: the one History record of a refusal, by `component`,
/// the process that refused (`manyforge.manager`; `manyforge.model_receiver`
/// for the model receiver's refusals on L3): the refused request and the
/// typed error whole. `whole_external_text`: the error's external text as it
/// entered the Manager, before the link cut it (empty: the error's own text).
/// The record keeps it up to History's record ceiling
/// (kMaximumHistorianPayloadBytes); past it the text is cut at a UTF-8
/// boundary and marked. Its `event_id` is minted here, before it is written
/// behind (AsyncEventHistorian::TryEnqueue). Cold path; allocates.
[[nodiscard]] inline HistorianEvent LinkRefusalRecord(
    std::string component, const core::ErrorDTO &error,
    const std::string_view whole_external_text, const RefusedRequest &request,
    const std::int64_t occurred_at_ns, std::string occurred_at_wall) {
  using content_identity::CanonicalValue;
  core::ErrorDTO recorded = error;
  if (recorded.external_text != nullptr && !whole_external_text.empty()) {
    // The whole text, made valid as where outside text enters (OD-552), so
    // the record's canonical JSON never refuses it. Text from before the
    // link's cut is not cut here (cut again only past the record ceiling,
    // below); the carried copy itself keeps its mark.
    if (whole_external_text != error.external_text->text) recorded.external_text->cut = false;
    recorded.external_text->text = content_identity::utf8_nfc_escaping_invalid(whole_external_text);
  }
  const auto payload = [&recorded, &request] {
    return CanonicalValue(CanonicalValue::Object{
        {"code", CanonicalValue(std::string(recorded.code))},
        {"command", CanonicalValue(std::string(request.command))},
        {"element", CanonicalValue(std::string(request.element))},
        {"error", core::ErrorCanonicalValue(recorded)},
        {"request_id", CanonicalValue(static_cast<double>(request.request_id))},
    });
  };
  auto value = payload();
  auto json = content_identity::canonical_json(value);
  // Each pass shortens the kept text by the overshoot (its JSON form is at
  // least as long as its bytes), so the loop ends within one pass.
  while (json.size() > kMaximumHistorianPayloadBytes && recorded.external_text != nullptr &&
         !recorded.external_text->text.empty()) {
    const std::size_t over = json.size() - kMaximumHistorianPayloadBytes;
    auto &text = recorded.external_text->text;
    const auto kept =
        link::CutToCeiling(text, text.size() > over ? text.size() - over : 0U);
    text = std::string(kept.text);
    recorded.external_text->cut = true;
    value = payload();
    json = content_identity::canonical_json(value);
  }
  return MakeHistorianEvent(std::move(component), "engine_request_refused", "ERROR",
                            occurred_at_ns, std::move(occurred_at_wall), std::move(value),
                            std::move(json));
}

}  // namespace manyforge::headless::detail
