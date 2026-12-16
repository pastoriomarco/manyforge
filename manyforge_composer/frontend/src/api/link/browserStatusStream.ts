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
import { ErrorDetails } from '../../generated/fbs/manyforge/link/error-details';
import { ErrorDetailsLinkVersion } from '../../generated/fbs/manyforge/link/error-details-link-version';
import { ErrorDetailsNone } from '../../generated/fbs/manyforge/link/error-details-none';
import { ErrorDetailsValidationProblem } from '../../generated/fbs/manyforge/link/error-details-validation-problem';
import { ErrorFrame } from '../../generated/fbs/manyforge/link/error-frame';
import { ErrorReason } from '../../generated/fbs/manyforge/link/error-reason';
import { Hello } from '../../generated/fbs/manyforge/link/hello';
import { LinkError } from '../../generated/fbs/manyforge/link/link-error';
import { P2Delta } from '../../generated/fbs/manyforge/link/p2-delta';
import { P2Frame } from '../../generated/fbs/manyforge/link/p2-frame';
import { P2Message } from '../../generated/fbs/manyforge/link/p2-message';
import { P2Snapshot } from '../../generated/fbs/manyforge/link/p2-snapshot';
import { ProblemKind } from '../../generated/fbs/manyforge/link/problem-kind';
import { Role } from '../../generated/fbs/manyforge/link/role';
import { ValidationProblem } from '../../generated/fbs/manyforge/link/validation-problem';
import type { ErrorReference } from '../../state/errorReference';
import { LINK_ROOTS } from '../../generated/fbs/link_descriptors.generated';
import { LinkJsonError, tableJson, type JsonObject } from './linkJson';
import { ProgramStatusMirror, ProgramStatusMirrorError, type ProgramStatusUpdate } from './programStatusMirror';

/** The stream's schema version, checked in the Hello exchange (OD-470 (j), (v)). */
const SCHEMA_VERSION = LINK_ROOTS.find((root) => root.name === 'BrowserStatusFrame')!.schemaVersion;
/** P2Frame's file identifier ("MFP2"), from the generated root rows: flatc
 * writes an identifier helper only for the root of the schema it compiles
 * (browser_status.fbs), not for an included root (p2.fbs). */
const P2_IDENTIFIER = LINK_ROOTS.find((root) => root.name === 'P2Frame')!.identifier;

/** error_details.fbs ExternalText's canonical-JSON view. */
export interface LinkExternalText {
  text: string;
  cut: boolean;
}

/** error_details.fbs ErrorCause's canonical-JSON view (one level deep). */
export interface LinkErrorCause {
  code: string;
  reason?: string;
  producer: string;
  external_text?: LinkExternalText;
  reference?: ErrorReference;
}

/** error_details.fbs LinkError's canonical-JSON view (linkJson.ts). */
export interface LinkErrorFields extends LinkErrorCause {
  details: JsonObject;
  cause?: LinkErrorCause;
}

/**
 * Why the stream ended, as a typed error whole (C18, C19): a peer's error
 * frame as sent, or the stream's own (producer `browser`). It carries no
 * text: the catalog renders it where the UI presents the error.
 */
export class BrowserStatusStreamError extends Error implements LinkErrorFields {
  readonly code: string;
  readonly reason?: string;
  readonly details: JsonObject;
  readonly producer: string;
  readonly cause?: LinkErrorCause;
  readonly external_text?: LinkExternalText;
  readonly reference?: ErrorReference;

  constructor(error: LinkErrorFields) {
    super(error.code);
    this.code = error.code;
    if (error.reason !== undefined) this.reason = error.reason;
    this.details = error.details;
    this.producer = error.producer;
    if (error.cause !== undefined) this.cause = error.cause;
    if (error.external_text !== undefined) this.external_text = error.external_text;
    if (error.reference !== undefined) this.reference = error.reference;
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

/**
 * The error frame the browser sends before it closes for a peer defect (C21):
 * the stream's own error, typed (an invalid frame with its reason, or a Hello
 * of another schema version with link_version details, as C++ sends it,
 * execution_event_stream.hpp:321-326).
 */
function encodeError(error: BrowserStatusStreamError): Uint8Array {
  const builder = new Builder(256);
  let detailsType = ErrorDetails.none;
  let details: number;
  if (error.code === 'link_schema_version_mismatch') {
    detailsType = ErrorDetails.link_version;
    ErrorDetailsLinkVersion.startErrorDetailsLinkVersion(builder);
    ErrorDetailsLinkVersion.addExpectedVersion(builder, BigInt(error.details.expected_version as number));
    ErrorDetailsLinkVersion.addReceivedVersion(builder, BigInt(error.details.received_version as number));
    details = ErrorDetailsLinkVersion.endErrorDetailsLinkVersion(builder);
  } else if (error.code === 'program_cycle_projection_invalid') {
    // Every reason of this code has the validation_problem arm; a reader's or
    // the mirror's refusal names the typed problem and where it happened.
    detailsType = ErrorDetails.validation_problem;
    const problem = error.details.problem as { path: string; problem: keyof typeof ProblemKind } | undefined;
    let written = 0;
    if (problem !== undefined) {
      const path = builder.createString(problem.path);
      ValidationProblem.startValidationProblem(builder);
      ValidationProblem.addPath(builder, path);
      ValidationProblem.addProblem(builder, ProblemKind[problem.problem]);
      written = ValidationProblem.endValidationProblem(builder);
    }
    ErrorDetailsValidationProblem.startErrorDetailsValidationProblem(builder);
    if (problem !== undefined) ErrorDetailsValidationProblem.addProblem(builder, written);
    details = ErrorDetailsValidationProblem.endErrorDetailsValidationProblem(builder);
  } else {
    details = ErrorDetailsNone.createErrorDetailsNone(builder);
  }
  const code = builder.createString(error.code);
  const producer = builder.createString(error.producer);
  LinkError.startLinkError(builder);
  LinkError.addCode(builder, code);
  // The stream's own reasons are the InvalidReason values.
  if (error.reason !== undefined) LinkError.addReason(builder, ErrorReason[error.reason as InvalidReason]);
  LinkError.addDetailsType(builder, detailsType);
  LinkError.addDetails(builder, details);
  LinkError.addProducer(builder, producer);
  const frame = ErrorFrame.createErrorFrame(builder, LinkError.endLinkError(builder));
  BrowserStatusFrame.finishBrowserStatusFrameBuffer(
    builder, BrowserStatusFrame.createBrowserStatusFrame(builder, BrowserStatusMessage.error, frame));
  return builder.asUint8Array();
}

/** The stream's end for a peer's error frame: the peer's LinkError whole (`error` is required). */
function linkErrorOf(frame: ErrorFrame): BrowserStatusStreamError {
  const error = frame.error(new LinkError())!;
  // The view tableJson wrote from LinkError's descriptors is LinkErrorFields.
  return new BrowserStatusStreamError(tableJson(error.bb!, error.bb_pos, 'LinkError') as unknown as LinkErrorFields);
}

/** The stream's own end: a typed code with its details, producer `browser`. */
function own(code: string, details: JsonObject = {}): BrowserStatusStreamError {
  return new BrowserStatusStreamError({ code, details, producer: 'browser' });
}

/** Why a frame from Composer cannot be applied (`program_cycle_projection_invalid`'s reasons). */
type InvalidReason =
  | 'not_binary' | 'wrong_identifier' | 'frame_before_hello' | 'second_hello' | 'unexpected_role'
  | 'unknown_message' | 'relay_missing' | 'reader_refused' | 'mirror_refused';

/**
 * A frame the stream cannot apply (a peer defect). `refusal`: the typed
 * problem a reader or the mirror refused with, and where (C19): details
 * `problem` = {path: table.member, problem: ProblemKind}.
 */
function invalid(
  reason: InvalidReason,
  refusal?: { problem: string; table: string; member: string },
): BrowserStatusStreamError {
  const details: JsonObject = refusal === undefined ? {} : {
    problem: { path: [refusal.table, refusal.member].filter((part) => part !== '').join('.'), problem: refusal.problem },
  };
  return new BrowserStatusStreamError({
    code: 'program_cycle_projection_invalid', reason, details, producer: 'browser',
  });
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
    this.socket.onclose = () => this.end(own('program_runner_unavailable'));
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
      if (!(data instanceof ArrayBuffer)) throw invalid('not_binary');
      const bb = new ByteBuffer(new Uint8Array(data));
      if (!BrowserStatusFrame.bufferHasIdentifier(bb)) throw invalid('wrong_identifier');
      const frame = BrowserStatusFrame.getRootAsBrowserStatusFrame(bb);
      switch (frame.messageType()) {
        case BrowserStatusMessage.hello:
          this.hello(frame.message(new Hello()) as Hello);
          return;
        case BrowserStatusMessage.status: {
          if (!this.helloReceived) throw invalid('frame_before_hello');
          const bytes = (frame.message(new BrowserStatusRelay()) as BrowserStatusRelay).frameArray();
          if (bytes === null) throw invalid('relay_missing');
          this.status(bytes);
          return;
        }
        case BrowserStatusMessage.error:
          this.end(linkErrorOf(frame.message(new ErrorFrame()) as ErrorFrame));
          return;
        default:
          throw invalid('unknown_message');
      }
    } catch (error) {
      // A peer defect: the stream's own error, or a reader's or the mirror's
      // refusal. Anything else (a defect in the UI code, e.g. onStatus) is not
      // the peer's and propagates.
      let defect: BrowserStatusStreamError;
      if (error instanceof BrowserStatusStreamError) defect = error;
      else if (error instanceof LinkJsonError) defect = invalid('reader_refused', error);
      else if (error instanceof ProgramStatusMirrorError) defect = invalid('mirror_refused', error);
      else throw error;
      // C21: the typed error frame first (WebSocket.send queues, never blocks), then the close.
      this.socket.send(encodeError(defect));
      this.end(defect);
    }
  }

  private hello(hello: Hello): void {
    if (this.helloReceived) throw invalid('second_hello');
    if (hello.schemaVersion() !== SCHEMA_VERSION) {
      throw own('link_schema_version_mismatch',
        { expected_version: SCHEMA_VERSION, received_version: hello.schemaVersion() });
    }
    if (hello.role() !== Role.composer) throw invalid('unexpected_role');
    if (hello.applicationStartId() !== this.applicationStartId) {
      // Not a peer defect: Composer restarted since this page loaded (the page
      // is stale), so the browser ends without an error frame.
      this.end(own('stale_application_start_id'));
      return;
    }
    this.helloReceived = true;
  }

  /** One relayed P2 frame (the exact P2Frame bytes, "MFP2"). */
  private status(bytes: Uint8Array): void {
    const bb = new ByteBuffer(bytes);
    if (!bb.__has_identifier(P2_IDENTIFIER)) throw invalid('wrong_identifier');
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
        throw invalid('unknown_message');
    }
  }
}
