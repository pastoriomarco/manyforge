#pragma once

#include <manyforge_core/journal_record.hpp>
#include <manyforge_link_schema/l1_values_generated.h>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <vector>

namespace manyforge::roboplan_backend {

/// One immutable Apply view. Retained adapters keep the old view until the new
/// composition is installed. A goal pins its view through late settlement.
struct DataExchangeBinding {
  struct Frame {
    std::string component;
    std::string role;
    std::string compiled;
  };
  std::string cell_frame;
  std::vector<Frame> frames;
  std::vector<std::string> operations;
  std::set<std::uint32_t> indices;
  std::function<std::optional<core::ErrorReference>(core::JournalDataExchangeCompleted)> record;
};

class IDataExchange {
 public:
  using Done = std::function<void(std::vector<std::uint8_t>, std::optional<core::ErrorDTO>)>;
  virtual ~IDataExchange() = default;
  virtual bool Busy() const noexcept = 0;
  /// The installed Program's operations are covered by the current peer.
  virtual bool Ready() const noexcept = 0;
  virtual void Install(std::shared_ptr<const DataExchangeBinding> binding) noexcept = 0;
  /// One goal slot per component. No caller waits for an adapter or an earlier goal.
  virtual void Start(std::uint64_t program_run_id, core::ProgramNodeExecutionScopeDTO scope, const link::DataExchangeMembers &request,
                     std::stop_token cancel, Done done) noexcept = 0;
};

}  // namespace manyforge::roboplan_backend
