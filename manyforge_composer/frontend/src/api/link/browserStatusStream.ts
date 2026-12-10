/**
 * The browser's live Program status stream (browser_status.fbs,
 * `BrowserStatusFrame` "MFBS"; OD-470 (aa), (bb), (br)): one binary WebSocket
 * per tab. Composer sends its Hello, then the relayed P2 frames (the first a
 * P2 snapshot, then deltas in order); the browser sends its Hello only. An
 * error frame ends the stream. Each P2 frame is read with the generated
 * readers and applied to the Program status mirror, which yields today's
 * `program_cycle` after every frame.
 */

import { Builder, ByteBuffer } from 'flatbuffers';
import { BrowserStatusFrame } from '../../generated/fbs/manyforge/link/browser-status-frame';
import { BrowserStatusMessage } from '../../generated/fbs/manyforge/link/browser-status-message';
import { BrowserStatusRelay } from '../../generated/fbs/manyforge/link/browser-status-relay';
import { ErrorFrame } from '../../generated/fbs/manyforge/link/error-frame';
import { Hello } from '../../generated/fbs/manyforge/link/hello';
import { LinkError } from '../../generated/fbs/manyforge/link/link-error';
import { P2Delta } from '../../generated/fbs/manyforge/link/p2-delta';
import { P2Frame } from '../../generated/fbs/manyforge/link/p2-frame';
import { P2Message } from '../../generated/fbs/manyforge/link/p2-message';
import { P2Snapshot } from '../../generated/fbs/manyforge/link/p2-snapshot';
import { Role } from '../../generated/fbs/manyforge/link/role';
import { LINK_ROOTS } from '../../generated/fbs/link_descriptors.generated';
import { tableJson } from './linkJson';
import { ProgramStatusMirror, type ProgramStatusUpdate } from './programStatusMirror';

/** The stream's schema version, checked in the Hello exchange (OD-470 (j), (v)). */
const SCHEMA_VERSION = LINK_ROOTS.find((root) => root.name === 'BrowserStatusFrame')!.schemaVersion;

/** Why the stream ended: a typed code (the error catalog's), text for display. */
export class BrowserStatusStreamError extends Error {
  readonly code: string;

  constructor(code: string, message: string) {
    super(message);
    this.code = code;
  }
}

export interface BrowserStatusStreamHandlers {
  /** After the snapshot and after every delta. */
  onStatus: (update: ProgramStatusUpdate) => void;
  /** Once, when the stream ends for a reason other than close(). */
  onEnd: (error: BrowserStatusStreamError) => void;
}

function encodeHello(applicationStartId: string): Uint8Array {
  const builder = new Builder(128);
  const start = builder.createString(applicationStartId);
  const hello = Hello.createHello(builder, Role.browser, start, SCHEMA_VERSION, 0);
  BrowserStatusFrame.finishBrowserStatusFrameBuffer(
    builder, BrowserStatusFrame.createBrowserStatusFrame(builder, BrowserStatusMessage.hello, hello));
  return builder.asUint8Array();
}

/** The error frame a side sends before it closes on a Hello of another schema version. */
function encodeVersionMismatch(message: string): Uint8Array {
  const builder = new Builder(256);
  const code = builder.createString('link_schema_version_mismatch');
  const text = builder.createString(message);
  const details = LinkError.createDetailsVector(builder, []);
  const producer = builder.createString('browser');
  const error = ErrorFrame.createErrorFrame(builder, LinkError.createLinkError(builder, code, text, details, producer));
  BrowserStatusFrame.finishBrowserStatusFrameBuffer(
    builder, BrowserStatusFrame.createBrowserStatusFrame(builder, BrowserStatusMessage.error, error));
  return builder.asUint8Array();
}

function linkErrorOf(frame: ErrorFrame): BrowserStatusStreamError {
  const error = frame.error(new LinkError());
  return new BrowserStatusStreamError(
    error?.code() ?? 'program_cycle_projection_invalid',
    error?.message() ?? 'The Program status stream ended with an error.',
  );
}

function invalid(message: string): BrowserStatusStreamError {
  return new BrowserStatusStreamError('program_cycle_projection_invalid', message);
}

export class BrowserStatusStream {
  private readonly socket: WebSocket;
  private readonly applicationStartId: string;
  private readonly handlers: BrowserStatusStreamHandlers;
  private readonly mirror = new ProgramStatusMirror();
  private helloReceived = false;
  private ended = false;

  /**
   * `url`: Composer's status stream; `applicationStartId`: the start the
   * page belongs to (its Hello names it; Composer's Hello must name it too).
   */
  constructor(url: string, applicationStartId: string, handlers: BrowserStatusStreamHandlers) {
    this.applicationStartId = applicationStartId;
    this.handlers = handlers;
    this.socket = new WebSocket(url);
    this.socket.binaryType = 'arraybuffer';
    this.socket.onopen = () => this.socket.send(encodeHello(applicationStartId));
    this.socket.onmessage = (event: MessageEvent) => this.receive(event.data);
    this.socket.onclose = () => this.end(new BrowserStatusStreamError(
      'program_runner_unavailable', 'The Program status stream closed.'));
  }

  /** Ends the stream without reporting it. */
  close(): void {
    this.ended = true;
    this.socket.close();
  }

  private end(error: BrowserStatusStreamError): void {
    if (this.ended) return;
    this.ended = true;
    this.socket.close();
    this.handlers.onEnd(error);
  }

  private receive(data: unknown): void {
    if (this.ended) return;
    try {
      if (!(data instanceof ArrayBuffer)) throw invalid('The Program status stream sent text.');
      const bb = new ByteBuffer(new Uint8Array(data));
      if (!BrowserStatusFrame.bufferHasIdentifier(bb)) throw invalid('The Program status frame is not MFBS.');
      const frame = BrowserStatusFrame.getRootAsBrowserStatusFrame(bb);
      switch (frame.messageType()) {
        case BrowserStatusMessage.hello:
          this.hello(frame.message(new Hello()) as Hello);
          return;
        case BrowserStatusMessage.status: {
          if (!this.helloReceived) throw invalid('Program status arrived before the Hello.');
          const bytes = (frame.message(new BrowserStatusRelay()) as BrowserStatusRelay).frameArray();
          if (bytes === null) throw invalid('The Program status frame is empty.');
          this.status(bytes);
          return;
        }
        case BrowserStatusMessage.error:
          this.end(linkErrorOf(frame.message(new ErrorFrame()) as ErrorFrame));
          return;
        default:
          throw invalid('The Program status frame has no message.');
      }
    } catch (reason) {
      this.end(reason instanceof BrowserStatusStreamError ? reason
        : invalid(reason instanceof Error ? reason.message : 'The Program status frame is unreadable.'));
    }
  }

  private hello(hello: Hello): void {
    if (this.helloReceived) throw invalid('A second Hello on the Program status stream.');
    if (hello.schemaVersion() !== SCHEMA_VERSION) {
      const message = `The Program status stream uses schema version ${hello.schemaVersion()}, `
        + `this page ${SCHEMA_VERSION}.`;
      this.socket.send(encodeVersionMismatch(message));
      throw new BrowserStatusStreamError('link_schema_version_mismatch', message);
    }
    if (hello.role() !== Role.composer) throw invalid('The Program status stream is not Composer\'s.');
    if (hello.applicationStartId() !== this.applicationStartId) {
      throw new BrowserStatusStreamError(
        'stale_application_start_id', 'ManyForge restarted since this page was loaded.');
    }
    this.helloReceived = true;
  }

  /** One relayed P2 frame (the exact P2Frame bytes, "MFP2"). */
  private status(bytes: Uint8Array): void {
    const bb = new ByteBuffer(bytes);
    if (!P2Frame.bufferHasIdentifier(bb)) throw invalid('A relayed Program status frame is not MFP2.');
    const frame = P2Frame.getRootAsP2Frame(bb);
    switch (frame.messageType()) {
      case P2Message.snapshot: {
        const snapshot = frame.message(new P2Snapshot()) as P2Snapshot;
        this.handlers.onStatus(this.mirror.snapshot(tableJson(snapshot.bb!, snapshot.bb_pos, 'P2Snapshot')));
        return;
      }
      case P2Message.delta: {
        const delta = frame.message(new P2Delta()) as P2Delta;
        this.handlers.onStatus(this.mirror.delta(tableJson(delta.bb!, delta.bb_pos, 'P2Delta')));
        return;
      }
      case P2Message.error:
        this.end(linkErrorOf(frame.message(new ErrorFrame()) as ErrorFrame));
        return;
      default:
        throw invalid('A relayed Program status frame is neither a snapshot nor a delta.');
    }
  }
}
