// OD-499 (62) B4: a `tcp_entry` key sourced into `motion.set_tcp.tcp` (a
// TcpSelector) converts typed to the selector's `kind: entry` arm. It was
// refused "tcp.kind ... is required" (the value has no tag); 0.4.1 copied the
// entry.

#include "link_frame_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

#include <manyforge_deployment/program_value_path.hpp>

#include <gtest/gtest.h>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

const std::string kKey = "tool_tcp";

CanonicalValue Target(const char *component, const char *target) {
  return CanonicalValue(Object{{"component_id", Text(component)}, {"command_target_id", Text(target)}});
}
CanonicalValue Entry() {
  return CanonicalValue(Object{{"target", Target("tool", "gripper")},
                               {"frame", CanonicalValue(Object{{"component_id", Text("tool")}, {"frame_id", Text("tcp")}})}});
}

AttemptInputRequest SetTcpFromKey() {
  AttemptInputRequest request;
  request.kind = *params::KindOf("motion.set_tcp");
  request.node_instance_id = "choose_tcp";
  if (const auto problem = params::FromCanonicalValue(
          request.kind, CanonicalValue(Object{{"target", Target("robot", "arm")}}), request.parameters))
    ADD_FAILURE() << "parameters refused at `" << problem->member << "`";
  const auto segments = deployment::parse_value_path("tcp");
  SourcedParameter source;
  source.path = "tcp";
  source.target = *CompileValuePath(request.kind, segments);
  source.parameter = *ParameterIndex(request.kind, "tcp");
  source.kind = SourceKind::kBlackboardKey;
  source.reference = kKey;
  source.value_type = link::ProgramValueType::tcp_entry;
  request.value_sources.push_back(std::move(source));
  return request;
}

TEST(Od499B4, ATcpEntryKeyIntoSetTcpIsTheEntrySelector) {
  auto store = OpenStore(Program({Key(kKey, "tcp_entry", KeyAccess::kReadWrite)}));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput(kKey, Entry(), OperatorOrigin())));
  const auto resolved = ResolveAttemptInputs(*store, CatalogParameterRules::Build(), SetTcpFromKey());
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved))
      << std::get<NodeFailure>(resolved).code() << ": " << std::get<NodeFailure>(resolved).message();
  Object expected = Entry().as_object();
  expected.emplace_back("kind", Text("entry"));
  EXPECT_EQ(Member(params::ToCanonicalValue(std::get<AttemptInputs>(resolved).parameters).as_object(), "tcp"),
            CanonicalValue(std::move(expected)));
}

}  // namespace
}  // namespace manyforge::program_engine::test
