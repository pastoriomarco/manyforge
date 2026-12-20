import { describe, expect, it } from 'vitest';
import { referenceResult } from './referenceValidation';
import realLane from '../testFixtures/referenceValidationRealLane.fixture.json';

describe('reference validation capture', () => {
  const generation = { workspace_epoch: 'e', workspace_revision: 1, program_draft_id: 'p',
    program_draft_revision: 2, deployment_draft_id: 'd', deployment_draft_revision: 3 };
  const digest = `sha256:${'a'.repeat(64)}`;
  const row = { code: 'frame_missing', location: { document: 'program', path: '/forest/0/parameters/frame',
    node_instance_id: 'move', parameter: 'frame' }, payload: { component_id: 'robot', frame_id: 'tool' } };
  const notice = { code: 'loop_without_wait', location: { document: 'program',
    path: '/forest/1', node_instance_id: 'poll', parameter: null } };
  const response = { reference_validation: { schema_version: 'manyforge.program_reference_validation_response.v3',
    workspace_generation: generation, program_content_digest: digest, diagnostics: [row], total_count: 2, truncated: true,
    notices: [notice], notices_total_count: 3, selector_facts: { components: [], targets: [], signals: [], frames: [], bodies: [], rules: [] } } };
  it('preserves separate notice and diagnostic counts for the same capture', () => {
    expect(referenceResult(response, generation)).toEqual({ issues: [row], total: 2, truncated: true,
      notices: [notice], noticesTotal: 3, selectorFacts: { components: [], targets: [], signals: [], frames: [], bodies: [], rules: [] } });
  });
  it('rejects errors in the notice list and notices with a mismatched count', () => {
    for (const fields of [{ notices: [row] }, { notices_total_count: 0 }]) {
      expect(() => referenceResult({ reference_validation: { ...response.reference_validation, ...fields } }, generation)).toThrow();
    }
  });
  it('accepts a Stop route refusal as one typed error and refuses the retired form', () => {
    const route = (reason: unknown) => ({ capability_id: 'cap', control_binding_id: 'b', control_binding_revision: 'r',
      control_route_id: 'x', stages: [], available: false, reason });
    const withReason = (reason: unknown) => ({ reference_validation: { ...response.reference_validation,
      selector_facts: { ...response.reference_validation.selector_facts, targets: [{
        target: { component_id: 'arm', command_target_id: 'move' }, capabilities: [], source_joint_names: [],
        tcp_entries: [], default_tcp: null, stop_routes: [route(reason)] }] } } });
    const error = { code: 'route_unavailable', details: { key: 'value' }, producer: 'prepared_selector_facts' };
    expect(referenceResult(withReason(error), generation).selectorFacts.targets[0].stop_routes[0].reason).toEqual(error);
    expect(() => referenceResult(withReason({ code: 'route_unavailable', message: 'text', details: {} }), generation)).toThrow();
  });
  it('rejects a stale generation', () => {
    expect(() => referenceResult(response, { ...generation, workspace_revision: 2 })).toThrow();
  });

  // A real Lite 6 + lite_gripper response (trimmed): the gripper's Stop routes are refused.
  it('reads the real-lane facts with the refused gripper Stop routes', () => {
    const live = realLane.reference_validation;
    const result = referenceResult(realLane, live.workspace_generation);
    expect(result.selectorFacts.frames.map((row) => row.reference)).toContainEqual({ component_id: 'lite_gripper', frame_id: 'tcp' });
    expect(result.selectorFacts.targets[0].stop_routes.map((route) => route.reason?.producer))
      .toEqual(['program_reference_validator', 'program_reference_validator']);
    // A refusal without its producer breaks the contract (C18): the whole capture is refused.
    const unproduced = structuredClone(realLane);
    unproduced.reference_validation.selector_facts.targets[0].stop_routes[0].reason!.producer = '';
    expect(() => referenceResult(unproduced, live.workspace_generation)).toThrow(/producer/);
  });
});
