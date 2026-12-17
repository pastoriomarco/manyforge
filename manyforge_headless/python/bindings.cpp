#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/deployment_authoring.hpp>
#include <manyforge_deployment/expression.hpp>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "gateway_py_convert.hpp"
#include "manyforge_headless/gateway_events.hpp"
#include "manyforge_headless/headless_api_core.hpp"
#include "manyforge_headless/history_link.hpp"
#include "manyforge_headless/history_records.hpp"
#include "manyforge_headless/node_availability_join.hpp"
#include "manyforge_headless/run_readiness.hpp"

namespace py = pybind11;

namespace manyforge::headless::gateway {
// Defined in gateway_bindings.cpp, gateway_event_bindings.cpp and
// program_link_bindings.cpp.
void RegisterGateway(py::module_ &module);
void RegisterGatewayEvents(py::module_ &module);
void RegisterProgramLink(py::module_ &module);
// engine_link_bindings.cpp: the model receiver's end of L3 (S2.6).
void RegisterModelReceiver(py::module_ &module);
}  // namespace manyforge::headless::gateway

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using gateway::python::ToPython;
namespace deployment = manyforge::deployment;

py::dict
DeploymentDraftValue(const deployment::CompiledDeploymentDraft &compiled) {
  py::dict result;
  result["canonical_json"] = compiled.canonical_json;
  result["deployment_revision"] = compiled.deployment_revision;
  result["graph_revision"] = compiled.graph_revision;
  return result;
}

py::dict CompileDeploymentDraft(const std::string &source) {
  const auto compiled = [&]() {
    py::gil_scoped_release release;
    return deployment::compile_deployment_draft(source);
  }();
  return DeploymentDraftValue(compiled);
}

constexpr std::string_view kProducer = "headless_api";

/// The boundary names itself on an error it builds here.
core::ErrorDTO BoundaryError(core::ErrorDTO error) {
  error.producer = std::string(kProducer);
  return error;
}

/// The refusal envelope: the typed error in its one JSON form.
CanonicalValue ErrorValue(core::ErrorDTO error) {
  return CanonicalValue(CanonicalValue::Object{
      {"error", core::ErrorCanonicalValue(error)},
      {"ok", CanonicalValue(false)},
  });
}

template <typename Callback> std::string Invoke(Callback &&callback) {
  try {
    auto value = callback();
    return content_identity::canonical_json(
        CanonicalValue(CanonicalValue::Object{
            {"ok", CanonicalValue(true)},
            {"value", std::move(value)},
        }));
  } catch (const RuntimeSnapshotError &error) {
    return content_identity::canonical_json(ErrorValue(BoundaryError(
        core::ProblemError(error.problem())
            .Within("runtime_snapshot")
            .AsError("headless_runtime_snapshot_unavailable"))));
  } catch (const ManagerStatusStreamError &error) {
    // The status frame's typed error whole (code, reason, details, cause,
    // outside text); the boundary names an empty producer.
    return content_identity::canonical_json(
        ErrorValue(core::CauseOf(error, "headless_api_internal_failure",
                                 kProducer)));
  } catch (const manyforge::core::TypedError &error) {
    // A typed error keeps its code, reason, details and cause across the
    // Python boundary; an empty producer is the boundary's name.
    return content_identity::canonical_json(
        ErrorValue(core::CauseOf(error, "headless_api_internal_failure",
                                 kProducer)));
  } catch (const std::exception &error) {
    return content_identity::canonical_json(
        ErrorValue(core::CauseOf(error, "headless_api_internal_failure",
                                 kProducer)));
  } catch (...) {
    return content_identity::canonical_json(ErrorValue(BoundaryError(
        manyforge::core::MakeError("headless_api_internal_failure",
                                   manyforge::core::ErrorReason::unknown_failure))));
  }
}

CanonicalValue ParseArgument(const std::string &text) {
  return content_identity::parse_canonical_json(
      text, content_identity::CanonicalJsonParseLimits{
                content_identity::kMaximumCanonicalJsonBytes,
                content_identity::kMaximumCanonicalJsonDepth,
                content_identity::kMaximumCanonicalJsonNodes});
}

/// RunReadiness through the one C++ rule (S1.10): canonical JSON in, the
/// Invoke envelope out. `cycle` is {state, resume_halt_allowed} or
/// {unknown: <code>}.
std::string RunReadinessBinding(const std::string &component_model,
                                const std::string &cycle,
                                const std::string &applied_status,
                                const bool manual_operation_in_progress) {
  return Invoke([&] {
    const auto cycle_value = ParseArgument(cycle);
    RunReadinessCycle facts = RunCycleUnknown{};
    if (const auto *unknown = cycle_value.find_object_member("unknown")) {
      facts = RunCycleUnknown{unknown->as_string()};
    } else {
      facts = RunCycleFacts{
          cycle_value.find_object_member("state")->as_string(),
          cycle_value.find_object_member("resume_halt_allowed")->as_bool()};
    }
    return RunReadiness(ParseArgument(component_model), facts,
                        ParseArgument(applied_status),
                        manual_operation_in_progress);
  });
}

/// RunReadiness's two input reads (S1.10), the Manager's own: the cycle facts
/// of a Program cycle status, and whether a manual operation is resident.
std::string RunCycleFactsBinding(const std::string &program_cycle) {
  return Invoke([&] {
    const auto facts = RunCycleFactsOf(ParseArgument(program_cycle));
    return CanonicalValue(CanonicalValue::Object{
        {"resume_halt_allowed", CanonicalValue(facts.resume_halt_allowed)},
        {"state", CanonicalValue(facts.state)}});
  });
}

std::string ManualOperationResidentBinding(const std::string &control_state) {
  return Invoke([&] {
    return CanonicalValue(ManualOperationResident(ParseArgument(control_state)));
  });
}

/// The Manager's History service (S1.10b: its store, writer and
/// `manager-history.sock`) for the test fixtures of Headless's Python
/// package, which run a native core without a Manager.
class HistoryService final {
public:
  HistoryService(const std::string &manager_run_root,
                 const std::string &historian_directory,
                 const std::string &application_start_id)
      : store_(std::make_shared<SqliteEventHistoryStore>(historian_directory,
                                                         application_start_id)),
        historian_(store_) {
    const auto path =
        (std::filesystem::path(manager_run_root) / std::string(kManagerHistorySocketName))
            .string();
    sockaddr_un address{};
    if (path.size() >= sizeof(address.sun_path))
      throw std::invalid_argument("the History socket path is too long");
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    static_cast<void>(::unlink(path.c_str()));
    listening_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (listening_ < 0 ||
        ::bind(listening_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 ||
        ::chmod(path.c_str(), 0600) != 0 || ::listen(listening_, 16) != 0)
      throw std::runtime_error("cannot serve the History socket");
    path_ = path;
    server_ = std::make_unique<HistoryServer>(listening_, store_, historian_,
                                             application_start_id);
    server_->Start();
  }
  ~HistoryService() { Close(); }
  void Close() {
    if (server_ == nullptr) return;
    server_->Close();
    server_.reset();
    historian_.Shutdown();
    store_->Close();
    ::close(listening_);
    static_cast<void>(::unlink(path_.c_str()));
  }

private:
  std::shared_ptr<SqliteEventHistoryStore> store_;
  AsyncEventHistorian historian_;
  int listening_{-1};
  std::string path_;
  std::unique_ptr<HistoryServer> server_;
};

/// One activity record from its facts, by the one C++ builder
/// (history_records.hpp, S1.10b).
template <CanonicalValue (*Builder)(const CanonicalValue &)>
std::string ActivityRecordBinding(const std::string &facts) {
  return Invoke([&] { return Builder(ParseArgument(facts)); });
}

/// The node-availability join (S1.10): the projected rows, or its refusal as
/// its typed error (`program_node_availability_stale`).
std::string JoinNodeAvailabilityBinding(const std::string &environment,
                                        const std::string &availability,
                                        const std::string &applied,
                                        const std::string &installed_environment_digest) {
  std::optional<std::string> refusal;
  auto envelope = Invoke([&] {
    try {
      return CanonicalValue(JoinNodeAvailability(ParseArgument(environment),
                                                 ParseArgument(availability),
                                                 ParseArgument(applied),
                                                 installed_environment_digest));
    } catch (const NodeAvailabilityRefusal &error) {
      refusal = content_identity::canonical_json(ErrorValue(error.error()));
      return CanonicalValue(nullptr);
    }
  });
  return refusal.has_value() ? *refusal : envelope;
}

py::dict AssetError(core::ErrorDTO error) {
  py::dict result;
  result["error"] = ToPython(core::ErrorCanonicalValue(error));
  result["ok"] = py::bool_(false);
  return result;
}

template <typename Callback> py::dict InvokeAsset(Callback &&callback) {
  try {
    ViewerModelAsset asset = [&callback]() {
      py::gil_scoped_release release;
      return callback();
    }();
    const auto logical_uri = asset.logical_uri();
    const CanonicalValue metadata(CanonicalValue::Object{
        {"asset_kind", CanonicalValue(std::string(asset.asset_kind()))},
        {"byte_size", CanonicalValue(static_cast<double>(asset.byte_size()))},
        {"cell_id", CanonicalValue(std::string(asset.cell_id()))},
        {"content_digest", CanonicalValue(asset.content_digest().value())},
        {"graph_revision", CanonicalValue(std::string(asset.graph_revision()))},
        {"logical_uri", logical_uri.has_value()
                            ? CanonicalValue(std::string(*logical_uri))
                            : CanonicalValue(nullptr)},
        {"media_type", CanonicalValue(std::string(asset.media_type()))},
        {"product_contract_id",
         CanonicalValue(asset.product_contract_id().value())},
        {"product_contract_revision",
         CanonicalValue(asset.product_contract_revision().value())},
        {"product_id", CanonicalValue(asset.product_id().value())},
        {"retained_bundle_id",
         CanonicalValue(asset.retained_bundle_id().value())},
        {"schema_version",
         CanonicalValue(std::string(kViewerModelAssetSchemaVersion))},
        {"viewer_model_revision",
         CanonicalValue(asset.viewer_model_revision().value())},
    });
    py::dict result;
    result["bytes"] = py::bytes(asset.bytes().data(), asset.bytes().size());
    result["metadata"] = py::str(content_identity::canonical_json(metadata));
    result["ok"] = py::bool_(true);
    return result;
  } catch (const manyforge::core::TypedError &error) {
    // An empty producer is the boundary's name (same as Invoke).
    return AssetError(core::CauseOf(error, "headless_api_internal_failure",
                                    kProducer));
  } catch (const std::exception &error) {
    return AssetError(core::CauseOf(error, "headless_api_internal_failure",
                                    kProducer));
  } catch (...) {
    return AssetError(BoundaryError(manyforge::core::MakeError(
        "headless_api_internal_failure",
        manyforge::core::ErrorReason::unknown_failure)));
  }
}

AlarmLifecycleState ParseState(const std::string_view state) {
  if (state == "active_unacknowledged") {
    return AlarmLifecycleState::kActiveUnacknowledged;
  }
  if (state == "active_acknowledged") {
    return AlarmLifecycleState::kActiveAcknowledged;
  }
  if (state == "returned_unacknowledged") {
    return AlarmLifecycleState::kReturnedUnacknowledged;
  }
  if (state == "returned_acknowledged") {
    return AlarmLifecycleState::kReturnedAcknowledged;
  }
  throw OperatorAlarmError(
      manyforge::core::ProblemError("states",
                                    manyforge::core::ProblemKind::unsupported)
          .AsError("operator_alarm_state_filter_invalid"));
}

std::set<AlarmLifecycleState>
ParseStates(const std::vector<std::string> &states) {
  std::set<AlarmLifecycleState> result;
  for (const auto &state : states) {
    result.insert(ParseState(state));
  }
  return result;
}

AlarmSnapshotOrdering ParseOrdering(const std::string_view ordering) {
  if (ordering == "default") {
    return AlarmSnapshotOrdering::kDefault;
  }
  if (ordering == "attention_newest") {
    return AlarmSnapshotOrdering::kAttentionNewest;
  }
  throw OperatorAlarmError(
      manyforge::core::ProblemError("ordering",
                                    manyforge::core::ProblemKind::unsupported)
          .AsError("operator_alarm_ordering_invalid"));
}

class HeadlessApiBridge final {
public:
  HeadlessApiBridge(std::string install_root,
                    std::string artifact_root,
                    std::string node_catalog_path,
                    std::string node_environment_manifest_path,
                    std::string alarm_catalog_path,
                    std::string historian_directory, std::string cell_id,
                    std::string owner_id,
                    std::string application_start_id,
                    const std::uint64_t freshness_milliseconds,
                    const std::optional<std::size_t> historian_queue_capacity,
                    std::string history_socket_root)
      : core_(std::make_unique<HeadlessApiCore>(HeadlessApiCoreConfig{
            std::move(install_root),
            std::move(artifact_root),
            std::move(node_catalog_path),
            std::move(node_environment_manifest_path),
            std::move(alarm_catalog_path),
            std::move(historian_directory),
            std::move(cell_id),
            std::move(owner_id),
            std::move(application_start_id),
            RuntimeSnapshotFreshnessPolicy{
                MillisecondsToNanoseconds(freshness_milliseconds),
            },
            historian_queue_capacity.value_or(kDefaultHistorianQueueCapacity),
            std::move(history_socket_root),
        })) {}

  std::string RuntimeSnapshot() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->RuntimeSnapshot(); });
  }

  // OD-216: the Manager status stream's follower feeds the one mirror.
  std::string ApplyManagerStatusFrame(const py::bytes &frame) {
    std::string bytes = frame;
    py::gil_scoped_release release;
    return Invoke(
        [this, &bytes]() { return core_->ApplyManagerStatusFrame(bytes); });
  }

  bool MarkManagerStatusDisconnected() {
    py::gil_scoped_release release;
    return core_->MarkManagerStatusDisconnected();
  }

  std::optional<std::pair<std::string, std::string>> ViewerPoseSources() {
    py::gil_scoped_release release;
    return core_->ViewerPoseSources();
  }

  std::optional<std::string> HistoryWatermark() {
    py::gil_scoped_release release;
    return core_->HistoryWatermark();
  }

  std::optional<std::string> LogicalSceneActiveProjection() {
    py::gil_scoped_release release;
    return core_->LogicalSceneActiveProjection();
  }

  std::string NodeEnvironmentProjection() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->NodeEnvironmentProjection(); });
  }

  std::string SourceModelProjection() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->SourceModelProjection(); });
  }

  std::string SourceModelContext() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->SourceModelContext(); });
  }

  std::string AssistantModeContext(std::string mode_id) {
    py::gil_scoped_release release;
    return Invoke([this, mode_id = std::move(mode_id)]() {
      return core_->AssistantModeContext(mode_id);
    });
  }

  std::string ProgramFrameFacts(std::string identities_json) {
    py::gil_scoped_release release;
    return Invoke([this, identities_json = std::move(identities_json)]() {
      return core_->ProgramFrameFacts(ParseArgument(identities_json));
    });
  }

  std::string LookupComponentFrame(std::string request_json) {
    py::gil_scoped_release release;
    return Invoke([this, request_json = std::move(request_json)]() {
      CanonicalValue request;
      try {
        request = deployment::parse_strict_json_model_yaml(request_json).root();
      } catch (const deployment::ArtifactCodecError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "request", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("component_frame_lookup_invalid",
                         manyforge::core::ErrorReason::parse, kProducer));
      } catch (const std::exception &error) {
        throw OperatorAlarmError(
            manyforge::core::CauseOf(error, "component_frame_lookup_invalid",
                                     kProducer,
                                     manyforge::core::ErrorReason::parse));
      }
      try {
        return core_->LookupComponentFrame(std::move(request));
      } catch (const OperatorAlarmError &) {
        throw;
      } catch (const std::exception &error) {
        // The wrapper code stays; a typed error of another code becomes its
        // cause (C18) instead of replacing it.
        auto cause = manyforge::core::CauseOf(
            error, "component_frame_lookup_invalid", kProducer);
        if (cause.code == "component_frame_lookup_invalid") {
          throw OperatorAlarmError(std::move(cause));
        }
        auto failure =
            manyforge::core::MakeError("component_frame_lookup_invalid");
        failure.producer = std::string(kProducer);
        manyforge::core::SetCause(failure, std::move(cause));
        throw OperatorAlarmError(std::move(failure));
      }
    });
  }

  py::dict ViewerModelUrdf() {
    return InvokeAsset([this]() { return core_->ViewerModelUrdf(); });
  }

  py::dict ViewerModelResource(std::string expected_retained_bundle_id,
                               std::string logical_uri) {
    return InvokeAsset(
        [this,
         expected_retained_bundle_id = std::move(expected_retained_bundle_id),
         logical_uri = std::move(logical_uri)]() {
          return core_->ViewerModelResource(expected_retained_bundle_id,
                                            logical_uri);
        });
  }

  std::string AssistantModeIndex() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->AssistantModeIndex(); });
  }

  std::string AssistantModeProjection(std::string mode_id) {
    py::gil_scoped_release release;
    return Invoke([this, mode_id = std::move(mode_id)]() {
      return core_->AssistantModeProjection(mode_id);
    });
  }

  std::string AlarmSnapshot(const std::optional<std::size_t> limit,
                            const std::vector<std::string> &states,
                            const std::string &ordering) {
    py::gil_scoped_release release;
    return Invoke([this, limit, states, ordering]() {
      return core_->AlarmSnapshot(limit, ParseStates(states),
                                  ParseOrdering(ordering));
    });
  }

  std::string AlarmMetrics() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->AlarmMetrics(); });
  }

  std::string OperatorAlarmMotionAttention() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->OperatorAlarmMotionAttention(); });
  }

  std::string RefreshAlarmSources() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->RefreshAlarmSources(); });
  }

  std::string Acknowledge(
      std::string condition_id, std::string activation_id,
      const std::uint64_t expected_record_revision, std::string request_key,
      std::string source_label, std::string transport, std::string assurance,
      std::optional<std::string> principal_id,
      std::optional<std::string> client_address,
      std::optional<std::string> request_id,
      std::optional<std::string> reason, const bool confirmed) {
    AlarmCallerAttribution caller{
        std::move(request_key), std::move(source_label), std::move(transport),
        std::move(assurance),   std::move(principal_id),
        std::move(client_address), std::move(request_id)};
    py::gil_scoped_release release;
    return Invoke([this, condition_id = std::move(condition_id),
                   activation_id = std::move(activation_id),
                   expected_record_revision, caller = std::move(caller),
                   reason = std::move(reason), confirmed]() mutable {
      return core_->AcknowledgeAlarm(
          std::move(condition_id), std::move(activation_id),
          expected_record_revision, std::move(caller), std::move(reason),
          confirmed);
    });
  }

  std::string AcknowledgeAll(
      const std::vector<std::tuple<std::string, std::string, std::uint64_t>>
          &raw_members,
      const std::uint64_t expected_generation, std::string request_key,
      std::string source_label, std::string transport, std::string assurance,
      std::optional<std::string> principal_id,
      std::optional<std::string> client_address,
      std::optional<std::string> request_id,
      std::optional<std::string> reason, const bool confirmed) {
    std::vector<AlarmAcknowledgementMember> members;
    members.reserve(raw_members.size());
    for (const auto &[condition_id, activation_id, record_revision] :
         raw_members) {
      members.push_back({condition_id, activation_id, record_revision});
    }
    AlarmCallerAttribution caller{
        std::move(request_key), std::move(source_label), std::move(transport),
        std::move(assurance),   std::move(principal_id),
        std::move(client_address), std::move(request_id)};
    py::gil_scoped_release release;
    return Invoke([this, members = std::move(members), expected_generation,
                   caller = std::move(caller), reason = std::move(reason),
                   confirmed]() mutable {
      return core_->AcknowledgeAllAlarms(std::move(members),
                                         expected_generation, std::move(caller),
                                         std::move(reason), confirmed);
    });
  }

  std::string History(const std::optional<std::int64_t> start_ns,
                      const std::optional<std::int64_t> end_ns,
                      const std::vector<std::string> &components,
                      const std::vector<std::string> &event_types,
                      const std::optional<std::uint64_t> before_sequence,
                      const std::size_t limit,
                      const std::optional<std::uint64_t> after_sequence) {
    HistorianQuery query{
        start_ns,
        end_ns,
        std::set<std::string>(components.begin(), components.end()),
        std::set<std::string>(event_types.begin(), event_types.end()),
        before_sequence,
        limit};
    query.after_sequence = after_sequence;
    py::gil_scoped_release release;
    return Invoke([this, query = std::move(query)]() {
      return core_->HistoryPage(query);
    });
  }

  std::string HistoryQuery(const std::optional<std::int64_t> start_ns,
                             const std::optional<std::int64_t> end_ns,
                             const std::vector<std::string> &components,
                             const std::vector<std::string> &event_types,
                             const std::optional<std::uint64_t> before_sequence,
                             const std::size_t limit,
                             const std::optional<std::int64_t> start_utc_ns,
                             const std::optional<std::int64_t> end_utc_ns,
                             const std::vector<std::string> &severities,
                             const std::map<std::string, std::string> &correlations,
                             const std::optional<std::string> &alarm_phase,
                             const std::string &search,
                             const std::optional<std::string> &clock_owner,
                             const bool full_records,
                             const std::optional<std::uint64_t> capture_id,
                             const std::optional<std::string> &application_start_id,
                             const std::optional<std::string> &retention_class,
                             const std::optional<std::uint64_t> after_sequence) {
    HistorianQuery query{
        start_ns,
        end_ns,
        std::set<std::string>(components.begin(), components.end()),
        std::set<std::string>(event_types.begin(), event_types.end()),
        before_sequence,
        limit, start_utc_ns, end_utc_ns, std::set<std::string>(severities.begin(), severities.end()), correlations, alarm_phase, search, clock_owner,
        capture_id, application_start_id, retention_class, after_sequence};
    py::gil_scoped_release release;
    return Invoke([this, query = std::move(query), full_records]() {
      return core_->HistoryQueryPage(query, full_records);
    });
  }

  std::string HistoryCaptures(const std::optional<std::uint64_t> before_capture_id,
                              const std::size_t limit) {
    py::gil_scoped_release release;
    return Invoke([&] { return core_->HistoryCapturePage(before_capture_id, limit); });
  }

  std::string HistoryDiscovery(const std::string &kind, const std::string &after, std::size_t limit,
                               const std::optional<std::string> &application_start_id) {
    py::gil_scoped_release release;
    return Invoke([&] { return core_->HistoryDiscovery(kind, after, limit, application_start_id); });
  }

  std::string HistorianHealth() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->HistorianHealth(); });
  }

  std::string HistoryDetail(const std::uint64_t sequence) {
    py::gil_scoped_release release;
    return Invoke(
        [this, sequence]() { return core_->HistoryDetail(sequence); });
  }

  std::string HistoryEvent(const std::string &event_id) {
    py::gil_scoped_release release;
    return Invoke(
        [this, &event_id]() { return core_->HistoryEvent(event_id); });
  }

  std::string
  RecordClientIncident(std::string incident_id, std::string incident_kind,
                       std::string phase,
                       const std::optional<std::uint64_t> control_session_number,
                       std::string client_incarnation, std::string source_label,
                       std::string reason_code,
                       const std::uint64_t occurrence_count,
                       const std::optional<std::uint64_t> maximum_delay_ns,
                       const std::uint64_t first_observed_ns,
                       const std::uint64_t last_observed_ns,
                       std::map<std::string, std::string> causal_context) {
    py::gil_scoped_release release;
    return Invoke(
        [this, incident_id = std::move(incident_id),
         incident_kind = std::move(incident_kind), phase = std::move(phase),
         control_session_number,
         client_incarnation = std::move(client_incarnation),
         source_label = std::move(source_label),
         reason_code = std::move(reason_code), occurrence_count,
         maximum_delay_ns, first_observed_ns, last_observed_ns,
         causal_context = std::move(causal_context)]() mutable {
          return core_->RecordClientIncident(
              std::move(incident_id), std::move(incident_kind),
              std::move(phase), control_session_number,
              std::move(client_incarnation), std::move(source_label),
              std::move(reason_code), occurrence_count, maximum_delay_ns,
              first_observed_ns, last_observed_ns, std::move(causal_context));
        });
  }

  std::string RecordRequestRejections(std::optional<std::string> source,
                                      const std::uint64_t window_start_ns,
                                      const std::uint64_t window_end_ns,
                                      const std::uint32_t count,
                                      const std::string &first_rejection_json) {
    py::gil_scoped_release release;
    return Invoke([this, source = std::move(source), window_start_ns, window_end_ns,
                   count, &first_rejection_json]() mutable {
      // The first rejection is bounded by its request (C25); the record
      // ceiling bounds the whole record.
      if (first_rejection_json.size() > kMaximumHistorianPayloadBytes) {
        link::ErrorDetailsSizeLimitT details;
        details.bytes = static_cast<std::uint32_t>(first_rejection_json.size());
        details.maximum = static_cast<std::uint32_t>(kMaximumHistorianPayloadBytes);
        details.problem = std::make_unique<manyforge::core::ValidationProblem>(
            manyforge::core::ProblemError::Problem(
                "first_rejection", manyforge::core::ProblemKind::too_large));
        throw OperatorAlarmError(
            manyforge::core::MakeError("activity_record_invalid", std::move(details)));
      }
      CanonicalValue first_rejection;
      try {
        first_rejection = deployment::parse_strict_json_model_yaml(first_rejection_json).root();
      } catch (const deployment::ArtifactCodecError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "first_rejection", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("headless_api_internal_failure", std::nullopt, kProducer));
      }
      return core_->RecordRequestRejections(std::move(source), window_start_ns,
                                            window_end_ns, count,
                                            std::move(first_rejection));
    });
  }

  std::string RecordHistoryExport(const std::string &record_json) {
    py::gil_scoped_release release;
    return Invoke([this, &record_json]() {
      if (record_json.size() > kMaximumHistorianPayloadBytes) {
        link::ErrorDetailsSizeLimitT details;
        details.bytes = static_cast<std::uint32_t>(record_json.size());
        details.maximum = static_cast<std::uint32_t>(kMaximumHistorianPayloadBytes);
        details.problem = std::make_unique<manyforge::core::ValidationProblem>(
            manyforge::core::ProblemError::Problem(
                "record", manyforge::core::ProblemKind::too_large));
        throw OperatorAlarmError(
            manyforge::core::MakeError("activity_record_invalid", std::move(details)));
      }
      CanonicalValue record;
      try {
        record = deployment::parse_strict_json_model_yaml(record_json).root();
      } catch (const deployment::ArtifactCodecError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "record", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("headless_api_internal_failure", std::nullopt, kProducer));
      }
      return core_->RecordHistoryExport(std::move(record));
    });
  }

  std::string AppendWorkbenchPreviousSessionReport(const std::string &report_json) {
    py::gil_scoped_release release;
    return Invoke([this, &report_json]() {
      if (report_json.size() > kMaximumHistorianPayloadBytes) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError("report",
                                          manyforge::core::ProblemKind::too_large)
                .AsError("headless_previous_session_report_invalid"));
      }
      return core_->AppendWorkbenchPreviousSessionReport(
          deployment::parse_strict_json_model_yaml(report_json).root());
    });
  }

  std::string ObserveWorkbenchPreviousSessionReport(const std::string &report_json) {
    py::gil_scoped_release release;
    return Invoke([this, &report_json]() {
      if (report_json.size() > kMaximumHistorianPayloadBytes) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError("report",
                                          manyforge::core::ProblemKind::too_large)
                .AsError("headless_previous_session_report_invalid"));
      }
      return core_->ObserveWorkbenchPreviousSessionReport(
          deployment::parse_strict_json_model_yaml(report_json).root());
    });
  }

  std::string CommitProgramModelAttempt(std::string record_json) {
    py::gil_scoped_release release;
    return Invoke([this, record_json = std::move(record_json)]() mutable {
      CanonicalValue record;
      try {
        record = deployment::parse_strict_json_model_yaml(record_json).root();
      } catch (const deployment::ArtifactCodecError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "record", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("headless_program_model_attempt_invalid",
                         manyforge::core::ErrorReason::parse, kProducer));
      }
      if (content_identity::canonical_json(record) != record_json) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "record", manyforge::core::ProblemKind::not_canonical)
                .AsError("headless_program_model_attempt_invalid"));
      }
      return core_->CommitProgramModelAttempt(std::move(record));
    });
  }

  std::string RecordActivity(const std::string& record_json) {
    py::gil_scoped_release release;
    return Invoke([this, &record_json]() {
      // History's one record ceiling: the record keeps its error whole
      // (OD-547 (1)).
      if (record_json.size() > kMaximumHistorianPayloadBytes) {
        link::ErrorDetailsSizeLimitT details;
        details.bytes = static_cast<std::uint32_t>(record_json.size());
        details.maximum = static_cast<std::uint32_t>(kMaximumHistorianPayloadBytes);
        details.problem = std::make_unique<manyforge::core::ValidationProblem>(
            manyforge::core::ProblemError::Problem(
                "record", manyforge::core::ProblemKind::too_large));
        throw OperatorAlarmError(
            manyforge::core::MakeError("activity_record_invalid",
                                       std::move(details)));
      }
      CanonicalValue record;
      try {
        record = deployment::parse_strict_json_model_yaml(record_json).root();
      } catch (const deployment::ArtifactCodecError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "record", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("headless_api_internal_failure", std::nullopt, kProducer));
      }
      return core_->RecordActivity(std::move(record));
    });
  }

  void SetOperationRoomSubscription(const std::shared_ptr<gateway::EventSubscription> &subscription) {
    py::gil_scoped_release release;
    if (!subscription) {
      core_->SetOperationRoomWake({});
      return;
    }
    core_->SetOperationRoomWake([weak = std::weak_ptr(subscription)] {
      if (auto pump = weak.lock()) pump->HistoryRoom();
    });
  }

  std::uint64_t CommittedOperationSequence() const {
    return core_->CommittedOperationSequence();
  }

  std::string IngestOperationEvent(
      const std::uint64_t source_sequence,
      std::string record_kind, std::optional<std::string> request_key,
      const std::optional<std::uint64_t> operation_id,
      const std::optional<std::uint64_t> operation_revision,
      const std::int64_t occurred_at_ns, const std::int64_t occurred_at_utc_ns,
      std::string payload_json, std::string payload_digest) {
    py::gil_scoped_release release;
    return Invoke([this,
                   source_sequence, record_kind = std::move(record_kind),
                   request_key = std::move(request_key),
                   operation_id, operation_revision,
                   occurred_at_ns, occurred_at_utc_ns,
                   payload_json = std::move(payload_json),
                   payload_digest = std::move(payload_digest)]() mutable {
      CanonicalValue payload;
      try {
        payload = deployment::parse_strict_json_model_yaml(payload_json).root();
      } catch (const deployment::ArtifactCodecError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "payload", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("headless_operation_event_invalid",
                         manyforge::core::ErrorReason::parse, kProducer));
      }
      if (content_identity::canonical_json(payload) != payload_json) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "payload", manyforge::core::ProblemKind::not_canonical)
                .AsError("headless_operation_event_invalid"));
      }
      return core_->IngestOperationEvent(
          source_sequence, std::move(record_kind), std::move(request_key),
          operation_id, operation_revision, occurred_at_ns,
          occurred_at_utc_ns, std::move(payload),
          std::move(payload_digest));
    });
  }

  std::string CompleteOperationEventSnapshot(
      const std::uint64_t through_source_sequence) {
    py::gil_scoped_release release;
    return Invoke([this, through_source_sequence]() mutable {
      return core_->CompleteOperationEventSnapshot(through_source_sequence);
    });
  }

std::string ObserveProgramFailureCondition(std::string condition_json) {
  py::gil_scoped_release release;
  return Invoke([this, condition_json = std::move(condition_json)]() mutable {
    CanonicalValue condition;
    try {
      content_identity::CanonicalJsonParseLimits limits;
      limits.maximum_bytes = kMaximumRuntimeFaultSnapshotBytes;
      condition =
          content_identity::parse_canonical_json(condition_json, limits);
      if (content_identity::canonical_json(condition) != condition_json)
        throw manyforge::core::ProblemError(
            "condition", manyforge::core::ProblemKind::not_canonical);
    } catch (const manyforge::core::ProblemError &error) {
      throw OperatorAlarmError(
          error.AsError("headless_program_failure_condition_invalid"));
    } catch (const content_identity::CanonicalValueError &error) {
      throw OperatorAlarmError(
          manyforge::core::ProblemError(
              "condition", manyforge::core::ProblemKind::syntax, error.what())
              .AsError("headless_program_failure_condition_invalid",
                       manyforge::core::ErrorReason::parse, kProducer));
    }
    return core_->ObserveProgramFailureCondition(std::move(condition));
  });
}
  std::string ObserveRuntimeFaultConditions(
      std::string current_runtime_faults_json) {
    py::gil_scoped_release release;
    return Invoke([this, current_runtime_faults_json =
                       std::move(current_runtime_faults_json)]() mutable {
      CanonicalValue current_runtime_faults;
      try {
        content_identity::CanonicalJsonParseLimits limits;
        limits.maximum_bytes = kMaximumRuntimeFaultSnapshotBytes;
        current_runtime_faults = content_identity::parse_canonical_json(
            current_runtime_faults_json, limits);
      } catch (const content_identity::CanonicalValueError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "current_runtime_faults", manyforge::core::ProblemKind::syntax,
                error.what())
                .AsError("headless_runtime_fault_invalid",
                         manyforge::core::ErrorReason::parse, kProducer));
      }
      return core_->ObserveRuntimeFaultConditions(
          std::move(current_runtime_faults));
    });
  }

  std::string ObserveComponentFaults(std::string faults_json, std::string component_states_json) {
    py::gil_scoped_release release;
    return Invoke([this, faults_json = std::move(faults_json),
                   component_states_json = std::move(component_states_json)]() mutable {
      CanonicalValue faults;
      CanonicalValue component_states;
      try {
        content_identity::CanonicalJsonParseLimits limits;
        limits.maximum_bytes = kMaximumRuntimeFaultSnapshotBytes;
        faults = content_identity::parse_canonical_json(faults_json, limits);
        component_states = content_identity::parse_canonical_json(component_states_json, limits);
      } catch (const content_identity::CanonicalValueError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "faults", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("headless_component_fault_invalid",
                         manyforge::core::ErrorReason::parse, kProducer));
      }
      return core_->ObserveComponentFaults(std::move(faults), std::move(component_states));
    });
  }

  std::string ObserveOperationTable(std::string operations_json) {
    py::gil_scoped_release release;
    return Invoke([this, operations_json = std::move(operations_json)]() mutable {
      CanonicalValue operations;
      try {
        content_identity::CanonicalJsonParseLimits limits;
        limits.maximum_bytes = kMaximumOperationTableBytes;
        operations = content_identity::parse_canonical_json(operations_json, limits);
      } catch (const content_identity::CanonicalValueError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "operations", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("headless_operation_table_invalid",
                         manyforge::core::ErrorReason::parse, kProducer));
      }
      return core_->ObserveOperationTable(std::move(operations));
    });
  }

  // OD-215, both called only from the Headless disk check's own thread.
  std::string HistoryDiskSignals() {
    py::gil_scoped_release release;
    return Invoke([this]() { return core_->HistoryDiskSignals(); });
  }

  std::string ObserveDiskRecordsCondition(std::string condition_json) {
    py::gil_scoped_release release;
    return Invoke([this, condition_json = std::move(condition_json)]() mutable {
      CanonicalValue condition;
      try {
        content_identity::CanonicalJsonParseLimits limits;
        limits.maximum_bytes = 16U * 1024U;
        condition = content_identity::parse_canonical_json(condition_json, limits);
      } catch (const content_identity::CanonicalValueError &error) {
        throw OperatorAlarmError(
            manyforge::core::ProblemError(
                "condition", manyforge::core::ProblemKind::syntax, error.what())
                .AsError("headless_disk_condition_invalid",
                         manyforge::core::ErrorReason::parse, kProducer));
      }
      return core_->ObserveDiskRecordsCondition(std::move(condition));
    });
  }

  std::string MarkOperationEventSourceUnknown() {
    py::gil_scoped_release release;
    return Invoke(
        [this]() mutable { return core_->MarkOperationEventSourceUnknown(); });
  }

  void Shutdown() {
    py::gil_scoped_release release;
    core_->Shutdown();
  }

private:
  static std::int64_t
  MillisecondsToNanoseconds(const std::uint64_t milliseconds) {
    constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
    if (milliseconds == 0U || milliseconds > kMaximumSafeInteger / 1000000U) {
      throw manyforge::core::ProblemError(
          "freshness_milliseconds", manyforge::core::ProblemKind::out_of_range);
    }
    return static_cast<std::int64_t>(milliseconds * 1000000U);
  }

  std::unique_ptr<HeadlessApiCore> core_;
};

namespace expression = manyforge::deployment::expression;

PYBIND11_CONSTINIT py::gil_safe_call_once_and_store<py::object>
    expression_error_type;

constexpr std::array<std::pair<std::string_view, expression::ValueKind>, 5>
    kExpressionKinds{{
        {"bool", expression::ValueKind::kBool},
        {"int64", expression::ValueKind::kInt64},
        {"float64", expression::ValueKind::kFloat64},
        {"string", expression::ValueKind::kString},
        {"pose", expression::ValueKind::kPose},
    }};

expression::ValueKind ExpressionKind(const std::string &name) {
  for (const auto &[text, kind] : kExpressionKinds) {
    if (text == name) {
      return kind;
    }
  }
  throw py::value_error("unknown expression type '" + name + "'");
}

std::string_view ExpressionKindName(const expression::ValueKind kind) {
  for (const auto &[text, value] : kExpressionKinds) {
    if (value == kind) {
      return text;
    }
  }
  throw std::logic_error("expression kind has no Python name");
}

[[noreturn]] void
RaiseExpressionError(const std::vector<expression::Diagnostic> &diagnostics) {
  py::list rows;
  for (const auto &diagnostic : diagnostics) {
    py::dict row;
    row["code"] = diagnostic.code;
    row["message"] = diagnostic.message;
    row["position"] = diagnostic.position;
    row["length"] = diagnostic.length;
    row["name"] = diagnostic.name;
    rows.append(std::move(row));
  }
  const auto &type = expression_error_type.get_stored();
  py::object error = type(diagnostics.front().message);
  error.attr("diagnostics") = std::move(rows);
  PyErr_SetObject(type.ptr(), error.ptr());
  throw py::error_already_set();
}

expression::ValueType ExpressionType(const py::handle &value) {
  if (py::isinstance<py::str>(value)) {
    return {ExpressionKind(value.cast<std::string>()), {}};
  }
  expression::ValueType type{expression::ValueKind::kRecord, {}};
  for (const auto &[name, field] : value.cast<py::dict>()) {
    type.fields.push_back({name.cast<std::string>(), ExpressionType(field)});
  }
  return type;
}

std::map<std::string, expression::ValueType, std::less<>>
ExpressionTypes(const py::dict &section) {
  std::map<std::string, expression::ValueType, std::less<>> types;
  for (const auto &[name, type] : section) {
    types.emplace(name.cast<std::string>(), ExpressionType(type));
  }
  return types;
}

// Program-shaped mappings: {"parameters": {...}, "keys": {...}}.
void RequireExpressionSections(const py::dict &mapping) {
  for (const auto &[name, section] : mapping) {
    const auto text = name.cast<std::string>();
    if (text != "parameters" && text != "keys") {
      throw py::value_error("expression mapping has unknown section '" + text +
                            "'");
    }
  }
}

py::dict ExpressionSection(const py::dict &mapping, const char *name) {
  return mapping.contains(name) ? mapping[name].cast<py::dict>() : py::dict();
}

double ExpressionNumber(const py::handle &value) {
  if (py::isinstance<py::bool_>(value) ||
      !(py::isinstance<py::int_>(value) || py::isinstance<py::float_>(value))) {
    throw py::type_error("expression float64 value must be a number");
  }
  return value.cast<double>();
}

template <std::size_t Size>
std::array<double, Size> ExpressionNumbers(const py::handle &value) {
  const auto items = value.cast<py::sequence>();
  if (items.size() != Size) {
    throw py::value_error("expression pose list must have " +
                          std::to_string(Size) + " numbers");
  }
  std::array<double, Size> result{};
  for (std::size_t index = 0; index < Size; ++index) {
    result[index] = ExpressionNumber(items[index]);
  }
  return result;
}

expression::Value ExpressionValue(const py::handle &value,
                                  const expression::ValueType &type) {
  switch (type.kind) {
  case expression::ValueKind::kBool:
    if (!py::isinstance<py::bool_>(value)) {
      throw py::type_error("expression bool value must be a bool");
    }
    return {value.cast<bool>()};
  case expression::ValueKind::kInt64:
    if (py::isinstance<py::bool_>(value) || !py::isinstance<py::int_>(value)) {
      throw py::type_error("expression int64 value must be an int");
    }
    return {value.cast<std::int64_t>()};
  case expression::ValueKind::kFloat64:
    return {ExpressionNumber(value)};
  case expression::ValueKind::kString:
    if (!py::isinstance<py::str>(value)) {
      throw py::type_error("expression string value must be a str");
    }
    return {value.cast<std::string>()};
  case expression::ValueKind::kPose: {
    const auto pose = value.cast<py::dict>();
    for (const auto &[name, item] : pose) {
      const auto text = name.cast<std::string>();
      if (text != "position_m" && text != "orientation" &&
          text != "frame_ref") {
        throw py::value_error("expression pose has unknown field '" + text +
                              "'");
      }
    }
    // Expressions read a pose in its own frame, so frame_ref is not needed.
    const auto orientation = pose["orientation"].cast<py::dict>();
    if (orientation.size() != 1U) {
      throw py::value_error(
          "expression pose orientation needs exactly one of rpy_deg or xyzw");
    }
    expression::Pose result;
    result.position_m = ExpressionNumbers<3>(pose["position_m"]);
    if (orientation.contains("rpy_deg")) {
      result.orientation =
          expression::RpyDeg{ExpressionNumbers<3>(orientation["rpy_deg"])};
    } else if (orientation.contains("xyzw")) {
      result.orientation =
          expression::Xyzw{ExpressionNumbers<4>(orientation["xyzw"])};
    } else {
      throw py::value_error(
          "expression pose orientation needs exactly one of rpy_deg or xyzw");
    }
    return {std::move(result)};
  }
  case expression::ValueKind::kRecord: {
    expression::Record record;
    for (const auto &[name, item] : value.cast<py::dict>()) {
      const auto text = name.cast<std::string>();
      const auto field =
          std::find_if(type.fields.begin(), type.fields.end(),
                       [&](const auto &row) { return row.name == text; });
      if (field == type.fields.end()) {
        throw py::value_error("expression record field '" + text +
                              "' is not declared");
      }
      record.push_back({text, ExpressionValue(item, field->type)});
    }
    return {std::move(record)};
  }
  }
  throw std::logic_error("expression kind has no Python conversion");
}

py::object ExpressionResult(const expression::Value &value) {
  return std::visit(
      [](const auto &item) -> py::object {
        using Item = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<Item, expression::Pose> ||
                      std::is_same_v<Item, expression::Record>) {
          throw std::logic_error("expression result is not a scalar");
        } else {
          return py::cast(item);
        }
      },
      value.data);
}

expression::ParsedExpression
ParseExpression(const std::string &text,
                const std::optional<py::dict> &limits) {
  expression::Limits bounds;
  if (limits.has_value()) {
    for (const auto &[name, value] : *limits) {
      const auto text_name = name.cast<std::string>();
      const auto number = value.cast<std::size_t>();
      if (text_name == "text_length") {
        bounds.text_length = number;
      } else if (text_name == "nesting_depth") {
        bounds.nesting_depth = number;
      } else if (text_name == "tokens") {
        bounds.tokens = number;
      } else if (text_name == "syntax_nodes") {
        bounds.syntax_nodes = number;
      } else if (text_name == "evaluation_steps") {
        bounds.evaluation_steps = number;
      } else {
        throw py::value_error("unknown expression limit '" + text_name + "'");
      }
    }
  }
  auto parsed = expression::parse(text, bounds);
  if (auto *diagnostic = std::get_if<expression::Diagnostic>(&parsed)) {
    RaiseExpressionError({std::move(*diagnostic)});
  }
  return std::get<expression::ParsedExpression>(std::move(parsed));
}

expression::CheckedExpression
CheckExpression(const expression::ParsedExpression &parsed,
                const py::dict &environment, const std::string &destination) {
  RequireExpressionSections(environment);
  expression::TypeEnvironment types;
  types.parameters =
      ExpressionTypes(ExpressionSection(environment, "parameters"));
  types.keys = ExpressionTypes(ExpressionSection(environment, "keys"));
  auto checked = expression::check(parsed, types, ExpressionKind(destination));
  if (auto *diagnostics =
          std::get_if<std::vector<expression::Diagnostic>>(&checked)) {
    RaiseExpressionError(*diagnostics);
  }
  return std::get<expression::CheckedExpression>(std::move(checked));
}

py::object EvaluateExpression(const expression::CheckedExpression &checked,
                              const py::dict &values) {
  RequireExpressionSections(values);
  const auto parameters = ExpressionSection(values, "parameters");
  const auto keys = ExpressionSection(values, "keys");
  expression::ValueSnapshot snapshot;
  // Only referenced names are converted; a missing one is the engine's
  // missing_value diagnostic.
  for (const auto &[reference, type] : checked.references()) {
    const bool parameter = reference.source == expression::Source::kParameter;
    const auto &section = parameter ? parameters : keys;
    if (!section.contains(reference.name)) {
      continue;
    }
    (parameter ? snapshot.parameters : snapshot.keys)
        .emplace(reference.name,
                 ExpressionValue(section[py::str(reference.name)], type));
  }
  auto result = expression::evaluate(checked, snapshot);
  if (auto *diagnostic = std::get_if<expression::Diagnostic>(&result)) {
    RaiseExpressionError({std::move(*diagnostic)});
  }
  return ExpressionResult(std::get<expression::Value>(result));
}

void RegisterExpressionModule(py::module_ &parent) {
  auto module = parent.def_submodule(
      "expression", "Thin binding over the one C++ Program expression engine");
  expression_error_type.call_once_and_store_result([&]() {
    return py::reinterpret_steal<py::object>(
        PyErr_NewException("manyforge_headless_py.expression.ExpressionError",
                           PyExc_ValueError, nullptr));
  });
  module.attr("ExpressionError") = expression_error_type.get_stored();
  py::dict limits;
  limits["text_length"] = expression::kMaxTextLength;
  limits["nesting_depth"] = expression::kMaxNestingDepth;
  limits["tokens"] = expression::kMaxTokens;
  limits["syntax_nodes"] = expression::kMaxSyntaxNodes;
  limits["evaluation_steps"] = expression::kMaxEvaluationSteps;
  module.attr("LIMITS") = limits;
  py::class_<expression::CheckedExpression>(module, "CheckedExpression")
      .def_property_readonly("text",
                             [](const expression::CheckedExpression &self) {
                               return std::string(self.text());
                             })
      .def_property_readonly("result_type",
                             [](const expression::CheckedExpression &self) {
                               return std::string(
                                   ExpressionKindName(self.result_kind()));
                             })
      .def_property_readonly(
          "references",
          [](const expression::CheckedExpression &self) {
            py::list rows;
            for (const auto &[reference, type] : self.references()) {
              rows.append(py::make_tuple(
                  reference.source == expression::Source::kParameter ? "param"
                                                                     : "key",
                  reference.name));
            }
            return rows;
          })
      .def("evaluate", &EvaluateExpression, py::arg("values"));
  py::class_<expression::ParsedExpression>(module, "ParsedExpression")
      .def_property_readonly("text",
                             [](const expression::ParsedExpression &self) {
                               return std::string(self.text());
                             })
      .def("check", &CheckExpression, py::arg("environment"),
           py::arg("destination"));
  module.def("parse", &ParseExpression, py::arg("text"),
             py::arg("limits") = std::nullopt);
}

} // namespace
} // namespace manyforge::headless

PYBIND11_MODULE(manyforge_headless_py, module) {
  using manyforge::headless::HeadlessApiBridge;

  module.doc() =
      "Thin binding over the C++ ManyForge headless runtime API core";
  manyforge::headless::RegisterExpressionModule(module);
  manyforge::headless::gateway::RegisterGateway(module);
  manyforge::headless::gateway::RegisterGatewayEvents(module);
  manyforge::headless::gateway::RegisterProgramLink(module);
  manyforge::headless::gateway::RegisterModelReceiver(module);
  module.def("run_readiness", &manyforge::headless::RunReadinessBinding,
             py::arg("component_model"), py::arg("cycle"),
             py::arg("applied_status"),
             py::arg("manual_operation_in_progress"),
             py::call_guard<py::gil_scoped_release>());
  py::class_<manyforge::headless::HistoryService>(module, "HistoryService")
      .def(py::init<const std::string &, const std::string &, const std::string &>(),
           py::arg("manager_run_root"), py::arg("historian_directory"),
           py::arg("application_start_id"), py::call_guard<py::gil_scoped_release>())
      .def("close", &manyforge::headless::HistoryService::Close,
           py::call_guard<py::gil_scoped_release>());
  // The model receiver's audit commit on manager-history.sock (Q-S4): the
  // receipt, or the Manager's refusal (the node's typed failure).
  module.def(
      "commit_program_model_attempt",
      [](const std::string &manager_run_root, const std::string &record) {
        return manyforge::headless::Invoke([&] {
          manyforge::headless::RemoteEventHistoryStore store(manager_run_root);
          return store.CommitModelAttempt(manyforge::headless::ParseArgument(record));
        });
      },
      py::arg("manager_run_root"), py::arg("record"),
      py::call_guard<py::gil_scoped_release>());
  module.def("node_attempt_activity_record",
             &manyforge::headless::ActivityRecordBinding<
                 &manyforge::headless::NodeAttemptActivityRecord>,
             py::arg("facts"), py::call_guard<py::gil_scoped_release>());
  module.def("run_event_activity_record",
             &manyforge::headless::ActivityRecordBinding<
                 &manyforge::headless::RunEventActivityRecord>,
             py::arg("facts"), py::call_guard<py::gil_scoped_release>());
  module.def("records_lost_activity_record",
             &manyforge::headless::ActivityRecordBinding<
                 &manyforge::headless::RecordsLostActivityRecord>,
             py::arg("facts"), py::call_guard<py::gil_scoped_release>());
  module.def("program_reset_activity_record",
             &manyforge::headless::ActivityRecordBinding<
                 &manyforge::headless::ProgramResetActivityRecord>,
             py::arg("facts"), py::call_guard<py::gil_scoped_release>());
  module.def("run_cycle_facts", &manyforge::headless::RunCycleFactsBinding,
             py::arg("program_cycle"), py::call_guard<py::gil_scoped_release>());
  module.def("manual_operation_resident",
             &manyforge::headless::ManualOperationResidentBinding,
             py::arg("control_state"), py::call_guard<py::gil_scoped_release>());
  module.def(
      "node_availability_request",
      [](const std::string &applied) {
        return manyforge::headless::Invoke([&] {
          return manyforge::headless::NodeAvailabilityRequest(
              manyforge::headless::ParseArgument(applied));
        });
      },
      py::arg("applied"), py::call_guard<py::gil_scoped_release>());
  module.def("join_node_availability",
             &manyforge::headless::JoinNodeAvailabilityBinding,
             py::arg("environment"), py::arg("availability"), py::arg("applied"),
             py::arg("installed_environment_digest"),
             py::call_guard<py::gil_scoped_release>());
  module.def(
      "compile_deployment_draft",
      [](const std::string &source) {
        return manyforge::headless::CompileDeploymentDraft(source);
      },
      py::arg("source"));
  py::class_<HeadlessApiBridge>(module, "HeadlessApiCore")
      .def(py::init<std::string, std::string,
                    std::string, std::string, std::string, std::string,
                    std::string, std::string, std::string,
                    std::uint64_t, std::optional<std::size_t>, std::string>(),
           py::arg("install_root"),
           py::arg("artifact_root"), py::arg("node_catalog_path"),
           py::arg("node_environment_manifest_path"),
           py::arg("alarm_catalog_path"), py::arg("historian_directory"),
           py::arg("cell_id"), py::arg("owner_id"),
           py::arg("application_start_id"),
           py::arg("freshness_milliseconds") = 2000U,
           py::arg("historian_queue_capacity") = py::none(),
           // The Manager run root: History is the Manager's (S1.10b).
           py::arg("history_socket_root") = std::string())
      .def("runtime_snapshot", &HeadlessApiBridge::RuntimeSnapshot)
      .def("apply_manager_status_frame",
           &HeadlessApiBridge::ApplyManagerStatusFrame, py::arg("frame"))
      .def("mark_manager_status_disconnected",
           &HeadlessApiBridge::MarkManagerStatusDisconnected)
      .def("viewer_pose_sources", &HeadlessApiBridge::ViewerPoseSources)
      .def("history_watermark", &HeadlessApiBridge::HistoryWatermark)
      .def("logical_scene_active_projection",
           &HeadlessApiBridge::LogicalSceneActiveProjection)
      .def("node_environment_projection",
           &HeadlessApiBridge::NodeEnvironmentProjection)
      .def("source_model_projection", &HeadlessApiBridge::SourceModelProjection)
      .def("source_model_context", &HeadlessApiBridge::SourceModelContext)
      .def("assistant_mode_context", &HeadlessApiBridge::AssistantModeContext,
           py::arg("mode_id"))
      .def("lookup_component_frame", &HeadlessApiBridge::LookupComponentFrame)
      .def("program_frame_facts", &HeadlessApiBridge::ProgramFrameFacts,
           py::arg("identities"))
      .def("viewer_model_urdf", &HeadlessApiBridge::ViewerModelUrdf)
      .def("viewer_model_resource", &HeadlessApiBridge::ViewerModelResource,
           py::arg("expected_retained_bundle_id"), py::arg("logical_uri"))
      .def("assistant_mode_index", &HeadlessApiBridge::AssistantModeIndex)
      .def("assistant_mode_projection",
           &HeadlessApiBridge::AssistantModeProjection, py::arg("mode_id"))
      .def("alarm_snapshot", &HeadlessApiBridge::AlarmSnapshot,
           py::arg("limit") = std::optional<std::size_t>(32U),
           py::arg("states") = std::vector<std::string>{},
           py::arg("ordering") = "default")
      .def("alarm_metrics", &HeadlessApiBridge::AlarmMetrics)
      .def("operator_alarm_motion_attention",
           &HeadlessApiBridge::OperatorAlarmMotionAttention)
      .def("refresh_alarm_sources", &HeadlessApiBridge::RefreshAlarmSources)
      .def("acknowledge_alarm", &HeadlessApiBridge::Acknowledge,
           py::arg("condition_id"), py::arg("activation_id"),
           py::arg("expected_record_revision"), py::arg("request_key"),
           py::arg("source_label"),
           py::arg("transport") = "http",
           py::arg("assurance") = "unverified",
           py::arg("principal_id") = std::nullopt,
           py::arg("client_address") = std::nullopt,
           py::arg("request_id") = std::nullopt,
           py::arg("reason") = std::nullopt, py::arg("confirmed") = false)
      .def("acknowledge_all", &HeadlessApiBridge::AcknowledgeAll,
           py::arg("members"), py::arg("expected_generation"),
           py::arg("request_key"), py::arg("source_label"),
           py::arg("transport") = "http",
           py::arg("assurance") = "unverified",
           py::arg("principal_id") = std::nullopt,
           py::arg("client_address") = std::nullopt,
           py::arg("request_id") = std::nullopt,
           py::arg("reason") = std::nullopt, py::arg("confirmed") = false)
      .def("history", &HeadlessApiBridge::History,
           py::arg("start_ns") = std::nullopt, py::arg("end_ns") = std::nullopt,
           py::arg("components") = std::vector<std::string>{},
           py::arg("event_types") = std::vector<std::string>{},
           py::arg("before_sequence") = std::nullopt, py::arg("limit") = 1000U,
           py::arg("after_sequence") = std::nullopt)
      .def("history_query", &HeadlessApiBridge::HistoryQuery,
           py::arg("start_ns") = std::nullopt, py::arg("end_ns") = std::nullopt,
           py::arg("components") = std::vector<std::string>{},
           py::arg("event_types") = std::vector<std::string>{},
           py::arg("before_sequence") = std::nullopt, py::arg("limit") = 32U,
           py::arg("start_utc_ns") = std::nullopt,
           py::arg("end_utc_ns") = std::nullopt,
           py::arg("severities") = std::vector<std::string>{},
           py::arg("correlations") = std::map<std::string, std::string>{},
           py::arg("alarm_phase") = std::nullopt, py::arg("search") = "",
           py::arg("clock_owner") = std::nullopt,
           py::arg("full_records") = false,
           py::arg("capture_id") = std::nullopt,
           py::arg("application_start_id") = std::nullopt,
           py::arg("retention_class") = std::nullopt,
           py::arg("after_sequence") = std::nullopt)
      .def("history_captures", &HeadlessApiBridge::HistoryCaptures,
           py::arg("before_capture_id") = std::nullopt, py::arg("limit") = 32U)
      .def("history_detail", &HeadlessApiBridge::HistoryDetail,
           py::arg("sequence"))
      .def("history_event", &HeadlessApiBridge::HistoryEvent,
           py::arg("event_id"))
      .def("history_discovery", &HeadlessApiBridge::HistoryDiscovery,
           py::arg("kind"), py::arg("after") = "", py::arg("limit") = 32U,
           py::arg("application_start_id") = std::nullopt)
      .def("record_client_incident", &HeadlessApiBridge::RecordClientIncident,
           py::arg("incident_id"), py::arg("incident_kind"), py::arg("phase"),
           py::arg("control_session_number"), py::arg("client_incarnation"),
           py::arg("source_label"), py::arg("reason_code"),
           py::arg("occurrence_count"), py::arg("maximum_delay_ns"),
           py::arg("first_observed_ns"), py::arg("last_observed_ns"),
           py::arg("causal_context") = std::map<std::string, std::string>{})
      .def("record_request_rejections", &HeadlessApiBridge::RecordRequestRejections,
           py::arg("source"), py::arg("window_start_ns"), py::arg("window_end_ns"),
           py::arg("count"), py::arg("first_rejection_json"))
      .def("record_history_export", &HeadlessApiBridge::RecordHistoryExport,
           py::arg("record_json"))
      .def("historian_health", &HeadlessApiBridge::HistorianHealth)
      .def("append_workbench_previous_session_report",
           &HeadlessApiBridge::AppendWorkbenchPreviousSessionReport,
           py::arg("report_json"))
      .def("observe_workbench_previous_session_report",
           &HeadlessApiBridge::ObserveWorkbenchPreviousSessionReport,
           py::arg("report_json"))
      .def("record_activity", &HeadlessApiBridge::RecordActivity,
           py::arg("record_json"))
      .def("commit_program_model_attempt",
           &HeadlessApiBridge::CommitProgramModelAttempt,
           py::arg("record_json"))
      .def("set_operation_room_subscription", &HeadlessApiBridge::SetOperationRoomSubscription,
           py::arg("subscription"))
      .def("committed_operation_sequence", &HeadlessApiBridge::CommittedOperationSequence)
      .def("ingest_operation_event", &HeadlessApiBridge::IngestOperationEvent,
           py::arg("source_sequence"),
           py::arg("record_kind"), py::arg("request_key"),
           py::arg("operation_id"), py::arg("operation_revision"),
           py::arg("occurred_at_ns"), py::arg("occurred_at_utc_ns"),
           py::arg("payload_json"),
           py::arg("payload_digest"))
      .def("complete_operation_event_snapshot",
           &HeadlessApiBridge::CompleteOperationEventSnapshot,
           py::arg("through_source_sequence"))
      .def("mark_operation_event_source_unknown",
           &HeadlessApiBridge::MarkOperationEventSourceUnknown)
      .def("observe_program_failure_condition",
           &HeadlessApiBridge::ObserveProgramFailureCondition,
           py::arg("condition_json"))
      .def("observe_runtime_fault_conditions",
           &HeadlessApiBridge::ObserveRuntimeFaultConditions,
           py::arg("current_runtime_faults_json"))
      .def("observe_operation_table", &HeadlessApiBridge::ObserveOperationTable,
           py::arg("operations_json"))
      .def("observe_component_faults",
           &HeadlessApiBridge::ObserveComponentFaults,
           py::arg("faults_json"), py::arg("component_states_json") = "[]")
      .def("history_disk_signals", &HeadlessApiBridge::HistoryDiskSignals)
      .def("observe_disk_records_condition",
           &HeadlessApiBridge::ObserveDiskRecordsCondition,
           py::arg("condition_json"))
      .def("shutdown", &HeadlessApiBridge::Shutdown);
}
