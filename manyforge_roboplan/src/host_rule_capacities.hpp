#pragma once

// OD-511 (a), C16: the rule capacities a run's F4 rows are sized by
// (common.fbs RuntimeCapacity `rule_inputs`, `rule_read_keys`), derived from
// the compiled rules that can arm a row: the installed global rules and the
// applied Program's node interrupt rules (the operation's one captured rule).

#include <manyforge_core/io_condition_evaluator.hpp>
#include <manyforge_core/types/io_condition.hpp>

#include <algorithm>
#include <cstddef>
#include <set>
#include <span>
#include <string>
#include <variant>

namespace manyforge::roboplan_backend::host_detail {

struct HostRuleCapacities final {
  /// The most distinct Program keys one rule reads.
  std::size_t rule_read_keys{};
  /// The most evidence rows one rule writes per vector.
  std::size_t rule_inputs{};
};

/// Counts one compiled rule into `out`: its distinct Program keys (as the
/// Kernel's F6 `read_keys`) and its inputs. A trip holds one matched sample
/// per signal input and one cursor per required source; a rule has at most
/// one source loss per required source (io_signal_subsystem.cpp LatchRuleTrip,
/// QualifyRule). The required sources are the signal inputs' sources plus
/// the one Program-values source when the rule reads keys, so `signal inputs
/// + 1 if it reads keys` bounds all three.
inline void CountRule(const core::CheckedIoCondition *condition, std::span<const std::string> waiting_keys,
                      HostRuleCapacities &out) {
  std::set<std::string> keys(waiting_keys.begin(), waiting_keys.end());
  std::size_t signal_inputs = 0U;
  if (condition != nullptr)
    for (const auto &input : condition->inputs()) {
      if (const auto *key = std::get_if<core::IoConditionBlackboardKeyDTO>(&input.source))
        keys.insert(key->name);
      else
        ++signal_inputs;
    }
  out.rule_read_keys = std::max(out.rule_read_keys, keys.size());
  out.rule_inputs = std::max(out.rule_inputs, signal_inputs + (keys.empty() ? 0U : 1U));
}

}  // namespace manyforge::roboplan_backend::host_detail
