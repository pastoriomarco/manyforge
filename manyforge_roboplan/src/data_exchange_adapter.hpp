#pragma once

#include <manyforge_core/generation_wake.hpp>
#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_data_interfaces/data.hpp>
#include <manyforge_roboplan/data_exchange.hpp>
#include <atomic>
#include <thread>

namespace manyforge::roboplan_backend {

/// Only the component's event worker calls Send, Cancel or Take. ROS callbacks
/// publish the action response and signal the worker. A goal owns its own
/// response, so a late callback cannot complete a successor.
struct ExchangeResponse {
  enum class Status { succeeded, cancelled, rejected, invalid, unavailable, lost, prevented, disabled, malformed, not_covered };
  Status status;
  data::Result result{};
};
class ExchangeGoal {
 public:
  virtual ~ExchangeGoal() = default;
  virtual void Cancel() = 0;
  virtual std::optional<ExchangeResponse> Take() = 0;
};
/// Absence before discovery is different from a departed server or an
/// undecodable live description. Either discovery event may arrive first.
struct ExchangePublication {
  enum class State { waiting, lost, malformed, received };
  State state{State::waiting};
  bool server_present{};
  std::shared_ptr<const data::Description> description;
  bool multiple_status_publishers{};
  bool operator==(const ExchangePublication &) const = default;
};

/// Match a retained description to its live publisher regardless of which
/// callback ran first. An incomplete graph is not proof of departure.
template <typename Writer>
struct ExchangeGraph {
  enum class Server { undiscovered, present, incomplete, lost };
  Server server{Server::undiscovered};
  std::optional<Writer> writer;
  std::shared_ptr<const Writer> status_writer;
  bool multiple_status_publishers{};

  ExchangeGraph Next(bool ready, bool gone, std::optional<Writer> source,
                     std::optional<Writer> status = {}, bool multiple_status = false) const {
    auto next = *this;
    next.writer = std::move(source);
    next.multiple_status_publishers = multiple_status;
    if (ready && status) next.server = Server::present;
    else if (server == Server::present || server == Server::incomplete)
      next.server = gone ? Server::lost : Server::incomplete;
    // Keep the last known action endpoint through partial discovery. A
    // replacement can have the same node name and no visible gap.
    if (next.server == Server::lost) next.status_writer.reset();
    else if (status && (!status_writer || *status_writer != *status))
      next.status_writer = std::make_shared<const Writer>(*status);
    return next;
  }
  bool Matches(const Writer &source) const {
    return server != Server::lost && writer && *writer == source;
  }
  bool operator==(const ExchangeGraph &) const = default;
};

class ExchangePeer {
 public:
  virtual ~ExchangePeer() = default;
  virtual ExchangePublication Published() const = 0;
  virtual bool Current(const data::Description *checked) const noexcept = 0;
  virtual std::unique_ptr<ExchangeGoal> Send(const data::Operation &operation,
                                            std::span<const data::DataValue> inputs) = 0;
};

class DataExchangeAdapter final : public core::IComponentAdapter, public IDataExchange {
 public:
  DataExchangeAdapter(std::string component, data::Description description,
                      std::shared_ptr<core::IClock> clock, std::shared_ptr<core::GenerationWake> wake,
                      std::shared_ptr<ExchangePeer> peer, std::optional<data::StandIn> script);
  ~DataExchangeAdapter() override;
  bool Busy() const noexcept override { return open_.load() != nullptr; }
  bool Ready() const noexcept override;
  void Install(std::shared_ptr<const DataExchangeBinding> binding) noexcept override;
  void Start(std::uint64_t run, core::ProgramNodeExecutionScopeDTO scope, const link::DataExchangeMembers &request,
             std::stop_token cancel, Done done) noexcept override;
  core::ComponentState State(std::int64_t now_ns) const override;
  core::ActionResult Run(core::ComponentAction action, std::stop_token stop) override;
  std::vector<core::Capability> capabilities() const override { return {}; }

 private:
  struct Call;
  enum class Readiness { waiting, lost, malformed, not_covered, ready };
  struct Observation {
    std::shared_ptr<const DataExchangeBinding> binding;
    Readiness readiness;
    ExchangePublication publication;
  };
  std::shared_ptr<const Observation> Observe(std::shared_ptr<const DataExchangeBinding> binding,
                                             ExchangePublication publication) const;
  Readiness CurrentReadiness(const Observation *observed) const noexcept;
  void Serve(std::stop_token stop);
  void Settle(Call &call, ExchangeResponse response);
  std::string component_;
  data::Description description_;
  std::shared_ptr<core::IClock> clock_;
  std::shared_ptr<core::GenerationWake> wake_;
  std::shared_ptr<ExchangePeer> peer_;
  std::optional<data::StandIn> script_;
  std::atomic<core::ComponentLifecycle> lifecycle_{core::ComponentLifecycle::kNotPrepared};
  std::atomic<std::shared_ptr<const Observation>> observation_;
  std::atomic<std::shared_ptr<Call>> open_;
  std::jthread worker_;
};

}  // namespace manyforge::roboplan_backend
