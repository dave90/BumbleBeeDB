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
```

Useful flags: `--only q00,tpch_q03` runs a subset; `--skip-setup` reuses the db from a
previous run. `BBDB_BENCH_DML_ROWS=200000 python3 prepare_data.py` scales the DML load.
`BBDB_BENCH_STORED_SF=0.1 python3 prepare_data.py` does the same for the stored-table benchmark
(TPC-H scale factor, default 1). `BENCH_CACHE_MB=2048` sets the page cache of both engines in that
benchmark (default 512).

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

## Results (2026-12-23, Release, best of runs)

Apple M4 (10 cores, 16 GB), DuckDB v1.4.1 and SQLite 3.45.3 run in the same sitting. Ratio = BumbleBeeDB ÷ the other
engine: below 1 is faster.

| Benchmark | Compared with | Geometric mean | Total time | Faster in | Previous run (2026-12-22) |
|---|---|---:|---:|---:|---:|
| ClickBench, 42 queries | DuckDB | **1.25x** | 39.8 s vs 31.7 s | 10 | 1.27x |
| TPC-H, 21 queries | DuckDB | **1.57x** | 5.0 s vs 3.1 s | 0 | 1.87x (18 queries) |
| DML, 12 tests | SQLite | **1.91x** | 0.38 s vs 0.34 s | 1 | 1.91x |

Every result matches DuckDB's except ClickBench q03, a known overflow in `AVG(UserID)`.

TPC-H **q09, q13 and q19** are new: they used to take from 20 seconds to over a minute, and now take 0.46 s, 0.28 s and
0.26 s. ClickBench **q36** was removed: it compared `EventDate`, a day number in this file, with a date string, which
DuckDB rejects and BumbleBeeDB answers with no rows, so its times measured nothing. It was never part of the averages.

### ClickBench vs DuckDB

**Data:** one `hits.parquet` file, **99,997,497 rows × 105 columns, 14.8 GB** on disk
(226 row groups). The full ClickBench dataset, read by both engines from the same file.

![ClickBench: BumbleBeeDB vs DuckDB time per query](images/clickbench.svg)

<details>
<summary>Show the time of each query</summary>

| Query | BumbleBeeDB (s) | DuckDB (s) | Ratio |
|---|---:|---:|---:|
| q00 | 0.076 | 0.038 | 2.00x |
| q01 | 0.067 | 0.055 | 1.22x |
| q02 | 0.079 | 0.077 | 1.03x |
| q03 | 0.067 | 0.085 | 0.79x |
| q04 | 0.487 | 0.292 | 1.67x |
| q05 | 0.651 | 0.440 | 1.48x |
| q06 | 0.049 | 0.056 | 0.88x |
| q07 | 0.076 | 0.060 | 1.27x |
| q08 | 0.608 | 0.358 | 1.70x |
| q09 | 0.884 | 0.479 | 1.85x |
| q10 | 0.283 | 0.133 | 2.13x |
| q11 | 0.311 | 0.160 | 1.94x |
| q12 | 0.675 | 0.446 | 1.51x |
| q13 | 1.004 | 0.713 | 1.41x |
| q14 | 0.714 | 0.503 | 1.42x |
| q15 | 0.573 | 0.348 | 1.65x |
| q16 | 1.208 | 0.884 | 1.37x |
| q17 | 1.211 | 0.895 | 1.35x |
| q18 | 1.996 | 1.702 | 1.17x |
| q19 | 0.078 | 0.054 | 1.44x |
| q20 | 1.130 | 0.879 | 1.29x |
| q21 | 0.929 | 0.762 | 1.22x |
| q22 | 1.685 | 1.459 | 1.15x |
| q23 | 0.337 | 0.364 | 0.93x |
| q24 | 0.096 | 0.119 | 0.81x |
| q25 | 0.403 | 0.256 | 1.57x |
| q26 | 0.093 | 0.114 | 0.82x |
| q27 | 1.388 | 0.942 | 1.47x |
| q28 | 10.454 | 9.677 | 1.08x |
| q29 | 0.064 | 0.074 | 0.86x |
| q30 | 0.685 | 0.516 | 1.33x |
| q31 | 0.829 | 0.585 | 1.42x |
| q32 | 3.277 | 2.055 | 1.59x |
| q33 | 3.088 | 2.583 | 1.20x |
| q34 | 3.040 | 2.632 | 1.16x |
| q35 | 0.733 | 0.471 | 1.56x |
| q37 | 0.078 | 0.087 | 0.90x |
| q38 | 0.056 | 0.063 | 0.89x |
| q39 | 0.161 | 0.146 | 1.10x |
| q40 | 0.039 | 0.052 | 0.75x |
| q41 | 0.040 | 0.048 | 0.83x |
| q42 | 0.072 | 0.051 | 1.41x |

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
| q01 | 0.376 | 0.198 | 1.90x |
| q02 | 0.071 | 0.052 | 1.37x |
| q03 | 0.214 | 0.161 | 1.33x |
| q04 | 0.199 | 0.116 | 1.72x |
| q05 | 0.303 | 0.169 | 1.79x |
| q06 | 0.150 | 0.079 | 1.90x |
| q07 | 0.275 | 0.158 | 1.74x |
| q08 | 0.342 | 0.195 | 1.75x |
| q09 | 0.464 | 0.294 | 1.58x |
| q10 | 0.281 | 0.175 | 1.61x |
| q11 | 0.078 | 0.049 | 1.59x |
| q12 | 0.207 | 0.104 | 1.99x |
| q13 | 0.277 | 0.258 | 1.07x |
| q14 | 0.147 | 0.111 | 1.32x |
| q15 | 0.298 | 0.173 | 1.72x |
| q16 | 0.117 | 0.094 | 1.24x |
| q17 | 0.283 | 0.136 | 2.08x |
| q18 | 0.298 | 0.214 | 1.39x |
| q19 | 0.255 | 0.168 | 1.52x |
| q22 | 0.083 | 0.075 | 1.11x |
| mq07 | 0.281 | 0.157 | 1.79x |

</details>

### TPC-H on stored tables vs SQLite

**Data:** TPC-H at **scale factor 1** (8.7M rows, 6,001,215 in `lineitem`), loaded into each engine's own
tables, and the same rows as parquet (345 MB).

These numbers come from a different machine than the ones above: a 4-core Linux cloud VM (Xeon 2.1 GHz, 16 GB),
SQLite 3.45.1. Compare them with each other only. Best of 3 runs per query, all of them returning SQLite's rows.

| Page cache of both engines | BumbleBeeDB stored | SQLite stored | BumbleBeeDB parquet | vs SQLite (geomean) | vs parquet (geomean) |
|---|---:|---:|---:|---:|---:|
| 512 MB (BumbleBeeDB's default) | 211.6 s | 59.9 s | 3.0 s | **5.01x** | **43.35x** |
| 2 GB (the tables fit) | 27.1 s | 50.8 s | 3.0 s | **1.22x** | **8.68x** |

* **Stored vs parquet** is the cost of our row storage: same engine, same queries, same rows.
* **The cache decides.** `lineitem` alone does not fit in 512 MB, so every scan reads its pages again.
* **Opening** the stored database takes about 9 s (SQLite: 0.006 s). It is the `open` row, which the other rows and the
  averages leave out.
* **Loading** takes 183 s, against 26 s for SQLite. BumbleBeeDB reads parquet and SQLite reads CSV, so this is a rough
  comparison.

<details>
<summary>Show the time of each query, 512 MB cache</summary>

| Query | BumbleBeeDB stored (s) | SQLite stored (s) | vs SQLite | BumbleBeeDB parquet (s) | stored vs parquet |
|---|---:|---:|---:|---:|---:|
| open | 9.265 | 0.006 | 1654.46x | 0.018 | 526.42x |
| q01 | 5.619 | 5.902 | 0.95x | 0.194 | 28.92x |
| q02 | 0.387 | 0.032 | 11.93x | 0.034 | 11.27x |
| q03 | 12.615 | 2.134 | 5.91x | 0.124 | 102.07x |
| q04 | 17.210 | 0.446 | 38.62x | 0.101 | 170.40x |
| q05 | 12.049 | 1.153 | 10.45x | 0.181 | 66.50x |
| q06 | 4.265 | 1.304 | 3.27x | 0.082 | 52.08x |
| q07 | 11.913 | 1.250 | 9.53x | 0.160 | 74.59x |
| q08 | 11.598 | 27.065 | 0.43x | 0.189 | 61.27x |
| q09 | 13.647 | 3.057 | 4.46x | 0.383 | 35.68x |
| q10 | 11.889 | 4.002 | 2.97x | 0.200 | 59.47x |
| q11 | 0.364 | 0.459 | 0.79x | 0.050 | 7.28x |
| q12 | 11.642 | 1.924 | 6.05x | 0.099 | 118.08x |
| q13 | 0.570 | 3.777 | 0.15x | 0.304 | 1.87x |
| q14 | 10.940 | 1.290 | 8.48x | 0.090 | 121.01x |
| q15 | 15.255 | 2.446 | 6.24x | 0.148 | 102.86x |
| q16 | 0.275 | 0.181 | 1.52x | 0.069 | 3.99x |
| q17 | 26.563 | 0.103 | 258.90x | 0.141 | 187.86x |
| q18 | 22.179 | 1.238 | 17.91x | 0.144 | 153.92x |
| q19 | 11.385 | 0.928 | 12.27x | 0.135 | 84.09x |
| q22 | 0.330 | 0.101 | 3.28x | 0.035 | 9.49x |
| mq07 | 10.861 | 1.141 | 9.52x | 0.160 | 67.84x |
| **Total, 21 queries** | 211.557 | 59.932 | 3.53x | 3.024 | 69.96x |
| **Geometric mean** | | | 5.01x | | 43.35x |

</details>

<details>
<summary>Show the time of each query, 2 GB cache</summary>

| Query | BumbleBeeDB stored (s) | SQLite stored (s) | vs SQLite | BumbleBeeDB parquet (s) | stored vs parquet |
|---|---:|---:|---:|---:|---:|
| open | 8.601 | 0.006 | 1482.88x | 0.048 | 178.81x |
| q01 | 1.214 | 5.980 | 0.20x | 0.196 | 6.20x |
| q02 | 0.319 | 0.033 | 9.81x | 0.032 | 9.96x |
| q03 | 1.277 | 1.739 | 0.73x | 0.125 | 10.25x |
| q04 | 1.638 | 0.442 | 3.71x | 0.100 | 16.40x |
| q05 | 1.483 | 1.061 | 1.40x | 0.165 | 8.98x |
| q06 | 1.001 | 1.078 | 0.93x | 0.090 | 11.08x |
| q07 | 1.530 | 0.916 | 1.67x | 0.155 | 9.84x |
| q08 | 1.464 | 23.947 | 0.06x | 0.235 | 6.23x |
| q09 | 2.429 | 2.026 | 1.20x | 0.371 | 6.55x |
| q10 | 1.547 | 3.196 | 0.48x | 0.195 | 7.92x |
| q11 | 0.317 | 0.453 | 0.70x | 0.054 | 5.91x |
| q12 | 1.335 | 1.464 | 0.91x | 0.107 | 12.45x |
| q13 | 0.476 | 2.856 | 0.17x | 0.305 | 1.56x |
| q14 | 1.051 | 0.838 | 1.25x | 0.093 | 11.34x |
| q15 | 2.143 | 1.989 | 1.08x | 0.142 | 15.07x |
| q16 | 0.259 | 0.158 | 1.64x | 0.070 | 3.68x |
| q17 | 2.337 | 0.095 | 24.65x | 0.142 | 16.42x |
| q18 | 2.295 | 0.818 | 2.80x | 0.153 | 14.95x |
| q19 | 1.234 | 0.779 | 1.58x | 0.128 | 9.61x |
| q22 | 0.308 | 0.094 | 3.29x | 0.033 | 9.45x |
| mq07 | 1.457 | 0.809 | 1.80x | 0.150 | 9.73x |
| **Total, 21 queries** | 27.113 | 50.768 | 0.53x | 3.042 | 8.91x |
| **Geometric mean** | | | 1.22x | | 8.68x |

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

| Test | BumbleBeeDB (s) | SQLite (s) | Ratio |
|---|---:|---:|---:|
| load | 0.065 | 0.024 | 2.71x |
| update_pred | 0.026 | 0.010 | 2.60x |
| point_range | 0.017 | 0.008 | 2.12x |
| point_in | 0.018 | 0.008 | 2.25x |
| delete_pred | 0.020 | 0.009 | 2.22x |
| txn_autocommit | 0.031 | 0.199 | 0.16x |
| txn_single | 0.030 | 0.009 | 3.33x |
| insert_join | 0.046 | 0.014 | 3.29x |
| update_join | 0.037 | 0.015 | 2.47x |
| delete_join | 0.038 | 0.014 | 2.71x |
| update_join_in | 0.024 | 0.014 | 1.71x |
| delete_join_in | 0.023 | 0.014 | 1.64x |

</details>

Times are the best of 12 passes over the whole sequence, each on a fresh database, alternating the
two engines (SQLite 3.45.3). `txn_autocommit` is N single-statement transactions: BumbleBeeDB's
commit is far cheaper than SQLite's fsync-per-commit. The rest is dominated by per-statement fixed
cost at these 20–75 ms timings.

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

* **One process for all queries.** Opening a BumbleBeeDB database reads its tables, which would hide the queries, so
  these configs use the `session` driver: the database is opened before the clock starts. Only `tpch_open` times a new
  process. The first try of a query can find a colder cache than the next ones; the report uses the best.
* **SQLite is set up to do well.** It gets the primary keys of the TPC-H specification (as BumbleBeeDB does), `ANALYZE`,
  the same cache size as BumbleBeeDB, and indexes on `l_partkey` and `o_custkey`. BumbleBeeDB has no secondary
  indexes. Without those two, SQLite's q17 and q22 grow with the square of the data
  (29 s and 7 s at scale factor 0.1).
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
