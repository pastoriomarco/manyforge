#pragma once

// The host's typed command answer (OD-470 (b), (ax); WIRE-SWITCH-042 W2c):
// every command handler writes its ok:true value into the caller's builder
// (one encoder per answering thread) and returns its `Reply` arm, or returns
// its refusal. The execution command sockets finish it as an
// `ExecutionReply` (MFXR); the engine link (L1) wraps the same table as the
// row's `L1Accepted` / `L1Result` value, or the refusal as a `LinkError`.

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>

#include "execution_host_history_record.hpp"

#include <flatbuffers/flatbuffers.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

/// A command's ok:true value: the `Reply` arm and its table, written into the
/// builder the handler was given. On L1 the table is the row's answer value
/// (the same schema table), embedded as is.
struct ReplyValue {
  link::Reply type{link::Reply::NONE};
  flatbuffers::Offset<void> value{};
};

/// A command's refusal: its error (typed on the wire at the edge that sends
/// it: ExecutionRefusal on the sockets, LinkError on L1) and the members a
/// few refusals keep beside it on the sockets (ExecutionRefusal), written into
/// the same builder by the producer when present.
struct ReplyRefusal {
  core::ErrorDTO error;
  /// The producer written when the error's own `producer` is empty (empty:
  /// WriteLinkError's default, "kernel").
  std::string_view producer{};
  std::optional<link::RefusedCommand> refused_command;
  std::optional<std::uint64_t> admission_generation;
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ActiveTcpRobot>>> active_tcp{};
  flatbuffers::Offset<link::MotionPathPreview> diagnostic_preview{};
  flatbuffers::Offset<link::EventsRefusalFacts> events_facts{};
  /// The refusal's History record (OD-521 (1), OD-547 (1)), whose reference
  /// the error carries; written once the refusal went out (SendResponse),
  /// never before.
  std::vector<std::shared_ptr<HostHistoryRecord>> history;
};

using ReplyOutcome = std::variant<ReplyValue, ReplyRefusal>;

/// The ok:true outcome of `value`, the `type` arm's table.
template <class T>
[[nodiscard]] ReplyOutcome Ok(const link::Reply type, const flatbuffers::Offset<T> value) {
  return ReplyValue{type, value.Union()};
}

/// A refusal of the owner's error (its own producer, else `producer`).
[[nodiscard]] inline ReplyOutcome Refuse(core::ErrorDTO error, const std::string_view producer = {}) {
  ReplyRefusal refusal;
  refusal.error = std::move(error);
  refusal.producer = producer;
  return refusal;
}

/// A refusal the host itself writes (producer "kernel").
[[nodiscard]] inline ReplyOutcome RefuseKernel(core::ErrorDTO error) {
  return Refuse(std::move(error), "kernel");
}

[[nodiscard]] inline bool Accepted(const ReplyOutcome &outcome) noexcept {
  return std::holds_alternative<ReplyValue>(outcome);
}

}  // namespace manyforge::roboplan_backend::host_detail
