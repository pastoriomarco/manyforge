#pragma once

#include <manyforge_component_manager/kernel_cell_admission_rpc_internal.hpp>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>

#include "execution_host_reply.hpp"

#include <flatbuffers/flatbuffers.h>

#include <string_view>

namespace manyforge::roboplan_backend::detail {

inline constexpr std::string_view kCellAdmissionResponseApiVersion =
    "manyforge.execution_command_response.v5";

/// Strict decoder of a claim (the reply's `claim`, a recovery query's
/// `expected_claim`).
[[nodiscard]] manyforge::core::CellAdmissionClaimDTO
DecodeCellAdmissionClaim(const link::CellAdmissionClaim &claim);

[[nodiscard]] manyforge::content_identity::CanonicalValue ProgramRunnerLossValue(
    const manyforge::core::ProgramRunnerContactLossDTO &loss,
    manyforge::core::ApplicationStartId application_start_id);

/// The cell-admission arms of a verified ExecutionCommand (OD-470 (b)): each
/// body decoded to the Kernel packet, with the value rules of the DTOs; a
/// refused value throws std::invalid_argument.
[[nodiscard]] component_manager::detail::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionGetCommand &);
[[nodiscard]] component_manager::detail::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionAcquireCommand &);
[[nodiscard]] component_manager::detail::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionUpdateReadinessCommand &);
[[nodiscard]] component_manager::detail::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionReleaseCommand &);
[[nodiscard]] component_manager::detail::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionRecoveryReceiptCommand &);
[[nodiscard]] component_manager::detail::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(
    const link::CellAdmissionPublishOperatorAlarmAttentionCommand &);

/// The typed answer of one cell-admission command (ExecutionReply arm, api
/// v5): the Kernel's value written into `fbb`, or its refusal naming the
/// command (`refused_command`) with the error and its producer.
[[nodiscard]] host_detail::ReplyOutcome CellAdmissionReply(
    flatbuffers::FlatBufferBuilder &fbb, std::string_view command,
    const manyforge::component_manager::detail::KernelCellAdmissionRpcResponse &response,
    std::string_view producer = "kernel");

/// The `RefusedCommand` of a cell-admission command name.
[[nodiscard]] link::RefusedCommand CellAdmissionRefusedCommand(std::string_view command);

[[nodiscard]] manyforge::content_identity::CanonicalValue
CellAdmissionResponseValue(
    std::string_view command,
    const manyforge::component_manager::detail::
        KernelCellAdmissionRpcResponse &response,
    std::string_view producer = "kernel");

} // namespace manyforge::roboplan_backend::detail
