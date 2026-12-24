import { act } from 'react';
import { afterEach, expect, it, vi } from 'vitest';

import { useHistoryFollow } from './ExecutionHistoryPanel';

afterEach(() => {
  vi.unstubAllGlobals();
});

// Minimal React DOM host (see state/workbenchNotices.brief.test.tsx).
function stubDom() {
  const node = (tag: string): Record<string, unknown> => ({
    nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(),
    namespaceURI: 'http://www.w3.org/1999/xhtml', ownerDocument: document, style: {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
    setAttribute: () => undefined, removeAttribute: () => undefined,
  });
  const document: Record<string, unknown> = {
    nodeType: 9, activeElement: null, defaultView: {}, hidden: false,
    addEventListener: () => undefined, removeEventListener: () => undefined,
  };
  document.createElement = node;
  document.documentElement = node('html');
  const window = {
    document, HTMLIFrameElement: class {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    setTimeout: globalThis.setTimeout, clearTimeout: globalThis.clearTimeout,
  };
  document.defaultView = window;
  vi.stubGlobal('window', window);
  vi.stubGlobal('document', document);
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
  return { host: node('div'), document };
}

it('follows new marks, coalesces bursts during reads and skips hidden or inactive views', async () => {
  const { host, document } = stubDom();
  let visible = () => {};
  document.addEventListener = (name: string, handler: () => void) => {
    if (name === 'visibilitychange') visible = handler;
  };
  let finish = () => {};
  const read = vi.fn((_query: unknown, mark: { lastSequence: number }, _signal: AbortSignal) =>
    new Promise<void>((resolve) => { finish = resolve; void mark; }));
  function Probe({ sequence, active }: { sequence: number; active: boolean }) {
    useHistoryFollow(active ? { limit: 32 } : null,
      { applicationStartId: '0123456789abcdef', lastSequence: sequence }, read);
    return null;
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const render = (sequence: number, active = true) => act(() => {
    root.render(<Probe sequence={sequence} active={active} />);
  });
  await render(1);
  await render(5);
  await render(12);
  expect(read).toHaveBeenCalledTimes(1);
  await act(async () => { finish(); });
  expect(read.mock.calls.map(call => call[1].lastSequence)).toEqual([1, 12]);
  await act(async () => { finish(); });
  await render(12);
  document.hidden = true;
  await render(17);
  expect(read).toHaveBeenCalledTimes(2);
  document.hidden = false;
  await act(async () => { visible(); });
  expect(read).toHaveBeenCalledTimes(3);
  await render(19, false);
  expect(read.mock.calls[2]?.[2].aborted).toBe(true);
  await act(async () => { finish(); });
  expect(read).toHaveBeenCalledTimes(3);
  await act(async () => { root.unmount(); });
});
