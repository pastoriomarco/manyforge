#include "manyforge_program_engine/model_requests.hpp"
#include "manyforge_program_engine/applied_reads.hpp"
#include "link_arena.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <utility>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;
namespace lk = link;

using link::schema_json::FindMember;
[[nodiscard]] const Object *ObjectMember(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
}

/// The row of `rows` (a member array of objects) whose `key` member is
/// `wanted`, or null.
[[nodiscard]] const Object *Row(const Object &object, const std::string_view rows_name, const std::string_view key,
                                const std::string_view wanted) {
  const CanonicalValue *rows = FindMember(object, rows_name);
  if (rows == nullptr || !rows->is_array() || wanted.empty())
    return nullptr;
  for (const auto &row : rows->as_array())
    if (row.is_object())
      if (const CanonicalValue *id = row.find_object_member(key); id != nullptr && id->is_string() &&
                                                                  id->as_string() == wanted)
        return &row.as_object();
  return nullptr;
}

/// The views of one request, made in the arena with every text copied in:
/// the retained projection's rows (an open document, checked at Apply:
/// program_contract `verify_query_model_templates`) read at this edge.
struct Views {
  link_input::Arena &arena;

  [[nodiscard]] std::string_view Text(const Object &object, const std::string_view name) {
    const CanonicalValue *value = FindMember(object, name);
    return value != nullptr && value->is_string() ? arena.Copy(value->as_string()) : std::string_view();
  }
  [[nodiscard]] std::optional<std::string_view> OptionalText(const Object &object, const std::string_view name) {
    const CanonicalValue *value = FindMember(object, name);
    if (value == nullptr || !value->is_string())
      return std::nullopt;
    return arena.Copy(value->as_string());
  }
  [[nodiscard]] std::optional<double> Number(const Object &object, const std::string_view name) {
    const CanonicalValue *value = FindMember(object, name);
    return value != nullptr && value->is_number() ? std::optional<double>(value->as_number()) : std::nullopt;
  }
  [[nodiscard]] bool Bool(const Object &object, const std::string_view name) {
    const CanonicalValue *value = FindMember(object, name);
    return value != nullptr && value->is_bool() && value->as_bool();
  }
  /// An enum member by its schema name (`names` strips a prefix such as
  /// TemplateVariableType's `type_`).
  template <class E, std::size_t N>
  [[nodiscard]] std::optional<E> Enum(const CanonicalValue *value, const E (&values)[N],
                                      const char *(*name_of)(E), const std::string_view prefix = {}) {
    if (value == nullptr || !value->is_string())
      return std::nullopt;
    for (const E candidate : values) {
      std::string_view name = name_of(candidate);
      if (name.starts_with(prefix))
        name.remove_prefix(prefix.size());
      if (name == value->as_string())
        return candidate;
    }
    return std::nullopt;
  }

  /// Open data (common.fbs Value).
  void Fill(lk::ValueIn &out, const CanonicalValue &value) {
    if (value.is_bool()) {
      out.kind = lk::ValueKind::Bool;
      out.boolean = value.as_bool();
    } else if (value.is_number()) {
      out.kind = lk::ValueKind::Number;
      out.number = value.as_number();
    } else if (value.is_string()) {
      out.kind = lk::ValueKind::Text;
      out.text = arena.Copy(value.as_string());
    } else if (value.is_array()) {
      out.kind = lk::ValueKind::Array;
      const auto &items = value.as_array();
      auto *values = arena.Make<lk::ValueIn>(items.size());
      for (std::size_t i = 0U; i < items.size(); ++i)
        Fill(values[i], items[i]);
      out.items = {values, items.size()};
    } else if (value.is_object()) {
      out.kind = lk::ValueKind::Object;
      out.members = Members(value.as_object());
    } else {
      out.kind = lk::ValueKind::Null;
    }
  }
  [[nodiscard]] const lk::ValueIn *ValueOf(const CanonicalValue &value) {
    auto *out = arena.Make<lk::ValueIn>(1U);
    Fill(*out, value);
    return out;
  }
  template <class Rows>
  [[nodiscard]] lk::Seq<lk::MemberIn> MembersOf(const Rows &rows, const std::size_t count) {
    auto *members = arena.Make<lk::MemberIn>(count);
    auto *values = arena.Make<lk::ValueIn>(count);
    std::size_t i = 0U;
    for (const auto &[name, value] : rows) {
      members[i].name = arena.Copy(name);
      Fill(values[i], value);
      members[i].value = &values[i];
      ++i;
    }
    return {members, count};
  }
  [[nodiscard]] lk::Seq<lk::MemberIn> Members(const Object &object) { return MembersOf(object, object.size()); }

  [[nodiscard]] const lk::AssistantAuditPolicyIn *AuditPolicy(const Object &projection) {
    const Object *policy = ObjectMember(projection, "audit_policy");
    if (policy == nullptr)
      return nullptr;
    auto *out = arena.Make<lk::AssistantAuditPolicyIn>(1U);
    out->redact_argument_values = Bool(*policy, "redact_argument_values");
    out->store_full_prompts = Bool(*policy, "store_full_prompts");
    out->store_full_responses = Bool(*policy, "store_full_responses");
    return out;
  }
  [[nodiscard]] const lk::AssistantAiModelIn *AiModel(const Object *row) {
    if (row == nullptr)
      return nullptr;
    auto *out = arena.Make<lk::AssistantAiModelIn>(1U);
    out->api_key_env = OptionalText(*row, "api_key_env");
    out->base_url = Text(*row, "base_url");
    out->controllable_component_id = Text(*row, "controllable_component_id");
    out->model = Text(*row, "model");
    return out;
  }
  [[nodiscard]] const lk::ModelRequestContractIn *Contract(const Object *row) {
    auto *out = arena.Make<lk::ModelRequestContractIn>(1U);
    if (row == nullptr)
      return out;
    out->default_timeout_s = Number(*row, "default_timeout_s").value_or(0.0);
    out->max_output_tokens = static_cast<std::uint64_t>(Number(*row, "max_output_tokens").value_or(0.0));
    if (const CanonicalValue *transports = FindMember(*row, "supported_image_transports");
        transports != nullptr && transports->is_array()) {
      const auto &items = transports->as_array();
      auto *values = arena.Make<lk::ImageTransport>(items.size());
      std::size_t count = 0U;
      for (const auto &item : items)
        if (auto transport = Enum(&item, lk::EnumValuesImageTransport(), lk::EnumNameImageTransport))
          values[count++] = *transport;
      out->supported_image_transports = {values, count};
    }
    out->supports_image_input = Bool(*row, "supports_image_input");
    out->supports_json_object = Bool(*row, "supports_json_object");
    out->supports_response_tools = Bool(*row, "supports_response_tools");
    out->tool_call_family = Enum(FindMember(*row, "tool_call_family"), lk::EnumValuesToolCallFamily(),
                                 lk::EnumNameToolCallFamily)
                                .value_or(lk::ToolCallFamily::openai_chat_tools);
    out->reasoning = Enum(FindMember(*row, "reasoning"), lk::EnumValuesReasoningSwitch(), lk::EnumNameReasoningSwitch);
    if (const Object *sampling = ObjectMember(*row, "sampling")) {
      auto *in = arena.Make<lk::ModelSamplingIn>(1U);
      in->temperature = Number(*sampling, "temperature");
      if (const auto top_k = Number(*sampling, "top_k"))
        in->top_k = static_cast<std::uint64_t>(*top_k);
      in->top_p = Number(*sampling, "top_p");
      out->sampling = in;
    }
    return out;
  }
  [[nodiscard]] const lk::AssistantModelEndpointIn *Endpoint(const Object *row) {
    if (row == nullptr)
      return nullptr;
    auto *out = arena.Make<lk::AssistantModelEndpointIn>(1U);
    out->external_resource_alias = Text(*row, "external_resource_alias");
    out->model_endpoint_alias = Text(*row, "model_endpoint_alias");
    out->model_id = Text(*row, "model_id");
    out->request_contract = Contract(ObjectMember(*row, "request_contract"));
    return out;
  }
  [[nodiscard]] const lk::AssistantPromptTemplateIn *Template(const Object *row) {
    if (row == nullptr)
      return nullptr;
    auto *out = arena.Make<lk::AssistantPromptTemplateIn>(1U);
    out->content_digest = Text(*row, "content_digest");
    out->prompt_template_id = Text(*row, "prompt_template_id");
    if (const Object *contract = ObjectMember(*row, "response_contract")) {
      const CanonicalValue *mode = FindMember(*contract, "response_mode");
      if (mode != nullptr && mode->is_string() && mode->as_string() == "tool_call") {
        auto *tool = arena.Make<lk::ToolCallResponseIn>(1U);
        tool->tool_description = Text(*contract, "tool_description");
        tool->tool_name = Text(*contract, "tool_name");
        out->response_contract = {lk::PromptResponseContract::tool_call, tool};
      } else {
        out->response_contract = {lk::PromptResponseContract::json_object, arena.Make<lk::JsonObjectResponseIn>(1U)};
      }
    }
    out->template_text = Text(*row, "template_text");
    if (const Object *variables = ObjectMember(*row, "variables")) {
      auto *rows = arena.Make<lk::TemplateVariableDeclarationIn>(variables->size());
      std::size_t count = 0U;
      for (const auto &[key, type] : *variables)
        if (auto value = Enum(&type, lk::EnumValuesTemplateVariableType(), lk::EnumNameTemplateVariableType, "type_"))
          rows[count++] = lk::TemplateVariableDeclarationIn{arena.Copy(key), *value, {}};
      out->variables = {rows, count};
    }
    out->version = Text(*row, "version");
    return out;
  }
  [[nodiscard]] std::optional<std::string_view> Identity(const std::optional<std::string> &text) {
    if (!text.has_value())
      return std::nullopt;
    return arena.Copy(*text);
  }
  [[nodiscard]] lk::Seq<std::string_view> Texts(const std::vector<std::string> &texts) {
    auto *out = arena.Make<std::string_view>(texts.size());
    for (std::size_t i = 0U; i < texts.size(); ++i)
      out[i] = arena.Copy(texts[i]);
    return {out, texts.size()};
  }
};

}  // namespace

ModelRunContext ModelRunContext::FromAppliedSelection(const AppliedProgram &applied) {
  namespace sj = link::schema_json;
  ModelRunContext context;
  if (const link::AppliedSelection *selection = applied.selection()) {
    context.retained_bundle_id_ = selection->retained_bundle_id()->str();
    context.graph_revision_ = selection->graph_revision()->str();
    // The assistant projection is an open document (a schema `Value`): read
    // by its own rules at this edge.
    if (const link::Value *assistant = selection->assistant_projection()) {
      static const int value_index = sj::TableIndex("Value");
      CanonicalValue projection =
          sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(assistant), value_index);
      if (projection.is_object())
        context.assistant_ = projection.as_object();
    }
  }
  const link::ProgramDocument *program = applied.program();
  if (program == nullptr)
    return context;
  // assistant_program_port.py `_blackboard_declarations`: each key's row as
  // the request's `output_declaration` (the model request's JSON edge).
  if (const link::ProgramBlackboard *blackboard = program->blackboard()) {
    static const int key_index = sj::TableIndex("ProgramBlackboardKey");
    for (const link::ProgramBlackboardKey *row : *blackboard->keys())
      if (row->key()->size() != 0U)
        context.declarations_.emplace(
            row->key()->str(), sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(row), key_index));
  }
  // `_validate_program_model_outputs`: the Program's declared scene resources.
  if (const auto *scene = program->scene())
    for (const link::ProgramSceneResource *row : *scene)
      if (row->scene_resource_id()->size() != 0U)
        context.scene_resource_ids_.push_back(row->scene_resource_id()->str());
  std::sort(context.scene_resource_ids_.begin(), context.scene_resource_ids_.end());
  context.scene_resource_ids_.erase(
      std::unique(context.scene_resource_ids_.begin(), context.scene_resource_ids_.end()),
      context.scene_resource_ids_.end());
  return context;
}

link::UnionIn<link::L3Request> ModelRunContext::Request(link_input::Arena &arena,
                                                        const link::params::Parameters &parameters,
                                                        const KeyValues &blackboard) const {
  Views views{arena};
  // The parameters as the receiver reads them (Program content whose shape
  // is the catalog's: the resolved values, the build's defaults included).
  const CanonicalValue json = link::params::ToCanonicalValue(parameters);
  const lk::Seq<lk::MemberIn> parameter_members =
      json.is_object() ? views.Members(json.as_object()) : lk::Seq<lk::MemberIn>{};
  const lk::Seq<lk::MemberIn> reads = views.MembersOf(blackboard, blackboard.size());
  if (const auto *query = std::get_if<link::params::AssistantQueryModelParameters>(&parameters)) {
    // `_query_model` (assistant_program_port.py:2065-2079): the endpoint by
    // its alias, the AI model component it names, the template by its id.
    auto *context = arena.Make<lk::ModelQueryContextIn>(1U);
    if (assistant_.has_value()) {
      const Object &projection = *assistant_;
      auto *assistant = arena.Make<lk::ModelQueryAssistantContextIn>(1U);
      assistant->audit_policy = views.AuditPolicy(projection);
      assistant->projection_digest = views.OptionalText(projection, "projection_digest");
      const Object *endpoint = Row(projection, "model_endpoint_aliases", "model_endpoint_alias",
                                   query->model_endpoint_alias.value_or(std::string()));
      assistant->endpoint = views.Endpoint(endpoint);
      if (endpoint != nullptr)
        if (const CanonicalValue *alias = FindMember(*endpoint, "external_resource_alias");
            alias != nullptr && alias->is_string())
          assistant->ai_model =
              views.AiModel(Row(projection, "ai_models", "controllable_component_id", alias->as_string()));
      assistant->template_ = views.Template(
          Row(projection, "prompt_templates", "prompt_template_id", query->prompt_template_id.value_or(std::string())));
      context->assistant = assistant;
    }
    context->graph_revision = views.Identity(graph_revision_);
    if (query->output_key.has_value())
      if (const auto found = declarations_.find(*query->output_key); found != declarations_.end())
        context->output_declaration = views.ValueOf(found->second);
    context->retained_bundle_id = views.Identity(retained_bundle_id_);
    context->scene_resource_ids = views.Texts(scene_resource_ids_);
    auto *command = arena.Make<lk::ModelAssistantQueryModelCommandIn>(1U);
    *command = lk::ModelAssistantQueryModelCommandIn{reads, context, parameter_members, {}};
    return {lk::L3Request::model_assistant_query_model, command};
  }
  // The selection nodes: the projection's audit members only, no output
  // declaration.
  auto *context = arena.Make<lk::ModelNodeContextIn>(1U);
  if (assistant_.has_value()) {
    auto *assistant = arena.Make<lk::ModelAssistantContextIn>(1U);
    assistant->audit_policy = views.AuditPolicy(*assistant_);
    assistant->projection_digest = views.OptionalText(*assistant_, "projection_digest");
    context->assistant = assistant;
  }
  context->graph_revision = views.Identity(graph_revision_);
  context->retained_bundle_id = views.Identity(retained_bundle_id_);
  context->scene_resource_ids = views.Texts(scene_resource_ids_);
  if (std::holds_alternative<link::params::AssistantBuildSceneSelectionParameters>(parameters)) {
    auto *command = arena.Make<lk::ModelAssistantBuildSceneSelectionCommandIn>(1U);
    *command = lk::ModelAssistantBuildSceneSelectionCommandIn{reads, context, parameter_members, {}};
    return {lk::L3Request::model_assistant_build_scene_selection, command};
  }
  auto *command = arena.Make<lk::ModelAssistantValidateSceneSelectionCommandIn>(1U);
  *command = lk::ModelAssistantValidateSceneSelectionCommandIn{reads, context, parameter_members, {}};
  return {lk::L3Request::model_assistant_validate_scene_selection, command};
}

}  // namespace manyforge::program_engine
