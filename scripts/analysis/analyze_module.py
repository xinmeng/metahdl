#!/usr/bin/env python3
"""Placeholder bottom-up module analyzer.

Each result is a function of the module name and the already-stored results of
its direct lower modules. Replace placeholder_result() with the real analysis;
Makefile scheduling and SQLite bookkeeping stay unchanged.

Make starts this script only after every lower-module stamp exists. The
database check in analyze() is a second guard so an out-of-order manual
invocation fails loudly instead of producing a partial result.
"""
import argparse
import csv
import datetime as dt
import hashlib
import json
import pathlib
import sqlite3
import sys
import time

SCHEMA = pathlib.Path(__file__).with_name("schema.sql")
ANALYZER_VERSION = "placeholder-1"


def connect(db):
    conn = sqlite3.connect(db, timeout=30.0)
    conn.execute("PRAGMA busy_timeout = 30000")
    conn.execute("PRAGMA journal_mode = WAL")
    conn.execute("PRAGMA synchronous = NORMAL")
    conn.row_factory = sqlite3.Row
    return conn


def iso_now():
    return dt.datetime.now(dt.timezone.utc).isoformat(timespec="milliseconds")


def init_db(db, deps_csv):
    conn = connect(db)
    conn.executescript(SCHEMA.read_text())
    with open(deps_csv, newline="") as f:
        edges = [(row["upper_module"], row["lower_module"],
                  int(row["instances"])) for row in csv.DictReader(f)]
    with conn:
        conn.execute("DELETE FROM module_deps")
        conn.executemany("INSERT INTO module_deps VALUES (?, ?, ?)", edges)
        for key, value in (("deps_csv", str(deps_csv)),
                           ("analyzer_version", ANALYZER_VERSION)):
            conn.execute(
                "INSERT INTO meta(key, value) VALUES(?, ?) "
                "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
                (key, value))
    conn.close()
    print(f"initialized {db}: {len(edges)} dependency edges")


def placeholder_result(module, child_rows):
    """Replace this with the real per-module analysis."""
    digest = hashlib.sha256()
    children = []
    for row in child_rows:
        digest.update(row["module"].encode())
        digest.update(row["result_json"].encode())
        children.append({"module": row["module"],
                         "input_digest": row["input_digest"]})
    return {
        "module": module,
        "analyzer": ANALYZER_VERSION,
        "children": sorted(row["module"] for row in child_rows),
        "children_results": children,
        "children_digest": digest.hexdigest(),
        "note": "placeholder analysis result",
    }


def analyze(db, module):
    conn = connect(db)
    lower_instances = {row["lower_module"]: row["instances"]
                       for row in conn.execute(
                           "SELECT lower_module, instances FROM module_deps "
                           "WHERE upper_module = ?", (module,))}
    missing = [lower for lower in lower_instances
               if conn.execute(
                   "SELECT 1 FROM module_analysis "
                   "WHERE module = ? AND status = 'ok'",
                   (lower,)).fetchone() is None]
    if missing:
        conn.close()
        sys.exit(f"{module}: lower modules not analyzed yet: {sorted(missing)}")

    child_rows = []
    if lower_instances:
        placeholders = ",".join("?" * len(lower_instances))
        child_rows = conn.execute(
            "SELECT module, input_digest, result_json FROM module_analysis "
            f"WHERE module IN ({placeholders}) ORDER BY module",
            sorted(lower_instances)).fetchall()

    started = iso_now()
    t0 = time.perf_counter()
    result = placeholder_result(module, child_rows)
    result["lower_instances"] = lower_instances
    duration_ms = int((time.perf_counter() - t0) * 1000)
    input_digest = hashlib.sha256(
        json.dumps(result, sort_keys=True).encode()).hexdigest()
    finished = iso_now()

    with conn:
        conn.execute(
            "INSERT INTO module_analysis(module, status, analyzer_version, "
            "started_at, finished_at, duration_ms, direct_children, "
            "input_digest, result_json) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(module) DO UPDATE SET "
            "status = excluded.status, "
            "analyzer_version = excluded.analyzer_version, "
            "started_at = excluded.started_at, "
            "finished_at = excluded.finished_at, "
            "duration_ms = excluded.duration_ms, "
            "direct_children = excluded.direct_children, "
            "input_digest = excluded.input_digest, "
            "result_json = excluded.result_json",
            (module, "ok", ANALYZER_VERSION, started, finished, duration_ms,
             len(lower_instances), input_digest,
             json.dumps(result, ensure_ascii=False)))
    conn.close()
    print(f"[{finished}] {module}: lower={len(lower_instances)} "
          f"{duration_ms}ms")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--db", default="analysis.db")
    ap.add_argument("--deps", default="../out/module_dep_records.csv")
    ap.add_argument("--module")
    ap.add_argument("--init-db", action="store_true")
    args = ap.parse_args()
    if args.init_db:
        init_db(args.db, args.deps)
        return
    if not args.module:
        ap.error("--module is required unless --init-db is given")
    analyze(args.db, args.module)


if __name__ == "__main__":
    main()