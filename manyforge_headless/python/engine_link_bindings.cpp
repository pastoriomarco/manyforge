// Python binding of the model receiver's end of L3 (model_receiver_link.hpp;
// slice S2.6, OD-416 D1): `manyforge_headless_py.ModelReceiverLink`. The
// protocol is the C++ link library's; Python takes each request as a dict
// and hands each answer back. Every wait releases the GIL; conversions run
// with it held and do memory work only.

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "gateway_py_convert.hpp"
#include "manyforge_headless/model_receiver_link.hpp"

namespace manyforge::headless::gateway {
namespace {

namespace py = pybind11;
namespace el = engine_link;

class PyModelReceiverLink {
 public:
  PyModelReceiverLink(const std::string &manager_run_root, std::string application_start_id) {
    std::optional<GatewayError> failure;
    {
      const py::gil_scoped_release release;
      try {
        server_ = std::make_unique<ModelReceiverServer>(manager_run_root,
                                                        std::move(application_start_id));
      } catch (const GatewayError &error) {
        failure = error;
      }
    }
    if (failure.has_value())
      python::RaiseGatewayError(*failure);
  }

  /// {request_id, program_run_id, node {node_instance_id, node_attempt_id}
  /// | None, command, members}, or None after `timeout_s`.
  py::object NextRequest(const double timeout_s) {
    const auto bounded = std::clamp(timeout_s, 0.0, 86400.0);
    std::optional<el::Request> request;
    {
      const py::gil_scoped_release release;
      request = server_->Next(std::chrono::milliseconds(static_cast<long long>(bounded * 1000.0)));
    }
    if (!request.has_value())
      return py::none();
    py::dict value;
    value["request_id"] = py::int_(request->request_id);
    value["program_run_id"] = request->program_run_id.has_value()
                                  ? py::object(py::int_(*request->program_run_id))
                                  : py::object(py::none());
    if (request->node.has_value()) {
      py::dict node;
      node["node_instance_id"] = request->node->node_instance_id;
      node["node_attempt_id"] = py::int_(request->node->node_attempt_id);
      value["node"] = node;
    } else {
      value["node"] = py::none();
    }
    value["command"] = request->command;
    value["members"] = python::ToPython(CanonicalValue(std::move(request->members)));
    return value;
  }

  bool SendAccepted(const std::uint64_t request_id, const py::dict &value) {
    auto members = python::ToCanonicalObject(value);
    const py::gil_scoped_release release;
    return server_->SendAccepted(request_id, std::move(members));
  }

  bool SendResult(const std::uint64_t request_id, const py::dict &value) {
    auto members = python::ToCanonicalObject(value);
    const py::gil_scoped_release release;
    return server_->SendResult(request_id, std::move(members));
  }

  bool SendRefusal(const std::uint64_t request_id, const std::string &code, const std::string &message,
                   const py::dict &details) {
    el::LinkError error{code, message, python::ToCanonicalObject(details), "model_receiver"};
    const py::gil_scoped_release release;
    return server_->SendRefusal(request_id, std::move(error));
  }

  void Close() {
    const py::gil_scoped_release release;
    server_->Close();
  }

 private:
  std::unique_ptr<ModelReceiverServer> server_;
};

}  // namespace

void RegisterModelReceiver(py::module_ &module) {
  py::class_<PyModelReceiverLink>(module, "ModelReceiverLink")
      .def(py::init<const std::string &, std::string>(), py::arg("manager_run_root"),
           py::arg("application_start_id"))
      .def("next_request", &PyModelReceiverLink::NextRequest, py::arg("timeout_s"))
      .def("send_accepted", &PyModelReceiverLink::SendAccepted, py::arg("request_id"),
           py::arg("value"))
      .def("send_result", &PyModelReceiverLink::SendResult, py::arg("request_id"),
           py::arg("value"))
      .def("send_refusal", &PyModelReceiverLink::SendRefusal, py::arg("request_id"),
           py::arg("code"), py::arg("message"), py::arg("details"))
      .def("close", &PyModelReceiverLink::Close);
}

}  // namespace manyforge::headless::gateway
