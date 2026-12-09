// Port of tests/test_sql_layer.py of the Python reference.
#include "common.hpp"

#include <fstream>

using namespace synql;
using namespace testutil;

namespace {

struct Pair {
    Replica* A;
    Replica* B;
};

// A and B share Alice, contest C1 and a game on C1, all created with plain SQL.
Pair seeded(Env& env) {
    Replica& A = env.mk("A");
    Replica& B = env.mk("B");
    A.execute("INSERT INTO player(name) VALUES('Alice')");
    A.execute("INSERT INTO contest(name) VALUES('C1')");
    A.execute("INSERT INTO game(contest) VALUES(1)");
    sync(A, B);
    return {&A, &B};
}

} // namespace

TEST(sql_insert_is_replicated_with_local_ids) {
    Env env;
    Replica &A = env.mk("A"), &B = env.mk("B");
    A.execute("INSERT INTO player(name) VALUES('Alice')");
    B.execute("INSERT INTO player(name) VALUES('Bea')");
    sync(A, B);
    auto a = A.rows("player"), b = B.rows("player");
    CHECK(a.size() == 2 && b.size() == 2);
    CHECK(a[0].at("id") == 1 && a[0].at("name") == "Alice" && a[1].at("id") == 2 && a[1].at("name") == "Bea");
    CHECK(b[0].at("id") == 1 && b[0].at("name") == "Bea" && b[1].at("id") == 2 && b[1].at("name") == "Alice");
    CHECK(A.view() == B.view());
}

TEST(sql_unique_conflict_across_replicas) {
    Env env;
    Replica &A = env.mk("A"), &B = env.mk("B");
    A.execute("INSERT INTO player(name) VALUES('Alice')");
    B.execute("INSERT INTO player(name) VALUES('Alice')");
    sync(A, B);
    CHECK(count(A, "player") == 1 && count(B, "player") == 1);
    CHECK(A.view() == B.view());
}

TEST(sql_unique_violation_is_local_error) {
    Env env;
    auto [A, B] = seeded(env);
    CHECK_THROWS_AS(A->execute("INSERT INTO player(name) VALUES('Alice')"), IntegrityError);
    CHECK(count(*A, "player") == 1);
}

TEST(sql_abort_semantics_and_compensated_delete) { // Figures 12 and 19, via SQL
    Env env;
    auto [A, B] = seeded(env);
    A->execute("INSERT INTO enrolled(player, contest) VALUES(1, 1)");
    B->execute("DELETE FROM contest WHERE id = 1"); // no cascade needed in the user table
    sync(*A, *B);
    CHECK(A->view() == B->view());
    CHECK(count(*A, "contest") == 1 && count(*A, "game") == 1 && count(*A, "enrolled") == 1);
    auto c1 = A->find("contest", {{"name", "C1"}});
    CHECK(c1.has_value());
    CHECK(A->flag("contest", *c1) == 1);
    A->execute("DELETE FROM enrolled");
    CHECK(A->flag("contest", *c1) == 2); // compensation
    sync(*A, *B);
    CHECK(A->view() == B->view());
    CHECK(count(*B, "contest") == 1 && count(*B, "game") == 1 && count(*B, "enrolled") == 0);
}

TEST(sql_cascade_hides_dependents_without_marking_them) {
    Env env;
    auto [A, B] = seeded(env);
    auto game = A->find("game", {{"contest", *A->find("contest", {{"name", "C1"}})}});
    CHECK(game.has_value());
    A->execute("DELETE FROM contest WHERE id = 1");
    CHECK(count(*A, "contest") == 0 && count(*A, "game") == 0); // removed by the computed state
    CHECK(A->flag("game", *game) == 0);                          // but not marked deleted (paper, Fig 18)
}

TEST(sql_explicit_delete_of_already_hidden_dependent) {
    Env env;
    auto [A, B] = seeded(env);
    {
        auto tx = A->transaction();
        A->execute("DELETE FROM contest WHERE id = 1");
        A->execute("DELETE FROM game WHERE id = 1"); // the app also deletes the dependent
    }
    auto game = A->query("SELECT tid FROM _synql_map WHERE rel='game'").at(0).at("tid").get<std::string>();
    CHECK(A->flag("game", game) == 1);
    sync(*A, *B);
    CHECK(A->view() == B->view());
}

TEST(sql_restrict_violation_rolls_back) {
    Env env;
    auto [A, B] = seeded(env);
    A->execute("INSERT INTO enrolled(player, contest) VALUES(1, 1)");
    CHECK_THROWS_AS(A->execute("DELETE FROM contest WHERE id = 1"), IntegrityError);
    CHECK(count(*A, "contest") == 1); // user table restored
}

TEST(sql_dangling_reference_rejected) {
    Env env;
    auto [A, B] = seeded(env);
    CHECK_THROWS_AS(A->execute("INSERT INTO enrolled(player, contest) VALUES(1, 99)"), IntegrityError);
    CHECK(count(*A, "enrolled") == 0);
}

TEST(sql_update_and_convergence) {
    Env env;
    auto [A, B] = seeded(env);
    A->execute("INSERT INTO player(name) VALUES('Bea')");
    sync(*A, *B);
    A->execute("INSERT INTO enrolled(player, contest) VALUES(1, 1)");
    A->execute("UPDATE enrolled SET player = 2");
    B->execute("DELETE FROM player WHERE name = 'Alice'");
    sync(*A, *B);
    CHECK(A->view() == B->view());
    auto rows = A->query("SELECT p.name FROM enrolled e JOIN player p ON p.id = e.player");
    CHECK(rows.size() == 1 && rows[0].at("name") == "Bea");
}

TEST(sql_id_is_immutable) {
    Env env;
    auto [A, B] = seeded(env);
    CHECK_THROWS_AS(A->execute("UPDATE player SET id = 7"), std::exception);
}

TEST(sql_transaction_discarded_on_error) {
    Env env;
    auto [A, B] = seeded(env);
    bool caught = false;
    try {
        auto tx = A->transaction();
        A->execute("INSERT INTO player(name) VALUES('Zed')");
        throw std::runtime_error("boom");
    } catch (const std::runtime_error&) {
        caught = true;
    }
    CHECK(caught);
    CHECK(count(*A, "player") == 1);
}

TEST(sql_pending_changes_survive_reopen) {
    Env env;
    const std::string path = env.path("a.db");
    {
        Replica A(path, "A", contest_schema());
        A.execute("INSERT INTO player(name) VALUES('Alice')");
        // A change that was captured by the triggers but never flushed (a crash before flush()):
        // done through a second raw connection, because Replica::execute() would flush right away.
        sqlite3* raw = nullptr;
        CHECK(sqlite3_open(path.c_str(), &raw) == SQLITE_OK);
        CHECK(sqlite3_exec(raw, "INSERT INTO player(name) VALUES('Crash')", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);
    }
    Replica A2(path, "A", contest_schema());
    auto rows = A2.rows("player");
    CHECK(rows.size() == 2 && rows[0].at("name") == "Alice" && rows[1].at("name") == "Crash");
    CHECK(A2.dump_state().size() == 2);
}

TEST(sql_random_ops_converge) {
    static const std::vector<std::string> rels_ = {"player", "contest", "game", "enrolled"};
    static const std::vector<std::string> kinds = {"i", "i", "d", "u"};
    static const std::vector<std::string> names = {"x", "y", "z"};
    for (int seed = 0; seed < 15; ++seed) {
        const std::string ctx = "seed " + std::to_string(seed);
        Env env;
        std::mt19937 rnd(static_cast<unsigned>(seed));
        std::vector<Replica*> reps = {&env.mk("A"), &env.mk("B"), &env.mk("C")};
        for (int step = 0; step < 40; ++step) {
            Replica& r = *pick(rnd, reps);
            const std::string& rel = pick(rnd, rels_);
            auto ids = [&](const std::string& t) {
                std::vector<int64_t> out;
                for (auto& x : r.rows(t)) out.push_back(x.at("id").get<int64_t>());
                return out;
            };
            try {
                const std::string& k = pick(rnd, kinds);
                if (k == "i") {
                    if (rel == "player" || rel == "contest") {
                        r.execute("INSERT INTO " + rel + "(name) VALUES(?)", {pick(rnd, names)});
                    } else if (rel == "game" && !ids("contest").empty()) {
                        r.execute("INSERT INTO game(contest) VALUES(?)", {pick(rnd, ids("contest"))});
                    } else if (rel == "enrolled" && !ids("player").empty() && !ids("contest").empty()) {
                        r.execute("INSERT INTO enrolled(player, contest) VALUES(?,?)",
                                  {pick(rnd, ids("player")), pick(rnd, ids("contest"))});
                    }
                } else if (k == "d" && !ids(rel).empty()) {
                    r.execute("DELETE FROM " + rel + " WHERE id = ?", {pick(rnd, ids(rel))});
                } else if (k == "u" && !ids(rel).empty()) {
                    if (rel == "player" || rel == "contest") {
                        r.execute("UPDATE " + rel + " SET name = ? WHERE id = ?", {pick(rnd, names), pick(rnd, ids(rel))});
                    } else if (rel == "game" && !ids("contest").empty()) {
                        r.execute("UPDATE game SET contest = ? WHERE id = ?", {pick(rnd, ids("contest")), pick(rnd, ids(rel))});
                    }
                }
            } catch (const IntegrityError&) {
            }
            if (chance(rnd, 0.2)) {
                size_t a = std::uniform_int_distribution<size_t>(0, 2)(rnd);
                size_t b = (a + 1 + std::uniform_int_distribution<size_t>(0, 1)(rnd)) % 3;
                reps[a]->receive({reps[b]->full_delta()});
            }
        }
        anti_entropy(reps);
        CHECK_MSG(reps[0]->dump_state() == reps[1]->dump_state() && reps[1]->dump_state() == reps[2]->dump_state(), ctx);
        CHECK_MSG(reps[0]->view() == reps[1]->view() && reps[1]->view() == reps[2]->view(), ctx);
    }
}

// ----- behaviours specific to the C++ port (not in the Python suite)
TEST(sql_two_statements_in_one_call_are_rejected) {
    // sqlite3_prepare_v2 silently ignores everything after the first statement; Python's sqlite3 raises
    Env env;
    Replica& A = env.mk("A");
    CHECK_THROWS_AS(A.execute("INSERT INTO player(name) VALUES('a'); INSERT INTO player(name) VALUES('b')"), std::invalid_argument);
    CHECK(count(A, "player") == 0);
    A.execute("INSERT INTO player(name) VALUES('a');  -- trailing ; and comment are fine");
    CHECK(count(A, "player") == 1);
}

TEST(sql_non_integer_foreign_key_is_an_integrity_error) {
    Env env;
    auto [A, B] = seeded(env);
    CHECK_THROWS_AS(A->execute("INSERT INTO enrolled(player, contest) VALUES('abc', 1)"), IntegrityError);
    CHECK(count(*A, "enrolled") == 0);
    A->execute("INSERT INTO enrolled(player, contest) VALUES(1, 1)"); // still usable
    CHECK(count(*A, "enrolled") == 1);
}

TEST(sql_query_table_keeps_column_order) {
    Env env;
    auto [A, B] = seeded(env);
    auto t = A->query_table("SELECT name AS z_name, id AS a_id FROM player");
    CHECK(t.columns.size() == 2 && t.columns[0] == "z_name" && t.columns[1] == "a_id");
    CHECK(t.rows.size() == 1 && t.rows[0][0] == "Alice" && t.rows[0][1] == 1);
}

TEST(sql_nested_transactions_stay_atomic) {
    Env env;
    Replica& A = env.mk("A");
    bool caught = false;
    try {
        auto outer = A.transaction();
        A.execute("INSERT INTO contest(name) VALUES('X')");
        {
            auto inner = A.transaction();
            A.execute("INSERT INTO contest(name) VALUES('Y')");
        }
        A.execute("INSERT INTO player(name) VALUES('P')");
        A.execute("INSERT INTO player(name) VALUES('P')"); // fails: the whole outer transaction must go
    } catch (const IntegrityError&) {
        caught = true;
    }
    CHECK(caught);
    CHECK(count(A, "contest") == 0 && count(A, "player") == 0);
    CHECK(A.local_log().empty());
}

TEST(a_malformed_delta_does_not_wedge_the_replica) {
    Env env;
    Replica& A = env.mk("A");
    CHECK_THROWS_AS(A.receive({json{{"tuples", json::array({json{{"rel", "player"}}})}}}), std::exception);
    A.execute("INSERT INTO player(name) VALUES('Zed')"); // used to fail: "cannot start a transaction within a transaction"
    CHECK(count(A, "player") == 1);
}

TEST(flag_of_a_missing_tuple_throws) {
    Env env;
    Replica& A = env.mk("A");
    CHECK_THROWS_AS(A.flag("player", "999@A"), std::out_of_range);
}

TEST(opening_a_non_database_file_throws_cleanly) {
    Env env;
    { std::ofstream(env.path("junk.db")) << std::string(4096, 'x'); }
    CHECK_THROWS_AS(Replica(env.path("junk.db"), "J", contest_schema()), std::exception);
}

TEST(replica_ids_with_at_sign_are_rejected) {
    Env env;
    CHECK_THROWS_AS(Replica(env.path("q.db"), "a@b", contest_schema()), std::invalid_argument);
}
