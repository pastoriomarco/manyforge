// Arrival recorder of the latency suite (OD-441; ported from the 0.2.x
// suite of 2026-11-13, controller_state output dropped).
//
// Test-side observer: subscribes to the public topics of the stock
// controllers (the action status of follow_joint_trajectory and gripper_cmd,
// speed_scaling_input) and prints one line per change on stdout. It is an
// extra subscriber only: it serves nothing, remaps nothing and links nothing
// of ManyForge, so it measures every release unchanged.
//
// Clock: every timestamp is CLOCK_MONOTONIC (std::chrono::steady_clock), the
// clock of the execution host, the engine and Python time.monotonic_ns().
// The arrival instant is the RMW reception timestamp (system clock, taken by
// the DDS receive thread) converted to monotonic with an offset sampled in
// the same callback, so the recorder's own executor delay is excluded; the
// callback instant is printed as well.
//
// stdin: QUIT. Options: --cpu <n> pins the process before any thread exists;
// --fifo <prio> makes it SCHED_FIFO (the rig only, never the product). Both
// are reported as RIG lines (granted or denied).
//
// Output lines (space separated):
//   RIG <key> <value>
//   STATUS <recv_mono_ns> <cb_mono_ns> <topic> <goal_uuid_hex> <status>
//   SCALE  <recv_mono_ns> <cb_mono_ns> <topic> <factor>
#include <action_msgs/msg/goal_status_array.hpp>
#include <control_msgs/msg/speed_scaling_factor.hpp>
#include <rclcpp/rclcpp.hpp>

#include <sched.h>
#include <time.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

std::int64_t mono_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}
std::int64_t real_ns() {
  timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

std::mutex out_mutex;
void emit(const std::string& line) {
  std::lock_guard lock(out_mutex);
  std::fputs(line.c_str(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

// Reception instant in CLOCK_MONOTONIC; the callback instant when the RMW
// does not fill received_timestamp (reported once as RIG).
std::int64_t reception_mono(const rclcpp::MessageInfo& info, std::int64_t cb_mono) {
  const auto received = info.get_rmw_message_info().received_timestamp;
  if (received <= 0) {
    static std::once_flag once;
    std::call_once(once, [] { emit("RIG reception_timestamp unavailable"); });
    return cb_mono;
  }
  return received - (real_ns() - mono_ns());
}

std::string uuid_hex(const std::array<std::uint8_t, 16>& uuid) {
  static const char* digits = "0123456789abcdef";
  std::string out(32, '0');
  for (std::size_t i = 0; i < 16; ++i) {
    out[2 * i] = digits[uuid[i] >> 4];
    out[2 * i + 1] = digits[uuid[i] & 0xf];
  }
  return out;
}

bool ends_with(const std::string& text, const std::string& suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

class Recorder final : public rclcpp::Node {
 public:
  Recorder() : Node("mf_latency_recorder") {
    discover_ = create_wall_timer(std::chrono::milliseconds(500), [this] { Discover(); });
  }

 private:
  void Discover() {
    for (const auto& [name, types] : get_topic_names_and_types()) {
      if (subscribed_.count(name)) continue;
      const bool action_status = ends_with(name, "/_action/status") &&
          (name.find("follow_joint_trajectory") != std::string::npos ||
           name.find("gripper_cmd") != std::string::npos);
      if (action_status) {
        SubscribeStatus(name);
      } else if (ends_with(name, "/speed_scaling_input")) {
        SubscribeScale(name);
      } else {
        continue;
      }
      subscribed_.insert(name);
      emit("RIG subscribed " + name);
    }
  }

  void SubscribeStatus(const std::string& topic) {
    // Publisher: reliable, transient_local, keep_last(1). Reader depth 100 so
    // a quick ACCEPTED->EXECUTING or CANCELING->CANCELED pair cannot overwrite
    // the first change before the recorder takes it.
    const auto qos = rclcpp::QoS(rclcpp::KeepLast(100)).reliable().transient_local();
    subs_.push_back(create_subscription<action_msgs::msg::GoalStatusArray>(
        topic, qos,
        [this, topic](const action_msgs::msg::GoalStatusArray& msg, const rclcpp::MessageInfo& info) {
          const auto cb = mono_ns();
          const auto recv = reception_mono(info, cb);
          auto& last = last_status_[topic];
          for (const auto& status : msg.status_list) {
            const auto id = uuid_hex(status.goal_info.goal_id.uuid);
            const auto it = last.find(id);
            if (it != last.end() && it->second == status.status) continue;
            last[id] = status.status;
            emit("STATUS " + std::to_string(recv) + " " + std::to_string(cb) + " " + topic + " " +
                 id + " " + std::to_string(static_cast<int>(status.status)));
          }
        }));
  }

  void SubscribeScale(const std::string& topic) {
    // Compatible with the host's publisher (reliable, transient_local, depth 1).
    const auto qos = rclcpp::QoS(rclcpp::KeepLast(100)).reliable().transient_local();
    subs_.push_back(create_subscription<control_msgs::msg::SpeedScalingFactor>(
        topic, qos,
        [topic](const control_msgs::msg::SpeedScalingFactor& msg, const rclcpp::MessageInfo& info) {
          const auto cb = mono_ns();
          const auto recv = reception_mono(info, cb);
          char factor[32];
          std::snprintf(factor, sizeof factor, "%.6f", msg.factor);
          emit("SCALE " + std::to_string(recv) + " " + std::to_string(cb) + " " + topic + " " + factor);
        }));
  }

  rclcpp::TimerBase::SharedPtr discover_;
  std::vector<rclcpp::SubscriptionBase::SharedPtr> subs_;
  std::set<std::string> subscribed_;
  std::map<std::string, std::map<std::string, int>> last_status_;
};

}  // namespace

int main(int argc, char** argv) {
  int fifo_priority = 0;
  int cpu = -1;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--fifo" && i + 1 < argc) fifo_priority = std::stoi(argv[++i]);
    else if (arg == "--cpu" && i + 1 < argc) cpu = std::stoi(argv[++i]);
  }
  // Before rclcpp::init, so the DDS threads inherit both settings.
  if (cpu >= 0) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    const int rc = sched_setaffinity(0, sizeof set, &set);
    emit(std::string("RIG cpu ") + (rc == 0 ? std::to_string(cpu) : "denied"));
  }
  if (fifo_priority > 0) {
    sched_param param{};
    param.sched_priority = fifo_priority;
    const int rc = sched_setscheduler(0, SCHED_FIFO, &param);
    emit(std::string("RIG sched_fifo ") + (rc == 0 ? std::to_string(fifo_priority) : "denied"));
  }
  rclcpp::init(argc, argv);
  auto node = std::make_shared<Recorder>();
  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(node);
  std::thread spin([&] { executor.spin(); });
  // cancel() before spin() has started is overwritten by spin().
  while (!executor.is_spinning()) std::this_thread::yield();
  emit("RIG ready " + std::to_string(mono_ns()));

  std::string line;
  while (std::getline(std::cin, line)) {
    if (line == "QUIT") break;
    emit("RIG error unknown_command");
  }
  executor.cancel();
  spin.join();
  rclcpp::shutdown();
  return 0;
}
