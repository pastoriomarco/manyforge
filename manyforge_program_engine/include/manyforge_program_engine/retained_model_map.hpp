#pragma once

// The engine's own Program frame facts (slice S2.5; runtime.py:3674 and
// :5394, `program_frame_facts`): the Manager no longer ships them (their size
// follows the retained model map, so it has no bound); the engine reads the
// retained model map by bundle identity (`retained_model_map
// {retained_bundle_id}`, applied_reads.hpp) and derives the facts with the
// deployment's own CaptureProgramFrameFacts, the capture the Manager made
// before.
//
// The read carries the map's exact artifact bytes with the content digest of
// its retained artifact reference: the Manager, the scene owner, verified it
// against the active bundle. The engine checks only that the bytes are that
// product (the digest) and parses them with the deployment's map parser
// (RetainedFrameFactsMap::from_scene_owner_read): no bundle is re-derived.
// Pure; called by the Applied Program's readers (S2.7's Describe and
// AppliedValueSource), not on a hot path.

#include "manyforge_program_engine/types.hpp"

#include <manyforge_core/types/program_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

#include <variant>

namespace manyforge::program_engine {

/// The map of a `retained_model_map` read's value (`applied`'s
/// `retained_model_map` member: {retained_bundle_id, model_map_product_id,
/// model_map_content_digest, model_map}): `program_applied_selection_invalid`
/// when a member is missing or the bytes are not the named product's.
[[nodiscard]] std::variant<deployment::RetainedFrameFactsMap, TypedError> DecodeRetainedModelMap(
    const CanonicalValue::Object &read_value);

/// `applied`'s frame facts: the capture of `contract` (the Program's
/// binding contract) against `model_map`, under the selection's identities
/// (`source.record_digest`, `program_binding_id`, `program_revision`,
/// `retained_bundle_id`, `graph_revision`).
[[nodiscard]] std::variant<CanonicalValue, TypedError> EngineProgramFrameFacts(
    const core::ProgramBindingContractDTO &contract,
    const deployment::RetainedFrameFactsMap &model_map, const CanonicalValue::Object &applied);

}  // namespace manyforge::program_engine
