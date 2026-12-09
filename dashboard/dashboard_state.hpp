#pragma once
// Backend logic of the Synql dashboard (no HTTP in here, so it can be unit-tested):
// a session with N replicas (2..8), plain SQL on any replica, delta sync between any pair
// or full anti-entropy between all replicas, and the data the web page renders.

#include "synql/replica.hpp"
#include "synql/scenarios.hpp"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace synql_dashboard {

using json = nlohmann::json;

struct Config {
    std::vector<std::string> replicas{"A", "B"};
    std::string schema = "contest"; // "contest" (paper example) or "shop"
    bool atomic = false;            // Replica(..., atomic_txn)
};

constexpr size_t kMinReplicas = 2;
constexpr size_t kMaxReplicas = 8;

// Split a block of SQL on ';' outside '...' / "..." literals and comments. Statements that contain
// nothing but whitespace/comments are dropped.
std::vector<std::string> split_statements(const std::string& sql);

// "A, B;C" -> {"A","B","C"}  (separators: comma, semicolon, whitespace)
std::vector<std::string> parse_replica_ids(const std::string& text);

// Compact JSON that never throws on invalid UTF-8 (replaced instead).
std::string dump_json(const json& j);

class DashboardState {
public:
    // work_dir: where the replicas' .db files live (default: a fresh temporary directory, removed on exit).
    // Throws std::invalid_argument if cfg is invalid.
    explicit DashboardState(Config cfg = {}, std::filesystem::path work_dir = {});
    ~DashboardState();

    DashboardState(const DashboardState&) = delete;
    DashboardState& operator=(const DashboardState&) = delete;

    // Every method returns the full page state. User mistakes (bad replica id, SQL error, constraint
    // violation...) are reported in the "logs" array of the result, not thrown. Only a JSON field with
    // the wrong type throws (nlohmann::json::exception); the HTTP layer turns that into a 400.
    json state();
    json configure(const json& body);     // {replicas: ["A","B"] | "A,B", schema, atomic}  -> fresh replicas
    json add_replica(const json& body);   // {id?}                                           -> keeps the others
    json run_sql(const json& body);       // {target, sql, transaction?}
    json sync(const json& body);          // {mode: push|both|all, from?, to?}
    json load_scenario(const json& body); // {index}  (contest schema only; uses the first two replicas)
    json reset(const json& body = json::object());

    // For tests
    const Config& config() const { return cfg_; }
    synql::Replica* replica(const std::string& id);

private:
    struct Entry {
        std::string id;
        std::unique_ptr<synql::Replica> rep;
    };
    struct LogEntry {
        bool error;
        std::string msg;
    };

    Config cfg_;
    std::filesystem::path root_;
    std::filesystem::path cur_dir_;
    bool own_root_ = false;
    unsigned generation_ = 0;
    std::vector<Entry> replicas_;
    std::vector<synql::Scenario> scenarios_;
    std::vector<LogEntry> logs_;
    json last_result_; // result table of the last SELECT (null if none)

    void build(const Config& cfg);
    void note(const std::string& msg, bool error = false);
    Entry* find(const std::string& id);
};

} // namespace synql_dashboard
