import type { JsonValue } from './api';

/**
 * What one Add component entry adds; a tool mounts on a robot's flange; a
 * robot controller is an owner with its members (arm and I/O); a sensor (e.g. the
 * point-cloud source) is a `kind: sensor` model without a lane; so is the
 * AI assistant (`kind: assistant`, the AI tab's chat).
 */
export type ComponentCatalogKind = 'robot_controller' | 'robot' | 'tool' | 'io_device' | 'pose_source' | 'ai_model' | 'sensor' | 'simulator' | 'perception'
  | 'assistant' | 'data_exchange';

/**
 * A model's own payload (TOOLCTX), from its model asset: package data, not
 * editable in the GUI. Mass in kg; centre of mass in m in the asset's root
 * link (a tool's mount).
 */
export interface ComponentModelPayload {
  massKg: number;
  centerOfMassM: [number, number, number];
}

/**
 * One command target with TCPs: the frame roles its component type tags as
 * TCPs and the one it declares as the target's default.
 */
export interface ComponentTcpTarget {
  commandTargetId: string;
  tcpFrameRoleIds: string[];
  defaultTcpFrameRoleId: string;
}

/**
 * One command target with collision bodies: its collision body ids, the
 * contact bodies of each of its TCPs, and the gripper's grip body (null on a
 * target that is not a gripper or names none).
 */
export interface ComponentCollisionBodyTarget {
  commandTargetId: string;
  collisionBodyRoleIds: string[];
  /** Keyed by TCP frame role id. */
  tcpContactBodyRoleIds: Record<string, string[]>;
  gripBodyRoleId: string | null;
}

/** Component-type facts of one component profile. */
export interface ComponentProfileFacts {
  /** Jaw slots keyed by the card's slot name, with the corresponding model links. */
  jawSlots?: Record<string, { finger: string; pad: string }>;
  /** The model's readable title (`component.yaml` `title`); absent when it declares none. */
  title?: string | null;
  tags: string[];
  /** Attachment interface ids, e.g. a robot's `flange`. */
  attachmentInterfaces: string[];
  /** The targets with TCPs, sorted by id; none for a type without TCPs. */
  tcpTargets: ComponentTcpTarget[];
  /** Absent when target capability facts are incomplete. */
  hasMotionTarget?: boolean;
  /** The targets with collision bodies, sorted by id; absent for a model without a component type. */
  collisionBodyTargets?: ComponentCollisionBodyTarget[];
  /** All declared target frame roles, including frames not tagged as TCPs. */
  frameTargets?: Array<{ commandTargetId: string; frameRoleIds: string[] }>;
  /** Absent: the model defines no payload (0 kg). */
  payload?: ComponentModelPayload;
  /** The lanes the model declares (`component.yaml` `lanes.<lane>`), sorted. */
  lanes?: string[];
}

/**
 * One addable component: complete, known-good Deployment component rows from
 * a curated example Scenario. `components` holds the component and every
 * component it names (a pneumatic robot's I/O device), ready for the Draft.
 */
export interface ComponentCatalogEntry {
  /** A display key (Scenario/component), not an identity. */
  entryId: string;
  kind: ComponentCatalogKind;
  componentId: string;
  componentProfileId: string;
  modelFamilyId: string | null;
  /** Component-type tags, matched against Program role requirements. */
  tags: string[];
  /** The component row's own placement lane; null for a lane-free row. */
  lane: string | null;
  description: string | null;
  sources: string[];
  components: Array<Record<string, JsonValue>>;
}

/** One member slot of a robot controller model. */
export interface RobotControllerCatalogMember {
  role: string;
  modelId: string;
  title: string;
  /** Its ready Deployment row (default id `<default_owner_id>_<role>`), without `owner` and `role`. */
  row: Record<string, JsonValue>;
}

/**
 * A robot controller model (`kind: robot_controller`): adding it adds the
 * owner and one member per slot, ids `<owner_id>_<role>`.
 */
export interface RobotControllerCatalogEntry {
  modelId: string;
  title: string;
  lanes: string[];
  defaultOwnerId: string;
  /** The owner's ready Deployment row (id `default_owner_id`), without `lane`. */
  ownerRow: Record<string, JsonValue>;
  members: RobotControllerCatalogMember[];
}

export interface ComponentCatalog {
  schemaVersion: 'manyforge.composer_component_catalog.v1';
  /** The Draft's project folder the model paths are relative to; null = absolute paths. */
  projectRoot: string | null;
  entries: ComponentCatalogEntry[];
  /** The robot controller models (the catalog's `kind: robot_controller` entries). */
  robotControllers: RobotControllerCatalogEntry[];
  /** Component profiles that exist but have no curated component row yet. */
  profilesWithoutEntry: string[];
  /** Type facts of every profile with a component type (Draft rows included). */
  componentProfiles: Record<string, ComponentProfileFacts>;
}
