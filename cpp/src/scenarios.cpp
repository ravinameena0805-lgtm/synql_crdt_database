#include "synql/scenarios.hpp"

namespace synql {

namespace {

void base(Replica& A, Replica& B) {
    A.execute("INSERT INTO player(name) VALUES('Alice')");
    A.execute("INSERT INTO contest(name) VALUES('C1')");
    A.execute("INSERT INTO game(contest) VALUES(1)");
    sync(A, B);
}

void unique_conflict(Replica& A, Replica& B) {
    A.execute("INSERT INTO player(name) VALUES('Alice')");
    B.execute("INSERT INTO player(name) VALUES('Alice')");
}

void autoincrement(Replica& A, Replica& B) {
    A.execute("INSERT INTO player(name) VALUES('Alice')");
    B.execute("INSERT INTO player(name) VALUES('Bea')");
}

void abort_semantics(Replica& A, Replica& B) {
    base(A, B);
    A.execute("INSERT INTO enrolled(player, contest) VALUES(1, 1)");
    B.execute("DELETE FROM contest WHERE id = 1");
}

void game_deleted_too(Replica& A, Replica& B) {
    base(A, B);
    A.execute("INSERT INTO enrolled(player, contest) VALUES(1, 1)");
    B.execute("DELETE FROM game WHERE id = 1");
    B.execute("DELETE FROM contest WHERE id = 1");
}

void cascade_remove_win(Replica& A, Replica& B) {
    A.execute("INSERT INTO contest(name) VALUES('C1')");
    sync(A, B);
    A.execute("INSERT INTO game(contest) VALUES(1)");
    B.execute("DELETE FROM contest WHERE id = 1");
}

} // namespace

std::vector<Scenario> all_scenarios() {
    return {
        {"Unique-key conflict (Fig 1/2)",
         "Both replicas insert player 'Alice'. Sync: the oldest identifier is kept, deterministically.",
         unique_conflict},
        {"Local auto-increment ids (Fig 3)",
         "Different players on each replica. Sync: both rows survive, local ids differ per replica.",
         autoincrement},
        {"Abort semantics: enrol vs delete contest (Fig 12)",
         "A enrols Alice in C1 while B deletes C1. Sync -> the contest AND its game are restored. "
         "Then run on A: DELETE FROM enrolled;  (compensated deletion, Fig 19: flag goes 1 -> 2).",
         abort_semantics},
        {"Game deleted at B too (Fig 20/21)",
         "Like above but B also deleted the game. Sync -> contest restored, game stays deleted. "
         "Then run on A: DELETE FROM enrolled;  (no compensation: contest and game both go).",
         game_deleted_too},
        {"CASCADE remove-win",
         "A inserts a game on C1 while B deletes C1. Sync -> contest and the concurrent game are both removed.",
         cascade_remove_win}
    };
}

} // namespace synql