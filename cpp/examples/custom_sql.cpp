#include "synql/replica.hpp"
#include "synql/schema.hpp"

#include <filesystem>
#include <iostream>

namespace fs = std::filesystem;
using namespace synql;

// Optional: define your own schema instead of contest_schema()
Schema custom_shop_schema() {
    return Schema({
        Relation{"customer", {"email"}, {"email"}, {}},
        Relation{"product",  {"sku"},   {"sku"},   {}},
        Relation{"order_item", {"customer", "product"}, {}, {
            ForeignKey{"customer", "customer", "RESTRICT"}, // add-win on customer delete
            ForeignKey{"product",  "product",  "CASCADE"}   // remove-win on product delete
        }}
    });
}

void print_table(Replica& r, const std::string& table) {
    std::cout << "  " << table << ": " << json(r.rows(table)).dump() << "\n";
}

int main() {
    // 1. Set up clean temporary SQLite files for two replicas
    fs::path dir = fs::temp_directory_path() / "synql_custom_sql";
    fs::create_directories(dir);
    fs::remove(dir / "A.db");
    fs::remove(dir / "B.db");

    Replica A((dir / "A.db").string(), "A", custom_shop_schema());
    Replica B((dir / "B.db").string(), "B", custom_shop_schema());

    // 2. Run standard parameterized SQL on Replica A
    A.execute("INSERT INTO customer(email) VALUES(?)", {"alice@example.com"});
    A.execute("INSERT INTO product(sku) VALUES(?)", {"LAPTOP-01"});

    // 3. Run concurrent SQL on Replica B before syncing
    B.execute("INSERT INTO customer(email) VALUES(?)", {"alice@example.com"}); // duplicate UNIQUE email
    B.execute("INSERT INTO customer(email) VALUES(?)", {"bob@example.com"});
    B.execute("INSERT INTO product(sku) VALUES(?)", {"MOUSE-02"});

    // 4. Sync both replicas (A <-> B)
    sync(A, B);

    std::cout << "== After initial sync ==\n";
    std::cout << "Replica A:\n";
    print_table(A, "customer");
    print_table(A, "product");

    std::cout << "Replica B (notice local auto-increment IDs can differ per replica):\n";
    print_table(B, "customer");
    print_table(B, "product");

    // 5. Group multiple SQL statements into an atomic Synql transaction
    try {
        auto tx = A.transaction();
        A.execute("INSERT INTO product(sku) VALUES(?)", {"KEYBOARD-03"});
        A.execute("INSERT INTO order_item(customer, product) VALUES(?, ?)", {1, 3});
        // Transaction commits and flushes automatically when `tx` goes out of scope
    } catch (const IntegrityError& e) {
        std::cerr << "Transaction rolled back: " << e.what() << "\n";
    }

    // 6. Catch a constraint violation (e.g., deleting a customer referenced via RESTRICT)
    try {
        A.execute("DELETE FROM customer WHERE id = 1");
    } catch (const IntegrityError& e) {
        std::cout << "\n== Expected RESTRICT error caught ==\n  " << e.what() << "\n";
    }

    // 7. Run a custom SELECT query and sync again
    sync(A, B);
    auto joined = B.query(R"SQL(
        SELECT c.email, p.sku
        FROM order_item oi
        JOIN customer c ON oi.customer = c.id
        JOIN product p  ON oi.product = p.id
    )SQL");

    std::cout << "\n== Joined query result on Replica B ==\n  " << json(joined).dump() << "\n";
    std::cout << "Replicas converged: " << (A.view() == B.view() ? "true" : "false") << "\n";

    return 0;
}