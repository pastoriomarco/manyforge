#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

constexpr std::size_t kMaximumInputMessageBytes = 4096U;
/// Per-value display budgets (the bounded entry of a value shown in History).
constexpr std::size_t kDisplayNodes = 512U;
constexpr std::size_t kDisplayDepth = 16U;
constexpr std::size_t kDisplayStringBytes = 2048U;
constexpr std::size_t kDisplayValueBytes = 16U * 1024U;

[[nodiscard]] std::string Quoted(const std::string_view text) {
  return "'" + std::string(text) + "'";
}

[[nodiscard]] std::string Bounded(std::string text, const std::size_t maximum) {
  if (text.size() <= maximum)
    return text;
  std::size_t cut = maximum - 3U;
  while (cut > 0U && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U)
    --cut;
  text.resize(cut);
  return text + "...";
}

[[nodiscard]] TypedError WriteRefused(std::string message) {
  TypedError error;
  error.code = std::string(codes::kBlackboardWriteFailed);
  error.message = std::move(message);
  return error;
}

[[nodiscard]] bool PublishedType(const std::string_view type) noexcept {
  return type == "bool" || type == "int64" || type == "float64" ||
         type == "string";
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

[[nodiscard]] CanonicalValue OptionalText(const std::optional<std::string> &text) {
  return text.has_value() ? CanonicalValue(*text) : CanonicalValue();
}

}  // namespace

// ---------------------------------------------------------------------------
// Failures.
// ---------------------------------------------------------------------------

NodeFailure InputFailure(const std::string_view cause, const bool missing,
                         const std::optional<std::string> &path,
                         const std::string_view source_kind,
                         const std::optional<std::string> &reference) {
  std::string source(source_kind);
  if (reference.has_value())
    source += " " + Quoted(*reference);
  NodeFailure failure;
  failure.code = std::string(codes::kNodeInputUnavailable);
  failure.message = Bounded(std::string(missing ? "missing" : "invalid") +
                                " input " + path.value_or("(node inputs)") +
                                " from " + source + ": " + std::string(cause),
                            kMaximumInputMessageBytes);
  failure.details = {
      {"input_problem", CanonicalValue(missing ? "missing" : "invalid")},
      {"path", OptionalText(path)},
      {"source_kind", CanonicalValue(std::string(source_kind))},
      {"source_reference", OptionalText(reference)},
  };
  return failure;
}

NodeFailure ExpressionInputFailure(const ExpressionFailure &expression,
                                   const std::optional<std::string> &path,
                                   const std::string_view source_kind,
                                   const std::optional<std::string> &reference) {
  NodeFailure failure =
      InputFailure(expression.message, expression.missing(), path, source_kind,
                   reference);
  failure.code = std::string(codes::kExpressionEvaluationFailed);
  return failure;
}

ExpressionFailure WithDependency(
    ExpressionFailure failure, const std::string_view label,
    const std::string_view text,
    const std::map<std::string, ExpressionFailure, std::less<>> &failures) {
  if (!failure.missing() || failure.diagnostic->name.rfind("key.", 0U) != 0U)
    return failure;
  const auto dependency = failures.find(failure.diagnostic->name.substr(4U));
  if (dependency == failures.end())
    return failure;
  ExpressionFailure reported;
  reported.message = std::string(label) + " = '" + std::string(text) + "': " +
                     failure.diagnostic->name + " could not be computed: " +
                     dependency->second.message;
  reported.diagnostic = dependency->second.diagnostic;
  return reported;
}

NodeFailure ReadFailureOf(const ReadFailure &failure) {
  NodeFailure node;
  if (failure.problem == ReadProblem::kExpression &&
      failure.expression.has_value()) {
    node.code = std::string(codes::kExpressionEvaluationFailed);
    node.message = failure.expression->message;
  } else {
    node.code = std::string(codes::kBlackboardReadFailed);
    node.message = failure.message;
  }
  node.details = {{"key", CanonicalValue(failure.key)}};
  return node;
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
  if (any_persistent && persistent == nullptr) {
    TypedError error;
    error.code = std::string(codes::kPersistentKeyRegisterUnavailable);
    error.message = "persistent blackboard keys require the persistent-key register";
    return error;
  }
  for (const auto &[key, value] : restored) {
    static_cast<void>(value);
    const auto *declaration = program->Find(key);
    if (declaration == nullptr ||
        declaration->persistence != KeyPersistence::kPersistent) {
      TypedError error;
      error.code = std::string(codes::kPersistentKeyValueInvalid);
      error.message = "restored values are valid only for persistent blackboard keys";
      error.details = {{"key", CanonicalValue(key)}};
      return error;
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
      const std::string label =
          "blackboard key " + Quoted(key) + " (persistent_register)";
      auto refusal = program->Check(declaration, found->second, label);
      if (!refusal.has_value()) {
        store->Load(declaration, found->second, "persistent_register");
        continue;
      }
      // The committed Program refuses the stored value: dropped with a
      // notice, and the key starts as if nothing were stored.
      persistent->Drop(declaration, "value_invalid", std::move(*refusal));
    }
    if (declaration.initial.has_value()) {
      const std::string label = "blackboard key " + Quoted(key) + " (initial)";
      if (auto refusal = program->Check(declaration, *declaration.initial, label)) {
        TypedError error;
        error.code = std::string(codes::kProgramCaptureResolutionFailed);
        error.message = std::move(*refusal);
        error.details = {{"key", CanonicalValue(key)},
                         {"problem", CanonicalValue("initial_value_invalid")}};
        return error;
      }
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
  values_[declaration.key] = ValueRecord{std::move(value), std::move(origin)};
}

// ---------------------------------------------------------------------------
// Reads.
// ---------------------------------------------------------------------------

std::variant<const KeyDeclaration *, ReadFailure> ValueStore::Readable(
    const std::string_view key) const {
  const auto *declaration = program_->Find(key);
  if (declaration == nullptr)
    return ReadFailure{ReadProblem::kUndeclared, std::string(key),
                       "blackboard key " + Quoted(key) + " is undeclared",
                       std::nullopt};
  if (!program_engine::Readable(declaration->access))
    return ReadFailure{ReadProblem::kNotReadable, std::string(key),
                       "blackboard key " + Quoted(key) + " is not readable",
                       std::nullopt};
  return declaration;
}

void ValueStore::EvaluateComputed(
    const std::set<std::string, std::less<>> &keys, const KeyValues *overlay,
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
        if (const auto over = overlay->find(name); over != overlay->end()) {
          inputs.emplace(name, over->second);
          continue;
        }
        if (program_->Computed(name) == nullptr)
          continue;  // The overlay is the whole stored view.
      }
      if (const auto stored = values_.find(name); stored != values_.end())
        inputs.emplace(name, stored->second.value);
    }
    const std::string label = "computed key " + Quoted(key);
    auto evaluated = program_->Evaluate(checked, inputs, label);
    if (auto *value = std::get_if<CanonicalValue>(&evaluated)) {
      results.emplace(key, std::move(*value));
      continue;
    }
    ExpressionFailure failure =
        WithDependency(std::get<ExpressionFailure>(std::move(evaluated)), label,
                       checked.text(), failures);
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
      return ReadFailure{ReadProblem::kExpression, std::string(key),
                         failed->second.message, failed->second};
    return results.at(declaration->key);
  }
  const auto found = values_.find(key);
  if (found == values_.end())
    return ReadFailure{ReadProblem::kNoValue, std::string(key),
                       "blackboard key " + Quoted(key) + " has no value",
                       std::nullopt};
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
      return ReadFailure{ReadProblem::kExpression, key, failed->second.message,
                         failed->second};
  }
  for (const auto &key : keys) {
    if (values_.count(key) == 0U && computed.count(key) == 0U)
      return ReadFailure{ReadProblem::kNoValue, key,
                         "blackboard key " + Quoted(key) + " has no value",
                         std::nullopt};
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

KeyValues ValueStore::HostView(const std::vector<KeyWrite> &extra,
                               const std::set<std::string> &unset) const {
  KeyValues view;
  for (const auto &[key, record] : values_)
    view.emplace(key, record.value);
  for (const auto &[id, writes] : pending_) {
    static_cast<void>(id);
    for (const auto &write : writes)
      view[write.key] = write.value;
  }
  for (const auto &write : extra)
    view[write.key] = write.value;
  for (const auto &key : unset)
    view.erase(key);
  return view;
}

std::vector<PublishedChange> ValueStore::PublishedChanges(
    const std::set<std::string, std::less<>> &changed, const KeyValues &before,
    const KeyValues &after) {
  std::vector<PublishedChange> changes;
  if (publisher_ == nullptr)
    return changes;
  std::set<std::string, std::less<>> dependents;
  for (const auto &key : changed) {
    const auto *declaration = program_->Find(key);
    if (published_.count(key) != 0U && declaration != nullptr) {
      const auto old_value = before.find(key);
      const auto new_value = after.find(key);
      const bool was = old_value != before.end();
      const bool is = new_value != after.end();
      if (was != is || (is && !(old_value->second == new_value->second)))
        changes.push_back(PublishedChange{
            key, declaration->type,
            is ? std::optional<CanonicalValue>(new_value->second) : std::nullopt});
    }
    if (const auto readers = dependents_.find(key); readers != dependents_.end())
      for (const auto &computed : readers->second)
        if (published_.count(computed) != 0U)
          dependents.insert(computed);
  }
  if (dependents.empty())
    return changes;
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
  return changes;
}

std::vector<PublishedChange> ValueStore::Baseline() {
  const KeyValues view = HostView({}, {});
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
    } else if (const auto found = view.find(key); found != view.end()) {
      value = found->second;
    }
    rows.push_back(PublishedChange{key, program_->Find(key)->type, std::move(value)});
  }
  return rows;
}

void ValueStore::SendOwnerFrames(std::vector<PublicationFrame> frames,
                                 std::vector<std::uint64_t> *sequences) {
  for (auto &frame : frames) {
    if (sequences != nullptr && !frame.loss_declaration)
      sequences->push_back(frame.sequence);
    if (frames_ != nullptr && publisher_ != nullptr)
      frames_->SendFrame(*publisher_, std::move(frame));
  }
}

std::optional<TypedError> ValueStore::Subscribe(
    const std::set<std::string, std::less<>> &keys, ValuePublisher &publisher) {
  if (publisher_ != nullptr) {
    TypedError error;
    error.code = std::string(codes::kProgramCaptureResolutionFailed);
    error.message = "the Run's published blackboard keys are already fixed";
    return error;
  }
  for (const auto &key : keys) {
    const auto *declaration = program_->Find(key);
    if (declaration == nullptr || !PublishedType(declaration->type)) {
      TypedError error;
      error.code = std::string(codes::kProgramCaptureResolutionFailed);
      error.message = declaration == nullptr
                          ? "blackboard key " + Quoted(key) + " is undeclared"
                          : "blackboard key " + Quoted(key) + " of type " +
                                Quoted(declaration->type) + " cannot be published";
      error.details = {{"key", CanonicalValue(key)},
                       {"problem", CanonicalValue("not_publishable")}};
      return error;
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

std::variant<PreparedWrite, NodeFailure> ValueStore::PrepareResultWrite(
    std::vector<KeyWrite> writes, WriteOrigin origin) {
  std::set<std::string, std::less<>> changed;
  for (const auto &write : writes) {
    const auto *declaration = program_->Find(write.key);
    if (declaration == nullptr)
      return NodeFailure(WriteRefused("blackboard key " + Quoted(write.key) +
                                      " is undeclared"));
    if (declaration->expression.has_value())
      return NodeFailure(WriteRefused("blackboard key " + Quoted(write.key) +
                                      " is computed from its expression and "
                                      "cannot be written"));
    const bool own_outcome =
        IsNodeOutcomeKey(write.key) && origin.node_instance_id.has_value() &&
        write.key == NodeOutcomeKey(*origin.node_instance_id);
    if (own_outcome) {
      if (!write.value.is_string() ||
          !Contains(kNodeEndedOutcomes, write.value.as_string()))
        return NodeFailure(WriteRefused("not a node outcome"));
    } else if (!Writable(declaration->access)) {
      return NodeFailure(
          WriteRefused("blackboard key " + Quoted(write.key) + " is not writable"));
    }
    if (auto refusal = program_->Check(*declaration, write.value,
                                       "blackboard key " + Quoted(write.key)))
      return NodeFailure(WriteRefused(std::move(*refusal)));
    if (declaration->persistence == KeyPersistence::kPersistent) {
      if (auto refusal = persistent_->CheckStorable(*declaration, write.value))
        return NodeFailure(std::move(*refusal));
    }
    changed.insert(write.key);
  }
  PreparedWrite prepared;
  prepared.origin = std::move(origin);
  prepared.write_id = next_write_++;
  if (publisher_ != nullptr && publisher_->capturing()) {
    const KeyValues before = HostView({}, {});
    const KeyValues after = HostView(writes, {});
    auto changes = PublishedChanges(changed, before, after);
    if (!changes.empty()) {
      auto frames = publisher_->CaptureUpdate(changes);
      for (auto &frame : frames) {
        if (frame.loss_declaration)
          SendOwnerFrames({std::move(frame)}, nullptr);
        else
          prepared.frame = std::move(frame);
      }
      if (prepared.frame.has_value())
        pending_[prepared.write_id] = writes;
    }
  } else if (publisher_ != nullptr) {
    // The source does not exist yet: its rows follow, the write only commits.
    const KeyValues before = HostView({}, {});
    const KeyValues after = HostView(writes, {});
    auto changes = PublishedChanges(changed, before, after);
    if (!changes.empty())
      SendOwnerFrames(publisher_->CaptureUpdate(changes), nullptr);
  }
  prepared.writes = std::move(writes);
  return prepared;
}

std::optional<NodeFailure> ValueStore::CommitAtResult(PreparedWrite write) {
  pending_.erase(write.write_id);
  // A persistent value is committed before it becomes visible, so a failed
  // commit leaves the previous value in place.
  for (const auto &item : write.writes) {
    const auto *declaration = program_->Find(item.key);
    if (declaration->persistence != KeyPersistence::kPersistent)
      continue;
    const auto current = values_.find(item.key);
    if (current != values_.end() && current->second.value == item.value)
      continue;
    if (auto refusal = persistent_->Commit(*declaration, item.value, write.origin))
      return NodeFailure(std::move(*refusal));
  }
  std::set<std::string, std::less<>> changed;
  for (auto &item : write.writes) {
    changed.insert(item.key);
    values_[item.key] = ValueRecord{std::move(item.value), write.origin};
  }
  Changed(changed);
  return std::nullopt;
}

void ValueStore::Abandon(const PreparedWrite &write) {
  if (pending_.erase(write.write_id) != 0U && publisher_ != nullptr &&
      write.frame.has_value()) {
    // Its frame was never sent: the host's sequence would have a gap, which
    // is source loss (bbkey_publication.py `_send` failing).
    SendOwnerFrames(publisher_->Fail("BB publication " +
                                     std::to_string(write.frame->sequence) +
                                     " was not sent"),
                    nullptr);
  }
}

// ---------------------------------------------------------------------------
// Inputs.
// ---------------------------------------------------------------------------

InputWrite ValueStore::CommitInput(const KeyDeclaration &declaration,
                                   std::optional<CanonicalValue> value,
                                   WriteOrigin origin) {
  InputWrite input;
  const std::set<std::string, std::less<>> changed{declaration.key};
  if (publisher_ != nullptr) {
    const KeyValues before = HostView({}, {});
    const KeyValues after =
        value.has_value()
            ? HostView({KeyWrite{declaration.key, *value}}, {})
            : HostView({}, std::set<std::string>{declaration.key});
    auto changes = PublishedChanges(changed, before, after);
    if (!changes.empty())
      SendOwnerFrames(publisher_->CaptureUpdate(changes), &input.sequences);
  }
  if (value.has_value())
    values_[declaration.key] = ValueRecord{std::move(*value), std::move(origin)};
  else
    values_.erase(declaration.key);
  Changed(changed);
  return input;
}

std::variant<InputWrite, TypedError> ValueStore::WriteInput(
    const std::string_view key, CanonicalValue value, WriteOrigin origin) {
  const auto *declaration = program_->Find(key);
  if (declaration == nullptr)
    return WriteRefused("blackboard key " + Quoted(key) + " is undeclared");
  if (declaration->expression.has_value())
    return WriteRefused("blackboard key " + Quoted(key) +
                        " is computed from its expression and cannot be written");
  if (!Writable(declaration->access))
    return WriteRefused("blackboard key " + Quoted(key) + " is not writable");
  if (auto refusal =
          program_->Check(*declaration, value, "blackboard key " + Quoted(key)))
    return WriteRefused(std::move(*refusal));
  if (declaration->persistence == KeyPersistence::kPersistent) {
    const auto current = values_.find(key);
    if (current == values_.end() || !(current->second.value == value)) {
      if (auto refusal = persistent_->Commit(*declaration, value, origin))
        return std::move(*refusal);
    }
  }
  return CommitInput(*declaration, std::move(value), std::move(origin));
}

std::variant<InputWrite, TypedError> ValueStore::ResetToInitial(
    const std::string_view key, WriteOrigin origin) {
  const auto *declaration = program_->Find(key);
  if (declaration == nullptr)
    return WriteRefused("blackboard key " + Quoted(key) + " is undeclared");
  if (declaration->persistence != KeyPersistence::kPersistent)
    return WriteRefused("blackboard key " + Quoted(key) + " is not persistent");
  if (!Writable(declaration->access))
    return WriteRefused("blackboard key " + Quoted(key) + " is not writable");
  // The stored row is removed before the visible value changes; a failed
  // removal leaves both intact.
  if (auto refusal = persistent_->Forget(*declaration, origin))
    return std::move(*refusal);
  std::optional<CanonicalValue> initial = declaration->initial;
  origin.value_source = "initial";
  return CommitInput(*declaration, std::move(initial), std::move(origin));
}

std::variant<InputWrite, TypedError> ValueStore::ResetNodeOutcome(
    const std::string_view node_instance_id) {
  const std::string key = NodeOutcomeKey(node_instance_id);
  const auto *declaration = program_->Find(key);
  if (declaration == nullptr)
    // reset_node_outcome raised: only motion nodes call it, and each has its
    // key; a missing one is a defect to debug, never ignored.
    return WriteRefused("an internal check failed: blackboard key " + Quoted(key) +
                        " is undeclared");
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
    return WriteRefused(Quoted(*state) + " is not an interrupt rule state");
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

std::variant<InputWrite, TypedError> ValueStore::WriteMotionGroupState(
    const std::string_view group_id, const std::string_view state) {
  const std::string key = MotionGroupStateKey(group_id);
  const auto *declaration = program_->Find(key);
  if (declaration == nullptr)
    return WriteRefused("blackboard key " + Quoted(key) + " is undeclared");
  if (!Contains(kMotionGroupStateValues, state))
    return WriteRefused(Quoted(state) + " is not a motion group state");
  const auto current = values_.find(key);
  if (current != values_.end() && current->second.value.is_string() &&
      current->second.value.as_string() == state)
    return InputWrite{};
  return CommitInput(*declaration, CanonicalValue(std::string(state)),
                     WriteOrigin{"program_run_owner", program_run_id_,
                                 std::nullopt, std::nullopt, std::nullopt,
                                 std::nullopt, std::nullopt});
}

std::variant<InputWrite, TypedError> ValueStore::WriteActiveTcp(
    const std::string_view component_id, const std::string_view command_target_id,
    const std::optional<CanonicalValue> &entry, bool &declared) {
  const std::string key = ActiveTcpKey(component_id, command_target_id);
  const auto *declaration = program_->Find(key);
  declared = declaration != nullptr;
  if (!declared)
    return InputWrite{};  // A target this Program does not declare.
  const WriteOrigin origin{"active_tcp_mirror", program_run_id_, std::nullopt,
                           std::nullopt, std::nullopt, std::nullopt, std::nullopt};
  const auto current = values_.find(key);
  if (!entry.has_value()) {
    if (current == values_.end())
      return InputWrite{};
    return CommitInput(*declaration, std::nullopt, origin);
  }
  if (auto refusal =
          program_->Check(*declaration, *entry, "blackboard key " + Quoted(key)))
    return WriteRefused(std::move(*refusal));
  if (current != values_.end() && current->second.value == *entry)
    return InputWrite{};
  return CommitInput(*declaration, *entry, origin);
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
