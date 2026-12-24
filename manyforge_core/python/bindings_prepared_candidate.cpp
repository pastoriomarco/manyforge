#include <pybind11/pybind11.h>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <pybind11/stl.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <manyforge_core/types/strong_id.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/activation_preparation_request.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/program_reference_diagnostics.hpp>
#include <manyforge_deployment/program_reference_validator.hpp>

#include "prepared_activation_materialization_internal.hpp"
#include "prepared_catalog_source_internal.hpp"
#include "prepared_selector_facts_internal.hpp"

namespace py = pybind11;
namespace deployment = manyforge::deployment;

namespace manyforge::core::python {
namespace {

class PreparedActivationCandidateError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

/// The Program checker's own code and producer (OD-549 (1)).
constexpr std::string_view kCheckerCode = "program_reference_validation_failed";
constexpr std::string_view kCheckerProducer = "program_reference_validator";

/// A Program contract refusal as its typed error: a coded refusal keeps its
/// code and typed members; a code-less one is the checker's code with its
/// text as marked external text.
[[nodiscard]] ErrorDTO ContractRefusal(const deployment::ProgramContractError& error) {
  if (error.code().empty()) return CauseOf(error, kCheckerCode, kCheckerProducer);
  ErrorDTO out;
  if (const auto& format = error.unsupported_format()) {
    link::ErrorDetailsLinkVersionT details;
    details.actual_api_version = format->actual_api_version;
    details.supported_api_version = format->supported_api_version;
    out = MakeError(error.code(), std::move(details));
  } else if (const auto& timing = error.node_timing_unsupported()) {
    link::ErrorDetailsProgramNodeT details;
    details.node_id = timing->node_id;
    details.instance_id = timing->instance_id;
    details.timing = timing->timing;
    details.accepted = timing->accepted;
    out = MakeError(error.code(), std::move(details));
  } else {
    out = MakeError(error.code());
  }
  out.producer = std::string(kCheckerProducer);
  return out;
}

// This object owns the immutable exact materialization. No mutable graph,
// publication port, or independently supplied catalog is exposed to Python.
class PreparedActivationCandidate final {
 public:
  explicit PreparedActivationCandidate(
      std::shared_ptr<const deployment::detail::PreparedActivationMaterialization> value)
      : value_(std::move(value)) {}

  /// The Program check's answer as a value (OD-549 (1)): the accepted
  /// diagnostics and notices, or the typed refusal (its canonical JSON: code,
  /// reason, details, cause). Only an unexpected failure raises.
  [[nodiscard]] std::pair<std::optional<std::string>, std::optional<std::string>>
  validate_program_references(const std::string& program_json, bool draft) const {
    try {
      const auto program = deployment::parse_strict_json_model_yaml(program_json);
      const deployment::detail::PreparedCatalogSource source(value_->catalog_artifacts);
      std::vector<deployment::ProgramReferenceNotice> notices;
      const auto diagnostics = deployment::validate_program_references(
          program.root(), draft, *value_->bundle, value_->model_map, source, &notices,
          /*check_exchange_bindings=*/true);
      return {deployment::bounded_program_reference_check(diagnostics, notices, 1024U * 1024U),
              std::nullopt};
    } catch (const deployment::ProgramContractError& error) {
      return {std::nullopt, ErrorJson(ContractRefusal(error))};
    } catch (const deployment::ArtifactCodecError& error) {
      // The parser's account of unreadable input: outside text.
      return {std::nullopt, ErrorJson(CauseOf(error, kCheckerCode, kCheckerProducer))};
    } catch (const ProblemError& problem) {
      // A finding of the checker's own helpers: the checker's code with the
      // problem as its details.
      return {std::nullopt,
              ErrorJson(problem.AsError<link::ErrorDetailsProgramArtifactT>(
                  kCheckerCode, std::nullopt, kCheckerProducer))};
    } catch (const TypedError& error) {
      return {std::nullopt, ErrorJson(CauseOf(error, kCheckerCode, kCheckerProducer))};
    }
  }

  [[nodiscard]] std::string selector_facts_json() const {
    try {
      return deployment::canonical_json(deployment::detail::prepared_selector_facts(*value_));
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception& error) {
      throw PreparedActivationCandidateError(error.what());
    }
  }

 private:
  std::shared_ptr<const deployment::detail::PreparedActivationMaterialization> value_;
};

[[nodiscard]] PreparedActivationCandidate prepare_candidate(
    const std::string& capability_root, const std::string& deployment_json,
    const std::string& source_closure_json, const std::string& prepared_closure_json,
    const std::string& cell_id) {
  try {
    if (cell_id.empty() || cell_id.size() > 128U || cell_id.front() < 'a' ||
        cell_id.front() > 'z' ||
        !std::all_of(cell_id.begin(), cell_id.end(), [](char c) {
          return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                 c == '_' || c == '-' || c == '.';
        })) {
      throw ProblemError("runtime_cell_id", ProblemKind::invalid_identifier);
    }
    const auto limit = deployment::kMaxActivationPreparationRequestBytes;
    if (deployment_json.size() > limit || source_closure_json.size() > limit ||
        prepared_closure_json.size() > limit ||
        deployment_json.size() > limit - source_closure_json.size() ||
        deployment_json.size() + source_closure_json.size() > limit - prepared_closure_json.size()) {
      throw ProblemError("", ProblemKind::too_large);
    }
    const auto deployment_value = deployment::parse_strict_json_model_yaml(deployment_json, limit);
    const auto source_closure = deployment::parse_strict_json_model_yaml(source_closure_json, limit);
    const auto prepared_closure = deployment::parse_strict_json_model_yaml(prepared_closure_json, limit);
    return PreparedActivationCandidate(deployment::detail::build_prepared_activation_candidate(
        std::filesystem::path(capability_root), deployment_value.root(), source_closure.root(),
        prepared_closure.root(), CellId(cell_id), false));
  } catch (const std::bad_alloc&) {
    throw;
  } catch (const std::exception& error) {
    throw PreparedActivationCandidateError(error.what());
  }
}

}  // namespace

void register_prepared_activation_candidate_bindings(py::module_& module) {
  py::register_exception<PreparedActivationCandidateError>(module, "PreparedActivationCandidateError");
  py::register_exception<deployment::ProgramReferenceValidationIncomplete>(
      module, "ProgramReferenceValidationIncomplete");
  py::class_<PreparedActivationCandidate>(module, "PreparedActivationCandidate")
      .def("validate_program_references", &PreparedActivationCandidate::validate_program_references,
           py::arg("program_json"), py::arg("draft"), py::call_guard<py::gil_scoped_release>())
      .def("selector_facts_json", &PreparedActivationCandidate::selector_facts_json,
           py::call_guard<py::gil_scoped_release>());
  module.def("prepare_activation_candidate", &prepare_candidate,
             py::arg("capability_root"), py::arg("deployment_json"),
             py::arg("model_source_closure_json"), py::arg("prepared_model_closure_json"),
             py::arg("cell_id"), py::call_guard<py::gil_scoped_release>());
}

}  // namespace manyforge::core::python
