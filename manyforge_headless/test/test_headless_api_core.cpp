#include "io_retained_fixture.hpp"
#include <gtest/gtest.h>
#include <manyforge_deployment/prepared_activation_input.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <map>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/sqlite_operation_journal.hpp>
#include <manyforge_core/types/carried_object_lost.hpp>
#include <manyforge_core/io_rule_outcome_codec.hpp>
#include <manyforge_core/types/io_rule_state.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/canonical_empty_admission.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include "manyforge_headless/headless_api_core.hpp"
#include "manyforge_headless/applied_program_projection.hpp"
#include "manyforge_headless/runtime_snapshot.hpp"
#include "manyforge_headless/assistant_mode_projection.hpp"
#include "manyforge_headless/event_historian.hpp"
#include "manyforge_headless/operator_alarm_owner.hpp"
#include "manyforge_headless/owner_publication.hpp"
#include "manyforge_headless/node_environment_projection.hpp"
#include "manyforge_headless/scene_runtime_state_owner.hpp"
#include "manyforge_headless/source_contract.hpp"
#include "manyforge_headless/source_model_projection.hpp"
#include "manager_status_frames.hpp"

namespace manyforge::headless {

class HeadlessApiCoreTestAccess {
public:
  /// Until the History writer has committed everything queued (its own idle
  /// predicate, event_historian.cpp WaitUntilIdle): no overall deadline, so a
  /// loaded machine only makes the wait longer (OD-240).
  static void WaitForHistorianIdle(const HeadlessApiCore &core) {
    while (!core.historian_.WaitUntilIdle(std::chrono::seconds(1))) {
    }
  }
};

namespace {

using content_identity::CanonicalValue;
using namespace std::chrono_literals;

constexpr std::string_view kCellId = "canonical_empty_cell";

TEST(HeadlessTypedErrors, ExistingRuntimeErrorsKeepTheirCodesAcrossACatchBoundary) {
  // The Headless classes keep their codes through CauseOf (C18).
  const EventHistorianError historian(core::MakeError("historian_error"));
  const OperatorAlarmError operator_alarm(core::MakeError("alarm_error"));
  const AssistantModeProjectionError assistant(core::MakeError("assistant_error"));
  for (const auto *error : std::vector<const core::TypedError *>{
           &historian, &operator_alarm, &assistant}) {
    const auto cause = core::CauseOf(*error, "fallback", "headless_api");
    EXPECT_EQ(cause.producer, "headless_api");
    EXPECT_NE(cause.code, "fallback");
  }
  EXPECT_EQ(core::CauseOf(historian, "fallback", "headless_api").code,
            "historian_error");
  EXPECT_EQ(core::CauseOf(operator_alarm, "fallback", "headless_api").code,
            "alarm_error");
  EXPECT_EQ(core::CauseOf(assistant, "fallback", "headless_api").code,
            "assistant_error");

  const core::TypedError typed(core::MakeError("typed_error"));
  const std::runtime_error outside("library failure");
  const core::ProblemError problem("field", core::ProblemKind::missing);
  for (const auto *error :
       std::vector<const std::exception *>{&typed, &outside, &problem}) {
    EXPECT_EQ(core::CauseOf(*error, "fallback", "headless_api").producer,
              "headless_api");
  }
  // A typed error keeps its own code; a problem names the refusal.
  EXPECT_EQ(core::CauseOf(typed, "fallback", "headless_api").code, "typed_error");
  const auto refused = core::CauseOf(problem, "fallback", "headless_api");
  EXPECT_EQ(refused.code, "fallback");
  const auto *details = core::DetailsOf<link::ErrorDetailsValidationProblemT>(refused);
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem, nullptr);
  EXPECT_EQ(details->problem->path, "field");
  EXPECT_EQ(details->problem->problem, core::ProblemKind::missing);
  // Text that entered from outside is carried as external text only.
  const auto lost = core::CauseOf(outside, "fallback", "headless_api");
  EXPECT_EQ(lost.code, "fallback");
  EXPECT_FALSE(static_cast<bool>(lost.cause));
  ASSERT_NE(lost.external_text, nullptr);
  EXPECT_EQ(lost.external_text->text, "library failure");
  EXPECT_FALSE(lost.external_text->cut);
}

class TemporaryDirectory final {
public:
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "manyforge-headless-api-core-XXXXXX")
                       .string();
    buffer_.assign(pattern.begin(), pattern.end());
    buffer_.push_back('\0');
    const auto *created = ::mkdtemp(buffer_.data());
    if (created == nullptr) {
      throw std::runtime_error("headless API test mkdtemp failed");
    }
    path_ = created;
    std::filesystem::create_directory(artifacts());
  }

  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }
  [[nodiscard]] std::filesystem::path artifacts() const {
    return path_ / "artifacts";
  }
  [[nodiscard]] std::filesystem::path history_directory() const {
    return path_;
  }
private:
  std::vector<char> buffer_;
  std::filesystem::path path_;
};

const CanonicalValue &Member(const CanonicalValue &value,
                             const std::string_view name) {
  const auto *member = value.find_object_member(name);
  if (member == nullptr) {
    throw std::runtime_error("missing test member " + std::string(name));
  }
  return *member;
}

std::string Text(const CanonicalValue &value, const std::string_view name) {
  return std::get<std::string>(Member(value, name).storage());
}

std::uint64_t Unsigned(const CanonicalValue &value,
                       const std::string_view name) {
  return static_cast<std::uint64_t>(
      std::get<double>(Member(value, name).storage()));
}

const CanonicalValue::Array &Array(const CanonicalValue &value,
                                   const std::string_view name) {
  return std::get<CanonicalValue::Array>(Member(value, name).storage());
}

// A caller with a distinct 32-hex request key per label.
AlarmCallerAttribution Caller(const std::string &label = "request.1") {
  return {manyforge::content_identity::sha256_digest(label).substr(7U, 32U),
          "operator_ui",
          "http",
          "externally_authenticated",
          "principal.operator",
          "192.0.2.7",
          "request-1"};
}

HeadlessApiCoreConfig
Config(const TemporaryDirectory &directory, std::string application_start_id,
       std::filesystem::path package_root =
           MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT) {
  return {
      std::move(package_root),
      directory.artifacts(),
      MANYFORGE_HEADLESS_TEST_NODE_CATALOG,
      MANYFORGE_HEADLESS_TEST_NODE_ENVIRONMENT_MANIFEST,
      MANYFORGE_HEADLESS_TEST_ALARM_CATALOG,
      directory.history_directory(),
      std::string(kCellId),
      "headless-api.cell",
      application_start_id,
      RuntimeSnapshotFreshnessPolicy{10'000'000'000LL},
      32U,
      {},
      // S1.10b: the core's History is the Manager's; these tests give it a
      // store of their own in its place.
      [history = directory.history_directory(), start = application_start_id] {
        return std::shared_ptr<IRetainedHistoryStore>(
            std::make_shared<SqliteEventHistoryStore>(history, start));
      },
  };
}

std::string Digest(const char digit) {
  return "sha256:" + std::string(64U, digit);
}

CanonicalValue ProgramModelAttemptRecord(const bool success = true) {
  CanonicalValue error_code = success ? CanonicalValue(nullptr)
                                      : CanonicalValue("model_request_timeout");
  CanonicalValue response_digest =
      success ? CanonicalValue(Digest('5')) : CanonicalValue(nullptr);
  CanonicalValue validated_output_digest =
      success ? CanonicalValue(Digest('6')) : CanonicalValue(nullptr);
  return CanonicalValue(CanonicalValue::Object{
      {"argument_digests", CanonicalValue(CanonicalValue::Object{
                               {"object", CanonicalValue(Digest('4'))},
                           })},
      {"argument_values", CanonicalValue(nullptr)},
      {"assistant_projection_digest", CanonicalValue(Digest('1'))},
      {"attachment_digest", CanonicalValue(nullptr)},
      {"audit_policy", CanonicalValue(CanonicalValue::Object{
                           {"redact_argument_values", CanonicalValue(true)},
                           {"store_full_prompts", CanonicalValue(false)},
                           {"store_full_responses", CanonicalValue(false)},
                       })},
      // v3: the failure is its typed error (null on success).
      {"error", success ? CanonicalValue(nullptr) : [] {
         auto timeout = core::MakeError("model_request_timeout");
         timeout.producer = "model_receiver";
         return core::ErrorCanonicalValue(timeout);
       }()},
      {"error_code", std::move(error_code)},
      {"external_attempt_index", CanonicalValue(success ? 1.0 : 2.0)},
      {"external_resource_alias", CanonicalValue("site_llm")},
      {"latency_ms", CanonicalValue(12.5)},
      {"application_start_id", CanonicalValue("3f9a0000000000a1")},
      // Class 2 keys (run 1, attempt 1, two model-attempt phases; 1.15.12).
      {"model_attempt_id",
       CanonicalValue(success ? "80000000000000010000000000010101"
                              : "80000000000000010000000000010102")},
      {"model_endpoint_alias", CanonicalValue("planning_model")},
      {"model_id", CanonicalValue("model-a")},
      {"model_version", CanonicalValue(success ? "model-a.2026-08" : "")},
      {"node_attempt_id", CanonicalValue(1.0)},
      {"node_instance_id", CanonicalValue("query-model")},
      {"occurred_at_ns", CanonicalValue(success ? 1200.0 : 1300.0)},
      {"occurred_at_utc_ns", CanonicalValue(success ? "1786356000000000000"
                                                    : "1786356001000000000")},
      {"outcome", CanonicalValue(success ? "success" : "timeout")},
      {"program_run_id", CanonicalValue(1.0)},
      {"prompt_digest", CanonicalValue(Digest('3'))},
      {"prompt_text", CanonicalValue(nullptr)},
      {"prompt_template_digest", CanonicalValue(Digest('2'))},
      {"prompt_template_id", CanonicalValue("select")},
      {"prompt_template_version", CanonicalValue("1")},
      {"response_digest", std::move(response_digest)},
      {"response_value", CanonicalValue(nullptr)},
      {"schema_version", CanonicalValue("manyforge.program_model_attempt.v3")},
      {"usage", success ? CanonicalValue(CanonicalValue::Object{
                              {"total_tokens", CanonicalValue(17.0)},
                          })
                        : CanonicalValue(nullptr)},
      {"validated_output_digest", std::move(validated_output_digest)},
  });
}

HeadlessApiCoreClocks Clocks() {
  auto monotonic = std::make_shared<std::int64_t>(1000);
  return {
      // 2026-08-05T00:00:00Z.
      []() { return std::int64_t{1785888000000000000LL}; },
      [monotonic]() { return ++*monotonic; },
  };
}

CanonicalValue ManagerPayloadFor(const deployment::RetainedBundle &bundle) {
  const deployment::FilesystemCanonicalEmptyRetainedBundleSource source(
      MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT);
  const auto admission = source.load_verified();
  const auto *cell_graph =
      bundle.normalized_root().find_object_member("cell_graph");
  if (cell_graph == nullptr || !cell_graph->is_object()) {
    throw std::runtime_error("test retained bundle has no cell graph");
  }
  return CanonicalValue(CanonicalValue::Object{
      {"active",
       CanonicalValue(CanonicalValue::Object{
           // The Manager's own inventory of the bundle (OD-641).
           {"alarm_resources", BuildAlarmResourceInventory(bundle)},
           {"canonical_empty", CanonicalValue(
                bundle.retained_bundle_id() == admission.retained_bundle_id() &&
                bundle.value().cell_graph.graph_revision == admission.graph_revision())},
           {"cell_graph", *cell_graph},
           {"graph_revision",
            CanonicalValue(bundle.value().cell_graph.graph_revision.value())},
           {"publication", CanonicalValue(CanonicalValue::Object{})},
           {"retained_bundle_id",
            CanonicalValue(bundle.retained_bundle_id().value())},
       })},
      {"api_version",
       CanonicalValue(std::string(kManagerSourcePayloadApiVersion))},
      {"apply", CanonicalValue(CanonicalValue::Object{})},
      {"cell_id", CanonicalValue(bundle.value().cell_graph.cell_id.value())},
      {"manager_ready", CanonicalValue(true)},
      {"runtime",
       CanonicalValue(CanonicalValue::Object{
           {"converged", CanonicalValue(true)},
           {"desired_units", CanonicalValue(CanonicalValue::Array{})},
           {"observed_units", CanonicalValue(CanonicalValue::Array{})},
       })},
  });
}

CanonicalValue ManagerPayload() {
  const deployment::FilesystemCanonicalEmptyRetainedBundleSource source(
      MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT);
  return ManagerPayloadFor(source.load_verified().retained_bundle());
}

CanonicalValue LogicalScenePayload() {
  return CanonicalValue(CanonicalValue::Object{
      {"access", CanonicalValue(CanonicalValue::Object{})},
      {"api_version",
       CanonicalValue(std::string(kLogicalSceneSourcePayloadApiVersion))},
      {"snapshot", CanonicalValue(nullptr)},
  });
}

CanonicalValue SceneRuntimePayload(const std::string &state,
                                   const std::uint64_t generation,
                                   const std::string_view cell_id = kCellId) {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kSceneRuntimeSourcePayloadApiVersion))},
      {"cell_id", CanonicalValue(std::string(cell_id))},
      {"state", CanonicalValue(CanonicalValue::Object{
                    {"api_version", CanonicalValue(std::string(
                                        kSceneRuntimeStateSnapshotApiVersion))},
                    {"error", state == "failed" ? CanonicalValue("seed failed")
                                                : CanonicalValue(nullptr)},
                    {"initialization_generation",
                     CanonicalValue(static_cast<double>(generation))},
                    {"initialization_token", CanonicalValue("scene-token")},
                    {"pose_sources", CanonicalValue(CanonicalValue::Array{})},
                    {"reason", CanonicalValue("test")},
                    {"state", CanonicalValue(state)},
                })},
  });
}

// Request keys of the test Stops: 32 lowercase hex (contract 1.4).
constexpr char kStopRequestKey[] = "40000000000000010000000000000001";
constexpr char kCollisionStopRequestKey[] = "40000000000000030000000000000001";

// Contract 1.5 integer objects of a participant and its controller goal.
CanonicalValue ParticipantIdValue(const std::uint64_t operation_id,
                                  const std::uint32_t ordinal = 1U) {
  return CanonicalValue(CanonicalValue::Object{
      {"operation_id", CanonicalValue(static_cast<double>(operation_id))},
      {"ordinal", CanonicalValue(static_cast<double>(ordinal))}});
}

CanonicalValue CommandIdValue(const std::uint64_t operation_id,
                              const std::uint32_t ordinal = 1U,
                              const std::uint32_t generation = 1U) {
  return CanonicalValue(CanonicalValue::Object{
      {"generation", CanonicalValue(static_cast<double>(generation))},
      {"operation_id", CanonicalValue(static_cast<double>(operation_id))},
      {"ordinal", CanonicalValue(static_cast<double>(ordinal))}});
}

CanonicalValue OperationJournalPayload(
    const std::string &record_kind,
    const std::string &state, const CanonicalValue &terminal_error,
    const std::optional<std::string> &control = std::nullopt,
    const std::string &resource = "resource.arm.a",
    const std::uint64_t operation_id = 1U) {
  const CanonicalValue result = control.has_value()
                                    ? CanonicalValue(CanonicalValue::Object{
                                          {"control", CanonicalValue(*control)},
                                      })
                                    : CanonicalValue(nullptr);
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.operation_journal_record.v11")},
      {"intent", CanonicalValue(CanonicalValue::Object{})},
      {"operation_state",
       CanonicalValue(CanonicalValue::Object{
           {"operation_id", CanonicalValue(static_cast<double>(operation_id))},
           {"operation_revision", CanonicalValue(1.0)},
           {"participants",
            CanonicalValue(
                CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                    {"command_id", CommandIdValue(operation_id)},
                    {"participant_id", ParticipantIdValue(operation_id)},
                    {"resources", CanonicalValue(CanonicalValue::Array{
                                      CanonicalValue(resource)})},
                    {"terminal_error", terminal_error},
                })})},
           {"program_binding_id", CanonicalValue("program-binding.test")},
           {"program_run_id", CanonicalValue(1.0)},
           {"state", CanonicalValue(state)},
           {"stop_event_id", CanonicalValue(nullptr)},
       })},
      {"record_kind", CanonicalValue(record_kind)},
      {"result", result},
      {"runtime_scale_status", CanonicalValue(nullptr)},
  });
}

// One Stop event's acceptance row as the Kernel writes it (payload
// `manyforge.stop_event.v1`, stop_event_codec): it covers participant 1 of
// operation 1.
CanonicalValue StopEventAcceptedPayload(
    const std::string &requested = "stop_all", const std::string &reason = "",
    const std::uint64_t event_id = 1U,
    const std::string &request_key = kStopRequestKey,
    const std::int64_t accepted_at_ns = 100) {
  return CanonicalValue(CanonicalValue::Object{
      {"accepted_at_ns", CanonicalValue(static_cast<double>(accepted_at_ns))},
      {"applied", CanonicalValue(requested)},
      {"attribution", CanonicalValue(CanonicalValue::Object{
                          {"assurance", CanonicalValue("unverified")},
                          {"principal_id", CanonicalValue(nullptr)},
                          {"transport", CanonicalValue("internal")},
                      })},
      {"caused_by", CanonicalValue(nullptr)},
      {"covered",
       CanonicalValue(CanonicalValue::Array{
           CanonicalValue(CanonicalValue::Object{
               {"operation_id", CanonicalValue(1.0)},
               {"participant_ordinal", CanonicalValue(1.0)},
               {"started", CanonicalValue(true)},
           }),
       })},
      {"event_id", CanonicalValue(static_cast<double>(event_id))},
      {"fence_degraded", CanonicalValue(nullptr)},
      {"group_count", CanonicalValue(0.0)},
      {"groups", CanonicalValue(CanonicalValue::Array{})},
      {"hold_change", CanonicalValue(CanonicalValue::Array{})},
      {"hold_revision_after", CanonicalValue(0.0)},
      {"program_run_id", CanonicalValue(nullptr)},
      {"reason", CanonicalValue(reason)},
      {"request_key", CanonicalValue(request_key)},
      {"requested", CanonicalValue(requested)},
      {"row", CanonicalValue("accepted")},
      {"schema_version", CanonicalValue("manyforge.stop_event.v1")},
      {"source_label", CanonicalValue("operator.test")},
      {"stale_diagnostics", CanonicalValue(CanonicalValue::Array{})},
      {"stale_total", CanonicalValue(0.0)},
      {"widen_reason", CanonicalValue("none")},
  });
}

// The completion row of the same Stop event.
CanonicalValue StopEventCompletedPayload(const std::string &result = "stopped",
                                         const std::uint64_t event_id = 1U,
                                         const std::int64_t accepted_at_ns = 100,
                                         const std::int64_t completed_at_ns = 250) {
  return CanonicalValue(CanonicalValue::Object{
      {"accepted_at_ns", CanonicalValue(static_cast<double>(accepted_at_ns))},
      {"applied", CanonicalValue("stop_all")},
      {"completed_at_ns", CanonicalValue(static_cast<double>(completed_at_ns))},
      {"covered",
       CanonicalValue(CanonicalValue::Array{
           CanonicalValue(CanonicalValue::Object{
               {"containing_stage_index", CanonicalValue(0.0)},
               {"containing_stage_kind", CanonicalValue("nominal")},
               {"error_code", result == "some_failed"
                                  ? CanonicalValue("execution_aborted")
                                  : CanonicalValue(nullptr)},
               {"escalated", CanonicalValue(result == "stopped_escalated")},
               {"operation_id", CanonicalValue(1.0)},
               {"participant_ordinal", CanonicalValue(1.0)},
               {"phase", CanonicalValue(result == "some_failed" ? "failed"
                                                                : "stopped")},
               {"started", CanonicalValue(true)},
               {"stop_path_collision", CanonicalValue(false)},
           }),
       })},
      {"event_id", CanonicalValue(static_cast<double>(event_id))},
      {"result", CanonicalValue(result)},
      {"row", CanonicalValue("completed")},
      {"schema_version", CanonicalValue("manyforge.stop_event.v1")},
  });
}

CanonicalValue WithField(const CanonicalValue &value,
                         const std::string_view key,
                         CanonicalValue replacement) {
  auto fields = value.as_object();
  for (auto &[name, field] : fields) {
    if (name == key)
      field = std::move(replacement);
  }
  return CanonicalValue(std::move(fields));
}

CanonicalValue ManagerPayloadWithIncompleteApply(
    const std::string_view phase = "runtime_convergence_pending",
    const std::string_view scoped_component = "robot-a",
    const bool empty_predecessor = false) {
  auto payload = ManagerPayload();
  auto active = *payload.find_object_member("active");
  auto graph = *active.find_object_member("cell_graph");
  graph = WithField(
      graph, "controllable_components",
      CanonicalValue(CanonicalValue::Array{CanonicalValue(
          CanonicalValue::Object{
              {"controllable_component_id", CanonicalValue("robot-a")},
              {"runtime_unit_ids", CanonicalValue(CanonicalValue::Array{
                                       CanonicalValue("runtime-a")})},
          })}));
  if (empty_predecessor) {
    graph = WithField(graph, "controllable_components",
                      CanonicalValue(CanonicalValue::Array{}));
    graph = WithField(
        graph, "runtime_units",
        CanonicalValue(CanonicalValue::Array{CanonicalValue(
            CanonicalValue::Object{
                {"runtime_unit_id", CanonicalValue("runtime-a")},
            })}));
  }
  active = WithField(active, "cell_graph", std::move(graph));
  payload = WithField(payload, "active", std::move(active));
  auto runtime = *payload.find_object_member("runtime");
  runtime = WithField(
      runtime, "desired_units",
      CanonicalValue(CanonicalValue::Array{CanonicalValue(
          CanonicalValue::Object{
              {"runtime_unit_id", CanonicalValue("runtime-a")},
          })}));
  payload = WithField(payload, "runtime", std::move(runtime));
  return WithField(
      payload, "apply",
      CanonicalValue(CanonicalValue::Object{
          {"mutation_available", CanonicalValue(true)},
          {"records",
           CanonicalValue(CanonicalValue::Array{
               CanonicalValue(CanonicalValue::Object{
                   {"apply_generation", CanonicalValue(1.0)},
                   {"apply_id", CanonicalValue(1.0)},
                   {"fence", CanonicalValue(CanonicalValue::Object{
                                 {"state", CanonicalValue("held")},
                                 {"scope", CanonicalValue(
                                      CanonicalValue::Object{
                                          {"controllable_component_ids",
                                           CanonicalValue(CanonicalValue::Array{
                                               CanonicalValue(std::string(
                                                   scoped_component))})},
                                      })},
                             })},
                   {"incomplete", CanonicalValue(true)},
                   {"phase", CanonicalValue(std::string(phase))},
               }),
           })},
          {"unavailable_reason_code", CanonicalValue(nullptr)},
      }));
}

// The runtime monitor's Stop (stop state model S14): event 2 of kind
// `runtime_collision` covering operation 1, with no Program run.
CanonicalValue RuntimeCollisionStopEventPayload(
    const std::string &reason = "runtime_collision_fault") {
  return WithField(StopEventAcceptedPayload("runtime_collision", reason, 2U,
                                            kCollisionStopRequestKey),
                   "source_label", CanonicalValue("kernel.runtime_collision"));
}

CanonicalValue JournalField(const CanonicalValue &value, const std::string &field,
                          CanonicalValue replacement) {
  auto object = value.as_object();
  const auto existing =
      std::find_if(object.begin(), object.end(),
                   [&](const auto &row) { return row.first == field; });
  if (existing == object.end())
    object.emplace_back(field, std::move(replacement));
  else
    existing->second = std::move(replacement);
  return CanonicalValue(std::move(object));
}

CanonicalValue CapturedState(const CanonicalValue &state) {
  auto participants = Member(state, "participants").as_array();
  for (auto &participant : participants) {
    if (!participant.find_object_member("participant_id"))
      participant = JournalField(participant, "participant_id", ParticipantIdValue(1U));
    participant = JournalField(participant, "execution_scope", CanonicalValue(CanonicalValue::Object{
        {"node_instance_id", CanonicalValue("move")},
        {"node_attempt_id", CanonicalValue(1.0)}}));
  }
  return JournalField(JournalField(state, "participants", CanonicalValue(std::move(participants))),
                   "journal_capture_order", CanonicalValue("1"));
}

// A published typed error (LinkError) in its canonical JSON form.
CanonicalValue TypedErrorValue(const std::string &code,
                               const std::optional<std::string> &reason = std::nullopt) {
  auto value = core::ErrorCanonicalValue(core::MakeError(code));
  if (reason.has_value())
    value = JournalField(value, "reason", CanonicalValue(*reason));
  return value;
}

CanonicalValue CollisionFailure() {
  return TypedErrorValue("execution_aborted", "runtime_collision_fault");
}

CanonicalValue CapturedOperation(const std::string &resource,
                                  const CanonicalValue &error) {
  auto payload = OperationJournalPayload("state_observed", "intervention_required",
                                         error, std::nullopt, resource);
  return JournalField(JournalField(payload, "operation_state",
                              CapturedState(Member(payload, "operation_state"))), "api_version",
                   CanonicalValue("manyforge.operation_journal_record.v11"));
}
// The operation's state row the Kernel writes after a Stop event row
// (`state_observed`, intent.transition_reason `stop_accepted`,
// `stop_participant_completed` or `stop_terminal_committed`): Stop event
// `stop_event_id` covers its one participant, which holds `resource`.
CanonicalValue StopStateRow(const std::string &transition_reason,
                            const std::string &state,
                            const std::string &resource,
                            const std::uint64_t stop_event_id = 2U) {
  auto payload = OperationJournalPayload("state_observed", state,
                                         CanonicalValue(nullptr), std::nullopt,
                                         resource);
  payload = JournalField(payload, "intent",
                         CanonicalValue(CanonicalValue::Object{
                             {"transition_reason", CanonicalValue(transition_reason)}}));
  auto operation = Member(payload, "operation_state");
  auto participants = Member(operation, "participants").as_array();
  participants.front() = JournalField(
      participants.front(), "stop",
      CanonicalValue(CanonicalValue::Object{
          {"attempt", CanonicalValue(1.0)},
          {"attribution_class", CanonicalValue("program_own")},
          {"containing_stage_id", CanonicalValue(nullptr)},
          {"containing_stage_index", CanonicalValue(nullptr)},
          {"escalated", CanonicalValue(false)},
          {"mode", CanonicalValue("fault")},
          {"phase", CanonicalValue(state == "stopped" ? "stopped" : "stopping")},
          {"plan_digest", CanonicalValue(nullptr)},
          {"stop_event_id", CanonicalValue(static_cast<double>(stop_event_id))},
      }));
  operation = JournalField(operation, "participants",
                           CanonicalValue(std::move(participants)));
  operation = JournalField(operation, "stop_event_id",
                           CanonicalValue(static_cast<double>(stop_event_id)));
  return JournalField(payload, "operation_state", operation);
}

void IngestJournalEvent(HeadlessApiCore &core, const CanonicalValue &payload,
                        const std::uint64_t sequence) {
  // Stop event rows name neither a request key nor an operation.
  const auto *row = payload.find_object_member("row");
  const bool stop = row != nullptr;
  const auto kind =
      stop ? "stop_event_" + row->as_string() : Text(payload, "record_kind");
  const auto result = core.IngestOperationEvent(
      sequence, kind, std::nullopt,
      stop ? std::nullopt
           : std::optional<std::uint64_t>(
                 Unsigned(Member(payload, "operation_state"), "operation_id")),
      stop ? std::nullopt : std::optional<std::uint64_t>(1U), 300 + sequence,
      1786096800000000007LL, payload,
      content_identity::sha256_digest(
          content_identity::canonical_json(payload)));
  EXPECT_EQ(Text(result, "status"), "ingested");
}

// OD-205 (b): the runtime monitor's Stop as the operations table names it.
CanonicalValue RuntimeMonitorStop(
    const std::string &reason = "runtime_collision_fault") {
  return CanonicalValue(CanonicalValue::Object{
      {"reason", CanonicalValue(reason)},
      {"request_key", CanonicalValue(kCollisionStopRequestKey)},
      {"source_label", CanonicalValue("kernel.runtime_collision")},
  });
}

// The operations-table entry the Kernel lists for operation `state` (within
// the table's bounds).
CanonicalValue OperationTableEntry(
    const CanonicalValue &state,
    CanonicalValue pending_control = CanonicalValue(nullptr),
    CanonicalValue runtime_monitor_stop = CanonicalValue(nullptr)) {
  std::set<std::string> union_of_resources;
  CanonicalValue::Array participants;
  // The Kernel's table carries the error's typed reason (OD-518 D-C4).
  const auto reason_of = [](const CanonicalValue &error) {
    const auto *reason = error.find_object_member("reason");
    return reason ? *reason : CanonicalValue(nullptr);
  };
  for (const auto &participant : Array(state, "participants")) {
    for (const auto &resource : Array(participant, "resources"))
      union_of_resources.insert(resource.as_string());
    const auto *state_member = participant.find_object_member("state");
    const auto *error = participant.find_object_member("terminal_error");
    const bool has_error = error != nullptr && !error->is_null();
    const auto *scope = participant.find_object_member("execution_scope");
    CanonicalValue fact(nullptr);
    if (const auto *source = participant.find_object_member("terminal_fact");
        source != nullptr && !source->is_null()) {
      const auto &fact_error = Member(*source, "error");
      fact = CanonicalValue(CanonicalValue::Object{
          {"effect", Member(*source, "effect")},
          {"error", CanonicalValue(fact_error.is_null()                ? "none"
                                   : has_error && fact_error == *error ? "same"
                                                                      : "different")},
          {"kind", Member(*source, "kind")},
      });
    }
    participants.emplace_back(CanonicalValue::Object{
        {"execution_scope", CanonicalValue(scope != nullptr && !scope->is_null())},
        {"state", state_member ? *state_member : Member(state, "state")},
        {"terminal_error",
         has_error ? CanonicalValue(CanonicalValue::Object{{"reason", reason_of(*error)}})
                   : CanonicalValue(nullptr)},
        {"terminal_fact", std::move(fact)},
    });
  }
  CanonicalValue::Array resources;
  for (const auto &resource : union_of_resources) {
    if (resources.size() == 16U) break;
    resources.emplace_back(resource);
  }
  CanonicalValue terminal_error(nullptr);
  const auto &first = Array(state, "participants").front();
  if (const auto *error = first.find_object_member("terminal_error");
      error != nullptr && !error->is_null()) {
    CanonicalValue::Object typed{{"code", Member(*error, "code")}};
    if (const auto reason = reason_of(*error); !reason.is_null())
      typed.emplace_back("reason", reason);
    terminal_error = CanonicalValue(std::move(typed));
  }
  return CanonicalValue(CanonicalValue::Object{
      {"complete", CanonicalValue(true)},
      {"operation_id", Member(state, "operation_id")},
      {"operation_revision", Member(state, "operation_revision")},
      {"participants", CanonicalValue(std::move(participants))},
      {"pending_control", std::move(pending_control)},
      {"program_binding_id", Member(state, "program_binding_id")},
      {"program_run_id", Member(state, "program_run_id")},
      {"resource_total", CanonicalValue(static_cast<double>(union_of_resources.size()))},
      {"resources", CanonicalValue(std::move(resources))},
      {"runtime_monitor_stop", std::move(runtime_monitor_stop)},
      {"state", Member(state, "state")},
      {"stop_event_id", Member(state, "stop_event_id")},
      {"terminal_error", std::move(terminal_error)},
  });
}

// One observation of the operations table with `entries` listed out of
// `total` (default: all of them).
CanonicalValue ObserveOperationTable(HeadlessApiCore &core,
                                     CanonicalValue::Array entries,
                                     std::optional<std::size_t> total = std::nullopt) {
  static std::uint64_t change = 0U;
  const auto count = total.value_or(entries.size());
  return core.ObserveOperationTable(CanonicalValue(CanonicalValue::Object{
      {"change", CanonicalValue(static_cast<double>(++change))},
      {"faulted", CanonicalValue(std::move(entries))},
      {"faulted_total", CanonicalValue(static_cast<double>(count))},
  }));
}

// The operation of a journal row, observed as the Kernel lists it: only
// while its state raises an alarm.
CanonicalValue ObserveOperationRow(HeadlessApiCore &core, const CanonicalValue &payload) {
  const auto &state = Member(payload, "operation_state");
  const auto name = Text(state, "state");
  const bool listed = name == "failed" || name == "interrupted" ||
                      name == "intervention_required";
  return ObserveOperationTable(
      core, listed ? CanonicalValue::Array{OperationTableEntry(state)} : CanonicalValue::Array{});
}

/// Feeds one core's mirror of the Manager's status stream (OD-216) as the
/// stream's follower does: the first frame is a snapshot, then whole
/// sections, each on a new tick. A section's generation rises only when its
/// payload changes, as the Manager's does.
class ManagerStatusFeed final {
public:
  explicit ManagerStatusFeed(HeadlessApiCore &core) : core_(core) {}

  void Section(const std::string_view name, const CanonicalValue &payload) {
    if (!connected_) {
      static_cast<void>(
          core_.ApplyManagerStatusFrame(test::StatusSnapshotFrame(++tick_)));
      connected_ = true;
    }
    auto &[generation, last] = sections_[std::string(name)];
    if (generation == 0U || !(last == payload)) {
      ++generation;
      last = payload;
    }
    static_cast<void>(core_.ApplyManagerStatusFrame(
        test::StatusSectionFrame(name, generation, payload, ++tick_)));
  }

private:
  HeadlessApiCore &core_;
  std::uint64_t tick_{};
  bool connected_{};
  std::map<std::string, std::pair<std::uint64_t, CanonicalValue>> sections_;
};

void PublishHealthySources(ManagerStatusFeed &status,
                           const std::string &scene_state,
                           const std::uint64_t scene_generation = 1U) {
  status.Section("manager", ManagerPayload());
  status.Section("logical_scene", LogicalScenePayload());
  status.Section("scene_runtime",
                 SceneRuntimePayload(scene_state, scene_generation));
}

void PublishManagerApplyTransition(
    ManagerStatusFeed &status,
    const std::string_view phase = "runtime_convergence_pending",
    const std::string_view scoped_component = "robot-a",
    const bool empty_predecessor = false) {
  status.Section("manager",
                 ManagerPayloadWithIncompleteApply(phase, scoped_component,
                                                   empty_predecessor));
}

/// The successive configurations of the alarm-registry fixture cell: one
/// Lite6, two same-type Lite6 instances, and the canonical-empty
/// configuration without controlled components.
struct RegistryConfigurations final {
  std::shared_ptr<const deployment::RetainedBundle> single;
  std::shared_ptr<const deployment::RetainedBundle> dual;
  std::shared_ptr<const deployment::RetainedBundle> empty;
};

RegistryConfigurations LoadRegistryConfigurations() {
  std::ifstream stream(MANYFORGE_HEADLESS_TEST_ALARM_REGISTRY_BUNDLE_IDS_FILE,
                       std::ios::binary);
  std::string single_id;
  std::string dual_id;
  std::string empty_id;
  if (!stream || !std::getline(stream, single_id) ||
      !std::getline(stream, dual_id) || !std::getline(stream, empty_id)) {
    throw std::runtime_error("alarm registry fixture bundle IDs are missing");
  }
  const deployment::FilesystemVerifiedRetainedBundleSource source(
      MANYFORGE_HEADLESS_TEST_ALARM_REGISTRY_PACKAGE_ROOT);
  RegistryConfigurations result{
      source.get_verified(core::RetainedBundleId(single_id)),
      source.get_verified(core::RetainedBundleId(dual_id)),
      source.get_verified(core::RetainedBundleId(empty_id))};
  if (result.single == nullptr || result.dual == nullptr ||
      result.empty == nullptr ||
      !result.empty->value().cell_graph.controllable_components.empty()) {
    throw std::runtime_error("alarm registry fixture bundles are missing");
  }
  return result;
}

/// The exact Kernel resources a configuration's control bindings name.
std::vector<std::string> ResourceIds(const deployment::RetainedBundle &bundle) {
  std::set<std::string> resources;
  for (const auto &binding : bundle.value().cell_graph.control_bindings) {
    for (const auto &resource : binding.resource_bindings) {
      resources.insert(resource.resource_id.value());
    }
  }
  return {resources.begin(), resources.end()};
}

HeadlessApiCoreConfig RegistryConfig(const TemporaryDirectory &directory,
                                     std::string application_start_id) {
  return Config(directory, std::move(application_start_id),
                MANYFORGE_HEADLESS_TEST_ALARM_REGISTRY_PACKAGE_ROOT);
}

/// Manager publishes `bundle` as the active configuration.
void PublishActiveConfiguration(ManagerStatusFeed &status,
                                const deployment::RetainedBundle &bundle) {
  status.Section("manager", ManagerPayloadFor(bundle));
}

const CanonicalValue &OnlyAlarm(const CanonicalValue &snapshot) {
  const auto &alarms = Array(snapshot, "alarms");
  if (alarms.size() != 1U) {
    throw std::runtime_error("expected one alarm");
  }
  return alarms.front();
}

constexpr std::string_view kAlarmScopeDefinition =
    "manyforge.runtime.alarm_scope_unavailable";

/// The alarm-scope condition record, if the snapshot holds one.
const CanonicalValue *ScopeAlarm(const CanonicalValue &snapshot) {
  for (const auto &alarm : Array(snapshot, "alarms")) {
    if (Text(alarm, "definition_id") == kAlarmScopeDefinition) {
      return &alarm;
    }
  }
  return nullptr;
}

/// Subjects the active alarm-scope condition names as refused; empty when it
/// is absent or has returned to normal.
std::set<std::string> RefusedSubjects(const CanonicalValue &snapshot) {
  std::set<std::string> subjects;
  const auto *alarm = ScopeAlarm(snapshot);
  if (alarm == nullptr ||
      !std::get<bool>(Member(*alarm, "active").storage())) {
    return subjects;
  }
  for (const auto &refused :
       Array(Member(*alarm, "details"), "refused_conditions")) {
    subjects.insert(Text(Member(refused, "subject"), "subject_id"));
  }
  return subjects;
}

std::size_t HistoryCount(HeadlessApiCore &core) {
  return Array(core.HistoryPage(HistorianQuery{}), "events").size();
}

TEST(HeadlessApiCore,
     MissingOwnersRemainUnknownWithoutFabricatingAProviderCondition) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto runtime = core.RuntimeSnapshot();
  EXPECT_FALSE(std::get<bool>(Member(runtime, "complete").storage()));
  try {
    static_cast<void>(core.NodeEnvironmentProjection());
    FAIL() << "missing Manager selection produced a node environment";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "node_environment_projection_unavailable");
  }
  try {
    static_cast<void>(core.SourceModelProjection());
    FAIL() << "missing Manager selection produced a source model";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "source_model_projection_unavailable");
  }
  try {
    static_cast<void>(core.ViewerModelUrdf());
    FAIL() << "missing Manager selection produced a viewer model";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "viewer_model_asset_unavailable");
  }
  try {
    static_cast<void>(core.AssistantModeProjection("composer-assistant"));
    FAIL() << "missing Manager selection produced an assistant mode";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "assistant_mode_projection_unavailable");
  }

  const auto alarms = core.AlarmSnapshot();
  EXPECT_TRUE(Array(alarms, "alarms").empty());
  EXPECT_FALSE(std::get<bool>(Member(alarms, "reconciled").storage()));
}

TEST(HeadlessApiCore, ComponentFrameLookupUsesVerifiedRetainedPaths) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto &bundle = *configurations.single;
  ASSERT_EQ(bundle.value().compiled_products.symbol_role_maps.size(), 1U);
  deployment::FilesystemVerifiedRetainedModelMapSource maps(
      MANYFORGE_HEADLESS_TEST_ALARM_REGISTRY_PACKAGE_ROOT, directory.artifacts());
  const auto model_map = maps.get_verified(deployment::RetainedModelMapQuery{
      bundle.retained_bundle_id(), bundle.value().compiled_products.symbol_role_maps.front().product_id});
  ASSERT_TRUE(model_map.has_value());
  const deployment::CompositionComponentModelFrame *frame = nullptr;
  for (const auto &path : model_map->frame_paths()) {
    frame = std::get_if<deployment::CompositionComponentModelFrame>(&path.terminal_frame);
    if (frame != nullptr) break;
  }
  ASSERT_NE(frame, nullptr);
  auto payload = ManagerPayloadFor(bundle);
  auto active = Member(payload, "active");
  active = JournalField(active, "publication", CanonicalValue(CanonicalValue::Object{
      {"transaction", CanonicalValue(CanonicalValue::Object{
          {"kind", CanonicalValue("named_apply")}, {"apply_id", CanonicalValue(1.0)},
          {"apply_generation", CanonicalValue(1.0)}})}}));
  const CanonicalValue prepared(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.prepared_activation_input.v8")},
      {"retained_bundle_id", Member(active, "retained_bundle_id")},
      {"graph_revision", Member(active, "graph_revision")}});
  payload = JournalField(payload, "active", active);
  payload = JournalField(payload, "apply", CanonicalValue(CanonicalValue::Object{
      {"records", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
          {"apply_id", CanonicalValue(1.0)}, {"apply_generation", CanonicalValue(1.0)},
          {"terminal_state", CanonicalValue("succeeded")}, {"incomplete", CanonicalValue(false)},
          {"prepared_activation", prepared}})})}}));
  HeadlessApiCore api(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(api);
  PublishHealthySources(manager_status, "open");
  manager_status.Section("manager", payload);
  const auto request = [&](std::string component, std::string name) {
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.component_frame_lookup.v1")},
        {"retained_bundle_id", Member(active, "retained_bundle_id")},
        {"graph_revision", Member(active, "graph_revision")},
        {"frame", CanonicalValue(CanonicalValue::Object{
            {"component_id", CanonicalValue(std::move(component))},
            {"frame_id", CanonicalValue(std::move(name))}})}});
  };
  const auto component = frame->controllable_component_id.value();
  const auto frame_id = frame->frame_role_id.value();
  const auto result = api.LookupComponentFrame(request(component, frame_id));
  EXPECT_TRUE(std::get<bool>(Member(result, "exists").storage()));
  EXPECT_EQ(Text(result, "schema_version"), "manyforge.component_frame_lookup_result.v1");
  EXPECT_EQ(Member(result, "frame"), Member(request(component, frame_id), "frame"));
  for (const auto &[bad_component, bad_frame, expected] :
       std::vector<std::tuple<std::string, std::string, std::string>>{
           {"not_present", frame_id, "component_reference_missing"},
           {component, "not_present", "frame_missing"}}) {
    try {
      static_cast<void>(api.LookupComponentFrame(request(bad_component, bad_frame)));
      FAIL() << "absent component or frame was accepted";
    } catch (const OperatorAlarmError &error) {
      EXPECT_EQ(error.code(), expected);
    }
  }
}

// ---- The Manager's run-start object (OD-497 (20) M1) ----

/// A Manager value of `bundle` naming Apply `apply_id` (no Program selected)
/// whose record ended `terminal_state`; `ready`: the runtime converged and
/// the Manager is ready.
CanonicalValue RunStartPayload(const deployment::RetainedBundle &bundle,
                               const bool ready, const double apply_id = 3.0,
                               const std::string &terminal_state = "succeeded") {
  auto payload = ManagerPayloadFor(bundle);
  auto active = Member(payload, "active");
  active = JournalField(active, "publication", CanonicalValue(CanonicalValue::Object{
      {"publication_generation", CanonicalValue(apply_id - 1.0)},
      {"transaction", CanonicalValue(CanonicalValue::Object{
          {"kind", CanonicalValue("named_apply")},
          {"apply_id", CanonicalValue(apply_id)},
          {"apply_generation", CanonicalValue(1.0)}})}}));
  const CanonicalValue prepared(CanonicalValue::Object{
      {"schema_version",
       CanonicalValue(std::string(deployment::kPreparedActivationInputSchemaVersion))},
      {"prepared_activation_id", CanonicalValue(Digest('a'))},
      {"retained_bundle_id", Member(active, "retained_bundle_id")},
      {"graph_revision", Member(active, "graph_revision")},
      {"origin", CanonicalValue(CanonicalValue::Object{
                     {"kind", CanonicalValue("scenario")},
                     {"scenario_id", CanonicalValue("new_scenario")},
                     {"project_path", CanonicalValue("/fixtures/new_scenario.scenario")},
                     {"source_document_digest", CanonicalValue(Digest('b'))}})},
      {"deployment_revision", CanonicalValue(Digest('c'))},
      {"program_revision", CanonicalValue(nullptr)},
      {"program_outcome", CanonicalValue(CanonicalValue::Object{
                              {"kind", CanonicalValue("no_program")}})}});
  payload = JournalField(payload, "active", active);
  payload = JournalField(payload, "apply", CanonicalValue(CanonicalValue::Object{
      {"records", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
          {"apply_id", CanonicalValue(apply_id)},
          {"apply_generation", CanonicalValue(1.0)},
          {"terminal_state", CanonicalValue(terminal_state)},
          {"incomplete", CanonicalValue(false)},
          {"intent_digest", CanonicalValue(Digest('d'))},
          {"scene_initialization", CanonicalValue("preserve")},
          {"prepared_activation", prepared}})})}}));
  if (!ready) {
    payload = JournalField(payload, "manager_ready", CanonicalValue(false));
    payload = JournalField(payload, "runtime",
                           JournalField(Member(payload, "runtime"), "converged",
                                        CanonicalValue(false)));
  }
  return payload;
}

std::shared_ptr<const OwnManagerSection> OwnSection(const std::uint64_t generation,
                                                    CanonicalValue payload) {
  return std::make_shared<const OwnManagerSection>(OwnManagerSection{
      generation, 7, std::make_shared<const CanonicalValue>(std::move(payload))});
}

/// The Manager's runtime root before M1 (its own sections; the scene ones
/// are not read by these reads).
CanonicalValue OwnRoot(const std::shared_ptr<const OwnManagerSection> &section) {
  std::array<std::optional<OwnedSectionValue>, 3> sections;
  if (section != nullptr)
    sections[0] = OwnedSectionValue{section->generation, section->observed_at_ns,
                                    *section->payload};
  return OwnerRuntimeRoot(
      std::max<std::uint64_t>(section != nullptr ? section->generation : 0U, 1U),
      sections);
}

AppliedProgramProjectionConfig ManagerProjectionConfig(
    const TemporaryDirectory &directory,
    std::filesystem::path package_root = MANYFORGE_HEADLESS_TEST_ALARM_REGISTRY_PACKAGE_ROOT) {
  return {std::move(package_root),
          directory.artifacts(),
          MANYFORGE_HEADLESS_TEST_NODE_CATALOG,
          MANYFORGE_HEADLESS_TEST_NODE_ENVIRONMENT_MANIFEST,
          std::string(kCellId),
          "manager",
          "3f9a0000000000a1"};
}

/// A read's value, or its refusal's typed error as JSON.
using ReadOutcome = std::pair<std::optional<CanonicalValue>, std::string>;

template <class Read> ReadOutcome Outcome(Read &&read) {
  try {
    return {read(), std::string()};
  } catch (const core::TypedError &error) {
    return {std::nullopt, error.what()};
  } catch (const std::exception &error) {
    return {std::nullopt, std::string("untyped: ") + error.what()};
  }
}

std::string Describe(const ReadOutcome &outcome) {
  return outcome.first.has_value() ? content_identity::canonical_json(*outcome.first)
                                   : outcome.second;
}

/// The input of the run-start object `read` misses (it must miss).
template <class Read> RunStartMissing MissingOf(Read &&read) {
  try {
    static_cast<void>(read());
  } catch (const RunStartMissing &missing) {
    return missing;
  }
  ADD_FAILURE() << "the read did not miss its run-start object";
  return {};
}

/// A Headless read as HeadlessApiCore makes it (WithAppliedRunStart): a
/// missing run-start object is built (const: outside the core lock) and
/// installed, then the read is made again.
template <class Read>
CanonicalValue Answered(AppliedProgramProjection &projection, Read &&read) {
  try {
    return read();
  } catch (const RunStartMissing &missing) {
    const auto &unlocked = std::as_const(projection);
    EXPECT_TRUE(projection.InstallRunStart(unlocked.BuildRunStart(missing), missing));
    return read();
  }
}

TEST(AppliedRunStart, AnswersEveryReadAsTheProjectionOfTheOwnRootDid) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto &bundle = *configurations.single;
  deployment::FilesystemVerifiedRetainedModelMapSource maps(
      MANYFORGE_HEADLESS_TEST_ALARM_REGISTRY_PACKAGE_ROOT, directory.artifacts());
  const auto model_map = maps.get_verified(deployment::RetainedModelMapQuery{
      bundle.retained_bundle_id(), bundle.value().compiled_products.symbol_role_maps.front().product_id});
  ASSERT_TRUE(model_map.has_value());
  const deployment::CompositionComponentModelFrame *frame = nullptr;
  for (const auto &path : model_map->frame_paths()) {
    frame = std::get_if<deployment::CompositionComponentModelFrame>(&path.terminal_frame);
    if (frame != nullptr) break;
  }
  ASSERT_NE(frame, nullptr);
  const auto bundle_id = CanonicalValue(bundle.retained_bundle_id().value());
  const auto graph_revision = CanonicalValue(bundle.value().cell_graph.graph_revision.value());
  const auto lookup = [&](std::string component, std::string name) {
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.component_frame_lookup.v1")},
        {"retained_bundle_id", bundle_id},
        {"graph_revision", graph_revision},
        {"frame", CanonicalValue(CanonicalValue::Object{
                      {"component_id", CanonicalValue(std::move(component))},
                      {"frame_id", CanonicalValue(std::move(name))}})}});
  };
  const std::vector<std::pair<std::string, std::optional<CanonicalValue>>> reads{
      {"applied_selection", std::nullopt},
      {"applied_status", std::nullopt},
      {"committed_activation", std::nullopt},
      {"applied_program", CanonicalValue(CanonicalValue::Object{
                              {"program_revision", CanonicalValue("program.other")}})},
      {"applied_binding", CanonicalValue(CanonicalValue::Object{
                              {"program_binding_id", CanonicalValue("binding.other")}})},
      {"component_frame_lookup",
       lookup(frame->controllable_component_id.value(), frame->frame_role_id.value())},
      {"component_frame_lookup", lookup("not_present", frame->frame_role_id.value())},
      {"component_frame_lookup",
       lookup(frame->controllable_component_id.value(), "not_present")},
      {"component_frame_lookup", CanonicalValue(CanonicalValue::Object{})},
      {"program_frame_facts",
       CanonicalValue(CanonicalValue::Object{
           {"graph_revision", graph_revision},
           {"program_binding_id", CanonicalValue("binding.other")},
           {"program_revision", CanonicalValue("program.other")},
           {"record_digest", CanonicalValue(Digest('d'))},
           {"retained_bundle_id", bundle_id}})},
      {"node_environment", std::nullopt},
  };
  // The reads before M1: the projection of the own root, as Headless reads
  // it (one instance: its node environment counter counts the selection's
  // reads too, as the reader's does).
  AppliedProgramProjection projection(ManagerProjectionConfig(directory));
  const auto headless_read = [&](const CanonicalValue &root, const std::string &kind,
                                 const std::optional<CanonicalValue> &members) {
    if (kind == "applied_selection") return projection.Selection(root, false);
    if (kind == "applied_status") return projection.Status(root, false);
    if (kind == "committed_activation") return projection.CommittedActivation(root, false);
    if (kind == "applied_program")
      return projection.Program(root, Text(*members, "program_revision"));
    if (kind == "applied_binding")
      return projection.Binding(root, Text(*members, "program_binding_id"));
    if (kind == "component_frame_lookup")
      return projection.ComponentFrameLookup(root, *members);
    if (kind == "program_frame_facts") return projection.ActiveFrameFacts(root, *members);
    return projection.NodeEnvironment(root);
  };
  const auto before = [&](const CanonicalValue &root, const std::string &kind,
                          const std::optional<CanonicalValue> &members) {
    return Answered(projection, [&] { return headless_read(root, kind, members); });
  };
  std::atomic<std::shared_ptr<const AppliedRunStart>> current;
  AppliedRunStartReader reader(ManagerProjectionConfig(directory), current);
  AppliedRunStartReader l2_reader(ManagerProjectionConfig(directory), current);
  AppliedProgramProjection l2_projection(ManagerProjectionConfig(directory));
  // A ready Apply, the runtime not converged, the record not succeeded, no
  // named Apply, no value yet, another Apply, and the first again.
  const std::vector<std::shared_ptr<const OwnManagerSection>> sections{
      OwnSection(1U, RunStartPayload(bundle, true)),
      OwnSection(2U, RunStartPayload(bundle, false)),
      OwnSection(3U, RunStartPayload(bundle, true, 3.0, "failed")),
      OwnSection(4U, ManagerPayloadFor(bundle)),
      nullptr,
      OwnSection(5U, RunStartPayload(bundle, true, 4.0)),
      OwnSection(6U, RunStartPayload(bundle, true)),
  };
  std::size_t answered = 0U;
  for (const auto &section : sections) {
    const auto root = OwnRoot(section);
    for (const auto &[kind, members] : reads) {
      const auto expected = Outcome([&] { return before(root, kind, members); });
      const auto actual = Outcome([&] { return reader.Read(kind, members, section, false, true); });
      EXPECT_EQ(actual, expected) << kind << " of section "
                                  << (section != nullptr ? section->generation : 0U)
                                  << ": " << Describe(actual) << " != " << Describe(expected);
      if (expected.first.has_value()) ++answered;
      if (kind == "node_environment") continue;  // counted above
      // As L2 carries it.
      const auto expected_l2 = Outcome([&] {
        return L2RunStartValue(kind, before(root, kind, members),
                               l2_projection.InstalledEnvironmentDigest());
      });
      const auto actual_l2 =
          Outcome([&] { return l2_reader.Read(kind, members, section, true, true); });
      EXPECT_EQ(actual_l2, expected_l2) << kind << " (L2): " << Describe(actual_l2)
                                        << " != " << Describe(expected_l2);
    }
  }
  // Status, committed activation and the frame lookup answer.
  EXPECT_GE(answered, 6U);
}

TEST(AppliedRunStart, LinkReadsNeverBuildNorAnswerFromAnotherPublication) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto &bundle = *configurations.single;
  std::atomic<std::shared_ptr<const AppliedRunStart>> current;
  AppliedRunStartReader worker(ManagerProjectionConfig(directory), current);
  AppliedRunStartReader link(ManagerProjectionConfig(directory), current);
  const auto first = OwnSection(1U, RunStartPayload(bundle, true));
  // The link thread never builds: without the publication's object its read
  // misses (the daemon hands it to the worker), and nothing is installed.
  const auto missing =
      MissingOf([&] { return link.Read("applied_status", std::nullopt, first, false, false); });
  EXPECT_EQ(missing.generation, 1U);
  EXPECT_EQ(current.load(), nullptr);
  static_cast<void>(MissingOf(
      [&] { return link.Read("node_environment", std::nullopt, first, false, false); }));
  EXPECT_EQ(current.load(), nullptr);
  // A refusal of the live facts needs no object: answered at once.
  const auto failed = OwnSection(2U, RunStartPayload(bundle, true, 3.0, "failed"));
  EXPECT_FALSE(Outcome([&] {
                 return link.Read("applied_status", std::nullopt, failed, false, false);
               }).first.has_value());
  EXPECT_EQ(current.load(), nullptr);

  // Built at the publication (the run-start worker), then read by the link.
  worker.Refresh(*first);
  const auto built = current.load();
  ASSERT_NE(built, nullptr);
  EXPECT_EQ(Text(link.Read("applied_status", std::nullopt, first, false, false),
                 "record_digest"),
            Digest('d'));
  static_cast<void>(Outcome(
      [&] { return link.Read("node_environment", std::nullopt, first, false, false); }));
  EXPECT_EQ(current.load(), built);
  // A later value of the same publication (the runtime left convergence)
  // keeps it; a refresh of it builds nothing.
  const auto later = OwnSection(3U, RunStartPayload(bundle, false));
  worker.Refresh(*later);
  static_cast<void>(Outcome(
      [&] { return link.Read("node_environment", std::nullopt, later, false, false); }));
  EXPECT_EQ(current.load(), built);

  // Another Apply: the link's read misses rather than answer from the
  // previous publication's object.
  const auto next = OwnSection(4U, RunStartPayload(bundle, true, 4.0));
  static_cast<void>(
      MissingOf([&] { return link.Read("applied_status", std::nullopt, next, false, false); }));
  EXPECT_EQ(current.load(), built);
  // The worker answers it, building once; its refresh then reuses the
  // installed object, as does the link.
  static_cast<void>(worker.Read("applied_status", std::nullopt, next, false, true));
  const auto rebuilt = current.load();
  ASSERT_NE(rebuilt, nullptr);
  EXPECT_NE(rebuilt, built);
  worker.Refresh(*next);
  static_cast<void>(link.Read("applied_status", std::nullopt, next, false, false));
  EXPECT_EQ(current.load(), rebuilt);
  // A worker read of an older value answers it without replacing the newer
  // object.
  const auto status = worker.Read("applied_status", std::nullopt, first, false, true);
  EXPECT_EQ(Text(status, "record_digest"), Digest('d'));
  EXPECT_EQ(current.load(), rebuilt);
}

TEST(AppliedRunStart, HeadlessReadsNeverBuildAndInstallOnlyThePublicationRead) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto &bundle = *configurations.single;
  std::atomic<std::shared_ptr<const AppliedRunStart>> current;
  AppliedProgramProjection projection(ManagerProjectionConfig(directory), current);
  AppliedProgramProjection other(ManagerProjectionConfig(directory), current);
  const auto root = OwnRoot(OwnSection(1U, RunStartPayload(bundle, true)));
  // Under the core lock a read only misses: it builds nothing.
  const auto missing = MissingOf([&] { return projection.Status(root); });
  ASSERT_NE(missing.manager_payload, nullptr);
  EXPECT_EQ(current.load(), nullptr);
  // The build reads only the immutable sources (const: outside the lock).
  const auto built = std::as_const(projection).BuildRunStart(missing);
  ASSERT_NE(built, nullptr);
  EXPECT_EQ(current.load(), nullptr);
  // A publication other than the one read is not installed.
  const auto next = OwnRoot(OwnSection(2U, RunStartPayload(bundle, true, 4.0)));
  const auto next_missing = MissingOf([&] { return projection.Status(next); });
  EXPECT_FALSE(projection.InstallRunStart(built, next_missing));
  EXPECT_EQ(current.load(), nullptr);
  // Installed for the publication still read: answered from it.
  EXPECT_TRUE(projection.InstallRunStart(built, missing));
  EXPECT_EQ(current.load(), built);
  const auto status = projection.Status(root);
  EXPECT_EQ(Text(status, "record_digest"), Digest('d'));
  // A second build of the same publication (another reader's) keeps the
  // installed one; another reader answers from it.
  EXPECT_TRUE(other.InstallRunStart(std::as_const(other).BuildRunStart(missing), missing));
  EXPECT_EQ(current.load(), built);
  EXPECT_EQ(other.Status(root), status);
  EXPECT_EQ(Outcome([&] { return other.CommittedActivation(root, false); }),
            Outcome([&] { return projection.CommittedActivation(root, false); }));
  // The node environment's reads of the same publication (the runtime left
  // convergence) keep it.
  const auto unconverged = OwnRoot(OwnSection(3U, RunStartPayload(bundle, false)));
  static_cast<void>(Outcome([&] { return other.NodeEnvironment(unconverged); }));
  EXPECT_EQ(current.load(), built);
  // The refusals of the live facts are made per read, without an object.
  const auto failed = OwnRoot(OwnSection(4U, RunStartPayload(bundle, true, 4.0, "failed")));
  EXPECT_FALSE(Outcome([&] { return other.Status(failed); }).first.has_value());
  EXPECT_FALSE(Outcome([&] { return other.Status(unconverged); }).first.has_value());
}

TEST(AppliedRunStart, NodeEnvironmentCounterRisesWithEachChangeOfTheAnsweredEnvironment) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto &bundle = *configurations.single;
  // Environment A: the runtime not converged; B: converged (another digest).
  const auto section_a = OwnSection(1U, RunStartPayload(bundle, false));
  const auto section_b = OwnSection(2U, RunStartPayload(bundle, true));
  const auto generation_of = [](const CanonicalValue &environment) {
    return Member(Member(environment, "source"), "projection_generation");
  };
  const auto digest_of = [](const CanonicalValue &environment) {
    return Text(Member(environment, "source"), "source_content_digest");
  };
  // Headless: direct A, a selection of B refused before its environment
  // (no Program selected: not counted), direct B, direct A.
  AppliedProgramProjection projection(ManagerProjectionConfig(directory));
  const auto root_a = OwnRoot(section_a);
  const auto root_b = OwnRoot(section_b);
  const auto a = Answered(projection, [&] { return projection.NodeEnvironment(root_a); });
  EXPECT_EQ(generation_of(a), CanonicalValue(1.0));
  EXPECT_FALSE(Outcome([&] {
                 return Answered(projection, [&] { return projection.Selection(root_b); });
               }).first.has_value());
  const auto b = Answered(projection, [&] { return projection.NodeEnvironment(root_b); });
  ASSERT_NE(digest_of(a), digest_of(b));
  EXPECT_EQ(generation_of(b), CanonicalValue(2.0));
  EXPECT_EQ(generation_of(projection.NodeEnvironment(root_a)), CanonicalValue(3.0));
  EXPECT_EQ(generation_of(projection.NodeEnvironment(root_a)), CanonicalValue(3.0));
  // The Manager's reader counts the same, on its own.
  std::atomic<std::shared_ptr<const AppliedRunStart>> current;
  AppliedRunStartReader reader(ManagerProjectionConfig(directory), current);
  const auto read = [&](const std::string &kind,
                        const std::shared_ptr<const OwnManagerSection> &section) {
    return reader.Read(kind, std::nullopt, section, false, true);
  };
  EXPECT_EQ(generation_of(read("node_environment", section_a)), CanonicalValue(1.0));
  EXPECT_FALSE(Outcome([&] { return read("applied_selection", section_b); }).first.has_value());
  EXPECT_EQ(generation_of(read("node_environment", section_b)), CanonicalValue(2.0));
  EXPECT_EQ(generation_of(read("node_environment", section_a)), CanonicalValue(3.0));
}

TEST(AppliedRunStart, AnotherPublicationOfTheSameBundleVerifiesItAgain) {
  // OD-640: verified once per Manager publication; damage is refused at the
  // next one, by every read of it alike.
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto &bundle = *configurations.single;
  const auto package = directory.path() / "package";
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_ALARM_REGISTRY_PACKAGE_ROOT, package,
                        std::filesystem::copy_options::recursive);
  const auto writable = [&] {
    for (const auto &entry : std::filesystem::recursive_directory_iterator(package))
      std::filesystem::permissions(entry.path(), std::filesystem::perms::owner_all,
                                   std::filesystem::perm_options::add);
  };
  writable();
  AppliedProgramProjection projection(ManagerProjectionConfig(directory, package));
  const auto &id = bundle.retained_bundle_id().value();
  const auto entry = package / "retained-bundles" / "sha256" /
                     (id.substr(id.find(':') + 1U) + ".json");
  ASSERT_TRUE(std::filesystem::is_regular_file(entry)) << entry;
  const auto node_environment = [&](const CanonicalValue &root) {
    return Outcome([&] {
      return Answered(projection, [&] { return projection.NodeEnvironment(root); });
    });
  };
  const CanonicalValue lookup(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.component_frame_lookup.v1")},
      {"retained_bundle_id", CanonicalValue(id)},
      {"graph_revision", CanonicalValue(bundle.value().cell_graph.graph_revision.value())},
      {"frame", CanonicalValue(CanonicalValue::Object{
                    {"component_id", CanonicalValue("not_present")},
                    {"frame_id", CanonicalValue("tcp")}})}});
  const auto frame_lookup = [&](const CanonicalValue &root) {
    return Outcome([&] {
      return Answered(projection,
                      [&] { return projection.ComponentFrameLookup(root, lookup); });
    });
  };
  const auto root_a = OwnRoot(OwnSection(1U, RunStartPayload(bundle, true)));
  ASSERT_TRUE(node_environment(root_a).first.has_value());
  // From the verified bundle: the component is not in it.
  const auto lookup_a = frame_lookup(root_a);
  {
    std::ofstream damaged(entry, std::ios::binary | std::ios::trunc);
    damaged << "{}";
  }
  // The same publication answers as it was verified.
  EXPECT_TRUE(node_environment(root_a).first.has_value());
  EXPECT_EQ(frame_lookup(root_a), lookup_a);
  // The next publication naming the same bundle verifies it again: each of
  // its reads refuses the damage (no bundle carried over by id).
  const auto root_b = OwnRoot(OwnSection(2U, RunStartPayload(bundle, true, 4.0)));
  const auto environment_b = node_environment(root_b);
  EXPECT_FALSE(environment_b.first.has_value());
  EXPECT_NE(environment_b.second.find("node_environment_projection_invalid"),
            std::string::npos)
      << environment_b.second;
  const auto lookup_b = frame_lookup(root_b);
  EXPECT_FALSE(lookup_b.first.has_value());
  EXPECT_NE(lookup_b, lookup_a);
}

TEST(HeadlessApiCore, AnotherPublicationOfTheSameBundleReadsItsViewerAndSourceModelAgain) {
  // OD-640 on Headless's own products: the viewer model, source model and
  // assistant mode reads take the publication's one bundle verification;
  // damage between two publications of the same bundle id is refused at the
  // second, never answered from a product kept by bundle id.
  TemporaryDirectory directory;
  const auto package = directory.path() / "package";
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT, package,
                        std::filesystem::copy_options::recursive);
  for (const auto &entry : std::filesystem::recursive_directory_iterator(package))
    std::filesystem::permissions(entry.path(), std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::add);
  const deployment::FilesystemCanonicalEmptyRetainedBundleSource bundle_source(
      MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT);
  const auto admission = bundle_source.load_verified();
  const auto &id = admission.retained_bundle_id().value();
  const auto entry = package / "retained-bundles" / "sha256" /
                     (id.substr(id.find(':') + 1U) + ".json");
  ASSERT_TRUE(std::filesystem::is_regular_file(entry)) << entry;
  HeadlessApiCore core(Config(directory, "api.epoch.1", package), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  manager_status.Section("manager", RunStartPayload(admission.retained_bundle(), true, 3.0));
  const auto digest = [](const CanonicalValue &projection) {
    return Text(Member(projection, "source"), "source_content_digest");
  };
  const auto source_model_a = core.SourceModelProjection();
  const auto urdf_a = core.ViewerModelUrdf();
  const auto index_a = core.AssistantModeIndex();
  {
    std::ofstream damaged(entry, std::ios::binary | std::ios::trunc);
    damaged << "{}";
  }
  // The same publication answers as it was verified.
  EXPECT_EQ(digest(core.SourceModelProjection()), digest(source_model_a));
  EXPECT_EQ(core.ViewerModelUrdf().bytes(), urdf_a.bytes());
  EXPECT_EQ(Member(core.AssistantModeIndex(), "modes"), Member(index_a, "modes"));
  // The next publication naming the same bundle verifies it again: each
  // read refuses the damage, with its own code.
  manager_status.Section("manager", RunStartPayload(admission.retained_bundle(), true, 4.0));
  const auto refused = [](const auto &read) {
    try {
      static_cast<void>(read());
    } catch (const OperatorAlarmError &error) {
      return error.code();
    }
    return std::string("answered");
  };
  EXPECT_EQ(refused([&] { return core.SourceModelProjection(); }),
            "source_model_projection_invalid");
  EXPECT_EQ(refused([&] { return core.SourceModelContext(); }),
            "node_environment_projection_invalid");
  EXPECT_EQ(refused([&] { return core.ViewerModelUrdf(); }), "viewer_model_asset_invalid");
  EXPECT_EQ(refused([&] { return core.ViewerModelResource(id, "package://fixture/unknown.stl"); }),
            "viewer_model_asset_invalid");
  EXPECT_EQ(refused([&] { return core.AssistantModeIndex(); }),
            "assistant_mode_projection_invalid");
}

TEST(HeadlessApiCore, AppliedSelectionAiModelsListEveryComponentInIdOrder) {
  using Json = core::JsonValueDTO;
  const auto configurations = LoadRegistryConfigurations();
  // A bundle without AI model components projects an empty array.
  const auto none =
      AssistantAiModels(configurations.single->value().cell_graph);
  EXPECT_TRUE(std::get<CanonicalValue::Array>(none.storage()).empty());

  // Two model-free components hosted by the first runtime unit, retained
  // sorted by id.
  auto graph = configurations.single->value().cell_graph;
  ASSERT_FALSE(graph.runtime_units.empty());
  ASSERT_FALSE(graph.controllable_components.empty());
  auto &unit = graph.runtime_units.front();
  for (const auto *id : {"chat_model", "selection_model"}) {
    auto component = graph.controllable_components.front();
    component.controllable_component_id = core::ControllableComponentId(id);
    component.runtime_unit_ids = {unit.runtime_unit_id};
    graph.controllable_components.push_back(std::move(component));
  }
  // Activation omits a null api_key_env from the retained row.
  const auto row = [](std::string id, std::string base_url, Json api_key_env) {
    Json::Object value{
        {"base_url", Json{std::move(base_url)}},
        {"controllable_component_id", Json{std::move(id)}},
        {"model", Json{std::string("served-model")}},
    };
    if (!std::holds_alternative<std::nullptr_t>(api_key_env.value))
      value.emplace("api_key_env", std::move(api_key_env));
    return Json{std::move(value)};
  };
  unit.configuration["ai_models"] = Json{Json::Array{
      row("chat_model", "http://127.0.0.1:8200/v1", Json{nullptr}),
      row("selection_model", "http://127.0.0.1:8000/v1",
          Json{std::string("MANYFORGE_AI_SELECTION_TOKEN")}),
  }};

  const auto projected = AssistantAiModels(graph);
  const auto &rows = std::get<CanonicalValue::Array>(projected.storage());
  ASSERT_EQ(rows.size(), 2U);
  EXPECT_EQ(Text(rows[0], "controllable_component_id"), "chat_model");
  EXPECT_EQ(Text(rows[0], "base_url"), "http://127.0.0.1:8200/v1");
  EXPECT_EQ(Text(rows[0], "model"), "served-model");
  EXPECT_TRUE(Member(rows[0], "api_key_env").is_null());
  EXPECT_EQ(Text(rows[1], "controllable_component_id"), "selection_model");
  EXPECT_EQ(Text(rows[1], "base_url"), "http://127.0.0.1:8000/v1");
  EXPECT_EQ(Text(rows[1], "api_key_env"), "MANYFORGE_AI_SELECTION_TOKEN");
}

TEST(HeadlessApiCore,
     SharedPreparedProgramOutcomePreservesSelectionAndIngressErrors) {
  const auto no_program = CanonicalValue(CanonicalValue::Object{
      {"program_outcome", CanonicalValue(CanonicalValue::Object{
                              {"kind", CanonicalValue("no_program")}})},
      {"program_revision", CanonicalValue(nullptr)}});
  const auto absent =
      deployment::parse_prepared_activation_program_outcome(no_program);
  ASSERT_TRUE(absent.ok());
  EXPECT_FALSE(absent.value().program_binding_id);
  EXPECT_FALSE(absent.value().non_executable);
  const auto bound = deployment::parse_prepared_activation_program_outcome(
      CanonicalValue(CanonicalValue::Object{
          {"program_outcome",
           CanonicalValue(CanonicalValue::Object{
               {"kind", CanonicalValue("bound")},
               {"program_binding_id", CanonicalValue("binding.exact")}})}}));
  ASSERT_TRUE(bound.ok());
  ASSERT_TRUE(bound.value().program_binding_id);
  EXPECT_EQ(bound.value().program_binding_id->value(), "binding.exact");
  const auto missing = deployment::parse_prepared_activation_program_outcome(
      CanonicalValue(CanonicalValue::Object{}));
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, "headless_source_invalid");
  // CHANGED-BY: error-text slice (OD-516/518): the producer decodes a typed
  // problem; the code assertion stays until DEPLOY publishes it.
  const auto inconsistent =
      deployment::parse_prepared_activation_program_outcome(
          JournalField(no_program, "program_revision", CanonicalValue("unexpected")));
  ASSERT_FALSE(inconsistent.ok());
  EXPECT_EQ(inconsistent.error().code, "program_applied_selection_invalid");
  // CHANGED-BY: error-text slice (OD-516/518): the producer decodes a typed
  // problem; the code assertion stays until DEPLOY publishes it.
}

TEST(HeadlessApiCore,
     AppliedStatusAndSelectionRejectDivergentPublicationBeforeEitherOutcome) {
  for (const auto kind : {"bound", "non_executable"}) {
    SCOPED_TRACE(kind);
    TemporaryDirectory directory;
    auto payload = ManagerPayload();
    auto active = Member(payload, "active");
    active = JournalField(active, "publication", CanonicalValue(CanonicalValue::Object{
        {"transaction", CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("named_apply")},
            {"apply_id", CanonicalValue(2.0)},
            {"apply_generation", CanonicalValue(1.0)},
        })},
    }));
    payload = JournalField(payload, "active", active);
    payload = JournalField(payload, "apply", CanonicalValue(CanonicalValue::Object{
        {"records", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
            {"apply_id", CanonicalValue(2.0)},
            {"apply_generation", CanonicalValue(1.0)},
            {"terminal_state", CanonicalValue("succeeded")},
            {"incomplete", CanonicalValue(false)},
            {"prepared_activation", CanonicalValue(CanonicalValue::Object{
                {"schema_version",
                 CanonicalValue("manyforge.prepared_activation_input.v8")},
                {"retained_bundle_id", CanonicalValue(Digest('f'))},
                {"graph_revision", Member(active, "graph_revision")},
                {"program_outcome", CanonicalValue(CanonicalValue::Object{
                    {"kind", CanonicalValue(kind)},
                })},
            })},
        })})},
    }));
    HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
    ManagerStatusFeed manager_status(core);
    PublishHealthySources(manager_status, "open");
    manager_status.Section("manager", payload);
    for (const bool status : {false, true}) {
      try {
        static_cast<void>(status ? core.AppliedProgramStatus()
                                 : core.AppliedProgramSelection());
        FAIL() << "divergent publication was reported as applied";
      } catch (const OperatorAlarmError &error) {
        EXPECT_EQ(error.code(), "program_applied_selection_invalid");
        // CHANGED-BY: error-text slice (OD-516/518): the producer decodes a
        // typed problem; the code assertion stays until m5 publishes it.
      }
    }
  }
}

TEST(HeadlessApiCore, NoProgramIsPublishedNormallyButHasNoExecutableSelection) {
  TemporaryDirectory directory;
  auto payload = ManagerPayload();
  auto active = Member(payload, "active");
  active = JournalField(active, "publication", CanonicalValue(CanonicalValue::Object{
      {"transaction", CanonicalValue(CanonicalValue::Object{
          {"kind", CanonicalValue("named_apply")},
          {"apply_id", CanonicalValue(3.0)},
          {"apply_generation", CanonicalValue(1.0)},
      })},
  }));
  const CanonicalValue prepared(CanonicalValue::Object{
      {"schema_version",
       CanonicalValue("manyforge.prepared_activation_input.v8")},
      {"prepared_activation_id", CanonicalValue(Digest('a'))},
      {"retained_bundle_id", Member(active, "retained_bundle_id")},
      {"graph_revision", Member(active, "graph_revision")},
      {"origin",
       CanonicalValue(CanonicalValue::Object{
           {"kind", CanonicalValue("scenario")},
           {"scenario_id", CanonicalValue("new_scenario")},
           {"project_path", CanonicalValue("/fixtures/new_scenario.scenario")},
           {"source_document_digest", CanonicalValue(Digest('b'))},
       })},
      {"deployment_revision", CanonicalValue(Digest('c'))},
      {"program_revision", CanonicalValue(nullptr)},
      {"program_outcome", CanonicalValue(CanonicalValue::Object{
                              {"kind", CanonicalValue("no_program")},
                          })},
  });
  payload = JournalField(payload, "active", active);
  payload = JournalField(payload, "apply", CanonicalValue(CanonicalValue::Object{
      {"records", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
          {"apply_id", CanonicalValue(3.0)},
          {"apply_generation", CanonicalValue(1.0)},
          {"terminal_state", CanonicalValue("succeeded")},
          {"incomplete", CanonicalValue(false)},
          {"intent_digest", CanonicalValue(Digest('d'))},
          {"prepared_activation", prepared},
      })})},
  }));
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  manager_status.Section("manager", payload);
  const auto lookup = CanonicalValue(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.component_frame_lookup.v1")},
      {"retained_bundle_id", CanonicalValue(Digest('f'))},
      {"graph_revision", Member(active, "graph_revision")},
      {"frame", CanonicalValue(CanonicalValue::Object{
                    {"component_id", CanonicalValue("robot")},
                    {"frame_id", CanonicalValue("tcp")}})}});
  try {
    static_cast<void>(core.LookupComponentFrame(lookup));
    FAIL() << "stale retained deployment was accepted";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "component_frame_lookup_stale");
  }
  try {
    static_cast<void>(core.LookupComponentFrame(CanonicalValue(CanonicalValue::Object{})));
    FAIL() << "invalid lookup was accepted";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "component_frame_lookup_invalid");
  }
  const auto status = core.AppliedProgramStatus();
  EXPECT_TRUE(Member(status, "program_revision").is_null());
  EXPECT_TRUE(Member(status, "program_binding_id").is_null());
  EXPECT_TRUE(Member(status, "non_executable").is_null());
  EXPECT_FALSE(std::get<bool>(Member(status, "executable").storage()));
  try {
    static_cast<void>(core.AppliedProgramSelection());
    FAIL() << "no_program returned an executable selection";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "program_not_selected");
  }
}

TEST(HeadlessApiCore, ActiveApplyFromTheRemovedOverrideVersionIsRefused) {
  TemporaryDirectory directory;
  auto payload = ManagerPayload();
  auto active = Member(payload, "active");
  active = JournalField(active, "publication", CanonicalValue(CanonicalValue::Object{
      {"transaction", CanonicalValue(CanonicalValue::Object{
          {"kind", CanonicalValue("named_apply")},
          {"apply_id", CanonicalValue(4.0)},
          {"apply_generation", CanonicalValue(1.0)},
      })},
  }));
  // v4 carried launch-time typed_parameter_overrides (removed).
  const CanonicalValue prepared(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.prepared_activation_input.v4")},
      {"retained_bundle_id", Member(active, "retained_bundle_id")},
      {"graph_revision", Member(active, "graph_revision")},
      {"program_revision", CanonicalValue(nullptr)},
      {"program_outcome", CanonicalValue(CanonicalValue::Object{
          {"kind", CanonicalValue("no_program")},
      })},
      {"typed_parameter_overrides", CanonicalValue(CanonicalValue::Object{})},
  });
  payload = JournalField(payload, "active", active);
  payload = JournalField(payload, "apply", CanonicalValue(CanonicalValue::Object{
      {"records", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
          {"apply_id", CanonicalValue(4.0)},
          {"apply_generation", CanonicalValue(1.0)},
          {"terminal_state", CanonicalValue("succeeded")},
          {"incomplete", CanonicalValue(false)},
          {"intent_digest", CanonicalValue(Digest('d'))},
          {"prepared_activation", prepared},
      })})},
  }));
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  manager_status.Section("manager", payload);
  try {
    static_cast<void>(core.AppliedProgramStatus());
    FAIL() << "an Apply prepared before the override removal was read";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "program_applied_selection_invalid");
  }
}

namespace {

/// As the Manager publishes it: only the record of the Apply that installed
/// the active configuration carries its preparation receipt (OD-281).
CanonicalValue CommittedApplyRecord(const double apply_id,
                                    const std::string &digest,
                                    const std::string &scenario_id,
                                    const bool committed,
                                    const CanonicalValue &active,
                                    const bool installed_active) {
  auto record = CanonicalValue(CanonicalValue::Object{
      {"apply_id", CanonicalValue(apply_id)},
      {"apply_generation", CanonicalValue(1.0)},
      {"committed", CanonicalValue(committed)},
      {"terminal_state", CanonicalValue(committed ? "succeeded" : "failed")},
      {"incomplete", CanonicalValue(false)},
      {"intent_digest", CanonicalValue(digest)},
      {"scene_initialization", CanonicalValue("initialize")},
      {"prepared_activation", CanonicalValue(nullptr)},
  });
  if (!installed_active) {
    return record;
  }
  return JournalField(
      record, "prepared_activation",
      CanonicalValue(CanonicalValue::Object{
          {"schema_version",
           CanonicalValue("manyforge.prepared_activation_input.v8")},
          {"retained_bundle_id", Member(active, "retained_bundle_id")},
          {"graph_revision", Member(active, "graph_revision")},
          {"origin",
           CanonicalValue(CanonicalValue::Object{
               {"kind", CanonicalValue("scenario")},
               {"scenario_id", CanonicalValue(scenario_id)},
               {"project_path",
                CanonicalValue("/fixtures/" + scenario_id + ".scenario")},
               {"source_document_digest", CanonicalValue(Digest('b'))},
           })},
          {"program_revision", CanonicalValue(nullptr)},
          {"program_outcome", CanonicalValue(CanonicalValue::Object{
                                  {"kind", CanonicalValue("no_program")},
                              })},
      }));
}

/// The active Apply, a refused one, and `older_applies` older committed
/// Applies the journal still retains (the first one of `other_cell`).
CanonicalValue CommittedActivationCore(TemporaryDirectory &directory,
                                       const double publication_generation,
                                       const std::size_t older_applies) {
  auto payload = ManagerPayload();
  auto active = Member(payload, "active");
  active = JournalField(active, "publication", CanonicalValue(CanonicalValue::Object{
      {"publication_generation", CanonicalValue(publication_generation)},
      {"transaction", CanonicalValue(CanonicalValue::Object{
          {"kind", CanonicalValue("named_apply")},
          {"apply_id", CanonicalValue(3.0)},
          {"apply_generation", CanonicalValue(1.0)},
      })},
  }));
  CanonicalValue::Array records{
      CommittedApplyRecord(3, Digest('d'), "cell_pick", true, active, true),
      CommittedApplyRecord(5, Digest('e'), "cell_pick", false,
                           active, false),
  };
  for (std::size_t index = 0U; index < older_applies; ++index) {
    std::ostringstream digest;
    digest << "sha256:" << std::setw(64) << std::setfill('0') << index;
    records.push_back(CommittedApplyRecord(
        index == 0U ? 4.0 : 10.0 + static_cast<double>(index),
        index == 0U ? Digest('c') : digest.str(),
        index == 0U ? "other_cell" : "cell_pick", true, active, false));
  }
  payload = JournalField(payload, "active", active);
  payload = JournalField(payload, "apply", CanonicalValue(CanonicalValue::Object{
      {"records", CanonicalValue(std::move(records))},
  }));
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  manager_status.Section("manager", payload);
  return core.CommittedScenarioActivation();
}

} // namespace

TEST(HeadlessApiCore, CommittedActivationNamesTheActiveApply) {
  TemporaryDirectory directory;
  const auto activation = CommittedActivationCore(directory, 3.0, 1U);
  EXPECT_EQ(Text(activation, "schema_version"),
            "manyforge.committed_scenario_activation.v6");
  EXPECT_EQ(Text(activation, "scene_initialization"), "initialize");
  EXPECT_EQ(Text(activation, "record_digest"), Digest('d'));
  EXPECT_EQ(std::get<double>(Member(activation, "apply_id").storage()), 3.0);
  EXPECT_EQ(std::get<double>(Member(activation, "apply_generation").storage()),
            1.0);
  EXPECT_EQ(Text(Member(activation, "origin"), "scenario_id"), "cell_pick");
  EXPECT_EQ(std::get<double>(Member(activation, "publication_generation").storage()),
            3.0);
  // A Scenario without a Program declares nothing; it is still an activation.
  EXPECT_TRUE(Member(activation, "program").is_null());
  EXPECT_TRUE(Member(activation, "program_binding_id").is_null());
  EXPECT_TRUE(Member(activation, "program_frame_facts").is_null());
  EXPECT_FALSE(Text(activation, "retained_bundle_id").empty());
  EXPECT_FALSE(Text(activation, "graph_revision").empty());
  // Only the active Apply: older Applies are not part of the activation.
  EXPECT_EQ(activation.find_object_member("committed_applies"), nullptr);
}

/// A monotonic clock that parks one chosen thread inside its read. A parked
/// `RefreshLocked` holds the core coordination lock for as long as wanted.
struct ParkingMonotonicClock final {
  std::mutex mutex;
  std::condition_variable changed;
  std::optional<std::thread::id> parked_thread;
  bool parked{};
  std::atomic<std::int64_t> now_ns{1000};

  std::int64_t Read() {
    std::unique_lock lock(mutex);
    if (parked_thread == std::this_thread::get_id()) {
      parked = true;
      changed.notify_all();
      changed.wait(lock, [this]() { return !parked_thread.has_value(); });
      parked = false;
    }
    return now_ns.load();
  }
};

TEST(HeadlessApiCore,
     MotionAttentionIsReadWithoutTheCoreLockAndReportsOverdueSources) {
  TemporaryDirectory directory;
  auto clock = std::make_shared<ParkingMonotonicClock>();
  HeadlessApiCore core(
      Config(directory, "api.epoch.1"),
      HeadlessApiCoreClocks{
          []() {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
          },
          [clock]() { return clock->Read(); },
      });
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  const auto attention = [&core]() {
    const auto value = core.OperatorAlarmMotionAttention();
    return std::pair{std::get<bool>(Member(value, "reconciled").storage()),
                     Unsigned(value, "generation")};
  };

  // Before any completed refresh the sources' currency is unknown.
  EXPECT_FALSE(attention().first);
  const auto first = core.RefreshAlarmSources();
  EXPECT_TRUE(std::get<bool>(Member(first, "refreshed").storage()));
  // The operations table reconciles the operation alarm source (OD-205 (b)).
  static_cast<void>(ObserveOperationTable(core, {}));
  const auto [current, current_generation] = attention();
  EXPECT_TRUE(current);
  // Within the period R a refresh is not repeated and takes no core lock.
  EXPECT_FALSE(std::get<bool>(
      Member(core.RefreshAlarmSources(), "refreshed").storage()));

  // A reader's refresh holds the core coordination lock, parked inside it.
  std::thread holder([&core, clock]() {
    {
      std::lock_guard lock(clock->mutex);
      clock->parked_thread = std::this_thread::get_id();
    }
    static_cast<void>(core.RuntimeSnapshot());
  });
  {
    std::unique_lock lock(clock->mutex);
    ASSERT_TRUE(clock->changed.wait_for(lock, std::chrono::seconds(10),
                                        [&clock]() { return clock->parked; }));
  }
  // The attention read neither waits for that lock nor refreshes.
  EXPECT_EQ(attention(), std::pair(true, current_generation));
  // Sources older than the currency bound C are reported, never served as
  // current: a new generation that is not reconciled.
  clock->now_ns += kAlarmSourceCurrencyBoundNs + 1;
  const auto [overdue, overdue_generation] = attention();
  EXPECT_FALSE(overdue);
  EXPECT_GT(overdue_generation, current_generation);
  // Repeated overdue reads name the same health fact: no generation churn.
  EXPECT_EQ(attention(), std::pair(false, overdue_generation));
  {
    std::lock_guard lock(clock->mutex);
    clock->parked_thread.reset();
  }
  clock->changed.notify_all();
  holder.join();

  // The completed refresh observed the sources now: currency is restored.
  const auto [restored, restored_generation] = attention();
  EXPECT_TRUE(restored);
  EXPECT_GT(restored_generation, overdue_generation);
  clock->now_ns += kAlarmSourceRefreshPeriodNs;
  EXPECT_TRUE(std::get<bool>(
      Member(core.RefreshAlarmSources(), "refreshed").storage()));
}

TEST(HeadlessApiCore,
     OverdueMarkIsRedecidedAgainstARefreshThatCompletedMeanwhile) {
  TemporaryDirectory directory;
  // A monotonic clock that runs one injected action inside a chosen read,
  // interleaving a completed refresh between the attention read's overdue
  // observation and its health mark, deterministically on one thread.
  struct InterleavingClock final {
    std::int64_t now_ns{1000};
    std::function<void()> on_next_read;
  };
  auto clock = std::make_shared<InterleavingClock>();
  HeadlessApiCore core(
      Config(directory, "api.epoch.1"),
      HeadlessApiCoreClocks{
          []() {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
          },
          [clock]() {
            if (auto action = std::exchange(clock->on_next_read, nullptr)) {
              action();
            }
            return clock->now_ns;
          },
      });
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  static_cast<void>(core.RefreshAlarmSources());
  // The operations table reconciles the operation alarm source (OD-205 (b)).
  static_cast<void>(ObserveOperationTable(core, {}));
  const auto attention = [&core]() {
    const auto value = core.OperatorAlarmMotionAttention();
    return std::pair{std::get<bool>(Member(value, "reconciled").storage()),
                     Unsigned(value, "generation")};
  };
  ASSERT_TRUE(attention().first);

  // The attention read loads the old refresh time, then reads the clock; a
  // refresh completes inside that clock read, so the stale observation says
  // overdue although the sources are current when the mark is decided.
  clock->now_ns += kAlarmSourceCurrencyBoundNs + 1;
  std::optional<std::uint64_t> refreshed_generation;
  clock->on_next_read = [&core, &refreshed_generation, &attention]() {
    ASSERT_TRUE(std::get<bool>(
        Member(core.RefreshAlarmSources(), "refreshed").storage()));
    refreshed_generation = attention().second;
  };
  const auto [reconciled, generation] = attention();
  ASSERT_TRUE(refreshed_generation.has_value());
  EXPECT_TRUE(reconciled);
  EXPECT_EQ(generation, *refreshed_generation);
  EXPECT_EQ(attention(), std::pair(true, *refreshed_generation));
}

TEST(HeadlessApiCore,
     IdleOperationSnapshotReconcilesOnlyImplementedAlarmDomains) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");

  static_cast<void>(core.RuntimeSnapshot());
  // The operations table reconciles the operation alarm source (OD-205 (b)).
  static_cast<void>(ObserveOperationTable(core, {}));

  const auto alarms = core.AlarmSnapshot();
  EXPECT_TRUE(Array(alarms, "alarms").empty());
  EXPECT_TRUE(std::get<bool>(Member(alarms, "reconciled").storage()));
  const auto &domains = Array(alarms, "domains");
  ASSERT_EQ(domains.size(), 3U);
  const auto scene =
      std::find_if(domains.begin(), domains.end(), [](const auto &domain) {
        return Text(domain, "domain") == "scene";
      });
  ASSERT_NE(scene, domains.end());
  EXPECT_TRUE(std::get<bool>(Member(*scene, "reconciled").storage()));
  const auto motion =
      std::find_if(domains.begin(), domains.end(), [](const auto &domain) {
        return Text(domain, "domain") == "motion";
      });
  ASSERT_NE(motion, domains.end());
  EXPECT_TRUE(std::get<bool>(Member(*motion, "reconciled").storage()));
  const auto runtime_health =
      std::find_if(domains.begin(), domains.end(), [](const auto &domain) {
        return Text(domain, "domain") == "runtime_health";
      });
  ASSERT_NE(runtime_health, domains.end());
  EXPECT_TRUE(std::get<bool>(Member(*runtime_health, "reconciled").storage()));
}

TEST(HeadlessApiCore,
     RejectsAnOverlappingAlarmOwnerAndAllowsOrderlyReplacement) {
  TemporaryDirectory directory;
  HeadlessApiCore owner(Config(directory, "api.epoch.1"), Clocks());
  // The owner lock follows the History file's name.
  auto lock = SqliteEventHistoryStore::DatabasePath(directory.history_directory());
  lock += ".headless-owner.lock";
  EXPECT_TRUE(std::filesystem::is_regular_file(lock));
  try {
    HeadlessApiCore duplicate(Config(directory, "api.epoch.2"), Clocks());
    static_cast<void>(duplicate);
    FAIL() << "overlapping Alarm Lifecycle Owner was accepted";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "headless_owner_conflict");
  }

  owner.Shutdown();
  HeadlessApiCore replacement(Config(directory, "api.epoch.3"), Clocks());
  // The snapshot names no start of its own: the enclosing message does.
  EXPECT_EQ(replacement.AlarmSnapshot().find_object_member("owner_epoch"),
            nullptr);
  EXPECT_EQ(Text(replacement.AlarmSnapshot(), "owner_id"),
            "headless-api.cell.alarm");
}

TEST(HeadlessApiCore,
     PreviouslyCompleteSourcesGoingStaleProduceOneProviderCondition) {
  TemporaryDirectory directory;
  auto wall_time = std::make_shared<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count() +
      1'000'000'000LL);
  auto monotonic = std::make_shared<std::int64_t>(1000);
  HeadlessApiCoreClocks clocks{
      [wall_time]() { return *wall_time; },
      [monotonic]() { return ++*monotonic; },
  };
  HeadlessApiCore core(Config(directory, "api.epoch.1"), std::move(clocks));
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());

  // The Manager shows no new tick for longer than the silence bound.
  *monotonic += 20'000'000'000LL;
  const auto runtime = core.RuntimeSnapshot();
  EXPECT_FALSE(std::get<bool>(Member(runtime, "complete").storage()));
  const auto alarms = core.AlarmSnapshot();
  const auto &provider = OnlyAlarm(alarms);
  EXPECT_EQ(Text(provider, "definition_id"),
            "manyforge.runtime.provider_unavailable");
  EXPECT_EQ(Text(provider, "lifecycle_state"), "active_unacknowledged");
  EXPECT_FALSE(std::get<bool>(Member(alarms, "reconciled").storage()));

  const auto response = core.AcknowledgeAlarm(
      Text(provider, "condition_id"), Text(provider, "activation_id"),
      Unsigned(provider, "record_revision"), Caller(), "operator aware", true);
  EXPECT_TRUE(std::get<bool>(Member(response, "changed").storage()));
  EXPECT_EQ(Array(response, "audit_event_ids").size(), 1U);
  const auto duplicate = core.AcknowledgeAlarm(
      Text(provider, "condition_id"), Text(provider, "activation_id"),
      Unsigned(provider, "record_revision"), Caller(), "operator aware", true);
  EXPECT_EQ(Text(duplicate, "status"), "already_acknowledged");
  EXPECT_FALSE(std::get<bool>(Member(duplicate, "changed").storage()));
  EXPECT_TRUE(Array(duplicate, "audit_event_ids").empty());
  // Attribution is not an owner-lifetime receipt key. The exact activation
  // remains acknowledged, even if another caller supplies a different reason.
  const auto repeated = core.AcknowledgeAlarm(
      Text(provider, "condition_id"), Text(provider, "activation_id"),
      Unsigned(provider, "record_revision"), Caller(), "changed reason", true);
  EXPECT_FALSE(std::get<bool>(Member(repeated, "changed").storage()));
  EXPECT_TRUE(Array(repeated, "audit_event_ids").empty());

  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  EXPECT_GE(HistoryCount(core), 2U);
}

TEST(HeadlessApiCore, BoundedManagerApplyTransitionDoesNotCreateProviderAlarm) {
  TemporaryDirectory directory;
  auto wall_time = std::make_shared<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count() +
      1'000'000'000LL);
  auto monotonic = std::make_shared<std::int64_t>(1000);
  HeadlessApiCoreClocks clocks{
      [wall_time]() { return *wall_time; },
      [monotonic]() { return *monotonic; },
  };
  auto config = Config(directory, "api.epoch.1");
  HeadlessApiCore core(std::move(config), std::move(clocks));
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));

  PublishManagerApplyTransition(manager_status);
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));

  *monotonic += 20'000'000'000LL;
  EXPECT_FALSE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
  auto alarms = core.AlarmSnapshot();
  EXPECT_TRUE(Array(alarms, "alarms").empty());
  EXPECT_FALSE(std::get<bool>(Member(alarms, "reconciled").storage()));

  PublishHealthySources(manager_status, "open", 2U);
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
  alarms = core.AlarmSnapshot();
  EXPECT_TRUE(Array(alarms, "alarms").empty());
  const auto &domains = Array(alarms, "domains");
  const auto runtime_health =
      std::find_if(domains.begin(), domains.end(), [](const auto &domain) {
        return Text(domain, "domain") == "runtime_health";
      });
  ASSERT_NE(runtime_health, domains.end());
  EXPECT_TRUE(std::get<bool>(Member(*runtime_health, "reconciled").storage()));
}

TEST(HeadlessApiCore,
     LongManagerApplyTransitionRemainsOperationStatusNotProviderAlarm) {
  TemporaryDirectory directory;
  auto wall_time = std::make_shared<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count() +
      1'000'000'000LL);
  auto monotonic = std::make_shared<std::int64_t>(1000);
  HeadlessApiCoreClocks clocks{
      [wall_time]() { return *wall_time; },
      [monotonic]() { return *monotonic; },
  };
  auto config = Config(directory, "api.epoch.1");
  HeadlessApiCore core(std::move(config), std::move(clocks));
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));

  PublishManagerApplyTransition(manager_status);
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));

  *monotonic += 20'000'000'001LL;
  EXPECT_FALSE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
  const auto alarms = core.AlarmSnapshot();
  EXPECT_TRUE(Array(alarms, "alarms").empty());
  EXPECT_FALSE(std::get<bool>(Member(alarms, "reconciled").storage()));
}

TEST(HeadlessApiCore,
     EmptyCellApplyIsExpectedAtStartupAndAfterReturningToEmpty) {
  TemporaryDirectory directory;
  auto wall_time = std::make_shared<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  auto monotonic = std::make_shared<std::int64_t>(1000);
  HeadlessApiCore core(
      Config(directory, "api.epoch.1"),
      HeadlessApiCoreClocks{
          [wall_time]() { return *wall_time; },
          [monotonic]() { return *monotonic; },
      });
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));

  for (int activation = 0; activation < 2; ++activation) {
    SCOPED_TRACE(activation);
    PublishManagerApplyTransition(manager_status, "runtime_convergence_pending",
                                  "robot-a", true);
    *monotonic += 20'000'000'000LL;
    EXPECT_FALSE(
        std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
    const auto alarms = core.AlarmSnapshot();
    EXPECT_TRUE(Array(alarms, "alarms").empty());
    EXPECT_FALSE(std::get<bool>(Member(alarms, "reconciled").storage()));

    // A later empty Scenario is ready in the same Headless session. The next
    // Apply must receive the same treatment as the initial empty-cell Apply.
    PublishHealthySources(manager_status, "open", 2U + activation);
    EXPECT_TRUE(
        std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
    EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  }

  // Once the operation is gone, an unexplained loss is still an alarm.
  *monotonic += 20'000'000'000LL;
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "definition_id"),
            "manyforge.runtime.provider_unavailable");
}

TEST(HeadlessApiCore,
     EmptyCellDoesNotHideUnfencedTerminalOrUnrelatedProviderLoss) {
  for (const std::string_view condition :
       {"before_admission", "terminal", "released_fence", "empty_scope",
        "unexpected_desired_units", "existing_runtime"}) {
    SCOPED_TRACE(condition);
    TemporaryDirectory directory;
    auto wall_time = std::make_shared<std::int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    auto monotonic = std::make_shared<std::int64_t>(1000);
    HeadlessApiCore core(
        Config(directory, "api.epoch.1"),
        HeadlessApiCoreClocks{
            [wall_time]() { return *wall_time; },
            [monotonic]() { return *monotonic; },
        });
    ManagerStatusFeed manager_status(core);
    PublishHealthySources(manager_status, "open");
    EXPECT_TRUE(
        std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));

    auto payload = ManagerPayloadWithIncompleteApply(
        "runtime_convergence_pending", "robot-a", true);
    auto apply = Member(payload, "apply");
    auto row = Array(apply, "records").front();
    if (condition == "before_admission") {
      row = JournalField(row, "phase", CanonicalValue("fence_acquire_pending"));
    } else if (condition == "terminal") {
      row = JournalField(row, "incomplete", CanonicalValue(false));
    } else if (condition == "released_fence") {
      row = JournalField(row, "fence",
                      JournalField(Member(row, "fence"), "state",
                                CanonicalValue("released")));
    } else if (condition == "empty_scope") {
      const auto &fence = Member(row, "fence");
      row = JournalField(
          row, "fence",
          JournalField(fence, "scope",
                    JournalField(Member(fence, "scope"),
                              "controllable_component_ids",
                              CanonicalValue(CanonicalValue::Array{}))));
    } else if (condition == "unexpected_desired_units") {
      payload = JournalField(
          payload, "runtime",
          JournalField(Member(payload, "runtime"), "desired_units",
                    CanonicalValue(CanonicalValue::Array{CanonicalValue(
                        CanonicalValue::Object{
                            {"runtime_unit_id",
                             CanonicalValue("unrelated-runtime")},
                        })})));
    } else if (condition == "existing_runtime") {
      const auto &active = Member(payload, "active");
      payload = JournalField(
          payload, "active",
          JournalField(active, "cell_graph",
                    JournalField(Member(active, "cell_graph"), "runtime_units",
                              CanonicalValue(CanonicalValue::Array{
                                  CanonicalValue(CanonicalValue::Object{
                                      {"runtime_unit_id",
                                       CanonicalValue("unrelated-runtime")},
                                  }),
                              }))));
    }
    payload = JournalField(
        payload, "apply",
        JournalField(apply, "records",
                  CanonicalValue(CanonicalValue::Array{std::move(row)})));
    manager_status.Section("manager", payload);
    *monotonic += 20'000'000'000LL;
    EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "definition_id"),
              "manyforge.runtime.provider_unavailable");
  }
}

TEST(HeadlessApiCore,
     ApplyBeforeAdmissionDoesNotSuppressProviderLossAlarm) {
  TemporaryDirectory directory;
  auto wall_time = std::make_shared<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count() +
      1'000'000'000LL);
  auto monotonic = std::make_shared<std::int64_t>(1000);
  HeadlessApiCore core(
      Config(directory, "api.epoch.1"),
      HeadlessApiCoreClocks{
          [wall_time]() { return *wall_time; },
          [monotonic]() { return *monotonic; },
      });
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));

  PublishManagerApplyTransition(manager_status, "fence_acquire_pending");
  *monotonic += 20'000'000'000LL;
  EXPECT_FALSE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
  EXPECT_EQ(Array(core.AlarmSnapshot(), "alarms").size(), 1U);
}

TEST(HeadlessApiCore,
     ApplyForUnrelatedRuntimeDoesNotSuppressProviderLossAlarm) {
  TemporaryDirectory directory;
  auto wall_time = std::make_shared<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count() +
      1'000'000'000LL);
  auto monotonic = std::make_shared<std::int64_t>(1000);
  HeadlessApiCore core(
      Config(directory, "api.epoch.1"),
      HeadlessApiCoreClocks{
          [wall_time]() { return *wall_time; },
          [monotonic]() { return *monotonic; },
      });
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  EXPECT_TRUE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));

  PublishManagerApplyTransition(manager_status, "runtime_convergence_pending",
                                "another-robot");
  *monotonic += 20'000'000'000LL;
  EXPECT_FALSE(
      std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
  EXPECT_EQ(Array(core.AlarmSnapshot(), "alarms").size(), 1U);
}

TEST(HeadlessApiCore,
     RestartWithOnlyStaleRetainedSourcesDoesNotFabricateProviderCondition) {
  TemporaryDirectory directory;
  auto wall_time = std::make_shared<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count() +
      1'000'000'000LL);
  auto monotonic = std::make_shared<std::int64_t>(1000);
  const auto clocks = [wall_time, monotonic]() {
    return HeadlessApiCoreClocks{
        [wall_time]() { return *wall_time; },
        [monotonic]() { return ++*monotonic; },
    };
  };
  {
    HeadlessApiCore core(Config(directory, "api.epoch.1"), clocks());
    ManagerStatusFeed manager_status(core);
    PublishHealthySources(manager_status, "open");
    EXPECT_TRUE(
        std::get<bool>(Member(core.RuntimeSnapshot(), "complete").storage()));
    EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  }

  // The replacement receives the Manager's values, but the Manager stops
  // answering before the replacement has observed them complete.
  HeadlessApiCore replacement(Config(directory, "api.epoch.2"), clocks());
  ManagerStatusFeed replacement_status(replacement);
  PublishHealthySources(replacement_status, "open");
  EXPECT_TRUE(replacement.MarkManagerStatusDisconnected());
  EXPECT_FALSE(std::get<bool>(
      Member(replacement.RuntimeSnapshot(), "complete").storage()));
  const auto alarms = replacement.AlarmSnapshot();
  EXPECT_TRUE(Array(alarms, "alarms").empty());
  EXPECT_FALSE(std::get<bool>(Member(alarms, "reconciled").storage()));
}

// One subscription to the Manager's status stream: its snapshot, then the
// manager, logical-scene and scene-runtime sections at `generation`,
// `generation + 1` and `generation + 2`.
void ApplyStatusSubscription(HeadlessApiCore &core, const std::uint64_t tick,
                             const std::uint64_t generation) {
  static_cast<void>(
      core.ApplyManagerStatusFrame(test::StatusSnapshotFrame(tick)));
  static_cast<void>(core.ApplyManagerStatusFrame(
      test::StatusSectionFrame("manager", generation, ManagerPayload(), tick)));
  static_cast<void>(core.ApplyManagerStatusFrame(test::StatusSectionFrame(
      "logical_scene", generation + 1U, LogicalScenePayload(), tick)));
  static_cast<void>(core.ApplyManagerStatusFrame(test::StatusSectionFrame(
      "scene_runtime", generation + 2U, SceneRuntimePayload("open", 1U),
      tick)));
}

constexpr std::array<std::array<std::string_view, 3>, 3> kStatusSectionOwners{{
    {"manager", "component_manager", "manager"},
    {"logical_scene", "logical_scene", "logical_scene"},
    {"scene_runtime", "scene_runtime", "scene_runtime"},
}};

void ExpectStatusSectionsFresh(const CanonicalValue &runtime,
                               const std::uint64_t generation) {
  EXPECT_TRUE(std::get<bool>(Member(runtime, "complete").storage()));
  EXPECT_TRUE(Array(runtime, "reasons").empty());
  for (std::size_t index = 0U; index < kStatusSectionOwners.size(); ++index) {
    const auto &[name, kind, owner] = kStatusSectionOwners[index];
    SCOPED_TRACE(name);
    const auto &section = Member(Member(runtime, "sections"), name);
    EXPECT_EQ(Text(section, "freshness"), "fresh");
    EXPECT_TRUE(Array(section, "known_gaps").empty());
    EXPECT_EQ(Unsigned(section, "source_generation"), generation + index);
    EXPECT_EQ(Text(section, "source_owner_kind"), kind);
    EXPECT_EQ(Text(section, "source_owner_id"), owner);
  }
}

void ExpectManagerNotAnswering(const CanonicalValue &runtime) {
  const CanonicalValue::Array not_answering{
      CanonicalValue("manager_status_unavailable")};
  EXPECT_FALSE(std::get<bool>(Member(runtime, "complete").storage()));
  EXPECT_EQ(Array(runtime, "reasons"), not_answering);
  for (const auto &[name, kind, owner] : kStatusSectionOwners) {
    SCOPED_TRACE(name);
    const auto &section = Member(Member(runtime, "sections"), name);
    EXPECT_EQ(Text(section, "freshness"), "stale");
    EXPECT_EQ(Array(section, "known_gaps"), not_answering);
  }
}

TEST(HeadlessApiCore, ManagerStatusFramesMakeTheRuntimeSnapshotComplete) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ApplyStatusSubscription(core, 1U, 7U);
  ExpectStatusSectionsFresh(core.RuntimeSnapshot(), 7U);
}

TEST(HeadlessApiCore, ManagerStatusDisconnectMakesTheManagerNotAnsweringAtOnce) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ApplyStatusSubscription(core, 1U, 7U);
  ExpectStatusSectionsFresh(core.RuntimeSnapshot(), 7U);
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());

  EXPECT_TRUE(core.MarkManagerStatusDisconnected());
  EXPECT_FALSE(core.MarkManagerStatusDisconnected());
  ExpectManagerNotAnswering(core.RuntimeSnapshot());
  // The runtime health alarm names the one condition.
  const auto alarms = core.AlarmSnapshot();
  const auto &provider = OnlyAlarm(alarms);
  EXPECT_EQ(Text(provider, "definition_id"),
            "manyforge.runtime.provider_unavailable");
  EXPECT_EQ(Text(provider, "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Array(Member(provider, "details"), "reasons"),
            (CanonicalValue::Array{CanonicalValue("manager_status_unavailable")}));
}

TEST(HeadlessApiCore, ManagerStatusReconnectResynchronises) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ApplyStatusSubscription(core, 1U, 7U);
  EXPECT_TRUE(core.MarkManagerStatusDisconnected());
  ExpectManagerNotAnswering(core.RuntimeSnapshot());

  // A new subscription: each section waits for its own frame.
  static_cast<void>(
      core.ApplyManagerStatusFrame(test::StatusSnapshotFrame(40U)));
  const auto waiting = core.RuntimeSnapshot();
  EXPECT_FALSE(std::get<bool>(Member(waiting, "complete").storage()));
  EXPECT_EQ(Array(Member(Member(waiting, "sections"), "manager"), "known_gaps"),
            (CanonicalValue::Array{CanonicalValue("manager_source_absent")}));
  ApplyStatusSubscription(core, 41U, 20U);
  ExpectStatusSectionsFresh(core.RuntimeSnapshot(), 20U);
}

TEST(HeadlessApiCore, ManagerStatusSilenceIsNotAnsweringUntilANewTick) {
  TemporaryDirectory directory;
  auto monotonic = std::make_shared<std::int64_t>(1000);
  HeadlessApiCore core(
      Config(directory, "api.epoch.1"),
      HeadlessApiCoreClocks{
          []() {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
          },
          [monotonic]() { return *monotonic; },
      });
  const auto tick_advanced = [&core](const std::string &frame) {
    return std::get<bool>(
        Member(core.ApplyManagerStatusFrame(frame), "tick_advanced").storage());
  };
  ApplyStatusSubscription(core, 1U, 7U);
  ExpectStatusSectionsFresh(core.RuntimeSnapshot(), 7U);

  // No new tick for longer than the silence bound (10 s).
  *monotonic += 10'000'000'001LL;
  ExpectManagerNotAnswering(core.RuntimeSnapshot());
  // A keepalive with a new tick answers again on the same subscription.
  EXPECT_TRUE(tick_advanced(test::StatusKeepaliveFrame(2U)));
  ExpectStatusSectionsFresh(core.RuntimeSnapshot(), 7U);

  // A section on the same tick shows no new loop of the Manager.
  *monotonic += 10'000'000'001LL;
  EXPECT_FALSE(tick_advanced(
      test::StatusSectionFrame("manager", 7U, ManagerPayload(), 2U)));
  ExpectManagerNotAnswering(core.RuntimeSnapshot());
}

// OD-400 amendment: a `scene_change` frame's record comes back from the
// frame's application for History's recorder; any other frame returns null.
TEST(HeadlessApiCore, ManagerStatusFrameReturnsUsableSceneChanges) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ApplyStatusSubscription(core, 1U, 7U);
  const auto record = CanonicalValue(CanonicalValue::Object{
      {"client_address", CanonicalValue(nullptr)},
      {"duration_ms", CanonicalValue(1.5)},
      {"error", CanonicalValue(nullptr)},
      {"operation_kind", CanonicalValue("add_object")},
      {"outcome", CanonicalValue("succeeded")},
      {"principal_id", CanonicalValue(nullptr)},
      {"request_id", CanonicalValue("req-1")},
      {"scene_resource_id", CanonicalValue("box_1")},
      {"scene_revision_id", CanonicalValue(2.0)},
      {"sequence", CanonicalValue(1.0)},
      {"source_label", CanonicalValue("composer_ui")},
      {"transport", CanonicalValue("http")}});
  const auto applied =
      core.ApplyManagerStatusFrame(test::StatusSceneChangeFrame(1U, record, 1U));
  const auto &change = Member(applied, "scene_change");
  ASSERT_TRUE(change.is_object());
  EXPECT_EQ(Text(change, "application_start_id"), test::kStatusFrameStart);
  EXPECT_EQ(Member(change, "record"), record);
  EXPECT_FALSE(std::get<bool>(Member(applied, "control_changed").storage()));
  EXPECT_TRUE(Member(core.ApplyManagerStatusFrame(test::StatusKeepaliveFrame(2U)),
                     "scene_change")
                  .is_null());
  ExpectStatusSectionsFresh(core.RuntimeSnapshot(), 7U);
}

TEST(HeadlessApiCore, ManagerStatusErrorAndInvalidFramesThrowTheirCodes) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto code = [&core](const std::string_view frame) -> std::string {
    try {
      static_cast<void>(core.ApplyManagerStatusFrame(frame));
    } catch (const ManagerStatusStreamError &error) {
      return error.code();
    }
    return "accepted";
  };
  // An error frame carries the Manager's typed error whole: the mirror
  // reports its code.
  auto error = core::MakeError("manager_status_subscribers_full");
  error.producer = "manager";
  EXPECT_EQ(code(content_identity::canonical_json(CanonicalValue(
                CanonicalValue::Object{
                    {"api_version",
                     CanonicalValue("manyforge.manager_status_stream.v5")},
                    {"error", core::ErrorCanonicalValue(error)},
                    {"type", CanonicalValue("error")},
                }))),
            "manager_status_subscribers_full");
  // Anything that is not a LinkError in `error` is not a typed refusal.
  EXPECT_EQ(code(R"({"api_version":"manyforge.manager_status_stream.v5",)"
                 R"("error":{"code":"manager_status_subscribers_full",)"
                 R"("message":"full"},"type":"error"})"),
            "manager_status_stream_invalid");
  EXPECT_EQ(code("not a frame"), "manager_status_stream_invalid");
}

TEST(HeadlessApiCore,
     IndependentlyProjectsTheManagerSelectedNodeEnvironmentWithStableIdentity) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");

  const auto first = core.NodeEnvironmentProjection();
  const auto second = core.NodeEnvironmentProjection();
  const deployment::FilesystemCanonicalEmptyRetainedBundleSource bundle_source(
      MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT);
  const auto admission = bundle_source.load_verified();
  EXPECT_EQ(Text(first, "schema_version"),
            kNodeEnvironmentProjectionApiVersion);
  EXPECT_EQ(Text(first, "retained_bundle_id"),
            admission.retained_bundle_id().value());
  const auto &availability = Member(first, "availability");
  EXPECT_TRUE(std::get<bool>(
      Member(availability, "manager_runtime_converged").storage()));
  EXPECT_FALSE(
      std::get<bool>(Member(availability, "execution_available").storage()));
  const auto &source = Member(first, "source");
  EXPECT_EQ(Text(source, "source_owner_id"),
            "headless-api.cell.node-environment");
  EXPECT_EQ(Text(source, "selection_source_owner_id"),
            "manager");
  EXPECT_EQ(Unsigned(source, "projection_generation"), 1U);
  EXPECT_EQ(Unsigned(Member(second, "source"), "projection_generation"), 1U);
  EXPECT_EQ(Text(Member(second, "source"), "source_content_digest"),
            Text(source, "source_content_digest"));
}

TEST(HeadlessApiCore,
     IndependentlyProjectsTheManagerSelectedSourceModelWithStableIdentity) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");

  const auto first = core.SourceModelProjection();
  const auto second = core.SourceModelProjection();
  const deployment::FilesystemCanonicalEmptyRetainedBundleSource bundle_source(
      MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT);
  const auto admission = bundle_source.load_verified();
  EXPECT_EQ(Text(first, "schema_version"), kSourceModelProjectionApiVersion);
  EXPECT_EQ(Text(first, "retained_bundle_id"),
            admission.retained_bundle_id().value());
  EXPECT_TRUE(Array(first, "occurrences").empty());
  EXPECT_TRUE(Array(first, "targets").empty());
  const auto &source = Member(first, "source");
  EXPECT_EQ(Text(source, "source_owner_id"),
            "headless-api.cell.source-model");
  EXPECT_EQ(Text(source, "selection_source_owner_id"),
            "manager");
  EXPECT_EQ(Unsigned(source, "projection_generation"), 1U);
  EXPECT_EQ(Unsigned(Member(second, "source"), "projection_generation"), 1U);
  EXPECT_EQ(Text(Member(second, "source"), "source_content_digest"),
            Text(source, "source_content_digest"));
}

TEST(HeadlessApiCore,
     SourceModelContextCorrelatesCanonicalEmptyChildrenFromOneRefresh) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");

  const auto context = core.SourceModelContext();
  EXPECT_EQ(context.as_object().size(), 3U);
  EXPECT_EQ(Text(context, "schema_version"), kSourceModelContextSchemaVersion);
  const auto &environment = Member(context, "node_environment");
  const auto &source_model = Member(context, "source_model");
  EXPECT_EQ(Text(environment, "schema_version"),
            kNodeEnvironmentProjectionApiVersion);
  EXPECT_EQ(Text(source_model, "schema_version"),
            kSourceModelProjectionApiVersion);
  EXPECT_EQ(Text(environment, "retained_bundle_id"),
            Text(source_model, "retained_bundle_id"));
  EXPECT_EQ(Text(environment, "graph_revision"),
            Text(source_model, "graph_revision"));

  constexpr std::array<std::string_view, 4> kSelectionFields{
      "selection_projection_generation", "selection_source_content_digest",
      "selection_source_generation",     "selection_source_owner_id",
  };
  EXPECT_EQ(Member(environment, "source")
                .find_object_member("selection_source_owner_epoch"),
            nullptr);
  const auto &environment_source = Member(environment, "source");
  const auto &source_model_source = Member(source_model, "source");
  for (const auto field : kSelectionFields) {
    EXPECT_EQ(Member(environment_source, field),
              Member(source_model_source, field));
  }
  EXPECT_TRUE(Array(source_model, "occurrences").empty());
  EXPECT_TRUE(Array(source_model, "targets").empty());
}

TEST(HeadlessApiCore, ServesOnlyTheExactVerifiedActiveRetainedViewerProduct) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  const deployment::FilesystemCanonicalEmptyRetainedBundleSource bundle_source(
      MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT);
  const auto admission = bundle_source.load_verified();

  const auto urdf = core.ViewerModelUrdf();
  EXPECT_EQ(urdf.asset_kind(), "urdf");
  EXPECT_EQ(urdf.cell_id(), kCellId);
  EXPECT_EQ(urdf.graph_revision(), admission.graph_revision().value());
  EXPECT_EQ(urdf.retained_bundle_id().value(),
            admission.retained_bundle_id().value());
  EXPECT_EQ(urdf.product_id().value(), "cell_viewer_model");
  EXPECT_EQ(urdf.product_contract_id().value(), "manyforge.viewer_model");
  EXPECT_EQ(urdf.media_type(), "application/xml");
  EXPECT_FALSE(urdf.logical_uri().has_value());
  EXPECT_FALSE(urdf.bytes().empty());
  EXPECT_EQ(urdf.byte_size(), urdf.bytes().size());

  try {
    static_cast<void>(
        core.ViewerModelResource(std::string("sha256:") + std::string(64U, 'f'),
                                 "package://fixture/unknown.stl"));
    FAIL() << "stale retained-bundle coordinates selected a viewer resource";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "viewer_model_selection_stale");
  }
  try {
    static_cast<void>(
        core.ViewerModelResource(admission.retained_bundle_id().value(),
                                 "package://fixture/unknown.stl"));
    FAIL() << "unknown logical URI selected a viewer resource";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "viewer_model_resource_not_found");
  }
}

TEST(HeadlessApiCore,
     CanonicalEmptySelectionDoesNotFabricateAssistantModeAvailability) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");

  try {
    static_cast<void>(core.AssistantModeProjection("composer-assistant"));
    FAIL() << "canonical-empty selection produced an assistant mode";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "assistant_component_absent");
  }
  try {
    static_cast<void>(core.AssistantModeContext("composer-assistant"));
    FAIL() << "canonical-empty selection produced an assistant context";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "assistant_component_absent");
  }
}

TEST(HeadlessApiCore, CarriedObjectLossAlarmDetailsRoundTripThroughHistory) {
  const int table = link::schema_json::TableIndex(
      "HistAlarmDetailsSceneCarriedObjectLost");
  ASSERT_GE(table, 0);
  for (const bool signal_failed : {false, true}) {
    for (const bool stop_failed : {false, true}) {
      SCOPED_TRACE(testing::Message() << "signal_failed=" << signal_failed
                                      << " stop_failed=" << stop_failed);
      TemporaryDirectory directory;
      HeadlessApiCore api(Config(directory, "api.epoch.1"), Clocks());
      ManagerStatusFeed status(api);
      status.Section("manager", ManagerPayload());
      status.Section("logical_scene", LogicalScenePayload());

      link::ErrorDetailsScenePoseT pose;
      pose.actual_position = 0.7;
      pose.min_position = 0.4;
      pose.max_position = 0.6;
      pose.scene_resource_id = "box";
      pose.carried_object_attachment_id = "attachment.1";
      pose.controllable_component_id = "robot.1";
      pose.command_target_id = "gripper";
      pose.stop_motion = true;
      pose.detach = false;
      auto error = core::MakeError(core::kCarriedObjectLostReason,
                                   link::ErrorReason::gripper_left_held_range,
                                   std::move(pose));
      error.producer = "component_manager";
      CarriedObjectLossEvent loss{"event-0", "box", error, "attachment.1",
                                  "robot.1", "gripper", core::GraspLostResponseDTO{}};
      loss.signal = signal_failed ? CarriedObjectLossSignal::kFailed
                                  : CarriedObjectLossSignal::kPublished;
      if (signal_failed) loss.signal_error = "io_signal_service_unavailable";
      if (stop_failed) loss.stop_error = "carrier_stop_refused";
      SceneRuntimeStateSnapshot scene;
      scene.initialization_generation = 1U;
      scene.initialization_token = "scene-token";
      scene.reason = "bootstrap";
      scene.carried_object_losses.push_back(loss);
      status.Section("scene_runtime", BuildSceneRuntimeSourcePayload(kCellId, scene));

      const auto alarms = api.AlarmSnapshot();
      const auto &alarm = OnlyAlarm(alarms);
      ASSERT_EQ(Text(alarm, "definition_id"), "scene.carried_object_lost");
      const auto &details = Member(alarm, "details");
      EXPECT_EQ(Member(details, "error"), core::ErrorCanonicalValue(error));
      EXPECT_EQ(details.find_object_member("signal_error") != nullptr, signal_failed);
      EXPECT_EQ(details.find_object_member("stop_error") != nullptr, stop_failed);
      flatbuffers::FlatBufferBuilder builder;
      builder.Finish(link::schema_json::FromCanonicalValue(builder, table, details));
      const auto *root = flatbuffers::GetRoot<flatbuffers::Table>(
          builder.GetBufferPointer());
      EXPECT_EQ(link::schema_json::CanonicalJson(root, table),
                content_identity::canonical_json(details));
    }
  }
}

TEST(HeadlessApiCore,
     SceneFailureReturnsButKeepsAttentionAndRestartReannunciates) {
  TemporaryDirectory directory;
  std::string first_activation;
  {
    HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
    ManagerStatusFeed manager_status(core);
    PublishHealthySources(manager_status, "failed");
    auto alarms = core.AlarmSnapshot();
    const auto &failure = OnlyAlarm(alarms);
    EXPECT_EQ(Text(failure, "definition_id"),
              "manyforge.runtime.scene_initialization_fault");
    first_activation = Text(failure, "activation_id");

    PublishHealthySources(manager_status, "open", 2U);
    alarms = core.AlarmSnapshot();
    const auto &returned = OnlyAlarm(alarms);
    EXPECT_EQ(Text(returned, "lifecycle_state"), "returned_unacknowledged");
    static_cast<void>(core.AcknowledgeAlarm(
        Text(returned, "condition_id"), Text(returned, "activation_id"),
        Unsigned(returned, "record_revision"), Caller(), std::nullopt, true));
    EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  }

  HeadlessApiCore replacement(Config(directory, "api.epoch.2"), Clocks());
  ManagerStatusFeed replacement_status(replacement);
  PublishHealthySources(replacement_status, "failed", 3U);
  const auto replacement_snapshot = replacement.AlarmSnapshot();
  const auto &rediscovered = OnlyAlarm(replacement_snapshot);
  EXPECT_NE(Text(rediscovered, "activation_id"), first_activation);
  EXPECT_EQ(Text(rediscovered, "lifecycle_state"), "active_unacknowledged");
  EXPECT_GE(HistoryCount(replacement), 3U);
}

TEST(
    HeadlessApiCore,
    DistinctAlarmMutationsOutliveSmallHistoryWithoutAcknowledgingNewerActivations) {
  TemporaryDirectory directory;
  auto config = Config(directory, "api.epoch.1");
  // S1.10b: the store (the Manager's in the product) keeps the retention.
  config.history_store_for_test = [history = directory.history_directory(),
                                   start = config.application_start_id] {
    auto budgets = HistorianClassBudgets{};
    budgets.record_bytes[0] = 4 * 1024;
    budgets.record_bytes[1] = 4 * 1024;
    return std::shared_ptr<IRetainedHistoryStore>(
        std::make_shared<SqliteEventHistoryStore>(history, start, HistorianCaptureLimits{},
                                                HistorianWriterClock{}, HistorianCommitObserver{}, budgets));
  };
  HeadlessApiCore core(config, Clocks());
  ManagerStatusFeed manager_status(core);
  std::string old_condition;
  std::string old_activation;
  std::uint64_t old_revision = 0;
  for (std::uint64_t index = 1; index <= 64; ++index) {
    PublishHealthySources(manager_status, "failed", index * 2);
    const auto snapshot = core.AlarmSnapshot();
    const auto &active = OnlyAlarm(snapshot);
    const auto condition = Text(active, "condition_id");
    const auto activation = Text(active, "activation_id");
    const auto revision = Unsigned(active, "record_revision");
    if (!old_activation.empty()) {
      EXPECT_THROW(static_cast<void>(core.AcknowledgeAlarm(
                       old_condition, old_activation, old_revision,
                       Caller("late.previous"), std::nullopt, true)),
                   OperatorAlarmError);
    }
    const auto acknowledged = core.AcknowledgeAlarm(
        condition, activation, revision, Caller("ack." + std::to_string(index)),
        std::nullopt, true);
    EXPECT_EQ(Array(acknowledged, "audit_event_ids").size(), 1U);
    const auto duplicate = core.AcknowledgeAlarm(
        condition, activation, revision,
        Caller("retry." + std::to_string(index)), std::nullopt, true);
    EXPECT_TRUE(Array(duplicate, "audit_event_ids").empty());
    PublishHealthySources(manager_status, "open", index * 2 + 1);
    EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
    // A full History queue raises an alarm of its own.
    HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
    old_condition = condition;
    old_activation = activation;
    old_revision = revision;
  }
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  HistorianQuery query;
  query.limit = 32U;
  const auto page = core.HistoryQueryPage(query, false);
  const auto &retention = Member(page, "retention");
  const auto &partitions = Array(retention, "partitions");
  ASSERT_EQ(partitions.size(), 5U);
  // The alarm mutation identity outlives the records pruned by these budgets.
  for (std::size_t index = 0U; index < 2U; ++index) {
    EXPECT_LE(std::stoull(Text(partitions[index], "retained_bytes")), 4U * 1024U);
    EXPECT_GT(std::stoull(Text(partitions[index], "pruned_count")), 0U);
  }
}

TEST(HeadlessApiCore,
     ProgramModelAttemptIsValidatedAndSynchronouslyStoredInHistorian) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto record = ProgramModelAttemptRecord();

  const auto receipt = core.CommitProgramModelAttempt(record);

  EXPECT_EQ(Text(receipt, "schema_version"),
            "manyforge.program_model_receiver_commit.v1");
  EXPECT_EQ(Text(receipt, "record_id"),
            "80000000000000010000000000010101");
  EXPECT_EQ(Text(receipt, "status"), "stored");
  EXPECT_FALSE(Text(receipt, "event_id").empty());

  const auto duplicate_receipt = core.CommitProgramModelAttempt(record);
  EXPECT_EQ(Text(duplicate_receipt, "status"), "duplicate");
  EXPECT_EQ(Text(duplicate_receipt, "event_id"), Text(receipt, "event_id"));

  HistorianQuery query;
  query.components.insert("manyforge.program");
  query.event_types.insert("program_model_attempt");
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 1U);
  const auto &event = Member(Array(page, "events").front(), "event");
  EXPECT_EQ(Text(event, "severity"), "INFO");
  EXPECT_EQ(Member(event, "payload"), record);

  auto conflicting_identity = record.as_object();
  for (auto &[name, value] : conflicting_identity) {
    if (name == "model_version") {
      value = CanonicalValue("conflicting-version");
    }
  }
  EXPECT_THROW(static_cast<void>(core.CommitProgramModelAttempt(
                   CanonicalValue(std::move(conflicting_identity)))),
               EventHistorianError);
  EXPECT_EQ(Array(core.HistoryPage(query), "events").size(), 1U);

  const auto failure_receipt =
      core.CommitProgramModelAttempt(ProgramModelAttemptRecord(false));
  EXPECT_EQ(Text(failure_receipt, "record_id"),
            "80000000000000010000000000010102");
  EXPECT_EQ(Text(failure_receipt, "status"), "stored");
  EXPECT_EQ(Array(core.HistoryPage(query), "events").size(), 2U);

  try {
    static_cast<void>(core.CommitProgramModelAttempt(
        CanonicalValue(CanonicalValue::Object{})));
    FAIL() << "malformed Program model-attempt record was accepted";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "headless_program_model_attempt_invalid");
  }

  auto empty_identity = ProgramModelAttemptRecord().as_object();
  for (auto &[name, value] : empty_identity) {
    if (name == "model_attempt_id") {
      value = CanonicalValue("");
    }
  }
  EXPECT_THROW(static_cast<void>(core.CommitProgramModelAttempt(
                   CanonicalValue(std::move(empty_identity)))),
               OperatorAlarmError);

  core.Shutdown();
  HeadlessApiCore replacement(Config(directory, "api.epoch.2"), Clocks());
  const auto restart_receipt = replacement.CommitProgramModelAttempt(record);
  EXPECT_EQ(Text(restart_receipt, "status"), "duplicate");
  EXPECT_EQ(Text(restart_receipt, "event_id"), Text(receipt, "event_id"));
  EXPECT_EQ(Array(replacement.HistoryPage(query), "events").size(), 2U);
  // A later start repeats run numbers and attempt counters: its attempt with
  // the same model_attempt_id is another event, never a conflict.
  auto later_start = record.as_object();
  for (auto &[name, value] : later_start) {
    if (name == "application_start_id") value = CanonicalValue("3f9a0000000000b2");
  }
  const auto later_receipt =
      replacement.CommitProgramModelAttempt(CanonicalValue(std::move(later_start)));
  EXPECT_EQ(Text(later_receipt, "status"), "stored");
  EXPECT_NE(Text(later_receipt, "event_id"), Text(receipt, "event_id"));
}

TEST(HeadlessApiCore,
     ConcurrentProgramModelAttemptsWithOneIdentityStoreExactlyOnce) {
  // OD-221: the write runs after the core lock; the store alone decides.
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto record = ProgramModelAttemptRecord();
  constexpr std::size_t kCallers = 8U;
  std::vector<std::string> statuses(kCallers);
  std::atomic<bool> go{false};
  std::vector<std::thread> callers;
  for (std::size_t index = 0; index < kCallers; ++index) {
    callers.emplace_back([&, index] {
      while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
      statuses[index] = Text(core.CommitProgramModelAttempt(record), "status");
    });
  }
  go.store(true, std::memory_order_release);
  for (auto &caller : callers) caller.join();
  EXPECT_EQ(std::count(statuses.begin(), statuses.end(), "stored"), 1);
  EXPECT_EQ(std::count(statuses.begin(), statuses.end(), "duplicate"),
            static_cast<std::ptrdiff_t>(kCallers - 1U));
  HistorianQuery query;
  query.components.insert("manyforge.program");
  query.event_types.insert("program_model_attempt");
  EXPECT_EQ(Array(core.HistoryPage(query), "events").size(), 1U);
}

TEST(HeadlessApiCore, ProgramModelAttemptRacingShutdownIsStoredOrRefusedAsClosed) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  std::atomic<bool> go{false};
  std::string outcome;
  std::thread caller([&] {
    while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
    try {
      outcome = Text(core.CommitProgramModelAttempt(ProgramModelAttemptRecord()), "status");
    } catch (const manyforge::core::TypedError &error) {
      outcome = error.code();
    }
  });
  go.store(true, std::memory_order_release);
  core.Shutdown();
  caller.join();
  // Accepted difference (OD-221): a call racing Shutdown may meet the closed
  // store instead of the closed core.
  EXPECT_TRUE(outcome == "stored" || outcome == "headless_api_closed" ||
              outcome == "historian_closed")
      << outcome;
  try {
    static_cast<void>(core.CommitProgramModelAttempt(ProgramModelAttemptRecord(false)));
    FAIL() << "a model attempt was accepted after Shutdown";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "headless_api_closed");
  }
}

TEST(HeadlessApiCore,
     ClientIncidentTransitionsAreStrictSparseAndDurablyQueued) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());

  const auto activated = core.RecordClientIncident(
      "client-incident.one", "control_delayed", "activated",
      std::optional<std::uint64_t>{1U}, "client.one", "operator_ui", "heartbeat_delayed",
      1U, 600'000'000U, 100U, 100U);
  EXPECT_EQ(Text(activated, "schema_version"),
            "manyforge.client_incident_record.v1");
  EXPECT_TRUE(std::get<bool>(Member(activated, "recorded").storage()));
  const auto resolved = core.RecordClientIncident(
      "client-incident.one", "control_delayed", "resolved",
      std::optional<std::uint64_t>{1U}, "client.one", "operator_ui", "heartbeat_recovered",
      3U, 700'000'000U, 100U, 800U,
      {{"program_run_id", "run.at.incident"},
       {"scene_id", "scene.at.incident"},
       {"program_source_current", "false"}});
  EXPECT_TRUE(std::get<bool>(Member(resolved, "recorded").storage()));

  HistorianQuery query;
  query.components.insert("manyforge.composer");
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 2U);
  const auto &newest = Member(Array(page, "events").front(), "event");
  EXPECT_EQ(Text(newest, "event_type"), "client_incident_resolved");
  EXPECT_EQ(Text(newest, "severity"), "INFO");
  const auto &payload = Member(newest, "payload");
  EXPECT_EQ(Text(payload, "original_severity"), "WARN");
  EXPECT_EQ(Text(payload, "first_observed_ns"), "100");
  EXPECT_EQ(Text(payload, "last_observed_ns"), "800");
  EXPECT_EQ(Text(Member(payload, "causal_context"), "program_run_id"),
            "run.at.incident");
  EXPECT_EQ(Text(Member(payload, "causal_context"), "scene_id"),
            "scene.at.incident");
  EXPECT_EQ(Text(Member(payload, "causal_context"), "capture_semantics"),
            "last_received_source_facts");

  constexpr auto kBeyondJsonSafeInteger = std::uint64_t{1} << 53U;
  EXPECT_NO_THROW(static_cast<void>(core.RecordClientIncident(
      "client-incident.long-lived", "control_delayed", "activated",
      std::optional<std::uint64_t>{1U}, "client.one", "operator_ui", "heartbeat_delayed",
      1U, 600'000'000U, kBeyondJsonSafeInteger + 1U,
      kBeyondJsonSafeInteger + 2U)));

  try {
    static_cast<void>(core.RecordClientIncident(
        "client-incident.invalid", "arbitrary_event", "activated",
        std::optional<std::uint64_t>{1U}, "client.one", "operator_ui", "forged", 1U,
        std::nullopt, 1U, 1U));
    FAIL() << "arbitrary client event kind was accepted";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "client_incident_invalid");
  }
}

TEST(HeadlessApiCore, ViewerClientIncidentsAreErrorsWithTheirClosedKinds) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const std::vector<std::string> kinds{
      "viewer_model_unavailable", "viewer_scene_unverified",
      "viewer_observation_stale", "viewer_geometry_unavailable"};
  std::uint64_t observed = 100U;
  for (const auto &kind : kinds) {
    const auto receipt = core.RecordClientIncident(
        "client-incident." + kind, kind, "activated", std::optional<std::uint64_t>{1U},
        "client.one", "operator_ui", kind, 1U, std::nullopt, observed,
        observed);
    EXPECT_TRUE(std::get<bool>(Member(receipt, "recorded").storage())) << kind;
    ++observed;
  }

  HistorianQuery query;
  query.components.insert("manyforge.composer");
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), kinds.size());
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    // An unavailable or unverified view of the applied cell is an error, so
    // its activation is retained with the important partition's evidence.
    EXPECT_EQ(Text(event, "event_type"), "client_incident_activated");
    EXPECT_EQ(Text(event, "severity"), "ERROR");
    EXPECT_EQ(Text(Member(event, "payload"), "original_severity"), "ERROR");
  }
}

TEST(HeadlessApiCore, InvalidControlProjectionIsAnErrorIncident) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto receipt = core.RecordClientIncident(
      "client-incident.projection", "control_projection_invalid", "activated",
      std::optional<std::uint64_t>{1U}, "client.one", "operator_ui",
      "invalid_projection:delta:42", 1U, std::nullopt, 100U, 100U);
  EXPECT_TRUE(std::get<bool>(Member(receipt, "recorded").storage()));

  HistorianQuery query;
  query.components.insert("manyforge.composer");
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 1U);
  const auto &event = Member(Array(page, "events").front(), "event");
  EXPECT_EQ(Text(event, "event_type"), "client_incident_activated");
  EXPECT_EQ(Text(event, "severity"), "ERROR");
  EXPECT_EQ(Text(Member(event, "payload"), "incident_kind"),
            "control_projection_invalid");
  EXPECT_EQ(Text(Member(event, "payload"), "reason_code"),
            "invalid_projection:delta:42");
}

TEST(HeadlessApiCore, ComponentActionAndApplyOutcomesAreRecordedOnce) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto error = [](const std::string &code) {
    return CanonicalValue(CanonicalValue::Object{
        {"code", CanonicalValue(code)}});
  };
  const auto action = [&](const std::string &outcome, CanonicalValue failure) {
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.activity_event.v5")},
        {"kind", CanonicalValue("component_action")},
        {"subject", CanonicalValue("lite6_arm")},
        {"action", CanonicalValue("enable")},
        {"outcome", CanonicalValue(outcome)},
        {"error", std::move(failure)},
        {"components", CanonicalValue(CanonicalValue::Array{})}});
  };
  EXPECT_TRUE(std::get<bool>(
      Member(core.RecordActivity(action("failed",
                                        error("xarm_joint_angles_unavailable"))),
             "recorded")
          .storage()));
  EXPECT_TRUE(std::get<bool>(
      Member(core.RecordActivity(action("succeeded", CanonicalValue(nullptr))),
             "recorded")
          .storage()));
  // A failure needs its typed error, and an unknown outcome is refused.
  for (auto invalid : {action("failed", CanonicalValue(nullptr)),
                       action("exploded", error("x"))}) {
    try {
      static_cast<void>(core.RecordActivity(std::move(invalid)));
      FAIL() << "an invalid activity record was accepted";
    } catch (const OperatorAlarmError &failure) {
      EXPECT_EQ(failure.code(), "activity_record_invalid");
    }
  }

  HistorianQuery query;
  query.event_types = {"component_action_finished"};
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 2U);
  std::map<std::string, std::string> severities;
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    if (Text(event, "event_type") == "program_node_attempt_finished") {
      // Stamped at the attempt's end on the Runner's clocks.
      EXPECT_EQ(Text(event, "occurred_at_ns"), "5000000000");
      EXPECT_EQ(Text(event, "occurred_at_utc_ns"), "1795514401365000000");
      EXPECT_EQ(Text(Member(event, "payload"), "clock_owner"),
                "program_runner:api.epoch.1");
    }
    severities[Text(event, "component") + "/" +
               Text(Member(event, "payload"), "outcome")] =
        Text(event, "severity");
  }
  EXPECT_EQ(severities, (std::map<std::string, std::string>{
                            {"lite6_arm/failed", "ERROR"},
                            {"lite6_arm/succeeded", "INFO"}}));
}

// OD-547 (1), OD-549 (4): Headless records an error no writer keeps yet
// whole, under its own reference (its epoch, its sequence from 1), named at
// the record's top level; an error a writer already keeps keeps that
// reference and the record names none.
TEST(HeadlessApiCore, ActivityErrorsGetHeadlessReferences) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto action = [](CanonicalValue failure) {
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.activity_event.v5")},
        {"kind", CanonicalValue("component_action")},
        {"subject", CanonicalValue("lite6_arm")},
        {"action", CanonicalValue("enable")},
        {"outcome", CanonicalValue("refused")},
        {"error", std::move(failure)},
        {"components", CanonicalValue(CanonicalValue::Array{})}});
  };
  const auto integer = [](const CanonicalValue &value) -> std::uint64_t {
    if (const auto *text = std::get_if<std::string>(&value.storage())) return std::stoull(*text);
    return static_cast<std::uint64_t>(std::get<double>(value.storage()));
  };
  const auto receipt = core.RecordActivity(action(CanonicalValue(CanonicalValue::Object{
      {"code", CanonicalValue("execution_rejected")},
      {"producer", CanonicalValue("headless_api")},
      {"details", CanonicalValue(CanonicalValue::Object{
                      {"component_id", CanonicalValue("lite6_arm")}})}})));
  ASSERT_TRUE(std::get<bool>(Member(receipt, "recorded").storage()));
  const auto &reference = Member(receipt, "reference");
  core::ErrorReference minted;
  minted.writer_epoch = integer(Member(reference, "writer_epoch"));
  minted.sequence = integer(Member(reference, "sequence"));
  EXPECT_NE(minted.writer_epoch, 0U);
  EXPECT_EQ(minted.sequence, 1U);

  CanonicalValue kept_reference(CanonicalValue::Object{
      {"sequence", CanonicalValue(4.0)}, {"writer_epoch", CanonicalValue(9.0)}});
  const auto relayed = core.RecordActivity(action(CanonicalValue(CanonicalValue::Object{
      {"code", CanonicalValue("execution_rejected")}, {"reference", kept_reference}})));
  EXPECT_EQ(relayed.find_object_member("reference"), nullptr);

  HistorianQuery query;
  query.event_types = {"component_action_finished"};
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 2U);
  std::size_t named = 0U;
  for (const auto &stored : Array(page, "events")) {
    const auto &payload = Member(Member(stored, "event"), "payload");
    const auto &error = Member(payload, "error");
    if (const auto *key = payload.find_object_member("error_reference")) {
      ++named;
      EXPECT_EQ(key->as_string(), core::ErrorReferenceText(minted));
      EXPECT_EQ(Member(error, "reference"), reference);
      EXPECT_EQ(Text(Member(error, "details"), "component_id"), "lite6_arm");
    } else {
      EXPECT_EQ(Member(error, "reference"), kept_reference);
    }
  }
  EXPECT_EQ(named, 1U);
}

// C25, OD-549 (9): one record per source and window, its first rejection
// whole and no reference.
TEST(HeadlessApiCore, RequestRejectionsAreOneRecordPerSourceAndWindow) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const CanonicalValue first(CanonicalValue::Object{
      {"code", CanonicalValue("request_invalid")},
      {"details", CanonicalValue(CanonicalValue::Object{
                      {"body.scale", CanonicalValue("missing")}})},
      {"producer", CanonicalValue("headless_api")}});
  EXPECT_TRUE(std::get<bool>(
      Member(core.RecordRequestRejections(std::string("192.168.1.5"), 60'000'000'000U,
                                          120'000'000'000U, 3U, first),
             "recorded")
          .storage()));
  EXPECT_TRUE(std::get<bool>(
      Member(core.RecordRequestRejections(std::nullopt, 60'000'000'000U, 120'000'000'000U,
                                          4294967295U, first),
             "recorded")
          .storage()));
  for (const auto count : {0U}) {
    try {
      static_cast<void>(core.RecordRequestRejections(std::string("x"), 1U, 2U, count, first));
      FAIL() << "an empty window was recorded";
    } catch (const OperatorAlarmError &failure) {
      EXPECT_EQ(failure.code(), "activity_record_invalid");
    }
  }
  HistorianQuery query;
  query.event_types = {"requests_rejected"};
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 2U);
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    EXPECT_EQ(Text(event, "component"), "manyforge.headless");
    EXPECT_EQ(Text(event, "severity"), "WARN");
    const auto &payload = Member(event, "payload");
    EXPECT_EQ(Member(payload, "first_rejection"), first);
    EXPECT_EQ(Text(payload, "window_start_ns"), "60000000000");
    EXPECT_EQ(Text(payload, "window_end_ns"), "120000000000");
    EXPECT_EQ(payload.find_object_member("error_reference"), nullptr);
  }
}

TEST(HeadlessApiCore, ProgramResetOutcomesAreRecordedWithTheirFacts) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto facts = [](CanonicalValue scene_revision_id,
                        CanonicalValue scene_content_hash) {
    return CanonicalValue(CanonicalValue::Object{
        {"reload_initial_scene", CanonicalValue(true)},
        {"reset_robot_position", CanonicalValue(false)},
        {"reset_stored_values", CanonicalValue(true)},
        {"program_run_id", CanonicalValue(7.0)},
        {"program_revision", CanonicalValue(Digest('1'))},
        {"applied_record_digest", CanonicalValue(Digest('2'))},
        {"scene_revision_id", std::move(scene_revision_id)},
        {"scene_content_hash", std::move(scene_content_hash)},
        {"cause_code", CanonicalValue(nullptr)}});
  };
  const auto reset = [](const std::string &outcome, CanonicalValue failure,
                        CanonicalValue reset_facts) {
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.activity_event.v5")},
        {"kind", CanonicalValue("program_reset")},
        {"subject", CanonicalValue("program_reset")},
        {"action", CanonicalValue(nullptr)},
        {"outcome", CanonicalValue(outcome)},
        {"error", std::move(failure)},
        {"components", CanonicalValue(CanonicalValue::Array{})},
        {"reset", std::move(reset_facts)}});
  };
  const auto error = CanonicalValue(CanonicalValue::Object{
      {"code", CanonicalValue("authoring_not_ready")}});
  EXPECT_TRUE(std::get<bool>(
      Member(core.RecordActivity(reset(
                 "succeeded", CanonicalValue(nullptr),
                 facts(CanonicalValue(10.0), CanonicalValue(Digest('3'))))),
             "recorded")
          .storage()));
  EXPECT_TRUE(std::get<bool>(
      Member(core.RecordActivity(
                 reset("refused", error,
                       facts(CanonicalValue(nullptr), CanonicalValue(nullptr)))),
             "recorded")
          .storage()));
  // A reset record needs its facts, all three options as booleans, complete
  // scene revisions, its typed error on a failure, and only the Reset
  // outcomes.
  auto missing = reset("succeeded", CanonicalValue(nullptr),
                       facts(CanonicalValue(nullptr), CanonicalValue(nullptr)))
                     .as_object();
  std::erase_if(missing, [](const auto &member) { return member.first == "reset"; });
  const auto stored_values = [&](std::optional<CanonicalValue> value) {
    auto changed = facts(CanonicalValue(nullptr), CanonicalValue(nullptr)).as_object();
    std::erase_if(changed, [](const auto &member) {
      return member.first == "reset_stored_values";
    });
    if (value) changed.emplace_back("reset_stored_values", std::move(*value));
    return reset("succeeded", CanonicalValue(nullptr), CanonicalValue(std::move(changed)));
  };
  for (auto invalid :
       {CanonicalValue(std::move(missing)), stored_values(std::nullopt),
        stored_values(CanonicalValue("true")),
        reset("succeeded", CanonicalValue(nullptr),
              facts(CanonicalValue(10.0), CanonicalValue(nullptr))),
        reset("succeeded", CanonicalValue(nullptr),
              facts(CanonicalValue(0.0), CanonicalValue(Digest('3')))),
        reset("failed", CanonicalValue(nullptr),
              facts(CanonicalValue(nullptr), CanonicalValue(nullptr))),
        reset("accepted", CanonicalValue(nullptr),
              facts(CanonicalValue(nullptr), CanonicalValue(nullptr)))}) {
    try {
      static_cast<void>(core.RecordActivity(std::move(invalid)));
      FAIL() << "an invalid Program Reset record was accepted";
    } catch (const OperatorAlarmError &failure) {
      EXPECT_EQ(failure.code(), "activity_record_invalid");
    }
  }

  HistorianQuery query;
  query.event_types = {"program_reset_finished"};
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 2U);
  std::map<std::string, std::string> severities;
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    if (Text(event, "event_type") == "program_node_attempt_finished") {
      // Stamped at the attempt's end on the Runner's clocks.
      EXPECT_EQ(Text(event, "occurred_at_ns"), "5000000000");
      EXPECT_EQ(Text(event, "occurred_at_utc_ns"), "1795514401365000000");
      EXPECT_EQ(Text(Member(event, "payload"), "clock_owner"),
                "program_runner:api.epoch.1");
    }
    EXPECT_EQ(Text(event, "component"), "manyforge.program_runner");
    EXPECT_TRUE(std::get<bool>(
        Member(Member(Member(event, "payload"), "reset"), "reset_stored_values")
            .storage()));
    severities[Text(Member(event, "payload"), "outcome")] =
        Text(event, "severity");
  }
  EXPECT_EQ(severities, (std::map<std::string, std::string>{
                            {"refused", "WARN"}, {"succeeded", "INFO"}}));
}

TEST(HeadlessApiCore, NodeAttemptsAndSceneChangesAreRecordedWithTheirFacts) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto error = CanonicalValue(CanonicalValue::Object{
      {"code", CanonicalValue("motion_plan_failed")},
      {"details", CanonicalValue(CanonicalValue::Object{
                      {"input_problem", CanonicalValue("invalid")}})}});
  const auto attempt_facts = [](CanonicalValue started_at_utc_ns,
                                CanonicalValue duration_ms) {
    return CanonicalValue(CanonicalValue::Object{
        {"program_run_id", CanonicalValue(3.0)},
        {"node_instance_id", CanonicalValue("add_box")},
        {"node_attempt_id", CanonicalValue(12.0)},
        {"started_at_utc_ns", std::move(started_at_utc_ns)},
        {"finished_at_ns", CanonicalValue("5000000000")},
        {"finished_at_utc_ns", CanonicalValue("1795514401365000000")},
        {"duration_ms", std::move(duration_ms)},
        {"scene_operation", CanonicalValue("add_object")},
        {"scene_resource_id", CanonicalValue("box_1")},
        // activity_event v3 (S1.10b); OD-508 deleted `triggers`, OD-505 (71)
        // added the deciding F4 `assessment` (null: none).
        {"caused_by", CanonicalValue(nullptr)},
        {"ended_by", CanonicalValue(nullptr)},
        {"assessment", CanonicalValue(nullptr)}});
  };
  const auto attempt = [](const std::string &outcome, CanonicalValue failure,
                          CanonicalValue facts) {
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.activity_event.v5")},
        {"kind", CanonicalValue("program_node_attempt")},
        {"subject", CanonicalValue("scene.add_object")},
        {"action", CanonicalValue(nullptr)},
        {"outcome", CanonicalValue(outcome)},
        {"error", std::move(failure)},
        {"components", CanonicalValue(CanonicalValue::Array{})},
        {"attempt", std::move(facts)}});
  };
  // OD-400: the Manager start and the change's sequence in it, both null
  // or both set.
  const auto change_facts = [](CanonicalValue scene_revision_id,
                               CanonicalValue manager_start_id =
                                   CanonicalValue(nullptr),
                               CanonicalValue sequence = CanonicalValue(nullptr)) {
    return CanonicalValue(CanonicalValue::Object{
        {"scene_resource_id", CanonicalValue("box_1")},
        {"source_label", CanonicalValue("composer_ui")},
        {"principal_id", CanonicalValue(nullptr)},
        {"duration_ms", CanonicalValue(12.5)},
        {"scene_revision_id", std::move(scene_revision_id)},
        {"manager_start_id", std::move(manager_start_id)},
        {"sequence", std::move(sequence)}});
  };
  const auto change = [](const std::string &subject, const std::string &outcome,
                         CanonicalValue failure, CanonicalValue facts) {
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.activity_event.v5")},
        {"kind", CanonicalValue("scene_change")},
        {"subject", CanonicalValue(subject)},
        {"action", CanonicalValue(nullptr)},
        {"outcome", CanonicalValue(outcome)},
        {"error", std::move(failure)},
        {"components", CanonicalValue(CanonicalValue::Array{})},
        {"scene_change", std::move(facts)}});
  };
  const auto wall = CanonicalValue("1795514400125000000");
  for (auto valid :
       {attempt("failed", error, attempt_facts(wall, CanonicalValue(1240.0))),
        attempt("stopped", CanonicalValue(nullptr),
                attempt_facts(wall, CanonicalValue(0.0))),
        change("add_object", "succeeded", CanonicalValue(nullptr),
               change_facts(CanonicalValue(4.0))),
        change("add_object", "refused", error,
               change_facts(CanonicalValue(nullptr))),
        change("add_object", "succeeded", CanonicalValue(nullptr),
               change_facts(CanonicalValue(5.0),
                            CanonicalValue("0123456789abcdef"),
                            CanonicalValue(3.0)))}) {
    EXPECT_TRUE(std::get<bool>(
        Member(core.RecordActivity(std::move(valid)), "recorded").storage()));
  }
  // Every operation a scene transaction can hold.
  for (const char *operation :
       {"add_object", "upsert_object", "remove_object", "update_object_pose",
        "attach_carried_object", "detach_carried_object",
        "detach_carried_object_at_current_pose", "set_collision_policy",
        "replace_observed_set"}) {
    SCOPED_TRACE(operation);
    EXPECT_TRUE(std::get<bool>(
        Member(core.RecordActivity(change(operation, "succeeded", CanonicalValue(nullptr),
                                          change_facts(CanonicalValue(6.0)))),
               "recorded")
            .storage()));
  }
  // Exact facts, a parseable start, a non-negative duration, the error only
  // on a failed or interrupted attempt, and only known scene operations.
  auto missing = attempt("succeeded", CanonicalValue(nullptr),
                         attempt_facts(wall, CanonicalValue(1.0)))
                     .as_object();
  std::erase_if(missing,
                [](const auto &member) { return member.first == "attempt"; });
  for (auto invalid :
       {CanonicalValue(std::move(missing)),
        attempt("succeeded", CanonicalValue(nullptr),
                attempt_facts(CanonicalValue("yesterday"), CanonicalValue(1.0))),
        attempt("succeeded", CanonicalValue(nullptr),
                attempt_facts(wall, CanonicalValue(-1.0))),
        attempt("failed", CanonicalValue(nullptr),
                attempt_facts(wall, CanonicalValue(1.0))),
        attempt("stopped", error, attempt_facts(wall, CanonicalValue(1.0))),
        attempt("refused", error, attempt_facts(wall, CanonicalValue(1.0))),
        change("rename_object", "succeeded", CanonicalValue(nullptr),
               change_facts(CanonicalValue(4.0))),
        change("NONE", "succeeded", CanonicalValue(nullptr),
               change_facts(CanonicalValue(4.0))),
        change("add_object", "succeeded", CanonicalValue(nullptr),
               change_facts(CanonicalValue(0.0))),
        change("add_object", "unknown", CanonicalValue(nullptr),
               change_facts(CanonicalValue(nullptr))),
        // Only one of the Manager start and the sequence, or no sequence.
        change("add_object", "succeeded", CanonicalValue(nullptr),
               change_facts(CanonicalValue(4.0),
                            CanonicalValue("0123456789abcdef"))),
        change("add_object", "succeeded", CanonicalValue(nullptr),
               change_facts(CanonicalValue(4.0), CanonicalValue(nullptr),
                            CanonicalValue(3.0))),
        change("add_object", "succeeded", CanonicalValue(nullptr),
               change_facts(CanonicalValue(4.0),
                            CanonicalValue("0123456789abcdef"),
                            CanonicalValue(0.0)))}) {
    try {
      static_cast<void>(core.RecordActivity(std::move(invalid)));
      FAIL() << "an invalid node attempt or scene change record was accepted";
    } catch (const OperatorAlarmError &failure) {
      EXPECT_EQ(failure.code(), "activity_record_invalid");
    }
  }

  HistorianQuery query;
  query.event_types = {"program_node_attempt_finished", "scene_change_finished"};
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  CanonicalValue page;
  do {
    page = core.HistoryPage(query);
    if (Array(page, "events").size() == 14U) break;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  ASSERT_EQ(Array(page, "events").size(), 14U);
  std::map<std::string, std::string> severities;
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    if (Text(event, "event_type") == "program_node_attempt_finished") {
      // Stamped at the attempt's end on the Runner's clocks.
      EXPECT_EQ(Text(event, "occurred_at_ns"), "5000000000");
      EXPECT_EQ(Text(event, "occurred_at_utc_ns"), "1795514401365000000");
      EXPECT_EQ(Text(Member(event, "payload"), "clock_owner"),
                "program_runner:api.epoch.1");
    }
    severities[Text(event, "component") + "/" + Text(event, "event_type") +
               "/" + Text(Member(event, "payload"), "outcome")] =
        Text(event, "severity");
  }
  // A failed node attempt is WARN, never ERROR (ordinary control flow).
  EXPECT_EQ(severities,
            (std::map<std::string, std::string>{
                {"manyforge.program_runner/program_node_attempt_finished/failed",
                 "WARN"},
                {"manyforge.program_runner/program_node_attempt_finished/stopped",
                 "INFO"},
                {"manyforge.scene/scene_change_finished/refused", "WARN"},
                {"manyforge.scene/scene_change_finished/succeeded", "INFO"}}));
}

TEST(HeadlessApiCore, CommandsOutputWritesAndRunEventsAreRecordedWithCallers) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  using Object = CanonicalValue::Object;
  const auto error = CanonicalValue(Object{
      {"code", CanonicalValue("control_freshness_expired")}});
  const auto caller = [](const std::string &transport) {
    return CanonicalValue(Object{{"request_key", CanonicalValue("key.1")},
                                 {"source_label", CanonicalValue("composer_ui")},
                                 {"transport", CanonicalValue(transport)}});
  };
  const auto record = [](const std::string &kind, const std::string &subject,
                         const std::string &outcome, CanonicalValue failure,
                         const std::string &facts_name, Object facts,
                         std::optional<CanonicalValue> who = std::nullopt) {
    Object fields{
        {"schema_version", CanonicalValue("manyforge.activity_event.v5")},
        {"kind", CanonicalValue(kind)},
        {"subject", CanonicalValue(subject)},
        {"action", CanonicalValue(nullptr)},
        {"outcome", CanonicalValue(outcome)},
        {"error", std::move(failure)},
        {"components", CanonicalValue(CanonicalValue::Array{})},
        {facts_name, CanonicalValue(std::move(facts))}};
    if (who) fields.emplace_back("caller", std::move(*who));
    return CanonicalValue(std::move(fields));
  };
  const auto command = [&](const std::string &outcome, CanonicalValue failure,
                           Object facts, std::optional<CanonicalValue> who) {
    return record("command_finished", "execute", outcome, std::move(failure),
                  "command", std::move(facts), std::move(who));
  };
  const auto output = [&](const std::string &outcome, CanonicalValue failure) {
    return record("io_output_written", "gripper/DO3", outcome, std::move(failure),
                  "io_output",
                  Object{{"value", CanonicalValue(true)},
                         {"duration_ms", CanonicalValue(2.5)},
                         {"origin", CanonicalValue(nullptr)}},
                  caller("http"));
  };
  const auto run_facts = [](CanonicalValue run, double revision) {
    return Object{{"program_run_id", std::move(run)},
                  {"occurred_at_ns", CanonicalValue("5000000000")},
                  {"occurred_at_utc_ns", CanonicalValue("1795514401365000000")},
                  {"program_revision", CanonicalValue(revision)}};
  };
  const auto run = [&](const std::string &subject, const std::string &outcome,
                       CanonicalValue failure, double revision) {
    return record("program_run_event", subject, outcome, std::move(failure),
                  "run_event", run_facts(CanonicalValue(3.0), revision));
  };
  // Any kind may name its caller.
  auto component = CanonicalValue(Object{
      {"schema_version", CanonicalValue("manyforge.activity_event.v5")},
      {"kind", CanonicalValue("component_action")},
      {"subject", CanonicalValue("lite6_arm")},
      {"action", CanonicalValue("enable")},
      {"outcome", CanonicalValue("succeeded")},
      {"error", CanonicalValue(nullptr)},
      {"components", CanonicalValue(CanonicalValue::Array{})},
      {"caller", caller("mcp")}});
  for (auto valid :
       {command("refused", error,
                Object{{"repeat_count", CanonicalValue(3.0)},
                       {"code", CanonicalValue("control_freshness_expired")}},
                caller("ws")),
        command("accepted", CanonicalValue(nullptr),
                Object{{"repeat_count", CanonicalValue(1.0)}}, std::nullopt),
        output("succeeded", CanonicalValue(nullptr)), output("failed", error),
        run("program_run_started", "started", CanonicalValue(nullptr), 1.0),
        run("program_run_finished", "failed", error, 2.0),
        run("program_run_finished", "halted", CanonicalValue(nullptr), 3.0),
        std::move(component)}) {
    EXPECT_TRUE(std::get<bool>(
        Member(core.RecordActivity(std::move(valid)), "recorded").storage()));
  }
  // A known transport, scalar facts, the required facts, a closed caller,
  // the error only on a failed run event, and only the kind's outcomes.
  auto no_run_id = run_facts(CanonicalValue(3.0), 1.0);
  no_run_id.front() = {"node_instance_id", CanonicalValue("move")};
  for (auto invalid :
       {command("refused", error, Object{{"repeat_count", CanonicalValue(1.0)}},
                caller("grpc")),
        command("refused", error, Object{{"repeat_count", CanonicalValue(1.0)}},
                CanonicalValue(Object{})),
        command("refused", error, Object{{"repeat_count", CanonicalValue(1.0)}},
                CanonicalValue(Object{{"user", CanonicalValue("x")}})),
        command("refused", error,
                Object{{"repeat_count", CanonicalValue(1.0)},
                       {"details", CanonicalValue(Object{
                                       {"reason", CanonicalValue("x")}})}},
                std::nullopt),
        command("refused", error, Object{{"code", CanonicalValue("x")}},
                std::nullopt),
        command("refused", error, Object{{"repeat_count", CanonicalValue(0.0)}},
                std::nullopt),
        record("command_finished", "Execute", "accepted", CanonicalValue(nullptr),
               "command", Object{{"repeat_count", CanonicalValue(1.0)}}),
        output("accepted", CanonicalValue(nullptr)),
        record("program_run_event", "program_run_started", "started",
               CanonicalValue(nullptr), "run_event", std::move(no_run_id)),
        run("program_run_finished", "failed", CanonicalValue(nullptr), 1.0),
        run("program_run_finished", "halted", error, 1.0),
        run("program_run_finished", "Halted", CanonicalValue(nullptr), 1.0)}) {
    try {
      static_cast<void>(core.RecordActivity(std::move(invalid)));
      FAIL() << "an invalid activity record was accepted";
    } catch (const OperatorAlarmError &failure) {
      EXPECT_EQ(failure.code(), "activity_record_invalid");
    }
  }

  HistorianQuery query;
  query.event_types = {"command_finished", "io_output_written",
                       "program_run_started", "program_run_finished",
                       "component_action_finished"};
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  CanonicalValue page;
  do {
    page = core.HistoryPage(query);
    if (Array(page, "events").size() == 8U) break;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  ASSERT_EQ(Array(page, "events").size(), 8U);
  std::map<std::string, std::string> severities;
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    const auto &payload = Member(event, "payload");
    if (Text(event, "component") == "manyforge.program_runner") {
      // Stamped at production on the Runner's clocks.
      EXPECT_EQ(Text(event, "occurred_at_ns"), "5000000000");
      EXPECT_EQ(Text(event, "occurred_at_utc_ns"), "1795514401365000000");
      EXPECT_EQ(Text(payload, "clock_owner"), "program_runner:api.epoch.1");
    } else {
      EXPECT_EQ(Text(payload, "clock_owner"), "headless:api.epoch.1");
    }
    if (Text(event, "event_type") == "io_output_written") {
      EXPECT_EQ(Text(Member(payload, "caller"), "transport"), "http");
    }
    severities[Text(event, "component") + "/" + Text(event, "event_type") +
               "/" + Text(payload, "outcome")] = Text(event, "severity");
  }
  // None of the three kinds is ERROR: no failure capture starts.
  EXPECT_EQ(severities,
            (std::map<std::string, std::string>{
                {"lite6_arm/component_action_finished/succeeded", "INFO"},
                {"manyforge.headless/command_finished/accepted", "INFO"},
                {"manyforge.headless/command_finished/refused", "WARN"},
                {"manyforge.io/io_output_written/failed", "WARN"},
                {"manyforge.io/io_output_written/succeeded", "INFO"},
                {"manyforge.program_runner/program_run_finished/failed", "WARN"},
                {"manyforge.program_runner/program_run_finished/halted", "WARN"},
                {"manyforge.program_runner/program_run_started/started", "INFO"}}));
}

TEST(HeadlessApiCore, LostRecordsAreRecordedAsWarn) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  using Object = CanonicalValue::Object;
  const auto error = CanonicalValue(Object{
      {"code", CanonicalValue("activity_write_failed")}});
  const auto record = [](const std::string &kind, const std::string &subject,
                         const std::string &outcome, CanonicalValue failure,
                         const std::string &facts_name, Object facts) {
    return CanonicalValue(Object{
        {"schema_version", CanonicalValue("manyforge.activity_event.v5")},
        {"kind", CanonicalValue(kind)},
        {"subject", CanonicalValue(subject)},
        {"action", CanonicalValue(nullptr)},
        {"outcome", CanonicalValue(outcome)},
        {"error", std::move(failure)},
        {"components", CanonicalValue(CanonicalValue::Array{})},
        {facts_name, CanonicalValue(std::move(facts))}});
  };
  const auto lost = [&](const std::string &subject, Object facts,
                        const std::string &outcome = "lost",
                        CanonicalValue failure = CanonicalValue(nullptr)) {
    return record("records_lost", subject, outcome, std::move(failure),
                  "records_lost", std::move(facts));
  };
  const Object count{{"lost_count", CanonicalValue(3.0)},
                     {"cause", CanonicalValue("queue_full")},
                     {"first_lost_utc_ns", CanonicalValue("1795514401000000000")},
                     {"last_lost_utc_ns", CanonicalValue("1795514402000000000")}};
  for (auto valid : {lost("program_runner.node_attempts", count),
                     lost("headless.activity", Object{{"lost_count", CanonicalValue(1.0)}})}) {
    EXPECT_TRUE(std::get<bool>(
        Member(core.RecordActivity(std::move(valid)), "recorded").storage()));
  }
  Object nine = count;
  for (const auto *name : {"a", "b", "c", "d", "e"}) nine.emplace_back(name, CanonicalValue(1.0));
  for (auto invalid :
       {lost("Program_Runner", count), lost(std::string(65U, 'a'), count),
        lost("headless", Object{{"cause", CanonicalValue("queue_full")}}),
        lost("headless", Object{{"lost_count", CanonicalValue(0.0)}}),
        lost("headless", std::move(nine)), lost("headless", count, "failed", error),
        lost("headless", count, "lost", error),
        lost("headless", Object{{"lost_count", CanonicalValue(1.0)},
                                {"details", CanonicalValue(Object{})}})}) {
    try {
      static_cast<void>(core.RecordActivity(std::move(invalid)));
      FAIL() << "an invalid activity record was accepted";
    } catch (const OperatorAlarmError &failure) {
      EXPECT_EQ(failure.code(), "activity_record_invalid");
    }
  }
  HistorianQuery query;
  query.event_types = {"historian_records_lost"};
  query.components = {"manyforge.program_runner", "manyforge.headless"};
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  CanonicalValue page;
  do {
    page = core.HistoryPage(query);
    if (Array(page, "events").size() == 2U) break;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  ASSERT_EQ(Array(page, "events").size(), 2U);
  std::map<std::string, std::string> severities;
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    EXPECT_EQ(Text(Member(event, "payload"), "clock_owner"), "headless:api.epoch.1");
    severities[Text(event, "component") + "/" + Text(event, "event_type") + "/" +
               Text(Member(event, "payload"), "outcome")] = Text(event, "severity");
  }
  // Never ERROR: no failure capture starts.
  EXPECT_EQ(severities,
            (std::map<std::string, std::string>{
                {"manyforge.headless/historian_records_lost/lost", "WARN"},
                {"manyforge.program_runner/historian_records_lost/lost", "WARN"}}));
}

TEST(HeadlessApiCore, EachStartRecordsOneClockAnchor) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  HistorianQuery query;
  query.event_types = {"clock_anchor"};
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  CanonicalValue page;
  do {
    page = core.HistoryPage(query);
    if (!Array(page, "events").empty()) break;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  ASSERT_EQ(Array(page, "events").size(), 1U);
  const auto &event = Member(Array(page, "events").front(), "event");
  const auto &payload = Member(event, "payload");
  EXPECT_EQ(Text(event, "component"), "manyforge.headless");
  EXPECT_EQ(Text(event, "severity"), "INFO");
  EXPECT_EQ(Text(payload, "clock_owner"), "headless:api.epoch.1");
  EXPECT_EQ(Text(payload, "code"), "history_clock_anchor");
  // Headless's own event clock (the test clock) stamps the anchor.
  const auto owner_ns = content_identity::parse_nonnegative_int64(
      Member(payload, "owner_monotonic_ns"));
  EXPECT_GT(owner_ns, 1000);
  EXPECT_EQ(Text(event, "occurred_at_ns"), std::to_string(owner_ns));
  EXPECT_GT(content_identity::parse_nonnegative_int64(
                Member(payload, "raw_monotonic_ns")),
            0);
  // Headless's UTC clock (the test clock: 2026-08-05T00:00:00Z) too.
  EXPECT_EQ(content_identity::parse_nonnegative_int64(Member(payload, "utc_ns")),
            1785888000000000000LL);
  EXPECT_EQ(Text(event, "occurred_at_utc_ns"), "1785888000000000000");
}

TEST(HeadlessApiCore,
     DurableOperationFactsDriveHistoryAndAlarmWithoutOwningExecutionState) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto failure = OperationJournalPayload("state_observed", "failed",
      TypedErrorValue("execution_aborted", "controller_result_failed"),
      std::nullopt, ResourceIds(*configurations.single).front());
  const auto failure_json = content_identity::canonical_json(failure);
  const auto failure_digest = content_identity::sha256_digest(failure_json);
  const auto ingested = core.IngestOperationEvent(
      1U, "state_observed", std::nullopt, 1U, 1U,
      100U, 1786096800000000001LL, failure, failure_digest);
  EXPECT_EQ(Text(ingested, "status"), "ingested");
  EXPECT_FALSE(std::holds_alternative<std::nullptr_t>(
      Member(ingested, "event_id").storage()));
  static_cast<void>(core.CompleteOperationEventSnapshot(1U));
  // OD-205 (b): a journal row is History only; the alarm follows the
  // Kernel's operations table.
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  const auto table_entry = OperationTableEntry(Member(failure, "operation_state"));
  static_cast<void>(ObserveOperationTable(core, {table_entry}));

  auto alarms = core.AlarmSnapshot();
  const auto &fault = OnlyAlarm(alarms);
  EXPECT_EQ(Text(fault, "definition_id"), "manyforge.motion.execution_fault");
  EXPECT_EQ(Text(Member(Member(fault, "details"), "terminal_error"), "code"),
            "execution_aborted");
  EXPECT_EQ(Text(Member(Member(fault, "details"), "terminal_error"), "reason"),
            "controller_result_failed");
  EXPECT_TRUE(Member(Member(fault, "correlations"), "request_key").is_null());
  EXPECT_EQ(Text(fault, "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Text(Member(fault, "subject"), "subject_id"), "1");

  const auto replayed = core.IngestOperationEvent(
      1U, "state_observed", std::nullopt, 1U, 1U,
      100U, 1786096800000000001LL, failure, failure_digest);
  EXPECT_EQ(Text(replayed, "status"), "already_ingested");
  HeadlessApiCoreTestAccess::WaitForHistorianIdle(core);
  EXPECT_EQ(core.CommittedOperationSequence(), 1U);

  const auto unavailable = core.MarkOperationEventSourceUnknown();
  EXPECT_EQ(Text(unavailable, "status"), "marked_unknown");
  const auto unknown_snapshot = core.AlarmSnapshot();
  const auto &unknown_domains = Array(unknown_snapshot, "domains");
  const auto unknown_motion = std::find_if(
      unknown_domains.begin(), unknown_domains.end(),
      [](const auto &domain) { return Text(domain, "domain") == "motion"; });
  ASSERT_NE(unknown_motion, unknown_domains.end());
  EXPECT_FALSE(std::get<bool>(Member(*unknown_motion, "reconciled").storage()));
  EXPECT_EQ(Unsigned(*unknown_motion, "unknown_source_count"), 1U);
  // The next table reconciles the source; the unchanged entry is not
  // submitted again.
  static_cast<void>(ObserveOperationTable(core, {table_entry}));
  const auto recovered_snapshot = core.AlarmSnapshot();
  EXPECT_EQ(Unsigned(OnlyAlarm(recovered_snapshot), "activation_count"), 1U);
  const auto &recovered_domains = Array(recovered_snapshot, "domains");
  const auto recovered_motion = std::find_if(
      recovered_domains.begin(), recovered_domains.end(),
      [](const auto &domain) { return Text(domain, "domain") == "motion"; });
  ASSERT_NE(recovered_motion, recovered_domains.end());
  EXPECT_TRUE(
      std::get<bool>(Member(*recovered_motion, "reconciled").storage()));
  EXPECT_EQ(Unsigned(*recovered_motion, "unknown_source_count"), 0U);

  // Two rows, plus the start's clock anchor.
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (HistoryCount(core) < 3U &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  EXPECT_EQ(HistoryCount(core), 3U);
  // One execution host serves the whole start, so no later host epoch
  // retires these faults; the start's end does.
}

TEST(HeadlessApiCore,
     PreparedOperationEvidenceIsAcceptedAsAHistoryFactWithoutRaisingAnAlarm) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto prepared = OperationJournalPayload("operation_prepared", "prepared", CanonicalValue(nullptr));
  const auto prepared_json = content_identity::canonical_json(prepared);
  const auto ingested = core.IngestOperationEvent(
      1U, "operation_prepared", std::nullopt, 1U,
      1U, 100U, 1786096800000000001LL, prepared,
      content_identity::sha256_digest(prepared_json));
  EXPECT_EQ(Text(ingested, "status"), "ingested");
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());

  HistorianQuery query;
  query.components.insert("manyforge.runtime");
  query.event_types.insert("operation_prepared");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (Array(core.HistoryPage(query), "events").empty() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 1U);
  EXPECT_EQ(
      Member(Member(Array(page, "events").front(), "event"), "event_type"),
      CanonicalValue("operation_prepared"));
}

TEST(HeadlessApiCore, TypedScaleObservationsDoNotRepeatTheExecutionTransition) {
  namespace native = manyforge::core;
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  native::SqliteOperationJournal journal(
      directory.path() / "native-scale-observations.sqlite3",
      native::CellId(std::string(kCellId)), 8U,
      [](std::int64_t) { return std::int64_t{1786096800000000001LL}; });
  ASSERT_TRUE(journal.BeginStart(native::ApplicationStartId{0x3f9a0000000000a1ULL}, 0, 8U).ok());

  const native::OperationNumber operation(1U);
  const native::OperationRevision revision(1U);
  const native::RuntimeScaleGeneration generation(1U);
  const native::OperationParticipantStateDTO participant{
      native::OperationParticipantId{operation, 1U},
      native::ControllerGoalId{operation, 1U, 1U},
      native::ControllableComponentId("lite6_robot"), native::CommandTargetId("arm"),
      native::CapabilityId("execution.trajectory.execute"),
      native::ParticipantBindingIdentityDTO{
          native::ControlDomainId("arm.control"), native::ControlDomainRevision("domain-revision"),
          native::ControllerParticipantBindingIdentityDTO{
              native::ControlBindingId("arm.binding"), native::ControlBindingRevision("binding-revision"),
              std::nullopt}},
      native::OperationParticipantPayloadKind::kMotion, native::OperationStateKind::kExecuting,
      0.5, {native::ResourceId("arm.joint")}, std::nullopt};
  native::OperationStateDTO executing{
      operation, revision, native::ProgramBindingId("binding.1"), std::nullopt,
      native::OperationStateKind::kExecuting, {participant}, 100, std::nullopt, generation, 1U};
  const native::RuntimeScaleStatusDTO scale{
      operation, revision, generation, 0.5, 0.5, {},
      native::RuntimeScaleApplicationState::kApplied, 100};
  // The same transition reason can describe a true state transition or a
  // speed-only observation. Only the producer's flag changes its History type.
  const std::array reasons{
      "runtime_scale_status_observed", "runtime_scale_status_observed",
      "runtime_scale_status_identity_mismatch", "runtime_scale_status_generation_mismatch",
      "runtime_scale_status_invalid", "runtime_scale_reconcile_unavailable",
      "runtime_scale_effect_rejected", "runtime_scale_acceptance_mismatch"};
  std::vector<native::JournalRecord> records;
  for (std::size_t index = 0; index < reasons.size(); ++index) {
    records.push_back({native::JournalOperationState{executing, scale, reasons[index], {}, index != 0U},
                       "test"});
    records.back().sequence = index + 1U;
    ++executing.journal_capture_order;
    ++executing.updated_at_ns;
  }
  const auto written = journal.WriteBatch(records, 0U);
  ASSERT_TRUE(written.failures.empty());
  const auto native_page = journal.ReadOperationalEvents(0U);
  ASSERT_TRUE(native_page.ok());
  const auto &events = native_page.value().events;
  ASSERT_EQ(events.size(), records.size());
  for (const auto &event : events) {
    ASSERT_TRUE(event.operation_id && event.operation_revision);
    ASSERT_FALSE(event.request_key);
    const auto reply = core.IngestOperationEvent(
        event.sequence, event.record_kind, std::nullopt, event.operation_id->value(),
        event.operation_revision->value(), event.occurred_at_ns, event.occurred_at_utc_ns,
        content_identity::parse_canonical_json(event.payload_json), event.payload_digest);
    ASSERT_EQ(Text(reply, "status"), "ingested");
  }
  HistorianQuery query;
  query.components.insert("manyforge.runtime");
  query.event_types.insert("operation_executing");
  query.event_types.insert("runtime_scale_status_observed");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (Array(core.HistoryPage(query), "events").size() < events.size() &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  const auto page = core.HistoryPage(query);
  const auto &rows = Array(page, "events");
  ASSERT_EQ(rows.size(), events.size());
  EXPECT_EQ(std::count_if(rows.begin(), rows.end(), [](const auto &row) {
              return Text(Member(row, "event"), "event_type") == "runtime_scale_status_observed";
            }),
            7);
  EXPECT_EQ(std::count_if(rows.begin(), rows.end(), [](const auto &row) {
              return Text(Member(row, "event"), "event_type") == "operation_executing";
            }),
            1);
}

TEST(HeadlessApiCore, OrderedJournalCapturesPreserveExactInt64HistoryIngress) {
  for (const auto order : {std::uint64_t{1}, (std::uint64_t{1} << 53U) + 1U,
                           static_cast<std::uint64_t>(INT64_MAX)}) {
    SCOPED_TRACE(order);
    TemporaryDirectory directory;
    HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
    auto fields = OperationJournalPayload("operation_prepared",
                                          "prepared", CanonicalValue(nullptr))
                      .as_object();
    for (auto &[name, value] : fields) {
      if (name == "api_version")
        value = CanonicalValue("manyforge.operation_journal_record.v11");
      if (name == "operation_state") {
        auto state = value.as_object();
        state.emplace_back("journal_capture_order",
                           CanonicalValue(std::to_string(order)));
        value = CanonicalValue(std::move(state));
      }
    }
    const CanonicalValue payload(std::move(fields));
    const auto ingested = core.IngestOperationEvent(
        1U, "operation_prepared", std::nullopt, 1U, 1U,
        100U, 1788775200000000001LL, payload,
        content_identity::sha256_digest(
            content_identity::canonical_json(payload)));
    EXPECT_EQ(Text(ingested, "status"), "ingested");
    EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  }
}

TEST(HeadlessApiCore,
     CapturedProgramOriginIsTracedWithAnExplicitJournalVersion) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  auto fields = OperationJournalPayload("operation_prepared", "prepared",
                                        CanonicalValue(nullptr))
                    .as_object();
  for (auto &[name, value] : fields) {
    if (name == "api_version")
      value = CanonicalValue("manyforge.operation_journal_record.v11");
    if (name != "operation_state")
      continue;
    auto state = value.as_object();
    state.emplace_back("journal_capture_order", CanonicalValue("1"));
    for (auto &[field, content] : state) {
      if (field != "participants")
        continue;
      auto participants = content.as_array();
      auto participant = participants.front().as_object();
      participant.emplace_back(
          "execution_scope",
          CanonicalValue(CanonicalValue::Object{
              {"node_instance_id", CanonicalValue("pick")},
              {"node_attempt_id", CanonicalValue(1.0)}}));
      participants.front() = CanonicalValue(std::move(participant));
      content = CanonicalValue(std::move(participants));
    }
    value = CanonicalValue(std::move(state));
  }
  const auto ingest = [&](const CanonicalValue &payload) {
    return core.IngestOperationEvent(
        1U, "operation_prepared", std::nullopt, 1U, 1U,
        100U, 1788775200000000001LL, payload,
        content_identity::sha256_digest(
            content_identity::canonical_json(payload)));
  };
  const CanonicalValue payload(fields);
  EXPECT_EQ(Text(ingest(payload), "status"), "ingested");
  for (auto &[name, value] : fields) {
    if (name == "api_version")
      value = CanonicalValue("manyforge.operation_journal_record.v2");
  }
  EXPECT_THROW(ingest(CanonicalValue(fields)), std::exception);
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
}

TEST(HeadlessApiCore,
     DroppedHistoryRecordIsCountedAlarmedAndNeverGatesMotion) {
  TemporaryDirectory directory;
  auto monotonic = std::make_shared<std::int64_t>(1000);
  HeadlessApiCore core(
      Config(directory, "api.epoch.1"),
      HeadlessApiCoreClocks{
          []() {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
          },
          [monotonic]() { return ++*monotonic; },
      });
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  const auto normal = OperationJournalPayload("operation_prepared", "prepared", CanonicalValue(nullptr));
  auto fields = std::get<CanonicalValue::Object>(normal.storage());
  for (auto &[key, value] : fields) {
    if (key == "intent") {
      value = CanonicalValue(CanonicalValue::Object{
          {"diagnostic", CanonicalValue(std::string(300 * 1024, 'x'))}});
    }
  }
  const CanonicalValue oversized(std::move(fields));
  const auto ingest = [&](const CanonicalValue &payload,
                          const std::uint64_t sequence) {
    return core.IngestOperationEvent(
        sequence, "operation_prepared", std::nullopt, 1U,
        1U, 100, 1786096800000000000LL, payload,
        content_identity::sha256_digest(
            content_identity::canonical_json(payload)));
  };
  // Motion admission as the Kernel reads it, after a completed refresh.
  const auto admitted = [&core]() {
    static_cast<void>(core.AlarmSnapshot());
    return std::get<bool>(
        Member(core.OperatorAlarmMotionAttention(), "reconciled").storage());
  };
  const auto history_alarm = [&core]() -> std::optional<CanonicalValue> {
    const auto alarms_now = core.AlarmSnapshot();
    for (const auto &alarm : Array(alarms_now, "alarms")) {
      if (Text(alarm, "definition_id") ==
              "manyforge.runtime.history_missing_records" &&
          Text(alarm, "lifecycle_state").starts_with("active")) {
        return alarm;
      }
    }
    return std::nullopt;
  };

  // Settle the first refresh's own records so that only the loss below is
  // in flight.
  static_cast<void>(core.AlarmSnapshot());
  const auto settle_deadline = std::chrono::steady_clock::now() + 2s;
  while (true) {
    const auto health = core.HistorianHealth();
    if ((Unsigned(health, "queue_depth") == 0U &&
         !std::get<bool>(Member(health, "write_in_flight").storage())) ||
        std::chrono::steady_clock::now() >= settle_deadline) {
      break;
    }
    std::this_thread::yield();
  }

  // A committed fact that cannot be made into a History entry is dropped.
  EXPECT_EQ(Text(ingest(oversized, 1), "status"), "ingested");
  const auto failed = core.HistorianHealth();
  static_cast<void>(core.CompleteOperationEventSnapshot(1U));
  // The operations table reconciles the operation alarm source (OD-205 (b)).
  static_cast<void>(ObserveOperationTable(core, {}));
  EXPECT_FALSE(std::get<bool>(Member(failed, "available").storage()));
  EXPECT_EQ(Text(Member(failed, "error"), "code"), "historian_projection_failure");
  EXPECT_EQ(Unsigned(failed, "delivery_failure_count"), 1U);

  // History raises its own alarm at the loss. It needs no acknowledgement
  // and gates nothing: the alarm owner stays reconciled and motion admitted.
  const auto raised = history_alarm();
  ASSERT_TRUE(raised.has_value());
  EXPECT_EQ(Text(*raised, "lifecycle_state"), "active_acknowledged");
  EXPECT_FALSE(std::get<bool>(Member(*raised, "acknowledgement_required").storage()));
  EXPECT_FALSE(std::get<bool>(Member(*raised, "requires_motion_attention").storage()));
  EXPECT_TRUE(std::get<bool>(Member(core.AlarmSnapshot(), "reconciled").storage()));
  EXPECT_TRUE(admitted());

  // The other causes are unchanged: alarm sources older than the currency
  // bound still gate motion, and the next refresh clears that by itself.
  *monotonic += kAlarmSourceCurrencyBoundNs + 1;
  EXPECT_FALSE(std::get<bool>(
      Member(core.OperatorAlarmMotionAttention(), "reconciled").storage()));
  EXPECT_TRUE(admitted());

  // The next record History writes with its queue empty ends the loss, and
  // the alarm returns to normal without any operator action.
  EXPECT_EQ(Text(ingest(normal, 2), "status"), "ingested");
  static_cast<void>(core.CompleteOperationEventSnapshot(2U));
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (!std::get<bool>(
             Member(core.HistorianHealth(), "available").storage()) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  const auto recovered = core.HistorianHealth();
  EXPECT_TRUE(std::get<bool>(Member(recovered, "available").storage()));
  EXPECT_EQ(Unsigned(recovered, "delivery_failure_count"), 1U);
  EXPECT_FALSE(history_alarm().has_value());
  EXPECT_TRUE(admitted());
}

TEST(HeadlessApiCore, StopEventRowsBecomeHistoryWithSeverityAndDuration) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto accepted = StopEventAcceptedPayload();
  IngestJournalEvent(core, accepted, 1U);
  // One completion per result: its severity follows the result and its
  // duration is completion minus acceptance (100 -> 250).
  struct Completion final {
    std::string result;
    std::uint64_t event_id;
    std::string severity;
  };
  const std::vector<Completion> completions{{"stopped", 1U, "INFO"},
                                            {"stopped_escalated", 2U, "WARN"},
                                            {"some_failed", 3U, "ERROR"}};
  std::uint64_t sequence = 1U;
  for (const auto &completion : completions) {
    IngestJournalEvent(core,
                       StopEventCompletedPayload(completion.result,
                                                 completion.event_id),
                       ++sequence);
  }

  HistorianQuery query;
  query.components.insert("manyforge.runtime");
  query.event_types.insert("stop_event_accepted");
  query.event_types.insert("stop_event_completed");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (Array(core.HistoryPage(query), "events").size() != 4U &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 4U);
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    const auto &payload = Member(event, "payload");
    for (const auto *name : {"operation_id", "operation_revision", "request_key"})
      EXPECT_TRUE(Member(payload, name).is_null()) << name;
    const auto &row = Member(payload, "journal_payload");
    if (Text(row, "row") == "accepted") {
      EXPECT_EQ(Text(event, "event_type"), "stop_event_accepted");
      EXPECT_EQ(Text(event, "severity"), "INFO");
      EXPECT_EQ(Unsigned(payload, "stop_event_id"), 1U);
      EXPECT_EQ(payload.find_object_member("duration_ns"), nullptr);
      EXPECT_EQ(row, accepted);
      continue;
    }
    const auto result = Text(row, "result");
    SCOPED_TRACE(result);
    const auto expected = std::find_if(
        completions.begin(), completions.end(),
        [&](const auto &completion) { return completion.result == result; });
    ASSERT_NE(expected, completions.end());
    EXPECT_EQ(Text(event, "event_type"), "stop_event_completed");
    EXPECT_EQ(Text(event, "severity"), expected->severity);
    EXPECT_EQ(Unsigned(payload, "stop_event_id"), expected->event_id);
    EXPECT_EQ(Unsigned(payload, "duration_ns"), 150U);
    EXPECT_EQ(row, StopEventCompletedPayload(result, expected->event_id));
    const auto detail = core.HistoryDetail(Unsigned(stored, "sequence"));
    const auto &latency = Member(Member(detail, "sections"), "latency");
    EXPECT_TRUE(std::get<bool>(Member(latency, "available").storage()));
    EXPECT_EQ(Text(Member(latency, "value"), "unit"), "ns");
    EXPECT_EQ(Unsigned(Member(latency, "value"), "value"), 150U);
  }
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
}

// The stage that was not carried out reaches History whole; a deviation whose
// error is no typed error is refused.
TEST(HeadlessApiCore, StopEventDeviationIsKeptInHistory) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto with_error = [](CanonicalValue error) {
    auto payload = StopEventCompletedPayload();
    auto entry = payload.find_object_member("covered")->as_array().front().as_object();
    entry.emplace(
        entry.begin() + 2, "deviation",  // in member name order
        CanonicalValue(CanonicalValue::Object{
            {"executed_mode", CanonicalValue(nullptr)},
            {"failed_stages",
             CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                 {"error", std::move(error)},
                 {"stage_index", CanonicalValue(0.0)},
                 {"stage_kind", CanonicalValue("nominal")}})})},
            {"hard_stop_fallback_reason", CanonicalValue(nullptr)},
            {"hard_stop_level", CanonicalValue(nullptr)},
            {"refused_modes", CanonicalValue(CanonicalValue::Array{})}}));
    return WithField(payload, "covered",
                     CanonicalValue(CanonicalValue::Array{CanonicalValue(std::move(entry))}));
  };
  EXPECT_THROW(IngestJournalEvent(core, with_error(CanonicalValue("refused")), 1U),
               OperatorAlarmError);
  const auto payload = with_error(core::ErrorCanonicalValue(
      core::MakeError("motion_interrupt_backend_stop_failed",
                      core::ErrorReason::controlled_stop_planner_failed)));
  IngestJournalEvent(core, payload, 1U);
  HistorianQuery query;
  query.event_types.insert("stop_event_completed");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (Array(core.HistoryPage(query), "events").empty() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 1U);
  EXPECT_EQ(Member(Member(Member(Array(page, "events").front(), "event"), "payload"),
                   "journal_payload"),
            payload);
}

TEST(HeadlessApiCore, StopEventRowWithRequestKeyOrOperationIsRefused) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  std::uint64_t sequence = 0U;
  for (const auto &entry :
       {std::pair{std::string("stop_event_accepted"), StopEventAcceptedPayload()},
        std::pair{std::string("stop_event_completed"),
                  StopEventCompletedPayload()}}) {
    const auto &kind = entry.first;
    const auto &payload = entry.second;
    SCOPED_TRACE(kind);
    ++sequence;
    const auto digest = content_identity::sha256_digest(
        content_identity::canonical_json(payload));
    const auto ingest = [&](std::optional<std::string> request,
                            const std::optional<std::uint64_t> operation,
                            const std::optional<std::uint64_t> revision) {
      return core.IngestOperationEvent(
          sequence, kind, std::move(request), operation, revision,
          100 + sequence, 1786096800000000001LL, payload, digest);
    };
    EXPECT_THROW(static_cast<void>(
                     ingest(kStopRequestKey, std::nullopt, std::nullopt)),
                 OperatorAlarmError);
    EXPECT_THROW(static_cast<void>(ingest(std::nullopt, 1U, 1U)),
                 OperatorAlarmError);
    EXPECT_THROW(static_cast<void>(ingest(std::nullopt, 1U, std::nullopt)),
                 OperatorAlarmError);
    EXPECT_EQ(Text(ingest(std::nullopt, std::nullopt, std::nullopt), "status"),
              "ingested");
  }
  // A Stop row is no operation record of another kind.
  const auto payload = StopEventAcceptedPayload();
  EXPECT_THROW(static_cast<void>(core.IngestOperationEvent(
                   3U, "state_observed", std::nullopt, std::nullopt,
                   std::nullopt, 103U, 1786096800000000002LL,
                   payload,
                   content_identity::sha256_digest(
                       content_identity::canonical_json(payload)))),
               OperatorAlarmError);
}

TEST(HeadlessApiCore, CompletionBeforeAcceptanceIsInvalid) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  EXPECT_THROW(IngestJournalEvent(
                   core, StopEventCompletedPayload("stopped", 1U, 250, 100),
                   1U),
               OperatorAlarmError);
  IngestJournalEvent(core, StopEventCompletedPayload("stopped", 1U, 250, 250),
                     1U);
}

TEST(HeadlessApiCore, OperationStopEventIdMustBeIntegerOrNull) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto payload = OperationJournalPayload("operation_prepared", "prepared",
                                               CanonicalValue(nullptr));
  const auto &state = Member(payload, "operation_state");
  auto missing = state.as_object();
  std::erase_if(missing, [](const auto &field) {
    return field.first == "stop_event_id";
  });
  EXPECT_THROW(IngestJournalEvent(core,
                                  JournalField(payload, "operation_state",
                                               CanonicalValue(std::move(missing))),
                                  1U),
               OperatorAlarmError);
  for (const auto &invalid : {CanonicalValue("3"), CanonicalValue(0.0)}) {
    EXPECT_THROW(
        IngestJournalEvent(core,
                           JournalField(payload, "operation_state",
                                        JournalField(state, "stop_event_id", invalid)),
                           1U),
        OperatorAlarmError);
  }
  IngestJournalEvent(core, payload, 1U);
  IngestJournalEvent(core,
                     JournalField(payload, "operation_state",
                                  JournalField(state, "stop_event_id",
                                               CanonicalValue(3.0))),
                     2U);
}

TEST(HeadlessApiCore, OperationStopStateRowsBecomeHistory) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const std::vector<std::pair<CanonicalValue, std::string>> rows{
      {StopStateRow("stop_accepted", "stopping", "resource.arm.a"),
       "operation_stopping"},
      {StopStateRow("stop_participant_completed", "stopping", "resource.arm.a"),
       "operation_stopping"},
      {StopStateRow("stop_terminal_committed", "stopped", "resource.arm.a"),
       "operation_stopped"}};
  for (std::size_t index = 0U; index < rows.size(); ++index)
    IngestJournalEvent(core, rows[index].first, index + 1U);

  HistorianQuery query;
  query.components.insert("manyforge.runtime");
  query.event_types.insert("operation_stopping");
  query.event_types.insert("operation_stopped");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (Array(core.HistoryPage(query), "events").size() != rows.size() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), rows.size());
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    const auto &payload = Member(event, "payload");
    const auto sequence = Unsigned(payload, "native_sequence");
    ASSERT_TRUE(sequence >= 1U && sequence <= rows.size());
    const auto &[row, event_type] = rows[sequence - 1U];
    EXPECT_EQ(Text(event, "event_type"), event_type);
    EXPECT_EQ(Text(event, "severity"), "INFO");
    EXPECT_EQ(Member(payload, "journal_payload"), row);
    const auto &participant = Array(
        Member(Member(payload, "journal_payload"), "operation_state"),
        "participants").front();
    EXPECT_TRUE(Member(participant, "stop").is_object());
  }
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
}

// Produce the same committed payloads read by the operational events route.
// These typed journal facts do not assert a Kernel trip/Stop execution.
std::vector<manyforge::core::OperationJournalEventDTO> NativeRuleStateEvents(
    const TemporaryDirectory &directory) {
  namespace native = manyforge::core;
  native::SqliteOperationJournal journal(
      directory.path() / "native-rule-state.sqlite3",
      native::CellId(std::string(kCellId)), 8U,
      [](std::int64_t) { return std::int64_t{1792317600000000001}; });
  const auto opened =
      journal.BeginStart(native::ApplicationStartId{0x3f9a0000000000a1ULL}, 0, 8U);
  if (!opened.ok())
    throw std::runtime_error(native::ErrorJson(opened.error()));
  native::IoRuleStateChangeDTO change{
      {UINT64_MAX, native::ActiveBundlePublicationGeneration(3U),
       native::RetainedBundleId("retained.global"),
       native::GraphRevision("graph.global")},
      {native::InterruptPolicyId("door.guard"),
       native::IoGlobalRuleState::kTripped,
       native::IoRuleAcquisitionKeyDTO{
           native::InterruptSourceId("door.source"),
           native::IoSourceIncarnation("door.epoch"), UINT64_MAX,
           {UINT64_MAX, native::InterruptSourceId("door.source"),
            UINT64_MAX}}},
      100};
  for (const auto state : {native::IoGlobalRuleState::kTripped,
                           native::IoGlobalRuleState::kClear}) {
    change.rule.state = state;
    if (state == native::IoGlobalRuleState::kClear)
      change.rule.triggering_acquisition.reset();
    ++change.occurred_at_ns;
    std::array records{native::JournalRecord{change, "test"}};
    records[0].sequence = state == native::IoGlobalRuleState::kTripped ? 1U : 2U;
    const auto recorded = journal.WriteBatch(records, 0U);
    if (!recorded.failures.empty())
      throw std::runtime_error(
          native::ErrorJson(recorded.failures.front().error));
  }
  const auto page = journal.ReadOperationalEvents(0U);
  if (!page.ok() || page.value().events.size() != 2U)
    throw std::runtime_error("actual Core rule-state history is unavailable");
  return page.value().events;
}

TEST(HeadlessApiCore, NotifyUnknownWithTypedReasonPassesEventValidation) {
  TemporaryDirectory directory;
  namespace native = manyforge::core;
  native::SqliteOperationJournal journal(directory.path() / "notify.sqlite3",
                                         native::CellId(std::string(kCellId)), 8U);
  ASSERT_TRUE(
      journal.BeginStart(native::ApplicationStartId{0x3f9a0000000000a1ULL}, 0, 8U).ok());
  native::IoRuleStateChangeDTO change{
      {4U, native::ActiveBundlePublicationGeneration(3U),
       native::RetainedBundleId("retained.global"), native::GraphRevision("graph.global")},
      {native::InterruptPolicyId("door.guard"), native::IoGlobalRuleState::kUnknown,
       std::nullopt, native::MakeError("io_rule_source_unavailable")},
      100};
  std::array records{native::JournalRecord{change, "test"}};
  records[0].sequence = 1U;
  ASSERT_TRUE(journal.WriteBatch(records, 0U).failures.empty());
  const auto page = journal.ReadOperationalEvents(0U);
  ASSERT_TRUE(page.ok());
  ASSERT_EQ(page.value().events.size(), 1U);
  const auto &event = page.value().events.front();
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  EXPECT_EQ(Text(core.IngestOperationEvent(
      event.sequence, event.record_kind, std::nullopt, std::nullopt, std::nullopt,
      event.occurred_at_ns, event.occurred_at_utc_ns, content_identity::parse_canonical_json(event.payload_json), event.payload_digest), "status"), "ingested");
}

// OD-547 (4): the Kernel's writer sets the row's identity (its epoch, the
// row's sequence) as the reference of an error the row holds; the History
// record of that row names it at its top level, so the reference resolves
// to the record that holds the error whole. An error carrying another
// record's reference (a peer's) does not key this record.
TEST(HeadlessApiCore, ARowsErrorReferenceKeysItsHistoryRecord) {
  TemporaryDirectory directory;
  namespace native = manyforge::core;
  native::SqliteOperationJournal journal(directory.path() / "reference.sqlite3",
                                         native::CellId(std::string(kCellId)), 8U);
  ASSERT_TRUE(
      journal.BeginStart(native::ApplicationStartId{0x3f9a0000000000a1ULL}, 0, 8U).ok());
  const auto rule_row = [](const std::uint64_t sequence, const std::uint64_t referenced) {
    native::ErrorReference reference;
    reference.writer_epoch = 0xF00DCAFE12345678ULL;
    reference.sequence = referenced;
    auto reason = native::MakeError("io_rule_source_unavailable");
    native::SetReference(reason, reference);
    native::IoRuleStateChangeDTO change{
        {4U, native::ActiveBundlePublicationGeneration(3U),
         native::RetainedBundleId("retained.global"), native::GraphRevision("graph.global")},
        {native::InterruptPolicyId("door.guard"), native::IoGlobalRuleState::kUnknown,
         std::nullopt, std::move(reason)},
        static_cast<native::TimePoint>(100U + sequence)};
    native::JournalRecord record{std::move(change), "test"};
    record.sequence = sequence;
    return record;
  };
  // Row 7 is the record of its error; row 8 holds a peer's error (sequence 3).
  std::array records{rule_row(7U, 7U), rule_row(8U, 3U)};
  ASSERT_TRUE(journal.WriteBatch(records, 0U).failures.empty());
  const auto page = journal.ReadOperationalEvents(0U);
  ASSERT_TRUE(page.ok());
  ASSERT_EQ(page.value().events.size(), 2U);
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  for (const auto &event : page.value().events) {
    EXPECT_EQ(Text(core.IngestOperationEvent(
                       event.sequence, event.record_kind, std::nullopt, std::nullopt,
                       std::nullopt, event.occurred_at_ns, event.occurred_at_utc_ns,
                       content_identity::parse_canonical_json(event.payload_json),
                       event.payload_digest),
                   "status"),
              "ingested");
  }
  HistorianQuery all;
  all.components.insert("manyforge.runtime");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (Array(core.HistoryPage(all), "events").size() != 2U &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  HistorianQuery query;
  query.correlations["error_reference"] = "f00dcafe12345678-7";
  const auto keyed = core.HistoryPage(query);
  ASSERT_EQ(Array(keyed, "events").size(), 1U);
  const auto &payload = Member(Member(Array(keyed, "events").front(), "event"), "payload");
  EXPECT_EQ(Text(payload, "error_reference"), "f00dcafe12345678-7");
  EXPECT_EQ(Unsigned(payload, "native_sequence"), 7U);
  query.correlations["error_reference"] = "f00dcafe12345678-3";
  EXPECT_TRUE(Array(core.HistoryPage(query), "events").empty());
}

TEST(HeadlessApiCore,
     ActualCoreRuleTransitionsReachHistoryWithNoFakeOperationAndReplaySafely) {
  TemporaryDirectory directory;
  const auto events = NativeRuleStateEvents(directory);
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto ingest = [&](const auto &event) {
    EXPECT_EQ(event.record_kind, "interrupt_rule_state_changed");
    EXPECT_FALSE(event.request_key);
    EXPECT_FALSE(event.operation_id);
    EXPECT_FALSE(event.operation_revision);
    return core.IngestOperationEvent(
        event.sequence, event.record_kind, std::nullopt, std::nullopt,
        std::nullopt, event.occurred_at_ns, event.occurred_at_utc_ns, content_identity::parse_canonical_json(event.payload_json),
        event.payload_digest);
  };
  for (const auto &event : events)
    EXPECT_EQ(Text(ingest(event), "status"), "ingested");
  EXPECT_EQ(Text(core.CompleteOperationEventSnapshot(events.back().sequence),
                 "status"),
            "complete");
  EXPECT_EQ(Text(ingest(events.front()), "status"), "already_ingested");
  EXPECT_EQ(Text(ingest(events.back()), "status"), "already_ingested");
  // The current source cursor cannot name different retained content.
  const auto &first = events.front();
  EXPECT_THROW(
      static_cast<void>(core.IngestOperationEvent(
          events.back().sequence, first.record_kind, std::nullopt,
          std::nullopt, std::nullopt, first.occurred_at_ns,
          first.occurred_at_utc_ns, content_identity::parse_canonical_json(first.payload_json),
          first.payload_digest)),
      OperatorAlarmError);

  HistorianQuery query;
  query.components.insert("manyforge.runtime");
  query.event_types.insert("interrupt_rule_state_changed");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (Array(core.HistoryPage(query), "events").size() != events.size() &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), events.size());
  std::set<std::string> states;
  for (const auto &stored : Array(page, "events")) {
    const auto &event = Member(stored, "event");
    EXPECT_EQ(Text(event, "schema_version"), "manyforge.historian_event.v3");
    EXPECT_EQ(Text(event, "event_type"), "interrupt_rule_state_changed");
    EXPECT_EQ(Text(event, "severity"), "INFO");
    // The journal row's UTC nanoseconds, carried straight to the record.
    EXPECT_EQ(Text(event, "occurred_at_utc_ns"), "1792317600000000001");
    const auto &payload = Member(event, "payload");
    EXPECT_EQ(Text(payload, "schema_version"),
              "manyforge.operation_history_event.v3");
    EXPECT_EQ(Text(payload, "application_start_id"), "api.epoch.1");
    for (const auto *name : {"operation_id", "operation_revision", "request_key"})
      EXPECT_TRUE(Member(payload, name).is_null());
    const auto sequence = Unsigned(payload, "native_sequence");
    const auto actual = std::find_if(events.begin(), events.end(),
                                    [&](const auto &row) {
                                      return row.sequence == sequence;
                                    });
    ASSERT_NE(actual, events.end());
    EXPECT_EQ(Text(payload, "payload_digest"), actual->payload_digest);
    EXPECT_EQ(Member(payload, "journal_payload"),
              content_identity::parse_canonical_json(actual->payload_json));
    const auto &journal = Member(payload, "journal_payload");
    states.insert(Text(journal, "state"));
    EXPECT_EQ(Text(journal, "catalog_generation"),
              "18446744073709551615");
    const auto &acquired = Member(journal, "triggering_acquisition");
    if (!acquired.is_null()) {
      EXPECT_EQ(Text(acquired, "source_sequence"),
                "18446744073709551615");
      EXPECT_EQ(Text(Member(acquired, "source_cursor"), "record_sequence"),
                "18446744073709551615");
    }
  }
  EXPECT_EQ(states, (std::set<std::string>{"clear", "tripped"}));
}

TEST(HeadlessApiCore,
     RuleStateHistoryRejectsForeignContextDigestAndOperationIdentityBeforeCursor) {
  TemporaryDirectory directory;
  const auto events = NativeRuleStateEvents(directory);
  const auto &event = events.front();
  const auto payload = content_identity::parse_canonical_json(event.payload_json);
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto ingest = [&](const CanonicalValue &value, std::string digest) {
    return core.IngestOperationEvent(
        event.sequence, event.record_kind, std::nullopt, std::nullopt,
        std::nullopt, event.occurred_at_ns, event.occurred_at_utc_ns, value, std::move(digest));
  };
  const auto &acquired = Member(payload, "triggering_acquisition");
  const auto &cursor = Member(acquired, "source_cursor");
  for (const auto &invalid : {
           WithField(payload, "catalog_generation", CanonicalValue("0")),
           WithField(payload, "catalog_generation", CanonicalValue("019")),
           WithField(payload, "catalog_generation",
                     CanonicalValue("18446744073709551616")),
           WithField(payload, "active_publication_generation", CanonicalValue(0.0)),
           WithField(payload, "graph_revision", CanonicalValue("")),
           WithField(payload, "state", CanonicalValue("pending")),
           WithField(payload, "state", CanonicalValue("clear")),
           WithField(payload, "triggering_acquisition",
                     WithField(acquired, "source_cursor",
                               WithField(cursor, "catalog_generation",
                                         CanonicalValue("1"))))}) {
    EXPECT_THROW(static_cast<void>(ingest(
                     invalid, content_identity::sha256_digest(
                                  content_identity::canonical_json(invalid)))),
                 OperatorAlarmError);
  }
  auto extra = payload.as_object();
  extra.emplace_back("operation_id", CanonicalValue(9.0));
  const CanonicalValue forged(std::move(extra));
  EXPECT_THROW(static_cast<void>(ingest(
                   forged, content_identity::sha256_digest(
                               content_identity::canonical_json(forged)))),
               OperatorAlarmError);
  EXPECT_THROW(static_cast<void>(ingest(payload, Digest('0'))),
               OperatorAlarmError);
  EXPECT_THROW(static_cast<void>(core.IngestOperationEvent(
                   event.sequence, event.record_kind, std::nullopt,
                   9U, 1U, event.occurred_at_ns,
                   event.occurred_at_utc_ns, payload, event.payload_digest)),
               OperatorAlarmError);
  EXPECT_THROW(static_cast<void>(core.IngestOperationEvent(
                   event.sequence, event.record_kind,
                   "90000000000000000000000000000009",
                   std::nullopt, std::nullopt, event.occurred_at_ns,
                   event.occurred_at_utc_ns, payload, event.payload_digest)),
               OperatorAlarmError);
  EXPECT_EQ(Text(core.CompleteOperationEventSnapshot(0U), "status"),
            "complete");
  EXPECT_EQ(Text(ingest(payload, event.payload_digest), "status"), "ingested");
  EXPECT_EQ(Text(core.CompleteOperationEventSnapshot(event.sequence),
                 "status"),
            "complete");
}

TEST(HeadlessApiCore,
     KernelRuntimeCollisionStopDrivesDedicatedAlarmUntilAcceptedReset) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto acceptance = RuntimeCollisionStopEventPayload();
  IngestJournalEvent(core, acceptance, 1U);
  const auto stopping = StopStateRow("stop_accepted", "stopping", resource);
  IngestJournalEvent(core, stopping, 2U);
  static_cast<void>(core.CompleteOperationEventSnapshot(2U));
  // OD-205 (b): the rows are History only.
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  // The operations table lists the operation with the runtime monitor's Stop.
  const auto stopping_entry = OperationTableEntry(
      Member(stopping, "operation_state"), CanonicalValue(nullptr), RuntimeMonitorStop());
  static_cast<void>(ObserveOperationTable(core, {stopping_entry}));

  const auto active_snapshot = core.AlarmSnapshot();
  const auto &active = OnlyAlarm(active_snapshot);
  EXPECT_EQ(Text(active, "definition_id"),
            "manyforge.motion.runtime_collision");
  EXPECT_EQ(Text(active, "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Text(active, "priority"), "critical");
  EXPECT_FALSE(  // Acknowledgement never gates motion.
      std::get<bool>(Member(active, "requires_motion_attention").storage()));
  EXPECT_EQ(Text(Member(active, "subject"), "subject_id"), "1");
  ASSERT_EQ(Array(Member(active, "subject"), "resource_ids").size(), 1U);
  EXPECT_EQ(
      std::get<std::string>(
          Array(Member(active, "subject"), "resource_ids").front().storage()),
      resource);
  EXPECT_EQ(Text(Member(active, "details"), "reason"),
            "runtime_collision_fault");
  EXPECT_EQ(Text(Member(active, "details"), "source_label"),
            "kernel.runtime_collision");
  EXPECT_EQ(Unsigned(Member(active, "details"), "stop_event_id"), 2U);
  // From memory: no journal evidence at the raise.
  EXPECT_EQ(Member(active, "details").find_object_member("native_sequence"), nullptr);
  EXPECT_EQ(Member(active, "details").find_object_member("stop_id"), nullptr);
  EXPECT_EQ(Unsigned(Member(active, "correlations"), "operation_id"), 1U);
  EXPECT_EQ(Unsigned(Member(active, "correlations"), "program_run_id"), 1U);
  EXPECT_EQ(Text(Member(active, "correlations"), "request_key"),
            kCollisionStopRequestKey);
  // An unchanged entry is not submitted again.
  static_cast<void>(ObserveOperationTable(core, {stopping_entry}));
  EXPECT_EQ(Unsigned(OnlyAlarm(core.AlarmSnapshot()), "activation_count"), 1U);

  // The contained collision ends the operation InterventionRequired; that
  // outcome raises no second (execution-fault) alarm for the same event.
  const auto intervention = OperationJournalPayload("state_observed", "intervention_required",
      TypedErrorValue("execution_aborted", "runtime_collision_fault"),
      std::nullopt, resource);
  auto intervention_state = Member(intervention, "operation_state");
  intervention_state =
      JournalField(intervention_state, "stop_event_id", CanonicalValue(2.0));
  static_cast<void>(ObserveOperationTable(
      core, {OperationTableEntry(intervention_state, CanonicalValue(nullptr),
                                 RuntimeMonitorStop())}));
  const auto intervention_snapshot = core.AlarmSnapshot();
  EXPECT_EQ(Text(OnlyAlarm(intervention_snapshot), "definition_id"),
            "manyforge.motion.runtime_collision");

  // The accepted Reset (pending in the Kernel) returns it.
  static_cast<void>(ObserveOperationTable(
      core, {OperationTableEntry(intervention_state, CanonicalValue("reset"),
                                 RuntimeMonitorStop())}));
  const auto returned_snapshot = core.AlarmSnapshot();
  const auto &returned = OnlyAlarm(returned_snapshot);
  EXPECT_EQ(Text(returned, "definition_id"),
            "manyforge.motion.runtime_collision");
  EXPECT_EQ(Text(returned, "lifecycle_state"), "returned_unacknowledged");
  EXPECT_EQ(Text(Member(returned, "details"), "reason"),
            "operation_reset_accepted");
}

// Follow-up A: an operation closed by Recover or retry (no Reset, no row)
// leaves the table and its alarm returns.
TEST(HeadlessApiCore, OperationAlarmsReturnWhenTheOperationLeavesTheTable) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto fault = OperationJournalPayload("state_observed", "intervention_required",
      TypedErrorValue("execution_aborted"),
      std::nullopt, resource, 3U);
  const auto stopped = StopStateRow("stop_terminal_committed", "stopped", resource);
  static_cast<void>(ObserveOperationTable(
      core, {OperationTableEntry(Member(stopped, "operation_state"), CanonicalValue(nullptr),
                                 RuntimeMonitorStop()),
             OperationTableEntry(Member(fault, "operation_state"))}));
  ASSERT_EQ(Array(core.AlarmSnapshot(), "alarms").size(), 2U);
  // Not every operation listed: the present alarms stay and the operation
  // source is not fully read.
  const auto partial = ObserveOperationTable(core, {}, 2U);
  EXPECT_FALSE(std::get<bool>(Member(partial, "fully_read").storage()));
  const auto both_alarms = core.AlarmSnapshot();
  for (const auto &alarm : Array(both_alarms, "alarms"))
    EXPECT_EQ(Text(alarm, "lifecycle_state"), "active_unacknowledged");
  // Both retired: both return.
  static_cast<void>(ObserveOperationTable(core, {}));
  const auto snapshot = core.AlarmSnapshot();
  ASSERT_EQ(Array(snapshot, "alarms").size(), 2U);
  for (const auto &alarm : Array(snapshot, "alarms")) {
    EXPECT_EQ(Text(alarm, "lifecycle_state"), "returned_unacknowledged");
    EXPECT_EQ(Text(Member(alarm, "details"), "reason"), "operation_not_faulted");
  }
}

// An entry without its alarm facts (an identity beyond the table's bound)
// raises nothing and leaves the source not fully read.
TEST(HeadlessApiCore, IncompleteTableEntryRaisesNothingAndIsNotFullyRead) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const CanonicalValue entry(CanonicalValue::Object{
      {"complete", CanonicalValue(false)},
      {"operation_id", CanonicalValue(4.0)},
      {"operation_revision", CanonicalValue(1.0)},
      {"pending_control", CanonicalValue(nullptr)},
      {"runtime_monitor_stop", CanonicalValue(nullptr)},
      {"state", CanonicalValue("failed")},
      {"stop_event_id", CanonicalValue(nullptr)},
  });
  const auto observed = ObserveOperationTable(core, {entry});
  EXPECT_FALSE(std::get<bool>(Member(observed, "fully_read").storage()));
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  const auto domain_snapshot = core.AlarmSnapshot();
  const auto &domains = Array(domain_snapshot, "domains");
  const auto motion = std::find_if(domains.begin(), domains.end(), [](const auto &domain) {
    return Text(domain, "domain") == "motion";
  });
  ASSERT_NE(motion, domains.end());
  EXPECT_FALSE(std::get<bool>(Member(*motion, "reconciled").storage()));
  EXPECT_GE(Unsigned(*motion, "unknown_source_count"), 1U);
  static_cast<void>(resource);
}

// An alarm subject above the alarm's bound is refused exactly as a journal
// row's was: the observation fails and is evaluated again next time.
TEST(HeadlessApiCore, OperationTableSubjectAboveTheAlarmBoundIsRefused) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  auto entry = OperationTableEntry(Member(
      OperationJournalPayload("state_observed", "failed", CanonicalValue(nullptr)),
      "operation_state"));
  entry = JournalField(entry, "resource_total", CanonicalValue(17.0));
  EXPECT_THROW(static_cast<void>(ObserveOperationTable(core, {entry})),
               OperatorAlarmError);
  EXPECT_THROW(static_cast<void>(ObserveOperationTable(core, {entry})),
               OperatorAlarmError);
}

TEST(HeadlessApiCore,
     KernelRuntimeMonitorObservationLossDrivesItsOwnAlarmUntilAcceptedReset) {
  // Live incident 2026-10-29: the containment Stop for lost measured robot
  // state was annunciated as a runtime collision. It keeps the same Stop
  // source and outcome but raises its own alarm. OD-217: so does the Stop
  // for collision checks that did not run in time.
  struct MonitorCase {
    const char *reason;
    const char *definition_id;
    const char *title;
    const char *error_message;
  };
  for (const auto &monitor_case :
       {MonitorCase{"runtime_monitor_observation_lost",
                    "manyforge.motion.runtime_monitor_observation_lost",
                    "Robot position feedback lost",
                    "Runtime monitor stopped the operation: measured robot state was lost"},
        MonitorCase{"runtime_monitor_checks_stopped",
                    "manyforge.motion.runtime_monitor_checks_stopped",
                    "Collision checks stopped",
                    "Runtime monitor stopped the operation: its collision checks did not "
                    "run in time"}}) {
    SCOPED_TRACE(monitor_case.reason);
    TemporaryDirectory directory;
    const auto configurations = LoadRegistryConfigurations();
    const auto resource = ResourceIds(*configurations.single).front();
    HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
    ManagerStatusFeed manager_status(core);
    PublishActiveConfiguration(manager_status, *configurations.single);
    IngestJournalEvent(
        core, RuntimeCollisionStopEventPayload(monitor_case.reason),
        1U);
    const auto stopping = StopStateRow("stop_accepted", "stopping", resource);
    IngestJournalEvent(core, stopping, 2U);
    EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
    static_cast<void>(ObserveOperationTable(
        core, {OperationTableEntry(Member(stopping, "operation_state"), CanonicalValue(nullptr),
                                   RuntimeMonitorStop(monitor_case.reason))}));

    const auto active_snapshot = core.AlarmSnapshot();
    const auto &active = OnlyAlarm(active_snapshot);
    EXPECT_EQ(Text(active, "definition_id"), monitor_case.definition_id);
    EXPECT_EQ(Text(active, "title"), monitor_case.title);
    EXPECT_EQ(Text(active, "lifecycle_state"), "active_unacknowledged");
    EXPECT_EQ(Text(active, "priority"), "critical");
    EXPECT_EQ(Text(Member(active, "details"), "reason"), monitor_case.reason);
    ASSERT_EQ(Array(Member(active, "subject"), "resource_ids").size(), 1U);
    EXPECT_EQ(
        std::get<std::string>(
            Array(Member(active, "subject"), "resource_ids").front().storage()),
        resource);
    EXPECT_EQ(Unsigned(Member(active, "correlations"), "program_run_id"), 1U);
    if (std::string_view(monitor_case.reason) == "runtime_monitor_checks_stopped") {
      EXPECT_EQ(Text(active, "message"),
                "The collision checks of " + resource +
                    " did not run in time, so the robot was stopped. Check the load on the "
                    "controller computer, then Recover.");
    }

    // Its InterventionRequired outcome raises no execution-fault alarm.
    const auto intervention = OperationJournalPayload("state_observed", "intervention_required",
        TypedErrorValue(monitor_case.reason, monitor_case.reason),
        std::nullopt, resource);
    const auto intervention_state = JournalField(
        Member(intervention, "operation_state"), "stop_event_id", CanonicalValue(2.0));
    static_cast<void>(ObserveOperationTable(
        core, {OperationTableEntry(intervention_state, CanonicalValue(nullptr),
                                   RuntimeMonitorStop(monitor_case.reason))}));
    const auto intervention_snapshot = core.AlarmSnapshot();
    EXPECT_EQ(Text(OnlyAlarm(intervention_snapshot), "definition_id"),
              monitor_case.definition_id);

    // The accepted Reset returns exactly this alarm.
    static_cast<void>(ObserveOperationTable(
        core, {OperationTableEntry(intervention_state, CanonicalValue("reset"),
                                   RuntimeMonitorStop(monitor_case.reason))}));
    const auto returned_snapshot = core.AlarmSnapshot();
    const auto &returned = OnlyAlarm(returned_snapshot);
    EXPECT_EQ(Text(returned, "definition_id"), monitor_case.definition_id);
    EXPECT_EQ(Text(returned, "lifecycle_state"), "returned_unacknowledged");
    EXPECT_EQ(Text(Member(returned, "details"), "reason"),
              "operation_reset_accepted");
  }
}

TEST(HeadlessApiCore, NominalStoppedFailureIsErrorButOrdinaryStopRemainsInfo) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.history"),
                       Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  IngestJournalEvent(core, RuntimeCollisionStopEventPayload(), 1U);
  auto collision = CapturedOperation(resource, CollisionFailure());
  collision = JournalField(collision, "operation_state",
                         JournalField(Member(collision, "operation_state"),
                                    "state", CanonicalValue("stopped")));
  IngestJournalEvent(core, collision, 2U);
  IngestJournalEvent(core,
                   OperationJournalPayload("state_observed", "stopped",
                                           CanonicalValue(nullptr),
                                           std::nullopt, resource, 2U),
                   3U);
  // Rows are History only (OD-205 (b)).
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  HistorianQuery query;
  query.event_types.insert("operation_stopped");
  CanonicalValue page;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  do {
    page = core.HistoryPage(query);
    if (Array(page, "events").size() == 2U)
      break;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  ASSERT_EQ(Array(page, "events").size(), 2U);
  for (const auto &row : Array(page, "events")) {
    const auto &event = Member(row, "event");
    const auto &payload = Member(event, "payload");
    EXPECT_EQ(Text(payload, "schema_version"),
              "manyforge.operation_history_event.v3");
    if (Unsigned(payload, "operation_id") == 2U) {
      EXPECT_EQ(Text(event, "severity"), "INFO");
    } else {
      EXPECT_EQ(Text(event, "severity"), "ERROR");
      // The History payload carries no rendered message; the participant
      // carries the typed terminal error and its node scope.
      EXPECT_EQ(Member(payload, "journal_payload"), collision);
      const auto &participant =
          Array(Member(collision, "operation_state"), "participants").front();
      EXPECT_EQ(Text(Member(participant, "terminal_error"), "code"),
                "execution_aborted");
      EXPECT_EQ(Text(Member(participant, "execution_scope"), "node_instance_id"),
                "move");
      EXPECT_EQ(Unsigned(Member(participant, "execution_scope"),
                         "node_attempt_id"),
                1U);
    }
  }
}





TEST(HeadlessApiCore,
     AcceptedResetClearsMatchingOperationFaultAndConflictsFailClosed) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto error = TypedErrorValue("execution_aborted");
  const auto failure =
      OperationJournalPayload("state_observed",
                              "intervention_required", error, std::nullopt,
                              resource);
  const auto failure_json = content_identity::canonical_json(failure);
  const auto failure_digest = content_identity::sha256_digest(failure_json);
  static_cast<void>(core.IngestOperationEvent(
      4U, "state_observed", std::nullopt, 1U, 1U,
      200U, 1786096800000000004LL, failure, failure_digest));

  auto conflicting = failure;
  const auto conflicting_digest = content_identity::sha256_digest(
      content_identity::canonical_json(conflicting));
  try {
    static_cast<void>(core.IngestOperationEvent(
        4U, "state_observed", std::nullopt, 1U,
        1U, 201U, 1786096800000000005LL, std::move(conflicting), conflicting_digest));
    FAIL() << "one native sequence accepted conflicting event content";
  } catch (const OperatorAlarmError &error_value) {
    EXPECT_EQ(error_value.code(), "headless_operation_event_identity_conflict");
  }

  const auto reset =
      OperationJournalPayload("control_accepted",
                              "intervention_required", error, "reset",
                              resource);
  const auto reset_json = content_identity::canonical_json(reset);
  static_cast<void>(core.IngestOperationEvent(
      5U, "control_accepted", "50000000000000000000000000000004",
      1U, 1U, 202U, 1786096800000000006LL, reset, content_identity::sha256_digest(reset_json)));
  static_cast<void>(core.CompleteOperationEventSnapshot(5U));
  // The rows raised and cleared nothing (OD-205 (b)); the table does.
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  const auto &state = Member(failure, "operation_state");
  static_cast<void>(ObserveOperationTable(core, {OperationTableEntry(state)}));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "lifecycle_state"),
            "active_unacknowledged");
  // The Reset's acceptance (pending in the Kernel) returns it.
  static_cast<void>(ObserveOperationTable(
      core, {OperationTableEntry(state, CanonicalValue("reset"))}));
  const auto alarms = core.AlarmSnapshot();
  const auto &returned = OnlyAlarm(alarms);
  EXPECT_EQ(Text(returned, "lifecycle_state"), "returned_unacknowledged");
  EXPECT_EQ(Text(Member(returned, "details"), "reason"), "operation_reset_accepted");
  // Its cleanup fails: the settled fault (no Reset pending) is raised again.
  auto failed_again = JournalField(state, "operation_revision", CanonicalValue(2.0));
  static_cast<void>(ObserveOperationTable(core, {OperationTableEntry(failed_again)}));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "lifecycle_state"),
            "active_unacknowledged");
}

TEST(HeadlessApiCore, ActiveTcpEventsRequireNativeV3) {
  TemporaryDirectory directory;
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.active_tcp"),
                       Clocks());
  const auto ingest = [&](const std::string &api_version) {
    const CanonicalValue payload(CanonicalValue::Object{
        {"api_version", CanonicalValue(api_version)},
        {"component_id", CanonicalValue("robot")},
        {"previous", CanonicalValue(nullptr)},
        {"entry",
         CanonicalValue(CanonicalValue::Object{
             {"target", CanonicalValue(CanonicalValue::Object{
                            {"component_id", CanonicalValue("tool")},
                            {"command_target_id", CanonicalValue("gripper")}})},
             {"frame", CanonicalValue(CanonicalValue::Object{
                           {"component_id", CanonicalValue("robot")},
                           {"frame_id", CanonicalValue("tcp")}})}})},
        {"source", CanonicalValue("program")},
        {"offset_sent", CanonicalValue(false)},
        {"registration_generation", CanonicalValue(1.0)},
        {"sequence", CanonicalValue(1.0)},
    });
    const auto digest = content_identity::sha256_digest(
        content_identity::canonical_json(payload));
    return core.IngestOperationEvent(1U, "active_tcp_changed",
                                     std::nullopt, std::nullopt, std::nullopt,
                                     1, 1794045600000000001LL, payload, digest);
  };

  EXPECT_THROW(ingest("manyforge.active_tcp_change.v2"), OperatorAlarmError);
  EXPECT_NO_THROW(ingest("manyforge.active_tcp_change.v3"));
}

TEST(HeadlessApiCore,
     FaultRefusedBeforeAnyConfigurationIsAdmittedOnceThePublicationAppears) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  const auto failure = OperationJournalPayload("state_observed", "failed",
      TypedErrorValue("execution_aborted"),
      std::nullopt, resource, 7U);
  static_cast<void>(core.IngestOperationEvent(
      1U, "state_observed", std::nullopt, 7U, 1U, 100U,
      1790935200000000001LL, failure,
      content_identity::sha256_digest(content_identity::canonical_json(failure))));
  // The unchanged fault is observed repeatedly while no configuration is
  // published: it stays refused without being resubmitted or re-recorded,
  // and its one alarm-scope alarm is neither repeated nor reactivated.
  const auto fault_entry = OperationTableEntry(Member(failure, "operation_state"));
  for (int repeat = 0; repeat < 3; ++repeat) {
    static_cast<void>(ObserveOperationTable(core, {fault_entry}));
    const auto refused = core.AlarmSnapshot();
    ASSERT_EQ(Array(refused, "alarms").size(), 1U);
    const auto &scope = OnlyAlarm(refused);
    EXPECT_EQ(Text(scope, "definition_id"), kAlarmScopeDefinition);
    // A condition interlock: no acknowledgement is owed, yet it is the one
    // cell-global motion-attention member while active.
    EXPECT_EQ(Text(scope, "lifecycle_state"), "active_acknowledged");
    EXPECT_FALSE(
        std::get<bool>(Member(scope, "acknowledgement_required").storage()));
    EXPECT_EQ(Unsigned(refused, "unacknowledged_count"), 0U);
    EXPECT_EQ(Unsigned(refused, "motion_attention_count"), 1U);
    const auto &gating = Array(refused, "motion_attention_membership");
    ASSERT_EQ(gating.size(), 1U);
    EXPECT_EQ(Text(gating.front(), "condition_id"),
              Text(scope, "condition_id"));
    EXPECT_EQ(Text(Member(scope, "subject"), "subject_kind"), "cell");
    EXPECT_TRUE(Array(Member(scope, "subject"), "resource_ids").empty());
    EXPECT_EQ(Unsigned(scope, "activation_count"), 1U);
    EXPECT_EQ(Unsigned(scope, "occurrence_count"), 1U);
    EXPECT_EQ(Unsigned(Member(scope, "details"), "refused_condition_count"),
              1U);
    const auto &named = Array(Member(scope, "details"), "refused_conditions");
    ASSERT_EQ(named.size(), 1U);
    EXPECT_EQ(Text(named.front(), "definition_id"),
              "manyforge.motion.execution_fault");
    EXPECT_EQ(Text(Member(named.front(), "subject"), "subject_id"), "7");
    EXPECT_EQ(Array(Member(named.front(), "subject"), "resource_ids"),
              (CanonicalValue::Array{CanonicalValue(resource)}));
  }

  // Manager publishes the configuration; the next observation of the
  // projection reconsiders the still-current fault once and admits it, and
  // the alarm-scope condition returns to normal. The admitted fault needs
  // acknowledgement and so never gates motion.
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto admitted = core.AlarmSnapshot();
  ASSERT_EQ(Array(admitted, "alarms").size(), 1U);
  const CanonicalValue *fault = nullptr;
  for (const auto &alarm : Array(admitted, "alarms")) {
    if (Text(alarm, "definition_id") == "manyforge.motion.execution_fault") {
      fault = &alarm;
    }
  }
  ASSERT_NE(fault, nullptr);
  EXPECT_EQ(Text(*fault, "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Text(Member(*fault, "subject"), "subject_id"), "7");
  EXPECT_EQ(ScopeAlarm(admitted), nullptr);
  EXPECT_EQ(Unsigned(admitted, "motion_attention_count"), 0U);
  EXPECT_TRUE(Array(admitted, "motion_attention_membership").empty());
  static_cast<void>(ObserveOperationTable(core, {fault_entry}));
  EXPECT_EQ(Array(core.AlarmSnapshot(), "alarms").size(), 1U);

  // Its normal terminal state takes it off the table: it returns like any
  // admitted fault.
  static_cast<void>(ObserveOperationTable(core, {}));
  const auto returned = core.AlarmSnapshot();
  for (const auto &alarm : Array(returned, "alarms")) {
    EXPECT_EQ(Text(alarm, "lifecycle_state"), "returned_unacknowledged");
  }

  EXPECT_EQ(Unsigned(Member(core.AlarmMetrics(), "totals"), "scope_rejections"),
            1U);
  HistorianQuery query;
  query.components.insert("manyforge.alarm");
  query.event_types.insert("alarm_condition_rejected");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (Array(core.HistoryPage(query), "events").empty() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(Array(core.HistoryPage(query), "events").size(), 1U);
}

const CanonicalValue *AlarmFor(const CanonicalValue &snapshot,
                               const std::string_view definition) {
  const CanonicalValue *found = nullptr;
  for (const auto &alarm : Array(snapshot, "alarms")) {
    if (Text(alarm, "definition_id") == definition) {
      if (found != nullptr) {
        throw std::runtime_error("expected at most one alarm per definition");
      }
      found = &alarm;
    }
  }
  return found;
}

// The start the previous-session report describes.
const std::string kPreviousStart = "00000000000000aa";

CanonicalValue PreviousSessionReport(const std::string &message =
    "Previous session journals retained; old events are not imported into History.") {
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.workbench_previous_session.v3")},
      {"session_id", CanonicalValue(std::string(32U, 'a'))},
      {"archive_relative_path", CanonicalValue("previous-runs/" + std::string(32U, 'a'))},
      {"shutdown", CanonicalValue("clean")},
      {"effects", CanonicalValue("closed")},
      {"history_coverage", CanonicalValue("not_imported")},
      {"journal_families", CanonicalValue(CanonicalValue::Array{
          CanonicalValue("program_cycle"), CanonicalValue("manager"),
          CanonicalValue("kernel_operation")})},
      {"message", CanonicalValue(message)},
      {"unfinished_operations", CanonicalValue(CanonicalValue::Array{
          CanonicalValue(CanonicalValue::Object{
              {"operation_id", CanonicalValue(7.0)},
              {"disposition", CanonicalValue("host_replaced")}})})},
      {"unfinished_operation_count", CanonicalValue(1.0)},
      {"application_start_id", CanonicalValue(kPreviousStart)},
  });
}

TEST(HeadlessApiCore, PreviousSessionReportCommitsBeforeReceiptAndDeduplicatesAcrossOwners) {
  TemporaryDirectory directory;
  auto config = Config(directory, "api.epoch.1");
  HistorianQuery query;
  query.components.insert("manyforge.workbench");
  query.event_types.insert("previous_session_report");
  std::string identity;
  {
    HeadlessApiCore core(config, Clocks());
    const auto receipt = core.AppendWorkbenchPreviousSessionReport(PreviousSessionReport());
    EXPECT_EQ(Text(receipt, "status"), "stored");
    EXPECT_EQ(Text(receipt, "session_id"), std::string(32U, 'a'));
    const auto page = core.HistoryPage(query);
    const auto &rows = Array(page, "events");
    ASSERT_EQ(rows.size(), 1U);
    const auto &event = Member(rows.front(), "event");
    identity = Text(event, "event_id");
    EXPECT_EQ(Text(event, "severity"), "INFO");
    EXPECT_TRUE(Member(event, "occurred_at_utc_ns").is_null());
    EXPECT_EQ(Text(event, "occurred_at_ns"), "0");
    EXPECT_EQ(content_identity::canonical_json(Member(event, "payload")),
              content_identity::canonical_json(PreviousSessionReport()));
  }
  config.application_start_id = "api.epoch.2";
  {
    HeadlessApiCore replacement(config, Clocks());
    const auto receipt = replacement.AppendWorkbenchPreviousSessionReport(PreviousSessionReport());
    EXPECT_EQ(Text(receipt, "status"), "duplicate");
    const auto page = replacement.HistoryPage(query);
    ASSERT_EQ(Array(page, "events").size(), 1U);
    EXPECT_EQ(Text(Member(Array(page, "events").front(), "event"), "event_id"), identity);
  }
  try {
    HeadlessApiCore conflicting(config, Clocks());
    static_cast<void>(conflicting.AppendWorkbenchPreviousSessionReport(
        PreviousSessionReport("Conflicting report content")));
    FAIL() << "same archived session accepted conflicting report content";
  } catch (const EventHistorianError &error) {
    EXPECT_EQ(error.code(), "historian_event_identity_conflict");
  }
}

// A current (v4) report: v3, how the previous run ended, the marker format of
// an older build's session archived at an upgrade, its start and when the
// launcher wrote the report.
CanonicalValue Version4PreviousSessionReport(
    CanonicalValue application_end, CanonicalValue started_at_utc_ns = CanonicalValue(nullptr),
    CanonicalValue reported_at_utc_ns = CanonicalValue("1795514403500000000"),
    CanonicalValue archived_older_marker = CanonicalValue(nullptr)) {
  auto fields = PreviousSessionReport().as_object();
  for (auto &[name, value] : fields) {
    if (name == "schema_version") value = CanonicalValue("manyforge.workbench_previous_session.v4");
  }
  fields.emplace_back("application_end", std::move(application_end));
  fields.emplace_back("archived_older_marker", std::move(archived_older_marker));
  fields.emplace_back("started_at_utc_ns", std::move(started_at_utc_ns));
  fields.emplace_back("reported_at_utc_ns", std::move(reported_at_utc_ns));
  return CanonicalValue(std::move(fields));
}

CanonicalValue EndedProcess(CanonicalValue exit_status, CanonicalValue signal,
                            const bool core_dumped = false) {
  return CanonicalValue(CanonicalValue::Object{
      {"role", CanonicalValue("execution_host")},
      {"pid", CanonicalValue(4242.0)},
      {"exit_status", std::move(exit_status)},
      {"signal", std::move(signal)},
      {"core_dumped", CanonicalValue(core_dumped)}});
}

CanonicalValue ApplicationEnd(CanonicalValue process,
                              const std::string &ended_by = "process_exit",
                              const std::string &ended_at = "1795514398250000000",
                              CanonicalValue history_delivery = CanonicalValue(nullptr)) {
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.application_end.v2")},
      {"ended_by", CanonicalValue(ended_by)},
      {"process", std::move(process)},
      {"ended_at_utc_ns", CanonicalValue(ended_at)},
      {"history_delivery", std::move(history_delivery)}});
}

// OD-589 (e): the stop's first typed History delivery failure.
CanonicalValue HistoryDelivery(const std::string &cause, CanonicalValue role,
                               CanonicalValue error, CanonicalValue position,
                               CanonicalValue expected, CanonicalValue received,
                               CanonicalValue forced_step) {
  return CanonicalValue(CanonicalValue::Object{
      {"cause", CanonicalValue(cause)},
      {"role", std::move(role)},
      {"error", std::move(error)},
      {"position", std::move(position)},
      {"expected_predecessor", std::move(expected)},
      {"received_predecessor", std::move(received)},
      {"forced_step", std::move(forced_step)}});
}

// The previous build's record: v1, without `history_delivery`.
CanonicalValue ApplicationEndVersion1(CanonicalValue process, const std::string &ended_by) {
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version", CanonicalValue("manyforge.application_end.v1")},
      {"ended_by", CanonicalValue(ended_by)},
      {"process", std::move(process)},
      {"ended_at_utc_ns", CanonicalValue("1795514398250000000")}});
}

// OD-598 (5): an export run's filters are a typed table of the export's
// filter fields; name/value pairs, unknown fields and mistyped values are
// refused.
TEST(HeadlessApiCore, AHistoryExportIsRecordedWithItsTypedFilters) {
  TemporaryDirectory store;
  HeadlessApiCore core(Config(store, "api.epoch.1"), Clocks());
  const auto filters = [](CanonicalValue::Object members) {
    return CanonicalValue(CanonicalValue::Object{{"filters", CanonicalValue(std::move(members))}});
  };
  const auto accepted = core.RecordHistoryExport(filters(
      {{"components", CanonicalValue(CanonicalValue::Array{CanonicalValue("manyforge.headless")})},
       {"start_utc_ns", CanonicalValue("9007199254740993")},
       {"capture_id", CanonicalValue(4.0)},
       {"signal_recording_id", CanonicalValue("0123456789abcdef-1")}}));
  EXPECT_TRUE(std::get<bool>(Member(accepted, "recorded").storage()));
  EXPECT_TRUE(std::get<bool>(
      Member(core.RecordHistoryExport(filters({})), "recorded").storage()));
  for (auto invalid :
       {CanonicalValue(CanonicalValue::Object{
            {"filters", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                            {"name", CanonicalValue("search")}, {"value", CanonicalValue("x")}})})}}),
        filters({{"before_sequence", CanonicalValue(5.0)}}),
        filters({{"start_utc_ns", CanonicalValue(5.0)}}),
        filters({{"capture_id", CanonicalValue("4")}}),
        filters({{"components", CanonicalValue(CanonicalValue::Array{})}}),
        filters({{"search", CanonicalValue("")}})}) {
    try {
      static_cast<void>(core.RecordHistoryExport(std::move(invalid)));
      FAIL() << "an invalid export record was accepted";
    } catch (const OperatorAlarmError &failure) {
      EXPECT_EQ(failure.code(), "activity_record_invalid");
    }
  }
}

TEST(HeadlessApiCore, PreviousSessionReportVersion4IsFiledAndItsApplicationEndValidated) {
  TemporaryDirectory directory;
  HistorianQuery query;
  query.components.insert("manyforge.workbench");
  query.event_types.insert("previous_session_report");
  for (auto end : {CanonicalValue(nullptr), ApplicationEnd(CanonicalValue(nullptr), "stop_signal"),
                   ApplicationEnd(CanonicalValue(nullptr), "manager_failure"),
                   // OD-470 (bk) 134.
                   ApplicationEnd(CanonicalValue(nullptr), "execution_host_stream_lost"),
                   // OD-518: with the execution host's exit its stop reaped.
                   ApplicationEnd(EndedProcess(CanonicalValue(nullptr), CanonicalValue(9.0)),
                                  "execution_host_stream_lost"),
                   ApplicationEnd(EndedProcess(CanonicalValue(nullptr), CanonicalValue(9.0), true)),
                   ApplicationEnd(EndedProcess(CanonicalValue(1.0), CanonicalValue(nullptr))),
                   ApplicationEnd(CanonicalValue(nullptr), "shutdown_runtime"),
                   ApplicationEndVersion1(CanonicalValue(nullptr), "stop_signal"),
                   // OD-589 (e): each typed History delivery cause.
                   ApplicationEnd(CanonicalValue(nullptr), "stop_signal", "1795514398250000000",
                                  HistoryDelivery("peer_exit", CanonicalValue("headless"),
                                                  CanonicalValue(CanonicalValue::Object{
                                                      {"code", CanonicalValue("peer_closed")}}),
                                                  CanonicalValue(nullptr), CanonicalValue(nullptr),
                                                  CanonicalValue(nullptr), CanonicalValue(nullptr))),
                   ApplicationEnd(CanonicalValue(nullptr), "stop_signal", "1795514398250000000",
                                  HistoryDelivery("chain_break", CanonicalValue(nullptr),
                                                  CanonicalValue(nullptr), CanonicalValue(12.0),
                                                  CanonicalValue(10.0), CanonicalValue(11.0),
                                                  CanonicalValue(nullptr))),
                   ApplicationEnd(CanonicalValue(nullptr), "stop_signal", "1795514398250000000",
                                  HistoryDelivery("writer_loss", CanonicalValue(nullptr),
                                                  CanonicalValue(CanonicalValue::Object{
                                                      {"code", CanonicalValue("historian_store_failure")}}),
                                                  CanonicalValue(12.0), CanonicalValue(nullptr),
                                                  CanonicalValue(nullptr), CanonicalValue(nullptr))),
                   ApplicationEnd(CanonicalValue(nullptr), "stop_signal", "1795514398250000000",
                                  HistoryDelivery("forced", CanonicalValue(nullptr),
                                                  CanonicalValue(nullptr), CanonicalValue(nullptr),
                                                  CanonicalValue(nullptr), CanonicalValue(nullptr),
                                                  CanonicalValue("history_delivery"))),
                   // OD-598 (3): the host's failed final export (exit 86).
                   ApplicationEnd(CanonicalValue(nullptr), "stop_signal", "1795514398250000000",
                                  HistoryDelivery("host_final_export_failed",
                                                  CanonicalValue("execution_host"),
                                                  CanonicalValue(CanonicalValue::Object{
                                                      {"code", CanonicalValue("kernel_owner_unavailable")},
                                                      {"reason", CanonicalValue("execution_host_shutdown_incomplete")}}),
                                                  CanonicalValue(nullptr), CanonicalValue(nullptr),
                                                  CanonicalValue(nullptr), CanonicalValue(nullptr)))}) {
    TemporaryDirectory store;
    HeadlessApiCore core(Config(store, "api.epoch.1"), Clocks());
    const auto report = Version4PreviousSessionReport(end);
    EXPECT_EQ(Text(core.AppendWorkbenchPreviousSessionReport(report), "status"), "stored");
    const auto page = core.HistoryPage(query);
    ASSERT_EQ(Array(page, "events").size(), 1U);
    EXPECT_EQ(content_identity::canonical_json(
                  Member(Member(Array(page, "events").front(), "event"), "payload")),
              content_identity::canonical_json(report));
  }
  {
    // An older build's session archived at an upgrade names its marker format.
    TemporaryDirectory store;
    HeadlessApiCore core(Config(store, "api.epoch.1"), Clocks());
    EXPECT_EQ(Text(core.AppendWorkbenchPreviousSessionReport(Version4PreviousSessionReport(
                       CanonicalValue(nullptr), CanonicalValue(nullptr),
                       CanonicalValue("1795514403500000000"),
                       CanonicalValue("manyforge.workbench_session.v2"))),
                   "status"),
              "stored");
  }
  const auto older = [](CanonicalValue marker) {
    return Version4PreviousSessionReport(CanonicalValue(nullptr), CanonicalValue(nullptr),
                                         CanonicalValue("1795514403500000000"),
                                         std::move(marker));
  };
  const auto with = [](CanonicalValue value, const std::string &field, CanonicalValue replacement) {
    auto fields = value.as_object();
    bool found = false;
    for (auto &[name, member] : fields) {
      if (name == field) { member = replacement; found = true; }
    }
    if (!found) fields.emplace_back(field, std::move(replacement));
    return CanonicalValue(std::move(fields));
  };
  const auto process = EndedProcess(CanonicalValue(nullptr), CanonicalValue(9.0));
  const auto end = ApplicationEnd(process);
  auto version3_with_end = PreviousSessionReport().as_object();
  version3_with_end.emplace_back("application_end", CanonicalValue(nullptr));
  const auto version4_without = [](const std::string &field) {
    auto fields = Version4PreviousSessionReport(CanonicalValue(nullptr)).as_object();
    std::erase_if(fields, [&](const auto &member) { return member.first == field; });
    return CanonicalValue(std::move(fields));
  };
  const std::vector<CanonicalValue> refused{
      CanonicalValue(std::move(version3_with_end)),
      version4_without("application_end"),
      version4_without("archived_older_marker"),
      older(CanonicalValue("manyforge.workbench_session.v")),
      older(CanonicalValue("manyforge.workbench_session.v2x")),
      older(CanonicalValue("manyforge.workbench_session.v" + std::string(40U, '9'))),
      older(CanonicalValue("manyforge.other.v2")),
      older(CanonicalValue(2.0)),
      version4_without("started_at_utc_ns"),
      version4_without("reported_at_utc_ns"),
      Version4PreviousSessionReport(CanonicalValue("process_exit")),
      Version4PreviousSessionReport(with(end, "schema_version", CanonicalValue("manyforge.application_end.v3"))),
      // v1 has no `history_delivery`; v2 always has it.
      Version4PreviousSessionReport(with(end, "schema_version", CanonicalValue("manyforge.application_end.v1"))),
      Version4PreviousSessionReport(with(ApplicationEndVersion1(CanonicalValue(nullptr), "stop_signal"),
                                         "schema_version",
                                         CanonicalValue("manyforge.application_end.v2"))),
      Version4PreviousSessionReport(with(end, "history_delivery", CanonicalValue("peer_exit"))),
      Version4PreviousSessionReport(with(end, "history_delivery",
                                         HistoryDelivery("timeout", CanonicalValue(nullptr),
                                                         CanonicalValue(nullptr), CanonicalValue(nullptr),
                                                         CanonicalValue(nullptr), CanonicalValue(nullptr),
                                                         CanonicalValue(nullptr)))),
      Version4PreviousSessionReport(with(end, "history_delivery",
                                         with(HistoryDelivery("chain_break", CanonicalValue(nullptr),
                                                              CanonicalValue(nullptr), CanonicalValue(-1.0),
                                                              CanonicalValue(nullptr), CanonicalValue(nullptr),
                                                              CanonicalValue(nullptr)),
                                              "extra", CanonicalValue(true)))),
      Version4PreviousSessionReport(with(end, "ended_by", CanonicalValue("crashed"))),
      // A process exit names its process; a lost host event stream may name
      // the execution host's exit (OD-518); every other ending names none.
      Version4PreviousSessionReport(ApplicationEnd(CanonicalValue(nullptr))),
      Version4PreviousSessionReport(with(end, "ended_by", CanonicalValue("stop_signal"))),
      Version4PreviousSessionReport(with(end, "ended_by", CanonicalValue("manager_failure"))),
      Version4PreviousSessionReport(
          with(with(end, "ended_by", CanonicalValue("execution_host_stream_lost")), "process",
               with(process, "role", CanonicalValue("program_engine")))),
      Version4PreviousSessionReport(with(end, "ended_at_utc_ns", CanonicalValue(-1.0))),
      Version4PreviousSessionReport(with(end, "ended_at_utc_ns", CanonicalValue("yesterday"))),
      Version4PreviousSessionReport(with(end, "extra", CanonicalValue(true))),
      Version4PreviousSessionReport(with(end, "process", with(process, "pid", CanonicalValue(0.0)))),
      Version4PreviousSessionReport(with(end, "process", with(process, "pid", CanonicalValue("4242")))),
      Version4PreviousSessionReport(with(end, "process", with(process, "signal", CanonicalValue(9.5)))),
      Version4PreviousSessionReport(with(end, "process", with(process, "exit_status", CanonicalValue("1")))),
      Version4PreviousSessionReport(with(end, "process", with(process, "core_dumped", CanonicalValue(nullptr)))),
      Version4PreviousSessionReport(with(end, "process", with(process, "role", CanonicalValue("")))),
      Version4PreviousSessionReport(with(end, "process", with(process, "cgroup", CanonicalValue("x"))))};
  for (const auto &report : refused) {
    HeadlessApiCore core(Config(directory, "api.epoch.invalid"), Clocks());
    try {
      static_cast<void>(core.AppendWorkbenchPreviousSessionReport(report));
      FAIL() << content_identity::canonical_json(report);
    } catch (const OperatorAlarmError &) {
    }
  }
}

TEST(HeadlessApiCore, PreviousSessionReportIsFiledAtThePreviousStartWithItsReportTime) {
  TemporaryDirectory directory;
  auto config = Config(directory, "api.epoch.1");
  HistorianQuery query;
  query.components.insert("manyforge.workbench");
  query.event_types.insert("previous_session_report");
  const auto started = CanonicalValue("1795507200125000000");
  const auto report = Version4PreviousSessionReport(CanonicalValue(nullptr), started);
  {
    HeadlessApiCore core(config, Clocks());
    EXPECT_EQ(Text(core.AppendWorkbenchPreviousSessionReport(report), "status"), "stored");
    const auto page = core.HistoryPage(query);
    ASSERT_EQ(Array(page, "events").size(), 1U);
    const auto &event = Member(Array(page, "events").front(), "event");
    EXPECT_EQ(Text(event, "occurred_at_utc_ns"), "1795507200125000000");
    EXPECT_EQ(Text(event, "occurred_at_ns"), "0");
    // The payload is the report as written, its report time included.
    EXPECT_EQ(content_identity::canonical_json(Member(event, "payload")),
              content_identity::canonical_json(report));
    EXPECT_EQ(Text(Member(event, "payload"), "reported_at_utc_ns"),
              "1795514403500000000");
    // A time filter around the previous start finds it.
    HistorianQuery around = query;
    around.start_utc_ns = 1795507200125000000LL - 1000000000LL;
    around.end_utc_ns = 1795507200125000000LL + 1000000000LL;
    EXPECT_EQ(Array(core.HistoryPage(around), "events").size(), 1U);
    around.start_utc_ns = 1795507200125000000LL + 1000000000LL;
    around.end_utc_ns = 1795507200125000000LL + 2000000000LL;
    EXPECT_TRUE(Array(core.HistoryPage(around), "events").empty());
    // The registration of the same report is the same record.
    EXPECT_EQ(Text(core.ObserveWorkbenchPreviousSessionReport(report), "status"), "quiet");
    ASSERT_EQ(Array(core.HistoryPage(query), "events").size(), 1U);
  }
  config.application_start_id = "api.epoch.2";
  {
    HeadlessApiCore replacement(config, Clocks());
    EXPECT_EQ(Text(replacement.AppendWorkbenchPreviousSessionReport(report), "status"),
              "duplicate");
  }
  // Without the previous start the time stays unknown; the report time is kept.
  TemporaryDirectory other;
  HeadlessApiCore unknown(Config(other, "api.epoch.1"), Clocks());
  static_cast<void>(unknown.AppendWorkbenchPreviousSessionReport(
      Version4PreviousSessionReport(CanonicalValue(nullptr))));
  const auto unknown_page = unknown.HistoryPage(query);
  const auto &event = Member(Array(unknown_page, "events").front(), "event");
  EXPECT_TRUE(Member(event, "occurred_at_utc_ns").is_null());
  EXPECT_EQ(Text(Member(event, "payload"), "reported_at_utc_ns"), "1795514403500000000");
  for (auto invalid : {Version4PreviousSessionReport(CanonicalValue(nullptr), CanonicalValue("yesterday")),
                       Version4PreviousSessionReport(CanonicalValue(nullptr), CanonicalValue(-1.0)),
                       Version4PreviousSessionReport(CanonicalValue(nullptr), started,
                                                     CanonicalValue(nullptr)),
                       Version4PreviousSessionReport(CanonicalValue(nullptr), started,
                                                     CanonicalValue("2026-11-24"))}) {
    EXPECT_THROW(static_cast<void>(unknown.AppendWorkbenchPreviousSessionReport(
                     std::move(invalid))), OperatorAlarmError);
  }
}

// A report of the previous version (v2) names the scene's journal family too.
CanonicalValue Version2PreviousSessionReport(const CanonicalValue::Array &families) {
  auto fields = PreviousSessionReport().as_object();
  for (auto &[name, value] : fields) {
    if (name == "schema_version") value = CanonicalValue("manyforge.workbench_previous_session.v2");
    if (name == "journal_families") value = CanonicalValue(families);
  }
  return CanonicalValue(std::move(fields));
}

const CanonicalValue::Array kVersion2Families{
    CanonicalValue("program_cycle"), CanonicalValue("scene"),
    CanonicalValue("manager"), CanonicalValue("kernel_operation")};

TEST(HeadlessApiCore, PreviousSessionReportOfTheEarlierVersionIsFiledAsRecorded) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto report = Version2PreviousSessionReport(kVersion2Families);
  EXPECT_EQ(Text(core.AppendWorkbenchPreviousSessionReport(report), "status"), "stored");
  HistorianQuery query;
  query.components.insert("manyforge.workbench");
  query.event_types.insert("previous_session_report");
  const auto page = core.HistoryPage(query);
  ASSERT_EQ(Array(page, "events").size(), 1U);
  EXPECT_EQ(content_identity::canonical_json(Member(Member(Array(page, "events").front(), "event"), "payload")),
            content_identity::canonical_json(report));
}

TEST(HeadlessApiCore, PreviousSessionReportFamiliesFollowItsVersion) {
  TemporaryDirectory directory;
  const auto version3 = PreviousSessionReport().as_object();
  auto version3_with_scene = version3;
  for (auto &[name, value] : version3_with_scene) {
    if (name == "journal_families") value = CanonicalValue(kVersion2Families);
  }
  auto unknown_version = version3;
  for (auto &[name, value] : unknown_version) {
    if (name == "schema_version") value = CanonicalValue("manyforge.workbench_previous_session.v1");
  }
  const std::array refused{
      CanonicalValue(std::move(version3_with_scene)),
      Version2PreviousSessionReport(Member(PreviousSessionReport(), "journal_families").as_array()),
      CanonicalValue(std::move(unknown_version))};
  for (const auto &report : refused) {
    HeadlessApiCore core(Config(directory, "api.epoch.invalid"), Clocks());
    try {
      static_cast<void>(core.AppendWorkbenchPreviousSessionReport(report));
      FAIL() << content_identity::canonical_json(report);
    } catch (const OperatorAlarmError &error) {
      EXPECT_EQ(error.code(), "headless_previous_session_report_invalid");
    }
  }
}

TEST(HeadlessApiCore, PreviousSessionReportRefusesChangedFamiliesAndImportedClaims) {
  TemporaryDirectory directory;
  for (const auto &[field, replacement] : CanonicalValue::Object{
           {"journal_families", CanonicalValue(CanonicalValue::Array{})},
           {"history_coverage", CanonicalValue("imported")},
           {"shutdown", CanonicalValue("verified")},
           {"effects", CanonicalValue("safe")},
           {"archive_relative_path", CanonicalValue("../foreign")},
           // The start is read with the operations: both or neither.
           {"application_start_id", CanonicalValue(nullptr)},
           {"application_start_id", CanonicalValue("api.epoch.x")}}) {
    auto report = PreviousSessionReport().as_object();
    for (auto &[name, value] : report) if (name == field) value = replacement;
    auto config = Config(directory, "api.epoch.invalid");
    HeadlessApiCore core(config, Clocks());
    EXPECT_THROW(static_cast<void>(core.AppendWorkbenchPreviousSessionReport(
                     CanonicalValue(std::move(report)))), OperatorAlarmError) << field;
  }
}

} // namespace
CanonicalValue ClassifiedPreviousSessionReport(const std::string &shutdown,
                                               const std::string &effects,
                                               const std::string &identity = std::string(32U, 'a')) {
  auto fields = PreviousSessionReport().as_object();
  for (auto &[name, value] : fields) {
    if (name == "shutdown") value = CanonicalValue(shutdown);
    if (name == "effects") value = CanonicalValue(effects);
    if (name == "session_id") value = CanonicalValue(identity);
    if (name == "archive_relative_path") value = CanonicalValue("previous-runs/" + identity);
  }
  return CanonicalValue(std::move(fields));
}

CanonicalValue::Array PreviousSessionAlarms(HeadlessApiCore &core) {
  const auto snapshot = core.AlarmSnapshot();
  CanonicalValue::Array result;
  for (const auto &alarm : Array(snapshot, "alarms")) {
    if (Text(alarm, "definition_id") == "manyforge.runtime.previous_session_unclean") {
      result.push_back(alarm);
    }
  }
  return result;
}

TEST(HeadlessApiCore, PreviousSessionNoticeUsesExistingNonMotionAcknowledgementAndHistory) {
  TemporaryDirectory directory;
  auto config = Config(directory, "api.epoch.1");
  const auto report = ClassifiedPreviousSessionReport("unknown", "unknown");
  HistorianQuery acknowledged;
  acknowledged.components = {"manyforge.alarm"};
  acknowledged.event_types = {"operator_alarm_acknowledged"};
  acknowledged.correlations = {{"incident_id", "workbench.previous-session." + std::string(32U, 'a')}};
  acknowledged.limit = 1U;
  {
    HeadlessApiCore core(config, Clocks());
    EXPECT_EQ(Text(core.ObserveWorkbenchPreviousSessionReport(report), "status"), "registered");
    const auto alarms = PreviousSessionAlarms(core);
    ASSERT_EQ(alarms.size(), 1U);
    const auto &alarm = alarms.front();
    EXPECT_EQ(Text(alarm, "lifecycle_state"), "returned_unacknowledged");
    EXPECT_EQ(Text(alarm, "priority"), "medium");
    EXPECT_FALSE(std::get<bool>(Member(alarm, "requires_motion_attention").storage()));
    EXPECT_TRUE(std::get<bool>(Member(alarm, "acknowledgement_required").storage()));
    EXPECT_EQ(Text(alarm, "message"), "ManyForge did not close correctly last time. The cell started empty; nothing from the previous session was resumed. Its records are kept; details in History.");
    EXPECT_EQ(Text(Member(alarm, "details"), "failure_time_status"), "unavailable");
    EXPECT_EQ(content_identity::canonical_json(Member(Member(alarm, "details"), "previous_session")),
              content_identity::canonical_json(report));
    static_cast<void>(core.ObserveWorkbenchPreviousSessionReport(report));
    EXPECT_EQ(Text(PreviousSessionAlarms(core).front(), "activation_id"), Text(alarm, "activation_id"));
    static_cast<void>(core.AcknowledgeAlarm(Text(alarm, "condition_id"), Text(alarm, "activation_id"),
        Unsigned(alarm, "record_revision"), Caller(), std::nullopt, true));
    EXPECT_TRUE(PreviousSessionAlarms(core).empty());
    static_cast<void>(core.ObserveWorkbenchPreviousSessionReport(report));
    EXPECT_TRUE(PreviousSessionAlarms(core).empty());
    // Ordinary ACK delivery is asynchronous. Prove its commit before replacing
    // the owner; this is not a claim about a crash before that commit.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (Array(core.HistoryPage(acknowledged), "events").empty() &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_EQ(Array(core.HistoryPage(acknowledged), "events").size(), 1U);
  }
  config.application_start_id = "api.epoch.2";
  {
    HeadlessApiCore replacement(config, Clocks());
    EXPECT_EQ(Text(replacement.ObserveWorkbenchPreviousSessionReport(report), "status"), "acknowledged");
    EXPECT_TRUE(PreviousSessionAlarms(replacement).empty());
  }
  config.application_start_id = "api.epoch.3";
  HeadlessApiCore next(config, Clocks());
  EXPECT_EQ(Text(next.ObserveWorkbenchPreviousSessionReport(
      ClassifiedPreviousSessionReport("unknown", "unknown", std::string(32U, 'b'))), "status"), "registered");
  EXPECT_EQ(PreviousSessionAlarms(next).size(), 1U);
}

TEST(HeadlessApiCore, PreviousSessionAlarmNamesTheEndedProcessWhenKnown) {
  const auto unclean = [](CanonicalValue end) {
    auto fields = Version4PreviousSessionReport(std::move(end)).as_object();
    for (auto &[name, value] : fields) {
      if (name == "shutdown") value = CanonicalValue("unknown");
    }
    return CanonicalValue(std::move(fields));
  };
  const auto headline = [](HeadlessApiCore &core) -> std::optional<std::string> {
    const auto alarms = PreviousSessionAlarms(core);
    EXPECT_EQ(alarms.size(), 1U);
    // The catalog message stays the alarm's fixed text.
    EXPECT_EQ(Text(alarms.front(), "message"), "ManyForge did not close correctly last time. The cell started empty; nothing from the previous session was resumed. Its records are kept; details in History.");
    const auto *failure = Member(alarms.front(), "details").find_object_member("failure");
    if (failure == nullptr) return std::nullopt;
    return Text(*failure, "message");
  };
  const std::vector<std::pair<CanonicalValue, std::optional<std::string>>> cases{
      {CanonicalValue(nullptr), std::nullopt},
      {ApplicationEnd(CanonicalValue(nullptr), "stop_signal"), std::nullopt},
      {ApplicationEnd(CanonicalValue(nullptr), "manager_failure"),
       "ManyForge did not close correctly last time: the Manager failed at "
       "2026-11-24T09:59:58.250Z. The cell started empty; nothing from the previous session "
       "was resumed. Its records are kept; details in History."},
      {ApplicationEnd(EndedProcess(CanonicalValue(nullptr), CanonicalValue(9.0), true)),
       "ManyForge did not close correctly last time: execution_host (pid 4242) was ended by "
       "signal 9 (core dumped) at 2026-11-24T09:59:58.250Z. The cell started empty; nothing "
       "from the previous session was resumed. Its records are kept; details in History."},
      {ApplicationEnd(EndedProcess(CanonicalValue(3.0), CanonicalValue(nullptr))),
       "ManyForge did not close correctly last time: execution_host (pid 4242) exited with "
       "status 3 at 2026-11-24T09:59:58.250Z. The cell started empty; nothing from the "
       "previous session was resumed. Its records are kept; details in History."},
      {ApplicationEnd(EndedProcess(CanonicalValue(nullptr), CanonicalValue(nullptr))),
       "ManyForge did not close correctly last time: execution_host (pid 4242) ended at "
       "2026-11-24T09:59:58.250Z. The cell started empty; nothing from the previous session "
       "was resumed. Its records are kept; details in History."}};
  for (const auto &[end, expected] : cases) {
    TemporaryDirectory directory;
    HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
    EXPECT_EQ(Text(core.ObserveWorkbenchPreviousSessionReport(unclean(end)), "status"), "registered");
    EXPECT_EQ(headline(core), expected);
  }
  // An older build's session archived at an upgrade: its shutdown is unknown.
  auto upgraded = Version4PreviousSessionReport(
      CanonicalValue(nullptr), CanonicalValue(nullptr),
      CanonicalValue("1795514403500000000"),
      CanonicalValue("manyforge.workbench_session.v2")).as_object();
  for (auto &[name, value] : upgraded) {
    if (name == "shutdown" || name == "effects") value = CanonicalValue("unknown");
  }
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  EXPECT_EQ(Text(core.ObserveWorkbenchPreviousSessionReport(CanonicalValue(std::move(upgraded))),
                 "status"),
            "registered");
  EXPECT_EQ(headline(core),
            "ManyForge was upgraded: the previous session ran an older build (marker "
            "manyforge.workbench_session.v2) and was archived to previous-runs/" +
                std::string(32U, 'a') +
                "; whether it closed correctly is unknown. The cell started empty; nothing "
                "from the previous session was resumed. Its records are kept; details in "
                "History.");
}

TEST(HeadlessApiCore, PreviousSessionReportAndUncleanAlarmAreFiledUnderTheStartTheyDescribe) {
  TemporaryDirectory directory;
  auto config = Config(directory, "0000000000000bbb");
  HeadlessApiCore core(config, Clocks());
  const auto report = ClassifiedPreviousSessionReport("unknown", "unknown");
  static_cast<void>(core.AppendWorkbenchPreviousSessionReport(report));
  EXPECT_EQ(Text(core.ObserveWorkbenchPreviousSessionReport(report), "status"), "registered");
  HistorianQuery previous;
  previous.correlations = {{"operation_id", "7"}};
  previous.application_start_id = kPreviousStart;
  previous.components = {"manyforge.alarm"};
  // Alarm rows reach History through the asynchronous writer.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (Array(core.HistoryPage(previous), "events").empty() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const auto previous_page = core.HistoryPage(previous);
  for (const auto &row : Array(previous_page, "events")) {
    EXPECT_EQ(Text(row, "application_start_id"), kPreviousStart);
  }
  ASSERT_FALSE(Array(core.HistoryPage(previous), "events").empty());
  previous.components = {"manyforge.workbench"};
  ASSERT_EQ(Array(core.HistoryPage(previous), "events").size(), 1U);
  // The current start's operation 7 shows neither.
  HistorianQuery current;
  current.correlations = {{"operation_id", "7"}};
  EXPECT_TRUE(Array(core.HistoryPage(current), "events").empty());
}

TEST(HeadlessApiCore, PreviousSessionNoticeKeepsUnacknowledgedObligationAcrossOwnerReplacement) {
  TemporaryDirectory directory;
  auto config = Config(directory, "api.epoch.1");
  const auto report = ClassifiedPreviousSessionReport("unknown", "closed");
  {
    HeadlessApiCore core(config, Clocks());
    static_cast<void>(core.ObserveWorkbenchPreviousSessionReport(report));
    ASSERT_EQ(PreviousSessionAlarms(core).size(), 1U);
  }
  config.application_start_id = "api.epoch.2";
  HeadlessApiCore replacement(config, Clocks());
  EXPECT_EQ(Text(replacement.ObserveWorkbenchPreviousSessionReport(report), "status"), "registered");
  ASSERT_EQ(PreviousSessionAlarms(replacement).size(), 1U);
}

TEST(HeadlessApiCore, PreviousSessionNoticePreservesClosedOpaqueQuietAndReadableUnresolvedPolicy) {
  for (const auto &effects : {"closed", "unknown", "unresolved"}) {
    TemporaryDirectory directory;
    HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
    EXPECT_EQ(Text(core.ObserveWorkbenchPreviousSessionReport(
        ClassifiedPreviousSessionReport("clean", effects)), "status"),
        std::string(effects) == "unresolved" ? "registered" : "quiet");
    EXPECT_EQ(PreviousSessionAlarms(core).size(), std::string(effects) == "unresolved" ? 1U : 0U);
  }
}

TEST(HeadlessApiCore, PreviousSessionNoticeRefusesAnotherPredecessorWithoutWritingIt) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  static_cast<void>(core.ObserveWorkbenchPreviousSessionReport(ClassifiedPreviousSessionReport("unknown", "unknown")));
  EXPECT_THROW(static_cast<void>(core.ObserveWorkbenchPreviousSessionReport(
      ClassifiedPreviousSessionReport("unknown", "unknown", std::string(32U, 'b')))), OperatorAlarmError);
  HistorianQuery reports;
  reports.event_types = {"previous_session_report"};
  ASSERT_EQ(Array(core.HistoryPage(reports), "events").size(), 1U);
}

TEST(HeadlessApiCore, PreviousSessionNoticeRejectsAcknowledgementForAnotherDefinitionOrSubject) {
  for (const int mismatch : {0, 1, 2}) {
    const bool wrong_definition = mismatch == 0;
    TemporaryDirectory directory;
    const auto config = Config(directory, "api.epoch.1");
    const auto identity = std::string(32U, 'a');
    {
      SqliteEventHistoryStore store(config.historian_directory,
                                   config.application_start_id);
      const auto false_ack = MakeHistorianEvent("manyforge.alarm", "operator_alarm_acknowledged", "INFO", 0, std::nullopt,
          CanonicalValue(CanonicalValue::Object{
              {"definition_id", CanonicalValue(wrong_definition ? "manyforge.test.other" : "manyforge.runtime.previous_session_unclean")},
              {"subject", CanonicalValue(CanonicalValue::Object{
                  {"subject_kind", CanonicalValue("workbench_session")},
                  {"subject_id", CanonicalValue(mismatch == 1 ? std::string(32U, 'b') : identity)},
                  {"resource_ids", CanonicalValue(mismatch == 2 ? CanonicalValue::Array{CanonicalValue("other_resource")} : CanonicalValue::Array{})}})},
              {"correlations", CanonicalValue(CanonicalValue::Object{
                  {"incident_id", CanonicalValue("workbench.previous-session." + identity)}})},
          }));
      static_cast<void>(store.Append(false_ack));
    }
    HeadlessApiCore core(config, Clocks());
    EXPECT_EQ(Text(core.ObserveWorkbenchPreviousSessionReport(
        ClassifiedPreviousSessionReport("unknown", "unknown")), "status"), "registered");
    EXPECT_EQ(PreviousSessionAlarms(core).size(), 1U);
  }
}

TEST(HeadlessApiCore, PreviousSessionNoticeBulkAcknowledgementUsesTheSameRetainedHistoryProof) {
  TemporaryDirectory directory;
  auto config = Config(directory, "api.epoch.1");
  const auto report = ClassifiedPreviousSessionReport("unknown", "unknown");
  {
    HeadlessApiCore core(config, Clocks());
    static_cast<void>(core.ObserveWorkbenchPreviousSessionReport(report));
    const auto snapshot = core.AlarmSnapshot();
    std::vector<AlarmAcknowledgementMember> members;
    for (const auto &alarm : Array(snapshot, "alarms")) {
      const auto state = Text(alarm, "lifecycle_state");
      if (state == "active_unacknowledged" || state == "returned_unacknowledged") {
        members.push_back({Text(alarm, "condition_id"), Text(alarm, "activation_id"), Unsigned(alarm, "record_revision")});
      }
    }
    ASSERT_FALSE(members.empty());
    static_cast<void>(core.AcknowledgeAllAlarms(std::move(members),
        Unsigned(snapshot, "generation"), Caller(), std::nullopt, true));
    EXPECT_TRUE(PreviousSessionAlarms(core).empty());
    // Ordinary graceful shutdown drains the existing historian writer.
  }
  config.application_start_id = "api.epoch.2";
  HeadlessApiCore replacement(config, Clocks());
  EXPECT_EQ(Text(replacement.ObserveWorkbenchPreviousSessionReport(report), "status"), "acknowledged");
  EXPECT_TRUE(PreviousSessionAlarms(replacement).empty());
}

namespace {
constexpr char kFaultRequestKey[] = "40000000000000040000000000000001";

// No fact names a Kernel owner any more (contract 1.4); Headless correlates
// the faults with its own start.
CanonicalValue RuntimeFaultSnapshot(bool runner, bool journal,
                                    bool internal = false) {
  const CanonicalValue journal_fact(CanonicalValue::Object{
      {"write_kind", CanonicalValue("state_observed")},
      {"error", core::ErrorCanonicalValue(
                    core::MakeError("operation_journal_storage_failure"))},
      {"operation_id", CanonicalValue(1.0)},
      {"operation_revision", CanonicalValue(2.0)},
      {"request_key", CanonicalValue(kFaultRequestKey)},
      {"program_run_id", CanonicalValue(1.0)},
      {"execution_scope",
       CanonicalValue(CanonicalValue::Object{
           {"node_instance_id", CanonicalValue("move")},
           {"node_attempt_id", CanonicalValue(1.0)}})},
      {"queue_full", CanonicalValue(false)}});
  const CanonicalValue runner_fact(CanonicalValue::Object{
      {"application_start_id", CanonicalValue("3f9a0000000000a1")},
      {"failure_predicate", CanonicalValue("program_runner_liveness_probe")},
      {"error", core::ErrorCanonicalValue(
                    core::MakeError(core::kProgramRunnerContactLostCode))},
      {"established_cycle",
       CanonicalValue(CanonicalValue::Object{
           {"cycle_generation", CanonicalValue(2.0)},
           {"state", CanonicalValue("running")},
           {"program_run_id", CanonicalValue(1.0)},
           {"cycle_claim_generation", CanonicalValue(1.0)},
           {"terminal_or_settlement_reference", CanonicalValue(nullptr)},
           {"accepted_reset", CanonicalValue(nullptr)}})}});
  const CanonicalValue internal_fact(CanonicalValue::Object{
      {"reason",
       CanonicalValue("scheduler_runtime_safety_callback_exception")},
      {"later_count", CanonicalValue(3.0)}});
  return CanonicalValue(CanonicalValue::Object{
      {"operation_journal_write_fault",
       journal ? journal_fact : CanonicalValue(nullptr)},
      {"program_runner_loss", runner ? runner_fact : CanonicalValue(nullptr)},
      {"kernel_internal_fault",
       internal ? internal_fact : CanonicalValue(nullptr)}});
}
} // namespace

TEST(HeadlessApiCore, RunnerFaultKeepsItsActualPredicateAndDiagnostic) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  auto facts = RuntimeFaultSnapshot(true, false);
  auto fault =
      WithField(Member(facts, "program_runner_loss"), "failure_predicate",
                CanonicalValue("program_runner_fault"));
  // A fault without its own typed error is refused.
  EXPECT_THROW(static_cast<void>(core.ObserveRuntimeFaultConditions(
                   WithField(facts, "program_runner_loss", fault))),
               std::exception);
  const auto fault_error = core::ErrorCanonicalValue(
      core::MakeError("program_bbkey_publication_failed"));
  fault = WithField(fault, "error", fault_error);
  facts = WithField(facts, "program_runner_loss", fault);
  EXPECT_TRUE(
      Member(core.ObserveRuntimeFaultConditions(facts), "changed")
          .as_bool());
  const auto snapshot = core.AlarmSnapshot();
  const auto *alarm =
      AlarmFor(snapshot, "manyforge.runtime.program_runner_loss");
  ASSERT_NE(alarm, nullptr);
  EXPECT_EQ(Text(Member(*alarm, "details"), "failure_predicate"),
            "program_runner_fault");
  EXPECT_EQ(Member(Member(*alarm, "details"), "cause"), fault_error);
  EXPECT_EQ(Member(Member(*alarm, "details"), "established_cycle"),
            Member(fault, "established_cycle"));
  // The fault ends with its fact; the returned alarm keeps its diagnostic.
  EXPECT_TRUE(
      Member(core.ObserveRuntimeFaultConditions(
                 RuntimeFaultSnapshot(false, false)),
             "changed")
          .as_bool());
  const auto retained = core.AlarmSnapshot();
  const auto *same =
      AlarmFor(retained, "manyforge.runtime.program_runner_loss");
  ASSERT_NE(same, nullptr);
  EXPECT_EQ(Text(*same, "lifecycle_state"), "returned_unacknowledged");
  EXPECT_EQ(Text(*same, "activation_id"), Text(*alarm, "activation_id"));
  EXPECT_EQ(Text(Member(*same, "details"), "failure_predicate"),
            "program_runner_fault");
}

TEST(HeadlessApiCore, RunnerLossAlarmClearsWhenTheRunnerIsHeardAgain) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto lost = RuntimeFaultSnapshot(true, false);
  const auto heard = RuntimeFaultSnapshot(false, false);
  ASSERT_TRUE(
      Member(core.ObserveRuntimeFaultConditions(lost), "changed").as_bool());
  const auto first = core.AlarmSnapshot();
  const auto *raised = AlarmFor(first, "manyforge.runtime.program_runner_loss");
  ASSERT_NE(raised, nullptr);
  EXPECT_EQ(Text(*raised, "lifecycle_state"), "active_unacknowledged");
  // Repeated reports of the same loss change nothing.
  EXPECT_FALSE(
      Member(core.ObserveRuntimeFaultConditions(lost), "changed").as_bool());
  EXPECT_TRUE(
      Member(core.ObserveRuntimeFaultConditions(heard), "changed").as_bool());
  const auto cleared = core.AlarmSnapshot();
  const auto *returned =
      AlarmFor(cleared, "manyforge.runtime.program_runner_loss");
  ASSERT_NE(returned, nullptr);
  EXPECT_EQ(Text(*returned, "lifecycle_state"), "returned_unacknowledged");
  EXPECT_EQ(Member(*returned, "correlations").find_object_member("source_owner_epoch"), nullptr);
  EXPECT_FALSE(
      Member(core.ObserveRuntimeFaultConditions(heard), "changed").as_bool());
  // A second loss raises a new activation.
  EXPECT_TRUE(
      Member(core.ObserveRuntimeFaultConditions(lost), "changed").as_bool());
  const auto second = core.AlarmSnapshot();
  const auto *again = AlarmFor(second, "manyforge.runtime.program_runner_loss");
  ASSERT_NE(again, nullptr);
  EXPECT_EQ(Text(*again, "lifecycle_state"), "active_unacknowledged");
  EXPECT_NE(Text(*again, "activation_id"), Text(*raised, "activation_id"));
}

TEST(HeadlessApiCore, KernelInternalFaultRaisesItsTypedCauseOnce) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto facts = RuntimeFaultSnapshot(false, false, true);
  EXPECT_TRUE(
      Member(core.ObserveRuntimeFaultConditions(facts), "changed")
          .as_bool());
  const auto snapshot = core.AlarmSnapshot();
  const auto *alarm =
      AlarmFor(snapshot, "manyforge.runtime.kernel_internal_fault");
  ASSERT_NE(alarm, nullptr);
  EXPECT_EQ(Text(*alarm, "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Text(Member(*alarm, "details"), "reason_code"),
            "scheduler_runtime_safety_callback_exception");
  // History files the row under its start; no correlation repeats it.
  EXPECT_EQ(Member(*alarm, "correlations").find_object_member("source_owner_epoch"), nullptr);
  // A higher later_count is the same fault: no second activation.
  EXPECT_FALSE(
      Member(core.ObserveRuntimeFaultConditions(
                 WithField(facts, "kernel_internal_fault",
                           WithField(Member(facts, "kernel_internal_fault"),
                                     "later_count", CanonicalValue(9.0)))),
             "changed")
          .as_bool());
  auto unknown = Member(facts, "kernel_internal_fault");
  unknown = WithField(unknown, "reason", CanonicalValue(""));
  EXPECT_THROW(static_cast<void>(core.ObserveRuntimeFaultConditions(
                   WithField(facts, "kernel_internal_fault", unknown))),
               std::exception);
  // Its containment is a Halt, which cannot be refused: the fact is the
  // closed set reason, later_count.
  const auto with_stop_field =
      JournalField(Member(facts, "kernel_internal_fault"), "stop_accepted",
                   CanonicalValue(true));
  EXPECT_THROW(static_cast<void>(core.ObserveRuntimeFaultConditions(
                   WithField(facts, "kernel_internal_fault", with_stop_field))),
               std::exception);
}

TEST(HeadlessApiCore,
     RuntimeFaultsRaiseOnceAndTheRunnerLossAndJournalFaultClearOnNull) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto none = RuntimeFaultSnapshot(false, false);
  EXPECT_FALSE(std::get<bool>(
      Member(core.ObserveRuntimeFaultConditions(none), "changed")
          .storage()));
  const auto facts = RuntimeFaultSnapshot(true, true);
  EXPECT_TRUE(std::get<bool>(
      Member(core.ObserveRuntimeFaultConditions(facts), "changed")
          .storage()));
  const auto raised = core.AlarmSnapshot();
  const auto *runner = AlarmFor(raised, "manyforge.runtime.program_runner_loss");
  ASSERT_NE(runner, nullptr);
  EXPECT_EQ(Text(*runner, "lifecycle_state"), "active_unacknowledged");
  EXPECT_TRUE(
      std::get<bool>(Member(*runner, "acknowledgement_required").storage()));
  static_cast<void>(core.AcknowledgeAlarm(
      Text(*runner, "condition_id"), Text(*runner, "activation_id"),
      Unsigned(*runner, "record_revision"),
      Caller("manyforge.runtime.program_runner_loss"), std::nullopt, true));
  // Lost operation records need no acknowledgement: active while the fact is.
  const auto *journal =
      AlarmFor(raised, "manyforge.runtime.operation_journal_write_fault");
  ASSERT_NE(journal, nullptr);
  EXPECT_EQ(Text(*journal, "lifecycle_state"), "active_acknowledged");
  EXPECT_FALSE(
      std::get<bool>(Member(*journal, "acknowledgement_required").storage()));
  EXPECT_EQ(Member(*journal, "correlations").find_object_member("source_owner_epoch"), nullptr);
  const auto first_activation = Text(*journal, "activation_id");
  EXPECT_FALSE(std::get<bool>(
      Member(core.ObserveRuntimeFaultConditions(facts), "changed")
          .storage()));
  // Both end with their facts.
  EXPECT_TRUE(std::get<bool>(
      Member(core.ObserveRuntimeFaultConditions(none), "changed")
          .storage()));
  const auto cleared = core.AlarmSnapshot();
  EXPECT_EQ(AlarmFor(cleared, "manyforge.runtime.operation_journal_write_fault"),
            nullptr);
  EXPECT_EQ(AlarmFor(cleared, "manyforge.runtime.program_runner_loss"),
            nullptr);
  EXPECT_FALSE(std::get<bool>(
      Member(core.ObserveRuntimeFaultConditions(none), "changed")
          .storage()));
  // A later loss episode raises a new activation.
  EXPECT_TRUE(std::get<bool>(
      Member(core.ObserveRuntimeFaultConditions(
                 RuntimeFaultSnapshot(false, true)),
             "changed")
          .storage()));
  const auto again = core.AlarmSnapshot();
  const auto *second =
      AlarmFor(again, "manyforge.runtime.operation_journal_write_fault");
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(Text(*second, "lifecycle_state"), "active_acknowledged");
  EXPECT_NE(Text(*second, "activation_id"), first_activation);
}

namespace {

constexpr std::string_view kComponentFaultAlarm =
    "manyforge.runtime.component_fault";

// One `{component_id, fault}` entry as the event pump passes it (no since_ns).
CanonicalValue ComponentFaultEntry(const std::string &component_id,
                                   const std::string &code,
                                   const std::string &message = "Fault") {
  return CanonicalValue(CanonicalValue::Object{
      {"component_id", CanonicalValue(component_id)},
      {"fault", CanonicalValue(CanonicalValue::Object{
                    {"clearable", CanonicalValue(false)},
                    {"code", CanonicalValue(code)},
                    // The controller's text (OD-518 C-5).
                    {"external_text", CanonicalValue(CanonicalValue::Object{
                                          {"text", CanonicalValue(message)},
                                          {"cut", CanonicalValue(false)}})},
                    {"operator_action", CanonicalValue("recover")},
                })},
  });
}

CanonicalValue ComponentFaults(CanonicalValue::Array entries = {}) {
  return CanonicalValue(std::move(entries));
}

bool Changed(const CanonicalValue &result) {
  return std::get<bool>(Member(result, "changed").storage());
}

// The listed component-fault records of one component.
std::vector<CanonicalValue> ComponentFaultAlarms(HeadlessApiCore &core,
                                                 const std::string &component_id) {
  std::vector<CanonicalValue> found;
  const auto snapshot = core.AlarmSnapshot();
  for (const auto &alarm : Array(snapshot, "alarms"))
    if (Text(alarm, "definition_id") == kComponentFaultAlarm &&
        Text(Member(alarm, "subject"), "subject_id") == component_id)
      found.push_back(alarm);
  return found;
}

// The component-fault History rows, oldest first, once `count` are written.
std::vector<CanonicalValue> ComponentFaultHistory(HeadlessApiCore &core,
                                                  const std::size_t count) {
  HistorianQuery query;
  query.components = {"manyforge.alarm"};
  std::vector<CanonicalValue> rows;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  do {
    rows.clear();
    const auto page = core.HistoryPage(query);
    for (const auto &stored : Array(page, "events")) {
      const auto &event = Member(stored, "event");
      const auto *definition =
          Member(event, "payload").find_object_member("definition_id");
      if (definition != nullptr && definition->is_string() &&
          definition->as_string() == kComponentFaultAlarm)
        rows.insert(rows.begin(), event); // the page is newest first
    }
    if (rows.size() >= count) break;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  return rows;
}

} // namespace

// OD-247/OD-248: one alarm per component in fault, raised and returned to
// normal on edges, listed until acknowledged.
TEST(HeadlessApiCore, ComponentFaultAlarmIsRaisedOnEdgesAndListedUntilAcknowledged) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  // No fault: nothing is registered or submitted.
  EXPECT_FALSE(Changed(core.ObserveComponentFaults(ComponentFaults())));
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());

  auto entry = ComponentFaultEntry("robot", "fault_communication",
                                   "Robot status report missing");
  auto fault = Member(entry, "fault").as_object();
  fault.emplace_back("vendor_code", CanonicalValue("C19"));
  fault.emplace_back("concerns",
                     CanonicalValue(CanonicalValue::Array{CanonicalValue("robot_io")}));
  entry = WithField(entry, "fault", CanonicalValue(std::move(fault)));
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults({entry}))));
  auto listed = ComponentFaultAlarms(core, "robot");
  ASSERT_EQ(listed.size(), 1U);
  const auto raised = listed.front();
  EXPECT_EQ(Text(raised, "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Text(raised, "title"), "Component fault");
  EXPECT_EQ(Text(raised, "message"), "Fault on component robot");
  EXPECT_EQ(Text(raised, "priority"), "high");
  EXPECT_TRUE(std::get<bool>(Member(raised, "acknowledgement_required").storage()));
  EXPECT_FALSE(std::get<bool>(Member(raised, "requires_motion_attention").storage()));
  EXPECT_EQ(Text(Member(raised, "subject"), "subject_kind"), "component");
  EXPECT_TRUE(Array(Member(raised, "subject"), "resource_ids").empty());
  const auto &details = Member(raised, "details");
  EXPECT_EQ(Text(Member(details, "failure"), "code"), "fault_communication");
  EXPECT_EQ(Text(Member(Member(details, "failure"), "external_text"), "text"),
            "Robot status report missing");
  EXPECT_EQ(Text(details, "operator_action"), "recover");
  EXPECT_FALSE(std::get<bool>(Member(details, "clearable").storage()));
  EXPECT_EQ(Text(details, "vendor_code"), "C19");
  EXPECT_EQ(Array(details, "concerns").size(), 1U);
  EXPECT_TRUE(Member(raised, "correlations").as_object().empty());
  // No motion gate.
  EXPECT_TRUE(Array(core.OperatorAlarmMotionAttention(), "members").empty());

  // The same fault again, even with another message, submits nothing.
  const auto generation = Unsigned(core.AlarmSnapshot(), "generation");
  EXPECT_FALSE(Changed(core.ObserveComponentFaults(ComponentFaults({entry}))));
  EXPECT_FALSE(Changed(core.ObserveComponentFaults(ComponentFaults(
      {ComponentFaultEntry("robot", "fault_communication", "Still missing")}))));
  EXPECT_EQ(Unsigned(core.AlarmSnapshot(), "generation"), generation);

  // The fault ends: returned to normal, still listed.
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults())));
  listed = ComponentFaultAlarms(core, "robot");
  ASSERT_EQ(listed.size(), 1U);
  EXPECT_EQ(Text(listed.front(), "lifecycle_state"), "returned_unacknowledged");
  EXPECT_EQ(Text(listed.front(), "activation_id"), Text(raised, "activation_id"));
  EXPECT_EQ(Text(Member(listed.front(), "details"), "reason"), "fault_ended");
  EXPECT_FALSE(Changed(core.ObserveComponentFaults(ComponentFaults())));

  // Acknowledged: it leaves the list.
  static_cast<void>(core.AcknowledgeAlarm(
      Text(listed.front(), "condition_id"), Text(listed.front(), "activation_id"),
      Unsigned(listed.front(), "record_revision"), Caller(), std::nullopt, true));
  EXPECT_TRUE(ComponentFaultAlarms(core, "robot").empty());

  // History: raised, returned, acknowledged.
  const auto rows = ComponentFaultHistory(core, 3U);
  ASSERT_EQ(rows.size(), 3U);
  EXPECT_EQ(Text(rows[0], "event_type"), "operator_alarm_activated");
  EXPECT_EQ(Text(rows[1], "event_type"), "operator_alarm_returned");
  EXPECT_EQ(Text(rows[2], "event_type"), "operator_alarm_acknowledged");
  for (const auto &row : rows) {
    EXPECT_EQ(Text(row, "component"), "manyforge.alarm");
    EXPECT_EQ(Text(Member(row, "payload"), "activation_id"),
              Text(raised, "activation_id"));
    EXPECT_EQ(Text(Member(Member(row, "payload"), "subject"), "subject_id"), "robot");
  }
  EXPECT_EQ(Text(Member(Member(rows[0], "payload"), "details"), "vendor_code"), "C19");

  // The fault comes back: a new occurrence.
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults({entry}))));
  listed = ComponentFaultAlarms(core, "robot");
  ASSERT_EQ(listed.size(), 1U);
  EXPECT_EQ(Text(listed.front(), "lifecycle_state"), "active_unacknowledged");
  EXPECT_NE(Text(listed.front(), "activation_id"), Text(raised, "activation_id"));
}

// The typed error behind a component fault (C18) is the alarm's `cause`,
// kept typed in the alarm and its History record.
TEST(HeadlessApiCore, ComponentFaultAlarmKeepsTheFaultsTypedCause) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  auto entry = ComponentFaultEntry("robot", "fault_ros_transport_failed", "unused");
  auto fault = Member(entry, "fault").as_object();
  std::erase_if(fault, [](const auto &member) { return member.first == "external_text"; });
  fault.emplace_back("cause", CanonicalValue(CanonicalValue::Object{
                                  {"code", CanonicalValue("ros_graph_watch_failed")},
                                  {"producer", CanonicalValue("kernel")}}));
  entry = WithField(entry, "fault", CanonicalValue(std::move(fault)));
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults({entry}))));
  const auto listed = ComponentFaultAlarms(core, "robot");
  ASSERT_EQ(listed.size(), 1U);
  const auto &details = Member(listed.front(), "details");
  EXPECT_EQ(Text(Member(details, "failure"), "code"), "fault_ros_transport_failed");
  EXPECT_EQ(Text(Member(details, "cause"), "code"), "ros_graph_watch_failed");
  EXPECT_EQ(Text(Member(details, "cause"), "producer"), "kernel");
  const auto rows = ComponentFaultHistory(core, 1U);
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(Text(Member(Member(Member(rows[0], "payload"), "details"), "cause"), "code"),
            "ros_graph_watch_failed");

  // A cause that is no object is refused whole.
  auto bad = Member(entry, "fault").as_object();
  for (auto &member : bad)
    if (member.first == "cause") member.second = CanonicalValue("ros_graph_watch_failed");
  EXPECT_THROW(static_cast<void>(core.ObserveComponentFaults(ComponentFaults(
                   {WithField(entry, "fault", CanonicalValue(std::move(bad)))}))),
               OperatorAlarmError);
}

namespace {
/// One `io_anomaly_recorded` journal row as the host's event stream carries it:
/// the error holds the row's own reference (its writer epoch and the row's
/// sequence), as the Kernel's journal writer sets it.
CanonicalValue IoAnomalyRowPayload(const std::string &component, const std::string &anomaly,
                                   const bool alarm, const std::uint64_t sequence) {
  auto error = core::MakeError("execution_aborted");
  core::ErrorReference reference;
  reference.writer_epoch = 7U;
  reference.sequence = sequence;
  core::SetReference(error, reference);
  return CanonicalValue(CanonicalValue::Object{
      {"alarm", CanonicalValue(alarm)},
      {"anomaly", CanonicalValue(anomaly)},
      {"api_version", CanonicalValue("manyforge.io_anomaly_recorded.v1")},
      {"component_id", CanonicalValue(component)},
      {"error", core::ErrorCanonicalValue(error)}});
}

CanonicalValue IngestIoAnomalyRow(HeadlessApiCore &core, const std::uint64_t sequence,
                                  const std::string &anomaly, const bool alarm = true,
                                  const std::string &component = "plc_io") {
  const auto payload = IoAnomalyRowPayload(component, anomaly, alarm, sequence);
  return core.IngestOperationEvent(
      sequence, "io_anomaly_recorded", std::nullopt, std::nullopt, std::nullopt, 1,
      1797328800000000001LL, payload,
      content_identity::sha256_digest(content_identity::canonical_json(payload)));
}

std::vector<CanonicalValue> IoAnomalyAlarms(HeadlessApiCore &core, const std::string &definition_id) {
  std::vector<CanonicalValue> found;
  const auto snapshot = core.AlarmSnapshot();
  for (const auto &alarm : Array(snapshot, "alarms"))
    if (Text(alarm, "definition_id") == definition_id) found.push_back(alarm);
  return found;
}
} // namespace

// OD-579 (10): the committed anomaly row raises its alarm, on the I/O anomaly
// source, active then returned, with the row's error reference and the
// History event id of the same record as evidence.
TEST(HeadlessApiCore, ACommittedIoAnomalyRowRaisesItsAlarmWithBothIdsAsEvidence) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  const auto ingested = IngestIoAnomalyRow(core, 5U, "wrong_io_seq_number");
  EXPECT_EQ(Text(ingested, "status"), "ingested");
  const auto listed = IoAnomalyAlarms(core, "manyforge.io.wrong_io_seq_number");
  ASSERT_EQ(listed.size(), 1U);
  EXPECT_EQ(Text(listed.front(), "lifecycle_state"), "returned_unacknowledged");
  EXPECT_EQ(Text(Member(listed.front(), "subject"), "subject_id"), "plc_io");
  EXPECT_FALSE(std::get<bool>(Member(listed.front(), "requires_motion_attention").storage()));
  const auto evidence = Array(listed.front(), "evidence_refs");
  ASSERT_EQ(evidence.size(), 2U);
  const auto event_id = Member(ingested, "event_id").as_string();
  EXPECT_FALSE(event_id.empty());
  EXPECT_EQ(evidence[1].as_string(), event_id);
  EXPECT_NE(evidence[0].as_string().find("5"), std::string::npos);
  // The source is its own: the component faults' observer is unaffected.
  EXPECT_FALSE(Changed(core.ObserveComponentFaults(ComponentFaults({}))));
}

// Two anomaly rows between two observations are two alarms (nothing is lost to
// a latest-record snapshot); a row without the reaction `alarm` raises none.
TEST(HeadlessApiCore, EachCommittedIoAnomalyRowIsItsOwnAlarmAndOnlyTheAlarmReactionRaisesOne) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  static_cast<void>(IngestIoAnomalyRow(core, 1U, "output_overwritten"));
  const auto first = IoAnomalyAlarms(core, "manyforge.io.output_overwritten");
  ASSERT_EQ(first.size(), 1U);
  static_cast<void>(IngestIoAnomalyRow(core, 2U, "output_overwritten"));
  const auto second = IoAnomalyAlarms(core, "manyforge.io.output_overwritten");
  ASSERT_EQ(second.size(), 1U);
  EXPECT_NE(Text(second.front(), "activation_id"), Text(first.front(), "activation_id"));
  static_cast<void>(IngestIoAnomalyRow(core, 3U, "wrong_io_seq_number", false));
  EXPECT_TRUE(IoAnomalyAlarms(core, "manyforge.io.wrong_io_seq_number").empty());
}

// The host's real anomaly error (the `io_signal` details arm with counts and
// nanosecond spans beyond 2^53) survives the Python hop: the row, as canonical
// JSON parsed again, keeps the digest of its text, so the feed is not stalled by
// a digest mismatch.
TEST(HeadlessApiCore, AnIoAnomalyRowWithTheRealIoSignalErrorSurvivesTheJsonHopWithItsDigest) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  link::ErrorDetailsIoSignalT arm;
  arm.signal_component_id = "plc_io";
  arm.seq_expected = 7;
  arm.seq_received = 9;
  arm.count = 3;
  arm.first_at_ns = 1'700'000'000'123'456'789;
  arm.last_at_ns = 1'700'000'000'923'456'789;
  auto error = core::MakeError("wrong_io_seq_number", std::move(arm));
  error.producer = "io_anomaly";
  core::ErrorReference reference;
  reference.writer_epoch = 7U;
  reference.sequence = 9U;
  core::SetReference(error, reference);
  const CanonicalValue sent(CanonicalValue::Object{
      {"alarm", CanonicalValue(true)},
      {"anomaly", CanonicalValue("wrong_io_seq_number")},
      {"api_version", CanonicalValue("manyforge.io_anomaly_recorded.v1")},
      {"component_id", CanonicalValue("plc_io")},
      {"error", core::ErrorCanonicalValue(error)}});
  const auto text = content_identity::canonical_json(sent);
  const auto parsed = content_identity::parse_canonical_json(text);
  EXPECT_EQ(content_identity::canonical_json(parsed), text);
  const auto result = core.IngestOperationEvent(
      9U, "io_anomaly_recorded", std::nullopt, std::nullopt, std::nullopt, 1,
      1797328800000000001LL, parsed, content_identity::sha256_digest(text));
  EXPECT_EQ(Text(result, "status"), "ingested");
  EXPECT_EQ(IoAnomalyAlarms(core, "manyforge.io.wrong_io_seq_number").size(), 1U);
}

// A re-delivered row (the same native sequence) is already ingested and raises
// no second alarm.
TEST(HeadlessApiCore, ARedeliveredIoAnomalyRowRaisesNoSecondAlarm) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  static_cast<void>(IngestIoAnomalyRow(core, 4U, "output_overwritten"));
  const auto generation = Unsigned(core.AlarmSnapshot(), "generation");
  const auto again = IngestIoAnomalyRow(core, 4U, "output_overwritten");
  EXPECT_EQ(Text(again, "status"), "already_ingested");
  EXPECT_EQ(Unsigned(core.AlarmSnapshot(), "generation"), generation);
}

// A malformed row is refused whole (no alarm, no record). A refused alarm
// update does not fail the feed: the row stays committed (ingested), the owner
// counts the refusal, and the next rows are ingested as usual.
TEST(HeadlessApiCore, AnIoAnomalyRowIsValidatedAndARefusedAlarmUpdateDoesNotFailTheFeed) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  EXPECT_THROW(static_cast<void>(IngestIoAnomalyRow(core, 6U, "other")), OperatorAlarmError);
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  // A component id the alarm owner cannot take as a subject: the owner counts
  // the refusal, the row stays committed, ingestion continues and no scope
  // alarm is raised (nothing is kept by Headless).
  const auto rejected = [&] {
    return Unsigned(Member(core.AlarmMetrics(), "totals"), "rejected_updates");
  };
  const auto before = rejected();
  const auto refused = IngestIoAnomalyRow(core, 7U, "output_overwritten", true, std::string(4096U, 'c'));
  EXPECT_EQ(Text(refused, "status"), "ingested");
  EXPECT_EQ(rejected(), before + 1U);
  EXPECT_TRUE(IoAnomalyAlarms(core, "manyforge.io.output_overwritten").empty());
  EXPECT_TRUE(IoAnomalyAlarms(core, "manyforge.runtime.alarm_scope_unavailable").empty());
  EXPECT_EQ(Text(IngestIoAnomalyRow(core, 8U, "output_overwritten"), "status"), "ingested");
  EXPECT_EQ(IoAnomalyAlarms(core, "manyforge.io.output_overwritten").size(), 1U);
}

/// One published component state as the event pump passes it.
CanonicalValue ComponentStates(const char *component, const char *lifecycle,
                               CanonicalValue reason = CanonicalValue(nullptr),
                               std::optional<CanonicalValue> stop = std::nullopt) {
  CanonicalValue::Object state{{"component_id", CanonicalValue(component)},
                               {"lifecycle", CanonicalValue(lifecycle)},
                               {"reason", std::move(reason)}};
  if (stop) state.emplace_back("stop", std::move(*stop));
  return CanonicalValue(CanonicalValue::Array{CanonicalValue(std::move(state))});
}

// An e-stop is raised with the controller's code and text, once, and returned
// when the state no longer carries it.
TEST(HeadlessApiCore, AnEstopRaisesAndReturnsTheComponentsAlarm) {
  constexpr auto kAlarm = "manyforge.runtime.component_estop";
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto observe = [&](CanonicalValue states) {
    return Changed(core.ObserveComponentFaults(ComponentFaults(), std::move(states)));
  };
  const CanonicalValue stop(CanonicalValue::Object{
      {"code", CanonicalValue("estop")},
      {"external_text", CanonicalValue(CanonicalValue::Object{
                            {"cut", CanonicalValue(false)},
                            {"text", CanonicalValue("Emergency stop button")}})},
      {"vendor_code", CanonicalValue("C1")}});
  EXPECT_FALSE(observe(ComponentStates("robot", "enabled")));
  EXPECT_TRUE(observe(ComponentStates("robot", "prepared", CanonicalValue(nullptr), stop)));
  EXPECT_FALSE(observe(ComponentStates("robot", "prepared", CanonicalValue(nullptr), stop)));
  const auto raised = core.AlarmSnapshot();
  ASSERT_NE(AlarmFor(raised, kAlarm), nullptr);
  EXPECT_EQ(Text(*AlarmFor(raised, kAlarm), "lifecycle_state"), "active_unacknowledged");
  const auto &details = Member(*AlarmFor(raised, kAlarm), "details");
  EXPECT_EQ(Text(details, "vendor_code"), "C1");
  EXPECT_EQ(Text(Member(details, "external_text"), "text"), "Emergency stop button");
  EXPECT_TRUE(observe(ComponentStates("robot", "prepared")));
  EXPECT_FALSE(observe(ComponentStates("robot", "enabled")));
  const auto returned = core.AlarmSnapshot();
  EXPECT_EQ(Text(*AlarmFor(returned, kAlarm), "lifecycle_state"), "returned_unacknowledged");
  // An unknown member of the stop is refused, as a fault's is.
  auto unknown = stop.as_object();
  unknown.emplace_back("since_ns", CanonicalValue(1.0));
  EXPECT_THROW(static_cast<void>(observe(ComponentStates(
                   "robot", "prepared", CanonicalValue(nullptr), CanonicalValue(unknown)))),
               OperatorAlarmError);
}

// The latch rows are History events of no operation: a warning while latched,
// information once cleared, and no alarm of their own.
TEST(HeadlessApiCore, TheCellLatchRowsAreHistoryEventsWithoutAnAlarm) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto row = [](const bool latched, CanonicalValue duration) {
    return CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue("manyforge.cell_latch_changed.v1")},
        {"causes", CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                       {"code", CanonicalValue("estop")},
                       {"component_id", CanonicalValue("robot")},
                       {"kind", CanonicalValue("stop")}})})},
        {"duration_ns", std::move(duration)},
        {"latched", CanonicalValue(latched)}});
  };
  const auto ingest = [&](const std::uint64_t sequence, const CanonicalValue &payload) {
    return Text(core.IngestOperationEvent(
                    sequence, "cell_latch_changed", std::nullopt, std::nullopt, std::nullopt, 5,
                    1797328800000000001LL, payload,
                    content_identity::sha256_digest(content_identity::canonical_json(payload))),
                "status");
  };
  EXPECT_EQ(ingest(1U, row(true, CanonicalValue(nullptr))), "ingested");
  EXPECT_EQ(ingest(2U, row(false, CanonicalValue(4.0))), "ingested");
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  // The duration belongs to the cleared row only.
  EXPECT_THROW(static_cast<void>(ingest(3U, row(true, CanonicalValue(4.0)))), OperatorAlarmError);
}

// Only an enabled component that goes offline unasked and without a fault is
// alarmed; one that flaps stays one occurrence until it was back for 10 s.
TEST(HeadlessApiCore, AnUnexpectedOfflineIsOneAlarmHoweverItFlaps) {
  constexpr auto kAlarm = "manyforge.runtime.component_offline";
  TemporaryDirectory directory;
  auto now_ns = std::make_shared<std::atomic<std::int64_t>>(1000);
  HeadlessApiCore core(Config(directory, "api.epoch.1"),
                       HeadlessApiCoreClocks{[] { return std::int64_t{1796688000000000000LL}; },
                                             [now_ns] { return now_ns->load(); }});
  const auto observe = [&](const char *lifecycle, const char *reason = nullptr) {
    return Changed(core.ObserveComponentFaults(
        ComponentFaults(),
        ComponentStates("robot", lifecycle,
                        reason ? CanonicalValue(reason) : CanonicalValue(nullptr))));
  };
  // Asked for, or never enabled: no alarm.
  EXPECT_FALSE(observe("offline", "controller_manager_unavailable"));
  EXPECT_FALSE(observe("enabled"));
  EXPECT_FALSE(observe("offline", "shutdown_by_operator"));
  EXPECT_FALSE(observe("enabled"));
  EXPECT_FALSE(observe("offline", "component_rebooting"));
  EXPECT_FALSE(observe("enabled"));
  EXPECT_FALSE(observe("offline", "simulator_unreachable"));
  EXPECT_EQ(AlarmFor(core.AlarmSnapshot(), kAlarm), nullptr);

  EXPECT_FALSE(observe("enabled"));
  EXPECT_TRUE(observe("offline", "controller_manager_unavailable"));
  for (int flap = 0; flap < 20; ++flap) {
    now_ns->fetch_add(1'000'000'000);
    EXPECT_FALSE(observe("enabled"));
    now_ns->fetch_add(1'000'000'000);
    EXPECT_FALSE(observe("offline", "controller_manager_unavailable"));
  }
  const auto raised = core.AlarmSnapshot();
  ASSERT_NE(AlarmFor(raised, kAlarm), nullptr);
  EXPECT_EQ(Text(*AlarmFor(raised, kAlarm), "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Text(Member(*AlarmFor(raised, kAlarm), "details"), "offline_reason"),
            "controller_manager_unavailable");
  EXPECT_FALSE(observe("enabled"));
  now_ns->fetch_add(kComponentBackOnlineNs);
  // No new state is needed: the periodic refresh returns it.
  static_cast<void>(core.RefreshAlarmSources());
  EXPECT_EQ(Text(*AlarmFor(core.AlarmSnapshot(), kAlarm), "lifecycle_state"),
            "returned_unacknowledged");
}

// An alarm list full of other alarms refuses the raise: the same offline is
// submitted again and raised once there is room, for an e-stop alike.
TEST(HeadlessApiCore, ARefusedOfflineOrEstopRaiseIsSubmittedAgain) {
  constexpr auto kOffline = "manyforge.runtime.component_offline";
  constexpr auto kEstop = "manyforge.runtime.component_estop";
  TemporaryDirectory directory;
  // Room for every record of the filled list: a lost one raises the
  // missing-records alarm, which takes a place this test frees.
  auto config = Config(directory, "api.epoch.1");
  config.historian_queue_capacity = kDefaultHistorianQueueCapacity;
  HeadlessApiCore core(std::move(config), Clocks());
  const CanonicalValue stop(CanonicalValue::Object{{"code", CanonicalValue("estop")}});
  // E-stops of other components fill the alarm list; "last" no longer fits.
  const auto observe = [&](const char *lifecycle, const char *reason) {
    auto states = ComponentStates("robot", lifecycle,
                                  reason ? CanonicalValue(reason) : CanonicalValue(nullptr))
                      .as_array();
    const auto add = [&](const std::string &component) {
      states.push_back(ComponentStates(component.c_str(), "prepared", CanonicalValue(nullptr), stop)
                           .as_array()
                           .front());
    };
    for (std::size_t index = 0U; index < kMaximumLiveAlarmCapacity; ++index)
      add("filler." + std::to_string(index));
    add("last");
    static_cast<void>(core.ObserveComponentFaults(ComponentFaults(),
                                                  CanonicalValue(std::move(states))));
  };
  const auto alarm_of = [&](const std::string &definition, const std::string &component) {
    const auto snapshot = core.AlarmSnapshot(std::nullopt);
    for (const auto &alarm : Array(snapshot, "alarms"))
      if (Text(alarm, "definition_id") == definition &&
          content_identity::canonical_json(Member(alarm, "subject")).find('"' + component + '"') !=
              std::string::npos)
        return std::optional<CanonicalValue>(alarm);
    return std::optional<CanonicalValue>();
  };
  observe("enabled", nullptr);
  observe("offline", "controller_manager_unavailable");
  EXPECT_FALSE(alarm_of(kOffline, "robot"));
  EXPECT_FALSE(alarm_of(kEstop, "last"));

  // Two e-stops end and are acknowledged: room for both.
  const auto end_and_acknowledge = [&] {
    static_cast<void>(core.ObserveComponentFaults(
        ComponentFaults(), ComponentStates("robot", "offline",
                                           CanonicalValue("controller_manager_unavailable"))));
    for (const auto *component : {"filler.0", "filler.1"}) {
      const auto alarm = alarm_of(kEstop, component);
      ASSERT_TRUE(alarm);
      EXPECT_EQ(Text(*alarm, "lifecycle_state"), "returned_unacknowledged");
      static_cast<void>(core.AcknowledgeAlarm(
          Text(*alarm, "condition_id"), Text(*alarm, "activation_id"),
          Unsigned(*alarm, "record_revision"), Caller(), std::nullopt, true));
    }
  };
  end_and_acknowledge();
  EXPECT_FALSE(alarm_of(kOffline, "robot"));
  auto states = ComponentStates("robot", "offline",
                                CanonicalValue("controller_manager_unavailable")).as_array();
  states.push_back(
      ComponentStates("last", "prepared", CanonicalValue(nullptr), stop).as_array().front());
  static_cast<void>(core.ObserveComponentFaults(ComponentFaults(),
                                                CanonicalValue(std::move(states))));
  EXPECT_TRUE(alarm_of(kOffline, "robot"));
  EXPECT_TRUE(alarm_of(kEstop, "last"));
}

// The fault's own typed details reach the alarm.
TEST(HeadlessApiCore, AComponentFaultAlarmKeepsTheFaultsDetails) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  auto entry = ComponentFaultEntry("robot", "fault_process_exited");
  auto fault = Member(entry, "fault").as_object();
  fault.emplace_back("details", CanonicalValue(CanonicalValue::Object{
                                    {"core_dumped", CanonicalValue(true)},
                                    {"pid", CanonicalValue(42.0)}}));
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(
      ComponentFaults({WithField(entry, "fault", CanonicalValue(std::move(fault)))}))));
  const auto listed = ComponentFaultAlarms(core, "robot");
  ASSERT_EQ(listed.size(), 1U);
  const auto &details = Member(Member(listed.front(), "details"), "fault_details");
  EXPECT_EQ(Member(details, "pid").as_number(), 42.0);
  EXPECT_TRUE(Member(details, "core_dumped").as_bool());
}

// The launcher's own facts on the v5 report: each may be there or not.
TEST(HeadlessApiCore, APreviousSessionReportCarriesTheLaunchersFacts) {
  auto fields = Version4PreviousSessionReport(CanonicalValue(nullptr)).as_object();
  for (auto &[name, value] : fields) {
    if (name == "schema_version") value = CanonicalValue("manyforge.workbench_previous_session.v5");
    if (name == "journal_families")
      value = CanonicalValue(CanonicalValue::Array{CanonicalValue("manager"),
                                                   CanonicalValue("kernel_operation")});
  }
  const auto stored = [&](CanonicalValue::Object extra) {
    TemporaryDirectory store;
    HeadlessApiCore core(Config(store, "api.epoch.1"), Clocks());
    auto report = fields;
    for (auto &member : extra) report.push_back(std::move(member));
    return Text(core.AppendWorkbenchPreviousSessionReport(CanonicalValue(std::move(report))),
                "status");
  };
  const CanonicalValue killed(CanonicalValue::Object{{"exit_status", CanonicalValue(nullptr)},
                                                     {"signal", CanonicalValue(9.0)}});
  const CanonicalValue failure(CanonicalValue::Object{
      {"code", CanonicalValue("disk_space_below_floor")},
      {"external_text", CanonicalValue(CanonicalValue::Object{
                            {"cut", CanonicalValue(false)}, {"text", CanonicalValue("full")}})}});
  const CanonicalValue removed(CanonicalValue::Object{
      {"count", CanonicalValue(3.0)},
      {"items", CanonicalValue(CanonicalValue::Array{CanonicalValue("previous-runs/a")})}});
  EXPECT_EQ(stored({}), "stored");
  EXPECT_EQ(stored({{"manager_exit", killed}}), "stored");
  EXPECT_EQ(stored({{"manager_exit", killed}, {"launch_failure", failure},
                    {"removed_files", removed}}),
            "stored");
  EXPECT_THROW(static_cast<void>(stored({{"other", killed}})), OperatorAlarmError);
  EXPECT_THROW(static_cast<void>(stored({{"manager_exit", removed}})), OperatorAlarmError);
}

TEST(HeadlessApiCore, DataExchangePeerConditionsFollowComponentSnapshotsAcrossDeployments) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed status(core);
  const auto manager = ManagerPayload();
  const auto observe = [&](const char *lifecycle, const char *reason = nullptr) {
    return Changed(core.ObserveComponentFaults(
        ComponentFaults(), CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
            {"component_id", CanonicalValue("inspection")}, {"lifecycle", CanonicalValue(lifecycle)},
            {"reason", reason ? CanonicalValue(reason) : CanonicalValue(nullptr)}})})));
  };
  EXPECT_FALSE(observe("offline"));
  EXPECT_TRUE(observe("offline", "data_exchange_peer_lost"));
  status.Section("manager", manager);
  EXPECT_FALSE(observe("offline", "data_exchange_peer_lost"));
  EXPECT_TRUE(observe("offline", "data_exchange_description_incompatible"));
  EXPECT_FALSE(observe("offline"));
  const auto active = core.AlarmSnapshot();
  for (const auto definition : {"manyforge.runtime.data_exchange_peer_lost",
                                 "manyforge.runtime.data_exchange_description_incompatible"}) {
    const auto *alarm = AlarmFor(active, definition);
    ASSERT_NE(alarm, nullptr);
    EXPECT_EQ(Text(*alarm, "lifecycle_state"), "active_unacknowledged");
  }
  status.Section("manager", WithField(manager, "active",
      WithField(Member(manager, "active"), "graph_revision",
                CanonicalValue("sha256:" + std::string(64U, 'a')))));
  EXPECT_TRUE(observe("not_prepared"));
  EXPECT_FALSE(observe("enabled"));
  const auto returned = core.AlarmSnapshot();
  for (const auto definition : {"manyforge.runtime.data_exchange_peer_lost",
                                 "manyforge.runtime.data_exchange_description_incompatible"}) {
    const auto *alarm = AlarmFor(returned, definition);
    ASSERT_NE(alarm, nullptr);
    EXPECT_EQ(Text(*alarm, "lifecycle_state"), "returned_unacknowledged");
  }
  EXPECT_TRUE(observe("offline", "data_exchange_peer_lost"));
  EXPECT_FALSE(Changed(core.ObserveComponentFaults(ComponentFaults())));
  const CanonicalValue empty_states(CanonicalValue::Array{});
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults(), empty_states)));
  EXPECT_FALSE(Changed(core.ObserveComponentFaults(ComponentFaults(), empty_states)));
  const auto absent = core.AlarmSnapshot();
  for (const auto &alarm : Array(absent, "alarms"))
    EXPECT_EQ(Text(alarm, "lifecycle_state"), "returned_unacknowledged");
}

TEST(HeadlessApiCore, FailedDataExchangesAreDistinctReturnedOccurrencesWithEvidence) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  core::SqliteOperationJournal journal(directory.path() / "data-exchange.sqlite3",
      core::CellId(std::string(kCellId)), 8U);
  ASSERT_TRUE(journal.BeginStart(core::ApplicationStartId{0x3f9a0000000000a1ULL}, 0, 8U).ok());
  core::JournalDataExchangeCompleted exchange;
  exchange.component = "inspection";
  exchange.operation = "inspect";
  exchange.outcome = core::DataExchangeOutcome::kEffectUnknown;
  exchange.alarm_priority = core::DataExchangeAlarmPriority::kMedium;
  exchange.error = core::MakeError("data_exchange_adapter_error", link::ErrorDetailsDataExchangeT{});
  exchange.occurred_at_ns = 100;
  std::array records{core::JournalRecord{exchange, "test"}, core::JournalRecord{exchange, "test"}};
  records[0].sequence = 1U;
  records[1].sequence = 2U;
  ASSERT_TRUE(journal.WriteBatch(records, 0U).failures.empty());
  const auto page = journal.ReadOperationalEvents(0U);
  ASSERT_TRUE(page.ok());
  ASSERT_EQ(page.value().events.size(), 2U);
  const auto ingest = [&](const core::OperationJournalEventDTO &event) {
    return core.IngestOperationEvent(
        event.sequence, event.record_kind, std::nullopt, std::nullopt, std::nullopt,
        event.occurred_at_ns, event.occurred_at_utc_ns,
        content_identity::parse_canonical_json(event.payload_json), event.payload_digest);
  };
  std::set<std::string> events;
  for (const auto &event : page.value().events) {
    const auto ingested = ingest(event);
    ASSERT_EQ(Text(ingested, "status"), "ingested");
    events.insert(Text(ingested, "event_id"));
  }
  EXPECT_EQ(Text(ingest(page.value().events.back()), "status"), "already_ingested");
  const auto snapshot = core.AlarmSnapshot();
  ASSERT_EQ(Array(snapshot, "alarms").size(), 2U);
  for (const auto &alarm : Array(snapshot, "alarms")) {
    EXPECT_EQ(Text(alarm, "definition_id"), "manyforge.runtime.data_exchange_medium");
    EXPECT_EQ(Text(alarm, "lifecycle_state"), "returned_unacknowledged");
    EXPECT_EQ(Unsigned(alarm, "occurrence_count"), 1U);
    const auto &evidence = Array(alarm, "evidence_refs");
    ASSERT_EQ(evidence.size(), 1U);
    EXPECT_EQ(events.erase(evidence.front().as_string()), 1U);
  }
  EXPECT_TRUE(events.empty());
}

// OD-248 (2): one alarm per component; a changed code while the fault lasts
// returns the earlier occurrence and raises a new one at once.
TEST(HeadlessApiCore, ComponentFaultCodeChangeReturnsTheEarlierOccurrenceAndRaisesANewOne) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ASSERT_TRUE(Changed(core.ObserveComponentFaults(
      ComponentFaults({ComponentFaultEntry("robot", "fault_stream_stale")}))));
  const auto first = ComponentFaultAlarms(core, "robot");
  ASSERT_EQ(first.size(), 1U);
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults(
      {ComponentFaultEntry("robot", "fault_communication", "Lost")}))));
  const auto second = ComponentFaultAlarms(core, "robot");
  ASSERT_EQ(second.size(), 1U); // the list shows the new occurrence
  EXPECT_EQ(Text(second.front(), "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Text(second.front(), "condition_id"), Text(first.front(), "condition_id"));
  EXPECT_NE(Text(second.front(), "activation_id"), Text(first.front(), "activation_id"));
  EXPECT_EQ(Text(Member(Member(second.front(), "details"), "failure"), "code"),
            "fault_communication");
  // The earlier occurrence is in History: raised and returned.
  const auto rows = ComponentFaultHistory(core, 3U);
  ASSERT_EQ(rows.size(), 3U);
  EXPECT_EQ(Text(rows[0], "event_type"), "operator_alarm_activated");
  EXPECT_EQ(Text(rows[1], "event_type"), "operator_alarm_returned");
  EXPECT_EQ(Text(Member(rows[1], "payload"), "activation_id"),
            Text(first.front(), "activation_id"));
  EXPECT_EQ(Text(rows[2], "event_type"), "operator_alarm_activated");
  EXPECT_EQ(Text(Member(rows[2], "payload"), "activation_id"),
            Text(second.front(), "activation_id"));
  // The same new code again submits nothing.
  EXPECT_FALSE(Changed(core.ObserveComponentFaults(ComponentFaults(
      {ComponentFaultEntry("robot", "fault_communication", "Lost")}))));
}

TEST(HeadlessApiCore, ComponentFaultAlarmsArePerComponentAndSurviveTheComponentsRemoval) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  // A shared transport stall shows on two components: two alarms.
  ASSERT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults(
      {ComponentFaultEntry("robot", "component_owner_stalled"),
       ComponentFaultEntry("gripper", "component_owner_stalled")}))));
  const auto robot = ComponentFaultAlarms(core, "robot");
  const auto gripper = ComponentFaultAlarms(core, "gripper");
  ASSERT_EQ(robot.size(), 1U);
  ASSERT_EQ(gripper.size(), 1U);
  EXPECT_NE(Text(robot.front(), "condition_id"), Text(gripper.front(), "condition_id"));
  // The stall ends on the robot; the gripper is removed by an Apply.
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults())));
  for (const auto *component : {"robot", "gripper"}) {
    const auto listed = ComponentFaultAlarms(core, component);
    ASSERT_EQ(listed.size(), 1U);
    EXPECT_EQ(Text(listed.front(), "lifecycle_state"), "returned_unacknowledged");
    static_cast<void>(core.AcknowledgeAlarm(
        Text(listed.front(), "condition_id"), Text(listed.front(), "activation_id"),
        Unsigned(listed.front(), "record_revision"), Caller(component),
        std::nullopt, true));
    EXPECT_TRUE(ComponentFaultAlarms(core, component).empty());
  }
}

TEST(HeadlessApiCore, ComponentFaultAlarmKeepsTheOwnerReconciledAndGatesNothing) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishHealthySources(manager_status, "open");
  static_cast<void>(core.RuntimeSnapshot());
  static_cast<void>(ObserveOperationTable(core, {}));
  ASSERT_TRUE(std::get<bool>(Member(core.AlarmSnapshot(), "reconciled").storage()));
  const auto before = core.OperatorAlarmMotionAttention();
  ASSERT_TRUE(Changed(core.ObserveComponentFaults(
      ComponentFaults({ComponentFaultEntry("robot", "fault_drive")}))));
  EXPECT_TRUE(std::get<bool>(Member(core.AlarmSnapshot(), "reconciled").storage()));
  const auto after = core.OperatorAlarmMotionAttention();
  EXPECT_TRUE(std::get<bool>(Member(after, "reconciled").storage()));
  EXPECT_EQ(content_identity::canonical_json(Member(after, "members")),
            content_identity::canonical_json(Member(before, "members")));
  EXPECT_TRUE(Changed(core.ObserveComponentFaults(ComponentFaults())));
  EXPECT_TRUE(std::get<bool>(Member(core.AlarmSnapshot(), "reconciled").storage()));
}

TEST(HeadlessApiCore, ComponentFaultStillPresentAfterARestartIsANewOccurrence) {
  TemporaryDirectory directory;
  const auto faults = ComponentFaults({ComponentFaultEntry("robot", "fault_vendor")});
  std::string first_activation;
  {
    HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
    ASSERT_TRUE(Changed(core.ObserveComponentFaults(faults)));
    first_activation = Text(ComponentFaultAlarms(core, "robot").front(), "activation_id");
    core.Shutdown();
  }
  HeadlessApiCore core(Config(directory, "api.epoch.2"), Clocks());
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  ASSERT_TRUE(Changed(core.ObserveComponentFaults(faults)));
  const auto listed = ComponentFaultAlarms(core, "robot");
  ASSERT_EQ(listed.size(), 1U);
  EXPECT_EQ(Text(listed.front(), "lifecycle_state"), "active_unacknowledged");
  EXPECT_NE(Text(listed.front(), "activation_id"), first_activation);
}

TEST(HeadlessApiCore, ComponentFaultListIsValidatedBeforeAnyAlarmMutation) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto good = ComponentFaultEntry("robot", "fault_drive");
  auto with_time = Member(good, "fault").as_object();
  with_time.emplace_back("since_ns", CanonicalValue(5.0));
  const std::vector<CanonicalValue> invalid{
      CanonicalValue(CanonicalValue::Object{}),
      ComponentFaults({good, ComponentFaultEntry("gripper", "fault_unknown")}),
      ComponentFaults({good, ComponentFaultEntry("robot", "fault_vendor")}),
      ComponentFaults({good, WithField(ComponentFaultEntry("gripper", "fault_vendor"),
                                       "fault", CanonicalValue(std::move(with_time)))}),
      ComponentFaults({good, ComponentFaultEntry("", "fault_vendor")}),
  };
  for (const auto &faults : invalid) {
    try {
      static_cast<void>(core.ObserveComponentFaults(faults));
      FAIL() << "an invalid component fault list was accepted";
    } catch (const OperatorAlarmError &error) {
      EXPECT_EQ(error.code(), "headless_component_fault_invalid");
    }
  }
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
}

// OD-215: the disk check's alarm gates motion on the cell exactly while it is
// active, tells the Kernel's projection so (manual moves and a Reset's move
// back are then refused too), needs no acknowledgement and clears by itself.
// OD-529: the Manager section's `fault` raises the Manager's alarm once; a
// repeat of the same value changes nothing.
TEST(HeadlessApiCore, ManagerFaultRaisesItsAlarmOnce) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed status(core);
  status.Section("manager", ManagerPayload());
  EXPECT_EQ(AlarmFor(core.AlarmSnapshot(), "manyforge.runtime.manager_descriptors_exhausted"),
            nullptr);
  auto object = ManagerPayload().as_object();
  object.emplace_back(
      "fault", core::ErrorCanonicalValue(core::MakeError(
                   "manager_descriptors_exhausted", core::ErrorReason::process_descriptor_limit)));
  const CanonicalValue faulted(std::move(object));
  status.Section("manager", faulted);
  const auto raised = core.AlarmSnapshot();
  const auto *alarm = AlarmFor(raised, "manyforge.runtime.manager_descriptors_exhausted");
  ASSERT_NE(alarm, nullptr);
  EXPECT_EQ(Text(*alarm, "lifecycle_state"), "active_unacknowledged");
  const auto &failure = Member(Member(*alarm, "details"), "failure");
  EXPECT_EQ(Text(failure, "code"), "manager_descriptors_exhausted");
  EXPECT_EQ(Text(failure, "reason"), "process_descriptor_limit");
  // The same fault again (a later Manager value carries it on): no second
  // activation.
  status.Section("manager", faulted);
  EXPECT_EQ(Array(core.AlarmSnapshot(), "alarms").size(), Array(raised, "alarms").size());
  EXPECT_EQ(Text(*AlarmFor(core.AlarmSnapshot(),
                           "manyforge.runtime.manager_descriptors_exhausted"),
                 "activation_id"),
            Text(*alarm, "activation_id"));
}

// A silent Program engine: raised once while its fault lasts, returned when a
// Reset ended it, raised again by the next silence.
TEST(HeadlessApiCore, ASilentProgramEngineRaisesAndReturnsItsAlarm) {
  constexpr auto kAlarm = "manyforge.runtime.program_engine_silent";
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed status(core);
  auto object = ManagerPayload().as_object();
  auto error = core::MakeError("program_engine_silent", core::ErrorReason::silent);
  error.producer = "manager";
  object.emplace_back("fault", core::ErrorCanonicalValue(error));
  const CanonicalValue silent(std::move(object));
  status.Section("manager", ManagerPayload());
  EXPECT_EQ(AlarmFor(core.AlarmSnapshot(), kAlarm), nullptr);
  status.Section("manager", silent);
  const auto raised = core.AlarmSnapshot();
  ASSERT_NE(AlarmFor(raised, kAlarm), nullptr);
  EXPECT_EQ(Text(*AlarmFor(raised, kAlarm), "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Text(Member(Member(*AlarmFor(raised, kAlarm), "details"), "failure"), "code"),
            "program_engine_silent");
  status.Section("manager", silent);
  EXPECT_EQ(Unsigned(core.AlarmSnapshot(), "generation"), Unsigned(raised, "generation"));
  status.Section("manager", ManagerPayload());
  const auto returned = core.AlarmSnapshot();
  ASSERT_NE(AlarmFor(returned, kAlarm), nullptr);
  EXPECT_EQ(Text(*AlarmFor(returned, kAlarm), "lifecycle_state"), "returned_unacknowledged");
}

TEST(HeadlessApiCore, DiskConditionAlarmGatesMotionWhileActiveAndClearsByItself) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto changed = [](const CanonicalValue &result) {
    return std::get<bool>(Member(result, "changed").storage());
  };
  const auto signals = core.HistoryDiskSignals();
  EXPECT_FALSE(std::get<bool>(Member(signals, "queue_full").storage()));
  EXPECT_FALSE(std::get<bool>(Member(signals, "storage_full").storage()));
  const std::string headline =
      "Disk nearly full: 4 GB free on the disk that holds /state/current. "
      "ManyForge stops below 10 GB. Free at least 7 GB on that disk.";
  const CanonicalValue details(CanonicalValue::Object{
      {"cause", CanonicalValue("below_floor")},
      {"path", CanonicalValue("/state/current")},
      {"free_bytes", CanonicalValue(4000000000.0)},
      {"floor_bytes", CanonicalValue(10000000000.0)},
      {"margin_bytes", CanonicalValue(1000000000.0)},
      {"writer", CanonicalValue(nullptr)},
      {"failure", CanonicalValue(CanonicalValue::Object{
                      {"message", CanonicalValue(headline)}})}});
  const auto condition = [](const bool active, CanonicalValue facts) {
    return CanonicalValue(CanonicalValue::Object{
        {"active", CanonicalValue(active)}, {"details", std::move(facts)}});
  };
  EXPECT_TRUE(changed(core.ObserveDiskRecordsCondition(condition(true, details))));
  // Unchanged: not resubmitted, no second activation.
  EXPECT_FALSE(changed(core.ObserveDiskRecordsCondition(condition(true, details))));
  const auto raised = core.AlarmSnapshot();
  const auto *alarm = AlarmFor(raised, "manyforge.runtime.disk_cannot_keep_records");
  ASSERT_NE(alarm, nullptr);
  EXPECT_EQ(Text(*alarm, "lifecycle_state"), "active_acknowledged");
  EXPECT_FALSE(std::get<bool>(Member(*alarm, "acknowledgement_required").storage()));
  EXPECT_TRUE(std::get<bool>(Member(*alarm, "requires_motion_attention").storage()));
  EXPECT_EQ(Text(Member(Member(*alarm, "details"), "failure"), "message"), headline);
  const auto gated = core.OperatorAlarmMotionAttention();
  EXPECT_TRUE(std::get<bool>(Member(gated, "disk_cannot_keep_records").storage()));
  EXPECT_EQ(Array(gated, "members").size(), 1U);

  // It clears by itself; nothing else is changed.
  EXPECT_TRUE(changed(core.ObserveDiskRecordsCondition(
      condition(false, CanonicalValue(CanonicalValue::Object{})))));
  const auto cleared = core.AlarmSnapshot();
  EXPECT_EQ(AlarmFor(cleared, "manyforge.runtime.disk_cannot_keep_records"), nullptr);
  const auto open = core.OperatorAlarmMotionAttention();
  EXPECT_FALSE(std::get<bool>(Member(open, "disk_cannot_keep_records").storage()));
  EXPECT_TRUE(Array(open, "members").empty());

  // A malformed condition is refused before any alarm mutation.
  EXPECT_THROW(static_cast<void>(core.ObserveDiskRecordsCondition(
                   condition(true, CanonicalValue(CanonicalValue::Object{})))),
               OperatorAlarmError);

  // The journal's "queue full" level reaches the disk check, not the
  // journal alarm's facts: a change of it alone changes no alarm.
  auto faults = RuntimeFaultSnapshot(false, true);
  faults = WithField(faults, "operation_journal_write_fault",
                     WithField(Member(faults, "operation_journal_write_fault"),
                               "queue_full", CanonicalValue(true)));
  EXPECT_TRUE(changed(core.ObserveRuntimeFaultConditions(faults)));
  const auto lost = core.AlarmSnapshot();
  const auto *journal =
      AlarmFor(lost, "manyforge.runtime.operation_journal_write_fault");
  ASSERT_NE(journal, nullptr);
  EXPECT_EQ(Member(*journal, "details").find_object_member("queue_full"), nullptr);
  EXPECT_FALSE(changed(core.ObserveRuntimeFaultConditions(RuntimeFaultSnapshot(false, true))));
}

TEST(HeadlessApiCore,
     RuntimeFaultSnapshotValidatesBothFactsBeforeAnyAlarmMutation) {
  for (const auto scenario : {0, 1, 2, 3, 4}) {
    SCOPED_TRACE(scenario);
    TemporaryDirectory directory;
    HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
    auto fields = RuntimeFaultSnapshot(true, true).as_object();
    for (auto &[kind, fact] : fields) {
      if (kind != "program_runner_loss")
        continue;
      auto members = fact.as_object();
      for (auto &[name, value] : members) {
        if (scenario == 0 && name == "established_cycle") {
          // Run numbers are integers (contract 1.5); text is refused.
          auto cycle = value.as_object();
          for (auto &[key, field] : cycle)
            if (key == "program_run_id")
              field = CanonicalValue("run.1");
          value = CanonicalValue(std::move(cycle));
        }
        if (scenario == 1 && name == "failure_predicate")
          value = CanonicalValue("provider_unavailable");
        // Anything but a typed error is refused.
        if (scenario == 2 && name == "error")
          value = CanonicalValue(std::string(1025U, 'x'));
        if (scenario == 3 && name == "established_cycle") {
          auto cycle = value.as_object();
          for (auto &[key, field] : cycle)
            if (key == "state")
              field = CanonicalValue("idle_after_reset");
          value = CanonicalValue(std::move(cycle));
        }
      }
      if (scenario == 4)
        members.emplace_back("unexpected", CanonicalValue(true));
      fact = CanonicalValue(std::move(members));
    }
    EXPECT_THROW(static_cast<void>(core.ObserveRuntimeFaultConditions(
                     CanonicalValue(std::move(fields)))),
                 std::exception);
    const auto snapshot = core.AlarmSnapshot();
    EXPECT_EQ(AlarmFor(snapshot, "manyforge.runtime.program_runner_loss"),
              nullptr);
    EXPECT_EQ(
        AlarmFor(snapshot, "manyforge.runtime.operation_journal_write_fault"),
        nullptr);
  }
}

TEST(HeadlessApiCore,
     RuntimeFaultMaximumValidEscapedIdentitiesReachTheAlarmOwnerUnchanged) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  // Each bounded field at the largest value ObserveRuntimeFaultConditions
  // accepts (src/headless_api_core.cpp). C0 is valid NFC text and needs six
  // JSON bytes per source byte, so text fields are filled with it.
  constexpr std::size_t kWriteKindBytes = 64U;          // :1154
  constexpr std::size_t kMessageBytes = 1024U;          // :1163 and :1198
  constexpr std::size_t kNodeInstanceBytes = 128U;      // :1179
  constexpr std::size_t kReasonCodeBytes = 128U;        // :1185
  constexpr std::size_t kApplicationStartBytes = 16U;   // :1190
  constexpr std::size_t kRequestKeyBytes = 32U;         // :1172 (IsRequestKeyText, exact)
  // The predicate is one of four names (the 128-byte text bound is not
  // reachable); program_runner_fault carries the Runner's own error.
  const std::string fault_predicate = "program_runner_fault";
  // :1209: the longest accepted established state ("starting"/"stopping").
  const std::string longest_state = "starting";
  // Counters (:1170, :1175, :1180, :1186, :1204-1206) up to the I-JSON safe
  // integer, 16 JSON bytes.
  const CanonicalValue maximum_number(9007199254740991.0);
  constexpr std::size_t kCounterBytes = 16U;
  const auto escaped = [](std::size_t bytes) { return std::string(bytes, '\x01'); };
  const std::string message = escaped(kMessageBytes);
  // Each typed error carries the largest external text (OD-518 C-5).
  const auto with_text = [&](const CanonicalValue &error) {
    return JournalField(error, "external_text",
                        CanonicalValue(CanonicalValue::Object{
                            {"text", CanonicalValue(message)},
                            {"cut", CanonicalValue(true)}}));
  };
  ASSERT_EQ(std::string_view(kFaultRequestKey).size(), kRequestKeyBytes);
  auto fields = RuntimeFaultSnapshot(true, true, true).as_object();
  for (auto &[kind, fact] : fields) {
    auto members = fact.as_object();
    for (auto &[key, value] : members) {
      if (kind == "operation_journal_write_fault") {
        if (key == "program_run_id" || key == "operation_id" ||
            key == "operation_revision")
          value = maximum_number;
        if (key == "write_kind")
          value = CanonicalValue(escaped(kWriteKindBytes));
        if (key == "execution_scope")
          value = CanonicalValue(CanonicalValue::Object{
              {"node_instance_id", CanonicalValue(escaped(kNodeInstanceBytes))},
              {"node_attempt_id", maximum_number}});
        if (key == "error")
          value = with_text(TypedErrorValue("operation_journal_storage_failure"));
      } else if (kind == "kernel_internal_fault") {
        if (key == "reason")
          value = CanonicalValue(escaped(kReasonCodeBytes));
        if (key == "later_count")
          value = maximum_number;
      } else {
        if (key == "error")
          value = with_text(TypedErrorValue("program_bbkey_publication_failed"));
        if (key == "application_start_id")
          value = CanonicalValue(escaped(kApplicationStartBytes));
        if (key == "failure_predicate")
          value = CanonicalValue(fault_predicate);
        if (key == "established_cycle") {
          auto cycle = value.as_object();
          for (auto &[name, item] : cycle) {
            if (name == "program_run_id" || name == "cycle_generation" ||
                name == "cycle_claim_generation")
              item = maximum_number;
            if (name == "state")
              item = CanonicalValue(longest_state);
          }
          value = CanonicalValue(std::move(cycle));
        }
      }
    }
    fact = CanonicalValue(std::move(members));
  }
  const CanonicalValue maximum(std::move(fields));
  // The bounded values alone, at their maxima (quotes included): the whole
  // snapshot (closed shapes add only their fixed keys and punctuation) is at
  // least this large.
  const auto text_bytes = [](std::size_t source_bytes) { return 6U * source_bytes + 2U; };
  const std::size_t maxima_bytes =
      text_bytes(kWriteKindBytes) + 2U * text_bytes(kMessageBytes) + text_bytes(kNodeInstanceBytes) +
      text_bytes(kReasonCodeBytes) + text_bytes(kApplicationStartBytes) +
      (kRequestKeyBytes + 2U) + (fault_predicate.size() + 2U) +
      (longest_state.size() + 2U) +
      // journal: operation_id, operation_revision, program_run_id,
      // node_attempt_id; internal: later_count; cycle: three counters.
      8U * kCounterBytes;
  const auto maximum_size = content_identity::canonical_json(maximum).size();
  EXPECT_GE(maximum_size, maxima_bytes);
  EXPECT_LE(maximum_size, kMaximumRuntimeFaultSnapshotBytes); // :1141-1143
  ASSERT_TRUE(std::get<bool>(
      Member(core.ObserveRuntimeFaultConditions(maximum),
             "changed")
          .storage()));
  const auto snapshot = core.AlarmSnapshot();
  const auto *fault =
      AlarmFor(snapshot, "manyforge.runtime.operation_journal_write_fault");
  ASSERT_NE(fault, nullptr);
  EXPECT_EQ(Text(*fault, "lifecycle_state"), "active_acknowledged");
  EXPECT_EQ(Member(*fault, "correlations").find_object_member("source_owner_epoch"), nullptr);
  EXPECT_EQ(Unsigned(Member(*fault, "correlations"), "operation_id"),
            9007199254740991U);
  EXPECT_EQ(Text(Member(*fault, "details"), "request_key"), kFaultRequestKey);
  EXPECT_EQ(Unsigned(Member(*fault, "details"), "program_run_id"),
            9007199254740991U);
  EXPECT_EQ(Unsigned(Member(Member(*fault, "correlations"), "execution_scope"),
                     "node_attempt_id"),
            9007199254740991U);
  const auto *runner =
      AlarmFor(snapshot, "manyforge.runtime.program_runner_loss");
  ASSERT_NE(runner, nullptr);
  EXPECT_EQ(Text(*runner, "lifecycle_state"), "active_unacknowledged");
  EXPECT_EQ(Member(*runner, "correlations").find_object_member("source_owner_epoch"), nullptr);
  EXPECT_EQ(Text(Member(Member(Member(*runner, "details"), "cause"), "external_text"), "text"),
            message);
  EXPECT_EQ(Text(Member(*runner, "details"), "application_start_id"),
            escaped(kApplicationStartBytes));
  EXPECT_EQ(Text(Member(*runner, "details"), "failure_predicate"),
            fault_predicate);
  EXPECT_EQ(Text(Member(Member(*runner, "details"), "cause"), "code"),
            "program_bbkey_publication_failed");
  const auto *internal =
      AlarmFor(snapshot, "manyforge.runtime.kernel_internal_fault");
  ASSERT_NE(internal, nullptr);
  EXPECT_EQ(Text(Member(*internal, "details"), "reason_code"),
            escaped(kReasonCodeBytes));
  EXPECT_EQ(Unsigned(Member(*internal, "details"), "later_count"),
            9007199254740991U);
}

CanonicalValue ProgramFailureCondition(const std::string &resource) {
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version",
       CanonicalValue("manyforge.program_failure_condition.v3")},
      {"execution_control_revision", CanonicalValue(2.0)},
      {"program_run_id", CanonicalValue(1.0)},
      {"run_revision", CanonicalValue(4.0)},
      {"state", CanonicalValue("active")},
      {"occurrence",
       CanonicalValue(CanonicalValue::Object{
           {"node_instance_id", CanonicalValue("move")},
           {"node_attempt_id", CanonicalValue(1.0)},
           {"operator_facing_run_revision", CanonicalValue(4.0)}})},
      {"operation", CanonicalValue(CanonicalValue::Object{
                        {"operation_id", CanonicalValue(1.0)},
                        {"operation_revision", CanonicalValue(1.0)}})},
      {"resource_ids",
       CanonicalValue(CanonicalValue::Array{CanonicalValue(resource)})},
      // The run owner's typed error whole (C19).
      {"failure", TypedErrorValue("ik_failed", "native_ik_no_solution")},
      {"resolved_by", CanonicalValue(nullptr)}});
}

// OD-457: the caller of the operator command that released the hold.
CanonicalValue ResolvedBy(const AlarmCallerAttribution &caller) {
  return CanonicalValue(CanonicalValue::Object{
      {"request_key", CanonicalValue(caller.request_key)},
      {"source_label", CanonicalValue(caller.source_label)},
      {"transport", CanonicalValue(caller.transport)},
      {"assurance", CanonicalValue(caller.assurance)},
      {"principal_id", CanonicalValue(*caller.principal_id)},
      {"client_address", CanonicalValue(*caller.client_address)}});
}

// The Program-failure alarm's History rows, oldest first, once `count` are
// written.
std::vector<CanonicalValue> ProgramFailureHistory(HeadlessApiCore &core,
                                                  const std::size_t count) {
  HistorianQuery query;
  query.components = {"manyforge.alarm"};
  std::vector<CanonicalValue> rows;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  do {
    rows.clear();
    const auto page = core.HistoryPage(query);
    for (const auto &stored : Array(page, "events")) {
      const auto &event = Member(stored, "event");
      const auto *definition =
          Member(event, "payload").find_object_member("definition_id");
      if (definition != nullptr && definition->is_string() &&
          definition->as_string() == "manyforge.program.operation_failure")
        rows.insert(rows.begin(), event); // the page is newest first
    }
    if (rows.size() >= count) break;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  return rows;
}

CanonicalValue ProgramFailureState(CanonicalValue value,
                                   const std::string &state,
                                   double control_revision,
                                   double run_revision) {
  value = JournalField(value, "state", CanonicalValue(state));
  value = JournalField(value, "execution_control_revision",
                       CanonicalValue(control_revision));
  return JournalField(value, "run_revision", CanonicalValue(run_revision));
}

// Source currency is projected by the existing source registry. A retained
// record keeps the quality of its last accepted condition update, as in
// DurableOperationFactsDriveHistoryAndAlarmWithoutOwningExecutionState.
void ExpectProgramFailureSourceCurrent(const CanonicalValue &snapshot,
                                      const bool current) {
  const auto &domains = Array(snapshot, "domains");
  const auto motion = std::find_if(
      domains.begin(), domains.end(),
      [](const auto &domain) { return Text(domain, "domain") == "motion"; });
  ASSERT_NE(motion, domains.end());
  EXPECT_EQ(Unsigned(*motion, "source_count"), 1U);
  EXPECT_EQ(Unsigned(*motion, "unknown_source_count"), current ? 0U : 1U);
  EXPECT_EQ(std::get<bool>(Member(*motion, "reconciled").storage()), current);
}

// Live regression: the condition carries the run owner's typed error whole
// (no `message`); the retired {code, message} form is refused under its own
// path `failure`, never as `occurrence`.
TEST(HeadlessApiCore, ProgramFailureConditionCarriesTheTypedErrorWhole) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto old_form = JournalField(
      ProgramFailureCondition(resource), "failure",
      CanonicalValue(CanonicalValue::Object{
          {"code", CanonicalValue("planning_failed")},
          {"message", CanonicalValue("original failure")}}));
  try {
    static_cast<void>(core.ObserveProgramFailureCondition(old_form));
    FAIL() << "the retired {code, message} failure was accepted";
  } catch (const OperatorAlarmError &error) {
    const std::string json = core::ErrorJson(error.error());
    EXPECT_NE(json.find("\"failure\""), std::string::npos) << json;
    EXPECT_EQ(json.find("\"occurrence\""), std::string::npos) << json;
  }
  EXPECT_EQ(Text(core.ObserveProgramFailureCondition(ProgramFailureCondition(resource)),
                 "status"),
            "observed");
  const auto alarm = OnlyAlarm(core.AlarmSnapshot());
  EXPECT_EQ(Text(Member(Member(alarm, "details"), "failure"), "reason"),
            "native_ik_no_solution");
}

TEST(HeadlessApiCore,
     ProgramFailureUsesExactOccurrenceAndAckDoesNotResolveItsCause) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto active = ProgramFailureCondition(resource);
  EXPECT_EQ(Text(core.ObserveProgramFailureCondition(active), "status"),
            "observed");
  const auto first = core.AlarmSnapshot();
  const auto alarm = OnlyAlarm(first);
  EXPECT_THROW(static_cast<void>(core.ObserveProgramFailureCondition(
                   ProgramFailureState(active, "clear", 2, 4))),
               OperatorAlarmError);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  EXPECT_EQ(Text(alarm, "definition_id"),
            "manyforge.program.operation_failure");
  EXPECT_EQ(Text(core.ObserveProgramFailureCondition(active), "status"),
            "duplicate");
  EXPECT_EQ(Unsigned(OnlyAlarm(core.AlarmSnapshot()), "occurrence_count"), 1U);
  static_cast<void>(core.AcknowledgeAlarm(
      Text(alarm, "condition_id"), Text(alarm, "activation_id"),
      Unsigned(alarm, "record_revision"), Caller(), std::nullopt, true));
  const auto acknowledged_alarm = OnlyAlarm(core.AlarmSnapshot());
  EXPECT_EQ(Text(acknowledged_alarm, "lifecycle_state"), "active_acknowledged");
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(active, "unknown", 2, 4)));
  const auto unknown_snapshot = core.AlarmSnapshot();
  ExpectProgramFailureSourceCurrent(unknown_snapshot, false);
  EXPECT_EQ(OnlyAlarm(unknown_snapshot), acknowledged_alarm);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  const auto recovered_snapshot = core.AlarmSnapshot();
  ExpectProgramFailureSourceCurrent(recovered_snapshot, true);
  EXPECT_EQ(OnlyAlarm(recovered_snapshot), acknowledged_alarm);
  // Advancing a failed Run observation keeps the same active occurrence.
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(active, "active", 3, 5)));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "lifecycle_state"),
            "active_acknowledged");
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(active, "clear", 4, 6)));
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  EXPECT_EQ(Text(core.ObserveProgramFailureCondition(active), "status"),
            "stale");
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
}

TEST(HeadlessApiCore,
     ProgramFailureDifferentOccurrenceNeverClearsCurrentFailure) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto active = ProgramFailureCondition(resource);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  auto clear = ProgramFailureState(active, "clear", 3, 5);
  auto other =
      JournalField(clear, "occurrence",
                   JournalField(Member(clear, "occurrence"), "node_attempt_id",
                                CanonicalValue(2.0)));
  static_cast<void>(core.ObserveProgramFailureCondition(other));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "lifecycle_state"),
            "active_unacknowledged");
  static_cast<void>(core.ObserveProgramFailureCondition(clear));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "lifecycle_state"),
            "returned_unacknowledged");
  EXPECT_EQ(Text(core.ObserveProgramFailureCondition(clear), "status"),
            "duplicate");
}

// OD-457: an operator release acknowledges the exact activation it
// returned, by its own caller, with the ordinary History acknowledgement.
TEST(HeadlessApiCore, ProgramFailureReleasedByAnOperatorIsAcknowledgedByThem) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto active = ProgramFailureCondition(resource);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  const auto raised = OnlyAlarm(core.AlarmSnapshot());
  AlarmCallerAttribution releaser{
      manyforge::content_identity::sha256_digest("release.1").substr(7U, 32U),
      "composer", "ws", "externally_authenticated", "principal.operator",
      "2001:db8::1", std::nullopt};
  auto clear = ProgramFailureState(active, "clear", 3, 5);
  clear = JournalField(clear, "resolved_by", ResolvedBy(releaser));
  EXPECT_EQ(Text(core.ObserveProgramFailureCondition(clear), "status"),
            "observed");
  // Returned and acknowledged: it leaves the live set.
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
  EXPECT_EQ(Text(core.ObserveProgramFailureCondition(clear), "status"),
            "duplicate");
  const auto rows = ProgramFailureHistory(core, 3U);
  ASSERT_EQ(rows.size(), 3U);
  EXPECT_EQ(Text(rows[0], "event_type"), "operator_alarm_activated");
  EXPECT_EQ(Text(rows[1], "event_type"), "operator_alarm_returned");
  EXPECT_EQ(Text(rows[2], "event_type"), "operator_alarm_acknowledged");
  const auto &payload = Member(rows[2], "payload");
  EXPECT_EQ(Text(payload, "activation_id"), Text(raised, "activation_id"));
  EXPECT_EQ(Text(payload, "current_state"), "returned_acknowledged");
  const auto &caller = Member(payload, "caller");
  EXPECT_EQ(Text(caller, "request_key"), releaser.request_key);
  EXPECT_EQ(Text(caller, "source_label"), "composer");
  EXPECT_EQ(Text(caller, "transport"), "ws");
  EXPECT_EQ(Text(caller, "assurance"), "externally_authenticated");
  EXPECT_EQ(Text(caller, "principal_id"), "principal.operator");
  EXPECT_EQ(Text(caller, "client_address"), "2001:db8::1");
  EXPECT_EQ(caller.find_object_member("adapter_id"), nullptr);
}

// OD-457: a clear with no operator release stays to be acknowledged; an
// alarm acknowledged while active is not acknowledged again by its release.
TEST(HeadlessApiCore, ProgramFailureReleaseAcknowledgesOnlyAnUnacknowledgedReturn) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto active = ProgramFailureCondition(resource);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(active, "clear", 3, 5)));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "lifecycle_state"),
            "returned_unacknowledged");

  auto second =
      JournalField(active, "occurrence",
                   JournalField(Member(active, "occurrence"), "node_attempt_id",
                                CanonicalValue(2.0)));
  second = ProgramFailureState(second, "active", 4, 6);
  static_cast<void>(core.ObserveProgramFailureCondition(second));
  const auto snapshot = core.AlarmSnapshot();
  ASSERT_EQ(Array(snapshot, "alarms").size(), 2U);
  for (const auto &alarm : Array(snapshot, "alarms"))
    if (Text(alarm, "lifecycle_state") == "active_unacknowledged")
      static_cast<void>(core.AcknowledgeAlarm(
          Text(alarm, "condition_id"), Text(alarm, "activation_id"),
          Unsigned(alarm, "record_revision"), Caller(), std::nullopt, true));
  auto release = ProgramFailureState(second, "clear", 5, 7);
  release = JournalField(release, "resolved_by",
                         ResolvedBy(Caller("release.2")));
  EXPECT_EQ(Text(core.ObserveProgramFailureCondition(release), "status"),
            "observed");
  // The acknowledged one returned and left; the first still waits.
  const auto left = OnlyAlarm(core.AlarmSnapshot());
  EXPECT_EQ(Text(left, "lifecycle_state"), "returned_unacknowledged");
  const auto rows = ProgramFailureHistory(core, 5U);
  ASSERT_EQ(rows.size(), 5U);
  EXPECT_EQ(std::count_if(rows.begin(), rows.end(),
                          [](const CanonicalValue &row) {
                            return Text(row, "event_type") ==
                                   "operator_alarm_acknowledged";
                          }),
            1);
}

// OD-457: a caller is named only with a clear, in its closed shape.
TEST(HeadlessApiCore, ProgramFailureResolutionCallerIsClosedAndOnlyOnAClear) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto active = ProgramFailureCondition(resource);
  EXPECT_THROW(static_cast<void>(core.ObserveProgramFailureCondition(
                   JournalField(active, "resolved_by", ResolvedBy(Caller())))),
               OperatorAlarmError);
  auto unverified = Caller();
  unverified.assurance = "unverified";
  EXPECT_THROW(
      static_cast<void>(core.ObserveProgramFailureCondition(JournalField(
          ProgramFailureState(active, "clear", 3, 5), "resolved_by",
          ResolvedBy(unverified)))),
      OperatorAlarmError);
}

// Q-10: the one caller of a release has 4 members always and up to 7; the
// 0.4.2 six-member shape (adapter_id, transport_kind, trusted_principal_id) is
// no longer read.
TEST(HeadlessApiCore, ProgramFailureResolutionCallerTakesFourToSevenMembers) {
  const auto key = manyforge::content_identity::sha256_digest("release.shape").substr(7U, 32U);
  const CanonicalValue::Object four{{"request_key", CanonicalValue(key)},
                                    {"source_label", CanonicalValue("composer")},
                                    {"transport", CanonicalValue("mcp")},
                                    {"assurance", CanonicalValue("unverified")}};
  auto five = four;
  five[3] = {"assurance", CanonicalValue("externally_authenticated")};
  five.emplace_back("principal_id", CanonicalValue("principal.operator"));
  auto six = five;
  six.emplace_back("client_address", CanonicalValue("192.168.1.7"));
  auto seven = six;
  seven.emplace_back("request_id", CanonicalValue("req.1"));
  for (const auto &shape : {four, five, six, seven}) {
    TemporaryDirectory directory;
    const auto configurations = LoadRegistryConfigurations();
    const auto resource = ResourceIds(*configurations.single).front();
    HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
    ManagerStatusFeed manager_status(core);
    PublishActiveConfiguration(manager_status, *configurations.single);
    const auto active = ProgramFailureCondition(resource);
    static_cast<void>(core.ObserveProgramFailureCondition(active));
    EXPECT_EQ(Text(core.ObserveProgramFailureCondition(JournalField(
                       ProgramFailureState(active, "clear", 3, 5), "resolved_by",
                       CanonicalValue(shape))),
                   "status"),
              "observed")
        << shape.size() << " members";
  }
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto active = ProgramFailureCondition(resource);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  const auto clear = ProgramFailureState(active, "clear", 3, 5);
  const CanonicalValue::Object old_shape{
      {"adapter_id", CanonicalValue("adapter.1")},
      {"assurance", CanonicalValue("externally_authenticated")},
      {"request_key", CanonicalValue(key)},
      {"source_label", CanonicalValue("composer")},
      {"transport_kind", CanonicalValue("rest")},
      {"trusted_principal_id", CanonicalValue("principal.operator")}};
  EXPECT_THROW(static_cast<void>(core.ObserveProgramFailureCondition(
                   JournalField(clear, "resolved_by", CanonicalValue(old_shape)))),
               OperatorAlarmError);
  auto three = CanonicalValue::Object(four.begin(), four.begin() + 3);
  EXPECT_THROW(static_cast<void>(core.ObserveProgramFailureCondition(
                   JournalField(clear, "resolved_by", CanonicalValue(three)))),
               OperatorAlarmError);
  auto eight = seven;
  eight.emplace_back("adapter_id", CanonicalValue("adapter.1"));
  EXPECT_THROW(static_cast<void>(core.ObserveProgramFailureCondition(
                   JournalField(clear, "resolved_by", CanonicalValue(eight)))),
               OperatorAlarmError);
}

TEST(HeadlessApiCore,
     ProgramFailureMultipleExactOriginsReuseOwnerPointsForIdempotence) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto first = ProgramFailureCondition(resource);
  auto second =
      JournalField(first, "operation",
                   JournalField(Member(first, "operation"), "operation_id",
                                CanonicalValue(2.0)));
  second =
      JournalField(second, "occurrence",
                   JournalField(Member(second, "occurrence"), "node_attempt_id",
                                CanonicalValue(2.0)));
  for (const auto &value : {first, second, first, second})
    static_cast<void>(core.ObserveProgramFailureCondition(value));
  const auto snapshot = core.AlarmSnapshot();
  ASSERT_EQ(Array(snapshot, "alarms").size(), 2U);
  for (const auto &alarm : Array(snapshot, "alarms"))
    EXPECT_EQ(Unsigned(alarm, "occurrence_count"), 1U);
}

TEST(HeadlessApiCore,
     ProgramFailureMalformedSourceLeavesPriorCauseActive) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto active = ProgramFailureCondition(resource);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  const auto accepted_alarm = OnlyAlarm(core.AlarmSnapshot());
  auto invalid = JournalField(active, "operation", CanonicalValue(nullptr));
  EXPECT_THROW(static_cast<void>(core.ObserveProgramFailureCondition(invalid)),
               OperatorAlarmError);
  const auto unknown_snapshot = core.AlarmSnapshot();
  ExpectProgramFailureSourceCurrent(unknown_snapshot, false);
  EXPECT_EQ(OnlyAlarm(unknown_snapshot), accepted_alarm);
}

TEST(HeadlessApiCore,
     ProgramFailureMaximumEscapedProvenanceFitsTheRealAlarmOwner) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  auto value = ProgramFailureCondition(resource);
  value = JournalField(value, "program_run_id",
                       CanonicalValue(9007199254740991.0));
  value = JournalField(
      value, "operation",
      CanonicalValue(CanonicalValue::Object{
          {"operation_id", CanonicalValue(9007199254740991.0)},
          {"operation_revision", CanonicalValue(1.0)}}));
  value = JournalField(
      value, "occurrence",
      CanonicalValue(CanonicalValue::Object{
          {"node_instance_id", CanonicalValue(std::string(128, '\1'))},
          {"node_attempt_id", CanonicalValue(9007199254740991.0)},
          {"operator_facing_run_revision", CanonicalValue(4.0)}}));
  // The largest typed failure: a library's external text at its ceiling,
  // every byte escaped in canonical JSON (C19).
  auto largest = core::MakeError("ik_failed");
  core::SetExternalText(largest, std::string(link::kExternalTextBytes, '\1'));
  value = JournalField(value, "failure", core::ErrorCanonicalValue(largest));
  ASSERT_NO_THROW(
      static_cast<void>(core.ObserveProgramFailureCondition(value)));
  const auto snapshot = core.AlarmSnapshot();
  const auto &alarm = OnlyAlarm(snapshot);
  EXPECT_EQ(Member(Member(alarm, "details"), "failure"),
            Member(value, "failure"));
  EXPECT_EQ(Unsigned(Member(alarm, "correlations"), "operation_id"),
            9007199254740991U);
  EXPECT_LT(content_identity::canonical_json(Member(alarm, "details")).size(),
            32U * 1024U);
  EXPECT_LT(
      content_identity::canonical_json(Member(alarm, "correlations")).size(),
      32U * 1024U);
}

TEST(
    HeadlessApiCore,
    ProgramFailureReusesScopeRefusalAndReconsidersAfterConfigurationPublication) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  const auto active = ProgramFailureCondition(resource);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "definition_id"),
            kAlarmScopeDefinition);
  PublishActiveConfiguration(manager_status, *configurations.single);
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "definition_id"),
            "manyforge.program.operation_failure");
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(active, "clear", 3, 5)));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "lifecycle_state"),
            "returned_unacknowledged");
}

TEST(HeadlessApiCore,
     ActualTerminalFactVersionIsClosedAndObsoleteRetryVersionIsRefused) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto failure = TypedErrorValue("execution_aborted");
  auto value = CapturedOperation(resource, failure);
  const auto obsolete =
      JournalField(value, "api_version",
                   CanonicalValue("manyforge.operation_journal_record.v4"));
  EXPECT_THROW(IngestJournalEvent(core, obsolete, 1U),
               OperatorAlarmError);
  auto state = Member(value, "operation_state");
  auto participants = Member(state, "participants").as_array();
  participants.front() = JournalField(participants.front(), "state",
                                      CanonicalValue("intervention_required"));
  const auto fact = CanonicalValue(CanonicalValue::Object{
      {"kind", CanonicalValue("local_failure")},
      {"effect", CanonicalValue("effect_uncertain")},
      {"error", Member(participants.front(), "terminal_error")}});
  participants.front() =
      JournalField(participants.front(), "terminal_fact", fact);
  value = JournalField(
      value, "operation_state",
      JournalField(state, "participants", CanonicalValue(participants)));
  EXPECT_THROW(IngestJournalEvent(core, JournalField(value, "api_version",
                    CanonicalValue("manyforge.operation_journal_record.v7")), 1U), OperatorAlarmError);
  value = JournalField(value, "api_version",
                       CanonicalValue("manyforge.operation_journal_record.v11"));
  auto mismatch = participants;
  mismatch.front() =
      JournalField(mismatch.front(), "terminal_error", CanonicalValue(nullptr));
  const auto retained_mismatch = JournalField(
      value, "operation_state",
      JournalField(state, "participants", CanonicalValue(mismatch)));
  EXPECT_NO_THROW(IngestJournalEvent(core, retained_mismatch, 1U));
  const auto selected_error = Member(participants.front(), "terminal_error");
  auto missing = selected_error.as_object();
  std::erase_if(missing,
                [](const auto &field) { return field.first == "code"; });
  const std::vector<CanonicalValue> malformed_selected_errors{
      CanonicalValue("cleanup_failed"), CanonicalValue(CanonicalValue::Array{}),
      CanonicalValue(std::move(missing)),
      JournalField(selected_error, "unexpected", CanonicalValue("field")),
      JournalField(selected_error, "details",
                   CanonicalValue(CanonicalValue::Object{
                       {"reason", CanonicalValue(7.0)}}))};
  for (const auto &malformed : malformed_selected_errors) {
    auto invalid = participants;
    invalid.front() =
        JournalField(invalid.front(), "terminal_error", malformed);
    EXPECT_THROW(
        IngestJournalEvent(core,
                           JournalField(value, "operation_state",
                                        JournalField(state, "participants",
                                                     CanonicalValue(invalid))),
                           2U),
        OperatorAlarmError);
  }
  auto nonterminal = participants;
  nonterminal.front() =
      JournalField(nonterminal.front(), "state", CanonicalValue("executing"));
  EXPECT_THROW(IngestJournalEvent(
                   core,
                   JournalField(value, "operation_state",
                                JournalField(state, "participants",
                                             CanonicalValue(nonterminal))),
                   2U),
               OperatorAlarmError);
  EXPECT_NO_THROW(IngestJournalEvent(core, value, 2U));
  static_cast<void>(ObserveOperationRow(core, value));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "definition_id"),
            "manyforge.motion.execution_fault");
}

TEST(HeadlessApiCore, LogicOnlyFailureCannotInventAnOperationAlarmOrCellScope) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  auto value = ProgramFailureCondition("unused");
  value = JournalField(value, "operation", CanonicalValue(nullptr));
  value = JournalField(value, "resource_ids",
                       CanonicalValue(CanonicalValue::Array{}));
  EXPECT_THROW(static_cast<void>(core.ObserveProgramFailureCondition(value)),
               OperatorAlarmError);
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
}
CanonicalValue OperationFailureFacts(const std::string &resource,
                                     const std::string &effect,
                                     bool captured = true) {
  const auto error = TypedErrorValue("planning_failed");
  auto payload = CapturedOperation(resource, error);
  auto state = Member(payload, "operation_state");
  auto participants = Member(state, "participants").as_array();
  participants.front() = JournalField(participants.front(), "state",
                                      CanonicalValue("intervention_required"));
  participants.front() =
      JournalField(participants.front(), "terminal_fact",
                   CanonicalValue(CanonicalValue::Object{
                       {"kind", CanonicalValue("local_failure")},
                       {"effect", CanonicalValue(effect)},
                       {"error", error}}));
  if (!captured) {
    auto fields = participants.front().as_object();
    std::erase_if(fields, [](const auto &field) {
      return field.first == "execution_scope";
    });
    participants.front() = CanonicalValue(std::move(fields));
  }
  state = JournalField(state, "participants",
                       CanonicalValue(std::move(participants)));
  payload = JournalField(payload, "operation_state", state);
  return JournalField(payload, "api_version",
                      CanonicalValue("manyforge.operation_journal_record.v11"));
}

TEST(HeadlessApiCore,
     ProvenOrdinaryProgramFailureIsErrorHistoryBeforeItsRunCondition) {
  for (const std::string effect : {"no_effect", "effect_settled"}) {
    SCOPED_TRACE(effect);
    TemporaryDirectory directory;
    const auto configurations = LoadRegistryConfigurations();
    const auto resource = ResourceIds(*configurations.single).front();
    HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
    ManagerStatusFeed manager_status(core);
    PublishActiveConfiguration(manager_status, *configurations.single);
    const auto payload = OperationFailureFacts(resource, effect);
    IngestJournalEvent(core, payload, 1U);
    static_cast<void>(core.CompleteOperationEventSnapshot(1U));
    static_cast<void>(ObserveOperationRow(core, payload));
    EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
    HistorianQuery query;
    query.event_types.insert("operation_intervention_required");
    CanonicalValue page;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do {
      page = core.HistoryPage(query);
      if (!Array(page, "events").empty())
        break;
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    ASSERT_EQ(Array(page, "events").size(), 1U);
    const auto &event = Member(Array(page, "events").front(), "event");
    EXPECT_EQ(Text(event, "severity"), "ERROR");
    EXPECT_EQ(Member(Member(event, "payload"), "journal_payload"), payload);
    EXPECT_EQ(Text(Member(event, "payload"), "schema_version"),
              "manyforge.operation_history_event.v3");
    // The History payload carries no rendered message; the participant
    // carries the typed terminal error and its node scope.
    const auto &participant =
        Array(Member(payload, "operation_state"), "participants").front();
    EXPECT_EQ(Text(Member(participant, "terminal_error"), "code"),
              "planning_failed");
    EXPECT_EQ(Text(Member(participant, "execution_scope"), "node_instance_id"),
              "move");
    EXPECT_EQ(Unsigned(Member(participant, "execution_scope"),
                       "node_attempt_id"),
              1U);
    auto condition = ProgramFailureCondition(resource);
    condition = JournalField(condition, "program_run_id", CanonicalValue(1.0));
    condition = JournalField(condition, "operation",
                             JournalField(Member(condition, "operation"),
                                          "operation_id", CanonicalValue(1.0)));
    condition = JournalField(condition, "failure", TypedErrorValue("planning_failed"));
    static_cast<void>(core.ObserveProgramFailureCondition(condition));
    EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "definition_id"),
              "manyforge.program.operation_failure");
  }
}

TEST(HeadlessApiCore,
     NativeUnknownManualAndStopOwnedFailuresCannotBeDeferredByProgramScope) {
  for (const std::string context : {"uncertain", "absent", "manual", "stop",
                                    "cleanup", "sibling", "mismatched"}) {
    SCOPED_TRACE(context);
    TemporaryDirectory directory;
    const auto configurations = LoadRegistryConfigurations();
    const auto resource = ResourceIds(*configurations.single).front();
    HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
    ManagerStatusFeed manager_status(core);
    PublishActiveConfiguration(manager_status, *configurations.single);
    auto payload = OperationFailureFacts(
        resource,
        context == "uncertain" ? "effect_uncertain" : "no_effect",
        context != "manual");
    auto state = Member(payload, "operation_state");
    auto participants = Member(state, "participants").as_array();
    if (context == "absent" || context == "cleanup") {
      auto fields = participants.front().as_object();
      std::erase_if(fields, [](const auto &field) {
        return field.first == "terminal_fact";
      });
      participants.front() = CanonicalValue(std::move(fields));
      payload =
          JournalField(payload, "api_version",
                       CanonicalValue("manyforge.operation_journal_record.v11"));
    }
    if (context == "cleanup" || context == "mismatched") {
      const auto error = TypedErrorValue("execution_aborted");
      participants.front() =
          JournalField(participants.front(), "terminal_error", error);
    }
    if (context == "sibling") {
      auto sibling = participants.front();
      auto fields = sibling.as_object();
      std::erase_if(fields, [](const auto &field) {
        return field.first == "terminal_fact";
      });
      sibling =
          JournalField(CanonicalValue(std::move(fields)), "participant_id",
                       ParticipantIdValue(1U, 2U));
      participants.push_back(std::move(sibling));
    }
    state = JournalField(state, "participants",
                         CanonicalValue(std::move(participants)));
    if (context == "stop") {
      state = JournalField(state, "stop_event_id", CanonicalValue(1.0));
    }
    payload = JournalField(payload, "operation_state", state);
    IngestJournalEvent(core, payload, 1U);
    static_cast<void>(ObserveOperationRow(core, payload));
    EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "definition_id"),
              "manyforge.motion.execution_fault");
  }
}

// "Any Stop on this operation?" is the state's `stop_event_id`: null keeps a
// proven failure an ordinary Program failure; a Stop makes it a fault.
TEST(HeadlessApiCore, OperationWithoutStopEventIsOrdinaryProgramFailure) {
  for (const bool stopped : {false, true}) {
    SCOPED_TRACE(stopped);
    TemporaryDirectory directory;
    const auto configurations = LoadRegistryConfigurations();
    const auto resource = ResourceIds(*configurations.single).front();
    HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
    ManagerStatusFeed manager_status(core);
    PublishActiveConfiguration(manager_status, *configurations.single);
    auto payload = OperationFailureFacts(resource, "no_effect");
    if (stopped) {
      payload = JournalField(payload, "operation_state",
                             JournalField(Member(payload, "operation_state"),
                                          "stop_event_id", CanonicalValue(1.0)));
    }
    IngestJournalEvent(core, payload, 1U);
    static_cast<void>(core.CompleteOperationEventSnapshot(1U));
    static_cast<void>(ObserveOperationRow(core, payload));
    const auto snapshot = core.AlarmSnapshot();
    if (stopped) {
      EXPECT_EQ(Text(OnlyAlarm(snapshot), "definition_id"),
                "manyforge.motion.execution_fault");
    } else {
      EXPECT_TRUE(Array(snapshot, "alarms").empty());
    }
  }
}

// OD-463 (2): a runtime-monitor Stop raises its alarm once per Stop. Its
// later revisions (`stopping`, then `stopped`) are no new occurrence; a
// different Stop on the same operation is.
TEST(HeadlessApiCore, RuntimeMonitorStopRaisesItsAlarmOncePerStop) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto revision = [](const CanonicalValue &row, const double value) {
    return JournalField(Member(row, "operation_state"), "operation_revision",
                        CanonicalValue(value));
  };
  const auto observe = [&](const CanonicalValue &state) {
    static_cast<void>(ObserveOperationTable(
        core, {OperationTableEntry(state, CanonicalValue(nullptr), RuntimeMonitorStop())}));
  };
  observe(revision(StopStateRow("stop_accepted", "stopping", resource), 1.0));
  observe(revision(StopStateRow("stop_terminal_committed", "stopped", resource), 2.0));
  {
    const auto snapshot = core.AlarmSnapshot();
    const auto &alarm = OnlyAlarm(snapshot);
    EXPECT_EQ(Text(alarm, "definition_id"), "manyforge.motion.runtime_collision");
    EXPECT_EQ(Unsigned(alarm, "occurrence_count"), 1U);
    EXPECT_EQ(Unsigned(alarm, "activation_count"), 1U);
  }
  // A second Stop of the same operation: a new occurrence.
  observe(revision(StopStateRow("stop_terminal_committed", "stopped", resource, 3U), 3.0));
  const auto snapshot = core.AlarmSnapshot();
  const auto &alarm = OnlyAlarm(snapshot);
  EXPECT_EQ(Unsigned(alarm, "occurrence_count"), 2U);
  EXPECT_EQ(Unsigned(alarm, "activation_count"), 1U);
  EXPECT_EQ(Unsigned(Member(alarm, "details"), "stop_event_id"), 3U);
}

TEST(HeadlessApiCore,
     AcceptedUnknownWatermarksBothRevisionsWithoutClearingTheCause) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resource = ResourceIds(*configurations.single).front();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  const auto active = ProgramFailureCondition(resource);
  static_cast<void>(core.ObserveProgramFailureCondition(active));
  const auto accepted_alarm = OnlyAlarm(core.AlarmSnapshot());
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(active, "unknown", 5, 7)));
  for (const auto &[control, run] :
       {std::pair{3.0, 5.0}, std::pair{6.0, 5.0}}) {
    EXPECT_EQ(Text(core.ObserveProgramFailureCondition(
                       ProgramFailureState(active, "clear", control, run)),
                   "status"),
              "stale");
    const auto snapshot = core.AlarmSnapshot();
    EXPECT_EQ(Text(OnlyAlarm(snapshot), "lifecycle_state"),
              "active_unacknowledged");
    ExpectProgramFailureSourceCurrent(snapshot, false);
    EXPECT_EQ(OnlyAlarm(snapshot), accepted_alarm);
  }
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(active, "active", 5, 7)));
  const auto recovered_snapshot = core.AlarmSnapshot();
  ExpectProgramFailureSourceCurrent(recovered_snapshot, true);
  EXPECT_EQ(OnlyAlarm(recovered_snapshot), accepted_alarm);
  // Completed Reset may retain the last actual Run revision; it cannot regress
  // it.
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(active, "clear", 6, 7)));
  EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "lifecycle_state"),
            "returned_unacknowledged");
  auto next = JournalField(active, "program_run_id", CanonicalValue(2.0));
  next = JournalField(next, "operation",
                      JournalField(Member(next, "operation"), "operation_id",
                                   CanonicalValue(2.0)));
  next = JournalField(next, "occurrence",
                      JournalField(Member(next, "occurrence"),
                                   "operator_facing_run_revision",
                                   CanonicalValue(1.0)));
  static_cast<void>(core.ObserveProgramFailureCondition(
      ProgramFailureState(next, "active", 7, 1)));
  EXPECT_EQ(Array(core.AlarmSnapshot(), "alarms").size(), 2U);
}

namespace {
CanonicalValue LogicalPreemption(const std::string &kind = "preempted") {
  return CanonicalValue(CanonicalValue::Object{
      {"kind", CanonicalValue(kind)},
      {"by", CanonicalValue(CanonicalValue::Object{
                 {"operation_id", CanonicalValue(99.0)},
                 {"node_instance_id", CanonicalValue("winner")},
                 {"node_attempt_id", CanonicalValue(1.0)}})}});
}
} // namespace

TEST(HeadlessApiCore,
     LogicalPreemptionVersionPreservesIndependentPhysicalFailureFacts) {
  for (const std::string kind : {"preempted", "superseded_unsent"}) {
    for (const bool with_fact : {false, true}) {
      SCOPED_TRACE(kind);
      SCOPED_TRACE(with_fact);
      TemporaryDirectory directory;
      const auto configurations = LoadRegistryConfigurations();
      const auto resource = ResourceIds(*configurations.single).front();
      HeadlessApiCore core(RegistryConfig(directory, "api.epoch.1"), Clocks());
      ManagerStatusFeed manager_status(core);
      PublishActiveConfiguration(manager_status, *configurations.single);
      const auto physical_failure =
          OperationFailureFacts(resource, "effect_uncertain");
      auto payload = with_fact
                         ? physical_failure
                         : CapturedOperation(resource,
                               Member(Array(Member(physical_failure,
                                                   "operation_state"),
                                            "participants")
                                          .front(),
                                      "terminal_error"));
      const auto state = Member(payload, "operation_state");
      payload = JournalField(
          payload, "operation_state",
          JournalField(state, "preemption", LogicalPreemption(kind)));
      // A logical result never certifies physical settlement or clears a fault.
      for (const std::string api : {"manyforge.operation_journal_record.v3",
                                    "manyforge.operation_journal_record.v5"}) {
        EXPECT_THROW(IngestJournalEvent(core,
                                        JournalField(payload, "api_version",
                                                     CanonicalValue(api)),
                                        1U),
                     OperatorAlarmError);
      }
      payload =
          JournalField(payload, "api_version",
                       CanonicalValue("manyforge.operation_journal_record.v11"));
      EXPECT_THROW(
          IngestJournalEvent(
              core, JournalField(payload, "operation_state", JournalField(
                  state, "preemption", LogicalPreemption("unknown"))), 1U),
          OperatorAlarmError);
      EXPECT_NO_THROW(IngestJournalEvent(core, payload, 1U));
      static_cast<void>(ObserveOperationRow(core, payload));
      EXPECT_EQ(Text(OnlyAlarm(core.AlarmSnapshot()), "definition_id"),
                "manyforge.motion.execution_fault");
    }
  }
}

TEST(HeadlessApiCore, LogicalPreemptionRequiresExactDistinctCapturedActor) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  auto payload = CapturedOperation("robot.1", CollisionFailure());
  payload =
      JournalField(payload, "api_version",
                   CanonicalValue("manyforge.operation_journal_record.v11"));
  const auto state = Member(payload, "operation_state");
  const auto ingest = [&](const CanonicalValue &preemption,
                          const CanonicalValue &captured_state) {
    IngestJournalEvent(
        core,
        JournalField(payload, "operation_state",
                     JournalField(captured_state, "preemption", preemption)),
        1U);
  };
  EXPECT_THROW(ingest(CanonicalValue(nullptr), state), OperatorAlarmError);
  EXPECT_THROW(ingest(LogicalPreemption("completed"), state),
               OperatorAlarmError);
  EXPECT_THROW(
      ingest(JournalField(LogicalPreemption(), "extra", CanonicalValue(true)),
             state),
      OperatorAlarmError);
  for (const std::string &invalid :
       {std::string{}, std::string(129U, 'x'), std::string("x\0y", 3)}) {
    const auto by = JournalField(Member(LogicalPreemption(), "by"),
                                 "node_instance_id", CanonicalValue(invalid));
    EXPECT_THROW(ingest(JournalField(LogicalPreemption(), "by", by), state),
                 OperatorAlarmError);
  }
  // Operation and node attempt numbers are positive safe integers (1.5).
  for (const std::string field : {"operation_id", "node_attempt_id"}) {
    for (const auto &invalid :
         {CanonicalValue(0.0), CanonicalValue("7"),
          CanonicalValue(9007199254740992.0)}) {
      const auto by =
          JournalField(Member(LogicalPreemption(), "by"), field, invalid);
      EXPECT_THROW(ingest(JournalField(LogicalPreemption(), "by", by), state),
                   OperatorAlarmError);
    }
  }
  EXPECT_THROW(
      ingest(JournalField(LogicalPreemption(), "by",
                          JournalField(Member(LogicalPreemption(), "by"),
                                       "operation_id",
                                       Member(state, "operation_id"))),
             state),
      OperatorAlarmError);
  auto participants = Member(state, "participants").as_array();
  auto participant = participants.front().as_object();
  std::erase_if(participant, [](const auto &field) {
    return field.first == "execution_scope";
  });
  participants.front() = CanonicalValue(std::move(participant));
  EXPECT_THROW(
      ingest(LogicalPreemption(),
             JournalField(state, "participants", CanonicalValue(participants))),
      OperatorAlarmError);
  EXPECT_THROW(
      ingest(LogicalPreemption(),
             JournalField(state, "journal_capture_order", CanonicalValue("0"))),
      OperatorAlarmError);
  auto by = Member(LogicalPreemption(), "by");
  by = JournalField(by, "operation_id", CanonicalValue(9007199254740991.0));
  by = JournalField(by, "node_instance_id",
                    CanonicalValue(std::string(128, '\1')));
  by = JournalField(by, "node_attempt_id", CanonicalValue(9007199254740991.0));
  EXPECT_NO_THROW(ingest(JournalField(LogicalPreemption(), "by", by), state));
}

TEST(HeadlessApiCore,
     PhysicalReplacementFactRequiresItsSettledPreemptionCapture) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  auto payload = CapturedOperation("robot.1", CanonicalValue(nullptr));
  auto state = Member(payload, "operation_state");
  auto participants = Member(state, "participants").as_array();
  participants.front() =
      JournalField(participants.front(), "state", CanonicalValue("stopped"));
  const auto fact = CanonicalValue(CanonicalValue::Object{
      {"kind", CanonicalValue("preempted_by_replacement")},
      {"effect", CanonicalValue("effect_settled")},
      {"error", CanonicalValue(nullptr)}});
  participants.front() =
      JournalField(participants.front(), "terminal_fact", fact);
  state = JournalField(state, "state", CanonicalValue("stopped"));
  state = JournalField(state, "participants", CanonicalValue(participants));
  state = JournalField(state, "preemption", LogicalPreemption());
  payload = JournalField(payload, "operation_state", state);
  EXPECT_THROW(
      IngestJournalEvent(
          core,
          JournalField(payload, "api_version",
                       CanonicalValue("manyforge.operation_journal_record.v5")),
          1U),
      OperatorAlarmError);
  payload =
      JournalField(payload, "api_version",
                   CanonicalValue("manyforge.operation_journal_record.v11"));
  EXPECT_THROW(IngestJournalEvent(
                   core,
                   JournalField(payload, "operation_state",
                                JournalField(state, "preemption",
                                             LogicalPreemption("superseded_unsent"))),
                   1U),
               OperatorAlarmError);
  auto absent = state.as_object();
  std::erase_if(absent,
                [](const auto &field) { return field.first == "preemption"; });
  EXPECT_THROW(IngestJournalEvent(core,
                                  JournalField(payload, "operation_state",
                                               CanonicalValue(absent)),
                                  1U),
               OperatorAlarmError);
  for (const std::string effect : {"no_effect", "effect_uncertain"}) {
    auto invalid = participants;
    invalid.front() =
        JournalField(invalid.front(), "terminal_fact",
                     JournalField(fact, "effect", CanonicalValue(effect)));
    EXPECT_THROW(
        IngestJournalEvent(core,
                           JournalField(payload, "operation_state",
                                        JournalField(state, "participants",
                                                     CanonicalValue(invalid))),
                           1U),
        OperatorAlarmError);
  }
  auto invalid = participants;
  invalid.front() =
      JournalField(invalid.front(), "state", CanonicalValue("succeeded"));
  EXPECT_THROW(
      IngestJournalEvent(core,
                         JournalField(payload, "operation_state",
                                      JournalField(state, "participants",
                                                   CanonicalValue(invalid))),
                         1U),
      OperatorAlarmError);
  auto failure = CollisionFailure();
  invalid = participants;
  invalid.front() = JournalField(invalid.front(), "terminal_error", failure);
  invalid.front() = JournalField(invalid.front(), "terminal_fact",
                                 JournalField(fact, "error", failure));
  EXPECT_THROW(
      IngestJournalEvent(core,
                         JournalField(payload, "operation_state",
                                      JournalField(state, "participants",
                                                   CanonicalValue(invalid))),
                         1U),
      OperatorAlarmError);
  EXPECT_NO_THROW(IngestJournalEvent(core, payload, 1U));
  EXPECT_TRUE(Array(core.AlarmSnapshot(), "alarms").empty());
}


// Exact durable native40 state_observed row17, including its real I/O-rule
// evidence. This is recorded producer data, not a fabricated successful trip.
CanonicalValue Native40IoRuleRecord() {
  return content_identity::parse_canonical_json(R"native40({"api_version":"manyforge.operation_journal_record.v7","effect_pending":false,"intent":{"transition_reason":"runtime_scale_status_observed"},"operation_state":{"active_stop_generation":null,"active_stop_id":null,"coordination_policy":"independent","journal_capture_order":"8","operation_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2","operation_revision":1,"participants":[{"capability_id":"execution.trajectory.execute","capability_provider_binding_id":null,"capability_provider_binding_revision":null,"command_target_id":"arm","control_binding_id":"lite6_robot.arm.execution-trajectory-execute","control_binding_revision":"sha256:8e3f32bc78e641e62fc0b9902b615e6a3ebe7626d83eb39e81efd9ca3c2425e6","control_domain_id":"lite6_robot.arm.control","control_domain_revision":"sha256:669ef8a3882b5167bc6e94e6c253f72e88a511990821348f46b3ca2c6cb2937c","controllable_component_id":"lite6_robot","controller_goal_generation":1,"controller_goal_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2.controller-goal.1","execution_scope":{"node_attempt_id":"attempt:aa48a448ad3b425681b41b013bcae166","node_instance_id":"search_trip"},"io_rule_outcomes":[{"error":null,"evidence":{"evaluation_error":null,"source_losses":[],"state":"retired","trip":null},"registration":{"catalog_generation":"2","owner_epoch":"kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41","policy_id":"node.9d4549f11850b1b2fc25f067c5c1a46e727105f792656507e8739f08ac7b859a","registration_id":"1","scope":{"command_target_id":"arm","controllable_component_id":"lite6_robot","controller_goal_generation":1,"controller_goal_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2.controller-goal.1","kind":"operation","motion_interrupt_scope_id":"node.9d4549f11850b1b2fc25f067c5c1a46e727105f792656507e8739f08ac7b859a","operation_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2","operation_revision":1,"participant_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2.participant.1","preparation_id":"2","prepared_contract_digest":"sha256:3b41addb986ce1e6507c476d16d0f5598d6ce8c86f4f482b35e35fedcaa82d04"}},"stop_certificate_id":null,"stop_certificate_revision":null,"stop_generation":null,"stop_id":null,"stop_result":null,"terminal_cause":"no_signal_trip"}],"participant_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2.participant.1","payload_kind":"motion","progress":1,"resources":["lite6_robot.arm.coordinate.000000","lite6_robot.arm.coordinate.000001","lite6_robot.arm.coordinate.000002","lite6_robot.arm.coordinate.000003","lite6_robot.arm.coordinate.000004","lite6_robot.arm.coordinate.000005"],"state":"completed","terminal_error":null,"terminal_fact":{"effect":"effect_settled","error":null,"kind":"computed_completion"}}],"program_binding_id":"sha256:5ef2d8159a7dc41022f543ece89a058120b49cd679656ec6181ddeaac093858e","program_run_id":"program-cycle.1","runtime_scale_generation":0,"state":"completed","updated_at_ns":595434142274283},"owner_epoch":"kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41","record_kind":"state_observed","result":null,"runtime_scale_status":{"effective_scale":1,"operation_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2","operation_revision":1,"participants":[{"accepted_generation":0,"acknowledgement_sequence":1888,"acknowledgement_source_epoch":"execution-host-ab1ab108c01811d071cbf157d05eef41","acknowledgement_timestamp_ns":595434139380760,"active_control_configuration_generation":1,"active_control_configuration_id":"active.native.arm","applied_scale":1,"capability_id":"execution.trajectory.execute","command_target_id":"arm","commanded_scale":1,"control_binding_id":"lite6_robot.arm.execution-trajectory-execute","control_binding_revision":"sha256:8e3f32bc78e641e62fc0b9902b615e6a3ebe7626d83eb39e81efd9ca3c2425e6","control_domain_id":"lite6_robot.arm.control","control_domain_revision":"sha256:669ef8a3882b5167bc6e94e6c253f72e88a511990821348f46b3ca2c6cb2937c","control_route_id":"arm_position","controllable_component_id":"lite6_robot","controller_goal_generation":1,"controller_goal_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2.controller-goal.1","controller_topology_id":"manyforge.ros2_control_arm_direct","coordinated_barrier_id":null,"error":null,"participant_id":"operation.kernel-owner-execution-host-ab1ab108c01811d071cbf157d05eef41.2.participant.1","resources":["lite6_robot.arm.coordinate.000000","lite6_robot.arm.coordinate.000001","lite6_robot.arm.coordinate.000002","lite6_robot.arm.coordinate.000003","lite6_robot.arm.coordinate.000004","lite6_robot.arm.coordinate.000005"],"scaling_domain_id":"lite6_robot.arm.runtime_scale","state":"pending","supported":true,"topology_revision":"sha256:299f321da75dc2279ca2cebf66887ae13fb365a8a9db07d5c93d8aae6303352a","virtual_trajectory_time_s":2.533308666}],"requested_scale":1,"runtime_scale_generation":0,"state":"pending","updated_at_ns":595434145763632}})native40");
}

// Re-pin the captured factual participant through the CURRENT typed journal
// producer. The old raw record is provenance/input only, never a v8 wire alias.
// Its text ids become their contract 1.5 integer objects (operation 2,
// participant ordinal 1, goal generation 1) and its owner epoch is dropped:
// the evidence itself is unchanged.
core::OperationJournalEventDTO NativeCurrentIoRuleEvent(const TemporaryDirectory& directory) {
  const auto input = Native40IoRuleRecord();
  const auto& original = Member(input, "operation_state");
  const auto& row = Array(original, "participants").front();
  const auto& fact = Member(row, "terminal_fact");
  if (Text(original, "state") != "completed" || Text(row, "state") != "completed" ||
      Text(row, "payload_kind") != "motion" || Text(fact, "kind") != "computed_completion" ||
      Text(fact, "effect") != "effect_settled" || !Member(fact, "error").is_null() ||
      !Member(row, "terminal_error").is_null() ||
      !Member(row, "capability_provider_binding_id").is_null() ||
      !Member(row, "capability_provider_binding_revision").is_null())
    throw std::logic_error("captured native40 factual fixture changed shape");
  CanonicalValue::Array current_outcomes;
  for (const auto& recorded : Array(row, "io_rule_outcomes")) {
    auto registration = Member(recorded, "registration").as_object();
    std::erase_if(registration, [](const auto& field) { return field.first == "owner_epoch"; });
    auto scope = Member(CanonicalValue(registration), "scope").as_object();
    std::erase_if(scope, [](const auto& field) {
      return field.first == "controller_goal_generation";
    });
    CanonicalValue current_scope(std::move(scope));
    current_scope = JournalField(current_scope, "operation_id", CanonicalValue(2.0));
    current_scope = JournalField(current_scope, "participant_id", ParticipantIdValue(2U));
    current_scope = JournalField(current_scope, "controller_goal_id", CommandIdValue(2U));
    // A Stop is recorded as one Stop event: the recorded Stop and
    // certificate identities (all absent here) become an absent event.
    auto outcome = recorded.as_object();
    const auto erased = std::erase_if(outcome, [](const auto& field) {
      return (field.first == "stop_id" || field.first == "stop_generation" ||
              field.first == "stop_certificate_id" ||
              field.first == "stop_certificate_revision") &&
             field.second.is_null();
    });
    if (erased != 4U || !Member(recorded, "stop_result").is_null())
      throw std::logic_error("captured native40 factual fixture changed shape");
    outcome.emplace_back("stop_event_id", CanonicalValue(nullptr));
    current_outcomes.push_back(JournalField(
        CanonicalValue(std::move(outcome)), "registration",
        JournalField(CanonicalValue(std::move(registration)), "scope", current_scope)));
  }
  const auto outcomes = core::DecodeIoRuleOutcomes(
      content_identity::canonical_json(CanonicalValue(std::move(current_outcomes))));
  if (!outcomes.ok()) throw std::logic_error(core::ErrorJson(outcomes.error()));
  std::vector<core::ResourceId> resources;
  for (const auto& resource : Array(row, "resources")) resources.emplace_back(resource.as_string());
  core::OperationParticipantStateDTO participant{
      core::OperationParticipantId{core::OperationNumber(2U), 1U},
      core::ControllerGoalId{core::OperationNumber(2U), 1U, 1U},
      core::ControllableComponentId(Text(row, "controllable_component_id")),
      core::CommandTargetId(Text(row, "command_target_id")),
      core::CapabilityId(Text(row, "capability_id")),
      core::ParticipantBindingIdentityDTO{
          core::ControlDomainId(Text(row, "control_domain_id")),
          core::ControlDomainRevision(Text(row, "control_domain_revision")),
          core::ControllerParticipantBindingIdentityDTO{
              core::ControlBindingId(Text(row, "control_binding_id")),
              core::ControlBindingRevision(Text(row, "control_binding_revision")), std::nullopt}},
      core::OperationParticipantPayloadKind::kMotion, core::OperationStateKind::kCompleted,
      Member(row, "progress").as_number(), resources, std::nullopt};
  participant.execution_scope = core::ProgramNodeExecutionScopeDTO{
      core::ProgramNodeInstanceId(Text(Member(row, "execution_scope"), "node_instance_id")),
      // The recorded attempt is the run's first (contract 1.5: per-run counter).
      core::NodeAttemptNumber(1U)};
  participant.terminal_fact = core::ParticipantExecutionFact{
      core::ParticipantExecutionFactKind::kComputedCompletion,
      core::ParticipantEffectKnowledge::kEffectSettled, std::nullopt};
  participant.io_rule_outcomes = outcomes.value();
  core::OperationStateDTO state{
      // The recorded operation and run, as numbers (contract 1.5):
      // ``operation.<owner>.2`` and ``program-cycle.1``.
      core::OperationNumber(2U),
      core::OperationRevision(Unsigned(original, "operation_revision")),
      core::ProgramBindingId(Text(original, "program_binding_id")),
      core::ProgramRunNumber(1U),
      core::OperationStateKind::kCompleted,
      {participant}, content_identity::parse_nonnegative_int64(Member(original, "updated_at_ns")),
      std::nullopt,
      core::RuntimeScaleGeneration(Unsigned(original, "runtime_scale_generation")),
      static_cast<std::uint64_t>(content_identity::parse_nonnegative_int64(
          Member(original, "journal_capture_order")))};
  core::SqliteOperationJournal journal(directory.path() / "native-command-v8.sqlite3",
      core::CellId(std::string(kCellId)), 8U,
      [](std::int64_t) { return std::int64_t{1792311471987135216}; });
  const auto opened = journal.BeginStart(core::ApplicationStartId{0x3f9a0000000000a1ULL}, 0, 8U);
  if (!opened.ok()) throw std::runtime_error(core::ErrorJson(opened.error()));
  const auto reason = Text(Member(input, "intent"), "transition_reason");
  std::array records{core::JournalRecord{
      core::JournalOperationState{state, std::nullopt, reason.c_str(), {}}, "test"}};
  records[0].sequence = 1U;
  const auto recorded = journal.WriteBatch(records, 0U);
  if (!recorded.failures.empty())
    throw std::runtime_error(
        core::ErrorJson(recorded.failures.front().error));
  const auto page = journal.ReadOperationalEvents(0U);
  if (!page.ok()) throw std::runtime_error(core::ErrorJson(page.error()));
  if (page.value().events.size() != 1U) throw std::logic_error("current typed fixture has no unique event");
  return page.value().events.front();
}

TEST(HeadlessApiCore, NativeV8IoRuleRecordKeepsTypedProducerEnvelopeAndParticipantEvidence) {
  TemporaryDirectory directory;
  HeadlessApiCore core(Config(directory, "api.epoch.1"), Clocks());
  const auto event = NativeCurrentIoRuleEvent(directory);
  const auto payload = content_identity::parse_canonical_json(event.payload_json);
  ASSERT_EQ(Text(payload, "api_version"), "manyforge.operation_journal_record.v11");
  const auto operation = Unsigned(Member(payload, "operation_state"), "operation_id");
  const auto ingest = [&](const CanonicalValue& value, const std::string& digest) {
    return core.IngestOperationEvent(
        event.sequence, event.record_kind, std::nullopt, operation, 1U,
        event.occurred_at_ns, event.occurred_at_utc_ns, value, digest);
  };
  const auto digest = content_identity::sha256_digest(content_identity::canonical_json(payload));
  ASSERT_EQ(digest, event.payload_digest);
  const auto& common = Array(Member(payload, "operation_state"), "participants").front();
  EXPECT_EQ(common.find_object_member("controller_goal_id"), nullptr);
  EXPECT_EQ(common.find_object_member("controller_goal_generation"), nullptr);
  EXPECT_EQ(Member(common, "participant_id"), ParticipantIdValue(2U));
  EXPECT_EQ(Member(common, "command_id"), CommandIdValue(2U));
  EXPECT_EQ(common.find_object_member("command_generation"), nullptr);
  EXPECT_THROW(static_cast<void>(ingest(payload, "sha256:" + std::string(64U, '0'))), OperatorAlarmError);
  for (const std::string old_version : {"v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9"}) {
    const auto invalid_version = JournalField(payload, "api_version", CanonicalValue("manyforge.operation_journal_record." + old_version));
    EXPECT_THROW(static_cast<void>(ingest(invalid_version, content_identity::sha256_digest(
                        content_identity::canonical_json(invalid_version)))), OperatorAlarmError);
  }
  const auto& state = Member(payload, "operation_state");
  const auto& participant = Array(state, "participants").front();
  const auto obsolete_identity = JournalField(payload, "operation_state", JournalField(
      state, "participants", CanonicalValue(CanonicalValue::Array{JournalField(
          participant, "controller_goal_id", Member(participant, "command_id"))})));
  EXPECT_THROW(static_cast<void>(ingest(obsolete_identity, content_identity::sha256_digest(
      content_identity::canonical_json(obsolete_identity)))), OperatorAlarmError);
  for (const bool relabel : {false, true}) {
    auto altered = participant;
    if (relabel) {
      altered = JournalField(altered, "participant_id", ParticipantIdValue(2U, 2U));
    } else {
      auto outcomes = Array(participant, "io_rule_outcomes");
      outcomes.front() = JournalField(outcomes.front(), "terminal_cause", CanonicalValue("invented_cause"));
      altered = JournalField(altered, "io_rule_outcomes", CanonicalValue(std::move(outcomes)));
    }
    const auto invalid = JournalField(payload, "operation_state", JournalField(
        state, "participants", CanonicalValue(CanonicalValue::Array{altered})));
    EXPECT_THROW(static_cast<void>(ingest(invalid, content_identity::sha256_digest(
                        content_identity::canonical_json(invalid)))), OperatorAlarmError);
  }
  // The one current common-row format permits absent optional extensions.
  // Its actual command identity and terminal/capture checks still apply.
  auto without_rules = participant.as_object();
  std::erase_if(without_rules, [](const auto& field) { return field.first == "io_rule_outcomes"; });
  const auto no_extension = JournalField(payload, "operation_state", JournalField(
      state, "participants", CanonicalValue(CanonicalValue::Array{CanonicalValue(std::move(without_rules))})));
  TemporaryDirectory plain_directory;
  HeadlessApiCore plain(Config(plain_directory, "api.epoch.1"), Clocks());
  EXPECT_EQ(Text(plain.IngestOperationEvent(event.sequence, event.record_kind,
      std::nullopt, operation, 1U, event.occurred_at_ns, event.occurred_at_utc_ns, no_extension, content_identity::sha256_digest(
          content_identity::canonical_json(no_extension))), "status"), "ingested");
  EXPECT_EQ(Text(ingest(payload, digest), "status"), "ingested");
  EXPECT_EQ(Text(ingest(payload, digest), "status"), "already_ingested");
  EXPECT_EQ(Unsigned(core.CompleteOperationEventSnapshot(event.sequence), "native_sequence"), event.sequence);

  // An ACK/history successor retains immutable origin revision1.
  // Only chronology relaxes; no prepared/goal/participant identity is relabelled.
  TemporaryDirectory history_directory;
  HeadlessApiCore history_core(Config(history_directory, "api.epoch.1"), Clocks());
  const auto historical = JournalField(payload, "operation_state", JournalField(
      state, "operation_revision", CanonicalValue(2.0)));
  const auto ingest_history = [&](const CanonicalValue& value) {
    return history_core.IngestOperationEvent(
        18U, "state_observed", std::nullopt, operation, 2U,
        595434142274284LL, 1792311471987135217LL, value,
        content_identity::sha256_digest(content_identity::canonical_json(value)));
  };
  auto future_rules = Array(participant, "io_rule_outcomes");
  auto registration = Member(future_rules.front(), "registration");
  registration = JournalField(registration, "scope", JournalField(
      Member(registration, "scope"), "operation_revision", CanonicalValue(3.0)));
  future_rules.front() = JournalField(future_rules.front(), "registration", registration);
  auto future_participant = JournalField(participant, "io_rule_outcomes", CanonicalValue(future_rules));
  const auto future = JournalField(historical, "operation_state", JournalField(
      Member(historical, "operation_state"), "participants",
      CanonicalValue(CanonicalValue::Array{future_participant})));
  EXPECT_THROW(static_cast<void>(ingest_history(future)), OperatorAlarmError);
  const auto historical_wrong_goal = JournalField(historical, "operation_state", JournalField(
      Member(historical, "operation_state"), "participants", CanonicalValue(CanonicalValue::Array{
          JournalField(participant, "command_id", CommandIdValue(2U, 1U, 2U))})));
  EXPECT_THROW(static_cast<void>(ingest_history(historical_wrong_goal)), OperatorAlarmError);
  EXPECT_EQ(Text(ingest_history(historical), "status"), "ingested");
  EXPECT_EQ(Text(ingest_history(historical), "status"), "already_ingested");
  EXPECT_EQ(Unsigned(history_core.CompleteOperationEventSnapshot(18U), "native_sequence"), 18U);
}

} // namespace manyforge::headless


namespace manyforge::headless {
TEST(HeadlessApiCore,
     SealedLogicalOutputsJoinAlarmRegistryAndInputOnlyAddsNoResources) {
  TemporaryDirectory directory;
  const auto package = directory.path() / "io-package";
  ASSERT_TRUE(std::filesystem::create_directory(package));
  const auto output = deployment::test::materialize_boolean_io_retained_fixture(
                          package, true, true)
                          .bundle;
  const auto input = deployment::test::materialize_boolean_io_retained_fixture(
                         package, true, false)
                         .bundle;
  ASSERT_TRUE(output);
  ASSERT_TRUE(input);
  ASSERT_TRUE(output->value().cell_graph.control_bindings.empty());
  ASSERT_TRUE(input->value().cell_graph.control_bindings.empty());
  const auto catalog =
      deployment::ResolveRetainedIoSignalCatalog(output->value().cell_graph);
  ASSERT_TRUE(catalog.ok()) << core::ErrorJson(catalog.error());
  std::set<std::string> outputs;
  for (const auto &row : catalog.value())
    if (row.descriptor.output_resource)
      outputs.insert(row.descriptor.output_resource->value());
  ASSERT_EQ(outputs.size(), 1U);
  const auto resource = *outputs.begin();
  const auto input_catalog =
      deployment::ResolveRetainedIoSignalCatalog(input->value().cell_graph);
  ASSERT_TRUE(input_catalog.ok()) << core::ErrorJson(input_catalog.error());
  ASSERT_FALSE(input_catalog.value().empty());
  for (const auto &row : input_catalog.value())
    ASSERT_FALSE(row.descriptor.output_resource);
  auto config = Config(directory, "api.epoch.io-registry", package);
  config.cell_id = output->value().cell_graph.cell_id.value();
  HeadlessApiCore core(config, Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *output);
  const auto failure = TypedErrorValue("execution_aborted");
  const auto ingest = [&](const std::uint64_t operation,
                          std::uint64_t sequence) {
    const auto payload =
        OperationJournalPayload("state_observed", "failed", failure,
                                std::nullopt, resource, operation);
    EXPECT_EQ(
        Text(core.IngestOperationEvent(
                 sequence, "state_observed", std::nullopt, operation, 1U,
                 static_cast<std::int64_t>(100U + sequence),
                 1792317600000000000LL, payload,
                 content_identity::sha256_digest(
                     content_identity::canonical_json(payload))),
             "status"),
        "ingested");
    static_cast<void>(core.CompleteOperationEventSnapshot(sequence));
    static_cast<void>(ObserveOperationRow(core, payload));
  };
  ingest(1U, 1U);
  EXPECT_TRUE(RefusedSubjects(core.AlarmSnapshot()).empty());
  const auto alarms = core.AlarmSnapshot();
  const auto &alarm = OnlyAlarm(alarms);
  EXPECT_EQ(Text(Member(alarm, "subject"), "subject_id"), "1");
  EXPECT_EQ(Text(alarm, "lifecycle_state"), "active_unacknowledged");
  // A new input-only publication owns no logical output. Existing history
  // survives, while a new activation naming that removed output is refused.
  PublishActiveConfiguration(manager_status, *input);
  ingest(2U, 2U);
  EXPECT_EQ(RefusedSubjects(core.AlarmSnapshot()), (std::set<std::string>{"2"}));
}

/// Manager's value for `bundle` with `inventory` as its published alarm
/// resource inventory (OD-641).
CanonicalValue ManagerPayloadWithInventory(const deployment::RetainedBundle &bundle,
                                           const CanonicalValue &inventory) {
  const auto payload = ManagerPayloadFor(bundle);
  return JournalField(payload, "active",
                      JournalField(Member(payload, "active"), "alarm_resources", inventory));
}

CanonicalValue InventoryOf(std::vector<std::string> ids) {
  CanonicalValue::Array values;
  for (auto &id : ids) values.emplace_back(std::move(id));
  return CanonicalValue(CanonicalValue::Object{
      {"resource_ids", CanonicalValue(std::move(values))}});
}

/// One failed operation naming `resource`, ingested and observed in the
/// operations table (a resource-scoped activation).
void ObserveScopedFailure(HeadlessApiCore &core, const std::uint64_t operation,
                          const std::string &resource) {
  const auto payload =
      OperationJournalPayload("state_observed", "failed",
                              TypedErrorValue("execution_aborted"),
                              std::nullopt, resource, operation);
  EXPECT_EQ(Text(core.IngestOperationEvent(
                     operation, "state_observed", std::nullopt, operation, 1U,
                     static_cast<std::int64_t>(100U + operation),
                     1792317600000000000LL, payload,
                     content_identity::sha256_digest(
                         content_identity::canonical_json(payload))),
                 "status"),
            "ingested");
  static_cast<void>(core.CompleteOperationEventSnapshot(operation));
  static_cast<void>(ObserveOperationRow(core, payload));
}

/// True while the owner names its alarm resource registry unavailable.
bool RegistryUnavailable(HeadlessApiCore &core) {
  const auto snapshot = core.AlarmSnapshot();
  return Member(Member(snapshot, "health"), "details")
             .find_object_member("operator_alarm_resource_registry_unavailable") != nullptr;
}

std::uint64_t RegistryReplacements(HeadlessApiCore &core) {
  return Unsigned(Member(core.AlarmMetrics(), "totals"),
                  "resource_registry_replacements");
}

// OD-641: the registry is the inventory Manager publishes with the active
// identity, installed from the mirrored value; the bundle is never read for
// it (the Headless package here does not even hold it).
TEST(HeadlessApiCore, AlarmRegistryIsInstalledFromTheMirroredInventoryWithoutABundleRead) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto &bundle = *configurations.single;
  const auto bound = ResourceIds(bundle).front();
  HeadlessApiCore core(Config(directory, "api.epoch.od641"), Clocks());
  ManagerStatusFeed manager_status(core);
  // Before the first publication the registry is empty.
  ObserveScopedFailure(core, 1U, "probe.output");
  EXPECT_EQ(RefusedSubjects(core.AlarmSnapshot()), (std::set<std::string>{"1"}));
  EXPECT_EQ(RegistryReplacements(core), 0U);
  // Published: installed from the frame, and the refused activation
  // reconsidered against it.
  const auto published = ManagerPayloadWithInventory(bundle, InventoryOf({"probe.output"}));
  manager_status.Section("manager", published);
  EXPECT_TRUE(RefusedSubjects(core.AlarmSnapshot()).empty());
  EXPECT_EQ(RegistryReplacements(core), 1U);
  // The bundle's own resource is not in the published inventory: refused.
  ObserveScopedFailure(core, 2U, bound);
  EXPECT_EQ(RefusedSubjects(core.AlarmSnapshot()), (std::set<std::string>{"2"}));
  // An identical republication changes nothing.
  manager_status.Section("manager", published);
  static_cast<void>(core.RuntimeSnapshot());
  EXPECT_EQ(RegistryReplacements(core), 1U);
  EXPECT_EQ(RefusedSubjects(core.AlarmSnapshot()), (std::set<std::string>{"2"}));
  EXPECT_FALSE(RegistryUnavailable(core));
}

/// The typed inventory Manager publishes when it cannot compute one.
CanonicalValue FailedInventory() {
  auto failure = core::MakeError(core::error_codes::kOperatorAlarmResourceRegistryUnavailable);
  failure.producer = "component_manager";
  return CanonicalValue(CanonicalValue::Object{
      {"error", core::ErrorCanonicalValue(failure)}});
}

// OD-641: an inventory Manager could not compute is published typed; the
// registry is then named unavailable (owner health) until a configuration
// with an inventory is published.
TEST(HeadlessApiCore, AnUncomputableInventoryMarksTheAlarmRegistryUnavailable) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.od641"), Clocks());
  ManagerStatusFeed manager_status(core);
  manager_status.Section("manager",
                         ManagerPayloadWithInventory(*configurations.single, FailedInventory()));
  EXPECT_TRUE(RegistryUnavailable(core));
  EXPECT_EQ(Text(Member(core.AlarmSnapshot(), "health"), "state"), "unavailable");
  // Installed with no admitted resource.
  EXPECT_EQ(RegistryReplacements(core), 1U);
  PublishActiveConfiguration(manager_status, *configurations.dual);
  EXPECT_FALSE(RegistryUnavailable(core));
  EXPECT_EQ(RegistryReplacements(core), 2U);
}

// OD-641: a configuration published with a failed inventory replaces the
// previous one's scope: a new activation naming a resource of the previous
// configuration is refused against the new one, while an alarm admitted
// under the previous configuration still returns to normal. The next healthy
// publication admits again.
TEST(HeadlessApiCore, AFailedInventoryWithdrawsThePreviousConfigurationsScope) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto resources = ResourceIds(*configurations.dual);
  ASSERT_GE(resources.size(), 2U);
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.od641"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.dual);
  ObserveScopedFailure(core, 1U, resources.front());
  EXPECT_TRUE(RefusedSubjects(core.AlarmSnapshot()).empty());

  manager_status.Section("manager",
                         ManagerPayloadWithInventory(*configurations.single, FailedInventory()));
  EXPECT_TRUE(RegistryUnavailable(core));
  // A new activation naming the previous configuration's other resource is
  // refused, typed, and judged against the failed configuration.
  const auto retained = OperationJournalPayload(
      "state_observed", "failed", TypedErrorValue("execution_aborted"),
      std::nullopt, resources.front(), 1U);
  const auto refused = OperationJournalPayload(
      "state_observed", "failed", TypedErrorValue("execution_aborted"),
      std::nullopt, resources.back(), 2U);
  EXPECT_EQ(Text(core.IngestOperationEvent(
                     2U, "state_observed", std::nullopt, 2U, 1U, 102,
                     1792317600000000000LL, refused,
                     content_identity::sha256_digest(
                         content_identity::canonical_json(refused))),
                 "status"),
            "ingested");
  static_cast<void>(core.CompleteOperationEventSnapshot(2U));
  static_cast<void>(ObserveOperationTable(
      core, {OperationTableEntry(Member(retained, "operation_state")),
             OperationTableEntry(Member(refused, "operation_state"))}));
  const auto withdrawn = core.AlarmSnapshot();
  EXPECT_EQ(RefusedSubjects(withdrawn), (std::set<std::string>{"2"}));
  const auto *scope = ScopeAlarm(withdrawn);
  ASSERT_NE(scope, nullptr);
  EXPECT_EQ(Text(Member(Member(*scope, "correlations"), "active_configuration"),
                 "retained_bundle_id"),
            Text(Member(ManagerPayloadFor(*configurations.single), "active"),
                 "retained_bundle_id"));
  EXPECT_EQ(Unsigned(Member(core.AlarmMetrics(), "totals"), "scope_rejections"), 1U);

  // The fault admitted under the previous configuration returns to normal.
  static_cast<void>(ObserveOperationTable(
      core, {OperationTableEntry(Member(refused, "operation_state"))}));
  const auto returned = core.AlarmSnapshot();
  bool found = false;
  for (const auto &alarm : Array(returned, "alarms")) {
    if (Text(alarm, "definition_id") == "manyforge.motion.execution_fault" &&
        Text(Member(alarm, "subject"), "subject_id") == "1") {
      found = true;
      EXPECT_EQ(Text(alarm, "lifecycle_state"), "returned_unacknowledged");
    }
  }
  EXPECT_TRUE(found);
  EXPECT_EQ(RefusedSubjects(returned), (std::set<std::string>{"2"}));

  // A healthy publication restores admission: the refused fault is admitted.
  PublishActiveConfiguration(manager_status, *configurations.dual);
  EXPECT_FALSE(RegistryUnavailable(core));
  const auto recovered = core.AlarmSnapshot();
  EXPECT_TRUE(RefusedSubjects(recovered).empty());
  bool admitted = false;
  for (const auto &alarm : Array(recovered, "alarms")) {
    if (Text(alarm, "definition_id") == "manyforge.motion.execution_fault" &&
        Text(Member(alarm, "subject"), "subject_id") == "2") {
      admitted = true;
      EXPECT_EQ(Text(alarm, "lifecycle_state"), "active_unacknowledged");
    }
  }
  EXPECT_TRUE(admitted);
}

// OD-641 closes the mgr-r1 window: an activation submitted right after a new
// publication reached the mirror is judged against that publication's
// inventory, with no read or refresh in between.
TEST(HeadlessApiCore, AnActivationRightAfterAPublicationIsJudgedAgainstItsInventory) {
  TemporaryDirectory directory;
  const auto configurations = LoadRegistryConfigurations();
  const auto single = ResourceIds(*configurations.single);
  std::vector<std::string> added;
  for (const auto &resource : ResourceIds(*configurations.dual))
    if (std::find(single.begin(), single.end(), resource) == single.end())
      added.push_back(resource);
  ASSERT_FALSE(added.empty());
  HeadlessApiCore core(RegistryConfig(directory, "api.epoch.od641"), Clocks());
  ManagerStatusFeed manager_status(core);
  PublishActiveConfiguration(manager_status, *configurations.single);
  ObserveScopedFailure(core, 1U, single.front());
  PublishActiveConfiguration(manager_status, *configurations.dual);
  ObserveScopedFailure(core, 2U, added.front());
  EXPECT_TRUE(RefusedSubjects(core.AlarmSnapshot()).empty());
  // And back: the removed resource is refused at once.
  PublishActiveConfiguration(manager_status, *configurations.single);
  ObserveScopedFailure(core, 3U, added.front());
  EXPECT_EQ(RefusedSubjects(core.AlarmSnapshot()), (std::set<std::string>{"3"}));
}


} // namespace manyforge::headless
