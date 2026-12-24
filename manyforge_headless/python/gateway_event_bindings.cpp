// `manyforge_headless_py.ExecutionEvents` and `ExecutionEventSubscription`
// (EXECUTION_PATH plan S1/S2, OD-380). Calls that wait release the
// GIL; conversions run with it held.

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>

#include "gateway_py_convert.hpp"
#include "manyforge_headless/gateway_events.hpp"

namespace manyforge::headless::gateway {
namespace {

namespace py = pybind11;
using python::RaiseGatewayError;
using python::ToPython;

/// A wait bound in seconds, clamped to [0, one year] (chrono durations must
/// not overflow).
std::chrono::nanoseconds Seconds(double seconds) {
  constexpr double kYear = 365.0 * 24.0 * 3600.0;
  if (!(seconds > 0.0)) return std::chrono::nanoseconds::zero();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::duration<double>(std::min(seconds, kYear)));
}

}  // namespace

void RegisterGatewayEvents(py::module_ &module) {
  py::class_<EventSubscription, std::shared_ptr<EventSubscription>>(
      module, "ExecutionEventSubscription")
      .def(
          "next",
          [](EventSubscription &self, double timeout_s) -> py::object {
            EventMessage message;
            {
              py::gil_scoped_release release;
              message = self.Next(Seconds(timeout_s));
            }
            if (message == nullptr) return py::none();
            return ToPython(*message);
          },
          py::arg("timeout_s"))
      .def("history_committed", &EventSubscription::HistoryCommitted, py::arg("cursor"))
      .def("wait_history_room", [](EventSubscription &self, double timeout_s) {
        py::gil_scoped_release release;
        return self.WaitForHistoryRoom(Seconds(timeout_s));
      }, py::arg("timeout_s"))
      .def("resync",
           [](EventSubscription &self) {
             py::gil_scoped_release release;
             self.Resync();
           })
      .def("close", [](EventSubscription &self) {
        py::gil_scoped_release release;
        self.Close();
      });

  py::class_<ExecutionEvents>(module, "ExecutionEvents")
      .def(py::init([](const std::string &execution_run_root,
                       const std::string &application_start_id) {
             try {
               return std::make_unique<ExecutionEvents>(execution_run_root,
                                                        application_start_id);
             } catch (const GatewayError &error) {
               RaiseGatewayError(error);
             }
           }),
           py::arg("execution_run_root"), py::arg("application_start_id"))
      .def("start", &ExecutionEvents::Start, py::arg("after_cursor") = 0)
      .def("close",
           [](ExecutionEvents &self) {
             py::gil_scoped_release release;
             self.Close();
           })
      .def("subscribe", &ExecutionEvents::Subscribe)
      .def("connected", &ExecutionEvents::Connected)
      .def(
          "operation_envelope",
          [](const ExecutionEvents &self, std::uint64_t operation_id,
             std::uint64_t after_change) -> py::object {
            std::optional<CanonicalValue> envelope;
            try {
              envelope = self.OperationEnvelope(operation_id, after_change);
            } catch (const GatewayError &error) {
              RaiseGatewayError(error);
            }
            if (!envelope) return py::none();
            return ToPython(*envelope);
          },
          py::arg("operation_id"), py::arg("after_change"))
      .def(
          "planning_job_state",
          [](const ExecutionEvents &self, const std::string &job_id) -> py::object {
            std::optional<std::string> state;
            try {
              state = self.PlanningJobState(job_id);
            } catch (const GatewayError &error) {
              RaiseGatewayError(error);
            }
            if (!state) return py::none();
            return py::str(*state);
          },
          py::arg("job_id"))
      .def(
          "recovery_assessment_revision",
          [](const ExecutionEvents &self, std::uint64_t operation_id) -> py::object {
            std::optional<std::uint64_t> revision;
            try {
              revision = self.RecoveryAssessmentRevision(operation_id);
            } catch (const GatewayError &error) {
              RaiseGatewayError(error);
            }
            if (!revision) return py::none();
            return py::int_(*revision);
          },
          py::arg("operation_id"),
          "The operation's published recovery-assessment revision as last "
          "pushed; None "
          "while the table does not list it or before its first publication. "
          "Raises execution_event_mirror_unavailable without a table.");
}

}  // namespace manyforge::headless::gateway
