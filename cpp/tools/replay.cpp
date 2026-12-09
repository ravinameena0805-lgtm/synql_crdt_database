// Replays a JSON script of operations on N replicas and prints their final state as JSON.
// tools/parity/compare.py generates random scripts, replays them with this program AND with the Python
// reference implementation, and checks that both give exactly the same result (differential testing).
//
//   synql_replay script.json          (or: synql_replay - < script.json)
//
// script = {"schema": "contest"|"chain"|"order", "atomic": bool, "replicas": ["A","B"], "ops": [...]}
// op     = {"op":"sql",     "r":"A", "sql":"...", "params":[1,"x",{"ref":["contest",3]}]}
//        | {"op":"txn",     "r":"A", "stmts":[<sql ops>]}
//        | {"op":"receive", "to":"A", "from":"B"}      (to.receive([from.full_delta()]))
//        | {"op":"push",    "from":"A","to":"B"}
//        | {"op":"sync",    "a":"A",   "b":"B"}
// {"ref":[table, i]} = the i-th (modulo the row count) local id of that table; the statement is skipped
// when the table is empty.
#include "synql/replica.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <random>
#include <sstream>

using namespace synql;
namespace fs = std::filesystem;

static Schema chain_schema() { // Z -RESTRICT-> Y -CASCADE-> X
    return Schema({
        Relation{"x", {"name"}, {}, {}},
        Relation{"y", {"x"}, {}, {ForeignKey{"x", "x", "CASCADE"}}},
        Relation{"z", {"y"}, {}, {ForeignKey{"y", "y", "RESTRICT"}}},
    });
}

static Schema order_schema() { // compensation-order sensitive
    return Schema({
        Relation{"y", {"name"}, {}, {}},
        Relation{"x", {"y"}, {}, {ForeignKey{"y", "y", "CASCADE"}}},
        Relation{"l", {"x"}, {}, {ForeignKey{"x", "x", "RESTRICT"}}},
        Relation{"d", {"y", "x"}, {}, {ForeignKey{"y", "y", "RESTRICT"}, ForeignKey{"x", "x", "RESTRICT"}}},
    });
}

static Schema make_schema(const std::string& name) {
    if (name == "contest") return contest_schema();
    if (name == "chain") return chain_schema();
    if (name == "order") return order_schema();
    throw std::invalid_argument("unknown schema " + name);
}

// Runs one SQL statement; returns false when it was skipped (a {"ref"} to an empty table).
static bool exec_stmt(Replica& r, const json& op) {
    std::vector<json> params;
    for (const auto& p : op.at("params")) {
        if (p.is_object()) {
            const std::string table = p.at("ref").at(0).get<std::string>();
            const int64_t idx = p.at("ref").at(1).get<int64_t>();
            std::vector<json> ids;
            for (auto& row : r.rows(table)) ids.push_back(row.at("id"));
            if (ids.empty()) return false;
            params.push_back(ids[static_cast<size_t>(idx) % ids.size()]);
        } else {
            params.push_back(p);
        }
    }
    r.execute(op.at("sql").get<std::string>(), params);
    return true;
}

template <typename F>
static std::string classify(F&& f) {
    try {
        f();
        return "ok";
    } catch (const IntegrityError&) {
        return "IntegrityError";
    } catch (const std::exception&) {
        return "error";
    }
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: synql_replay script.json | -\n";
        return 2;
    }
    json script;
    if (std::string(argv[1]) == "-") {
        script = json::parse(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
    } else {
        std::ifstream in(argv[1]);
        if (!in) {
            std::cerr << "cannot read " << argv[1] << "\n";
            return 2;
        }
        script = json::parse(in);
    }

    std::random_device rd;
    std::ostringstream suffix;
    suffix << std::hex << rd() << rd();
    const fs::path dir = fs::temp_directory_path() / ("synql_replay_" + suffix.str());
    fs::create_directories(dir);

    json out;
    {
        const bool atomic = script.value("atomic", false);
        const std::string schema_name = script.at("schema").get<std::string>();
        std::vector<std::string> ids;
        std::map<std::string, std::unique_ptr<Replica>> reps;
        for (const auto& id : script.at("replicas")) {
            ids.push_back(id.get<std::string>());
            reps[ids.back()] = std::make_unique<Replica>((dir / (ids.back() + ".db")).string(), ids.back(), make_schema(schema_name), atomic);
        }

        json results = json::array();
        for (const auto& op : script.at("ops")) {
            const std::string kind = op.at("op").get<std::string>();
            if (kind == "sql") {
                Replica& r = *reps.at(op.at("r").get<std::string>());
                results.push_back(classify([&] { exec_stmt(r, op); }));
            } else if (kind == "txn") {
                Replica& r = *reps.at(op.at("r").get<std::string>());
                results.push_back(classify([&] {
                    auto tx = r.transaction();
                    for (const auto& s : op.at("stmts")) exec_stmt(r, s);
                }));
            } else if (kind == "receive") {
                Replica& to = *reps.at(op.at("to").get<std::string>());
                Replica& from = *reps.at(op.at("from").get<std::string>());
                results.push_back(classify([&] { to.receive({from.full_delta()}); }));
            } else if (kind == "push") {
                Replica& from = *reps.at(op.at("from").get<std::string>());
                Replica& to = *reps.at(op.at("to").get<std::string>());
                results.push_back(classify([&] { from.push(to); }));
            } else if (kind == "sync") {
                Replica& a = *reps.at(op.at("a").get<std::string>());
                Replica& b = *reps.at(op.at("b").get<std::string>());
                results.push_back(classify([&] { sync(a, b); }));
            } else {
                throw std::invalid_argument("unknown op " + kind);
            }
        }

        out["results"] = results;
        json replicas = json::object();
        for (const auto& id : ids) {
            Replica& r = *reps.at(id);
            json j;
            json view = json::array();
            for (const auto& [rel, tid, fields] : r.view()) {
                json fs_arr = json::array();
                for (const auto& [f, v] : fields) fs_arr.push_back(json::array({f, v}));
                view.push_back(json::array({rel, tid, fs_arr}));
            }
            j["view"] = view;
            j["dump"] = r.dump_state();
            j["log"] = r.local_log();
            json rows = json::object();
            for (const auto& rel : r.schema().ordered()) {
                json arr = json::array();
                for (const auto& row : r.rows(rel.name)) {
                    json o = json::object();
                    for (const auto& [k, v] : row) o[k] = v;
                    arr.push_back(o);
                }
                rows[rel.name] = arr;
            }
            j["rows"] = rows;
            replicas[id] = j;
        }
        out["replicas"] = replicas;
    } // replicas closed here
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::cout << out.dump() << "\n";
    return 0;
}
