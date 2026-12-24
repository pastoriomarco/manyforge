# History: what it records and what it does not

History is the cell's record of what the cell ran, how it was configured, who
changed what and what happened. This page says what ManyForge provides as
evidence and what stays with the integrator. It describes the current
release.

ManyForge is not a safety system and carries no certification. Its Stop is an
operational command. The e-stops, safety functions and the safety chain of a
cell are the integrator's. Nothing here is a claim of conformity to any
standard; the table names the technical requirement each part of History
helps an integrator meet.

## What History keeps

| Class | Records | Bound |
|---|---|---|
| Change log | the application start (its site settings by digest), every Apply with its before and after identity, outcome and caller, the applied Deployment and Program by digest, system time changes, History exports | its own fixed byte budget; oldest first when full, the gap counted in the retention status |
| Events | runs, commands and their results, Stops with their cause, alarms, interlocks, refusals, faults, link losses, controller codes | three fixed byte budgets (routine, important, node attempts) |
| Signal recordings | the recent joint, command, I/O and speed signals around a Stop, an e-stop or protective stop, a controller fault, a failed operation or an operator mark | a fixed byte budget; at most 64 recordings of at most 4 MiB |

Program node attempts: every attempt that took time (a wait that waited, a
motion), acted (an I/O write or read, any request to a device or owner, a
value write that changed the stored value), was held by a Halt or a Stop, or
ended by a Stop, an interruption or an operator action is one record. An
attempt that waited for nothing (a check, a value write that left the value as
it was, a wait already satisfied: a value wait whose condition held, or an
input wait whose input already held when the execution host armed its watch),
and a Timer that ran its whole duration, success or failure, is one record
when its outcome (result, error, the values it read, a Timer's duration)
differs from the same node's previous recorded attempt in the run; an
identical repeat is
counted on its node instead (`program_node_counts`: number, first and last
time). A record History could not take (its queue full) is no previous
record: the node's next attempt is recorded again. The
last 200 attempts of a run, counted ones included, are kept in memory and
saved whole when the run fails, pauses on a failure, is stopped or halted, or
the cell latches.

When records arrive faster than History can write them (its queue overflows:
the disk stalled, or the cell records faster than History writes), ManyForge
halts and says so; the alarm clears once the queue is written.

A class prunes only its own records, so events never push out the change log.
There is no retention period: how long History reaches back depends on the
disk the integrator gives it. When the disk falls to the configured floor,
ManyForge halts; Stop and the safe state stay available.

Who made a change is the request's own data: the edge it came through (GUI,
REST, MCP), the transport, the client address where there is one, and the
request's identity, always marked `unverified`. ManyForge has no users, roles
or authentication in this release, so a record never names an authenticated
person. An MCP client, including an AI assistant, is recorded as transport
`mcp`.

## Integrity

Each row is chained to the one committed before it (see Observability, History
file). Verification detects a row that was modified, a link that was changed
and a row removed without being pruned. It does not defend against someone who
rewrites the whole file, and the chain has no signature or external anchor. An
integrator who needs that exports the History to storage the cell's operators
cannot write, on a schedule they choose.

An export is read-only. Every export run records one `history_exported` row:
the export route's run and every debug export (including the MCP tool built
on it); a copy made from the file without the application cannot be recorded.

## IEC 62443-4-2 coverage

| Requirement | In this release |
|---|---|
| CR 1.x identification and authentication | not provided in this release |
| CR 2.8 auditable events, CR 2.9 audit storage capacity | provided: History classes with fixed budgets and counted gaps |
| CR 2.10 response to audit processing failures | provided: at the disk floor ManyForge halts; Stop and the safe state stay available |
| CR 2.11 timestamps | partial: monotonic and UTC time on every row; a change of the system time is recorded |
| CR 2.12 non-repudiation | not provided: no authentication, so no identity to bind |
| CR 3.9 protection of audit information | partial: hash chain and read-only export; no signature, no write protection against an operator of the host |
| CR 6.1 audit log accessibility | provided: read-only paged export over REST and MCP, and from the History file |
| Safety functions, e-stops, safety chain | the integrator's |
