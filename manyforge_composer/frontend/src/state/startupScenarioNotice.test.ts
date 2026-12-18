import { describe, expect, it } from 'vitest';

import { startupScenarioNotices } from './startupScenarioNotice';

describe('refused startup project notice', () => {
  const unconfirmed = {
    path: '/p/cell.scenario', code: 'scenario_load_activation_not_confirmed', reason: null,
  };

  it('renders the code from the catalogue, with the startup project path', () => {
    const [notice] = startupScenarioNotices(unconfirmed);
    expect(notice).toMatchObject({
      severity: 'warning', title: 'Startup project opened; its activation was not confirmed.',
    });
    expect(notice?.message).toContain('The Scenario workspace was replace');
    expect(notice?.message).toContain('Startup project: /p/cell.scenario');
  });

  it('says not opened for a refusal before the workspace commit', () => {
    const [notice] = startupScenarioNotices({ ...unconfirmed, code: 'scenario_new_required' });
    expect(notice?.title).toBe('Startup project was not opened.');
    expect(notice?.message).toBe('A Scenario is still applied. Start a New Scenario, then Load. Startup project: /p/cell.scenario');
    expect(startupScenarioNotices(null)).toEqual([]);
  });
});
