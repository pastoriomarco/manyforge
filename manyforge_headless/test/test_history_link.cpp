// History in the Manager and Headless's link to it (S1.10b, OD-416 D4),
// over a real socket: the Manager's server over a real store, Headless's
// RemoteEventHistoryStore as its client.

#include "manyforge_headless/history_link.hpp"

#include <gtest/gtest.h>

#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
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
      ::listen(fd, 16) != 0)
    throw std::runtime_error("cannot listen");
  return fd;
}

HistorianEvent Event(const std::string &type, const std::int64_t at) {
  return MakeHistorianEvent("manyforge.headless", type, "INFO", at,
                            "2026-11-26T10:00:00.000000000Z",
                            CanonicalValue(Object{{"note", CanonicalValue(type)}}));
}

struct Manager {
  explicit Manager(const std::filesystem::path &root)
      : store(std::make_shared<SqliteEventHistoryStore>(root / "history", kStart)),
        historian(store), listening(Listen(root)), server(listening, store, historian) {
    server.Start();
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
  EXPECT_EQ(back.payload, event.payload);
  HistorianQuery query;
  query.components = {"manyforge.headless"};
  query.start_utc_ns = 1'764'150'000'000'000'000LL;
  query.correlations = {{"program_run_id", "4"}};
  query.limit = 7U;
  const auto decoded = HistoryQueryFromWire(HistoryQueryWire(query));
  EXPECT_EQ(decoded.components, query.components);
  EXPECT_EQ(decoded.start_utc_ns, query.start_utc_ns);
  EXPECT_EQ(decoded.correlations, query.correlations);
  EXPECT_EQ(decoded.limit, 7U);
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
      "manyforge.manager", "apply_refused", "ERROR", 10, "2026-12-10T10:00:00.000000000Z",
      CanonicalValue(Object{{"error", CanonicalValue(Object{{"code", CanonicalValue("program_reference_validation_failed")}})},
                            {"error_reference", CanonicalValue(reference)}}));
  const auto quoting = MakeHistorianEvent(
      "manyforge.manager", "apply_finished", "INFO", 11, "2026-12-10T10:00:01.000000000Z",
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
