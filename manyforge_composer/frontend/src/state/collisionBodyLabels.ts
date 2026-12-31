import { createContext } from 'react';
import type { LogicalSceneObject, SourceModelProjection } from '../types/api';
import { previewBodyIdentity } from './runtimeScenePresentation';

export type CollisionBodyLabel = (identity: string) => string;

export function sceneResourceLabel(resource: string): string {
  return resource.replace(/^.+\.part\.(\d+\.\d+)$/, 'part $1');
}

/** Use the retained viewer join for identity, but show its source name to people. */
export function previewBodyLabel(
  identity: string,
  resolved: ReturnType<typeof previewBodyIdentity>,
  sourceModel: SourceModelProjection | null,
  separator = ' · ',
): string {
  if (resolved === null) return identity;
  if (resolved.kind === 'object') return resolved.name;
  const parts = identity.split('/');
  const occurrences = sourceModel?.occurrences.filter((occurrence) => occurrence.component_id === parts[1]
    && occurrence.model_instance_id === parts[3]) ?? [];
  const links = occurrences.length === 1
    ? occurrences[0].links.filter((link) => link.viewer_link_name === resolved.name) : [];
  return links.length === 1 ? `${parts[1]}${separator}${links[0].source_link_name}` : identity;
}

/** Use the verified model and current Scene only. Unresolved old History IDs stay exact. */
export function collisionBodyLabel(
  identity: string,
  model: SourceModelProjection | null,
  objects: readonly LogicalSceneObject[],
): string {
  if (/^occupancy\/[^/]+$/.test(identity)) return 'occupancy map';
  const resolved = previewBodyIdentity(identity, model, objects);
  if (resolved?.kind === 'object') return sceneResourceLabel(resolved.name);
  return previewBodyLabel(identity, resolved, model, ' ');
}

/** The live notice and History use the same presentation join. */
export const CollisionBodyLabelContext = createContext<CollisionBodyLabel | undefined>(undefined);
