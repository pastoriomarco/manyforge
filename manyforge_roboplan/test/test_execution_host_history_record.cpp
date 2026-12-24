// OD-547 (1): the observation-owner refusal keeps one History record, the
// ProgramRun error whole with its reference; this proves the record fits the
// History payload ceiling at the schema's maxima and holds every candidate.

#include "execution_host_history_record.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/error_details_generated.h>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/history_record.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fb = flatbuffers;
namespace lk = manyforge::link;
namespace sj = manyforge::link::schema_json;
using manyforge::roboplan_backend::host_detail::HostHistoryRecord;
using sj::FieldKind;

/// The schema descriptors' largest value of a table: every member present,
/// every string and vector at its capacity, every string of escape-heavy
/// bytes (each canonical-JSON byte as `\u00XX`), every enum at its longest
/// name, every scalar at a long extreme, every union at its largest arm.
/// Arms with a runtime capacity have no constant maximum; they are skipped
/// where an arm is chosen and named in `skipped`.
class Maximal {
public:
  std::vector<std::string> skipped;

  fb::uoffset_t Table(fb::FlatBufferBuilder &b, const int index, const int depth,
                      const std::optional<std::uint8_t> forced_arm = std::nullopt) {
    const auto &t = sj::Descriptors().tables[index];
    EXPECT_LT(depth, kMaxDepth) << t.name;
    EXPECT_EQ(t.struct_bytes, 0U) << t.name;
    struct Ref {
      std::uint16_t voffset;
      fb::uoffset_t offset;
    };
    struct Scalar {
      std::uint16_t voffset;
      FieldKind kind;
      std::int64_t enum_value;
      bool is_enum;
    };
    std::vector<Ref> refs;
    std::vector<Scalar> scalars;
    for (std::size_t i = 0; i < t.count; ++i) {
      const auto &f = t.fields[i];
      if ((f.flags & sj::kVector) != 0U) {
        const auto n = Bound(f.capacity, t.name, f.json);
        switch (f.kind) {
          case FieldKind::kString: {
            std::vector<std::string> items;
            for (std::size_t k = 0; k < n; ++k) items.push_back(Text(Bound(f.string_capacity, t.name, f.json)));
            refs.push_back({f.voffset, b.CreateVectorOfStrings(items).o});
            break;
          }
          case FieldKind::kTable: {
            std::vector<fb::Offset<fb::Table>> items;
            for (std::size_t k = 0; k < n; ++k) items.emplace_back(Table(b, f.ref, depth + 1));
            refs.push_back({f.voffset, b.CreateVector(items).o});
            break;
          }
          case FieldKind::kUnion: {
            std::vector<std::uint8_t> types;
            std::vector<fb::Offset<fb::Table>> values;
            for (std::size_t k = 0; k < n; ++k) {
              const auto [type, value] = Arm(b, f, depth, std::nullopt);
              types.push_back(type);
              values.emplace_back(value);
            }
            refs.push_back({static_cast<std::uint16_t>(f.voffset - 2), b.CreateVector(types).o});
            refs.push_back({f.voffset, b.CreateVector(values).o});
            break;
          }
          case FieldKind::kEnum: {
            const auto &e = sj::Descriptors().enums[f.ref];
            refs.push_back({f.voffset, ScalarVector(b, e.underlying, LongestEnumValue(e), true, n)});
            break;
          }
          default:
            EXPECT_NE(f.kind, FieldKind::kStruct) << t.name << "." << f.json;
            refs.push_back({f.voffset, ScalarVector(b, f.kind, 0, false, n)});
        }
        continue;
      }
      switch (f.kind) {
        case FieldKind::kString:
          refs.push_back({f.voffset, b.CreateString((f.flags & sj::kJsonText) != 0U
                                                        ? "\"" + std::string(Bound(f.capacity, t.name, f.json) - 2U, 'x') + "\""
                                                        : Text(Bound(f.capacity, t.name, f.json)))
                                         .o});
          break;
        case FieldKind::kTable:
          refs.push_back({f.voffset, Table(b, f.ref, depth + 1)});
          break;
        case FieldKind::kUnion: {
          const auto [type, value] = Arm(b, f, depth, forced_arm);
          scalars.push_back({static_cast<std::uint16_t>(f.voffset - 2), FieldKind::kU8, type, true});
          refs.push_back({f.voffset, value});
          break;
        }
        case FieldKind::kEnum: {
          const auto &e = sj::Descriptors().enums[f.ref];
          scalars.push_back({f.voffset, e.underlying, LongestEnumValue(e), true});
          break;
        }
        default:
          scalars.push_back({f.voffset, f.kind, 0, false});
      }
    }
    const auto start = b.StartTable();
    for (const auto &r : refs) b.AddOffset(r.voffset, fb::Offset<void>(r.offset));
    for (const auto &s : scalars) AddScalar(b, s.voffset, s.kind, s.enum_value, s.is_enum);
    return b.EndTable(start);
  }

private:
  static constexpr int kMaxDepth = 8;
  static constexpr std::int64_t kSafe = 9007199254740991;
  unsigned counter_{0U};
  bool unbounded_{false};

  std::size_t Bound(const std::uint32_t capacity, const char *table, const char *field) {
    if (capacity != sj::kNoCapacity) return capacity;
    unbounded_ = true;
    unbounded_where_ = std::string(table) + "." + field;
    return 1U;
  }
  std::string unbounded_where_;

  /// `bytes` bytes, distinct from every other (map keys), each byte a
  /// control character canonical JSON writes as six.
  std::string Text(const std::size_t bytes) {
    std::string s(bytes, '\x01');
    const auto tag = std::to_string(counter_++);
    if (tag.size() <= bytes) s.replace(bytes - tag.size(), tag.size(), tag);
    return s;
  }

  static std::int64_t LongestEnumValue(const sj::EnumDesc &e) {
    std::size_t best = 0;
    for (std::size_t i = 1; i < e.count; ++i)
      if (std::strlen(e.values[i].json) > std::strlen(e.values[best].json)) best = i;
    return e.values[best].value;
  }

  template <class T>
  static T Extreme(const FieldKind kind, const std::int64_t enum_value, const bool is_enum) {
    if (is_enum) return static_cast<T>(enum_value);
    switch (kind) {
      case FieldKind::kBool: return static_cast<T>(0);
      case FieldKind::kI64: return static_cast<T>(-kSafe);
      case FieldKind::kU64: return static_cast<T>(kSafe);
      case FieldKind::kF32: return static_cast<T>(-std::numeric_limits<float>::max());
      case FieldKind::kF64: return static_cast<T>(-std::numeric_limits<double>::max());
      default:
        return std::numeric_limits<T>::is_signed ? std::numeric_limits<T>::lowest() : std::numeric_limits<T>::max();
    }
  }

  template <class F>
  static auto Dispatch(const FieldKind kind, F &&f) {
    switch (kind) {
      case FieldKind::kBool: case FieldKind::kU8: return f(std::uint8_t{});
      case FieldKind::kI8: return f(std::int8_t{});
      case FieldKind::kI16: return f(std::int16_t{});
      case FieldKind::kU16: return f(std::uint16_t{});
      case FieldKind::kI32: return f(std::int32_t{});
      case FieldKind::kU32: return f(std::uint32_t{});
      case FieldKind::kI64: return f(std::int64_t{});
      case FieldKind::kU64: return f(std::uint64_t{});
      case FieldKind::kF32: return f(float{});
      default: return f(double{});
    }
  }

  static void AddScalar(fb::FlatBufferBuilder &b, const std::uint16_t voffset, const FieldKind kind,
                        const std::int64_t enum_value, const bool is_enum) {
    Dispatch(kind, [&](auto zero) {
      using T = decltype(zero);
      b.AddElement<T>(voffset, Extreme<T>(kind, enum_value, is_enum), zero);
    });
  }

  static fb::uoffset_t ScalarVector(fb::FlatBufferBuilder &b, const FieldKind kind, const std::int64_t enum_value,
                                    const bool is_enum, const std::size_t n) {
    return Dispatch(kind, [&](auto zero) {
      using T = decltype(zero);
      return b.CreateVector(std::vector<T>(n, Extreme<T>(kind, enum_value, is_enum))).o;
    });
  }

  /// The union's `forced` arm, else its largest arm with a constant maximum.
  std::pair<std::uint8_t, fb::uoffset_t> Arm(fb::FlatBufferBuilder &b, const sj::FieldDesc &f, const int depth,
                                             const std::optional<std::uint8_t> forced) {
    const auto &u = sj::Descriptors().enums[f.ref];
    std::size_t best = 0;
    std::size_t best_bytes = 0;
    for (std::size_t i = 1; i < u.count; ++i) {
      if (forced) {
        if (u.values[i].value == *forced) best = i;
        continue;
      }
      const bool outer = unbounded_;
      unbounded_ = false;
      fb::FlatBufferBuilder probe;
      probe.ForceDefaults(true);
      probe.Finish(fb::Offset<fb::Table>(Table(probe, u.values[i].table, depth + 1)));
      const auto bytes =
          manyforge::content_identity::canonical_json(
              sj::ToCanonicalValue(fb::GetRoot<fb::Table>(probe.GetBufferPointer()), u.values[i].table))
              .size() +
          std::strlen(u.values[i].json);
      if (unbounded_) {
        skipped.push_back(std::string(u.values[i].json) + " (" + unbounded_where_ + ")");
      } else if (bytes > best_bytes) {
        best = i;
        best_bytes = bytes;
      }
      unbounded_ = outer;
    }
    EXPECT_NE(best, 0U) << u.name;
    const auto type = static_cast<std::uint8_t>(u.values[best].value);
    const bool outer = unbounded_;
    const auto value = Table(b, u.values[best].table, depth + 1);
    EXPECT_FALSE(unbounded_ && !outer) << u.name << " arm " << u.values[best].json << ": " << unbounded_where_;
    return {type, value};
  }
};

// OD-547 (1): the observation-owner refusal is kept in one History record,
// the ProgramRun error whole. The error at its schema maxima (external text,
// a cause) with the reference: within History's payload ceiling.
TEST(HostHistoryRecord, OneProgramRunErrorAtItsSchemaMaximaFitsOneRecord) {
  Maximal maximal;
  fb::FlatBufferBuilder b;
  b.ForceDefaults(true);
  b.Finish(fb::Offset<lk::LinkError>(maximal.Table(
      b, sj::TableIndex("LinkError"), 0, static_cast<std::uint8_t>(lk::ErrorDetails::program_run))));
  manyforge::core::ErrorDTO error;
  fb::GetRoot<lk::LinkError>(b.GetBufferPointer())->UnPackTo(&error);
  ASSERT_EQ(error.details.type, lk::ErrorDetails::program_run);
  ASSERT_NE(error.external_text, nullptr);
  ASSERT_NE(error.cause, nullptr);
  manyforge::core::ErrorReference reference;
  reference.writer_epoch = std::numeric_limits<std::uint64_t>::max();
  reference.sequence = std::numeric_limits<std::uint64_t>::max();
  const auto payload = HostHistoryRecord::Payload("kernel", error, reference);
  const auto bytes = manyforge::content_identity::canonical_json(payload).size();
  std::cout << "program_run: " << bytes << " B; ceiling "
            << manyforge::private_stream::history::kMaximumHistorianPayloadBytes << " B\n";
  EXPECT_LE(bytes, manyforge::private_stream::history::kMaximumHistorianPayloadBytes);
}

// The one record of a ProgramRun error holds every candidate (not the lean
// first), and the reference both on the error it holds and at its top level.
TEST(HostHistoryRecord, TheProgramRunRecordHoldsAllCandidatesAndTheReference) {
  lk::ErrorDetailsProgramRunT run;
  for (int i = 0; i < 12; ++i) {
    auto item = std::make_unique<lk::ErrorDetailsProgramRunCandidatesItemT>();
    item->component_id = "component_" + std::to_string(i);
    item->command_target_id = "target_" + std::to_string(i);
    item->phase = lk::ErrorDetailsProgramRunCandidatesItemPhase::observation_channel_missing;
    run.candidates.push_back(std::move(item));
  }
  auto error = manyforge::core::MakeError("execution_target_observation_unavailable",
                                          lk::ErrorReason::observation_owner_missing, std::move(run));
  error.producer = "kernel";
  manyforge::core::ErrorReference reference;
  reference.writer_epoch = 0xabcdefU;
  reference.sequence = 7U;
  manyforge::core::SetReference(error, reference);
  std::vector<std::optional<manyforge::core::ErrorDTO>> steps(12);
  steps[3] = manyforge::core::MakeError("invalid_request", lk::ErrorReason::observation_owner_missing);
  steps[9] = manyforge::core::MakeError("scene_object");
  const auto payload = HostHistoryRecord::Payload("kernel", error, reference, steps);
  const auto *step_list = payload.find_object_member("step_errors");
  ASSERT_NE(step_list, nullptr);
  ASSERT_EQ(step_list->as_array().size(), 2U);  // Present steps only, whole, by index.
  EXPECT_EQ(step_list->as_array()[0].find_object_member("index")->as_number(), 3.0);
  EXPECT_EQ(step_list->as_array()[1].find_object_member("error")->find_object_member("code")->as_string(),
            "scene_object");
  const auto *top = payload.find_object_member("error_reference");
  ASSERT_NE(top, nullptr);
  EXPECT_EQ(top->as_string(), manyforge::core::ErrorReferenceText(reference));
  const auto *kept = payload.find_object_member("error");
  ASSERT_NE(kept, nullptr);
  const auto *carried = kept->find_object_member("reference");
  ASSERT_NE(carried, nullptr);
  EXPECT_NE(carried->find_object_member("sequence"), nullptr);
  EXPECT_NE(carried->find_object_member("writer_epoch"), nullptr);
  const auto *details = kept->find_object_member("details");
  ASSERT_NE(details, nullptr);
  const auto *candidates = details->find_object_member("candidates");
  ASSERT_NE(candidates, nullptr);
  EXPECT_EQ(candidates->as_array().size(), 12U);
  EXPECT_EQ(details->find_object_member("candidates_total"), nullptr);  // The record is whole.
}

using manyforge::content_identity::CanonicalValue;
using manyforge::roboplan_backend::HostErrorReport;
using manyforge::roboplan_backend::host_detail::HostErrorHistory;
namespace history = manyforge::private_stream::history;
namespace ps = manyforge::private_stream;
using namespace std::chrono_literals;

/// The Manager's History socket in its own directory. The host's writer makes
/// one connection per record; Read returns the messages after its `writes`
/// opening, in order.
class HistorySocket final {
public:
  HistorySocket() {
    char name[] = "/tmp/manyforge-host-history-XXXXXX";
    EXPECT_NE(::mkdtemp(name), nullptr);
    root_ = name;
  }
  ~HistorySocket() {
    if (listener_ >= 0) ::close(listener_);
    std::filesystem::remove_all(root_);
  }
  HistorySocket(const HistorySocket &) = delete;
  HistorySocket &operator=(const HistorySocket &) = delete;

  void Listen() {
    const auto path = (root_ / std::string(history::kManagerHistorySocketName)).string();
    listener_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    ASSERT_GE(listener_, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1U);
    ASSERT_EQ(::bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listener_, 128), 0);
  }
  [[nodiscard]] const std::filesystem::path &root() const noexcept { return root_; }

  /// The next connection's messages; none when nobody connects in `wait`.
  [[nodiscard]] std::vector<CanonicalValue> Read(const std::chrono::milliseconds wait = 5s) const {
    std::vector<CanonicalValue> messages;
    pollfd ready{listener_, POLLIN, 0};
    if (::poll(&ready, 1, static_cast<int>(wait.count())) != 1) return messages;
    const int writer = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
    while (true) {
      std::string bytes;
      bool over = false;
      if (ps::ReadMessage(writer, -1, bytes, history::kMaximumHistoryMessageBytes, over,
                          ps::FramingClock::now() + 5s) != ps::PacketRead::kLast)
        break;
      messages.push_back(manyforge::content_identity::parse_canonical_json(bytes));
    }
    ::close(writer);
    EXPECT_FALSE(messages.empty());
    if (!messages.empty()) messages.erase(messages.begin());
    return messages;
  }

private:
  std::filesystem::path root_;
  int listener_{-1};
};

HostErrorReport Report(const HostErrorReport::Kind kind, std::string key) {
  HostErrorReport report;
  report.kind = kind;
  report.key = std::move(key);
  if (kind != HostErrorReport::Kind::kCleared) {
    report.error = manyforge::core::MakeError("internal_error");
    report.error.producer = "kernel";
  }
  return report;
}

const CanonicalValue &At(const CanonicalValue &value, const std::string_view name) {
  const auto *member = value.find_object_member(name);
  if (member == nullptr) throw std::logic_error(std::string(name));
  return *member;
}

// The first report is the record, whole with the failure underneath; the same
// failure again is only counted, and the count comes with the end.
TEST(HostErrorHistory, RepeatsAreOneRecordAndOneEndWithTheirCount) {
  HistorySocket socket;
  socket.Listen();
  HostErrorHistory writer(socket.root(), 300ms);
  auto first = Report(HostErrorReport::Kind::kOccurred, "planner");
  auto source = manyforge::core::MakeError("invalid_request", lk::ErrorReason::observation_owner_missing);
  first.source = source;
  EXPECT_TRUE(writer.Report(std::move(first)));
  for (int repeat = 0; repeat < 100; ++repeat)
    EXPECT_TRUE(writer.Report(Report(HostErrorReport::Kind::kOccurred, "planner")));

  const auto record = socket.Read();
  ASSERT_EQ(record.size(), 1U);
  const auto &event = At(record.front(), "event");
  EXPECT_EQ(At(event, "event_type").as_string(), "internal_error");
  const auto &payload = At(event, "payload");
  const auto reference = At(payload, "error_reference").as_string();
  EXPECT_EQ(At(At(At(payload, "step_errors").as_array().front(), "error"), "code").as_string(),
            "invalid_request");

  const auto end = socket.Read();
  ASSERT_EQ(end.size(), 1U);
  EXPECT_EQ(At(At(end.front(), "event"), "event_type").as_string(), "execution_host_condition_ended");
  const auto &ended = At(At(At(end.front(), "event"), "payload"), "error");
  const auto ended_error = manyforge::core::ErrorFromCanonicalValue(ended);
  EXPECT_EQ(ended_error.details.Ashost_event()->count, 101U);
  // The end names the sent first record.
  ASSERT_NE(ended_error.cause, nullptr);
  ASSERT_NE(ended_error.cause->reference, nullptr);
  EXPECT_EQ(manyforge::core::ErrorReferenceText(*ended_error.cause->reference), reference);
  EXPECT_TRUE(socket.Read(500ms).empty());
}

// Reports that stand for several occurrences: the end has their sum and the
// worst lateness.
TEST(HostErrorHistory, LateChecksAreOneRecordAndOneEndWithCountAndWorst) {
  HistorySocket socket;
  socket.Listen();
  HostErrorHistory writer(socket.root(), 300ms);
  const auto late = [&](const std::uint64_t late_by_ns, const std::uint64_t checks) {
    HostErrorReport report;
    report.key = "collision_checks:arm";
    lk::ErrorDetailsHostEventT details;
    details.component_id = "arm";
    details.late_by_ns = late_by_ns;
    details.period_ns = 50'000'000U;
    report.error = manyforge::core::MakeError("runtime_collision_checks_late", std::move(details));
    report.error.producer = "kernel";
    report.occurrences = checks;
    EXPECT_TRUE(writer.Report(std::move(report)));
  };
  late(60'000'000U, 1U);
  late(90'000'000U, 7U);
  late(55'000'000U, 2U);
  const auto details_of = [](const std::vector<CanonicalValue> &messages) {
    return *manyforge::core::ErrorFromCanonicalValue(
                At(At(At(messages.front(), "event"), "payload"), "error"))
                .details.Ashost_event();
  };
  const auto first = socket.Read();
  ASSERT_EQ(first.size(), 1U);
  EXPECT_EQ(details_of(first).late_by_ns, 60'000'000U);
  EXPECT_EQ(details_of(first).period_ns, 50'000'000U);
  const auto end = socket.Read();
  ASSERT_EQ(end.size(), 1U);
  EXPECT_EQ(details_of(end).count, 10U);
  EXPECT_EQ(details_of(end).late_by_ns, 90'000'000U);
  EXPECT_TRUE(socket.Read(500ms).empty());
}

// A condition that flaps faster than the quiet time stays one episode.
TEST(HostErrorHistory, AFlappingConditionIsOneEpisode) {
  HistorySocket socket;
  socket.Listen();
  HostErrorHistory writer(socket.root(), 500ms);
  for (int flap = 0; flap < 50; ++flap) {
    EXPECT_TRUE(writer.Report(Report(HostErrorReport::Kind::kRaised, "io_ingress")));
    EXPECT_TRUE(writer.Report(Report(HostErrorReport::Kind::kCleared, "io_ingress")));
  }
  const auto raised = socket.Read();
  ASSERT_EQ(raised.size(), 1U);
  EXPECT_EQ(At(At(raised.front(), "event"), "event_type").as_string(), "internal_error");
  const auto end = socket.Read();
  ASSERT_EQ(end.size(), 1U);
  const auto ended = manyforge::core::ErrorFromCanonicalValue(
      At(At(At(end.front(), "event"), "payload"), "error"));
  EXPECT_EQ(ended.code, "execution_host_condition_ended");
  EXPECT_EQ(ended.details.Ashost_event()->count, 50U);
  EXPECT_TRUE(ended.details.Ashost_event()->duration_ns.has_value());
  EXPECT_TRUE(socket.Read(800ms).empty());
}

// An occurrence that never repeated needs no end.
TEST(HostErrorHistory, ASingleOccurrenceHasNoEndRecord) {
  HistorySocket socket;
  socket.Listen();
  HostErrorHistory writer(socket.root(), 50ms);
  EXPECT_TRUE(writer.Report(Report(HostErrorReport::Kind::kOccurred, "once")));
  EXPECT_EQ(socket.Read().size(), 1U);
  EXPECT_TRUE(socket.Read(400ms).empty());
}

// History away: the loss is counted and told with the next connection, before
// that connection's record.
TEST(HostErrorHistory, ALostRecordIsCountedAndToldWhenHistoryIsBack) {
  HistorySocket socket;
  const auto before = HostHistoryRecord::Lost();
  auto error = manyforge::core::MakeError("internal_error");
  {
    HostHistoryRecord record(socket.root(), "kernel", error);
    EXPECT_FALSE(record.kept());
  }
  EXPECT_EQ(error.reference, nullptr);
  EXPECT_EQ(HostHistoryRecord::Lost(), before + 1U);

  socket.Listen();
  HostHistoryRecord record(socket.root(), "kernel", error);
  ASSERT_TRUE(record.kept());
  record.Write(2s);
  const auto messages = socket.Read();
  ASSERT_EQ(messages.size(), 2U);
  EXPECT_EQ(At(messages[0], "loss").as_string(), std::to_string(before + 1U));
  EXPECT_EQ(At(messages[0], "writer").as_string(), std::string(HostHistoryRecord::kComponent));
  // The process's writer epoch, as its error references carry it.
  ASSERT_NE(error.reference, nullptr);
  const auto reference = manyforge::core::ErrorReferenceText(*error.reference);
  EXPECT_EQ(At(messages[0], "writer_epoch").as_string(), reference.substr(0U, reference.find('-')));
  EXPECT_NE(messages[1].find_object_member("event"), nullptr);
  // Told once: the next record brings no count.
  HostHistoryRecord next(socket.root(), "kernel", error);
  next.Write(2s);
  EXPECT_EQ(socket.Read().size(), 1U);
}

// Without a run root there is no History to lose a record.
TEST(HostErrorHistory, NoManagerRootLosesNothing) {
  const auto before = HostHistoryRecord::Lost();
  auto error = manyforge::core::MakeError("internal_error");
  HostHistoryRecord record({}, "kernel", error);
  EXPECT_FALSE(record.kept());
  EXPECT_EQ(HostHistoryRecord::Lost(), before);
}

// The table of open failures is bounded; what does not fit is counted.
TEST(HostErrorHistory, AFullTableAndAClosedWriterCountTheirReports) {
  HistorySocket socket;
  socket.Listen();
  const auto before = HostHistoryRecord::Lost();
  HostErrorHistory writer(socket.root(), 60s);
  for (std::size_t index = 0; index < HostErrorHistory::kCapacity; ++index)
    EXPECT_TRUE(writer.Report(Report(HostErrorReport::Kind::kRaised, "key_" + std::to_string(index))));
  // The reporting thread writes no log line; the writer's thread does.
  EXPECT_TRUE(writer.Report(Report(HostErrorReport::Kind::kRaised, "one_more")));
  EXPECT_EQ(HostHistoryRecord::Lost(), before + 1U);
  writer.Close();
  EXPECT_FALSE(writer.Report(Report(HostErrorReport::Kind::kRaised, "late")));
  EXPECT_EQ(HostHistoryRecord::Lost(), before + 1U);
  // Close wrote what waited.
  std::size_t events = 0U;
  while (events < HostErrorHistory::kCapacity) {
    const auto messages = socket.Read(200ms);
    if (messages.empty()) break;
    for (const auto &message : messages)
      if (message.find_object_member("event") != nullptr) ++events;
  }
  EXPECT_EQ(events, HostErrorHistory::kCapacity);
}

// A reference goes out only with a record that was sent.
TEST(HostErrorHistory, OnlyASentRecordGivesItsReference) {
  HistorySocket socket;
  HostErrorHistory writer(socket.root(), 60s);
  const auto error = manyforge::core::MakeError("internal_error");
  EXPECT_FALSE(writer.Record(error, manyforge::core::LogSeverity::kError).has_value());
  socket.Listen();
  const auto reference = writer.Record(error, manyforge::core::LogSeverity::kError);
  ASSERT_TRUE(reference.has_value());
  const auto messages = socket.Read();
  ASSERT_FALSE(messages.empty());
  EXPECT_EQ(At(At(At(messages.back(), "event"), "payload"), "error_reference").as_string(),
            manyforge::core::ErrorReferenceText(*reference));
}

// An episode whose first record was not sent ends without naming one.
TEST(HostErrorHistory, AnEndNamesNoRecordThatWasNotSent) {
  HistorySocket socket;
  const auto before = HostHistoryRecord::Lost();
  HostErrorHistory writer(socket.root(), 1s);
  EXPECT_TRUE(writer.Report(Report(HostErrorReport::Kind::kRaised, "io_rules")));
  const auto by = std::chrono::steady_clock::now() + 5s;
  while (HostHistoryRecord::Lost() == before && std::chrono::steady_clock::now() < by)
    std::this_thread::sleep_for(1ms);
  ASSERT_EQ(HostHistoryRecord::Lost(), before + 1U);
  socket.Listen();
  EXPECT_TRUE(writer.Report(Report(HostErrorReport::Kind::kCleared, "io_rules")));
  writer.Close();
  const CanonicalValue *event = nullptr;
  std::vector<CanonicalValue> messages;
  while (event == nullptr) {
    messages = socket.Read();
    ASSERT_FALSE(messages.empty());
    event = messages.back().find_object_member("event");
  }
  const auto ended = manyforge::core::ErrorFromCanonicalValue(At(At(*event, "payload"), "error"));
  EXPECT_EQ(ended.code, "execution_host_condition_ended");
  ASSERT_NE(ended.cause, nullptr);
  EXPECT_EQ(ended.cause->code, "internal_error");
  EXPECT_EQ(ended.cause->reference, nullptr);
}

// Two threads ending the host: each returns only when what was reported is
// written, so neither exits under the other's close.
TEST(HostErrorHistory, EveryCloserWaitsForTheRecords) {
  HistorySocket socket;
  socket.Listen();
  const auto writer = std::make_shared<HostErrorHistory>(socket.root(), 60s);
  manyforge::roboplan_backend::InstallHostErrorHistory(writer);
  constexpr std::size_t kReports = 32U;
  for (std::size_t index = 0U; index < kReports; ++index)
    manyforge::roboplan_backend::RecordHostCondition("step_" + std::to_string(index),
                                                     manyforge::core::MakeError("internal_error"));
  std::mutex reading;
  const auto close = [&](std::size_t &written) {
    manyforge::roboplan_backend::CloseHostErrorHistory();
    // Every record is in its connection by now, waiting to be accepted.
    const std::lock_guard lock(reading);
    while (!socket.Read(0ms).empty()) ++written;
  };
  std::size_t first = 0U;
  std::size_t second = 0U;
  {
    std::jthread one([&] { close(first); });
    std::jthread two([&] { close(second); });
  }
  // Whichever returned first found all of them.
  EXPECT_EQ(std::max(first, second), kReports);
  EXPECT_EQ(std::min(first, second), 0U);
  // After the close a report is only counted.
  const auto not_taken = manyforge::roboplan_backend::HostReportsNotTaken();
  manyforge::roboplan_backend::RecordHostCondition("late", manyforge::core::MakeError("internal_error"));
  EXPECT_EQ(manyforge::roboplan_backend::HostReportsNotTaken(), not_taken + 1U);
  manyforge::roboplan_backend::InstallHostErrorHistory(nullptr);
}

// Without a writer a report counts and writes no log line.
TEST(HostErrorHistory, AReportWithoutAWriterOnlyCounts) {
  const auto before = manyforge::roboplan_backend::HostReportsNotTaken();
  testing::internal::CaptureStderr();
  manyforge::roboplan_backend::RecordHostCondition("early", manyforge::core::MakeError("internal_error"));
  manyforge::roboplan_backend::ClearHostCondition("early");
  EXPECT_TRUE(testing::internal::GetCapturedStderr().empty());
  EXPECT_EQ(manyforge::roboplan_backend::HostReportsNotTaken(), before + 1U);
}

}  // namespace
