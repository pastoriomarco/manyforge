#include "simulated_plc_readiness.hpp"
#include "execution_host_history_record.hpp"
#include "io_provider_lifecycle_product.hpp"

#include <atomic>
#include <cctype>
#include <map>

#include <rclcpp/executors/single_threaded_executor.hpp>
#include <rclcpp/rclcpp.hpp>
#include <std_msgs/msg/bool.hpp>
#include <std_srvs/srv/set_bool.hpp>

namespace manyforge::roboplan_backend::host_detail {
namespace {

/// `simulated_plc_exited` with the exited PLC's last output lines as outside
/// text (C19). Text and cut mark come from one output snapshot, so a
/// concurrent drain cannot change the bytes between them; the cut is marked
/// when the retained output, the detail or this ceiling left output out.
core::ErrorDTO SimulatedPlcExited(const ControllerLaunchProcess &process) {
  auto failure = core::MakeError("simulated_plc_exited");
  const auto snapshot = process.output_snapshot();
  auto tail = LaunchOutputTailDetail(snapshot.tail);
  tail.cut = tail.cut || snapshot.truncated;
  if (!tail.text.empty() || tail.cut)
    failure.external_text = std::make_unique<core::ExternalText>(CutOutputTail(tail));
  return failure;
}

}  // namespace

SimulatedPlcReadiness
WaitForSimulatedPlcEndpoints(const std::shared_ptr<rclcpp::Context> &context,
                             const SimulatedPlcPlan &plan,
                             const std::chrono::milliseconds timeout,
                             const std::function<bool()> &abandon) {
  SimulatedPlcReadiness result;
  if (!context || !context->is_valid()) {
    result.missing_services = plan.served_services;
    result.missing_topic_samples = plan.subscribed_topics;
    return result;
  }
  static std::atomic<unsigned> probes{0U};
  std::string name = "manyforge_sim_plc_probe_";
  for (const char c : plan.device_id)
    name.push_back(std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
  name += "_" + std::to_string(probes.fetch_add(1U));
  auto node = std::make_shared<rclcpp::Node>(
      name, "/manyforge",
      rclcpp::NodeOptions()
          .context(context)
          .start_parameter_services(false)
          .start_parameter_event_publisher(false)
          .use_global_arguments(false));
  rclcpp::ExecutorOptions options;
  options.context = context;
  rclcpp::executors::SingleThreadedExecutor executor(options);
  executor.add_node(node);

  std::map<std::string, rclcpp::Client<std_srvs::srv::SetBool>::SharedPtr>
      clients;
  for (const auto &service : plan.served_services)
    clients.emplace(service, node->create_client<std_srvs::srv::SetBool>(service));
  // Best effort matches any publisher reliability; only arrival matters.
  const auto qos = rclcpp::QoS(rclcpp::KeepLast(1)).best_effort().durability_volatile();
  std::map<std::string, std::shared_ptr<std::atomic<bool>>> sampled;
  std::vector<rclcpp::Subscription<std_msgs::msg::Bool>::SharedPtr> subscriptions;
  for (const auto &topic : plan.subscribed_topics) {
    auto flag = std::make_shared<std::atomic<bool>>(false);
    sampled.emplace(topic, flag);
    subscriptions.push_back(node->create_subscription<std_msgs::msg::Bool>(
        topic, qos, [flag](const std_msgs::msg::Bool &) { flag->store(true); }));
  }
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  const auto complete = [&] {
    for (const auto &[service, client] : clients)
      if (!client->service_is_ready())
        return false;
    for (const auto &[topic, flag] : sampled)
      if (!flag->load())
        return false;
    return true;
  };
  while (!complete() && std::chrono::steady_clock::now() < deadline &&
         context->is_valid() && !(abandon && abandon()))
    executor.spin_once(std::chrono::milliseconds(20));
  for (const auto &[service, client] : clients)
    if (!client->service_is_ready())
      result.missing_services.push_back(service);
  for (const auto &[topic, flag] : sampled)
    if (!flag->load())
      result.missing_topic_samples.push_back(topic);
  executor.remove_node(node);
  return result;
}

ControllerLaunchSupervisor::Ensured StartSimulatedPlcCandidate(
    ControllerLaunchSupervisor &supervisor, const SimulatedPlcPlan &plan,
    const std::filesystem::path &artifacts_root, const std::filesystem::path &manager_run_root,
    const std::string &context,
    const IoProviderDriverGroup &drivers, const bool borrowed_drivers,
    const std::shared_ptr<ControllerLaunchProcess> &installed_process,
    const SimulatedPlcWait &wait) {
  const auto ensured = supervisor.ensure(simulated_plc_launch_command(plan),
                                         artifacts_root, context);
  const auto &process = ensured.process;
  // Until ownership transfers to the caller, every exceptional exit (refusal,
  // wait/ContextProvider/probe throw) discards a fresh start; kKeep is a no-op.
  struct Unowned final {
    ControllerLaunchSupervisor &supervisor;
    const ControllerLaunchSupervisor::Ensured *ensured;
    ~Unowned() {
      if (ensured) static_cast<void>(supervisor.discard_candidate(*ensured));
    }
  } unowned{supervisor, &ensured};
  if (borrowed_drivers &&
      (ensured.decision != ControllerLaunchDecision::kKeep ||
       process != installed_process))
    throw core::TypedError(core::MakeError(
        "io_provider_lifecycle_unavailable", core::ErrorReason::driver_rebind_unavailable));
  const auto readiness = wait ? wait(process) : SimulatedPlcReadiness{};
  if (process->exited()) {
    throw core::TypedError(SimulatedPlcExited(*process));
  } else if (!readiness.ready()) {
    // C19: the missing services and topic samples are the error's details
    // (the encoder keeps the first of each); the whole error is the host's
    // History record, its reference on the error.
    link::ErrorDetailsComponentFaultT details;
    details.component_id = plan.device_id;
    details.missing_services = readiness.missing_services;
    details.missing_topic_samples = readiness.missing_topic_samples;
    auto error = core::MakeError("io_provider_lifecycle_unavailable",
                                 core::ErrorReason::driver_transport_unavailable, std::move(details));
    error.producer = "kernel";
    HostHistoryRecord record(manager_run_root, "kernel", error);
    // Sent once, without waiting for room (this thread never waits for
    // History); the reference is on the error only if History took it.
    record.Write(std::chrono::milliseconds::zero());
    throw core::TypedError(std::move(error));
  }
  if (!borrowed_drivers)
    for (const auto &driver : drivers)
      if (driver)
        driver->SetSupervisedProcessFaultSource(SimulatedPlcFaultSource(process));
  unowned.ensured = nullptr;
  return ensured;
}

std::function<std::optional<core::ErrorDTO>()>
SimulatedPlcFaultSource(std::shared_ptr<ControllerLaunchProcess> process) {
  auto source = ControllerLaunchSupervisor::fault_source(process);
  return [process = std::move(process), source = std::move(source)]()
             -> std::optional<core::ErrorDTO> {
    if (!source()) return std::nullopt;
    return SimulatedPlcExited(*process);
  };
}

} // namespace manyforge::roboplan_backend::host_detail
