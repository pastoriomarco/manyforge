#pragma once

// The Manager's typed refusal on the engine link (L2): one Manager error
// (code, message, string details, producer) as error_details.fbs LinkError,
// its external text cut where it enters (OD-499 (50)); a cut error's whole
// text is kept in the Manager's one History record of that refusal, whose
// id the wire copy carries (OD-501 (3)). Cold path only.

#include "manyforge_headless/event_historian.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_link_schema/error_details_encode.generated.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::headless::detail {

/// One typed error (code, message, its string details, producer) as the
/// link's typed LinkError (error_details.fbs, decision 8): the details arm
/// of its code (`authoring_not_ready`, the only Manager code with a table
/// of its own), the fallback arm's text members for every other code.
/// `in` points into this object (neither copied nor moved).
///
/// The texts enter the link here (an exception's text, a peer's message
/// or detail): each is cut to its schema capacity (common.fbs
/// TextCapacity: identity 128 B, detail value 256 B, message 1 KiB; at
/// most kMaximumRefusalDetails members) at a UTF-8 boundary and the error
/// marked `truncated` (OD-498 (e), OD-499 (50)), so the refusal always
/// encodes. Memory only: views into the caller's text.
struct LinkRefusal {
  static constexpr std::size_t kIdentityBytes =
      static_cast<std::size_t>(link::TextCapacity::identity);
  static constexpr std::size_t kTextBytes = static_cast<std::size_t>(link::TextCapacity::text);
  static constexpr std::size_t kMessageBytes =
      static_cast<std::size_t>(link::TextCapacity::message);
  /// error_details.fbs HistErrorDetailsFallback.rest_members capacity.
  static constexpr std::size_t kMaximumRefusalDetails = 64U;

  LinkRefusal(const std::string_view code, const std::string_view message,
              const std::map<std::string, std::string> &details,
              const std::string_view producer) {
    std::map<std::string_view, std::string_view> text;
    for (const auto &[key, value] : details) {
      if (text.size() == kMaximumRefusalDetails) {
        cut_ = true;
        break;
      }
      text.emplace(Cut(key, kIdentityBytes), Cut(value, kTextBytes));
    }
    in.code = Cut(code, kIdentityBytes);
    in.message = Cut(message, kMessageBytes);
    in.producer = Cut(producer, kIdentityBytes);
    // authoring_not_ready has its own shape: the Kernel's admission
    // generation is its decimal text (kernel_cell_admission_owner.cpp).
    const bool authoring_not_ready = code == "authoring_not_ready";
    if (authoring_not_ready) {
      if (const auto at = text.find("admission_generation"); at != text.end()) {
        generation.value = at->second;
        not_ready.admission_generation = {
            link::HistErrorDetailsAuthoringNotReadyAdmissionGenerationValue::string_value,
            &generation};
        text.erase(at);
      }
    }
    members.reserve(text.size());
    for (const auto &[key, value] : text) members.push_back({key, value});
    if (authoring_not_ready) {
      if (!members.empty())
        not_ready.rest_members =
            link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()};
      in.details = {link::HistErrorDetails::authoring_not_ready, &not_ready};
    } else {
      if (!members.empty())
        fallback.rest_members =
            link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()};
      in.details = {link::HistErrorDetails::fallback, &fallback};
    }
    if (cut_) in.truncated = true;
  }
  LinkRefusal(const LinkRefusal &) = delete;
  LinkRefusal &operator=(const LinkRefusal &) = delete;

  /// `text` cut to at most `limit` bytes at a UTF-8 character boundary
  /// (a cut marks the error).
  [[nodiscard]] std::string_view Cut(const std::string_view text,
                                     const std::size_t limit) noexcept {
    if (text.size() <= limit) return text;
    cut_ = true;
    return Utf8Prefix(text, limit);
  }

  /// The longest prefix of `text` within `limit` bytes that ends at a UTF-8
  /// character boundary.
  [[nodiscard]] static std::string_view Utf8Prefix(const std::string_view text,
                                                   const std::size_t limit) noexcept {
    if (text.size() <= limit) return text;
    std::size_t end = limit;
    while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) --end;
    return text.substr(0U, end);
  }

  /// OD-501 (3): the wire copy names the History record (`event_id`) that
  /// keeps the whole text (LinkError.history_event_id).
  void KeptIn(std::string event_id) {
    history_event_id_ = std::move(event_id);
    in.history_event_id = history_event_id_;
  }

  bool cut_{false};
  std::string history_event_id_;
  link::LinkErrorIn in;
  link::HistTextValueIdentityIn generation;
  link::HistErrorDetailsAuthoringNotReadyIn not_ready;
  std::vector<link::ExecutionErrorDetailEntryIn> members;
  link::HistErrorDetailsFallbackIn fallback;
};

/// What the Manager answered and to which engine request.
struct RefusedRequest {
  std::uint64_t request_id{};
  std::string_view element;
  std::string_view command;
};

/// OD-501 (3), OD-491: the one History record of a refusal whose text the
/// wire copy cuts (LinkRefusal::cut_), by `component`, the process that
/// refused (`manyforge.manager`; `manyforge.model_receiver` for the model
/// receiver's refusals on L3, OD-506 (77) S2): the error's code, producer, whole
/// message and whole details (the free text kept inline where it entered
/// the Manager), and the request it answers. The whole text is kept up to
/// History's record ceiling (kMaximumHistorianPayloadBytes): past it, the
/// longest texts are cut to fit at a UTF-8 boundary and the record is
/// marked `truncated`. Its `event_id` is minted here, before it is written
/// behind (AsyncEventHistorian::TryEnqueue). Cold path; allocates.
[[nodiscard]] inline HistorianEvent
LinkRefusalRecord(std::string component, const std::string_view code, const std::string_view message,
                  const std::map<std::string, std::string> &details,
                  const std::string_view producer, const RefusedRequest &request,
                  const std::int64_t occurred_at_ns, std::string occurred_at_wall) {
  using content_identity::CanonicalValue;
  // The free texts: [0] the message, then the details' values (key order).
  std::vector<std::string_view> texts;
  texts.reserve(details.size() + 1U);
  texts.push_back(message);
  for (const auto &[key, value] : details) texts.push_back(value);
  bool truncated = false;
  const auto payload = [&] {
    CanonicalValue::Object members;
    std::size_t at = 1U;
    for (const auto &[key, value] : details)
      members.emplace_back(key, CanonicalValue(std::string(texts[at++])));
    CanonicalValue::Object record{
        {"code", CanonicalValue(std::string(code))},
        {"command", CanonicalValue(std::string(request.command))},
        {"details", CanonicalValue(std::move(members))},
        {"element", CanonicalValue(std::string(request.element))},
        {"message", CanonicalValue(std::string(texts.front()))},
        {"producer", CanonicalValue(std::string(producer))},
        {"request_id", CanonicalValue(static_cast<double>(request.request_id))},
    };
    if (truncated) record.emplace_back("truncated", CanonicalValue(true));
    return CanonicalValue(std::move(record));
  };
  auto value = payload();
  auto json = content_identity::canonical_json(value);
  // Each pass shortens the longest text by the overshoot (its JSON form is
  // at least as long as its bytes), so the loop ends within one pass per
  // text.
  while (json.size() > kMaximumHistorianPayloadBytes) {
    const std::size_t over = json.size() - kMaximumHistorianPayloadBytes;
    auto &longest = *std::max_element(
        texts.begin(), texts.end(),
        [](const std::string_view a, const std::string_view b) { return a.size() < b.size(); });
    if (longest.empty()) break;  // no text left to cut: MakeHistorianEvent refuses it
    longest = LinkRefusal::Utf8Prefix(longest, longest.size() > over ? longest.size() - over : 0U);
    truncated = true;
    value = payload();
    json = content_identity::canonical_json(value);
  }
  return MakeHistorianEvent(std::move(component), "engine_request_refused", "ERROR",
                            occurred_at_ns, std::move(occurred_at_wall), std::move(value),
                            std::move(json));
}

}  // namespace manyforge::headless::detail
