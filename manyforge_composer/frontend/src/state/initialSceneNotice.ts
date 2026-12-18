import type { TypedError } from '../types/components';
import { structuredErrorText, typedErrorDisplay } from './structuredError';
import type { WorkbenchNotice } from './workbenchNotices';

export function initialSceneNotice(
  failure: { state: 'failed' | 'unknown'; reason: TypedError } | null,
  openResetReload: () => void,
): WorkbenchNotice | null {
  if (failure === null) return null;
  return {
    id: 'initial-scene-not-loaded', severity: 'error', domain: 'activation',
    title: failure.state === 'unknown' ? 'Initial scene may be incomplete' : 'Initial scene not loaded',
    message: structuredErrorText(typedErrorDisplay(failure.reason, null)),
    actions: [{ id: 'reset-reload-scene', label: 'Reset → reload initial scene', run: openResetReload }],
  };
}
