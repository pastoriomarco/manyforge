// `manyforge_headless_py.GatewayError` and `Gateway`
// (EXECUTION_PATH plan S1, OD-380). Arguments are converted with the GIL
// held; the GIL is released for the exchange and re-acquired to convert the
// reply.

#include <pybind11/eval.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

#include "gateway_py_convert.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/gateway_urgent_link.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/urgent_control_generated.h>

namespace manyforge::headless::gateway {
namespace {

namespace py = pybind11;
using python::GatewayErrorType;
using python::RaiseGatewayError;
using python::ToCanonicalObject;
using python::ToPython;

constexpr const char *kGatewayErrorSource = R"PY(
class GatewayError(Exception):
    """A typed failure of the gateway core: transport, envelope or a refused
    local precondition. Owner refusals are replies, not errors. Each member is
    in the schema's JSON form; ``__str__`` renders the catalog's text."""

    def __init__(self, code, reason, details, producer, external_text=None, *, cause=None,
                 reference=None):
        super().__init__(code, reason, details, producer, external_text)
        self.code = code
        self.reason = reason
        self.details = details
        self.producer = producer
        self.external_text = external_text
        self.cause = cause
        # The record that keeps the error whole, when a writer kept it (OD-547).
        self.reference = reference

    def __str__(self):
        from manyforge_headless_api.error_render import render_error, typed_error
        return render_error(typed_error(self))
)PY";

/// Request members with the GIL held; a value without a canonical form is
/// refused with the protocol's own invalid-command code.
CanonicalValue::Object Members(const py::handle &members,
                               const char *invalid_code) {
  try {
    return ToCanonicalObject(members);
  } catch (const GatewayError &error) {
    auto failure =
        core::MakeError(invalid_code, link::ErrorReason::request_members_not_canonical);
    core::SetCause(failure, error.error());
    RaiseGatewayError(GatewayError(std::move(failure)));
  }
}

std::optional<std::string> Principal(const py::object &principal) {
  if (principal.is_none()) return std::nullopt;
  if (!py::isinstance<py::str>(principal))
    RaiseGatewayError(GatewayError(
        "execution_request_attribution_invalid",
        link::ErrorReason::principal_must_text));
  try {
    return python::ToUtf8(principal);
  } catch (const GatewayError &error) {
    auto failure = core::MakeError(
        "execution_request_attribution_invalid",
        link::ErrorReason::principal_must_be_bounded_nfc_text);
    core::SetCause(failure, error.error());
    RaiseGatewayError(GatewayError(std::move(failure)));
  }
}

/// Runs `call` without the GIL; a core error becomes the Python one.
template <typename Call>
py::object Released(Call &&call) {
  CanonicalValue reply;
  try {
    py::gil_scoped_release release;
    reply = call();
  } catch (const GatewayError &error) {
    RaiseGatewayError(error);
  }
  return ToPython(reply);
}

std::optional<std::string> AttributionText(const py::object &value) {
  if (value.is_none()) return std::nullopt;
  if (!py::isinstance<py::str>(value))
    RaiseGatewayError(GatewayError(
        "execution_request_attribution_invalid",
        link::ErrorReason::principal_must_text));
  return python::ToUtf8(value);
}

py::object CallHost(const Gateway &gateway, const std::string &command,
                    const py::handle &members, const py::object &principal,
                    const py::object &transport,
                    const py::object &client_address) {
  auto object = Members(members, "execution_command_invalid");
  auto principal_id = Principal(principal);
  auto request_transport = AttributionText(transport);
  auto address = AttributionText(client_address);
  return Released([&] {
    return gateway.Host(command, std::move(object), std::move(principal_id),
                        std::move(request_transport), std::move(address));
  });
}

py::object CallManager(const Gateway &gateway, const std::string &command,
                       const py::handle &members,
                       const std::optional<double> limit_s = std::nullopt) {
  std::optional<std::chrono::milliseconds> limit;
  if (limit_s.has_value()) {
    if (!std::isfinite(*limit_s) || *limit_s <= 0.0 || *limit_s > 60.0)
      throw py::value_error("Manager call limit must be in (0, 60] seconds");
    limit = std::chrono::milliseconds(
        std::max<long long>(1, std::llround(*limit_s * 1000.0)));
  }
  auto object = Members(members, "manager_command_invalid");
  return Released(
      [&] { return gateway.Manager(command, std::move(object), limit); });
}

std::unique_ptr<Gateway> MakeGateway(const py::object &execution_run_root,
                                     const py::object &manager_run_root,
                                     const std::string &attribution,
                                     double connect_limit_s,
                                     std::shared_ptr<UrgentLink> urgent) {
  GatewayConfig config;
  config.urgent = std::move(urgent);
  if (!execution_run_root.is_none())
    config.execution_run_root =
        std::filesystem::path(py::str(execution_run_root).cast<std::string>());
  if (!manager_run_root.is_none())
    config.manager_run_root =
        std::filesystem::path(py::str(manager_run_root).cast<std::string>());
  if (attribution == "internal")
    config.attribution = AttributionTransport::kInternal;
  else if (attribution == "http")
    config.attribution = AttributionTransport::kHttp;
  else
    throw py::value_error("gateway attribution must be 'internal' or 'http'");
  if (!std::isfinite(connect_limit_s) || connect_limit_s <= 0.0 ||
      connect_limit_s > 60.0)
    throw py::value_error("gateway connect limit must be in (0, 60] seconds");
  config.connect_limit = std::chrono::milliseconds(
      std::max<long long>(1, std::llround(connect_limit_s * 1000.0)));
  try {
    return std::make_unique<Gateway>(std::move(config));
  } catch (const GatewayError &error) {
    RaiseGatewayError(error);
  }
}

}  // namespace

void RegisterGateway(py::module_ &module) {
  py::dict scope;
  scope["__builtins__"] = py::module_::import("builtins");
  scope["__name__"] = module.attr("__name__");
  py::exec(kGatewayErrorSource, scope);
  GatewayErrorType() = scope["GatewayError"];
  module.attr("GatewayError") = GatewayErrorType();

  // The execution host's frame codec (OD-470 (br)), for the Python callers
  // that hold their own connection to a host socket (the observation
  // session, the operator-alarm attention publication): they move the bytes,
  // the core encodes and decodes them, within the core's frame bounds.
  module.attr("MAXIMUM_EXECUTION_PACKET_BYTES") = kMaximumExecutionPacketBytes;
  module.attr("MAXIMUM_EXECUTION_RESPONSE_BYTES") = kMaximumExecutionResponseBytes;
  module.def(
      "encode_execution_command",
      [](const py::handle &command) {
        auto object = Members(command, "execution_command_invalid");
        std::string frame;
        try {
          frame = EncodeExecutionCommand(CanonicalValue(std::move(object)));
        } catch (const GatewayError &error) {
          RaiseGatewayError(error);
        }
        return py::bytes(frame);
      },
      py::arg("command"));
  module.def(
      "decode_execution_reply",
      [](const py::bytes &frame) {
        const std::string_view bytes(frame);
        CanonicalValue reply;
        try {
          reply = DecodeExecutionReply(bytes);
        } catch (const GatewayError &error) {
          RaiseGatewayError(error);
        }
        return ToPython(reply);
      },
      py::arg("frame"));

  // Headless's end of its urgent-control link (OD-541): the descriptor the
  // Manager handed over; one per process, shared by its gateways.
  module.attr("MAXIMUM_URGENT_REQUEST_BYTES") = link::catalog::kUrgentFrameRequestBytes;
  py::class_<UrgentLink, std::shared_ptr<UrgentLink>> urgent(module, "UrgentLink");
  urgent.def(py::init([](const int fd) {
               try {
                 return std::make_shared<UrgentLink>(
                     fd, static_cast<std::uint8_t>(link::UrgentProducer::headless));
               } catch (const GatewayError &error) {
                 RaiseGatewayError(error);
               }
             }),
             py::arg("fd"));
  urgent.def("send_capacity_bytes", [](const UrgentLink &self) {
    try {
      return self.SendCapacityBytes();
    } catch (const GatewayError &error) {
      RaiseGatewayError(error);
    }
  });

  py::class_<Gateway> gateway(module, "Gateway");
  gateway.def(py::init(&MakeGateway), py::arg("execution_run_root"),
              py::arg("manager_run_root"), py::arg("attribution") = "internal",
              py::arg("connect_limit_s") = 10.0,
              py::arg("urgent") = std::shared_ptr<UrgentLink>());
  gateway.def(
      "host",
      [](const Gateway &self, const std::string &command,
         const py::object &members, const py::object &principal_id,
         const py::object &transport, const py::object &client_address) {
        return CallHost(self, command, members, principal_id, transport,
                        client_address);
      },
      py::arg("command"), py::arg("members") = py::dict(),
      py::arg("principal_id") = py::none(), py::arg("transport") = py::none(),
      py::arg("client_address") = py::none());
  gateway.def(
      "manager",
      [](const Gateway &self, const std::string &command,
         const py::object &members, const std::optional<double> limit_s) {
        return CallManager(self, command, members, limit_s);
      },
      py::arg("command"), py::arg("members") = py::dict(),
      py::arg("limit_s") = py::none());
  gateway.def(
      "scene_commit",
      [](const Gateway &self, const py::object &transaction,
         const py::object &principal_id, const py::object &request_id,
         const py::object &transport, const py::object &client_address) {
        auto object = Members(transaction, "manager_command_invalid");
        // The HTTP caller for History (OD-400); the Manager checks its form.
        const auto caller_text = [](const py::object &value)
            -> std::optional<std::string> {
          if (value.is_none())
            return std::nullopt;
          if (!py::isinstance<py::str>(value))
            RaiseGatewayError(GatewayError(
                "scene_request_attribution_invalid",
                link::ErrorReason::request_caller_must_text));
          try {
            return python::ToUtf8(value);
          } catch (const GatewayError &error) {
            auto failure = core::MakeError(
                "scene_request_attribution_invalid",
                link::ErrorReason::request_caller_must_be_nfc_text);
            core::SetCause(failure, error.error());
            RaiseGatewayError(GatewayError(std::move(failure)));
          }
        };
        auto caller_id = caller_text(request_id);
        auto caller_transport = caller_text(transport);
        auto caller_address = caller_text(client_address);
        std::optional<std::string> principal;
        if (!principal_id.is_none()) {
          if (!py::isinstance<py::str>(principal_id))
            RaiseGatewayError(GatewayError(
                "scene_request_attribution_invalid",
                link::ErrorReason::principal_must_text));
          try {
            principal = python::ToUtf8(principal_id);
          } catch (const GatewayError &error) {
            auto failure = core::MakeError(
                "scene_request_attribution_invalid",
                link::ErrorReason::principal_must_be_bounded_nfc_text);
            core::SetCause(failure, error.error());
            RaiseGatewayError(GatewayError(std::move(failure)));
          }
        }
        return Released([&] {
          return self.SceneCommit(std::move(object), std::move(principal),
                                  std::move(caller_id),
                                  std::move(caller_transport),
                                  std::move(caller_address));
        });
      },
      py::arg("transaction"), py::arg("principal_id") = py::none(),
      py::arg("request_id") = py::none(), py::arg("transport") = py::none(),
      py::arg("client_address") = py::none());
  gateway.def_static("host_commands", [] {
    py::list names;
    for (const auto &spec : HostCommands())
      names.append(py::str(spec.name.data(), spec.name.size()));
    return names;
  });
  gateway.def_static("manager_commands", [] {
    py::list names;
    for (const auto &spec : ManagerCommands())
      names.append(py::str(spec.name.data(), spec.name.size()));
    return names;
  });

  // One method per wire command, named as the command. The names are one
  // namespace: no host and Manager command, and no fixed method, share one.
  std::set<std::string> names{"host", "manager", "scene_commit",
                              "host_commands", "manager_commands"};
  for (const auto &spec : HostCommands()) {
    const std::string name(spec.name);
    if (!names.insert(name).second)
      throw std::logic_error("gateway command name collides: " + name);
    gateway.def(
        name.c_str(),
        [name](const Gateway &self, const py::object &members,
               const py::object &principal_id, const py::object &transport,
               const py::object &client_address) {
          return CallHost(self, name, members, principal_id, transport,
                          client_address);
        },
        py::arg("members") = py::dict(), py::arg("principal_id") = py::none(),
        py::arg("transport") = py::none(),
        py::arg("client_address") = py::none());
  }
  for (const auto &spec : ManagerCommands()) {
    const std::string name(spec.name);
    if (!names.insert(name).second)
      throw std::logic_error("gateway command name collides: " + name);
    gateway.def(
        name.c_str(),
        [name](const Gateway &self, const py::object &members) {
          return CallManager(self, name, members);
        },
        py::arg("members") = py::dict());
  }
}

}  // namespace manyforge::headless::gateway
