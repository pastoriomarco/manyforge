#include <gtest/gtest.h>

#include <sqlite3.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <exception>
#include <span>
#include <vector>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_private_stream/history_record.hpp>

#include "manyforge_headless/event_historian.hpp"
#include "manyforge_headless/history_records.hpp"

#include <manyforge_program_engine/history_records.hpp>

#include "p4_record_frame.hpp"

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using namespace std::chrono_literals;

/// The application start whose Headless writes through the test stores.
const std::string kStart = "0123456789abcdef";

/// A record's UTC nanoseconds, written in the tests as readable ISO-8601 text.
std::int64_t Utc(const std::string_view wall) {
  const auto utc = HistorianRecordedUtcNs(wall);
  if (!utc) throw std::logic_error("test time is no UTC time");
  return *utc;
}

class TemporaryDirectory final {
public:
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "manyforge-event-historian-XXXXXX")
                       .string();
    buffer_.assign(pattern.begin(), pattern.end());
    buffer_.push_back('\0');
    const auto *created = ::mkdtemp(buffer_.data());
    if (created == nullptr) {
      throw std::runtime_error("historian test mkdtemp failed");
    }
    path_ = created;
  }

  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }

private:
  std::vector<char> buffer_;
  std::filesystem::path path_;
};

// A History directory of its own below ``directory``; the store names its file.
std::filesystem::path HistoryDirectory(const TemporaryDirectory &directory, const std::string &name) {
  const auto path = directory.path() / name;
  std::filesystem::create_directory(path);
  return path;
}

HistorianEvent Event(const std::uint64_t index,
                     std::string component = "manyforge.alarm",
                     std::string event_type = "operator_alarm_activated") {
  return MakeHistorianEvent(
      std::move(component), std::move(event_type), "INFO",
      static_cast<std::int64_t>(100U + index), Utc("2026-08-05T00:00:00Z"),
      CanonicalValue(CanonicalValue::Object{
          {"index", CanonicalValue(static_cast<double>(index))},
      }));
}

HistorianEvent OperationFailureEvent(const std::string &message) {
  auto event = MakeHistorianEvent(
      "manyforge.runtime", "motion_retry_selected", "ERROR", 101,
      Utc("2026-08-05T00:00:00Z"),
      CanonicalValue(CanonicalValue::Object{
          {"schema_version",
           CanonicalValue("manyforge.operation_history_event.v2")},
          {"application_start_id", CanonicalValue(kStart)},
          {"operation_id", CanonicalValue(1.0)},
          {"request_key", CanonicalValue("c0000000000000050000000000000001")},
          {"journal_payload",
           CanonicalValue(CanonicalValue::Object{
               {"operation_state",
                CanonicalValue(CanonicalValue::Object{
                    {"operation_id", CanonicalValue(1.0)},
                    {"program_run_id", CanonicalValue(1.0)},
                    {"participants",
                     CanonicalValue(CanonicalValue::Array{
                         CanonicalValue(CanonicalValue::Object{
                             {"execution_scope",
                              CanonicalValue(CanonicalValue::Object{
                                  {"node_instance_id", CanonicalValue("move")},
                                  {"node_attempt_id",
                                   CanonicalValue(1.0)}})},
                             {"terminal_error",
                              CanonicalValue(CanonicalValue::Object{
                                  {"code", CanonicalValue("planning_failed")},
                                  {"message",
                                   CanonicalValue(message)}})}})})}})}})}}));
  return event;
}

// Partition-retention tests isolate ordinary pruning: each error capture
// protects only its trigger, closes at once and retires the previous one.
HistorianCaptureLimits TriggerOnlyCaptureLimits() {
  HistorianCaptureLimits limits;
  limits.preceding_rows = 0U;
  limits.tail_rows = 0U;
  limits.live_captures = 1U;
  return limits;
}

// Class byte budgets small enough for a test to fill: routine, important,
// node attempts, change log, signal recordings.
HistorianClassBudgets SmallClassBudgets() {
  constexpr std::int64_t kMiB = 1024LL * 1024LL;
  return HistorianClassBudgets{{16 * kMiB, 16 * kMiB, 32 * kMiB, 64 * kMiB, 64 * kMiB}};
}

// A small class budget, expressed in the same serialized bytes as the store.
HistorianClassBudgets TestClassBudget(std::size_t partition, std::int64_t bytes) {
  auto budgets = SmallClassBudgets();
  budgets.record_bytes.at(partition) = bytes;
  return budgets;
}

std::int64_t RecordBytes(const HistorianEvent &event) {
  return static_cast<std::int64_t>(HistorianPersistenceJson(event).size());
}

// The recorded CCLC component incident row (`manyforge.cclc`), as on the
// live Workbench: codes sit in `details`, the summary is not search text.
HistorianEvent ComponentIncidentEvent(std::int64_t index, const std::string &cause, bool closed) {
  const auto incident_id = "incident.arm_robot." + std::to_string(index);
  const CanonicalValue codes(CanonicalValue::Array{CanonicalValue("C2"), CanonicalValue("mode=0"),
                                                   CanonicalValue("state=" + std::to_string(index))});
  CanonicalValue::Object details{
      {"cause_class", CanonicalValue(cause)},
      {"controllable_component_id", CanonicalValue("arm_robot")},
      {"event_kind", CanonicalValue(closed ? "component_incident_acknowledged" : "component_incident")},
      {"incident_id", CanonicalValue(incident_id)},
      {"providers", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                        {"provider_instance_id", CanonicalValue("arm_robot.providerneedle")}})})},
      {"schema_version", CanonicalValue("manyforge.component_incident_event.v2")},
      {"summary", CanonicalValue("Component arm_robot summaryneedle " + cause + ".")},
      {"timeline", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                       {"cause_class", CanonicalValue(cause)}, {"vendor_codes", codes}})})},
      {"vendor_codes", codes}};
  if (closed) details.emplace_back("closure_reason", CanonicalValue("cell_closed_by_operator"));
  return MakeHistorianEvent(
      "manyforge.cclc", closed ? "component_incident_acknowledged" : "component_incident", closed ? "INFO" : "ERROR",
      index, Utc("2026-10-28T00:00:00Z"),
      CanonicalValue(CanonicalValue::Object{
          {"cclc_owner_epoch", CanonicalValue("sha256:epochneedle")},
          {"details", CanonicalValue(std::move(details))},
          {"event_kind", CanonicalValue(closed ? "component_incident_acknowledged" : "component_incident")},
          {"incident_id", CanonicalValue(incident_id)},
          {"schema_version", CanonicalValue("manyforge.cclc_incident_history_event.v2")}}));
}

template <typename Callback>
void ExpectHistorianError(Callback &&callback,
                          const std::string_view expected_code) {
  try {
    callback();
    FAIL() << "expected EventHistorianError " << expected_code;
  } catch (const EventHistorianError &error) {
    EXPECT_EQ(error.code(), expected_code);
  }
}

// Capture the first SQLite connection the store opens on this test thread
// (its writer; the read-only query connection opens after it, OD-454), so a
// test can set a small page limit without a production-only hook.
thread_local sqlite3 *captured_test_database = nullptr;

int CaptureTestDatabase(sqlite3 *database, char **, const sqlite3_api_routines *) {
  if (captured_test_database == nullptr) captured_test_database = database;
  return SQLITE_OK;
}

class ScopedTestDatabaseCapture final {
public:
  ScopedTestDatabaseCapture()
      : entry_(reinterpret_cast<void (*)()>(&CaptureTestDatabase)),
        result_(sqlite3_auto_extension(entry_)) {
    captured_test_database = nullptr;
  }
  ~ScopedTestDatabaseCapture() {
    if (result_ == SQLITE_OK) sqlite3_cancel_auto_extension(entry_);
    captured_test_database = nullptr;
  }
  [[nodiscard]] int result() const { return result_; }
private:
  void (*entry_)();
  int result_;
};

class ControllableStore final : public IEventHistoryStore {
public:
  AppendStatus Append(const HistorianEvent &event) override {
    std::unique_lock lock(mutex_);
    ++append_calls_;
    condition_.notify_all();
    condition_.wait(lock, [this]() { return !blocked_; });
    if (failing_ || failing_ids_.contains(event.event_id)) {
      throw EventHistorianError(core::MakeError(failure_code_));
    }
    const auto encoded =
        content_identity::canonical_json(HistorianEventValue(event));
    const auto found = events_.find(event.event_id);
    if (found != events_.end()) {
      if (found->second != encoded) {
        throw EventHistorianError(
            core::MakeError("historian_event_identity_conflict"));
      }
      return AppendStatus::kDuplicate;
    }
    events_.insert_or_assign(event.event_id, encoded);
    if (event.operation_sequence) operations_.push_back(event.operation_sequence);
    if (event.event_type == "historian_records_lost") {
      loss_rows_.push_back(event);
    }
    return AppendStatus::kStored;
  }

  AppendBatchResult AppendBatch(std::span<const HistorianEvent> events) override {
    {
      std::lock_guard lock(mutex_);
      batch_sizes_.push_back(events.size());
      if (batch_throws_) {
        // A failure of the whole write: nothing of the batch is committed.
        throw EventHistorianError(core::MakeError("historian_storage_busy"));
      }
    }
    return IEventHistoryStore::AppendBatch(events);
  }

  HistorianPage Query(const HistorianQuery &) override {
    return {{}, false, std::nullopt};
  }

  std::optional<HistorianStoredEvent> Read(std::uint64_t) override {
    return std::nullopt;
  }

  void SetBlocked(const bool blocked) {
    std::lock_guard lock(mutex_);
    blocked_ = blocked;
    condition_.notify_all();
  }

  void SetFailing(const bool failing, std::string code = "injected_storage_failure") {
    std::lock_guard lock(mutex_);
    failing_ = failing;
    failure_code_ = std::move(code);
    condition_.notify_all();
  }

  /// Only this record fails, every time it is written.
  void FailEvent(std::string event_id) {
    std::lock_guard lock(mutex_);
    failing_ids_.insert(std::move(event_id));
  }

  void SetBatchThrows(const bool throws) {
    std::lock_guard lock(mutex_);
    batch_throws_ = throws;
  }

  [[nodiscard]] bool Stored(const std::string &event_id) const {
    std::lock_guard lock(mutex_);
    return events_.contains(event_id);
  }

  bool WaitForAppendCalls(const std::size_t expected,
                          const std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, timeout, [this, expected]() {
      return append_calls_ >= expected;
    });
  }

  [[nodiscard]] std::vector<std::uint64_t> Operations() const {
    std::lock_guard lock(mutex_);
    return operations_;
  }

  [[nodiscard]] std::size_t StoredCount() const {
    std::lock_guard lock(mutex_);
    return events_.size();
  }

  [[nodiscard]] std::vector<std::size_t> BatchSizes() const {
    std::lock_guard lock(mutex_);
    return batch_sizes_;
  }

  /// The written loss rows as "<lost_count> <reason_code>".
  [[nodiscard]] std::vector<std::string> LossRows() const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> rows;
    for (const auto &row : loss_rows_) {
      rows.push_back(
          std::to_string(static_cast<std::uint64_t>(
              row.payload.find_object_member("lost_count")->as_number())) +
          " " + row.payload.find_object_member("reason_code")->as_string());
    }
    return rows;
  }

  [[nodiscard]] std::vector<HistorianEvent> LossEvents() const {
    std::lock_guard lock(mutex_);
    return loss_rows_;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  bool blocked_{};
  bool failing_{};
  bool batch_throws_{};
  std::set<std::string> failing_ids_;
  std::string failure_code_{"injected_storage_failure"};
  std::size_t append_calls_{};
  std::vector<std::size_t> batch_sizes_;
  std::vector<std::uint64_t> operations_;
  std::vector<HistorianEvent> loss_rows_;
  std::map<std::string, std::string> events_;
};

TEST(EventHistorian, SqliteStoreIsIdempotentRetainedRestartableAndPaged) {
  TemporaryDirectory directory;
  const auto budgets = TestClassBudget(0,
      RecordBytes(Event(3U)) +
      RecordBytes(Event(4U, "manyforge.scene", "operator_alarm_returned")) +
      RecordBytes(Event(5U)));
  {
    SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, budgets);
    for (std::uint64_t index = 1U; index <= 5U; ++index) {
      const auto status = store.Append(
          Event(index, index % 2U == 0U ? "manyforge.scene" : "manyforge.alarm",
                index == 4U ? "operator_alarm_returned"
                            : "operator_alarm_activated"));
      EXPECT_EQ(status, IEventHistoryStore::AppendStatus::kStored);
    }
    EXPECT_EQ(store.Append(Event(5U)),
              IEventHistoryStore::AppendStatus::kDuplicate);

    auto page = store.Query(
        HistorianQuery{std::nullopt, std::nullopt, {}, {}, std::nullopt, 2U});
    ASSERT_EQ(page.events.size(), 2U);
    EXPECT_TRUE(page.truncated);
    EXPECT_EQ(
        std::get<double>(
            page.events[0].event.payload.as_object().front().second.storage()),
        5.0);
    EXPECT_EQ(
        std::get<double>(
            page.events[1].event.payload.as_object().front().second.storage()),
        4.0);
    ASSERT_TRUE(page.next_before_sequence.has_value());

    const auto next = store.Query(HistorianQuery{
        std::nullopt, std::nullopt, {}, {}, page.next_before_sequence, 2U});
    ASSERT_EQ(next.events.size(), 1U);
    EXPECT_FALSE(next.truncated);
    EXPECT_EQ(std::get<double>(next.events.front()
                                   .event.payload.as_object()
                                   .front()
                                   .second.storage()),
              3.0);

    const auto filtered = store.Query(HistorianQuery{
        std::nullopt,
        std::nullopt,
        {"manyforge.scene"},
        {"operator_alarm_returned"},
        std::nullopt,
        10U,
    });
    ASSERT_EQ(filtered.events.size(), 1U);
    EXPECT_EQ(filtered.events.front().event.event_type,
              "operator_alarm_returned");

    const auto exact = store.Read(4U);
    ASSERT_TRUE(exact.has_value());
    EXPECT_EQ(exact->sequence, 4U);
    EXPECT_EQ(exact->event.event_id,
              Event(4U, "manyforge.scene", "operator_alarm_returned").event_id);
    EXPECT_FALSE(store.Read(2U).has_value());
  }

  SqliteEventHistoryStore reopened(directory.path(), kStart, {}, {}, {}, budgets);
  const auto page = reopened.Query(HistorianQuery{});
  ASSERT_EQ(page.events.size(), 3U);
  EXPECT_EQ(page.events.front().event.event_id, Event(5U).event_id);
}

TEST(EventHistorian, RecordedUtcIsExactAndInvalidHistoryHasNoInventedTime) {
  EXPECT_EQ(HistorianRecordedUtcNs("1970-01-01T00:00:00Z"), 0);
  EXPECT_EQ(HistorianRecordedUtcNs("1970-01-01T01:00:00.000000001+01:00"), 1);
  EXPECT_EQ(HistorianRecordedUtcNs("2262-04-11T23:47:16.854775807Z"), std::numeric_limits<std::int64_t>::max());
  for (const auto bad : {"unknown", "2026-02-30T00:00:00Z", "2026-09-06T12:00:00",
                         "2026-09-06T12:00:60Z", "2262-04-11T23:47:16.854775808Z",
                         "1970-01-01T00:00:00.0000000001Z", "1969-12-31T23:59:59Z"}) {
    SCOPED_TRACE(bad);
    EXPECT_FALSE(HistorianRecordedUtcNs(bad));
  }
}

TEST(EventHistorian, IndexedFiltersFindOlderErrorsAcrossClockDomainsBeforePagination) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto payload = [](std::string clock, std::string message) {
    return CanonicalValue(CanonicalValue::Object{
        {"clock_owner", CanonicalValue(std::move(clock))}, {"message", CanonicalValue(std::move(message))},
        {"detail", CanonicalValue(CanonicalValue::Object{
          {"program_run_id", CanonicalValue(7.0)}, {"action_span_id", CanonicalValue("action.needle")},
          {"branches", CanonicalValue(CanonicalValue::Array{
            CanonicalValue(CanonicalValue::Object{{"operation_id", CanonicalValue(11.0)}}),
            CanonicalValue(CanonicalValue::Object{{"operation_id", CanonicalValue(12.0)}})})}})},
    });
  };
  EXPECT_EQ(store.Append(MakeHistorianEvent("manyforge.kernel", "operation_failed", "ERROR",
      9007199254740992LL, Utc("2026-09-06T12:00:00.000000001Z"), payload("kernel.1", "failed quoted \"gripper\" pose"))),
      IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(store.Append(MakeHistorianEvent("manyforge.composer", "client_incident_activated", "ERROR",
      1, Utc("2026-09-06T12:00:00.000000002Z"), payload("headless.2", "Control connection became unavailable"))),
      IEventHistoryStore::AppendStatus::kStored);
  for (std::uint64_t index = 1; index <= 40; ++index) EXPECT_EQ(store.Append(Event(index)), IEventHistoryStore::AppendStatus::kStored);
  HistorianQuery query;
  query.limit = 1U;
  query.start_utc_ns = HistorianRecordedUtcNs("2026-09-06T12:00:00.000000001Z");
  query.end_utc_ns = HistorianRecordedUtcNs("2026-09-06T12:00:00.000000002Z");
  query.severities = {"ERROR"};
  query.correlations = {{"program_run_id", "7"}, {"operation_id", "12"}, {"action_span_id", "action.needle"}};
  auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events[0].event.component, "manyforge.composer");
  EXPECT_TRUE(page.truncated);
  query.before_sequence = page.next_before_sequence;
  page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events[0].event.component, "manyforge.kernel");
  EXPECT_FALSE(page.truncated);
  query.before_sequence.reset();
  query.search = "\"gripper\"";
  EXPECT_EQ(store.Query(query).events.size(), 1U);
  query.search = "CONNECTION BECAME";
  EXPECT_EQ(store.Query(query).events.size(), 1U);
  query.search = "unmatched";
  EXPECT_TRUE(store.Query(query).events.empty());
  query.search = "ab";
  try {
    static_cast<void>(store.Query(query));
    ADD_FAILURE() << "a two-character search was accepted";
  } catch (const EventHistorianError &error) {
    EXPECT_EQ(error.code(), "historian_query_invalid");
    // The refused filter is the typed problem's path (OD-516 (3.1)).
    const auto *details = core::DetailsOf<link::ErrorDetailsValidationProblemT>(error.error());
    ASSERT_NE(details, nullptr);
    ASSERT_TRUE(details->problem != nullptr);
    EXPECT_EQ(details->problem->path, "query.search");
    EXPECT_EQ(details->problem->problem, core::ProblemKind::too_large);
  }
  query.search.clear();
  query.start_ns = 0;
  ExpectHistorianError([&] { (void)store.Query(query); }, "historian_query_invalid");
  query.clock_owner = "headless.2";
  EXPECT_EQ(store.Query(query).events.size(), 1U);
}

// The nested identities of a Program count record or flight recorder (its
// nodes, its attempts) are neither correlation keys nor search text.
TEST(EventHistorian, ProgramRecordNestedValuesAreNeitherSearchTextNorOwnerIdentities) {
  TemporaryDirectory directory;
  for (const auto version : kProgramRecordTopLevelIdentitySchemaVersions) {
    const auto history = HistoryDirectory(directory, std::string(version));
    CanonicalValue::Object payload{
        {"schema_version", CanonicalValue(std::string(version))},
        {"program_run_id", CanonicalValue(123.0)},
        {"blackboard", CanonicalValue(CanonicalValue::Object{
                           {"operation_id", CanonicalValue(789.0)},
                           {"program_run_id", CanonicalValue(456.0)}})},
    };
    const auto event = MakeHistorianEvent(
        "manyforge.program_runner", "program_failed", "ERROR", 100, Utc("2026-09-08T00:00:00Z"),
        CanonicalValue(std::move(payload)));
    for (const bool reopened : {false, true}) {
      SqliteEventHistoryStore store(history, kStart);
      if (!reopened) {
        EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
      }
      HistorianQuery query;
      query.correlations = {{"program_run_id", "123"}};
      ASSERT_EQ(store.Query(query).events.size(), 1U);
      const auto summary_page = store.QuerySummaries(query);
      const auto& summary = *summary_page.find_object_member("events")
                                 ->as_array()
                                 .front()
                                 .find_object_member("event");
      EXPECT_EQ(summary.find_object_member("program_run_id")->as_string(), "123");
      EXPECT_EQ(content_identity::canonical_json(*summary.find_object_member("operation_id")),
                "null");
      query.correlations = {{"program_run_id", "456"}};
      EXPECT_TRUE(store.Query(query).events.empty());
      query.correlations = {{"operation_id", "789"}};
      EXPECT_TRUE(store.Query(query).events.empty());
      query.correlations.clear();
      // Search covers the producer identities, not user values in the payload.
      query.search = "456";
      EXPECT_TRUE(store.Query(query).events.empty());
      query.search = "123";
      EXPECT_EQ(store.Query(query).events.size(), 1U);
    }
  }
}

TEST(EventHistorian, ClockRegressionsAreNotConfusedWithDelayedOtherOwnersOrOldEvents) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto append = [&](std::int64_t monotonic, std::string_view wall, std::string clock) {
    return store.Append(MakeHistorianEvent("manyforge.test", "clock_test", "INFO", monotonic, Utc(wall),
        CanonicalValue(CanonicalValue::Object{{"clock_owner", CanonicalValue(std::move(clock))}})));
  };
  (void)append(20, "2026-09-06T12:00:00Z", "owner.1");
  (void)append(21, "2026-09-06T11:59:59Z", "owner.1");
  (void)append(10, "2026-09-06T11:59:50Z", "owner.1"); // old delayed record, not a jump
  (void)append(22, "2026-09-05T11:59:50Z", "owner.2"); // unrelated clock
  EXPECT_TRUE(store.Read(2)->wall_clock_regressed);
  EXPECT_FALSE(store.Read(3)->wall_clock_regressed);
  EXPECT_FALSE(store.Read(4)->wall_clock_regressed);
  (void)append(100, "2026-09-06T12:00:10Z", "owner.late");
  (void)append(200, "2026-09-06T12:00:20Z", "owner.late");
  (void)append(150, "2026-09-06T12:00:05Z", "owner.late");
  EXPECT_TRUE(store.Read(7)->wall_clock_regressed); // exact retained predecessor, not maximum timestamp
  (void)append(175, "2026-09-06T12:00:30Z", "owner.late");
  EXPECT_TRUE(store.Read(6)->wall_clock_regressed); // late predecessor proves successor's uncertainty
}

// A Program Reset outcome and a batch's lost records carry no time of their
// own: the Manager stamps them on the host's raw CLOCK_MONOTONIC (the
// Runner's clock, here 41 h of uptime) and files them under the Runner's
// clock owner. A later Headless row (its own event clock, seconds since its
// process started) is another clock and never marks them regressed.
TEST(EventHistorian, RunnerRecordsStampedByTheManagerAreNotRegressedByHeadlessRows) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto events_of = [](const CanonicalValue &record, const std::int64_t now_ns,
                            const std::int64_t now_utc_ns) {
    const auto message = test::P4RecordMessage(record);
    return ProgramRecordEvents(test::P4RecordOf(message), kStart, now_ns, now_utc_ns,
                               [](const std::string &code, const std::string &text) {
                                 throw std::logic_error(code + ": " + text);
                               });
  };
  using Object = CanonicalValue::Object;
  const CanonicalValue reset(Object{
      {"outcome", CanonicalValue("succeeded")},
      {"reset", CanonicalValue(Object{{"reload_initial_scene", CanonicalValue(true)},
                                      {"reset_robot_position", CanonicalValue(false)},
                                      {"reset_stored_values", CanonicalValue(false)},
                                      {"program_run_id", CanonicalValue(nullptr)},
                                      {"program_revision", CanonicalValue(nullptr)},
                                      {"applied_record_digest", CanonicalValue(nullptr)},
                                      {"scene_revision_id", CanonicalValue(nullptr)},
                                      {"scene_content_hash", CanonicalValue(nullptr)},
                                      {"cause_code", CanonicalValue(nullptr)}})},
      {"schema_version", CanonicalValue("manyforge.program_reset_outcome.v1")}});
  const CanonicalValue lost(Object{
      {"application_start_id", CanonicalValue(kStart)},
      {"attempts", CanonicalValue(CanonicalValue::Array{})},
      {"lost_since_last_batch",
       CanonicalValue(Object{{"count", CanonicalValue(2.0)},
                             {"first_lost_utc_ns", CanonicalValue("1797760800000000000")},
                             {"last_lost_utc_ns", CanonicalValue("1797760800500000000")}})},
      {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", CanonicalValue("manyforge.program_node_attempt_batch.v5")}});
  constexpr std::int64_t kUptimeNs = 149690091494874LL;
  auto stamped = events_of(reset, kUptimeNs, Utc("2026-12-20T10:00:00Z"));
  auto lost_events = events_of(lost, kUptimeNs + 1'000'000'000LL, Utc("2026-12-20T10:00:01Z"));
  ASSERT_EQ(stamped.size(), 1U);
  ASSERT_EQ(lost_events.size(), 1U);
  EXPECT_EQ(stamped.front().event_type, "program_reset_finished");
  EXPECT_EQ(lost_events.front().event_type, "historian_records_lost");
  (void)store.Append(std::move(stamped.front()));
  (void)store.Append(std::move(lost_events.front()));
  // Headless's History export audit, two seconds later on its own clock.
  (void)store.Append(MakeHistorianEvent(
      "manyforge.headless", "history_exported", "INFO", 39784451978LL, Utc("2026-12-20T10:00:02Z"),
      CanonicalValue(Object{{"clock_owner", CanonicalValue("headless:" + kStart)}})));
  // The Runner's own records are stamped on the same host clock under the
  // same owner, so the two Manager-stamped rows share their domain.
  EXPECT_EQ(store.Read(1U)->clock_owner, "program_runner:" + kStart);
  EXPECT_EQ(store.Read(2U)->clock_owner, "program_runner:" + kStart);
  EXPECT_EQ(store.Read(3U)->clock_owner, "headless:" + kStart);
  for (const std::uint64_t sequence : {1U, 2U, 3U})
    EXPECT_FALSE(store.Read(sequence)->wall_clock_regressed) << sequence;
}

TEST(EventHistorian, DetailReadsMaximumLegalPrimaryKeyWithoutArithmetic) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    (void)store.Append(Event(1));
  }
  sqlite3 *raw = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(raw, "UPDATE sqlite_sequence SET seq=9007199254740990 WHERE name='historian_events'", nullptr, nullptr, nullptr), SQLITE_OK);
  sqlite3_close(raw);
  SqliteEventHistoryStore store(directory.path(), kStart);
  (void)store.Append(Event(2));
  const auto last = store.Read(9007199254740991ULL);
  ASSERT_TRUE(last);
  EXPECT_EQ(last->event.event_id, Event(2).event_id);
  EXPECT_FALSE(store.Read(9007199254740990ULL));
  ExpectHistorianError([&] { (void)store.Append(Event(3)); }, "historian_sequence_rollover_required");
}

TEST(EventHistorian, LongServiceNanosecondsRemainExactAndRestartable) {
  const auto legacy = Event(1U);
  const auto legacy_persistence = HistorianPersistenceJson(legacy);
  EXPECT_NE(legacy_persistence.find("manyforge.historian_event.v1"),
            std::string::npos);
  EXPECT_NE(legacy_persistence.find("\"occurred_at_ns\":101"),
            std::string::npos);
  const auto legacy_public =
      content_identity::canonical_json(HistorianEventValue(legacy));
  EXPECT_NE(legacy_public.find("manyforge.historian_event.v3"),
            std::string::npos);
  EXPECT_NE(legacy_public.find("\"occurred_at_ns\":\"101\""),
            std::string::npos);

  constexpr std::int64_t timestamp = 9007199254740992LL;
  const auto event =
      MakeHistorianEvent("manyforge.composer", "client_incident_resolved",
                         "INFO", timestamp, Utc("2026-09-04T12:00:00Z"),
                         CanonicalValue(CanonicalValue::Object{
                             {"incident_id", CanonicalValue("incident.1")},
                         }));
  const auto public_value =
      content_identity::canonical_json(HistorianEventValue(event));
  EXPECT_NE(public_value.find("manyforge.historian_event.v3"),
            std::string::npos);
  EXPECT_NE(public_value.find("\"occurred_at_ns\":\"9007199254740992\""),
            std::string::npos);

  TemporaryDirectory directory;
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  }
  SqliteEventHistoryStore reopened(directory.path(), kStart);
  const auto page = reopened.Query(HistorianQuery{});
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().event.occurred_at_ns, timestamp);
}

TEST(EventHistorian, ImportantRetentionSurvivesRoutineChurnAndReportsPrunedCoverage) {
  TemporaryDirectory directory;
  const auto important = MakeHistorianEvent("manyforge.composer", "client_incident_resolved", "INFO", 9,
      Utc("2026-09-05T00:00:00Z"), CanonicalValue(CanonicalValue::Object{
          {"schema_version", CanonicalValue("manyforge.client_incident_event.v2")},
          {"original_severity", CanonicalValue("ERROR")},
          {"message", CanonicalValue("retained gripper fault")},
      }));
  const auto budgets = TestClassBudget(0,
      RecordBytes(Event(19, "manyforge.runtime", "operation_progressed")) +
      RecordBytes(Event(20, "manyforge.runtime", "operation_progressed")));
  {
    SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
    ASSERT_EQ(store.Append(important), IEventHistoryStore::AppendStatus::kStored);
    for (std::uint64_t index = 1; index <= 20; ++index) {
      ASSERT_EQ(store.Append(Event(index, "manyforge.runtime", "operation_progressed")), IEventHistoryStore::AppendStatus::kStored);
      EXPECT_EQ(store.Append(important), IEventHistoryStore::AppendStatus::kDuplicate);
    }
    const auto page = store.Query(HistorianQuery{});
    ASSERT_EQ(page.events.size(), 3U);
    EXPECT_EQ(page.events.front().sequence, 21U); // Duplicates allocate no sequence.
    EXPECT_TRUE(store.Read(1U));
    EXPECT_FALSE(store.Read(2U));
    const auto retention = content_identity::canonical_json(page.retention);
    EXPECT_NE(retention.find("\"pruned_count\":\"18\""), std::string::npos);
    EXPECT_NE(retention.find("\"duration_guaranteed\":false"), std::string::npos);
    HistorianQuery query;
    query.severities = {"ERROR"};
    query.search = "gripper fault";
    ASSERT_EQ(store.Query(query).events.size(), 1U);
  }
  SqliteEventHistoryStore restarted(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
  EXPECT_TRUE(restarted.Read(1U));
  EXPECT_NE(content_identity::canonical_json(restarted.Query(HistorianQuery{}).retention)
      .find("\"pruned_count\":\"18\""), std::string::npos);
}

TEST(EventHistorian, PayloadRetentionPrunesAtTheByteBudget) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, SmallClassBudgets());
  for (std::uint64_t index = 1; index <= 68; ++index) {
    ASSERT_EQ(store.Append(MakeHistorianEvent("manyforge.runtime", "operation_progressed", "INFO",
        static_cast<std::int64_t>(index), Utc("2026-09-05T00:00:00Z"),
        CanonicalValue(CanonicalValue::Object{{"data", CanonicalValue(std::string(250000, 'x'))}}))), IEventHistoryStore::AppendStatus::kStored);
  }
  // 68 * 250011 exceeds the 16 MiB routine budget: exactly one old row is pruned.
  EXPECT_FALSE(store.Read(1U));
  EXPECT_TRUE(store.Read(2U));
  HistorianQuery empty;
  empty.components = {"absent"};
  const auto retention = content_identity::canonical_json(store.Query(empty).retention);
  EXPECT_NE(retention.find("\"pruned_count\":\"1\""), std::string::npos);
  EXPECT_NE(retention.find("\"retained_count\":\"67\""), std::string::npos);
}

TEST(EventHistorian, IndexedSearchReflectsPruningAfterRestart) {
  TemporaryDirectory directory;
  const auto event = [](std::int64_t index, const std::string &tag) {
    return MakeHistorianEvent(
        "manyforge.runtime", "operation_progressed", "INFO", index,
        Utc("2026-09-05T00:00:00Z"),
        CanonicalValue(CanonicalValue::Object{{"message", CanonicalValue(tag)}}));
  };
  const auto check_search = [](SqliteEventHistoryStore &store) {
    HistorianQuery query;
    query.search = "retiredneedle";
    EXPECT_TRUE(store.Query(query).events.empty());
    query.search = "retainedneedle";
    const auto page = store.Query(query);
    ASSERT_EQ(page.events.size(), 1U);
    EXPECT_EQ(page.events.front().sequence, 3U);
  };
  const auto budgets = TestClassBudget(0, RecordBytes(event(2, "other")) + RecordBytes(event(3, "retainedneedle")));
  {
    SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, budgets);
    ASSERT_EQ(store.Append(event(1, "retiredneedle")), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(event(2, "other")), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(event(3, "retainedneedle")), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_FALSE(store.Read(1U));
    check_search(store);
  }
  SqliteEventHistoryStore reopened(directory.path(), kStart, {}, {}, {}, budgets);
  check_search(reopened);
}

TEST(EventHistorian, DerivedIndexTamperIsNotPresentedAsAnIntactRecord) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  { SqliteEventHistoryStore store(directory.path(), kStart); ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored); }
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(database, "UPDATE historian_events SET condition_severity='ERROR'", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  ExpectHistorianError([&] { SqliteEventHistoryStore store(directory.path(), kStart); }, "historian_storage_corrupt");
}

TEST(EventHistorian, SecondaryIndexTamperIsRejectedBeforeQueries) {
  TemporaryDirectory directory;
  for (const bool search : {false, true}) {
    const auto history = HistoryDirectory(directory, search ? "search" : "correlation");
    const auto path = SqliteEventHistoryStore::DatabasePath(history);
    { SqliteEventHistoryStore store(history, kStart); ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored); }
    sqlite3 *database = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
    const std::string sql = search
        ? std::string("INSERT INTO historian_search(rowid,component,event_type,details) VALUES(99,'fake','fake','gripper phantom')")
        : "INSERT INTO historian_event_keys(sequence,kind,value,application_start_id) VALUES(1,'operation_id','operation.fake','" +
              kStart + "')";
    ASSERT_EQ(sqlite3_exec(database, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
    ExpectHistorianError([&] { SqliteEventHistoryStore store(history, kStart); }, "historian_storage_corrupt");
  }
}

TEST(EventHistorian, DiagnosticLossCountersCannotAuthorizeDeletingRetainedEvidence) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  { SqliteEventHistoryStore store(directory.path(), kStart);
    ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(Event(2)), IEventHistoryStore::AppendStatus::kStored); }
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
  // This is only diagnostic provenance. There is no persistent usage counter
  // whose corruption can tell the writer to delete an intact record.
  ASSERT_EQ(sqlite3_exec(database, "UPDATE historian_retention SET pruned_count=10", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  SqliteEventHistoryStore reopened(directory.path(), kStart);
  ASSERT_EQ(reopened.Append(Event(3)), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(reopened.Query(HistorianQuery{}).events.size(), 3U);
  ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(database, "UPDATE historian_retention SET pruned_count=11", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  ExpectHistorianError([&] { static_cast<void>(reopened.Append(Event(4))); }, "historian_storage_changed");
}

TEST(EventHistorian, SearchCoversHumanTextAndIdentitiesButNeverPayloadJson) {
  TemporaryDirectory directory;
  const auto event = MakeHistorianEvent(
      "manyforge.runtime", "stop_event_completed", "WARN", 1, Utc("2026-10-28T00:00:00Z"),
      CanonicalValue(CanonicalValue::Object{
          {"message", CanonicalValue("Gripper closed on \"part\"")},
          {"reason_code", CanonicalValue("grip_lost")},
          {"details", CanonicalValue(CanonicalValue::Object{
                          {"reason", CanonicalValue("finger_blocked")},
                          {"reasons", CanonicalValue(CanonicalValue::Array{CanonicalValue("sensor_stale"),
                                                                           CanonicalValue("quoted \"jaw\" reason")})},
                          {"note", CanonicalValue("hiddenneedle")}})},
          {"subject", CanonicalValue(CanonicalValue::Object{
                          {"subject_id", CanonicalValue("cell.alpha")},
                          {"resource_ids", CanonicalValue(CanonicalValue::Array{CanonicalValue("arm.res1"),
                                                                                CanonicalValue("arm\\joint2")})}})},
          {"journal_payload", CanonicalValue(CanonicalValue::Object{
                                  {"stop_event_id", CanonicalValue(42042.0)},
                                  {"terminal_error", CanonicalValue(CanonicalValue::Object{
                                                         {"code", CanonicalValue("ik_failed")},
                                                         {"message", CanonicalValue("nestedneedle")}})}})},
          {"payload_digest", CanonicalValue("sha256:abcdef0123")}}));
  const auto found = [](SqliteEventHistoryStore &store, const std::string &text) {
    HistorianQuery query;
    query.search = text;
    return store.Query(query).events.size();
  };
  for (const bool reopened : {false, true}) {
    SqliteEventHistoryStore store(directory.path(), kStart);
    if (!reopened) {
      ASSERT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
    }
    for (const auto *text : {"manyforge.runt", "event_compl", "closed on \"part\"", "grip_lost", "finger_blocked",
                             "sensor_stale", "cell.alpha", "arm.res1", "42042", "ik_failed",
                             // Array elements: literal quote and backslash.
                             "quoted \"jaw\" reason", "arm\\joint2"})
      EXPECT_EQ(found(store, text), 1U) << text;
    for (const auto *text : {"hiddenneedle", "nestedneedle", "sha256:abc", "payload_digest", "journal_payload"})
      EXPECT_EQ(found(store, text), 0U) << text;
  }
}

TEST(EventHistorian, DiscoveryAndExportUseBoundedExactContinuations) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  for (int i = 0; i < 5; ++i) {
    (void)store.Append(MakeHistorianEvent("manyforge.runtime", "operation_progressed", "INFO", i,
        Utc("2026-09-06T12:00:00Z"), CanonicalValue(CanonicalValue::Object{
            {"blob", CanonicalValue(std::string(250000, 'x'))},
            {"program_run_id", CanonicalValue(static_cast<double>(i + 1))}})));
  }
  const auto discovery = store.Discover("program_run_id", "", 2);
  EXPECT_EQ(discovery.find_object_member("values")->as_array().size(), 2U);
  EXPECT_EQ(discovery.find_object_member("next_after")->as_string(), "2");
  EXPECT_EQ(store.Discover("program_run_id", "4", 2).find_object_member("values")->as_array().size(), 1U);
  ExpectHistorianError([&] { static_cast<void>(store.Discover("payload_json", "", 32)); }, "historian_query_invalid");
  HistorianQuery query;
  query.limit = 32;
  const auto exported = HistorianExportPageValue(store.QueryExport(query));
  const auto &rows = exported.find_object_member("events")->as_array();
  ASSERT_EQ(rows.size(), 4U); // the byte bound, not only the row count, owns this page
  EXPECT_TRUE(std::get<bool>(exported.find_object_member("truncated")->storage()));
  EXPECT_EQ(std::get<double>(exported.find_object_member("next_before_sequence")->storage()), 2.0);
  EXPECT_LE(content_identity::canonical_json(exported).size(), 1024U * 1024U);
  const auto &event = rows.front();
  EXPECT_EQ(event.find_object_member("persistence_digest")->as_string(),
            content_identity::sha256_digest(HistorianPersistenceJson(store.Read(5)->event)));
}

TEST(EventHistorian, UnselectableHistoricalReferenceValuesCannotStrandDiscovery) {
  TemporaryDirectory directory;
  for (const bool reopened : {false, true}) {
    SqliteEventHistoryStore store(directory.path(), kStart);
    if (!reopened) {
      for (const auto &value : {std::string(""), std::string(2048, 'a'), std::string("run.valid")}) {
        (void)store.Append(MakeHistorianEvent("manyforge.runtime", "diagnostic", "INFO", 1,
            Utc("2026-09-06T12:00:00Z"), CanonicalValue(CanonicalValue::Object{{"program_run_id", CanonicalValue(value)}})));
      }
    }
    const auto discovered = store.Discover("program_run_id", "", 1);
    ASSERT_EQ(discovered.find_object_member("values")->as_array().size(), 1U);
    EXPECT_EQ(discovered.find_object_member("values")->as_array().front().as_string(), "run.valid");
    EXPECT_FALSE(std::get<bool>(discovered.find_object_member("truncated")->storage()));
    EXPECT_EQ(store.Query(HistorianQuery{}).events.size(), 3U); // original evidence remains readable
  }
}

TEST(EventHistorian, ChannelIsTheExactDisplayedComponentNotNestedPayloadText) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  for (const auto &component : {"manyforge.runtime", "manyforge.runtime.child"}) {
    (void)store.Append(MakeHistorianEvent(component, "progress", "INFO", 1,
        Utc("2026-09-06T12:00:00Z"), CanonicalValue(CanonicalValue::Object{
          {"channel", CanonicalValue("unrelated.payload.channel")}})));
  }
  const auto channels = store.Discover("channel", "", 32);
  ASSERT_EQ(channels.find_object_member("values")->as_array().size(), 2U);
  EXPECT_EQ(channels.find_object_member("values")->as_array().front().as_string(), "manyforge.runtime");
  HistorianQuery query;
  query.correlations.emplace("channel", "manyforge.runtime");
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().event.component, "manyforge.runtime");
  query.correlations["channel"] = "unrelated.payload.channel";
  EXPECT_TRUE(store.Query(query).events.empty());
}

TEST(EventHistorian, BusyAndReadonlyStorageNeverClaimsSuccessfulPersistence) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    sqlite3 *blocker = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &blocker), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(blocker, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
    ExpectHistorianError([&] { static_cast<void>(store.Append(Event(1))); }, "historian_storage_busy");
    ASSERT_EQ(sqlite3_exec(blocker, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(blocker), SQLITE_OK);
    EXPECT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored);
  }
  std::filesystem::permissions(path, std::filesystem::perms::owner_read);
  ExpectHistorianError([&] { SqliteEventHistoryStore readonly(directory.path(), kStart); }, "historian_storage_failure");
  std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
  SqliteEventHistoryStore recovered(directory.path(), kStart);
  EXPECT_TRUE(recovered.Read(1U));
}

TEST(EventHistorian, SqlitePageLimitReportsStorageFullAndKeepsCommittedEvents) {
  TemporaryDirectory directory;
  ScopedTestDatabaseCapture capture;
  ASSERT_EQ(capture.result(), SQLITE_OK);
  SqliteEventHistoryStore store(directory.path(), kStart);
  ASSERT_NE(captured_test_database, nullptr);
  ASSERT_EQ(store.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored);

  // SQLite clamps the requested limit to the current page count. The large
  // second event must allocate more pages and returns SQLite's real FULL.
  ASSERT_EQ(sqlite3_exec(captured_test_database, "PRAGMA max_page_count=1", nullptr,
                         nullptr, nullptr), SQLITE_OK);
  const auto second = MakeHistorianEvent(
      "manyforge.runtime", "observation", "INFO", 2, Utc("2026-09-06T12:00:00Z"),
      CanonicalValue(CanonicalValue::Object{{"blob", CanonicalValue(std::string(250000U, 'x'))}}));
  ExpectHistorianError([&] { static_cast<void>(store.Append(second)); },
                       "historian_storage_full");
  EXPECT_TRUE(store.Read(1U));
  EXPECT_FALSE(store.Read(2U));

  ASSERT_EQ(sqlite3_exec(captured_test_database, "PRAGMA max_page_count=131072", nullptr,
                         nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(store.Append(second), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_TRUE(store.Read(2U));
}

TEST(EventHistorian, BatchCommitsTheEventsBeforeAFailureAndRollsBackOnlyTheFailingEvent) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  ASSERT_EQ(store.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored);
  auto conflicting = Event(1U);
  conflicting.payload = CanonicalValue(CanonicalValue::Object{{"index", CanonicalValue("other")}});
  conflicting.payload_json = content_identity::canonical_json(conflicting.payload);
  const std::vector<HistorianEvent> batch{Event(2U), Event(1U), conflicting, Event(3U)};
  const auto result = store.AppendBatch(batch);
  ASSERT_EQ(result.statuses, (std::vector<IEventHistoryStore::AppendStatus>{
                                 IEventHistoryStore::AppendStatus::kStored,
                                 IEventHistoryStore::AppendStatus::kDuplicate}));
  ASSERT_TRUE(result.failure);
  ExpectHistorianError([&] { std::rethrow_exception(result.failure); },
                       "historian_event_identity_conflict");
  EXPECT_EQ(store.Read(2U)->event.event_id, Event(2U).event_id);
  EXPECT_FALSE(store.Read(3U));
  EXPECT_EQ(store.Append(Event(3U)), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(store.Read(3U)->event.event_id, Event(3U).event_id);
}

TEST(EventHistorian, OneTransactionTakesABoundedAmountOfRecordBytes) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  std::vector<HistorianEvent> batch;
  for (std::int64_t index = 1; index <= 40; ++index) {
    batch.push_back(MakeHistorianEvent("manyforge.runtime", "observation", "INFO", index,
                                       Utc("2026-09-24T12:00:00Z"),
                                       CanonicalValue(CanonicalValue::Object{
                                           {"blob", CanonicalValue(std::string(200000U, 'x'))}})));
  }
  const auto first = store.AppendBatch(batch);
  EXPECT_FALSE(first.failure);
  // 4 MiB of records: the event that reaches the bound is the last one taken.
  EXPECT_EQ(first.statuses.size(), 21U);
  const auto rest = store.AppendBatch(std::span<const HistorianEvent>(batch).subspan(first.statuses.size()));
  EXPECT_FALSE(rest.failure);
  EXPECT_EQ(rest.statuses.size(), 19U);
  EXPECT_TRUE(store.Read(40U));
}

TEST(EventHistorian, CloseLeavesTheLogForTheNextOpenInsteadOfWaitingForTheDisk) {
  // OD-484: Close() does not checkpoint; the committed events stay in the
  // write-ahead log and the next open reads them back.
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  const auto wal = std::filesystem::path(path.string() + "-wal");
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(Event(2)), IEventHistoryStore::AppendStatus::kStored);
    store.Close();
  }
  ASSERT_TRUE(std::filesystem::exists(wal));
  EXPECT_GT(std::filesystem::file_size(wal), 0U);
  SqliteEventHistoryStore reopened(directory.path(), kStart);
  EXPECT_EQ(reopened.Query(HistorianQuery{}).events.size(), 2U);
}

TEST(EventHistorian, PinnedWriteAheadLogStopsWritesAtItsBoundInsteadOfGrowing) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  const auto wal = std::filesystem::path(path.string() + "-wal");
  const auto large = [](const std::int64_t index) {
    return MakeHistorianEvent("manyforge.runtime", "observation", "INFO", index,
                              Utc("2026-09-06T12:00:00Z"),
                              CanonicalValue(CanonicalValue::Object{
                                  {"blob", CanonicalValue(std::string(200000U, 'x'))}}));
  };
  SqliteEventHistoryStore store(directory.path(), kStart);
  ASSERT_EQ(store.Append(large(1)), IEventHistoryStore::AppendStatus::kStored);
  // A foreign reader holding a snapshot prevents reclaiming the log.
  sqlite3 *reader = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &reader), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(reader, "BEGIN; SELECT count(*) FROM historian_events;", nullptr, nullptr, nullptr),
            SQLITE_OK);
  bool refused = false;
  for (std::int64_t index = 2; index <= 2000 && !refused; ++index) {
    try {
      static_cast<void>(store.Append(large(index)));
    } catch (const EventHistorianError &error) {
      EXPECT_EQ(error.code(), "historian_storage_busy");
      refused = true;
    }
  }
  EXPECT_TRUE(refused);
  // Bounded: 64 MiB of unreclaimed log plus at most one batch.
  EXPECT_LE(std::filesystem::file_size(wal), 72U * 1024U * 1024U);
  ASSERT_EQ(sqlite3_exec(reader, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(reader), SQLITE_OK);
  EXPECT_EQ(store.Append(large(5000)), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_LE(std::filesystem::file_size(wal), 8U * 1024U * 1024U);
}

TEST(EventHistorian, SummaryPageSelectsListFieldsWithoutPublishingPayload) {
  const auto event = MakeHistorianEvent(
      "manyforge.composer", "client_incident_activated", "ERROR",
      9007199254740992LL, Utc("2026-09-04T10:00:00Z"),
      CanonicalValue(CanonicalValue::Object{
          {"incident_kind", CanonicalValue("control_delayed")},
          {"nested",
           CanonicalValue(CanonicalValue::Object{
               {"diagnostic_blob", CanonicalValue(std::string(32000U, 'x'))},
               {"operation_id", CanonicalValue(9.0)},
           })},
          {"phase", CanonicalValue("resolved")},
          {"program_run_id", CanonicalValue(7.0)},
      }));
  const auto encoded =
      content_identity::canonical_json(HistorianSummaryPageValue(
          HistorianPage{{HistorianStoredEvent{7U, event}}, true, 6U}));

  EXPECT_NE(encoded.find("manyforge.historian_summary_page.v3"),
            std::string::npos);
  EXPECT_NE(encoded.find("manyforge.historian_event_summary.v4"),
            std::string::npos);
  // A v4 summary row has no rendered line (OD-516 (3.7)).
  EXPECT_EQ(encoded.find("\"message\":\"Control delayed resolved\""),
            std::string::npos);
  EXPECT_NE(encoded.find("\"program_run_id\":\"7\""), std::string::npos);
  EXPECT_NE(encoded.find("\"operation_id\":\"9\""), std::string::npos);
  EXPECT_NE(encoded.find("\"occurred_at_ns\":\"9007199254740992\""),
            std::string::npos);
  EXPECT_EQ(encoded.find("diagnostic_blob"), std::string::npos);
  EXPECT_EQ(encoded.find(std::string(1024U, 'x')), std::string::npos);
  // A client incident keeps no typed error: the row has no code and no
  // reason, absent rather than null (C20).
  const auto summary = HistorianSummaryEventValue(event, std::nullopt, std::nullopt, false);
  EXPECT_EQ(summary.find_object_member("code"), nullptr);
  EXPECT_EQ(summary.find_object_member("reason"), nullptr);
}

TEST(EventHistorian, SummaryCarriesTheRecordsOneTypedErrorCodeAndReason) {
  const auto error = [](const std::string &code, const std::optional<std::string> &reason) {
    CanonicalValue::Object value{{"code", CanonicalValue(code)},
                                 {"details", CanonicalValue(CanonicalValue::Object{})},
                                 {"producer", CanonicalValue("kernel")}};
    if (reason) value.emplace_back("reason", CanonicalValue(*reason));
    return CanonicalValue(std::move(value));
  };
  const auto summary = [](const std::string &event_type, CanonicalValue::Object payload) {
    return HistorianSummaryEventValue(
        MakeHistorianEvent("manyforge.test", event_type, "ERROR", 5, Utc("2026-09-04T10:00:00Z"),
                           CanonicalValue(std::move(payload))),
        std::nullopt, std::nullopt, false);
  };
  const auto member = [](const CanonicalValue &value, const std::string_view name) {
    const auto *found = value.find_object_member(name);
    return found == nullptr ? std::string("<absent>") : found->as_string();
  };
  // By event type: a refusal's record keeps its error whole; the record's own
  // `code` member is the record's, the summary takes the error's.
  const auto refused = summary("engine_request_refused",
                               {{"code", CanonicalValue("record_code")},
                                {"error", error("link_frame_too_large", "member_over_capacity")}});
  EXPECT_EQ(member(refused, "code"), "link_frame_too_large");
  EXPECT_EQ(member(refused, "reason"), "member_over_capacity");
  // By alarm definition: the lifecycle row's details.
  const auto alarm = summary(
      "operator_alarm_activated",
      {{"definition_id", CanonicalValue("manyforge.motion.execution_fault")},
       {"details", CanonicalValue(CanonicalValue::Object{
                       {"terminal_error", error("execution_failed", "controller_rejected")}})},
       {"reason", CanonicalValue("operator text, not the error's")}});
  EXPECT_EQ(member(alarm, "code"), "execution_failed");
  EXPECT_EQ(member(alarm, "reason"), "controller_rejected");
  // By payload schema: an operation's first participant's terminal error.
  const auto participant = [](CanonicalValue terminal_error) {
    return CanonicalValue(CanonicalValue::Object{{"terminal_error", std::move(terminal_error)}});
  };
  const auto operation = [&](CanonicalValue::Array participants) {
    return summary("operation_failed",
                   {{"schema_version", CanonicalValue("manyforge.operation_history_event.v3")},
                    {"journal_payload",
                     CanonicalValue(CanonicalValue::Object{
                         {"operation_state", CanonicalValue(CanonicalValue::Object{
                                                 {"participants",
                                                  CanonicalValue(std::move(participants))}})}})}});
  };
  const auto failed = operation({participant(error("planning_failed", "no_solution")),
                                 participant(error("execution_failed", std::nullopt))});
  EXPECT_EQ(member(failed, "code"), "planning_failed");
  EXPECT_EQ(member(failed, "reason"), "no_solution");
  // A first participant without an error: none, though a later one has one.
  const auto first_clean = operation({participant(CanonicalValue(nullptr)),
                                      participant(error("execution_failed", std::nullopt))});
  EXPECT_EQ(first_clean.find_object_member("code"), nullptr);
  EXPECT_EQ(first_clean.find_object_member("reason"), nullptr);
  // The rejection record is the error: its code, no reason.
  const auto rejected =
      summary("alarm_condition_rejected",
              {{"code", CanonicalValue("operator_alarm_scope_full")},
               {"definition_id", CanonicalValue("manyforge.motion.execution_fault")},
               {"schema_version", CanonicalValue("manyforge.alarm_condition_rejection.v2")}});
  EXPECT_EQ(member(rejected, "code"), "operator_alarm_scope_full");
  EXPECT_EQ(rejected.find_object_member("reason"), nullptr);
  // A completed Stop: the first stage that was not carried out, of any covered
  // participant.
  const auto covered = [&](CanonicalValue::Array failed_stages) {
    return CanonicalValue(CanonicalValue::Object{
        {"deviation", CanonicalValue(CanonicalValue::Object{
                          {"failed_stages", CanonicalValue(std::move(failed_stages))}})}});
  };
  const auto refused_stage =
      summary("stop_event_completed",
              {{"journal_payload",
                CanonicalValue(CanonicalValue::Object{
                    {"covered",
                     CanonicalValue(CanonicalValue::Array{
                         CanonicalValue(CanonicalValue::Object{}), covered({}),
                         covered({CanonicalValue(CanonicalValue::Object{
                             {"error", error("motion_interrupt_backend_stop_failed",
                                             "controlled_stop_planner_failed")}})})})}})}});
  EXPECT_EQ(member(refused_stage, "code"), "motion_interrupt_backend_stop_failed");
  EXPECT_EQ(member(refused_stage, "reason"), "controlled_stop_planner_failed");
  // A Stop that ran as asked has none, though it shares the operation
  // records' schema.
  const auto stop = summary("stop_event_completed",
                            {{"schema_version",
                              CanonicalValue("manyforge.operation_history_event.v3")},
                             {"journal_payload", CanonicalValue(CanonicalValue::Object{
                                                     {"result", CanonicalValue("some_failed")}})}});
  EXPECT_EQ(stop.find_object_member("code"), nullptr);
  EXPECT_EQ(stop.find_object_member("reason"), nullptr);
  // An event record carries its event token as `code` and never a reason
  // (OD-561 (3)), though its own payload may name a cause.
  const auto lost = summary("historian_records_lost",
                            {{"code", CanonicalValue("history_records_lost")},
                             {"reason_code", CanonicalValue("historian_queue_overflow")},
                             {"reason", CanonicalValue("not_an_error_reason")}});
  EXPECT_EQ(member(lost, "code"), "history_records_lost");
  EXPECT_EQ(lost.find_object_member("reason"), nullptr);
  // A stored 0.4.2 row of the same type keeps no `code`: the summary has none.
  const auto old_lost = summary("historian_records_lost",
                                {{"message", CanonicalValue("History lost 2 records")}});
  EXPECT_EQ(old_lost.find_object_member("code"), nullptr);
}

TEST(EventHistorian,
     OperationFailureSummaryUsesOriginalErrorAndAttemptWithoutExtraRows) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto event = OperationFailureEvent("No path from authored target");
  EXPECT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  const auto summary =
      HistorianSummaryEventValue(event, std::nullopt, std::nullopt, false);
  EXPECT_EQ(summary.find_object_member("message"), nullptr);
  EXPECT_EQ(summary.find_object_member("severity")->as_string(), "ERROR");
  EXPECT_EQ(summary.find_object_member("operation_id")->as_string(), "1");
  EXPECT_EQ(summary.find_object_member("program_run_id")->as_string(), "1");
  // The first participant's terminal error, a code without a reason.
  EXPECT_EQ(summary.find_object_member("code")->as_string(), "planning_failed");
  EXPECT_EQ(summary.find_object_member("reason"), nullptr);
  const auto page = store.Query({});
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().event.payload, event.payload);
  const auto detail = content_identity::canonical_json(
      HistorianDetailValue(page.events.front()));
  EXPECT_NE(detail.find("planning_failed"), std::string::npos);
  EXPECT_NE(detail.find("\"node_attempt_id\":1"), std::string::npos);
}

TEST(EventHistorian,
     OperationFailureSummaryKeepsNoLineAndTheWholeEvidenceInDetail) {
  // A terminal error's own text has no bound of its own: the payload keeps
  // it whole, and so do the detail and the export (OD-501 (3)).
  const auto long_event = OperationFailureEvent(std::string(9000U, 'x'));
  const auto summary =
      HistorianSummaryEventValue(long_event, std::nullopt, std::nullopt, false);
  EXPECT_EQ(summary.find_object_member("message"), nullptr);
  EXPECT_EQ(summary.find_object_member("schema_version")->as_string(),
            "manyforge.historian_event_summary.v4");
  EXPECT_EQ(long_event.payload.find_object_member("journal_payload")
                ->find_object_member("operation_state")
                ->find_object_member("participants")
                ->as_array()
                .front()
                .find_object_member("terminal_error")
                ->find_object_member("message")
                ->as_string()
                .size(),
            9000U);
  TemporaryDirectory directory;
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    EXPECT_EQ(store.Append(long_event), IEventHistoryStore::AppendStatus::kStored);
  }
  SqliteEventHistoryStore reopened(directory.path(), kStart);
  EXPECT_EQ(reopened.Query({}).events.size(), 1U);
  EXPECT_EQ(reopened.Read(1)->event.payload, long_event.payload);
  EXPECT_NE(content_identity::canonical_json(HistorianDetailValue(*reopened.Read(1)))
                .find(std::string(9000U, 'x')),
            std::string::npos);
}

TEST(EventHistorian, StoredSummariesMatchFullProjectionAcrossFiltersAndPages) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  for (int i = 1; i <= 6; ++i) {
    (void)store.Append(MakeHistorianEvent(
        "manyforge.test", "connection_changed", i % 2 ? "ERROR" : "INFO", i,
        i == 6 ? Utc("2026-09-08T00:00:00Z") : Utc("2026-09-08T00:00:01Z"),
        CanonicalValue(CanonicalValue::Object{{"clock_owner", CanonicalValue("owner.1")},
                                              {"program_run_id", CanonicalValue(3.0)},
                                              {"message", CanonicalValue("searchable message")}})));
  }
  HistorianQuery query;
  query.limit = 1;
  for (int filter = 0; filter < 7; ++filter) {
    if (filter == 1) query.components = {"manyforge."};
    if (filter == 2) query.event_types = {"connection_changed"};
    if (filter == 3) query.correlations = {{"program_run_id", "3"}};
    if (filter == 4) query.search = "searchable";
    if (filter == 5) query.severities = {"ERROR"};
    if (filter == 6) query.clock_owner = "owner.1";
    query.before_sequence.reset();
    do {
      const auto full = store.Query(query);
      EXPECT_EQ(content_identity::canonical_json(store.QuerySummaries(query)),
                content_identity::canonical_json(HistorianSummaryPageValue(full)));
      query.before_sequence = full.next_before_sequence;
    } while (query.before_sequence);
  }
}

TEST(EventHistorian, TamperedSummaryCannotReplaceAnOriginalEvenWithARecomputedDigest) {
  TemporaryDirectory directory;
  for (const bool rehashed : {false, true}) {
    const auto history = HistoryDirectory(directory, rehashed ? "rehashed" : "tampered");
    const auto path = SqliteEventHistoryStore::DatabasePath(history);
    const auto event = Event(1);
    {
      SqliteEventHistoryStore store(history, kStart);
      (void)store.Append(event);
    }
    const std::string summary = "{}";
    const auto event_digest = content_identity::sha256_digest(
        HistorianPersistenceJson(event));
    const auto digest = content_identity::sha256_digest("manyforge.historian-summary.v1\n1\n" +
                                                        event_digest + "\n" + summary);
    sqlite3* database = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
    const std::string sql = "UPDATE historian_events SET summary_json='{}'" +
                            (rehashed ? ",summary_digest='" + digest + "'" : "");
    ASSERT_EQ(sqlite3_exec(database, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
    ExpectHistorianError([&] { SqliteEventHistoryStore rejected(history, kStart); },
                         "historian_storage_corrupt");
  }
}

TEST(EventHistorian, LargeStructuredPayloadsDoNotMakeListOrExportDecodeDiscardedRows) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const CanonicalValue payload(CanonicalValue::Object{
      {"data", CanonicalValue(CanonicalValue::Array(120000, CanonicalValue(0.0)))}});
  for (int i = 1; i <= 32; ++i) {
    (void)store.Append(MakeHistorianEvent("manyforge.test", "diagnostic", "INFO", i,
                                          Utc("2026-09-08T00:00:00Z"), payload));
  }
  HistorianQuery query;
  query.limit = 32;
  const auto summaries = store.QuerySummaries(query);
  EXPECT_EQ(summaries.find_object_member("events")->as_array().size(), 32U);
  EXPECT_LT(content_identity::canonical_json(summaries).size(), 32768U);
  std::uint64_t expected = 32;
  do {
    const auto page = store.QueryExport(query);
    ASSERT_FALSE(page.events.empty());
    EXPECT_LE(page.events.size(), 4U);
    for (const auto& row : page.events) EXPECT_EQ(row.sequence, expected--);
    const auto encoded = HistorianExportPageValue(page);
    EXPECT_EQ(encoded.find_object_member("events")->as_array().size(), page.events.size());
    EXPECT_LE(content_identity::canonical_json(encoded).size(), 1024U * 1024U);
    query.before_sequence = page.next_before_sequence;
  } while (query.before_sequence);
  EXPECT_EQ(expected, 0U);
  EXPECT_EQ(content_identity::canonical_json(store.Read(32)->event.payload),
            content_identity::canonical_json(payload));
}

TEST(EventHistorian, DetailPublishesOnlyTypedSourceBackedSections) {
  const auto event = MakeHistorianEvent(
      "manyforge.execution", "operation_updated", "ERROR", 101,
      Utc("2026-08-05T00:00:00Z"),
      CanonicalValue(CanonicalValue::Object{
          {"blackboard", CanonicalValue(CanonicalValue::Object{
                             {"part_ready", CanonicalValue(true)},
                         })},
          {"application_start_id", CanonicalValue(kStart)},
          {"duration_ns", CanonicalValue(1250.0)},
          {"operation_id", CanonicalValue(1.0)},
          {"record_kind", CanonicalValue("observation")},
          {"schema_version",
           CanonicalValue("manyforge.operation_history_event.v2")},
      }));
  const auto encoded = content_identity::canonical_json(
      HistorianDetailValue(HistorianStoredEvent{7U, event}));
  EXPECT_NE(encoded.find("manyforge.historian_detail.v3"), std::string::npos);
  EXPECT_NE(encoded.find("\"operation_id\":1"), std::string::npos);
  EXPECT_NE(encoded.find("\"application_start_id\":\"" + kStart + "\""), std::string::npos);
  EXPECT_NE(encoded.find("part_ready"), std::string::npos);
  EXPECT_NE(encoded.find("duration_ns"), std::string::npos);
  EXPECT_NE(encoded.find("incident"), std::string::npos);
}

TEST(EventHistorian, SqliteStoreRejectsAliasForeignIdentityAndTamper) {
  TemporaryDirectory directory;
  const auto target_directory = HistoryDirectory(directory, "target");
  const auto target = SqliteEventHistoryStore::DatabasePath(target_directory);
  {
    SqliteEventHistoryStore store(target_directory, kStart);
    EXPECT_EQ(store.Append(Event(1U)),
              IEventHistoryStore::AppendStatus::kStored);
  }
  const auto alias_directory = HistoryDirectory(directory, "alias");
  std::filesystem::create_symlink(target, SqliteEventHistoryStore::DatabasePath(alias_directory));
  ExpectHistorianError([&]() { SqliteEventHistoryStore store(alias_directory, kStart); },
                       "historian_path_invalid");

  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open_v2(target.string().c_str(), &database,
                            SQLITE_OPEN_READWRITE, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(database,
                         "UPDATE historian_events SET payload_json='{}'",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  ExpectHistorianError(
      [&]() { SqliteEventHistoryStore tampered(target_directory, kStart); },
      "historian_storage_corrupt");

  const auto foreign_directory = HistoryDirectory(directory, "foreign");
  const auto foreign = SqliteEventHistoryStore::DatabasePath(foreign_directory);
  ASSERT_EQ(sqlite3_open_v2(foreign.string().c_str(), &database,
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                            nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(database, "CREATE TABLE foreign_table(value TEXT)",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  ExpectHistorianError([&]() { SqliteEventHistoryStore store(foreign_directory, kStart); },
                       "historian_storage_foreign");
}

TEST(EventHistorian,
     AsyncQueueNeverWaitsForStorageAndOverflowDropsCountsAndEndsWhenWrittenEmpty) {
  auto store = std::make_shared<ControllableStore>();
  store->SetBlocked(true);
  testing::internal::CaptureStderr();
  AsyncEventHistorian historian(store, 2U);
  EXPECT_TRUE(historian.Health().available);
  const auto healthy_generation = historian.Health().health_generation;
  EXPECT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));

  EXPECT_TRUE(historian.TryEnqueue(Event(2U)));
  // The full queue drops and counts; neither call waits for storage.
  EXPECT_FALSE(historian.TryEnqueue(Event(3U)));
  EXPECT_FALSE(historian.TryEnqueue(Event(4U)));
  auto health = historian.Health();
  EXPECT_FALSE(health.available);
  ASSERT_TRUE(health.error.has_value());
  EXPECT_EQ(health.error->code, "historian_queue_overflow");
  EXPECT_EQ(health.queue_depth, 2U);
  EXPECT_EQ(health.overflow_count, 2U);
  EXPECT_GT(health.health_generation, healthy_generation);
  // OD-215: the disk check's level.
  EXPECT_TRUE(historian.DiskSignals().queue_full);
  EXPECT_FALSE(historian.DiskSignals().storage_full);

  // Written empty again: the loss episode ends by itself.
  store->SetBlocked(false);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  health = historian.Health();
  EXPECT_TRUE(health.available);
  EXPECT_FALSE(health.error.has_value());
  EXPECT_EQ(health.overflow_count, 2U);
  // The two records written, and the episode's one loss row.
  EXPECT_EQ(store->StoredCount(), 3U);
  EXPECT_EQ(store->LossRows(), (std::vector<std::string>{"2 historian_queue_overflow"}));
  EXPECT_FALSE(store->Stored(Event(3U).event_id));
  EXPECT_FALSE(historian.DiskSignals().queue_full);
  historian.Shutdown();
  // One log line for the whole episode, however many records it dropped.
  const auto log = testing::internal::GetCapturedStderr();
  std::size_t lines = 0U;
  for (auto at = log.find("historian records dropped"); at != std::string::npos;
       at = log.find("historian records dropped", at + 1U)) {
    ++lines;
  }
  EXPECT_EQ(lines, 1U);
}

TEST(EventHistorian, AnEndedLossEpisodeIsPlacedInTheSequenceByOneWarnRow) {
  auto store = std::make_shared<ControllableStore>();
  AsyncEventHistorian historian(store, 4U);
  historian.ReportDeliveryFailure(core::MakeError("historian_projection_failure"));
  historian.ReportDeliveryFailure(core::MakeError("historian_projection_failure"));
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  const auto rows = store->LossEvents();
  ASSERT_EQ(rows.size(), 1U);
  const auto &row = rows.front();
  // WARN, never ERROR: the row starts no failure capture.
  EXPECT_EQ(row.severity, "WARN");
  EXPECT_EQ(row.component, "manyforge.headless.historian");
  EXPECT_EQ(row.event_type, "historian_records_lost");
  EXPECT_EQ(row.payload.find_object_member("lost_count")->as_number(), 2.0);
  EXPECT_EQ(row.payload.find_object_member("reason_code")->as_string(),
            "historian_projection_failure");
  const auto ns = [&row](const char *name) {
    return content_identity::parse_nonnegative_int64(*row.payload.find_object_member(name));
  };
  EXPECT_LE(ns("first_lost_raw_monotonic_ns"), ns("last_lost_raw_monotonic_ns"));
  EXPECT_LE(ns("last_lost_raw_monotonic_ns"), row.occurred_at_ns);
  EXPECT_GT(ns("first_lost_utc_ns"), 0);
  EXPECT_LE(ns("first_lost_utc_ns"), ns("last_lost_utc_ns"));
  EXPECT_TRUE(row.occurred_at_utc_ns.has_value());
  const auto health = historian.Health();
  EXPECT_TRUE(health.available);
  EXPECT_EQ(health.accepted_count, health.delivered_count);
  // A healthy write afterwards adds no further loss row.
  ASSERT_TRUE(historian.TryEnqueue(Event(2U)));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(store->LossEvents().size(), 1U);
  EXPECT_EQ(store->StoredCount(), 3U);
}

TEST(EventHistorian, JournalBurstResumesOnRoomAndCommitsEveryRowInOrder) {
  using Ingest = AsyncEventHistorian::OperationIngest;
  std::mutex mutex;
  std::condition_variable changed;
  bool room = false;
  auto store = std::make_shared<ControllableStore>();
  AsyncEventHistorian historian(store, 2U, 0ms);
  historian.SetOperationRoomWake([&] {
    std::lock_guard lock(mutex);
    room = true;
    changed.notify_one();
  });
  const auto ingest = [&](std::uint64_t sequence) {
    return historian.IngestOperation(sequence, std::to_string(sequence), Event(sequence));
  };
  // Hold a real writer batch: its slots still count. Releasing it before
  // waiting also checks that a room signal already sent is not lost.
  store->SetBlocked(true);
  EXPECT_EQ(ingest(4U), Ingest::kIngested);
  EXPECT_TRUE(store->WaitForAppendCalls(1U, 2s));
  EXPECT_EQ(ingest(9U), Ingest::kIngested);
  EXPECT_EQ(ingest(12U), Ingest::kAwaitingRoom);
  EXPECT_EQ(historian.IngestedOperationSequence(), 9U);
  EXPECT_EQ(historian.CommittedOperationSequence(), 0U);
  EXPECT_FALSE(historian.DiskSignals().queue_full);
  store->SetBlocked(false);
  const auto wait_for_room = [&] {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, 2s, [&] { return std::exchange(room, false); });
  };
  ASSERT_TRUE(wait_for_room());
  EXPECT_GT(historian.CommittedOperationSequence(), 0U);
  const std::vector<std::uint64_t> burst{4, 9, 12, 17, 18, 30, 50, 59, 65, 72, 81, 92};
  for (std::size_t at = 2U; at < burst.size();) {
    const auto result = ingest(burst[at]);
    if (result == Ingest::kAwaitingRoom) {
      EXPECT_EQ(historian.IngestedOperationSequence(), burst[at - 1U]);
      ASSERT_TRUE(wait_for_room());
      continue;
    }
    ASSERT_EQ(result, Ingest::kIngested);
    ++at;
  }
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(store->Operations(), burst);
  EXPECT_EQ(historian.CommittedOperationSequence(), burst.back());
  const auto health = historian.Health();
  EXPECT_TRUE(health.available);
  EXPECT_EQ(health.accepted_count, burst.size());
  EXPECT_EQ(health.delivered_count, burst.size());
  EXPECT_EQ(health.overflow_count, 0U);
  EXPECT_EQ(health.delivery_failure_count, 0U);
  EXPECT_FALSE(historian.DiskSignals().queue_full);
}

TEST(EventHistorian, OperationCursorFollowsCommitAndIgnoresOtherSources) {
  auto store = std::make_shared<ControllableStore>();
  store->SetBlocked(true);
  AsyncEventHistorian historian(store, 4U);
  auto event = Event(1U);
  event.operation_sequence = 17U;
  EXPECT_TRUE(historian.TryEnqueue(std::move(event)));
  EXPECT_TRUE(store->WaitForAppendCalls(1U, 2s));
  EXPECT_EQ(historian.CommittedOperationSequence(), 0U);
  EXPECT_TRUE(historian.TryEnqueue(Event(2U)));
  store->SetBlocked(false);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(historian.CommittedOperationSequence(), 17U);
}

TEST(EventHistorian, DroppedOperationStopsTheCursorAcrossLaterCommits) {
  auto store = std::make_shared<ControllableStore>();
  store->FailEvent(Event(3U).event_id);
  AsyncEventHistorian historian(store, 8U);
  const auto enqueue = [&](std::uint64_t id, std::uint64_t previous, std::uint64_t sequence) {
    auto event = Event(id);
    event.previous_operation_sequence = previous;
    event.operation_sequence = sequence;
    return historian.TryEnqueue(std::move(event));
  };
  ASSERT_TRUE(enqueue(1, 0, 4));
  ASSERT_TRUE(enqueue(2, 4, 9));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(historian.CommittedOperationSequence(), 9U);

  ASSERT_TRUE(enqueue(3, 9, 12));
  ASSERT_TRUE(enqueue(4, 12, 17));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_FALSE(store->Stored(Event(3U).event_id));
  EXPECT_TRUE(store->Stored(Event(4U).event_id));
  EXPECT_EQ(historian.CommittedOperationSequence(), 9U);

  ASSERT_TRUE(enqueue(5, 17, 21));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_TRUE(store->Stored(Event(5U).event_id));
  EXPECT_EQ(historian.CommittedOperationSequence(), 9U);
}

// OD-589 (c): a broken operation chain at the writer latches chain_break
// with the position and both predecessors; W stays below it.
TEST(EventHistorian, ABrokenOperationChainLatchesChainBreak) {
  auto store = std::make_shared<ControllableStore>();
  AsyncEventHistorian historian(store, 8U);
  const auto enqueue = [&](std::uint64_t id, std::uint64_t previous, std::uint64_t sequence) {
    auto event = Event(id);
    event.previous_operation_sequence = previous;
    event.operation_sequence = sequence;
    return historian.TryEnqueue(std::move(event));
  };
  ASSERT_TRUE(enqueue(1, 0, 4));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_FALSE(historian.ChainFailure().has_value());
  ASSERT_TRUE(enqueue(2, 7, 9));
  ASSERT_TRUE(enqueue(3, 9, 12));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(historian.CommittedOperationSequence(), 4U);
  const auto failure = historian.ChainFailure();
  ASSERT_TRUE(failure.has_value());
  EXPECT_EQ(failure->kind, AsyncEventHistorian::OperationChainFailure::Kind::kChainBreak);
  EXPECT_EQ(failure->position, 9U);
  EXPECT_EQ(failure->expected_predecessor, 4U);
  EXPECT_EQ(failure->received_predecessor, 7U);
}

// OD-589 (c), (e): an operation record the writer could not write latches
// writer_loss with the store's cause; the first failure stays.
TEST(EventHistorian, ADroppedOperationRecordLatchesWriterLoss) {
  auto store = std::make_shared<ControllableStore>();
  store->FailEvent(Event(2U).event_id);
  AsyncEventHistorian historian(store, 8U);
  const auto enqueue = [&](std::uint64_t id, std::uint64_t previous, std::uint64_t sequence) {
    auto event = Event(id);
    event.previous_operation_sequence = previous;
    event.operation_sequence = sequence;
    return historian.TryEnqueue(std::move(event));
  };
  ASSERT_TRUE(enqueue(1, 0, 4));
  ASSERT_TRUE(enqueue(2, 4, 9));
  ASSERT_TRUE(enqueue(3, 9, 12));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(historian.CommittedOperationSequence(), 4U);
  const auto failure = historian.ChainFailure();
  ASSERT_TRUE(failure.has_value());
  EXPECT_EQ(failure->kind, AsyncEventHistorian::OperationChainFailure::Kind::kWriterLoss);
  EXPECT_EQ(failure->position, 9U);
  ASSERT_TRUE(failure->cause.has_value());
  EXPECT_EQ(failure->cause->code, "injected_storage_failure");
}

// OD-589 (c): seeded from W, the chain resumes after it: the next ingested
// record names W as its predecessor and W advances from it.
TEST(EventHistorian, ASeededChainResumesAfterTheWrittenWatermark) {
  auto store = std::make_shared<ControllableStore>();
  AsyncEventHistorian historian(store, 8U);
  historian.SeedOperationChain(40U);
  EXPECT_EQ(historian.CommittedOperationSequence(), 40U);
  EXPECT_EQ(historian.IngestedOperationSequence(), 40U);
  EXPECT_EQ(historian.IngestOperation(41U, "41", Event(41U)),
            AsyncEventHistorian::OperationIngest::kIngested);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(historian.CommittedOperationSequence(), 41U);
  EXPECT_FALSE(historian.ChainFailure().has_value());
}

// OD-589 (f): a full queue keeps the operation record with its caller (not
// moved, not dropped, no overflow counted); it goes in once there is room.
TEST(EventHistorian, AFullQueueKeepsAnOperationRecordWithItsCaller) {
  auto store = std::make_shared<ControllableStore>();
  store->SetBlocked(true);
  // The writer keeps the in-flight row in the queue until Append returns.
  AsyncEventHistorian historian(store, 2U, 0ms);
  struct UnblockOnExit {
    ControllableStore &store;
    ~UnblockOnExit() { store.SetBlocked(false); }
  } unblock{*store};
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));
  ASSERT_TRUE(historian.TryEnqueue(Event(2U)));
  ASSERT_EQ(historian.Health().queue_depth, 2U);
  auto held = Event(3U);
  held.operation_sequence = 5U;
  const auto id = held.event_id;
  EXPECT_FALSE(historian.TryEnqueueOrKeep(held));
  EXPECT_EQ(held.event_id, id);
  EXPECT_EQ(historian.Health().overflow_count, 0U);
  store->SetBlocked(false);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  ASSERT_TRUE(historian.TryEnqueueOrKeep(held));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_TRUE(store->Stored(id));
  EXPECT_EQ(historian.CommittedOperationSequence(), 5U);
}

/// A store that forwards (sent is not written) and is answered with W.
class ForwardingStore final : public IEventHistoryStore {
public:
  ForwardingStore() : reply_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {}
  ~ForwardingStore() override { ::close(reply_); }
  AppendStatus Append(const HistorianEvent &) override { return AppendStatus::kForwarded; }
  HistorianPage Query(const HistorianQuery &) override { return {{}, false, std::nullopt}; }
  std::optional<HistorianStoredEvent> Read(std::uint64_t) override { return std::nullopt; }
  int OwnerReplyFd() const override { return reply_; }
  std::optional<std::uint64_t> ServiceOwnerReplies() override {
    std::uint64_t value = 0U;
    [[maybe_unused]] const auto drained = ::read(reply_, &value, sizeof(value));
    return written_.load();
  }
  void Answer(const std::uint64_t written) {
    written_.store(written);
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto raised = ::write(reply_, &one, sizeof(one));
  }

private:
  int reply_;
  std::atomic<std::uint64_t> written_{0U};
};

// OD-589 (c): a forwarded record is delivered, not written: W moves only
// with the owner's answer.
TEST(EventHistorian, AForwardedOperationRecordWaitsForTheOwnersWatermark) {
  auto store = std::make_shared<ForwardingStore>();
  AsyncEventHistorian historian(store, 4U);
  std::mutex mutex;
  std::condition_variable changed;
  bool woken = false;
  historian.SetOperationRoomWake([&] {
    std::lock_guard lock(mutex);
    woken = true;
    changed.notify_one();
  });
  auto event = Event(1U);
  event.operation_sequence = 7U;
  ASSERT_TRUE(historian.TryEnqueue(std::move(event)));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(historian.CommittedOperationSequence(), 0U);
  EXPECT_EQ(historian.Health().delivered_count, 1U);
  {
    std::lock_guard lock(mutex);
    woken = false;
  }
  store->Answer(7U);
  std::unique_lock lock(mutex);
  ASSERT_TRUE(changed.wait_for(lock, 2s, [&] { return woken; }));
  EXPECT_EQ(historian.CommittedOperationSequence(), 7U);
}

TEST(EventHistorian, FailedWriteDropsAndCountsItsRecordAndTheWriterContinues) {
  auto store = std::make_shared<ControllableStore>();
  store->SetFailing(true, "historian_storage_full");
  AsyncEventHistorian historian(store, 4U);
  EXPECT_TRUE(historian.TryEnqueue(Event(1U)));
  // The failed record is dropped, not retried: the queue is empty again.
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  const auto failed = historian.Health();
  EXPECT_FALSE(failed.available);
  ASSERT_TRUE(failed.error.has_value());
  EXPECT_EQ(failed.error->code, "historian_storage_full");
  EXPECT_EQ(failed.delivery_failure_count, 1U);
  EXPECT_EQ(failed.queue_depth, 0U);
  EXPECT_EQ(store->StoredCount(), 0U);
  // OD-215: a write that found the disk full; one record is not a full queue.
  EXPECT_TRUE(historian.DiskSignals().storage_full);
  EXPECT_FALSE(historian.DiskSignals().queue_full);

  // A loss stays reported until History writes again with an empty queue.
  store->SetFailing(false);
  EXPECT_FALSE(historian.Health().available);
  EXPECT_TRUE(historian.TryEnqueue(Event(2U)));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  const auto recovered = historian.Health();
  EXPECT_TRUE(recovered.available);
  EXPECT_FALSE(recovered.error.has_value());
  EXPECT_EQ(recovered.delivery_failure_count, 1U);
  // Event 2 and the episode's loss row.
  EXPECT_EQ(store->StoredCount(), 2U);
  EXPECT_EQ(store->LossRows(), (std::vector<std::string>{"1 historian_storage_full"}));
  EXPECT_FALSE(store->Stored(Event(1U).event_id));
  EXPECT_FALSE(historian.DiskSignals().storage_full);
}

// OD-215: "queue full" ends when the queue is empty again, even when its
// writes failed (the loss episode goes on): a store failing for another
// reason cannot hold the disk check's stop.
TEST(EventHistorian, QueueFullLevelEndsWhenTheQueueIsEmptyEvenIfWritesFail) {
  auto store = std::make_shared<ControllableStore>();
  store->SetBlocked(true);
  store->SetFailing(true);
  testing::internal::CaptureStderr();
  AsyncEventHistorian historian(store, 2U);
  EXPECT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));
  EXPECT_TRUE(historian.TryEnqueue(Event(2U)));
  EXPECT_FALSE(historian.TryEnqueue(Event(3U)));
  EXPECT_TRUE(historian.DiskSignals().queue_full);
  store->SetBlocked(false);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_FALSE(historian.DiskSignals().queue_full);
  EXPECT_FALSE(historian.Health().available);
  historian.Shutdown();
  static_cast<void>(testing::internal::GetCapturedStderr());
}

TEST(EventHistorian, ARecordThatAlwaysFailsIsDroppedAloneAndLaterRecordsAreWritten) {
  auto store = std::make_shared<ControllableStore>();
  store->FailEvent(Event(2U).event_id);
  store->SetBlocked(true);
  AsyncEventHistorian historian(store, 8U);
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));
  // Queued behind the blocked write: they share the next batch, where the
  // record that fails rolls back alone and the one after it waits.
  ASSERT_TRUE(historian.TryEnqueue(Event(2U)));
  ASSERT_TRUE(historian.TryEnqueue(Event(3U)));
  store->SetBlocked(false);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  const auto health = historian.Health();
  EXPECT_TRUE(store->Stored(Event(1U).event_id));
  EXPECT_FALSE(store->Stored(Event(2U).event_id));
  EXPECT_TRUE(store->Stored(Event(3U).event_id));
  EXPECT_EQ(health.delivery_failure_count, 1U);
  // Events 1 and 3, and the episode's loss row.
  EXPECT_EQ(health.delivered_count, 3U);
  EXPECT_EQ(store->LossRows(), (std::vector<std::string>{"1 injected_storage_failure"}));
  // Event 3 was written after the loss and left the queue empty.
  EXPECT_TRUE(health.available);
}

TEST(EventHistorian, AFailedWriteDropsTheWholeBatchItAttempted) {
  auto store = std::make_shared<ControllableStore>();
  store->SetBlocked(true);
  AsyncEventHistorian historian(store, 8U);
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));
  for (std::uint64_t index = 2U; index <= 4U; ++index) {
    ASSERT_TRUE(historian.TryEnqueue(Event(index)));
  }
  // The blocked write of event 1 completes; the next write fails as a whole.
  store->SetBatchThrows(true);
  store->SetBlocked(false);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  auto health = historian.Health();
  EXPECT_FALSE(health.available);
  ASSERT_TRUE(health.error.has_value());
  EXPECT_EQ(health.error->code, "historian_storage_busy");
  EXPECT_EQ(health.delivery_failure_count, 3U);
  EXPECT_EQ(health.queue_depth, 0U);
  EXPECT_EQ(store->StoredCount(), 1U);

  store->SetBatchThrows(false);
  ASSERT_TRUE(historian.TryEnqueue(Event(5U)));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  health = historian.Health();
  EXPECT_TRUE(health.available);
  // Events 1 and 5, and the episode's loss row.
  EXPECT_EQ(store->StoredCount(), 3U);
  EXPECT_EQ(store->LossRows(), (std::vector<std::string>{"3 historian_storage_busy"}));
  EXPECT_TRUE(store->Stored(Event(5U).event_id));
}

TEST(EventHistorian, WriterCommitsWhatArrivesWithinTheGapTogether) {
  auto store = std::make_shared<ControllableStore>();
  AsyncEventHistorian historian(store, 64U, 200ms);
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  for (std::uint64_t index = 2U; index <= 11U; ++index) {
    ASSERT_TRUE(historian.TryEnqueue(Event(index)));
  }
  // A repeated identity still waiting in the queue is recognized by content.
  ASSERT_TRUE(historian.TryEnqueue(Event(11U)));
  auto conflicting = Event(11U);
  conflicting.payload = CanonicalValue(CanonicalValue::Object{{"index", CanonicalValue("other")}});
  conflicting.payload_json = content_identity::canonical_json(conflicting.payload);
  EXPECT_THROW(static_cast<void>(historian.TryEnqueue(conflicting)), EventHistorianError);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_EQ(store->BatchSizes(), (std::vector<std::size_t>{1U, 10U}));
  EXPECT_EQ(store->StoredCount(), 11U);
  const auto health = historian.Health();
  EXPECT_EQ(health.delivered_count, 11U);
  EXPECT_EQ(health.duplicate_count, 1U);
  EXPECT_TRUE(health.available);
}

// OD-673 (5): the writer moves its batch out of the queue instead of copying
// it under the lock. A record in flight still counts against the capacity and
// is still recognized by content as a repeat; a conflicting repeat is refused.
TEST(EventHistorian, ARecordInFlightCountsAgainstTheCapacityAndIsRecognizedAsARepeat) {
  auto store = std::make_shared<ControllableStore>();
  store->SetBlocked(true);
  AsyncEventHistorian historian(store, 2U, 0ms);
  struct UnblockOnExit {
    ControllableStore &store;
    ~UnblockOnExit() { store.SetBlocked(false); }
  } unblock{*store};
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));  // event 1 is in flight
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));     // the same content: a repeat
  auto conflicting = Event(1U);
  conflicting.payload = CanonicalValue(CanonicalValue::Object{{"index", CanonicalValue("other")}});
  conflicting.payload_json = content_identity::canonical_json(conflicting.payload);
  EXPECT_THROW(static_cast<void>(historian.TryEnqueue(conflicting)), EventHistorianError);
  ASSERT_TRUE(historian.TryEnqueue(Event(2U)));
  EXPECT_EQ(historian.Health().queue_depth, 2U);
  EXPECT_FALSE(historian.TryEnqueue(Event(3U)));  // full: 1 in flight, 2 queued
  EXPECT_EQ(historian.Health().overflow_count, 1U);
  store->SetBlocked(false);
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  EXPECT_TRUE(store->Stored(Event(1U).event_id));
  EXPECT_TRUE(store->Stored(Event(2U).event_id));
  EXPECT_EQ(historian.Health().duplicate_count, 1U);
  EXPECT_EQ(historian.Health().queue_depth, 0U);
}

/// A store that commits at most `bound` records per write (a store's
/// transaction bound), in the order it was given them; a held record's write
/// waits until it is released.
class PrefixStore final : public IEventHistoryStore {
public:
  explicit PrefixStore(const std::size_t bound) : bound_(bound) {}
  AppendStatus Append(const HistorianEvent &event) override {
    std::unique_lock lock(mutex_);
    ++append_calls_;
    condition_.notify_all();
    condition_.wait(lock, [&]() { return !held_.contains(event.event_id); });
    order_.push_back(event.event_id);
    return AppendStatus::kStored;
  }
  void Hold(std::string event_id) {
    std::lock_guard lock(mutex_);
    held_.insert(std::move(event_id));
  }
  void Release(const std::string &event_id) {
    std::lock_guard lock(mutex_);
    held_.erase(event_id);
    condition_.notify_all();
  }
  bool WaitForAppendCalls(const std::size_t expected, const std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, timeout, [&]() { return append_calls_ >= expected; });
  }
  AppendBatchResult AppendBatch(std::span<const HistorianEvent> events) override {
    return IEventHistoryStore::AppendBatch(events.first(std::min(events.size(), bound_)));
  }
  HistorianPage Query(const HistorianQuery &) override { return {{}, false, std::nullopt}; }
  std::optional<HistorianStoredEvent> Read(std::uint64_t) override { return std::nullopt; }
  [[nodiscard]] std::vector<std::string> Order() const {
    std::lock_guard lock(mutex_);
    return order_;
  }

private:
  const std::size_t bound_;
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::set<std::string> held_;
  std::size_t append_calls_{};
  std::vector<std::string> order_;
};

// OD-673 (5): what a write did not confirm goes back to the queue's front and
// is written next, in order, before anything that arrived meanwhile.
TEST(EventHistorian, AnUnconfirmedTailIsWrittenNextInOrder) {
  auto store = std::make_shared<PrefixStore>(2U);
  AsyncEventHistorian historian(store, 16U, 200ms);
  std::vector<std::string> expected;
  for (std::uint64_t index = 1U; index <= 5U; ++index) {
    ASSERT_TRUE(historian.TryEnqueue(Event(index)));
    expected.push_back(Event(index).event_id);
  }
  ASSERT_TRUE(historian.WaitUntilIdle(5s));
  EXPECT_EQ(store->Order(), expected);
  const auto health = historian.Health();
  EXPECT_EQ(health.delivered_count, 5U);
  EXPECT_EQ(health.queue_depth, 0U);
  EXPECT_TRUE(health.available);
}

// OD-673 (5): a partial batch held in its write, records arriving
// meanwhile, a Stop record taking the Stop share and a shutdown: the
// confirmed records are freed outside the lock, the unconfirmed tail is
// written next in order before what arrived, and nothing is lost but what
// the full queue refused.
TEST(EventHistorian, AHeldPartialBatchWithArrivalsAndAStopRecordDrainsInOrderAtShutdown) {
  auto store = std::make_shared<PrefixStore>(2U);
  const auto stop = [](const std::uint64_t index) {
    return Event(index, "manyforge.runtime", "stop_event_accepted");
  };
  store->Hold(Event(1U).event_id);
  store->Hold(Event(2U).event_id);
  struct ReleaseOnExit {
    PrefixStore &store;
    ~ReleaseOnExit() {
      store.Release(Event(1U).event_id);
      store.Release(Event(2U).event_id);
    }
  } release{*store};
  testing::internal::CaptureStderr();  // the loss line
  AsyncEventHistorian historian(store, 4U, 0ms);
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));  // {1} in flight, held
  for (std::uint64_t index = 2U; index <= 4U; ++index)
    ASSERT_TRUE(historian.TryEnqueue(Event(index)));
  EXPECT_FALSE(historian.TryEnqueue(Event(5U)));  // full
  ASSERT_TRUE(historian.TryEnqueue(stop(10U)));   // the Stop share
  store->Release(Event(1U).event_id);
  ASSERT_TRUE(store->WaitForAppendCalls(2U, 2s));  // {2, 3, 4, stop 10} in flight, held at 2
  EXPECT_EQ(historian.Health().queue_depth, 4U);
  EXPECT_FALSE(historian.TryEnqueue(Event(6U)));  // the batch in flight still fills the queue
  ASSERT_TRUE(historian.TryEnqueue(stop(11U)));
  EXPECT_EQ(historian.Health().queue_depth, 5U);
  store->Release(Event(2U).event_id);
  historian.Shutdown();
  static_cast<void>(testing::internal::GetCapturedStderr());
  // Then the loss row of the two refused records.
  auto order = store->Order();
  ASSERT_EQ(order.size(), 7U);
  order.pop_back();
  EXPECT_EQ(order, (std::vector<std::string>{Event(1U).event_id, Event(2U).event_id, Event(3U).event_id,
                                             Event(4U).event_id, stop(10U).event_id, stop(11U).event_id}));
  const auto health = historian.Health();
  EXPECT_EQ(health.overflow_count, 2U);
  EXPECT_EQ(health.queue_depth, 0U);
}

// OD-215 with OD-673 (5): a full queue drains while a producer refills it
// at each room wake. Each batch's bookkeeping (the queue-full end, the room
// decision) is done under the lock before its records are freed outside it,
// so a refill never hides the empty queue: "queue full" ends, and the room
// wake is delivered.
TEST(EventHistorian, AFullQueueDrainedWhileAProducerRefillsEndsQueueFullAndWakesForRoom) {
  using Ingest = AsyncEventHistorian::OperationIngest;
  auto store = std::make_shared<ControllableStore>();
  store->SetBlocked(true);
  struct UnblockOnExit {
    ControllableStore &store;
    ~UnblockOnExit() { store.SetBlocked(false); }
  } unblock{*store};
  testing::internal::CaptureStderr();  // the loss line
  AsyncEventHistorian historian(store, 2U, 0ms);
  std::mutex mutex;
  std::condition_variable changed;
  std::size_t wakes = 0U;
  std::uint64_t refill = 100U;
  historian.SetOperationRoomWake([&] {
    {
      std::lock_guard lock(mutex);
      ++wakes;
      changed.notify_one();
    }
    if (refill < 103U)
      static_cast<void>(historian.TryEnqueue(Event(refill++)));  // the producer refills at once
  });
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));  // {1} in flight
  ASSERT_TRUE(historian.TryEnqueue(Event(2U)));
  EXPECT_FALSE(historian.TryEnqueue(Event(3U)));  // full: lost
  EXPECT_TRUE(historian.DiskSignals().queue_full);
  EXPECT_EQ(historian.IngestOperation(4U, "4", Event(4U)), Ingest::kAwaitingRoom);
  store->SetBlocked(false);
  {
    std::unique_lock lock(mutex);
    ASSERT_TRUE(changed.wait_for(lock, 2s, [&] { return wakes > 0U; }));
  }
  ASSERT_TRUE(historian.WaitUntilIdle(5s));
  EXPECT_FALSE(historian.DiskSignals().queue_full);
  EXPECT_TRUE(store->Stored(Event(2U).event_id));
  EXPECT_TRUE(store->Stored(Event(100U).event_id));
  EXPECT_EQ(historian.Health().queue_depth, 0U);
  historian.Shutdown();
  static_cast<void>(testing::internal::GetCapturedStderr());
}

TEST(EventHistorian, ProjectionFailureIsCountedAsALossThatTheNextWriteEnds) {
  auto store = std::make_shared<ControllableStore>();
  AsyncEventHistorian historian(store, 2U);
  historian.ReportDeliveryFailure(core::MakeError("historian_projection_failure"));
  const auto failure = historian.Health();
  EXPECT_FALSE(failure.available);
  ASSERT_TRUE(failure.error.has_value());
  EXPECT_EQ(failure.error->code, "historian_projection_failure");
  EXPECT_EQ(failure.delivery_failure_count, 1U);
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(historian.WaitUntilIdle(2s));
  const auto recovered = historian.Health();
  EXPECT_TRUE(recovered.available);
  EXPECT_FALSE(recovered.error.has_value());
  EXPECT_GT(recovered.health_generation, failure.health_generation);
  EXPECT_EQ(recovered.delivery_failure_count, 1U);
}

TEST(EventHistorian, AlarmLifecycleEnvelopeRetainsOwnerCallerAndSubject) {
  AlarmLifecycleFact fact{
      "operator_alarm_acknowledged",
      "manyforge.scene.pose_apply_fault",
      "condition-one",
      "activation-one",
      AlarmSubject{"object", "box", {"resource.arm.a"}},
      AlarmLifecycleState::kActiveUnacknowledged,
      AlarmLifecycleState::kActiveAcknowledged,
      2U,
      7U,
      "alarm.owner.epoch.1",
      100U,
      Utc("2026-08-05T00:00:00Z"),
      "scene.source",
      "scene.epoch.1",
      3U,
      AlarmCallerAttribution{"0123456789abcdef0123456789abcdef",
                             "operator_ui", "http", "externally_authenticated",
                             "principal.operator", std::nullopt, std::nullopt},
      "inspected",
      CanonicalValue(CanonicalValue::Object{}),
      CanonicalValue(CanonicalValue::Object{}),
  };
  const auto event = MakeAlarmLifecycleHistorianEvent(fact);
  const auto encoded =
      content_identity::canonical_json(HistorianEventValue(event));
  EXPECT_EQ(event.component, "manyforge.alarm");
  EXPECT_EQ(event.severity, "INFO");
  EXPECT_NE(encoded.find("resource.arm.a"), std::string::npos);
  EXPECT_NE(encoded.find("principal.operator"), std::string::npos);
  EXPECT_NE(encoded.find("alarm.owner.epoch.1"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Failure capture: bounded protection of already-durable rows around errors.

HistorianEvent RoutineEvent(const std::uint64_t index) {
  return Event(index, "manyforge.runtime", "operation_progressed");
}

HistorianEvent ErrorEvent(const std::uint64_t index) {
  return MakeHistorianEvent(
      "manyforge.runtime", "execute_failed", "ERROR",
      static_cast<std::int64_t>(100U + index), Utc("2026-08-05T00:00:00Z"),
      CanonicalValue(CanonicalValue::Object{
          {"index", CanonicalValue(static_cast<double>(index))},
          {"message", CanonicalValue("controller rejected trajectory")},
      }));
}

HistorianCaptureLimits SmallCaptureLimits() {
  HistorianCaptureLimits limits;
  limits.preceding_rows = 3U;
  limits.preceding_bytes = 1024LL * 1024LL;
  limits.tail_rows = 2U;
  limits.tail_duration = 1000ms;
  limits.capture_bytes = 2LL * 1024LL * 1024LL;
  limits.live_captures = 2U;
  limits.protected_bytes = 8LL * 1024LL * 1024LL;
  limits.recorded_triggers = 2U;
  return limits;
}

struct FakeWriterClock {
  std::int64_t now_ns{1'000'000'000};
  HistorianWriterClock Clock() {
    return [this] { return now_ns; };
  }
};

const CanonicalValue &Field(const CanonicalValue &value, std::string_view name) {
  const auto *field = value.find_object_member(name);
  if (field == nullptr) throw std::runtime_error("missing field " + std::string(name));
  return *field;
}

std::vector<CanonicalValue> CaptureList(SqliteEventHistoryStore &store) {
  const auto page = store.Captures(std::nullopt, 32U);
  return Field(page, "captures").as_array();
}

std::string CaptureState(const std::filesystem::path &path, std::int64_t capture_id) {
  sqlite3 *database = nullptr;
  if (sqlite3_open_v2(path.c_str(), &database, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    throw std::runtime_error("capture state read failed");
  }
  sqlite3_stmt *statement = nullptr;
  sqlite3_prepare_v2(database, "SELECT state FROM historian_captures WHERE capture_id=?", -1, &statement, nullptr);
  sqlite3_bind_int64(statement, 1, capture_id);
  std::string state = sqlite3_step(statement) == SQLITE_ROW
      ? reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)) : "absent";
  sqlite3_finalize(statement);
  sqlite3_close(database);
  return state;
}

TEST(EventHistorian, FailureCaptureRetainsItsCauseAndBoundedContextAcrossPartitions) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(),
                                clock.Clock(), {}, TestClassBudget(0, 4 * RecordBytes(RoutineEvent(30))));
  for (std::uint64_t index = 1; index <= 6; ++index) ASSERT_EQ(store.Append(RoutineEvent(index)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(ErrorEvent(7)), IEventHistoryStore::AppendStatus::kStored);
  for (std::uint64_t index = 8; index <= 30; ++index) ASSERT_EQ(store.Append(RoutineEvent(index)), IEventHistoryStore::AppendStatus::kStored);

  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  const auto &capture = captures.front();
  EXPECT_EQ(Field(capture, "capture_id").as_string(), "1");
  EXPECT_EQ(Field(capture, "state").as_string(), "closed");
  EXPECT_EQ(Field(capture, "close_reason").as_string(), "tail_rows");
  EXPECT_EQ(Field(capture, "first_sequence").as_number(), 4.0);
  EXPECT_EQ(Field(capture, "trigger_sequence").as_number(), 7.0);
  EXPECT_EQ(Field(capture, "last_sequence").as_number(), 9.0);
  EXPECT_EQ(Field(capture, "preceding_limit").as_string(), "rows");
  EXPECT_EQ(Field(capture, "retained_rows").as_number(), 6.0);
  EXPECT_EQ(Field(capture, "coverage").as_string(), "complete");
  EXPECT_EQ(Field(Field(capture, "trigger"), "event_type").as_string(), "execute_failed");

  // Routine churn pruned everything else but never the protected window or
  // its (important-partition) cause.
  for (std::uint64_t sequence = 4; sequence <= 9; ++sequence) EXPECT_TRUE(store.Read(sequence)) << sequence;
  EXPECT_FALSE(store.Read(3U));
  EXPECT_FALSE(store.Read(10U));
  HistorianQuery query;
  query.capture_id = 1U;
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 6U);
  EXPECT_EQ(page.events.front().sequence, 9U);
  EXPECT_EQ(page.events.back().sequence, 4U);
  const auto exported = content_identity::canonical_json(HistorianExportPageValue(store.QueryExport(query)));
  EXPECT_NE(exported.find("\"contents\":\"retained_event_context\""), std::string::npos);
  EXPECT_NE(exported.find("\"capture_id\":\"1\""), std::string::npos);
  const auto retention = content_identity::canonical_json(page.retention);
  EXPECT_NE(retention.find("\"schema_version\":\"manyforge.historian_retention.v6\""), std::string::npos);
  EXPECT_NE(retention.find("\"protected_count\":\"6\""), std::string::npos);
  query.capture_id = 99U;
  ExpectHistorianError([&] { static_cast<void>(store.Query(query)); }, "historian_capture_not_found");
}

TEST(EventHistorian, FailureBurstJoinsTheOpenCaptureWithoutExtendingItsLimits) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(),
                                clock.Clock());
  ASSERT_EQ(store.Append(RoutineEvent(1)), IEventHistoryStore::AppendStatus::kStored);
  for (std::uint64_t index = 2; index <= 5; ++index) ASSERT_EQ(store.Append(ErrorEvent(index)), IEventHistoryStore::AppendStatus::kStored);
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 2U);  // Newest first.
  const auto &first = captures.back();
  // Trigger 2 opened it; 3 and 4 joined and filled the two-row tail.
  EXPECT_EQ(Field(first, "trigger_sequence").as_number(), 2.0);
  EXPECT_EQ(Field(first, "last_sequence").as_number(), 4.0);
  EXPECT_EQ(Field(first, "trigger_count").as_number(), 3.0);
  EXPECT_EQ(Field(first, "recorded_triggers").as_array().size(), 2U);
  EXPECT_EQ(Field(first, "unrecorded_trigger_count").as_number(), 1.0);
  EXPECT_EQ(Field(first, "state").as_string(), "closed");
  // The next error opened a new, overlapping capture after closure.
  const auto &second = captures.front();
  EXPECT_EQ(Field(second, "trigger_sequence").as_number(), 5.0);
  EXPECT_EQ(Field(second, "first_sequence").as_number(), 2.0);
  EXPECT_EQ(Field(second, "state").as_string(), "open");
  const auto retention = content_identity::canonical_json(store.Query(HistorianQuery{}).retention);
  // Five rows are protected once each even though rows 2..4 are shared.
  EXPECT_NE(retention.find("\"protected_count\":\"5\""), std::string::npos);
}

TEST(EventHistorian, IncidentResolutionKeepsItsConditionSeverityButIsNotAFailureTrigger) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(),
                                clock.Clock());
  const auto incident = [](const std::uint64_t index, const std::string &phase) {
    return MakeHistorianEvent(
        "manyforge.composer", "client_incident_" + phase, phase == "resolved" ? "INFO" : "ERROR",
        static_cast<std::int64_t>(100U + index), Utc("2026-09-24T12:00:00Z"),
        CanonicalValue(CanonicalValue::Object{
            {"incident_kind", CanonicalValue("viewer_scene_unverified")},
            {"original_severity", CanonicalValue("ERROR")},
            {"phase", CanonicalValue(phase)},
            {"schema_version", CanonicalValue("manyforge.client_incident_event.v2")},
        }));
  };
  // A resolution alone opens nothing.
  ASSERT_EQ(store.Append(incident(1, "resolved")), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_TRUE(CaptureList(store).empty());
  EXPECT_EQ(HistorianConditionSeverity(incident(1, "resolved")), "ERROR");
  // Activation opens a capture; the resolution enters its tail, not its triggers.
  ASSERT_EQ(store.Append(incident(2, "activated")), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(incident(3, "resolved")), IEventHistoryStore::AppendStatus::kStored);
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  EXPECT_EQ(Field(captures.front(), "trigger_sequence").as_number(), 2.0);
  EXPECT_EQ(Field(captures.front(), "trigger_count").as_number(), 1.0);
  EXPECT_EQ(Field(captures.front(), "last_sequence").as_number(), 3.0);
}

TEST(EventHistorian, FullCaptureClosesBeforeARowThatDoesNotFitAndNeverBlocksTheWriter) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  HistorianCaptureLimits limits;
  limits.preceding_rows = 0U;
  limits.preceding_bytes = 1;
  limits.tail_rows = 1000U;
  limits.tail_duration = 1h;
  limits.capture_bytes = 600LL * 1024LL;
  limits.live_captures = 2U;
  limits.protected_bytes = limits.capture_bytes;  // Combined budget equal to one capture.
  SqliteEventHistoryStore store(directory.path(), kStart, limits, clock.Clock());
  const auto large = [](const std::uint64_t index, const std::string &severity) {
    return MakeHistorianEvent("manyforge.runtime", "observation", severity,
                              static_cast<std::int64_t>(index), Utc("2026-09-24T12:00:00Z"),
                              CanonicalValue(CanonicalValue::Object{
                                  {"blob", CanonicalValue(std::string(100000U, 'x'))}}));
  };
  ASSERT_EQ(store.Append(large(1, "ERROR")), IEventHistoryStore::AppendStatus::kStored);
  for (std::uint64_t index = 2; index <= 8; ++index) {
    ASSERT_EQ(store.Append(large(index, "INFO")), IEventHistoryStore::AppendStatus::kStored);
  }
  auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  EXPECT_EQ(Field(captures.front(), "state").as_string(), "truncated");
  EXPECT_EQ(Field(captures.front(), "close_reason").as_string(), "capture_bytes");
  EXPECT_EQ(Field(captures.front(), "last_sequence").as_number(), 6.0);
  EXPECT_LE(std::stoll(Field(captures.front(), "capture_bytes").as_string()), limits.capture_bytes);
  // A failure after truncation opens the next capture; the budget retires the
  // older one instead of failing the append.
  ASSERT_EQ(store.Append(large(9, "ERROR")), IEventHistoryStore::AppendStatus::kStored);
  captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  EXPECT_EQ(Field(captures.front(), "trigger_sequence").as_number(), 9.0);
  const auto retention = content_identity::canonical_json(store.Query(HistorianQuery{}).retention);
  EXPECT_NE(retention.find("\"retired_count\":\"1\""), std::string::npos);
}

TEST(EventHistorian, LossAfterTheLastRowMakesAnExpiredCaptureUncertain) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(),
                                clock.Clock());
  ASSERT_EQ(store.Append(ErrorEvent(1)), IEventHistoryStore::AppendStatus::kStored);
  store.ObserveDeliveryLoss(1U);  // Lost within the tail, after the last retained row.
  clock.now_ns += 2'000'000'000;
  const auto derived = CaptureList(store).front();
  EXPECT_EQ(Field(derived, "coverage").as_string(), "uncertain");
  ASSERT_EQ(store.Append(RoutineEvent(2)), IEventHistoryStore::AppendStatus::kStored);
  const auto recorded = CaptureList(store).front();
  EXPECT_TRUE(Field(recorded, "closure_recorded").as_bool());
  EXPECT_EQ(Field(recorded, "coverage").as_string(), "uncertain");
  EXPECT_EQ(Field(recorded, "writer_delivery_loss_during").as_number(), 1.0);
  bool loss_named = false;
  for (const auto &item : Field(recorded, "uncertainty").as_array()) {
    loss_named = loss_named || item.as_string() == "writer_delivery_loss_during_capture";
  }
  EXPECT_TRUE(loss_named);
}

TEST(EventHistorian, QuietTailClosesOnTheWriterWhileReadsNeverWriteCaptureState) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(), clock.Clock());
  ASSERT_EQ(store.Append(ErrorEvent(1)), IEventHistoryStore::AppendStatus::kStored);
  clock.now_ns += 2'000'000'000;  // Past the one-second tail without any event.
  const auto derived = CaptureList(store).front();
  EXPECT_EQ(Field(derived, "state").as_string(), "closed");
  EXPECT_EQ(Field(derived, "close_reason").as_string(), "tail_duration");
  EXPECT_FALSE(Field(derived, "closure_recorded").as_bool());
  EXPECT_EQ(CaptureState(path, 1), "open");  // The query wrote nothing.
  ASSERT_EQ(store.Append(RoutineEvent(2)), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(CaptureState(path, 1), "closed");
  const auto recorded = CaptureList(store).front();
  EXPECT_TRUE(Field(recorded, "closure_recorded").as_bool());
  // The late event was not admitted into the expired tail.
  EXPECT_EQ(Field(recorded, "last_sequence").as_number(), 1.0);
}

TEST(EventHistorian, CombinedCaptureBudgetRetiresTheOldestAndReturnsRowsToOrdinaryPruning) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(),
                                clock.Clock(), {}, TestClassBudget(0, 3 * RecordBytes(RoutineEvent(21))));
  std::uint64_t index = 0;
  for (int capture = 0; capture < 3; ++capture) {
    for (int routine = 0; routine < 4; ++routine) ASSERT_EQ(store.Append(RoutineEvent(++index)), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(ErrorEvent(++index)), IEventHistoryStore::AppendStatus::kStored);
    for (int routine = 0; routine < 2; ++routine) ASSERT_EQ(store.Append(RoutineEvent(++index)), IEventHistoryStore::AppendStatus::kStored);
  }
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 2U);
  EXPECT_EQ(Field(captures.back(), "capture_id").as_string(), "2");
  const auto retention = Field(store.Query(HistorianQuery{}).retention, "captures");
  EXPECT_EQ(Field(retention, "retired_count").as_string(), "1");
  EXPECT_EQ(Field(retention, "last_retired_capture_id").as_string(), "1");
  EXPECT_EQ(Field(retention, "released_rows").as_string(), "6");
  // Released routine rows are ordinary rows again: the routine byte budget
  // has already pruned them, while the retained captures stay intact.
  EXPECT_FALSE(store.Read(2U));
  HistorianQuery retired;
  retired.capture_id = 1U;
  ExpectHistorianError([&] { static_cast<void>(store.Query(retired)); }, "historian_capture_not_found");
  // Row 15 was ordinary routine history pruned before the third capture
  // opened; a capture never restores what was already pruned.
  EXPECT_FALSE(store.Read(15U));
  for (std::uint64_t sequence = 9; sequence <= 21; ++sequence) {
    if (sequence != 15U) {
      EXPECT_TRUE(store.Read(sequence)) << sequence;
    }
  }
}

TEST(EventHistorian, RestartClosesTheOpenTailAndValidatesDerivedProtection) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  {
    FakeWriterClock clock;
    SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(), clock.Clock());
    ASSERT_EQ(store.Append(RoutineEvent(1)), IEventHistoryStore::AppendStatus::kStored);
    store.ObserveDeliveryLoss(2U);
    ASSERT_EQ(store.Append(ErrorEvent(2)), IEventHistoryStore::AppendStatus::kStored);
    store.ObserveDeliveryLoss(3U);
    ASSERT_EQ(store.Append(RoutineEvent(3)), IEventHistoryStore::AppendStatus::kStored);
  }
  {
    FakeWriterClock clock;
    SqliteEventHistoryStore restarted(directory.path(), kStart, SmallCaptureLimits(), clock.Clock());
    const auto capture = CaptureList(restarted).front();
    EXPECT_EQ(Field(capture, "state").as_string(), "closed_by_restart");
    EXPECT_EQ(Field(capture, "coverage").as_string(), "uncertain");
    const auto uncertainty = content_identity::canonical_json(Field(capture, "uncertainty"));
    EXPECT_NE(uncertainty.find("tail_interrupted_by_restart"), std::string::npos);
    EXPECT_NE(uncertainty.find("writer_delivery_loss_before_capture"), std::string::npos);
    EXPECT_NE(uncertainty.find("writer_delivery_loss_during_capture"), std::string::npos);
    // A new error in the next process whose context reaches rows of the
    // previous writer reports that boundary instead of claiming coverage.
    ASSERT_EQ(restarted.Append(ErrorEvent(4)), IEventHistoryStore::AppendStatus::kStored);
    const auto after = CaptureList(restarted).front();
    EXPECT_NE(content_identity::canonical_json(Field(after, "uncertainty")).find("context_spans_writer_restart"),
              std::string::npos);
  }
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(database, "UPDATE historian_events SET capture_refs=0 WHERE sequence=2", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  ExpectHistorianError([&] { SqliteEventHistoryStore rejected(directory.path(), kStart, SmallCaptureLimits()); },
                       "historian_storage_corrupt");
}

// Live finding: incident cause and closure codes were not
// search text, while the incident id was.
TEST(EventHistorian, IncidentCauseClosureAndVendorCodesAreSearchable) {
  TemporaryDirectory directory;
  const auto found = [](SqliteEventHistoryStore &store, const std::string &text) {
    HistorianQuery query;
    query.search = text;
    return store.Query(query).events.size();
  };
  for (const bool reopened : {false, true}) {
    SqliteEventHistoryStore store(directory.path(), kStart);
    if (!reopened) {
      ASSERT_EQ(store.Append(ComponentIncidentEvent(1, "provider_lost", false)), IEventHistoryStore::AppendStatus::kStored);
      ASSERT_EQ(store.Append(ComponentIncidentEvent(1, "provider_lost", true)), IEventHistoryStore::AppendStatus::kStored);
      ASSERT_EQ(store.Append(ComponentIncidentEvent(2, "emergency_stop", false)), IEventHistoryStore::AppendStatus::kStored);
    }
    EXPECT_EQ(found(store, "provider_lost"), 2U);
    EXPECT_EQ(found(store, "cell_closed_by_operator"), 1U);
    EXPECT_EQ(found(store, "emergency_stop"), 1U);
    EXPECT_EQ(found(store, "mode=0"), 3U);
    EXPECT_EQ(found(store, "state=2"), 1U);
    EXPECT_EQ(found(store, "incident.arm_robot.1"), 2U);
    EXPECT_EQ(found(store, "incident.arm_robot.2"), 1U);
    // Codes are search text only, never correlation discovery kinds.
    ExpectHistorianError([&] { (void)store.Discover("cause_class", "", 8U); }, "historian_query_invalid");
    for (const auto *text : {"summaryneedle", "providerneedle", "epochneedle", "component_incident_event.v2"})
      EXPECT_EQ(found(store, text), 0U) << text;
  }
}

TEST(EventHistorian, InconsistentCaptureLimitsAreRejected) {
  TemporaryDirectory directory;
  auto limits = SmallCaptureLimits();
  limits.protected_bytes = limits.capture_bytes - 1;
  ExpectHistorianError([&] { SqliteEventHistoryStore rejected(directory.path(), kStart, limits); },
                       "historian_configuration_invalid");
}

// ---------------------------------------------------------------------------
// The History file is named by its format; earlier files are never opened.

std::int64_t UserVersion(const std::filesystem::path &path) {
  sqlite3 *database = nullptr;
  if (sqlite3_open_v2(path.c_str(), &database, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    sqlite3_close(database);
    throw std::runtime_error("user_version read failed");
  }
  sqlite3_stmt *statement = nullptr;
  sqlite3_prepare_v2(database, "PRAGMA user_version", -1, &statement, nullptr);
  const auto version = sqlite3_step(statement) == SQLITE_ROW ? sqlite3_column_int64(statement, 0) : -1;
  sqlite3_finalize(statement);
  sqlite3_close(database);
  return version;
}

TEST(EventHistorian, AnEmptyDirectoryCreatesTheFileNamedByItsFormat) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  EXPECT_EQ(path.parent_path(), directory.path());
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    ASSERT_EQ(store.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_TRUE(Field(store.Query(HistorianQuery{}).retention, "older_history_files").as_array().empty());
  }
  ASSERT_TRUE(std::filesystem::is_regular_file(path));
  EXPECT_EQ(path.filename().string(), "history.v" + std::to_string(UserVersion(path)) + ".sqlite3");
  SqliteEventHistoryStore reopened(directory.path(), kStart);
  EXPECT_TRUE(reopened.Read(1U));
}

TEST(EventHistorian, EarlierHistoryFilesAreListedButNeverOpened) {
  TemporaryDirectory directory;
  const auto name = SqliteEventHistoryStore::DatabasePath(directory.path()).filename().string();
  const auto format = std::stoi(name.substr(std::string("history.v").size()));
  ASSERT_GT(format, 1);
  // None of these is a SQLite database: opening one would fail the store.
  const std::string unreadable = "not a history database";
  for (const auto &file : {std::string("history.sqlite3"), std::string("history.sqlite3-wal"),
                           std::string("history.v1.sqlite3"), std::string("history.v01.sqlite3"),
                           "history.v" + std::to_string(format + 1) + ".sqlite3", std::string("other.sqlite3")}) {
    std::FILE *output = std::fopen((directory.path() / file).c_str(), "wb");
    ASSERT_NE(output, nullptr);
    std::fputs(unreadable.c_str(), output);
    std::fclose(output);
  }
  SqliteEventHistoryStore store(directory.path(), kStart);
  ASSERT_EQ(store.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored);
  const auto retention = store.Query(HistorianQuery{}).retention;
  EXPECT_EQ(Field(retention, "schema_version").as_string(), "manyforge.historian_retention.v6");
  const auto &older = Field(retention, "older_history_files").as_array();
  ASSERT_EQ(older.size(), 2U);
  EXPECT_EQ(Field(older[0], "file_name").as_string(), "history.sqlite3");
  EXPECT_EQ(content_identity::canonical_json(Field(older[0], "format")), "null");
  EXPECT_EQ(Field(older[1], "file_name").as_string(), "history.v1.sqlite3");
  EXPECT_EQ(Field(older[1], "format").as_string(), "1");
  std::FILE *input = std::fopen((directory.path() / "history.sqlite3").c_str(), "rb");
  ASSERT_NE(input, nullptr);
  std::string content(64U, '\0');
  content.resize(std::fread(content.data(), 1U, content.size(), input));
  std::fclose(input);
  EXPECT_EQ(content, unreadable);
}

TEST(EventHistorian, AFileOfTheCurrentNameHoldingAnotherFormatIsRefused) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  { SqliteEventHistoryStore store(directory.path(), kStart); ASSERT_EQ(store.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored); }
  const auto format = UserVersion(path);
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
  const auto older = "UPDATE historian_metadata SET schema_version=" + std::to_string(format - 1) +
                     "; PRAGMA user_version=" + std::to_string(format - 1) + ";";
  ASSERT_EQ(sqlite3_exec(database, older.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  ExpectHistorianError([&] { SqliteEventHistoryStore rejected(directory.path(), kStart); }, "historian_storage_foreign");
  // Refused, not converted: the file keeps its format.
  EXPECT_EQ(UserVersion(path), format - 1);
}

// ---------------------------------------------------------------------------
// A Program's node attempts are a retention class of their own (format 10).

HistorianEvent NodeAttemptEvent(const std::uint64_t index, std::string severity = "INFO",
                                const std::size_t data_bytes = 0U) {
  CanonicalValue::Object payload{{"index", CanonicalValue(static_cast<double>(index))}};
  if (data_bytes != 0U) payload.emplace_back("data", CanonicalValue(std::string(data_bytes, 'n')));
  return MakeHistorianEvent("manyforge.program_runner", "program_node_attempt_finished", std::move(severity),
                            static_cast<std::int64_t>(index), Utc("2026-11-24T00:00:00Z"),
                            CanonicalValue(std::move(payload)));
}

const CanonicalValue &RetentionPart(const CanonicalValue &retention, const std::size_t index) {
  return Field(retention, "partitions").as_array().at(index);
}

std::uint64_t PartCount(const CanonicalValue &retention, const std::size_t index, std::string_view name) {
  return std::stoull(Field(RetentionPart(retention, index), name).as_string());
}

TEST(EventHistorian, NodeAttemptSummaryKeepsTypeAndResultAndAcceptsOnlyTheExactEarlierProjection) {
  TemporaryDirectory directory;
  const auto event = MakeHistorianEvent(
      "manyforge.program_runner", "program_node_attempt_finished", "ERROR", 1,
      Utc("2026-11-24T00:00:00Z"),
      content_identity::parse_canonical_json(
          R"({"attempt":{"node_attempt_id":8,"program_run_id":7},"kind":"program_node_attempt",)"
          R"("outcome":"failed","subject":"planning.plan_pick_sequence"})"));
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    ASSERT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  }
  const auto read = [&] {
    SqliteEventHistoryStore store(directory.path(), kStart);
    const auto page = store.QuerySummaries({});
    return Field(Field(page, "events").as_array().at(0), "event");
  };
  const auto row = read();
  EXPECT_EQ(Field(row, "subject").as_string(), "planning.plan_pick_sequence");
  EXPECT_EQ(Field(row, "outcome").as_string(), "failed");
  EXPECT_EQ(Field(row, "program_run_id").as_string(), "7");
  const auto other = MakeHistorianEvent("manyforge.test", "command_finished", "ERROR", 1,
                                        event.occurred_at_utc_ns, event.payload);
  const auto unrelated = HistorianSummaryEventValue(other, event.occurred_at_utc_ns, std::nullopt, false);
  EXPECT_EQ(unrelated.find_object_member("subject"), nullptr);
  EXPECT_EQ(unrelated.find_object_member("outcome"), nullptr);

  // Recreate a pre-existing store, then remove only one field. Even a
  // matching digest must not make a partial projection pass verification.
  const auto replace = [&](const CanonicalValue::Object& fields) {
    const auto json = content_identity::canonical_json(CanonicalValue(fields));
    const auto digest = content_identity::sha256_digest(
        "manyforge.historian-summary.v1\n1\n" + content_identity::sha256_digest(HistorianPersistenceJson(event)) +
        "\n" + json);
    sqlite3* database = nullptr;
    const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
    ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
    const auto sql = "UPDATE historian_events SET summary_json='" + json + "',summary_digest='" + digest + "'";
    ASSERT_EQ(sqlite3_exec(database, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  };
  auto earlier = row.as_object();
  std::erase_if(earlier, [](const auto& field) { return field.first == "subject" || field.first == "outcome"; });
  replace(earlier);
  EXPECT_EQ(read(), CanonicalValue(earlier));
  earlier.emplace_back("outcome", CanonicalValue("failed"));
  replace(earlier);
  ExpectHistorianError([&] { (void)read(); }, "historian_storage_corrupt");
}

TEST(EventHistorian, NodeAttemptInputsDoNotContributeHistoryIdentities) {
  TemporaryDirectory directory;
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    const auto event = MakeHistorianEvent(
        "manyforge.program_runner", "program_node_attempt_finished", "INFO", 1,
        Utc("2026-11-24T00:00:00Z"),
        content_identity::parse_canonical_json(
            R"({"attempt":{"node_attempt_id":8,"program_run_id":7,"resolved_inputs":{)"
            R"("blackboard":{"metadata":{"node_attempt_id":100,"operation_id":101,"program_run_id":99}},)"
            R"("origins":[],"parameters":{}}}})"));
    ASSERT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  }
  // Reopening validates the persisted index by deriving it again from the row.
  SqliteEventHistoryStore store(directory.path(), kStart);
  HistorianQuery query;
  query.correlations = {{"program_run_id", "7"}, {"node_attempt_id", "8"}};
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  const auto summary = HistorianSummaryPageValue(page);
  const auto &event = Field(Field(summary, "events").as_array().front(), "event");
  EXPECT_EQ(Field(event, "program_run_id").as_string(), "7");
  EXPECT_TRUE(Field(event, "operation_id").is_null());
  for (const auto &[name, value] : {
           std::pair{"program_run_id", "99"},
           std::pair{"node_attempt_id", "100"},
           std::pair{"operation_id", "101"},
       }) {
    query.correlations = {{name, value}};
    EXPECT_TRUE(store.Query(query).events.empty()) << name;
  }
}

TEST(EventHistorian, NodeAttemptRowsArePrunedOnlyWithinTheirOwnClass) {
  TemporaryDirectory directory;
  const auto important = MakeHistorianEvent("manyforge.runtime", "stop_requested", "INFO", 1,
                                            Utc("2026-11-24T00:00:00Z"), CanonicalValue(CanonicalValue::Object{}));
  const auto budgets = TestClassBudget(2, RecordBytes(NodeAttemptEvent(27, "WARN")) +
      RecordBytes(NodeAttemptEvent(28)) + RecordBytes(NodeAttemptEvent(29, "WARN")));
  {
    SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
    ASSERT_EQ(store.Append(important), IEventHistoryStore::AppendStatus::kStored);
    for (std::uint64_t index = 1; index <= 3; ++index)
      ASSERT_EQ(store.Append(Event(index, "manyforge.runtime", "operation_progressed")), IEventHistoryStore::AppendStatus::kStored);
    // A failed attempt (WARN) is a node attempt row too.
    for (std::uint64_t index = 10; index <= 29; ++index)
      ASSERT_EQ(store.Append(NodeAttemptEvent(index, index % 2 == 0 ? "INFO" : "WARN")),
                IEventHistoryStore::AppendStatus::kStored);
    const auto retention = store.Query(HistorianQuery{}).retention;
    EXPECT_EQ(Field(retention, "schema_version").as_string(), "manyforge.historian_retention.v6");
    ASSERT_EQ(Field(retention, "partitions").as_array().size(), 5U);
    EXPECT_EQ(Field(RetentionPart(retention, 2), "partition").as_string(), "node_attempts");
    EXPECT_EQ(PartCount(retention, 2, "retained_count"), 3U);
    EXPECT_EQ(PartCount(retention, 2, "pruned_count"), 17U);
    // Node churn never prunes the Applies before it, nor the important row.
    EXPECT_EQ(PartCount(retention, 0, "retained_count"), 3U);
    EXPECT_EQ(PartCount(retention, 0, "pruned_count"), 0U);
    EXPECT_EQ(PartCount(retention, 1, "retained_count"), 1U);
    EXPECT_EQ(PartCount(retention, 1, "pruned_count"), 0U);
    for (std::uint64_t sequence = 1; sequence <= 4; ++sequence) EXPECT_TRUE(store.Read(sequence)) << sequence;
    EXPECT_FALSE(store.Read(5U));
    EXPECT_TRUE(store.Read(24U));
  }
  // Reopening rebuilds the per-class usage from the stored class of each row.
  SqliteEventHistoryStore reopened(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
  ASSERT_EQ(reopened.Append(NodeAttemptEvent(30)), IEventHistoryStore::AppendStatus::kStored);
  const auto retention = reopened.Query(HistorianQuery{}).retention;
  EXPECT_EQ(PartCount(retention, 2, "pruned_count"), 18U);
  EXPECT_EQ(PartCount(retention, 0, "pruned_count"), 0U);
  EXPECT_FALSE(reopened.Read(22U));
  EXPECT_TRUE(reopened.Read(2U));
}

TEST(EventHistorian, NodeAttemptsHaveTheirOwnRecordByteBudget) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, SmallClassBudgets());
  const auto large = [](std::uint64_t index, bool node) {
    return node ? NodeAttemptEvent(index, "INFO", 250000U)
                : MakeHistorianEvent("manyforge.runtime", "operation_progressed", "INFO",
                                     static_cast<std::int64_t>(index), Utc("2026-11-24T00:00:00Z"),
                                     CanonicalValue(CanonicalValue::Object{{"data", CanonicalValue(std::string(250000, 'x'))}}));
  };
  // 60 routine rows (about 15 MiB) fit the 16 MiB routine budget.
  for (std::uint64_t index = 1; index <= 60; ++index)
    ASSERT_EQ(store.Append(large(index, false)), IEventHistoryStore::AppendStatus::kStored);
  // 140 node rows (about 35 MiB) exceed the 32 MiB node budget.
  for (std::uint64_t index = 61; index <= 200; ++index)
    ASSERT_EQ(store.Append(large(index, true)), IEventHistoryStore::AppendStatus::kStored);
  HistorianQuery empty;
  empty.components = {"absent"};
  const auto retention = store.Query(empty).retention;
  EXPECT_EQ(Field(RetentionPart(retention, 0), "record_byte_limit").as_string(), "16777216");
  EXPECT_EQ(Field(RetentionPart(retention, 2), "record_byte_limit").as_string(), "33554432");
  EXPECT_EQ(retention.find_object_member("partition_record_byte_limit"), nullptr);
  EXPECT_EQ(PartCount(retention, 0, "retained_count"), 60U);
  EXPECT_EQ(PartCount(retention, 0, "pruned_count"), 0U);
  EXPECT_GT(PartCount(retention, 2, "pruned_count"), 0U);
  // Well above the routine budget, within its own.
  EXPECT_GT(PartCount(retention, 2, "retained_bytes"), 16777216U);
  EXPECT_LE(PartCount(retention, 2, "retained_bytes"), 33554432U);
  EXPECT_EQ(PartCount(retention, 2, "retained_count") + PartCount(retention, 2, "pruned_count"), 140U);
  EXPECT_TRUE(store.Read(1U));
  EXPECT_FALSE(store.Read(61U));
  EXPECT_TRUE(store.Read(200U));
}

TEST(EventHistorian, AFailureCaptureProtectsNodeAttemptRowsAsBefore) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(), clock.Clock(), {}, TestClassBudget(2, 4 * RecordBytes(NodeAttemptEvent(30))));
  for (std::uint64_t index = 1; index <= 6; ++index)
    ASSERT_EQ(store.Append(NodeAttemptEvent(index)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(ErrorEvent(7)), IEventHistoryStore::AppendStatus::kStored);
  for (std::uint64_t index = 8; index <= 30; ++index)
    ASSERT_EQ(store.Append(NodeAttemptEvent(index)), IEventHistoryStore::AppendStatus::kStored);
  // Three preceding node rows, the trigger and a two-row tail stay protected.
  for (std::uint64_t sequence = 4; sequence <= 9; ++sequence) EXPECT_TRUE(store.Read(sequence)) << sequence;
  EXPECT_FALSE(store.Read(3U));
  EXPECT_FALSE(store.Read(10U));
  const auto retention = store.Query(HistorianQuery{}).retention;
  EXPECT_EQ(Field(Field(retention, "captures"), "protected_count").as_string(), "6");
  EXPECT_EQ(PartCount(retention, 2, "retained_count"), 4U);
  EXPECT_EQ(PartCount(retention, 0, "retained_count"), 0U);
}

// OD-455: the Program's records from the engine's real History recorder (a
// manual clock), made into History events by Headless's real P4 reader.
class ProgramHistory {
 public:
  ProgramHistory() {
    history_.OpenRun(7U, {{"set_1", "logic.set_value"}});
    // OD-673: the node's first attempt is its row; its repeats are counted.
    Attempt("set_1", "logic.set_value", "succeeded", true);
  }

  /// One count row: a counted (repeated) attempt, then the end of its period.
  HistorianEvent CountsEvent() {
    Attempt("set_1", "logic.set_value", "succeeded", true);
    clock_.now += program_engine::kNodeCountsPeriod;
    history_.FlushDueCounts();
    return EventOf(sink_.records.back());
  }
  /// A Stop saves the flight recorder (after the counts of that instant).
  HistorianEvent FlightRecorderEvent(const std::uint64_t stop_event) {
    Attempt("move_1", "motion.move_to_pose", "succeeded", false);
    history_.SaveFlightRecorder(7U, program_engine::FlightRecorderTrigger{"stop", std::nullopt, std::nullopt,
                                                                          stop_event, std::nullopt});
    return EventOf(sink_.records.back());
  }
  [[nodiscard]] std::uint64_t refused() const { return history_.refused(); }

 private:
  class Clock final : public program_engine::MonotonicClock {
   public:
    [[nodiscard]] program_engine::Nanoseconds Now() const noexcept override { return now; }
    program_engine::Nanoseconds now{100'000'000'000};
  };
  class Sink final : public program_engine::RecordSubmitter {
   public:
    bool SubmitAttempt(const program_engine::AttemptRecordFacts &) noexcept override { return true; }
    void SubmitRunEvent(program_engine::RunEventFacts &&) noexcept override {}
    void CountLost(std::uint64_t) noexcept override {}
    void SubmitTriggerAnswer(const program_engine::TriggerAnswerFacts &) noexcept override {}
    // The engine hands each standalone record over as its encoded P4 frame.
    void SubmitRecord(std::span<const std::uint8_t> frame) noexcept override {
      records.emplace_back(frame.begin(), frame.end());
    }
    std::vector<std::vector<std::uint8_t>> records;
  };
  class Log final : public program_engine::LogSink {
   public:
    void Line(core::LogSeverity, std::string_view, std::string) noexcept override {}
  };

  void Attempt(const std::string &node, const std::string &kind, const std::string &outcome, const bool instant) {
    const program_engine::NodeAttempt attempt{7U, node, ++attempts_};
    history_.AttemptStarted(attempt);
    clock_.now += 1'000'000;
    program_engine::AttemptRecordFacts facts;
    facts.attempt = attempt;
    facts.node_id = kind;
    facts.outcome = outcome == "failed" ? link::P4AttemptOutcome::failed : link::P4AttemptOutcome::succeeded;
    if (outcome == "failed")
      facts.error = program_engine::TypedError::Make("program_node_failed", program_engine::ErrorReason::condition_false);
    history_.AttemptFinished(std::move(facts), instant);
  }
  static HistorianEvent EventOf(const std::vector<std::uint8_t> &frame) {
    auto events = ProgramRecordEvents(test::P4RecordOf(frame), kStart, 1, Utc("2026-11-30T00:00:00Z"),
                                      [](const std::string &code, const std::string &message) {
                                        throw std::logic_error(code + ": " + message);
                                      });
    if (events.size() != 1U) throw std::logic_error("one record is one History event");
    return std::move(events.front());
  }

  Clock clock_;
  Sink sink_;
  Log log_;
  program_engine::HistoryRecorder history_{
      sink_, clock_, [this] { return 1'795'000'000'000'000'000 + clock_.now; }, log_, kStart};
  std::uint64_t attempts_{0U};
};

// OD-455 test 10: a flight recorder (WARN) opens a failure capture that
// protects the rows before it; a burst of count rows (the node-attempt
// class, kept at 4 rows) afterwards does not prune them, and the capture
// query still reads them.
TEST(EventHistorian, FlightRecorderOpensACapture) {
  TemporaryDirectory directory;
  FakeWriterClock clock;
  ProgramHistory program;
  std::vector<HistorianEvent> events;
  for (int index = 1; index <= 6; ++index) events.push_back(program.CountsEvent());
  events.push_back(program.FlightRecorderEvent(5U));
  EXPECT_EQ(events.back().severity, "WARN");
  for (int index = 8; index <= 30; ++index) events.push_back(program.CountsEvent());

  std::int64_t budget = 0;
  for (auto event = events.end() - 4; event != events.end(); ++event)
    budget += RecordBytes(*event);
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(), clock.Clock(),
                                {}, TestClassBudget(2, budget));
  for (const auto &event : events)
    ASSERT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  EXPECT_EQ(Field(Field(captures.front(), "trigger"), "event_type").as_string(), "program_flight_recorder");
  EXPECT_EQ(Field(captures.front(), "trigger_sequence").as_number(), 7.0);
  // Three preceding count rows, the save and a two-row tail stay protected.
  for (std::uint64_t sequence = 4; sequence <= 9; ++sequence) EXPECT_TRUE(store.Read(sequence)) << sequence;
  EXPECT_FALSE(store.Read(3U));
  EXPECT_FALSE(store.Read(10U));
  HistorianQuery query;
  query.capture_id = 1U;
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 6U);
  EXPECT_EQ(page.events[2].event.event_type, "program_flight_recorder");  // newest first
  // Unprotected count rows are kept as the node-attempt class (4 rows).
  EXPECT_EQ(PartCount(page.retention, 2, "retained_count"), 4U);
  // The save is important (class 1), each count row a node-attempt row (2).
  const auto retention_class = [&](const std::int64_t sequence) {
    sqlite3 *database = nullptr;
    EXPECT_EQ(sqlite3_open_v2(SqliteEventHistoryStore::DatabasePath(directory.path()).c_str(), &database,
                              SQLITE_OPEN_READONLY, nullptr),
              SQLITE_OK);
    sqlite3_stmt *statement = nullptr;
    sqlite3_prepare_v2(database, "SELECT retention_class FROM historian_events WHERE sequence=?", -1, &statement,
                       nullptr);
    sqlite3_bind_int64(statement, 1, sequence);
    const std::int64_t found = sqlite3_step(statement) == SQLITE_ROW ? sqlite3_column_int64(statement, 0) : -1;
    sqlite3_finalize(statement);
    sqlite3_close(database);
    return found;
  };
  EXPECT_EQ(retention_class(7), 1);
  EXPECT_EQ(retention_class(6), 2);
  EXPECT_EQ(program.refused(), 0U);
}

// ---------------------------------------------------------------------------
// Ids minted inside one application start are integers (contract 1.5).

// An operation event as Headless ingests it (operation_history_event.v2).
HistorianEvent OperationHistoryEvent(const std::string &start, double operation_id,
                                     const std::string &record_kind) {
  return MakeHistorianEvent(
      "manyforge.runtime", "operation_" + record_kind, "INFO", 100, Utc("2026-11-13T00:00:00Z"),
      CanonicalValue(CanonicalValue::Object{
          {"application_start_id", CanonicalValue(start)},
          {"journal_payload",
           CanonicalValue(CanonicalValue::Object{
               {"operation_state",
                CanonicalValue(CanonicalValue::Object{
                    {"operation_id", CanonicalValue(operation_id)},
                    {"program_run_id", CanonicalValue(3.0)},
                    {"participants",
                     CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                         {"execution_scope", CanonicalValue(CanonicalValue::Object{
                                                 {"node_instance_id", CanonicalValue("move")},
                                                 {"node_attempt_id", CanonicalValue(4.0)}})}})})},
                    {"stop_event_id", CanonicalValue(12.0)}})},
               {"record_kind", CanonicalValue(record_kind)}})},
          {"incident_id", CanonicalValue(5.0)},
          {"operation_id", CanonicalValue(operation_id)},
          {"record_kind", CanonicalValue(record_kind)},
          {"request_key", CanonicalValue("c0000000000000050000000000000001")},
          {"schema_version", CanonicalValue("manyforge.operation_history_event.v2")},
      }));
}

TEST(EventHistorian, IdFiltersFindIntegerIdsByTheirDecimalText) {
  TemporaryDirectory directory;
  const auto event = OperationHistoryEvent(kStart, 7.0, "accepted");
  for (const bool reopened : {false, true}) {
    // Reopening also validates the key index against the original.
    SqliteEventHistoryStore store(directory.path(), kStart);
    if (!reopened) {
      ASSERT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
    }
    for (const auto &[kind, value] : std::map<std::string, std::string>{
             {"operation_id", "7"}, {"program_run_id", "3"}, {"node_attempt_id", "4"}, {"stop_event_id", "12"}}) {
      HistorianQuery query;
      query.correlations = {{kind, value}};
      EXPECT_EQ(store.Query(query).events.size(), 1U) << kind;
      query.correlations = {{kind, "8"}};
      EXPECT_TRUE(store.Query(query).events.empty()) << kind;
    }
    // Only ids minted inside a start are keyed from integers.
    HistorianQuery other;
    other.correlations = {{"incident_id", "5"}};
    EXPECT_TRUE(store.Query(other).events.empty());
    const auto discovered = store.Discover("operation_id", "", 8U);
    ASSERT_EQ(discovered.find_object_member("values")->as_array().size(), 1U);
    EXPECT_EQ(discovered.find_object_member("values")->as_array().front().as_string(), "7");
    // The Kernel clock of the start the event names.
    EXPECT_EQ(store.Read(1U)->clock_owner, "kernel:" + kStart);
  }
}

TEST(EventHistorian, RuleFilterFindsTheRuleIdKeyAndTheOldNameIsRefused) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto rule = [](const std::string &rule_id, std::int64_t at) {
    return MakeHistorianEvent(
        "manyforge.runtime", "io_rule_changed", "INFO", at, Utc("2026-08-05T00:00:00Z"),
        CanonicalValue(CanonicalValue::Object{{"rule_id", CanonicalValue(rule_id)}}));
  };
  ASSERT_EQ(store.Append(rule("gripper_contact", 1)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(rule("table_contact", 2)), IEventHistoryStore::AppendStatus::kStored);
  HistorianQuery query;
  query.correlations = {{"rule_id", "gripper_contact"}};
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().event.event_id, rule("gripper_contact", 1).event_id);
  query.correlations = {{"rule_id", "other_rule"}};
  EXPECT_TRUE(store.Query(query).events.empty());
  const auto discovered = store.Discover("rule_id", "", 8U);
  EXPECT_EQ(discovered.find_object_member("values")->as_array().size(), 2U);
  // The earlier filter name is refused like any unknown filter.
  query.correlations = {{"collision_rule_id", "gripper_contact"}};
  ExpectHistorianError([&] { static_cast<void>(store.Query(query)); }, "historian_query_invalid");
  ExpectHistorianError([&] { static_cast<void>(store.Discover("collision_rule_id", "", 8U)); },
                       "historian_query_invalid");
}

TEST(EventHistorian, TheSameNumberUnderTwoStartIdentitiesIsToldApart) {
  TemporaryDirectory directory;
  const std::string other_start = "fedcba9876543210";
  const auto first = OperationHistoryEvent(kStart, 7.0, "accepted");
  const auto second = OperationHistoryEvent(other_start, 7.0, "accepted");
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    ASSERT_EQ(store.Append(first), IEventHistoryStore::AppendStatus::kStored);
  }
  {
    SqliteEventHistoryStore store(directory.path(), other_start);
    ASSERT_EQ(store.Append(second), IEventHistoryStore::AppendStatus::kStored);
    HistorianQuery query;
    query.correlations = {{"operation_id", "7"}};
    auto page = store.Query(query);
    ASSERT_EQ(page.events.size(), 1U);
    EXPECT_EQ(page.events.front().event.event_id, second.event_id);
    // Filters that name no start-minted id still span every start.
    EXPECT_EQ(store.Query(HistorianQuery{}).events.size(), 2U);
    query.correlations = {{"channel", "manyforge.runtime"}};
    EXPECT_EQ(store.Query(query).events.size(), 2U);
  }
  SqliteEventHistoryStore store(directory.path(), kStart);
  HistorianQuery query;
  query.correlations = {{"operation_id", "7"}, {"stop_event_id", "12"}};
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().event.event_id, first.event_id);
}

TEST(EventHistorian, AFormatSixFileIsListedAndNeverOpened) {
  TemporaryDirectory directory;
  ASSERT_EQ(SqliteEventHistoryStore::DatabasePath(directory.path()).filename().string(), "history.v11.sqlite3");
  const auto v6 = directory.path() / "history.v6.sqlite3";
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open(v6.c_str(), &database), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(database, "CREATE TABLE historian_events(sequence INTEGER PRIMARY KEY); "
                                   "PRAGMA user_version=6;", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);
  const auto read = [&] {
    std::FILE *input = std::fopen(v6.c_str(), "rb");
    std::string content;
    for (int c = std::fgetc(input); c != EOF; c = std::fgetc(input)) content.push_back(static_cast<char>(c));
    std::fclose(input);
    return content;
  };
  const auto before = read();
  SqliteEventHistoryStore store(directory.path(), kStart);
  ASSERT_EQ(store.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored);
  const auto older = Field(store.Query(HistorianQuery{}).retention, "older_history_files").as_array();
  ASSERT_EQ(older.size(), 1U);
  EXPECT_EQ(Field(older[0], "file_name").as_string(), "history.v6.sqlite3");
  EXPECT_EQ(Field(older[0], "format").as_string(), "6");
  EXPECT_EQ(read(), before);
  EXPECT_FALSE(std::filesystem::exists(directory.path() / "history.v6.sqlite3-wal"));
  EXPECT_FALSE(std::filesystem::exists(directory.path() / "history.v6.sqlite3-shm"));
  EXPECT_EQ(UserVersion(SqliteEventHistoryStore::DatabasePath(directory.path())), 11);
}

// ---------------------------------------------------------------------------
// The application start is a filter of History (OD-198).

const std::string kEarlierStart = "fedcba9876543210";

HistorianEvent ActionSpanEvent(const std::string &start, const std::string &span) {
  return MakeHistorianEvent("manyforge.program", "node_started", "INFO", 200, Utc("2026-11-13T00:00:01Z"),
                            CanonicalValue(CanonicalValue::Object{
                                {"action_span_id", CanonicalValue(span)},
                                {"start", CanonicalValue(start)}}));
}

HistorianEvent RunEvent(double run) {
  return MakeHistorianEvent("manyforge.program", "program_run_started", "INFO", 300 + static_cast<int>(run),
                            Utc("2026-11-13T00:00:02Z"),
                            CanonicalValue(CanonicalValue::Object{{"program_run_id", CanonicalValue(run)}}));
}

CanonicalValue DescribedReport(const CanonicalValue &start, const char session = 'b') {
  return CanonicalValue(CanonicalValue::Object{
      {"application_start_id", start},
      {"schema_version", CanonicalValue("manyforge.workbench_previous_session.v2")},
      {"session_id", CanonicalValue(std::string(32U, session))},
      {"unfinished_operations", start.is_null() ? CanonicalValue(nullptr) : CanonicalValue(CanonicalValue::Array{
          CanonicalValue(CanonicalValue::Object{{"disposition", CanonicalValue("host_replaced")},
                                                {"operation_id", CanonicalValue(7.0)}})})},
  });
}

TEST(EventHistorian, TheStartFilterSelectsOneStartByNumberAndAsAWhole) {
  TemporaryDirectory directory;
  const auto earlier = OperationHistoryEvent(kEarlierStart, 7.0, "accepted");
  const auto current = OperationHistoryEvent(kStart, 7.0, "accepted");
  {
    SqliteEventHistoryStore store(directory.path(), kEarlierStart);
    ASSERT_EQ(store.Append(earlier), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(ActionSpanEvent(kEarlierStart, "4")), IEventHistoryStore::AppendStatus::kStored);
  }
  for (const bool reopened : {false, true}) {
    SqliteEventHistoryStore store(directory.path(), kStart);
    if (!reopened) {
      ASSERT_EQ(store.Append(current), IEventHistoryStore::AppendStatus::kStored);
      ASSERT_EQ(store.Append(ActionSpanEvent(kStart, "4")), IEventHistoryStore::AppendStatus::kStored);
    }
    // A number names the current start unless another start is named.
    HistorianQuery query;
    query.correlations = {{"operation_id", "7"}};
    auto page = store.Query(query);
    ASSERT_EQ(page.events.size(), 1U);
    EXPECT_EQ(page.events.front().event.event_id, current.event_id);
    EXPECT_EQ(page.events.front().application_start_id, kStart);
    query.application_start_id = kEarlierStart;
    page = store.Query(query);
    ASSERT_EQ(page.events.size(), 1U);
    EXPECT_EQ(page.events.front().event.event_id, earlier.event_id);
    EXPECT_EQ(page.events.front().application_start_id, kEarlierStart);
    // The action span follows the same start.
    HistorianQuery span;
    span.correlations = {{"action_span_id", "4"}};
    page = store.Query(span);
    ASSERT_EQ(page.events.size(), 1U);
    EXPECT_EQ(page.events.front().application_start_id, kStart);
    span.application_start_id = kEarlierStart;
    page = store.Query(span);
    ASSERT_EQ(page.events.size(), 1U);
    EXPECT_EQ(page.events.front().application_start_id, kEarlierStart);
    // A whole earlier start, without a number.
    HistorianQuery whole;
    whole.application_start_id = kEarlierStart;
    page = store.Query(whole);
    ASSERT_EQ(page.events.size(), 2U);
    for (const auto &row : page.events) EXPECT_EQ(row.application_start_id, kEarlierStart);
    // Other filters still span every retained start.
    EXPECT_EQ(store.Query(HistorianQuery{}).events.size(), 4U);
    // A well-formed start without rows answers an empty page, like any filter without matches.
    whole.application_start_id = "1111111111111111";
    EXPECT_TRUE(store.Query(whole).events.empty());
    whole.application_start_id = "not-a-start";
    ExpectHistorianError([&] { (void)store.Query(whole); }, "historian_query_invalid");
    // The removed filter name is no correlation any more.
    HistorianQuery removed;
    removed.correlations = {{"source_owner_epoch", kStart}};
    ExpectHistorianError([&] { (void)store.Query(removed); }, "historian_query_invalid");
  }
}

TEST(EventHistorian, RunDiscoveryListsOneStartInNumberOrder) {
  TemporaryDirectory directory;
  {
    SqliteEventHistoryStore store(directory.path(), kEarlierStart);
    ASSERT_EQ(store.Append(RunEvent(5.0)), IEventHistoryStore::AppendStatus::kStored);
  }
  SqliteEventHistoryStore store(directory.path(), kStart);
  for (const double run : {10.0, 2.0, 1.0}) {
    ASSERT_EQ(store.Append(RunEvent(run)), IEventHistoryStore::AppendStatus::kStored);
  }
  const auto values = [](const CanonicalValue &page) {
    std::vector<std::string> result;
    for (const auto &value : Field(page, "values").as_array()) result.push_back(value.as_string());
    return result;
  };
  // The current start by default, sorted by number (not "10" before "2").
  auto page = store.Discover("program_run_id", "", 2U);
  EXPECT_EQ(values(page), (std::vector<std::string>{"1", "2"}));
  EXPECT_EQ(Field(page, "next_after").as_string(), "2");
  page = store.Discover("program_run_id", "2", 2U);
  EXPECT_EQ(values(page), (std::vector<std::string>{"10"}));
  EXPECT_FALSE(std::get<bool>(Field(page, "truncated").storage()));
  // An earlier start's runs.
  EXPECT_EQ(values(store.Discover("program_run_id", "", 8U, kEarlierStart)), (std::vector<std::string>{"5"}));
  // Kinds that do not restart per start still span every start.
  EXPECT_EQ(values(store.Discover("event_type", "", 8U)), (std::vector<std::string>{"program_run_started"}));
  ExpectHistorianError([&] { (void)store.Discover("program_run_id", "", 8U, "XYZ"); }, "historian_query_invalid");
}

TEST(EventHistorian, StartDiscoveryListsStartsWithRowsNewestFirst) {
  TemporaryDirectory directory;
  // Written oldest first: "ffff..." before "0000...", so the order is by
  // first row, not by identity text.
  const std::vector<std::string> starts{"ffff000000000001", "0000000000000002", "8888000000000003"};
  for (const auto &start : starts) {
    SqliteEventHistoryStore store(directory.path(), start);
    ASSERT_EQ(store.Append(ActionSpanEvent(start, "1")), IEventHistoryStore::AppendStatus::kStored);
  }
  SqliteEventHistoryStore store(directory.path(), starts.back());
  const auto values = [](const CanonicalValue &page) {
    std::vector<std::string> result;
    for (const auto &value : Field(page, "values").as_array()) result.push_back(value.as_string());
    return result;
  };
  auto page = store.Discover("application_start_id", "", 2U);
  EXPECT_EQ(values(page), (std::vector<std::string>{starts[2], starts[1]}));
  EXPECT_TRUE(std::get<bool>(Field(page, "truncated").storage()));
  EXPECT_EQ(Field(page, "next_after").as_string(), starts[1]);
  page = store.Discover("application_start_id", starts[1], 2U);
  EXPECT_EQ(values(page), (std::vector<std::string>{starts[0]}));
  EXPECT_FALSE(std::get<bool>(Field(page, "truncated").storage()));
  ExpectHistorianError([&] { (void)store.Discover("application_start_id", "", 33U); }, "historian_query_invalid");
}

TEST(EventHistorian, PreviousSessionRowsAreFiledUnderTheStartTheyDescribe) {
  TemporaryDirectory directory;
  const auto operation = OperationHistoryEvent(kEarlierStart, 7.0, "accepted");
  {
    SqliteEventHistoryStore store(directory.path(), kEarlierStart);
    ASSERT_EQ(store.Append(operation), IEventHistoryStore::AppendStatus::kStored);
  }
  const auto report = MakeHistorianEvent("manyforge.workbench", "previous_session_report", "INFO", 0, std::nullopt,
                                         DescribedReport(CanonicalValue(kEarlierStart)));
  const auto alarm = MakeHistorianEvent(
      "manyforge.alarm", "operator_alarm_activated", "INFO", 400, Utc("2026-11-13T00:00:03Z"),
      CanonicalValue(CanonicalValue::Object{
          {"definition_id", CanonicalValue("manyforge.runtime.previous_session_unclean")},
          {"details", CanonicalValue(CanonicalValue::Object{
                          {"previous_session", DescribedReport(CanonicalValue(kEarlierStart))}})}}));
  const auto unknown = MakeHistorianEvent("manyforge.workbench", "previous_session_report", "INFO", 0, std::nullopt,
                                          DescribedReport(CanonicalValue(nullptr), 'c'));
  for (const bool reopened : {false, true}) {
    SqliteEventHistoryStore store(directory.path(), kStart);
    if (!reopened) {
      for (const auto *event : {&report, &alarm, &unknown}) {
        ASSERT_EQ(store.Append(*event), IEventHistoryStore::AppendStatus::kStored);
      }
    }
    // "Operation 7 of the previous start": its own row, the report and the alarm.
    HistorianQuery previous;
    previous.correlations = {{"operation_id", "7"}};
    previous.application_start_id = kEarlierStart;
    std::set<std::string> found;
    for (const auto &row : store.Query(previous).events) found.insert(row.event.event_id);
    EXPECT_EQ(found, (std::set<std::string>{operation.event_id, report.event_id, alarm.event_id}));
    // Not under the current start's operation 7.
    HistorianQuery current;
    current.correlations = {{"operation_id", "7"}};
    EXPECT_TRUE(store.Query(current).events.empty());
    // A report that names no start (no operations) stays with the writing start.
    current.correlations.clear();
    current.application_start_id = kStart;
    const auto rows = store.Query(current).events;
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_EQ(rows.front().event.event_id, unknown.event_id);
  }
}

TEST(EventHistorian, PageAndSummaryRowsNameTheirStart) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  ASSERT_EQ(store.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored);
  HistorianQuery query;
  const auto summary = store.QuerySummaries(query);
  const auto &summary_rows = Field(summary, "events").as_array();
  ASSERT_EQ(summary_rows.size(), 1U);
  EXPECT_EQ(Field(summary_rows.front(), "application_start_id").as_string(), kStart);
  const auto page = HistorianPageValue(store.Query(query));
  const auto &page_rows = Field(page, "events").as_array();
  ASSERT_EQ(page_rows.size(), 1U);
  EXPECT_EQ(Field(page_rows.front(), "application_start_id").as_string(), kStart);
  EXPECT_EQ(store.Read(1U)->application_start_id, kStart);
}

// OD-454: History reads never wait for the writer's disk work. The writer is
// held inside its append transaction (the store's own writer clock, called
// in every append before the commit, blocks on a gate); queries on another
// thread answer at once from the last committed snapshot, without the
// write in progress. Before the read connection, every query waited on the
// writer's lock until the write ended.
TEST(EventHistorian, AQueryNeverWaitsForAWriteInProgress) {
  TemporaryDirectory directory;
  std::mutex mutex;
  std::condition_variable changed;
  bool hold = false;
  bool entered = false;
  bool release = false;
  std::thread::id writer;
  const HistorianWriterClock clock = [&] {
    std::unique_lock lock(mutex);
    if (hold && std::this_thread::get_id() == writer) {
      entered = true;
      changed.notify_all();
      changed.wait(lock, [&] { return release; });
    }
    return std::int64_t{1000};
  };
  SqliteEventHistoryStore store(directory.path(), kStart, {}, clock);
  ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored);
  const auto open_gate = [&] {
    {
      const std::lock_guard lock(mutex);
      release = true;
    }
    changed.notify_all();
  };
  auto writing = std::async(std::launch::async, [&] {
    {
      const std::lock_guard lock(mutex);
      writer = std::this_thread::get_id();
      hold = true;
    }
    return store.Append(Event(2));
  });
  {
    std::unique_lock lock(mutex);
    const bool inside = changed.wait_for(lock, std::chrono::seconds(10), [&] { return entered; });
    lock.unlock();
    if (!inside) open_gate();
    ASSERT_TRUE(inside);
  }
  // The writer is now inside its transaction, holding its lock.
  auto reading = std::async(std::launch::async, [&] {
    return std::make_pair(store.Query(HistorianQuery{}), store.Read(1U).has_value());
  });
  const bool answered = reading.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
  open_gate();
  EXPECT_TRUE(answered) << "a query waited for the write in progress";
  const auto [page, read] = reading.get();
  EXPECT_EQ(page.events.size(), 1U);  // the last committed snapshot only
  EXPECT_TRUE(read);
  EXPECT_EQ(writing.get(), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(store.Query(HistorianQuery{}).events.size(), 2U);
}

// OD-497 (20) M13: the payload is encoded once when the event is made; the
// identity and the stored text written around those bytes are exactly the
// value forms they replaced (stored rows stay byte-equal).
TEST(EventHistorian, OneEncodePerRecordKeepsTheIdentityAndStoredTextByteEqual) {
  const auto utc_form = [](const HistorianEvent &event) {
    return event.occurred_at_utc_ns ? content_identity::nonnegative_int64_value(*event.occurred_at_utc_ns)
                                    : CanonicalValue(nullptr);
  };
  const auto value_form = [&utc_form](const HistorianEvent &event) {
    const bool legacy = static_cast<std::uint64_t>(event.occurred_at_ns) <= 9007199254740991ULL;
    return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
        {"component", CanonicalValue(event.component)},
        {"event_id", CanonicalValue(event.event_id)},
        {"event_type", CanonicalValue(event.event_type)},
        {"occurred_at_ns", content_identity::nonnegative_int64_value(event.occurred_at_ns)},
        {"occurred_at_utc_ns", utc_form(event)},
        {"payload", event.payload},
        {"schema_version", CanonicalValue(legacy ? "manyforge.historian_event.v1"
                                                 : "manyforge.historian_event.v3")},
        {"severity", CanonicalValue(event.severity)},
    }));
  };
  const auto identity_form = [&utc_form](const HistorianEvent &event) {
    return "event-" +
           content_identity::framed_sha256(
               "manyforge-historian-event",
               static_cast<std::uint64_t>(event.occurred_at_ns) <= 9007199254740991ULL ? "v1" : "v2",
               CanonicalValue(CanonicalValue::Object{
                   {"component", CanonicalValue(event.component)},
                   {"event_type", CanonicalValue(event.event_type)},
                   {"occurred_at_ns", content_identity::nonnegative_int64_value(event.occurred_at_ns)},
                   {"occurred_at_utc_ns", utc_form(event)},
                   {"payload", event.payload},
                   {"severity", CanonicalValue(event.severity)},
               }))
               .substr(7U, 32U);
  };
  std::vector<HistorianEvent> events{Event(1U), OperationFailureEvent("planning \"failed\" \xC3\xA9")};
  events.push_back(MakeHistorianEvent(
      "manyforge.composer", "client_incident_resolved", "WARN", 9007199254740993LL,
      Utc("2026-09-04T12:00:00.5+02:00"),
      CanonicalValue(CanonicalValue::Object{{"z", CanonicalValue(1.5)},
                                            {"a", CanonicalValue(CanonicalValue::Array{})},
                                            {"\xC3\xA9", CanonicalValue(nullptr)}})));
  for (const auto &event : events) {
    EXPECT_EQ(event.payload_json, content_identity::canonical_json(event.payload));
    EXPECT_EQ(HistorianPersistenceJson(event), value_form(event));
    EXPECT_EQ(event.event_id, identity_form(event));
  }
  // A stored row reads back with the same bytes and identity.
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  for (const auto &event : events)
    ASSERT_EQ(store.Append(event), IEventHistoryStore::AppendStatus::kStored);
  for (std::uint64_t sequence = 1U; sequence <= events.size(); ++sequence) {
    const auto stored = store.Read(sequence);
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->event.payload_json, events[sequence - 1U].payload_json);
    EXPECT_EQ(HistorianPersistenceJson(stored->event), value_form(events[sequence - 1U]));
  }
}

// OD-495 (8 rule 2), C17: a queue full of ordinary records still takes Stop
// records, up to the Stop share; ordinary records never use the share.
TEST(EventHistorian, StopRecordsTakeTheStopShareThatOrdinaryRecordsCannotFill) {
  auto store = std::make_shared<ControllableStore>();
  store->SetBlocked(true);
  testing::internal::CaptureStderr();
  AsyncEventHistorian historian(store, 2U);
  ASSERT_TRUE(historian.TryEnqueue(Event(1U)));
  ASSERT_TRUE(store->WaitForAppendCalls(1U, 2s));
  ASSERT_TRUE(historian.TryEnqueue(Event(2U)));
  EXPECT_FALSE(historian.TryEnqueue(Event(3U)));
  const auto stop = [](const std::uint64_t index, const char *type) {
    return Event(index, "manyforge.runtime", type);
  };
  EXPECT_TRUE(IsHistorianStopRecord(stop(1U, "stop_event_accepted")));
  EXPECT_TRUE(IsHistorianStopRecord(stop(1U, "stop_event_completed")));
  EXPECT_FALSE(IsHistorianStopRecord(Event(1U)));
  for (std::uint64_t index = 0U; index < core::kJournalQueueStopReserve; ++index)
    ASSERT_TRUE(historian.TryEnqueue(stop(100U + index, index % 2U == 0U ? "stop_event_accepted"
                                                                       : "stop_event_completed")))
        << index;
  EXPECT_FALSE(historian.TryEnqueue(stop(1000U, "stop_event_accepted")));
  EXPECT_FALSE(historian.TryEnqueue(Event(4U)));
  const auto health = historian.Health();
  EXPECT_EQ(health.queue_depth, 2U + core::kJournalQueueStopReserve);
  // OD-499 (49): the reported capacity is the ordinary capacity plus the Stop
  // share, so queue_depth never exceeds it.
  EXPECT_EQ(health.queue_capacity, 2U + core::kJournalQueueStopReserve);
  EXPECT_EQ(health.queue_depth, health.queue_capacity);
  EXPECT_EQ(health.overflow_count, 3U);
  store->SetBlocked(false);
  ASSERT_TRUE(historian.WaitUntilIdle(5s));
  EXPECT_TRUE(store->Stored(stop(100U, "stop_event_accepted").event_id));
  historian.Shutdown();
  static_cast<void>(testing::internal::GetCapturedStderr());
}

// OD-497 (19): the newest committed sequence, without a database read, and
// the commit observer called after each storing commit with no lock held.
TEST(EventHistorian, TheLastCommittedSequenceIsPublishedAfterEachCommit) {
  TemporaryDirectory directory;
  std::vector<std::uint64_t> observed;
  std::shared_ptr<SqliteEventHistoryStore> store;
  {
    SqliteEventHistoryStore first(directory.path(), kStart);
    EXPECT_EQ(first.LastCommittedSequence(), 0U);
    ASSERT_EQ(first.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_EQ(first.LastCommittedSequence(), 1U);
  }
  store = std::make_shared<SqliteEventHistoryStore>(
      directory.path(), kStart, HistorianCaptureLimits{}, HistorianWriterClock{},
      [&](const std::uint64_t sequence) {
        // No store lock is held: a read from here does not wait.
        EXPECT_EQ(store->LastCommittedSequence(), sequence);
        observed.push_back(sequence);
      });
  // Reopened: it starts at the newest retained record.
  EXPECT_EQ(store->LastCommittedSequence(), 1U);
  const std::vector<HistorianEvent> batch{Event(2U), Event(3U)};
  ASSERT_FALSE(store->AppendBatch(batch).failure);
  // A duplicate commits nothing new: no call.
  ASSERT_EQ(store->Append(Event(3U)), IEventHistoryStore::AppendStatus::kDuplicate);
  ASSERT_EQ(store->Append(Event(4U)), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(observed, (std::vector<std::uint64_t>{3U, 4U}));
  EXPECT_EQ(store->LastCommittedSequence(), 4U);
}

// OD-497 (20) M14: a Reader reads on its own connection with the store's
// answers and refusals; readers do not wait for each other.
TEST(EventHistorian, ReadersAnswerAsTheStoreOnTheirOwnConnections) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  for (std::uint64_t index = 1U; index <= 5U; ++index)
    ASSERT_EQ(store.Append(Event(index)), IEventHistoryStore::AppendStatus::kStored);
  auto first = store.OpenReader();
  auto second = store.OpenReader();
  HistorianQuery query;
  query.limit = 3U;
  const auto json = [](const CanonicalValue &value) { return content_identity::canonical_json(value); };
  EXPECT_EQ(json(HistorianPageValue(first->Query(query))), json(HistorianPageValue(store.Query(query))));
  EXPECT_EQ(json(first->QuerySummaries(query)), json(store.QuerySummaries(query)));
  EXPECT_EQ(json(HistorianExportPageValue(second->QueryExport(query))),
            json(HistorianExportPageValue(store.QueryExport(query))));
  EXPECT_EQ(json(second->Captures(std::nullopt, 4U)), json(store.Captures(std::nullopt, 4U)));
  EXPECT_EQ(json(first->Discover("component", "", 4U, std::nullopt)),
            json(store.Discover("component", "", 4U, std::nullopt)));
  EXPECT_EQ(first->Read(2U)->event.event_id, store.Read(2U)->event.event_id);
  EXPECT_FALSE(second->Read(9U));
  ExpectHistorianError([&] { (void)first->Captures(std::nullopt, 0U); }, "historian_query_invalid");
  // Parallel reads, each on its own connection, see the same committed rows.
  std::vector<std::future<std::size_t>> reads;
  std::vector<std::unique_ptr<SqliteEventHistoryStore::Reader>> readers;
  for (int index = 0; index < 8; ++index) readers.push_back(store.OpenReader());
  for (auto &reader : readers)
    reads.push_back(std::async(std::launch::async, [&reader] {
      HistorianQuery all;
      all.limit = 100U;
      return reader->Query(all).events.size();
    }));
  for (auto &read : reads) EXPECT_EQ(read.get(), 5U);
  store.Close();
  ExpectHistorianError([&] { (void)first->Read(1U); }, "historian_closed");
}

// OD-484: Close sets SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE so shutdown never blocks
// on a WAL checkpoint; the -wal file stays present on disk and every committed
// event is readable after reopen.
TEST(EventHistorian, CloseSkipsWalCheckpointAndReopenReadsEveryCommittedEvent) {
  TemporaryDirectory directory;
  const std::filesystem::path db_path = SqliteEventHistoryStore::DatabasePath(directory.path());
  const std::filesystem::path wal_path(db_path.string() + "-wal");
  constexpr std::uint64_t kCount = 5U;
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    for (std::uint64_t index = 1U; index <= kCount; ++index)
      ASSERT_EQ(store.Append(Event(index)), IEventHistoryStore::AppendStatus::kStored);
    store.Close();
  }
  ASSERT_TRUE(std::filesystem::exists(wal_path))
      << "OD-484: expected uncheckpointed -wal file to remain after Close(): " << wal_path;
  EXPECT_GT(std::filesystem::file_size(wal_path), 0U);

  SqliteEventHistoryStore reopened(directory.path(), kStart);
  EXPECT_EQ(reopened.LastCommittedSequence(), kCount);
  HistorianQuery query;
  query.limit = 100U;
  const auto page = reopened.Query(query);
  ASSERT_EQ(page.events.size(), kCount);
  for (std::uint64_t index = 1U; index <= kCount; ++index) {
    const auto expected = Event(index);
    EXPECT_EQ(page.events[static_cast<std::size_t>(kCount - index)].event.event_id, expected.event_id);
    const auto single = reopened.Read(index);
    ASSERT_TRUE(single.has_value());
    EXPECT_EQ(single->event.event_id, expected.event_id);
  }
}


// ---------------------------------------------------------------------------
// History slice 1 (OD-550, OD-553, OD-558 (2), OD-591): five retention
// classes with fixed byte budgets, sync at commit for the change log, and
// reads bounded by the rows they examine.

HistorianEvent ClassEvent(const std::uint64_t index, const std::string &event_type, std::string severity = "INFO",
                          const std::size_t data_bytes = 0U) {
  CanonicalValue::Object payload{{"index", CanonicalValue(static_cast<double>(index))}};
  if (data_bytes != 0U) payload.emplace_back("data", CanonicalValue(std::string(data_bytes, 'c')));
  return MakeHistorianEvent("manyforge.runtime", event_type, std::move(severity),
                            static_cast<std::int64_t>(index), Utc("2026-12-16T00:00:00Z"),
                            CanonicalValue(std::move(payload)));
}

TEST(EventHistorian, TheFiveRetentionClassesAreMappedByEventType) {
  TemporaryDirectory directory;
  // signal_recording_saved opens a capture. Keep preceding rows charged
  // to their own partitions so the counts measure their classification.
  SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits());
  std::uint64_t index = 0;
  const auto add = [&](const std::string &type, const std::string &severity = "INFO") {
    ASSERT_EQ(store.Append(ClassEvent(++index, type, severity)), IEventHistoryStore::AppendStatus::kStored);
  };
  add("operation_progressed");
  add("stop_requested");
  add("program_node_counts");
  for (const auto *type : {"application_started", "apply_finished", "applied_content", "applied_content_segment",
                           "system_time_changed", "history_exported"})
    add(type);
  add("signal_recording_saved");
  add("signal_recording_segment");
  const auto retention = store.Query(HistorianQuery{}).retention;
  ASSERT_EQ(Field(retention, "partitions").as_array().size(), 5U);
  const std::array<std::string_view, 5> names{"routine", "important", "node_attempts", "change_log",
                                              "signal_recordings"};
  // The defaults (OD-591 Q-2): events share what the 8 GiB file allows at
  // 62/16/22 after the capture budget, the change log and 64 recordings of
  // 4 MiB.
  const std::array<std::int64_t, 5> budgets{811346136, 209379648, 287897016, 536870912, 268435456};
  EXPECT_EQ(HistorianClassBudgets{}.record_bytes, budgets);
  EXPECT_EQ(Field(retention, "database_page_byte_limit").as_string(), "8589934592");
  const std::array<std::uint64_t, 5> counts{1U, 1U, 1U, 6U, 2U};
  for (std::size_t part = 0; part < 5U; ++part) {
    EXPECT_EQ(Field(RetentionPart(retention, part), "partition").as_string(), names[part]);
    EXPECT_EQ(Field(RetentionPart(retention, part), "record_byte_limit").as_string(), std::to_string(budgets[part]));
    EXPECT_EQ(PartCount(retention, part, "retained_count"), counts[part]) << names[part];
  }
}

TEST(EventHistorian, EventsNeverPruneTheChangeLogAndItPrunesOnlyItself) {
  TemporaryDirectory directory;
  auto budgets = TestClassBudget(0, 3 * RecordBytes(ClassEvent(30, "operation_progressed")));
  budgets.record_bytes[2] = 3 * RecordBytes(ClassEvent(29, "program_node_counts"));
  budgets.record_bytes[3] = RecordBytes(ClassEvent(2, "application_started")) +
      RecordBytes(ClassEvent(31, "history_exported")) +
      RecordBytes(ClassEvent(32, "system_time_changed"));
  {
    SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
    ASSERT_EQ(store.Append(ClassEvent(1, "apply_finished")), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(ClassEvent(2, "application_started")), IEventHistoryStore::AppendStatus::kStored);
    for (std::uint64_t index = 3; index <= 30; ++index)
      ASSERT_EQ(store.Append(ClassEvent(index, index % 2 == 0 ? "operation_progressed" : "program_node_counts")),
                IEventHistoryStore::AppendStatus::kStored);
    const auto retention = store.Query(HistorianQuery{}).retention;
    EXPECT_EQ(PartCount(retention, 3, "retained_count"), 2U);
    EXPECT_EQ(PartCount(retention, 3, "pruned_count"), 0U);
    EXPECT_GT(PartCount(retention, 0, "pruned_count"), 0U);
    EXPECT_GT(PartCount(retention, 2, "pruned_count"), 0U);
    EXPECT_TRUE(store.Read(1U));
    EXPECT_TRUE(store.Read(2U));
    // A full change log prunes its own oldest row and records the gap in its
    // own status; the other classes' status does not move.
    const auto routine_pruned = PartCount(retention, 0, "pruned_count");
    ASSERT_EQ(store.Append(ClassEvent(31, "history_exported")), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(ClassEvent(32, "system_time_changed")), IEventHistoryStore::AppendStatus::kStored);
    const auto after = store.Query(HistorianQuery{}).retention;
    EXPECT_EQ(PartCount(after, 3, "retained_count"), 3U);
    EXPECT_EQ(PartCount(after, 3, "pruned_count"), 1U);
    EXPECT_EQ(Field(RetentionPart(after, 3), "last_pruned_sequence").as_string(), "1");
    EXPECT_EQ(PartCount(after, 0, "pruned_count"), routine_pruned);
    EXPECT_FALSE(store.Read(1U));
    EXPECT_TRUE(store.Read(2U));
  }
  // The usage is rebuilt from the stored class of each row.
  SqliteEventHistoryStore reopened(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
  ASSERT_EQ(reopened.Append(ClassEvent(33, "history_exported")), IEventHistoryStore::AppendStatus::kStored);
  const auto retention = reopened.Query(HistorianQuery{}).retention;
  EXPECT_EQ(PartCount(retention, 3, "retained_count"), 3U);
  EXPECT_EQ(PartCount(retention, 3, "pruned_count"), 2U);
}

HistorianEvent DocumentSegment(std::uint64_t index, std::uint64_t segment, std::size_t data_bytes);

TEST(EventHistorian, TheChangeLogHasItsOwnFixedByteBudgetAndEventsDoNotTouchIt) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, SmallClassBudgets());
  // 270 segments of an unreferenced document exceed the 64 MiB change
  // log budget. Orphan pruning identifies them by their content digest.
  for (std::uint64_t index = 1; index <= 270; ++index)
    ASSERT_EQ(store.Append(DocumentSegment(index, index - 1U, 250000U)),
              IEventHistoryStore::AppendStatus::kStored);
  // Routine records beyond their own budget never take change rows.
  for (std::uint64_t index = 271; index <= 400; ++index)
    ASSERT_EQ(store.Append(ClassEvent(index, "operation_progressed", "INFO", 250000U)),
              IEventHistoryStore::AppendStatus::kStored);
  HistorianQuery none;
  none.components = {"absent"};
  const auto retention = store.Query(none).retention;
  EXPECT_GT(PartCount(retention, 3, "pruned_count"), 0U);
  EXPECT_GT(PartCount(retention, 3, "retained_bytes"), 33554432U);
  EXPECT_LE(PartCount(retention, 3, "retained_bytes"), 67108864U);
  EXPECT_EQ(PartCount(retention, 3, "retained_count") + PartCount(retention, 3, "pruned_count"), 270U);
  EXPECT_GT(PartCount(retention, 0, "pruned_count"), 0U);
  EXPECT_FALSE(store.Read(1U));
  EXPECT_TRUE(store.Read(270U));
  EXPECT_TRUE(store.Read(400U));
  const auto last_pruned = std::stoull(Field(RetentionPart(retention, 3), "last_pruned_sequence").as_string());
  EXPECT_TRUE(store.Read(last_pruned + 1U));
}

TEST(EventHistorian, ABatchHoldingAChangeRecordIsSyncedAtItsCommit) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto commit = [&](std::vector<HistorianEvent> events) {
    const auto result = store.AppendBatch(events);
    EXPECT_FALSE(result.failure);
    EXPECT_EQ(result.statuses.size(), events.size());
    return store.LastCommitDurable();
  };
  EXPECT_FALSE(commit({ClassEvent(1, "operation_progressed")}));
  EXPECT_TRUE(commit({ClassEvent(2, "operation_progressed"), ClassEvent(3, "apply_finished")}));
  EXPECT_TRUE(commit({ClassEvent(4, "application_started")}));
  EXPECT_FALSE(commit({ClassEvent(5, "operation_progressed"), ClassEvent(6, "signal_recording_saved")}));
  // The synchronous append commits through the same function.
  ASSERT_EQ(store.Append(ClassEvent(7, "history_exported")), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_TRUE(store.LastCommitDurable());
  ASSERT_EQ(store.Append(ClassEvent(8, "operation_progressed")), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_FALSE(store.LastCommitDurable());
}

// A store of more rows than one page examines: the oldest row is the only
// match of the needle filters.
class ScanBoundStore {
 public:
  static constexpr std::uint64_t kRows = kMaximumScannedRowsPerPage + 50U;

  ScanBoundStore() : store_(directory_.path(), kStart) {
    std::vector<HistorianEvent> batch;
    const auto flush = [&] {
      const auto result = store_.AppendBatch(batch);
      ASSERT_FALSE(result.failure);
      ASSERT_EQ(result.statuses.size(), batch.size());
      batch.clear();
    };
    for (std::uint64_t index = 1; index <= kRows; ++index) {
      if (index == 1U) {
        batch.push_back(MakeHistorianEvent(
            "manyforge.runtime", "needle_event", "INFO", 1, Utc("2026-12-16T00:00:00Z"),
            CanonicalValue(CanonicalValue::Object{{"message", CanonicalValue("needle in the haystack")},
                                                  {"operation_id", CanonicalValue(77.0)}})));
      } else {
        batch.push_back(ClassEvent(index, "operation_progressed"));
      }
      if (batch.size() == kMaximumHistorianBatchEvents) flush();
    }
    if (!batch.empty()) flush();
  }
  SqliteEventHistoryStore &store() { return store_; }

 private:
  TemporaryDirectory directory_;
  SqliteEventHistoryStore store_;
};

TEST(EventHistorian, AFilteredPageExaminesAtMostTheScanBoundAndContinuesByItsCursor) {
  ScanBoundStore fixture;
  auto &store = fixture.store();
  HistorianQuery query;
  query.event_types = {"needle_event"};
  query.limit = 10U;
  // The first page examines the newest 20000 rows: it holds nothing, says it
  // is not the end, and its cursor is the oldest row it examined.
  const auto first = store.Query(query);
  EXPECT_TRUE(first.events.empty());
  EXPECT_TRUE(first.truncated);
  ASSERT_TRUE(first.next_before_sequence.has_value());
  EXPECT_EQ(*first.next_before_sequence, ScanBoundStore::kRows - kMaximumScannedRowsPerPage + 1U);
  // The page after it reaches the start of History and finds the row.
  query.before_sequence = first.next_before_sequence;
  const auto second = store.Query(query);
  ASSERT_EQ(second.events.size(), 1U);
  EXPECT_EQ(second.events.front().sequence, 1U);
  EXPECT_FALSE(second.truncated);
  EXPECT_FALSE(second.next_before_sequence.has_value());
}

TEST(EventHistorian, AscendingHistoryReportsRetentionGapAndResumesExclusively) {
  TemporaryDirectory directory;
  const auto second = RoutineEvent(2);
  const auto third = RoutineEvent(3);
  const auto budgets = TestClassBudget(0, RecordBytes(second) + RecordBytes(third));
  SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, budgets);
  HistorianQuery query;
  query.after_sequence = 0U;
  const auto empty = store.Query(query);
  EXPECT_FALSE(empty.oldest_kept_sequence);
  EXPECT_FALSE(empty.next_after_sequence);
  EXPECT_FALSE(empty.gap);
  ASSERT_EQ(store.Append(RoutineEvent(1)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(second), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(third), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_FALSE(store.Read(1U));

  query.limit = 1U;
  const auto initial = store.Query(query);
  ASSERT_EQ(initial.events.size(), 1U);
  EXPECT_EQ(initial.events.front().sequence, 2U);
  EXPECT_EQ(initial.oldest_kept_sequence, 2U);
  EXPECT_FALSE(initial.gap);

  query.after_sequence = 1U;
  const auto expired = store.Query(query);
  ASSERT_EQ(expired.events.size(), 1U);
  EXPECT_EQ(expired.events.front().sequence, 2U);
  EXPECT_EQ(expired.gap, HistorianPageGap::kHistoryCursorExpired);
  EXPECT_TRUE(expired.truncated);
  EXPECT_EQ(expired.oldest_kept_sequence, 2U);
  EXPECT_EQ(expired.next_after_sequence, 2U);
  EXPECT_FALSE(expired.next_before_sequence);
  const auto summary = store.QuerySummaries(query);
  EXPECT_EQ(Field(summary, "oldest_kept_sequence").as_number(), 2.0);
  EXPECT_EQ(Field(summary, "gap").as_string(), "history_cursor_expired");
  EXPECT_EQ(Field(summary, "next_after_sequence").as_number(), 2.0);

  query.after_sequence = expired.next_after_sequence;
  const auto resumed = store.Query(query);
  ASSERT_EQ(resumed.events.size(), 1U);
  EXPECT_EQ(resumed.events.front().sequence, 3U);
  EXPECT_EQ(resumed.oldest_kept_sequence, 2U);
  EXPECT_FALSE(resumed.gap);
  EXPECT_FALSE(resumed.truncated);
  EXPECT_FALSE(resumed.next_after_sequence);

  query.before_sequence = 3U;
  ExpectHistorianError([&] { static_cast<void>(store.Query(query)); }, "historian_query_invalid");
}

TEST(EventHistorian, AscendingHistoryDoesNotTreatPrunedInteriorRowsAsCursorGap) {
  TemporaryDirectory directory;
  const auto kept = RoutineEvent(3);
  SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {},
                                TestClassBudget(0, RecordBytes(kept)));
  ASSERT_EQ(store.Append(ClassEvent(1, "system_time_changed")), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(RoutineEvent(2)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(kept), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_FALSE(store.Read(2U));

  HistorianQuery query;
  query.after_sequence = 2U;
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().sequence, 3U);
  EXPECT_EQ(page.oldest_kept_sequence, 1U);
  EXPECT_FALSE(page.gap);
}

TEST(EventHistorian, AnEmptyAscendingScanWindowContinuesAfterItsLastExaminedRow) {
  ScanBoundStore fixture;
  HistorianQuery query;
  query.after_sequence = 1U;
  query.event_types = {"needle_event"};
  query.limit = 10U;
  const auto first = fixture.store().Query(query);
  EXPECT_TRUE(first.events.empty());
  EXPECT_TRUE(first.truncated);
  EXPECT_FALSE(first.next_before_sequence);
  EXPECT_EQ(first.next_after_sequence, kMaximumScannedRowsPerPage + 1U);
  EXPECT_EQ(first.oldest_kept_sequence, 1U);
  EXPECT_FALSE(first.gap);

  query.after_sequence = first.next_after_sequence;
  const auto second = fixture.store().Query(query);
  EXPECT_TRUE(second.events.empty());
  EXPECT_FALSE(second.truncated);
  EXPECT_FALSE(second.next_after_sequence);
  EXPECT_FALSE(second.gap);
}

TEST(EventHistorian, SearchKeyAndSummaryPagesFollowTheSameBound) {
  ScanBoundStore fixture;
  auto &store = fixture.store();
  const auto follow = [&](HistorianQuery query, const auto &read) {
    std::size_t pages = 0;
    std::size_t found = 0;
    for (;;) {
      ++pages;
      const auto page = read(query);
      found += page.events.size();
      if (!page.truncated) break;
      EXPECT_TRUE(page.next_before_sequence.has_value());
      query.before_sequence = page.next_before_sequence;
    }
    EXPECT_EQ(found, 1U);
    EXPECT_EQ(pages, 2U);
  };
  HistorianQuery search;
  search.search = "needle in the haystack";
  follow(search, [&](const HistorianQuery &query) { return store.Query(query); });
  HistorianQuery key;
  key.correlations = {{"operation_id", "77"}};
  key.application_start_id = kStart;
  follow(key, [&](const HistorianQuery &query) { return store.Query(query); });
  HistorianQuery exported;
  exported.event_types = {"needle_event"};
  follow(exported, [&](const HistorianQuery &query) { return store.QueryExport(query); });
  // The summary page carries the same cursor.
  HistorianQuery summary;
  summary.event_types = {"needle_event"};
  const auto page = store.QuerySummaries(summary);
  EXPECT_TRUE(Field(page, "truncated").as_bool());
  EXPECT_TRUE(Field(page, "events").as_array().empty());
  EXPECT_EQ(Field(page, "next_before_sequence").as_number(),
            static_cast<double>(ScanBoundStore::kRows - kMaximumScannedRowsPerPage + 1U));
  // A page whose filter matches within the bound is not marked truncated by it
  // while it fills its limit, and an unfiltered page keeps its row limit.
  HistorianQuery recent;
  recent.limit = 5U;
  const auto newest = store.Query(recent);
  ASSERT_EQ(newest.events.size(), 5U);
  EXPECT_TRUE(newest.truncated);
  EXPECT_EQ(*newest.next_before_sequence, ScanBoundStore::kRows - 4U);
}

TEST(EventHistorian, AnEmptyHistoryAndAnExactFitAreNotTruncated) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  HistorianQuery query;
  query.event_types = {"absent"};
  EXPECT_FALSE(store.Query(query).truncated);
  ASSERT_EQ(store.Append(Event(1U)), IEventHistoryStore::AppendStatus::kStored);
  const auto page = store.Query(query);
  EXPECT_TRUE(page.events.empty());
  EXPECT_FALSE(page.truncated);
  EXPECT_FALSE(page.next_before_sequence.has_value());
}

TEST(EventHistorian, AnEarlierFormatTenFileIsListedAndTheFileOfThisFormatStartsEmpty) {
  TemporaryDirectory directory;
  EXPECT_EQ(SqliteEventHistoryStore::DatabasePath(directory.path()).filename().string(), "history.v11.sqlite3");
  const std::string unreadable = "a history.v10 file of 0.4.x";
  {
    std::FILE *output = std::fopen((directory.path() / "history.v10.sqlite3").c_str(), "wb");
    ASSERT_NE(output, nullptr);
    std::fputs(unreadable.c_str(), output);
    std::fclose(output);
  }
  SqliteEventHistoryStore store(directory.path(), kStart);
  EXPECT_EQ(store.LastCommittedSequence(), 0U);
  EXPECT_TRUE(store.Query(HistorianQuery{}).events.empty());
  const auto older = Field(store.Query(HistorianQuery{}).retention, "older_history_files").as_array();
  ASSERT_EQ(older.size(), 1U);
  EXPECT_EQ(Field(older[0], "file_name").as_string(), "history.v10.sqlite3");
  EXPECT_EQ(Field(older[0], "format").as_string(), "10");
  std::FILE *input = std::fopen((directory.path() / "history.v10.sqlite3").c_str(), "rb");
  ASSERT_NE(input, nullptr);
  std::string content(64U, '\0');
  content.resize(std::fread(content.data(), 1U, content.size(), input));
  std::fclose(input);
  EXPECT_EQ(content, unreadable);
}

// A saved signal recording is a header and its segments, keyed by
// `signal_recording_id`; the signal recording class prunes it whole (OD-550 (4)).
HistorianEvent SignalRecordingEvent(const std::uint64_t index, const std::string &recording,
                                    const bool header) {
  return MakeHistorianEvent("manyforge.execution_host",
                            header ? "signal_recording_saved" : "signal_recording_segment",
                            header ? "WARN" : "INFO", static_cast<std::int64_t>(100U + index),
                            Utc("2026-12-16T00:00:00Z"),
                            CanonicalValue(CanonicalValue::Object{
                                {"signal_recording_id", CanonicalValue(recording)},
                                {"index", CanonicalValue(static_cast<double>(index))}}));
}

TEST(EventHistorian, SignalRecordingsArePrunedWholeAndOnlyWithinTheirOwnClass) {
  TemporaryDirectory directory;
  const auto budgets = TestClassBudget(4, RecordBytes(SignalRecordingEvent(10, "a-1", true)) +
      RecordBytes(SignalRecordingEvent(11, "a-1", false)) +
      RecordBytes(SignalRecordingEvent(12, "a-1", false)) +
      RecordBytes(SignalRecordingEvent(13, "a-2", true)) +
      RecordBytes(SignalRecordingEvent(14, "a-2", false)));
  SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
  ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored);
  std::uint64_t index = 10;
  const auto save = [&](const std::string &recording, const int segments) {
    ASSERT_EQ(store.Append(SignalRecordingEvent(index++, recording, true)), IEventHistoryStore::AppendStatus::kStored);
    for (int i = 0; i < segments; ++i)
      ASSERT_EQ(store.Append(SignalRecordingEvent(index++, recording, false)), IEventHistoryStore::AppendStatus::kStored);
  };
  save("a-1", 2);  // 3 rows
  save("a-2", 1);  // 5 rows: at the class's byte budget
  HistorianQuery first;
  first.correlations = {{"signal_recording_id", "a-1"}};
  EXPECT_EQ(store.Query(first).events.size(), 3U);
  save("a-3", 1);  // 7 rows: a-1 goes whole, a-2 stays
  EXPECT_EQ(store.Query(first).events.size(), 0U);
  HistorianQuery second;
  second.correlations = {{"signal_recording_id", "a-2"}};
  EXPECT_EQ(store.Query(second).events.size(), 2U);
  const auto retention = store.Query(HistorianQuery{}).retention;
  EXPECT_EQ(PartCount(retention, 4, "retained_count"), 4U);
  EXPECT_EQ(PartCount(retention, 4, "pruned_count"), 3U);
  EXPECT_EQ(PartCount(retention, 0, "pruned_count"), 0U);
  EXPECT_TRUE(store.Read(1U));
}

TEST(EventHistorian, ASignalRecordingIsAFailureCaptureTrigger) {
  EXPECT_TRUE(SignalRecordingEvent(1, "a-1", true).severity == "WARN");
  TemporaryDirectory directory;
  FakeWriterClock clock;
  SqliteEventHistoryStore store(directory.path(), kStart, SmallCaptureLimits(), clock.Clock());
  ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(SignalRecordingEvent(2, "a-1", true)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(SignalRecordingEvent(3, "a-1", false)), IEventHistoryStore::AppendStatus::kStored);
  // The header opens a capture of the event rows; the recording's own rows
  // are neither protected nor in its tail (OD-550 (4)).
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  EXPECT_EQ(Field(captures.front(), "trigger_sequence").as_number(), 2.0);
  EXPECT_EQ(Field(captures.front(), "first_sequence").as_number(), 1.0);
  EXPECT_EQ(Field(captures.front(), "tail_rows").as_number(), 0.0);
  const auto retention = store.Query(HistorianQuery{}).retention;
  EXPECT_EQ(Field(Field(retention, "captures"), "protected_count").as_string(), "1");
  EXPECT_EQ(PartCount(retention, 4, "retained_count"), 2U);
}

// History times are integer UTC nanoseconds (format 11). 0.4.x History
// (format 10) is never read or converted (OD-591 Q-1).

CanonicalValue JsonObject(CanonicalValue::Object members) { return CanonicalValue(std::move(members)); }
CanonicalValue UtcValue(const std::int64_t ns) { return content_identity::nonnegative_int64_value(ns); }
/// 2026-09-06T12:00:00Z.
constexpr std::int64_t kNoon = 1788696000LL * 1000000000LL;

/// The text of the first column of the first row of `sql` ("null" for NULL).
std::string SqlText(const std::filesystem::path &path, const std::string &sql) {
  sqlite3 *database = nullptr;
  if (sqlite3_open_v2(path.c_str(), &database, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    sqlite3_close(database);
    throw std::runtime_error("open failed");
  }
  sqlite3_stmt *statement = nullptr;
  sqlite3_prepare_v2(database, sql.c_str(), -1, &statement, nullptr);
  std::string result = "absent";
  if (sqlite3_step(statement) == SQLITE_ROW) {
    result = sqlite3_column_type(statement, 0) == SQLITE_NULL
        ? "null" : reinterpret_cast<const char *>(sqlite3_column_text(statement, 0));
  }
  sqlite3_finalize(statement);
  sqlite3_close(database);
  return result;
}

TEST(EventHistorian, WritersStoreUtcTimesAsIntegers) {
  TemporaryDirectory directory;
  const auto at = kNoon + 123456789LL;
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    ASSERT_EQ(store.Append(MakeHistorianEvent("manyforge.test", "timed", "INFO", 1, at,
                                              JsonObject({{"at_utc_ns", UtcValue(at)}}))),
              IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(MakeHistorianEvent("manyforge.test", "untimed", "INFO", 2, std::nullopt,
                                              JsonObject({{"at_utc_ns", CanonicalValue(nullptr)}}))),
              IEventHistoryStore::AppendStatus::kStored);
  }
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  EXPECT_EQ(SqlText(path, "SELECT typeof(occurred_at_utc_ns) FROM historian_events WHERE sequence=1"), "integer");
  EXPECT_EQ(SqlText(path, "SELECT occurred_at_utc_ns FROM historian_events WHERE sequence=1"), std::to_string(at));
  EXPECT_EQ(SqlText(path, "SELECT typeof(occurred_at_utc_ns) FROM historian_events WHERE sequence=2"), "null");
  EXPECT_EQ(SqlText(path, "SELECT count(*) FROM pragma_table_info('historian_events') WHERE name='occurred_at_wall'"),
            "0");
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto timed = store.Read(1U);
  ASSERT_TRUE(timed);
  EXPECT_EQ(timed->event.occurred_at_utc_ns, at);
  EXPECT_EQ(content_identity::parse_nonnegative_int64(*timed->event.payload.find_object_member("at_utc_ns")), at);
  EXPECT_FALSE(store.Read(2U)->event.occurred_at_utc_ns);
  HistorianQuery query;
  query.start_utc_ns = at;
  query.end_utc_ns = at;
  const auto page = store.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().sequence, 1U);
}

// ---------------------------------------------------------------------------
// History slice 5 (OD-550 (6), (7), OD-591 Q-14): the hash chain and the
// retention-class selection of the export.

std::string ChainOf(const std::string &previous, const std::uint64_t sequence, const HistorianStoredEvent &stored) {
  return content_identity::sha256_digest("manyforge.history_chain.v1\n" + previous + "\n" + std::to_string(sequence) +
                                         "\n" + stored.application_start_id + "\n" +
                                         content_identity::sha256_digest(HistorianPersistenceJson(stored.event)));
}

TEST(EventHistorian, EveryRowLinksToTheRowCommittedBeforeIt) {
  TemporaryDirectory directory;
  const std::string start_digest = "sha256:" + std::string(64U, '0');
  SqliteEventHistoryStore store(directory.path(), kStart);
  std::vector<HistorianEvent> batch{ClassEvent(1, "apply_finished"), ClassEvent(2, "operation_progressed"),
                                    ClassEvent(3, "stop_requested")};
  ASSERT_EQ(store.AppendBatch(batch).statuses.size(), 3U);
  // The synchronous path continues the same chain.
  ASSERT_EQ(store.Append(ClassEvent(4, "operation_progressed")), IEventHistoryStore::AppendStatus::kStored);
  auto page = store.QueryExport(HistorianQuery{});
  ASSERT_EQ(page.events.size(), 4U);
  std::string previous = start_digest;
  for (std::size_t index = 0; index < 4U; ++index) {
    const auto &stored = page.events[3U - index];
    EXPECT_EQ(stored.chain_previous, previous);
    EXPECT_EQ(stored.chain_digest, ChainOf(previous, stored.sequence, stored));
    previous = stored.chain_digest;
  }
}

TEST(EventHistorian, ADuplicateAddsNoLinkAndTheChainContinuesAfterReopen) {
  TemporaryDirectory directory;
  std::string newest;
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    ASSERT_EQ(store.Append(ClassEvent(1, "operation_progressed")), IEventHistoryStore::AppendStatus::kStored);
    const auto second = ClassEvent(2, "operation_progressed");
    ASSERT_EQ(store.Append(second), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_EQ(store.Append(second), IEventHistoryStore::AppendStatus::kDuplicate);
    const auto page = store.QueryExport(HistorianQuery{});
    ASSERT_EQ(page.events.size(), 2U);
    EXPECT_EQ(page.events[0].chain_previous, page.events[1].chain_digest);
    newest = page.events[0].chain_digest;
  }
  SqliteEventHistoryStore reopened(directory.path(), kStart);
  ASSERT_EQ(reopened.Append(ClassEvent(3, "operation_progressed")), IEventHistoryStore::AppendStatus::kStored);
  const auto page = reopened.QueryExport(HistorianQuery{});
  ASSERT_EQ(page.events.size(), 3U);
  EXPECT_EQ(page.events[0].sequence, 3U);
  EXPECT_EQ(page.events[0].chain_previous, newest);
}

TEST(EventHistorian, AFailedEventOfABatchLeavesNoLinkForTheNext) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto original = ClassEvent(1, "operation_progressed");
  ASSERT_EQ(store.Append(original), IEventHistoryStore::AppendStatus::kStored);
  const auto first = store.QueryExport(HistorianQuery{}).events.front().chain_digest;
  // An identity conflict (same event id, other content) fails alone.
  auto conflicting = original;
  conflicting.payload = CanonicalValue(CanonicalValue::Object{{"index", CanonicalValue("other")}});
  conflicting.payload_json = content_identity::canonical_json(conflicting.payload);
  const auto result = store.AppendBatch(std::vector<HistorianEvent>{conflicting, ClassEvent(2, "operation_progressed")});
  ASSERT_TRUE(result.failure);
  ASSERT_EQ(store.Append(ClassEvent(2, "operation_progressed")), IEventHistoryStore::AppendStatus::kStored);
  const auto page = store.QueryExport(HistorianQuery{});
  ASSERT_EQ(page.events.size(), 2U);
  EXPECT_EQ(page.events[0].sequence, 2U);
  EXPECT_EQ(page.events[0].chain_previous, first);
}

TEST(EventHistorian, BatchFailurePreservesIndexesAndClockEvidenceOfCommittedRows) {
  TemporaryDirectory directory;
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  const auto make = [](const char *kind, std::int64_t monotonic, std::int64_t utc,
                       CanonicalValue::Object payload) {
    payload.emplace_back("clock_owner", CanonicalValue("owner.batch"));
    return MakeHistorianEvent("manyforge.test", kind, "INFO", monotonic, utc,
                              JsonObject(std::move(payload)));
  };
  const auto inputs = JsonObject({{"rule_id", CanonicalValue("not_indexed_input")}});
  const std::vector<HistorianEvent> batch{
      make("clock_test", 20, kNoon,
           {{"operation_id", CanonicalValue(123.0)},
            {"details", JsonObject({{"reason", CanonicalValue("searchable_reason")}})},
            {"attempt", JsonObject({{"resolved_inputs", inputs}})}}),
      // The event payload fits, but its typed reason exceeds the summary
      // limit. On the old write path this fails after indexing the event,
      // including marking its successor as a wall-clock regression.
      make("engine_request_refused", 10, kNoon + 20,
           {{"operation_id", CanonicalValue(456.0)},
            {"error", JsonObject({{"code", CanonicalValue("batch_failure_needle")},
                                  {"reason", CanonicalValue(std::string(66U * 1024U, 'x'))}})}}),
      make("clock_test", 30, kNoon - 10, {{"operation_id", CanonicalValue(789.0)}}),
  };
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    const auto result = store.AppendBatch(batch);
    ASSERT_TRUE(result.failure);
    EXPECT_EQ(result.statuses, (std::vector{IEventHistoryStore::AppendStatus::kStored}));
    ExpectHistorianError([&] { std::rethrow_exception(result.failure); }, "historian_value_invalid");
    EXPECT_EQ(store.LastCommittedSequence(), 1U);
    ASSERT_TRUE(store.Read(1U));
    EXPECT_FALSE(store.Read(1U)->wall_clock_regressed);
    EXPECT_FALSE(store.Read(2U));
    // The writer resumes at the unattempted suffix of the batch.
    ASSERT_EQ(store.Append(batch.back()), IEventHistoryStore::AppendStatus::kStored);
  }
  SqliteEventHistoryStore reopened(directory.path(), kStart);
  const auto page = reopened.QueryExport(HistorianQuery{});
  ASSERT_EQ(page.events.size(), 2U);
  EXPECT_EQ(page.events[0].sequence, 2U);
  EXPECT_EQ(page.events[0].chain_previous, page.events[1].chain_digest);
  EXPECT_TRUE(page.events[0].wall_clock_regressed);
  EXPECT_FALSE(page.events[1].wall_clock_regressed);
  EXPECT_EQ(SqlText(path, "SELECT group_concat(sequence||':'||kind||'='||value,',') FROM "
                         "(SELECT sequence,kind,value FROM historian_event_keys ORDER BY sequence,kind,value)"),
            "1:operation_id=123,1:reason=searchable_reason,2:operation_id=789");
  HistorianQuery search;
  search.search = "SEARCHABLE_REASON";
  const auto matched = reopened.Query(search);
  ASSERT_EQ(matched.events.size(), 1U);
  EXPECT_EQ(matched.events.front().sequence, 1U);
  for (const auto *absent : {"not_indexed_input", "batch_failure_needle"}) {
    search.search = absent;
    EXPECT_TRUE(reopened.Query(search).events.empty()) << absent;
  }
}

TEST(EventHistorian, PruningLeavesRowsSelfConsistentAndTheirLinksToThePrunedRowIntact) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {},
      TestClassBudget(0, 3 * RecordBytes(ClassEvent(6, "operation_progressed"))));
  for (std::uint64_t index = 1; index <= 6; ++index)
    ASSERT_EQ(store.Append(ClassEvent(index, index == 2 ? "apply_finished" : "operation_progressed")),
              IEventHistoryStore::AppendStatus::kStored);
  const auto page = store.QueryExport(HistorianQuery{});
  ASSERT_GE(page.events.size(), 2U);
  for (const auto &stored : page.events) EXPECT_EQ(stored.chain_digest, ChainOf(stored.chain_previous, stored.sequence, stored));
  // The change log row at 2 stays; its neighbour 1 was pruned, and row 2 still names row 1's digest.
  EXPECT_FALSE(store.Read(1U));
  const auto row_two = store.QueryExport([] { HistorianQuery query; query.retention_class = "change_log"; return query; }());
  ASSERT_EQ(row_two.events.size(), 1U);
  EXPECT_EQ(row_two.events[0].sequence, 2U);
  EXPECT_NE(row_two.events[0].chain_previous, std::string(71U, '0'));
}

TEST(EventHistorian, TheExportSelectsOneRetentionClass) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  std::uint64_t index = 0;
  for (const auto *type : {"operation_progressed", "apply_finished", "stop_requested", "signal_recording_saved",
                           "history_exported", "program_node_counts"})
    ASSERT_EQ(store.Append(ClassEvent(++index, type)), IEventHistoryStore::AppendStatus::kStored);
  const auto sequences = [&](const std::string &name) {
    HistorianQuery query;
    query.retention_class = name;
    std::vector<std::uint64_t> found;
    for (const auto &stored : store.QueryExport(query).events) found.push_back(stored.sequence);
    return found;
  };
  EXPECT_EQ(sequences("change_log"), (std::vector<std::uint64_t>{5U, 2U}));
  EXPECT_EQ(sequences("signal_recordings"), (std::vector<std::uint64_t>{4U}));
  EXPECT_EQ(sequences("events"), (std::vector<std::uint64_t>{6U, 3U, 1U}));
  HistorianQuery invalid;
  invalid.retention_class = "other";
  ExpectHistorianError([&] { (void)store.QueryExport(invalid); }, "historian_query_invalid");
}



// ---------------------------------------------------------------------------
// M1 integration: the store tests of the slice reviews (budgets, capture
// pages, change log content, signal recordings, the newest keyed record).

TEST(EventHistorian, ACapturePageEndsAtTheCapturesOldestRow) {
  ScanBoundStore fixture;
  auto &store = fixture.store();
  ASSERT_EQ(store.Append(ErrorEvent(ScanBoundStore::kRows + 1U)), IEventHistoryStore::AppendStatus::kStored);
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  const auto first = static_cast<std::uint64_t>(Field(captures.front(), "first_sequence").as_number());
  // Older rows remain beyond the page's scan window.
  ASSERT_GT(first, ScanBoundStore::kRows + 1U - kMaximumScannedRowsPerPage);
  HistorianQuery query;
  query.capture_id = 1U;
  query.limit = 5000U;
  const auto page = store.Query(query);
  ASSERT_FALSE(page.events.empty());
  EXPECT_EQ(page.events.back().sequence, first);
  EXPECT_FALSE(page.truncated);
  EXPECT_FALSE(page.next_before_sequence.has_value());
}

TEST(EventHistorian, ExactlyTheScanBoundBelowTheCursorIsNotTruncated) {
  ScanBoundStore fixture;
  HistorianQuery query;
  query.event_types = {"needle_event"};
  query.before_sequence = kMaximumScannedRowsPerPage + 1U;
  const auto page = fixture.store().Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().sequence, 1U);
  EXPECT_FALSE(page.truncated);
  EXPECT_FALSE(page.next_before_sequence.has_value());
}

TEST(EventHistorian, AfterARolledBackChangeRecordTheNextCommitIsNormal) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto original = ClassEvent(1, "apply_finished");
  ASSERT_EQ(store.Append(original), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_TRUE(store.LastCommitDurable());
  // The same event id with other content fails and rolls back alone.
  auto conflicting = original;
  conflicting.payload = CanonicalValue(CanonicalValue::Object{{"index", CanonicalValue("other")}});
  conflicting.payload_json = content_identity::canonical_json(conflicting.payload);
  const auto failed = store.AppendBatch(std::vector<HistorianEvent>{conflicting});
  ASSERT_TRUE(failed.failure);
  EXPECT_TRUE(failed.statuses.empty());
  const auto next = store.AppendBatch(std::vector<HistorianEvent>{ClassEvent(2, "operation_progressed")});
  ASSERT_FALSE(next.failure);
  ASSERT_EQ(next.statuses.size(), 1U);
  EXPECT_FALSE(store.LastCommitDurable());
}

TEST(EventHistorian, TheStoreRefusesBudgetsTheFileCeilingCannotHold) {
  TemporaryDirectory directory;
  const auto refused = [&](const HistorianClassBudgets &budgets, const HistorianCaptureLimits &limits) {
    ExpectHistorianError([&] { SqliteEventHistoryStore store(directory.path(), kStart, limits, {}, {}, budgets); },
                         "historian_configuration_invalid");
  };
  // (Budgets + capture budget) x on-disk bytes per record byte <= the ceiling.
  auto budgets = HistorianClassBudgets{};
  budgets.record_bytes[0] += 1024;
  refused(budgets, {});
  budgets = HistorianClassBudgets{};
  budgets.record_bytes[3] = 0;
  refused(budgets, {});
  budgets = HistorianClassBudgets{};
  budgets.record_bytes[4] = std::numeric_limits<std::int64_t>::max();
  refused(budgets, {});
  HistorianCaptureLimits limits;
  limits.protected_bytes += 1024;
  refused(HistorianClassBudgets{}, limits);
  // The defaults fill the ceiling (but for the rounding of the shares).
  SqliteEventHistoryStore store(directory.path(), kStart, {}, {}, {}, HistorianClassBudgets{});
}

HistorianEvent SignalRecordingRow(const std::uint64_t index, const std::string &recording, const bool header,
                                  const std::size_t data_bytes) {
  CanonicalValue::Object payload{{"signal_recording_id", CanonicalValue(recording)},
                                 {"index", CanonicalValue(static_cast<double>(index))}};
  if (data_bytes != 0U) payload.emplace_back("data", CanonicalValue(std::string(data_bytes, 's')));
  return MakeHistorianEvent("manyforge.execution_host", header ? "signal_recording_saved" : "signal_recording_segment",
                            header ? "WARN" : "INFO", static_cast<std::int64_t>(100U + index),
                            Utc("2026-12-16T00:00:00Z"), CanonicalValue(std::move(payload)));
}

TEST(EventHistorian, FillingEveryClassPastItsBudgetKeepsTheFileWithinTheBudgetedSize) {
  TemporaryDirectory directory;
  constexpr std::int64_t kKiB = 1024;
  const HistorianClassBudgets budgets{{256 * kKiB, 256 * kKiB, 256 * kKiB, 512 * kKiB, 512 * kKiB}};
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  {
    SqliteEventHistoryStore store(directory.path(), kStart,
                                  TriggerOnlyCaptureLimits(), {}, {}, budgets);
    std::uint64_t index = 0;
    const std::array<std::size_t, 3> sizes{0U, 1000U, 4000U};
    // Three times each event class's budget, in rows of mixed sizes.
    for (std::size_t row = 0; row < 600U; ++row) {
      const auto data = sizes.at(row % sizes.size());
      for (const auto *type : {"operation_progressed", "stop_requested", "program_node_counts", "system_time_changed"})
        ASSERT_EQ(store.Append(ClassEvent(++index, type, "INFO", data)), IEventHistoryStore::AppendStatus::kStored);
    }
    for (int recording = 0; recording < 26; ++recording) {
      const auto id = "fill-" + std::to_string(recording);
      ASSERT_EQ(store.Append(SignalRecordingRow(++index, id, true, 0U)), IEventHistoryStore::AppendStatus::kStored);
      for (int segment = 0; segment < 3; ++segment)
        ASSERT_EQ(store.Append(SignalRecordingRow(++index, id, false, 20000U)), IEventHistoryStore::AppendStatus::kStored);
    }
    HistorianQuery none;
    none.components = {"absent"};
    const auto retention = store.Query(none).retention;
    for (std::size_t part = 0; part < 5U; ++part) {
      EXPECT_GT(PartCount(retention, part, "pruned_count"), 0U) << part;
      EXPECT_LE(static_cast<std::int64_t>(PartCount(retention, part, "retained_bytes")), budgets.record_bytes.at(part))
          << part;
    }
  }
  // The file (its log included) holds at most the budgets at the on-disk
  // bytes per record byte the ceiling is sized by, plus the empty schema.
  const auto pages = std::stoll(SqlText(path, "PRAGMA page_count"));
  const auto page_size = std::stoll(SqlText(path, "PRAGMA page_size"));
  std::int64_t total = 0;
  for (const auto budget : budgets.record_bytes) total += budget;
  EXPECT_LE(pages * page_size, total * kHistorianDiskBytesPerRecordByte + 256 * kKiB);
}

// Applied content (G slice 2): the change record naming a document, the
// document's header and its segments.
const std::string kDocumentDigest = "sha256:" + std::string(64U, 'd');

HistorianEvent ManagerChange(const std::uint64_t index, const std::string &type, CanonicalValue::Object payload) {
  payload.emplace_back("index", CanonicalValue(static_cast<double>(index)));
  return MakeHistorianEvent("manyforge.manager", type, "INFO", static_cast<std::int64_t>(100U + index),
                            Utc("2026-12-16T00:00:00Z"), CanonicalValue(std::move(payload)));
}
HistorianEvent NamingApply(const std::uint64_t index) {
  return ManagerChange(index, "apply_finished",
                       {{"after", JsonObject({{"content", CanonicalValue(CanonicalValue::Array{
                                                              JsonObject({{"content_digest", CanonicalValue(kDocumentDigest)}})})}})}});
}
HistorianEvent DocumentHeader(const std::uint64_t index) {
  return ManagerChange(index, "applied_content",
                       {{"content_digest", CanonicalValue(kDocumentDigest)}, {"segment_count", CanonicalValue(3.0)}});
}
HistorianEvent DocumentSegment(const std::uint64_t index, const std::uint64_t segment, const std::size_t data_bytes = 100U) {
  return ManagerChange(index, "applied_content_segment",
                       {{"content_digest", CanonicalValue(kDocumentDigest)},
                        {"segment_index", CanonicalValue(static_cast<double>(segment))},
                        {"data", CanonicalValue(std::string(data_bytes, 'b'))}});
}
std::string RowsOf(const std::filesystem::path &directory, const std::string &event_type) {
  return SqlText(SqliteEventHistoryStore::DatabasePath(directory),
                 "SELECT count(*) FROM historian_events WHERE event_type='" + event_type + "'");
}

TEST(EventHistorian, AChangeLogOverItsBudgetWithOnlyProtectedChangeRecordsStaysOverIt) {
  TemporaryDirectory directory;
  auto limits = TriggerOnlyCaptureLimits();
  limits.tail_rows = 1U;
  auto budgets = SmallClassBudgets();
  budgets.record_bytes[3] = 4096;
  SqliteEventHistoryStore store(directory.path(), kStart, limits, {}, {}, budgets);
  ASSERT_EQ(store.Append(ErrorEvent(1)), IEventHistoryStore::AppendStatus::kStored);  // Opens a capture.
  ASSERT_EQ(store.Append(NamingApply(2)), IEventHistoryStore::AppendStatus::kStored); // Its one tail row.
  ASSERT_EQ(store.Append(DocumentHeader(3)), IEventHistoryStore::AppendStatus::kStored);
  // The document is named by a protected record: nothing of the class is
  // prunable, so it stays over its budget for this insert (no refusal).
  ASSERT_EQ(store.Append(DocumentSegment(4, 0, 8000U)), IEventHistoryStore::AppendStatus::kStored);
  const auto retention = store.Query(HistorianQuery{}).retention;
  EXPECT_GT(PartCount(retention, 3, "retained_bytes"), 4096U);
  EXPECT_EQ(PartCount(retention, 3, "pruned_count"), 0U);
  for (std::uint64_t sequence = 2; sequence <= 4; ++sequence) EXPECT_TRUE(store.Read(sequence)) << sequence;
}

TEST(EventHistorian, AReApplyStoresTheSegmentsABurstLostAndKeepsOneCopyOfTheRest) {
  TemporaryDirectory directory;
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
    ASSERT_EQ(store.Append(NamingApply(1)), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(DocumentHeader(2)), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(DocumentSegment(3, 0)), IEventHistoryStore::AppendStatus::kStored);
    // Segment 1 was lost to a full writer queue.
    ASSERT_EQ(store.Append(DocumentSegment(4, 2)), IEventHistoryStore::AppendStatus::kStored);
    // The next Apply of the same document writes all of it again.
    ASSERT_EQ(store.Append(NamingApply(5)), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_EQ(store.Append(DocumentHeader(6)), IEventHistoryStore::AppendStatus::kDuplicate);
    EXPECT_EQ(store.Append(DocumentSegment(7, 0)), IEventHistoryStore::AppendStatus::kDuplicate);
    EXPECT_EQ(store.Append(DocumentSegment(8, 1)), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_EQ(store.Append(DocumentSegment(9, 2)), IEventHistoryStore::AppendStatus::kDuplicate);
  }
  EXPECT_EQ(RowsOf(directory.path(), "applied_content"), "1");
  EXPECT_EQ(RowsOf(directory.path(), "applied_content_segment"), "3");
  EXPECT_EQ(SqlText(SqliteEventHistoryStore::DatabasePath(directory.path()),
                    "SELECT group_concat(value,',') FROM (SELECT value FROM historian_event_keys "
                    "WHERE kind='content_segment' ORDER BY value)"),
            kDocumentDigest + "/0," + kDocumentDigest + "/1," + kDocumentDigest + "/2");
  // The derived segment keys pass the open's index validation.
  SqliteEventHistoryStore reopened(directory.path(), kStart);
  EXPECT_EQ(reopened.Append(DocumentSegment(10, 1)), IEventHistoryStore::AppendStatus::kDuplicate);
}

TEST(EventHistorian, AReApplyAfterTheHeaderWasPrunedWithItsSegmentsKeptLeavesOneCopy) {
  TemporaryDirectory directory;
  auto limits = TriggerOnlyCaptureLimits();
  limits.tail_rows = 2U;
  auto budgets = SmallClassBudgets();
  budgets.record_bytes[3] = 8192;
  {
    SqliteEventHistoryStore store(directory.path(), kStart, limits, {}, {}, budgets);
    ASSERT_EQ(store.Append(NamingApply(1)), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(DocumentHeader(2)), IEventHistoryStore::AppendStatus::kStored);
    // A failure's capture protects the two segments written after it.
    ASSERT_EQ(store.Append(ErrorEvent(3)), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(DocumentSegment(4, 0)), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(DocumentSegment(5, 1)), IEventHistoryStore::AppendStatus::kStored);
    // A large change record prunes the oldest Apply, then the header only it
    // named; the protected segments stay.
    ASSERT_EQ(store.Append(ManagerChange(6, "system_time_changed", {{"data", CanonicalValue(std::string(7600U, 't'))}})),
              IEventHistoryStore::AppendStatus::kStored);
    EXPECT_FALSE(store.Read(1U));
    EXPECT_FALSE(store.Read(2U));
    EXPECT_TRUE(store.Read(4U));
    EXPECT_TRUE(store.Read(5U));
    // The re-Apply stores the header again and no second segment.
    ASSERT_EQ(store.Append(NamingApply(7)), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_EQ(store.Append(DocumentHeader(8)), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_EQ(store.Append(DocumentSegment(9, 0)), IEventHistoryStore::AppendStatus::kDuplicate);
    EXPECT_EQ(store.Append(DocumentSegment(10, 1)), IEventHistoryStore::AppendStatus::kDuplicate);
  }
  EXPECT_EQ(RowsOf(directory.path(), "applied_content"), "1");
  EXPECT_EQ(RowsOf(directory.path(), "applied_content_segment"), "2");
}

TEST(EventHistorian, PrecedingPruningAndSequenceGapsAreIndependentCaptureEvidence) {
  for (const bool preceding_pruned : {false, true}) {
    SCOPED_TRACE(preceding_pruned);
    TemporaryDirectory directory;
    auto limits = SmallCaptureLimits();
    const auto context = RoutineEvent(2);
    auto budgets = TestClassBudget(0, RecordBytes(context));
    budgets.record_bytes[4] = 128 * 1024;
    FakeWriterClock clock;
    SqliteEventHistoryStore store(directory.path(), kStart, limits, clock.Clock(), {}, budgets);
    if (preceding_pruned) {
      ASSERT_EQ(store.Append(RoutineEvent(1)), IEventHistoryStore::AppendStatus::kStored);
    }
    ASSERT_EQ(store.Append(context), IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(ErrorEvent(3)), IEventHistoryStore::AppendStatus::kStored);
    auto captures = CaptureList(store);
    ASSERT_EQ(captures.size(), 1U);
    EXPECT_EQ(Field(captures.front(), "missing_sequences").as_number(), 0.0);
    CanonicalValue::Array expected;
    if (preceding_pruned) expected.emplace_back("context_pruned_before_capture");
    EXPECT_EQ(Field(captures.front(), "uncertainty").as_array(), expected);

    // Two class-4 segments exceed their byte budget. The tail row exposes a
    // gap from the pruned segment inside the capture's sequence range.
    ASSERT_EQ(store.Append(SignalRecordingRow(4, "first", false, 100000U)),
              IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(SignalRecordingRow(5, "second", false, 100000U)),
              IEventHistoryStore::AppendStatus::kStored);
    ASSERT_EQ(store.Append(RoutineEvent(6)), IEventHistoryStore::AppendStatus::kStored);
    captures = CaptureList(store);
    ASSERT_EQ(captures.size(), 1U);
    EXPECT_EQ(Field(captures.front(), "missing_sequences").as_number(), 1.0);
    EXPECT_EQ(Field(captures.front(), "coverage").as_string(), "uncertain");
    expected.emplace_back("context_sequence_gap");
    EXPECT_EQ(Field(captures.front(), "uncertainty").as_array(), expected);
  }
}

TEST(EventHistorian, UnknownPriorPruningDoesNotProvePrecedingContextWasPruned) {
  TemporaryDirectory directory;
  {
    SqliteEventHistoryStore store(directory.path(), kStart);
  }
  const auto path = SqliteEventHistoryStore::DatabasePath(directory.path());
  EXPECT_EQ(SqlText(path, "SELECT count(*) FROM pragma_table_info('historian_metadata')"), "4");
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &database), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(database, "UPDATE historian_metadata SET prior_pruning_known=0",
                         nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(database), SQLITE_OK);

  SqliteEventHistoryStore store(directory.path(), kStart);
  ASSERT_EQ(store.Append(ErrorEvent(1)), IEventHistoryStore::AppendStatus::kStored);
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  EXPECT_EQ(Field(captures.front(), "preceding_limit").as_string(), "history_start");
  EXPECT_TRUE(Field(captures.front(), "uncertainty").as_array().empty());
  EXPECT_EQ(Field(store.Query(HistorianQuery{}).retention, "prior_pruning_known"),
            CanonicalValue(false));
}

TEST(EventHistorian, AClassFourPruneBeforeOpeningIsNotPrecedingContextPruning) {
  TemporaryDirectory directory;
  auto budgets = TestClassBudget(4, 128 * 1024);
  SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
  ASSERT_EQ(store.Append(SignalRecordingRow(1, "first", false, 100000U)),
            IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(SignalRecordingRow(2, "second", false, 100000U)),
            IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(ErrorEvent(3)), IEventHistoryStore::AppendStatus::kStored);
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  EXPECT_EQ(Field(captures.front(), "preceding_limit").as_string(), "history_start");
  EXPECT_TRUE(Field(captures.front(), "uncertainty").as_array().empty());
  EXPECT_EQ(PartCount(store.Query(HistorianQuery{}).retention, 4, "pruned_count"), 1U);
}

TEST(EventHistorian, ARecordingInsideAnOpenErrorCaptureStaysOutOfItAndIsPrunedWhole) {
  TemporaryDirectory directory;
  HistorianCaptureLimits limits;
  limits.preceding_rows = 2U;
  limits.preceding_bytes = 64LL * 1024LL;
  limits.capture_bytes = 512LL * 1024LL;
  limits.tail_rows = 100U;
  limits.tail_duration = std::chrono::hours(1);
  limits.live_captures = 4U;
  limits.protected_bytes = 2LL * 1024LL * 1024LL;
  auto budgets = SmallClassBudgets();
  budgets.record_bytes[4] = 1024LL * 1024LL;
  FakeWriterClock clock;
  SqliteEventHistoryStore store(directory.path(), kStart, limits, clock.Clock(), {}, budgets);
  ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(Event(2)), IEventHistoryStore::AppendStatus::kStored);
  ASSERT_EQ(store.Append(ErrorEvent(3)), IEventHistoryStore::AppendStatus::kStored);  // Opens capture 1.
  // Two recordings, each a header and 8 segments of 100 KB: each more than
  // the capture's byte limit, together more than the class's budget.
  std::uint64_t index = 10;
  for (const auto *recording : {"r-1", "r-2"}) {
    ASSERT_EQ(store.Append(SignalRecordingRow(index++, recording, true, 0U)), IEventHistoryStore::AppendStatus::kStored);
    for (int segment = 0; segment < 8; ++segment)
      ASSERT_EQ(store.Append(SignalRecordingRow(index++, recording, false, 100000U)),
                IEventHistoryStore::AppendStatus::kStored);
  }
  ASSERT_EQ(store.Append(Event(40)), IEventHistoryStore::AppendStatus::kStored);  // Joins the capture's tail.
  // The capture is still open, untruncated, with only its event rows.
  const auto captures = CaptureList(store);
  ASSERT_EQ(captures.size(), 1U);
  EXPECT_EQ(Field(captures.front(), "state").as_string(), "open");
  EXPECT_EQ(Field(captures.front(), "tail_rows").as_number(), 1.0);
  EXPECT_EQ(Field(captures.front(), "missing_sequences").as_number(), 9.0);
  EXPECT_EQ(Field(captures.front(), "uncertainty").as_array(),
            (CanonicalValue::Array{CanonicalValue("context_sequence_gap")}));
  const auto retention = store.Query(HistorianQuery{}).retention;
  EXPECT_EQ(Field(Field(retention, "captures"), "protected_count").as_string(), "4");
  EXPECT_EQ(Field(Field(retention, "captures"), "retired_count").as_string(), "0");
  // The older recording went whole; the newer one is whole.
  HistorianQuery first;
  first.correlations = {{"signal_recording_id", "r-1"}};
  EXPECT_TRUE(store.Query(first).events.empty());
  HistorianQuery second;
  second.correlations = {{"signal_recording_id", "r-2"}};
  EXPECT_EQ(store.Query(second).events.size(), 9U);
  EXPECT_EQ(PartCount(retention, 4, "retained_count"), 9U);
  EXPECT_EQ(PartCount(retention, 4, "pruned_count"), 9U);
  EXPECT_LE(static_cast<std::int64_t>(PartCount(retention, 4, "retained_bytes")), budgets.record_bytes[4]);
  for (std::uint64_t sequence = 1; sequence <= 3; ++sequence) EXPECT_TRUE(store.Read(sequence)) << sequence;
}

TEST(EventHistorian, SignalRecordingsArePrunedWholeByTheirByteBudget) {
  TemporaryDirectory directory;
  auto budgets = SmallClassBudgets();
  budgets.record_bytes[4] = 512LL * 1024LL;
  SqliteEventHistoryStore store(directory.path(), kStart, TriggerOnlyCaptureLimits(), {}, {}, budgets);
  ASSERT_EQ(store.Append(Event(1)), IEventHistoryStore::AppendStatus::kStored);
  std::uint64_t index = 10;
  for (const auto *recording : {"b-1", "b-2", "b-3"}) {
    ASSERT_EQ(store.Append(SignalRecordingRow(index++, recording, true, 0U)), IEventHistoryStore::AppendStatus::kStored);
    for (int segment = 0; segment < 2; ++segment)
      ASSERT_EQ(store.Append(SignalRecordingRow(index++, recording, false, 100000U)),
                IEventHistoryStore::AppendStatus::kStored);
  }
  const auto rows = [&](const std::string &recording) {
    HistorianQuery query;
    query.correlations = {{"signal_recording_id", recording}};
    return store.Query(query).events.size();
  };
  EXPECT_EQ(rows("b-1"), 0U);
  EXPECT_EQ(rows("b-2"), 3U);
  EXPECT_EQ(rows("b-3"), 3U);
  const auto retention = store.Query(HistorianQuery{}).retention;
  EXPECT_EQ(PartCount(retention, 4, "pruned_count"), 3U);
  EXPECT_LE(static_cast<std::int64_t>(PartCount(retention, 4, "retained_bytes")), budgets.record_bytes[4]);
  EXPECT_EQ(PartCount(retention, 0, "pruned_count") + PartCount(retention, 1, "pruned_count"), 0U);
  EXPECT_TRUE(store.Read(1U));
}

TEST(EventHistorian, TheNewestKeyedRecordIsFoundByOneKeySeek) {
  TemporaryDirectory directory;
  SqliteEventHistoryStore store(directory.path(), kStart);
  const auto keyed = [](const std::uint64_t index, const std::string &type, const std::string &incident) {
    return MakeHistorianEvent("manyforge.alarm", type, "INFO", static_cast<std::int64_t>(100U + index),
                              Utc("2026-12-16T00:00:00Z"),
                              JsonObject({{"incident_id", CanonicalValue(incident)},
                                          {"index", CanonicalValue(static_cast<double>(index))}}));
  };
  std::uint64_t index = 0;
  for (const auto &[type, incident] : std::vector<std::pair<std::string, std::string>>{
           {"operator_alarm_acknowledged", "i-1"}, {"operator_alarm_activated", "i-1"},
           {"operator_alarm_acknowledged", "i-1"}, {"operator_alarm_activated", "i-1"},
           {"operator_alarm_acknowledged", "i-2"}})
    ASSERT_EQ(store.Append(keyed(++index, type, incident)), IEventHistoryStore::AppendStatus::kStored);
  const auto newest = store.ReadNewestKeyed("incident_id", "i-1", "operator_alarm_acknowledged");
  ASSERT_TRUE(newest);
  EXPECT_EQ(newest->sequence, 3U);
  EXPECT_EQ(newest->application_start_id, kStart);
  EXPECT_EQ(store.OpenReader()->ReadNewestKeyed("incident_id", "i-1", "operator_alarm_acknowledged")->sequence, 3U);
  EXPECT_FALSE(store.ReadNewestKeyed("incident_id", "i-3", "operator_alarm_acknowledged"));
  EXPECT_FALSE(store.ReadNewestKeyed("incident_id", "i-1", "operator_alarm_returned"));
  for (const auto *kind : {"program_run_id", "channel", "payload_json", "content_segment"})
    ExpectHistorianError([&] { (void)store.ReadNewestKeyed(kind, "i-1", "operator_alarm_acknowledged"); },
                         "historian_query_invalid");
  ExpectHistorianError([&] { (void)store.ReadNewestKeyed("incident_id", "", "operator_alarm_acknowledged"); },
                       "historian_query_invalid");
}

} // namespace
} // namespace manyforge::headless
