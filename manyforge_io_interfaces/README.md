# manyforge_io_interfaces

The messages of an I/O bank (`ros_io_bank` adapter family): a device such as
a PLC with up to 64 digital inputs and 64 digital outputs per bank.

- `IoBankState` (device to ROS, periodic): `cycle`, the last applied command
  (`applied_seq`), the rejections (`seq_errors`, `seq_error_expected`,
  `seq_error_received`), `inputs[64]`, the physical `outputs[64]`,
  `refused[64]` (per output: refused by the latest command that wrote it) and
  `device_code[64]` (per output: the device's reason for that refusal, 0 =
  none).
- `IoBankCommand` (ROS to device): `uint16 seq` (+1 per command, wraps) and
  `value[64]` with `mask[64]` (true: set this output to `value`).

Topics: `/<component_id>/io_bank/state` and `/<component_id>/io_bank/command`.
The package depends only on `rosidl_default_generators` and builds alone.
User guide: `docs/authoring/IO_BANKS.md`.
