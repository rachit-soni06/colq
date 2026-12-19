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
| Total | 38 (34-47) | 27 (24-39) | 22 (19-29) | 22 (19-26) | 29 (24-36) | 266 (232-293) |
| Filter on two columns | 87 (77-94) | 36 (25-40) | 40 (34-47) | 35 (31-40) | 80 (70-89) | 196 (184-216) |
| Filter that skips half | 44 (43-62) | 21 (20-34) | 16 (13-18) | 20 (18-22) | 22 (20-24) | 196 (191-219) |
| Group, few groups | 126 (121-136) | 87 (80-98) | 99 (93-103) | 95 (85-100) | 112 (100-121) | 1159 (1117-1208) |
| Group, millions of groups | 15348 (13146-19049) | 8947 (7865-11628) | 9669 (8125-13172) | 10372 (8776-13087) | 10002 (8907-13358) | 2826 (2119-4078) |
| Top 10 rows | 1243 (1207-2734) | 1215 (1147-2734) | 1287 (1217-1782) | 1295 (1249-2092) | 1301 (1254-1952) | 323 (278-772) |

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

- **Vectorised execution:** 1.4 to 2.4 times faster than the row engine on totals and filters, 1.7 times on the
  million-group query, and no help for top 10.
- **Compression:** halved the time of the two-column filter and took the file from 203 MB to 120 MB. It is only
  slightly smaller than the CSV because most page titles are unique.
- **A faster checksum:** verifying chunks with a byte-at-a-time hash was once the largest cost of reading them.
  Replacing it with XXH64 took one 24 MB column from about 27 ms to under 2 ms (measured on synthetic data).

### What did not help much

- **Threads:** only chunk loading and filtering run in parallel; aggregation and sorting use one thread. Where those
  dominate, 8 threads are no faster than 1.
- **Zone maps:** skipping half the chunks saved about 4 ms of 20, and they cannot help when values are not clustered.

### Where colq loses to SQLite

- **Millions of groups (about 3 times slower).** A profile shows time spread across the hash table and per-group
  totals, memory allocation, and sorting all the groups to return ten. Each group's state is much larger than it needs
  to be.
- **Top 10 (about 4 times slower).** Every row is built as a result row, strings included, before it is compared.

Scans are 9 to 13 times faster than SQLite, but that is the easy case for a column store: SQLite reads whole rows,
here without any index. With suitable indexes SQLite would do far better on selective filters.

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
