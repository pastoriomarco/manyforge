#pragma once

// Test support for S2.2: Program value declarations, recording sinks for the
// store's frames, events and publication faults, and host answers. Every
// test runs on its thread with no sleep; the writer threads are joined.

#include <functional>
#include <gtest/gtest.h>

#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/value_publication.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <flatbuffers/flatbuffers.h>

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
    ADD_FAILURE() << "the Program values were refused: " << ErrorJson(*refused);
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
  void Post(RunEvent event) override {
    if (deliver)
      deliver(std::move(event));
    else
      events.push_back(std::move(event));
  }
  [[nodiscard]] std::vector<ValueMet> Met() const {
    std::vector<ValueMet> met;
    for (const auto &event : events)
      if (const auto *value = std::get_if<ValueMet>(&event))
        met.push_back(*value);
    return met;
  }
  std::vector<RunEvent> events;
  /// Set: events go to the run at once, as in the product, and are not kept.
  std::function<void(RunEvent)> deliver;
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
  std::optional<TypedError> CheckBatch(std::span<const PersistentValueEdit>) const override { return refuse; }
  std::optional<TypedError> CommitBatch(std::span<const PersistentValueEdit> edits, const WriteOrigin &) override {
    if (refuse.has_value())
      return refuse;
    for (const auto &edit : edits)
      if (edit.value != nullptr)
        stored[edit.declaration->key] = *edit.value;
      else
        stored.erase(edit.declaration->key);
    return std::nullopt;
  }
  void Drop(const KeyDeclaration &declaration, const std::string_view reason,
            const TypedError &notice) override {
    dropped.emplace_back(declaration.key, std::string(reason));
    dropped_codes.emplace_back(notice.code());
  }
  std::map<std::string, CanonicalValue> stored;
  std::vector<std::pair<std::string, std::string>> dropped;
  /// The typed notices' codes, in the order of `dropped`.
  std::vector<std::string> dropped_codes;
  std::optional<TypedError> refuse;
};

inline std::unique_ptr<ValueStore> OpenStore(
    std::shared_ptr<const ProgramValues> program, RecordingEvents *events = nullptr,
    RecordingFrames *frames = nullptr, PersistentValues *persistent = nullptr,
    const KeyValues &restored = {}, const std::optional<RunId> run = RunId{7}) {
  auto opened = ValueStore::Open(std::move(program), run, persistent, restored,
                                 events, frames);
  if (auto *refused = std::get_if<TypedError>(&opened)) {
    ADD_FAILURE() << "the store was refused: " << ErrorJson(*refused);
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

/// `value` written to `key` as node `node`'s result (prepared, then
/// committed at the result), as Select next part writes the part it took.
inline void WriteNodeResult(ValueStore &store, std::string key, CanonicalValue value, std::string node) {
  auto prepared = store.PrepareResultWrite({KeyWrite{std::move(key), std::move(value)}}, NodeOrigin(std::move(node)));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
  ASSERT_FALSE(store.CommitAtResult(std::get<PreparedWrite>(std::move(prepared))));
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

/// An encoded L1 result frame (tests): owns its bytes and reads as the
/// verified frame the publisher is given.
class ResultBytes {
 public:
  explicit ResultBytes(const link::L1ResultFrameIn &in) : ResultBytes(in, nullptr) {}
  /// A refusal: `error` encoded first by engine_link::EncodeError (as the
  /// host's link does: an arm named by its type alone becomes its empty
  /// table), then the frame with it.
  ResultBytes(link::L1ResultFrameIn in, const link::LinkErrorIn *error) {
    link::Encoder encoder(link::catalog::kL1FrameRequestBytes, 64U, false);
    encoder.Begin();
    link::LinkErrorIn built;
    if (error != nullptr) {
      built.built = engine_link::EncodeError(encoder, *error);
      in.error = &built;
    }
    const auto bytes = encoder.Finish(link::Encode(encoder, in), nullptr);
    EXPECT_FALSE(bytes.empty()) << "the test's L1 result did not encode";
    bytes_.assign(bytes.begin(), bytes.end());
  }
  [[nodiscard]] const link::L1ResultFrame &frame() const {
    return *flatbuffers::GetRoot<link::L1ResultFrame>(bytes_.data());
  }
  operator const link::L1ResultFrame &() const { return frame(); }  // NOLINT(google-explicit-constructor)

 private:
  std::vector<std::uint8_t> bytes_;
};

/// The host's publication reply. `status` "accepted" names the frame's
/// sequence, "superseded" none; any other text is a result without a reply
/// (an invalid answer).
inline ResultBytes Accepted(const std::string &epoch = "epoch-1",
                            const std::string &status = "accepted") {
  link::PublishProgramBbkeysReplyIn reply;
  reply.status = status == "superseded" ? link::BlackboardAckStatus::superseded
                                        : link::BlackboardAckStatus::accepted;
  reply.program_binding_id = "binding-1";
  reply.source_epoch = epoch;
  if (status == "accepted")
    reply.accepted_sequence = std::string_view("1");
  link::L1ResultFrameIn result;
  if (status == "accepted" || status == "superseded")
    result.value = {link::L1Result::values_publish_program_bbkeys, &reply};
  return ResultBytes(result);
}

/// The host's refusal: `code` (its arm without members) and its `reason`.
inline ResultBytes Refused(const std::string &code, const std::optional<link::ErrorReason> reason = std::nullopt) {
  const link::LinkErrorIn error = engine_link::CodeError(code, reason, "kernel");
  return ResultBytes(link::L1ResultFrameIn{}, &error);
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
  // The frame's typed rows as the tests compare them (int64: decimal text).
  std::map<std::string, CanonicalValue> rows;
  for (const PublicationRow &row : frame.rows)
    switch (row.kind) {
      case link::ValueKind::Bool:
        rows[row.name] = CanonicalValue(row.boolean);
        break;
      case link::ValueKind::Number:
        rows[row.name] = CanonicalValue(row.number);
        break;
      case link::ValueKind::Text:
        rows[row.name] = CanonicalValue(row.text);
        break;
      default:
        rows[row.name] = CanonicalValue();
        break;
    }
  return rows;
}

inline std::string Sequence(const PublicationFrame &frame) { return std::to_string(frame.sequence); }

}  // namespace manyforge::program_engine::test
