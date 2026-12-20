import type { ScenarioSourceDiagnostic } from '../types/api';
import type { WorkbenchNotice } from '../state/workbenchNotices';

/**
 * The Warnings-panel notice for Scenario sources that changed outside the
 * Program: one notice, withdrawn when there are no diagnostics. It blocks
 * nothing, so it can be acknowledged; its id names the exact changes, so a
 * different change shows again after an acknowledgement.
 */
export function scenarioSourceNotices(
  diagnostics: readonly ScenarioSourceDiagnostic[] | null | undefined,
): WorkbenchNotice[] {
  if (diagnostics === null || diagnostics === undefined || diagnostics.length === 0) return [];
  const edited = diagnostics.some((diagnostic) => diagnostic.code === 'edited_outside_manyforge');
  const title = edited
    ? 'Scenario files were edited outside ManyForge.'
    : 'Referenced sources changed since the last Save.';
  const lines = diagnostics.map((diagnostic) => `${diagnostic.sourceId}: ${diagnostic.message}`);
  return [{
    id: `program.scenario-sources:${[...lines].sort().join('|')}`,
    severity: 'warning',
    domain: 'program_authoring',
    acknowledgeable: true,
    title,
    message: 'The next Save records the current contents; Apply captures and validates them.',
    pinnedLines: lines,
  }];
}
