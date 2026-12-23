#include "manyforge_program_engine/persistent_register.hpp"

#include "manyforge_program_engine/json_text.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

const std::set<std::string> kDocumentFields{"activation", "edits", "rows",
                                            "schema_version", "sequence"};
const std::set<std::string> kRowFields{"fingerprint", "key", "project_path",
                                       "sequence", "value"};
const std::set<std::string> kEditFields{
    "action",          "application_start_id", "error",          "key",
    "node_attempt_id", "node_instance_id",     "program_run_id", "project_path",
    "reason",          "request_key",          "sequence",       "source_label",
    "stored_detail"};
/// 0.4.2's edit records (migrated, OD-517 E-3).
const std::set<std::string> kMigratedEditFields{
    "action",         "application_start_id", "detail",       "key",
    "node_attempt_id", "node_instance_id",    "program_run_id", "project_path",
    "reason",          "request_key",          "sequence",     "source_label"};
const std::set<std::string> kActivationFields{"application_start_id", "apply_id",
                                              "project_path", "record_digest"};

/// `persistent_key_storage_unavailable` (arm size_limit): its reason, the
/// key, project and bound it names; an OS text as its external text.
struct StorageFacts {
  std::optional<std::string_view> key{};
  std::optional<std::string_view> project_path{};
  std::optional<std::size_t> limit{};
  std::string_view external_text{};
};
[[nodiscard]] TypedError StorageError(const ErrorReason reason, const StorageFacts &facts = {}) {
  link::ErrorDetailsSizeLimitIn details;
  details.key = facts.key;
  details.project_path = facts.project_path;
  if (facts.limit.has_value())
    details.limit = static_cast<std::int64_t>(*facts.limit);
  return TypedError::Encode(codes::kPersistentKeyStorageUnavailable, reason, details,
                            {.external_text = facts.external_text});
}

[[nodiscard]] bool BoundedId(const std::string_view value) noexcept {
  return !value.empty() && value.size() <= kMaximumRegisterIdBytes;
}

[[nodiscard]] bool BoundedProject(const std::string_view value) noexcept {
  return !value.empty() && value.size() <= kMaximumRegisterProjectPathBytes;
}

[[nodiscard]] bool IsStartId(const std::string_view text) noexcept {
  if (text.size() != 16U)
    return false;
  bool nonzero = false;
  for (const char c : text) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
    nonzero = nonzero || c != '0';
  }
  return nonzero;
}

[[nodiscard]] std::set<std::string> Names(const CanonicalValue::Object &object) {
  std::set<std::string> names;
  for (const auto &[name, value] : object) {
    static_cast<void>(value);
    names.insert(name);
  }
  return names;
}

[[nodiscard]] const CanonicalValue &At(const CanonicalValue::Object &object,
                                       const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return value;
  static const CanonicalValue kNull;
  return kNull;
}

[[nodiscard]] bool PositiveInteger(const CanonicalValue &value) {
  return IsExactInteger(value) && value.as_number() >= 1.0;
}

/// A 0.4.2 edit record as a v6 one (OD-517 E-3): its free-text `detail`
/// becomes `stored_detail` (an external text; 0.4.2 cut it unmarked), its
/// `error` null; every other member as it was.
[[nodiscard]] CanonicalValue MigratedEdit(const CanonicalValue::Object &old) {
  CanonicalValue::Object out;
  for (const auto &[name, value] : old) {
    if (name == "detail")
      continue;
    out.emplace_back(name, value);
  }
  const CanonicalValue &detail = [&]() -> const CanonicalValue & {
    for (const auto &[name, value] : old)
      if (name == "detail")
        return value;
    static const CanonicalValue kNull;
    return kNull;
  }();
  out.emplace_back("error", CanonicalValue());
  out.emplace_back("stored_detail",
                   detail.is_string() && !detail.as_string().empty()
                       ? CanonicalValue(CanonicalValue::Object{{"cut", CanonicalValue(false)},
                                                               {"text", detail}})
                       : CanonicalValue());
  std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  return CanonicalValue(std::move(out));
}

[[nodiscard]] CanonicalValue Text(const std::optional<std::string> &text) {
  return text.has_value() ? CanonicalValue(*text) : CanonicalValue();
}

[[nodiscard]] CanonicalValue Count(const std::optional<std::uint64_t> value) {
  return value.has_value() ? IntegerValue(static_cast<std::int64_t>(*value))
                           : CanonicalValue();
}

[[nodiscard]] CanonicalValue ActivationValue(
    const std::optional<RegisterActivation> &activation) {
  if (!activation.has_value())
    return CanonicalValue();
  return CanonicalValue(CanonicalValue::Object{
      {"application_start_id", CanonicalValue(activation->application_start_id)},
      {"apply_id", IntegerValue(static_cast<std::int64_t>(activation->apply_id))},
      {"project_path", CanonicalValue(activation->project_path)},
      {"record_digest", CanonicalValue(activation->record_digest)},
  });
}

/// `_canonical`: Python's compact sorted ASCII spelling, the value bound's
/// measure.
[[nodiscard]] std::size_t StoredBytes(const CanonicalValue &value) {
  return json_text::PythonCompactAscii(value).size();
}

[[nodiscard]] std::string SystemError(const std::string &what) {
  return what + ": " + std::strerror(errno);
}

class RegisterBinding final : public PersistentValues {
 public:
  RegisterBinding(PersistentRegister &registry, std::string project,
                  const std::optional<RunId> run)
      : register_(registry), project_(std::move(project)), run_(run) {}

  std::optional<TypedError> CheckStorable(const KeyDeclaration &declaration,
                                          const CanonicalValue &value) const override {
    return register_.CheckStorable(declaration, value);
  }
  std::optional<TypedError> Commit(const KeyDeclaration &declaration,
                                   const CanonicalValue &value,
                                   const WriteOrigin &origin) override {
    return register_.Commit(project_, declaration, value, Identity(origin));
  }
  std::optional<TypedError> Forget(const KeyDeclaration &declaration,
                                   const WriteOrigin &origin) override {
    register_.Remove(project_, declaration.key, Identity(origin));
    return std::nullopt;
  }
  std::optional<TypedError> CheckBatch(std::span<const PersistentValueEdit> edits) const override {
    return register_.CheckBatch(project_, edits);
  }
  std::optional<TypedError> CommitBatch(std::span<const PersistentValueEdit> edits,
                                        const WriteOrigin &origin) override {
    return register_.CommitBatch(project_, edits, Identity(origin));
  }
  void Drop(const KeyDeclaration &declaration, const std::string_view reason,
            const TypedError &error) override {
    RegisterEditIdentity edit;
    edit.source_label = "run_start";
    edit.program_run_id = run_;
    register_.Drop(project_, declaration.key, reason, error, edit);
  }

 private:
  [[nodiscard]] RegisterEditIdentity Identity(const WriteOrigin &origin) const {
    RegisterEditIdentity edit = RegisterEditIdentity::FromOrigin(origin);
    if (!edit.program_run_id.has_value())
      edit.program_run_id = run_;
    return edit;
  }

  PersistentRegister &register_;
  std::string project_;
  std::optional<RunId> run_;
};

}  // namespace

RegisterEditIdentity RegisterEditIdentity::FromOrigin(const WriteOrigin &origin) {
  RegisterEditIdentity edit;
  edit.request_key = origin.request_key;
  edit.source_label = origin.source_label.has_value()
                          ? *origin.source_label
                          : (origin.value_source.empty() ? std::string("program_node")
                                                         : origin.value_source);
  edit.program_run_id = origin.program_run_id;
  edit.node_instance_id = origin.node_instance_id;
  edit.node_attempt_id = origin.node_attempt_id;
  return edit;
}

// ---------------------------------------------------------------------------
// Open and load.
// ---------------------------------------------------------------------------

PersistentRegister::PersistentRegister(std::filesystem::path path,
                                       std::string application_start_id,
                                       LogSink &log, RecordSubmitter *records,
                                       const std::chrono::nanoseconds records_quiet)
    : path_(std::move(path)),
      application_start_id_(std::move(application_start_id)),
      log_(log),
      records_(records),
      records_quiet_(records_quiet) {}

std::variant<std::unique_ptr<PersistentRegister>, TypedError> PersistentRegister::Open(
    const std::filesystem::path &directory, std::string application_start_id,
    LogSink &log, RecordSubmitter *records, const std::chrono::nanoseconds records_quiet) {
  if (!directory.is_absolute())
    return StorageError(ErrorReason::directory_not_absolute);
  if (!IsStartId(application_start_id))
    return StorageError(ErrorReason::start_id_invalid);
  std::unique_ptr<PersistentRegister> registry(new PersistentRegister(
      directory / std::string(kRegisterFileName), std::move(application_start_id),
      log, records, records_quiet));
  if (auto refused = registry->Load())
    return std::move(*refused);
  const bool migrated = registry->migrated_;
  // The writer's own copy of the document, before its thread starts (F7:
  // afterwards it receives only the changes).
  registry->written_ = State{registry->rows_, registry->edits_, registry->sequence_,
                             registry->activation_};
  registry->writer_ = std::jthread(
      [raw = registry.get()](const std::stop_token stop) { raw->Write(stop); });
  // OD-517 E-3: a migrated 0.4.2 register is written as v6 at once.
  if (migrated) {
    Delta rewrite;
    rewrite.sequence = registry->sequence_;
    registry->Change(std::move(rewrite));
  }
  return registry;
}

PersistentRegister::~PersistentRegister() {
  writer_.request_stop();
  if (writer_.joinable())
    writer_.join();
}

void PersistentRegister::LogOlderFiles() {
  static const std::regex kOlder(R"(persistent-keys(?:\.v([1-9][0-9]{0,8}))?\.json)");
  std::error_code error;
  std::vector<std::string> older;
  for (const auto &entry :
       std::filesystem::directory_iterator(path_.parent_path(), error)) {
    const std::string name = entry.path().filename().string();
    std::smatch match;
    if (!std::regex_match(name, match, kOlder))
      continue;
    if (!match[1].matched || std::stoll(match[1].str()) < kRegisterFormatVersion)
      older.push_back((path_.parent_path() / name).string());
  }
  if (older.empty())
    return;
  std::sort(older.begin(), older.end());
  std::string names;
  for (const auto &name : older)
    names += (names.empty() ? "" : ", ") + name;
  const bool one = older.size() == 1U;
  log_.Warning({}, "stored values start empty: " + names + (one ? " is" : " are") +
                       " in an older format and " + (one ? "was" : "were") +
                       " left in place");
}

std::optional<TypedError> PersistentRegister::Load() {
  // OD-517 E-3: no v6 register yet, 0.4.2's (v5) beside it: migrated once,
  // then written as v6 (Open); the v5 file stays as it was (MR-104).
  std::filesystem::path source = path_;
  bool migrating = false;
  std::error_code exists_error;
  if (!std::filesystem::exists(path_, exists_error)) {
    if (exists_error)
      return StorageError(ErrorReason::register_unreadable, {.external_text = exists_error.message()});
    const auto previous = path_.parent_path() / std::string(kMigratedRegisterFileName);
    if (!std::filesystem::exists(previous, exists_error) || exists_error) {
      LogOlderFiles();
      return std::nullopt;
    }
    source = previous;
    migrating = true;
  }
  std::ifstream file(source, std::ios::binary);
  if (!file)
    return StorageError(ErrorReason::register_unreadable, {.external_text = source.string()});
  std::ostringstream content;
  content << file.rdbuf();
  if (!file.good() && !file.eof())
    return StorageError(ErrorReason::register_unreadable, {.external_text = source.string()});
  auto parsed = json_text::Parse(content.str(), kMaximumRegisterFileBytes);
  if (std::holds_alternative<std::string>(parsed))
    return StorageError(ErrorReason::register_not_json);
  const CanonicalValue &document = std::get<CanonicalValue>(parsed);
  const CanonicalValue *found =
      document.is_object() ? document.find_object_member("schema_version") : nullptr;
  const std::string_view expected = migrating ? kMigratedRegisterSchema : kRegisterSchema;
  if (found == nullptr || !found->is_string() || found->as_string() != expected) {
    link::ErrorDetailsValuePathIn details;
    const std::string path = source.string();
    details.path = path;
    details.supported = expected;
    return TypedError::Encode(codes::kPersistentKeyRegisterVersionUnsupported, details);
  }
  const auto &object = document.as_object();
  const CanonicalValue &sequence = At(object, "sequence");
  const CanonicalValue &rows = At(object, "rows");
  const CanonicalValue &edits = At(object, "edits");
  const CanonicalValue &activation = At(object, "activation");
  const bool activation_ok =
      activation.is_null() ||
      (activation.is_object() && Names(activation.as_object()) == kActivationFields);
  if (Names(object) != kDocumentFields || !IsExactInteger(sequence) ||
      sequence.as_number() < 0.0 || !rows.is_array() ||
      rows.as_array().size() > kMaximumRegisterRows || !edits.is_array() ||
      edits.as_array().size() > kMaximumRegisterEdits || !activation_ok)
    return StorageError(ErrorReason::layout_unsupported);
  std::map<Identity, std::shared_ptr<const Row>> loaded;
  for (const auto &row : rows.as_array()) {
    if (!row.is_object() || Names(row.as_object()) != kRowFields)
      return StorageError(ErrorReason::row_malformed);
    const auto &project = At(row.as_object(), "project_path");
    const auto &key = At(row.as_object(), "key");
    if (!project.is_string() || !BoundedProject(project.as_string()) ||
        !key.is_string() || !BoundedId(key.as_string()))
      return StorageError(ErrorReason::row_malformed);
    const auto &fingerprint = At(row.as_object(), "fingerprint");
    if (!fingerprint.is_string())
      return StorageError(ErrorReason::row_malformed);
    Identity identity{project.as_string(), key.as_string()};
    if (loaded.count(identity) != 0U)
      return StorageError(ErrorReason::row_repeated);
    loaded.emplace(std::move(identity),
                   std::make_shared<const Row>(Row{fingerprint.as_string(),
                                                   At(row.as_object(), "value"),
                                                   At(row.as_object(), "sequence")}));
  }
  const std::set<std::string> &edit_fields = migrating ? kMigratedEditFields : kEditFields;
  for (const auto &edit : edits.as_array()) {
    if (!edit.is_object())
      return StorageError(ErrorReason::edit_malformed);
    // `previous_value` is omittable: only a reset-to-initial edit has it
    // (OD-521, D-E10).
    std::set<std::string> names = Names(edit.as_object());
    if (!migrating)
      names.erase("previous_value");
    if (names != edit_fields)
      return StorageError(ErrorReason::edit_malformed);
  }
  std::optional<RegisterActivation> stored;
  if (activation.is_object()) {
    const auto &a = activation.as_object();
    const auto &digest = At(a, "record_digest");
    const auto &project = At(a, "project_path");
    const auto &start = At(a, "application_start_id");
    const auto &apply = At(a, "apply_id");
    if (!digest.is_string() || !BoundedId(digest.as_string()) ||
        !project.is_string() || !BoundedProject(project.as_string()) ||
        !start.is_string() || !IsStartId(start.as_string()) ||
        !PositiveInteger(apply))
      return StorageError(ErrorReason::layout_unsupported);
    stored = RegisterActivation{digest.as_string(), project.as_string(),
                                start.as_string(),
                                static_cast<std::uint64_t>(apply.as_number())};
  }
  rows_ = std::move(loaded);
  if (migrating) {
    edits_.clear();
    for (const auto &edit : edits.as_array())
      edits_.push_back(MigratedEdit(edit.as_object()));
  } else {
    edits_.assign(edits.as_array().begin(), edits.as_array().end());
  }
  migrated_ = migrating;
  sequence_ = static_cast<std::uint64_t>(sequence.as_number());
  activation_ = std::move(stored);
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Changes.
// ---------------------------------------------------------------------------

CanonicalValue PersistentRegister::Audit(const RegisterEditIdentity &edit,
                                         const std::string_view action,
                                         const std::string_view project_path,
                                         const std::optional<std::string> &key,
                                         const std::optional<std::string> &reason,
                                         const TypedError *error,
                                         const std::uint64_t sequence,
                                         const CanonicalValue *previous_value) const {
  CanonicalValue::Object audit{
      {"action", CanonicalValue(std::string(action))},
      {"application_start_id", CanonicalValue(application_start_id_)},
      {"error", error != nullptr && !error->empty() ? ErrorValue(*error) : CanonicalValue()},
      {"key", Text(key)},
      {"node_attempt_id", Count(edit.node_attempt_id)},
      {"node_instance_id", Text(edit.node_instance_id)},
      {"program_run_id", Count(edit.program_run_id)},
      {"project_path", CanonicalValue(std::string(project_path))},
      {"reason", Text(reason)},
      {"request_key", Text(edit.request_key)},
      {"sequence", IntegerValue(static_cast<std::int64_t>(sequence))},
      {"source_label", CanonicalValue(edit.source_label)},
      {"stored_detail", CanonicalValue()},
  };
  if (previous_value != nullptr) {
    // In key order: after `node_instance_id`, before `program_run_id`.
    const auto at = std::find_if(audit.begin(), audit.end(),
                                 [](const auto &member) { return member.first == "program_run_id"; });
    audit.emplace(at, "previous_value", *previous_value);
  }
  return CanonicalValue(std::move(audit));
}

void PersistentRegister::Keep(std::deque<CanonicalValue> &edits, CanonicalValue audit) {
  edits.push_back(std::move(audit));
  if (edits.size() > kMaximumRegisterEdits)
    edits.pop_front();
}

void PersistentRegister::Change(Delta delta) {
  // Memory first: the loop's state already holds the rows; the audits,
  // sequence and activation follow here. Then the change is merged into the
  // writer's pending one (F7: no copy of the rows or the edits per change).
  for (const auto &audit : delta.audits)
    Keep(edits_, audit);
  sequence_ = delta.sequence;
  if (delta.activation.has_value())
    activation_ = delta.activation;
  {
    const std::lock_guard lock(slot_mutex_);
    if (!pending_.has_value()) {
      pending_ = std::move(delta);
    } else {
      for (auto &[identity, row] : delta.rows)
        pending_->rows.insert_or_assign(identity, std::move(row));
      for (auto &audit : delta.audits)
        Keep(pending_->audits, std::move(audit));
      pending_->sequence = delta.sequence;
      if (delta.activation.has_value())
        pending_->activation = std::move(delta.activation);
    }
  }
  slot_ready_.notify_one();
}

Reconciliation PersistentRegister::Reconcile(const CommittedActivation &activation) {
  if (activation_.has_value() &&
      activation_->record_digest == activation.record_digest)
    return Reconciliation{ReconcileOutcome::kDuplicate, {}};
  if (activation_.has_value() &&
      activation_->application_start_id == application_start_id_ &&
      activation.apply_id < activation_->apply_id)
    return Reconciliation{ReconcileOutcome::kStale, {}};
  Delta delta;
  std::vector<PersistentNotice> notices;
  for (auto it = rows_.begin(); it != rows_.end();) {
    if (it->first.first != activation.project_path) {
      ++it;
      continue;
    }
    const auto *declaration = activation.program->Find(it->first.second);
    std::string reason;
    if (declaration == nullptr ||
        declaration->persistence != KeyPersistence::kPersistent)
      reason = std::string(kReasonNotDeclared);
    else if (it->second->fingerprint != declaration->fingerprint)
      reason = std::string(kReasonDeclarationChanged);
    if (reason.empty()) {
      ++it;
      continue;
    }
    notices.push_back(PersistentNotice{it->first.first, it->first.second, reason, std::nullopt});
    delta.rows.emplace(it->first, nullptr);
    it = rows_.erase(it);
  }
  delta.sequence = sequence_ + 1U;
  RegisterEditIdentity reconciliation;
  reconciliation.source_label = "committed_apply";
  for (const auto &notice : notices)
    delta.audits.push_back(Audit(reconciliation, "dropped", notice.project_path,
                                 notice.key, notice.reason, nullptr, delta.sequence));
  delta.activation = RegisterActivation{activation.record_digest, activation.project_path,
                                        application_start_id_, activation.apply_id};
  Change(std::move(delta));
  notices_.insert(notices_.end(), notices.begin(), notices.end());
  return Reconciliation{ReconcileOutcome::kReconciled, std::move(notices)};
}

KeyValues PersistentRegister::Restore(const std::string_view project_path,
                                      const ProgramValues &program) const {
  KeyValues restored;
  if (!activation_.has_value() || activation_->project_path != project_path)
    return restored;
  for (const auto &[identity, row] : rows_) {
    if (identity.first != project_path)
      continue;
    const auto *declaration = program.Find(identity.second);
    if (declaration != nullptr &&
        declaration->persistence == KeyPersistence::kPersistent &&
        row->fingerprint == declaration->fingerprint)
      restored.emplace(identity.second, row->value);
  }
  return restored;
}

void PersistentRegister::Drop(const std::string_view project_path,
                              const std::string_view key,
                              const std::string_view reason,
                              const TypedError &error,
                              const RegisterEditIdentity &edit) {
  PersistentNotice notice{std::string(project_path), std::string(key), std::string(reason), error};
  notices_.push_back(notice);
  const Identity identity{std::string(project_path), std::string(key)};
  if (rows_.erase(identity) == 0U)
    return;
  Delta delta;
  delta.sequence = sequence_ + 1U;
  delta.rows.emplace(identity, nullptr);
  delta.audits.push_back(Audit(edit, "dropped", notice.project_path, notice.key, notice.reason,
                               &*notice.error, delta.sequence));
  Change(std::move(delta));
}

std::optional<TypedError> PersistentRegister::CheckStorable(
    const KeyDeclaration &declaration, const CanonicalValue &value) const {
  if (declaration.persistence != KeyPersistence::kPersistent)
    return StorageError(ErrorReason::key_not_persistent, {.key = declaration.key});
  if (!BoundedId(declaration.key))
    return StorageError(ErrorReason::key_text_invalid, {.limit = kMaximumRegisterIdBytes});
  if (StoredBytes(value) > kMaximumRegisterValueBytes)
    return StorageError(ErrorReason::value_over_bound, {.key = declaration.key, .limit = kMaximumRegisterValueBytes});
  return std::nullopt;
}

std::optional<TypedError> PersistentRegister::Commit(
    const std::string_view project_path, const KeyDeclaration &declaration,
    const CanonicalValue &value, const RegisterEditIdentity &edit) {
  if (!BoundedProject(project_path))
    return StorageError(ErrorReason::project_path_invalid, {.limit = kMaximumRegisterProjectPathBytes});
  if (auto refused = CheckStorable(declaration, value))
    return refused;
  const std::string &fingerprint = declaration.fingerprint;
  const Identity identity{std::string(project_path), declaration.key};
  const auto stored = rows_.find(identity);
  if (stored != rows_.end() && stored->second->fingerprint == fingerprint &&
      stored->second->value == value)
    return std::nullopt;  // Unchanged: no new sequence, no audit.
  if (stored == rows_.end() && rows_.size() >= kMaximumRegisterRows)
    return StorageError(ErrorReason::register_full, {.limit = kMaximumRegisterRows});
  Delta delta;
  delta.sequence = sequence_ + 1U;
  auto row = std::make_shared<const Row>(
      Row{fingerprint, value, IntegerValue(static_cast<std::int64_t>(delta.sequence))});
  rows_.insert_or_assign(identity, row);
  delta.rows.emplace(identity, std::move(row));
  delta.audits.push_back(Audit(edit, "set", project_path, declaration.key, std::nullopt,
                               nullptr, delta.sequence));
  Change(std::move(delta));
  return std::nullopt;
}

std::optional<TypedError> PersistentRegister::CheckBatch(
    const std::string_view project_path, const std::span<const PersistentValueEdit> edits) const {
  if (!BoundedProject(project_path))
    return StorageError(ErrorReason::project_path_invalid, {.limit = kMaximumRegisterProjectPathBytes});

  std::set<std::string_view> keys;
  std::size_t added = 0U;
  std::size_t removed = 0U;
  for (const auto &item : edits) {
    const auto &declaration = *item.declaration;
    if (!keys.insert(declaration.key).second)
      return StorageError(ErrorReason::row_repeated, {.key = declaration.key});
    const bool present = rows_.contains(Identity{std::string(project_path), declaration.key});
    if (item.value != nullptr) {
      if (auto refusal = CheckStorable(declaration, *item.value))
        return refusal;
      added += !present;
    } else {
      if (declaration.persistence != KeyPersistence::kPersistent)
        return StorageError(ErrorReason::key_not_persistent, {.key = declaration.key});
      if (!BoundedId(declaration.key))
        return StorageError(ErrorReason::key_text_invalid, {.limit = kMaximumRegisterIdBytes});
      removed += present;
    }
  }
  if (rows_.size() - removed + added > kMaximumRegisterRows)
    return StorageError(ErrorReason::register_full, {.limit = kMaximumRegisterRows});
  return std::nullopt;
}

std::optional<TypedError> PersistentRegister::CommitBatch(
    const std::string_view project_path, const std::span<const PersistentValueEdit> edits,
    const RegisterEditIdentity &edit) {
  if (auto refusal = CheckBatch(project_path, edits))
    return refusal;

  Delta delta;
  delta.sequence = sequence_ + 1U;
  for (const auto &item : edits) {
    const auto &declaration = *item.declaration;
    const Identity identity{std::string(project_path), declaration.key};
    const auto current = rows_.find(identity);
    if (item.value == nullptr) {
      if (current == rows_.end())
        continue;
      delta.rows.emplace(identity, nullptr);
      Keep(delta.audits, Audit(edit, "reset", project_path, declaration.key, std::nullopt, nullptr, delta.sequence));
    } else {
      if (current != rows_.end() && current->second->fingerprint == declaration.fingerprint &&
          current->second->value == *item.value)
        continue;
      delta.rows.emplace(identity, std::make_shared<const Row>(
          Row{declaration.fingerprint, *item.value, IntegerValue(static_cast<std::int64_t>(delta.sequence))}));
      Keep(delta.audits, Audit(edit, "set", project_path, declaration.key, std::nullopt, nullptr, delta.sequence));
    }
  }
  if (delta.rows.empty())
    return std::nullopt;
  for (const auto &[identity, row] : delta.rows)
    if (row == nullptr)
      rows_.erase(identity);
  for (const auto &[identity, row] : delta.rows)
    if (row != nullptr)
      rows_.insert_or_assign(identity, row);
  Change(std::move(delta));
  return std::nullopt;
}

bool PersistentRegister::Remove(const std::string_view project_path,
                                const std::string_view key,
                                const RegisterEditIdentity &edit) {
  const Identity identity{std::string(project_path), std::string(key)};
  if (rows_.erase(identity) == 0U)
    return false;
  Delta delta;
  delta.sequence = sequence_ + 1U;
  delta.rows.emplace(identity, nullptr);
  delta.audits.push_back(Audit(edit, "reset", project_path, std::string(key), std::nullopt,
                               nullptr, delta.sequence));
  Change(std::move(delta));
  return true;
}

std::size_t PersistentRegister::Clear(const std::string_view project_path,
                                      const ProgramValues &program,
                                      const RegisterEditIdentity &edit) {
  Delta delta;
  for (auto it = rows_.begin(); it != rows_.end();) {
    const auto *declaration = program.Find(it->first.second);
    if (it->first.first == project_path && declaration != nullptr &&
        Writable(declaration->access)) {
      delta.rows.emplace(it->first, nullptr);
      it = rows_.erase(it);
    } else {
      ++it;
    }
  }
  const std::size_t removed = delta.rows.size();
  if (removed == 0U)
    return 0U;
  delta.sequence = sequence_ + 1U;
  delta.audits.push_back(Audit(edit, "clear", project_path, std::nullopt, std::nullopt,
                               nullptr, delta.sequence));
  Change(std::move(delta));
  return removed;
}

KeyValues PersistentRegister::ResetToInitial(const std::string_view project_path,
                                             const ProgramValues &program,
                                             const RegisterEditIdentity &edit) {
  KeyValues forgotten;
  Delta delta;
  for (auto it = rows_.begin(); it != rows_.end();) {
    const auto *declaration = program.Find(it->first.second);
    if (it->first.first == project_path && declaration != nullptr &&
        declaration->persistence == KeyPersistence::kPersistent) {
      forgotten.emplace(it->first.second, it->second->value);
      delta.rows.emplace(it->first, nullptr);
      it = rows_.erase(it);
    } else {
      ++it;
    }
  }
  if (forgotten.empty())
    return forgotten;
  delta.sequence = sequence_ + 1U;
  // The replaced value is kept typed on the edit (OD-521, D-E10; 0.4.2 kept
  // it as detail text).
  for (const auto &[key, value] : forgotten)
    delta.audits.push_back(
        Audit(edit, "reset", project_path, key, std::nullopt, nullptr, delta.sequence, &value));
  Change(std::move(delta));
  return forgotten;
}

// ---------------------------------------------------------------------------
// Reads.
// ---------------------------------------------------------------------------

const std::optional<RegisterActivation> &PersistentRegister::activation()
    const noexcept {
  return activation_;
}

std::map<std::string, StoredValue> PersistentRegister::Values(
    const std::string_view project_path) const {
  std::map<std::string, StoredValue> values;
  for (const auto &[identity, row] : rows_)
    if (identity.first == project_path)
      values.emplace(identity.second,
                     StoredValue{row->value, row->sequence, row->fingerprint});
  return values;
}

std::vector<CanonicalValue> PersistentRegister::Edits(
    const std::string_view project_path) const {
  std::vector<CanonicalValue> edits;
  for (const auto &edit : edits_) {
    const auto *project =
        edit.is_object() ? edit.find_object_member("project_path") : nullptr;
    if (project != nullptr && project->is_string() &&
        project->as_string() == project_path)
      edits.push_back(edit);
  }
  return edits;
}

std::vector<PersistentNotice> PersistentRegister::TakeNotices() {
  return std::exchange(notices_, {});
}

std::unique_ptr<PersistentValues> PersistentRegister::Bind(
    std::string project_path, const std::optional<RunId> program_run_id) {
  return std::make_unique<RegisterBinding>(*this, std::move(project_path),
                                           program_run_id);
}

// ---------------------------------------------------------------------------
// The writer (its own ordinary thread).
// ---------------------------------------------------------------------------

std::string PersistentRegister::Encode(const State &state) {
  CanonicalValue::Array rows;
  rows.reserve(state.rows.size());
  for (const auto &[identity, row] : state.rows)
    rows.push_back(CanonicalValue(CanonicalValue::Object{
        {"fingerprint", CanonicalValue(row->fingerprint)},
        {"key", CanonicalValue(identity.second)},
        {"project_path", CanonicalValue(identity.first)},
        {"sequence", row->sequence},
        {"value", row->value},
    }));
  const CanonicalValue document(CanonicalValue::Object{
      {"activation", ActivationValue(state.activation)},
      {"edits", CanonicalValue(CanonicalValue::Array(state.edits.begin(), state.edits.end()))},
      {"rows", CanonicalValue(std::move(rows))},
      {"schema_version", CanonicalValue(std::string(kRegisterSchema))},
      {"sequence", IntegerValue(static_cast<std::int64_t>(state.sequence))},
  });
  return content_identity::canonical_json(document);
}

std::string PersistentRegister::WriteState(const State &state) const {
  // `_replace_file` and `_sync_directory`: a complete file beside the
  // register, renamed over it, then the directory synced. No lock held.
  try {
    const std::string encoded = Encode(state);
    const auto directory = path_.parent_path();
    std::error_code created;
    std::filesystem::create_directories(directory, created);
    const auto temporary =
        directory / ("." + std::string(kRegisterFileName) + ".tmp");
    const int fd =
        ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
      return SystemError("cannot open " + temporary.string());
    std::string failure;
    std::size_t written = 0U;
    while (failure.empty() && written < encoded.size()) {
      const auto n = ::write(fd, encoded.data() + written, encoded.size() - written);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0)
        failure = SystemError("cannot write " + temporary.string());
      else
        written += static_cast<std::size_t>(n);
    }
    if (failure.empty() && ::fsync(fd) != 0)
      failure = SystemError("cannot sync " + temporary.string());
    if (::close(fd) != 0 && failure.empty())
      failure = SystemError("cannot close " + temporary.string());
    if (failure.empty() && std::rename(temporary.c_str(), path_.c_str()) != 0)
      failure = SystemError("cannot replace " + path_.string());
    if (!failure.empty())
      return failure;
    const int dir = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0)
      return SystemError("cannot open " + directory.string());
    if (::fsync(dir) != 0)
      failure = SystemError("cannot sync " + directory.string());
    ::close(dir);
    return failure;
  } catch (const std::exception &error) {
    return error.what();
  }
}

void PersistentRegister::RecordSaveFailed(const std::string &failure, const Delta *delta) {
  if (records_ == nullptr)
    return;
  CommandFinishedFacts facts;
  facts.command = std::string(kStoredValuesSave);
  facts.outcome = link::P4ResetOutcome::failed;
  facts.error = TypedError::Make(codes::kPersistentKeyStorageUnavailable, std::nullopt, {.external_text = failure});
  if (delta != nullptr && !delta->rows.empty()) {
    facts.keys.emplace();
    facts.key_count = delta->rows.size();
    for (const auto &[identity, row] : delta->rows)
      AppendKey(*facts.keys, identity.second);
  }
  if (const auto frame = encoder_.CommandFinished(facts); !frame.empty())
    records_->SubmitRecord(frame);
}

void PersistentRegister::RecordSavedAgain(const FailedSaves &failed) {
  if (records_ == nullptr)
    return;
  CommandFinishedFacts facts;
  facts.command = std::string(kStoredValuesSave);
  facts.failed_writes = failed.count;
  facts.duration_ms = std::chrono::duration<double, std::milli>(*failed.saved - failed.first).count();
  if (const auto frame = encoder_.CommandFinished(facts); !frame.empty())
    records_->SubmitRecord(frame);
}

void PersistentRegister::Write(const std::stop_token stop) {
  // The writer applies each merged change to its own copy of the document
  // and writes it whole. A failed write: the next change, or the stop,
  // writes the latest document again (persistent_keys.py `_flush`).
  bool unwritten = false;
  FailedSaves failed;
  for (;;) {
    std::optional<Delta> delta;
    {
      std::unique_lock lock(slot_mutex_);
      const auto changed = [this] { return pending_.has_value(); };
      if (failed.saved.has_value())
        static_cast<void>(slot_ready_.wait_until(lock, stop, *failed.saved + records_quiet_, changed));
      else
        slot_ready_.wait(lock, stop, changed);
      delta = std::exchange(pending_, std::nullopt);
    }
    if (failed.saved.has_value() &&
        (!delta.has_value() || std::chrono::steady_clock::now() >= *failed.saved + records_quiet_)) {
      // Saved for a while (changes may keep coming), or the engine ends: the
      // failures are over.
      RecordSavedAgain(failed);
      failed = {};
      if (!delta.has_value())
        continue;
    }
    const bool last = !delta.has_value();
    if (last && (!stop.stop_requested() || !unwritten))
      return;
    if (delta.has_value()) {
      for (auto &[identity, row] : delta->rows) {
        if (row == nullptr)
          written_.rows.erase(identity);
        else
          written_.rows.insert_or_assign(identity, std::move(row));
      }
      for (auto &audit : delta->audits)
        Keep(written_.edits, std::move(audit));
      written_.sequence = delta->sequence;
      if (delta->activation.has_value())
        written_.activation = std::move(delta->activation);
    }
    const std::string failure = WriteState(written_);
    unwritten = !failure.empty();
    if (unwritten) {
      if (failed.count == 0U) {
        failed.first = std::chrono::steady_clock::now();
        RecordSaveFailed(failure, delta.has_value() ? &*delta : nullptr);
      }
      ++failed.count;
      failed.saved.reset();
      // Kept beside the record: a full disk may take no History either.
      log_.Line(core::LogSeverity::kError, codes::kPersistentKeyStorageUnavailable,
                "stored values could not be written (" + failure +
                    "); the next change or shutdown writes the latest state again");
    } else if (failed.count != 0U && !failed.saved.has_value()) {
      failed.saved = std::chrono::steady_clock::now();
    }
    if (last) {
      if (failed.saved.has_value())
        RecordSavedAgain(failed);  // the last try saved them
      return;
    }
  }
}

}  // namespace manyforge::program_engine
