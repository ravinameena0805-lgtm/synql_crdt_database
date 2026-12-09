#pragma once

#include "synql/replica.hpp"
#include <memory>
#include <random>
#include <vector>

namespace synql {

void random_transaction(std::mt19937& rng, Replica& r);
void run_workload(std::mt19937& rng, std::vector<Replica*>& reps, int steps = 40, double merge_prob = 0.2);

} // namespace synql