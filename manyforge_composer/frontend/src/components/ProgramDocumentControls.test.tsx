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
      acknowledgeable: true,
      title: 'Scenario files were edited outside ManyForge.',
      message: 'The next Save records the current contents; Apply captures and validates them.',
      pinnedLines: ['member:program.yaml: Edited outside ManyForge since the last Save'],
    });
  });

  it('names the exact changes in its id, so a different change shows again after an acknowledgement', () => {
    const change = (sourceId: string) => ({
      code: 'scenario_source_changed',
      sourceId,
      message: 'Referenced source content changed',
    }) as ScenarioSourceDiagnostic;
    const [one] = scenarioSourceNotices([change('component:arm:urdf')]);
    const [same] = scenarioSourceNotices([change('component:arm:urdf')]);
    const [two] = scenarioSourceNotices([change('component:arm:urdf'), change('component:gripper:urdf')]);
    expect(same.id).toBe(one.id);
    expect(two.id).not.toBe(one.id);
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
