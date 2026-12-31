# CLAUDE.md

BumbleBeeDB is a relational database written from scratch in C++20: a SQL front end
(parser/binder/planner/optimizer on a vendored `libpg_query`), a vectorized push-based execution
engine (DuckDB-style `DataChunk`/`Vector`), MVCC concurrency, and a persistent row-format storage
engine with a buffer pool. External parquet tables (Databricks-style: a folder of parquet files
governed by a manifest) can be queried and written alongside heap tables. Single process,
embedded + interactive shell.

## Build

```bash
# Release (no asserts, no sanitizer)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j

# Debug builds always carry a sanitizer: address (default) or thread
cmake -S . -B build-debug -DCMAKE_BUILD_TYPE=Debug -DSANITIZER=address
cmake -S . -B build-tsan  -DCMAKE_BUILD_TYPE=Debug -DSANITIZER=thread

# Small-vector build: STANDARD_VECTOR_SIZE=4 instead of 1024 (compile-time constant),
# used to exercise multi-chunk code paths with a handful of rows in e2e tests
cmake -S . -B build-smallvec -DCMAKE_BUILD_TYPE=Release -DBBDB_VECTOR_SIZE=4
```

Targets: `bumblebee_lib` (everything), `BumbleBee` (interactive shell), `unit_tests` (GoogleTest).

**Gotcha:** sources are collected with CMake `GLOB_RECURSE`. After **adding or removing a file**,
re-run `cmake .` in the build dir (or `cmake -S . -B <dir>`) or the new file silently isn't built
(symptom: "undefined symbol" at link, or 0 tests matching a new test file).

## Test

```bash
# Unit tests (GoogleTest). Single test: --gtest_filter
./build/unit_tests
./build/unit_tests --gtest_filter='TopNHeapTest*'

# Concurrency/MVCC tests are only meaningful under TSan
./build-tsan/unit_tests --gtest_filter='*Concurrent*:*Mvcc*'

# End-to-end SQL tests: pytest harness running .slt files against the shell
cmake --build build --target BumbleBee
python3 -m pytest test/e2e -q                       # whole corpus
python3 -m pytest test/e2e -k joins -v              # one category
python3 -m pytest test/e2e/slt/order_limit/topn.slt # one file

# Same corpus against the small-vector build (multi-chunk paths; also unlocks
# the `# require: small_vector` files)
cmake --build build-smallvec --target BumbleBee
BBDB_SLT_BIN=build-smallvec/BumbleBee BBDB_SLT_SMALL_VECTOR=1 python3 -m pytest test/e2e -q

# Same corpus file-backed (--db instead of --memory): real disk IO + catalog serialization,
# and it unlocks the `# require: durable` files in persistence/ (reopen semantics via `# restart`)
BBDB_SLT_DURABLE=1 python3 -m pytest test/e2e -q
```

Run the **full matrix** (unit + e2e on both builds + the durable e2e run) before declaring a
change done. Do **not** run
`unit_tests` from the smallvec build — unit tests assume `STANDARD_VECTOR_SIZE == 1024`.

`.slt` format and the `# config:` directives (`max_memory`, `threads`, `prefer_external`,
`morsel_pages`) are documented in `test/e2e/README.md`. Each `.slt` file gets a fresh in-memory
instance (`--memory --no-seed`) plus a per-file scratch folder: `${TMPDIR}` in SQL expands to it,
and a `# fixture: <files>` directive copies files from `test/e2e/fixtures/` into it (how the
external-table tests get parquet data). Use `query rowsort` whenever the operator doesn't
guarantee row order (hash join / hash aggregate / ties under parallelism).

## Repository map

```
src/include/            all public headers (mirrors src/), path-relative includes
src/binder/             SQL AST -> bound statements (libpg_query parse tree in)
src/planner/            bound statements -> AbstractPlanNode tree
src/optimizer/          plan rewrites: filter pushdown, NLJ->HashJoin, SortLimitAsTopN, column pruning, ...
src/execution/          physical operators, expression executor, physical plan generator
  operator/{scan,filter*,projection*,join,aggregate,order,persistent,helper*}/
  sort/                 shared sort machinery: TopNHeap, SortEntry + GatherSorted
  spill/*               SpillCollection (buffer-pool-backed scratch for out-of-core ops)
src/parallel/           Executor, Pipeline, PipelineExecutor, task scheduler (morsel-driven)
src/type/               LogicalType, Value, BumbleString, Vector/DataChunk + kernels
src/storage/            row-format TableHeap, pages, buffer pool (ARC), disk, B+tree, MVCC
  parquet/              parquet reader/writer (ported from BumbleBee-datalog), manifest protocol,
                        write ops (lock/part files), zone filter — external tables' storage layer
src/concurrency/        Transaction, TransactionManager, watermark
src/catalog/            catalog (persisted through the Database owner)
src/main/main.cpp       the shell
test/unit/              GoogleTest, mirrors src/ layout; shared helpers in test/unit/include/
test/e2e/slt/           sqllogictest files by category      (* = header-only operator)
```

Reference docs: `DEVELOP.MD` (coding style, enforced), `test/e2e/README.md` (`.slt` format and
config directives).

## Architecture in one pass

`BumbleBeeInstance::ExecuteSql` (src/bumblebee_instance.cpp) drives: parse (libpg_query) → bind →
plan → optimize → `PhysicalPlanGenerator` lowers `AbstractPlanNode`s to `PhysicalOperator`s →
`PipelineBuilder` cuts the operator tree into pipelines at **pipeline breakers** → the `Executor`
runs pipelines with morsel-parallel tasks → a `PhysicalResultCollector` sinks the result.

- An operator is a **source** (`GetData`), a **sink** (`Sink`/`Combine`/`Finalize`), and/or a
  streaming operator (`Execute`). `IsSink() == true` ⟺ pipeline breaker.
- Sink pattern: per-task lock-free `LocalSinkState`, merged into `GlobalSinkState` under a mutex in
  `Combine`, post-processed once in `Finalize`. Source state pattern mirrors it. These state
  structs are file-local in each operator's `.cpp`.
- State lifetime: `Executor` owns all global sink states for the whole query, so a source may
  safely emit chunks that *reference* (dictionary/slice) data owned by its sink state — the
  result collector clones + normalifies every batch it stores.
- `INSERT ... VALUES` with only literal cells into a heap table skips the planner, optimizer and pipelines
  (`LiteralInsert`, called from `Connection::ExecuteStatement`). One computed cell sends it down the planned path, which
  must give the same rows, types and errors.
- An error in one task ends the others in the middle of their scan. They skip `Combine`; in every other case the
  source's local state is destroyed before `Combine`, because UPDATE and DELETE write there the pages the scan latched.
- A row that an update makes shorter keeps its bytes in the page (`TablePage::GetRoom`) until the transaction has ended,
  so that a rollback always fits. Only then may other rows take them.
- Write sinks (Insert/Update/Delete) apply chunks via MVCC (`storage/mvcc/mvcc.h`) directly in
  `Sink`; first-committer-wins on write-write conflicts (throws `ExecutionException`).
- Column pruning runs near the end of the optimizer: every `SeqScan` learns which columns some ancestor
  actually reads (`SeqScanPlanNode::pruned_columns_`, shown as `columns=[...]` in EXPLAIN).
  Schemas stay full-width — pruned slots surface as constant-NULL vectors nothing reads — so no
  column renumbering happens anywhere. The heap scan then skips the row->vector gather for pruned
  columns; the parquet scan never decodes their pages. Join key expressions reference tuple 0 on
  the left and tuple 1 on the right — any pass collecting column refs must scan both spaces.
- One `col = col` equality between the sides, either maybe cast, is enough for a hash join (INNER and LEFT). The rest of the condition is
  the plan's `residual_`, tested on the key matches by `JoinResidual` (`execution/join/join_residual.h`) in both the
  in-memory and the out-of-core join. An ON term of a LEFT join that reads only the right side filters the right input.
- `IN` / `EXISTS` become SEMI/ANTI joins above the FROM clause; a SEMI join is then pushed below the joins under it, onto
  the table its key comes from. SEMI and `NOT EXISTS` joins hash the LEFT side when it is estimated 4x smaller
  (`PhysicalBuildLeftSemiJoin`, `build=left` in EXPLAIN): build, mark, emit, in three pipelines.
- A join with a small build side looks its rows up through an index instead of scanning the probe table. The physical
  plan generator traces the join key down to heap scans (`FindSourceScan`, `join_index=` in EXPLAIN); at run time the
  finished build publishes its keys (`JoinKeyFilter`), and the scan uses the index only if the keys are under 1/32 of the
  table's rows, and the rows they find under about 1/16 of them and 4 per page. The scan's pipeline therefore depends on
  the build's pipeline. The join still compares every row, so an index may hold stale entries. No planner estimate is
  involved.
- A `build=left` join only needs one row per key. When all its keys are in the index and nothing filters the right side,
  the scan reads the row of the first index entry of each key (`FirstRowLookup`, `(first row)` in EXPLAIN), and tries more
  entries only if that row is deleted, changed or invisible. The row has to be read: the index knows nothing of MVCC.
  Page reads all take the buffer pool's one latch, so fewer of them count for more than more tasks.
- Conditions every branch of an OR repeats are pulled out of it (`factor_or.cpp`). A filter's terms are tested one after
  the other, each only on the rows still undecided (`ExpressionExecutor::SelectNarrowed`). A term that casts strictly must never
  see a row an earlier term dropped (`CanFailOnARow`); the parquet scan, which reorders the terms, runs those last.
- Join ordering (`src/optimizer/join_order/`) works from row counts alone. The columns of a key shared by two tables
  are NOT independent: they have at most as many combinations as the smaller table has rows. Equalities the query
  implies (`p = l AND ps = l` gives `p = ps`) are join edges too, and subqueries in FROM are sized from their plan.
- The LAST pass is late materialization: a TopN of at most 50 rows over an external table that
  returns more columns than it filters and sorts by becomes a narrow TopN producing row ids plus a
  `ParquetRowFetch` reading only those rows. The scan and the fetch share one `ParquetSnapshot`,
  because a RID only means something relative to the file list it came from.

### External parquet tables (`src/storage/parquet/`, docs: plan_external.md)

`CREATE TABLE t (...) WITH (format='parquet', location='/path')` — empty column list infers the
schema from the folder's files. Commit protocol: the newest `_bbdb_manifest.N` lists the live
part files; a writer takes the fail-fast writer lock (`ExternalWriteGuard`: in-process mutex +
`_bbdb_lock` file — a concurrent writer THROWS, never waits), rewrites copy-on-write (only files
containing touched rows; INSERT just appends a part file), and commits by atomically renaming
manifest N+1. Scans read the newest manifest once (statement-level snapshot; no MVCC) and prune
whole row groups against min/max statistics (`parquet_zone_filter`); morsel = (file, row group).
A WHERE term that compares one string column with constants, when it is the first filter stage, is tested once per
dictionary entry (`ColumnReader::ReadFiltered`; rows of PLAIN pages still go through the row filter). When a batch has
no row left (`ParquetRowMask::None`), the other columns only note a pending `Skip`, and whole pages inside it are never
decompressed. The scan merges the small batches a selective filter leaves (`MergeBatch`), never across a morsel. A
`COUNT(*)` that reads no column is answered from the footer's row counts (`count_only_`).
RID = `(file_idx << 32) | row_in_file`. Writes are refused inside explicit transactions
(non-transactional by design, like DDL); `\vacuum <table>` sweeps orphan files + old manifests.
Version 1 and 2 data pages are read (`PreparePage`: the levels of a version 2 page are never compressed); the DELTA
and BYTE_STREAM_SPLIT encodings are refused.
A damaged file must be an error of the query, and only a `bumblebee::Exception` is one: read thrift structs with
`ReadThrift`. Dictionary indices are checked while they are decoded (`RleBpDecoder::GetIndices`: a run once), and nowhere
after that.
Page buffers come from `GlobalParquetAllocator()` (process-wide — scan-local reader state can
outlive operator states). The reader/writer is ported from the BumbleBee-datalog repo
(`~/git/BumbleBee`); port further pieces from there rather than writing fresh.

### The vector layer (`src/type/vector/`)

The execution currency is `DataChunk` = N equal-length `Vector`s + cardinality (≤
`STANDARD_VECTOR_SIZE` rows). A `Vector` has an encoding (`FLAT`, `CONSTANT`, `DICTIONARY`,
`SEQUENCE`) and never owns memory (a `VectorDataMngr` does), so referencing/slicing is free.
Key idioms — prefer these over anything per-row:

- `Orrify()` → uniform `(data, sel, validity)` triple to write one kernel loop for any encoding.
- `Normalify()` → materialize to flat. `Reference`/`Slice` → zero-copy subset/projection.
- `VectorOperations::Copy(src, dst, sel, target_sel, ...)` → batched selection copy; it re-homes
  string payloads into the target's heap (LIST/ARRAY too), so target never dangles.
- Strings are `string_t` (`BumbleString`): 24-byte handle, ≤11 bytes inlined, payload bytes live
  in a `StringHeap`/vector aux heap — a `string_t` is a *view*; keep its owner alive.
- `CreateSortKey` encodes ORDER BY columns into memcmp-comparable byte strings (NULLs: last in
  ASC, first in DESC). All ordering comparisons in the engine go through these keys.
- `DataChunk::EstimatedBytes()` is the memory-accounting helper (counts string/list payloads);
  operators reserve against `ClientContext::mem_` (`QueryMemoryManager`) with it.

**Storage is row-format, processing is vectorized.** `TableStorage`/`TableHeap` scan/insert/
update/delete in `DataChunk`s; the internal `Tuple`/`RowLayout` representation never leaks into
the execution layer. Out-of-core operators (`PhysicalExternalMergeSort`, `PhysicalGraceHashJoin`)
are **separate operators**, not spill paths inside the in-memory ones: the in-memory variant
throws `MemoryLimitException` when its budget reservation fails and the driver re-lowers that one
node and retries (`prefer_external` forces the out-of-core variants up front).

### Reusable execution building blocks

- `execution/sort/top_n_heap.h` — bounded top-n heap (columnar payload, StringHeap-owned keys,
  first-key prefilter: integers, and the first 8 bytes of a string's sort key). `execution/sort/sorted_gather.h` —
  `SortEntry` + `GatherSorted` (vectorized "materialize rows in sorted order", used by Sort and the external sort's runs).
- `execution/prl_hash_table.h` — the join/aggregate hash table. For a join its directory holds one entry per distinct
  hash and duplicates form a list through a pointer in front of each row (an entry per row made the build quadratic).
  Slots come from the HIGH bits of the re-multiplied hash: an integer's hash has patterned low bits, and partitioning on
  those piles real keys (TPC-H's order keys) into a few partitions.
  In group mode, keys of integers only are compared as whole words (`RowKeyComparator`), so a NULL's slot must hold
  zeros. A capped sink table that filled up with nearly only new keys appends rows without a lookup for a while; one
  batch in 8 is still looked up, which ends it as soon as keys repeat. `AdoptRows` merges other tables' rows without copying them: those tables must be kept alive.
  Probe with `BeginProbe` + `NextMatches`, a vector of pairs at a time: never collect all the matches of a chunk.
- `execution/aggregate/distinct_set.h` — parallel deduplication of (group keys, argument) rows for DISTINCT
  aggregates: filled in Sink, drained by a Finalize split over several tasks (`FinalizeTaskCount`).
- `execution/spill/spill_collection.h` — buffer-pool-backed scratch rows; `Free()` eagerly.

## Coding conventions (enforced; see DEVELOP.MD)

- Names: `CamelCase` classes/methods, `lower_case` variables, members with **trailing underscore**
  (`data_`) — including members of file-local operator state structs; `UPPER_CASE` constants.
- **Trailing return types** everywhere: `auto Foo() const -> int`. Modern C++ (`auto`, range-for).
- Every file starts with the BumbleBee banner comment block; headers use `#pragma once`;
  project includes are path-relative from `src/include` (`#include "type/value.h"`).
- Doxygen `/** @brief ... @param ... @return */` on public APIs. Comments state constraints and
  *why*, not what-the-next-line-does.
- **Vectorize by default.** In operators, per-row `Value`/`GetValue`/`SetValue` loops are a code
  smell — use selection vectors, batched `Copy`, `Reference`/`Slice`, encoded sort keys. `Value`
  is fine at the boundaries (tests, result printing, constants).
- Exceptions from `common/exception.h`; `BUMBLEBEE_ASSERT` for invariants (compiled out in
  Release).

## SQL surface: supported & known limitations

Supported: CREATE/DROP INDEX, CREATE/DROP TABLE (incl. external parquet tables via `WITH (format='parquet',
location=...)`), INSERT/UPDATE/DELETE, SELECT with joins (inner/left/right), GROUP BY + aggregates
(also over DISTINCT arguments: `COUNT(DISTINCT x)`),
DISTINCT, ORDER BY (multi-key ASC/DESC), LIMIT / OFFSET, subqueries, BEGIN/COMMIT/ROLLBACK (autocommit
otherwise), EXPLAIN (incl. physical), VARCHAR/INT/BIGINT/DECIMAL/DATE/TIMESTAMP/... types, NULLs,
`CAST(x AS T)` / `x::T` (strict: failed conversions error), string literals coercing into
DATE/TIMESTAMP columns and predicates, `true` / `false` (the parser writes them as `CAST('t' AS BOOLEAN)`; a string
casts to BOOLEAN only from `true`/`t`/`1` and `false`/`f`/`0`, in any case; a number is true unless it is 0;
cast to a string it is `true` or `false`).
A string compared with a BOOLEAN is cast to BOOLEAN, strictly. Compared with a number (`=`, `<`, IN, BETWEEN, joins,
subqueries) it is the number it spells, else an error (`Planner::CastComparedStrings`). A constant gets the other side's
type if that holds it exactly, else a wider one: `i = '9.5'` matches nothing, where DuckDB rounds. A string
column is compared as DOUBLE, and with a BIGINT or a DECIMAL of more than 15 digits also in that type (`CompareExactly`).
As the key of a join (`ON a.s = b.i`, IN, EXISTS; not NOT IN) a string that spells no number is no error but matches
nothing, because all rows compute their key, also those another condition drops. A CAST that the query has is a hash join
key only if it is the whole condition. A string is cast to an integer if its value is one (`'10.00'`, `'1e2'`).
Conditions (WHERE, HAVING, ON, operands of AND/OR) go
through `Planner::PlanCondition`, which casts them to BOOLEAN: the executor reads a condition as one byte per row.
Scalar functions: `lower`, `upper`, `length` (characters),
`extract(part FROM x)` / `date_part`, `date_trunc` (the unit must be a string literal), `to_timestamp`
(whole Unix seconds, UTC), `regexp_replace(str, pattern, replacement [, options])` (RE2, vendored in
`third_party/re2`; the options must be a string literal, and a replacement naming a group the pattern
lacks leaves the string unchanged). Field values follow DuckDB, but `date_trunc` keeps a TIMESTAMP a
TIMESTAMP (DuckDB returns a DATE from `day` up), `to_timestamp` has no time zone, and only truncation
units are accepted. `CASE` (searched and simple form) is lazy: a condition runs only over the rows no earlier `WHEN`
matched and a result only over its own, so `CASE WHEN s <> '' THEN CAST(s AS INT) END` never casts `''`. The results
are cast to their common type; a number mixed with a string becomes a string (DuckDB converts a string literal).

Current limitations to keep in mind (several are pinned by tests in `test/e2e/slt/unsupported/`):

- `LIMIT` / `OFFSET` take only non-negative integer literals (no expressions, no `LIMIT NULL`).
- `ORDER BY` takes any column of the FROM clause, expression or aggregate; a key the SELECT list does
  not hold is sorted as a hidden projection column and dropped afterwards. With `SELECT DISTINCT` every
  key must come from the SELECT list. `ORDER BY 1` sorts by the constant, not by the first column.
- A literal with a point is a DOUBLE, but keeps its digits (`BoundConstant::digits_`): compared with a DECIMAL or cast to
  one, it is exact up to 18 digits. Arithmetic on it stays DOUBLE.
- `COUNT/SUM/AVG(DISTINCT x)` take one argument; SUM/AVG(DISTINCT) refuse a DECIMAL of more than 15 digits
  (they add up DOUBLEs). The distinct values are held in memory and reserved against the query budget:
  there is no out-of-core aggregate, so exceeding it is an error (`--max-memory` raises it, default 256 MB).
  The budget is shared by the whole query: an in-memory hash join (or sort) that just fits can leave too
  little for the sets, and the query then fails although a smaller budget, which pushes the join out of
  core, succeeds. `--prefer-external` works around it.
- A simple `CASE x WHEN v ...` evaluates `x` once per `WHEN` (it is bound as `x = v` conditions).
- `FILTER`, `WITHIN GROUP`, `EXPORT_STATE` and `VARIADIC` on an aggregate are refused.
- `GROUP BY` takes an expression, or the SELECT alias of one (a FROM column of that name wins, and is an
  error when ambiguous). `GROUP BY 1` groups by the constant, not by the first column. A key that mixes a
  scalar subquery with columns cannot be selected.
- The sort keys put NULLs last in ASC and first in DESC. `NULLS FIRST/LAST` asking for the other order adds an
  `IS [NOT] NULL` key ahead of the column in the planner. `RIGHT JOIN` is planned as a LEFT join of the swapped
  sides under a projection; `FULL JOIN` is refused.
- A clause the binder does not implement must be refused, never ignored (`test/e2e/slt/unsupported/clauses.slt`).
- `ORDER BY x LIMIT n [OFFSET m]` always collapses to TopN (`OptimizeSortLimitAsTopN`), whose heap
  keeps `m + n` rows — bounded memory, never spills, no cost-based cutoff for huge n or m. An OFFSET
  without a LIMIT stays a full Sort under a streaming Limit.
- Every HEAP table has a primary key: a visible auto `BIGINT _id` (column 0, usable unquoted) is
  added when none is declared; a B+tree index enforces PK uniqueness. External
  parquet tables have NO `_id`, PK, or index, and their writes are non-transactional (refused inside
  BEGIN...COMMIT; the manifest swap is the commit point, one writer at a time — a concurrent writer fails
  immediately).
- `CREATE INDEX [IF NOT EXISTS] name ON t (cols)` / `DROP INDEX`: non-unique B+trees whose key ends with the RID. Only
  integer, BOOLEAN, DECIMAL, DATE and TIMESTAMP columns; no UNIQUE, partial or expression indexes, no DESC. Only joins read
  them: `WHERE col = 5` still scans. INSERT and UPDATE add entries, nothing removes them (readers skip rows that no
  longer match, and an old snapshot may still need them), and a row whose first key column is NULL has no entry.
- Durability is clean-shutdown only (no WAL yet). Persistent instances write `bb.db` (or `--db`). Closing a database
  saves it in the newest catalog format (`Database::kVersion`), which older builds refuse to open. `Close` writes in
  three steps with a sync after each: new pages and a new catalog; the root page that points to it; the changed pages, in
  place (a row newer than the catalog's commit timestamp would be invisible). It throws if a write or a sync fails (the
  shell then exits with 1), and does not write a database nobody changed.
- Concurrency: MVCC snapshot isolation by default, Serializable via commit-time validation; no
  lock manager. Transaction timeout is GC-driven only (`\gc` / `--txn-timeout`); nothing runs GC
  in the background.
- `INSERT INTO t SELECT ... FROM t` (the insert's own target table) uses statement-snapshot
  semantics: the scan sees only rows present when it started, so a self-insert doubles the table
  (no Halloween problem). NULL is an untyped literal that fits any column type; `IS [NOT] NULL`
  is supported; integer literals up to the int64 range bind as BIGINT.

## Shell (useful when debugging by hand)

`./build/BumbleBee` opens durable `bb.db` in cwd; `\help` for meta-commands. Flags: `--memory/-m`,
`--db <path>`, `-c "<sql>"` (one-shot), `--no-seed`, `--max-memory <bytes>`, `--threads <n>`,
`--prefer-external`, `--morsel-pages <n>`, `--frames <n>`, `--txn-timeout <ms>` (transaction
timeout, default 2h — runtime-configurable, no special build), `--test-protocol` (machine-readable,
used by the e2e harness). `EXPLAIN <q>` / `EXPLAIN (physical) <q>` shows plans without running.
`\session <name>` switches between named sessions (each can hold its own open transaction —
how the e2e concurrent-transaction tests interleave deterministically); `\gc` drives
`TransactionManager::GarbageCollection()`, the only transaction-timeout enforcer (nothing runs GC
automatically); `\vacuum <table>` sweeps an external parquet table's folder (orphan part files,
superseded manifests).

## Workflow expectations for changes

1. Mirror placement: implementation in `src/<area>/`, header in `src/include/<area>/`, unit test
   in `test/unit/<area>/`.
2. New/changed operator behavior needs **both** a unit test and `.slt` coverage; run the e2e
   corpus on the normal **and** small-vector builds (chunk-boundary bugs only show on the latter).
3. Concurrency-touching changes (MVCC, txn manager, parallel sinks) must pass under the TSan
   build.
4. When adding a sink operator, follow the local/combine/finalize pattern of the existing ones
   (per-task lock-free local state, merge under the global mutex in `Combine`); reserve memory
   via `EstimatedBytes()` if the operator materializes unbounded input.
5. Every pull request into `main` goes through `.github/workflows/pr-gate.yml`: a first Claude, without internet, looks for
   security problems and for secrets in every commit, and any finding stops the review. Then a second one, with internet,
   reviews the change, and the benchmarks compare it with `main`. The check `pr-gate` is green only if all of this and the
   tests are clean. The gate runs the rules of `main`: a change to `.github/` or to the scripts, configs and queries in
   `benchmarks/` is never green and needs the owner.
