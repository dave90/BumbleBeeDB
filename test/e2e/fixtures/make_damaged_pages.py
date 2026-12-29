"""Writes the damaged_*.parquet fixtures (pyarrow 27): python3 make_damaged_pages.py <folder>.

Each file is a good one with a few bytes changed. The assertions fail if another version of pyarrow lays the pages out
differently, because the damage would then hit something else.
"""

import sys
import zlib

import pyarrow as pa
import pyarrow.parquet as pq


def page_header(data):
    """The first page header starts after the four magic bytes."""
    return data[:4] + b"\xff" * 8 + data[12:]


def footer(data):
    """The footer ends with its length and four magic bytes."""
    start = len(data) - 8 - int.from_bytes(data[-8:-4], "little")
    return data[:start] + b"\xff" * 8 + data[start + 8 :]


def short_gzip(data):
    """A valid stream, but of 2000 of the 4000 bytes that the page header declares."""
    assert data.count(b"\x1f\x8b\x08") == 1
    start = data.index(b"\x1f\x8b\x08")
    stream = zlib.decompressobj(31)
    page = stream.decompress(data[start:])
    assert len(page) == 4000
    size = len(data) - start - len(stream.unused_data)
    packer = zlib.compressobj(9, zlib.DEFLATED, 31)
    short = packer.compress(page[:2000]) + packer.flush()
    assert len(short) <= size
    return data[:start] + short.ljust(size, b"\0") + data[start + size :]


def last_run(data):
    """The last run is 100 times entry 199, the last of the dictionary. Make it entry 255."""
    assert data.count(b"\xc8\x01\xc7") == 1
    return data.replace(b"\xc8\x01\xc7", b"\xc8\x01\xff")


def first_run(data):
    """The first run is 5000 times entry 0, more than one batch of the scan. Make it entry 255."""
    assert data.count(b"\x90\x4e\x00") == 1
    return data.replace(b"\x90\x4e\x00", b"\x90\x4e\xff")


def write(folder, name, column, damage, **options):
    path = f"{folder}/damaged_{name}.parquet"
    schema = pa.schema([pa.field("c", column.type, nullable=False)])
    table = pa.table([column], schema=schema)
    pq.write_table(table, path, data_page_version="1.0", write_statistics=False, **options)
    with open(path, "rb") as file:
        data = file.read()
    with open(path, "wb") as file:
        file.write(damage(data))


def main(folder):
    sevens = pa.array([7] * 100, pa.int32())
    write(folder, "header", sevens, page_header, compression="none", use_dictionary=False)
    write(folder, "footer", sevens, footer, compression="none", use_dictionary=False)
    mixed = pa.array([k * 2654435761 % 2**31 for k in range(1000)], pa.int32())
    write(folder, "gzip", mixed, short_gzip, compression="gzip", use_dictionary=False)
    numbers = pa.array([k // 100 for k in range(20000)], pa.int32())
    write(folder, "index_int", numbers, last_run, compression="none")
    strings = pa.array([f"a long string number {max(k - 4925, 0) // 75}" for k in range(20000)])
    write(folder, "index_str", strings, first_run, compression="none")


if __name__ == "__main__":
    main(sys.argv[1])
