#pragma once

// The typed OperationIntent's input views (shared.fbs OperationIntent, OD-470
// (bl) 137): table by table, the mirror of the P1 port's typing of it. One
// builder for every encoder that carries an OperationIntent: P1's node
// correction preview (program_command_port.cpp) and the node submits
// (node_actions.cpp).

#include "link_input.hpp"

#include "manyforge_program_engine/operation_intent.hpp"

#include <manyforge_link_schema/shared_encode.generated.hpp>

namespace manyforge::program_engine {

/// The input view of `operation`, its tables made in `arena`. Its text and
/// vectors point into `operation` and `arena`: the view is valid while both
/// are unchanged (no Reset or Rewind of `arena` past it, `operation` neither
/// changed nor destroyed).
[[nodiscard]] const link::OperationIntentIn &OperationIntentInOf(link_input::Arena &arena,
                                                                 const intent::OperationIntent &operation);
/// The input view of one MotionReference (the union), made in `arena`;
/// valid as OperationIntentInOf's views are.
[[nodiscard]] link::UnionIn<link::MotionReference> MotionReferenceInOf(link_input::Arena &arena,
                                                                       const intent::MotionReference &reference);

}  // namespace manyforge::program_engine
