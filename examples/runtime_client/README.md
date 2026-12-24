# Runtime client example

A small operator client for a running cell: REST for the calls and
`/ws/control` for the status. It shows, one method each, how a panel or a
gateway does what the GUI's operator does:

| Action | Method |
|---|---|
| Load a Scenario | `RuntimeClient.load_scenario` |
| Execute | `RuntimeClient.execute` |
| Stop all | `RuntimeClient.stop_all` |
| Reset | `RuntimeClient.reset` |
| Answer an open question | `RuntimeClient.open_questions`, `answer_question` |
| Acknowledge alarms | `RuntimeClient.alarms`, `acknowledge_alarm`, `acknowledge_all_alarms` (one generation-fenced operation) |
| Read and write a key | `persistent_keys`, `write_persistent_key`, `runtime_keys`, `write_runtime_key` |
| Follow the status | `ControlFeed` (heartbeat and state credit included) |
| Show an error text | `RuntimeClient.error_catalog` (`GET /api/error-catalog`) |

The rules these calls follow (request keys, the application start id, fence
values) are in [Operator clients](../../docs/operations/OPERATOR_CLIENTS.md).
The client is an example to read and copy, not a supported package.

## Run it against the Mock lane

Mock needs no robot and no simulator. Start ManyForge with a bundled Scenario
(Docker; see [the workbench](../../docs/operations/DEVELOPMENT_WORKBENCH.md)):

```text
./manyforge run --project examples/mock_lite6_intervention_hold.scenario
```

Composer then answers at `http://localhost:9000`. In another terminal:

```text
python3 -m pip install "websockets>=16"
python3 examples/runtime_client/runtime_client.py status --seconds 5
python3 examples/runtime_client/runtime_client.py alarms
python3 examples/runtime_client/runtime_client.py keys
python3 examples/runtime_client/runtime_client.py tour --yes-move
```

`tour` Executes the Program (the Mock cell moves), follows the cycle state on
`/ws/control`, acknowledges alarms, prints open questions with their offer id and
revision (answer one with `answer --offer-id <id> --offer-revision <n> <option_id>`;
a question that has moved on is never answered), and ends with Stop all. Stop all
is attempted on every way out after Execute, errors and Ctrl-C included, and is
reported as accepted only when the server accepted it. `tour` needs a received
snapshot before it Executes and stops with an error if the session ends. Every command that moves
the cell needs `--yes-move`; on a real cell, start nothing without the
operator's authorization. Other commands: `load <folder>`, `execute`,
`stop-all`, `reset`, `questions`, `acknowledge-all`, `write-key <key> <json>`,
`error-text <code>`. `--base http://host:9000` points it at another Composer.

## Test it

The test runs the client against small in-process servers that answer like
Composer, so no ManyForge is needed (Python 3.12, `pytest`, `websockets`):

```text
docker run --rm -v "$PWD":/repo -w /repo python:3.12-slim bash -c \
  'pip install -q pytest "websockets>=16" && python -m pytest -q -p no:cacheprovider tests/test_runtime_client_example.py'
```
