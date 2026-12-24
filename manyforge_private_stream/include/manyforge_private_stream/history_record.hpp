#pragma once

// One History record as its writers send it on `manager-history.sock`, the
// Manager historian's socket in the Manager run root (S1.10b, OD-416 D4):
// the socket's name, the command version, the bounds, the record's identity
// (minted by its writer, before it is written behind) and its wire form.
// Shared by Headless (history_link.hpp, event_historian.cpp), the Manager and
// the execution host, which keeps its own free text in History (OD-501 (3),
// OD-506 (77) S1). Transport, not core: no manyforge_core.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::private_stream::history {

inline constexpr std::string_view kManagerHistorySocketName = "manager-history.sock";
inline constexpr std::string_view kHistoryCommandApiVersion = "manyforge.history_command.v2";
/// The canonical JSON ceiling of one message (P2's and P4's bound, O24).
inline constexpr std::size_t kMaximumHistoryMessageBytes = 16U * 1024U * 1024U;
/// The ceiling of one record's payload (its canonical JSON).
inline constexpr std::size_t kMaximumHistorianPayloadBytes = 256U * 1024U;
/// The raw bytes of one content segment row (an applied document's or a
/// signal recording's): 144 KiB is exactly 192 KiB of base64, so a segment
/// row with its envelope stays below the payload ceiling (OD-591 Q-3).
inline constexpr std::size_t kHistoryContentSegmentRawBytes = 144U * 1024U;
static_assert(kHistoryContentSegmentRawBytes / 3U * 4U == 192U * 1024U);

/// A record's UTC time: nanoseconds since the epoch.
[[nodiscard]] inline std::int64_t HistoryUtcNs(const std::chrono::system_clock::time_point time) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}

/// A record's `event_id` by the generic identity rule: the framed digest of
/// its component, type, severity, times and payload (`payload_json`, its
/// canonical JSON, written in as is). `occurred_at_ns` up to 2^53-1 is a
/// number (identity v1), beyond it decimal text (v2); `occurred_at_utc_ns`
/// is null (no valid UTC time) or written like every nonnegative int64.
/// Records with a dedicated identity (a model attempt, a previous-session
/// report) are minted by Headless (event_historian.cpp MakeEvent).
[[nodiscard]] inline std::string HistoryEventId(const std::string_view component,
                                                const std::string_view event_type,
                                                const std::string_view severity,
                                                const std::int64_t occurred_at_ns,
                                                const std::optional<std::int64_t> occurred_at_utc_ns,
                                                const std::string_view payload_json) {
  using content_identity::CanonicalValue;
  constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
  const bool v1 = static_cast<std::uint64_t>(occurred_at_ns) <= kMaximumSafeInteger;
  const auto json = [](CanonicalValue value) { return content_identity::canonical_json(value); };
  // RFC 8785: the members in canonical (sorted) order, the payload's own
  // canonical JSON written in without encoding it again.
  std::string identity = "{\"component\":";
  identity += json(CanonicalValue(std::string(component)));
  identity += ",\"event_type\":";
  identity += json(CanonicalValue(std::string(event_type)));
  identity += ",\"occurred_at_ns\":";
  identity += v1 ? json(CanonicalValue(static_cast<double>(occurred_at_ns)))
                 : json(CanonicalValue(std::to_string(occurred_at_ns)));
  identity += ",\"occurred_at_utc_ns\":";
  identity += json(occurred_at_utc_ns.has_value() ? content_identity::nonnegative_int64_value(*occurred_at_utc_ns)
                                                  : CanonicalValue(nullptr));
  identity += ",\"payload\":";
  identity += payload_json;
  identity += ",\"severity\":";
  identity += json(CanonicalValue(std::string(severity)));
  identity += '}';
  const auto digest =
      content_identity::framed_sha256_of_canonical_json("manyforge-historian-event", v1 ? "v1" : "v2", identity);
  return "event-" + digest.substr(7U, 32U);
}

/// One record's wire form (`writes` and `append`): integers that may pass
/// 2^53 travel as decimal text; `occurred_at_utc_ns` is null when the record
/// has no valid UTC time.
[[nodiscard]] inline content_identity::CanonicalValue
HistoryEventWireValue(std::string event_id, std::string component, std::string event_type,
                      std::string severity, const std::int64_t occurred_at_ns,
                      const std::optional<std::int64_t> occurred_at_utc_ns,
                      content_identity::CanonicalValue payload) {
  using content_identity::CanonicalValue;
  return CanonicalValue(CanonicalValue::Object{
      {"component", CanonicalValue(std::move(component))},
      {"event_id", CanonicalValue(std::move(event_id))},
      {"event_type", CanonicalValue(std::move(event_type))},
      {"occurred_at_ns", CanonicalValue(std::to_string(occurred_at_ns))},
      {"occurred_at_utc_ns", occurred_at_utc_ns.has_value() ? CanonicalValue(std::to_string(*occurred_at_utc_ns))
                                                           : CanonicalValue(nullptr)},
      {"payload", std::move(payload)},
      {"severity", CanonicalValue(std::move(severity))}});
}

/// The `writes` command's opening request: after it, each message on the
/// kept connection is {"event": <wire>}, taken by the Manager's historian
/// queue (written behind; no replies).
[[nodiscard]] inline content_identity::CanonicalValue HistoryWritesRequest() {
  using content_identity::CanonicalValue;
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue(std::string(kHistoryCommandApiVersion))},
      {"command", CanonicalValue("writes")}});
}

}  // namespace manyforge::private_stream::history
