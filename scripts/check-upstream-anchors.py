#!/usr/bin/env python3
import argparse
from pathlib import Path
import sys


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description="Check the Ported rows in driver/UPSTREAM.")
    parser.add_argument("tree", nargs="?", type=Path, default=root,
                        help="source tree to check (default: this checkout)")
    args = parser.parse_args()
    ledger = root / "driver/UPSTREAM"
    header = "Upstream commit and subject | d9mt PR | Source file | Literal\n"
    rows = ledger.read_text(encoding="utf-8").partition(header)[2].partition("\n\n")[0]
    if not rows.strip():
        sys.exit("driver/UPSTREAM: missing or empty Ported table")

    failed = False
    for row in rows.splitlines():
        fields = row.split(" | ", 3)
        if len(fields) != 4 or not all(field.strip() for field in fields):
            print(f"Malformed Ported row: {row}", file=sys.stderr)
            failed = True
            continue
        commit, pr, source, anchor = fields
        file = args.tree / source
        if not file.is_file() or anchor not in file.read_text(encoding="utf-8"):
            print(f"Missing: {row}", file=sys.stderr)
            failed = True
        else:
            print(f"Present: {commit.split()[0]} {pr}")
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
