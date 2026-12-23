#pragma once

// The Manager's typed errors as they leave it (OD-547 (1), (2)): every error
// the Manager sends (an L2 refusal, a command reply's error, a scene commit's
// error) is recorded whole once, in the Manager's one History record of it,
// under a reference (the Manager's start id as writer epoch, a sequence from
// 1); the carried copy is lean (core::LinkErrorOffset) and names that
// reference. An error that already names a reference (a peer's, recorded by
// that peer) passes through unrecorded. Cold path only: an error allocates
// its encoder and its record.

#include "manager_link_error_internal.hpp"
#include "manyforge_headless/event_historian.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/link_error_encode.hpp>
#include <manyforge_deployment/program_reference_diagnostics.hpp>
#include <manyforge_link_schema/document_converter.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::headless::detail {

/// What the Manager answered: an engine request (L2: its id, element and
/// command), or a one-shot command client's (M3: its command once decoded, no
/// request id). For a failure of the Manager's own that answers no request,
/// what it concerns: the component, a gripper's command target, the process.
struct RefusedRequest {
  std::optional<std::uint64_t> request_id{};
  std::string_view element{};
  std::string_view command{};
  std::string_view component_id{};
  std::string_view command_target_id{};
  std::optional<std::int64_t> pid{};
};

/// `code` answers the state read `command` with "nothing applied": an empty
/// or not yet active cell, or an applied Deployment without a Program. That
/// is the state the reader asked for; what the Apply did is its own record.
[[nodiscard]] constexpr bool IsNothingAppliedAnswer(const std::string_view command,
                                                    const std::string_view code) noexcept {
  return (command == "applied_selection" || command == "applied_status" ||
          command == "committed_activation") &&
         (code == "program_applied_selection_not_found" ||
          code == "program_applied_selection_not_active" || code == "program_not_selected");
}

/// `error` lean (core::LinkErrorOffset) as the L2 result frame answering
/// `request_id`, written into `encoder` (bounded by the link's answer bound).
/// A member past its schema capacity is a producer defect: the profile's
/// `frame_too_large_code`, as every refusal of the receiver (OD-499 (50),
/// C21).
[[nodiscard]] inline std::string EncodeL2Refusal(link::Encoder &encoder,
                                                 const std::uint64_t request_id,
                                                 const core::ErrorDTO &error) {
  encoder.Begin();
  link::LinkErrorIn in;
  in.built = core::LinkErrorOffset(encoder, error);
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

/// The Manager's refusal of its own L2 reply that the link's schema refused
/// (OD-493 G-cat2); the caller keeps it whole (ManagerErrorWriter::Keep,
/// OD-547 (1)). A shape the schema does not have (a defect between the
/// Manager's producer and the schema): `manager_command_rejected`; past a
/// bound (a member's capacity or the frame's bytes):
/// `manager_command_response_oversized`, `member_over_capacity`. The
/// converter's path and problem (typed, no text, C19) are the shape defect's
/// details.
[[nodiscard]] inline core::ErrorDTO SchemaRefusedReplyError(
    const link::document::DocumentRefusal &refusal, const std::string_view producer) {
  if (refusal.error != link::document::DocumentError::kShape) {
    // `manager_command_response_oversized` has no details arm: no path carried.
    auto error = core::MakeError("manager_command_response_oversized",
                                 link::ErrorReason::member_over_capacity);
    error.producer = std::string(producer);
    return error;
  }
  return core::ProblemError(refusal.path, refusal.problem)
      .AsError<link::ErrorDetailsComponentActionT>("manager_command_rejected", std::nullopt, producer);
}

/// OD-547 (1), OD-491: the one History record of an error the Manager (or,
/// for its refusals on L3, the model receiver) sends, by `component`, the
/// process that produced it (`manyforge.manager`, `manyforge.model_receiver`):
/// the request answered and the typed error whole, with the error's
/// reference as the record's top-level `error_reference` (the History key,
/// core::ErrorReferenceText) when the error has one. An engine request's
/// record is `engine_request_refused`, a one-shot command's
/// `manager_command_refused`, unless `event_type` names another (an Apply's
/// terminal failure: `apply_terminal_failure`). `whole_external_text`: the error's external
/// text as it entered, before its entry cut (empty: the error's own text).
/// The record keeps it up to History's record ceiling
/// (kMaximumHistorianPayloadBytes); past it the text is cut at a UTF-8
/// boundary and marked. Its `event_id` is minted here, before it is written
/// behind (AsyncEventHistorian::TryEnqueue). Cold path; allocates.
[[nodiscard]] inline HistorianEvent LinkRefusalRecord(
    std::string component, const core::ErrorDTO &error,
    const std::string_view whole_external_text, const RefusedRequest &request,
    const std::int64_t occurred_at_ns, const std::int64_t occurred_at_utc_ns,
    const std::string_view event_type = {}) {
  using content_identity::CanonicalValue;
  core::ErrorDTO recorded = error;
  if (recorded.external_text != nullptr && !whole_external_text.empty()) {
    // The whole text, made valid as where outside text enters (OD-552), so
    // the record's canonical JSON never refuses it. Text from before the
    // entry cut is not cut here (cut again only past the record ceiling,
    // below); the carried copy itself keeps its mark.
    if (whole_external_text != error.external_text->text) recorded.external_text->cut = false;
    recorded.external_text->text = content_identity::utf8_nfc_escaping_invalid(whole_external_text);
  }
  const auto payload = [&recorded, &request] {
    CanonicalValue::Object members{
        {"code", CanonicalValue(std::string(recorded.code))},
        {"error", core::ErrorCanonicalValue(recorded)},
    };
    if (recorded.reference != nullptr)
      members.emplace_back("error_reference",
                           CanonicalValue(core::ErrorReferenceText(*recorded.reference)));
    if (request.request_id.has_value() || !request.command.empty())
      members.emplace_back("command", CanonicalValue(std::string(request.command)));
    if (request.request_id.has_value()) {
      members.emplace_back("element", CanonicalValue(std::string(request.element)));
      members.emplace_back("request_id",
                           CanonicalValue(static_cast<double>(*request.request_id)));
    }
    if (!request.component_id.empty())
      members.emplace_back("component_id", CanonicalValue(std::string(request.component_id)));
    if (!request.command_target_id.empty())
      members.emplace_back("command_target_id",
                           CanonicalValue(std::string(request.command_target_id)));
    if (request.pid.has_value())
      members.emplace_back("pid", CanonicalValue(static_cast<double>(*request.pid)));
    return CanonicalValue(std::move(members));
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
  return MakeHistorianEvent(std::move(component),
                            !event_type.empty()               ? std::string(event_type)
                            : request.request_id.has_value() ? "engine_request_refused"
                                                             : "manager_command_refused",
                            "ERROR", occurred_at_ns, occurred_at_utc_ns,
                            std::move(value), std::move(json));
}

/// One escaped string's most canonical-JSON bytes: its quotes and each byte
/// as a six-byte `\u00XX` escape (a control byte, the worst case).
[[nodiscard]] constexpr std::size_t WorstCaseJsonStringBytes(const link::TextCapacity capacity) noexcept {
  return 2U + 6U * static_cast<std::size_t>(capacity);
}

/// The most canonical-JSON bytes of a Manager error record besides its
/// error (LinkRefusalRecord): `{"code":S,"command":S,"element":S,"error":`,
/// `,"error_reference":"<16 hex>-<20 digits>","request_id":<number>}`, each
/// text at the identity capacity escaped at worst (S = 770 B) and the
/// request id as its longest canonical number (25 B): 8 + 770 + 11 + 770 +
/// 11 + 770 + 9 + 19 + 39 + 14 + 25 + 1 = 2447 B. A record that answers no
/// request has at most `component_id`, `command_target_id` and `pid` in their
/// place, which are shorter.
inline constexpr std::size_t kManagerErrorRecordEnvelopeJsonBytes =
    std::string_view(R"({"code":)").size() + WorstCaseJsonStringBytes(link::TextCapacity::identity) +
    std::string_view(R"(,"command":)").size() + WorstCaseJsonStringBytes(link::TextCapacity::identity) +
    std::string_view(R"(,"element":)").size() + WorstCaseJsonStringBytes(link::TextCapacity::identity) +
    std::string_view(R"(,"error":)").size() + std::string_view(R"(,"error_reference":)").size() +
    (2U + 16U + 1U + 20U) + std::string_view(R"(,"request_id":)").size() + 25U +
    std::string_view("}").size();
static_assert(kManagerErrorRecordEnvelopeJsonBytes == 2447U);

/// The most canonical-JSON bytes of one entry of the
/// `program_reference_validation_failed` arm's `diagnostics` (error_details.fbs
/// ErrorDetailsProgramArtifactDiagnosticsItem: code and location, each text at
/// its schema capacity, escaped at worst), with the comma before it:
/// `{"code":S,"location":{"node_instance_id":S,"parameter":S,"path":S}}` =
/// 8 + 770 + 13 + 19 + 770 + 13 + 770 + 8 + 1538 + 2 + 1 = 3912 B.
inline constexpr std::size_t kReferenceDiagnosticJsonBytes =
    std::string_view(R"({"code":)").size() + WorstCaseJsonStringBytes(link::TextCapacity::identity) +
    std::string_view(R"(,"location":{)").size() + std::string_view(R"("node_instance_id":)").size() +
    WorstCaseJsonStringBytes(link::TextCapacity::identity) + std::string_view(R"(,"parameter":)").size() +
    WorstCaseJsonStringBytes(link::TextCapacity::identity) + std::string_view(R"(,"path":)").size() +
    WorstCaseJsonStringBytes(link::TextCapacity::text) + std::string_view("}},").size();
static_assert(kReferenceDiagnosticJsonBytes == 3912U);

/// OD-549 (3): the most diagnostics a refused Apply's record keeps
/// (deployment::recorded_program_reference_diagnostics), N = floor((History's
/// record ceiling - the record's envelope - the lean error's bound) / one
/// entry's bound) = floor((262144 - 2447 - 60770) / 3912) = 50. The lean
/// bound (catalog::kLinkErrorMaxJsonBytes) already counts one entry, so the
/// record of N entries always fits one History record.
inline constexpr std::size_t kRecordedReferenceDiagnosticsLimit =
    deployment::kRecordedReferenceDiagnosticsLimit;
static_assert(kRecordedReferenceDiagnosticsLimit ==
              (kMaximumHistorianPayloadBytes - kManagerErrorRecordEnvelopeJsonBytes -
               link::catalog::kLinkErrorMaxJsonBytes) /
                  kReferenceDiagnosticJsonBytes);
static_assert(kRecordedReferenceDiagnosticsLimit == 50U);

/// The same refusal repeated is one episode: its first one is recorded whole,
/// the next ones are counted and carry the first one's reference, and the
/// episode ends once it did not repeat for kQuiet (or with the Manager), with
/// one `requests_rejected` record of the whole count when it repeated. "The
/// same" is the record's event type, its source (element, command, component
/// and target), the error's code and its reason; details that change from one
/// refusal to the next (ids, revisions, text) do not begin another episode.
/// One leaf lock for the table; History is written outside it. Any lane; cold
/// path.
class RefusalEpisodes final {
public:
  static constexpr std::size_t kMaximumEpisodes = 64U;
  static constexpr std::int64_t kQuietNs = 10'000'000'000;

  /// `clock_owner`: the owner of the records' clocks (`manager:<start id>`).
  explicit RefusalEpisodes(std::string clock_owner) : clock_owner_(std::move(clock_owner)) {}

  [[nodiscard]] static std::string Key(const core::ErrorDTO &error, const RefusedRequest &request,
                                       const std::string_view event_type) {
    std::string key(event_type);
    for (const auto part :
         {request.element, request.command, request.component_id, request.command_target_id})
      key.append(1U, '\n').append(part);
    key.append(1U, '\n').append(error.code).append(1U, '\n');
    if (error.reason.has_value())
      key.append(std::to_string(static_cast<std::uint64_t>(*error.reason)));
    return key;
  }

  struct Episode final {
    core::ErrorDTO first;
    std::string source;
    std::uint64_t count;
    std::int64_t last_ns;
    std::int64_t first_utc_ns;
    std::int64_t last_utc_ns;
  };

  struct Admission final {
    core::ErrorReference reference;
    /// The caller records the error under `reference`.
    bool first;
    /// Episodes this one ended, for the caller to Write.
    std::vector<Episode> ended;
  };

  /// One look under the lock: a running episode of `key` counts a repeat and
  /// names its first record; otherwise the episode begins here, under the next
  /// reference, so of two lanes with the same first refusal only one is first.
  /// The caller writes the records outside the lock and calls Abandon when
  /// History did not take the first one. A full table ends the episode that is
  /// quiet the longest.
  [[nodiscard]] Admission Admit(const std::string &key, const core::ErrorDTO &error,
                                const RefusedRequest &request, const std::string_view event_type,
                                core::ErrorReferenceSource &references,
                                const HistorianRecordTime &now) {
    const std::lock_guard lock(mutex_);
    std::vector<Episode> ended;
    if (const auto found = episodes_.find(key); found != episodes_.end()) {
      auto &episode = found->second;
      if (now.occurred_at_ns - episode.last_ns < kQuietNs) {
        ++episode.count;
        // Lanes read their time before the lock: never backwards.
        episode.last_ns = std::max(episode.last_ns, now.occurred_at_ns);
        episode.last_utc_ns = std::max(episode.last_utc_ns, now.occurred_at_utc_ns);
        return {*episode.first.reference, false, {}};
      }
      ended.push_back(std::move(episode));
      episodes_.erase(found);
    } else if (episodes_.size() >= kMaximumEpisodes) {
      const auto oldest = std::min_element(
          episodes_.begin(), episodes_.end(),
          [](const auto &a, const auto &b) { return a.second.last_ns < b.second.last_ns; });
      ended.push_back(std::move(oldest->second));
      episodes_.erase(oldest);
    }
    const auto reference = references.Next();
    Episode begun{error, std::string(request.command.empty() ? event_type : request.command), 1U,
                  now.occurred_at_ns, now.occurred_at_utc_ns, now.occurred_at_utc_ns};
    core::SetReference(begun.first, reference);
    episodes_.emplace(key, std::move(begun));
    return {reference, true, std::move(ended)};
  }

  /// History did not take the first record: its episode ends unrecorded, so
  /// the next such refusal is a first one again. (A repeat counted meanwhile
  /// names a record that is missing, as after any History loss.)
  void Abandon(const std::string &key, const core::ErrorReference &reference) {
    const std::lock_guard lock(mutex_);
    if (const auto found = episodes_.find(key);
        found != episodes_.end() &&
        found->second.first.reference->sequence == reference.sequence)
      episodes_.erase(found);
  }

  /// Ends every episode quiet since kQuietNs at `now` (`all`: every one).
  void Flush(AsyncEventHistorian &historian, const HistorianRecordTime &now,
             const bool all = false) {
    std::vector<Episode> ended;
    {
      const std::lock_guard lock(mutex_);
      for (auto episode = episodes_.begin(); episode != episodes_.end();) {
        if (!all && now.occurred_at_ns - episode->second.last_ns < kQuietNs) {
          ++episode;
          continue;
        }
        ended.push_back(std::move(episode->second));
        episode = episodes_.erase(episode);
      }
    }
    Write(ended, historian, now);
  }

  /// One count record for each of `ended` that repeated.
  void Write(const std::vector<Episode> &ended, AsyncEventHistorian &historian,
             const HistorianRecordTime &now) const {
    using content_identity::CanonicalValue;
    for (const auto &episode : ended) {
      if (episode.count < 2U) continue;  // Its one record says it all.
      static_cast<void>(historian.TryEnqueue(MakeHistorianEvent(
          "manyforge.manager", "requests_rejected", "WARN", now.occurred_at_ns,
          now.occurred_at_utc_ns,
          CanonicalValue(CanonicalValue::Object{
              {"clock_owner", CanonicalValue(clock_owner_)},
              {"count", CanonicalValue(static_cast<double>(episode.count))},
              {"first_rejection", core::ErrorCanonicalValue(episode.first)},
              {"schema_version", CanonicalValue("manyforge.requests_rejected.v1")},
              {"source", CanonicalValue(episode.source)},
              {"window_end_ns", CanonicalValue(std::to_string(episode.last_utc_ns))},
              {"window_start_ns", CanonicalValue(std::to_string(episode.first_utc_ns))},
          }))));
    }
  }

private:
  const std::string clock_owner_;
  mutable std::mutex mutex_;
  std::map<std::string, Episode> episodes_;
};

/// The Manager's writer of the errors it sends (OD-547 (1)): `Keep` records
/// an error whole once, in the Manager's History (LinkRefusalRecord), under
/// the next reference of the Manager's start (`references`: its epoch the
/// Manager's application start id, its sequence from 1), and returns the
/// copy to carry, which names that reference. An error that already names a
/// reference (a peer's, recorded by that peer) passes through; without
/// History, or when History does not take the record (its queue full or
/// closed), the error leaves without a reference. With `episodes` the same
/// refusal repeated is counted, not recorded again. Any lane; cold path.
class ManagerErrorWriter final {
public:
  ManagerErrorWriter() noexcept = default;
  ManagerErrorWriter(core::ErrorReferenceSource &references,
                     AsyncEventHistorian *const historian,
                     RefusalEpisodes *const episodes = nullptr) noexcept
      : references_(&references), historian_(historian), episodes_(episodes) {}

  [[nodiscard]] core::ErrorDTO Keep(const core::ErrorDTO &error,
                                    const RefusedRequest &request,
                                    const std::string_view event_type = {}) const {
    if (error.reference != nullptr || references_ == nullptr || historian_ == nullptr)
      return error;
    auto kept = error;
    std::string key;
    try {
      const auto time = HostHistorianRecordTime();
      if (episodes_ != nullptr) {
        key = RefusalEpisodes::Key(error, request, event_type);
        const auto admitted = episodes_->Admit(key, error, request, event_type, *references_,
                                               time);
        core::SetReference(kept, admitted.reference);
        if (!admitted.first) return kept;
        episodes_->Write(admitted.ended, *historian_, time);
      } else {
        core::SetReference(kept, references_->Next());
      }
      if (historian_->TryEnqueue(LinkRefusalRecord("manyforge.manager", kept, {}, request,
                                                   time.occurred_at_ns,
                                                   time.occurred_at_utc_ns,
                                                   event_type)))
        return kept;
    } catch (const EventHistorianError &) {
      // A closed History (the application stopping): no record to name.
    }
    if (episodes_ != nullptr && kept.reference != nullptr)
      episodes_->Abandon(key, *kept.reference);
    return error;
  }

private:
  core::ErrorReferenceSource *references_{};
  AsyncEventHistorian *historian_{};
  RefusalEpisodes *episodes_{};
};

}  // namespace manyforge::headless::detail
