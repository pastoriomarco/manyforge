import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';

import { EmptyProgramWarning, ReloadInitialSceneOption, ResetsRunWarning } from './ScenarioActionControls';

function option(patch: Partial<Parameters<typeof ReloadInitialSceneOption>[0]> = {}) {
  return renderToStaticMarkup(
    <ReloadInitialSceneOption
      action="apply" resetsRun={false} checked={false} onChange={vi.fn()} {...patch}
    />,
  );
}

describe('Reload initial scene in the Apply and Revert confirmation', () => {
  it('is unchecked by default and says that it performs a Reset, as the Reset dialog lists it', () => {
    const markup = option();
    expect(markup).toContain('name="reloadInitialScene"');
    expect(markup).not.toContain('checked=""');
    expect(markup).toContain('Reload initial scene');
    expect(markup).toContain('After the Apply, a Reset reloads the initial scene.');
    expect(markup).toContain('Scene objects, including carried ones, are replaced by the Program&#x27;s initial Scene.');
    expect(markup).not.toContain('Persistent keys');
    expect(markup).not.toContain('Robot positions stay as they are.');
  });

  it('names what stays when checked; stored values are not reset (OD-393)', () => {
    const markup = option({ checked: true });
    expect(markup).toContain('checked=""');
    expect(markup).not.toContain('Persistent keys');
    expect(markup).not.toContain('Stored values reset');
    expect(markup).toContain('Robot positions stay as they are.');
  });

  it('says a second Reset follows the run\'s Reset, for Apply and Revert alike', () => {
    expect(option({ resetsRun: true })).toContain('After the Apply, a second Reset reloads the initial scene.');
    expect(option({ action: 'revert' })).toContain('After the Revert, a Reset reloads the initial scene.');
  });

  it('warns that a Revert Resets the current run, as Apply does', () => {
    expect(renderToStaticMarkup(<ResetsRunWarning action="revert" />))
      .toContain('Reverting Resets the current run.');
    expect(renderToStaticMarkup(<ResetsRunWarning />)).toContain('exactly this Draft is Applied.');
  });
});

describe('empty Program warning', () => {
  it('names the removed Program and, for a Deployment Apply, the Scene and attached parts', () => {
    const markup = renderToStaticMarkup(
      <EmptyProgramWarning clearsScene carriedParts={[{ sceneResourceId: 'part_1', componentId: 'arm' }]} />,
    );
    expect(markup).toContain('the applied Program is removed');
    expect(markup).toContain('Every object is removed from the Scene.');
    expect(markup).toContain('part_1 (on arm)');
  });

  it('keeps the Scene for a Program-only Apply', () => {
    const markup = renderToStaticMarkup(<EmptyProgramWarning />);
    expect(markup).toContain('The Scene does not change.');
    expect(markup).not.toContain('Attached parts');
  });
});
