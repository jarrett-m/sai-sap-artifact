// SapPrefetcher — SAP, the Secure-Aware Prefetcher. The production
// schedule-timed just-in-time prefetcher for the RTA secure controller
// (selected with `prefetcher_kind: sap`; the legacy aliases `jit` / `rta`
// also resolve here).
//
// The design in one sentence: the elected next-column successor is parked
// with a due-time (arrival + median of the last 8 measured gaps) and
// released in due order on the owning (core, rank) turn, so the 8-slot per-VM
// PF cache turns over by consumption instead of eviction. That is the whole
// mechanism: no issue margin, no depth gambling, no dead-entry GC — the
// hedging machinery measured +0.1% geomean on the side-channel-free platform
// and was deleted (2026-07-15, SAP_FEATURE_VALUE.md).
//
// Why timing is the design center (measured, see SAP.md):
//   - Prediction is one signed step: a per-(core,channel) top-1 election over
//     ±1..±4 columns. Ascending streams re-elect +1 (covers 51–86% of DRAM
//     demands under berti + FP2v6) and are bit-identical to fixed +1;
//     descending (cg) and bimodal (sp) streams flip the sign and win.
//   - The need-time must be OBSERVED, robustly: within-phase gaps are heavily
//     right-skewed (mg mean/median 5062/753; gcc 15737/370), so a mean EWMA
//     times releases far too late; the ring median re-locks within 8 arrivals
//     of a phase change. Pure schedule-arithmetic due-times lose 4–12%.
//   - The deliver-time is COMPUTED: rotation-derived release window and
//     owning-turn quantization; every delivery constant sits at its
//     schedule-derived optimum. The hold-back matters most on long-gap
//     streams (bwaves, gap ≈ 3 rotations: immediate issue −2.7%); on bursty
//     streams the median already lands dues near the next owning turn.
//
// Fill paths: dummy slots of partial batches (inject_into_batch) and idle /
// wrong-rank turns (manufacture_batch), both under the scheduler's own batch
// legality (≤2 reads/BG, no same-bank/diff-row, no same-BG adjacency, ACT
// ready). ALL SAP state is per-(core, channel) — the final design: one offset
// learner, one gap ring, and ONE pooled 32-entry parked-prediction list per VM
// in each channel controller. Release keeps turn ownership: in a (core, rank)
// turn only parked entries whose PF targets that rank are eligible, so no
// cross-rank issue and the constant-time guarantee is untouched. Eviction
// (stalest-first) competes across ranks inside the pooled list — measured
// within +-0.2% of per-(core,rank) lists at 4x the storage. No metadata
// crosses VMs, and a VM's prefetches issue only in its own turns.
#pragma once

#include "rta_prefetcher.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace Ramulator {

class SapPrefetcher : public RtaPrefetcher {
public:
  explicit SapPrefetcher(const RtaPrefetchContext& ctx);

  void observe_demand(int core, const Request& req) override;
  void inject_into_batch(std::vector<ReqBuffer::iterator>& batch_iters,
                         ReqBuffer* active_buffer, int active_cpu) override;
  std::vector<ReqBuffer::iterator> manufacture_batch(int core, bool wmode) override;

protected:
  void collect_candidates(std::vector<ReqBuffer::iterator>&, ReqBuffer*, int,
                          std::vector<PfCandidate>&) override {}

private:
  // --- Shipped constants (every one ablated; see SAP_FEATURE_VALUE.md) -----
  static constexpr int SAP_PEND_CAP = 32;    // parked predictions per (core,channel)
                                             // (ONE pooled list per VM per channel;
                                             // measured equal to per-rank 32s and
                                             // 16s at 1/4 / 1/2 the storage —
                                             // results/DATA_INVENTORY_2026-07-28.md)
  static constexpr int SAP_GAP_INIT = 600;   // gap estimate before any sample
  static constexpr int SAP_HORIZON_SLACK = 62;  // release window = rotation + this
                                                // (650 on DDR4: 588 + 62)
  static constexpr int PAGE_LINES = 64;      // 4KB page in cache-line keys

  struct Pend {
    Addr_t key;          // predicted line key
    Clk_t due;           // predicted demand time
    Clk_t born;          // predecessor arrival (gap measurement base)
    bool issued;         // sent to DRAM (kept parked for gap measurement;
                         // one issue per prediction — re-issue measured as a
                         // net loss at the corrected clock, see SAP.md)
    bool page_cross;     // prediction crosses a 4KB page (contiguity gamble)
    Request pf{-1, -1};  // fully synthesized prefetch request
  };

  bool synth_pf(int core, Addr_t key, Request& out_pf) const;
  // Fill legal prefetches into `batch_iters` from the (core, rank_turn)
  // pending list. manufacture=false fills the dummy slots of an existing
  // batch; manufacture=true builds a fresh all-PF batch.
  int fill_from_pending(int core, std::vector<ReqBuffer::iterator>& batch_iters,
                        ReqBuffer& buf, bool manufacture);

  std::vector<std::vector<Pend>> m_pend;               // [core] parked (per channel)

  // Gap estimator. The measured predecessor->line gaps within a phase are
  // heavily right-skewed (bursty arrivals: many short gaps + occasional huge
  // inter-burst ones — mg mean/median 5062/753, gcc 15737/370), so any mean
  // sits far above the typical gap and times releases too late. The estimate
  // used for due-times is therefore the MEDIAN of the last 8 samples per
  // (core, channel): outlier-immune, and it fully forgets anything older than
  // 8 arrivals, so it re-locks within 8 samples of a phase change. (Mean EWMAs
  // at any rate, and a per-VM learned-rate portfolio, were measured strictly
  // worse — see SAP.md sensitivity rows.)
  static constexpr int SAP_GAP_RING = 8;
  struct GapEst {
    uint32_t ring[SAP_GAP_RING];
    uint8_t head = 0, count = 0;
    void push(float g) {
      uint32_t v = g < 1.0f ? 1u : (uint32_t)g;
      ring[head] = v;
      head = (uint8_t)((head + 1) % SAP_GAP_RING);
      if (count < SAP_GAP_RING) count++;
    }
    float median() const {
      if (count == 0) return (float)SAP_GAP_INIT;
      uint32_t s[SAP_GAP_RING];
      for (int i = 0; i < count; ++i) s[i] = ring[i];
      int k = (count < 4 ? count : 4) - 1;  // 4th smallest of 8 (lower median)
      std::nth_element(s, s + k, s + count);
      return (float)s[k];
    }
  };
  float gap_est(int core) const { return m_gap[core].median(); }
  // Release-timing diagnostics (stats only): bucket a cycle count relative to
  // the rotation; last median-change time per core.
  int sapt_bucket(double v) const {
    static const double edge[RtaPrefetcher::SAPT_NB - 1] = {0.125, 0.25, 0.5, 1, 2, 4, 8, 16};
    int k = 0;
    while (k < RtaPrefetcher::SAPT_NB - 1 && v >= edge[k] * m_rotation) ++k;
    return k;
  }
  std::vector<Clk_t> m_sapt_last_chg;
  std::vector<GapEst> m_gap;                           // [core] (per channel)

  // Signed top-1 offset learner: direction-agnostic prediction. The fixed +1
  // column bakes in "streams ascend"; cg's dominant stream descends (-8 keys
  // covers 27.9% of demands vs +8's 9.5%) and sp's stride is bimodal. Each
  // (core, channel) scores candidate column steps {+-1..+-4} by whether the step
  // would have predicted this arrival from a recent key, and adopts the epoch
  // argmax (25% hysteresis; boots at +1). Ascending benches re-elect +1 and
  // are bit-identical. Top-1 only: top-2 measurably hurt (garbled streams).
  static constexpr int OFF_NCAND = 8;
  static constexpr int OFF_EPOCH = 256;
  static constexpr int OFF_RECENT = 8;
  struct OffLrn {
    static int8_t cand_col(int i) {  // 0..7 -> +1,-1,+2,-2,+3,-3,+4,-4
      int m = i / 2 + 1;
      return (int8_t)((i & 1) ? -m : m);
    }
    uint16_t score[OFF_NCAND] = {};
    Addr_t recent[OFF_RECENT] = {};
    uint8_t rhead = 0;
    uint16_t epoch = 0;
    int8_t active = 1;   // active offset in columns; +1 == legacy behavior
    int observe(Addr_t key, int col_stride) {
      for (int i = 0; i < OFF_NCAND; ++i) {
        int64_t src = (int64_t)key - (int64_t)cand_col(i) * col_stride;
        if (src < 0) continue;
        for (int r = 0; r < OFF_RECENT; ++r)
          if (recent[r] == (Addr_t)src) { score[i]++; break; }
      }
      recent[rhead] = key;
      rhead = (uint8_t)((rhead + 1) % OFF_RECENT);
      if (++epoch >= OFF_EPOCH) {
        int best = 0;
        for (int i = 1; i < OFF_NCAND; ++i)
          if (score[i] > score[best]) best = i;
        int act_i = 0;
        for (int i = 0; i < OFF_NCAND; ++i)
          if (cand_col(i) == active) { act_i = i; break; }
        if (score[best] > score[act_i] + score[act_i] / 4)
          active = cand_col(best);
        for (int i = 0; i < OFF_NCAND; ++i) score[i] >>= 1;
        epoch = 0;
      }
      return active;
    }
  };
  std::vector<OffLrn> m_off;                           // [core] (per channel)

  // Schedule geometry, from the owning controller: rotation = cores × ranks ×
  // turn period (588 cyc on DDR4 at 7×4×21; 1288 on DDR5 at 7×4×46). The
  // release window scales with it automatically.
  float m_rotation;
  Clk_t m_horizon;
  int m_issue_policy = 0;    // see RtaPrefetchContext::sap_issue_policy
  Clk_t m_fixed_delay = 0;   // cycles, used when m_issue_policy == 2

  // Removed hedging machinery (history, with the measurements that killed
  // each — full tables in SAP_FEATURE_VALUE.md):
  //   page-cross gate (2026-07-12): misclassified slow cross-page streams;
  //     removal = ft +13.3%.
  //   issue margin, depth-2 rate matching + consumption gate, late-drop GC
  //     (2026-07-15): together worth +0.1% geomean over 22 benches on the
  //     side-channel-free platform; deleted for simplicity.
};

} // namespace Ramulator
