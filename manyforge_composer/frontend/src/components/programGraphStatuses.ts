import type { NodePresentationStatus } from '../store/composerStore';
import type { CollapsedProgramItem } from '../utils/programCollapse';
import type { ProgramRunStatus } from '../types/api';
import { IO_OUTPUT_WRITE_DETAIL_TEXT } from '../types/components';
import { sameLookAheadIndicators, type ProgramLookAheadIndicators } from './programLookAhead';

type Statuses = Record<string, NodePresentationStatus>;
type LookAhead = ReadonlyMap<string, ProgramLookAheadIndicators>;
type WriteDetails = ProgramRunStatus['nodeIoWriteDetails'];
type NodeWithPresentation = {
  id: string;
  data: { presentation: {
    status: NodePresentationStatus;
    lookAhead?: ProgramLookAheadIndicators;
    ioWriteDetail?: string;
    collapsedItems?: CollapsedProgramItem[] | null;
  } };
};
type EdgeWithStatus = {
  target: string;
  data?: { targetStatus: NodePresentationStatus };
};

function writeDetailText(details: WriteDetails | undefined, id: string, status: NodePresentationStatus): string | undefined {
  if (status !== 'success' || details === undefined || !Object.hasOwn(details, id)) return undefined;
  return details[id].map((detail) => IO_OUTPUT_WRITE_DETAIL_TEXT[detail]).join(' ');
}

// Items keep their identity unless their own status or a descendant's
// changed, so a collapsed list re-renders only the rows on the changed path.
function applyItemStatuses(
  items: CollapsedProgramItem[], statuses: Statuses, ahead: LookAhead | undefined, writeDetails: WriteDetails | undefined,
): CollapsedProgramItem[] {
  let changed = false;
  const next = items.map((item) => {
    const status = statuses[item.id] ?? 'idle';
    const children = applyItemStatuses(item.children, statuses, ahead, writeDetails);
    const lookAhead = ahead?.get(item.id);
    const ioWriteDetail = writeDetailText(writeDetails, item.id, status);
    if (status === item.status && children === item.children && item.ioWriteDetail === ioWriteDetail
      && sameLookAheadIndicators(item.lookAhead, lookAhead)) return item;
    changed = true;
    return { ...item, status, lookAhead, ioWriteDetail, children };
  });
  return changed ? next : items;
}

// Each projector belongs to one stable graph. It reuses every node (and every
// collapsed item) whose displayed status values match the current input.
export function projectNodeStatuses<T extends NodeWithPresentation>(base: T[]):
  (statuses: Statuses, ahead?: LookAhead, writeDetails?: WriteDetails) => T[] {
  let previous: T[] = base;
  return (statuses, ahead, writeDetails) => {
    let changed = false;
    const next = previous.map((node) => {
      const { presentation } = node.data;
      const status = statuses[node.id] ?? 'idle';
      const items = presentation.collapsedItems;
      const nextItems = items ? applyItemStatuses(items, statuses, ahead, writeDetails) : items;
      const lookAhead = ahead?.get(node.id);
      const ioWriteDetail = writeDetailText(writeDetails, node.id, status);
      if (status === presentation.status && nextItems === items
        && presentation.ioWriteDetail === ioWriteDetail
        && sameLookAheadIndicators(presentation.lookAhead, lookAhead)) return node;
      changed = true;
      return {
        ...node,
        data: {
          ...node.data,
          presentation: { ...presentation, status, lookAhead, ioWriteDetail, collapsedItems: nextItems },
        },
      } as T;
    });
    if (changed) previous = next;
    return previous;
  };
}

export function projectEdgeStatuses<T extends EdgeWithStatus>(base: T[]): (statuses: Statuses) => T[] {
  let previous: T[] = base;
  return (statuses) => {
    let changed = false;
    const next = base.map((edge, index) => {
      const status = statuses[edge.target] ?? 'idle';
      if (previous[index].data?.targetStatus === status) return previous[index];
      changed = true;
      return { ...edge, data: { ...edge.data, targetStatus: status } } as T;
    });
    if (changed) previous = next;
    return previous;
  };
}
