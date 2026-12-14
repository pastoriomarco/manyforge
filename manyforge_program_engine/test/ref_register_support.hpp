#pragma once

// S2.8: shared support for the ported stored-values reference tests
// (test_ref_test_persistent_*.cpp): a real register directory per test, a log
// that the test can wait on, and the two ways a test makes the register's
// writer fail or stall without patching the code:
// - a directory where the writer's temporary file goes: its open fails
//   (EISDIR, also as root), so the write fails and is logged; removing the
//   directory lets the next write succeed;
// - a FIFO there with no reader: the writer's open stalls until the test
//   opens the reader end (then the FIFO's sync fails and is logged), so a
//   change made meanwhile proves it never waits for the disk.
// Waits are bounded condition waits on the log; no sleep.

#include "value_test_support.hpp"

#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/persistent_register.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {

/// A log the writer thread writes to and the test waits on.
class WaitingLog final : public LogSink {
 public:
  void Line(const core::LogSeverity severity, const std::string_view code,
            std::string text) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      lines_.push_back(Logged{severity, std::string(code), std::move(text)});
    }
    changed_.notify_all();
  }
  /// Waits (bounded) until `count` error lines were written; false on expiry.
  [[nodiscard]] bool WaitForErrors(const std::size_t count) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(5),
                             [&] { return ErrorsLocked() >= count; });
  }
  [[nodiscard]] std::size_t Errors() {
    const std::lock_guard lock(mutex_);
    return ErrorsLocked();
  }
  [[nodiscard]] std::size_t Lines() {
    const std::lock_guard lock(mutex_);
    return lines_.size();
  }
  [[nodiscard]] std::string Text() {
    const std::lock_guard lock(mutex_);
    std::string text;
    for (const auto &line : lines_)
      text += line.code + ": " + line.text + "\n";
    return text;
  }

 private:
  struct Logged {
    core::LogSeverity severity;
    std::string code;
    std::string text;
  };
  [[nodiscard]] std::size_t ErrorsLocked() const {
    std::size_t errors = 0U;
    for (const auto &line : lines_)
      errors += line.severity == core::LogSeverity::kError ? 1U : 0U;
    return errors;
  }
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<Logged> lines_;
};

/// One register directory per test, with the register opened on it.
class RegisterDirectory : public ::testing::Test {
 protected:
  static constexpr std::string_view kStartA = "3f9a00000000002a";
  static constexpr std::string_view kStartB = "7c1e000000000003";

  void SetUp() override {
    static std::atomic<int> counter{0};
    directory_ = std::filesystem::temp_directory_path() /
                 ("program-engine-ref-register-" + std::to_string(::getpid()) + "-" +
                  std::to_string(counter++));
    std::filesystem::remove_all(directory_);
    std::filesystem::create_directories(directory_);
  }
  void TearDown() override {
    StopDrain();
    std::filesystem::remove_all(directory_);
  }

  [[nodiscard]] std::unique_ptr<PersistentRegister> Open(const std::string_view start = kStartA) {
    auto opened = PersistentRegister::Open(directory_, std::string(start), log_);
    if (auto *refused = std::get_if<TypedError>(&opened)) {
      ADD_FAILURE() << refused->code() << ": " << ErrorJson(*refused);
      return nullptr;
    }
    return std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
  }

  [[nodiscard]] std::filesystem::path File() const {
    return directory_ / std::string(kRegisterFileName);
  }
  [[nodiscard]] std::filesystem::path Temporary() const {
    return directory_ / ("." + std::string(kRegisterFileName) + ".tmp");
  }
  [[nodiscard]] std::string ReadFile() const {
    std::ifstream file(File(), std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
  }
  void WriteFile(const std::string &text) const {
    std::ofstream file(File(), std::ios::binary | std::ios::trunc);
    file << text;
  }
  /// The rows of one project in the file: key → value.
  [[nodiscard]] std::map<std::string, CanonicalValue> OnDisk(const std::string &project) const {
    std::map<std::string, CanonicalValue> rows;
    auto parsed = json_text::Parse(ReadFile(), kMaximumRegisterFileBytes);
    if (!std::holds_alternative<CanonicalValue>(parsed)) {
      ADD_FAILURE() << "the register file is not JSON";
      return rows;
    }
    for (const auto &row : std::get<CanonicalValue>(parsed).find_object_member("rows")->as_array())
      if (row.find_object_member("project_path")->as_string() == project)
        rows[row.find_object_member("key")->as_string()] = *row.find_object_member("value");
    return rows;
  }
  [[nodiscard]] CanonicalValue Document() const {
    auto parsed = json_text::Parse(ReadFile(), kMaximumRegisterFileBytes);
    EXPECT_TRUE(std::holds_alternative<CanonicalValue>(parsed));
    return std::holds_alternative<CanonicalValue>(parsed) ? std::get<CanonicalValue>(parsed)
                                                          : CanonicalValue();
  }

  /// Every write fails until AllowWrites (the writer cannot open its
  /// temporary file).
  void FailWrites() const { std::filesystem::create_directories(Temporary()); }
  void AllowWrites() const { std::filesystem::remove_all(Temporary()); }

  /// The next write stalls in its open until ReleaseStalledWrite.
  void StallWrites() const { ASSERT_EQ(::mkfifo(Temporary().c_str(), 0600), 0); }
  /// Lets the stalled write go (into the FIFO, whose sync fails and is
  /// logged as the `errors`-th error), then removes the FIFO so a later
  /// write (at the latest the register's close) writes the file. The FIFO
  /// stays drained until StopDrain, which a test calls only after the
  /// register is closed (a write into a FIFO without a reader would raise
  /// SIGPIPE).
  void ReleaseStalledWrite(const std::size_t errors = 1U) {
    StopDrain();
    reader_ = ::open(Temporary().c_str(), O_RDONLY | O_NONBLOCK);
    ASSERT_GE(reader_, 0);
    draining_.store(true);
    drain_ = std::thread([this] {
      char buffer[4096];
      while (draining_.load())
        [[maybe_unused]] const ssize_t drained = ::read(reader_, buffer, sizeof(buffer));
    });
    EXPECT_TRUE(log_.WaitForErrors(errors)) << log_.Text();
    std::filesystem::remove(Temporary());
  }
  void StopDrain() {
    draining_.store(false);
    if (drain_.joinable())
      drain_.join();
    if (reader_ >= 0) {
      ::close(reader_);
      reader_ = -1;
    }
  }

  static CommittedActivation Activation(std::shared_ptr<const ProgramValues> program,
                                        const std::uint64_t apply, std::string digest,
                                        std::string project) {
    return CommittedActivation{std::move(digest), std::move(project), std::move(program), apply};
  }
  static RegisterEditIdentity Operator(std::string request_key = std::string(31U, '0') + "1") {
    RegisterEditIdentity edit;
    edit.request_key = std::move(request_key);
    edit.source_label = "operator_ui";
    return edit;
  }
  static RegisterEditIdentity NodeWrite(const std::uint64_t attempt = 1U) {
    RegisterEditIdentity edit;
    edit.source_label = "program_node";
    edit.program_run_id = RunId{1};
    edit.node_instance_id = "set_index";
    edit.node_attempt_id = attempt;
    return edit;
  }

  std::filesystem::path directory_;
  WaitingLog log_;

 private:
  int reader_{-1};
  std::atomic<bool> draining_{false};
  std::thread drain_;
};

/// The value of an audit row's member.
inline const CanonicalValue &EditField(const CanonicalValue &edit, const std::string_view name) {
  static const CanonicalValue kMissing;
  const CanonicalValue *found = edit.is_object() ? edit.find_object_member(name) : nullptr;
  return found != nullptr ? *found : kMissing;
}

}  // namespace manyforge::program_engine::test
