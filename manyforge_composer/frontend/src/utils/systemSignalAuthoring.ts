/** System signals are supplied by the generation-qualified Deployment Draft candidate. */
export const WORKPIECE_GRASPED_PREFIX = 'workpiece_grasped.';
export const isGripperSystemSignal = (name: string, target: string) =>
  name.startsWith('carried_object_lost.') || name === WORKPIECE_GRASPED_PREFIX + target;

export interface CarriedObjectLostSignalChoice {
  controllableComponentId: string;
  commandTargetId: string;
  signalName: string;
  direction: 'input';
  valueType: 'bool';
}
