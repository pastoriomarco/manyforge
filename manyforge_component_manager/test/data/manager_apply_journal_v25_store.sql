-- A v25 Manager Apply journal written by ManyForge 0.4.2 (git tag v0.4.2):
-- built from v0.4.2 in the manyforge-ros build container, the store was
-- written through the 0.4.2 SqliteManagerApplyJournal API (the v0.4.2
-- test fixtures EnsureSucceededApply, a failed Apply with a typed cause of
-- another code, a failed Apply whose cause is the failure itself,
-- an accepted Apply with a parent authoring claim) and reopened by 0.4.2,
-- which verified every digest; then dumped with Python sqlite3 iterdump.
-- Every digest below was computed by 0.4.2. Do not edit by hand.
BEGIN TRANSACTION;
CREATE TABLE apply_journal_metadata (
    singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
    schema_id TEXT NOT NULL,
    schema_version INTEGER NOT NULL CHECK (schema_version = 25),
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
INSERT INTO "apply_journal_metadata" VALUES(1,'manyforge.internal.component-manager.apply-journal.v25',25,'sha256:1013b8f5bcb43ff260d87931c6b6e790c11cd6a09902b9d7cf83397afb8a7c7a','cell-1',256,256,256,128,64,128,384,256,4096,256,256,256,256,256,67108864,0);
CREATE TABLE manager_apply_affected_scopes (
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
INSERT INTO "manager_apply_affected_scopes" VALUES(1,1,'sha256:d63ad2f41d89e9c615264428abb9723f6ca5d12806a57089ca9ed2c43febd352','1;7:robot-1','5;3:arm1:19:domain-r11:19:domain-r2','5;7:arm-jtc1:110:binding-r11:110:binding-r2','2;7:joint-17:joint-2','reject_if_affected_busy','sha256:0ad8a1f356a90d38cdbf427537ff31246a6918e195155c82ef1275cf7f0ed7de','{"api_version":"manyforge.apply-component-delta.v1","attachment_changed_components":[],"components":[],"shared_scene_projection_changed":false}');
INSERT INTO "manager_apply_affected_scopes" VALUES(3,1,'sha256:3614b891e230b0b4d78d1414d19560eb8367f5d291167a9dc71ce798bddcb2b1','1;7:robot-1','5;3:arm1:19:domain-r11:19:domain-r2','5;7:arm-jtc1:110:binding-r11:110:binding-r2','2;7:joint-17:joint-2','reject_if_affected_busy','sha256:d70c528a4ba20d15982da7237a97309998a35334e8dbda81313d8c12b2faf9f8','{"api_version":"manyforge.apply-component-delta.v1","attachment_changed_components":[],"components":[],"shared_scene_projection_changed":false}');
CREATE TABLE manager_apply_failed_release (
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
CREATE TABLE manager_apply_fence_acceptances (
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
INSERT INTO "manager_apply_fence_acceptances" VALUES(1,1,'sha256:ccc79e15836095cf5885db7a96215bca69c33ba21c9fd8bf3cd666d22d498ff8','fence-0',5,'1;7:robot-1','5;3:arm1:19:domain-r11:19:domain-r2','5;7:arm-jtc1:110:binding-r11:110:binding-r2','2;7:joint-17:joint-2',123456789,'accepted_new','sha256:34a421eb4c15210f787390a4585d23d5efd43693e8ebff99901dfa31f1a4f1ec');
INSERT INTO "manager_apply_fence_acceptances" VALUES(3,1,'sha256:5269ca1ff06cb0fffc361a60650cf09e4e85ae37c3e307e0875665f2bfda6ca8','fence-3',5,'1;7:robot-1','5;3:arm1:19:domain-r11:19:domain-r2','5;7:arm-jtc1:110:binding-r11:110:binding-r2','2;7:joint-17:joint-2',123456789,'accepted_new','sha256:6b6dd8f4870f5fb8505c71fec2b3c5d74728a3b37785515f41e57c62803af7f3');
CREATE TABLE manager_apply_fence_attempts (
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
INSERT INTO "manager_apply_fence_attempts" VALUES(1,1,'sha256:d63ad2f41d89e9c615264428abb9723f6ca5d12806a57089ca9ed2c43febd352','sha256:0ad8a1f356a90d38cdbf427537ff31246a6918e195155c82ef1275cf7f0ed7de',X'40000000000000010000000000000001','component-manager-test','1;7:robot-1','5;3:arm1:19:domain-r11:19:domain-r2','5;7:arm-jtc1:110:binding-r11:110:binding-r2','2;7:joint-17:joint-2','reject_if_affected_busy','predecessor-bundle','predecessor-graph',11,4,'3;3:arm15:trajectory-mode1:3','apply configuration transition','sha256:ccc79e15836095cf5885db7a96215bca69c33ba21c9fd8bf3cd666d22d498ff8');
INSERT INTO "manager_apply_fence_attempts" VALUES(3,1,'sha256:3614b891e230b0b4d78d1414d19560eb8367f5d291167a9dc71ce798bddcb2b1','sha256:d70c528a4ba20d15982da7237a97309998a35334e8dbda81313d8c12b2faf9f8',X'40000000000000010000000000000003','component-manager-test','1;7:robot-1','5;3:arm1:19:domain-r11:19:domain-r2','5;7:arm-jtc1:110:binding-r11:110:binding-r2','2;7:joint-17:joint-2','reject_if_affected_busy','predecessor-bundle','predecessor-graph',11,4,'3;3:arm15:trajectory-mode1:3','apply configuration transition','sha256:5269ca1ff06cb0fffc361a60650cf09e4e85ae37c3e307e0875665f2bfda6ca8');
CREATE TABLE manager_apply_fence_release_intents (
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
INSERT INTO "manager_apply_fence_release_intents" VALUES(1,1,'sha256:c9affa6b10df4869941bfa3b5c659204de55452f374410df4f4523a1fb1aa958','sha256:34a421eb4c15210f787390a4585d23d5efd43693e8ebff99901dfa31f1a4f1ec','1;662:25;14:kernel-runtime14:kernel-epoch-171:sha256:22222222222222222222222222222222222222222222222222222222222222224:10001:11:17:fence-01:511:1;7:robot-135:5;3:arm1:19:domain-r11:19:domain-r243:5;7:arm-jtc1:110:binding-r11:110:binding-r220:2;7:joint-17:joint-22:1215:candidate-graph18:candidate-bundle-115:candidate-graph71:sha256:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd1:871:sha256:22222222222222222222222222222222222222222222222222222222222222224:100071:sha256:111111111111111111111111111111111111111111111111111111111111111131:3;3:arm18:trajectory-mode-v21:41:01:071:sha256:1111111111111111111111111111111111111111111111111111111111111111','sha256:c04b53d5f37a45311d716802849b166ca4465682158b56df2fbc908cd87a7952');
CREATE TABLE manager_apply_fence_released_records (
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
INSERT INTO "manager_apply_fence_released_records" VALUES(1,1,'sha256:c04b53d5f37a45311d716802849b166ca4465682158b56df2fbc908cd87a7952','8;668:1;662:25;14:kernel-runtime14:kernel-epoch-171:sha256:22222222222222222222222222222222222222222222222222222222222222224:10001:11:17:fence-01:511:1;7:robot-135:5;3:arm1:19:domain-r11:19:domain-r243:5;7:arm-jtc1:110:binding-r11:110:binding-r220:2;7:joint-17:joint-22:1215:candidate-graph18:candidate-bundle-115:candidate-graph71:sha256:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd1:871:sha256:22222222222222222222222222222222222222222222222222222222222222224:100071:sha256:111111111111111111111111111111111111111111111111111111111111111131:3;3:arm18:trajectory-mode-v21:41:01:071:sha256:111111111111111111111111111111111111111111111111111111111111111114:kernel-runtime14:kernel-epoch-171:sha256:22222222222222222222222222222222222222222222222222222222222222224:10009:98765432112:accepted_new71:sha256:2222222222222222222222222222222222222222222222222222222222222222','sha256:4999bd6fec8ad5f66e34ebba07a0ea8ed1bd65e26a72705c2eb65d1eb3bc1b4e');
CREATE TABLE manager_apply_intents (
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
        ),
    CHECK (
        (expected_admission_generation IS NOT NULL)
        <> (parent_authoring_claim IS NOT NULL)
    ),
    PRIMARY KEY (apply_id, apply_generation),
    UNIQUE (request_key),
    UNIQUE (apply_id, apply_generation, intent_digest),
    UNIQUE (accepted_sequence)
) WITHOUT ROWID, STRICT;
INSERT INTO "manager_apply_intents" VALUES(1,1,X'40000000000000010000000000000001','component-manager-test','predecessor-bundle','predecessor-graph','sha256:abababababababababababababababababababababababababababababababab',7,'sha256:1111111111111111111111111111111111111111111111111111111111111111','candidate-bundle-1','candidate-graph','sha256:1414141414141414141414141414141414141414141414141414141414141414','sha256:1515151515151515151515151515151515151515151515151515151515151515','sha256:2222222222222222222222222222222222222222222222222222222222222222','sha256:1616161616161616161616161616161616161616161616161616161616161616','{"schema_version":"test.prepared_activation_receipt.v1"}',7,NULL,'preserve','sha256:d63ad2f41d89e9c615264428abb9723f6ca5d12806a57089ca9ed2c43febd352',1);
INSERT INTO "manager_apply_intents" VALUES(2,1,X'40000000000000010000000000000002','component-manager-test','predecessor-bundle','predecessor-graph','sha256:abababababababababababababababababababababababababababababababab',7,'sha256:1111111111111111111111111111111111111111111111111111111111111111','candidate-bundle-1','candidate-graph','sha256:1414141414141414141414141414141414141414141414141414141414141414','sha256:1515151515151515151515151515151515151515151515151515151515151515','sha256:2222222222222222222222222222222222222222222222222222222222222222','sha256:1616161616161616161616161616161616161616161616161616161616161616','{"schema_version":"test.prepared_activation_receipt.v1"}',7,NULL,'preserve','sha256:05a794667c368bf1df26f898b34dfc444e5d6b73f740c258b310138e361d71d3',2);
INSERT INTO "manager_apply_intents" VALUES(3,1,X'40000000000000010000000000000003','component-manager-test','predecessor-bundle','predecessor-graph','sha256:abababababababababababababababababababababababababababababababab',7,'sha256:1111111111111111111111111111111111111111111111111111111111111111','candidate-bundle-1','candidate-graph','sha256:1414141414141414141414141414141414141414141414141414141414141414','sha256:1515151515151515151515151515151515151515151515151515151515151515','sha256:2222222222222222222222222222222222222222222222222222222222222222','sha256:1616161616161616161616161616161616161616161616161616161616161616','{"schema_version":"test.prepared_activation_receipt.v1"}',NULL,X'4D46434133000000000000001663656C6C5F61646D697373696F6E5F61637175697265010000000000000001000000000000000C004000000000000002000000000000000100000000000000070000000000000000000000000000000000000000000000000000030000000000000007000000000000002A','preserve','sha256:3614b891e230b0b4d78d1414d19560eb8367f5d291167a9dc71ce798bddcb2b1',4);
INSERT INTO "manager_apply_intents" VALUES(4,1,X'40000000000000010000000000000004','component-manager-test','predecessor-bundle','predecessor-graph','sha256:abababababababababababababababababababababababababababababababab',7,'sha256:1111111111111111111111111111111111111111111111111111111111111111','candidate-bundle-1','candidate-graph','sha256:1414141414141414141414141414141414141414141414141414141414141414','sha256:1515151515151515151515151515151515151515151515151515151515151515','sha256:2222222222222222222222222222222222222222222222222222222222222222','sha256:1616161616161616161616161616161616161616161616161616161616161616','{"schema_version":"test.prepared_activation_receipt.v1"}',7,NULL,'preserve','sha256:43f6adab570a0ed7a04b8a3e7a4b2a8465647edeeb44ae993415e4582174c2c1',3);
CREATE TABLE manager_apply_private_materializations (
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
INSERT INTO "manager_apply_private_materializations" VALUES(1,1,'sha256:2222222222222222222222222222222222222222222222222222222222222222','candidate-bundle-1','candidate-graph','sha256:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd',8,'sha256:2222222222222222222222222222222222222222222222222222222222222222','sha256:2222222222222222222222222222222222222222222222222222222222222222',512,'sha256:8ab286e1a03f615cbde07965048eea732619f965148522d73611bea6ef6777b2');
CREATE TABLE manager_apply_publication_receipts (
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
INSERT INTO "manager_apply_publication_receipts" VALUES(1,1,'candidate-bundle-1','candidate-graph','sha256:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd',8,'sha256:2222222222222222222222222222222222222222222222222222222222222222',999,'sha256:8ab286e1a03f615cbde07965048eea732619f965148522d73611bea6ef6777b2',1000,'sha256:1111111111111111111111111111111111111111111111111111111111111111','sha256:c9affa6b10df4869941bfa3b5c659204de55452f374410df4f4523a1fb1aa958');
CREATE TABLE manager_apply_runtime_convergence_intents (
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
INSERT INTO "manager_apply_runtime_convergence_intents" VALUES(1,1,'sha256:d63ad2f41d89e9c615264428abb9723f6ca5d12806a57089ca9ed2c43febd352','candidate-bundle-1','candidate-graph','sha256:34a421eb4c15210f787390a4585d23d5efd43693e8ebff99901dfa31f1a4f1ec',3,'sha256:1111111111111111111111111111111111111111111111111111111111111111','0;','sha256:82e86d8d12253e9f21ba876039ba7d5bf4ea444649913e0254967a2a6decc22f');
CREATE TABLE manager_apply_runtime_staged_ready_sets (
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
INSERT INTO "manager_apply_runtime_staged_ready_sets" VALUES(1,1,1,'sha256:82e86d8d12253e9f21ba876039ba7d5bf4ea444649913e0254967a2a6decc22f',3,'sha256:1111111111111111111111111111111111111111111111111111111111111111',101,'0;','sha256:ed86b19e1271d8d3cc361cdaba42fe0bb803c552a767a496bf574cdde3129bfc');
CREATE TABLE manager_apply_terminal_outcomes (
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
    failure_code TEXT,
    failure_message TEXT,
    effect_disposition TEXT
        CHECK (
            effect_disposition IS NULL
            OR effect_disposition IN ('known', 'unknown')
        ),
    cause_code TEXT,
    cause_details TEXT,
    producer TEXT,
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
            AND failure_code IS NULL
            AND failure_message IS NULL
            AND effect_disposition IS NULL
            AND cause_code IS NULL
            AND cause_details IS NULL
            AND producer IS NULL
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
            AND failure_code IS NOT NULL
            AND failure_message IS NOT NULL
            AND effect_disposition IS NOT NULL
            AND cause_code IS NOT NULL
            AND cause_details IS NOT NULL
            AND producer IS NOT NULL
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
INSERT INTO "manager_apply_terminal_outcomes" VALUES(1,1,'sha256:4999bd6fec8ad5f66e34ebba07a0ea8ed1bd65e26a72705c2eb65d1eb3bc1b4e','sha256:c9affa6b10df4869941bfa3b5c659204de55452f374410df4f4523a1fb1aa958','sha256:c9affa6b10df4869941bfa3b5c659204de55452f374410df4f4523a1fb1aa958','candidate-bundle-1','candidate-graph','sha256:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd',8,'sha256:2222222222222222222222222222222222222222222222222222222222222222',NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,'succeeded','sha256:effbe90b35502797139de177acb9ee3af40b4008b80b1e2e05987ba8abd05521');
INSERT INTO "manager_apply_terminal_outcomes" VALUES(2,1,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,'sha256:05a794667c368bf1df26f898b34dfc444e5d6b73f740c258b310138e361d71d3','accepted','apply_admission_failed','Kernel rejected Manager Apply admission: stale_generation: moved','known','stale_generation','8:odd=key:=23:value
with=separators:9
6:reason=25:expected_generation_stale
','kernel','before_effect','failed','sha256:36d4e6a37f6db8f017e403ca82a2d1df60ffbd91d598d4868cb0f836348e457f');
INSERT INTO "manager_apply_terminal_outcomes" VALUES(4,1,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,'sha256:43f6adab570a0ed7a04b8a3e7a4b2a8465647edeeb44ae993415e4582174c2c1','accepted','apply_fence_acquire_failed','Kernel refused the configuration fence','known','apply_fence_acquire_failed','','kernel','before_effect','failed','sha256:069538c4d0b93ac67203f5571b5c471c9d19b904646a84160296c1a12753b22a');
CREATE TRIGGER apply_journal_metadata_no_update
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
CREATE TRIGGER apply_journal_metadata_no_delete
BEFORE DELETE ON apply_journal_metadata
BEGIN
    SELECT RAISE(ABORT, 'apply_journal_metadata is immutable');
END;
CREATE TRIGGER manager_apply_intents_no_update
BEFORE UPDATE ON manager_apply_intents
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_intents is immutable');
END;
CREATE TRIGGER manager_apply_affected_scopes_no_update
BEFORE UPDATE ON manager_apply_affected_scopes
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_affected_scopes is immutable');
END;
CREATE TRIGGER manager_apply_fence_attempts_no_update
BEFORE UPDATE ON manager_apply_fence_attempts
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_fence_attempts is immutable');
END;
CREATE TRIGGER manager_apply_fence_acceptances_no_update
BEFORE UPDATE ON manager_apply_fence_acceptances
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_fence_acceptances is immutable');
END;
CREATE TRIGGER manager_apply_runtime_convergence_intents_no_update
BEFORE UPDATE ON manager_apply_runtime_convergence_intents
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_runtime_convergence_intents is immutable');
END;
CREATE TRIGGER manager_apply_runtime_staged_ready_sets_no_update
BEFORE UPDATE ON manager_apply_runtime_staged_ready_sets
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_runtime_staged_ready_sets is immutable');
END;
CREATE TRIGGER manager_apply_private_materializations_no_update
BEFORE UPDATE ON manager_apply_private_materializations
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_private_materializations is immutable');
END;
CREATE TRIGGER manager_apply_publication_receipts_no_update
BEFORE UPDATE ON manager_apply_publication_receipts
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_publication_receipts is immutable');
END;
CREATE TRIGGER manager_apply_fence_release_intents_no_update
BEFORE UPDATE ON manager_apply_fence_release_intents
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_fence_release_intents is immutable');
END;
CREATE TRIGGER manager_apply_fence_released_records_no_update
BEFORE UPDATE ON manager_apply_fence_released_records
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_fence_released_records is immutable');
END;
CREATE TRIGGER manager_apply_terminal_outcomes_no_update
BEFORE UPDATE ON manager_apply_terminal_outcomes
BEGIN
    SELECT RAISE(ABORT, 'manager_apply_terminal_outcomes is immutable');
END;
CREATE TRIGGER manager_apply_failed_release_one_completion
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
COMMIT;
PRAGMA application_id = 1296450128;
PRAGMA user_version = 25;
