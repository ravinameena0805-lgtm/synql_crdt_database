// Port of tests/test_repo_parity.py: scenarios from the authors' repository (coast-team/synql, test/test_crr.py),
// plus the compensation-order case that used to diverge from the reference.
#include "common.hpp"

using namespace synql;
using namespace testutil;

namespace {

Schema chain_schema() { // Z -RESTRICT-> Y -CASCADE-> X
    return Schema({
        Relation{"x", {"name"}, {}, {}},
        Relation{"y", {"x"}, {}, {ForeignKey{"x", "x", "CASCADE"}}},
        Relation{"z", {"y"}, {}, {ForeignKey{"y", "y", "RESTRICT"}}},
    });
}

std::vector<std::string> names(Replica& r) { // sorted relation names present in the computed state
    std::vector<std::string> out;
    for (auto& v : r.view()) out.push_back(std::get<0>(v));
    std::sort(out.begin(), out.end());
    return out;
}

using Names = std::vector<std::string>;

} // namespace

// X deleted at A while B inserts Y(x) and Z(y). The RESTRICT reference from Z restores Y, which in turn
// needs X (CASCADE link).
TEST(concur_del_fk_restrict_rec) {
    Env env;
    Replica &A = env.mk_with("A", chain_schema()), &B = env.mk_with("B", chain_schema());
    auto x = A.insert("x", {{"name", "1"}});
    sync(A, B);
    A.remove("x", x);
    auto y = B.insert("y", {{"x", x}});
    B.insert("z", {{"y", y}});
    sync(A, B);
    CHECK(A.view() == B.view());
    CHECK((names(A) == Names{"x", "y", "z"}));
}

TEST(concur_del_fk_cascade) {
    Env env;
    Replica &A = env.mk_with("A", chain_schema()), &B = env.mk_with("B", chain_schema());
    auto x = A.insert("x", {{"name", "1"}});
    sync(A, B);
    A.remove("x", x);
    B.insert("y", {{"x", x}}); // no RESTRICT reference: the deletion wins (remove-win)
    sync(A, B);
    CHECK(A.view() == B.view() && names(A).empty());
}

// Deleting z (the RESTRICT referrer) is compensated: the concurrent insertion of y must not be lost just
// because x was restored only through z (same idea as Figure 19 of the paper).
TEST(compensation_follows_restored_chain) {
    Env env;
    Replica &A = env.mk_with("A", chain_schema()), &B = env.mk_with("B", chain_schema());
    auto x = A.insert("x", {{"name", "1"}});
    sync(A, B);
    A.remove("x", x);
    auto y = B.insert("y", {{"x", x}});
    auto z = B.insert("z", {{"y", y}});
    sync(A, B);
    B.remove("z", z);
    sync(A, B);
    CHECK(A.view() == B.view());
    CHECK((names(A) == Names{"x", "y"})); // y (live) still references x, so x is redone; z is gone
}

namespace {

Schema order_schema() { // d has two RESTRICT FKs (y first, then x) and x -CASCADE-> y: compensation order matters
    return Schema({
        Relation{"y", {"name"}, {}, {}},
        Relation{"x", {"y"}, {}, {ForeignKey{"y", "y", "CASCADE"}}},
        Relation{"l", {"x"}, {}, {ForeignKey{"x", "x", "RESTRICT"}}},
        Relation{"d", {"y", "x"}, {}, {ForeignKey{"y", "y", "RESTRICT"}, ForeignKey{"x", "x", "RESTRICT"}}},
    });
}

} // namespace

// The reference pops its compensation stack from the END; the first C++ port popped from the front, which
// left y marked deleted (flag 1 instead of 2). Values taken from running the Python implementation.
TEST(compensation_order_matches_reference) {
    Env env;
    Replica &A = env.mk_with("A", order_schema()), &B = env.mk_with("B", order_schema());
    auto y = A.insert("y", {{"name", "1"}});
    auto x = A.insert("x", {{"y", y}});
    sync(A, B);
    auto d = A.insert("d", {{"y", y}, {"x", x}});
    A.insert("l", {{"x", x}});
    B.remove("x", x);
    B.remove("y", y);
    sync(A, B);
    CHECK(A.flag("x", x) == 1 && A.flag("y", y) == 1);
    CHECK((names(A) == Names{"d", "l", "x", "y"}));
    A.remove("d", d);
    CHECK(A.flag("x", x) == 2 && A.flag("y", y) == 2);
    CHECK((names(A) == Names{"l", "x", "y"}));
}
