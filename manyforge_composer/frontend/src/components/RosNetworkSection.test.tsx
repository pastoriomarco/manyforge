import { renderToStaticMarkup } from 'react-dom/server';
import { expect, it } from 'vitest';

import type { RosDiscoveryStatus } from '../types/api';
import { RosNetworkSection } from './RosNetworkSection';

const status: RosDiscoveryStatus = {
  discovery: 'manual', rmw: 'rmw_fastrtps_cpp', domainId: 0, hosts: [], peers: [],
  interface: null, shm: 'unknown', duplicatesCollapsed: false, peerKits: [],
};

it('shows the middleware, domain and discovery of the session', () => {
  const markup = renderToStaticMarkup(<RosNetworkSection status={status} />);
  expect(markup).toContain('Fast DDS');
  expect(markup).toContain('<dt>Domain</dt><dd>0</dd>');
  expect(markup).toContain('Manual ROS settings');
  expect(markup).toContain('<dt>Shared memory</dt><dd>Unknown</dd>');
  expect(markup).not.toContain('Other hosts');
  expect(markup).not.toContain('Interface');
  expect(markup).toContain('ROS variables in the shell that started ManyForge');
});

it('shows the listed hosts with their addresses and the interface', () => {
  const markup = renderToStaticMarkup(<RosNetworkSection status={{
    ...status, discovery: 'listed_hosts', rmw: 'rmw_zenoh_cpp', domainId: 7, shm: 'off',
    hosts: ['isaac-laptop'], peers: ['192.168.10.7', '2001:db8::7'], interface: 'eth0',
  }} />);
  expect(markup).toContain('Zenoh');
  expect(markup).toContain('Listed hosts only');
  expect(markup).toContain('isaac-laptop (192.168.10.7, 2001:db8::7)');
  expect(markup).toContain('<dt>Interface</dt><dd>eth0</dd>');
  expect(markup).toContain('Set in the site settings.');
});

it('names a middleware it has no label for by its identifier', () => {
  expect(renderToStaticMarkup(<RosNetworkSection status={{ ...status, rmw: 'rmw_other_cpp' }} />))
    .toContain('>rmw_other_cpp</dd>');
});
