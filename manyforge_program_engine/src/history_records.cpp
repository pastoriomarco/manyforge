#include "manyforge_program_engine/history_records.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <exception>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace lk = ::manyforge::link;
using Object = CanonicalValue::Object;

/// The input views' storage on the encoding thread: bump-allocated, reset
/// per frame, its blocks kept (a frame allocates nothing once the blocks
/// reached the largest frame's size).
class Arena {
 public:
  void Reset() noexcept {
    current_ = 0U;
    used_ = 0U;
  }
  template <class T>
  [[nodiscard]] T *Make(const std::size_t count) {
    static_assert(std::is_trivially_destructible_v<T>);
    std::byte *const at = Take(count * sizeof(T), alignof(T));
    for (std::size_t i = 0U; i < count; ++i)
      ::new (static_cast<void *>(at + i * sizeof(T))) T{};
    return std::launder(reinterpret_cast<T *>(at));
  }
  [[nodiscard]] std::string_view Copy(const std::string_view text) {
    if (text.empty())
      return {};
    char *const at = reinterpret_cast<char *>(Take(text.size(), 1U));
    std::copy(text.begin(), text.end(), at);
    return {at, text.size()};
  }
  /// Decimal text (today's `std::to_string` of a time).
  [[nodiscard]] std::string_view Decimal(const std::int64_t value) {
    std::array<char, 24> digits{};
    const char *const end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
    return Copy(std::string_view(digits.data(), static_cast<std::size_t>(end - digits.data())));
  }

 private:
  static constexpr std::size_t kBlockBytes = 64U * 1024U;
  struct Block {
    std::unique_ptr<std::byte[]> bytes;
    std::size_t size{0U};
  };
  [[nodiscard]] std::byte *Take(const std::size_t bytes, const std::size_t align) {
    for (;;) {
      if (current_ < blocks_.size()) {
        Block &block = blocks_[current_];
        const std::size_t at = (used_ + align - 1U) & ~(align - 1U);
        if (at <= block.size && bytes <= block.size - at) {
          used_ = at + bytes;
          return block.bytes.get() + at;
        }
        ++current_;
        used_ = 0U;
        continue;
      }
      const std::size_t size = std::max(kBlockBytes, bytes);
      blocks_.push_back(Block{std::make_unique_for_overwrite<std::byte[]>(size), size});
    }
  }
  std::vector<Block> blocks_;
  std::size_t current_{0U};
  std::size_t used_{0U};
};

/// One frame's input views.
struct Build {
  explicit Build(Arena &storage) : arena(storage) {}
  Arena &arena;
};

constexpr double kMaximumSafeInteger = 9007199254740991.0;
/// models.py MAX_IDENTITY_BYTES.
constexpr std::size_t kMaximumIdentityBytes = 256U;
/// runtime.py `_record_reset`: a Reset outcome keeps 2 KiB of each text.
constexpr std::size_t kAttemptMessageBytes = 2048U;

[[nodiscard]] bool Identity(const std::string_view text) {
  return !text.empty() && text.size() <= kMaximumIdentityBytes && content_identity::is_utf8_nfc(text);
}

[[nodiscard]] bool RunNumber(const std::uint64_t value) {
  return value >= 1U && static_cast<double>(value) <= kMaximumSafeInteger;
}

[[nodiscard]] bool StartId(const std::string &text) {
  return text.size() == 16U && std::all_of(text.begin(), text.end(), [](const char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

[[nodiscard]] bool SafeCount(const std::uint64_t value) {
  return static_cast<double>(value) <= kMaximumSafeInteger;
}

[[nodiscard]] bool ErrorCode(const TypedError &error) { return Identity(error.code()); }

/// The first `limit` bytes of `text`, without a cut character.
[[nodiscard]] std::string Cut(std::string text, const std::size_t limit) {
  if (text.size() <= limit)
    return text;
  text.resize(limit);
  while (!text.empty() && !content_identity::is_utf8_nfc(text))
    text.pop_back();
  return text;
}

/// The enum value named `text` among flatc's EnumNames (a C++ keyword's
/// trailing `_` left out); nullopt when none is.
template <class E>
[[nodiscard]] std::optional<E> Named(const std::string_view text, const char *const *names) {
  for (std::size_t i = 0U; names[i] != nullptr; ++i) {
    std::string_view name(names[i]);
    if (name.size() > 1U && name.back() == '_')
      name.remove_suffix(1U);
    if (!name.empty() && name == text)
      return static_cast<E>(i);
  }
  return std::nullopt;
}

/// WallTime into `out` (its length).
std::size_t FormatWall(const std::int64_t utc_ns, std::array<char, 64> &out) {
  const std::int64_t seconds = utc_ns >= 0 ? utc_ns / 1'000'000'000 : (utc_ns - 999'999'999) / 1'000'000'000;
  const std::int64_t micros = (utc_ns - seconds * 1'000'000'000) / 1000;
  const std::time_t time = static_cast<std::time_t>(seconds);
  std::tm parts{};
  ::gmtime_r(&time, &parts);
  std::size_t size = std::strftime(out.data(), 40U, "%Y-%m-%dT%H:%M:%S", &parts);
  if (micros != 0)
    size += static_cast<std::size_t>(
        std::snprintf(out.data() + size, out.size() - size, ".%06lld", static_cast<long long>(micros)));
  constexpr std::string_view kZone = "+00:00";
  std::copy(kZone.begin(), kZone.end(), out.data() + size);
  return size + kZone.size();
}

// ---------------------------------------------------------------------------
// The stored canonical form's size (RFC 8785, content_identity
// canonical_json), counted from the typed facts: the count records' split
// and the 255 KiB bound of the count and flight-recorder records.
// ---------------------------------------------------------------------------

/// A JSON string: its quotes and escaped bytes (canonical_value.cpp
/// append_escaped_string).
[[nodiscard]] std::size_t TextBytes(const std::string_view text) {
  std::size_t size = 2U;
  for (const unsigned char byte : text) {
    if (byte == 0x08 || byte == 0x09 || byte == 0x0a || byte == 0x0c || byte == 0x0d || byte == '"' || byte == '\\')
      size += 2U;
    else if (byte <= 0x1fU)
      size += 6U;
    else
      size += 1U;
  }
  return size;
}
/// A safe integer as a JSON number.
[[nodiscard]] std::size_t CountBytes(std::uint64_t value) {
  std::size_t digits = 1U;
  while (value >= 10U) {
    value /= 10U;
    ++digits;
  }
  return digits;
}
/// Decimal text of a time as a JSON string.
[[nodiscard]] std::size_t DecimalTextBytes(const std::int64_t value) {
  std::array<char, 24> digits{};
  return 2U + static_cast<std::size_t>(std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr -
                                       digits.data());
}
[[nodiscard]] std::size_t WallTextBytes(const std::int64_t utc_ns) {
  std::array<char, 64> wall{};
  return 2U + FormatWall(utc_ns, wall);
}
/// A finite double as ECMAScript's shortest form (canonical_value.cpp
/// append_number): fixed notation from 1e-7 to below 1e21, the range of a
/// duration in ms rounded to 3 decimals.
[[nodiscard]] std::size_t NumberBytes(const double value) {
  if (value == 0.0)
    return 1U;
  std::array<char, 400> digits{};
  return static_cast<std::size_t>(
      std::to_chars(digits.data(), digits.data() + digits.size(), value, std::chars_format::fixed).ptr -
      digits.data());
}
constexpr std::size_t kNullBytes = 4U;
/// `"name":`.
[[nodiscard]] constexpr std::size_t NameBytes(const std::string_view name) { return name.size() + 3U; }
/// An object or array of `count` members/items of `inner` bytes in all.
[[nodiscard]] constexpr std::size_t Braced(const std::size_t inner, const std::size_t count) {
  return 2U + inner + (count == 0U ? 0U : count - 1U);
}

/// An entry's error as History keeps it (OD-511 (c)): the typed LinkError,
/// its canonical JSON (the schema's writer, the bytes the Manager stores).
[[nodiscard]] int LinkErrorTable() {
  static const int index = link::schema_json::TableIndex("LinkError");
  return index;
}
[[nodiscard]] std::size_t ErrorJsonBytes(const TypedError &error) {
  return link::schema_json::CanonicalJson(reinterpret_cast<const flatbuffers::Table *>(&error.error()),
                                          LinkErrorTable())
      .size();
}

/// A flight-recorder attempt's error: the first kFlightRecorderMessageBytes
/// of its message, marked `truncated` when cut (OD-491: the attempt's own
/// batch entry keeps it whole). Cold: only a longer message is re-encoded;
/// one the schema refuses stays whole.
[[nodiscard]] TypedError FlightRecorderError(const TypedError &error) {
  if (error.message().size() <= kFlightRecorderMessageBytes)
    return error;
  namespace sj = link::schema_json;
  const CanonicalValue json = sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&error.error()),
                                                   LinkErrorTable());
  Object object = json.as_object();
  bool marked = false;
  for (auto &[name, value] : object) {
    if (name == "message")
      value = CanonicalValue(Cut(std::string(error.message()), kFlightRecorderMessageBytes));
    else if (name == "truncated")
      value = CanonicalValue(true), marked = true;
  }
  if (!marked)
    object.emplace_back("truncated", CanonicalValue(true));
  flatbuffers::FlatBufferBuilder builder(1024U);
  try {
    builder.Finish(flatbuffers::Offset<link::LinkError>(
        sj::FromCanonicalValue(builder, LinkErrorTable(), CanonicalValue(std::move(object))).o));
  } catch (const sj::SchemaJsonError &) {
    return error;
  }
  const std::string_view bytes(reinterpret_cast<const char *>(builder.GetBufferPointer()), builder.GetSize());
  return TypedError::Of(bytes, *flatbuffers::GetRoot<link::LinkError>(builder.GetBufferPointer()));
}

[[nodiscard]] std::size_t AttemptEntryBytes(const AttemptRecordFacts &facts) {
  std::size_t inner = 0U;
  inner += NameBytes("program_run_id") + CountBytes(facts.attempt.program_run_id);
  inner += NameBytes("node_instance_id") + TextBytes(facts.attempt.node_instance_id);
  inner += NameBytes("node_id") + TextBytes(facts.node_id);
  inner += NameBytes("node_attempt_id") + CountBytes(facts.attempt.node_attempt_id);
  inner += NameBytes("started_at_wall") + WallTextBytes(facts.started_at_utc_ns);
  inner += NameBytes("finished_at_ns") + DecimalTextBytes(facts.finished_at_ns);
  inner += NameBytes("finished_at_wall") + WallTextBytes(facts.finished_at_utc_ns);
  inner += NameBytes("duration_ms") + NumberBytes(facts.duration_ms);
  inner += NameBytes("outcome") + TextBytes(lk::EnumNameP4AttemptOutcome(facts.outcome));
  inner += NameBytes("error");
  if (facts.error.has_value()) {
    inner += ErrorJsonBytes(*facts.error);
  } else {
    inner += kNullBytes;
  }
  const auto optional_text = [](const std::optional<std::string> &text) {
    return text.has_value() ? TextBytes(*text) : kNullBytes;
  };
  inner += NameBytes("scene_operation") + optional_text(facts.scene_operation);
  inner += NameBytes("scene_resource_id") + optional_text(facts.scene_resource_id);
  inner += NameBytes("caused_by");
  inner += facts.caused_by.has_value()
               ? Braced(NameBytes("node_instance_id") + TextBytes(facts.caused_by->node_instance_id) +
                            NameBytes("node_attempt_id") + CountBytes(facts.caused_by->node_attempt_id),
                        2U)
               : kNullBytes;
  inner += NameBytes("ended_by") +
           (facts.ended_by.has_value() ? TextBytes(lk::EnumNameP4AttemptEndedBy(*facts.ended_by)) : kNullBytes);
  // OD-505 (71): a flight-recorder attempt's `assessment` is null (the
  // attempt's own batch entry carries it).
  inner += NameBytes("assessment") + kNullBytes;
  return Braced(inner, 15U);
}

[[nodiscard]] std::size_t NodeCountEntryBytes(const NodeCountFacts &node) {
  return Braced(NameBytes("node_instance_id") + TextBytes(node.node_instance_id) + NameBytes("node_id") +
                    TextBytes(node.node_id) + NameBytes("succeeded") + CountBytes(node.succeeded) +
                    NameBytes("failed") + CountBytes(node.failed) + NameBytes("first_finished_ns") +
                    DecimalTextBytes(node.first_finished_ns) + NameBytes("last_finished_ns") +
                    DecimalTextBytes(node.last_finished_ns) + NameBytes("first_finished_wall") +
                    WallTextBytes(node.first_finished_utc_ns) + NameBytes("last_finished_wall") +
                    WallTextBytes(node.last_finished_utc_ns),
                8U);
}

[[nodiscard]] std::size_t WindowBytes(const NodeCountsFacts &facts) {
  return Braced(NameBytes("from_ns") + DecimalTextBytes(facts.from_ns) + NameBytes("to_ns") +
                    DecimalTextBytes(facts.to_ns) + NameBytes("from_wall") + WallTextBytes(facts.from_utc_ns) +
                    NameBytes("to_wall") + WallTextBytes(facts.to_utc_ns),
                4U);
}

struct Totals {
  std::uint64_t succeeded{0U};
  std::uint64_t failed{0U};
};
[[nodiscard]] Totals TotalsOf(const NodeCountsFacts &facts) {
  Totals totals;
  for (const auto &node : facts.nodes) {
    totals.succeeded += node.succeeded;
    totals.failed += node.failed;
  }
  return totals;
}
[[nodiscard]] std::size_t TotalsBytes(const Totals &totals) {
  return Braced(NameBytes("succeeded") + CountBytes(totals.succeeded) + NameBytes("failed") + CountBytes(totals.failed),
                2U);
}

/// Why a count window does not fit the format.
[[nodiscard]] std::optional<std::string> CountsRefusal(const NodeCountsFacts &facts) {
  if (!StartId(facts.application_start_id))
    return std::string("the counts' application start is not 16 lowercase hex digits");
  if (!RunNumber(facts.program_run_id))
    return std::string("the counts' run number is out of range");
  if (!Named<lk::P4NodeCountsReason>(facts.reason, lk::EnumNamesP4NodeCountsReason()).has_value())
    return "unknown counts reason '" + facts.reason + "'";
  if (facts.from_ns < 0 || facts.to_ns < facts.from_ns)
    return std::string("the counts' window is invalid");
  std::uint64_t succeeded = 0U;
  std::uint64_t failed = 0U;
  const std::string *previous = nullptr;
  for (const auto &node : facts.nodes) {
    if (!Identity(node.node_instance_id) || !Identity(node.node_id))
      return std::string("a counted node's identity is empty, oversized or not NFC");
    if (previous != nullptr && !(*previous < node.node_instance_id))
      return std::string("the counted nodes are not sorted and unique");
    previous = &node.node_instance_id;
    if (node.succeeded + node.failed == 0U || !SafeCount(node.succeeded) || !SafeCount(node.failed))
      return std::string("a counted node's counts are out of range");
    if (node.first_finished_ns < facts.from_ns || node.last_finished_ns < node.first_finished_ns ||
        node.last_finished_ns > facts.to_ns)
      return std::string("a counted node's times are outside its window");
    succeeded += node.succeeded;
    failed += node.failed;
  }
  if (!SafeCount(succeeded) || !SafeCount(failed))
    return std::string("the counts' totals are out of range");
  return std::nullopt;
}

}  // namespace

std::string WallTime(const std::int64_t utc_ns) {
  std::array<char, 64> wall{};
  return std::string(wall.data(), FormatWall(utc_ns, wall));
}

// ---------------------------------------------------------------------------
// The format checks (the loop; a refusal is dropped, counted and logged).
// ---------------------------------------------------------------------------

std::optional<std::string> AttemptRefusal(const AttemptRecordFacts &facts) {
  using Outcome = lk::P4AttemptOutcome;
  if (!RunNumber(facts.attempt.program_run_id) || !RunNumber(facts.attempt.node_attempt_id))
    return std::string("the attempt's run or attempt number is out of range");
  if (!Identity(facts.attempt.node_instance_id) || !Identity(facts.node_id))
    return std::string("the attempt's node identity is empty, oversized or not NFC");
  // v4: a `not_started` attempt carries its cause as its error (OD-440).
  const bool errored =
      facts.outcome == Outcome::failed || facts.outcome == Outcome::interrupted || facts.outcome == Outcome::not_started;
  if (facts.error.has_value() != errored)
    return std::string(
        "a node attempt carries its error exactly when it failed, was interrupted or was not started");
  if (facts.error.has_value() && !ErrorCode(*facts.error))
    return std::string("the attempt's error code is empty or oversized");
  if (facts.caused_by.has_value() != (facts.outcome == Outcome::stopped_by_earlier_failure))
    return std::string("a node attempt names caused_by exactly when it was stopped by an earlier failure");
  if (facts.caused_by.has_value() &&
      (!Identity(facts.caused_by->node_instance_id) || !RunNumber(facts.caused_by->node_attempt_id)))
    return std::string("the attempt's caused_by is malformed");
  if (facts.finished_at_ns < 0 || !std::isfinite(facts.duration_ms) || facts.duration_ms < 0.0)
    return std::string("the attempt's end time or duration is invalid");
  for (const auto *text : {&facts.scene_operation, &facts.scene_resource_id})
    if (text->has_value() && !Identity(**text))
      return std::string("the attempt's scene identity is empty, oversized or not NFC");
  return std::nullopt;
}

std::optional<std::string> RunEventRefusal(const RunEventFacts &facts) {
  if (!RunNumber(facts.program_run_id))
    return std::string("the run event's run number is out of range");
  if (facts.occurred_at_ns < 0)
    return std::string("the run event's time is negative");
  if (facts.error.has_value() && !ErrorCode(*facts.error))
    return std::string("the run event's error code is empty or oversized");
  return std::nullopt;
}

std::optional<std::string> ResetOutcomeRefusal(const ResetOutcomeFacts &facts) {
  const auto outcome = Named<lk::P4ResetOutcome>(facts.outcome, lk::EnumNamesP4ResetOutcome());
  if (!outcome.has_value())
    return "unknown Reset outcome '" + facts.outcome + "'";
  if (facts.error.has_value() != (*outcome != lk::P4ResetOutcome::succeeded))
    return std::string("a Reset outcome carries its error exactly when it did not succeed");
  if (facts.error.has_value() && !ErrorCode(*facts.error))
    return std::string("the Reset outcome's error code is empty or oversized");
  if (facts.program_run_id.has_value() && !RunNumber(*facts.program_run_id))
    return std::string("the Reset outcome's run number is out of range");
  return std::nullopt;
}

std::variant<std::vector<NodeCountsPart>, std::string> NodeCountsParts(const NodeCountsFacts &facts) {
  if (auto why = CountsRefusal(facts))
    return std::move(*why);
  // Each part holds at most 512 nodes and stays within the record bound:
  // its nodes' canonical bytes within the bound less 4 KiB for the members
  // around them (a node entry is at most about 1 KiB: its two identities
  // are at most 256 bytes each).
  constexpr std::size_t kNodeBytes = kMaximumProgramRecordBytes - 4U * 1024U;
  std::vector<NodeCountsPart> parts;
  std::vector<std::size_t> sizes;
  sizes.reserve(facts.nodes.size());
  std::size_t first = 0U;
  std::size_t bytes = 0U;
  for (std::size_t i = 0U; i < facts.nodes.size(); ++i) {
    const std::size_t size = NodeCountEntryBytes(facts.nodes[i]) + 1U;
    if (i > first && (i - first == kNodeCountsPerRecord || bytes + size > kNodeBytes)) {
      parts.push_back(NodeCountsPart{first, i});
      first = i;
      bytes = 0U;
    }
    bytes += size;
    sizes.push_back(size);
  }
  parts.push_back(NodeCountsPart{first, facts.nodes.size()});
  // The record: its window, totals and identity around its nodes.
  const Totals totals = TotalsOf(facts);
  const std::size_t around = NameBytes("schema_version") + TextBytes(kProgramNodeCountsSchema) +
                             NameBytes("application_start_id") + TextBytes(facts.application_start_id) +
                             NameBytes("program_run_id") + CountBytes(facts.program_run_id) + NameBytes("reason") +
                             TextBytes(facts.reason) + NameBytes("part") + NameBytes("parts") +
                             CountBytes(parts.size()) + NameBytes("window") + WindowBytes(facts) +
                             NameBytes("nodes") + NameBytes("totals") + TotalsBytes(totals);
  for (std::size_t part = 0U; part < parts.size(); ++part) {
    std::size_t nodes = 0U;
    for (std::size_t i = parts[part].first; i < parts[part].last; ++i)
      nodes += sizes[i] - 1U;
    const std::size_t count = parts[part].last - parts[part].first;
    if (Braced(around + CountBytes(part + 1U) + Braced(nodes, count), 9U) > kMaximumProgramRecordBytes)
      return std::string("a count record exceeds its byte bound");
  }
  return parts;
}

std::size_t FlightRecorderBytes(const FlightRecorderFacts &facts) {
  const FlightRecorderTrigger &trigger = facts.trigger;
  std::size_t attempts = 0U;
  for (const auto &attempt : facts.attempts)
    attempts += AttemptEntryBytes(attempt);
  const std::size_t trigger_bytes = Braced(
      NameBytes("kind") + TextBytes(trigger.kind) + NameBytes("at_ns") + DecimalTextBytes(facts.at_ns) +
          NameBytes("at_wall") + WallTextBytes(facts.at_utc_ns) + NameBytes("node_instance_id") +
          (trigger.node_instance_id.has_value() ? TextBytes(*trigger.node_instance_id) : kNullBytes) +
          NameBytes("node_attempt_id") +
          (trigger.node_attempt_id.has_value() ? CountBytes(*trigger.node_attempt_id) : kNullBytes) +
          NameBytes("stop_event_id") +
          (trigger.stop_event_id.has_value() ? CountBytes(*trigger.stop_event_id) : kNullBytes) + NameBytes("code") +
          (trigger.code.has_value() ? TextBytes(*trigger.code) : kNullBytes),
      7U);
  const std::size_t counts = Braced(NameBytes("window") + WindowBytes(facts.counts) + NameBytes("totals") +
                                        TotalsBytes(TotalsOf(facts.counts)) + NameBytes("parts") +
                                        CountBytes(facts.counts_parts),
                                    3U);
  return Braced(NameBytes("schema_version") + TextBytes(kProgramFlightRecorderSchema) +
                    NameBytes("application_start_id") + TextBytes(facts.application_start_id) +
                    NameBytes("program_run_id") + CountBytes(facts.program_run_id) + NameBytes("trigger") +
                    trigger_bytes + NameBytes("attempts") + Braced(attempts, facts.attempts.size()) +
                    NameBytes("overwritten") + CountBytes(facts.overwritten) + NameBytes("counts") + counts,
                7U);
}

std::optional<std::string> FlightRecorderRefusal(const FlightRecorderFacts &facts) {
  const FlightRecorderTrigger &trigger = facts.trigger;
  if (!StartId(facts.application_start_id))
    return std::string("the flight recorder's application start is not 16 lowercase hex digits");
  if (!RunNumber(facts.program_run_id) || facts.counts.program_run_id != facts.program_run_id)
    return std::string("the flight recorder's run number is out of range or differs from its counts'");
  if (!Named<lk::P4FlightRecorderTriggerKind>(trigger.kind, lk::EnumNamesP4FlightRecorderTriggerKind()).has_value())
    return "unknown flight-recorder trigger '" + trigger.kind + "'";
  if (facts.at_ns < 0)
    return std::string("the flight recorder's time is negative");
  if ((trigger.node_instance_id.has_value() && !Identity(*trigger.node_instance_id)) ||
      (trigger.code.has_value() && !Identity(*trigger.code)))
    return std::string("the flight recorder's trigger node or code is empty, oversized or not NFC");
  if ((trigger.node_attempt_id.has_value() && !RunNumber(*trigger.node_attempt_id)) ||
      (trigger.stop_event_id.has_value() && !RunNumber(*trigger.stop_event_id)))
    return std::string("the flight recorder's trigger attempt or Stop event is out of range");
  if (facts.attempts.size() > kFlightRecorderAttempts || !SafeCount(facts.overwritten))
    return std::string("the flight recorder holds more than 200 attempts or its overwritten count is out of range");
  if (auto why = CountsRefusal(facts.counts))
    return "the flight recorder's counts: " + *why;
  if (!SafeCount(facts.counts_parts))
    return std::string("the flight recorder's counts: the counts' parts are out of range");
  for (const auto &attempt : facts.attempts) {
    if (attempt.attempt.program_run_id != facts.program_run_id)
      return std::string("a flight-recorder attempt belongs to another run");
    if (auto why = AttemptRefusal(attempt))
      return "a flight-recorder attempt: " + *why;
  }
  try {
    if (FlightRecorderBytes(facts) > kMaximumProgramRecordBytes)
      return std::string("the flight recorder exceeds its byte bound");
  } catch (const std::exception &error) {
    return std::string("the flight recorder cannot be encoded: ") + error.what();
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// HistoryEncoder: the generated P4 input structs, filled from the facts.
// ---------------------------------------------------------------------------

struct HistoryEncoder::Storage {
  /// The input views and their texts (bump storage, kept across frames).
  Arena arena;

  void Reset() { arena.Reset(); }
  [[nodiscard]] std::string_view Wall(const std::int64_t utc_ns) {
    std::array<char, 64> wall{};
    return arena.Copy(std::string_view(wall.data(), FormatWall(utc_ns, wall)));
  }
  /// The entry's error: the typed LinkError as it failed, copied whole with
  /// the generated Copy (OD-511 (c)).
  [[nodiscard]] static const lk::LinkErrorIn *Error(Build &b, link::Encoder &encoder, const TypedError &error) {
    auto *out = b.arena.Make<lk::LinkErrorIn>(1U);
    out->built = lk::Copy(encoder, error.error());
    return out;
  }
  void Attempt(Build &b, link::Encoder &encoder, const AttemptRecordFacts &facts, lk::P4NodeAttemptIn &out) {
    out.program_run_id = facts.attempt.program_run_id;
    out.node_instance_id = facts.attempt.node_instance_id;
    out.node_id = facts.node_id;
    out.node_attempt_id = facts.attempt.node_attempt_id;
    out.started_at_wall = Wall(facts.started_at_utc_ns);
    out.finished_at_ns = arena.Decimal(facts.finished_at_ns);
    out.finished_at_wall = Wall(facts.finished_at_utc_ns);
    out.duration_ms = facts.duration_ms;
    out.outcome = facts.outcome;
    if (facts.error.has_value())
      out.error = Error(b, encoder, *facts.error);
    if (facts.scene_operation.has_value())
      out.scene_operation = *facts.scene_operation;
    if (facts.scene_resource_id.has_value())
      out.scene_resource_id = *facts.scene_resource_id;
    if (facts.caused_by.has_value()) {
      auto *cause = b.arena.Make<lk::NodeAddressIn>(1U);
      cause->node_attempt_id = facts.caused_by->node_attempt_id;
      cause->node_instance_id = facts.caused_by->node_instance_id;
      out.caused_by = cause;
    }
    out.ended_by = facts.ended_by;
  }
  [[nodiscard]] const lk::P4CountWindowIn *Window(Build &b, const NodeCountsFacts &facts) {
    auto *out = b.arena.Make<lk::P4CountWindowIn>(1U);
    out->from_ns = arena.Decimal(facts.from_ns);
    out->to_ns = arena.Decimal(facts.to_ns);
    out->from_wall = Wall(facts.from_utc_ns);
    out->to_wall = Wall(facts.to_utc_ns);
    return out;
  }
  [[nodiscard]] static const lk::P4CountTotalsIn *TotalsIn(Build &b, const NodeCountsFacts &facts) {
    const Totals totals = TotalsOf(facts);
    auto *out = b.arena.Make<lk::P4CountTotalsIn>(1U);
    out->succeeded = totals.succeeded;
    out->failed = totals.failed;
    return out;
  }
};

namespace {

/// An audit event's P4 arm: {event_revision, facts}, the facts filled from
/// the typed event (AuditFactsIn; the P2 audit's form).
template <class AuditIn>
[[nodiscard]] const void *AuditArm(Build &b, const AuditEvent &audit, const void *facts) {
  auto *out = b.arena.Make<AuditIn>(1U);
  out->event_revision = audit.event_revision;
  out->facts = static_cast<decltype(out->facts)>(facts);
  return out;
}

[[nodiscard]] lk::UnionIn<lk::P4RunEventFacts> AuditFacts(Build &b, const AuditEvent &audit) {
  using K = lk::P4RunEventFacts;
  using A = lk::P2AuditFacts;
  const auto facts = AuditFactsIn(b.arena, audit);
  switch (facts.type) {
    case A::cycle_recovery_action_applied:
      return {K::cycle_recovery_action_applied, AuditArm<lk::P4AuditRecoveryActionAppliedIn>(b, audit, facts.value)};
    case A::halt_resumed:
      return {K::halt_resumed, AuditArm<lk::P4AuditHaltResumedIn>(b, audit, facts.value)};
    case A::manual_result_staged:
      return {K::manual_result_staged, AuditArm<lk::P4AuditManualResultStagedIn>(b, audit, facts.value)};
    case A::program_operator_choice_answered:
      return {K::program_operator_choice_answered,
              AuditArm<lk::P4AuditOperatorChoiceAnsweredIn>(b, audit, facts.value)};
    case A::held_failure_resolution_refused:
      return {K::held_failure_resolution_refused,
              AuditArm<lk::P4AuditHeldFailureResolutionRefusedIn>(b, audit, facts.value)};
    case A::program_node_mock_simulation:
      return {K::program_node_mock_simulation, AuditArm<lk::P4AuditMockSimulationIn>(b, audit, facts.value)};
    case A::program_runtime_controls_reset:
      return {K::program_runtime_controls_reset, AuditArm<lk::P4AuditRuntimeControlsResetIn>(b, audit, facts.value)};
    case A::program_node_retry:
      return {K::program_node_retry, AuditArm<lk::P4AuditNodeRetryIn>(b, audit, facts.value)};
    case A::NONE:
      break;
  }
  return {};  // unreachable: every AuditEvent alternative is an arm
}

}  // namespace

HistoryEncoder::HistoryEncoder(const std::size_t frame_bytes)
    : frame_bytes_(frame_bytes),
      storage_(std::make_unique<Storage>()),
      // The encoder's bound is the frame bound plus room for its reserved
      // paddings; the frame bound itself is checked on the finished bytes.
      encoder_(frame_bytes + 64U * 1024U, lk::catalog::kP4FrameRequestOffsets, lk::catalog::kP4FrameReservedUpFront) {}

HistoryEncoder::~HistoryEncoder() = default;

std::span<const std::uint8_t> HistoryEncoder::Finish(const lk::P4Record type, const void *record) {
  lk::P4RecordFrameIn frame;
  frame.record = {type, record};
  lk::P4FrameIn root;
  root.message = {lk::P4Message::record, &frame};
  const auto bytes = encoder_.Finish(lk::Encode(encoder_, root), lk::P4FrameIdentifier());
  if (encoder_.failed() || bytes.size() > frame_bytes_)
    return {};
  return bytes;
}

std::span<const std::uint8_t> HistoryEncoder::Batch(const std::string_view application_start_id,
                                                    const std::span<const AttemptRecordFacts *const> attempts,
                                                    const std::span<const RunEventFacts *const> events,
                                                    const std::optional<Loss> &loss) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  try {
    auto *batch = b.arena.Make<lk::P4NodeAttemptBatchIn>(1U);
    batch->application_start_id = application_start_id;
    auto *entries = b.arena.Make<lk::P4NodeAttemptIn>(attempts.size());
    for (std::size_t i = 0U; i < attempts.size(); ++i) {
      s.Attempt(b, encoder_, *attempts[i], entries[i]);
      // OD-505 (71): the deciding F4, copied typed from its verified message
      // (built before the batch's tables; Encode takes the built offset).
      if (const auto *assessment = attempts[i]->assessment.as<lk::OperationAssessmentValue>()) {
        auto *in = b.arena.Make<lk::OperationAssessmentValueIn>(1U);
        in->built = lk::Copy(encoder_, *assessment);
        entries[i].assessment = in;
      }
    }
    batch->attempts = {entries, attempts.size()};
    auto *rows = b.arena.Make<lk::P4RunEventIn>(events.size());
    for (std::size_t i = 0U; i < events.size(); ++i) {
      const RunEventFacts &event = *events[i];
      lk::P4RunEventIn &row = rows[i];
      row.program_run_id = event.program_run_id;
      row.outcome = event.outcome;
      row.occurred_at_ns = s.arena.Decimal(event.occurred_at_ns);
      row.occurred_at_wall = s.Wall(event.occurred_at_utc_ns);
      if (event.error.has_value())
        row.error = Storage::Error(b, encoder_, *event.error);
      if (const auto *started = std::get_if<RunStartedFacts>(&event.facts)) {
        auto *facts = b.arena.Make<lk::P4RunStartedFactsIn>(1U);
        facts->scenario_id = started->scenario_id;
        facts->program_revision = started->program_revision;
        facts->applied_record_digest = started->applied_record_digest;
        facts->program_binding_id = started->program_binding_id;
        facts->request_key = started->request_key;
        facts->source_label = started->source_label;
        row.facts = {lk::P4RunEventFacts::program_run_started, facts};
      } else if (const auto *finished = std::get_if<RunFinishedFacts>(&event.facts)) {
        auto *facts = b.arena.Make<lk::P4RunFinishedFactsIn>(1U);
        facts->run_revision = finished->run_revision;
        facts->end_reason = finished->end_reason;
        facts->stopped_by = finished->stopped_by;
        facts->rule_id = finished->rule_id;
        facts->component_id = finished->component_id;
        facts->node_instance_id = finished->node_instance_id;
        row.facts = {lk::P4RunEventFacts::program_run_finished, facts};
      } else {
        row.facts = AuditFacts(b, std::get<AuditEvent>(event.facts));
      }
    }
    batch->run_events = {rows, events.size()};
    if (loss.has_value()) {
      auto *lost = b.arena.Make<lk::P4BatchLossIn>(1U);
      lost->count = loss->count;
      lost->first_lost_wall = s.Wall(loss->first_utc);
      lost->last_lost_wall = s.Wall(loss->last_utc);
      batch->lost_since_last_batch = lost;
    }
    return Finish(lk::P4Record::node_attempt_batch, batch);
  } catch (const std::exception &) {
    return {};  // a record the schema has no form for: lost and counted by the caller
  }
}

std::span<const std::uint8_t> HistoryEncoder::NodeCounts(const NodeCountsFacts &facts, const NodeCountsPart nodes,
                                                         const std::uint64_t part, const std::uint64_t parts) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  auto *record = b.arena.Make<lk::P4NodeCountsIn>(1U);
  record->application_start_id = facts.application_start_id;
  record->program_run_id = facts.program_run_id;
  record->reason = *Named<lk::P4NodeCountsReason>(facts.reason, lk::EnumNamesP4NodeCountsReason());
  record->part = part;
  record->parts = parts;
  record->window = s.Window(b, facts);
  record->totals = Storage::TotalsIn(b, facts);
  const std::size_t count = nodes.last - nodes.first;
  auto *rows = b.arena.Make<lk::P4NodeCountIn>(count);
  for (std::size_t i = 0U; i < count; ++i) {
    const NodeCountFacts &node = facts.nodes[nodes.first + i];
    rows[i].node_instance_id = node.node_instance_id;
    rows[i].node_id = node.node_id;
    rows[i].succeeded = node.succeeded;
    rows[i].failed = node.failed;
    rows[i].first_finished_ns = s.arena.Decimal(node.first_finished_ns);
    rows[i].last_finished_ns = s.arena.Decimal(node.last_finished_ns);
    rows[i].first_finished_wall = s.Wall(node.first_finished_utc_ns);
    rows[i].last_finished_wall = s.Wall(node.last_finished_utc_ns);
  }
  record->nodes = {rows, count};
  return Finish(lk::P4Record::node_counts, record);
}

std::span<const std::uint8_t> HistoryEncoder::FlightRecorder(const FlightRecorderFacts &facts) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  try {
    auto *record = b.arena.Make<lk::P4FlightRecorderIn>(1U);
    record->application_start_id = facts.application_start_id;
    record->program_run_id = facts.program_run_id;
    auto *trigger = b.arena.Make<lk::P4FlightRecorderTriggerIn>(1U);
    trigger->kind =
        *Named<lk::P4FlightRecorderTriggerKind>(facts.trigger.kind, lk::EnumNamesP4FlightRecorderTriggerKind());
    trigger->at_ns = s.arena.Decimal(facts.at_ns);
    trigger->at_wall = s.Wall(facts.at_utc_ns);
    trigger->node_instance_id = facts.trigger.node_instance_id;
    trigger->node_attempt_id = facts.trigger.node_attempt_id;
    trigger->stop_event_id = facts.trigger.stop_event_id;
    trigger->code = facts.trigger.code;
    record->trigger = trigger;
    auto *attempts = b.arena.Make<lk::P4NodeAttemptIn>(facts.attempts.size());
    for (std::size_t i = 0U; i < facts.attempts.size(); ++i)
      s.Attempt(b, encoder_, facts.attempts[i], attempts[i]);
    record->attempts = {attempts, facts.attempts.size()};
    record->overwritten = facts.overwritten;
    auto *counts = b.arena.Make<lk::P4CountsSummaryIn>(1U);
    counts->window = s.Window(b, facts.counts);
    counts->totals = Storage::TotalsIn(b, facts.counts);
    counts->parts = facts.counts_parts;
    record->counts = counts;
    return Finish(lk::P4Record::flight_recorder, record);
  } catch (const std::exception &) {
    return {};
  }
}

std::span<const std::uint8_t> HistoryEncoder::ResetOutcome(const ResetOutcomeFacts &facts) {
  Storage &s = *storage_;
  encoder_.Begin();
  s.Reset();
  Build b(s.arena);
  try {
    auto *reset = b.arena.Make<lk::P4ResetFactsIn>(1U);
    reset->reload_initial_scene = facts.reload_initial_scene;
    reset->reset_robot_position = facts.reset_robot_position;
    reset->reset_stored_values = facts.reset_stored_values;
    reset->program_run_id = facts.program_run_id;
    reset->program_revision = facts.program_revision;
    reset->applied_record_digest = facts.applied_record_digest;
    reset->scene_revision_id = facts.scene_revision_id;
    reset->scene_content_hash = facts.scene_content_hash;
    reset->cause_code = facts.cause_code;
    auto *record = b.arena.Make<lk::P4ResetOutcomeRecordIn>(1U);
    record->outcome = *Named<lk::P4ResetOutcome>(facts.outcome, lk::EnumNamesP4ResetOutcome());
    record->reset = reset;
    if (facts.error.has_value()) {
      // History keeps the first 2 KiB of each text (runtime.py `_record_reset`).
      auto *error = b.arena.Make<lk::P4ResetErrorIn>(1U);
      error->code = facts.error->code();
      error->message = s.arena.Copy(Cut(PresentedMessage(*facts.error), kAttemptMessageBytes));
      record->error = error;
    }
    return Finish(lk::P4Record::reset_outcome, record);
  } catch (const std::exception &) {
    return {};
  }
}

// ---------------------------------------------------------------------------
// HistoryRecorder
// ---------------------------------------------------------------------------

HistoryRecorder::HistoryRecorder(RecordSubmitter &records, const MonotonicClock &clock, UtcClock utc, LogSink &log,
                                 std::string application_start_id)
    : records_(records),
      clock_(clock),
      utc_(std::move(utc)),
      log_(log),
      application_start_id_(std::move(application_start_id)) {}

void HistoryRecorder::OpenRun(const RunId run, std::vector<CountedNode> counted) {
  std::sort(counted.begin(), counted.end(),
            [](const CountedNode &a, const CountedNode &b) { return a.node_instance_id < b.node_instance_id; });
  RunRecords records;
  records.counts.reserve(counted.size());
  records.index.reserve(counted.size());
  records.ran.reserve(counted.size());
  for (auto &node : counted) {
    records.index.emplace(node.node_instance_id, records.counts.size());
    NodeCountFacts row;
    row.node_instance_id = std::move(node.node_instance_id);
    row.node_id = std::move(node.node_id);
    records.counts.push_back(std::move(row));
  }
  records.window_from_ns = clock_.Now();
  records.window_from_utc_ns = utc_();
  records.ring.reserve(kFlightRecorderAttempts);
  runs_.insert_or_assign(run, std::move(records));
}

void HistoryRecorder::AttemptStarted(const NodeAttempt &attempt) {
  const Nanoseconds now = clock_.Now();
  const std::int64_t wall = utc_();
  for (std::size_t i = 0U; i < open_count_; ++i)
    if (open_[i].run == attempt.program_run_id && open_[i].node_instance_id == attempt.node_instance_id) {
      open_[i].started_ns = now;
      open_[i].started_utc_ns = wall;
      return;
    }
  if (open_count_ == open_.size())
    open_.emplace_back();
  OpenAttempt &slot = open_[open_count_++];
  slot.run = attempt.program_run_id;
  slot.node_instance_id.assign(attempt.node_instance_id);  // keeps the slot's buffer
  slot.started_ns = now;
  slot.started_utc_ns = wall;
}

void HistoryRecorder::CloseOpen(const std::size_t slot) {
  std::swap(open_[slot], open_[open_count_ - 1U]);  // both buffers kept
  --open_count_;
}

void HistoryRecorder::AttemptFinished(AttemptRecordFacts facts, const bool counted) {
  const Nanoseconds now = clock_.Now();
  const std::int64_t wall = utc_();
  std::pair<Nanoseconds, std::int64_t> started{now, wall};
  for (std::size_t i = 0U; i < open_count_; ++i)
    if (open_[i].run == facts.attempt.program_run_id && open_[i].node_instance_id == facts.attempt.node_instance_id) {
      started = {open_[i].started_ns, open_[i].started_utc_ns};
      CloseOpen(i);
      break;
    }
  facts.started_at_utc_ns = started.second;
  facts.finished_at_ns = now;
  facts.finished_at_utc_ns = wall;
  // runtime.py: round((finished - started) / 1e6, 3).
  facts.duration_ms = std::round(static_cast<double>(now - started.first) / 1e3) / 1e3;
  if (facts.duration_ms < 0.0)
    facts.duration_ms = 0.0;
  const auto run = runs_.find(facts.attempt.program_run_id);
  RunRecords *records = run != runs_.end() ? &run->second : nullptr;
  // OD-455: a counted kind that succeeded, or failed (Q1 B), is counted;
  // every other attempt gets its batch entry.
  const bool succeeded = facts.outcome == link::P4AttemptOutcome::succeeded;
  std::size_t counted_index = 0U;
  bool count = false;
  if (records != nullptr && counted && (succeeded || facts.outcome == link::P4AttemptOutcome::failed))
    if (const auto index = records->index.find(facts.attempt.node_instance_id); index != records->index.end()) {
      counted_index = index->second;
      count = true;
    }
  if (count) {
    NodeCountFacts &node = records->counts[counted_index];
    if (node.succeeded + node.failed == 0U) {
      node.first_finished_ns = now;
      node.first_finished_utc_ns = wall;
      records->ran.push_back(counted_index);
      if (!records->deadline.has_value())
        records->deadline = now + kNodeCountsPeriod;
    }
    ++(succeeded ? node.succeeded : node.failed);
    node.last_finished_ns = now;
    node.last_finished_utc_ns = wall;
  } else if (auto why = AttemptRefusal(facts)) {
    Refused("node attempt", *why);
  } else {
    records_.SubmitAttempt(facts);
  }
  if (records == nullptr)
    return;
  // OD-505 (71): the flight recorder does not keep the deciding F4 (the
  // attempt's own batch entry carries it; p4.fbs `assessment`), nor its
  // bytes.
  facts.assessment = KeptFact{};
  if (facts.error.has_value())
    facts.error = FlightRecorderError(*facts.error);
  // The flight recorder keeps every attempt, the last 200 (memory only; its
  // record is built only when it is saved).
  if (records->ring.size() < kFlightRecorderAttempts) {
    records->ring.push_back(std::move(facts));
  } else {
    records->ring[records->next] = std::move(facts);
    records->next = (records->next + 1U) % kFlightRecorderAttempts;
  }
  ++records->attempts;
}

NodeCountsFacts HistoryRecorder::TakeCounts(const RunId run, RunRecords &records, const std::string_view reason,
                                            const Nanoseconds now, const std::int64_t utc) {
  NodeCountsFacts counts;
  counts.application_start_id = application_start_id_;
  counts.program_run_id = run;
  counts.reason = std::string(reason);
  counts.from_ns = records.window_from_ns;
  counts.from_utc_ns = records.window_from_utc_ns;
  counts.to_ns = now;
  counts.to_utc_ns = utc;
  std::sort(records.ran.begin(), records.ran.end());  // the counts are sorted by node
  counts.nodes.reserve(records.ran.size());
  for (const std::size_t index : records.ran) {
    NodeCountFacts &count = records.counts[index];
    counts.nodes.push_back(count);
    count.succeeded = 0U;
    count.failed = 0U;
  }
  records.ran.clear();
  records.deadline.reset();
  records.window_from_ns = now;
  records.window_from_utc_ns = utc;
  return counts;
}

std::size_t HistoryRecorder::WriteCounts(const NodeCountsFacts &counts) {
  if (counts.nodes.empty())
    return 0U;  // only nodes that ran in the window are listed
  auto built = NodeCountsParts(counts);
  if (auto *why = std::get_if<std::string>(&built)) {
    Refused("node counts", *why);
    return 0U;
  }
  const auto &parts = std::get<std::vector<NodeCountsPart>>(built);
  for (std::size_t part = 0U; part < parts.size(); ++part) {
    const auto frame = encoder_.NodeCounts(counts, parts[part], part + 1U, parts.size());
    if (frame.empty()) {
      Refused("node counts", "the counts cannot be encoded");
      return part;
    }
    records_.SubmitRecord(frame);
  }
  return parts.size();
}

void HistoryRecorder::FlushCounts(const RunId run, const std::string_view reason) {
  const auto found = runs_.find(run);
  if (found == runs_.end() || found->second.ran.empty())
    return;
  WriteCounts(TakeCounts(run, found->second, reason, clock_.Now(), utc_()));
}

void HistoryRecorder::FlushDueCounts() {
  const Nanoseconds now = clock_.Now();
  for (auto &[run, records] : runs_)
    if (records.deadline.has_value() && *records.deadline <= now)
      WriteCounts(TakeCounts(run, records, "period", now, utc_()));
}

std::optional<Nanoseconds> HistoryRecorder::Deadline() const {
  std::optional<Nanoseconds> earliest;
  for (const auto &[run, records] : runs_) {
    static_cast<void>(run);
    if (records.deadline.has_value() && (!earliest.has_value() || *records.deadline < *earliest))
      earliest = records.deadline;
  }
  return earliest;
}

void HistoryRecorder::SaveFlightRecorder(const RunId run, FlightRecorderTrigger trigger) {
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return;
  RunRecords &records = found->second;
  FlightRecorderFacts facts;
  facts.application_start_id = application_start_id_;
  facts.program_run_id = run;
  facts.trigger = std::move(trigger);
  facts.at_ns = clock_.Now();
  facts.at_utc_ns = utc_();
  // The counts of this instant: their nodes in their own records (reason
  // flight_recorder), the flight recorder names the window, totals and parts.
  facts.counts = TakeCounts(run, records, "flight_recorder", facts.at_ns, facts.at_utc_ns);
  facts.counts_parts = WriteCounts(facts.counts);
  // Oldest first: once the ring is full, `next` is its oldest entry.
  facts.attempts.reserve(records.ring.size());
  for (std::size_t i = 0U; i < records.ring.size(); ++i)
    facts.attempts.push_back(records.ring[(records.next + i) % records.ring.size()]);
  facts.overwritten = records.attempts - records.ring.size();
  if (auto why = FlightRecorderRefusal(facts)) {
    Refused("flight recorder", *why);
    return;
  }
  const auto frame = encoder_.FlightRecorder(facts);
  if (frame.empty()) {
    Refused("flight recorder", "the flight recorder cannot be encoded");
    return;
  }
  records_.SubmitRecord(frame);
}

void HistoryRecorder::SubmitEvent(RunEventFacts entry) {
  entry.occurred_at_ns = clock_.Now();
  entry.occurred_at_utc_ns = utc_();
  if (auto why = RunEventRefusal(entry)) {
    Refused("run event", *why);
    return;
  }
  records_.SubmitRunEvent(std::move(entry));
}

void HistoryRecorder::RunStarted(const RunId run, RunStartedFacts facts) {
  RunEventFacts entry;
  entry.program_run_id = run;
  entry.outcome = link::P4RunEventOutcome::started;
  entry.facts = std::move(facts);
  SubmitEvent(std::move(entry));
}

void HistoryRecorder::RunFinished(const RunId run, const link::P4RunEventOutcome outcome, RunFinishedFacts facts,
                                  std::optional<TypedError> error) {
  RunEventFacts entry;
  entry.program_run_id = run;
  entry.outcome = outcome;
  entry.error = std::move(error);
  entry.facts = std::move(facts);
  SubmitEvent(std::move(entry));
}

void HistoryRecorder::Audit(const RunId run, AuditEvent event) {
  RunEventFacts entry;
  entry.program_run_id = run;
  entry.outcome = link::P4RunEventOutcome::recorded;
  entry.facts = std::move(event);
  SubmitEvent(std::move(entry));
}

void HistoryRecorder::ResetOutcome(const ResetOutcomeFacts &facts) {
  if (auto why = ResetOutcomeRefusal(facts)) {
    Refused("Reset outcome", *why);
    return;
  }
  const auto frame = encoder_.ResetOutcome(facts);
  if (frame.empty()) {
    Refused("Reset outcome", "the Reset outcome cannot be encoded");
    return;
  }
  records_.SubmitRecord(frame);
}

void HistoryRecorder::ForgetRun(const RunId run) {
  FlushCounts(run, "run_end");
  runs_.erase(run);
  for (std::size_t i = 0U; i < open_count_;)
    if (open_[i].run == run)
      CloseOpen(i);
    else
      ++i;
}

void HistoryRecorder::Refused(const std::string_view what, const std::string &why) {
  ++refused_;
  log_.Warning({}, "Program History " + std::string(what) + " dropped (refused_count=" + std::to_string(refused_) +
                       "): " + why);
}

}  // namespace manyforge::program_engine
