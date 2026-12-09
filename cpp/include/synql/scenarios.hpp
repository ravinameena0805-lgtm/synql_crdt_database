#pragma once

#include "synql/replica.hpp"
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace synql {

struct Scenario {
    std::string name;
    std::string description;
    std::function<void(Replica&, Replica&)> setup;
};

std::vector<Scenario> all_scenarios();

} // namespace synql