# SecMC Static Tuning Numbers

This file records per-benchmark `b,d` tuning for **static SecMC** (`enable_violation_adaptive_db: false`, `enable_period_tuning: false`) using real htrace workloads.

## Setup

- DRAM/Controller model: DDR5 + `SecMCBoundDDR45V1`
- Frontend: `SimpleO3`, 8 traces per benchmark (`core_0-2` ... `core_7-2`)
- Goal: target about `4` ER violations per `1M` read requests
- Note: For low-request runs, violation rates are quantized (0, 1, 2 violations can jump rate significantly), so exact `4/M` is not always reachable.

## Tuned Picks

| Benchmark | Insts | b | d | Read Reqs | ER Violations | Violations / 1M | Baseline Cycles | SecMC Cycles | SecMC Speedup (Base/SecMC) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `mcf` | 1,200,000 | 2 | 950 | 345,408 | 2 | 5.790254 | 3,070,056 | 6,136,446 | 0.500299x |
| `lbm` | 1,200,000 | 5 | 1600 | 1,128,377 | 6 | 5.317372 | 14,101,326 | 17,268,158 | 0.816609x |
| `bwaves` | 1,200,000 | 4 | 1250 | 366,792 | 1 | 2.726341 | 4,005,349 | 6,535,114 | 0.612897x |
| `gcc` | 2,400,000 | 4 | 750 | 242,816 | 1 | 4.118345 | 2,512,931 | 11,196,514 | 0.224439x |
| `omnetpp` | 1,200,000 | 6 | 4000 | 652,163 | 2 | 3.066718 | 8,896,551 | 35,229,566 | 0.252531x |

## Notes

- `gcc` needed a longer run (`2.4M` insts) to get finer violation-rate granularity near the 4/M target.
- `lbm` and `omnetpp` were highly sensitive to `d`; small changes around transition regions caused large violation-rate shifts.
- These numbers are empirical tuned points for this exact simulator/workload setup.

## With Worst-Case Entry at `4/1,000,000` Violation Rate

Using the same tuned `b,d` points above, but with rate-triggered worst-case mode (`violation_rate_numer=4`, `violation_rate_denom=1000000`):

| Benchmark | Base Cycles | SecMC Cycles | SecMC/Base | Base/SecMC | Read Reqs | ER Violations | Violations / 1M | forced WR returns |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `mcf` | 3,070,056 | 8,688,146 | 2.829963 | 0.353361 | 349,894 | 8 | 22.864067 | 348,278 |
| `lbm` | 14,101,326 | 15,687,524 | 1.112486 | 0.898888 | 1,087,378 | 8 | 7.357147 | 719,177 |
| `bwaves` | 4,005,349 | 6,548,107 | 1.634841 | 0.611680 | 366,846 | 8 | 21.807516 | 14,062 |
| `gcc` | 2,512,931 | 11,544,624 | 4.594087 | 0.217671 | 245,499 | 7 | 28.513354 | 9,294 |
| `omnetpp` | 8,896,551 | 25,030,051 | 2.813456 | 0.355435 | 653,312 | 8 | 12.245298 | 272,711 |

Geomean:
- `SecMC/Base = 2.315251x`
- `Base/SecMC = 0.431919x`
