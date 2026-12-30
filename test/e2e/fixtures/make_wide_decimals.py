"""Writes the wide_decimal*.parquet and decimal_limits.parquet fixtures (pyarrow 27): python3 make_wide_decimals.py <folder>.

pyarrow always gives a DECIMAL the fewest bytes its precision needs. So the columns are written with a
precision of 36 to 38, which takes 16 bytes, and the footer is changed afterwards to declare a small one.
Other writers produce such files, and pyarrow reads them.
"""

import decimal
import sys

import pyarrow as pa
import pyarrow.parquet as pq

ROWS = 3000
# Written precision -> declared precision.
PRECISIONS = {38: 4, 37: 9, 36: 18}
# The parquet footer stores field 1 (type = FIXED_LEN_BYTE_ARRAY) and field 2 (type_length) next to each other.
LENGTH_16 = b"\x15\x0e\x15\x20"


def replace(footer, old, new, count):
    assert footer.count(old) == count, (old, footer.count(old))
    return footer.replace(old, new)


def write(path, columns, edit):
    schema = pa.schema([pa.field(name, data.type, nullable=data.null_count > 0) for name, data in columns])
    pq.write_table(
        pa.table([data for _, data in columns], schema=schema),
        path,
        compression="snappy",
        use_dictionary=[name for name, _ in columns if name.endswith("dict")],
        write_statistics=False,
        store_schema=False,
    )
    with open(path, "rb") as file:
        data = file.read()
    start = len(data) - 8 - int.from_bytes(data[-8:-4], "little")
    footer = edit(data[start:-8])
    with open(path, "wb") as file:
        file.write(data[:start] + footer + len(footer).to_bytes(4, "little") + b"PAR1")


def numbers(written, value, rows=ROWS):
    unscaled = [value(k) for k in range(rows)]
    return pa.array([None if v is None else decimal.Decimal(v).scaleb(-2) for v in unscaled], pa.decimal128(written, 2))


def declare(footer, written, columns):
    # The precision is there twice per column: in the schema element and in its logical type.
    return replace(footer, bytes([0x15, written * 2]), bytes([0x15, PRECISIONS[written] * 2]), 2 * columns)


def wide(folder):
    """A value for every row in d4, d9 and d18; NULLs in n4. Each column with and without a dictionary."""
    columns = []
    for written, declared in PRECISIONS.items():
        # -20, -19, ..., 29, times the largest power of ten that the precision has room for.
        data = numbers(written, lambda k: (k % 50 - 20) * 10 ** (declared - 2))
        columns += [(f"d{declared}_plain", data), (f"d{declared}_dict", data)]
    nulls = numbers(38, lambda k: None if k % 7 == 0 else k % 50 - 20)
    columns += [("n4_plain", nulls), ("n4_dict", nulls)]

    def edit(footer):
        footer = declare(footer, 38, 4)
        footer = declare(footer, 37, 2)
        return declare(footer, 36, 2)

    write(f"{folder}/wide_decimal.parquet", columns, edit)


def main(folder):
    wide(folder)

    # 400.00 is 40000 without the point: more than the 2 bytes that DECIMAL(4,2) has in memory.
    large = numbers(38, lambda k: 40000 if k == 70 else k, 100)
    write(
        f"{folder}/wide_decimal_overflow.parquet",
        [("v_plain", large), ("v_dict", large)],
        lambda footer: declare(footer, 38, 2),
    )

    # -327.68 is the smallest number that the 2 bytes of a DECIMAL(4,2) hold, and beyond its precision.
    limits = numbers(38, lambda k: [-32768, -32767, 32767][k], 3)
    write(f"{folder}/decimal_limits.parquet", [("v", limits)], lambda footer: declare(footer, 38, 1))

    # A damaged footer: the declared length of a value is 0, or 63.
    for length in (0, 63):
        write(
            f"{folder}/wide_decimal_length_{length}.parquet",
            [("v", numbers(38, lambda k: k, 100))],
            lambda footer: replace(declare(footer, 38, 1), LENGTH_16, LENGTH_16[:3] + bytes([length * 2]), 1),
        )


if __name__ == "__main__":
    main(sys.argv[1])
