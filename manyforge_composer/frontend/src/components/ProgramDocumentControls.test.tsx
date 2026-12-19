import { describe, expect, it } from 'vitest';

import type { ScenarioSourceDiagnostic } from '../types/api';
import { scenarioSourceNotices } from './ProgramDocumentControls';

describe('scenarioSourceNotices', () => {
  it('warns that Scenario files were edited outside ManyForge', () => {
    const [notice] = scenarioSourceNotices([{
      code: 'edited_outside_manyforge',
      sourceId: 'member:program.yaml',
      message: 'Edited outside ManyForge since the last Save',
    }] as ScenarioSourceDiagnostic[]);
    expect(notice).toMatchObject({
      severity: 'warning',
      domain: 'program_authoring',
      title: 'Scenario files were edited outside ManyForge.',
      pinnedLines: [
        'member:program.yaml: Edited outside ManyForge since the last Save',
        'Apply will capture and validate the current source contents.',
      ],
    });
  });

  it('keeps the referenced-source title for source changes only and withdraws when empty', () => {
    const [notice] = scenarioSourceNotices([{
      code: 'scenario_source_changed',
      sourceId: 'component:arm:urdf',
      message: 'Referenced source content changed',
    }] as ScenarioSourceDiagnostic[]);
    expect(notice.title).toBe('Referenced sources changed since the last Save.');
    expect(scenarioSourceNotices([])).toEqual([]);
  });
});
