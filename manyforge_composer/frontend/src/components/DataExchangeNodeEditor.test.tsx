import { act } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';
import { reactPropsHost } from '../test/reactPropsHost';
import type { BlackboardKeyDeclaration, ProgramTreeNode } from '../types/api';
import { DataExchangeNodeEditor } from './DataExchangeNodeEditor';
import { dataExchangeComponents, type JsonObject } from '../utils/dataExchangeAuthoring';

const deploymentWith = (inputOverrides: JsonObject = {}, outputOverrides: JsonObject = {}): JsonObject => ({
  components: [{
    component_id: 'camera',
    configuration: {
      runtime_kind: 'data_exchange',
      runtime_configuration: {
        description: {
          interface: 'manyforge.data_exchange.v1',
          device: { vendor: 'Example', model: 'Camera', adapter_version: '1.0.0' },
          operations: [{
            name: 'inspect',
            stop: 'atomic',
            inputs: [
              { key: 'preset', type: 'int64', min: 1, max: 20, ...inputOverrides },
              { key: 'optional-input', type: 'bool', presence: 'omittable' },
            ],
            outputs: [
              { key: 'judgment', type: 'string', values: ['OK', 'KO'] },
              { key: 'Device counter.1', type: 'int64', ...outputOverrides },
            ],
            errors: [],
          }],
        },
      },
    },
  }],
});

const keys: BlackboardKeyDeclaration[] = [
  { key: 'camera.preset', type: 'int64', access: 'read', persistence: 'run' },
  { key: 'camera.judgment', type: 'string', access: 'write', persistence: 'run' },
  { key: 'camera.wrong_type', type: 'bool', access: 'write', persistence: 'run' },
  { key: 'camera.read_only', type: 'string', access: 'read', persistence: 'run' },
  { key: 'camera.counter', type: 'int64', access: 'write', persistence: 'run' },
];

function render(parameters: ProgramTreeNode['parameters'], valueSources?: ProgramTreeNode['value_sources'],
  deployment = deploymentWith()) {
  return renderToStaticMarkup(
    <DataExchangeNodeEditor
      node={{ instance_id: 'inspection', node_id: 'data.exchange', parameters, value_sources: valueSources, children: [] }}
      deployment={deployment} blackboardKeys={keys} disabled={false} onCommit={vi.fn()} />,
  );
}

describe('data exchange mappings', () => {
  it('replaces only the selected input literal when choosing a Blackboard source', async () => {
    const parameters = {
      target: 'camera', operation: 'inspect',
      inputs: { preset: 3, 'optional-input': true },
      outputs: { judgment: 'camera.judgment' },
    };
    const onCommit = vi.fn();
    const { host, find } = reactPropsHost();
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    try {
      await act(() => root.render(<DataExchangeNodeEditor
        node={{ instance_id: 'inspection', node_id: 'data.exchange', parameters, children: [] }}
        deployment={deploymentWith()} blackboardKeys={keys} disabled={false} onCommit={onCommit} />));
      const source = find((props) => props['aria-label'] === 'preset input source');
      await act(() => source.onChange?.({ target: { value: 'camera.preset' } }));
      expect(onCommit).toHaveBeenCalledTimes(1);
      const node = { instance_id: 'inspection', node_id: 'data.exchange', parameters, children: [] };
      expect(onCommit.mock.calls[0]?.[0](node)).toEqual({
        parameters: { ...parameters, inputs: { 'optional-input': true } },
        sources: { 'inputs.preset': { kind: 'blackboard_key', reference: 'camera.preset' } },
      });
      expect(parameters.inputs.preset).toBe(3);
    } finally {
      await act(() => root.unmount());
      vi.unstubAllGlobals();
    }
  });

  it('keeps both of two edits queued on the same node: each is built on the one before', async () => {
    const parameters = {
      target: 'camera', operation: 'inspect',
      inputs: { preset: 3 }, outputs: {},
    };
    const node: ProgramTreeNode = { instance_id: 'inspection', node_id: 'data.exchange', parameters, children: [] };
    const onCommit = vi.fn();
    const { host, find } = reactPropsHost();
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    try {
      // Both edits are made on the same shown node, the first one still saving.
      await act(() => root.render(<DataExchangeNodeEditor node={node}
        deployment={deploymentWith()} blackboardKeys={keys} disabled={false} onCommit={onCommit} />));
      await act(() => find((props) => props['aria-label'] === 'preset input source')
        .onChange?.({ target: { value: 'camera.preset' } }));
      await act(() => find((props) => props['aria-label'] === 'judgment output key')
        .onChange?.({ target: { value: 'camera.judgment' } }));
      expect(onCommit).toHaveBeenCalledTimes(2);
      // Sent in order, each on the Draft the previous one produced.
      const afterFirst = onCommit.mock.calls[0]?.[0](node);
      const afterSecond = onCommit.mock.calls[1]?.[0]({
        ...node, parameters: afterFirst.parameters, value_sources: afterFirst.sources,
      });
      expect(afterSecond).toEqual({
        parameters: { ...parameters, inputs: {}, outputs: { judgment: 'camera.judgment' } },
        sources: { 'inputs.preset': { kind: 'blackboard_key', reference: 'camera.preset' } },
      });
    } finally {
      await act(() => root.unmount());
      vi.unstubAllGlobals();
    }
  });

  it('marks an imported literal and source for the same input as invalid', () => {
    const markup = render({ target: 'camera', operation: 'inspect', inputs: { preset: 3 }, outputs: {} }, {
      'inputs.preset': { kind: 'blackboard_key', reference: 'camera.preset' },
    });
    expect(markup).toContain('This input has both a literal and a Blackboard source. Choose one.');
    expect(markup).toContain('aria-invalid="true"');
  });

  it('offers only keys of the declared type and access', () => {
    const markup = render({ target: 'camera', operation: 'inspect', inputs: {}, outputs: {} }, {
      'inputs.preset': { kind: 'blackboard_key', reference: 'camera.preset' },
    });
    expect(markup).toContain('preset (int64)');
    expect(markup).toContain('judgment (string)');
    expect(markup).toContain('camera.preset');
    expect(markup).toContain('camera.judgment');
    expect(markup).not.toContain('camera.wrong_type');
    expect(markup).not.toContain('camera.read_only');
    expect(markup).not.toContain('A value or key is required.');
  });

  it('marks a literal outside its declared bounds and a wrong-type output mapping', () => {
    const markup = render({
      target: 'camera', operation: 'inspect',
      inputs: { preset: 21 }, outputs: { judgment: 'camera.wrong_type' },
    });
    expect(markup).toContain('does not satisfy this input');
    expect(markup).toContain('camera.wrong_type (unavailable)');
    expect(markup).toContain('Choose an unused writable key');
  });

  it('refuses descriptions with nullable fields or an input outside source-path grammar', () => {
    expect(dataExchangeComponents(deploymentWith({ presence: 'nullable' }))[0]?.description).toBeNull();
    expect(dataExchangeComponents(deploymentWith({ key: 'preset.mode' }))[0]?.description).toBeNull();
    expect(dataExchangeComponents(deploymentWith({ key: 'preset-id' }))[0]?.description).not.toBeNull();
  });

  it('allows an omitted optional input and marks unmapped required and undeclared inputs', () => {
    const markup = render({ target: 'camera', operation: 'inspect', inputs: { unexpected: true }, outputs: {} });
    expect(markup.match(/A value or key is required\./g)).toHaveLength(1);
    expect(markup).toContain('optional-input (bool)');
    expect(markup).toContain('Remove undeclared input unexpected');
  });

  it('offers an opaque int64 output only when both bounds fit the exact Program range', () => {
    const parameters = { target: 'camera', operation: 'inspect', inputs: { preset: 1 }, outputs: {} };
    const unmappable = render(parameters);
    expect(unmappable).toContain('Device counter.1 (int64)');
    expect(unmappable).not.toContain('camera.counter');
    expect(unmappable).toContain('requires declared minimum and maximum');

    const limit = Number.MAX_SAFE_INTEGER;
    const bounded = render(parameters, undefined, deploymentWith({}, { min: -limit, max: limit }));
    expect(bounded).toContain('camera.counter');
    expect(bounded).not.toContain('requires declared minimum and maximum');
  });
});
