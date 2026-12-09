# Synql (C++)

**SQLite replicas that stay consistent without any coordination, in C++17, with a web dashboard to play with them.**

Each replica is an ordinary SQLite file. You write plain SQL to it; Synql captures the change, turns it into a CRDT
delta, exchanges deltas with the other replicas, and recomputes a state that always respects `UNIQUE` and
`FOREIGN KEY` constraints, even when replicas changed things concurrently and offline.

A re-implementation of the Synql approach to conflict-free replicated relational databases
(authors' proof of concept: [coast-team/synql](https://github.com/coast-team/synql), itself inspired by Yu and Ignat,
*Conflict-free replicated relations for multi-synchronous database management at edge*). Figure numbers mentioned below
(Fig 12, Fig 19, ...) refer to the paper this prototype follows. It started as a Python prototype and was then ported to C++
and checked against it.

## The idea in 30 seconds

| Problem when replicas work offline | What Synql does |
|---|---|
| Two replicas insert the same `UNIQUE` value | Both inserts are kept in the replicated state; the **oldest** wins in the computed state |
| One replica deletes a row another one still references | `RESTRICT` link = **add-wins** (the delete is undone); `CASCADE` link = **remove-wins** (dependents go too) |
| A delete was undone only because of a reference that is later removed | **Compensation**: the restored row is re-inserted properly (flag goes 1 → 2) |
| Auto-increment ids differ between replicas | Ids are **local**; replicas identify rows by `counter@replica` timestamps |
| A transaction partly loses a conflict | Optional `atomic_txn` policy drops the **whole** transaction |

```mermaid
flowchart LR
    A["Plain SQL on a replica"] --> B["SQLite triggers capture the change"]
    B --> C["CRDT delta: tuples, delete flags, timestamps"]
    C --> D["Merge with the other replicas' deltas"]
    D --> E["Computed state: UNIQUE + FOREIGN KEY rules, compensation"]
    E --> F["User tables rewritten with local ids"]
```

## Output

### Web dashboard

Run `./build/dashboard`, open <http://localhost:8080>. Pick the replicas, run SQL on any of them, sync, and compare.

**The paper's Figure 12 scenario, after sync.** A enrolled Alice in contest C1 while B deleted C1. After syncing, both
replicas converge and the contest *and* its game are restored (abort semantics).

![Dashboard overview](docs/images/dashboard-overview.png)

**Behind the scenes (the "Replicated state" tab).** Tuple ids are `counter@replica`; an odd flag means deleted. Left:
`contest` is deleted (flag 1) but still in the computed state, shown in amber because the enrolment references it.
Right: after `DELETE FROM enrolled`, the contest is **compensated** (flag 2) and survives, while the enrolment is deleted.

| Before: restored by abort semantics | After `DELETE FROM enrolled` on A |
|---|---|
| ![before](docs/images/replicated-before.png) | ![after](docs/images/replicated-after.png) |

**Three replicas.** Alice, Bea and Cy were inserted on different replicas. After *Sync all*, the data is identical, but
the local ids differ (Alice is 1 on A and 2 on B and C), exactly as intended.

![Three replicas](docs/images/three-replicas.png)

**Plain SQL, integrity errors, and queries.** `SELECT` shows a result table; a delete that would break a `RESTRICT`
reference is rejected and the user table rolls back to the replicated truth.

![SELECT result](docs/images/sql-select.png)
![Log with an integrity error](docs/images/log-errors.png)

### Terminal

`./build/synql_demo` (paper's Figures 12 and 19, on two replicas):

```text
== after merge: contest restored (abort semantics)
  contest: [{"id":1,"name":"C1"}]
  game: [{"contest":1,"id":1}]
  enrolled: [{"contest":1,"id":1,"player":1}]
  contest delete-flag: 1

== after deleting the enrolment: contest + game survive
  contest: [{"id":1,"name":"C1"}]
  game: [{"contest":1,"id":1}]
  enrolled: []
  contest delete-flag: 2

replicas converged: true
```

`./build/custom_sql` (your own schema: customers, products, orders):

```text
== After initial sync ==
Replica A:
  customer: [{"email":"alice@example.com","id":1},{"email":"bob@example.com","id":2}]
  product: [{"id":1,"sku":"LAPTOP-01"},{"id":2,"sku":"MOUSE-02"}]
Replica B (notice local auto-increment IDs can differ per replica):
  customer: [{"email":"bob@example.com","id":2},{"email":"alice@example.com","id":3}]
  product: [{"id":1,"sku":"MOUSE-02"},{"id":2,"sku":"LAPTOP-01"}]

== Expected RESTRICT error caught ==
  customer 2@A is referenced by order_item 9@A (RESTRICT)

== Joined query result on Replica B ==
  [{"email":"alice@example.com","sku":"KEYBOARD-03"}]
Replicas converged: true
```

`./build/synql_tests`:

```text
[ ok ] unique_conflict_keeps_oldest
[ ok ] autoincrement_ids_are_local
[ ok ] abort_semantics_add_wins
[ ok ] compensated_deletion
...
[ ok ] dashboard_wrong_field_types_throw_for_the_http_layer
62/62 tests passed in 10.3012 s
```

`./build/txn_atomicity` (60 random runs, 3 replicas, 40 concurrent multi-statement transactions each). Both policies
always converge; `atomic_txn` leaves no partially surviving transaction, at the price of discarding more tuples:

```text
60 random runs, 3 replicas, 40 concurrent multi-statement transactions each

policy     converged  multi-tuple txns  partial txns  tuples inserted  tuples kept  kept %
default        60/60               620            96             1653         1035   62.6%
atomic         60/60               616             0             1669          951   57.0%
```

## Quick start (macOS / Linux)

Needs a C++17 compiler and CMake 3.16+. The first configure downloads SQLite, nlohmann/json and cpp-httplib.

```bash
git clone <this repository>
cd synql_crdt_database            # the folder that contains CMakeLists.txt

cmake -S . -B build
cmake --build build -j

./build/dashboard                # web dashboard on http://localhost:8080
./build/synql_tests              # 62 tests
```

On macOS install the tools once with `xcode-select --install` and `brew install cmake`.
Dashboard options: `--port 8081`, `--replicas A,B,C`, `--schema contest|shop`, `--atomic`.

## Using the dashboard

* **Replicas**: type 2 to 8 ids (`A,B,C`) and press *Apply*, or add one with *+ Add replica*. Choose the schema (the paper's
  `contest` schema or a `shop` schema) and the `atomic_txn` policy.
* **Run SQL on any replica**: `INSERT / UPDATE / DELETE` are replicated; `SELECT` shows its result. Several statements
  separated by `;` are fine; *as one transaction* makes them a single atomic delta.
* **Sync**: *Push delta* sends only the sender's own unsent changes; *Sync both ways* does it in both directions; *Sync
  all replicas* exchanges the full state between every pair (use it with 3+ replicas).
* **Scenarios** from the paper load into the first two replicas. A banner tells you whether all replicas converged.
* It runs arbitrary SQL, so it listens on `127.0.0.1` only and refuses `ATTACH` / `VACUUM`.

## Using the library

```cpp
#include "synql/replica.hpp"
using namespace synql;

Replica A("a.db", "A", contest_schema());
Replica B("b.db", "B", contest_schema());

A.execute("INSERT INTO player(name) VALUES('Alice')");   // plain SQL
B.execute("INSERT INTO player(name) VALUES('Alice')");   // a concurrent duplicate
sync(A, B);                                              // exchange deltas both ways
// -> one Alice on both replicas, identical computed state

{ auto tx = A.transaction();                             // validated and replicated as ONE delta
  A.execute("INSERT INTO contest(name) VALUES('C1')");
  A.execute("INSERT INTO game(contest) VALUES(1)"); }
```

Custom schemas are built from `Relation{name, fields, unique, foreign_keys}` (see `examples/custom_sql.cpp`).
The direct CRDT API (`insert`, `remove`, `update`, `local_log`, `receive`, `full_delta`, `view`, `dump_state`) mirrors the
Python version.

## Project structure

```
include/synql/, src/     the library: schema, replica (CRDT + SQL layer), scenarios, workload
dashboard/               web dashboard: main.cpp (HTTP), dashboard_state.* (logic), web/ (index.html, app.js, style.css)
examples/                demo.cpp, custom_sql.cpp
experiments/             txn_atomicity.cpp
tests/                   62 tests (ports of the Python tests + dashboard + regressions)
tools/                   replay.cpp + parity/compare.py: differential test against the Python implementation
docs/images/             screenshots used in this README
```

## Testing

* **62 unit tests** cover uniqueness, abort semantics, compensation, cascades, transaction grouping, the `atomic_txn`
  policy, convergence under every delivery order, random concurrent workloads, crash recovery and the dashboard logic.
  They also pass under AddressSanitizer and UBSan.
* **Differential test against the Python implementation**: `tools/parity/compare.py` generates random operation scripts
  (SQL on 2–3 replicas, transactions, delta exchanges, three different foreign-key shapes), replays each one in Python
  *and* C++, and requires identical operation outcomes, computed views, replicated state, user tables and delta logs.
  350 scripts (about 26,000 operations) were identical.

  ```bash
  python3 tools/parity/compare.py --ref /path/to/python/checkout --replay build/synql_replay --scripts 200
  ```

## Limitations

* One unique key per relation, single-column foreign keys, `NOT NULL` columns, no cyclic foreign keys, no `ON UPDATE` actions.
* `push` relays only a replica's own deltas; use *Sync all* / `full_delta()` with three or more replicas.
* A user transaction is validated when it ends, not isolated while it runs.
* The `atomic_txn` policy is a design choice of this project; the paper does not define it.
