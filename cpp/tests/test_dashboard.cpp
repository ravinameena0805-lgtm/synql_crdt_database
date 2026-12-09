// Tests of the dashboard backend (the Python reference tests its Streamlit page with AppTest; here the
// logic behind the page is tested directly, without HTTP).
#include "common.hpp"

#include "dashboard_state.hpp"

using namespace synql_dashboard;
using testutil::Env;

namespace {

json sql(DashboardState& d, const std::string& target, const std::string& text, bool txn = false) {
    return d.run_sql({{"target", target}, {"sql", text}, {"transaction", txn}});
}
json sync_all(DashboardState& d) { return d.sync({{"mode", "all"}}); }
bool last_is_error(const json& st) { return !st.at("logs").empty() && st.at("logs")[0].at("error").get<bool>(); }
std::string last_msg(const json& st) { return st.at("logs").at(0).at("msg").get<std::string>(); }

const json& replica_json(const json& st, const std::string& id) {
    for (const auto& r : st.at("replicas")) {
        if (r.at("id") == id) return r;
    }
    throw std::runtime_error("no replica " + id);
}
size_t rows_of(const json& st, const std::string& id, const std::string& rel) {
    return replica_json(st, id).at("tables").at(rel).at("rows").size();
}

} // namespace

// Python: test_dashboard_fig12_flow
TEST(dashboard_fig12_flow) {
    DashboardState d;
    auto st = d.load_scenario({{"index", 2}}); // "Abort semantics: enrol vs delete contest (Fig 12)"
    CHECK(st.at("converged") == false);        // not converged yet
    st = sync_all(d);
    CHECK(st.at("converged") == true);
    st = sql(d, "A", "DELETE FROM enrolled;");
    CHECK(!last_is_error(st));
    st = sync_all(d);
    CHECK(st.at("converged") == true);
    for (auto& l : st.at("logs")) CHECK(l.at("error") == false); // no SQL error in the log
    CHECK(rows_of(st, "B", "contest") == 1 && rows_of(st, "B", "game") == 1 && rows_of(st, "B", "enrolled") == 0);
}

// Python: test_dashboard_reports_errors
TEST(dashboard_reports_errors) {
    DashboardState d;
    auto st = sql(d, "A", "INSERT INTO enrolled(player, contest) VALUES(1, 1);");
    CHECK(last_is_error(st)); // dangling reference rejected, shown in the log
    CHECK(last_msg(st).find("IntegrityError") != std::string::npos);
    CHECK(rows_of(st, "A", "enrolled") == 0);
}

TEST(dashboard_all_scenarios_load_on_two_replicas) {
    DashboardState d;
    for (int i = 0; i < 5; ++i) {
        auto st = d.load_scenario({{"index", i}});
        CHECK_MSG(!last_is_error(st), "scenario " + std::to_string(i));
        st = sync_all(d);
        CHECK_MSG(st.at("converged") == true, "scenario " + std::to_string(i));
    }
}

TEST(dashboard_three_replicas_converge_with_sync_all) {
    DashboardState d(Config{{"A", "B", "C"}, "contest", false});
    sql(d, "A", "INSERT INTO player(name) VALUES('Alice')");
    sql(d, "B", "INSERT INTO player(name) VALUES('Bea')");
    auto st = sql(d, "C", "INSERT INTO player(name) VALUES('Cy')");
    CHECK(st.at("converged") == false);
    st = sync_all(d);
    CHECK(st.at("converged") == true);
    for (const char* id : {"A", "B", "C"}) CHECK(rows_of(st, id, "player") == 3);
}

TEST(dashboard_push_relays_only_own_deltas) {
    DashboardState d(Config{{"A", "B", "C"}, "contest", false});
    sql(d, "A", "INSERT INTO player(name) VALUES('Alice')");
    sql(d, "B", "INSERT INTO player(name) VALUES('Bea')");
    d.sync({{"mode", "push"}, {"from", "A"}, {"to", "B"}});
    auto st = d.sync({{"mode", "push"}, {"from", "B"}, {"to", "C"}});
    // C only gets B's own delta (Bea), not A's Alice that B received: this is why "sync all" exists
    CHECK(rows_of(st, "C", "player") == 1);
    CHECK(rows_of(st, "B", "player") == 2);
    st = sync_all(d);
    CHECK(st.at("converged") == true && rows_of(st, "C", "player") == 2);
}

TEST(dashboard_sync_validation) {
    DashboardState d;
    CHECK(last_is_error(d.sync({{"mode", "push"}, {"from", "A"}, {"to", "A"}})));
    CHECK(last_is_error(d.sync({{"mode", "push"}, {"from", "A"}, {"to", "Z"}})));
    CHECK(last_is_error(d.sync({{"mode", "teleport"}})));
}

TEST(dashboard_add_replica_and_catch_up) {
    DashboardState d;
    sql(d, "A", "INSERT INTO player(name) VALUES('Alice')");
    sync_all(d);
    auto st = d.add_replica(json::object());
    CHECK(!last_is_error(st));
    CHECK(st.at("config").at("replicas") == json::array({"A", "B", "C"}));
    CHECK(rows_of(st, "C", "player") == 0);
    CHECK(st.at("converged") == false);
    st = sync_all(d);
    CHECK(st.at("converged") == true && rows_of(st, "C", "player") == 1);
    st = d.add_replica({{"id", "zed"}});
    CHECK(st.at("config").at("replicas").size() == 4);
}

TEST(dashboard_configure_validates_ids) {
    DashboardState d;
    for (const char* bad : {"A", "A,A", "A,a", "A,B@C", "A,B/../x", "A,", "A,B,C,D,E,F,G,H,I", "averyveryverylongid,B"}) {
        auto st = d.configure({{"replicas", bad}});
        CHECK_MSG(last_is_error(st), bad);
        CHECK_MSG(st.at("config").at("replicas") == json::array({"A", "B"}), bad); // untouched
    }
    CHECK(last_is_error(d.configure({{"schema", "nope"}})));
    auto st = d.configure({{"replicas", "X, Y;Z"}});
    CHECK(!last_is_error(st) && st.at("config").at("replicas") == json::array({"X", "Y", "Z"}));
    CHECK(st.at("logs").size() == 1); // a new session starts with a clean log
}

TEST(dashboard_configure_accepts_json_array_and_atomic) {
    DashboardState d;
    auto st = d.configure({{"replicas", json::array({"P", "Q"})}, {"atomic", true}});
    CHECK(!last_is_error(st) && st.at("config").at("atomic") == true);
    CHECK(d.replica("P") != nullptr && d.replica("Q") != nullptr && d.replica("A") == nullptr);
}

TEST(dashboard_select_returns_columns_in_query_order) {
    DashboardState d;
    sql(d, "A", "INSERT INTO player(name) VALUES('Alice'); INSERT INTO contest(name) VALUES('C1');");
    sql(d, "A", "INSERT INTO enrolled(player, contest) VALUES(1, 1)");
    auto st = sql(d, "A", "SELECT c.name AS contest, p.name AS player FROM enrolled e JOIN player p ON p.id = e.player JOIN contest c ON c.id = e.contest");
    CHECK(!last_is_error(st));
    const auto& r = st.at("result");
    CHECK(r.at("columns") == json::array({"contest", "player"})); // not alphabetical
    CHECK(r.at("rows") == json::array({json::array({"C1", "Alice"})}));
    CHECK(sql(d, "A", "INSERT INTO player(name) VALUES('Bea')").at("result").is_null()); // cleared by the next run
}

TEST(dashboard_semicolons_inside_strings_and_comments) {
    CHECK((split_statements("INSERT INTO t VALUES('a;b'); INSERT INTO t VALUES(\"c;d\")") ==
           std::vector<std::string>{"INSERT INTO t VALUES('a;b')", "INSERT INTO t VALUES(\"c;d\")"}));
    CHECK((split_statements("select 1 -- a;b\n; select 2 /* x;y */") ==
           std::vector<std::string>{"select 1 -- a;b", "select 2 /* x;y */"}));
    CHECK((split_statements("INSERT INTO t VALUES('it''s;ok')") == std::vector<std::string>{"INSERT INTO t VALUES('it''s;ok')"}));
    CHECK(split_statements("  ;; -- only a comment\n ; /* and another */ ").empty());

    DashboardState d;
    auto st = sql(d, "A", "INSERT INTO player(name) VALUES('a;b'); -- note; with semicolon\nINSERT INTO player(name) VALUES('c');");
    CHECK(!last_is_error(st));
    CHECK(st.at("replicas")[0].at("tables").at("player").at("rows").at(0).at(1) == "a;b");
    CHECK(rows_of(st, "A", "player") == 2);
}

TEST(dashboard_multi_statement_error_reporting) {
    DashboardState d;
    auto st = sql(d, "A", "INSERT INTO player(name) VALUES('Zed'); INSERT INTO player(name) VALUES('Zed');");
    CHECK(last_is_error(st));
    CHECK(last_msg(st).find("statement 2 of 2") != std::string::npos);
    CHECK(rows_of(st, "A", "player") == 1); // the first statement was applied

    st = sql(d, "B", "INSERT INTO player(name) VALUES('Zed'); INSERT INTO player(name) VALUES('Zed');", true);
    CHECK(last_is_error(st));
    CHECK(last_msg(st).find("rolled back") != std::string::npos);
    CHECK(rows_of(st, "B", "player") == 0); // as one transaction: nothing applied
}

TEST(dashboard_run_as_transaction_is_one_delta) {
    DashboardState d;
    auto st = sql(d, "A", "INSERT INTO player(name) VALUES('Alice'); INSERT INTO contest(name) VALUES('C1');", true);
    CHECK(!last_is_error(st));
    CHECK(d.replica("A")->local_log().size() == 1);
    sql(d, "B", "INSERT INTO player(name) VALUES('Bea'); INSERT INTO contest(name) VALUES('C2');", false);
    CHECK(d.replica("B")->local_log().size() == 2);
}

TEST(dashboard_blocks_attach_and_unknown_targets) {
    DashboardState d;
    CHECK(last_is_error(sql(d, "A", "ATTACH DATABASE '/tmp/evil.db' AS e")));
    CHECK(last_is_error(sql(d, "A", "vacuum")));
    CHECK(last_is_error(sql(d, "Z", "INSERT INTO player(name) VALUES('x')")));
    CHECK(last_is_error(sql(d, "A", "  -- nothing here\n ;")));
    CHECK(!std::filesystem::exists("/tmp/evil.db"));
}

TEST(dashboard_html_in_data_is_kept_as_data) {
    DashboardState d;
    const std::string payload = "<img src=x onerror=alert(1)>";
    auto st = sql(d, "A", "INSERT INTO player(name) VALUES('" + payload + "')");
    CHECK(!last_is_error(st));
    CHECK(st.at("replicas")[0].at("tables").at("player").at("rows").at(0).at(1) == payload); // escaping is the page's job
    CHECK(dump_json(st).find(payload) != std::string::npos);
}

TEST(dashboard_json_output_survives_invalid_utf8) {
    json j = {{"bad", std::string("caf\xE9 \xFF")}}; // not valid UTF-8: nlohmann's default dump() would throw
    std::string out;
    CHECK(((void)(out = dump_json(j)), !out.empty()));
    CHECK_THROWS_AS(j.dump(), json::type_error);
}

TEST(dashboard_shop_schema_and_scenario_guard) {
    DashboardState d(Config{{"A", "B"}, "shop", false});
    auto st = sql(d, "A", "INSERT INTO customer(email) VALUES('a@x.com'); INSERT INTO product(sku) VALUES('P1');");
    CHECK(!last_is_error(st));
    st = sql(d, "A", "INSERT INTO order_item(customer, product) VALUES(1, 1)");
    CHECK(!last_is_error(st));
    CHECK(last_is_error(sql(d, "A", "DELETE FROM customer WHERE id = 1"))); // RESTRICT
    CHECK(st.at("scenarios").empty());
    CHECK(last_is_error(d.load_scenario({{"index", 0}}))); // scenarios belong to the contest schema
    st = sync_all(d);
    CHECK(st.at("converged") == true && rows_of(st, "B", "order_item") == 1);
}

TEST(dashboard_reset_and_state_shape) {
    DashboardState d;
    sql(d, "A", "INSERT INTO player(name) VALUES('Alice')");
    auto st = d.reset();
    CHECK(rows_of(st, "A", "player") == 0 && st.at("logs").size() == 1);
    CHECK(st.at("schema").at("relations").size() == 4);
    CHECK(st.at("schema").at("relations")[0].at("columns") == json::array({"id", "name"}));
    CHECK(replica_json(st, "A").at("tables").at("player").at("columns") == json::array({"id", "name"}));
    CHECK(st.at("converged") == true && st.at("examples").size() > 3 && st.at("scenarios").size() == 5);
    // replicated-state rows carry the fields the page renders
    sql(d, "A", "INSERT INTO player(name) VALUES('Alice')");
    const auto rep = d.state().at("replicas")[0].at("replicated");
    CHECK(rep.size() == 1 && rep[0].contains("marked deleted") && rep[0].contains("in computed state") && rep[0].at("id") == "2@A"); // 1@A is the transaction id
}

TEST(dashboard_cleans_up_its_files) {
    Env env;
    const auto dir = env.dir / "work";
    {
        DashboardState d(Config{}, dir);
        CHECK(std::filesystem::exists(dir));
        d.reset();
        d.configure({{"replicas", "X,Y,Z"}});
    }
    // only the (caller-owned) work dir itself may remain, with no generation folders left behind
    CHECK(std::filesystem::exists(dir) && std::filesystem::is_empty(dir));
}

TEST(dashboard_wrong_field_types_throw_for_the_http_layer) {
    DashboardState d;
    CHECK_THROWS_AS(d.run_sql({{"target", 5}, {"sql", "x"}}), json::exception);
    CHECK_THROWS_AS(d.configure({{"atomic", "yes"}}), json::exception);
}
