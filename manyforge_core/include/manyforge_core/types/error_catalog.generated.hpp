// Generated from manyforge_core/resources/error_catalog.tsv by manyforge_core/tools/generate_error_catalog.py; do not edit.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace manyforge::core::error_codes {

inline constexpr std::string_view kActionNotAllowed{"action_not_allowed"};
inline constexpr std::string_view kActionServerUnavailable{"action_server_unavailable"};
inline constexpr std::string_view kActivationAuthoringCaptureMismatch{"activation_authoring_capture_mismatch"};
inline constexpr std::string_view kActivationDeploymentMissing{"activation_deployment_missing"};
inline constexpr std::string_view kActivationInputChangedAfterConfirmation{"activation_input_changed_after_confirmation"};
inline constexpr std::string_view kActivationInputIncomplete{"activation_input_incomplete"};
inline constexpr std::string_view kActivationModelPreparationFailed{"activation_model_preparation_failed"};
inline constexpr std::string_view kActivationModelProfileInvalid{"activation_model_profile_invalid"};
inline constexpr std::string_view kActivationModelSourceChanged{"activation_model_source_changed"};
inline constexpr std::string_view kActivationModelSourceInvalid{"activation_model_source_invalid"};
inline constexpr std::string_view kActivationPreparationFailed{"activation_preparation_failed"};
inline constexpr std::string_view kActivationPreparationInvalid{"activation_preparation_invalid"};
inline constexpr std::string_view kActivationPreparationRequestOversized{"activation_preparation_request_oversized"};
inline constexpr std::string_view kActivationPreparationResultNotFound{"activation_preparation_result_not_found"};
inline constexpr std::string_view kActivationPreparationTimeout{"activation_preparation_timeout"};
inline constexpr std::string_view kActivationPreparerBusy{"activation_preparer_busy"};
inline constexpr std::string_view kActivationPreparerOutputOversized{"activation_preparer_output_oversized"};
inline constexpr std::string_view kActivationPreparerResponseInvalid{"activation_preparer_response_invalid"};
inline constexpr std::string_view kActivationPreparerUnavailable{"activation_preparer_unavailable"};
inline constexpr std::string_view kActivationSourceProjectUnavailable{"activation_source_project_unavailable"};
inline constexpr std::string_view kActiveBundlePublicationNotCurrent{"active_bundle_publication_not_current"};
inline constexpr std::string_view kActiveBundlePublicationReadUncertain{"active_bundle_publication_read_uncertain"};
inline constexpr std::string_view kActiveBundlePublicationReceiptMismatch{"active_bundle_publication_receipt_mismatch"};
inline constexpr std::string_view kActiveNativeProjectionInitializationPending{"active_native_projection_initialization_pending"};
inline constexpr std::string_view kActiveNativeProjectionUnavailable{"active_native_projection_unavailable"};
inline constexpr std::string_view kActiveTcpResetFailed{"active_tcp_reset_failed"};
inline constexpr std::string_view kActivityRecordInvalid{"activity_record_invalid"};
inline constexpr std::string_view kActualInstalledStateUnknown{"actual_installed_state_unknown"};
inline constexpr std::string_view kAdapterConfigurationInvalid{"adapter_configuration_invalid"};
inline constexpr std::string_view kAddressedParticipantStopSettlementUnavailable{"addressed_participant_stop_settlement_unavailable"};
inline constexpr std::string_view kAdmissionUnavailable{"admission_unavailable"};
inline constexpr std::string_view kAiModelApiKeyEnvInvalid{"ai_model_api_key_env_invalid"};
inline constexpr std::string_view kAiModelConfigInvalid{"ai_model_config_invalid"};
inline constexpr std::string_view kAiModelExited{"ai_model_exited"};
inline constexpr std::string_view kAiModelTokenUnavailable{"ai_model_token_unavailable"};
inline constexpr std::string_view kAlarmOwnerUnavailable{"alarm_owner_unavailable"};
inline constexpr std::string_view kAlarmsProjectionInvalid{"alarms_projection_invalid"};
inline constexpr std::string_view kAlarmsProjectionUnavailable{"alarms_projection_unavailable"};
inline constexpr std::string_view kAliNoCandidate{"ali_no_candidate"};
inline constexpr std::string_view kAliNonzeroStartAccelUnsupported{"ali_nonzero_start_accel_unsupported"};
inline constexpr std::string_view kAmbiguousReference{"ambiguous_reference"};
inline constexpr std::string_view kApplicationExited{"application_exited"};
inline constexpr std::string_view kApplicationStopping{"application_stopping"};
inline constexpr std::string_view kAppliedProgramProjectionInvalid{"applied_program_projection_invalid"};
inline constexpr std::string_view kAppliedProgramStatusProjectionInvalid{"applied_program_status_projection_invalid"};
inline constexpr std::string_view kAppliedProgramUnavailable{"applied_program_unavailable"};
inline constexpr std::string_view kApplyAcknowledgementOutcomeUnknown{"apply_acknowledgement_outcome_unknown"};
inline constexpr std::string_view kApplyAdmissionFailed{"apply_admission_failed"};
inline constexpr std::string_view kApplyBusy{"apply_busy"};
inline constexpr std::string_view kApplyFenceAcquireFailed{"apply_fence_acquire_failed"};
inline constexpr std::string_view kApplyFenceEffectUnknown{"apply_fence_effect_unknown"};
inline constexpr std::string_view kApplyFenceEvidenceFailed{"apply_fence_evidence_failed"};
inline constexpr std::string_view kApplyInProgress{"apply_in_progress"};
inline constexpr std::string_view kApplyProgressionFailed{"apply_progression_failed"};
inline constexpr std::string_view kApplyRefusedActiveExecution{"apply_refused_active_execution"};
inline constexpr std::string_view kApplyRefusedCycleStatusUnavailable{"apply_refused_cycle_status_unavailable"};
inline constexpr std::string_view kApplyRefusedInterventionOrRecovery{"apply_refused_intervention_or_recovery"};
inline constexpr std::string_view kApplyRefusedRecoveryRequired{"apply_refused_recovery_required"};
inline constexpr std::string_view kApplyRefusedResettingExecution{"apply_refused_resetting_execution"};
inline constexpr std::string_view kApplyRefusedRunInProgress{"apply_refused_run_in_progress"};
inline constexpr std::string_view kApplyRefusedStartingExecution{"apply_refused_starting_execution"};
inline constexpr std::string_view kApplyRefusedStoppingExecution{"apply_refused_stopping_execution"};
inline constexpr std::string_view kApplyRefusedTerminalAwaitingReset{"apply_refused_terminal_awaiting_reset"};
inline constexpr std::string_view kApplyRejected{"apply_rejected"};
inline constexpr std::string_view kApplyRequiresIdleKeptComponent{"apply_requires_idle_kept_component"};
inline constexpr std::string_view kApplyRequiresInactiveComponent{"apply_requires_inactive_component"};
inline constexpr std::string_view kApplyStatusNotFound{"apply_status_not_found"};
inline constexpr std::string_view kApplyStatusUnavailable{"apply_status_unavailable"};
inline constexpr std::string_view kAssessmentStale{"assessment_stale"};
inline constexpr std::string_view kAssistantAiModelAbsent{"assistant_ai_model_absent"};
inline constexpr std::string_view kAssistantAiModelComponentMissing{"assistant_ai_model_component_missing"};
inline constexpr std::string_view kAssistantAiModelNotEnabled{"assistant_ai_model_not_enabled"};
inline constexpr std::string_view kAssistantAuditInvalid{"assistant_audit_invalid"};
inline constexpr std::string_view kAssistantCallbackArgumentsInvalid{"assistant_callback_arguments_invalid"};
inline constexpr std::string_view kAssistantCallbackContextInvalid{"assistant_callback_context_invalid"};
inline constexpr std::string_view kAssistantCallbackContextStale{"assistant_callback_context_stale"};
inline constexpr std::string_view kAssistantCallbackEffectRejected{"assistant_callback_effect_rejected"};
inline constexpr std::string_view kAssistantCallbackInvalid{"assistant_callback_invalid"};
inline constexpr std::string_view kAssistantCallbackModeRejected{"assistant_callback_mode_rejected"};
inline constexpr std::string_view kAssistantCallbackOversized{"assistant_callback_oversized"};
inline constexpr std::string_view kAssistantCallbackRejected{"assistant_callback_rejected"};
inline constexpr std::string_view kAssistantCallbackTimeout{"assistant_callback_timeout"};
inline constexpr std::string_view kAssistantCallbackToolNotFound{"assistant_callback_tool_not_found"};
inline constexpr std::string_view kAssistantCallbackToolUnavailable{"assistant_callback_tool_unavailable"};
inline constexpr std::string_view kAssistantCallbackUnavailable{"assistant_callback_unavailable"};
inline constexpr std::string_view kAssistantCatalogMismatch{"assistant_catalog_mismatch"};
inline constexpr std::string_view kAssistantComponentAbsent{"assistant_component_absent"};
inline constexpr std::string_view kAssistantComponentDuplicate{"assistant_component_duplicate"};
inline constexpr std::string_view kAssistantComponentNotEnabled{"assistant_component_not_enabled"};
inline constexpr std::string_view kAssistantModeContextInvalid{"assistant_mode_context_invalid"};
inline constexpr std::string_view kAssistantModeNotFound{"assistant_mode_not_found"};
inline constexpr std::string_view kAssistantModeProjectionInvalid{"assistant_mode_projection_invalid"};
inline constexpr std::string_view kAssistantModeProjectionUnavailable{"assistant_mode_projection_unavailable"};
inline constexpr std::string_view kAssistantModelComponentUnresolved{"assistant_model_component_unresolved"};
inline constexpr std::string_view kAssistantNodeNotFound{"assistant_node_not_found"};
inline constexpr std::string_view kAssistantOwnerResponseInvalid{"assistant_owner_response_invalid"};
inline constexpr std::string_view kAssistantOwnerResponseOversized{"assistant_owner_response_oversized"};
inline constexpr std::string_view kAssistantProfileHasNoChatMode{"assistant_profile_has_no_chat_mode"};
inline constexpr std::string_view kAssistantProgramActive{"assistant_program_active"};
inline constexpr std::string_view kAssistantProjectionInvalid{"assistant_projection_invalid"};
inline constexpr std::string_view kAssistantProjectionStale{"assistant_projection_stale"};
inline constexpr std::string_view kAssistantProjectionUnavailable{"assistant_projection_unavailable"};
inline constexpr std::string_view kAssistantProviderConfigurationInvalid{"assistant_provider_configuration_invalid"};
inline constexpr std::string_view kAssistantProviderRejected{"assistant_provider_rejected"};
inline constexpr std::string_view kAssistantProviderResponseInvalid{"assistant_provider_response_invalid"};
inline constexpr std::string_view kAssistantProviderResponseOversized{"assistant_provider_response_oversized"};
inline constexpr std::string_view kAssistantProviderTimeout{"assistant_provider_timeout"};
inline constexpr std::string_view kAssistantProviderUnavailable{"assistant_provider_unavailable"};
inline constexpr std::string_view kAssistantRepeatedToolFailure{"assistant_repeated_tool_failure"};
inline constexpr std::string_view kAssistantRequestCapacityExhausted{"assistant_request_capacity_exhausted"};
inline constexpr std::string_view kAssistantRequestFailed{"assistant_request_failed"};
inline constexpr std::string_view kAssistantRequestIdConflict{"assistant_request_id_conflict"};
inline constexpr std::string_view kAssistantRequestInvalid{"assistant_request_invalid"};
inline constexpr std::string_view kAssistantRequestInvalidJson{"assistant_request_invalid_json"};
inline constexpr std::string_view kAssistantRequestNotFound{"assistant_request_not_found"};
inline constexpr std::string_view kAssistantRequestOversized{"assistant_request_oversized"};
inline constexpr std::string_view kAssistantRequestUnavailable{"assistant_request_unavailable"};
inline constexpr std::string_view kAssistantSchemaInvalid{"assistant_schema_invalid"};
inline constexpr std::string_view kAssistantSkillBodyUnavailable{"assistant_skill_body_unavailable"};
inline constexpr std::string_view kAssistantTaskFailed{"assistant_task_failed"};
inline constexpr std::string_view kAssistantTaskInvalid{"assistant_task_invalid"};
inline constexpr std::string_view kAssistantTimeout{"assistant_timeout"};
inline constexpr std::string_view kAssistantToolArgumentsInvalid{"assistant_tool_arguments_invalid"};
inline constexpr std::string_view kAssistantToolEffectRejected{"assistant_tool_effect_rejected"};
inline constexpr std::string_view kAssistantToolOutOfMode{"assistant_tool_out_of_mode"};
inline constexpr std::string_view kAssistantToolOwnerUnavailable{"assistant_tool_owner_unavailable"};
inline constexpr std::string_view kAttachActiveTcpNotHolder{"attach_active_tcp_not_holder"};
inline constexpr std::string_view kAttachActiveTcpUnavailable{"attach_active_tcp_unavailable"};
inline constexpr std::string_view kAttachHolderUnavailable{"attach_holder_unavailable"};
inline constexpr std::string_view kAuthoredSceneAdmissionReconciliationFailed{"authored_scene_admission_reconciliation_failed"};
inline constexpr std::string_view kAuthoringAdmissionProjectionInvalid{"authoring_admission_projection_invalid"};
inline constexpr std::string_view kAuthoringAdmissionProjectionUnavailable{"authoring_admission_projection_unavailable"};
inline constexpr std::string_view kAuthoringClaimInvalid{"authoring_claim_invalid"};
inline constexpr std::string_view kAuthoringForestRootCount{"authoring_forest_root_count"};
inline constexpr std::string_view kAuthoringNodeChildrenIncomplete{"authoring_node_children_incomplete"};
inline constexpr std::string_view kAuthoringNotReady{"authoring_not_ready"};
inline constexpr std::string_view kAuthoringOwnerUnavailable{"authoring_owner_unavailable"};
inline constexpr std::string_view kAuthoringParameterRequired{"authoring_parameter_required"};
inline constexpr std::string_view kAuthoringProgramInvalid{"authoring_program_invalid"};
inline constexpr std::string_view kAuthoritativeReplanValidatingFailed{"authoritative_replan_validating_failed"};
inline constexpr std::string_view kAuthoritativeValidationReplanFailed{"authoritative_validation_replan_failed"};
inline constexpr std::string_view kAutomaticGoalCancelNotSent{"automatic_goal_cancel_not_sent"};
inline constexpr std::string_view kAutomaticGoalCancelSent{"automatic_goal_cancel_sent"};
inline constexpr std::string_view kBackendDispatchRejected{"backend_dispatch_rejected"};
inline constexpr std::string_view kBbSourceNotReady{"bb_source_not_ready"};
inline constexpr std::string_view kBlackboardReadFailed{"blackboard_read_failed"};
inline constexpr std::string_view kBlackboardWriteFailed{"blackboard_write_failed"};
inline constexpr std::string_view kBoardInvalid{"board_invalid"};
inline constexpr std::string_view kBootstrapRebuild{"bootstrap_rebuild"};
inline constexpr std::string_view kBootstrapStatus{"bootstrap_status"};
inline constexpr std::string_view kCacheMiss{"cache_miss"};
inline constexpr std::string_view kCachedPlanRequestFailed{"cached_plan_request_failed"};
inline constexpr std::string_view kCameraFramesUnavailable{"camera_frames_unavailable"};
inline constexpr std::string_view kCameraInfoMissing{"camera_info_missing"};
inline constexpr std::string_view kCapabilityMissing{"capability_missing"};
inline constexpr std::string_view kCapabilityNotOffered{"capability_not_offered"};
inline constexpr std::string_view kCarriedObjectLost{"carried_object_lost"};
inline constexpr std::string_view kCarriedObjectLostSignalUnavailable{"carried_object_lost_signal_unavailable"};
inline constexpr std::string_view kCarriedObjectTcpLimitReached{"carried_object_tcp_limit_reached"};
inline constexpr std::string_view kCarrierStopUnavailable{"carrier_stop_unavailable"};
inline constexpr std::string_view kCartesianIncomplete{"cartesian_incomplete"};
inline constexpr std::string_view kCartesianModelDynamicsLimitsUnavailable{"cartesian_model_dynamics_limits_unavailable"};
inline constexpr std::string_view kCartesianNumericOptionInvalid{"cartesian_numeric_option_invalid"};
inline constexpr std::string_view kCartesianPathMovingTakeoverRefused{"cartesian_path_moving_takeover_refused"};
inline constexpr std::string_view kCartesianPathParameterInvalid{"cartesian_path_parameter_invalid"};
inline constexpr std::string_view kCartesianPathToleranceExceeded{"cartesian_path_tolerance_exceeded"};
inline constexpr std::string_view kCartesianPathTooDense{"cartesian_path_too_dense"};
inline constexpr std::string_view kCartesianRequestInvalid{"cartesian_request_invalid"};
inline constexpr std::string_view kCartesianResourceBudgetExceeded{"cartesian_resource_budget_exceeded"};
inline constexpr std::string_view kCartesianStartWaypointMismatch{"cartesian_start_waypoint_mismatch"};
inline constexpr std::string_view kCartesianTcpLinearSpeedMissing{"cartesian_tcp_linear_speed_missing"};
inline constexpr std::string_view kCartesianTrajectoryInterpolantInvalid{"cartesian_trajectory_interpolant_invalid"};
inline constexpr std::string_view kCartesianTrajectoryInterpolantJointMappingInvalid{"cartesian_trajectory_interpolant_joint_mapping_invalid"};
inline constexpr std::string_view kCartesianWaypointCorrespondenceInvalid{"cartesian_waypoint_correspondence_invalid"};
inline constexpr std::string_view kCartesianWaypointNotFinite{"cartesian_waypoint_not_finite"};
inline constexpr std::string_view kCatalogSchemaInvalidValue{"catalog_schema_invalid_value"};
inline constexpr std::string_view kCellAdmissionLivenessPublicationUnsupported{"cell_admission_liveness_publication_unsupported"};
inline constexpr std::string_view kCellAdmissionOperatorAlarmAttentionUnsupported{"cell_admission_operator_alarm_attention_unsupported"};
inline constexpr std::string_view kCellAdmissionPending{"cell_admission_pending"};
inline constexpr std::string_view kCellAdmissionRequestFailed{"cell_admission_request_failed"};
inline constexpr std::string_view kCellAdmissionResponseOversized{"cell_admission_response_oversized"};
inline constexpr std::string_view kCellCapabilityMissing{"cell_capability_missing"};
inline constexpr std::string_view kCellLatched{"cell_latched"};
inline constexpr std::string_view kCellLayoutInvalid{"cell_layout_invalid"};
inline constexpr std::string_view kCellLayoutUnavailable{"cell_layout_unavailable"};
inline constexpr std::string_view kCellMismatch{"cell_mismatch"};
inline constexpr std::string_view kClampBoundsInverted{"clamp_bounds_inverted"};
inline constexpr std::string_view kCleanupDeadlineExceeded{"cleanup_deadline_exceeded"};
inline constexpr std::string_view kClientIncidentInvalid{"client_incident_invalid"};
inline constexpr std::string_view kCollisionBodyMissing{"collision_body_missing"};
inline constexpr std::string_view kCollisionBodyNotMounted{"collision_body_not_mounted"};
inline constexpr std::string_view kCollisionDetected{"collision_detected"};
inline constexpr std::string_view kCollisionResourceCandidateSnapshotUnavailable{"collision_resource_candidate_snapshot_unavailable"};
inline constexpr std::string_view kCollisionRuleConfirmationRequired{"collision_rule_confirmation_required"};
inline constexpr std::string_view kCollisionRuleIdDuplicate{"collision_rule_id_duplicate"};
inline constexpr std::string_view kCollisionRuleIdInvalid{"collision_rule_id_invalid"};
inline constexpr std::string_view kCollisionRuleSelectionInvalid{"collision_rule_selection_invalid"};
inline constexpr std::string_view kCollisionRuleSelectionUnresolved{"collision_rule_selection_unresolved"};
inline constexpr std::string_view kCollisionRuleSpringSliderUnresolved{"collision_rule_spring_slider_unresolved"};
inline constexpr std::string_view kCollisionRuleValueInvalid{"collision_rule_value_invalid"};
inline constexpr std::string_view kCollisionRulesBoundExceeded{"collision_rules_bound_exceeded"};
inline constexpr std::string_view kCollisionValidationCancelled{"collision_validation_cancelled"};
inline constexpr std::string_view kCollisionValidationSerialFallbackException{"collision_validation_serial_fallback_exception"};
inline constexpr std::string_view kCollisionValidationWorkerException{"collision_validation_worker_exception"};
inline constexpr std::string_view kCommandCursorOutOfRange{"command_cursor_out_of_range"};
inline constexpr std::string_view kCommandEstimateAttachRejected{"command_estimate_attach_rejected"};
inline constexpr std::string_view kCommandNotAllowed{"command_not_allowed"};
inline constexpr std::string_view kCommandTargetMissing{"command_target_missing"};
inline constexpr std::string_view kCompletionPublicationOwnerChanged{"completion_publication_owner_changed"};
inline constexpr std::string_view kComponentActionInProgress{"component_action_in_progress"};
inline constexpr std::string_view kComponentActionInterruptedByStop{"component_action_interrupted_by_stop"};
inline constexpr std::string_view kComponentActionOutcomeUnknown{"component_action_outcome_unknown"};
inline constexpr std::string_view kComponentActionRefused{"component_action_refused"};
inline constexpr std::string_view kComponentActionResultNotObserved{"component_action_result_not_observed"};
inline constexpr std::string_view kComponentActionUnsupported{"component_action_unsupported"};
inline constexpr std::string_view kComponentAdapterInvalid{"component_adapter_invalid"};
inline constexpr std::string_view kComponentAdapterLoadFailed{"component_adapter_load_failed"};
inline constexpr std::string_view kComponentAdapterUnknown{"component_adapter_unknown"};
inline constexpr std::string_view kComponentAttachmentInvalid{"component_attachment_invalid"};
inline constexpr std::string_view kComponentAttachments{"component_attachments"};
inline constexpr std::string_view kComponentDefaultTcpRequired{"component_default_tcp_required"};
inline constexpr std::string_view kComponentDefaultTcpUnknown{"component_default_tcp_unknown"};
inline constexpr std::string_view kComponentDriverRestartFailed{"component_driver_restart_failed"};
inline constexpr std::string_view kComponentDriverRestarted{"component_driver_restarted"};
inline constexpr std::string_view kComponentEnabled{"component_enabled"};
inline constexpr std::string_view kComponentFault{"component_fault"};
inline constexpr std::string_view kComponentFolderExists{"component_folder_exists"};
inline constexpr std::string_view kComponentFrameLookupInvalid{"component_frame_lookup_invalid"};
inline constexpr std::string_view kComponentFrameLookupStale{"component_frame_lookup_stale"};
inline constexpr std::string_view kComponentGeneratedMissing{"component_generated_missing"};
inline constexpr std::string_view kComponentGroupActionEnded{"component_group_action_ended"};
inline constexpr std::string_view kComponentGroupUnknown{"component_group_unknown"};
inline constexpr std::string_view kComponentInstanceGraphUnsettled{"component_instance_graph_unsettled"};
inline constexpr std::string_view kComponentJointCountMismatch{"component_joint_count_mismatch"};
inline constexpr std::string_view kComponentJointInvalid{"component_joint_invalid"};
inline constexpr std::string_view kComponentLaneInvalid{"component_lane_invalid"};
inline constexpr std::string_view kComponentLaneRequired{"component_lane_required"};
inline constexpr std::string_view kComponentLaneUnexpected{"component_lane_unexpected"};
inline constexpr std::string_view kComponentLaneUnknown{"component_lane_unknown"};
inline constexpr std::string_view kComponentLaunchNotSettled{"component_launch_not_settled"};
inline constexpr std::string_view kComponentLifecycle{"component_lifecycle"};
inline constexpr std::string_view kComponentLifecycleDeadlineExpired{"component_lifecycle_deadline_expired"};
inline constexpr std::string_view kComponentLimitExceeded{"component_limit_exceeded"};
inline constexpr std::string_view kComponentManifestInvalid{"component_manifest_invalid"};
inline constexpr std::string_view kComponentMeshUnresolved{"component_mesh_unresolved"};
inline constexpr std::string_view kComponentModelUnavailable{"component_model_unavailable"};
inline constexpr std::string_view kComponentModelUnreadable{"component_model_unreadable"};
inline constexpr std::string_view kComponentNotEnabled{"component_not_enabled"};
inline constexpr std::string_view kComponentNotFound{"component_not_found"};
inline constexpr std::string_view kComponentNotPrepared{"component_not_prepared"};
inline constexpr std::string_view kComponentNotReady{"component_not_ready"};
inline constexpr std::string_view kComponentNotRegistered{"component_not_registered"};
inline constexpr std::string_view kComponentOwnerFailed{"component_owner_failed"};
inline constexpr std::string_view kComponentOwnerStalled{"component_owner_stalled"};
inline constexpr std::string_view kComponentPackageConflict{"component_package_conflict"};
inline constexpr std::string_view kComponentProcessKilled{"component_process_killed"};
inline constexpr std::string_view kComponentProcessStartFailed{"component_process_start_failed"};
inline constexpr std::string_view kComponentProcessStopFailed{"component_process_stop_failed"};
inline constexpr std::string_view kComponentQuiesceNotDrained{"component_quiesce_not_drained"};
inline constexpr std::string_view kComponentRebootTimeout{"component_reboot_timeout"};
inline constexpr std::string_view kComponentRebooting{"component_rebooting"};
inline constexpr std::string_view kComponentRecoveryConfirmationChanged{"component_recovery_confirmation_changed"};
inline constexpr std::string_view kComponentReferenceMissing{"component_reference_missing"};
inline constexpr std::string_view kComponentRegistrationStale{"component_registration_stale"};
inline constexpr std::string_view kComponentRoleUnknownLink{"component_role_unknown_link"};
inline constexpr std::string_view kComponentRouteUnavailable{"component_route_unavailable"};
inline constexpr std::string_view kComponentRuntimeScaleMismatch{"component_runtime_scale_mismatch"};
inline constexpr std::string_view kComponentScenarioMismatch{"component_scenario_mismatch"};
inline constexpr std::string_view kComponentStateUnknown{"component_state_unknown"};
inline constexpr std::string_view kComponentStreamAbsent{"component_stream_absent"};
inline constexpr std::string_view kComponentStreamDeclarationInvalid{"component_stream_declaration_invalid"};
inline constexpr std::string_view kComponentStreamOverrideInvalid{"component_stream_override_invalid"};
inline constexpr std::string_view kComponentStreamStale{"component_stream_stale"};
inline constexpr std::string_view kComponentUnhealthy{"component_unhealthy"};
inline constexpr std::string_view kComposerAppliedProgramValidationFailed{"composer_applied_program_validation_failed"};
inline constexpr std::string_view kComposerAuthoringChildCapacityExceeded{"composer_authoring_child_capacity_exceeded"};
inline constexpr std::string_view kComposerAuthoringClaimInvalid{"composer_authoring_claim_invalid"};
inline constexpr std::string_view kComposerAuthoringClaimTransferInvalid{"composer_authoring_claim_transfer_invalid"};
inline constexpr std::string_view kComposerAuthoringClaimUncertain{"composer_authoring_claim_uncertain"};
inline constexpr std::string_view kComposerAuthoringDraftIncomplete{"composer_authoring_draft_incomplete"};
inline constexpr std::string_view kComposerAuthoringFieldInvalid{"composer_authoring_field_invalid"};
inline constexpr std::string_view kComposerAuthoringForestCycleInvalid{"composer_authoring_forest_cycle_invalid"};
inline constexpr std::string_view kComposerAuthoringForestDepthExceeded{"composer_authoring_forest_depth_exceeded"};
inline constexpr std::string_view kComposerAuthoringForestInvalid{"composer_authoring_forest_invalid"};
inline constexpr std::string_view kComposerAuthoringForestSizeExceeded{"composer_authoring_forest_size_exceeded"};
inline constexpr std::string_view kComposerAuthoringMutationUnsupported{"composer_authoring_mutation_unsupported"};
inline constexpr std::string_view kComposerAuthoringNodeDuplicate{"composer_authoring_node_duplicate"};
inline constexpr std::string_view kComposerAuthoringNodeShapeInvalid{"composer_authoring_node_shape_invalid"};
inline constexpr std::string_view kComposerAuthoringNodeUnknown{"composer_authoring_node_unknown"};
inline constexpr std::string_view kComposerAuthoringOutcomeInvalid{"composer_authoring_outcome_invalid"};
inline constexpr std::string_view kComposerAuthoringParameterUnknown{"composer_authoring_parameter_unknown"};
inline constexpr std::string_view kComposerAuthoringPositionsInvalid{"composer_authoring_positions_invalid"};
inline constexpr std::string_view kComposerAuthoringRecoveryBlocked{"composer_authoring_recovery_blocked"};
inline constexpr std::string_view kComposerAuthoringReleaseUncertain{"composer_authoring_release_uncertain"};
inline constexpr std::string_view kComposerAuthoringValuePathInvalid{"composer_authoring_value_path_invalid"};
inline constexpr std::string_view kComposerDraftCatalogInvalid{"composer_draft_catalog_invalid"};
inline constexpr std::string_view kComposerDraftDiscardConfirmationRequired{"composer_draft_discard_confirmation_required"};
inline constexpr std::string_view kComposerDraftIdInvalid{"composer_draft_id_invalid"};
inline constexpr std::string_view kComposerDraftIdStale{"composer_draft_id_stale"};
inline constexpr std::string_view kComposerDraftInvalid{"composer_draft_invalid"};
inline constexpr std::string_view kComposerDraftRevisionExhausted{"composer_draft_revision_exhausted"};
inline constexpr std::string_view kComposerDraftRevisionInvalid{"composer_draft_revision_invalid"};
inline constexpr std::string_view kComposerDraftRevisionStale{"composer_draft_revision_stale"};
inline constexpr std::string_view kComposerDraftToolUnsupported{"composer_draft_tool_unsupported"};
inline constexpr std::string_view kComposerDraftUnavailable{"composer_draft_unavailable"};
inline constexpr std::string_view kComposerDraftValidationFailed{"composer_draft_validation_failed"};
inline constexpr std::string_view kComposerInternalFailure{"composer_internal_failure"};
inline constexpr std::string_view kComposerRequestBodyOversized{"composer_request_body_oversized"};
inline constexpr std::string_view kComposerRetainedDraftInvalid{"composer_retained_draft_invalid"};
inline constexpr std::string_view kComposerSavedPathUnavailable{"composer_saved_path_unavailable"};
inline constexpr std::string_view kComposerSavedProgramUnavailable{"composer_saved_program_unavailable"};
inline constexpr std::string_view kComposerSettingsFileUnreadable{"composer_settings_file_unreadable"};
inline constexpr std::string_view kComposerSettingsLocationUnconfigured{"composer_settings_location_unconfigured"};
inline constexpr std::string_view kComposerSettingsNotDamaged{"composer_settings_not_damaged"};
inline constexpr std::string_view kComposerSettingsPersistenceFailed{"composer_settings_persistence_failed"};
inline constexpr std::string_view kComposerSettingsProfileLimit{"composer_settings_profile_limit"};
inline constexpr std::string_view kComposerSettingsProfileNameInvalid{"composer_settings_profile_name_invalid"};
inline constexpr std::string_view kComposerSettingsProfileNotFound{"composer_settings_profile_not_found"};
inline constexpr std::string_view kComposerSettingsRevisionStale{"composer_settings_revision_stale"};
inline constexpr std::string_view kComposerWorkspaceDomainIdentityChanged{"composer_workspace_domain_identity_changed"};
inline constexpr std::string_view kComposerWorkspaceFailedClosed{"composer_workspace_failed_closed"};
inline constexpr std::string_view kComposerWorkspaceInstallContractInvalid{"composer_workspace_install_contract_invalid"};
inline constexpr std::string_view kComposerWorkspaceInstallFailed{"composer_workspace_install_failed"};
inline constexpr std::string_view kComposerWorkspaceInstallScopeInvalid{"composer_workspace_install_scope_invalid"};
inline constexpr std::string_view kComposerWorkspaceProjectInvalid{"composer_workspace_project_invalid"};
inline constexpr std::string_view kComposerWorkspaceRevisionExhausted{"composer_workspace_revision_exhausted"};
inline constexpr std::string_view kComposerWorkspaceSnapshotBusy{"composer_workspace_snapshot_busy"};
inline constexpr std::string_view kComposerWorkspaceStale{"composer_workspace_stale"};
inline constexpr std::string_view kConfidenceBelowMin{"confidence_below_min"};
inline constexpr std::string_view kConfigurationApplyOldClaimsChanged{"configuration_apply_old_claims_changed"};
inline constexpr std::string_view kConfigurationApplyOldDomainUnavailable{"configuration_apply_old_domain_unavailable"};
inline constexpr std::string_view kConfigurationApplyOldFenceHeld{"configuration_apply_old_fence_held"};
inline constexpr std::string_view kConfigurationApplyOldFenceUnsettled{"configuration_apply_old_fence_unsettled"};
inline constexpr std::string_view kConfigurationApplyOriginalClaimUnavailable{"configuration_apply_original_claim_unavailable"};
inline constexpr std::string_view kConfigurationFenceRequestConflict{"configuration_fence_request_conflict"};
inline constexpr std::string_view kConfigurationMismatch{"configuration_mismatch"};
inline constexpr std::string_view kConfigurationPreservationFailed{"configuration_preservation_failed"};
inline constexpr std::string_view kConfigurationSettlementFailed{"configuration_settlement_failed"};
inline constexpr std::string_view kConfiguredRobotMeasuredStateUnavailable{"configured_robot_measured_state_unavailable"};
inline constexpr std::string_view kConfirmationRequired{"confirmation_required"};
inline constexpr std::string_view kConfirmationStale{"confirmation_stale"};
inline constexpr std::string_view kConflictingActiveProjection{"conflicting_active_projection"};
inline constexpr std::string_view kContactBeforeTerminalWindow{"contact_before_terminal_window"};
inline constexpr std::string_view kContactCompressionStepExceeded{"contact_compression_step_exceeded"};
inline constexpr std::string_view kContactPenetrationExceeded{"contact_penetration_exceeded"};
inline constexpr std::string_view kContactReleaseEnteringStateIdentityMismatch{"contact_release_entering_state_identity_mismatch"};
inline constexpr std::string_view kContactReleaseEnteringStateInvalid{"contact_release_entering_state_invalid"};
inline constexpr std::string_view kContactReleaseFinalSampleMissing{"contact_release_final_sample_missing"};
inline constexpr std::string_view kContactReleaseInitialSampleMissing{"contact_release_initial_sample_missing"};
inline constexpr std::string_view kContactReleaseStateMissingInitialDepth{"contact_release_state_missing_initial_depth"};
inline constexpr std::string_view kContactReleaseSummaryIdentityMismatch{"contact_release_summary_identity_mismatch"};
inline constexpr std::string_view kContactReleaseViolationPolicyIndexInvalid{"contact_release_violation_policy_index_invalid"};
inline constexpr std::string_view kContactReleaseViolationRecordMissing{"contact_release_violation_record_missing"};
inline constexpr std::string_view kContactRulePairBoundExceeded{"contact_rule_pair_bound_exceeded"};
inline constexpr std::string_view kContactRuleSummaryIdentityMismatch{"contact_rule_summary_identity_mismatch"};
inline constexpr std::string_view kContactRuleViolation{"contact_rule_violation"};
inline constexpr std::string_view kContainerConfigurationRequired{"container_configuration_required"};
inline constexpr std::string_view kContainerIdentityMismatch{"container_identity_mismatch"};
inline constexpr std::string_view kControlEpochChanged{"control_epoch_changed"};
inline constexpr std::string_view kControlFreshnessExpired{"control_freshness_expired"};
inline constexpr std::string_view kControlFreshnessInvalid{"control_freshness_invalid"};
inline constexpr std::string_view kControlLinkClosed{"control_link_closed"};
inline constexpr std::string_view kControlMonotonicClockInvalid{"control_monotonic_clock_invalid"};
inline constexpr std::string_view kControlProjectionStale{"control_projection_stale"};
inline constexpr std::string_view kControlProjectionSynchronizing{"control_projection_synchronizing"};
inline constexpr std::string_view kControlSessionOrdinaryCommandPending{"control_session_ordinary_command_pending"};
inline constexpr std::string_view kControlSessionRuntimeScalePending{"control_session_runtime_scale_pending"};
inline constexpr std::string_view kControlledHardStopNotInstalled{"controlled_hard_stop_not_installed"};
inline constexpr std::string_view kControlledHardStopRejected{"controlled_hard_stop_rejected"};
inline constexpr std::string_view kControllerBindingLost{"controller_binding_lost"};
inline constexpr std::string_view kControllerBindingRejected{"controller_binding_rejected"};
inline constexpr std::string_view kControllerCancelTimeout{"controller_cancel_timeout"};
inline constexpr std::string_view kControllerCycleLate{"controller_cycle_late"};
inline constexpr std::string_view kControllerFeedbackTimeout{"controller_feedback_timeout"};
inline constexpr std::string_view kControllerGoalDispatchFailed{"controller_goal_dispatch_failed"};
inline constexpr std::string_view kControllerGoalRejected{"controller_goal_rejected"};
inline constexpr std::string_view kControllerGoalResponseTimeout{"controller_goal_response_timeout"};
inline constexpr std::string_view kControllerManagerUnavailable{"controller_manager_unavailable"};
inline constexpr std::string_view kControllerResultFailed{"controller_result_failed"};
inline constexpr std::string_view kControllersStoppedAfterEstop{"controllers_stopped_after_estop"};
inline constexpr std::string_view kCovarianceExceeded{"covariance_exceeded"};
inline constexpr std::string_view kCriticalProgressSequenceRegressed{"critical_progress_sequence_regressed"};
inline constexpr std::string_view kCriticalProgressStale{"critical_progress_stale"};
inline constexpr std::string_view kCurrentRouteMissing{"current_route_missing"};
inline constexpr std::string_view kCurrentRouteReadFailed{"current_route_read_failed"};
inline constexpr std::string_view kCurrentRouteUnqualified{"current_route_unqualified"};
inline constexpr std::string_view kCustomTcpContactBodyUnknown{"custom_tcp_contact_body_unknown"};
inline constexpr std::string_view kCustomTcpNameCollision{"custom_tcp_name_collision"};
inline constexpr std::string_view kCustomTcpParentUnknown{"custom_tcp_parent_unknown"};
inline constexpr std::string_view kCycleRecoveryActionRejected{"cycle_recovery_action_rejected"};
inline constexpr std::string_view kCycleRecoveryOfferStale{"cycle_recovery_offer_stale"};
inline constexpr std::string_view kDataExchangeAdapterError{"data_exchange_adapter_error"};
inline constexpr std::string_view kDataExchangeComponentBusy{"data_exchange_component_busy"};
inline constexpr std::string_view kDataExchangeDescriptionIncompatible{"data_exchange_description_incompatible"};
inline constexpr std::string_view kDataExchangeFailed{"data_exchange_failed"};
inline constexpr std::string_view kDataExchangeGoalRejected{"data_exchange_goal_rejected"};
inline constexpr std::string_view kDataExchangePeerLost{"data_exchange_peer_lost"};
inline constexpr std::string_view kDataExchangeResultInvalid{"data_exchange_result_invalid"};
inline constexpr std::string_view kDataExchangeServerConflict{"data_exchange_server_conflict"};
inline constexpr std::string_view kDecelerationTimeNotLargerThanHandoff{"deceleration_time_not_larger_than_handoff"};
inline constexpr std::string_view kDefaultTcpUnavailable{"default_tcp_unavailable"};
inline constexpr std::string_view kDefaultTcpUnknown{"default_tcp_unknown"};
inline constexpr std::string_view kDeploymentAppliedChanged{"deployment_applied_changed"};
inline constexpr std::string_view kDeploymentAppliedProjectionMismatch{"deployment_applied_projection_mismatch"};
inline constexpr std::string_view kDeploymentAppliedUnavailable{"deployment_applied_unavailable"};
inline constexpr std::string_view kDeploymentApplyNothingToApply{"deployment_apply_nothing_to_apply"};
inline constexpr std::string_view kDeploymentArtifactChanged{"deployment_artifact_changed"};
inline constexpr std::string_view kDeploymentArtifactInvalid{"deployment_artifact_invalid"};
inline constexpr std::string_view kDeploymentArtifactNotFound{"deployment_artifact_not_found"};
inline constexpr std::string_view kDeploymentArtifactPathInvalid{"deployment_artifact_path_invalid"};
inline constexpr std::string_view kDeploymentArtifactPermissionDenied{"deployment_artifact_permission_denied"};
inline constexpr std::string_view kDeploymentArtifactReadFailed{"deployment_artifact_read_failed"};
inline constexpr std::string_view kDeploymentArtifactRootsUnavailable{"deployment_artifact_roots_unavailable"};
inline constexpr std::string_view kDeploymentArtifactSuffixInvalid{"deployment_artifact_suffix_invalid"};
inline constexpr std::string_view kDeploymentAttachedObjectsOverCeiling{"deployment_attached_objects_over_ceiling"};
inline constexpr std::string_view kDeploymentCandidateCellMismatch{"deployment_candidate_cell_mismatch"};
inline constexpr std::string_view kDeploymentCandidateCurrentChanged{"deployment_candidate_current_changed"};
inline constexpr std::string_view kDeploymentCandidateManagerStateChanged{"deployment_candidate_manager_state_changed"};
inline constexpr std::string_view kDeploymentCandidatePreviewMismatch{"deployment_candidate_preview_mismatch"};
inline constexpr std::string_view kDeploymentCandidateReceiptMismatch{"deployment_candidate_receipt_mismatch"};
inline constexpr std::string_view kDeploymentCandidateReceiptStale{"deployment_candidate_receipt_stale"};
inline constexpr std::string_view kDeploymentCandidateReceiptUnknown{"deployment_candidate_receipt_unknown"};
inline constexpr std::string_view kDeploymentCandidateRejected{"deployment_candidate_rejected"};
inline constexpr std::string_view kDeploymentCandidateSourceChanged{"deployment_candidate_source_changed"};
inline constexpr std::string_view kDeploymentCandidateUnavailable{"deployment_candidate_unavailable"};
inline constexpr std::string_view kDeploymentCompilerResponseInvalid{"deployment_compiler_response_invalid"};
inline constexpr std::string_view kDeploymentCompilerUnavailable{"deployment_compiler_unavailable"};
inline constexpr std::string_view kDeploymentComponentAdditionUnavailable{"deployment_component_addition_unavailable"};
inline constexpr std::string_view kDeploymentControlledStopInvalid{"deployment_controlled_stop_invalid"};
inline constexpr std::string_view kDeploymentControlledStopScopeMismatch{"deployment_controlled_stop_scope_mismatch"};
inline constexpr std::string_view kDeploymentControlledStopUnavailable{"deployment_controlled_stop_unavailable"};
inline constexpr std::string_view kDeploymentDiscardConfirmationRequired{"deployment_discard_confirmation_required"};
inline constexpr std::string_view kDeploymentDraftInvalid{"deployment_draft_invalid"};
inline constexpr std::string_view kDeploymentDraftOperationInvalid{"deployment_draft_operation_invalid"};
inline constexpr std::string_view kDeploymentDraftOversized{"deployment_draft_oversized"};
inline constexpr std::string_view kDeploymentDraftPathInvalid{"deployment_draft_path_invalid"};
inline constexpr std::string_view kDeploymentDraftStale{"deployment_draft_stale"};
inline constexpr std::string_view kDeploymentDraftUnavailable{"deployment_draft_unavailable"};
inline constexpr std::string_view kDeploymentFrameCollision{"deployment_frame_collision"};
inline constexpr std::string_view kDeploymentMemberMissing{"deployment_member_missing"};
inline constexpr std::string_view kDeploymentMemberOwnerInactive{"deployment_member_owner_inactive"};
inline constexpr std::string_view kDeploymentMemberOwnerMissing{"deployment_member_owner_missing"};
inline constexpr std::string_view kDeploymentMemberRoleRepeated{"deployment_member_role_repeated"};
inline constexpr std::string_view kDeploymentMemberRoleUnknown{"deployment_member_role_unknown"};
inline constexpr std::string_view kDeploymentMotionTargetLimitInvalid{"deployment_motion_target_limit_invalid"};
inline constexpr std::string_view kDeploymentMotionTargetLimitScopeMismatch{"deployment_motion_target_limit_scope_mismatch"};
inline constexpr std::string_view kDeploymentMotionTargetLimitUnavailable{"deployment_motion_target_limit_unavailable"};
inline constexpr std::string_view kDeploymentPoseSourcesOverCeiling{"deployment_pose_sources_over_ceiling"};
inline constexpr std::string_view kDeploymentRetainedDraftInvalid{"deployment_retained_draft_invalid"};
inline constexpr std::string_view kDeploymentRobotControllerPartWithoutRobotController{"deployment_robot_controller_part_without_robot_controller"};
inline constexpr std::string_view kDeploymentSavedPathUnavailable{"deployment_saved_path_unavailable"};
inline constexpr std::string_view kDeploymentSavedUnavailable{"deployment_saved_unavailable"};
inline constexpr std::string_view kDeploymentSignalMemberInactive{"deployment_signal_member_inactive"};
inline constexpr std::string_view kDeploymentToolReplacementInvalid{"deployment_tool_replacement_invalid"};
inline constexpr std::string_view kDeploymentToolUnmounted{"deployment_tool_unmounted"};
inline constexpr std::string_view kDetectionNotFound{"detection_not_found"};
inline constexpr std::string_view kDirectControlPrimaryTargetAmbiguous{"direct_control_primary_target_ambiguous"};
inline constexpr std::string_view kDirectControlPrimaryTargetMissing{"direct_control_primary_target_missing"};
inline constexpr std::string_view kDiskSpaceBelowFloor{"disk_space_below_floor"};
inline constexpr std::string_view kDivisionByZero{"division_by_zero"};
inline constexpr std::string_view kDraftArgumentsInvalid{"draft_arguments_invalid"};
inline constexpr std::string_view kDraftAuthoringMacroUnknown{"draft_authoring_macro_unknown"};
inline constexpr std::string_view kDraftCandidateResponseTooLarge{"draft_candidate_response_too_large"};
inline constexpr std::string_view kDraftDeclarationConflict{"draft_declaration_conflict"};
inline constexpr std::string_view kDraftDeclarationDuplicate{"draft_declaration_duplicate"};
inline constexpr std::string_view kDraftDeclarationNotFound{"draft_declaration_not_found"};
inline constexpr std::string_view kDraftInsertIndexInvalid{"draft_insert_index_invalid"};
inline constexpr std::string_view kDraftInsertPositionInvalid{"draft_insert_position_invalid"};
inline constexpr std::string_view kDraftNodeDuplicate{"draft_node_duplicate"};
inline constexpr std::string_view kDraftNodeExists{"draft_node_exists"};
inline constexpr std::string_view kDraftNodeKindStale{"draft_node_kind_stale"};
inline constexpr std::string_view kDraftNodeKindUnknown{"draft_node_kind_unknown"};
inline constexpr std::string_view kDraftNodeNotFound{"draft_node_not_found"};
inline constexpr std::string_view kDraftNodeParametersIncompatible{"draft_node_parameters_incompatible"};
inline constexpr std::string_view kDraftPoseIntentInvalid{"draft_pose_intent_invalid"};
inline constexpr std::string_view kDraftPoseInvalid{"draft_pose_invalid"};
inline constexpr std::string_view kDraftPoseReferenceInvalid{"draft_pose_reference_invalid"};
inline constexpr std::string_view kDraftPoseReferenceUnavailable{"draft_pose_reference_unavailable"};
inline constexpr std::string_view kDraftSceneResourceDuplicate{"draft_scene_resource_duplicate"};
inline constexpr std::string_view kDraftSceneResourceExists{"draft_scene_resource_exists"};
inline constexpr std::string_view kDraftSceneResourceNotFound{"draft_scene_resource_not_found"};
inline constexpr std::string_view kDraftTreeCycleInvalid{"draft_tree_cycle_invalid"};
inline constexpr std::string_view kDraftWrapIntentInvalid{"draft_wrap_intent_invalid"};
inline constexpr std::string_view kDrainStuck{"drain_stuck"};
inline constexpr std::string_view kDuplicateComponentInstance{"duplicate_component_instance"};
inline constexpr std::string_view kDuplicateContactRulePair{"duplicate_contact_rule_pair"};
inline constexpr std::string_view kDynamicStartContactQueryInconclusive{"dynamic_start_contact_query_inconclusive"};
inline constexpr std::string_view kEditedOutsideManyforge{"edited_outside_manyforge"};
inline constexpr std::string_view kEmittedTrajectorySampleInvalid{"emitted_trajectory_sample_invalid"};
inline constexpr std::string_view kEmittedTrajectoryShapeInvalid{"emitted_trajectory_shape_invalid"};
inline constexpr std::string_view kEmptyTrajectory{"empty_trajectory"};
inline constexpr std::string_view kEndEffectorTcpUnavailable{"end_effector_tcp_unavailable"};
inline constexpr std::string_view kEngineLinkCapacityExceeded{"engine_link_capacity_exceeded"};
inline constexpr std::string_view kEvaluationStepLimit{"evaluation_step_limit"};
inline constexpr std::string_view kEventSubscriberException{"event_subscriber_exception"};
inline constexpr std::string_view kExecuteControlUnavailable{"execute_control_unavailable"};
inline constexpr std::string_view kExecutingTransitionRejected{"executing_transition_rejected"};
inline constexpr std::string_view kExecutionAborted{"execution_aborted"};
inline constexpr std::string_view kExecutionAdmissionLost{"execution_admission_lost"};
inline constexpr std::string_view kExecutionAdmissionRejected{"execution_admission_rejected"};
inline constexpr std::string_view kExecutionAssistantTurnInProgress{"execution_assistant_turn_in_progress"};
inline constexpr std::string_view kExecutionBackendFailed{"execution_backend_failed"};
inline constexpr std::string_view kExecutionBackendStatusErrorInvalid{"execution_backend_status_error_invalid"};
inline constexpr std::string_view kExecutionBackendStatusIdentityInvalid{"execution_backend_status_identity_invalid"};
inline constexpr std::string_view kExecutionBackendStatusShapeInvalid{"execution_backend_status_shape_invalid"};
inline constexpr std::string_view kExecutionBackendStatusStateInvalid{"execution_backend_status_state_invalid"};
inline constexpr std::string_view kExecutionChanged{"execution_changed"};
inline constexpr std::string_view kExecutionCommandAcceptFailed{"execution_command_accept_failed"};
inline constexpr std::string_view kExecutionCommandInvalid{"execution_command_invalid"};
inline constexpr std::string_view kExecutionCommandLaneBusy{"execution_command_lane_busy"};
inline constexpr std::string_view kExecutionCommandOversized{"execution_command_oversized"};
inline constexpr std::string_view kExecutionCommandRejected{"execution_command_rejected"};
inline constexpr std::string_view kExecutionCommandResponseInvalid{"execution_command_response_invalid"};
inline constexpr std::string_view kExecutionCommandResponseOversized{"execution_command_response_oversized"};
inline constexpr std::string_view kExecutionCommandTransportFailure{"execution_command_transport_failure"};
inline constexpr std::string_view kExecutionComponentCommandUnsupported{"execution_component_command_unsupported"};
inline constexpr std::string_view kExecutionControlCommandInProgress{"execution_control_command_in_progress"};
inline constexpr std::string_view kExecutionControlCommandUnsupported{"execution_control_command_unsupported"};
inline constexpr std::string_view kExecutionControlDeliveryUncertain{"execution_control_delivery_uncertain"};
inline constexpr std::string_view kExecutionControlIngressBusy{"execution_control_ingress_busy"};
inline constexpr std::string_view kExecutionControlPayloadInvalid{"execution_control_payload_invalid"};
inline constexpr std::string_view kExecutionControlProjectionInvalid{"execution_control_projection_invalid"};
inline constexpr std::string_view kExecutionCriticalFault{"execution_critical_fault"};
inline constexpr std::string_view kExecutionDeploymentDraftUnapplied{"execution_deployment_draft_unapplied"};
inline constexpr std::string_view kExecutionEffectUncertain{"execution_effect_uncertain"};
inline constexpr std::string_view kExecutionEventMirrorBehind{"execution_event_mirror_behind"};
inline constexpr std::string_view kExecutionEventMirrorUnavailable{"execution_event_mirror_unavailable"};
inline constexpr std::string_view kExecutionEventStreamDead{"execution_event_stream_dead"};
inline constexpr std::string_view kExecutionEventStreamFailed{"execution_event_stream_failed"};
inline constexpr std::string_view kExecutionEventStreamInvalid{"execution_event_stream_invalid"};
inline constexpr std::string_view kExecutionEventSubscribersFull{"execution_event_subscribers_full"};
inline constexpr std::string_view kExecutionEventSubscriptionInvalid{"execution_event_subscription_invalid"};
inline constexpr std::string_view kExecutionFrameTransformUnavailable{"execution_frame_transform_unavailable"};
inline constexpr std::string_view kExecutionHostConditionEnded{"execution_host_condition_ended"};
inline constexpr std::string_view kExecutionHostExited{"execution_host_exited"};
inline constexpr std::string_view kExecutionHostIncompatible{"execution_host_incompatible"};
inline constexpr std::string_view kExecutionHostInternalFault{"execution_host_internal_fault"};
inline constexpr std::string_view kExecutionHostLate{"execution_host_late"};
inline constexpr std::string_view kExecutionHostPlannedStopOverrun{"execution_host_planned_stop_overrun"};
inline constexpr std::string_view kExecutionHostScalePreparationInvalid{"execution_host_scale_preparation_invalid"};
inline constexpr std::string_view kExecutionHostShutdownStepIncomplete{"execution_host_shutdown_step_incomplete"};
inline constexpr std::string_view kExecutionIdentityProjectionInvalid{"execution_identity_projection_invalid"};
inline constexpr std::string_view kExecutionIoOutputLaneBusy{"execution_io_output_lane_busy"};
inline constexpr std::string_view kExecutionNotInFlight{"execution_not_in_flight"};
inline constexpr std::string_view kExecutionObservationCancelled{"execution_observation_cancelled"};
inline constexpr std::string_view kExecutionObservationCommandUnsupported{"execution_observation_command_unsupported"};
inline constexpr std::string_view kExecutionObservationCursorInvalid{"execution_observation_cursor_invalid"};
inline constexpr std::string_view kExecutionObservationProjectionInvalid{"execution_observation_projection_invalid"};
inline constexpr std::string_view kExecutionOperationContextAmbiguous{"execution_operation_context_ambiguous"};
inline constexpr std::string_view kExecutionOperationContextUnavailable{"execution_operation_context_unavailable"};
inline constexpr std::string_view kExecutionOperationObservationChanged{"execution_operation_observation_changed"};
inline constexpr std::string_view kExecutionOperationPathInvalid{"execution_operation_path_invalid"};
inline constexpr std::string_view kExecutionOperationTargetUnavailable{"execution_operation_target_unavailable"};
inline constexpr std::string_view kExecutionOrdinaryCommandUnsupported{"execution_ordinary_command_unsupported"};
inline constexpr std::string_view kExecutionOwnerConnectionLost{"execution_owner_connection_lost"};
inline constexpr std::string_view kExecutionOwnerNotReady{"execution_owner_not_ready"};
inline constexpr std::string_view kExecutionOwnerUnavailable{"execution_owner_unavailable"};
inline constexpr std::string_view kExecutionPlanningJobsBusy{"execution_planning_jobs_busy"};
inline constexpr std::string_view kExecutionProgramDraftUnapplied{"execution_program_draft_unapplied"};
inline constexpr std::string_view kExecutionProgressGenerationUnavailable{"execution_progress_generation_unavailable"};
inline constexpr std::string_view kExecutionRejected{"execution_rejected"};
inline constexpr std::string_view kExecutionRequestAttributionInvalid{"execution_request_attribution_invalid"};
inline constexpr std::string_view kExecutionRuntimeScaleLaneBusy{"execution_runtime_scale_lane_busy"};
inline constexpr std::string_view kExecutionSceneReadLaneBusy{"execution_scene_read_lane_busy"};
inline constexpr std::string_view kExecutionSubmissionLaneBusy{"execution_submission_lane_busy"};
inline constexpr std::string_view kExecutionTargetBindingUnavailable{"execution_target_binding_unavailable"};
inline constexpr std::string_view kExecutionTargetFrameStateUnavailable{"execution_target_frame_state_unavailable"};
inline constexpr std::string_view kExecutionTargetFrameUnavailable{"execution_target_frame_unavailable"};
inline constexpr std::string_view kExecutionTargetObservationUnavailable{"execution_target_observation_unavailable"};
inline constexpr std::string_view kExecutionTargetUnavailable{"execution_target_unavailable"};
inline constexpr std::string_view kExecutionTargetsProjectionInvalid{"execution_targets_projection_invalid"};
inline constexpr std::string_view kExecutionTimeout{"execution_timeout"};
inline constexpr std::string_view kExpressionCheckExclusionInvalid{"expression_check_exclusion_invalid"};
inline constexpr std::string_view kExpressionEnvironmentInvalid{"expression_environment_invalid"};
inline constexpr std::string_view kExpressionEvaluationFailed{"expression_evaluation_failed"};
inline constexpr std::string_view kFailedNotRetryable{"failed_not_retryable"};
inline constexpr std::string_view kFailedValidationAckRejected{"failed_validation_ack_rejected"};
inline constexpr std::string_view kFailedValidationRetryable{"failed_validation_retryable"};
inline constexpr std::string_view kFaultCommunication{"fault_communication"};
inline constexpr std::string_view kFaultDrive{"fault_drive"};
inline constexpr std::string_view kFaultExternalControl{"fault_external_control"};
inline constexpr std::string_view kFaultLimitViolation{"fault_limit_violation"};
inline constexpr std::string_view kFaultMotionInvalid{"fault_motion_invalid"};
inline constexpr std::string_view kFaultPerceptionConfigurationInvalid{"fault_perception_configuration_invalid"};
inline constexpr std::string_view kFaultProcessExited{"fault_process_exited"};
inline constexpr std::string_view kFaultProtectiveStop{"fault_protective_stop"};
inline constexpr std::string_view kFaultProviderNotAnswering{"fault_provider_not_answering"};
inline constexpr std::string_view kFaultRosTransportFailed{"fault_ros_transport_failed"};
inline constexpr std::string_view kFaultSafeguardStop{"fault_safeguard_stop"};
inline constexpr std::string_view kFaultSelfCollision{"fault_self_collision"};
inline constexpr std::string_view kFaultStreamStale{"fault_stream_stale"};
inline constexpr std::string_view kFaultVendor{"fault_vendor"};
inline constexpr std::string_view kFinalSampleNotSeparated{"final_sample_not_separated"};
inline constexpr std::string_view kFloatLiteralOutOfRange{"float_literal_out_of_range"};
inline constexpr std::string_view kFrameMissing{"frame_missing"};
inline constexpr std::string_view kFrameNotMounted{"frame_not_mounted"};
inline constexpr std::string_view kFrameOrPoseInvalid{"frame_or_pose_invalid"};
inline constexpr std::string_view kFrameTransformFailed{"frame_transform_failed"};
inline constexpr std::string_view kFrameUnresolved{"frame_unresolved"};
inline constexpr std::string_view kFullStopRequestAttributionInvalid{"full_stop_request_attribution_invalid"};
inline constexpr std::string_view kFullStopRequestContextInvalid{"full_stop_request_context_invalid"};
inline constexpr std::string_view kGeneratedToolParametersRequired{"generated_tool_parameters_required"};
inline constexpr std::string_view kGeneratedToolWiringInvalid{"generated_tool_wiring_invalid"};
inline constexpr std::string_view kGeneratedToolWiringMissing{"generated_tool_wiring_missing"};
inline constexpr std::string_view kGeneratedToolWiringUnknown{"generated_tool_wiring_unknown"};
inline constexpr std::string_view kGlobalRuleStateOperandUnsupported{"global_rule_state_operand_unsupported"};
inline constexpr std::string_view kGoalFrameInlinePoseUnsupported{"goal_frame_inline_pose_unsupported"};
inline constexpr std::string_view kGoalFrameMotionPreviewUnsupported{"goal_frame_motion_preview_unsupported"};
inline constexpr std::string_view kGoalFrameStartStateUnavailable{"goal_frame_start_state_unavailable"};
inline constexpr std::string_view kGoalUnverifiable{"goal_unverifiable"};
inline constexpr std::string_view kGraspConfirmationInvalid{"grasp_confirmation_invalid"};
inline constexpr std::string_view kGraspConfirmationLost{"grasp_confirmation_lost"};
inline constexpr std::string_view kGraspConfirmationSourceMissing{"grasp_confirmation_source_missing"};
inline constexpr std::string_view kGraspContactBeforeTerminalWindow{"grasp_contact_before_terminal_window"};
inline constexpr std::string_view kGraspNotConfirmed{"grasp_not_confirmed"};
inline constexpr std::string_view kGripBodyMissing{"grip_body_missing"};
inline constexpr std::string_view kGripBodyUnknown{"grip_body_unknown"};
inline constexpr std::string_view kGripperActionServerUnavailable{"gripper_action_server_unavailable"};
inline constexpr std::string_view kGripperBusy{"gripper_busy"};
inline constexpr std::string_view kGripperCommandNotAuthorized{"gripper_command_not_authorized"};
inline constexpr std::string_view kGripperCommandSubscriberUnavailable{"gripper_command_subscriber_unavailable"};
inline constexpr std::string_view kGripperDisplayOwnerUnavailable{"gripper_display_owner_unavailable"};
inline constexpr std::string_view kGripperDwellTimeout{"gripper_dwell_timeout"};
inline constexpr std::string_view kGripperFeedbackUnavailable{"gripper_feedback_unavailable"};
inline constexpr std::string_view kGripperGoalAborted{"gripper_goal_aborted"};
inline constexpr std::string_view kGripperGoalDispatchFailed{"gripper_goal_dispatch_failed"};
inline constexpr std::string_view kGripperGoalRejected{"gripper_goal_rejected"};
inline constexpr std::string_view kGripperInvalidCommand{"gripper_invalid_command"};
inline constexpr std::string_view kGripperNotConfigured{"gripper_not_configured"};
inline constexpr std::string_view kGripperPartNotHeld{"gripper_part_not_held"};
inline constexpr std::string_view kGripperProjectionFailed{"gripper_projection_failed"};
inline constexpr std::string_view kGripperRequestAckTimeout{"gripper_request_ack_timeout"};
inline constexpr std::string_view kGripperRequestFailed{"gripper_request_failed"};
inline constexpr std::string_view kGripperResultFailed{"gripper_result_failed"};
inline constexpr std::string_view kGripperResultTimeout{"gripper_result_timeout"};
inline constexpr std::string_view kGripperStateFeedbackStale{"gripper_state_feedback_stale"};
inline constexpr std::string_view kGripperStateFeedbackUnavailable{"gripper_state_feedback_unavailable"};
inline constexpr std::string_view kGripperStateNotFinite{"gripper_state_not_finite"};
inline constexpr std::string_view kGripperStatePublisherUnavailable{"gripper_state_publisher_unavailable"};
inline constexpr std::string_view kGripperStateUnavailable{"gripper_state_unavailable"};
inline constexpr std::string_view kGripperStatusNotMatched{"gripper_status_not_matched"};
inline constexpr std::string_view kGripperStatusUnavailable{"gripper_status_unavailable"};
inline constexpr std::string_view kGripperTransportKindInvalid{"gripper_transport_kind_invalid"};
inline constexpr std::string_view kGripperWaitStale{"gripper_wait_stale"};
inline constexpr std::string_view kGripperWaitTimeout{"gripper_wait_timeout"};
inline constexpr std::string_view kHandeyeUnavailable{"handeye_unavailable"};
inline constexpr std::string_view kHeadlessAdapterEpochExhausted{"headless_adapter_epoch_exhausted"};
inline constexpr std::string_view kHeadlessAdapterSequenceExhausted{"headless_adapter_sequence_exhausted"};
inline constexpr std::string_view kHeadlessApiClosed{"headless_api_closed"};
inline constexpr std::string_view kHeadlessApiConfigurationInvalid{"headless_api_configuration_invalid"};
inline constexpr std::string_view kHeadlessApiInternalFailure{"headless_api_internal_failure"};
inline constexpr std::string_view kHeadlessCliInvalid{"headless_cli_invalid"};
inline constexpr std::string_view kHeadlessComponentFaultInvalid{"headless_component_fault_invalid"};
inline constexpr std::string_view kHeadlessConnectionLimitReached{"headless_connection_limit_reached"};
inline constexpr std::string_view kHeadlessDiskConditionInvalid{"headless_disk_condition_invalid"};
inline constexpr std::string_view kHeadlessHttpError{"headless_http_error"};
inline constexpr std::string_view kHeadlessHttpResponseInvalid{"headless_http_response_invalid"};
inline constexpr std::string_view kHeadlessHttpResponseOversized{"headless_http_response_oversized"};
inline constexpr std::string_view kHeadlessHttpTimeout{"headless_http_timeout"};
inline constexpr std::string_view kHeadlessHttpUnavailable{"headless_http_unavailable"};
inline constexpr std::string_view kHeadlessNativeBindingUnavailable{"headless_native_binding_unavailable"};
inline constexpr std::string_view kHeadlessNativeInitializationFailed{"headless_native_initialization_failed"};
inline constexpr std::string_view kHeadlessObservationStreamCancelled{"headless_observation_stream_cancelled"};
inline constexpr std::string_view kHeadlessObservationStreamClosed{"headless_observation_stream_closed"};
inline constexpr std::string_view kHeadlessObservationStreamInvalid{"headless_observation_stream_invalid"};
inline constexpr std::string_view kHeadlessOperationEventIdentityConflict{"headless_operation_event_identity_conflict"};
inline constexpr std::string_view kHeadlessOperationEventInvalid{"headless_operation_event_invalid"};
inline constexpr std::string_view kHeadlessOperationEventSnapshotIncomplete{"headless_operation_event_snapshot_incomplete"};
inline constexpr std::string_view kHeadlessOperationTableInvalid{"headless_operation_table_invalid"};
inline constexpr std::string_view kHeadlessOwnerConflict{"headless_owner_conflict"};
inline constexpr std::string_view kHeadlessOwnerLockUnavailable{"headless_owner_lock_unavailable"};
inline constexpr std::string_view kHeadlessPreviousSessionReportInvalid{"headless_previous_session_report_invalid"};
inline constexpr std::string_view kHeadlessProgramFailureConditionInvalid{"headless_program_failure_condition_invalid"};
inline constexpr std::string_view kHeadlessProgramModelAttemptInvalid{"headless_program_model_attempt_invalid"};
inline constexpr std::string_view kHeadlessProjectionResponseInvalid{"headless_projection_response_invalid"};
inline constexpr std::string_view kHeadlessProjectionResponseOversized{"headless_projection_response_oversized"};
inline constexpr std::string_view kHeadlessReadResponseInvalid{"headless_read_response_invalid"};
inline constexpr std::string_view kHeadlessRequestBodyOversized{"headless_request_body_oversized"};
inline constexpr std::string_view kHeadlessRuntimeFaultInvalid{"headless_runtime_fault_invalid"};
inline constexpr std::string_view kHeadlessRuntimeProjectionInvalid{"headless_runtime_projection_invalid"};
inline constexpr std::string_view kHeadlessRuntimeSnapshotUnavailable{"headless_runtime_snapshot_unavailable"};
inline constexpr std::string_view kHeadlessSourceInvalid{"headless_source_invalid"};
inline constexpr std::string_view kHeadlessValueInvalid{"headless_value_invalid"};
inline constexpr std::string_view kHeadlessViewerPoseCancelled{"headless_viewer_pose_cancelled"};
inline constexpr std::string_view kHeadlessViewerPoseClosed{"headless_viewer_pose_closed"};
inline constexpr std::string_view kHeadlessViewerPoseInvalid{"headless_viewer_pose_invalid"};
inline constexpr std::string_view kHistorianCaptureNotFound{"historian_capture_not_found"};
inline constexpr std::string_view kHistorianClosed{"historian_closed"};
inline constexpr std::string_view kHistorianConfigurationInvalid{"historian_configuration_invalid"};
inline constexpr std::string_view kHistorianEventIdentityConflict{"historian_event_identity_conflict"};
inline constexpr std::string_view kHistorianEventInvalid{"historian_event_invalid"};
inline constexpr std::string_view kHistorianEventNotFound{"historian_event_not_found"};
inline constexpr std::string_view kHistorianInternalFailure{"historian_internal_failure"};
inline constexpr std::string_view kHistorianOwnerBusy{"historian_owner_busy"};
inline constexpr std::string_view kHistorianOwnerUnavailable{"historian_owner_unavailable"};
inline constexpr std::string_view kHistorianPathInvalid{"historian_path_invalid"};
inline constexpr std::string_view kHistorianProjectionFailure{"historian_projection_failure"};
inline constexpr std::string_view kHistorianQueryInvalid{"historian_query_invalid"};
inline constexpr std::string_view kHistorianQueueOverflow{"historian_queue_overflow"};
inline constexpr std::string_view kHistorianRequestInvalid{"historian_request_invalid"};
inline constexpr std::string_view kHistorianResponseInvalid{"historian_response_invalid"};
inline constexpr std::string_view kHistorianSequenceRolloverRequired{"historian_sequence_rollover_required"};
inline constexpr std::string_view kHistorianStorageBusy{"historian_storage_busy"};
inline constexpr std::string_view kHistorianStorageChanged{"historian_storage_changed"};
inline constexpr std::string_view kHistorianStorageCorrupt{"historian_storage_corrupt"};
inline constexpr std::string_view kHistorianStorageFailure{"historian_storage_failure"};
inline constexpr std::string_view kHistorianStorageForeign{"historian_storage_foreign"};
inline constexpr std::string_view kHistorianStorageFull{"historian_storage_full"};
inline constexpr std::string_view kHistorianStorageUnsupported{"historian_storage_unsupported"};
inline constexpr std::string_view kHistorianStoreFailure{"historian_store_failure"};
inline constexpr std::string_view kHistorianTimeoutInvalid{"historian_timeout_invalid"};
inline constexpr std::string_view kHistorianValueInvalid{"historian_value_invalid"};
inline constexpr std::string_view kHistorianWireInvalid{"historian_wire_invalid"};
inline constexpr std::string_view kIkFailed{"ik_failed"};
inline constexpr std::string_view kIncompatibleOwner{"incompatible_owner"};
inline constexpr std::string_view kInitialPathDeviationExceedsLimit{"initial_path_deviation_exceeds_limit"};
inline constexpr std::string_view kInitialPathProjectionFailed{"initial_path_projection_failed"};
inline constexpr std::string_view kInitialSampleInContact{"initial_sample_in_contact"};
inline constexpr std::string_view kInitialScenePreparationFailed{"initial_scene_preparation_failed"};
inline constexpr std::string_view kInitialSceneProjectionFailed{"initial_scene_projection_failed"};
inline constexpr std::string_view kInitialSceneProjectionUncertain{"initial_scene_projection_uncertain"};
inline constexpr std::string_view kInitialVelocityDeviationExceedsLimit{"initial_velocity_deviation_exceeds_limit"};
inline constexpr std::string_view kInputNotFresh{"input_not_fresh"};
inline constexpr std::string_view kInstalledComponentLifecycleUnavailable{"installed_component_lifecycle_unavailable"};
inline constexpr std::string_view kInstalledProcessInspectionScopeStale{"installed_process_inspection_scope_stale"};
inline constexpr std::string_view kInstalledProcessInspectionUnavailable{"installed_process_inspection_unavailable"};
inline constexpr std::string_view kInstalledProcessInventoryExceedsBound{"installed_process_inventory_exceeds_bound"};
inline constexpr std::string_view kInstalledProcessInventoryInvalid{"installed_process_inventory_invalid"};
inline constexpr std::string_view kInstanceUnavailable{"instance_unavailable"};
inline constexpr std::string_view kInsufficientReleaseProgress{"insufficient_release_progress"};
inline constexpr std::string_view kIntegerLiteralOutOfRange{"integer_literal_out_of_range"};
inline constexpr std::string_view kIntegerOverflow{"integer_overflow"};
inline constexpr std::string_view kInternalError{"internal_error"};
inline constexpr std::string_view kInterpolatedAccelerationLimitExceeded{"interpolated_acceleration_limit_exceeded"};
inline constexpr std::string_view kInterpolatedJerkLimitExceeded{"interpolated_jerk_limit_exceeded"};
inline constexpr std::string_view kInterruptConditionKeyRefused{"interrupt_condition_key_refused"};
inline constexpr std::string_view kInterruptFault{"interrupt_fault"};
inline constexpr std::string_view kInterruptKeyInitialRequired{"interrupt_key_initial_required"};
inline constexpr std::string_view kInterruptSourceUnavailable{"interrupt_source_unavailable"};
inline constexpr std::string_view kInterruptStructuredValueEmpty{"interrupt_structured_value_empty"};
inline constexpr std::string_view kInterruptStructuredValueKeyInvalid{"interrupt_structured_value_key_invalid"};
inline constexpr std::string_view kInterruptStructuredValueNumberNonFinite{"interrupt_structured_value_number_non_finite"};
inline constexpr std::string_view kInterruptStructuredValueStringNotNfc{"interrupt_structured_value_string_not_nfc"};
inline constexpr std::string_view kInterruptStructuredValueStringTooLong{"interrupt_structured_value_string_too_long"};
inline constexpr std::string_view kInterruptStructuredValueTooManyEntries{"interrupt_structured_value_too_many_entries"};
inline constexpr std::string_view kInterventionAckRejected{"intervention_ack_rejected"};
inline constexpr std::string_view kInterventionRequired{"intervention_required"};
inline constexpr std::string_view kInvalidCharacter{"invalid_character"};
inline constexpr std::string_view kInvalidCollisionRule{"invalid_collision_rule"};
inline constexpr std::string_view kInvalidContactRuleSampleFractions{"invalid_contact_rule_sample_fractions"};
inline constexpr std::string_view kInvalidCovariance{"invalid_covariance"};
inline constexpr std::string_view kInvalidDetectionArray{"invalid_detection_array"};
inline constexpr std::string_view kInvalidEscape{"invalid_escape"};
inline constexpr std::string_view kInvalidGripperSemantics{"invalid_gripper_semantics"};
inline constexpr std::string_view kInvalidInstanceId{"invalid_instance_id"};
inline constexpr std::string_view kInvalidJointDynamicsLimit{"invalid_joint_dynamics_limit"};
inline constexpr std::string_view kInvalidJointState{"invalid_joint_state"};
inline constexpr std::string_view kInvalidMessage{"invalid_message"};
inline constexpr std::string_view kInvalidName{"invalid_name"};
inline constexpr std::string_view kInvalidNumber{"invalid_number"};
inline constexpr std::string_view kInvalidPose{"invalid_pose"};
inline constexpr std::string_view kInvalidProjectedVelocity{"invalid_projected_velocity"};
inline constexpr std::string_view kInvalidQuaternion{"invalid_quaternion"};
inline constexpr std::string_view kInvalidRequest{"invalid_request"};
inline constexpr std::string_view kInvalidRuntimeVelocityScaleAtTrip{"invalid_runtime_velocity_scale_at_trip"};
inline constexpr std::string_view kInvalidSamplePeriodS{"invalid_sample_period_s"};
inline constexpr std::string_view kInvalidSelectionContext{"invalid_selection_context"};
inline constexpr std::string_view kInvalidSelectionOutcome{"invalid_selection_outcome"};
inline constexpr std::string_view kInvalidSelectionResponse{"invalid_selection_response"};
inline constexpr std::string_view kInvalidSourceSnapshot{"invalid_source_snapshot"};
inline constexpr std::string_view kInvalidStateTransition{"invalid_state_transition"};
inline constexpr std::string_view kInvalidStopDeadlineS{"invalid_stop_deadline_s"};
inline constexpr std::string_view kInvalidStopTrajDeltaS{"invalid_stop_traj_delta_s"};
inline constexpr std::string_view kInvalidTimestamp{"invalid_timestamp"};
inline constexpr std::string_view kInvalidTransform{"invalid_transform"};
inline constexpr std::string_view kInvalidUtf8{"invalid_utf8"};
inline constexpr std::string_view kInvalidValue{"invalid_value"};
inline constexpr std::string_view kInvariantViolation{"invariant_violation"};
inline constexpr std::string_view kIoConditionStringBoundExceeded{"io_condition_string_bound_exceeded"};
inline constexpr std::string_view kIoConditionValueNonfinite{"io_condition_value_nonfinite"};
inline constexpr std::string_view kIoDeviceSendersGone{"io_device_senders_gone"};
inline constexpr std::string_view kIoDeviceStalled{"io_device_stalled"};
inline constexpr std::string_view kIoIngressBlocked{"io_ingress_blocked"};
inline constexpr std::string_view kIoInputNotMatched{"io_input_not_matched"};
inline constexpr std::string_view kIoInputUnavailable{"io_input_unavailable"};
inline constexpr std::string_view kIoManualWriteMotionExecuting{"io_manual_write_motion_executing"};
inline constexpr std::string_view kIoMockInputInvalid{"io_mock_input_invalid"};
inline constexpr std::string_view kIoMockInputRequired{"io_mock_input_required"};
inline constexpr std::string_view kIoOutputAcceptanceUnknown{"io_output_acceptance_unknown"};
inline constexpr std::string_view kIoOutputAliasPredecessorMismatch{"io_output_alias_predecessor_mismatch"};
inline constexpr std::string_view kIoOutputAliasRebindStale{"io_output_alias_rebind_stale"};
inline constexpr std::string_view kIoOutputControllerOwned{"io_output_controller_owned"};
inline constexpr std::string_view kIoOutputDriverGenerationStale{"io_output_driver_generation_stale"};
inline constexpr std::string_view kIoOutputDriverRetired{"io_output_driver_retired"};
inline constexpr std::string_view kIoOutputExternallySet{"io_output_externally_set"};
inline constexpr std::string_view kIoOutputNamedTwice{"io_output_named_twice"};
inline constexpr std::string_view kIoOutputNotApplied{"io_output_not_applied"};
inline constexpr std::string_view kIoOutputNotSubmitted{"io_output_not_submitted"};
inline constexpr std::string_view kIoOutputOverwritten{"io_output_overwritten"};
inline constexpr std::string_view kIoOutputProviderMismatch{"io_output_provider_mismatch"};
inline constexpr std::string_view kIoOutputPublicationConflict{"io_output_publication_conflict"};
inline constexpr std::string_view kIoOutputPublicationInvalid{"io_output_publication_invalid"};
inline constexpr std::string_view kIoOutputSourceRejected{"io_output_source_rejected"};
inline constexpr std::string_view kIoOutputWriteFailed{"io_output_write_failed"};
inline constexpr std::string_view kIoOutputsSeveralDevices{"io_outputs_several_devices"};
inline constexpr std::string_view kIoOwnerRecoveryInvalid{"io_owner_recovery_invalid"};
inline constexpr std::string_view kIoOwnerRecoveryStale{"io_owner_recovery_stale"};
inline constexpr std::string_view kIoProviderInstallationFailed{"io_provider_installation_failed"};
inline constexpr std::string_view kIoProviderLifecycleUnavailable{"io_provider_lifecycle_unavailable"};
inline constexpr std::string_view kIoProviderTransportUnavailable{"io_provider_transport_unavailable"};
inline constexpr std::string_view kIoResourcePreparationIncomplete{"io_resource_preparation_incomplete"};
inline constexpr std::string_view kIoRosOutputSetupFailed{"io_ros_output_setup_failed"};
inline constexpr std::string_view kIoRosOwnerMismatch{"io_ros_owner_mismatch"};
inline constexpr std::string_view kIoRosSubscriptionFailed{"io_ros_subscription_failed"};
inline constexpr std::string_view kIoRuleBaselineUnavailable{"io_rule_baseline_unavailable"};
inline constexpr std::string_view kIoRuleEvaluationFailed{"io_rule_evaluation_failed"};
inline constexpr std::string_view kIoRuleOutcomeInvalid{"io_rule_outcome_invalid"};
inline constexpr std::string_view kIoRuleRegistrationRetired{"io_rule_registration_retired"};
inline constexpr std::string_view kIoRuleScopeStale{"io_rule_scope_stale"};
inline constexpr std::string_view kIoRuleStateAcquisitionInvalid{"io_rule_state_acquisition_invalid"};
inline constexpr std::string_view kIoRuleStateContextInvalid{"io_rule_state_context_invalid"};
inline constexpr std::string_view kIoRuleStateRowInvalid{"io_rule_state_row_invalid"};
inline constexpr std::string_view kIoRuleStateRowsNotCanonical{"io_rule_state_rows_not_canonical"};
inline constexpr std::string_view kIoRuleTeardownRetireFailed{"io_rule_teardown_retire_failed"};
inline constexpr std::string_view kIoSignalCatalogStale{"io_signal_catalog_stale"};
inline constexpr std::string_view kIoSignalDirectionMismatch{"io_signal_direction_mismatch"};
inline constexpr std::string_view kIoSignalPublicationUnconfirmed{"io_signal_publication_unconfirmed"};
inline constexpr std::string_view kIoSignalServiceUnavailable{"io_signal_service_unavailable"};
inline constexpr std::string_view kIoSignalTransitionUnsupported{"io_signal_transition_unsupported"};
inline constexpr std::string_view kIoSignalTypeMismatch{"io_signal_type_mismatch"};
inline constexpr std::string_view kIoSignalUnbound{"io_signal_unbound"};
inline constexpr std::string_view kIoSignalUnknown{"io_signal_unknown"};
inline constexpr std::string_view kIoSourceUnavailable{"io_source_unavailable"};
inline constexpr std::string_view kIoSourceUnknown{"io_source_unknown"};
inline constexpr std::string_view kIoWaitRefused{"io_wait_refused"};
inline constexpr std::string_view kIoWaitTimeout{"io_wait_timeout"};
inline constexpr std::string_view kIoWatchConditionUnsupported{"io_watch_condition_unsupported"};
inline constexpr std::string_view kIoWatchReleased{"io_watch_released"};
inline constexpr std::string_view kIsaacReadinessTimeout{"isaac_readiness_timeout"};
inline constexpr std::string_view kIsaacStartFailed{"isaac_start_failed"};
inline constexpr std::string_view kJointSetIncomplete{"joint_set_incomplete"};
inline constexpr std::string_view kJointTopicMismatch{"joint_topic_mismatch"};
inline constexpr std::string_view kJournaldUnavailable{"journald_unavailable"};
inline constexpr std::string_view kJsonParse{"json_parse"};
inline constexpr std::string_view kKernelApplyFenceRequestFailed{"kernel_apply_fence_request_failed"};
inline constexpr std::string_view kKernelOwnerUnavailable{"kernel_owner_unavailable"};
inline constexpr std::string_view kKeyDeclarationChanged{"key_declaration_changed"};
inline constexpr std::string_view kKeyNotDeclaredPersistent{"key_not_declared_persistent"};
inline constexpr std::string_view kKinematicCoordinateMissing{"kinematic_coordinate_missing"};
inline constexpr std::string_view kLateCancelKernelUnavailable{"late_cancel_kernel_unavailable"};
inline constexpr std::string_view kLateCancelOwnerChanged{"late_cancel_owner_changed"};
inline constexpr std::string_view kLateCancelOwnerUnavailable{"late_cancel_owner_unavailable"};
inline constexpr std::string_view kLateCancelSessionUnavailable{"late_cancel_session_unavailable"};
inline constexpr std::string_view kLinkSchemaVersionMismatch{"link_schema_version_mismatch"};
inline constexpr std::string_view kLiveSceneSnapshotUnavailable{"live_scene_snapshot_unavailable"};
inline constexpr std::string_view kManagerApplyAcceptanceInvalid{"manager_apply_acceptance_invalid"};
inline constexpr std::string_view kManagerApplyFailure{"manager_apply_failure"};
inline constexpr std::string_view kManagerApplyRejected{"manager_apply_rejected"};
inline constexpr std::string_view kManagerApplyStatusInvalid{"manager_apply_status_invalid"};
inline constexpr std::string_view kManagerApplySubmissionUncertain{"manager_apply_submission_uncertain"};
inline constexpr std::string_view kManagerApplyUnavailable{"manager_apply_unavailable"};
inline constexpr std::string_view kManagerCandidateIntentInvalid{"manager_candidate_intent_invalid"};
inline constexpr std::string_view kManagerCommandInvalid{"manager_command_invalid"};
inline constexpr std::string_view kManagerCommandLaneBusy{"manager_command_lane_busy"};
inline constexpr std::string_view kManagerCommandOversized{"manager_command_oversized"};
inline constexpr std::string_view kManagerCommandRejected{"manager_command_rejected"};
inline constexpr std::string_view kManagerCommandResponseInvalid{"manager_command_response_invalid"};
inline constexpr std::string_view kManagerCommandResponseOversized{"manager_command_response_oversized"};
inline constexpr std::string_view kManagerCommandTransportFailure{"manager_command_transport_failure"};
inline constexpr std::string_view kManagerCommandUnavailable{"manager_command_unavailable"};
inline constexpr std::string_view kManagerConnectionLost{"manager_connection_lost"};
inline constexpr std::string_view kManagerDescriptorsExhausted{"manager_descriptors_exhausted"};
inline constexpr std::string_view kManagerLivenessNotCurrent{"manager_liveness_not_current"};
inline constexpr std::string_view kManagerLivenessPacketRefused{"manager_liveness_packet_refused"};
inline constexpr std::string_view kManagerPlannedStopOverrun{"manager_planned_stop_overrun"};
inline constexpr std::string_view kManagerProjectionUnavailable{"manager_projection_unavailable"};
inline constexpr std::string_view kManagerRunFolderHoldsPreviousRun{"manager_run_folder_holds_previous_run"};
inline constexpr std::string_view kManagerRuntimeUnavailable{"manager_runtime_unavailable"};
inline constexpr std::string_view kManagerSceneRuntimeRequestInvalid{"manager_scene_runtime_request_invalid"};
inline constexpr std::string_view kManagerSceneRuntimeResponseInvalid{"manager_scene_runtime_response_invalid"};
inline constexpr std::string_view kManagerSceneRuntimeUnavailable{"manager_scene_runtime_unavailable"};
inline constexpr std::string_view kManagerSourceInvalid{"manager_source_invalid"};
inline constexpr std::string_view kManagerSourceUnavailable{"manager_source_unavailable"};
inline constexpr std::string_view kManagerStartupFailed{"manager_startup_failed"};
inline constexpr std::string_view kManagerStateMarkerIntegrityError{"manager_state_marker_integrity_error"};
inline constexpr std::string_view kManagerStatusSectionOversized{"manager_status_section_oversized"};
inline constexpr std::string_view kManagerStatusStreamInvalid{"manager_status_stream_invalid"};
inline constexpr std::string_view kManagerStatusSubscribersFull{"manager_status_subscribers_full"};
inline constexpr std::string_view kManagerStatusUnavailable{"manager_status_unavailable"};
inline constexpr std::string_view kManualControlNotReady{"manual_control_not_ready"};
inline constexpr std::string_view kManualControlTargetBusy{"manual_control_target_busy"};
inline constexpr std::string_view kManualHandoverCleanupIncomplete{"manual_handover_cleanup_incomplete"};
inline constexpr std::string_view kManualHandoverContextInvalid{"manual_handover_context_invalid"};
inline constexpr std::string_view kManualHandoverEvidenceInvalid{"manual_handover_evidence_invalid"};
inline constexpr std::string_view kManualHandoverQueryUnavailable{"manual_handover_query_unavailable"};
inline constexpr std::string_view kManualHandoverRequired{"manual_handover_required"};
inline constexpr std::string_view kManualHandoverScopeStale{"manual_handover_scope_stale"};
inline constexpr std::string_view kManualMoveDiskCannotKeepRecords{"manual_move_disk_cannot_keep_records"};
inline constexpr std::string_view kManualOperationInProgress{"manual_operation_in_progress"};
inline constexpr std::string_view kManualOperationScopeStale{"manual_operation_scope_stale"};
inline constexpr std::string_view kMeasuredSourceUnavailable{"measured_source_unavailable"};
inline constexpr std::string_view kMeshDepthVertexCapReached{"mesh_depth_vertex_cap_reached"};
inline constexpr std::string_view kMeshNotClosed{"mesh_not_closed"};
inline constexpr std::string_view kMethodFailed{"method_failed"};
inline constexpr std::string_view kMethodUnknown{"method_unknown"};
inline constexpr std::string_view kMissingCollisionWorldSnapshotPublisher{"missing_collision_world_snapshot_publisher"};
inline constexpr std::string_view kMissingCommandCursor{"missing_command_cursor"};
inline constexpr std::string_view kMissingContactReleaseClearance{"missing_contact_release_clearance"};
inline constexpr std::string_view kMissingEntity{"missing_entity"};
inline constexpr std::string_view kMissingGraspContactClearance{"missing_grasp_contact_clearance"};
inline constexpr std::string_view kMissingJointDecelerationLimit{"missing_joint_deceleration_limit"};
inline constexpr std::string_view kMissingReference{"missing_reference"};
inline constexpr std::string_view kMissingRuntimeCollisionQueryEngine{"missing_runtime_collision_query_engine"};
inline constexpr std::string_view kMissingSignedClearance{"missing_signed_clearance"};
inline constexpr std::string_view kMissingValue{"missing_value"};
inline constexpr std::string_view kMockOutputAliasInvalid{"mock_output_alias_invalid"};
inline constexpr std::string_view kMockOutputConfigurationInvalid{"mock_output_configuration_invalid"};
inline constexpr std::string_view kMockOutputGenerationMismatch{"mock_output_generation_mismatch"};
inline constexpr std::string_view kMockSimulationEnded{"mock_simulation_ended"};
inline constexpr std::string_view kMockSimulationIncomplete{"mock_simulation_incomplete"};
inline constexpr std::string_view kMockSimulationInvalid{"mock_simulation_invalid"};
inline constexpr std::string_view kMockSimulationRefused{"mock_simulation_refused"};
inline constexpr std::string_view kMockSimulationResumeNotApplied{"mock_simulation_resume_not_applied"};
inline constexpr std::string_view kMockSimulationRunContextRequired{"mock_simulation_run_context_required"};
inline constexpr std::string_view kMockSimulationStale{"mock_simulation_stale"};
inline constexpr std::string_view kMockSimulationStartFailed{"mock_simulation_start_failed"};
inline constexpr std::string_view kModelAssetPayloadInvalid{"model_asset_payload_invalid"};
inline constexpr std::string_view kModelAuditCommitFailed{"model_audit_commit_failed"};
inline constexpr std::string_view kModelAuditIdentityConflict{"model_audit_identity_conflict"};
inline constexpr std::string_view kModelAuditIdentityMissing{"model_audit_identity_missing"};
inline constexpr std::string_view kModelAuditOutcomeInvalid{"model_audit_outcome_invalid"};
inline constexpr std::string_view kModelAuditRecordInvalid{"model_audit_record_invalid"};
inline constexpr std::string_view kModelConfidenceBelowThreshold{"model_confidence_below_threshold"};
inline constexpr std::string_view kModelContractUnavailable{"model_contract_unavailable"};
inline constexpr std::string_view kModelOutputContractInvalid{"model_output_contract_invalid"};
inline constexpr std::string_view kModelReceiverConnectionLost{"model_receiver_connection_lost"};
inline constexpr std::string_view kModelReceiverRequestInvalid{"model_receiver_request_invalid"};
inline constexpr std::string_view kModelReceiverRequestOversized{"model_receiver_request_oversized"};
inline constexpr std::string_view kModelReceiverResponseInvalid{"model_receiver_response_invalid"};
inline constexpr std::string_view kModelReceiverResponseOversized{"model_receiver_response_oversized"};
inline constexpr std::string_view kModelReceiverSocketUnavailable{"model_receiver_socket_unavailable"};
inline constexpr std::string_view kModelReceiverUnavailable{"model_receiver_unavailable"};
inline constexpr std::string_view kModelRequestCancelled{"model_request_cancelled"};
inline constexpr std::string_view kModelRequestFailed{"model_request_failed"};
inline constexpr std::string_view kModelRequestTimeout{"model_request_timeout"};
inline constexpr std::string_view kModelResponseParseFailed{"model_response_parse_failed"};
inline constexpr std::string_view kModelResponseSchemaInvalid{"model_response_schema_invalid"};
inline constexpr std::string_view kModelSnapshotCaptureFailed{"model_snapshot_capture_failed"};
inline constexpr std::string_view kModelSnapshotCaptureInvalid{"model_snapshot_capture_invalid"};
inline constexpr std::string_view kModelSnapshotCaptureTimeout{"model_snapshot_capture_timeout"};
inline constexpr std::string_view kModelSnapshotImageSourceUnavailable{"model_snapshot_image_source_unavailable"};
inline constexpr std::string_view kModelSnapshotObserverUnavailable{"model_snapshot_observer_unavailable"};
inline constexpr std::string_view kModelSnapshotRequestInvalid{"model_snapshot_request_invalid"};
inline constexpr std::string_view kModelSourcesUnknown{"model_sources_unknown"};
inline constexpr std::string_view kModelTemplateVariablesMismatched{"model_template_variables_mismatched"};
inline constexpr std::string_view kModelTimeoutInvalid{"model_timeout_invalid"};
inline constexpr std::string_view kModelToolCallMismatched{"model_tool_call_mismatched"};
inline constexpr std::string_view kModelTransportResponseInvalid{"model_transport_response_invalid"};
inline constexpr std::string_view kModelVelocityNotAuthorized{"model_velocity_not_authorized"};
inline constexpr std::string_view kMonitorThreadStillShuttingDown{"monitor_thread_still_shutting_down"};
inline constexpr std::string_view kMotionAdmissionClosed{"motion_admission_closed"};
inline constexpr std::string_view kMotionContinuationCaptureFailed{"motion_continuation_capture_failed"};
inline constexpr std::string_view kMotionContinuationDispatchUnsettled{"motion_continuation_dispatch_unsettled"};
inline constexpr std::string_view kMotionContinuationIdentityMismatch{"motion_continuation_identity_mismatch"};
inline constexpr std::string_view kMotionContinuationUnavailable{"motion_continuation_unavailable"};
inline constexpr std::string_view kMotionGroupStopFailed{"motion_group_stop_failed"};
inline constexpr std::string_view kMotionInterruptArmFailed{"motion_interrupt_arm_failed"};
inline constexpr std::string_view kMotionInterruptBackendStopFailed{"motion_interrupt_backend_stop_failed"};
inline constexpr std::string_view kMotionInterruptContainingStageUnproven{"motion_interrupt_containing_stage_unproven"};
inline constexpr std::string_view kMotionInterruptOperationRetained{"motion_interrupt_operation_retained"};
inline constexpr std::string_view kMotionInterruptResultInvalid{"motion_interrupt_result_invalid"};
inline constexpr std::string_view kMotionInterruptResultMissing{"motion_interrupt_result_missing"};
inline constexpr std::string_view kMotionInterruptSignalTrip{"motion_interrupt_signal_trip"};
inline constexpr std::string_view kMotionInterruptSourceActiveAtArm{"motion_interrupt_source_active_at_arm"};
inline constexpr std::string_view kMotionInterruptStopFailed{"motion_interrupt_stop_failed"};
inline constexpr std::string_view kMotionInterruptStopStateInvalid{"motion_interrupt_stop_state_invalid"};
inline constexpr std::string_view kMotionNoSignalTripMappedFailure{"motion_no_signal_trip_mapped_failure"};
inline constexpr std::string_view kMotionPathPreviewUnavailable{"motion_path_preview_unavailable"};
inline constexpr std::string_view kMotionPreempted{"motion_preempted"};
inline constexpr std::string_view kMotionPreviewCancelled{"motion_preview_cancelled"};
inline constexpr std::string_view kMotionPreviewProjectionUnavailable{"motion_preview_projection_unavailable"};
inline constexpr std::string_view kMotionReplacementCancelled{"motion_replacement_cancelled"};
inline constexpr std::string_view kMotionSignalTripMappedFailure{"motion_signal_trip_mapped_failure"};
inline constexpr std::string_view kMotionSuperseded{"motion_superseded"};
inline constexpr std::string_view kMotionTakeoverAuthorityMissing{"motion_takeover_authority_missing"};
inline constexpr std::string_view kMotionTakeoverCleanupUnsettled{"motion_takeover_cleanup_unsettled"};
inline constexpr std::string_view kMotionTakeoverNotCommitted{"motion_takeover_not_committed"};
inline constexpr std::string_view kMotionTakeoverObservationStale{"motion_takeover_observation_stale"};
inline constexpr std::string_view kMotionTakeoverOwnerMissing{"motion_takeover_owner_missing"};
inline constexpr std::string_view kMotionTakeoverPreparationFailed{"motion_takeover_preparation_failed"};
inline constexpr std::string_view kMotionTargetUnavailable{"motion_target_unavailable"};
inline constexpr std::string_view kMotionTraceStoreBusy{"motion_trace_store_busy"};
inline constexpr std::string_view kMotionTriggerWriteFailed{"motion_trigger_write_failed"};
inline constexpr std::string_view kMotionValueAboveProgramLimit{"motion_value_above_program_limit"};
inline constexpr std::string_view kMountPrimaryToolRequired{"mount_primary_tool_required"};
inline constexpr std::string_view kNativeCandidateAdapterFailure{"native_candidate_adapter_failure"};
inline constexpr std::string_view kNativeCandidateBindingInvalid{"native_candidate_binding_invalid"};
inline constexpr std::string_view kNativeCandidateGroupMismatch{"native_candidate_group_mismatch"};
inline constexpr std::string_view kNativeCandidateRequestBindingMismatch{"native_candidate_request_binding_mismatch"};
inline constexpr std::string_view kNativeCandidateRequestNumericInvalid{"native_candidate_request_numeric_invalid"};
inline constexpr std::string_view kNativeCandidateSceneFrameReceiptInvalid{"native_candidate_scene_frame_receipt_invalid"};
inline constexpr std::string_view kNativeCandidateStartStateBindingMismatch{"native_candidate_start_state_binding_mismatch"};
inline constexpr std::string_view kNativeCellRegistrationInvalid{"native_cell_registration_invalid"};
inline constexpr std::string_view kNativeDiagnosticIkUnqualified{"native_diagnostic_ik_unqualified"};
inline constexpr std::string_view kNativeDiagnosticTargetInvalid{"native_diagnostic_target_invalid"};
inline constexpr std::string_view kNativeDiagnosticTargetMissing{"native_diagnostic_target_missing"};
inline constexpr std::string_view kNativeGoalShapeInvalid{"native_goal_shape_invalid"};
inline constexpr std::string_view kNativeGoalStateCollision{"native_goal_state_collision"};
inline constexpr std::string_view kNativeGripperAliasOwnerMismatch{"native_gripper_alias_owner_mismatch"};
inline constexpr std::string_view kNativeGripperAliasReadinessMismatch{"native_gripper_alias_readiness_mismatch"};
inline constexpr std::string_view kNativeGripperAliasSetInvalid{"native_gripper_alias_set_invalid"};
inline constexpr std::string_view kNativeGripperReadinessCrossesBinding{"native_gripper_readiness_crosses_binding"};
inline constexpr std::string_view kNativeGripperReadinessDropped{"native_gripper_readiness_dropped"};
inline constexpr std::string_view kNativeGripperReadinessInvalid{"native_gripper_readiness_invalid"};
inline constexpr std::string_view kNativeGripperRetainedIdentityChanged{"native_gripper_retained_identity_changed"};
inline constexpr std::string_view kNativeGripperRouteRebindBusy{"native_gripper_route_rebind_busy"};
inline constexpr std::string_view kNativeGripperRouteRebindFailed{"native_gripper_route_rebind_failed"};
inline constexpr std::string_view kNativeGripperRouteRebindUnverified{"native_gripper_route_rebind_unverified"};
inline constexpr std::string_view kNativeGripperStateChannelBindingMismatch{"native_gripper_state_channel_binding_mismatch"};
inline constexpr std::string_view kNativeGripperStateChannelUnavailable{"native_gripper_state_channel_unavailable"};
inline constexpr std::string_view kNativeGripperStatusUnavailable{"native_gripper_status_unavailable"};
inline constexpr std::string_view kNativeGripperStopPortUnavailable{"native_gripper_stop_port_unavailable"};
inline constexpr std::string_view kNativeIkAdapterFailure{"native_ik_adapter_failure"};
inline constexpr std::string_view kNativeIkNoSolution{"native_ik_no_solution"};
inline constexpr std::string_view kNativeIkRequestInvalid{"native_ik_request_invalid"};
inline constexpr std::string_view kNativeIkResultInvalid{"native_ik_result_invalid"};
inline constexpr std::string_view kNativeIkSeedBindingMismatch{"native_ik_seed_binding_mismatch"};
inline constexpr std::string_view kNativeJointGoalBindingMismatch{"native_joint_goal_binding_mismatch"};
inline constexpr std::string_view kNativeModelDynamicsLimitsUnavailable{"native_model_dynamics_limits_unavailable"};
inline constexpr std::string_view kNativeMotionTypeUnsupported{"native_motion_type_unsupported"};
inline constexpr std::string_view kNativeMovingCartesianBlendProofUnavailable{"native_moving_cartesian_blend_proof_unavailable"};
inline constexpr std::string_view kNativeMovingConnectorUnqualified{"native_moving_connector_unqualified"};
inline constexpr std::string_view kNativeMovingIncomingLimitsViolated{"native_moving_incoming_limits_violated"};
inline constexpr std::string_view kNativeMovingPositionBoundsUnqualified{"native_moving_position_bounds_unqualified"};
inline constexpr std::string_view kNativeMovingSourceInvalid{"native_moving_source_invalid"};
inline constexpr std::string_view kNativeMovingSourceLimitsViolated{"native_moving_source_limits_violated"};
inline constexpr std::string_view kNativeProjectionInitializationFailed{"native_projection_initialization_failed"};
inline constexpr std::string_view kNativeProjectionInitializationUncertain{"native_projection_initialization_uncertain"};
inline constexpr std::string_view kNativeProjectionMaintenanceConflict{"native_projection_maintenance_conflict"};
inline constexpr std::string_view kNativeProjectionMaintenanceStale{"native_projection_maintenance_stale"};
inline constexpr std::string_view kNativeProjectionRebuildAborted{"native_projection_rebuild_aborted"};
inline constexpr std::string_view kNativeProjectionRequestFailed{"native_projection_request_failed"};
inline constexpr std::string_view kNativeProjectionResolutionFailed{"native_projection_resolution_failed"};
inline constexpr std::string_view kNativeProjectionRpcBoundExceeded{"native_projection_rpc_bound_exceeded"};
inline constexpr std::string_view kNativeRrtFailed{"native_rrt_failed"};
inline constexpr std::string_view kNativeStartFailed{"native_start_failed"};
inline constexpr std::string_view kNativeStartStateCollision{"native_start_state_collision"};
inline constexpr std::string_view kNativeTimeParameterizationFailed{"native_time_parameterization_failed"};
inline constexpr std::string_view kNativeTrajectorySampleInvalid{"native_trajectory_sample_invalid"};
inline constexpr std::string_view kNativeTrajectoryShapeInvalid{"native_trajectory_shape_invalid"};
inline constexpr std::string_view kNegativeRemainderOperand{"negative_remainder_operand"};
inline constexpr std::string_view kNestingTooDeep{"nesting_too_deep"};
inline constexpr std::string_view kNewActiveContactAfterClearStart{"new_active_contact_after_clear_start"};
inline constexpr std::string_view kNoEffect{"no_effect"};
inline constexpr std::string_view kNoFeasibleCandidate{"no_feasible_candidate"};
inline constexpr std::string_view kNoPartPickable{"no_part_pickable"};
inline constexpr std::string_view kNoRecoveryActive{"no_recovery_active"};
inline constexpr std::string_view kNodeAttemptInputsNotRecorded{"node_attempt_inputs_not_recorded"};
inline constexpr std::string_view kNodeEnvironmentProjectionInvalid{"node_environment_projection_invalid"};
inline constexpr std::string_view kNodeEnvironmentProjectionUnavailable{"node_environment_projection_unavailable"};
inline constexpr std::string_view kNodeInputUnavailable{"node_input_unavailable"};
inline constexpr std::string_view kNodeMotionPreviewUnsupported{"node_motion_preview_unsupported"};
inline constexpr std::string_view kNodeRequestInterrupted{"node_request_interrupted"};
inline constexpr std::string_view kNodeTimingUnsupported{"node_timing_unsupported"};
inline constexpr std::string_view kNonFiniteCommandCursor{"non_finite_command_cursor"};
inline constexpr std::string_view kNonFiniteResult{"non_finite_result"};
inline constexpr std::string_view kObjectAlreadyExists{"object_already_exists"};
inline constexpr std::string_view kObjectNotFound{"object_not_found"};
inline constexpr std::string_view kObservationChannelMissing{"observation_channel_missing"};
inline constexpr std::string_view kObservationExpiredBeforeDelivery{"observation_expired_before_delivery"};
inline constexpr std::string_view kObservationFailed{"observation_failed"};
inline constexpr std::string_view kObserveRenderUnavailable{"observe_render_unavailable"};
inline constexpr std::string_view kObservedMoveConfigurationChanged{"observed_move_configuration_changed"};
inline constexpr std::string_view kObservedMoveFrameMismatch{"observed_move_frame_mismatch"};
inline constexpr std::string_view kObservedMoveNodeUnsupported{"observed_move_node_unsupported"};
inline constexpr std::string_view kObservedMoveRoleMissing{"observed_move_role_missing"};
inline constexpr std::string_view kObservedMoveTargetUnavailable{"observed_move_target_unavailable"};
inline constexpr std::string_view kObservedMoveTargetUnbound{"observed_move_target_unbound"};
inline constexpr std::string_view kObservedMoveUnavailable{"observed_move_unavailable"};
inline constexpr std::string_view kObservedSceneObjectIneligible{"observed_scene_object_ineligible"};
inline constexpr std::string_view kObservedSceneShapeUnsupported{"observed_scene_shape_unsupported"};
inline constexpr std::string_view kObservedSceneUnavailable{"observed_scene_unavailable"};
inline constexpr std::string_view kObservedStateAuthorityNotMeasured{"observed_state_authority_not_measured"};
inline constexpr std::string_view kObservedStateNotAtRest{"observed_state_not_at_rest"};
inline constexpr std::string_view kObservedStateUnavailable{"observed_state_unavailable"};
inline constexpr std::string_view kOccupancyMapPlannerBoundExceeded{"occupancy_map_planner_bound_exceeded"};
inline constexpr std::string_view kOccupancyMapPlannerEncodingFailed{"occupancy_map_planner_encoding_failed"};
inline constexpr std::string_view kOccupancyMapPreviousStillRead{"occupancy_map_previous_still_read"};
inline constexpr std::string_view kOperationAdmissionOutcomeUnknown{"operation_admission_outcome_unknown"};
inline constexpr std::string_view kOperationCancelledPreDispatch{"operation_cancelled_pre_dispatch"};
inline constexpr std::string_view kOperationCapacityFull{"operation_capacity_full"};
inline constexpr std::string_view kOperationControlAttributionInvalid{"operation_control_attribution_invalid"};
inline constexpr std::string_view kOperationControlBusy{"operation_control_busy"};
inline constexpr std::string_view kOperationControlReasonInvalid{"operation_control_reason_invalid"};
inline constexpr std::string_view kOperationControlRequestContextInvalid{"operation_control_request_context_invalid"};
inline constexpr std::string_view kOperationControlScopeInvalid{"operation_control_scope_invalid"};
inline constexpr std::string_view kOperationControlSuperseded{"operation_control_superseded"};
inline constexpr std::string_view kOperationControlTargetInvalid{"operation_control_target_invalid"};
inline constexpr std::string_view kOperationFailed{"operation_failed"};
inline constexpr std::string_view kOperationInterrupted{"operation_interrupted"};
inline constexpr std::string_view kOperationInterventionRequired{"operation_intervention_required"};
inline constexpr std::string_view kOperationJournalBusy{"operation_journal_busy"};
inline constexpr std::string_view kOperationJournalClockFailure{"operation_journal_clock_failure"};
inline constexpr std::string_view kOperationJournalClosed{"operation_journal_closed"};
inline constexpr std::string_view kOperationJournalConfigurationInvalid{"operation_journal_configuration_invalid"};
inline constexpr std::string_view kOperationJournalCorrupt{"operation_journal_corrupt"};
inline constexpr std::string_view kOperationJournalEventQueryInvalid{"operation_journal_event_query_invalid"};
inline constexpr std::string_view kOperationJournalException{"operation_journal_exception"};
inline constexpr std::string_view kOperationJournalInternalFailure{"operation_journal_internal_failure"};
inline constexpr std::string_view kOperationJournalPathInvalid{"operation_journal_path_invalid"};
inline constexpr std::string_view kOperationJournalPayloadUnsupported{"operation_journal_payload_unsupported"};
inline constexpr std::string_view kOperationJournalRecordInvalid{"operation_journal_record_invalid"};
inline constexpr std::string_view kOperationJournalRecordTooLarge{"operation_journal_record_too_large"};
inline constexpr std::string_view kOperationJournalRecordsLost{"operation_journal_records_lost"};
inline constexpr std::string_view kOperationJournalStartInvalid{"operation_journal_start_invalid"};
inline constexpr std::string_view kOperationJournalStorageFailure{"operation_journal_storage_failure"};
inline constexpr std::string_view kOperationJournalStorageForeign{"operation_journal_storage_foreign"};
inline constexpr std::string_view kOperationJournalStorageUnsupported{"operation_journal_storage_unsupported"};
inline constexpr std::string_view kOperationNotResident{"operation_not_resident"};
inline constexpr std::string_view kOperationRecoveryInvalid{"operation_recovery_invalid"};
inline constexpr std::string_view kOperationRecoveryOutcomeUnresolved{"operation_recovery_outcome_unresolved"};
inline constexpr std::string_view kOperationRecoveryStale{"operation_recovery_stale"};
inline constexpr std::string_view kOperationResetFailed{"operation_reset_failed"};
inline constexpr std::string_view kOperationResourceGenerationExhausted{"operation_resource_generation_exhausted"};
inline constexpr std::string_view kOperationStopped{"operation_stopped"};
inline constexpr std::string_view kOperatorAlarmAcknowledgeAllConfirmationRequired{"operator_alarm_acknowledge_all_confirmation_required"};
inline constexpr std::string_view kOperatorAlarmAcknowledgeAllDuplicateMember{"operator_alarm_acknowledge_all_duplicate_member"};
inline constexpr std::string_view kOperatorAlarmAcknowledgeAllMembersInvalid{"operator_alarm_acknowledge_all_members_invalid"};
inline constexpr std::string_view kOperatorAlarmAcknowledgementConfirmationRequired{"operator_alarm_acknowledgement_confirmation_required"};
inline constexpr std::string_view kOperatorAlarmAcknowledgementReasonRequired{"operator_alarm_acknowledgement_reason_required"};
inline constexpr std::string_view kOperatorAlarmActivationStale{"operator_alarm_activation_stale"};
inline constexpr std::string_view kOperatorAlarmAttentionCellMismatch{"operator_alarm_attention_cell_mismatch"};
inline constexpr std::string_view kOperatorAlarmAttentionConflict{"operator_alarm_attention_conflict"};
inline constexpr std::string_view kOperatorAlarmAttentionHostMismatch{"operator_alarm_attention_host_mismatch"};
inline constexpr std::string_view kOperatorAlarmAttentionStale{"operator_alarm_attention_stale"};
inline constexpr std::string_view kOperatorAlarmCatalogUnavailable{"operator_alarm_catalog_unavailable"};
inline constexpr std::string_view kOperatorAlarmClearQualityUnknown{"operator_alarm_clear_quality_unknown"};
inline constexpr std::string_view kOperatorAlarmClockInvalid{"operator_alarm_clock_invalid"};
inline constexpr std::string_view kOperatorAlarmConditionCapacityExhausted{"operator_alarm_condition_capacity_exhausted"};
inline constexpr std::string_view kOperatorAlarmConditionIdentityMismatch{"operator_alarm_condition_identity_mismatch"};
inline constexpr std::string_view kOperatorAlarmConditionUpdateInvalid{"operator_alarm_condition_update_invalid"};
inline constexpr std::string_view kOperatorAlarmConfigurationInvalid{"operator_alarm_configuration_invalid"};
inline constexpr std::string_view kOperatorAlarmDefinitionMismatch{"operator_alarm_definition_mismatch"};
inline constexpr std::string_view kOperatorAlarmDefinitionUnknown{"operator_alarm_definition_unknown"};
inline constexpr std::string_view kOperatorAlarmIdentityExhausted{"operator_alarm_identity_exhausted"};
inline constexpr std::string_view kOperatorAlarmInterlockActive{"operator_alarm_interlock_active"};
inline constexpr std::string_view kOperatorAlarmLimitInvalid{"operator_alarm_limit_invalid"};
inline constexpr std::string_view kOperatorAlarmMembershipMismatch{"operator_alarm_membership_mismatch"};
inline constexpr std::string_view kOperatorAlarmMetricsInvalid{"operator_alarm_metrics_invalid"};
inline constexpr std::string_view kOperatorAlarmNotFound{"operator_alarm_not_found"};
inline constexpr std::string_view kOperatorAlarmOrderingInvalid{"operator_alarm_ordering_invalid"};
inline constexpr std::string_view kOperatorAlarmOwnerGenerationStale{"operator_alarm_owner_generation_stale"};
inline constexpr std::string_view kOperatorAlarmRecordRevisionStale{"operator_alarm_record_revision_stale"};
inline constexpr std::string_view kOperatorAlarmResourceRegistryUnavailable{"operator_alarm_resource_registry_unavailable"};
inline constexpr std::string_view kOperatorAlarmScopeInactive{"operator_alarm_scope_inactive"};
inline constexpr std::string_view kOperatorAlarmScopeInvalid{"operator_alarm_scope_invalid"};
inline constexpr std::string_view kOperatorAlarmSourceAdapterMismatch{"operator_alarm_source_adapter_mismatch"};
inline constexpr std::string_view kOperatorAlarmSourceAdapterUnknown{"operator_alarm_source_adapter_unknown"};
inline constexpr std::string_view kOperatorAlarmSourceAuthorityConflict{"operator_alarm_source_authority_conflict"};
inline constexpr std::string_view kOperatorAlarmSourceEpochConflict{"operator_alarm_source_epoch_conflict"};
inline constexpr std::string_view kOperatorAlarmSourceEpochStale{"operator_alarm_source_epoch_stale"};
inline constexpr std::string_view kOperatorAlarmSourceRefreshOverdue{"operator_alarm_source_refresh_overdue"};
inline constexpr std::string_view kOperatorAlarmSourceRegistrationConflict{"operator_alarm_source_registration_conflict"};
inline constexpr std::string_view kOperatorAlarmSourceSequenceConflict{"operator_alarm_source_sequence_conflict"};
inline constexpr std::string_view kOperatorAlarmSourceSequenceStale{"operator_alarm_source_sequence_stale"};
inline constexpr std::string_view kOperatorAlarmSourceUnregistered{"operator_alarm_source_unregistered"};
inline constexpr std::string_view kOperatorAlarmStateFilterInvalid{"operator_alarm_state_filter_invalid"};
inline constexpr std::string_view kOperatorAlarmStateUnavailable{"operator_alarm_state_unavailable"};
inline constexpr std::string_view kOperatorAlarmValueInvalid{"operator_alarm_value_invalid"};
inline constexpr std::string_view kOperatorChoiceFailed{"operator_choice_failed"};
inline constexpr std::string_view kOperatorConfigurationInvalid{"operator_configuration_invalid"};
inline constexpr std::string_view kOperatorInterventionRequired{"operator_intervention_required"};
inline constexpr std::string_view kOperatorStopRequiresOwnerRecovery{"operator_stop_requires_owner_recovery"};
inline constexpr std::string_view kOrderedContactRuleFinalizeException{"ordered_contact_rule_finalize_exception"};
inline constexpr std::string_view kOrderedContactSummaryCoverageMismatch{"ordered_contact_summary_coverage_mismatch"};
inline constexpr std::string_view kOrderedContactSummaryInvalid{"ordered_contact_summary_invalid"};
inline constexpr std::string_view kOrderedContactSummaryMissing{"ordered_contact_summary_missing"};
inline constexpr std::string_view kOrderedContactSummaryStateMismatch{"ordered_contact_summary_state_mismatch"};
inline constexpr std::string_view kOwnerCancellationFailed{"owner_cancellation_failed"};
inline constexpr std::string_view kOwnerEstopActive{"owner_estop_active"};
inline constexpr std::string_view kOwnerNotPrepared{"owner_not_prepared"};
inline constexpr std::string_view kOwnerNotReady{"owner_not_ready"};
inline constexpr std::string_view kOwnerOutputRejected{"owner_output_rejected"};
inline constexpr std::string_view kOwnerProjectionInvalid{"owner_projection_invalid"};
inline constexpr std::string_view kOwnerRebindStageInvalid{"owner_rebind_stage_invalid"};
inline constexpr std::string_view kOwnerRequestFailed{"owner_request_failed"};
inline constexpr std::string_view kOwnerResponseRejected{"owner_response_rejected"};
inline constexpr std::string_view kOwnerResultInvalid{"owner_result_invalid"};
inline constexpr std::string_view kOwnerStopIdentityMissing{"owner_stop_identity_missing"};
inline constexpr std::string_view kOwnerUnavailable{"owner_unavailable"};
inline constexpr std::string_view kPackageAggregateMismatch{"package_aggregate_mismatch"};
inline constexpr std::string_view kPackageAggregateUnavailable{"package_aggregate_unavailable"};
inline constexpr std::string_view kParametricToolExportFormatUnsupported{"parametric_tool_export_format_unsupported"};
inline constexpr std::string_view kParametricToolInvalid{"parametric_tool_invalid"};
inline constexpr std::string_view kParametricToolKindUnsupported{"parametric_tool_kind_unsupported"};
inline constexpr std::string_view kParametricToolMeshUnavailable{"parametric_tool_mesh_unavailable"};
inline constexpr std::string_view kParametricToolSweptSpaceUnsupported{"parametric_tool_swept_space_unsupported"};
inline constexpr std::string_view kPartNotListed{"part_not_listed"};
inline constexpr std::string_view kPathEmpty{"path_empty"};
inline constexpr std::string_view kPathIndexInvalid{"path_index_invalid"};
inline constexpr std::string_view kPathNameInvalid{"path_name_invalid"};
inline constexpr std::string_view kPathRateLimitExceeded{"path_rate_limit_exceeded"};
inline constexpr std::string_view kPathSyntaxInvalid{"path_syntax_invalid"};
inline constexpr std::string_view kPathTooDeep{"path_too_deep"};
inline constexpr std::string_view kPathTooLong{"path_too_long"};
inline constexpr std::string_view kPeerClosed{"peer_closed"};
inline constexpr std::string_view kPenetrationIncreased{"penetration_increased"};
inline constexpr std::string_view kPerceptionCameraUnavailable{"perception_camera_unavailable"};
inline constexpr std::string_view kPerceptionConfigurationInvalid{"perception_configuration_invalid"};
inline constexpr std::string_view kPersistentKeyAccessConflict{"persistent_key_access_conflict"};
inline constexpr std::string_view kPersistentKeyActivationUnavailable{"persistent_key_activation_unavailable"};
inline constexpr std::string_view kPersistentKeyNotFound{"persistent_key_not_found"};
inline constexpr std::string_view kPersistentKeyProgramStale{"persistent_key_program_stale"};
inline constexpr std::string_view kPersistentKeyProgramUnavailable{"persistent_key_program_unavailable"};
inline constexpr std::string_view kPersistentKeyRegisterUnavailable{"persistent_key_register_unavailable"};
inline constexpr std::string_view kPersistentKeyRegisterVersionUnsupported{"persistent_key_register_version_unsupported"};
inline constexpr std::string_view kPersistentKeyRequestReplayed{"persistent_key_request_replayed"};
inline constexpr std::string_view kPersistentKeyRunConflict{"persistent_key_run_conflict"};
inline constexpr std::string_view kPersistentKeyScenarioConflict{"persistent_key_scenario_conflict"};
inline constexpr std::string_view kPersistentKeyStorageUnavailable{"persistent_key_storage_unavailable"};
inline constexpr std::string_view kPersistentKeyValueInvalid{"persistent_key_value_invalid"};
inline constexpr std::string_view kPersistentKeyValuesStale{"persistent_key_values_stale"};
inline constexpr std::string_view kPhysicalControlPathMissing{"physical_control_path_missing"};
inline constexpr std::string_view kPhysicalParticipantsReadFailed{"physical_participants_read_failed"};
inline constexpr std::string_view kPickPlacePlanningOwnerUnavailable{"pick_place_planning_owner_unavailable"};
inline constexpr std::string_view kPlanChanged{"plan_changed"};
inline constexpr std::string_view kPlanPreviewUnavailable{"plan_preview_unavailable"};
inline constexpr std::string_view kPlanResultXorInvalid{"plan_result_xor_invalid"};
inline constexpr std::string_view kPlannedMaintenanceAdmissionNotClosed{"planned_maintenance_admission_not_closed"};
inline constexpr std::string_view kPlannedMaintenanceInProgress{"planned_maintenance_in_progress"};
inline constexpr std::string_view kPlannedMaintenanceInitializationFailed{"planned_maintenance_initialization_failed"};
inline constexpr std::string_view kPlannedMaintenanceIntentInvalid{"planned_maintenance_intent_invalid"};
inline constexpr std::string_view kPlannedMaintenanceInterrupted{"planned_maintenance_interrupted"};
inline constexpr std::string_view kPlannedMaintenancePlanUnavailable{"planned_maintenance_plan_unavailable"};
inline constexpr std::string_view kPlannedMaintenancePredecessorMismatch{"planned_maintenance_predecessor_mismatch"};
inline constexpr std::string_view kPlannedMaintenancePredecessorStale{"planned_maintenance_predecessor_stale"};
inline constexpr std::string_view kPlannedMaintenanceResultInvalid{"planned_maintenance_result_invalid"};
inline constexpr std::string_view kPlannerWorkerExited{"planner_worker_exited"};
inline constexpr std::string_view kPlanningCancelledByInterrupt{"planning_cancelled_by_interrupt"};
inline constexpr std::string_view kPlanningContractUnavailable{"planning_contract_unavailable"};
inline constexpr std::string_view kPlanningFailed{"planning_failed"};
inline constexpr std::string_view kPlanningJobExists{"planning_job_exists"};
inline constexpr std::string_view kPlanningJobUnfinished{"planning_job_unfinished"};
inline constexpr std::string_view kPlanningJobUnknown{"planning_job_unknown"};
inline constexpr std::string_view kPlanningSceneProjectionNotConverged{"planning_scene_projection_not_converged"};
inline constexpr std::string_view kPlanningSceneSynchronizationFailed{"planning_scene_synchronization_failed"};
inline constexpr std::string_view kPlanningSceneSynchronizerTargetMissing{"planning_scene_synchronizer_target_missing"};
inline constexpr std::string_view kPlanningTimeout{"planning_timeout"};
inline constexpr std::string_view kPneumaticIoPresetsCoincident{"pneumatic_io_presets_coincident"};
inline constexpr std::string_view kPneumaticIoUnsupportedOnIsaac{"pneumatic_io_unsupported_on_isaac"};
inline constexpr std::string_view kPneumaticRouteUnavailable{"pneumatic_route_unavailable"};
inline constexpr std::string_view kPointcloudCellIdentityMismatch{"pointcloud_cell_identity_mismatch"};
inline constexpr std::string_view kPointcloudMediaTypeInvalid{"pointcloud_media_type_invalid"};
inline constexpr std::string_view kPointcloudObservationInvalid{"pointcloud_observation_invalid"};
inline constexpr std::string_view kPointcloudPacketOversized{"pointcloud_packet_oversized"};
inline constexpr std::string_view kPointcloudSceneOwnerStale{"pointcloud_scene_owner_stale"};
inline constexpr std::string_view kPointcloudSceneOwnerUnavailable{"pointcloud_scene_owner_unavailable"};
inline constexpr std::string_view kPointcloudSequenceConflict{"pointcloud_sequence_conflict"};
inline constexpr std::string_view kPointcloudSequenceRegressed{"pointcloud_sequence_regressed"};
inline constexpr std::string_view kPointcloudSourceOwnerMismatch{"pointcloud_source_owner_mismatch"};
inline constexpr std::string_view kPointcloudStreamGenerationRegressed{"pointcloud_stream_generation_regressed"};
inline constexpr std::string_view kPortOccupied{"port_occupied"};
inline constexpr std::string_view kPoseFrameMismatch{"pose_frame_mismatch"};
inline constexpr std::string_view kPoseIndexUnknown{"pose_index_unknown"};
inline constexpr std::string_view kPoseMissing{"pose_missing"};
inline constexpr std::string_view kPoseObserverCellMismatch{"pose_observer_cell_mismatch"};
inline constexpr std::string_view kPoseSourceApplyFailed{"pose_source_apply_failed"};
inline constexpr std::string_view kPoseSourceConfigInvalid{"pose_source_config_invalid"};
inline constexpr std::string_view kPoseSourceExited{"pose_source_exited"};
inline constexpr std::string_view kPosesNotPlanned{"poses_not_planned"};
inline constexpr std::string_view kPredecessorHandoverFailed{"predecessor_handover_failed"};
inline constexpr std::string_view kPrepareParticipantResultIdentityInvalid{"prepare_participant_result_identity_invalid"};
inline constexpr std::string_view kPrepareParticipantResultPresenceInvalid{"prepare_participant_result_presence_invalid"};
inline constexpr std::string_view kPrepareParticipantResultStateInvalid{"prepare_participant_result_state_invalid"};
inline constexpr std::string_view kPreparedActivationMismatch{"prepared_activation_mismatch"};
inline constexpr std::string_view kPreparedActivationUnverified{"prepared_activation_unverified"};
inline constexpr std::string_view kPreparedContractConflict{"prepared_contract_conflict"};
inline constexpr std::string_view kPreparedDispatchMembershipInvalid{"prepared_dispatch_membership_invalid"};
inline constexpr std::string_view kPreparedExecutionHandleMembershipMismatch{"prepared_execution_handle_membership_mismatch"};
inline constexpr std::string_view kPreparedExecutionHandleObserverMissing{"prepared_execution_handle_observer_missing"};
inline constexpr std::string_view kPreparedExecutionHandleRequestIdentityInvalid{"prepared_execution_handle_request_identity_invalid"};
inline constexpr std::string_view kPreparedExecutionStale{"prepared_execution_stale"};
inline constexpr std::string_view kPreparedMotionCancelledPreDispatch{"prepared_motion_cancelled_pre_dispatch"};
inline constexpr std::string_view kPreparedMotionEvidenceInvalid{"prepared_motion_evidence_invalid"};
inline constexpr std::string_view kPreparedOperationParticipantInvalid{"prepared_operation_participant_invalid"};
inline constexpr std::string_view kPreparedParticipantBackendActivationSetIdMismatch{"prepared_participant_backend_activation_set_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendActiveConfigurationGenerationMismatch{"prepared_participant_backend_active_configuration_generation_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendActiveConfigurationIdMismatch{"prepared_participant_backend_active_configuration_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendCapabilityIdMismatch{"prepared_participant_backend_capability_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendCapabilityProviderMismatch{"prepared_participant_backend_capability_provider_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendCapabilityRevisionMismatch{"prepared_participant_backend_capability_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendCommandTargetIdMismatch{"prepared_participant_backend_command_target_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendComponentIdMismatch{"prepared_participant_backend_component_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendComponentTypeIdMismatch{"prepared_participant_backend_component_type_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendComponentTypeRevisionMismatch{"prepared_participant_backend_component_type_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendControlBindingIdMismatch{"prepared_participant_backend_control_binding_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendControlBindingRevisionMismatch{"prepared_participant_backend_control_binding_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendControlDomainIdMismatch{"prepared_participant_backend_control_domain_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendControlDomainRevisionMismatch{"prepared_participant_backend_control_domain_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendControlProviderMismatch{"prepared_participant_backend_control_provider_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendControlRouteIdMismatch{"prepared_participant_backend_control_route_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendControllerTopologyIdMismatch{"prepared_participant_backend_controller_topology_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendFrameBindingsMismatch{"prepared_participant_backend_frame_bindings_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendGraphRevisionMismatch{"prepared_participant_backend_graph_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendInterfaceContractIdMismatch{"prepared_participant_backend_interface_contract_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendInterfaceRevisionMismatch{"prepared_participant_backend_interface_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendModelBindingsMismatch{"prepared_participant_backend_model_bindings_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendProgramBindingIdMismatch{"prepared_participant_backend_program_binding_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendProgramRevisionMismatch{"prepared_participant_backend_program_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendResourcesMismatch{"prepared_participant_backend_resources_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendRetainedBundleIdMismatch{"prepared_participant_backend_retained_bundle_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendRuntimeUnitEpochsMismatch{"prepared_participant_backend_runtime_unit_epochs_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendShapeInvalid{"prepared_participant_backend_shape_invalid"};
inline constexpr std::string_view kPreparedParticipantBackendStopEvidencePolicyIdMismatch{"prepared_participant_backend_stop_evidence_policy_id_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendStopEvidencePolicyRevisionMismatch{"prepared_participant_backend_stop_evidence_policy_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendStopPlanMismatch{"prepared_participant_backend_stop_plan_mismatch"};
inline constexpr std::string_view kPreparedParticipantBackendTopologyRevisionMismatch{"prepared_participant_backend_topology_revision_mismatch"};
inline constexpr std::string_view kPreparedParticipantStopPlanInvalid{"prepared_participant_stop_plan_invalid"};
inline constexpr std::string_view kPreparedPlanRequestEncodingInvalid{"prepared_plan_request_encoding_invalid"};
inline constexpr std::string_view kPreparedPlanningEvidenceEncodingInvalid{"prepared_planning_evidence_encoding_invalid"};
inline constexpr std::string_view kPreparedPlanningValueInvalid{"prepared_planning_value_invalid"};
inline constexpr std::string_view kPreparedReplacementConflict{"prepared_replacement_conflict"};
inline constexpr std::string_view kPreparedReplacementStale{"prepared_replacement_stale"};
inline constexpr std::string_view kPreparedStartStateEncodingInvalid{"prepared_start_state_encoding_invalid"};
inline constexpr std::string_view kPreparedTrajectoryEncodingInvalid{"prepared_trajectory_encoding_invalid"};
inline constexpr std::string_view kPreparedValidationEvidenceEncodingInvalid{"prepared_validation_evidence_encoding_invalid"};
inline constexpr std::string_view kPreviewFailed{"preview_failed"};
inline constexpr std::string_view kPrincipalIdMissing{"principal_id_missing"};
inline constexpr std::string_view kProcessIdentityUnavailable{"process_identity_unavailable"};
inline constexpr std::string_view kProcessIncarnationLimitExceeded{"process_incarnation_limit_exceeded"};
inline constexpr std::string_view kProcessIncarnationReused{"process_incarnation_reused"};
inline constexpr std::string_view kProcessInventoryOwnerChanging{"process_inventory_owner_changing"};
inline constexpr std::string_view kProcessObservationSequenceConflict{"process_observation_sequence_conflict"};
inline constexpr std::string_view kProcessObservationSequenceRegressed{"process_observation_sequence_regressed"};
inline constexpr std::string_view kProcessObserverSessionLimitExceeded{"process_observer_session_limit_exceeded"};
inline constexpr std::string_view kProcessObserverSessionNotActive{"process_observer_session_not_active"};
inline constexpr std::string_view kProcessObserverSessionRetired{"process_observer_session_retired"};
inline constexpr std::string_view kProcessObserverSessionReused{"process_observer_session_reused"};
inline constexpr std::string_view kProcessPresenceRuntimeUnitUndeclared{"process_presence_runtime_unit_undeclared"};
inline constexpr std::string_view kProcessPresenceStale{"process_presence_stale"};
inline constexpr std::string_view kProgramActivationInvalid{"program_activation_invalid"};
inline constexpr std::string_view kProgramAppliedChanged{"program_applied_changed"};
inline constexpr std::string_view kProgramAppliedNonExecutable{"program_applied_non_executable"};
inline constexpr std::string_view kProgramAppliedSelectionInvalid{"program_applied_selection_invalid"};
inline constexpr std::string_view kProgramAppliedSelectionNotActive{"program_applied_selection_not_active"};
inline constexpr std::string_view kProgramAppliedSelectionNotFound{"program_applied_selection_not_found"};
inline constexpr std::string_view kProgramAppliedSelectionUnavailable{"program_applied_selection_unavailable"};
inline constexpr std::string_view kProgramApplyConfirmationRequired{"program_apply_confirmation_required"};
inline constexpr std::string_view kProgramApplyNothingToApply{"program_apply_nothing_to_apply"};
inline constexpr std::string_view kProgramApplyResponseInvalid{"program_apply_response_invalid"};
inline constexpr std::string_view kProgramApplyUnavailable{"program_apply_unavailable"};
inline constexpr std::string_view kProgramArtifactChanged{"program_artifact_changed"};
inline constexpr std::string_view kProgramArtifactInvalid{"program_artifact_invalid"};
inline constexpr std::string_view kProgramArtifactNotFound{"program_artifact_not_found"};
inline constexpr std::string_view kProgramArtifactPathInvalid{"program_artifact_path_invalid"};
inline constexpr std::string_view kProgramArtifactPermissionDenied{"program_artifact_permission_denied"};
inline constexpr std::string_view kProgramArtifactReadFailed{"program_artifact_read_failed"};
inline constexpr std::string_view kProgramArtifactRootsUnavailable{"program_artifact_roots_unavailable"};
inline constexpr std::string_view kProgramArtifactSuffixInvalid{"program_artifact_suffix_invalid"};
inline constexpr std::string_view kProgramArtifactValidationFailed{"program_artifact_validation_failed"};
inline constexpr std::string_view kProgramAssistantUnavailable{"program_assistant_unavailable"};
inline constexpr std::string_view kProgramBbkeyPublicationFailed{"program_bbkey_publication_failed"};
inline constexpr std::string_view kProgramCaptureResolutionFailed{"program_capture_resolution_failed"};
inline constexpr std::string_view kProgramControlSourceUnavailable{"program_control_source_unavailable"};
inline constexpr std::string_view kProgramControlStateSynchronizing{"program_control_state_synchronizing"};
inline constexpr std::string_view kProgramCycleProjectionInvalid{"program_cycle_projection_invalid"};
inline constexpr std::string_view kProgramCycleProjectionUnavailable{"program_cycle_projection_unavailable"};
inline constexpr std::string_view kProgramCycleReconciliationRequired{"program_cycle_reconciliation_required"};
inline constexpr std::string_view kProgramCycleResetFailed{"program_cycle_reset_failed"};
inline constexpr std::string_view kProgramCycleResetPersistentKeysFailed{"program_cycle_reset_persistent_keys_failed"};
inline constexpr std::string_view kProgramCycleResetPositionUnavailable{"program_cycle_reset_position_unavailable"};
inline constexpr std::string_view kProgramCycleResetRequired{"program_cycle_reset_required"};
inline constexpr std::string_view kProgramCycleResetScenePreparationFailed{"program_cycle_reset_scene_preparation_failed"};
inline constexpr std::string_view kProgramCycleResetStale{"program_cycle_reset_stale"};
inline constexpr std::string_view kProgramCycleStateIdleAfterReset{"program_cycle_state_idle_after_reset"};
inline constexpr std::string_view kProgramCycleStateResetting{"program_cycle_state_resetting"};
inline constexpr std::string_view kProgramCycleStateRunning{"program_cycle_state_running"};
inline constexpr std::string_view kProgramCycleStateStarting{"program_cycle_state_starting"};
inline constexpr std::string_view kProgramCycleStateTerminalAwaitingReset{"program_cycle_state_terminal_awaiting_reset"};
inline constexpr std::string_view kProgramEndEffectorTcpUnavailable{"program_end_effector_tcp_unavailable"};
inline constexpr std::string_view kProgramEngineInternalError{"program_engine_internal_error"};
inline constexpr std::string_view kProgramEngineRequestInvalid{"program_engine_request_invalid"};
inline constexpr std::string_view kProgramEngineSilent{"program_engine_silent"};
inline constexpr std::string_view kProgramExecutionOwnerUnavailable{"program_execution_owner_unavailable"};
inline constexpr std::string_view kProgramExecutionPolicyUnsupported{"program_execution_policy_unsupported"};
inline constexpr std::string_view kProgramFormatUnsupported{"program_format_unsupported"};
inline constexpr std::string_view kProgramHaltReleaseStale{"program_halt_release_stale"};
inline constexpr std::string_view kProgramMotionBindingStale{"program_motion_binding_stale"};
inline constexpr std::string_view kProgramMotionLimitConflict{"program_motion_limit_conflict"};
inline constexpr std::string_view kProgramMotionResumeIncomplete{"program_motion_resume_incomplete"};
inline constexpr std::string_view kProgramMotionRunning{"program_motion_running"};
inline constexpr std::string_view kProgramNodeAvailabilityIncompatible{"program_node_availability_incompatible"};
inline constexpr std::string_view kProgramNodeAvailabilityStale{"program_node_availability_stale"};
inline constexpr std::string_view kProgramNodeFailed{"program_node_failed"};
inline constexpr std::string_view kProgramNodeInterrupted{"program_node_interrupted"};
inline constexpr std::string_view kProgramNodeInvalid{"program_node_invalid"};
inline constexpr std::string_view kProgramNodePreviewAttemptStale{"program_node_preview_attempt_stale"};
inline constexpr std::string_view kProgramNodePreviewBusy{"program_node_preview_busy"};
inline constexpr std::string_view kProgramNodePreviewIdentityStale{"program_node_preview_identity_stale"};
inline constexpr std::string_view kProgramNodePreviewInputInvalid{"program_node_preview_input_invalid"};
inline constexpr std::string_view kProgramNodeStopFenceActive{"program_node_stop_fence_active"};
inline constexpr std::string_view kProgramNotBuilt{"program_not_built"};
inline constexpr std::string_view kProgramNotExecutable{"program_not_executable"};
inline constexpr std::string_view kProgramNotSelected{"program_not_selected"};
inline constexpr std::string_view kProgramRecordsFrameInvalid{"program_records_frame_invalid"};
inline constexpr std::string_view kProgramReferenceTypeInvalid{"program_reference_type_invalid"};
inline constexpr std::string_view kProgramReferenceValidationFailed{"program_reference_validation_failed"};
inline constexpr std::string_view kProgramResetPositionCancelled{"program_reset_position_cancelled"};
inline constexpr std::string_view kProgramResetPositionTimeout{"program_reset_position_timeout"};
inline constexpr std::string_view kProgramResetPositionUnavailable{"program_reset_position_unavailable"};
inline constexpr std::string_view kProgramRevertNothingToRevert{"program_revert_nothing_to_revert"};
inline constexpr std::string_view kProgramRunAdmissionFailed{"program_run_admission_failed"};
inline constexpr std::string_view kProgramRunAppliedSelectionStale{"program_run_applied_selection_stale"};
inline constexpr std::string_view kProgramRunDraftAppliedMismatch{"program_run_draft_applied_mismatch"};
inline constexpr std::string_view kProgramRunEndRequestAttributionInvalid{"program_run_end_request_attribution_invalid"};
inline constexpr std::string_view kProgramRunEndRequestContextInvalid{"program_run_end_request_context_invalid"};
inline constexpr std::string_view kProgramRunEndRunInvalid{"program_run_end_run_invalid"};
inline constexpr std::string_view kProgramRunIndexRequestInvalid{"program_run_index_request_invalid"};
inline constexpr std::string_view kProgramRunNotFound{"program_run_not_found"};
inline constexpr std::string_view kProgramRunPathInvalid{"program_run_path_invalid"};
inline constexpr std::string_view kProgramRunRecoveryFenceUnavailable{"program_run_recovery_fence_unavailable"};
inline constexpr std::string_view kProgramRunRequestConflict{"program_run_request_conflict"};
inline constexpr std::string_view kProgramRunStartedThenFailed{"program_run_started_then_failed"};
inline constexpr std::string_view kProgramRunStateFailed{"program_run_state_failed"};
inline constexpr std::string_view kProgramRunStateHalted{"program_run_state_halted"};
inline constexpr std::string_view kProgramRunStateHalting{"program_run_state_halting"};
inline constexpr std::string_view kProgramRunStateInterventionRequired{"program_run_state_intervention_required"};
inline constexpr std::string_view kProgramRunStateRunning{"program_run_state_running"};
inline constexpr std::string_view kProgramRunStateStopped{"program_run_state_stopped"};
inline constexpr std::string_view kProgramRunStateStopping{"program_run_state_stopping"};
inline constexpr std::string_view kProgramRunStateSucceeded{"program_run_state_succeeded"};
inline constexpr std::string_view kProgramRunStateUnavailable{"program_run_state_unavailable"};
inline constexpr std::string_view kProgramRunStopFailed{"program_run_stop_failed"};
inline constexpr std::string_view kProgramRunStopFenceActive{"program_run_stop_fence_active"};
inline constexpr std::string_view kProgramRunnerConfigurationInvalid{"program_runner_configuration_invalid"};
inline constexpr std::string_view kProgramRunnerContactLost{"program_runner_contact_lost"};
inline constexpr std::string_view kProgramRunnerManagerLivenessUnavailable{"program_runner_manager_liveness_unavailable"};
inline constexpr std::string_view kProgramRunnerRequestBodyOversized{"program_runner_request_body_oversized"};
inline constexpr std::string_view kProgramRunnerResponseInvalid{"program_runner_response_invalid"};
inline constexpr std::string_view kProgramRunnerResponseOversized{"program_runner_response_oversized"};
inline constexpr std::string_view kProgramRunnerSocketUnavailable{"program_runner_socket_unavailable"};
inline constexpr std::string_view kProgramRunnerUnavailable{"program_runner_unavailable"};
inline constexpr std::string_view kProgramRuntimeControlOutcomeUnknown{"program_runtime_control_outcome_unknown"};
inline constexpr std::string_view kProgramRuntimeControlStale{"program_runtime_control_stale"};
inline constexpr std::string_view kProgramRuntimeOwnerUnavailable{"program_runtime_owner_unavailable"};
inline constexpr std::string_view kProgramRuntimeRetryForbiddenByPolicy{"program_runtime_retry_forbidden_by_policy"};
inline constexpr std::string_view kProgramRuntimeRetryLimitReached{"program_runtime_retry_limit_reached"};
inline constexpr std::string_view kProgramScenePreparationFailed{"program_scene_preparation_failed"};
inline constexpr std::string_view kProgramScenePreparationInvalid{"program_scene_preparation_invalid"};
inline constexpr std::string_view kProgramSelectionInvalid{"program_selection_invalid"};
inline constexpr std::string_view kProgramSelectionNotReleasable{"program_selection_not_releasable"};
inline constexpr std::string_view kProgramSelectionRecoveryRequired{"program_selection_recovery_required"};
inline constexpr std::string_view kProgramSelectionRevisionStale{"program_selection_revision_stale"};
inline constexpr std::string_view kProgramSelectionUnknown{"program_selection_unknown"};
inline constexpr std::string_view kProgramTicksLate{"program_ticks_late"};
inline constexpr std::string_view kProgramTreeFailed{"program_tree_failed"};
inline constexpr std::string_view kProgramValueCapacityExceeded{"program_value_capacity_exceeded"};
inline constexpr std::string_view kProgramWorkspaceInvalid{"program_workspace_invalid"};
inline constexpr std::string_view kProgressCursorInvalid{"progress_cursor_invalid"};
inline constexpr std::string_view kProgressGenerationMismatch{"progress_generation_mismatch"};
inline constexpr std::string_view kProjectionBootstrapPrerequisiteMismatch{"projection_bootstrap_prerequisite_mismatch"};
inline constexpr std::string_view kProjectionStateUncertain{"projection_state_uncertain"};
inline constexpr std::string_view kQualifiedRuntimeProfiles{"qualified_runtime_profiles"};
inline constexpr std::string_view kRealDeviceAddressDuplicate{"real_device_address_duplicate"};
inline constexpr std::string_view kRealGripperNotPneumatic{"real_gripper_not_pneumatic"};
inline constexpr std::string_view kRealPneumaticIoNotWired{"real_pneumatic_io_not_wired"};
inline constexpr std::string_view kRecognizedStopBodyOversized{"recognized_stop_body_oversized"};
inline constexpr std::string_view kRecognizedStopIngressAttributionInvalid{"recognized_stop_ingress_attribution_invalid"};
inline constexpr std::string_view kRecognizedStopIngressLabelInvalid{"recognized_stop_ingress_label_invalid"};
inline constexpr std::string_view kRecognizedStopIngressReasonInvalid{"recognized_stop_ingress_reason_invalid"};
inline constexpr std::string_view kRecognizedStopIngressRouteInvalid{"recognized_stop_ingress_route_invalid"};
inline constexpr std::string_view kRecognizedStopPayloadInvalid{"recognized_stop_payload_invalid"};
inline constexpr std::string_view kRecontactAfterRelease{"recontact_after_release"};
inline constexpr std::string_view kRecontactPenetrationExceedsPolicy{"recontact_penetration_exceeds_policy"};
inline constexpr std::string_view kRecoveryActionRejected{"recovery_action_rejected"};
inline constexpr std::string_view kRecoveryLatchMissing{"recovery_latch_missing"};
inline constexpr std::string_view kRecoveryLatchNotRetryable{"recovery_latch_not_retryable"};
inline constexpr std::string_view kRecoveryRejected{"recovery_rejected"};
inline constexpr std::string_view kRecoveryUnavailable{"recovery_unavailable"};
inline constexpr std::string_view kReferenceAmbiguous{"reference_ambiguous"};
inline constexpr std::string_view kReferenceRequired{"reference_required"};
inline constexpr std::string_view kReferenceResolverTargetMissing{"reference_resolver_target_missing"};
inline constexpr std::string_view kRefusedByPriority{"refused_by_priority"};
inline constexpr std::string_view kRelativeMotionPreviewUnsupported{"relative_motion_preview_unsupported"};
inline constexpr std::string_view kRelativeStartStateUnavailable{"relative_start_state_unavailable"};
inline constexpr std::string_view kRemoteProtocolInvalid{"remote_protocol_invalid"};
inline constexpr std::string_view kRequestIdConflict{"request_id_conflict"};
inline constexpr std::string_view kRequestKeyInvalid{"request_key_invalid"};
inline constexpr std::string_view kRequestKeyRequired{"request_key_required"};
inline constexpr std::string_view kRequestLedgerFull{"request_ledger_full"};
inline constexpr std::string_view kRequestResultExpired{"request_result_expired"};
inline constexpr std::string_view kResetFailed{"reset_failed"};
inline constexpr std::string_view kResetPositionDiskCannotKeepRecords{"reset_position_disk_cannot_keep_records"};
inline constexpr std::string_view kResolvedStopBasePlanIdMismatch{"resolved_stop_base_plan_id_mismatch"};
inline constexpr std::string_view kResolvedStopBasePlanInvalid{"resolved_stop_base_plan_invalid"};
inline constexpr std::string_view kResolvedStopBasePlanNotCanonical{"resolved_stop_base_plan_not_canonical"};
inline constexpr std::string_view kResourceOwnerMismatch{"resource_owner_mismatch"};
inline constexpr std::string_view kResourceScopeUnknown{"resource_scope_unknown"};
inline constexpr std::string_view kResourceStopFenceNotCanonical{"resource_stop_fence_not_canonical"};
inline constexpr std::string_view kResourceStopFenceOperationRevisionInconsistent{"resource_stop_fence_operation_revision_inconsistent"};
inline constexpr std::string_view kResourceStopFenceOwnerInvalid{"resource_stop_fence_owner_invalid"};
inline constexpr std::string_view kResourceStopFenceScopeOverlap{"resource_stop_fence_scope_overlap"};
inline constexpr std::string_view kResourceStopFenceShapeInvalid{"resource_stop_fence_shape_invalid"};
inline constexpr std::string_view kResourceStopFenceStateInvalid{"resource_stop_fence_state_invalid"};
inline constexpr std::string_view kRetainedMeasuredRobotGeometryInvalid{"retained_measured_robot_geometry_invalid"};
inline constexpr std::string_view kRetainedRuntimeCollisionBundleInvalid{"retained_runtime_collision_bundle_invalid"};
inline constexpr std::string_view kRetainedRuntimeCollisionInventoryInvalid{"retained_runtime_collision_inventory_invalid"};
inline constexpr std::string_view kRetainedStatePublicationCancelled{"retained_state_publication_cancelled"};
inline constexpr std::string_view kRetainedStatePublicationDeadlineExpired{"retained_state_publication_deadline_expired"};
inline constexpr std::string_view kRetainedStateReadCancelled{"retained_state_read_cancelled"};
inline constexpr std::string_view kRetainedStateReadDeadlineExpired{"retained_state_read_deadline_expired"};
inline constexpr std::string_view kRetainedToolContextInvalid{"retained_tool_context_invalid"};
inline constexpr std::string_view kRetiredCompositionNotReleased{"retired_composition_not_released"};
inline constexpr std::string_view kRobotControllerCallFailed{"robot_controller_call_failed"};
inline constexpr std::string_view kRobotControllerUnresponsive{"robot_controller_unresponsive"};
inline constexpr std::string_view kRobotErrorNotCleared{"robot_error_not_cleared"};
inline constexpr std::string_view kRobotEstopActive{"robot_estop_active"};
inline constexpr std::string_view kRobotFlangeTcpMissing{"robot_flange_tcp_missing"};
inline constexpr std::string_view kRobotStateJointDuplicate{"robot_state_joint_duplicate"};
inline constexpr std::string_view kRobotStateJointIndexInvalid{"robot_state_joint_index_invalid"};
inline constexpr std::string_view kRobotStateJointNameCountMismatch{"robot_state_joint_name_count_mismatch"};
inline constexpr std::string_view kRobotStateJointNamesRequired{"robot_state_joint_names_required"};
inline constexpr std::string_view kRobotStateJointNotScalar{"robot_state_joint_not_scalar"};
inline constexpr std::string_view kRobotStateJointUnknown{"robot_state_joint_unknown"};
inline constexpr std::string_view kRobotStatePositionsEmpty{"robot_state_positions_empty"};
inline constexpr std::string_view kRos2ControlGripperBridgeBusy{"ros2_control_gripper_bridge_busy"};
inline constexpr std::string_view kRos2ControlGripperBridgeCancelFailed{"ros2_control_gripper_bridge_cancel_failed"};
inline constexpr std::string_view kRos2ControlGripperBridgeDisableUnsettled{"ros2_control_gripper_bridge_disable_unsettled"};
inline constexpr std::string_view kRos2ControlGripperBridgeNotConfigured{"ros2_control_gripper_bridge_not_configured"};
inline constexpr std::string_view kRos2ControlGripperBridgeNotReady{"ros2_control_gripper_bridge_not_ready"};
inline constexpr std::string_view kRos2ControlGripperBridgeTransportUnsupported{"ros2_control_gripper_bridge_transport_unsupported"};
inline constexpr std::string_view kRos2ControlPartialActivation{"ros2_control_partial_activation"};
inline constexpr std::string_view kRosGraphListenerStarted{"ros_graph_listener_started"};
inline constexpr std::string_view kRosGraphWatchFailed{"ros_graph_watch_failed"};
inline constexpr std::string_view kRosGripperCommandGoalRejected{"ros_gripper_command_goal_rejected"};
inline constexpr std::string_view kRosOutputAliasInvalid{"ros_output_alias_invalid"};
inline constexpr std::string_view kRosOutputConfigurationInvalid{"ros_output_configuration_invalid"};
inline constexpr std::string_view kRosOutputGenerationMismatch{"ros_output_generation_mismatch"};
inline constexpr std::string_view kRosOutputGpioChannelDuplicate{"ros_output_gpio_channel_duplicate"};
inline constexpr std::string_view kRosOutputServiceRemapped{"ros_output_service_remapped"};
inline constexpr std::string_view kRosTransportExecutorFailed{"ros_transport_executor_failed"};
inline constexpr std::string_view kRosTransportQuiesceTimeout{"ros_transport_quiesce_timeout"};
inline constexpr std::string_view kRoutePredecessorGripperRebindFailed{"route_predecessor_gripper_rebind_failed"};
inline constexpr std::string_view kRuleHolds{"rule_holds"};
inline constexpr std::string_view kRuleUnknown{"rule_unknown"};
inline constexpr std::string_view kRunAlreadyLinked{"run_already_linked"};
inline constexpr std::string_view kRunEndNotRecorded{"run_end_not_recorded"};
inline constexpr std::string_view kRunInProgress{"run_in_progress"};
inline constexpr std::string_view kRunReadinessRequestInvalid{"run_readiness_request_invalid"};
inline constexpr std::string_view kRuntimeCollisionChecksLate{"runtime_collision_checks_late"};
inline constexpr std::string_view kRuntimeCollisionLookahead{"runtime_collision_lookahead"};
inline constexpr std::string_view kRuntimeCollisionLookaheadResourceConflict{"runtime_collision_lookahead_resource_conflict"};
inline constexpr std::string_view kRuntimeCollisionMonitor{"runtime_collision_monitor"};
inline constexpr std::string_view kRuntimeCollisionMonitorPrepareFailed{"runtime_collision_monitor_prepare_failed"};
inline constexpr std::string_view kRuntimeCollisionProjectionUnavailable{"runtime_collision_projection_unavailable"};
inline constexpr std::string_view kRuntimeCollisionQueryCapabilityUnsupported{"runtime_collision_query_capability_unsupported"};
inline constexpr std::string_view kRuntimeCollisionQuerySessionUnavailable{"runtime_collision_query_session_unavailable"};
inline constexpr std::string_view kRuntimeCompatibilityManifestMissing{"runtime_compatibility_manifest_missing"};
inline constexpr std::string_view kRuntimeContainerUnready{"runtime_container_unready"};
inline constexpr std::string_view kRuntimeContractIncompatible{"runtime_contract_incompatible"};
inline constexpr std::string_view kRuntimeContractManifestSetDigestMismatch{"runtime_contract_manifest_set_digest_mismatch"};
inline constexpr std::string_view kRuntimeContractManifestSetInvalid{"runtime_contract_manifest_set_invalid"};
inline constexpr std::string_view kRuntimeContractManifestSetNotCanonical{"runtime_contract_manifest_set_not_canonical"};
inline constexpr std::string_view kRuntimeContractOfferDecodeFailed{"runtime_contract_offer_decode_failed"};
inline constexpr std::string_view kRuntimeContractOfferDigestMismatch{"runtime_contract_offer_digest_mismatch"};
inline constexpr std::string_view kRuntimeContractOfferInvalid{"runtime_contract_offer_invalid"};
inline constexpr std::string_view kRuntimeContractOfferNotCanonical{"runtime_contract_offer_not_canonical"};
inline constexpr std::string_view kRuntimeContractRequirementDecodeFailed{"runtime_contract_requirement_decode_failed"};
inline constexpr std::string_view kRuntimeContractRequirementDigestMismatch{"runtime_contract_requirement_digest_mismatch"};
inline constexpr std::string_view kRuntimeContractRequirementInvalid{"runtime_contract_requirement_invalid"};
inline constexpr std::string_view kRuntimeContractRequirementNotCanonical{"runtime_contract_requirement_not_canonical"};
inline constexpr std::string_view kRuntimeHostUnavailable{"runtime_host_unavailable"};
inline constexpr std::string_view kRuntimeIdentityUnavailable{"runtime_identity_unavailable"};
inline constexpr std::string_view kRuntimeLookaheadProjectionRevisionUnavailable{"runtime_lookahead_projection_revision_unavailable"};
inline constexpr std::string_view kRuntimeLookaheadTrajectoryUnavailable{"runtime_lookahead_trajectory_unavailable"};
inline constexpr std::string_view kRuntimeMeasuredSourceUnavailable{"runtime_measured_source_unavailable"};
inline constexpr std::string_view kRuntimeMonitorChecksStopped{"runtime_monitor_checks_stopped"};
inline constexpr std::string_view kRuntimeMonitorObservationLost{"runtime_monitor_observation_lost"};
inline constexpr std::string_view kRuntimeProjectionInvalid{"runtime_projection_invalid"};
inline constexpr std::string_view kRuntimeProjectionUnavailable{"runtime_projection_unavailable"};
inline constexpr std::string_view kRuntimeRouteConfigurationNotReady{"runtime_route_configuration_not_ready"};
inline constexpr std::string_view kRuntimeScaleAcceptanceMismatch{"runtime_scale_acceptance_mismatch"};
inline constexpr std::string_view kRuntimeScaleBoundsInvalid{"runtime_scale_bounds_invalid"};
inline constexpr std::string_view kRuntimeScaleControlSuperseded{"runtime_scale_control_superseded"};
inline constexpr std::string_view kRuntimeScaleEffectRejected{"runtime_scale_effect_rejected"};
inline constexpr std::string_view kRuntimeScaleReconcileUnavailable{"runtime_scale_reconcile_unavailable"};
inline constexpr std::string_view kRuntimeScaleStatusGenerationMismatch{"runtime_scale_status_generation_mismatch"};
inline constexpr std::string_view kRuntimeScaleStatusIdentityMismatch{"runtime_scale_status_identity_mismatch"};
inline constexpr std::string_view kRuntimeScaleStatusInvalid{"runtime_scale_status_invalid"};
inline constexpr std::string_view kRuntimeUnavailable{"runtime_unavailable"};
inline constexpr std::string_view kRuntimeUnitLaunchInProgress{"runtime_unit_launch_in_progress"};
inline constexpr std::string_view kSampleTimeOrValueInvalid{"sample_time_or_value_invalid"};
inline constexpr std::string_view kSampleUnknown{"sample_unknown"};
inline constexpr std::string_view kScenarioActivationClaimInvalid{"scenario_activation_claim_invalid"};
inline constexpr std::string_view kScenarioActivationIncomplete{"scenario_activation_incomplete"};
inline constexpr std::string_view kScenarioActivationPreviewChanged{"scenario_activation_preview_changed"};
inline constexpr std::string_view kScenarioActivationUnavailable{"scenario_activation_unavailable"};
inline constexpr std::string_view kScenarioArtifactChanged{"scenario_artifact_changed"};
inline constexpr std::string_view kScenarioArtifactInvalid{"scenario_artifact_invalid"};
inline constexpr std::string_view kScenarioArtifactOversized{"scenario_artifact_oversized"};
inline constexpr std::string_view kScenarioArtifactOverwriteConfirmationRequired{"scenario_artifact_overwrite_confirmation_required"};
inline constexpr std::string_view kScenarioArtifactPathInvalid{"scenario_artifact_path_invalid"};
inline constexpr std::string_view kScenarioArtifactRootsUnavailable{"scenario_artifact_roots_unavailable"};
inline constexpr std::string_view kScenarioArtifactTargetInvalid{"scenario_artifact_target_invalid"};
inline constexpr std::string_view kScenarioArtifactVersionUnsupported{"scenario_artifact_version_unsupported"};
inline constexpr std::string_view kScenarioArtifactWriteFailed{"scenario_artifact_write_failed"};
inline constexpr std::string_view kScenarioCompositionRefused{"scenario_composition_refused"};
inline constexpr std::string_view kScenarioDeploymentIntentInvalid{"scenario_deployment_intent_invalid"};
inline constexpr std::string_view kScenarioDirectoryInvalid{"scenario_directory_invalid"};
inline constexpr std::string_view kScenarioDirectoryNotFound{"scenario_directory_not_found"};
inline constexpr std::string_view kScenarioDirectoryOutsideRoots{"scenario_directory_outside_roots"};
inline constexpr std::string_view kScenarioDiscardConfirmationRequired{"scenario_discard_confirmation_required"};
inline constexpr std::string_view kScenarioDiscardNothingToDiscard{"scenario_discard_nothing_to_discard"};
inline constexpr std::string_view kScenarioDocumentDroppedFields{"scenario_document_dropped_fields"};
inline constexpr std::string_view kScenarioExportAssetInvalid{"scenario_export_asset_invalid"};
inline constexpr std::string_view kScenarioExportFailed{"scenario_export_failed"};
inline constexpr std::string_view kScenarioExportPathInvalid{"scenario_export_path_invalid"};
inline constexpr std::string_view kScenarioExportSourceUnavailable{"scenario_export_source_unavailable"};
inline constexpr std::string_view kScenarioExportValidationFailed{"scenario_export_validation_failed"};
inline constexpr std::string_view kScenarioLoadActivationNotConfirmed{"scenario_load_activation_not_confirmed"};
inline constexpr std::string_view kScenarioLoadCurrentConfigurationUnavailable{"scenario_load_current_configuration_unavailable"};
inline constexpr std::string_view kScenarioModelSourceUnavailable{"scenario_model_source_unavailable"};
inline constexpr std::string_view kScenarioNameInvalid{"scenario_name_invalid"};
inline constexpr std::string_view kScenarioNewRequired{"scenario_new_required"};
inline constexpr std::string_view kScenarioProgramDraftInvalid{"scenario_program_draft_invalid"};
inline constexpr std::string_view kScenarioProgramProfileRenamed{"scenario_program_profile_renamed"};
inline constexpr std::string_view kScenarioProjectIncomplete{"scenario_project_incomplete"};
inline constexpr std::string_view kScenarioProjectNameInvalid{"scenario_project_name_invalid"};
inline constexpr std::string_view kScenarioProjectReadOnly{"scenario_project_read_only"};
inline constexpr std::string_view kScenarioProjectSaveInterrupted{"scenario_project_save_interrupted"};
inline constexpr std::string_view kScenarioRevertRequiresDeployment{"scenario_revert_requires_deployment"};
inline constexpr std::string_view kScenarioSaveUnappliedEdits{"scenario_save_unapplied_edits"};
inline constexpr std::string_view kScenarioSavedBaselineNotAdopted{"scenario_saved_baseline_not_adopted"};
inline constexpr std::string_view kScenarioSavedPathUnavailable{"scenario_saved_path_unavailable"};
inline constexpr std::string_view kScenarioSourceChanged{"scenario_source_changed"};
inline constexpr std::string_view kScenarioSourceInvalid{"scenario_source_invalid"};
inline constexpr std::string_view kScenarioUpgradeConversionFailed{"scenario_upgrade_conversion_failed"};
inline constexpr std::string_view kScenarioWorkspaceStale{"scenario_workspace_stale"};
inline constexpr std::string_view kSceneAdoptionEndFailed{"scene_adoption_end_failed"};
inline constexpr std::string_view kSceneAdoptionEndedWithoutPublication{"scene_adoption_ended_without_publication"};
inline constexpr std::string_view kSceneCandidatePreviewOversized{"scene_candidate_preview_oversized"};
inline constexpr std::string_view kSceneChanged{"scene_changed"};
inline constexpr std::string_view kSceneChangedDuringValidation{"scene_changed_during_validation"};
inline constexpr std::string_view kSceneClearFailed{"scene_clear_failed"};
inline constexpr std::string_view kSceneClearUnknown{"scene_clear_unknown"};
inline constexpr std::string_view kSceneCommitFailed{"scene_commit_failed"};
inline constexpr std::string_view kSceneIdentityExhausted{"scene_identity_exhausted"};
inline constexpr std::string_view kSceneMeshAssetUnknown{"scene_mesh_asset_unknown"};
inline constexpr std::string_view kSceneMeshBoundsExceeded{"scene_mesh_bounds_exceeded"};
inline constexpr std::string_view kSceneMeshConversionFailed{"scene_mesh_conversion_failed"};
inline constexpr std::string_view kSceneMeshConversionTimeout{"scene_mesh_conversion_timeout"};
inline constexpr std::string_view kSceneMeshDraftInvalid{"scene_mesh_draft_invalid"};
inline constexpr std::string_view kSceneMeshDraftRevisionChanged{"scene_mesh_draft_revision_changed"};
inline constexpr std::string_view kSceneMeshDraftUnavailable{"scene_mesh_draft_unavailable"};
inline constexpr std::string_view kSceneMeshInputInvalid{"scene_mesh_input_invalid"};
inline constexpr std::string_view kSceneMeshNotDraftAuthorized{"scene_mesh_not_draft_authorized"};
inline constexpr std::string_view kSceneMeshNotOwnerAuthorized{"scene_mesh_not_owner_authorized"};
inline constexpr std::string_view kSceneMeshOwnerProjectionInvalid{"scene_mesh_owner_projection_invalid"};
inline constexpr std::string_view kSceneMeshOwnerProjectionStale{"scene_mesh_owner_projection_stale"};
inline constexpr std::string_view kSceneMeshOwnerUnavailable{"scene_mesh_owner_unavailable"};
inline constexpr std::string_view kSceneMeshSourceChanged{"scene_mesh_source_changed"};
inline constexpr std::string_view kSceneMeshUnavailable{"scene_mesh_unavailable"};
inline constexpr std::string_view kSceneObjectNotMatched{"scene_object_not_matched"};
inline constexpr std::string_view kSceneObjectStateConflict{"scene_object_state_conflict"};
inline constexpr std::string_view kSceneOutcomeUnknown{"scene_outcome_unknown"};
inline constexpr std::string_view kSceneOwnerUnavailable{"scene_owner_unavailable"};
inline constexpr std::string_view kScenePolicyProjectionAmbiguous{"scene_policy_projection_ambiguous"};
inline constexpr std::string_view kScenePolicyProjectionInvalid{"scene_policy_projection_invalid"};
inline constexpr std::string_view kScenePoseSourceRelativeReferenceGripperLinkInvalid{"scene_pose_source_relative_reference_gripper_link_invalid"};
inline constexpr std::string_view kScenePoseSourceRelativeReferencesConflict{"scene_pose_source_relative_references_conflict"};
inline constexpr std::string_view kScenePoseUnavailable{"scene_pose_unavailable"};
inline constexpr std::string_view kSceneProgramRequestFailed{"scene_program_request_failed"};
inline constexpr std::string_view kSceneProjectionCallFailed{"scene_projection_call_failed"};
inline constexpr std::string_view kSceneProjectionChanged{"scene_projection_changed"};
inline constexpr std::string_view kSceneProjectionCommitUncertain{"scene_projection_commit_uncertain"};
inline constexpr std::string_view kSceneProjectionContractViolation{"scene_projection_contract_violation"};
inline constexpr std::string_view kSceneProjectionTakeFailed{"scene_projection_take_failed"};
inline constexpr std::string_view kSceneRequestAttributionInvalid{"scene_request_attribution_invalid"};
inline constexpr std::string_view kSceneResourceMissing{"scene_resource_missing"};
inline constexpr std::string_view kSceneRuntimeIdentityChanged{"scene_runtime_identity_changed"};
inline constexpr std::string_view kSceneRuntimeObservationExpiryInvalid{"scene_runtime_observation_expiry_invalid"};
inline constexpr std::string_view kSceneRuntimeObservationNotDeclared{"scene_runtime_observation_not_declared"};
inline constexpr std::string_view kSceneRuntimeObservationRequestConflict{"scene_runtime_observation_request_conflict"};
inline constexpr std::string_view kSceneRuntimeObserverEpochExhausted{"scene_runtime_observer_epoch_exhausted"};
inline constexpr std::string_view kSceneRuntimeObserverRequestConflict{"scene_runtime_observer_request_conflict"};
inline constexpr std::string_view kSceneRuntimeObserverSessionStale{"scene_runtime_observer_session_stale"};
inline constexpr std::string_view kSceneRuntimeOwnerUnavailable{"scene_runtime_owner_unavailable"};
inline constexpr std::string_view kSceneRuntimePoseBundleUnavailable{"scene_runtime_pose_bundle_unavailable"};
inline constexpr std::string_view kSceneRuntimePoseCommitFailed{"scene_runtime_pose_commit_failed"};
inline constexpr std::string_view kSceneRuntimePoseCommitInvalid{"scene_runtime_pose_commit_invalid"};
inline constexpr std::string_view kSceneRuntimePoseEvidenceInvalid{"scene_runtime_pose_evidence_invalid"};
inline constexpr std::string_view kSceneRuntimePoseLatchResultInvalid{"scene_runtime_pose_latch_result_invalid"};
inline constexpr std::string_view kSceneRuntimePoseObjectMissing{"scene_runtime_pose_object_missing"};
inline constexpr std::string_view kSceneRuntimePoseObservationIneligible{"scene_runtime_pose_observation_ineligible"};
inline constexpr std::string_view kSceneRuntimePoseObservationMissing{"scene_runtime_pose_observation_missing"};
inline constexpr std::string_view kSceneRuntimePoseObservationStale{"scene_runtime_pose_observation_stale"};
inline constexpr std::string_view kSceneRuntimePoseObservationUnretained{"scene_runtime_pose_observation_unretained"};
inline constexpr std::string_view kSceneRuntimePoseOwnerNotOpen{"scene_runtime_pose_owner_not_open"};
inline constexpr std::string_view kSceneRuntimePosePayloadInvalid{"scene_runtime_pose_payload_invalid"};
inline constexpr std::string_view kSceneRuntimePosePolicyUnsupported{"scene_runtime_pose_policy_unsupported"};
inline constexpr std::string_view kSceneRuntimePoseProjectionChanged{"scene_runtime_pose_projection_changed"};
inline constexpr std::string_view kSceneRuntimePoseProviderInvalid{"scene_runtime_pose_provider_invalid"};
inline constexpr std::string_view kSceneRuntimePoseReferenceLinkUnknown{"scene_runtime_pose_reference_link_unknown"};
inline constexpr std::string_view kSceneRuntimePoseReferenceMissing{"scene_runtime_pose_reference_missing"};
inline constexpr std::string_view kSceneRuntimePoseReferenceNotCoherent{"scene_runtime_pose_reference_not_coherent"};
inline constexpr std::string_view kSceneRuntimePoseReferenceNotFixed{"scene_runtime_pose_reference_not_fixed"};
inline constexpr std::string_view kSceneRuntimePoseReferenceUnavailable{"scene_runtime_pose_reference_unavailable"};
inline constexpr std::string_view kSceneRuntimePoseReferenceUnresolved{"scene_runtime_pose_reference_unresolved"};
inline constexpr std::string_view kSceneRuntimePoseSceneUnavailable{"scene_runtime_pose_scene_unavailable"};
inline constexpr std::string_view kSceneRuntimePoseSourceNotConfigured{"scene_runtime_pose_source_not_configured"};
inline constexpr std::string_view kSceneRuntimePoseWriterConflict{"scene_runtime_pose_writer_conflict"};
inline constexpr std::string_view kSceneTooLarge{"scene_too_large"};
inline constexpr std::string_view kSceneTransactionDraftStale{"scene_transaction_draft_stale"};
inline constexpr std::string_view kSealedTargetResolutionFailed{"sealed_target_resolution_failed"};
inline constexpr std::string_view kSeamSampleMismatch{"seam_sample_mismatch"};
inline constexpr std::string_view kSeedMissing{"seed_missing"};
inline constexpr std::string_view kSelectedMotionStopSettling{"selected_motion_stop_settling"};
inline constexpr std::string_view kSelectedObjectIdEmpty{"selected_object_id_empty"};
inline constexpr std::string_view kSelectedObjectNotInContext{"selected_object_not_in_context"};
inline constexpr std::string_view kSelectedOwnerRecoveryUnavailable{"selected_owner_recovery_unavailable"};
inline constexpr std::string_view kSelectedRuntimeCompositionRequestFailed{"selected_runtime_composition_request_failed"};
inline constexpr std::string_view kSelectionAmbiguous{"selection_ambiguous"};
inline constexpr std::string_view kSelectionCandidatesUnavailable{"selection_candidates_unavailable"};
inline constexpr std::string_view kSelectionContextOversized{"selection_context_oversized"};
inline constexpr std::string_view kSelectionContextUnavailable{"selection_context_unavailable"};
inline constexpr std::string_view kSelectionImageSourceUnavailable{"selection_image_source_unavailable"};
inline constexpr std::string_view kSelectionInputInvalid{"selection_input_invalid"};
inline constexpr std::string_view kSelectionNoMatch{"selection_no_match"};
inline constexpr std::string_view kSelectionNotHeld{"selection_not_held"};
inline constexpr std::string_view kSelectionObjectPoseUnavailable{"selection_object_pose_unavailable"};
inline constexpr std::string_view kSelectionObjectSourceUnsupported{"selection_object_source_unsupported"};
inline constexpr std::string_view kSelectionReleaseUnavailable{"selection_release_unavailable"};
inline constexpr std::string_view kSelectionSceneProjectionInvalid{"selection_scene_projection_invalid"};
inline constexpr std::string_view kSelectionSceneUnavailable{"selection_scene_unavailable"};
inline constexpr std::string_view kSensorConfigurationInvalid{"sensor_configuration_invalid"};
inline constexpr std::string_view kSessionActive{"session_active"};
inline constexpr std::string_view kSessionSelectionUnavailable{"session_selection_unavailable"};
inline constexpr std::string_view kSessionUnknown{"session_unknown"};
inline constexpr std::string_view kShutdownByOperator{"shutdown_by_operator"};
inline constexpr std::string_view kSignalDirectionMismatch{"signal_direction_mismatch"};
inline constexpr std::string_view kSignalTypeMismatch{"signal_type_mismatch"};
inline constexpr std::string_view kSimulatedPlcExited{"simulated_plc_exited"};
inline constexpr std::string_view kSimulatedPlcNotReady{"simulated_plc_not_ready"};
inline constexpr std::string_view kSimulationCellFrameAmbiguous{"simulation_cell_frame_ambiguous"};
inline constexpr std::string_view kSimulationCellFrameUnavailable{"simulation_cell_frame_unavailable"};
inline constexpr std::string_view kSimulationControlException{"simulation_control_exception"};
inline constexpr std::string_view kSimulationControlFailed{"simulation_control_failed"};
inline constexpr std::string_view kSimulationEntityMismatch{"simulation_entity_mismatch"};
inline constexpr std::string_view kSimulationNoResponse{"simulation_no_response"};
inline constexpr std::string_view kSimulationNotPlaying{"simulation_not_playing"};
inline constexpr std::string_view kSimulationPaused{"simulation_paused"};
inline constexpr std::string_view kSimulationRequestCancelled{"simulation_request_cancelled"};
inline constexpr std::string_view kSimulationRequestFailed{"simulation_request_failed"};
inline constexpr std::string_view kSimulationStopped{"simulation_stopped"};
inline constexpr std::string_view kSimulatorUnreachable{"simulator_unreachable"};
inline constexpr std::string_view kSiteDeviceAddressRefUnknown{"site_device_address_ref_unknown"};
inline constexpr std::string_view kSiteSettingsRosDiscoveryInvalid{"site_settings_ros_discovery_invalid"};
inline constexpr std::string_view kSiteSettingsUnavailable{"site_settings_unavailable"};
inline constexpr std::string_view kSkillEnvironmentStale{"skill_environment_stale"};
inline constexpr std::string_view kSkillEnvironmentUnavailable{"skill_environment_unavailable"};
inline constexpr std::string_view kSkillExpansionInvalid{"skill_expansion_invalid"};
inline constexpr std::string_view kSnapshotClientUnavailable{"snapshot_client_unavailable"};
inline constexpr std::string_view kSnapshotDeliveryRejected{"snapshot_delivery_rejected"};
inline constexpr std::string_view kSnapshotImageOversized{"snapshot_image_oversized"};
inline constexpr std::string_view kSnapshotObserverUnavailable{"snapshot_observer_unavailable"};
inline constexpr std::string_view kSnapshotRequestUnknown{"snapshot_request_unknown"};
inline constexpr std::string_view kSnapshotUnavailable{"snapshot_unavailable"};
inline constexpr std::string_view kSoftOnPathCannotStopOnPathWithinBudget{"soft_on_path_cannot_stop_on_path_within_budget"};
inline constexpr std::string_view kSoftOnPathCoordinateKindUnsupported{"soft_on_path_coordinate_kind_unsupported"};
inline constexpr std::string_view kSoftOnPathDecelerationTimeInfeasible{"soft_on_path_deceleration_time_infeasible"};
inline constexpr std::string_view kSoftOnPathDecelerationTimeRequired{"soft_on_path_deceleration_time_required"};
inline constexpr std::string_view kSoftOnPathInterpolationInvalid{"soft_on_path_interpolation_invalid"};
inline constexpr std::string_view kSoftOnPathJoinFailed{"soft_on_path_join_failed"};
inline constexpr std::string_view kSoftOnPathPathRampDispatchFailed{"soft_on_path_path_ramp_dispatch_failed"};
inline constexpr std::string_view kSoftOnPathPathRampDispatchUncertain{"soft_on_path_path_ramp_dispatch_uncertain"};
inline constexpr std::string_view kSoftOnPathRemainingTimeShort{"soft_on_path_remaining_time_short"};
inline constexpr std::string_view kSoftOnPathRetimerNotDispatchable{"soft_on_path_retimer_not_dispatchable"};
inline constexpr std::string_view kSoftOnPathStopDeltaBudgetExceeded{"soft_on_path_stop_delta_budget_exceeded"};
inline constexpr std::string_view kSolveRunning{"solve_running"};
inline constexpr std::string_view kSourceDirty{"source_dirty"};
inline constexpr std::string_view kSourceError{"source_error"};
inline constexpr std::string_view kSourceFrameMismatch{"source_frame_mismatch"};
inline constexpr std::string_view kSourceIdentityInvalid{"source_identity_invalid"};
inline constexpr std::string_view kSourceIdentityMismatch{"source_identity_mismatch"};
inline constexpr std::string_view kSourceIdentityUnavailable{"source_identity_unavailable"};
inline constexpr std::string_view kSourceModelContextInvalid{"source_model_context_invalid"};
inline constexpr std::string_view kSourceModelProjectionInvalid{"source_model_projection_invalid"};
inline constexpr std::string_view kSourceModelProjectionUnavailable{"source_model_projection_unavailable"};
inline constexpr std::string_view kSourceModelUnavailable{"source_model_unavailable"};
inline constexpr std::string_view kSourceRecovered{"source_recovered"};
inline constexpr std::string_view kSourceReportRetiredIncarnation{"source_report_retired_incarnation"};
inline constexpr std::string_view kSourceReportRuntimeUnitUndeclared{"source_report_runtime_unit_undeclared"};
inline constexpr std::string_view kSourceReportSequenceConflict{"source_report_sequence_conflict"};
inline constexpr std::string_view kSourceReportSequenceRegressed{"source_report_sequence_regressed"};
inline constexpr std::string_view kSourceReportStale{"source_report_stale"};
inline constexpr std::string_view kSourceReportWithoutMatchingProcessPresence{"source_report_without_matching_process_presence"};
inline constexpr std::string_view kSourceResultMissing{"source_result_missing"};
inline constexpr std::string_view kSourceStale{"source_stale"};
inline constexpr std::string_view kSourceUnavailable{"source_unavailable"};
inline constexpr std::string_view kSpringBackCoordinateKindUnsupported{"spring_back_coordinate_kind_unsupported"};
inline constexpr std::string_view kSpringBackDecelerationTimeRequired{"spring_back_deceleration_time_required"};
inline constexpr std::string_view kSpringBackForwardInterpolationInvalid{"spring_back_forward_interpolation_invalid"};
inline constexpr std::string_view kSpringBackForwardPhaseNotAtRest{"spring_back_forward_phase_not_at_rest"};
inline constexpr std::string_view kSpringBackForwardPlanEmpty{"spring_back_forward_plan_empty"};
inline constexpr std::string_view kSpringBackInvalidReturnDistance{"spring_back_invalid_return_distance"};
inline constexpr std::string_view kSpringBackJoinFailed{"spring_back_join_failed"};
inline constexpr std::string_view kSpringBackPathRampDispatchFailed{"spring_back_path_ramp_dispatch_failed"};
inline constexpr std::string_view kSpringBackPathRampDispatchUncertain{"spring_back_path_ramp_dispatch_uncertain"};
inline constexpr std::string_view kSpringBackPhaseTimeNotLargerThanHandoff{"spring_back_phase_time_not_larger_than_handoff"};
inline constexpr std::string_view kSpringBackReturnAccelerationLimitExceeded{"spring_back_return_acceleration_limit_exceeded"};
inline constexpr std::string_view kSpringBackReturnCursorInvalid{"spring_back_return_cursor_invalid"};
inline constexpr std::string_view kSpringBackReturnInterpolationInvalid{"spring_back_return_interpolation_invalid"};
inline constexpr std::string_view kSpringBackReturnJerkLimitExceeded{"spring_back_return_jerk_limit_exceeded"};
inline constexpr std::string_view kSpringBackReturnRateCapInfeasible{"spring_back_return_rate_cap_infeasible"};
inline constexpr std::string_view kSpringBackStopDeadlineExceeded{"spring_back_stop_deadline_exceeded"};
inline constexpr std::string_view kSpringBackStopDeltaBudgetExceeded{"spring_back_stop_delta_budget_exceeded"};
inline constexpr std::string_view kSpringReturnCancelled{"spring_return_cancelled"};
inline constexpr std::string_view kSqrtOfNegative{"sqrt_of_negative"};
inline constexpr std::string_view kStaleApplicationStartId{"stale_application_start_id"};
inline constexpr std::string_view kStaleControllerState{"stale_controller_state"};
inline constexpr std::string_view kStaleGeneration{"stale_generation"};
inline constexpr std::string_view kStaleGripperState{"stale_gripper_state"};
inline constexpr std::string_view kStaleLaunchRecord{"stale_launch_record"};
inline constexpr std::string_view kStaleObservedRobotState{"stale_observed_robot_state"};
inline constexpr std::string_view kStaleRevision{"stale_revision"};
inline constexpr std::string_view kStartIdentityRequired{"start_identity_required"};
inline constexpr std::string_view kStartStateMismatch{"start_state_mismatch"};
inline constexpr std::string_view kStarterActionNotOffered{"starter_action_not_offered"};
inline constexpr std::string_view kStarterActionUnknown{"starter_action_unknown"};
inline constexpr std::string_view kStarterCameraAmbiguous{"starter_camera_ambiguous"};
inline constexpr std::string_view kStarterCameraNotFound{"starter_camera_not_found"};
inline constexpr std::string_view kStarterCapacityExceeded{"starter_capacity_exceeded"};
inline constexpr std::string_view kStarterComponentIdInvalid{"starter_component_id_invalid"};
inline constexpr std::string_view kStarterConnectionLost{"starter_connection_lost"};
inline constexpr std::string_view kStarterContainerInvalid{"starter_container_invalid"};
inline constexpr std::string_view kStarterContainerNameInUse{"starter_container_name_in_use"};
inline constexpr std::string_view kStarterContainerRemoveFailed{"starter_container_remove_failed"};
inline constexpr std::string_view kStarterDockerFailed{"starter_docker_failed"};
inline constexpr std::string_view kStarterEnginesAbsent{"starter_engines_absent"};
inline constexpr std::string_view kStarterImageAbsent{"starter_image_absent"};
inline constexpr std::string_view kStarterImageNotAllowed{"starter_image_not_allowed"};
inline constexpr std::string_view kStarterImageReferenceInvalid{"starter_image_reference_invalid"};
inline constexpr std::string_view kStarterRequestInvalid{"starter_request_invalid"};
inline constexpr std::string_view kStarterRosEnvironmentUnavailable{"starter_ros_environment_unavailable"};
inline constexpr std::string_view kStarterTemplateUnknown{"starter_template_unknown"};
inline constexpr std::string_view kStarterUnreachable{"starter_unreachable"};
inline constexpr std::string_view kStarterValueInvalid{"starter_value_invalid"};
inline constexpr std::string_view kStarterValueMissing{"starter_value_missing"};
inline constexpr std::string_view kStarterValueUnexpected{"starter_value_unexpected"};
inline constexpr std::string_view kStartupScenarioLoadFailed{"startup_scenario_load_failed"};
inline constexpr std::string_view kStatusRecordInvalid{"status_record_invalid"};
inline constexpr std::string_view kStopAcceptedCoveredInvalid{"stop_accepted_covered_invalid"};
inline constexpr std::string_view kStopAcceptedIdentityInvalid{"stop_accepted_identity_invalid"};
inline constexpr std::string_view kStopAcceptedRevisionOrTimeInvalid{"stop_accepted_revision_or_time_invalid"};
inline constexpr std::string_view kStopAcceptedRunInvalid{"stop_accepted_run_invalid"};
inline constexpr std::string_view kStopAcceptedStaleDiagnosticsInvalid{"stop_accepted_stale_diagnostics_invalid"};
inline constexpr std::string_view kStopAcceptedWideningInvalid{"stop_accepted_widening_invalid"};
inline constexpr std::string_view kStopCertified{"stop_certified"};
inline constexpr std::string_view kStopComponentTargetInvalid{"stop_component_target_invalid"};
inline constexpr std::string_view kStopComponentTargetsNotCanonical{"stop_component_targets_not_canonical"};
inline constexpr std::string_view kStopFailed{"stop_failed"};
inline constexpr std::string_view kStopFenceDegraded{"stop_fence_degraded"};
inline constexpr std::string_view kStopLaneIndexExhausted{"stop_lane_index_exhausted"};
inline constexpr std::string_view kStopMetadataUnavailable{"stop_metadata_unavailable"};
inline constexpr std::string_view kStopModeNotSoftOnPath{"stop_mode_not_soft_on_path"};
inline constexpr std::string_view kStopModeNotSpringBackHold{"stop_mode_not_spring_back_hold"};
inline constexpr std::string_view kStopNotCertified{"stop_not_certified"};
inline constexpr std::string_view kStopNotContained{"stop_not_contained"};
inline constexpr std::string_view kStopOperationTargetInvalid{"stop_operation_target_invalid"};
inline constexpr std::string_view kStopOperationTargetsNotCanonical{"stop_operation_targets_not_canonical"};
inline constexpr std::string_view kStopProgressException{"stop_progress_exception"};
inline constexpr std::string_view kStopReasonInvalid{"stop_reason_invalid"};
inline constexpr std::string_view kStopRequestAttributionInvalid{"stop_request_attribution_invalid"};
inline constexpr std::string_view kStopRequestContextInvalid{"stop_request_context_invalid"};
inline constexpr std::string_view kStopResourceTargetInvalid{"stop_resource_target_invalid"};
inline constexpr std::string_view kStopResourceTargetsNotCanonical{"stop_resource_targets_not_canonical"};
inline constexpr std::string_view kStopStageCompletionException{"stop_stage_completion_exception"};
inline constexpr std::string_view kStopStageSupersededBeforeDispatch{"stop_stage_superseded_before_dispatch"};
inline constexpr std::string_view kStopStageWatchdogExpired{"stop_stage_watchdog_expired"};
inline constexpr std::string_view kStopStateUnavailable{"stop_state_unavailable"};
inline constexpr std::string_view kStopUnconfirmed{"stop_unconfirmed"};
inline constexpr std::string_view kStoppedByEarlierFailure{"stopped_by_earlier_failure"};
inline constexpr std::string_view kStoppedByEstop{"stopped_by_estop"};
inline constexpr std::string_view kStrongerAuthorityActive{"stronger_authority_active"};
inline constexpr std::string_view kSyntaxTreeTooLarge{"syntax_tree_too_large"};
inline constexpr std::string_view kTcpDefinitionInvalid{"tcp_definition_invalid"};
inline constexpr std::string_view kTcpNameDuplicate{"tcp_name_duplicate"};
inline constexpr std::string_view kTcpOffsetNotApplied{"tcp_offset_not_applied"};
inline constexpr std::string_view kTcpParentUnknown{"tcp_parent_unknown"};
inline constexpr std::string_view kTerminalCleanupPending{"terminal_cleanup_pending"};
inline constexpr std::string_view kTerminalPublicationInProgress{"terminal_publication_in_progress"};
inline constexpr std::string_view kTerminalStateNotZero{"terminal_state_not_zero"};
inline constexpr std::string_view kTextTooLong{"text_too_long"};
inline constexpr std::string_view kTfLookupFailed{"tf_lookup_failed"};
inline constexpr std::string_view kTooFewCalibrationSamples{"too_few_calibration_samples"};
inline constexpr std::string_view kTooFewValidationSamples{"too_few_validation_samples"};
inline constexpr std::string_view kTooManyTokens{"too_many_tokens"};
inline constexpr std::string_view kToolContextNotApplied{"tool_context_not_applied"};
inline constexpr std::string_view kToolLaneRequired{"tool_lane_required"};
inline constexpr std::string_view kToolMeshNotDraftAuthorized{"tool_mesh_not_draft_authorized"};
inline constexpr std::string_view kToolPneumaticIoRequired{"tool_pneumatic_io_required"};
inline constexpr std::string_view kTrackingErrorExceeded{"tracking_error_exceeded"};
inline constexpr std::string_view kTrackingSampleInvalid{"tracking_sample_invalid"};
inline constexpr std::string_view kTrajectorySpliceArithmeticUnrepresentable{"trajectory_splice_arithmetic_unrepresentable"};
inline constexpr std::string_view kTrajectorySpliceMilestonesInvalid{"trajectory_splice_milestones_invalid"};
inline constexpr std::string_view kTrajectoryTooShort{"trajectory_too_short"};
inline constexpr std::string_view kTrustedAuthenticationAdapterInvalid{"trusted_authentication_adapter_invalid"};
inline constexpr std::string_view kUnexpectedEnd{"unexpected_end"};
inline constexpr std::string_view kUnexpectedToken{"unexpected_token"};
inline constexpr std::string_view kUnknownFault{"unknown_fault"};
inline constexpr std::string_view kUnknownFunction{"unknown_function"};
inline constexpr std::string_view kUnknownJointName{"unknown_joint_name"};
inline constexpr std::string_view kUnknownNonStdException{"unknown_non_std_exception"};
inline constexpr std::string_view kUnresolvedNamedTarget{"unresolved_named_target"};
inline constexpr std::string_view kUnsupportedCapability{"unsupported_capability"};
inline constexpr std::string_view kUnsupportedJointDynamicsLimit{"unsupported_joint_dynamics_limit"};
inline constexpr std::string_view kUnterminatedString{"unterminated_string"};
inline constexpr std::string_view kUpstreamHttpError{"upstream_http_error"};
inline constexpr std::string_view kUpstreamResponseInvalid{"upstream_response_invalid"};
inline constexpr std::string_view kUpstreamResponseOversized{"upstream_response_oversized"};
inline constexpr std::string_view kUpstreamTimeout{"upstream_timeout"};
inline constexpr std::string_view kUpstreamUnavailable{"upstream_unavailable"};
inline constexpr std::string_view kUrgentLinkCapacityExceeded{"urgent_link_capacity_exceeded"};
inline constexpr std::string_view kUrgentLinkLost{"urgent_link_lost"};
inline constexpr std::string_view kValidatingTransitionRejected{"validating_transition_rejected"};
inline constexpr std::string_view kValidationCollision{"validation_collision"};
inline constexpr std::string_view kValidationDeferred{"validation_deferred"};
inline constexpr std::string_view kValidationDeferredRuntimeMonitorActive{"validation_deferred_runtime_monitor_active"};
inline constexpr std::string_view kValidationFailed{"validation_failed"};
inline constexpr std::string_view kValidationLimitsViolation{"validation_limits_violation"};
inline constexpr std::string_view kValueInvalid{"value_invalid"};
inline constexpr std::string_view kViewerModelAssetInvalid{"viewer_model_asset_invalid"};
inline constexpr std::string_view kViewerModelAssetUnavailable{"viewer_model_asset_unavailable"};
inline constexpr std::string_view kViewerModelResourceNotFound{"viewer_model_resource_not_found"};
inline constexpr std::string_view kViewerModelSelectionStale{"viewer_model_selection_stale"};
inline constexpr std::string_view kVolatileMotionTraceUnavailable{"volatile_motion_trace_unavailable"};
inline constexpr std::string_view kWatchValueConditionUnsupported{"watch_value_condition_unsupported"};
inline constexpr std::string_view kWrongArgumentCount{"wrong_argument_count"};
inline constexpr std::string_view kWrongIoSeqNumber{"wrong_io_seq_number"};
inline constexpr std::string_view kXarmArming{"xarm_arming"};
inline constexpr std::string_view kXarmJointAnglesUnavailable{"xarm_joint_angles_unavailable"};
inline constexpr std::string_view kXarmMeasuredJointsDisagree{"xarm_measured_joints_disagree"};
inline constexpr std::string_view kXarmNotReady{"xarm_not_ready"};
inline constexpr std::string_view kXarmStatusUnavailable{"xarm_status_unavailable"};
inline constexpr std::string_view kZeroSpeedHoldTimeout{"zero_speed_hold_timeout"};

/// Every live catalogued code, sorted by code text (byte order).
inline constexpr std::array<std::string_view, 1945> kSortedCodes{
    kActionNotAllowed,
    kActionServerUnavailable,
    kActivationAuthoringCaptureMismatch,
    kActivationDeploymentMissing,
    kActivationInputChangedAfterConfirmation,
    kActivationInputIncomplete,
    kActivationModelPreparationFailed,
    kActivationModelProfileInvalid,
    kActivationModelSourceChanged,
    kActivationModelSourceInvalid,
    kActivationPreparationFailed,
    kActivationPreparationInvalid,
    kActivationPreparationRequestOversized,
    kActivationPreparationResultNotFound,
    kActivationPreparationTimeout,
    kActivationPreparerBusy,
    kActivationPreparerOutputOversized,
    kActivationPreparerResponseInvalid,
    kActivationPreparerUnavailable,
    kActivationSourceProjectUnavailable,
    kActiveBundlePublicationNotCurrent,
    kActiveBundlePublicationReadUncertain,
    kActiveBundlePublicationReceiptMismatch,
    kActiveNativeProjectionInitializationPending,
    kActiveNativeProjectionUnavailable,
    kActiveTcpResetFailed,
    kActivityRecordInvalid,
    kActualInstalledStateUnknown,
    kAdapterConfigurationInvalid,
    kAddressedParticipantStopSettlementUnavailable,
    kAdmissionUnavailable,
    kAiModelApiKeyEnvInvalid,
    kAiModelConfigInvalid,
    kAiModelExited,
    kAiModelTokenUnavailable,
    kAlarmOwnerUnavailable,
    kAlarmsProjectionInvalid,
    kAlarmsProjectionUnavailable,
    kAliNoCandidate,
    kAliNonzeroStartAccelUnsupported,
    kAmbiguousReference,
    kApplicationExited,
    kApplicationStopping,
    kAppliedProgramProjectionInvalid,
    kAppliedProgramStatusProjectionInvalid,
    kAppliedProgramUnavailable,
    kApplyAcknowledgementOutcomeUnknown,
    kApplyAdmissionFailed,
    kApplyBusy,
    kApplyFenceAcquireFailed,
    kApplyFenceEffectUnknown,
    kApplyFenceEvidenceFailed,
    kApplyInProgress,
    kApplyProgressionFailed,
    kApplyRefusedActiveExecution,
    kApplyRefusedCycleStatusUnavailable,
    kApplyRefusedInterventionOrRecovery,
    kApplyRefusedRecoveryRequired,
    kApplyRefusedResettingExecution,
    kApplyRefusedRunInProgress,
    kApplyRefusedStartingExecution,
    kApplyRefusedStoppingExecution,
    kApplyRefusedTerminalAwaitingReset,
    kApplyRejected,
    kApplyRequiresIdleKeptComponent,
    kApplyRequiresInactiveComponent,
    kApplyStatusNotFound,
    kApplyStatusUnavailable,
    kAssessmentStale,
    kAssistantAiModelAbsent,
    kAssistantAiModelComponentMissing,
    kAssistantAiModelNotEnabled,
    kAssistantAuditInvalid,
    kAssistantCallbackArgumentsInvalid,
    kAssistantCallbackContextInvalid,
    kAssistantCallbackContextStale,
    kAssistantCallbackEffectRejected,
    kAssistantCallbackInvalid,
    kAssistantCallbackModeRejected,
    kAssistantCallbackOversized,
    kAssistantCallbackRejected,
    kAssistantCallbackTimeout,
    kAssistantCallbackToolNotFound,
    kAssistantCallbackToolUnavailable,
    kAssistantCallbackUnavailable,
    kAssistantCatalogMismatch,
    kAssistantComponentAbsent,
    kAssistantComponentDuplicate,
    kAssistantComponentNotEnabled,
    kAssistantModeContextInvalid,
    kAssistantModeNotFound,
    kAssistantModeProjectionInvalid,
    kAssistantModeProjectionUnavailable,
    kAssistantModelComponentUnresolved,
    kAssistantNodeNotFound,
    kAssistantOwnerResponseInvalid,
    kAssistantOwnerResponseOversized,
    kAssistantProfileHasNoChatMode,
    kAssistantProgramActive,
    kAssistantProjectionInvalid,
    kAssistantProjectionStale,
    kAssistantProjectionUnavailable,
    kAssistantProviderConfigurationInvalid,
    kAssistantProviderRejected,
    kAssistantProviderResponseInvalid,
    kAssistantProviderResponseOversized,
    kAssistantProviderTimeout,
    kAssistantProviderUnavailable,
    kAssistantRepeatedToolFailure,
    kAssistantRequestCapacityExhausted,
    kAssistantRequestFailed,
    kAssistantRequestIdConflict,
    kAssistantRequestInvalid,
    kAssistantRequestInvalidJson,
    kAssistantRequestNotFound,
    kAssistantRequestOversized,
    kAssistantRequestUnavailable,
    kAssistantSchemaInvalid,
    kAssistantSkillBodyUnavailable,
    kAssistantTaskFailed,
    kAssistantTaskInvalid,
    kAssistantTimeout,
    kAssistantToolArgumentsInvalid,
    kAssistantToolEffectRejected,
    kAssistantToolOutOfMode,
    kAssistantToolOwnerUnavailable,
    kAttachActiveTcpNotHolder,
    kAttachActiveTcpUnavailable,
    kAttachHolderUnavailable,
    kAuthoredSceneAdmissionReconciliationFailed,
    kAuthoringAdmissionProjectionInvalid,
    kAuthoringAdmissionProjectionUnavailable,
    kAuthoringClaimInvalid,
    kAuthoringForestRootCount,
    kAuthoringNodeChildrenIncomplete,
    kAuthoringNotReady,
    kAuthoringOwnerUnavailable,
    kAuthoringParameterRequired,
    kAuthoringProgramInvalid,
    kAuthoritativeReplanValidatingFailed,
    kAuthoritativeValidationReplanFailed,
    kAutomaticGoalCancelNotSent,
    kAutomaticGoalCancelSent,
    kBackendDispatchRejected,
    kBbSourceNotReady,
    kBlackboardReadFailed,
    kBlackboardWriteFailed,
    kBoardInvalid,
    kBootstrapRebuild,
    kBootstrapStatus,
    kCacheMiss,
    kCachedPlanRequestFailed,
    kCameraFramesUnavailable,
    kCameraInfoMissing,
    kCapabilityMissing,
    kCapabilityNotOffered,
    kCarriedObjectLost,
    kCarriedObjectLostSignalUnavailable,
    kCarriedObjectTcpLimitReached,
    kCarrierStopUnavailable,
    kCartesianIncomplete,
    kCartesianModelDynamicsLimitsUnavailable,
    kCartesianNumericOptionInvalid,
    kCartesianPathMovingTakeoverRefused,
    kCartesianPathParameterInvalid,
    kCartesianPathToleranceExceeded,
    kCartesianPathTooDense,
    kCartesianRequestInvalid,
    kCartesianResourceBudgetExceeded,
    kCartesianStartWaypointMismatch,
    kCartesianTcpLinearSpeedMissing,
    kCartesianTrajectoryInterpolantInvalid,
    kCartesianTrajectoryInterpolantJointMappingInvalid,
    kCartesianWaypointCorrespondenceInvalid,
    kCartesianWaypointNotFinite,
    kCatalogSchemaInvalidValue,
    kCellAdmissionLivenessPublicationUnsupported,
    kCellAdmissionOperatorAlarmAttentionUnsupported,
    kCellAdmissionPending,
    kCellAdmissionRequestFailed,
    kCellAdmissionResponseOversized,
    kCellCapabilityMissing,
    kCellLatched,
    kCellLayoutInvalid,
    kCellLayoutUnavailable,
    kCellMismatch,
    kClampBoundsInverted,
    kCleanupDeadlineExceeded,
    kClientIncidentInvalid,
    kCollisionBodyMissing,
    kCollisionBodyNotMounted,
    kCollisionDetected,
    kCollisionResourceCandidateSnapshotUnavailable,
    kCollisionRuleConfirmationRequired,
    kCollisionRuleIdDuplicate,
    kCollisionRuleIdInvalid,
    kCollisionRuleSelectionInvalid,
    kCollisionRuleSelectionUnresolved,
    kCollisionRuleSpringSliderUnresolved,
    kCollisionRuleValueInvalid,
    kCollisionRulesBoundExceeded,
    kCollisionValidationCancelled,
    kCollisionValidationSerialFallbackException,
    kCollisionValidationWorkerException,
    kCommandCursorOutOfRange,
    kCommandEstimateAttachRejected,
    kCommandNotAllowed,
    kCommandTargetMissing,
    kCompletionPublicationOwnerChanged,
    kComponentActionInProgress,
    kComponentActionInterruptedByStop,
    kComponentActionOutcomeUnknown,
    kComponentActionRefused,
    kComponentActionResultNotObserved,
    kComponentActionUnsupported,
    kComponentAdapterInvalid,
    kComponentAdapterLoadFailed,
    kComponentAdapterUnknown,
    kComponentAttachmentInvalid,
    kComponentAttachments,
    kComponentDefaultTcpRequired,
    kComponentDefaultTcpUnknown,
    kComponentDriverRestartFailed,
    kComponentDriverRestarted,
    kComponentEnabled,
    kComponentFault,
    kComponentFolderExists,
    kComponentFrameLookupInvalid,
    kComponentFrameLookupStale,
    kComponentGeneratedMissing,
    kComponentGroupActionEnded,
    kComponentGroupUnknown,
    kComponentInstanceGraphUnsettled,
    kComponentJointCountMismatch,
    kComponentJointInvalid,
    kComponentLaneInvalid,
    kComponentLaneRequired,
    kComponentLaneUnexpected,
    kComponentLaneUnknown,
    kComponentLaunchNotSettled,
    kComponentLifecycle,
    kComponentLifecycleDeadlineExpired,
    kComponentLimitExceeded,
    kComponentManifestInvalid,
    kComponentMeshUnresolved,
    kComponentModelUnavailable,
    kComponentModelUnreadable,
    kComponentNotEnabled,
    kComponentNotFound,
    kComponentNotPrepared,
    kComponentNotReady,
    kComponentNotRegistered,
    kComponentOwnerFailed,
    kComponentOwnerStalled,
    kComponentPackageConflict,
    kComponentProcessKilled,
    kComponentProcessStartFailed,
    kComponentProcessStopFailed,
    kComponentQuiesceNotDrained,
    kComponentRebootTimeout,
    kComponentRebooting,
    kComponentRecoveryConfirmationChanged,
    kComponentReferenceMissing,
    kComponentRegistrationStale,
    kComponentRoleUnknownLink,
    kComponentRouteUnavailable,
    kComponentRuntimeScaleMismatch,
    kComponentScenarioMismatch,
    kComponentStateUnknown,
    kComponentStreamAbsent,
    kComponentStreamDeclarationInvalid,
    kComponentStreamOverrideInvalid,
    kComponentStreamStale,
    kComponentUnhealthy,
    kComposerAppliedProgramValidationFailed,
    kComposerAuthoringChildCapacityExceeded,
    kComposerAuthoringClaimInvalid,
    kComposerAuthoringClaimTransferInvalid,
    kComposerAuthoringClaimUncertain,
    kComposerAuthoringDraftIncomplete,
    kComposerAuthoringFieldInvalid,
    kComposerAuthoringForestCycleInvalid,
    kComposerAuthoringForestDepthExceeded,
    kComposerAuthoringForestInvalid,
    kComposerAuthoringForestSizeExceeded,
    kComposerAuthoringMutationUnsupported,
    kComposerAuthoringNodeDuplicate,
    kComposerAuthoringNodeShapeInvalid,
    kComposerAuthoringNodeUnknown,
    kComposerAuthoringOutcomeInvalid,
    kComposerAuthoringParameterUnknown,
    kComposerAuthoringPositionsInvalid,
    kComposerAuthoringRecoveryBlocked,
    kComposerAuthoringReleaseUncertain,
    kComposerAuthoringValuePathInvalid,
    kComposerDraftCatalogInvalid,
    kComposerDraftDiscardConfirmationRequired,
    kComposerDraftIdInvalid,
    kComposerDraftIdStale,
    kComposerDraftInvalid,
    kComposerDraftRevisionExhausted,
    kComposerDraftRevisionInvalid,
    kComposerDraftRevisionStale,
    kComposerDraftToolUnsupported,
    kComposerDraftUnavailable,
    kComposerDraftValidationFailed,
    kComposerInternalFailure,
    kComposerRequestBodyOversized,
    kComposerRetainedDraftInvalid,
    kComposerSavedPathUnavailable,
    kComposerSavedProgramUnavailable,
    kComposerSettingsFileUnreadable,
    kComposerSettingsLocationUnconfigured,
    kComposerSettingsNotDamaged,
    kComposerSettingsPersistenceFailed,
    kComposerSettingsProfileLimit,
    kComposerSettingsProfileNameInvalid,
    kComposerSettingsProfileNotFound,
    kComposerSettingsRevisionStale,
    kComposerWorkspaceDomainIdentityChanged,
    kComposerWorkspaceFailedClosed,
    kComposerWorkspaceInstallContractInvalid,
    kComposerWorkspaceInstallFailed,
    kComposerWorkspaceInstallScopeInvalid,
    kComposerWorkspaceProjectInvalid,
    kComposerWorkspaceRevisionExhausted,
    kComposerWorkspaceSnapshotBusy,
    kComposerWorkspaceStale,
    kConfidenceBelowMin,
    kConfigurationApplyOldClaimsChanged,
    kConfigurationApplyOldDomainUnavailable,
    kConfigurationApplyOldFenceHeld,
    kConfigurationApplyOldFenceUnsettled,
    kConfigurationApplyOriginalClaimUnavailable,
    kConfigurationFenceRequestConflict,
    kConfigurationMismatch,
    kConfigurationPreservationFailed,
    kConfigurationSettlementFailed,
    kConfiguredRobotMeasuredStateUnavailable,
    kConfirmationRequired,
    kConfirmationStale,
    kConflictingActiveProjection,
    kContactBeforeTerminalWindow,
    kContactCompressionStepExceeded,
    kContactPenetrationExceeded,
    kContactReleaseEnteringStateIdentityMismatch,
    kContactReleaseEnteringStateInvalid,
    kContactReleaseFinalSampleMissing,
    kContactReleaseInitialSampleMissing,
    kContactReleaseStateMissingInitialDepth,
    kContactReleaseSummaryIdentityMismatch,
    kContactReleaseViolationPolicyIndexInvalid,
    kContactReleaseViolationRecordMissing,
    kContactRulePairBoundExceeded,
    kContactRuleSummaryIdentityMismatch,
    kContactRuleViolation,
    kContainerConfigurationRequired,
    kContainerIdentityMismatch,
    kControlEpochChanged,
    kControlFreshnessExpired,
    kControlFreshnessInvalid,
    kControlLinkClosed,
    kControlMonotonicClockInvalid,
    kControlProjectionStale,
    kControlProjectionSynchronizing,
    kControlSessionOrdinaryCommandPending,
    kControlSessionRuntimeScalePending,
    kControlledHardStopNotInstalled,
    kControlledHardStopRejected,
    kControllerBindingLost,
    kControllerBindingRejected,
    kControllerCancelTimeout,
    kControllerCycleLate,
    kControllerFeedbackTimeout,
    kControllerGoalDispatchFailed,
    kControllerGoalRejected,
    kControllerGoalResponseTimeout,
    kControllerManagerUnavailable,
    kControllerResultFailed,
    kControllersStoppedAfterEstop,
    kCovarianceExceeded,
    kCriticalProgressSequenceRegressed,
    kCriticalProgressStale,
    kCurrentRouteMissing,
    kCurrentRouteReadFailed,
    kCurrentRouteUnqualified,
    kCustomTcpContactBodyUnknown,
    kCustomTcpNameCollision,
    kCustomTcpParentUnknown,
    kCycleRecoveryActionRejected,
    kCycleRecoveryOfferStale,
    kDataExchangeAdapterError,
    kDataExchangeComponentBusy,
    kDataExchangeDescriptionIncompatible,
    kDataExchangeFailed,
    kDataExchangeGoalRejected,
    kDataExchangePeerLost,
    kDataExchangeResultInvalid,
    kDataExchangeServerConflict,
    kDecelerationTimeNotLargerThanHandoff,
    kDefaultTcpUnavailable,
    kDefaultTcpUnknown,
    kDeploymentAppliedChanged,
    kDeploymentAppliedProjectionMismatch,
    kDeploymentAppliedUnavailable,
    kDeploymentApplyNothingToApply,
    kDeploymentArtifactChanged,
    kDeploymentArtifactInvalid,
    kDeploymentArtifactNotFound,
    kDeploymentArtifactPathInvalid,
    kDeploymentArtifactPermissionDenied,
    kDeploymentArtifactReadFailed,
    kDeploymentArtifactRootsUnavailable,
    kDeploymentArtifactSuffixInvalid,
    kDeploymentAttachedObjectsOverCeiling,
    kDeploymentCandidateCellMismatch,
    kDeploymentCandidateCurrentChanged,
    kDeploymentCandidateManagerStateChanged,
    kDeploymentCandidatePreviewMismatch,
    kDeploymentCandidateReceiptMismatch,
    kDeploymentCandidateReceiptStale,
    kDeploymentCandidateReceiptUnknown,
    kDeploymentCandidateRejected,
    kDeploymentCandidateSourceChanged,
    kDeploymentCandidateUnavailable,
    kDeploymentCompilerResponseInvalid,
    kDeploymentCompilerUnavailable,
    kDeploymentComponentAdditionUnavailable,
    kDeploymentControlledStopInvalid,
    kDeploymentControlledStopScopeMismatch,
    kDeploymentControlledStopUnavailable,
    kDeploymentDiscardConfirmationRequired,
    kDeploymentDraftInvalid,
    kDeploymentDraftOperationInvalid,
    kDeploymentDraftOversized,
    kDeploymentDraftPathInvalid,
    kDeploymentDraftStale,
    kDeploymentDraftUnavailable,
    kDeploymentFrameCollision,
    kDeploymentMemberMissing,
    kDeploymentMemberOwnerInactive,
    kDeploymentMemberOwnerMissing,
    kDeploymentMemberRoleRepeated,
    kDeploymentMemberRoleUnknown,
    kDeploymentMotionTargetLimitInvalid,
    kDeploymentMotionTargetLimitScopeMismatch,
    kDeploymentMotionTargetLimitUnavailable,
    kDeploymentPoseSourcesOverCeiling,
    kDeploymentRetainedDraftInvalid,
    kDeploymentRobotControllerPartWithoutRobotController,
    kDeploymentSavedPathUnavailable,
    kDeploymentSavedUnavailable,
    kDeploymentSignalMemberInactive,
    kDeploymentToolReplacementInvalid,
    kDeploymentToolUnmounted,
    kDetectionNotFound,
    kDirectControlPrimaryTargetAmbiguous,
    kDirectControlPrimaryTargetMissing,
    kDiskSpaceBelowFloor,
    kDivisionByZero,
    kDraftArgumentsInvalid,
    kDraftAuthoringMacroUnknown,
    kDraftCandidateResponseTooLarge,
    kDraftDeclarationConflict,
    kDraftDeclarationDuplicate,
    kDraftDeclarationNotFound,
    kDraftInsertIndexInvalid,
    kDraftInsertPositionInvalid,
    kDraftNodeDuplicate,
    kDraftNodeExists,
    kDraftNodeKindStale,
    kDraftNodeKindUnknown,
    kDraftNodeNotFound,
    kDraftNodeParametersIncompatible,
    kDraftPoseIntentInvalid,
    kDraftPoseInvalid,
    kDraftPoseReferenceInvalid,
    kDraftPoseReferenceUnavailable,
    kDraftSceneResourceDuplicate,
    kDraftSceneResourceExists,
    kDraftSceneResourceNotFound,
    kDraftTreeCycleInvalid,
    kDraftWrapIntentInvalid,
    kDrainStuck,
    kDuplicateComponentInstance,
    kDuplicateContactRulePair,
    kDynamicStartContactQueryInconclusive,
    kEditedOutsideManyforge,
    kEmittedTrajectorySampleInvalid,
    kEmittedTrajectoryShapeInvalid,
    kEmptyTrajectory,
    kEndEffectorTcpUnavailable,
    kEngineLinkCapacityExceeded,
    kEvaluationStepLimit,
    kEventSubscriberException,
    kExecuteControlUnavailable,
    kExecutingTransitionRejected,
    kExecutionAborted,
    kExecutionAdmissionLost,
    kExecutionAdmissionRejected,
    kExecutionAssistantTurnInProgress,
    kExecutionBackendFailed,
    kExecutionBackendStatusErrorInvalid,
    kExecutionBackendStatusIdentityInvalid,
    kExecutionBackendStatusShapeInvalid,
    kExecutionBackendStatusStateInvalid,
    kExecutionChanged,
    kExecutionCommandAcceptFailed,
    kExecutionCommandInvalid,
    kExecutionCommandLaneBusy,
    kExecutionCommandOversized,
    kExecutionCommandRejected,
    kExecutionCommandResponseInvalid,
    kExecutionCommandResponseOversized,
    kExecutionCommandTransportFailure,
    kExecutionComponentCommandUnsupported,
    kExecutionControlCommandInProgress,
    kExecutionControlCommandUnsupported,
    kExecutionControlDeliveryUncertain,
    kExecutionControlIngressBusy,
    kExecutionControlPayloadInvalid,
    kExecutionControlProjectionInvalid,
    kExecutionCriticalFault,
    kExecutionDeploymentDraftUnapplied,
    kExecutionEffectUncertain,
    kExecutionEventMirrorBehind,
    kExecutionEventMirrorUnavailable,
    kExecutionEventStreamDead,
    kExecutionEventStreamFailed,
    kExecutionEventStreamInvalid,
    kExecutionEventSubscribersFull,
    kExecutionEventSubscriptionInvalid,
    kExecutionFrameTransformUnavailable,
    kExecutionHostConditionEnded,
    kExecutionHostExited,
    kExecutionHostIncompatible,
    kExecutionHostInternalFault,
    kExecutionHostLate,
    kExecutionHostPlannedStopOverrun,
    kExecutionHostScalePreparationInvalid,
    kExecutionHostShutdownStepIncomplete,
    kExecutionIdentityProjectionInvalid,
    kExecutionIoOutputLaneBusy,
    kExecutionNotInFlight,
    kExecutionObservationCancelled,
    kExecutionObservationCommandUnsupported,
    kExecutionObservationCursorInvalid,
    kExecutionObservationProjectionInvalid,
    kExecutionOperationContextAmbiguous,
    kExecutionOperationContextUnavailable,
    kExecutionOperationObservationChanged,
    kExecutionOperationPathInvalid,
    kExecutionOperationTargetUnavailable,
    kExecutionOrdinaryCommandUnsupported,
    kExecutionOwnerConnectionLost,
    kExecutionOwnerNotReady,
    kExecutionOwnerUnavailable,
    kExecutionPlanningJobsBusy,
    kExecutionProgramDraftUnapplied,
    kExecutionProgressGenerationUnavailable,
    kExecutionRejected,
    kExecutionRequestAttributionInvalid,
    kExecutionRuntimeScaleLaneBusy,
    kExecutionSceneReadLaneBusy,
    kExecutionSubmissionLaneBusy,
    kExecutionTargetBindingUnavailable,
    kExecutionTargetFrameStateUnavailable,
    kExecutionTargetFrameUnavailable,
    kExecutionTargetObservationUnavailable,
    kExecutionTargetUnavailable,
    kExecutionTargetsProjectionInvalid,
    kExecutionTimeout,
    kExpressionCheckExclusionInvalid,
    kExpressionEnvironmentInvalid,
    kExpressionEvaluationFailed,
    kFailedNotRetryable,
    kFailedValidationAckRejected,
    kFailedValidationRetryable,
    kFaultCommunication,
    kFaultDrive,
    kFaultExternalControl,
    kFaultLimitViolation,
    kFaultMotionInvalid,
    kFaultPerceptionConfigurationInvalid,
    kFaultProcessExited,
    kFaultProtectiveStop,
    kFaultProviderNotAnswering,
    kFaultRosTransportFailed,
    kFaultSafeguardStop,
    kFaultSelfCollision,
    kFaultStreamStale,
    kFaultVendor,
    kFinalSampleNotSeparated,
    kFloatLiteralOutOfRange,
    kFrameMissing,
    kFrameNotMounted,
    kFrameOrPoseInvalid,
    kFrameTransformFailed,
    kFrameUnresolved,
    kFullStopRequestAttributionInvalid,
    kFullStopRequestContextInvalid,
    kGeneratedToolParametersRequired,
    kGeneratedToolWiringInvalid,
    kGeneratedToolWiringMissing,
    kGeneratedToolWiringUnknown,
    kGlobalRuleStateOperandUnsupported,
    kGoalFrameInlinePoseUnsupported,
    kGoalFrameMotionPreviewUnsupported,
    kGoalFrameStartStateUnavailable,
    kGoalUnverifiable,
    kGraspConfirmationInvalid,
    kGraspConfirmationLost,
    kGraspConfirmationSourceMissing,
    kGraspContactBeforeTerminalWindow,
    kGraspNotConfirmed,
    kGripBodyMissing,
    kGripBodyUnknown,
    kGripperActionServerUnavailable,
    kGripperBusy,
    kGripperCommandNotAuthorized,
    kGripperCommandSubscriberUnavailable,
    kGripperDisplayOwnerUnavailable,
    kGripperDwellTimeout,
    kGripperFeedbackUnavailable,
    kGripperGoalAborted,
    kGripperGoalDispatchFailed,
    kGripperGoalRejected,
    kGripperInvalidCommand,
    kGripperNotConfigured,
    kGripperPartNotHeld,
    kGripperProjectionFailed,
    kGripperRequestAckTimeout,
    kGripperRequestFailed,
    kGripperResultFailed,
    kGripperResultTimeout,
    kGripperStateFeedbackStale,
    kGripperStateFeedbackUnavailable,
    kGripperStateNotFinite,
    kGripperStatePublisherUnavailable,
    kGripperStateUnavailable,
    kGripperStatusNotMatched,
    kGripperStatusUnavailable,
    kGripperTransportKindInvalid,
    kGripperWaitStale,
    kGripperWaitTimeout,
    kHandeyeUnavailable,
    kHeadlessAdapterEpochExhausted,
    kHeadlessAdapterSequenceExhausted,
    kHeadlessApiClosed,
    kHeadlessApiConfigurationInvalid,
    kHeadlessApiInternalFailure,
    kHeadlessCliInvalid,
    kHeadlessComponentFaultInvalid,
    kHeadlessConnectionLimitReached,
    kHeadlessDiskConditionInvalid,
    kHeadlessHttpError,
    kHeadlessHttpResponseInvalid,
    kHeadlessHttpResponseOversized,
    kHeadlessHttpTimeout,
    kHeadlessHttpUnavailable,
    kHeadlessNativeBindingUnavailable,
    kHeadlessNativeInitializationFailed,
    kHeadlessObservationStreamCancelled,
    kHeadlessObservationStreamClosed,
    kHeadlessObservationStreamInvalid,
    kHeadlessOperationEventIdentityConflict,
    kHeadlessOperationEventInvalid,
    kHeadlessOperationEventSnapshotIncomplete,
    kHeadlessOperationTableInvalid,
    kHeadlessOwnerConflict,
    kHeadlessOwnerLockUnavailable,
    kHeadlessPreviousSessionReportInvalid,
    kHeadlessProgramFailureConditionInvalid,
    kHeadlessProgramModelAttemptInvalid,
    kHeadlessProjectionResponseInvalid,
    kHeadlessProjectionResponseOversized,
    kHeadlessReadResponseInvalid,
    kHeadlessRequestBodyOversized,
    kHeadlessRuntimeFaultInvalid,
    kHeadlessRuntimeProjectionInvalid,
    kHeadlessRuntimeSnapshotUnavailable,
    kHeadlessSourceInvalid,
    kHeadlessValueInvalid,
    kHeadlessViewerPoseCancelled,
    kHeadlessViewerPoseClosed,
    kHeadlessViewerPoseInvalid,
    kHistorianCaptureNotFound,
    kHistorianClosed,
    kHistorianConfigurationInvalid,
    kHistorianEventIdentityConflict,
    kHistorianEventInvalid,
    kHistorianEventNotFound,
    kHistorianInternalFailure,
    kHistorianOwnerBusy,
    kHistorianOwnerUnavailable,
    kHistorianPathInvalid,
    kHistorianProjectionFailure,
    kHistorianQueryInvalid,
    kHistorianQueueOverflow,
    kHistorianRequestInvalid,
    kHistorianResponseInvalid,
    kHistorianSequenceRolloverRequired,
    kHistorianStorageBusy,
    kHistorianStorageChanged,
    kHistorianStorageCorrupt,
    kHistorianStorageFailure,
    kHistorianStorageForeign,
    kHistorianStorageFull,
    kHistorianStorageUnsupported,
    kHistorianStoreFailure,
    kHistorianTimeoutInvalid,
    kHistorianValueInvalid,
    kHistorianWireInvalid,
    kIkFailed,
    kIncompatibleOwner,
    kInitialPathDeviationExceedsLimit,
    kInitialPathProjectionFailed,
    kInitialSampleInContact,
    kInitialScenePreparationFailed,
    kInitialSceneProjectionFailed,
    kInitialSceneProjectionUncertain,
    kInitialVelocityDeviationExceedsLimit,
    kInputNotFresh,
    kInstalledComponentLifecycleUnavailable,
    kInstalledProcessInspectionScopeStale,
    kInstalledProcessInspectionUnavailable,
    kInstalledProcessInventoryExceedsBound,
    kInstalledProcessInventoryInvalid,
    kInstanceUnavailable,
    kInsufficientReleaseProgress,
    kIntegerLiteralOutOfRange,
    kIntegerOverflow,
    kInternalError,
    kInterpolatedAccelerationLimitExceeded,
    kInterpolatedJerkLimitExceeded,
    kInterruptConditionKeyRefused,
    kInterruptFault,
    kInterruptKeyInitialRequired,
    kInterruptSourceUnavailable,
    kInterruptStructuredValueEmpty,
    kInterruptStructuredValueKeyInvalid,
    kInterruptStructuredValueNumberNonFinite,
    kInterruptStructuredValueStringNotNfc,
    kInterruptStructuredValueStringTooLong,
    kInterruptStructuredValueTooManyEntries,
    kInterventionAckRejected,
    kInterventionRequired,
    kInvalidCharacter,
    kInvalidCollisionRule,
    kInvalidContactRuleSampleFractions,
    kInvalidCovariance,
    kInvalidDetectionArray,
    kInvalidEscape,
    kInvalidGripperSemantics,
    kInvalidInstanceId,
    kInvalidJointDynamicsLimit,
    kInvalidJointState,
    kInvalidMessage,
    kInvalidName,
    kInvalidNumber,
    kInvalidPose,
    kInvalidProjectedVelocity,
    kInvalidQuaternion,
    kInvalidRequest,
    kInvalidRuntimeVelocityScaleAtTrip,
    kInvalidSamplePeriodS,
    kInvalidSelectionContext,
    kInvalidSelectionOutcome,
    kInvalidSelectionResponse,
    kInvalidSourceSnapshot,
    kInvalidStateTransition,
    kInvalidStopDeadlineS,
    kInvalidStopTrajDeltaS,
    kInvalidTimestamp,
    kInvalidTransform,
    kInvalidUtf8,
    kInvalidValue,
    kInvariantViolation,
    kIoConditionStringBoundExceeded,
    kIoConditionValueNonfinite,
    kIoDeviceSendersGone,
    kIoDeviceStalled,
    kIoIngressBlocked,
    kIoInputNotMatched,
    kIoInputUnavailable,
    kIoManualWriteMotionExecuting,
    kIoMockInputInvalid,
    kIoMockInputRequired,
    kIoOutputAcceptanceUnknown,
    kIoOutputAliasPredecessorMismatch,
    kIoOutputAliasRebindStale,
    kIoOutputControllerOwned,
    kIoOutputDriverGenerationStale,
    kIoOutputDriverRetired,
    kIoOutputExternallySet,
    kIoOutputNamedTwice,
    kIoOutputNotApplied,
    kIoOutputNotSubmitted,
    kIoOutputOverwritten,
    kIoOutputProviderMismatch,
    kIoOutputPublicationConflict,
    kIoOutputPublicationInvalid,
    kIoOutputSourceRejected,
    kIoOutputWriteFailed,
    kIoOutputsSeveralDevices,
    kIoOwnerRecoveryInvalid,
    kIoOwnerRecoveryStale,
    kIoProviderInstallationFailed,
    kIoProviderLifecycleUnavailable,
    kIoProviderTransportUnavailable,
    kIoResourcePreparationIncomplete,
    kIoRosOutputSetupFailed,
    kIoRosOwnerMismatch,
    kIoRosSubscriptionFailed,
    kIoRuleBaselineUnavailable,
    kIoRuleEvaluationFailed,
    kIoRuleOutcomeInvalid,
    kIoRuleRegistrationRetired,
    kIoRuleScopeStale,
    kIoRuleStateAcquisitionInvalid,
    kIoRuleStateContextInvalid,
    kIoRuleStateRowInvalid,
    kIoRuleStateRowsNotCanonical,
    kIoRuleTeardownRetireFailed,
    kIoSignalCatalogStale,
    kIoSignalDirectionMismatch,
    kIoSignalPublicationUnconfirmed,
    kIoSignalServiceUnavailable,
    kIoSignalTransitionUnsupported,
    kIoSignalTypeMismatch,
    kIoSignalUnbound,
    kIoSignalUnknown,
    kIoSourceUnavailable,
    kIoSourceUnknown,
    kIoWaitRefused,
    kIoWaitTimeout,
    kIoWatchConditionUnsupported,
    kIoWatchReleased,
    kIsaacReadinessTimeout,
    kIsaacStartFailed,
    kJointSetIncomplete,
    kJointTopicMismatch,
    kJournaldUnavailable,
    kJsonParse,
    kKernelApplyFenceRequestFailed,
    kKernelOwnerUnavailable,
    kKeyDeclarationChanged,
    kKeyNotDeclaredPersistent,
    kKinematicCoordinateMissing,
    kLateCancelKernelUnavailable,
    kLateCancelOwnerChanged,
    kLateCancelOwnerUnavailable,
    kLateCancelSessionUnavailable,
    kLinkSchemaVersionMismatch,
    kLiveSceneSnapshotUnavailable,
    kManagerApplyAcceptanceInvalid,
    kManagerApplyFailure,
    kManagerApplyRejected,
    kManagerApplyStatusInvalid,
    kManagerApplySubmissionUncertain,
    kManagerApplyUnavailable,
    kManagerCandidateIntentInvalid,
    kManagerCommandInvalid,
    kManagerCommandLaneBusy,
    kManagerCommandOversized,
    kManagerCommandRejected,
    kManagerCommandResponseInvalid,
    kManagerCommandResponseOversized,
    kManagerCommandTransportFailure,
    kManagerCommandUnavailable,
    kManagerConnectionLost,
    kManagerDescriptorsExhausted,
    kManagerLivenessNotCurrent,
    kManagerLivenessPacketRefused,
    kManagerPlannedStopOverrun,
    kManagerProjectionUnavailable,
    kManagerRunFolderHoldsPreviousRun,
    kManagerRuntimeUnavailable,
    kManagerSceneRuntimeRequestInvalid,
    kManagerSceneRuntimeResponseInvalid,
    kManagerSceneRuntimeUnavailable,
    kManagerSourceInvalid,
    kManagerSourceUnavailable,
    kManagerStartupFailed,
    kManagerStateMarkerIntegrityError,
    kManagerStatusSectionOversized,
    kManagerStatusStreamInvalid,
    kManagerStatusSubscribersFull,
    kManagerStatusUnavailable,
    kManualControlNotReady,
    kManualControlTargetBusy,
    kManualHandoverCleanupIncomplete,
    kManualHandoverContextInvalid,
    kManualHandoverEvidenceInvalid,
    kManualHandoverQueryUnavailable,
    kManualHandoverRequired,
    kManualHandoverScopeStale,
    kManualMoveDiskCannotKeepRecords,
    kManualOperationInProgress,
    kManualOperationScopeStale,
    kMeasuredSourceUnavailable,
    kMeshDepthVertexCapReached,
    kMeshNotClosed,
    kMethodFailed,
    kMethodUnknown,
    kMissingCollisionWorldSnapshotPublisher,
    kMissingCommandCursor,
    kMissingContactReleaseClearance,
    kMissingEntity,
    kMissingGraspContactClearance,
    kMissingJointDecelerationLimit,
    kMissingReference,
    kMissingRuntimeCollisionQueryEngine,
    kMissingSignedClearance,
    kMissingValue,
    kMockOutputAliasInvalid,
    kMockOutputConfigurationInvalid,
    kMockOutputGenerationMismatch,
    kMockSimulationEnded,
    kMockSimulationIncomplete,
    kMockSimulationInvalid,
    kMockSimulationRefused,
    kMockSimulationResumeNotApplied,
    kMockSimulationRunContextRequired,
    kMockSimulationStale,
    kMockSimulationStartFailed,
    kModelAssetPayloadInvalid,
    kModelAuditCommitFailed,
    kModelAuditIdentityConflict,
    kModelAuditIdentityMissing,
    kModelAuditOutcomeInvalid,
    kModelAuditRecordInvalid,
    kModelConfidenceBelowThreshold,
    kModelContractUnavailable,
    kModelOutputContractInvalid,
    kModelReceiverConnectionLost,
    kModelReceiverRequestInvalid,
    kModelReceiverRequestOversized,
    kModelReceiverResponseInvalid,
    kModelReceiverResponseOversized,
    kModelReceiverSocketUnavailable,
    kModelReceiverUnavailable,
    kModelRequestCancelled,
    kModelRequestFailed,
    kModelRequestTimeout,
    kModelResponseParseFailed,
    kModelResponseSchemaInvalid,
    kModelSnapshotCaptureFailed,
    kModelSnapshotCaptureInvalid,
    kModelSnapshotCaptureTimeout,
    kModelSnapshotImageSourceUnavailable,
    kModelSnapshotObserverUnavailable,
    kModelSnapshotRequestInvalid,
    kModelSourcesUnknown,
    kModelTemplateVariablesMismatched,
    kModelTimeoutInvalid,
    kModelToolCallMismatched,
    kModelTransportResponseInvalid,
    kModelVelocityNotAuthorized,
    kMonitorThreadStillShuttingDown,
    kMotionAdmissionClosed,
    kMotionContinuationCaptureFailed,
    kMotionContinuationDispatchUnsettled,
    kMotionContinuationIdentityMismatch,
    kMotionContinuationUnavailable,
    kMotionGroupStopFailed,
    kMotionInterruptArmFailed,
    kMotionInterruptBackendStopFailed,
    kMotionInterruptContainingStageUnproven,
    kMotionInterruptOperationRetained,
    kMotionInterruptResultInvalid,
    kMotionInterruptResultMissing,
    kMotionInterruptSignalTrip,
    kMotionInterruptSourceActiveAtArm,
    kMotionInterruptStopFailed,
    kMotionInterruptStopStateInvalid,
    kMotionNoSignalTripMappedFailure,
    kMotionPathPreviewUnavailable,
    kMotionPreempted,
    kMotionPreviewCancelled,
    kMotionPreviewProjectionUnavailable,
    kMotionReplacementCancelled,
    kMotionSignalTripMappedFailure,
    kMotionSuperseded,
    kMotionTakeoverAuthorityMissing,
    kMotionTakeoverCleanupUnsettled,
    kMotionTakeoverNotCommitted,
    kMotionTakeoverObservationStale,
    kMotionTakeoverOwnerMissing,
    kMotionTakeoverPreparationFailed,
    kMotionTargetUnavailable,
    kMotionTraceStoreBusy,
    kMotionTriggerWriteFailed,
    kMotionValueAboveProgramLimit,
    kMountPrimaryToolRequired,
    kNativeCandidateAdapterFailure,
    kNativeCandidateBindingInvalid,
    kNativeCandidateGroupMismatch,
    kNativeCandidateRequestBindingMismatch,
    kNativeCandidateRequestNumericInvalid,
    kNativeCandidateSceneFrameReceiptInvalid,
    kNativeCandidateStartStateBindingMismatch,
    kNativeCellRegistrationInvalid,
    kNativeDiagnosticIkUnqualified,
    kNativeDiagnosticTargetInvalid,
    kNativeDiagnosticTargetMissing,
    kNativeGoalShapeInvalid,
    kNativeGoalStateCollision,
    kNativeGripperAliasOwnerMismatch,
    kNativeGripperAliasReadinessMismatch,
    kNativeGripperAliasSetInvalid,
    kNativeGripperReadinessCrossesBinding,
    kNativeGripperReadinessDropped,
    kNativeGripperReadinessInvalid,
    kNativeGripperRetainedIdentityChanged,
    kNativeGripperRouteRebindBusy,
    kNativeGripperRouteRebindFailed,
    kNativeGripperRouteRebindUnverified,
    kNativeGripperStateChannelBindingMismatch,
    kNativeGripperStateChannelUnavailable,
    kNativeGripperStatusUnavailable,
    kNativeGripperStopPortUnavailable,
    kNativeIkAdapterFailure,
    kNativeIkNoSolution,
    kNativeIkRequestInvalid,
    kNativeIkResultInvalid,
    kNativeIkSeedBindingMismatch,
    kNativeJointGoalBindingMismatch,
    kNativeModelDynamicsLimitsUnavailable,
    kNativeMotionTypeUnsupported,
    kNativeMovingCartesianBlendProofUnavailable,
    kNativeMovingConnectorUnqualified,
    kNativeMovingIncomingLimitsViolated,
    kNativeMovingPositionBoundsUnqualified,
    kNativeMovingSourceInvalid,
    kNativeMovingSourceLimitsViolated,
    kNativeProjectionInitializationFailed,
    kNativeProjectionInitializationUncertain,
    kNativeProjectionMaintenanceConflict,
    kNativeProjectionMaintenanceStale,
    kNativeProjectionRebuildAborted,
    kNativeProjectionRequestFailed,
    kNativeProjectionResolutionFailed,
    kNativeProjectionRpcBoundExceeded,
    kNativeRrtFailed,
    kNativeStartFailed,
    kNativeStartStateCollision,
    kNativeTimeParameterizationFailed,
    kNativeTrajectorySampleInvalid,
    kNativeTrajectoryShapeInvalid,
    kNegativeRemainderOperand,
    kNestingTooDeep,
    kNewActiveContactAfterClearStart,
    kNoEffect,
    kNoFeasibleCandidate,
    kNoPartPickable,
    kNoRecoveryActive,
    kNodeAttemptInputsNotRecorded,
    kNodeEnvironmentProjectionInvalid,
    kNodeEnvironmentProjectionUnavailable,
    kNodeInputUnavailable,
    kNodeMotionPreviewUnsupported,
    kNodeRequestInterrupted,
    kNodeTimingUnsupported,
    kNonFiniteCommandCursor,
    kNonFiniteResult,
    kObjectAlreadyExists,
    kObjectNotFound,
    kObservationChannelMissing,
    kObservationExpiredBeforeDelivery,
    kObservationFailed,
    kObserveRenderUnavailable,
    kObservedMoveConfigurationChanged,
    kObservedMoveFrameMismatch,
    kObservedMoveNodeUnsupported,
    kObservedMoveRoleMissing,
    kObservedMoveTargetUnavailable,
    kObservedMoveTargetUnbound,
    kObservedMoveUnavailable,
    kObservedSceneObjectIneligible,
    kObservedSceneShapeUnsupported,
    kObservedSceneUnavailable,
    kObservedStateAuthorityNotMeasured,
    kObservedStateNotAtRest,
    kObservedStateUnavailable,
    kOccupancyMapPlannerBoundExceeded,
    kOccupancyMapPlannerEncodingFailed,
    kOccupancyMapPreviousStillRead,
    kOperationAdmissionOutcomeUnknown,
    kOperationCancelledPreDispatch,
    kOperationCapacityFull,
    kOperationControlAttributionInvalid,
    kOperationControlBusy,
    kOperationControlReasonInvalid,
    kOperationControlRequestContextInvalid,
    kOperationControlScopeInvalid,
    kOperationControlSuperseded,
    kOperationControlTargetInvalid,
    kOperationFailed,
    kOperationInterrupted,
    kOperationInterventionRequired,
    kOperationJournalBusy,
    kOperationJournalClockFailure,
    kOperationJournalClosed,
    kOperationJournalConfigurationInvalid,
    kOperationJournalCorrupt,
    kOperationJournalEventQueryInvalid,
    kOperationJournalException,
    kOperationJournalInternalFailure,
    kOperationJournalPathInvalid,
    kOperationJournalPayloadUnsupported,
    kOperationJournalRecordInvalid,
    kOperationJournalRecordTooLarge,
    kOperationJournalRecordsLost,
    kOperationJournalStartInvalid,
    kOperationJournalStorageFailure,
    kOperationJournalStorageForeign,
    kOperationJournalStorageUnsupported,
    kOperationNotResident,
    kOperationRecoveryInvalid,
    kOperationRecoveryOutcomeUnresolved,
    kOperationRecoveryStale,
    kOperationResetFailed,
    kOperationResourceGenerationExhausted,
    kOperationStopped,
    kOperatorAlarmAcknowledgeAllConfirmationRequired,
    kOperatorAlarmAcknowledgeAllDuplicateMember,
    kOperatorAlarmAcknowledgeAllMembersInvalid,
    kOperatorAlarmAcknowledgementConfirmationRequired,
    kOperatorAlarmAcknowledgementReasonRequired,
    kOperatorAlarmActivationStale,
    kOperatorAlarmAttentionCellMismatch,
    kOperatorAlarmAttentionConflict,
    kOperatorAlarmAttentionHostMismatch,
    kOperatorAlarmAttentionStale,
    kOperatorAlarmCatalogUnavailable,
    kOperatorAlarmClearQualityUnknown,
    kOperatorAlarmClockInvalid,
    kOperatorAlarmConditionCapacityExhausted,
    kOperatorAlarmConditionIdentityMismatch,
    kOperatorAlarmConditionUpdateInvalid,
    kOperatorAlarmConfigurationInvalid,
    kOperatorAlarmDefinitionMismatch,
    kOperatorAlarmDefinitionUnknown,
    kOperatorAlarmIdentityExhausted,
    kOperatorAlarmInterlockActive,
    kOperatorAlarmLimitInvalid,
    kOperatorAlarmMembershipMismatch,
    kOperatorAlarmMetricsInvalid,
    kOperatorAlarmNotFound,
    kOperatorAlarmOrderingInvalid,
    kOperatorAlarmOwnerGenerationStale,
    kOperatorAlarmRecordRevisionStale,
    kOperatorAlarmResourceRegistryUnavailable,
    kOperatorAlarmScopeInactive,
    kOperatorAlarmScopeInvalid,
    kOperatorAlarmSourceAdapterMismatch,
    kOperatorAlarmSourceAdapterUnknown,
    kOperatorAlarmSourceAuthorityConflict,
    kOperatorAlarmSourceEpochConflict,
    kOperatorAlarmSourceEpochStale,
    kOperatorAlarmSourceRefreshOverdue,
    kOperatorAlarmSourceRegistrationConflict,
    kOperatorAlarmSourceSequenceConflict,
    kOperatorAlarmSourceSequenceStale,
    kOperatorAlarmSourceUnregistered,
    kOperatorAlarmStateFilterInvalid,
    kOperatorAlarmStateUnavailable,
    kOperatorAlarmValueInvalid,
    kOperatorChoiceFailed,
    kOperatorConfigurationInvalid,
    kOperatorInterventionRequired,
    kOperatorStopRequiresOwnerRecovery,
    kOrderedContactRuleFinalizeException,
    kOrderedContactSummaryCoverageMismatch,
    kOrderedContactSummaryInvalid,
    kOrderedContactSummaryMissing,
    kOrderedContactSummaryStateMismatch,
    kOwnerCancellationFailed,
    kOwnerEstopActive,
    kOwnerNotPrepared,
    kOwnerNotReady,
    kOwnerOutputRejected,
    kOwnerProjectionInvalid,
    kOwnerRebindStageInvalid,
    kOwnerRequestFailed,
    kOwnerResponseRejected,
    kOwnerResultInvalid,
    kOwnerStopIdentityMissing,
    kOwnerUnavailable,
    kPackageAggregateMismatch,
    kPackageAggregateUnavailable,
    kParametricToolExportFormatUnsupported,
    kParametricToolInvalid,
    kParametricToolKindUnsupported,
    kParametricToolMeshUnavailable,
    kParametricToolSweptSpaceUnsupported,
    kPartNotListed,
    kPathEmpty,
    kPathIndexInvalid,
    kPathNameInvalid,
    kPathRateLimitExceeded,
    kPathSyntaxInvalid,
    kPathTooDeep,
    kPathTooLong,
    kPeerClosed,
    kPenetrationIncreased,
    kPerceptionCameraUnavailable,
    kPerceptionConfigurationInvalid,
    kPersistentKeyAccessConflict,
    kPersistentKeyActivationUnavailable,
    kPersistentKeyNotFound,
    kPersistentKeyProgramStale,
    kPersistentKeyProgramUnavailable,
    kPersistentKeyRegisterUnavailable,
    kPersistentKeyRegisterVersionUnsupported,
    kPersistentKeyRequestReplayed,
    kPersistentKeyRunConflict,
    kPersistentKeyScenarioConflict,
    kPersistentKeyStorageUnavailable,
    kPersistentKeyValueInvalid,
    kPersistentKeyValuesStale,
    kPhysicalControlPathMissing,
    kPhysicalParticipantsReadFailed,
    kPickPlacePlanningOwnerUnavailable,
    kPlanChanged,
    kPlanPreviewUnavailable,
    kPlanResultXorInvalid,
    kPlannedMaintenanceAdmissionNotClosed,
    kPlannedMaintenanceInProgress,
    kPlannedMaintenanceInitializationFailed,
    kPlannedMaintenanceIntentInvalid,
    kPlannedMaintenanceInterrupted,
    kPlannedMaintenancePlanUnavailable,
    kPlannedMaintenancePredecessorMismatch,
    kPlannedMaintenancePredecessorStale,
    kPlannedMaintenanceResultInvalid,
    kPlannerWorkerExited,
    kPlanningCancelledByInterrupt,
    kPlanningContractUnavailable,
    kPlanningFailed,
    kPlanningJobExists,
    kPlanningJobUnfinished,
    kPlanningJobUnknown,
    kPlanningSceneProjectionNotConverged,
    kPlanningSceneSynchronizationFailed,
    kPlanningSceneSynchronizerTargetMissing,
    kPlanningTimeout,
    kPneumaticIoPresetsCoincident,
    kPneumaticIoUnsupportedOnIsaac,
    kPneumaticRouteUnavailable,
    kPointcloudCellIdentityMismatch,
    kPointcloudMediaTypeInvalid,
    kPointcloudObservationInvalid,
    kPointcloudPacketOversized,
    kPointcloudSceneOwnerStale,
    kPointcloudSceneOwnerUnavailable,
    kPointcloudSequenceConflict,
    kPointcloudSequenceRegressed,
    kPointcloudSourceOwnerMismatch,
    kPointcloudStreamGenerationRegressed,
    kPortOccupied,
    kPoseFrameMismatch,
    kPoseIndexUnknown,
    kPoseMissing,
    kPoseObserverCellMismatch,
    kPoseSourceApplyFailed,
    kPoseSourceConfigInvalid,
    kPoseSourceExited,
    kPosesNotPlanned,
    kPredecessorHandoverFailed,
    kPrepareParticipantResultIdentityInvalid,
    kPrepareParticipantResultPresenceInvalid,
    kPrepareParticipantResultStateInvalid,
    kPreparedActivationMismatch,
    kPreparedActivationUnverified,
    kPreparedContractConflict,
    kPreparedDispatchMembershipInvalid,
    kPreparedExecutionHandleMembershipMismatch,
    kPreparedExecutionHandleObserverMissing,
    kPreparedExecutionHandleRequestIdentityInvalid,
    kPreparedExecutionStale,
    kPreparedMotionCancelledPreDispatch,
    kPreparedMotionEvidenceInvalid,
    kPreparedOperationParticipantInvalid,
    kPreparedParticipantBackendActivationSetIdMismatch,
    kPreparedParticipantBackendActiveConfigurationGenerationMismatch,
    kPreparedParticipantBackendActiveConfigurationIdMismatch,
    kPreparedParticipantBackendCapabilityIdMismatch,
    kPreparedParticipantBackendCapabilityProviderMismatch,
    kPreparedParticipantBackendCapabilityRevisionMismatch,
    kPreparedParticipantBackendCommandTargetIdMismatch,
    kPreparedParticipantBackendComponentIdMismatch,
    kPreparedParticipantBackendComponentTypeIdMismatch,
    kPreparedParticipantBackendComponentTypeRevisionMismatch,
    kPreparedParticipantBackendControlBindingIdMismatch,
    kPreparedParticipantBackendControlBindingRevisionMismatch,
    kPreparedParticipantBackendControlDomainIdMismatch,
    kPreparedParticipantBackendControlDomainRevisionMismatch,
    kPreparedParticipantBackendControlProviderMismatch,
    kPreparedParticipantBackendControlRouteIdMismatch,
    kPreparedParticipantBackendControllerTopologyIdMismatch,
    kPreparedParticipantBackendFrameBindingsMismatch,
    kPreparedParticipantBackendGraphRevisionMismatch,
    kPreparedParticipantBackendInterfaceContractIdMismatch,
    kPreparedParticipantBackendInterfaceRevisionMismatch,
    kPreparedParticipantBackendModelBindingsMismatch,
    kPreparedParticipantBackendProgramBindingIdMismatch,
    kPreparedParticipantBackendProgramRevisionMismatch,
    kPreparedParticipantBackendResourcesMismatch,
    kPreparedParticipantBackendRetainedBundleIdMismatch,
    kPreparedParticipantBackendRuntimeUnitEpochsMismatch,
    kPreparedParticipantBackendShapeInvalid,
    kPreparedParticipantBackendStopEvidencePolicyIdMismatch,
    kPreparedParticipantBackendStopEvidencePolicyRevisionMismatch,
    kPreparedParticipantBackendStopPlanMismatch,
    kPreparedParticipantBackendTopologyRevisionMismatch,
    kPreparedParticipantStopPlanInvalid,
    kPreparedPlanRequestEncodingInvalid,
    kPreparedPlanningEvidenceEncodingInvalid,
    kPreparedPlanningValueInvalid,
    kPreparedReplacementConflict,
    kPreparedReplacementStale,
    kPreparedStartStateEncodingInvalid,
    kPreparedTrajectoryEncodingInvalid,
    kPreparedValidationEvidenceEncodingInvalid,
    kPreviewFailed,
    kPrincipalIdMissing,
    kProcessIdentityUnavailable,
    kProcessIncarnationLimitExceeded,
    kProcessIncarnationReused,
    kProcessInventoryOwnerChanging,
    kProcessObservationSequenceConflict,
    kProcessObservationSequenceRegressed,
    kProcessObserverSessionLimitExceeded,
    kProcessObserverSessionNotActive,
    kProcessObserverSessionRetired,
    kProcessObserverSessionReused,
    kProcessPresenceRuntimeUnitUndeclared,
    kProcessPresenceStale,
    kProgramActivationInvalid,
    kProgramAppliedChanged,
    kProgramAppliedNonExecutable,
    kProgramAppliedSelectionInvalid,
    kProgramAppliedSelectionNotActive,
    kProgramAppliedSelectionNotFound,
    kProgramAppliedSelectionUnavailable,
    kProgramApplyConfirmationRequired,
    kProgramApplyNothingToApply,
    kProgramApplyResponseInvalid,
    kProgramApplyUnavailable,
    kProgramArtifactChanged,
    kProgramArtifactInvalid,
    kProgramArtifactNotFound,
    kProgramArtifactPathInvalid,
    kProgramArtifactPermissionDenied,
    kProgramArtifactReadFailed,
    kProgramArtifactRootsUnavailable,
    kProgramArtifactSuffixInvalid,
    kProgramArtifactValidationFailed,
    kProgramAssistantUnavailable,
    kProgramBbkeyPublicationFailed,
    kProgramCaptureResolutionFailed,
    kProgramControlSourceUnavailable,
    kProgramControlStateSynchronizing,
    kProgramCycleProjectionInvalid,
    kProgramCycleProjectionUnavailable,
    kProgramCycleReconciliationRequired,
    kProgramCycleResetFailed,
    kProgramCycleResetPersistentKeysFailed,
    kProgramCycleResetPositionUnavailable,
    kProgramCycleResetRequired,
    kProgramCycleResetScenePreparationFailed,
    kProgramCycleResetStale,
    kProgramCycleStateIdleAfterReset,
    kProgramCycleStateResetting,
    kProgramCycleStateRunning,
    kProgramCycleStateStarting,
    kProgramCycleStateTerminalAwaitingReset,
    kProgramEndEffectorTcpUnavailable,
    kProgramEngineInternalError,
    kProgramEngineRequestInvalid,
    kProgramEngineSilent,
    kProgramExecutionOwnerUnavailable,
    kProgramExecutionPolicyUnsupported,
    kProgramFormatUnsupported,
    kProgramHaltReleaseStale,
    kProgramMotionBindingStale,
    kProgramMotionLimitConflict,
    kProgramMotionResumeIncomplete,
    kProgramMotionRunning,
    kProgramNodeAvailabilityIncompatible,
    kProgramNodeAvailabilityStale,
    kProgramNodeFailed,
    kProgramNodeInterrupted,
    kProgramNodeInvalid,
    kProgramNodePreviewAttemptStale,
    kProgramNodePreviewBusy,
    kProgramNodePreviewIdentityStale,
    kProgramNodePreviewInputInvalid,
    kProgramNodeStopFenceActive,
    kProgramNotBuilt,
    kProgramNotExecutable,
    kProgramNotSelected,
    kProgramRecordsFrameInvalid,
    kProgramReferenceTypeInvalid,
    kProgramReferenceValidationFailed,
    kProgramResetPositionCancelled,
    kProgramResetPositionTimeout,
    kProgramResetPositionUnavailable,
    kProgramRevertNothingToRevert,
    kProgramRunAdmissionFailed,
    kProgramRunAppliedSelectionStale,
    kProgramRunDraftAppliedMismatch,
    kProgramRunEndRequestAttributionInvalid,
    kProgramRunEndRequestContextInvalid,
    kProgramRunEndRunInvalid,
    kProgramRunIndexRequestInvalid,
    kProgramRunNotFound,
    kProgramRunPathInvalid,
    kProgramRunRecoveryFenceUnavailable,
    kProgramRunRequestConflict,
    kProgramRunStartedThenFailed,
    kProgramRunStateFailed,
    kProgramRunStateHalted,
    kProgramRunStateHalting,
    kProgramRunStateInterventionRequired,
    kProgramRunStateRunning,
    kProgramRunStateStopped,
    kProgramRunStateStopping,
    kProgramRunStateSucceeded,
    kProgramRunStateUnavailable,
    kProgramRunStopFailed,
    kProgramRunStopFenceActive,
    kProgramRunnerConfigurationInvalid,
    kProgramRunnerContactLost,
    kProgramRunnerManagerLivenessUnavailable,
    kProgramRunnerRequestBodyOversized,
    kProgramRunnerResponseInvalid,
    kProgramRunnerResponseOversized,
    kProgramRunnerSocketUnavailable,
    kProgramRunnerUnavailable,
    kProgramRuntimeControlOutcomeUnknown,
    kProgramRuntimeControlStale,
    kProgramRuntimeOwnerUnavailable,
    kProgramRuntimeRetryForbiddenByPolicy,
    kProgramRuntimeRetryLimitReached,
    kProgramScenePreparationFailed,
    kProgramScenePreparationInvalid,
    kProgramSelectionInvalid,
    kProgramSelectionNotReleasable,
    kProgramSelectionRecoveryRequired,
    kProgramSelectionRevisionStale,
    kProgramSelectionUnknown,
    kProgramTicksLate,
    kProgramTreeFailed,
    kProgramValueCapacityExceeded,
    kProgramWorkspaceInvalid,
    kProgressCursorInvalid,
    kProgressGenerationMismatch,
    kProjectionBootstrapPrerequisiteMismatch,
    kProjectionStateUncertain,
    kQualifiedRuntimeProfiles,
    kRealDeviceAddressDuplicate,
    kRealGripperNotPneumatic,
    kRealPneumaticIoNotWired,
    kRecognizedStopBodyOversized,
    kRecognizedStopIngressAttributionInvalid,
    kRecognizedStopIngressLabelInvalid,
    kRecognizedStopIngressReasonInvalid,
    kRecognizedStopIngressRouteInvalid,
    kRecognizedStopPayloadInvalid,
    kRecontactAfterRelease,
    kRecontactPenetrationExceedsPolicy,
    kRecoveryActionRejected,
    kRecoveryLatchMissing,
    kRecoveryLatchNotRetryable,
    kRecoveryRejected,
    kRecoveryUnavailable,
    kReferenceAmbiguous,
    kReferenceRequired,
    kReferenceResolverTargetMissing,
    kRefusedByPriority,
    kRelativeMotionPreviewUnsupported,
    kRelativeStartStateUnavailable,
    kRemoteProtocolInvalid,
    kRequestIdConflict,
    kRequestKeyInvalid,
    kRequestKeyRequired,
    kRequestLedgerFull,
    kRequestResultExpired,
    kResetFailed,
    kResetPositionDiskCannotKeepRecords,
    kResolvedStopBasePlanIdMismatch,
    kResolvedStopBasePlanInvalid,
    kResolvedStopBasePlanNotCanonical,
    kResourceOwnerMismatch,
    kResourceScopeUnknown,
    kResourceStopFenceNotCanonical,
    kResourceStopFenceOperationRevisionInconsistent,
    kResourceStopFenceOwnerInvalid,
    kResourceStopFenceScopeOverlap,
    kResourceStopFenceShapeInvalid,
    kResourceStopFenceStateInvalid,
    kRetainedMeasuredRobotGeometryInvalid,
    kRetainedRuntimeCollisionBundleInvalid,
    kRetainedRuntimeCollisionInventoryInvalid,
    kRetainedStatePublicationCancelled,
    kRetainedStatePublicationDeadlineExpired,
    kRetainedStateReadCancelled,
    kRetainedStateReadDeadlineExpired,
    kRetainedToolContextInvalid,
    kRetiredCompositionNotReleased,
    kRobotControllerCallFailed,
    kRobotControllerUnresponsive,
    kRobotErrorNotCleared,
    kRobotEstopActive,
    kRobotFlangeTcpMissing,
    kRobotStateJointDuplicate,
    kRobotStateJointIndexInvalid,
    kRobotStateJointNameCountMismatch,
    kRobotStateJointNamesRequired,
    kRobotStateJointNotScalar,
    kRobotStateJointUnknown,
    kRobotStatePositionsEmpty,
    kRos2ControlGripperBridgeBusy,
    kRos2ControlGripperBridgeCancelFailed,
    kRos2ControlGripperBridgeDisableUnsettled,
    kRos2ControlGripperBridgeNotConfigured,
    kRos2ControlGripperBridgeNotReady,
    kRos2ControlGripperBridgeTransportUnsupported,
    kRos2ControlPartialActivation,
    kRosGraphListenerStarted,
    kRosGraphWatchFailed,
    kRosGripperCommandGoalRejected,
    kRosOutputAliasInvalid,
    kRosOutputConfigurationInvalid,
    kRosOutputGenerationMismatch,
    kRosOutputGpioChannelDuplicate,
    kRosOutputServiceRemapped,
    kRosTransportExecutorFailed,
    kRosTransportQuiesceTimeout,
    kRoutePredecessorGripperRebindFailed,
    kRuleHolds,
    kRuleUnknown,
    kRunAlreadyLinked,
    kRunEndNotRecorded,
    kRunInProgress,
    kRunReadinessRequestInvalid,
    kRuntimeCollisionChecksLate,
    kRuntimeCollisionLookahead,
    kRuntimeCollisionLookaheadResourceConflict,
    kRuntimeCollisionMonitor,
    kRuntimeCollisionMonitorPrepareFailed,
    kRuntimeCollisionProjectionUnavailable,
    kRuntimeCollisionQueryCapabilityUnsupported,
    kRuntimeCollisionQuerySessionUnavailable,
    kRuntimeCompatibilityManifestMissing,
    kRuntimeContainerUnready,
    kRuntimeContractIncompatible,
    kRuntimeContractManifestSetDigestMismatch,
    kRuntimeContractManifestSetInvalid,
    kRuntimeContractManifestSetNotCanonical,
    kRuntimeContractOfferDecodeFailed,
    kRuntimeContractOfferDigestMismatch,
    kRuntimeContractOfferInvalid,
    kRuntimeContractOfferNotCanonical,
    kRuntimeContractRequirementDecodeFailed,
    kRuntimeContractRequirementDigestMismatch,
    kRuntimeContractRequirementInvalid,
    kRuntimeContractRequirementNotCanonical,
    kRuntimeHostUnavailable,
    kRuntimeIdentityUnavailable,
    kRuntimeLookaheadProjectionRevisionUnavailable,
    kRuntimeLookaheadTrajectoryUnavailable,
    kRuntimeMeasuredSourceUnavailable,
    kRuntimeMonitorChecksStopped,
    kRuntimeMonitorObservationLost,
    kRuntimeProjectionInvalid,
    kRuntimeProjectionUnavailable,
    kRuntimeRouteConfigurationNotReady,
    kRuntimeScaleAcceptanceMismatch,
    kRuntimeScaleBoundsInvalid,
    kRuntimeScaleControlSuperseded,
    kRuntimeScaleEffectRejected,
    kRuntimeScaleReconcileUnavailable,
    kRuntimeScaleStatusGenerationMismatch,
    kRuntimeScaleStatusIdentityMismatch,
    kRuntimeScaleStatusInvalid,
    kRuntimeUnavailable,
    kRuntimeUnitLaunchInProgress,
    kSampleTimeOrValueInvalid,
    kSampleUnknown,
    kScenarioActivationClaimInvalid,
    kScenarioActivationIncomplete,
    kScenarioActivationPreviewChanged,
    kScenarioActivationUnavailable,
    kScenarioArtifactChanged,
    kScenarioArtifactInvalid,
    kScenarioArtifactOversized,
    kScenarioArtifactOverwriteConfirmationRequired,
    kScenarioArtifactPathInvalid,
    kScenarioArtifactRootsUnavailable,
    kScenarioArtifactTargetInvalid,
    kScenarioArtifactVersionUnsupported,
    kScenarioArtifactWriteFailed,
    kScenarioCompositionRefused,
    kScenarioDeploymentIntentInvalid,
    kScenarioDirectoryInvalid,
    kScenarioDirectoryNotFound,
    kScenarioDirectoryOutsideRoots,
    kScenarioDiscardConfirmationRequired,
    kScenarioDiscardNothingToDiscard,
    kScenarioDocumentDroppedFields,
    kScenarioExportAssetInvalid,
    kScenarioExportFailed,
    kScenarioExportPathInvalid,
    kScenarioExportSourceUnavailable,
    kScenarioExportValidationFailed,
    kScenarioLoadActivationNotConfirmed,
    kScenarioLoadCurrentConfigurationUnavailable,
    kScenarioModelSourceUnavailable,
    kScenarioNameInvalid,
    kScenarioNewRequired,
    kScenarioProgramDraftInvalid,
    kScenarioProgramProfileRenamed,
    kScenarioProjectIncomplete,
    kScenarioProjectNameInvalid,
    kScenarioProjectReadOnly,
    kScenarioProjectSaveInterrupted,
    kScenarioRevertRequiresDeployment,
    kScenarioSaveUnappliedEdits,
    kScenarioSavedBaselineNotAdopted,
    kScenarioSavedPathUnavailable,
    kScenarioSourceChanged,
    kScenarioSourceInvalid,
    kScenarioUpgradeConversionFailed,
    kScenarioWorkspaceStale,
    kSceneAdoptionEndFailed,
    kSceneAdoptionEndedWithoutPublication,
    kSceneCandidatePreviewOversized,
    kSceneChanged,
    kSceneChangedDuringValidation,
    kSceneClearFailed,
    kSceneClearUnknown,
    kSceneCommitFailed,
    kSceneIdentityExhausted,
    kSceneMeshAssetUnknown,
    kSceneMeshBoundsExceeded,
    kSceneMeshConversionFailed,
    kSceneMeshConversionTimeout,
    kSceneMeshDraftInvalid,
    kSceneMeshDraftRevisionChanged,
    kSceneMeshDraftUnavailable,
    kSceneMeshInputInvalid,
    kSceneMeshNotDraftAuthorized,
    kSceneMeshNotOwnerAuthorized,
    kSceneMeshOwnerProjectionInvalid,
    kSceneMeshOwnerProjectionStale,
    kSceneMeshOwnerUnavailable,
    kSceneMeshSourceChanged,
    kSceneMeshUnavailable,
    kSceneObjectNotMatched,
    kSceneObjectStateConflict,
    kSceneOutcomeUnknown,
    kSceneOwnerUnavailable,
    kScenePolicyProjectionAmbiguous,
    kScenePolicyProjectionInvalid,
    kScenePoseSourceRelativeReferenceGripperLinkInvalid,
    kScenePoseSourceRelativeReferencesConflict,
    kScenePoseUnavailable,
    kSceneProgramRequestFailed,
    kSceneProjectionCallFailed,
    kSceneProjectionChanged,
    kSceneProjectionCommitUncertain,
    kSceneProjectionContractViolation,
    kSceneProjectionTakeFailed,
    kSceneRequestAttributionInvalid,
    kSceneResourceMissing,
    kSceneRuntimeIdentityChanged,
    kSceneRuntimeObservationExpiryInvalid,
    kSceneRuntimeObservationNotDeclared,
    kSceneRuntimeObservationRequestConflict,
    kSceneRuntimeObserverEpochExhausted,
    kSceneRuntimeObserverRequestConflict,
    kSceneRuntimeObserverSessionStale,
    kSceneRuntimeOwnerUnavailable,
    kSceneRuntimePoseBundleUnavailable,
    kSceneRuntimePoseCommitFailed,
    kSceneRuntimePoseCommitInvalid,
    kSceneRuntimePoseEvidenceInvalid,
    kSceneRuntimePoseLatchResultInvalid,
    kSceneRuntimePoseObjectMissing,
    kSceneRuntimePoseObservationIneligible,
    kSceneRuntimePoseObservationMissing,
    kSceneRuntimePoseObservationStale,
    kSceneRuntimePoseObservationUnretained,
    kSceneRuntimePoseOwnerNotOpen,
    kSceneRuntimePosePayloadInvalid,
    kSceneRuntimePosePolicyUnsupported,
    kSceneRuntimePoseProjectionChanged,
    kSceneRuntimePoseProviderInvalid,
    kSceneRuntimePoseReferenceLinkUnknown,
    kSceneRuntimePoseReferenceMissing,
    kSceneRuntimePoseReferenceNotCoherent,
    kSceneRuntimePoseReferenceNotFixed,
    kSceneRuntimePoseReferenceUnavailable,
    kSceneRuntimePoseReferenceUnresolved,
    kSceneRuntimePoseSceneUnavailable,
    kSceneRuntimePoseSourceNotConfigured,
    kSceneRuntimePoseWriterConflict,
    kSceneTooLarge,
    kSceneTransactionDraftStale,
    kSealedTargetResolutionFailed,
    kSeamSampleMismatch,
    kSeedMissing,
    kSelectedMotionStopSettling,
    kSelectedObjectIdEmpty,
    kSelectedObjectNotInContext,
    kSelectedOwnerRecoveryUnavailable,
    kSelectedRuntimeCompositionRequestFailed,
    kSelectionAmbiguous,
    kSelectionCandidatesUnavailable,
    kSelectionContextOversized,
    kSelectionContextUnavailable,
    kSelectionImageSourceUnavailable,
    kSelectionInputInvalid,
    kSelectionNoMatch,
    kSelectionNotHeld,
    kSelectionObjectPoseUnavailable,
    kSelectionObjectSourceUnsupported,
    kSelectionReleaseUnavailable,
    kSelectionSceneProjectionInvalid,
    kSelectionSceneUnavailable,
    kSensorConfigurationInvalid,
    kSessionActive,
    kSessionSelectionUnavailable,
    kSessionUnknown,
    kShutdownByOperator,
    kSignalDirectionMismatch,
    kSignalTypeMismatch,
    kSimulatedPlcExited,
    kSimulatedPlcNotReady,
    kSimulationCellFrameAmbiguous,
    kSimulationCellFrameUnavailable,
    kSimulationControlException,
    kSimulationControlFailed,
    kSimulationEntityMismatch,
    kSimulationNoResponse,
    kSimulationNotPlaying,
    kSimulationPaused,
    kSimulationRequestCancelled,
    kSimulationRequestFailed,
    kSimulationStopped,
    kSimulatorUnreachable,
    kSiteDeviceAddressRefUnknown,
    kSiteSettingsRosDiscoveryInvalid,
    kSiteSettingsUnavailable,
    kSkillEnvironmentStale,
    kSkillEnvironmentUnavailable,
    kSkillExpansionInvalid,
    kSnapshotClientUnavailable,
    kSnapshotDeliveryRejected,
    kSnapshotImageOversized,
    kSnapshotObserverUnavailable,
    kSnapshotRequestUnknown,
    kSnapshotUnavailable,
    kSoftOnPathCannotStopOnPathWithinBudget,
    kSoftOnPathCoordinateKindUnsupported,
    kSoftOnPathDecelerationTimeInfeasible,
    kSoftOnPathDecelerationTimeRequired,
    kSoftOnPathInterpolationInvalid,
    kSoftOnPathJoinFailed,
    kSoftOnPathPathRampDispatchFailed,
    kSoftOnPathPathRampDispatchUncertain,
    kSoftOnPathRemainingTimeShort,
    kSoftOnPathRetimerNotDispatchable,
    kSoftOnPathStopDeltaBudgetExceeded,
    kSolveRunning,
    kSourceDirty,
    kSourceError,
    kSourceFrameMismatch,
    kSourceIdentityInvalid,
    kSourceIdentityMismatch,
    kSourceIdentityUnavailable,
    kSourceModelContextInvalid,
    kSourceModelProjectionInvalid,
    kSourceModelProjectionUnavailable,
    kSourceModelUnavailable,
    kSourceRecovered,
    kSourceReportRetiredIncarnation,
    kSourceReportRuntimeUnitUndeclared,
    kSourceReportSequenceConflict,
    kSourceReportSequenceRegressed,
    kSourceReportStale,
    kSourceReportWithoutMatchingProcessPresence,
    kSourceResultMissing,
    kSourceStale,
    kSourceUnavailable,
    kSpringBackCoordinateKindUnsupported,
    kSpringBackDecelerationTimeRequired,
    kSpringBackForwardInterpolationInvalid,
    kSpringBackForwardPhaseNotAtRest,
    kSpringBackForwardPlanEmpty,
    kSpringBackInvalidReturnDistance,
    kSpringBackJoinFailed,
    kSpringBackPathRampDispatchFailed,
    kSpringBackPathRampDispatchUncertain,
    kSpringBackPhaseTimeNotLargerThanHandoff,
    kSpringBackReturnAccelerationLimitExceeded,
    kSpringBackReturnCursorInvalid,
    kSpringBackReturnInterpolationInvalid,
    kSpringBackReturnJerkLimitExceeded,
    kSpringBackReturnRateCapInfeasible,
    kSpringBackStopDeadlineExceeded,
    kSpringBackStopDeltaBudgetExceeded,
    kSpringReturnCancelled,
    kSqrtOfNegative,
    kStaleApplicationStartId,
    kStaleControllerState,
    kStaleGeneration,
    kStaleGripperState,
    kStaleLaunchRecord,
    kStaleObservedRobotState,
    kStaleRevision,
    kStartIdentityRequired,
    kStartStateMismatch,
    kStarterActionNotOffered,
    kStarterActionUnknown,
    kStarterCameraAmbiguous,
    kStarterCameraNotFound,
    kStarterCapacityExceeded,
    kStarterComponentIdInvalid,
    kStarterConnectionLost,
    kStarterContainerInvalid,
    kStarterContainerNameInUse,
    kStarterContainerRemoveFailed,
    kStarterDockerFailed,
    kStarterEnginesAbsent,
    kStarterImageAbsent,
    kStarterImageNotAllowed,
    kStarterImageReferenceInvalid,
    kStarterRequestInvalid,
    kStarterRosEnvironmentUnavailable,
    kStarterTemplateUnknown,
    kStarterUnreachable,
    kStarterValueInvalid,
    kStarterValueMissing,
    kStarterValueUnexpected,
    kStartupScenarioLoadFailed,
    kStatusRecordInvalid,
    kStopAcceptedCoveredInvalid,
    kStopAcceptedIdentityInvalid,
    kStopAcceptedRevisionOrTimeInvalid,
    kStopAcceptedRunInvalid,
    kStopAcceptedStaleDiagnosticsInvalid,
    kStopAcceptedWideningInvalid,
    kStopCertified,
    kStopComponentTargetInvalid,
    kStopComponentTargetsNotCanonical,
    kStopFailed,
    kStopFenceDegraded,
    kStopLaneIndexExhausted,
    kStopMetadataUnavailable,
    kStopModeNotSoftOnPath,
    kStopModeNotSpringBackHold,
    kStopNotCertified,
    kStopNotContained,
    kStopOperationTargetInvalid,
    kStopOperationTargetsNotCanonical,
    kStopProgressException,
    kStopReasonInvalid,
    kStopRequestAttributionInvalid,
    kStopRequestContextInvalid,
    kStopResourceTargetInvalid,
    kStopResourceTargetsNotCanonical,
    kStopStageCompletionException,
    kStopStageSupersededBeforeDispatch,
    kStopStageWatchdogExpired,
    kStopStateUnavailable,
    kStopUnconfirmed,
    kStoppedByEarlierFailure,
    kStoppedByEstop,
    kStrongerAuthorityActive,
    kSyntaxTreeTooLarge,
    kTcpDefinitionInvalid,
    kTcpNameDuplicate,
    kTcpOffsetNotApplied,
    kTcpParentUnknown,
    kTerminalCleanupPending,
    kTerminalPublicationInProgress,
    kTerminalStateNotZero,
    kTextTooLong,
    kTfLookupFailed,
    kTooFewCalibrationSamples,
    kTooFewValidationSamples,
    kTooManyTokens,
    kToolContextNotApplied,
    kToolLaneRequired,
    kToolMeshNotDraftAuthorized,
    kToolPneumaticIoRequired,
    kTrackingErrorExceeded,
    kTrackingSampleInvalid,
    kTrajectorySpliceArithmeticUnrepresentable,
    kTrajectorySpliceMilestonesInvalid,
    kTrajectoryTooShort,
    kTrustedAuthenticationAdapterInvalid,
    kUnexpectedEnd,
    kUnexpectedToken,
    kUnknownFault,
    kUnknownFunction,
    kUnknownJointName,
    kUnknownNonStdException,
    kUnresolvedNamedTarget,
    kUnsupportedCapability,
    kUnsupportedJointDynamicsLimit,
    kUnterminatedString,
    kUpstreamHttpError,
    kUpstreamResponseInvalid,
    kUpstreamResponseOversized,
    kUpstreamTimeout,
    kUpstreamUnavailable,
    kUrgentLinkCapacityExceeded,
    kUrgentLinkLost,
    kValidatingTransitionRejected,
    kValidationCollision,
    kValidationDeferred,
    kValidationDeferredRuntimeMonitorActive,
    kValidationFailed,
    kValidationLimitsViolation,
    kValueInvalid,
    kViewerModelAssetInvalid,
    kViewerModelAssetUnavailable,
    kViewerModelResourceNotFound,
    kViewerModelSelectionStale,
    kVolatileMotionTraceUnavailable,
    kWatchValueConditionUnsupported,
    kWrongArgumentCount,
    kWrongIoSeqNumber,
    kXarmArming,
    kXarmJointAnglesUnavailable,
    kXarmMeasuredJointsDisagree,
    kXarmNotReady,
    kXarmStatusUnavailable,
    kZeroSpeedHoldTimeout,
};

/// 1 + the position of `code` in `kSortedCodes`; 0 when the
/// code is not catalogued. Binary search; no allocation.
[[nodiscard]] constexpr std::uint16_t error_catalog_code_index(std::string_view code) noexcept {
  const auto found = std::lower_bound(kSortedCodes.begin(),
                                      kSortedCodes.end(), code);
  if (found == kSortedCodes.end() || *found != code) return 0U;
  return static_cast<std::uint16_t>(1 + (found - kSortedCodes.begin()));
}

}  // namespace manyforge::core::error_codes

namespace manyforge::core::event_codes {

/// An event token is its own type: it has no conversion to the error code
/// and reason parameters, so an event constant at an error site does not compile.
struct EventCode final {
  std::string_view token;
};

inline constexpr EventCode kApplicationProcessKilled{"application_process_killed"};
inline constexpr EventCode kApplicationStopForced{"application_stop_forced"};
inline constexpr EventCode kAuthoritativeValidationReplan{"authoritative_validation_replan"};
inline constexpr EventCode kDiskPruningWarning{"disk_pruning_warning"};
inline constexpr EventCode kElementCommandedByTwoBranches{"element_commanded_by_two_branches"};
inline constexpr EventCode kExecutionHostLateReply{"execution_host_late_reply"};
inline constexpr EventCode kExecutionHostLateReplySettled{"execution_host_late_reply_settled"};
inline constexpr EventCode kHistoryClockAnchor{"history_clock_anchor"};
inline constexpr EventCode kHistoryExportStoppedAtMaxRows{"history_export_stopped_at_max_rows"};
inline constexpr EventCode kHistoryExportWritten{"history_export_written"};
inline constexpr EventCode kHistoryRecordsLost{"history_records_lost"};
inline constexpr EventCode kLaneNotReady{"lane_not_ready"};
inline constexpr EventCode kLoopWithoutWait{"loop_without_wait"};
inline constexpr EventCode kPreviousRunRemoved{"previous_run_removed"};
inline constexpr EventCode kPreviousSessionReport{"previous_session_report"};
inline constexpr EventCode kProgramNodeAttempt{"program_node_attempt"};
inline constexpr EventCode kProgramReset{"program_reset"};
inline constexpr EventCode kProgramRunEvent{"program_run_event"};
inline constexpr EventCode kProgramRunFlightRecorderSaved{"program_run_flight_recorder_saved"};
inline constexpr EventCode kProgramRunNodeCounts{"program_run_node_counts"};
inline constexpr EventCode kProgramRunTextSizes{"program_run_text_sizes"};
inline constexpr EventCode kRecordsLost{"records_lost"};
inline constexpr EventCode kRecoveryActionAccepted{"recovery_action_accepted"};
inline constexpr EventCode kRuntimeCollisionStopCoverageSummary{"runtime_collision_stop_coverage_summary"};
inline constexpr EventCode kStopRequested{"stop_requested"};

}  // namespace manyforge::core::event_codes
