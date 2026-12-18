# Client contract

External operator clients (a custom HMI, a script, an integration) rely on
two surfaces. Both are published as machine-readable files that are committed
to the repository and generated from the code:

| Surface | File | Version carried in |
|---|---|---|
| The operator routes: every Composer route tagged `headless-runtime-client` | [`client_contract/operator_openapi.json`](client_contract/operator_openapi.json) (OpenAPI 3.1) | `info.version` (`manyforge.operator_api.vN`) |
| The `/ws/control` messages | [`client_contract/control_protocol.schema.json`](client_contract/control_protocol.schema.json) (JSON Schema, `ClientMessage` and `ServerMessage`) | `x-manyforge-schema-version` (`manyforge.execution_control.vN`) |

Generate your client's bindings from these files. ManyForge does not ship a
client SDK package. A running Composer serves the same OpenAPI document at
`/openapi.json`, together with every other route; the committed file holds
only the operator routes. Paths are not versioned: the schema version carries
the contract. The [Control WebSocket](CONTROL_WEBSOCKET.md) page describes the
session behavior (heartbeat, limits, sequences) the schema cannot express.

## Compatibility rule

- **Within one schema version, changes are additive.** A new route, a new
  optional request field, a new response field, a new optional query
  parameter and a new `/ws/control` message that clients may ignore are
  additive.
- **A breaking change needs a new schema version.** A client sends requests
  and receives responses (every server message of `/ws/control` is a
  response), so a change is judged by who produces the value:
  - removing or renaming a route, an operation, an `operationId`, a parameter,
    a field, a `/ws/control` message the server sends or one the client sends;
  - changing a type or format;
  - making a request stricter: a required field (or a new required one, parameter
    or body), an enum or constant added, a tighter bound or pattern, a closed
    object (`additionalProperties: false`), added `allOf` restrictions;
  - making a response looser: a field that became optional, an enum or
    constant removed or a type widened, a new enum value, a new message
    variant, a new status code (other than 422), a new media type.
  A changed validation keyword the checker cannot judge is reported and needs
  a person to decide (and a version bump if it breaks clients).
- **A breaking change also needs a CHANGELOG entry**: a new bullet under an
  "API changes" heading in the same change.
- There are no compatibility shims: after a version bump the old shape is gone.

The route-and-schema reference pages ([Composer REST API](REST_API.md),
[Headless REST API](HEADLESS_REST_API.md)) and these files are all generated;
none is edited by hand.

## How it is enforced

- `python3 scripts/regen.py --update` regenerates the two files (also
  `python3 scripts/regen-public-contracts.py client-contract`). The check
  `--check` fails when a committed file is stale, so the files always match
  the code.
- `python3 scripts/ci/check-client-contract-compat.py --base <git ref>`
  compares the committed files with the same files at the base revision and
  fails on a breaking change unless that file's schema version moved to a later
  version (`...vN` to `...vM`, M greater than N) and `CHANGELOG.md` gained a new
  bullet under an "API changes" heading. An unknown base revision is an
  error. Pull-request CI runs it as its own step against the target branch,
  also when an earlier freshness step failed.

To make a deliberate breaking change: change the code, raise
`OPERATOR_API_SCHEMA_VERSION` or `CONTROL_PROTOCOL_VERSION`
(`manyforge_headless_api/control_protocol.py`), regenerate, and add the
CHANGELOG entry.
