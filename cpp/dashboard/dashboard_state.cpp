#include "dashboard_state.hpp"

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;
using synql::Replica;

namespace synql_dashboard {

namespace {

// --------------------------------------------------------------- schemas offered by the page
synql::Schema shop_schema() {
    using synql::ForeignKey;
    using synql::Relation;
    return synql::Schema({
        Relation{"customer", {"email"}, {"email"}, {}},
        Relation{"product", {"sku"}, {"sku"}, {}},
        Relation{"order_item", {"customer", "product"}, {}, {
            ForeignKey{"customer", "customer", "RESTRICT"}, // add-win on customer delete
            ForeignKey{"product", "product", "CASCADE"}     // remove-win on product delete
        }},
    });
}

struct Example {
    const char* label;
    const char* sql;
};

struct SchemaDef {
    const char* key;
    const char* label;
    synql::Schema (*make)();
    std::vector<Example> examples;
};

const std::vector<SchemaDef>& schema_defs() {
    static const std::vector<SchemaDef> defs = {
        {"contest", "Contest (paper example)", &synql::contest_schema,
         {
             {"Insert a player", "INSERT INTO player(name) VALUES('Alice');"},
             {"Insert a contest", "INSERT INTO contest(name) VALUES('C1');"},
             {"Insert a game on contest 1", "INSERT INTO game(contest) VALUES(1);"},
             {"Enrol player 1 in contest 1", "INSERT INTO enrolled(player, contest) VALUES(1, 1);"},
             {"Delete contest 1", "DELETE FROM contest WHERE id = 1;"},
             {"Delete all enrolments", "DELETE FROM enrolled;"},
             {"Move the enrolment to player 2", "UPDATE enrolled SET player = 2;"},
             {"Rename player 1", "UPDATE player SET name = 'Alicia' WHERE id = 1;"},
             {"Who is enrolled where? (SELECT)",
              "SELECT p.name AS player, c.name AS contest\nFROM enrolled e\nJOIN player p ON p.id = e.player\nJOIN contest c ON c.id = e.contest;"},
         }},
        {"shop", "Shop (custom example)", &shop_schema,
         {
             {"Insert a customer", "INSERT INTO customer(email) VALUES('alice@example.com');"},
             {"Insert a product", "INSERT INTO product(sku) VALUES('LAPTOP-01');"},
             {"Order product 1 for customer 1", "INSERT INTO order_item(customer, product) VALUES(1, 1);"},
             {"Delete customer 1 (RESTRICT)", "DELETE FROM customer WHERE id = 1;"},
             {"Delete product 1 (CASCADE)", "DELETE FROM product WHERE id = 1;"},
             {"Orders (SELECT)",
              "SELECT c.email, p.sku\nFROM order_item o\nJOIN customer c ON c.id = o.customer\nJOIN product p ON p.id = o.product;"},
         }},
    };
    return defs;
}

const SchemaDef* find_schema(const std::string& key) {
    for (const auto& d : schema_defs()) {
        if (key == d.key) return &d;
    }
    return nullptr;
}

// --------------------------------------------------------------- small helpers
std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

bool valid_id(const std::string& id) {
    if (id.empty() || id.size() > 16) return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

// First SQL keyword (lower case), skipping whitespace and comments.
std::string first_keyword(const std::string& stmt) {
    size_t i = 0;
    while (i < stmt.size()) {
        const char c = stmt[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
        } else if (c == '-' && i + 1 < stmt.size() && stmt[i + 1] == '-') {
            while (i < stmt.size() && stmt[i] != '\n') ++i;
        } else if (c == '/' && i + 1 < stmt.size() && stmt[i + 1] == '*') {
            i += 2;
            while (i + 1 < stmt.size() && !(stmt[i] == '*' && stmt[i + 1] == '/')) ++i;
            i += 2;
        } else {
            break;
        }
    }
    std::string kw;
    while (i < stmt.size() && std::isalpha(static_cast<unsigned char>(stmt[i]))) {
        kw += static_cast<char>(std::tolower(static_cast<unsigned char>(stmt[i])));
        ++i;
    }
    return kw;
}

// Validates a configuration; returns "" when it is fine, otherwise a message for the user.
std::string validate(const Config& c) {
    if (!find_schema(c.schema)) return "Unknown schema '" + c.schema + "' (use 'contest' or 'shop').";
    if (c.replicas.size() < kMinReplicas || c.replicas.size() > kMaxReplicas) {
        return "Use between " + std::to_string(kMinReplicas) + " and " + std::to_string(kMaxReplicas) +
               " replicas (got " + std::to_string(c.replicas.size()) + ").";
    }
    std::set<std::string> seen;
    for (const auto& id : c.replicas) {
        if (!valid_id(id)) {
            return "Invalid replica id '" + id + "': use 1-16 letters, digits, '_' or '-' (no '@', spaces or commas).";
        }
        // ids name files (<id>.db); macOS/Windows file systems are case-insensitive, so 'a' and 'A' would clash
        if (!seen.insert(lower(id)).second) {
            return "Duplicate replica id '" + id + "' (ids are compared case-insensitively because they name files).";
        }
    }
    return "";
}

std::string join(const std::vector<std::string>& v, const char* sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

constexpr size_t kMaxResultRows = 200;
constexpr size_t kMaxLogEntries = 40;

} // namespace

// ------------------------------------------------------------------ free functions
std::vector<std::string> split_statements(const std::string& sql) {
    enum class St { Normal, Single, Double, LineComment, BlockComment };
    std::vector<std::string> out;
    std::string cur;
    bool has_code = false;
    St st = St::Normal;

    auto flush_stmt = [&]() {
        if (has_code) out.push_back(trim(cur));
        cur.clear();
        has_code = false;
    };

    for (size_t i = 0; i < sql.size(); ++i) {
        const char c = sql[i];
        const char n = i + 1 < sql.size() ? sql[i + 1] : '\0';
        switch (st) {
            case St::Normal:
                if (c == ';') {
                    flush_stmt();
                    break;
                }
                if (c == '-' && n == '-') {
                    st = St::LineComment;
                    cur += c;
                    cur += n;
                    ++i;
                    break;
                }
                if (c == '/' && n == '*') {
                    st = St::BlockComment;
                    cur += c;
                    cur += n;
                    ++i;
                    break;
                }
                if (c == '\'') st = St::Single;
                if (c == '"') st = St::Double;
                if (!std::isspace(static_cast<unsigned char>(c))) has_code = true;
                cur += c;
                break;
            case St::Single: // a doubled '' just closes and re-opens the literal
                cur += c;
                if (c == '\'') st = St::Normal;
                break;
            case St::Double:
                cur += c;
                if (c == '"') st = St::Normal;
                break;
            case St::LineComment:
                cur += c;
                if (c == '\n') st = St::Normal;
                break;
            case St::BlockComment:
                cur += c;
                if (c == '*' && n == '/') {
                    cur += n;
                    ++i;
                    st = St::Normal;
                }
                break;
        }
    }
    flush_stmt();
    return out;
}

std::vector<std::string> parse_replica_ids(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c))) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string dump_json(const json& j) {
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

// ------------------------------------------------------------------ DashboardState
DashboardState::DashboardState(Config cfg, fs::path work_dir) : scenarios_(synql::all_scenarios()) {
    if (work_dir.empty()) {
        std::random_device rd;
        std::ostringstream suffix;
        suffix << std::hex << rd() << rd();
        root_ = fs::temp_directory_path() / ("synql_dashboard_" + suffix.str());
        own_root_ = true;
    } else {
        root_ = std::move(work_dir);
    }
    fs::create_directories(root_);
    try {
        build(cfg); // throws std::invalid_argument for an invalid configuration
    } catch (...) { // the destructor does not run when a constructor throws
        std::error_code ec;
        if (own_root_) fs::remove_all(root_, ec);
        throw;
    }
    note("Created replicas " + join(cfg_.replicas, ", ") + " (schema: " + cfg_.schema + ")");
}

DashboardState::~DashboardState() {
    replicas_.clear(); // close the SQLite files before deleting them
    std::error_code ec;
    if (own_root_) {
        fs::remove_all(root_, ec);
    } else if (!cur_dir_.empty()) {
        fs::remove_all(cur_dir_, ec);
    }
}

Replica* DashboardState::replica(const std::string& id) {
    Entry* e = find(id);
    return e ? e->rep.get() : nullptr;
}

DashboardState::Entry* DashboardState::find(const std::string& id) {
    for (auto& e : replicas_) {
        if (e.id == id) return &e;
    }
    return nullptr;
}

void DashboardState::note(const std::string& msg, bool error) {
    logs_.insert(logs_.begin(), LogEntry{error, msg});
    if (logs_.size() > kMaxLogEntries) logs_.resize(kMaxLogEntries);
}

// Creates a complete new set of replicas in a fresh directory and only then swaps it in, so a failure
// (invalid config, disk error) leaves the current session untouched.
void DashboardState::build(const Config& cfg) {
    const std::string err = validate(cfg);
    if (!err.empty()) throw std::invalid_argument(err);

    const SchemaDef& def = *find_schema(cfg.schema);
    const fs::path dir = root_ / ("g" + std::to_string(++generation_));
    fs::create_directories(dir);

    std::vector<Entry> fresh;
    try {
        for (const auto& id : cfg.replicas) {
            fresh.push_back({id, std::make_unique<Replica>((dir / (id + ".db")).string(), id, def.make(), cfg.atomic)});
        }
    } catch (...) {
        fresh.clear();
        std::error_code ec;
        fs::remove_all(dir, ec);
        throw;
    }

    const fs::path old_dir = cur_dir_;
    replicas_ = std::move(fresh); // destroys (closes) the previous replicas
    cur_dir_ = dir;
    cfg_ = cfg;
    if (!old_dir.empty()) {
        std::error_code ec;
        fs::remove_all(old_dir, ec);
    }
}

json DashboardState::configure(const json& body) {
    Config next = cfg_;
    if (body.contains("replicas")) {
        const json& r = body.at("replicas");
        if (r.is_string()) {
            next.replicas = parse_replica_ids(r.get<std::string>());
        } else {
            next.replicas.clear();
            for (const auto& x : r) next.replicas.push_back(x.get<std::string>());
        }
    }
    if (body.contains("schema")) next.schema = body.at("schema").get<std::string>();
    if (body.contains("atomic")) next.atomic = body.at("atomic").get<bool>();

    try {
        build(next);
        logs_.clear();
        last_result_ = nullptr;
        note("Created replicas " + join(cfg_.replicas, ", ") + " (schema: " + cfg_.schema +
             (cfg_.atomic ? ", atomic_txn" : "") + ")");
    } catch (const std::invalid_argument& e) {
        note(e.what(), true);
    } catch (const std::exception& e) {
        note(std::string("Could not create the replicas: ") + e.what(), true);
    }
    return state();
}

json DashboardState::reset(const json&) {
    try {
        build(cfg_);
        logs_.clear();
        last_result_ = nullptr;
        note("Replicas reset: " + join(cfg_.replicas, ", "));
    } catch (const std::exception& e) {
        note(std::string("Reset failed: ") + e.what(), true);
    }
    return state();
}

json DashboardState::add_replica(const json& body) {
    try {
        std::string id = trim(body.value("id", std::string()));
        if (id.empty()) { // next free letter, then R1, R2, ...
            std::set<std::string> used;
            for (const auto& e : replicas_) used.insert(lower(e.id));
            for (char c = 'A'; c <= 'Z' && id.empty(); ++c) {
                const std::string cand(1, c);
                if (!used.count(lower(cand))) id = cand;
            }
            for (int i = 1; id.empty(); ++i) {
                const std::string cand = "R" + std::to_string(i);
                if (!used.count(lower(cand))) id = cand;
            }
        }
        Config next = cfg_;
        next.replicas.push_back(id);
        const std::string err = validate(next);
        if (!err.empty()) throw std::invalid_argument(err);

        const SchemaDef& def = *find_schema(cfg_.schema);
        const fs::path file = cur_dir_ / (id + ".db");
        std::error_code ec;
        fs::remove(file, ec);
        replicas_.push_back({id, std::make_unique<Replica>(file.string(), id, def.make(), cfg_.atomic)});
        cfg_ = next;
        note("Added replica " + id + " (empty: use \"Sync all replicas\" to bring it up to date)");
    } catch (const std::invalid_argument& e) {
        note(e.what(), true);
    } catch (const std::exception& e) {
        note(std::string("Could not add the replica: ") + e.what(), true);
    }
    return state();
}

json DashboardState::run_sql(const json& body) {
    const std::string target = body.value("target", std::string());
    const std::string sql = body.value("sql", std::string());
    const bool as_txn = body.value("transaction", false);

    last_result_ = nullptr;
    Entry* e = find(target);
    if (!e) {
        note("Unknown replica '" + target + "'.", true);
        return state();
    }
    const std::vector<std::string> stmts = split_statements(sql);
    if (stmts.empty()) {
        note("Nothing to run: the SQL box is empty.", true);
        return state();
    }

    const std::string tag = "[" + target + "] ";
    size_t done = 0;
    try {
        for (const auto& s : stmts) { // refuse before anything runs
            const std::string kw = first_keyword(s);
            if (kw == "attach" || kw == "detach" || kw == "vacuum") {
                throw std::invalid_argument(kw + " is not allowed in the dashboard.");
            }
        }

        Replica& rep = *e->rep;
        auto run_all = [&]() {
            for (const auto& s : stmts) {
                if (first_keyword(s) == "select") {
                    synql::QueryTable t = rep.query_table(s);
                    json res;
                    res["replica"] = target;
                    res["sql"] = s;
                    res["columns"] = t.columns;
                    res["truncated"] = t.rows.size() > kMaxResultRows;
                    if (t.rows.size() > kMaxResultRows) t.rows.resize(kMaxResultRows);
                    res["rows"] = t.rows;
                    last_result_ = std::move(res);
                } else {
                    rep.execute(s);
                }
                ++done;
            }
        };
        if (as_txn) {
            auto tx = rep.transaction(); // validated and replicated together when it goes out of scope
            run_all();
        } else {
            run_all();
        }
        note(tag + trim(sql));
    } catch (const std::exception& ex) {
        const bool integrity = dynamic_cast<const synql::IntegrityError*>(&ex) != nullptr;
        std::string msg = tag + (integrity ? "IntegrityError: " : "Error: ") + ex.what();
        if (as_txn) {
            msg += "  (transaction rolled back: nothing was applied)";
        } else if (done > 0) {
            msg += "  (statement " + std::to_string(done + 1) + " of " + std::to_string(stmts.size()) +
                   " failed; the " + std::to_string(done) + " before it were applied)";
        }
        note(msg, true);
        last_result_ = nullptr;
    }
    return state();
}

json DashboardState::sync(const json& body) {
    const std::string mode = body.value("mode", std::string("all"));
    const std::string from = body.value("from", std::string());
    const std::string to = body.value("to", std::string());
    try {
        if (mode == "all") {
            // Full anti-entropy, as in the reference's run_workload(): each replica receives every other
            // replica's whole state; two rounds so that nothing depends on the order.
            for (int round = 0; round < 2; ++round) {
                for (auto& a : replicas_) {
                    for (auto& b : replicas_) {
                        if (&a != &b) a.rep->receive({b.rep->full_delta()});
                    }
                }
            }
            note("Synced all " + std::to_string(replicas_.size()) + " replicas (full state exchange)");
        } else if (mode == "push" || mode == "both") {
            Entry* a = find(from);
            Entry* b = find(to);
            if (!a || !b) {
                note("Choose two existing replicas (from '" + from + "', to '" + to + "').", true);
            } else if (a == b) {
                note("Choose two different replicas.", true);
            } else if (mode == "push") {
                a->rep->push(*b->rep);
                note("Pushed " + from + " \u2192 " + to + " (only " + from + "'s own deltas not sent yet)");
            } else {
                synql::sync(*a->rep, *b->rep);
                note("Synced " + from + " \u21C4 " + to);
            }
        } else {
            note("Unknown sync mode '" + mode + "'.", true);
        }
    } catch (const std::exception& ex) {
        note(std::string("Sync failed: ") + ex.what(), true);
    }
    return state();
}

json DashboardState::load_scenario(const json& body) {
    const int idx = body.value("index", -1);
    if (cfg_.schema != "contest") {
        note("Scenarios use the contest schema: switch the schema to 'contest' first.", true);
    } else if (idx < 0 || static_cast<size_t>(idx) >= scenarios_.size()) {
        note("Unknown scenario " + std::to_string(idx) + ".", true);
    } else {
        try {
            build(cfg_);
            logs_.clear();
            last_result_ = nullptr;
            const synql::Scenario& sc = scenarios_[static_cast<size_t>(idx)];
            sc.setup(*replicas_[0].rep, *replicas_[1].rep);
            note("Loaded: " + sc.name + " (on replicas " + replicas_[0].id + " and " + replicas_[1].id + ")");
        } catch (const std::exception& ex) {
            note(std::string("Scenario failed: ") + ex.what(), true);
        }
    }
    return state();
}

json DashboardState::state() {
    const SchemaDef& def = *find_schema(cfg_.schema);
    json out;

    json ids = json::array();
    for (const auto& e : replicas_) ids.push_back(e.id);
    out["config"] = {{"replicas", ids}, {"schema", cfg_.schema}, {"atomic", cfg_.atomic}};

    json schemas = json::array();
    for (const auto& d : schema_defs()) schemas.push_back({{"key", d.key}, {"label", d.label}});
    out["schemas"] = schemas;

    json examples = json::array();
    for (const auto& ex : def.examples) examples.push_back({{"label", ex.label}, {"sql", ex.sql}});
    out["examples"] = examples;

    json scenarios = json::array();
    if (cfg_.schema == "contest") {
        for (size_t i = 0; i < scenarios_.size(); ++i) {
            scenarios.push_back({{"index", i}, {"name", scenarios_[i].name}, {"description", scenarios_[i].description}});
        }
    }
    out["scenarios"] = scenarios;

    const std::vector<synql::Relation> relations = replicas_.front().rep->schema().ordered();
    json rel_json = json::array();
    for (const auto& r : relations) {
        json cols = json::array({"id"});
        for (const auto& f : r.fields) cols.push_back(f);
        json fks = json::array();
        for (const auto& fk : r.foreign_keys) fks.push_back({{"field", fk.field}, {"ref", fk.ref}, {"on_delete", fk.on_delete}});
        rel_json.push_back({{"name", r.name}, {"columns", cols}, {"unique", r.unique}, {"foreign_keys", fks}});
    }
    out["schema"] = {{"relations", rel_json}};

    json reps = json::array();
    std::vector<json> dumps;
    std::vector<decltype(std::declval<Replica&>().view())> views;
    for (auto& e : replicas_) {
        json r;
        r["id"] = e.id;

        json tables = json::object();
        for (const auto& rel : relations) {
            json columns = json::array({"id"});
            for (const auto& f : rel.fields) columns.push_back(f);
            json rows = json::array();
            for (const auto& row : e.rep->rows(rel.name)) {
                json cells = json::array();
                for (const auto& col : columns) {
                    const auto it = row.find(col.get<std::string>());
                    cells.push_back(it == row.end() ? json(nullptr) : it->second);
                }
                rows.push_back(std::move(cells));
            }
            tables[rel.name] = {{"columns", columns}, {"rows", rows}};
        }
        r["tables"] = tables;

        json replicated = json::array();
        for (const auto& row : e.rep->replicated_rows()) {
            json o = json::object();
            for (const auto& [k, v] : row) o[k] = v;
            replicated.push_back(std::move(o));
        }
        r["replicated"] = replicated;

        json stats = json::object();
        for (const auto& [k, v] : e.rep->txn_stats()) stats[k] = v;
        r["txn_stats"] = stats;

        dumps.push_back(e.rep->dump_state());
        views.push_back(e.rep->view());
        reps.push_back(std::move(r));
    }
    out["replicas"] = reps;

    bool converged = true;
    for (size_t i = 1; i < dumps.size(); ++i) {
        if (dumps[i] != dumps[0] || views[i] != views[0]) converged = false;
    }
    out["converged"] = converged;

    out["result"] = last_result_;

    json logs = json::array();
    for (const auto& l : logs_) logs.push_back({{"error", l.error}, {"msg", l.msg}});
    out["logs"] = logs;
    return out;
}

} // namespace synql_dashboard
