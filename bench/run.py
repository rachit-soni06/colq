"""What is each optimisation worth? Time colq with them switched on and off, next to SQLite.

    python3 run.py COLQ_BINARY WORK_DIR [--rounds N]

WORK_DIR must hold pageviews.csv (see pageviews.py). The colq files and the SQLite database are built there. Every
answer is checked against SQLite; a mismatch stops the run. Configurations alternate within each round, so that drift
in the machine's speed affects them all alike.
"""
import argparse
import csv
import io
import math
import pathlib
import re
import sqlite3
import statistics
import subprocess
import time

QUERIES = [
    ("Total", "SELECT count(*), sum(views) FROM t"),
    ("Filter on two columns", "SELECT count(*), sum(views) FROM t WHERE views > 10 AND project = 'en'"),
    ("Filter that skips half", "SELECT sum(views) FROM t WHERE hour = 12"),
    ("Group, few groups", "SELECT project, sum(views) AS v FROM t GROUP BY project ORDER BY v DESC, project LIMIT 10"),
    ("Group, millions of groups", "SELECT page, sum(views) AS v FROM t GROUP BY page ORDER BY v DESC, page LIMIT 10"),
    ("Top 10 rows", "SELECT page, views FROM t ORDER BY views DESC, page, project LIMIT 10"),
]

# name, colq file, extra options
CONFIGS = [
    ("row engine", "compressed", ["--engine", "row"]),
    ("vector, 1 thread", "compressed", ["--threads", "1"]),
    ("vector, 8 threads", "compressed", ["--threads", "8"]),
    ("8 threads, no skipping", "compressed", ["--threads", "8", "--no-skip"]),
    ("8 threads, uncompressed", "plain", ["--threads", "8"]),
]


def build_sqlite(path, csv_path):
    path.unlink(missing_ok=True)
    db = sqlite3.connect(path)
    db.execute("CREATE TABLE t(hour INTEGER, project TEXT, page TEXT, views INTEGER)")
    with open(csv_path, newline="", encoding="utf-8") as f:
        rows = csv.reader(f)
        next(rows)
        db.executemany("INSERT INTO t VALUES (?,?,?,?)", rows)
    db.commit()
    db.close()


def run_colq(binary, file, sql, options):
    done = subprocess.run([binary, "sql", str(file), sql, *options], capture_output=True, text=True,
                          encoding="utf-8", check=True)
    milliseconds = float(re.search(r"([0-9.e+-]+) ms", done.stderr).group(1))
    return list(csv.reader(io.StringIO(done.stdout, newline="")))[1:], milliseconds


def run_sqlite(path, sql):
    db = sqlite3.connect(path)
    start = time.perf_counter()
    rows = db.execute(sql).fetchall()
    milliseconds = (time.perf_counter() - start) * 1000
    db.close()
    return rows, milliseconds


def same(colq_rows, sqlite_rows):
    def equal(text, value):
        if isinstance(value, float):
            return math.isclose(float(text), value, rel_tol=1e-8)
        return text == ("NULL" if value is None else str(value))

    return len(colq_rows) == len(sqlite_rows) and all(
        len(a) == len(b) and all(map(equal, a, b)) for a, b in zip(colq_rows, sqlite_rows))


def summary(times):
    return "%.0f (%.0f-%.0f)" % (statistics.median(times), min(times), max(times))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("work_dir", type=pathlib.Path)
    parser.add_argument("--rounds", type=int, default=15)
    args = parser.parse_args()
    work = args.work_dir
    source = work / "pageviews.csv"
    files = {"compressed": work / "pageviews.colq", "plain": work / "pageviews_plain.colq"}
    database = work / "pageviews.db"

    for kind, file in files.items():
        start = time.perf_counter()
        subprocess.run([args.binary, "import", str(source), str(file)] + (["--plain"] if kind == "plain" else []),
                       check=True, capture_output=True)
        print("import %s: %.1f s" % (kind, time.perf_counter() - start))
    start = time.perf_counter()
    build_sqlite(database, source)
    print("import SQLite: %.1f s" % (time.perf_counter() - start))
    print("\n| File | MB |\n|---|---|")
    for name, path in [("CSV", source), ("SQLite", database), ("colq, uncompressed", files["plain"]),
                       ("colq, compressed", files["compressed"])]:
        print("| %s | %.0f |" % (name, path.stat().st_size / 1e6))

    names = [c[0] for c in CONFIGS] + ["SQLite"]
    print("\nMedian milliseconds (fastest-slowest) over %d rounds:\n" % args.rounds)
    print("| Query | " + " | ".join(names) + " |")
    print("|---" * (len(names) + 1) + "|")
    for title, sql in QUERIES:
        times = {name: [] for name in names}
        for _ in range(args.rounds):
            expected, ms = run_sqlite(database, sql)
            times["SQLite"].append(ms)
            for name, kind, options in CONFIGS:
                rows, ms = run_colq(args.binary, files[kind], sql, options)
                if not same(rows, expected):
                    raise SystemExit("wrong answer from %s for: %s\n%s\n%s" % (name, sql, rows[:3], expected[:3]))
                times[name].append(ms)
        print("| %s | %s |" % (title, " | ".join(summary(times[n]) for n in names)), flush=True)
    print("\nQueries:\n")
    for title, sql in QUERIES:
        print("- %s: `%s`" % (title, sql))


if __name__ == "__main__":
    main()
