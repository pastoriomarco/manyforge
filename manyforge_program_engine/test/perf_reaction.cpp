// Engine reaction timing (S2.8 measurements, OD-441): report-only, never a
// ctest. In process, on the engine's own event loop with the execution host
// link faked, it times one figure per scenario:
//
//   from  the pushed fact a waiting node waits for is handed to the engine's
//         loop (std::chrono::steady_clock, just before EventLoop::Arrive: the
//         link port's read step, OD-470 (aw) N1)
//   to    the request of the node after the wait is handed to the link
//         (the same clock, first statement of RequestSender::Send)
//
// so it is the engine's own share of "edge to reaction" (E6) and of a motion
// branch's reaction (D7, D37; N6): arrival, judging, the run's steps and the
// node steps up to the send. Transport, the execution host and the device
// are not in it (the live suite, tests/latency, measures those end to end).
//
// Scenarios (one run unless stated; "bg" = background loops):
//   alone            the reacting branch only
//   background_loops the same run with --bg sibling branches, each an endless
//                    loop of --bg-len instant nodes (paced at the minimum
//                    background cycle, 10 ms)
//   several_runs     --runs other runs, each one such loop
//   background_and_runs  both
//   instant_chain_sibling  a sibling branch, first in child order, wakes on
//                    the same fact and runs --chain instant nodes (D37)
// Before every sample the Program clock is advanced by one background cycle,
// so every background loop is due at the instant the fact arrives (the
// worst case for the reacting branch). Program time is a fake clock (no
// sleep); only the two points above use the steady clock.
//
// Output: one results file (tests/latency/latency_results.py's schema) with
// n, p50, p95, p99 and max per scenario, in nanoseconds, and the raw
// samples. Usage:
//   program_engine_perf_reaction --out results.json [--samples 2000]
//     [--warmup 100] [--bg 8] [--bg-len 10] [--runs 4] [--chain 200]
//     [--machine NAME] [--commit SHA]

#include "engine_test_support.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
using Kind = LeafScript::Kind;

[[nodiscard]] std::int64_t SteadyNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// The link writer: stamps the hand-over, then records the request.
class TimedSender final : public RequestSender {
 public:
  std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &request, const std::optional<RunId> run,
                                               const manyforge::link::NodeAddressIn *) override {
    const std::int64_t at = SteadyNs();
    const auto &l1 = std::get<OutgoingRequest::L1>(request.frame);
    sent.push_back(Sent{at, next, run.value_or(0U), manyforge::link::EnumNameL1Request(l1.body.type)});
    return next++;
  }
  void SendRunCapacity(RunId, std::uint32_t, bool) override {}
  struct Sent {
    std::int64_t at;
    std::uint64_t request_id;
    std::uint64_t run;
    const char *arm;
  };
  std::uint64_t next{1U};
  std::vector<Sent> sent;
};

struct Options {
  std::string out;
  std::string machine;
  std::string commit{"unknown"};
  int samples{2000};
  int warmup{100};
  int bg{8};
  int bg_len{10};
  int runs{4};
  int chain{200};
};

struct Scenario {
  std::string figure;
  int bg{0};
  int runs{0};
  int chain{0};
};

[[nodiscard]] std::vector<NodeSpec> Chain(const std::string &prefix, const int length) {
  std::vector<NodeSpec> leaves;
  for (int i = 1; i <= length; ++i)
    leaves.push_back(Leaf(prefix + std::to_string(i)));
  return leaves;
}

[[nodiscard]] NodeSpec BackgroundLoop(const std::string &prefix, const int length) {
  return Repeat(prefix, -1, Sequence(prefix + "_s", Chain(prefix + "_", length)));
}

[[nodiscard]] NodeSpec ReactingRun(const Scenario &scenario, const int bg_len) {
  NodeSpec react = Sequence("react", {Leaf("edge"), Leaf("m")});
  NodeSpec cycle;
  if (scenario.chain > 0) {
    std::vector<NodeSpec> chain{Leaf("edge_chain")};
    for (auto &leaf : Chain("c", scenario.chain))
      chain.push_back(std::move(leaf));
    cycle = Parallel("p", "all", {Sequence("chain", std::move(chain)), std::move(react)});
  } else {
    cycle = std::move(react);
  }
  if (scenario.bg == 0)
    return Repeat("motion", -1, std::move(cycle));
  std::vector<NodeSpec> branches{Repeat("motion", -1, std::move(cycle))};
  for (int i = 1; i <= scenario.bg; ++i)
    branches.push_back(BackgroundLoop("bg" + std::to_string(i), bg_len));
  return Parallel("root", "all", std::move(branches));
}

[[noreturn]] void Fail(const std::string &figure, const std::string &what) {
  std::cerr << "perf_reaction: " << figure << ": " << what << "\n";
  std::exit(1);
}

[[nodiscard]] std::vector<std::int64_t> Measure(const Scenario &scenario, const Options &options) {
  Engine engine;
  TimedSender sender;
  engine.loop.AttachLink(LinkId::kExecutionHost, sender);
  const FactKey edge = RuleFact("edge");
  for (const char *waiter : {"edge", "edge_chain"}) {
    LeafScript script = Waits(Kind::kWaitFact);
    script.fact = edge;
    engine.leaves.scripts[waiter] = script;
  }
  engine.leaves.scripts["m"] = Waits(Kind::kWaitRequest);
  // N4: the subject the waits watch is declared before any run opens.
  SubjectDeclaration subject;
  subject.fact = manyforge::link::L1Fact::rule_state;
  subject.first = "edge";
  engine.Declare({subject});
  engine.Open(1, ReactingRun(scenario, options.bg_len));
  for (int run = 0; run < scenario.runs; ++run)
    engine.Open(static_cast<RunId>(run + 2),
                BackgroundLoop("other" + std::to_string(run + 2), options.bg_len));
  engine.Settle();
  if (!sender.sent.empty())
    Fail(scenario.figure, "a request was sent before the first fact");

  std::vector<std::int64_t> samples;
  samples.reserve(static_cast<std::size_t>(options.samples));
  for (int i = 0; i < options.warmup + options.samples; ++i) {
    engine.clock.Advance(kDefaultMinimumBackgroundCycle);
    const std::size_t before = sender.sent.size();
    // The fact's frame is built before the clock is read: the figure starts
    // where the link port hands a read frame on (Admit, Arrive).
    const HeldEvent fact = FactFrameOf(LinkId::kExecutionHost, "rule_state", {{"rule_id", CanonicalValue("edge")}},
                                       {{"installed", CanonicalValue(true)},
                                        {"sequence", CanonicalValue(static_cast<double>(i))},
                                        {"state", CanonicalValue("tripped")}});
    const std::int64_t posted = SteadyNs();
    Deliver(engine.loop, fact);
    while (sender.sent.size() == before)
      if (!engine.loop.Turn())
        Fail(scenario.figure, "the loop settled without the reacting request");
    const TimedSender::Sent reaction = sender.sent.back();
    if (reaction.run != 1U)
      Fail(scenario.figure, "a request of another run was sent");
    engine.Settle();
    Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, reaction.request_id, reaction.arm));
    engine.Settle();
    if (sender.sent.size() != before + 1U)
      Fail(scenario.figure, "more than one request per fact");
    if (i >= options.warmup)
      samples.push_back(reaction.at - posted);
  }
  return samples;
}

[[nodiscard]] std::int64_t Rank(const std::vector<std::int64_t> &sorted, const double q) {
  // Nearest rank, as latency_results.py.
  const auto n = sorted.size();
  auto k = static_cast<std::size_t>(std::ceil(q * static_cast<double>(n)));
  k = std::clamp<std::size_t>(k, 1U, n);
  return sorted[k - 1U];
}

[[nodiscard]] int Int(const char *text) { return std::atoi(text); }

}  // namespace

int main(int argc, char **argv) {
  Options options;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string key = argv[i];
    const char *value = argv[i + 1];
    if (key == "--out") options.out = value;
    else if (key == "--machine") options.machine = value;
    else if (key == "--commit") options.commit = value;
    else if (key == "--samples") options.samples = Int(value);
    else if (key == "--warmup") options.warmup = Int(value);
    else if (key == "--bg") options.bg = Int(value);
    else if (key == "--bg-len") options.bg_len = Int(value);
    else if (key == "--runs") options.runs = Int(value);
    else if (key == "--chain") options.chain = Int(value);
    else {
      std::cerr << "unknown option " << key << "\n";
      return 2;
    }
  }
  if (options.out.empty() || options.samples < 1 || options.warmup < 0) {
    std::cerr << "usage: program_engine_perf_reaction --out FILE [--samples N] ...\n";
    return 2;
  }
  if (options.machine.empty()) {
    char host[256] = {};
    gethostname(host, sizeof host - 1);
    options.machine = host;
  }
  const std::vector<Scenario> scenarios{
      {"engine.alone", 0, 0, 0},
      {"engine.background_loops", options.bg, 0, 0},
      {"engine.several_runs", 0, options.runs, 0},
      {"engine.background_and_runs", options.bg, options.runs, 0},
      {"engine.instant_chain_sibling", 0, 0, options.chain},
  };
  std::vector<std::pair<std::string, std::vector<std::int64_t>>> measured;
  for (const auto &scenario : scenarios)
    measured.emplace_back(scenario.figure, Measure(scenario, options));
  std::string figures;
  for (auto &[figure, samples] : measured) {
    const Scenario scenario{figure, 0, 0, 0};
    std::vector<std::int64_t> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    char line[256];
    std::snprintf(line, sizeof line, "%-30s n=%zu p50=%.1fus p95=%.1fus p99=%.1fus max=%.1fus\n",
                  scenario.figure.c_str(), sorted.size(), Rank(sorted, 0.50) / 1e3,
                  Rank(sorted, 0.95) / 1e3, Rank(sorted, 0.99) / 1e3, sorted.back() / 1e3);
    std::cout << line;
    std::string raw;
    for (const auto value : samples)
      raw += (raw.empty() ? "" : ",") + std::to_string(value);
    figures += std::string(figures.empty() ? "" : ",\n") + "    \"" + scenario.figure +
               "\": {\"unit\": \"ns\", \"n\": " + std::to_string(sorted.size()) +
               ", \"p50\": " + std::to_string(Rank(sorted, 0.50)) +
               ", \"p95\": " + std::to_string(Rank(sorted, 0.95)) +
               ", \"p99\": " + std::to_string(Rank(sorted, 0.99)) +
               ", \"max\": " + std::to_string(sorted.back()) +
               ", \"attempts\": " + std::to_string(sorted.size()) +
               ", \"failed\": 0, \"samples_ns\": [" + raw + "]}";
  }
  std::ofstream out(options.out);
  out << "{\n  \"schema\": \"manyforge.latency_results.v1\",\n"
      << "  \"suite\": \"program_engine_perf_reaction\",\n"
      << "  \"release\": \"engine\",\n"
      << "  \"machine\": \"" << options.machine << "\",\n"
      << "  \"commit\": \"" << options.commit << "\",\n"
      << "  \"condition\": \"in_process bg=" << options.bg << " bg_len=" << options.bg_len
      << " runs=" << options.runs << " chain=" << options.chain << "\",\n"
      << "  \"figures\": {\n" << figures << "\n  }\n}\n";
  if (!out)
    Fail("output", "cannot write " + options.out);
  return 0;
}
