import type { NoticeHistoryRef } from './workbenchNotices';

/**
 * Opens Runtime / history filtered from another surface (a structured error's
 * "details in History"). The App opens the runtime panel; the panel, once
 * mounted, takes the pending request and shows History with its filter.
 */
const OPEN_HISTORY_EVENT = 'manyforge:open-history';

let pending: NoticeHistoryRef | null = null;

export function requestOpenHistory(filter: NoticeHistoryRef): void {
  pending = filter;
  globalThis.dispatchEvent?.(new CustomEvent(OPEN_HISTORY_EVENT));
}

/** Subscribe; returns the unsubscribe function (for a `useEffect`). */
export function onOpenHistoryRequest(open: () => void): () => void {
  globalThis.addEventListener?.(OPEN_HISTORY_EVENT, open);
  return () => globalThis.removeEventListener?.(OPEN_HISTORY_EVENT, open);
}

/** The pending request, if any; taking it clears it. */
export function takeOpenHistoryRequest(): NoticeHistoryRef | null {
  const request = pending;
  pending = null;
  return request;
}
