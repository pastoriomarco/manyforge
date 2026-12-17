# Echo adapter

Build and source the `manyforge_data_interfaces` ROS 2 overlay in the cell's discovery scope. In this directory run
`python3 echo.py --ros-args -r __ns:=/echo`. Import `description.yaml`, select `/echo` as the adapter namespace
and call the atomic operation `echo` with a string input named `text`. Map output `text` to a string key.
The adapter publishes `/echo/description` with transient-local durability and serves `/echo/exchange_data`.

The peer is an in-memory function. Its maximum work is returning one input string of at most 128 characters.
It performs no device I/O and has no independent clock, connection or late replies. It needs no lost-peer timer.
A network adapter must set its own device lost-peer limit from the vendor's maximum reply time under load.
The driver classifies a missing or invalid post-trigger reply as an uncertain effect. It refuses further operations
until the prior device session has been discarded and can no longer deliver replies. A local call has already
finished on return. A real device must verify that the previous operation has ended before resuming.

Run `python3 -m pytest -p no:launch_testing -p no:launch_ros test_conformance.py` to inject connection, timeout
and malformed-reply faults below the driver. To exercise another adapter, implement `conformance.Probe` over
its test device, map its inputs and outputs to distinguishable markers, and call `check_adapter(probe)`.
Use a test peer that can hold recovery until the test releases it. Run the tests under a bounded test runner
so an adapter that never settles a goal fails the run. The test runner's deadline is independent of the Program.

With the ROS overlay sourced, run `python3 -m pytest -p no:launch_testing -p no:launch_ros test_echo_ros.py`
to start an isolated adapter process, check the published description, reject an invalid goal and exercise
successful replies on a new namespace. This checks the ROS transport separately from driver fault injection.
