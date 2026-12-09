#include "synql/replica.hpp"
#include "synql/schema.hpp"
#include <filesystem>
#include <iostream>

namespace fs = std::filesystem;
using namespace synql;

int main() {
    fs::path dir = fs::temp_directory_path() / "synql_cpp_demo";
    fs::create_directories(dir);
    fs::remove(dir / "A.db");
    fs::remove(dir / "B.db");

    Replica A((dir / "A.db").string(), "A", contest_schema());
    Replica B((dir / "B.db").string(), "B", contest_schema());

    std::string alice = A.insert("player", {{"name", "Alice"}});
    std::string c1 = A.insert("contest", {{"name", "C1"}});
    A.insert("game", {{"contest", c1}});
    sync(A, B);

    auto show = [&](const std::string& title) {
        std::cout << "\n== " << title << "\n";
        for (const auto& r : {"contest", "game", "enrolled"}) {
            std::cout << "  " << r << ": " << json(A.rows(r)).dump() << "\n";
        }
    };

    std::string e = A.insert("enrolled", {{"player", alice}, {"contest", c1}}); // A enrolls Alice ...
    B.remove("contest", c1);                                                     // ... while B deletes contest
    sync(A, B);

    show("after merge: contest restored (abort semantics)");
    std::cout << "  contest delete-flag: " << A.flag("contest", c1) << "\n";

    A.remove("enrolled", e); // compensated deletion
    show("after deleting the enrolment: contest + game survive");
    std::cout << "  contest delete-flag: " << A.flag("contest", c1) << "\n";

    sync(A, B);
    bool converged = (A.view() == B.view()) && (A.dump_state() == B.dump_state());
    std::cout << "\nreplicas converged: " << (converged ? "true" : "false") << "\n";

    return 0;
}