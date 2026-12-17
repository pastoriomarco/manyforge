import { readFileSync } from 'node:fs';

import { describe, expect, it } from 'vitest';

import type { ApplyCommandRow, ApplyStepSource, ProgramWorkspaceResponse } from '../types/api';
import { programApplyCommandResult } from '../hooks/useProgramWorkspace';

function workspace(draftId: string, revision: number): ProgramWorkspaceResponse {
  return {
    schemaVersion: 'manyforge.composer_program_workspace.v2',
    authoringWorkspace: {
      workspaceEpoch: 'workspace.epoch.1', workspaceRevision: 7,
      programDraftId: draftId, programDraftRevision: revision,
      deploymentDraftId: 'deployment-draft-1', deploymentDraftRevision: 1,
    },
    draft: {
      draftId,
      draftRevision: revision,
      programLoaded: false,
      authoring: null,
      candidateAvailable: false,
      programRevision: null,
      program: null,
      diagnostics: [],
      formulaReferences: { computedKeys: {}, nodes: {} },
    },
    applicability: {
      applyReady: true,
      unavailableReason: null,
    },
    saved: {
      available: false,
      matchesDraft: false,
      path: null,
      programRevision: null,
    },
    applied: {
      available: false,
      matchesDraft: null,
      programRevision: null,
      unavailableReason: null,
    },
    hasUnsavedChanges: false,
    hasUnappliedChanges: null,
  };
}

// A Program Apply/Revert row that ended succeeded (OD-214); its `applying`
// step names the Manager Apply it started, if any.
function ended(kind: 'program_apply' | 'program_revert', stepSource: ApplyStepSource | null): ApplyCommandRow {
  return {
    kind, requestKey: 'a'.repeat(32), step: stepSource === null ? 'previewing' : 'applying',
    stepSource, components: null, acceptedAtNs: '1',
    end: { outcome: 'succeeded', error: null, finishedAtNs: '2' },
  };
}

describe('Program workspace lifecycle controls', () => {
  it('places one conditional Scene source toggle after the camera controls', () => {
    const viewer = readFileSync(
      new URL('./StructuralViewer.tsx', import.meta.url), 'utf8',
    );
    const scene = readFileSync(
      new URL('./SceneAuthoringWorkspace.tsx', import.meta.url), 'utf8',
    );
    const header = viewer.slice(viewer.indexOf('className="viewer-header-controls"'));
    expect(header.indexOf('className="viewer-tool-strip"'))
      .toBeLessThan(header.indexOf('{sceneSourceControl}'));
    expect(scene).toContain('sceneSourceControl={draftSceneEditable && draftDiffersFromApplied ? (');
    expect(scene).toContain("programController.state.workspace?.hasUnappliedChanges === true");
    expect(scene).toContain('className="viewer-scene-source-toggle"');
    expect(scene).toContain("setSceneSourceChoice(programDraftPreview ? 'applied' : 'draft')");
    expect(scene).toContain("programDraftPreview ? 'Draft Scene' : 'Applied Scene'");
    expect(scene).toContain('robot models and observation status remain from Applied Deployment');
    expect(scene).toContain('Applied Scene: the live cell, read-only while unapplied Draft changes exist.');
    expect(scene).not.toContain('Draft objects · Applied robots');
    // While execution is not Idle the live Scene is shown and the Draft is
    // not previewed.
    expect(scene).toContain('const draftSceneEditable = !executionActive && sceneSourceIsDraft(');
    expect(scene).toContain('const programDraftPreview = !executionActive && sceneSourceIsDraft(');
    expect(scene).toContain('ownerSceneKnown && !executionActive');
  });

  it('wires fenced New, Revert, and Discard with concrete prerequisites', () => {
    const source = readFileSync(
      new URL('./ScenarioActionControls.tsx', import.meta.url),
      'utf8',
    );
    const scenarioSource = readFileSync(
      new URL('./ScenarioDocumentCommands.tsx', import.meta.url),
      'utf8',
    );

    expect(scenarioSource).toContain('New Scenario');
    // New is the server's Apply of the empty cell: one call.
    expect(scenarioSource).toContain("kind === 'new' ? await newScenarioDocument(onRefusal)");
    expect(source).toContain('Revert to saved');
    expect(source).toContain('Discard changes');
    expect(source).toContain('returns to Applied');
    expect(source).toContain('disabled={routes.discard.target === null}');
    expect(source).toContain('disabled={routes.revert.target === null}');
    expect(source).toContain('programActionUnavailableReason');
    expect(source).toContain('deploymentActionUnavailableReason');
    expect(source).toContain('program.discardScenario()');
    expect(source).not.toContain('localStorage');
    expect(source).not.toContain('sendBeacon');
  });

  it('reports pending and failure through the shared workspace controller', () => {
    const source = readFileSync(
      new URL('../hooks/useProgramWorkspace.ts', import.meta.url),
      'utf8',
    );

    expect(source).toContain("'discard'");
    expect(source).toContain('run(`${kind}_scenario_document`');
    expect(source).toContain("'revert'");
    expect(source).toContain('api.programWorkspace.discard(requestFence)');
    expect(source).toContain('api.programWorkspace.revert(requestFence)');
    expect(source).toContain('authoring.unavailableReason');
    const admissionSource = readFileSync(
      new URL('../state/authoringWorkspace.ts', import.meta.url),
      'utf8',
    );
    expect(admissionSource).toContain("snapshot.programCycle.state !== 'idle_after_reset'");
    expect(source).not.toContain('const revert = useCallback((\\n    scenarioId');
    expect(source).toContain("type: 'request_failed'");
    expect(source).toContain('programApplyCommand(\'revert\', () => api.programWorkspace.revert(requestFence)');
    expect(source).not.toContain('pending deployment');
  });

  it('links to exact Applied JSON without rendering the full documents', () => {
    const source = readFileSync(
      new URL('./ProgramRuntimePanel.tsx', import.meta.url),
      'utf8',
    );

    expect(source).toContain('href="/api/program/applied"');
    expect(source).toContain('View Applied Program and Binding (JSON)');
    expect(source).not.toContain('JSON.stringify(state.applied');
  });

  it('reports a Revert that started a Manager Apply with its exact identity', () => {
    const revertedWorkspace = workspace('owner-reverted', 9);
    const reverted = programApplyCommandResult('revert', ended('program_revert',
      { status: 'manager_apply', applyId: 42, applyGeneration: 3 }), revertedWorkspace, '3f9a0123456789ab');

    expect(reverted.workspace).toBe(revertedWorkspace);
    expect(reverted.transitionStatus).toBe('accepted');
    expect(reverted.acceptedApply).toEqual({ applyId: 42, applyGeneration: 3 });
    expect(reverted.message).toContain('Revert accepted (3f9a/apply42)');
  });

  it('reports a no-effect Revert without fabricating an Apply', () => {
    const ownerWorkspace = workspace('owner-no-effect', 4);
    const result = programApplyCommandResult('revert', ended('program_revert', null), ownerWorkspace);

    expect(result.workspace).toBe(ownerWorkspace);
    expect(result.transitionStatus).toBe('reverted');
    expect(result.message).toContain('No owner Apply was issued');
    expect(result.acceptedApply).toBeUndefined();
  });

  it('reports an Apply with no Manager Apply as already applied', () => {
    const ownerWorkspace = workspace('apply-complete', 11);
    const result = programApplyCommandResult('apply', ended('program_apply', null), ownerWorkspace);

    expect(result.workspace).toBe(ownerWorkspace);
    expect(result.transitionStatus).toBe('applied');
    expect(result.message).toContain('Apply completed');
  });

  it('reports an accepted Apply as pending with its exact identity', () => {
    const result = programApplyCommandResult('apply', ended('program_apply',
      { status: 'manager_apply', applyId: 42, applyGeneration: 1 }), workspace('pending-apply', 12), '3f9a0123456789ab');
    expect(result.transitionStatus).toBe('accepted');
    expect(result.acceptedApply).toEqual({ applyId: 42, applyGeneration: 1 });
    expect(result.message).toContain('(3f9a/apply42)');
    expect(result.message).not.toContain('completed');
  });

  it('loads a Scenario through one activation operation with only conditional dirty-work confirmation', () => {
    const source = readFileSync(
      new URL('./ScenarioActionControls.tsx', import.meta.url),
      'utf8',
    );
    const scenarioSource = readFileSync(
      new URL('./ScenarioDocumentCommands.tsx', import.meta.url),
      'utf8',
    );
    expect(source).toContain('Apply this Program Draft to');
    expect(source).toContain('Its Deployment will not change.');
    expect(scenarioSource).toContain('loadScenarioDocument(');
    expect(scenarioSource).not.toContain('loadScenario(');
    expect(source).toContain('programApplyScenarioReason(runtime.state.currentScenario)');
    expect(source).not.toContain('applyDraft(selectedScenario');
    expect(source).not.toContain('Load and Apply Program');
    expect(scenarioSource).toContain('Load replaces the current Scenario and applies its Deployment, Scene and Program.');
    // Load is the server's one Apply of the differences; only discarding Draft changes asks.
    expect(scenarioSource).not.toContain('Replace current unsaved or unapplied Draft changes');
    expect(scenarioSource).toContain('Current unsaved and unapplied Draft changes will be discarded.');
    expect(scenarioSource).not.toContain('Open as Draft only');
    expect(scenarioSource).not.toContain('confirmScenarioDeployment');
    expect(scenarioSource).toContain('The list shows saved metadata, not current readiness.');
    expect(scenarioSource).toContain('The selected Scenario is validated when you load it.');
    expect(scenarioSource).not.toContain('scenarioStatusLabel');
  });

  it('reflects backend idle admission instead of silently dropping UI actions', () => {
    const workspaceSource = readFileSync(
      new URL('./ProgramWorkspace.tsx', import.meta.url),
      'utf8',
    );
    const controlsSource = readFileSync(
      new URL('./ScenarioActionControls.tsx', import.meta.url),
      'utf8',
    );
    expect(workspaceSource).toContain(
      'busy || authoringUnavailable || !mutationAvailable',
    );
    // Failures and transitions stay in the workbench notification rows. A
    // non-Idle cycle is the direct consequence of a Run: it is an editor
    // status beside the canvas, never a notification row.
    const appSource = readFileSync(new URL('../App.tsx', import.meta.url), 'utf8');
    expect(appSource).toContain('authoringUnavailableCause(authoringWorkspace.published, headlessSnapshot)');
    expect(appSource).toContain("authoringCause === 'not_admitted'");
    expect(appSource).not.toContain("authoringCause === 'execution_active'");
    expect(appSource).not.toContain('Authoring waits for Idle');
    expect(workspaceSource).toContain(
      'Run active. Draft inspection remains available; editing waits until all Program motion is stopped or the cycle is Idle.',
    );
    expect(workspaceSource).toContain('Run held with all motion stopped. The Draft is editable');
    expect(workspaceSource).toContain('Authoring unavailable. ${mutationUnavailableReason}');
    expect(workspaceSource).toContain('dismissible: false');
    expect(workspaceSource).toContain('? mutationUnavailableReason');
    // Edits and Discard follow the Draft-edit gate; Apply with a run Resets
    // it first; every other document action requires Idle.
    expect(controlsSource).toContain("programBusyReason ?? program.mutationUnavailableReason");
    expect(controlsSource).toContain('resetApply.unavailableReason() : program.documentUnavailableReason');
    expect(workspaceSource).not.toContain('affect only later runs');
  });
});
