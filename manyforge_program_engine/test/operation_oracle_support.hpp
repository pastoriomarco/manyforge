#pragma once

// OD-470 (bl) 137: the producers' typed OperationIntent leaves as today's
// bytes. Two checks of a sent `operation` member:
// - today's JSON: the 0.4.1 JSON builders' output for the same inputs
//   (TodaysNodeOperation below, the node's own payload beside it);
// - the production canonical writer (manyforge::link_schema_canonical,
//   schema_json::CanonicalJsonOf) as the oracle: the member read into
//   shared.fbs OperationIntent by the test-only view and written back by the
//   production writer has the member's own bytes, so the member is exactly
//   the schema's canonical form of that table.

#include "json_view.hpp"
#include "node_action_test_support.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>

#include <string>
#include <utility>

namespace manyforge::program_engine::test {

inline void ExpectCanonicalOperation(const CanonicalValue &operation) {
  namespace jv = link::json_view;
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(jv::FromJson(builder, jv::TableIndex("OperationIntent"), operation));
  const auto *table = flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer());
  EXPECT_EQ(link::schema_json::CanonicalJsonOf(table, "OperationIntent"),
            content_identity::canonical_json(operation));
}

/// The captured Program Binding's identities an operation names.
struct OperationIdentities {
  std::string program_revision;
  std::string program_binding_id;
  std::string graph_revision;
  std::string retained_bundle_id;
};

/// Today's operation of node `n1`'s own request, attempt 1 of run 7 (the
/// rigs' attempt; production_ports.py `_operation_intent`, the 0.4.1 JSON
/// builder of node_actions.cpp): the captured identities, the request's key,
/// the attempt as its span and its scope, and `payload`.
[[nodiscard]] inline CanonicalValue TodaysNodeOperation(const OperationIdentities &ids,
                                                        const CanonicalValue &request_key,
                                                        const CanonicalValue &target, const std::string &capability,
                                                        CanonicalValue payload) {
  return Obj({{"program_revision", Text(ids.program_revision)},
              {"program_binding_id", Text(ids.program_binding_id)},
              {"expected_graph_revision", Text(ids.graph_revision)},
              {"expected_retained_bundle_id", Text(ids.retained_bundle_id)},
              {"request_context", Obj({{"request_key", request_key}, {"source_label", Text("manyforge_behavior")}})},
              {"program_run_id", Int(7)},
              {"expected_scene_revision", CanonicalValue()},
              {"participants",
               Arr({Obj({{"target", target},
                         {"required_capability_id", Text(capability)},
                         {"action_span", Obj({{"action_source", Text("program_node")},
                                              {"action_span_id", Text("1")},
                                              {"program_run_id", Int(7)},
                                              {"node_instance_id", Text("n1")},
                                              {"node_attempt_id", Text("1")},
                                              {"parent_node_attempt_id", CanonicalValue()}})},
                         {"execution_scope", Obj({{"node_instance_id", Text("n1")}, {"node_attempt_id", Int(1)}})},
                         {"payload", std::move(payload)}})})}});
}

/// The `request_context.request_key` of an operation member.
[[nodiscard]] inline const CanonicalValue &RequestKeyOf(const CanonicalValue &operation) {
  return *operation.find_object_member("request_context")->find_object_member("request_key");
}

// --- Answers in the schema's full form (the strict typed view: every
// required and nullable member present). ---

/// `object` with each member of `set` replaced, or added when absent.
[[nodiscard]] inline CanonicalValue::Object Replaced(CanonicalValue::Object object, const CanonicalValue::Object &set) {
  for (const auto &[name, value] : set) {
    bool found = false;
    for (auto &[member, slot] : object)
      if (member == name) {
        slot = value;
        found = true;
      }
    if (!found)
      object.emplace_back(name, value);
  }
  return object;
}

/// A motion's SubmitResult (l1_values.fbs): `members` with the nullable
/// `ended_by` and `caused_by` null unless given.
[[nodiscard]] inline CanonicalValue::Object SubmitResultOf(CanonicalValue::Object members) {
  return Replaced({{"ended_by", CanonicalValue()}, {"caused_by", CanonicalValue()}}, members);
}

/// The Kernel's recovery assessment (shared.fbs RecoveryAssessment), every
/// member spelled out: a local failure's, action required; `set` replaces
/// members. The closed RecoveryClass has no `planning_failed`.
[[nodiscard]] inline CanonicalValue FullRecoveryAssessment(const CanonicalValue::Object &set = {}) {
  return Obj(Replaced(
      {{"allowed_actions", Arr({})}, {"assessed_at_ns", Int(0)}, {"assessment_revision", Int(1)},
       {"backend_stop_confirmed", Flag(false)}, {"containing_stage_id", Text("")}, {"control_command_epoch", Int(1)},
       {"eligible_close", Flag(false)}, {"evidence_refs", Arr({})}, {"execution_id", Int(9)},
       {"execution_state", Text("Failed")}, {"observed_state_at_rest", Flag(true)},
       {"observed_state_authority_profile", Text("")}, {"observed_state_available", Flag(true)},
       {"observed_state_fresh", Flag(true)}, {"observed_state_measured", Flag(true)},
       {"observed_state_sequence", Int(1)}, {"observed_state_source_id", Text("")},
       {"observed_state_valid_until_ns", Int(0)}, {"policy_id", Text("")},
       {"preemption_result", Text("none_required")}, {"reason_code", Text("")}, {"recovery_class", Text("none")},
       {"retry_admissible", Flag(false)},
       {"retry_eligibility", Obj({{"cause", Text("not_eligible")}, {"effect", Text("effect_uncertain")},
                                  {"eligible", Flag(false)}, {"reason", Text("not_retryable_state")}})},
       {"schema_version", Text("manyforge.kernel_recovery_assessment.v2")}, {"source_id", Text("")},
       {"status", Text("action_required")}, {"stop_event_id", Int(0)}, {"stop_owner_active", Flag(false)},
       {"stop_phase", Text("")}, {"stronger_authority_active", Flag(false)}},
      set));
}

/// One participant of an operation (shared.fbs OperationParticipant), the
/// robot's arm, in `state`; `set` replaces members.
[[nodiscard]] inline CanonicalValue FullParticipant(const std::int64_t operation_id, const std::string &state,
                                                    const CanonicalValue::Object &set = {}) {
  return Obj(Replaced(
      {{"capability_id", Text("execution.trajectory.execute")},
       {"capability_provider_binding_id", CanonicalValue()},
       {"capability_provider_binding_revision", CanonicalValue()},
       {"command_target_id", Text("arm.command")},
       {"controllable_component_id", Text("robot.1")},
       {"control_binding_id", Text("control.1")},
       {"control_binding_revision", Text("1")},
       {"control_domain_id", Text("domain.1")},
       {"control_domain_revision", Text("1")},
       {"command_id", Obj({{"generation", Int(1)}, {"operation_id", Int(operation_id)}, {"ordinal", Int(0)}})},
       {"participant_id", Obj({{"operation_id", Int(operation_id)}, {"ordinal", Int(0)}})},
       {"payload_kind", Text("motion")},
       {"resources", Arr({Text("arm")})},
       {"state", Text(state)},
       {"terminal_error", CanonicalValue()},
       {"stop", CanonicalValue()}},
      set));
}

/// An operation's state (shared.fbs OperationState) of the fixtures' Program
/// Binding (`sha256:a...`); `set` replaces members.
[[nodiscard]] inline CanonicalValue FullOperation(const std::int64_t operation_id, const std::int64_t revision,
                                                  const std::string &state, CanonicalValue::Array participants = {},
                                                  const CanonicalValue::Object &set = {}) {
  return Obj(Replaced({{"stop_event_id", CanonicalValue()},
                       {"operation_id", Int(operation_id)},
                       {"operation_revision", Int(revision)},
                       {"participants", CanonicalValue(std::move(participants))},
                       {"program_binding_id", Text("sha256:" + std::string(64, 'a'))},
                       {"program_run_id", CanonicalValue()},
                       {"runtime_scale_generation", CanonicalValue()},
                       {"state", Text(state)}},
                      set));
}

/// F4's value (l1_values.fbs OperationAssessmentValue).
[[nodiscard]] inline CanonicalValue::Object FullAssessmentValue(CanonicalValue operation, CanonicalValue recovery,
                                                                const bool resident = true) {
  const CanonicalValue id = *operation.find_object_member("operation_id");
  return {{"operation", std::move(operation)},
          {"operation_id", id},
          {"recovery_assessment", std::move(recovery)},
          {"recovery_participants", Arr({})},
          {"resident", Flag(resident)}};
}

/// A wire pose at x (shared.fbs Pose).
[[nodiscard]] inline CanonicalValue WirePoseAt(const double x) {
  return Obj({{"position_m", Obj({{"x_m", Num(x)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
              {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
}

/// A reported cartesian path through `waypoints` (shared.fbs CartesianPath).
[[nodiscard]] inline CanonicalValue WirePath(CanonicalValue::Array waypoints) {
  CanonicalValue::Array radii(waypoints.size(), Num(0.0));
  return Obj({{"kind", Text("cartesian_path")},
              {"waypoints", CanonicalValue(std::move(waypoints))},
              {"max_translation_step_m", Num(0.005)},
              {"max_rotation_step_rad", Num(0.05)},
              {"max_angular_speed_rad_s", Num(0.5)},
              {"max_linear_acceleration_mps2", Num(0.5)},
              {"max_angular_acceleration_rad_s2", Num(2.5)},
              {"fallback_policy", Text("fail_closed")},
              {"blend_radii_m", CanonicalValue(std::move(radii))}});
}

/// A pushed planning job (shared.fbs PlanningJob) in `state`: done with a
/// planning result of `status` (planned: approach 0.1, descend 0.1 -> 0.2,
/// retreat 0.2 -> 0.1), or failed with `error`.
[[nodiscard]] inline CanonicalValue::Object FullPlanningJob(const std::string &kind, const std::string &sequence_id,
                                                            const std::string &state, const std::string &status,
                                                            CanonicalValue::Array reports = {},
                                                            CanonicalValue error = CanonicalValue()) {
  CanonicalValue result;
  if (state == "done") {
    const CanonicalValue projection =
        Obj({{"graph_revision", Text("sha256:" + std::string(64, 'c'))},
             {"retained_bundle_id", Text("sha256:" + std::string(64, 'b'))},
             {"scene_revision", Obj({{"content_hash", Text("scene-1")}, {"revision_id", Int(1)},
                                     {"scene_id", Text("cell")}})}});
    CanonicalValue plan;
    if (status == "planned")
      plan = Obj({{"approach_motion", Obj({{"kind", Text("pose_goal")}, {"goal", WirePoseAt(0.1)}})},
                  {"descend_motion", WirePath({WirePoseAt(0.1), WirePoseAt(0.2)})},
                  {"retreat_motion", WirePath({WirePoseAt(0.2), WirePoseAt(0.1)})},
                  {"predecessor_projection_revision", projection},
                  {"preview_successor_projection_revision", projection}});
    const auto count = static_cast<std::int64_t>(reports.size());
    result = Obj({{"schema_version", Text("manyforge.pick_place_planning_result.v1")},
                  {"sequence_id", Text(sequence_id)},
                  {"kind", Text(kind)},
                  {"selected_object_id", Text("box")},
                  {"status", Text(status)},
                  {"attempted_candidate_count", Int(count)},
                  {"last_attempted_candidate", CanonicalValue()},
                  {"plan", std::move(plan)},
                  {"reports", CanonicalValue(std::move(reports))}});
  }
  return {{"planning_job", Obj({{"job_id", Text(sequence_id)},
                                {"kind", Text(kind)},
                                {"state", Text(state)},
                                {"schema_version", Text("manyforge.planning_job.v1")},
                                {"error", std::move(error)},
                                {"planning_result", std::move(result)}})}};
}

}  // namespace manyforge::program_engine::test
