#include <manyforge_core/types/application_identity.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_component_manager/kernel_cell_admission_rpc_internal.hpp>

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace manyforge::component_manager::detail {
namespace core = manyforge::core;
namespace {
constexpr std::string_view kMagic = "MFCA4";
constexpr std::size_t kMaxEntries = core::kMaximumCellAdmissionClaims;

// A packet that breaks its wire shape, or a request DTO that breaks its
// rules: the typed problem of the field at `path` (OD-516 (3.1)).
[[noreturn]] void Fail(const std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

// The one typed error on this private wire: the schema's LinkError table as a
// length-prefixed raw blob, so its external text keeps its exact bytes (C7,
// C19).
[[nodiscard]] std::string PackError(const core::ErrorDTO &error) {
  if (error.code.empty()) Fail("error", core::ProblemKind::empty);
  core::ErrorDTO whole;
  const core::ErrorDTO *source = &error;
  if (error.details.type == core::ErrorDetailsArm::NONE) {
    whole = error;
    whole.details = core::EmptyDetailsOf(whole.code);
    source = &whole;
  }
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(manyforge::link::LinkError::Pack(builder, source));
  return std::string(
      reinterpret_cast<const char *>(builder.GetBufferPointer()),
      builder.GetSize());
}

[[nodiscard]] core::ErrorDTO UnpackError(const std::string &bytes,
                                         const std::string_view path) {
  if (bytes.empty()) Fail(path, core::ProblemKind::empty);
  flatbuffers::Verifier verifier(
      reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size());
  if (!verifier.VerifyBuffer<manyforge::link::LinkError>(nullptr))
    Fail(path, core::ProblemKind::syntax);
  const auto *table =
      flatbuffers::GetRoot<manyforge::link::LinkError>(bytes.data());
  core::ErrorDTO error;
  table->UnPackTo(&error);
  return error;
}

class Writer {
public:
  void Byte(std::uint8_t v) { out_.push_back(static_cast<char>(v)); }
  void Bool(bool v) { Byte(v ? 1U : 0U); }
  void U64(std::uint64_t v) {
    for (int s = 56; s >= 0; s -= 8)
      Byte(v >> s);
  }
  void I64(std::int64_t v) { U64(static_cast<std::uint64_t>(v)); }
  void String(std::string_view v) {
    if (v.size() > std::numeric_limits<std::uint32_t>::max())
      Fail("packet", core::ProblemKind::too_large);
    if (out_.size() > kMaximumManagedRuntimeRpcPacketBytes ||
        v.size() > kMaximumManagedRuntimeRpcPacketBytes - out_.size() ||
        v.size() + sizeof(std::uint64_t) >
            kMaximumManagedRuntimeRpcPacketBytes - out_.size())
      Fail("packet", core::ProblemKind::too_large);
    U64(v.size());
    out_.append(v);
  }
  std::string Finish() && {
    if (out_.size() > kMaximumManagedRuntimeRpcPacketBytes)
      Fail("packet", core::ProblemKind::too_large);
    return std::move(out_);
  }
  std::string out_;
};
class Reader {
public:
  explicit Reader(std::string_view v) : in_(v) {
    if (v.size() < kMagic.size() ||
        v.size() > kMaximumManagedRuntimeRpcPacketBytes ||
        v.substr(0, kMagic.size()) != kMagic)
      Fail("packet", core::ProblemKind::syntax);
    pos_ = kMagic.size();
  }
  std::uint8_t Byte() {
    if (pos_ >= in_.size())
      Fail("packet", core::ProblemKind::incomplete);
    return in_[pos_++];
  }
  bool Bool() {
    auto v = Byte();
    if (v > 1U)
      Fail("packet", core::ProblemKind::not_canonical);
    return v != 0U;
  }
  std::uint64_t U64() {
    std::uint64_t v = 0;
    for (int s = 56; s >= 0; s -= 8)
      v |= std::uint64_t(Byte()) << s;
    return v;
  }
  std::int64_t I64() { return static_cast<std::int64_t>(U64()); }
  std::string String() {
    auto n = U64();
    if (n > in_.size() - pos_)
      Fail("packet", core::ProblemKind::invalid_value);
    auto v = std::string(in_.substr(pos_, n));
    pos_ += n;
    return v;
  }
  void Finish() const {
    if (pos_ != in_.size())
      Fail("packet", core::ProblemKind::not_canonical);
  }

private:
  std::string_view in_;
  std::size_t pos_{};
};
template <class T> void S(Writer &w, const T &v) { w.String(v.value()); }
template <class T> T S(Reader &r) { return T(r.String()); }
template <class T> void G(Writer &w, T v) { w.U64(v.value()); }
template <class T> T G(Reader &r) { return T(r.U64()); }
void Enum(Writer &w, auto v) { w.U64(static_cast<std::uint64_t>(v)); }
template <class T> T Enum(Reader &r, std::uint64_t count,
                          const std::string_view path) {
  const auto value = r.U64();
  if (value >= count) {
    Fail(path, core::ProblemKind::unsupported);
  }
  return static_cast<T>(value);
}
// An application role (contract 1.2): 1-16; 0 is invalid.
void Role(Writer &w, const core::ApplicationRole role) { Enum(w, role); }
core::ApplicationRole Role(Reader &r) {
  const auto role = Enum<core::ApplicationRole>(r, 17U, "request.owner_role");
  if (static_cast<std::uint8_t>(role) == 0U)
    Fail("request.owner_role", core::ProblemKind::unsupported);
  return role;
}
// A request key (contract 1.4) as its two big-endian halves.
void Key(Writer &w, const core::RequestKey &key) {
  w.U64(key.high());
  w.U64(key.low());
}
core::RequestKey Key(Reader &r) {
  const auto high = r.U64();
  const auto low = r.U64();
  core::RequestKey key;
  for (std::size_t index = 0U; index < 8U; ++index) {
    key.bytes[index] = static_cast<std::uint8_t>(high >> (56U - 8U * index));
    key.bytes[8U + index] = static_cast<std::uint8_t>(low >> (56U - 8U * index));
  }
  return key;
}
template <class T> void Opt(Writer &w, const std::optional<T> &v, auto fn) {
  w.Bool(v.has_value());
  if (v)
    fn(w, *v);
}
template <class T> std::optional<T> Opt(Reader &r, auto fn) {
  return r.Bool() ? std::optional<T>(fn(r)) : std::nullopt;
}
template <class T>
void Vec(Writer &w, const std::vector<T> &v, auto fn,
         const std::string_view path) {
  if (v.size() > kMaxEntries)
    Fail(path, core::ProblemKind::cardinality);
  w.U64(v.size());
  for (const auto &x : v)
    fn(w, x);
}
template <class T>
std::vector<T> Vec(Reader &r, auto fn, const std::string_view path) {
  auto n = r.U64();
  if (n > kMaxEntries)
    Fail(path, core::ProblemKind::cardinality);
  std::vector<T> v;
  v.reserve(n);
  while (n--)
    v.push_back(fn(r));
  return v;
}
void Scope(Writer &w, const core::CellAdmissionScopeDTO &x) {
  Vec(w, x.resources, [](Writer &w, const auto &v) { S(w, v); },
      "request.scope.resources");
  Vec(w, x.configurations, [](Writer &w, const auto &v) {
    S(w, v.control_domain_id);
    S(w, v.active_configuration_id);
    G(w, v.active_configuration_generation);
  }, "request.scope.configurations");
}
core::CellAdmissionScopeDTO Scope(Reader &r) {
  return {Vec<core::ResourceId>(
              r, [](Reader &r) { return S<core::ResourceId>(r); },
              "request.scope.resources"),
          Vec<core::CellAdmissionConfigurationScopeDTO>(r, [](Reader &r) {
            return core::CellAdmissionConfigurationScopeDTO{
                S<core::ControlDomainId>(r),
                S<core::ActiveControlConfigurationId>(r),
                G<core::ActiveControlConfigurationGeneration>(r)};
          }, "request.scope.configurations")};
}
// An optional owner transaction number, typed by the owner role on decode.
void TransactionId(Writer &w, const std::optional<core::CellAdmissionOwnerTransactionId> &v) {
  Opt(w, v, [](Writer &w, const auto &id) {
    w.U64(core::CellAdmissionOwnerTransactionNumber(id));
  });
}
std::optional<core::CellAdmissionOwnerTransactionId> TransactionId(Reader &r,
                                                                   core::ApplicationRole role) {
  return Opt<core::CellAdmissionOwnerTransactionId>(r, [role](Reader &r) {
    const auto id = core::CellAdmissionOwnerTransactionIdFor(role, r.U64());
    if (!id)
      Fail("request.owner_transaction_id", core::ProblemKind::not_allowed);
    return *id;
  });
}
void Intent(Writer &w, const core::CellAdmissionClaimIntentDTO &x) {
  Enum(w, x.claim_kind);
  Role(w, x.owner_role);
  TransactionId(w, x.owner_transaction_id);
  Key(w, x.request_key);
  G(w, x.expected_admission_generation);
  Scope(w, x.scope);
  Opt(w, x.program_cycle_evidence, [](Writer &w, const auto &v) {
    S(w, v.draft_program_revision);
    S(w, v.applied_program_revision);
  });
  Opt(w, x.intervention_evidence, [](Writer &w, const auto &v) {
    Role(w, v.offering_owner_role);
    TransactionId(w, v.offer_transaction_id);
    S(w, v.offer_digest);
    Opt(w, v.parent_program_cycle_claim_generation,
        [](Writer &w, const auto &g) { G(w, g); });
  });
  Opt(w, x.program_node_evidence, [](Writer& w, const auto& v) {
    G(w, v.program_run_id);
    G(w, v.parent_program_cycle_claim_generation);
    w.String(v.node_instance_id);
    G(w, v.node_attempt_id);
    w.String(v.owner_api);
  });
}
core::CellAdmissionClaimIntentDTO Intent(Reader &r) {
  const auto kind = Enum<core::CellAdmissionClaimKindDTO>(
      r, 8U, "request.claim_kind");
  const auto role = Role(r);
  auto transaction_id = TransactionId(r, role);
  const auto key = Key(r);
  core::CellAdmissionClaimIntentDTO x{
      kind,
      role,
      std::move(transaction_id),
      key,
      G<core::AdmissionGeneration>(r),
      Scope(r),
      std::nullopt,
      std::nullopt};
  x.program_cycle_evidence =
      Opt<core::ProgramCycleAdmissionEvidenceDTO>(r, [](Reader &r) {
        return core::ProgramCycleAdmissionEvidenceDTO{
            S<core::ProgramRevision>(r), S<core::ProgramRevision>(r)};
      });
  x.intervention_evidence =
      Opt<core::CellAdmissionInterventionEvidenceDTO>(r, [](Reader &r) {
        const auto offering_role = Role(r);
        auto offer_transaction_id = TransactionId(r, offering_role);
        return core::CellAdmissionInterventionEvidenceDTO{
            offering_role, std::move(offer_transaction_id),
            S<core::ContentDigest>(r),
            Opt<core::CellAdmissionClaimGeneration>(r, [](Reader &r) {
              return G<core::CellAdmissionClaimGeneration>(r);
            })};
      });
  x.program_node_evidence = Opt<core::ProgramNodeAdmissionEvidenceDTO>(r, [](Reader& r) {
    return core::ProgramNodeAdmissionEvidenceDTO{
        G<core::ProgramRunNumber>(r), G<core::CellAdmissionClaimGeneration>(r), r.String(),
        G<core::NodeAttemptNumber>(r), r.String()};
  });
  return x;
}
void Claim(Writer &w, const core::CellAdmissionClaimDTO &x) {
  Intent(w, x.intent);
  G(w, x.claim_generation);
  G(w, x.acquired_admission_generation);
  w.I64(x.accepted_at_ns);
}
core::CellAdmissionClaimDTO Claim(Reader &r) {
  return {Intent(r), G<core::CellAdmissionClaimGeneration>(r),
          G<core::AdmissionGeneration>(r), r.I64()};
}
void Release(Writer &w, const core::CellAdmissionClaimReleaseDTO &x) {
  Role(w, x.owner_role);
  TransactionId(w, x.owner_transaction_id);
  Key(w, x.request_key);
  G(w, x.acquired_admission_generation);
  G(w, x.claim_generation);
  Enum(w, x.settlement.settlement_kind);
  S(w, x.settlement.evidence_digest);
}
core::CellAdmissionClaimReleaseDTO Release(Reader &r) {
  const auto role = Role(r);
  auto transaction_id = TransactionId(r, role);
  const auto key = Key(r);
  const auto acquired = G<core::AdmissionGeneration>(r);
  const auto generation = G<core::CellAdmissionClaimGeneration>(r);
  const auto kind = Enum<core::CellAdmissionSettlementKindDTO>(
      r, 4U, "request.settlement.kind");
  return {role, std::move(transaction_id), key, acquired, generation,
          {kind, S<core::ContentDigest>(r)}};
}
// The Manager-Apply facts beside an acquire or a release: a presence byte,
// then the candidate bundle or the Apply's outcome.
void AcquireFacts(Writer &w, const core::RetainedBundleId *candidate) {
  w.Bool(candidate != nullptr);
  if (candidate) S(w, *candidate);
}
std::optional<core::RetainedBundleId> AcquireFacts(Reader &r) {
  auto candidate = Opt<core::RetainedBundleId>(
      r, [](Reader &r) { return S<core::RetainedBundleId>(r); });
  if (candidate && candidate->empty())
    Fail("request.candidate_retained_bundle_id", core::ProblemKind::empty);
  return candidate;
}
void ReleaseFacts(Writer &w, const core::ManagerApplyReleaseOutcomeDTO *outcome) {
  w.Bool(outcome != nullptr);
  if (!outcome) return;
  G(w, outcome->apply_id);
  G(w, outcome->apply_generation);
  w.Bool(outcome->succeeded);
}
std::optional<core::ManagerApplyReleaseOutcomeDTO> ReleaseFacts(Reader &r) {
  auto outcome = Opt<core::ManagerApplyReleaseOutcomeDTO>(r, [](Reader &r) {
    return core::ManagerApplyReleaseOutcomeDTO{
        G<core::ApplyId>(r), G<core::ApplyGeneration>(r), r.Bool()};
  });
  if (outcome && (!outcome->apply_id.nonzero() || !outcome->apply_generation.nonzero()))
    Fail("request.outcome", core::ProblemKind::invalid_value);
  return outcome;
}
void ProgramCycle(Writer &w, const core::ProgramCycleStatusDTO &x) {
  w.U64(x.cycle_generation);
  Enum(w, x.state);
  Opt(w, x.program_run_id, [](Writer &w, const auto &v) { G(w, v); });
  Opt(w, x.cycle_claim_generation, [](Writer &w, const auto &v) { G(w, v); });
  Opt(w, x.terminal_or_settlement_reference,
      [](Writer &w, const auto &v) { S(w, v); });
  Opt(w, x.accepted_reset, [](Writer &w, const auto &reset) {
    Key(w, reset.request_key);
    S(w, reset.request_payload_digest);
    w.Bool(reset.reload_initial_scene);
    w.Bool(reset.reset_robot_position);
    Opt(w, reset.reset_claim_generation,
        [](Writer &w, const auto &generation) { G(w, generation); });
  });
}

core::ProgramCycleStatusDTO ProgramCycle(Reader &r) {
  return core::ProgramCycleStatusDTO{
      r.U64(),
      Enum<core::ProgramCycleStateDTO>(
          r, 8U, "request.program_cycle_status.state"),
      Opt<core::ProgramRunNumber>(
          r, [](Reader &r) { return G<core::ProgramRunNumber>(r); }),
      Opt<core::CellAdmissionClaimGeneration>(
          r,
          [](Reader &r) { return G<core::CellAdmissionClaimGeneration>(r); }),
      Opt<core::ContentDigest>(
          r, [](Reader &r) { return S<core::ContentDigest>(r); }),
      Opt<core::AcceptedProgramResetDTO>(r, [](Reader &r) {
        return core::AcceptedProgramResetDTO{
            Key(r),
            S<core::ContentDigest>(r),
            r.Bool(),
            r.Bool(),
            Opt<core::CellAdmissionClaimGeneration>(r, [](Reader &r) {
              return G<core::CellAdmissionClaimGeneration>(r);
            })};
      })};
}

void RecoveryQuery(Writer &w,
                   const core::CellAdmissionRecoveryReceiptQueryDTO &x) {
  Intent(w, x.intent);
  Opt(w, x.expected_claim,
      [](Writer &w, const auto &v) { Claim(w, v); });
  Opt(w, x.expected_release,
      [](Writer &w, const auto &v) { Release(w, v); });
}
core::CellAdmissionRecoveryReceiptQueryDTO RecoveryQuery(Reader &r) {
  auto result = core::CellAdmissionRecoveryReceiptQueryDTO{
      Intent(r),
      Opt<core::CellAdmissionClaimDTO>(
          r, [](Reader &r) { return Claim(r); }),
      Opt<core::CellAdmissionClaimReleaseDTO>(
          r, [](Reader &r) { return Release(r); })};
  if (!core::ValidateCellAdmissionRecoveryReceiptQuery(result).ok())
    Fail("request", core::ProblemKind::invalid_value);
  return result;
}
void ProgramResetSceneAuthorization(
    Writer &w, const core::ProgramResetSceneAuthorizationDTO &x) {
  G(w, x.program_run_id);
  G(w, x.cycle_claim_generation);
  S(w, x.terminal_or_settlement_reference);
  Opt(w, x.reset_claim, [](Writer& w, const auto& reset) {
    w.U64(reset.cycle_generation);
    Key(w, reset.request_key);
    S(w, reset.request_payload_digest);
    G(w, reset.reset_claim_generation);
  });
  // The Program runner's current cycle status (OD-139), last.
  ProgramCycle(w, x.program_cycle_status);
}
core::ProgramResetSceneAuthorizationDTO
ProgramResetSceneAuthorization(Reader &r) {
  auto result = core::ProgramResetSceneAuthorizationDTO{
      G<core::ProgramRunNumber>(r),
      G<core::CellAdmissionClaimGeneration>(r),
      S<core::ContentDigest>(r),
      Opt<core::ProgramResetClaimSceneAuthorizationDTO>(r, [](Reader& r) {
        return core::ProgramResetClaimSceneAuthorizationDTO{
            r.U64(), Key(r), S<core::ContentDigest>(r),
            G<core::CellAdmissionClaimGeneration>(r)};
      }),
      ProgramCycle(r)};
  if (!core::ValidateProgramResetSceneAuthorization(result).ok())
    Fail("request", core::ProblemKind::invalid_value);
  return result;
}
void RecoveryReceipt(Writer &w,
                     const core::CellAdmissionRecoveryReceiptDTO &x) {
  if (!core::ValidateCellAdmissionRecoveryReceipt(x).ok())
    Fail("response", core::ProblemKind::invalid_value);
  Enum(w, x.status);
  G(w, x.admission_generation);
  Opt(w, x.matched_claim,
      [](Writer &w, const auto &v) { Claim(w, v); });
  Opt(w, x.matched_release,
      [](Writer &w, const auto &v) { Release(w, v); });
  Vec(w, x.held_claims,
      [](Writer &w, const auto &v) { Claim(w, v); },
      "response.held_claims");
}
core::CellAdmissionRecoveryReceiptDTO RecoveryReceipt(Reader &r) {
  auto result = core::CellAdmissionRecoveryReceiptDTO{
      Enum<core::CellAdmissionRecoveryReceiptStatusDTO>(
          r, 4U, "response.status"),
      G<core::AdmissionGeneration>(r),
      Opt<core::CellAdmissionClaimDTO>(
          r, [](Reader &r) { return Claim(r); }),
      Opt<core::CellAdmissionClaimReleaseDTO>(
          r, [](Reader &r) { return Release(r); }),
      Vec<core::CellAdmissionClaimDTO>(
          r, [](Reader &r) { return Claim(r); }, "response.held_claims")};
  if (!core::ValidateCellAdmissionRecoveryReceipt(result).ok())
    Fail("response", core::ProblemKind::invalid_value);
  return result;
}

} // namespace

bool IsKernelCellAdmissionRpcPacket(std::string_view b) noexcept {
  return b.size() >= kMagic.size() && b.substr(0, kMagic.size()) == kMagic;
}

KernelCellAdmissionRpcResponse
DispatchKernelCellAdmissionRpc(core::IKernelCellAdmissionPort &kernel,
                               const KernelCellAdmissionRpcPacket &request,
                               std::shared_ptr<core::IIoSignalService>* actual_retired_service) {
  if (actual_retired_service) actual_retired_service->reset();
  const auto adopt = [](const auto &result) -> KernelCellAdmissionRpcResponse {
    return result.ok() ? KernelCellAdmissionRpcResponse{result.value()}
                       : KernelCellAdmissionRpcResponse{result.error()};
  };
  if (request.command == "cell_admission_get") {
    if (!std::holds_alternative<std::monostate>(request.request))
      Fail("request.command", core::ProblemKind::mismatch);
    return kernel.GetAuthoringAdmission();
  }
  if (request.command == "cell_admission_update_readiness")
    return adopt(kernel.UpdateCellAdmissionReadiness(
        std::get<core::CellAdmissionReadinessSnapshotDTO>(request.request),
        actual_retired_service));
  if (request.command == "cell_admission_publish_liveness") {
    const auto published = kernel.Publish(
        std::get<core::ManagerLivenessObservationDTO>(request.request));
    return published.ok() ? KernelCellAdmissionRpcResponse{std::monostate{}}
                          : KernelCellAdmissionRpcResponse{published.error()};
  }
  if (request.command == "cell_admission_acquire") {
    if (const auto *reset = std::get_if<ProgramResetClaimAcquireRequest>(&request.request))
      return adopt(kernel.AcquireProgramResetClaim(reset->intent, reset->program_cycle_status));
    if (const auto *apply = std::get_if<ManagerApplyClaimAcquireRequest>(&request.request))
      return adopt(kernel.AcquireManagerApplyClaim(apply->intent,
                                                   apply->candidate_retained_bundle_id));
    return adopt(kernel.AcquireCellAdmissionClaim(
        std::get<core::CellAdmissionClaimIntentDTO>(request.request)));
  }
  if (request.command == "cell_admission_release") {
    if (const auto *apply = std::get_if<ManagerApplyClaimReleaseRequest>(&request.request))
      return adopt(kernel.ReleaseManagerApplyClaim(apply->release, apply->outcome));
    return adopt(kernel.ReleaseCellAdmissionClaim(
        std::get<core::CellAdmissionClaimReleaseDTO>(request.request)));
  }
  if (request.command == "cell_admission_recovery_receipt")
    return adopt(kernel.GetCellAdmissionRecoveryReceipt(
        std::get<core::CellAdmissionRecoveryReceiptQueryDTO>(
            request.request)));
  if (request.command == kPublishOperatorAlarmAttentionCommand)
    return adopt(kernel.PublishOperatorAlarmAttention(
        std::get<core::OperatorAlarmAttentionSnapshotDTO>(request.request)));
  if (request.command == "cell_admission_validate_program_reset_scene") {
    const auto validated = kernel.ValidateProgramResetSceneAuthorization(
        std::get<core::ProgramResetSceneAuthorizationDTO>(request.request));
    return validated.ok() ? KernelCellAdmissionRpcResponse{std::monostate{}}
                          : KernelCellAdmissionRpcResponse{validated.error()};
  }
  Fail("request.command", core::ProblemKind::unsupported);
}
std::string
EncodeKernelCellAdmissionRpcRequest(const KernelCellAdmissionRpcPacket &x) {
  // `cell_admission_update_readiness` and `cell_admission_publish_liveness`
  // travel on the liveness channel, typed (host_liveness.fbs).
  const bool get = x.command == "cell_admission_get";
  const bool acquire = x.command == "cell_admission_acquire";
  const bool release = x.command == "cell_admission_release";
  const bool recovery_receipt =
      x.command == "cell_admission_recovery_receipt";
  const bool program_reset_scene =
      x.command == "cell_admission_validate_program_reset_scene";
  if (!get && !acquire && !release && !recovery_receipt && !program_reset_scene)
    Fail("request.command", core::ProblemKind::unsupported);
  if ((get && !std::holds_alternative<std::monostate>(x.request)) ||
      (acquire &&
       !std::holds_alternative<core::CellAdmissionClaimIntentDTO>(x.request) &&
       !std::holds_alternative<ManagerApplyClaimAcquireRequest>(x.request)) ||
      (release &&
       !std::holds_alternative<core::CellAdmissionClaimReleaseDTO>(
           x.request) &&
       !std::holds_alternative<ManagerApplyClaimReleaseRequest>(x.request)) ||
      (recovery_receipt &&
       !std::holds_alternative<
           core::CellAdmissionRecoveryReceiptQueryDTO>(x.request)) ||
      (program_reset_scene &&
       !std::holds_alternative<core::ProgramResetSceneAuthorizationDTO>(
           x.request)))
    Fail("request.command", core::ProblemKind::mismatch);
  Writer w;
  w.out_.append(kMagic);
  w.String(x.command);
  std::visit(
      [&](const auto &v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (!std::is_same_v<T, std::monostate>) {
          if constexpr (std::is_same_v<T, core::CellAdmissionReadinessSnapshotDTO> ||
                        std::is_same_v<T, core::ManagerLivenessObservationDTO>)
            Fail("request.command", core::ProblemKind::not_allowed);
          else if constexpr (std::is_same_v<T,
                                            core::CellAdmissionClaimIntentDTO>) {
            Intent(w, v);
            AcquireFacts(w, nullptr);
          } else if constexpr (std::is_same_v<T, ManagerApplyClaimAcquireRequest>) {
            Intent(w, v.intent);
            AcquireFacts(w, &v.candidate_retained_bundle_id);
          } else if constexpr (std::is_same_v<T,
                                              core::CellAdmissionClaimReleaseDTO>) {
            Release(w, v);
            ReleaseFacts(w, nullptr);
          } else if constexpr (std::is_same_v<T, ManagerApplyClaimReleaseRequest>) {
            Release(w, v.release);
            ReleaseFacts(w, &v.outcome);
          } else if constexpr (std::is_same_v<
                                 T, core::ProgramResetSceneAuthorizationDTO>)
            ProgramResetSceneAuthorization(w, v);
          else if constexpr (std::is_same_v<
                                 T, core::OperatorAlarmAttentionSnapshotDTO>)
            Fail("request.command", core::ProblemKind::not_allowed);
          else if constexpr (std::is_same_v<T, ProgramResetClaimAcquireRequest>)
            Fail("request.command", core::ProblemKind::not_allowed);
          else
            RecoveryQuery(w, v);
        }
      },
      x.request);
  return std::move(w).Finish();
}
KernelCellAdmissionRpcPacket
DecodeKernelCellAdmissionRpcRequest(std::string_view b) {
  Reader r(b);
  auto command = r.String();
  KernelCellAdmissionRpcRequest x;
  if (command == "cell_admission_get")
    x = std::monostate{};
  else if (command == "cell_admission_acquire") {
    auto v = Intent(r);
    if (!core::ValidateCellAdmissionClaimIntent(v).ok())
      Fail("request", core::ProblemKind::invalid_value);
    if (auto candidate = AcquireFacts(r)) {
      if (v.claim_kind != core::CellAdmissionClaimKindDTO::kManagerApply)
        Fail("request.candidate_retained_bundle_id",
             core::ProblemKind::not_allowed);
      x = ManagerApplyClaimAcquireRequest{std::move(v), std::move(*candidate)};
    } else {
      x = std::move(v);
    }
  } else if (command == "cell_admission_release") {
    auto v = Release(r);
    if (!core::ValidateCellAdmissionClaimRelease(v).ok())
      Fail("request", core::ProblemKind::invalid_value);
    if (auto outcome = ReleaseFacts(r))
      x = ManagerApplyClaimReleaseRequest{std::move(v), *outcome};
    else
      x = std::move(v);
  } else if (command == "cell_admission_recovery_receipt")
    x = RecoveryQuery(r);
  else if (command == "cell_admission_validate_program_reset_scene")
    x = ProgramResetSceneAuthorization(r);
  else
    Fail("request.command", core::ProblemKind::unsupported);
  r.Finish();
  return {std::move(command), std::move(x)};
}
std::string
EncodeKernelCellAdmissionRpcResponse(std::string_view command,
                                     const KernelCellAdmissionRpcResponse &x) {
  if (command != "cell_admission_get" &&
      command != "cell_admission_update_readiness" &&
      command != "cell_admission_publish_liveness" &&
      command != "cell_admission_acquire" &&
      command != "cell_admission_release" &&
      command != "cell_admission_recovery_receipt" &&
      command != "cell_admission_validate_program_reset_scene")
    Fail("response.command", core::ProblemKind::unsupported);
  if (command == "cell_admission_acquire" &&
      !std::holds_alternative<core::CellAdmissionClaimDTO>(x) &&
      !std::holds_alternative<core::ErrorDTO>(x))
    Fail("response", core::ProblemKind::mismatch);
  if (command == "cell_admission_recovery_receipt" &&
      !std::holds_alternative<core::CellAdmissionRecoveryReceiptDTO>(x) &&
      !std::holds_alternative<core::ErrorDTO>(x))
    Fail("response", core::ProblemKind::mismatch);
  if (command == "cell_admission_publish_liveness" &&
      !std::holds_alternative<std::monostate>(x) &&
      !std::holds_alternative<core::ErrorDTO>(x))
    Fail("response", core::ProblemKind::mismatch);
  if (command == "cell_admission_validate_program_reset_scene" &&
      !std::holds_alternative<std::monostate>(x) &&
      !std::holds_alternative<core::ErrorDTO>(x))
    Fail("response", core::ProblemKind::mismatch);
  if (command != "cell_admission_acquire" &&
      command != "cell_admission_recovery_receipt" &&
      command != "cell_admission_publish_liveness" &&
      command != "cell_admission_validate_program_reset_scene" &&
      !std::holds_alternative<core::AuthoringAdmissionDTO>(x) &&
      !std::holds_alternative<core::ErrorDTO>(x))
    Fail("response", core::ProblemKind::mismatch);
  Writer w;
  w.out_.append(kMagic);
  w.String(command);
  std::visit(
      [&](const auto &v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          w.Byte(4);
        } else if constexpr (std::is_same_v<T, core::AuthoringAdmissionDTO>) {
          w.Byte(0);
          w.Bool(v.authoring_allowed);
          G(w, v.admission_generation);
        } else if constexpr (std::is_same_v<T, core::CellAdmissionClaimDTO>) {
          w.Byte(1);
          Claim(w, v);
        } else if constexpr (std::is_same_v<
                                 T, core::CellAdmissionRecoveryReceiptDTO>) {
          w.Byte(3);
          RecoveryReceipt(w, v);
        } else if constexpr (std::is_same_v<
                                 T, core::OperatorAlarmAttentionAcceptedDTO>) {
          Fail("response", core::ProblemKind::not_allowed);
        } else {
          w.Byte(2);
          w.String(PackError(v));
        }
      },
      x);
  return std::move(w).Finish();
}
KernelCellAdmissionRpcResponsePacket
DecodeKernelCellAdmissionRpcResponse(std::string_view b) {
  Reader r(b);
  auto command = r.String();
  if (command != "cell_admission_get" &&
      command != "cell_admission_update_readiness" &&
      command != "cell_admission_publish_liveness" &&
      command != "cell_admission_acquire" &&
      command != "cell_admission_release" &&
      command != "cell_admission_recovery_receipt" &&
      command != "cell_admission_validate_program_reset_scene")
    Fail("response.command", core::ProblemKind::unsupported);
  auto tag = r.Byte();
  KernelCellAdmissionRpcResponse x;
  if (tag == 0)
    x = core::AuthoringAdmissionDTO{r.Bool(), G<core::AdmissionGeneration>(r)};
  else if (tag == 1)
    x = Claim(r);
  else if (tag == 2) {
    x = UnpackError(r.String(), "response.error");
  } else if (tag == 3)
    x = RecoveryReceipt(r);
  else if (tag == 4)
    x = std::monostate{};
  else
    Fail("response", core::ProblemKind::unsupported);
  if (const auto *claim = std::get_if<core::CellAdmissionClaimDTO>(&x);
      claim != nullptr &&
      (!core::ValidateCellAdmissionClaimIntent(claim->intent).ok() ||
       claim->claim_generation.value() == 0U ||
       claim->acquired_admission_generation.value() == 0U))
    Fail("response", core::ProblemKind::invalid_value);
  r.Finish();
  return {std::move(command), std::move(x)};
}
}
