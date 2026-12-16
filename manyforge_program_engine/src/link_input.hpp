#pragma once

// The input views of the generated link encoders (manyforge_link_schema
// encoder.hpp: `<Table>In` over the caller's storage), built from the
// engine's state and its CanonicalValue members: shared by P2's encoder
// (status_stream.cpp) and P1's answers (program_command_port.cpp).

#include "link_arena.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"

#include "manyforge_link_schema/p2_encode.generated.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace manyforge::program_engine::link_input {

using Object = CanonicalValue::Object;

[[nodiscard]] inline const CanonicalValue *Find(const Object *object, const std::string_view name) noexcept {
  if (object == nullptr)
    return nullptr;
  for (const auto &[key, value] : *object)
    if (key == name)
      return &value;
  return nullptr;
}
[[nodiscard]] inline const CanonicalValue *Find(const Object &object, const std::string_view name) noexcept {
  return Find(&object, name);
}
[[nodiscard]] inline const Object *ObjectOf(const CanonicalValue *value) noexcept {
  return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
}
[[nodiscard]] inline std::string_view TextOr(const Object *object, const std::string_view name) noexcept {
  const CanonicalValue *value = Find(object, name);
  return value != nullptr && value->is_string() ? std::string_view(value->as_string()) : std::string_view();
}
[[nodiscard]] inline std::optional<std::uint64_t> CountOf(const CanonicalValue *value) noexcept {
  if (value == nullptr || !value->is_number())
    return std::nullopt;
  const double number = value->as_number();
  if (!std::isfinite(number) || number < 0.0 || std::floor(number) != number ||
      number >= 18446744073709551616.0)
    return std::nullopt;
  return static_cast<std::uint64_t>(number);
}

/// One message's input views. `unmapped`: a value of today's JSON the
/// schema has no form for (a text that names no enum value, a wrong JSON
/// kind): the message is refused, typed, never sent altered.
struct Build {
  explicit Build(Arena &storage) : arena(storage) {}
  Arena &arena;
  bool unmapped{false};

  /// The enum value whose name is `text` (flatc's EnumNames<E>(), a
  /// trailing `_` of a C++ keyword's escape left out).
  template <class E>
  [[nodiscard]] E Enum(const std::string_view text, const char *const *names) {
    for (std::size_t i = 0U; names[i] != nullptr; ++i) {
      std::string_view name(names[i]);
      if (name.size() > 1U && name.back() == '_')
        name.remove_suffix(1U);
      if (name == text)
        return static_cast<E>(i);
    }
    unmapped = true;
    return E{};
  }
  template <class E>
  [[nodiscard]] std::optional<E> NullableEnum(const CanonicalValue *value, const char *const *names) {
    if (value == nullptr || value->is_null())
      return std::nullopt;
    return Enum<E>(Text(value), names);
  }
  [[nodiscard]] std::string_view Text(const CanonicalValue *value) {
    if (value != nullptr && value->is_string())
      return value->as_string();
    unmapped = true;
    return {};
  }
  [[nodiscard]] std::optional<std::string_view> Nullable(const CanonicalValue *value) {
    if (value == nullptr || value->is_null())
      return std::nullopt;
    return Text(value);
  }
  [[nodiscard]] std::uint64_t Count(const CanonicalValue *value) {
    if (const auto count = CountOf(value))
      return *count;
    unmapped = true;
    return 0U;
  }
  [[nodiscard]] std::optional<std::uint64_t> NullableCount(const CanonicalValue *value) {
    if (value == nullptr || value->is_null())
      return std::nullopt;
    return Count(value);
  }
  [[nodiscard]] bool Flag(const CanonicalValue *value) {
    if (value != nullptr && value->is_bool())
      return value->as_bool();
    unmapped = true;
    return false;
  }
  /// A nonnegative int64 in today's form (a number, or decimal text above
  /// 2^53: content_identity::nonnegative_int64_value).
  [[nodiscard]] std::uint64_t Wide(const CanonicalValue *value) {
    if (value != nullptr && value->is_string()) {
      const std::string &text = value->as_string();
      std::uint64_t parsed = 0U;
      const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
      if (error == std::errc() && end == text.data() + text.size() && !text.empty())
        return parsed;
      unmapped = true;
      return 0U;
    }
    return Count(value);
  }
  [[nodiscard]] link::Seq<std::string_view> Texts(const CanonicalValue *value) {
    if (value == nullptr || !value->is_array()) {
      unmapped = true;
      return {};
    }
    const auto &items = value->as_array();
    auto *out = arena.Make<std::string_view>(items.size());
    for (std::size_t i = 0U; i < items.size(); ++i)
      out[i] = Text(&items[i]);
    return {out, items.size()};
  }
  void Fill(link::ValueIn &out, const CanonicalValue &value) {
    if (value.is_bool()) {
      out.kind = link::ValueKind::Bool;
      out.boolean = value.as_bool();
    } else if (value.is_number()) {
      out.kind = link::ValueKind::Number;
      out.number = value.as_number();
    } else if (value.is_string()) {
      out.kind = link::ValueKind::Text;
      out.text = value.as_string();
    } else if (value.is_array()) {
      out.kind = link::ValueKind::Array;
      const auto &items = value.as_array();
      auto *values = arena.Make<link::ValueIn>(items.size());
      for (std::size_t i = 0U; i < items.size(); ++i)
        Fill(values[i], items[i]);
      out.items = {values, items.size()};
    } else if (value.is_object()) {
      out.kind = link::ValueKind::Object;
      out.members = Members(value.as_object());
    } else {
      out.kind = link::ValueKind::Null;
    }
  }
  [[nodiscard]] const link::ValueIn *Value(const CanonicalValue &value) {
    auto *out = arena.Make<link::ValueIn>(1U);
    Fill(*out, value);
    return out;
  }
  [[nodiscard]] link::Seq<link::MemberIn> Members(const Object &object) {
    auto *members = arena.Make<link::MemberIn>(object.size());
    for (std::size_t i = 0U; i < object.size(); ++i) {
      members[i].name = object[i].first;
      members[i].value = Value(object[i].second);
    }
    return {members, object.size()};
  }
  /// A `json_map` member that is null or an object.
  [[nodiscard]] std::optional<link::Seq<link::MemberIn>> NullableMembers(const CanonicalValue *value) {
    if (value == nullptr || value->is_null())
      return std::nullopt;
    if (!value->is_object()) {
      unmapped = true;
      return std::nullopt;
    }
    return Members(value->as_object());
  }
  [[nodiscard]] const link::NodeRecoveryPolicyIn *Policy(const Object *policy) {
    auto *out = arena.Make<link::NodeRecoveryPolicyIn>(1U);
    if (policy == nullptr) {
      unmapped = true;
      return out;
    }
    out->allow_intervention = Flag(Find(policy, "allow_intervention"));
    const std::uint64_t retries = Count(Find(policy, "max_retries"));
    if (retries > std::numeric_limits<std::uint8_t>::max())
      unmapped = true;
    out->max_retries = static_cast<std::uint8_t>(retries);
    if (const CanonicalValue *scope = Find(policy, "intervention_stop_scope"); scope != nullptr)
      out->intervention_stop_scope =
          Enum<link::InterventionStopScope>(Text(scope), link::EnumNamesInterventionStopScope());
    return out;
  }
};

/// A typed error whole (C18: code, reason, details, producer, cause,
/// external text) as a message carries it: copied from the error's verified
/// bytes into `encoder` (S0c `Copy`). The encoder's message is begun
/// (Encoder::Begin) before this call and encoded after it (P1's scene
/// preparation row's `end.error`; P2's copies: status_stream.cpp
/// ErrorCopies).
[[nodiscard]] inline link::LinkErrorIn *ErrorCopy(Build &b, link::Encoder &encoder, const TypedError &error) {
  auto *out = b.arena.Make<link::LinkErrorIn>(1U);
  out->built = link::Copy(encoder, error.error());
  return out;
}

/// CO StatusRow (`RunnerCommandRowDTO`): one command row as P2's
/// `runner_commands` show it and P1's command reply carries it
/// (status_stream.cpp).
/// A refusal's details are copied into `encoder` (after its Begin).
void RunnerCommandRow(Build &b, link::Encoder &encoder, const CycleOwner::Row &row, link::P2RunnerCommandRowIn &out);

}  // namespace manyforge::program_engine::link_input
