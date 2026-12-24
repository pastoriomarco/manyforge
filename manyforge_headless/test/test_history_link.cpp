// History in the Manager and Headless's link to it (S1.10b, OD-416 D4),
// over a real socket: the Manager's server over a real store, Headless's
// RemoteEventHistoryStore as its client.

#include "manyforge_headless/history_link.hpp"

#include <manyforge_private_stream/history_record.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <gtest/gtest.h>

#include <poll.h>

#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace manyforge::headless {
namespace {

using namespace std::chrono_literals;
using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;

constexpr const char *kStart = "3f9a0000000000a1";

class TemporaryRoot final {
 public:
  TemporaryRoot() {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "mf-history-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) throw std::runtime_error("mkdtemp");
    path_ = pattern;
    ::chmod(path_.c_str(), 0700);
    std::filesystem::create_directory(path_ / "history");
  }
  ~TemporaryRoot() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

int Listen(const std::filesystem::path &root) {
  const auto path = (root / std::string(kManagerHistorySocketName)).string();
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0 ||
      ::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 ||
      ::listen(fd, 64) != 0)
    throw std::runtime_error("cannot listen");
  return fd;
}

HistorianEvent Event(const std::string &type, const std::int64_t at) {
  return MakeHistorianEvent("manyforge.headless", type, "INFO", at,
                            1795687200000000000LL,
                            CanonicalValue(Object{{"note", CanonicalValue(type)}}));
}

struct Manager {
  explicit Manager(const std::filesystem::path &root,
                   std::size_t queue_capacity = kDefaultHistorianQueueCapacity,
                   std::chrono::milliseconds commit_gap = kDefaultHistorianCommitGap,
                   const bool start = true)
      : store(std::make_shared<SqliteEventHistoryStore>(root / "history", kStart)),
        historian(store, queue_capacity, commit_gap), listening(Listen(root)),
        server(listening, store, historian, kStart) {
    // As in the Manager, wake the writes connections on both a watermark
    // advance and space becoming available for a held record.
    const auto wake = [this] { server.WakeWriters(); };
    historian.SetProgressWake(wake);
    historian.SetOperationRoomWake(wake);
    if (start) server.Start();
  }
  ~Manager() {
    server.Close();
    historian.Shutdown();
    store->Close();
    ::close(listening);
  }
  std::shared_ptr<SqliteEventHistoryStore> store;
  AsyncEventHistorian historian;
  int listening;
  HistoryServer server;
};

TEST(HistoryWire, EventsQueriesAndPagesRoundTrip) {
  const auto event = Event("probe", 9'000'000'000'000'000'123LL);
  const auto back = HistoryEventFromWire(HistoryEventWire(event));
  EXPECT_EQ(back.event_id, event.event_id);
  EXPECT_EQ(back.occurred_at_ns, event.occurred_at_ns);
  EXPECT_EQ(back.occurred_at_utc_ns, event.occurred_at_utc_ns);
  EXPECT_EQ(back.payload, event.payload);
  HistorianQuery query;
  query.components = {"manyforge.headless"};
  query.start_utc_ns = 1'764'150'000'000'000'000LL;
  query.correlations = {{"program_run_id", "4"}};
  query.limit = 7U;
  query.after_sequence = 0U;
  const auto decoded = HistoryQueryFromWire(HistoryQueryWire(query));
  EXPECT_EQ(decoded.components, query.components);
  EXPECT_EQ(decoded.start_utc_ns, query.start_utc_ns);
  EXPECT_EQ(decoded.correlations, query.correlations);
  EXPECT_EQ(decoded.limit, 7U);
  EXPECT_EQ(decoded.after_sequence, query.after_sequence);
}

TEST(HistoryLink, EmptyCursorPageCarriesItsContinuationAndRetentionGap) {
  HistorianPage page{};
  page.truncated = true;
  page.oldest_kept_sequence = 5U;
  page.next_after_sequence = 10U;
  page.gap = HistorianPageGap::kHistoryCursorExpired;

  const auto decoded = HistoryPageFromWire(HistoryPageWire(page));
  EXPECT_TRUE(decoded.events.empty());
  EXPECT_TRUE(decoded.truncated);
  EXPECT_EQ(decoded.next_before_sequence, std::nullopt);
  EXPECT_EQ(decoded.oldest_kept_sequence, page.oldest_kept_sequence);
  EXPECT_EQ(decoded.next_after_sequence, page.next_after_sequence);
  EXPECT_EQ(decoded.gap, page.gap);
}

TEST(HistoryLink, HeadlessWritesAreStoredByTheManagerAndReadBack) {
  const TemporaryRoot root;
  Manager manager(root.path());
  RemoteEventHistoryStore remote(root.path());

  // The synchronous commit: stored, then a duplicate.
  const auto report = Event("previous_session_report", 1);
  EXPECT_EQ(remote.Append(report), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(remote.Append(report), IEventHistoryStore::AppendStatus::kDuplicate);

  // The kept writes connection: written behind by the Manager's historian.
  const std::vector<HistorianEvent> batch{Event("first", 2), Event("second", 3)};
  const auto result = remote.AppendBatch(batch);
  EXPECT_EQ(result.statuses.size(), 2U);
  EXPECT_FALSE(result.failure);
  for (int attempt = 0; attempt < 200; ++attempt) {
    HistorianQuery query;
    query.event_types = {"first", "second"};
    if (remote.Query(query).events.size() == 2U) break;
    std::this_thread::sleep_for(10ms);
  }
  HistorianQuery query;
  query.event_types = {"first", "second"};
  const auto page = remote.Query(query);
  ASSERT_EQ(page.events.size(), 2U);
  const auto stored = remote.Read(page.events.front().sequence);
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->event.event_id, page.events.front().event.event_id);
  EXPECT_FALSE(remote.Read(999999U).has_value());

  query.after_sequence = 0U;
  query.limit = 1U;
  const auto first = remote.Query(query);
  ASSERT_EQ(first.events.size(), 1U);
  EXPECT_EQ(first.events.front().sequence, page.events.back().sequence);
  ASSERT_TRUE(first.truncated);
  ASSERT_TRUE(first.next_after_sequence.has_value());
  EXPECT_EQ(first.next_before_sequence, std::nullopt);
  EXPECT_EQ(first.oldest_kept_sequence, 1U);
  EXPECT_EQ(first.gap, std::nullopt);
  query.after_sequence = first.next_after_sequence;
  const auto second = remote.Query(query);
  ASSERT_EQ(second.events.size(), 1U);
  EXPECT_EQ(second.events.front().sequence, page.events.front().sequence);
  EXPECT_FALSE(second.truncated);
  EXPECT_EQ(second.next_after_sequence, std::nullopt);

  // Health and the disk signals are the Manager's writer's.
  const auto health = remote.OwnerHealth();
  ASSERT_TRUE(health.has_value());
  EXPECT_TRUE(health->is_object());
  const auto signals = remote.OwnerDiskSignals();
  ASSERT_TRUE(signals.has_value());
  EXPECT_FALSE(signals->find_object_member("storage_full")->as_bool());
  remote.Close();
}

// OD-547 (1), (4): a record is read by its event id through the link, and an
// error's reference resolves to the one record that names it at its top
// level (`error_reference`); a record quoting it deeper is not that record.
TEST(HistoryLink, ARecordIsReadByItsEventIdAndAnErrorReferenceResolvesToIt) {
  const TemporaryRoot root;
  Manager manager(root.path());
  RemoteEventHistoryStore remote(root.path());
  const std::string reference = "f00dcafe12345678-42";
  const auto holder = MakeHistorianEvent(
      "manyforge.manager", "apply_refused", "ERROR", 10, 1796896800000000000LL,
      CanonicalValue(Object{{"error", CanonicalValue(Object{{"code", CanonicalValue("program_reference_validation_failed")}})},
                            {"error_reference", CanonicalValue(reference)}}));
  const auto quoting = MakeHistorianEvent(
      "manyforge.manager", "apply_finished", "INFO", 11, 1796896801000000000LL,
      CanonicalValue(Object{{"quoted", CanonicalValue(Object{{"error_reference", CanonicalValue(reference)}})}}));
  EXPECT_EQ(remote.Append(holder), IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(remote.Append(quoting), IEventHistoryStore::AppendStatus::kStored);

  const auto stored = remote.ReadEvent(holder.event_id);
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->event.event_id, holder.event_id);
  EXPECT_EQ(stored->event.payload, holder.payload);
  EXPECT_FALSE(remote.ReadEvent("event-00000000000000000000000000000000").has_value());
  EXPECT_EQ(manager.store->ReadEvent(quoting.event_id)->event.event_type, "apply_finished");

  HistorianQuery query;
  query.correlations = {{"error_reference", reference}};
  const auto page = remote.Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  EXPECT_EQ(page.events.front().event.event_id, holder.event_id);
  remote.Close();
}

// History slice 1: a search over more rows than one page examines is paged to
// its end through the link, and the change records are on disk after a restart.
TEST(HistoryLink, APagedSearchEndsAndChangeRecordsSurviveARestart) {
  const TemporaryRoot root;
  constexpr std::uint64_t kRows = 50'000U;
  std::vector<std::string> change_ids;
  {
    Manager manager(root.path());
    RemoteEventHistoryStore remote(root.path());
    const auto change = [&](const std::string &type, const std::int64_t at) {
      auto event = MakeHistorianEvent("manyforge.manager", type, "INFO", at, 1797415200000000000LL,
                                      CanonicalValue(Object{{"message", CanonicalValue("a change of the cell")}}));
      change_ids.push_back(event.event_id);
      return event;
    };
    EXPECT_EQ(remote.Append(change("apply_finished", 1)), IEventHistoryStore::AppendStatus::kStored);
    EXPECT_TRUE(manager.store->LastCommitDurable());
    std::uint64_t written = 1U;
    for (std::uint64_t first = 0; first < kRows;) {
      std::vector<HistorianEvent> batch;
      for (; batch.size() < 250U && first < kRows; ++first) {
        // The search target is among the oldest rows; a change record every 10000th row.
        if (first == 1U) {
          batch.push_back(MakeHistorianEvent("manyforge.headless", "needle_event", "INFO", 2 + first,
                                             1797415200000000000LL,
                                             CanonicalValue(Object{{"message", CanonicalValue("needle in the haystack")}})));
        } else if (first != 0U && first % 10'000U == 0U) {
          batch.push_back(change("application_started", 2 + first));
        } else {
          batch.push_back(Event("routine_row", 2 + first));
        }
      }
      const auto result = remote.AppendBatch(batch);
      ASSERT_FALSE(result.failure);
      written += batch.size();
      // The kept connection writes behind; wait for the commits (never lose a row to the queue).
      for (int attempt = 0; attempt < 6000 && manager.store->LastCommittedSequence() < written; ++attempt)
        std::this_thread::sleep_for(5ms);
      ASSERT_EQ(manager.store->LastCommittedSequence(), written);
    }
    HistorianQuery query;
    query.search = "needle in the haystack";
    std::size_t pages = 0;
    std::size_t found = 0;
    for (;;) {
      ++pages;
      const auto page = remote.Query(query);
      found += page.events.size();
      if (!page.truncated) break;
      ASSERT_TRUE(page.next_before_sequence.has_value());
      query.before_sequence = page.next_before_sequence;
    }
    EXPECT_EQ(found, 1U);
    EXPECT_GE(pages, 3U);
    remote.Close();
  }
  // The first Manager's socket file stays behind its closed listener.
  std::filesystem::remove(root.path() / std::string(kManagerHistorySocketName));
  Manager restarted(root.path());
  RemoteEventHistoryStore remote(root.path());
  for (const auto &event_id : change_ids) {
    const auto stored = remote.ReadEvent(event_id);
    ASSERT_TRUE(stored.has_value()) << event_id;
  }
  remote.Close();
}

int ConnectRaw(const std::filesystem::path &root) {
  const auto path = (root / std::string(kManagerHistorySocketName)).string();
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0 ||
      ::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0)
    throw std::runtime_error("cannot connect");
  return fd;
}

std::size_t ThreadCount() {
  std::size_t count = 0U;
  for ([[maybe_unused]] const auto &entry :
       std::filesystem::directory_iterator("/proc/self/task"))
    ++count;
  return count;
}

// Characterization (0.4.1): with kMaximumHistoryConnections connections held,
// one more is answered `historian_owner_busy` at once and closed; a freed
// place serves again.
TEST(HistoryLink, OneConnectionPastTheWorkersIsRefusedBusy) {
  const TemporaryRoot root;
  Manager manager(root.path());
  std::vector<int> held;
  for (std::size_t index = 0U; index < kMaximumHistoryConnections; ++index)
    held.push_back(ConnectRaw(root.path()));
  const int extra = ConnectRaw(root.path());
  std::string received(65536U, '\0');
  const auto size = ::recv(extra, received.data(), received.size(), 0);
  ASSERT_GT(size, 0);
  received.resize(static_cast<std::size_t>(size));
  EXPECT_NE(received.find("historian_owner_busy"), std::string::npos) << received;
  ::close(extra);
  for (const int fd : held) ::close(fd);
  RemoteEventHistoryStore remote(root.path());
  bool served = false;
  for (int attempt = 0; attempt < 200 && !served; ++attempt) {
    try {
      static_cast<void>(remote.Query(HistorianQuery{}));
      served = true;
    } catch (const EventHistorianError &) {
      std::this_thread::sleep_for(10ms);
    }
  }
  EXPECT_TRUE(served);
  remote.Close();
}

bool SendRaw(const int fd, const CanonicalValue &message) {
  return private_stream::SendMessage(fd, -1, content_identity::canonical_json(message),
                                     kMaximumHistoryMessageBytes, std::nullopt) ==
         private_stream::MessageSent::kSent;
}

CanonicalValue HostLoss(const char *count, const char *epoch = "11") {
  return CanonicalValue(Object{{"loss", CanonicalValue(count)},
                               {"writer", CanonicalValue("manyforge.execution_host")},
                               {"writer_epoch", CanonicalValue(epoch)}});
}

int HostConnection(const std::filesystem::path &root) {
  const int fd = ConnectRaw(root);
  EXPECT_TRUE(SendRaw(fd, private_stream::history::HistoryWritesRequest()));
  return fd;
}

/// Waits until the Manager counted `count` lost records; what it counted.
std::uint64_t CountedLosses(const Manager &manager, const std::uint64_t count) {
  for (int attempt = 0;
       attempt < 200 && manager.historian.Health().delivery_failure_count < count; ++attempt)
    std::this_thread::sleep_for(10ms);
  return manager.historian.Health().delivery_failure_count;
}

std::vector<HistorianStoredEvent> StoredOf(Manager &manager, const char *type) {
  HistorianQuery query;
  query.event_types = {type};
  for (int attempt = 0; attempt < 200; ++attempt) {
    if (!manager.store->Query(query).events.empty()) break;
    std::this_thread::sleep_for(10ms);
  }
  return manager.store->Query(query).events;
}

// A remote writer's losses count like the Manager's own, each once, and those
// of the execution host raise the alarm (health) and get one loss row.
// Headless's own historian does both for its losses, so here they only count.
TEST(HistoryLink, RemoteLossesRaiseTheAlarmOnceWithTheirTotal) {
  const TemporaryRoot root;
  Manager manager(root.path());
  RemoteEventHistoryStore headless(root.path());
  headless.ObserveDeliveryLoss(3U);
  EXPECT_EQ(CountedLosses(manager, 3U), 3U);
  EXPECT_TRUE(manager.historian.Health().available);

  // The host's smaller count is not hidden; sent again, it adds nothing.
  const int host = HostConnection(root.path());
  ASSERT_TRUE(SendRaw(host, HostLoss("1")));
  ASSERT_TRUE(SendRaw(host, HostLoss("2")));
  ASSERT_TRUE(SendRaw(host, HostLoss("2")));
  EXPECT_EQ(CountedLosses(manager, 5U), 5U);
  const auto health = manager.historian.Health();
  EXPECT_FALSE(health.available);  // What raises "History records lost".
  ASSERT_TRUE(health.error.has_value());
  EXPECT_EQ(health.error->code, "historian_owner_unavailable");

  // The next record written ends the episode with one row of the host's two.
  ASSERT_TRUE(SendRaw(host, CanonicalValue(Object{{"event", HistoryEventWire(Event("after", 2))}})));
  const auto rows = StoredOf(manager, "historian_records_lost");
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows.front().event.payload.find_object_member("lost_count")->as_number(), 2.0);
  EXPECT_TRUE(manager.historian.Health().available);
  EXPECT_EQ(manager.historian.Health().delivery_failure_count, 5U);
  ::close(host);
  headless.Close();
}

// A restarted writer counts from zero again: its first loss counts at once,
// and a late message of its earlier start changes nothing.
TEST(HistoryLink, ARestartedWritersNewLossesCountAtOnce) {
  const TemporaryRoot root;
  Manager manager(root.path());
  const int late = HostConnection(root.path());
  const int before = HostConnection(root.path());
  ASSERT_TRUE(SendRaw(before, HostLoss("5")));
  EXPECT_EQ(CountedLosses(manager, 5U), 5U);
  const int restarted = HostConnection(root.path());
  ASSERT_TRUE(SendRaw(restarted, HostLoss("1", "22")));
  EXPECT_EQ(CountedLosses(manager, 6U), 6U);
  ASSERT_TRUE(SendRaw(late, HostLoss("5")));
  ASSERT_TRUE(SendRaw(late, CanonicalValue(Object{{"event", HistoryEventWire(Event("late", 2))}})));
  ASSERT_EQ(StoredOf(manager, "late").size(), 1U);  // The late count was read.
  EXPECT_EQ(manager.historian.Health().delivery_failure_count, 6U);
  ASSERT_TRUE(SendRaw(restarted, HostLoss("2", "22")));
  EXPECT_EQ(CountedLosses(manager, 7U), 7U);
  for (const int fd : {late, before, restarted}) ::close(fd);
}

// Every worker busy: a host's records already sent are counted lost by the
// Manager, its own count is taken, and a query refused alike is no loss.
TEST(HistoryLink, RecordsOfAHostRefusedBusyAreCountedLost) {
  const TemporaryRoot root;
  Manager manager(root.path(), kDefaultHistorianQueueCapacity, kDefaultHistorianCommitGap, false);
  // All wait in the listen backlog, taken in this order once it starts.
  std::vector<int> held;
  for (std::size_t index = 0U; index < kMaximumHistoryConnections; ++index)
    held.push_back(ConnectRaw(root.path()));
  const int query = ConnectRaw(root.path());
  ASSERT_TRUE(SendRaw(query, CanonicalValue(Object{
                                 {"api_version", CanonicalValue(std::string(
                                                     private_stream::history::kHistoryCommandApiVersion))},
                                 {"command", CanonicalValue("health")}})));
  const int host = HostConnection(root.path());
  ASSERT_TRUE(SendRaw(host, HostLoss("4")));
  for (const auto *type : {"host_first", "host_second"})
    ASSERT_TRUE(SendRaw(host, CanonicalValue(Object{{"event", HistoryEventWire(Event(type, 2))}})));
  EXPECT_TRUE(manager.historian.Health().available);
  manager.server.Start();
  EXPECT_EQ(CountedLosses(manager, 6U), 6U);  // Its own four and these two.
  const auto health = manager.historian.Health();
  EXPECT_FALSE(health.available);  // What raises "History records lost".
  ASSERT_TRUE(health.error.has_value());
  EXPECT_EQ(health.error->code, "historian_owner_busy");
  // The refused host's next send fails at its side, which counts it.
  EXPECT_FALSE(SendRaw(host, HostLoss("5")));
  ::close(host);
  ::close(query);
  for (const int fd : held) ::close(fd);
}

// OD-470 (z) W11: the History workers are fixed at Start; serving requests
// starts no thread.
TEST(HistoryLink, ServingStartsNoThread) {
  const TemporaryRoot root;
  Manager manager(root.path());
  RemoteEventHistoryStore remote(root.path());
  const auto before = ThreadCount();
  for (int index = 0; index < 50; ++index)
    static_cast<void>(remote.Query(HistorianQuery{}));
  EXPECT_EQ(ThreadCount(), before);
  remote.Close();
}

// OD-589 (c): an operation record's chain fields cross the link (decimal
// text, both or neither); other records carry none.
TEST(HistoryWire, OperationChainFieldsRoundTrip) {
  auto event = Event("operation", 5);
  event.operation_sequence = 9'007'199'254'740'993ULL;
  event.previous_operation_sequence = 12U;
  const auto back = HistoryEventFromWire(HistoryEventWire(event));
  EXPECT_EQ(back.operation_sequence, event.operation_sequence);
  EXPECT_EQ(back.previous_operation_sequence, 12U);
  const auto plain = HistoryEventFromWire(HistoryEventWire(Event("plain", 6)));
  EXPECT_EQ(plain.operation_sequence, 0U);
  EXPECT_EQ(plain.previous_operation_sequence, 0U);
}

// OD-589 (c): the operation writer's open is answered with W at once, and
// again as the Manager's writer commits; a forwarded record is not written.
TEST(HistoryLink, TheOperationWriterIsAnsweredWithTheWrittenWatermark) {
  const TemporaryRoot root;
  Manager manager(root.path());
  RemoteEventHistoryStore remote(root.path());
  const auto opened = remote.OpenOperationWrites(kStart);
  ASSERT_TRUE(opened.has_value());
  EXPECT_EQ(*opened, 0U);
  ASSERT_GE(remote.OwnerReplyFd(), 0);
  auto first = Event("operation_first", 2);
  first.operation_sequence = 4U;
  auto second = Event("operation_second", 3);
  second.operation_sequence = 9U;
  second.previous_operation_sequence = 4U;
  const std::vector<HistorianEvent> batch{first, second};
  const auto result = remote.AppendBatch(batch);
  ASSERT_FALSE(result.failure);
  ASSERT_EQ(result.statuses.size(), 2U);
  EXPECT_EQ(result.statuses.front(), IEventHistoryStore::AppendStatus::kForwarded);
  std::uint64_t written = 0U;
  for (int turn = 0; turn < 200 && written < 9U; ++turn) {
    pollfd ready{remote.OwnerReplyFd(), POLLIN, 0};
    if (::poll(&ready, 1, 10) == 1) written = remote.ServiceOwnerReplies().value_or(written);
  }
  EXPECT_EQ(written, 9U);
  EXPECT_EQ(manager.historian.CommittedOperationSequence(), 9U);
  EXPECT_EQ(manager.server.OperationWritersOpen(), 1U);
  remote.Close();
}

// OD-589 (c): a writes connection of another start is refused.
TEST(HistoryLink, AnOperationWriterOfAnotherStartIsRefused) {
  const TemporaryRoot root;
  Manager manager(root.path());
  RemoteEventHistoryStore remote(root.path());
  try {
    static_cast<void>(remote.OpenOperationWrites("00000000000000ff"));
    FAIL() << "a writes connection of another start was answered";
  } catch (const EventHistorianError &error) {
    EXPECT_EQ(error.code(), "historian_request_invalid");
  }
  EXPECT_EQ(manager.server.OperationWritersOpen(), 0U);
}

// OD-589 (f): with the Manager's queue full, operation records are held at
// the connection (its reads pause), never dropped; each is written in order.
TEST(HistoryLink, OperationRecordsAreHeldNotDroppedWhenTheQueueIsFull) {
  const TemporaryRoot root;
  Manager manager(root.path(), 1U, 0ms);
  auto &historian = manager.historian;
  {
    RemoteEventHistoryStore remote(root.path());
    ASSERT_TRUE(remote.OpenOperationWrites(kStart).has_value());
    std::vector<HistorianEvent> batch;
    std::uint64_t previous = 0U;
    for (std::uint64_t sequence = 1U; sequence <= 64U; ++sequence) {
      auto event = Event("burst", static_cast<std::int64_t>(sequence));
      event.operation_sequence = sequence;
      event.previous_operation_sequence = previous;
      previous = sequence;
      batch.push_back(std::move(event));
    }
    ASSERT_FALSE(remote.AppendBatch(batch).failure);
    for (int turn = 0; turn < 500 && historian.CommittedOperationSequence() < 64U; ++turn)
      std::this_thread::sleep_for(10ms);
    EXPECT_EQ(historian.CommittedOperationSequence(), 64U);
    EXPECT_EQ(historian.Health().overflow_count, 0U);
    EXPECT_FALSE(historian.ChainFailure().has_value());
    remote.Close();
  }
}

// G slice 2 (review g2-10): the time-set timer's handler, with the read's
// result injected. ECANCELED (a set of the realtime clock) records one
// `system_time_changed` measured from the offset known before; a read that
// returned (a spurious wake) or EAGAIN records nothing.
TEST(HistoryTimeTimer, AnInjectedCancelRecordsTheTimeChange) {
  const TemporaryRoot root;
  Manager manager(root.path());
  const auto clock_ns = [](const clockid_t clock) {
    timespec now{};
    ::clock_gettime(clock, &now);
    return static_cast<std::int64_t>(now.tv_sec) * 1'000'000'000LL + now.tv_nsec;
  };
  const auto offset = clock_ns(CLOCK_REALTIME) - clock_ns(CLOCK_MONOTONIC);
  EXPECT_FALSE(RecordTimeTimerRead(0, offset, manager.historian));
  EXPECT_FALSE(RecordTimeTimerRead(EAGAIN, offset, manager.historian));
  // As if the clock had been set 90 s ahead since the offset was read.
  constexpr std::int64_t kStep = 90'000'000'000LL;
  ASSERT_TRUE(RecordTimeTimerRead(ECANCELED, offset - kStep, manager.historian));
  HistorianQuery query;
  query.event_types = {"system_time_changed"};
  for (int attempt = 0; attempt < 200; ++attempt) {
    if (!manager.store->Query(query).events.empty()) break;
    std::this_thread::sleep_for(10ms);
  }
  const auto page = manager.store->Query(query);
  ASSERT_EQ(page.events.size(), 1U);
  const auto &event = page.events.front().event;
  EXPECT_EQ(event.component, "manyforge.manager");
  EXPECT_EQ(event.severity, "WARN");
  const auto *change = event.payload.find_object_member("offset_change_ns");
  ASSERT_NE(change, nullptr);
  const auto measured = std::stoll(change->as_string());
  EXPECT_GE(measured, kStep);
  EXPECT_LT(measured, kStep + 1'000'000'000LL);
}

// Q-9 (G slice 3): the stop drains the record writers (writes connections
// without a start: the execution host's) through their EOF, then checks each
// recording saved during the stop against its committed segments.
TEST(HistoryLink, AFinalRecordingMissingASegmentIsIncompleteAfterTheDrain) {
  const TemporaryRoot root;
  Manager manager(root.path());
  const auto recording = [](const std::string &id, const std::size_t digests) {
    CanonicalValue::Array listed;
    for (std::size_t index = 0U; index < digests; ++index)
      listed.emplace_back("sha256:" + std::string(64U, static_cast<char>('a' + index)));
    return MakeHistorianEvent(
        "manyforge.execution_host", "signal_recording_saved", "WARN", 10, 1795687200000000000LL,
        CanonicalValue(Object{{"signal_recording_id", CanonicalValue(id)},
                              {"segment_digests", CanonicalValue(std::move(listed))}}));
  };
  const auto segment = [](const std::string &id, const double index) {
    return MakeHistorianEvent(
        "manyforge.execution_host", "signal_recording_segment", "INFO", 11, 1795687200000000000LL,
        CanonicalValue(Object{{"signal_recording_id", CanonicalValue(id)},
                              {"segment_index", CanonicalValue(index)},
                              {"segment_count", CanonicalValue(2.0)}}));
  };
  const auto drained = [&] {
    for (int attempt = 0; attempt < 500; ++attempt) {
      const auto health = manager.historian.Health();
      if (manager.server.RecordWritersDrained() && health.queue_depth == 0U &&
          !health.write_in_flight)
        return true;
      std::this_thread::sleep_for(10ms);
    }
    return false;
  };
  ASSERT_TRUE(drained());
  // Saved before the stop: not a final recording, even incomplete.
  ASSERT_TRUE(manager.historian.TryEnqueue(recording("before-1", 3U)));
  ASSERT_TRUE(drained());
  const auto mark = manager.store->LastCommittedSequence();
  {
    // The host's record writer: a recording whose header lists two segments
    // and only one arrives.
    RemoteEventHistoryStore host(root.path());
    const std::vector<HistorianEvent> sent{recording("final-1", 2U), segment("final-1", 0.0)};
    EXPECT_FALSE(host.AppendBatch(sent).failure);
    // Open: not drained.
    EXPECT_FALSE(manager.server.RecordWritersDrained());
    host.Close();
  }
  ASSERT_TRUE(drained());
  const auto incomplete = IncompleteFinalRecording(*manager.store, mark);
  ASSERT_TRUE(incomplete.has_value());
  EXPECT_EQ(incomplete->code, "historian_store_failure");

  // A whole recording after a later mark: nothing incomplete.
  const auto later = manager.store->LastCommittedSequence();
  {
    RemoteEventHistoryStore host(root.path());
    const std::vector<HistorianEvent> sent{recording("final-2", 2U), segment("final-2", 0.0),
                                           segment("final-2", 1.0)};
    EXPECT_FALSE(host.AppendBatch(sent).failure);
    host.Close();
  }
  ASSERT_TRUE(drained());
  EXPECT_FALSE(IncompleteFinalRecording(*manager.store, later).has_value());
}

// OD-598 (6): a Headless projection failure reaches the Manager as
// `writer_loss` at its position with Headless's own typed cause, before the
// next record, so the gap after it is no `chain_break`.
TEST(HistoryLink, AHeadlessProjectionFailureIsTheManagersWriterLossWithItsCause) {
  const TemporaryRoot root;
  Manager manager(root.path());
  auto remote = std::make_shared<RemoteEventHistoryStore>(root.path());
  ASSERT_TRUE(remote->OpenOperationWrites(kStart).has_value());
  {
    AsyncEventHistorian headless(remote);
    EXPECT_EQ(headless.IngestOperation(1U, "sha256:" + std::string(64U, 'a'),
                                       core::MakeError("headless_operation_event_invalid")),
              AsyncEventHistorian::OperationIngest::kIngested);
    auto next = Event("operation_next", 3);
    EXPECT_EQ(headless.IngestOperation(2U, "sha256:" + std::string(64U, 'b'), next),
              AsyncEventHistorian::OperationIngest::kIngested);
    std::optional<AsyncEventHistorian::OperationChainFailure> failure;
    for (int attempt = 0; attempt < 500 && !failure.has_value(); ++attempt) {
      failure = manager.historian.ChainFailure();
      if (!failure.has_value()) std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->kind, AsyncEventHistorian::OperationChainFailure::Kind::kWriterLoss);
    EXPECT_EQ(failure->position, 1U);
    ASSERT_TRUE(failure->cause.has_value());
    EXPECT_EQ(failure->cause->code, "headless_operation_event_invalid");
    headless.Shutdown();
  }
  remote->Close();
}

// OD-598 (7): no Headless writes connection opened, none ever counted.
TEST(HistoryLink, AnOperationWriterIsCountedAsEverOpened) {
  const TemporaryRoot root;
  Manager manager(root.path());
  EXPECT_FALSE(manager.server.OperationWriterEverOpened());
  RemoteEventHistoryStore remote(root.path());
  ASSERT_TRUE(remote.OpenOperationWrites(kStart).has_value());
  EXPECT_TRUE(manager.server.OperationWriterEverOpened());
  remote.Close();
  for (int attempt = 0; attempt < 200 && manager.server.OperationWritersOpen() != 0U; ++attempt)
    std::this_thread::sleep_for(10ms);
  EXPECT_EQ(manager.server.OperationWritersOpen(), 0U);
  EXPECT_TRUE(manager.server.OperationWriterEverOpened());
}

TEST(HistoryLink, AnAbsentManagerIsUnavailable) {
  const TemporaryRoot root;
  RemoteEventHistoryStore remote(root.path());
  try {
    static_cast<void>(remote.Query(HistorianQuery{}));
    FAIL() << "a History read without its owner succeeded";
  } catch (const EventHistorianError &error) {
    EXPECT_EQ(error.code(), "historian_owner_unavailable");
  }
  const std::vector<HistorianEvent> batch{Event("lost", 1)};
  const auto result = remote.AppendBatch(batch);
  EXPECT_TRUE(result.statuses.empty());
  EXPECT_TRUE(result.failure);
}

}  // namespace
}  // namespace manyforge::headless
