#!/usr/bin/env python3
"""Compare read paths against the same fixture in a scratch PostgreSQL database."""

import argparse
import csv
import json
import random
import subprocess
import sys


def benchmark(rounds):
    sizes = (32, 256)
    keys = ("id", "target")
    variants = (
        ("built-in", "portable", "->>"),
        ("portable", "portable", "~>>"),
        ("single scan", "auto", "~>>"),
    )
    explain = "EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)"
    sql = [
        "BEGIN;",
        """DO $$
        BEGIN
            IF current_setting('server_version_num')::int NOT BETWEEN
               180000 AND 199999 THEN
                RAISE EXCEPTION 'the single-scan comparison requires PostgreSQL 18 or 19';
            END IF;
        END $$;""",
        "CREATE EXTENSION IF NOT EXISTS jsonb_slice;",
        "LOAD 'jsonb_slice';",
        "SET LOCAL jsonb_slice.transparent = off;",
        "SET LOCAL jit = off;",
        "SET LOCAL max_parallel_workers_per_gather = 0;",
        "CREATE SCHEMA jsonb_slice_bench;",
    ]
    runs = []
    order = random.Random(602)
    for size in sizes:
        table = f"jsonb_slice_bench.docs_{size}"
        sql.extend([
            f"CREATE TABLE {table} (doc jsonb);",
            f"ALTER TABLE {table} ALTER doc SET STORAGE EXTERNAL;",
            f"""INSERT INTO {table}
                SELECT jsonb_build_object(
                    'id', i, 'pad', repeat(md5(i::text), {size} * 32),
                    'target', i + 1)
                FROM generate_series(1, 128) AS i;""",
            f"ANALYZE {table};",
        ])
        for key in keys:
            for mode in ("portable", "auto"):
                sql.extend([
                    f"SET LOCAL jsonb_slice.fetch_path = {mode};",
                    f"""DO $$
                    BEGIN
                        IF EXISTS (SELECT FROM {table}
                                   WHERE (doc ~>> '{key}') IS DISTINCT FROM
                                         (doc ->> '{key}')) THEN
                            RAISE EXCEPTION 'accessor results differ';
                        END IF;
                    END $$;""",
                ])
            for number in range(1, rounds + 1):
                shuffled = list(variants)
                order.shuffle(shuffled)
                for label, mode, operator in shuffled:
                    query = f"SELECT count(doc {operator} '{key}') FROM {table};"
                    sql.extend([
                        f"SET LOCAL jsonb_slice.fetch_path = {mode};",
                        r"\o /dev/null",
                        *[f"{explain} {query}"] * 4,
                        r"\o",
                        f"{explain} {query}",
                    ])
                    runs.append((size, key, number, label))
    sql.append("ROLLBACK;")
    result = subprocess.run(
        ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1"],
        input="\n".join(sql) + "\n",
        text=True,
        stdout=subprocess.PIPE,
        check=True,
    )

    decoder = json.JSONDecoder()
    remaining = result.stdout.lstrip()
    rows = []
    for run in runs:
        document, end = decoder.raw_decode(remaining)
        remaining = remaining[end:].lstrip()
        report = document[0]
        plan = report["Plan"]
        rows.append((*run, 128, report["Execution Time"], plan["Shared Hit Blocks"],
                     plan["Shared Read Blocks"]))
    if remaining:
        raise ValueError("psql returned extra benchmark output")
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=7)
    args = parser.parse_args()
    if args.rounds <= 0:
        parser.error("--rounds must be positive")
    rows = benchmark(args.rounds)
    output = csv.writer(sys.stdout, delimiter="\t", lineterminator="\n")
    output.writerow(("padding_kib", "key", "round", "variant", "rows", "ms",
                     "shared_hits", "shared_reads"))
    output.writerows(rows)


if __name__ == "__main__":
    main()
