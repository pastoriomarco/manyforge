import { describe, expect, it } from 'vitest';

import {
  DEFAULT_COMPOSER_SETTINGS,
  effectivePointCloudRateHz,
  parseComposerSettings,
} from './composerSettings';

describe('point-cloud rate', () => {
  it('defaults to 5 Hz and is capped at the robot update rate', () => {
    expect(DEFAULT_COMPOSER_SETTINGS.viewer.pointCloudRateHz).toBe(5);
    expect(effectivePointCloudRateHz(5, 30)).toBe(5);
    expect(effectivePointCloudRateHz(30, 10)).toBe(10);
  });

  it('accepts whole rates in 1..30 only', () => {
    const withRate = (pointCloudRateHz: number) => ({
      ...DEFAULT_COMPOSER_SETTINGS,
      viewer: { ...DEFAULT_COMPOSER_SETTINGS.viewer, pointCloudRateHz },
    });
    expect(parseComposerSettings(withRate(30)).viewer.pointCloudRateHz).toBe(30);
    for (const rate of [0, 31, 2.5]) {
      expect(() => parseComposerSettings(withRate(rate))).toThrow('pointCloudRateHz');
    }
  });
});
