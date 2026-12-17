#!/usr/bin/env python3
"""Live Stop matrix (0.4.0 release gate, OD-401).

Drives a running workbench through the Composer REST API the GUI uses. For
every cell (a Stop kind at a moment of the cycle) it executes the Scenario
``mock_stop_matrix_cell`` (next to this file; see build_scenario.py), waits
for the moment by polling the run's status, sends the Stop, and checks what
the specs say follows: the Stop accepted, every group settled (none left
Stopping), the run state and the stopped node's status, the robot stopped,
the other robot going on under a group Stop, the recovery shown, then the
recovery (Resume, Execute after Halt) and the cycle completing, the run's
History node attempts (OD-440 ``not_started`` where a Start was held before
admission; OD-455: a successful attempt of an instant node, and its failed
check, is counted in the run's ``program_node_counts`` rows instead), and
after the cycle's Reset no hold left and Execute ready.

Stop kinds (the engine's outcome table axes, test_e12_stop_outcome_table.cpp):

- ``stop``: an operator Stop of one motion group (``motion-stop``);
- ``stop_all``: Stop all (``/api/execution/stop-all``);
- ``halt``: Halt (``/api/execution/halt``), recovered with Execute;
- ``reset``: Reset of the active run (``/api/program/cycle/reset``). Its first
  phase is the engine's Program Stop (the run's Forced Program End,
  cycle_owner.cpp ``stop_program_run``); the API has no other route to a
  Program Stop, so the Program Stop cells are these.

Each expectation names its spec source; a check the specs leave open is
recorded as observed and marked ``undefined``, never passed or failed.

Output in ``--out``: ``results.jsonl`` (one row per cell attempt, with the
machine and the commit), ``summary.json`` and ``summary.txt`` (one table row
per cell). Rows are bounded (a quoted reply is cut at 2 KiB, a run or cycle
status and an error's payload at 16 KiB), so the output is bounded by cells x
repeats. A Reset that fails, or a cycle left terminal with its run not ended,
is a broken cell state: the run stops there with an error row (a finding,
not the next cells' misses).

Stdlib only; runs in any container that reaches the workbench::

  python3 scripts/soak/stop_matrix/stop_matrix.py --base-url http://192.168.1.136:3000 \\
      --out /tmp/stop-matrix --repeat 1 [--cells stop@joint_move halt@...] [--lane mock]

``--list`` prints the cell table (with the spec sources) and exits.
"""

from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass, field
import fnmatch
import json
from pathlib import Path
import socket
import subprocess
import sys
import time
import traceback
from typing import Any, Callable, Iterable

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import load_soak as soak  # noqa: E402

HERE = Path(__file__).resolve().parent
SCENARIO = "mock_stop_matrix_cell"
# The shipped node catalog and this Scenario's Program: which nodes are
# instant (OD-455).
CATALOG_PATH = HERE.parents[2] / "manyforge_behavior/resources/node_catalog.yaml"
PROGRAM_PATH = HERE / f"{SCENARIO}.scenario/program.yaml"
# The workbench's view of this folder (its /workspace is the checkout).
DEFAULT_SCENARIO_PATH = f"/workspace/scripts/soak/stop_matrix/{SCENARIO}.scenario"
SOURCE_LABEL = "stop_matrix_live"
LITE6, UR5E = "lite6_arm", "ur5e_arm"
ENDED_RUN = frozenset({"succeeded", "failed", "stopped"})
# Operation states in which the robot may still move (operation_runtime.hpp).
MOVING = frozenset({"dispatching", "executing", "stopping"})
BEFORE_EXECUTING = frozenset({"queued", "resolving", "planning", "validating", "prepared", "dispatching"})
HELD_GROUP = frozenset({"held", "mixed"})
# OD-447: a node a Stop is ending shows `stopping` until its stopped
# operation is reported, then `held`.
STOPPING = "stopping"
POLL_S = 0.05
# The Program's own failure hold; any other is a finding.
HOLD_NODE = "unreachable_hold"
CUT = 2048
# A run or cycle status, an error's payload: what diagnosis needs, still bounded.
FULL_CUT = 16384

# The Program's nodes (build_scenario.py).
STATION = ("read_part_initial", "wait_part", "check_part", "clamp_on", "settle_timer")
LITE6_NODES = ("open_gripper_start", "move_to_rest", "move_to_pick_approach", "move_to_pick", "close_gripper",
               "attach_graspable", "begin_carrying", "pick_retreat", "move_to_drop_approach", "move_to_drop",
               "end_carrying", "open_gripper_release", "detach_graspable", "drop_retreat", "return_rest")
UR5E_NODES = ("ur5e_open_gripper", "ur5e_joint_motion", "ur5e_close_gripper", "ur5e_dwell",
              "ur5e_joint_motion_2", "ur5e_open_gripper_end")
GROUP_OF = {**{n: LITE6 for n in LITE6_NODES}, **{n: UR5E for n in UR5E_NODES}, "unreachable_hold": LITE6}
# The pneumatic gripper command (one `gripper_command`, no Kernel operation).
PNEUMATIC = frozenset({"open_gripper_start", "close_gripper", "open_gripper_release"})
MOTIONS = frozenset({"move_to_rest", "move_to_pick_approach", "move_to_pick", "pick_retreat", "move_to_drop_approach",
                     "move_to_drop", "drop_retreat", "return_rest", "ur5e_joint_motion", "ur5e_joint_motion_2",
                     "unreachable_hold"})

# Spec sources, once.
SPEC = {
    "never_refused": "DEVELOPMENT_WORKBENCH.md 'Stop, Stop all and Halt': a Stop is never refused",
    "settle": "OD-401: each Stop checked to settle (no group left Stopping), show its recovery, Resume and let "
              "the cycles complete",
    "stopped": "STOP_PROFILES.md: each robot uses its Stop settings for every Stop level; model §1 E11: "
               "containment is immediate, at the element",
    "group_stop": "DEVELOPMENT_WORKBENCH.md: Stop stops the Program motion of the selected groups, the tree keeps "
                  "running; spec 400 §7.2.1: a group is only a selection (the other group is not held)",
    "stop_all": "DEVELOPMENT_WORKBENCH.md: Stop all stops all motion, every group is stopped and waits for its "
                "Resume; spec 400 §7.2.1: built-in `all` covers every node",
    "halt": "DEVELOPMENT_WORKBENCH.md: Halt is Stop all and pauses the tree until Execute or Reset; after Execute "
            "motion stays stopped until Run or Resume (E12 table kHaltCite)",
    "opens": "model §2.3 table row 3 (E4): a motion or gripper command is cancelled, its result recorded "
             "`interrupted` once the cancel is confirmed, or its real result if it completed first; E12 + "
             "STOP_PROFILES.md 'Stop and resume': Resume replans (a new attempt); E12 table kHoldCite: run "
             "`intervention_required`, node held",
    "gripper_done": "STOP_PROFILES.md 'Grippers': a command already done is left to finish",
    "wait_hold": "OD-423: a hold (Stop, Stop all) does not cancel a wait; it keeps watching (one attempt)",
    "wait_halt": "OD-423: a Halt pauses a wait with the tree; on Execute it is evaluated on the current value",
    "wait_end": "OD-423: Reset or a Program Stop ends a wait; model §2.3 row 3: result `interrupted`",
    "timer_hold": "model §2.3 table row 4 + catalog `timer`: a held Timer pauses (duration_while_held pause); "
                  "Program time stands still while halted (one attempt)",
    "timer_end": "catalog `timer` (spec 410): a Program Stop or Reset ends the delay as interrupted",
    "end": "model §2.3/E4 + E12 table kEndCite: a Program Stop or Reset ends the run `stopped`; a node never "
           "entered has nothing to record (§2.8)",
    "admission": "model §2.3 row 1 (E4) + E12 table kAdmissionCite: a Start the element held before admission is "
                 "held, nothing sent, entered again after Resume; OD-440: History `not_started` then the real "
                 "attempt",
    "admission_end": "OD-438: on a Program Stop or Reset it shows not started (`idle`); OD-440: History "
                     "`not_started` when the run ends; a node never entered has nothing to record (§2.8)",
    "od448": "OD-448: an attempt a hold ends (Stop, Stop all, Halt) and that re-runs is `stopped`; one a Program "
             "Stop or Reset ends is `interrupted` for every node kind (timers and dwells included)",
    "od449": "OD-449: a Stop that holds only a pneumatic command (no Kernel operation, nothing to recover) "
             "leaves the run `running`, with no recovery offer",
    "od447": "OD-447: a node a Stop is ending shows `stopping` until its stopped operation is reported, then "
             "`held`; Resume is not offered while a covered node is `stopping`",
    "not_entered": "E12 table kNotEnteredCite: a node not entered when its branch was held is entered once after "
                   "Resume (one attempt)",
    "after_commit": "model E12: a Stop after a motion's end leaves it succeeded (not re-run)",
    "failure_hold": "spec 400 §7.2: a newer Stop keeps the affected scope held; spec 400 'Per-node failure holds': "
                    "Continue returns FAILURE to the tree (the Fallback's alternative runs)",
    "idle": "DEVELOPMENT_WORKBENCH.md: Stop all also works with no Program loaded; Halt with no Program run "
            "stops everything and blocks nothing afterwards",
    "history": "OBSERVABILITY.md `program_node_attempt_finished`: one event per finished node attempt",
    "history_counts": "OD-455; OBSERVABILITY.md `program_node_counts`: a successful attempt of an instant node "
                      "(catalog `orchestration.clock`, or `orchestration.blackboard` without an awaited result), "
                      "and its failed check, is counted per node in the run's count rows, not given its own "
                      "`program_node_attempt_finished` row; its other outcomes keep their rows",
    "reset": "OBSERVABILITY.md `program_reset_finished`; model §3.1: Reset ends the run and returns the cycle "
             "to idle",
}


# ---------------------------------------------------------------- the cells

@dataclass(frozen=True)
class Moment:
    name: str
    what: str
    # The moment holds in this observation.
    ready: Callable[["Seen"], bool]
    # The moment needs the run's operations (History + operation reads).
    needs_operations: bool = False
    # Before the cell's Stop: an operator Stop of this group when `ready`,
    # then the cell's Stop once `then` holds.
    prelude: str | None = None
    then: Callable[["Seen"], bool] | None = None


@dataclass(frozen=True)
class Expect:
    """What the specs say follows the Stop (None: not checked)."""
    run_states: frozenset[str] | None = None
    # The run state when the node in flight had completed before the Stop
    # landed (the cell is then the E12 table's not-entered cell).
    run_states_if_done: frozenset[str] | None = None
    end_reason: str | None = None
    # node -> statuses allowed after the Stop settled.
    statuses: dict[str, frozenset[str]] = field(default_factory=dict)
    # node -> allowed sequences of History attempt outcomes in the run.
    history: dict[str, frozenset[tuple[str, ...]]] = field(default_factory=dict)
    # The group outside the Stop finishes the move it was making.
    peer_finishes: bool = False
    # Recovery then the cycle completes (False: the run ended).
    completes: bool = True
    # Checks the specs leave open (recorded as observed).
    undefined: tuple[str, ...] = ()


@dataclass(frozen=True)
class Cell:
    kind: str
    moment: str
    # The group of an operator Stop.
    group: str | None
    expect: Expect
    sources: tuple[str, ...]

    @property
    def name(self) -> str:
        scope = f":{self.group}" if self.group else ""
        return f"{self.kind}{scope}@{self.moment}"


@dataclass
class Seen:
    """One observation of the run."""
    at: float
    run: dict[str, Any]
    controls: dict[str, Any]
    # node -> state of its latest operation (only when the moment needs it).
    operation_state: dict[str, str] = field(default_factory=dict)

    @property
    def statuses(self) -> dict[str, str]:
        return dict(self.run.get("node_statuses") or {})

    @property
    def state(self) -> str | None:
        return self.run.get("state")

    def executing(self, node: str) -> bool:
        return self.statuses.get(node) == "running" and self.operation_state.get(node) == "executing"

    def before_executing(self, node: str) -> bool:
        return self.statuses.get(node) == "running" and self.operation_state.get(node) in BEFORE_EXECUTING

    def offers(self) -> list[dict[str, Any]]:
        return offers_of(self.controls)


def offers_of(controls: dict[str, Any]) -> list[dict[str, Any]]:
    rows = [row.get("offer", row) for row in controls.get("recovery_offers") or []]
    focused = controls.get("recovery_offer")
    if focused and all(o.get("offer_id") != focused.get("offer_id") for o in rows):
        rows.append(focused)
    return rows


def failure_offers(controls: dict[str, Any]) -> list[dict[str, Any]]:
    """The run's failure holds (`recovery_offers` lists only those)."""
    return [row["offer"] for row in controls.get("recovery_offers") or []]


def groups_of(controls: dict[str, Any]) -> dict[str, dict[str, Any]]:
    return {row["group_id"]: row for row in (controls.get("execution_selections") or {}).get("groups", [])}


def running(seen: Seen) -> list[str]:
    return [node for node, status in seen.statuses.items() if status == "running"]


def _running(node: str) -> Callable[[Seen], bool]:
    return lambda seen: seen.statuses.get(node) == "running"


def _succeeded(node: str) -> Callable[[Seen], bool]:
    return lambda seen: seen.statuses.get(node) == "success"


def _executing(*nodes: str) -> Callable[[Seen], bool]:
    return lambda seen: all(seen.executing(node) for node in nodes)


def _entry_held(seen: Seen) -> bool:
    """The Parallel began (the station is done and the UR5e branch entered)
    while the Lite 6 group is held, and the Lite 6 branch's first node waits:
    live it stays `idle` (the tree does not enter a held node, E12
    kNotEnteredCite); `held` when its Start was entered and the element held
    it before admission (OD-440)."""
    statuses = seen.statuses
    group = groups_of(seen.controls).get(LITE6, {}).get("state")
    return (statuses.get("settle_timer") == "success" and statuses.get(UR5E_NODES[0]) not in (None, "idle")
            and group in HELD_GROUP and statuses.get(LITE6_NODES[0]) in ("idle", "held"))


MOMENTS = {m.name: m for m in (
    Moment("idle", "no run: the cycle is idle after Reset", lambda seen: True),
    Moment("wait_input", "station Wait for input waits for part_present", _running("wait_part")),
    Moment("timer", "station Timer runs", _running("settle_timer")),
    Moment("lite6_entry_held", "Lite 6 group stopped during the station Timer; the Parallel then reaches its "
           "first node with the group held (not entered, or its Start held before admission)",
           _running("settle_timer"), prelude=LITE6, then=lambda seen: _entry_held(seen)),
    Moment("joint_move", "Lite 6 joint move executing", _executing("move_to_rest"), True),
    Moment("ur5e_joint_move", "UR5e joint move executing", _executing("ur5e_joint_motion"), True),
    Moment("both_first_moves", "both robots mid their first move", _executing("move_to_rest", "ur5e_joint_motion"),
           True),
    Moment("cartesian_move", "Lite 6 Cartesian move executing", _executing("move_to_pick_approach"), True),
    Moment("move_dispatch", "Lite 6 Cartesian move sent, its operation not yet executing (planning to "
           "dispatching)", lambda seen: seen.before_executing("move_to_pick_approach"), True),
    Moment("pneumatic_gripper", "Lite 6 pneumatic gripper closing", _running("close_gripper")),
    Moment("servo_gripper", "UR5e Robotiq servo gripper closing", _running("ur5e_close_gripper")),
    Moment("ur5e_timer", "UR5e Timer (in its group) runs", _running("ur5e_dwell")),
    Moment("after_move", "just after the Lite 6 first move succeeded", _succeeded("move_to_rest")),
    Moment("ur5e_after_move", "just after the UR5e first move succeeded", _succeeded("ur5e_joint_motion")),
    Moment("ur5e_second_move", "UR5e second move executing", _executing("ur5e_joint_motion_2"), True),
    Moment("failure_hold", "the unreachable move holds for intervention (its offer shown)",
           lambda seen: any(o.get("node_instance_id") == HOLD_NODE for o in failure_offers(seen.controls))),
)}


def _seqs(*seqs: tuple[str, ...]) -> frozenset[tuple[str, ...]]:
    return frozenset(seqs)


# OD-448: an attempt a hold ends (Stop, Stop all, Halt) and that re-runs on
# Resume is `stopped`; one a Program Stop or Reset ends is `interrupted`.
OPENS_HELD = _seqs(("stopped", "succeeded"), ("succeeded",))
ONE_SUCCESS = _seqs(("succeeded",))


def _opens(kind: str, node: str, group: str | None, *, peer: bool = False) -> Cell:
    """A motion or gripper command in flight."""
    gripper = node not in MOTIONS
    sources = ("opens", "od448", "od447", "stopped", "settle", "history") + (("gripper_done",) if gripper else ()) \
        + (("od449",) if node in PNEUMATIC else ())
    if kind == "reset":
        expect = Expect(run_states=frozenset({"stopped"}), end_reason="stopped",
                        statuses={node: frozenset({"interrupted", "success"})},
                        history={node: _seqs(("interrupted",), ("succeeded",))}, completes=False)
        return Cell(kind, _moment_of(node), None, expect, sources + ("end", "reset"))
    states = frozenset({"halted"}) if kind == "halt" else frozenset({"intervention_required"})
    # E12 table, not entered: `running` under a group Stop, `intervention_required` under Stop all.
    if_done = {"stop": frozenset({"running"}), "stop_all": frozenset({"intervention_required"}),
               "halt": frozenset({"halted"})}[kind]
    undefined: tuple[str, ...] = ()
    if node in PNEUMATIC and kind != "halt":
        # OD-449: a hold of only a pneumatic command (no Kernel operation,
        # nothing to recover) leaves the run `running`. Stop all also holds
        # the other robot, whose own hold may make it `intervention_required`.
        states = if_done = (frozenset({"running"}) if kind == "stop"
                            else frozenset({"running", "intervention_required"}))
    expect = Expect(run_states=states, run_states_if_done=if_done, statuses={node: frozenset({"held", "success"})},
                    history={node: OPENS_HELD}, peer_finishes=peer, undefined=undefined)
    extra = {"stop": ("group_stop",), "stop_all": ("stop_all",), "halt": ("halt",)}[kind]
    return Cell(kind, _moment_of(node), group, expect, sources + extra)


_NODE_MOMENT = {"move_to_rest": "joint_move", "ur5e_joint_motion": "ur5e_joint_move",
                "move_to_pick_approach": "cartesian_move", "close_gripper": "pneumatic_gripper",
                "ur5e_close_gripper": "servo_gripper", "ur5e_joint_motion_2": "ur5e_second_move"}


def _moment_of(node: str) -> str:
    return _NODE_MOMENT[node]


def _with_moment(cell: Cell, moment: str) -> Cell:
    return Cell(cell.kind, moment, cell.group, cell.expect, cell.sources)


def _cells() -> list[Cell]:
    cells: list[Cell] = []
    add = cells.append
    # No run.
    for kind in ("stop_all", "halt"):
        add(Cell(kind, "idle", None, Expect(completes=False, undefined=("the Stop event's recorded result",)),
                 ("idle", "never_refused")))
    # Station I/O wait (root, built-in `all` only).
    add(Cell("stop_all", "wait_input", None,
             Expect(history={"wait_part": ONE_SUCCESS},
                    undefined=("run state and wait_part status while the wait is held",)),
             ("wait_hold", "stop_all", "settle", "history")))
    add(Cell("halt", "wait_input", None,
             Expect(run_states=frozenset({"halted"}), history={"wait_part": ONE_SUCCESS},
                    undefined=("wait_part status while halted",)),
             ("wait_halt", "halt", "settle", "history")))
    add(Cell("reset", "wait_input", None,
             Expect(run_states=frozenset({"stopped"}), end_reason="stopped",
                    statuses={"wait_part": frozenset({"interrupted"})},
                    history={"wait_part": _seqs(("interrupted",)), "open_gripper_start": _seqs(())},
                    completes=False),
             ("wait_end", "od448", "end", "reset", "history")))
    # Station Timer.
    add(Cell("stop_all", "timer", None,
             Expect(history={"settle_timer": ONE_SUCCESS},
                    undefined=("run state and settle_timer status while the Timer is held",)),
             ("timer_hold", "stop_all", "settle", "history")))
    add(Cell("halt", "timer", None,
             Expect(run_states=frozenset({"halted"}), history={"settle_timer": ONE_SUCCESS},
                    undefined=("settle_timer status while halted",)),
             ("timer_hold", "halt", "settle", "history")))
    add(Cell("reset", "timer", None,
             Expect(run_states=frozenset({"stopped"}), end_reason="stopped",
                    statuses={"settle_timer": frozenset({"interrupted"})},
                    history={"settle_timer": _seqs(("interrupted",))}, completes=False),
             ("timer_end", "od448", "end", "reset", "history")))
    # A Start held before admission (the Lite 6 group stopped before its branch began).
    # Not entered (`idle`, one attempt after Resume) or, when the Start raced
    # the hold, held before admission (`held`, `not_started` then the attempt).
    add(Cell("stop", "lite6_entry_held", LITE6,
             Expect(statuses={"open_gripper_start": frozenset({"idle", "held"})},
                    history={"open_gripper_start": _seqs(("succeeded",), ("not_started", "succeeded")),
                             "settle_timer": ONE_SUCCESS},
                    undefined=("run state while only a Start is held",)),
             ("not_entered", "admission", "group_stop", "settle", "history")))
    add(Cell("reset", "lite6_entry_held", None,
             Expect(run_states=frozenset({"stopped"}), end_reason="stopped",
                    statuses={"open_gripper_start": frozenset({"idle"})},
                    history={"open_gripper_start": _seqs((), ("not_started",))}, completes=False),
             ("admission_end", "end", "reset", "history")))
    # Motions and grippers in flight.
    for node, group in (("move_to_rest", LITE6), ("ur5e_joint_motion", UR5E), ("move_to_pick_approach", LITE6),
                        ("close_gripper", LITE6), ("ur5e_close_gripper", UR5E), ("ur5e_joint_motion_2", UR5E)):
        add(_opens("stop", node, group))
        if node != "ur5e_joint_motion":  # both_first_moves has the wide kinds at the UR5e's first move
            for kind in ("stop_all", "halt", "reset"):
                add(_opens(kind, node, None))
    # The Cartesian move sent but not yet executing.
    for kind in ("stop", "stop_all", "halt", "reset"):
        cell = _opens(kind, "move_to_pick_approach", LITE6 if kind == "stop" else None)
        add(_with_moment(cell, "move_dispatch"))
    # The pneumatic close left to finish under the hold: the scene attach behind
    # it is entered once after Resume (not entered while held), or its Start
    # was held before admission (`not_started` then the attempt, OD-440).
    for cell in [c for c in cells if c.moment == "pneumatic_gripper" and c.kind != "reset"]:
        cell.expect.history["attach_graspable"] = _seqs(("succeeded",), ("not_started", "succeeded"))
    # Both robots mid their first moves (the short matrix's cells 1 to 3): a
    # group Stop leaves the other robot to finish its move.
    for node, group in (("move_to_rest", LITE6), ("ur5e_joint_motion", UR5E)):
        add(_with_moment(_opens("stop", node, group, peer=True), "both_first_moves"))
    for kind in ("stop_all", "halt"):
        cell = _opens(kind, "move_to_rest", None)
        cell.expect.history["ur5e_joint_motion"] = OPENS_HELD
        cell.expect.statuses["ur5e_joint_motion"] = frozenset({"held", "success"})
        add(_with_moment(cell, "both_first_moves"))
    cell = _opens("reset", "move_to_rest", None)
    cell.expect.history["ur5e_joint_motion"] = _seqs(("interrupted",), ("succeeded",))
    add(_with_moment(cell, "both_first_moves"))
    # A Timer inside a motion group.
    add(Cell("stop", "ur5e_timer", UR5E,
             Expect(history={"ur5e_dwell": ONE_SUCCESS}, undefined=("ur5e_dwell status while held",)),
             ("timer_hold", "group_stop", "settle", "history")))
    add(Cell("halt", "ur5e_timer", None,
             Expect(run_states=frozenset({"halted"}), history={"ur5e_dwell": ONE_SUCCESS},
                    undefined=("ur5e_dwell status while halted",)),
             ("timer_hold", "halt", "settle", "history")))
    add(Cell("reset", "ur5e_timer", None,
             Expect(run_states=frozenset({"stopped"}), end_reason="stopped",
                    statuses={"ur5e_dwell": frozenset({"interrupted"})},
                    history={"ur5e_dwell": _seqs(("interrupted",))}, completes=False),
             ("timer_end", "od448", "end", "reset", "history")))
    # Just after a move (the short matrix's cells 4 and 5).
    add(Cell("stop_all", "after_move", None,
             Expect(history={"move_to_rest": ONE_SUCCESS},
                    undefined=("which Lite 6 node the Stop holds (the next one may not be entered yet)",)),
             ("after_commit", "stop_all", "settle", "history")))
    add(Cell("stop", "ur5e_after_move", UR5E,
             Expect(history={"ur5e_joint_motion": ONE_SUCCESS},
                    undefined=("which UR5e node the Stop holds",)),
             ("after_commit", "group_stop", "settle", "history")))
    # The failure hold.
    for kind, group in (("stop", LITE6), ("stop_all", None), ("halt", None)):
        add(Cell(kind, "failure_hold", group,
                 Expect(history={"unreachable_hold": _seqs(("failed",)), "hold_skipped": ONE_SUCCESS},
                        undefined=("whether the failure hold's offer stays under the Stop",
                                   "whether Continue or Resume comes first (the driver: Continue, then Resume of "
                                   "any group still held)",
                                   "the run state under the Stop")),
                 ("failure_hold", "settle", "history") + ({"stop": ("group_stop",), "stop_all": ("stop_all",),
                                                           "halt": ("halt",)}[kind])))
    add(Cell("reset", "failure_hold", None,
             Expect(run_states=frozenset({"stopped"}), end_reason="stopped",
                    history={"unreachable_hold": _seqs(("failed",))}, completes=False,
                    undefined=("unreachable_hold status after the run ended",)),
             ("end", "reset", "history")))
    return cells


CELLS = _cells()
KINDS = ("stop", "stop_all", "halt", "reset")


def select(cells: list[Cell], patterns: list[str] | None) -> list[Cell]:
    if not patterns:
        return list(cells)
    chosen = [c for c in cells if any(c.name == p or fnmatch.fnmatchcase(c.name, p) for p in patterns)]
    if not chosen:
        raise SystemExit(f"no cell matches {patterns}; see --list")
    return chosen


# ---------------------------------------------------------------- checks (pure)

@dataclass
class Check:
    name: str
    outcome: str  # pass, fail, undefined
    expected: Any = None
    observed: Any = None
    source: str = ""


def check(name: str, ok: bool, expected: Any, observed: Any, source: str) -> Check:
    return Check(name, "pass" if ok else "fail", expected, observed, source)


def attempts_by_node(rows: Iterable[dict[str, Any]]) -> dict[str, tuple[str, ...]]:
    """History node attempt outcomes per node, in attempt order."""
    found: dict[str, list[tuple[int, str]]] = {}
    for row in rows:
        attempt = row["attempt"]
        found.setdefault(attempt["node_instance_id"], []).append((int(attempt["node_attempt_id"]), row["outcome"]))
    return {node: tuple(outcome for _, outcome in sorted(items)) for node, items in found.items()}


def settle_checks(cell: Cell, seen: Seen) -> list[Check]:
    """The state right after the Stop settled."""
    out: list[Check] = []
    exp = cell.expect
    if exp.run_states is not None:
        done = exp.run_states_if_done is not None and all(seen.statuses.get(n) == "success" for n in exp.statuses)
        states = exp.run_states_if_done if done else exp.run_states
        out.append(check("run_state", seen.state in states, sorted(states), seen.state,
                         SPEC[cell.sources[0]] + ("; E12 table kNotEnteredCite (the node completed first)"
                                                  if done else "")))
    for node, allowed in exp.statuses.items():
        status = seen.statuses.get(node)
        out.append(check(f"status:{node}", status in allowed, sorted(allowed), status, SPEC[cell.sources[0]]))
    stopping = sorted(g for g, row in groups_of(seen.controls).items() if row.get("state") == "stopping")
    if seen.state not in ENDED_RUN:
        out.append(check("no_group_stopping", not stopping, [], stopping, SPEC["settle"]))
    moving = sorted(node for node, state in seen.operation_state.items()
                    if state in MOVING and _in_scope(cell, node))
    out.append(check("robot_stopped", not moving, [], moving, SPEC["stopped"]))
    return out


def recovery_checks(cell: Cell, seen: Seen, cycle: dict[str, Any]) -> list[Check]:
    """A stopped motion shows its recovery (OD-401): its group's Resume or an
    offer; a halted run, Execute."""
    if cell.kind == "halt":
        allowed = {row.get("command_kind"): row.get("allowed") for row in cycle.get("allowed_commands") or []}
        return [check("recovery_shown", allowed.get("program_resume_halt") is True, "program_resume_halt allowed",
                      allowed.get("program_resume_halt"), SPEC["halt"])]
    if cell.kind not in ("stop", "stop_all"):
        return []
    rows = groups_of(seen.controls)
    offered = {o.get("node_instance_id") for o in seen.offers()}
    missing = [node for node, status in seen.statuses.items()
               if status == "held" and node in GROUP_OF and node not in offered
               and rows.get(GROUP_OF[node], {}).get("resume_allowed") is not True]
    return [check("recovery_shown", not missing, [], missing, SPEC["settle"])]


# --- OD-455: instant nodes are counted, not given a row per attempt.

# The outcomes History counts for an instant node (Q1 B: a failed check too).
COUNTED_OUTCOMES = ("succeeded", "failed")


def counted_in_history(owner_api: str, awaits_result: bool) -> bool:
    """OD-455's rule (catalog_rules.cpp `CountedInHistory`): an instant kind
    is engine-local and never waits on anything outside the Program state."""
    return owner_api == "orchestration.clock" or (owner_api == "orchestration.blackboard" and not awaits_result)


def catalog_execution(path: Path) -> dict[str, tuple[str, bool]]:
    """Each kind's `execution.owner_api` and `awaits_result`, read from the
    catalog file (its top-level `- id:` entries and their execution block;
    stdlib only, no YAML parser)."""
    kinds: dict[str, list[Any]] = {}
    current: list[Any] | None = None
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("- id: "):
            current = kinds.setdefault(line[len("- id: "):].strip(), ["", None])
        elif current is not None and line.startswith("    owner_api: "):
            current[0] = line[len("    owner_api: "):].strip()
        elif current is not None and line.startswith("    awaits_result: "):
            current[1] = line[len("    awaits_result: "):].strip() == "true"
    return {kind: (api, bool(awaits)) for kind, (api, awaits) in kinds.items() if api and awaits is not None}


def program_kinds(path: Path) -> dict[str, str]:
    """The Program's node instance -> node kind, over its forest (its file is
    JSON)."""
    out: dict[str, str] = {}
    pending = list(json.loads(path.read_text(encoding="utf-8"))["forest"])
    while pending:
        node = pending.pop()
        out[node["instance_id"]] = node["node_id"]
        pending.extend(node.get("children") or [])
    return out


def instant_nodes(program: Path = PROGRAM_PATH, catalog: Path = CATALOG_PATH) -> frozenset[str]:
    execution = catalog_execution(catalog)
    return frozenset(node for node, kind in program_kinds(program).items()
                     if kind in execution and counted_in_history(*execution[kind]))


def counts_by_node(records: Iterable[dict[str, Any]]) -> dict[str, dict[str, int]]:
    """A run's `program_node_counts` rows summed per node: windows add up, and
    the parts of one window list different nodes."""
    out: dict[str, dict[str, int]] = {}
    for record in records:
        for node in record.get("nodes") or []:
            row = out.setdefault(node["node_instance_id"], {outcome: 0 for outcome in COUNTED_OUTCOMES})
            for outcome in COUNTED_OUTCOMES:
                row[outcome] += int(node.get(outcome) or 0)
    return out


def _split(sequence: tuple[str, ...]) -> tuple[tuple[str, ...], dict[str, int]]:
    """An instant node's expected outcomes: the rows it keeps, and its counts."""
    rows = tuple(o for o in sequence if o not in COUNTED_OUTCOMES)
    return rows, {outcome: sequence.count(outcome) for outcome in COUNTED_OUTCOMES}


def history_checks(cell: Cell, attempts: dict[str, tuple[str, ...]],
                   counts: dict[str, dict[str, int]] | None = None,
                   instant: frozenset[str] = frozenset()) -> list[Check]:
    out = []
    counts = counts or {}
    cited = "; ".join(SPEC[s] for s in cell.sources if s not in ("history", "settle", "stopped"))
    for node, allowed in cell.expect.history.items():
        got = attempts.get(node, ())
        if node not in instant:
            out.append(check(f"history:{node}", got in allowed, sorted(allowed), list(got),
                             SPEC["history"] + "; " + cited))
            continue
        expected = [{"rows": list(rows), "counted": counted} for rows, counted in map(_split, sorted(allowed))]
        observed = {"rows": list(got), "counted": counts.get(node, {outcome: 0 for outcome in COUNTED_OUTCOMES})}
        out.append(check(f"history:{node}", observed in expected, expected, observed,
                         SPEC["history_counts"] + "; " + SPEC["history"] + "; " + cited))
    return out


NOT_STARTED_CAUSES = frozenset({"program_node_stop_fence_active", "program_run_stop_fence_active",
                                "simulation_not_playing"})


def not_started_checks(rows: Iterable[dict[str, Any]]) -> list[Check]:
    """A `not_started` attempt names its cause by the cause's own typed code
    (OD-440, OD-448: never a generic code with the fence as its reason)."""
    out = []
    for row in rows:
        if row["outcome"] == "not_started":
            error = row.get("error") or {}
            code = error.get("code")
            out.append(check(f"not_started_cause:{row['attempt']['node_instance_id']}", code in NOT_STARTED_CAUSES,
                             sorted(NOT_STARTED_CAUSES), {"code": code, "details": error.get("details")},
                             "OD-440, OD-448; OBSERVABILITY.md `program_node_attempt_finished`"))
    return out


def end_checks(cell: Cell, run: dict[str, Any]) -> list[Check]:
    exp = cell.expect
    end = (run.get("run_end") or {}).get("end_reason")
    if exp.completes:
        return [check("cycle_completed", run.get("state") == "succeeded" and end == "completed",
                      "succeeded/completed", f"{run.get('state')}/{end}", SPEC["settle"])]
    if exp.end_reason is not None:
        return [check("run_end", end == exp.end_reason, exp.end_reason, end, SPEC["end"])]
    return []


def undefined_checks(cell: Cell, observed: dict[str, Any]) -> list[Check]:
    return [Check(f"undefined:{what}", "undefined", None, observed, "undefined in spec")
            for what in cell.expect.undefined]


def _in_scope(cell: Cell, node: str) -> bool:
    return cell.kind != "stop" or GROUP_OF.get(node) == cell.group


def verdict(checks: list[Check], error: str | None) -> str:
    if error:
        return "error"
    if any(c.outcome == "fail" for c in checks):
        return "fail"
    return "pass"


# ---------------------------------------------------------------- the workbench

class CellError(Exception):
    """A step of the cell failed before its checks (the row says which)."""

    def __init__(self, step: str, info: Any):
        super().__init__(step)
        self.step = step
        self.info = info


class BrokenCell(CellError):
    """The cell's state is broken (a Reset failed, or the cycle is terminal
    with its run not ended): a finding; the run stops here."""


def cut(value: Any, limit: int = CUT) -> Any:
    text = json.dumps(value, default=str, sort_keys=True)
    return value if len(text) <= limit else text[:limit] + "..."


def run_payload(run: dict[str, Any]) -> Any:
    """A run status for the results, without its (large, fixed) capture."""
    return cut({k: v for k, v in run.items() if k != "capture"}, FULL_CUT)


def broken_reason(cycle: dict[str, Any]) -> str | None:
    """Why the cycle status shows a broken cell state, or None. A run's own
    end also leaves the cycle terminal (awaiting its Reset); broken is a
    terminal cycle whose run did not end, or a failed Reset."""
    if cycle.get("state") != "terminal_awaiting_reset":
        return None
    code = str((cycle.get("failure") or {}).get("code") or "")
    if code.startswith("program_cycle_reset"):
        return code
    run_state = (cycle.get("run") or {}).get("state")
    if run_state is not None and run_state not in ENDED_RUN:
        return f"terminal_awaiting_reset with the run {run_state}"
    return None


def key() -> str:
    return soak.attribution("")["request_key"]


class Workbench:
    """The Composer REST API, read and commanded as the GUI does."""

    def __init__(self, scenario_path: str, reset_robot_position: bool = False):
        self.scenario_path = scenario_path
        # Each Reset also puts the robots back to their initial position (the
        # GUI's "Reset robot position"; Mock and Isaac only).
        self.reset_robot_position = reset_robot_position
        self.start_id = ""
        # operation -> (its run, its node): the latest operation of a node is
        # read within the run observed, never an earlier run's.
        self._op_node: dict[int, tuple[int, str]] = {}
        self._seen_accepted: set[int] = set()

    def get(self, path: str) -> Any:
        st, js = soak.get(path)
        if st != 200:
            raise CellError(f"GET {path}", {"http": st, "body": cut(js, FULL_CUT)})
        return js

    def read_start(self) -> str:
        self.start_id = self.get("/api/runtime")["application_start_id"]
        return self.start_id

    def _with_start(self, path: str) -> str:
        return f"{path}{'&' if '?' in path else '?'}application_start_id={self.start_id}"

    def body(self, **fields: Any) -> dict[str, Any]:
        return {"request_key": key(), "application_start_id": self.start_id, "source_label": SOURCE_LABEL,
                **fields}

    # --- reads

    def cycle(self) -> dict[str, Any]:
        return self.get("/api/cycle/status")

    def run(self, rn: int) -> dict[str, Any]:
        return self.get(self._with_start(f"/api/program/runs/{rn}"))

    def controls(self, rn: int) -> dict[str, Any] | None:
        st, js = soak.get(self._with_start(f"/api/program/runs/{rn}/runtime-controls"))
        return js if st == 200 else None

    def observe(self, rn: int, operations: bool) -> Seen:
        run = self.run(rn)
        seen = Seen(time.monotonic(), run, self.controls(rn) or {})
        if operations:
            seen.operation_state = self.operation_states(rn, running(seen))
        return seen

    def history(self, query: str, after: int = 0) -> list[dict[str, Any]]:
        """History rows of `query` newer than sequence `after`, newest first."""
        rows: list[dict[str, Any]] = []
        before: Any = None
        while True:
            page = self.get(self._with_start(f"/api/execution/history?{query}&limit=32"
                                             + (f"&before_sequence={before}" if before else "")))
            rows.extend(row for row in page["events"] if row["sequence"] > after)
            before = page.get("next_before_sequence")
            # A page the store's scan bound ended can be empty: follow its cursor.
            if not before or before <= after or (
                    page["events"] and min(row["sequence"] for row in page["events"]) <= after):
                return rows

    def newest_page(self, query: str) -> dict[str, Any]:
        """The first page of `query` that has rows: a page the store's scan
        bound ended can be empty, and its cursor says where to read on."""
        before: Any = None
        while True:
            page = self.get(self._with_start(f"/api/execution/history?{query}"
                                             + (f"&before_sequence={before}" if before else "")))
            before = page.get("next_before_sequence")
            if page["events"] or not before:
                return page

    def detail(self, sequence: int) -> dict[str, Any]:
        return self.get(f"/api/execution/history/{sequence}")["event"]["payload"]

    def operation_states(self, rn: int, nodes: Iterable[str]) -> dict[str, str]:
        """node -> state of its latest operation, for `nodes` (History
        `operation_accepted` names the node; the operation read, its state)."""
        nodes = set(nodes)
        page = self.newest_page(f"program_run_id={rn}&event_types=operation_accepted&limit=32")
        for row in page["events"]:
            if row["sequence"] in self._seen_accepted:
                continue
            self._seen_accepted.add(row["sequence"])
            journal = self.detail(row["sequence"]).get("journal_payload") or {}
            for participant in (journal.get("intent") or {}).get("participants", []):
                node = (participant.get("action_span") or {}).get("node_instance_id")
                if node:
                    self._op_node[int(row["event"]["operation_id"])] = (rn, node)
        latest: dict[str, int] = {}
        for op, (run, node) in self._op_node.items():
            if run == rn and node in nodes:
                latest[node] = max(op, latest.get(node, 0))
        out = {}
        for node, op in latest.items():
            st, js = soak.get(self._with_start(f"/api/execution/operations/{op}"))
            if st == 200:
                out[node] = js["operation"]["state"]
        return out

    def node_attempts(self, rn: int) -> list[dict[str, Any]]:
        rows = self.history(f"program_run_id={rn}&event_types=program_node_attempt_finished")
        return [self.detail(row["sequence"]) for row in rows]

    def node_counts(self, rn: int) -> list[dict[str, Any]]:
        """The run's `program_node_counts` records (OD-455)."""
        rows = self.history(f"program_run_id={rn}&event_types=program_node_counts")
        return [self.detail(row["sequence"]) for row in rows]

    def stop_events(self, since_sequence: int) -> list[dict[str, Any]]:
        """Stop events recorded after `since_sequence` (evidence for ST-6)."""
        out = []
        for row in self.history("event_types=stop_event_accepted&event_types=stop_event_completed", since_sequence):
            journal = self.detail(row["sequence"]).get("journal_payload") or {}
            out.append({"sequence": row["sequence"], "type": row["event"]["event_type"],
                        **{k: journal.get(k) for k in ("event_id", "requested", "applied", "accepted_at_ns",
                                                       "completed_at_ns", "result", "covered", "source_label")}})
        return out

    def last_sequence(self) -> int:
        page = self.newest_page("limit=1")
        return max((row["sequence"] for row in page["events"]), default=0)

    # --- commands

    def runner(self, path: str, body: dict[str, Any], step: str, timeout: float = 120) -> dict[str, Any]:
        st, row, _ = soak.runner_command(path, body, timeout=timeout)
        if not soak.succeeded(st, row):
            raise CellError(step, {"http": st, "error": soak.err(row), "row": cut(row, FULL_CUT)})
        return row

    def load(self) -> None:
        st, js = soak.apply_command("/api/scenario/load", {"path": self.scenario_path, "discard_unsaved": True},
                                    timeout=400)
        soak.load_outcome("load", st, js)

    def execute(self) -> int:
        applied = self.get("/api/program/applied")
        workspace = self.get("/api/program/workspace")
        self.runner("/api/program/runs", self.body(
            scenario_id=applied["scenario_id"], source_document_digest=applied["source_document_digest"],
            expected_applied_record_digest=applied["source"]["record_digest"],
            draft_program_revision=workspace["draft"]["programRevision"]), "execute")
        return int(self.cycle()["program_run_id"])

    def start_groups(self, rn: int, controls: dict[str, Any], groups: list[str], resume: bool) -> None:
        path = f"/api/program/runs/{rn}/{'resume-motion' if resume else 'motion-start'}"
        self.runner(path, self.body(program_run_id=rn, group_ids=groups,
                                    expected_hold_revision=controls["execution_selections"]["hold_revision"],
                                    reason="stop matrix"), "resume" if resume else "run")

    def stop(self, kind: str, rn: int | None, group: str | None) -> tuple[int, Any]:
        context = {"request_key": key(), "source_label": SOURCE_LABEL}
        if kind == "stop":
            return soak.post(f"/api/program/runs/{rn}/motion-stop", self.body(
                program_run_id=rn, group_ids=[group], reason="stop matrix"))
        if kind == "stop_all":
            return soak.post("/api/execution/stop-all", {"request_context": context})
        if kind == "halt":
            return soak.post("/api/execution/halt", {"request_context": context})
        raise ValueError(kind)

    def reset(self, bound_s: float = 120.0) -> dict[str, Any]:
        """Reset the cycle (a Program Stop first when a run is active), with
        the initial scene reloaded so the next cycle picks the part again.
        A broken cycle, a failed Reset or one that does not end Idle raises
        BrokenCell."""
        cycle = self.cycle()
        if cycle.get("state") == "idle_after_reset" and cycle.get("program_run_id") is None:
            return cycle
        if (reason := broken_reason(cycle)) is not None:
            raise BrokenCell("broken_before_reset", {"reason": reason, "cycle": cut(cycle, FULL_CUT)})
        try:
            self.runner("/api/program/cycle/reset", self.body(
                program_run_id=cycle["program_run_id"], expected_cycle_generation=cycle["cycle_generation"],
                expected_claim_generation=cycle["cycle_claim_generation"],
                terminal_reference=cycle["terminal_or_settlement_reference"],
                settlement_evidence_digest=cycle["terminal_or_settlement_reference"],
                reload_initial_scene=True, reset_robot_position=self.reset_robot_position), "reset")
        except CellError as error:
            raise BrokenCell("reset_failed", {"reset": error.info, "cycle": cut(self.cycle(), FULL_CUT)}) from None
        ok, after = until(self.cycle, lambda c: c.get("state") == "idle_after_reset" or broken_reason(c) is not None,
                          time.monotonic() + bound_s)
        if not ok or after.get("state") != "idle_after_reset":
            raise BrokenCell("reset_not_idle", {"reason": broken_reason(after), "bound_s": bound_s,
                                                "cycle": cut(after, FULL_CUT)})
        return cycle

    def resume_halt(self, rn: int) -> None:
        run = self.run(rn)
        self.runner(f"/api/program/runs/{rn}/resume-halt", self.body(
            program_run_id=rn, expected_run_revision=run["run_revision"], reason="stop matrix"), "execute_after_halt")

    def recovery_action(self, offer: dict[str, Any], action_id: str) -> None:
        self.runner("/api/cycle/recovery-actions", self.body(
            offer_id=offer["offer_id"], offer_revision=offer["offer_revision"], action_id=action_id,
            reason="stop matrix"), f"recovery:{action_id}")


# ---------------------------------------------------------------- one cell

def until(read: Callable[[], Any], done: Callable[[Any], bool], deadline: float) -> tuple[bool, Any]:
    while True:
        value = read()
        if done(value):
            return True, value
        if time.monotonic() >= deadline:
            return False, value
        time.sleep(POLL_S)


def covered(cell: Cell, seen: Seen) -> list[str]:
    """The nodes the cell's Stop covers (a group Stop: its group's nodes)."""
    return [n for n in seen.statuses if cell.kind != "stop" or GROUP_OF.get(n) == cell.group]


def stopping_nodes(cell: Cell, seen: Seen) -> list[str]:
    return sorted(n for n in covered(cell, seen) if seen.statuses.get(n) == STOPPING)


def _continue_action(offer: dict[str, Any]) -> dict[str, Any]:
    return next((a for a in offer.get("actions", []) if a.get("action_id") == "continue_with_failure"), {})


class Driver:
    def __init__(self, wb: Workbench, bound_s: float):
        self.wb = wb
        self.bound_s = bound_s
        # OD-455: the Program's instant nodes (counted, not given a row).
        self.instant = instant_nodes()
        # The running cell's evidence (kept in its row when a step fails).
        self.evidence: dict[str, Any] = {}

    def drive(self, rn: int, *, continue_holds: bool, started: set[str]) -> Seen:
        """One drive step: Run each group once, Continue a failure hold."""
        seen = self.wb.observe(rn, False)
        ready = [group for group, row in groups_of(seen.controls).items()
                 if group not in started and row.get("start_allowed") and row.get("state") == "ready"]
        if ready:
            try:
                self.wb.start_groups(rn, seen.controls, ready, resume=False)
                started.update(ready)
            except CellError as error:  # a stale hold revision: the next poll reads a fresh one
                if "stale" not in json.dumps(error.info, default=str):
                    raise
        if continue_holds:
            self.continue_hold(seen.controls)
        return seen

    def continue_hold(self, controls: dict[str, Any]) -> bool:
        """Continue the Program's own failure hold once its Continue is
        enabled (its Fallback then takes the alternative); any other failure
        hold ends the cell."""
        for offer in failure_offers(controls):
            if offer.get("node_instance_id") != HOLD_NODE:
                raise CellError("unexpected_failure_hold", cut(offer, FULL_CUT))
            if _continue_action(offer).get("enabled"):
                self.wb.recovery_action(offer, "continue_with_failure")
                return True
        return False

    def resolve_failure_hold(self, rn: int) -> list[str]:
        """Continue the failure hold, if shown: wait (bounded) for its
        Continue to be enabled, then for the hold to be resolved (its offer
        gone). Its disabled reason is the error when it never is."""
        offers = failure_offers(self.wb.controls(rn) or {})
        if not offers:
            return []

        def enabled(controls: dict[str, Any]) -> bool:
            rows = failure_offers(controls)
            return not rows or any(_continue_action(o).get("enabled") for o in rows)

        ok, controls = until(lambda: self.wb.controls(rn) or {}, enabled, time.monotonic() + self.bound_s)
        if not ok:
            rows = failure_offers(controls)
            raise CellError("continue_unavailable", {
                "bound_s": self.bound_s,
                "disabled_reason_code": [_continue_action(o).get("disabled_reason_code") for o in rows],
                "offers": cut(rows, FULL_CUT)})
        if not self.continue_hold(controls):
            return []  # resolved meanwhile
        ok, controls = until(lambda: self.wb.controls(rn) or {},
                             lambda c: all(o.get("node_instance_id") != HOLD_NODE for o in failure_offers(c)),
                             time.monotonic() + self.bound_s)
        if not ok:
            raise CellError("failure_hold_unresolved", {"bound_s": self.bound_s,
                                                        "offers": cut(failure_offers(controls), FULL_CUT)})
        return [f"continue:{HOLD_NODE}"]

    def to_end(self, rn: int, started: set[str]) -> dict[str, Any]:
        deadline = time.monotonic() + self.bound_s
        while time.monotonic() < deadline:
            seen = self.drive(rn, continue_holds=True, started=started)
            if seen.state in ENDED_RUN:
                return seen.run
            time.sleep(POLL_S)
        controls = self.wb.controls(rn) or {}
        raise CellError("run_end", {
            "bound_s": self.bound_s, "run": run_payload(self.wb.run(rn)),
            "groups": cut(groups_of(controls), FULL_CUT),
            "continue_disabled_reason_code": [_continue_action(o).get("disabled_reason_code")
                                              for o in failure_offers(controls)],
            "cycle": cut(self.wb.cycle(), FULL_CUT)})

    def wait_moment(self, rn: int, moment: Moment, started: set[str],
                    ready: Callable[[Seen], bool]) -> Seen:
        deadline = time.monotonic() + self.bound_s
        while True:
            seen = self.drive(rn, continue_holds=moment.name != "failure_hold", started=started)
            if moment.needs_operations:
                seen.operation_state = self.wb.operation_states(rn, running(seen))
            if ready(seen):
                return seen
            if seen.state in ENDED_RUN or time.monotonic() >= deadline:
                raise CellError("moment_missed", {"moment": moment.name, "state": seen.state,
                                                  "statuses": seen.statuses,
                                                  "groups": {g: r.get("state")
                                                             for g, r in groups_of(seen.controls).items()},
                                                  "operations": seen.operation_state,
                                                  "controls": cut(seen.controls, FULL_CUT)})
            time.sleep(POLL_S)

    def settle(self, cell: Cell, rn: int) -> Seen:
        """Until the Stop's groups are held and none is stopping, nor any
        node it covers (OD-447: `stopping` is a transient until the stopped
        operation is reported); a Reset: until the run ended."""

        def done(seen: Seen) -> bool:
            if cell.kind == "reset":
                return seen.state in ENDED_RUN
            rows = groups_of(seen.controls)
            if any(row.get("state") == "stopping" for row in rows.values()) or stopping_nodes(cell, seen):
                return False
            if cell.kind == "halt":
                return seen.state == "halted"
            groups = [cell.group] if cell.kind == "stop" else list(rows)
            return all(rows.get(g, {}).get("state") in HELD_GROUP or _group_done(seen, g) for g in groups)

        ok, seen = until(lambda: self.wb.observe(rn, False), done, time.monotonic() + self.bound_s)
        if not ok:
            raise CellError("settle", {"bound_s": self.bound_s, "state": seen.state,
                                       "stopping_nodes": stopping_nodes(cell, seen), "statuses": seen.statuses,
                                       "groups": cut(groups_of(seen.controls), FULL_CUT)})
        # Every node's latest operation, for the robot-stopped check.
        seen.operation_state = self.wb.operation_states(rn, GROUP_OF)
        return seen

    def peer(self, cell: Cell, rn: int, at_stop: Seen) -> list[Check]:
        if not cell.expect.peer_finishes:
            return []
        other = UR5E if cell.group == LITE6 else LITE6
        moving = [n for n, s in at_stop.operation_state.items() if s == "executing" and GROUP_OF.get(n) == other]
        if not moving:
            return [Check("peer_finishes", "fail", "the other robot moving at the Stop", at_stop.operation_state,
                          SPEC["group_stop"])]

        def done(seen: Seen) -> bool:
            return all(seen.statuses.get(n) in ("success", "failure", "interrupted") for n in moving)

        ok, seen = until(lambda: self.wb.observe(rn, False), done, time.monotonic() + self.bound_s)
        held = groups_of(seen.controls).get(cell.group, {}).get("state")
        return [check("peer_finishes", ok and all(seen.statuses.get(n) == "success" for n in moving)
                      and held in HELD_GROUP, {"peer": "success", cell.group: "held"},
                      {"peer": {n: seen.statuses.get(n) for n in moving}, cell.group: held}, SPEC["group_stop"])]

    def recover(self, cell: Cell, rn: int) -> list[str]:
        """The GUI's recovery: Execute after a Halt; a failure hold's Continue
        (resolved before any Resume); Resume of every held group once it is
        offered (OD-447: not while a covered node is `stopping`); Run of a
        group never started."""
        steps = []
        if cell.kind == "halt":
            self.wb.resume_halt(rn)
            steps.append("execute")
        steps += self.resolve_failure_hold(rn)

        def offered(controls: dict[str, Any]) -> bool:
            return all(row.get("resume_allowed") is True for row in groups_of(controls).values()
                       if row.get("state") in HELD_GROUP)

        ok, controls = until(lambda: self.wb.controls(rn) or {}, offered, time.monotonic() + self.bound_s)
        rows = groups_of(controls)
        if not ok:
            raise CellError("resume_unavailable", {
                "bound_s": self.bound_s,
                "disabled_reason_code": {g: row.get("resume_unavailable_reason") for g, row in rows.items()
                                         if row.get("state") in HELD_GROUP and row.get("resume_allowed") is not True},
                "statuses": self.wb.run(rn).get("node_statuses"), "groups": cut(rows, FULL_CUT)})
        held = [g for g, row in rows.items() if row.get("state") in HELD_GROUP]
        if held:
            self.wb.start_groups(rn, controls, held, resume=True)
            steps.append("resume:" + ",".join(held))
            controls = self.wb.controls(rn) or {}
        ready = [g for g, row in groups_of(controls).items() if row.get("state") == "ready" and row.get("start_allowed")]
        if ready:
            self.wb.start_groups(rn, controls, ready, resume=False)
            steps.append("run:" + ",".join(ready))
        return steps

    def idle_cell(self, cell: Cell) -> tuple[list[Check], dict[str, Any]]:
        self.wb.reset(self.bound_s)
        st, js = self.wb.stop(cell.kind, None, None)
        checks = [check("stop_accepted", st == 200, 200, {"http": st, "body": cut(js)}, SPEC["never_refused"])]
        ok, readiness = until(lambda: self.wb.get("/api/program/readiness"),
                              lambda r: bool(r.get("can_execute")), time.monotonic() + self.bound_s)
        checks.append(check("execute_ready_after", ok, True, cut(readiness), SPEC["idle"]))
        return checks, {"stop_reply": cut(js)}

    def run_cell(self, cell: Cell) -> tuple[list[Check], dict[str, Any]]:
        moment = MOMENTS[cell.moment]
        self.wb.reset(self.bound_s)
        self.wb.read_start()
        rn = self.wb.execute()
        evidence = self.evidence
        evidence["program_run_id"] = rn
        started: set[str] = set()
        seen = self.wait_moment(rn, moment, started, moment.ready)
        if moment.prelude is not None:
            st, js = self.wb.stop("stop", rn, moment.prelude)
            evidence["prelude"] = {"group": moment.prelude, "http": st}
            if st != 200:
                raise CellError("prelude_stop", {"http": st, "body": cut(js)})
            seen = self.wait_moment(rn, moment, started, moment.then or moment.ready)
        evidence["at_stop"] = {"statuses": seen.statuses, "operations": seen.operation_state, "state": seen.state}
        history_mark = self.wb.last_sequence()
        stop_at = time.monotonic()
        checks: list[Check] = []
        if cell.kind == "reset":
            self.wb.reset(self.bound_s)
            checks.append(Check("stop_accepted", "pass", "reset succeeded", "succeeded", SPEC["reset"]))
        elif cell.kind == "stop" and moment.prelude == cell.group:
            checks.append(check("stop_accepted", evidence["prelude"]["http"] == 200, 200, evidence["prelude"],
                                SPEC["never_refused"]))
        else:
            st, js = self.wb.stop(cell.kind, rn, cell.group)
            evidence["stop_reply"] = cut(js)
            checks.append(check("stop_accepted", st == 200 and not (isinstance(js, dict) and js.get("ok") is False),
                                200, {"http": st}, SPEC["never_refused"]))
        settled = self.settle(cell, rn)
        evidence["settled_s"] = round(time.monotonic() - stop_at, 3)
        evidence["after_stop"] = {"statuses": settled.statuses, "state": settled.state,
                                  "groups": {g: r.get("state") for g, r in groups_of(settled.controls).items()},
                                  "operations": settled.operation_state}
        checks += settle_checks(cell, settled)
        checks += recovery_checks(cell, settled, self.wb.cycle())
        checks += self.peer(cell, rn, seen)
        if cell.expect.completes:
            evidence["recovery"] = self.recover(cell, rn)
            run = self.to_end(rn, started)
        else:
            run = self.wb.run(rn)
        ends = end_checks(cell, run)
        checks += ends
        evidence["run_end"] = {"state": run.get("state"), "run_end": cut(run.get("run_end"), FULL_CUT)}
        if any(c.outcome == "fail" for c in ends):
            evidence["run_end"]["run"] = run_payload(run)
            evidence["run_end"]["cycle"] = cut(self.wb.cycle(), FULL_CUT)
        rows, counts = self.history_settled(rn, cell)
        attempts = attempts_by_node(rows)
        evidence["history"] = {n: list(a) for n, a in attempts.items()}
        evidence["history_counts"] = counts
        checks += history_checks(cell, attempts, counts, self.instant)
        checks += not_started_checks(rows)
        checks += undefined_checks(cell, evidence["after_stop"])
        evidence["stop_events"] = self.wb.stop_events(history_mark)
        self.wb.reset(self.bound_s)
        stale = self.wb.controls(rn)
        readiness = self.wb.get("/api/program/readiness")
        checks.append(check("no_stale_holds", stale is None and bool(readiness.get("can_execute")),
                            "no runtime controls of the run; can_execute",
                            {"controls": cut(stale), "can_execute": readiness.get("can_execute")}, SPEC["settle"]))
        return checks, evidence

    def history_settled(self, rn: int, cell: Cell) -> tuple[list[dict[str, Any]], dict[str, dict[str, int]]]:
        """The run's node attempt records and its instant nodes' counts (OD-455)
        once History holds the run's last ones (History lands shortly after
        each attempt's end; the run's last count row at its end)."""
        expected = cell.expect.history

        def waits_for_row(node: str) -> bool:
            # A node some allowed outcome leaves without a row is not waited for.
            return all(_split(seq)[0] if node in self.instant else seq for seq in expected[node])

        def waits_for_count(node: str) -> bool:
            return node in self.instant and all(sum(_split(seq)[1].values()) for seq in expected[node])

        def done(found: tuple[list[dict[str, Any]], dict[str, dict[str, int]]]) -> bool:
            rows, counts = found
            attempts = attempts_by_node(rows)
            counted = all(node in counts for node in expected if waits_for_count(node))
            if cell.expect.completes:
                return "clamp_off" in attempts and counted
            return counted and all(node in attempts for node in expected if waits_for_row(node))

        _, found = until(lambda: (self.wb.node_attempts(rn), counts_by_node(self.wb.node_counts(rn))), done,
                         time.monotonic() + self.bound_s)
        return found

    def baseline(self) -> float:
        """One undisturbed cycle (its failure hold Continued): the bound of every wait."""
        self.wb.reset()
        self.wb.read_start()
        rn = self.wb.execute()
        started: set[str] = set()
        t0 = time.monotonic()
        self.bound_s = 600.0  # the first cycle: bounded by the Program's own timeouts
        run = self.to_end(rn, started)
        duration = time.monotonic() - t0
        if run.get("state") != "succeeded":
            raise CellError("baseline", {"run": run_payload(run)})
        self.wb.reset(self.bound_s)
        return duration


def _group_done(seen: Seen, group: str) -> bool:
    if group not in (LITE6, UR5E):
        return False
    nodes = [n for n, g in GROUP_OF.items() if g == group and n != "unreachable_hold"]
    return all(seen.statuses.get(n) == "success" for n in nodes)


# ---------------------------------------------------------------- results

def provenance(args: argparse.Namespace) -> dict[str, Any]:
    commit = args.commit
    if not commit:
        try:
            commit = subprocess.run(["git", "-C", str(HERE), "rev-parse", "HEAD"], capture_output=True, text=True,
                                    timeout=10).stdout.strip() or "unknown"
        except OSError:
            commit = "unknown"
    return {"machine": args.machine or socket.gethostname(), "commit": commit, "lane": args.lane,
            "base_url": args.base_url, "scenario_path": args.scenario_path,
            "reset_robot_position": args.reset_robot_position}


def summarize(rows: list[dict[str, Any]]) -> tuple[dict[str, Any], str]:
    cells: dict[str, dict[str, Any]] = {}
    for row in rows:
        entry = cells.setdefault(row["cell"], {"runs": 0, "pass": 0, "fail": 0, "error": 0, "failed_checks": set(),
                                               "undefined": set(), "errors": set()})
        entry["runs"] += 1
        entry[row["verdict"]] += 1
        for c in row["checks"]:
            if c["outcome"] == "fail":
                entry["failed_checks"].add(c["name"])
            elif c["outcome"] == "undefined":
                entry["undefined"].add(c["name"].removeprefix("undefined:"))
        if row.get("error"):
            entry["errors"].add(row["error"])
    summary = {name: {k: sorted(v) if isinstance(v, set) else v for k, v in entry.items()}
               for name, entry in cells.items()}
    lines = [f"{'cell':44} runs pass fail error  failed checks / errors"]
    for name, entry in summary.items():
        notes = ", ".join(entry["failed_checks"] + entry["errors"])
        lines.append(f"{name:44} {entry['runs']:4} {entry['pass']:4} {entry['fail']:4} {entry['error']:5}  {notes}")
    undefined = sorted({u for e in summary.values() for u in e["undefined"]})
    if undefined:
        lines.append("")
        lines.append("Recorded, undefined in spec: " + "; ".join(undefined))
    return summary, "\n".join(lines) + "\n"


def write_summary(out: Path, meta: dict[str, Any]) -> str:
    rows = [json.loads(line) for line in (out / "results.jsonl").read_text().splitlines() if line.strip()]
    summary, text = summarize(rows)
    header = f"Stop matrix on {meta['machine']} at {meta['commit']} (lane {meta['lane']}, {meta['base_url']})\n"
    if meta.get("stopped"):
        header += f"RUN STOPPED: broken cell state at {meta['stopped']}\n"
    (out / "summary.json").write_text(json.dumps({**meta, "cells": summary}, indent=1, sort_keys=True))
    (out / "summary.txt").write_text(header + text)
    return header + text


def list_cells(cells: list[Cell]) -> str:
    lines = []
    for cell in cells:
        exp = cell.expect
        expected = {k: v for k, v in {
            "run_state": sorted(exp.run_states) if exp.run_states else None,
            "end_reason": exp.end_reason,
            "status": {n: sorted(s) for n, s in exp.statuses.items()} or None,
            "history": {n: sorted(list(s) for s in seqs) for n, seqs in exp.history.items()} or None,
            "peer_finishes": exp.peer_finishes or None,
            "completes": exp.completes,
            "undefined": list(exp.undefined) or None,
        }.items() if v is not None}
        lines.append(json.dumps({"cell": cell.name, "moment": MOMENTS[cell.moment].what, "expected": expected,
                                 "sources": [SPEC[s] for s in cell.sources]}, sort_keys=True))
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------- main

def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--base-url", default=soak.BASE, help="Composer (GUI) URL of the workbench")
    ap.add_argument("--lane", choices=("mock", "sim", "real"), default="mock",
                    help="the lane of the Scenario's components (recorded; sim and real need --scenario-path)")
    ap.add_argument("--scenario-path", default=None, help=f"the Scenario as the workbench sees it "
                    f"(default: {DEFAULT_SCENARIO_PATH})")
    ap.add_argument("--cells", nargs="*", help="cell names or shell patterns, e.g. 'halt@*' 'stop:lite6_arm@*'")
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--out", help="results folder (required unless --list)")
    ap.add_argument("--machine", default="", help="machine name in the results (default: the host name)")
    ap.add_argument("--commit", default="", help="the workbench's commit (default: git HEAD of this checkout)")
    ap.add_argument("--no-load", action="store_true", help="the Scenario is already loaded and enabled")
    ap.add_argument("--reset-robot-position", action="store_true",
                    help="every Reset also resets the robots' position (Mock, Isaac)")
    ap.add_argument("--list", action="store_true", help="print the cell table and exit")
    args = ap.parse_args(argv)
    if args.scenario_path is None:
        if args.lane != "mock":
            ap.error("--scenario-path is required for the sim and real lanes")
        args.scenario_path = DEFAULT_SCENARIO_PATH
    if not args.list and not args.out:
        ap.error("--out is required")
    if args.repeat < 1:
        ap.error("--repeat must be at least 1")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    cells = select(CELLS, args.cells)
    if args.list:
        sys.stdout.write(list_cells(cells))
        return 0
    soak.BASE = args.base_url.rstrip("/")
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    meta = provenance(args)
    wb = Workbench(args.scenario_path, args.reset_robot_position)
    wb.read_start()
    driver = Driver(wb, 0.0)
    if not args.no_load:
        wb.reset()
        soak.do_new()
        wb.load()
        soak.bring_up({}, 180)
    driver.bound_s = max(driver.baseline(), 10.0)
    meta["bound_s"] = round(driver.bound_s, 2)
    broken: str | None = None
    with (out / "results.jsonl").open("a") as results:
        for repeat in range(args.repeat):
            for cell in cells:
                row: dict[str, Any] = {**meta, "cell": cell.name, "kind": cell.kind, "moment": cell.moment,
                                       "group": cell.group, "repeat": repeat,
                                       "t": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "error": None}
                checks: list[Check] = []
                driver.evidence = {}
                try:
                    if cell.moment == "idle":
                        checks, evidence = driver.idle_cell(cell)
                    else:
                        checks, evidence = driver.run_cell(cell)
                except (CellError, soak.StepFailed) as error:
                    row["error"] = error.step
                    evidence = {**driver.evidence, "info": cut(error.info, FULL_CUT)}
                    reason = broken_cell(wb, error)
                    if reason is not None:
                        row["error"] = "broken_cell_state"
                        evidence.update(step=error.step, broken_reason=reason)
                except Exception:  # a driver defect: the row keeps the traceback
                    row["error"] = "driver_error"
                    evidence = {**driver.evidence, "traceback": traceback.format_exc()[-FULL_CUT:]}
                row.update(application_start_id=wb.start_id, checks=[asdict(c) for c in checks],
                           evidence=evidence, verdict=verdict(checks, row["error"]))
                results.write(json.dumps(row, default=str, sort_keys=True) + "\n")
                results.flush()
                print(f"{row['t']} {cell.name}: {row['verdict']}"
                      + (f" ({row['error']})" if row["error"] else ""), flush=True)
                if row["error"] == "broken_cell_state":
                    broken = f"{cell.name}: {evidence['step']}: {evidence['broken_reason']}"
                    break
            if broken:
                break
        if broken:
            # A broken cell state is a finding: no further cell, nor the final cycle.
            meta["stopped"] = broken
            print(f"RUN STOPPED: broken cell state at {broken}", flush=True)
        else:
            # Execute works after the last cell too: one undisturbed cycle.
            row = {**meta, "cell": "final_cycle", "kind": None, "moment": None, "group": None, "repeat": None,
                   "t": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "error": None, "checks": [], "evidence": {}}
            try:
                row["evidence"]["duration_s"] = round(driver.baseline(), 2)
            except (CellError, soak.StepFailed) as error:
                row["error"], row["evidence"] = error.step, {"info": cut(error.info, FULL_CUT)}
            row["verdict"] = verdict([], row["error"])
            results.write(json.dumps(row, default=str, sort_keys=True) + "\n")
    print(write_summary(out, meta))
    print("ST-6 (Stop handed to the Stop lane first): not observable through the API; each row carries the "
          "Stop events' times as evidence only (see the report).")
    return 2 if broken else 0


def broken_cell(wb: Workbench, error: Exception) -> str | None:
    """Why a failed step left a broken cell state, or None (an ordinary miss)."""
    if isinstance(error, BrokenCell):
        return str((error.info or {}).get("reason") or error.step)
    try:
        return broken_reason(wb.cycle())
    except CellError:
        return None


if __name__ == "__main__":
    sys.exit(main())
