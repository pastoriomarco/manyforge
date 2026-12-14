#pragma once

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/interrupt.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::core {

bool validation_cancelled_by_interrupt(const ErrorDTO& error);
bool authoritative_collision_replan_candidate(const ErrorDTO& error);
const char* interrupt_preemption_result_name(
    InterruptPreemptionResult result) noexcept;

}  // namespace manyforge::core
