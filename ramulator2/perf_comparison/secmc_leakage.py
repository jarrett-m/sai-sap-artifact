#!/usr/bin/env python3
"""
Utilities for SecMC-Bound leakage calculations.

Modes:
1) Analytical bound from the paper (Eq. 5):
   log2(sum_{m=0..M} W^m * C(N, m))
2) Empirical mutual information I(X;Y) from CSV observations.
"""

import argparse
import csv
import math
from collections import Counter
from typing import Iterable, Tuple


def _log2_binom(n: int, k: int) -> float:
    if k < 0 or k > n:
        return float("-inf")
    return (math.lgamma(n + 1) - math.lgamma(k + 1) - math.lgamma(n - k + 1)) / math.log(2.0)


def secmc_bound_bits(n_reads: int, m_limit: int, w_classes: int) -> float:
    if n_reads < 0:
        raise ValueError("N must be >= 0")
    if m_limit < 0:
        raise ValueError("M must be >= 0")
    if w_classes <= 0:
        raise ValueError("W must be > 0")
    if n_reads == 0:
        return 0.0

    m_cap = min(m_limit, n_reads)
    log2_w = math.log2(float(w_classes))

    max_term = float("-inf")
    for m in range(m_cap + 1):
        term = _log2_binom(n_reads, m) + m * log2_w
        if term > max_term:
            max_term = term

    if not math.isfinite(max_term):
        return 0.0

    total_scaled = 0.0
    for m in range(m_cap + 1):
        term = _log2_binom(n_reads, m) + m * log2_w
        total_scaled += 2.0 ** (term - max_term)

    return max_term + math.log2(total_scaled)


def _iter_xy_from_csv(path: str, x_col: str, y_col: str) -> Iterable[Tuple[str, str]]:
    with open(path, "r", newline="") as f:
        reader = csv.DictReader(f)
        if x_col not in reader.fieldnames or y_col not in reader.fieldnames:
            raise ValueError(
                f"Missing required columns. Found {reader.fieldnames}, need '{x_col}' and '{y_col}'."
            )
        for row in reader:
            yield row[x_col], row[y_col]


def empirical_mutual_information_bits(path: str, x_col: str, y_col: str) -> float:
    joint = Counter()
    x_counts = Counter()
    y_counts = Counter()

    total = 0
    for x_val, y_val in _iter_xy_from_csv(path, x_col, y_col):
        joint[(x_val, y_val)] += 1
        x_counts[x_val] += 1
        y_counts[y_val] += 1
        total += 1

    if total == 0:
        return 0.0

    mi = 0.0
    total_f = float(total)
    for (x_val, y_val), c_xy in joint.items():
        p_xy = c_xy / total_f
        p_x = x_counts[x_val] / total_f
        p_y = y_counts[y_val] / total_f
        mi += p_xy * math.log2(p_xy / (p_x * p_y))
    return mi


def main() -> None:
    parser = argparse.ArgumentParser(description="SecMC-Bound leakage utilities")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_bound = sub.add_parser("bound", help="Compute analytical leakage upper bound (Eq. 5)")
    p_bound.add_argument("--N", type=int, required=True, help="Period length in read requests")
    p_bound.add_argument("--M", type=int, required=True, help="Max ER violations in the period")
    p_bound.add_argument("--W", type=int, required=True, help="Positive delay classes")

    p_mi = sub.add_parser("mi", help="Compute empirical mutual information I(X;Y) from CSV")
    p_mi.add_argument("--csv", type=str, required=True, help="CSV file path")
    p_mi.add_argument("--x-col", type=str, default="x", help="Column name for X")
    p_mi.add_argument("--y-col", type=str, default="y", help="Column name for Y")

    args = parser.parse_args()

    if args.cmd == "bound":
        bits = secmc_bound_bits(args.N, args.M, args.W)
        per_read = bits / args.N if args.N > 0 else 0.0
        print(f"bound_bits_per_period={bits:.10f}")
        print(f"bound_bits_per_read={per_read:.10f}")
        return

    if args.cmd == "mi":
        mi_bits = empirical_mutual_information_bits(args.csv, args.x_col, args.y_col)
        print(f"empirical_mi_bits={mi_bits:.10f}")
        return

    raise RuntimeError(f"Unknown command: {args.cmd}")


if __name__ == "__main__":
    main()
