#pragma once

// Shared by the gateway binding files: Python values <-> CanonicalValue and
// the one Python exception type of the core. Conversions run with the GIL
// held and do memory work only; every call that waits releases the GIL.

#include <pybind11/pybind11.h>

#include <cmath>
#include <string>
#include <string_view>
#include <utility>

#include "manyforge_headless/gateway_core.hpp"

#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::headless::gateway::python {

namespace py = pybind11;

inline constexpr double kMaximumSafeInteger = 9007199254740991.0;

/// `manyforge_headless_py.GatewayError(code, reason, details, producer,
/// external_text, *, cause)` (gateway_bindings.cpp).
/// Created by RegisterGateway; the other binding files only raise it.
/// Never destroyed: a static py::object would release its reference after
/// the interpreter is finalized.
inline py::object &GatewayErrorType() {
  static auto *type = new py::object();
  return *type;
}

inline GatewayError InvalidGatewayRequest(std::string path,
                                          const core::ProblemKind kind,
                                          std::string external_text = {}) {
  return GatewayError(
      core::ProblemError(std::move(path), kind, std::move(external_text))
          .AsError("execution_command_invalid", std::nullopt, "headless_api"));
}

/// Text as UTF-8; a str that has no UTF-8 form (a lone surrogate) is
/// refused like any other value without a JSON form.
inline std::string ToUtf8(const py::handle &text) {
  Py_ssize_t size = 0;
  const char *data = PyUnicode_AsUTF8AndSize(text.ptr(), &size);
  if (data == nullptr) {
    PyErr_Clear();
    throw InvalidGatewayRequest("request", core::ProblemKind::syntax);
  }
  return std::string(data, static_cast<std::size_t>(size));
}

inline CanonicalValue ToCanonical(const py::handle &value);

inline CanonicalValue::Object ToCanonicalObject(const py::handle &value) {
  if (!py::isinstance<py::dict>(value))
    throw InvalidGatewayRequest("request", core::ProblemKind::wrong_type);
  CanonicalValue::Object members;
  for (const auto &item : py::reinterpret_borrow<py::dict>(value)) {
    if (!py::isinstance<py::str>(item.first))
      throw InvalidGatewayRequest("request", core::ProblemKind::wrong_type);
    members.emplace_back(ToUtf8(item.first), ToCanonical(item.second));
  }
  return members;
}

/// A value the canonical form refuses (non-finite number, non-NFC text,
/// ...) is refused like one without a JSON form.
template <typename Make>
inline CanonicalValue CheckedCanonical(Make &&make) {
  try {
    return make();
  } catch (const content_identity::CanonicalValueError &error) {
    throw InvalidGatewayRequest("request", core::ProblemKind::not_canonical,
                                error.what());
  }
}

inline CanonicalValue ToCanonical(const py::handle &value) {
  if (value.is_none()) return CanonicalValue(nullptr);
  if (py::isinstance<py::bool_>(value))
    return CanonicalValue(value.cast<bool>());
  if (py::isinstance<py::int_>(value)) {
    int overflow = 0;
    const long long number = PyLong_AsLongLongAndOverflow(value.ptr(), &overflow);
    if (number == -1 && PyErr_Occurred() != nullptr) PyErr_Clear();
    if (overflow != 0 || static_cast<double>(number) > kMaximumSafeInteger ||
        static_cast<double>(number) < -kMaximumSafeInteger)
      throw InvalidGatewayRequest("request", core::ProblemKind::out_of_range);
    return CanonicalValue(static_cast<double>(number));
  }
  if (py::isinstance<py::float_>(value)) {
    // RFC 8785 writes -0 as 0.
    const double number = value.cast<double>();
    return CheckedCanonical(
        [&] { return CanonicalValue(number == 0.0 ? 0.0 : number); });
  }
  if (py::isinstance<py::str>(value)) {
    auto text = ToUtf8(value);
    return CheckedCanonical([&] { return CanonicalValue(std::move(text)); });
  }
  if (py::isinstance<py::dict>(value)) {
    auto members = ToCanonicalObject(value);
    return CheckedCanonical([&] { return CanonicalValue(std::move(members)); });
  }
  if (py::isinstance<py::list>(value) || py::isinstance<py::tuple>(value)) {
    CanonicalValue::Array items;
    for (const auto &item : value) items.push_back(ToCanonical(item));
    return CanonicalValue(std::move(items));
  }
  throw InvalidGatewayRequest("request", core::ProblemKind::wrong_type);
}

/// Integral numbers within the safe range become `int` (as `json.loads` of
/// the canonical bytes would give); other numbers `float`.
inline py::object ToPython(const CanonicalValue &value) {
  if (value.is_null()) return py::none();
  if (value.is_bool()) return py::bool_(value.as_bool());
  if (value.is_number()) {
    const double number = value.as_number();
    if (std::trunc(number) == number && std::fabs(number) <= kMaximumSafeInteger)
      return py::int_(static_cast<long long>(number));
    return py::float_(number);
  }
  if (value.is_string()) return py::str(value.as_string());
  if (value.is_array()) {
    py::list items;
    for (const auto &item : value.as_array()) items.append(ToPython(item));
    return items;
  }
  py::dict members;
  for (const auto &[name, member] : value.as_object())
    members[py::str(name)] = ToPython(member);
  return members;
}

/// The member `name` of the error's JSON form as Python (None when absent).
inline py::object ErrorMember(const CanonicalValue &error, const std::string_view name) {
  const auto *member = error.find_object_member(name);
  return member == nullptr ? py::none() : ToPython(*member);
}

/// Raises the Python GatewayError for a core GatewayError:
/// `GatewayError(code, reason, details, producer, external_text, cause=...,
/// reference=...)`, each in the schema's JSON form (the same forms as the
/// REST error).
[[noreturn]] inline void RaiseGatewayError(const GatewayError &error) {
  const auto json = core::ErrorCanonicalValue(error.error());
  py::object details = ErrorMember(json, "details");
  if (details.is_none()) details = py::dict();
  const py::object raised =
      GatewayErrorType()(error.code(), ErrorMember(json, "reason"), details, error.producer(),
                         ErrorMember(json, "external_text"),
                         py::arg("cause") = ErrorMember(json, "cause"),
                         py::arg("reference") = ErrorMember(json, "reference"));
  PyErr_SetObject(GatewayErrorType().ptr(), raised.ptr());
  throw py::error_already_set();
}

}  // namespace manyforge::headless::gateway::python
