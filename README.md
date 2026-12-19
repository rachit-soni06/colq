# colq

A small columnar analytics engine in C++20, built to answer one question: **how much does each of the usual
optimisations actually contribute?** Each can be switched off and measured, and the answers are checked against SQLite.

It has its own file format (not Parquet-compatible), a row-at-a-time engine as the baseline, a vectorised engine, and
a parser for a subset of `SELECT`. No third-party dependencies; SQLite is used only by the tests and benchmarks.

## Results

About 4.1 million rows of Wikipedia pageview counts (`hour, project, page, views`): every third line of two hourly
dumps from 2 June 2025. Laptop with an Intel i7-1355U, WSL2 (Ubuntu, 12 logical cores, 7 GB), GCC 15.2, `-O3`,
SQLite 3.46.1. Median milliseconds (fastest-slowest) over 15 rounds:

| Query | row engine | vector, 1 thread | vector, 8 threads | 8 threads, no skipping | 8 threads, uncompressed | SQLite |
|---|---|---|---|---|---|---|
| Total | 32 (31-39) | 23 (22-25) | 19 (16-21) | 19 (18-21) | 24 (21-27) | 215 (204-257) |
| Filter on two columns | 80 (73-92) | 33 (25-56) | 37 (33-41) | 34 (31-38) | 77 (71-84) | 183 (179-211) |
| Filter that skips half | 42 (41-57) | 20 (19-21) | 14 (13-17) | 18 (16-22) | 21 (20-22) | 187 (185-210) |
| Group, few groups | 121 (119-141) | 79 (71-93) | 92 (82-107) | 90 (83-101) | 104 (98-115) | 1093 (1076-1112) |
| Group, millions of groups | 6019 (5736-6833) | 1117 (1097-1214) | 1179 (1132-1310) | 1239 (1207-1613) | 1226 (1171-1632) | 2287 (2132-3193) |
| Top 10 rows | 366 (302-451) | 237 (206-280) | 247 (232-305) | 270 (232-320) | 292 (251-340) | 410 (310-492) |

<details><summary>The queries</summary>

- Total: `SELECT count(*), sum(views) FROM t`
- Filter on two columns: `SELECT count(*), sum(views) FROM t WHERE views > 10 AND project = 'en'`
- Filter that skips half: `SELECT sum(views) FROM t WHERE hour = 12`
- Group, few groups: `SELECT project, sum(views) AS v FROM t GROUP BY project ORDER BY v DESC, project LIMIT 10`
- Group, millions of groups: `SELECT page, sum(views) AS v FROM t GROUP BY page ORDER BY v DESC, page LIMIT 10`
- Top 10 rows: `SELECT page, views FROM t ORDER BY views DESC, page, project LIMIT 10`

</details>

| File | MB |
|---|---|
| CSV | 132 |
| SQLite | 157 |
| colq, uncompressed | 203 |
| colq, compressed | 120 |

### What helped

- **Vectorised execution:** 1.4 to 2.4 times faster than the row engine on everything except the million-group query.
  The 5 times there is mostly the vectorised engine's more compact group table, not batching.
- **Compression:** more than halved the time of the two-column filter and took the file from 203 MB to 120 MB. It is
  only slightly smaller than the CSV because most page titles are unique.
- **A faster checksum:** verifying chunks with a byte-at-a-time hash was once the largest cost of reading them.
  Replacing it with XXH64 took one 24 MB column from about 27 ms to under 2 ms (measured on synthetic data).

### What did not help much

- **Threads:** only chunk loading and filtering run in parallel; aggregation and sorting use one thread. Where those
  dominate, 8 threads are no faster than 1.
- **Zone maps:** skipping half the chunks saved about 4 ms of 18, and they cannot help when values are not clustered.

### Two losses to SQLite, and their fixes

The first run of this benchmark had colq well behind on two queries (vectorised, one thread):

| Query | Before | After | SQLite, same run as "after" |
|---|---|---|---|
| Group, millions of groups | 8947 ms | 1117 ms | 2287 ms |
| Top 10 rows | 1215 ms | 237 ms | 410 ms |

- **Grouping** kept a large object and several small allocations for every group, then sorted all the groups to return
  ten. Group keys and totals are now flat arrays indexed by group number, found through an open-addressing hash table.
- **Top 10** built every row as a result, strings included, before comparing it. A row that cannot make the `LIMIT` is
  now rejected before it is built. Groups go through the same check.

On totals and filters, colq on one thread is 5 to 9 times faster than SQLite. That is the easy case for a column store:
SQLite reads whole rows, here without any index. With suitable indexes SQLite would do far better on selective filters.

### Reading the numbers

This is one laptop and the timings are noisy; differences under about 30% may not be real. SQLite is single-threaded,
so compare it with the one-thread column. colq's time excludes process start and reading the file's footer; SQLite's
covers running the query and fetching the rows on a new connection. Files were in the operating system's cache.

## Build and run

Needs CMake 3.20+, a C++20 compiler (GCC or Clang) and, for the SQLite comparison, `libsqlite3-dev`.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build

./build/colq import data.csv data.colq
./build/colq sql data.colq "SELECT project, sum(views) AS v FROM t GROUP BY project ORDER BY v DESC LIMIT 5"
```

To reproduce the benchmark (downloads about 100 MB from dumps.wikimedia.org):

```sh
python3 bench/pageviews.py ~/pageviews
python3 bench/run.py build/colq ~/pageviews
```

## Design

**File.** Columns are stored in chunks of 65,536 rows. A footer records where each chunk is, its XXH64 checksum and
its minimum and maximum (the zone map). Integers are stored as an offset from the chunk minimum in 1, 2 or 4 bytes;
strings use a per-chunk dictionary when that is smaller. A reader loads only the columns a query names.

**Engines.** Both share name resolution and type checking, so they accept and reject the same queries. The row engine
pulls one row at a time through virtual operators. The vectorised engine works on 2,048 rows at a time: filters narrow
a list of surviving row positions, and each kernel is a typed loop.

**SQL.** `SELECT` columns, `*`, `count`, `sum`, `min`, `max`, `avg` and `AS`; `WHERE` with comparisons of a column to
a literal joined by `AND`, `OR`, `NOT` and parentheses; `GROUP BY`; `ORDER BY`; `LIMIT`.

## Testing

Unit tests cover the format, damaged files, both engines and the parser. A differential test runs random queries over
random tables through SQLite and both engines and compares the answers. The benchmark also checks every answer against
SQLite. To run under AddressSanitizer and UndefinedBehaviorSanitizer, configure with `-DCOLQ_SANITIZE=ON`.

Two intended differences from SQLite: column names are case-sensitive, and because colq computes every group before
applying `LIMIT`, it can report a `sum` overflow in a group SQLite never reaches.

## Limitations

No joins, `HAVING`, `DISTINCT`, arithmetic, `NULL` in stored data, or updates. One table per file, so the name after
`FROM` is ignored. The CSV importer holds the whole file in memory. Little-endian machines only.
