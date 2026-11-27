// Generated from manyforge_core/resources/error_catalog.tsv by manyforge_core/tools/generate_error_catalog.py; do not edit.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace manyforge::core::error_codes {

inline constexpr std::string_view kAbsoluteMotionHasReference{"absolute_motion_has_reference"};
inline constexpr std::string_view kAbsoluteTargetHasReference{"absolute_target_has_reference"};
inline constexpr std::string_view kAcceptanceException{"acceptance_exception"};
inline constexpr std::string_view kAcceptanceNotInvoked{"acceptance_not_invoked"};
inline constexpr std::string_view kAcceptanceTimeInvalid{"acceptance_time_invalid"};
inline constexpr std::string_view kAcceptedCandidateMismatch{"accepted_candidate_mismatch"};
inline constexpr std::string_view kAcceptedCollisionDecisionRequired{"accepted_collision_decision_required"};
inline constexpr std::string_view kAcceptedNoncollisionResultRequired{"accepted_noncollision_result_required"};
inline constexpr std::string_view kAcceptedPlanningResultRequired{"accepted_planning_result_required"};
inline constexpr std::string_view kAcceptedValidationEvidenceRequired{"accepted_validation_evidence_required"};
inline constexpr std::string_view kActionNotAllowed{"action_not_allowed"};
inline constexpr std::string_view kActionServerUnavailable{"action_server_unavailable"};
inline constexpr std::string_view kActionSourceInvalid{"action_source_invalid"};
inline constexpr std::string_view kActionSpanAuthoringUnavailable{"action_span_authoring_unavailable"};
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
inline constexpr std::string_view kActiveBundlePublicationReadInvalid{"active_bundle_publication_read_invalid"};
inline constexpr std::string_view kActiveBundlePublicationReadUncertain{"active_bundle_publication_read_uncertain"};
inline constexpr std::string_view kActiveBundlePublicationReceiptMismatch{"active_bundle_publication_receipt_mismatch"};
inline constexpr std::string_view kActiveConfigurationExpectationInvalid{"active_configuration_expectation_invalid"};
inline constexpr std::string_view kActiveControlConfigurationGenerationInvalid{"active_control_configuration_generation_invalid"};
inline constexpr std::string_view kActiveGroupContainsMimicOrFixedEntries{"active_group_contains_mimic_or_fixed_entries"};
inline constexpr std::string_view kActiveGroupQIndexOutOfRange{"active_group_q_index_out_of_range"};
inline constexpr std::string_view kActiveGroupUnavailable{"active_group_unavailable"};
inline constexpr std::string_view kActiveNativeProjectionInitializationPending{"active_native_projection_initialization_pending"};
inline constexpr std::string_view kActiveNativeProjectionUnavailable{"active_native_projection_unavailable"};
inline constexpr std::string_view kActiveOperationLost{"active_operation_lost"};
inline constexpr std::string_view kActiveTcpContactBodiesUnavailable{"active_tcp_contact_bodies_unavailable"};
inline constexpr std::string_view kActiveTcpResetFailed{"active_tcp_reset_failed"};
inline constexpr std::string_view kActiveTcpUnavailable{"active_tcp_unavailable"};
inline constexpr std::string_view kActiveTcpUnknown{"active_tcp_unknown"};
inline constexpr std::string_view kActivityNotReported{"activity_not_reported"};
inline constexpr std::string_view kActivityRecordInvalid{"activity_record_invalid"};
inline constexpr std::string_view kActualInstalledStateUnknown{"actual_installed_state_unknown"};
inline constexpr std::string_view kActualOccurrenceFloorMismatch{"actual_occurrence_floor_mismatch"};
inline constexpr std::string_view kActualPredecessorOccurrenceMembershipMismatch{"actual_predecessor_occurrence_membership_mismatch"};
inline constexpr std::string_view kActualPredecessorSnapshotMismatch{"actual_predecessor_snapshot_mismatch"};
inline constexpr std::string_view kActualRecoveryPredecessorMismatch{"actual_recovery_predecessor_mismatch"};
inline constexpr std::string_view kAdapterConfigurationInvalid{"adapter_configuration_invalid"};
inline constexpr std::string_view kAddressedIdentityMissing{"addressed_identity_missing"};
inline constexpr std::string_view kAddressedMotionStopExecutionMismatch{"addressed_motion_stop_execution_mismatch"};
inline constexpr std::string_view kAddressedMotionStopIdentityConflict{"addressed_motion_stop_identity_conflict"};
inline constexpr std::string_view kAddressedMotionStopRecoverySettlementInvalid{"addressed_motion_stop_recovery_settlement_invalid"};
inline constexpr std::string_view kAddressedMotionStopSessionMissing{"addressed_motion_stop_session_missing"};
inline constexpr std::string_view kAddressedMotionStopStateInvalid{"addressed_motion_stop_state_invalid"};
inline constexpr std::string_view kAddressedObservedStateIdentityMismatch{"addressed_observed_state_identity_mismatch"};
inline constexpr std::string_view kAddressedObservedStateProjectionMismatch{"addressed_observed_state_projection_mismatch"};
inline constexpr std::string_view kAddressedObservedStateUnavailable{"addressed_observed_state_unavailable"};
inline constexpr std::string_view kAddressedParticipantStopCommandSessionMissing{"addressed_participant_stop_command_session_missing"};
inline constexpr std::string_view kAddressedParticipantStopExecutionMismatch{"addressed_participant_stop_execution_mismatch"};
inline constexpr std::string_view kAddressedParticipantStopIdentityConflict{"addressed_participant_stop_identity_conflict"};
inline constexpr std::string_view kAddressedParticipantStopSettlementHandoffInvalid{"addressed_participant_stop_settlement_handoff_invalid"};
inline constexpr std::string_view kAddressedParticipantStopSettlementNotReady{"addressed_participant_stop_settlement_not_ready"};
inline constexpr std::string_view kAddressedParticipantStopSettlementUnavailable{"addressed_participant_stop_settlement_unavailable"};
inline constexpr std::string_view kAdmissionClosed{"admission_closed"};
inline constexpr std::string_view kAdmissionGenerationExhausted{"admission_generation_exhausted"};
inline constexpr std::string_view kAdmissionUnavailable{"admission_unavailable"};
inline constexpr std::string_view kAiModelApiKeyEnvInvalid{"ai_model_api_key_env_invalid"};
inline constexpr std::string_view kAiModelConfigInvalid{"ai_model_config_invalid"};
inline constexpr std::string_view kAiModelConfigurationInvalid{"ai_model_configuration_invalid"};
inline constexpr std::string_view kAiModelExited{"ai_model_exited"};
inline constexpr std::string_view kAiModelOwnerMismatch{"ai_model_owner_mismatch"};
inline constexpr std::string_view kAiModelTokenUnavailable{"ai_model_token_unavailable"};
inline constexpr std::string_view kAlarmOwnerUnavailable{"alarm_owner_unavailable"};
inline constexpr std::string_view kAlarmsProjectionInvalid{"alarms_projection_invalid"};
inline constexpr std::string_view kAlarmsProjectionUnavailable{"alarms_projection_unavailable"};
inline constexpr std::string_view kAliNoCandidate{"ali_no_candidate"};
inline constexpr std::string_view kAliNonzeroStartAccelUnsupported{"ali_nonzero_start_accel_unsupported"};
inline constexpr std::string_view kAmbiguousReference{"ambiguous_reference"};
inline constexpr std::string_view kAngularProjectionRequiresAllAngularResources{"angular_projection_requires_all_angular_resources"};
inline constexpr std::string_view kApiContractLimitExceeded{"api_contract_limit_exceeded"};
inline constexpr std::string_view kApiVersionMismatch{"api_version_mismatch"};
inline constexpr std::string_view kApplicationExited{"application_exited"};
inline constexpr std::string_view kApplicationStopIncomplete{"application_stop_incomplete"};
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
inline constexpr std::string_view kApplyFenceReleaseFailed{"apply_fence_release_failed"};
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
inline constexpr std::string_view kArmBindingEpochExhausted{"arm_binding_epoch_exhausted"};
inline constexpr std::string_view kArrayRequired{"array_required"};
inline constexpr std::string_view kAssessmentStale{"assessment_stale"};
inline constexpr std::string_view kAssistantAiModelAbsent{"assistant_ai_model_absent"};
inline constexpr std::string_view kAssistantAiModelNotEnabled{"assistant_ai_model_not_enabled"};
inline constexpr std::string_view kAssistantAuditInvalid{"assistant_audit_invalid"};
inline constexpr std::string_view kAssistantCallbackArgumentsInvalid{"assistant_callback_arguments_invalid"};
inline constexpr std::string_view kAssistantCallbackContextInvalid{"assistant_callback_context_invalid"};
inline constexpr std::string_view kAssistantCallbackContextStale{"assistant_callback_context_stale"};
inline constexpr std::string_view kAssistantCallbackEffectRejected{"assistant_callback_effect_rejected"};
inline constexpr std::string_view kAssistantCallbackInvalid{"assistant_callback_invalid"};
inline constexpr std::string_view kAssistantCallbackModeRejected{"assistant_callback_mode_rejected"};
inline constexpr std::string_view kAssistantCallbackOversized{"assistant_callback_oversized"};
inline constexpr std::string_view kAssistantCallbackProgramIncompatible{"assistant_callback_program_incompatible"};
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
inline constexpr std::string_view kAssistantTaskCancelled{"assistant_task_cancelled"};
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
inline constexpr std::string_view kAuthoringAdmissionUnavailable{"authoring_admission_unavailable"};
inline constexpr std::string_view kAuthoringClaimInvalid{"authoring_claim_invalid"};
inline constexpr std::string_view kAuthoringForestRootCount{"authoring_forest_root_count"};
inline constexpr std::string_view kAuthoringNodeChildrenIncomplete{"authoring_node_children_incomplete"};
inline constexpr std::string_view kAuthoringNotReady{"authoring_not_ready"};
inline constexpr std::string_view kAuthoringOwnerUnavailable{"authoring_owner_unavailable"};
inline constexpr std::string_view kAuthoringParameterRequired{"authoring_parameter_required"};
inline constexpr std::string_view kAuthoringProgramInvalid{"authoring_program_invalid"};
inline constexpr std::string_view kAuthoritativeReplanValidatingFailed{"authoritative_replan_validating_failed"};
inline constexpr std::string_view kAuthoritativeValidationReplan{"authoritative_validation_replan"};
inline constexpr std::string_view kAuthoritativeValidationReplanFailed{"authoritative_validation_replan_failed"};
inline constexpr std::string_view kBackendDispatchRejected{"backend_dispatch_rejected"};
inline constexpr std::string_view kBackendDispatchRejectedWithoutError{"backend_dispatch_rejected_without_error"};
inline constexpr std::string_view kBackendPrepareException{"backend_prepare_exception"};
inline constexpr std::string_view kBackendPrepareRejected{"backend_prepare_rejected"};
inline constexpr std::string_view kBackendPrepareResultInvalid{"backend_prepare_result_invalid"};
inline constexpr std::string_view kBackendStopNotConfirmed{"backend_stop_not_confirmed"};
inline constexpr std::string_view kBackendStoppedWithoutAddressedStop{"backend_stopped_without_addressed_stop"};
inline constexpr std::string_view kBbSourceNotReady{"bb_source_not_ready"};
inline constexpr std::string_view kBeforePlanningSceneLatchFailed{"before_planning_scene_latch_failed"};
inline constexpr std::string_view kBlackboardOutputBindingUnavailable{"blackboard_output_binding_unavailable"};
inline constexpr std::string_view kBlackboardReadFailed{"blackboard_read_failed"};
inline constexpr std::string_view kBlackboardWriteFailed{"blackboard_write_failed"};
inline constexpr std::string_view kBooleanRequired{"boolean_required"};
inline constexpr std::string_view kBootstrapRebuild{"bootstrap_rebuild"};
inline constexpr std::string_view kBootstrapStatus{"bootstrap_status"};
inline constexpr std::string_view kBudgetExhausted{"budget_exhausted"};
inline constexpr std::string_view kCachedPlanRequestFailed{"cached_plan_request_failed"};
inline constexpr std::string_view kCandidateBindingRevisionConflict{"candidate_binding_revision_conflict"};
inline constexpr std::string_view kCandidateComponentProductOrControlPathMismatch{"candidate_component_product_or_control_path_mismatch"};
inline constexpr std::string_view kCandidateDomainRevisionConflict{"candidate_domain_revision_conflict"};
inline constexpr std::string_view kCandidateNativeHostAmbiguous{"candidate_native_host_ambiguous"};
inline constexpr std::string_view kCandidateNativeHostMissing{"candidate_native_host_missing"};
inline constexpr std::string_view kCandidateOutputProviderDomainMismatch{"candidate_output_provider_domain_mismatch"};
inline constexpr std::string_view kCandidateParticipantClosureEmptyOrOversized{"candidate_participant_closure_empty_or_oversized"};
inline constexpr std::string_view kCandidateProviderDomainClosureInvalid{"candidate_provider_domain_closure_invalid"};
inline constexpr std::string_view kCandidateSceneFrameQueryMismatch{"candidate_scene_frame_query_mismatch"};
inline constexpr std::string_view kCandidateSceneFrameResolverNotInstalled{"candidate_scene_frame_resolver_not_installed"};
inline constexpr std::string_view kCandidateStateBindingMismatch{"candidate_state_binding_mismatch"};
inline constexpr std::string_view kCandidateStateBindingUnavailable{"candidate_state_binding_unavailable"};
inline constexpr std::string_view kCandidateStateCoordinateMismatch{"candidate_state_coordinate_mismatch"};
inline constexpr std::string_view kCandidateStatePathDisjoint{"candidate_state_path_disjoint"};
inline constexpr std::string_view kCandidateStatePathMismatch{"candidate_state_path_mismatch"};
inline constexpr std::string_view kCandidateStateProjectionNonfinite{"candidate_state_projection_nonfinite"};
inline constexpr std::string_view kCanonicalByteBoundExceeded{"canonical_byte_bound_exceeded"};
inline constexpr std::string_view kCanonicalDecodingFailed{"canonical_decoding_failed"};
inline constexpr std::string_view kCanonicalEncodingFailed{"canonical_encoding_failed"};
inline constexpr std::string_view kCanonicalRoundTripMismatch{"canonical_round_trip_mismatch"};
inline constexpr std::string_view kCanonicalizationFailed{"canonicalization_failed"};
inline constexpr std::string_view kCapabilityCommandBindingInvalid{"capability_command_binding_invalid"};
inline constexpr std::string_view kCapabilityCommandContractInvalid{"capability_command_contract_invalid"};
inline constexpr std::string_view kCapabilityCommandCoordinateKindInvalid{"capability_command_coordinate_kind_invalid"};
inline constexpr std::string_view kCapabilityCommandEffortInvalid{"capability_command_effort_invalid"};
inline constexpr std::string_view kCapabilityCommandInvalid{"capability_command_invalid"};
inline constexpr std::string_view kCapabilityCommandOptionInvalid{"capability_command_option_invalid"};
inline constexpr std::string_view kCapabilityCommandOptionsInvalid{"capability_command_options_invalid"};
inline constexpr std::string_view kCapabilityCommandPositionInvalid{"capability_command_position_invalid"};
inline constexpr std::string_view kCapabilityCommandPreviewOperationBusy{"capability_command_preview_operation_busy"};
inline constexpr std::string_view kCapabilityCommandSchemaInvalid{"capability_command_schema_invalid"};
inline constexpr std::string_view kCapabilityCommandSchemaProjectionInvalid{"capability_command_schema_projection_invalid"};
inline constexpr std::string_view kCapabilityMissing{"capability_missing"};
inline constexpr std::string_view kCapabilityNotOffered{"capability_not_offered"};
inline constexpr std::string_view kCapabilityProviderBindings{"capability_provider_bindings"};
inline constexpr std::string_view kCapabilityReferenceLimitExceeded{"capability_reference_limit_exceeded"};
inline constexpr std::string_view kCapturedNodeInterruptBindingMismatch{"captured_node_interrupt_binding_mismatch"};
inline constexpr std::string_view kCapturedNodeInterruptRuleUnqualified{"captured_node_interrupt_rule_unqualified"};
inline constexpr std::string_view kCapturedNodeInterruptScopeConflict{"captured_node_interrupt_scope_conflict"};
inline constexpr std::string_view kCapturedNodeInterruptScopeInvalid{"captured_node_interrupt_scope_invalid"};
inline constexpr std::string_view kCapturedNodeInterruptStopProfileUnqualified{"captured_node_interrupt_stop_profile_unqualified"};
inline constexpr std::string_view kCapturedNodeInterruptTargetMismatch{"captured_node_interrupt_target_mismatch"};
inline constexpr std::string_view kCarriedAttachmentAlreadyExists{"carried_attachment_already_exists"};
inline constexpr std::string_view kCarriedObjectLost{"carried_object_lost"};
inline constexpr std::string_view kCarriedObjectLostSignalUnavailable{"carried_object_lost_signal_unavailable"};
inline constexpr std::string_view kCarriedSceneResourceResolutionMissingOrForeign{"carried_scene_resource_resolution_missing_or_foreign"};
inline constexpr std::string_view kCarrierFrameResolutionForeign{"carrier_frame_resolution_foreign"};
inline constexpr std::string_view kCarrierFrameResolutionMissing{"carrier_frame_resolution_missing"};
inline constexpr std::string_view kCarrierStopUnavailable{"carrier_stop_unavailable"};
inline constexpr std::string_view kCartesianFallbackInvalid{"cartesian_fallback_invalid"};
inline constexpr std::string_view kCartesianFidelityEvidenceInvalid{"cartesian_fidelity_evidence_invalid"};
inline constexpr std::string_view kCartesianFidelityMetricsInvalid{"cartesian_fidelity_metrics_invalid"};
inline constexpr std::string_view kCartesianFrameUnknown{"cartesian_frame_unknown"};
inline constexpr std::string_view kCartesianIkFailure{"cartesian_ik_failure"};
inline constexpr std::string_view kCartesianIncomplete{"cartesian_incomplete"};
inline constexpr std::string_view kCartesianJointLimitViolation{"cartesian_joint_limit_violation"};
inline constexpr std::string_view kCartesianModelDynamicsLimitsUnavailable{"cartesian_model_dynamics_limits_unavailable"};
inline constexpr std::string_view kCartesianNumericOptionInvalid{"cartesian_numeric_option_invalid"};
inline constexpr std::string_view kCartesianPathIncomplete{"cartesian_path_incomplete"};
inline constexpr std::string_view kCartesianPathMovingTakeoverRefused{"cartesian_path_moving_takeover_refused"};
inline constexpr std::string_view kCartesianPathParameterInvalid{"cartesian_path_parameter_invalid"};
inline constexpr std::string_view kCartesianPathToleranceExceeded{"cartesian_path_tolerance_exceeded"};
inline constexpr std::string_view kCartesianPathTooDense{"cartesian_path_too_dense"};
inline constexpr std::string_view kCartesianRequestInvalid{"cartesian_request_invalid"};
inline constexpr std::string_view kCartesianResourceBudgetExceeded{"cartesian_resource_budget_exceeded"};
inline constexpr std::string_view kCartesianResumeProgressUnavailable{"cartesian_resume_progress_unavailable"};
inline constexpr std::string_view kCartesianSpeedModeInvalid{"cartesian_speed_mode_invalid"};
inline constexpr std::string_view kCartesianStartWaypointMismatch{"cartesian_start_waypoint_mismatch"};
inline constexpr std::string_view kCartesianTcpLinearSpeedMissing{"cartesian_tcp_linear_speed_missing"};
inline constexpr std::string_view kCartesianTimeParameterizationFailed{"cartesian_time_parameterization_failed"};
inline constexpr std::string_view kCartesianTrackingStalled{"cartesian_tracking_stalled"};
inline constexpr std::string_view kCartesianTrajectoryInterpolantInvalid{"cartesian_trajectory_interpolant_invalid"};
inline constexpr std::string_view kCartesianTrajectoryInterpolantJointMappingInvalid{"cartesian_trajectory_interpolant_joint_mapping_invalid"};
inline constexpr std::string_view kCartesianTrajectoryJointOrderInvalid{"cartesian_trajectory_joint_order_invalid"};
inline constexpr std::string_view kCartesianTrajectorySampleInvalid{"cartesian_trajectory_sample_invalid"};
inline constexpr std::string_view kCartesianTrajectoryShapeInvalid{"cartesian_trajectory_shape_invalid"};
inline constexpr std::string_view kCartesianWaypointCorrespondenceInvalid{"cartesian_waypoint_correspondence_invalid"};
inline constexpr std::string_view kCartesianWaypointNotFinite{"cartesian_waypoint_not_finite"};
inline constexpr std::string_view kCatalogSchemaInvalidValue{"catalog_schema_invalid_value"};
inline constexpr std::string_view kCellAdmissionLivenessPublicationUnsupported{"cell_admission_liveness_publication_unsupported"};
inline constexpr std::string_view kCellAdmissionOperatorAlarmAttentionUnsupported{"cell_admission_operator_alarm_attention_unsupported"};
inline constexpr std::string_view kCellAdmissionRequestFailed{"cell_admission_request_failed"};
inline constexpr std::string_view kCellAdmissionResponseOversized{"cell_admission_response_oversized"};
inline constexpr std::string_view kCellCapabilityMissing{"cell_capability_missing"};
inline constexpr std::string_view kCellId{"cell_id"};
inline constexpr std::string_view kCellIdChanged{"cell_id_changed"};
inline constexpr std::string_view kCellLatched{"cell_latched"};
inline constexpr std::string_view kCellLayoutInvalid{"cell_layout_invalid"};
inline constexpr std::string_view kCellLayoutUnavailable{"cell_layout_unavailable"};
inline constexpr std::string_view kCellMismatch{"cell_mismatch"};
inline constexpr std::string_view kCertifiedContainmentExecutionMismatch{"certified_containment_execution_mismatch"};
inline constexpr std::string_view kClaimCapacityExhausted{"claim_capacity_exhausted"};
inline constexpr std::string_view kClaimIdentityInvalid{"claim_identity_invalid"};
inline constexpr std::string_view kClaimReleaseNotExact{"claim_release_not_exact"};
inline constexpr std::string_view kClampBoundsInverted{"clamp_bounds_inverted"};
inline constexpr std::string_view kCleanupDeadlineExceeded{"cleanup_deadline_exceeded"};
inline constexpr std::string_view kClientIncidentInvalid{"client_incident_invalid"};
inline constexpr std::string_view kCoherentStateCaptureReadUnsupported{"coherent_state_capture_read_unsupported"};
inline constexpr std::string_view kCoherentStateCaptureTimeMismatch{"coherent_state_capture_time_mismatch"};
inline constexpr std::string_view kCollisionBodyMissing{"collision_body_missing"};
inline constexpr std::string_view kCollisionBodyNotMounted{"collision_body_not_mounted"};
inline constexpr std::string_view kCollisionGeometryMissingOrStale{"collision_geometry_missing_or_stale"};
inline constexpr std::string_view kCollisionGeometryUnresolved{"collision_geometry_unresolved"};
inline constexpr std::string_view kCollisionPolicyContentHashInvalid{"collision_policy_content_hash_invalid"};
inline constexpr std::string_view kCollisionPolicyResolverNotInstalled{"collision_policy_resolver_not_installed"};
inline constexpr std::string_view kCollisionPolicyRevisionIdInvalid{"collision_policy_revision_id_invalid"};
inline constexpr std::string_view kCollisionProjectionException{"collision_projection_exception"};
inline constexpr std::string_view kCollisionProjectionObservedStateInvalid{"collision_projection_observed_state_invalid"};
inline constexpr std::string_view kCollisionQueryBusy{"collision_query_busy"};
inline constexpr std::string_view kCollisionQueryInconclusive{"collision_query_inconclusive"};
inline constexpr std::string_view kCollisionQueryPreparationFailed{"collision_query_preparation_failed"};
inline constexpr std::string_view kCollisionResourceCandidateEngineMissing{"collision_resource_candidate_engine_missing"};
inline constexpr std::string_view kCollisionResourceCandidateInspectionFailed{"collision_resource_candidate_inspection_failed"};
inline constexpr std::string_view kCollisionResourceCandidateInvalid{"collision_resource_candidate_invalid"};
inline constexpr std::string_view kCollisionResourceCandidateSnapshotInvalid{"collision_resource_candidate_snapshot_invalid"};
inline constexpr std::string_view kCollisionResourceCandidateSnapshotUnavailable{"collision_resource_candidate_snapshot_unavailable"};
inline constexpr std::string_view kCollisionResourceGenerationExhausted{"collision_resource_generation_exhausted"};
inline constexpr std::string_view kCollisionResourceKernelNotIdle{"collision_resource_kernel_not_idle"};
inline constexpr std::string_view kCollisionResourceKernelTransitionActive{"collision_resource_kernel_transition_active"};
inline constexpr std::string_view kCollisionResourceLookaheadActive{"collision_resource_lookahead_active"};
inline constexpr std::string_view kCollisionResourceLookaheadCapacityMismatch{"collision_resource_lookahead_capacity_mismatch"};
inline constexpr std::string_view kCollisionResourceLookaheadPrepareFailed{"collision_resource_lookahead_prepare_failed"};
inline constexpr std::string_view kCollisionResourcePreparedOperationActive{"collision_resource_prepared_operation_active"};
inline constexpr std::string_view kCollisionResourceProgressAuthorityMissing{"collision_resource_progress_authority_missing"};
inline constexpr std::string_view kCollisionResourcePublisherMissing{"collision_resource_publisher_missing"};
inline constexpr std::string_view kCollisionResourceRuntimeMonitorActive{"collision_resource_runtime_monitor_active"};
inline constexpr std::string_view kCollisionResourceSetNotInstalled{"collision_resource_set_not_installed"};
inline constexpr std::string_view kCollisionResourceValidationActive{"collision_resource_validation_active"};
inline constexpr std::string_view kCollisionResourceValidationCapacityMismatch{"collision_resource_validation_capacity_mismatch"};
inline constexpr std::string_view kCollisionRuleConfirmationRequired{"collision_rule_confirmation_required"};
inline constexpr std::string_view kCollisionRuleIdDuplicate{"collision_rule_id_duplicate"};
inline constexpr std::string_view kCollisionRuleIdInvalid{"collision_rule_id_invalid"};
inline constexpr std::string_view kCollisionRuleSelectionInvalid{"collision_rule_selection_invalid"};
inline constexpr std::string_view kCollisionRuleSelectionUnresolved{"collision_rule_selection_unresolved"};
inline constexpr std::string_view kCollisionRuleSpringSliderUnresolved{"collision_rule_spring_slider_unresolved"};
inline constexpr std::string_view kCollisionRuleValueInvalid{"collision_rule_value_invalid"};
inline constexpr std::string_view kCollisionRulesBoundExceeded{"collision_rules_bound_exceeded"};
inline constexpr std::string_view kCollisionRulesOverlap{"collision_rules_overlap"};
inline constexpr std::string_view kCollisionRulesTrackedPairCapacityExceeded{"collision_rules_tracked_pair_capacity_exceeded"};
inline constexpr std::string_view kCollisionRulesWorldUnavailable{"collision_rules_world_unavailable"};
inline constexpr std::string_view kCollisionValidationCancelled{"collision_validation_cancelled"};
inline constexpr std::string_view kCollisionValidationSerialFallbackException{"collision_validation_serial_fallback_exception"};
inline constexpr std::string_view kCollisionValidationTrajectoryUnsampleable{"collision_validation_trajectory_unsampleable"};
inline constexpr std::string_view kCollisionValidationWorkerException{"collision_validation_worker_exception"};
inline constexpr std::string_view kCollisionWorldContentHashInvalid{"collision_world_content_hash_invalid"};
inline constexpr std::string_view kCollisionWorldRevisionIdInvalid{"collision_world_revision_id_invalid"};
inline constexpr std::string_view kCollisionWorldRevisionMismatch{"collision_world_revision_mismatch"};
inline constexpr std::string_view kCollisionWorldSnapshotPublisherException{"collision_world_snapshot_publisher_exception"};
inline constexpr std::string_view kCollisionWorldSnapshotUnavailable{"collision_world_snapshot_unavailable"};
inline constexpr std::string_view kCommandChannelBindingsInvalid{"command_channel_bindings_invalid"};
inline constexpr std::string_view kCommandCursorOutOfRange{"command_cursor_out_of_range"};
inline constexpr std::string_view kCommandEstimateAttachRejected{"command_estimate_attach_rejected"};
inline constexpr std::string_view kCommandNotAllowed{"command_not_allowed"};
inline constexpr std::string_view kCommandOptionUnsupported{"command_option_unsupported"};
inline constexpr std::string_view kCommandOptionsInvalid{"command_options_invalid"};
inline constexpr std::string_view kCommandResourceBindingsInvalid{"command_resource_bindings_invalid"};
inline constexpr std::string_view kCommandRuleInvalid{"command_rule_invalid"};
inline constexpr std::string_view kCommandStopEvidenceInvalid{"command_stop_evidence_invalid"};
inline constexpr std::string_view kCommandTargetMissing{"command_target_missing"};
inline constexpr std::string_view kCommandedInitializationInvalid{"commanded_initialization_invalid"};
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
inline constexpr std::string_view kComponentEnabled{"component_enabled"};
inline constexpr std::string_view kComponentFault{"component_fault"};
inline constexpr std::string_view kComponentFolderExists{"component_folder_exists"};
inline constexpr std::string_view kComponentFrameLookupInvalid{"component_frame_lookup_invalid"};
inline constexpr std::string_view kComponentFrameLookupStale{"component_frame_lookup_stale"};
inline constexpr std::string_view kComponentGeneratedMissing{"component_generated_missing"};
inline constexpr std::string_view kComponentGenerationSelectionChanged{"component_generation_selection_changed"};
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
inline constexpr std::string_view kComponentLifecycleEffectsNotSettled{"component_lifecycle_effects_not_settled"};
inline constexpr std::string_view kComponentLifecycleResourcesNotSettled{"component_lifecycle_resources_not_settled"};
inline constexpr std::string_view kComponentLifecycleStepInFlight{"component_lifecycle_step_in_flight"};
inline constexpr std::string_view kComponentLimitExceeded{"component_limit_exceeded"};
inline constexpr std::string_view kComponentLocalStateHasNoModelProjection{"component_local_state_has_no_model_projection"};
inline constexpr std::string_view kComponentManifestInvalid{"component_manifest_invalid"};
inline constexpr std::string_view kComponentMeshUnresolved{"component_mesh_unresolved"};
inline constexpr std::string_view kComponentModelUnavailable{"component_model_unavailable"};
inline constexpr std::string_view kComponentModelUnreadable{"component_model_unreadable"};
inline constexpr std::string_view kComponentMovedExternallyInMotion{"component_moved_externally_in_motion"};
inline constexpr std::string_view kComponentNotEnabled{"component_not_enabled"};
inline constexpr std::string_view kComponentNotFound{"component_not_found"};
inline constexpr std::string_view kComponentNotPrepared{"component_not_prepared"};
inline constexpr std::string_view kComponentNotReady{"component_not_ready"};
inline constexpr std::string_view kComponentNotRegistered{"component_not_registered"};
inline constexpr std::string_view kComponentOwnerStalled{"component_owner_stalled"};
inline constexpr std::string_view kComponentPackageConflict{"component_package_conflict"};
inline constexpr std::string_view kComponentProcessStartFailed{"component_process_start_failed"};
inline constexpr std::string_view kComponentQuiesceNotDrained{"component_quiesce_not_drained"};
inline constexpr std::string_view kComponentReadinessEffectsNotSettled{"component_readiness_effects_not_settled"};
inline constexpr std::string_view kComponentReadinessResourcesNotSettled{"component_readiness_resources_not_settled"};
inline constexpr std::string_view kComponentRebootTimeout{"component_reboot_timeout"};
inline constexpr std::string_view kComponentRebooting{"component_rebooting"};
inline constexpr std::string_view kComponentRecoveryConfirmationChanged{"component_recovery_confirmation_changed"};
inline constexpr std::string_view kComponentReferenceMissing{"component_reference_missing"};
inline constexpr std::string_view kComponentRegistrationStale{"component_registration_stale"};
inline constexpr std::string_view kComponentRoleUnknownLink{"component_role_unknown_link"};
inline constexpr std::string_view kComponentRouteUnavailable{"component_route_unavailable"};
inline constexpr std::string_view kComponentRuntimeScaleMismatch{"component_runtime_scale_mismatch"};
inline constexpr std::string_view kComponentScenarioMismatch{"component_scenario_mismatch"};
inline constexpr std::string_view kComponentSchemaRefuses{"component_schema_refuses"};
inline constexpr std::string_view kComponentStateUnknown{"component_state_unknown"};
inline constexpr std::string_view kComponentStreamAbsent{"component_stream_absent"};
inline constexpr std::string_view kComponentStreamDeclarationInvalid{"component_stream_declaration_invalid"};
inline constexpr std::string_view kComponentStreamOverrideInvalid{"component_stream_override_invalid"};
inline constexpr std::string_view kComponentStreamStale{"component_stream_stale"};
inline constexpr std::string_view kComponentUnavailable{"component_unavailable"};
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
inline constexpr std::string_view kComputedCompletionAcknowledged{"computed_completion_acknowledged"};
inline constexpr std::string_view kConfidenceBelowMin{"confidence_below_min"};
inline constexpr std::string_view kConfigurationApplyDependenciesNotCurrent{"configuration_apply_dependencies_not_current"};
inline constexpr std::string_view kConfigurationApplyForeignClaim{"configuration_apply_foreign_claim"};
inline constexpr std::string_view kConfigurationApplyOldClaimsChanged{"configuration_apply_old_claims_changed"};
inline constexpr std::string_view kConfigurationApplyOldDomainUnavailable{"configuration_apply_old_domain_unavailable"};
inline constexpr std::string_view kConfigurationApplyOldFenceHeld{"configuration_apply_old_fence_held"};
inline constexpr std::string_view kConfigurationApplyOldFenceUnsettled{"configuration_apply_old_fence_unsettled"};
inline constexpr std::string_view kConfigurationApplyOriginalClaimUnavailable{"configuration_apply_original_claim_unavailable"};
inline constexpr std::string_view kConfigurationApplyValidatorRequired{"configuration_apply_validator_required"};
inline constexpr std::string_view kConfigurationFenceHeld{"configuration_fence_held"};
inline constexpr std::string_view kConfigurationFenceIdentityInvalid{"configuration_fence_identity_invalid"};
inline constexpr std::string_view kConfigurationFenceMutexUnavailable{"configuration_fence_mutex_unavailable"};
inline constexpr std::string_view kConfigurationFenceNotHeld{"configuration_fence_not_held"};
inline constexpr std::string_view kConfigurationFenceRequestConflict{"configuration_fence_request_conflict"};
inline constexpr std::string_view kConfigurationFenceVerificationFailed{"configuration_fence_verification_failed"};
inline constexpr std::string_view kConfigurationInvalid{"configuration_invalid"};
inline constexpr std::string_view kConfigurationMismatch{"configuration_mismatch"};
inline constexpr std::string_view kConfigurationPreservationFailed{"configuration_preservation_failed"};
inline constexpr std::string_view kConfigurationPublicationFailed{"configuration_publication_failed"};
inline constexpr std::string_view kConfigurationPublicationIncomplete{"configuration_publication_incomplete"};
inline constexpr std::string_view kConfigurationScopeNotCanonical{"configuration_scope_not_canonical"};
inline constexpr std::string_view kConfigurationSettlementFailed{"configuration_settlement_failed"};
inline constexpr std::string_view kConfiguredRobotGeometryMissing{"configured_robot_geometry_missing"};
inline constexpr std::string_view kConfiguredRobotMeasuredStateUnavailable{"configured_robot_measured_state_unavailable"};
inline constexpr std::string_view kConfiguredRobotMembershipInvalid{"configured_robot_membership_invalid"};
inline constexpr std::string_view kConfiguredRobotMissing{"configured_robot_missing"};
inline constexpr std::string_view kConfirmationLatencyNegative{"confirmation_latency_negative"};
inline constexpr std::string_view kConfirmationRequired{"confirmation_required"};
inline constexpr std::string_view kConfirmationStale{"confirmation_stale"};
inline constexpr std::string_view kConflictingActiveProjection{"conflicting_active_projection"};
inline constexpr std::string_view kContactBeforeTerminalWindow{"contact_before_terminal_window"};
inline constexpr std::string_view kContactBodiesStatic{"contact_bodies_static"};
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
inline constexpr std::string_view kContinuousMeasuredJointSourceRequired{"continuous_measured_joint_source_required"};
inline constexpr std::string_view kControlBindings{"control_bindings"};
inline constexpr std::string_view kControlEpochChanged{"control_epoch_changed"};
inline constexpr std::string_view kControlFreshnessExpired{"control_freshness_expired"};
inline constexpr std::string_view kControlFreshnessInvalid{"control_freshness_invalid"};
inline constexpr std::string_view kControlMonotonicClockInvalid{"control_monotonic_clock_invalid"};
inline constexpr std::string_view kControlPathRequired{"control_path_required"};
inline constexpr std::string_view kControlProjectionSourceUnavailable{"control_projection_source_unavailable"};
inline constexpr std::string_view kControlProjectionStale{"control_projection_stale"};
inline constexpr std::string_view kControlProjectionSynchronizing{"control_projection_synchronizing"};
inline constexpr std::string_view kControlProjectionUnavailable{"control_projection_unavailable"};
inline constexpr std::string_view kControlSessionClosed{"control_session_closed"};
inline constexpr std::string_view kControlSessionOrdinaryCommandPending{"control_session_ordinary_command_pending"};
inline constexpr std::string_view kControlSessionRuntimeScalePending{"control_session_runtime_scale_pending"};
inline constexpr std::string_view kControlledHardStopBrakeInputInvalid{"controlled_hard_stop_brake_input_invalid"};
inline constexpr std::string_view kControlledHardStopBrakeInvalid{"controlled_hard_stop_brake_invalid"};
inline constexpr std::string_view kControlledHardStopElapsedInvalid{"controlled_hard_stop_elapsed_invalid"};
inline constexpr std::string_view kControlledHardStopLimitsUnavailable{"controlled_hard_stop_limits_unavailable"};
inline constexpr std::string_view kControlledHardStopNotInstalled{"controlled_hard_stop_not_installed"};
inline constexpr std::string_view kControlledHardStopRejected{"controlled_hard_stop_rejected"};
inline constexpr std::string_view kControlledStopAppliedFactorZero{"controlled_stop_applied_factor_zero"};
inline constexpr std::string_view kControlledStopCapabilityUnavailable{"controlled_stop_capability_unavailable"};
inline constexpr std::string_view kControlledStopDeadlineExceeded{"controlled_stop_deadline_exceeded"};
inline constexpr std::string_view kControlledStopErrorInvalid{"controlled_stop_error_invalid"};
inline constexpr std::string_view kControlledStopFrozenFactorUnusable{"controlled_stop_frozen_factor_unusable"};
inline constexpr std::string_view kControlledStopJerkProfileNotPrepared{"controlled_stop_jerk_profile_not_prepared"};
inline constexpr std::string_view kControlledStopModesExhausted{"controlled_stop_modes_exhausted"};
inline constexpr std::string_view kControlledStopNoObservedState{"controlled_stop_no_observed_state"};
inline constexpr std::string_view kControlledStopNumericEvidenceInvalid{"controlled_stop_numeric_evidence_invalid"};
inline constexpr std::string_view kControlledStopPlannerFailed{"controlled_stop_planner_failed"};
inline constexpr std::string_view kControlledStopPortNotImplemented{"controlled_stop_port_not_implemented"};
inline constexpr std::string_view kControlledStopProjectionInvalid{"controlled_stop_projection_invalid"};
inline constexpr std::string_view kControllerActionBindingMismatch{"controller_action_binding_mismatch"};
inline constexpr std::string_view kControllerBindingContractMismatch{"controller_binding_contract_mismatch"};
inline constexpr std::string_view kControllerBindingGenerationChanged{"controller_binding_generation_changed"};
inline constexpr std::string_view kControllerBindingInvalid{"controller_binding_invalid"};
inline constexpr std::string_view kControllerBindingLost{"controller_binding_lost"};
inline constexpr std::string_view kControllerBindingRejected{"controller_binding_rejected"};
inline constexpr std::string_view kControllerBindingStale{"controller_binding_stale"};
inline constexpr std::string_view kControllerBindingUnavailable{"controller_binding_unavailable"};
inline constexpr std::string_view kControllerCancelTimeout{"controller_cancel_timeout"};
inline constexpr std::string_view kControllerFeedbackTimeout{"controller_feedback_timeout"};
inline constexpr std::string_view kControllerGoalDispatchFailed{"controller_goal_dispatch_failed"};
inline constexpr std::string_view kControllerGoalGenerationExhausted{"controller_goal_generation_exhausted"};
inline constexpr std::string_view kControllerGoalIdInvalid{"controller_goal_id_invalid"};
inline constexpr std::string_view kControllerGoalIdentityConflict{"controller_goal_identity_conflict"};
inline constexpr std::string_view kControllerGoalIdentityInvalid{"controller_goal_identity_invalid"};
inline constexpr std::string_view kControllerGoalRejected{"controller_goal_rejected"};
inline constexpr std::string_view kControllerGoalResponseTimeout{"controller_goal_response_timeout"};
inline constexpr std::string_view kControllerJointOrderMismatch{"controller_joint_order_mismatch"};
inline constexpr std::string_view kControllerLifecycleExpectedDomainInvalid{"controller_lifecycle_expected_domain_invalid"};
inline constexpr std::string_view kControllerLifecycleInvalid{"controller_lifecycle_invalid"};
inline constexpr std::string_view kControllerManagerUnavailable{"controller_manager_unavailable"};
inline constexpr std::string_view kControllerManagerUnresponsive{"controller_manager_unresponsive"};
inline constexpr std::string_view kControllerResultFailed{"controller_result_failed"};
inline constexpr std::string_view kControllerTerminalResultUnsuccessful{"controller_terminal_result_unsuccessful"};
inline constexpr std::string_view kControllersStoppedAfterEstop{"controllers_stopped_after_estop"};
inline constexpr std::string_view kCoordinateDimensionMismatch{"coordinate_dimension_mismatch"};
inline constexpr std::string_view kCoordinateIdentityMissingOrDuplicate{"coordinate_identity_missing_or_duplicate"};
inline constexpr std::string_view kCoordinatePositionNonfinite{"coordinate_position_nonfinite"};
inline constexpr std::string_view kCoordinateUnitMismatch{"coordinate_unit_mismatch"};
inline constexpr std::string_view kCoordinateVelocityNonfinite{"coordinate_velocity_nonfinite"};
inline constexpr std::string_view kCovarianceExceeded{"covariance_exceeded"};
inline constexpr std::string_view kCriticalProgressSequenceRegressed{"critical_progress_sequence_regressed"};
inline constexpr std::string_view kCriticalProgressStale{"critical_progress_stale"};
inline constexpr std::string_view kCurrentRouteMissing{"current_route_missing"};
inline constexpr std::string_view kCurrentRouteReadFailed{"current_route_read_failed"};
inline constexpr std::string_view kCurrentRouteUnqualified{"current_route_unqualified"};
inline constexpr std::string_view kCurrentValidationFailed{"current_validation_failed"};
inline constexpr std::string_view kCustomTcpContactBodyUnknown{"custom_tcp_contact_body_unknown"};
inline constexpr std::string_view kCustomTcpDuplicate{"custom_tcp_duplicate"};
inline constexpr std::string_view kCustomTcpInvalid{"custom_tcp_invalid"};
inline constexpr std::string_view kCustomTcpNameCollision{"custom_tcp_name_collision"};
inline constexpr std::string_view kCustomTcpParentUnknown{"custom_tcp_parent_unknown"};
inline constexpr std::string_view kCycleManagerUnavailable{"cycle_manager_unavailable"};
inline constexpr std::string_view kCycleRecoveryActionRejected{"cycle_recovery_action_rejected"};
inline constexpr std::string_view kCycleRecoveryOfferStale{"cycle_recovery_offer_stale"};
inline constexpr std::string_view kCycleRecoveryOwnerUnavailable{"cycle_recovery_owner_unavailable"};
inline constexpr std::string_view kDeadlineExhausted{"deadline_exhausted"};
inline constexpr std::string_view kDecelerationTimeNotLargerThanHandoff{"deceleration_time_not_larger_than_handoff"};
inline constexpr std::string_view kDefaultTcpUnavailable{"default_tcp_unavailable"};
inline constexpr std::string_view kDefaultTcpUnknown{"default_tcp_unknown"};
inline constexpr std::string_view kDeploymentActivationClassificationUnavailable{"deployment_activation_classification_unavailable"};
inline constexpr std::string_view kDeploymentAppliedChanged{"deployment_applied_changed"};
inline constexpr std::string_view kDeploymentAppliedProjectionMismatch{"deployment_applied_projection_mismatch"};
inline constexpr std::string_view kDeploymentAppliedUnavailable{"deployment_applied_unavailable"};
inline constexpr std::string_view kDeploymentApplyNothingToApply{"deployment_apply_nothing_to_apply"};
inline constexpr std::string_view kDeploymentArtifactChanged{"deployment_artifact_changed"};
inline constexpr std::string_view kDeploymentArtifactInvalid{"deployment_artifact_invalid"};
inline constexpr std::string_view kDeploymentArtifactNotFound{"deployment_artifact_not_found"};
inline constexpr std::string_view kDeploymentArtifactOversized{"deployment_artifact_oversized"};
inline constexpr std::string_view kDeploymentArtifactOverwriteConfirmationRequired{"deployment_artifact_overwrite_confirmation_required"};
inline constexpr std::string_view kDeploymentArtifactPathInvalid{"deployment_artifact_path_invalid"};
inline constexpr std::string_view kDeploymentArtifactPermissionDenied{"deployment_artifact_permission_denied"};
inline constexpr std::string_view kDeploymentArtifactReadFailed{"deployment_artifact_read_failed"};
inline constexpr std::string_view kDeploymentArtifactRootsUnavailable{"deployment_artifact_roots_unavailable"};
inline constexpr std::string_view kDeploymentArtifactSuffixInvalid{"deployment_artifact_suffix_invalid"};
inline constexpr std::string_view kDeploymentArtifactTargetInvalid{"deployment_artifact_target_invalid"};
inline constexpr std::string_view kDeploymentArtifactUnavailable{"deployment_artifact_unavailable"};
inline constexpr std::string_view kDeploymentArtifactWriteFailed{"deployment_artifact_write_failed"};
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
inline constexpr std::string_view kDeploymentMachinePartWithoutMachine{"deployment_machine_part_without_machine"};
inline constexpr std::string_view kDeploymentMemberMissing{"deployment_member_missing"};
inline constexpr std::string_view kDeploymentMemberOwnerInactive{"deployment_member_owner_inactive"};
inline constexpr std::string_view kDeploymentMemberOwnerMissing{"deployment_member_owner_missing"};
inline constexpr std::string_view kDeploymentMemberRoleRepeated{"deployment_member_role_repeated"};
inline constexpr std::string_view kDeploymentMemberRoleUnknown{"deployment_member_role_unknown"};
inline constexpr std::string_view kDeploymentMotionSpeedInvalid{"deployment_motion_speed_invalid"};
inline constexpr std::string_view kDeploymentMotionSpeedMissing{"deployment_motion_speed_missing"};
inline constexpr std::string_view kDeploymentMotionTargetLimitInvalid{"deployment_motion_target_limit_invalid"};
inline constexpr std::string_view kDeploymentMotionTargetLimitScopeMismatch{"deployment_motion_target_limit_scope_mismatch"};
inline constexpr std::string_view kDeploymentMotionTargetLimitUnavailable{"deployment_motion_target_limit_unavailable"};
inline constexpr std::string_view kDeploymentRetainedDraftInvalid{"deployment_retained_draft_invalid"};
inline constexpr std::string_view kDeploymentSavedPathUnavailable{"deployment_saved_path_unavailable"};
inline constexpr std::string_view kDeploymentSavedUnavailable{"deployment_saved_unavailable"};
inline constexpr std::string_view kDeploymentSignalMemberInactive{"deployment_signal_member_inactive"};
inline constexpr std::string_view kDeploymentToolReplacementInvalid{"deployment_tool_replacement_invalid"};
inline constexpr std::string_view kDeploymentToolUnmounted{"deployment_tool_unmounted"};
inline constexpr std::string_view kDerivedCollisionPolicyFieldsAreReadOnly{"derived_collision_policy_fields_are_read_only"};
inline constexpr std::string_view kDerivedScopeInvalid{"derived_scope_invalid"};
inline constexpr std::string_view kDescriptorDuplicate{"descriptor_duplicate"};
inline constexpr std::string_view kDescriptorGeometryBindingMismatch{"descriptor_geometry_binding_mismatch"};
inline constexpr std::string_view kDescriptorGeometryCoordinateMismatch{"descriptor_geometry_coordinate_mismatch"};
inline constexpr std::string_view kDescriptorRobotNotConfigured{"descriptor_robot_not_configured"};
inline constexpr std::string_view kDesiredControlConfigurations{"desired_control_configurations"};
inline constexpr std::string_view kDetectionNotFound{"detection_not_found"};
inline constexpr std::string_view kDetectionTimeout{"detection_timeout"};
inline constexpr std::string_view kDiagnosticCommandSourceReasonMissing{"diagnostic_command_source_reason_missing"};
inline constexpr std::string_view kDiagnosticPlannerProjectionMismatch{"diagnostic_planner_projection_mismatch"};
inline constexpr std::string_view kDiagnosticPlanningNotPreparable{"diagnostic_planning_not_preparable"};
inline constexpr std::string_view kDirectControlJointLimitInvalid{"direct_control_joint_limit_invalid"};
inline constexpr std::string_view kDirectControlPrimaryTargetAmbiguous{"direct_control_primary_target_ambiguous"};
inline constexpr std::string_view kDirectControlPrimaryTargetMissing{"direct_control_primary_target_missing"};
inline constexpr std::string_view kDirectControlProductMismatch{"direct_control_product_mismatch"};
inline constexpr std::string_view kDiskSpaceBelowFloor{"disk_space_below_floor"};
inline constexpr std::string_view kDispatchLatencyConsumedAllWaypoints{"dispatch_latency_consumed_all_waypoints"};
inline constexpr std::string_view kDispatchLatencyExceedsLeadIn{"dispatch_latency_exceeds_lead_in"};
inline constexpr std::string_view kDispatchOutcomeUnknown{"dispatch_outcome_unknown"};
inline constexpr std::string_view kDivisionByZero{"division_by_zero"};
inline constexpr std::string_view kDomainObservationGenerationExhausted{"domain_observation_generation_exhausted"};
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
inline constexpr std::string_view kDriverActionInterrupted{"driver_action_interrupted"};
inline constexpr std::string_view kDriverActionUnsupported{"driver_action_unsupported"};
inline constexpr std::string_view kDriverFaultPresent{"driver_fault_present"};
inline constexpr std::string_view kDriverGenerationExhausted{"driver_generation_exhausted"};
inline constexpr std::string_view kDriverGeometricContactBindingInvalid{"driver_geometric_contact_binding_invalid"};
inline constexpr std::string_view kDriverGpioInputSelectorAbsent{"driver_gpio_input_selector_absent"};
inline constexpr std::string_view kDriverInputGateFailed{"driver_input_gate_failed"};
inline constexpr std::string_view kDriverInputMembershipInvalid{"driver_input_membership_invalid"};
inline constexpr std::string_view kDriverInputProfileUnsupported{"driver_input_profile_unsupported"};
inline constexpr std::string_view kDriverInputSourceInvalid{"driver_input_source_invalid"};
inline constexpr std::string_view kDriverManifestNotExact{"driver_manifest_not_exact"};
inline constexpr std::string_view kDriverMockInitialValueAbsent{"driver_mock_initial_value_absent"};
inline constexpr std::string_view kDriverMockSignalNotOwned{"driver_mock_signal_not_owned"};
inline constexpr std::string_view kDriverNotPrepared{"driver_not_prepared"};
inline constexpr std::string_view kDriverOccurrenceInvalid{"driver_occurrence_invalid"};
inline constexpr std::string_view kDriverOutputChannelInvalid{"driver_output_channel_invalid"};
inline constexpr std::string_view kDriverOutputMembershipInvalid{"driver_output_membership_invalid"};
inline constexpr std::string_view kDriverPoseSourceInstallInvalid{"driver_pose_source_install_invalid"};
inline constexpr std::string_view kDriverPrimitivePreconditionChanged{"driver_primitive_precondition_changed"};
inline constexpr std::string_view kDriverPrimitiveStaleOrCancelled{"driver_primitive_stale_or_cancelled"};
inline constexpr std::string_view kDriverProcessExited{"driver_process_exited"};
inline constexpr std::string_view kDriverRebindHasNoNewApplyIdentity{"driver_rebind_has_no_new_apply_identity"};
inline constexpr std::string_view kDriverRebindMembershipChanged{"driver_rebind_membership_changed"};
inline constexpr std::string_view kDriverRebindUnavailable{"driver_rebind_unavailable"};
inline constexpr std::string_view kDriverResourceClosureNotExact{"driver_resource_closure_not_exact"};
inline constexpr std::string_view kDriverResourcesAbsent{"driver_resources_absent"};
inline constexpr std::string_view kDriverResourcesAlreadyInstalledOrAbsent{"driver_resources_already_installed_or_absent"};
inline constexpr std::string_view kDriverRosBoolGroupUnsupported{"driver_ros_bool_group_unsupported"};
inline constexpr std::string_view kDriverRosMappedSourceInvalid{"driver_ros_mapped_source_invalid"};
inline constexpr std::string_view kDriverRosOwnerMismatch{"driver_ros_owner_mismatch"};
inline constexpr std::string_view kDriverRosOwnerNotInstalled{"driver_ros_owner_not_installed"};
inline constexpr std::string_view kDriverRosOwnerRecoveryInProgress{"driver_ros_owner_recovery_in_progress"};
inline constexpr std::string_view kDriverRosRecoveryInvalid{"driver_ros_recovery_invalid"};
inline constexpr std::string_view kDriverTimerCancellationFailed{"driver_timer_cancellation_failed"};
inline constexpr std::string_view kDriverTransportLost{"driver_transport_lost"};
inline constexpr std::string_view kDriverTransportUnavailable{"driver_transport_unavailable"};
inline constexpr std::string_view kDuplicateComponentInstance{"duplicate_component_instance"};
inline constexpr std::string_view kDuplicateContactRulePair{"duplicate_contact_rule_pair"};
inline constexpr std::string_view kDynamicStartContactCapacityExceeded{"dynamic_start_contact_capacity_exceeded"};
inline constexpr std::string_view kDynamicStartContactQueryInconclusive{"dynamic_start_contact_query_inconclusive"};
inline constexpr std::string_view kDynamicStartContactRuleIdentityFailed{"dynamic_start_contact_rule_identity_failed"};
inline constexpr std::string_view kEditedOutsideManyforge{"edited_outside_manyforge"};
inline constexpr std::string_view kEffectiveCollisionPolicyContractMismatch{"effective_collision_policy_contract_mismatch"};
inline constexpr std::string_view kEffectiveCollisionPolicyDigestMismatch{"effective_collision_policy_digest_mismatch"};
inline constexpr std::string_view kEffectiveCollisionPolicyMismatch{"effective_collision_policy_mismatch"};
inline constexpr std::string_view kEffectiveCollisionPolicyNotCanonical{"effective_collision_policy_not_canonical"};
inline constexpr std::string_view kEffectiveCollisionPolicyUnavailable{"effective_collision_policy_unavailable"};
inline constexpr std::string_view kEffortKindInvalid{"effort_kind_invalid"};
inline constexpr std::string_view kElementNotSpringSlider{"element_not_spring_slider"};
inline constexpr std::string_view kEmittedTrajectorySampleInvalid{"emitted_trajectory_sample_invalid"};
inline constexpr std::string_view kEmittedTrajectoryShapeInvalid{"emitted_trajectory_shape_invalid"};
inline constexpr std::string_view kEmptyTrajectory{"empty_trajectory"};
inline constexpr std::string_view kEndEffectorTcpUnavailable{"end_effector_tcp_unavailable"};
inline constexpr std::string_view kEndedExecutionRetiredByAdmission{"ended_execution_retired_by_admission"};
inline constexpr std::string_view kEndpointBodiesInvalid{"endpoint_bodies_invalid"};
inline constexpr std::string_view kEndpointBodyIdsInvalid{"endpoint_body_ids_invalid"};
inline constexpr std::string_view kEndpointContractTagInvalid{"endpoint_contract_tag_invalid"};
inline constexpr std::string_view kEngineLinkCapacityExceeded{"engine_link_capacity_exceeded"};
inline constexpr std::string_view kEngineRequestNotAvailable{"engine_request_not_available"};
inline constexpr std::string_view kEvaluationStepLimit{"evaluation_step_limit"};
inline constexpr std::string_view kEventSubscriberException{"event_subscriber_exception"};
inline constexpr std::string_view kExecuteAdmissionRejected{"execute_admission_rejected"};
inline constexpr std::string_view kExecuteControlUnavailable{"execute_control_unavailable"};
inline constexpr std::string_view kExecutedStopModeInvalid{"executed_stop_mode_invalid"};
inline constexpr std::string_view kExecutingTransitionRejected{"executing_transition_rejected"};
inline constexpr std::string_view kExecutionAborted{"execution_aborted"};
inline constexpr std::string_view kExecutionAdmissionBindingMismatch{"execution_admission_binding_mismatch"};
inline constexpr std::string_view kExecutionAdmissionGenerationChanged{"execution_admission_generation_changed"};
inline constexpr std::string_view kExecutionAdmissionLost{"execution_admission_lost"};
inline constexpr std::string_view kExecutionAdmissionRejected{"execution_admission_rejected"};
inline constexpr std::string_view kExecutionAdmissionStale{"execution_admission_stale"};
inline constexpr std::string_view kExecutionAdmissionUnavailable{"execution_admission_unavailable"};
inline constexpr std::string_view kExecutionAssistantTurnInProgress{"execution_assistant_turn_in_progress"};
inline constexpr std::string_view kExecutionBackendFailed{"execution_backend_failed"};
inline constexpr std::string_view kExecutionBackendStatusErrorInvalid{"execution_backend_status_error_invalid"};
inline constexpr std::string_view kExecutionBackendStatusIdentityInvalid{"execution_backend_status_identity_invalid"};
inline constexpr std::string_view kExecutionBackendStatusShapeInvalid{"execution_backend_status_shape_invalid"};
inline constexpr std::string_view kExecutionBackendStatusStateInvalid{"execution_backend_status_state_invalid"};
inline constexpr std::string_view kExecutionChanged{"execution_changed"};
inline constexpr std::string_view kExecutionCommandInvalid{"execution_command_invalid"};
inline constexpr std::string_view kExecutionCommandOversized{"execution_command_oversized"};
inline constexpr std::string_view kExecutionCommandRejected{"execution_command_rejected"};
inline constexpr std::string_view kExecutionCommandResponseIdentityMismatch{"execution_command_response_identity_mismatch"};
inline constexpr std::string_view kExecutionCommandResponseInvalid{"execution_command_response_invalid"};
inline constexpr std::string_view kExecutionCommandResponseOversized{"execution_command_response_oversized"};
inline constexpr std::string_view kExecutionCommandTransportFailure{"execution_command_transport_failure"};
inline constexpr std::string_view kExecutionComponentCommandUnsupported{"execution_component_command_unsupported"};
inline constexpr std::string_view kExecutionControlCommandInProgress{"execution_control_command_in_progress"};
inline constexpr std::string_view kExecutionControlCommandUnsupported{"execution_control_command_unsupported"};
inline constexpr std::string_view kExecutionControlDeliveryUncertain{"execution_control_delivery_uncertain"};
inline constexpr std::string_view kExecutionControlIngressBusy{"execution_control_ingress_busy"};
inline constexpr std::string_view kExecutionControlPayloadInvalid{"execution_control_payload_invalid"};
inline constexpr std::string_view kExecutionControlProjectionCapacityInvalid{"execution_control_projection_capacity_invalid"};
inline constexpr std::string_view kExecutionControlProjectionInvalid{"execution_control_projection_invalid"};
inline constexpr std::string_view kExecutionControllerNotReady{"execution_controller_not_ready"};
inline constexpr std::string_view kExecutionCriticalFault{"execution_critical_fault"};
inline constexpr std::string_view kExecutionDeploymentDraftUnapplied{"execution_deployment_draft_unapplied"};
inline constexpr std::string_view kExecutionEffectUncertain{"execution_effect_uncertain"};
inline constexpr std::string_view kExecutionEnvironmentEpochChanged{"execution_environment_epoch_changed"};
inline constexpr std::string_view kExecutionEnvironmentIdentityMissing{"execution_environment_identity_missing"};
inline constexpr std::string_view kExecutionEventMirrorBehind{"execution_event_mirror_behind"};
inline constexpr std::string_view kExecutionEventMirrorUnavailable{"execution_event_mirror_unavailable"};
inline constexpr std::string_view kExecutionEventStreamDead{"execution_event_stream_dead"};
inline constexpr std::string_view kExecutionEventStreamFailed{"execution_event_stream_failed"};
inline constexpr std::string_view kExecutionEventStreamInvalid{"execution_event_stream_invalid"};
inline constexpr std::string_view kExecutionEventSubscribersFull{"execution_event_subscribers_full"};
inline constexpr std::string_view kExecutionEventSubscriptionInvalid{"execution_event_subscription_invalid"};
inline constexpr std::string_view kExecutionEventSubscriptionOverflow{"execution_event_subscription_overflow"};
inline constexpr std::string_view kExecutionFrameTransformUnavailable{"execution_frame_transform_unavailable"};
inline constexpr std::string_view kExecutionHostChildUnavailable{"execution_host_child_unavailable"};
inline constexpr std::string_view kExecutionHostContractOfferChanged{"execution_host_contract_offer_changed"};
inline constexpr std::string_view kExecutionHostContractOfferMissing{"execution_host_contract_offer_missing"};
inline constexpr std::string_view kExecutionHostExited{"execution_host_exited"};
inline constexpr std::string_view kExecutionHostIncompatible{"execution_host_incompatible"};
inline constexpr std::string_view kExecutionHostInternalFault{"execution_host_internal_fault"};
inline constexpr std::string_view kExecutionHostLate{"execution_host_late"};
inline constexpr std::string_view kExecutionHostPlannedStopOverrun{"execution_host_planned_stop_overrun"};
inline constexpr std::string_view kExecutionHostProductMissing{"execution_host_product_missing"};
inline constexpr std::string_view kExecutionHostProductVerificationFailed{"execution_host_product_verification_failed"};
inline constexpr std::string_view kExecutionHostScalePreparationInvalid{"execution_host_scale_preparation_invalid"};
inline constexpr std::string_view kExecutionHostUnready{"execution_host_unready"};
inline constexpr std::string_view kExecutionIdExhausted{"execution_id_exhausted"};
inline constexpr std::string_view kExecutionIdentityProjectionInvalid{"execution_identity_projection_invalid"};
inline constexpr std::string_view kExecutionIoOutputLaneBusy{"execution_io_output_lane_busy"};
inline constexpr std::string_view kExecutionMotionNotAdmitted{"execution_motion_not_admitted"};
inline constexpr std::string_view kExecutionObservationCancelled{"execution_observation_cancelled"};
inline constexpr std::string_view kExecutionObservationCommandUnsupported{"execution_observation_command_unsupported"};
inline constexpr std::string_view kExecutionObservationCursorInvalid{"execution_observation_cursor_invalid"};
inline constexpr std::string_view kExecutionObservationProjectionInvalid{"execution_observation_projection_invalid"};
inline constexpr std::string_view kExecutionOperationContextAmbiguous{"execution_operation_context_ambiguous"};
inline constexpr std::string_view kExecutionOperationContextInvalid{"execution_operation_context_invalid"};
inline constexpr std::string_view kExecutionOperationContextUnavailable{"execution_operation_context_unavailable"};
inline constexpr std::string_view kExecutionOperationObservationChanged{"execution_operation_observation_changed"};
inline constexpr std::string_view kExecutionOperationPathInvalid{"execution_operation_path_invalid"};
inline constexpr std::string_view kExecutionOperationTargetUnavailable{"execution_operation_target_unavailable"};
inline constexpr std::string_view kExecutionOrdinaryCommandUnsupported{"execution_ordinary_command_unsupported"};
inline constexpr std::string_view kExecutionOwnerConnectionLost{"execution_owner_connection_lost"};
inline constexpr std::string_view kExecutionOwnerNotReady{"execution_owner_not_ready"};
inline constexpr std::string_view kExecutionOwnerUnavailable{"execution_owner_unavailable"};
inline constexpr std::string_view kExecutionPlanningJobsBusy{"execution_planning_jobs_busy"};
inline constexpr std::string_view kExecutionPortBackendResetUnsupported{"execution_port_backend_reset_unsupported"};
inline constexpr std::string_view kExecutionPortExecutionInFlight{"execution_port_execution_in_flight"};
inline constexpr std::string_view kExecutionPortLaneFactsMismatch{"execution_port_lane_facts_mismatch"};
inline constexpr std::string_view kExecutionPortMissing{"execution_port_missing"};
inline constexpr std::string_view kExecutionPortNotReady{"execution_port_not_ready"};
inline constexpr std::string_view kExecutionPortPreparedDispatchRequired{"execution_port_prepared_dispatch_required"};
inline constexpr std::string_view kExecutionPortRebindBusy{"execution_port_rebind_busy"};
inline constexpr std::string_view kExecutionPortRouteRebindBusy{"execution_port_route_rebind_busy"};
inline constexpr std::string_view kExecutionPortRouteRebindMismatch{"execution_port_route_rebind_mismatch"};
inline constexpr std::string_view kExecutionPortStopInFlight{"execution_port_stop_in_flight"};
inline constexpr std::string_view kExecutionPortSubmitRefused{"execution_port_submit_refused"};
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
inline constexpr std::string_view kExecutionTargetObservationInvalid{"execution_target_observation_invalid"};
inline constexpr std::string_view kExecutionTargetObservationUnavailable{"execution_target_observation_unavailable"};
inline constexpr std::string_view kExecutionTargetUnavailable{"execution_target_unavailable"};
inline constexpr std::string_view kExecutionTargetsProjectionInvalid{"execution_targets_projection_invalid"};
inline constexpr std::string_view kExecutionTargetsUnavailable{"execution_targets_unavailable"};
inline constexpr std::string_view kExecutionTimeout{"execution_timeout"};
inline constexpr std::string_view kExecutionUnavailable{"execution_unavailable"};
inline constexpr std::string_view kExpectedInterfaceContractMissing{"expected_interface_contract_missing"};
inline constexpr std::string_view kExportLimit{"export_limit"};
inline constexpr std::string_view kExpressionCheckExclusionInvalid{"expression_check_exclusion_invalid"};
inline constexpr std::string_view kExpressionEnvironmentInvalid{"expression_environment_invalid"};
inline constexpr std::string_view kExpressionEvaluationFailed{"expression_evaluation_failed"};
inline constexpr std::string_view kExternalResources{"external_resources"};
inline constexpr std::string_view kExternalSourceAuthorityInvalid{"external_source_authority_invalid"};
inline constexpr std::string_view kExternalSourceBindingMismatch{"external_source_binding_mismatch"};
inline constexpr std::string_view kExternalSourceContractMismatch{"external_source_contract_mismatch"};
inline constexpr std::string_view kExternalSourceContractNotCanonical{"external_source_contract_not_canonical"};
inline constexpr std::string_view kExternalSourceIdentityIncomplete{"external_source_identity_incomplete"};
inline constexpr std::string_view kExternalSourceModelsNoncanonical{"external_source_models_noncanonical"};
inline constexpr std::string_view kExternalSourceNotPublished{"external_source_not_published"};
inline constexpr std::string_view kExternalSourcePublicationContextMismatch{"external_source_publication_context_mismatch"};
inline constexpr std::string_view kExternalSourcePublicationSequenceConflict{"external_source_publication_sequence_conflict"};
inline constexpr std::string_view kExternalSourcePublicationStale{"external_source_publication_stale"};
inline constexpr std::string_view kExternalSourceQueryContextMismatch{"external_source_query_context_mismatch"};
inline constexpr std::string_view kExternalSourceReceiptTimeInvalid{"external_source_receipt_time_invalid"};
inline constexpr std::string_view kExternalSourceResourceIdentityInvalid{"external_source_resource_identity_invalid"};
inline constexpr std::string_view kExternalSourceResourceShapeInvalid{"external_source_resource_shape_invalid"};
inline constexpr std::string_view kFailedNotRetryable{"failed_not_retryable"};
inline constexpr std::string_view kFailedPlanProjectionForbidden{"failed_plan_projection_forbidden"};
inline constexpr std::string_view kFailedValidationAckRejected{"failed_validation_ack_rejected"};
inline constexpr std::string_view kFailedValidationErrorMissing{"failed_validation_error_missing"};
inline constexpr std::string_view kFailedValidationNotRetryable{"failed_validation_not_retryable"};
inline constexpr std::string_view kFailedValidationRetryAcknowledged{"failed_validation_retry_acknowledged"};
inline constexpr std::string_view kFailedValidationRetryable{"failed_validation_retryable"};
inline constexpr std::string_view kFaultCommunication{"fault_communication"};
inline constexpr std::string_view kFaultDrive{"fault_drive"};
inline constexpr std::string_view kFaultExternalControl{"fault_external_control"};
inline constexpr std::string_view kFaultLimitViolation{"fault_limit_violation"};
inline constexpr std::string_view kFaultMotionInvalid{"fault_motion_invalid"};
inline constexpr std::string_view kFaultProcessExited{"fault_process_exited"};
inline constexpr std::string_view kFaultProtectiveStop{"fault_protective_stop"};
inline constexpr std::string_view kFaultRosTransportFailed{"fault_ros_transport_failed"};
inline constexpr std::string_view kFaultSafeguardStop{"fault_safeguard_stop"};
inline constexpr std::string_view kFaultSelfCollision{"fault_self_collision"};
inline constexpr std::string_view kFaultStopPlanIdentityMismatch{"fault_stop_plan_identity_mismatch"};
inline constexpr std::string_view kFaultStopPlanInvalid{"fault_stop_plan_invalid"};
inline constexpr std::string_view kFaultStreamStale{"fault_stream_stale"};
inline constexpr std::string_view kFaultVendor{"fault_vendor"};
inline constexpr std::string_view kFinalSampleNotSeparated{"final_sample_not_separated"};
inline constexpr std::string_view kFiniteNumberRequired{"finite_number_required"};
inline constexpr std::string_view kFloatLiteralOutOfRange{"float_literal_out_of_range"};
inline constexpr std::string_view kForwardKinematicsBatchFailed{"forward_kinematics_batch_failed"};
inline constexpr std::string_view kForwardKinematicsFailed{"forward_kinematics_failed"};
inline constexpr std::string_view kFrameBindingsInvalid{"frame_bindings_invalid"};
inline constexpr std::string_view kFrameMissing{"frame_missing"};
inline constexpr std::string_view kFrameNotMounted{"frame_not_mounted"};
inline constexpr std::string_view kFrameOrPoseInvalid{"frame_or_pose_invalid"};
inline constexpr std::string_view kFrameTagInvalid{"frame_tag_invalid"};
inline constexpr std::string_view kFrameTransformFailed{"frame_transform_failed"};
inline constexpr std::string_view kFrameTransformPoseInvalid{"frame_transform_pose_invalid"};
inline constexpr std::string_view kFrameTransformQueryMismatch{"frame_transform_query_mismatch"};
inline constexpr std::string_view kFrameTransformReferenceUnsupported{"frame_transform_reference_unsupported"};
inline constexpr std::string_view kFrameTransformUnavailable{"frame_transform_unavailable"};
inline constexpr std::string_view kFrameUnresolved{"frame_unresolved"};
inline constexpr std::string_view kFreshApplySuccessForeignClaim{"fresh_apply_success_foreign_claim"};
inline constexpr std::string_view kFreshApplySuccessNotExact{"fresh_apply_success_not_exact"};
inline constexpr std::string_view kFullStackRestartRequired{"full_stack_restart_required"};
inline constexpr std::string_view kFullStopRequestAttributionInvalid{"full_stop_request_attribution_invalid"};
inline constexpr std::string_view kFullStopRequestContextInvalid{"full_stop_request_context_invalid"};
inline constexpr std::string_view kGeneratedToolParametersRequired{"generated_tool_parameters_required"};
inline constexpr std::string_view kGeneratedToolWiringInvalid{"generated_tool_wiring_invalid"};
inline constexpr std::string_view kGeneratedToolWiringMissing{"generated_tool_wiring_missing"};
inline constexpr std::string_view kGeneratedToolWiringUnknown{"generated_tool_wiring_unknown"};
inline constexpr std::string_view kGeometryNodeUnavailable{"geometry_node_unavailable"};
inline constexpr std::string_view kGlobalInterruptGroupInvalid{"global_interrupt_group_invalid"};
inline constexpr std::string_view kGlobalInterruptGroupUnbound{"global_interrupt_group_unbound"};
inline constexpr std::string_view kGlobalInterruptKeyTypeConflict{"global_interrupt_key_type_conflict"};
inline constexpr std::string_view kGlobalInterruptOwnerNotCurrent{"global_interrupt_owner_not_current"};
inline constexpr std::string_view kGlobalInterruptProgramBindingMissing{"global_interrupt_program_binding_missing"};
inline constexpr std::string_view kGlobalInterruptScopeInvalid{"global_interrupt_scope_invalid"};
inline constexpr std::string_view kGlobalRuleStateOperandUnsupported{"global_rule_state_operand_unsupported"};
inline constexpr std::string_view kGoalFrameInlinePoseUnsupported{"goal_frame_inline_pose_unsupported"};
inline constexpr std::string_view kGoalFrameMotionPreviewUnsupported{"goal_frame_motion_preview_unsupported"};
inline constexpr std::string_view kGoalFrameMotionTypeUnsupported{"goal_frame_motion_type_unsupported"};
inline constexpr std::string_view kGoalFrameReferenceContextUnavailable{"goal_frame_reference_context_unavailable"};
inline constexpr std::string_view kGoalFrameRequiresAbsoluteTarget{"goal_frame_requires_absolute_target"};
inline constexpr std::string_view kGoalFrameStartStateUnavailable{"goal_frame_start_state_unavailable"};
inline constexpr std::string_view kGoalUnverifiable{"goal_unverifiable"};
inline constexpr std::string_view kGraspConfirmationInvalid{"grasp_confirmation_invalid"};
inline constexpr std::string_view kGraspConfirmationLost{"grasp_confirmation_lost"};
inline constexpr std::string_view kGraspConfirmationSourceMissing{"grasp_confirmation_source_missing"};
inline constexpr std::string_view kGraspConfirmationUnavailable{"grasp_confirmation_unavailable"};
inline constexpr std::string_view kGraspContactBeforeTerminalWindow{"grasp_contact_before_terminal_window"};
inline constexpr std::string_view kGraspNotConfirmed{"grasp_not_confirmed"};
inline constexpr std::string_view kGripBodyMissing{"grip_body_missing"};
inline constexpr std::string_view kGripBodyUnknown{"grip_body_unknown"};
inline constexpr std::string_view kGripperActionServerUnavailable{"gripper_action_server_unavailable"};
inline constexpr std::string_view kGripperBusy{"gripper_busy"};
inline constexpr std::string_view kGripperCommandCoordinateKindMismatch{"gripper_command_coordinate_kind_mismatch"};
inline constexpr std::string_view kGripperCommandEffortInvalid{"gripper_command_effort_invalid"};
inline constexpr std::string_view kGripperCommandEffortUnitMismatch{"gripper_command_effort_unit_mismatch"};
inline constexpr std::string_view kGripperCommandFailedWithoutError{"gripper_command_failed_without_error"};
inline constexpr std::string_view kGripperCommandLost{"gripper_command_lost"};
inline constexpr std::string_view kGripperCommandNotAuthorized{"gripper_command_not_authorized"};
inline constexpr std::string_view kGripperCommandPositionInvalid{"gripper_command_position_invalid"};
inline constexpr std::string_view kGripperCommandSchemaUnsupported{"gripper_command_schema_unsupported"};
inline constexpr std::string_view kGripperCommandScopeUnsupported{"gripper_command_scope_unsupported"};
inline constexpr std::string_view kGripperCommandSubscriberUnavailable{"gripper_command_subscriber_unavailable"};
inline constexpr std::string_view kGripperDisplayOwnerUnavailable{"gripper_display_owner_unavailable"};
inline constexpr std::string_view kGripperDwellTimeout{"gripper_dwell_timeout"};
inline constexpr std::string_view kGripperFeedbackUnavailable{"gripper_feedback_unavailable"};
inline constexpr std::string_view kGripperGoalAborted{"gripper_goal_aborted"};
inline constexpr std::string_view kGripperGoalDispatchFailed{"gripper_goal_dispatch_failed"};
inline constexpr std::string_view kGripperGoalRejected{"gripper_goal_rejected"};
inline constexpr std::string_view kGripperInvalidCommand{"gripper_invalid_command"};
inline constexpr std::string_view kGripperJournalOwnerMissing{"gripper_journal_owner_missing"};
inline constexpr std::string_view kGripperMotionControlUnsupported{"gripper_motion_control_unsupported"};
inline constexpr std::string_view kGripperNotConfigured{"gripper_not_configured"};
inline constexpr std::string_view kGripperOutputModeInvalid{"gripper_output_mode_invalid"};
inline constexpr std::string_view kGripperOwnerLostOutcomeUnknown{"gripper_owner_lost_outcome_unknown"};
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
inline constexpr std::string_view kGripperStopBackendCommandMismatch{"gripper_stop_backend_command_mismatch"};
inline constexpr std::string_view kGripperStopCancelledBeforeEffect{"gripper_stop_cancelled_before_effect"};
inline constexpr std::string_view kGripperStopCommandMismatch{"gripper_stop_command_mismatch"};
inline constexpr std::string_view kGripperStopCommandNotDispatched{"gripper_stop_command_not_dispatched"};
inline constexpr std::string_view kGripperStopGenerationUnavailable{"gripper_stop_generation_unavailable"};
inline constexpr std::string_view kGripperStopIdentityConflict{"gripper_stop_identity_conflict"};
inline constexpr std::string_view kGripperStopPolicyMismatch{"gripper_stop_policy_mismatch"};
inline constexpr std::string_view kGripperStopSessionMissing{"gripper_stop_session_missing"};
inline constexpr std::string_view kGripperStopStageInvalid{"gripper_stop_stage_invalid"};
inline constexpr std::string_view kGripperStopTargetUnavailable{"gripper_stop_target_unavailable"};
inline constexpr std::string_view kGripperStopUnconfirmed{"gripper_stop_unconfirmed"};
inline constexpr std::string_view kGripperTransportKindInvalid{"gripper_transport_kind_invalid"};
inline constexpr std::string_view kGripperWaitSourceUnavailable{"gripper_wait_source_unavailable"};
inline constexpr std::string_view kGripperWaitStale{"gripper_wait_stale"};
inline constexpr std::string_view kGripperWaitTimeout{"gripper_wait_timeout"};
inline constexpr std::string_view kHardStopCancelNotDispatched{"hard_stop_cancel_not_dispatched"};
inline constexpr std::string_view kHeadlessAdapterEpochExhausted{"headless_adapter_epoch_exhausted"};
inline constexpr std::string_view kHeadlessAdapterSequenceExhausted{"headless_adapter_sequence_exhausted"};
inline constexpr std::string_view kHeadlessApiClosed{"headless_api_closed"};
inline constexpr std::string_view kHeadlessApiConfigurationInvalid{"headless_api_configuration_invalid"};
inline constexpr std::string_view kHeadlessApiInternalFailure{"headless_api_internal_failure"};
inline constexpr std::string_view kHeadlessCliInvalid{"headless_cli_invalid"};
inline constexpr std::string_view kHeadlessComponentFaultInvalid{"headless_component_fault_invalid"};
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
inline constexpr std::string_view kHeadlessRuntimeFaultInvalid{"headless_runtime_fault_invalid"};
inline constexpr std::string_view kHeadlessRuntimeProjectionInvalid{"headless_runtime_projection_invalid"};
inline constexpr std::string_view kHeadlessRuntimeSnapshotUnavailable{"headless_runtime_snapshot_unavailable"};
inline constexpr std::string_view kHeadlessSourceInvalid{"headless_source_invalid"};
inline constexpr std::string_view kHeadlessValueInvalid{"headless_value_invalid"};
inline constexpr std::string_view kHeadlessViewerPoseCancelled{"headless_viewer_pose_cancelled"};
inline constexpr std::string_view kHeadlessViewerPoseClosed{"headless_viewer_pose_closed"};
inline constexpr std::string_view kHeadlessViewerPoseInvalid{"headless_viewer_pose_invalid"};
inline constexpr std::string_view kHeartbeatFields{"heartbeat_fields"};
inline constexpr std::string_view kHeartbeatInvalid{"heartbeat_invalid"};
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
inline constexpr std::string_view kHistorianQueryBudgetExceeded{"historian_query_budget_exceeded"};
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
inline constexpr std::string_view kHostApplyParentReadUnavailable{"host_apply_parent_read_unavailable"};
inline constexpr std::string_view kHostApplyPreparationFailureReadUnavailable{"host_apply_preparation_failure_read_unavailable"};
inline constexpr std::string_view kHostIoOutputAddressConflict{"host_io_output_address_conflict"};
inline constexpr std::string_view kHostIoOutputAliasAmbiguous{"host_io_output_alias_ambiguous"};
inline constexpr std::string_view kHostIoOutputAliasUnqualified{"host_io_output_alias_unqualified"};
inline constexpr std::string_view kHostIoOutputChannelCreationFailed{"host_io_output_channel_creation_failed"};
inline constexpr std::string_view kHostIoOutputGpioTopicConflict{"host_io_output_gpio_topic_conflict"};
inline constexpr std::string_view kHostIoOutputGpioTopicUnavailable{"host_io_output_gpio_topic_unavailable"};
inline constexpr std::string_view kHostIoOutputGpioTopicUnqualified{"host_io_output_gpio_topic_unqualified"};
inline constexpr std::string_view kHostIoOutputOccurrenceConflict{"host_io_output_occurrence_conflict"};
inline constexpr std::string_view kHostIoOutputProfileUnqualified{"host_io_output_profile_unqualified"};
inline constexpr std::string_view kHostIoOutputPublicationConflict{"host_io_output_publication_conflict"};
inline constexpr std::string_view kHostIoOutputResourceConflict{"host_io_output_resource_conflict"};
inline constexpr std::string_view kIdentityArrayInvalid{"identity_array_invalid"};
inline constexpr std::string_view kIkFailed{"ik_failed"};
inline constexpr std::string_view kIncompatibleOwner{"incompatible_owner"};
inline constexpr std::string_view kInitialAcquisitionNotEnqueued{"initial_acquisition_not_enqueued"};
inline constexpr std::string_view kInitialPathDeviationExceedsLimit{"initial_path_deviation_exceeds_limit"};
inline constexpr std::string_view kInitialPathProjectionFailed{"initial_path_projection_failed"};
inline constexpr std::string_view kInitialSampleInContact{"initial_sample_in_contact"};
inline constexpr std::string_view kInitialSceneInstallationFailed{"initial_scene_installation_failed"};
inline constexpr std::string_view kInitialScenePreparationFailed{"initial_scene_preparation_failed"};
inline constexpr std::string_view kInitialSceneProjectionFailed{"initial_scene_projection_failed"};
inline constexpr std::string_view kInitialSceneProjectionUncertain{"initial_scene_projection_uncertain"};
inline constexpr std::string_view kInitialVelocityDeviationExceedsLimit{"initial_velocity_deviation_exceeds_limit"};
inline constexpr std::string_view kInputNotFresh{"input_not_fresh"};
inline constexpr std::string_view kInstalledCatalogMismatch{"installed_catalog_mismatch"};
inline constexpr std::string_view kInstalledComponentLifecycleUnavailable{"installed_component_lifecycle_unavailable"};
inline constexpr std::string_view kInstalledProcessInspectionScopeStale{"installed_process_inspection_scope_stale"};
inline constexpr std::string_view kInstalledProcessInspectionUnavailable{"installed_process_inspection_unavailable"};
inline constexpr std::string_view kInstalledProcessInventoryExceedsBound{"installed_process_inventory_exceeds_bound"};
inline constexpr std::string_view kInstalledProcessInventoryInvalid{"installed_process_inventory_invalid"};
inline constexpr std::string_view kInstanceUnavailable{"instance_unavailable"};
inline constexpr std::string_view kInsufficientReleaseProgress{"insufficient_release_progress"};
inline constexpr std::string_view kIntegerLiteralOutOfRange{"integer_literal_out_of_range"};
inline constexpr std::string_view kIntegerOverflow{"integer_overflow"};
inline constexpr std::string_view kInterfacesInvalid{"interfaces_invalid"};
inline constexpr std::string_view kInternalError{"internal_error"};
inline constexpr std::string_view kInterpolatedAccelerationLimitExceeded{"interpolated_acceleration_limit_exceeded"};
inline constexpr std::string_view kInterpolatedJerkLimitExceeded{"interpolated_jerk_limit_exceeded"};
inline constexpr std::string_view kInterruptActivationModeInvalid{"interrupt_activation_mode_invalid"};
inline constexpr std::string_view kInterruptArmTimeoutInvalid{"interrupt_arm_timeout_invalid"};
inline constexpr std::string_view kInterruptConditionInvalid{"interrupt_condition_invalid"};
inline constexpr std::string_view kInterruptConditionKeyRefused{"interrupt_condition_key_refused"};
inline constexpr std::string_view kInterruptFault{"interrupt_fault"};
inline constexpr std::string_view kInterruptKeyInitialRequired{"interrupt_key_initial_required"};
inline constexpr std::string_view kInterruptNodeCategoryInvalid{"interrupt_node_category_invalid"};
inline constexpr std::string_view kInterruptNodeFallbackOutcomeRefused{"interrupt_node_fallback_outcome_refused"};
inline constexpr std::string_view kInterruptNodePolicyReferenceRefused{"interrupt_node_policy_reference_refused"};
inline constexpr std::string_view kInterruptScopeActionInvalid{"interrupt_scope_action_invalid"};
inline constexpr std::string_view kInterruptScopeFieldsInvalid{"interrupt_scope_fields_invalid"};
inline constexpr std::string_view kInterruptScopeStopEntryInvalid{"interrupt_scope_stop_entry_invalid"};
inline constexpr std::string_view kInterruptScopeStopEntryMissing{"interrupt_scope_stop_entry_missing"};
inline constexpr std::string_view kInterruptScopeStopPlanInvalid{"interrupt_scope_stop_plan_invalid"};
inline constexpr std::string_view kInterruptScopeStopProfileInvalid{"interrupt_scope_stop_profile_invalid"};
inline constexpr std::string_view kInterruptScopeStopProfileMismatch{"interrupt_scope_stop_profile_mismatch"};
inline constexpr std::string_view kInterruptScopeSuccessThroughInvalid{"interrupt_scope_success_through_invalid"};
inline constexpr std::string_view kInterruptScopesInvalid{"interrupt_scopes_invalid"};
inline constexpr std::string_view kInterruptSourceUnavailable{"interrupt_source_unavailable"};
inline constexpr std::string_view kInterruptStructuredValueEmpty{"interrupt_structured_value_empty"};
inline constexpr std::string_view kInterruptStructuredValueKeyInvalid{"interrupt_structured_value_key_invalid"};
inline constexpr std::string_view kInterruptStructuredValueNumberNonFinite{"interrupt_structured_value_number_non_finite"};
inline constexpr std::string_view kInterruptStructuredValueStringNotNfc{"interrupt_structured_value_string_not_nfc"};
inline constexpr std::string_view kInterruptStructuredValueStringTooLong{"interrupt_structured_value_string_too_long"};
inline constexpr std::string_view kInterruptStructuredValueTooManyEntries{"interrupt_structured_value_too_many_entries"};
inline constexpr std::string_view kInterventionAckRejected{"intervention_ack_rejected"};
inline constexpr std::string_view kInterventionAcknowledgedForRetry{"intervention_acknowledged_for_retry"};
inline constexpr std::string_view kInterventionEvidenceInvalid{"intervention_evidence_invalid"};
inline constexpr std::string_view kInterventionEvidencePresenceInvalid{"intervention_evidence_presence_invalid"};
inline constexpr std::string_view kInterventionOfferNotCurrent{"intervention_offer_not_current"};
inline constexpr std::string_view kInterventionOfferNotExact{"intervention_offer_not_exact"};
inline constexpr std::string_view kInterventionRequired{"intervention_required"};
inline constexpr std::string_view kInvalidAliTiming{"invalid_ali_timing"};
inline constexpr std::string_view kInvalidAnchorNegativeTimeS{"invalid_anchor_negative_time_s"};
inline constexpr std::string_view kInvalidCharacter{"invalid_character"};
inline constexpr std::string_view kInvalidCollisionRule{"invalid_collision_rule"};
inline constexpr std::string_view kInvalidComputeLatencyS{"invalid_compute_latency_s"};
inline constexpr std::string_view kInvalidContactRuleSampleFractions{"invalid_contact_rule_sample_fractions"};
inline constexpr std::string_view kInvalidCovariance{"invalid_covariance"};
inline constexpr std::string_view kInvalidDetectionArray{"invalid_detection_array"};
inline constexpr std::string_view kInvalidEscape{"invalid_escape"};
inline constexpr std::string_view kInvalidExecutionTimeout{"invalid_execution_timeout"};
inline constexpr std::string_view kInvalidGripperSemantics{"invalid_gripper_semantics"};
inline constexpr std::string_view kInvalidInstanceId{"invalid_instance_id"};
inline constexpr std::string_view kInvalidIntegrationStepS{"invalid_integration_step_s"};
inline constexpr std::string_view kInvalidJointDynamicsLimit{"invalid_joint_dynamics_limit"};
inline constexpr std::string_view kInvalidJointState{"invalid_joint_state"};
inline constexpr std::string_view kInvalidLeadInBudgetS{"invalid_lead_in_budget_s"};
inline constexpr std::string_view kInvalidMessage{"invalid_message"};
inline constexpr std::string_view kInvalidName{"invalid_name"};
inline constexpr std::string_view kInvalidNativeDetection{"invalid_native_detection"};
inline constexpr std::string_view kInvalidNumber{"invalid_number"};
inline constexpr std::string_view kInvalidPathTimeRate{"invalid_path_time_rate"};
inline constexpr std::string_view kInvalidPlanningTimeout{"invalid_planning_timeout"};
inline constexpr std::string_view kInvalidPose{"invalid_pose"};
inline constexpr std::string_view kInvalidPoseArray{"invalid_pose_array"};
inline constexpr std::string_view kInvalidProjectedVelocity{"invalid_projected_velocity"};
inline constexpr std::string_view kInvalidQuaternion{"invalid_quaternion"};
inline constexpr std::string_view kInvalidRequest{"invalid_request"};
inline constexpr std::string_view kInvalidRetimerTiming{"invalid_retimer_timing"};
inline constexpr std::string_view kInvalidRuntimeVelocityScaleAtTrip{"invalid_runtime_velocity_scale_at_trip"};
inline constexpr std::string_view kInvalidSamplePeriodS{"invalid_sample_period_s"};
inline constexpr std::string_view kInvalidSelectionContext{"invalid_selection_context"};
inline constexpr std::string_view kInvalidSelectionOutcome{"invalid_selection_outcome"};
inline constexpr std::string_view kInvalidSelectionResponse{"invalid_selection_response"};
inline constexpr std::string_view kInvalidSourceSnapshot{"invalid_source_snapshot"};
inline constexpr std::string_view kInvalidStartPathRate{"invalid_start_path_rate"};
inline constexpr std::string_view kInvalidStartPathRateAccel{"invalid_start_path_rate_accel"};
inline constexpr std::string_view kInvalidStartPathTime{"invalid_start_path_time"};
inline constexpr std::string_view kInvalidStateTransition{"invalid_state_transition"};
inline constexpr std::string_view kInvalidStopDeadlineS{"invalid_stop_deadline_s"};
inline constexpr std::string_view kInvalidStopJournalProjection{"invalid_stop_journal_projection"};
inline constexpr std::string_view kInvalidStopTrajDeltaS{"invalid_stop_traj_delta_s"};
inline constexpr std::string_view kInvalidTimestamp{"invalid_timestamp"};
inline constexpr std::string_view kInvalidTransform{"invalid_transform"};
inline constexpr std::string_view kInvalidTripPathRate{"invalid_trip_path_rate"};
inline constexpr std::string_view kInvalidTripPathTime{"invalid_trip_path_time"};
inline constexpr std::string_view kInvalidValue{"invalid_value"};
inline constexpr std::string_view kInvalidZeroSpeedHoldTimeout{"invalid_zero_speed_hold_timeout"};
inline constexpr std::string_view kInvariantViolation{"invariant_violation"};
inline constexpr std::string_view kIoAcquisitionBoundsInvalid{"io_acquisition_bounds_invalid"};
inline constexpr std::string_view kIoAcquisitionDuplicateSignal{"io_acquisition_duplicate_signal"};
inline constexpr std::string_view kIoCatalogBoundsInvalid{"io_catalog_bounds_invalid"};
inline constexpr std::string_view kIoChangedOutsideUnsupported{"io_changed_outside_unsupported"};
inline constexpr std::string_view kIoConditionBoundsInvalid{"io_condition_bounds_invalid"};
inline constexpr std::string_view kIoConditionChildrenInvalid{"io_condition_children_invalid"};
inline constexpr std::string_view kIoConditionComparisonInvalid{"io_condition_comparison_invalid"};
inline constexpr std::string_view kIoConditionDepthExceeded{"io_condition_depth_exceeded"};
inline constexpr std::string_view kIoConditionInputCountMismatch{"io_condition_input_count_mismatch"};
inline constexpr std::string_view kIoConditionInputDeclarationInvalid{"io_condition_input_declaration_invalid"};
inline constexpr std::string_view kIoConditionInputIndexInvalid{"io_condition_input_index_invalid"};
inline constexpr std::string_view kIoConditionInputTypeMismatch{"io_condition_input_type_mismatch"};
inline constexpr std::string_view kIoConditionInputUnknown{"io_condition_input_unknown"};
inline constexpr std::string_view kIoConditionKeyInputInvalid{"io_condition_key_input_invalid"};
inline constexpr std::string_view kIoConditionOperandTypesIncompatible{"io_condition_operand_types_incompatible"};
inline constexpr std::string_view kIoConditionPostorderInvalid{"io_condition_postorder_invalid"};
inline constexpr std::string_view kIoConditionSignalInputInvalid{"io_condition_signal_input_invalid"};
inline constexpr std::string_view kIoConditionStringBoundExceeded{"io_condition_string_bound_exceeded"};
inline constexpr std::string_view kIoConditionUnreachableNode{"io_condition_unreachable_node"};
inline constexpr std::string_view kIoConditionUnusedInput{"io_condition_unused_input"};
inline constexpr std::string_view kIoConditionValueNonfinite{"io_condition_value_nonfinite"};
inline constexpr std::string_view kIoConditionWorkspaceTooSmall{"io_condition_workspace_too_small"};
inline constexpr std::string_view kIoCursorGenerationStale{"io_cursor_generation_stale"};
inline constexpr std::string_view kIoCursorRangeInvalid{"io_cursor_range_invalid"};
inline constexpr std::string_view kIoDeviceSendersGone{"io_device_senders_gone"};
inline constexpr std::string_view kIoDeviceStalled{"io_device_stalled"};
inline constexpr std::string_view kIoGlobalRuleActivationStale{"io_global_rule_activation_stale"};
inline constexpr std::string_view kIoGlobalRuleApplyFenceHeld{"io_global_rule_apply_fence_held"};
inline constexpr std::string_view kIoGlobalRuleCandidateConflict{"io_global_rule_candidate_conflict"};
inline constexpr std::string_view kIoGlobalRuleCandidateContextMismatch{"io_global_rule_candidate_context_mismatch"};
inline constexpr std::string_view kIoGlobalRuleCandidateInvalid{"io_global_rule_candidate_invalid"};
inline constexpr std::string_view kIoGlobalRuleCandidateParentNotHeld{"io_global_rule_candidate_parent_not_held"};
inline constexpr std::string_view kIoGlobalRuleCandidateStale{"io_global_rule_candidate_stale"};
inline constexpr std::string_view kIoGlobalRuleCantWatch{"io_global_rule_cant_watch"};
inline constexpr std::string_view kIoGlobalRuleCatalogInvalid{"io_global_rule_catalog_invalid"};
inline constexpr std::string_view kIoGlobalRuleDefinitionInvalid{"io_global_rule_definition_invalid"};
inline constexpr std::string_view kIoGlobalRuleGroupScopeInvalid{"io_global_rule_group_scope_invalid"};
inline constexpr std::string_view kIoGlobalRuleGroupSubjectInvalid{"io_global_rule_group_subject_invalid"};
inline constexpr std::string_view kIoGlobalRuleKeyUnionInvalid{"io_global_rule_key_union_invalid"};
inline constexpr std::string_view kIoGlobalRuleOwnerIncomplete{"io_global_rule_owner_incomplete"};
inline constexpr std::string_view kIoGlobalRuleParentMismatch{"io_global_rule_parent_mismatch"};
inline constexpr std::string_view kIoGlobalRuleProjectionConflict{"io_global_rule_projection_conflict"};
inline constexpr std::string_view kIoGlobalRuleProjectionException{"io_global_rule_projection_exception"};
inline constexpr std::string_view kIoGlobalRuleResponseEvidenceStale{"io_global_rule_response_evidence_stale"};
inline constexpr std::string_view kIoGlobalRuleResponseMembershipInvalid{"io_global_rule_response_membership_invalid"};
inline constexpr std::string_view kIoGlobalRuleResponseMembershipStale{"io_global_rule_response_membership_stale"};
inline constexpr std::string_view kIoGlobalRuleResponsePlanStale{"io_global_rule_response_plan_stale"};
inline constexpr std::string_view kIoGlobalRuleResponsePolicyStale{"io_global_rule_response_policy_stale"};
inline constexpr std::string_view kIoGlobalRuleResponseStale{"io_global_rule_response_stale"};
inline constexpr std::string_view kIoGlobalRuleRestoreNotExcluded{"io_global_rule_restore_not_excluded"};
inline constexpr std::string_view kIoGlobalRuleSearchExpectationInvalid{"io_global_rule_search_expectation_invalid"};
inline constexpr std::string_view kIoGlobalRuleServiceContextMismatch{"io_global_rule_service_context_mismatch"};
inline constexpr std::string_view kIoGlobalRuleServiceIdentityMismatch{"io_global_rule_service_identity_mismatch"};
inline constexpr std::string_view kIoGlobalRuleServiceMissing{"io_global_rule_service_missing"};
inline constexpr std::string_view kIoGlobalRuleWaitingDefinitionInvalid{"io_global_rule_waiting_definition_invalid"};
inline constexpr std::string_view kIoGlobalRuleWaitingForProgram{"io_global_rule_waiting_for_program"};
inline constexpr std::string_view kIoIngressLossInvalid{"io_ingress_loss_invalid"};
inline constexpr std::string_view kIoInputHasOutputContract{"io_input_has_output_contract"};
inline constexpr std::string_view kIoInputNotMatched{"io_input_not_matched"};
inline constexpr std::string_view kIoInputUnavailable{"io_input_unavailable"};
inline constexpr std::string_view kIoManualWriteMotionExecuting{"io_manual_write_motion_executing"};
inline constexpr std::string_view kIoMockEchoOutputNotFound{"io_mock_echo_output_not_found"};
inline constexpr std::string_view kIoMockInputInvalid{"io_mock_input_invalid"};
inline constexpr std::string_view kIoMockInputRequired{"io_mock_input_required"};
inline constexpr std::string_view kIoOutputAcceptanceUnknown{"io_output_acceptance_unknown"};
inline constexpr std::string_view kIoOutputAliasPredecessorMismatch{"io_output_alias_predecessor_mismatch"};
inline constexpr std::string_view kIoOutputAliasRebindStale{"io_output_alias_rebind_stale"};
inline constexpr std::string_view kIoOutputChangedOutsideUnavailable{"io_output_changed_outside_unavailable"};
inline constexpr std::string_view kIoOutputContractInvalid{"io_output_contract_invalid"};
inline constexpr std::string_view kIoOutputControllerOwned{"io_output_controller_owned"};
inline constexpr std::string_view kIoOutputDriverGenerationStale{"io_output_driver_generation_stale"};
inline constexpr std::string_view kIoOutputDriverRetired{"io_output_driver_retired"};
inline constexpr std::string_view kIoOutputNotSubmitted{"io_output_not_submitted"};
inline constexpr std::string_view kIoOutputProviderMismatch{"io_output_provider_mismatch"};
inline constexpr std::string_view kIoOutputPublicationConflict{"io_output_publication_conflict"};
inline constexpr std::string_view kIoOutputPublicationInvalid{"io_output_publication_invalid"};
inline constexpr std::string_view kIoOutputSourceRejected{"io_output_source_rejected"};
inline constexpr std::string_view kIoOutputWriteFailed{"io_output_write_failed"};
inline constexpr std::string_view kIoOwnerRecoveryInvalid{"io_owner_recovery_invalid"};
inline constexpr std::string_view kIoOwnerRecoveryStale{"io_owner_recovery_stale"};
inline constexpr std::string_view kIoProviderComponentAmbiguous{"io_provider_component_ambiguous"};
inline constexpr std::string_view kIoProviderDeviceConfigurationInvalid{"io_provider_device_configuration_invalid"};
inline constexpr std::string_view kIoProviderDeviceOutputBudgetInvalid{"io_provider_device_output_budget_invalid"};
inline constexpr std::string_view kIoProviderDeviceOutputBudgetMissingOrUnused{"io_provider_device_output_budget_missing_or_unused"};
inline constexpr std::string_view kIoProviderDeviceOutputBudgetUnused{"io_provider_device_output_budget_unused"};
inline constexpr std::string_view kIoProviderDevicePolicyCoverageMismatch{"io_provider_device_policy_coverage_mismatch"};
inline constexpr std::string_view kIoProviderDevicePolicyMissing{"io_provider_device_policy_missing"};
inline constexpr std::string_view kIoProviderDomainInvalid{"io_provider_domain_invalid"};
inline constexpr std::string_view kIoProviderDomainKindInvalid{"io_provider_domain_kind_invalid"};
inline constexpr std::string_view kIoProviderDomainProjectionMismatch{"io_provider_domain_projection_mismatch"};
inline constexpr std::string_view kIoProviderEndpointOwnerMismatch{"io_provider_endpoint_owner_mismatch"};
inline constexpr std::string_view kIoProviderEndpointUnqualified{"io_provider_endpoint_unqualified"};
inline constexpr std::string_view kIoProviderLifecycleCatalogUnqualified{"io_provider_lifecycle_catalog_unqualified"};
inline constexpr std::string_view kIoProviderLifecycleManifestMissing{"io_provider_lifecycle_manifest_missing"};
inline constexpr std::string_view kIoProviderLifecycleUnavailable{"io_provider_lifecycle_unavailable"};
inline constexpr std::string_view kIoProviderManifestAmbiguous{"io_provider_manifest_ambiguous"};
inline constexpr std::string_view kIoProviderManifestOfferMismatch{"io_provider_manifest_offer_mismatch"};
inline constexpr std::string_view kIoProviderOwnershipAmbiguous{"io_provider_ownership_ambiguous"};
inline constexpr std::string_view kIoProviderOwnershipMissing{"io_provider_ownership_missing"};
inline constexpr std::string_view kIoProviderRuntimeMissing{"io_provider_runtime_missing"};
inline constexpr std::string_view kIoProviderRuntimeProfileAmbiguous{"io_provider_runtime_profile_ambiguous"};
inline constexpr std::string_view kIoProviderSignalMembershipInvalid{"io_provider_signal_membership_invalid"};
inline constexpr std::string_view kIoProviderSignalMembershipMissing{"io_provider_signal_membership_missing"};
inline constexpr std::string_view kIoProviderTargetUnqualified{"io_provider_target_unqualified"};
inline constexpr std::string_view kIoProviderTransportUnavailable{"io_provider_transport_unavailable"};
inline constexpr std::string_view kIoReceiverTimestampInvalid{"io_receiver_timestamp_invalid"};
inline constexpr std::string_view kIoReceiverTimestampRegressed{"io_receiver_timestamp_regressed"};
inline constexpr std::string_view kIoResourcePreparationIncomplete{"io_resource_preparation_incomplete"};
inline constexpr std::string_view kIoRosConnectionComponentHasControllerBinding{"io_ros_connection_component_has_controller_binding"};
inline constexpr std::string_view kIoRosOutputSetupFailed{"io_ros_output_setup_failed"};
inline constexpr std::string_view kIoRosOwnerMismatch{"io_ros_owner_mismatch"};
inline constexpr std::string_view kIoRosSubscriptionFailed{"io_ros_subscription_failed"};
inline constexpr std::string_view kIoRuleActivationUnsupported{"io_rule_activation_unsupported"};
inline constexpr std::string_view kIoRuleActiveAtArm{"io_rule_active_at_arm"};
inline constexpr std::string_view kIoRuleArmIdentityMismatch{"io_rule_arm_identity_mismatch"};
inline constexpr std::string_view kIoRuleBaselineUnavailable{"io_rule_baseline_unavailable"};
inline constexpr std::string_view kIoRuleBlackboardKeyMismatch{"io_rule_blackboard_key_mismatch"};
inline constexpr std::string_view kIoRuleEvidenceProcessingNotificationFailed{"io_rule_evidence_processing_notification_failed"};
inline constexpr std::string_view kIoRuleFaultTerminal{"io_rule_fault_terminal"};
inline constexpr std::string_view kIoRuleGenerationStale{"io_rule_generation_stale"};
inline constexpr std::string_view kIoRuleMembershipStale{"io_rule_membership_stale"};
inline constexpr std::string_view kIoRuleNaturalCompletionNotAllowed{"io_rule_natural_completion_not_allowed"};
inline constexpr std::string_view kIoRuleNaturalCompletionProofMissing{"io_rule_natural_completion_proof_missing"};
inline constexpr std::string_view kIoRuleNominalStopNotProved{"io_rule_nominal_stop_not_proved"};
inline constexpr std::string_view kIoRuleOrderingEvidenceMissing{"io_rule_ordering_evidence_missing"};
inline constexpr std::string_view kIoRuleOutcomeInvalid{"io_rule_outcome_invalid"};
inline constexpr std::string_view kIoRuleOutcomeMissing{"io_rule_outcome_missing"};
inline constexpr std::string_view kIoRuleParticipantMissing{"io_rule_participant_missing"};
inline constexpr std::string_view kIoRuleParticipantStateMismatch{"io_rule_participant_state_mismatch"};
inline constexpr std::string_view kIoRulePolicyNotInstalled{"io_rule_policy_not_installed"};
inline constexpr std::string_view kIoRulePolicyScopeMissing{"io_rule_policy_scope_missing"};
inline constexpr std::string_view kIoRulePolicyUnqualified{"io_rule_policy_unqualified"};
inline constexpr std::string_view kIoRulePreparedScopeMismatch{"io_rule_prepared_scope_mismatch"};
inline constexpr std::string_view kIoRulePreparedStopResponseMismatch{"io_rule_prepared_stop_response_mismatch"};
inline constexpr std::string_view kIoRuleRegistrationRetired{"io_rule_registration_retired"};
inline constexpr std::string_view kIoRuleRequestInvalid{"io_rule_request_invalid"};
inline constexpr std::string_view kIoRuleRequestedStopEntryNotProved{"io_rule_requested_stop_entry_not_proved"};
inline constexpr std::string_view kIoRuleRequiredSourceLost{"io_rule_required_source_lost"};
inline constexpr std::string_view kIoRuleRequiredSourcesInvalid{"io_rule_required_sources_invalid"};
inline constexpr std::string_view kIoRuleRequiredSourcesMismatch{"io_rule_required_sources_mismatch"};
inline constexpr std::string_view kIoRuleResponseMembershipInvalid{"io_rule_response_membership_invalid"};
inline constexpr std::string_view kIoRuleResponsePolicyStale{"io_rule_response_policy_stale"};
inline constexpr std::string_view kIoRuleResponseScopeStale{"io_rule_response_scope_stale"};
inline constexpr std::string_view kIoRuleScopeStale{"io_rule_scope_stale"};
inline constexpr std::string_view kIoRuleServiceMissing{"io_rule_service_missing"};
inline constexpr std::string_view kIoRuleServiceMissingOnRetirement{"io_rule_service_missing_on_retirement"};
inline constexpr std::string_view kIoRuleServiceUnavailable{"io_rule_service_unavailable"};
inline constexpr std::string_view kIoRuleServiceUnsupported{"io_rule_service_unsupported"};
inline constexpr std::string_view kIoRuleSourceDisableProgramActive{"io_rule_source_disable_program_active"};
inline constexpr std::string_view kIoRuleSourceDisabled{"io_rule_source_disabled"};
inline constexpr std::string_view kIoRuleSourceInvalid{"io_rule_source_invalid"};
inline constexpr std::string_view kIoRuleSourceUnavailable{"io_rule_source_unavailable"};
inline constexpr std::string_view kIoRuleStateAcquisitionInvalid{"io_rule_state_acquisition_invalid"};
inline constexpr std::string_view kIoRuleStateContextInvalid{"io_rule_state_context_invalid"};
inline constexpr std::string_view kIoRuleStateJournalUnsupported{"io_rule_state_journal_unsupported"};
inline constexpr std::string_view kIoRuleStateRowInvalid{"io_rule_state_row_invalid"};
inline constexpr std::string_view kIoRuleStateRowsNotCanonical{"io_rule_state_rows_not_canonical"};
inline constexpr std::string_view kIoRuleStopDeclarationInvalid{"io_rule_stop_declaration_invalid"};
inline constexpr std::string_view kIoRuleStopEntryBindingMismatch{"io_rule_stop_entry_binding_mismatch"};
inline constexpr std::string_view kIoRuleStopEntryChainInvalid{"io_rule_stop_entry_chain_invalid"};
inline constexpr std::string_view kIoRuleStopEntryInvalid{"io_rule_stop_entry_invalid"};
inline constexpr std::string_view kIoRuleStopEntryNotQualified{"io_rule_stop_entry_not_qualified"};
inline constexpr std::string_view kIoRuleStopEntrySkipsSoftwareFloor{"io_rule_stop_entry_skips_software_floor"};
inline constexpr std::string_view kIoRuleStopEntryTargetUnqualified{"io_rule_stop_entry_target_unqualified"};
inline constexpr std::string_view kIoRuleStopModeInvalid{"io_rule_stop_mode_invalid"};
inline constexpr std::string_view kIoRuleStopModeParametersUnavailable{"io_rule_stop_mode_parameters_unavailable"};
inline constexpr std::string_view kIoRuleStopModelMapMismatch{"io_rule_stop_model_map_mismatch"};
inline constexpr std::string_view kIoRuleStopPlanMismatch{"io_rule_stop_plan_mismatch"};
inline constexpr std::string_view kIoRuleStopProductAmbiguous{"io_rule_stop_product_ambiguous"};
inline constexpr std::string_view kIoRuleStopProductMissing{"io_rule_stop_product_missing"};
inline constexpr std::string_view kIoRuleStopProfileInvalid{"io_rule_stop_profile_invalid"};
inline constexpr std::string_view kIoRuleStopRouteAmbiguous{"io_rule_stop_route_ambiguous"};
inline constexpr std::string_view kIoRuleStopRouteMissing{"io_rule_stop_route_missing"};
inline constexpr std::string_view kIoRuleStopSelectionRequiresLiteral{"io_rule_stop_selection_requires_literal"};
inline constexpr std::string_view kIoRuleStopTargetAmbiguous{"io_rule_stop_target_ambiguous"};
inline constexpr std::string_view kIoRuleStopTargetUnbound{"io_rule_stop_target_unbound"};
inline constexpr std::string_view kIoRuleSuccessThroughBindingMismatch{"io_rule_success_through_binding_mismatch"};
inline constexpr std::string_view kIoRuleSuccessThroughExceeded{"io_rule_success_through_exceeded"};
inline constexpr std::string_view kIoRuleSuccessThroughOutsideSuffix{"io_rule_success_through_outside_suffix"};
inline constexpr std::string_view kIoRuleTeardownRetireFailed{"io_rule_teardown_retire_failed"};
inline constexpr std::string_view kIoRuleTerminalWithoutResponseCertificate{"io_rule_terminal_without_response_certificate"};
inline constexpr std::string_view kIoSampleShapeInvalid{"io_sample_shape_invalid"};
inline constexpr std::string_view kIoSequenceExhausted{"io_sequence_exhausted"};
inline constexpr std::string_view kIoSignalCatalogStale{"io_signal_catalog_stale"};
inline constexpr std::string_view kIoSignalChangedOutsideUnavailable{"io_signal_changed_outside_unavailable"};
inline constexpr std::string_view kIoSignalConfigurationInvalid{"io_signal_configuration_invalid"};
inline constexpr std::string_view kIoSignalContractUnsupported{"io_signal_contract_unsupported"};
inline constexpr std::string_view kIoSignalDescriptorInvalid{"io_signal_descriptor_invalid"};
inline constexpr std::string_view kIoSignalDescriptorStale{"io_signal_descriptor_stale"};
inline constexpr std::string_view kIoSignalDirectionMismatch{"io_signal_direction_mismatch"};
inline constexpr std::string_view kIoSignalFreshnessUnsupported{"io_signal_freshness_unsupported"};
inline constexpr std::string_view kIoSignalIdentityInvalid{"io_signal_identity_invalid"};
inline constexpr std::string_view kIoSignalLivenessFreshnessMismatch{"io_signal_liveness_freshness_mismatch"};
inline constexpr std::string_view kIoSignalLivenessUnproven{"io_signal_liveness_unproven"};
inline constexpr std::string_view kIoSignalLivenessUnsupported{"io_signal_liveness_unsupported"};
inline constexpr std::string_view kIoSignalOwnerMismatch{"io_signal_owner_mismatch"};
inline constexpr std::string_view kIoSignalProviderAddressInvalid{"io_signal_provider_address_invalid"};
inline constexpr std::string_view kIoSignalProviderSelectorInvalid{"io_signal_provider_selector_invalid"};
inline constexpr std::string_view kIoSignalProviderTargetMismatch{"io_signal_provider_target_mismatch"};
inline constexpr std::string_view kIoSignalProviderUnsupported{"io_signal_provider_unsupported"};
inline constexpr std::string_view kIoSignalPublicationUnconfirmed{"io_signal_publication_unconfirmed"};
inline constexpr std::string_view kIoSignalServiceContextStale{"io_signal_service_context_stale"};
inline constexpr std::string_view kIoSignalServiceGlobalCatalogActive{"io_signal_service_global_catalog_active"};
inline constexpr std::string_view kIoSignalServiceProgramActive{"io_signal_service_program_active"};
inline constexpr std::string_view kIoSignalServiceRulesActive{"io_signal_service_rules_active"};
inline constexpr std::string_view kIoSignalServiceUnavailable{"io_signal_service_unavailable"};
inline constexpr std::string_view kIoSignalSourceMismatch{"io_signal_source_mismatch"};
inline constexpr std::string_view kIoSignalTransitionUnsupported{"io_signal_transition_unsupported"};
inline constexpr std::string_view kIoSignalTypeMismatch{"io_signal_type_mismatch"};
inline constexpr std::string_view kIoSignalUnbound{"io_signal_unbound"};
inline constexpr std::string_view kIoSignalUnknown{"io_signal_unknown"};
inline constexpr std::string_view kIoSnapshotBoundsInvalid{"io_snapshot_bounds_invalid"};
inline constexpr std::string_view kIoSourceAvailabilitySequenceStale{"io_source_availability_sequence_stale"};
inline constexpr std::string_view kIoSourceBoundExceeded{"io_source_bound_exceeded"};
inline constexpr std::string_view kIoSourceErrorInvalid{"io_source_error_invalid"};
inline constexpr std::string_view kIoSourceIncarnationInvalid{"io_source_incarnation_invalid"};
inline constexpr std::string_view kIoSourceIncarnationStale{"io_source_incarnation_stale"};
inline constexpr std::string_view kIoSourceInstallPredecessorStale{"io_source_install_predecessor_stale"};
inline constexpr std::string_view kIoSourceKindMismatch{"io_source_kind_mismatch"};
inline constexpr std::string_view kIoSourceNotInstalled{"io_source_not_installed"};
inline constexpr std::string_view kIoSourceRecordBoundInvalid{"io_source_record_bound_invalid"};
inline constexpr std::string_view kIoSourceSequenceStale{"io_source_sequence_stale"};
inline constexpr std::string_view kIoSourceUnavailable{"io_source_unavailable"};
inline constexpr std::string_view kIoSourceUnknown{"io_source_unknown"};
inline constexpr std::string_view kIoSyntheticSourceCapabilityInvalid{"io_synthetic_source_capability_invalid"};
inline constexpr std::string_view kIoSyntheticSourceCapabilityUnknown{"io_synthetic_source_capability_unknown"};
inline constexpr std::string_view kIoSystemSignalConflict{"io_system_signal_conflict"};
inline constexpr std::string_view kIoWaitTimeout{"io_wait_timeout"};
inline constexpr std::string_view kIoWatchBoundExceeded{"io_watch_bound_exceeded"};
inline constexpr std::string_view kIoWatchConditionUnsupported{"io_watch_condition_unsupported"};
inline constexpr std::string_view kIoWatchGenerationStale{"io_watch_generation_stale"};
inline constexpr std::string_view kIoWatchNodeUnsupported{"io_watch_node_unsupported"};
inline constexpr std::string_view kIoWatchReleased{"io_watch_released"};
inline constexpr std::string_view kIoWatchRunRetired{"io_watch_run_retired"};
inline constexpr std::string_view kIoWatchScopeCapacityExhausted{"io_watch_scope_capacity_exhausted"};
inline constexpr std::string_view kIoWatchScopeInvalid{"io_watch_scope_invalid"};
inline constexpr std::string_view kIoWatchScopeReleaseUnsupported{"io_watch_scope_release_unsupported"};
inline constexpr std::string_view kIoWatchScopeReleased{"io_watch_scope_released"};
inline constexpr std::string_view kIoWatchScopeStale{"io_watch_scope_stale"};
inline constexpr std::string_view kIsaacProfileDegraded{"isaac_profile_degraded"};
inline constexpr std::string_view kIsaacReadinessTimeout{"isaac_readiness_timeout"};
inline constexpr std::string_view kIsaacReadinessUnavailable{"isaac_readiness_unavailable"};
inline constexpr std::string_view kIsaacStartFailed{"isaac_start_failed"};
inline constexpr std::string_view kJointGoalSourceJointUnresolved{"joint_goal_source_joint_unresolved"};
inline constexpr std::string_view kJointLimitsUnavailable{"joint_limits_unavailable"};
inline constexpr std::string_view kJointSetIncomplete{"joint_set_incomplete"};
inline constexpr std::string_view kJointTargetDuplicateJoint{"joint_target_duplicate_joint"};
inline constexpr std::string_view kJointTargetEmpty{"joint_target_empty"};
inline constexpr std::string_view kJointTargetEmptyJoint{"joint_target_empty_joint"};
inline constexpr std::string_view kJointTargetShapeMismatch{"joint_target_shape_mismatch"};
inline constexpr std::string_view kJointTargetValueNotFinite{"joint_target_value_not_finite"};
inline constexpr std::string_view kJointTopicMismatch{"joint_topic_mismatch"};
inline constexpr std::string_view kJournaldUnavailable{"journald_unavailable"};
inline constexpr std::string_view kJsonParse{"json_parse"};
inline constexpr std::string_view kKernelApplyFenceRequestFailed{"kernel_apply_fence_request_failed"};
inline constexpr std::string_view kKernelOwnerUnavailable{"kernel_owner_unavailable"};
inline constexpr std::string_view kKeyDeclarationChanged{"key_declaration_changed"};
inline constexpr std::string_view kKeyNotDeclaredPersistent{"key_not_declared_persistent"};
inline constexpr std::string_view kKinematicActiveConfigurationAmbiguous{"kinematic_active_configuration_ambiguous"};
inline constexpr std::string_view kKinematicActiveConfigurationScopeMismatch{"kinematic_active_configuration_scope_mismatch"};
inline constexpr std::string_view kKinematicCollapsedSourceConflict{"kinematic_collapsed_source_conflict"};
inline constexpr std::string_view kKinematicCoordinateAmbiguous{"kinematic_coordinate_ambiguous"};
inline constexpr std::string_view kKinematicCoordinateKindUnsupported{"kinematic_coordinate_kind_unsupported"};
inline constexpr std::string_view kKinematicCoordinateMissing{"kinematic_coordinate_missing"};
inline constexpr std::string_view kKinematicCoordinateProjectionNonfinite{"kinematic_coordinate_projection_nonfinite"};
inline constexpr std::string_view kKinematicCoordinateSourceAmbiguous{"kinematic_coordinate_source_ambiguous"};
inline constexpr std::string_view kKinematicCoordinateStateMissing{"kinematic_coordinate_state_missing"};
inline constexpr std::string_view kKinematicCoordinateUnitMismatch{"kinematic_coordinate_unit_mismatch"};
inline constexpr std::string_view kKinematicDependencyDomainConflict{"kinematic_dependency_domain_conflict"};
inline constexpr std::string_view kKinematicDependencyInvalid{"kinematic_dependency_invalid"};
inline constexpr std::string_view kKinematicDependencyShapeInvalid{"kinematic_dependency_shape_invalid"};
inline constexpr std::string_view kKinematicDynamicPassiveModelUnavailable{"kinematic_dynamic_passive_model_unavailable"};
inline constexpr std::string_view kKinematicEvaluationTimeInvalid{"kinematic_evaluation_time_invalid"};
inline constexpr std::string_view kKinematicJointIdentityInvalid{"kinematic_joint_identity_invalid"};
inline constexpr std::string_view kKinematicModelCoordinateDuplicate{"kinematic_model_coordinate_duplicate"};
inline constexpr std::string_view kKinematicPathDisconnected{"kinematic_path_disconnected"};
inline constexpr std::string_view kKinematicPathNotCellRooted{"kinematic_path_not_cell_rooted"};
inline constexpr std::string_view kKinematicPathWrongTerminal{"kinematic_path_wrong_terminal"};
inline constexpr std::string_view kKinematicQueryIdentityInvalid{"kinematic_query_identity_invalid"};
inline constexpr std::string_view kKinematicResourceScopeMismatch{"kinematic_resource_scope_mismatch"};
inline constexpr std::string_view kKinematicSourceBindingInvalid{"kinematic_source_binding_invalid"};
inline constexpr std::string_view kKinematicSourceNotRequiredByPath{"kinematic_source_not_required_by_path"};
inline constexpr std::string_view kKinematicSourceProjectionInvalid{"kinematic_source_projection_invalid"};
inline constexpr std::string_view kKinematicStatePublicationMismatch{"kinematic_state_publication_mismatch"};
inline constexpr std::string_view kKinematicStateResourceMissing{"kinematic_state_resource_missing"};
inline constexpr std::string_view kKinematicStateSourceAmbiguous{"kinematic_state_source_ambiguous"};
inline constexpr std::string_view kKinematicStateSourceUnavailable{"kinematic_state_source_unavailable"};
inline constexpr std::string_view kKinematicStateViewShapeMismatch{"kinematic_state_view_shape_mismatch"};
inline constexpr std::string_view kKinematicViewIdentityInvalid{"kinematic_view_identity_invalid"};
inline constexpr std::string_view kLaneGuardMotionNotAdmitted{"lane_guard_motion_not_admitted"};
inline constexpr std::string_view kLateCancelExecutionIdentityMissing{"late_cancel_execution_identity_missing"};
inline constexpr std::string_view kLateCancelExecutionUnmapped{"late_cancel_execution_unmapped"};
inline constexpr std::string_view kLateCancelJournalUnavailable{"late_cancel_journal_unavailable"};
inline constexpr std::string_view kLateCancelKernelUnavailable{"late_cancel_kernel_unavailable"};
inline constexpr std::string_view kLateCancelOperationTerminal{"late_cancel_operation_terminal"};
inline constexpr std::string_view kLateCancelOutcomeUnknown{"late_cancel_outcome_unknown"};
inline constexpr std::string_view kLateCancelOwnerChanged{"late_cancel_owner_changed"};
inline constexpr std::string_view kLateCancelOwnerUnavailable{"late_cancel_owner_unavailable"};
inline constexpr std::string_view kLateCancelParticipantTerminal{"late_cancel_participant_terminal"};
inline constexpr std::string_view kLateCancelProjectionPending{"late_cancel_projection_pending"};
inline constexpr std::string_view kLateCancelSessionUnavailable{"late_cancel_session_unavailable"};
inline constexpr std::string_view kLateControlCycle{"late_control_cycle"};
inline constexpr std::string_view kLateGripperCancelOutcomeUnknown{"late_gripper_cancel_outcome_unknown"};
inline constexpr std::string_view kLegacyAngularProjectionUnitMismatch{"legacy_angular_projection_unit_mismatch"};
inline constexpr std::string_view kLegacyInterruptPolicyRuntimeUnsupported{"legacy_interrupt_policy_runtime_unsupported"};
inline constexpr std::string_view kLifecycleHealthUnavailable{"lifecycle_health_unavailable"};
inline constexpr std::string_view kLiveSceneSnapshotUnavailable{"live_scene_snapshot_unavailable"};
inline constexpr std::string_view kLogicNodeBindingUnavailable{"logic_node_binding_unavailable"};
inline constexpr std::string_view kLogicalSceneSourceAbsent{"logical_scene_source_absent"};
inline constexpr std::string_view kLogicalSceneSourceInvalid{"logical_scene_source_invalid"};
inline constexpr std::string_view kLookaheadCursorPrecedesTrajectoryAnchor{"lookahead_cursor_precedes_trajectory_anchor"};
inline constexpr std::string_view kLookaheadSampleOutsideTrajectory{"lookahead_sample_outside_trajectory"};
inline constexpr std::string_view kLookaheadSampleTimesInvalid{"lookahead_sample_times_invalid"};
inline constexpr std::string_view kLookaheadSelectionInvalidArguments{"lookahead_selection_invalid_arguments"};
inline constexpr std::string_view kLookaheadTrajectoryMalformed{"lookahead_trajectory_malformed"};
inline constexpr std::string_view kLookaheadTrajectorySampleFailed{"lookahead_trajectory_sample_failed"};
inline constexpr std::string_view kMalformedStopIngressInvalid{"malformed_stop_ingress_invalid"};
inline constexpr std::string_view kManagerApplyAcceptanceInvalid{"manager_apply_acceptance_invalid"};
inline constexpr std::string_view kManagerApplyFailed{"manager_apply_failed"};
inline constexpr std::string_view kManagerApplyFailure{"manager_apply_failure"};
inline constexpr std::string_view kManagerApplyRejected{"manager_apply_rejected"};
inline constexpr std::string_view kManagerApplyStatusInvalid{"manager_apply_status_invalid"};
inline constexpr std::string_view kManagerApplySubmissionUncertain{"manager_apply_submission_uncertain"};
inline constexpr std::string_view kManagerApplyUnavailable{"manager_apply_unavailable"};
inline constexpr std::string_view kManagerApplyUnknownEffect{"manager_apply_unknown_effect"};
inline constexpr std::string_view kManagerCandidateIntentInvalid{"manager_candidate_intent_invalid"};
inline constexpr std::string_view kManagerCommandInvalid{"manager_command_invalid"};
inline constexpr std::string_view kManagerCommandOversized{"manager_command_oversized"};
inline constexpr std::string_view kManagerCommandRejected{"manager_command_rejected"};
inline constexpr std::string_view kManagerCommandResponseIdentityMismatch{"manager_command_response_identity_mismatch"};
inline constexpr std::string_view kManagerCommandResponseInvalid{"manager_command_response_invalid"};
inline constexpr std::string_view kManagerCommandResponseOversized{"manager_command_response_oversized"};
inline constexpr std::string_view kManagerCommandTransportFailure{"manager_command_transport_failure"};
inline constexpr std::string_view kManagerCommandUnavailable{"manager_command_unavailable"};
inline constexpr std::string_view kManagerConnectionLost{"manager_connection_lost"};
inline constexpr std::string_view kManagerLivenessNotCurrent{"manager_liveness_not_current"};
inline constexpr std::string_view kManagerLivenessObservationInvalid{"manager_liveness_observation_invalid"};
inline constexpr std::string_view kManagerLivenessPacketRefused{"manager_liveness_packet_refused"};
inline constexpr std::string_view kManagerLivenessReceiverForeign{"manager_liveness_receiver_foreign"};
inline constexpr std::string_view kManagerLivenessReconciliationSuperseded{"manager_liveness_reconciliation_superseded"};
inline constexpr std::string_view kManagerLivenessRequiredSetInvalid{"manager_liveness_required_set_invalid"};
inline constexpr std::string_view kManagerLivenessSetNotConfigured{"manager_liveness_set_not_configured"};
inline constexpr std::string_view kManagerLivenessStatusNotStrict{"manager_liveness_status_not_strict"};
inline constexpr std::string_view kManagerPlannedStopOverrun{"manager_planned_stop_overrun"};
inline constexpr std::string_view kManagerProjectionUnavailable{"manager_projection_unavailable"};
inline constexpr std::string_view kManagerRunFolderHoldsPreviousRun{"manager_run_folder_holds_previous_run"};
inline constexpr std::string_view kManagerRuntimeUnavailable{"manager_runtime_unavailable"};
inline constexpr std::string_view kManagerSceneRuntimeRequestInvalid{"manager_scene_runtime_request_invalid"};
inline constexpr std::string_view kManagerSceneRuntimeResponseIdentityMismatch{"manager_scene_runtime_response_identity_mismatch"};
inline constexpr std::string_view kManagerSceneRuntimeResponseInvalid{"manager_scene_runtime_response_invalid"};
inline constexpr std::string_view kManagerSceneRuntimeUnavailable{"manager_scene_runtime_unavailable"};
inline constexpr std::string_view kManagerSourceAbsent{"manager_source_absent"};
inline constexpr std::string_view kManagerSourceInvalid{"manager_source_invalid"};
inline constexpr std::string_view kManagerSourceUnavailable{"manager_source_unavailable"};
inline constexpr std::string_view kManagerStateMarkerIntegrityError{"manager_state_marker_integrity_error"};
inline constexpr std::string_view kManagerStatusSectionOversized{"manager_status_section_oversized"};
inline constexpr std::string_view kManagerStatusStreamInvalid{"manager_status_stream_invalid"};
inline constexpr std::string_view kManagerStatusSubscribersFull{"manager_status_subscribers_full"};
inline constexpr std::string_view kManagerStatusUnavailable{"manager_status_unavailable"};
inline constexpr std::string_view kManagerUnavailable{"manager_unavailable"};
inline constexpr std::string_view kManifestOfferLimitExceeded{"manifest_offer_limit_exceeded"};
inline constexpr std::string_view kManifestSetContentNotCanonical{"manifest_set_content_not_canonical"};
inline constexpr std::string_view kManifestSetDigestMismatch{"manifest_set_digest_mismatch"};
inline constexpr std::string_view kManifestSetEncodingFailed{"manifest_set_encoding_failed"};
inline constexpr std::string_view kManifestSetNotLocallyValid{"manifest_set_not_locally_valid"};
inline constexpr std::string_view kManifestSetOffersNotLocallyValid{"manifest_set_offers_not_locally_valid"};
inline constexpr std::string_view kManualHandoverCaptureUnavailable{"manual_handover_capture_unavailable"};
inline constexpr std::string_view kManualHandoverClaimConflict{"manual_handover_claim_conflict"};
inline constexpr std::string_view kManualHandoverCleanupIncomplete{"manual_handover_cleanup_incomplete"};
inline constexpr std::string_view kManualHandoverContextInvalid{"manual_handover_context_invalid"};
inline constexpr std::string_view kManualHandoverEvidenceInvalid{"manual_handover_evidence_invalid"};
inline constexpr std::string_view kManualHandoverIntentInvalid{"manual_handover_intent_invalid"};
inline constexpr std::string_view kManualHandoverParentNotCurrent{"manual_handover_parent_not_current"};
inline constexpr std::string_view kManualHandoverProducerNotHeld{"manual_handover_producer_not_held"};
inline constexpr std::string_view kManualHandoverProgramHalted{"manual_handover_program_halted"};
inline constexpr std::string_view kManualHandoverQueryUnavailable{"manual_handover_query_unavailable"};
inline constexpr std::string_view kManualHandoverRequired{"manual_handover_required"};
inline constexpr std::string_view kManualHandoverScopeStale{"manual_handover_scope_stale"};
inline constexpr std::string_view kManualHandoverStopUnsettled{"manual_handover_stop_unsettled"};
inline constexpr std::string_view kManualHandoverTargetUnresolved{"manual_handover_target_unresolved"};
inline constexpr std::string_view kManualMoveDiskCannotKeepRecords{"manual_move_disk_cannot_keep_records"};
inline constexpr std::string_view kManualOfferValidatorRequired{"manual_offer_validator_required"};
inline constexpr std::string_view kManualOperationClaimRequiresExecute{"manual_operation_claim_requires_execute"};
inline constexpr std::string_view kManualOperationClaimStale{"manual_operation_claim_stale"};
inline constexpr std::string_view kManualOperationInProgress{"manual_operation_in_progress"};
inline constexpr std::string_view kManualOperationNotCleanTerminal{"manual_operation_not_clean_terminal"};
inline constexpr std::string_view kManualOperationScopeStale{"manual_operation_scope_stale"};
inline constexpr std::string_view kManualOperationSettlementNotProven{"manual_operation_settlement_not_proven"};
inline constexpr std::string_view kManualRecoveryFailure{"manual_recovery_failure"};
inline constexpr std::string_view kMeasuredControlPathMissing{"measured_control_path_missing"};
inline constexpr std::string_view kMeasuredFreshnessBudgetRequired{"measured_freshness_budget_required"};
inline constexpr std::string_view kMeasuredGeometryCoordinatesMissing{"measured_geometry_coordinates_missing"};
inline constexpr std::string_view kMeasuredKernelMissing{"measured_kernel_missing"};
inline constexpr std::string_view kMeasuredLaneSourceUnqualified{"measured_lane_source_unqualified"};
inline constexpr std::string_view kMeasuredPreparedScopeMismatch{"measured_prepared_scope_mismatch"};
inline constexpr std::string_view kMeasuredPreparedSourcesMissing{"measured_prepared_sources_missing"};
inline constexpr std::string_view kMeasuredPreparerMissing{"measured_preparer_missing"};
inline constexpr std::string_view kMeasuredSourceAssociationChanged{"measured_source_association_changed"};
inline constexpr std::string_view kMeasuredSourceCoordinateMappingInvalid{"measured_source_coordinate_mapping_invalid"};
inline constexpr std::string_view kMeasuredSourceDescriptorInvalid{"measured_source_descriptor_invalid"};
inline constexpr std::string_view kMeasuredSourceIdentityMismatch{"measured_source_identity_mismatch"};
inline constexpr std::string_view kMeasuredSourceMissing{"measured_source_missing"};
inline constexpr std::string_view kMeasuredSourcePreparationFailed{"measured_source_preparation_failed"};
inline constexpr std::string_view kMeasuredSourceReadFailed{"measured_source_read_failed"};
inline constexpr std::string_view kMeasuredSourceRouteIdentityMismatch{"measured_source_route_identity_mismatch"};
inline constexpr std::string_view kMeasuredSourceUnavailable{"measured_source_unavailable"};
inline constexpr std::string_view kMeasuredSourceViewGeometryMismatch{"measured_source_view_geometry_mismatch"};
inline constexpr std::string_view kMeasuredSourceViewInvalid{"measured_source_view_invalid"};
inline constexpr std::string_view kMeasuredStateCandidateOwnerMismatch{"measured_state_candidate_owner_mismatch"};
inline constexpr std::string_view kMeasuredStateLaneUnavailable{"measured_state_lane_unavailable"};
inline constexpr std::string_view kMeasuredStateLaneUnqualified{"measured_state_lane_unqualified"};
inline constexpr std::string_view kMeasuredStateOwnerMismatch{"measured_state_owner_mismatch"};
inline constexpr std::string_view kMeasuredStatePhysicalSourceMismatch{"measured_state_physical_source_mismatch"};
inline constexpr std::string_view kMeshDepthVertexCapReached{"mesh_depth_vertex_cap_reached"};
inline constexpr std::string_view kMeshNotClosed{"mesh_not_closed"};
inline constexpr std::string_view kMismatchedExecutionId{"mismatched_execution_id"};
inline constexpr std::string_view kMissingCollisionWorldSnapshotPublisher{"missing_collision_world_snapshot_publisher"};
inline constexpr std::string_view kMissingCommandCursor{"missing_command_cursor"};
inline constexpr std::string_view kMissingContactReleaseClearance{"missing_contact_release_clearance"};
inline constexpr std::string_view kMissingEntity{"missing_entity"};
inline constexpr std::string_view kMissingErrorOnFailed{"missing_error_on_failed"};
inline constexpr std::string_view kMissingErrorOnIntervention{"missing_error_on_intervention"};
inline constexpr std::string_view kMissingGraspContactClearance{"missing_grasp_contact_clearance"};
inline constexpr std::string_view kMissingJointDecelerationLimit{"missing_joint_deceleration_limit"};
inline constexpr std::string_view kMissingPerJointLimit{"missing_per_joint_limit"};
inline constexpr std::string_view kMissingPerJointMaxDeceleration{"missing_per_joint_max_deceleration"};
inline constexpr std::string_view kMissingReference{"missing_reference"};
inline constexpr std::string_view kMissingRuntimeCollisionQueryEngine{"missing_runtime_collision_query_engine"};
inline constexpr std::string_view kMissingSignedClearance{"missing_signed_clearance"};
inline constexpr std::string_view kMissingValue{"missing_value"};
inline constexpr std::string_view kMockOutputAliasInvalid{"mock_output_alias_invalid"};
inline constexpr std::string_view kMockOutputConfigurationInvalid{"mock_output_configuration_invalid"};
inline constexpr std::string_view kMockOutputGenerationMismatch{"mock_output_generation_mismatch"};
inline constexpr std::string_view kMockResetJtcActivationUnobserved{"mock_reset_jtc_activation_unobserved"};
inline constexpr std::string_view kMockResetPhaseFailed{"mock_reset_phase_failed"};
inline constexpr std::string_view kMockResetPositionCancelled{"mock_reset_position_cancelled"};
inline constexpr std::string_view kMockResetPositionPending{"mock_reset_position_pending"};
inline constexpr std::string_view kMockResetPositionUnavailable{"mock_reset_position_unavailable"};
inline constexpr std::string_view kMockResetPublishUnknown{"mock_reset_publish_unknown"};
inline constexpr std::string_view kMockResetRotationUnknown{"mock_reset_rotation_unknown"};
inline constexpr std::string_view kMockResetStepTimeout{"mock_reset_step_timeout"};
inline constexpr std::string_view kMockResetSuccessorMismatch{"mock_reset_successor_mismatch"};
inline constexpr std::string_view kMockResetSwitchUnknown{"mock_reset_switch_unknown"};
inline constexpr std::string_view kMockResetTargetBindingInvalid{"mock_reset_target_binding_invalid"};
inline constexpr std::string_view kMockResetWriterActivationUnobserved{"mock_reset_writer_activation_unobserved"};
inline constexpr std::string_view kMockResetWriterEndpointUnavailable{"mock_reset_writer_endpoint_unavailable"};
inline constexpr std::string_view kMockRunPauseUnknown{"mock_run_pause_unknown"};
inline constexpr std::string_view kMockSimulationEnded{"mock_simulation_ended"};
inline constexpr std::string_view kMockSimulationIncomplete{"mock_simulation_incomplete"};
inline constexpr std::string_view kMockSimulationInvalid{"mock_simulation_invalid"};
inline constexpr std::string_view kMockSimulationNodeMismatch{"mock_simulation_node_mismatch"};
inline constexpr std::string_view kMockSimulationNodeUnknown{"mock_simulation_node_unknown"};
inline constexpr std::string_view kMockSimulationRefused{"mock_simulation_refused"};
inline constexpr std::string_view kMockSimulationResumeNotApplied{"mock_simulation_resume_not_applied"};
inline constexpr std::string_view kMockSimulationRunContextRequired{"mock_simulation_run_context_required"};
inline constexpr std::string_view kMockSimulationScopeStale{"mock_simulation_scope_stale"};
inline constexpr std::string_view kMockSimulationStale{"mock_simulation_stale"};
inline constexpr std::string_view kMockSimulationStartFailed{"mock_simulation_start_failed"};
inline constexpr std::string_view kMockSimulationUnsupported{"mock_simulation_unsupported"};
inline constexpr std::string_view kModelAssetPayloadInvalid{"model_asset_payload_invalid"};
inline constexpr std::string_view kModelAuditCommitFailed{"model_audit_commit_failed"};
inline constexpr std::string_view kModelAuditIdentityConflict{"model_audit_identity_conflict"};
inline constexpr std::string_view kModelAuditIdentityMissing{"model_audit_identity_missing"};
inline constexpr std::string_view kModelAuditOutcomeInvalid{"model_audit_outcome_invalid"};
inline constexpr std::string_view kModelAuditRecordInvalid{"model_audit_record_invalid"};
inline constexpr std::string_view kModelBindingsInvalid{"model_bindings_invalid"};
inline constexpr std::string_view kModelConfidenceBelowThreshold{"model_confidence_below_threshold"};
inline constexpr std::string_view kModelContractUnavailable{"model_contract_unavailable"};
inline constexpr std::string_view kModelNodeUnavailable{"model_node_unavailable"};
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
inline constexpr std::string_view kMotionControlledStopContractInvalid{"motion_controlled_stop_contract_invalid"};
inline constexpr std::string_view kMotionControlledStopDecelerationInvalid{"motion_controlled_stop_deceleration_invalid"};
inline constexpr std::string_view kMotionControlledStopDurationInvalid{"motion_controlled_stop_duration_invalid"};
inline constexpr std::string_view kMotionControlledStopJerkActivationRequired{"motion_controlled_stop_jerk_activation_required"};
inline constexpr std::string_view kMotionControlledStopJerkLimitInvalid{"motion_controlled_stop_jerk_limit_invalid"};
inline constexpr std::string_view kMotionControlledStopJointProjectionInvalid{"motion_controlled_stop_joint_projection_invalid"};
inline constexpr std::string_view kMotionControlledStopJointProjectionMismatch{"motion_controlled_stop_joint_projection_mismatch"};
inline constexpr std::string_view kMotionControlledStopMaxStopTimeInvalid{"motion_controlled_stop_max_stop_time_invalid"};
inline constexpr std::string_view kMotionControlledStopModeInvalid{"motion_controlled_stop_mode_invalid"};
inline constexpr std::string_view kMotionControlledStopNaturalCompletionInvalid{"motion_controlled_stop_natural_completion_invalid"};
inline constexpr std::string_view kMotionControlledStopParametersInvalid{"motion_controlled_stop_parameters_invalid"};
inline constexpr std::string_view kMotionControlledStopProfileIdInvalid{"motion_controlled_stop_profile_id_invalid"};
inline constexpr std::string_view kMotionControlledStopProfileInvalid{"motion_controlled_stop_profile_invalid"};
inline constexpr std::string_view kMotionControlledStopProfileMissing{"motion_controlled_stop_profile_missing"};
inline constexpr std::string_view kMotionControlledStopProjectionInvalid{"motion_controlled_stop_projection_invalid"};
inline constexpr std::string_view kMotionControlledStopResourceBindingInvalid{"motion_controlled_stop_resource_binding_invalid"};
inline constexpr std::string_view kMotionControlledStopResourceLimitInvalid{"motion_controlled_stop_resource_limit_invalid"};
inline constexpr std::string_view kMotionControlledStopResourceScopeInvalid{"motion_controlled_stop_resource_scope_invalid"};
inline constexpr std::string_view kMotionControlledStopSettleLimitInvalid{"motion_controlled_stop_settle_limit_invalid"};
inline constexpr std::string_view kMotionControlledStopSubstitutionInvalid{"motion_controlled_stop_substitution_invalid"};
inline constexpr std::string_view kMotionDynamicsLimitInvalid{"motion_dynamics_limit_invalid"};
inline constexpr std::string_view kMotionDynamicsSourceJointUnresolved{"motion_dynamics_source_joint_unresolved"};
inline constexpr std::string_view kMotionEndpointNotMounted{"motion_endpoint_not_mounted"};
inline constexpr std::string_view kMotionFrameRoleUnresolved{"motion_frame_role_unresolved"};
inline constexpr std::string_view kMotionGroupStopFailed{"motion_group_stop_failed"};
inline constexpr std::string_view kMotionIdentityEmpty{"motion_identity_empty"};
inline constexpr std::string_view kMotionInterruptActionNotAdmitted{"motion_interrupt_action_not_admitted"};
inline constexpr std::string_view kMotionInterruptArmFailed{"motion_interrupt_arm_failed"};
inline constexpr std::string_view kMotionInterruptBackendConfirmationRequired{"motion_interrupt_backend_confirmation_required"};
inline constexpr std::string_view kMotionInterruptBackendStopFailed{"motion_interrupt_backend_stop_failed"};
inline constexpr std::string_view kMotionInterruptContainingStageUnproven{"motion_interrupt_containing_stage_unproven"};
inline constexpr std::string_view kMotionInterruptMaskNotAdmitted{"motion_interrupt_mask_not_admitted"};
inline constexpr std::string_view kMotionInterruptModeNotAdmitted{"motion_interrupt_mode_not_admitted"};
inline constexpr std::string_view kMotionInterruptOperationRetained{"motion_interrupt_operation_retained"};
inline constexpr std::string_view kMotionInterruptPolicyNotAdmitted{"motion_interrupt_policy_not_admitted"};
inline constexpr std::string_view kMotionInterruptResultInvalid{"motion_interrupt_result_invalid"};
inline constexpr std::string_view kMotionInterruptResultMissing{"motion_interrupt_result_missing"};
inline constexpr std::string_view kMotionInterruptScopeInvalid{"motion_interrupt_scope_invalid"};
inline constexpr std::string_view kMotionInterruptScopeNotAdmitted{"motion_interrupt_scope_not_admitted"};
inline constexpr std::string_view kMotionInterruptSignalTrip{"motion_interrupt_signal_trip"};
inline constexpr std::string_view kMotionInterruptSourceActiveAtArm{"motion_interrupt_source_active_at_arm"};
inline constexpr std::string_view kMotionInterruptStopDecelerationCoverageMismatch{"motion_interrupt_stop_deceleration_coverage_mismatch"};
inline constexpr std::string_view kMotionInterruptStopDecelerationLimitInvalid{"motion_interrupt_stop_deceleration_limit_invalid"};
inline constexpr std::string_view kMotionInterruptStopDefaultCoverageMismatch{"motion_interrupt_stop_default_coverage_mismatch"};
inline constexpr std::string_view kMotionInterruptStopDefaultLimitInvalid{"motion_interrupt_stop_default_limit_invalid"};
inline constexpr std::string_view kMotionInterruptStopFailed{"motion_interrupt_stop_failed"};
inline constexpr std::string_view kMotionInterruptStopProfileDiagnosticsInvalid{"motion_interrupt_stop_profile_diagnostics_invalid"};
inline constexpr std::string_view kMotionInterruptStopProfileIdInvalid{"motion_interrupt_stop_profile_id_invalid"};
inline constexpr std::string_view kMotionInterruptStopProfileInvalid{"motion_interrupt_stop_profile_invalid"};
inline constexpr std::string_view kMotionInterruptStopProfileResourceScopeInvalid{"motion_interrupt_stop_profile_resource_scope_invalid"};
inline constexpr std::string_view kMotionInterruptStopResourceBindingInvalid{"motion_interrupt_stop_resource_binding_invalid"};
inline constexpr std::string_view kMotionInterruptStopResponseNotAdmitted{"motion_interrupt_stop_response_not_admitted"};
inline constexpr std::string_view kMotionInterruptStopSettleOverrideInvalid{"motion_interrupt_stop_settle_override_invalid"};
inline constexpr std::string_view kMotionInterruptStopSettleOverrideUnknownJoint{"motion_interrupt_stop_settle_override_unknown_joint"};
inline constexpr std::string_view kMotionInterruptStopStateInvalid{"motion_interrupt_stop_state_invalid"};
inline constexpr std::string_view kMotionModelGroupCardinalityInvalid{"motion_model_group_cardinality_invalid"};
inline constexpr std::string_view kMotionNestedValueInvalid{"motion_nested_value_invalid"};
inline constexpr std::string_view kMotionNoSignalTripMappedFailure{"motion_no_signal_trip_mapped_failure"};
inline constexpr std::string_view kMotionNodeUnavailable{"motion_node_unavailable"};
inline constexpr std::string_view kMotionPathPreviewUnavailable{"motion_path_preview_unavailable"};
inline constexpr std::string_view kMotionPayloadFieldsInvalid{"motion_payload_fields_invalid"};
inline constexpr std::string_view kMotionPayloadInvalid{"motion_payload_invalid"};
inline constexpr std::string_view kMotionPayloadJoinInvalid{"motion_payload_join_invalid"};
inline constexpr std::string_view kMotionPlannerCapabilityUnregistered{"motion_planner_capability_unregistered"};
inline constexpr std::string_view kMotionPlannerCapabilityUnresolved{"motion_planner_capability_unresolved"};
inline constexpr std::string_view kMotionPlannerRuntimeJoinInvalid{"motion_planner_runtime_join_invalid"};
inline constexpr std::string_view kMotionPlanningEvidenceJoinInvalid{"motion_planning_evidence_join_invalid"};
inline constexpr std::string_view kMotionPreempted{"motion_preempted"};
inline constexpr std::string_view kMotionPreviewBindingChanged{"motion_preview_binding_changed"};
inline constexpr std::string_view kMotionPreviewCancelled{"motion_preview_cancelled"};
inline constexpr std::string_view kMotionPreviewEngineChanged{"motion_preview_engine_changed"};
inline constexpr std::string_view kMotionPreviewEngineUnavailable{"motion_preview_engine_unavailable"};
inline constexpr std::string_view kMotionPreviewException{"motion_preview_exception"};
inline constexpr std::string_view kMotionPreviewIdExhausted{"motion_preview_id_exhausted"};
inline constexpr std::string_view kMotionPreviewOperationBusy{"motion_preview_operation_busy"};
inline constexpr std::string_view kMotionPreviewParticipantNotIdle{"motion_preview_participant_not_idle"};
inline constexpr std::string_view kMotionPreviewParticipantPolicyChanged{"motion_preview_participant_policy_changed"};
inline constexpr std::string_view kMotionPreviewPayloadNotMotion{"motion_preview_payload_not_motion"};
inline constexpr std::string_view kMotionPreviewPlanningTimeoutInvalid{"motion_preview_planning_timeout_invalid"};
inline constexpr std::string_view kMotionPreviewProjectionInvalid{"motion_preview_projection_invalid"};
inline constexpr std::string_view kMotionPreviewProjectionUnavailable{"motion_preview_projection_unavailable"};
inline constexpr std::string_view kMotionPreviewReferenceContextInvalid{"motion_preview_reference_context_invalid"};
inline constexpr std::string_view kMotionPreviewReferenceInvalid{"motion_preview_reference_invalid"};
inline constexpr std::string_view kMotionPreviewReferenceParticipantNotIdle{"motion_preview_reference_participant_not_idle"};
inline constexpr std::string_view kMotionPreviewReferenceProjectionInvalid{"motion_preview_reference_projection_invalid"};
inline constexpr std::string_view kMotionPreviewReferenceResolverUnavailable{"motion_preview_reference_resolver_unavailable"};
inline constexpr std::string_view kMotionPreviewReferenceStartStateChanged{"motion_preview_reference_start_state_changed"};
inline constexpr std::string_view kMotionPreviewSceneRevisionMismatch{"motion_preview_scene_revision_mismatch"};
inline constexpr std::string_view kMotionPreviewTargetNotResolved{"motion_preview_target_not_resolved"};
inline constexpr std::string_view kMotionReferenceInvalid{"motion_reference_invalid"};
inline constexpr std::string_view kMotionReplacementAdoptionProofIncomplete{"motion_replacement_adoption_proof_incomplete"};
inline constexpr std::string_view kMotionReplacementAlreadyPending{"motion_replacement_already_pending"};
inline constexpr std::string_view kMotionReplacementBudgetUnrepresentable{"motion_replacement_budget_unrepresentable"};
inline constexpr std::string_view kMotionReplacementCancelled{"motion_replacement_cancelled"};
inline constexpr std::string_view kMotionReplacementCommitMissing{"motion_replacement_commit_missing"};
inline constexpr std::string_view kMotionReplacementCommitted{"motion_replacement_committed"};
inline constexpr std::string_view kMotionReplacementComputationRetiring{"motion_replacement_computation_retiring"};
inline constexpr std::string_view kMotionReplacementComputationStartFailed{"motion_replacement_computation_start_failed"};
inline constexpr std::string_view kMotionReplacementConnectorBoundaryInvalid{"motion_replacement_connector_boundary_invalid"};
inline constexpr std::string_view kMotionReplacementContextInvalid{"motion_replacement_context_invalid"};
inline constexpr std::string_view kMotionReplacementCursorUnavailable{"motion_replacement_cursor_unavailable"};
inline constexpr std::string_view kMotionReplacementDeliveryJoinFailed{"motion_replacement_delivery_join_failed"};
inline constexpr std::string_view kMotionReplacementDeliveryLeadExpired{"motion_replacement_delivery_lead_expired"};
inline constexpr std::string_view kMotionReplacementEffectUncertain{"motion_replacement_effect_uncertain"};
inline constexpr std::string_view kMotionReplacementFutureLeadUnavailable{"motion_replacement_future_lead_unavailable"};
inline constexpr std::string_view kMotionReplacementGoalCapacity{"motion_replacement_goal_capacity"};
inline constexpr std::string_view kMotionReplacementGoalConflict{"motion_replacement_goal_conflict"};
inline constexpr std::string_view kMotionReplacementInFlight{"motion_replacement_in_flight"};
inline constexpr std::string_view kMotionReplacementJoinOriginExpired{"motion_replacement_join_origin_expired"};
inline constexpr std::string_view kMotionReplacementMembershipChanged{"motion_replacement_membership_changed"};
inline constexpr std::string_view kMotionReplacementMonitorContextChanged{"motion_replacement_monitor_context_changed"};
inline constexpr std::string_view kMotionReplacementNotReady{"motion_replacement_not_ready"};
inline constexpr std::string_view kMotionReplacementPayloadInvalid{"motion_replacement_payload_invalid"};
inline constexpr std::string_view kMotionReplacementPlanningBudgetExpired{"motion_replacement_planning_budget_expired"};
inline constexpr std::string_view kMotionReplacementPreparationBudgetExpired{"motion_replacement_preparation_budget_expired"};
inline constexpr std::string_view kMotionReplacementPreparationDeadlineExpired{"motion_replacement_preparation_deadline_expired"};
inline constexpr std::string_view kMotionReplacementPreparationException{"motion_replacement_preparation_exception"};
inline constexpr std::string_view kMotionReplacementPreparedContextMissing{"motion_replacement_prepared_context_missing"};
inline constexpr std::string_view kMotionReplacementProjectionMismatch{"motion_replacement_projection_mismatch"};
inline constexpr std::string_view kMotionReplacementRecognitionWindowInvalid{"motion_replacement_recognition_window_invalid"};
inline constexpr std::string_view kMotionReplacementRuntimeProtectionStale{"motion_replacement_runtime_protection_stale"};
inline constexpr std::string_view kMotionReplacementScaleAuthorityStale{"motion_replacement_scale_authority_stale"};
inline constexpr std::string_view kMotionReplacementScaleHoldBudgetExpired{"motion_replacement_scale_hold_budget_expired"};
inline constexpr std::string_view kMotionReplacementScaleHoldFactorInvalid{"motion_replacement_scale_hold_factor_invalid"};
inline constexpr std::string_view kMotionReplacementScaleHoldOwnerChanged{"motion_replacement_scale_hold_owner_changed"};
inline constexpr std::string_view kMotionReplacementScaleHoldPinRefused{"motion_replacement_scale_hold_pin_refused"};
inline constexpr std::string_view kMotionReplacementScaleHoldSourceStale{"motion_replacement_scale_hold_source_stale"};
inline constexpr std::string_view kMotionReplacementScaleHoldUnconfirmed{"motion_replacement_scale_hold_unconfirmed"};
inline constexpr std::string_view kMotionReplacementScaleOrSourceUnqualified{"motion_replacement_scale_or_source_unqualified"};
inline constexpr std::string_view kMotionReplacementScaleUnqualified{"motion_replacement_scale_unqualified"};
inline constexpr std::string_view kMotionReplacementScopeMismatch{"motion_replacement_scope_mismatch"};
inline constexpr std::string_view kMotionReplacementSendThrew{"motion_replacement_send_threw"};
inline constexpr std::string_view kMotionReplacementSourceChanged{"motion_replacement_source_changed"};
inline constexpr std::string_view kMotionReplacementSourceHazardAuthority{"motion_replacement_source_hazard_authority"};
inline constexpr std::string_view kMotionReplacementSourceMissing{"motion_replacement_source_missing"};
inline constexpr std::string_view kMotionReplacementSourceSampleInvalid{"motion_replacement_source_sample_invalid"};
inline constexpr std::string_view kMotionReplacementSourceSampleMismatch{"motion_replacement_source_sample_mismatch"};
inline constexpr std::string_view kMotionReplacementSourceStale{"motion_replacement_source_stale"};
inline constexpr std::string_view kMotionReplacementSourceUnavailable{"motion_replacement_source_unavailable"};
inline constexpr std::string_view kMotionReplacementStale{"motion_replacement_stale"};
inline constexpr std::string_view kMotionReplacementStopFenced{"motion_replacement_stop_fenced"};
inline constexpr std::string_view kMotionReplacementStopRevoked{"motion_replacement_stop_revoked"};
inline constexpr std::string_view kMotionReplacementTargetNotResolved{"motion_replacement_target_not_resolved"};
inline constexpr std::string_view kMotionReplacementTimeoutInvalid{"motion_replacement_timeout_invalid"};
inline constexpr std::string_view kMotionReplacementTrajectoryInvalid{"motion_replacement_trajectory_invalid"};
inline constexpr std::string_view kMotionResourceProjectionNotAllAngular{"motion_resource_projection_not_all_angular"};
inline constexpr std::string_view kMotionRuntimeBindingIncomplete{"motion_runtime_binding_incomplete"};
inline constexpr std::string_view kMotionRuntimeObjectBindingInvalid{"motion_runtime_object_binding_invalid"};
inline constexpr std::string_view kMotionScopedNodeUnavailable{"motion_scoped_node_unavailable"};
inline constexpr std::string_view kMotionSignalTripMappedFailure{"motion_signal_trip_mapped_failure"};
inline constexpr std::string_view kMotionSpeedProfileInvalid{"motion_speed_profile_invalid"};
inline constexpr std::string_view kMotionSuperseded{"motion_superseded"};
inline constexpr std::string_view kMotionTagInvalid{"motion_tag_invalid"};
inline constexpr std::string_view kMotionTakeoverAuthorityMissing{"motion_takeover_authority_missing"};
inline constexpr std::string_view kMotionTakeoverCandidateStale{"motion_takeover_candidate_stale"};
inline constexpr std::string_view kMotionTakeoverCleanupUnsettled{"motion_takeover_cleanup_unsettled"};
inline constexpr std::string_view kMotionTakeoverCloseIdentityMismatch{"motion_takeover_close_identity_mismatch"};
inline constexpr std::string_view kMotionTakeoverCommitCapacity{"motion_takeover_commit_capacity"};
inline constexpr std::string_view kMotionTakeoverFallbackContextMissing{"motion_takeover_fallback_context_missing"};
inline constexpr std::string_view kMotionTakeoverFallbackPreparationFailed{"motion_takeover_fallback_preparation_failed"};
inline constexpr std::string_view kMotionTakeoverFallbackPreparationUnavailable{"motion_takeover_fallback_preparation_unavailable"};
inline constexpr std::string_view kMotionTakeoverFallbackPrepareException{"motion_takeover_fallback_prepare_exception"};
inline constexpr std::string_view kMotionTakeoverGoalIdentityMismatch{"motion_takeover_goal_identity_mismatch"};
inline constexpr std::string_view kMotionTakeoverNotCommitted{"motion_takeover_not_committed"};
inline constexpr std::string_view kMotionTakeoverObservationStale{"motion_takeover_observation_stale"};
inline constexpr std::string_view kMotionTakeoverOwnerMissing{"motion_takeover_owner_missing"};
inline constexpr std::string_view kMotionTakeoverOwnerStale{"motion_takeover_owner_stale"};
inline constexpr std::string_view kMotionTakeoverPreparationFailed{"motion_takeover_preparation_failed"};
inline constexpr std::string_view kMotionTakeoverPreparationOwnerLost{"motion_takeover_preparation_owner_lost"};
inline constexpr std::string_view kMotionTakeoverPreparationStale{"motion_takeover_preparation_stale"};
inline constexpr std::string_view kMotionTakeoverPrepareException{"motion_takeover_prepare_exception"};
inline constexpr std::string_view kMotionTakeoverSourceNotSettled{"motion_takeover_source_not_settled"};
inline constexpr std::string_view kMotionTakeoverSourceStale{"motion_takeover_source_stale"};
inline constexpr std::string_view kMotionTakeoverStopSelectionInvalid{"motion_takeover_stop_selection_invalid"};
inline constexpr std::string_view kMotionTakeoverStopSelectionStale{"motion_takeover_stop_selection_stale"};
inline constexpr std::string_view kMotionTargetUnavailable{"motion_target_unavailable"};
inline constexpr std::string_view kMotionTcpEndpointInvalid{"motion_tcp_endpoint_invalid"};
inline constexpr std::string_view kMotionTimeoutInvalid{"motion_timeout_invalid"};
inline constexpr std::string_view kMotionToleranceInvalid{"motion_tolerance_invalid"};
inline constexpr std::string_view kMotionTraceFileInvalid{"motion_trace_file_invalid"};
inline constexpr std::string_view kMotionTraceFileUnavailable{"motion_trace_file_unavailable"};
inline constexpr std::string_view kMotionTraceStoreBusy{"motion_trace_store_busy"};
inline constexpr std::string_view kMotionTraceStoreFull{"motion_trace_store_full"};
inline constexpr std::string_view kMotionTraceStoreUnavailable{"motion_trace_store_unavailable"};
inline constexpr std::string_view kMotionTransactionOwnerUnavailable{"motion_transaction_owner_unavailable"};
inline constexpr std::string_view kMotionValueAboveProgramLimit{"motion_value_above_program_limit"};
inline constexpr std::string_view kMountPrimaryToolRequired{"mount_primary_tool_required"};
inline constexpr std::string_view kMovingReplacementInputInvalid{"moving_replacement_input_invalid"};
inline constexpr std::string_view kMovingReplacementMetricsJoinInvalid{"moving_replacement_metrics_join_invalid"};
inline constexpr std::string_view kMovingReplacementMetricsRequired{"moving_replacement_metrics_required"};
inline constexpr std::string_view kMovingReplacementPieceFidelityForbidden{"moving_replacement_piece_fidelity_forbidden"};
inline constexpr std::string_view kMovingReplacementPrefixPvaRequired{"moving_replacement_prefix_pva_required"};
inline constexpr std::string_view kMovingReplacementRuntimeBoundsRequired{"moving_replacement_runtime_bounds_required"};
inline constexpr std::string_view kMovingReplacementSourceLimitsInvalid{"moving_replacement_source_limits_invalid"};
inline constexpr std::string_view kMovingReplacementSourcePrefixMismatch{"moving_replacement_source_prefix_mismatch"};
inline constexpr std::string_view kMovingReplacementStartAuthorityMismatch{"moving_replacement_start_authority_mismatch"};
inline constexpr std::string_view kMovingReplacementValidationContextMismatch{"moving_replacement_validation_context_mismatch"};
inline constexpr std::string_view kNamedTargetResolutionUnavailable{"named_target_resolution_unavailable"};
inline constexpr std::string_view kNativeCandidateAdapterFailure{"native_candidate_adapter_failure"};
inline constexpr std::string_view kNativeCandidateBindingInvalid{"native_candidate_binding_invalid"};
inline constexpr std::string_view kNativeCandidateGroupMismatch{"native_candidate_group_mismatch"};
inline constexpr std::string_view kNativeCandidateRequestBindingMismatch{"native_candidate_request_binding_mismatch"};
inline constexpr std::string_view kNativeCandidateRequestNumericInvalid{"native_candidate_request_numeric_invalid"};
inline constexpr std::string_view kNativeCandidateSceneFrameClockFailed{"native_candidate_scene_frame_clock_failed"};
inline constexpr std::string_view kNativeCandidateSceneFrameLeaseUnavailable{"native_candidate_scene_frame_lease_unavailable"};
inline constexpr std::string_view kNativeCandidateSceneFrameReceiptInvalid{"native_candidate_scene_frame_receipt_invalid"};
inline constexpr std::string_view kNativeCandidateStartStateBindingMismatch{"native_candidate_start_state_binding_mismatch"};
inline constexpr std::string_view kNativeCellRegistrationInvalid{"native_cell_registration_invalid"};
inline constexpr std::string_view kNativeCellStopSourceCoverageMissing{"native_cell_stop_source_coverage_missing"};
inline constexpr std::string_view kNativeCellStopSourceEvidenceMissing{"native_cell_stop_source_evidence_missing"};
inline constexpr std::string_view kNativeCellStopSourceOwnerMismatch{"native_cell_stop_source_owner_mismatch"};
inline constexpr std::string_view kNativeCellStopSourceRegistrationNotUnique{"native_cell_stop_source_registration_not_unique"};
inline constexpr std::string_view kNativeCellStopSourcesMissing{"native_cell_stop_sources_missing"};
inline constexpr std::string_view kNativeCollisionPolicyProjectionUnavailable{"native_collision_policy_projection_unavailable"};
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
inline constexpr std::string_view kNativeIkParticipantBindingMismatch{"native_ik_participant_binding_mismatch"};
inline constexpr std::string_view kNativeIkProjectionBindingMismatch{"native_ik_projection_binding_mismatch"};
inline constexpr std::string_view kNativeIkRequestInvalid{"native_ik_request_invalid"};
inline constexpr std::string_view kNativeIkResultInvalid{"native_ik_result_invalid"};
inline constexpr std::string_view kNativeIkSeedBindingMismatch{"native_ik_seed_binding_mismatch"};
inline constexpr std::string_view kNativeIkTimeoutInvalid{"native_ik_timeout_invalid"};
inline constexpr std::string_view kNativeIkTransportFailure{"native_ik_transport_failure"};
inline constexpr std::string_view kNativeIkWorkerProtocolFailure{"native_ik_worker_protocol_failure"};
inline constexpr std::string_view kNativeIkWorkerUnavailable{"native_ik_worker_unavailable"};
inline constexpr std::string_view kNativeInfrastructureConfigurationChanged{"native_infrastructure_configuration_changed"};
inline constexpr std::string_view kNativeJointGoalBindingMismatch{"native_joint_goal_binding_mismatch"};
inline constexpr std::string_view kNativeModelDynamicsLimitsUnavailable{"native_model_dynamics_limits_unavailable"};
inline constexpr std::string_view kNativeModelRefreshControllerModelChanged{"native_model_refresh_controller_model_changed"};
inline constexpr std::string_view kNativeModelRefreshFenceChanged{"native_model_refresh_fence_changed"};
inline constexpr std::string_view kNativeModelRefreshFenceNotHeld{"native_model_refresh_fence_not_held"};
inline constexpr std::string_view kNativeModelRefreshIncomplete{"native_model_refresh_incomplete"};
inline constexpr std::string_view kNativeModelRefreshMotionNotIdle{"native_model_refresh_motion_not_idle"};
inline constexpr std::string_view kNativeModelRefreshReadbackMismatch{"native_model_refresh_readback_mismatch"};
inline constexpr std::string_view kNativeMotionTypeUnsupported{"native_motion_type_unsupported"};
inline constexpr std::string_view kNativeMovingCartesianBlendProofUnavailable{"native_moving_cartesian_blend_proof_unavailable"};
inline constexpr std::string_view kNativeMovingConnectorUnqualified{"native_moving_connector_unqualified"};
inline constexpr std::string_view kNativeMovingIncomingLimitsViolated{"native_moving_incoming_limits_violated"};
inline constexpr std::string_view kNativeMovingPositionBoundsUnqualified{"native_moving_position_bounds_unqualified"};
inline constexpr std::string_view kNativeMovingSourceInvalid{"native_moving_source_invalid"};
inline constexpr std::string_view kNativeMovingSourceLimitsViolated{"native_moving_source_limits_violated"};
inline constexpr std::string_view kNativeOrphanReconciliationKernelMissing{"native_orphan_reconciliation_kernel_missing"};
inline constexpr std::string_view kNativeOrphanReconciliationOwnerMissing{"native_orphan_reconciliation_owner_missing"};
inline constexpr std::string_view kNativeParticipantRejoinBindingRouteMissing{"native_participant_rejoin_binding_route_missing"};
inline constexpr std::string_view kNativeParticipantRejoinCellBoundExceeded{"native_participant_rejoin_cell_bound_exceeded"};
inline constexpr std::string_view kNativeParticipantRejoinComponentDuplicated{"native_participant_rejoin_component_duplicated"};
inline constexpr std::string_view kNativeParticipantRejoinFenceChanged{"native_participant_rejoin_fence_changed"};
inline constexpr std::string_view kNativeParticipantRejoinFenceOrOwnerInvalid{"native_participant_rejoin_fence_or_owner_invalid"};
inline constexpr std::string_view kNativeParticipantRejoinOwnerInvalid{"native_participant_rejoin_owner_invalid"};
inline constexpr std::string_view kNativeParticipantRejoinPhysicalRegistrationMissing{"native_participant_rejoin_physical_registration_missing"};
inline constexpr std::string_view kNativeParticipantRejoinPredecessorRootAmbiguous{"native_participant_rejoin_predecessor_root_ambiguous"};
inline constexpr std::string_view kNativeParticipantRejoinRegistrationCountMismatch{"native_participant_rejoin_registration_count_mismatch"};
inline constexpr std::string_view kNativeParticipantRejoinRegistrationMissing{"native_participant_rejoin_registration_missing"};
inline constexpr std::string_view kNativeParticipantRejoinResolverAggregateFailed{"native_participant_rejoin_resolver_aggregate_failed"};
inline constexpr std::string_view kNativeParticipantRejoinResolverFactoryFailed{"native_participant_rejoin_resolver_factory_failed"};
inline constexpr std::string_view kNativeParticipantRejoinResolverMissing{"native_participant_rejoin_resolver_missing"};
inline constexpr std::string_view kNativeParticipantRejoinResourceOverlap{"native_participant_rejoin_resource_overlap"};
inline constexpr std::string_view kNativeParticipantRejoinSharedDomainUnsupported{"native_participant_rejoin_shared_domain_unsupported"};
inline constexpr std::string_view kNativeParticipantRejoinStableObserverMismatch{"native_participant_rejoin_stable_observer_mismatch"};
inline constexpr std::string_view kNativeParticipantRejoinStopPolicyMismatch{"native_participant_rejoin_stop_policy_mismatch"};
inline constexpr std::string_view kNativeParticipantRejoinTimeOwnerMismatch{"native_participant_rejoin_time_owner_mismatch"};
inline constexpr std::string_view kNativePlannerConcurrentRequestRejected{"native_planner_concurrent_request_rejected"};
inline constexpr std::string_view kNativePlannerModelReplacementBusy{"native_planner_model_replacement_busy"};
inline constexpr std::string_view kNativePlannerModelReplacementInvalid{"native_planner_model_replacement_invalid"};
inline constexpr std::string_view kNativePlannerModelReplacementUnavailable{"native_planner_model_replacement_unavailable"};
inline constexpr std::string_view kNativePlannerParticipantBindingMismatch{"native_planner_participant_binding_mismatch"};
inline constexpr std::string_view kNativePlannerProductRebindInvalid{"native_planner_product_rebind_invalid"};
inline constexpr std::string_view kNativePlannerProductRebindStalePredecessor{"native_planner_product_rebind_stale_predecessor"};
inline constexpr std::string_view kNativePlannerProjectionBindingMismatch{"native_planner_projection_binding_mismatch"};
inline constexpr std::string_view kNativePlannerProjectionInventoryInvalid{"native_planner_projection_inventory_invalid"};
inline constexpr std::string_view kNativePlannerProjectionNotSelected{"native_planner_projection_not_selected"};
inline constexpr std::string_view kNativePlannerProjectionSelectionBusy{"native_planner_projection_selection_busy"};
inline constexpr std::string_view kNativePlannerProjectionSelectionFailed{"native_planner_projection_selection_failed"};
inline constexpr std::string_view kNativePlannerProjectionSelectionUnavailable{"native_planner_projection_selection_unavailable"};
inline constexpr std::string_view kNativePlannerResultInvalid{"native_planner_result_invalid"};
inline constexpr std::string_view kNativePlannerRuntimeIdentityIncomplete{"native_planner_runtime_identity_incomplete"};
inline constexpr std::string_view kNativePlannerSettingsReplacementBusy{"native_planner_settings_replacement_busy"};
inline constexpr std::string_view kNativePlannerStartStateBindingMismatch{"native_planner_start_state_binding_mismatch"};
inline constexpr std::string_view kNativePlannerTransportFailure{"native_planner_transport_failure"};
inline constexpr std::string_view kNativePlannerWorkerProtocolFailure{"native_planner_worker_protocol_failure"};
inline constexpr std::string_view kNativePlannerWorkerUnavailable{"native_planner_worker_unavailable"};
inline constexpr std::string_view kNativeProcessAdapterContractChanged{"native_process_adapter_contract_changed"};
inline constexpr std::string_view kNativeProductContractChanged{"native_product_contract_changed"};
inline constexpr std::string_view kNativeProductIdentityChanged{"native_product_identity_changed"};
inline constexpr std::string_view kNativeProductResealAliasIdentityChanged{"native_product_reseal_alias_identity_changed"};
inline constexpr std::string_view kNativeProductResealBindingSetAmbiguous{"native_product_reseal_binding_set_ambiguous"};
inline constexpr std::string_view kNativeProductResealFenceChanged{"native_product_reseal_fence_changed"};
inline constexpr std::string_view kNativeProductResealFenceNotHeld{"native_product_reseal_fence_not_held"};
inline constexpr std::string_view kNativeProductResealMotionNotIdle{"native_product_reseal_motion_not_idle"};
inline constexpr std::string_view kNativeProductResealPhysicalIdentityChanged{"native_product_reseal_physical_identity_changed"};
inline constexpr std::string_view kNativeProductResealRegistrationIdentityChanged{"native_product_reseal_registration_identity_changed"};
inline constexpr std::string_view kNativeProductResealRegistrationOwnerMismatch{"native_product_reseal_registration_owner_mismatch"};
inline constexpr std::string_view kNativeProductResealRegistrationSetIncomplete{"native_product_reseal_registration_set_incomplete"};
inline constexpr std::string_view kNativeProductResealRegistrationSetMismatch{"native_product_reseal_registration_set_mismatch"};
inline constexpr std::string_view kNativeProductResealRollbackFailed{"native_product_reseal_rollback_failed"};
inline constexpr std::string_view kNativeProjectionActiveFrameResolverInvalid{"native_projection_active_frame_resolver_invalid"};
inline constexpr std::string_view kNativeProjectionActiveFrameResolverStale{"native_projection_active_frame_resolver_stale"};
inline constexpr std::string_view kNativeProjectionBootstrapRebuildUnacknowledged{"native_projection_bootstrap_rebuild_unacknowledged"};
inline constexpr std::string_view kNativeProjectionBootstrapStatusUncertain{"native_projection_bootstrap_status_uncertain"};
inline constexpr std::string_view kNativeProjectionClockFailed{"native_projection_clock_failed"};
inline constexpr std::string_view kNativeProjectionClockInvalid{"native_projection_clock_invalid"};
inline constexpr std::string_view kNativeProjectionCollisionWorldBuildFailed{"native_projection_collision_world_build_failed"};
inline constexpr std::string_view kNativeProjectionConfigurationInvalid{"native_projection_configuration_invalid"};
inline constexpr std::string_view kNativeProjectionConstructionFailed{"native_projection_construction_failed"};
inline constexpr std::string_view kNativeProjectionGenerationExhausted{"native_projection_generation_exhausted"};
inline constexpr std::string_view kNativeProjectionInitialPublicationFailed{"native_projection_initial_publication_failed"};
inline constexpr std::string_view kNativeProjectionInitialSceneMismatch{"native_projection_initial_scene_mismatch"};
inline constexpr std::string_view kNativeProjectionInitializationFailed{"native_projection_initialization_failed"};
inline constexpr std::string_view kNativeProjectionInitializationUncertain{"native_projection_initialization_uncertain"};
inline constexpr std::string_view kNativeProjectionLeaseCapacityExhausted{"native_projection_lease_capacity_exhausted"};
inline constexpr std::string_view kNativeProjectionLeaseClockFailed{"native_projection_lease_clock_failed"};
inline constexpr std::string_view kNativeProjectionLeaseClockInvalid{"native_projection_lease_clock_invalid"};
inline constexpr std::string_view kNativeProjectionLeaseConflict{"native_projection_lease_conflict"};
inline constexpr std::string_view kNativeProjectionLeaseUnavailable{"native_projection_lease_unavailable"};
inline constexpr std::string_view kNativeProjectionMaintenanceClockInvalid{"native_projection_maintenance_clock_invalid"};
inline constexpr std::string_view kNativeProjectionMaintenanceConflict{"native_projection_maintenance_conflict"};
inline constexpr std::string_view kNativeProjectionMaintenanceEffectUncertain{"native_projection_maintenance_effect_uncertain"};
inline constexpr std::string_view kNativeProjectionMaintenancePublicationUncertain{"native_projection_maintenance_publication_uncertain"};
inline constexpr std::string_view kNativeProjectionMaintenanceStale{"native_projection_maintenance_stale"};
inline constexpr std::string_view kNativeProjectionMaintenanceUnavailable{"native_projection_maintenance_unavailable"};
inline constexpr std::string_view kNativeProjectionPredecessorUnavailable{"native_projection_predecessor_unavailable"};
inline constexpr std::string_view kNativeProjectionPublisherIncarnationExhausted{"native_projection_publisher_incarnation_exhausted"};
inline constexpr std::string_view kNativeProjectionPublisherUnavailable{"native_projection_publisher_unavailable"};
inline constexpr std::string_view kNativeProjectionRebuildAborted{"native_projection_rebuild_aborted"};
inline constexpr std::string_view kNativeProjectionRebuildCounterExhausted{"native_projection_rebuild_counter_exhausted"};
inline constexpr std::string_view kNativeProjectionRebuildFailed{"native_projection_rebuild_failed"};
inline constexpr std::string_view kNativeProjectionRebuildMismatch{"native_projection_rebuild_mismatch"};
inline constexpr std::string_view kNativeProjectionRebuildNotRequired{"native_projection_rebuild_not_required"};
inline constexpr std::string_view kNativeProjectionRebuildWorkerFailed{"native_projection_rebuild_worker_failed"};
inline constexpr std::string_view kNativeProjectionRequestFailed{"native_projection_request_failed"};
inline constexpr std::string_view kNativeProjectionResolutionFailed{"native_projection_resolution_failed"};
inline constexpr std::string_view kNativeProjectionResolvedDeltaMismatch{"native_projection_resolved_delta_mismatch"};
inline constexpr std::string_view kNativeProjectionRpcBoundExceeded{"native_projection_rpc_bound_exceeded"};
inline constexpr std::string_view kNativeProjectionSequenceExhausted{"native_projection_sequence_exhausted"};
inline constexpr std::string_view kNativeProjectionTransactionConflict{"native_projection_transaction_conflict"};
inline constexpr std::string_view kNativeProjectionTransactionInvalid{"native_projection_transaction_invalid"};
inline constexpr std::string_view kNativePublicationFailed{"native_publication_failed"};
inline constexpr std::string_view kNativeRrtFailed{"native_rrt_failed"};
inline constexpr std::string_view kNativeSceneCandidateClockFailed{"native_scene_candidate_clock_failed"};
inline constexpr std::string_view kNativeSceneCandidatePolicyMismatch{"native_scene_candidate_policy_mismatch"};
inline constexpr std::string_view kNativeSceneCandidatePredecessorUnavailable{"native_scene_candidate_predecessor_unavailable"};
inline constexpr std::string_view kNativeSceneCandidateProjectionFailed{"native_scene_candidate_projection_failed"};
inline constexpr std::string_view kNativeSceneCandidateRevisionOwnerUnavailable{"native_scene_candidate_revision_owner_unavailable"};
inline constexpr std::string_view kNativeSceneCandidateRevisionReservationFailed{"native_scene_candidate_revision_reservation_failed"};
inline constexpr std::string_view kNativeSceneFrameClockFailed{"native_scene_frame_clock_failed"};
inline constexpr std::string_view kNativeSceneFrameLeaseUnavailable{"native_scene_frame_lease_unavailable"};
inline constexpr std::string_view kNativeSceneFrameReceiptInvalid{"native_scene_frame_receipt_invalid"};
inline constexpr std::string_view kNativeStartFailed{"native_start_failed"};
inline constexpr std::string_view kNativeStartStateCollision{"native_start_state_collision"};
inline constexpr std::string_view kNativeTimeParameterizationFailed{"native_time_parameterization_failed"};
inline constexpr std::string_view kNativeTrajectorySampleInvalid{"native_trajectory_sample_invalid"};
inline constexpr std::string_view kNativeTrajectoryShapeInvalid{"native_trajectory_shape_invalid"};
inline constexpr std::string_view kNativeWorkerFailure{"native_worker_failure"};
inline constexpr std::string_view kNaturalCompletionResultInvalid{"natural_completion_result_invalid"};
inline constexpr std::string_view kNegativeRemainderOperand{"negative_remainder_operand"};
inline constexpr std::string_view kNestingTooDeep{"nesting_too_deep"};
inline constexpr std::string_view kNewActiveContactAfterClearStart{"new_active_contact_after_clear_start"};
inline constexpr std::string_view kNoEffect{"no_effect"};
inline constexpr std::string_view kNoFeasibleCandidate{"no_feasible_candidate"};
inline constexpr std::string_view kNoFreshCapture{"no_fresh_capture"};
inline constexpr std::string_view kNoFutureSamples{"no_future_samples"};
inline constexpr std::string_view kNoRecoveryActive{"no_recovery_active"};
inline constexpr std::string_view kNodeEnvironmentProjectionInvalid{"node_environment_projection_invalid"};
inline constexpr std::string_view kNodeEnvironmentProjectionUnavailable{"node_environment_projection_unavailable"};
inline constexpr std::string_view kNodeInputUnavailable{"node_input_unavailable"};
inline constexpr std::string_view kNodeMotionPreviewUnsupported{"node_motion_preview_unsupported"};
inline constexpr std::string_view kNodeRequestInterrupted{"node_request_interrupted"};
inline constexpr std::string_view kNodeTimingUnsupported{"node_timing_unsupported"};
inline constexpr std::string_view kNonFiniteCommandCursor{"non_finite_command_cursor"};
inline constexpr std::string_view kNonFiniteResult{"non_finite_result"};
inline constexpr std::string_view kNoncollisionValidationCancelled{"noncollision_validation_cancelled"};
inline constexpr std::string_view kObjectAlreadyExists{"object_already_exists"};
inline constexpr std::string_view kObjectNotFound{"object_not_found"};
inline constexpr std::string_view kObjectRequired{"object_required"};
inline constexpr std::string_view kObservationChannelMissing{"observation_channel_missing"};
inline constexpr std::string_view kObservationExpiredBeforeDelivery{"observation_expired_before_delivery"};
inline constexpr std::string_view kObservationFields{"observation_fields"};
inline constexpr std::string_view kObservationIncomplete{"observation_incomplete"};
inline constexpr std::string_view kObservationMetadataInvalid{"observation_metadata_invalid"};
inline constexpr std::string_view kObservationNotFresh{"observation_not_fresh"};
inline constexpr std::string_view kObservationPublishFailed{"observation_publish_failed"};
inline constexpr std::string_view kObservationStale{"observation_stale"};
inline constexpr std::string_view kObserveRenderUnavailable{"observe_render_unavailable"};
inline constexpr std::string_view kObservedAngularStateIdentityInvalid{"observed_angular_state_identity_invalid"};
inline constexpr std::string_view kObservedAngularStateShapeMismatch{"observed_angular_state_shape_mismatch"};
inline constexpr std::string_view kObservedMoveConfigurationChanged{"observed_move_configuration_changed"};
inline constexpr std::string_view kObservedMoveFrameMismatch{"observed_move_frame_mismatch"};
inline constexpr std::string_view kObservedMoveNodeUnsupported{"observed_move_node_unsupported"};
inline constexpr std::string_view kObservedMoveRoleMissing{"observed_move_role_missing"};
inline constexpr std::string_view kObservedMoveTargetUnavailable{"observed_move_target_unavailable"};
inline constexpr std::string_view kObservedMoveTargetUnbound{"observed_move_target_unbound"};
inline constexpr std::string_view kObservedMoveUnavailable{"observed_move_unavailable"};
inline constexpr std::string_view kObservedPositionNotFinite{"observed_position_not_finite"};
inline constexpr std::string_view kObservedPositionSizeMismatch{"observed_position_size_mismatch"};
inline constexpr std::string_view kObservedSceneObjectIneligible{"observed_scene_object_ineligible"};
inline constexpr std::string_view kObservedSceneShapeUnsupported{"observed_scene_shape_unsupported"};
inline constexpr std::string_view kObservedSceneUnavailable{"observed_scene_unavailable"};
inline constexpr std::string_view kObservedStateAuthorityInvalidated{"observed_state_authority_invalidated"};
inline constexpr std::string_view kObservedStateAuthorityMismatch{"observed_state_authority_mismatch"};
inline constexpr std::string_view kObservedStateAuthorityNotMeasured{"observed_state_authority_not_measured"};
inline constexpr std::string_view kObservedStateContextNotCurrentAtEvaluationTime{"observed_state_context_not_current_at_evaluation_time"};
inline constexpr std::string_view kObservedStateControlPathMissing{"observed_state_control_path_missing"};
inline constexpr std::string_view kObservedStateEvaluationTimeInvalid{"observed_state_evaluation_time_invalid"};
inline constexpr std::string_view kObservedStateIncomplete{"observed_state_incomplete"};
inline constexpr std::string_view kObservedStateMissingJoint{"observed_state_missing_joint"};
inline constexpr std::string_view kObservedStateMissingOrStale{"observed_state_missing_or_stale"};
inline constexpr std::string_view kObservedStateNotAtRest{"observed_state_not_at_rest"};
inline constexpr std::string_view kObservedStateNotFinite{"observed_state_not_finite"};
inline constexpr std::string_view kObservedStateNotPublished{"observed_state_not_published"};
inline constexpr std::string_view kObservedStatePublicationBindingMismatch{"observed_state_publication_binding_mismatch"};
inline constexpr std::string_view kObservedStateQueryContextMismatch{"observed_state_query_context_mismatch"};
inline constexpr std::string_view kObservedStateRouteContextBusy{"observed_state_route_context_busy"};
inline constexpr std::string_view kObservedStateRouteRebindCapacityUnavailable{"observed_state_route_rebind_capacity_unavailable"};
inline constexpr std::string_view kObservedStateRouteRebindIdentityMismatch{"observed_state_route_rebind_identity_mismatch"};
inline constexpr std::string_view kObservedStateRouteRebindNotPermitted{"observed_state_route_rebind_not_permitted"};
inline constexpr std::string_view kObservedStateRouteRebindPublishFailed{"observed_state_route_rebind_publish_failed"};
inline constexpr std::string_view kObservedStateRouteRebindSourceNotCurrent{"observed_state_route_rebind_source_not_current"};
inline constexpr std::string_view kObservedStateRouteRebindSourceUnavailable{"observed_state_route_rebind_source_unavailable"};
inline constexpr std::string_view kObservedStateSizeMismatch{"observed_state_size_mismatch"};
inline constexpr std::string_view kObservedStateStale{"observed_state_stale"};
inline constexpr std::string_view kObservedStateUnavailable{"observed_state_unavailable"};
inline constexpr std::string_view kObservedStateUnavailableAtEvaluationTime{"observed_state_unavailable_at_evaluation_time"};
inline constexpr std::string_view kObservedVelocityNotFinite{"observed_velocity_not_finite"};
inline constexpr std::string_view kOfferContentNotCanonical{"offer_content_not_canonical"};
inline constexpr std::string_view kOfferDigestMismatch{"offer_digest_mismatch"};
inline constexpr std::string_view kOfferEncodingFailed{"offer_encoding_failed"};
inline constexpr std::string_view kOfferNotLocallyValid{"offer_not_locally_valid"};
inline constexpr std::string_view kOperationAcknowledgementStateChanged{"operation_acknowledgement_state_changed"};
inline constexpr std::string_view kOperationActionSpanInvalid{"operation_action_span_invalid"};
inline constexpr std::string_view kOperationActionSpanRunMismatch{"operation_action_span_run_mismatch"};
inline constexpr std::string_view kOperationAdmissionCapacityUnavailable{"operation_admission_capacity_unavailable"};
inline constexpr std::string_view kOperationAdmissionOutcomeUnknown{"operation_admission_outcome_unknown"};
inline constexpr std::string_view kOperationAttributionInvalid{"operation_attribution_invalid"};
inline constexpr std::string_view kOperationCancelledPreDispatch{"operation_cancelled_pre_dispatch"};
inline constexpr std::string_view kOperationCapacityFull{"operation_capacity_full"};
inline constexpr std::string_view kOperationCloseCleanupFailed{"operation_close_cleanup_failed"};
inline constexpr std::string_view kOperationCommitGuardMissing{"operation_commit_guard_missing"};
inline constexpr std::string_view kOperationControlAdmissionPending{"operation_control_admission_pending"};
inline constexpr std::string_view kOperationControlAttributionInvalid{"operation_control_attribution_invalid"};
inline constexpr std::string_view kOperationControlBusy{"operation_control_busy"};
inline constexpr std::string_view kOperationControlEffectHandoffFailed{"operation_control_effect_handoff_failed"};
inline constexpr std::string_view kOperationControlEffectThrew{"operation_control_effect_threw"};
inline constexpr std::string_view kOperationControlIncrementalUpdateFailed{"operation_control_incremental_update_failed"};
inline constexpr std::string_view kOperationControlPartialResourceOwnership{"operation_control_partial_resource_ownership"};
inline constexpr std::string_view kOperationControlReasonInvalid{"operation_control_reason_invalid"};
inline constexpr std::string_view kOperationControlReconfigurationBusy{"operation_control_reconfiguration_busy"};
inline constexpr std::string_view kOperationControlReconfigurationFailed{"operation_control_reconfiguration_failed"};
inline constexpr std::string_view kOperationControlReconfigurationInProgress{"operation_control_reconfiguration_in_progress"};
inline constexpr std::string_view kOperationControlRequestContextInvalid{"operation_control_request_context_invalid"};
inline constexpr std::string_view kOperationControlRequestInvalid{"operation_control_request_invalid"};
inline constexpr std::string_view kOperationControlResourceMissing{"operation_control_resource_missing"};
inline constexpr std::string_view kOperationControlResourceOwnerMismatch{"operation_control_resource_owner_mismatch"};
inline constexpr std::string_view kOperationControlScopeInvalid{"operation_control_scope_invalid"};
inline constexpr std::string_view kOperationControlSettlementKindInvalid{"operation_control_settlement_kind_invalid"};
inline constexpr std::string_view kOperationControlSettlementMissing{"operation_control_settlement_missing"};
inline constexpr std::string_view kOperationControlStateInvalid{"operation_control_state_invalid"};
inline constexpr std::string_view kOperationControlTargetInvalid{"operation_control_target_invalid"};
inline constexpr std::string_view kOperationEffectInFlight{"operation_effect_in_flight"};
inline constexpr std::string_view kOperationExecutionScopeInvalid{"operation_execution_scope_invalid"};
inline constexpr std::string_view kOperationFailed{"operation_failed"};
inline constexpr std::string_view kOperationIdConflict{"operation_id_conflict"};
inline constexpr std::string_view kOperationIdEmpty{"operation_id_empty"};
inline constexpr std::string_view kOperationIdExhausted{"operation_id_exhausted"};
inline constexpr std::string_view kOperationIdInvalid{"operation_id_invalid"};
inline constexpr std::string_view kOperationIdentityEmpty{"operation_identity_empty"};
inline constexpr std::string_view kOperationInterrupted{"operation_interrupted"};
inline constexpr std::string_view kOperationInterventionRequired{"operation_intervention_required"};
inline constexpr std::string_view kOperationJournalBusy{"operation_journal_busy"};
inline constexpr std::string_view kOperationJournalClockFailure{"operation_journal_clock_failure"};
inline constexpr std::string_view kOperationJournalClosed{"operation_journal_closed"};
inline constexpr std::string_view kOperationJournalConfigurationInvalid{"operation_journal_configuration_invalid"};
inline constexpr std::string_view kOperationJournalCorrupt{"operation_journal_corrupt"};
inline constexpr std::string_view kOperationJournalEventQueryInvalid{"operation_journal_event_query_invalid"};
inline constexpr std::string_view kOperationJournalException{"operation_journal_exception"};
inline constexpr std::string_view kOperationJournalFailure{"operation_journal_failure"};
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
inline constexpr std::string_view kOperationParticipantCountInvalid{"operation_participant_count_invalid"};
inline constexpr std::string_view kOperationParticipantIdentityEmpty{"operation_participant_identity_empty"};
inline constexpr std::string_view kOperationParticipantIndexInvalid{"operation_participant_index_invalid"};
inline constexpr std::string_view kOperationParticipantStateMissing{"operation_participant_state_missing"};
inline constexpr std::string_view kOperationRecoveryBusy{"operation_recovery_busy"};
inline constexpr std::string_view kOperationRecoveryInvalid{"operation_recovery_invalid"};
inline constexpr std::string_view kOperationRecoveryOutcomeUnresolved{"operation_recovery_outcome_unresolved"};
inline constexpr std::string_view kOperationRecoveryStale{"operation_recovery_stale"};
inline constexpr std::string_view kOperationRecoveryUnavailable{"operation_recovery_unavailable"};
inline constexpr std::string_view kOperationResetFailed{"operation_reset_failed"};
inline constexpr std::string_view kOperationResetSubordinateIdentityInvalid{"operation_reset_subordinate_identity_invalid"};
inline constexpr std::string_view kOperationResourceGenerationExhausted{"operation_resource_generation_exhausted"};
inline constexpr std::string_view kOperationResourceGenerationStale{"operation_resource_generation_stale"};
inline constexpr std::string_view kOperationRevisionExhausted{"operation_revision_exhausted"};
inline constexpr std::string_view kOperationRevisionInvalid{"operation_revision_invalid"};
inline constexpr std::string_view kOperationSceneRevisionInvalid{"operation_scene_revision_invalid"};
inline constexpr std::string_view kOperationSettlementFaultPersistenceThrew{"operation_settlement_fault_persistence_threw"};
inline constexpr std::string_view kOperationStopped{"operation_stopped"};
inline constexpr std::string_view kOperatorAlarmAcknowledgeAllConfirmationRequired{"operator_alarm_acknowledge_all_confirmation_required"};
inline constexpr std::string_view kOperatorAlarmAcknowledgeAllDuplicateMember{"operator_alarm_acknowledge_all_duplicate_member"};
inline constexpr std::string_view kOperatorAlarmAcknowledgeAllMembersInvalid{"operator_alarm_acknowledge_all_members_invalid"};
inline constexpr std::string_view kOperatorAlarmAcknowledgementConfirmationRequired{"operator_alarm_acknowledgement_confirmation_required"};
inline constexpr std::string_view kOperatorAlarmAcknowledgementReasonRequired{"operator_alarm_acknowledgement_reason_required"};
inline constexpr std::string_view kOperatorAlarmActivationStale{"operator_alarm_activation_stale"};
inline constexpr std::string_view kOperatorAlarmAttentionCellMismatch{"operator_alarm_attention_cell_mismatch"};
inline constexpr std::string_view kOperatorAlarmAttentionConflict{"operator_alarm_attention_conflict"};
inline constexpr std::string_view kOperatorAlarmAttentionGenerationConflict{"operator_alarm_attention_generation_conflict"};
inline constexpr std::string_view kOperatorAlarmAttentionGenerationStale{"operator_alarm_attention_generation_stale"};
inline constexpr std::string_view kOperatorAlarmAttentionHostMismatch{"operator_alarm_attention_host_mismatch"};
inline constexpr std::string_view kOperatorAlarmAttentionIdentityInvalid{"operator_alarm_attention_identity_invalid"};
inline constexpr std::string_view kOperatorAlarmAttentionMemberInvalid{"operator_alarm_attention_member_invalid"};
inline constexpr std::string_view kOperatorAlarmAttentionMembershipOversized{"operator_alarm_attention_membership_oversized"};
inline constexpr std::string_view kOperatorAlarmAttentionMembershipUnsorted{"operator_alarm_attention_membership_unsorted"};
inline constexpr std::string_view kOperatorAlarmAttentionStale{"operator_alarm_attention_stale"};
inline constexpr std::string_view kOperatorAlarmAttentionSubjectInvalid{"operator_alarm_attention_subject_invalid"};
inline constexpr std::string_view kOperatorAlarmAttentionSubjectOversized{"operator_alarm_attention_subject_oversized"};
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
inline constexpr std::string_view kOrderedContactSummarySequenceMismatch{"ordered_contact_summary_sequence_mismatch"};
inline constexpr std::string_view kOrderedContactSummaryStateMismatch{"ordered_contact_summary_state_mismatch"};
inline constexpr std::string_view kOrdinaryMotionJerkDisabled{"ordinary_motion_jerk_disabled"};
inline constexpr std::string_view kOrdinaryMotionJerkLimitExceeded{"ordinary_motion_jerk_limit_exceeded"};
inline constexpr std::string_view kOrdinaryMotionJerkLimitInvalid{"ordinary_motion_jerk_limit_invalid"};
inline constexpr std::string_view kOrdinaryMotionJerkPolicyInvalid{"ordinary_motion_jerk_policy_invalid"};
inline constexpr std::string_view kOrdinaryMotionJerkSettingsInvalid{"ordinary_motion_jerk_settings_invalid"};
inline constexpr std::string_view kOrdinaryStopPlanIdentityMismatch{"ordinary_stop_plan_identity_mismatch"};
inline constexpr std::string_view kOrdinaryStopPlanInvalid{"ordinary_stop_plan_invalid"};
inline constexpr std::string_view kOrdinaryStopPlanMakeFailed{"ordinary_stop_plan_make_failed"};
inline constexpr std::string_view kOrdinaryStopPlanMissing{"ordinary_stop_plan_missing"};
inline constexpr std::string_view kOrdinaryStopPlanPurposeInvalid{"ordinary_stop_plan_purpose_invalid"};
inline constexpr std::string_view kOriginalChildParentHeadOrCandidateMismatch{"original_child_parent_head_or_candidate_mismatch"};
inline constexpr std::string_view kOriginalOwnerGenerationSelectionMismatch{"original_owner_generation_selection_mismatch"};
inline constexpr std::string_view kOriginalOwnerStatusMismatch{"original_owner_status_mismatch"};
inline constexpr std::string_view kOriginalParentCandidateOrEpochMismatch{"original_parent_candidate_or_epoch_mismatch"};
inline constexpr std::string_view kOwnerAcknowledgementFailed{"owner_acknowledgement_failed"};
inline constexpr std::string_view kOwnerAssessmentUnavailable{"owner_assessment_unavailable"};
inline constexpr std::string_view kOwnerCancellationFailed{"owner_cancellation_failed"};
inline constexpr std::string_view kOwnerClosing{"owner_closing"};
inline constexpr std::string_view kOwnerEstopActive{"owner_estop_active"};
inline constexpr std::string_view kOwnerNotPrepared{"owner_not_prepared"};
inline constexpr std::string_view kOwnerNotReady{"owner_not_ready"};
inline constexpr std::string_view kOwnerOutputRejected{"owner_output_rejected"};
inline constexpr std::string_view kOwnerProjectionInvalid{"owner_projection_invalid"};
inline constexpr std::string_view kOwnerRebindStageInvalid{"owner_rebind_stage_invalid"};
inline constexpr std::string_view kOwnerRebuildAssessmentUnavailable{"owner_rebuild_assessment_unavailable"};
inline constexpr std::string_view kOwnerRebuildTakeoverCleanupUnresolved{"owner_rebuild_takeover_cleanup_unresolved"};
inline constexpr std::string_view kOwnerRecoveryAssessmentInvalid{"owner_recovery_assessment_invalid"};
inline constexpr std::string_view kOwnerRequestFailed{"owner_request_failed"};
inline constexpr std::string_view kOwnerResponseRejected{"owner_response_rejected"};
inline constexpr std::string_view kOwnerResultInvalid{"owner_result_invalid"};
inline constexpr std::string_view kOwnerShutdownTimeoutChanged{"owner_shutdown_timeout_changed"};
inline constexpr std::string_view kOwnerShutdownTimeoutInvalid{"owner_shutdown_timeout_invalid"};
inline constexpr std::string_view kOwnerStopIdentityMissing{"owner_stop_identity_missing"};
inline constexpr std::string_view kOwnerTaskIdentityChanged{"owner_task_identity_changed"};
inline constexpr std::string_view kOwnerUnavailable{"owner_unavailable"};
inline constexpr std::string_view kPackageAggregateMismatch{"package_aggregate_mismatch"};
inline constexpr std::string_view kPackageAggregateUnavailable{"package_aggregate_unavailable"};
inline constexpr std::string_view kPacketRefused{"packet_refused"};
inline constexpr std::string_view kParametricToolExportFormatUnsupported{"parametric_tool_export_format_unsupported"};
inline constexpr std::string_view kParametricToolInvalid{"parametric_tool_invalid"};
inline constexpr std::string_view kParametricToolKindUnsupported{"parametric_tool_kind_unsupported"};
inline constexpr std::string_view kParametricToolMeshUnavailable{"parametric_tool_mesh_unavailable"};
inline constexpr std::string_view kParametricToolSweptSpaceUnsupported{"parametric_tool_swept_space_unsupported"};
inline constexpr std::string_view kParentCycleInterventionUnsettled{"parent_cycle_intervention_unsettled"};
inline constexpr std::string_view kParticipantApiVersionInvalid{"participant_api_version_invalid"};
inline constexpr std::string_view kParticipantEngineBusy{"participant_engine_busy"};
inline constexpr std::string_view kParticipantFieldsInvalid{"participant_fields_invalid"};
inline constexpr std::string_view kParticipantIdInvalid{"participant_id_invalid"};
inline constexpr std::string_view kParticipantStopBasePlanUnverified{"participant_stop_base_plan_unverified"};
inline constexpr std::string_view kParticipantStopCapabilityProviderJoinInvalid{"participant_stop_capability_provider_join_invalid"};
inline constexpr std::string_view kParticipantStopCascadeExhausted{"participant_stop_cascade_exhausted"};
inline constexpr std::string_view kParticipantStopContainmentResultMissing{"participant_stop_containment_result_missing"};
inline constexpr std::string_view kParticipantStopControlPathMissing{"participant_stop_control_path_missing"};
inline constexpr std::string_view kParticipantStopExecutionPortMissing{"participant_stop_execution_port_missing"};
inline constexpr std::string_view kParticipantStopPlanJoinInvalid{"participant_stop_plan_join_invalid"};
inline constexpr std::string_view kParticipantStopPlanUnverified{"participant_stop_plan_unverified"};
inline constexpr std::string_view kParticipantStopRemainingBudgetInvalid{"participant_stop_remaining_budget_invalid"};
inline constexpr std::string_view kParticipantStopRuntimeJoinInvalid{"participant_stop_runtime_join_invalid"};
inline constexpr std::string_view kParticipantStopScopePolicyDigestMismatch{"participant_stop_scope_policy_digest_mismatch"};
inline constexpr std::string_view kParticipantStopScopePolicyProjectionInvalid{"participant_stop_scope_policy_projection_invalid"};
inline constexpr std::string_view kParticipantStopSettlementAuthorityMissing{"participant_stop_settlement_authority_missing"};
inline constexpr std::string_view kParticipantStopSettlementFailed{"participant_stop_settlement_failed"};
inline constexpr std::string_view kParticipantStopSettlementMismatch{"participant_stop_settlement_mismatch"};
inline constexpr std::string_view kParticipantStopSettlementThrew{"participant_stop_settlement_threw"};
inline constexpr std::string_view kParticipantStopStageActualModeMissing{"participant_stop_stage_actual_mode_missing"};
inline constexpr std::string_view kParticipantStopStageDeadlineExpired{"participant_stop_stage_deadline_expired"};
inline constexpr std::string_view kParticipantStopStageExpandedScopeInvalid{"participant_stop_stage_expanded_scope_invalid"};
inline constexpr std::string_view kParticipantStopStageFailedEvidenceInvalid{"participant_stop_stage_failed_evidence_invalid"};
inline constexpr std::string_view kParticipantStopStageFailedResultInvalid{"participant_stop_stage_failed_result_invalid"};
inline constexpr std::string_view kParticipantStopStageIdentityInvalid{"participant_stop_stage_identity_invalid"};
inline constexpr std::string_view kParticipantStopStageInapplicableEvidenceInvalid{"participant_stop_stage_inapplicable_evidence_invalid"};
inline constexpr std::string_view kParticipantStopStageMissingEvidenceInvalid{"participant_stop_stage_missing_evidence_invalid"};
inline constexpr std::string_view kParticipantStopStageNotDispatchedEvidenceInvalid{"participant_stop_stage_not_dispatched_evidence_invalid"};
inline constexpr std::string_view kParticipantStopStageNotDispatchedLiveEvidence{"participant_stop_stage_not_dispatched_live_evidence"};
inline constexpr std::string_view kParticipantStopStageNotDispatchedResultInvalid{"participant_stop_stage_not_dispatched_result_invalid"};
inline constexpr std::string_view kParticipantStopStageOrdinaryInapplicableEvidence{"participant_stop_stage_ordinary_inapplicable_evidence"};
inline constexpr std::string_view kParticipantStopStagePartialResultInvalid{"participant_stop_stage_partial_result_invalid"};
inline constexpr std::string_view kParticipantStopStageProviderBindingInvalid{"participant_stop_stage_provider_binding_invalid"};
inline constexpr std::string_view kParticipantStopStageResultEvidenceInvalid{"participant_stop_stage_result_evidence_invalid"};
inline constexpr std::string_view kParticipantStopStageResultEvidencePending{"participant_stop_stage_result_evidence_pending"};
inline constexpr std::string_view kParticipantStopStageResultModeInvalid{"participant_stop_stage_result_mode_invalid"};
inline constexpr std::string_view kParticipantStopStageResultModeNotDefined{"participant_stop_stage_result_mode_not_defined"};
inline constexpr std::string_view kParticipantStopStageResultShapeInvalid{"participant_stop_stage_result_shape_invalid"};
inline constexpr std::string_view kParticipantStopStageResultSourceEpochInvalid{"participant_stop_stage_result_source_epoch_invalid"};
inline constexpr std::string_view kParticipantStopStageSatisfiedEvidenceInvalid{"participant_stop_stage_satisfied_evidence_invalid"};
inline constexpr std::string_view kParticipantStopStageScopeInvalid{"participant_stop_stage_scope_invalid"};
inline constexpr std::string_view kParticipantStopStageScopeOmitsParticipantResource{"participant_stop_stage_scope_omits_participant_resource"};
inline constexpr std::string_view kParticipantStopStageSelectionInvalid{"participant_stop_stage_selection_invalid"};
inline constexpr std::string_view kParticipantStopStageSubstitutionUnqualified{"participant_stop_stage_substitution_unqualified"};
inline constexpr std::string_view kParticipantStopStageSuccessResultInvalid{"participant_stop_stage_success_result_invalid"};
inline constexpr std::string_view kParticipantStopStageSupersededResultInvalid{"participant_stop_stage_superseded_result_invalid"};
inline constexpr std::string_view kParticipantStopStageTargetOrContainmentJoinInvalid{"participant_stop_stage_target_or_containment_join_invalid"};
inline constexpr std::string_view kParticipantStopStageUnneededSubstitutionProvenance{"participant_stop_stage_unneeded_substitution_provenance"};
inline constexpr std::string_view kPathDeviationProjectionFailed{"path_deviation_projection_failed"};
inline constexpr std::string_view kPathEmpty{"path_empty"};
inline constexpr std::string_view kPathIndexInvalid{"path_index_invalid"};
inline constexpr std::string_view kPathNameInvalid{"path_name_invalid"};
inline constexpr std::string_view kPathRateLimitExceeded{"path_rate_limit_exceeded"};
inline constexpr std::string_view kPathSyntaxInvalid{"path_syntax_invalid"};
inline constexpr std::string_view kPathTooDeep{"path_too_deep"};
inline constexpr std::string_view kPathTooLong{"path_too_long"};
inline constexpr std::string_view kPayloadTagInvalid{"payload_tag_invalid"};
inline constexpr std::string_view kPeerClosed{"peer_closed"};
inline constexpr std::string_view kPendingReplacementHasNoControlledSource{"pending_replacement_has_no_controlled_source"};
inline constexpr std::string_view kPendingReplacementNotSettled{"pending_replacement_not_settled"};
inline constexpr std::string_view kPenetrationIncreased{"penetration_increased"};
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
inline constexpr std::string_view kPhysicalBindingDuplicate{"physical_binding_duplicate"};
inline constexpr std::string_view kPhysicalBindingMapMissing{"physical_binding_map_missing"};
inline constexpr std::string_view kPhysicalBindingScopeMismatch{"physical_binding_scope_mismatch"};
inline constexpr std::string_view kPhysicalControlPathMissing{"physical_control_path_missing"};
inline constexpr std::string_view kPhysicalCoordinateTransformMismatch{"physical_coordinate_transform_mismatch"};
inline constexpr std::string_view kPhysicalDirectCoordinateMismatch{"physical_direct_coordinate_mismatch"};
inline constexpr std::string_view kPhysicalGeometryBindingMissing{"physical_geometry_binding_missing"};
inline constexpr std::string_view kPhysicalGeometryCoordinateMissing{"physical_geometry_coordinate_missing"};
inline constexpr std::string_view kPhysicalGeometryResourceMismatch{"physical_geometry_resource_mismatch"};
inline constexpr std::string_view kPhysicalModelCoordinateMissing{"physical_model_coordinate_missing"};
inline constexpr std::string_view kPhysicalModelOccurrenceMismatch{"physical_model_occurrence_mismatch"};
inline constexpr std::string_view kPhysicalParticipantsReadFailed{"physical_participants_read_failed"};
inline constexpr std::string_view kPhysicalResourceCoverageMismatch{"physical_resource_coverage_mismatch"};
inline constexpr std::string_view kPhysicalRetainedCoordinateMismatch{"physical_retained_coordinate_mismatch"};
inline constexpr std::string_view kPickCandidateCountExceeded{"pick_candidate_count_exceeded"};
inline constexpr std::string_view kPickCandidateGridAxisInvalid{"pick_candidate_grid_axis_invalid"};
inline constexpr std::string_view kPickCandidateGridAxisReversed{"pick_candidate_grid_axis_reversed"};
inline constexpr std::string_view kPickCandidateGridAxisUnbounded{"pick_candidate_grid_axis_unbounded"};
inline constexpr std::string_view kPickCandidateGridSizeOverflow{"pick_candidate_grid_size_overflow"};
inline constexpr std::string_view kPickCandidateIndexOutOfRange{"pick_candidate_index_out_of_range"};
inline constexpr std::string_view kPickCandidateInputInvalid{"pick_candidate_input_invalid"};
inline constexpr std::string_view kPickCandidateOrientationInvalid{"pick_candidate_orientation_invalid"};
inline constexpr std::string_view kPickCandidatePlanningRequestInvalid{"pick_candidate_planning_request_invalid"};
inline constexpr std::string_view kPickCandidateSearchCancelled{"pick_candidate_search_cancelled"};
inline constexpr std::string_view kPickCarrierFrameUnresolved{"pick_carrier_frame_unresolved"};
inline constexpr std::string_view kPickCarrierTouchRolesUnresolved{"pick_carrier_touch_roles_unresolved"};
inline constexpr std::string_view kPickExecutionPlanInvalid{"pick_execution_plan_invalid"};
inline constexpr std::string_view kPickFrameResolutionReceiptInvalid{"pick_frame_resolution_receipt_invalid"};
inline constexpr std::string_view kPickOffsetReferenceInvalid{"pick_offset_reference_invalid"};
inline constexpr std::string_view kPickOffsetReferenceResultIncomplete{"pick_offset_reference_result_incomplete"};
inline constexpr std::string_view kPickOffsetRuntimeObjectUnbound{"pick_offset_runtime_object_unbound"};
inline constexpr std::string_view kPickPlacePlanningOwnerUnavailable{"pick_place_planning_owner_unavailable"};
inline constexpr std::string_view kPickPlacePublicIntentInvalid{"pick_place_public_intent_invalid"};
inline constexpr std::string_view kPickPlaceRequestIdDuplicate{"pick_place_request_id_duplicate"};
inline constexpr std::string_view kPickPlanningCancelled{"pick_planning_cancelled"};
inline constexpr std::string_view kPickPredecessorProjectionStale{"pick_predecessor_projection_stale"};
inline constexpr std::string_view kPickPublicPhaseContractInvalid{"pick_public_phase_contract_invalid"};
inline constexpr std::string_view kPickSelectedObjectNotDetached{"pick_selected_object_not_detached"};
inline constexpr std::string_view kPickTouchBodyBindingStale{"pick_touch_body_binding_stale"};
inline constexpr std::string_view kPlaceCarrierFrameUnresolved{"place_carrier_frame_unresolved"};
inline constexpr std::string_view kPlaceExecutionPlanInvalid{"place_execution_plan_invalid"};
inline constexpr std::string_view kPlacePlanningCancelled{"place_planning_cancelled"};
inline constexpr std::string_view kPlacePlanningRequestInvalid{"place_planning_request_invalid"};
inline constexpr std::string_view kPlacePredecessorProjectionStale{"place_predecessor_projection_stale"};
inline constexpr std::string_view kPlacePublicPhaseContractInvalid{"place_public_phase_contract_invalid"};
inline constexpr std::string_view kPlaceSelectedAttachmentMismatch{"place_selected_attachment_mismatch"};
inline constexpr std::string_view kPlaceSelectedAttachmentUnresolved{"place_selected_attachment_unresolved"};
inline constexpr std::string_view kPlaceSelectedCarrierFrameMismatch{"place_selected_carrier_frame_mismatch"};
inline constexpr std::string_view kPlanPreviewUnavailable{"plan_preview_unavailable"};
inline constexpr std::string_view kPlanRequestMemberCountInvalid{"plan_request_member_count_invalid"};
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
inline constexpr std::string_view kPlannerCapabilityBindingInvalid{"planner_capability_binding_invalid"};
inline constexpr std::string_view kPlannerOverrideInvalid{"planner_override_invalid"};
inline constexpr std::string_view kPlannerProjectionBindingInvalid{"planner_projection_binding_invalid"};
inline constexpr std::string_view kPlannerProjectionRetentionException{"planner_projection_retention_exception"};
inline constexpr std::string_view kPlannerProjectionRetentionFailed{"planner_projection_retention_failed"};
inline constexpr std::string_view kPlannerResultProjectionRevisionMismatch{"planner_result_projection_revision_mismatch"};
inline constexpr std::string_view kPlannerResultResourceProjectionMismatch{"planner_result_resource_projection_mismatch"};
inline constexpr std::string_view kPlanningAttemptIndexInvalid{"planning_attempt_index_invalid"};
inline constexpr std::string_view kPlanningCancelledByInterrupt{"planning_cancelled_by_interrupt"};
inline constexpr std::string_view kPlanningContractUnavailable{"planning_contract_unavailable"};
inline constexpr std::string_view kPlanningFailed{"planning_failed"};
inline constexpr std::string_view kPlanningJobExists{"planning_job_exists"};
inline constexpr std::string_view kPlanningJobUnfinished{"planning_job_unfinished"};
inline constexpr std::string_view kPlanningJobUnknown{"planning_job_unknown"};
inline constexpr std::string_view kPlanningPoolClosed{"planning_pool_closed"};
inline constexpr std::string_view kPlanningSceneProjectionNotConverged{"planning_scene_projection_not_converged"};
inline constexpr std::string_view kPlanningSceneSynchronizationException{"planning_scene_synchronization_exception"};
inline constexpr std::string_view kPlanningSceneSynchronizationFailed{"planning_scene_synchronization_failed"};
inline constexpr std::string_view kPlanningSceneSynchronizationInvalid{"planning_scene_synchronization_invalid"};
inline constexpr std::string_view kPlanningSceneSynchronizationRaced{"planning_scene_synchronization_raced"};
inline constexpr std::string_view kPlanningSceneSynchronizerTargetMissing{"planning_scene_synchronizer_target_missing"};
inline constexpr std::string_view kPlanningStartStateUnavailable{"planning_start_state_unavailable"};
inline constexpr std::string_view kPlanningTimeout{"planning_timeout"};
inline constexpr std::string_view kPneumaticCommandNotFinal{"pneumatic_command_not_final"};
inline constexpr std::string_view kPneumaticDeliveryNotConfirmed{"pneumatic_delivery_not_confirmed"};
inline constexpr std::string_view kPneumaticDisplayBindingNotExact{"pneumatic_display_binding_not_exact"};
inline constexpr std::string_view kPneumaticDisplayHasMeasuredSource{"pneumatic_display_has_measured_source"};
inline constexpr std::string_view kPneumaticDisplayResourceAliasesOtherTarget{"pneumatic_display_resource_aliases_other_target"};
inline constexpr std::string_view kPneumaticIoPresetsCoincident{"pneumatic_io_presets_coincident"};
inline constexpr std::string_view kPneumaticIoUnsupportedOnIsaac{"pneumatic_io_unsupported_on_isaac"};
inline constexpr std::string_view kPneumaticNoneOwnerMismatch{"pneumatic_none_owner_mismatch"};
inline constexpr std::string_view kPneumaticRouteUnavailable{"pneumatic_route_unavailable"};
inline constexpr std::string_view kPneumaticStopNotApplicable{"pneumatic_stop_not_applicable"};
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
inline constexpr std::string_view kPolicyFields{"policy_fields"};
inline constexpr std::string_view kPortOccupied{"port_occupied"};
inline constexpr std::string_view kPoseFrameMismatch{"pose_frame_mismatch"};
inline constexpr std::string_view kPoseMissing{"pose_missing"};
inline constexpr std::string_view kPoseObserverCellMismatch{"pose_observer_cell_mismatch"};
inline constexpr std::string_view kPoseSourceApplyFailed{"pose_source_apply_failed"};
inline constexpr std::string_view kPoseSourceBindingDuplicate{"pose_source_binding_duplicate"};
inline constexpr std::string_view kPoseSourceBindingIdInvalid{"pose_source_binding_id_invalid"};
inline constexpr std::string_view kPoseSourceBindingsEmpty{"pose_source_bindings_empty"};
inline constexpr std::string_view kPoseSourceConfigInvalid{"pose_source_config_invalid"};
inline constexpr std::string_view kPoseSourceExited{"pose_source_exited"};
inline constexpr std::string_view kPoseSourceJointNamesDuplicate{"pose_source_joint_names_duplicate"};
inline constexpr std::string_view kPoseSourceOwnerMismatch{"pose_source_owner_mismatch"};
inline constexpr std::string_view kPositionKindInvalid{"position_kind_invalid"};
inline constexpr std::string_view kPositiveAdmissionRequired{"positive_admission_required"};
inline constexpr std::string_view kPreDispatchFailureAfterRelease{"pre_dispatch_failure_after_release"};
inline constexpr std::string_view kPredecessorBindingRevisionConflict{"predecessor_binding_revision_conflict"};
inline constexpr std::string_view kPredecessorHandoverFailed{"predecessor_handover_failed"};
inline constexpr std::string_view kPredecessorNativeHostAmbiguous{"predecessor_native_host_ambiguous"};
inline constexpr std::string_view kPredecessorOrCandidateDomainsInvalid{"predecessor_or_candidate_domains_invalid"};
inline constexpr std::string_view kPredecessorSnapshotChanged{"predecessor_snapshot_changed"};
inline constexpr std::string_view kPredecessorSnapshotInvalid{"predecessor_snapshot_invalid"};
inline constexpr std::string_view kPredecessorSnapshotMissing{"predecessor_snapshot_missing"};
inline constexpr std::string_view kPrepareParticipantResultIdentityInvalid{"prepare_participant_result_identity_invalid"};
inline constexpr std::string_view kPrepareParticipantResultPresenceInvalid{"prepare_participant_result_presence_invalid"};
inline constexpr std::string_view kPrepareParticipantResultStateInvalid{"prepare_participant_result_state_invalid"};
inline constexpr std::string_view kPreparedActivationMismatch{"prepared_activation_mismatch"};
inline constexpr std::string_view kPreparedActivationUnverified{"prepared_activation_unverified"};
inline constexpr std::string_view kPreparedCancelTerminalFailed{"prepared_cancel_terminal_failed"};
inline constexpr std::string_view kPreparedCancellationTargetMissing{"prepared_cancellation_target_missing"};
inline constexpr std::string_view kPreparedCartesianWaypointMilestonesMismatch{"prepared_cartesian_waypoint_milestones_mismatch"};
inline constexpr std::string_view kPreparedCommandAlreadyDispatched{"prepared_command_already_dispatched"};
inline constexpr std::string_view kPreparedCommandAuthorityMismatch{"prepared_command_authority_mismatch"};
inline constexpr std::string_view kPreparedCommandCancelledPreDispatch{"prepared_command_cancelled_pre_dispatch"};
inline constexpr std::string_view kPreparedCommandDispatchException{"prepared_command_dispatch_exception"};
inline constexpr std::string_view kPreparedCommandDispatchMismatch{"prepared_command_dispatch_mismatch"};
inline constexpr std::string_view kPreparedCommandIdentityExhausted{"prepared_command_identity_exhausted"};
inline constexpr std::string_view kPreparedCommandIdentityMismatch{"prepared_command_identity_mismatch"};
inline constexpr std::string_view kPreparedCommandObservationIdentityMismatch{"prepared_command_observation_identity_mismatch"};
inline constexpr std::string_view kPreparedCommandObservationInvalid{"prepared_command_observation_invalid"};
inline constexpr std::string_view kPreparedCommandParticipantMissing{"prepared_command_participant_missing"};
inline constexpr std::string_view kPreparedCommandPrepareFailed{"prepared_command_prepare_failed"};
inline constexpr std::string_view kPreparedCommandProductMismatch{"prepared_command_product_mismatch"};
inline constexpr std::string_view kPreparedCommandSessionAllocationFailed{"prepared_command_session_allocation_failed"};
inline constexpr std::string_view kPreparedCommandSessionBusy{"prepared_command_session_busy"};
inline constexpr std::string_view kPreparedCommandSessionMissing{"prepared_command_session_missing"};
inline constexpr std::string_view kPreparedContractConflict{"prepared_contract_conflict"};
inline constexpr std::string_view kPreparedDispatchMembershipInvalid{"prepared_dispatch_membership_invalid"};
inline constexpr std::string_view kPreparedExecutionHandleMembershipMismatch{"prepared_execution_handle_membership_mismatch"};
inline constexpr std::string_view kPreparedExecutionHandleObserverMissing{"prepared_execution_handle_observer_missing"};
inline constexpr std::string_view kPreparedExecutionHandleRequestIdentityInvalid{"prepared_execution_handle_request_identity_invalid"};
inline constexpr std::string_view kPreparedExecutionNotQuiescent{"prepared_execution_not_quiescent"};
inline constexpr std::string_view kPreparedExecutionStale{"prepared_execution_stale"};
inline constexpr std::string_view kPreparedFaultStopPlanEncodingInvalid{"prepared_fault_stop_plan_encoding_invalid"};
inline constexpr std::string_view kPreparedGoalNotActive{"prepared_goal_not_active"};
inline constexpr std::string_view kPreparedMotionAlreadyDispatched{"prepared_motion_already_dispatched"};
inline constexpr std::string_view kPreparedMotionAuthorityMismatch{"prepared_motion_authority_mismatch"};
inline constexpr std::string_view kPreparedMotionCancelFailed{"prepared_motion_cancel_failed"};
inline constexpr std::string_view kPreparedMotionCancelThrew{"prepared_motion_cancel_threw"};
inline constexpr std::string_view kPreparedMotionCancelledBeforeDispatch{"prepared_motion_cancelled_before_dispatch"};
inline constexpr std::string_view kPreparedMotionCancelledBeforePlanning{"prepared_motion_cancelled_before_planning"};
inline constexpr std::string_view kPreparedMotionCancelledDuringCachedPlanValidation{"prepared_motion_cancelled_during_cached_plan_validation"};
inline constexpr std::string_view kPreparedMotionCancelledDuringPlanning{"prepared_motion_cancelled_during_planning"};
inline constexpr std::string_view kPreparedMotionCancelledDuringValidation{"prepared_motion_cancelled_during_validation"};
inline constexpr std::string_view kPreparedMotionCancelledDuringValidationReplan{"prepared_motion_cancelled_during_validation_replan"};
inline constexpr std::string_view kPreparedMotionCancelledPreDispatch{"prepared_motion_cancelled_pre_dispatch"};
inline constexpr std::string_view kPreparedMotionCollisionRulesMismatch{"prepared_motion_collision_rules_mismatch"};
inline constexpr std::string_view kPreparedMotionControlPathMissing{"prepared_motion_control_path_missing"};
inline constexpr std::string_view kPreparedMotionCursorInvalid{"prepared_motion_cursor_invalid"};
inline constexpr std::string_view kPreparedMotionDiagnosticsMissing{"prepared_motion_diagnostics_missing"};
inline constexpr std::string_view kPreparedMotionDispatchMismatch{"prepared_motion_dispatch_mismatch"};
inline constexpr std::string_view kPreparedMotionDispatchOutcomeUnresolved{"prepared_motion_dispatch_outcome_unresolved"};
inline constexpr std::string_view kPreparedMotionDispatchSourceInvalid{"prepared_motion_dispatch_source_invalid"};
inline constexpr std::string_view kPreparedMotionEndpointFrameMismatch{"prepared_motion_endpoint_frame_mismatch"};
inline constexpr std::string_view kPreparedMotionEvidenceIncomplete{"prepared_motion_evidence_incomplete"};
inline constexpr std::string_view kPreparedMotionEvidenceInvalid{"prepared_motion_evidence_invalid"};
inline constexpr std::string_view kPreparedMotionExecutionIdMismatch{"prepared_motion_execution_id_mismatch"};
inline constexpr std::string_view kPreparedMotionFaultStopPlanMismatch{"prepared_motion_fault_stop_plan_mismatch"};
inline constexpr std::string_view kPreparedMotionInterruptActionMissing{"prepared_motion_interrupt_action_missing"};
inline constexpr std::string_view kPreparedMotionInterruptStopPlanMissing{"prepared_motion_interrupt_stop_plan_missing"};
inline constexpr std::string_view kPreparedMotionInterruptStopProfileInvalid{"prepared_motion_interrupt_stop_profile_invalid"};
inline constexpr std::string_view kPreparedMotionObservationIdentityMismatch{"prepared_motion_observation_identity_mismatch"};
inline constexpr std::string_view kPreparedMotionObservationInvalid{"prepared_motion_observation_invalid"};
inline constexpr std::string_view kPreparedMotionOrdinaryStopPlanMismatch{"prepared_motion_ordinary_stop_plan_mismatch"};
inline constexpr std::string_view kPreparedMotionPrepareFailed{"prepared_motion_prepare_failed"};
inline constexpr std::string_view kPreparedMotionProductAllocationFailed{"prepared_motion_product_allocation_failed"};
inline constexpr std::string_view kPreparedMotionProductMismatch{"prepared_motion_product_mismatch"};
inline constexpr std::string_view kPreparedMotionProductMissing{"prepared_motion_product_missing"};
inline constexpr std::string_view kPreparedMotionSessionAllocationFailed{"prepared_motion_session_allocation_failed"};
inline constexpr std::string_view kPreparedMotionSessionMissing{"prepared_motion_session_missing"};
inline constexpr std::string_view kPreparedMotionWorkerExitedBeforeDispatch{"prepared_motion_worker_exited_before_dispatch"};
inline constexpr std::string_view kPreparedOperationParticipantInvalid{"prepared_operation_participant_invalid"};
inline constexpr std::string_view kPreparedOrdinaryStopPlanEncodingInvalid{"prepared_ordinary_stop_plan_encoding_invalid"};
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
inline constexpr std::string_view kPreparedParticipantCancelThrew{"prepared_participant_cancel_threw"};
inline constexpr std::string_view kPreparedParticipantNotAdmitted{"prepared_participant_not_admitted"};
inline constexpr std::string_view kPreparedParticipantReferentMismatch{"prepared_participant_referent_mismatch"};
inline constexpr std::string_view kPreparedParticipantStopPlanDigestMismatch{"prepared_participant_stop_plan_digest_mismatch"};
inline constexpr std::string_view kPreparedParticipantStopPlanInvalid{"prepared_participant_stop_plan_invalid"};
inline constexpr std::string_view kPreparedParticipantStopPlanMismatch{"prepared_participant_stop_plan_mismatch"};
inline constexpr std::string_view kPreparedPlanRequestEncodingInvalid{"prepared_plan_request_encoding_invalid"};
inline constexpr std::string_view kPreparedPlanningEvidenceEncodingInvalid{"prepared_planning_evidence_encoding_invalid"};
inline constexpr std::string_view kPreparedPlanningValueInvalid{"prepared_planning_value_invalid"};
inline constexpr std::string_view kPreparedReplacementConflict{"prepared_replacement_conflict"};
inline constexpr std::string_view kPreparedReplacementNotQuiescent{"prepared_replacement_not_quiescent"};
inline constexpr std::string_view kPreparedReplacementStale{"prepared_replacement_stale"};
inline constexpr std::string_view kPreparedRuntimeScaleBoundsMissing{"prepared_runtime_scale_bounds_missing"};
inline constexpr std::string_view kPreparedStartStateEncodingInvalid{"prepared_start_state_encoding_invalid"};
inline constexpr std::string_view kPreparedTrajectoryEncodingInvalid{"prepared_trajectory_encoding_invalid"};
inline constexpr std::string_view kPreparedTrajectoryResourceScopeMismatch{"prepared_trajectory_resource_scope_mismatch"};
inline constexpr std::string_view kPreparedValidationEvidenceEncodingInvalid{"prepared_validation_evidence_encoding_invalid"};
inline constexpr std::string_view kPreviewCapabilityCommandInvalid{"preview_capability_command_invalid"};
inline constexpr std::string_view kPreviewFailed{"preview_failed"};
inline constexpr std::string_view kPreviewPrimaryMotionInvalid{"preview_primary_motion_invalid"};
inline constexpr std::string_view kPreviousPublicationHeadMismatch{"previous_publication_head_mismatch"};
inline constexpr std::string_view kPrincipalIdMissing{"principal_id_missing"};
inline constexpr std::string_view kPrivateCollisionHandlesMustBeNull{"private_collision_handles_must_be_null"};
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
inline constexpr std::string_view kProgramArtifactOversized{"program_artifact_oversized"};
inline constexpr std::string_view kProgramArtifactOverwriteConfirmationRequired{"program_artifact_overwrite_confirmation_required"};
inline constexpr std::string_view kProgramArtifactParentNotFound{"program_artifact_parent_not_found"};
inline constexpr std::string_view kProgramArtifactPathInvalid{"program_artifact_path_invalid"};
inline constexpr std::string_view kProgramArtifactPermissionDenied{"program_artifact_permission_denied"};
inline constexpr std::string_view kProgramArtifactReadFailed{"program_artifact_read_failed"};
inline constexpr std::string_view kProgramArtifactRootsUnavailable{"program_artifact_roots_unavailable"};
inline constexpr std::string_view kProgramArtifactSerializationFailed{"program_artifact_serialization_failed"};
inline constexpr std::string_view kProgramArtifactSuffixInvalid{"program_artifact_suffix_invalid"};
inline constexpr std::string_view kProgramArtifactTargetInvalid{"program_artifact_target_invalid"};
inline constexpr std::string_view kProgramArtifactValidationFailed{"program_artifact_validation_failed"};
inline constexpr std::string_view kProgramArtifactWriteFailed{"program_artifact_write_failed"};
inline constexpr std::string_view kProgramBbAppliedProductStale{"program_bb_applied_product_stale"};
inline constexpr std::string_view kProgramBbAppliedProgramUnbound{"program_bb_applied_program_unbound"};
inline constexpr std::string_view kProgramBbAppliedRecordUnavailable{"program_bb_applied_record_unavailable"};
inline constexpr std::string_view kProgramBbApplyFenceHeld{"program_bb_apply_fence_held"};
inline constexpr std::string_view kProgramBbBaselineRequired{"program_bb_baseline_required"};
inline constexpr std::string_view kProgramBbBindingInvalid{"program_bb_binding_invalid"};
inline constexpr std::string_view kProgramBbContextConflict{"program_bb_context_conflict"};
inline constexpr std::string_view kProgramBbContextInvalid{"program_bb_context_invalid"};
inline constexpr std::string_view kProgramBbContextStale{"program_bb_context_stale"};
inline constexpr std::string_view kProgramBbCycleNotObserved{"program_bb_cycle_not_observed"};
inline constexpr std::string_view kProgramBbCycleStatusClosed{"program_bb_cycle_status_closed"};
inline constexpr std::string_view kProgramBbDuplicateKey{"program_bb_duplicate_key"};
inline constexpr std::string_view kProgramBbHandoffContextStale{"program_bb_handoff_context_stale"};
inline constexpr std::string_view kProgramBbInstallPredecessorStale{"program_bb_install_predecessor_stale"};
inline constexpr std::string_view kProgramBbKeyDescriptorInvalid{"program_bb_key_descriptor_invalid"};
inline constexpr std::string_view kProgramBbKeyInvalid{"program_bb_key_invalid"};
inline constexpr std::string_view kProgramBbKeyUnionMismatch{"program_bb_key_union_mismatch"};
inline constexpr std::string_view kProgramBbNamedApplyPending{"program_bb_named_apply_pending"};
inline constexpr std::string_view kProgramBbOwnerNotCurrent{"program_bb_owner_not_current"};
inline constexpr std::string_view kProgramBbPreviousSnapshotInvalid{"program_bb_previous_snapshot_invalid"};
inline constexpr std::string_view kProgramBbReceiptInvalid{"program_bb_receipt_invalid"};
inline constexpr std::string_view kProgramBbRequiredKeyTypeMismatch{"program_bb_required_key_type_mismatch"};
inline constexpr std::string_view kProgramBbScopeStale{"program_bb_scope_stale"};
inline constexpr std::string_view kProgramBbSequenceExhausted{"program_bb_sequence_exhausted"};
inline constexpr std::string_view kProgramBbSequenceGap{"program_bb_sequence_gap"};
inline constexpr std::string_view kProgramBbSequenceMismatch{"program_bb_sequence_mismatch"};
inline constexpr std::string_view kProgramBbSequenceStale{"program_bb_sequence_stale"};
inline constexpr std::string_view kProgramBbServiceMissing{"program_bb_service_missing"};
inline constexpr std::string_view kProgramBbServiceUnsupported{"program_bb_service_unsupported"};
inline constexpr std::string_view kProgramBbSourceBoundExceeded{"program_bb_source_bound_exceeded"};
inline constexpr std::string_view kProgramBbSourceCollision{"program_bb_source_collision"};
inline constexpr std::string_view kProgramBbSourceNotInstalled{"program_bb_source_not_installed"};
inline constexpr std::string_view kProgramBbSourceUnavailable{"program_bb_source_unavailable"};
inline constexpr std::string_view kProgramBbUpdateRequired{"program_bb_update_required"};
inline constexpr std::string_view kProgramBbValueBoundExceeded{"program_bb_value_bound_exceeded"};
inline constexpr std::string_view kProgramBbkeyPublicationFailed{"program_bbkey_publication_failed"};
inline constexpr std::string_view kProgramBbkeyPublicationUnavailable{"program_bbkey_publication_unavailable"};
inline constexpr std::string_view kProgramCaptureBindingUnavailable{"program_capture_binding_unavailable"};
inline constexpr std::string_view kProgramCaptureProductMismatch{"program_capture_product_mismatch"};
inline constexpr std::string_view kProgramCaptureResolutionFailed{"program_capture_resolution_failed"};
inline constexpr std::string_view kProgramCaptureSourceUnavailable{"program_capture_source_unavailable"};
inline constexpr std::string_view kProgramChildrenUnsettled{"program_children_unsettled"};
inline constexpr std::string_view kProgramComponentBodyRoleAmbiguous{"program_component_body_role_ambiguous"};
inline constexpr std::string_view kProgramComponentBodyRoleMissing{"program_component_body_role_missing"};
inline constexpr std::string_view kProgramComponentBodyRoleSpatiallyAmbiguous{"program_component_body_role_spatially_ambiguous"};
inline constexpr std::string_view kProgramControlIdentityInvalid{"program_control_identity_invalid"};
inline constexpr std::string_view kProgramControlSourceUnavailable{"program_control_source_unavailable"};
inline constexpr std::string_view kProgramControlStateSynchronizing{"program_control_state_synchronizing"};
inline constexpr std::string_view kProgramCycleAcceptedResetInvalid{"program_cycle_accepted_reset_invalid"};
inline constexpr std::string_view kProgramCycleAcquireOutcomeUnknown{"program_cycle_acquire_outcome_unknown"};
inline constexpr std::string_view kProgramCycleAdmissionUnavailable{"program_cycle_admission_unavailable"};
inline constexpr std::string_view kProgramCycleDraftAppliedMismatch{"program_cycle_draft_applied_mismatch"};
inline constexpr std::string_view kProgramCycleJournalInvalid{"program_cycle_journal_invalid"};
inline constexpr std::string_view kProgramCycleJournalUnavailable{"program_cycle_journal_unavailable"};
inline constexpr std::string_view kProgramCycleOwnerUnknown{"program_cycle_owner_unknown"};
inline constexpr std::string_view kProgramCycleProjectionInvalid{"program_cycle_projection_invalid"};
inline constexpr std::string_view kProgramCycleProjectionUnavailable{"program_cycle_projection_unavailable"};
inline constexpr std::string_view kProgramCycleReconciliationRequired{"program_cycle_reconciliation_required"};
inline constexpr std::string_view kProgramCycleRecoveryRequired{"program_cycle_recovery_required"};
inline constexpr std::string_view kProgramCycleResetFailed{"program_cycle_reset_failed"};
inline constexpr std::string_view kProgramCycleResetPersistentKeysFailed{"program_cycle_reset_persistent_keys_failed"};
inline constexpr std::string_view kProgramCycleResetPhaseInvalid{"program_cycle_reset_phase_invalid"};
inline constexpr std::string_view kProgramCycleResetPositionFailed{"program_cycle_reset_position_failed"};
inline constexpr std::string_view kProgramCycleResetPositionUnavailable{"program_cycle_reset_position_unavailable"};
inline constexpr std::string_view kProgramCycleResetRequired{"program_cycle_reset_required"};
inline constexpr std::string_view kProgramCycleResetScenePreparationFailed{"program_cycle_reset_scene_preparation_failed"};
inline constexpr std::string_view kProgramCycleResetStale{"program_cycle_reset_stale"};
inline constexpr std::string_view kProgramCycleResetStopFailed{"program_cycle_reset_stop_failed"};
inline constexpr std::string_view kProgramCycleResetStopUnsettled{"program_cycle_reset_stop_unsettled"};
inline constexpr std::string_view kProgramCycleResetting{"program_cycle_resetting"};
inline constexpr std::string_view kProgramCycleSettlementInvalid{"program_cycle_settlement_invalid"};
inline constexpr std::string_view kProgramCycleStateIdleAfterReset{"program_cycle_state_idle_after_reset"};
inline constexpr std::string_view kProgramCycleStateRecoveryRequired{"program_cycle_state_recovery_required"};
inline constexpr std::string_view kProgramCycleStateResetting{"program_cycle_state_resetting"};
inline constexpr std::string_view kProgramCycleStateRunning{"program_cycle_state_running"};
inline constexpr std::string_view kProgramCycleStateStarting{"program_cycle_state_starting"};
inline constexpr std::string_view kProgramCycleStateTerminalAwaitingReset{"program_cycle_state_terminal_awaiting_reset"};
inline constexpr std::string_view kProgramCycleStatusIdentityInvalid{"program_cycle_status_identity_invalid"};
inline constexpr std::string_view kProgramCycleStatusShapeInvalid{"program_cycle_status_shape_invalid"};
inline constexpr std::string_view kProgramDiagnosticInvalid{"program_diagnostic_invalid"};
inline constexpr std::string_view kProgramEndEffectorTcpUnavailable{"program_end_effector_tcp_unavailable"};
inline constexpr std::string_view kProgramEngineInternalError{"program_engine_internal_error"};
inline constexpr std::string_view kProgramEngineSilent{"program_engine_silent"};
inline constexpr std::string_view kProgramExecutionCaptureBindingMismatch{"program_execution_capture_binding_mismatch"};
inline constexpr std::string_view kProgramExecutionCaptureEffectsInvalid{"program_execution_capture_effects_invalid"};
inline constexpr std::string_view kProgramExecutionCaptureInvalid{"program_execution_capture_invalid"};
inline constexpr std::string_view kProgramExecutionCaptureLate{"program_execution_capture_late"};
inline constexpr std::string_view kProgramExecutionCaptureMismatch{"program_execution_capture_mismatch"};
inline constexpr std::string_view kProgramExecutionCaptureMissing{"program_execution_capture_missing"};
inline constexpr std::string_view kProgramExecutionCaptureNodesInvalid{"program_execution_capture_nodes_invalid"};
inline constexpr std::string_view kProgramExecutionCaptureRebound{"program_execution_capture_rebound"};
inline constexpr std::string_view kProgramExecutionCaptureSelectionsInvalid{"program_execution_capture_selections_invalid"};
inline constexpr std::string_view kProgramExecutionCaptureStale{"program_execution_capture_stale"};
inline constexpr std::string_view kProgramExecutionOwnerUnavailable{"program_execution_owner_unavailable"};
inline constexpr std::string_view kProgramExecutionPolicyUnsupported{"program_execution_policy_unsupported"};
inline constexpr std::string_view kProgramExecutionScopeCapacityExhausted{"program_execution_scope_capacity_exhausted"};
inline constexpr std::string_view kProgramExecutionScopeDuplicate{"program_execution_scope_duplicate"};
inline constexpr std::string_view kProgramExecutionScopeEffectMismatch{"program_execution_scope_effect_mismatch"};
inline constexpr std::string_view kProgramExecutionScopeMissing{"program_execution_scope_missing"};
inline constexpr std::string_view kProgramExecutionScopeUnavailable{"program_execution_scope_unavailable"};
inline constexpr std::string_view kProgramExecutionScopeUnknown{"program_execution_scope_unknown"};
inline constexpr std::string_view kProgramFormatUnsupported{"program_format_unsupported"};
inline constexpr std::string_view kProgramFrameResolutionContextInvalid{"program_frame_resolution_context_invalid"};
inline constexpr std::string_view kProgramFrameRoleAmbiguous{"program_frame_role_ambiguous"};
inline constexpr std::string_view kProgramFrameRoleMissing{"program_frame_role_missing"};
inline constexpr std::string_view kProgramHaltReleaseStale{"program_halt_release_stale"};
inline constexpr std::string_view kProgramHaltResumeUnavailable{"program_halt_resume_unavailable"};
inline constexpr std::string_view kProgramHaltTaskObservationPending{"program_halt_task_observation_pending"};
inline constexpr std::string_view kProgramHaltTaskStateUnknown{"program_halt_task_state_unknown"};
inline constexpr std::string_view kProgramInterventionPortUnavailable{"program_intervention_port_unavailable"};
inline constexpr std::string_view kProgramInterventionRecordFailed{"program_intervention_record_failed"};
inline constexpr std::string_view kProgramInterventionStateUnknown{"program_intervention_state_unknown"};
inline constexpr std::string_view kProgramManualResultForbidden{"program_manual_result_forbidden"};
inline constexpr std::string_view kProgramMotionBindingStale{"program_motion_binding_stale"};
inline constexpr std::string_view kProgramMotionContinuationMismatch{"program_motion_continuation_mismatch"};
inline constexpr std::string_view kProgramMotionLimitConflict{"program_motion_limit_conflict"};
inline constexpr std::string_view kProgramMotionResumeIncomplete{"program_motion_resume_incomplete"};
inline constexpr std::string_view kProgramMotionRunning{"program_motion_running"};
inline constexpr std::string_view kProgramMotionStopInvalid{"program_motion_stop_invalid"};
inline constexpr std::string_view kProgramMotionStopOutcomeUnknown{"program_motion_stop_outcome_unknown"};
inline constexpr std::string_view kProgramNodeAvailabilityIncompatible{"program_node_availability_incompatible"};
inline constexpr std::string_view kProgramNodeAvailabilityStale{"program_node_availability_stale"};
inline constexpr std::string_view kProgramNodeClaimConflict{"program_node_claim_conflict"};
inline constexpr std::string_view kProgramNodeCycleNotCurrent{"program_node_cycle_not_current"};
inline constexpr std::string_view kProgramNodeDependenciesNotCurrent{"program_node_dependencies_not_current"};
inline constexpr std::string_view kProgramNodeEvidenceInvalid{"program_node_evidence_invalid"};
inline constexpr std::string_view kProgramNodeFailed{"program_node_failed"};
inline constexpr std::string_view kProgramNodeInterrupted{"program_node_interrupted"};
inline constexpr std::string_view kProgramNodeInvalid{"program_node_invalid"};
inline constexpr std::string_view kProgramNodeIoSourceUnavailable{"program_node_io_source_unavailable"};
inline constexpr std::string_view kProgramNodeParentNotCurrent{"program_node_parent_not_current"};
inline constexpr std::string_view kProgramNodePreviewAttemptStale{"program_node_preview_attempt_stale"};
inline constexpr std::string_view kProgramNodePreviewBusy{"program_node_preview_busy"};
inline constexpr std::string_view kProgramNodePreviewIdentityStale{"program_node_preview_identity_stale"};
inline constexpr std::string_view kProgramNodePreviewInputInvalid{"program_node_preview_input_invalid"};
inline constexpr std::string_view kProgramNodeStopFenceActive{"program_node_stop_fence_active"};
inline constexpr std::string_view kProgramNodeUnknown{"program_node_unknown"};
inline constexpr std::string_view kProgramNotExecutable{"program_not_executable"};
inline constexpr std::string_view kProgramNotSelected{"program_not_selected"};
inline constexpr std::string_view kProgramRecordsFrameInvalid{"program_records_frame_invalid"};
inline constexpr std::string_view kProgramRecoveryOfferRevisionExhausted{"program_recovery_offer_revision_exhausted"};
inline constexpr std::string_view kProgramRecoveryResolutionFailed{"program_recovery_resolution_failed"};
inline constexpr std::string_view kProgramReferenceCaptureIdentityMismatch{"program_reference_capture_identity_mismatch"};
inline constexpr std::string_view kProgramReferenceCellFrameMismatch{"program_reference_cell_frame_mismatch"};
inline constexpr std::string_view kProgramReferenceCompiledFrameAmbiguous{"program_reference_compiled_frame_ambiguous"};
inline constexpr std::string_view kProgramReferenceContextCaptureUnavailable{"program_reference_context_capture_unavailable"};
inline constexpr std::string_view kProgramReferenceContextInvalid{"program_reference_context_invalid"};
inline constexpr std::string_view kProgramReferenceContextMismatch{"program_reference_context_mismatch"};
inline constexpr std::string_view kProgramReferenceFramePathAmbiguous{"program_reference_frame_path_ambiguous"};
inline constexpr std::string_view kProgramReferenceFramePathMissing{"program_reference_frame_path_missing"};
inline constexpr std::string_view kProgramReferenceFrameViewInvalid{"program_reference_frame_view_invalid"};
inline constexpr std::string_view kProgramReferenceFrameViewMissing{"program_reference_frame_view_missing"};
inline constexpr std::string_view kProgramReferenceRobotNotLocal{"program_reference_robot_not_local"};
inline constexpr std::string_view kProgramReferenceShapeInvalid{"program_reference_shape_invalid"};
inline constexpr std::string_view kProgramReferenceStartStateMismatch{"program_reference_start_state_mismatch"};
inline constexpr std::string_view kProgramReferenceStartStateShapeMismatch{"program_reference_start_state_shape_mismatch"};
inline constexpr std::string_view kProgramReferenceStateCaptureConflict{"program_reference_state_capture_conflict"};
inline constexpr std::string_view kProgramReferenceTypeInvalid{"program_reference_type_invalid"};
inline constexpr std::string_view kProgramReferenceValidationFailed{"program_reference_validation_failed"};
inline constexpr std::string_view kProgramResetAcceptedIdentityMismatch{"program_reset_accepted_identity_mismatch"};
inline constexpr std::string_view kProgramResetChildUnsettled{"program_reset_child_unsettled"};
inline constexpr std::string_view kProgramResetClaimContextInvalid{"program_reset_claim_context_invalid"};
inline constexpr std::string_view kProgramResetClaimNotExact{"program_reset_claim_not_exact"};
inline constexpr std::string_view kProgramResetClaimShapeInvalid{"program_reset_claim_shape_invalid"};
inline constexpr std::string_view kProgramResetEffectsNotSettled{"program_reset_effects_not_settled"};
inline constexpr std::string_view kProgramResetNotCurrent{"program_reset_not_current"};
inline constexpr std::string_view kProgramResetPositionAuthorizationInvalid{"program_reset_position_authorization_invalid"};
inline constexpr std::string_view kProgramResetPositionCancelled{"program_reset_position_cancelled"};
inline constexpr std::string_view kProgramResetPositionTimeout{"program_reset_position_timeout"};
inline constexpr std::string_view kProgramResetPositionUnavailable{"program_reset_position_unavailable"};
inline constexpr std::string_view kProgramResetResourcesNotSettled{"program_reset_resources_not_settled"};
inline constexpr std::string_view kProgramResetSceneAuthorizationInvalid{"program_reset_scene_authorization_invalid"};
inline constexpr std::string_view kProgramResetSceneNotSelected{"program_reset_scene_not_selected"};
inline constexpr std::string_view kProgramResetStatusMismatch{"program_reset_status_mismatch"};
inline constexpr std::string_view kProgramResetStatusNotCurrent{"program_reset_status_not_current"};
inline constexpr std::string_view kProgramRevertNothingToRevert{"program_revert_nothing_to_revert"};
inline constexpr std::string_view kProgramRunAdmissionFailed{"program_run_admission_failed"};
inline constexpr std::string_view kProgramRunAdmissionInFlight{"program_run_admission_in_flight"};
inline constexpr std::string_view kProgramRunAdmissionInvariant{"program_run_admission_invariant"};
inline constexpr std::string_view kProgramRunAlreadyActive{"program_run_already_active"};
inline constexpr std::string_view kProgramRunAppliedSelectionStale{"program_run_applied_selection_stale"};
inline constexpr std::string_view kProgramRunBindingInvalid{"program_run_binding_invalid"};
inline constexpr std::string_view kProgramRunCaptureInvalid{"program_run_capture_invalid"};
inline constexpr std::string_view kProgramRunCleanupFailed{"program_run_cleanup_failed"};
inline constexpr std::string_view kProgramRunContextUnavailable{"program_run_context_unavailable"};
inline constexpr std::string_view kProgramRunDraftAppliedMismatch{"program_run_draft_applied_mismatch"};
inline constexpr std::string_view kProgramRunEndRequestAttributionInvalid{"program_run_end_request_attribution_invalid"};
inline constexpr std::string_view kProgramRunEndRequestContextInvalid{"program_run_end_request_context_invalid"};
inline constexpr std::string_view kProgramRunEndRunInvalid{"program_run_end_run_invalid"};
inline constexpr std::string_view kProgramRunHistoryFull{"program_run_history_full"};
inline constexpr std::string_view kProgramRunIdInvalid{"program_run_id_invalid"};
inline constexpr std::string_view kProgramRunIdentityMismatch{"program_run_identity_mismatch"};
inline constexpr std::string_view kProgramRunIndexRequestInvalid{"program_run_index_request_invalid"};
inline constexpr std::string_view kProgramRunNotFound{"program_run_not_found"};
inline constexpr std::string_view kProgramRunPathInvalid{"program_run_path_invalid"};
inline constexpr std::string_view kProgramRunRecoveryFenceUnavailable{"program_run_recovery_fence_unavailable"};
inline constexpr std::string_view kProgramRunRequestConflict{"program_run_request_conflict"};
inline constexpr std::string_view kProgramRunSchedulingFailed{"program_run_scheduling_failed"};
inline constexpr std::string_view kProgramRunScopeUnknown{"program_run_scope_unknown"};
inline constexpr std::string_view kProgramRunStartedThenFailed{"program_run_started_then_failed"};
inline constexpr std::string_view kProgramRunStateFailed{"program_run_state_failed"};
inline constexpr std::string_view kProgramRunStateFinalizing{"program_run_state_finalizing"};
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
inline constexpr std::string_view kProgramRunStopGenerationMismatch{"program_run_stop_generation_mismatch"};
inline constexpr std::string_view kProgramRunTerminalObserverUnavailable{"program_run_terminal_observer_unavailable"};
inline constexpr std::string_view kProgramRunnerConfigurationInvalid{"program_runner_configuration_invalid"};
inline constexpr std::string_view kProgramRunnerContactLossInvalid{"program_runner_contact_loss_invalid"};
inline constexpr std::string_view kProgramRunnerContactLossStale{"program_runner_contact_loss_stale"};
inline constexpr std::string_view kProgramRunnerContactLost{"program_runner_contact_lost"};
inline constexpr std::string_view kProgramRunnerHttpError{"program_runner_http_error"};
inline constexpr std::string_view kProgramRunnerManagerLivenessUnavailable{"program_runner_manager_liveness_unavailable"};
inline constexpr std::string_view kProgramRunnerRequestBodyOversized{"program_runner_request_body_oversized"};
inline constexpr std::string_view kProgramRunnerResponseInvalid{"program_runner_response_invalid"};
inline constexpr std::string_view kProgramRunnerResponseOversized{"program_runner_response_oversized"};
inline constexpr std::string_view kProgramRunnerShutdownFailed{"program_runner_shutdown_failed"};
inline constexpr std::string_view kProgramRunnerSimulationOwnerUnavailable{"program_runner_simulation_owner_unavailable"};
inline constexpr std::string_view kProgramRunnerSocketUnavailable{"program_runner_socket_unavailable"};
inline constexpr std::string_view kProgramRunnerUnavailable{"program_runner_unavailable"};
inline constexpr std::string_view kProgramRuntimeControlOutcomeUnknown{"program_runtime_control_outcome_unknown"};
inline constexpr std::string_view kProgramRuntimeControlRejected{"program_runtime_control_rejected"};
inline constexpr std::string_view kProgramRuntimeControlRevisionExhausted{"program_runtime_control_revision_exhausted"};
inline constexpr std::string_view kProgramRuntimeControlStale{"program_runtime_control_stale"};
inline constexpr std::string_view kProgramRuntimeControlsInvalid{"program_runtime_controls_invalid"};
inline constexpr std::string_view kProgramRuntimeControlsUnavailable{"program_runtime_controls_unavailable"};
inline constexpr std::string_view kProgramRuntimeFailed{"program_runtime_failed"};
inline constexpr std::string_view kProgramRuntimeObjectMissing{"program_runtime_object_missing"};
inline constexpr std::string_view kProgramRuntimeOwnerUnavailable{"program_runtime_owner_unavailable"};
inline constexpr std::string_view kProgramRuntimeRetryCountExhausted{"program_runtime_retry_count_exhausted"};
inline constexpr std::string_view kProgramRuntimeRetryForbiddenByPolicy{"program_runtime_retry_forbidden_by_policy"};
inline constexpr std::string_view kProgramRuntimeRetryLimitReached{"program_runtime_retry_limit_reached"};
inline constexpr std::string_view kProgramSceneAttachmentMismatch{"program_scene_attachment_mismatch"};
inline constexpr std::string_view kProgramSceneCarrierAmbiguous{"program_scene_carrier_ambiguous"};
inline constexpr std::string_view kProgramSceneCarrierMissing{"program_scene_carrier_missing"};
inline constexpr std::string_view kProgramScenePreparationFailed{"program_scene_preparation_failed"};
inline constexpr std::string_view kProgramScenePreparationInvalid{"program_scene_preparation_invalid"};
inline constexpr std::string_view kProgramSceneResourceCellMismatch{"program_scene_resource_cell_mismatch"};
inline constexpr std::string_view kProgramSceneResourceMissing{"program_scene_resource_missing"};
inline constexpr std::string_view kProgramSelectedProductMismatch{"program_selected_product_mismatch"};
inline constexpr std::string_view kProgramSelectedProductsUnavailable{"program_selected_products_unavailable"};
inline constexpr std::string_view kProgramSelectedRecordInvalid{"program_selected_record_invalid"};
inline constexpr std::string_view kProgramSelectionInvalid{"program_selection_invalid"};
inline constexpr std::string_view kProgramSelectionManualOperationActive{"program_selection_manual_operation_active"};
inline constexpr std::string_view kProgramSelectionNotReleasable{"program_selection_not_releasable"};
inline constexpr std::string_view kProgramSelectionObservationUnavailable{"program_selection_observation_unavailable"};
inline constexpr std::string_view kProgramSelectionOwnerMissing{"program_selection_owner_missing"};
inline constexpr std::string_view kProgramSelectionRecoveryRequired{"program_selection_recovery_required"};
inline constexpr std::string_view kProgramSelectionRevisionExhausted{"program_selection_revision_exhausted"};
inline constexpr std::string_view kProgramSelectionRevisionStale{"program_selection_revision_stale"};
inline constexpr std::string_view kProgramSelectionStale{"program_selection_stale"};
inline constexpr std::string_view kProgramSelectionUnknown{"program_selection_unknown"};
inline constexpr std::string_view kProgramTerminalScopeNotSettled{"program_terminal_scope_not_settled"};
inline constexpr std::string_view kProgramTickWorkerFailed{"program_tick_worker_failed"};
inline constexpr std::string_view kProgramTicksLate{"program_ticks_late"};
inline constexpr std::string_view kProgramTreeFailed{"program_tree_failed"};
inline constexpr std::string_view kProgramWorkspaceInvalid{"program_workspace_invalid"};
inline constexpr std::string_view kProgressCursorInvalid{"progress_cursor_invalid"};
inline constexpr std::string_view kProgressCursorStale{"progress_cursor_stale"};
inline constexpr std::string_view kProgressGenerationMismatch{"progress_generation_mismatch"};
inline constexpr std::string_view kProjectionBootstrapPrerequisiteMismatch{"projection_bootstrap_prerequisite_mismatch"};
inline constexpr std::string_view kProjectionRevisionInvalid{"projection_revision_invalid"};
inline constexpr std::string_view kProjectionStateUncertain{"projection_state_uncertain"};
inline constexpr std::string_view kPublicationParentMismatch{"publication_parent_mismatch"};
inline constexpr std::string_view kPublicationSnapshotIdentityMismatch{"publication_snapshot_identity_mismatch"};
inline constexpr std::string_view kPublishedRuntimeCollisionSnapshotException{"published_runtime_collision_snapshot_exception"};
inline constexpr std::string_view kQualifiedCandidateDomainMismatch{"qualified_candidate_domain_mismatch"};
inline constexpr std::string_view kQualifiedRuntimeProfiles{"qualified_runtime_profiles"};
inline constexpr std::string_view kQuinticPositionBoundsArithmeticOverflow{"quintic_position_bounds_arithmetic_overflow"};
inline constexpr std::string_view kQuinticPositionBoundsInputInvalid{"quintic_position_bounds_input_invalid"};
inline constexpr std::string_view kReadFailed{"read_failed"};
inline constexpr std::string_view kReadinessSnapshotInvalid{"readiness_snapshot_invalid"};
inline constexpr std::string_view kRealPneumaticIoNotWired{"real_pneumatic_io_not_wired"};
inline constexpr std::string_view kRebindIngressFailed{"rebind_ingress_failed"};
inline constexpr std::string_view kRebindInvalid{"rebind_invalid"};
inline constexpr std::string_view kRebindStaleOrChanged{"rebind_stale_or_changed"};
inline constexpr std::string_view kReceiverTimeInvalid{"receiver_time_invalid"};
inline constexpr std::string_view kRecognizedStopBodyOversized{"recognized_stop_body_oversized"};
inline constexpr std::string_view kRecognizedStopIngressAttributionInvalid{"recognized_stop_ingress_attribution_invalid"};
inline constexpr std::string_view kRecognizedStopIngressLabelInvalid{"recognized_stop_ingress_label_invalid"};
inline constexpr std::string_view kRecognizedStopIngressReasonInvalid{"recognized_stop_ingress_reason_invalid"};
inline constexpr std::string_view kRecognizedStopIngressRouteInvalid{"recognized_stop_ingress_route_invalid"};
inline constexpr std::string_view kRecognizedStopPayloadInvalid{"recognized_stop_payload_invalid"};
inline constexpr std::string_view kRecognizedStopStartNotCurrent{"recognized_stop_start_not_current"};
inline constexpr std::string_view kReconciliationEvidenceInvalid{"reconciliation_evidence_invalid"};
inline constexpr std::string_view kReconciliationIdentityOrStateMismatch{"reconciliation_identity_or_state_mismatch"};
inline constexpr std::string_view kRecontactAfterRelease{"recontact_after_release"};
inline constexpr std::string_view kRecontactPenetrationExceedsPolicy{"recontact_penetration_exceeds_policy"};
inline constexpr std::string_view kRecoverableSubstitutionReasonInvalid{"recoverable_substitution_reason_invalid"};
inline constexpr std::string_view kRecoverableSubstitutionReasonWithoutModeChange{"recoverable_substitution_reason_without_mode_change"};
inline constexpr std::string_view kRecoveryActionAccepted{"recovery_action_accepted"};
inline constexpr std::string_view kRecoveryActionRejected{"recovery_action_rejected"};
inline constexpr std::string_view kRecoveryAssessmentUnavailable{"recovery_assessment_unavailable"};
inline constexpr std::string_view kRecoveryExpectedClaimInvalid{"recovery_expected_claim_invalid"};
inline constexpr std::string_view kRecoveryExpectedReleaseInvalid{"recovery_expected_release_invalid"};
inline constexpr std::string_view kRecoveryExpectedReleaseNotExact{"recovery_expected_release_not_exact"};
inline constexpr std::string_view kRecoveryFootprintEntryInvalid{"recovery_footprint_entry_invalid"};
inline constexpr std::string_view kRecoveryFootprintExceeded{"recovery_footprint_exceeded"};
inline constexpr std::string_view kRecoveryFootprintInputInvalid{"recovery_footprint_input_invalid"};
inline constexpr std::string_view kRecoveryLatchMissing{"recovery_latch_missing"};
inline constexpr std::string_view kRecoveryLatchNotRetryable{"recovery_latch_not_retryable"};
inline constexpr std::string_view kRecoveryNodeUnavailable{"recovery_node_unavailable"};
inline constexpr std::string_view kRecoveryPortUnavailable{"recovery_port_unavailable"};
inline constexpr std::string_view kRecoveryReceiptClaimInvalid{"recovery_receipt_claim_invalid"};
inline constexpr std::string_view kRecoveryReceiptHeldClaimInvalid{"recovery_receipt_held_claim_invalid"};
inline constexpr std::string_view kRecoveryReceiptHeldInventoryMismatch{"recovery_receipt_held_inventory_mismatch"};
inline constexpr std::string_view kRecoveryReceiptInventoryInvalid{"recovery_receipt_inventory_invalid"};
inline constexpr std::string_view kRecoveryReceiptReleaseInvalid{"recovery_receipt_release_invalid"};
inline constexpr std::string_view kRecoveryReceiptReleaseNotExact{"recovery_receipt_release_not_exact"};
inline constexpr std::string_view kRecoveryReceiptStatusShapeInvalid{"recovery_receipt_status_shape_invalid"};
inline constexpr std::string_view kRecoveryRejected{"recovery_rejected"};
inline constexpr std::string_view kRecoveryUnavailable{"recovery_unavailable"};
inline constexpr std::string_view kReferenceAmbiguous{"reference_ambiguous"};
inline constexpr std::string_view kReferenceRequired{"reference_required"};
inline constexpr std::string_view kReferenceResolverTargetMissing{"reference_resolver_target_missing"};
inline constexpr std::string_view kRefusedByPriority{"refused_by_priority"};
inline constexpr std::string_view kRegionFrameMismatch{"region_frame_mismatch"};
inline constexpr std::string_view kRejectedResultCannotBeConfirmed{"rejected_result_cannot_be_confirmed"};
inline constexpr std::string_view kRejectedResultMissingError{"rejected_result_missing_error"};
inline constexpr std::string_view kRelativeJointHasReference{"relative_joint_has_reference"};
inline constexpr std::string_view kRelativeJointResultNotFinite{"relative_joint_result_not_finite"};
inline constexpr std::string_view kRelativeJointStartStateDuplicateJoint{"relative_joint_start_state_duplicate_joint"};
inline constexpr std::string_view kRelativeJointStartStateIncomplete{"relative_joint_start_state_incomplete"};
inline constexpr std::string_view kRelativeJointStartStateUnavailable{"relative_joint_start_state_unavailable"};
inline constexpr std::string_view kRelativeJointStartStateUnitMismatch{"relative_joint_start_state_unit_mismatch"};
inline constexpr std::string_view kRelativeJointUnknownJoint{"relative_joint_unknown_joint"};
inline constexpr std::string_view kRelativeMotionPreviewUnsupported{"relative_motion_preview_unsupported"};
inline constexpr std::string_view kRelativeMotionTypeUnsupported{"relative_motion_type_unsupported"};
inline constexpr std::string_view kRelativeNamedTargetUnsupported{"relative_named_target_unsupported"};
inline constexpr std::string_view kRelativeReferenceContextUnavailable{"relative_reference_context_unavailable"};
inline constexpr std::string_view kRelativeStartStateUnavailable{"relative_start_state_unavailable"};
inline constexpr std::string_view kRelativeTargetReferenceMissing{"relative_target_reference_missing"};
inline constexpr std::string_view kReleaseHoldEnded{"release_hold_ended"};
inline constexpr std::string_view kReleaseIdentityInvalid{"release_identity_invalid"};
inline constexpr std::string_view kReleasedPreparedProductMissing{"released_prepared_product_missing"};
inline constexpr std::string_view kRemoteProtocolInvalid{"remote_protocol_invalid"};
inline constexpr std::string_view kRequestIdConflict{"request_id_conflict"};
inline constexpr std::string_view kRequestKeyInvalid{"request_key_invalid"};
inline constexpr std::string_view kRequestKeyRequired{"request_key_required"};
inline constexpr std::string_view kRequestLedgerFull{"request_ledger_full"};
inline constexpr std::string_view kRequestResultCompacted{"request_result_compacted"};
inline constexpr std::string_view kRequestResultExpired{"request_result_expired"};
inline constexpr std::string_view kRequestReuseConflict{"request_reuse_conflict"};
inline constexpr std::string_view kRequiredApiContractMissing{"required_api_contract_missing"};
inline constexpr std::string_view kRequiredCapabilityMissing{"required_capability_missing"};
inline constexpr std::string_view kRequiredMemberMissing{"required_member_missing"};
inline constexpr std::string_view kRequiredSetFields{"required_set_fields"};
inline constexpr std::string_view kRequiredSetRebindIdentityInvalid{"required_set_rebind_identity_invalid"};
inline constexpr std::string_view kRequirementContentNotCanonical{"requirement_content_not_canonical"};
inline constexpr std::string_view kRequirementDigestMismatch{"requirement_digest_mismatch"};
inline constexpr std::string_view kRequirementEncodingFailed{"requirement_encoding_failed"};
inline constexpr std::string_view kRequirementNotLocallyValid{"requirement_not_locally_valid"};
inline constexpr std::string_view kResetAfterCertifiedContainment{"reset_after_certified_containment"};
inline constexpr std::string_view kResetFailed{"reset_failed"};
inline constexpr std::string_view kResetPositionAcknowledgmentTimeout{"reset_position_acknowledgment_timeout"};
inline constexpr std::string_view kResetPositionArmInactive{"reset_position_arm_inactive"};
inline constexpr std::string_view kResetPositionArmOwnerMissing{"reset_position_arm_owner_missing"};
inline constexpr std::string_view kResetPositionBindingUnsupported{"reset_position_binding_unsupported"};
inline constexpr std::string_view kResetPositionCancelled{"reset_position_cancelled"};
inline constexpr std::string_view kResetPositionCommandPublicationFailed{"reset_position_command_publication_failed"};
inline constexpr std::string_view kResetPositionControllerNotActive{"reset_position_controller_not_active"};
inline constexpr std::string_view kResetPositionControllerUnavailable{"reset_position_controller_unavailable"};
inline constexpr std::string_view kResetPositionDeploymentChanged{"reset_position_deployment_changed"};
inline constexpr std::string_view kResetPositionDeploymentUnavailable{"reset_position_deployment_unavailable"};
inline constexpr std::string_view kResetPositionDiskCannotKeepRecords{"reset_position_disk_cannot_keep_records"};
inline constexpr std::string_view kResetPositionEffectException{"reset_position_effect_exception"};
inline constexpr std::string_view kResetPositionJointOrderMismatch{"reset_position_joint_order_mismatch"};
inline constexpr std::string_view kResetPositionLifecycleUnavailable{"reset_position_lifecycle_unavailable"};
inline constexpr std::string_view kResetPositionNoArm{"reset_position_no_arm"};
inline constexpr std::string_view kResetPositionObservationMissing{"reset_position_observation_missing"};
inline constexpr std::string_view kResetPositionRawSourceMissing{"reset_position_raw_source_missing"};
inline constexpr std::string_view kResetPositionRawSourceOrder{"reset_position_raw_source_order"};
inline constexpr std::string_view kResetPositionRawSourceUnavailable{"reset_position_raw_source_unavailable"};
inline constexpr std::string_view kResetPositionSimulatorUnsupported{"reset_position_simulator_unsupported"};
inline constexpr std::string_view kResetPositionSwitchFailed{"reset_position_switch_failed"};
inline constexpr std::string_view kResetPositionWriteBaselineMissing{"reset_position_write_baseline_missing"};
inline constexpr std::string_view kResolvedCollisionRulesIdentityFailed{"resolved_collision_rules_identity_failed"};
inline constexpr std::string_view kResolvedResourceMissingFromObservedState{"resolved_resource_missing_from_observed_state"};
inline constexpr std::string_view kResolvedResourceProjectionShapeMismatch{"resolved_resource_projection_shape_mismatch"};
inline constexpr std::string_view kResolvedRuntimeScaleBindingMismatch{"resolved_runtime_scale_binding_mismatch"};
inline constexpr std::string_view kResolvedRuntimeScaleCommandInvalid{"resolved_runtime_scale_command_invalid"};
inline constexpr std::string_view kResolvedRuntimeScaleInitialGenerationInvalid{"resolved_runtime_scale_initial_generation_invalid"};
inline constexpr std::string_view kResolvedSceneTransactionMismatch{"resolved_scene_transaction_mismatch"};
inline constexpr std::string_view kResolvedStopBasePlanDecodeFailed{"resolved_stop_base_plan_decode_failed"};
inline constexpr std::string_view kResolvedStopBasePlanIdMismatch{"resolved_stop_base_plan_id_mismatch"};
inline constexpr std::string_view kResolvedStopBasePlanInvalid{"resolved_stop_base_plan_invalid"};
inline constexpr std::string_view kResolvedStopBasePlanNotCanonical{"resolved_stop_base_plan_not_canonical"};
inline constexpr std::string_view kResolvedStopBasePlanNotNormalized{"resolved_stop_base_plan_not_normalized"};
inline constexpr std::string_view kResolvedStopBasePlanRepositoryCapacityExhausted{"resolved_stop_base_plan_repository_capacity_exhausted"};
inline constexpr std::string_view kResolvedStopBasePlanRepositoryIdentityCollision{"resolved_stop_base_plan_repository_identity_collision"};
inline constexpr std::string_view kResolvedStopBasePlanRepositoryInheritedProcess{"resolved_stop_base_plan_repository_inherited_process"};
inline constexpr std::string_view kResolvedStopBasePlanRepositoryIntegrityFailure{"resolved_stop_base_plan_repository_integrity_failure"};
inline constexpr std::string_view kResolvedStopBasePlanRepositoryInternalFailure{"resolved_stop_base_plan_repository_internal_failure"};
inline constexpr std::string_view kResolvedStopBasePlanRepositoryInvalidConfiguration{"resolved_stop_base_plan_repository_invalid_configuration"};
inline constexpr std::string_view kResolvedStopBasePlanRepositoryStorageFailure{"resolved_stop_base_plan_repository_storage_failure"};
inline constexpr std::string_view kResolvedStopCommandNotSupported{"resolved_stop_command_not_supported"};
inline constexpr std::string_view kResolvedStopStageBudgetInvalid{"resolved_stop_stage_budget_invalid"};
inline constexpr std::string_view kResolvedStopStageDispatchMembershipMismatch{"resolved_stop_stage_dispatch_membership_mismatch"};
inline constexpr std::string_view kResolvedStopStageDispatchMembershipUnavailable{"resolved_stop_stage_dispatch_membership_unavailable"};
inline constexpr std::string_view kResourceAdmissionTableUnbound{"resource_admission_table_unbound"};
inline constexpr std::string_view kResourceOwnerInvalid{"resource_owner_invalid"};
inline constexpr std::string_view kResourceOwnerMismatch{"resource_owner_mismatch"};
inline constexpr std::string_view kResourceOwnerRevisionInvalid{"resource_owner_revision_invalid"};
inline constexpr std::string_view kResourceReleaseBatchNotCanonical{"resource_release_batch_not_canonical"};
inline constexpr std::string_view kResourceReleaseBatchRowInvalid{"resource_release_batch_row_invalid"};
inline constexpr std::string_view kResourceReleaseBatchScopeOverlap{"resource_release_batch_scope_overlap"};
inline constexpr std::string_view kResourceReleaseStateInvalid{"resource_release_state_invalid"};
inline constexpr std::string_view kResourceReservationNotCanonical{"resource_reservation_not_canonical"};
inline constexpr std::string_view kResourceReservationOperationRevisionInconsistent{"resource_reservation_operation_revision_inconsistent"};
inline constexpr std::string_view kResourceReservationOwnerCountInvalid{"resource_reservation_owner_count_invalid"};
inline constexpr std::string_view kResourceReservationRowInvalid{"resource_reservation_row_invalid"};
inline constexpr std::string_view kResourceReservationScopeOverlap{"resource_reservation_scope_overlap"};
inline constexpr std::string_view kResourceRevisionBatchNotCanonical{"resource_revision_batch_not_canonical"};
inline constexpr std::string_view kResourceRevisionBatchOperationInvalid{"resource_revision_batch_operation_invalid"};
inline constexpr std::string_view kResourceRevisionBatchRowInvalid{"resource_revision_batch_row_invalid"};
inline constexpr std::string_view kResourceRevisionBatchScopeOverlap{"resource_revision_batch_scope_overlap"};
inline constexpr std::string_view kResourceScopeBusy{"resource_scope_busy"};
inline constexpr std::string_view kResourceScopeCountInvalid{"resource_scope_count_invalid"};
inline constexpr std::string_view kResourceScopeIdentityInvalid{"resource_scope_identity_invalid"};
inline constexpr std::string_view kResourceScopeNotCanonical{"resource_scope_not_canonical"};
inline constexpr std::string_view kResourceScopeUnknown{"resource_scope_unknown"};
inline constexpr std::string_view kResourceStopFenceNotCanonical{"resource_stop_fence_not_canonical"};
inline constexpr std::string_view kResourceStopFenceOperationRevisionInconsistent{"resource_stop_fence_operation_revision_inconsistent"};
inline constexpr std::string_view kResourceStopFenceOwnerInvalid{"resource_stop_fence_owner_invalid"};
inline constexpr std::string_view kResourceStopFenceScopeOverlap{"resource_stop_fence_scope_overlap"};
inline constexpr std::string_view kResourceStopFenceShapeInvalid{"resource_stop_fence_shape_invalid"};
inline constexpr std::string_view kResourceStopFenceStateInvalid{"resource_stop_fence_state_invalid"};
inline constexpr std::string_view kResourceTransferBindingMismatch{"resource_transfer_binding_mismatch"};
inline constexpr std::string_view kResourceTransferIdentityReused{"resource_transfer_identity_reused"};
inline constexpr std::string_view kResourceTransferModeInvalid{"resource_transfer_mode_invalid"};
inline constexpr std::string_view kResourceTransferNotCanonical{"resource_transfer_not_canonical"};
inline constexpr std::string_view kResourceTransferRowInvalid{"resource_transfer_row_invalid"};
inline constexpr std::string_view kResourceTransferScopeIncomplete{"resource_transfer_scope_incomplete"};
inline constexpr std::string_view kResourceTransferScopeOverlap{"resource_transfer_scope_overlap"};
inline constexpr std::string_view kResourceTransferSnapshotMismatch{"resource_transfer_snapshot_mismatch"};
inline constexpr std::string_view kResourceTransferStateInvalid{"resource_transfer_state_invalid"};
inline constexpr std::string_view kResourceTransferTargetInvalid{"resource_transfer_target_invalid"};
inline constexpr std::string_view kResourceTransitionIllegal{"resource_transition_illegal"};
inline constexpr std::string_view kResumeCurrentStateUnavailable{"resume_current_state_unavailable"};
inline constexpr std::string_view kResumeIngressRejected{"resume_ingress_rejected"};
inline constexpr std::string_view kResumeStaleOrDisabled{"resume_stale_or_disabled"};
inline constexpr std::string_view kRetainedFkBindingMismatch{"retained_fk_binding_mismatch"};
inline constexpr std::string_view kRetainedFrameResolutionFailed{"retained_frame_resolution_failed"};
inline constexpr std::string_view kRetainedGlobalRuleInvalid{"retained_global_rule_invalid"};
inline constexpr std::string_view kRetainedJointLimitsBindingMismatch{"retained_joint_limits_binding_mismatch"};
inline constexpr std::string_view kRetainedJointNamesBindingMismatch{"retained_joint_names_binding_mismatch"};
inline constexpr std::string_view kRetainedMeasuredRobotGeometryInvalid{"retained_measured_robot_geometry_invalid"};
inline constexpr std::string_view kRetainedNeutralStateProjectionFailed{"retained_neutral_state_projection_failed"};
inline constexpr std::string_view kRetainedRenderBindingMismatch{"retained_render_binding_mismatch"};
inline constexpr std::string_view kRetainedRenderCoordinatesMismatch{"retained_render_coordinates_mismatch"};
inline constexpr std::string_view kRetainedRenderPositionsUnavailable{"retained_render_positions_unavailable"};
inline constexpr std::string_view kRetainedRuntimeCollisionBundleInvalid{"retained_runtime_collision_bundle_invalid"};
inline constexpr std::string_view kRetainedRuntimeCollisionInventoryInvalid{"retained_runtime_collision_inventory_invalid"};
inline constexpr std::string_view kRetainedStateBindingMismatch{"retained_state_binding_mismatch"};
inline constexpr std::string_view kRetainedStateBindingUnknown{"retained_state_binding_unknown"};
inline constexpr std::string_view kRetainedStateBoundedPublicationUnavailable{"retained_state_bounded_publication_unavailable"};
inline constexpr std::string_view kRetainedStateBoundedReadUnavailable{"retained_state_bounded_read_unavailable"};
inline constexpr std::string_view kRetainedStateChannelShapeMismatch{"retained_state_channel_shape_mismatch"};
inline constexpr std::string_view kRetainedStateFreshSampleUnavailable{"retained_state_fresh_sample_unavailable"};
inline constexpr std::string_view kRetainedStateMimicSemanticsMismatch{"retained_state_mimic_semantics_mismatch"};
inline constexpr std::string_view kRetainedStateProjectionFailed{"retained_state_projection_failed"};
inline constexpr std::string_view kRetainedStateProjectionNotApplied{"retained_state_projection_not_applied"};
inline constexpr std::string_view kRetainedStateProjectorMissing{"retained_state_projector_missing"};
inline constexpr std::string_view kRetainedStateProjectorTargetMismatch{"retained_state_projector_target_mismatch"};
inline constexpr std::string_view kRetainedStatePublicationCancelled{"retained_state_publication_cancelled"};
inline constexpr std::string_view kRetainedStatePublicationDeadlineExpired{"retained_state_publication_deadline_expired"};
inline constexpr std::string_view kRetainedStateQIndexInvalid{"retained_state_q_index_invalid"};
inline constexpr std::string_view kRetainedStateReadCancelled{"retained_state_read_cancelled"};
inline constexpr std::string_view kRetainedStateReadDeadlineExpired{"retained_state_read_deadline_expired"};
inline constexpr std::string_view kRetainedStateReadFailed{"retained_state_read_failed"};
inline constexpr std::string_view kRetainedStateRollbackFailed{"retained_state_rollback_failed"};
inline constexpr std::string_view kRetainedStateRouteBusy{"retained_state_route_busy"};
inline constexpr std::string_view kRetainedStateRouteRebindFailed{"retained_state_route_rebind_failed"};
inline constexpr std::string_view kRetainedStaticBodyProjectionFailed{"retained_static_body_projection_failed"};
inline constexpr std::string_view kRetainedToolContextInvalid{"retained_tool_context_invalid"};
inline constexpr std::string_view kRetiredParticipantEngineAbsent{"retired_participant_engine_absent"};
inline constexpr std::string_view kRetiredParticipantEngineInUse{"retired_participant_engine_in_use"};
inline constexpr std::string_view kRetiredParticipantEngineSubscriptionAbsent{"retired_participant_engine_subscription_absent"};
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
inline constexpr std::string_view kRos2ControlActivationRefused{"ros2_control_activation_refused"};
inline constexpr std::string_view kRos2ControlArmUnbound{"ros2_control_arm_unbound"};
inline constexpr std::string_view kRos2ControlBindingEpochChanged{"ros2_control_binding_epoch_changed"};
inline constexpr std::string_view kRos2ControlBindingEpochExhausted{"ros2_control_binding_epoch_exhausted"};
inline constexpr std::string_view kRos2ControlControllerActiveUnrequested{"ros2_control_controller_active_unrequested"};
inline constexpr std::string_view kRos2ControlControllerNotLoaded{"ros2_control_controller_not_loaded"};
inline constexpr std::string_view kRos2ControlControllerStillActive{"ros2_control_controller_still_active"};
inline constexpr std::string_view kRos2ControlDeactivationRefused{"ros2_control_deactivation_refused"};
inline constexpr std::string_view kRos2ControlGripperBridgeBusy{"ros2_control_gripper_bridge_busy"};
inline constexpr std::string_view kRos2ControlGripperBridgeCancelFailed{"ros2_control_gripper_bridge_cancel_failed"};
inline constexpr std::string_view kRos2ControlGripperBridgeDisableUnsettled{"ros2_control_gripper_bridge_disable_unsettled"};
inline constexpr std::string_view kRos2ControlGripperBridgeNotConfigured{"ros2_control_gripper_bridge_not_configured"};
inline constexpr std::string_view kRos2ControlGripperBridgeNotReady{"ros2_control_gripper_bridge_not_ready"};
inline constexpr std::string_view kRos2ControlGripperBridgeTransportUnsupported{"ros2_control_gripper_bridge_transport_unsupported"};
inline constexpr std::string_view kRos2ControlGripperControllerActiveUnrequested{"ros2_control_gripper_controller_active_unrequested"};
inline constexpr std::string_view kRos2ControlGripperControllerBindingInvalid{"ros2_control_gripper_controller_binding_invalid"};
inline constexpr std::string_view kRos2ControlGripperControllerNotLoaded{"ros2_control_gripper_controller_not_loaded"};
inline constexpr std::string_view kRos2ControlGripperControllerUnbound{"ros2_control_gripper_controller_unbound"};
inline constexpr std::string_view kRos2ControlGripperDisplayBindingMismatch{"ros2_control_gripper_display_binding_mismatch"};
inline constexpr std::string_view kRos2ControlGripperDisplaySourceUnavailable{"ros2_control_gripper_display_source_unavailable"};
inline constexpr std::string_view kRos2ControlGripperLogicalOwnerUnavailable{"ros2_control_gripper_logical_owner_unavailable"};
inline constexpr std::string_view kRos2ControlGripperOnlyBindingInvalid{"ros2_control_gripper_only_binding_invalid"};
inline constexpr std::string_view kRos2ControlGripperRouteRebindMismatch{"ros2_control_gripper_route_rebind_mismatch"};
inline constexpr std::string_view kRos2ControlHandleAlreadyBound{"ros2_control_handle_already_bound"};
inline constexpr std::string_view kRos2ControlHandleBindingInvalid{"ros2_control_handle_binding_invalid"};
inline constexpr std::string_view kRos2ControlHandleClockOwnerMismatch{"ros2_control_handle_clock_owner_mismatch"};
inline constexpr std::string_view kRos2ControlHandleClosing{"ros2_control_handle_closing"};
inline constexpr std::string_view kRos2ControlHandleDomainAlias{"ros2_control_handle_domain_alias"};
inline constexpr std::string_view kRos2ControlHandleParticipantInvalid{"ros2_control_handle_participant_invalid"};
inline constexpr std::string_view kRos2ControlHandleRetired{"ros2_control_handle_retired"};
inline constexpr std::string_view kRos2ControlHardwareActivationRefused{"ros2_control_hardware_activation_refused"};
inline constexpr std::string_view kRos2ControlHardwareDeactivationRefused{"ros2_control_hardware_deactivation_refused"};
inline constexpr std::string_view kRos2ControlHardwareStateCancelled{"ros2_control_hardware_state_cancelled"};
inline constexpr std::string_view kRos2ControlHardwareStateServiceUnavailable{"ros2_control_hardware_state_service_unavailable"};
inline constexpr std::string_view kRos2ControlHardwareStateTimeout{"ros2_control_hardware_state_timeout"};
inline constexpr std::string_view kRos2ControlHardwareStateUnavailable{"ros2_control_hardware_state_unavailable"};
inline constexpr std::string_view kRos2ControlLifecyclePrimitiveUnknown{"ros2_control_lifecycle_primitive_unknown"};
inline constexpr std::string_view kRos2ControlMeasuredJointsInvalid{"ros2_control_measured_joints_invalid"};
inline constexpr std::string_view kRos2ControlMeasuredJointsStale{"ros2_control_measured_joints_stale"};
inline constexpr std::string_view kRos2ControlMeasuredJointsUnavailable{"ros2_control_measured_joints_unavailable"};
inline constexpr std::string_view kRos2ControlMotionRouteRebindMismatch{"ros2_control_motion_route_rebind_mismatch"};
inline constexpr std::string_view kRos2ControlOwnerJoinTimeout{"ros2_control_owner_join_timeout"};
inline constexpr std::string_view kRos2ControlProcessOnlyBindingInvalid{"ros2_control_process_only_binding_invalid"};
inline constexpr std::string_view kRos2ControlReengageActionServerUnavailable{"ros2_control_reengage_action_server_unavailable"};
inline constexpr std::string_view kRos2ControlReengageControllersInactive{"ros2_control_reengage_controllers_inactive"};
inline constexpr std::string_view kRos2ControlSwitchCancelled{"ros2_control_switch_cancelled"};
inline constexpr std::string_view kRos2ControlSwitchServiceUnavailable{"ros2_control_switch_service_unavailable"};
inline constexpr std::string_view kRos2ControlSwitchTimeout{"ros2_control_switch_timeout"};
inline constexpr std::string_view kRos2ControlSwitchUnavailable{"ros2_control_switch_unavailable"};
inline constexpr std::string_view kRosGripperCommandGoalRejected{"ros_gripper_command_goal_rejected"};
inline constexpr std::string_view kRosOutputAliasInvalid{"ros_output_alias_invalid"};
inline constexpr std::string_view kRosOutputConfigurationInvalid{"ros_output_configuration_invalid"};
inline constexpr std::string_view kRosOutputGenerationMismatch{"ros_output_generation_mismatch"};
inline constexpr std::string_view kRosOutputGpioChannelDuplicate{"ros_output_gpio_channel_duplicate"};
inline constexpr std::string_view kRosOutputServiceRemapped{"ros_output_service_remapped"};
inline constexpr std::string_view kRosTransportExecutorFailed{"ros_transport_executor_failed"};
inline constexpr std::string_view kRosTransportQuiesceTimeout{"ros_transport_quiesce_timeout"};
inline constexpr std::string_view kRouteConfigurationFenceAlreadyReleased{"route_configuration_fence_already_released"};
inline constexpr std::string_view kRouteConfigurationFenceRejected{"route_configuration_fence_rejected"};
inline constexpr std::string_view kRouteConfigurationFenceReleaseConflict{"route_configuration_fence_release_conflict"};
inline constexpr std::string_view kRouteConfigurationFenceRequestConflict{"route_configuration_fence_request_conflict"};
inline constexpr std::string_view kRouteConfigurationObservationInvalid{"route_configuration_observation_invalid"};
inline constexpr std::string_view kRouteConfigurationResolutionInvalid{"route_configuration_resolution_invalid"};
inline constexpr std::string_view kRoutePredecessorGripperBindingMismatch{"route_predecessor_gripper_binding_mismatch"};
inline constexpr std::string_view kRoutePredecessorGripperBuilderFailed{"route_predecessor_gripper_builder_failed"};
inline constexpr std::string_view kRoutePredecessorGripperInputInvalid{"route_predecessor_gripper_input_invalid"};
inline constexpr std::string_view kRoutePredecessorGripperKernelRefused{"route_predecessor_gripper_kernel_refused"};
inline constexpr std::string_view kRoutePredecessorGripperOwnerMissing{"route_predecessor_gripper_owner_missing"};
inline constexpr std::string_view kRoutePredecessorGripperReadbackMismatch{"route_predecessor_gripper_readback_mismatch"};
inline constexpr std::string_view kRoutePredecessorGripperRebindFailed{"route_predecessor_gripper_rebind_failed"};
inline constexpr std::string_view kRoutePredecessorGripperRollbackFailed{"route_predecessor_gripper_rollback_failed"};
inline constexpr std::string_view kRoutePredecessorRebindInputInvalid{"route_predecessor_rebind_input_invalid"};
inline constexpr std::string_view kRoutePredecessorRebindInvalid{"route_predecessor_rebind_invalid"};
inline constexpr std::string_view kRoutePredecessorRebindMismatch{"route_predecessor_rebind_mismatch"};
inline constexpr std::string_view kRoutePublicationAliasCrossesPhysicalOwner{"route_publication_alias_crosses_physical_owner"};
inline constexpr std::string_view kRoutePublicationAliasRebindInvalid{"route_publication_alias_rebind_invalid"};
inline constexpr std::string_view kRoutePublicationAliasRebindMismatch{"route_publication_alias_rebind_mismatch"};
inline constexpr std::string_view kRoutePublicationBackendOwnerMismatch{"route_publication_backend_owner_mismatch"};
inline constexpr std::string_view kRoutePublicationCellGripperRegistrationMismatch{"route_publication_cell_gripper_registration_mismatch"};
inline constexpr std::string_view kRoutePublicationCellOwnerMissing{"route_publication_cell_owner_missing"};
inline constexpr std::string_view kRoutePublicationCellRegistrationSetInvalid{"route_publication_cell_registration_set_invalid"};
inline constexpr std::string_view kRoutePublicationConfigurationInvalid{"route_publication_configuration_invalid"};
inline constexpr std::string_view kRoutePublicationGripperBackendRebindFailed{"route_publication_gripper_backend_rebind_failed"};
inline constexpr std::string_view kRoutePublicationGripperBindingMissing{"route_publication_gripper_binding_missing"};
inline constexpr std::string_view kRoutePublicationGripperCellBuilderFailed{"route_publication_gripper_cell_builder_failed"};
inline constexpr std::string_view kRoutePublicationGripperCellBuilderMissing{"route_publication_gripper_cell_builder_missing"};
inline constexpr std::string_view kRoutePublicationGripperDomainMismatch{"route_publication_gripper_domain_mismatch"};
inline constexpr std::string_view kRoutePublicationGripperFailClosedReadbackMismatch{"route_publication_gripper_fail_closed_readback_mismatch"};
inline constexpr std::string_view kRoutePublicationGripperFailClosedRecoveryFailed{"route_publication_gripper_fail_closed_recovery_failed"};
inline constexpr std::string_view kRoutePublicationGripperIndependentReadbackMismatch{"route_publication_gripper_independent_readback_mismatch"};
inline constexpr std::string_view kRoutePublicationGripperRollbackFailed{"route_publication_gripper_rollback_failed"};
inline constexpr std::string_view kRoutePublicationGripperRollbackMismatch{"route_publication_gripper_rollback_mismatch"};
inline constexpr std::string_view kRoutePublicationGripperScopeInvalid{"route_publication_gripper_scope_invalid"};
inline constexpr std::string_view kRoutePublicationGripperStateChannelUnavailable{"route_publication_gripper_state_channel_unavailable"};
inline constexpr std::string_view kRoutePublicationGripperStateRebindFailed{"route_publication_gripper_state_rebind_failed"};
inline constexpr std::string_view kRoutePublicationGripperUnreconciledParticipantsPresent{"route_publication_gripper_unreconciled_participants_present"};
inline constexpr std::string_view kRoutePublicationGripperUnreconciledReadbackMismatch{"route_publication_gripper_unreconciled_readback_mismatch"};
inline constexpr std::string_view kRoutePublicationIndependentReadbackMismatch{"route_publication_independent_readback_mismatch"};
inline constexpr std::string_view kRoutePublicationKernelMissing{"route_publication_kernel_missing"};
inline constexpr std::string_view kRoutePublicationMotionBackendRebindFailed{"route_publication_motion_backend_rebind_failed"};
inline constexpr std::string_view kRoutePublicationMotionStateRebindFailed{"route_publication_motion_state_rebind_failed"};
inline constexpr std::string_view kRoutePublicationNativeCompositionFailed{"route_publication_native_composition_failed"};
inline constexpr std::string_view kRoutePublicationParticipantReferentMismatch{"route_publication_participant_referent_mismatch"};
inline constexpr std::string_view kRoutePublicationParticipantSetInvalid{"route_publication_participant_set_invalid"};
inline constexpr std::string_view kRoutePublicationPhysicalBindingAmbiguous{"route_publication_physical_binding_ambiguous"};
inline constexpr std::string_view kRoutePublicationPhysicalBindingMismatch{"route_publication_physical_binding_mismatch"};
inline constexpr std::string_view kRoutePublicationPhysicalBindingMissing{"route_publication_physical_binding_missing"};
inline constexpr std::string_view kRoutePublicationPhysicalOwnerChanged{"route_publication_physical_owner_changed"};
inline constexpr std::string_view kRoutePublicationSelectedBindingMissing{"route_publication_selected_binding_missing"};
inline constexpr std::string_view kRoutePublicationUnreconciledParticipantsPresent{"route_publication_unreconciled_participants_present"};
inline constexpr std::string_view kRouteReadinessPublicationInvalid{"route_readiness_publication_invalid"};
inline constexpr std::string_view kRouteRecoveryPending{"route_recovery_pending"};
inline constexpr std::string_view kRuleHolds{"rule_holds"};
inline constexpr std::string_view kRuleStateWatchBoundExceeded{"rule_state_watch_bound_exceeded"};
inline constexpr std::string_view kRuleUnknown{"rule_unknown"};
inline constexpr std::string_view kRunEndNotRecorded{"run_end_not_recorded"};
inline constexpr std::string_view kRunInProgress{"run_in_progress"};
inline constexpr std::string_view kRunReadinessRequestInvalid{"run_readiness_request_invalid"};
inline constexpr std::string_view kRuntimeActiveControlConfigurationChanged{"runtime_active_control_configuration_changed"};
inline constexpr std::string_view kRuntimeBoundTargetResolutionFailed{"runtime_bound_target_resolution_failed"};
inline constexpr std::string_view kRuntimeCapacityUnavailable{"runtime_capacity_unavailable"};
inline constexpr std::string_view kRuntimeCollisionBodyAliasTableInvalid{"runtime_collision_body_alias_table_invalid"};
inline constexpr std::string_view kRuntimeCollisionBodyAliasUnresolved{"runtime_collision_body_alias_unresolved"};
inline constexpr std::string_view kRuntimeCollisionBundleCapacityExceeded{"runtime_collision_bundle_capacity_exceeded"};
inline constexpr std::string_view kRuntimeCollisionBundleLookupOrderInvalid{"runtime_collision_bundle_lookup_order_invalid"};
inline constexpr std::string_view kRuntimeCollisionCancelUnqualified{"runtime_collision_cancel_unqualified"};
inline constexpr std::string_view kRuntimeCollisionChecksLate{"runtime_collision_checks_late"};
inline constexpr std::string_view kRuntimeCollisionLookahead{"runtime_collision_lookahead"};
inline constexpr std::string_view kRuntimeCollisionLookaheadResourceConflict{"runtime_collision_lookahead_resource_conflict"};
inline constexpr std::string_view kRuntimeCollisionMonitor{"runtime_collision_monitor"};
inline constexpr std::string_view kRuntimeCollisionMonitorPrepareFailed{"runtime_collision_monitor_prepare_failed"};
inline constexpr std::string_view kRuntimeCollisionProjectionInvalidMapping{"runtime_collision_projection_invalid_mapping"};
inline constexpr std::string_view kRuntimeCollisionProjectionInvalidShape{"runtime_collision_projection_invalid_shape"};
inline constexpr std::string_view kRuntimeCollisionProjectionJointNotInQuery{"runtime_collision_projection_joint_not_in_query"};
inline constexpr std::string_view kRuntimeCollisionProjectionMissingQueryJointNames{"runtime_collision_projection_missing_query_joint_names"};
inline constexpr std::string_view kRuntimeCollisionProjectionMissingSourceJointNames{"runtime_collision_projection_missing_source_joint_names"};
inline constexpr std::string_view kRuntimeCollisionProjectionMissingTemplateWaypoint{"runtime_collision_projection_missing_template_waypoint"};
inline constexpr std::string_view kRuntimeCollisionProjectionSourceShapeMismatch{"runtime_collision_projection_source_shape_mismatch"};
inline constexpr std::string_view kRuntimeCollisionProjectionTemplateShapeMismatch{"runtime_collision_projection_template_shape_mismatch"};
inline constexpr std::string_view kRuntimeCollisionProjectionUnavailable{"runtime_collision_projection_unavailable"};
inline constexpr std::string_view kRuntimeCollisionQueryBudgetBelowQualifiedWcet{"runtime_collision_query_budget_below_qualified_wcet"};
inline constexpr std::string_view kRuntimeCollisionQueryCapabilityUnsupported{"runtime_collision_query_capability_unsupported"};
inline constexpr std::string_view kRuntimeCollisionQueryJointBoundExceeded{"runtime_collision_query_joint_bound_exceeded"};
inline constexpr std::string_view kRuntimeCollisionQueryPrepareFailed{"runtime_collision_query_prepare_failed"};
inline constexpr std::string_view kRuntimeCollisionQuerySessionUnavailable{"runtime_collision_query_session_unavailable"};
inline constexpr std::string_view kRuntimeCollisionRuleBodyInvalid{"runtime_collision_rule_body_invalid"};
inline constexpr std::string_view kRuntimeCollisionSnapshotNotPublished{"runtime_collision_snapshot_not_published"};
inline constexpr std::string_view kRuntimeCollisionSnapshotPrepareFailed{"runtime_collision_snapshot_prepare_failed"};
inline constexpr std::string_view kRuntimeCollisionStopCoverageSummary{"runtime_collision_stop_coverage_summary"};
inline constexpr std::string_view kRuntimeCommandMappingIncomplete{"runtime_command_mapping_incomplete"};
inline constexpr std::string_view kRuntimeCommandResourceUnitMismatch{"runtime_command_resource_unit_mismatch"};
inline constexpr std::string_view kRuntimeCommandSchemaInvalid{"runtime_command_schema_invalid"};
inline constexpr std::string_view kRuntimeCompatibilityManifestMissing{"runtime_compatibility_manifest_missing"};
inline constexpr std::string_view kRuntimeComponentSetFenceMissing{"runtime_component_set_fence_missing"};
inline constexpr std::string_view kRuntimeComponentSetProductInvalid{"runtime_component_set_product_invalid"};
inline constexpr std::string_view kRuntimeComponentSetProductMismatch{"runtime_component_set_product_mismatch"};
inline constexpr std::string_view kRuntimeComponentSetPublicationCommitFailed{"runtime_component_set_publication_commit_failed"};
inline constexpr std::string_view kRuntimeComponentSetScopeIncomplete{"runtime_component_set_scope_incomplete"};
inline constexpr std::string_view kRuntimeComponentSetScopeInvalid{"runtime_component_set_scope_invalid"};
inline constexpr std::string_view kRuntimeCompositionFinalizationFailed{"runtime_composition_finalization_failed"};
inline constexpr std::string_view kRuntimeCompositionPreparationFailed{"runtime_composition_preparation_failed"};
inline constexpr std::string_view kRuntimeCompositionPublicationVerificationFailed{"runtime_composition_publication_verification_failed"};
inline constexpr std::string_view kRuntimeConfigurationStagingDomainMissing{"runtime_configuration_staging_domain_missing"};
inline constexpr std::string_view kRuntimeConfigurationStagingDomainRevisionMismatch{"runtime_configuration_staging_domain_revision_mismatch"};
inline constexpr std::string_view kRuntimeConfigurationStagingFailed{"runtime_configuration_staging_failed"};
inline constexpr std::string_view kRuntimeConfigurationStagingFenceMissing{"runtime_configuration_staging_fence_missing"};
inline constexpr std::string_view kRuntimeConfigurationStagingGateMissing{"runtime_configuration_staging_gate_missing"};
inline constexpr std::string_view kRuntimeConfigurationStagingScopeInvalid{"runtime_configuration_staging_scope_invalid"};
inline constexpr std::string_view kRuntimeContactReleasePolicyInvalid{"runtime_contact_release_policy_invalid"};
inline constexpr std::string_view kRuntimeContactRuleInvalid{"runtime_contact_rule_invalid"};
inline constexpr std::string_view kRuntimeContactStateIdentityInvalid{"runtime_contact_state_identity_invalid"};
inline constexpr std::string_view kRuntimeContactStateUnavailable{"runtime_contact_state_unavailable"};
inline constexpr std::string_view kRuntimeContainerUnready{"runtime_container_unready"};
inline constexpr std::string_view kRuntimeContractIncompatible{"runtime_contract_incompatible"};
inline constexpr std::string_view kRuntimeContractManifestSetDecodeFailed{"runtime_contract_manifest_set_decode_failed"};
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
inline constexpr std::string_view kRuntimeControlPathInvalid{"runtime_control_path_invalid"};
inline constexpr std::string_view kRuntimeDependenciesChanged{"runtime_dependencies_changed"};
inline constexpr std::string_view kRuntimeEpochBindingInvalid{"runtime_epoch_binding_invalid"};
inline constexpr std::string_view kRuntimeFrameBindingInvalid{"runtime_frame_binding_invalid"};
inline constexpr std::string_view kRuntimeHostUnavailable{"runtime_host_unavailable"};
inline constexpr std::string_view kRuntimeIdentityUnavailable{"runtime_identity_unavailable"};
inline constexpr std::string_view kRuntimeLookaheadBundleInvalid{"runtime_lookahead_bundle_invalid"};
inline constexpr std::string_view kRuntimeLookaheadClear{"runtime_lookahead_clear"};
inline constexpr std::string_view kRuntimeLookaheadCollision{"runtime_lookahead_collision"};
inline constexpr std::string_view kRuntimeLookaheadDeadlineExceeded{"runtime_lookahead_deadline_exceeded"};
inline constexpr std::string_view kRuntimeLookaheadEngineUnavailable{"runtime_lookahead_engine_unavailable"};
inline constexpr std::string_view kRuntimeLookaheadInconclusive{"runtime_lookahead_inconclusive"};
inline constexpr std::string_view kRuntimeLookaheadPolicyBindingUnavailable{"runtime_lookahead_policy_binding_unavailable"};
inline constexpr std::string_view kRuntimeLookaheadProjectionRevisionUnavailable{"runtime_lookahead_projection_revision_unavailable"};
inline constexpr std::string_view kRuntimeLookaheadQueryTimeout{"runtime_lookahead_query_timeout"};
inline constexpr std::string_view kRuntimeLookaheadRevisionProbeFailed{"runtime_lookahead_revision_probe_failed"};
inline constexpr std::string_view kRuntimeLookaheadRevisionSuperseded{"runtime_lookahead_revision_superseded"};
inline constexpr std::string_view kRuntimeLookaheadSnapshotPrepareFailed{"runtime_lookahead_snapshot_prepare_failed"};
inline constexpr std::string_view kRuntimeLookaheadTrajectoryUnavailable{"runtime_lookahead_trajectory_unavailable"};
inline constexpr std::string_view kRuntimeMeasuredSourceUnavailable{"runtime_measured_source_unavailable"};
inline constexpr std::string_view kRuntimeModelBindingInvalid{"runtime_model_binding_invalid"};
inline constexpr std::string_view kRuntimeModelGroupInvalid{"runtime_model_group_invalid"};
inline constexpr std::string_view kRuntimeMonitorChecksStopped{"runtime_monitor_checks_stopped"};
inline constexpr std::string_view kRuntimeMonitorObservationLost{"runtime_monitor_observation_lost"};
inline constexpr std::string_view kRuntimeMotionEndpointAmbiguous{"runtime_motion_endpoint_ambiguous"};
inline constexpr std::string_view kRuntimeMotionEndpointBodyInvalid{"runtime_motion_endpoint_body_invalid"};
inline constexpr std::string_view kRuntimeMotionEndpointBodyUnresolved{"runtime_motion_endpoint_body_unresolved"};
inline constexpr std::string_view kRuntimeMotionEndpointInvalid{"runtime_motion_endpoint_invalid"};
inline constexpr std::string_view kRuntimeMotionEndpointUnresolved{"runtime_motion_endpoint_unresolved"};
inline constexpr std::string_view kRuntimeMotionMappingIncomplete{"runtime_motion_mapping_incomplete"};
inline constexpr std::string_view kRuntimeMotionResourceNotAngular{"runtime_motion_resource_not_angular"};
inline constexpr std::string_view kRuntimeObjectBindingCoverageMismatch{"runtime_object_binding_coverage_mismatch"};
inline constexpr std::string_view kRuntimeObjectBindingInvalid{"runtime_object_binding_invalid"};
inline constexpr std::string_view kRuntimeParticipantAddressMismatch{"runtime_participant_address_mismatch"};
inline constexpr std::string_view kRuntimeParticipantAmbiguous{"runtime_participant_ambiguous"};
inline constexpr std::string_view kRuntimeParticipantBindingIdentityInvalid{"runtime_participant_binding_identity_invalid"};
inline constexpr std::string_view kRuntimeParticipantControlPathMissing{"runtime_participant_control_path_missing"};
inline constexpr std::string_view kRuntimeParticipantEngineMissing{"runtime_participant_engine_missing"};
inline constexpr std::string_view kRuntimeParticipantEngineUnpinned{"runtime_participant_engine_unpinned"};
inline constexpr std::string_view kRuntimeParticipantIdentityEmpty{"runtime_participant_identity_empty"};
inline constexpr std::string_view kRuntimeParticipantPathMissing{"runtime_participant_path_missing"};
inline constexpr std::string_view kRuntimeParticipantPhysicalOwnerAmbiguous{"runtime_participant_physical_owner_ambiguous"};
inline constexpr std::string_view kRuntimeParticipantPolicyMissing{"runtime_participant_policy_missing"};
inline constexpr std::string_view kRuntimeParticipantPreparedEngineMissing{"runtime_participant_prepared_engine_missing"};
inline constexpr std::string_view kRuntimeParticipantProductMismatch{"runtime_participant_product_mismatch"};
inline constexpr std::string_view kRuntimeParticipantProductResolutionFailed{"runtime_participant_product_resolution_failed"};
inline constexpr std::string_view kRuntimeParticipantReconfigurationInvalid{"runtime_participant_reconfiguration_invalid"};
inline constexpr std::string_view kRuntimeParticipantResolverFailed{"runtime_participant_resolver_failed"};
inline constexpr std::string_view kRuntimeParticipantResourceOutsideInventory{"runtime_participant_resource_outside_inventory"};
inline constexpr std::string_view kRuntimeParticipantStopBasePlanJoinInvalid{"runtime_participant_stop_base_plan_join_invalid"};
inline constexpr std::string_view kRuntimeParticipantStopBasePlanUnverified{"runtime_participant_stop_base_plan_unverified"};
inline constexpr std::string_view kRuntimeParticipantStopComponentGenerationInvalid{"runtime_participant_stop_component_generation_invalid"};
inline constexpr std::string_view kRuntimeParticipantStopControlPathMissing{"runtime_participant_stop_control_path_missing"};
inline constexpr std::string_view kRuntimeParticipantStopControllerDomainJoinInvalid{"runtime_participant_stop_controller_domain_join_invalid"};
inline constexpr std::string_view kRuntimeParticipantStopControllerDomainReferentMismatch{"runtime_participant_stop_controller_domain_referent_mismatch"};
inline constexpr std::string_view kRuntimeParticipantStopNominalScopeInvalid{"runtime_participant_stop_nominal_scope_invalid"};
inline constexpr std::string_view kRuntimeParticipantStopNominalTargetInvalid{"runtime_participant_stop_nominal_target_invalid"};
inline constexpr std::string_view kRuntimeParticipantStopPortMissing{"runtime_participant_stop_port_missing"};
inline constexpr std::string_view kRuntimeParticipantStopProductRebindChangesController{"runtime_participant_stop_product_rebind_changes_controller"};
inline constexpr std::string_view kRuntimeParticipantStopReadinessInvalid{"runtime_participant_stop_readiness_invalid"};
inline constexpr std::string_view kRuntimeParticipantStopReadinessMissing{"runtime_participant_stop_readiness_missing"};
inline constexpr std::string_view kRuntimeParticipantSubscriptionCapacityUnavailable{"runtime_participant_subscription_capacity_unavailable"};
inline constexpr std::string_view kRuntimeParticipantSubscriptionFailed{"runtime_participant_subscription_failed"};
inline constexpr std::string_view kRuntimeParticipantUnavailable{"runtime_participant_unavailable"};
inline constexpr std::string_view kRuntimePauseOwnerUnavailable{"runtime_pause_owner_unavailable"};
inline constexpr std::string_view kRuntimeProductPublicationCommitFailed{"runtime_product_publication_commit_failed"};
inline constexpr std::string_view kRuntimeProfileChanged{"runtime_profile_changed"};
inline constexpr std::string_view kRuntimeProgramBindingCrossesPhysicalOwner{"runtime_program_binding_crosses_physical_owner"};
inline constexpr std::string_view kRuntimeProgramBindingUnavailable{"runtime_program_binding_unavailable"};
inline constexpr std::string_view kRuntimeProgramUnavailable{"runtime_program_unavailable"};
inline constexpr std::string_view kRuntimeProjectionInvalid{"runtime_projection_invalid"};
inline constexpr std::string_view kRuntimeProjectionUnavailable{"runtime_projection_unavailable"};
inline constexpr std::string_view kRuntimeProviderEpochJoinInvalid{"runtime_provider_epoch_join_invalid"};
inline constexpr std::string_view kRuntimeProviderPathInvalid{"runtime_provider_path_invalid"};
inline constexpr std::string_view kRuntimeQuerySnapshotInvalid{"runtime_query_snapshot_invalid"};
inline constexpr std::string_view kRuntimeResourceBindingInvalid{"runtime_resource_binding_invalid"};
inline constexpr std::string_view kRuntimeResourceBindingUnavailable{"runtime_resource_binding_unavailable"};
inline constexpr std::string_view kRuntimeResourceInventoryCountInvalid{"runtime_resource_inventory_count_invalid"};
inline constexpr std::string_view kRuntimeResourceInventoryNoncanonical{"runtime_resource_inventory_noncanonical"};
inline constexpr std::string_view kRuntimeResourceInventoryRemovesOccupiedResource{"runtime_resource_inventory_removes_occupied_resource"};
inline constexpr std::string_view kRuntimeRouteAliasReadinessMismatch{"runtime_route_alias_readiness_mismatch"};
inline constexpr std::string_view kRuntimeRouteConfigurationInvalid{"runtime_route_configuration_invalid"};
inline constexpr std::string_view kRuntimeRouteConfigurationNotReady{"runtime_route_configuration_not_ready"};
inline constexpr std::string_view kRuntimeRouteConfigurationUnreconciled{"runtime_route_configuration_unreconciled"};
inline constexpr std::string_view kRuntimeRouteCurrentQueryInvalid{"runtime_route_current_query_invalid"};
inline constexpr std::string_view kRuntimeRoutePredecessorBindingMismatch{"runtime_route_predecessor_binding_mismatch"};
inline constexpr std::string_view kRuntimeRoutePredecessorCapacityUnavailable{"runtime_route_predecessor_capacity_unavailable"};
inline constexpr std::string_view kRuntimeRoutePredecessorInvalid{"runtime_route_predecessor_invalid"};
inline constexpr std::string_view kRuntimeRoutePredecessorRegistrationInvalid{"runtime_route_predecessor_registration_invalid"};
inline constexpr std::string_view kRuntimeRoutePredecessorRegistrationMismatch{"runtime_route_predecessor_registration_mismatch"};
inline constexpr std::string_view kRuntimeRoutePredecessorRegistrationMissing{"runtime_route_predecessor_registration_missing"};
inline constexpr std::string_view kRuntimeRoutePublicationInventoryNoncanonical{"runtime_route_publication_inventory_noncanonical"};
inline constexpr std::string_view kRuntimeRoutePublicationRaced{"runtime_route_publication_raced"};
inline constexpr std::string_view kRuntimeRoutePublicationRequired{"runtime_route_publication_required"};
inline constexpr std::string_view kRuntimeRouteReadbackCapacityUnavailable{"runtime_route_readback_capacity_unavailable"};
inline constexpr std::string_view kRuntimeRouteReadbackMissing{"runtime_route_readback_missing"};
inline constexpr std::string_view kRuntimeRouteReadbackQueryInvalid{"runtime_route_readback_query_invalid"};
inline constexpr std::string_view kRuntimeRouteReadinessIncomplete{"runtime_route_readiness_incomplete"};
inline constexpr std::string_view kRuntimeRouteReadinessInvalid{"runtime_route_readiness_invalid"};
inline constexpr std::string_view kRuntimeRouteReadinessMismatch{"runtime_route_readiness_mismatch"};
inline constexpr std::string_view kRuntimeRouteRegistrationMismatch{"runtime_route_registration_mismatch"};
inline constexpr std::string_view kRuntimeRouteUnreconciledRegistrationPresent{"runtime_route_unreconciled_registration_present"};
inline constexpr std::string_view kRuntimeScaleAcceptanceMismatch{"runtime_scale_acceptance_mismatch"};
inline constexpr std::string_view kRuntimeScaleAcceptanceSequenceExhausted{"runtime_scale_acceptance_sequence_exhausted"};
inline constexpr std::string_view kRuntimeScaleAcknowledgementStale{"runtime_scale_acknowledgement_stale"};
inline constexpr std::string_view kRuntimeScaleBoundsInvalid{"runtime_scale_bounds_invalid"};
inline constexpr std::string_view kRuntimeScaleControlActiveAmbiguous{"runtime_scale_control_active_ambiguous"};
inline constexpr std::string_view kRuntimeScaleControlCapacityExhausted{"runtime_scale_control_capacity_exhausted"};
inline constexpr std::string_view kRuntimeScaleControlGenerationExhausted{"runtime_scale_control_generation_exhausted"};
inline constexpr std::string_view kRuntimeScaleControlRequestInvalid{"runtime_scale_control_request_invalid"};
inline constexpr std::string_view kRuntimeScaleControlScopeAmbiguous{"runtime_scale_control_scope_ambiguous"};
inline constexpr std::string_view kRuntimeScaleControlSelectorInvalid{"runtime_scale_control_selector_invalid"};
inline constexpr std::string_view kRuntimeScaleControlStopActive{"runtime_scale_control_stop_active"};
inline constexpr std::string_view kRuntimeScaleControlTargetMissing{"runtime_scale_control_target_missing"};
inline constexpr std::string_view kRuntimeScaleControlUnavailable{"runtime_scale_control_unavailable"};
inline constexpr std::string_view kRuntimeScaleControlUnsupported{"runtime_scale_control_unsupported"};
inline constexpr std::string_view kRuntimeScaleEffectOutcomeUnknown{"runtime_scale_effect_outcome_unknown"};
inline constexpr std::string_view kRuntimeScaleEffectRejected{"runtime_scale_effect_rejected"};
inline constexpr std::string_view kRuntimeScaleGenerationExhausted{"runtime_scale_generation_exhausted"};
inline constexpr std::string_view kRuntimeScaleGroupMemberDuplicate{"runtime_scale_group_member_duplicate"};
inline constexpr std::string_view kRuntimeScaleGroupScopeBusy{"runtime_scale_group_scope_busy"};
inline constexpr std::string_view kRuntimeScaleGroupStateInvalid{"runtime_scale_group_state_invalid"};
inline constexpr std::string_view kRuntimeScaleMechanismUnsupported{"runtime_scale_mechanism_unsupported"};
inline constexpr std::string_view kRuntimeScaleReconcileUnavailable{"runtime_scale_reconcile_unavailable"};
inline constexpr std::string_view kRuntimeScaleRequestInvalid{"runtime_scale_request_invalid"};
inline constexpr std::string_view kRuntimeScaleStateInvalid{"runtime_scale_state_invalid"};
inline constexpr std::string_view kRuntimeScaleStatusBindingNotActive{"runtime_scale_status_binding_not_active"};
inline constexpr std::string_view kRuntimeScaleStatusGenerationMismatch{"runtime_scale_status_generation_mismatch"};
inline constexpr std::string_view kRuntimeScaleStatusIdentityMismatch{"runtime_scale_status_identity_mismatch"};
inline constexpr std::string_view kRuntimeScaleStatusInvalid{"runtime_scale_status_invalid"};
inline constexpr std::string_view kRuntimeScaleStatusNotInitialized{"runtime_scale_status_not_initialized"};
inline constexpr std::string_view kRuntimeScaleStatusQueryInvalid{"runtime_scale_status_query_invalid"};
inline constexpr std::string_view kRuntimeScaleStatusUnavailable{"runtime_scale_status_unavailable"};
inline constexpr std::string_view kRuntimeScaleUnsupported{"runtime_scale_unsupported"};
inline constexpr std::string_view kRuntimeShuttingDown{"runtime_shutting_down"};
inline constexpr std::string_view kRuntimeSupportingProviderPathInvalid{"runtime_supporting_provider_path_invalid"};
inline constexpr std::string_view kRuntimeUnavailable{"runtime_unavailable"};
inline constexpr std::string_view kRuntimeUnitEpochsInvalid{"runtime_unit_epochs_invalid"};
inline constexpr std::string_view kRuntimeUnitIdChanged{"runtime_unit_id_changed"};
inline constexpr std::string_view kRuntimeUnitLaunchInProgress{"runtime_unit_launch_in_progress"};
inline constexpr std::string_view kSafeUnsignedIntegerRequired{"safe_unsigned_integer_required"};
inline constexpr std::string_view kSampleTimeOrValueInvalid{"sample_time_or_value_invalid"};
inline constexpr std::string_view kScenarioActivationClaimInvalid{"scenario_activation_claim_invalid"};
inline constexpr std::string_view kScenarioActivationIncomplete{"scenario_activation_incomplete"};
inline constexpr std::string_view kScenarioActivationPreparationMissing{"scenario_activation_preparation_missing"};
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
inline constexpr std::string_view kScenarioExportAssetChanged{"scenario_export_asset_changed"};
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
inline constexpr std::string_view kSceneCandidateNativeProjectionUnavailable{"scene_candidate_native_projection_unavailable"};
inline constexpr std::string_view kSceneCandidateNativeProjectionUnhealthy{"scene_candidate_native_projection_unhealthy"};
inline constexpr std::string_view kSceneCandidateOperationUnsupported{"scene_candidate_operation_unsupported"};
inline constexpr std::string_view kSceneCandidatePreviewOversized{"scene_candidate_preview_oversized"};
inline constexpr std::string_view kSceneCandidateProjectionStale{"scene_candidate_projection_stale"};
inline constexpr std::string_view kSceneCandidateProjectorNotInstalled{"scene_candidate_projector_not_installed"};
inline constexpr std::string_view kSceneCandidateRequestInvalid{"scene_candidate_request_invalid"};
inline constexpr std::string_view kSceneCandidateRequestNotCanonical{"scene_candidate_request_not_canonical"};
inline constexpr std::string_view kSceneCandidateResultInvalid{"scene_candidate_result_invalid"};
inline constexpr std::string_view kSceneCandidateSnapshotUnavailable{"scene_candidate_snapshot_unavailable"};
inline constexpr std::string_view kSceneCandidateWritesFenced{"scene_candidate_writes_fenced"};
inline constexpr std::string_view kSceneChanged{"scene_changed"};
inline constexpr std::string_view kSceneChangedDuringValidation{"scene_changed_during_validation"};
inline constexpr std::string_view kSceneClearFailed{"scene_clear_failed"};
inline constexpr std::string_view kSceneClearPartial{"scene_clear_partial"};
inline constexpr std::string_view kSceneClearUnknown{"scene_clear_unknown"};
inline constexpr std::string_view kSceneCommitConcurrentChange{"scene_commit_concurrent_change"};
inline constexpr std::string_view kSceneCommitInProgress{"scene_commit_in_progress"};
inline constexpr std::string_view kSceneFrameContextMismatch{"scene_frame_context_mismatch"};
inline constexpr std::string_view kSceneFrameEvidenceFailed{"scene_frame_evidence_failed"};
inline constexpr std::string_view kSceneFrameLeaseBindingMismatch{"scene_frame_lease_binding_mismatch"};
inline constexpr std::string_view kSceneFrameOwnerAmbiguous{"scene_frame_owner_ambiguous"};
inline constexpr std::string_view kSceneFrameProjectionUnavailable{"scene_frame_projection_unavailable"};
inline constexpr std::string_view kSceneFrameQueryMismatch{"scene_frame_query_mismatch"};
inline constexpr std::string_view kSceneFrameReceiptMismatch{"scene_frame_receipt_mismatch"};
inline constexpr std::string_view kSceneFrameReferenceAmbiguous{"scene_frame_reference_ambiguous"};
inline constexpr std::string_view kSceneFrameReferenceMissing{"scene_frame_reference_missing"};
inline constexpr std::string_view kSceneFrameResolutionAmbiguous{"scene_frame_resolution_ambiguous"};
inline constexpr std::string_view kSceneFrameResolutionMissingOrForeign{"scene_frame_resolution_missing_or_foreign"};
inline constexpr std::string_view kSceneFrameResolverNotInstalled{"scene_frame_resolver_not_installed"};
inline constexpr std::string_view kSceneFrameResultInvalid{"scene_frame_result_invalid"};
inline constexpr std::string_view kSceneFrameStructuralRevisionMissing{"scene_frame_structural_revision_missing"};
inline constexpr std::string_view kSceneInitializationFailed{"scene_initialization_failed"};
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
inline constexpr std::string_view kSceneObjectAttachmentPreconditionFailed{"scene_object_attachment_precondition_failed"};
inline constexpr std::string_view kSceneObjectIsAttached{"scene_object_is_attached"};
inline constexpr std::string_view kSceneObjectStateConflict{"scene_object_state_conflict"};
inline constexpr std::string_view kSceneOutcomeUnknown{"scene_outcome_unknown"};
inline constexpr std::string_view kSceneOwnerUnavailable{"scene_owner_unavailable"};
inline constexpr std::string_view kScenePolicyProjectionAmbiguous{"scene_policy_projection_ambiguous"};
inline constexpr std::string_view kScenePolicyProjectionInvalid{"scene_policy_projection_invalid"};
inline constexpr std::string_view kScenePoseSourceRelativeReferenceGripperLinkInvalid{"scene_pose_source_relative_reference_gripper_link_invalid"};
inline constexpr std::string_view kScenePoseSourceRelativeReferencesConflict{"scene_pose_source_relative_references_conflict"};
inline constexpr std::string_view kScenePoseUnavailable{"scene_pose_unavailable"};
inline constexpr std::string_view kSceneProductProjectionStagingFailed{"scene_product_projection_staging_failed"};
inline constexpr std::string_view kSceneProgramRequestFailed{"scene_program_request_failed"};
inline constexpr std::string_view kSceneProjectionAuthorityUnavailable{"scene_projection_authority_unavailable"};
inline constexpr std::string_view kSceneProjectionCallFailed{"scene_projection_call_failed"};
inline constexpr std::string_view kSceneProjectionChanged{"scene_projection_changed"};
inline constexpr std::string_view kSceneProjectionCommitUncertain{"scene_projection_commit_uncertain"};
inline constexpr std::string_view kSceneProjectionContractViolation{"scene_projection_contract_violation"};
inline constexpr std::string_view kSceneProjectionTakeFailed{"scene_projection_take_failed"};
inline constexpr std::string_view kSceneProjectionUnavailable{"scene_projection_unavailable"};
inline constexpr std::string_view kSceneProjectionWorkerUnavailable{"scene_projection_worker_unavailable"};
inline constexpr std::string_view kSceneRequestAttributionInvalid{"scene_request_attribution_invalid"};
inline constexpr std::string_view kSceneResourceIdsInvalid{"scene_resource_ids_invalid"};
inline constexpr std::string_view kSceneResourceMissing{"scene_resource_missing"};
inline constexpr std::string_view kSceneRevisionIdInvalid{"scene_revision_id_invalid"};
inline constexpr std::string_view kSceneRuntimeIdentityChanged{"scene_runtime_identity_changed"};
inline constexpr std::string_view kSceneRuntimeLatchFailed{"scene_runtime_latch_failed"};
inline constexpr std::string_view kSceneRuntimeObservationExpiryInvalid{"scene_runtime_observation_expiry_invalid"};
inline constexpr std::string_view kSceneRuntimeObservationNotDeclared{"scene_runtime_observation_not_declared"};
inline constexpr std::string_view kSceneRuntimeObservationRequestConflict{"scene_runtime_observation_request_conflict"};
inline constexpr std::string_view kSceneRuntimeObserverCapacityExhausted{"scene_runtime_observer_capacity_exhausted"};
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
inline constexpr std::string_view kSceneRuntimePoseWriterConflict{"scene_runtime_pose_writer_conflict"};
inline constexpr std::string_view kSceneRuntimeSourceAbsent{"scene_runtime_source_absent"};
inline constexpr std::string_view kSceneRuntimeSourceInvalid{"scene_runtime_source_invalid"};
inline constexpr std::string_view kSceneStateUnavailable{"scene_state_unavailable"};
inline constexpr std::string_view kSceneTooLarge{"scene_too_large"};
inline constexpr std::string_view kSceneTransactionDraftStale{"scene_transaction_draft_stale"};
inline constexpr std::string_view kSchedulerDetachPending{"scheduler_detach_pending"};
inline constexpr std::string_view kSchedulerDetachTimeout{"scheduler_detach_timeout"};
inline constexpr std::string_view kSchedulerNotReady{"scheduler_not_ready"};
inline constexpr std::string_view kSealedChildOrResultMismatch{"sealed_child_or_result_mismatch"};
inline constexpr std::string_view kSealedTargetResolutionFailed{"sealed_target_resolution_failed"};
inline constexpr std::string_view kSeamSampleMismatch{"seam_sample_mismatch"};
inline constexpr std::string_view kSelectedBindingOutsideParentScope{"selected_binding_outside_parent_scope"};
inline constexpr std::string_view kSelectedComponentOrResourcesOutsideParentScope{"selected_component_or_resources_outside_parent_scope"};
inline constexpr std::string_view kSelectedControllerOccurrenceInvalid{"selected_controller_occurrence_invalid"};
inline constexpr std::string_view kSelectedDomainOutsideParentScope{"selected_domain_outside_parent_scope"};
inline constexpr std::string_view kSelectedMotionStopSettling{"selected_motion_stop_settling"};
inline constexpr std::string_view kSelectedObjectIdEmpty{"selected_object_id_empty"};
inline constexpr std::string_view kSelectedObjectNotInContext{"selected_object_not_in_context"};
inline constexpr std::string_view kSelectedOwnerAssessmentUnavailable{"selected_owner_assessment_unavailable"};
inline constexpr std::string_view kSelectedOwnerRecoveryUnavailable{"selected_owner_recovery_unavailable"};
inline constexpr std::string_view kSelectedOwnerWorkPending{"selected_owner_work_pending"};
inline constexpr std::string_view kSelectedRouteEndpointsInvalid{"selected_route_endpoints_invalid"};
inline constexpr std::string_view kSelectedRouteEndpointsMissing{"selected_route_endpoints_missing"};
inline constexpr std::string_view kSelectedRuntimeCompositionRequestFailed{"selected_runtime_composition_request_failed"};
inline constexpr std::string_view kSelectedScopeOrOccurrenceShapeMismatch{"selected_scope_or_occurrence_shape_mismatch"};
inline constexpr std::string_view kSelectedStopFaultRequiresRecovery{"selected_stop_fault_requires_recovery"};
inline constexpr std::string_view kSelectionAmbiguous{"selection_ambiguous"};
inline constexpr std::string_view kSelectionCandidatesUnavailable{"selection_candidates_unavailable"};
inline constexpr std::string_view kSelectionContextOversized{"selection_context_oversized"};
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
inline constexpr std::string_view kServicesInvalid{"services_invalid"};
inline constexpr std::string_view kSessionSelectionUnavailable{"session_selection_unavailable"};
inline constexpr std::string_view kSetTcpCurrentInvalid{"set_tcp_current_invalid"};
inline constexpr std::string_view kSetTcpUnavailable{"set_tcp_unavailable"};
inline constexpr std::string_view kSettlementFaultPersistenceFailed{"settlement_fault_persistence_failed"};
inline constexpr std::string_view kSettlementNotProven{"settlement_not_proven"};
inline constexpr std::string_view kSettlementOwnerReaderUnavailable{"settlement_owner_reader_unavailable"};
inline constexpr std::string_view kSettlementValidatorUnavailable{"settlement_validator_unavailable"};
inline constexpr std::string_view kShutdownByOperator{"shutdown_by_operator"};
inline constexpr std::string_view kSignalContractInvalid{"signal_contract_invalid"};
inline constexpr std::string_view kSignalDirectionMismatch{"signal_direction_mismatch"};
inline constexpr std::string_view kSignalTypeMismatch{"signal_type_mismatch"};
inline constexpr std::string_view kSimulatedPlcExited{"simulated_plc_exited"};
inline constexpr std::string_view kSimulationCellFrameAmbiguous{"simulation_cell_frame_ambiguous"};
inline constexpr std::string_view kSimulationCellFrameUnavailable{"simulation_cell_frame_unavailable"};
inline constexpr std::string_view kSimulationControlException{"simulation_control_exception"};
inline constexpr std::string_view kSimulationControlFailed{"simulation_control_failed"};
inline constexpr std::string_view kSimulationEntityMismatch{"simulation_entity_mismatch"};
inline constexpr std::string_view kSimulationNoResponse{"simulation_no_response"};
inline constexpr std::string_view kSimulationNodeUnavailable{"simulation_node_unavailable"};
inline constexpr std::string_view kSimulationNotPlaying{"simulation_not_playing"};
inline constexpr std::string_view kSimulationPaused{"simulation_paused"};
inline constexpr std::string_view kSimulationRequestCancelled{"simulation_request_cancelled"};
inline constexpr std::string_view kSimulationRequestFailed{"simulation_request_failed"};
inline constexpr std::string_view kSimulationResultInvalid{"simulation_result_invalid"};
inline constexpr std::string_view kSimulationStopped{"simulation_stopped"};
inline constexpr std::string_view kSimulatorUnreachable{"simulator_unreachable"};
inline constexpr std::string_view kSingleShotIkUnsupported{"single_shot_ik_unsupported"};
inline constexpr std::string_view kSiteDeviceAddressRefUnknown{"site_device_address_ref_unknown"};
inline constexpr std::string_view kSiteOverlayRef{"site_overlay_ref"};
inline constexpr std::string_view kSiteSettingsUnavailable{"site_settings_unavailable"};
inline constexpr std::string_view kSkillEnvironmentStale{"skill_environment_stale"};
inline constexpr std::string_view kSkillEnvironmentUnavailable{"skill_environment_unavailable"};
inline constexpr std::string_view kSkillExpansionInvalid{"skill_expansion_invalid"};
inline constexpr std::string_view kSnapshotClientUnavailable{"snapshot_client_unavailable"};
inline constexpr std::string_view kSnapshotDeliveryRejected{"snapshot_delivery_rejected"};
inline constexpr std::string_view kSnapshotImageOversized{"snapshot_image_oversized"};
inline constexpr std::string_view kSnapshotIntegrityLost{"snapshot_integrity_lost"};
inline constexpr std::string_view kSnapshotObserverUnavailable{"snapshot_observer_unavailable"};
inline constexpr std::string_view kSnapshotRequestUnknown{"snapshot_request_unknown"};
inline constexpr std::string_view kSnapshotUnavailable{"snapshot_unavailable"};
inline constexpr std::string_view kSoftOnPathCannotStopOnPathWithinBudget{"soft_on_path_cannot_stop_on_path_within_budget"};
inline constexpr std::string_view kSoftOnPathCapabilityConfigInvalid{"soft_on_path_capability_config_invalid"};
inline constexpr std::string_view kSoftOnPathCoordinateKindUnsupported{"soft_on_path_coordinate_kind_unsupported"};
inline constexpr std::string_view kSoftOnPathDecelerationTimeInfeasible{"soft_on_path_deceleration_time_infeasible"};
inline constexpr std::string_view kSoftOnPathDecelerationTimeRequired{"soft_on_path_deceleration_time_required"};
inline constexpr std::string_view kSoftOnPathInterpolationInvalid{"soft_on_path_interpolation_invalid"};
inline constexpr std::string_view kSoftOnPathJoinFailed{"soft_on_path_join_failed"};
inline constexpr std::string_view kSoftOnPathNaturalCompletionTimeout{"soft_on_path_natural_completion_timeout"};
inline constexpr std::string_view kSoftOnPathPathRampDispatchFailed{"soft_on_path_path_ramp_dispatch_failed"};
inline constexpr std::string_view kSoftOnPathPathRampDispatchUncertain{"soft_on_path_path_ramp_dispatch_uncertain"};
inline constexpr std::string_view kSoftOnPathRemainingTimeShort{"soft_on_path_remaining_time_short"};
inline constexpr std::string_view kSoftOnPathRetimerNotDispatchable{"soft_on_path_retimer_not_dispatchable"};
inline constexpr std::string_view kSoftOnPathStopDeltaBudgetExceeded{"soft_on_path_stop_delta_budget_exceeded"};
inline constexpr std::string_view kSourceAuthorityClassMismatch{"source_authority_class_mismatch"};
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
inline constexpr std::string_view kSpringBackFastInputInvalid{"spring_back_fast_input_invalid"};
inline constexpr std::string_view kSpringBackFastJointMappingInvalid{"spring_back_fast_joint_mapping_invalid"};
inline constexpr std::string_view kSpringBackForwardInterpolationInvalid{"spring_back_forward_interpolation_invalid"};
inline constexpr std::string_view kSpringBackForwardPhaseNotAtRest{"spring_back_forward_phase_not_at_rest"};
inline constexpr std::string_view kSpringBackForwardPlanEmpty{"spring_back_forward_plan_empty"};
inline constexpr std::string_view kSpringBackInitialStateInvalid{"spring_back_initial_state_invalid"};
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
inline constexpr std::string_view kSpringBackReturnTargetInvalid{"spring_back_return_target_invalid"};
inline constexpr std::string_view kSpringBackStopDeadlineExceeded{"spring_back_stop_deadline_exceeded"};
inline constexpr std::string_view kSpringBackStopDeltaBudgetExceeded{"spring_back_stop_delta_budget_exceeded"};
inline constexpr std::string_view kSpringReturnActivationStale{"spring_return_activation_stale"};
inline constexpr std::string_view kSpringReturnCancelled{"spring_return_cancelled"};
inline constexpr std::string_view kSpringReturnCandidateIdentityChanged{"spring_return_candidate_identity_changed"};
inline constexpr std::string_view kSpringReturnCandidateStale{"spring_return_candidate_stale"};
inline constexpr std::string_view kSpringReturnColdProductUnavailable{"spring_return_cold_product_unavailable"};
inline constexpr std::string_view kSpringReturnContextMissing{"spring_return_context_missing"};
inline constexpr std::string_view kSpringReturnNotTheCompletedStage{"spring_return_not_the_completed_stage"};
inline constexpr std::string_view kSpringReturnPointInvalid{"spring_return_point_invalid"};
inline constexpr std::string_view kSpringReturnPreparationBudgetExpired{"spring_return_preparation_budget_expired"};
inline constexpr std::string_view kSpringReturnProjectionMismatch{"spring_return_projection_mismatch"};
inline constexpr std::string_view kSpringReturnSealedProductChanged{"spring_return_sealed_product_changed"};
inline constexpr std::string_view kSpringReturnSourceEffectsUnqualified{"spring_return_source_effects_unqualified"};
inline constexpr std::string_view kSpringReturnSourceIdentityMismatch{"spring_return_source_identity_mismatch"};
inline constexpr std::string_view kSpringReturnSourceStale{"spring_return_source_stale"};
inline constexpr std::string_view kSpringReturnSourceUnavailable{"spring_return_source_unavailable"};
inline constexpr std::string_view kSpringReturnStartOrTargetChanged{"spring_return_start_or_target_changed"};
inline constexpr std::string_view kSpringReturnStopNotSettled{"spring_return_stop_not_settled"};
inline constexpr std::string_view kSpringReturnTargetNotResolved{"spring_return_target_not_resolved"};
inline constexpr std::string_view kSpringSampleBudgetExceeded{"spring_sample_budget_exceeded"};
inline constexpr std::string_view kSpringSampleDensificationFailed{"spring_sample_densification_failed"};
inline constexpr std::string_view kSqrtOfNegative{"sqrt_of_negative"};
inline constexpr std::string_view kStaleApplicationStartId{"stale_application_start_id"};
inline constexpr std::string_view kStaleControlCommand{"stale_control_command"};
inline constexpr std::string_view kStaleControllerState{"stale_controller_state"};
inline constexpr std::string_view kStaleGeneration{"stale_generation"};
inline constexpr std::string_view kStaleGripperState{"stale_gripper_state"};
inline constexpr std::string_view kStaleLaunchRecord{"stale_launch_record"};
inline constexpr std::string_view kStaleObservedRobotState{"stale_observed_robot_state"};
inline constexpr std::string_view kStaleRevision{"stale_revision"};
inline constexpr std::string_view kStartIdentityRequired{"start_identity_required"};
inline constexpr std::string_view kStartStateMismatch{"start_state_mismatch"};
inline constexpr std::string_view kStartupScenarioLoadFailed{"startup_scenario_load_failed"};
inline constexpr std::string_view kStatusFields{"status_fields"};
inline constexpr std::string_view kStatusRecordInvalid{"status_record_invalid"};
inline constexpr std::string_view kStatusSequenceExhausted{"status_sequence_exhausted"};
inline constexpr std::string_view kStopAcceptedCoveredInvalid{"stop_accepted_covered_invalid"};
inline constexpr std::string_view kStopAcceptedIdentityInvalid{"stop_accepted_identity_invalid"};
inline constexpr std::string_view kStopAcceptedRevisionOrTimeInvalid{"stop_accepted_revision_or_time_invalid"};
inline constexpr std::string_view kStopAcceptedRunInvalid{"stop_accepted_run_invalid"};
inline constexpr std::string_view kStopAcceptedStaleDiagnosticsInvalid{"stop_accepted_stale_diagnostics_invalid"};
inline constexpr std::string_view kStopAcceptedWideningInvalid{"stop_accepted_widening_invalid"};
inline constexpr std::string_view kStopAggregateOperationScopeMismatch{"stop_aggregate_operation_scope_mismatch"};
inline constexpr std::string_view kStopAggregatePredecessorInvalid{"stop_aggregate_predecessor_invalid"};
inline constexpr std::string_view kStopAggregatePredecessorMismatch{"stop_aggregate_predecessor_mismatch"};
inline constexpr std::string_view kStopCertified{"stop_certified"};
inline constexpr std::string_view kStopCommandSourceInvalid{"stop_command_source_invalid"};
inline constexpr std::string_view kStopComponentTargetInvalid{"stop_component_target_invalid"};
inline constexpr std::string_view kStopComponentTargetsNotCanonical{"stop_component_targets_not_canonical"};
inline constexpr std::string_view kStopDeltaBudgetExceeded{"stop_delta_budget_exceeded"};
inline constexpr std::string_view kStopEventRecordLost{"stop_event_record_lost"};
inline constexpr std::string_view kStopEvidenceKindUnsupported{"stop_evidence_kind_unsupported"};
inline constexpr std::string_view kStopEvidencePhaseExpired{"stop_evidence_phase_expired"};
inline constexpr std::string_view kStopEvidenceRequirementInvalid{"stop_evidence_requirement_invalid"};
inline constexpr std::string_view kStopEvidenceRequirementsMissing{"stop_evidence_requirements_missing"};
inline constexpr std::string_view kStopEvidenceSourceMismatch{"stop_evidence_source_mismatch"};
inline constexpr std::string_view kStopEvidenceSourceStale{"stop_evidence_source_stale"};
inline constexpr std::string_view kStopEvidenceSourceUnavailable{"stop_evidence_source_unavailable"};
inline constexpr std::string_view kStopExecutionIdentityMissing{"stop_execution_identity_missing"};
inline constexpr std::string_view kStopFailed{"stop_failed"};
inline constexpr std::string_view kStopFenceDegraded{"stop_fence_degraded"};
inline constexpr std::string_view kStopGoalTerminalStateMismatch{"stop_goal_terminal_state_mismatch"};
inline constexpr std::string_view kStopGoalToleranceViolated{"stop_goal_tolerance_violated"};
inline constexpr std::string_view kStopJoinContinuationElapsed{"stop_join_continuation_elapsed"};
inline constexpr std::string_view kStopJoinElapsedInputInvalid{"stop_join_elapsed_input_invalid"};
inline constexpr std::string_view kStopJoinInputInvalid{"stop_join_input_invalid"};
inline constexpr std::string_view kStopLaneIndexExhausted{"stop_lane_index_exhausted"};
inline constexpr std::string_view kStopMetadataUnavailable{"stop_metadata_unavailable"};
inline constexpr std::string_view kStopModeNotSoftOnPath{"stop_mode_not_soft_on_path"};
inline constexpr std::string_view kStopModeNotSpringBackHold{"stop_mode_not_spring_back_hold"};
inline constexpr std::string_view kStopNotCertified{"stop_not_certified"};
inline constexpr std::string_view kStopNotContained{"stop_not_contained"};
inline constexpr std::string_view kStopOperationNotFenceable{"stop_operation_not_fenceable"};
inline constexpr std::string_view kStopOperationTargetInvalid{"stop_operation_target_invalid"};
inline constexpr std::string_view kStopOperationTargetsNotCanonical{"stop_operation_targets_not_canonical"};
inline constexpr std::string_view kStopOwnerActive{"stop_owner_active"};
inline constexpr std::string_view kStopPathTimeConversionInvalid{"stop_path_time_conversion_invalid"};
inline constexpr std::string_view kStopProfileDurationOutOfRange{"stop_profile_duration_out_of_range"};
inline constexpr std::string_view kStopProgressException{"stop_progress_exception"};
inline constexpr std::string_view kStopReadinessRetainedTimingMismatch{"stop_readiness_retained_timing_mismatch"};
inline constexpr std::string_view kStopReasonInvalid{"stop_reason_invalid"};
inline constexpr std::string_view kStopReplacementStartInvalid{"stop_replacement_start_invalid"};
inline constexpr std::string_view kStopRequestAttributionInvalid{"stop_request_attribution_invalid"};
inline constexpr std::string_view kStopRequestContextInvalid{"stop_request_context_invalid"};
inline constexpr std::string_view kStopResourceTargetInvalid{"stop_resource_target_invalid"};
inline constexpr std::string_view kStopResourceTargetsNotCanonical{"stop_resource_targets_not_canonical"};
inline constexpr std::string_view kStopStageAttemptInfrastructureFailure{"stop_stage_attempt_infrastructure_failure"};
inline constexpr std::string_view kStopStageAttemptPoolBusy{"stop_stage_attempt_pool_busy"};
inline constexpr std::string_view kStopStageAttemptPoolConstructionFailed{"stop_stage_attempt_pool_construction_failed"};
inline constexpr std::string_view kStopStageAttemptPrequalificationExceeded{"stop_stage_attempt_prequalification_exceeded"};
inline constexpr std::string_view kStopStageAttemptPrequalificationFailed{"stop_stage_attempt_prequalification_failed"};
inline constexpr std::string_view kStopStageCancelledAfterDispatch{"stop_stage_cancelled_after_dispatch"};
inline constexpr std::string_view kStopStageCompletionException{"stop_stage_completion_exception"};
inline constexpr std::string_view kStopStageSupersededBeforeDispatch{"stop_stage_superseded_before_dispatch"};
inline constexpr std::string_view kStopStageWatchdogExpired{"stop_stage_watchdog_expired"};
inline constexpr std::string_view kStopStateUnavailable{"stop_state_unavailable"};
inline constexpr std::string_view kStopStatusNotResident{"stop_status_not_resident"};
inline constexpr std::string_view kStopUnconfirmed{"stop_unconfirmed"};
inline constexpr std::string_view kStoppedByEarlierFailure{"stopped_by_earlier_failure"};
inline constexpr std::string_view kStoppedByEstop{"stopped_by_estop"};
inline constexpr std::string_view kStreamHealthDetached{"stream_health_detached"};
inline constexpr std::string_view kStringRequired{"string_required"};
inline constexpr std::string_view kStrongerAuthorityActive{"stronger_authority_active"};
inline constexpr std::string_view kStructuredScalarInvalid{"structured_scalar_invalid"};
inline constexpr std::string_view kStructuredValueInvalid{"structured_value_invalid"};
inline constexpr std::string_view kSubordinateCommandResultInvalid{"subordinate_command_result_invalid"};
inline constexpr std::string_view kSubordinateControlRejected{"subordinate_control_rejected"};
inline constexpr std::string_view kSubordinateExecutionIdEmpty{"subordinate_execution_id_empty"};
inline constexpr std::string_view kSubordinateExecutionIdMismatch{"subordinate_execution_id_mismatch"};
inline constexpr std::string_view kSubordinateProgressInvalid{"subordinate_progress_invalid"};
inline constexpr std::string_view kSubordinateTerminalError{"subordinate_terminal_error"};
inline constexpr std::string_view kSupersededActivePublication{"superseded_active_publication"};
inline constexpr std::string_view kSyntaxTreeTooLarge{"syntax_tree_too_large"};
inline constexpr std::string_view kTcpDefinitionInvalid{"tcp_definition_invalid"};
inline constexpr std::string_view kTcpEndpointAliasAmbiguous{"tcp_endpoint_alias_ambiguous"};
inline constexpr std::string_view kTcpEndpointLegacyForm{"tcp_endpoint_legacy_form"};
inline constexpr std::string_view kTcpLinearSpeedLimitExceeded{"tcp_linear_speed_limit_exceeded"};
inline constexpr std::string_view kTcpLinearSpeedLimitInvalid{"tcp_linear_speed_limit_invalid"};
inline constexpr std::string_view kTcpNameDuplicate{"tcp_name_duplicate"};
inline constexpr std::string_view kTcpOffsetNotApplied{"tcp_offset_not_applied"};
inline constexpr std::string_view kTcpParentUnknown{"tcp_parent_unknown"};
inline constexpr std::string_view kTcpSelectorInvalid{"tcp_selector_invalid"};
inline constexpr std::string_view kTcpSpeedFramesMissing{"tcp_speed_frames_missing"};
inline constexpr std::string_view kTcpSpeedValidationFailed{"tcp_speed_validation_failed"};
inline constexpr std::string_view kTcpSpeedValidationNonfinite{"tcp_speed_validation_nonfinite"};
inline constexpr std::string_view kTcpToolNotMounted{"tcp_tool_not_mounted"};
inline constexpr std::string_view kTerminalCleanupPending{"terminal_cleanup_pending"};
inline constexpr std::string_view kTerminalPublicationInProgress{"terminal_publication_in_progress"};
inline constexpr std::string_view kTerminalStateNotZero{"terminal_state_not_zero"};
inline constexpr std::string_view kTfLookupFailed{"tf_lookup_failed"};
inline constexpr std::string_view kTooManyTokens{"too_many_tokens"};
inline constexpr std::string_view kToolContextChangeDuringMotion{"tool_context_change_during_motion"};
inline constexpr std::string_view kToolContextFrameNotRigid{"tool_context_frame_not_rigid"};
inline constexpr std::string_view kToolContextFrameUnknown{"tool_context_frame_unknown"};
inline constexpr std::string_view kToolContextNotApplied{"tool_context_not_applied"};
inline constexpr std::string_view kToolLaneRequired{"tool_lane_required"};
inline constexpr std::string_view kToolMeshNotDraftAuthorized{"tool_mesh_not_draft_authorized"};
inline constexpr std::string_view kToolNotGenerated{"tool_not_generated"};
inline constexpr std::string_view kToolNotMounted{"tool_not_mounted"};
inline constexpr std::string_view kToolPayloadCompositionFailed{"tool_payload_composition_failed"};
inline constexpr std::string_view kToolPneumaticIoRequired{"tool_pneumatic_io_required"};
inline constexpr std::string_view kToolUnknown{"tool_unknown"};
inline constexpr std::string_view kTrackingErrorExceeded{"tracking_error_exceeded"};
inline constexpr std::string_view kTrackingSampleInvalid{"tracking_sample_invalid"};
inline constexpr std::string_view kTrajectoryAccelerationLimitExceeded{"trajectory_acceleration_limit_exceeded"};
inline constexpr std::string_view kTrajectoryAccelerationSizeMismatch{"trajectory_acceleration_size_mismatch"};
inline constexpr std::string_view kTrajectoryCartesianFidelityInvalid{"trajectory_cartesian_fidelity_invalid"};
inline constexpr std::string_view kTrajectoryCartesianMilestonesInvalid{"trajectory_cartesian_milestones_invalid"};
inline constexpr std::string_view kTrajectoryEmpty{"trajectory_empty"};
inline constexpr std::string_view kTrajectoryEnvelopeInvalid{"trajectory_envelope_invalid"};
inline constexpr std::string_view kTrajectoryJointGroupIncomplete{"trajectory_joint_group_incomplete"};
inline constexpr std::string_view kTrajectoryJointNamesEmpty{"trajectory_joint_names_empty"};
inline constexpr std::string_view kTrajectoryJointNamesInvalid{"trajectory_joint_names_invalid"};
inline constexpr std::string_view kTrajectoryJointNotInActiveGroup{"trajectory_joint_not_in_active_group"};
inline constexpr std::string_view kTrajectoryJointNotInGroup{"trajectory_joint_not_in_group"};
inline constexpr std::string_view kTrajectoryJointOutsideBinding{"trajectory_joint_outside_binding"};
inline constexpr std::string_view kTrajectoryNumberInvalid{"trajectory_number_invalid"};
inline constexpr std::string_view kTrajectoryPositionLimitExceeded{"trajectory_position_limit_exceeded"};
inline constexpr std::string_view kTrajectoryPositionSizeMismatch{"trajectory_position_size_mismatch"};
inline constexpr std::string_view kTrajectoryRetainedPrefixBoundaryMissing{"trajectory_retained_prefix_boundary_missing"};
inline constexpr std::string_view kTrajectoryRetainedPrefixInvalid{"trajectory_retained_prefix_invalid"};
inline constexpr std::string_view kTrajectoryRuntimeScaleBoundsInvalid{"trajectory_runtime_scale_bounds_invalid"};
inline constexpr std::string_view kTrajectoryRuntimeScaleDerivativesIncomplete{"trajectory_runtime_scale_derivatives_incomplete"};
inline constexpr std::string_view kTrajectoryRuntimeScaleRestBoundaryRequired{"trajectory_runtime_scale_rest_boundary_required"};
inline constexpr std::string_view kTrajectorySegmentAccelerationLimitExceeded{"trajectory_segment_acceleration_limit_exceeded"};
inline constexpr std::string_view kTrajectorySegmentVelocityLimitExceeded{"trajectory_segment_velocity_limit_exceeded"};
inline constexpr std::string_view kTrajectorySpliceArithmeticUnrepresentable{"trajectory_splice_arithmetic_unrepresentable"};
inline constexpr std::string_view kTrajectorySpliceBindingMismatch{"trajectory_splice_binding_mismatch"};
inline constexpr std::string_view kTrajectorySpliceBoundaryCoalesced{"trajectory_splice_boundary_coalesced"};
inline constexpr std::string_view kTrajectorySpliceCurveInvalid{"trajectory_splice_curve_invalid"};
inline constexpr std::string_view kTrajectorySpliceJoinFailed{"trajectory_splice_join_failed"};
inline constexpr std::string_view kTrajectorySpliceMilestonesInvalid{"trajectory_splice_milestones_invalid"};
inline constexpr std::string_view kTrajectorySpliceSampleUnrepresentable{"trajectory_splice_sample_unrepresentable"};
inline constexpr std::string_view kTrajectorySpliceTimeInvalid{"trajectory_splice_time_invalid"};
inline constexpr std::string_view kTrajectorySpliceTimePrecisionLost{"trajectory_splice_time_precision_lost"};
inline constexpr std::string_view kTrajectoryTimeInvalid{"trajectory_time_invalid"};
inline constexpr std::string_view kTrajectoryTimeNotStrictlyIncreasing{"trajectory_time_not_strictly_increasing"};
inline constexpr std::string_view kTrajectoryTooShort{"trajectory_too_short"};
inline constexpr std::string_view kTrajectoryValidationMetricsInvalid{"trajectory_validation_metrics_invalid"};
inline constexpr std::string_view kTrajectoryValueNotFinite{"trajectory_value_not_finite"};
inline constexpr std::string_view kTrajectoryVelocityLimitExceeded{"trajectory_velocity_limit_exceeded"};
inline constexpr std::string_view kTrajectoryVelocitySizeMismatch{"trajectory_velocity_size_mismatch"};
inline constexpr std::string_view kTrajectoryWaypointInvalid{"trajectory_waypoint_invalid"};
inline constexpr std::string_view kTrajectoryWaypointShapeMismatch{"trajectory_waypoint_shape_mismatch"};
inline constexpr std::string_view kTrajectoryWaypointsArrayRequired{"trajectory_waypoints_array_required"};
inline constexpr std::string_view kTrustedAuthenticationAdapterInvalid{"trusted_authentication_adapter_invalid"};
inline constexpr std::string_view kUnexpectedEnd{"unexpected_end"};
inline constexpr std::string_view kUnexpectedToken{"unexpected_token"};
inline constexpr std::string_view kUnknownEntry{"unknown_entry"};
inline constexpr std::string_view kUnknownFault{"unknown_fault"};
inline constexpr std::string_view kUnknownFunction{"unknown_function"};
inline constexpr std::string_view kUnknownNonStdException{"unknown_non_std_exception"};
inline constexpr std::string_view kUnknownOrMissingMember{"unknown_or_missing_member"};
inline constexpr std::string_view kUnresolvedNamedTarget{"unresolved_named_target"};
inline constexpr std::string_view kUnresolvedNamedTargetForbidden{"unresolved_named_target_forbidden"};
inline constexpr std::string_view kUnsupportedCapability{"unsupported_capability"};
inline constexpr std::string_view kUnsupportedJointDynamicsLimit{"unsupported_joint_dynamics_limit"};
inline constexpr std::string_view kUnterminatedString{"unterminated_string"};
inline constexpr std::string_view kUpstreamHttpError{"upstream_http_error"};
inline constexpr std::string_view kUpstreamResponseInvalid{"upstream_response_invalid"};
inline constexpr std::string_view kUpstreamResponseOversized{"upstream_response_oversized"};
inline constexpr std::string_view kUpstreamTimeout{"upstream_timeout"};
inline constexpr std::string_view kUpstreamUnavailable{"upstream_unavailable"};
inline constexpr std::string_view kValidatingTransitionRejected{"validating_transition_rejected"};
inline constexpr std::string_view kValidationCollision{"validation_collision"};
inline constexpr std::string_view kValidationDeferred{"validation_deferred"};
inline constexpr std::string_view kValidationDeferredRuntimeMonitorActive{"validation_deferred_runtime_monitor_active"};
inline constexpr std::string_view kValidationFailed{"validation_failed"};
inline constexpr std::string_view kValidationLimitsViolation{"validation_limits_violation"};
inline constexpr std::string_view kValidationRevisionInvalid{"validation_revision_invalid"};
inline constexpr std::string_view kValueInvalid{"value_invalid"};
inline constexpr std::string_view kViewerModelAssetInvalid{"viewer_model_asset_invalid"};
inline constexpr std::string_view kViewerModelAssetUnavailable{"viewer_model_asset_unavailable"};
inline constexpr std::string_view kViewerModelResourceNotFound{"viewer_model_resource_not_found"};
inline constexpr std::string_view kViewerModelSelectionStale{"viewer_model_selection_stale"};
inline constexpr std::string_view kVolatileMotionTraceUnavailable{"volatile_motion_trace_unavailable"};
inline constexpr std::string_view kWatchValueConditionUnsupported{"watch_value_condition_unsupported"};
inline constexpr std::string_view kWaypointPositionCountMismatch{"waypoint_position_count_mismatch"};
inline constexpr std::string_view kWorkerEnvelopeInvalid{"worker_envelope_invalid"};
inline constexpr std::string_view kWorkerEnvelopePayloadTooLarge{"worker_envelope_payload_too_large"};
inline constexpr std::string_view kWorkerEnvelopeProtocolError{"worker_envelope_protocol_error"};
inline constexpr std::string_view kWorkerException{"worker_exception"};
inline constexpr std::string_view kWorkerExitWithoutOutcome{"worker_exit_without_outcome"};
inline constexpr std::string_view kWorkerRetirementInProgress{"worker_retirement_in_progress"};
inline constexpr std::string_view kWorkerRetirementSelfThread{"worker_retirement_self_thread"};
inline constexpr std::string_view kWrongArgumentCount{"wrong_argument_count"};
inline constexpr std::string_view kWrongState{"wrong_state"};
inline constexpr std::string_view kXarmArming{"xarm_arming"};
inline constexpr std::string_view kXarmJointAnglesUnavailable{"xarm_joint_angles_unavailable"};
inline constexpr std::string_view kXarmMeasuredJointsDisagree{"xarm_measured_joints_disagree"};
inline constexpr std::string_view kXarmNotReady{"xarm_not_ready"};
inline constexpr std::string_view kXarmReengageNotConfirmed{"xarm_reengage_not_confirmed"};
inline constexpr std::string_view kXarmReengageNotReady{"xarm_reengage_not_ready"};
inline constexpr std::string_view kXarmServiceCancelled{"xarm_service_cancelled"};
inline constexpr std::string_view kXarmServiceNoResponse{"xarm_service_no_response"};
inline constexpr std::string_view kXarmServiceReturnedNonzero{"xarm_service_returned_nonzero"};
inline constexpr std::string_view kXarmServiceTimeout{"xarm_service_timeout"};
inline constexpr std::string_view kXarmServiceUnavailable{"xarm_service_unavailable"};
inline constexpr std::string_view kXarmStatusUnavailable{"xarm_status_unavailable"};
inline constexpr std::string_view kZeroSpeedHoldTimeout{"zero_speed_hold_timeout"};

/// Every catalogued code, sorted by code text (byte order).
inline constexpr std::array<std::string_view, 4074> kSortedCodes{
    kAbsoluteMotionHasReference,
    kAbsoluteTargetHasReference,
    kAcceptanceException,
    kAcceptanceNotInvoked,
    kAcceptanceTimeInvalid,
    kAcceptedCandidateMismatch,
    kAcceptedCollisionDecisionRequired,
    kAcceptedNoncollisionResultRequired,
    kAcceptedPlanningResultRequired,
    kAcceptedValidationEvidenceRequired,
    kActionNotAllowed,
    kActionServerUnavailable,
    kActionSourceInvalid,
    kActionSpanAuthoringUnavailable,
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
    kActiveBundlePublicationReadInvalid,
    kActiveBundlePublicationReadUncertain,
    kActiveBundlePublicationReceiptMismatch,
    kActiveConfigurationExpectationInvalid,
    kActiveControlConfigurationGenerationInvalid,
    kActiveGroupContainsMimicOrFixedEntries,
    kActiveGroupQIndexOutOfRange,
    kActiveGroupUnavailable,
    kActiveNativeProjectionInitializationPending,
    kActiveNativeProjectionUnavailable,
    kActiveOperationLost,
    kActiveTcpContactBodiesUnavailable,
    kActiveTcpResetFailed,
    kActiveTcpUnavailable,
    kActiveTcpUnknown,
    kActivityNotReported,
    kActivityRecordInvalid,
    kActualInstalledStateUnknown,
    kActualOccurrenceFloorMismatch,
    kActualPredecessorOccurrenceMembershipMismatch,
    kActualPredecessorSnapshotMismatch,
    kActualRecoveryPredecessorMismatch,
    kAdapterConfigurationInvalid,
    kAddressedIdentityMissing,
    kAddressedMotionStopExecutionMismatch,
    kAddressedMotionStopIdentityConflict,
    kAddressedMotionStopRecoverySettlementInvalid,
    kAddressedMotionStopSessionMissing,
    kAddressedMotionStopStateInvalid,
    kAddressedObservedStateIdentityMismatch,
    kAddressedObservedStateProjectionMismatch,
    kAddressedObservedStateUnavailable,
    kAddressedParticipantStopCommandSessionMissing,
    kAddressedParticipantStopExecutionMismatch,
    kAddressedParticipantStopIdentityConflict,
    kAddressedParticipantStopSettlementHandoffInvalid,
    kAddressedParticipantStopSettlementNotReady,
    kAddressedParticipantStopSettlementUnavailable,
    kAdmissionClosed,
    kAdmissionGenerationExhausted,
    kAdmissionUnavailable,
    kAiModelApiKeyEnvInvalid,
    kAiModelConfigInvalid,
    kAiModelConfigurationInvalid,
    kAiModelExited,
    kAiModelOwnerMismatch,
    kAiModelTokenUnavailable,
    kAlarmOwnerUnavailable,
    kAlarmsProjectionInvalid,
    kAlarmsProjectionUnavailable,
    kAliNoCandidate,
    kAliNonzeroStartAccelUnsupported,
    kAmbiguousReference,
    kAngularProjectionRequiresAllAngularResources,
    kApiContractLimitExceeded,
    kApiVersionMismatch,
    kApplicationExited,
    kApplicationStopIncomplete,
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
    kApplyFenceReleaseFailed,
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
    kArmBindingEpochExhausted,
    kArrayRequired,
    kAssessmentStale,
    kAssistantAiModelAbsent,
    kAssistantAiModelNotEnabled,
    kAssistantAuditInvalid,
    kAssistantCallbackArgumentsInvalid,
    kAssistantCallbackContextInvalid,
    kAssistantCallbackContextStale,
    kAssistantCallbackEffectRejected,
    kAssistantCallbackInvalid,
    kAssistantCallbackModeRejected,
    kAssistantCallbackOversized,
    kAssistantCallbackProgramIncompatible,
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
    kAssistantTaskCancelled,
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
    kAuthoringAdmissionUnavailable,
    kAuthoringClaimInvalid,
    kAuthoringForestRootCount,
    kAuthoringNodeChildrenIncomplete,
    kAuthoringNotReady,
    kAuthoringOwnerUnavailable,
    kAuthoringParameterRequired,
    kAuthoringProgramInvalid,
    kAuthoritativeReplanValidatingFailed,
    kAuthoritativeValidationReplan,
    kAuthoritativeValidationReplanFailed,
    kBackendDispatchRejected,
    kBackendDispatchRejectedWithoutError,
    kBackendPrepareException,
    kBackendPrepareRejected,
    kBackendPrepareResultInvalid,
    kBackendStopNotConfirmed,
    kBackendStoppedWithoutAddressedStop,
    kBbSourceNotReady,
    kBeforePlanningSceneLatchFailed,
    kBlackboardOutputBindingUnavailable,
    kBlackboardReadFailed,
    kBlackboardWriteFailed,
    kBooleanRequired,
    kBootstrapRebuild,
    kBootstrapStatus,
    kBudgetExhausted,
    kCachedPlanRequestFailed,
    kCandidateBindingRevisionConflict,
    kCandidateComponentProductOrControlPathMismatch,
    kCandidateDomainRevisionConflict,
    kCandidateNativeHostAmbiguous,
    kCandidateNativeHostMissing,
    kCandidateOutputProviderDomainMismatch,
    kCandidateParticipantClosureEmptyOrOversized,
    kCandidateProviderDomainClosureInvalid,
    kCandidateSceneFrameQueryMismatch,
    kCandidateSceneFrameResolverNotInstalled,
    kCandidateStateBindingMismatch,
    kCandidateStateBindingUnavailable,
    kCandidateStateCoordinateMismatch,
    kCandidateStatePathDisjoint,
    kCandidateStatePathMismatch,
    kCandidateStateProjectionNonfinite,
    kCanonicalByteBoundExceeded,
    kCanonicalDecodingFailed,
    kCanonicalEncodingFailed,
    kCanonicalRoundTripMismatch,
    kCanonicalizationFailed,
    kCapabilityCommandBindingInvalid,
    kCapabilityCommandContractInvalid,
    kCapabilityCommandCoordinateKindInvalid,
    kCapabilityCommandEffortInvalid,
    kCapabilityCommandInvalid,
    kCapabilityCommandOptionInvalid,
    kCapabilityCommandOptionsInvalid,
    kCapabilityCommandPositionInvalid,
    kCapabilityCommandPreviewOperationBusy,
    kCapabilityCommandSchemaInvalid,
    kCapabilityCommandSchemaProjectionInvalid,
    kCapabilityMissing,
    kCapabilityNotOffered,
    kCapabilityProviderBindings,
    kCapabilityReferenceLimitExceeded,
    kCapturedNodeInterruptBindingMismatch,
    kCapturedNodeInterruptRuleUnqualified,
    kCapturedNodeInterruptScopeConflict,
    kCapturedNodeInterruptScopeInvalid,
    kCapturedNodeInterruptStopProfileUnqualified,
    kCapturedNodeInterruptTargetMismatch,
    kCarriedAttachmentAlreadyExists,
    kCarriedObjectLost,
    kCarriedObjectLostSignalUnavailable,
    kCarriedSceneResourceResolutionMissingOrForeign,
    kCarrierFrameResolutionForeign,
    kCarrierFrameResolutionMissing,
    kCarrierStopUnavailable,
    kCartesianFallbackInvalid,
    kCartesianFidelityEvidenceInvalid,
    kCartesianFidelityMetricsInvalid,
    kCartesianFrameUnknown,
    kCartesianIkFailure,
    kCartesianIncomplete,
    kCartesianJointLimitViolation,
    kCartesianModelDynamicsLimitsUnavailable,
    kCartesianNumericOptionInvalid,
    kCartesianPathIncomplete,
    kCartesianPathMovingTakeoverRefused,
    kCartesianPathParameterInvalid,
    kCartesianPathToleranceExceeded,
    kCartesianPathTooDense,
    kCartesianRequestInvalid,
    kCartesianResourceBudgetExceeded,
    kCartesianResumeProgressUnavailable,
    kCartesianSpeedModeInvalid,
    kCartesianStartWaypointMismatch,
    kCartesianTcpLinearSpeedMissing,
    kCartesianTimeParameterizationFailed,
    kCartesianTrackingStalled,
    kCartesianTrajectoryInterpolantInvalid,
    kCartesianTrajectoryInterpolantJointMappingInvalid,
    kCartesianTrajectoryJointOrderInvalid,
    kCartesianTrajectorySampleInvalid,
    kCartesianTrajectoryShapeInvalid,
    kCartesianWaypointCorrespondenceInvalid,
    kCartesianWaypointNotFinite,
    kCatalogSchemaInvalidValue,
    kCellAdmissionLivenessPublicationUnsupported,
    kCellAdmissionOperatorAlarmAttentionUnsupported,
    kCellAdmissionRequestFailed,
    kCellAdmissionResponseOversized,
    kCellCapabilityMissing,
    kCellId,
    kCellIdChanged,
    kCellLatched,
    kCellLayoutInvalid,
    kCellLayoutUnavailable,
    kCellMismatch,
    kCertifiedContainmentExecutionMismatch,
    kClaimCapacityExhausted,
    kClaimIdentityInvalid,
    kClaimReleaseNotExact,
    kClampBoundsInverted,
    kCleanupDeadlineExceeded,
    kClientIncidentInvalid,
    kCoherentStateCaptureReadUnsupported,
    kCoherentStateCaptureTimeMismatch,
    kCollisionBodyMissing,
    kCollisionBodyNotMounted,
    kCollisionGeometryMissingOrStale,
    kCollisionGeometryUnresolved,
    kCollisionPolicyContentHashInvalid,
    kCollisionPolicyResolverNotInstalled,
    kCollisionPolicyRevisionIdInvalid,
    kCollisionProjectionException,
    kCollisionProjectionObservedStateInvalid,
    kCollisionQueryBusy,
    kCollisionQueryInconclusive,
    kCollisionQueryPreparationFailed,
    kCollisionResourceCandidateEngineMissing,
    kCollisionResourceCandidateInspectionFailed,
    kCollisionResourceCandidateInvalid,
    kCollisionResourceCandidateSnapshotInvalid,
    kCollisionResourceCandidateSnapshotUnavailable,
    kCollisionResourceGenerationExhausted,
    kCollisionResourceKernelNotIdle,
    kCollisionResourceKernelTransitionActive,
    kCollisionResourceLookaheadActive,
    kCollisionResourceLookaheadCapacityMismatch,
    kCollisionResourceLookaheadPrepareFailed,
    kCollisionResourcePreparedOperationActive,
    kCollisionResourceProgressAuthorityMissing,
    kCollisionResourcePublisherMissing,
    kCollisionResourceRuntimeMonitorActive,
    kCollisionResourceSetNotInstalled,
    kCollisionResourceValidationActive,
    kCollisionResourceValidationCapacityMismatch,
    kCollisionRuleConfirmationRequired,
    kCollisionRuleIdDuplicate,
    kCollisionRuleIdInvalid,
    kCollisionRuleSelectionInvalid,
    kCollisionRuleSelectionUnresolved,
    kCollisionRuleSpringSliderUnresolved,
    kCollisionRuleValueInvalid,
    kCollisionRulesBoundExceeded,
    kCollisionRulesOverlap,
    kCollisionRulesTrackedPairCapacityExceeded,
    kCollisionRulesWorldUnavailable,
    kCollisionValidationCancelled,
    kCollisionValidationSerialFallbackException,
    kCollisionValidationTrajectoryUnsampleable,
    kCollisionValidationWorkerException,
    kCollisionWorldContentHashInvalid,
    kCollisionWorldRevisionIdInvalid,
    kCollisionWorldRevisionMismatch,
    kCollisionWorldSnapshotPublisherException,
    kCollisionWorldSnapshotUnavailable,
    kCommandChannelBindingsInvalid,
    kCommandCursorOutOfRange,
    kCommandEstimateAttachRejected,
    kCommandNotAllowed,
    kCommandOptionUnsupported,
    kCommandOptionsInvalid,
    kCommandResourceBindingsInvalid,
    kCommandRuleInvalid,
    kCommandStopEvidenceInvalid,
    kCommandTargetMissing,
    kCommandedInitializationInvalid,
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
    kComponentEnabled,
    kComponentFault,
    kComponentFolderExists,
    kComponentFrameLookupInvalid,
    kComponentFrameLookupStale,
    kComponentGeneratedMissing,
    kComponentGenerationSelectionChanged,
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
    kComponentLifecycleEffectsNotSettled,
    kComponentLifecycleResourcesNotSettled,
    kComponentLifecycleStepInFlight,
    kComponentLimitExceeded,
    kComponentLocalStateHasNoModelProjection,
    kComponentManifestInvalid,
    kComponentMeshUnresolved,
    kComponentModelUnavailable,
    kComponentModelUnreadable,
    kComponentMovedExternallyInMotion,
    kComponentNotEnabled,
    kComponentNotFound,
    kComponentNotPrepared,
    kComponentNotReady,
    kComponentNotRegistered,
    kComponentOwnerStalled,
    kComponentPackageConflict,
    kComponentProcessStartFailed,
    kComponentQuiesceNotDrained,
    kComponentReadinessEffectsNotSettled,
    kComponentReadinessResourcesNotSettled,
    kComponentRebootTimeout,
    kComponentRebooting,
    kComponentRecoveryConfirmationChanged,
    kComponentReferenceMissing,
    kComponentRegistrationStale,
    kComponentRoleUnknownLink,
    kComponentRouteUnavailable,
    kComponentRuntimeScaleMismatch,
    kComponentScenarioMismatch,
    kComponentSchemaRefuses,
    kComponentStateUnknown,
    kComponentStreamAbsent,
    kComponentStreamDeclarationInvalid,
    kComponentStreamOverrideInvalid,
    kComponentStreamStale,
    kComponentUnavailable,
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
    kComputedCompletionAcknowledged,
    kConfidenceBelowMin,
    kConfigurationApplyDependenciesNotCurrent,
    kConfigurationApplyForeignClaim,
    kConfigurationApplyOldClaimsChanged,
    kConfigurationApplyOldDomainUnavailable,
    kConfigurationApplyOldFenceHeld,
    kConfigurationApplyOldFenceUnsettled,
    kConfigurationApplyOriginalClaimUnavailable,
    kConfigurationApplyValidatorRequired,
    kConfigurationFenceHeld,
    kConfigurationFenceIdentityInvalid,
    kConfigurationFenceMutexUnavailable,
    kConfigurationFenceNotHeld,
    kConfigurationFenceRequestConflict,
    kConfigurationFenceVerificationFailed,
    kConfigurationInvalid,
    kConfigurationMismatch,
    kConfigurationPreservationFailed,
    kConfigurationPublicationFailed,
    kConfigurationPublicationIncomplete,
    kConfigurationScopeNotCanonical,
    kConfigurationSettlementFailed,
    kConfiguredRobotGeometryMissing,
    kConfiguredRobotMeasuredStateUnavailable,
    kConfiguredRobotMembershipInvalid,
    kConfiguredRobotMissing,
    kConfirmationLatencyNegative,
    kConfirmationRequired,
    kConfirmationStale,
    kConflictingActiveProjection,
    kContactBeforeTerminalWindow,
    kContactBodiesStatic,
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
    kContinuousMeasuredJointSourceRequired,
    kControlBindings,
    kControlEpochChanged,
    kControlFreshnessExpired,
    kControlFreshnessInvalid,
    kControlMonotonicClockInvalid,
    kControlPathRequired,
    kControlProjectionSourceUnavailable,
    kControlProjectionStale,
    kControlProjectionSynchronizing,
    kControlProjectionUnavailable,
    kControlSessionClosed,
    kControlSessionOrdinaryCommandPending,
    kControlSessionRuntimeScalePending,
    kControlledHardStopBrakeInputInvalid,
    kControlledHardStopBrakeInvalid,
    kControlledHardStopElapsedInvalid,
    kControlledHardStopLimitsUnavailable,
    kControlledHardStopNotInstalled,
    kControlledHardStopRejected,
    kControlledStopAppliedFactorZero,
    kControlledStopCapabilityUnavailable,
    kControlledStopDeadlineExceeded,
    kControlledStopErrorInvalid,
    kControlledStopFrozenFactorUnusable,
    kControlledStopJerkProfileNotPrepared,
    kControlledStopModesExhausted,
    kControlledStopNoObservedState,
    kControlledStopNumericEvidenceInvalid,
    kControlledStopPlannerFailed,
    kControlledStopPortNotImplemented,
    kControlledStopProjectionInvalid,
    kControllerActionBindingMismatch,
    kControllerBindingContractMismatch,
    kControllerBindingGenerationChanged,
    kControllerBindingInvalid,
    kControllerBindingLost,
    kControllerBindingRejected,
    kControllerBindingStale,
    kControllerBindingUnavailable,
    kControllerCancelTimeout,
    kControllerFeedbackTimeout,
    kControllerGoalDispatchFailed,
    kControllerGoalGenerationExhausted,
    kControllerGoalIdInvalid,
    kControllerGoalIdentityConflict,
    kControllerGoalIdentityInvalid,
    kControllerGoalRejected,
    kControllerGoalResponseTimeout,
    kControllerJointOrderMismatch,
    kControllerLifecycleExpectedDomainInvalid,
    kControllerLifecycleInvalid,
    kControllerManagerUnavailable,
    kControllerManagerUnresponsive,
    kControllerResultFailed,
    kControllerTerminalResultUnsuccessful,
    kControllersStoppedAfterEstop,
    kCoordinateDimensionMismatch,
    kCoordinateIdentityMissingOrDuplicate,
    kCoordinatePositionNonfinite,
    kCoordinateUnitMismatch,
    kCoordinateVelocityNonfinite,
    kCovarianceExceeded,
    kCriticalProgressSequenceRegressed,
    kCriticalProgressStale,
    kCurrentRouteMissing,
    kCurrentRouteReadFailed,
    kCurrentRouteUnqualified,
    kCurrentValidationFailed,
    kCustomTcpContactBodyUnknown,
    kCustomTcpDuplicate,
    kCustomTcpInvalid,
    kCustomTcpNameCollision,
    kCustomTcpParentUnknown,
    kCycleManagerUnavailable,
    kCycleRecoveryActionRejected,
    kCycleRecoveryOfferStale,
    kCycleRecoveryOwnerUnavailable,
    kDeadlineExhausted,
    kDecelerationTimeNotLargerThanHandoff,
    kDefaultTcpUnavailable,
    kDefaultTcpUnknown,
    kDeploymentActivationClassificationUnavailable,
    kDeploymentAppliedChanged,
    kDeploymentAppliedProjectionMismatch,
    kDeploymentAppliedUnavailable,
    kDeploymentApplyNothingToApply,
    kDeploymentArtifactChanged,
    kDeploymentArtifactInvalid,
    kDeploymentArtifactNotFound,
    kDeploymentArtifactOversized,
    kDeploymentArtifactOverwriteConfirmationRequired,
    kDeploymentArtifactPathInvalid,
    kDeploymentArtifactPermissionDenied,
    kDeploymentArtifactReadFailed,
    kDeploymentArtifactRootsUnavailable,
    kDeploymentArtifactSuffixInvalid,
    kDeploymentArtifactTargetInvalid,
    kDeploymentArtifactUnavailable,
    kDeploymentArtifactWriteFailed,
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
    kDeploymentMachinePartWithoutMachine,
    kDeploymentMemberMissing,
    kDeploymentMemberOwnerInactive,
    kDeploymentMemberOwnerMissing,
    kDeploymentMemberRoleRepeated,
    kDeploymentMemberRoleUnknown,
    kDeploymentMotionSpeedInvalid,
    kDeploymentMotionSpeedMissing,
    kDeploymentMotionTargetLimitInvalid,
    kDeploymentMotionTargetLimitScopeMismatch,
    kDeploymentMotionTargetLimitUnavailable,
    kDeploymentRetainedDraftInvalid,
    kDeploymentSavedPathUnavailable,
    kDeploymentSavedUnavailable,
    kDeploymentSignalMemberInactive,
    kDeploymentToolReplacementInvalid,
    kDeploymentToolUnmounted,
    kDerivedCollisionPolicyFieldsAreReadOnly,
    kDerivedScopeInvalid,
    kDescriptorDuplicate,
    kDescriptorGeometryBindingMismatch,
    kDescriptorGeometryCoordinateMismatch,
    kDescriptorRobotNotConfigured,
    kDesiredControlConfigurations,
    kDetectionNotFound,
    kDetectionTimeout,
    kDiagnosticCommandSourceReasonMissing,
    kDiagnosticPlannerProjectionMismatch,
    kDiagnosticPlanningNotPreparable,
    kDirectControlJointLimitInvalid,
    kDirectControlPrimaryTargetAmbiguous,
    kDirectControlPrimaryTargetMissing,
    kDirectControlProductMismatch,
    kDiskSpaceBelowFloor,
    kDispatchLatencyConsumedAllWaypoints,
    kDispatchLatencyExceedsLeadIn,
    kDispatchOutcomeUnknown,
    kDivisionByZero,
    kDomainObservationGenerationExhausted,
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
    kDriverActionInterrupted,
    kDriverActionUnsupported,
    kDriverFaultPresent,
    kDriverGenerationExhausted,
    kDriverGeometricContactBindingInvalid,
    kDriverGpioInputSelectorAbsent,
    kDriverInputGateFailed,
    kDriverInputMembershipInvalid,
    kDriverInputProfileUnsupported,
    kDriverInputSourceInvalid,
    kDriverManifestNotExact,
    kDriverMockInitialValueAbsent,
    kDriverMockSignalNotOwned,
    kDriverNotPrepared,
    kDriverOccurrenceInvalid,
    kDriverOutputChannelInvalid,
    kDriverOutputMembershipInvalid,
    kDriverPoseSourceInstallInvalid,
    kDriverPrimitivePreconditionChanged,
    kDriverPrimitiveStaleOrCancelled,
    kDriverProcessExited,
    kDriverRebindHasNoNewApplyIdentity,
    kDriverRebindMembershipChanged,
    kDriverRebindUnavailable,
    kDriverResourceClosureNotExact,
    kDriverResourcesAbsent,
    kDriverResourcesAlreadyInstalledOrAbsent,
    kDriverRosBoolGroupUnsupported,
    kDriverRosMappedSourceInvalid,
    kDriverRosOwnerMismatch,
    kDriverRosOwnerNotInstalled,
    kDriverRosOwnerRecoveryInProgress,
    kDriverRosRecoveryInvalid,
    kDriverTimerCancellationFailed,
    kDriverTransportLost,
    kDriverTransportUnavailable,
    kDuplicateComponentInstance,
    kDuplicateContactRulePair,
    kDynamicStartContactCapacityExceeded,
    kDynamicStartContactQueryInconclusive,
    kDynamicStartContactRuleIdentityFailed,
    kEditedOutsideManyforge,
    kEffectiveCollisionPolicyContractMismatch,
    kEffectiveCollisionPolicyDigestMismatch,
    kEffectiveCollisionPolicyMismatch,
    kEffectiveCollisionPolicyNotCanonical,
    kEffectiveCollisionPolicyUnavailable,
    kEffortKindInvalid,
    kElementNotSpringSlider,
    kEmittedTrajectorySampleInvalid,
    kEmittedTrajectoryShapeInvalid,
    kEmptyTrajectory,
    kEndEffectorTcpUnavailable,
    kEndedExecutionRetiredByAdmission,
    kEndpointBodiesInvalid,
    kEndpointBodyIdsInvalid,
    kEndpointContractTagInvalid,
    kEngineLinkCapacityExceeded,
    kEngineRequestNotAvailable,
    kEvaluationStepLimit,
    kEventSubscriberException,
    kExecuteAdmissionRejected,
    kExecuteControlUnavailable,
    kExecutedStopModeInvalid,
    kExecutingTransitionRejected,
    kExecutionAborted,
    kExecutionAdmissionBindingMismatch,
    kExecutionAdmissionGenerationChanged,
    kExecutionAdmissionLost,
    kExecutionAdmissionRejected,
    kExecutionAdmissionStale,
    kExecutionAdmissionUnavailable,
    kExecutionAssistantTurnInProgress,
    kExecutionBackendFailed,
    kExecutionBackendStatusErrorInvalid,
    kExecutionBackendStatusIdentityInvalid,
    kExecutionBackendStatusShapeInvalid,
    kExecutionBackendStatusStateInvalid,
    kExecutionChanged,
    kExecutionCommandInvalid,
    kExecutionCommandOversized,
    kExecutionCommandRejected,
    kExecutionCommandResponseIdentityMismatch,
    kExecutionCommandResponseInvalid,
    kExecutionCommandResponseOversized,
    kExecutionCommandTransportFailure,
    kExecutionComponentCommandUnsupported,
    kExecutionControlCommandInProgress,
    kExecutionControlCommandUnsupported,
    kExecutionControlDeliveryUncertain,
    kExecutionControlIngressBusy,
    kExecutionControlPayloadInvalid,
    kExecutionControlProjectionCapacityInvalid,
    kExecutionControlProjectionInvalid,
    kExecutionControllerNotReady,
    kExecutionCriticalFault,
    kExecutionDeploymentDraftUnapplied,
    kExecutionEffectUncertain,
    kExecutionEnvironmentEpochChanged,
    kExecutionEnvironmentIdentityMissing,
    kExecutionEventMirrorBehind,
    kExecutionEventMirrorUnavailable,
    kExecutionEventStreamDead,
    kExecutionEventStreamFailed,
    kExecutionEventStreamInvalid,
    kExecutionEventSubscribersFull,
    kExecutionEventSubscriptionInvalid,
    kExecutionEventSubscriptionOverflow,
    kExecutionFrameTransformUnavailable,
    kExecutionHostChildUnavailable,
    kExecutionHostContractOfferChanged,
    kExecutionHostContractOfferMissing,
    kExecutionHostExited,
    kExecutionHostIncompatible,
    kExecutionHostInternalFault,
    kExecutionHostLate,
    kExecutionHostPlannedStopOverrun,
    kExecutionHostProductMissing,
    kExecutionHostProductVerificationFailed,
    kExecutionHostScalePreparationInvalid,
    kExecutionHostUnready,
    kExecutionIdExhausted,
    kExecutionIdentityProjectionInvalid,
    kExecutionIoOutputLaneBusy,
    kExecutionMotionNotAdmitted,
    kExecutionObservationCancelled,
    kExecutionObservationCommandUnsupported,
    kExecutionObservationCursorInvalid,
    kExecutionObservationProjectionInvalid,
    kExecutionOperationContextAmbiguous,
    kExecutionOperationContextInvalid,
    kExecutionOperationContextUnavailable,
    kExecutionOperationObservationChanged,
    kExecutionOperationPathInvalid,
    kExecutionOperationTargetUnavailable,
    kExecutionOrdinaryCommandUnsupported,
    kExecutionOwnerConnectionLost,
    kExecutionOwnerNotReady,
    kExecutionOwnerUnavailable,
    kExecutionPlanningJobsBusy,
    kExecutionPortBackendResetUnsupported,
    kExecutionPortExecutionInFlight,
    kExecutionPortLaneFactsMismatch,
    kExecutionPortMissing,
    kExecutionPortNotReady,
    kExecutionPortPreparedDispatchRequired,
    kExecutionPortRebindBusy,
    kExecutionPortRouteRebindBusy,
    kExecutionPortRouteRebindMismatch,
    kExecutionPortStopInFlight,
    kExecutionPortSubmitRefused,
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
    kExecutionTargetObservationInvalid,
    kExecutionTargetObservationUnavailable,
    kExecutionTargetUnavailable,
    kExecutionTargetsProjectionInvalid,
    kExecutionTargetsUnavailable,
    kExecutionTimeout,
    kExecutionUnavailable,
    kExpectedInterfaceContractMissing,
    kExportLimit,
    kExpressionCheckExclusionInvalid,
    kExpressionEnvironmentInvalid,
    kExpressionEvaluationFailed,
    kExternalResources,
    kExternalSourceAuthorityInvalid,
    kExternalSourceBindingMismatch,
    kExternalSourceContractMismatch,
    kExternalSourceContractNotCanonical,
    kExternalSourceIdentityIncomplete,
    kExternalSourceModelsNoncanonical,
    kExternalSourceNotPublished,
    kExternalSourcePublicationContextMismatch,
    kExternalSourcePublicationSequenceConflict,
    kExternalSourcePublicationStale,
    kExternalSourceQueryContextMismatch,
    kExternalSourceReceiptTimeInvalid,
    kExternalSourceResourceIdentityInvalid,
    kExternalSourceResourceShapeInvalid,
    kFailedNotRetryable,
    kFailedPlanProjectionForbidden,
    kFailedValidationAckRejected,
    kFailedValidationErrorMissing,
    kFailedValidationNotRetryable,
    kFailedValidationRetryAcknowledged,
    kFailedValidationRetryable,
    kFaultCommunication,
    kFaultDrive,
    kFaultExternalControl,
    kFaultLimitViolation,
    kFaultMotionInvalid,
    kFaultProcessExited,
    kFaultProtectiveStop,
    kFaultRosTransportFailed,
    kFaultSafeguardStop,
    kFaultSelfCollision,
    kFaultStopPlanIdentityMismatch,
    kFaultStopPlanInvalid,
    kFaultStreamStale,
    kFaultVendor,
    kFinalSampleNotSeparated,
    kFiniteNumberRequired,
    kFloatLiteralOutOfRange,
    kForwardKinematicsBatchFailed,
    kForwardKinematicsFailed,
    kFrameBindingsInvalid,
    kFrameMissing,
    kFrameNotMounted,
    kFrameOrPoseInvalid,
    kFrameTagInvalid,
    kFrameTransformFailed,
    kFrameTransformPoseInvalid,
    kFrameTransformQueryMismatch,
    kFrameTransformReferenceUnsupported,
    kFrameTransformUnavailable,
    kFrameUnresolved,
    kFreshApplySuccessForeignClaim,
    kFreshApplySuccessNotExact,
    kFullStackRestartRequired,
    kFullStopRequestAttributionInvalid,
    kFullStopRequestContextInvalid,
    kGeneratedToolParametersRequired,
    kGeneratedToolWiringInvalid,
    kGeneratedToolWiringMissing,
    kGeneratedToolWiringUnknown,
    kGeometryNodeUnavailable,
    kGlobalInterruptGroupInvalid,
    kGlobalInterruptGroupUnbound,
    kGlobalInterruptKeyTypeConflict,
    kGlobalInterruptOwnerNotCurrent,
    kGlobalInterruptProgramBindingMissing,
    kGlobalInterruptScopeInvalid,
    kGlobalRuleStateOperandUnsupported,
    kGoalFrameInlinePoseUnsupported,
    kGoalFrameMotionPreviewUnsupported,
    kGoalFrameMotionTypeUnsupported,
    kGoalFrameReferenceContextUnavailable,
    kGoalFrameRequiresAbsoluteTarget,
    kGoalFrameStartStateUnavailable,
    kGoalUnverifiable,
    kGraspConfirmationInvalid,
    kGraspConfirmationLost,
    kGraspConfirmationSourceMissing,
    kGraspConfirmationUnavailable,
    kGraspContactBeforeTerminalWindow,
    kGraspNotConfirmed,
    kGripBodyMissing,
    kGripBodyUnknown,
    kGripperActionServerUnavailable,
    kGripperBusy,
    kGripperCommandCoordinateKindMismatch,
    kGripperCommandEffortInvalid,
    kGripperCommandEffortUnitMismatch,
    kGripperCommandFailedWithoutError,
    kGripperCommandLost,
    kGripperCommandNotAuthorized,
    kGripperCommandPositionInvalid,
    kGripperCommandSchemaUnsupported,
    kGripperCommandScopeUnsupported,
    kGripperCommandSubscriberUnavailable,
    kGripperDisplayOwnerUnavailable,
    kGripperDwellTimeout,
    kGripperFeedbackUnavailable,
    kGripperGoalAborted,
    kGripperGoalDispatchFailed,
    kGripperGoalRejected,
    kGripperInvalidCommand,
    kGripperJournalOwnerMissing,
    kGripperMotionControlUnsupported,
    kGripperNotConfigured,
    kGripperOutputModeInvalid,
    kGripperOwnerLostOutcomeUnknown,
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
    kGripperStopBackendCommandMismatch,
    kGripperStopCancelledBeforeEffect,
    kGripperStopCommandMismatch,
    kGripperStopCommandNotDispatched,
    kGripperStopGenerationUnavailable,
    kGripperStopIdentityConflict,
    kGripperStopPolicyMismatch,
    kGripperStopSessionMissing,
    kGripperStopStageInvalid,
    kGripperStopTargetUnavailable,
    kGripperStopUnconfirmed,
    kGripperTransportKindInvalid,
    kGripperWaitSourceUnavailable,
    kGripperWaitStale,
    kGripperWaitTimeout,
    kHardStopCancelNotDispatched,
    kHeadlessAdapterEpochExhausted,
    kHeadlessAdapterSequenceExhausted,
    kHeadlessApiClosed,
    kHeadlessApiConfigurationInvalid,
    kHeadlessApiInternalFailure,
    kHeadlessCliInvalid,
    kHeadlessComponentFaultInvalid,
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
    kHeadlessRuntimeFaultInvalid,
    kHeadlessRuntimeProjectionInvalid,
    kHeadlessRuntimeSnapshotUnavailable,
    kHeadlessSourceInvalid,
    kHeadlessValueInvalid,
    kHeadlessViewerPoseCancelled,
    kHeadlessViewerPoseClosed,
    kHeadlessViewerPoseInvalid,
    kHeartbeatFields,
    kHeartbeatInvalid,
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
    kHistorianQueryBudgetExceeded,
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
    kHostApplyParentReadUnavailable,
    kHostApplyPreparationFailureReadUnavailable,
    kHostIoOutputAddressConflict,
    kHostIoOutputAliasAmbiguous,
    kHostIoOutputAliasUnqualified,
    kHostIoOutputChannelCreationFailed,
    kHostIoOutputGpioTopicConflict,
    kHostIoOutputGpioTopicUnavailable,
    kHostIoOutputGpioTopicUnqualified,
    kHostIoOutputOccurrenceConflict,
    kHostIoOutputProfileUnqualified,
    kHostIoOutputPublicationConflict,
    kHostIoOutputResourceConflict,
    kIdentityArrayInvalid,
    kIkFailed,
    kIncompatibleOwner,
    kInitialAcquisitionNotEnqueued,
    kInitialPathDeviationExceedsLimit,
    kInitialPathProjectionFailed,
    kInitialSampleInContact,
    kInitialSceneInstallationFailed,
    kInitialScenePreparationFailed,
    kInitialSceneProjectionFailed,
    kInitialSceneProjectionUncertain,
    kInitialVelocityDeviationExceedsLimit,
    kInputNotFresh,
    kInstalledCatalogMismatch,
    kInstalledComponentLifecycleUnavailable,
    kInstalledProcessInspectionScopeStale,
    kInstalledProcessInspectionUnavailable,
    kInstalledProcessInventoryExceedsBound,
    kInstalledProcessInventoryInvalid,
    kInstanceUnavailable,
    kInsufficientReleaseProgress,
    kIntegerLiteralOutOfRange,
    kIntegerOverflow,
    kInterfacesInvalid,
    kInternalError,
    kInterpolatedAccelerationLimitExceeded,
    kInterpolatedJerkLimitExceeded,
    kInterruptActivationModeInvalid,
    kInterruptArmTimeoutInvalid,
    kInterruptConditionInvalid,
    kInterruptConditionKeyRefused,
    kInterruptFault,
    kInterruptKeyInitialRequired,
    kInterruptNodeCategoryInvalid,
    kInterruptNodeFallbackOutcomeRefused,
    kInterruptNodePolicyReferenceRefused,
    kInterruptScopeActionInvalid,
    kInterruptScopeFieldsInvalid,
    kInterruptScopeStopEntryInvalid,
    kInterruptScopeStopEntryMissing,
    kInterruptScopeStopPlanInvalid,
    kInterruptScopeStopProfileInvalid,
    kInterruptScopeStopProfileMismatch,
    kInterruptScopeSuccessThroughInvalid,
    kInterruptScopesInvalid,
    kInterruptSourceUnavailable,
    kInterruptStructuredValueEmpty,
    kInterruptStructuredValueKeyInvalid,
    kInterruptStructuredValueNumberNonFinite,
    kInterruptStructuredValueStringNotNfc,
    kInterruptStructuredValueStringTooLong,
    kInterruptStructuredValueTooManyEntries,
    kInterventionAckRejected,
    kInterventionAcknowledgedForRetry,
    kInterventionEvidenceInvalid,
    kInterventionEvidencePresenceInvalid,
    kInterventionOfferNotCurrent,
    kInterventionOfferNotExact,
    kInterventionRequired,
    kInvalidAliTiming,
    kInvalidAnchorNegativeTimeS,
    kInvalidCharacter,
    kInvalidCollisionRule,
    kInvalidComputeLatencyS,
    kInvalidContactRuleSampleFractions,
    kInvalidCovariance,
    kInvalidDetectionArray,
    kInvalidEscape,
    kInvalidExecutionTimeout,
    kInvalidGripperSemantics,
    kInvalidInstanceId,
    kInvalidIntegrationStepS,
    kInvalidJointDynamicsLimit,
    kInvalidJointState,
    kInvalidLeadInBudgetS,
    kInvalidMessage,
    kInvalidName,
    kInvalidNativeDetection,
    kInvalidNumber,
    kInvalidPathTimeRate,
    kInvalidPlanningTimeout,
    kInvalidPose,
    kInvalidPoseArray,
    kInvalidProjectedVelocity,
    kInvalidQuaternion,
    kInvalidRequest,
    kInvalidRetimerTiming,
    kInvalidRuntimeVelocityScaleAtTrip,
    kInvalidSamplePeriodS,
    kInvalidSelectionContext,
    kInvalidSelectionOutcome,
    kInvalidSelectionResponse,
    kInvalidSourceSnapshot,
    kInvalidStartPathRate,
    kInvalidStartPathRateAccel,
    kInvalidStartPathTime,
    kInvalidStateTransition,
    kInvalidStopDeadlineS,
    kInvalidStopJournalProjection,
    kInvalidStopTrajDeltaS,
    kInvalidTimestamp,
    kInvalidTransform,
    kInvalidTripPathRate,
    kInvalidTripPathTime,
    kInvalidValue,
    kInvalidZeroSpeedHoldTimeout,
    kInvariantViolation,
    kIoAcquisitionBoundsInvalid,
    kIoAcquisitionDuplicateSignal,
    kIoCatalogBoundsInvalid,
    kIoChangedOutsideUnsupported,
    kIoConditionBoundsInvalid,
    kIoConditionChildrenInvalid,
    kIoConditionComparisonInvalid,
    kIoConditionDepthExceeded,
    kIoConditionInputCountMismatch,
    kIoConditionInputDeclarationInvalid,
    kIoConditionInputIndexInvalid,
    kIoConditionInputTypeMismatch,
    kIoConditionInputUnknown,
    kIoConditionKeyInputInvalid,
    kIoConditionOperandTypesIncompatible,
    kIoConditionPostorderInvalid,
    kIoConditionSignalInputInvalid,
    kIoConditionStringBoundExceeded,
    kIoConditionUnreachableNode,
    kIoConditionUnusedInput,
    kIoConditionValueNonfinite,
    kIoConditionWorkspaceTooSmall,
    kIoCursorGenerationStale,
    kIoCursorRangeInvalid,
    kIoDeviceSendersGone,
    kIoDeviceStalled,
    kIoGlobalRuleActivationStale,
    kIoGlobalRuleApplyFenceHeld,
    kIoGlobalRuleCandidateConflict,
    kIoGlobalRuleCandidateContextMismatch,
    kIoGlobalRuleCandidateInvalid,
    kIoGlobalRuleCandidateParentNotHeld,
    kIoGlobalRuleCandidateStale,
    kIoGlobalRuleCantWatch,
    kIoGlobalRuleCatalogInvalid,
    kIoGlobalRuleDefinitionInvalid,
    kIoGlobalRuleGroupScopeInvalid,
    kIoGlobalRuleGroupSubjectInvalid,
    kIoGlobalRuleKeyUnionInvalid,
    kIoGlobalRuleOwnerIncomplete,
    kIoGlobalRuleParentMismatch,
    kIoGlobalRuleProjectionConflict,
    kIoGlobalRuleProjectionException,
    kIoGlobalRuleResponseEvidenceStale,
    kIoGlobalRuleResponseMembershipInvalid,
    kIoGlobalRuleResponseMembershipStale,
    kIoGlobalRuleResponsePlanStale,
    kIoGlobalRuleResponsePolicyStale,
    kIoGlobalRuleResponseStale,
    kIoGlobalRuleRestoreNotExcluded,
    kIoGlobalRuleSearchExpectationInvalid,
    kIoGlobalRuleServiceContextMismatch,
    kIoGlobalRuleServiceIdentityMismatch,
    kIoGlobalRuleServiceMissing,
    kIoGlobalRuleWaitingDefinitionInvalid,
    kIoGlobalRuleWaitingForProgram,
    kIoIngressLossInvalid,
    kIoInputHasOutputContract,
    kIoInputNotMatched,
    kIoInputUnavailable,
    kIoManualWriteMotionExecuting,
    kIoMockEchoOutputNotFound,
    kIoMockInputInvalid,
    kIoMockInputRequired,
    kIoOutputAcceptanceUnknown,
    kIoOutputAliasPredecessorMismatch,
    kIoOutputAliasRebindStale,
    kIoOutputChangedOutsideUnavailable,
    kIoOutputContractInvalid,
    kIoOutputControllerOwned,
    kIoOutputDriverGenerationStale,
    kIoOutputDriverRetired,
    kIoOutputNotSubmitted,
    kIoOutputProviderMismatch,
    kIoOutputPublicationConflict,
    kIoOutputPublicationInvalid,
    kIoOutputSourceRejected,
    kIoOutputWriteFailed,
    kIoOwnerRecoveryInvalid,
    kIoOwnerRecoveryStale,
    kIoProviderComponentAmbiguous,
    kIoProviderDeviceConfigurationInvalid,
    kIoProviderDeviceOutputBudgetInvalid,
    kIoProviderDeviceOutputBudgetMissingOrUnused,
    kIoProviderDeviceOutputBudgetUnused,
    kIoProviderDevicePolicyCoverageMismatch,
    kIoProviderDevicePolicyMissing,
    kIoProviderDomainInvalid,
    kIoProviderDomainKindInvalid,
    kIoProviderDomainProjectionMismatch,
    kIoProviderEndpointOwnerMismatch,
    kIoProviderEndpointUnqualified,
    kIoProviderLifecycleCatalogUnqualified,
    kIoProviderLifecycleManifestMissing,
    kIoProviderLifecycleUnavailable,
    kIoProviderManifestAmbiguous,
    kIoProviderManifestOfferMismatch,
    kIoProviderOwnershipAmbiguous,
    kIoProviderOwnershipMissing,
    kIoProviderRuntimeMissing,
    kIoProviderRuntimeProfileAmbiguous,
    kIoProviderSignalMembershipInvalid,
    kIoProviderSignalMembershipMissing,
    kIoProviderTargetUnqualified,
    kIoProviderTransportUnavailable,
    kIoReceiverTimestampInvalid,
    kIoReceiverTimestampRegressed,
    kIoResourcePreparationIncomplete,
    kIoRosConnectionComponentHasControllerBinding,
    kIoRosOutputSetupFailed,
    kIoRosOwnerMismatch,
    kIoRosSubscriptionFailed,
    kIoRuleActivationUnsupported,
    kIoRuleActiveAtArm,
    kIoRuleArmIdentityMismatch,
    kIoRuleBaselineUnavailable,
    kIoRuleBlackboardKeyMismatch,
    kIoRuleEvidenceProcessingNotificationFailed,
    kIoRuleFaultTerminal,
    kIoRuleGenerationStale,
    kIoRuleMembershipStale,
    kIoRuleNaturalCompletionNotAllowed,
    kIoRuleNaturalCompletionProofMissing,
    kIoRuleNominalStopNotProved,
    kIoRuleOrderingEvidenceMissing,
    kIoRuleOutcomeInvalid,
    kIoRuleOutcomeMissing,
    kIoRuleParticipantMissing,
    kIoRuleParticipantStateMismatch,
    kIoRulePolicyNotInstalled,
    kIoRulePolicyScopeMissing,
    kIoRulePolicyUnqualified,
    kIoRulePreparedScopeMismatch,
    kIoRulePreparedStopResponseMismatch,
    kIoRuleRegistrationRetired,
    kIoRuleRequestInvalid,
    kIoRuleRequestedStopEntryNotProved,
    kIoRuleRequiredSourceLost,
    kIoRuleRequiredSourcesInvalid,
    kIoRuleRequiredSourcesMismatch,
    kIoRuleResponseMembershipInvalid,
    kIoRuleResponsePolicyStale,
    kIoRuleResponseScopeStale,
    kIoRuleScopeStale,
    kIoRuleServiceMissing,
    kIoRuleServiceMissingOnRetirement,
    kIoRuleServiceUnavailable,
    kIoRuleServiceUnsupported,
    kIoRuleSourceDisableProgramActive,
    kIoRuleSourceDisabled,
    kIoRuleSourceInvalid,
    kIoRuleSourceUnavailable,
    kIoRuleStateAcquisitionInvalid,
    kIoRuleStateContextInvalid,
    kIoRuleStateJournalUnsupported,
    kIoRuleStateRowInvalid,
    kIoRuleStateRowsNotCanonical,
    kIoRuleStopDeclarationInvalid,
    kIoRuleStopEntryBindingMismatch,
    kIoRuleStopEntryChainInvalid,
    kIoRuleStopEntryInvalid,
    kIoRuleStopEntryNotQualified,
    kIoRuleStopEntrySkipsSoftwareFloor,
    kIoRuleStopEntryTargetUnqualified,
    kIoRuleStopModeInvalid,
    kIoRuleStopModeParametersUnavailable,
    kIoRuleStopModelMapMismatch,
    kIoRuleStopPlanMismatch,
    kIoRuleStopProductAmbiguous,
    kIoRuleStopProductMissing,
    kIoRuleStopProfileInvalid,
    kIoRuleStopRouteAmbiguous,
    kIoRuleStopRouteMissing,
    kIoRuleStopSelectionRequiresLiteral,
    kIoRuleStopTargetAmbiguous,
    kIoRuleStopTargetUnbound,
    kIoRuleSuccessThroughBindingMismatch,
    kIoRuleSuccessThroughExceeded,
    kIoRuleSuccessThroughOutsideSuffix,
    kIoRuleTeardownRetireFailed,
    kIoRuleTerminalWithoutResponseCertificate,
    kIoSampleShapeInvalid,
    kIoSequenceExhausted,
    kIoSignalCatalogStale,
    kIoSignalChangedOutsideUnavailable,
    kIoSignalConfigurationInvalid,
    kIoSignalContractUnsupported,
    kIoSignalDescriptorInvalid,
    kIoSignalDescriptorStale,
    kIoSignalDirectionMismatch,
    kIoSignalFreshnessUnsupported,
    kIoSignalIdentityInvalid,
    kIoSignalLivenessFreshnessMismatch,
    kIoSignalLivenessUnproven,
    kIoSignalLivenessUnsupported,
    kIoSignalOwnerMismatch,
    kIoSignalProviderAddressInvalid,
    kIoSignalProviderSelectorInvalid,
    kIoSignalProviderTargetMismatch,
    kIoSignalProviderUnsupported,
    kIoSignalPublicationUnconfirmed,
    kIoSignalServiceContextStale,
    kIoSignalServiceGlobalCatalogActive,
    kIoSignalServiceProgramActive,
    kIoSignalServiceRulesActive,
    kIoSignalServiceUnavailable,
    kIoSignalSourceMismatch,
    kIoSignalTransitionUnsupported,
    kIoSignalTypeMismatch,
    kIoSignalUnbound,
    kIoSignalUnknown,
    kIoSnapshotBoundsInvalid,
    kIoSourceAvailabilitySequenceStale,
    kIoSourceBoundExceeded,
    kIoSourceErrorInvalid,
    kIoSourceIncarnationInvalid,
    kIoSourceIncarnationStale,
    kIoSourceInstallPredecessorStale,
    kIoSourceKindMismatch,
    kIoSourceNotInstalled,
    kIoSourceRecordBoundInvalid,
    kIoSourceSequenceStale,
    kIoSourceUnavailable,
    kIoSourceUnknown,
    kIoSyntheticSourceCapabilityInvalid,
    kIoSyntheticSourceCapabilityUnknown,
    kIoSystemSignalConflict,
    kIoWaitTimeout,
    kIoWatchBoundExceeded,
    kIoWatchConditionUnsupported,
    kIoWatchGenerationStale,
    kIoWatchNodeUnsupported,
    kIoWatchReleased,
    kIoWatchRunRetired,
    kIoWatchScopeCapacityExhausted,
    kIoWatchScopeInvalid,
    kIoWatchScopeReleaseUnsupported,
    kIoWatchScopeReleased,
    kIoWatchScopeStale,
    kIsaacProfileDegraded,
    kIsaacReadinessTimeout,
    kIsaacReadinessUnavailable,
    kIsaacStartFailed,
    kJointGoalSourceJointUnresolved,
    kJointLimitsUnavailable,
    kJointSetIncomplete,
    kJointTargetDuplicateJoint,
    kJointTargetEmpty,
    kJointTargetEmptyJoint,
    kJointTargetShapeMismatch,
    kJointTargetValueNotFinite,
    kJointTopicMismatch,
    kJournaldUnavailable,
    kJsonParse,
    kKernelApplyFenceRequestFailed,
    kKernelOwnerUnavailable,
    kKeyDeclarationChanged,
    kKeyNotDeclaredPersistent,
    kKinematicActiveConfigurationAmbiguous,
    kKinematicActiveConfigurationScopeMismatch,
    kKinematicCollapsedSourceConflict,
    kKinematicCoordinateAmbiguous,
    kKinematicCoordinateKindUnsupported,
    kKinematicCoordinateMissing,
    kKinematicCoordinateProjectionNonfinite,
    kKinematicCoordinateSourceAmbiguous,
    kKinematicCoordinateStateMissing,
    kKinematicCoordinateUnitMismatch,
    kKinematicDependencyDomainConflict,
    kKinematicDependencyInvalid,
    kKinematicDependencyShapeInvalid,
    kKinematicDynamicPassiveModelUnavailable,
    kKinematicEvaluationTimeInvalid,
    kKinematicJointIdentityInvalid,
    kKinematicModelCoordinateDuplicate,
    kKinematicPathDisconnected,
    kKinematicPathNotCellRooted,
    kKinematicPathWrongTerminal,
    kKinematicQueryIdentityInvalid,
    kKinematicResourceScopeMismatch,
    kKinematicSourceBindingInvalid,
    kKinematicSourceNotRequiredByPath,
    kKinematicSourceProjectionInvalid,
    kKinematicStatePublicationMismatch,
    kKinematicStateResourceMissing,
    kKinematicStateSourceAmbiguous,
    kKinematicStateSourceUnavailable,
    kKinematicStateViewShapeMismatch,
    kKinematicViewIdentityInvalid,
    kLaneGuardMotionNotAdmitted,
    kLateCancelExecutionIdentityMissing,
    kLateCancelExecutionUnmapped,
    kLateCancelJournalUnavailable,
    kLateCancelKernelUnavailable,
    kLateCancelOperationTerminal,
    kLateCancelOutcomeUnknown,
    kLateCancelOwnerChanged,
    kLateCancelOwnerUnavailable,
    kLateCancelParticipantTerminal,
    kLateCancelProjectionPending,
    kLateCancelSessionUnavailable,
    kLateControlCycle,
    kLateGripperCancelOutcomeUnknown,
    kLegacyAngularProjectionUnitMismatch,
    kLegacyInterruptPolicyRuntimeUnsupported,
    kLifecycleHealthUnavailable,
    kLiveSceneSnapshotUnavailable,
    kLogicNodeBindingUnavailable,
    kLogicalSceneSourceAbsent,
    kLogicalSceneSourceInvalid,
    kLookaheadCursorPrecedesTrajectoryAnchor,
    kLookaheadSampleOutsideTrajectory,
    kLookaheadSampleTimesInvalid,
    kLookaheadSelectionInvalidArguments,
    kLookaheadTrajectoryMalformed,
    kLookaheadTrajectorySampleFailed,
    kMalformedStopIngressInvalid,
    kManagerApplyAcceptanceInvalid,
    kManagerApplyFailed,
    kManagerApplyFailure,
    kManagerApplyRejected,
    kManagerApplyStatusInvalid,
    kManagerApplySubmissionUncertain,
    kManagerApplyUnavailable,
    kManagerApplyUnknownEffect,
    kManagerCandidateIntentInvalid,
    kManagerCommandInvalid,
    kManagerCommandOversized,
    kManagerCommandRejected,
    kManagerCommandResponseIdentityMismatch,
    kManagerCommandResponseInvalid,
    kManagerCommandResponseOversized,
    kManagerCommandTransportFailure,
    kManagerCommandUnavailable,
    kManagerConnectionLost,
    kManagerLivenessNotCurrent,
    kManagerLivenessObservationInvalid,
    kManagerLivenessPacketRefused,
    kManagerLivenessReceiverForeign,
    kManagerLivenessReconciliationSuperseded,
    kManagerLivenessRequiredSetInvalid,
    kManagerLivenessSetNotConfigured,
    kManagerLivenessStatusNotStrict,
    kManagerPlannedStopOverrun,
    kManagerProjectionUnavailable,
    kManagerRunFolderHoldsPreviousRun,
    kManagerRuntimeUnavailable,
    kManagerSceneRuntimeRequestInvalid,
    kManagerSceneRuntimeResponseIdentityMismatch,
    kManagerSceneRuntimeResponseInvalid,
    kManagerSceneRuntimeUnavailable,
    kManagerSourceAbsent,
    kManagerSourceInvalid,
    kManagerSourceUnavailable,
    kManagerStateMarkerIntegrityError,
    kManagerStatusSectionOversized,
    kManagerStatusStreamInvalid,
    kManagerStatusSubscribersFull,
    kManagerStatusUnavailable,
    kManagerUnavailable,
    kManifestOfferLimitExceeded,
    kManifestSetContentNotCanonical,
    kManifestSetDigestMismatch,
    kManifestSetEncodingFailed,
    kManifestSetNotLocallyValid,
    kManifestSetOffersNotLocallyValid,
    kManualHandoverCaptureUnavailable,
    kManualHandoverClaimConflict,
    kManualHandoverCleanupIncomplete,
    kManualHandoverContextInvalid,
    kManualHandoverEvidenceInvalid,
    kManualHandoverIntentInvalid,
    kManualHandoverParentNotCurrent,
    kManualHandoverProducerNotHeld,
    kManualHandoverProgramHalted,
    kManualHandoverQueryUnavailable,
    kManualHandoverRequired,
    kManualHandoverScopeStale,
    kManualHandoverStopUnsettled,
    kManualHandoverTargetUnresolved,
    kManualMoveDiskCannotKeepRecords,
    kManualOfferValidatorRequired,
    kManualOperationClaimRequiresExecute,
    kManualOperationClaimStale,
    kManualOperationInProgress,
    kManualOperationNotCleanTerminal,
    kManualOperationScopeStale,
    kManualOperationSettlementNotProven,
    kManualRecoveryFailure,
    kMeasuredControlPathMissing,
    kMeasuredFreshnessBudgetRequired,
    kMeasuredGeometryCoordinatesMissing,
    kMeasuredKernelMissing,
    kMeasuredLaneSourceUnqualified,
    kMeasuredPreparedScopeMismatch,
    kMeasuredPreparedSourcesMissing,
    kMeasuredPreparerMissing,
    kMeasuredSourceAssociationChanged,
    kMeasuredSourceCoordinateMappingInvalid,
    kMeasuredSourceDescriptorInvalid,
    kMeasuredSourceIdentityMismatch,
    kMeasuredSourceMissing,
    kMeasuredSourcePreparationFailed,
    kMeasuredSourceReadFailed,
    kMeasuredSourceRouteIdentityMismatch,
    kMeasuredSourceUnavailable,
    kMeasuredSourceViewGeometryMismatch,
    kMeasuredSourceViewInvalid,
    kMeasuredStateCandidateOwnerMismatch,
    kMeasuredStateLaneUnavailable,
    kMeasuredStateLaneUnqualified,
    kMeasuredStateOwnerMismatch,
    kMeasuredStatePhysicalSourceMismatch,
    kMeshDepthVertexCapReached,
    kMeshNotClosed,
    kMismatchedExecutionId,
    kMissingCollisionWorldSnapshotPublisher,
    kMissingCommandCursor,
    kMissingContactReleaseClearance,
    kMissingEntity,
    kMissingErrorOnFailed,
    kMissingErrorOnIntervention,
    kMissingGraspContactClearance,
    kMissingJointDecelerationLimit,
    kMissingPerJointLimit,
    kMissingPerJointMaxDeceleration,
    kMissingReference,
    kMissingRuntimeCollisionQueryEngine,
    kMissingSignedClearance,
    kMissingValue,
    kMockOutputAliasInvalid,
    kMockOutputConfigurationInvalid,
    kMockOutputGenerationMismatch,
    kMockResetJtcActivationUnobserved,
    kMockResetPhaseFailed,
    kMockResetPositionCancelled,
    kMockResetPositionPending,
    kMockResetPositionUnavailable,
    kMockResetPublishUnknown,
    kMockResetRotationUnknown,
    kMockResetStepTimeout,
    kMockResetSuccessorMismatch,
    kMockResetSwitchUnknown,
    kMockResetTargetBindingInvalid,
    kMockResetWriterActivationUnobserved,
    kMockResetWriterEndpointUnavailable,
    kMockRunPauseUnknown,
    kMockSimulationEnded,
    kMockSimulationIncomplete,
    kMockSimulationInvalid,
    kMockSimulationNodeMismatch,
    kMockSimulationNodeUnknown,
    kMockSimulationRefused,
    kMockSimulationResumeNotApplied,
    kMockSimulationRunContextRequired,
    kMockSimulationScopeStale,
    kMockSimulationStale,
    kMockSimulationStartFailed,
    kMockSimulationUnsupported,
    kModelAssetPayloadInvalid,
    kModelAuditCommitFailed,
    kModelAuditIdentityConflict,
    kModelAuditIdentityMissing,
    kModelAuditOutcomeInvalid,
    kModelAuditRecordInvalid,
    kModelBindingsInvalid,
    kModelConfidenceBelowThreshold,
    kModelContractUnavailable,
    kModelNodeUnavailable,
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
    kMotionControlledStopContractInvalid,
    kMotionControlledStopDecelerationInvalid,
    kMotionControlledStopDurationInvalid,
    kMotionControlledStopJerkActivationRequired,
    kMotionControlledStopJerkLimitInvalid,
    kMotionControlledStopJointProjectionInvalid,
    kMotionControlledStopJointProjectionMismatch,
    kMotionControlledStopMaxStopTimeInvalid,
    kMotionControlledStopModeInvalid,
    kMotionControlledStopNaturalCompletionInvalid,
    kMotionControlledStopParametersInvalid,
    kMotionControlledStopProfileIdInvalid,
    kMotionControlledStopProfileInvalid,
    kMotionControlledStopProfileMissing,
    kMotionControlledStopProjectionInvalid,
    kMotionControlledStopResourceBindingInvalid,
    kMotionControlledStopResourceLimitInvalid,
    kMotionControlledStopResourceScopeInvalid,
    kMotionControlledStopSettleLimitInvalid,
    kMotionControlledStopSubstitutionInvalid,
    kMotionDynamicsLimitInvalid,
    kMotionDynamicsSourceJointUnresolved,
    kMotionEndpointNotMounted,
    kMotionFrameRoleUnresolved,
    kMotionGroupStopFailed,
    kMotionIdentityEmpty,
    kMotionInterruptActionNotAdmitted,
    kMotionInterruptArmFailed,
    kMotionInterruptBackendConfirmationRequired,
    kMotionInterruptBackendStopFailed,
    kMotionInterruptContainingStageUnproven,
    kMotionInterruptMaskNotAdmitted,
    kMotionInterruptModeNotAdmitted,
    kMotionInterruptOperationRetained,
    kMotionInterruptPolicyNotAdmitted,
    kMotionInterruptResultInvalid,
    kMotionInterruptResultMissing,
    kMotionInterruptScopeInvalid,
    kMotionInterruptScopeNotAdmitted,
    kMotionInterruptSignalTrip,
    kMotionInterruptSourceActiveAtArm,
    kMotionInterruptStopDecelerationCoverageMismatch,
    kMotionInterruptStopDecelerationLimitInvalid,
    kMotionInterruptStopDefaultCoverageMismatch,
    kMotionInterruptStopDefaultLimitInvalid,
    kMotionInterruptStopFailed,
    kMotionInterruptStopProfileDiagnosticsInvalid,
    kMotionInterruptStopProfileIdInvalid,
    kMotionInterruptStopProfileInvalid,
    kMotionInterruptStopProfileResourceScopeInvalid,
    kMotionInterruptStopResourceBindingInvalid,
    kMotionInterruptStopResponseNotAdmitted,
    kMotionInterruptStopSettleOverrideInvalid,
    kMotionInterruptStopSettleOverrideUnknownJoint,
    kMotionInterruptStopStateInvalid,
    kMotionModelGroupCardinalityInvalid,
    kMotionNestedValueInvalid,
    kMotionNoSignalTripMappedFailure,
    kMotionNodeUnavailable,
    kMotionPathPreviewUnavailable,
    kMotionPayloadFieldsInvalid,
    kMotionPayloadInvalid,
    kMotionPayloadJoinInvalid,
    kMotionPlannerCapabilityUnregistered,
    kMotionPlannerCapabilityUnresolved,
    kMotionPlannerRuntimeJoinInvalid,
    kMotionPlanningEvidenceJoinInvalid,
    kMotionPreempted,
    kMotionPreviewBindingChanged,
    kMotionPreviewCancelled,
    kMotionPreviewEngineChanged,
    kMotionPreviewEngineUnavailable,
    kMotionPreviewException,
    kMotionPreviewIdExhausted,
    kMotionPreviewOperationBusy,
    kMotionPreviewParticipantNotIdle,
    kMotionPreviewParticipantPolicyChanged,
    kMotionPreviewPayloadNotMotion,
    kMotionPreviewPlanningTimeoutInvalid,
    kMotionPreviewProjectionInvalid,
    kMotionPreviewProjectionUnavailable,
    kMotionPreviewReferenceContextInvalid,
    kMotionPreviewReferenceInvalid,
    kMotionPreviewReferenceParticipantNotIdle,
    kMotionPreviewReferenceProjectionInvalid,
    kMotionPreviewReferenceResolverUnavailable,
    kMotionPreviewReferenceStartStateChanged,
    kMotionPreviewSceneRevisionMismatch,
    kMotionPreviewTargetNotResolved,
    kMotionReferenceInvalid,
    kMotionReplacementAdoptionProofIncomplete,
    kMotionReplacementAlreadyPending,
    kMotionReplacementBudgetUnrepresentable,
    kMotionReplacementCancelled,
    kMotionReplacementCommitMissing,
    kMotionReplacementCommitted,
    kMotionReplacementComputationRetiring,
    kMotionReplacementComputationStartFailed,
    kMotionReplacementConnectorBoundaryInvalid,
    kMotionReplacementContextInvalid,
    kMotionReplacementCursorUnavailable,
    kMotionReplacementDeliveryJoinFailed,
    kMotionReplacementDeliveryLeadExpired,
    kMotionReplacementEffectUncertain,
    kMotionReplacementFutureLeadUnavailable,
    kMotionReplacementGoalCapacity,
    kMotionReplacementGoalConflict,
    kMotionReplacementInFlight,
    kMotionReplacementJoinOriginExpired,
    kMotionReplacementMembershipChanged,
    kMotionReplacementMonitorContextChanged,
    kMotionReplacementNotReady,
    kMotionReplacementPayloadInvalid,
    kMotionReplacementPlanningBudgetExpired,
    kMotionReplacementPreparationBudgetExpired,
    kMotionReplacementPreparationDeadlineExpired,
    kMotionReplacementPreparationException,
    kMotionReplacementPreparedContextMissing,
    kMotionReplacementProjectionMismatch,
    kMotionReplacementRecognitionWindowInvalid,
    kMotionReplacementRuntimeProtectionStale,
    kMotionReplacementScaleAuthorityStale,
    kMotionReplacementScaleHoldBudgetExpired,
    kMotionReplacementScaleHoldFactorInvalid,
    kMotionReplacementScaleHoldOwnerChanged,
    kMotionReplacementScaleHoldPinRefused,
    kMotionReplacementScaleHoldSourceStale,
    kMotionReplacementScaleHoldUnconfirmed,
    kMotionReplacementScaleOrSourceUnqualified,
    kMotionReplacementScaleUnqualified,
    kMotionReplacementScopeMismatch,
    kMotionReplacementSendThrew,
    kMotionReplacementSourceChanged,
    kMotionReplacementSourceHazardAuthority,
    kMotionReplacementSourceMissing,
    kMotionReplacementSourceSampleInvalid,
    kMotionReplacementSourceSampleMismatch,
    kMotionReplacementSourceStale,
    kMotionReplacementSourceUnavailable,
    kMotionReplacementStale,
    kMotionReplacementStopFenced,
    kMotionReplacementStopRevoked,
    kMotionReplacementTargetNotResolved,
    kMotionReplacementTimeoutInvalid,
    kMotionReplacementTrajectoryInvalid,
    kMotionResourceProjectionNotAllAngular,
    kMotionRuntimeBindingIncomplete,
    kMotionRuntimeObjectBindingInvalid,
    kMotionScopedNodeUnavailable,
    kMotionSignalTripMappedFailure,
    kMotionSpeedProfileInvalid,
    kMotionSuperseded,
    kMotionTagInvalid,
    kMotionTakeoverAuthorityMissing,
    kMotionTakeoverCandidateStale,
    kMotionTakeoverCleanupUnsettled,
    kMotionTakeoverCloseIdentityMismatch,
    kMotionTakeoverCommitCapacity,
    kMotionTakeoverFallbackContextMissing,
    kMotionTakeoverFallbackPreparationFailed,
    kMotionTakeoverFallbackPreparationUnavailable,
    kMotionTakeoverFallbackPrepareException,
    kMotionTakeoverGoalIdentityMismatch,
    kMotionTakeoverNotCommitted,
    kMotionTakeoverObservationStale,
    kMotionTakeoverOwnerMissing,
    kMotionTakeoverOwnerStale,
    kMotionTakeoverPreparationFailed,
    kMotionTakeoverPreparationOwnerLost,
    kMotionTakeoverPreparationStale,
    kMotionTakeoverPrepareException,
    kMotionTakeoverSourceNotSettled,
    kMotionTakeoverSourceStale,
    kMotionTakeoverStopSelectionInvalid,
    kMotionTakeoverStopSelectionStale,
    kMotionTargetUnavailable,
    kMotionTcpEndpointInvalid,
    kMotionTimeoutInvalid,
    kMotionToleranceInvalid,
    kMotionTraceFileInvalid,
    kMotionTraceFileUnavailable,
    kMotionTraceStoreBusy,
    kMotionTraceStoreFull,
    kMotionTraceStoreUnavailable,
    kMotionTransactionOwnerUnavailable,
    kMotionValueAboveProgramLimit,
    kMountPrimaryToolRequired,
    kMovingReplacementInputInvalid,
    kMovingReplacementMetricsJoinInvalid,
    kMovingReplacementMetricsRequired,
    kMovingReplacementPieceFidelityForbidden,
    kMovingReplacementPrefixPvaRequired,
    kMovingReplacementRuntimeBoundsRequired,
    kMovingReplacementSourceLimitsInvalid,
    kMovingReplacementSourcePrefixMismatch,
    kMovingReplacementStartAuthorityMismatch,
    kMovingReplacementValidationContextMismatch,
    kNamedTargetResolutionUnavailable,
    kNativeCandidateAdapterFailure,
    kNativeCandidateBindingInvalid,
    kNativeCandidateGroupMismatch,
    kNativeCandidateRequestBindingMismatch,
    kNativeCandidateRequestNumericInvalid,
    kNativeCandidateSceneFrameClockFailed,
    kNativeCandidateSceneFrameLeaseUnavailable,
    kNativeCandidateSceneFrameReceiptInvalid,
    kNativeCandidateStartStateBindingMismatch,
    kNativeCellRegistrationInvalid,
    kNativeCellStopSourceCoverageMissing,
    kNativeCellStopSourceEvidenceMissing,
    kNativeCellStopSourceOwnerMismatch,
    kNativeCellStopSourceRegistrationNotUnique,
    kNativeCellStopSourcesMissing,
    kNativeCollisionPolicyProjectionUnavailable,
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
    kNativeIkParticipantBindingMismatch,
    kNativeIkProjectionBindingMismatch,
    kNativeIkRequestInvalid,
    kNativeIkResultInvalid,
    kNativeIkSeedBindingMismatch,
    kNativeIkTimeoutInvalid,
    kNativeIkTransportFailure,
    kNativeIkWorkerProtocolFailure,
    kNativeIkWorkerUnavailable,
    kNativeInfrastructureConfigurationChanged,
    kNativeJointGoalBindingMismatch,
    kNativeModelDynamicsLimitsUnavailable,
    kNativeModelRefreshControllerModelChanged,
    kNativeModelRefreshFenceChanged,
    kNativeModelRefreshFenceNotHeld,
    kNativeModelRefreshIncomplete,
    kNativeModelRefreshMotionNotIdle,
    kNativeModelRefreshReadbackMismatch,
    kNativeMotionTypeUnsupported,
    kNativeMovingCartesianBlendProofUnavailable,
    kNativeMovingConnectorUnqualified,
    kNativeMovingIncomingLimitsViolated,
    kNativeMovingPositionBoundsUnqualified,
    kNativeMovingSourceInvalid,
    kNativeMovingSourceLimitsViolated,
    kNativeOrphanReconciliationKernelMissing,
    kNativeOrphanReconciliationOwnerMissing,
    kNativeParticipantRejoinBindingRouteMissing,
    kNativeParticipantRejoinCellBoundExceeded,
    kNativeParticipantRejoinComponentDuplicated,
    kNativeParticipantRejoinFenceChanged,
    kNativeParticipantRejoinFenceOrOwnerInvalid,
    kNativeParticipantRejoinOwnerInvalid,
    kNativeParticipantRejoinPhysicalRegistrationMissing,
    kNativeParticipantRejoinPredecessorRootAmbiguous,
    kNativeParticipantRejoinRegistrationCountMismatch,
    kNativeParticipantRejoinRegistrationMissing,
    kNativeParticipantRejoinResolverAggregateFailed,
    kNativeParticipantRejoinResolverFactoryFailed,
    kNativeParticipantRejoinResolverMissing,
    kNativeParticipantRejoinResourceOverlap,
    kNativeParticipantRejoinSharedDomainUnsupported,
    kNativeParticipantRejoinStableObserverMismatch,
    kNativeParticipantRejoinStopPolicyMismatch,
    kNativeParticipantRejoinTimeOwnerMismatch,
    kNativePlannerConcurrentRequestRejected,
    kNativePlannerModelReplacementBusy,
    kNativePlannerModelReplacementInvalid,
    kNativePlannerModelReplacementUnavailable,
    kNativePlannerParticipantBindingMismatch,
    kNativePlannerProductRebindInvalid,
    kNativePlannerProductRebindStalePredecessor,
    kNativePlannerProjectionBindingMismatch,
    kNativePlannerProjectionInventoryInvalid,
    kNativePlannerProjectionNotSelected,
    kNativePlannerProjectionSelectionBusy,
    kNativePlannerProjectionSelectionFailed,
    kNativePlannerProjectionSelectionUnavailable,
    kNativePlannerResultInvalid,
    kNativePlannerRuntimeIdentityIncomplete,
    kNativePlannerSettingsReplacementBusy,
    kNativePlannerStartStateBindingMismatch,
    kNativePlannerTransportFailure,
    kNativePlannerWorkerProtocolFailure,
    kNativePlannerWorkerUnavailable,
    kNativeProcessAdapterContractChanged,
    kNativeProductContractChanged,
    kNativeProductIdentityChanged,
    kNativeProductResealAliasIdentityChanged,
    kNativeProductResealBindingSetAmbiguous,
    kNativeProductResealFenceChanged,
    kNativeProductResealFenceNotHeld,
    kNativeProductResealMotionNotIdle,
    kNativeProductResealPhysicalIdentityChanged,
    kNativeProductResealRegistrationIdentityChanged,
    kNativeProductResealRegistrationOwnerMismatch,
    kNativeProductResealRegistrationSetIncomplete,
    kNativeProductResealRegistrationSetMismatch,
    kNativeProductResealRollbackFailed,
    kNativeProjectionActiveFrameResolverInvalid,
    kNativeProjectionActiveFrameResolverStale,
    kNativeProjectionBootstrapRebuildUnacknowledged,
    kNativeProjectionBootstrapStatusUncertain,
    kNativeProjectionClockFailed,
    kNativeProjectionClockInvalid,
    kNativeProjectionCollisionWorldBuildFailed,
    kNativeProjectionConfigurationInvalid,
    kNativeProjectionConstructionFailed,
    kNativeProjectionGenerationExhausted,
    kNativeProjectionInitialPublicationFailed,
    kNativeProjectionInitialSceneMismatch,
    kNativeProjectionInitializationFailed,
    kNativeProjectionInitializationUncertain,
    kNativeProjectionLeaseCapacityExhausted,
    kNativeProjectionLeaseClockFailed,
    kNativeProjectionLeaseClockInvalid,
    kNativeProjectionLeaseConflict,
    kNativeProjectionLeaseUnavailable,
    kNativeProjectionMaintenanceClockInvalid,
    kNativeProjectionMaintenanceConflict,
    kNativeProjectionMaintenanceEffectUncertain,
    kNativeProjectionMaintenancePublicationUncertain,
    kNativeProjectionMaintenanceStale,
    kNativeProjectionMaintenanceUnavailable,
    kNativeProjectionPredecessorUnavailable,
    kNativeProjectionPublisherIncarnationExhausted,
    kNativeProjectionPublisherUnavailable,
    kNativeProjectionRebuildAborted,
    kNativeProjectionRebuildCounterExhausted,
    kNativeProjectionRebuildFailed,
    kNativeProjectionRebuildMismatch,
    kNativeProjectionRebuildNotRequired,
    kNativeProjectionRebuildWorkerFailed,
    kNativeProjectionRequestFailed,
    kNativeProjectionResolutionFailed,
    kNativeProjectionResolvedDeltaMismatch,
    kNativeProjectionRpcBoundExceeded,
    kNativeProjectionSequenceExhausted,
    kNativeProjectionTransactionConflict,
    kNativeProjectionTransactionInvalid,
    kNativePublicationFailed,
    kNativeRrtFailed,
    kNativeSceneCandidateClockFailed,
    kNativeSceneCandidatePolicyMismatch,
    kNativeSceneCandidatePredecessorUnavailable,
    kNativeSceneCandidateProjectionFailed,
    kNativeSceneCandidateRevisionOwnerUnavailable,
    kNativeSceneCandidateRevisionReservationFailed,
    kNativeSceneFrameClockFailed,
    kNativeSceneFrameLeaseUnavailable,
    kNativeSceneFrameReceiptInvalid,
    kNativeStartFailed,
    kNativeStartStateCollision,
    kNativeTimeParameterizationFailed,
    kNativeTrajectorySampleInvalid,
    kNativeTrajectoryShapeInvalid,
    kNativeWorkerFailure,
    kNaturalCompletionResultInvalid,
    kNegativeRemainderOperand,
    kNestingTooDeep,
    kNewActiveContactAfterClearStart,
    kNoEffect,
    kNoFeasibleCandidate,
    kNoFreshCapture,
    kNoFutureSamples,
    kNoRecoveryActive,
    kNodeEnvironmentProjectionInvalid,
    kNodeEnvironmentProjectionUnavailable,
    kNodeInputUnavailable,
    kNodeMotionPreviewUnsupported,
    kNodeRequestInterrupted,
    kNodeTimingUnsupported,
    kNonFiniteCommandCursor,
    kNonFiniteResult,
    kNoncollisionValidationCancelled,
    kObjectAlreadyExists,
    kObjectNotFound,
    kObjectRequired,
    kObservationChannelMissing,
    kObservationExpiredBeforeDelivery,
    kObservationFields,
    kObservationIncomplete,
    kObservationMetadataInvalid,
    kObservationNotFresh,
    kObservationPublishFailed,
    kObservationStale,
    kObserveRenderUnavailable,
    kObservedAngularStateIdentityInvalid,
    kObservedAngularStateShapeMismatch,
    kObservedMoveConfigurationChanged,
    kObservedMoveFrameMismatch,
    kObservedMoveNodeUnsupported,
    kObservedMoveRoleMissing,
    kObservedMoveTargetUnavailable,
    kObservedMoveTargetUnbound,
    kObservedMoveUnavailable,
    kObservedPositionNotFinite,
    kObservedPositionSizeMismatch,
    kObservedSceneObjectIneligible,
    kObservedSceneShapeUnsupported,
    kObservedSceneUnavailable,
    kObservedStateAuthorityInvalidated,
    kObservedStateAuthorityMismatch,
    kObservedStateAuthorityNotMeasured,
    kObservedStateContextNotCurrentAtEvaluationTime,
    kObservedStateControlPathMissing,
    kObservedStateEvaluationTimeInvalid,
    kObservedStateIncomplete,
    kObservedStateMissingJoint,
    kObservedStateMissingOrStale,
    kObservedStateNotAtRest,
    kObservedStateNotFinite,
    kObservedStateNotPublished,
    kObservedStatePublicationBindingMismatch,
    kObservedStateQueryContextMismatch,
    kObservedStateRouteContextBusy,
    kObservedStateRouteRebindCapacityUnavailable,
    kObservedStateRouteRebindIdentityMismatch,
    kObservedStateRouteRebindNotPermitted,
    kObservedStateRouteRebindPublishFailed,
    kObservedStateRouteRebindSourceNotCurrent,
    kObservedStateRouteRebindSourceUnavailable,
    kObservedStateSizeMismatch,
    kObservedStateStale,
    kObservedStateUnavailable,
    kObservedStateUnavailableAtEvaluationTime,
    kObservedVelocityNotFinite,
    kOfferContentNotCanonical,
    kOfferDigestMismatch,
    kOfferEncodingFailed,
    kOfferNotLocallyValid,
    kOperationAcknowledgementStateChanged,
    kOperationActionSpanInvalid,
    kOperationActionSpanRunMismatch,
    kOperationAdmissionCapacityUnavailable,
    kOperationAdmissionOutcomeUnknown,
    kOperationAttributionInvalid,
    kOperationCancelledPreDispatch,
    kOperationCapacityFull,
    kOperationCloseCleanupFailed,
    kOperationCommitGuardMissing,
    kOperationControlAdmissionPending,
    kOperationControlAttributionInvalid,
    kOperationControlBusy,
    kOperationControlEffectHandoffFailed,
    kOperationControlEffectThrew,
    kOperationControlIncrementalUpdateFailed,
    kOperationControlPartialResourceOwnership,
    kOperationControlReasonInvalid,
    kOperationControlReconfigurationBusy,
    kOperationControlReconfigurationFailed,
    kOperationControlReconfigurationInProgress,
    kOperationControlRequestContextInvalid,
    kOperationControlRequestInvalid,
    kOperationControlResourceMissing,
    kOperationControlResourceOwnerMismatch,
    kOperationControlScopeInvalid,
    kOperationControlSettlementKindInvalid,
    kOperationControlSettlementMissing,
    kOperationControlStateInvalid,
    kOperationControlTargetInvalid,
    kOperationEffectInFlight,
    kOperationExecutionScopeInvalid,
    kOperationFailed,
    kOperationIdConflict,
    kOperationIdEmpty,
    kOperationIdExhausted,
    kOperationIdInvalid,
    kOperationIdentityEmpty,
    kOperationInterrupted,
    kOperationInterventionRequired,
    kOperationJournalBusy,
    kOperationJournalClockFailure,
    kOperationJournalClosed,
    kOperationJournalConfigurationInvalid,
    kOperationJournalCorrupt,
    kOperationJournalEventQueryInvalid,
    kOperationJournalException,
    kOperationJournalFailure,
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
    kOperationParticipantCountInvalid,
    kOperationParticipantIdentityEmpty,
    kOperationParticipantIndexInvalid,
    kOperationParticipantStateMissing,
    kOperationRecoveryBusy,
    kOperationRecoveryInvalid,
    kOperationRecoveryOutcomeUnresolved,
    kOperationRecoveryStale,
    kOperationRecoveryUnavailable,
    kOperationResetFailed,
    kOperationResetSubordinateIdentityInvalid,
    kOperationResourceGenerationExhausted,
    kOperationResourceGenerationStale,
    kOperationRevisionExhausted,
    kOperationRevisionInvalid,
    kOperationSceneRevisionInvalid,
    kOperationSettlementFaultPersistenceThrew,
    kOperationStopped,
    kOperatorAlarmAcknowledgeAllConfirmationRequired,
    kOperatorAlarmAcknowledgeAllDuplicateMember,
    kOperatorAlarmAcknowledgeAllMembersInvalid,
    kOperatorAlarmAcknowledgementConfirmationRequired,
    kOperatorAlarmAcknowledgementReasonRequired,
    kOperatorAlarmActivationStale,
    kOperatorAlarmAttentionCellMismatch,
    kOperatorAlarmAttentionConflict,
    kOperatorAlarmAttentionGenerationConflict,
    kOperatorAlarmAttentionGenerationStale,
    kOperatorAlarmAttentionHostMismatch,
    kOperatorAlarmAttentionIdentityInvalid,
    kOperatorAlarmAttentionMemberInvalid,
    kOperatorAlarmAttentionMembershipOversized,
    kOperatorAlarmAttentionMembershipUnsorted,
    kOperatorAlarmAttentionStale,
    kOperatorAlarmAttentionSubjectInvalid,
    kOperatorAlarmAttentionSubjectOversized,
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
    kOrderedContactSummarySequenceMismatch,
    kOrderedContactSummaryStateMismatch,
    kOrdinaryMotionJerkDisabled,
    kOrdinaryMotionJerkLimitExceeded,
    kOrdinaryMotionJerkLimitInvalid,
    kOrdinaryMotionJerkPolicyInvalid,
    kOrdinaryMotionJerkSettingsInvalid,
    kOrdinaryStopPlanIdentityMismatch,
    kOrdinaryStopPlanInvalid,
    kOrdinaryStopPlanMakeFailed,
    kOrdinaryStopPlanMissing,
    kOrdinaryStopPlanPurposeInvalid,
    kOriginalChildParentHeadOrCandidateMismatch,
    kOriginalOwnerGenerationSelectionMismatch,
    kOriginalOwnerStatusMismatch,
    kOriginalParentCandidateOrEpochMismatch,
    kOwnerAcknowledgementFailed,
    kOwnerAssessmentUnavailable,
    kOwnerCancellationFailed,
    kOwnerClosing,
    kOwnerEstopActive,
    kOwnerNotPrepared,
    kOwnerNotReady,
    kOwnerOutputRejected,
    kOwnerProjectionInvalid,
    kOwnerRebindStageInvalid,
    kOwnerRebuildAssessmentUnavailable,
    kOwnerRebuildTakeoverCleanupUnresolved,
    kOwnerRecoveryAssessmentInvalid,
    kOwnerRequestFailed,
    kOwnerResponseRejected,
    kOwnerResultInvalid,
    kOwnerShutdownTimeoutChanged,
    kOwnerShutdownTimeoutInvalid,
    kOwnerStopIdentityMissing,
    kOwnerTaskIdentityChanged,
    kOwnerUnavailable,
    kPackageAggregateMismatch,
    kPackageAggregateUnavailable,
    kPacketRefused,
    kParametricToolExportFormatUnsupported,
    kParametricToolInvalid,
    kParametricToolKindUnsupported,
    kParametricToolMeshUnavailable,
    kParametricToolSweptSpaceUnsupported,
    kParentCycleInterventionUnsettled,
    kParticipantApiVersionInvalid,
    kParticipantEngineBusy,
    kParticipantFieldsInvalid,
    kParticipantIdInvalid,
    kParticipantStopBasePlanUnverified,
    kParticipantStopCapabilityProviderJoinInvalid,
    kParticipantStopCascadeExhausted,
    kParticipantStopContainmentResultMissing,
    kParticipantStopControlPathMissing,
    kParticipantStopExecutionPortMissing,
    kParticipantStopPlanJoinInvalid,
    kParticipantStopPlanUnverified,
    kParticipantStopRemainingBudgetInvalid,
    kParticipantStopRuntimeJoinInvalid,
    kParticipantStopScopePolicyDigestMismatch,
    kParticipantStopScopePolicyProjectionInvalid,
    kParticipantStopSettlementAuthorityMissing,
    kParticipantStopSettlementFailed,
    kParticipantStopSettlementMismatch,
    kParticipantStopSettlementThrew,
    kParticipantStopStageActualModeMissing,
    kParticipantStopStageDeadlineExpired,
    kParticipantStopStageExpandedScopeInvalid,
    kParticipantStopStageFailedEvidenceInvalid,
    kParticipantStopStageFailedResultInvalid,
    kParticipantStopStageIdentityInvalid,
    kParticipantStopStageInapplicableEvidenceInvalid,
    kParticipantStopStageMissingEvidenceInvalid,
    kParticipantStopStageNotDispatchedEvidenceInvalid,
    kParticipantStopStageNotDispatchedLiveEvidence,
    kParticipantStopStageNotDispatchedResultInvalid,
    kParticipantStopStageOrdinaryInapplicableEvidence,
    kParticipantStopStagePartialResultInvalid,
    kParticipantStopStageProviderBindingInvalid,
    kParticipantStopStageResultEvidenceInvalid,
    kParticipantStopStageResultEvidencePending,
    kParticipantStopStageResultModeInvalid,
    kParticipantStopStageResultModeNotDefined,
    kParticipantStopStageResultShapeInvalid,
    kParticipantStopStageResultSourceEpochInvalid,
    kParticipantStopStageSatisfiedEvidenceInvalid,
    kParticipantStopStageScopeInvalid,
    kParticipantStopStageScopeOmitsParticipantResource,
    kParticipantStopStageSelectionInvalid,
    kParticipantStopStageSubstitutionUnqualified,
    kParticipantStopStageSuccessResultInvalid,
    kParticipantStopStageSupersededResultInvalid,
    kParticipantStopStageTargetOrContainmentJoinInvalid,
    kParticipantStopStageUnneededSubstitutionProvenance,
    kPathDeviationProjectionFailed,
    kPathEmpty,
    kPathIndexInvalid,
    kPathNameInvalid,
    kPathRateLimitExceeded,
    kPathSyntaxInvalid,
    kPathTooDeep,
    kPathTooLong,
    kPayloadTagInvalid,
    kPeerClosed,
    kPendingReplacementHasNoControlledSource,
    kPendingReplacementNotSettled,
    kPenetrationIncreased,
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
    kPhysicalBindingDuplicate,
    kPhysicalBindingMapMissing,
    kPhysicalBindingScopeMismatch,
    kPhysicalControlPathMissing,
    kPhysicalCoordinateTransformMismatch,
    kPhysicalDirectCoordinateMismatch,
    kPhysicalGeometryBindingMissing,
    kPhysicalGeometryCoordinateMissing,
    kPhysicalGeometryResourceMismatch,
    kPhysicalModelCoordinateMissing,
    kPhysicalModelOccurrenceMismatch,
    kPhysicalParticipantsReadFailed,
    kPhysicalResourceCoverageMismatch,
    kPhysicalRetainedCoordinateMismatch,
    kPickCandidateCountExceeded,
    kPickCandidateGridAxisInvalid,
    kPickCandidateGridAxisReversed,
    kPickCandidateGridAxisUnbounded,
    kPickCandidateGridSizeOverflow,
    kPickCandidateIndexOutOfRange,
    kPickCandidateInputInvalid,
    kPickCandidateOrientationInvalid,
    kPickCandidatePlanningRequestInvalid,
    kPickCandidateSearchCancelled,
    kPickCarrierFrameUnresolved,
    kPickCarrierTouchRolesUnresolved,
    kPickExecutionPlanInvalid,
    kPickFrameResolutionReceiptInvalid,
    kPickOffsetReferenceInvalid,
    kPickOffsetReferenceResultIncomplete,
    kPickOffsetRuntimeObjectUnbound,
    kPickPlacePlanningOwnerUnavailable,
    kPickPlacePublicIntentInvalid,
    kPickPlaceRequestIdDuplicate,
    kPickPlanningCancelled,
    kPickPredecessorProjectionStale,
    kPickPublicPhaseContractInvalid,
    kPickSelectedObjectNotDetached,
    kPickTouchBodyBindingStale,
    kPlaceCarrierFrameUnresolved,
    kPlaceExecutionPlanInvalid,
    kPlacePlanningCancelled,
    kPlacePlanningRequestInvalid,
    kPlacePredecessorProjectionStale,
    kPlacePublicPhaseContractInvalid,
    kPlaceSelectedAttachmentMismatch,
    kPlaceSelectedAttachmentUnresolved,
    kPlaceSelectedCarrierFrameMismatch,
    kPlanPreviewUnavailable,
    kPlanRequestMemberCountInvalid,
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
    kPlannerCapabilityBindingInvalid,
    kPlannerOverrideInvalid,
    kPlannerProjectionBindingInvalid,
    kPlannerProjectionRetentionException,
    kPlannerProjectionRetentionFailed,
    kPlannerResultProjectionRevisionMismatch,
    kPlannerResultResourceProjectionMismatch,
    kPlanningAttemptIndexInvalid,
    kPlanningCancelledByInterrupt,
    kPlanningContractUnavailable,
    kPlanningFailed,
    kPlanningJobExists,
    kPlanningJobUnfinished,
    kPlanningJobUnknown,
    kPlanningPoolClosed,
    kPlanningSceneProjectionNotConverged,
    kPlanningSceneSynchronizationException,
    kPlanningSceneSynchronizationFailed,
    kPlanningSceneSynchronizationInvalid,
    kPlanningSceneSynchronizationRaced,
    kPlanningSceneSynchronizerTargetMissing,
    kPlanningStartStateUnavailable,
    kPlanningTimeout,
    kPneumaticCommandNotFinal,
    kPneumaticDeliveryNotConfirmed,
    kPneumaticDisplayBindingNotExact,
    kPneumaticDisplayHasMeasuredSource,
    kPneumaticDisplayResourceAliasesOtherTarget,
    kPneumaticIoPresetsCoincident,
    kPneumaticIoUnsupportedOnIsaac,
    kPneumaticNoneOwnerMismatch,
    kPneumaticRouteUnavailable,
    kPneumaticStopNotApplicable,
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
    kPolicyFields,
    kPortOccupied,
    kPoseFrameMismatch,
    kPoseMissing,
    kPoseObserverCellMismatch,
    kPoseSourceApplyFailed,
    kPoseSourceBindingDuplicate,
    kPoseSourceBindingIdInvalid,
    kPoseSourceBindingsEmpty,
    kPoseSourceConfigInvalid,
    kPoseSourceExited,
    kPoseSourceJointNamesDuplicate,
    kPoseSourceOwnerMismatch,
    kPositionKindInvalid,
    kPositiveAdmissionRequired,
    kPreDispatchFailureAfterRelease,
    kPredecessorBindingRevisionConflict,
    kPredecessorHandoverFailed,
    kPredecessorNativeHostAmbiguous,
    kPredecessorOrCandidateDomainsInvalid,
    kPredecessorSnapshotChanged,
    kPredecessorSnapshotInvalid,
    kPredecessorSnapshotMissing,
    kPrepareParticipantResultIdentityInvalid,
    kPrepareParticipantResultPresenceInvalid,
    kPrepareParticipantResultStateInvalid,
    kPreparedActivationMismatch,
    kPreparedActivationUnverified,
    kPreparedCancelTerminalFailed,
    kPreparedCancellationTargetMissing,
    kPreparedCartesianWaypointMilestonesMismatch,
    kPreparedCommandAlreadyDispatched,
    kPreparedCommandAuthorityMismatch,
    kPreparedCommandCancelledPreDispatch,
    kPreparedCommandDispatchException,
    kPreparedCommandDispatchMismatch,
    kPreparedCommandIdentityExhausted,
    kPreparedCommandIdentityMismatch,
    kPreparedCommandObservationIdentityMismatch,
    kPreparedCommandObservationInvalid,
    kPreparedCommandParticipantMissing,
    kPreparedCommandPrepareFailed,
    kPreparedCommandProductMismatch,
    kPreparedCommandSessionAllocationFailed,
    kPreparedCommandSessionBusy,
    kPreparedCommandSessionMissing,
    kPreparedContractConflict,
    kPreparedDispatchMembershipInvalid,
    kPreparedExecutionHandleMembershipMismatch,
    kPreparedExecutionHandleObserverMissing,
    kPreparedExecutionHandleRequestIdentityInvalid,
    kPreparedExecutionNotQuiescent,
    kPreparedExecutionStale,
    kPreparedFaultStopPlanEncodingInvalid,
    kPreparedGoalNotActive,
    kPreparedMotionAlreadyDispatched,
    kPreparedMotionAuthorityMismatch,
    kPreparedMotionCancelFailed,
    kPreparedMotionCancelThrew,
    kPreparedMotionCancelledBeforeDispatch,
    kPreparedMotionCancelledBeforePlanning,
    kPreparedMotionCancelledDuringCachedPlanValidation,
    kPreparedMotionCancelledDuringPlanning,
    kPreparedMotionCancelledDuringValidation,
    kPreparedMotionCancelledDuringValidationReplan,
    kPreparedMotionCancelledPreDispatch,
    kPreparedMotionCollisionRulesMismatch,
    kPreparedMotionControlPathMissing,
    kPreparedMotionCursorInvalid,
    kPreparedMotionDiagnosticsMissing,
    kPreparedMotionDispatchMismatch,
    kPreparedMotionDispatchOutcomeUnresolved,
    kPreparedMotionDispatchSourceInvalid,
    kPreparedMotionEndpointFrameMismatch,
    kPreparedMotionEvidenceIncomplete,
    kPreparedMotionEvidenceInvalid,
    kPreparedMotionExecutionIdMismatch,
    kPreparedMotionFaultStopPlanMismatch,
    kPreparedMotionInterruptActionMissing,
    kPreparedMotionInterruptStopPlanMissing,
    kPreparedMotionInterruptStopProfileInvalid,
    kPreparedMotionObservationIdentityMismatch,
    kPreparedMotionObservationInvalid,
    kPreparedMotionOrdinaryStopPlanMismatch,
    kPreparedMotionPrepareFailed,
    kPreparedMotionProductAllocationFailed,
    kPreparedMotionProductMismatch,
    kPreparedMotionProductMissing,
    kPreparedMotionSessionAllocationFailed,
    kPreparedMotionSessionMissing,
    kPreparedMotionWorkerExitedBeforeDispatch,
    kPreparedOperationParticipantInvalid,
    kPreparedOrdinaryStopPlanEncodingInvalid,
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
    kPreparedParticipantCancelThrew,
    kPreparedParticipantNotAdmitted,
    kPreparedParticipantReferentMismatch,
    kPreparedParticipantStopPlanDigestMismatch,
    kPreparedParticipantStopPlanInvalid,
    kPreparedParticipantStopPlanMismatch,
    kPreparedPlanRequestEncodingInvalid,
    kPreparedPlanningEvidenceEncodingInvalid,
    kPreparedPlanningValueInvalid,
    kPreparedReplacementConflict,
    kPreparedReplacementNotQuiescent,
    kPreparedReplacementStale,
    kPreparedRuntimeScaleBoundsMissing,
    kPreparedStartStateEncodingInvalid,
    kPreparedTrajectoryEncodingInvalid,
    kPreparedTrajectoryResourceScopeMismatch,
    kPreparedValidationEvidenceEncodingInvalid,
    kPreviewCapabilityCommandInvalid,
    kPreviewFailed,
    kPreviewPrimaryMotionInvalid,
    kPreviousPublicationHeadMismatch,
    kPrincipalIdMissing,
    kPrivateCollisionHandlesMustBeNull,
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
    kProgramArtifactOversized,
    kProgramArtifactOverwriteConfirmationRequired,
    kProgramArtifactParentNotFound,
    kProgramArtifactPathInvalid,
    kProgramArtifactPermissionDenied,
    kProgramArtifactReadFailed,
    kProgramArtifactRootsUnavailable,
    kProgramArtifactSerializationFailed,
    kProgramArtifactSuffixInvalid,
    kProgramArtifactTargetInvalid,
    kProgramArtifactValidationFailed,
    kProgramArtifactWriteFailed,
    kProgramBbAppliedProductStale,
    kProgramBbAppliedProgramUnbound,
    kProgramBbAppliedRecordUnavailable,
    kProgramBbApplyFenceHeld,
    kProgramBbBaselineRequired,
    kProgramBbBindingInvalid,
    kProgramBbContextConflict,
    kProgramBbContextInvalid,
    kProgramBbContextStale,
    kProgramBbCycleNotObserved,
    kProgramBbCycleStatusClosed,
    kProgramBbDuplicateKey,
    kProgramBbHandoffContextStale,
    kProgramBbInstallPredecessorStale,
    kProgramBbKeyDescriptorInvalid,
    kProgramBbKeyInvalid,
    kProgramBbKeyUnionMismatch,
    kProgramBbNamedApplyPending,
    kProgramBbOwnerNotCurrent,
    kProgramBbPreviousSnapshotInvalid,
    kProgramBbReceiptInvalid,
    kProgramBbRequiredKeyTypeMismatch,
    kProgramBbScopeStale,
    kProgramBbSequenceExhausted,
    kProgramBbSequenceGap,
    kProgramBbSequenceMismatch,
    kProgramBbSequenceStale,
    kProgramBbServiceMissing,
    kProgramBbServiceUnsupported,
    kProgramBbSourceBoundExceeded,
    kProgramBbSourceCollision,
    kProgramBbSourceNotInstalled,
    kProgramBbSourceUnavailable,
    kProgramBbUpdateRequired,
    kProgramBbValueBoundExceeded,
    kProgramBbkeyPublicationFailed,
    kProgramBbkeyPublicationUnavailable,
    kProgramCaptureBindingUnavailable,
    kProgramCaptureProductMismatch,
    kProgramCaptureResolutionFailed,
    kProgramCaptureSourceUnavailable,
    kProgramChildrenUnsettled,
    kProgramComponentBodyRoleAmbiguous,
    kProgramComponentBodyRoleMissing,
    kProgramComponentBodyRoleSpatiallyAmbiguous,
    kProgramControlIdentityInvalid,
    kProgramControlSourceUnavailable,
    kProgramControlStateSynchronizing,
    kProgramCycleAcceptedResetInvalid,
    kProgramCycleAcquireOutcomeUnknown,
    kProgramCycleAdmissionUnavailable,
    kProgramCycleDraftAppliedMismatch,
    kProgramCycleJournalInvalid,
    kProgramCycleJournalUnavailable,
    kProgramCycleOwnerUnknown,
    kProgramCycleProjectionInvalid,
    kProgramCycleProjectionUnavailable,
    kProgramCycleReconciliationRequired,
    kProgramCycleRecoveryRequired,
    kProgramCycleResetFailed,
    kProgramCycleResetPersistentKeysFailed,
    kProgramCycleResetPhaseInvalid,
    kProgramCycleResetPositionFailed,
    kProgramCycleResetPositionUnavailable,
    kProgramCycleResetRequired,
    kProgramCycleResetScenePreparationFailed,
    kProgramCycleResetStale,
    kProgramCycleResetStopFailed,
    kProgramCycleResetStopUnsettled,
    kProgramCycleResetting,
    kProgramCycleSettlementInvalid,
    kProgramCycleStateIdleAfterReset,
    kProgramCycleStateRecoveryRequired,
    kProgramCycleStateResetting,
    kProgramCycleStateRunning,
    kProgramCycleStateStarting,
    kProgramCycleStateTerminalAwaitingReset,
    kProgramCycleStatusIdentityInvalid,
    kProgramCycleStatusShapeInvalid,
    kProgramDiagnosticInvalid,
    kProgramEndEffectorTcpUnavailable,
    kProgramEngineInternalError,
    kProgramEngineSilent,
    kProgramExecutionCaptureBindingMismatch,
    kProgramExecutionCaptureEffectsInvalid,
    kProgramExecutionCaptureInvalid,
    kProgramExecutionCaptureLate,
    kProgramExecutionCaptureMismatch,
    kProgramExecutionCaptureMissing,
    kProgramExecutionCaptureNodesInvalid,
    kProgramExecutionCaptureRebound,
    kProgramExecutionCaptureSelectionsInvalid,
    kProgramExecutionCaptureStale,
    kProgramExecutionOwnerUnavailable,
    kProgramExecutionPolicyUnsupported,
    kProgramExecutionScopeCapacityExhausted,
    kProgramExecutionScopeDuplicate,
    kProgramExecutionScopeEffectMismatch,
    kProgramExecutionScopeMissing,
    kProgramExecutionScopeUnavailable,
    kProgramExecutionScopeUnknown,
    kProgramFormatUnsupported,
    kProgramFrameResolutionContextInvalid,
    kProgramFrameRoleAmbiguous,
    kProgramFrameRoleMissing,
    kProgramHaltReleaseStale,
    kProgramHaltResumeUnavailable,
    kProgramHaltTaskObservationPending,
    kProgramHaltTaskStateUnknown,
    kProgramInterventionPortUnavailable,
    kProgramInterventionRecordFailed,
    kProgramInterventionStateUnknown,
    kProgramManualResultForbidden,
    kProgramMotionBindingStale,
    kProgramMotionContinuationMismatch,
    kProgramMotionLimitConflict,
    kProgramMotionResumeIncomplete,
    kProgramMotionRunning,
    kProgramMotionStopInvalid,
    kProgramMotionStopOutcomeUnknown,
    kProgramNodeAvailabilityIncompatible,
    kProgramNodeAvailabilityStale,
    kProgramNodeClaimConflict,
    kProgramNodeCycleNotCurrent,
    kProgramNodeDependenciesNotCurrent,
    kProgramNodeEvidenceInvalid,
    kProgramNodeFailed,
    kProgramNodeInterrupted,
    kProgramNodeInvalid,
    kProgramNodeIoSourceUnavailable,
    kProgramNodeParentNotCurrent,
    kProgramNodePreviewAttemptStale,
    kProgramNodePreviewBusy,
    kProgramNodePreviewIdentityStale,
    kProgramNodePreviewInputInvalid,
    kProgramNodeStopFenceActive,
    kProgramNodeUnknown,
    kProgramNotExecutable,
    kProgramNotSelected,
    kProgramRecordsFrameInvalid,
    kProgramRecoveryOfferRevisionExhausted,
    kProgramRecoveryResolutionFailed,
    kProgramReferenceCaptureIdentityMismatch,
    kProgramReferenceCellFrameMismatch,
    kProgramReferenceCompiledFrameAmbiguous,
    kProgramReferenceContextCaptureUnavailable,
    kProgramReferenceContextInvalid,
    kProgramReferenceContextMismatch,
    kProgramReferenceFramePathAmbiguous,
    kProgramReferenceFramePathMissing,
    kProgramReferenceFrameViewInvalid,
    kProgramReferenceFrameViewMissing,
    kProgramReferenceRobotNotLocal,
    kProgramReferenceShapeInvalid,
    kProgramReferenceStartStateMismatch,
    kProgramReferenceStartStateShapeMismatch,
    kProgramReferenceStateCaptureConflict,
    kProgramReferenceTypeInvalid,
    kProgramReferenceValidationFailed,
    kProgramResetAcceptedIdentityMismatch,
    kProgramResetChildUnsettled,
    kProgramResetClaimContextInvalid,
    kProgramResetClaimNotExact,
    kProgramResetClaimShapeInvalid,
    kProgramResetEffectsNotSettled,
    kProgramResetNotCurrent,
    kProgramResetPositionAuthorizationInvalid,
    kProgramResetPositionCancelled,
    kProgramResetPositionTimeout,
    kProgramResetPositionUnavailable,
    kProgramResetResourcesNotSettled,
    kProgramResetSceneAuthorizationInvalid,
    kProgramResetSceneNotSelected,
    kProgramResetStatusMismatch,
    kProgramResetStatusNotCurrent,
    kProgramRevertNothingToRevert,
    kProgramRunAdmissionFailed,
    kProgramRunAdmissionInFlight,
    kProgramRunAdmissionInvariant,
    kProgramRunAlreadyActive,
    kProgramRunAppliedSelectionStale,
    kProgramRunBindingInvalid,
    kProgramRunCaptureInvalid,
    kProgramRunCleanupFailed,
    kProgramRunContextUnavailable,
    kProgramRunDraftAppliedMismatch,
    kProgramRunEndRequestAttributionInvalid,
    kProgramRunEndRequestContextInvalid,
    kProgramRunEndRunInvalid,
    kProgramRunHistoryFull,
    kProgramRunIdInvalid,
    kProgramRunIdentityMismatch,
    kProgramRunIndexRequestInvalid,
    kProgramRunNotFound,
    kProgramRunPathInvalid,
    kProgramRunRecoveryFenceUnavailable,
    kProgramRunRequestConflict,
    kProgramRunSchedulingFailed,
    kProgramRunScopeUnknown,
    kProgramRunStartedThenFailed,
    kProgramRunStateFailed,
    kProgramRunStateFinalizing,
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
    kProgramRunStopGenerationMismatch,
    kProgramRunTerminalObserverUnavailable,
    kProgramRunnerConfigurationInvalid,
    kProgramRunnerContactLossInvalid,
    kProgramRunnerContactLossStale,
    kProgramRunnerContactLost,
    kProgramRunnerHttpError,
    kProgramRunnerManagerLivenessUnavailable,
    kProgramRunnerRequestBodyOversized,
    kProgramRunnerResponseInvalid,
    kProgramRunnerResponseOversized,
    kProgramRunnerShutdownFailed,
    kProgramRunnerSimulationOwnerUnavailable,
    kProgramRunnerSocketUnavailable,
    kProgramRunnerUnavailable,
    kProgramRuntimeControlOutcomeUnknown,
    kProgramRuntimeControlRejected,
    kProgramRuntimeControlRevisionExhausted,
    kProgramRuntimeControlStale,
    kProgramRuntimeControlsInvalid,
    kProgramRuntimeControlsUnavailable,
    kProgramRuntimeFailed,
    kProgramRuntimeObjectMissing,
    kProgramRuntimeOwnerUnavailable,
    kProgramRuntimeRetryCountExhausted,
    kProgramRuntimeRetryForbiddenByPolicy,
    kProgramRuntimeRetryLimitReached,
    kProgramSceneAttachmentMismatch,
    kProgramSceneCarrierAmbiguous,
    kProgramSceneCarrierMissing,
    kProgramScenePreparationFailed,
    kProgramScenePreparationInvalid,
    kProgramSceneResourceCellMismatch,
    kProgramSceneResourceMissing,
    kProgramSelectedProductMismatch,
    kProgramSelectedProductsUnavailable,
    kProgramSelectedRecordInvalid,
    kProgramSelectionInvalid,
    kProgramSelectionManualOperationActive,
    kProgramSelectionNotReleasable,
    kProgramSelectionObservationUnavailable,
    kProgramSelectionOwnerMissing,
    kProgramSelectionRecoveryRequired,
    kProgramSelectionRevisionExhausted,
    kProgramSelectionRevisionStale,
    kProgramSelectionStale,
    kProgramSelectionUnknown,
    kProgramTerminalScopeNotSettled,
    kProgramTickWorkerFailed,
    kProgramTicksLate,
    kProgramTreeFailed,
    kProgramWorkspaceInvalid,
    kProgressCursorInvalid,
    kProgressCursorStale,
    kProgressGenerationMismatch,
    kProjectionBootstrapPrerequisiteMismatch,
    kProjectionRevisionInvalid,
    kProjectionStateUncertain,
    kPublicationParentMismatch,
    kPublicationSnapshotIdentityMismatch,
    kPublishedRuntimeCollisionSnapshotException,
    kQualifiedCandidateDomainMismatch,
    kQualifiedRuntimeProfiles,
    kQuinticPositionBoundsArithmeticOverflow,
    kQuinticPositionBoundsInputInvalid,
    kReadFailed,
    kReadinessSnapshotInvalid,
    kRealPneumaticIoNotWired,
    kRebindIngressFailed,
    kRebindInvalid,
    kRebindStaleOrChanged,
    kReceiverTimeInvalid,
    kRecognizedStopBodyOversized,
    kRecognizedStopIngressAttributionInvalid,
    kRecognizedStopIngressLabelInvalid,
    kRecognizedStopIngressReasonInvalid,
    kRecognizedStopIngressRouteInvalid,
    kRecognizedStopPayloadInvalid,
    kRecognizedStopStartNotCurrent,
    kReconciliationEvidenceInvalid,
    kReconciliationIdentityOrStateMismatch,
    kRecontactAfterRelease,
    kRecontactPenetrationExceedsPolicy,
    kRecoverableSubstitutionReasonInvalid,
    kRecoverableSubstitutionReasonWithoutModeChange,
    kRecoveryActionAccepted,
    kRecoveryActionRejected,
    kRecoveryAssessmentUnavailable,
    kRecoveryExpectedClaimInvalid,
    kRecoveryExpectedReleaseInvalid,
    kRecoveryExpectedReleaseNotExact,
    kRecoveryFootprintEntryInvalid,
    kRecoveryFootprintExceeded,
    kRecoveryFootprintInputInvalid,
    kRecoveryLatchMissing,
    kRecoveryLatchNotRetryable,
    kRecoveryNodeUnavailable,
    kRecoveryPortUnavailable,
    kRecoveryReceiptClaimInvalid,
    kRecoveryReceiptHeldClaimInvalid,
    kRecoveryReceiptHeldInventoryMismatch,
    kRecoveryReceiptInventoryInvalid,
    kRecoveryReceiptReleaseInvalid,
    kRecoveryReceiptReleaseNotExact,
    kRecoveryReceiptStatusShapeInvalid,
    kRecoveryRejected,
    kRecoveryUnavailable,
    kReferenceAmbiguous,
    kReferenceRequired,
    kReferenceResolverTargetMissing,
    kRefusedByPriority,
    kRegionFrameMismatch,
    kRejectedResultCannotBeConfirmed,
    kRejectedResultMissingError,
    kRelativeJointHasReference,
    kRelativeJointResultNotFinite,
    kRelativeJointStartStateDuplicateJoint,
    kRelativeJointStartStateIncomplete,
    kRelativeJointStartStateUnavailable,
    kRelativeJointStartStateUnitMismatch,
    kRelativeJointUnknownJoint,
    kRelativeMotionPreviewUnsupported,
    kRelativeMotionTypeUnsupported,
    kRelativeNamedTargetUnsupported,
    kRelativeReferenceContextUnavailable,
    kRelativeStartStateUnavailable,
    kRelativeTargetReferenceMissing,
    kReleaseHoldEnded,
    kReleaseIdentityInvalid,
    kReleasedPreparedProductMissing,
    kRemoteProtocolInvalid,
    kRequestIdConflict,
    kRequestKeyInvalid,
    kRequestKeyRequired,
    kRequestLedgerFull,
    kRequestResultCompacted,
    kRequestResultExpired,
    kRequestReuseConflict,
    kRequiredApiContractMissing,
    kRequiredCapabilityMissing,
    kRequiredMemberMissing,
    kRequiredSetFields,
    kRequiredSetRebindIdentityInvalid,
    kRequirementContentNotCanonical,
    kRequirementDigestMismatch,
    kRequirementEncodingFailed,
    kRequirementNotLocallyValid,
    kResetAfterCertifiedContainment,
    kResetFailed,
    kResetPositionAcknowledgmentTimeout,
    kResetPositionArmInactive,
    kResetPositionArmOwnerMissing,
    kResetPositionBindingUnsupported,
    kResetPositionCancelled,
    kResetPositionCommandPublicationFailed,
    kResetPositionControllerNotActive,
    kResetPositionControllerUnavailable,
    kResetPositionDeploymentChanged,
    kResetPositionDeploymentUnavailable,
    kResetPositionDiskCannotKeepRecords,
    kResetPositionEffectException,
    kResetPositionJointOrderMismatch,
    kResetPositionLifecycleUnavailable,
    kResetPositionNoArm,
    kResetPositionObservationMissing,
    kResetPositionRawSourceMissing,
    kResetPositionRawSourceOrder,
    kResetPositionRawSourceUnavailable,
    kResetPositionSimulatorUnsupported,
    kResetPositionSwitchFailed,
    kResetPositionWriteBaselineMissing,
    kResolvedCollisionRulesIdentityFailed,
    kResolvedResourceMissingFromObservedState,
    kResolvedResourceProjectionShapeMismatch,
    kResolvedRuntimeScaleBindingMismatch,
    kResolvedRuntimeScaleCommandInvalid,
    kResolvedRuntimeScaleInitialGenerationInvalid,
    kResolvedSceneTransactionMismatch,
    kResolvedStopBasePlanDecodeFailed,
    kResolvedStopBasePlanIdMismatch,
    kResolvedStopBasePlanInvalid,
    kResolvedStopBasePlanNotCanonical,
    kResolvedStopBasePlanNotNormalized,
    kResolvedStopBasePlanRepositoryCapacityExhausted,
    kResolvedStopBasePlanRepositoryIdentityCollision,
    kResolvedStopBasePlanRepositoryInheritedProcess,
    kResolvedStopBasePlanRepositoryIntegrityFailure,
    kResolvedStopBasePlanRepositoryInternalFailure,
    kResolvedStopBasePlanRepositoryInvalidConfiguration,
    kResolvedStopBasePlanRepositoryStorageFailure,
    kResolvedStopCommandNotSupported,
    kResolvedStopStageBudgetInvalid,
    kResolvedStopStageDispatchMembershipMismatch,
    kResolvedStopStageDispatchMembershipUnavailable,
    kResourceAdmissionTableUnbound,
    kResourceOwnerInvalid,
    kResourceOwnerMismatch,
    kResourceOwnerRevisionInvalid,
    kResourceReleaseBatchNotCanonical,
    kResourceReleaseBatchRowInvalid,
    kResourceReleaseBatchScopeOverlap,
    kResourceReleaseStateInvalid,
    kResourceReservationNotCanonical,
    kResourceReservationOperationRevisionInconsistent,
    kResourceReservationOwnerCountInvalid,
    kResourceReservationRowInvalid,
    kResourceReservationScopeOverlap,
    kResourceRevisionBatchNotCanonical,
    kResourceRevisionBatchOperationInvalid,
    kResourceRevisionBatchRowInvalid,
    kResourceRevisionBatchScopeOverlap,
    kResourceScopeBusy,
    kResourceScopeCountInvalid,
    kResourceScopeIdentityInvalid,
    kResourceScopeNotCanonical,
    kResourceScopeUnknown,
    kResourceStopFenceNotCanonical,
    kResourceStopFenceOperationRevisionInconsistent,
    kResourceStopFenceOwnerInvalid,
    kResourceStopFenceScopeOverlap,
    kResourceStopFenceShapeInvalid,
    kResourceStopFenceStateInvalid,
    kResourceTransferBindingMismatch,
    kResourceTransferIdentityReused,
    kResourceTransferModeInvalid,
    kResourceTransferNotCanonical,
    kResourceTransferRowInvalid,
    kResourceTransferScopeIncomplete,
    kResourceTransferScopeOverlap,
    kResourceTransferSnapshotMismatch,
    kResourceTransferStateInvalid,
    kResourceTransferTargetInvalid,
    kResourceTransitionIllegal,
    kResumeCurrentStateUnavailable,
    kResumeIngressRejected,
    kResumeStaleOrDisabled,
    kRetainedFkBindingMismatch,
    kRetainedFrameResolutionFailed,
    kRetainedGlobalRuleInvalid,
    kRetainedJointLimitsBindingMismatch,
    kRetainedJointNamesBindingMismatch,
    kRetainedMeasuredRobotGeometryInvalid,
    kRetainedNeutralStateProjectionFailed,
    kRetainedRenderBindingMismatch,
    kRetainedRenderCoordinatesMismatch,
    kRetainedRenderPositionsUnavailable,
    kRetainedRuntimeCollisionBundleInvalid,
    kRetainedRuntimeCollisionInventoryInvalid,
    kRetainedStateBindingMismatch,
    kRetainedStateBindingUnknown,
    kRetainedStateBoundedPublicationUnavailable,
    kRetainedStateBoundedReadUnavailable,
    kRetainedStateChannelShapeMismatch,
    kRetainedStateFreshSampleUnavailable,
    kRetainedStateMimicSemanticsMismatch,
    kRetainedStateProjectionFailed,
    kRetainedStateProjectionNotApplied,
    kRetainedStateProjectorMissing,
    kRetainedStateProjectorTargetMismatch,
    kRetainedStatePublicationCancelled,
    kRetainedStatePublicationDeadlineExpired,
    kRetainedStateQIndexInvalid,
    kRetainedStateReadCancelled,
    kRetainedStateReadDeadlineExpired,
    kRetainedStateReadFailed,
    kRetainedStateRollbackFailed,
    kRetainedStateRouteBusy,
    kRetainedStateRouteRebindFailed,
    kRetainedStaticBodyProjectionFailed,
    kRetainedToolContextInvalid,
    kRetiredParticipantEngineAbsent,
    kRetiredParticipantEngineInUse,
    kRetiredParticipantEngineSubscriptionAbsent,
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
    kRos2ControlActivationRefused,
    kRos2ControlArmUnbound,
    kRos2ControlBindingEpochChanged,
    kRos2ControlBindingEpochExhausted,
    kRos2ControlControllerActiveUnrequested,
    kRos2ControlControllerNotLoaded,
    kRos2ControlControllerStillActive,
    kRos2ControlDeactivationRefused,
    kRos2ControlGripperBridgeBusy,
    kRos2ControlGripperBridgeCancelFailed,
    kRos2ControlGripperBridgeDisableUnsettled,
    kRos2ControlGripperBridgeNotConfigured,
    kRos2ControlGripperBridgeNotReady,
    kRos2ControlGripperBridgeTransportUnsupported,
    kRos2ControlGripperControllerActiveUnrequested,
    kRos2ControlGripperControllerBindingInvalid,
    kRos2ControlGripperControllerNotLoaded,
    kRos2ControlGripperControllerUnbound,
    kRos2ControlGripperDisplayBindingMismatch,
    kRos2ControlGripperDisplaySourceUnavailable,
    kRos2ControlGripperLogicalOwnerUnavailable,
    kRos2ControlGripperOnlyBindingInvalid,
    kRos2ControlGripperRouteRebindMismatch,
    kRos2ControlHandleAlreadyBound,
    kRos2ControlHandleBindingInvalid,
    kRos2ControlHandleClockOwnerMismatch,
    kRos2ControlHandleClosing,
    kRos2ControlHandleDomainAlias,
    kRos2ControlHandleParticipantInvalid,
    kRos2ControlHandleRetired,
    kRos2ControlHardwareActivationRefused,
    kRos2ControlHardwareDeactivationRefused,
    kRos2ControlHardwareStateCancelled,
    kRos2ControlHardwareStateServiceUnavailable,
    kRos2ControlHardwareStateTimeout,
    kRos2ControlHardwareStateUnavailable,
    kRos2ControlLifecyclePrimitiveUnknown,
    kRos2ControlMeasuredJointsInvalid,
    kRos2ControlMeasuredJointsStale,
    kRos2ControlMeasuredJointsUnavailable,
    kRos2ControlMotionRouteRebindMismatch,
    kRos2ControlOwnerJoinTimeout,
    kRos2ControlProcessOnlyBindingInvalid,
    kRos2ControlReengageActionServerUnavailable,
    kRos2ControlReengageControllersInactive,
    kRos2ControlSwitchCancelled,
    kRos2ControlSwitchServiceUnavailable,
    kRos2ControlSwitchTimeout,
    kRos2ControlSwitchUnavailable,
    kRosGripperCommandGoalRejected,
    kRosOutputAliasInvalid,
    kRosOutputConfigurationInvalid,
    kRosOutputGenerationMismatch,
    kRosOutputGpioChannelDuplicate,
    kRosOutputServiceRemapped,
    kRosTransportExecutorFailed,
    kRosTransportQuiesceTimeout,
    kRouteConfigurationFenceAlreadyReleased,
    kRouteConfigurationFenceRejected,
    kRouteConfigurationFenceReleaseConflict,
    kRouteConfigurationFenceRequestConflict,
    kRouteConfigurationObservationInvalid,
    kRouteConfigurationResolutionInvalid,
    kRoutePredecessorGripperBindingMismatch,
    kRoutePredecessorGripperBuilderFailed,
    kRoutePredecessorGripperInputInvalid,
    kRoutePredecessorGripperKernelRefused,
    kRoutePredecessorGripperOwnerMissing,
    kRoutePredecessorGripperReadbackMismatch,
    kRoutePredecessorGripperRebindFailed,
    kRoutePredecessorGripperRollbackFailed,
    kRoutePredecessorRebindInputInvalid,
    kRoutePredecessorRebindInvalid,
    kRoutePredecessorRebindMismatch,
    kRoutePublicationAliasCrossesPhysicalOwner,
    kRoutePublicationAliasRebindInvalid,
    kRoutePublicationAliasRebindMismatch,
    kRoutePublicationBackendOwnerMismatch,
    kRoutePublicationCellGripperRegistrationMismatch,
    kRoutePublicationCellOwnerMissing,
    kRoutePublicationCellRegistrationSetInvalid,
    kRoutePublicationConfigurationInvalid,
    kRoutePublicationGripperBackendRebindFailed,
    kRoutePublicationGripperBindingMissing,
    kRoutePublicationGripperCellBuilderFailed,
    kRoutePublicationGripperCellBuilderMissing,
    kRoutePublicationGripperDomainMismatch,
    kRoutePublicationGripperFailClosedReadbackMismatch,
    kRoutePublicationGripperFailClosedRecoveryFailed,
    kRoutePublicationGripperIndependentReadbackMismatch,
    kRoutePublicationGripperRollbackFailed,
    kRoutePublicationGripperRollbackMismatch,
    kRoutePublicationGripperScopeInvalid,
    kRoutePublicationGripperStateChannelUnavailable,
    kRoutePublicationGripperStateRebindFailed,
    kRoutePublicationGripperUnreconciledParticipantsPresent,
    kRoutePublicationGripperUnreconciledReadbackMismatch,
    kRoutePublicationIndependentReadbackMismatch,
    kRoutePublicationKernelMissing,
    kRoutePublicationMotionBackendRebindFailed,
    kRoutePublicationMotionStateRebindFailed,
    kRoutePublicationNativeCompositionFailed,
    kRoutePublicationParticipantReferentMismatch,
    kRoutePublicationParticipantSetInvalid,
    kRoutePublicationPhysicalBindingAmbiguous,
    kRoutePublicationPhysicalBindingMismatch,
    kRoutePublicationPhysicalBindingMissing,
    kRoutePublicationPhysicalOwnerChanged,
    kRoutePublicationSelectedBindingMissing,
    kRoutePublicationUnreconciledParticipantsPresent,
    kRouteReadinessPublicationInvalid,
    kRouteRecoveryPending,
    kRuleHolds,
    kRuleStateWatchBoundExceeded,
    kRuleUnknown,
    kRunEndNotRecorded,
    kRunInProgress,
    kRunReadinessRequestInvalid,
    kRuntimeActiveControlConfigurationChanged,
    kRuntimeBoundTargetResolutionFailed,
    kRuntimeCapacityUnavailable,
    kRuntimeCollisionBodyAliasTableInvalid,
    kRuntimeCollisionBodyAliasUnresolved,
    kRuntimeCollisionBundleCapacityExceeded,
    kRuntimeCollisionBundleLookupOrderInvalid,
    kRuntimeCollisionCancelUnqualified,
    kRuntimeCollisionChecksLate,
    kRuntimeCollisionLookahead,
    kRuntimeCollisionLookaheadResourceConflict,
    kRuntimeCollisionMonitor,
    kRuntimeCollisionMonitorPrepareFailed,
    kRuntimeCollisionProjectionInvalidMapping,
    kRuntimeCollisionProjectionInvalidShape,
    kRuntimeCollisionProjectionJointNotInQuery,
    kRuntimeCollisionProjectionMissingQueryJointNames,
    kRuntimeCollisionProjectionMissingSourceJointNames,
    kRuntimeCollisionProjectionMissingTemplateWaypoint,
    kRuntimeCollisionProjectionSourceShapeMismatch,
    kRuntimeCollisionProjectionTemplateShapeMismatch,
    kRuntimeCollisionProjectionUnavailable,
    kRuntimeCollisionQueryBudgetBelowQualifiedWcet,
    kRuntimeCollisionQueryCapabilityUnsupported,
    kRuntimeCollisionQueryJointBoundExceeded,
    kRuntimeCollisionQueryPrepareFailed,
    kRuntimeCollisionQuerySessionUnavailable,
    kRuntimeCollisionRuleBodyInvalid,
    kRuntimeCollisionSnapshotNotPublished,
    kRuntimeCollisionSnapshotPrepareFailed,
    kRuntimeCollisionStopCoverageSummary,
    kRuntimeCommandMappingIncomplete,
    kRuntimeCommandResourceUnitMismatch,
    kRuntimeCommandSchemaInvalid,
    kRuntimeCompatibilityManifestMissing,
    kRuntimeComponentSetFenceMissing,
    kRuntimeComponentSetProductInvalid,
    kRuntimeComponentSetProductMismatch,
    kRuntimeComponentSetPublicationCommitFailed,
    kRuntimeComponentSetScopeIncomplete,
    kRuntimeComponentSetScopeInvalid,
    kRuntimeCompositionFinalizationFailed,
    kRuntimeCompositionPreparationFailed,
    kRuntimeCompositionPublicationVerificationFailed,
    kRuntimeConfigurationStagingDomainMissing,
    kRuntimeConfigurationStagingDomainRevisionMismatch,
    kRuntimeConfigurationStagingFailed,
    kRuntimeConfigurationStagingFenceMissing,
    kRuntimeConfigurationStagingGateMissing,
    kRuntimeConfigurationStagingScopeInvalid,
    kRuntimeContactReleasePolicyInvalid,
    kRuntimeContactRuleInvalid,
    kRuntimeContactStateIdentityInvalid,
    kRuntimeContactStateUnavailable,
    kRuntimeContainerUnready,
    kRuntimeContractIncompatible,
    kRuntimeContractManifestSetDecodeFailed,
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
    kRuntimeControlPathInvalid,
    kRuntimeDependenciesChanged,
    kRuntimeEpochBindingInvalid,
    kRuntimeFrameBindingInvalid,
    kRuntimeHostUnavailable,
    kRuntimeIdentityUnavailable,
    kRuntimeLookaheadBundleInvalid,
    kRuntimeLookaheadClear,
    kRuntimeLookaheadCollision,
    kRuntimeLookaheadDeadlineExceeded,
    kRuntimeLookaheadEngineUnavailable,
    kRuntimeLookaheadInconclusive,
    kRuntimeLookaheadPolicyBindingUnavailable,
    kRuntimeLookaheadProjectionRevisionUnavailable,
    kRuntimeLookaheadQueryTimeout,
    kRuntimeLookaheadRevisionProbeFailed,
    kRuntimeLookaheadRevisionSuperseded,
    kRuntimeLookaheadSnapshotPrepareFailed,
    kRuntimeLookaheadTrajectoryUnavailable,
    kRuntimeMeasuredSourceUnavailable,
    kRuntimeModelBindingInvalid,
    kRuntimeModelGroupInvalid,
    kRuntimeMonitorChecksStopped,
    kRuntimeMonitorObservationLost,
    kRuntimeMotionEndpointAmbiguous,
    kRuntimeMotionEndpointBodyInvalid,
    kRuntimeMotionEndpointBodyUnresolved,
    kRuntimeMotionEndpointInvalid,
    kRuntimeMotionEndpointUnresolved,
    kRuntimeMotionMappingIncomplete,
    kRuntimeMotionResourceNotAngular,
    kRuntimeObjectBindingCoverageMismatch,
    kRuntimeObjectBindingInvalid,
    kRuntimeParticipantAddressMismatch,
    kRuntimeParticipantAmbiguous,
    kRuntimeParticipantBindingIdentityInvalid,
    kRuntimeParticipantControlPathMissing,
    kRuntimeParticipantEngineMissing,
    kRuntimeParticipantEngineUnpinned,
    kRuntimeParticipantIdentityEmpty,
    kRuntimeParticipantPathMissing,
    kRuntimeParticipantPhysicalOwnerAmbiguous,
    kRuntimeParticipantPolicyMissing,
    kRuntimeParticipantPreparedEngineMissing,
    kRuntimeParticipantProductMismatch,
    kRuntimeParticipantProductResolutionFailed,
    kRuntimeParticipantReconfigurationInvalid,
    kRuntimeParticipantResolverFailed,
    kRuntimeParticipantResourceOutsideInventory,
    kRuntimeParticipantStopBasePlanJoinInvalid,
    kRuntimeParticipantStopBasePlanUnverified,
    kRuntimeParticipantStopComponentGenerationInvalid,
    kRuntimeParticipantStopControlPathMissing,
    kRuntimeParticipantStopControllerDomainJoinInvalid,
    kRuntimeParticipantStopControllerDomainReferentMismatch,
    kRuntimeParticipantStopNominalScopeInvalid,
    kRuntimeParticipantStopNominalTargetInvalid,
    kRuntimeParticipantStopPortMissing,
    kRuntimeParticipantStopProductRebindChangesController,
    kRuntimeParticipantStopReadinessInvalid,
    kRuntimeParticipantStopReadinessMissing,
    kRuntimeParticipantSubscriptionCapacityUnavailable,
    kRuntimeParticipantSubscriptionFailed,
    kRuntimeParticipantUnavailable,
    kRuntimePauseOwnerUnavailable,
    kRuntimeProductPublicationCommitFailed,
    kRuntimeProfileChanged,
    kRuntimeProgramBindingCrossesPhysicalOwner,
    kRuntimeProgramBindingUnavailable,
    kRuntimeProgramUnavailable,
    kRuntimeProjectionInvalid,
    kRuntimeProjectionUnavailable,
    kRuntimeProviderEpochJoinInvalid,
    kRuntimeProviderPathInvalid,
    kRuntimeQuerySnapshotInvalid,
    kRuntimeResourceBindingInvalid,
    kRuntimeResourceBindingUnavailable,
    kRuntimeResourceInventoryCountInvalid,
    kRuntimeResourceInventoryNoncanonical,
    kRuntimeResourceInventoryRemovesOccupiedResource,
    kRuntimeRouteAliasReadinessMismatch,
    kRuntimeRouteConfigurationInvalid,
    kRuntimeRouteConfigurationNotReady,
    kRuntimeRouteConfigurationUnreconciled,
    kRuntimeRouteCurrentQueryInvalid,
    kRuntimeRoutePredecessorBindingMismatch,
    kRuntimeRoutePredecessorCapacityUnavailable,
    kRuntimeRoutePredecessorInvalid,
    kRuntimeRoutePredecessorRegistrationInvalid,
    kRuntimeRoutePredecessorRegistrationMismatch,
    kRuntimeRoutePredecessorRegistrationMissing,
    kRuntimeRoutePublicationInventoryNoncanonical,
    kRuntimeRoutePublicationRaced,
    kRuntimeRoutePublicationRequired,
    kRuntimeRouteReadbackCapacityUnavailable,
    kRuntimeRouteReadbackMissing,
    kRuntimeRouteReadbackQueryInvalid,
    kRuntimeRouteReadinessIncomplete,
    kRuntimeRouteReadinessInvalid,
    kRuntimeRouteReadinessMismatch,
    kRuntimeRouteRegistrationMismatch,
    kRuntimeRouteUnreconciledRegistrationPresent,
    kRuntimeScaleAcceptanceMismatch,
    kRuntimeScaleAcceptanceSequenceExhausted,
    kRuntimeScaleAcknowledgementStale,
    kRuntimeScaleBoundsInvalid,
    kRuntimeScaleControlActiveAmbiguous,
    kRuntimeScaleControlCapacityExhausted,
    kRuntimeScaleControlGenerationExhausted,
    kRuntimeScaleControlRequestInvalid,
    kRuntimeScaleControlScopeAmbiguous,
    kRuntimeScaleControlSelectorInvalid,
    kRuntimeScaleControlStopActive,
    kRuntimeScaleControlTargetMissing,
    kRuntimeScaleControlUnavailable,
    kRuntimeScaleControlUnsupported,
    kRuntimeScaleEffectOutcomeUnknown,
    kRuntimeScaleEffectRejected,
    kRuntimeScaleGenerationExhausted,
    kRuntimeScaleGroupMemberDuplicate,
    kRuntimeScaleGroupScopeBusy,
    kRuntimeScaleGroupStateInvalid,
    kRuntimeScaleMechanismUnsupported,
    kRuntimeScaleReconcileUnavailable,
    kRuntimeScaleRequestInvalid,
    kRuntimeScaleStateInvalid,
    kRuntimeScaleStatusBindingNotActive,
    kRuntimeScaleStatusGenerationMismatch,
    kRuntimeScaleStatusIdentityMismatch,
    kRuntimeScaleStatusInvalid,
    kRuntimeScaleStatusNotInitialized,
    kRuntimeScaleStatusQueryInvalid,
    kRuntimeScaleStatusUnavailable,
    kRuntimeScaleUnsupported,
    kRuntimeShuttingDown,
    kRuntimeSupportingProviderPathInvalid,
    kRuntimeUnavailable,
    kRuntimeUnitEpochsInvalid,
    kRuntimeUnitIdChanged,
    kRuntimeUnitLaunchInProgress,
    kSafeUnsignedIntegerRequired,
    kSampleTimeOrValueInvalid,
    kScenarioActivationClaimInvalid,
    kScenarioActivationIncomplete,
    kScenarioActivationPreparationMissing,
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
    kScenarioExportAssetChanged,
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
    kSceneCandidateNativeProjectionUnavailable,
    kSceneCandidateNativeProjectionUnhealthy,
    kSceneCandidateOperationUnsupported,
    kSceneCandidatePreviewOversized,
    kSceneCandidateProjectionStale,
    kSceneCandidateProjectorNotInstalled,
    kSceneCandidateRequestInvalid,
    kSceneCandidateRequestNotCanonical,
    kSceneCandidateResultInvalid,
    kSceneCandidateSnapshotUnavailable,
    kSceneCandidateWritesFenced,
    kSceneChanged,
    kSceneChangedDuringValidation,
    kSceneClearFailed,
    kSceneClearPartial,
    kSceneClearUnknown,
    kSceneCommitConcurrentChange,
    kSceneCommitInProgress,
    kSceneFrameContextMismatch,
    kSceneFrameEvidenceFailed,
    kSceneFrameLeaseBindingMismatch,
    kSceneFrameOwnerAmbiguous,
    kSceneFrameProjectionUnavailable,
    kSceneFrameQueryMismatch,
    kSceneFrameReceiptMismatch,
    kSceneFrameReferenceAmbiguous,
    kSceneFrameReferenceMissing,
    kSceneFrameResolutionAmbiguous,
    kSceneFrameResolutionMissingOrForeign,
    kSceneFrameResolverNotInstalled,
    kSceneFrameResultInvalid,
    kSceneFrameStructuralRevisionMissing,
    kSceneInitializationFailed,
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
    kSceneObjectAttachmentPreconditionFailed,
    kSceneObjectIsAttached,
    kSceneObjectStateConflict,
    kSceneOutcomeUnknown,
    kSceneOwnerUnavailable,
    kScenePolicyProjectionAmbiguous,
    kScenePolicyProjectionInvalid,
    kScenePoseSourceRelativeReferenceGripperLinkInvalid,
    kScenePoseSourceRelativeReferencesConflict,
    kScenePoseUnavailable,
    kSceneProductProjectionStagingFailed,
    kSceneProgramRequestFailed,
    kSceneProjectionAuthorityUnavailable,
    kSceneProjectionCallFailed,
    kSceneProjectionChanged,
    kSceneProjectionCommitUncertain,
    kSceneProjectionContractViolation,
    kSceneProjectionTakeFailed,
    kSceneProjectionUnavailable,
    kSceneProjectionWorkerUnavailable,
    kSceneRequestAttributionInvalid,
    kSceneResourceIdsInvalid,
    kSceneResourceMissing,
    kSceneRevisionIdInvalid,
    kSceneRuntimeIdentityChanged,
    kSceneRuntimeLatchFailed,
    kSceneRuntimeObservationExpiryInvalid,
    kSceneRuntimeObservationNotDeclared,
    kSceneRuntimeObservationRequestConflict,
    kSceneRuntimeObserverCapacityExhausted,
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
    kSceneRuntimePoseWriterConflict,
    kSceneRuntimeSourceAbsent,
    kSceneRuntimeSourceInvalid,
    kSceneStateUnavailable,
    kSceneTooLarge,
    kSceneTransactionDraftStale,
    kSchedulerDetachPending,
    kSchedulerDetachTimeout,
    kSchedulerNotReady,
    kSealedChildOrResultMismatch,
    kSealedTargetResolutionFailed,
    kSeamSampleMismatch,
    kSelectedBindingOutsideParentScope,
    kSelectedComponentOrResourcesOutsideParentScope,
    kSelectedControllerOccurrenceInvalid,
    kSelectedDomainOutsideParentScope,
    kSelectedMotionStopSettling,
    kSelectedObjectIdEmpty,
    kSelectedObjectNotInContext,
    kSelectedOwnerAssessmentUnavailable,
    kSelectedOwnerRecoveryUnavailable,
    kSelectedOwnerWorkPending,
    kSelectedRouteEndpointsInvalid,
    kSelectedRouteEndpointsMissing,
    kSelectedRuntimeCompositionRequestFailed,
    kSelectedScopeOrOccurrenceShapeMismatch,
    kSelectedStopFaultRequiresRecovery,
    kSelectionAmbiguous,
    kSelectionCandidatesUnavailable,
    kSelectionContextOversized,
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
    kServicesInvalid,
    kSessionSelectionUnavailable,
    kSetTcpCurrentInvalid,
    kSetTcpUnavailable,
    kSettlementFaultPersistenceFailed,
    kSettlementNotProven,
    kSettlementOwnerReaderUnavailable,
    kSettlementValidatorUnavailable,
    kShutdownByOperator,
    kSignalContractInvalid,
    kSignalDirectionMismatch,
    kSignalTypeMismatch,
    kSimulatedPlcExited,
    kSimulationCellFrameAmbiguous,
    kSimulationCellFrameUnavailable,
    kSimulationControlException,
    kSimulationControlFailed,
    kSimulationEntityMismatch,
    kSimulationNoResponse,
    kSimulationNodeUnavailable,
    kSimulationNotPlaying,
    kSimulationPaused,
    kSimulationRequestCancelled,
    kSimulationRequestFailed,
    kSimulationResultInvalid,
    kSimulationStopped,
    kSimulatorUnreachable,
    kSingleShotIkUnsupported,
    kSiteDeviceAddressRefUnknown,
    kSiteOverlayRef,
    kSiteSettingsUnavailable,
    kSkillEnvironmentStale,
    kSkillEnvironmentUnavailable,
    kSkillExpansionInvalid,
    kSnapshotClientUnavailable,
    kSnapshotDeliveryRejected,
    kSnapshotImageOversized,
    kSnapshotIntegrityLost,
    kSnapshotObserverUnavailable,
    kSnapshotRequestUnknown,
    kSnapshotUnavailable,
    kSoftOnPathCannotStopOnPathWithinBudget,
    kSoftOnPathCapabilityConfigInvalid,
    kSoftOnPathCoordinateKindUnsupported,
    kSoftOnPathDecelerationTimeInfeasible,
    kSoftOnPathDecelerationTimeRequired,
    kSoftOnPathInterpolationInvalid,
    kSoftOnPathJoinFailed,
    kSoftOnPathNaturalCompletionTimeout,
    kSoftOnPathPathRampDispatchFailed,
    kSoftOnPathPathRampDispatchUncertain,
    kSoftOnPathRemainingTimeShort,
    kSoftOnPathRetimerNotDispatchable,
    kSoftOnPathStopDeltaBudgetExceeded,
    kSourceAuthorityClassMismatch,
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
    kSpringBackFastInputInvalid,
    kSpringBackFastJointMappingInvalid,
    kSpringBackForwardInterpolationInvalid,
    kSpringBackForwardPhaseNotAtRest,
    kSpringBackForwardPlanEmpty,
    kSpringBackInitialStateInvalid,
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
    kSpringBackReturnTargetInvalid,
    kSpringBackStopDeadlineExceeded,
    kSpringBackStopDeltaBudgetExceeded,
    kSpringReturnActivationStale,
    kSpringReturnCancelled,
    kSpringReturnCandidateIdentityChanged,
    kSpringReturnCandidateStale,
    kSpringReturnColdProductUnavailable,
    kSpringReturnContextMissing,
    kSpringReturnNotTheCompletedStage,
    kSpringReturnPointInvalid,
    kSpringReturnPreparationBudgetExpired,
    kSpringReturnProjectionMismatch,
    kSpringReturnSealedProductChanged,
    kSpringReturnSourceEffectsUnqualified,
    kSpringReturnSourceIdentityMismatch,
    kSpringReturnSourceStale,
    kSpringReturnSourceUnavailable,
    kSpringReturnStartOrTargetChanged,
    kSpringReturnStopNotSettled,
    kSpringReturnTargetNotResolved,
    kSpringSampleBudgetExceeded,
    kSpringSampleDensificationFailed,
    kSqrtOfNegative,
    kStaleApplicationStartId,
    kStaleControlCommand,
    kStaleControllerState,
    kStaleGeneration,
    kStaleGripperState,
    kStaleLaunchRecord,
    kStaleObservedRobotState,
    kStaleRevision,
    kStartIdentityRequired,
    kStartStateMismatch,
    kStartupScenarioLoadFailed,
    kStatusFields,
    kStatusRecordInvalid,
    kStatusSequenceExhausted,
    kStopAcceptedCoveredInvalid,
    kStopAcceptedIdentityInvalid,
    kStopAcceptedRevisionOrTimeInvalid,
    kStopAcceptedRunInvalid,
    kStopAcceptedStaleDiagnosticsInvalid,
    kStopAcceptedWideningInvalid,
    kStopAggregateOperationScopeMismatch,
    kStopAggregatePredecessorInvalid,
    kStopAggregatePredecessorMismatch,
    kStopCertified,
    kStopCommandSourceInvalid,
    kStopComponentTargetInvalid,
    kStopComponentTargetsNotCanonical,
    kStopDeltaBudgetExceeded,
    kStopEventRecordLost,
    kStopEvidenceKindUnsupported,
    kStopEvidencePhaseExpired,
    kStopEvidenceRequirementInvalid,
    kStopEvidenceRequirementsMissing,
    kStopEvidenceSourceMismatch,
    kStopEvidenceSourceStale,
    kStopEvidenceSourceUnavailable,
    kStopExecutionIdentityMissing,
    kStopFailed,
    kStopFenceDegraded,
    kStopGoalTerminalStateMismatch,
    kStopGoalToleranceViolated,
    kStopJoinContinuationElapsed,
    kStopJoinElapsedInputInvalid,
    kStopJoinInputInvalid,
    kStopLaneIndexExhausted,
    kStopMetadataUnavailable,
    kStopModeNotSoftOnPath,
    kStopModeNotSpringBackHold,
    kStopNotCertified,
    kStopNotContained,
    kStopOperationNotFenceable,
    kStopOperationTargetInvalid,
    kStopOperationTargetsNotCanonical,
    kStopOwnerActive,
    kStopPathTimeConversionInvalid,
    kStopProfileDurationOutOfRange,
    kStopProgressException,
    kStopReadinessRetainedTimingMismatch,
    kStopReasonInvalid,
    kStopReplacementStartInvalid,
    kStopRequestAttributionInvalid,
    kStopRequestContextInvalid,
    kStopResourceTargetInvalid,
    kStopResourceTargetsNotCanonical,
    kStopStageAttemptInfrastructureFailure,
    kStopStageAttemptPoolBusy,
    kStopStageAttemptPoolConstructionFailed,
    kStopStageAttemptPrequalificationExceeded,
    kStopStageAttemptPrequalificationFailed,
    kStopStageCancelledAfterDispatch,
    kStopStageCompletionException,
    kStopStageSupersededBeforeDispatch,
    kStopStageWatchdogExpired,
    kStopStateUnavailable,
    kStopStatusNotResident,
    kStopUnconfirmed,
    kStoppedByEarlierFailure,
    kStoppedByEstop,
    kStreamHealthDetached,
    kStringRequired,
    kStrongerAuthorityActive,
    kStructuredScalarInvalid,
    kStructuredValueInvalid,
    kSubordinateCommandResultInvalid,
    kSubordinateControlRejected,
    kSubordinateExecutionIdEmpty,
    kSubordinateExecutionIdMismatch,
    kSubordinateProgressInvalid,
    kSubordinateTerminalError,
    kSupersededActivePublication,
    kSyntaxTreeTooLarge,
    kTcpDefinitionInvalid,
    kTcpEndpointAliasAmbiguous,
    kTcpEndpointLegacyForm,
    kTcpLinearSpeedLimitExceeded,
    kTcpLinearSpeedLimitInvalid,
    kTcpNameDuplicate,
    kTcpOffsetNotApplied,
    kTcpParentUnknown,
    kTcpSelectorInvalid,
    kTcpSpeedFramesMissing,
    kTcpSpeedValidationFailed,
    kTcpSpeedValidationNonfinite,
    kTcpToolNotMounted,
    kTerminalCleanupPending,
    kTerminalPublicationInProgress,
    kTerminalStateNotZero,
    kTfLookupFailed,
    kTooManyTokens,
    kToolContextChangeDuringMotion,
    kToolContextFrameNotRigid,
    kToolContextFrameUnknown,
    kToolContextNotApplied,
    kToolLaneRequired,
    kToolMeshNotDraftAuthorized,
    kToolNotGenerated,
    kToolNotMounted,
    kToolPayloadCompositionFailed,
    kToolPneumaticIoRequired,
    kToolUnknown,
    kTrackingErrorExceeded,
    kTrackingSampleInvalid,
    kTrajectoryAccelerationLimitExceeded,
    kTrajectoryAccelerationSizeMismatch,
    kTrajectoryCartesianFidelityInvalid,
    kTrajectoryCartesianMilestonesInvalid,
    kTrajectoryEmpty,
    kTrajectoryEnvelopeInvalid,
    kTrajectoryJointGroupIncomplete,
    kTrajectoryJointNamesEmpty,
    kTrajectoryJointNamesInvalid,
    kTrajectoryJointNotInActiveGroup,
    kTrajectoryJointNotInGroup,
    kTrajectoryJointOutsideBinding,
    kTrajectoryNumberInvalid,
    kTrajectoryPositionLimitExceeded,
    kTrajectoryPositionSizeMismatch,
    kTrajectoryRetainedPrefixBoundaryMissing,
    kTrajectoryRetainedPrefixInvalid,
    kTrajectoryRuntimeScaleBoundsInvalid,
    kTrajectoryRuntimeScaleDerivativesIncomplete,
    kTrajectoryRuntimeScaleRestBoundaryRequired,
    kTrajectorySegmentAccelerationLimitExceeded,
    kTrajectorySegmentVelocityLimitExceeded,
    kTrajectorySpliceArithmeticUnrepresentable,
    kTrajectorySpliceBindingMismatch,
    kTrajectorySpliceBoundaryCoalesced,
    kTrajectorySpliceCurveInvalid,
    kTrajectorySpliceJoinFailed,
    kTrajectorySpliceMilestonesInvalid,
    kTrajectorySpliceSampleUnrepresentable,
    kTrajectorySpliceTimeInvalid,
    kTrajectorySpliceTimePrecisionLost,
    kTrajectoryTimeInvalid,
    kTrajectoryTimeNotStrictlyIncreasing,
    kTrajectoryTooShort,
    kTrajectoryValidationMetricsInvalid,
    kTrajectoryValueNotFinite,
    kTrajectoryVelocityLimitExceeded,
    kTrajectoryVelocitySizeMismatch,
    kTrajectoryWaypointInvalid,
    kTrajectoryWaypointShapeMismatch,
    kTrajectoryWaypointsArrayRequired,
    kTrustedAuthenticationAdapterInvalid,
    kUnexpectedEnd,
    kUnexpectedToken,
    kUnknownEntry,
    kUnknownFault,
    kUnknownFunction,
    kUnknownNonStdException,
    kUnknownOrMissingMember,
    kUnresolvedNamedTarget,
    kUnresolvedNamedTargetForbidden,
    kUnsupportedCapability,
    kUnsupportedJointDynamicsLimit,
    kUnterminatedString,
    kUpstreamHttpError,
    kUpstreamResponseInvalid,
    kUpstreamResponseOversized,
    kUpstreamTimeout,
    kUpstreamUnavailable,
    kValidatingTransitionRejected,
    kValidationCollision,
    kValidationDeferred,
    kValidationDeferredRuntimeMonitorActive,
    kValidationFailed,
    kValidationLimitsViolation,
    kValidationRevisionInvalid,
    kValueInvalid,
    kViewerModelAssetInvalid,
    kViewerModelAssetUnavailable,
    kViewerModelResourceNotFound,
    kViewerModelSelectionStale,
    kVolatileMotionTraceUnavailable,
    kWatchValueConditionUnsupported,
    kWaypointPositionCountMismatch,
    kWorkerEnvelopeInvalid,
    kWorkerEnvelopePayloadTooLarge,
    kWorkerEnvelopeProtocolError,
    kWorkerException,
    kWorkerExitWithoutOutcome,
    kWorkerRetirementInProgress,
    kWorkerRetirementSelfThread,
    kWrongArgumentCount,
    kWrongState,
    kXarmArming,
    kXarmJointAnglesUnavailable,
    kXarmMeasuredJointsDisagree,
    kXarmNotReady,
    kXarmReengageNotConfirmed,
    kXarmReengageNotReady,
    kXarmServiceCancelled,
    kXarmServiceNoResponse,
    kXarmServiceReturnedNonzero,
    kXarmServiceTimeout,
    kXarmServiceUnavailable,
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
