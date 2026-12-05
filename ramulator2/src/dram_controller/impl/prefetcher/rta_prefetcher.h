// RtaPrefetcher — abstract base for the RTA memory-side prefetchers.
//
// Owns the shared infrastructure (the consume-on-hit PF cache, address
// synthesis, candidate construction, slot injection, the shared stat counters)
// and reaches live controller state through an RtaPrefetchContext. Two kinds
// exist: SapPrefetcher (SAP, production — `sap` / legacy aliases `jit`, `rta`)
// and SandboxPrefetcher (the prior-art SOTA baseline, `sandbox`), selected at
// setup() by make_rta_prefetcher().
#pragma once

#include "prefetcher_types.h"

#include <algorithm>
#include <deque>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace Ramulator {

class RtaPrefetcher {
public:
  // cache_unified: SANDBOX uses one PF deque per core (Shafiee §5); other kinds
  // use a per-(core, rank) split.
  RtaPrefetcher(const RtaPrefetchContext& ctx, bool cache_unified);
  virtual ~RtaPrefetcher() = default;

  // --- Controller integration points -------------------------------------
  // Every demand read at ingress (sandbox trains its Bloom; SAP measures gaps
  // and parks predictions).
  virtual void observe_demand(int core, const Request& req) {}
  // Each real demand of a freshly formed batch (unused by current kinds).
  virtual void note_batch_demands(int core,
                                  std::vector<ReqBuffer::iterator>& batch_iters) {}
  // Consume-on-hit: returns true iff `req` hit the PF cache (caller then serves
  // it in ~1 cycle). Erases the entry. Virtual: SAP resolves its depth-2
  // consumption verdict here before deferring to this base body.
  virtual bool on_demand_hit(int core, const Request& req);
  // Side-effect-free probe of the same lookup — lets the controller decide
  // acceptance BEFORE training, so a request that will be rejected (core
  // queue full) never trains the prefetcher. Must stay in lockstep with
  // on_demand_hit's hit condition.
  bool would_demand_hit(int core, const Request& req) {
    if (!m_prefetch_enable)
      return false;
    auto& cache = prefetch_cache_for_req(core, req);
    return std::find(cache.begin(), cache.end(), prefetch_key(req.addr)) != cache.end();
  }
  // A completed prefetch (scratchpad[0]==1) lands in the PF cache. FIFO
  // eviction on overflow: smarter victim policies were measured and
  // deleted (2026-07-16 lever campaign, SAP_FEATURE_VALUE.md) — best was
  // Belady-from-dues at +0.36% DDR4 GM, below the simplicity bar.
  void on_prefetch_completed(int core, const Request& req);
  // Fill the batch's dummy slots with prefetch candidates.
  virtual void inject_into_batch(std::vector<ReqBuffer::iterator>& batch_iters,
                                 ReqBuffer* active_buffer, int active_cpu);
  // A turn that would otherwise issue nothing: build an all-prefetch batch
  // (entries enqueued into the core's read buffer).
  virtual std::vector<ReqBuffer::iterator> manufacture_batch(int core, bool wmode) {
    return {};
  }

  // --- Stats (registered by the controller in setup(), hence public) ------
  // All counters live here so the controller registers an identical set
  // regardless of kind; unused ones simply stay zero.
  size_t s_prefetch_issued = 0;
  size_t s_prefetch_hits = 0;
  size_t s_prefetch_evictions = 0;
  // Re-fetch accounting (stats only, no behavioral effect): how often an
  // issued prefetch targets a line already fetched earlier in the run, and
  // how many distinct lines are ever fetched / ever consumed.
  size_t s_pf_reissues = 0;
  size_t s_pf_distinct_issued = 0;
  size_t s_pf_distinct_hits = 0;
  size_t s_pf_hits_refetched = 0;
  std::unordered_map<Addr_t, uint32_t> m_pf_issue_count;
  std::unordered_set<Addr_t> m_pf_hit_lines;
  inline void note_pf_issue(Addr_t key) {
    auto& c = m_pf_issue_count[key];
    if (c == 0) s_pf_distinct_issued++; else s_pf_reissues++;
    c++;
  }
  size_t s_pf_chain_issued = 0;
  size_t s_pf_chain_skipped_dup = 0;
  size_t s_bg_bank_issued = 0;
  size_t s_bg_bank_stale_skips = 0;
  size_t s_sandbox_prefetches_issued = 0;
  size_t s_sandbox_rounds_completed = 0;
  size_t s_sandbox_cycle_outs = 0;
  // Demand-ingress loss decomposition (SAP only; pure counters, no behavior).
  // Every observed demand read lands in exactly one bucket.
  size_t s_aud_demands = 0;      // denominator
  size_t s_aud_win = 0;          // parked+issued+line in PF cache
  size_t s_aud_inflight = 0;     // parked+issued+PF still in read buffer (late)
  size_t s_aud_evicted = 0;      // parked+issued+gone = delivered but evicted
  size_t s_aud_unreleased = 0;   // parked, never issued (due too far / held)
  size_t s_aud_unpredicted = 0;  // no parked entry (election miss / first touch)
  // SAP release-timing diagnostics (revision; pure counters, no behavior).
  // Buckets relative to the rotation R (each (VM, rank) owns one turn per R):
  // [0,R/8) [R/8,R/4) [R/4,R/2) [R/2,R) [R,2R) [2R,4R) [4R,8R) [8R,16R) [16R,inf)
  static constexpr int SAPT_NB = 9;
  size_t s_sapt_preds = 0;       // predictions parked (incl. refreshed)
  size_t s_sapt_held = 0;        // learned gap > release horizon: held past the next owning turn
  size_t s_sapt_gap_sum = 0;     // sum of the learned gap (median of 8) at park time, cycles
  size_t s_sapt_gap_b[SAPT_NB] = {};
  size_t s_sapt_issued = 0;      // parked predictions issued
  size_t s_sapt_wait_sum = 0;    // sum of (issue - park) cycles
  size_t s_sapt_wait_b[SAPT_NB] = {};
  size_t s_sapt_pushes = 0;      // gap samples measured
  size_t s_sapt_med_chg = 0;     // samples that changed the median
  size_t s_sapt_med_big = 0;     // ...by a factor of 2 or more
  size_t s_sapt_chg_iv_sum = 0;  // cycles between consecutive median changes (same VM)
  size_t s_sapt_chg_iv_n = 0;

protected:
  // Per-kind candidate collection (sandbox offsets vs nextline + missing-BG).
  virtual void collect_candidates(std::vector<ReqBuffer::iterator>& batch_iters,
                                  ReqBuffer* active_buffer, int active_cpu,
                                  std::vector<PfCandidate>& out) = 0;

  // --- Shared helpers (identical to the old controller bodies) ------------
  Addr_t prefetch_key(Addr_t addr) const { return addr / m_prefetch_line_size; }
  Addr_t prefetch_addr_from_key(Addr_t key) const { return key * m_prefetch_line_size; }
  int rank_from_addr_vec(const AddrVec_t& addr_vec) const;
  std::deque<Addr_t>& prefetch_cache_for_req(int core_id, const Request& req);
  void apply_robaracoch_to_pf(Request& pf) const;
  Addr_t pf_pack_addr_for_layout(int ch, int rank_eff, int col, int bg, int bank,
                                 int row) const;
  bool build_pf_candidate(const ReqBuffer::iterator& trigger, int active_cpu,
                          int offset_lines, ReqBuffer* active_buffer,
                          std::vector<PfCandidate>& out);

  // Live-state accessors (the only values that change after construction).
  Clk_t clk() const { return *m_ctx.clk; }
  IDRAM* dram() const { return m_ctx.dram; }
  int rank_turn() const { return *m_ctx.rank_turn; }
  bool is_write_mode(int core) const { return (*m_ctx.is_write_mode)[core]; }
  ReqBuffer& read_buffer(int core) { return (*m_ctx.read_buffer)[core]; }

  // --- Per-turn in-flight cap --------------------------------------------
  // KEEP THE SHARED CAS BUFFER <= ONE TURN DEEP (<= MAX_REQS_PER_TURN reads
  // outstanding). This is the invariant that the old bg_bank prefetcher held
  // by construction (measured max active_buffer occupancy = 4) and that keeps
  // every read's CAS + auto-precharge retiring inside its own turn instead of
  // draining late into another VM's turn. SAP without this gate drives the
  // shared active_buffer to ~13 (3 turns deep), so an auto-precharge fires
  // ~2-3 turns after its ACT and lands inside the next same-bank turn's
  // RDA->ACT recovery window -> "needs activate but not ready" on DDR4
  // (turn 21c, recovery nRTP+nRP=25c; DDR5's longer turn hides it).
  //
  // Budget = MAX_REQS_PER_TURN - (reads already in flight in the shared CAS
  // buffer) - (demands already chosen for this batch). Demands are NEVER
  // throttled; this only bounds how many PREFETCHES may pile on. When the
  // buffer is already a turn deep, PF backs off until it drains -- i.e. PF
  // only harvests genuinely idle channel bandwidth.
  int max_reqs_per_turn() const { return m_ctx.slots_per_turn; }
  int pf_turn_budget(const std::vector<ReqBuffer::iterator>& batch_iters) const {
    // No in-flight cap: just fill the dummy slots (budget = 4 - demands). The
    // distinct-BG rule below is the throttle, not a buffer cap.
    int demands = 0;
    for (const auto& it : batch_iters)
      if (!it->is_dummy && it->scratchpad[0] != 1) demands++;
    int budget = max_reqs_per_turn() - demands;
    return budget > 0 ? budget : 0;
  }


  // PF FOLLOWS THE RTA BATCH RULE: the scheduler never builds more than 2 reads
  // to one bank-group per turn (a row-hit pair). 3+ reads to one BG drain at the
  // slower same-BG nCCDL spacing and overrun the turn, backing up the shared CAS
  // buffer (the DDR4 crash). So a prefetch may fill a dummy slot only if its
  // bank-group still holds < 2 reads (demands + already-placed PFs). Each
  // prefetcher still chooses its own candidate (sandbox = offsets, SAP/bg_bank =
  // bank/BG-aware anchors); this only enforces the legality the scheduler itself
  // obeys. No cap, no per-prefetcher special-casing.
  static constexpr int MAX_READS_PER_BG = 2;
  bool pf_bg_count_ok(const Request& cand,
                      const std::vector<ReqBuffer::iterator>& batch) const {
    constexpr int bg_level = 2;
    if ((int)cand.addr_vec.size() <= bg_level) return false;
    int count = 0;
    for (const auto& it : batch) {
      if (it->is_dummy) continue;
      if ((int)it->addr_vec.size() <= bg_level) continue;
      if (it->addr_vec[bg_level] == cand.addr_vec[bg_level]) count++;
    }
    return count < MAX_READS_PER_BG;  // placing keeps it <= 2
  }

  // A prefetch may target ANY bank-group / bank / row (not just same-row) as long
  // as it doesn't conflict — these two checks are the legality the same-row rule
  // used to imply implicitly. (1) Same (rank,bg,bank) but a DIFFERENT row than a
  // read already in the batch is a row conflict (precharge + re-activate) that
  // overruns the turn — forbid it. (2) The prefetch's required command must be
  // issuable now (bank out of nRC/tRP/tFAW recovery), so a fresh-row ACT to an
  // unused bank can't land mid-recovery and trip "needs activate but not ready".
  bool pf_bank_row_ok(const Request& cand,
                      const std::vector<ReqBuffer::iterator>& batch) const {
    constexpr int rank_level = 1, bg_level = 2, bank_level = 3, row_level = 4;
    if ((int)cand.addr_vec.size() <= row_level) return false;
    for (const auto& it : batch) {
      if (it->is_dummy) continue;
      if ((int)it->addr_vec.size() <= row_level) continue;
      if (it->addr_vec[rank_level] == cand.addr_vec[rank_level] &&
          it->addr_vec[bg_level]   == cand.addr_vec[bg_level] &&
          it->addr_vec[bank_level] == cand.addr_vec[bank_level] &&
          it->addr_vec[row_level]  != cand.addr_vec[row_level])
        return false;
    }
    return true;
  }
  bool pf_act_ready(const Request& pf) const {
    if (!dram()) return true;
    int cmd = dram()->get_preq_command(pf.final_command, pf.addr_vec);
    return dram()->check_ready(cmd, pf.addr_vec);
  }

  // True iff placing `cand` at slot `slot_idx` would NOT put ANY same-(rank,bg)
  // access on an adjacent slot — row hits included, bank ignored. find_best_batch
  // never schedules two same-BG accesses adjacent (it interleaves them at slots
  // 0,2 / 1,3 / 0,3 so same-BG CAS are >= 2 slots apart); a PF must obey the same
  // rule, otherwise its 2nd same-BG CAS slips past its turn into the shared CAS
  // buffer and its late auto-precharge trips "needs activate but not ready" on
  // DDR4. A dummy between two same-BG accesses still counts as separation.
  bool pf_bg_adjacency_ok(const Request& cand,
                          const std::vector<ReqBuffer::iterator>& batch,
                          size_t slot_idx) const {
    constexpr int rank_level = 1, bg_level = 2;
    if ((int)cand.addr_vec.size() <= bg_level) return true;
    for (int d = -1; d <= 1; d += 2) {
      long n = (long)slot_idx + d;
      if (n < 0 || n >= (long)batch.size()) continue;
      const auto& it = batch[(size_t)n];
      if (it->is_dummy) continue;
      if ((int)it->addr_vec.size() <= bg_level) continue;
      if (it->addr_vec[rank_level] == cand.addr_vec[rank_level] &&
          it->addr_vec[bg_level]   == cand.addr_vec[bg_level])
        return false;
    }
    return true;
  }

  RtaPrefetchContext m_ctx;
  bool m_cache_unified;

  // Config copied from the context (named to match the original controller
  // members so the lifted method bodies are unchanged).
  int m_channel_id;
  int m_num_cores;
  int m_num_ranks;
  int m_prefetch_line_size;
  int m_prefetch_multi_step;
  int m_prefetch_degree;
  int m_prefetch_cache_size;
  int m_prefetch_cache_size_per_rank;
  int m_pf_col_stride_cli;
  int m_pf_num_levels;
  int m_pf_row_idx;
  int m_pf_tx_offset;
  int m_pf_num_channels;
  std::vector<int> m_pf_addr_bits;
  PrefetchAddrLayout m_pf_addr_layout;
  bool m_prefetch_enable;
  bool m_same_bg_adjacency_forbidden;

  // The consume-on-hit PF cache: [core][rank] (or [core][0] when unified).
  std::vector<std::vector<std::deque<Addr_t>>> m_prefetch_cache;
};

// Factory: build the prefetcher selected by `kind` ("sandbox" ->
// SandboxPrefetcher; "sap" and the legacy aliases "jit"/"rta" — and any other
// value — -> SapPrefetcher, the production kind).
std::unique_ptr<RtaPrefetcher> make_rta_prefetcher(const std::string& kind,
                                                   const RtaPrefetchContext& ctx);

} // namespace Ramulator
