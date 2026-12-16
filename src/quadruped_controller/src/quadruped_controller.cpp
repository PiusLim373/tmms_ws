#include "quadruped_controller/quadruped_controller.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "tf2/LinearMath/Matrix3x3.h"
#include "tf2/LinearMath/Quaternion.h"

using namespace std::chrono_literals;

namespace
{
// Unitree's standard motor_state ordering for the first 12 (leg) actuators,
// matching tmms_description.urdf's joint names.
const std::array<std::string, 12> kJointNames = {
  "FR_hip_joint", "FR_thigh_joint", "FR_calf_joint",
  "FL_hip_joint", "FL_thigh_joint", "FL_calf_joint",
  "RR_hip_joint", "RR_thigh_joint", "RR_calf_joint",
  "RL_hip_joint", "RL_thigh_joint", "RL_calf_joint",
};
}  // namespace

QuadrupedController::QuadrupedController()
: Node("quadruped_controller"),
  sport_req_(this)
{
  tf_broadcaster_ = std::make_unique<tf2_ros::TransformBroadcaster>(*this);

  // /dog_odom arrives far faster than any TF consumer needs, and rosbridge relays every /tf.
  const double odom_tf_rate = declare_parameter<double>("odom_tf_rate", 50.0);  // Hz, 0 = every msg
  odom_tf_period_ = odom_tf_rate > 0.0 ? 1.0 / odom_tf_rate : 0.0;

  // System time on /clock: Lichtblick's live view uses it as "now" instead of the browser's
  // clock, so the display follows the robot even when the two clocks disagree.
  const double clock_rate = declare_parameter<double>("clock_rate", 50.0);  // Hz, 0 = off

  quadruped_cmd_vel_ui_sub_ = create_subscription<geometry_msgs::msg::Twist>(
    "/quadruped_cmd_vel_ui", 10,
    std::bind(&QuadrupedController::cmdVelUiCallback, this, std::placeholders::_1));

  // The UI's /safety_quadruped_cmd_vel_ui after nav2's assisted_teleop has checked it against
  // the local costmap. That behavior only runs while it has a goal, which this node holds
  // for as long as the robot is paused.
  quadruped_cmd_vel_teleop_sub_ = create_subscription<geometry_msgs::msg::Twist>(
    "/quadruped_cmd_vel_teleop", 10,
    std::bind(&QuadrupedController::cmdVelTeleopCallback, this, std::placeholders::_1));

  assisted_teleop_client_ = rclcpp_action::create_client<AssistedTeleop>(this, "/assisted_teleop");
  // 1Hz is the retry rate; pause and unpause also call it directly.
  assisted_teleop_timer_ = create_wall_timer(
    1s, std::bind(&QuadrupedController::assistedTeleopTimerCallback, this));

  // Nav2's final velocity, after velocity_smoother and collision_monitor. Plain Twist
  // rather than TwistStamped: nav2's TwistPublisher only stamps when
  // enable_stamped_cmd_vel is true, which defaults false and nav2_params.yaml never sets.
  cmd_vel_nav_sub_ = create_subscription<geometry_msgs::msg::Twist>(
    "/cmd_vel", 10,
    std::bind(&QuadrupedController::cmdVelNavCallback, this, std::placeholders::_1));

  // Published by the YASMIN node, which does not exist yet -- until it does, the cached
  // value stays UNLOCALIZED and that is what navigation_state reports while unpaused.
  // TRANSIENT_LOCAL for the same reason as /localization_status below: tmms_yasmin
  // publishes only on state entry, so a volatile subscriber that started second would
  // report the default until the next transition -- and sitting in IDLE, that could be
  // hours.
  yasmin_state_sub_ = create_subscription<std_msgs::msg::String>(
    "/yasmin_state",
    rclcpp::QoS(1).transient_local(),
    std::bind(&QuadrupedController::yasminStateCallback, this, std::placeholders::_1));

  // TRANSIENT_LOCAL to match localization_manager's latched publisher. This is NOT
  // optional: a default (volatile) subscriber still connects -- durability compatibility
  // runs publisher-stronger-than-subscriber -- but never receives the latched sample. The
  // two nodes start in arbitrary order, so a volatile sub would report not_started
  // indefinitely whenever this node happens to come up second.
  localization_status_sub_ = create_subscription<std_msgs::msg::String>(
    "/localization_status",
    rclcpp::QoS(1).transient_local(),
    std::bind(&QuadrupedController::localizationStatusCallback, this, std::placeholders::_1));

  // Latched too -- same reasoning: the UI needs to know which map is live the moment it
  // connects, not whenever the operator next loads one.
  current_map_sub_ = create_subscription<std_msgs::msg::String>(
    "/current_map",
    rclcpp::QoS(1).transient_local(),
    std::bind(&QuadrupedController::currentMapCallback, this, std::placeholders::_1));

  // NOT latched, unlike the three above. tmms_yasmin is the only writer, and only for plans
  // it admitted, so a refused plan never lands here. The cost is that these two fields stay
  // at their defaults until the next status change.
  curr_navplan_sub_ = create_subscription<tmms_msgs::msg::NavigationPlan>(
    "/curr_navplan", 10,
    std::bind(&QuadrupedController::currNavplanCallback, this, std::placeholders::_1));

  // The pose reported in quadruped_main_status. Latched, matching amcl's own publisher
  // (KeepLast(1) + transient_local + reliable), so a restart of this node picks up the
  // current pose at once instead of waiting for the robot to move far enough to trigger
  // amcl's next filter update.
  amcl_pose_sub_ = create_subscription<geometry_msgs::msg::PoseWithCovarianceStamped>(
    "/amcl_pose",
    rclcpp::QoS(1).transient_local(),
    std::bind(&QuadrupedController::amclPoseCallback, this, std::placeholders::_1));

  consolidated_pub_ = create_publisher<geometry_msgs::msg::Twist>(
    "/consolidated_quadruped_cmd_vel", 10);

  sport_state_sub_ = create_subscription<unitree_go::msg::SportModeState>(
    "lf/sportmodestate", 10,
    std::bind(&QuadrupedController::sportStateCallback, this, std::placeholders::_1));

  low_state_sub_ = create_subscription<unitree_go::msg::LowState>(
    "lf/lowstate", 10,
    std::bind(&QuadrupedController::lowStateCallback, this, std::placeholders::_1));

  dog_odom_sub_ = create_subscription<nav_msgs::msg::Odometry>(
    "/dog_odom", 10,
    std::bind(&QuadrupedController::dogOdomCallback, this, std::placeholders::_1));

  joint_state_pub_ = create_publisher<sensor_msgs::msg::JointState>(
    "/joint_states", 10);

  main_status_pub_ = create_publisher<tmms_msgs::msg::QuadrupedMainStatus>(
    "quadruped_main_status", 10);

  quadruped_cmd_srv_ = create_service<tmms_msgs::srv::StringTrigger>(
    "~/quadruped_cmd",
    std::bind(&QuadrupedController::quadrupedCmdCallback, this,
      std::placeholders::_1, std::placeholders::_2));

  quadruped_pose_srv_ = create_service<tmms_msgs::srv::PoseTrigger>(
    "~/quadruped_pose",
    std::bind(&QuadrupedController::quadrupedPoseCallback, this,
      std::placeholders::_1, std::placeholders::_2));

  quadruped_height_srv_ = create_service<tmms_msgs::srv::FloatTrigger>(
    "~/quadruped_height",
    std::bind(&QuadrupedController::quadrupedHeightCallback, this,
      std::placeholders::_1, std::placeholders::_2));

  quadruped_pause_srv_ = create_service<std_srvs::srv::SetBool>(
    "~/quadruped_pause",
    std::bind(&QuadrupedController::quadrupedPauseCallback, this,
      std::placeholders::_1, std::placeholders::_2));

  // HERE IS THE API CALLS TO UNITREE'S SPORT SERVICE
  motion_switcher_pub_ = create_publisher<unitree_api::msg::Request>(
    "/api/motion_switcher/request", rclcpp::QoS(10));

  sport_request_raw_pub_ = create_publisher<unitree_api::msg::Request>(
    "/api/sport/request", rclcpp::QoS(10));

  move_timer_ = create_wall_timer(
    2ms, std::bind(&QuadrupedController::moveTimerCallback, this));

  // A 20 Hz return trajectory avoids large steps while restoring the pose.
  pose_timer_ = create_wall_timer(
    50ms, std::bind(&QuadrupedController::poseTimerCallback, this));

  main_status_timer_ = create_wall_timer(
    200ms, std::bind(&QuadrupedController::mainStatusTimerCallback, this));

  // Wall timer: steady clock, so the boot-time step from 1970 to pc1's time does not stall it.
  if (clock_rate > 0.0) {
    clock_pub_ = create_publisher<rosgraph_msgs::msg::Clock>("/clock", rclcpp::ClockQoS());
    clock_timer_ = create_wall_timer(
      std::chrono::duration<double>(1.0 / clock_rate),
      std::bind(&QuadrupedController::clockTimerCallback, this));
  }

  RCLCPP_INFO(get_logger(), "Quadruped Controller node started");
}

void QuadrupedController::cmdVelNavCallback(const geometry_msgs::msg::Twist::SharedPtr msg)
{
  std::lock_guard<std::mutex> lock(vel_mutex_);
  // Mirror of the teleop gate: while the operator has the robot, nav2's stream is
  // dropped on the floor rather than cached, so it is stale again on the next unpause.
  if (paused_) {
    return;
  }
  nav_twist_ = *msg;
  last_nav_time_ = this->now();
}

void QuadrupedController::yasminStateCallback(const std_msgs::msg::String::SharedPtr msg)
{
  std::lock_guard<std::mutex> lock(vel_mutex_);
  yasmin_state_ = msg->data;
}

void QuadrupedController::localizationStatusCallback(
  const std_msgs::msg::String::SharedPtr msg)
{
  std::lock_guard<std::mutex> lock(vel_mutex_);
  localization_status_ = msg->data;
}

void QuadrupedController::currentMapCallback(const std_msgs::msg::String::SharedPtr msg)
{
  std::lock_guard<std::mutex> lock(vel_mutex_);
  current_map_ = msg->data;
}

void QuadrupedController::currNavplanCallback(
  const tmms_msgs::msg::NavigationPlan::SharedPtr msg)
{
  std::lock_guard<std::mutex> lock(vel_mutex_);
  current_navplan_id_ = msg->navplan_id;
  current_navplan_status_ = msg->status;
}

void QuadrupedController::amclPoseCallback(
  const geometry_msgs::msg::PoseWithCovarianceStamped::SharedPtr msg)
{
  // Planar by nature: amcl estimates x, y and yaw only, so z and roll/pitch are zero
  // here. The gait's height and tilt are not lost -- they stay on the
  // base_footprint -> base_link transform (see sportStateCallback).
  //
  // Updates only when amcl's filter does, i.e. every update_min_d (0.05 m) or
  // update_min_a (0.05 rad) of motion, and not at all while the robot is stationary --
  // which is correct, since a parked robot's pose does not change.
  std::lock_guard<std::mutex> lock(vel_mutex_);
  pose_ = msg->pose.pose;
}

bool QuadrupedController::isPaused()
{
  std::lock_guard<std::mutex> lock(vel_mutex_);
  return paused_;
}

bool QuadrupedController::rejectUnlessPaused(std::string & message)
{
  if (isPaused()) {
    return false;
  }
  message = "Robot is not paused; nav2 owns motion. Pause via ~/quadruped_pause first.";
  return true;
}

bool QuadrupedController::recoveryPending()
{
  std::lock_guard<std::mutex> lock(stand_lock_mutex_);
  return stand_lock_transition_ == StandLockTransition::kWaitingForRecovery;
}

void QuadrupedController::staleAllInputsLocked()
{
  // Backdate every input so nothing cached before the switch can drive the robot after
  // it. Without this a key held during autonomy would take effect the instant pause
  // engages, and teleop would keep steering for up to 1s after handing over to nav2.
  const rclcpp::Time kNever{0, 0, RCL_ROS_TIME};
  last_ui_time_ = kNever;
  last_teleop_time_ = kNever;
  last_nav_time_ = kNever;
}

void QuadrupedController::cmdVelUiCallback(const geometry_msgs::msg::Twist::SharedPtr msg)
{
  if (recoveryPending()) return;
  std::lock_guard<std::mutex> lock(vel_mutex_);
  if (!paused_) {
    return;
  }
  ui_twist_ = *msg;
  last_ui_time_ = this->now();
}

void QuadrupedController::cmdVelTeleopCallback(const geometry_msgs::msg::Twist::SharedPtr msg)
{
  if (recoveryPending()) return;
  std::lock_guard<std::mutex> lock(vel_mutex_);
  if (!paused_) {
    return;
  }
  // assisted_teleop publishes every cycle, zeros included. Take the first zero, then let the
  // input age out instead of sending Move(0,0,0) forever, which stomps the robot in place.
  const bool is_zero = msg->linear.x == 0.0 && msg->linear.y == 0.0 && msg->angular.z == 0.0;
  if (is_zero && prev_teleop_zero_) {
    return;
  }
  prev_teleop_zero_ = is_zero;
  teleop_twist_ = *msg;
  last_teleop_time_ = this->now();
}

void QuadrupedController::assistedTeleopTimerCallback()
{
  using GoalHandle = rclcpp_action::ClientGoalHandle<AssistedTeleop>;
  const bool paused = isPaused();
  const auto now = this->now();

  // A server that crashed or restarted never answers for its old goal. assisted_teleop sends
  // feedback every cycle, so a few seconds of silence means the goal is gone.
  if (assisted_teleop_state_ != TeleopGoal::kNone &&
    (now - assisted_teleop_seen_).seconds() > 3.0)
  {
    RCLCPP_WARN(get_logger(), "assisted_teleop went silent, dropping its goal");
    assisted_teleop_state_ = TeleopGoal::kNone;
    assisted_teleop_goal_.reset();
    ++assisted_teleop_seq_;
  }

  if (!paused && assisted_teleop_state_ == TeleopGoal::kActive) {
    try {
      assisted_teleop_client_->async_cancel_goal(assisted_teleop_goal_);
      assisted_teleop_state_ = TeleopGoal::kCanceling;
    } catch (const rclcpp_action::exceptions::UnknownGoalHandleError &) {
      assisted_teleop_state_ = TeleopGoal::kNone;
      assisted_teleop_goal_.reset();
    }
    return;
  }

  if (!paused || assisted_teleop_state_ != TeleopGoal::kNone ||
    !assisted_teleop_client_->action_server_is_ready())
  {
    return;
  }

  const uint64_t seq = ++assisted_teleop_seq_;
  rclcpp_action::Client<AssistedTeleop>::SendGoalOptions options;
  options.goal_response_callback = [this, seq](const GoalHandle::SharedPtr & handle) {
      if (seq != assisted_teleop_seq_) {
        // Abandoned while waiting; don't leave it running on the server.
        if (handle) {
          assisted_teleop_client_->async_cancel_goal(handle);
        }
        return;
      }
      if (!handle) {
        RCLCPP_WARN_THROTTLE(
          get_logger(), *get_clock(),                                   00, "assisted_teleop rejected the goal, retrying");
        assisted_teleop_state_ = TeleopGoal::kNone;
        return;
      }
      assisted_teleop_goal_ = handle;
      assisted_teleop_state_ = TeleopGoal::kActive;
      assisted_teleop_seen_ = this->now();
    };
  options.feedback_callback = [this, seq](
    GoalHandle::SharedPtr, const std::shared_ptr<const AssistedTeleop::Feedback>) {
      if (seq == assisted_teleop_seq_) {
        assisted_teleop_seen_ = this->now();
      }
    };
  options.result_callback = [this, seq](const GoalHandle::WrappedResult & result) {
      if (seq != assisted_teleop_seq_) {
        return;
      }
      if (result.code != rclcpp_action::ResultCode::CANCELED && isPaused()) {
        RCLCPP_WARN_THROTTLE(
          get_logger(), *get_clock(), 10000,
          "assisted_teleop goal ended (code %d), resending", static_cast<int>(result.code));
      }
      assisted_teleop_state_ = TeleopGoal::kNone;
      assisted_teleop_goal_.reset();
    };

  // time_allowance 0 = no timeout: the goal lasts until unpause cancels it.
  assisted_teleop_state_ = TeleopGoal::kPending;
  assisted_teleop_seen_ = now;
  assisted_teleop_client_->async_send_goal(AssistedTeleop::Goal(), options);
}

void QuadrupedController::sportStateCallback(
  const unitree_go::msg::SportModeState::SharedPtr msg)
  {
    {
    std::lock_guard<std::mutex> lock(sport_feedback_mutex_);
    latest_sport_mode_ = msg->mode;
    sport_stationary_ = std::isfinite(msg->velocity[0]) && std::isfinite(msg->velocity[1]) &&
      std::isfinite(msg->yaw_speed) && std::abs(msg->velocity[0]) < 0.03f &&
      std::abs(msg->velocity[1]) < 0.03f && std::abs(msg->yaw_speed) < 0.05f;
    last_sport_feedback_time_ = std::chrono::steady_clock::now();
    have_sport_feedback_ = true;
    }

    
    mode_ = msg->mode;

    // msg->position is NOT used for quadruped_main_status.pose. It is the B2's own
    // leg/IMU dead reckoning, zeroed at power-on and expressed in the robot's internal
    // odom frame -- it never sees AMCL, so it cannot answer "where am I on the map" and
    // plotting it against a map's origin/resolution is only right while odom agrees with
    // map. That field comes from /amcl_pose; see amclPoseCallback.
    //
    // base_footprint -> base_link carries only the body's height/tilt above the
    // flat ground plane; base_footprint's own planar pose comes from /dog_odom
    // (see dogOdomCallback), so yaw is intentionally dropped here.
    tf2::Quaternion body_q(
      msg->imu_state.quaternion[1], msg->imu_state.quaternion[2],
      msg->imu_state.quaternion[3], msg->imu_state.quaternion[0]);
    double roll, pitch, yaw;
    tf2::Matrix3x3(body_q).getRPY(roll, pitch, yaw);

    tf2::Quaternion tilt_q;
    tilt_q.setRPY(roll, pitch, 0.0);

    geometry_msgs::msg::TransformStamped t;
    t.header.stamp = this->now();
    t.header.frame_id = "base_footprint";
    t.child_frame_id = "base_link";
    t.transform.translation.x = 0.0;
    t.transform.translation.y = 0.0;
    t.transform.translation.z = msg->body_height;
    t.transform.rotation.x = tilt_q.x();
    t.transform.rotation.y = tilt_q.y();
    t.transform.rotation.z = tilt_q.z();
    t.transform.rotation.w = tilt_q.w();
    tf_broadcaster_->sendTransform(t);
  }

void QuadrupedController::lowStateCallback(
  const unitree_go::msg::LowState::SharedPtr msg)
{
  battery_soc_ = msg->bms_state.soc;

  sensor_msgs::msg::JointState joint_state;
  joint_state.header.stamp = this->now();
  joint_state.name.assign(kJointNames.begin(), kJointNames.end());
  joint_state.position.resize(kJointNames.size());
  joint_state.velocity.resize(kJointNames.size());
  joint_state.effort.resize(kJointNames.size());
  for (size_t i = 0; i < kJointNames.size(); ++i) {
    joint_state.position[i] = msg->motor_state[i].q;
    joint_state.velocity[i] = msg->motor_state[i].dq;
    joint_state.effort[i] = msg->motor_state[i].tau_est;
  }
  joint_state_pub_->publish(joint_state);
}

void QuadrupedController::dogOdomCallback(
  const nav_msgs::msg::Odometry::SharedPtr msg)
{
  // Throttled on the message stamps so the spacing stays even if callbacks arrive in bursts.
  // A stamp going backwards (B2 restart) resets it.
  const rclcpp::Time stamp(msg->header.stamp, RCL_ROS_TIME);
  if (odom_tf_period_ > 0.0 && last_odom_tf_stamp_.nanoseconds() != 0) {
    const double dt = (stamp - last_odom_tf_stamp_).seconds();
    if (dt >= 0.0 && dt < odom_tf_period_) {
      return;
    }
  }
  last_odom_tf_stamp_ = stamp;

  // odom -> base_footprint carries only the planar (x, y, yaw) pose; height
  // and tilt are applied separately in base_footprint -> base_link (see
  // sportStateCallback), keeping base_footprint flat for Nav2/RTAB-Map.
  tf2::Quaternion odom_q(
    msg->pose.pose.orientation.x, msg->pose.pose.orientation.y,
    msg->pose.pose.orientation.z, msg->pose.pose.orientation.w);
  double roll, pitch, yaw;
  tf2::Matrix3x3(odom_q).getRPY(roll, pitch, yaw);

  tf2::Quaternion yaw_q;
  yaw_q.setRPY(0.0, 0.0, yaw);

  geometry_msgs::msg::TransformStamped t;
  t.header.stamp = msg->header.stamp;
  t.header.frame_id = "odom";
  t.child_frame_id = "base_footprint";
  t.transform.translation.x = msg->pose.pose.position.x;
  t.transform.translation.y = msg->pose.pose.position.y;
  t.transform.translation.z = 0.0;
  t.transform.rotation.x = yaw_q.x();
  t.transform.rotation.y = yaw_q.y();
  t.transform.rotation.z = yaw_q.z();
  t.transform.rotation.w = yaw_q.w();
  tf_broadcaster_->sendTransform(t);
}

void QuadrupedController::clockTimerCallback()
{
  // Explicit system clock: the node clock would follow /clock itself under use_sim_time.
  rosgraph_msgs::msg::Clock msg;
  msg.clock = system_clock_.now();
  clock_pub_->publish(msg);
}

void QuadrupedController::mainStatusTimerCallback()
{
  bool pending;
  std::chrono::steady_clock::time_point started;
  {
    std::lock_guard<std::mutex> lock(stand_lock_mutex_);
    pending = stand_lock_transition_ == StandLockTransition::kWaitingForRecovery;
    started = recovery_started_at_;
  }
  if (pending) {
    bool fresh;
    uint8_t observed_mode;
    {
      std::lock_guard<std::mutex> lock(sport_feedback_mutex_);
      observed_mode = latest_sport_mode_;
      fresh = have_sport_feedback_ &&
        (std::chrono::steady_clock::now() - last_sport_feedback_time_ < 1s);
    }
    const bool elapsed = std::chrono::steady_clock::now() - started >= 5s;
    if (!fresh || elapsed) {
      {
        std::lock_guard<std::mutex> lock(vel_mutex_);
        staleAllInputsLocked();
        input_was_fresh_ = false;
      }
      {
        std::lock_guard<std::mutex> lock(stand_lock_mutex_);
        stand_lock_transition_ = StandLockTransition::kNone;
      }
      if (fresh && observed_mode == 6) {
        unitree_api::msg::Request req;
        sport_req_.StandUp(req);
        RCLCPP_INFO(get_logger(), "Recovery delay elapsed; StandUp requested");
      } else if (!fresh) {
        RCLCPP_ERROR(get_logger(), "Recovery wait cancelled: sport feedback is stale");
      } else {
        RCLCPP_ERROR(get_logger(), "Recovery wait cancelled: expected mode 6, received %u",
          static_cast<unsigned int>(observed_mode));
      }
      pending = false;
    }
  }
  tmms_msgs::msg::QuadrupedMainStatus status;
  status.pose = pose_;
  status.battery_percentage = battery_soc_;
  status.robot_mode = pending ? tmms_msgs::msg::QuadrupedMainStatus::RECOVERY_STAND :
    modeToString(mode_);
  {
    std::lock_guard<std::mutex> lock(vel_mutex_);
    status.is_paused = paused_;
    // PAUSED overlays whatever the state machine last reported; unpausing falls back to
    // that cached value, which stays UNLOCALIZED until the YASMIN node starts publishing.
    status.navigation_state =
      paused_ ? tmms_msgs::msg::QuadrupedMainStatus::PAUSED : yasmin_state_;
    status.localization_status = localization_status_;
    status.current_map = current_map_;
    status.current_navplan_id = current_navplan_id_;
    status.current_navplan_status = current_navplan_status_;
  }
  main_status_pub_->publish(status);
}

std::string QuadrupedController::modeToString(uint8_t mode) const
{
  using Status = tmms_msgs::msg::QuadrupedMainStatus;
  switch (mode) {
    case 0: return Status::ROBOT_IDLE;
    case 1: return Status::BALANCE_STAND;
    case 2: return Status::POSE;
    case 20: return Status::POSE;
    case 3: return Status::LOCOMOTION;
    case 5: return Status::LIE_DOWN;
    case 6: return Status::JOINT_LOCK;
    case 7: return Status::DAMPING;
    case 8: return Status::RECOVERY_STAND;
    case 9: return Status::BALANCE_STAND;
    case 10: return Status::SIT;
    case 11: return Status::FRONT_FLIP;
    case 12: return Status::FRONT_JUMP;
    case 13: return Status::FRONT_POUNCE;
    default: return "";
  }
}

void QuadrupedController::moveTimerCallback()
{
  if (recoveryPending()) return;
  float lx, ly, az;
  ControlMode mode;
  bool publish_move;

  {
    std::lock_guard<std::mutex> lock(vel_mutex_);
    auto now = this->now();
    bool ui_fresh = (now - last_ui_time_).seconds() < 1.0;
    // Hard mode switch, not a priority mux: paused hands the robot to the operator and
    // ignores nav2, unpaused hands it to nav2 and ignores the operator. The paused_
    // guards duplicate the callback gating on purpose -- this is the one place the whole
    // arbitration is visible.
    //
    // 0.3s for nav: nav2 emits at velocity_smoother's smoothing_frequency (20Hz, 50ms)
    // while a goal is active, so this bridges normal gaps with margin. Staleness is a
    // reliable idle signal because the smoother latches `stopped_` and stops publishing
    // once it has decelerated -- it never spams zeros.
    //
    // 0.3s for teleop too: assisted_teleop publishes every behavior cycle (10Hz), and its
    // repeated zeros are dropped in cmdVelTeleopCallback so it goes stale the same way.
    // The UI only ever drives one of ui / teleop at a time, by its Disable Safety toggle.
    ui_fresh = ui_fresh && paused_;
    bool teleop_fresh = paused_ && (now - last_teleop_time_).seconds() < 0.3;
    bool nav_fresh = !paused_ && (now - last_nav_time_).seconds() < 0.3;
    bool input_fresh = ui_fresh || teleop_fresh || nav_fresh;
    static const geometry_msgs::msg::Twist kZeroTwist{};
    const auto & chosen = ui_fresh ? ui_twist_
                        : (teleop_fresh ? teleop_twist_
                        : (nav_fresh ? nav_twist_ : kZeroTwist));
    lx = static_cast<float>(chosen.linear.x);
    ly = static_cast<float>(chosen.linear.y);
    az = static_cast<float>(chosen.angular.z);
    mode = control_mode_;
    // Publish while input is fresh, plus exactly one more tick on the falling
    // edge (to send a final Move(0,0,0)) — then stay silent instead of
    // spamming Move(0,0,0) at 500Hz indefinitely once input goes stale.
    publish_move = input_fresh || input_was_fresh_;
    input_was_fresh_ = input_fresh;
  }

  if (mode == ControlMode::kMove && publish_move) {
    std::lock_guard<std::mutex> lock(vel_mutex_);
    if (control_mode_ != ControlMode::kMove) return;
    unitree_api::msg::Request req;
    sport_req_.Move(req, lx, ly, az);

    geometry_msgs::msg::Twist consolidated;
    consolidated.linear.x  = lx;
    consolidated.linear.y  = ly;
    consolidated.angular.z = az;
    consolidated_pub_->publish(consolidated);
  }
}

void QuadrupedController::poseTimerCallback()
{
  const auto now = std::chrono::steady_clock::now();
  uint8_t observed_mode;
  bool fresh, stationary;
  std::chrono::steady_clock::time_point feedback_time;
  {
    std::lock_guard<std::mutex> lock(sport_feedback_mutex_);
    observed_mode = latest_sport_mode_;
    feedback_time = last_sport_feedback_time_;
    fresh = have_sport_feedback_ && now - feedback_time < 1s;
    stationary = sport_stationary_;
  }

  // Serialize state changes and publication, including cancellation and movement.
  std::lock_guard<std::mutex> lock(vel_mutex_);
  if (control_mode_ == ControlMode::kMove || control_mode_ == ControlMode::kBlocked) return;
  if (!fresh || ((control_mode_ == ControlMode::kStopping ||
    control_mode_ == ControlMode::kWaitingForPose ||
    control_mode_ == ControlMode::kSettling ||
    control_mode_ == ControlMode::kWaitingForStandLock ||
    control_mode_ == ControlMode::kWaitingForWalk) &&
    now - pose_transition_started_ > 10s))
  {
    control_mode_ = ControlMode::kBlocked;
    staleAllInputsLocked();
    RCLCPP_ERROR(get_logger(), "Pose transition failed or sport feedback stale; motion disabled");
    return;
  }
  if (control_mode_ == ControlMode::kStopping) {
    if (feedback_time <= pose_transition_started_ || !stationary) return;
    if (observed_mode == 20) {
      control_mode_ = ControlMode::kPose;
      if (pose_lower_body_) publishBodyHeight(-0.15f);
    } else if (observed_mode == 9) {
      publishB2Euler(0.0f, 0.0f, 0.0f);
      control_mode_ = ControlMode::kWaitingForPose;
      pose_transition_started_ = now;
    } else {
      control_mode_ = ControlMode::kBlocked;
      RCLCPP_ERROR(get_logger(), "Pose refused: unexpected sport mode %u", observed_mode);
    }
    return;
  }
  if (control_mode_ == ControlMode::kWaitingForPose) {
    if (feedback_time > pose_transition_started_ && observed_mode == 20) {
      control_mode_ = ControlMode::kPose;
      if (pose_lower_body_) publishBodyHeight(-0.15f);
      RCLCPP_INFO(get_logger(), "Pose mode 20 confirmed");
    }
    return;
  }
  if (control_mode_ == ControlMode::kWaitingForStandLock) {
    if (feedback_time > pose_transition_started_ && observed_mode == 6) {
      unitree_api::msg::Request req;
      sport_req_.BalanceStand(req);
      control_mode_ = ControlMode::kWaitingForWalk;
      pose_transition_started_ = now;
      RCLCPP_INFO(get_logger(), "Stand lock mode 6 confirmed; BalanceStand requested");
    }
    return;
  }
  if (control_mode_ == ControlMode::kWaitingForWalk) {
    if (feedback_time > pose_transition_started_ && observed_mode == 9) {
      staleAllInputsLocked();
      input_was_fresh_ = false;
      control_mode_ = ControlMode::kMove;
      RCLCPP_INFO(get_logger(), "Walking mode 9 confirmed; motion enabled");
    }
    return;
  }
  if (observed_mode != 20) {
    control_mode_ = ControlMode::kBlocked;
    staleAllInputsLocked();
    RCLCPP_ERROR(get_logger(), "Pose aborted: sport mode changed to %u", observed_mode);
    return;
  }
  if (control_mode_ == ControlMode::kSettling) {
    if (now - pose_transition_started_ < 200ms) return;
    unitree_api::msg::Request req;
    sport_req_.StandUp(req);
    control_mode_ = ControlMode::kWaitingForStandLock;
    pose_transition_started_ = now;
    RCLCPP_INFO(get_logger(), "Neutral pose requested; waiting for stand lock mode 6");
    return;
  }
  const bool returning = control_mode_ == ControlMode::kReturning;
  if (!returning && pose_target_sent_) return;
  float remaining = 1.0f;
  if (returning) {
    constexpr float kReturnDurationSeconds = 1.5f;
    const float elapsed = std::chrono::duration<float>(now - pose_transition_started_).count();
    const float progress = std::clamp(elapsed / kReturnDurationSeconds, 0.0f, 1.0f);
    // Smoothstep starts and finishes with zero target velocity.
    remaining = 1.0f - progress * progress * (3.0f - 2.0f * progress);
    if (pose_lower_body_) publishBodyHeight(return_start_height_ * remaining);
  }
  commanded_roll_ = returning ? return_start_roll_ * remaining : pose_roll_;
  commanded_pitch_ = returning ? return_start_pitch_ * remaining : pose_pitch_;
  commanded_yaw_ = returning ? return_start_yaw_ * remaining : pose_yaw_;
  publishB2Euler(commanded_roll_, commanded_pitch_, commanded_yaw_);
  if (!returning) pose_target_sent_ = true;
  if (returning && remaining == 0.0f)
  {
    pose_lower_body_ = false;
    // Allow the neutral commands time to reach the robot before requesting StandUp.
    control_mode_ = ControlMode::kSettling;
    pose_transition_started_ = now;
  }
}

void QuadrupedController::publishB2Euler(float roll, float pitch, float yaw)
{
  constexpr int32_t kFreeEulerApiId = 1051;
  unitree_api::msg::Request req;
  req.header.identity.api_id = kFreeEulerApiId;
  req.parameter = nlohmann::json{{"x", roll}, {"y", pitch}, {"z", yaw}}.dump();
  sport_request_raw_pub_->publish(req);
}

void QuadrupedController::publishBodyHeight(float height)
{
  last_body_height_.store(height);
  unitree_api::msg::Request req;
  req.header.identity.api_id = 1013;
  req.parameter = nlohmann::json{{"data", height}}.dump();
  sport_request_raw_pub_->publish(req);
}

void QuadrupedController::beginPoseReturnLocked()
{
  return_start_roll_ = commanded_roll_;
  return_start_pitch_ = commanded_pitch_;
  return_start_yaw_ = commanded_yaw_;
  return_start_height_ = last_body_height_.load();
  pose_transition_started_ = std::chrono::steady_clock::now();
  control_mode_ = ControlMode::kReturning;
}

bool QuadrupedController::startPose(
  float roll, float pitch, float yaw, std::string & message, bool lower_body)
{
  if (!std::isfinite(roll) || !std::isfinite(pitch) || !std::isfinite(yaw))
  {
    message = "Pose refused: angles must be finite";
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(sport_feedback_mutex_);
    if (!have_sport_feedback_ || std::chrono::steady_clock::now() - last_sport_feedback_time_ >= 1s ||
      latest_sport_mode_ != 9)
    {
      message = "Pose refused: fresh sport mode 9 required";
      return false;
    }
  }
  std::lock_guard<std::mutex> lock(vel_mutex_);
  if (control_mode_ != ControlMode::kMove) {
    message = "Pose refused: another pose transition is active or motion is blocked";
    return false;
  }
  staleAllInputsLocked();
  input_was_fresh_ = false;
  pose_roll_ = roll;
  pose_pitch_ = pitch;
  pose_yaw_ = yaw;
  pose_target_sent_ = false;
  pose_lower_body_ = lower_body;
  commanded_roll_ = commanded_pitch_ = commanded_yaw_ = 0.0f;
  control_mode_ = ControlMode::kStopping;
  pose_transition_started_ = std::chrono::steady_clock::now();
  unitree_api::msg::Request req;
  sport_req_.StopMove(req);
  message = "Pose requested; waiting for stationary feedback and mode 20";
  return true;
}

void QuadrupedController::deactivatePose()
{
  std::lock_guard<std::mutex> lock(vel_mutex_);
  // Cancel pending publications. Other commands explicitly select the next robot state.
  if (control_mode_ != ControlMode::kMove) control_mode_ = ControlMode::kBlocked;
  staleAllInputsLocked();
  input_was_fresh_ = false;
}

bool QuadrupedController::executeCmd(const std::string & cmd, std::string & message)
{
  if (recoveryPending()) {
    message = "Command refused: recovery wait is in progress";
    return false;
  }
  // take a snapshot of the latest sport mode and whether the feedback is fresh, so that we can make decisions based on that without holding the lock for too long.
  uint8_t observed_mode;
  bool feedback_is_fresh;

  {
    std::lock_guard<std::mutex> lock(sport_feedback_mutex_);

    observed_mode = latest_sport_mode_;

    feedback_is_fresh =
      have_sport_feedback_ &&
      (std::chrono::steady_clock::now() - last_sport_feedback_time_
        < std::chrono::seconds(1));
  }


  unitree_api::msg::Request req;
  if (cmd == "stand_down") {
    sport_req_.StandDown(req);
    publishBodyHeight(0.0f);
    deactivatePose();
    message = "Standing down";
    RCLCPP_INFO(get_logger(), "Stand down");
  } else if (cmd == "stand_up") {
    if (feedback_is_fresh && observed_mode == 7) {
      publishBodyHeight(0.0f);
      deactivatePose();
      {
        std::lock_guard<std::mutex> lock(vel_mutex_);
        staleAllInputsLocked();
        input_was_fresh_ = false;
      }
      sport_req_.RecoveryStand(req);
      {
        std::lock_guard<std::mutex> lock(stand_lock_mutex_);
        stand_lock_transition_ = StandLockTransition::kWaitingForRecovery;
        recovery_started_at_ = std::chrono::steady_clock::now();
      }
      message = "Recovery requested; waiting 5 seconds before stand lock";
    } else if (feedback_is_fresh && observed_mode == 9) {
      publishBodyHeight(0.0f);
      deactivatePose();
      sport_req_.StandUp(req);
      message = "Stand lock requested";
    } else if (feedback_is_fresh && observed_mode == 6) {
      message = "Robot already reports stand lock";
    } else {
      message = "Stand lock refused: robot state is unknown or transitioning";
      return false;
    }

  } else if (cmd == "balance_stand") {
    {
      std::lock_guard<std::mutex> lock(vel_mutex_);
      if (control_mode_ == ControlMode::kPose) {
        beginPoseReturnLocked();
        message = "Returning pose to neutral, then requesting stand lock and balance stand";
        return true;
      }
      if (control_mode_ == ControlMode::kReturning ||
        control_mode_ == ControlMode::kSettling ||
        control_mode_ == ControlMode::kWaitingForStandLock ||
        control_mode_ == ControlMode::kWaitingForWalk) {
        message = "Return to balance stand is already in progress";
        return true;
      }
      if (control_mode_ == ControlMode::kStopping || control_mode_ == ControlMode::kWaitingForPose) {
        message = "Balance stand deferred: pose entry is still in progress";
        return false;
      }
      if (control_mode_ != ControlMode::kMove) {
        if (feedback_is_fresh && observed_mode == 9) {
          if (pose_lower_body_) {
            publishBodyHeight(0.0f);
            pose_lower_body_ = false;
          }
          staleAllInputsLocked();
          control_mode_ = ControlMode::kMove;
          message = "Balance stand confirmed; motion enabled";
          return true;
        }
        if (feedback_is_fresh && observed_mode == 20) {
          if (!pose_target_sent_) {
            message = "Balance stand refused: pose target is unknown; use the physical remote";
            return false;
          }
          beginPoseReturnLocked();
          message = "Returning pose to neutral, then requesting stand lock and balance stand";
          return true;
        }
        if (feedback_is_fresh && observed_mode == 6) {
          sport_req_.BalanceStand(req);
          control_mode_ = ControlMode::kWaitingForWalk;
          pose_transition_started_ = std::chrono::steady_clock::now();
          message = "Stand lock confirmed; balance stand requested";
          return true;
        }
        message = "Balance stand refused: pose transition unresolved; check robot mode";
        return false;
      }
    }
    publishBodyHeight(0.0f);
    bool already_requested;
    {
      std::lock_guard<std::mutex> lock(vel_mutex_);
      already_requested = last_cmd_ == "balance_stand";
    }
    if (already_requested) {
      message = "Balance stand already requested";
    } else {
      unitree_api::msg::Request select_mode_req;
      select_mode_req.header.identity.api_id =
        unitree::robot::b2::MOTION_SWITCHER_API_ID_SELECT_MODE;
      select_mode_req.parameter = nlohmann::json{{"name", "normal"}}.dump();
      motion_switcher_pub_->publish(select_mode_req);
      sport_req_.BalanceStand(req);
      message = "Balance stand requested";
    }
  } else if (cmd == "damp") {
    sport_req_.Damp(req);
    publishBodyHeight(0.0f);
    deactivatePose();
    message = "Damp";
    RCLCPP_INFO(get_logger(), "Damp");
  } else if (cmd == "recovery_stand") {
    sport_req_.RecoveryStand(req);
    publishBodyHeight(0.0f);
    deactivatePose();
    message = "Recovery stand";
    RCLCPP_INFO(get_logger(), "Recovery stand");
  } else if (cmd == "bend_down") {
    return startPose(0.0f, 0.60f, 0.0f, message, true);
  } else {
    message = "Unknown command: " + cmd;
    RCLCPP_WARN(get_logger(), "Unknown quadruped command: %s", cmd.c_str());
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(vel_mutex_);
    last_cmd_ = cmd;
  }
  return true;
}

void QuadrupedController::quadrupedCmdCallback(
  const tmms_msgs::srv::StringTrigger::Request::SharedPtr req,
  tmms_msgs::srv::StringTrigger::Response::SharedPtr res)
{
  // The gate lives here and not in executeCmd, because the unpause path below calls
  // executeCmd("balance_stand") internally and has to bypass it.
  if (rejectUnlessPaused(res->message)) {
    res->success = false;
    return;
  }
  res->success = executeCmd(req->data, res->message);
}

void QuadrupedController::quadrupedPauseCallback(
  const std_srvs::srv::SetBool::Request::SharedPtr req,
  std_srvs::srv::SetBool::Response::SharedPtr res)
{
  if (req->data) {
    {
      std::lock_guard<std::mutex> lock(vel_mutex_);
      paused_ = true;
      staleAllInputsLocked();
    }

    // Explicit stop on entering pause rather than waiting for the staleness path, so the
    // robot is guaranteed stationary the moment the operator takes over.
    {
      std::lock_guard<std::mutex> lock(vel_mutex_);
      if (control_mode_ == ControlMode::kMove) {
        unitree_api::msg::Request req_zero;
        sport_req_.Move(req_zero, 0.0f, 0.0f, 0.0f);
      }
    }
    consolidated_pub_->publish(geometry_msgs::msg::Twist{});
    assistedTeleopTimerCallback();

    res->success = true;
    res->message = "Paused: teleop enabled, nav2 cmd_vel ignored";
    RCLCPP_INFO(get_logger(), "Paused: teleop enabled, nav2 cmd_vel ignored");
    return;
  }

  // Begin the asynchronous pose exit if necessary. Navigation remains paused
  // until a later request, after feedback confirms the walking state.
  std::string cmd_message;
  if (!executeCmd("balance_stand", cmd_message)) {
    res->success = false;
    res->message = "Unpause aborted, could not enter balance_stand: " + cmd_message;
    RCLCPP_ERROR(get_logger(), "%s", res->message.c_str());
    return;
  }

  {
    std::lock_guard<std::mutex> lock(vel_mutex_);
    if (control_mode_ != ControlMode::kMove) {
      res->success = false;
      res->message = "Unpause deferred: waiting for balance stand; retry once mode 9 is confirmed";
      return;
    }
    paused_ = false;
    staleAllInputsLocked();
  }
  assistedTeleopTimerCallback();

  res->success = true;
  res->message = "Unpaused: nav2 owns motion, teleop ignored";
  RCLCPP_INFO(get_logger(), "Unpaused: nav2 owns motion, teleop ignored");
}

void QuadrupedController::quadrupedPoseCallback(
  const tmms_msgs::srv::PoseTrigger::Request::SharedPtr req,
  tmms_msgs::srv::PoseTrigger::Response::SharedPtr res)
{
  if (recoveryPending()) {
    res->success = false;
    res->message = "Command refused: recovery wait is in progress";
    return;
  }
  if (rejectUnlessPaused(res->message)) {
    res->success = false;
    return;
  }
  if (req->activate) {
    res->success = startPose(
      static_cast<float>(req->roll), static_cast<float>(req->pitch),
      static_cast<float>(req->yaw), res->message);
  } else {
    res->success = executeCmd("balance_stand", res->message);
  }
}

void QuadrupedController::quadrupedHeightCallback(
  const tmms_msgs::srv::FloatTrigger::Request::SharedPtr req,
  tmms_msgs::srv::FloatTrigger::Response::SharedPtr res)
{
  if (recoveryPending()) {
    res->success = false;
    res->message = "Command refused: recovery wait is in progress";
    return;
  }
  if (rejectUnlessPaused(res->message)) {
    res->success = false;
    return;
  }
  {
    std::lock_guard<std::mutex> lock(vel_mutex_);
    if (control_mode_ == ControlMode::kReturning || control_mode_ == ControlMode::kSettling) {
      res->success = false;
      res->message = "Body height change refused: pose return is in progress";
      return;
    }
    publishBodyHeight(static_cast<float>(req->data));
  }
  res->success = true;
  res->message = "Body height set to " + std::to_string(req->data) + " m";
  RCLCPP_INFO(get_logger(), "Body height set to %.3f m", req->data);
}
