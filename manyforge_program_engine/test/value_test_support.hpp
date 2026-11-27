#pragma once

// Test support for S2.2: Program value declarations, recording sinks for the
// store's frames, events and publication faults, and host answers. Every
// test runs on its thread with no sleep; the writer threads are joined.

#include <gtest/gtest.h>

#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {

namespace el = manyforge::engine_link;
namespace codes = manyforge::core::error_codes;

inline KeyDeclaration Key(std::string key, std::string type,
                          const KeyAccess access = KeyAccess::kReadWrite,
                          std::optional<CanonicalValue> initial = std::nullopt,
                          const KeyPersistence persistence = KeyPersistence::kRun) {
  KeyDeclaration declaration;
  declaration.key = std::move(key);
  declaration.type = std::move(type);
  declaration.access = access;
  declaration.persistence = persistence;
  declaration.initial = std::move(initial);
  return declaration;
}

inline KeyDeclaration Persistent(std::string key, std::string type,
                                 std::optional<CanonicalValue> initial = std::nullopt,
                                 const KeyAccess access = KeyAccess::kReadWrite) {
  return Key(std::move(key), std::move(type), access, std::move(initial),
             KeyPersistence::kPersistent);
}

inline KeyDeclaration Computed(std::string key, std::string type,
                               std::string expression) {
  KeyDeclaration declaration = Key(std::move(key), std::move(type), KeyAccess::kRead);
  declaration.expression = std::move(expression);
  return declaration;
}

inline CanonicalValue Int(const std::int64_t value) { return IntegerValue(value); }
inline CanonicalValue Text(std::string value) { return CanonicalValue(std::move(value)); }

inline std::shared_ptr<const ProgramValues> Program(
    std::vector<KeyDeclaration> keys, std::vector<ParameterDeclaration> parameters = {},
    std::vector<ValueSourceExpression> expressions = {}) {
  ProgramValuesInput input;
  input.keys = std::move(keys);
  input.parameters = std::move(parameters);
  input.value_expressions = std::move(expressions);
  auto compiled = ProgramValues::Compile(std::move(input));
  if (auto *refused = std::get_if<TypedError>(&compiled)) {
    ADD_FAILURE() << "the Program values were refused: " << refused->message;
    std::abort();
  }
  return std::get<std::shared_ptr<const ProgramValues>>(std::move(compiled));
}

/// The frames the store hands to the run owner, in send order.
class RecordingFrames final : public OwnerFrameSender {
 public:
  void SendFrame(const ValuePublisher &, PublicationFrame frame) override {
    frames.push_back(std::move(frame));
  }
  std::vector<PublicationFrame> frames;
};

class RecordingEvents final : public RunEventSink {
 public:
  void Post(RunEvent event) override { events.push_back(std::move(event)); }
  [[nodiscard]] std::vector<ValueMet> Met() const {
    std::vector<ValueMet> met;
    for (const auto &event : events)
      if (const auto *value = std::get_if<ValueMet>(&event))
        met.push_back(*value);
    return met;
  }
  std::vector<RunEvent> events;
};

class RecordingFaults final : public PublicationFaultSink {
 public:
  void OnPublicationFault(const ValuePublisher &publisher,
                          const TypedError &fault) override {
    faults.emplace_back(publisher.scope(), fault);
  }
  void OnLossSettled(const ValuePublisher &, const bool confirmed) override {
    settled.push_back(confirmed);
  }
  std::vector<std::pair<PublicationScope, TypedError>> faults;
  std::vector<bool> settled;
};

/// A register stand-in: memory only, every change recorded.
class MemoryPersistent final : public PersistentValues {
 public:
  std::optional<TypedError> CheckStorable(const KeyDeclaration &,
                                          const CanonicalValue &) const override {
    return refuse;
  }
  std::optional<TypedError> Commit(const KeyDeclaration &declaration,
                                   const CanonicalValue &value,
                                   const WriteOrigin &) override {
    if (refuse.has_value())
      return refuse;
    stored[declaration.key] = value;
    return std::nullopt;
  }
  std::optional<TypedError> Forget(const KeyDeclaration &declaration,
                                   const WriteOrigin &) override {
    stored.erase(declaration.key);
    return std::nullopt;
  }
  void Drop(const KeyDeclaration &declaration, const std::string_view reason,
            std::string) override {
    dropped.emplace_back(declaration.key, std::string(reason));
  }
  std::map<std::string, CanonicalValue> stored;
  std::vector<std::pair<std::string, std::string>> dropped;
  std::optional<TypedError> refuse;
};

inline std::unique_ptr<ValueStore> OpenStore(
    std::shared_ptr<const ProgramValues> program, RecordingEvents *events = nullptr,
    RecordingFrames *frames = nullptr, PersistentValues *persistent = nullptr,
    const KeyValues &restored = {}, const std::optional<RunId> run = RunId{7}) {
  auto opened = ValueStore::Open(std::move(program), run, persistent, restored,
                                 events, frames);
  if (auto *refused = std::get_if<TypedError>(&opened)) {
    ADD_FAILURE() << "the store was refused: " << refused->message;
    std::abort();
  }
  return std::get<std::unique_ptr<ValueStore>>(std::move(opened));
}

inline WriteOrigin NodeOrigin(std::string node, const std::uint64_t attempt = 1U) {
  WriteOrigin origin;
  origin.value_source = "program_node";
  origin.program_run_id = 7U;
  origin.node_instance_id = std::move(node);
  origin.node_attempt_id = attempt;
  return origin;
}

inline WriteOrigin OperatorOrigin() {
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  origin.program_run_id = 7U;
  origin.request_key = std::string(32U, 'a');
  return origin;
}

inline PublicationScope RunScope(const std::optional<RunId> run = RunId{7}) {
  PublicationScope scope;
  scope.claim_generation = run.has_value() ? std::optional<std::uint64_t>(3U)
                                           : std::nullopt;
  scope.program_run_id = run;
  scope.program_binding_id = "binding-1";
  scope.active_publication_generation = 4U;
  scope.cycle_generation = 5U;
  return scope;
}

inline el::Result Accepted(const std::string &epoch = "epoch-1",
                           const std::string &status = "accepted") {
  el::Result result;
  // The host names the accepted frame's sequence, none when superseded
  // (execution_host_surface.cpp `accepted_sequence`).
  result.outcome = CanonicalValue::Object{
      {"accepted_sequence", status == "accepted" ? CanonicalValue(std::string("1")) : CanonicalValue()},
      {"source_epoch", CanonicalValue(epoch)},
      {"status", CanonicalValue(status)}};
  return result;
}

inline el::Result Refused(std::string code, std::string reason = {}) {
  el::Result result;
  el::LinkError error;
  error.code = std::move(code);
  error.message = "refused";
  if (!reason.empty())
    error.details = {{"reason", CanonicalValue(std::move(reason))}};
  error.producer = "kernel";
  result.outcome = std::move(error);
  return result;
}

inline const CanonicalValue &Member(const CanonicalValue::Object &object,
                                    const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return value;
  static const CanonicalValue kMissing;
  ADD_FAILURE() << "no member " << name;
  return kMissing;
}

/// The rows of a frame: name → wire value.
inline std::map<std::string, CanonicalValue> Rows(const PublicationFrame &frame) {
  std::map<std::string, CanonicalValue> rows;
  for (const auto &row : Member(frame.request.members, "values").as_array())
    rows[Member(row.as_object(), "name").as_string()] =
        Member(row.as_object(), "value");
  return rows;
}

inline std::string Sequence(const PublicationFrame &frame) {
  return Member(frame.request.members, "message_sequence").as_string();
}

}  // namespace manyforge::program_engine::test
