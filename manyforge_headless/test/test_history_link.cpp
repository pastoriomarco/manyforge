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
