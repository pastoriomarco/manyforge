import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { Builder, ByteBuffer } from 'flatbuffers';
import { BrowserStatusFrame } from '../../generated/fbs/manyforge/link/browser-status-frame';
import { BrowserStatusMessage } from '../../generated/fbs/manyforge/link/browser-status-message';
import { BrowserStatusRelay } from '../../generated/fbs/manyforge/link/browser-status-relay';
import { ErrorCause } from '../../generated/fbs/manyforge/link/error-cause';
import { ErrorDetails } from '../../generated/fbs/manyforge/link/error-details';
import { ErrorDetailsLinkVersion } from '../../generated/fbs/manyforge/link/error-details-link-version';
import { ErrorDetailsNone } from '../../generated/fbs/manyforge/link/error-details-none';
import { ErrorFrame } from '../../generated/fbs/manyforge/link/error-frame';
import { ErrorReference } from '../../generated/fbs/manyforge/link/error-reference';
import { ErrorReason } from '../../generated/fbs/manyforge/link/error-reason';
import { ExternalText } from '../../generated/fbs/manyforge/link/external-text';
import { Hello } from '../../generated/fbs/manyforge/link/hello';
import { LinkError } from '../../generated/fbs/manyforge/link/link-error';
import { P2Delta } from '../../generated/fbs/manyforge/link/p2-delta';
import { P2Frame } from '../../generated/fbs/manyforge/link/p2-frame';
import { P2Message } from '../../generated/fbs/manyforge/link/p2-message';
import { P2Snapshot } from '../../generated/fbs/manyforge/link/p2-snapshot';
import { Role } from '../../generated/fbs/manyforge/link/role';
import { LINK_ROOTS } from '../../generated/fbs/link_descriptors.generated';
import { BrowserStatusStream, type BrowserStatusStreamError } from './browserStatusStream';
import { tableJson } from './linkJson';
import { ProgramStatusMirror } from './programStatusMirror';

const START = '0123456789abcdef';
const VERSION = LINK_ROOTS.find((root) => root.name === 'BrowserStatusFrame')!.schemaVersion;

it('applies and clears both I/O details with the same ranked status row', () => {
  const mirror = new ProgramStatusMirror();
  mirror.snapshot({ node_ids: ['write'], program_cycle: {
    run: {
      node_statuses: { write: 'running' },
      node_io_write_details: {},
      node_running_since_utc_ns: {},
      node_wait_values: {},
    },
    runtime_controls: { runtime_controls: {} },
  } });
  const details = ['superseded', 'effect_not_observed'];
  const { programCycle } = mirror.delta({ run: {
    kind: 'changed', node_statuses: [{ node: 0, status: 'success', io_write_details: details }],
  } });
  expect(programCycle.run).toMatchObject({
    node_statuses: { write: 'success' }, node_io_write_details: { write: details },
  });
  mirror.delta({ run: { kind: 'changed', node_statuses: [{ node: 0, status: 'running' }] } });
  expect(programCycle.run).toMatchObject({ node_statuses: { write: 'running' }, node_io_write_details: {} });
  expect(programCycle.run).toHaveProperty('node_io_write_details', {});
});

it('replaces motion marks on a present P2 delta and preserves them when omitted', () => {
  const mirror = new ProgramStatusMirror();
  const ready = { prepared: true, blend: { status: 'ready', reason: null }, last_blend: null };
  mirror.snapshot({ node_ids: ['approach', 'next'], program_cycle: {
    run: { motion_marks: { approach: ready, next: ready }, node_running_since_utc_ns: {}, node_wait_values: {} },
    runtime_controls: { runtime_controls: {} },
  } });
  const exact = {
    prepared: false,
    blend: { status: 'will_stop_exactly', reason: { code: 'speed_changed_before_commit', node_instance_id: null } },
    last_blend: null,
  };
  const changed = mirror.delta({ run: { kind: 'changed', motion_marks: { approach: exact } } });
  expect(changed.programCycle.run).toHaveProperty('motion_marks', { approach: exact });
  const unchanged = mirror.delta({ run: { kind: 'changed' } });
  expect(unchanged.programCycle.run).toHaveProperty('motion_marks', { approach: exact });
  const cleared = mirror.delta({ run: { kind: 'changed', motion_marks: {} } });
  expect(cleared.programCycle.run).toHaveProperty('motion_marks', {});
});

/** The stream's WebSocket: records what the browser sends; the test plays Composer. */
class FakeSocket {
  static last: FakeSocket;
  binaryType = '';
  sent: Uint8Array[] = [];
  closed = false;
  onopen: (() => void) | null = null;
  onmessage: ((event: { data: unknown }) => void) | null = null;
  onclose: (() => void) | null = null;

  constructor() {
    FakeSocket.last = this;
  }

  send(bytes: Uint8Array): void {
    this.sent.push(bytes);
  }

  close(): void {
    this.closed = true;
  }

  receive(bytes: Uint8Array): void {
    this.onmessage!({ data: bytes.slice().buffer });
  }
}

beforeEach(() => vi.stubGlobal('WebSocket', FakeSocket));
afterEach(() => vi.unstubAllGlobals());

function open(onStatus: () => void = () => {}): { socket: FakeSocket; ends: BrowserStatusStreamError[] } {
  const ends: BrowserStatusStreamError[] = [];
  new BrowserStatusStream('ws://composer/status', START, { onStatus, onEnd: (e) => ends.push(e) });
  const socket = FakeSocket.last;
  socket.onopen!();
  return { socket, ends };
}

function frame(build: (builder: Builder) => [BrowserStatusMessage, number]): Uint8Array {
  const builder = new Builder(256);
  const [type, message] = build(builder);
  BrowserStatusFrame.finishBrowserStatusFrameBuffer(
    builder, BrowserStatusFrame.createBrowserStatusFrame(builder, type, message));
  return builder.asUint8Array();
}

function composerHello(version = VERSION, role = Role.composer, start = START): Uint8Array {
  return frame((builder) => [BrowserStatusMessage.hello,
    Hello.createHello(builder, role, builder.createString(start), version, 0)]);
}

/** A status frame relaying the P2 frame `build` writes (identifier `identifier`). */
function relay(build: (builder: Builder) => [P2Message, number], identifier = 'MFP2'): Uint8Array {
  const p2 = new Builder(256);
  const [type, message] = build(p2);
  p2.finish(P2Frame.createP2Frame(p2, type, message), identifier);
  return frame((builder) => [BrowserStatusMessage.status,
    BrowserStatusRelay.createBrowserStatusRelay(
      builder, BrowserStatusRelay.createFrameVector(builder, p2.asUint8Array()))]);
}

/** A P2 delta with no members (valid for the reader; the mirror needs a snapshot first). */
function emptyDelta(): Uint8Array {
  return relay((builder) => {
    P2Delta.startP2Delta(builder);
    return [P2Message.delta, P2Delta.endP2Delta(builder)];
  });
}

function readFrame(bytes: Uint8Array): BrowserStatusFrame {
  const bb = new ByteBuffer(bytes);
  expect(BrowserStatusFrame.bufferHasIdentifier(bb)).toBe(true);
  return BrowserStatusFrame.getRootAsBrowserStatusFrame(bb);
}

it('reads a table through linkJson as its canonical-JSON view', () => {
  const hello = readFrame(composerHello()).message(new Hello()) as Hello;
  expect(tableJson(hello.bb!, hello.bb_pos, 'Hello')).toMatchObject({
    role: 'composer', application_start_id: START, schema_version: VERSION,
  });
});

it('answers a Hello of another schema version with the typed version-mismatch frame', () => {
  const { socket, ends } = open();
  socket.receive(composerHello(VERSION + 7));
  // The browser's Hello, then its error frame (execution_event_stream.hpp:321-326).
  expect(socket.sent).toHaveLength(2);
  const sent = readFrame(socket.sent[1]!);
  expect(sent.messageType()).toBe(BrowserStatusMessage.error);
  const error = (sent.message(new ErrorFrame()) as ErrorFrame).error(new LinkError())!;
  expect(error.code()).toBe('link_schema_version_mismatch');
  expect(error.producer()).toBe('browser');
  expect(error.detailsType()).toBe(ErrorDetails.link_version);
  const versions = error.details(new ErrorDetailsLinkVersion()) as ErrorDetailsLinkVersion;
  expect(versions.expectedVersion()).toBe(BigInt(VERSION));
  expect(versions.receivedVersion()).toBe(BigInt(VERSION + 7));
  const view = { code: 'link_schema_version_mismatch', producer: 'browser',
    details: { expected_version: VERSION, received_version: VERSION + 7 } };
  expect(tableJson(error.bb!, error.bb_pos, 'LinkError')).toEqual(view);
  // The stream ends with the error it sent, whole.
  expect(socket.closed).toBe(true);
  expect(ends).toHaveLength(1);
  expect({ ...ends[0]! }).toEqual(view);
});

it('keeps a peer\'s LinkError whole in the stream error', () => {
  const { socket, ends } = open();
  socket.receive(composerHello());
  socket.receive(frame((builder) => {
    const causeCode = builder.createString('link_schema_version_mismatch');
    const causeProducer = builder.createString('execution_host');
    // An epoch beyond 2^53 - 1 reads as decimal text.
    const causeReference = ErrorReference.createErrorReference(builder, 0xfedcba9876543210n, 7n);
    ErrorCause.startErrorCause(builder);
    ErrorCause.addCode(builder, causeCode);
    ErrorCause.addProducer(builder, causeProducer);
    ErrorCause.addReference(builder, causeReference);
    const cause = ErrorCause.endErrorCause(builder);
    const text = ExternalText.createExternalText(
      builder, builder.createString('controller text'), true);
    ErrorDetailsNone.startErrorDetailsNone(builder);
    const none = ErrorDetailsNone.endErrorDetailsNone(builder);
    const code = builder.createString('execution_event_subscription_invalid');
    const producer = builder.createString('composer');
    LinkError.startLinkError(builder);
    LinkError.addCode(builder, code);
    LinkError.addReason(builder, ErrorReason.subscription_hello_missing);
    LinkError.addDetailsType(builder, ErrorDetails.none);
    LinkError.addDetails(builder, none);
    LinkError.addProducer(builder, producer);
    LinkError.addCause(builder, cause);
    LinkError.addExternalText(builder, text);
    return [BrowserStatusMessage.error, ErrorFrame.createErrorFrame(builder, LinkError.endLinkError(builder))];
  }));
  expect(ends).toHaveLength(1);
  const error = ends[0]!;
  expect(error.code).toBe('execution_event_subscription_invalid');
  expect(error.reason).toBe('subscription_hello_missing');
  expect(error.details).toEqual({});
  expect(error.producer).toBe('composer');
  // A cause is lean: code, reason, producer, text and reference (OD-547).
  expect(error.cause).toEqual({ code: 'link_schema_version_mismatch', producer: 'execution_host',
    reference: { writer_epoch: '18364758544493064720', sequence: 7 } });
  expect(error.external_text).toEqual({ text: 'controller text', cut: true });
});

describe('a frame the stream cannot apply (a peer defect)', () => {
  // [reason, how Composer sends it, the typed problem a reader or the mirror refused with]
  const cases: [string, (socket: FakeSocket) => void, object?][] = [
    ['not_binary', (socket) => socket.onmessage!({ data: 'text' })],
    ['wrong_identifier', (socket) => {
      const builder = new Builder(64);
      builder.finish(Hello.createHello(builder, Role.composer, builder.createString(START), VERSION, 0));
      socket.receive(builder.asUint8Array());
    }],
    ['frame_before_hello', (socket) => socket.receive(emptyDelta())],
    ['second_hello', (socket) => { socket.receive(composerHello()); socket.receive(composerHello()); }],
    ['unexpected_role', (socket) => socket.receive(composerHello(VERSION, Role.manager))],
    ['unknown_message', (socket) => socket.receive(frame((builder) => {
      builder.startObject(0);
      return [7 as BrowserStatusMessage, builder.endObject()];
    }))],
    ['relay_missing', (socket) => {
      socket.receive(composerHello());
      socket.receive(frame((builder) => {
        BrowserStatusRelay.startBrowserStatusRelay(builder);
        return [BrowserStatusMessage.status, builder.endObject()];
      }));
    }],
    ['reader_refused', (socket) => {
      socket.receive(composerHello());
      // A snapshot without its required program_cycle.
      socket.receive(relay((builder) => {
        P2Snapshot.startP2Snapshot(builder);
        return [P2Message.snapshot, builder.endObject()];
      }));
    }, { problem: { path: 'P2Snapshot.program_cycle', problem: 'missing' } }],
    ['mirror_refused', (socket) => {
      socket.receive(composerHello());
      socket.receive(emptyDelta());
    }, { problem: { path: 'P2Delta.program_cycle', problem: 'unavailable' } }],
  ];

  it.each(cases)('%s: sends one typed error frame, then ends with the same error', (reason, play, details = {}) => {
    const { socket, ends } = open();
    play(socket);
    const view = { code: 'program_cycle_projection_invalid', reason, details, producer: 'browser' };
    expect(ends).toHaveLength(1);
    expect({ ...ends[0]! }).toEqual(view);
    expect(socket.closed).toBe(true);
    // The browser's Hello, then the error frame (C21).
    expect(socket.sent).toHaveLength(2);
    const sent = readFrame(socket.sent[1]!);
    expect(sent.messageType()).toBe(BrowserStatusMessage.error);
    const error = (sent.message(new ErrorFrame()) as ErrorFrame).error(new LinkError())!;
    expect(tableJson(error.bb!, error.bb_pos, 'LinkError')).toEqual(view);
  });

  it('wrong_identifier: also for a relayed frame that is not MFP2', () => {
    const { socket, ends } = open();
    socket.receive(composerHello());
    socket.receive(relay((builder) => {
      P2Delta.startP2Delta(builder);
      return [P2Message.delta, P2Delta.endP2Delta(builder)];
    }, 'XXXX'));
    expect(ends[0]!.reason).toBe('wrong_identifier');
    expect(socket.sent).toHaveLength(2);
  });
});

it('lets a defect in the UI code propagate: not reported as the peer\'s, no error frame', () => {
  const update = { programCycle: {}, eventClass: 'critical' as const };
  const delta = vi.spyOn(ProgramStatusMirror.prototype, 'delta').mockReturnValue(update);
  try {
    const { socket, ends } = open(() => { throw new TypeError('UI defect'); });
    socket.receive(composerHello());
    expect(() => socket.receive(emptyDelta())).toThrow('UI defect');
    expect(ends).toHaveLength(0);
    expect(socket.sent).toHaveLength(1);
    expect(socket.closed).toBe(false);
  } finally {
    delta.mockRestore();
  }
});

it('sends no error frame when it ends for a stale start, a peer error frame or a close', () => {
  const stale = open();
  stale.socket.receive(composerHello(VERSION, Role.composer, 'fedcba9876543210'));
  expect({ ...stale.ends[0]! }).toEqual({ code: 'stale_application_start_id', details: {}, producer: 'browser' });
  expect(stale.socket.sent).toHaveLength(1);

  const peer = open();
  peer.socket.receive(composerHello());
  peer.socket.receive(frame((builder) => {
    const none = ErrorDetailsNone.createErrorDetailsNone(builder);
    const code = builder.createString('program_runner_unavailable');
    const producer = builder.createString('composer');
    LinkError.startLinkError(builder);
    LinkError.addCode(builder, code);
    LinkError.addDetailsType(builder, ErrorDetails.none);
    LinkError.addDetails(builder, none);
    LinkError.addProducer(builder, producer);
    return [BrowserStatusMessage.error, ErrorFrame.createErrorFrame(builder, LinkError.endLinkError(builder))];
  }));
  expect(peer.ends[0]!.producer).toBe('composer');
  expect(peer.socket.sent).toHaveLength(1);

  const closed = open();
  closed.socket.onclose!();
  expect(closed.ends[0]!.code).toBe('program_runner_unavailable');
  expect(closed.socket.sent).toHaveLength(1);
});
