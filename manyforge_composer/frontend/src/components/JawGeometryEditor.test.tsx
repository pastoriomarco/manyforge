import { act } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { afterEach, expect, it, vi } from 'vitest';

import type { DeploymentWorkspaceController } from '../hooks/useDeploymentWorkspace';
import { reactPropsHost } from '../test/reactPropsHost';
import type { JsonObject } from '../utils/generatedToolAuthoring';
import { JawGeometryEditor } from './JawGeometryEditor';

const browse = vi.hoisted(() => vi.fn());
vi.mock('../api/client', async (original) => ({
  ...(await original<typeof import('../api/client')>()), api: { files: { browse } },
}));
vi.mock('@react-three/fiber', () => ({ Canvas: () => null }));
vi.mock('@react-three/drei', () => ({ OrbitControls: () => null }));

afterEach(() => {
  vi.unstubAllGlobals();
  vi.clearAllMocks();
});

const slots = { left: { finger: 'pivot_a', pad: 'pad_a' }, right: { finger: 'pivot_b', pad: 'pad_b' } };
const visual = { mesh: { path: '../parts/view.stl' } };
const collision = { mesh: { path: 'body.dae' } };
const finger = { visual, collision };
const path = ['components', 1, 'model_source', 'jaw_geometry'];

function controller(geometry?: JsonObject) {
  const components = ['first', 'second'].map((component_id) => ({
    component_id, component_profile_id: 'example.gripper',
    model_source: component_id === 'second' && geometry ? { jaw_geometry: geometry } : {},
  }));
  return {
    workspace: { draft: { document: { components } }, saved: { path: '/work/cell.scenario/deployment.yaml' } },
    mutationAvailable: true, busy: false, mutate: vi.fn(),
  } as unknown as DeploymentWorkspaceController;
}

async function mount(workspace: DeploymentWorkspaceController) {
  const { host, find } = reactPropsHost();
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  await act(async () => root.render(<JawGeometryEditor controller={workspace} componentId="second" slots={slots} />));
  const click = async (label: string) => {
    await act(async () => find((props) => props.children === label && typeof props.onClick === 'function').onClick?.());
  };
  return { find, click, unmount: () => act(async () => root.unmount()) };
}

it('adds a pad with both mesh paths in one Draft edit, preserving the other jaw and instance', async () => {
  const workspace = controller({ left: { finger } });
  const { click, find, unmount } = await mount(workspace);
  await click('Replace pad'); // The last matching button is the right jaw.
  browse.mockResolvedValue({
    currentPath: '/work/parts', parentPath: '/work', roots: ['/work'],
    entries: [{ name: 'view.stl', path: '/work/parts/view.stl', entryType: 'file', selectable: true }],
  });
  await click('Browse approved meshes');
  expect(browse).toHaveBeenCalledWith('tool_mesh', '/work/cell.scenario', expect.any(AbortSignal));
  await act(async () => find((props) => typeof props.onClick === 'function'
    && [props.children].flat().some((child) =>
      (child as { props?: { children?: unknown } } | null)?.props?.children === 'view.stl')).onClick?.());
  expect(workspace.mutate).not.toHaveBeenCalled();
  expect(find((props) => props.children === 'Use both meshes').disabled).toBe(true);
  const input = () => find((props) => props['aria-label'] === 'Right pad visual mesh');
  await act(async () => (input().onFocus as () => void)());
  await act(async () => input().onChange?.({ target: { value: 'body.dae' } }));
  await act(async () => (input().onBlur as () => void)());
  expect(find((props) => props.children === 'Use both meshes').disabled).toBe(false);
  await click('Use both meshes');
  expect(workspace.mutate).toHaveBeenCalledExactlyOnceWith(path, 'set', {
    left: { finger }, right: { pad: { visual: collision, collision: visual } },
  });
  await unmount();
});

it('removes empty sides and restores the untouched card by omitting the final selection', async () => {
  const both = controller({ left: { finger }, right: { pad: { visual, collision } } });
  const editor = await mount(both);
  await editor.click('Restore stock pad');
  expect(both.mutate).toHaveBeenCalledExactlyOnceWith(path, 'set', { left: { finger } });
  await editor.unmount();
  const one = controller({ left: { finger } });
  const last = await mount(one);
  await last.click('Restore stock finger');
  expect(one.mutate).toHaveBeenCalledExactlyOnceWith(path, 'remove');
  await last.unmount();
});

it('shows pad pose in the jaw frame and preserves separate visual and collision scales', () => {
  const pad = {
    visual: { mesh: { path: 'display.stl', scale: [0.001, 0.001, 0.001] } }, collision,
    pose: { position_m: [0.02, 0, 0], orientation: { rpy_deg: [0, 15, 0] } },
  };
  const html = renderToStaticMarkup(
    <JawGeometryEditor controller={controller({ left: { pad } })} componentId="second" slots={slots} />);
  for (const text of ['Left pad position', 'Left pad roll, pitch, yaw', 'value="0.02"', 'value="15"',
    'Left pad visual scale', 'Left pad collision scale', 'value="0.001"', 'gripper_pads', 'Isaac Sim USD']) {
    expect(html).toContain(text);
  }
});

it('commits pad yaw in degrees without moving the pad or changing the finger', async () => {
  const pose = { position_m: [0.01, 0, 0], orientation: { rpy_deg: [4, 5, 6] } };
  const pad = { visual, collision, pose };
  const workspace = controller({ left: { finger, pad } });
  const { find, unmount } = await mount(workspace);
  const yaw = () => find((props) => props.type === 'number' && props.value === '6');
  const input = yaw();
  await act(async () => input.onChange?.({ target: { value: '-30' } }));
  const updated = find((props) => props.type === 'number' && props.value === '-30');
  await act(async () => (updated.onBlur as () => void)());
  expect(workspace.mutate).toHaveBeenCalledExactlyOnceWith(path, 'set', {
    left: { finger, pad: { visual, collision, pose: { ...pose, orientation: { rpy_deg: [4, 5, -30] } } } },
  });
  await unmount();
});

it('removes a stock pad and restores it without resetting the replacement finger', async () => {
  const workspace = controller({ right: { finger } });
  const editor = await mount(workspace);
  await editor.click('Remove pad');
  const removed = { right: { finger, pad: { removed: true } } };
  expect(workspace.mutate).toHaveBeenCalledExactlyOnceWith(path, 'set', removed);
  await editor.unmount();
  const next = controller(removed);
  const restored = await mount(next);
  await restored.click('Restore stock pad');
  expect(next.mutate).toHaveBeenCalledExactlyOnceWith(path, 'set', { right: { finger } });
  await restored.unmount();
});
