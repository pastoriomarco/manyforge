// One executor serializes goal admission, JointState observations and the hold
// heartbeat. The execution backend owns command policy and Stop.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <control_msgs/action/parallel_gripper_command.hpp>
#include <cstdio>
#include <memory>
#include <numbers>
#include <optional>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_action/rclcpp_action.hpp>
#include <sensor_msgs/msg/joint_state.hpp>
#include <std_msgs/msg/bool.hpp>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Action = control_msgs::action::ParallelGripperCommand;
using Handle = rclcpp_action::ServerGoalHandle<Action>;
using State = sensor_msgs::msg::JointState;
using Ready = std_msgs::msg::Bool;
using Clock = std::chrono::steady_clock;
using Seconds = std::chrono::duration<double>;
using Names = std::vector<std::string>;
using Values = std::vector<double>;

template <class T>
bool unique_names(const T& names) {
  for (auto i = names.begin(); i != names.end(); ++i)
    if (std::find(names.begin(), i, *i) != i) return false;
  return true;
}

struct Mapping {
  Names names;
  Values factors, offsets;
  size_t drive;

  Mapping(rclcpp::Node& node, const std::string& prefix,
          const std::string& joint)
      : names(node.declare_parameter(prefix + "_joint_names",
                                     Names{"finger_joint"})),
        factors(node.declare_parameter(prefix + "_multipliers", Values{1.})),
        offsets(node.declare_parameter(prefix + "_offsets", Values{0.})),
        drive(std::find(names.begin(), names.end(), joint) - names.begin()) {
    if (names.empty() || names.size() > 64 || !unique_names(names) ||
        drive == names.size() || factors.size() != names.size() ||
        offsets.size() != names.size())
      throw std::invalid_argument(
          prefix +
          " needs 1..64 unique joints including commanded_joint and matching "
          "multipliers and offsets");
    for (size_t i = 0; i < names.size(); ++i)
      if (names[i].empty() || names[i].size() > 256 ||
          !std::isfinite(factors[i]) || !std::isfinite(offsets[i]))
        throw std::invalid_argument(
            prefix + " contains invalid joint name or non-finite mapping");
  }
  double position(size_t i, double target) const {
    return factors[i] * target + offsets[i];
  }
};

class Bridge final : public rclcpp::Node {
 public:
  Bridge() : Node("manyforge_isaac_gripper_action_bridge") {
    const std::string ns = "/manyforge/isaac_ur10e_light_robot";
    const auto action =
        text("action_name", ns + "/robotiq_gripper_controller/gripper_cmd");
    const auto topic = text("command_topic", "/isaac_gripper_state");
    const auto state = text("state_topic", "/isaac_joint_states");
    const auto ready =
        text("readiness_topic", ns + "/manyforge/isaac_gripper_bridge/ready");
    if (minimum_ < 1 || minimum_ > 10000)
      throw std::invalid_argument(
          "completion_min_samples must be in [1,10000]");
    outgoing_.name = command_.names;
    outgoing_.position.resize(command_.names.size());
    feedback_->state.position = {0.};
    feedback_->state.effort = {0.};
    for (const auto& name : completion_.names) {
      if (!required_.empty()) required_ += ", ";
      required_ += name;
    }
    commands_ = create_publisher<State>(topic, 10);
    readiness_ = create_publisher<Ready>(
        ready, rclcpp::QoS(1).transient_local().reliable());
    states_ = create_subscription<State>(
        state, 10, [this](State::ConstSharedPtr msg) { observe(*msg); });
    server_ = rclcpp_action::create_server<Action>(
        this, action,
        [this](const rclcpp_action::GoalUUID&,
               std::shared_ptr<const Action::Goal> goal) {
          return admit(*goal);
        },
        [this](const std::shared_ptr<Handle>& goal) { return cancel(goal); },
        [this](const std::shared_ptr<Handle>& goal) { start(goal); });
    timer_ = create_wall_timer(
        std::chrono::duration_cast<std::chrono::nanoseconds>(period_),
        [this] { heartbeat(); });
    publish_ready(Clock::now());
    RCLCPP_INFO(get_logger(), "Isaac gripper adapter ready: %s -> %s",
                action.c_str(), topic.c_str());
  }

 private:
  std::string text(const char* key, const std::string& initial) {
    auto value = declare_parameter(key, initial);
    if (value.empty() || value.size() > 1024)
      throw std::invalid_argument(std::string(key) +
                                  " must be bounded non-empty text");
    return value;
  }
  double number(const char* key, double value, double low, double high) {
    if (!(value >= low && value <= high))
      throw std::invalid_argument(std::string(key) + " must be in [" +
                                  std::to_string(low) + ", " +
                                  std::to_string(high) + "]");
    return value;
  }
  const std::string joint_ = text("commanded_joint", "finger_joint");
  const Mapping command_{*this, "command", joint_},
      completion_{*this, "completion", joint_};
  const double tolerance_ =
      number("completion_tolerance_rad",
             declare_parameter("completion_tolerance_rad", 0.04), 0.,
             std::numbers::pi);
  const Seconds settle_{
      number("completion_settle_time_s",
             declare_parameter("completion_settle_time_s", 0.1), 0., 10.)};
  const int64_t minimum_ =
      declare_parameter<int64_t>("completion_min_samples", 3);
  const Seconds freshness_{number(
      "state_freshness_timeout_s",
      declare_parameter<double>("state_freshness_timeout_s"), 0.01, 60.)};
  const Seconds timeout_{number(
      "goal_timeout_s", declare_parameter("goal_timeout_s", 20.), 0.1, 120.)};
  // Zero disables stall detection.
  const Seconds stall_timeout_{number(
      "stall_timeout_s", declare_parameter("stall_timeout_s", 0.), 0., 120.)};
  const Seconds period_{number("publish_period_s",
                               declare_parameter("publish_period_s", 0.05),
                               0.005, 1.)};
  const bool hold_ = declare_parameter("hold_last_target", true);
  const bool require_fresh_ =
      declare_parameter("require_state_before_goal", true);
  const bool require_all_ = declare_parameter("require_all_state_joints", true);

  State outgoing_;
  std::string required_;
  std::optional<double> measured_;
  bool valid_ = false, complete_ = false, repeat_ = false;
  std::optional<bool> ready_;
  Clock::time_point received_, announced_, started_, since_;
  int64_t matches_ = 0;
  // Use the position samples available on the Isaac stream. Bound the total
  // excursion of the drive over continuous, advancing simulation samples.
  static constexpr double kStillRangeRad = 0.001;
  double low_ = 0., high_ = 0.;
  // Only a confirmed cancel or measured stall can arm one stationary retry.
  std::optional<double> retry_opening_;
  bool stationary_retry_ = false;
  std::optional<double> start_position_;
  std::chrono::nanoseconds last_stamp_{}, still_since_{};
  int64_t still_samples_ = 0;
  double target_ = 0.;
  Action::Feedback::SharedPtr feedback_ = std::make_shared<Action::Feedback>();
  rclcpp::Publisher<State>::SharedPtr commands_;
  rclcpp::Publisher<Ready>::SharedPtr readiness_;
  rclcpp::Subscription<State>::SharedPtr states_;
  // Destroy the server before a remaining handle can report a terminal result.
  std::shared_ptr<Handle> active_;
  std::shared_ptr<rclcpp_action::Server<Action>> server_;
  rclcpp::TimerBase::SharedPtr timer_;

  bool fresh(Clock::time_point t) const {
    return valid_ && t - received_ <= freshness_;
  }
  void publish_ready(Clock::time_point t) {
    Ready message;
    message.data = fresh(t) && complete_;
    if (ready_ != message.data) {
      if (ready_ && !message.data) {
        RCLCPP_WARN(get_logger(),
                    "Isaac gripper state contract not ready: expected finite "
                    "state for %s",
                    required_.c_str());
      } else {
        RCLCPP_INFO(
            get_logger(),
            "Isaac gripper state contract %s: expected finite state for %s",
            message.data ? "ready" : "not ready", required_.c_str());
      }
    } else if (t - announced_ < std::chrono::seconds(1))
      return;
    readiness_->publish(message);
    ready_ = message.data;
    announced_ = t;
  }

  bool stalled(bool match) {
    // All required joints decide arrival. Only the drive measures stillness.
    if (match || !start_position_ || !complete_ || !measured_ ||
        (!stationary_retry_ && std::abs(target_ - *measured_) >=
                                   std::abs(target_ - *start_position_) - kStillRangeRad)) {
      still_samples_ = 0;
      return false;
    }
    low_ = std::min(low_, *measured_);
    high_ = std::max(high_, *measured_);
    if (!still_samples_ || high_ - low_ > kStillRangeRad) {
      still_since_ = last_stamp_;
      low_ = high_ = *measured_;
      still_samples_ = 0;
    }
    ++still_samples_;
    return still_samples_ >= minimum_ &&
           last_stamp_ - still_since_ >= stall_timeout_;
  }

  void observe(const State& msg) {
    const auto t = Clock::now();
    if (!fresh(t)) matches_ = 0;
    const auto stamp = std::chrono::seconds(msg.header.stamp.sec) +
                       std::chrono::nanoseconds(msg.header.stamp.nanosec);
    const auto gap = stamp - last_stamp_;
    const bool advances = fresh(t) && stamp > last_stamp_ &&
                          gap <= freshness_ && gap < stall_timeout_;
    if (!advances) still_samples_ = 0;
    last_stamp_ = stamp;
    received_ = t;
    valid_ = !msg.name.empty() && msg.name.size() == msg.position.size() &&
             std::all_of(msg.position.begin(), msg.position.end(),
                         [](double p) { return std::isfinite(p); }) &&
             unique_names(msg.name);
    measured_.reset();
    complete_ = valid_;
    bool match = valid_;
    if (valid_) {
      for (size_t i = 0; i < completion_.names.size(); ++i) {
        const auto it =
            std::find(msg.name.begin(), msg.name.end(), completion_.names[i]);
        if (it == msg.name.end()) {
          complete_ = false;
          if (require_all_ || i == completion_.drive) match = false;
          continue;
        }
        const double p = msg.position[it - msg.name.begin()];
        if (i == completion_.drive) measured_ = p;
        if ((require_all_ || i == completion_.drive) &&
            std::abs(p - completion_.position(i, target_)) > tolerance_)
          match = false;
      }
    }
    if (!advances || !complete_ || !measured_) {
      still_samples_ = 0;
      retry_opening_.reset();
      stationary_retry_ = false;
    } else {
      if (retry_opening_ && std::abs(*measured_ - *retry_opening_) > kStillRangeRad)
        retry_opening_.reset();
      if (stationary_retry_ && std::abs(*measured_ - *start_position_) > kStillRangeRad)
        stationary_retry_ = false;
    }
    publish_ready(t);
    if (!active_) return;
    // Only messages received after acceptance count. No timer can add evidence.
    if (!match)
      matches_ = 0;
    else if (++matches_ == 1)
      since_ = t;
    evaluate(t, false, advances && stalled(match));
  }

  rclcpp_action::GoalResponse admit(const Action::Goal& request) {
    using Response = rclcpp_action::GoalResponse;
    finish_cancel();
    const auto& c = request.command;
    if (active_ || c.position.size() != 1 ||
        !std::isfinite(c.position.front()) ||
        std::any_of(c.effort.begin(), c.effort.end(),
                    [](double v) { return !std::isfinite(v) || v < 0.; }) ||
        (require_fresh_ && !fresh(Clock::now())) ||
        (require_all_ && !complete_))
      return Response::REJECT;
    return Response::ACCEPT_AND_EXECUTE;
  }
  void send() {
    outgoing_.header.stamp = now();
    commands_->publish(outgoing_);
  }
  void set_command(double p) {
    for (size_t i = 0; i < command_.names.size(); ++i)
      outgoing_.position[i] = command_.position(i, p);
    send();
  }
  void start(const std::shared_ptr<Handle>& goal) {
    active_ = goal;
    const double previous_target = target_;
    target_ = goal->get_goal()->command.position.front();
    started_ = Clock::now();
    still_samples_ = 0;
    start_position_ = fresh(started_) && complete_ ? measured_ : std::nullopt;
    stationary_retry_ = retry_opening_ && start_position_ && target_ == previous_target &&
                        std::abs(*start_position_ - *retry_opening_) <= kStillRangeRad;
    retry_opening_.reset();
    matches_ = 0;
    repeat_ = true;
    set_command(target_);
    feedback();
  }
  rclcpp_action::CancelResponse cancel(const std::shared_ptr<Handle>& goal) {
    if (goal != active_) return rclcpp_action::CancelResponse::REJECT;
    repeat_ = false;
    if (measured_) {
      if (complete_ && fresh(Clock::now())) retry_opening_ = measured_;
      set_command(*measured_);
    }
    // rclcpp_action transitions to CANCELING only after we return ACCEPT.
    return rclcpp_action::CancelResponse::ACCEPT;
  }
  Action::Result::SharedPtr result() {
    auto r = std::make_shared<Action::Result>();
    r->state.position = {measured_.value_or(target_)};
    r->state.effort = {0.};
    return r;
  }
  void finish_cancel() {
    if (active_ && active_->is_canceling()) {
      active_->canceled(result());
      active_.reset();
    }
  }
  void feedback() {
    feedback_->state.position.front() = measured_.value_or(target_);
    active_->publish_feedback(feedback_);
  }
  void evaluate(Clock::time_point t, bool tick, bool stopped = false) {
    finish_cancel();
    if (!active_) return;
    if (!fresh(t)) matches_ = 0;
    const bool reached = matches_ >= minimum_ && t - since_ >= settle_;
    const bool expired = t - started_ >= timeout_;
    if (tick || reached || expired || stopped) feedback();
    if (!reached && !expired && !stopped) return;
    auto r = result();
    r->reached_goal = reached;
    r->stalled = stopped && !expired && !reached;
    if (r->stalled) retry_opening_ = measured_;
    repeat_ = (reached || r->stalled) && hold_;
    if (!reached && expired) {
      active_->abort(r);
    } else {
      // Preserve the drive target. The step judges the measured stall.
      active_->succeed(r);
    }
    active_.reset();
  }
  void heartbeat() {
    const auto t = Clock::now();
    evaluate(t, true);
    if (repeat_) send();
    publish_ready(t);
  }
};
}  // namespace

int main(int argc, char** argv) {
  try {
    rclcpp::init(argc, argv);
    rclcpp::spin(std::make_shared<Bridge>());
    rclcpp::shutdown();
    return 0;
  } catch (const std::exception& error) {
    if (!rclcpp::ok() && rclcpp::contexts::get_global_default_context()
                             ->shutdown_reason()
                             .size())
      return 0;
    std::fprintf(stderr, "Isaac gripper bridge: %s\n", error.what());
    return 1;
  }
}
