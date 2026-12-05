# SAP — the Secure-Aware Prefetcher (production, RTA secure DRAM controller)

> **2026-07-15 — SAP is now minimal SAP.** The issue margin, depth-2 rate
> matching (+ consumption verdict gate), and late-drop GC were DELETED after
> isolated-platform leave-one-out ablations showed the three together are
> worth +0.1% geomean over 22 benches (see repo-root `SAP_FEATURE_VALUE.md`
> and `SIDE_CHANNEL_FREE.md`). The mechanism is now exactly: elect the
> signed-offset successor, park it at arrival + median-of-8 gap, release in
> due order during the owning (VM, rank) turn, manufacture all-prefetch
> batches on idle turns. Current reference numbers (isolated platform,
> 10M+10M, 22 benches): +2.9% DDR4 / +7.7% DDR5 geomean over Sandbox, worst
> bench −2.5%. Feature history below describes the pre-deletion design.

**SAP** (Secure-Aware Prefetcher) is the production memory-side prefetcher for
the **RTA secure memory controller** — secure-aware because it is co-designed
with the secure schedule rather than fighting it. It is selected with
`prefetcher_kind: sap` (the legacy aliases `jit` and `rta` also resolve here;
the mechanism was developed under the working name "jit" — just-in-time issue
— which survives in older results directories). It succeeds the DDR5-era SAP
prototype as the production kind. On the isolation-complete evaluation
platform (private 1MB way-partitioned LLC per VM, private berti, corrected
clocks) it beats the state-of-the-art Sandbox baseline by **+2.4% geomean on
DDR4 and +3.3% on DDR5 over the combined SPEC2017+NAS 28-bench suite** —
DDR4: 16W/11T/1L with the sole loss at −1.0%; DDR5: 20W/6T/2L; **+8.8% /
+10.1%** over no prefetching — while leaving the constant-time schedule
untouched.

> **One-line intuition.** On this controller, *what* to prefetch is one
> signed step — a per-VM election of the next-column direction covers 51–86%
> of demands. *When* to fetch it is the whole game: the PF cache is 8 slots
> per VM, so a prefetch issued at the wrong moment is evicted before its
> demand arrives. SAP parks each prediction with a **due-time** — arrival +
> the **median** of that VM's last 8 measured gaps — and releases it on the
> last turn that can deliver it, possible only because the security schedule
> is deterministic. **The security mechanism is the prefetcher's timing
> oracle.**

---

## 1. Setting: the RTA secure controller (DDR4)

RTA eliminates memory timing side-channels by time-division multiplexing:

- Time is cut into **21-cycle turns** (16 active + 5 gap). Each turn belongs to
  one `(core, rank)` pair; core and rank both advance every turn, so a given
  pair recurs every `num_cores × num_ranks` turns — the **rotation** (28 turns
  = 588 cycles at 7 cores × 4 ranks). The schedule is fixed and
  demand-independent: that is the security property.
- A turn issues a **batch of ≤ 4 reads** (ACTs at relative cycles 0/4/8/12),
  under the batch rules: **≤ 2 reads per bank-group**, same-BG accesses
  non-adjacent, every ACT ready (out of nRC/tRP/tFAW). Slots the demand stream
  cannot fill are **dummy slots**; turns with no schedulable demand are
  **idle**. Every row is auto-precharged — there is no row-buffer locality to
  exploit, by construction.
- Each VM owns a private **8-entry consume-on-hit FIFO prefetch cache**. A
  demand that finds its line there is served in ~1 cycle instead of waiting up
  to a full rotation for its turn. The cache size is a fixed hardware budget.

A DRAM-side prefetcher here is a **latency-bypass machine**: it converts
otherwise-wasted dummy slots and idle turns into PF-cache hits that skip the
TDM wait. It stays valuable under a strong core prefetcher (berti) because
berti's own fills arrive at the controller as ordinary reads that pay the same
wait — SAP accelerates berti's traffic rather than racing it.

## 2. Thesis: prediction is one signed step; robust issue timing is the game

All claims measured at the corrected 4:3 DDR4 clock (demand-dump analysis +
closed-loop A/Bs + leave-one-out ablations; `results/SAP_LEADS_NOTES.md`):

1. **Prediction is one signed step.** Under berti + the FP2v6 mapper, 51–86%
   of DRAM demands are a ±1-column successor of a recent same-(core,rank)
   demand. Magnitude learning buys nothing (top-2 deltas measurably hurt;
   page-correlation loses outright), but **direction** matters: cg's dominant
   stream descends (−8 keys: 27.9% of demands vs +8's 9.5%) and sp's stride
   is bimodal. A per-(core,rank) top-1 election over ±1..±4 columns fixes
   both (closed-loop: cg +3.4%, sp +6.6%) and is bit-identical everywhere a
   stream ascends — it re-elects +1.
2. **Issue timing is binding, and the estimator must be robust, not just
   adaptive.** Within-phase gap samples are heavily right-skewed — bursty
   V-cycle/wavefront/loop arrivals mix many short gaps with occasional huge
   inter-burst ones (mg mean/median 5062/753; gcc 15737/370) — so *any* mean
   overestimates the typical gap and times releases too late; that one error
   was the whole corrected-clock loss column (gcc −4.5%, mg −4.4%, ft −3.6%
   vs sandbox). The **median of the last 8 gaps** per (core,rank) is
   outlier-immune, forgets everything older than 8 arrivals (re-locks within
   8 samples of a phase change), and dominated every alternative measured:
   faster EWMAs, a per-VM learned-rate portfolio, and lower/higher quantiles.
3. **The timed hold-back earns its keep on long-gap streams.** bwaves (gap
   ≈ 3 rotations) loses 2.7% under immediate issue — early issues die by
   FIFO eviction. On bursty streams the median already lands dues near the
   next owning turn, so the hold-back is neutral there.

The division of labor that all ablations converge on:

> **When a line is NEEDED must be observed, robustly** (ring-median of
> measured gaps — pure schedule arithmetic loses 4–12% because demand timing
> depends on core-side compute and berti pacing, which the memory schedule
> cannot see; means lose to skew).
> **When a line can be DELIVERED is computed exactly** (owning-turn release,
> rotation-sized window — every delivery constant sits at its
> schedule-derived optimum).

## 3. Mechanism

Per-(core, rank) state: a **pending list** (≤32 parked predictions), a **gap
ring** (last 8 measured gaps), an **offset learner** (top-1 signed column
election); per core: the **page-cross gate** (2 counters). Nothing is shared
across VMs.

> **What the gap ring computes.** The "gap" is the measured time between a
> line's predecessor arriving at the controller and the line itself arriving
> — how far in the future a prediction's demand tends to be. Each (core,
> rank) keeps the last 8 samples in a ring and estimates with their
> **median** (4th-smallest). Two properties make the median the right
> estimator here: it is immune to the huge inter-burst outliers that make
> every mean-style estimate release too late on bursty workloads, and its
> memory is hard-bounded — anything older than 8 arrivals is fully
> forgotten, so it re-locks within 8 samples of a phase change. 28 rings per
> channel, 8×32b each; selection is an 8-element order statistic (a
> comparator tree in hardware). Before the first sample, the estimate boots
> at 600 cycles.

**Park (observe_demand).** Every demand read at ingress — hit or miss — for
line K:
- *Gap training:* if K matches a parked prediction, the elapsed time since
  its predecessor is pushed into the ring.
- *Offset election:* K votes for every candidate step (±1..±4 columns) that
  would have predicted it from a recently seen key; every 256 arrivals the
  top scorer is adopted (25% hysteresis, boots at +1 column). Ascending
  streams re-elect +1 forever; descending / bimodal streams flip the sign.
- *Prediction:* park K + elected-step in the pending list of **its own
  rank**, with `due = now + median_gap − margin(200)`. Re-parking an
  existing key refreshes its due from the closer base. Chaining sustains a
  stream at one line per arrival (a PF-cache hit is itself an arrival that
  parks the next line).
- *Rate-matched second park:* a VM is served once per rotation, so a stream
  whose median gap is below the rotation consumes more than one line per
  delivery opportunity — chaining alone can never catch up (gcc's residual
  stream under the private LLC: gap ≈ 294 vs rotation 588). When the median
  says so, the second successor is parked too, staggered one gap later.
  Hard cap at depth 2, by budget arithmetic: the FIFO holds 8 lines and a
  VM has up to 4 concurrent (core, rank) streams — 2 × 4 exactly fills it;
  depth 4 would demand 16 slots and self-evict (measured offline cliff:
  30.8% → 7.2%). The second park is additionally a **consumption-gated
  gamble** (same idiom as the page-cross gate): per-core counters track
  whether issued second-park lines are consumed or die unused, and the
  gamble switches off below a 75% consumption floor (1-in-16 probe,
  1024-sample decay). The floor is the measured separation — where the
  chain is genuinely rate-starved (gcc, ft) the gambles are consumed ≥75%
  and the gate stays open; where the chain already delivers (wrf, mg, ua)
  they fall below it and depth 2 would only displace better-timed entries.
- *Page-cross gate:* a prediction that leaves its 4KB page gambles that the
  neighboring physical page is contiguous. Per-core counters track how often
  page-cross predictions ever arrive; under 25%, the gamble is suppressed
  (1-in-16 probe keeps it recoverable). bwaves keeps crossing; fotonik3d
  stops wasting FIFO slots. At the corrected clock this is the single
  strongest feature (−3.5% geomean without it).

**Release (inject_into_batch / manufacture_batch).** On each `(core, rank)`
turn, pending predictions are released **in due order**, taking only entries
within `horizon(650 ≈ one rotation)` of their due — i.e., on the last owning
turn that can deliver them. Fills go into the dummy slots of partial batches,
or into **manufactured all-PF batches** on idle/wrong-rank turns, always under
the scheduler's own batch legality (≤2/BG, no same-bank/diff-row, no same-BG
adjacency, ACT-ready) and deduplicated against the PF cache and read buffer.
Lines therefore enter the FIFO in consumption order a few hundred cycles
before their demand, and leave by being **consumed instead of evicted**.

**Late-drop.** A past-due prediction would sort to the *front* of the release
order and burn slots on a line that is probably never coming. On slow streams
(gap > 2 rotations) such entries are dropped after one gap of grace. Fast
streams self-clean (arrivals erase/refresh their predictions) and are bursty,
so the drop is disabled there — dropping cost fotonik3d 3% before this gate.

**One issue per prediction.** An issued entry stays parked so its arrival can
still train the ring, but it is never re-issued. (The earlier second-chance
re-issue, worth +1.5% under the mean-EWMA, inverted to a net loss once the
median made first issues timely — see §negative results.)

**Chaining is inherent.** A PF-cache hit is still an arrival at the controller,
so it trains the ring and parks the next successor like any demand — the
prediction chain sustains itself at full rate with no separate chain path.
(The base class's old chain-into-read-buffer path was removed: injecting
pseudo-demands steals real batch slots.)

## 4. Security

- **Per-VM state only.** Pending lists, gap rings, offset learners, gate
  counters, and the PF cache are all indexed by core; nothing learned from
  one VM influences another.
- **Own-turn injection only.** A VM's prefetches fill only that VM's dummy
  slots / idle turns, under the identical legality the scheduler applies to
  demands. Turn boundaries and slot positions are fixed regardless.
- The `"needs activate but not ready"` assert — the tripwire for any
  perturbation of the constant-time schedule — **never fired across the entire
  campaign** (hundreds of runs, all suite sizes).

## 5. Results

**Evaluation platform (isolation-complete):** private L1/L2 per core with a
**private berti instance at each L2**, LLC **way-partitioned 1MB per VM**
(8192 sets × 14 ways, 2 ways/VM, CAT-style `part_lru`), corrected CPU:DRAM
clocks, 8 PF slots/VM. **Full suite: SPEC2017 19 (mcf excluded as
pre-existing crash) + NAS 9, 10M warmup + 10M sim per core, 7 cores, berti
on, same-build baselines** (`results/ddr{4,5}_suite_privllc/` baselines +
`results/final_sap_f75_ddr{4,5}/`). Mean-IPC ratio SAP/sandbox (NAS
starred):

| bench | DDR4 | DDR5 | bench | DDR4 | DDR5 |
|---|---|---|---|---|---|
| roms | +11.3% | +11.4% | cg * | +9.0% | +10.5% |
| wrf | +7.8% | +10.2% | bwaves | +6.9% | +18.7% |
| xalanc | +6.8% | +8.0% | sp * | +5.1% | +5.5% |
| lbm | +3.2% | +4.7% | cam4 | +3.1% | +2.4% |
| perl | +3.1% | +3.9% | mg * | +2.8% | +4.6% |
| omnetpp | +2.8% | +2.8% | ua * | +1.6% | +1.9% |
| leela | +1.2% | +2.8% | povray | +1.2% | +1.1% |
| namd | +1.1% | +1.0% | cactuBSSN | +0.8% | −1.6% |
| imagick | +0.3% | +0.9% | fotonik3d | +0.3% | +2.5% |
| x264 | +0.3% | +0.5% | ft * | +0.2% | +8.0% |
| bt * | +0.2% | +0.4% | ep * | +0.2% | +1.5% |
| xz | +0.2% | +1.1% | nab | +0.1% | +0.3% |
| is * | +0.0% | +0.0% | deepsjeng | −0.1% | −0.1% |
| lu * | −0.2% | +0.1% | gcc | **−1.0%** | **−6.8%** |

**DDR4: geomean +2.4% (SPEC +2.6%, NAS +2.1%), 16W/11T/1L — the sole loss
is gcc at −1.0%. DDR5, zero re-tuning: +3.3% (SPEC +3.2%, NAS +3.6%),
20W/6T/2L.** vs no prefetching: +8.8% / +10.1% all-28 (mg +37/+43%, bwaves
+30/+34%, wrf +27/+32%). Every schedule-derived quantity scales
automatically with the 46-cycle DDR5 turn (rotation 1288 vs 588).

The acknowledged limitation is gcc-DDR5 (−6.8%, halved from −13.0% by the
rate-matched second park): its private-LLC residual stream consumes ~4.4
lines per rotation while the FIFO budget caps parking at 2 — the remaining
gap is reachable only by sandbox-style offset spray, a measured dead end
under the 8-slot budget. cactuBSSN-DDR5 (−1.6%) is the one bench where
prefetching of any kind sits below nopf on this platform.

**Why it wins: accuracy at half the volume** (measured pre-campaign at
10M+5M, both channels): sandbox 13.7% accuracy on bwaves at 2.2M issues; SAP
49% at 1.2M. fotonik3d 62% → 83%; roms 35% → 70%; wrf 45% → 85%. Same
predictor family — the difference is issue timing.

## 6. Negative results (measured; do not re-try)

| idea | result | why it failed |
|---|---|---|
| Ungated rate-matched depth (park 2 whenever gap < rotation) | wrf −3.1%, foto −1.3%, mg −1.2% closed-loop | bursts legitimately pass the rate test on streams the chain already covers; d=2 there displaces better-timed entries. The consumption gate is load-bearing |
| Consumption floor 25% / 50% (vs shipped 75%) | wrf −3.4/−2.1%, ua-DDR5 −4.5/−4.5% | gambles consumed 25–75% of the time still displace; only ≥75% consumers (gcc, ft — genuinely rate-starved chains) net positive |
| Chain-behind gate (engage d=2 when demands beat issues) | no separation | every bench's matched-unissued rate looks similar at the gate's observation point; consumption of the gamble itself is the discriminating signal |
| Mean-EWMA due-times (any rate α=0.25–0.75) | loses 1–21pt of hit ceiling to the median per bench | within-phase gaps are right-skewed; every mean overestimates the typical gap and releases too late |
| Per-VM learned-α portfolio (best-of-3 EWMAs by trailing \|error\|) | strictly between the fast means and the median | argmin-\|error\| selection is an indirect median; the ring computes it directly with no learning loop |
| Low quantile (p25 of ring) | mg best, but bwaves −4.4 / roms −4.9pt ceiling | too-early release evicts long-gap streamers; the median is the safe optimum |
| **Uncapped, ungated schedule-aware depth** (park ⌈rotation/gap⌉ successors, the pre-purge form) | **+1.8% geomean from REMOVAL** (mg +4.7, ft +5.2) | compensation for the mean's lateness; with median timing it over-drives burst volume. Reborn shipped form: cap 2 + consumption gate 75% (see §3) — the cap is FIFO-budget arithmetic and the gate makes it self-limiting |
| **Second-chance re-issue** (cap 2) | **+0.8% geomean from REMOVAL** (mg +3.3, ft +2.3) | same: re-issues amplified volume that timely first issues no longer need |
| Accuracy throttle (trailing floor, any threshold 5–40%) | neutral-to-harmful on all 8 dump benches | closes during the learner's ramp and sparse probes never reopen it (trap state); gcc/ft "self-interference" was actually the mean's timing error |
| Immediate issue (no due-times) | −2.7% on bwaves (gap ≈ 3 rotations); ≈0 on bursty benches | early issue = FIFO eviction before demand; the hold-back is the long-gap streamers' feature |
| Drain-model due (queue-pos × rotation, no measurement) | −3.8 to −12.2% | demand timing depends on core compute + berti pacing; the schedule can't see it |
| Row-hit "riders" (share a demand's ACT, out of due order) | −1.7% | even a zero-ACT-cost fetch loses when mistimed — timing binds, not fetch cost |
| Page-pair correlation table (predict across 4KB boundaries) | −0.7% | interleaved streams garble the page→successor training signal |
| Learned magnitude (top-2 deltas) | measurably negative | second delta garbles interleaved streams; direction is the only degree of freedom that pays |
| Chain into the read buffer (`pf_chain_enable`) | −5 to −8% | pseudo-demands steal real batch slots (path removed) |
| Confidence-based eviction | −13% | a line's value is recency, not source confidence; FIFO ≈ consumption order |

Leave-one-out at the corrected clock (5M+5M, bwaves/foto/roms/mg/ft/cg,
`results/loo_*`): page-cross gate **−3.5%**, manufacture **−2.1%**,
late-drop −0.3% (−2.3% on bwaves), due-time hold-back −2.7% on bwaves
(neutral on bursty benches), median vs mean +0.6% closed-loop geomean over
11 benches, learner +0.9% (all of it on cg/sp, bit-identical elsewhere).
Depth and second-chance measured as net losses and were **deleted** — under
a mean estimator they had been compensating for late issues; the median
obsoleted both. (Their stale-clock wins are preserved above as a warning
about tuning volume features against a biased timing estimator.)

## 7. Configuration

```yaml
Controller:
  impl: RTA_DDR4
  prefetch_enable: true
  prefetcher_kind: sap
  prefetch_cache_size: 8          # per-VM FIFO (fixed hardware budget)
  prefetch_address_layout: FP2v6_RankXorRow   # must match AddrMapper
  prefetch_col_stride_cli: 8      # +1 column in line keys under FP2v6
  pf_chain_enable: false
```

Internal constants (all ablated, see §6): pending cap 32/(core,rank), gap
ring 8 samples (median = 4th smallest, boot 600), margin 200, horizon 650,
max age 8000, late-drop grace = clamp(gap, 300, 2500) gated to gap >
2×rotation, page-cross gate 25%/32 samples with 1-in-16 probe and
1024-sample decay, offset election over ±1..±4 columns every 256 arrivals
with 25% hysteresis, one issue per prediction, rate-matched depth cap 2
with consumption gate 75%/32 samples (probe + decay as the cross gate).

**Hardware cost per (core, rank):** 32 pending entries (~12B each: key,
due/born deltas, flags incl. the depth-2 bit) + gap ring (8×32b = 32B) +
offset learner (8×16b scores + 8 recent-key tags — 16-bit hashed tags
suffice — + 4B misc ≈ 52B) ≈ **~470B**, plus 6 gate counters and one
verdict latch per core. Total ≈ 13KB per channel for 7×4 — comparable to
sandbox's Bloom filter (2Kb/core) + recent-request queues, and far below
one LLC way.

## 8. Per-event lifecycle

- **Demand read at ingress** → gap training + offset vote; park/refresh the
  elected successor with its due-time (page-cross gated).
- **Batch formed with dummy slots** → release due-order predictions within
  the horizon into the free slots (legality + dedup; one issue each).
- **Idle / wrong-rank turn** → manufacture an all-PF batch the same way.
- **Prefetch completes** → enters the per-VM FIFO (oldest evicted).
- **Demand hits the cache** → served ~1 cycle; entry consumed; the hit itself
  re-parks the next successor (inherent chaining).

## 9. Code map & reproduction

| file | contents |
|---|---|
| `prefetcher/sap_prefetcher.{h,cpp}` | **SAP** (this document) |
| `prefetcher/sandbox_prefetcher.{h,cpp}` | Sandbox — the SOTA baseline (Pugsley HPCA'14 per Shafiee MICRO'15 §5) |
| `prefetcher/rta_prefetcher.{h,cpp}` | shared base: PF cache, address synthesis, injection, stats, factory |
| `prefetcher/prefetcher_types.h` | shared types + `RtaPrefetchContext` |
| `rta_ddr4_controller.cpp` | wires the prefetcher into the DDR4 RTA controller |

Retired kinds (bg_bank, the DDR5-era SAP prototype, sap2, sta, oracle, adapt)
were purged 2026-07-03 after this design superseded them — all in git history, results in
`results/JIT_PREFETCHER.md` (full experiment log, related work, and
paper-positioning live there).

```bash
# build (relinks libramulator.so, ~11s)
cd ramulator2 && cmake --build . -j

# spot comparison, from the repo root (full tables:
# results/ddr{4,5}_suite_privllc + results/final_sap_f75_ddr{4,5})
python3 scripts/champsim/run_champsim_4bar.py \
  --benches bwaves gcc roms --drams v6_sap_ddr4 v6_sandbox_c8_ddr4 v6_nopf_ddr4 \
  --pf berti --warmup 10000000 --sim 10000000 -j 9 --out results/sap_repro

# figures (both generations, 28 benches)
.venv/bin/python scripts/champsim/plots/sap_final_bars.py
```
