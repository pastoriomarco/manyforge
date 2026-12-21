#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

/// Per-value display budgets (the bounded entry of a value shown in History).
constexpr std::size_t kDisplayNodes = 512U;
constexpr std::size_t kDisplayDepth = 16U;
constexpr std::size_t kDisplayStringBytes = 2048U;
constexpr std::size_t kDisplayValueBytes = 16U * 1024U;

[[nodiscard]] TypedError WriteRefused(const ErrorReason reason, const std::string_view key) {
  link::ErrorDetailsBlackboardIn details;
  details.key = key;
  return TypedError::Encode(codes::kBlackboardWriteFailed, reason, details);
}

/// The value check's finding as the write's own problem.
[[nodiscard]] TypedError WriteRefused(const std::string_view key, const ValueProblem &refusal) {
  link::ValidationProblemIn problem;
  problem.path = refusal.path;
  problem.problem = refusal.problem;
  link::ErrorDetailsBlackboardIn details;
  details.key = key;
  details.problem = &problem;
  return TypedError::Encode(codes::kBlackboardWriteFailed, ErrorReason::value_refused, details);
}

/// A state text the key's mirrored value does not take.
[[nodiscard]] TypedError StateRefused(const ErrorReason reason, const std::string_view key,
                                      const std::string_view state) {
  link::ErrorDetailsBlackboardIn details;
  details.key = key;
  details.state = state;
  return TypedError::Encode(codes::kBlackboardWriteFailed, reason, details);
}

[[nodiscard]] bool Contains(const auto &values, const std::string_view value) {
  return std::find(values.begin(), values.end(), value) != values.end();
}

/// bounded_entry's traversal: nodes, depth, string size and total bytes.
[[nodiscard]] bool WithinDisplayBudget(const std::string &key,
                                       const CanonicalValue &value) {
  std::size_t nodes = 0U;
  std::function<bool(const CanonicalValue &, std::size_t)> walk =
      [&](const CanonicalValue &item, const std::size_t depth) {
        if (++nodes > kDisplayNodes || depth > kDisplayDepth)
          return false;
        if (item.is_string())
          return item.as_string().size() <= kDisplayStringBytes;
        if (item.is_array()) {
          for (const auto &element : item.as_array())
            if (!walk(element, depth + 1U))
              return false;
        } else if (item.is_object()) {
          for (const auto &[name, member] : item.as_object()) {
            if (++nodes > kDisplayNodes || name.size() > kDisplayStringBytes ||
                !walk(member, depth + 1U))
              return false;
          }
        }
        return true;
      };
  if (key.size() > kDisplayStringBytes || !walk(value, 1U))
    return false;
  const CanonicalValue entry(CanonicalValue::Object{{key, value}});
  return content_identity::canonical_json(entry).size() <= kDisplayValueBytes;
}

[[nodiscard]] std::optional<std::string_view> OptionalView(const std::optional<std::string> &text) {
  return text.has_value() ? std::optional<std::string_view>(*text) : std::nullopt;
}

[[nodiscard]] link::ErrorDetailsProgramNodeInputProblem InputProblem(const bool missing) {
  return missing ? link::ErrorDetailsProgramNodeInputProblem::missing
                 : link::ErrorDetailsProgramNodeInputProblem::invalid;
}

/// The finding `problem` on the value at `path` (an absent path leaves it
/// empty: the node's inputs as a whole). The finding views `path`: the
/// caller's text outlives the encode.
[[nodiscard]] link::ValidationProblemIn ProblemIn(const ProblemKind problem,
                                                  const std::optional<std::string_view> path) {
  link::ValidationProblemIn finding;
  if (path.has_value())
    finding.path = *path;
  finding.problem = problem;
  return finding;
}

/// The expression engine's finding, when it made one.
[[nodiscard]] link::ErrorDetailsProgramNodeDiagnosticIn DiagnosticIn(const expr::Diagnostic &diagnostic) {
  link::ErrorDetailsProgramNodeDiagnosticIn row;
  row.code = diagnostic.code;
  row.position = static_cast<std::uint64_t>(diagnostic.position);
  row.length = static_cast<std::uint64_t>(diagnostic.length);
  if (!diagnostic.name.empty())
    row.name = diagnostic.name;
  return row;
}

}  // namespace

bool PublishedKeyType(const std::string_view type) noexcept {
  return type == "bool" || type == "int64" || type == "float64" ||
         type == "string";
}

// ---------------------------------------------------------------------------
// Failures.
// ---------------------------------------------------------------------------

NodeFailure InputFailure(const ProblemKind problem, const bool missing,
                         const std::optional<std::string> &path,
                         const std::string_view source_kind,
                         const std::optional<std::string> &reference, const FrameRefusal *frame) {
  const link::ValidationProblemIn finding = ProblemIn(problem, path);
  link::HistNullableStringTextIn path_in;
  path_in.value = OptionalView(path);
  link::HistNullableStringIdentityIn reference_in;
  reference_in.value = OptionalView(reference);
  link::ErrorDetailsProgramNodeIn details;
  details.input_problem = InputProblem(missing);
  details.path = &path_in;
  details.source_kind = source_kind;
  details.source_reference = &reference_in;
  details.problem = &finding;
  if (frame != nullptr) {
    details.component_id = frame->component_id;
    details.input_reason = frame->ambiguous ? ErrorReason::reference_ambiguous : ErrorReason::frame_missing;
    details.reference_id = frame->frame_id;
    details.reference_type = link::ErrorDetailsPersistentKeyReferenceType::component_frame;
  }
  return TypedError::Encode(codes::kNodeInputUnavailable, details);
}

NodeFailure LimitFailure(const double value, const double limit, const std::optional<std::string> &path,
                         const std::string_view source_kind, const std::optional<std::string> &reference) {
  link::HistNullableStringTextIn path_in;
  path_in.value = OptionalView(path);
  link::HistNullableStringIdentityIn reference_in;
  reference_in.value = OptionalView(reference);
  link::ErrorDetailsProgramNodeIn details;
  details.input_problem = InputProblem(false);
  details.path = &path_in;
  details.source_kind = source_kind;
  details.source_reference = &reference_in;
  details.value = value;
  details.limit = limit;
  return TypedError::Encode(codes::kMotionValueAboveProgramLimit, details);
}

NodeFailure ExpressionInputFailure(const ExpressionFailure &expression,
                                   const std::optional<std::string> &path,
                                   const std::string_view source_kind,
                                   const std::optional<std::string> &reference) {
  link::HistNullableStringTextIn path_in;
  path_in.value = OptionalView(path);
  link::HistNullableStringIdentityIn reference_in;
  reference_in.value = OptionalView(reference);
  link::ErrorDetailsProgramNodeIn details;
  details.input_problem = InputProblem(expression.missing());
  details.path = &path_in;
  details.source_kind = source_kind;
  details.source_reference = &reference_in;
  std::optional<link::ErrorDetailsProgramNodeDiagnosticIn> row;
  if (expression.diagnostic.has_value()) {
    row = DiagnosticIn(*expression.diagnostic);
    details.diagnostic = &*row;
  }
  return TypedError::Encode(codes::kExpressionEvaluationFailed, details);
}

ExpressionFailure WithDependency(
    ExpressionFailure failure, const std::map<std::string, ExpressionFailure, std::less<>> &failures) {
  if (!failure.missing() || failure.diagnostic->name.rfind("key.", 0U) != 0U)
    return failure;
  const auto dependency = failures.find(failure.diagnostic->name.substr(4U));
  if (dependency == failures.end())
    return failure;
  // The dependency's own cause; one that names nothing is named by the key
  // the expression read that could not be computed (0.4.2: "key.<name>
  // could not be computed: ...").
  ExpressionFailure reported{dependency->second.diagnostic, std::nullopt};
  if (reported.diagnostic.has_value() && reported.diagnostic->name.empty())
    reported.diagnostic->name = failure.diagnostic->name;
  return reported;
}

NodeFailure ReadFailureOf(const ReadFailure &failure) {
  if (failure.problem == ReadProblem::kExpression && failure.expression.has_value()) {
    link::ErrorDetailsProgramNodeIn details;
    details.key = failure.key;
    std::optional<link::ErrorDetailsProgramNodeDiagnosticIn> row;
    if (failure.expression->diagnostic.has_value()) {
      row = DiagnosticIn(*failure.expression->diagnostic);
      details.diagnostic = &*row;
    }
    return TypedError::Encode(codes::kExpressionEvaluationFailed, details);
  }
  const auto kind = failure.problem == ReadProblem::kNotReadable
                        ? ProblemKind::not_allowed
                        : failure.problem == ReadProblem::kUndeclared ? ProblemKind::unknown_reference
                                                                      : ProblemKind::missing;
  const link::ValidationProblemIn finding = ProblemIn(kind, failure.key);
  link::ErrorDetailsBlackboardIn details;
  details.key = failure.key;
  details.problem = &finding;
  return TypedError::Encode(codes::kBlackboardReadFailed, details);
}

// ---------------------------------------------------------------------------
// Open.
// ---------------------------------------------------------------------------

ValueStore::ValueStore(std::shared_ptr<const ProgramValues> program,
                       const std::optional<RunId> run,
                       PersistentValues *persistent, RunEventSink *events,
                       OwnerFrameSender *frames)
    : program_(std::move(program)),
      program_run_id_(run),
      persistent_(persistent),
      events_(events),
      frames_(frames) {
  for (const auto &computed : program_->computed_order())
    for (const auto &stored : program_->StoredInputs(computed))
      dependents_[stored].insert(computed);
  for (const auto &[key, declaration] : program_->keys())
    if (!declaration.expression.has_value())
      text_sizes_.emplace(key, std::nullopt);
}

std::variant<std::unique_ptr<ValueStore>, TypedError> ValueStore::Open(
    std::shared_ptr<const ProgramValues> program,
    const std::optional<RunId> program_run_id, PersistentValues *persistent,
    const KeyValues &restored, RunEventSink *events, OwnerFrameSender *frames) {
  bool any_persistent = false;
  for (const auto &[key, declaration] : program->keys()) {
    static_cast<void>(key);
    any_persistent =
        any_persistent || declaration.persistence == KeyPersistence::kPersistent;
  }
  if (any_persistent && persistent == nullptr)
    return TypedError::Make(codes::kPersistentKeyRegisterUnavailable);
  for (const auto &[key, value] : restored) {
    static_cast<void>(value);
    const auto *declaration = program->Find(key);
    if (declaration == nullptr || declaration->persistence != KeyPersistence::kPersistent) {
      link::ErrorDetailsPersistentKeyIn details;
      details.key = key;
      return TypedError::Encode(codes::kPersistentKeyValueInvalid, ErrorReason::restored_not_persistent, details);
    }
  }
  std::unique_ptr<ValueStore> store(
      new ValueStore(program, program_run_id, persistent, events, frames));
  // Starting values are loaded, not written: access rules govern node and
  // operator writes, so a `read` key still gets its value.
  for (const auto &[key, declaration] : program->keys()) {
    if (declaration.expression.has_value())
      continue;  // Computed keys are never stored.
    const auto found = restored.find(key);
    if (found != restored.end()) {
      auto refusal = program->Check(declaration, found->second, key, ValueProvenance::kAuthored);
      if (!refusal.has_value()) {
        store->Load(declaration, found->second, "persistent_register");
        continue;
      }
      // The committed Program refuses the stored value: dropped with a
      // notice, and the key starts as if nothing were stored.
      const link::ValidationProblemIn problem = ProblemIn(refusal->problem, refusal->path);
      link::ErrorDetailsPersistentKeyIn details;
      details.key = key;
      details.problem = &problem;
      persistent->Drop(declaration, "value_invalid",
                       TypedError::Encode(codes::kPersistentKeyValueInvalid, details));
    }
    if (declaration.initial.has_value()) {
      if (auto refusal = program->Check(declaration, *declaration.initial, key, ValueProvenance::kAuthored)) {
        const link::ValidationProblemIn problem = ProblemIn(refusal->problem, refusal->path);
        link::ErrorDetailsProgramNodeIn details;
        details.key = key;
        details.problem = &problem;
        return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::initial_value_invalid,
                                  details);
      }
      if (auto refusal = program->CheckCapacity(declaration, *declaration.initial))
        return std::move(*refusal);
      store->Load(declaration, *declaration.initial, "initial");
    }
  }
  return store;
}

void ValueStore::Load(const KeyDeclaration &declaration, CanonicalValue value,
                      const std::string_view source) {
  WriteOrigin origin;
  origin.value_source = std::string(source);
  origin.program_run_id = program_run_id_;
  NoteText(declaration.key, value);
  values_[declaration.key] = ValueRecord{std::move(value), std::move(origin)};
}

void ValueStore::NoteText(const std::string_view key, const CanonicalValue &value) {
  if (const auto bytes = LargestTextBytes(value))
    NoteBytes(key, *bytes);
}

void ValueStore::NoteBytes(const std::string_view key, const std::size_t bytes) {
  if (const auto slot = text_sizes_.find(key); slot != text_sizes_.end())
    if (!slot->second.has_value() || bytes > *slot->second)
      slot->second = bytes;
}

std::vector<ValueStore::KeyTextSize> ValueStore::TextSizes() const {
  std::vector<KeyTextSize> sizes;
  for (const auto &[key, bytes] : text_sizes_)
    if (bytes.has_value())
      sizes.push_back({key, *bytes});
  return sizes;
}

// ---------------------------------------------------------------------------
// Reads.
// ---------------------------------------------------------------------------

std::variant<const KeyDeclaration *, ReadFailure> ValueStore::Readable(
    const std::string_view key) const {
  const auto *declaration = program_->Find(key);
  if (declaration == nullptr)
    return ReadFailure{ReadProblem::kUndeclared, std::string(key), std::nullopt};
  if (!program_engine::Readable(declaration->access))
    return ReadFailure{ReadProblem::kNotReadable, std::string(key), std::nullopt};
  return declaration;
}

void ValueStore::EvaluateComputed(
    const std::set<std::string, std::less<>> &keys, const HostOverlay *overlay,
    KeyValues &results,
    std::map<std::string, ExpressionFailure, std::less<>> &failures) const {
  // `_evaluate_computed_locked`: the computed keys needed, dependencies
  // first, from one view. A failing one is left out of the results, so an
  // expression that never reads it still evaluates.
  std::set<std::string, std::less<>> needed;
  std::vector<std::string> pending;
  for (const auto &key : keys)
    if (program_->Computed(key) != nullptr)
      pending.push_back(key);
  while (!pending.empty()) {
    std::string key = std::move(pending.back());
    pending.pop_back();
    if (!needed.insert(key).second)
      continue;
    for (const auto &name : ProgramValues::KeyReferences(*program_->Computed(key)))
      if (program_->Computed(name) != nullptr)
        pending.push_back(name);
  }
  for (const auto &key : program_->computed_order()) {
    if (needed.count(key) == 0U)
      continue;
    const auto &checked = *program_->Computed(key);
    KeyValues inputs;
    for (const auto &name : ProgramValues::KeyReferences(checked)) {
      if (const auto computed = results.find(name); computed != results.end()) {
        inputs.emplace(name, computed->second);
        continue;
      }
      if (overlay != nullptr) {
        if (const CanonicalValue *value = HostValue(name, *overlay); value != nullptr)
          inputs.emplace(name, *value);
        continue;
      }
      if (const auto stored = values_.find(name); stored != values_.end())
        inputs.emplace(name, stored->second.value);
    }
    auto evaluated = program_->Evaluate(checked, inputs);
    if (auto *value = std::get_if<CanonicalValue>(&evaluated)) {
      results.emplace(key, std::move(*value));
      continue;
    }
    ExpressionFailure failure =
        WithDependency(std::get<ExpressionFailure>(std::move(evaluated)), failures);
    failure.computed_key = key;
    failures.emplace(key, std::move(failure));
  }
}

std::optional<ReadFailure> ValueStore::CheckReadable(
    const std::string_view key) const {
  auto readable = Readable(key);
  if (auto *failure = std::get_if<ReadFailure>(&readable))
    return std::move(*failure);
  return std::nullopt;
}

std::variant<CanonicalValue, ReadFailure> ValueStore::Read(
    const std::string_view key) const {
  auto readable = Readable(key);
  if (auto *failure = std::get_if<ReadFailure>(&readable))
    return std::move(*failure);
  const auto *declaration = std::get<const KeyDeclaration *>(readable);
  if (declaration->expression.has_value()) {
    KeyValues results;
    std::map<std::string, ExpressionFailure, std::less<>> failures;
    EvaluateComputed({declaration->key}, nullptr, results, failures);
    if (const auto failed = failures.find(key); failed != failures.end())
      return ReadFailure{ReadProblem::kExpression, std::string(key), failed->second};
    return results.at(declaration->key);
  }
  const auto found = values_.find(key);
  if (found == values_.end())
    return ReadFailure{ReadProblem::kNoValue, std::string(key), std::nullopt};
  return found->second.value;
}

const ValueRecord *ValueStore::Record(const std::string_view key) const {
  const auto found = values_.find(key);
  return found == values_.end() ? nullptr : &found->second;
}

std::variant<ValueSnapshot, ReadFailure> ValueStore::Snapshot(
    const std::set<std::string, std::less<>> &keys,
    const std::set<std::string, std::less<>> &optional) const {
  std::set<std::string, std::less<>> all = keys;
  all.insert(optional.begin(), optional.end());
  for (const auto &key : all) {
    auto readable = Readable(key);
    if (auto *failure = std::get_if<ReadFailure>(&readable))
      return std::move(*failure);
  }
  ValueSnapshot snapshot;
  KeyValues computed;
  std::map<std::string, ExpressionFailure, std::less<>> failures;
  EvaluateComputed(all, nullptr, computed, failures);
  for (const auto &key : keys) {
    if (const auto failed = failures.find(key); failed != failures.end())
      return ReadFailure{ReadProblem::kExpression, key, failed->second};
  }
  for (const auto &key : keys) {
    if (values_.count(key) == 0U && computed.count(key) == 0U)
      return ReadFailure{ReadProblem::kNoValue, key, std::nullopt};
  }
  for (const auto &key : all) {
    if (const auto stored = values_.find(key); stored != values_.end())
      snapshot.values.emplace(key, stored->second.value);
    else if (const auto value = computed.find(key); value != computed.end())
      snapshot.values.emplace(key, value->second);
  }
  for (auto &[key, failure] : failures)
    if (optional.count(key) != 0U)
      snapshot.failures.emplace(key, std::move(failure));
  return snapshot;
}

std::vector<CurrentValueRow> ValueStore::CurrentValues() const {
  std::set<std::string, std::less<>> computed_keys;
  for (const auto &key : program_->computed_order())
    computed_keys.insert(key);
  KeyValues computed;
  std::map<std::string, ExpressionFailure, std::less<>> failures;
  EvaluateComputed(computed_keys, nullptr, computed, failures);
  std::vector<CurrentValueRow> rows;
  rows.reserve(program_->keys().size());
  for (const auto &[key, declaration] : program_->keys()) {
    CurrentValueRow row{key, declaration.type, "no_value", std::nullopt};
    const CanonicalValue *value = nullptr;
    if (declaration.expression.has_value()) {
      if (const auto found = computed.find(key); found != computed.end())
        value = &found->second;
    } else if (const auto found = values_.find(key); found != values_.end()) {
      value = &found->second.value;
    }
    if (value != nullptr) {
      if (WithinDisplayBudget(key, *value)) {
        row.value_state = "value";
        row.value = *value;
      } else {
        row.value_state = "omitted";
      }
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

// ---------------------------------------------------------------------------
// Publication.
// ---------------------------------------------------------------------------

bool ValueStore::Published(const std::string_view key) const {
  if (publisher_ == nullptr)
    return false;
  if (published_.count(key) != 0U && program_->Computed(key) == nullptr)
    return true;
  const auto readers = dependents_.find(key);
  if (readers == dependents_.end())
    return false;
  return std::any_of(readers->second.begin(), readers->second.end(),
                     [this](const std::string &computed) {
                       return published_.count(computed) != 0U;
                     });
}

const CanonicalValue *ValueStore::HostValue(const std::string_view key,
                                            const HostOverlay &overlay) const {
  for (auto edit = overlay.rbegin(); edit != overlay.rend(); ++edit)
    if (edit->key == key)
      return edit->value;
  for (auto pending = pending_.rbegin(); pending != pending_.rend(); ++pending)
    for (auto write = pending->second.rbegin(); write != pending->second.rend(); ++write)
      if (write->key == key)
        return write->value.has_value() ? &*write->value : nullptr;
  const auto stored = values_.find(key);
  return stored == values_.end() ? nullptr : &stored->second.value;
}

std::vector<PublishedChange> ValueStore::PublishedChanges(
    const std::set<std::string, std::less<>> &changed, const HostOverlay &after) {
  std::vector<PublishedChange> changes;
  if (publisher_ == nullptr)
    return changes;
  std::set<std::string, std::less<>> dependents;
  for (const auto &key : changed) {
    const auto *declaration = program_->Find(key);
    if (published_.count(key) != 0U && declaration != nullptr) {
      const CanonicalValue *old_value = HostValue(key, {});
      const CanonicalValue *new_value = HostValue(key, after);
      const bool was = old_value != nullptr;
      const bool is = new_value != nullptr;
      if (was != is || (is && !(*old_value == *new_value)))
        changes.push_back(PublishedChange{
            key, declaration->type,
            is ? std::optional<CanonicalValue>(*new_value) : std::nullopt});
    }
    if (const auto readers = dependents_.find(key); readers != dependents_.end())
      for (const auto &computed : readers->second)
        if (published_.count(computed) != 0U)
          dependents.insert(computed);
  }
  PublishedComputed(dependents, after, changes);
  return changes;
}

void ValueStore::PublishedComputed(const std::set<std::string, std::less<>> &dependents,
                                   const HostOverlay &after, std::vector<PublishedChange> &changes) {
  if (dependents.empty())
    return;
  KeyValues results;
  std::map<std::string, ExpressionFailure, std::less<>> failures;
  EvaluateComputed(dependents, &after, results, failures);
  for (const auto &computed : dependents) {
    const auto found = results.find(computed);
    std::optional<CanonicalValue> value;
    if (found != results.end())
      value = found->second;
    auto &last = published_computed_[computed];
    if (last == value)
      continue;  // Reported only when its value actually changes.
    last = value;
    changes.push_back(
        PublishedChange{computed, program_->Find(computed)->type, std::move(value)});
  }
}

void ValueStore::SendLevel() {
  if (level_in_flight_ || level_changed_.empty() || publisher_ == nullptr)
    return;
  std::set<std::string, std::less<>> changed;
  changed.swap(level_changed_);
  if (!publisher_->capturing())
    return;  // the source's baseline carries the values now
  // The latest values; CaptureLevel keeps the rows that differ from the
  // last published ones.
  std::vector<PublishedChange> changes;
  std::set<std::string, std::less<>> dependents;
  for (const auto &key : changed) {
    if (published_.count(key) != 0U) {
      const auto stored = values_.find(key);
      changes.push_back(PublishedChange{key, program_->Find(key)->type,
                                        stored != values_.end() ? std::optional<CanonicalValue>(stored->second.value)
                                                                : std::nullopt});
    }
    if (const auto readers = dependents_.find(key); readers != dependents_.end())
      for (const auto &computed : readers->second)
        if (published_.count(computed) != 0U)
          dependents.insert(computed);
  }
  PublishedComputed(dependents, {}, changes);
  auto frames = publisher_->CaptureLevel(changes);
  level_in_flight_ = !frames.empty() && frames.front().level;
  SendOwnerFrames(std::move(frames), nullptr);
}

void ValueStore::LevelAnswered() {
  level_in_flight_ = false;
  SendLevel();
}

std::vector<PublishedChange> ValueStore::Baseline() {
  const HostOverlay view;
  KeyValues computed;
  std::map<std::string, ExpressionFailure, std::less<>> failures;
  std::set<std::string, std::less<>> computed_keys;
  for (const auto &key : published_)
    if (program_->Computed(key) != nullptr)
      computed_keys.insert(key);
  EvaluateComputed(computed_keys, &view, computed, failures);
  std::vector<PublishedChange> rows;
  for (const auto &key : published_) {
    std::optional<CanonicalValue> value;
    if (program_->Computed(key) != nullptr) {
      if (const auto found = computed.find(key); found != computed.end())
        value = found->second;
      published_computed_[key] = value;
    } else if (const CanonicalValue *found = HostValue(key, view); found != nullptr) {
      value = *found;
    }
    rows.push_back(PublishedChange{key, program_->Find(key)->type, std::move(value)});
  }
  return rows;
}

void ValueStore::SendOwnerFrames(std::vector<PublicationFrame> frames,
                                 std::vector<std::uint64_t> *sequences) {
  for (auto &frame : frames) {
    if (sequences != nullptr && frame.kind != link::ProgramBlackboardPublicationBody::lost)
      sequences->push_back(frame.sequence);
    if (frames_ != nullptr && publisher_ != nullptr)
      frames_->SendFrame(*publisher_, std::move(frame));
  }
}

std::optional<TypedError> ValueStore::Subscribe(
    const std::set<std::string, std::less<>> &keys, ValuePublisher &publisher) {
  if (publisher_ != nullptr) {
    // No details: every member of the code's arm is omittable.
    return TypedError::Encode(codes::kProgramCaptureResolutionFailed,
                              ErrorReason::published_keys_fixed, link::ErrorDetailsProgramNodeIn{});
  }
  for (const auto &key : keys) {
    const auto *declaration = program_->Find(key);
    if (declaration == nullptr || !PublishedKeyType(declaration->type)) {
      const ProblemKind kind =
          declaration == nullptr ? ProblemKind::unknown_reference : ProblemKind::unsupported;
      const link::ValidationProblemIn problem = ProblemIn(kind, key);
      link::ErrorDetailsProgramNodeIn details;
      details.key = key;
      details.problem = &problem;
      return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::not_publishable, details);
    }
  }
  published_ = keys;
  publisher_ = &publisher;
  SendOwnerFrames(publisher.Start(Baseline()), nullptr);
  return std::nullopt;
}

void ValueStore::SourceReady() {
  if (publisher_ == nullptr || !publisher_->pending())
    return;
  SendOwnerFrames(publisher_->SourceReady(Baseline()), nullptr);
}

// ---------------------------------------------------------------------------
// Node writes.
// ---------------------------------------------------------------------------

std::vector<PersistentValueEdit> ValueStore::PersistentEdits(const std::vector<KeyWrite> &writes) const {
  std::vector<PersistentValueEdit> edits;
  for (const auto &write : writes) {
    const auto *declaration = program_->Find(write.key);
    if (declaration->persistence == KeyPersistence::kPersistent)
      edits.push_back({declaration, write.value.has_value() ? &*write.value : nullptr});
  }
  return edits;
}

bool ValueStore::PublishesResultOf(const std::string_view key) const {
  if (published_.contains(key)) return true;
  const auto readers = dependents_.find(key);
  return readers != dependents_.end() &&
      std::any_of(readers->second.begin(), readers->second.end(), [&](const auto &computed) {
        return published_.contains(computed);
      });
}

std::variant<PreparedWrite, NodeFailure> ValueStore::PrepareResultWrite(
    std::vector<KeyWrite> writes, WriteOrigin origin) {
  const bool exchange = origin.node_id == "data.exchange";
  std::set<std::string, std::less<>> changed;
  for (const auto &write : writes) {
    const auto *declaration = program_->Find(write.key);
    if (declaration == nullptr)
      return NodeFailure(WriteRefused(ErrorReason::key_undeclared, write.key));
    if (declaration->expression.has_value())
      return NodeFailure(WriteRefused(ErrorReason::key_computed, write.key));
    const bool own_outcome =
        IsNodeOutcomeKey(write.key) && origin.node_instance_id.has_value() &&
        write.key == NodeOutcomeKey(*origin.node_instance_id);
    if (own_outcome) {
      if (!write.value.has_value() || !write.value->is_string() ||
          !Contains(kNodeEndedOutcomes, write.value->as_string()))
        return NodeFailure(WriteRefused(ErrorReason::not_node_outcome, write.key));
    } else if (!Writable(declaration->access)) {
      return NodeFailure(WriteRefused(ErrorReason::key_not_writable, write.key));
    }
    if (write.value.has_value()) {
      // A node's result may name an object created at runtime (OD-650 (1)).
      if (auto refusal = program_->Check(*declaration, *write.value, write.key, ValueProvenance::kRuntime))
        return NodeFailure(WriteRefused(write.key, *refusal));
      if (auto refusal = program_->CheckCapacity(*declaration, *write.value))
        return NodeFailure(std::move(*refusal));
      if (!exchange && declaration->persistence == KeyPersistence::kPersistent)
        if (auto refusal = persistent_->CheckStorable(*declaration, *write.value))
          return NodeFailure(std::move(*refusal));
    }
    changed.insert(write.key);
  }
  if (exchange) {
    const auto edits = PersistentEdits(writes);
    if (!edits.empty())
      if (auto refusal = persistent_->CheckBatch(edits))
        return NodeFailure(std::move(*refusal));
  }
  PreparedWrite prepared;
  prepared.origin = std::move(origin);
  prepared.write_id = next_write_++;
  HostOverlay after;
  if (publisher_ != nullptr) {
    after.reserve(writes.size());
    for (const auto &write : writes)
      after.push_back(HostEdit{write.key, write.value.has_value() ? &*write.value : nullptr});
  }
  if (publisher_ != nullptr && publisher_->capturing()) {
    auto changes = PublishedChanges(changed, after);
    if (!changes.empty()) {
      auto frames = publisher_->CaptureUpdate(changes);
      for (auto &frame : frames) {
        if (frame.kind == link::ProgramBlackboardPublicationBody::lost)
          SendOwnerFrames({std::move(frame)}, nullptr);
        else
          prepared.frame = std::move(frame);
      }
      if (prepared.frame.has_value())
        pending_[prepared.write_id] = writes;
    }
  } else if (publisher_ != nullptr) {
    // The source does not exist yet: its rows follow, the write only commits.
    auto changes = PublishedChanges(changed, after);
    if (!changes.empty())
      SendOwnerFrames(publisher_->CaptureUpdate(changes), nullptr);
  }
  prepared.writes = std::move(writes);
  return prepared;
}

std::optional<NodeFailure> ValueStore::CommitAtResult(PreparedWrite write, bool *changed_values) {
  pending_.erase(write.write_id);
  if (changed_values != nullptr)
    *changed_values = false;
  const auto commit_refused = [&](TypedError refusal) -> NodeFailure {
    // The host may already have admitted values the register refused.
    if (write.frame.has_value() && publisher_ != nullptr)
      SendOwnerFrames(publisher_->Fail(refusal), nullptr);
    return refusal;
  };
  if (write.origin.node_id == "data.exchange") {
    const auto edits = PersistentEdits(write.writes);
    if (!edits.empty())
      if (auto refusal = persistent_->CommitBatch(edits, write.origin))
        return commit_refused(std::move(*refusal));
  } else {
    // A persistent value is committed before it becomes visible, so a failed
    // commit leaves the previous value in place.
    for (const auto &item : write.writes) {
      const auto *declaration = program_->Find(item.key);
      if (declaration->persistence != KeyPersistence::kPersistent)
        continue;
      if (!item.value.has_value()) {
        if (auto refusal = persistent_->Forget(*declaration, write.origin))
          return NodeFailure(std::move(*refusal));
      } else {
        const auto current = values_.find(item.key);
        if (current != values_.end() && current->second.value == *item.value)
          continue;
        if (auto refusal = persistent_->Commit(*declaration, *item.value, write.origin))
          return commit_refused(std::move(*refusal));
      }
    }
  }
  std::set<std::string, std::less<>> changed;
  for (auto &item : write.writes) {
    changed.insert(item.key);
    if (changed_values != nullptr && !*changed_values) {
      const auto current = values_.find(item.key);
      *changed_values = item.value.has_value()
                            ? current == values_.end() || !(current->second.value == *item.value)
                            : current != values_.end();
    }
    if (item.value.has_value()) {
      NoteText(item.key, *item.value);
      values_[item.key] = ValueRecord{std::move(*item.value), write.origin};
    } else {
      values_.erase(item.key);
    }
  }
  Changed(changed);
  return std::nullopt;
}

void ValueStore::Abandon(const PreparedWrite &write) {
  if (pending_.erase(write.write_id) != 0U && publisher_ != nullptr &&
      write.frame.has_value()) {
    // Its frame was never sent: the host's sequence would have a gap, which
    // is source loss (bbkey_publication.py `_send` failing).
    SendOwnerFrames(publisher_->Fail(TypedError::Make(codes::kProgramBbkeyPublicationFailed,
                                                      ErrorReason::publication_not_sent)),
                    nullptr);
  }
}

// ---------------------------------------------------------------------------
// Inputs.
// ---------------------------------------------------------------------------

InputWrite ValueStore::CommitInput(const KeyDeclaration &declaration,
                                   std::optional<CanonicalValue> value,
                                   WriteOrigin origin) {
  std::vector<CommittedInput> inputs;
  inputs.push_back(CommittedInput{&declaration, std::move(value), std::move(origin), false});
  return CommitInputs(std::move(inputs));
}

InputWrite ValueStore::CommitInputs(std::vector<CommittedInput> inputs) {
  InputWrite input;
  std::set<std::string, std::less<>> changed;
  for (const auto &committed : inputs)
    changed.insert(committed.declaration->key);
  if (publisher_ != nullptr) {
    // One update for every key of the write (OD-494 (4)); only the changed
    // keys are looked at (F3).
    HostOverlay after;
    after.reserve(inputs.size());
    for (const auto &committed : inputs)
      after.push_back(HostEdit{committed.declaration->key,
                               committed.value.has_value() ? &*committed.value : nullptr});
    auto changes = PublishedChanges(changed, after);
    if (!changes.empty())
      SendOwnerFrames(publisher_->CaptureUpdate(changes), &input.sequences);
  }
  for (auto &committed : inputs) {
    if (committed.value.has_value()) {
      NoteText(committed.declaration->key, *committed.value);
      values_[committed.declaration->key] =
          ValueRecord{std::move(*committed.value), std::move(committed.origin)};
    } else {
      values_.erase(committed.declaration->key);
    }
  }
  Changed(changed);
  return input;
}

std::variant<InputWrite, TypedError> ValueStore::WriteInput(
    const std::string_view key, CanonicalValue value, WriteOrigin origin) {
  std::vector<InputEdit> edits;
  edits.push_back(InputEdit{std::string(key), std::move(value)});
  return WriteInputs(std::move(edits), origin);
}

std::variant<InputWrite, TypedError> ValueStore::ResetToInitial(
    const std::string_view key, WriteOrigin origin) {
  std::vector<InputEdit> edits;
  edits.push_back(InputEdit{std::string(key), std::nullopt});
  return WriteInputs(std::move(edits), origin);
}

std::variant<InputWrite, TypedError> ValueStore::WriteInputs(
    std::vector<InputEdit> edits, const WriteOrigin &origin) {
  // Every edit is checked before anything changes.
  std::vector<CommittedInput> inputs;
  inputs.reserve(edits.size());
  for (auto &edit : edits) {
    const std::string_view key = edit.key;
    const auto *declaration = program_->Find(key);
    if (declaration == nullptr)
      return WriteRefused(ErrorReason::key_undeclared, key);
    if (edit.value.has_value()) {
      if (declaration->expression.has_value())
        return WriteRefused(ErrorReason::key_computed, key);
      if (!Writable(declaration->access))
        return WriteRefused(ErrorReason::key_not_writable, key);
      if (auto refusal = program_->Check(*declaration, *edit.value, key, ValueProvenance::kAuthored))
        return WriteRefused(key, *refusal);
      if (auto refusal = program_->CheckCapacity(*declaration, *edit.value))
        return std::move(*refusal);
      inputs.push_back(CommittedInput{declaration, std::move(edit.value), origin, false});
    } else {
      if (declaration->persistence != KeyPersistence::kPersistent)
        return WriteRefused(ErrorReason::key_not_persistent, key);
      if (!Writable(declaration->access))
        return WriteRefused(ErrorReason::key_not_writable, key);
      // A Reset starts again from `initial:` (or empty).
      CommittedInput reset{declaration, declaration->initial, origin, true};
      reset.origin.value_source = "initial";
      inputs.push_back(std::move(reset));
    }
  }
  // The stored rows change before the visible values: a refused row leaves
  // the values intact.
  for (const auto &input : inputs) {
    const KeyDeclaration &declaration = *input.declaration;
    if (declaration.persistence != KeyPersistence::kPersistent)
      continue;
    // The register's audit names the caller's origin (a Reset's too).
    if (input.reset) {
      if (auto refusal = persistent_->Forget(declaration, origin))
        return std::move(*refusal);
      continue;
    }
    const auto current = values_.find(declaration.key);
    if (current == values_.end() || !(current->second.value == *input.value)) {
      if (auto refusal = persistent_->Commit(declaration, *input.value, origin))
        return std::move(*refusal);
    }
  }
  return CommitInputs(std::move(inputs));
}

std::variant<InputWrite, TypedError> ValueStore::ResetNodeOutcome(
    const std::string_view node_instance_id) {
  const std::string key = NodeOutcomeKey(node_instance_id);
  const auto *declaration = program_->Find(key);
  // reset_node_outcome raised: only motion nodes call it, and each has its
  // key; a missing one is a defect to debug, never ignored.
  if (declaration == nullptr) return WriteRefused(ErrorReason::key_undeclared, key);
  const auto current = values_.find(key);
  if (current != values_.end() && current->second.value.is_string() &&
      current->second.value.as_string() == kNodeOutcomeNone)
    return InputWrite{};
  WriteOrigin origin;
  origin.value_source = "initial";
  origin.program_run_id = program_run_id_;
  origin.node_instance_id = std::string(node_instance_id);
  return CommitInput(*declaration, CanonicalValue(std::string(kNodeOutcomeNone)),
                     std::move(origin));
}

std::variant<InputWrite, TypedError> ValueStore::WriteInterruptState(
    const std::string_view rule_id, const std::optional<std::string> &state,
    bool &declared) {
  const std::string key = InterruptStateKey(rule_id);
  const auto *declaration = program_->Find(key);
  declared = declaration != nullptr;
  if (!declared)
    return InputWrite{};  // Only the Applied global rules are declared.
  if (state.has_value() && !Contains(kInterruptStateValues, *state))
    return StateRefused(ErrorReason::interrupt_state_invalid, key, *state);
  const auto current = values_.find(key);
  if (!state.has_value()) {
    if (current == values_.end())
      return InputWrite{};
    return CommitInput(*declaration, std::nullopt,
                       WriteOrigin{"interrupt_state_mirror", program_run_id_,
                                   std::nullopt, std::nullopt, std::nullopt,
                                   std::nullopt, std::nullopt});
  }
  if (current != values_.end() && current->second.value.is_string() &&
      current->second.value.as_string() == *state)
    return InputWrite{};
  return CommitInput(*declaration, CanonicalValue(*state),
                     WriteOrigin{"interrupt_state_mirror", program_run_id_,
                                 std::nullopt, std::nullopt, std::nullopt,
                                 std::nullopt, std::nullopt});
}

std::variant<InputWrite, TypedError> ValueStore::WriteMotionGroupStates(
    const std::span<const MotionGroupWrite> states) {
  std::vector<std::pair<const KeyDeclaration *, std::string_view>> checked;
  checked.reserve(states.size());
  for (const MotionGroupWrite &write : states) {
    const std::string key = MotionGroupStateKey(write.group);
    const auto *declaration = program_->Find(key);
    if (declaration == nullptr)
      return WriteRefused(ErrorReason::key_undeclared, key);
    if (!Contains(kMotionGroupStateValues, write.state))
      return StateRefused(ErrorReason::group_state_invalid, key, write.state);
    checked.emplace_back(declaration, write.state);
  }
  std::set<std::string, std::less<>> changed;
  for (const auto &[declaration, state] : checked) {
    const auto current = values_.find(declaration->key);
    if (current != values_.end() && current->second.value.is_string() &&
        current->second.value.as_string() == state)
      continue;
    NoteBytes(declaration->key, state.size());
    values_[declaration->key] =
        ValueRecord{CanonicalValue(std::string(state)),
                    WriteOrigin{"program_run_owner", program_run_id_, std::nullopt, std::nullopt,
                                std::nullopt, std::nullopt, std::nullopt}};
    changed.insert(declaration->key);
  }
  if (changed.empty())
    return InputWrite{};
  level_changed_.insert(changed.begin(), changed.end());
  SendLevel();
  Changed(changed);
  return InputWrite{};
}

std::variant<InputWrite, TypedError> ValueStore::WriteActiveTcp(
    const std::string_view component_id, const std::string_view command_target_id,
    const link::TcpEntryReference *const typed, bool &declared) {
  const std::string key = ActiveTcpKey(component_id, command_target_id);
  const auto *declaration = program_->Find(key);
  declared = declaration != nullptr;
  if (!declared)
    return InputWrite{};  // A target this Program does not declare.
  const WriteOrigin origin{"active_tcp_mirror", program_run_id_, std::nullopt,
                           std::nullopt, std::nullopt, std::nullopt, std::nullopt};
  const auto current = values_.find(key);
  if (typed == nullptr) {
    if (current == values_.end())
      return InputWrite{};
    return CommitInput(*declaration, std::nullopt, origin);
  }
  // The Program value of the entry (the Active TCP key's declared shape).
  using Object = CanonicalValue::Object;
  const std::optional<CanonicalValue> entry = CanonicalValue(Object{
      {"frame", CanonicalValue(Object{{"component_id", CanonicalValue(typed->frame()->component_id()->str())},
                                      {"frame_id", CanonicalValue(typed->frame()->frame_id()->str())}})},
      {"target", CanonicalValue(Object{{"command_target_id", CanonicalValue(typed->target()->command_target_id()->str())},
                                       {"component_id", CanonicalValue(typed->target()->component_id()->str())}})}});
  if (auto refusal = program_->Check(*declaration, *entry, key, ValueProvenance::kRuntime))
    return WriteRefused(key, *refusal);
  if (auto refusal = program_->CheckCapacity(*declaration, *entry))
    return std::move(*refusal);
  if (current != values_.end() && current->second.value == *entry)
    return InputWrite{};
  return CommitInput(*declaration, *entry, origin);
}

std::variant<InputWrite, TypedError> ValueStore::WriteIoAnomaly(
    const std::string_view component_id, const std::int64_t output_overwritten,
    const std::int64_t wrong_io_seq_number, const std::int64_t output_externally_set, bool &declared) {
  declared = false;
  const WriteOrigin origin{"io_anomaly_mirror", program_run_id_, std::nullopt,
                           std::nullopt, std::nullopt, std::nullopt, std::nullopt};
  std::vector<CommittedInput> inputs;
  const auto write = [&](const std::string_view name, const CanonicalValue &value) {
    const std::string key = IoAnomalyKey(component_id, name);
    const auto *declaration = program_->Find(key);
    if (declaration == nullptr)
      return;
    declared = true;
    const auto current = values_.find(key);
    if (current != values_.end() && current->second.value == value)
      return;
    inputs.push_back(CommittedInput{declaration, value, origin, false});
  };
  write(kIoAnomalyCounters[0], CanonicalValue(static_cast<double>(output_overwritten)));
  write(kIoAnomalyCounters[1], CanonicalValue(static_cast<double>(wrong_io_seq_number)));
  write(kIoAnomalyCounters[2], CanonicalValue(static_cast<double>(output_externally_set)));
  // One write and one publication for the device's changed keys.
  if (inputs.empty())
    return InputWrite{};
  return CommitInputs(std::move(inputs));
}

// ---------------------------------------------------------------------------
// Waits on values (D8).
// ---------------------------------------------------------------------------

std::variant<ValueWatchId, ReadFailure> ValueStore::Watch(
    const std::string_view key, ValueCondition condition) {
  auto readable = Readable(key);
  if (auto *failure = std::get_if<ReadFailure>(&readable))
    return std::move(*failure);
  const ValueWatchId id = next_watch_++;
  auto &watch = watches_[id];
  watch.key = std::string(key);
  watch.condition = std::move(condition);
  watchers_[watch.key].insert(id);
  Evaluate(id, watch);
  return id;
}

void ValueStore::Unwatch(const ValueWatchId id) {
  const auto found = watches_.find(id);
  if (found == watches_.end())
    return;
  const auto watchers = watchers_.find(found->second.key);
  if (watchers != watchers_.end()) {
    watchers->second.erase(id);
    if (watchers->second.empty())
      watchers_.erase(watchers);
  }
  watches_.erase(found);
}

const std::optional<CanonicalValue> *ValueStore::LastObserved(
    const ValueWatchId id) const {
  const auto found = watches_.find(id);
  return found == watches_.end() ? nullptr : &found->second.last;
}

void ValueStore::Evaluate(const ValueWatchId id, Watched &watch) {
  if (watch.met)
    return;  // Kept when met.
  auto read = Read(watch.key);
  if (auto *failure = std::get_if<ReadFailure>(&read)) {
    if (failure->problem == ReadProblem::kNoValue) {
      watch.last.reset();  // Still empty: keep waiting.
      return;
    }
    watch.met = true;
    if (events_ != nullptr)
      events_->Post(ValueMet{id, std::nullopt, ReadFailureOf(*failure)});
    return;
  }
  CanonicalValue &value = std::get<CanonicalValue>(read);
  watch.last = value;
  auto verdict = watch.condition(ValueObservation{value, std::nullopt});
  if (auto *failure = std::get_if<NodeFailure>(&verdict)) {
    watch.met = true;
    if (events_ != nullptr)
      events_->Post(ValueMet{id, std::move(value), std::move(*failure)});
    return;
  }
  if (!std::get<bool>(verdict))
    return;
  watch.met = true;
  if (events_ != nullptr)
    events_->Post(ValueMet{id, std::move(value), std::nullopt});
}

void ValueStore::Changed(const std::set<std::string, std::less<>> &keys) {
  ++revision_;
  std::set<ValueWatchId> touched;
  for (const auto &key : keys) {
    if (const auto direct = watchers_.find(key); direct != watchers_.end())
      touched.insert(direct->second.begin(), direct->second.end());
    if (const auto readers = dependents_.find(key); readers != dependents_.end())
      for (const auto &computed : readers->second)
        if (const auto watched = watchers_.find(computed); watched != watchers_.end())
          touched.insert(watched->second.begin(), watched->second.end());
  }
  for (const ValueWatchId id : touched) {
    const auto found = watches_.find(id);
    if (found != watches_.end())
      Evaluate(id, found->second);
  }
}

}  // namespace manyforge::program_engine
