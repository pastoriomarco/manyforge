> Docs entrypoint: [`../INDEX.md`](../INDEX.md)

# Operator clients: running a cell from your own panel or program

An operator client is any program that operates a running cell: it loads a
Scenario, starts the Program, stops it, answers its questions, acknowledges
alarms, reads and writes keys, and shows the state. A touch panel, a web page,
a gateway to a PLC and a script are all operator clients. They use the same
REST routes and the same `/ws/control` session as the ManyForge GUI, so
nothing the GUI can do is out of reach.

This page says how to build one: which calls to make, in which order, and
which rules every call follows. Exact request and response shapes are in the
[Composer REST API](../reference/REST_API.md) (generated; the full schemas are
at `/openapi.json` while Composer runs) and the
[Control WebSocket](../reference/CONTROL_WEBSOCKET.md). A small working client
is in [examples/runtime_client](../../examples/runtime_client/README.md).

ManyForge's Stops and motion controls are not safety-rated. A client's Stop
button is an operational Stop, never an emergency stop, and a client must not
be the only way to stop a machine. Emergency stops and protective devices
belong to the plant's own safety system.

## Where to connect

A client talks to **Composer**, `http://<host>:9000`, for every call on this
page (REST and `/ws/control`). Headless's own port (9010) is an internal
service boundary on the host and is not a client address.

Composer's ingress is open: it does not authenticate callers. Run it on a
trusted network. When a deployment needs authentication or TLS, put them in
front of Composer in the deployment's own ingress (for example a reverse
proxy); a caller's `source_label` is attribution in History and alarms, not
authority.

A client that is not a browser (a script, a gateway, a native panel) sends no
`Origin` header and is accepted. A browser page served from another origin is
refused by Composer's CORS rules (allowed origins: `MANYFORGE_CORS_ORIGINS`;
the default is the development GUI's origin) and `/ws/control` accepts a
browser only from its own origin or a configured one. Serve a browser client
from Composer's own address, or through a proxy that does.

## Rules every change follows

The full rules are in [Composer REST API: Change requests](../reference/REST_API.md#change-requests).
For operator commands:

- **Request key.** Every request that changes something carries a new
  `request_key`: 32 random hexadecimal characters, one per attempt. A new
  attempt gets a new key. The same key sent again returns that command's row
  and runs nothing twice, which is how to retry after a lost answer.
- **Application start id.** A request that names a value made during one start
  of ManyForge also carries `application_start_id`, read from
  `GET /api/runtime`. Reads of a run (`runtime-controls`, `blackboard-values`)
  carry it as the query `application_start_id=<id>`; without it the server
  refuses with `start_identity_required`. When ManyForge restarts, every id and
  revision a client holds is old: a command carrying it is refused with
  `stale_application_start_id`, and a read of a run answers as if the run were
  unknown (`program_run_not_found`). Read `/api/runtime` again, then read every
  state again before the next command.
- **Fence values.** Commands that act on a run, a question or an alarm repeat
  the revision the client read (`expected_cycle_generation`, `offer_revision`,
  `expected_record_revision`, ...). A refusal means the state moved: read it
  again and let the operator decide again. Never resend an old body.
- **Source label.** `source_label` names the sender (for example `hmi_panel_1`).
  It appears in History and in alarm acknowledgements.
- **Answers.** A command is answered when it is accepted. What the cell does
  next is read from the status, never assumed from the answer. A refusal is an
  HTTP error whose body is `{"detail": {"code": ..., "message": ...}}`: decide
  by `detail.code`.
- **Stop is never refused for identity.** Stop all and Halt carry no start id
  and are accepted without a request key (they are given one).

## Follow the state

Two ways, with the same values:

- **`/ws/control`** pushes a complete `snapshot` and then `delta` messages when
  something changes. The client answers the heartbeat (`heartbeat_echo`) and
  returns `state_applied` for each state it merged; the server stops sending
  state until it gets the credit, and ends a session that does not echo.
  `snapshot.control` holds the Program cycle (`cycle_state`, `program_run_id`,
  `allowed_commands`, with a reason when a command is not allowed) and
  `snapshot.shell` holds the cell's facts: `component_state`, `cell_latch`,
  `io_signals`, `run_readiness`, `global_rules`, `alarms`, `program_cycle`,
  `apply_commands` and the History watermark. A delta carries a shell key again
  when its value changes. See [Control WebSocket](../reference/CONTROL_WEBSOCKET.md)
  for the exact protocol (one version, named in its table).
- **REST reads** return the same facts when a client prefers to poll or only
  needs one value: `GET /api/cycle/status`, `/api/program/readiness`,
  `/api/components`, `/api/cell/latch`, `/api/execution/alarms`, `/api/io`.

After a disconnect, reconnect and read the new snapshot: a session carries no
replay. The Program keeps running when a client disconnects.

## The operator's actions

| The operator wants to | Call |
|---|---|
| Load a Scenario | `POST /api/scenario/load`; follow its row in `apply_commands` (below) |
| Know which Scenario is loaded | `GET /api/scenarios/current` |
| See whether Execute is possible | `GET /api/program/readiness` (`can_execute`, `blocked_reasons`) |
| Execute | `POST /api/program/runs` |
| Run, Stop or Resume motion groups | `POST /api/program/runs/{id}/motion-start`, `/motion-stop`, `/resume-motion` |
| Stop all | `POST /api/execution/stop-all` |
| Halt, then continue or end the halted run | `POST /api/execution/halt`; `POST /api/program/runs/{id}/resume-halt` or `/reset` |
| Reset the Program cycle | `POST /api/program/cycle/reset` |
| Enable a component after a fault | `GET /api/components/{id}/recover-enable/preflight`, then `POST /api/components/{id}/recover-enable` |
| Answer a question or take a recovery action | `POST /api/cycle/recovery-actions` |
| Acknowledge alarms | `POST /api/execution/alarms/{condition_id}/acknowledge` or `/acknowledge-all` |
| Read or write keys | see Keys |
| Read inputs, set a manual output | `GET /api/io`, `POST /api/io/{signal_id}/set` |
| See recent stops, faults and answers | `GET /api/execution/history` |

### Load

`POST /api/scenario/load` with `path` (a Scenario folder), `discard_unsaved` and
a `request_key` answers at once with a command row. The Load then runs. Read
`apply_commands` of `GET /api/deployment/workspace` (or of the `/ws/control`
snapshot `shell`) and find the row by its `request_key`: `end` is null while it
runs; when it ends, `end.outcome` is `succeeded`, `refused`, `failed`, `unknown`
or `interrupted`, and `end.error` holds the typed error. A Load replaces the
cell's Scenario, so a client offers it only when the operator asks for it.

### Execute

Execute names what runs: the applied Scenario's `scenario_id`,
`source_document_digest` and the applied record digest
(`GET /api/program/applied`, members `scenario_id`, `source_document_digest`,
`source.record_digest`) and the Draft's `draft.programRevision`
(`GET /api/program/workspace`). Whether Execute is allowed is the backend's
decision: read `run_readiness` or `/api/program/readiness` and show
`blocked_reasons` instead of guessing. Execute moves the cell.

### Stop, Halt, Reset

Stop all and Halt are never refused for a stale identity, and a Stop needs no
state to be read first. After Stop all, a client does not continue motion
automatically: the operator decides what to do, using the cycle state and the
offers the Program makes.

Reset takes the cycle's current identity from `GET /api/cycle/status`
(`program_run_id`, `cycle_generation`, `cycle_claim_generation`,
`terminal_or_settlement_reference`) and options for what to restore (initial
scene, robot position, stored values).
Every Reset also releases a manual operation that has ended but still holds the
cell, for example one stopped by a component fault. It does not stop a manual
operation that is still moving.

### Questions and recovery offers

A Program can ask the operator a question (an *operator choice* node) and, after
a failure, offers recovery actions. Both are read from
`GET /api/program/runs/{id}/runtime-controls?application_start_id=<id>`: `operator_questions` (each with
`message`, `severity` and `options`) and `recovery_offers`. An answer or action
goes to `POST /api/cycle/recovery-actions` with the `offer_id`, `offer_revision`
and the chosen `action_id` (an option id for a question). The offer's revision
fences the answer: an answer to a question that has already changed is refused
and the client shows the new one. A client keeps the offer id and revision of
the question the operator is looking at and sends exactly those; it never
looks the question up again by position. Answering a question produces no motion by
itself.

### Alarms

`GET /api/execution/alarms` lists alarms with typed members: `title`, `message`,
`priority`, `lifecycle_state`, `acknowledgement_required`, `acknowledged`,
`activation_id`, `record_revision` and the rest of the record (see the
`AlarmsRead` schema). Acknowledge one with its `activation_id` and
`expected_record_revision`, and `confirmed: true`; acknowledge all with
`unacknowledged_membership` (the complete list, not the alarms page, which
holds 32 by default) sorted by `condition_id`, `activation_id`,
`record_revision`, and the `generation` of the same read as
`expected_generation`. One request acknowledges all or, when the membership or
generation moved, none. The same list is `shell.alarms` in
`/ws/control`.

### Keys

- **Persistent keys** (`access: write` or `read_write`, kept across restarts):
  `GET /api/program/persistent-values` lists them with their stored values;
  `POST /api/program/persistent-values` stores one (the body names the project
  path and the Program revision read from the GET). This works with or without
  a run. Use them for values an operator sets: dimensions, switches.
- **Run keys**: `GET /api/program/runs/{id}/blackboard-values?application_start_id=<id>` reads every
  declared key of the run (counters, states, `motion_group_state.<group>`);
  `POST` to the same path writes a writable key, fenced by `run_revision`.
- **Authored status text.** A Program writes what the cell is doing into a
  `string` key (for example with Set value); a client reads and shows it. The
  Program, not the client, decides the text.

A key's declaration has no label, unit or limits: those belong to the client's
screen, and a range a value must respect is enforced by the Program (for example
with a clamp). See [Blackboard keys](../authoring/BLACKBOARD_KEYS.md).

### Errors and their texts

Errors and alarms carry typed codes. The same texts the ManyForge GUI shows are
served by `GET /api/error-catalog`: one row per code, reason or event token with `compact` (one line)
and `full` text (`manyforge.error_catalog.v1`). Show the compact text and offer
the full text as detail; for a code the catalog does not have, show the
producer's `message`. The GUI also appends the producer's message and a few
details to the full text; a client may do the same. Never decide by text.

### History

`GET /api/execution/history` pages the recorded events; the History watermark
in the `/ws/control` shell says when rows were added after the last one a client
read. See [Control WebSocket](../reference/CONTROL_WEBSOCKET.md).

## A client's start-up checklist

1. `GET /api/runtime`: keep `application_start_id`.
2. `GET /api/error-catalog`: keep the texts.
3. Open `/ws/control` and wait for the first snapshot.
4. Show the readiness, the cycle state and the alarms from it.
5. Send commands only from what the snapshot allows, one at a time, and show
   the refusal's compact text when the server refuses.
6. On a reconnect, or on `stale_application_start_id`, start again at step 1.
