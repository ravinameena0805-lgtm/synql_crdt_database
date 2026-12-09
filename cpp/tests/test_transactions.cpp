// Port of tests/test_transactions.py of the Python reference.
#include "common.hpp"

#include "synql/workload.hpp"

using namespace synql;
using namespace testutil;

TEST(transaction_is_one_delta_with_one_txn_id) {
    Env env;
    Replica& A = env.mk("A");
    {
        auto tx = A.transaction();
        int64_t p = A.execute("INSERT INTO player(name) VALUES('Alice')");
        int64_t c = A.execute("INSERT INTO contest(name) VALUES('C1')");
        A.execute("INSERT INTO enrolled(player, contest) VALUES(?,?)", {p, c});
    }
    auto log = A.local_log();
    CHECK(log.size() == 1 && log[0].at("tuples").size() == 3);
    std::set<std::string> txns;
    for (auto& t : log[0].at("tuples")) txns.insert(t.at("txn").get<std::string>());
    CHECK(txns.size() == 1 && *txns.begin() == log[0].at("txn").get<std::string>());

    A.execute("INSERT INTO player(name) VALUES('Bea')"); // a lone statement is its own transaction
    A.execute("INSERT INTO player(name) VALUES('Cy')");
    log = A.local_log();
    CHECK(log.size() == 3);
    std::set<std::string> ids;
    for (auto& d : log) ids.insert(d.at("txn").get<std::string>());
    CHECK(ids.size() == 3);
}

TEST(transaction_becomes_visible_atomically) {
    Env env;
    Replica &A = env.mk("A"), &B = env.mk("B");
    {
        auto tx = A.transaction();
        int64_t p = A.execute("INSERT INTO player(name) VALUES('Alice')");
        int64_t c = A.execute("INSERT INTO contest(name) VALUES('C1')");
        A.execute("INSERT INTO enrolled(player, contest) VALUES(?,?)", {p, c});
    }
    B.receive(A.local_log()); // the only delivery unit is the transaction
    CHECK(count(B, "player") == 1 && count(B, "contest") == 1 && count(B, "enrolled") == 1);
    CHECK(A.view() == B.view() && A.dump_state() == B.dump_state());
}

namespace {

// B's Bob (tid 2@B) is older than A's transaction, whose tuples get counters >= 5.
Replica& scenario_unique(Env& env, bool atomic) {
    Replica &A = env.mk("A", atomic), &B = env.mk("B", atomic);
    B.execute("INSERT INTO player(name) VALUES('Bob')");
    A.execute("INSERT INTO player(name) VALUES('t1')"); // advance A's clock
    A.execute("INSERT INTO player(name) VALUES('t2')");
    {
        auto tx = A.transaction();
        A.execute("INSERT INTO player(name) VALUES('Bob')");
        A.execute("INSERT INTO contest(name) VALUES('C9')");
    }
    sync(A, B);
    CHECK(A.view() == B.view());
    return A;
}

size_t occurrences(const std::vector<std::string>& v, const std::string& s) { return std::count(v.begin(), v.end(), s); }

} // namespace

TEST(default_policy_keeps_partial_transaction) {
    Env env;
    Replica& A = scenario_unique(env, false);
    CHECK(occurrences(names_of(A, "player"), "Bob") == 1);
    CHECK((names_of(A, "contest") == std::vector<std::string>{"C9"})); // A's Bob lost, C9 survives alone
    CHECK(A.txn_stats().at("partial_transactions") == 1);
}

TEST(atomic_policy_drops_whole_transaction) {
    Env env;
    Replica& A = scenario_unique(env, true);
    CHECK(occurrences(names_of(A, "player"), "Bob") == 1);
    CHECK(names_of(A, "contest").empty()); // C9 dropped with the losing Bob
    CHECK(A.txn_stats().at("partial_transactions") == 0);
}

TEST(dangling_reference_loses_whole_transaction_when_atomic) {
    for (bool atomic : {false, true}) {
        const std::string ctx = atomic ? "atomic" : "default";
        Env env;
        Replica &A = env.mk("A", atomic), &B = env.mk("B", atomic);
        int64_t c1 = A.execute("INSERT INTO contest(name) VALUES('C1')");
        sync(A, B);
        {
            auto tx = A.transaction();
            A.execute("INSERT INTO game(contest) VALUES(?)", {c1});
            A.execute("INSERT INTO player(name) VALUES('Zed')");
        }
        B.execute("DELETE FROM contest WHERE id = 1"); // CASCADE: the concurrent game must go
        sync(A, B);
        CHECK_MSG(A.view() == B.view(), ctx);
        CHECK_MSG((occurrences(names_of(A, "player"), "Zed") == 1) == !atomic, ctx);
        CHECK_MSG(rels(A, "game").empty(), ctx);
    }
}

// A's transaction {Bob, C1}: its C1 loses against C's older C1, so the whole transaction is dropped.
// B's younger Bob, which had lost to A's Bob, is then free to exist (the fixpoint redoes step 3).
TEST(atomic_policy_lets_the_loser_of_a_dropped_winner_survive) {
    Env env;
    Replica &A = env.mk("A", true), &B = env.mk("B", true), &C = env.mk("C", true);
    {
        auto tx = A.transaction(); // counters 1..3
        A.execute("INSERT INTO player(name) VALUES('Bob')");
        A.execute("INSERT INTO contest(name) VALUES('C1')");
    }
    C.execute("INSERT INTO contest(name) VALUES('C1')"); // tid 2@C < 3@A
    B.execute("INSERT INTO player(name) VALUES('x')");   // advance B's clock past A's Bob (2@A)
    B.execute("INSERT INTO player(name) VALUES('y')");
    B.execute("INSERT INTO player(name) VALUES('Bob')");
    for (int round = 0; round < 2; ++round) {
        for (auto [a, b] : std::vector<std::pair<Replica*, Replica*>>{{&A, &B}, {&A, &C}, {&B, &C}}) {
            a->receive({b->full_delta()});
            b->receive({a->full_delta()});
        }
    }
    CHECK(A.view() == B.view() && B.view() == C.view());
    CHECK(A.dump_state() == B.dump_state() && B.dump_state() == C.dump_state());
    CHECK((names_of(A, "contest") == std::vector<std::string>{"C1"}));
    CHECK(occurrences(names_of(A, "player"), "Bob") == 1);
    std::string bob;
    for (auto& v : rels(A, "player")) {
        if (first_value(v) == "Bob") bob = tid_of(v);
    }
    CHECK(bob.size() > 2 && bob.compare(bob.size() - 2, 2, "@B") == 0); // B's Bob, not the dropped A's one
}

TEST(random_transactions_converge) {
    for (bool atomic : {false, true}) {
        for (int seed = 0; seed < 12; ++seed) {
            const std::string ctx = std::string(atomic ? "atomic" : "default") + " seed " + std::to_string(seed);
            Env env;
            std::mt19937 rnd(static_cast<unsigned>(seed));
            std::vector<Replica*> reps = {&env.mk("A", atomic), &env.mk("B", atomic), &env.mk("C", atomic)};
            run_workload(rnd, reps);
            CHECK_MSG(reps[0]->dump_state() == reps[1]->dump_state() && reps[1]->dump_state() == reps[2]->dump_state(), ctx);
            CHECK_MSG(reps[0]->view() == reps[1]->view() && reps[1]->view() == reps[2]->view(), ctx);
            if (atomic) CHECK_MSG(reps[0]->txn_stats().at("partial_transactions") == 0, ctx);
        }
    }
}
