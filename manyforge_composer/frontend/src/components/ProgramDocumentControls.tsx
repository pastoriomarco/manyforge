import type { ScenarioSourceDiagnostic } from '../types/api';
import type { WorkbenchNotice } from '../state/workbenchNotices';

/**
 * The Warnings-panel notice for Scenario sources that changed outside the
 * Program: one notice, withdrawn when there are no diagnostics.
 */
export function scenarioSourceNotices(
  diagnostics: readonly ScenarioSourceDiagnostic[] | null | undefined,
): WorkbenchNotice[] {
  if (diagnostics === null || diagnostics === undefined || diagnostics.length === 0) return [];
  const edited = diagnostics.some((diagnostic) => diagnostic.code === 'edited_outside_manyforge');
  const title = edited
    ? 'Scenario files were edited outside ManyForge.'
    : 'Referenced sources changed since the last Save.';
  return [{
    id: 'program.scenario-sources',
    severity: 'warning',
    domain: 'program_authoring',
    title,
    message: title,
    pinnedLines: [
      ...diagnostics.map((diagnostic) => `${diagnostic.sourceId}: ${diagnostic.message}`),
      'Apply will capture and validate the current source contents.',
    ],
  }];
}
