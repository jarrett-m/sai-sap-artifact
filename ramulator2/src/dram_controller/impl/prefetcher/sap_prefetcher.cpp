#include "sap_prefetcher.h"

#include <algorithm>
#include <cstdlib>
namespace Ramulator {

SapPrefetcher::SapPrefetcher(const RtaPrefetchContext& ctx)
    : RtaPrefetcher(ctx, /*cache_unified=*/true) {
  m_pend.assign(m_num_cores, {});
  m_gap.assign(m_num_cores, GapEst{});
  m_off.assign(m_num_cores, OffLrn{});
  m_sapt_last_chg.assign(m_num_cores, -1);
  m_rotation = (float)(m_num_cores * m_num_ranks * ctx.turn_cycles);
  m_horizon = (Clk_t)m_rotation + SAP_HORIZON_SLACK;
  m_issue_policy = ctx.sap_issue_policy;
  m_fixed_delay = (Clk_t)(ctx.sap_fixed_delay_rot * m_rotation);
}

// Synthesize a prefetch request for `key` (line key) through the active address
// layout. Returns false if it lands off this controller's channel.
bool SapPrefetcher::synth_pf(int core, Addr_t key, Request& out_pf) const {
  constexpr int channel_level = 0, rank_level = 1;
  Request pf{-1, -1};
  pf.addr = prefetch_addr_from_key(key);
  pf.source_id = core;
  pf.type_id = Request::Type::Read;
  pf.scratchpad[0] = 1;  // prefetch
  pf.callback = {};
  pf.arrive = clk();
  pf.is_stat_updated = false;
  pf.is_dummy = false;
  pf.command = -1;
  pf.real_final_command = -1;
  pf.depart = -1;
  pf.activated = 0;
  pf.earliest_cas_time = 0;
  pf.batch_pick_time = -1;
  pf.final_command = dram()->m_request_translations(Request::Type::Read);
  apply_robaracoch_to_pf(pf);
  if ((int)pf.addr_vec.size() <= rank_level) return false;
  if (pf.addr_vec[channel_level] != (int)m_channel_id) return false;
  out_pf = pf;
  return true;
}

// Every demand read at ingress: (1) match it against a parked prediction to
// measure the true predecessor->line gap (trains the due-time EWMA), (2) park
// the +col_stride successor predictions with their estimated due-times.
void SapPrefetcher::observe_demand(int core, const Request& req) {
  if (!m_prefetch_enable) return;
  if (core < 0 || core >= m_num_cores) return;
  if (req.type_id != Request::Type::Read) return;
  constexpr int rank_level = 1;
  if ((int)req.addr_vec.size() <= rank_level) return;
  int rank = req.addr_vec[rank_level] % m_num_ranks;
  if (rank < 0 || rank >= m_num_ranks) return;
  Clk_t now = clk();
  Addr_t key = prefetch_key(req.addr);

  // ---- Loss-decomposition audit (stats only, zero behavior). Buckets every
  // demand by what SAP did about it; the split is what tells us where the
  // remaining IPC lives (win / evicted / unreleased / unpredicted). ----
  s_aud_demands++;
  {
    const Pend* m = nullptr;
    for (const auto& e : m_pend[core])
      if (e.key == key) { m = &e; break; }
    if (m == nullptr) {
      s_aud_unpredicted++;
    } else if (!m->issued) {
      s_aud_unreleased++;
    } else {
      auto& acache = prefetch_cache_for_req(core, req);
      if (std::find(acache.begin(), acache.end(), key) != acache.end()) {
        s_aud_win++;
      } else {
        bool infl = false;
        for (const auto& r : read_buffer(core))
          if (r.scratchpad[0] == 1 && prefetch_key(r.addr) == key) { infl = true; break; }
        if (infl) s_aud_inflight++; else s_aud_evicted++;
      }
    }
  }

  // (1) gap measurement: this arrival fulfils a parked prediction.
  // All accepted reads train, including requester-prefetch (Berti/Pythia)
  // arrivals: measured (2026-07-15), training on demands only is -14.1%
  // DDR4 / -9.2% DDR5 -- requester PFs are the bulk of the predictable
  // stream (SAP_FEATURE_VALUE.md).
  auto& pl = m_pend[core];
  for (size_t i = 0; i < pl.size(); ++i) {
    if (pl[i].key == key) {
      float gap = (float)(now - pl[i].born);
      float med_before = m_gap[core].median();
      m_gap[core].push(gap);
      float med_after = m_gap[core].median();
      s_sapt_pushes++;
      if (med_after != med_before) {
        s_sapt_med_chg++;
        if (med_after >= 2.0f * med_before || 2.0f * med_after <= med_before) s_sapt_med_big++;
        if (m_sapt_last_chg[core] >= 0) {
          s_sapt_chg_iv_sum += (size_t)(now - m_sapt_last_chg[core]);
          s_sapt_chg_iv_n++;
        }
        m_sapt_last_chg[core] = now;
      }
      pl.erase(pl.begin() + i);
      break;
    }
  }

  // Signed offset election: direction-agnostic prediction (see OffLrn).
  int off_col = m_off[core].observe(key, m_pf_col_stride_cli);

  // (2) park the elected successor, due at its predicted arrival (the
  // median gap of this VM's stream on this channel). That is the whole
  // mechanism.
  //
  // Hedging machinery REMOVED (2026-07-15, see SAP_FEATURE_VALUE.md):
  // the issue margin, depth-2 rate matching + consumption gate, and
  // late-drop GC were tuned against the leaky platform's timing noise; on
  // the side-channel-free platform the three together were worth +0.1%
  // geomean over 22 benches. (Page-cross gate removed earlier, 2026-07-12:
  // it misclassified slow cross-page streams; ft +13.3% from removal.)
  // Depth stays 1: the audit decomposition shows a large unreleased bucket
  // (sub-rotation-gap streams), but depth-adaptive parking measured
  // NEGATIVE (2026-07-16, deleted) — depth-k accuracy decays with k and
  // the junk floods the c8 cache. Structural, not a parking-depth knob.
  int64_t step = (int64_t)off_col * m_pf_col_stride_cli;
  if ((int64_t)key + step < 0) return;
  Addr_t nk = (Addr_t)((int64_t)key + step);
  int64_t pos_in_page = (int64_t)(key % (Addr_t)PAGE_LINES) + step;
  bool page_cross = pos_in_page < 0 || pos_in_page >= (int64_t)PAGE_LINES;
  Request pf{-1, -1};
  if (!synth_pf(core, nk, pf)) return;
  int rank_p = pf.addr_vec[rank_level] % m_num_ranks;
  if (rank_p < 0 || rank_p >= m_num_ranks) return;
  float gap = gap_est(core);
  if (gap < 0.0f) gap = 0.0f;
  s_sapt_preds++;
  s_sapt_gap_sum += (size_t)gap;
  s_sapt_gap_b[sapt_bucket(gap)]++;
  if ((Clk_t)gap > m_horizon) s_sapt_held++;
  Clk_t due = now + (Clk_t)gap;
  if (m_issue_policy == 1) due = now;                       // ablation: immediate
  else if (m_issue_policy == 2) due = now + m_fixed_delay;  // ablation: fixed delay
  auto& dst = m_pend[core];
  for (auto& e : dst) {
    if (e.key == nk) {
      // refresh with the newer, closer base (better due estimate)
      e.due = due;
      e.born = now;
      e.page_cross = page_cross;
      return;
    }
  }
  Pend p;
  p.key = nk;
  p.due = due;
  p.born = now;
  p.issued = false;
  p.page_cross = page_cross;
  p.pf = pf;
  if ((int)dst.size() >= SAP_PEND_CAP) {
    // evict the stalest entry (oldest born)
    size_t victim = 0;
    for (size_t i = 1; i < dst.size(); ++i)
      if (dst[i].born < dst[victim].born) victim = i;
    dst.erase(dst.begin() + victim);
  }
  dst.push_back(std::move(p));
}

// Shared slot-fill body. manufacture=false: fill the dummy slots of an
// existing batch. manufacture=true: build a fresh all-PF batch (batch_iters
// starts empty, slots appended). Returns number placed.
int SapPrefetcher::fill_from_pending(int core,
                                     std::vector<ReqBuffer::iterator>& batch_iters,
                                     ReqBuffer& buf, bool manufacture) {
  int rank = rank_turn();
  if (rank < 0 || rank >= m_num_ranks) return 0;
  auto& pl = m_pend[core];
  Clk_t now = clk();

  // No dead-prediction GC: the 32-entry pend list's stalest-first eviction
  // provides hygiene, and measured late-drop was a net loss on the
  // side-channel-free platform (SAP_FEATURE_VALUE.md).
  if (pl.empty()) return 0;

  // No occupancy-gated release (HOLD_WHEN_FULL probed 2026-07-16, deleted):
  // full-set -0.05/-0.18 — it cannot distinguish live lines from
  // mispredictions with plausible dues, so junk-cache benches (cactuBSSN)
  // throttle their own manufacture. Same trap family as the old accuracy
  // throttle.

  // Release order = predicted consumption order (oldest due first).
  // Probe (revision, default off): CHAMPSIM_SAP_NEWEST_FIRST=1 releases the
  // newest prediction first instead.
  static const bool newest_first = std::getenv("CHAMPSIM_SAP_NEWEST_FIRST") != nullptr;
  if (newest_first)
    std::sort(pl.begin(), pl.end(),
              [](const Pend& a, const Pend& b) { return a.due > b.due; });
  else
    std::sort(pl.begin(), pl.end(),
              [](const Pend& a, const Pend& b) { return a.due < b.due; });

  int placed = 0;
  auto try_place = [&](size_t slot_idx, bool append) -> bool {
    for (auto& e : pl) {
      // One issue per prediction. An issued entry stays parked only so its
      // arrival can still train the gap estimator. (Second-chance re-issue
      // was removed: with median timing it is a net loss — corrected-clock
      // LOO +0.76% geomean from its removal; mg +3.3%, ft +2.3%.)
      if (e.issued) continue;
      if (e.due > now + m_horizon) {
        if (newest_first) continue;  // descending order: later entries may be due
        break;                       // ascending order: rest are later
      }
      Request& pf = e.pf;
      // Only entries targeting the CURRENT turn's rank may issue (turn
      // ownership — a PF never rides another rank's turn).
      constexpr int rank_level = 1;
      if (pf.addr_vec[rank_level] % m_num_ranks != rank)
        continue;
      // standard RTA batch legality
      if (!pf_bg_count_ok(pf, batch_iters)) continue;
      if (!pf_bank_row_ok(pf, batch_iters)) continue;
      if (!pf_bg_adjacency_ok(pf, batch_iters, slot_idx)) continue;
      if (!pf_act_ready(pf)) continue;
      // dedup vs PF cache and the core's read buffer
      auto& cache = prefetch_cache_for_req(core, pf);
      if (std::find(cache.begin(), cache.end(), e.key) != cache.end()) {
        e.issued = true;
        continue;
      }
      bool inbuf = false;
      for (auto& r : buf)
        if (prefetch_key(r.addr) == e.key) { inbuf = true; break; }
      if (inbuf) {
        e.issued = true;
        continue;
      }
      pf.arrive = now;
      if (!buf.enqueue(pf)) return false;
      if (append)
        batch_iters.push_back(std::prev(buf.end()));
      else
        batch_iters[slot_idx] = std::prev(buf.end());
      e.issued = true;
      s_prefetch_issued++;
      s_sapt_issued++;
      s_sapt_wait_sum += (size_t)(now - e.born);
      s_sapt_wait_b[sapt_bucket((double)(now - e.born))]++;
      note_pf_issue(prefetch_key(pf.addr));
      placed++;
      return true;
    }
    return false;
  };

  if (manufacture) {
    for (int s = 0; s < max_reqs_per_turn(); ++s)
      if (!try_place(batch_iters.size(), /*append=*/true)) break;
  } else {
    for (size_t i = 0; i < batch_iters.size(); ++i) {
      if (!batch_iters[i]->is_dummy) continue;
      try_place(i, /*append=*/false);
    }
  }
  return placed;
}

void SapPrefetcher::inject_into_batch(std::vector<ReqBuffer::iterator>& batch_iters,
                                      ReqBuffer* active_buffer, int active_cpu) {
  if (!m_prefetch_enable || !active_buffer) return;
  if (active_cpu < 0 || active_cpu >= m_num_cores) return;
  if (is_write_mode(active_cpu)) return;
  fill_from_pending(active_cpu, batch_iters, *active_buffer, /*manufacture=*/false);
}

std::vector<ReqBuffer::iterator> SapPrefetcher::manufacture_batch(int core,
                                                                  bool /*wmode*/) {
  std::vector<ReqBuffer::iterator> batch;
  if (!m_prefetch_enable) return batch;
  if (core < 0 || core >= m_num_cores) return batch;
  fill_from_pending(core, batch, read_buffer(core), /*manufacture=*/true);
  return batch;
}

} // namespace Ramulator
