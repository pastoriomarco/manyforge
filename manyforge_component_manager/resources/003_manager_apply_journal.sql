-- ManyForge UA4 typed named-Apply journal, version 28.
--
-- Version 28: the intent keeps the apply_kind the caller named (load, new,
-- apply or revert) and its request attribution (transport, assurance,
-- principal, client address: 4 or 16 bytes); all NULL only for an intent
-- migrated from a v25 store. The attribution is not part of intent_digest.
-- The columns follow the last column in one line, as the v25 migration's
-- ALTER TABLE ... ADD COLUMN writes them, so both schemas read the same.
-- Version 27: the retained failure is one typed error (code, reason, typed
-- details, typed cause, outside text) in one column, not a
-- code/message/cause-code/cause-details/producer column set.
-- Version 26: record digests use the shared content-identity scheme (OD-470).
-- Version 25: no Deployment artifact id; the Deployment revision identifies
-- the candidate (OD-369).
-- Version 24: metadata records_lost, set by the record writer when records of
-- this start were not written.
--
-- This schema stores immutable named-Apply intents, including the exact UA2A
-- prepared activation each operation accepted (captured source-closure digest,
-- candidate Deployment identity, prepared Program-binding identity and the
-- prepared-activation transfer handle), their exact generation-
-- bound whole-Apply affected scopes with their per-component runtime delta,
-- configuration-fence attempts, and
-- successful fence acceptances, complete runtime convergence intents, and
-- immutable candidate staged-ready sets, Scene-owned maintenance completion,
-- private selected-bundle materialization, public publication,
-- exact Kernel-fence release intent and
-- receipt, and exactly one terminal outcome per operation: either the
-- successful publication, or the first retained failure as one typed error
-- (code, reason, typed details, typed cause, outside text, producing owner)
-- with its effect certainty and whether its source proved it happened before
-- any configuration, runtime, component or Scene change (an admission claim, a
-- Kernel fence and fail-closed readiness may still exist). A terminal failure is never repaired, retried or
-- rolled back.
-- It is deliberately not a mutable phase/event journal. Records are never
-- updated. The journal is bounded by eviction: when the intent inventory is
-- full, the Manager deletes the oldest Apply that no owner can still need
-- (terminal, fence and admission claim provably released, not the newest,
-- newest terminal, newest successful or newest published Apply), together
-- with every row it owns. accepted_sequence orders Applies for that choice.

PRAGMA application_id = 1296450128;
PRAGMA user_version = 28;

CREATE TABLE IF NOT EXISTS apply_journal_metadata (
    singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
    schema_id TEXT NOT NULL,
    schema_version INTEGER NOT NULL CHECK (schema_version = 28),
    schema_artifact_digest TEXT NOT NULL,
    cell_id TEXT NOT NULL,
    maximum_apply_intents INTEGER NOT NULL
        CHECK (
            maximum_apply_intents > 0
            AND maximum_apply_intents <= 256
        ),
    maximum_fence_attempts INTEGER NOT NULL
        CHECK (
            maximum_fence_attempts > 0
            AND maximum_fence_attempts <= 256
        ),
    maximum_affected_scopes INTEGER NOT NULL
        CHECK (
            maximum_affected_scopes > 0
            AND maximum_affected_scopes <= 256
        ),
    maximum_fence_components INTEGER NOT NULL
        CHECK (
            maximum_fence_components > 0
            AND maximum_fence_components <= 256
        ),
    maximum_fence_domains INTEGER NOT NULL
        CHECK (maximum_fence_domains > 0 AND maximum_fence_domains <= 64),
    maximum_fence_bindings INTEGER NOT NULL
        CHECK (maximum_fence_bindings > 0 AND maximum_fence_bindings <= 256),
    maximum_fence_resources INTEGER NOT NULL
        CHECK (maximum_fence_resources > 0 AND maximum_fence_resources <= 1024),
    maximum_runtime_convergence_intents INTEGER NOT NULL
        CHECK (
            maximum_runtime_convergence_intents > 0
            AND maximum_runtime_convergence_intents <= 256
        ),
    maximum_runtime_staged_ready_sets INTEGER NOT NULL
        CHECK (
            maximum_runtime_staged_ready_sets > 0
            AND maximum_runtime_staged_ready_sets <= 4096
        ),
    maximum_private_materializations INTEGER NOT NULL
        CHECK (
            maximum_private_materializations > 0
            AND maximum_private_materializations <= 256
        ),
    maximum_publication_receipts INTEGER NOT NULL
        CHECK (
            maximum_publication_receipts > 0
            AND maximum_publication_receipts <= 256
        ),
    maximum_fence_release_intents INTEGER NOT NULL
        CHECK (
            maximum_fence_release_intents > 0
            AND maximum_fence_release_intents <= 256
        ),
    maximum_fence_released_records INTEGER NOT NULL
        CHECK (
            maximum_fence_released_records > 0
            AND maximum_fence_released_records <= 256
        ),
    maximum_terminal_outcomes INTEGER NOT NULL
        CHECK (
            maximum_terminal_outcomes > 0
            AND maximum_terminal_outcomes <= 256
        ),
    maximum_main_database_page_image_bytes INTEGER NOT NULL
        CHECK (
            maximum_main_database_page_image_bytes > 0
            AND maximum_main_database_page_image_bytes
                <= 9223372036854775807
        ),
    -- Set by the record writer when records of this start were not written.
    records_lost INTEGER NOT NULL DEFAULT 0 CHECK (records_lost IN (0, 1))
) STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_intents (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL
        CHECK (
            apply_generation > 0
            AND apply_generation <= 9223372036854775807
        ),
    request_key BLOB NOT NULL CHECK (length(request_key) = 16),
    source_label TEXT NOT NULL,
    predecessor_retained_bundle_id TEXT NOT NULL,
    predecessor_graph_revision TEXT NOT NULL,
    predecessor_scene_id TEXT NOT NULL,
    predecessor_scene_revision_id INTEGER NOT NULL
        CHECK (
            predecessor_scene_revision_id > 0
            AND predecessor_scene_revision_id <= 9223372036854775807
        ),
    predecessor_scene_content_hash TEXT NOT NULL,
    candidate_retained_bundle_id TEXT NOT NULL,
    candidate_graph_revision TEXT NOT NULL,
    captured_input_digest TEXT NOT NULL,
    deployment_revision TEXT NOT NULL,
    -- NULL exactly for a prepared non-executable Program outcome (H1a).
    program_binding_id TEXT
        CHECK (program_binding_id IS NULL OR length(program_binding_id) = 71),
    prepared_activation_id TEXT NOT NULL,
    prepared_activation_receipt_json TEXT NOT NULL
        CHECK (
            length(prepared_activation_receipt_json) > 0
            AND length(prepared_activation_receipt_json) <= 65536
        ),
    expected_admission_generation INTEGER
        CHECK (
            expected_admission_generation IS NULL
            OR (
                expected_admission_generation > 0
                AND expected_admission_generation <= 9007199254740991
            )
        ),
    parent_authoring_claim BLOB,
    scene_initialization TEXT NOT NULL
        CHECK (scene_initialization IN ('preserve', 'initialize')),
    intent_digest TEXT NOT NULL,
    accepted_sequence INTEGER NOT NULL
        CHECK (
            accepted_sequence > 0
            AND accepted_sequence <= 9223372036854775807
        ), apply_kind TEXT CHECK (apply_kind IN ('load', 'new', 'apply', 'revert')), request_transport TEXT CHECK (request_transport IN ('ros', 'http', 'internal', 'ws', 'mcp')), request_assurance TEXT CHECK ((request_assurance IS NULL) = (request_transport IS NULL) AND (request_assurance IS NULL OR request_assurance IN ('unverified', 'externally_authenticated'))), request_principal_id TEXT CHECK ((request_principal_id IS NOT NULL) = (request_assurance IS NOT NULL AND request_assurance <> 'unverified') AND (request_principal_id IS NULL OR length(request_principal_id) > 0)), request_client_address BLOB CHECK (request_client_address IS NULL OR (request_transport IS NOT NULL AND length(request_client_address) IN (4, 16))),
    CHECK (
        (expected_admission_generation IS NOT NULL)
        <> (parent_authoring_claim IS NOT NULL)
    ),
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (request_key),
    UNIQUE (apply_id, apply_generation, intent_digest),
    UNIQUE (accepted_sequence)
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_affected_scopes (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    intent_digest TEXT NOT NULL,
    components_encoding TEXT NOT NULL,
    domains_encoding TEXT NOT NULL,
    bindings_encoding TEXT NOT NULL,
    resources_encoding TEXT NOT NULL,
    busy_disposition TEXT NOT NULL
        CHECK (busy_disposition = 'reject_if_affected_busy'),
    affected_scope_digest TEXT NOT NULL,
    component_delta_encoding TEXT NOT NULL
        CHECK (length(component_delta_encoding) BETWEEN 2 AND 262144),
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (apply_id, apply_generation, affected_scope_digest),
    FOREIGN KEY (apply_id, apply_generation, intent_digest)
        REFERENCES manager_apply_intents (
            apply_id, apply_generation, intent_digest
        )
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_fence_attempts (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    intent_digest TEXT NOT NULL,
    affected_scope_digest TEXT NOT NULL,
    request_key BLOB NOT NULL CHECK (length(request_key) = 16),
    source_label TEXT NOT NULL,
    components_encoding TEXT NOT NULL,
    domains_encoding TEXT NOT NULL,
    bindings_encoding TEXT NOT NULL,
    resources_encoding TEXT NOT NULL,
    busy_disposition TEXT NOT NULL
        CHECK (busy_disposition = 'reject_if_affected_busy'),
    expected_retained_bundle_id TEXT NOT NULL,
    expected_graph_revision TEXT NOT NULL,
    expected_operation_resource_generation INTEGER NOT NULL
        CHECK (expected_operation_resource_generation >= 0),
    expected_fence_generation INTEGER NOT NULL
        CHECK (expected_fence_generation >= 0),
    active_configurations_encoding TEXT NOT NULL,
    reason TEXT NOT NULL,
    fence_attempt_digest TEXT NOT NULL,
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (apply_id, apply_generation, fence_attempt_digest),
    FOREIGN KEY (apply_id, apply_generation, intent_digest)
        REFERENCES manager_apply_intents (
            apply_id, apply_generation, intent_digest
        ),
    FOREIGN KEY (apply_id, apply_generation, affected_scope_digest)
        REFERENCES manager_apply_affected_scopes (
            apply_id, apply_generation, affected_scope_digest
        )
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_fence_acceptances (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    fence_attempt_digest TEXT NOT NULL,
    configuration_fence_id TEXT NOT NULL,
    configuration_fence_generation INTEGER NOT NULL
        CHECK (configuration_fence_generation > 0),
    captured_components_encoding TEXT NOT NULL,
    captured_domains_encoding TEXT NOT NULL,
    captured_bindings_encoding TEXT NOT NULL,
    captured_resources_encoding TEXT NOT NULL,
    accepted_at_ns INTEGER NOT NULL CHECK (accepted_at_ns >= 0),
    replay_status TEXT NOT NULL
        CHECK (replay_status IN ('accepted_new', 'replayed_exact')),
    acceptance_digest TEXT NOT NULL,
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (configuration_fence_id, configuration_fence_generation),
    UNIQUE (apply_id, apply_generation, acceptance_digest),
    FOREIGN KEY (apply_id, apply_generation, fence_attempt_digest)
        REFERENCES manager_apply_fence_attempts (
            apply_id, apply_generation, fence_attempt_digest
        )
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_runtime_convergence_intents (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    intent_digest TEXT NOT NULL,
    candidate_retained_bundle_id TEXT NOT NULL,
    candidate_graph_revision TEXT NOT NULL,
    fence_acceptance_digest TEXT NOT NULL,
    predecessor_publication_generation INTEGER NOT NULL
        CHECK (predecessor_publication_generation > 0),
    predecessor_public_pointer_digest TEXT NOT NULL,
    runtime_units_encoding TEXT NOT NULL,
    runtime_convergence_intent_digest TEXT NOT NULL,
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (
        apply_id,
        apply_generation,
        runtime_convergence_intent_digest
    ),
    FOREIGN KEY (apply_id, apply_generation, intent_digest)
        REFERENCES manager_apply_intents (
            apply_id, apply_generation, intent_digest
        ),
    FOREIGN KEY (apply_id, apply_generation, fence_acceptance_digest)
        REFERENCES manager_apply_fence_acceptances (
            apply_id, apply_generation, acceptance_digest
        )
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_runtime_staged_ready_sets (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    staged_ready_generation INTEGER NOT NULL
        CHECK (
            staged_ready_generation > 0
            AND staged_ready_generation <= 9223372036854775807
        ),
    runtime_convergence_intent_digest TEXT NOT NULL,
    predecessor_publication_generation INTEGER NOT NULL
        CHECK (predecessor_publication_generation > 0),
    predecessor_public_pointer_digest TEXT NOT NULL,
    evaluated_at_ns INTEGER NOT NULL CHECK (evaluated_at_ns > 0),
    runtime_evidence_encoding TEXT NOT NULL,
    staged_ready_digest TEXT NOT NULL,
    PRIMARY KEY (apply_id, apply_generation, staged_ready_generation),
    UNIQUE (apply_id, apply_generation, staged_ready_digest),
    FOREIGN KEY (
        apply_id,
        apply_generation,
        runtime_convergence_intent_digest
    ) REFERENCES manager_apply_runtime_convergence_intents (
        apply_id,
        apply_generation,
        runtime_convergence_intent_digest
    )
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_private_materializations (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    authoritative_scene_snapshot_digest TEXT NOT NULL,
    candidate_retained_bundle_id TEXT NOT NULL,
    candidate_graph_revision TEXT NOT NULL,
    candidate_scene_id TEXT NOT NULL,
    candidate_scene_revision_id INTEGER NOT NULL
        CHECK (candidate_scene_revision_id > 0),
    candidate_scene_content_hash TEXT NOT NULL,
    retained_bundle_canonical_content_digest TEXT NOT NULL,
    retained_bundle_canonical_byte_size INTEGER NOT NULL
        CHECK (retained_bundle_canonical_byte_size > 0),
    private_materialization_content_digest TEXT NOT NULL,
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (
        apply_id,
        apply_generation,
        private_materialization_content_digest
    ),
    FOREIGN KEY (apply_id, apply_generation)
        REFERENCES manager_apply_intents (apply_id, apply_generation)
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_publication_receipts (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    candidate_retained_bundle_id TEXT NOT NULL,
    candidate_graph_revision TEXT NOT NULL,
    candidate_scene_id TEXT NOT NULL,
    candidate_scene_revision_id INTEGER NOT NULL
        CHECK (candidate_scene_revision_id > 0),
    candidate_scene_content_hash TEXT NOT NULL,
    expected_previous_publication_generation INTEGER NOT NULL
        CHECK (expected_previous_publication_generation > 0),
    private_materialization_content_digest TEXT NOT NULL,
    publication_generation INTEGER NOT NULL
        CHECK (publication_generation > 0),
    durable_public_pointer_content_digest TEXT NOT NULL,
    publication_receipt_digest TEXT NOT NULL,
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (publication_generation),
    UNIQUE (apply_id, apply_generation, publication_receipt_digest),
    FOREIGN KEY (
        apply_id,
        apply_generation,
        private_materialization_content_digest
    ) REFERENCES manager_apply_private_materializations (
        apply_id,
        apply_generation,
        private_materialization_content_digest
    )
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_fence_release_intents (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    scene_completion_digest TEXT NOT NULL,
    fence_acceptance_digest TEXT NOT NULL,
    release_request_encoding TEXT NOT NULL,
    fence_release_intent_digest TEXT NOT NULL,
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (apply_id, apply_generation, fence_release_intent_digest),
    FOREIGN KEY (apply_id, apply_generation, scene_completion_digest)
        REFERENCES manager_apply_publication_receipts (
            apply_id, apply_generation, publication_receipt_digest
        ),
    FOREIGN KEY (apply_id, apply_generation, fence_acceptance_digest)
        REFERENCES manager_apply_fence_acceptances (
            apply_id, apply_generation, acceptance_digest
        )
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_fence_released_records (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    fence_release_intent_digest TEXT NOT NULL,
    released_fence_encoding TEXT NOT NULL,
    fence_released_digest TEXT NOT NULL,
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (apply_id, apply_generation, fence_released_digest),
    FOREIGN KEY (apply_id, apply_generation, fence_release_intent_digest)
        REFERENCES manager_apply_fence_release_intents (
            apply_id, apply_generation, fence_release_intent_digest
        )
) WITHOUT ROWID, STRICT;

CREATE TABLE IF NOT EXISTS manager_apply_terminal_outcomes (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    fence_released_digest TEXT,
    scene_completion_digest TEXT,
    publication_receipt_digest TEXT,
    candidate_retained_bundle_id TEXT,
    candidate_graph_revision TEXT,
    candidate_scene_id TEXT,
    candidate_scene_revision_id INTEGER
        CHECK (
            candidate_scene_revision_id IS NULL
            OR (
                candidate_scene_revision_id > 0
                AND candidate_scene_revision_id <= 9223372036854775807
            )
        ),
    candidate_scene_content_hash TEXT,
    intent_digest TEXT,
    failure_phase TEXT,
    failure_error TEXT,
    failure_external_text TEXT,
    failure_cause_external_text TEXT,
    effect_disposition TEXT
        CHECK (
            effect_disposition IS NULL
            OR effect_disposition IN ('known', 'unknown')
        ),
    effect_boundary TEXT
        CHECK (
            effect_boundary IS NULL
            OR effect_boundary IN ('before_effect', 'unknown')
        ),
    outcome_state TEXT NOT NULL
        CHECK (outcome_state IN ('succeeded', 'failed', 'unknown_effect')),
    terminal_outcome_digest TEXT NOT NULL,
    CHECK (
        (
            outcome_state = 'succeeded'
            AND fence_released_digest IS NOT NULL
            AND scene_completion_digest IS NOT NULL
            AND publication_receipt_digest IS NOT NULL
            AND candidate_retained_bundle_id IS NOT NULL
            AND candidate_graph_revision IS NOT NULL
            AND candidate_scene_id IS NOT NULL
            AND candidate_scene_revision_id IS NOT NULL
            AND candidate_scene_content_hash IS NOT NULL
            AND intent_digest IS NULL
            AND failure_phase IS NULL
            AND failure_error IS NULL
            AND failure_external_text IS NULL
            AND failure_cause_external_text IS NULL
            AND effect_disposition IS NULL
            AND effect_boundary IS NULL
        )
        OR (
            outcome_state <> 'succeeded'
            AND fence_released_digest IS NULL
            AND scene_completion_digest IS NULL
            AND publication_receipt_digest IS NULL
            AND candidate_retained_bundle_id IS NULL
            AND candidate_graph_revision IS NULL
            AND candidate_scene_id IS NULL
            AND candidate_scene_revision_id IS NULL
            AND candidate_scene_content_hash IS NULL
            AND intent_digest IS NOT NULL
            AND failure_phase IS NOT NULL
            AND failure_error IS NOT NULL
            AND effect_disposition IS NOT NULL
            AND effect_boundary IS NOT NULL
            AND (
                effect_boundary = 'unknown'
                OR effect_disposition = 'known'
            )
            AND (
                (outcome_state = 'failed' AND effect_disposition = 'known')
                OR (
                    outcome_state = 'unknown_effect'
                    AND effect_disposition = 'unknown'
                )
            )
        )
    ),
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (apply_id, apply_generation, terminal_outcome_digest),
    FOREIGN KEY (apply_id, apply_generation, fence_released_digest)
        REFERENCES manager_apply_fence_released_records (
            apply_id, apply_generation, fence_released_digest
        ),
    FOREIGN KEY (apply_id, apply_generation, scene_completion_digest)
        REFERENCES manager_apply_publication_receipts (
            apply_id, apply_generation, publication_receipt_digest
        ),
    FOREIGN KEY (apply_id, apply_generation, publication_receipt_digest)
        REFERENCES manager_apply_publication_receipts (
            apply_id, apply_generation, publication_receipt_digest
        ),
    FOREIGN KEY (apply_id, apply_generation, intent_digest)
        REFERENCES manager_apply_intents (
            apply_id, apply_generation, intent_digest
        )
) WITHOUT ROWID, STRICT;

-- Every column but records_lost is immutable.
CREATE TRIGGER IF NOT EXISTS apply_journal_metadata_no_update
BEFORE UPDATE OF
    singleton,
    schema_id,
    schema_version,
    schema_artifact_digest,
    cell_id,
    maximum_apply_intents,
    maximum_fence_attempts,
    maximum_affected_scopes,
    maximum_fence_components,
    maximum_fence_domains,
    maximum_fence_bindings,
    maximum_fence_resources,
    maximum_runtime_convergence_intents,
    maximum_runtime_staged_ready_sets,
    maximum_private_materializations,
    maximum_publication_receipts,
    maximum_fence_release_intents,
    maximum_fence_released_records,
    maximum_terminal_outcomes,
    maximum_main_database_page_image_bytes
ON apply_journal_metadata
BEGIN
    SELECT RAISE(ABORT, 'apply_journal_metadata is immutable');
END;

CREATE TRIGGER IF NOT EXISTS apply_journal_metadata_no_delete
BEFORE DELETE ON apply_journal_metadata
BEGIN
    SELECT RAISE(ABORT, 'apply_journal_metadata is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_intents_no_update
BEFORE UPDATE ON manager_apply_intents
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_intents is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_affected_scopes_no_update
BEFORE UPDATE ON manager_apply_affected_scopes
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_affected_scopes is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_fence_attempts_no_update
BEFORE UPDATE ON manager_apply_fence_attempts
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_fence_attempts is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_fence_acceptances_no_update
BEFORE UPDATE ON manager_apply_fence_acceptances
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_fence_acceptances is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_runtime_convergence_intents_no_update
BEFORE UPDATE ON manager_apply_runtime_convergence_intents
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_runtime_convergence_intents is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_runtime_staged_ready_sets_no_update
BEFORE UPDATE ON manager_apply_runtime_staged_ready_sets
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_runtime_staged_ready_sets is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_private_materializations_no_update
BEFORE UPDATE ON manager_apply_private_materializations
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_private_materializations is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_publication_receipts_no_update
BEFORE UPDATE ON manager_apply_publication_receipts
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_publication_receipts is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_fence_release_intents_no_update
BEFORE UPDATE ON manager_apply_fence_release_intents
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_fence_release_intents is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_fence_released_records_no_update
BEFORE UPDATE ON manager_apply_fence_released_records
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_fence_released_records is immutable');
END;

CREATE TRIGGER IF NOT EXISTS manager_apply_terminal_outcomes_no_update
BEFORE UPDATE ON manager_apply_terminal_outcomes
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_terminal_outcomes is immutable');
END;

-- The release of a failed Apply's held fence and claim: the operator's
-- acknowledgement of a before-effect failure (one attempt), or New's release
-- of any failure (no fence acceptance or fence release request when the
-- Kernel held none; New begins an incomplete attempt again). The terminal
-- failure remains unchanged.
CREATE TABLE IF NOT EXISTS manager_apply_failed_release (
    apply_id INTEGER NOT NULL CHECK (apply_id > 0),
    apply_generation INTEGER NOT NULL CHECK (apply_generation > 0),
    terminal_outcome_digest TEXT NOT NULL,
    fence_acceptance_digest TEXT,
    acknowledgement_request_key BLOB NOT NULL
        CHECK (length(acknowledgement_request_key) = 16),
    acknowledgement_source_label TEXT NOT NULL,
    release_request_encoding TEXT,
    released_fence_encoding TEXT,
    acknowledged INTEGER NOT NULL DEFAULT 0 CHECK (acknowledged IN (0, 1)),
    CHECK (released_fence_encoding IS NULL OR release_request_encoding IS NOT NULL),
    CHECK (acknowledged = 0 OR released_fence_encoding IS NOT NULL
           OR release_request_encoding IS NULL),
    PRIMARY KEY (apply_id, apply_generation),
    FOREIGN KEY (apply_id, apply_generation, terminal_outcome_digest)
        REFERENCES manager_apply_terminal_outcomes
            (apply_id, apply_generation, terminal_outcome_digest),
    FOREIGN KEY (apply_id, apply_generation, fence_acceptance_digest)
        REFERENCES manager_apply_fence_acceptances
            (apply_id, apply_generation, acceptance_digest)
) WITHOUT ROWID, STRICT;

CREATE TRIGGER IF NOT EXISTS manager_apply_failed_release_one_completion
BEFORE UPDATE ON manager_apply_failed_release
WHEN OLD.apply_id IS NOT NEW.apply_id
  OR OLD.apply_generation IS NOT NEW.apply_generation
  OR OLD.terminal_outcome_digest IS NOT NEW.terminal_outcome_digest
  OR OLD.fence_acceptance_digest IS NOT NEW.fence_acceptance_digest
  OR NOT (
      (OLD.released_fence_encoding IS NULL AND NEW.released_fence_encoding IS NULL
       AND OLD.acknowledged = 0 AND NEW.acknowledged = 0)
      OR
      (OLD.acknowledgement_request_key IS NEW.acknowledgement_request_key
       AND OLD.acknowledgement_source_label IS NEW.acknowledgement_source_label
       AND OLD.release_request_encoding IS NEW.release_request_encoding
       AND ((OLD.released_fence_encoding IS NULL AND NEW.released_fence_encoding IS NOT NULL
             AND OLD.acknowledged = 0 AND NEW.acknowledged = 0)
            OR
            (OLD.released_fence_encoding IS NOT NULL
             AND OLD.released_fence_encoding IS NEW.released_fence_encoding
             AND OLD.acknowledged = 0 AND NEW.acknowledged = 1)
            OR
            (OLD.release_request_encoding IS NULL AND NEW.released_fence_encoding IS NULL
             AND OLD.acknowledged = 0 AND NEW.acknowledged = 1)))
  )
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_failed_release permits one release and acknowledgement');
END;
