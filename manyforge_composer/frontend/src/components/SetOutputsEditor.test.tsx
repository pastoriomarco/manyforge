import { act } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { afterEach, describe, expect, it, vi } from 'vitest';

import type { JsonValue } from '../types/api';
import { reactPropsHost } from '../test/reactPropsHost';
import { SetOutputsEditor, type OutputSignalChoice } from './SetOutputsEditor';

const ref = (component_id: string, signal_name: string) => ({ component_id, signal_name });
const choices: OutputSignalChoice[] = [
  { value: ref('bank', 'clamp'), label: 'bank · clamp' },
  { value: ref('bank', 'lamp'), label: 'bank · lamp' },
  { value: ref('bank', 'door'), label: 'bank · door', reason: 'Missing io.gpio.set_output' },
  { value: ref('cell', 'horn'), label: 'cell · horn' },
];

afterEach(() => vi.unstubAllGlobals());

describe('SetOutputsEditor', () => {
  it('shows each row, its typed problem and the choices one device allows', () => {
    const html = renderToStaticMarkup(
      <SetOutputsEditor
        value={[
          { signal: ref('bank', 'clamp'), value: true },
          { signal: ref('cell', 'horn'), value: false },
          { signal: ref('bank', 'gone'), value: true },
        ]}
        choices={choices}
        disabled={false}
        onCommit={() => undefined}
      />,
    );
    expect(html).toContain('aria-label="Output 1 signal"');
    expect(html).toContain('io_outputs_several_devices: output cell/horn is not on bank');
    expect(html).toContain('bank · gone · unavailable in the current Draft candidate');
    expect(html).toContain('bank · door · Missing io.gpio.set_output');
    expect(html).toContain('cell · horn · Not on bank: one Set outputs writes outputs of one device.');
    expect(html).toContain('bank · clamp · Already in this list.');
  });

  it('adds, changes and removes rows, keeping at least one', async () => {
    const onCommit = vi.fn();
    const onInvalidChange = vi.fn();
    const { host, find } = reactPropsHost();
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    const render = (value: JsonValue | undefined) => act(() => root.render(
      <SetOutputsEditor value={value} choices={choices} disabled={false}
        onCommit={onCommit} onInvalidChange={onInvalidChange} />,
    ));
    const control = (label: string) => find((props) => props['aria-label'] === label);
    const key = (component: string, name: string) => JSON.stringify([component, name]);
    try {
      await render(undefined);
      await act(() => control('Add output').onChange?.({ target: { value: key('bank', 'clamp') } }));
      expect(onCommit).toHaveBeenLastCalledWith([{ signal: ref('bank', 'clamp'), value: false }]);
      await render([{ signal: ref('bank', 'clamp'), value: false }]);
      expect(control('Remove output 1').disabled).toBe(true);
      // Another device and an unavailable output are not added.
      await act(() => control('Add output').onChange?.({ target: { value: key('cell', 'horn') } }));
      await act(() => control('Add output').onChange?.({ target: { value: key('bank', 'door') } }));
      expect(onCommit).toHaveBeenCalledTimes(1);
      await act(() => control('Add output').onChange?.({ target: { value: key('bank', 'lamp') } }));
      expect(onCommit).toHaveBeenLastCalledWith([
        { signal: ref('bank', 'clamp'), value: false }, { signal: ref('bank', 'lamp'), value: false },
      ]);
      await render([{ signal: ref('bank', 'clamp'), value: false }, { signal: ref('bank', 'lamp'), value: false }]);
      await act(() => control('Output 2 value').onChange?.({ target: { value: 'true' } }));
      expect(onCommit).toHaveBeenLastCalledWith([
        { signal: ref('bank', 'clamp'), value: false }, { signal: ref('bank', 'lamp'), value: true },
      ]);
      await act(() => control('Remove output 1').onClick?.());
      expect(onCommit).toHaveBeenLastCalledWith([{ signal: ref('bank', 'lamp'), value: false }]);
      await render([{ signal: ref('bank', 'clamp'), value: true }, { signal: ref('bank', 'clamp'), value: false }]);
      expect(onInvalidChange).toHaveBeenLastCalledWith('io_output_named_twice: output bank/clamp is named twice.');
    } finally {
      await act(() => root.unmount());
    }
  });
});
