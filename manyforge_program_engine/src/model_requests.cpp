#include "manyforge_program_engine/model_requests.hpp"

#include <algorithm>
#include <utility>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

[[nodiscard]] const CanonicalValue *Member(const Object &object, const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}

[[nodiscard]] std::string Text(const CanonicalValue *value) {
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

/// The row of `rows` (an array of objects) whose `key` member is `wanted`,
/// or null.
[[nodiscard]] CanonicalValue Row(const CanonicalValue *rows, const std::string_view key,
                                 const std::string_view wanted) {
  if (rows == nullptr || !rows->is_array() || wanted.empty())
    return CanonicalValue(nullptr);
  for (const auto &row : rows->as_array())
    if (row.is_object() && Text(row.find_object_member(key)) == wanted)
      return row;
  return CanonicalValue(nullptr);
}

}  // namespace

ModelRunContext ModelRunContext::FromAppliedSelection(const Object &applied) {
  ModelRunContext context;
  if (const auto *bundle = Member(applied, "retained_bundle_id"); bundle != nullptr)
    context.retained_bundle_id_ = *bundle;
  if (const auto *graph = Member(applied, "graph_revision"); graph != nullptr)
    context.graph_revision_ = *graph;
  if (const auto *assistant = Member(applied, "assistant_projection");
      assistant != nullptr && assistant->is_object())
    context.assistant_ = assistant->as_object();
  const auto *program = Member(applied, "program");
  if (program == nullptr || !program->is_object())
    return context;
  // assistant_program_port.py `_blackboard_declarations`.
  if (const auto *blackboard = program->find_object_member("blackboard");
      blackboard != nullptr && blackboard->is_object()) {
    if (const auto *keys = blackboard->find_object_member("keys"); keys != nullptr && keys->is_array())
      for (const auto &row : keys->as_array())
        if (row.is_object())
          if (const std::string key = Text(row.find_object_member("key")); !key.empty())
            context.declarations_.emplace(key, row);
  }
  // `_validate_program_model_outputs`: the Program's declared scene resources.
  if (const auto *scene = program->find_object_member("scene"); scene != nullptr && scene->is_array())
    for (const auto &row : scene->as_array())
      if (row.is_object())
        if (std::string id = Text(row.find_object_member("scene_resource_id")); !id.empty())
          context.scene_resource_ids_.push_back(std::move(id));
  std::sort(context.scene_resource_ids_.begin(), context.scene_resource_ids_.end());
  context.scene_resource_ids_.erase(
      std::unique(context.scene_resource_ids_.begin(), context.scene_resource_ids_.end()),
      context.scene_resource_ids_.end());
  return context;
}

CanonicalValue ModelRunContext::AssistantContext(const Object &parameters, const bool query) const {
  if (!assistant_.has_value())
    return CanonicalValue(nullptr);
  const Object &projection = *assistant_;
  Object result;
  for (const auto name : {"audit_policy", "projection_digest"})
    if (const auto *member = Member(projection, name); member != nullptr)
      result.emplace_back(name, *member);
  if (query) {
    // `_query_model` (assistant_program_port.py:2065-2079): the endpoint by
    // its alias, the AI model component it names, the template by its id.
    CanonicalValue endpoint = Row(Member(projection, "model_endpoint_aliases"), "model_endpoint_alias",
                                  Text(Member(parameters, "model_endpoint_alias")));
    CanonicalValue ai_model(nullptr);
    if (endpoint.is_object())
      ai_model = Row(Member(projection, "ai_models"), "controllable_component_id",
                     Text(endpoint.find_object_member("external_resource_alias")));
    result.emplace_back("ai_model", std::move(ai_model));
    result.emplace_back("endpoint", std::move(endpoint));
    result.emplace_back("template", Row(Member(projection, "prompt_templates"), "prompt_template_id",
                                        Text(Member(parameters, "prompt_template_id"))));
  }
  return CanonicalValue(std::move(result));
}

Object ModelRunContext::RequestMembers(const std::string_view node_id, const Object &parameters,
                                       const KeyValues &blackboard) const {
  const bool query = node_id == "assistant.query_model";
  Array scene_ids;
  scene_ids.reserve(scene_resource_ids_.size());
  for (const auto &id : scene_resource_ids_)
    scene_ids.emplace_back(id);
  CanonicalValue declaration(nullptr);
  if (query)
    if (const auto found = declarations_.find(Text(Member(parameters, "output_key")));
        found != declarations_.end())
      declaration = found->second;
  Object context{{"assistant", AssistantContext(parameters, query)},
                 {"graph_revision", graph_revision_},
                 {"output_declaration", std::move(declaration)},
                 {"retained_bundle_id", retained_bundle_id_},
                 {"scene_resource_ids", CanonicalValue(std::move(scene_ids))}};
  Object reads;
  for (const auto &[key, value] : blackboard)
    reads.emplace_back(key, value);
  return Object{{"blackboard", CanonicalValue(std::move(reads))},
                {"context", CanonicalValue(std::move(context))},
                {"parameters", CanonicalValue(parameters)}};
}

}  // namespace manyforge::program_engine
