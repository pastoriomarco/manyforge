# I/O banks: a PLC as an I/O device

An **I/O bank** is a block of up to 64 digital inputs and 64 digital outputs
of one device, such as a PLC, read and written over two ROS 2 topics. Each
bank is one component of the Deployment. A PLC with more signals has more
banks, one component each.

Programs, rules and the I/O panel use a bank's signals like any other:
`<component_id>/<signal_name>`, for example `plc_io/I3`. Outputs show the
value the device reports (read-back): `manyforge_write` after ManyForge's own
accepted write, `outside` when the device or its HMI changed it, with the
output's `changed_outside` signal set.

## Declare the bank's model

A bank is a model-form I/O device (`kind: io_device` with `lanes`, see
[Adding a component](ADDING_A_COMPONENT.md#add-an-io-device)). Every signal
has an `index`: its position in the bank's arrays, 0 to 63, unique per
direction. The real lane names the `ros_io_bank` adapter family and the
device's state rate.

ManyForge ships a generic model with terminal names,
`components/io_device/manyforge.io_bank_64x64` (inputs `I0`-`I63`, outputs
`Q0`-`Q63`). A site model gives the signals its own names:

```yaml
api_version: manyforge.component_package.v2
kind: io_device
id: acme.press_plc_bank
version: 1.0.0
title: Press PLC, bank 1
license: Apache-2.0
signals:
  - {signal_name: part_present, direction: input, value_type: bool, index: 0}
  - {signal_name: door_closed, direction: input, value_type: bool, index: 1}
  - {signal_name: clamp, direction: output, value_type: bool, index: 0}
  - {signal_name: blow_off, direction: output, value_type: bool, index: 5}
lanes:
  # rate_hz: the device's state rate. input_maximum_age_ms: ten periods.
  real: {adapter: ros_io_bank, rate_hz: 200, input_maximum_age_ms: 50}
```

Create it with `scripts/manyforge component new io_device acme.press_plc_bank`,
edit it, then `scripts/manyforge component check` and `register` it. Apply
refuses a bank whose signals lack an `index`, repeat one in a direction or use
one outside 0..63, and a `rate_hz` that isn't above 0 and at most 1000.

## Add it to the Deployment

Add the bank from **Add component** (the shipped model is "ROS I/O bank, 64
inputs and 64 outputs"), or as a row of its own (no owner). Its
`configuration` holds the bank's two optional settings:

```yaml
- component_id: plc_io
  component_profile_id: manyforge.io_bank_64x64
  lane: real
  configuration:
    send_period_factor: 1          # 1 to 10, default 1: one command per factor / rate_hz
    anomaly_reactions: {wrong_io_seq_number: alarm}   # left out: record
```

`anomaly_reactions` is described in
[I/O in ManyForge](../reference/IO_ARCHITECTURE.md#reactions); an I/O member of
a robot controller carries it on its own row, and a robot-controller row
carrying either setting is refused. `send_period_factor` exists only for
banks.

On the Mock and Isaac lanes the host's Mock I/O stands in for the device:
outputs read back what was written and inputs are set from the I/O panel.
Writes are grouped and paced at the bank's real send period, as on the real
lane. On the real lane the `ros_io_bank` family talks to the device over the
topics below. The device's bridge runs outside ManyForge; ManyForge doesn't
start it.

## Topics and messages

Package `manyforge_io_interfaces` (in the ManyForge repository; it builds
alone with `rosidl_default_generators`). Names are fixed under the component
id:

| Topic | Type | Direction | Rate |
| --- | --- | --- | --- |
| `/<component_id>/io_bank/state` | `manyforge_io_interfaces/msg/IoBankState` | device to ManyForge | the model's `rate_hz` (200 Hz in the shipped model) |
| `/<component_id>/io_bank/command` | `manyforge_io_interfaces/msg/IoBankCommand` | ManyForge to device | at most one per send period, only when writes wait |

```text
# IoBankCommand
uint16 seq                # +1 per command; wraps 65535 -> 0
bool[64] value            # index = signal index
bool[64] mask             # true: set this output to value; false: leave it

# IoBankState
uint32 cycle              # +1 per refresh; wraps; going back = device restart
uint16 applied_seq        # seq of the last command the device applied
uint16 seq_errors         # +1 per rejected command (seq not the expected one); wraps
uint16 seq_error_expected # the latest rejection: the seq the device expects
uint16 seq_error_received # the latest rejection: the seq it received
bool[64] inputs           # index = signal index
bool[64] outputs          # the physical output values (read-back)
bool[64] refused          # per output: refused by the latest command that wrote it
uint16[64] device_code    # per output: the device's reason for that refusal, 0 = none
```

ManyForge subscribes to the state best-effort with a depth of 1 (a reliable
publisher matches) and publishes commands reliable with a depth of 1.

### What ManyForge expects of the device

- **Apply in order only.** The device applies a command only if its `seq` is
  the expected one, `applied_seq + 1` (65535 is followed by 0). Any other
  `seq` is rejected whole: nothing in it is applied, `seq_errors` counts it
  once, and `seq_error_expected` and `seq_error_received` record the numbers.
  After a rejection the device keeps expecting the missing number. A `seq`
  equal to `applied_seq` is the last command again (the bridge keeps the
  latest message) and is ignored.
- **Per output.** For each output whose `mask` bit is set, the device sets the
  value, or refuses the output: its `refused` bit set and its `device_code`
  your reason (not 0). Only a later command that writes the same output clears
  them, so a refusal is kept even when the next command applies before the
  next state sample. An output the PLC program will not drive (an interlock)
  is refused, not accepted and then held off: `outputs` is the physical value.
- **Order inside the device:** in the command cycle, the output values first
  and `applied_seq` last; in the state cycle, `applied_seq` first and the
  output values last. Then a sample can show "old sequence, new value"
  (ManyForge waits) but never "new sequence, old value" (which would read as
  an outside change).
- **State:** `cycle` grows by one per refresh. A sample with the same `cycle`
  as the previous one is not new; ten periods without a new sample make the
  stream stale: the component faults (`fault_stream_stale`, Recover) and
  motion stops. While samples keep arriving with a frozen `cycle` the fault
  has the reason `cycle_stopped`. The fault ends when new samples return.
- **Start-up guard.** After a start the command block still holds the
  bridge's last command: the device adopts its `seq` as `applied_seq` and
  never applies it again. A `cycle` that goes back means the device
  restarted: ManyForge ends the writes it was waiting for `unknown` and
  continues from the first fresh sample's `applied_seq + 1`, taking its
  `seq_errors` as the baseline. It does the same when the component is
  prepared.

### How a write ends

Writes that arrive between two send ticks are grouped into the next command,
at most one entry per output, the last write to an output winning; a write
never waits for another write. A write W on output `i`, sent in command `N`,
ends on the following state samples:

| Case | Result |
| --- | --- |
| W was replaced by a newer write to `i` before it was sent | the `output_overwritten` anomaly: `succeeded` with the detail `superseded`, or `failed` with `io_output_overwritten` when its reaction is `fail_node` |
| `applied_seq` reaches `N` and `refused[i]` is set | `failed`, `io_output_source_rejected`; the details name the output and carry `device_code[i]` |
| `applied_seq` reaches `N`, not refused | the sample's `outputs[i]` is the read-back: equal to W's value: `succeeded`; different: the `output_externally_set` anomaly (`succeeded`, or `failed` with `io_output_externally_set` when its reaction is `fail_node`) |
| the device rejects a number at or before `N`, or 40 device cycles pass without `applied_seq` reaching `N` | `failed`, `io_output_not_applied`, for W and every write sent after it; ManyForge's next command takes the number the device expects. A rejection also counts `wrong_io_seq_number`. The node's `automatic_retries` may resend the identical command |
| the stream goes stale, or the device restarts | `unknown`, `io_output_acceptance_unknown` |

What each result means for a Program, retries and the anomalies are described
in [I/O in ManyForge](../reference/IO_ARCHITECTURE.md).

### Set several outputs in one write

The **Set outputs** node (`io.set_outputs`) writes 1 to 64 boolean outputs of
one I/O device in one request. Each row names one output and its value:

```yaml
- node_id: io.set_outputs
  instance_id: clamp_and_blow
  parameters:
    outputs:
      - {signal: {component_id: plc_io, signal_name: clamp}, value: true}
      - {signal: {component_id: plc_io, signal_name: blow_off}, value: false}
```

A bank sends all of them in one command, so the PLC applies them in the same
cycle, and the node has one result for all: it succeeds when the device
applied every output, fails when the device refused any of them or did not
apply the command (naming every refused output), and is unknown when the
outcome is unknown; a failed write is resent only as the node's
`automatic_retries` says (below). The rows are literal (no key or parameter
supplies them). Composer and the Program check refuse rows on more than one
device (`io_outputs_several_devices`), an output named twice
(`io_output_named_twice`) and an output that isn't a declared output of a
component with the output-write capability. A device that can't apply
several outputs in one command refuses the whole write
(`execution_component_command_unsupported`); nothing is written.

### Retries and reactions of a write node

**Set output** (`io.set_output`) and **Set outputs** have two more
parameters, both literal (no key or parameter supplies them):

- `automatic_retries` (0 to 10, default 0): how often the node sends a write
  again when the device did not apply it (`io_output_not_applied`). A retry
  sends the identical command again, so the device applies it once whether
  the first one was lost or arrives late. Nothing else is retried: not a
  refusal by the device (`io_output_source_rejected`), not an unknown result
  (`io_output_acceptance_unknown`: a repeat could apply the write twice), and
  not a failure the node chose with a reaction. With the default 0, a lost
  write fails the node. Only devices that prove a command was not applied (a
  bank) ever fail with `io_output_not_applied`; a device that does not (the
  xArm) is never retried.
- `anomaly_reactions`: what the node does when an I/O anomaly touches its
  write, replacing the device's setting for this node anomaly by anomaly. The
  anomalies are `output_overwritten` (a newer write to the same output
  replaced this value before it was sent), `output_externally_set` (the
  output read back another value after the write) and `wrong_io_seq_number`
  (the device rejected a command number). Each is `record` (the default on
  the device), `alarm` or `fail_node`. An anomaly the node leaves out takes
  the device's setting;
  `wrong_io_seq_number` takes `record` or `alarm` only, because its writes
  fail anyway. With `fail_node` the node fails with `io_output_overwritten`
  or `io_output_externally_set`.

```yaml
- node_id: io.set_output
  instance_id: clamp
  parameters:
    signal: {component_id: plc_io, signal_name: clamp}
    value: true
    automatic_retries: 2
    anomaly_reactions: {output_overwritten: fail_node}
```

A write whose value was replaced by a newer write to the same output before it
was sent succeeds with the detail `superseded`: the Program asked for a later
value of the same output and got it, in order. A manual write shows the same
detail in its result.

### Latency

With the execution host's log level at debug, every command logs one
`io_bank command` line with its `seq`, the number of outputs it set,
`sent_at_ns`, `decided_at_ns`, `latency_ms` and outcome.

## Simulated PLC

`sim_plc` serves the device side for tests and for a real-lane Deployment
without hardware. Start it by hand next to ManyForge, with
`<config_dir>/plc_io.yaml` containing `mode: bank` (optional `rate_hz`, up to
1000, default 200; `mirror: true` loops each output back to the input of the
same index):

```bash
ros2 run manyforge_ros_bringup sim_plc --device plc_io --config-dir <config_dir>
```

It follows the device rules above, including the start-up guard. Test
switches are ROS parameters of `/manyforge/sim_plc_plc_io`:

| Parameter | Effect |
| --- | --- |
| `bank.response` | `accept` (default) or `no_answer` (never applies a command) |
| `bank.refused` | the output indexes it refuses, e.g. `"2,5"` (empty: none) |
| `bank.device_code` | the `device_code` of each refused output |
| `bank.apply_delay_cycles` | applies each command that many cycles late |
| `bank.publishing` | `false`: the state stream stops |
| `bank.frozen` | `true`: samples repeat with a frozen `cycle` |
| `bank.restart` | `true`: the PLC restarts (`cycle`, outputs, counters and `applied_seq` reset) |
| `bank.drop_commands` | the next n commands received are dropped, so the following ones are rejected |
| `bank.reorder` | `true`: the next two commands arrive swapped |
| `bank.external_set` | outputs forced by the "site logic", `index=0\|1` pairs, e.g. `"3=1,4=0"` (empty: none) |

## Example: a Siemens PLC through ROXSIE

ROXSIE (Siemens' ROS 2 PLC connector) generates the PLC blocks and a ROS 2
bridge node from a YAML file. Give it the `manyforge_io_interfaces` package
as its custom-interface workspace. One bank, `plc_io`, at 200 Hz (5 ms), both
topics in cyclic interrupt OBs (`priority: 1`):

```yaml
system:
  ros2: {package_name: roxsie_plc_io, node_name: plc_io_node}
  rib: {app_ipv4_address: "127.0.0.1", app_port: 27567, version: "v2.2.4"}
topics:
  - type: "manyforge_io_interfaces/msg/IoBankState.msg"
    name: "/plc_io/io_bank/state"
    provider: "plc"
    rate: 200.0
    priority: 1
  - type: "manyforge_io_interfaces/msg/IoBankCommand.msg"
    name: "/plc_io/io_bank/command"
    provider: "ros2"
    rate: 200.0
    priority: 1
```

The generator drops the leading `/` and turns each further `/` into `__`:
the state is filled in DB `ToRos2_plc_io__io_bank__state` (the user section
of its OB, before the copy) and the command arrives in DB
`FromRos2_plc_io__io_bank__command` (the user section of its OB, after the
copy). `bool[64]` becomes `Array[0..63] of Bool`, `uint16` becomes `UInt`,
`uint32` becomes `UDInt` and `uint16[64]` becomes `Array[0..63] of UInt` (the
per-output `device_code`). The `UInt` round trip through the bridge, and the
wrap of `seq` across 65535, are checked on the IPC before a site relies on
them.

**User code.** One global data block `IoBank`, not retain:
`q : Array[0..63] of Bool`, `refused : Array[0..63] of Bool`,
`device_code : Array[0..63] of UInt`, `applied_seq : UInt`,
`seq_errors : UInt`, `seq_error_expected : UInt`, `seq_error_received : UInt`,
`rejecting : Bool`, `cycle : UDInt`, `first_command : Bool`.

```scl
// OB100 (start-up)
"IoBank".first_command := TRUE;
"IoBank".rejecting := FALSE;

// Command topic's OB, user section after the copy
#cmd := "FromRos2_plc_io__io_bank__command";              // or use the DB fields directly
IF "IoBank".first_command THEN
    // After a start the command DB holds the bridge's last command: adopt its seq, never apply it.
    "IoBank".applied_seq := #cmd.seq;
    "IoBank".first_command := FALSE;
ELSIF #cmd.seq <> "IoBank".applied_seq THEN               // the DB holds a command not yet applied
    IF "IoBank".applied_seq = 65535 THEN #expected := 0; ELSE #expected := "IoBank".applied_seq + 1; END_IF;
    IF #cmd.seq <> #expected THEN                         // out of sequence: reject, apply nothing
        IF NOT "IoBank".rejecting OR #cmd.seq <> "IoBank".seq_error_received THEN   // count each command once
            "IoBank".seq_error_expected := #expected;
            "IoBank".seq_error_received := #cmd.seq;
            IF "IoBank".seq_errors = 65535 THEN "IoBank".seq_errors := 0;
            ELSE "IoBank".seq_errors := "IoBank".seq_errors + 1; END_IF;
            "IoBank".rejecting := TRUE;
        END_IF;
    ELSE
        "IoBank".rejecting := FALSE;
        FOR #i := 0 TO 63 DO
            IF #cmd.mask[#i] THEN
                "IoBank".refused[#i] := FALSE;            // only a command that writes i clears its bit
                "IoBank".device_code[#i] := 0;            // the reason goes with the bit
                IF "WriteAllowed"(#i) THEN
                    "IoBank".q[#i] := #cmd.value[#i];     // 1st: the values
                ELSE
                    "IoBank".refused[#i] := TRUE;         // won't drive it: refuse, never accept and hold off
                    "IoBank".device_code[#i] := 2;        // site code: interlocked
                END_IF;
            END_IF;
        END_FOR;
        "IoBank".applied_seq := #cmd.seq;                 // last
    END_IF;
END_IF;

// State topic's OB, user section before the copy
"IoBank".cycle := "IoBank".cycle + 1;
"ToRos2_plc_io__io_bank__state".applied_seq := "IoBank".applied_seq;            // 1st
"ToRos2_plc_io__io_bank__state".device_code := "IoBank".device_code;          // whole array
"ToRos2_plc_io__io_bank__state".seq_errors := "IoBank".seq_errors;
"ToRos2_plc_io__io_bank__state".seq_error_expected := "IoBank".seq_error_expected;
"ToRos2_plc_io__io_bank__state".seq_error_received := "IoBank".seq_error_received;
"ToRos2_plc_io__io_bank__state".cycle := "IoBank".cycle;
"ToRos2_plc_io__io_bank__state".refused := "IoBank".refused;
"ToRos2_plc_io__io_bank__state".inputs[0] := "PartPresent";                    // one line per input
"Valve1" := "IoBank".q[0];                                                      // one line per output
"ToRos2_plc_io__io_bank__state".outputs[0] := "Valve1";                         // last: the real values
```

`#cmd` (the command's type), `#i : Int` and `#expected : UInt` are
temporaries of the command OB. `"WriteAllowed"` stands for the site's own
interlock check; use `TRUE` if every output may be written. `IoBank.q` is
ManyForge's image: the site's logic drives the physical outputs from it and
may override them (an interlock, a manual mode), but never writes `IoBank.q`
itself; an override shows as `output_externally_set`.

**DDS on the PLC's host.** ManyForge runs Fast DDS over UDP only (its
launcher's default, `FASTDDS_BUILTIN_TRANSPORTS=UDPv4`). Set the same
variable in the bridge's compose file: the bridge runs as its own user with
the host's `/dev/shm`, and Fast DDS shared-memory files left by one user can
break same-host DDS for processes of another user without an error. RIB's own
shared memory, between the bridge and the PLC, is not affected.

## Anomalies, keys and limits

The three I/O anomalies (`output_overwritten`, `wrong_io_seq_number`,
`output_externally_set`), their Program keys `io_anomaly.<component_id>.*`,
their History records and alarms, and the limits of a cyclic link (shortest
pulse, concurrent writes, short input pulses) are the same for every I/O
device: see [I/O in ManyForge](../reference/IO_ARCHITECTURE.md).
