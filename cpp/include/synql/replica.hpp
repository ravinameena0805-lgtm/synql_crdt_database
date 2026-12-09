#pragma once

#include "synql/schema.hpp"
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace synql {

using json = nlohmann::json;

class IntegrityError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct Timestamp {
    int64_t counter = 0;
    std::string replica;

    bool operator<(const Timestamp& o) const {
        return std::tie(counter, replica) < std::tie(o.counter, o.replica);
    }
    bool operator>(const Timestamp& o) const { return o < *this; }
    bool operator==(const Timestamp& o) const {
        return counter == o.counter && replica == o.replica;
    }
    bool operator!=(const Timestamp& o) const { return !(*this == o); }

    std::string str() const { return std::to_string(counter) + "@" + replica; }
    static Timestamp parse(const std::string& label);
};

// (relation, tid)
using TupleKey = std::pair<std::string, std::string>;

struct TupleKeyCompare {
    bool operator()(const TupleKey& a, const TupleKey& b) const {
        if (a.first != b.first) return a.first < b.first;
        return Timestamp::parse(a.second) < Timestamp::parse(b.second);
    }
};

struct Register {
    json value;
    std::string ts;
};

struct TupleState {
    int64_t flag = 0;
    std::optional<std::string> txn;
    std::unordered_map<std::string, Register> fields;
};

using StateMap = std::map<TupleKey, TupleState>;
using KeySet = std::set<TupleKey>;
using RowMap = std::map<std::string, json>;

// Result of a SELECT with the columns in the order the query produced them
// (RowMap is a std::map, so it sorts its keys alphabetically).
struct QueryTable {
    std::vector<std::string> columns;
    std::vector<std::vector<json>> rows;
};

class Replica;

class TransactionGuard {
public:
    explicit TransactionGuard(Replica& replica);
    ~TransactionGuard() noexcept(false);

    TransactionGuard(const TransactionGuard&) = delete;
    TransactionGuard& operator=(const TransactionGuard&) = delete;

private:
    Replica& replica_;
    int uncaught_on_enter_;
    bool active_ = true;
};

class Replica {
public:
    Replica(const std::string& path, const std::string& rid, Schema schema, bool atomic_txn = false);
    ~Replica();

    Replica(const Replica&) = delete;
    Replica& operator=(const Replica&) = delete;

    const std::string& rid() const { return rid_; }
    const Schema& schema() const { return schema_; }

    // Direct CRDT operations
    std::string insert(const std::string& rel, const std::unordered_map<std::string, json>& values);
    void remove(const std::string& rel, const std::string& tid, bool cascaded_ok = false);
    void update(const std::string& rel, const std::string& tid, const std::string& field, const json& value);

    // SQL layer
    int64_t execute(const std::string& sql, const std::vector<json>& params = {});
    std::vector<RowMap> query(const std::string& sql, const std::vector<json>& params = {});
    QueryTable query_table(const std::string& sql, const std::vector<json>& params = {});
    TransactionGuard transaction();
    void flush();

    // Synchronization
    std::vector<json> local_log();
    void push(Replica& other);
    void receive(const std::vector<json>& deltas);
    json full_delta();

    // Inspection
    std::vector<RowMap> replicated_rows();
    std::vector<RowMap> rows(const std::string& rel);
    std::vector<std::tuple<std::string, std::string, std::vector<std::pair<std::string, json>>>> view();
    std::optional<std::string> find(const std::string& rel, const std::unordered_map<std::string, json>& where);
    int64_t flag(const std::string& rel, const std::string& tid);
    json dump_state();
    std::unordered_map<std::string, int64_t> txn_stats();

private:
    friend class TransactionGuard;

    std::string rid_;
    Schema schema_;
    bool atomic_txn_;
    sqlite3* db_ = nullptr;

    std::optional<std::string> cur_txn_;
    std::vector<json> batch_tuples_;
    bool batch_ = false;
    int deferred_ = 0; // nesting depth of live TransactionGuards

    void init_tables();
    static std::vector<std::string> capture_triggers(const Relation& rel);

    int64_t clock();
    std::string tick();
    void observe(const std::string& label);

    StateMap state();
    void merge(const json& delta);

    KeySet compute(const StateMap& st);
    KeySet compute_base(const StateMap& st, const KeySet& excluded = {});

    bool live_referencer(const StateMap& st, const TupleKey& key, const std::optional<TupleKey>& exclude = std::nullopt);
    std::vector<TupleKey> abort_targets(const std::string& rel,
                                        const std::unordered_map<std::string, json>& values,
                                        bool all_fks = false);
    void compensate(StateMap& st, const KeySet& comp, const std::vector<TupleKey>& targets,
                    json& delta, bool only_if_referenced,
                    const std::optional<TupleKey>& exclude = std::nullopt);

    void check(const StateMap& st, const KeySet& comp, const std::string& rel,
               const std::unordered_map<std::string, json>& values,
               const std::optional<TupleKey>& ignore = std::nullopt);
    void commit(const json& delta);
    void materialize();

    void exec_raw(const std::string& sql);
};

void sync(Replica& a, Replica& b);

} // namespace synql