#include <manyforge_core/tcp_selector_codec.hpp>

#include <manyforge_link_schema/schema_json.hpp>

#include <type_traits>
#include <utility>

namespace manyforge::core {
namespace {

namespace sj = link::schema_json;
using content_identity::CanonicalValue;

[[nodiscard]] flatbuffers::Offset<link::TargetReference> WriteTarget(flatbuffers::FlatBufferBuilder& fbb,
                                                                      const ProgramTargetReferenceDTO& target) {
  const auto component = fbb.CreateString(target.component_id.value());
  const auto command_target = fbb.CreateString(target.command_target_id.value());
  return link::CreateTargetReference(fbb, component, command_target);
}

[[nodiscard]] flatbuffers::Offset<link::FrameReference> WriteFrame(flatbuffers::FlatBufferBuilder& fbb,
                                                                    const ProgramFrameReferenceDTO& frame) {
  const auto component = fbb.CreateString(frame.component_id.value());
  const auto frame_id = fbb.CreateString(frame.frame_id.value());
  return link::CreateFrameReference(fbb, component, frame_id);
}

}  // namespace

flatbuffers::Offset<link::TcpEntryReference> WriteTcpEntryReference(flatbuffers::FlatBufferBuilder& fbb,
                                                                     const TcpEntryReferenceDTO& entry) {
  const auto target = WriteTarget(fbb, entry.target);
  const auto frame = WriteFrame(fbb, entry.frame);
  return link::CreateTcpEntryReference(fbb, target, frame);
}

CanonicalValue EncodeTcpEntryReference(const TcpEntryReferenceDTO& entry) {
  static const int kTable = sj::TableIndex("TcpEntryReference");
  flatbuffers::FlatBufferBuilder fbb;
  fbb.Finish(WriteTcpEntryReference(fbb, entry));
  return sj::ToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table*>(flatbuffers::GetRoot<link::TcpEntryReference>(fbb.GetBufferPointer())),
      kTable);
}

CanonicalValue EncodeTcpSelector(const TcpSelectorDTO& selector) {
  // The selector is a union member (`kind` names the form): written as
  // SetTcpPayload's one member `tcp` and taken from there.
  static const int kTable = sj::TableIndex("SetTcpPayload");
  flatbuffers::FlatBufferBuilder fbb;
  const auto [type, value] = std::visit(
      [&](const auto& form) -> std::pair<link::TcpSelector, flatbuffers::Offset<void>> {
        using Form = std::decay_t<decltype(form)>;
        if constexpr (std::is_same_v<Form, CurrentTcpDTO>) {
          return {link::TcpSelector::current, link::CreateCurrentTcp(fbb).Union()};
        } else if constexpr (std::is_same_v<Form, DefaultTcpOfTargetDTO>) {
          const auto target = WriteTarget(fbb, form.target);
          return {link::TcpSelector::default_of_target, link::CreateDefaultTcpOfTarget(fbb, target).Union()};
        } else {
          const auto target = WriteTarget(fbb, form.target);
          const auto frame = WriteFrame(fbb, form.frame);
          return {link::TcpSelector::entry, link::CreateTcpEntrySelector(fbb, target, frame).Union()};
        }
      },
      selector);
  fbb.Finish(link::CreateSetTcpPayload(fbb, type, value));
  const auto payload = sj::ToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table*>(flatbuffers::GetRoot<link::SetTcpPayload>(fbb.GetBufferPointer())),
      kTable);
  return *payload.find_object_member("tcp");
}

}  // namespace manyforge::core
