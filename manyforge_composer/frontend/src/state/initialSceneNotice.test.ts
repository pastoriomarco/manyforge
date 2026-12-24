import { describe, expect, it } from 'vitest';

import { ERROR_CATALOG } from '../api/errorCatalog.generated';
import { initialSceneNotice } from './initialSceneNotice';

const failure = (reason: string, details: Record<string, unknown>) => ({
  state: 'failed' as const,
  reason: { code: 'program_scene_preparation_failed', reason, producer: 'program_runner', details },
});

describe('initial scene notice', () => {
  it('renders the whole typed failure from the catalog', () => {
    const notice = initialSceneNotice(failure('link_lost', { attempt: 2 }), () => undefined);
    expect(notice?.title).toBe('Initial scene not loaded');
    expect(notice?.message).toBe(
      `${ERROR_CATALOG.program_scene_preparation_failed[0]}: ${ERROR_CATALOG.link_lost[0]} (Attempt: 2)`,
    );
    expect(initialSceneNotice(null, () => undefined)).toBeNull();
  });

  it('keeps two failures with one code apart by their reason and details', () => {
    const first = initialSceneNotice(failure('link_lost', {}), () => undefined)?.message;
    const second = initialSceneNotice(failure('selection_stale', {}), () => undefined)?.message;
    const third = initialSceneNotice(failure('selection_stale', { attempt: 3 }), () => undefined)?.message;
    expect(new Set([first, second, third]).size).toBe(3);
  });
});
