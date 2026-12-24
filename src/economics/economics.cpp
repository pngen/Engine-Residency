#include "detail/internal.hpp"

#include <algorithm>
#include <cstdint>

namespace engine_residency {
namespace detail {

RecoveryCost aggregate_recovery_cost(std::vector<CostComponent> components,
                                     RecoveryAction action,
                                     const std::string& aggregation_model) {
  RecoveryCost cost;
  cost.action = action;
  cost.components = std::move(components);
  cost.aggregation_model = aggregation_model;
  cost.provenance = Provenance::ESTIMATED;

  std::uint64_t total = 0;
  std::uint64_t critical_path = 0;
  bool all_measured = !cost.components.empty();
  bool any_unknown = cost.components.empty();

  for (const auto& c : cost.components) {
    const std::uint64_t eff = c.effective_ns();
    if (c.provenance != Provenance::MEASURED || c.measured_ns == 0) all_measured = false;
    if (c.provenance == Provenance::UNKNOWN || eff == 0) any_unknown = true;
    critical_path = std::max(critical_path, eff);
    // Saturate instead of wrapping around.
    total = total > (static_cast<std::uint64_t>(-1) - eff) ? static_cast<std::uint64_t>(-1) : total + eff;
  }

  if (aggregation_model == "SEQUENTIAL") {
    cost.total_ns = total;
  } else if (aggregation_model == "PARALLEL_CRITICAL_PATH") {
    cost.total_ns = critical_path;
  } else {
    // Unknown aggregation model: leave total unset (0), signalled as invalid.
    cost.total_ns = 0;
    cost.provenance = Provenance::UNKNOWN;
    return cost;
  }
  cost.parallel_best_ns = critical_path;
  // A sum is as trustworthy as its weakest part.
  cost.provenance = any_unknown ? Provenance::UNKNOWN : all_measured ? Provenance::MEASURED : Provenance::ESTIMATED;
  return cost;
}

CostComparison compare_recovery_costs(const std::vector<RecoveryCost>& alternatives) {
  CostComparison cmp;
  cmp.alternatives = alternatives;
  // An alternative with an unknown cost is not known to be the cheapest.
  int best = -1;
  for (std::size_t i = 0; i < alternatives.size(); ++i) {
    const RecoveryCost& b = alternatives[i];
    if (!b.is_valid() || b.provenance == Provenance::UNKNOWN) continue;
    // Prefer the lower total; tie-break by action, then by position.
    if (best < 0 || b.total_ns < alternatives[static_cast<std::size_t>(best)].total_ns ||
        (b.total_ns == alternatives[static_cast<std::size_t>(best)].total_ns &&
         static_cast<int>(b.action) < static_cast<int>(alternatives[static_cast<std::size_t>(best)].action))) best = static_cast<int>(i);
  }
  cmp.selected_index = best;
  if (best >= 0) cmp.selection_reason = "lowest total cost alternative at index " + std::to_string(best);
  else cmp.selection_reason = alternatives.empty() ? "no alternatives supplied" : "no alternative has a known cost";
  return cmp;
}

bool validate_dependency_generation_is_monotonic(
    const std::vector<std::uint64_t>& generations) {
  for (std::size_t i = 1; i < generations.size(); ++i) {
    if (generations[i] < generations[i - 1]) return false;
  }
  return true;
}

}  // namespace detail
}  // namespace engine_residency
