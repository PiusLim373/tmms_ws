#ifndef QUADRUPED_CONTROLLER__QUADRUPED_CONTROLLER_HPP_
#define QUADRUPED_CONTROLLER__QUADRUPED_CONTROLLER_HPP_

#include <memory>
#include <mutex>
#include <string>
#include <chrono>
#include <atomic>

#include "rclcpp/rclcpp.hpp"
#include "rclcpp_action/rclcpp_action.hpp"
#include "nav2_msgs/action/assisted_teleop.hpp"
#include "geometry_msgs/msg/twist.hpp"
#include "geometry_msgs/msg/transform_stamped.hpp"
#include "geometry_msgs/msg/pose_with_covariance_stamped.hpp"
#include "sensor_msgs/msg/joint_state.hpp"
#include "nav_msgs/msg/odometry.hpp"
#include "rosgraph_msgs/msg/clock.hpp"
#include "std_msgs/msg/string.hpp"
#include "std_srvs/srv/set_bool.hpp"
#include "unitree_api/msg/request.hpp"
#include "unitree_go/msg/sport_mode_state.hpp"
#include "unitree_go/msg/low_state.hpp"
#include "tmms_msgs/srv/string_trigger.hpp"
#include "tmms_msgs/srv/pose_trigger.hpp"
#include "tmms_msgs/srv/float_trigger.hpp"
#include "tmms_msgs/msg/quadruped_main_status.hpp"
#include "tmms_msgs/msg/navigation_plan.hpp"
#include "tf2_ros/transform_broadcaster.h"

#include "ros2_sport_client.h"
#include "b2/b2_motion_switch_client.hpp"

class QuadrupedController : public rclcpp::Node
{
public:
  QuadrupedController();
  ~QuadrupedController() = default;

private:
  void cmdVelUiCallback(const geometry_msgs::msg::Twist::SharedPtr msg);
  void cmdVelTeleopCallback(const geometry_msgs::msg::Twist::SharedPtr msg);
  void cmdVelNavCallback(const geometry_msgs::msg::Twist::SharedPtr msg);
  // Keeps an assisted_teleop goal running exactly while paused.
  void assistedTeleopTimerCallback();
  void yasminStateCallback(const std_msgs::msg::String::SharedPtr msg);
  void localizationStatusCallback(const std_msgs::msg::String::SharedPtr msg);
  void currentMapCallback(const std_msgs::msg::String::SharedPtr msg);
  void currNavplanCallback(const tmms_msgs::msg::NavigationPlan::SharedPtr msg);
  void amclPoseCallback(const geometry_msgs::msg::PoseWithCovarianceStamped::SharedPtr msg);
  void sportStateCallback(const unitree_go::msg::SportModeState::SharedPtr msg);
  void lowStateCallback(const unitree_go::msg::LowState::SharedPtr msg);
  void dogOdomCallback(const nav_msgs::msg::Odometry::SharedPtr msg);
  void moveTimerCallback();
  void poseTimerCallback();
  void mainStatusTimerCallback();
  void clockTimerCallback();
  void quadrupedCmdCallback(
    const tmms_msgs::srv::StringTrigger::Request::SharedPtr req,
    tmms_msgs::srv::StringTrigger::Response::SharedPtr res);
  void quadrupedPoseCallback(
    const tmms_msgs::srv::PoseTrigger::Request::SharedPtr req,
    tmms_msgs::srv::PoseTrigger::Response::SharedPtr res);
  void quadrupedHeightCallback(
    const tmms_msgs::srv::FloatTrigger::Request::SharedPtr req,
    tmms_msgs::srv::FloatTrigger::Response::SharedPtr res);
  void quadrupedPauseCallback(
    const std_srvs::srv::SetBool::Request::SharedPtr req,
    std_srvs::srv::SetBool::Response::SharedPtr res);

  bool executeCmd(const std::string & cmd, std::string & message);
  // True while the operator owns the robot. Every teleop surface is refused when
  // unpaused, so callers can bail out early with a consistent message.
  bool isPaused();
  bool rejectUnlessPaused(std::string & message);
  bool recoveryPending();
  // Zeroes the three input timestamps so no cached command survives a mode switch.
  // Caller must hold vel_mutex_.
  void staleAllInputsLocked();
  std::string modeToString(uint8_t mode) const;
  void publishB2Euler(float roll, float pitch, float yaw);
  void publishBodyHeight(float height);
  // Caller must hold vel_mutex_.
  void beginPoseReturnLocked();
  void deactivatePose();
  bool startPose(float roll, float pitch, float yaw, std::string & message, bool lower_body = false);

  SportClient sport_req_;

  enum class ControlMode {
    kMove, kStopping, kWaitingForPose, kPose, kReturning, kSettling,
    kWaitingForStandLock, kWaitingForWalk, kBlocked
  };

  // update after software upgrade on 30 Nov 2026, to avoid a race between the recovery_stand command and the balance_stand command that follows it. The recovery_stand command takes a few seconds

  enum class StandLockTransition{ kNone, kWaitingForRecovery,};

  StandLockTransition stand_lock_transition_{StandLockTransition::kNone};
  std::chrono::steady_clock::time_point recovery_started_at_;
  std::mutex stand_lock_mutex_;

  // All protected by vel_mutex_
  geometry_msgs::msg::Twist ui_twist_;
  // The UI's safety teleop, after nav2's assisted_teleop has checked it against the costmap.
  geometry_msgs::msg::Twist teleop_twist_;
  geometry_msgs::msg::Twist nav_twist_;
  rclcpp::Time last_ui_time_{0, 0, RCL_ROS_TIME};
  rclcpp::Time last_teleop_time_{0, 0, RCL_ROS_TIME};
  rclcpp::Time last_nav_time_{0, 0, RCL_ROS_TIME};
  // Starts paused: the nav stack is not wired up yet, so the robot has to be
  // teleoperable the moment it boots.
  bool paused_{true};
  // Last value seen on /yasmin_state. Nothing publishes it yet, so this stays at
  // UNLOCALIZED and that is what navigation_state falls back to on unpause.
  std::string yasmin_state_{tmms_msgs::msg::QuadrupedMainStatus::UNLOCALIZED};
  // Mirrored straight from localization_manager's /localization_status. Unlike
  // yasmin_state_ this is NOT overlaid by paused_ -- pause and localization are
  // independent, and the UI wants to show "paused AND localized".
  std::string localization_status_{tmms_msgs::msg::QuadrupedMainStatus::NOT_STARTED};
  // Empty until localization_manager reports a successfully loaded map.
  std::string current_map_;
  // Last plan seen on /curr_navplan (written by tmms_yasmin only). That topic is volatile,
  // not latched, so starting mid-plan leaves these at their defaults until the next status
  // change. 0 means no plan; ids are epoch ms and can never be 0.
  int64_t current_navplan_id_{0};
  std::string current_navplan_status_;
  ControlMode control_mode_{ControlMode::kMove};
  bool input_was_fresh_{false};
  bool prev_teleop_zero_{true};
  std::string last_cmd_;
  float pose_roll_{0.0f};
  float pose_pitch_{0.0f};
  float pose_yaw_{0.0f};
  float commanded_roll_{0.0f};
  float commanded_pitch_{0.0f};
  float commanded_yaw_{0.0f};
  bool pose_target_sent_{false};
  bool pose_lower_body_{false};
  float return_start_roll_{0.0f};
  float return_start_pitch_{0.0f};
  float return_start_yaw_{0.0f};
  float return_start_height_{0.0f};
  std::chrono::steady_clock::time_point pose_transition_started_;
  std::mutex vel_mutex_;

  // Last height target sent by this controller; the robot may not have reached it yet.
  std::atomic<float> last_body_height_{0.0f};

  uint8_t mode_{0};
  uint8_t battery_soc_{0};

  std::mutex sport_feedback_mutex_;
  uint8_t latest_sport_mode_{0};
  bool have_sport_feedback_{false};
  bool sport_stationary_{false};
  std::chrono::steady_clock::time_point last_sport_feedback_time_;

  // The robot's pose IN THE MAP FRAME, mirrored from /amcl_pose. Stays default-constructed
  // (origin, identity) until AMCL first publishes, so before localization it reads as the
  // map origin rather than as unknown.
  geometry_msgs::msg::Pose pose_;

  rclcpp::Subscription<geometry_msgs::msg::Twist>::SharedPtr quadruped_cmd_vel_ui_sub_;
  rclcpp::Subscription<geometry_msgs::msg::Twist>::SharedPtr quadruped_cmd_vel_teleop_sub_;
  rclcpp::Subscription<geometry_msgs::msg::Twist>::SharedPtr cmd_vel_nav_sub_;
  rclcpp::Subscription<std_msgs::msg::String>::SharedPtr yasmin_state_sub_;
  rclcpp::Subscription<std_msgs::msg::String>::SharedPtr localization_status_sub_;
  rclcpp::Subscription<std_msgs::msg::String>::SharedPtr current_map_sub_;
  rclcpp::Subscription<tmms_msgs::msg::NavigationPlan>::SharedPtr curr_navplan_sub_;
  rclcpp::Subscription<geometry_msgs::msg::PoseWithCovarianceStamped>::SharedPtr
    amcl_pose_sub_;
  rclcpp::Publisher<geometry_msgs::msg::Twist>::SharedPtr consolidated_pub_;
  rclcpp::Subscription<unitree_go::msg::SportModeState>::SharedPtr sport_state_sub_;
  rclcpp::Subscription<unitree_go::msg::LowState>::SharedPtr low_state_sub_;
  rclcpp::Subscription<nav_msgs::msg::Odometry>::SharedPtr dog_odom_sub_;
  rclcpp::Publisher<sensor_msgs::msg::JointState>::SharedPtr joint_state_pub_;
  rclcpp::Publisher<tmms_msgs::msg::QuadrupedMainStatus>::SharedPtr main_status_pub_;
  rclcpp::Service<tmms_msgs::srv::StringTrigger>::SharedPtr quadruped_cmd_srv_;
  rclcpp::Service<tmms_msgs::srv::PoseTrigger>::SharedPtr quadruped_pose_srv_;
  rclcpp::Service<tmms_msgs::srv::FloatTrigger>::SharedPtr quadruped_height_srv_;
  rclcpp::Service<std_srvs::srv::SetBool>::SharedPtr quadruped_pause_srv_;
  rclcpp::Publisher<unitree_api::msg::Request>::SharedPtr motion_switcher_pub_;
  rclcpp::Publisher<unitree_api::msg::Request>::SharedPtr sport_request_raw_pub_;
  rclcpp::TimerBase::SharedPtr move_timer_;
  rclcpp::TimerBase::SharedPtr pose_timer_;
  rclcpp::TimerBase::SharedPtr main_status_timer_;
  rclcpp::Publisher<rosgraph_msgs::msg::Clock>::SharedPtr clock_pub_;
  rclcpp::TimerBase::SharedPtr clock_timer_;
  rclcpp::Clock system_clock_{RCL_SYSTEM_TIME};

  // assisted_teleop goal. Only touched from default-group callbacks, which never overlap.
  using AssistedTeleop = nav2_msgs::action::AssistedTeleop;
  enum class TeleopGoal { kNone, kPending, kActive, kCanceling };
  rclcpp_action::Client<AssistedTeleop>::SharedPtr assisted_teleop_client_;
  rclcpp_action::ClientGoalHandle<AssistedTeleop>::SharedPtr assisted_teleop_goal_;
  TeleopGoal assisted_teleop_state_{TeleopGoal::kNone};
  // Bumped per goal, so replies to an abandoned goal are recognised and dropped.
  uint64_t assisted_teleop_seq_{0};
  // Last sign of life from the server: send, response or feedback.
  rclcpp::Time assisted_teleop_seen_{0, 0, RCL_ROS_TIME};
  rclcpp::TimerBase::SharedPtr assisted_teleop_timer_;

  std::unique_ptr<tf2_ros::TransformBroadcaster> tf_broadcaster_;
  // odom -> base_footprint throttle, on /dog_odom's own stamps. 0 = send every message.
  double odom_tf_period_{0.0};
  rclcpp::Time last_odom_tf_stamp_{0, 0, RCL_ROS_TIME};
};

#endif  // QUADRUPED_CONTROLLER__QUADRUPED_CONTROLLER_HPP_
