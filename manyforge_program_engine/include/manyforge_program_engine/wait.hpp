#pragma once

// What a RUNNING leaf waits for (model §2.2, "Quiescence"; E3, E6): an
// answer to its request, a pushed fact, a command addressed to its attempt,
// a deadline on the Program clock, or a Program value watch being met (D8). A Wait is never empty: it can only be
// made by the factories below, so RUNNING without a stated wait cannot be
// written (inventory gap 5).

#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::program_engine {

/// A pushed fact's subject: the fact kind and its subject object, compared
/// as RFC 8785 canonical text (latest per subject, model §2.2).
struct FactKey {
  std::string fact;
  std::string subject;
  friend auto operator<=>(const FactKey &, const FactKey &) = default;
  friend bool operator==(const FactKey &, const FactKey &) = default;
};

[[nodiscard]] FactKey MakeFactKey(std::string fact,
                                  const CanonicalValue::Object &subject);

class Wait {
 public:
  /// The answers and facts that name `request` (R1: accepted, facts, result).
  [[nodiscard]] static Wait ForRequest(RequestRef request);
  /// The latest fact of one subject (a rule state, a run scope, ...).
  [[nodiscard]] static Wait ForFact(FactKey key);
  /// A command addressed to this node attempt (an operator's answer).
  [[nodiscard]] static Wait ForCommand();
  /// The Program clock reaching `program_time`.
  [[nodiscard]] static Wait Until(Nanoseconds program_time);
  /// A watch on a Program value (S2.2 ValueStore::Watch) being met (D8).
  [[nodiscard]] static Wait ForValue(std::uint64_t watch_id);

  /// Waits for this or `other` (the earlier deadline of the two).
  [[nodiscard]] Wait Or(const Wait &other) const;

  [[nodiscard]] const std::vector<RequestRef> &requests() const noexcept {
    return requests_;
  }
  [[nodiscard]] const std::vector<FactKey> &facts() const noexcept {
    return facts_;
  }
  [[nodiscard]] bool command() const noexcept { return command_; }
  [[nodiscard]] const std::optional<Nanoseconds> &deadline() const noexcept {
    return deadline_;
  }
  [[nodiscard]] const std::vector<std::uint64_t> &values() const noexcept {
    return values_;
  }

 private:
  Wait() = default;

  std::vector<RequestRef> requests_;
  std::vector<FactKey> facts_;
  bool command_{false};
  std::optional<Nanoseconds> deadline_;
  std::vector<std::uint64_t> values_;
};

}  // namespace manyforge::program_engine
