# data.exchange

This Program node requests one operation on one [external device](CONNECTING_EXTERNAL_DEVICES.md). Use a stop point (`stop_here`). The operation supplies its Stop behavior.

```yaml
node_id: data.exchange
instance_id: read_echo
parameters:
  target: camera
  operation: echo
  inputs: {text: hello}
  outputs: {text: cell.reply}
children: []
```

`target` is the Deployment component id. `operation` is a name in its imported description. Supply each required input exactly once as a literal or a readable Blackboard key of the declared type. Supply an omittable input at most once. Leaving it unbound sends no entry for that field. Unknown inputs are refused. To read `cell.request` instead of sending the literal above, set `parameters.inputs` to `{}` and add this sibling of `parameters`.

```yaml
value_sources:
  inputs.text: {kind: blackboard_key, reference: cell.request}
```

`outputs` maps result fields to distinct, declared, writable Blackboard keys of the matching types. Map only fields you need. At node completion all mapped changes take effect together, including changes to persistent keys. If an omittable mapped field is absent, its key is cleared. A failed exchange publishes no output changes. A late reply after run end belongs to History and cannot write into another run.

One exchange can be in flight per component. Stop before dispatch prevents the request. After dispatch, Stop requests cancellation for a cancellable operation. The device may still complete. For an atomic operation the host waits for the real result without sending a cancel. The Stop display identifies the device and operation while waiting. The node has no timeout or automatic retry.

Cancellation in response to a ManyForge Stop interrupts the node. If the device cancels independently, the node fails with `data_exchange_failed` and reason `data_exchange_cancelled`.
