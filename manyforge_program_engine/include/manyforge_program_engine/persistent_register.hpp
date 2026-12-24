#pragma once

// The stored-values register (R14; OD-118, OD-151, OD-208; MR-101, MR-104):
// the persistent keys' values of each Scenario project folder, kept in one
// small versioned file for the installation, format v6 (typed edits, OD-517 E-3)
// (`manyforge.persistent_key_register.v6`, file `persistent-keys.v6.json`; 0.4.2's v5 migrated once).
//
// Runner map: manyforge_program_runner/persistent_keys.py (every function:
// `PersistentKeyRegister`, `declaration_fingerprint`, `_audit`, `_load`,
// `_encode`, `_replace_file`, `reconcile`, `restore`, `drop`, `commit`,
// `remove`, `clear`, `reset_to_initial`, `values`, `edits`,
// `take_notices`) and runtime.py's register calls.
//
// Memory is the authority while the engine runs (G.12): every change
// changes memory and returns, every reader reads memory, and the register's
// own writer thread (OD-151, OD-208; OD-419 keeps it apart from the records
// writer because it writes the disk) then writes the latest state to the
// file, whole, by write-then-rename. The file is read once, by Open, before
// the event loop starts; nothing reads it back to learn current state.
//
// Threads: every method except the writer's is called on the event loop
// (run start, node and operator writes, the run owner's edits). The loop
// changes its state in place and hands the writer only the change (F7: no
// copy of the rows or the audit list per write): one slot under one mutex,
// held to merge one change into the pending one (memory only, bounded by the
// row cap and the audit cap) or to take it. The writer keeps its own copy of
// the document, applies the change and encodes it with no lock held. The
// loop never waits for the writer.
//
// Byte layout: the file is written as RFC 8785 JSON (the runner wrote
// `json.dumps(sort_keys=True, indent=1)`); the document, its members and
// their meaning are unchanged, and either spelling is read.

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

inline constexpr int kRegisterFormatVersion = 6;
inline constexpr std::string_view kRegisterSchema =
    "manyforge.persistent_key_register.v6";
/// Only this file is created; files of an earlier format are never moved,
/// rewritten or deleted (MR-104). The one earlier format still read is
/// 0.4.2's (v5): migrated once, when no v6 file exists yet (OD-517 E-3).
inline constexpr std::string_view kRegisterFileName = "persistent-keys.v6.json";
/// 0.4.2's register (OD-517 E-3): its edits' free-text `detail` becomes
/// their `stored_detail` (an external text), their `error` null; the v6 file
/// says it was migrated (its version).
inline constexpr std::string_view kMigratedRegisterSchema = "manyforge.persistent_key_register.v5";
inline constexpr std::string_view kMigratedRegisterFileName = "persistent-keys.v5.json";
/// The capacity bounds keep today's values (OD-415 NM-4).
inline constexpr std::size_t kMaximumRegisterRows = 4096U;
inline constexpr std::size_t kMaximumRegisterValueBytes = 65536U;
inline constexpr std::size_t kMaximumRegisterEdits = 256U;
inline constexpr std::size_t kMaximumRegisterIdBytes = 256U;
inline constexpr std::size_t kMaximumRegisterProjectPathBytes = 4096U;
/// The whole file: every row at its value bound, every edit at its bounds.
inline constexpr std::size_t kMaximumRegisterFileBytes = 512U * 1024U * 1024U;

/// Why a stored value was dropped; audited with the drop.
inline constexpr std::string_view kReasonNotDeclared = "key_not_declared_persistent";
inline constexpr std::string_view kReasonDeclarationChanged = "key_declaration_changed";
inline constexpr std::string_view kReasonValueInvalid = "value_invalid";

/// Who made one value change (persistent_keys.py `PersistentKeyEdit`).
struct RegisterEditIdentity {
  std::optional<std::string> request_key;
  std::string source_label;
  std::optional<RunId> program_run_id;
  std::optional<std::string> node_instance_id;
  std::optional<std::uint64_t> node_attempt_id;
  /// `from_write_metadata`: the run's write identity; the label is the
  /// value source (a node write when it has none).
  [[nodiscard]] static RegisterEditIdentity FromOrigin(const WriteOrigin &origin);
};

/// One dropped stored value; `key` is nullopt when a project's rows went.
struct PersistentNotice {
  std::string project_path;
  std::optional<std::string> key;
  std::string reason;
  /// Why the value was refused (C18: the drop's typed error); none for a
  /// reconciliation's drop.
  std::optional<TypedError> error;
  friend bool operator==(const PersistentNotice &, const PersistentNotice &) =
      default;
};

/// The Manager's current committed Scenario activation (contract 1.16.1:
/// `apply_id` counts from 1 in each application start).
struct CommittedActivation {
  std::string record_digest;
  std::string project_path;
  std::shared_ptr<const ProgramValues> program;
  std::uint64_t apply_id{};
};

struct RegisterActivation {
  std::string record_digest;
  std::string project_path;
  std::string application_start_id;
  std::uint64_t apply_id{};
  friend bool operator==(const RegisterActivation &, const RegisterActivation &) =
      default;
};

enum class ReconcileOutcome : std::uint8_t { kReconciled, kDuplicate, kStale };

struct Reconciliation {
  ReconcileOutcome outcome{ReconcileOutcome::kReconciled};
  std::vector<PersistentNotice> dropped;
};

/// One stored value with its sequence (display).
struct StoredValue {
  CanonicalValue value;
  CanonicalValue sequence;
  std::string fingerprint;
};

class PersistentRegister {
 public:
  /// Reads `<directory>/persistent-keys.v6.json` once and starts the
  /// register's writer. No file: 0.4.2's v5 file is migrated (E-3), else the register starts empty, and one log line
  /// names any older-format file left beside it. Refused with
  /// `persistent_key_register_version_unsupported` for another schema
  /// version (the file is left untouched), and with
  /// `persistent_key_storage_unavailable` when it cannot be read or has
  /// another layout. `directory` must be absolute; `application_start_id` is
  /// 16 lowercase hex, not all zeros. `records` (null: none): History learns
  /// from the writer that the values could not be saved (the first failed
  /// write) and that they are saved again (no failure for `records_quiet`
  /// after the write that succeeded).
  [[nodiscard]] static std::variant<std::unique_ptr<PersistentRegister>, TypedError>
  Open(const std::filesystem::path &directory, std::string application_start_id,
       LogSink &log, RecordSubmitter *records = nullptr,
       std::chrono::nanoseconds records_quiet = std::chrono::nanoseconds(kHistoryEpisodeQuiet));
  /// Writes the latest state, then ends the writer.
  ~PersistentRegister();
  PersistentRegister(const PersistentRegister &) = delete;
  PersistentRegister &operator=(const PersistentRegister &) = delete;

  [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

  // --- Memory operations (event loop). Each refused change changes nothing;
  //     refusals are `persistent_key_storage_unavailable`. ---

  /// The stored rows follow one committed activation: the activation's
  /// project keeps every row its Program still declares persistent with the
  /// same structure; the others are dropped with a notice, in one change.
  /// The activation already reconciled, or one of this start with a lower
  /// Apply number, changes nothing.
  [[nodiscard]] Reconciliation Reconcile(const CommittedActivation &activation);
  /// The project's stored values that fit `program`, only once its
  /// committed activation was reconciled. Never writes.
  [[nodiscard]] KeyValues Restore(std::string_view project_path,
                                  const ProgramValues &program) const;
  /// Forgets a stored value the committed Program refuses; the notice is
  /// kept for History (TakeNotices).
  void Drop(std::string_view project_path, std::string_view key,
            std::string_view reason, const TypedError &error,
            const RegisterEditIdentity &edit);
  /// The bounds of a value before it is published or committed.
  [[nodiscard]] std::optional<TypedError> CheckStorable(
      const KeyDeclaration &declaration, const CanonicalValue &value) const;
  /// Stores one value when it changed; audited with `edit`.
  [[nodiscard]] std::optional<TypedError> Commit(std::string_view project_path,
                                                 const KeyDeclaration &declaration,
                                                 const CanonicalValue &value,
                                                 const RegisterEditIdentity &edit);
  /// An exchange batch uses the final occupancy, including rows removed by
  /// the same batch. Commit rechecks on the register owner before one Change.
  [[nodiscard]] std::optional<TypedError> CheckBatch(
      std::string_view project_path, std::span<const PersistentValueEdit> edits) const;
  [[nodiscard]] std::optional<TypedError> CommitBatch(
      std::string_view project_path, std::span<const PersistentValueEdit> edits, const RegisterEditIdentity &edit);
  /// Forgets one stored value, so the key starts again from `initial:`.
  bool Remove(std::string_view project_path, std::string_view key,
              const RegisterEditIdentity &edit);
  /// Resets every key `program` makes operator-writable (one `clear` audit);
  /// the number of rows forgotten.
  std::size_t Clear(std::string_view project_path, const ProgramValues &program,
                    const RegisterEditIdentity &edit);
  /// Reset with "reset stored values" (OD-393): every persistent key,
  /// whatever its access, forgotten in one change with one `reset` audit
  /// per key naming the value it had. The forgotten values.
  KeyValues ResetToInitial(std::string_view project_path,
                           const ProgramValues &program,
                           const RegisterEditIdentity &edit);

  // --- Reads. ---

  [[nodiscard]] std::uint64_t sequence() const noexcept { return sequence_; }
  [[nodiscard]] const std::optional<RegisterActivation> &activation() const noexcept;
  [[nodiscard]] std::map<std::string, StoredValue> Values(
      std::string_view project_path) const;
  /// Recent attributed changes of one project, oldest first.
  [[nodiscard]] std::vector<CanonicalValue> Edits(std::string_view project_path) const;
  /// Every value dropped since the last call (Reconcile, Drop), for History.
  [[nodiscard]] std::vector<PersistentNotice> TakeNotices();

  /// The value store's side for one project and run (or none between runs).
  [[nodiscard]] std::unique_ptr<PersistentValues> Bind(
      std::string project_path, std::optional<RunId> program_run_id);

 private:
  struct Row {
    std::string fingerprint;
    CanonicalValue value;
    CanonicalValue sequence;
  };
  using Identity = std::pair<std::string, std::string>;
  using Rows = std::map<Identity, std::shared_ptr<const Row>>;
  /// The file's document.
  struct State {
    Rows rows;
    std::deque<CanonicalValue> edits;
    std::uint64_t sequence{};
    std::optional<RegisterActivation> activation;
  };
  /// The changes not yet written, merged: each changed row (null: removed),
  /// the new audits (the newest kMaximumRegisterEdits), the latest sequence
  /// and activation.
  struct Delta {
    Rows rows;
    std::deque<CanonicalValue> audits;
    std::uint64_t sequence{};
    std::optional<RegisterActivation> activation;
  };

  PersistentRegister(std::filesystem::path path, std::string application_start_id,
                     LogSink &log, RecordSubmitter *records, std::chrono::nanoseconds records_quiet);
  [[nodiscard]] std::optional<TypedError> Load();
  /// Load read 0.4.2's register (OD-517 E-3): Open writes it as v6.
  bool migrated_{false};
  void LogOlderFiles();
  /// The rows already changed in memory: the audits, sequence and
  /// activation follow, and the change goes to the writer.
  void Change(Delta delta);
  /// Appends one audit, keeping the newest kMaximumRegisterEdits.
  static void Keep(std::deque<CanonicalValue> &edits, CanonicalValue audit);
  [[nodiscard]] CanonicalValue Audit(const RegisterEditIdentity &edit,
                                     std::string_view action,
                                     std::string_view project_path,
                                     const std::optional<std::string> &key,
                                     const std::optional<std::string> &reason,
                                     const TypedError *error,
                                     std::uint64_t sequence,
                                     const CanonicalValue *previous_value = nullptr) const;
  void Write(std::stop_token stop);
  /// The writer's failed writes, from the first until the values stayed saved.
  struct FailedSaves {
    std::uint64_t count{0U};
    std::chrono::steady_clock::time_point first{};
    /// The write that succeeded after them; none while they fail.
    std::optional<std::chrono::steady_clock::time_point> saved;
  };
  void RecordSaveFailed(const std::string &failure, const Delta *delta);
  void RecordSavedAgain(const FailedSaves &failed);
  /// The writer's one file replacement; the failure text, empty on success.
  [[nodiscard]] std::string WriteState(const State &state) const;
  [[nodiscard]] static std::string Encode(const State &state);

  std::filesystem::path path_;
  std::string application_start_id_;
  LogSink &log_;
  RecordSubmitter *const records_;
  const std::chrono::nanoseconds records_quiet_;
  // Event loop only.
  Rows rows_;
  std::deque<CanonicalValue> edits_;
  std::uint64_t sequence_{0U};
  std::optional<RegisterActivation> activation_;
  std::vector<PersistentNotice> notices_;
  // The slot shared with the writer: one mutex, held for one exchange.
  std::mutex slot_mutex_;
  std::condition_variable_any slot_ready_;
  std::optional<Delta> pending_;
  // The writer's own document (set before its thread starts).
  State written_;
  HistoryEncoder encoder_;
  std::jthread writer_;
};

}  // namespace manyforge::program_engine
