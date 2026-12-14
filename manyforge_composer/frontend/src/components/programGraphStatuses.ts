import type { NodePresentationStatus } from '../store/composerStore';
import type { CollapsedProgramItem } from '../utils/programCollapse';

type Statuses = Record<string, NodePresentationStatus>;
type NodeWithPresentation = {
  id: string;
  data: { presentation: { status: NodePresentationStatus; collapsedItems?: CollapsedProgramItem[] | null } };
};
type EdgeWithStatus = {
  target: string;
  data?: { targetStatus: NodePresentationStatus };
};

// Items keep their identity unless their own status or a descendant's
// changed, so a collapsed list re-renders only the rows on the changed path.
function applyItemStatuses(items: CollapsedProgramItem[], statuses: Statuses): CollapsedProgramItem[] {
  let changed = false;
  const next = items.map((item) => {
    const status = statuses[item.id] ?? 'idle';
    const children = applyItemStatuses(item.children, statuses);
    if (status === item.status && children === item.children) return item;
    changed = true;
    return { ...item, status, children };
  });
  return changed ? next : items;
}

// Each projector belongs to one stable graph. It reuses every node (and every
// collapsed item) whose displayed status values match the current input.
export function projectNodeStatuses<T extends NodeWithPresentation>(base: T[]): (statuses: Statuses) => T[] {
  let previous: T[] = base;
  return (statuses) => {
    let changed = false;
    const next = previous.map((node) => {
      const { presentation } = node.data;
      const status = statuses[node.id] ?? 'idle';
      const items = presentation.collapsedItems;
      const nextItems = items ? applyItemStatuses(items, statuses) : items;
      if (status === presentation.status && nextItems === items) return node;
      changed = true;
      return {
        ...node,
        data: {
          ...node.data,
          presentation: { ...presentation, status, collapsedItems: nextItems },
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
