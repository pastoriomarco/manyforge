import { useState } from 'react';
import type { ReactNode } from 'react';

import type { CatalogJsonSchema, ProgramSceneShape } from '../types/api';
import { MeshResourceBrowser } from './MeshResourceBrowser';
import { SourceableLeaf } from './property/ValueSourceField';

/** A valid shape of one type, seeded when the type is chosen. */
export function defaultSceneShape(type: ProgramSceneShape['type']): ProgramSceneShape {
  return type === 'box'
    ? { type, box_dimensions_m: [0.1, 0.1, 0.1] }
    : type === 'sphere'
      ? { type, sphere_radius_m: 0.05 }
      : type === 'cylinder'
        ? { type, cylinder_radius_m: 0.05, cylinder_height_m: 0.1 }
        : { type, mesh_resource_uri: '', mesh_scale: [1, 1, 1] };
}

/** A picked mesh's path relative to the allowed folder that holds it. */
function meshPathInRoot(entryPath: string, roots: string[]): string {
  const root = [...roots]
    .sort((left, right) => right.length - left.length)
    .find((candidate) => (
      entryPath === candidate || entryPath.startsWith(`${candidate}/`)
    ));
  return root === undefined
    ? entryPath
    : entryPath.slice(root.length).replace(/^\/+/, '');
}

/**
 * A scene shape: the type select shows only that type's fields, and choosing a
 * type replaces the shape with that type's valid default. In a Program node
 * (`sourcePath` and `schema` given) each field may come from a value source.
 */
export function SceneShapeFields({
  shape,
  disabled,
  disabledTitle,
  sourcePath,
  schema,
  onChange,
}: {
  shape: ProgramSceneShape;
  disabled: boolean;
  disabledTitle?: string;
  /** The shape's path in a Program node, where its fields may come from sources. */
  sourcePath?: string;
  schema?: CatalogJsonSchema;
  onChange: (shape: ProgramSceneShape) => void;
}) {
  const [meshBrowserOpen, setMeshBrowserOpen] = useState(false);
  const setShapeType = (type: ProgramSceneShape['type']) => {
    setMeshBrowserOpen(false);
    onChange(defaultSceneShape(type));
  };
  const sourced = (field: string, label: string, input: ReactNode, index?: number) => {
    if (sourcePath === undefined) return input;
    const fieldSchema = schema?.properties?.[field];
    return (
      <SourceableLeaf
        path={`${sourcePath}.${field}${index === undefined ? '' : `[${index}]`}`}
        schema={(index === undefined ? fieldSchema : fieldSchema?.items) ?? {}}
        label={label}
      >
        {input}
      </SourceableLeaf>
    );
  };
  const finite = (value: number, update: () => void) => {
    if (Number.isFinite(value)) update();
  };
  return (
    <div className="scene-shape-fields">
      <label className="scene-shape-select">
        <span>Shape</span>
        <select
          value={shape.type}
          disabled={disabled}
          title={disabled ? disabledTitle : undefined}
          onChange={(event) => setShapeType(
            event.target.value as ProgramSceneShape['type'],
          )}
        >
          <option value="box">Box</option>
          <option value="sphere">Sphere</option>
          <option value="cylinder">Cylinder</option>
          <option value="mesh">Mesh</option>
        </select>
      </label>
      {shape.type === 'box' && (
        <div className="scene-pose-grid dgrid">
          {(['Width', 'Depth', 'Height'] as const).map((label, index) => (
            <label key={label}>
              <span>{label} (m)</span>
              {sourced('box_dimensions_m', `${label} (m)`, (
                <input
                  type="number"
                  min={0.000001}
                  step={0.001}
                  value={shape.box_dimensions_m[index]}
                  disabled={disabled}
                  title={disabled ? disabledTitle : undefined}
                  onChange={(event) => finite(event.currentTarget.valueAsNumber, () => {
                    const dimensions = [...shape.box_dimensions_m] as [number, number, number];
                    dimensions[index] = event.currentTarget.valueAsNumber;
                    onChange({ ...shape, box_dimensions_m: dimensions });
                  })}
                />
              ), index)}
            </label>
          ))}
        </div>
      )}
      {shape.type === 'sphere' && (
        <label className="scene-shape-select">
          <span>Radius (m)</span>
          {sourced('sphere_radius_m', 'Radius (m)', (
            <input
              type="number"
              min={0.000001}
              step={0.001}
              value={shape.sphere_radius_m}
              disabled={disabled}
              title={disabled ? disabledTitle : undefined}
              onChange={(event) => finite(event.currentTarget.valueAsNumber, () => {
                onChange({ ...shape, sphere_radius_m: event.currentTarget.valueAsNumber });
              })}
            />
          ))}
        </label>
      )}
      {shape.type === 'cylinder' && (
        <div className="scene-pose-grid dgrid">
          {(['Radius', 'Height'] as const).map((label) => (
            <label key={label}>
              <span>{label} (m)</span>
              {sourced(label === 'Radius' ? 'cylinder_radius_m' : 'cylinder_height_m', `Cylinder ${label.toLowerCase()} (m)`, (
                <input
                  type="number"
                  min={0.000001}
                  step={0.001}
                  value={label === 'Radius'
                    ? shape.cylinder_radius_m
                    : shape.cylinder_height_m}
                  disabled={disabled}
                  title={disabled ? disabledTitle : undefined}
                  onChange={(event) => finite(event.currentTarget.valueAsNumber, () => {
                    onChange(label === 'Radius'
                      ? { ...shape, cylinder_radius_m: event.currentTarget.valueAsNumber }
                      : { ...shape, cylinder_height_m: event.currentTarget.valueAsNumber });
                  })}
                />
              ))}
            </label>
          ))}
        </div>
      )}
      {shape.type === 'mesh' && (
        <>
          <label className="scene-shape-select">
            <span>Mesh resource URI</span>
            {sourced('mesh_resource_uri', 'Mesh resource URI', (
              <input
                type="text"
                value={shape.mesh_resource_uri}
                disabled={disabled}
                title={disabled ? disabledTitle : undefined}
                required
                placeholder="examples/cell/meshes/object.glb"
                onChange={(event) => onChange({
                  ...shape,
                  mesh_resource_uri: event.target.value,
                })}
              />
            ))}
          </label>
          <button
            type="button"
            className="quiet-button"
            aria-expanded={meshBrowserOpen}
            disabled={disabled}
            title={disabled ? disabledTitle : 'Pick the mesh for this object from the approved mesh files.'}
            onPointerDown={(event) => event.preventDefault()}
            onClick={() => setMeshBrowserOpen((current) => !current)}
          >
            {meshBrowserOpen ? 'Close mesh browser' : 'Browse approved meshes'}
          </button>
          {meshBrowserOpen && (
            <MeshResourceBrowser
              onSelect={(entryPath, roots) => {
                onChange({ ...shape, mesh_resource_uri: meshPathInRoot(entryPath, roots) });
                setMeshBrowserOpen(false);
              }}
            />
          )}
          <div className="scene-pose-grid dgrid">
            {(['Scale X', 'Scale Y', 'Scale Z'] as const).map((label, index) => (
              <label key={label}>
                <span>{label}</span>
                {sourced('mesh_scale', label, (
                  <input
                    type="number"
                    min={0.000001}
                    step={0.01}
                    value={shape.mesh_scale?.[index] ?? 1}
                    disabled={disabled}
                    title={disabled ? disabledTitle : undefined}
                    onChange={(event) => finite(event.currentTarget.valueAsNumber, () => {
                      const scale = [
                        ...(shape.mesh_scale ?? [1, 1, 1]),
                      ] as [number, number, number];
                      scale[index] = event.currentTarget.valueAsNumber;
                      onChange({ ...shape, mesh_scale: scale });
                    })}
                  />
                ), index)}
              </label>
            ))}
          </div>
        </>
      )}
    </div>
  );
}
