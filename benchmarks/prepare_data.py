#!/usr/bin/env python3
# ===----------------------------------------------------------------------===
#
#                         BumbleBeeDB
#
# prepare_data.py
#
# Identification: benchmarks/prepare_data.py
#
# ===----------------------------------------------------------------------===
"""Prepare fixtures + generated setup scripts for the benchmark suite.

Everything this writes lives under ``benchmarks/data/`` (gitignored):

* ``data/tpch/<table>/<table>.parquet`` and ``data/clickbench/hits/hits.parquet``
  -- one directory per logical table, each a symlink to a shared parquet fixture.
  BumbleBeeDB adopts a directory of foreign parquet files as an external table
  (``CREATE TABLE t () WITH (format='parquet', location=<dir>)``); DuckDB reads the
  file through a view. Both bind the same bytes, so the comparison is apples-to-apples.
* ``data/setup/*.sql`` -- generated setup scripts with absolute paths baked in.
* ``data/dml/*.sql``   -- generated DML workload statements (bulk load, updates,
  deletes, batched point ops, transaction micro-benchmarks).
* ``data/tpch_stored/`` -- TPC-H generated for the stored-table benchmark, as parquet (for
  BumbleBeeDB) and as CSV (for SQLite). Needs ``tpchgen-cli`` (``pip install tpchgen-cli``);
  skipped without it. ``BBDB_BENCH_STORED_SF`` sets the scale factor (default 1).

Fixtures are taken from the sibling BumbleBee (datalog) benchmark downloads by
default; override with ``BBDB_BENCH_FIXTURES=/path/to/parquet_root`` (expects
``hits.parquet`` and ``tpch/<table>.parquet`` under it).
"""
import os
import shutil
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
DATA = HERE / "data"
FIXTURES = Path(os.environ.get(
    "BBDB_BENCH_FIXTURES",
    Path.home() / "git" / "BumbleBee" / "benchmarks" / "downloads"))

TPCH_TABLES = ["customer", "lineitem", "nation", "orders", "part", "partsupp", "region", "supplier"]

# Number of rows for the DML bulk-load baseline. Kept modest so a full sweep is quick;
# raise for a heavier DML comparison.
DML_ROWS = int(os.environ.get("BBDB_BENCH_DML_ROWS", "20000"))
# Distinct join buckets in the `dim` table: the build side of the DML-from-a-join tests. Small
# enough that the hash table is cache-resident, so those tests measure the write path plus a
# realistic probe rather than a hash-table-sizing experiment.
DIM_ROWS = int(os.environ.get("BBDB_BENCH_DIM_ROWS", "1000"))

# Scale factor of the stored-table benchmark. Small on purpose: SQLite runs a query on one thread,
# and every byte is stored four times (parquet, CSV, and one database per engine).
STORED_SF = os.environ.get("BBDB_BENCH_STORED_SF", "1")
TPCHGEN_BIN = os.environ.get("TPCHGEN_BIN", "tpchgen-cli")

# The TPC-H schema, with the primary keys of the specification. Both engines get the same
# columns: SQLite maps the types onto its own (DECIMAL is NUMERIC; a DATE stays the text
# 'YYYY-MM-DD', which compares correctly). Only the spelling of a single-column key differs, see
# `sqlite_ddl`. DECIMAL(18,2) instead of the usual (15,2): it is the type BumbleBeeDB gives these
# parquet columns, and an INSERT ... SELECT needs the exact type of the target column.
STORED_SCHEMA = {
    "region": "r_regionkey BIGINT PRIMARY KEY, r_name VARCHAR(25), r_comment VARCHAR(152)",
    "nation": "n_nationkey BIGINT PRIMARY KEY, n_name VARCHAR(25), n_regionkey BIGINT, n_comment VARCHAR(152)",
    "supplier": "s_suppkey BIGINT PRIMARY KEY, s_name VARCHAR(25), s_address VARCHAR(40), s_nationkey BIGINT, "
                "s_phone VARCHAR(15), s_acctbal DECIMAL(18,2), s_comment VARCHAR(101)",
    "customer": "c_custkey BIGINT PRIMARY KEY, c_name VARCHAR(25), c_address VARCHAR(40), c_nationkey BIGINT, "
                "c_phone VARCHAR(15), c_acctbal DECIMAL(18,2), c_mktsegment VARCHAR(10), c_comment VARCHAR(117)",
    "part": "p_partkey BIGINT PRIMARY KEY, p_name VARCHAR(55), p_mfgr VARCHAR(25), p_brand VARCHAR(10), "
            "p_type VARCHAR(25), p_size INTEGER, p_container VARCHAR(10), p_retailprice DECIMAL(18,2), "
            "p_comment VARCHAR(23)",
    "partsupp": "ps_partkey BIGINT, ps_suppkey BIGINT, ps_availqty INTEGER, ps_supplycost DECIMAL(18,2), "
                "ps_comment VARCHAR(199), PRIMARY KEY (ps_partkey, ps_suppkey)",
    "orders": "o_orderkey BIGINT PRIMARY KEY, o_custkey BIGINT, o_orderstatus VARCHAR(1), "
              "o_totalprice DECIMAL(18,2), o_orderdate DATE, o_orderpriority VARCHAR(15), o_clerk VARCHAR(15), "
              "o_shippriority INTEGER, o_comment VARCHAR(79)",
    "lineitem": "l_orderkey BIGINT, l_partkey BIGINT, l_suppkey BIGINT, l_linenumber INTEGER, "
                "l_quantity DECIMAL(18,2), l_extendedprice DECIMAL(18,2), l_discount DECIMAL(18,2), "
                "l_tax DECIMAL(18,2), l_returnflag VARCHAR(1), l_linestatus VARCHAR(1), l_shipdate DATE, "
                "l_commitdate DATE, l_receiptdate DATE, l_shipinstruct VARCHAR(25), l_shipmode VARCHAR(10), "
                "l_comment VARCHAR(44), PRIMARY KEY (l_orderkey, l_linenumber)",
}

# Foreign key indexes for SQLite only: BumbleBeeDB has no secondary indexes. Without these two,
# SQLite rescans the table for every outer row of the correlated subqueries of q17 and q22, which
# takes hours at scale factor 1.
SQLITE_INDEXES = ["CREATE INDEX l_partkey_idx ON lineitem (l_partkey);",
                  "CREATE INDEX o_custkey_idx ON orders (o_custkey);"]


def symlink_table(table: str, src: Path, dst_dir: Path) -> bool:
    """Create ``dst_dir/<table>.parquet`` as a symlink to ``src`` (idempotent)."""
    if not src.exists():
        print(f"  [MISSING] {src} -- skipping {table}")
        return False
    dst_dir.mkdir(parents=True, exist_ok=True)
    link = dst_dir / f"{table}.parquet"
    if link.is_symlink() or link.exists():
        link.unlink()
    link.symlink_to(src.resolve())
    return True


def prepare_parquet() -> tuple[list[str], bool]:
    """Build the per-table parquet directories. Returns (tpch tables present, hits present)."""
    print(f"Fixtures root: {FIXTURES}")
    present = []
    for table in TPCH_TABLES:
        if symlink_table(table, FIXTURES / "tpch" / f"{table}.parquet", DATA / "tpch" / table):
            present.append(table)
    hits = symlink_table("hits", FIXTURES / "hits.parquet", DATA / "clickbench" / "hits")
    return present, hits


def write_olap_setup(tpch_tables: list[str], hits: bool) -> None:
    """Emit the BumbleBeeDB (external table) and DuckDB (view) OLAP setup scripts."""
    setup = DATA / "setup"
    setup.mkdir(parents=True, exist_ok=True)

    def loc(*parts) -> str:
        return str((DATA.joinpath(*parts)).resolve())

    bb, duck = [], []
    if hits:
        bb.append(f"CREATE TABLE hits () WITH (format='parquet', location='{loc('clickbench', 'hits')}');")
        duck.append(f"CREATE VIEW hits AS SELECT * FROM '{loc('clickbench', 'hits', 'hits.parquet')}';")
        # DuckDB's own to_timestamp returns a TIMESTAMP WITH TIME ZONE, printed in the local zone;
        # BumbleBeeDB's is a plain UTC TIMESTAMP. Same function on both sides, comparable output.
        duck.append("CREATE MACRO to_timestamp(s) AS make_timestamp(s * 1000000);")
    for table in tpch_tables:
        bb.append(f"CREATE TABLE {table} () WITH (format='parquet', location='{loc('tpch', table)}');")
        duck.append(f"CREATE VIEW {table} AS SELECT * FROM '{loc('tpch', table, f'{table}.parquet')}';")

    (setup / "bumblebeedb_olap.sql").write_text("\n".join(bb) + "\n")
    (setup / "duckdb_olap.sql").write_text("\n".join(duck) + "\n")
    print(f"OLAP setup: {len(bb)} tables (hits={hits}, tpch={len(tpch_tables)})")


def write_dml() -> None:
    """Generate the DML workload + per-engine schema/seed. k is a dense key; v is a
    deterministic pseudo-random value in [0, 100000) so predicate selectivities are stable."""
    dml = DATA / "dml"
    dml.mkdir(parents=True, exist_ok=True)
    setup = DATA / "setup"

    def val(i: int) -> int:
        return (i * 2654435761) % 100000  # Knuth multiplicative hash, deterministic

    # Bulk load: one multi-row INSERT (single timed statement), shared by both engines.
    # No column list: BumbleBeeDB requires all-columns inserts and auto-fills its _id PK;
    # SQLite's implicit rowid is likewise auto. Both then see (k, v, s) positionally.
    tuples = ",".join(f"({i},{val(i)},'row{i}')" for i in range(DML_ROWS))
    (dml / "load.sql").write_text(f"INSERT INTO bench VALUES {tuples};\n")

    # Predicate update / delete (supported by both engines). v<50000 ~ half the rows.
    (dml / "update_pred.sql").write_text("UPDATE bench SET v = v + 1 WHERE v < 50000;\n")
    (dml / "delete_pred.sql").write_text("DELETE FROM bench WHERE v > 90000;\n")

    # Range point-ish op (supported): a contiguous key window.
    (dml / "point_range.sql").write_text("UPDATE bench SET v = 0 WHERE k >= 1000 AND k < 2000;\n")

    # Batched point op via IN -- NOT yet supported by BumbleBeeDB (xfail); works on SQLite.
    keys = ",".join(str(k) for k in range(0, 2000, 2))
    (dml / "point_in.sql").write_text(f"UPDATE bench SET v = v + 1 WHERE k IN ({keys});\n")

    # Transaction overhead: N autocommit inserts vs the same N inside one transaction.
    n = 1000
    base = DML_ROWS
    auto = "\n".join(f"INSERT INTO bench VALUES ({base + i},{val(base + i)},'txn{i}');"
                     for i in range(n))
    (dml / "txn_autocommit.sql").write_text(auto + "\n")
    single = ("BEGIN;\n" +
              "\n".join(f"INSERT INTO bench VALUES ({base + n + i},{val(base + n + i)},'txn{i}');"
                        for i in range(n)) +
              "\nCOMMIT;\n")
    (dml / "txn_single.sql").write_text(single)

    # --- DML sourced from a JOIN ------------------------------------------------------------
    # Everything above writes literals: the read path is never exercised, so the numbers only
    # measure the write side. These drive the same three operations from a two-table join, so one
    # statement pays for a scan + hash join AND the write. That is the shape a real ETL statement
    # has, and the one where a chunk-at-a-time engine can actually amortize its machinery.
    #
    #   dim  : DIM_ROWS rows, the small (build) side, one row per bucket
    #   fact : DML_ROWS rows, the large (probe) side, each pointing at a bucket
    fact_rows = ",".join(f"({i},{i % DIM_ROWS},'f{i}')" for i in range(DML_ROWS))
    dim_rows = ",".join(f"({b},{b * 7 % 1000},'d{b}')" for b in range(DIM_ROWS))

    # INSERT ... SELECT over the join: reads DML_ROWS facts, joins to dim, writes the matches.
    # `dim.w < 500` keeps roughly half the buckets, so the write is a substantial but not total copy.
    (dml / "insert_join.sql").write_text(
        "INSERT INTO bench SELECT fact.fk, dim.w, fact.fs FROM fact, dim "
        "WHERE fact.bucket = dim.b AND dim.w < 500;\n")

    # UPDATE / DELETE driven by an aggregate over the join. The subquery is uncorrelated, so it is
    # one read of the join feeding the write's predicate.
    (dml / "update_join.sql").write_text(
        "UPDATE bench SET v = v + 1 WHERE v > "
        "(SELECT avg(dim.w) FROM fact, dim WHERE fact.bucket = dim.b);\n")
    (dml / "delete_join.sql").write_text(
        "DELETE FROM bench WHERE v > "
        "(SELECT max(dim.w) FROM fact, dim WHERE fact.bucket = dim.b);\n")

    # Row-matching forms (`WHERE k IN (SELECT ... FROM a, b)`) are the more interesting shape but
    # BumbleBeeDB rejects an IN/EXISTS subquery outside a SELECT's WHERE, so they are carried as
    # xfail in the config until that lands.
    (dml / "update_join_in.sql").write_text(
        "UPDATE bench SET v = v + 1 WHERE k IN "
        "(SELECT fact.fk FROM fact, dim WHERE fact.bucket = dim.b AND dim.w < 100);\n")
    (dml / "delete_join_in.sql").write_text(
        "DELETE FROM bench WHERE k IN "
        "(SELECT fact.fk FROM fact, dim WHERE fact.bucket = dim.b AND dim.w < 100);\n")

    # Per-engine schema. BumbleBeeDB auto-adds a BIGINT _id primary key (B+tree index
    # maintained on insert); SQLite uses its implicit rowid -- both row-format PK stores.
    # The join sources are seeded in setup so they are not part of any timed statement.
    (setup / "bumblebeedb_dml.sql").write_text(
        "CREATE TABLE bench (k BIGINT, v BIGINT, s VARCHAR);\n"
        "CREATE TABLE dim (b BIGINT, w BIGINT, ds VARCHAR);\n"
        "CREATE TABLE fact (fk BIGINT, bucket BIGINT, fs VARCHAR);\n"
        f"INSERT INTO dim VALUES {dim_rows};\n"
        f"INSERT INTO fact VALUES {fact_rows};\n")
    (setup / "sqlite_dml.sql").write_text(
        "CREATE TABLE bench (k INTEGER, v INTEGER, s TEXT);\n"
        "CREATE TABLE dim (b INTEGER, w INTEGER, ds TEXT);\n"
        "CREATE TABLE fact (fk INTEGER, bucket INTEGER, fs TEXT);\n"
        f"INSERT INTO dim VALUES {dim_rows};\n"
        f"INSERT INTO fact VALUES {fact_rows};\n")
    print(f"DML: load={DML_ROWS} rows, txn micro-bench={n} rows, "
          f"join sources fact={DML_ROWS} x dim={DIM_ROWS}")


def generate_tpch(fmt: str, out_dir: Path) -> bool:
    """Generate the 8 TPC-H tables as ``fmt`` into ``out_dir``, unless they are already there."""
    if all((out_dir / f"{table}.{fmt}").exists() for table in STORED_SCHEMA):
        return True
    if shutil.which(TPCHGEN_BIN) is None:
        print(f"  [MISSING] {TPCHGEN_BIN} -- skipping the stored-table benchmark (pip install tpchgen-cli)")
        return False
    subprocess.run([TPCHGEN_BIN, fmt, "-s", STORED_SF, "--output-dir", str(out_dir), "--overwrite", "--quiet"],
                   check=True)
    return True


def sqlite_ddl(columns: str) -> str:
    """The SQLite form of a column list: only ``INTEGER PRIMARY KEY`` makes a key the rowid.

    ``BIGINT PRIMARY KEY`` would leave the rows in a rowid table beside a separate index, which is
    not how anyone would declare these tables in SQLite.
    """
    return columns.replace("BIGINT PRIMARY KEY", "INTEGER PRIMARY KEY")


def write_stored_tpch() -> None:
    """Generate TPC-H and the scripts of the stored-table benchmark.

    The parquet and the CSV files come from the same deterministic generator at the same scale, so
    the engines load identical rows. BumbleBeeDB loads its tables from external parquet tables,
    which it then drops; SQLite imports the CSV files and runs ANALYZE, without which its planner
    has no row counts (BumbleBeeDB always knows them).
    """
    root = DATA / "tpch_stored" / f"sf{STORED_SF}"
    parquet, text = root / "parquet", root / "csv"
    if not (generate_tpch("parquet", parquet) and generate_tpch("csv", text)):
        return
    setup = DATA / "setup"
    external, stored, sqlite = [], [], []
    for table, columns in STORED_SCHEMA.items():
        # An external table is a folder, so each parquet file is linked into one of its own.
        folder = root / "external" / table
        symlink_table(table, parquet / f"{table}.parquet", folder)
        location = f"WITH (format='parquet', location='{folder.resolve()}')"
        external.append(f"CREATE TABLE {table} () {location};")
        stored += [f"CREATE TABLE {table} ({columns});",
                   f"CREATE TABLE {table}_file () {location};",
                   f"INSERT INTO {table} SELECT * FROM {table}_file;",
                   f"DROP TABLE {table}_file;"]
        sqlite += [f"CREATE TABLE {table} ({sqlite_ddl(columns)});",
                   f".import --csv --skip 1 '{(text / f'{table}.csv').resolve()}' {table}"]
    sqlite += SQLITE_INDEXES + ["ANALYZE;"]
    (setup / "bumblebeedb_tpch_stored.sql").write_text("\n".join(stored) + "\n")
    (setup / "bumblebeedb_tpch_parquet.sql").write_text("\n".join(external) + "\n")
    (setup / "sqlite_tpch_stored.sql").write_text("\n".join(sqlite) + "\n")
    print(f"Stored TPC-H: scale factor {STORED_SF}, {len(STORED_SCHEMA)} tables")


def main() -> None:
    tpch_tables, hits = prepare_parquet()
    write_olap_setup(tpch_tables, hits)
    write_dml()
    write_stored_tpch()
    print("\nDone. Run a benchmark, e.g.:")
    print("  python3 benchmark_runner.py configs/duckdb_olap.json      # reference first")
    print("  python3 benchmark_runner.py configs/bumblebeedb_olap.json # then the engine under test")


if __name__ == "__main__":
    main()
