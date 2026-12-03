#include "manyforge_program_engine/types.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <limits>

namespace manyforge::program_engine {

std::optional<Nanoseconds> CheckedAdd(const Nanoseconds a,
                                      const Nanoseconds b) noexcept {
  if (a < 0 || b < 0 || a > std::numeric_limits<Nanoseconds>::max() - b)
    return std::nullopt;
  return a + b;
}

std::string_view LinkName(const LinkId link) noexcept {
  switch (link) {
    case LinkId::kExecutionHost:
      return "execution_host";
    case LinkId::kManager:
      return "manager";
    case LinkId::kModelReceiver:
      return "model_receiver";
  }
  return "execution_host";
}

std::string_view LinkConnectionLostCode(const LinkId link) noexcept {
  namespace codes = core::error_codes;
  switch (link) {
    case LinkId::kExecutionHost:
      return codes::kExecutionOwnerConnectionLost;
    case LinkId::kManager:
      return codes::kManagerConnectionLost;
    case LinkId::kModelReceiver:
      return codes::kModelReceiverConnectionLost;
  }
  return codes::kExecutionOwnerConnectionLost;
}

}  // namespace manyforge::program_engine
