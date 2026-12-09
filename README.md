# Synql (C++)

A C++17 port of [Synql](https://github.com/coast-team/synql) (Python reference: `Synql-main`): **SQLite replicas that
stay consistent without coordination**. Every replica is a normal SQLite file. You write plain SQL to the user
tables; triggers capture each change, Synql turns it into a CRDT delta, exchanges deltas with the other replicas and
recomputes a state that always satisfies `UNIQUE` and `FOREIGN KEY` constraints (add-wins for `RESTRICT`,
remove-wins for `CASCADE`, abort semantics + compensation, optional all-or-nothing transactions).

## Build and run (macOS / VS Code terminal)

```bash
# 1. be in the project folder: the one that contains CMakeLists.txt (NOT examples/ or build/)
cd ~/Downloads/synql_crdt_database
ls CMakeLists.txt            # must print the file name

# 2. one-time tools
xcode-select --install       # compiler (skip if already installed)
brew install cmake           # skip if `cmake --version` works

# 3. configure + build (the first run downloads SQLite, nlohmann/json and cpp-httplib: needs internet)
rm -rf build                 # only needed if an old build/ folder exists
cmake -S . -B build
cmake --build build -j

# 4. run
./build/dashboard            # then open http://localhost:8080
./build/synql_demo           # the paper's example (Figures 12 / 19)
./build/custom_sql           # your own schema (customers / products / orders)
./build/txn_atomicity        # experiment: default vs atomic_txn policy
./build/synql_tests          # 62 tests (or: cd build && ctest --output-on-failure)
```

> `CMake Error: The source directory ".../examples" does not appear to contain CMakeLists.txt` means the command was
> run from inside `examples/`. `cd ..` to the project root first.

## The dashboard

`./build/dashboard [--port 8080] [--replicas A,B,C] [--schema contest|shop] [--atomic]`

* **Give the replicas**: type 2 to 8 ids (`A,B,C`) and press *Apply*, or start with `--replicas A,B,C`.
  *+ Add replica* adds an empty replica to the running session (then *Sync all replicas* brings it up to date).
  Pick the schema (the paper's `contest` schema or a `shop` schema) and the `atomic_txn` policy there too.
* **Run SQL on any replica**: `INSERT / UPDATE / DELETE` go through the replication layer; `SELECT` shows its result
  table under the box. Several statements separated by `;` are allowed; *as one transaction* makes them one atomic
  delta (and rolls everything back if one fails). Ctrl/Cmd+Enter runs.
* **Sync**: *Push delta* sends only what the sender has not sent yet and only the sender's **own** changes;
  *Sync both ways* does that in both directions; *Sync all replicas* exchanges the full state between every pair (use
  this with 3+ replicas, or after adding one).
* Each replica card has two tabs: **User tables** (the computed state your application sees; note the *local*
  auto-increment ids differ between replicas) and **Replicated state** (CRDT metadata: tuple id `counter@replica`,
  deletion flag, whether it is in the computed state; amber = deleted but restored by abort semantics).
* The banner tells you whether all replicas have converged. Scenarios from the paper load into the first two replicas.

It runs arbitrary SQL, so it listens on `127.0.0.1` only (`--host` can change that; `ATTACH` / `VACUUM` are refused).

## Using the library

```cpp
#include "synql/replica.hpp"
using namespace synql;

Replica A("a.db", "A", contest_schema());
Replica B("b.db", "B", contest_schema());

A.execute("INSERT INTO player(name) VALUES('Alice')");   // plain SQL
B.execute("INSERT INTO player(name) VALUES('Alice')");   // concurrent duplicate
sync(A, B);                                              // exchange deltas both ways
// -> one Alice on both replicas, identical computed state

{ auto tx = A.transaction();                             // validated + replicated as ONE delta
  A.execute("INSERT INTO contest(name) VALUES('C1')");
  A.execute("INSERT INTO game(contest) VALUES(1)"); }
```

Custom schemas: `Schema({Relation{"name", {fields}, {unique fields}, {ForeignKey{field, ref, "RESTRICT"|"CASCADE"}}}, ...})`
(see `examples/custom_sql.cpp`). Direct CRDT calls (`insert / remove / update`), `local_log()`, `receive()`,
`full_delta()`, `view()` and `dump_state()` mirror the Python API.

## Layout

```
include/synql/  src/     the library (schema, replica, scenarios, workload)
dashboard/               web dashboard: main.cpp (HTTP), dashboard_state.* (logic), web/ (index.html, app.js, style.css)
examples/                demo.cpp, custom_sql.cpp
experiments/             txn_atomicity.cpp
tests/                   62 tests: ports of the Python test files + dashboard + C++-specific regressions
tools/                   replay.cpp + parity/compare.py: differential test against the Python implementation
```

## Verification against the Python reference

* `tests/` ports `test_synql.py`, `test_sql_layer.py`, `test_transactions.py`, `test_repo_parity.py` and the
  dashboard flows (the Python suite has 97 test cases; its parametrised cases are loops here).
* `tools/parity/compare.py` generates random operation scripts (SQL on 2-3 replicas, transactions, deltas, three
  different FK shapes), replays each with the Python reference **and** with `build/synql_replay`, and requires identical
  operation outcomes, computed views, replicated state (flags, registers, txn ids), user tables and delta logs:

  ```bash
  python3 tools/parity/compare.py --ref /path/to/Synql-main --replay build/synql_replay --scripts 200
  ```

## Differences from the Python version

* Compiled C++17; JSON via nlohmann/json, SQLite amalgamation downloaded by CMake.
* `execute()` rejects several statements in one call (like Python's sqlite3). `TransactionGuard` is RAII
  (`auto tx = r.transaction();`) and nested guards only commit at the outermost one.
* `query_table()` returns SELECT results with the column order kept; `QueryTable`.
* Replica ids must not contain `@`; the dashboard also limits them to 1-16 letters/digits/`_`/`-`, unique
  case-insensitively (ids name files).
