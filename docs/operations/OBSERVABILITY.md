# Observability — Logs, Endpoints, Diagnostic Capture

Where ManyForge's logs go, which REST endpoints report which state, and what
to capture for a bug report.

For symptom-to-cause mapping see
[`TROUBLESHOOTING.md`](TROUBLESHOOTING.md). For the full route reference,
see [`../reference/REST_API.md`](../reference/REST_API.md) (generated from the
FastAPI app).

## Logs

ManyForge does **not** ship a unified log file. All workbench processes write
to the workbench container's console, captured by Docker; runtime and alarm
events go to the Historian and are read through REST; the AI assistant
component's bridge also writes a JSONL audit file.

### Workbench console

- **Where**: the workbench container's console. Child-process output
  (Composer, Headless API, Program runner, ROS host) is inherited by it:
  `docker logs --timestamps --tail 200 manyforge-development-workbench` (or
  the `MANYFORGE_DEV_CONTAINER_NAME` you set); `--timestamps` prefixes each
  line with the UTC time Docker received it, which matches History's UTC
  times (shown in the History rows' tooltips). Docker rotates it at 50 MB × 3 files. `./scripts/compose-dev.sh stop`
  keeps the last 10 MB, with those times, under the runtime root's `evidence/`
  (see [`DEVELOPMENT_WORKBENCH.md`](DEVELOPMENT_WORKBENCH.md)).
- **Python process format** (Composer, Headless API, Program runner): one
  JSON object per line on stderr, from
  `manyforge_headless_api/logging_setup.py`, with `timestamp` (UTC, ISO-8601
  with microseconds and a trailing `Z`), `mono_ns` (CLOCK_MONOTONIC),
  `level`, `process` (`composer`, `headless_api` or `program_runner`), `pid`,
  `logger` and `event` (the message), plus `exception` (the traceback) and
  any call-site fields; a call-site field that collides with one of these
  appears as `extra_<name>`. `uvicorn.access`, `httpx` and `httpcore` are
  quieted to WARNING. Each process takes `--log-level` (`DEBUG`, `INFO`,
  `WARNING`, `ERROR`; for the Headless API on `serve`): Composer defaults to
  INFO and adds one line per request (path, status, duration_ms, client);
  the Headless API and the Program runner default to INFO. Uvicorn's own
  start and error lines keep uvicorn's text format.
- **Fatal signals**: on SIGSEGV, SIGFPE, SIGABRT, SIGBUS or SIGILL,
  Composer, the Headless API and the Program runner write every thread's
  Python traceback to stderr (`Fatal Python error: …`), then end as before.
- **Component actions**: Prepare, Enable, Disable, Recover and the other
  component actions end `succeeded`, `failed` with a typed error (and the
  vendor's code and text when the controller gave one), or `unknown` when
  their effect could not be confirmed; nothing resends an `unknown` action.
  The latest result is the component's `last_action` in `GET /api/components`.
  What comes next is decided from the component's current state.

### Application end and fault lines

These lines go to the same console (the workbench) or journald (the
operator launcher's `standard` profile):

- `<process> exited with status N` (or `with signal N`), from the Manager,
  where `<process>` is `headless`, `program_runner`, `composer` or
  `execution_host`: that process exited, so the Manager ended the whole
  application. Read the lines before it for the cause.
- `{"code":"manager_planned_stop_overrun","outcome":"…"}` and
  `{"code":"execution_host_planned_stop_overrun","outcome":"…"}`: while the
  application was ending, the Manager's or the execution host's Halt of
  the cell was refused, could not be made, or its state could not be read
  (`outcome` says which), and shutdown continued. Check that the robot has
  stopped.
- `application stop: waiting at <step>: <what>`, then
  `application stop: <step> complete`, `application stop: <process> exited
  pid=N status=N` (or `signal=N`) or `application stop: manager_records
  written`: the Manager's stop, step by step (`halt`, each application
  process, `manager_records`). The execution host's steps show as
  `native shutdown entering/waiting at <phase> …`, starting with
  `planned-halt`. No step has a time limit; the last such line names where a
  stop that does not end is waiting.
- `{"code":"application_stop_forced","step":"…"}`: a second stop request
  came while the stop was waiting at that step; the processes still running
  were ended. Each one gets
  `{"code":"application_process_killed","role":"…","pid":N}`. The Manager
  then ends with status 74 (a stop that did not complete; also when the
  execution host's exit was not clean or the Halt did not complete), and
  the next start reports the shutdown as unclean or not verified.
- `manyforge_journal_drain queued=N`: the execution host's operation journal
  starts writing its last N records at shutdown. Records it could not write
  are counted afterwards in `operation_journal_records_lost`.
- `manager_liveness_packet_refused` in History: the execution host refused a
  malformed or unexpected message from the Manager and latched its internal
  fault, with the cause; motion stays blocked until the application is started
  again.
- `{"code":"execution_host_late_reply","exchange":"…","waited_ms":…}`:
  a Manager request to the execution host (`exchange`) was still unanswered
  at the Manager's next tick, `waited_ms` after it was sent. Information
  only: nothing is halted, the host keeps running and does not count as
  faulted; meanwhile other requests to it answer `execution_host_late`. Its
  answer is logged as `{"code":"execution_host_late_reply_settled","exchange":"…"}`.
  A long Host Apply logs it as a matter of course; a status or liveness
  request that stays unanswered points to a stalled host: keep the log and
  report it.
- `execution host start-up: …` (`pid=… runtime_unit=…`, `command surface
  ready`, `serving the Manager channel`), then the Manager's `execution host
  launched: pid=…; waiting for its readiness` and `execution host ready:
  pid=…`: the host's start-up steps; the launch has no time limit, so the
  last line names where it waits.
- `kernel rpc timing: command=… pid=… elapsed_us=…`: one Manager request to
  the host that took more than 200 ms (at most one line per second per
  request kind).
- `native projection preparation started: pid=… binding=…`, then
  `native projection preparation answered: … elapsed_ms=…` (or `ended
  without its reply`): one projection preparation, which has no time limit.
- `execution host exchanges abandoned: the application is stopping`: the
  stop ended the host requests that were waiting for their answers; a
  reply that arrives later is logged as `abandoned exchange reply settled:
  pid=… exchange=…` (`abandoned liveness reply settled: …` on the liveness
  channel).
- `manyforge_fault code=<code> …`: an internal fault or stall, named by its
  code. Keep the log and report it.

#### How the application ended

When the application ends because a process exited, a stop signal came,
`shutdown_runtime` was requested, the Manager failed (an internal error, or
a failed start of the processes that start after the first baseline), the
execution host's event stream was lost while the host was still running, or
the Manager's urgent-control link to the execution host (the link its Stops
travel on) was lost while the host was still running, the
Manager keeps that first event in memory and, once its stop has ended, writes
it once to `current/manager-run/application-end.json`
(`manyforge.application_end.v2`): `ended_by` (`process_exit`, `stop_signal`,
`shutdown_runtime`, `manager_failure`, `execution_host_stream_lost` or
`urgent_link_lost`, its
reason in the Manager's log line), `process` (for `process_exit`: its
`role`, `pid`, `exit_status` or `signal`, and `core_dumped`; for
`execution_host_stream_lost`: the execution host's exit that the stop
reaped, when there was one; otherwise null),
`history_delivery` and `ended_at_wall` (UTC). `history_delivery` is null when
the stop confirmed that History holds every operation record the execution
host's journal kept (or there was no History or no execution host);
otherwise it names why it could not: `cause` is `peer_exit` (a process that
delivers History ended first: `role` and its `error`), `chain_break` (an
operation record arrived out of sequence: its `position`, the
`expected_predecessor` and the `received_predecessor`), `writer_loss` (an
operation record could not be written or forwarded: its `position` and the
`error` of the writer that lost it, Headless's own when Headless lost it),
`host_final_export_failed` (the execution host sealed its journal
but its final export did not succeed, so it exited with status 86: `role`
`execution_host` and its exit `error`) or `forced` (a second stop request:
`forced_step`); members that do
not apply are null. Such a stop is incomplete. When no Headless ever opened
its History writes connection, no delivery by Headless is judged and no
failure is recorded for it. The launcher reads a record of
the previous build (`manyforge.application_end.v1`, without
`history_delivery`) as well. A Manager that fails while it starts up, or is
killed, writes no file; a failed write is logged as
`application end record not written: …`. After the Manager exits, the
launcher copies the file into the run's `session.json`
(`manyforge.workbench_session.v3`, field `application_end`) together with the
Manager's own exit (`manager_exit`: `exit_status` or `signal`). The next
start's previous-run report (`manyforge.workbench_previous_session.v5`)
carries it as `application_end`, null when the run has none, with its time as
`ended_at_utc_ns` (UTC nanoseconds as decimal text, converted from the file's
`ended_at_wall`), together with `started_at_utc_ns` (the previous run's start
in decimal-text UTC nanoseconds, null when its `session.json` could not be read) and
`reported_at_utc_ns` (when the launcher wrote the report). History files the
report under the previous run's start; with `started_at_utc_ns` null its time
is shown as unknown. A session of
an older build, archived at an upgrade, has an unknown shutdown; its report
names the older marker format in `archived_older_marker` (null otherwise), and
the unclean-session alarm says it came from an older build and names its
archive (`previous-runs/<id>`).

#### Crash output

Core dumps are off by default: every process the launchers and the Manager
start (the Manager, the execution host and its component processes, Headless,
the Program runner, Composer) runs with the soft core-file size limit at 0.
The site settings member `core_dumps` (`{"enabled": true, "max_bytes": …}`,
see [Site settings](DEVELOPMENT_WORKBENCH.md#site-settings)) turns them on:
the soft limit is then `max_bytes`, at most the hard limit, which ManyForge
never raises. Where a core goes and how long it is kept are decided by the
host's `kernel.core_pattern` and its crash handler, not by ManyForge, which
changes neither: with a file name or path the kernel writes the core there
(a relative path is relative to the crashed process's working directory,
inside the container for the workbench); with a pipe to a crash handler
(`|…`, such as systemd-coredump or apport) the kernel passes the dump to that
program, and what it keeps follows that program's own configuration.
`max_bytes` bounds each core; ManyForge does not bound how many are kept.
Headless, the Program runner and Composer start with `-X faulthandler`: on a
fatal signal they print the Python traceback of every thread to their output
(the console or journald), then end as before.

### Assistant bridge audit

The AI assistant component's bridge writes its audit JSONL to
`<execution run root>/controller-launch-artifacts/<component_id>/assistant-audit.jsonl`;
in the workbench that is
`/tmp/manyforge-state/current/execution-run/controller-launch-artifacts/<component_id>/assistant-audit.jsonl`
inside the container, which is
`.manyforge-dev/runtime/<container-name>/current/execution-run/controller-launch-artifacts/<component_id>/assistant-audit.jsonl`
on the host. It is rotated at 10 MiB, with the active
file plus 3 backups kept. It records every assistant request and tool call
with identities, hashes and outcomes (never prompts, responses or argument
values), including fail-closed rejections and upstream errors. On the next start, `current/` moves to `previous-runs/`.

### Runtime events

Runtime and alarm events are written asynchronously to the bounded Headless
Historian. Composer does not buffer, merge, or persist a second event stream.
The public read surface is:

- `GET /api/execution/history` — one bounded 32-row summary page;
- `GET /api/execution/history/{sequence}` — exact detail for one selected row;
- `GET /api/execution/history/health` — Historian writer health; and
- `GET /api/execution/alarms` — current condition-backed alarms.

The browser mounts only the current summary page and requests detail on
selection.

History never holds up the cell. A record it cannot take (its queue of 1024
is full; beyond that, 194 places only Stop records use) or cannot write is
dropped and counted, logged once per loss episode, and motion is not
affected. While records are being lost, the History health reports
`available: false` and the alarm "History is missing records" is active;
both clear by themselves once History has written its
queue empty again. A full queue means records arrived faster than History
could write them: the disk may have stalled, or the cell is recording faster
than History can write. The disk check then halts operation, and its alarm's
message says History fell behind; it clears once the queue is written.

### Collision-check timing

Each robot checks for collisions once per check period while it moves. A
check that ends one or more whole periods after it was due is late; the
periods it overran are skipped, not caught up. History records the
first late check as `runtime_collision_checks_late` with how late it was and
the check period. When more follow, it records the end of the episode, once
none was reported for a minute, with their number and the worst lateness. `GET /api/execution/diagnostics` (MCP `manyforge_read_execution_diagnostics`) shows the counts per robot in
`status.runtime_collision_checks`, one row per robot: its
`controllable_component_id`, `checks_run`, `checks_late`, `periods_skipped`
and `check_period_ns`. They are totals since the robot's motion
runtime in the execution host was last built.

### Program tick timing

The Program runner ticks each run's tree once per tick period (10 ms by
default). A tick that ends after its period is late; it is counted, and
nothing is stopped or failed for it. A run of consecutive late ticks of one
Program run writes one `manyforge_fault code=program_ticks_late` line when it
ends (at the first tick on time again, or when the run stops being ticked),
and one more every 1000 late ticks while it lasts. The line names the
`program_run_id` and `period_ns`, and gives `late_ticks` and `longest_tick_ns`
of this run of late ticks, the run's totals (`late_ticks_total`,
`longest_tick_ns_total`, `episodes_total`) and `line`/`max_lines`: one
Program run writes at most 64 such lines, after which its late ticks are only
counted.

The Program runner's full memory clean-up, which stops every runner thread,
runs at start-up, Load and Reset; there and when a run starts it sets the
long-lived objects aside so that the automatic full clean-up during a run has
little to scan. When automatic full clean-ups still ran since the previous of
these points, the point writes one `program_runner_heap_settled` line with
`point`, `automatic_full_collections` and
`longest_automatic_full_collection_ms` since the previous point,
`collection_ms` (the point's own pause; `0.000` at `run_start`, which does not
clean up) and, except at `run_start`, `frozen_objects`.

The History file is named by its event format, `history.v<N>.sqlite3`
(currently `history.v11.sqlite3`), in the History directory (`history/` under
the development state root and in an operator instance). Only the file of the
current format is opened. History keeps every UTC time as integer nanoseconds
since the epoch (`occurred_at_utc_ns` on each event and `*_utc_ns` members in
the records, such as `started_at_utc_ns` and `first_lost_utc_ns`); the REST and
MCP interfaces publish them unchanged in shape as ISO-8601 text under the
`*_wall` names (`occurred_at_wall`, `started_at_wall`, `first_lost_wall`, with
nine fraction digits and `Z`). An earlier History file
(`history.sqlite3`, or a `history.v<N>.sqlite3` with a lower number) stays on
disk unopened and unconverted, and the History panel's retention notes say
which file holds that earlier history. Older History files count toward the
2 GiB kept for previous runs and are deleted oldest first; the current file
never is. Within the file, routine events, important events (errors, Stops,
acknowledgements), Program node attempts (`program_node_attempt_finished`),
the change log (`application_started`, `apply_finished`, `applied_content`,
`applied_content_segment`, `system_time_changed`, `history_exported`) and
signal recordings (`signal_recording_saved`, `signal_recording_segment`) are
pruned separately, oldest first, each class above 1,000,000 records or its
fixed record byte budget, so a long run's node attempts never prune the
Applies, Enables and moves before them, and events never prune the change log.
The History file is at most 8 GiB (its write-ahead log comes on top). The
budgets are sized to stay inside it, at an assumed 4 bytes on disk per record
byte: the change log 512 MiB, signal recordings 256 MiB (64 recordings of
4 MiB), and the rest, after 32 MiB for failure captures, split 62/16/22
between routine events (about 774 MiB), important events (about 200 MiB) and
node attempts (about 275 MiB). The retention status reports each class's
`record_byte_limit` and the file's `database_page_byte_limit`. A batch of
records that holds a change-log record is synced to stable storage when it
commits; other batches are not.

Every row carries a hash-chain link: `chain_previous` is the digest of the row
committed before it and `chain_digest` is the SHA-256 of that link, the row's
sequence, its application start id and its event digest
(`manyforge.history_chain.v1`, in commit order, never by time). The chain
detects a row that was modified, a link that was changed and a row that is
missing without having been pruned. Pruning removes rows of each class on its
own, so the rows left around a pruned row no longer follow each other; the
retention status counts what each class pruned, and `history verify` (below)
accounts for every hole with it. The chain is not proof against someone who
rewrites the whole History file, and it does not authenticate who wrote a row.

A History page reads at most 20000 rows below its cursor, however its
filters or search match. A page that reaches that bound before it holds its
limit of events is `truncated` and its `next_before_sequence` continues the
read; such a page can be short or empty, so a reader follows
`next_before_sequence` until `truncated` is false.

History keeps the events of earlier application starts, and every event
belongs to one start: `application_start_id` (16 hex characters) is a filter,
and each row of a History page names its start. Operation, Stop, run and node
attempt numbers start from 1 again in every start, so a filter by one of them
(`operation_id`, `stop_event_id`, `program_run_id`, `node_attempt_id`,
`parent_node_attempt_id`) or by `action_span_id` means the current start unless
another start is named: add `application_start_id=<16 hex>`, or give the id in
its full form `<16 hex>/op7`. The display form as Composer shows it, for
example `operation_id=3f9a/op7`, names its start only by four characters, so
it must be the named start's, or the current start's when none is named;
otherwise the query is refused with `historian_query_invalid`.
`application_start_id` without a number lists all retained events of that
start. Time, component, type, search and alarm filters without it span every
retained start. The list of retained Program runs
(`GET /api/execution/history/discovery?kind=program_run_id`) covers the current
start, or the start named by `application_start_id`, in number order;
`kind=application_start_id` lists the starts that have retained events, newest
first. In Composer's History panel, the Start filter chooses the current start
or an earlier one.

The previous-session report and the "previous session unclean" alarm describe
the previous start: they are filed under that start, so `operation_id=7` with
the previous start's `application_start_id` shows that operation's own events
and the report that lists it as unfinished.

History also records what was asked of the components and the cell, once per
terminal, with the typed error code and message (each payload's
`schema_version` is `manyforge.activity_event.v5`):

- `component_action_finished` — one per component action (Prepare, Enable,
  Disable, Recover, Reset position, Power off, Reboot, Sim reset), whoever
  asked for it (a button, Enable all, an Apply step). The event's component is
  the component id; the payload has `action`, `outcome` (`succeeded`,
  `failed`, `unknown`, `refused` when it was never started, `interrupted` by a
  Stop) and `error` (`code`, `message`, and the vendor's code and text when the
  controller gave them). Severity: INFO on success, WARN when refused or
  interrupted, ERROR when failed or unknown.
- `apply_finished` — one per Scenario Load and New, Deployment Apply and
  Revert, and Program Apply and Revert, written by the Manager (component
  `manyforge.manager`) when the Apply's first terminal outcome is stored, so it
  exists whichever client submitted the Apply and whether or not that client
  stayed connected. The payload (`manyforge.apply_record.v1`) has `apply_id`,
  `apply_generation`, `apply_kind` (`scenario_load`, `scenario_new`,
  `deployment_apply`, `deployment_revert`, `program_apply`, `program_revert`),
  `outcome` (`succeeded`, `failed` or `unknown_effect`), the typed `error` of a
  failure, `before` (the projection revision the Apply expected active) and
  `after` (the candidate bundle, graph and Deployment revision, the Program
  binding, the captured input digest and `content`, the digests of the applied
  documents), `scene_initialization` and `components` (each component's
  disposition in the Apply). Severity: INFO on success, ERROR otherwise. An
  Apply the Manager refused before accepting it has no such record.
- `applied_content` and `applied_content_segment` — the documents an Apply put
  in force (the Deployment, the Program, the preparation receipt) and the site
  settings read at start, kept in the change log by the digest of their bytes:
  one `applied_content` header (`content_digest`, `media_type`, `bytes`,
  `segment_count`) and its `applied_content_segment` records (`segment_index`,
  base64 `data_base64`). A document already kept is not kept twice. They are
  kept for a `succeeded` Apply and for one whose effect is unknown, not for a
  failed one, and for as long as a retained `apply_finished` or
  `application_started` record names the digest; content nothing names is
  pruned first. Binary assets (meshes, models) are named by digest in the
  documents and not kept.
- `application_started` — once per start, written by the Manager when History
  opens: the application start id, the digest of the site settings document
  (its content follows as `applied_content`), History's format and the class
  byte budgets.
- `history_exported` — one History export run (component
  `manyforge.headless`, INFO): the filters of the run (`filters`, one member
  per filter field the request set, such as `components`, `start_utc_ns` as
  decimal text or `signal_recording_id`; paging fields are not filters) and the
  request's `caller`. It is written when the export route serves its first page
  (a request without `before_sequence`), once per run, and for every debug
  export (`GET /api/debug/export`, its ros2-medkit form and the MCP tool built
  on them). A copy made from the History file without the application
  (`--history-file`) is not recorded.
- `system_time_changed` — the realtime clock was set (`monotonic_ns`,
  `utc_before_ns`, `utc_after_ns`, `offset_change_ns`, decimal text). The
  Manager notices it as it happens; gradual adjustment by time
  synchronization is not a set and records nothing. Severity WARN.
- `program_reset_finished` — one per Program Reset, at its end (component
  `manyforge.program_runner`); a Reset continued by a later confirmation
  records again at that confirmation's end. Its time is when the Manager
  received it, on the runner's clock (`clock_owner` `program_runner:<start>`).
  The payload has `outcome`
  (`succeeded`, `refused` before it was accepted, `failed`, `unknown` when its
  effect needs reconciliation), `error`, and `reset`: the options
  `reload_initial_scene`, `reset_robot_position` and `reset_stored_values`,
  the `program_run_id` it reset (null without a run), `cause_code` of a
  failure, and, when this Reset reloaded the scene, the Applied Program it
  used (`program_revision`, `applied_record_digest`) and the logical-scene
  revision its verified readback left (`scene_revision_id`,
  `scene_content_hash`). The line reads
  like `Program reset succeeded · reloaded initial scene (scene revision 10)`.
- `program_node_attempt_finished` — one per finished node attempt that took
  time (a wait that waited, a motion), acted (sent a request: a motion,
  gripper, I/O write or read, Set TCP, scene; or wrote a value that changed
  the stored value), was held by a Halt or a Stop, or ended by a Stop, an
  interruption or not started, sent by the Program engine (component
  `manyforge.program_runner`). An attempt that waited for nothing (a check,
  a value write that left the value as it was, a wait already satisfied: a
  value wait whose condition held, or an input wait whose input already held
  when the execution host armed its watch), and a Timer that ran its whole
  duration, success or failure, are recorded when their outcome (outcome,
  error, the values read, a Timer's duration) differs from the same node's previous
  recorded attempt in the run; an identical repeat is counted in
  `program_node_counts` instead. An attempt record lost at admission (the
  queue full) is no previous record: the next attempt is recorded. The
  event's time is the attempt's end on the runner's clocks (`clock_owner`
  `program_runner:<start>`), not the time History received it. The
  payload has `subject` (the node type, for example `motion.move_to_pose`),
  `outcome` (`succeeded`, `failed`, `interrupted`, `stopped`, `preempted`,
  `stopped_by_earlier_failure`, `not_started`),
  `error` (only when `failed` or `interrupted`: `code`, `message` and the
  node's bounded `details` when it has them; for `not_started`, its cause),
  and `attempt`: the
  `program_run_id`, `node_instance_id`, `node_attempt_id`, `started_at_utc_ns`,
  `finished_at_ns`, `finished_at_utc_ns`, `duration_ms`, for a scene node
  `scene_operation` and `scene_resource_id` (null otherwise), `caused_by`
  (for `stopped_by_earlier_failure`: the `node_attempt_id` and
  `node_instance_id` of the attempt whose failure stopped this one; null
  otherwise), `ended_by` (how a motion ended: `target`, `commit`,
  `condition` or `end_reached`; null otherwise) and `assessment` (the
  execution host's assessment of the operation the attempt ended on; null
  when there was none, and in a `program_flight_recorder`). The runner
  sends these events in batches; any it could not deliver are counted in
  `node_attempts.lost_count` of `GET /api/program/diagnostics/health`. Severity: WARN when failed, otherwise
  INFO; a failed condition node is ordinary control flow. Filter a run's node
  timeline with `program_run_id=<n>` (or `node_instance_id`,
  `node_attempt_id`). The line reads like
  `Node pick_1 (motion.move_to_pose) failed: <code>: <message> · run 3 attempt 12 · 1.24 s`,
  with `· add object box_1` for a scene node.
- `program_node_counts` — per run, how many identical repeats of each node's
  previous recorded attempt were counted instead of recorded (`succeeded`,
  `failed`) with their first and last time, written every 5
  seconds while it runs, at the run's end, and with each flight-recorder save
  (`reason`: `period`, `run_end`, `flight_recorder`). A large Program's counts
  are split over several rows (`part`, `parts`). The History list shows the
  nodes as a table. The line reads like
  `Program run 7 · instant nodes · 4 nodes, 1,980 runs · 10:02:01.120 to 10:02:06.120`.
- `program_flight_recorder` — the last 200 node attempts of a run, counted
  repeats included, saved when the run fails, pauses on a failure, is touched by
  a Stop or Halt, or when the cell latches. It opens a failure capture, so it
  and the rows around it are kept like any failure capture. Its `counts` holds
  the window and totals; the per-node counts are in the `program_node_counts`
  rows saved with it. Severity: WARN.
- `program_run_text_sizes` — written once when a run ends, only when a
  Program value key held text in it: for each such key (key order, none left
  out), the largest text it held in UTF-8 bytes (a list counts its texts
  together, as the capacity check does). It measures the Program value text
  bound. Severity: INFO.

  A node whose start a Stop, Stop all or Halt held before the start was
  admitted (or that waited because the simulation was not playing) records
  one `not_started` attempt when its hold ends: when the node starts again,
  or when the run ends by Program Stop or Reset. The attempt runs from when
  the Program reached the node to that moment; its `error` is the cause,
  `program_node_stop_fence_active` (or `program_run_stop_fence_active`) with
  the Stop's `hold_revision` in `details`, or `simulation_not_playing`.
  Nothing was sent to the robot for it. A node that starts again records
  its real request as the next attempt. The line reads like
  `Node pick_1 (motion.move_to_pose) not started: program_node_stop_fence_active: <message> · run 3 attempt 12 · 2.10 s`.
- `scene_change_finished` — one per scene change made outside a Program node
  (component `manyforge.scene`), whoever made it: Composer, the assistant,
  MCP, any HTTP caller of `POST /api/scene/transactions`, the Program
  runner's own changes (initial-scene preparation, a Program Reset's scene
  reload, the scene clear of an empty Apply; `source_label`
  `manyforge.behavior.program_scene`) and the execution host's. Headless
  records each from the Manager's status stream, which carries every scene
  commit outcome the Manager decided, so an event lands shortly after the
  change's answer, not before it. A Program node's scene change is in its
  `program_node_attempt_finished` event, and a request sent again that is
  answered with its first result records nothing again. The payload has
  `subject` (the operation: `add_object`, `upsert_object`, `remove_object`,
  `update_object_pose`, `attach_carried_object`, `detach_carried_object`,
  `detach_carried_object_at_current_pose`, `set_collision_policy`),
  `outcome` (`succeeded`, `refused` by the scene owner or the Manager,
  `unknown` when the owner could not tell whether its view of the scene
  changed, `failed` when Headless could not complete the request without an
  answer from the Manager, for example when the Manager did not answer or an
  added object's mesh could not be read), `error` (with the owner's
  `details` when they fit 2 KiB), `caller` (as below) and `scene_change`:
  `scene_resource_id` (null for an operation without an object),
  `source_label` and `principal_id` of the caller, `duration_ms` the
  Manager took to commit it (for a `failed` change, the time in Headless),
  `scene_revision_id` committed (null unless succeeded), and
  `manager_start_id` and `sequence`, the change's number in that Manager
  start (null for a `failed` change). Severity: INFO on success, WARN when
  refused, ERROR when failed or unknown. The line reads like
  `Scene add object box_1 succeeded · composer_ui · 12 ms`. The Manager
  keeps its last 32 outcomes; changes Headless could not read before they
  left (Headless busy) are one `historian_records_lost` event
  with subject `manager_scene_changes` and their `lost_count`. After the
  next application start it goes on after the last change History holds. If the
  Manager's answer is lost on its way to Headless after it committed, the
  change is recorded `failed` by Headless and `succeeded` from the stream.

- `command_finished` — one per operator command at its answer (component
  `manyforge.headless`): Execute, motion start and stop, resume, resume or
  discard a halt, blackboard write, manual result and handover, operation
  start, reset and acknowledge, recovery action, persistent values and Mock
  inputs, each accepted or refused, and runtime scale changes; for Stop, Stop
  all, Halt and alarm acknowledgement only refusals (an accepted Stop has its
  `stop_event_*` events; the disk check's own Halt is included); a component
  group action refused as a whole; a Scene that was not prepared or not cleared
  after an Apply (`scene_preparation`); the acknowledgement of a failed Apply
  and its release for New. Composer records here what never became an Apply or
  a component action: Scenario Load and New, Deployment and Program Apply and
  Revert that ended before the Manager's Apply (with the `step`), each Scenario
  save, a workspace it could not restore, a refused start of a hand-eye
  calibration, and each hand-eye solve. The Program engine adds the commands it
  accepted that failed later, and stored values it dropped, could not save or
  saved again (component `manyforge.program_runner`). The payload has `subject` (the command), `outcome` (`accepted`,
  `succeeded`, `refused`, `failed`, `unknown`), `error` (with its `details`
  when they fit) and `command` (the command kind, run or operation number,
  what it was for, such as `component_id`, `key`, `value` or `scenario_id`,
  `scale` for runtime scale, and `repeat_count`). A run of identical refusals
  (same caller, command, subject and cause) is two rows: the first at once,
  and, when none came for 10 s, when the same command then succeeds or when
  ManyForge stops, one with the number of refusals since (`repeat_count`) and the time they took (`duration_ms`).
  Accepted runtime scale changes from the same source and transport (a slider
  sends one per step) are counted the same way; the closing row has the last
  scale. Severity: INFO, WARN when not accepted.
- `requests_rejected` — requests refused before any command: malformed or
  oversized, with a wrong key or application start, beyond the connection
  limit, or a control-session protocol violation. One WARN row per source
  (`source`, the client's address) and time window, with the `count`, the
  window's bounds and the first rejection's typed error (`first_rejection`).
  Composer's own refusals are included. The Manager writes the same kind
  (component `manyforge.manager`, `source` the command) for the refusals of one
  command that repeat after the first.
- `io_output_written` — one per manual output write (component
  `manyforge.io`): `subject` is the output, `io_output` has the `value`, its
  `origin` and `duration_ms`. Program writes are in the node attempt.
- A blocked pose or joint target can carry `rejected_pose` on its failed
  node attempt. It holds the component, compiled joint order and angles in
  radians. A failed pick or place also identifies the candidate and stage.
  The pose describes one rejected target. The robot may never have moved.
- The live `program_motion_failed` warning identifies a failed move, pick or
  place plan, or gripper command. It includes the selected object when
  available and the automatic retry number and limit when retrying.
  History keeps the failure on its operation or node attempt. Automatic
  retries have separate operation IDs under the same node attempt.
  The viewer shows only the latest blocked target while its warning is
  visible, unless you hide it during a pause or open a manual preview.
- `program_run_started`, `program_run_finished` and the runner's audit
  events (`cycle_recovery_action_applied`, `program_operator_choice_answered`,
  `program_node_retry`, `program_node_preempted`,
  `persistent_value_written` and the others the run's audit list shows), sent
  by the Program runner like node attempts and stamped when they happened on
  the runner's clocks. The payload has `subject`, `outcome` (`started`; the
  end state `succeeded`, `failed`, `stopped`; `recorded` for an audit event),
  `error` when failed, and `run_event`: `program_run_id`, `occurred_at_ns`,
  `occurred_at_utc_ns` and the event's facts. Severity: INFO, WARN when the run
  failed or stopped.
- `motion_trigger_answered` — one per motion trigger whose output write was
  answered after its motion's attempt was recorded; the attempt then shows
  the trigger fired with a null `outcome`. Sent by the Program runner like
  the run events above. `run_event` names the motion (`program_run_id`,
  `node_instance_id`, `node_attempt_id`) and the trigger (`index`, its place
  in the motion's list). `outcome` is the write's (`succeeded`, `failed`,
  `unknown`), with its `error` when it has one. Severity: INFO, WARN when it
  did not succeed.
- `historian_records_lost` — one WARN row when a run of records that History
  could not take ends, with `lost_count`, `reason_code` and the first and last
  lost time (`first_lost_utc_ns`, `last_lost_utc_ns`). Losses the Program
  runner reports are timed when the Manager receives them, on the runner's
  clock (`clock_owner` `program_runner:<start>`). Losses the execution host
  reports are timed when the Manager receives them, with `reason_code`
  `historian_owner_unavailable`. Losses inside History
  itself are timed on the host's raw monotonic clock and carry no
  `clock_owner`.
- `clock_anchor` — one row per start: Headless's event clock
  (`owner_monotonic_ns`, `clock_owner` `headless:<start>`) next to the host's
  `raw_monotonic_ns` and `utc_ns`, read back to back, so Headless times can
  be ordered against the runner's and the Kernel's raw monotonic times.

A record made while serving a request may carry `caller`, one shape for every
record kind and for the operator-alarm records, each member only when known:
`request_id` (the `X-Request-ID` Composer forwards), `request_key`, `source_label`,
`transport` (`http`, `ws`, or `mcp`; `mcp` is an AI assistant or other MCP
client, made through Composer's MCP adapter), `assurance` (`unverified`, or
`externally_authenticated` when a configured trusted adapter named a
principal), `principal_id` and `client_address` (the client's IPv4 or IPv6
address: the browser or MCP client peer Composer saw, forwarded in
`X-ManyForge-Client-Address`, else the immediate peer). Attribution is not
authentication: an address or a transport is what the request said it was.
The operation journal's request attribution (operation, control and Stop
rows) carries the same transport, assurance, principal and client address.
A runtime-collision event's line names the bodies, like
`... (lite6_link5 <-> fixture_box)`.

In Composer's History panel row times show the browser's local date and
time with milliseconds, and the full UTC time in their tooltip; History stores
and exports UTC, and the recorded event's JSON keeps it. A component fault's
start, a failure capture and a recent notice show local time the same way. A
selected row shows the recorded event as JSON with Copy, and its ids as
"Set filter" buttons. While visible, Follow reads newer rows when the committed
History watermark advances. A page filtered to one Program run also shows the
run’s timeline, oldest first.

The list line reads like `Enable lite6_robot failed: <code>: <message>`; select
the row for the full payload. Filter with `event_types=component_action_finished`
or `components=<component id>`. These events share the History's existing
retention limits.

## Observability REST endpoints

All paths are HTTP routes on the Composer API, `http://127.0.0.1:9020` in the
workbench. The full route list with parameters lives in
[`../reference/REST_API.md`](../reference/REST_API.md). Below is the
operator-facing subset.

`GET /api/observability` (`manyforge.observability_index.v1`) lists every GET
route of the API with its content (`json`, `image`, or `binary` for the mesh
routes), its `schema_id` and the name of its MCP read tool. The MCP adapter at `/mcp/` is on by
default (Composer's `--no-mcp-http` turns it off) and has one generated read
tool, `manyforge_read_<path words>`, for every listed `json` or `image` route,
for example `manyforge_read_execution_alarms` for `GET /api/execution/alarms`.
JSON reads publish their response schema in OpenAPI and the MCP tool contract.
The MCP text keeps the HTTP body. Structured content wraps array bodies in
`result` and returns object bodies directly.

`GET /api/site-settings` reads the settings loaded when the Manager started.
The response can include device addresses and project folders. Anyone with
HTTP access to the API can read them. Restrict network access accordingly.

### Health / readiness

| Endpoint | Use it when |
| --- | --- |
| `GET /api/health` | First check after starting: is Composer alive? |
| `GET /api/runtime` | Runtime owner availability as seen by Composer. |
| `GET /api/components` | Every component's state (lifecycle, fault, reason, streams, last action, controller details), as on Composer's Components page. |
| `GET /api/cell/latch` | Whether the cell is latched, and the components that cause it. |
| `GET /api/program/readiness` | Whether Execute and Resume are allowed, with the blocked reasons. |
| `GET /api/scenarios/current` | The active Scenario and its identity. |
| `GET /api/versions` | The running software version (the `VERSION` file) and, in a built image, its `version`, `revision` and `base_image`; `image` is null when the container runs a source checkout (`manyforge.versions.v1`). |

`./scripts/compose-dev.sh status` combines the owner-issued current Scenario
with `ready` and `unavailable_reasons`; it is the default check after `start`.

### Execution state

| Endpoint | Use it when |
| --- | --- |
| `GET /api/cycle/status` | Cycle state and the focused versioned `recovery_offer`. Every held node's offer (`recovery_offers`) and every open operator question (`operator_questions`) are in the run's runtime controls (`GET /api/program/runs/{id}/runtime-controls`). |
| `POST /api/cycle/recovery-actions` | Apply one exact action from a current offer, or answer an open operator question (its `offer_id` and `offer_revision`, the option id as `action_id`). Do not replay a cached offer after a conflict. |
| `GET /api/execution/history?...` | Filtered event page. Filters include `event_types`, `minimum_severity`, `components`, `program_run_id`, `operation_id`, `recent_seconds`, `search`; an id filter needs the start identity (see [Runtime events](#runtime-events)); `limit` is at most 32, page backwards with `before_sequence` or forwards with `after_sequence`. `search` is a case-insensitive substring (at least 3 characters) of the component, the event type, the message and reason codes, a component incident's cause, closure and vendor codes, the alarm subject, and the event's run/operation/Stop/incident/condition ids; other payload fields are not searched. |
| `GET /api/execution/global-rules` | Each global interrupt rule's state (`rule_id`, `state`, `keys`, `unavailable_reason`), the same value as the control session's `global_rules`; null until the rule catalogue is known (`manyforge.global_rules.v1`). |
| `GET /api/execution/operation-progress` | The progress of each executing manual operation, latest only, the same value as the control session's `operation_progress` (`manyforge.operation_progress.v1`). |
| `GET /api/execution/alarms` | Current four-state alarms. Raw event severity does not imply a current alarm. |
| `POST /api/execution/alarms/{condition_id}/acknowledge` | Acknowledge one exact activation/revision. This records awareness only; it does not clear the condition or recover motion. |
| `POST /api/execution/alarms/acknowledge-all` | Acknowledge the exact returned membership/generation; stale membership is rejected. |

For finished node attempts, start with
`GET /api/execution/history?event_types=program_node_attempt_finished&after_sequence=0`.
Rows follow the exclusive cursor in ascending sequence order. Never combine
the two paging directions. Follow `next_after_sequence` until null, even on an
empty filtered page. Keep the highest sequence read or the watermark observed
before the scan, whichever is greater. Repeat when `shell.history` advances
and check the snapshot on reconnect. Each page names `oldest_kept_sequence`
(null for an empty store). A nonzero cursor older than that reports
`gap=history_cursor_expired` alongside retained results. Report that gap to
the consumer. Filtered sequence numbers need not be consecutive.

The four alarm states are `active_unacknowledged`, `active_acknowledged`,
`returned_unacknowledged`, and `returned_acknowledged`. An acknowledged active
alarm is still a standing abnormal condition. Only its catalogued source can
report return-to-normal. Recovery acknowledgement (`acknowledge_and_continue`)
is a separate, non-moving action in the current cycle recovery offer.

The Program operation-failure alarm (`manyforge.program.operation_failure`)
returns when its hold is resolved. When an accepted operator command released
it (Retry, Continue or another recovery action, a manual result, or Reset), that
same command also acknowledges it: the alarm goes to `returned_acknowledged`,
and History records the acknowledgement under that command's caller. A
release that no operator command caused (a hold that ended with its branch, or
a new Run observed without its Reset) leaves it `returned_unacknowledged`
until someone acknowledges it.

### Scene + visualization

| Endpoint | Use it when |
| --- | --- |
| `GET /api/scene` | The backend-authoritative scene. Use when the viewer looks wrong. |
| `GET /api/scene/viewer/status` | Viewer stream demand, client and renderer state. |
| `GET /api/scene/snapshot/render?width=&height=&format=` | Render the current 3D view as `jpeg` or `png`. Needs an open Composer viewer. |
| `GET /api/scene/snapshot/status` | Snapshot-capture counters and last rejection/timeout. |

The viewer settings (gear at the top right) set the robot update rate shown
in the browser and the point-cloud rate (never above the robot update rate).
They change only the display, never the robot's motion or a pose source's
acquisition rate. `GET /api/scene/pointcloud/status` shows which displays a
viewer asks for (`points_demand_active`, `voxels_demand_active`) and the
point-cloud rate it asks for (`points_rate_hz`).

### Diagnostic capture

| Endpoint | Use it when |
| --- | --- |
| `GET /api/debug/export?run_id=…&application_start_id=…` | **Single-call debug bundle** for a Program run; capture this for bug reports. |
| `GET /api/debug/export/ros2-medkit?run_id=…` | Normalized trace of a run in a ManyForge-native format (`manyforge.ros2_medkit_trace.v2`); no ros2_medkit tool reads it. |

### Recorded attempt inputs

Use `GET /api/program/runs/{program_run_id}/node-attempts/{node_attempt_id}/inputs`
for a finished attempt. The optional `application_start_id` selects an earlier
start. The default is the current start. `resolved_inputs` contains the
parameters, Blackboard reads and source origins used at resolution. After
an automatic retry it reports the final resolution. A failed resolution has
no snapshot. A running attempt, a count-only node, an older record without
inputs or a record no longer retained returns HTTP 404 with
`node_attempt_inputs_not_recorded`. Changing a key later cannot change the answer.

### Signal recordings

The execution host keeps the last seconds of its signals in a fixed RAM ring,
sized when each component is adopted: each arm's controller state (reference,
commanded and measured positions, velocities, accelerations), Stop instants,
the published speed override, each gripper's feedback (position, effort and
`command_id`, the command the feedback serves: the feedback path carries no
numeric gripper state) and each I/O component’s observed signal changes.
Periodic sources use their declared rates. Event-driven inputs reserve one
change per signal per ingress slot. A burst can wrap that ring before the
whole time window fits.
Gripper rows come from the gripper's action feedback (`ros_gripper_command`:
xArm Real and Mock) or its state topic (Isaac, pneumatic), alike. A gripper
whose lane states no feedback rate is not recorded. Nothing of
it goes to disk until a trigger:

- a Stop the backend applies (its cancel or its replacement goal); a motion
  takeover replaces the goal too, but is no Stop and starts no recording;
- a goal that ends aborted, rejected, or with its end unknown (its controller
  went away mid-goal), stamped when the lane saw it;
- a component entering an e-stop, a protective stop (the fault
  `fault_protective_stop` or `fault_safeguard_stop`) or another fault;
- an operator mark (below).

A recording covers 10 s before the first trigger and 2 s after it; later
triggers inside that window join it (at most 32 are listed, the rest counted),
one more recording may wait while one is open, and further triggers are
counted in the next header's `incidents_not_saved`. The host then writes it to
History: one `signal_recording_saved` record (window, triggers, the layout of
its packed little-endian rows per section with field names, stride and joint
or signal names, and coverage: dropped rows, ring wrap inside the window,
rows left out for size and `truncated_tail`), followed by
`signal_recording_segment` records holding the bytes in base64, all with the
same `signal_recording_id`, each row at most 192 KiB of base64. A gripper or
I/O section also holds each signal's last change before the window, stamped
before `window.begin_ns`: the value it had when the window started (a signal
steady through the window has no other row). A recording whose committed
`signal_recording_segment` rows are fewer than its header's
`segment_digests` (each segment's `segment_count`) was not saved: History
stopped taking it part way, and the next recording's `incidents_not_saved`
counts it; read it as not saved. A recording is at most 4 MiB; History keeps at
most 64 and prunes whole recordings, oldest first. A recording still waiting
for its tail when the host stops cleanly is saved at once with
`truncated_tail` set. A saved recording also protects the event records
around it, as an error does; its own records are kept by its class and are
never part of a failure capture.

### Marking a signal recording

The **Mark** button in the History panel toolbar (MCP: `manyforge_kernel`,
action `mark_signal_recording`; REST: `POST /api/execution/signal-recordings/marks`
with `{"reason": "…"}`, 1 to 256 UTF-8 bytes) tells the execution host to keep a
signal recording around this moment. The host takes the mark in memory and the
recording follows once its window has elapsed. Each mark is one `command_finished`
History row (`signal_recording_mark`) naming its caller. A host without a recorder
refuses it with `execution_ordinary_command_unsupported`. An empty reason, or
one longer than 256 bytes, is refused as invalid input (REST: 422).

## Status commands

- **`./scripts/compose-dev.sh status`** — the owner-issued current Scenario
  with `ready` and `unavailable_reasons`.
- **`docker inspect --format '{{.State.Status}} {{.State.ExitCode}}' manyforge-development-workbench`**
  — container state and exit code.
- **`./scripts/compose-dev.sh stop`** — stops the workbench and keeps a
  bounded console tail under the runtime root's `evidence/`.

## Environment variables that affect observability

| Env var | What it controls |
| --- | --- |
| `MANYFORGE_DEV_CONTAINER_NAME` | Workbench container name (default `manyforge-development-workbench`). |

## Container names

The workbench runs as one container, `manyforge-development-workbench`
(override with `MANYFORGE_DEV_CONTAINER_NAME`), visible via `docker ps`. It
uses host networking to share DDS discovery with Isaac or the robot driver.

```bash
docker logs -f --tail 100 manyforge-development-workbench
```

## Capturing a bug report

For a reproducible failure, capture the following before stopping
(`API=http://127.0.0.1:9020`):

1. `GET $API/api/debug/export?run_id=<program_run_id>&application_start_id=<A>`
   — the single-call debug bundle. `<A>` is the 16-character
   `application_start_id` of the start the run belongs to.
1. `GET $API/api/execution/alarms` and `GET $API/api/cycle/status` so the
   alarm lifecycle and exact recovery offer are preserved.
1. `docker logs --timestamps --tail 2000 manyforge-development-workbench > workbench.log`
   and the `./scripts/compose-dev.sh status` output.
1. Note the start command (`./scripts/compose-dev.sh start --project …`).

Then, running or stopped, one bundle of the run's files:

```bash
./scripts/compose-dev.sh collect [--start <A> | --last] [--out bundle.tar.gz] [--max-bytes <bytes>]
# ./manyforge run: ./manyforge collect …
./scripts/compose-dev.sh collect --list   # one line per run, with its start id
```

It runs on the host, only reads the runtime state root and writes one
`.tar.gz` (default `manyforge-collect-<UTC>.tar.gz` in the current
folder) of one run: the newest (`--last`, the default) or the one of start
`<A>`. In this order, while the files' total stays within `--max-bytes`
(default 512 MiB, before compression): the run's `session.json` and
previous-run report, the console captures of its container under
`evidence/`, its History rows (`history.ndjson`), copies of its SQLite
journals, its assistant audit files and the rest of its run folder. A file that does not fit is left out;
`manifest.json` in the bundle lists what is in it and what was left out. The
History rows and the copies of a running run's journals need
`manyforge_headless_api/history_export.py` beside the launcher, which a
checkout has.

History rows of one start, one Program run, one retention class, one signal
recording or one failure capture, oldest first, one JSON object per line
after a first header line, from the running application:

```bash
docker exec manyforge-development-workbench python3 -m manyforge_headless_api history export \
  --application-start-id <A> [--program-run-id <n>] [--since 2026-11-24T14:00:00Z] [--until …] \
  --out /tmp/history.ndjson
docker exec manyforge-development-workbench python3 -m manyforge_headless_api history export \
  --retention-class change_log --out /tmp/changes.ndjson        # the change log of every start
docker exec manyforge-development-workbench python3 -m manyforge_headless_api history export \
  --signal-recording-id <id> --out /tmp/incident.ndjson          # one signal recording
docker cp manyforge-development-workbench:/tmp/history.ndjson .
```

Without `--application-start-id`, `--program-run-id` means a run of the
current start. `--retention-class` is `change_log`, `events` or
`signal_recordings`; `--capture-id` selects one failure capture's rows. The
first line (`history_export`) states the selection, the check of the written
rows' hash chain (rows whose own hash or link does not match, and neighbours
that cannot be linked because pruning or the selection left rows between
them), the pruning status the History reported, and, for a signal recording
or a failure capture, the Apply in force before it with the digests of the
content it put in place. Each row also carries `persistence_digest`,
`chain_previous` and `chain_digest`. `--history-file <state root>/history/history.v<N>.sqlite3`
reads a History file instead, without the application (use `./manyforge collect`
for a full bug-report bundle, or run the exporter inside the ManyForge image
with `docker run --rm --network none -v <state root>:<state root>:ro <image>
python3 -m manyforge_headless_api history export --history-file …`); it never
writes beside the file; with it a program run needs `--application-start-id`.
`--max-rows` (default 1,000,000) bounds the export; when it is reached, the
newest rows are kept and the command says so.

`history verify` reads every retained row, over HTTP or with `--history-file`,
and prints the chain report: rows whose own hash does not match (a file also
recomputes each row's event and payload digests), links between neighbouring
rows that do not match, and the sequence holes. A hole is explained when the
retention status counts at least as many pruned rows as rows are missing;
rows missing beyond that are reported as unexplained. It exits 0 when nothing
is wrong and 1 otherwise. An export, from the application or from the file,
holds the History as it was when the export began plus what pruning removed
meanwhile: rows pruned during the run are not in the file, and the header's
pruning status says what was pruned.
