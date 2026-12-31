import type {
  ComponentCatalog,
  ComponentCatalogEntry,
  ComponentCatalogKind,
  ComponentCollisionBodyTarget,
  ComponentModelPayload,
  ComponentProfileFacts,
  ComponentTcpTarget,
  RobotControllerCatalogEntry,
} from '../types/componentCatalog';
import {
  allowedKeysAt,
  arrayAt,
  booleanAt,
  exactKeysAt,
  fail,
  jsonRecordAt,
  nullableStringAt,
  numberAt,
  objectAt,
  stringAt,
  vector3At,
} from './parsers/shared';

const KINDS: readonly ComponentCatalogKind[] = ['robot', 'tool', 'io_device', 'data_exchange', 'pose_source', 'ai_model', 'sensor', 'assistant', 'simulator', 'perception'];

function strings(value: unknown, path: string): string[] {
  return arrayAt(value, path).map((item, index) => stringAt(item, `${path}[${index}]`));
}

function parseEntry(value: unknown, path: string): ComponentCatalogEntry {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'entryId', 'kind', 'componentId', 'componentProfileId', 'modelFamilyId',
    'tags', 'lane', 'description', 'sources', 'components',
  ], path);
  const kind = stringAt(record.kind, `${path}.kind`);
  if (!KINDS.includes(kind as ComponentCatalogKind)) {
    return fail(`${path}.kind`, KINDS.join(', '));
  }
  return {
    entryId: stringAt(record.entryId, `${path}.entryId`),
    kind: kind as ComponentCatalogKind,
    componentId: stringAt(record.componentId, `${path}.componentId`),
    componentProfileId: stringAt(record.componentProfileId, `${path}.componentProfileId`),
    modelFamilyId: nullableStringAt(record.modelFamilyId, `${path}.modelFamilyId`),
    tags: strings(record.tags, `${path}.tags`),
    lane: nullableStringAt(record.lane, `${path}.lane`),
    description: nullableStringAt(record.description, `${path}.description`),
    sources: strings(record.sources, `${path}.sources`),
    components: arrayAt(record.components, `${path}.components`)
      .map((row, index) => jsonRecordAt(row, `${path}.components[${index}]`)),
  };
}

/** `{kind: "robot_controller", model_id, title, lanes[], default_owner_id, owner_row, members[]}`. */
function parseRobotControllerEntry(value: unknown, path: string): RobotControllerCatalogEntry {
  const record = objectAt(value, path);
  exactKeysAt(record, ['kind', 'model_id', 'title', 'lanes', 'default_owner_id', 'owner_row', 'members'], path);
  return {
    modelId: stringAt(record.model_id, `${path}.model_id`),
    title: stringAt(record.title, `${path}.title`),
    lanes: strings(record.lanes, `${path}.lanes`),
    defaultOwnerId: stringAt(record.default_owner_id, `${path}.default_owner_id`),
    ownerRow: jsonRecordAt(record.owner_row, `${path}.owner_row`),
    members: arrayAt(record.members, `${path}.members`).map((item, index) => {
      const memberPath = `${path}.members[${index}]`;
      const member = objectAt(item, memberPath);
      exactKeysAt(member, ['role', 'model_id', 'title', 'row'], memberPath);
      return {
        role: stringAt(member.role, `${memberPath}.role`),
        modelId: stringAt(member.model_id, `${memberPath}.model_id`),
        title: stringAt(member.title, `${memberPath}.title`),
        row: jsonRecordAt(member.row, `${memberPath}.row`),
      };
    }),
  };
}

function isRobotControllerEntry(value: unknown): boolean {
  return typeof value === 'object' && value !== null && (value as { kind?: unknown }).kind === 'robot_controller';
}

function parsePayload(value: unknown, path: string): ComponentModelPayload {
  const record = objectAt(value, path);
  exactKeysAt(record, ['massKg', 'centerOfMassM'], path);
  const massKg = numberAt(record.massKg, `${path}.massKg`);
  if (massKg < 0) return fail(`${path}.massKg`, 'a non-negative number');
  return { massKg, centerOfMassM: vector3At(record.centerOfMassM, `${path}.centerOfMassM`) };
}

function parseTcpTarget(value: unknown, path: string): ComponentTcpTarget {
  const record = objectAt(value, path);
  exactKeysAt(record, ['commandTargetId', 'tcpFrameRoleIds', 'defaultTcpFrameRoleId'], path);
  return {
    commandTargetId: stringAt(record.commandTargetId, `${path}.commandTargetId`),
    tcpFrameRoleIds: strings(record.tcpFrameRoleIds, `${path}.tcpFrameRoleIds`),
    defaultTcpFrameRoleId: stringAt(record.defaultTcpFrameRoleId, `${path}.defaultTcpFrameRoleId`),
  };
}

function parseCollisionBodyTarget(value: unknown, path: string): ComponentCollisionBodyTarget {
  const record = objectAt(value, path);
  exactKeysAt(record, ['commandTargetId', 'collisionBodyRoleIds', 'tcpContactBodyRoleIds', 'gripBodyRoleId'], path);
  const contactBodies = objectAt(record.tcpContactBodyRoleIds, `${path}.tcpContactBodyRoleIds`);
  return {
    commandTargetId: stringAt(record.commandTargetId, `${path}.commandTargetId`),
    collisionBodyRoleIds: strings(record.collisionBodyRoleIds, `${path}.collisionBodyRoleIds`),
    tcpContactBodyRoleIds: Object.fromEntries(Object.entries(contactBodies).map(([frameRoleId, roles]) => (
      [frameRoleId, strings(roles, `${path}.tcpContactBodyRoleIds.${frameRoleId}`)]
    ))),
    gripBodyRoleId: record.gripBodyRoleId === null
      ? null : stringAt(record.gripBodyRoleId, `${path}.gripBodyRoleId`),
  };
}

function parseProfileFacts(value: unknown, path: string): ComponentProfileFacts {
  const record = objectAt(value, path);
  allowedKeysAt(record, ['tags', 'attachmentInterfaces', 'tcpTargets'],
    ['title', 'payload', 'frameTargets', 'hasMotionTarget', 'lanes', 'collisionBodyTargets', 'jawSlots'], path);
  return {
    ...(record.title === undefined || record.title === null ? {} : {
      title: stringAt(record.title, `${path}.title`),
    }),
    tags: strings(record.tags, `${path}.tags`),
    attachmentInterfaces: strings(record.attachmentInterfaces, `${path}.attachmentInterfaces`),
    tcpTargets: arrayAt(record.tcpTargets, `${path}.tcpTargets`)
      .map((target, index) => parseTcpTarget(target, `${path}.tcpTargets[${index}]`)),
    ...(record.hasMotionTarget === undefined ? {} : {
      hasMotionTarget: booleanAt(record.hasMotionTarget, `${path}.hasMotionTarget`),
    }),
    ...(record.frameTargets === undefined ? {} : {
      frameTargets: arrayAt(record.frameTargets, `${path}.frameTargets`).map((value, index) => {
        const targetPath = `${path}.frameTargets[${index}]`;
        const target = objectAt(value, targetPath);
        exactKeysAt(target, ['commandTargetId', 'frameRoleIds'], targetPath);
        return { commandTargetId: stringAt(target.commandTargetId, `${targetPath}.commandTargetId`),
          frameRoleIds: strings(target.frameRoleIds, `${targetPath}.frameRoleIds`) };
      }),
    }),
    ...(record.jawSlots === undefined ? {} : {
      jawSlots: Object.fromEntries(Object.entries(objectAt(record.jawSlots, `${path}.jawSlots`)).map(([id, value]) => {
        const slotPath = `${path}.jawSlots.${id}`;
        const slot = objectAt(value, slotPath);
        exactKeysAt(slot, ['finger', 'pad'], slotPath);
        return [id, {
          finger: stringAt(slot.finger, `${slotPath}.finger`),
          pad: stringAt(slot.pad, `${slotPath}.pad`),
        }];
      })),
    }),
    ...(record.collisionBodyTargets === undefined ? {} : {
      collisionBodyTargets: arrayAt(record.collisionBodyTargets, `${path}.collisionBodyTargets`)
        .map((target, index) => parseCollisionBodyTarget(target, `${path}.collisionBodyTargets[${index}]`)),
    }),
    ...(record.payload === undefined ? {} : { payload: parsePayload(record.payload, `${path}.payload`) }),
    ...(record.lanes === undefined ? {} : { lanes: strings(record.lanes, `${path}.lanes`) }),
  };
}

export function parseComponentCatalog(value: unknown): ComponentCatalog {
  const path = 'componentCatalog';
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'schemaVersion', 'projectRoot', 'entries', 'profilesWithoutEntry', 'componentProfiles',
  ], path);
  if (record.schemaVersion !== 'manyforge.composer_component_catalog.v1') {
    return fail(`${path}.schemaVersion`, 'manyforge.composer_component_catalog.v1');
  }
  return {
    schemaVersion: 'manyforge.composer_component_catalog.v1',
    projectRoot: nullableStringAt(record.projectRoot, `${path}.projectRoot`),
    entries: arrayAt(record.entries, `${path}.entries`).flatMap((entry, index) => (
      isRobotControllerEntry(entry) ? [] : [parseEntry(entry, `${path}.entries[${index}]`)])),
    robotControllers: arrayAt(record.entries, `${path}.entries`).flatMap((entry, index) => (
      isRobotControllerEntry(entry) ? [parseRobotControllerEntry(entry, `${path}.entries[${index}]`)] : [])),
    profilesWithoutEntry: strings(record.profilesWithoutEntry, `${path}.profilesWithoutEntry`),
    componentProfiles: Object.fromEntries(
      Object.entries(objectAt(record.componentProfiles, `${path}.componentProfiles`))
        .map(([profile, facts]) => [profile, parseProfileFacts(facts, `${path}.componentProfiles.${profile}`)]),
    ),
  };
}
