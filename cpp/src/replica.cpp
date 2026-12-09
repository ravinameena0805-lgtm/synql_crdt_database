#include "synql/replica.hpp"
#include <algorithm>
#include <exception>
#include <unordered_set>

namespace synql {

namespace {

class Stmt {
public:
    Stmt(sqlite3* db, const std::string& sql) : db_(db) {
        const char* tail = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt_, &tail) != SQLITE_OK) {
            std::string err = sqlite3_errmsg(db_);
            if (err.find("UNIQUE constraint failed") != std::string::npos ||
                err.find("ABORT") != std::string::npos ||
                err.find("constraint failed") != std::string::npos) {
                throw IntegrityError(err);
            }
            throw std::runtime_error("SQLite prepare error: " + err + " | SQL: " + sql);
        }
        if (!stmt_) {
            throw std::invalid_argument("Empty SQL statement");
        }
        // sqlite3_prepare_v2 compiles only the FIRST statement and silently ignores the rest, which would
        // lose data (execute("INSERT ...; INSERT ...") applied just one). Python's sqlite3 refuses it.
        if (tail && *tail) {
            sqlite3_stmt* extra = nullptr;
            int rc = sqlite3_prepare_v2(db_, tail, -1, &extra, nullptr); // whitespace/comments only -> OK + null
            if (extra) sqlite3_finalize(extra);
            if (rc != SQLITE_OK || extra) {
                sqlite3_finalize(stmt_);
                stmt_ = nullptr;
                throw std::invalid_argument("You can only execute one statement at a time.");
            }
        }
    }

    ~Stmt() {
        if (stmt_) sqlite3_finalize(stmt_);
    }

    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    void bind_int(int idx, int64_t val) {
        sqlite3_bind_int64(stmt_, idx, val);
    }

    void bind_text(int idx, const std::string& val) {
        sqlite3_bind_text(stmt_, idx, val.c_str(), static_cast<int>(val.size()), SQLITE_TRANSIENT);
    }

    void bind_null(int idx) {
        sqlite3_bind_null(stmt_, idx);
    }

    void bind_json(int idx, const json& val) {
        if (val.is_null()) {
            bind_null(idx);
        } else if (val.is_boolean()) {
            bind_int(idx, val.get<bool>() ? 1 : 0);
        } else if (val.is_number_integer()) {
            bind_int(idx, val.get<int64_t>());
        } else if (val.is_number_float()) {
            sqlite3_bind_double(stmt_, idx, val.get<double>());
        } else if (val.is_string()) {
            bind_text(idx, val.get<std::string>());
        } else {
            bind_text(idx, val.dump());
        }
    }

    bool step() {
        int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        std::string err = sqlite3_errmsg(db_);
        if (rc == SQLITE_CONSTRAINT ||
            err.find("constraint failed") != std::string::npos ||
            err.find("id is a local identifier") != std::string::npos) {
            throw IntegrityError(err);
        }
        throw std::runtime_error("SQLite step error: " + err);
    }

    int64_t col_int(int col) const { return sqlite3_column_int64(stmt_, col); }

    std::string col_text(int col) const {
        const unsigned char* p = sqlite3_column_text(stmt_, col);
        return p ? reinterpret_cast<const char*>(p) : "";
    }

    bool col_is_null(int col) const {
        return sqlite3_column_type(stmt_, col) == SQLITE_NULL;
    }

    json col_json(int col) const {
        switch (sqlite3_column_type(stmt_, col)) {
            case SQLITE_INTEGER: return sqlite3_column_int64(stmt_, col);
            case SQLITE_FLOAT:   return sqlite3_column_double(stmt_, col);
            case SQLITE_TEXT:    return col_text(col);
            case SQLITE_NULL:    return nullptr;
            default:             return col_text(col);
        }
    }

    int col_count() const { return sqlite3_column_count(stmt_); }
    std::string col_name(int col) const { return sqlite3_column_name(stmt_, col); }

private:
    sqlite3* db_;
    sqlite3_stmt* stmt_ = nullptr;
};

// Best-effort ROLLBACK that never throws. SQLite may already have rolled the
// transaction back by itself (e.g. SQLITE_FULL / SQLITE_NOMEM), in which case an
// explicit ROLLBACK reports "no transaction is active" and would otherwise mask
// the original exception we are in the middle of propagating.
void rollback_quiet(sqlite3* db) noexcept {
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
}

} // namespace

Timestamp Timestamp::parse(const std::string& label) {
    auto pos = label.find('@');
    if (pos == std::string::npos) {
        throw std::invalid_argument("Invalid timestamp label: " + label);
    }
    return Timestamp{std::stoll(label.substr(0, pos)), label.substr(pos + 1)};
}

void sync(Replica& a, Replica& b) {
    a.push(b);
    b.push(a);
}

// ------------------------------------------------------------ TransactionGuard
TransactionGuard::TransactionGuard(Replica& replica)
    : replica_(replica), uncaught_on_enter_(std::uncaught_exceptions()) {
    ++replica_.deferred_;
}

TransactionGuard::~TransactionGuard() noexcept(false) {
    if (!active_) return;
    active_ = false;

    // Nested guards: only the outermost one commits or rolls back, otherwise an
    // inner guard would flush early and silently break the outer one's atomicity.
    if (--replica_.deferred_ > 0) return;

    if (std::uncaught_exceptions() > uncaught_on_enter_) {
        // Unwinding because of an exception: discard the captured changes and
        // rebuild the user tables from the replicated state. We must not let a
        // second exception escape here (that would call std::terminate).
        try {
            replica_.exec_raw("DELETE FROM _synql_capture");
            replica_.materialize();
        } catch (...) {
        }
    } else {
        replica_.flush();
    }
}

// --------------------------------------------------------------------- Replica
Replica::Replica(const std::string& path, const std::string& rid, Schema schema, bool atomic_txn)
    : rid_(rid), schema_(std::move(schema)), atomic_txn_(atomic_txn) {
    if (rid_.find('@') != std::string::npos) {
        throw std::invalid_argument("Replica id cannot contain '@'");
    }
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
        std::string err = db_ ? sqlite3_errmsg(db_) : "Failed to open SQLite DB";
        if (db_) sqlite3_close(db_);
        throw std::runtime_error(err);
    }
    try {
        exec_raw("PRAGMA foreign_keys=OFF");
        init_tables();
        flush();
        materialize();
    } catch (...) {
        // The destructor does not run when a constructor throws, so release the
        // handle here (e.g. when the file exists but is not an SQLite database).
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}

Replica::~Replica() {
    if (db_) {
        sqlite3_close(db_);
    }
}

void Replica::exec_raw(const std::string& sql) {
    char* err_msg = nullptr;
    int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &err_msg);
    if (rc != SQLITE_OK) {
        std::string err = err_msg ? err_msg : "Unknown SQLite error";
        sqlite3_free(err_msg);
        if (rc == SQLITE_CONSTRAINT || err.find("constraint failed") != std::string::npos) {
            throw IntegrityError(err);
        }
        throw std::runtime_error("SQLite exec error: " + err);
    }
}

void Replica::init_tables() {
    exec_raw(R"SQL(
        CREATE TABLE IF NOT EXISTS _synql_meta(key TEXT PRIMARY KEY, value TEXT);
        CREATE TABLE IF NOT EXISTS _synql_tuple(rel TEXT, tid TEXT, flag INTEGER NOT NULL DEFAULT 0, txn TEXT,
                                                PRIMARY KEY(rel, tid));
        CREATE TABLE IF NOT EXISTS _synql_field(rel TEXT, tid TEXT, field TEXT, value TEXT, ts TEXT,
                                                PRIMARY KEY(rel, tid, field));
        CREATE TABLE IF NOT EXISTS _synql_map(rel TEXT, tid TEXT, local_id INTEGER, PRIMARY KEY(rel, tid));
        CREATE TABLE IF NOT EXISTS _synql_log(seq INTEGER PRIMARY KEY AUTOINCREMENT, delta TEXT);
        CREATE TABLE IF NOT EXISTS _synql_peer(peer TEXT PRIMARY KEY, sent INTEGER);
        CREATE TABLE IF NOT EXISTS _synql_capture(seq INTEGER PRIMARY KEY AUTOINCREMENT, op TEXT,
                                                  rel TEXT, local_id INTEGER, data TEXT);
        INSERT OR IGNORE INTO _synql_meta VALUES('clock', '0');
        INSERT OR IGNORE INTO _synql_meta VALUES('capturing', '1');
    )SQL");

    for (const auto& rel : schema_.ordered()) {
        exec_raw(rel.ddl());
        for (const auto& trg : capture_triggers(rel)) {
            exec_raw(trg);
        }
    }
}

std::vector<std::string> Replica::capture_triggers(const Relation& rel) {
    const std::string& n = rel.name;
    const std::string on = "WHEN (SELECT value FROM _synql_meta WHERE key='capturing')='1'";
    auto obj = [&](const std::string& row) {
        std::string s = "json_object(";
        for (size_t i = 0; i < rel.fields.size(); ++i) {
            if (i > 0) s += ",";
            s += "'" + rel.fields[i] + "'," + row + ".\"" + rel.fields[i] + "\"";
        }
        s += ")";
        return s;
    };

    return {
        "CREATE TRIGGER IF NOT EXISTS \"_synql_i_" + n + "\" AFTER INSERT ON \"" + n + "\" " + on +
            " BEGIN INSERT INTO _synql_capture(op,rel,local_id,data) VALUES('I','" + n + "',NEW.id," + obj("NEW") + "); END",
        "CREATE TRIGGER IF NOT EXISTS \"_synql_u_" + n + "\" AFTER UPDATE ON \"" + n + "\" " + on +
            " BEGIN INSERT INTO _synql_capture(op,rel,local_id,data) VALUES('U','" + n + "',OLD.id," + obj("NEW") + "); END",
        "CREATE TRIGGER IF NOT EXISTS \"_synql_d_" + n + "\" AFTER DELETE ON \"" + n + "\" " + on +
            " BEGIN INSERT INTO _synql_capture(op,rel,local_id,data) VALUES('D','" + n + "',OLD.id,NULL); END",
        "CREATE TRIGGER IF NOT EXISTS \"_synql_id_" + n + "\" BEFORE UPDATE OF id ON \"" + n + "\" " +
            "WHEN NEW.id <> OLD.id AND (SELECT value FROM _synql_meta WHERE key='capturing')='1' " +
            "BEGIN SELECT RAISE(ABORT, 'id is a local identifier and cannot be updated'); END"
    };
}

// ----------------------------------------------------------------------- clock
int64_t Replica::clock() {
    Stmt s(db_, "SELECT value FROM _synql_meta WHERE key='clock'");
    s.step();
    return std::stoll(s.col_text(0));
}

std::string Replica::tick() {
    int64_t c = clock() + 1;
    Stmt s(db_, "UPDATE _synql_meta SET value=? WHERE key='clock'");
    s.bind_text(1, std::to_string(c));
    s.step();
    return std::to_string(c) + "@" + rid_;
}

void Replica::observe(const std::string& label) {
    int64_t c = Timestamp::parse(label).counter;
    if (c > clock()) {
        Stmt s(db_, "UPDATE _synql_meta SET value=? WHERE key='clock'");
        s.bind_text(1, std::to_string(c));
        s.step();
    }
}

// ---------------------------------------------------- replicated state / merge
StateMap Replica::state() {
    StateMap st;
    {
        Stmt s(db_, "SELECT rel, tid, flag, txn FROM _synql_tuple");
        while (s.step()) {
            TupleState ts;
            ts.flag = s.col_int(2);
            if (!s.col_is_null(3)) {
                ts.txn = s.col_text(3);
            }
            st[{s.col_text(0), s.col_text(1)}] = std::move(ts);
        }
    }
    {
        Stmt s(db_, "SELECT rel, tid, field, value, ts FROM _synql_field");
        while (s.step()) {
            TupleKey k{s.col_text(0), s.col_text(1)};
            st[k].fields[s.col_text(2)] = Register{json::parse(s.col_text(3)), s.col_text(4)};
        }
    }

    StateMap complete;
    for (auto& [k, t] : st) {
        if (!schema_.contains(k.first)) continue;
        const auto& expected_fields = schema_[k.first].fields;
        if (t.fields.size() == expected_fields.size()) {
            bool all_present = true;
            for (const auto& f : expected_fields) {
                if (!t.fields.count(f)) {
                    all_present = false;
                    break;
                }
            }
            if (all_present) {
                complete.emplace(k, std::move(t));
            }
        }
    }
    return complete;
}

void Replica::merge(const json& delta) {
    for (const auto& t : delta.at("tuples")) {
        std::string rel = t.at("rel").get<std::string>();
        std::string tid = t.at("tid").get<std::string>();

        {
            Stmt s(db_, "INSERT OR IGNORE INTO _synql_tuple(rel, tid, flag) VALUES(?,?,0)");
            s.bind_text(1, rel);
            s.bind_text(2, tid);
            s.step();
        }
        observe(tid);

        if (t.contains("txn") && !t["txn"].is_null()) {
            std::string txn = t["txn"].get<std::string>();
            observe(txn);
            Stmt s(db_, "UPDATE _synql_tuple SET txn=? WHERE rel=? AND tid=? AND txn IS NULL");
            s.bind_text(1, txn);
            s.bind_text(2, rel);
            s.bind_text(3, tid);
            s.step();
        }

        if (t.contains("flag") && !t["flag"].is_null()) {
            int64_t fl = t["flag"].get<int64_t>();
            Stmt s(db_, "UPDATE _synql_tuple SET flag=MAX(flag, ?) WHERE rel=? AND tid=?");
            s.bind_int(1, fl);
            s.bind_text(2, rel);
            s.bind_text(3, tid);
            s.step();
        }

        for (const auto& [f, pair_val] : t.at("fields").items()) {
            const json& v = pair_val.at(0);
            std::string ts = pair_val.at(1).get<std::string>();
            observe(ts);

            std::optional<std::string> cur_ts;
            {
                Stmt s(db_, "SELECT ts FROM _synql_field WHERE rel=? AND tid=? AND field=?");
                s.bind_text(1, rel);
                s.bind_text(2, tid);
                s.bind_text(3, f);
                if (s.step()) {
                    cur_ts = s.col_text(0);
                }
            }

            if (!cur_ts.has_value() || Timestamp::parse(ts) > Timestamp::parse(*cur_ts)) {
                Stmt s(db_, "INSERT OR REPLACE INTO _synql_field VALUES(?,?,?,?,?)");
                s.bind_text(1, rel);
                s.bind_text(2, tid);
                s.bind_text(3, f);
                s.bind_text(4, v.dump());
                s.bind_text(5, ts);
                s.step();
            }
        }
    }
}

// -------------------------------------------------------------- computed state
KeySet Replica::compute(const StateMap& st) {
    if (!atomic_txn_) {
        return compute_base(st);
    }

    std::unordered_map<std::string, std::vector<TupleKey>> members;
    for (const auto& [k, t] : st) {
        if (t.txn.has_value() && t.flag % 2 == 0) {
            members[*t.txn].push_back(k);
        }
    }

    KeySet excluded;
    while (true) {
        KeySet S = compute_base(st, excluded);
        KeySet newly;
        for (const auto& [txn, ks] : members) {
            bool any_in = false, any_out = false;
            for (const auto& m : ks) {
                if (S.count(m)) any_in = true;
                else any_out = true;
            }
            if (any_in && any_out) {
                newly.insert(ks.begin(), ks.end());
            }
        }
        if (newly.empty()) {
            return S;
        }
        excluded.insert(newly.begin(), newly.end());
    }
}

KeySet Replica::compute_base(const StateMap& st, const KeySet& excluded) {
    auto val = [&](const TupleKey& k, const std::string& f) -> const json& {
        return st.at(k).fields.at(f).value;
    };

    // 1. Remove tuples marked as deleted (odd flag)
    KeySet S;
    for (const auto& [k, t] : st) {
        if (t.flag % 2 == 0 && !excluded.count(k)) {
            S.insert(k);
        }
    }

    // 2. Add tuples transitively referenced by a live tuple via RESTRICT (abort semantics)
    KeySet required;
    std::vector<std::pair<TupleKey, bool>> stack;
    for (const auto& k : S) {
        stack.emplace_back(k, false);
    }
    while (!stack.empty()) {
        auto [k, req] = stack.back();
        stack.pop_back();
        for (const auto& fk : schema_[k.first].foreign_keys) {
            if (req || fk.on_delete == "RESTRICT") {
                TupleKey ref{fk.ref, val(k, fk.field).get<std::string>()};
                if (st.count(ref) && !excluded.count(ref)) {
                    S.insert(ref);
                    if (!required.count(ref)) {
                        required.insert(ref);
                        stack.emplace_back(ref, true);
                    }
                }
            }
        }
    }

    // 3. Unique-key conflicts: keep the oldest identifier
    std::map<std::pair<std::string, std::vector<json>>, std::vector<TupleKey>> groups;
    for (const auto& k : S) {
        const auto& u = schema_[k.first].unique;
        if (!u.empty()) {
            std::vector<json> uvals;
            uvals.reserve(u.size());
            for (const auto& f : u) {
                uvals.push_back(val(k, f));
            }
            groups[{k.first, std::move(uvals)}].push_back(k);
        }
    }
    for (auto& [_, g] : groups) {
        if (g.size() > 1) {
            std::sort(g.begin(), g.end(), [](const TupleKey& a, const TupleKey& b) {
                return Timestamp::parse(a.second) < Timestamp::parse(b.second);
            });
            for (size_t i = 1; i < g.size(); ++i) {
                S.erase(g[i]);
            }
        }
    }

    // 4. Remove tuples that (transitively) reference a tuple absent from the computed state
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto it = S.begin(); it != S.end();) {
            const TupleKey& k = *it;
            bool missing = false;
            for (const auto& fk : schema_[k.first].foreign_keys) {
                TupleKey ref{fk.ref, val(k, fk.field).get<std::string>()};
                if (!S.count(ref)) {
                    missing = true;
                    break;
                }
            }
            if (missing) {
                it = S.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }

    return S;
}

// ---------------------------------------------------------------- compensation
bool Replica::live_referencer(const StateMap& st, const TupleKey& key, const std::optional<TupleKey>& exclude) {
    for (const auto& [k, t] : st) {
        if ((exclude.has_value() && k == *exclude) || (t.flag % 2 != 0)) {
            continue;
        }
        for (const auto& fk : schema_[k.first].foreign_keys) {
            if (fk.ref == key.first && t.fields.at(fk.field).value.get<std::string>() == key.second) {
                return true;
            }
        }
    }
    return false;
}

std::vector<TupleKey> Replica::abort_targets(const std::string& rel,
                                             const std::unordered_map<std::string, json>& values,
                                             bool all_fks) {
    std::vector<TupleKey> out;
    for (const auto& fk : schema_[rel].foreign_keys) {
        if (all_fks || fk.on_delete == "RESTRICT") {
            out.emplace_back(fk.ref, values.at(fk.field).get<std::string>());
        }
    }
    return out;
}

void Replica::compensate(StateMap& st, const KeySet& comp, const std::vector<TupleKey>& targets,
                         json& delta, bool only_if_referenced, const std::optional<TupleKey>& exclude) {
    // Same traversal order as the reference implementation (Python `stack.pop()` takes from the end);
    // the order matters because compensating a tuple makes it a live referencer for later ones.
    std::vector<TupleKey> stack(targets.begin(), targets.end());
    KeySet seen;
    while (!stack.empty()) {
        TupleKey k = stack.back();
        stack.pop_back();
        if (seen.count(k) || !st.count(k)) continue;
        seen.insert(k);

        TupleState& t = st.at(k);
        if (t.flag % 2 == 1 && comp.count(k) &&
            (!only_if_referenced || live_referencer(st, k, exclude))) {
            t.flag += 1;
            delta["tuples"].push_back({
                {"rel", k.first},
                {"tid", k.second},
                {"fields", json::object()},
                {"flag", t.flag}
            });
        }

        std::unordered_map<std::string, json> vals;
        for (const auto& [f, reg] : t.fields) {
            vals[f] = reg.value;
        }
        auto next_targets = abort_targets(k.first, vals, true); // visited tuples are required
        stack.insert(stack.end(), next_targets.begin(), next_targets.end());
    }
}

// ------------------------------------------------------------------- local ops
void Replica::check(const StateMap& st, const KeySet& comp, const std::string& rel,
                    const std::unordered_map<std::string, json>& values,
                    const std::optional<TupleKey>& ignore) {
    const Relation& r = schema_[rel];
    for (const auto& fk : r.foreign_keys) {
        TupleKey ref{fk.ref, values.at(fk.field).get<std::string>()};
        if (!comp.count(ref)) {
            throw IntegrityError(rel + "." + fk.field + ": referenced " + fk.ref + " tuple does not exist");
        }
    }
    if (!r.unique.empty()) {
        std::vector<json> uv;
        for (const auto& f : r.unique) uv.push_back(values.at(f));

        for (const auto& k : comp) {
            if (k.first == rel && (!ignore.has_value() || k != *ignore)) {
                std::vector<json> existing_uv;
                for (const auto& f : r.unique) existing_uv.push_back(st.at(k).fields.at(f).value);
                if (existing_uv == uv) {
                    throw IntegrityError(rel + ": unique key conflict");
                }
            }
        }
    }
}

void Replica::commit(const json& delta) {
    if (batch_) {
        merge(delta);
        for (const auto& t : delta.at("tuples")) {
            batch_tuples_.push_back(t);
        }
        return;
    }
    exec_raw("BEGIN");
    try {
        merge(delta);
        {
            Stmt s(db_, "INSERT INTO _synql_log(delta) VALUES(?)");
            s.bind_text(1, delta.dump());
            s.step();
        }
        exec_raw("COMMIT");
    } catch (...) {
        rollback_quiet(db_);
        throw;
    }
    materialize();
}

std::string Replica::insert(const std::string& rel, const std::unordered_map<std::string, json>& values) {
    const Relation& r = schema_[rel];
    if (values.size() != r.fields.size()) {
        throw std::invalid_argument(rel + " field count mismatch");
    }
    for (const auto& f : r.fields) {
        if (!values.count(f)) {
            throw std::invalid_argument(rel + " missing field: " + f);
        }
    }

    StateMap st = state();
    KeySet comp = compute(st);
    check(st, comp, rel, values);

    std::string tid = tick();
    json fields_json = json::object();
    for (const auto& [f, v] : values) {
        fields_json[f] = json::array({v, tid});
    }

    json delta = {
        {"tuples", json::array({
            {
                {"rel", rel},
                {"tid", tid},
                {"flag", nullptr},
                {"txn", cur_txn_.value_or(tid)},
                {"fields", fields_json}
            }
        })}
    };

    compensate(st, comp, abort_targets(rel, values), delta, false);
    commit(delta);
    return tid;
}

void Replica::remove(const std::string& rel, const std::string& tid, bool cascaded_ok) {
    TupleKey key{rel, tid};
    StateMap st = state();
    KeySet comp = compute(st);

    bool in_comp = comp.count(key) > 0;
    bool in_state_live = st.count(key) > 0 && (st.at(key).flag % 2 == 0);
    if (!in_comp && !(cascaded_ok && in_state_live)) {
        throw IntegrityError(rel + " " + tid + " does not exist");
    }

    for (const auto& k : comp) {
        for (const auto& fk : schema_[k.first].foreign_keys) {
            if (fk.on_delete == "RESTRICT" && fk.ref == rel &&
                st.at(k).fields.at(fk.field).value.get<std::string>() == tid) {
                throw IntegrityError(rel + " " + tid + " is referenced by " + k.first + " " + k.second + " (RESTRICT)");
            }
        }
    }

    TupleState& t = st.at(key);
    if (t.flag % 2 == 0) {
        t.flag += 1;
    }

    json delta = {
        {"tuples", json::array({
            {
                {"rel", rel},
                {"tid", tid},
                {"fields", json::object()},
                {"flag", t.flag}
            }
        })}
    };

    std::unordered_map<std::string, json> vals;
    for (const auto& [f, reg] : t.fields) vals[f] = reg.value;

    compensate(st, comp, abort_targets(rel, vals), delta, true);
    commit(delta);
}

void Replica::update(const std::string& rel, const std::string& tid, const std::string& field, const json& value) {
    TupleKey key{rel, tid};
    const Relation& r = schema_[rel];
    if (std::find(r.fields.begin(), r.fields.end(), field) == r.fields.end()) {
        throw std::invalid_argument(rel + " has no field " + field);
    }

    StateMap st = state();
    KeySet comp = compute(st);
    if (!comp.count(key)) {
        throw IntegrityError(rel + " " + tid + " does not exist");
    }

    std::unordered_map<std::string, json> vals;
    for (const auto& [f, reg] : st.at(key).fields) vals[f] = reg.value;
    json old = vals[field];
    vals[field] = value;

    check(st, comp, rel, vals, key);
    std::string ts = tick();

    json delta = {
        {"tuples", json::array({
            {
                {"rel", rel},
                {"tid", tid},
                {"flag", nullptr},
                {"fields", {{field, json::array({value, ts})}}}
            }
        })}
    };

    for (const auto& fk : r.foreign_keys) {
        if (fk.field == field && fk.on_delete == "RESTRICT" && old != value) {
            st.at(key).fields[field] = Register{value, ts};
            compensate(st, comp, {{fk.ref, value.get<std::string>()}}, delta, false);
            compensate(st, comp, {{fk.ref, old.get<std::string>()}}, delta, true, key);
            break;
        }
    }

    commit(delta);
}

// ------------------------------------------------------------- synchronisation
std::vector<json> Replica::local_log() {
    std::vector<json> out;
    Stmt s(db_, "SELECT delta FROM _synql_log ORDER BY seq");
    while (s.step()) {
        out.push_back(json::parse(s.col_text(0)));
    }
    return out;
}

void Replica::push(Replica& other) {
    flush();
    int64_t sent = 0;
    {
        Stmt s(db_, "SELECT sent FROM _synql_peer WHERE peer=?");
        s.bind_text(1, other.rid_);
        if (s.step()) sent = s.col_int(0);
    }

    std::vector<json> deltas;
    int64_t last_seq = sent;
    {
        Stmt s(db_, "SELECT seq, delta FROM _synql_log WHERE seq > ? ORDER BY seq");
        s.bind_int(1, sent);
        while (s.step()) {
            last_seq = s.col_int(0);
            deltas.push_back(json::parse(s.col_text(1)));
        }
    }

    if (!deltas.empty()) {
        other.receive(deltas);
        Stmt s(db_, "INSERT OR REPLACE INTO _synql_peer VALUES(?,?)");
        s.bind_text(1, other.rid_);
        s.bind_int(2, last_seq);
        s.step();
    }
}

void Replica::receive(const std::vector<json>& deltas) {
    flush();
    exec_raw("BEGIN");
    try {
        for (const auto& d : deltas) {
            merge(d);
        }
        exec_raw("COMMIT");
    } catch (...) {
        rollback_quiet(db_);
        throw;
    }
    materialize();
}

json Replica::full_delta() {
    std::map<TupleKey, json> tuples;
    {
        Stmt s(db_, "SELECT rel, tid, flag, txn FROM _synql_tuple");
        while (s.step()) {
            TupleKey k{s.col_text(0), s.col_text(1)};
            json txn_val = s.col_is_null(3) ? json(nullptr) : json(s.col_text(3));
            tuples[k] = {
                {"rel", k.first},
                {"tid", k.second},
                {"flag", s.col_int(2)},
                {"txn", txn_val},
                {"fields", json::object()}
            };
        }
    }
    {
        Stmt s(db_, "SELECT rel, tid, field, value, ts FROM _synql_field");
        while (s.step()) {
            TupleKey k{s.col_text(0), s.col_text(1)};
            tuples[k]["fields"][s.col_text(2)] = json::array({json::parse(s.col_text(3)), s.col_text(4)});
        }
    }

    json arr = json::array();
    for (auto& [_, v] : tuples) {
        arr.push_back(std::move(v));
    }
    return {{"tuples", std::move(arr)}};
}

// ------------------------------------------------------ user-visible database
void Replica::materialize() {
    StateMap st = state();
    KeySet S = compute(st);
    auto order = schema_.ordered();

    std::map<TupleKey, int64_t> amap;
    std::unordered_map<std::string, int64_t> nxt;
    for (const auto& r : order) nxt[r.name] = 0;

    {
        Stmt s(db_, "SELECT rel, tid, local_id FROM _synql_map");
        while (s.step()) {
            TupleKey k{s.col_text(0), s.col_text(1)};
            int64_t lid = s.col_int(2);
            amap[k] = lid;
            nxt[k.first] = std::max(nxt[k.first], lid);
        }
    }

    std::vector<std::tuple<std::string, std::string, int64_t>> new_rows;
    for (const auto& r : order) {
        std::vector<TupleKey> keys;
        for (const auto& k : S) {
            if (k.first == r.name) keys.push_back(k);
        }
        std::sort(keys.begin(), keys.end(), TupleKeyCompare{});
        for (const auto& k : keys) {
            if (!amap.count(k)) {
                nxt[r.name] += 1;
                amap[k] = nxt[r.name];
                new_rows.emplace_back(k.first, k.second, amap[k]);
            }
        }
    }

    exec_raw("PRAGMA foreign_keys=OFF");
    exec_raw("BEGIN");
    try {
        exec_raw("UPDATE _synql_meta SET value='0' WHERE key='capturing'");
        for (const auto& [rel, tid, lid] : new_rows) {
            Stmt s(db_, "INSERT INTO _synql_map VALUES(?,?,?)");
            s.bind_text(1, rel);
            s.bind_text(2, tid);
            s.bind_int(3, lid);
            s.step();
        }
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            exec_raw("DELETE FROM \"" + it->name + "\"");
        }
        for (const auto& r : order) {
            std::unordered_map<std::string, ForeignKey> fks;
            for (const auto& fk : r.foreign_keys) fks[fk.field] = fk;

            std::vector<TupleKey> keys;
            for (const auto& k : S) {
                if (k.first == r.name) keys.push_back(k);
            }
            std::sort(keys.begin(), keys.end(), TupleKeyCompare{});

            std::string placeholders = "?";
            for (size_t i = 0; i < r.fields.size(); ++i) placeholders += ",?";
            std::string ins_sql = "INSERT INTO \"" + r.name + "\" VALUES (" + placeholders + ")";

            for (const auto& k : keys) {
                Stmt ins(db_, ins_sql);
                ins.bind_int(1, amap.at(k));
                for (size_t i = 0; i < r.fields.size(); ++i) {
                    const std::string& f = r.fields[i];
                    const json& v = st.at(k).fields.at(f).value;
                    if (fks.count(f)) {
                        ins.bind_int(static_cast<int>(i + 2), amap.at({fks[f].ref, v.get<std::string>()}));
                    } else {
                        ins.bind_json(static_cast<int>(i + 2), v);
                    }
                }
                ins.step();
            }
        }
        exec_raw("UPDATE _synql_meta SET value='1' WHERE key='capturing'");
        exec_raw("COMMIT");
    } catch (...) {
        rollback_quiet(db_);
        throw;
    }

    Stmt chk(db_, "PRAGMA foreign_key_check");
    if (chk.step()) {
        throw std::runtime_error("referential integrity violated during materialize");
    }
}

// ------------------------------------------------------------------- SQL layer
int64_t Replica::execute(const std::string& sql, const std::vector<json>& params) {
    Stmt s(db_, sql);
    for (size_t i = 0; i < params.size(); ++i) {
        s.bind_json(static_cast<int>(i + 1), params[i]);
    }
    s.step();
    int64_t last_id = sqlite3_last_insert_rowid(db_);
    if (deferred_ == 0) {
        flush();
    }
    return last_id;
}

std::vector<RowMap> Replica::query(const std::string& sql, const std::vector<json>& params) {
    Stmt s(db_, sql);
    for (size_t i = 0; i < params.size(); ++i) {
        s.bind_json(static_cast<int>(i + 1), params[i]);
    }
    std::vector<RowMap> out;
    while (s.step()) {
        RowMap row;
        int n = s.col_count();
        for (int c = 0; c < n; ++c) {
            row[s.col_name(c)] = s.col_json(c);
        }
        out.push_back(std::move(row));
    }
    return out;
}

QueryTable Replica::query_table(const std::string& sql, const std::vector<json>& params) {
    Stmt s(db_, sql);
    for (size_t i = 0; i < params.size(); ++i) {
        s.bind_json(static_cast<int>(i + 1), params[i]);
    }
    QueryTable out;
    const int n = s.col_count();
    for (int c = 0; c < n; ++c) out.columns.push_back(s.col_name(c));
    while (s.step()) {
        std::vector<json> row;
        row.reserve(static_cast<size_t>(n));
        for (int c = 0; c < n; ++c) row.push_back(s.col_json(c));
        out.rows.push_back(std::move(row));
    }
    return out;
}

TransactionGuard Replica::transaction() {
    return TransactionGuard(*this);
}

void Replica::flush() {
    struct CaptureRow {
        std::string op;
        std::string rel;
        int64_t local_id;
        std::optional<std::string> data;
    };

    std::vector<CaptureRow> rows;
    {
        Stmt s(db_, "SELECT op, rel, local_id, data FROM _synql_capture ORDER BY seq");
        while (s.step()) {
            CaptureRow r;
            r.op = s.col_text(0);
            r.rel = s.col_text(1);
            r.local_id = s.col_int(2);
            if (!s.col_is_null(3)) r.data = s.col_text(3);
            rows.push_back(std::move(r));
        }
    }
    if (rows.empty()) return;

    std::map<std::pair<std::string, int64_t>, std::string> inv;
    {
        Stmt s(db_, "SELECT rel, tid, local_id FROM _synql_map");
        while (s.step()) {
            inv[{s.col_text(0), s.col_int(2)}] = s.col_text(1);
        }
    }

    auto tid_of = [&](const std::string& rel, int64_t local_id) -> std::string {
        auto it = inv.find({rel, local_id});
        if (it == inv.end()) {
            throw IntegrityError(rel + " row " + std::to_string(local_id) + " does not exist");
        }
        return it->second;
    };

    auto translate = [&](const std::string& rel, const json& data) -> std::unordered_map<std::string, json> {
        std::unordered_map<std::string, ForeignKey> fks;
        for (const auto& fk : schema_[rel].foreign_keys) fks[fk.field] = fk;

        std::unordered_map<std::string, json> out;
        for (const auto& [f, v] : data.items()) {
            if (fks.count(f)) {
                if (!v.is_number_integer()) {
                    throw IntegrityError(rel + "." + f + ": foreign key must be the integer id of an existing " + fks[f].ref + " row");
                }
                out[f] = tid_of(fks[f].ref, v.get<int64_t>());
            } else {
                out[f] = v;
            }
        }
        return out;
    };

    exec_raw("BEGIN");
    batch_ = true; // set only after BEGIN succeeded, otherwise a failed BEGIN would leave batch mode stuck on
    try {
        cur_txn_ = tick();
        batch_tuples_.clear();

        for (const auto& r : rows) {
            if (r.op == "I") {
                std::string tid = insert(r.rel, translate(r.rel, json::parse(*r.data)));
                {
                    Stmt del(db_, "DELETE FROM _synql_map WHERE rel=? AND local_id=?");
                    del.bind_text(1, r.rel);
                    del.bind_int(2, r.local_id);
                    del.step();
                }
                {
                    Stmt ins(db_, "INSERT INTO _synql_map VALUES(?,?,?)");
                    ins.bind_text(1, r.rel);
                    ins.bind_text(2, tid);
                    ins.bind_int(3, r.local_id);
                    ins.step();
                }
                inv[{r.rel, r.local_id}] = tid;
            } else if (r.op == "U") {
                std::string tid = tid_of(r.rel, r.local_id);
                auto new_vals = translate(r.rel, json::parse(*r.data));
                auto cur_fields = state().at({r.rel, tid}).fields;
                for (const auto& f : schema_[r.rel].fields) {
                    if (new_vals[f] != cur_fields.at(f).value) {
                        update(r.rel, tid, f, new_vals[f]);
                    }
                }
            } else {
                remove(r.rel, tid_of(r.rel, r.local_id), true);
            }
        }

        if (!batch_tuples_.empty()) {
            json txn_delta = {{"txn", *cur_txn_}, {"tuples", batch_tuples_}};
            Stmt s(db_, "INSERT INTO _synql_log(delta) VALUES(?)");
            s.bind_text(1, txn_delta.dump());
            s.step();
        }
        exec_raw("DELETE FROM _synql_capture");
        exec_raw("COMMIT");
    } catch (...) {
        rollback_quiet(db_);
        batch_ = false;
        cur_txn_.reset();
        batch_tuples_.clear();
        exec_raw("DELETE FROM _synql_capture");
        materialize();
        throw;
    }

    batch_ = false;
    cur_txn_.reset();
    batch_tuples_.clear();
    materialize();
}

// ------------------------------------------------------------------ inspection
std::vector<RowMap> Replica::replicated_rows() {
    StateMap st = state();
    KeySet S = compute(st);
    std::vector<TupleKey> keys;
    for (const auto& [k, _] : st) keys.push_back(k);
    std::sort(keys.begin(), keys.end(), TupleKeyCompare{});

    std::vector<RowMap> out;
    for (const auto& k : keys) {
        const auto& t = st.at(k);
        std::string fstr;
        const auto& fnames = schema_[k.first].fields;
        for (size_t i = 0; i < fnames.size(); ++i) {
            if (i > 0) fstr += ", ";
            fstr += fnames[i] + "=" + t.fields.at(fnames[i]).value.dump();
        }
        out.push_back({
            {"relation", k.first},
            {"id", k.second},
            {"flag", t.flag},
            {"marked deleted", t.flag % 2 == 1},
            {"in computed state", S.count(k) > 0},
            {"fields", fstr}
        });
    }
    return out;
}

std::vector<RowMap> Replica::rows(const std::string& rel) {
    return query("SELECT * FROM \"" + rel + "\" ORDER BY id");
}

std::vector<std::tuple<std::string, std::string, std::vector<std::pair<std::string, json>>>> Replica::view() {
    StateMap st = state();
    KeySet S = compute(st);
    std::vector<std::tuple<std::string, std::string, std::vector<std::pair<std::string, json>>>> out;
    for (const auto& k : S) {
        std::vector<std::pair<std::string, json>> fvals;
        for (const auto& f : schema_[k.first].fields) {
            fvals.emplace_back(f, st.at(k).fields.at(f).value);
        }
        out.emplace_back(k.first, k.second, std::move(fvals));
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<std::string> Replica::find(const std::string& rel, const std::unordered_map<std::string, json>& where) {
    StateMap st = state();
    KeySet S = compute(st);
    std::vector<TupleKey> keys(S.begin(), S.end());
    std::sort(keys.begin(), keys.end(), TupleKeyCompare{});

    for (const auto& k : keys) {
        if (k.first != rel) continue;
        bool match = true;
        for (const auto& [f, v] : where) {
            if (st.at(k).fields.at(f).value != v) {
                match = false;
                break;
            }
        }
        if (match) return k.second;
    }
    return std::nullopt;
}

int64_t Replica::flag(const std::string& rel, const std::string& tid) {
    Stmt s(db_, "SELECT flag FROM _synql_tuple WHERE rel=? AND tid=?");
    s.bind_text(1, rel);
    s.bind_text(2, tid);
    if (!s.step()) {
        throw std::out_of_range("no such tuple: " + rel + " " + tid);
    }
    return s.col_int(0);
}

json Replica::dump_state() {
    // Canonical dump of the replicated state, used to compare convergence. Reads the raw tables (as the
    // reference does) so that tuples with not-yet-delivered registers are included too.
    struct Raw {
        int64_t flag = 0;
        std::optional<std::string> txn;
        std::map<std::string, std::pair<json, std::string>> fields; // sorted by field name
    };
    std::map<TupleKey, Raw> raw; // default pair ordering == lexicographic, like Python's sorted()
    {
        Stmt s(db_, "SELECT rel, tid, flag, txn FROM _synql_tuple");
        while (s.step()) {
            Raw r;
            r.flag = s.col_int(2);
            if (!s.col_is_null(3)) r.txn = s.col_text(3);
            raw[{s.col_text(0), s.col_text(1)}] = std::move(r);
        }
    }
    {
        Stmt s(db_, "SELECT rel, tid, field, value, ts FROM _synql_field");
        while (s.step()) {
            raw[{s.col_text(0), s.col_text(1)}].fields[s.col_text(2)] = {json::parse(s.col_text(3)), s.col_text(4)};
        }
    }

    json out = json::array();
    for (const auto& [k, r] : raw) {
        json fields_arr = json::array();
        for (const auto& [f, reg] : r.fields) {
            fields_arr.push_back(json::array({f, json::array({reg.first, reg.second})}));
        }
        json txn_val = r.txn.has_value() ? json(*r.txn) : json(nullptr);
        out.push_back(json::array({k.first, k.second, r.flag, fields_arr, txn_val}));
    }
    return out;
}

std::unordered_map<std::string, int64_t> Replica::txn_stats() {
    StateMap st = state();
    KeySet S = compute(st);
    std::unordered_map<std::string, std::vector<bool>> by;
    for (const auto& [k, t] : st) {
        if (t.txn.has_value() && t.flag % 2 == 0) {
            by[*t.txn].push_back(S.count(k) > 0);
        }
    }

    int64_t multi = 0, partial = 0, inserted = 0, kept = 0;
    for (const auto& [_, v] : by) {
        inserted += static_cast<int64_t>(v.size());
        int64_t k_cnt = std::count(v.begin(), v.end(), true);
        kept += k_cnt;
        if (v.size() > 1) {
            ++multi;
            if (k_cnt > 0 && k_cnt < static_cast<int64_t>(v.size())) {
                ++partial;
            }
        }
    }
    return {
        {"transactions", static_cast<int64_t>(by.size())},
        {"multi_tuple_transactions", multi},
        {"partial_transactions", partial},
        {"tuples_inserted", inserted},
        {"tuples_kept", kept}
    };
}

} // namespace synql