# I/O in ManyForge: how signals, writes and anomalies work

This page is for an integrator who connects PLCs, robot-controller I/O or other
digital I/O to ManyForge. It explains what happens between a **Set output**
node and the physical output, what a write's result means, how inputs arrive,
and what ManyForge cannot do on a cyclic link. The wire format and the PLC
code of an I/O bank are in [I/O banks](../authoring/IO_BANKS.md); declaring a
device is in [Adding a component](../authoring/ADDING_A_COMPONENT.md#add-an-io-device).

## The I/O model

- A **signal** is one boolean input or output of a component, named
  `<component_id>/<signal_name>`. Programs, Deployment rules and the I/O panel
  use every signal the same way.
- An **I/O device** is a component that owns signals: an I/O bank of a PLC, a
  robot controller's controller or tool I/O (a member of the robot controller),
  or a generic device whose signals are ROS topics or services.
- Every device's outputs go through **one write model** in the execution host.
  It groups writes, paces the commands, decides each write's result and counts
  the anomalies. Each kind of device has an **adapter** that only carries
  commands and observations and declares what its device can prove (below).
- **Mock, Isaac and Real behave alike.** On the Mock and Isaac lanes the host's
  Mock I/O stands in for the device: outputs read back what was written, and
  writes are grouped and paced at the real device's send period, so a Program
  sees the same grouping, results and anomalies as on the real lane. An output
  with no real device (for example a Mock-only output) is paced every 10 ms.

## How a write travels

```text
node            write model                 device (PLC)                  write model
 |  write W  -->  waits for the next   -->  command cycle: applies   -->  state sample shows
 |                send tick; grouped        the command if its            applied_seq >= N:
 |                with other writes         number is the expected        W ends (read-back
 |                into command N            one                           compared)
 |<------------------------------------------------- result -----------------|
```

1. **Grouping.** Writes that arrive between two send ticks go into the next
   command, one entry per output. A write never waits for another write. If
   two writes to the same output fall into one command, the last one wins and
   the earlier one is **overwritten** (an anomaly, below).
2. **Pacing.** At most one command per send period. For an I/O bank the period
   is `send_period_factor / rate_hz` (factor 1 to 10, default 1, a setting of
   the device's Deployment row). Nothing is sent while nothing new waits; no
   command is repeated automatically.
3. **Confirmation.** The device reports, on its periodic state, which command it
   applied and the physical output values. The write ends from that evidence.

**Round trip of one write on an I/O bank:** up to one send period until the
send tick, the bridge's transfer to the PLC, up to one period of the PLC's
command cycle, up to one period of its state cycle, and the bridge's transfer
back. A write node completes only when its write has ended, so a sequence
`set ON` → `set OFF` sends OFF after ON was applied: the pulse lasts at least
one round trip and is never lost. Measure the round trip at your site with the
latency log line of the bank (see [I/O banks](../authoring/IO_BANKS.md#latency)).

## What a write's result means

| Result | Meaning |
| --- | --- |
| `succeeded` | The device applied the value and, where it reports one, the read-back matched. |
| `succeeded`, detail `superseded` | A newer write to the same output replaced this value before it was sent, and the device's or node's reaction is `record` or `alarm`. The Program asked for a later value of the same output and got it, in order. |
| `succeeded`, detail `effect_not_observed` | Sent, but the device gives no read-back (a ros2_control GPIO output without a state interface): whether it took effect is not observed. Link the output to a state interface, or read an input, when the Program needs proof. |
| `failed`, `io_output_source_rejected` | The device refused the output on purpose (an interlock, a manual mode). The details name the output and carry the device's own code. Not retried. |
| `failed`, `io_output_not_applied` | The device proved it did not apply the write (it rejected the command number, or did not apply it within its exchange time). Retried only as the node's `automatic_retries` says. Only devices with command numbering (an I/O bank) end this way. |
| `failed`, `io_output_overwritten` or `io_output_externally_set` | An anomaly whose reaction is `fail_node` touched this write (below). |
| `unknown`, `io_output_acceptance_unknown` | Whether the device applied the write can't be known: its state stream went stale, it restarted, the link was lost, or (xArm) the controller did not answer. Never retried: a repeat could apply it twice. |

A write of several outputs (**Set outputs**) is one request: it fails if any
output failed and names every refused output, it is unknown if any output is
unknown, and otherwise it succeeds. A successful response lists the applicable
values in `details`. It includes `superseded` if a newer value replaced an
output before dispatch and `effect_not_observed` if a sent output has no
read-back. Both can occur in the same request. The Program shows both on
that node. The attempt record keeps only `effect_not_observed`. The overwrite
has its own History record. The bank applies the outputs sent in one command
in the same cycle.

**Between two blended moves.** With **Timing** set to **In flow**, the write is
sent when the controller accepts the joined path, without stopping the robot.
See [Blending between moves](../authoring/MOTION_DEFAULTS.md#6-blending-between-moves).
A move can also set outputs at points along its own path: see
[Setting outputs along a move](../authoring/MOTION_DEFAULTS.md#setting-outputs-along-a-move).

**Stop.** If a Stop covers the device before it dispatches a queued write,
the device sends nothing. **Set output** or **Set outputs** fails with
`component_action_interrupted_by_stop` and reason `stop_before_output_sent`.
Once the device dispatches the write, the node records the actual result once,
even if Stop arrives before the reply. A node set to **Continue** processes
that result without repeating the write.

**Retries.** Two mechanisms, as for motion nodes:

- `automatic_retries` on **Set output** and **Set outputs** (0 to 10, default
  0): resends a write that ended `io_output_not_applied`, as the identical
  command (same number, same outputs), so the device applies it once whether
  the first one was lost or arrives late. A command is resent only if every
  write in it has a retry left; writers that share a command (parallel
  branches, rules, operator writes) keep their retries only if they all have
  some left.
- `recovery_policy` (operator Retry, Continue or Reset) applies to a failed
  write node as to any node.

## How inputs arrive

Inputs come with the device's periodic state, at the device's rate. Each
model-form device declares `input_maximum_age_ms` on its real lane: the oldest
sample still fresh. When samples stop (an I/O bank: ten periods without a new
`cycle`), the device faults with `fault_stream_stale` and motion stops; a
stream whose samples keep coming with a frozen `cycle` faults with the reason
`cycle_stopped` (the device's program stopped). The fault ends when new
samples return. An input pulse shorter than one state period can be missed.

## Anomalies

Three anomalies are always counted and recorded, on every lane:

| Anomaly | Detected by | Meaning |
| --- | --- | --- |
| `output_overwritten` | ManyForge, when grouping | A write's value was replaced by a newer write to the same output before it was sent: that value never reached the device. |
| `wrong_io_seq_number` | the device (its `seq_errors` count grows) | A command was lost or arrived out of order and the device rejected what followed; those writes failed with `io_output_not_applied`. On a healthy link at the chosen rate it should not happen. Only devices with command numbering (an I/O bank) report it. |
| `output_externally_set` | ManyForge, from the read-back | A confirmed output's physical value changed while no write of ManyForge's was pending on it, or the confirming sample already showed another value: the site's logic, an interlock or another client set it. Counted once per change. Devices without a read-back (SetBool outputs, GPIO outputs without a state interface) can't report it. |

### Anomaly keys

Each I/O device has three read-only Program keys, readable like any key (Check
value, Wait, conditions, computed keys, **Use key...**). Name one in the
Program and it is declared for you:

| Key | Type | Value |
| --- | --- | --- |
| `io_anomaly.<component_id>.output_overwritten` | `int64` | writes replaced by a newer write to the same output before they were sent |
| `io_anomaly.<component_id>.wrong_io_seq_number` | `int64` | command numbers the device rejected |
| `io_anomaly.<component_id>.output_externally_set` | `int64` | outputs that read back another value after the write |

The counters start at 0 when a run starts. A write that fails because of an
anomaly shows the raised counter to a Check value that follows it. Between
runs the keys show the last values. `io_anomaly` is a reserved name: no key,
namespace or Program parameter may use it.

A Deployment rule reads the same values by the same names, taken from the
device itself, so it sees a raised counter without a round trip through the
Program. A rule naming a device the Deployment does not have is refused when
it is applied. To stop motion when a bank rejects a command number:

```yaml
policies:
  interrupt_rules:
    - rule_id: plc_io_seq_errors
      condition: {compare: {operand: {key: io_anomaly.plc_io.wrong_io_seq_number}, op: ">", value: 0}}
      scope: all_motion
      on_trip: stop
      after_stop: fail_node
      active_at_start: true
```

To react to one specific output, set `anomaly_reactions` to `fail_node` on
that write node; History names the device and output of every anomaly.

### Reactions

What an anomaly does beyond the keys and History is chosen per anomaly:

| Reaction | Effect |
| --- | --- |
| `record` (default) | Keys and History only. |
| `alarm` | Also an operator alarm, one for every anomaly record (below). It is listed until acknowledged and blocks nothing. |
| `fail_node` | The write node the anomaly touched fails, with `io_output_overwritten` or `io_output_externally_set`. |

The device's setting is `anomaly_reactions` on its Deployment row (an anomaly
left out is `record`); a write node's optional parameter `anomaly_reactions`
replaces it for that node, anomaly by anomaly:

```yaml
anomaly_reactions: {output_overwritten: record, wrong_io_seq_number: alarm, output_externally_set: fail_node}
```

`wrong_io_seq_number` takes `record` or `alarm` only, because its writes fail
anyway. An `output_externally_set` with no write of ManyForge's pending has no
node to fail: `fail_node` then records it.

### Records and alarms

Every anomaly is recorded in History, with severity WARN: one record per
anomaly and per output for each second in which it repeats, holding the first
anomaly whole (device, output, values, and for a rejected command the numbers
expected and received) and how many anomalies the record stands for. The code
of the record is `io_output_overwritten`, `io_output_externally_set` or
`wrong_io_seq_number`. The counters stay exact. A record is written within
about a second after the first anomaly of its window.

With the reaction `alarm`, each such record also raises an operator alarm once
it is in History (none is lost when several come close together). The alarm
names the record by its error reference and its History event id. Alarm
priorities: `output_overwritten` and `output_externally_set` medium,
`wrong_io_seq_number` high.

## One model for every device

The write model is the same for every device; each adapter declares what its
device can prove:

| | I/O bank (`ros_io_bank`) | xArm controller and tool I/O | Mock and Isaac (loop-back) | ROS SetBool output (`ros_set_bool`) | ros2_control GPIO output |
| --- | --- | --- | --- | --- | --- |
| Send | one `IoBankCommand` per send period | one SDK call per output, in order, on the driver's thread | writes the Mock outputs and answers at once | one service call per output, at most one in flight per output | one message with the topic's last-written outputs |
| Send period | `send_period_factor / rate_hz` | one period of its I/O stream | the real device's period; 10 ms without a real device | 10 ms | 10 ms, or the state interface's rate with a read-back |
| Applied when | the state's `applied_seq` reaches the command | the controller answered (return 0 or 1) | at once | the service answered `true` | with a state interface: the read-back; without: `effect_not_observed` |
| Refused | `refused[i]` with `device_code[i]` | the SDK's error code of that call | never | the service answered `false` | never |
| Unknown | stream stale, device restart | no answer (SDK timeout 3, TCP failure 8), stream stale | never | the server left the ROS graph, or no answer within `output_service_lost_after_s` (default 10 s) | with a state interface: stream stale |
| `wrong_io_seq_number`, `automatic_retries` | yes | no | no | no | no |
| `output_externally_set` | yes | yes | no | no | with a state interface |

**xArm specifics.** Its writes are grouped and paced like a bank's, so two
writes to one output within one stream period count `output_overwritten`. A
write the controller answered ends `succeeded`; one that is unanswered, or ends
with the SDK's response timeout (3) or a TCP failure (8), ends `unknown` and is
never retried. ManyForge sets no time limit of its own: the SDK call ends by
its own timeout. While the vendor app has paused the arm, the SDK holds the
call before sending, so the write stays in progress until the pause ends. Only
the outputs the robot model declares are exposed.

**SetBool outputs.** `succeeded` means the service answered `true`, not that
the hardware changed. A fast sequence on one output waits for each answer. A
server may answer `false` after a time-out that followed an applied write.

## Limits and what to do instead

| Limit | What you can do |
| --- | --- |
| The shortest guaranteed pulse from a sequential tree is one round trip. | Put faster pulse trains in the PLC. |
| Writes to one output within one send period: the last one wins; the others are overwritten and counted. | Write the output from one branch, or order the writers in the tree. |
| A lost command fails its writes and every write sent after it until ManyForge follows the number the device expects. | Use `automatic_retries` or `recovery_policy`; watch `wrong_io_seq_number`. |
| An input pulse shorter than one state period can be missed. | Latch fast inputs in the PLC and clear the latch from the Program. |
| `succeeded` is the device's word; the site's logic may change the output at any time. | React to `output_externally_set`, or read an input that proves the effect. |
| A PLC restart ends waiting writes `unknown`; the outputs are whatever the PLC's start-up sets. | Check the outputs before relying on them; the start-up guard keeps the last command from applying again. |
| Higher rates cost PLC cycle load and CPU; a bank's rate is at most 1000 Hz. | Raise `rate_hz` for latency, or `send_period_factor` for fewer rejected commands. |

## Troubleshooting

See [Troubleshooting](../operations/TROUBLESHOOTING.md) for a stale or frozen
stream, frequent `wrong_io_seq_number`, outputs that keep reading back another
value, unknown write results, and DDS on a host shared with a PLC bridge.
