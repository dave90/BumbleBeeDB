"""Writes the pages_v2_*.parquet fixtures and gzip_corrupt.parquet (pyarrow 27): python3 make_pages_v2.py <folder>.

Every pages_v2 file holds the same rows in version 2 data pages, with another codec each. `r` does not
compress, so that its pages are stored with is_compressed = false. The unit test `ParquetScanTest.PagesV2`
repeats the formulas below.
"""

import sys

import pyarrow as pa
import pyarrow.parquet as pq

ROWS = 3000


def boolean(k):
    """Long runs, but single values in the middle third: both kinds of run of the RLE encoding."""
    return k % 3 == 0 if 1000 <= k < 2000 else (k // 100) % 2 == 0


def table(codec):
    def column(name, kind, value, nullable):
        return pa.field(name, kind, nullable=nullable), pa.array([value(k) for k in range(ROWS)], kind)

    columns = [
        column("codec", pa.string(), lambda k: codec, False),
        column("id", pa.int64(), lambda k: k, False),
        column("r", pa.int32(), lambda k: (k * 2654435761 + 2**31) % 2**32 - 2**31, False),
        column("n", pa.int32(), lambda k: None if k % 7 == 0 else k % 100, True),
        column("s", pa.string(), lambda k: None if k % 5 == 0 else f"v{k % 50}", True),
        column("p", pa.string(), lambda k: None if k % 4 == 0 else f"row-{k}", True),
        column("b", pa.bool_(), boolean, False),
        column("nb", pa.bool_(), lambda k: None if k % 11 == 0 else boolean(k), True),
        column("z", pa.int32(), lambda k: None, True),
    ]
    return pa.table([data for _, data in columns], schema=pa.schema([field for field, _ in columns]))


def main(folder):
    for codec in ("none", "snappy", "zstd", "gzip"):
        pq.write_table(
            table(codec),
            f"{folder}/pages_v2_{codec}.parquet",
            compression=codec,
            data_page_version="2.0",
            use_dictionary=["codec", "n", "s", "z"],
            row_group_size=2000,
            data_page_size=2048,
            write_batch_size=100,
        )

    path = f"{folder}/gzip_corrupt.parquet"
    pq.write_table(pa.table({"i": [7] * 100}), path, compression="gzip", use_dictionary=False, data_page_version="1.0")
    with open(path, "rb") as file:
        data = file.read()
    assert data.count(b"\x1f\x8b") == 1
    with open(path, "wb") as file:
        file.write(data.replace(b"\x1f\x8b", b"\0\0"))


if __name__ == "__main__":
    main(sys.argv[1])
