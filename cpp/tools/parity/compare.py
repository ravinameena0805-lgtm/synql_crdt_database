#!/usr/bin/env python3
"""Differential test: C++ port vs the Python reference implementation.

Generates random operation scripts (SQL on several replicas, transactions, deltas, syncs, schemas with
different FK shapes), replays every script with BOTH implementations and compares, for every replica:
  - the outcome of each operation (ok / IntegrityError / error),
  - the computed view, the replicated state (flags, registers, txn ids), the user tables and the delta log.

    python3 tools/parity/compare.py --ref /path/to/Synql-main --replay build/synql_replay [--scripts 300]
"""
import argparse, importlib, json, os, random, shutil, subprocess, sys, tempfile, types

NAMES = ["a", "b", "c"]
SCHEMAS = {  # name -> {relation: (fields, {fk_field: referenced relation})}
    "contest": {"player": (["name"], {}), "contest": (["name"], {}), "game": (["contest"], {"contest": "contest"}),
                "enrolled": (["player", "contest"], {"player": "player", "contest": "contest"})},
    "chain": {"x": (["name"], {}), "y": (["x"], {"x": "x"}), "z": (["y"], {"y": "y"})},
    "order": {"y": (["name"], {}), "x": (["y"], {"y": "y"}), "l": (["x"], {"x": "x"}), "d": (["y", "x"], {"y": "y", "x": "x"})},
}


def load_reference(path):
    """Import <path>/synql even if its __init__ file lacks the .py extension."""
    pkg = types.ModuleType("synql")
    pkg.__path__ = [os.path.join(path, "synql")]
    sys.modules["synql"] = pkg
    for mod in ("schema", "replica"):
        importlib.import_module("synql." + mod)
    pkg.Replica = sys.modules["synql.replica"].Replica
    pkg.IntegrityError = sys.modules["synql.replica"].IntegrityError
    pkg.sync = sys.modules["synql.replica"].sync
    S = sys.modules["synql.schema"]
    pkg.contest_schema, pkg.Schema, pkg.Relation, pkg.ForeignKey = S.contest_schema, S.Schema, S.Relation, S.ForeignKey
    return pkg


def py_schema(S, name):
    if name == "contest":
        return S.contest_schema()
    rel = S.Relation
    fk = lambda f, r, d: S.ForeignKey(f, r, d)
    if name == "chain":
        return S.Schema(rel("x", ("name",)), rel("y", ("x",), foreign_keys=(fk("x", "x", "CASCADE"),)),
                        rel("z", ("y",), foreign_keys=(fk("y", "y", "RESTRICT"),)))
    return S.Schema(rel("y", ("name",)), rel("x", ("y",), foreign_keys=(fk("y", "y", "CASCADE"),)),
                    rel("l", ("x",), foreign_keys=(fk("x", "x", "RESTRICT"),)),
                    rel("d", ("y", "x"), foreign_keys=(fk("y", "y", "RESTRICT"), fk("x", "x", "RESTRICT"))))


# ------------------------------------------------------------------ script generation
def gen_stmt(rnd, rid, schema):
    rel = rnd.choice(list(schema))
    fields, fks = schema[rel]
    value = lambda f: {"ref": [fks[f], rnd.randrange(1000)]} if f in fks else rnd.choice(NAMES)
    kind = rnd.choice(["insert", "insert", "insert", "delete", "update", "update", "delete_all", "update_all"])
    if kind == "insert":
        sql = f"INSERT INTO {rel}({','.join(fields)}) VALUES({','.join('?' * len(fields))})"
        params = [value(f) for f in fields]
    elif kind == "delete":
        sql, params = f"DELETE FROM {rel} WHERE id = ?", [{"ref": [rel, rnd.randrange(1000)]}]
    elif kind == "update":
        f = rnd.choice(fields)
        sql, params = f"UPDATE {rel} SET {f} = ? WHERE id = ?", [value(f), {"ref": [rel, rnd.randrange(1000)]}]
    elif kind == "delete_all":
        sql, params = f"DELETE FROM {rel}", []
    else:
        f = rnd.choice(fields)
        sql, params = f"UPDATE {rel} SET {f} = ?", [value(f)]
    return {"op": "sql", "r": rid, "sql": sql, "params": params}


def gen_script(seed, n_ops=70):
    rnd = random.Random(seed)
    sname = ["contest", "contest", "chain", "order", "order"][seed % 5]
    ids = ["A", "B", "C"][: 2 + seed % 2]
    schema = SCHEMAS[sname]
    ops = []
    for _ in range(n_ops):
        x = rnd.random()
        rid = rnd.choice(ids)
        if x < 0.55:
            ops.append(gen_stmt(rnd, rid, schema))
        elif x < 0.72:
            ops.append({"op": "txn", "r": rid, "stmts": [gen_stmt(rnd, rid, schema) for _ in range(rnd.randint(1, 3))]})
        elif x < 0.86:
            a, b = rnd.sample(ids, 2)
            ops.append({"op": "receive", "to": a, "from": b})
        elif x < 0.94:
            a, b = rnd.sample(ids, 2)
            ops.append({"op": "push", "from": a, "to": b})
        else:
            a, b = rnd.sample(ids, 2)
            ops.append({"op": "sync", "a": a, "b": b})
    return {"schema": sname, "atomic": seed % 4 == 3, "replicas": ids, "ops": ops}


# ------------------------------------------------------------------ Python replay
def replay_python(ref, script, workdir):
    reps = {rid: ref.Replica(os.path.join(workdir, rid + ".db"), rid, py_schema(ref, script["schema"]),
                             atomic_txn=script["atomic"]) for rid in script["replicas"]}

    def exec_stmt(r, op):
        params = []
        for p in op["params"]:
            if isinstance(p, dict):
                table, idx = p["ref"]
                ids = [row["id"] for row in r.rows(table)]
                if not ids:
                    return
                params.append(ids[idx % len(ids)])
            else:
                params.append(p)
        r.execute(op["sql"], tuple(params))

    def classify(f):
        try:
            f()
            return "ok"
        except ref.IntegrityError:
            return "IntegrityError"
        except Exception:
            return "error"

    def txn(r, stmts):
        with r.transaction():
            for s in stmts:
                exec_stmt(r, s)

    results = []
    for op in script["ops"]:
        k = op["op"]
        if k == "sql":
            results.append(classify(lambda: exec_stmt(reps[op["r"]], op)))
        elif k == "txn":
            results.append(classify(lambda: txn(reps[op["r"]], op["stmts"])))
        elif k == "receive":
            results.append(classify(lambda: reps[op["to"]].receive([reps[op["from"]].full_delta()])))
        elif k == "push":
            results.append(classify(lambda: reps[op["from"]].push(reps[op["to"]])))
        else:
            results.append(classify(lambda: ref.sync(reps[op["a"]], reps[op["b"]])))

    out = {"results": results, "replicas": {}}
    for rid, r in reps.items():
        out["replicas"][rid] = {
            "view": [[rel, tid, [[f, v] for f, v in fields]] for rel, tid, fields in r.view()],
            "dump": [[rel, tid, flag, [[f, [v, ts]] for f, (v, ts) in fields], txn] for rel, tid, flag, fields, txn in r.dump_state()],
            "log": r.local_log(),
            "rows": {rel: r.rows(rel) for rel in script_relations(script)},
        }
        r.db.close()
    return json.loads(json.dumps(out))


def script_relations(script):
    return list(SCHEMAS[script["schema"]])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", required=True, help="path of the Python reference checkout (contains synql/)")
    ap.add_argument("--replay", required=True, help="path of the built synql_replay executable")
    ap.add_argument("--scripts", type=int, default=200)
    ap.add_argument("--ops", type=int, default=70)
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--keep", help="write the first failing script to this file")
    args = ap.parse_args()

    ref = load_reference(args.ref)
    bad = 0
    stats = {"ok": 0, "IntegrityError": 0, "error": 0}
    tmp = tempfile.mkdtemp(prefix="synql_parity_")
    try:
        for seed in range(args.start, args.start + args.scripts):
            script = gen_script(seed, args.ops)
            d = os.path.join(tmp, str(seed))
            os.makedirs(d)
            py = replay_python(ref, script, d)
            path = os.path.join(tmp, f"script_{seed}.json")
            json.dump(script, open(path, "w"))
            proc = subprocess.run([args.replay, path], capture_output=True, text=True)
            if proc.returncode != 0:
                print(f"seed {seed}: C++ replay failed: {proc.stderr.strip()[:300]}")
                bad += 1
                continue
            cpp = json.loads(proc.stdout)
            for r in py["results"]:
                stats[r] += 1
            diffs = []
            if py["results"] != cpp["results"]:
                i = next(i for i, (a, b) in enumerate(zip(py["results"], cpp["results"])) if a != b)
                diffs.append(f"op #{i} outcome python={py['results'][i]} c++={cpp['results'][i]}")
            for rid in py["replicas"]:
                for part in ("view", "dump", "rows", "log"):
                    if py["replicas"][rid][part] != cpp["replicas"][rid][part]:
                        diffs.append(f"replica {rid}: {part} differs")
            if diffs:
                bad += 1
                print(f"seed {seed} ({script['schema']}, atomic={script['atomic']}): " + "; ".join(diffs))
                if args.keep and bad == 1:
                    shutil.copy(path, args.keep)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"{args.scripts - bad}/{args.scripts} scripts identical in Python and C++ "
          f"(operation outcomes: {stats['ok']} ok, {stats['IntegrityError']} IntegrityError, {stats['error']} other errors)")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
