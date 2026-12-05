# SecMC-Bound DDR4/DDR5 Implementation Spec (Staged)

This document maps the paper **Secure Dynamic Memory Scheduling against Timing Channel Attacks** to a staged implementation for Ramulator2 DDR4/DDR5.

## 1. Scope

- Target components:
  - `src/dram_controller/impl/scheduler/*`
  - `src/dram_controller/impl/*_dram_controller.cpp`
- First working implementation is introduced as **new components** (no in-place replacement):
  - Controller: `SecMCBoundDDR45V1`
  - Scheduler: `SecMCBoundDDR45V1Scheduler`
- Domain identity source: `Request::source_id`

## 2. Paper Mechanisms We Implement

### 2.1 Per-domain queues

- Per-domain input queues:
  - private read queue per domain
  - private write queue per domain
- Per-domain output queue:
  - completed reads are held and released at controlled visibility time

### 2.2 Expected issue/response timing

For each read request in domain `s`:

- Expected issue time `EI`:
  - `EI = s*b + j*(S*b)`
  - `j` is smallest integer such that `EI > enqueue_time` and `EI > previous_visible_EI(s)`
- Expected response time `ER = EI + d`

### 2.3 Worst-case timing anchors

For each read request in domain `s`:

- Worst-case issue time `WI` (TP-style cadence):
  - `WI = s*Tturn + j*(S*Tturn)`
  - `j` is smallest integer such that
    - `WI > enqueue_time + Tturn`
    - `WI > previous_visible_EI(s) + S*Tturn`
- Worst-case response time `WR = WI + RL`
  - `RL` approximated by device read latency (`m_read_latency`) in this codebase stage

### 2.4 Arbitration objective

At each cycle, schedule request with priority:

1. command-ready requests over non-ready
2. smaller `EI`
3. FCFS tie-break

### 2.5 ER violations and bounded visibility

- If a read finishes after `ER`, it is an ER violation.
- Per-domain counters track violations and period progress.
- Worst-case mode trigger (default): observed violation-rate exceeds
  - `er_violations / period_reads > 4 / 1,000,000`
  - configurable via `violation_rate_numer` / `violation_rate_denom`
- In worst-case mode, read responses for that domain are released at `WR`.
- The domain stays in worst-case mode until that domain's period/window resets.
- Optional fallback: absolute count trigger via `violation_limit`.

## 3. DDR4/DDR5 Mapping Notes

- No DDR3-specific command names are hardcoded.
- Uses Ramulator generic DRAM API:
  - `get_preq_command`, `check_ready`, `issue_command`
  - `m_read_latency`, command metadata (`is_opening`, `is_closing`)
- Address indexing is not hardcoded for policy logic beyond normal request path.

## 4. V1 Step (Current Increment)

This increment intentionally keeps behavior small and testable:

- Add new scheduler with `ready -> EI -> FCFS` ordering.
- Add new controller with:
  - per-domain read/write queues
  - per-domain output queues
  - EI/ER/WI/WR assignment on read enqueue
  - ER violation counting + quantized return delays
  - per-domain period accounting and worst-case output mode
- Keep generic active-buffer/open-row flow compatible with existing controller infrastructure.

## 5. Next Increments (Planned)

1. Explicit dead-time enforcement near `WI` deadlines (drain in-flight and block new issues).
2. Separate read/write EI tracks if required by experiments.
3. Dynamic tuning for `d_init` / `b_init` based on prior period violations.
4. Refresh-aware `offset_refresh` integration for tighter WI/WR modeling.
5. Extended stats export for leakage bound bookkeeping (`N`, `M`, observed `m`, per-domain).

## 6. Config Parameters Used by V1

- `num_domains`
- `b` (EI spacing)
- `d` (ER slack)
- `violation_limit` (`M`)
- `violation_rate_numer` (default `4`)
- `violation_rate_denom` (default `1000000`)
- `period_requests` (`N`, 0 disables request-window reset)
- `period_cycles` (`C`, 0 disables cycle-window reset)
- `worst_case_turn_cycles` (`Tturn`)
- `violation_delays` (sorted or unsorted list; runtime sorts)
- `worst_delay_floor`
- write-mode params:
  - `wr_low_watermark`
  - `wr_high_watermark`
