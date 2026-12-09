// Port of tests/test_synql.py of the Python reference.
#include "common.hpp"

#include <numeric>



using namespace synql;
using namespace testutil;

namespace {

struct Base {
    Replica* A;
    Replica* B;
    std::string alice, c1, g;
};

// A and B share: player Alice, contest C1, game on C1 (game -> contest is CASCADE).
Base base(Env& env) {
    Replica& A = env.mk("A");
    Replica& B = env.mk("B");
    Base b{&A, &B, "", "", ""};
    b.alice = A.insert("player", {{"name", "Alice"}});
    b.c1 = A.insert("contest", {{"name", "C1"}});
    b.g = A.insert("game", {{"contest", b.c1}});
    sync(A, B);
    return b;
}

} // namespace

// ------------------------------------------------------------- uniqueness
TEST(unique_conflict_keeps_oldest) {
    Env env;
    Replica &A = env.mk("A"), &B = env.mk("B");
    A.insert("player", {{"name", "Alice"}});
    B.insert("player", {{"name", "Alice"}});
    sync(A, B);
    CHECK(A.view() == B.view());
    auto p = rels(A, "player");
    CHECK(p.size() == 1 && tid_of(p[0]) == "1@A"); // 1@A < 1@B
    CHECK(A.dump_state() == B.dump_state());       // both tuples still in the replicated state
    CHECK(A.dump_state().size() == 2);
}

TEST(autoincrement_ids_are_local) {
    Env env;
    Replica &A = env.mk("A"), &B = env.mk("B");
    A.insert("player", {{"name", "Alice"}});
    B.insert("player", {{"name", "Bea"}});
    sync(A, B);
    auto a = A.rows("player"), b = B.rows("player");
    CHECK(a.size() == 2 && b.size() == 2);
    CHECK(a[0].at("id") == 1 && a[0].at("name") == "Alice" && a[1].at("id") == 2 && a[1].at("name") == "Bea");
    CHECK(b[0].at("id") == 1 && b[0].at("name") == "Bea" && b[1].at("id") == 2 && b[1].at("name") == "Alice");
    CHECK(A.view() == B.view());
}

// --------------------------------------------------- referential integrity
TEST(abort_semantics_add_wins) { // Figure 12
    Env env;
    auto b = base(env);
    b.A->insert("enrolled", {{"player", b.alice}, {"contest", b.c1}});
    b.B->remove("contest", b.c1);
    sync(*b.A, *b.B);
    CHECK(b.A->view() == b.B->view());
    CHECK(rels(*b.A, "contest").size() == 1 && rels(*b.A, "game").size() == 1 && rels(*b.A, "enrolled").size() == 1);
    CHECK(b.A->flag("contest", b.c1) == 1); // still marked deleted in the replicated state
}

TEST(compensated_deletion) { // Figures 18-19
    Env env;
    auto b = base(env);
    auto e = b.A->insert("enrolled", {{"player", b.alice}, {"contest", b.c1}});
    b.B->remove("contest", b.c1);
    sync(*b.A, *b.B);
    b.A->remove("enrolled", e);
    CHECK(b.A->flag("contest", b.c1) == 2); // insertion of contest redone
    sync(*b.A, *b.B);
    CHECK(b.A->view() == b.B->view());
    CHECK(rels(*b.B, "contest").size() == 1 && rels(*b.B, "game").size() == 1 && rels(*b.B, "enrolled").empty());
}

TEST(no_compensation_when_game_already_deleted) { // Figures 20-21
    Env env;
    auto b = base(env);
    auto e = b.A->insert("enrolled", {{"player", b.alice}, {"contest", b.c1}});
    b.B->remove("game", b.g);
    b.B->remove("contest", b.c1);
    sync(*b.A, *b.B);
    CHECK(rels(*b.A, "contest").size() == 1 && rels(*b.A, "game").empty());
    b.A->remove("enrolled", e);
    CHECK(b.A->flag("contest", b.c1) == 1); // no compensation
    sync(*b.A, *b.B);
    CHECK(b.A->view() == b.B->view());
    CHECK(rels(*b.A, "contest").empty() && rels(*b.A, "game").empty());
}

TEST(compensation_on_insert_of_referencing_tuple) { // Figure 22
    Env env;
    auto b = base(env);
    b.A->insert("enrolled", {{"player", b.alice}, {"contest", b.c1}});
    b.B->remove("contest", b.c1);
    sync(*b.A, *b.B);
    auto bob = b.A->insert("player", {{"name", "Bob"}});
    b.A->insert("enrolled", {{"player", bob}, {"contest", b.c1}});
    CHECK(b.A->flag("contest", b.c1) == 2);
}

TEST(cascade_remove_wins) {
    Env env;
    Replica &A = env.mk("A"), &B = env.mk("B");
    auto c1 = A.insert("contest", {{"name", "C1"}});
    sync(A, B);
    A.insert("game", {{"contest", c1}}); // concurrently inserted dependent
    B.remove("contest", c1);
    sync(A, B);
    CHECK(A.view() == B.view());
    CHECK(rels(A, "contest").empty() && rels(A, "game").empty());
}

TEST(local_constraints_still_enforced) {
    Env env;
    auto b = base(env);
    b.A->insert("enrolled", {{"player", b.alice}, {"contest", b.c1}});
    CHECK_THROWS_AS(b.A->remove("contest", b.c1), IntegrityError);                                  // RESTRICT
    CHECK_THROWS_AS(b.A->insert("player", {{"name", "Alice"}}), IntegrityError);                     // unique
    CHECK_THROWS_AS(b.A->insert("enrolled", {{"player", "99@A"}, {"contest", b.c1}}), IntegrityError); // dangling FK
}

// ------------------------------------------------- convergence / SEC
TEST(all_delivery_orders_converge) { // scenario of Figure 8
    Env env;
    Replica &O = env.mk("O"), &A = env.mk("A"), &B = env.mk("B");
    auto p1 = O.insert("player", {{"name", "P1"}});
    auto p2 = O.insert("player", {{"name", "P2"}});
    auto c1 = O.insert("contest", {{"name", "C1"}});
    sync(O, A);
    sync(O, B);
    auto e = A.insert("enrolled", {{"player", p1}, {"contest", c1}});
    A.update("enrolled", e, "player", p2);
    B.remove("player", p1);
    sync(A, B);
    auto expected_view = A.view();
    auto expected_state = A.dump_state();
    CHECK(B.view() == expected_view);

    bool found = false;
    for (auto& v : expected_view) {
        if (std::get<0>(v) == "enrolled" && std::get<1>(v) == e) {
            std::vector<std::pair<std::string, json>> want = {{"player", p2}, {"contest", c1}};
            found = std::get<2>(v) == want;
        }
    }
    CHECK(found);
    for (auto& v : rels(A, "player")) CHECK(tid_of(v) != p1);

    auto base_log = O.local_log();
    std::vector<json> others = A.local_log();
    for (auto& d : B.local_log()) others.push_back(d);
    CHECK(others.size() == 3);

    std::vector<size_t> idx(others.size());
    std::iota(idx.begin(), idx.end(), 0);
    int n = 0;
    do {
        Replica& R = env.mk("R" + std::to_string(n++));
        R.receive(base_log);
        for (size_t i : idx) R.receive({others[i]}); // one delta at a time, any order
        CHECK_MSG(R.view() == expected_view, "permutation " + std::to_string(n));
        CHECK_MSG(R.dump_state() == expected_state, "permutation " + std::to_string(n));
    } while (std::next_permutation(idx.begin(), idx.end()));
    CHECK(n == 6);
}

namespace {

// One random application-level operation on the direct (CRDT) API, as in the reference test.
void random_op(std::mt19937& rnd, Replica& rep) {
    static const std::vector<std::string> rels_ = {"player", "contest", "game", "enrolled"};
    static const std::vector<std::string> kinds = {"insert", "insert", "delete", "update"};
    static const std::vector<std::string> names = {"x", "y", "z"};
    auto live = [&](const std::string& rel) {
        std::vector<std::string> out;
        for (auto& v : rep.view()) {
            if (std::get<0>(v) == rel) out.push_back(std::get<1>(v));
        }
        return out;
    };
    const std::string& rel = pick(rnd, rels_);
    const std::string& kind = pick(rnd, kinds);
    const Relation& r = rep.schema()[rel];
    auto fk_of = [&](const std::string& f) -> const ForeignKey* {
        for (auto& x : r.foreign_keys) {
            if (x.field == f) return &x;
        }
        return nullptr;
    };
    try {
        if (kind == "insert") {
            std::unordered_map<std::string, json> vals;
            for (auto& f : r.fields) {
                if (const ForeignKey* fk = fk_of(f)) {
                    auto c = live(fk->ref);
                    if (c.empty()) return;
                    vals[f] = pick(rnd, c);
                } else {
                    vals[f] = pick(rnd, names);
                }
            }
            rep.insert(rel, vals);
        } else {
            auto c = live(rel);
            if (c.empty()) return;
            const std::string t = pick(rnd, c);
            if (kind == "delete") {
                rep.remove(rel, t);
            } else {
                const std::string& f = pick(rnd, r.fields);
                if (const ForeignKey* fk = fk_of(f)) {
                    auto cand = live(fk->ref);
                    if (cand.empty()) return;
                    rep.update(rel, t, f, pick(rnd, cand));
                } else {
                    rep.update(rel, t, f, pick(rnd, names));
                }
            }
        }
    } catch (const IntegrityError&) {
    }
}

} // namespace

TEST(random_concurrent_ops_converge_and_keep_integrity) {
    for (int seed = 0; seed < 25; ++seed) {
        const std::string ctx = "seed " + std::to_string(seed);
        Env env;
        std::mt19937 rnd(static_cast<unsigned>(seed));
        std::vector<Replica*> reps = {&env.mk("A"), &env.mk("B"), &env.mk("C")};
        for (int i = 0; i < 40; ++i) {
            random_op(rnd, *pick(rnd, reps));
            if (chance(rnd, 0.2)) {
                size_t a = std::uniform_int_distribution<size_t>(0, 2)(rnd);
                size_t b = (a + 1 + std::uniform_int_distribution<size_t>(0, 1)(rnd)) % 3;
                reps[a]->receive({reps[b]->full_delta()});
            }
        }
        anti_entropy(reps);
        CHECK_MSG(reps[0]->dump_state() == reps[1]->dump_state() && reps[1]->dump_state() == reps[2]->dump_state(), ctx);
        CHECK_MSG(reps[0]->view() == reps[1]->view() && reps[1]->view() == reps[2]->view(), ctx);
        for (const char* rel : {"player", "contest"}) { // uniqueness holds in the computed state
            auto names = names_of(*reps[0], rel);
            std::set<std::string> uniq(names.begin(), names.end());
            CHECK_MSG(names.size() == uniq.size(), ctx);
        }
    }
}
