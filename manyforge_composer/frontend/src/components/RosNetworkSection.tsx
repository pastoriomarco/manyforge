import type { RosDiscoveryStatus } from '../types/api';

const MIDDLEWARE_LABELS: Record<string, string> = {
  rmw_fastrtps_cpp: 'Fast DDS',
  rmw_fastrtps_dynamic_cpp: 'Fast DDS',
  rmw_cyclonedds_cpp: 'Cyclone DDS',
  rmw_zenoh_cpp: 'Zenoh',
};

const SHARED_MEMORY_LABELS: Record<RosDiscoveryStatus['shm'], string> = {
  on: 'On',
  off: 'Off',
  unknown: 'Unknown',
};

function discoveryText(status: RosDiscoveryStatus): string {
  switch (status.discovery) {
    case 'this_host': return 'This host only';
    case 'listed_hosts': return 'Listed hosts only';
    case 'ros_default': return status.rmw === 'rmw_zenoh_cpp'
      ? 'ROS default (router listens on all interfaces; no multicast scouting)'
      : 'ROS default (whole subnet)';
    case 'manual': return 'Manual ROS settings';
  }
}

/** The running session's ROS network, in the run information panel. */
export function RosNetworkSection({ status }: { status: RosDiscoveryStatus }) {
  return (
    <section className="runtime-detail-group" aria-labelledby="ros-network-title">
      <h4 id="ros-network-title">ROS network</h4>
      <dl className="runtime-stop-levels">
        <div>
          <dt>Middleware</dt>
          <dd title={status.rmw}>{MIDDLEWARE_LABELS[status.rmw] ?? status.rmw}</dd>
        </div>
        <div><dt>Domain</dt><dd>{status.domainId}</dd></div>
        <div><dt>Discovery</dt><dd>{discoveryText(status)}</dd></div>
        {status.hosts.length > 0 && (
          <div>
            <dt>Other hosts</dt>
            <dd>
              {status.hosts.join(', ')}
              {status.peers.length > 0 && ` (${status.peers.join(', ')})`}
            </dd>
          </div>
        )}
        {status.interface !== null && (
          <div><dt>Interface</dt><dd>{status.interface}</dd></div>
        )}
        <div><dt>Shared memory</dt><dd>{SHARED_MEMORY_LABELS[status.shm]}</dd></div>
      </dl>
      <p className="muted">
        {status.discovery === 'manual'
          ? 'Set by the ROS variables in the shell that started ManyForge.'
          : 'Set in the site settings.'} Restart ManyForge to change it.
      </p>
    </section>
  );
}
