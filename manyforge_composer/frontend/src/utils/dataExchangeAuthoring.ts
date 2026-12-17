import { checkDescription, type DeviceDescription, type Field } from '../api/deviceDescription.generated';
import type { BlackboardKeyDeclaration, JsonValue } from '../types/api';

export type JsonObject = Record<string, JsonValue>;

export function jsonObject(value: JsonValue | undefined): JsonObject {
  return value !== null && typeof value === 'object' && !Array.isArray(value) ? value : {};
}

export interface DataExchangeComponent {
  index: number;
  id: string;
  active: boolean;
  row: JsonObject;
  description: (DeviceDescription & JsonObject) | null;
}

export function dataExchangeComponents(document: JsonObject | null): DataExchangeComponent[] {
  return (Array.isArray(document?.components) ? document.components : []).flatMap((value, index) => {
    const row = jsonObject(value);
    const configuration = jsonObject(row.configuration);
    if (configuration.runtime_kind !== 'data_exchange' || typeof row.component_id !== 'string') return [];
    const description = jsonObject(configuration.runtime_configuration).description;
    return [{
      index,
      id: row.component_id,
      active: row.active !== false,
      row,
      description: checkDescription(description) ? description as DeviceDescription & JsonObject : null,
    }];
  });
}

export function matchingExchangeKeys(
  keys: readonly BlackboardKeyDeclaration[], field: Field, direction: 'read' | 'write',
): BlackboardKeyDeclaration[] {
  return keys.filter((key) => key.type === field.type
    && (key.access === direction || key.access === 'read_write'));
}
