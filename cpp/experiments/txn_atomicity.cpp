// Impact of transaction-aware grouping: default policy vs all-or-nothing (atomic_txn).
// Port of experiments/txn_atomicity.py.   Run:  ./build/txn_atomicity [seeds]
#include "synql/workload.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <random>
#include <sstream>

using namespace synql;
namespace fs = std::filesystem;

int main(int argc, char** argv) {
    const int seeds = argc > 1 ? std::atoi(argv[1]) : 60;
    if (seeds < 1) {
        std::cerr << "usage: txn_atomicity [number of seeds >= 1]\n";
        return 1;
    }

    std::random_device rd;
    std::ostringstream suffix;
    suffix << std::hex << rd() << rd();
    const fs::path root = fs::temp_directory_path() / ("synql_exp_" + suffix.str());
    fs::create_directories(root);

    std::printf("%d random runs, 3 replicas, 40 concurrent multi-statement transactions each\n\n", seeds);
    std::printf("%-10s%10s%18s%14s%17s%13s%8s\n", "policy", "converged", "multi-tuple txns", "partial txns",
                "tuples inserted", "tuples kept", "kept %");

    for (bool atomic : {false, true}) {
        int conv = 0;
        long multi = 0, partial = 0, ins = 0, kept = 0;
        for (int seed = 0; seed < seeds; ++seed) {
            const fs::path dir = root / (std::string(atomic ? "atomic_" : "default_") + std::to_string(seed));
            fs::create_directories(dir);
            Replica A((dir / "A.db").string(), "A", contest_schema(), atomic);
            Replica B((dir / "B.db").string(), "B", contest_schema(), atomic);
            Replica C((dir / "C.db").string(), "C", contest_schema(), atomic);
            std::vector<Replica*> reps = {&A, &B, &C};
            std::mt19937 rng(static_cast<unsigned>(seed));
            run_workload(rng, reps);
            if (A.dump_state() == B.dump_state() && B.dump_state() == C.dump_state() &&
                A.view() == B.view() && B.view() == C.view()) {
                ++conv;
            }
            auto s = A.txn_stats();
            multi += s["multi_tuple_transactions"];
            partial += s["partial_transactions"];
            ins += s["tuples_inserted"];
            kept += s["tuples_kept"];
        }
        const double pct = ins ? 100.0 * static_cast<double>(kept) / static_cast<double>(ins) : 0.0;
        const std::string conv_str = std::to_string(conv) + "/" + std::to_string(seeds);
        std::printf("%-10s%10s%18ld%14ld%17ld%13ld%7.1f%%\n", atomic ? "atomic" : "default", conv_str.c_str(), multi, partial,
                    ins, kept, pct);
    }

    std::error_code ec;
    fs::remove_all(root, ec);
    return 0;
}
