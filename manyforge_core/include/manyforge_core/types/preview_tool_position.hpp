#pragma once

#include <manyforge_core/types/strong_id.hpp>
#include <string>

namespace manyforge::core {

/// One model drive in a private post-release preview. The model derives its
/// mimics from this scalar just as it does for an observed position.
struct PreviewToolPosition final {
  ControllableComponentId component_id;
  std::string compiled_joint_name;
  double position_si;
};

}  // namespace manyforge::core
