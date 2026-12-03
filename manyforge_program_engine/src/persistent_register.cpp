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
    "action",         "application_start_id", "detail",       "key",
    "node_attempt_id", "node_instance_id",    "program_run_id", "project_path",
    "reason",          "request_key",          "sequence",     "source_label"};
const std::set<std::string> kActivationFields{"application_start_id", "apply_id",
                                              "project_path", "record_digest"};

[[nodiscard]] TypedError StorageError(std::string message) {
  TypedError error;
  error.code = std::string(codes::kPersistentKeyStorageUnavailable);
  error.message = std::move(message);
  return error;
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

[[nodiscard]] std::optional<std::string> BoundedDetail(
    const std::optional<std::string> &detail) {
  if (!detail.has_value())
    return std::nullopt;
  std::string text = *detail;
  if (text.size() > kMaximumRegisterDetailBytes) {
    std::size_t cut = kMaximumRegisterDetailBytes;
    while (cut > 0U && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U)
      --cut;
    text.resize(cut);
  }
  if (text.empty())
    return std::nullopt;
  return text;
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
  void Drop(const KeyDeclaration &declaration, const std::string_view reason,
            std::string detail) override {
    RegisterEditIdentity edit;
    edit.source_label = "run_start";
    edit.program_run_id = run_;
    register_.Drop(project_, declaration.key, reason, std::move(detail), edit);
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

std::string DeclarationFingerprint(const KeyDeclaration &declaration) {
  CanonicalValue::Object fields;
  for (const auto &field : declaration.fields)
    fields.emplace_back(field.name, CanonicalValue(field.type));
  const CanonicalValue structure(CanonicalValue::Object{
      {"fields", CanonicalValue(std::move(fields))},
      {"type", CanonicalValue(declaration.type)},
  });
  return content_identity::sha256_digest(json_text::PythonCompactAscii(structure));
}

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
                                       LogSink &log)
    : path_(std::move(path)),
      application_start_id_(std::move(application_start_id)),
      log_(log),
      edits_(std::make_shared<const std::vector<CanonicalValue>>()) {}

std::variant<std::unique_ptr<PersistentRegister>, TypedError> PersistentRegister::Open(
    const std::filesystem::path &directory, std::string application_start_id,
    LogSink &log) {
  if (!directory.is_absolute())
    return StorageError("persistent-key register directory must be absolute");
  if (!IsStartId(application_start_id))
    return StorageError(
        "application_start_id must be 16 lowercase hex characters, not all zeros");
  std::unique_ptr<PersistentRegister> registry(new PersistentRegister(
      directory / std::string(kRegisterFileName), std::move(application_start_id),
      log));
  if (auto refused = registry->Load())
    return std::move(*refused);
  registry->writer_ = std::jthread(
      [raw = registry.get()](const std::stop_token stop) { raw->Write(stop); });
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
  std::error_code exists_error;
  if (!std::filesystem::exists(path_, exists_error)) {
    if (exists_error)
      return StorageError("persistent-key register is unreadable: " +
                          exists_error.message());
    LogOlderFiles();
    return std::nullopt;
  }
  std::ifstream file(path_, std::ios::binary);
  if (!file)
    return StorageError("persistent-key register is unreadable: " +
                        path_.string());
  std::ostringstream content;
  content << file.rdbuf();
  if (!file.good() && !file.eof())
    return StorageError("persistent-key register is unreadable: " +
                        path_.string());
  auto parsed = json_text::Parse(content.str(), kMaximumRegisterFileBytes);
  if (std::holds_alternative<std::string>(parsed))
    return StorageError("persistent-key register is not valid JSON");
  const CanonicalValue &document = std::get<CanonicalValue>(parsed);
  const CanonicalValue *found =
      document.is_object() ? document.find_object_member("schema_version") : nullptr;
  if (found == nullptr || !found->is_string() ||
      found->as_string() != kRegisterSchema) {
    TypedError error;
    error.code = std::string(codes::kPersistentKeyRegisterVersionUnsupported);
    error.message = "persistent-key register " + path_.string() +
                    " has another schema_version; this Program engine reads only '" +
                    std::string(kRegisterSchema) +
                    "'. It was left untouched: move it aside to start with an "
                    "empty register.";
    return error;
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
    return StorageError("persistent-key register has an unsupported layout");
  std::map<Identity, std::shared_ptr<const Row>> loaded;
  for (const auto &row : rows.as_array()) {
    if (!row.is_object() || Names(row.as_object()) != kRowFields)
      return StorageError("persistent-key register has a malformed row");
    const auto &project = At(row.as_object(), "project_path");
    const auto &key = At(row.as_object(), "key");
    if (!project.is_string() || !BoundedProject(project.as_string()) ||
        !key.is_string() || !BoundedId(key.as_string()))
      return StorageError("persistent-key register has a malformed row");
    const auto &fingerprint = At(row.as_object(), "fingerprint");
    if (!fingerprint.is_string())
      return StorageError("persistent-key register has a malformed row");
    Identity identity{project.as_string(), key.as_string()};
    if (loaded.count(identity) != 0U)
      return StorageError("persistent-key register repeats a row");
    loaded.emplace(std::move(identity),
                   std::make_shared<const Row>(Row{fingerprint.as_string(),
                                                   At(row.as_object(), "value"),
                                                   At(row.as_object(), "sequence")}));
  }
  for (const auto &edit : edits.as_array())
    if (!edit.is_object() || Names(edit.as_object()) != kEditFields)
      return StorageError("persistent-key register has a malformed edit record");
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
      return StorageError("persistent-key register has an unsupported layout");
    stored = RegisterActivation{digest.as_string(), project.as_string(),
                                start.as_string(),
                                static_cast<std::uint64_t>(apply.as_number())};
  }
  rows_ = std::move(loaded);
  edits_ = std::make_shared<const std::vector<CanonicalValue>>(edits.as_array());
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
                                         const std::optional<std::string> &detail,
                                         const std::uint64_t sequence) const {
  return CanonicalValue(CanonicalValue::Object{
      {"action", CanonicalValue(std::string(action))},
      {"application_start_id", CanonicalValue(application_start_id_)},
      {"detail", Text(BoundedDetail(detail))},
      {"key", Text(key)},
      {"node_attempt_id", Count(edit.node_attempt_id)},
      {"node_instance_id", Text(edit.node_instance_id)},
      {"program_run_id", Count(edit.program_run_id)},
      {"project_path", CanonicalValue(std::string(project_path))},
      {"reason", Text(reason)},
      {"request_key", Text(edit.request_key)},
      {"sequence", IntegerValue(static_cast<std::int64_t>(sequence))},
      {"source_label", CanonicalValue(edit.source_label)},
  });
}

void PersistentRegister::Change(std::map<Identity, std::shared_ptr<const Row>> rows,
                                const std::uint64_t sequence,
                                std::vector<CanonicalValue> audits,
                                std::optional<RegisterActivation> activation) {
  if (!audits.empty()) {
    auto edits = std::make_shared<std::vector<CanonicalValue>>(*edits_);
    for (auto &audit : audits)
      edits->push_back(std::move(audit));
    if (edits->size() > kMaximumRegisterEdits)
      edits->erase(edits->begin(),
                   edits->begin() +
                       static_cast<std::ptrdiff_t>(edits->size() - kMaximumRegisterEdits));
    edits_ = std::move(edits);
  }
  rows_ = std::move(rows);
  sequence_ = sequence;
  if (activation.has_value())
    activation_ = std::move(activation);
  auto state = std::make_shared<State>();
  state->rows = rows_;  // Pointers to immutable rows: bounded by the row cap.
  state->edits = edits_;
  state->sequence = sequence_;
  state->activation = activation_;
  {
    const std::lock_guard lock(slot_mutex_);
    latest_ = std::move(state);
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
  auto rows = rows_;
  std::vector<PersistentNotice> notices;
  for (auto it = rows.begin(); it != rows.end();) {
    if (it->first.first != activation.project_path) {
      ++it;
      continue;
    }
    const auto *declaration = activation.program->Find(it->first.second);
    std::string reason;
    if (declaration == nullptr ||
        declaration->persistence != KeyPersistence::kPersistent)
      reason = std::string(kReasonNotDeclared);
    else if (it->second->fingerprint != DeclarationFingerprint(*declaration))
      reason = std::string(kReasonDeclarationChanged);
    if (reason.empty()) {
      ++it;
      continue;
    }
    notices.push_back(PersistentNotice{it->first.first, it->first.second, reason,
                                       std::nullopt});
    it = rows.erase(it);
  }
  const std::uint64_t sequence = sequence_ + 1U;
  RegisterEditIdentity reconciliation;
  reconciliation.source_label = "committed_apply";
  std::vector<CanonicalValue> audits;
  for (const auto &notice : notices)
    audits.push_back(Audit(reconciliation, "dropped", notice.project_path,
                           notice.key, notice.reason, notice.detail, sequence));
  Change(std::move(rows), sequence, std::move(audits),
         RegisterActivation{activation.record_digest, activation.project_path,
                            application_start_id_, activation.apply_id});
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
        row->fingerprint == DeclarationFingerprint(*declaration))
      restored.emplace(identity.second, row->value);
  }
  return restored;
}

void PersistentRegister::Drop(const std::string_view project_path,
                              const std::string_view key,
                              const std::string_view reason,
                              std::optional<std::string> detail,
                              const RegisterEditIdentity &edit) {
  PersistentNotice notice{std::string(project_path), std::string(key),
                          std::string(reason), BoundedDetail(detail)};
  notices_.push_back(notice);
  const Identity identity{std::string(project_path), std::string(key)};
  if (rows_.count(identity) == 0U)
    return;
  auto rows = rows_;
  rows.erase(identity);
  const std::uint64_t sequence = sequence_ + 1U;
  Change(std::move(rows), sequence,
         {Audit(edit, "dropped", notice.project_path, notice.key, notice.reason,
                notice.detail, sequence)},
         std::nullopt);
}

std::optional<TypedError> PersistentRegister::CheckStorable(
    const KeyDeclaration &declaration, const CanonicalValue &value) const {
  if (declaration.persistence != KeyPersistence::kPersistent)
    return StorageError("blackboard key '" + declaration.key + "' is not persistent");
  if (!BoundedId(declaration.key))
    return StorageError("key must be bounded non-empty text");
  if (StoredBytes(value) > kMaximumRegisterValueBytes)
    return StorageError("blackboard key '" + declaration.key + "' value exceeds " +
                        std::to_string(kMaximumRegisterValueBytes) + " bytes");
  return std::nullopt;
}

std::optional<TypedError> PersistentRegister::Commit(
    const std::string_view project_path, const KeyDeclaration &declaration,
    const CanonicalValue &value, const RegisterEditIdentity &edit) {
  if (!BoundedProject(project_path))
    return StorageError("project_path must be bounded non-empty text");
  if (auto refused = CheckStorable(declaration, value))
    return refused;
  const std::string fingerprint = DeclarationFingerprint(declaration);
  const Identity identity{std::string(project_path), declaration.key};
  const auto stored = rows_.find(identity);
  if (stored != rows_.end() && stored->second->fingerprint == fingerprint &&
      stored->second->value == value)
    return std::nullopt;  // Unchanged: no new sequence, no audit.
  if (stored == rows_.end() && rows_.size() >= kMaximumRegisterRows)
    return StorageError("persistent-key register is full (" +
                        std::to_string(kMaximumRegisterRows) + " rows)");
  auto rows = rows_;
  const std::uint64_t sequence = sequence_ + 1U;
  rows[identity] = std::make_shared<const Row>(
      Row{fingerprint, value, IntegerValue(static_cast<std::int64_t>(sequence))});
  Change(std::move(rows), sequence,
         {Audit(edit, "set", project_path, declaration.key, std::nullopt,
                std::nullopt, sequence)},
         std::nullopt);
  return std::nullopt;
}

bool PersistentRegister::Remove(const std::string_view project_path,
                                const std::string_view key,
                                const RegisterEditIdentity &edit) {
  const Identity identity{std::string(project_path), std::string(key)};
  if (rows_.count(identity) == 0U)
    return false;
  auto rows = rows_;
  rows.erase(identity);
  const std::uint64_t sequence = sequence_ + 1U;
  Change(std::move(rows), sequence,
         {Audit(edit, "reset", project_path, std::string(key), std::nullopt,
                std::nullopt, sequence)},
         std::nullopt);
  return true;
}

std::size_t PersistentRegister::Clear(const std::string_view project_path,
                                      const ProgramValues &program,
                                      const RegisterEditIdentity &edit) {
  auto rows = rows_;
  std::size_t removed = 0U;
  for (auto it = rows.begin(); it != rows.end();) {
    const auto *declaration = program.Find(it->first.second);
    if (it->first.first == project_path && declaration != nullptr &&
        Writable(declaration->access)) {
      it = rows.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  if (removed == 0U)
    return 0U;
  const std::uint64_t sequence = sequence_ + 1U;
  Change(std::move(rows), sequence,
         {Audit(edit, "clear", project_path, std::nullopt, std::nullopt,
                std::nullopt, sequence)},
         std::nullopt);
  return removed;
}

KeyValues PersistentRegister::ResetToInitial(const std::string_view project_path,
                                             const ProgramValues &program,
                                             const RegisterEditIdentity &edit) {
  KeyValues forgotten;
  auto rows = rows_;
  for (auto it = rows.begin(); it != rows.end();) {
    const auto *declaration = program.Find(it->first.second);
    if (it->first.first == project_path && declaration != nullptr &&
        declaration->persistence == KeyPersistence::kPersistent) {
      forgotten.emplace(it->first.second, it->second->value);
      it = rows.erase(it);
    } else {
      ++it;
    }
  }
  if (forgotten.empty())
    return forgotten;
  const std::uint64_t sequence = sequence_ + 1U;
  std::vector<CanonicalValue> audits;
  for (const auto &[key, value] : forgotten)
    audits.push_back(Audit(edit, "reset", project_path, key, std::nullopt,
                           "Reset to the initial value; was " +
                               json_text::PythonCompactAscii(value),
                           sequence));
  Change(std::move(rows), sequence, std::move(audits), std::nullopt);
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
  for (const auto &edit : *edits_) {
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
      {"edits", CanonicalValue(*state.edits)},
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

void PersistentRegister::Write(const std::stop_token stop) {
  // A state whose write failed: the next change, or the stop, writes the
  // latest state again (persistent_keys.py `_flush`).
  std::shared_ptr<const State> unwritten;
  for (;;) {
    std::shared_ptr<const State> state;
    bool last = false;
    {
      std::unique_lock lock(slot_mutex_);
      slot_ready_.wait(lock, stop, [this] { return latest_ != nullptr; });
      state = std::exchange(latest_, nullptr);
      if (state == nullptr && stop.stop_requested()) {
        state = std::exchange(unwritten, nullptr);
        last = true;
      }
    }
    if (state == nullptr)
      return;
    const std::string failure = WriteState(*state);
    if (failure.empty()) {
      unwritten.reset();
    } else {
      unwritten = state;
      log_.Line(core::LogSeverity::kError, codes::kPersistentKeyStorageUnavailable,
                "stored values could not be written (" + failure +
                    "); the next change or shutdown writes the latest state again");
    }
    if (last)
      return;
  }
}

}  // namespace manyforge::program_engine
