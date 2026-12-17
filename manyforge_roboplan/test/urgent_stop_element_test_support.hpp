#pragma once

#include "execution_host_engine_elements.hpp"
#include "execution_host_typed_values.hpp"

#include <gtest/gtest.h>
#include <manyforge_core/resource_addressed_execution_kernel.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements::test {

inline std::shared_ptr<const core::ProgramRunExecutionCaptureDTO> SelectionCapture(
    std::uint64_t run, std::uint32_t nodes,
    std::vector<core::ProgramExecutionSelectionDTO> groups = {}) {
  auto table = std::make_shared<core::ProgramExecutionTableDTO>();
  for (std::uint32_t index = 0U; index < nodes; ++index)
    table->nodes.push_back({core::ProgramNodeInstanceId("node_" + std::to_string(index)), {}, {}});
  table->named_selections = std::move(groups);
  return std::make_shared<const core::ProgramRunExecutionCaptureDTO>(
      core::ProgramRunExecutionCaptureDTO{
          core::CellAdmissionClaimGeneration(3U), core::ProgramRunNumber(run),
          core::ProgramRevision("program-revision"), core::ProgramBindingId("binding.fixture"),
          core::RetainedBundleId("bundle"), core::GraphRevision("graph"), std::move(table)});
}

/// Exercise the element-side handoff of the urgent command surface. The bench
/// supplies the Kernel submission, while EngineElements owns the L1 result.
inline std::optional<std::uint64_t> SubmitUrgentStop(
    EngineElements &elements, EngineHost &host, const std::uint64_t id, const std::uint64_t run,
    const link::L1Request row, const link::Command command, const flatbuffers::FlatBufferBuilder &request,
    const flatbuffers::Offset<void> body, const core::ProgramSelectionSnapshot *selection = nullptr) {
  if (!elements.ReserveUrgentStop(id, run, row)) {
    ADD_FAILURE() << "Unable to reserve the L1 result for urgent Stop " << id;
    return std::nullopt;
  }
  Builder answer;
  const auto *command_body = request.GetCurrentBufferPointer() + request.GetSize() - body.o;
  const auto outcome = host.Run(command, command_body, Lane::kStableKernel, answer, {});
  const auto bytes = typed_values::FinishExecutionReply(answer, outcome);
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  const link::StopAccepted *accepted = nullptr;
  if (link::VerifyExecutionReplyBuffer(verifier)) {
    const auto *reply = link::GetExecutionReply(bytes.data());
    switch (command) {
      case link::Command::stop:
      case link::Command::stop_program_selection:
        if (const auto *value = reply->reply_as_stop()) accepted = value->accepted();
        break;
      case link::Command::stop_program_run:
        if (const auto *value = reply->reply_as_stop_program_run()) accepted = value->accepted();
        break;
      case link::Command::cell_stop:
        if (const auto *value = reply->reply_as_cell_stop()) accepted = value->accepted();
        break;
      default: break;
    }
  }
  if (accepted == nullptr || accepted->event_id() == 0U) {
    elements.ReleaseUrgentStop(id);
    ADD_FAILURE() << "Missing verified urgent acceptance for Stop " << id;
    return std::nullopt;
  }
  elements.BindUrgentStop(id, accepted->event_id(), selection);
  return accepted->event_id();
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements::test
