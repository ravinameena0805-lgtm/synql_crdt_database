#pragma once
#include "mini_test.hpp"
#include "synql/replica.hpp"
#include "synql/schema.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <random>
#include <sstream>

namespace testutil {

namespace fs = std::filesystem;
using synql::json;
using synql::Replica;

// A temporary directory that owns the replicas created in it (removed when the test ends).
class Env {
public:
    Env() {
        std::random_device rd;
        std::ostringstream n;
        n << std::hex << rd() << rd();
        dir = fs::temp_directory_path() / ("synql_test_" + n.str());
        fs::create_directories(dir);
    }
    ~Env() {
        reps.clear(); // close the databases first
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    Env(const Env&) = delete;
    Env& operator=(const Env&) = delete;

    Replica& mk(const std::string& rid, bool atomic = false) { return mk_with(rid, synql::contest_schema(), atomic); }
    Replica& mk_with(const std::string& rid, synql::Schema schema, bool atomic = false) {
        reps.push_back(std::make_unique<Replica>((dir / (rid + ".db")).string(), rid, std::move(schema), atomic));
        return *reps.back();
    }
    std::string path(const std::string& file) const { return (dir / file).string(); }

    fs::path dir;
    std::vector<std::unique_ptr<Replica>> reps;
};

using ViewRow = std::tuple<std::string, std::string, std::vector<std::pair<std::string, json>>>;

inline std::vector<ViewRow> rels(Replica& r, const std::string& rel) {
    std::vector<ViewRow> out;
    for (auto& v : r.view()) {
        if (std::get<0>(v) == rel) out.push_back(v);
    }
    return out;
}
inline const std::string& tid_of(const ViewRow& v) { return std::get<1>(v); }
inline const json& first_value(const ViewRow& v) { return std::get<2>(v).front().second; }

inline size_t count(Replica& r, const std::string& rel) { return r.rows(rel).size(); }

inline std::vector<std::string> names_of(Replica& r, const std::string& rel) { // sorted values of the first field
    std::vector<std::string> out;
    for (auto& v : rels(r, rel)) out.push_back(first_value(v).get<std::string>());
    std::sort(out.begin(), out.end());
    return out;
}

// all-pairs full-state exchange, twice: the "final anti-entropy rounds" of the reference tests
inline void anti_entropy(std::vector<Replica*>& reps) {
    for (int round = 0; round < 2; ++round) {
        for (auto* a : reps) {
            for (auto* b : reps) {
                if (a != b) a->receive({b->full_delta()});
            }
        }
    }
}

template <typename T>
const T& pick(std::mt19937& rng, const std::vector<T>& v) {
    return v[std::uniform_int_distribution<size_t>(0, v.size() - 1)(rng)];
}
inline bool chance(std::mt19937& rng, double p) { return std::uniform_real_distribution<double>(0.0, 1.0)(rng) < p; }

} // namespace testutil
