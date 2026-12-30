# BumbleBeeDB benchmark suite

Head-to-head performance benchmarks for BumbleBeeDB against established engines:

* **OLAP query performance vs DuckDB** — TPC-H + ClickBench, over parquet.
* **Stored tables vs SQLite** — the same TPC-H queries over tables loaded into the database,
  also compared with BumbleBeeDB on parquet files holding the same rows.
* **DML performance vs SQLite** — bulk load, predicate update/delete, point ops,
  transaction overhead.

The harness is config-driven and ported from the sibling BumbleBee (datalog)
benchmark runner. Each engine is one JSON config: an untimed `setup` phase, then a
list of single-statement `tests`, each run a few times and timed by wall-clock.
Results are written to a timestamped CSV under `results/` with the delta vs the
comparison engine and vs this config's own previous run.

## Layout

```
benchmark_runner.py     the harness (config in, results CSV out)
prepare_data.py         builds fixtures + generated setup/DML scripts under data/
stored_report.py        joins the three stored-table result files into one table
compare_builds.py       runs the benchmarks on two builds of BumbleBeeDB and looks for regressions (used by CI)
dml_report.py           runs both DML configs in turns, prints the table below and draws images/dml.svg
configs/                one JSON per engine (checked in)
  duckdb_olap.json          OLAP reference
  bumblebeedb_olap.json     OLAP under test  (comparison_config -> duckdb_olap)
  sqlite_tpch_stored.json        stored-table reference
  bumblebeedb_tpch_stored.json   stored tables under test  (comparison_config -> sqlite_tpch_stored)
  bumblebeedb_tpch_parquet.json  the same rows as parquet  (comparison_config -> sqlite_tpch_stored)
  sqlite_dml.json           DML reference
  bumblebeedb_dml.json      DML under test   (comparison_config -> sqlite_dml)
queries/olap/           engine-neutral query bodies (checked in)
  clickbench/ q*.sql
  tpch/       q*.sql
  tpch_sqlite/ q*.sql     the few TPC-H queries SQLite needs spelled differently
data/                   generated, gitignored: parquet symlinks, setup + DML SQL, db files
results/                generated, gitignored: timestamped CSVs + saved reference outputs
```

Query bodies are **engine-neutral**: they reference logical table names (`hits`,
`lineitem`, …). The per-engine setup binds those names to the *same* parquet bytes —
an external table for BumbleBeeDB (`CREATE TABLE t () WITH (format='parquet',
location=…)`, which adopts a foreign parquet folder and infers the schema), a view
for DuckDB. So both engines read the identical files; the comparison is honest.

## Prerequisites

* **BumbleBeeDB, built Release.** Debug builds carry a sanitizer and are ~100× slower
  — useless for timing. Build it and point the harness at it:
  ```bash
  cmake -S .. -B ../build -DCMAKE_BUILD_TYPE=Release && cmake --build ../build -j
  export BBDB_BIN=../build/BumbleBee     # the default the configs assume
  ```
* **DuckDB CLI** and **SQLite CLI**. Overridable via `DUCKDB_BIN` / `SQLITE_BIN`
  (defaults: `$HOME/.duckdb/cli/latest/duckdb`, `sqlite3`).
* **Parquet fixtures.** By default taken from the sibling datalog repo's downloads
  (`~/git/BumbleBee/benchmarks/downloads/{hits.parquet,tpch/*.parquet}`). Override the
  root with `BBDB_BENCH_FIXTURES=/path/to/parquet_root`.

* **tpchgen-cli**, only for the stored-table benchmark: `pip install tpchgen-cli` (or point
  `TPCHGEN_BIN` at it). It generates that benchmark's data; without it `prepare_data.py` skips it.

## Running

Run everything from this `benchmarks/` directory.

```bash
python3 prepare_data.py                                   # once: fixtures + generated scripts

# OLAP: reference first (it saves the expected outputs), then the engine under test.
python3 benchmark_runner.py configs/duckdb_olap.json
python3 benchmark_runner.py configs/bumblebeedb_olap.json

# Stored tables: same order, then one table with all three.
python3 benchmark_runner.py configs/sqlite_tpch_stored.json
python3 benchmark_runner.py configs/bumblebeedb_tpch_stored.json
python3 benchmark_runner.py configs/bumblebeedb_tpch_parquet.json
python3 stored_report.py

# DML: same order.
python3 benchmark_runner.py configs/sqlite_dml.json
python3 benchmark_runner.py configs/bumblebeedb_dml.json
python3 dml_report.py                                     # or: 12 passes of both, table and chart
```

Useful flags: `--only q00,tpch_q03` runs a subset; `--skip-setup` reuses the db from a
previous run. `BBDB_BENCH_DML_ROWS=200000 python3 prepare_data.py` scales the DML load.
`BBDB_BENCH_STORED_SF=0.1 python3 prepare_data.py` does the same for the stored-table benchmark
(TPC-H scale factor, default 1). `BENCH_CACHE_MB=2048` sets the page cache of both engines in that
benchmark (default 2048).

## Comparing two builds

`compare_builds.py` runs the benchmarks on two builds of BumbleBeeDB in turns and exits with 1 if the second one is slower.
It needs no other engine, only the data of `prepare_data.py`.

```bash
python3 compare_builds.py --base /path/to/old/BumbleBee --head ../build/BumbleBee     # --suites tpch,dml for a part
```

A test counts as slower when its best time is over 10% and 2 ms worse, a suite when its mean is over 5% worse, each in two
separate measurements. CI does this for every pull request into `main` that changes the engine
(`.github/workflows/pr-gate.yml`), on 5 million rows of ClickBench, TPC-H at scale factor 1 (parquet and stored) and the DML
tests. GitHub's machines are shared and noisy, so slowdowns of a few percent go unnoticed there, and the times above
still come from the M4.

## Reading the results

The console prints avg/min per test plus deltas; the CSV has the full detail. The
`match` column:

| value       | meaning                                                                   |
|-------------|---------------------------------------------------------------------------|
| `ref`       | the reference engine's run (it defines the expected output)               |
| `match`     | output equals the reference engine's (order-independent, whitespace-norm) |
| `mismatch`  | ran, but output differs — often just string quoting/number formatting     |
| `ERROR`     | failed unexpectedly — a real gap worth filing                             |
| `xfail`     | failed as expected (feature not implemented yet — see below)              |
| `xfail-PASS`| an xfail test **succeeded** — the feature landed; drop the `xfail` marker  |
| `-`         | correctness not compared (all DML tests: no comparable rows)              |

## Expected failures (xfail)

A test can carry an `"xfail": "<feature>"` marker in its config for SQL BumbleBeeDB
does not implement yet: the harness still runs and times it, but an error is expected,
not a regression. When the marker turns into `xfail-PASS`, the feature works — remove
the marker. **No test carries one today**: every ported TPC-H and ClickBench query runs.

## Results (2026-12-30, Release, best of runs)

Apple M4 (10 cores, 16 GB), DuckDB v1.4.1 and SQLite 3.45.3, each run in the same sitting as BumbleBeeDB. Ratio =
BumbleBeeDB ÷ the other engine: below 1 is faster. All runs are of
2026-12-30, with the code of #91. Against DuckDB: best of 6 rounds in which the engines took turns (2 for ClickBench q28).

| Benchmark | Compared with | Geometric mean | Total time | Faster in | Previous run |
|---|---|---:|---:|---:|---:|
| ClickBench, 42 queries | DuckDB | **0.87x** | 31.6 s vs 31.6 s | 26 | 0.88x |
| TPC-H, 21 queries | DuckDB | **1.31x** | 3.7 s vs 2.7 s | 3 | 1.28x |
| TPC-H on stored tables, 21 queries | SQLite | **0.38x** | 3.5 s vs 16.2 s | 16 | 0.40x |
| DML, 12 tests | SQLite | **0.95x** | 0.17 s vs 0.30 s | 5 | 0.62x (before closing synced the file) |

Every result matches DuckDB's except ClickBench q03, a known overflow in `AVG(UserID)`.

The previous runs against DuckDB are of 2026-12-28, after #81. The differences since then are within the noise. Measured
the same way, the version before #81 is at 1.43x on TPC-H and at 1.16x on ClickBench.

ClickBench **q36** was removed: it compared `EventDate`, a day number in this file, with a date string, which DuckDB
rejects and BumbleBeeDB answers with no rows, so its times measured nothing. It was never part of the averages.

### ClickBench vs DuckDB

**Data:** one `hits.parquet` file, **99,997,497 rows × 105 columns, 14.8 GB** on disk
(226 row groups). The full ClickBench dataset, read by both engines from the same file.

![ClickBench: BumbleBeeDB vs DuckDB time per query](images/clickbench.svg)

<details>
<summary>Show the time of each query</summary>

| Query | BumbleBeeDB (s) | DuckDB (s) | Ratio |
|---|---:|---:|---:|
| q00 | 0.021 | 0.040 | 0.52x |
| q01 | 0.049 | 0.059 | 0.83x |
| q02 | 0.064 | 0.079 | 0.81x |
| q03 | 0.054 | 0.090 | 0.60x |
| q04 | 0.366 | 0.304 | 1.21x |
| q05 | 0.561 | 0.449 | 1.25x |
| q06 | 0.036 | 0.066 | 0.55x |
| q07 | 0.053 | 0.062 | 0.85x |
| q08 | 0.429 | 0.391 | 1.10x |
| q09 | 0.596 | 0.508 | 1.17x |
| q10 | 0.131 | 0.145 | 0.90x |
| q11 | 0.157 | 0.166 | 0.94x |
| q12 | 0.464 | 0.446 | 1.04x |
| q13 | 0.689 | 0.706 | 0.98x |
| q14 | 0.499 | 0.506 | 0.99x |
| q15 | 0.418 | 0.356 | 1.17x |
| q16 | 0.910 | 0.865 | 1.05x |
| q17 | 0.916 | 0.870 | 1.05x |
| q18 | 1.470 | 1.613 | 0.91x |
| q19 | 0.066 | 0.058 | 1.15x |
| q20 | 0.990 | 1.030 | 0.96x |
| q21 | 0.794 | 0.772 | 1.03x |
| q22 | 1.143 | 1.671 | 0.68x |
| q23 | 0.199 | 0.394 | 0.50x |
| q24 | 0.059 | 0.127 | 0.46x |
| q25 | 0.282 | 0.271 | 1.04x |
| q26 | 0.061 | 0.130 | 0.47x |
| q27 | 1.194 | 0.980 | 1.22x |
| q28 | 10.004 | 10.107 | 0.99x |
| q29 | 0.063 | 0.103 | 0.62x |
| q30 | 0.516 | 0.516 | 1.00x |
| q31 | 0.633 | 0.577 | 1.10x |
| q32 | 2.308 | 1.940 | 1.19x |
| q33 | 2.327 | 2.021 | 1.15x |
| q34 | 2.143 | 2.183 | 0.98x |
| q35 | 0.553 | 0.488 | 1.13x |
| q37 | 0.077 | 0.115 | 0.67x |
| q38 | 0.048 | 0.066 | 0.73x |
| q39 | 0.135 | 0.145 | 0.93x |
| q40 | 0.031 | 0.049 | 0.64x |
| q41 | 0.031 | 0.049 | 0.62x |
| q42 | 0.041 | 0.051 | 0.81x |

</details>

### TPC-H vs DuckDB

**Data:** 8 parquet tables, **43.3M rows, 1.70 GB** on disk (≈ scale factor 5), read by
both engines from the same files:

| Table | Rows | Size |
|---|---:|---:|
| lineitem | 29,999,795 | 1.10 GB |
| orders | 7,500,000 | 287 MB |
| partsupp | 4,000,000 | 219 MB |
| part | 1,000,000 | 32 MB |
| customer | 750,000 | 62 MB |
| supplier | 50,000 | 3.9 MB |
| nation | 25 | 2 KB |
| region | 5 | 1 KB |

![TPC-H: BumbleBeeDB vs DuckDB time per query](images/tpch.svg)

<details>
<summary>Show the time of each query</summary>

| Query | BumbleBeeDB (s) | DuckDB (s) | Ratio |
|---|---:|---:|---:|
| q01 | 0.293 | 0.185 | 1.58x |
| q02 | 0.052 | 0.049 | 1.06x |
| q03 | 0.163 | 0.123 | 1.33x |
| q04 | 0.141 | 0.103 | 1.36x |
| q05 | 0.245 | 0.135 | 1.82x |
| q06 | 0.107 | 0.067 | 1.60x |
| q07 | 0.204 | 0.135 | 1.51x |
| q08 | 0.287 | 0.166 | 1.73x |
| q09 | 0.383 | 0.262 | 1.46x |
| q10 | 0.176 | 0.150 | 1.17x |
| q11 | 0.051 | 0.044 | 1.16x |
| q12 | 0.149 | 0.092 | 1.62x |
| q13 | 0.213 | 0.223 | 0.96x |
| q14 | 0.107 | 0.097 | 1.10x |
| q15 | 0.195 | 0.152 | 1.29x |
| q16 | 0.076 | 0.086 | 0.89x |
| q17 | 0.232 | 0.121 | 1.91x |
| q18 | 0.214 | 0.190 | 1.12x |
| q19 | 0.171 | 0.148 | 1.15x |
| q22 | 0.064 | 0.070 | 0.90x |
| mq07 | 0.207 | 0.143 | 1.45x |

</details>

### TPC-H on stored tables vs SQLite

**Data:** TPC-H at **scale factor 1** (8.7M rows, 6,001,215 in `lineitem`), loaded into each engine's own
tables, and the same rows as parquet (345 MB).

Best of 9 runs per query and engine, all of them returning SQLite's rows. Both engines have a 2 GB page cache. The times
on parquet are older, of 2026-12-25 (best of 3), so the comparison with parquet is less exact than the one with SQLite.

| | BumbleBeeDB stored | SQLite stored | BumbleBeeDB parquet |
|---|---:|---:|---:|
| Total, 21 queries | 3.5 s | 16.2 s | 0.9 s |
| BumbleBeeDB stored ÷ the other (geometric mean) | | **0.38x** | **2.83x** |

* **Faster than SQLite on 16 of 21 queries, and at most 1.8x slower on the others**: q02, q04, q05, q07 and mq07. q22 is
  about level.
* **q01 varies a lot** from one process to the next, between about 0.36 s and 0.6 s, for the same number of instructions.
* **A join with few rows on one side now looks up its matches in an index** instead of reading the whole table. The
  version before that change, measured on 2026-12-25, takes 5.0 s and has a mean of 0.65x: q17 went from 0.366 s to
  0.020 s, q19 from 0.313 s to 0.017 s and q02 from 0.058 s to 0.015 s. q05 and q07 are about 5% slower than before.
* **Both engines have the same indexes**: the primary keys, `l_partkey` and `o_custkey`. Until now only SQLite had the
  last two, because BumbleBeeDB had no `CREATE INDEX`.
* **Stored vs parquet** is the cost of our row storage: same engine, same queries, same rows.
* **The cache matters.** With BumbleBeeDB's default of 512 MB, the same queries took 9.6 s in total on 2026-12-25, 0.72x
  SQLite with the same cache (geometric mean), and SQLite was faster on 11 of them. The database takes 2.3 GB on disk (SQLite's: 1.3
  GB), so a 2 GB cache does not hold all of it either.
* **Opening** the stored database takes 0.008 s, as in SQLite. It is the `open` row, which the other rows and the
  averages leave out.
* **Loading**, with the indexes, takes 15 s, against 24 s for SQLite. Each uses its own default cache here, and
  BumbleBeeDB reads parquet while SQLite reads CSV, so this is a rough comparison.

<details>
<summary>Show the time of each query</summary>

| Query | BumbleBeeDB stored (s) | SQLite stored (s) | vs SQLite | BumbleBeeDB parquet (s) | stored vs parquet |
|---|---:|---:|---:|---:|---:|
| open | 0.008 | 0.008 | 0.94x | 0.006 | 1.33x |
| q01 | 0.459 | 2.314 | 0.20x | 0.071 | 6.46x |
| q02 | 0.015 | 0.009 | 1.73x | 0.013 | 1.15x |
| q03 | 0.217 | 0.415 | 0.52x | 0.044 | 4.93x |
| q04 | 0.175 | 0.151 | 1.16x | 0.038 | 4.61x |
| q05 | 0.292 | 0.240 | 1.22x | 0.054 | 5.41x |
| q06 | 0.224 | 0.371 | 0.60x | 0.031 | 7.23x |
| q07 | 0.273 | 0.259 | 1.06x | 0.051 | 5.35x |
| q08 | 0.104 | 6.639 | 0.02x | 0.059 | 1.76x |
| q09 | 0.220 | 0.662 | 0.33x | 0.073 | 3.01x |
| q10 | 0.140 | 1.023 | 0.14x | 0.067 | 2.09x |
| q11 | 0.072 | 0.194 | 0.37x | 0.018 | 4.00x |
| q12 | 0.180 | 0.699 | 0.26x | 0.043 | 4.19x |
| q13 | 0.054 | 1.029 | 0.05x | 0.040 | 1.35x |
| q14 | 0.171 | 0.358 | 0.48x | 0.033 | 5.18x |
| q15 | 0.324 | 0.707 | 0.46x | 0.062 | 5.23x |
| q16 | 0.059 | 0.079 | 0.74x | 0.025 | 2.36x |
| q17 | 0.020 | 0.036 | 0.55x | 0.047 | 0.43x |
| q18 | 0.177 | 0.336 | 0.53x | 0.053 | 3.34x |
| q19 | 0.017 | 0.374 | 0.04x | 0.049 | 0.35x |
| q22 | 0.027 | 0.027 | 0.97x | 0.013 | 2.08x |
| mq07 | 0.274 | 0.259 | 1.06x | 0.052 | 5.27x |
| **Total, 21 queries** | 3.495 | 16.182 | 0.22x | 0.936 | 3.73x |
| **Geometric mean** | | | 0.38x | | 2.83x |

</details>

### DML vs SQLite

**Data:** on-disk databases (`bbdb_dml.db` vs a SQLite file), generated by `prepare_data.py`:

* `bench` table: **20,000 rows** bulk-loaded by one INSERT (`load`, a 476 KB statement).
* `update_pred` / `delete_pred`: predicate over roughly half / a tenth of `bench`.
* `point_range` / `point_in`: 1,000 rows by key range / 1,000 keys in an `IN` list.
* `txn_autocommit` / `txn_single`: 1,000 single-row INSERTs, each its own transaction / all in one.
* `*_join`: `fact` (20,000 rows) joined to `dim` (1,000 rows).

`BBDB_BENCH_DML_ROWS` / `BBDB_BENCH_DIM_ROWS` scale these.

![DML: BumbleBeeDB vs SQLite time per test](images/dml.svg)

<details>
<summary>Show the time of each test</summary>

| Test | BumbleBeeDB (ms) | SQLite (ms) | Ratio |
|---|---:|---:|---:|
| load | 30.8 | 22.1 | 1.39x |
| update_pred | 11.7 | 8.9 | 1.31x |
| point_range | 9.9 | 6.8 | 1.46x |
| point_in | 10.9 | 7.5 | 1.45x |
| delete_pred | 10.9 | 8.0 | 1.36x |
| txn_autocommit | 16.8 | 175.5 | 0.10x |
| txn_single | 16.4 | 8.1 | 2.02x |
| insert_join | 14.2 | 12.8 | 1.11x |
| update_join | 12.0 | 13.9 | 0.86x |
| delete_join | 11.9 | 13.0 | 0.92x |
| update_join_in | 10.8 | 13.1 | 0.82x |
| delete_join_in | 9.6 | 12.9 | 0.74x |
| **Total, 12 tests** | 165.9 | 302.6 | 0.55x |
| **Geometric mean** | | | 0.95x |

</details>

Times are the best of 12 passes over the whole sequence, each on a fresh database, alternating the
two engines (`dml_report.py`, SQLite 3.45.3, M4 on mains power). A second run gave 0.94x.

* **`txn_autocommit` is not a like-for-like win.** It is N single-statement transactions: SQLite forces each commit
  to disk, and BumbleBeeDB does not, because it has no write-ahead log yet. Without this test the mean is 1.17x.
* **Every test pays for one close.** Since #91 closing a changed database forces it to disk, in an order that keeps the
  last saved state if the close is cut short. That adds 3 to 5 ms to each test on this machine; the mean was 0.62x before.
* **Still slower than SQLite:** `txn_single` (N one-row INSERTs in one transaction), `load` (one large INSERT),
  `insert_join`, and the updates and deletes by predicate or key (`update_pred`, `delete_pred`, `point_range`, `point_in`).

## Notes & caveats

* **Cold cache, per query** (except the stored-table benchmark, see below). Each test is a fresh process (BumbleBeeDB `-c`, DuckDB
  `-c`, SQLite stdin), so every query pays startup + a cold buffer pool / cold parquet
  read. This is deliberately symmetric — DuckDB gets a fresh process too — but it means
  these numbers measure cold single-query latency, not warm/repeated execution.
* **DML mutates in place.** DML tests run as a sequence against one seeded table;
  mutating ops use `num_tries: 1` so repeated runs don't compound. `txn_autocommit` vs
  `txn_single` isolates per-commit overhead (N autocommits vs the same N in one txn).
* **BumbleBeeDB's DML config uses the `stdin` driver**, exactly like the SQLite reference.
  The `run` driver would spell the statement as `-c "$(cat $FILE)"`, and for a large DML file
  the shell's command substitution becomes the measurement: a 475 KB `load.sql` costs ~0.30s
  of `zsh` before the engine is even exec'd (`time /usr/bin/true "$(cat data/dml/load.sql)"`
  reproduces it with no database involved). SQLite, fed `< $FILE`, pays none of that — so the
  `run` driver was timing our shell against their engine. The OLAP configs keep `-c` because
  *both* engines use it there and the query files are ~1 KB.

### Stored-table TPC-H (`*_tpch_stored`)

* **One process for all queries.** A new process would start every query with a cold cache and time the disk, so these
  configs use the `session` driver: the database is opened before the clock starts. Only `tpch_open` times a new
  process. The first try of a query can find a colder cache than the next ones; the report uses the best.
* **SQLite is set up to do well.** It gets the primary keys of the TPC-H specification (as BumbleBeeDB does), `ANALYZE`,
  the same cache size as BumbleBeeDB, and indexes on `l_partkey` and `o_custkey`, which BumbleBeeDB has too. Without
  those two, SQLite's q17 and q22 grow with the square of the data (8 s and 2 s at scale factor 0.1).
* **SQLite spellings** (`queries/olap/tpch_sqlite/`): it has no `extract()` or `regexp_replace()`, so q07, q08, q09 and
  q22 use `substr()`. q14 tells it to scan `lineitem`, because it picks the `l_partkey` index, over 10x slower.
* SQLite runs a query on one thread and BumbleBeeDB on all cores, so a win on a big scan says little by itself.

### DML sourced from a join (`*_join`)

`load`/`update_pred`/`delete_pred` and friends write literals, so they only ever measure the
write path. The `*_join` tests drive the same three operations from a two-table join
(`fact` 20k rows ⋈ `dim` 1k rows, both seeded untimed in setup), so one statement pays for a
scan + hash join **and** the write — the shape a real ETL statement has:

| test | statement |
|------|-----------|
| `dml_insert_join` | `INSERT INTO bench SELECT … FROM fact, dim WHERE fact.bucket = dim.b AND dim.w < 500` |
| `dml_update_join` | `UPDATE bench SET v = v + 1 WHERE v > (SELECT avg(dim.w) FROM fact, dim WHERE …)` |
| `dml_delete_join` | `DELETE FROM bench WHERE v > (SELECT max(dim.w) FROM fact, dim WHERE …)` |
| `dml_update_join_in` | `UPDATE bench SET v = v + 1 WHERE k IN (SELECT fact.fk FROM fact, dim WHERE …)` |
| `dml_delete_join_in` | `DELETE FROM bench WHERE k IN (SELECT fact.fk FROM fact, dim WHERE …)` |

The last two are the row-matching shape: the join names the individual rows to write, rather
than collapsing to one aggregate the predicate compares against. They were xfail when the tests
were added — BumbleBeeDB only accepted an IN/EXISTS subquery in a *SELECT's* WHERE — and were
what prompted the fix that flattens such a conjunct into a SEMI/ANTI join for UPDATE/DELETE too.
Note that a semi join is load-bearing here, not an inner one: `fact` has several rows per bucket,
and a target row matched N times must still be written once.

Since the `match` column is `-` for every DML test (no comparable rows), the join tests were
checked by hand instead: running the whole sequence on both engines leaves byte-identical
state (`count(*), sum(k), sum(v)` = `9083, 83242524, 2488827` on each).
* **Only parquet.** BumbleBeeDB has no CSV reader, so only the parquet OLAP variants
  are included (the datalog suite's CSV variants are dropped).

Throwaway: second run of the cheating test.
