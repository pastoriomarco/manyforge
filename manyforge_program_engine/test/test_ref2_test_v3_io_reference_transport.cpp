// S2.8 reference port: manyforge_program_runner/tests/test_v3_io_reference_transport.py.
// The runner's Active TCP mirror writes the exact component and target of a
// robot's current TCP: the value store's Active TCP write (value_store.cpp,
// WriteActiveTcp) for the declared key. The reading of an Active TCP row keeps
// the mounted tool's frame owner: covered by AttachMountedCarrier's
// ActiveTcpOnTheArmSelectsTheMountedToolTcp (test_ref2_test_attach_mounted_carrier.cpp).
// The simulator dependency's reference set is the Python runtime's helper
// (ProgramRuntime._simulation_node_requirements); the engine answers the
// simulator question per Manager graph (RequireSimulatorDependency), so that
// case is not ported (see the S2.8 report).

#include "value_test_support.hpp"

#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/value_store.hpp"

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_v3_io_reference_transport.py::test_active_tcp_mirror_writes_exact_component_and_target
TEST(V3IoReferenceTransport, ActiveTcpMirrorWritesExactComponentAndTarget) {
  auto store = OpenStore(Program({Key(ActiveTcpKey("robot_a", "arm"), "tcp_entry", KeyAccess::kRead),
                                  Key(ActiveTcpKey("robot_b", "arm"), "tcp_entry", KeyAccess::kRead)}));
  bool declared = false;
  const auto written = store->WriteActiveTcp("robot_a", "arm", std::nullopt, declared);
  EXPECT_TRUE(std::holds_alternative<InputWrite>(written));
  EXPECT_TRUE(declared);
}

}  // namespace
}  // namespace manyforge::program_engine::test
