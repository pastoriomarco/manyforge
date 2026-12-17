# Connecting external devices

Use a **Data exchange device** for an operation with one request and one result, such as a camera inspection. The adapter owns the device protocol. The Program chooses the operation and where to store its result.

## Try a device in Mock

1. Add the component in [the Deployment template](../../components/templates/data_exchange/deployment_component.yaml). Leave its lane on Mock. The template describes an inspection with no inputs and one Boolean output called `ok`.
2. Declare a writable Boolean Blackboard key `cell.accepted`. Add a `data.exchange` node targeting `inspection`, select `echo`, and map `ok` to `cell.accepted`.
3. Apply and run. The scripted answer sets the key to true. To exercise both branches of a condition, append a second result with `ok: false`. Each operation cycles through its own nonempty list.
4. Inspect the exchange in History by component, operation and run. Check the duration, outcome, values and any device error before deciding whether to repeat an operation.

## Connect a ROS adapter

The [example adapter](../../examples/data_exchange_adapter/README.md) echoes text. It has a different contract from the Boolean Mock template. Import [its description](../../examples/data_exchange_adapter/description.yaml) into a device named `camera`. Replace any saved Boolean scripts with results matching the new description, for example `echo: [{outcome: completed, outputs: {text: hello}}]`.

Start the adapter in the cell's ROS discovery scope. Select Real and set the namespace to `/echo`. The host reads the retained description on `/echo/description` and sends goals to `/echo/exchange_data`. Isaac can use a script or a ROS adapter. Apply checks the Program against the imported description and finishes even if the device is absent. The component stays offline until a compatible live description arrives. An offline device blocks Execute for the entire cell, even when the selected Program does not use it. If the descriptions are incompatible, compare the selected adapter with the operations and fields used by the Program.

If the Blocked row reports multiple action status publishers, check for duplicate action servers in the device namespace. Only one server should provide the action.

Use the [node example](DATA_EXCHANGE.md) with a writable string key. A returned string should match the sent text on the real echo adapter. Mock returns the scripted text regardless of input.

## Alarms

A device error with a declared alarm priority raises an occurrence with its own History evidence. The occurrence returns immediately and stays listed until acknowledged. Host failures appear in History only. Peer loss and incompatible descriptions remain active until the component reports compatible readiness or leaves the cell. Acknowledgment alone cannot restore readiness.

## When the result is uncertain

A missing reply after a trigger can mean the device already acted. Inspect the device and the History error before any further action. The adapter must refuse new work until it can establish that the previous operation ended and no old reply can satisfy the next request. Document the device's maximum reply time under load, the lost-peer limit derived from it, and how the adapter resynchronizes. Exercise those cases with the example conformance checks.

See the [description reference](DEVICE_DESCRIPTION.md) for field and error declarations.
