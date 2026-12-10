#include <manyforge_core/tcp_selector_codec.hpp>

#include <string>
#include <type_traits>

namespace manyforge::core {

using content_identity::CanonicalValue;

CanonicalValue EncodeTcpEntryReference(const TcpEntryReferenceDTO& entry) {
  return CanonicalValue(CanonicalValue::Object{
      {"target", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue(entry.target.component_id.value())},
          {"command_target_id", CanonicalValue(entry.target.command_target_id.value())}})},
      {"frame", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue(entry.frame.component_id.value())},
          {"frame_id", CanonicalValue(entry.frame.frame_id.value())}})}});
}

CanonicalValue EncodeTcpSelector(const TcpSelectorDTO& selector) {
  const auto target_value = [](const ProgramTargetReferenceDTO& target) {
    return CanonicalValue(CanonicalValue::Object{
        {"component_id", CanonicalValue(target.component_id.value())},
        {"command_target_id", CanonicalValue(target.command_target_id.value())}});
  };
  return std::visit(
      [&](const auto& form) {
        using Form = std::decay_t<decltype(form)>;
        if constexpr (std::is_same_v<Form, CurrentTcpDTO>) {
          return CanonicalValue(CanonicalValue::Object{{"kind", CanonicalValue("current")}});
        } else if constexpr (std::is_same_v<Form, DefaultTcpOfTargetDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("default_of_target")}, {"target", target_value(form.target)}});
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("entry")},
              {"target", target_value(form.target)},
              {"frame", CanonicalValue(CanonicalValue::Object{
                  {"component_id", CanonicalValue(form.frame.component_id.value())},
                  {"frame_id", CanonicalValue(form.frame.frame_id.value())}})}});
        }
      }, selector);
}

}  // namespace manyforge::core
