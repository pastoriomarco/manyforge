#include <Python.h>
#include <pybind11/operators.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "binding_registrations.hpp"

// ROS-free DTOs and pure compiler operations are bound here. Runtime owner
// ports and the kernel remain C++-only.
#include <manyforge_core/collision/collision_world_snapshot_builder.hpp>
#include <manyforge_core/types/collision.hpp>
#include <manyforge_core/types/collision_event.hpp>
#include <manyforge_core/types/collision_world_snapshot.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/execute_request.hpp>
#include <manyforge_core/types/execution_result.hpp>
#include <manyforge_core/types/execution_status.hpp>
#include <manyforge_core/types/geometry.hpp>
#include <manyforge_core/types/gripper.hpp>
#include <manyforge_core/types/motion_spec.hpp>
#include <manyforge_core/types/plan_request.hpp>
#include <manyforge_core/types/robot_state.hpp>
#include <manyforge_core/types/scene_edit.hpp>
#include <manyforge_core/types/trajectory_dto.hpp>
#include <manyforge_core/types/validation.hpp>

namespace py = pybind11;

// ============================================================================
// Module definition
// ============================================================================

PYBIND11_MODULE(manyforge_core_py, m) {
  m.doc() = "ROS-free ManyForge DTO and pure deployment-compiler bindings";

  // A typed refusal reaches Python as ValueError carrying its JSON (the
  // problem's or the error's), as the former text refusals did (their
  // classes derived from ValueError). It catches only TypedError, so the
  // classes registered below keep their own translation.
  // Module-local: it translates only this module's exceptions. A ProblemError
  // is a std::invalid_argument, which pybind11 already raises as ValueError.
  py::register_local_exception_translator([](std::exception_ptr pointer) {
    if (!pointer) return;
    try {
      std::rethrow_exception(pointer);
    } catch (const manyforge::core::TypedError& error) {
      PyErr_SetString(PyExc_ValueError, error.what());
    }
  });

  manyforge::core::python::register_strong_identity_bindings(m);
  manyforge::core::python::register_catalog_record_bindings(m);
  manyforge::core::python::register_cell_graph_bindings(m);
  manyforge::core::python::register_component_type_bindings(m);
  manyforge::core::python::register_coordinate_state_bindings(m);
  manyforge::core::python::register_interrupt_bindings(m);
  manyforge::core::python::register_command_schema_bindings(m);
  manyforge::core::python::register_deployment_candidate_bindings(m);
  manyforge::core::python::register_prepared_activation_candidate_bindings(m);
  manyforge::core::python::register_model_compiler_bindings(m);

  // ========================================================================
  // Enums
  // ========================================================================

  py::enum_<manyforge::core::ExecutionState>(m, "ExecutionState")
      .value("kIdle", manyforge::core::ExecutionState::kIdle)
      .value("kPlanning", manyforge::core::ExecutionState::kPlanning)
      .value("kValidating", manyforge::core::ExecutionState::kValidating)
      .value("kExecuting", manyforge::core::ExecutionState::kExecuting)
      .value("kInterrupted", manyforge::core::ExecutionState::kInterrupted)
      .value("kStopping", manyforge::core::ExecutionState::kStopping)
      .value("kStopped", manyforge::core::ExecutionState::kStopped)
      .value("kCompleted", manyforge::core::ExecutionState::kCompleted)
      .value("kFailed", manyforge::core::ExecutionState::kFailed)
      .value("kInterventionRequired", manyforge::core::ExecutionState::kInterventionRequired)
      .export_values();

  py::enum_<manyforge::core::CacheMode>(m, "CacheMode")
      .value("kDefault", manyforge::core::CacheMode::kDefault)
      .value("kDisable", manyforge::core::CacheMode::kDisable)
      .export_values();

  py::enum_<manyforge::core::MotionTargetModeDTO>(m, "MotionTargetMode")
      .value("kAbsolute", manyforge::core::MotionTargetModeDTO::kAbsolute)
      .value("kRelative", manyforge::core::MotionTargetModeDTO::kRelative);

  py::enum_<manyforge::core::PlannerSearchDTO>(m, "PlannerSearch")
      .value("kRrt", manyforge::core::PlannerSearchDTO::kRrt)
      .value("kRrtConnect", manyforge::core::PlannerSearchDTO::kRrtConnect);
  py::enum_<manyforge::core::PlannerOptimizeDTO>(m, "PlannerOptimize")
      .value("kFirst", manyforge::core::PlannerOptimizeDTO::kFirst)
      .value("kRrtStar", manyforge::core::PlannerOptimizeDTO::kRrtStar)
      .value("kBestOfN", manyforge::core::PlannerOptimizeDTO::kBestOfN);

  py::enum_<manyforge::core::ErrorCode>(m, "ErrorCode")
      .value("kSuccess", manyforge::core::ErrorCode::kSuccess)
      .value("kInvalidRequest", manyforge::core::ErrorCode::kInvalidRequest)
      .value("kMissingReference", manyforge::core::ErrorCode::kMissingReference)
      .value("kAmbiguousReference", manyforge::core::ErrorCode::kAmbiguousReference)
      .value("kUnsupportedCapability", manyforge::core::ErrorCode::kUnsupportedCapability)
      .value("kPlanningFailed", manyforge::core::ErrorCode::kPlanningFailed)
      .value("kPlanningTimeout", manyforge::core::ErrorCode::kPlanningTimeout)
      .value("kIkFailed", manyforge::core::ErrorCode::kIkFailed)
      .value("kCartesianIncomplete", manyforge::core::ErrorCode::kCartesianIncomplete)
      .value("kStartStateMismatch", manyforge::core::ErrorCode::kStartStateMismatch)
      .value("kValidationCollision", manyforge::core::ErrorCode::kValidationCollision)
      .value("kInvalidCollisionRule", manyforge::core::ErrorCode::kInvalidCollisionRule)
      .value("kContactRuleViolation", manyforge::core::ErrorCode::kContactRuleViolation)
      .value("kValidationLimitsViolation", manyforge::core::ErrorCode::kValidationLimitsViolation)
      .value("kObjectAlreadyExists", manyforge::core::ErrorCode::kObjectAlreadyExists)
      .value("kObjectNotFound", manyforge::core::ErrorCode::kObjectNotFound)
      .value("kExecutionRejected", manyforge::core::ErrorCode::kExecutionRejected)
      .value("kExecutionAborted", manyforge::core::ErrorCode::kExecutionAborted)
      .value("kExecutionTimeout", manyforge::core::ErrorCode::kExecutionTimeout)
      .value("kStopFailed", manyforge::core::ErrorCode::kStopFailed)
      .value("kResetFailed", manyforge::core::ErrorCode::kResetFailed)
      .value("kInternalError", manyforge::core::ErrorCode::kInternalError)
      .value("kInvariantViolation", manyforge::core::ErrorCode::kInvariantViolation)
      .value("kInvalidStateTransition", manyforge::core::ErrorCode::kInvalidStateTransition)
      .value("kCacheMiss", manyforge::core::ErrorCode::kCacheMiss)
      .value("kCollisionDetected", manyforge::core::ErrorCode::kCollisionDetected)
      .export_values();

  // ========================================================================
  // Gripper confirmation DTOs (no runtime owner port is exposed to Python)
  // ========================================================================

  py::enum_<manyforge::core::GraspConfirmationSourceKind>(m, "GraspConfirmationSourceKind")
      .value("kDiscreteInput", manyforge::core::GraspConfirmationSourceKind::kDiscreteInput)
      .value("kPerception", manyforge::core::GraspConfirmationSourceKind::kPerception)
      .value("kForceCurrent", manyforge::core::GraspConfirmationSourceKind::kForceCurrent);

  py::class_<manyforge::core::GripperGraspObservationDTO>(m, "GripperGraspObservationDTO")
      .def(py::init<>())
      .def_readwrite("gripper_id", &manyforge::core::GripperGraspObservationDTO::gripper_id)
      .def_readwrite("command_id", &manyforge::core::GripperGraspObservationDTO::command_id)
      .def_readwrite("generation", &manyforge::core::GripperGraspObservationDTO::generation)
      .def_readwrite("expected_status_revision",
                     &manyforge::core::GripperGraspObservationDTO::expected_status_revision)
      .def_readwrite("observation_id", &manyforge::core::GripperGraspObservationDTO::observation_id)
      .def_readwrite("confirmed", &manyforge::core::GripperGraspObservationDTO::confirmed)
      .def_readwrite("observed_at_ns", &manyforge::core::GripperGraspObservationDTO::observed_at_ns)
      .def_readwrite("attribution", &manyforge::core::GripperGraspObservationDTO::attribution);

  py::class_<manyforge::core::GripperGraspEvidenceDTO>(m, "GripperGraspEvidenceDTO")
      .def(py::init<manyforge::core::GraspConfirmationSourceKind, manyforge::core::ControlBindingId,
                    manyforge::core::ControlBindingRevision, manyforge::core::RuntimeEpoch,
                    manyforge::core::GripperGraspObservationDTO, manyforge::core::TimePoint>(),
           py::arg("source_kind"), py::arg("source_id"), py::arg("source_revision"),
           py::arg("source_epoch"), py::arg("observation"), py::arg("expires_at_ns"))
      .def_readonly("source_kind", &manyforge::core::GripperGraspEvidenceDTO::source_kind)
      .def_readonly("source_id", &manyforge::core::GripperGraspEvidenceDTO::source_id)
      .def_readonly("source_revision", &manyforge::core::GripperGraspEvidenceDTO::source_revision)
      .def_readonly("source_epoch", &manyforge::core::GripperGraspEvidenceDTO::source_epoch)
      .def_readonly("observation", &manyforge::core::GripperGraspEvidenceDTO::observation)
      .def_readonly("expires_at_ns", &manyforge::core::GripperGraspEvidenceDTO::expires_at_ns);
  m.def("gripper_grasp_evidence_is_fresh", &manyforge::core::gripper_grasp_evidence_is_fresh);

  // ========================================================================
  // Geometry DTOs
  // ========================================================================

  py::class_<manyforge::core::Vector3DTO>(m, "Vector3DTO")
      .def(py::init<>())
      .def(py::init<double, double, double>(), py::arg("x_m"), py::arg("y_m"), py::arg("z_m"))
      .def_readwrite("x_m", &manyforge::core::Vector3DTO::x_m)
      .def_readwrite("y_m", &manyforge::core::Vector3DTO::y_m)
      .def_readwrite("z_m", &manyforge::core::Vector3DTO::z_m)
      .def("__repr__", [](const manyforge::core::Vector3DTO& v) {
        return py::str("Vector3DTO(x_m={}, y_m={}, z_m={})").format(v.x_m, v.y_m, v.z_m);
      });

  py::class_<manyforge::core::QuaternionDTO>(m, "QuaternionDTO")
      .def(py::init<>())
      .def(py::init<double, double, double, double>(), py::arg("x"), py::arg("y"), py::arg("z"),
           py::arg("w"))
      .def_readwrite("x", &manyforge::core::QuaternionDTO::x)
      .def_readwrite("y", &manyforge::core::QuaternionDTO::y)
      .def_readwrite("z", &manyforge::core::QuaternionDTO::z)
      .def_readwrite("w", &manyforge::core::QuaternionDTO::w)
      .def("__repr__", [](const manyforge::core::QuaternionDTO& q) {
        return py::str("QuaternionDTO(x={}, y={}, z={}, w={})").format(q.x, q.y, q.z, q.w);
      });

  py::class_<manyforge::core::Pose3DTO>(m, "Pose3DTO")
      .def(py::init<>())
      .def(py::init<manyforge::core::Vector3DTO, manyforge::core::QuaternionDTO>(),
           py::arg("position_m"), py::arg("orientation"))
      .def_readwrite("position_m", &manyforge::core::Pose3DTO::position_m)
      .def_readwrite("orientation", &manyforge::core::Pose3DTO::orientation)
      .def("__repr__", [](const manyforge::core::Pose3DTO& p) {
        return py::str("Pose3DTO(position_m={}, orientation={})")
            .format(py::cast(p.position_m), py::cast(p.orientation));
      });

  // ========================================================================
  // Basic DTOs
  // ========================================================================

  py::class_<manyforge::core::TolerancesDTO>(m, "TolerancesDTO")
      .def(py::init<>())
      .def(py::init<double, double, double>(), py::arg("joint_position_tol_rad"),
           py::arg("translation_tol_m"), py::arg("rotation_tol_rad"))
      .def_readwrite("joint_position_tol_rad",
                     &manyforge::core::TolerancesDTO::joint_position_tol_rad)
      .def_readwrite("translation_tol_m", &manyforge::core::TolerancesDTO::translation_tol_m)
      .def_readwrite("rotation_tol_rad", &manyforge::core::TolerancesDTO::rotation_tol_rad)
      .def("__repr__", [](const manyforge::core::TolerancesDTO& t) {
        return py::str(
                   "TolerancesDTO(joint_position_tol_rad={}, translation_tol_m={}, "
                   "rotation_tol_rad={})")
            .format(t.joint_position_tol_rad, t.translation_tol_m, t.rotation_tol_rad);
      });

  py::class_<manyforge::core::SpeedProfileDTO>(m, "SpeedProfileDTO")
      .def(py::init<>())
      .def(py::init<double, double, std::optional<double>>(), py::arg("velocity_scale"),
           py::arg("acceleration_scale"), py::arg("max_tcp_linear_speed_mps") = std::nullopt)
      .def_readwrite("velocity_scale", &manyforge::core::SpeedProfileDTO::velocity_scale)
      .def_readwrite("acceleration_scale", &manyforge::core::SpeedProfileDTO::acceleration_scale)
      .def_readwrite("max_tcp_linear_speed_mps",
                     &manyforge::core::SpeedProfileDTO::max_tcp_linear_speed_mps)
      .def("__repr__", [](const manyforge::core::SpeedProfileDTO& s) {
        return py::str(
                   "SpeedProfileDTO(velocity_scale={}, acceleration_scale={}, "
                   "max_tcp_linear_speed_mps={})")
            .format(s.velocity_scale, s.acceleration_scale,
                    s.max_tcp_linear_speed_mps.has_value() ? py::cast(*s.max_tcp_linear_speed_mps)
                                                           : py::none());
      });

  py::class_<manyforge::core::JointDynamicsLimitDTO>(m, "JointDynamicsLimitDTO")
      .def(py::init<>())
      .def(py::init<std::optional<double>, std::optional<double>, std::optional<double>>(),
           py::arg("max_velocity_rad_s") = std::nullopt,
           py::arg("max_acceleration_rad_s2") = std::nullopt,
           py::arg("max_jerk_rad_s3") = std::nullopt)
      .def_readwrite("max_velocity_rad_s",
                     &manyforge::core::JointDynamicsLimitDTO::max_velocity_rad_s)
      .def_readwrite("max_acceleration_rad_s2",
                     &manyforge::core::JointDynamicsLimitDTO::max_acceleration_rad_s2)
      .def_readwrite("max_jerk_rad_s3", &manyforge::core::JointDynamicsLimitDTO::max_jerk_rad_s3)
      .def("__repr__", [](const manyforge::core::JointDynamicsLimitDTO& l) {
        return py::str(
                   "JointDynamicsLimitDTO(max_velocity_rad_s={}, "
                   "max_acceleration_rad_s2={}, max_jerk_rad_s3={})")
            .format(l.max_velocity_rad_s.has_value() ? py::cast(*l.max_velocity_rad_s) : py::none(),
                    l.max_acceleration_rad_s2.has_value() ? py::cast(*l.max_acceleration_rad_s2)
                                                          : py::none(),
                    l.max_jerk_rad_s3.has_value() ? py::cast(*l.max_jerk_rad_s3) : py::none());
      });

  py::class_<manyforge::core::TimeoutsDTO>(m, "TimeoutsDTO")
      .def(py::init<>())
      .def(py::init<double, double>(), py::arg("planning_timeout_s"),
           py::arg("execution_timeout_s"))
      .def_readwrite("planning_timeout_s", &manyforge::core::TimeoutsDTO::planning_timeout_s)
      .def_readwrite("execution_timeout_s", &manyforge::core::TimeoutsDTO::execution_timeout_s)
      .def_readwrite("zero_speed_hold_timeout_s",
                     &manyforge::core::TimeoutsDTO::zero_speed_hold_timeout_s)
      .def("__repr__", [](const manyforge::core::TimeoutsDTO& t) {
        return py::str("TimeoutsDTO(planning_timeout_s={}, execution_timeout_s={})")
            .format(t.planning_timeout_s, t.execution_timeout_s);
      });

  // The typed error, read-only: code, reason name, producer and its
  // canonical JSON (details, cause and external text included).
  py::class_<manyforge::core::ErrorDTO>(m, "ErrorDTO")
      .def_readonly("code", &manyforge::core::ErrorDTO::code)
      .def_property_readonly("reason",
                             [](const manyforge::core::ErrorDTO& e) -> std::optional<std::string> {
                               if (!e.reason) return std::nullopt;
                               return std::string(manyforge::link::EnumNameErrorReason(*e.reason));
                             })
      .def_readonly("producer", &manyforge::core::ErrorDTO::producer)
      .def("to_json", [](const manyforge::core::ErrorDTO& e) { return manyforge::core::ErrorJson(e); })
      .def("__repr__", [](const manyforge::core::ErrorDTO& e) { return manyforge::core::ErrorJson(e); });

  // ========================================================================
  // Motion Spec DTOs
  // ========================================================================

  py::class_<manyforge::core::JointGoalDTO>(m, "JointGoalDTO")
      .def(py::init<>())
      .def(py::init<std::vector<std::string>, std::vector<double>>(), py::arg("joint_names"),
           py::arg("positions_rad"))
      .def_readwrite("joint_names", &manyforge::core::JointGoalDTO::joint_names)
      .def_readwrite("positions_rad", &manyforge::core::JointGoalDTO::positions_rad)
      .def("__repr__", [](const manyforge::core::JointGoalDTO& j) {
        return py::str("JointGoalDTO(joint_names={}, positions_rad={})")
            .format(py::cast(j.joint_names), py::cast(j.positions_rad));
      });

  py::class_<manyforge::core::ResolvedJointGoalDTO>(m, "_ResolvedJointGoalDTO")
      .def(py::init<>())
      .def(py::init<std::vector<manyforge::core::ResourceId>, std::vector<std::string>,
                    std::vector<double>>(),
           py::arg("resources"), py::arg("joint_names"), py::arg("positions_rad"))
      .def_readwrite("resources", &manyforge::core::ResolvedJointGoalDTO::resources)
      .def_readwrite("joint_names", &manyforge::core::ResolvedJointGoalDTO::joint_names)
      .def_readwrite("positions_rad", &manyforge::core::ResolvedJointGoalDTO::positions_rad);

  py::class_<manyforge::core::PoseGoalDTO>(m, "PoseGoalDTO")
      .def(py::init<>())
      .def(py::init<manyforge::core::Pose3DTO>(), py::arg("goal"))
      .def_readwrite("goal", &manyforge::core::PoseGoalDTO::goal)
      .def_readwrite("linear", &manyforge::core::PoseGoalDTO::linear)
      .def("__repr__", [](const manyforge::core::PoseGoalDTO& p) {
        return py::str("PoseGoalDTO(goal={})").format(py::cast(p.goal));
      });

  py::class_<manyforge::core::NamedTargetDTO>(m, "NamedTargetDTO")
      .def(py::init<>())
      .def(py::init<const std::string&>(), py::arg("name"))
      .def_readwrite("name", &manyforge::core::NamedTargetDTO::name)
      .def("__repr__", [](const manyforge::core::NamedTargetDTO& n) {
        return py::str("NamedTargetDTO(name='{}')").format(n.name);
      });

  py::enum_<manyforge::core::ReferenceDTO::Type>(m, "ReferenceType")
      .value("kComponentFrame", manyforge::core::ReferenceDTO::Type::kComponentFrame)
      .value("kComponentBody", manyforge::core::ReferenceDTO::Type::kComponentBody)
      .value("kSceneResource", manyforge::core::ReferenceDTO::Type::kSceneResource)
      .value("kRuntimeObject", manyforge::core::ReferenceDTO::Type::kRuntimeObject)
      .value("kPose", manyforge::core::ReferenceDTO::Type::kPose)
      .value("kCellFrame", manyforge::core::ReferenceDTO::Type::kCellFrame)
      .export_values();

  py::class_<manyforge::core::ReferenceDTO>(m, "ReferenceDTO")
      .def(py::init<>())
      .def(py::init<manyforge::core::ReferenceDTO::Type, const std::string&>(), py::arg("type"),
           py::arg("id"))
      .def(py::init<manyforge::core::Pose3DTO>(), py::arg("pose"))
      .def_static("component_frame", [](const std::string& component_id, const std::string& frame_id) {
        return manyforge::core::ReferenceDTO(manyforge::core::ProgramFrameReferenceDTO{
            manyforge::core::ControllableComponentId(component_id), manyforge::core::FrameRoleId(frame_id)});
      }, py::arg("component_id"), py::arg("frame_id"))
      .def_static("component_body", [](const std::string& component_id, const std::string& body_id) {
        return manyforge::core::ReferenceDTO(manyforge::core::ProgramCollisionBodyReferenceDTO{
            manyforge::core::ControllableComponentId(component_id), manyforge::core::CollisionBodyRoleId(body_id)});
      }, py::arg("component_id"), py::arg("collision_body_id"))
      .def_property_readonly("component_id", [](const manyforge::core::ReferenceDTO& reference) -> py::object {
        if (const auto* frame = std::get_if<manyforge::core::ProgramFrameReferenceDTO>(&reference.id))
          return py::cast(frame->component_id.value());
        if (const auto* body = std::get_if<manyforge::core::ProgramCollisionBodyReferenceDTO>(&reference.id))
          return py::cast(body->component_id.value());
        return py::none();
      })
      .def_readonly("type", &manyforge::core::ReferenceDTO::type)
      .def_property_readonly(
          "id",
          [](const manyforge::core::ReferenceDTO& reference) {
            return std::string(manyforge::core::reference_identity_value(reference));
          })
      .def_readonly("pose", &manyforge::core::ReferenceDTO::pose)
      .def("__repr__", [](const manyforge::core::ReferenceDTO& r) {
        return py::str("ReferenceDTO(type={}, id='{}', pose={})")
            .format(py::cast(r.type), std::string(manyforge::core::reference_identity_value(r)),
                    py::cast(r.pose));
      });

  py::enum_<manyforge::core::CartesianSpeedModeDTO>(m, "CartesianSpeedMode")
      .value("kConstantSpeed", manyforge::core::CartesianSpeedModeDTO::kConstantSpeed)
      .value("kTimeOptimal", manyforge::core::CartesianSpeedModeDTO::kTimeOptimal);

  py::class_<manyforge::core::LinearPoseMotionDTO>(m, "LinearPoseMotionDTO")
      .def(py::init<>())
      .def_readwrite("max_translation_step_m",
                     &manyforge::core::LinearPoseMotionDTO::max_translation_step_m)
      .def_readwrite("max_rotation_step_rad",
                     &manyforge::core::LinearPoseMotionDTO::max_rotation_step_rad)
      .def_readwrite("speed_mode", &manyforge::core::LinearPoseMotionDTO::speed_mode)
      .def_readwrite("max_angular_speed_rad_s",
                     &manyforge::core::LinearPoseMotionDTO::max_angular_speed_rad_s)
      .def_readwrite("max_linear_acceleration_mps2",
                     &manyforge::core::LinearPoseMotionDTO::max_linear_acceleration_mps2)
      .def_readwrite("max_angular_acceleration_rad_s2",
                     &manyforge::core::LinearPoseMotionDTO::max_angular_acceleration_rad_s2);

  py::enum_<manyforge::core::CartesianFallbackPolicyDTO>(m, "CartesianFallbackPolicy")
      .value("kFailClosed", manyforge::core::CartesianFallbackPolicyDTO::kFailClosed)
      .value("kAllowJointSpaceFallback",
             manyforge::core::CartesianFallbackPolicyDTO::kAllowJointSpaceFallback);

  py::class_<manyforge::core::CartesianPathDTO>(m, "CartesianPathDTO")
      .def(py::init<>())
      .def(py::init([](std::vector<manyforge::core::Pose3DTO> waypoints,
                       double max_translation_step_m, double max_rotation_step_rad,
                       std::optional<manyforge::core::CartesianSpeedModeDTO> speed_mode,
                       double max_angular_speed_rad_s,
                       double max_linear_acceleration_mps2, double max_angular_acceleration_rad_s2,
                       manyforge::core::CartesianFallbackPolicyDTO fallback_policy,
                       std::vector<double> blend_radii_m) {
             manyforge::core::CartesianPathDTO path;
             path.waypoints = std::move(waypoints);
             path.max_translation_step_m = max_translation_step_m;
             path.max_rotation_step_rad = max_rotation_step_rad;
             path.speed_mode = speed_mode;
             path.max_angular_speed_rad_s = max_angular_speed_rad_s;
             path.max_linear_acceleration_mps2 = max_linear_acceleration_mps2;
             path.max_angular_acceleration_rad_s2 = max_angular_acceleration_rad_s2;
             path.fallback_policy = fallback_policy;
             path.blend_radii_m = std::move(blend_radii_m);
             return path;
           }),
           py::arg("waypoints"), py::arg("max_translation_step_m") = 0.005,
           py::arg("max_rotation_step_rad") = 0.05,
           py::arg("speed_mode") = std::nullopt,
           py::arg("max_angular_speed_rad_s") = 0.5,
           py::arg("max_linear_acceleration_mps2") = 0.5,
           py::arg("max_angular_acceleration_rad_s2") = 2.5,
           py::arg("fallback_policy") = manyforge::core::CartesianFallbackPolicyDTO::kFailClosed,
           py::arg("blend_radii_m") = std::vector<double>{})
      .def_readwrite("waypoints", &manyforge::core::CartesianPathDTO::waypoints)
      .def_readwrite("max_translation_step_m",
                     &manyforge::core::CartesianPathDTO::max_translation_step_m)
      .def_readwrite("max_rotation_step_rad",
                     &manyforge::core::CartesianPathDTO::max_rotation_step_rad)
      .def_readwrite("speed_mode", &manyforge::core::CartesianPathDTO::speed_mode)
      .def_readwrite("max_angular_speed_rad_s",
                     &manyforge::core::CartesianPathDTO::max_angular_speed_rad_s)
      .def_readwrite("max_linear_acceleration_mps2",
                     &manyforge::core::CartesianPathDTO::max_linear_acceleration_mps2)
      .def_readwrite("max_angular_acceleration_rad_s2",
                     &manyforge::core::CartesianPathDTO::max_angular_acceleration_rad_s2)
      .def_readwrite("fallback_policy", &manyforge::core::CartesianPathDTO::fallback_policy)
      .def_readwrite("blend_radii_m", &manyforge::core::CartesianPathDTO::blend_radii_m)
      .def("__repr__", [](const manyforge::core::CartesianPathDTO& c) {
        return py::str(
                   "CartesianPathDTO(waypoints={}, max_translation_step_m={}, "
                   "max_rotation_step_rad={}, speed_mode={})")
            .format(py::cast(c.waypoints), c.max_translation_step_m, c.max_rotation_step_rad,
                    py::cast(c.speed_mode));
      });

  // ========================================================================
  // Robot State DTOs
  // ========================================================================

  py::class_<manyforge::core::RobotStateDTO>(m, "RobotStateDTO")
      .def(py::init<>())
      .def(py::init<std::vector<std::string>, std::vector<double>, std::vector<double>>(),
           py::arg("joint_names"), py::arg("positions_rad"),
           py::arg("velocities_rad_s") = std::vector<double>{})
      .def_readwrite("joint_names", &manyforge::core::RobotStateDTO::joint_names)
      .def_readwrite("positions_rad", &manyforge::core::RobotStateDTO::positions_rad)
      .def_readwrite("velocities_rad_s", &manyforge::core::RobotStateDTO::velocities_rad_s)
      .def("__repr__", [](const manyforge::core::RobotStateDTO& r) {
        return py::str("RobotStateDTO(joint_names={}, positions_rad={})")
            .format(py::cast(r.joint_names), py::cast(r.positions_rad));
      });

  // ========================================================================
  // Trajectory DTOs
  // ========================================================================

  py::class_<manyforge::core::TrajectoryWaypointDTO>(m, "TrajectoryWaypointDTO")
      .def(py::init<>())
      .def(py::init<double, std::vector<double>, std::vector<double>, std::vector<double>>(),
           py::arg("time_from_start_s"), py::arg("positions_rad"),
           py::arg("velocities_rad_s") = std::vector<double>{},
           py::arg("accelerations_rad_s2") = std::vector<double>{})
      .def_readwrite("time_from_start_s",
                     &manyforge::core::TrajectoryWaypointDTO::time_from_start_s)
      .def_readwrite("positions_rad", &manyforge::core::TrajectoryWaypointDTO::positions_rad)
      .def_readwrite("velocities_rad_s", &manyforge::core::TrajectoryWaypointDTO::velocities_rad_s)
      .def_readwrite("accelerations_rad_s2",
                     &manyforge::core::TrajectoryWaypointDTO::accelerations_rad_s2)
      .def("__repr__", [](const manyforge::core::TrajectoryWaypointDTO& w) {
        return py::str("TrajectoryWaypointDTO(time_from_start_s={}, positions_rad={})")
            .format(w.time_from_start_s, py::cast(w.positions_rad));
      });

  py::class_<manyforge::core::TrajectoryRuntimeScaleBoundsDTO>(m, "TrajectoryRuntimeScaleBoundsDTO")
      .def(py::init<double, double, double, std::optional<double>>(), py::arg("max_rate_per_s"),
           py::arg("max_rate_change_per_s2"), py::arg("max_stop_path_rate") = 1.0,
           py::arg("nominal_time_multiplier") = std::nullopt)
      .def_readonly("max_rate_per_s",
                    &manyforge::core::TrajectoryRuntimeScaleBoundsDTO::max_rate_per_s)
      .def_readonly("max_rate_change_per_s2",
                    &manyforge::core::TrajectoryRuntimeScaleBoundsDTO::max_rate_change_per_s2)
      .def_readonly("max_stop_path_rate",
                    &manyforge::core::TrajectoryRuntimeScaleBoundsDTO::max_stop_path_rate)
      .def_readonly("nominal_time_multiplier",
                    &manyforge::core::TrajectoryRuntimeScaleBoundsDTO::nominal_time_multiplier);

  py::class_<manyforge::core::CartesianFidelityMetricsDTO>(m, "CartesianFidelityMetricsDTO")
      .def(py::init<>())
      .def_readwrite(
          "requested_translation_tolerance_m",
          &manyforge::core::CartesianFidelityMetricsDTO::requested_translation_tolerance_m)
      .def_readwrite(
          "requested_rotation_tolerance_rad",
          &manyforge::core::CartesianFidelityMetricsDTO::requested_rotation_tolerance_rad)
      .def_readwrite(
          "measured_max_translation_error_m",
          &manyforge::core::CartesianFidelityMetricsDTO::measured_max_translation_error_m)
      .def_readwrite("measured_max_rotation_error_rad",
                     &manyforge::core::CartesianFidelityMetricsDTO::measured_max_rotation_error_rad)
      .def_readwrite("unsampled_translation_bound_m",
                     &manyforge::core::CartesianFidelityMetricsDTO::unsampled_translation_bound_m)
      .def_readwrite("unsampled_rotation_bound_rad",
                     &manyforge::core::CartesianFidelityMetricsDTO::unsampled_rotation_bound_rad)
      .def_readwrite(
          "certified_max_translation_error_m",
          &manyforge::core::CartesianFidelityMetricsDTO::certified_max_translation_error_m)
      .def_readwrite(
          "certified_max_rotation_error_rad",
          &manyforge::core::CartesianFidelityMetricsDTO::certified_max_rotation_error_rad);

  py::class_<manyforge::core::TrajectoryDTO>(m, "TrajectoryDTO")
      .def(py::init<>())
      .def(py::init<std::vector<manyforge::core::ResourceId>, std::vector<std::string>,
                    std::vector<manyforge::core::TrajectoryWaypointDTO>>(),
           py::arg("resources"), py::arg("joint_names"), py::arg("waypoints"))
      .def_readwrite("resources", &manyforge::core::TrajectoryDTO::resources)
      .def_readwrite("joint_names", &manyforge::core::TrajectoryDTO::joint_names)
      .def_readwrite("waypoints", &manyforge::core::TrajectoryDTO::waypoints)
      .def_readwrite("runtime_scale_bounds", &manyforge::core::TrajectoryDTO::runtime_scale_bounds)
      .def_readwrite("cartesian_waypoint_times_s",
                     &manyforge::core::TrajectoryDTO::cartesian_waypoint_times_s)
      .def_readwrite("cartesian_fidelity_metrics",
                     &manyforge::core::TrajectoryDTO::cartesian_fidelity_metrics)
      .def("empty", &manyforge::core::TrajectoryDTO::empty)
      .def("__repr__", [](const manyforge::core::TrajectoryDTO& t) {
        return py::str("TrajectoryDTO(joint_names={}, waypoints={})")
            .format(py::cast(t.joint_names), t.waypoints.size());
      });

  // ========================================================================
  // Execution Status and Request DTOs
  // ========================================================================

  py::class_<manyforge::core::ExecutionStatus>(m, "ExecutionStatus")
      .def(py::init<>())
      .def_readwrite("state", &manyforge::core::ExecutionStatus::state)
      .def_readwrite("last_error", &manyforge::core::ExecutionStatus::last_error)
      .def_readwrite("progress", &manyforge::core::ExecutionStatus::progress)
      .def_readwrite("last_transition_ns", &manyforge::core::ExecutionStatus::last_transition_ns)
      .def_readwrite("execution_id", &manyforge::core::ExecutionStatus::execution_id)
      .def_readwrite("active_move_id", &manyforge::core::ExecutionStatus::active_move_id)
      .def("__repr__", [](const manyforge::core::ExecutionStatus& s) {
        return py::str(
                   "ExecutionStatus(state={}, execution_id={}, progress={}, active_move_id='{}')")
            .format(py::cast(s.state), s.execution_id, s.progress, s.active_move_id);
      });

  // ========================================================================
  // Execution Result DTOs
  // ========================================================================

  py::class_<manyforge::core::ExecutionHandle>(m, "ExecutionHandle")
      .def(py::init<>())
      .def("__repr__", [](const manyforge::core::ExecutionHandle&) { return "ExecutionHandle()"; });

  py::class_<manyforge::core::StopResultDTO>(m, "StopResultDTO")
      .def(py::init<>())
      .def_readwrite("accepted", &manyforge::core::StopResultDTO::accepted)
      .def_readwrite("error", &manyforge::core::StopResultDTO::error)
      .def("__repr__", [](const manyforge::core::StopResultDTO& s) {
        return py::str("StopResultDTO(accepted={})").format(s.accepted);
      });

  py::class_<manyforge::core::ResetResultDTO>(m, "ResetResultDTO")
      .def(py::init<>())
      .def_readwrite("accepted", &manyforge::core::ResetResultDTO::accepted)
      .def_readwrite("error", &manyforge::core::ResetResultDTO::error)
      .def("__repr__", [](const manyforge::core::ResetResultDTO& r) {
        return py::str("ResetResultDTO(accepted={})").format(r.accepted);
      });

  // ========================================================================
  // Planning DTOs
  // ========================================================================

  py::class_<manyforge::core::SceneRevision>(m, "SceneRevision")
      .def(py::init<>())
      .def(py::init<manyforge::core::SceneId, std::uint64_t, manyforge::core::ContentDigest>(),
           py::arg("scene_id"), py::arg("revision_id"), py::arg("content_hash"))
      .def_readwrite("scene_id", &manyforge::core::SceneRevision::scene_id)
      .def_readwrite("revision_id", &manyforge::core::SceneRevision::revision_id)
      .def_readwrite("content_hash", &manyforge::core::SceneRevision::content_hash)
      .def("valid", &manyforge::core::SceneRevision::valid);

  py::class_<manyforge::core::ProjectionRevisionDTO>(m, "ProjectionRevisionDTO")
      .def(py::init<>())
      .def(py::init<manyforge::core::RetainedBundleId, manyforge::core::GraphRevision,
                    manyforge::core::SceneRevision>(),
           py::arg("retained_bundle_id"), py::arg("graph_revision"), py::arg("scene_revision"))
      .def_readwrite("retained_bundle_id",
                     &manyforge::core::ProjectionRevisionDTO::retained_bundle_id)
      .def_readwrite("graph_revision", &manyforge::core::ProjectionRevisionDTO::graph_revision)
      .def_readwrite("scene_revision", &manyforge::core::ProjectionRevisionDTO::scene_revision)
      .def("valid", &manyforge::core::ProjectionRevisionDTO::valid);

  py::class_<manyforge::core::ProjectionLeaseBindingDTO>(m, "ProjectionLeaseBindingDTO")
      .def(py::init<>())
      .def(py::init<manyforge::core::ProjectionRevisionDTO, manyforge::core::ProjectionLeaseId>(),
           py::arg("projection_revision"), py::arg("projection_lease_id"))
      .def_readwrite("projection_revision",
                     &manyforge::core::ProjectionLeaseBindingDTO::projection_revision)
      .def_readwrite("projection_lease_id",
                     &manyforge::core::ProjectionLeaseBindingDTO::projection_lease_id)
      .def("valid", &manyforge::core::ProjectionLeaseBindingDTO::valid);

  py::class_<manyforge::core::PlanResultDTO>(m, "PlanResultDTO")
      .def(py::init<>())
      .def_readwrite("trajectory", &manyforge::core::PlanResultDTO::trajectory)
      .def_readwrite("error", &manyforge::core::PlanResultDTO::error)
      .def_readwrite("projection_revision", &manyforge::core::PlanResultDTO::projection_revision)
      .def("__repr__", [](const manyforge::core::PlanResultDTO& p) {
        return py::str("PlanResultDTO(trajectory={})")
            .format(p.trajectory.has_value() ? "present" : "absent");
      });

  // ========================================================================
  // Validation DTOs
  // ========================================================================

  py::class_<manyforge::core::ValidationOptionsDTO>(m, "ValidationOptionsDTO")
      .def(py::init<>())
      .def(py::init<double, const std::string&, const std::string&, bool>(),
           py::arg("max_tcp_linear_speed_mps") = 0.0, py::arg("tcp_frame") = "",
           py::arg("base_frame") = "", py::arg("run_collision_checks") = true)
      .def_readwrite("max_tcp_linear_speed_mps",
                     &manyforge::core::ValidationOptionsDTO::max_tcp_linear_speed_mps)
      .def_readwrite("tcp_frame", &manyforge::core::ValidationOptionsDTO::tcp_frame)
      .def_readwrite("base_frame", &manyforge::core::ValidationOptionsDTO::base_frame)
      .def_readwrite("run_collision_checks",
                     &manyforge::core::ValidationOptionsDTO::run_collision_checks)
      .def("__repr__", [](const manyforge::core::ValidationOptionsDTO& v) {
        return py::str(
                   "ValidationOptionsDTO(max_tcp_linear_speed_mps={}, tcp_frame='{}', "
                   "base_frame='{}', run_collision_checks={})")
            .format(v.max_tcp_linear_speed_mps, v.tcp_frame, v.base_frame, v.run_collision_checks);
      });

  py::class_<manyforge::core::TrajectoryValidationMetricsDTO>(m, "TrajectoryValidationMetricsDTO")
      .def(py::init<>())
      .def_readwrite("trajectory_duration_s",
                     &manyforge::core::TrajectoryValidationMetricsDTO::trajectory_duration_s)
      .def_readwrite(
          "peak_abs_joint_velocity_rad_s",
          &manyforge::core::TrajectoryValidationMetricsDTO::peak_abs_joint_velocity_rad_s)
      .def_readwrite(
          "peak_abs_joint_acceleration_rad_s2",
          &manyforge::core::TrajectoryValidationMetricsDTO::peak_abs_joint_acceleration_rad_s2)
      .def_readwrite("peak_tcp_linear_speed_mps",
                     &manyforge::core::TrajectoryValidationMetricsDTO::peak_tcp_linear_speed_mps)
      .def_readwrite("cartesian_fidelity_metrics",
                     &manyforge::core::TrajectoryValidationMetricsDTO::cartesian_fidelity_metrics)
      .def_readwrite("peak_tcp_linear_speed_frame",
                     &manyforge::core::TrajectoryValidationMetricsDTO::peak_tcp_linear_speed_frame);

  py::class_<manyforge::core::ValidationResultDTO>(m, "ValidationResultDTO")
      .def(py::init<>())
      .def_readwrite("valid", &manyforge::core::ValidationResultDTO::valid)
      .def_readwrite("error", &manyforge::core::ValidationResultDTO::error)
      .def_readwrite("trajectory_metrics",
                     &manyforge::core::ValidationResultDTO::trajectory_metrics)
      .def("__repr__", [](const manyforge::core::ValidationResultDTO& v) {
        return py::str("ValidationResultDTO(valid={})").format(v.valid);
      });

  py::class_<manyforge::core::CollisionCheckRequestDTO>(m, "CollisionCheckRequestDTO")
      .def(py::init<>())
      .def(py::init<manyforge::core::RobotStateDTO>(), py::arg("robot_state"))
      .def_readwrite("robot_state", &manyforge::core::CollisionCheckRequestDTO::robot_state)
      .def("__repr__", [](const manyforge::core::CollisionCheckRequestDTO&) {
        return "CollisionCheckRequestDTO(robot_state=...)";
      });

  py::class_<manyforge::core::CollisionCheckResultDTO>(m, "CollisionCheckResultDTO")
      .def(py::init<>())
      .def_readwrite("in_collision", &manyforge::core::CollisionCheckResultDTO::in_collision)
      .def_readwrite("contact_body_a", &manyforge::core::CollisionCheckResultDTO::contact_body_a)
      .def_readwrite("contact_body_b", &manyforge::core::CollisionCheckResultDTO::contact_body_b)
      .def_readwrite("penetration_depth_m",
                     &manyforge::core::CollisionCheckResultDTO::penetration_depth_m)
      .def_readwrite("estimated_force_n",
                     &manyforge::core::CollisionCheckResultDTO::estimated_force_n)
      .def("__repr__", [](const manyforge::core::CollisionCheckResultDTO& c) {
        return py::str("CollisionCheckResultDTO(in_collision={})").format(c.in_collision);
      });

  py::class_<manyforge::core::FkRequestDTO>(m, "FkRequestDTO")
      .def(py::init<>())
      .def(py::init<manyforge::core::RobotStateDTO, const std::string&, const std::string&>(),
           py::arg("robot_state"), py::arg("target_frame"), py::arg("base_frame"))
      .def_readwrite("robot_state", &manyforge::core::FkRequestDTO::robot_state)
      .def_readwrite("target_frame", &manyforge::core::FkRequestDTO::target_frame)
      .def_readwrite("base_frame", &manyforge::core::FkRequestDTO::base_frame)
      .def("__repr__", [](const manyforge::core::FkRequestDTO& f) {
        return py::str("FkRequestDTO(target_frame='{}', base_frame='{}')")
            .format(f.target_frame, f.base_frame);
      });

  py::class_<manyforge::core::JointLimitsDTO>(m, "JointLimitsDTO")
      .def(py::init<>())
      .def(py::init<std::vector<std::string>, std::vector<double>, std::vector<double>,
                    std::vector<double>, std::vector<double>>(),
           py::arg("joint_names"), py::arg("position_lower_rad"), py::arg("position_upper_rad"),
           py::arg("velocity_max_rad_s"),
           py::arg("acceleration_max_rad_s2") = std::vector<double>{})
      .def_readwrite("joint_names", &manyforge::core::JointLimitsDTO::joint_names)
      .def_readwrite("position_lower_rad", &manyforge::core::JointLimitsDTO::position_lower_rad)
      .def_readwrite("position_upper_rad", &manyforge::core::JointLimitsDTO::position_upper_rad)
      .def_readwrite("velocity_max_rad_s", &manyforge::core::JointLimitsDTO::velocity_max_rad_s)
      .def_readwrite("acceleration_max_rad_s2",
                     &manyforge::core::JointLimitsDTO::acceleration_max_rad_s2)
      .def("__repr__", [](const manyforge::core::JointLimitsDTO& j) {
        return py::str("JointLimitsDTO(joint_names={})").format(py::cast(j.joint_names));
      });

  // ========================================================================
  // Scene Edit DTOs
  // ========================================================================

  py::class_<manyforge::core::BoxShapeDTO>(m, "BoxShapeDTO")
      .def(py::init<>())
      .def(py::init<manyforge::core::Vector3DTO>(), py::arg("dimensions_m"))
      .def_readwrite("dimensions_m", &manyforge::core::BoxShapeDTO::dimensions_m)
      .def("__repr__", [](const manyforge::core::BoxShapeDTO& b) {
        return py::str("BoxShapeDTO(dimensions_m={})").format(py::cast(b.dimensions_m));
      });

  py::class_<manyforge::core::SphereShapeDTO>(m, "SphereShapeDTO")
      .def(py::init<>())
      .def(py::init<double>(), py::arg("radius_m"))
      .def_readwrite("radius_m", &manyforge::core::SphereShapeDTO::radius_m)
      .def("__repr__", [](const manyforge::core::SphereShapeDTO& s) {
        return py::str("SphereShapeDTO(radius_m={})").format(s.radius_m);
      });

  py::class_<manyforge::core::CylinderShapeDTO>(m, "CylinderShapeDTO")
      .def(py::init<>())
      .def(py::init<double, double>(), py::arg("radius_m"), py::arg("height_m"))
      .def_readwrite("radius_m", &manyforge::core::CylinderShapeDTO::radius_m)
      .def_readwrite("height_m", &manyforge::core::CylinderShapeDTO::height_m)
      .def("__repr__", [](const manyforge::core::CylinderShapeDTO& c) {
        return py::str("CylinderShapeDTO(radius_m={}, height_m={})").format(c.radius_m, c.height_m);
      });

  py::class_<manyforge::core::MeshShapeDTO>(m, "MeshShapeDTO")
      .def(py::init<>())
      .def(py::init<const std::string&, manyforge::core::Vector3DTO, const std::string&>(),
           py::arg("resource_uri"), py::arg("scale"), py::arg("content_digest") = std::string{})
      .def_readwrite("resource_uri", &manyforge::core::MeshShapeDTO::resource_uri)
      .def_readwrite("scale", &manyforge::core::MeshShapeDTO::scale)
      .def_readwrite("content_digest", &manyforge::core::MeshShapeDTO::content_digest)
      .def("__repr__", [](const manyforge::core::MeshShapeDTO& m) {
        return py::str("MeshShapeDTO(resource_uri='{}')").format(m.resource_uri);
      });

  // ========================================================================
  // Normalized Collision DTOs
  //
  // These DTOs ride alongside the existing CollisionCheckRequestDTO /
  // CollisionCheckResultDTO and are the kernel's collision source of truth.
  // ========================================================================

  py::enum_<manyforge::core::CollisionOwnerKind>(m, "CollisionOwnerKind")
      .value("kComponentModelBody", manyforge::core::CollisionOwnerKind::kComponentModelBody)
      .value("kSceneResource", manyforge::core::CollisionOwnerKind::kSceneResource)
      .value("kRuntimeObject", manyforge::core::CollisionOwnerKind::kRuntimeObject)
      .value("kOccupancyMap", manyforge::core::CollisionOwnerKind::kOccupancyMap);

  py::enum_<manyforge::core::CollisionGeometryKind>(m, "CollisionGeometryKind")
      .value("kBox", manyforge::core::CollisionGeometryKind::kBox)
      .value("kSphere", manyforge::core::CollisionGeometryKind::kSphere)
      .value("kCylinder", manyforge::core::CollisionGeometryKind::kCylinder)
      .value("kCapsule", manyforge::core::CollisionGeometryKind::kCapsule)
      .value("kConvexMesh", manyforge::core::CollisionGeometryKind::kConvexMesh)
      .value("kTriangleMesh", manyforge::core::CollisionGeometryKind::kTriangleMesh)
      .value("kCompound", manyforge::core::CollisionGeometryKind::kCompound)
      .value("kOcTree", manyforge::core::CollisionGeometryKind::kOcTree);

  py::enum_<manyforge::core::CollisionSurface>(m, "CollisionSurface")
      .value("kPreExecutionValidation", manyforge::core::CollisionSurface::kPreExecutionValidation)
      .value("kPredictedRuntimeMonitor",
             manyforge::core::CollisionSurface::kPredictedRuntimeMonitor)
      .value("kObservedRuntimeMonitor", manyforge::core::CollisionSurface::kObservedRuntimeMonitor)
      .value("kObservedRuntimeLookahead",
             manyforge::core::CollisionSurface::kObservedRuntimeLookahead)
      .value("kDiagnosticCompare", manyforge::core::CollisionSurface::kDiagnosticCompare)
      .value("kPlannerHint", manyforge::core::CollisionSurface::kPlannerHint);

  py::enum_<manyforge::core::CollisionSamplingMode>(m, "CollisionSamplingMode")
      .value("kWaypointOnly", manyforge::core::CollisionSamplingMode::kWaypointOnly)
      .value("kInterpolatedDiscrete", manyforge::core::CollisionSamplingMode::kInterpolatedDiscrete)
      .value("kCcd", manyforge::core::CollisionSamplingMode::kCcd)
      .value("kEngineDefault", manyforge::core::CollisionSamplingMode::kEngineDefault);

  py::enum_<manyforge::core::CollisionDistanceRequestMode>(m, "CollisionDistanceRequestMode")
      .value("kNone", manyforge::core::CollisionDistanceRequestMode::kNone)
      .value("kSelectedCollidingPairs",
             manyforge::core::CollisionDistanceRequestMode::kSelectedCollidingPairs)
      .value("kAllCollidingPairs",
             manyforge::core::CollisionDistanceRequestMode::kAllCollidingPairs)
      .value("kAllActivePairs", manyforge::core::CollisionDistanceRequestMode::kAllActivePairs);

  py::enum_<manyforge::core::CollisionEngineStatus>(m, "CollisionEngineStatus")
      .value("kOk", manyforge::core::CollisionEngineStatus::kOk)
      .value("kTimeout", manyforge::core::CollisionEngineStatus::kTimeout)
      .value("kUnsupportedGeometry", manyforge::core::CollisionEngineStatus::kUnsupportedGeometry)
      .value("kDiagnosticIncomplete", manyforge::core::CollisionEngineStatus::kDiagnosticIncomplete)
      .value("kCancelled", manyforge::core::CollisionEngineStatus::kCancelled)
      .value("kEngineError", manyforge::core::CollisionEngineStatus::kEngineError);

  py::enum_<manyforge::core::CollisionDecisionResult>(m, "CollisionDecisionResult")
      .value("kPass", manyforge::core::CollisionDecisionResult::kPass)
      .value("kFail", manyforge::core::CollisionDecisionResult::kFail)
      .value("kWarn", manyforge::core::CollisionDecisionResult::kWarn)
      .value("kStopRequested", manyforge::core::CollisionDecisionResult::kStopRequested)
      .value("kInconclusiveFail", manyforge::core::CollisionDecisionResult::kInconclusiveFail);

  py::enum_<manyforge::core::CollisionDecisionSeverity>(m, "CollisionDecisionSeverity")
      .value("kNone", manyforge::core::CollisionDecisionSeverity::kNone)
      .value("kWarn", manyforge::core::CollisionDecisionSeverity::kWarn)
      .value("kBlock", manyforge::core::CollisionDecisionSeverity::kBlock);

  py::enum_<manyforge::core::CollisionDecisionAction>(m, "CollisionDecisionAction")
      .value("kDispatch", manyforge::core::CollisionDecisionAction::kDispatch)
      .value("kReject", manyforge::core::CollisionDecisionAction::kReject)
      .value("kWarnOnly", manyforge::core::CollisionDecisionAction::kWarnOnly)
      .value("kInconclusive", manyforge::core::CollisionDecisionAction::kInconclusive);

  py::class_<manyforge::core::CollisionWorldRevision>(m, "CollisionWorldRevision")
      .def(py::init<>())
      .def(py::init<std::uint64_t, const std::string&>(), py::arg("revision_id"),
           py::arg("content_hash"))
      .def_readwrite("revision_id", &manyforge::core::CollisionWorldRevision::revision_id)
      .def_readwrite("content_hash", &manyforge::core::CollisionWorldRevision::content_hash)
      .def("__repr__", [](const manyforge::core::CollisionWorldRevision& r) {
        return py::str("CollisionWorldRevision(revision_id={}, content_hash='{}')")
            .format(r.revision_id, r.content_hash);
      });

  py::enum_<manyforge::core::RequestTransportDTO>(m, "RequestTransportDTO")
      .value("kRos", manyforge::core::RequestTransportDTO::kRos)
      .value("kHttp", manyforge::core::RequestTransportDTO::kHttp)
      .value("kInternal", manyforge::core::RequestTransportDTO::kInternal)
      .value("kWs", manyforge::core::RequestTransportDTO::kWs)
      .value("kMcp", manyforge::core::RequestTransportDTO::kMcp);

  py::enum_<manyforge::core::RequestAssuranceDTO>(m, "RequestAssuranceDTO")
      .value("kUnverified", manyforge::core::RequestAssuranceDTO::kUnverified)
      .value("kExternallyAuthenticated",
             manyforge::core::RequestAssuranceDTO::kExternallyAuthenticated);

  py::class_<manyforge::core::RequestAttributionDTO>(m, "RequestAttributionDTO")
      .def(py::init<>())
      .def_readwrite("transport", &manyforge::core::RequestAttributionDTO::transport)
      .def_readwrite("assurance", &manyforge::core::RequestAttributionDTO::assurance)
      .def_readwrite("principal_id", &manyforge::core::RequestAttributionDTO::principal_id)
      .def_property(
          "client_address",
          [](const manyforge::core::RequestAttributionDTO& attribution) -> std::optional<std::string> {
            if (!attribution.client_address.known()) return std::nullopt;
            return manyforge::core::FormatClientAddress(attribution.client_address);
          },
          [](manyforge::core::RequestAttributionDTO& attribution,
             const std::optional<std::string>& text) {
            if (!text) {
              attribution.client_address = {};
              return;
            }
            const auto parsed = manyforge::core::ParseClientAddress(*text);
            if (!parsed) throw py::value_error("client_address is not an IPv4 or IPv6 address");
            attribution.client_address = *parsed;
          })
      .def("locally_valid", &manyforge::core::RequestAttributionDTO::locally_valid);

  py::class_<manyforge::core::CollisionPairId>(m, "CollisionPairId")
      .def(py::init<>())
      .def(py::init<const std::string&, const std::string&>(), py::arg("body_a"), py::arg("body_b"))
      .def_readwrite("body_a", &manyforge::core::CollisionPairId::body_a)
      .def_readwrite("body_b", &manyforge::core::CollisionPairId::body_b)
      .def("__repr__", [](const manyforge::core::CollisionPairId& p) {
        return py::str("CollisionPairId(body_a='{}', body_b='{}')").format(p.body_a, p.body_b);
      });

  py::enum_<manyforge::core::CollisionPairClassification>(m, "CollisionPairClassification")
      .value("kBlockingCollision", manyforge::core::CollisionPairClassification::kBlockingCollision)
      .value("kAllowedStaticStatic",
             manyforge::core::CollisionPairClassification::kAllowedStaticStatic)
      .value("kSupportContactStart",
             manyforge::core::CollisionPairClassification::kSupportContactStart)
      .value("kSupportContactContinued",
             manyforge::core::CollisionPairClassification::kSupportContactContinued)
      .value("kSupportContactSeparated",
             manyforge::core::CollisionPairClassification::kSupportContactSeparated)
      .value("kSupportContactRecontactViolation",
             manyforge::core::CollisionPairClassification::kSupportContactRecontactViolation)
      .value("kAllowedTouchLink", manyforge::core::CollisionPairClassification::kAllowedTouchLink)
      .value("kAllowedContactRule",
             manyforge::core::CollisionPairClassification::kAllowedContactRule)
      .value("kDiagnosticIncomplete",
             manyforge::core::CollisionPairClassification::kDiagnosticIncomplete);

  py::class_<manyforge::core::CollisionPairResult>(m, "CollisionPairResult")
      .def(py::init<>())
      .def_readwrite("pair", &manyforge::core::CollisionPairResult::pair)
      .def_readwrite("classification", &manyforge::core::CollisionPairResult::classification)
      .def_readwrite("is_first_failure", &manyforge::core::CollisionPairResult::is_first_failure)
      .def("__repr__", [](const manyforge::core::CollisionPairResult& r) {
        return py::str("CollisionPairResult(is_first_failure={})").format(r.is_first_failure);
      });

  py::class_<manyforge::core::CollisionPairClearance>(m, "CollisionPairClearance")
      .def(py::init<>())
      .def_readwrite("pair", &manyforge::core::CollisionPairClearance::pair)
      .def_readwrite("signed_clearance_m",
                     &manyforge::core::CollisionPairClearance::signed_clearance_m)
      .def("__repr__", [](const manyforge::core::CollisionPairClearance& r) {
        return py::str("CollisionPairClearance(signed_clearance_m={})")
            .format(r.signed_clearance_m);
      });

  py::enum_<manyforge::core::ContactReleaseEvidenceMode>(m, "ContactReleaseEvidenceMode")
      .value("kSignedPenetration", manyforge::core::ContactReleaseEvidenceMode::kSignedPenetration)
      .value("kBinaryContact", manyforge::core::ContactReleaseEvidenceMode::kBinaryContact);

  py::class_<manyforge::core::CollisionSpringGroup>(m, "CollisionSpringGroup")
      .def(py::init([](manyforge::core::ControllableComponentId component_id,
                       std::string element_id, std::array<double, 3> axis) {
             return manyforge::core::CollisionSpringGroup{
                 std::move(component_id), std::move(element_id), axis};
           }),
           py::arg("component_id"), py::arg("element_id"), py::arg("axis"))
      .def_readwrite("component_id", &manyforge::core::CollisionSpringGroup::component_id)
      .def_readwrite("element_id", &manyforge::core::CollisionSpringGroup::element_id)
      .def_readwrite("axis", &manyforge::core::CollisionSpringGroup::axis);

  py::class_<manyforge::core::CollisionContactRule>(m, "CollisionContactRule")
      .def(py::init<>())
      .def_readwrite("max_penetration_m",
                     &manyforge::core::CollisionContactRule::max_penetration_m)
      .def_readwrite("end_from_fraction",
                     &manyforge::core::CollisionContactRule::end_from_fraction)
      .def_readwrite("max_compression_step_m",
                     &manyforge::core::CollisionContactRule::max_compression_step_m)
      .def_readwrite("spring_group", &manyforge::core::CollisionContactRule::spring_group);

  py::class_<manyforge::core::CollisionReleaseRule>(m, "CollisionReleaseRule")
      .def(py::init<>())
      .def_readwrite("release_evidence_mode",
                     &manyforge::core::CollisionReleaseRule::release_evidence_mode)
      .def_readwrite("enforce_max_start_penetration",
                     &manyforge::core::CollisionReleaseRule::enforce_max_start_penetration)
      .def_readwrite("max_start_penetration_m",
                     &manyforge::core::CollisionReleaseRule::max_start_penetration_m)
      .def_readwrite("release_tolerance_m",
                     &manyforge::core::CollisionReleaseRule::release_tolerance_m)
      .def_readwrite("min_release_progress_m",
                     &manyforge::core::CollisionReleaseRule::min_release_progress_m)
      .def_readwrite("require_separation_by_end",
                     &manyforge::core::CollisionReleaseRule::require_separation_by_end)
      .def_readwrite(
          "require_strictly_decreasing_penetration",
          &manyforge::core::CollisionReleaseRule::require_strictly_decreasing_penetration)
      .def_readwrite("allow_recontact", &manyforge::core::CollisionReleaseRule::allow_recontact);

  // `value` is a CollisionContactRule or a CollisionReleaseRule.
  py::class_<manyforge::core::CollisionPairContactRule>(m, "CollisionPairContactRule")
      .def(py::init<>())
      .def_readwrite("pair", &manyforge::core::CollisionPairContactRule::pair)
      .def_readwrite("rule_id", &manyforge::core::CollisionPairContactRule::rule_id)
      .def_readwrite("value", &manyforge::core::CollisionPairContactRule::value)
      .def_readwrite("side_a_is_body_b",
                     &manyforge::core::CollisionPairContactRule::side_a_is_body_b);

  py::class_<manyforge::core::CollisionPolicyRevision>(m, "CollisionPolicyRevision")
      .def(py::init<>())
      .def(py::init<std::uint64_t, const std::string&>(), py::arg("revision_id"),
           py::arg("content_hash"))
      .def_readwrite("revision_id", &manyforge::core::CollisionPolicyRevision::revision_id)
      .def_readwrite("content_hash", &manyforge::core::CollisionPolicyRevision::content_hash);

  py::class_<manyforge::core::CollisionPolicySnapshot>(m, "CollisionPolicySnapshot")
      .def(py::init<>())
      .def_readwrite("policy_id", &manyforge::core::CollisionPolicySnapshot::policy_id)
      .def_readwrite("revision", &manyforge::core::CollisionPolicySnapshot::revision)
      .def_readwrite("static_body_ids",
                     &manyforge::core::CollisionPolicySnapshot::static_body_ids)
      .def_readwrite("allowed_touch_link_pairs",
                     &manyforge::core::CollisionPolicySnapshot::allowed_touch_link_pairs)
      .def_readwrite("contact_rules", &manyforge::core::CollisionPolicySnapshot::contact_rules)
      .def_readwrite("require_full_diagnostics",
                     &manyforge::core::CollisionPolicySnapshot::require_full_diagnostics)
      .def("static_pair", &manyforge::core::CollisionPolicySnapshot::static_pair,
           py::arg("pair"));

  py::class_<manyforge::core::CollisionGeometryDescriptor>(m, "CollisionGeometryDescriptor")
      .def(py::init<>())
      .def_readwrite("body_id", &manyforge::core::CollisionGeometryDescriptor::body_id)
      .def_readwrite("owner_kind", &manyforge::core::CollisionGeometryDescriptor::owner_kind)
      .def_readwrite("geometry_kind", &manyforge::core::CollisionGeometryDescriptor::geometry_kind)
      .def_readwrite("local_pose", &manyforge::core::CollisionGeometryDescriptor::local_pose)
      .def_readwrite("box_dimensions_m",
                     &manyforge::core::CollisionGeometryDescriptor::box_dimensions_m)
      .def_readwrite("sphere_radius_m",
                     &manyforge::core::CollisionGeometryDescriptor::sphere_radius_m)
      .def_readwrite("cylinder_radius_m",
                     &manyforge::core::CollisionGeometryDescriptor::cylinder_radius_m)
      .def_readwrite("cylinder_height_m",
                     &manyforge::core::CollisionGeometryDescriptor::cylinder_height_m)
      .def_readwrite("capsule_radius_m",
                     &manyforge::core::CollisionGeometryDescriptor::capsule_radius_m)
      .def_readwrite("capsule_height_m",
                     &manyforge::core::CollisionGeometryDescriptor::capsule_height_m)
      .def_readwrite("mesh_scale", &manyforge::core::CollisionGeometryDescriptor::mesh_scale)
      .def_readwrite("source_uri", &manyforge::core::CollisionGeometryDescriptor::source_uri)
      .def_readwrite("source_hash", &manyforge::core::CollisionGeometryDescriptor::source_hash)
      .def_readwrite("quality_labels",
                     &manyforge::core::CollisionGeometryDescriptor::quality_labels)
      .def_readwrite("triangle_count",
                     &manyforge::core::CollisionGeometryDescriptor::triangle_count)
      .def_readwrite("convex_part_count",
                     &manyforge::core::CollisionGeometryDescriptor::convex_part_count)
      .def_readwrite("memory_estimate_bytes",
                     &manyforge::core::CollisionGeometryDescriptor::memory_estimate_bytes)
      .def("__repr__", [](const manyforge::core::CollisionGeometryDescriptor& g) {
        return py::str("CollisionGeometryDescriptor(body_id='{}')").format(g.body_id);
      });

  py::class_<manyforge::core::CollisionWorldBody>(m, "CollisionWorldBody")
      .def(py::init<>())
      .def_readwrite("body_id", &manyforge::core::CollisionWorldBody::body_id)
      .def_readwrite("owner_kind", &manyforge::core::CollisionWorldBody::owner_kind)
      .def_readwrite("parent_body_id", &manyforge::core::CollisionWorldBody::parent_body_id)
      .def_readwrite("frame_id", &manyforge::core::CollisionWorldBody::frame_id)
      .def_readwrite("pose", &manyforge::core::CollisionWorldBody::pose)
      .def_readwrite("geometries", &manyforge::core::CollisionWorldBody::geometries)
      .def_readwrite("body_content_hash", &manyforge::core::CollisionWorldBody::body_content_hash)
      .def("__repr__", [](const manyforge::core::CollisionWorldBody& b) {
        return py::str("CollisionWorldBody(body_id='{}')").format(b.body_id);
      });

  py::class_<manyforge::core::CollisionComponentModelFrame>(m, "CollisionComponentModelFrame")
      .def(py::init([](manyforge::core::ControllableComponentId component_id,
                       manyforge::core::ModelInstanceId model_instance_id,
                       manyforge::core::FrameRoleId frame_role_id, std::string compiled_frame_name,
                       manyforge::core::ModelRevision model_revision,
                       manyforge::core::Pose3DTO world_pose) {
             return manyforge::core::CollisionComponentModelFrame{
                 std::move(component_id),   std::move(model_instance_id),
                 std::move(frame_role_id),  std::move(compiled_frame_name),
                 std::move(model_revision), std::move(world_pose)};
           }),
           py::arg("controllable_component_id"), py::arg("model_instance_id"),
           py::arg("frame_role_id"), py::arg("compiled_frame_name"), py::arg("model_revision"),
           py::arg("world_pose"))
      .def_readwrite("controllable_component_id",
                     &manyforge::core::CollisionComponentModelFrame::controllable_component_id)
      .def_readwrite("model_instance_id",
                     &manyforge::core::CollisionComponentModelFrame::model_instance_id)
      .def_readwrite("frame_role_id", &manyforge::core::CollisionComponentModelFrame::frame_role_id)
      .def_readwrite("compiled_frame_name",
                     &manyforge::core::CollisionComponentModelFrame::compiled_frame_name)
      .def_readwrite("model_revision",
                     &manyforge::core::CollisionComponentModelFrame::model_revision)
      .def_readwrite("world_pose", &manyforge::core::CollisionComponentModelFrame::world_pose)
      .def("__repr__", [](const manyforge::core::CollisionComponentModelFrame& f) {
        return py::str(
                   "CollisionComponentModelFrame(component='{}', "
                   "model='{}', frame_role='{}')")
            .format(f.controllable_component_id.value(), f.model_instance_id.value(),
                    f.frame_role_id.value());
      });

  py::class_<manyforge::core::CollisionWorldSnapshot,
             std::shared_ptr<manyforge::core::CollisionWorldSnapshot>>(m, "CollisionWorldSnapshot")
      .def(py::init<>())
      .def_readwrite("snapshot_format_version",
                     &manyforge::core::CollisionWorldSnapshot::snapshot_format_version)
      .def_readwrite("publisher_id", &manyforge::core::CollisionWorldSnapshot::publisher_id)
      .def_readwrite("revision", &manyforge::core::CollisionWorldSnapshot::revision)
      .def_readwrite("emitted_at_ns", &manyforge::core::CollisionWorldSnapshot::emitted_at_ns)
      .def_readwrite("component_model_frames",
                     &manyforge::core::CollisionWorldSnapshot::component_model_frames)
      .def_readwrite("bodies", &manyforge::core::CollisionWorldSnapshot::bodies)
      .def_readwrite("body_count", &manyforge::core::CollisionWorldSnapshot::body_count)
      .def_readwrite("geometry_count", &manyforge::core::CollisionWorldSnapshot::geometry_count)
      .def_readwrite("component_model_body_count",
                     &manyforge::core::CollisionWorldSnapshot::component_model_body_count)
      .def_readwrite("scene_resource_count",
                     &manyforge::core::CollisionWorldSnapshot::scene_resource_count)
      .def_readwrite("runtime_object_count",
                     &manyforge::core::CollisionWorldSnapshot::runtime_object_count)
      .def_readwrite("contains_mesh_geometry",
                     &manyforge::core::CollisionWorldSnapshot::contains_mesh_geometry)
      .def_readwrite("all_bodies_have_geometry",
                     &manyforge::core::CollisionWorldSnapshot::all_bodies_have_geometry)
      .def("__repr__", [](const manyforge::core::CollisionWorldSnapshot& s) {
        return py::str(
                   "CollisionWorldSnapshot(publisher_id='{}', "
                   "revision_id={}, body_count={}, geometry_count={})")
            .format(s.publisher_id, s.revision.revision_id, s.body_count, s.geometry_count);
      });

  // Builder. `build()` raises ValueError on invariant violation; that is
  // the idiomatic Python surface for a fail-closed assembler. The
  // setters return self so callers can chain the same way they do in C++.
  py::class_<manyforge::core::CollisionWorldSnapshotBuilder>(m, "CollisionWorldSnapshotBuilder")
      .def(py::init<>())
      .def("set_publisher_id", &manyforge::core::CollisionWorldSnapshotBuilder::set_publisher_id,
           py::return_value_policy::reference_internal)
      .def("set_snapshot_format_version",
           &manyforge::core::CollisionWorldSnapshotBuilder::set_snapshot_format_version,
           py::return_value_policy::reference_internal)
      .def("set_revision_id", &manyforge::core::CollisionWorldSnapshotBuilder::set_revision_id,
           py::return_value_policy::reference_internal)
      .def("set_emitted_at_ns", &manyforge::core::CollisionWorldSnapshotBuilder::set_emitted_at_ns,
           py::return_value_policy::reference_internal)
      .def("add_component_model_frame",
           &manyforge::core::CollisionWorldSnapshotBuilder::add_component_model_frame,
           py::return_value_policy::reference_internal)
      .def("add_body", &manyforge::core::CollisionWorldSnapshotBuilder::add_body,
           py::return_value_policy::reference_internal)
      .def("build", [](manyforge::core::CollisionWorldSnapshotBuilder& self) {
        auto result = self.build();
        if (!result.ok()) {
          throw py::value_error(manyforge::core::ErrorJson(result.error()));
        }
        return result.value();
      });

  py::class_<manyforge::core::CollisionQuery>(m, "CollisionQuery")
      .def(py::init<>())
      .def_readwrite("query_id", &manyforge::core::CollisionQuery::query_id)
      .def_readwrite("validation_id", &manyforge::core::CollisionQuery::validation_id)
      .def_readwrite("surface", &manyforge::core::CollisionQuery::surface)
      .def_readwrite("collision_world_revision",
                     &manyforge::core::CollisionQuery::collision_world_revision)
      .def_readwrite("policy_revision", &manyforge::core::CollisionQuery::policy_revision)
      .def_readwrite("robot_state", &manyforge::core::CollisionQuery::robot_state)
      .def_readwrite("waypoint_index", &manyforge::core::CollisionQuery::waypoint_index)
      .def_readwrite("state_time_ns", &manyforge::core::CollisionQuery::state_time_ns)
      .def_readwrite("sampling_mode", &manyforge::core::CollisionQuery::sampling_mode)
      .def_readwrite("timeout_budget_ns", &manyforge::core::CollisionQuery::timeout_budget_ns)
      .def_readwrite("required_capabilities",
                     &manyforge::core::CollisionQuery::required_capabilities)
      .def_readwrite("distance_request_mode",
                     &manyforge::core::CollisionQuery::distance_request_mode)
      .def_readwrite("selected_distance_pairs",
                     &manyforge::core::CollisionQuery::selected_distance_pairs)
      .def_readwrite("max_contacts", &manyforge::core::CollisionQuery::max_contacts)
      .def("__repr__", [](const manyforge::core::CollisionQuery& q) {
        return py::str("CollisionQuery(query_id='{}')").format(q.query_id);
      });

  py::class_<manyforge::core::CollisionResult>(m, "CollisionResult")
      .def(py::init<>())
      .def_readwrite("in_collision", &manyforge::core::CollisionResult::in_collision)
      .def_readwrite("contact_body_a", &manyforge::core::CollisionResult::contact_body_a)
      .def_readwrite("contact_body_b", &manyforge::core::CollisionResult::contact_body_b)
      .def_readwrite("normalized_pairs", &manyforge::core::CollisionResult::normalized_pairs)
      .def_readwrite("query_id", &manyforge::core::CollisionResult::query_id)
      .def_readwrite("collision_world_revision",
                     &manyforge::core::CollisionResult::collision_world_revision)
      .def_readwrite("policy_revision", &manyforge::core::CollisionResult::policy_revision)
      .def_readwrite("surface", &manyforge::core::CollisionResult::surface)
      .def_readwrite("state_time_ns", &manyforge::core::CollisionResult::state_time_ns)
      .def_readwrite("engine_status", &manyforge::core::CollisionResult::engine_status)
      .def_readwrite("decision", &manyforge::core::CollisionResult::decision)
      .def_readwrite("engine_id", &manyforge::core::CollisionResult::engine_id)
      .def_readwrite("engine_version", &manyforge::core::CollisionResult::engine_version)
      .def_readwrite("query_duration_ns", &manyforge::core::CollisionResult::query_duration_ns)
      .def_readwrite("sampling_mode", &manyforge::core::CollisionResult::sampling_mode)
      .def_readwrite("min_clearance_m", &manyforge::core::CollisionResult::min_clearance_m)
      .def_readwrite("min_clearance_pair", &manyforge::core::CollisionResult::min_clearance_pair)
      .def_readwrite("pair_clearances", &manyforge::core::CollisionResult::pair_clearances)
      .def_readwrite("normalized_pairs_classified",
                     &manyforge::core::CollisionResult::normalized_pairs_classified)
      .def_readwrite("policy_revision_used",
                     &manyforge::core::CollisionResult::policy_revision_used)
      .def_readwrite("raw_diagnostics", &manyforge::core::CollisionResult::raw_diagnostics)
      .def_readwrite("distance_request_mode",
                     &manyforge::core::CollisionResult::distance_request_mode)
      .def_readwrite("evaluated_distance_pair_count",
                     &manyforge::core::CollisionResult::evaluated_distance_pair_count)
      .def("__repr__", [](const manyforge::core::CollisionResult& r) {
        return py::str("CollisionResult(in_collision={}, pairs={})")
            .format(r.in_collision, r.normalized_pairs.size());
      });

  py::class_<manyforge::core::CollisionDecision>(m, "CollisionDecision")
      .def(py::init<>())
      .def_readwrite("accepted", &manyforge::core::CollisionDecision::accepted)
      .def_readwrite("first_failing_waypoint",
                     &manyforge::core::CollisionDecision::first_failing_waypoint)
      .def_readwrite("first_failing_time_ns",
                     &manyforge::core::CollisionDecision::first_failing_time_ns)
      .def_readwrite("severity", &manyforge::core::CollisionDecision::severity)
      .def_readwrite("action", &manyforge::core::CollisionDecision::action)
      .def_readwrite("collision_world_revision",
                     &manyforge::core::CollisionDecision::collision_world_revision)
      .def_readwrite("failure_archive_id", &manyforge::core::CollisionDecision::failure_archive_id)
      .def("__repr__", [](const manyforge::core::CollisionDecision& d) {
        return py::str("CollisionDecision(accepted={})").format(d.accepted);
      });

  py::enum_<manyforge::core::CollisionFailureKind>(m, "CollisionFailureKind")
      .value("kBlockingCollision", manyforge::core::CollisionFailureKind::kBlockingCollision)
      .value("kSupportContactViolation",
             manyforge::core::CollisionFailureKind::kSupportContactViolation)
      .value("kDiagnosticIncomplete", manyforge::core::CollisionFailureKind::kDiagnosticIncomplete)
      .value("kEngineError", manyforge::core::CollisionFailureKind::kEngineError)
      .value("kCancelled", manyforge::core::CollisionFailureKind::kCancelled)
      .value("kSceneChangedDuringValidation",
             manyforge::core::CollisionFailureKind::kSceneChangedDuringValidation);

  py::class_<manyforge::core::CollisionFailureArchiveEntry>(m, "CollisionFailureArchiveEntry")
      .def(py::init<>())
      .def_readwrite("entry_id", &manyforge::core::CollisionFailureArchiveEntry::entry_id)
      .def_readwrite("emitted_at_ns", &manyforge::core::CollisionFailureArchiveEntry::emitted_at_ns)
      .def_readwrite("engine_id", &manyforge::core::CollisionFailureArchiveEntry::engine_id)
      .def_readwrite("engine_version",
                     &manyforge::core::CollisionFailureArchiveEntry::engine_version)
      .def_readwrite("collision_world_revision",
                     &manyforge::core::CollisionFailureArchiveEntry::collision_world_revision)
      .def_readwrite("policy_revision",
                     &manyforge::core::CollisionFailureArchiveEntry::policy_revision)
      .def_readwrite("failure_kind", &manyforge::core::CollisionFailureArchiveEntry::failure_kind)
      .def_readwrite("decision_action",
                     &manyforge::core::CollisionFailureArchiveEntry::decision_action)
      .def_readwrite("decision_severity",
                     &manyforge::core::CollisionFailureArchiveEntry::decision_severity)
      .def_readwrite("normalized_pairs",
                     &manyforge::core::CollisionFailureArchiveEntry::normalized_pairs)
      .def_readwrite("first_failing_waypoint",
                     &manyforge::core::CollisionFailureArchiveEntry::first_failing_waypoint)
      .def_readwrite("first_failing_time_ns",
                     &manyforge::core::CollisionFailureArchiveEntry::first_failing_time_ns)
      .def_readwrite("trajectory_waypoint_count",
                     &manyforge::core::CollisionFailureArchiveEntry::trajectory_waypoint_count)
      .def_readwrite("query_duration_ns",
                     &manyforge::core::CollisionFailureArchiveEntry::query_duration_ns)
      .def_readwrite("worker_count_actually_used",
                     &manyforge::core::CollisionFailureArchiveEntry::worker_count_actually_used)
      .def_readwrite("fallback_reason",
                     &manyforge::core::CollisionFailureArchiveEntry::fallback_reason)
      .def_readwrite("raw_diagnostics",
                     &manyforge::core::CollisionFailureArchiveEntry::raw_diagnostics)
      .def_readwrite("correlation_id",
                     &manyforge::core::CollisionFailureArchiveEntry::correlation_id)
      .def("__repr__", [](const manyforge::core::CollisionFailureArchiveEntry& e) {
        return py::str("CollisionFailureArchiveEntry(entry_id='{}')").format(e.entry_id);
      });

  manyforge::core::python::register_component_lifecycle_bindings(m);
  manyforge::core::python::register_operation_runtime_bindings(m);

  // ========================================================================
  // Cache Config
  // Port interfaces, kernel, cache, and state machine are C++-only.
}
