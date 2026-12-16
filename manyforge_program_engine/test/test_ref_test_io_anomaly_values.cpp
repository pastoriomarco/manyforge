// The value store's system-owned I/O anomaly keys: the host's F7
// `io_anomaly` counters are written under the keys the Program declares,
// each only when it changed.

#include "value_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

std::unique_ptr<ValueStore> AnomalyStore() {
  std::vector<KeyDeclaration> keys;
  for (const auto &name : kIoAnomalyCounters)
    keys.push_back(Key(IoAnomalyKey("plc_io", name), "int64", KeyAccess::kRead));
  return OpenStore(Program(std::move(keys)));
}

TEST(IoAnomalyValues, TheCountersAreWrittenUnderTheDeclaredKeys) {
  auto store = AnomalyStore();
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteIoAnomaly("plc_io", 1, 2, 3, declared)));
  EXPECT_TRUE(declared);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(IoAnomalyKey("plc_io", "output_overwritten"))), Int(1));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(IoAnomalyKey("plc_io", "wrong_io_seq_number"))), Int(2));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(IoAnomalyKey("plc_io", "output_externally_set"))), Int(3));
}

TEST(IoAnomalyValues, AResetZeroesTheCounters) {
  auto store = AnomalyStore();
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteIoAnomaly("plc_io", 1, 2, 3, declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteIoAnomaly("plc_io", 0, 0, 0, declared)));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(IoAnomalyKey("plc_io", "wrong_io_seq_number"))), Int(0));
}

TEST(IoAnomalyValues, ADeviceTheProgramDeclaresNoKeyForIsIgnored) {
  auto store = AnomalyStore();
  bool declared = true;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteIoAnomaly("other_io", 1, 1, 1, declared)));
  EXPECT_FALSE(declared);
}

TEST(IoAnomalyValues, TheKeyNamesParseToTheirDevice) {
  EXPECT_EQ(IoAnomalyKeyComponent("io_anomaly.plc_io.output_overwritten"), std::optional<std::string_view>("plc_io"));
  EXPECT_FALSE(IoAnomalyKeyComponent("io_anomaly.plc_io.last_output").has_value());
  EXPECT_EQ(IoAnomalyKeyComponent("io_anomaly.a.b.output_overwritten"), std::optional<std::string_view>("a.b"));
  EXPECT_FALSE(IoAnomalyKeyComponent("io_anomaly.plc_io.other").has_value());
  EXPECT_FALSE(IoAnomalyKeyComponent("interrupt_state.plc_io.output_overwritten").has_value());
  EXPECT_FALSE(IoAnomalyKeyComponent("io_anomaly.output_overwritten").has_value());
}

}  // namespace
}  // namespace manyforge::program_engine::test
