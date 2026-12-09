#include "synql/workload.hpp"
#include <algorithm>
#include <array>

namespace synql {

namespace {

constexpr std::array<const char*, 3> NAMES = {"a", "b", "c"};

std::vector<int64_t> ids(Replica& r, const std::string& rel) {
    std::vector<int64_t> out;
    for (const auto& row : r.rows(rel)) {
        out.push_back(row.at("id").get<int64_t>());
    }
    return out;
}

template <typename T>
const T& choice(std::mt19937& rng, const std::vector<T>& v) {
    std::uniform_int_distribution<size_t> dist(0, v.size() - 1);
    return v[dist(rng)];
}

const char* choice_name(std::mt19937& rng) {
    std::uniform_int_distribution<size_t> dist(0, NAMES.size() - 1);
    return NAMES[dist(rng)];
}

} // namespace

void random_transaction(std::mt19937& rng, Replica& r) {
    static const std::vector<std::string> kinds = {
        "enrol", "contest_game", "player", "delete_contest", "enrol_existing"
    };
    const std::string& kind = choice(rng, kinds);

    try {
        auto tx = r.transaction();
        if (kind == "enrol") {
            int64_t p = r.execute("INSERT INTO player(name) VALUES(?)", {choice_name(rng)});
            int64_t c = r.execute("INSERT INTO contest(name) VALUES(?)", {choice_name(rng)});
            r.execute("INSERT INTO enrolled(player, contest) VALUES(?,?)", {p, c});
        } else if (kind == "contest_game") {
            int64_t c = r.execute("INSERT INTO contest(name) VALUES(?)", {choice_name(rng)});
            r.execute("INSERT INTO game(contest) VALUES(?)", {c});
        } else if (kind == "player") {
            r.execute("INSERT INTO player(name) VALUES(?)", {choice_name(rng)});
        } else if (kind == "delete_contest") {
            auto cids = ids(r, "contest");
            if (!cids.empty()) {
                r.execute("DELETE FROM contest WHERE id = ?", {choice(rng, cids)});
            }
        } else if (kind == "enrol_existing") {
            auto cids = ids(r, "contest");
            auto pids = ids(r, "player");
            if (!cids.empty() && !pids.empty()) {
                int64_t c = choice(rng, cids);
                r.execute("INSERT INTO enrolled(player, contest) VALUES(?,?)", {choice(rng, pids), c});
                r.execute("INSERT INTO game(contest) VALUES(?)", {c});
            }
        }
    } catch (const IntegrityError&) {
        // Expected on constraint conflicts
    }
}

void run_workload(std::mt19937& rng, std::vector<Replica*>& reps, int steps, double merge_prob) {
    if (reps.empty()) return; // reps.size() - 1 would underflow below
    std::uniform_real_distribution<double> prob(0.0, 1.0);
    std::uniform_int_distribution<size_t> idx_dist(0, reps.size() - 1);

    for (int s = 0; s < steps; ++s) {
        random_transaction(rng, *reps[idx_dist(rng)]);
        if (prob(rng) < merge_prob && reps.size() >= 2) {
            size_t i = idx_dist(rng);
            size_t j = idx_dist(rng);
            while (j == i) j = idx_dist(rng);
            reps[i]->receive({reps[j]->full_delta()});
        }
    }

    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < reps.size(); ++i) {
            for (size_t j = 0; j < reps.size(); ++j) {
                if (i != j) {
                    reps[i]->receive({reps[j]->full_delta()});
                }
            }
        }
    }
}

} // namespace synql