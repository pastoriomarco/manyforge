# Device description reference

Import a YAML or JSON object matching [the schema](../../manyforge_data_interfaces/schema/device_description.schema.json). The [text echo description](../../examples/data_exchange_adapter/description.yaml) is a complete example.

| Member | Contract |
| --- | --- |
| `interface` | `manyforge.data_exchange.v1` |
| `device` | Vendor, model and adapter release in `vendor`, `model`, `adapter_version` |
| `operations` | Each entry has a unique `name`, a `stop` class of `atomic` or `cancellable`, and arrays `inputs`, `outputs`, `errors`. Use empty arrays for unused sections. |

A field has a unique `key` within its list and a `type` of `bool`, `int64`, `float64`, `string` or `stored_pose`. Reserve `outcome`, `error` and `phase` for the protocol. Set `presence` explicitly. Use `required` for values always supplied and `omittable` for fields that can be absent. Import and Apply reject `nullable`. The ROS message and Blackboard have no null value.

An input name must be one source-path segment. Start with a lowercase ASCII letter and use lowercase ASCII letters, digits, underscores or hyphens after it. Output names are result members. Their destination keys follow the Blackboard rules independently.

Bound strings by `max_length` in characters or enumerate their permitted `values`. A string field travels as a Program value text, at most 16 KiB: Apply rejects a Program that uses an operation with a string field whose `max_length` exceeds 4096 characters (four bytes are counted per character) or whose longest permitted value exceeds 16384 bytes. Numeric fields may specify `min` and `max`. For every `int64` output you map to the Blackboard, declare both `min` and `max` within −9007199254740991 through 9007199254740991. Apply rejects mappings outside this exact range. Unmapped results retain the full signed 64-bit range on the device and in History.

Each error declares a `code`, its permitted `reasons`, an `outcome` and an `alarm` priority (`low`, `medium`, `high`, `critical`). Optional `details` use the field declarations above. Distinguish an operation known not to have happened (`not_performed`) from an uncertain effect (`effect_unknown`). Report `cancelled` only for confirmed cancellation of a cancellable operation. A successful reply uses `completed` and contains the declared outputs.

For a scripted peer, give every operation a nonempty result list under `mock_results`. Each item carries `outcome` and either `outputs` or an `error` object with the declared code, reason and applicable details. The peer must meet the same field and error contract as the device.
