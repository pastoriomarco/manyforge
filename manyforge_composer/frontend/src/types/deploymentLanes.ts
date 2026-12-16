export const DEPLOYMENT_LANES = ['mock', 'isaac', 'real'] as const;
export type DeploymentLane = typeof DEPLOYMENT_LANES[number];

export const LANE_LABELS: Record<DeploymentLane, string> = {
  mock: 'Mock',
  isaac: 'Isaac',
  real: 'Real',
};

export interface LaneReadinessProblem {
  code: 'lane_not_ready';
  reason: 'lane_not_offered' | 'lane_setting_missing';
  details: { component_id: string; lane: DeploymentLane; field: string };
  producer: 'composer';
  message: string;
}

export interface LaneChange {
  from: DeploymentLane;
  to: DeploymentLane;
}
